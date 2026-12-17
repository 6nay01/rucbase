// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0
//
// 粗粒度并发版本（实验任务 4 的"方法一"）：整棵树一把互斥锁。
// 与细粒度蟹行版本相比：
//   * 去掉逐结点读写锁、结点 latch 表、结构锁、根锁；
//   * 去掉乐观并发的"探测 + 确认"两段式下行，写路径只下行一次；
//   * 去掉合并/重分配时的"先放手再按页号顺序拿锁" gymnastics。

#include "b_plus_tree.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <limits>
#include <memory>

#include "common/errors.h"
#include "index_scan.h"
#include "storage/buffer_pool_manager.h"
#include "storage/disk_manager.h"
#include "storage/page.h"

int compare_index_key(const char* left, const char* right, ColType type, int column_length) {
    if (left == nullptr || right == nullptr || column_length <= 0) {
        throw InternalError("Invalid index comparison input");
    }
    switch (type) {
        case TYPE_INT: {
            if (column_length != static_cast<int>(sizeof(int))) {
                throw InternalError("Invalid integer index key length");
            }
            int left_value;
            int right_value;
            memcpy(&left_value, left, sizeof(left_value));
            memcpy(&right_value, right, sizeof(right_value));
            return (left_value < right_value) ? -1 : ((left_value > right_value) ? 1 : 0);
        }
        case TYPE_FLOAT: {
            if (column_length != static_cast<int>(sizeof(float))) {
                throw InternalError("Invalid float index key length");
            }
            float left_value;
            float right_value;
            memcpy(&left_value, left, sizeof(left_value));
            memcpy(&right_value, right, sizeof(right_value));
            return (left_value < right_value) ? -1 : ((left_value > right_value) ? 1 : 0);
        }
        case TYPE_STRING:
            return memcmp(left, right, column_length);
        default:
            throw InternalError("Unexpected data type");
    }
}

int compare_index_key(const char* left,
                      const char* right,
                      const std::vector<ColType>& column_types,
                      const std::vector<int>& column_lengths) {
    if (column_types.size() != column_lengths.size()) {
        throw InternalError("Invalid composite index metadata");
    }
    int offset = 0;
    for (size_t i = 0; i < column_types.size(); ++i) {
        int result = compare_index_key(left + offset, right + offset, column_types[i], column_lengths[i]);
        if (result != 0) return result;
        offset += column_lengths[i];
    }
    return 0;
}

BPlusTreeNode::BPlusTreeNode(const IndexFileHeader* file_header, Page* page) : file_header_(file_header), page_(page) {
    page_header_ = reinterpret_cast<IndexPageHeader*>(page_->get_data());
    keys_ = page_->get_data() + sizeof(IndexPageHeader);
    rids_ = reinterpret_cast<Rid*>(keys_ + file_header_->keys_region_size_);
}

page_id_t BPlusTreeNode::get_page_no() const noexcept { return page_->get_page_id().page_no; }

PageId BPlusTreeNode::get_page_id() const noexcept { return page_->get_page_id(); }

page_id_t BPlusTreeNode::remove_and_return_only_child() {
    assert(get_size() == 1);
    page_id_t child_page_no = value_at(0);
    erase_pair(0);
    assert(get_size() == 0);
    return child_page_no;
}

int BPlusTreeNode::find_child(const BPlusTreeNode* child) const {
    int child_index = 0;
    while (child_index < page_header_->key_count && get_rid(child_index)->page_no != child->get_page_no()) {
        ++child_index;
    }
    assert(child_index < page_header_->key_count);
    return child_index;
}

/**
 * @brief 在当前node中查找第一个>=target的key_idx
 *
 * @return key_idx，范围为[0,num_key)，如果返回的key_idx=num_key，则表示target大于最后一个key
 * @note 返回key index（同时也是rid index），作为slot no
 */
int BPlusTreeNode::lower_bound(const char* target) const {
    int lo = 0, hi = get_size();
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (compare_index_key(get_key(mid), target, file_header_->column_types_, file_header_->column_lengths_) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/**
 * @brief 在当前node中查找第一个>target的key_idx
 *
 * @return key_idx，范围为[0,num_key]，如果返回的key_idx=num_key，则表示target大于等于最后一个key
 * @note 内部结点用它定位孩子时，返回 0 表示 target 比第一个 key 还小（只会出现在最左侧路径上）。
 */
int BPlusTreeNode::upper_bound(const char* target) const {
    int lo = 0, hi = get_size();
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (compare_index_key(get_key(mid), target, file_header_->column_types_, file_header_->column_lengths_) <= 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/**
 * @brief 用于叶子结点根据key来查找该结点中的键值对
 * 值value作为传出参数，函数返回是否查找成功
 *
 * @param key 目标key
 * @param[out] value 传出参数，目标key对应的Rid
 * @return 目标key是否存在
 */
bool BPlusTreeNode::leaf_lookup(const char* key, Rid** value) {
    int idx = lower_bound(key);
    if (idx < get_size() && compare_index_key(get_key(idx), key, file_header_->column_types_, file_header_->column_lengths_) == 0) {
        *value = get_rid(idx);
        return true;
    }
    return false;
}

/**
 * 用于内部结点（非叶子节点）查找目标key所在的孩子结点（子树）
 * @param key 目标key
 * @return page_id_t 目标key所在的孩子节点（子树）的存储页面编号
 */
page_id_t BPlusTreeNode::internal_lookup(const char* key) {
    int idx = upper_bound(key);
    if (idx == 0) {
        return get_rid(idx)->page_no;
    }
    else {
        return get_rid(idx - 1)->page_no;
    }
}

/**
 * @brief 在指定位置插入n个连续的键值对
 * 将key的前n位插入到原来keys中的pos位置；将rid的前n位插入到原来rids中的pos位置
 *
 * @param pos 要插入键值对的位置
 * @param key 连续键数组的起始地址。
 * @param rid 连续 Rid 数组的起始地址。
 * @param n 键值对数量
 */
void BPlusTreeNode::insert_pairs(int pos, const char* key, const Rid* rid, int n) {
    if (pos < 0 || pos > get_size() || n <= 0) {
        throw InternalError("Invalid position or number of pairs to insert");
    }
    for (int i = get_size() - 1; i >= pos; i--) {
        set_key(i + n, get_key(i));
        set_rid(i + n, *get_rid(i));
    }
    for (int i = 0; i < n; i++) {
        set_key(pos + i, key + static_cast<std::ptrdiff_t>(i) * file_header_->key_length_);
        set_rid(pos + i, rid[i]);
    }
    set_size(get_size() + n);
}

/**
 * @brief 用于在结点中插入单个键值对。
 * 函数返回插入后的键值对数量
 *
 * @param key 要插入的键。
 * @param value 要插入的 Rid。
 * @return int 键值对数量
 */
int BPlusTreeNode::insert(const char* key, const Rid& value) {
    if (get_size() >= get_max_size()) {
        throw InternalError("Node is full, cannot insert new key");
    }
    int idx = upper_bound(key);
    for (int i = get_size() - 1; i >= idx; i--) {
        set_key(i + 1, get_key(i));
        set_rid(i + 1, *get_rid(i));
    }
    set_key(idx, key);
    set_rid(idx, value);
    set_size(get_size() + 1);
    return get_size();
}

/**
 * @brief 用于在结点中的指定位置删除单个键值对
 *
 * @param pos 要删除键值对的位置
 */
void BPlusTreeNode::erase_pair(int pos) {
    if (pos < 0 || pos >= get_size()) {
        throw InternalError("Invalid position to erase");
    }
    for (int i = pos; i < get_size() - 1; i++) {
        set_key(i, get_key(i + 1));
        set_rid(i, *get_rid(i + 1));
    }
    set_size(get_size() - 1);
}

/**
 * @brief 用于在结点中删除指定key的键值对。函数返回删除后的键值对数量
 *
 * @param key 要删除的键值对key值
 * @return 完成删除操作后的键值对数量
 */
int BPlusTreeNode::remove(const char* key, const Rid& rid) {
    int idx = lower_bound(key);
    while(idx < get_size() && compare_index_key(get_key(idx), key, file_header_->column_types_, file_header_->column_lengths_) == 0) {
        if(*get_rid(idx) == rid) {
            erase_pair(idx);
            return get_size();
        }
        idx++;
    }
    return -1;
}

BPlusTree::BPlusTree(DiskManager* disk_manager, BufferPoolManager* buffer_pool_manager, int file_descriptor)
    : disk_manager_(disk_manager),
      buffer_pool_manager_(buffer_pool_manager),
      file_descriptor_(file_descriptor),
      file_header_() {
    alignas(int) char buf[PAGE_SIZE]{};
    disk_manager_->read_page(file_descriptor_, INDEX_FILE_HEADER_PAGE, buf, PAGE_SIZE);
    auto file_header = std::make_unique<IndexFileHeader>();
    file_header->deserialize(buf);

    // page_count_ is not a physical high-water mark after deletion or a crash.
    // Never reuse a page that is already present in the file.
    int64_t file_size = disk_manager_->get_file_size(file_descriptor_);
    if (file_size < 0) {
        throw InternalError("BPlusTree: cannot stat index file");
    }
    int64_t physical_pages_64 = file_size / PAGE_SIZE + (file_size % PAGE_SIZE != 0);
    if (physical_pages_64 > std::numeric_limits<page_id_t>::max()) {
        throw InternalError("BPlusTree: index file is too large");
    }
    auto physical_pages = static_cast<page_id_t>(physical_pages_64);
    disk_manager_->set_fd2pageno(file_descriptor_, std::max(file_header->page_count_, physical_pages));
    file_header_ = std::move(file_header);
}

// ===========================================================================
//  粗粒度并发：整棵树一把互斥锁
//
//  查找、插入、删除互斥。锁的粒度覆盖整棵树，因此树的结构在操作期间稳定：
//  * 写路径只需要一次下行（不需要乐观并发的"探测 + 确认"两段式）；
//  * 不需要逐结点的读写锁，也就不需要结点 latch 表和结构锁；
//  * 合并/重分配时可以同时持有兄弟两个结点，不存在锁顺序问题。
// ===========================================================================

/**
 * @brief 在结点中查找 (key, rid) 的下标；找不到返回 -1。
 */
int BPlusTree::find_entry(const BPlusTreeNode& node, const char* key, const Rid& rid) const {
    int idx = node.lower_bound(key);
    while (idx < node.get_size() &&
           compare_index_key(node.get_key(idx), key, file_header_->column_types_, file_header_->column_lengths_) == 0) {
        if (*node.get_rid(idx) == rid) {
            return idx;
        }
        ++idx;
    }
    return -1;
}

/**
 * @brief 在叶子链上向左查找 (key, rid)。
 *
 * 同一个 key 可能分布在多个相邻叶子里，而下行只能到达其中最右的一个，
 * 因此还需要沿叶子链向左回溯。
 *
 * @note 调用方应持有 tree_latch_：叶子链在查找期间是稳定的。
 */
bool BPlusTree::find_in_leaf_chain(page_id_t start_leaf,
                                   const char* key,
                                   const Rid& rid,
                                   page_id_t* target_leaf,
                                   int* target_index) {
    *target_leaf = INDEX_NO_PAGE;
    *target_index = -1;
    IndexNode cur = fetch_node(start_leaf);
    if (!cur.valid()) {
        return false;
    }
    while (true) {
        const page_id_t prev_page = cur->get_prev_leaf();
        if (prev_page == INDEX_LEAF_HEADER_PAGE) {
            break;
        }
        IndexNode prev = fetch_node(prev_page);
        if (!prev.valid() || prev->get_size() == 0) {
            break;
        }
        // 前驱叶子的最大 key 已经小于目标 key，再往左也不可能命中。
        if (compare_index_key(prev->get_key(prev->get_size() - 1), key, file_header_->column_types_,
                              file_header_->column_lengths_) < 0) {
            break;
        }
        const int idx = find_entry(prev.node(), key, rid);
        if (idx >= 0) {
            *target_leaf = prev->get_page_no();
            *target_index = idx;
            return true;
        }
        cur = std::move(prev);
    }
    return false;
}

/**
 * @brief 定位目标 key 所在的叶子结点。
 *
 * 两种模式：
 *  * find_first == false：从根开始沿内部结点路由下行到叶子；
 *  * find_first == true ：直接取叶子链表的最左端（leaf_begin 用）。
 *
 * @param key 目标 key；find_first = true 时忽略。
 * @param operation 操作类型（粗粒度单锁下无需区分）。
 * @param transaction 事务指针（当前实现未使用）。
 * @param find_first 是否从叶子链表的最左端开始定位。
 * @param[out] path 可选：根 → 叶子父结点的祖先链；插入/删除用它向上传播分隔 key。
 * @return {目标叶子结点, 是否仍持有根锁}。粗粒度单锁下没有"根锁"概念，恒为 false。
 * @note 调用方必须持有 tree_latch_，因此树的结构（父子关系、叶子链表）在期间稳定：
 *       下行不需要路径校验，也不需要乐观并发的"探测 + 确认"两段式。
 */
std::pair<IndexNode, bool> BPlusTree::find_leaf_page(const char* key,
                                                      IndexOperation /*operation*/,
                                                      Transaction* /*transaction*/,
                                                      bool find_first,
                                                      std::vector<IndexNode>* path) const {
    if (path != nullptr) {
        path->clear();
    }

    if (find_first) {
        page_id_t first_leaf = INDEX_LEAF_HEADER_PAGE;
        read_leaf_endpoints(&first_leaf, nullptr);
        if (first_leaf == INDEX_LEAF_HEADER_PAGE) {
            return {IndexNode(), false};   // 空树：叶子链还没有第一个叶子
        }
        return {fetch_node(first_leaf), false};
    }

    const page_id_t root_page = file_header_->root_page_;
    if (root_page == INDEX_NO_PAGE) {
        return {IndexNode(), false};
    }
    IndexNode node = fetch_node(root_page);
    while (!node->is_leaf_page()) {
        // 内部结点的路由：key[i] 是第 i 个孩子子树的最小 key，因此"最后一个 key <= 目标 key 的孩子"
        // 就是目标 key 所属的孩子；若目标 key 比所有 key 都小，则进入第 0 个孩子。
        const page_id_t child_page = node->internal_lookup(key);
        if (path != nullptr) {
            path->push_back(std::move(node));   // path = 根 → 叶子的父结点
        }
        node = fetch_node(child_page);
    }
    return {std::move(node), false};
}

/**
 * @brief 查找指定 key 对应的全部 Rid。
 *
 * @param key 查找的目标key值
 * @param result 用于存放结果的容器
 * @param transaction 事务指针
 * @return bool 返回目标键值对是否存在
 * @note 非唯一索引中，同一 key 的记录可能因分裂分布在多个相邻叶子里。
 */
bool BPlusTree::get_value(const char* key, std::vector<Rid>* result, Transaction* transaction) {
    std::scoped_lock lock{tree_latch_};
    auto leaf = find_leaf_page(key, IndexOperation::Find, transaction, false, nullptr);
    IndexNode node = std::move(leaf.first);
    if (!node.valid()) {
        return false;
    }

    // 从"最后一个 <= key 的槽位"开始向左扫。同一 key 的多条记录可能分布在多个相邻叶子里，
    // 因此本页扫完后还要沿叶子链继续向左翻页，直到遇到不等于 key 的 key 为止。
    bool found = false;
    int idx = node->upper_bound(key) - 1;
    while (true) {
        if (idx < 0) {
            // 本页已扫完：翻到叶子链的上一页，idx 置为该页的最大索引。
            const page_id_t prev_page = node->get_prev_leaf();
            if (prev_page == INDEX_LEAF_HEADER_PAGE) {
                break;
            }
            IndexNode prev = fetch_node(prev_page);
            if (!prev.valid() || prev->get_size() == 0) {
                break;
            }
            node = std::move(prev);
            idx = node->get_size() - 1;
            continue;
        }
        if (compare_index_key(node->get_key(idx), key, file_header_->column_types_, file_header_->column_lengths_) != 0) {
            // 该槽位的 key 不等于目标：它一定比目标小（首次进入时 idx 取自 upper_bound - 1，
            // 翻页时取自上一页的最大索引，两者都不大于目标），所以本页更左的槽位、
            // 以及更左的页面都不可能再命中，直接结束。
            break;
        }
        result->push_back(*node->get_rid(idx));
        found = true;
        --idx;
    }
    return found;
}

/**
 * @brief 建立根叶子。
 * @note 调用方必须持有 tree_latch_。
 */
bool BPlusTree::create_root_leaf(const char* key, const Rid& value) {
    if (!is_empty()) {
        return false;
    }
    IndexNode root = create_node();
    root->page_header_->is_leaf = true;
    root->set_parent_page_no(INDEX_NO_PAGE);
    root->set_prev_leaf(INDEX_LEAF_HEADER_PAGE);
    root->set_next_leaf(INDEX_LEAF_HEADER_PAGE);
    root->set_size(0);
    root->insert(key, value);
    root.mark_dirty();
    set_root_page(root->get_page_no());
    write_leaf_endpoints(root->get_page_no(), root->get_page_no());
    IndexNode sentinel = fetch_node(INDEX_LEAF_HEADER_PAGE);
    if (sentinel.valid()) {
        sentinel->set_prev_leaf(root->get_page_no());
        sentinel->set_next_leaf(root->get_page_no());
        sentinel.mark_dirty();
    }
    return true;
}

/**
 * @brief 将指定键值对插入到B+树中
 * @param key 要插入的键。
 * @param value 键对应的 Rid。
 * @param transaction 事务指针
 * @return page_id_t 插入到的叶结点的page_no
 * @throws DuplicateKeyError 唯一索引中已存在相同 key，此时树保持不变。
 */
page_id_t BPlusTree::insert_entry(const char* key, const Rid& value, Transaction* transaction) {
    std::scoped_lock lock{tree_latch_};
    if (is_empty()) {
        create_root_leaf(key, value);
        return file_header_->root_page_;
    }

    // 一次下行：锁粒度覆盖整棵树，下行过程中树的结构稳定，无需路径校验。
    std::vector<IndexNode> path;
    auto located = find_leaf_page(key, IndexOperation::Insert, transaction, false, &path);
    IndexNode leaf = std::move(located.first);
    if (!leaf.valid()) {
        throw InternalError("BPlusTree: insert_entry: cannot descend to a leaf");
    }

    // 唯一索引的重复检查必须在任何修改之前完成，此时树还没有被改动。
    if (is_unique()) {
        Rid* found = nullptr;
        if (leaf->leaf_lookup(key, &found)) {
            throw DuplicateKeyError();
        }
    }

    // 只有当新 key 成为叶子的最小 key 时，祖先里保存的分隔 key 才需要同步。
    // （先判断再插入，避免每次插入都走一遍祖先链。）
    const bool leaf_min_changed =
        leaf->get_size() == 0 ||
        compare_index_key(key, leaf->get_key(0), file_header_->column_types_, file_header_->column_lengths_) < 0;

    leaf->insert(key, value);
    leaf.mark_dirty();

    // 插入的 key 可能成为该叶子的最小 key，此时祖先里保存的分隔 key 必须同步更新。
    // 必须在分裂之前同步：分裂可能让父结点一分为二，届时叶子所在的父结点就换人了。
    if (leaf_min_changed) {
        update_ancestor_keys(leaf, path, path.size());
    }

    if (leaf->get_size() >= leaf->get_max_size()) {
        IndexNode new_node = split(leaf);
        insert_into_parent(leaf, new_node->get_key(0), new_node, nullptr, path, path.size());
    }
    return leaf->get_page_no();
}

/**
 * @brief  将传入的一个node拆分(Split)成两个结点，在node的右边生成一个新结点new node
 * @param node 需要拆分的结点
 * @return 拆分得到的new_node
 * @note 调用方必须持有 tree_latch_。
 */
IndexNode BPlusTree::split(IndexNode& node) {
    int mid = node->get_size() / 2;
    IndexNode new_node = create_node();
    new_node->set_size(0);
    new_node->set_parent_page_no(node->get_parent_page_no());
    new_node->insert_pairs(0, node->get_key(mid), node->get_rid(mid), node->get_size() - mid);
    node->set_size(mid);
    if(node->is_leaf_page()) {
        new_node->page_header_->is_leaf = true;
        // 新结点插在 node 与 node 的后继叶子之间。
        const page_id_t next_page = node->get_next_leaf();
        new_node->set_next_leaf(next_page);
        new_node->set_prev_leaf(node->get_page_no());
        node->set_next_leaf(new_node->get_page_no());
        if(next_page != INDEX_LEAF_HEADER_PAGE) {
            IndexNode next_leaf = fetch_node(next_page);
            if (next_leaf.valid()) {
                next_leaf->set_prev_leaf(new_node->get_page_no());
                next_leaf.mark_dirty();
            }
        } else {
            // node 原本是最后一个叶子。
            page_id_t first_leaf = INDEX_LEAF_HEADER_PAGE;
            page_id_t last_leaf = INDEX_LEAF_HEADER_PAGE;
            read_leaf_endpoints(&first_leaf, &last_leaf);
            write_leaf_endpoints(first_leaf, new_node->get_page_no());
            IndexNode headerpage = fetch_node(INDEX_LEAF_HEADER_PAGE);
            if (headerpage.valid()) {
                headerpage->set_prev_leaf(new_node->get_page_no());
                headerpage.mark_dirty();
            }
        }
    }
    else {
        new_node->page_header_->is_leaf = false;
        for(int i = 0; i < new_node->get_size(); i++) {
            update_child_parent(new_node, i);
        }
    }
    node.mark_dirty();
    new_node.mark_dirty();
    return new_node;
}

/**
 * @brief Insert key & value pair into internal page after split
 *
 * @param old_node 分裂后保留左半部分的原结点（位于路径的第 idx 层）。
 * @param key 要插入parent的key
 * @param new_node 分裂产生的右兄弟结点。
 * @param transaction 当前事务。
 * @param held 自根到 old_node 的父结点的路径。
 * @param idx old_node 在路径中的层号。
 */
void BPlusTree::insert_into_parent(IndexNode& old_node,
                                   const char* key,
                                   IndexNode& new_node,
                                   Transaction* transaction,
                                   std::vector<IndexNode>& held,
                                   size_t idx) {
    if(idx == 0) {
        // old_node 是根结点：新建一个根，把 old_node 与 new_node 作为它的两个孩子。
        IndexNode new_root = create_node();
        new_root->set_size(0);
        new_root->set_parent_page_no(INDEX_NO_PAGE);
        new_root->insert_pair(0, old_node->get_key(0), Rid(old_node->get_page_no(), 0));
        new_root->insert_pair(1, key, Rid(new_node->get_page_no(), 0));
        old_node->set_parent_page_no(new_root->get_page_no());
        new_node->set_parent_page_no(new_root->get_page_no());
        set_root_page(new_root->get_page_no());
        new_root.mark_dirty();
        old_node.mark_dirty();
        new_node.mark_dirty();
        return;
    }
    IndexNode& parent = held[idx - 1];
    int child_index = parent->find_child(&old_node.node());
    // 新结点插在“指向 old_node 的孩子指针之后”。
    parent->insert_pair(child_index + 1, key, Rid(new_node->get_page_no(), 0));
    parent.mark_dirty();
    if(parent->get_size() >= parent->get_max_size()) {
        IndexNode new_parent_node = split(parent);
        insert_into_parent(parent, new_parent_node->get_key(0), new_parent_node, transaction, held, idx - 1);
    }
}

/**
 * @brief 删除 B+ 树中的一条 (key, rid)。
 * @param key 要删除的key值
 * @param rid 要删除的记录位置；同一 key 的其他记录保留
 * @param transaction 事务指针
 * @return 该 (key, rid) 存在并被删除时返回 true
 */
bool BPlusTree::delete_entry(const char* key, const Rid& rid, Transaction* transaction) {
    std::scoped_lock lock{tree_latch_};
    if (is_empty()) {
        return false;
    }
    std::vector<IndexNode> path;
    auto located = find_leaf_page(key, IndexOperation::Delete, transaction, false, &path);
    IndexNode leaf = std::move(located.first);
    if (!leaf.valid()) {
        return false;
    }

    const int idx = find_entry(leaf.node(), key, rid);
    if (idx < 0) {
        // 目标不在路由到的叶子里：可能是跨叶子的重复 key，也可能根本不存在。
        // 沿叶子链向左回溯（锁内叶子链稳定，回溯结果可靠）。
        page_id_t target_page = INDEX_NO_PAGE;
        int target_index = -1;
        if (!find_in_leaf_chain(leaf->get_page_no(), key, rid, &target_page, &target_index)) {
            return false;
        }
        return delete_cross_leaf(key, rid, target_page);
    }

    leaf->remove(key, rid);
    leaf.mark_dirty();
    // 删掉的正好是最小 key：父结点里保存的分隔 key 要同步更新。
    if (idx == 0) {
        update_ancestor_keys(leaf, path, path.size());
    }
    // 删除后可能下溢：根结点收缩树高，非根结点合并或重分配。
    if (leaf->is_root_page()) {
        adjust_root(leaf, path, path.size());
    } else if (leaf->get_size() < leaf->get_min_size()) {
        coalesce_or_redistribute(leaf, path, path.size(), nullptr);
    }
    return true;
}

/**
 * @brief 目标落在另一个叶子时的删除（同一个 key 分布在多个叶子里的情况）。
 *
 * 锁粒度覆盖整棵树，因此可以直接沿 parent 指针向上收集祖先，
 * 再自顶向下取页（保持“父 → 子”的顺序，便于后续定位）。
 */
bool BPlusTree::delete_cross_leaf(const char* key, const Rid& rid, page_id_t target_leaf) {
    std::vector<page_id_t> chain;
    page_id_t current = target_leaf;
    chain.push_back(current);
    while (true) {
        IndexNode node = fetch_node(current);
        if (!node.valid()) {
            return false;
        }
        const page_id_t parent = node->get_parent_page_no();
        if (parent == INDEX_NO_PAGE) {
            break;
        }
        chain.push_back(parent);
        current = parent;
    }
    // chain 收集的是"叶子 -> 根"，翻转成"根 -> 叶子"，与其它地方的路径约定一致。
    std::reverse(chain.begin(), chain.end());

    // 自顶向下取页：根 -> ... -> 目标叶子。
    std::vector<IndexNode> held(chain.size());
    for (size_t i = chain.size(); i-- > 0;) {
        held[i] = fetch_node(chain[i]);
        if (!held[i].valid()) {
            return false;
        }
    }
    IndexNode leaf = std::move(held.back());
    held.pop_back();
    const int idx = find_entry(leaf.node(), key, rid);
    if (idx < 0) {
        return false;
    }
    leaf->remove(key, rid);
    leaf.mark_dirty();
    if (idx == 0) {
        update_ancestor_keys(leaf, held, held.size());
    }
    if (leaf->is_root_page()) {
        adjust_root(leaf, held, held.size());
    } else if (leaf->get_size() < leaf->get_min_size()) {
        coalesce_or_redistribute(leaf, held, held.size(), nullptr);
    }
    return true;
}

/**
 * @brief 用于处理合并和重分配的逻辑，用于删除键值对后调用
 *
 * @param node 执行完删除操作的结点
 * @param held 自根到 node 的父结点的路径
 * @param idx node 在路径中的层号
 * @param transaction 事务指针
 * @return 是否需要删除结点
 */
bool BPlusTree::coalesce_or_redistribute(IndexNode& node, std::vector<IndexNode>& held, size_t idx, Transaction* transaction) {
    // 1. 根结点不需要合并或重分配，只需要处理树高收缩。
    if (node->is_root_page()) {
        return adjust_root(node, held, idx);
    }

    // 2. 取父结点，并确定 node 在父结点中的位置。
    IndexNode& parent = held[idx - 1];
    const int index = parent->find_child(&node.node());

    // 3. 兄弟结点优先取前驱；没有前驱时取后继。
    //    粗粒度锁下同一时刻只有一个线程在树里，可以同时持有兄弟两个结点。
    const page_id_t sibling_page = parent->value_at(index > 0 ? index - 1 : index + 1);
    IndexNode neighbor = fetch_node(sibling_page);
    if (!neighbor.valid()) {
        throw InternalError("BPlusTree: cannot fetch sibling node");
    }

    // 4. 两个结点合起来能撑起两个 B+ 树结点 -> 重分配，否则合并。
    if (node->get_size() + neighbor->get_size() >= 2 * node->get_min_size()) {
        redistribute(neighbor, node, parent, index);
        // 重分配可能改变父结点的最小 key（例如被搬走的兄弟结点只剩一个 key），
        // 这时要继续向上同步分隔 key。
        if (idx >= 1) {
            update_ancestor_keys(parent, held, idx - 1);
        }
        return false;
    }

    // 5. 合并：把右边的结点并入左边的结点。
    return coalesce(neighbor, node, parent, index, transaction, held, idx);
}

/**
 * @brief 用于当根结点被删除了一个键值对之后的处理
 * @param old_root_node 原根节点
 * @param held 自根到 old_root_node 的父结点的路径
 * @param idx old_root_node 在路径中的层号
 * @return bool 根结点是否需要被删除
 */
bool BPlusTree::adjust_root(IndexNode& old_root_node, std::vector<IndexNode>& /*held*/, size_t /*idx*/) {
    if (!old_root_node.valid()) {
        return false;
    }
    const page_id_t old_root_page = old_root_node->get_page_no();

    if (!old_root_node->is_leaf_page()) {
        // 1. 内部根结点只剩一个孩子时，这个孩子直接成为新的根结点。
        if (old_root_node->get_size() != 1) {
            return false;
        }
        const page_id_t child_page = old_root_node->value_at(0);
        IndexNode child = fetch_node(child_page);
        if (!child.valid()) {
            throw InternalError("BPlusTree: cannot fetch the only child of the root");
        }
        child->set_parent_page_no(INDEX_NO_PAGE);
        child.mark_dirty();
        set_root_page(child_page);

        // 旧根结点不再属于树：先解除 pin（delete_page 要求 pin_count == 0），再回收页面。
        old_root_node = IndexNode();
        buffer_pool_manager_->delete_page(PageId{.fd = file_descriptor_, .page_no = old_root_page});
        record_page_deletion();
        return true;
    }

    // 2. 叶子根结点被删空，整棵树变空。
    if (old_root_node->get_size() != 0) {
        return false;
    }
    set_root_page(INDEX_NO_PAGE);
    write_leaf_endpoints(INDEX_LEAF_HEADER_PAGE, INDEX_LEAF_HEADER_PAGE);
    IndexNode sentinel = fetch_node(INDEX_LEAF_HEADER_PAGE);
    if (sentinel.valid()) {
        sentinel->set_prev_leaf(INDEX_LEAF_HEADER_PAGE);
        sentinel->set_next_leaf(INDEX_LEAF_HEADER_PAGE);
        sentinel.mark_dirty();
    }

    old_root_node = IndexNode();
    buffer_pool_manager_->delete_page(PageId{.fd = file_descriptor_, .page_no = old_root_page});
    record_page_deletion();
    return true;
}

/**
 * @brief 重新分配node和兄弟结点neighbor_node的键值对
 *
 * @param neighbor_node sibling page of input "node"
 * @param node input from method coalesceOrRedistribute()
 * @param parent the parent of "node" and "neighbor_node"
 * @param index node在parent中的rid_idx
 */
void BPlusTree::redistribute(IndexNode& neighbor_node, IndexNode& node, IndexNode& parent, int index) {
    // 被搬动的键值对要先拷贝出来：erase_pair 会覆盖原位置。
    std::vector<char> key(file_header_->key_length_);
    Rid rid;
    int moved_child_index = 0;

    if (index > 0) {
        // 1. neighbor 是 node 的前驱：把 neighbor 的最后一个键值对搬到 node 的开头。
        const int last = neighbor_node->get_size() - 1;
        memcpy(key.data(), neighbor_node->get_key(last), file_header_->key_length_);
        rid = *neighbor_node->get_rid(last);
        neighbor_node->erase_pair(last);
        node->insert_pairs(0, key.data(), &rid, 1);
        moved_child_index = 0;
    } else {
        // 2. neighbor 是 node 的后继：把 neighbor 的第一个键值对搬到 node 的末尾。
        memcpy(key.data(), neighbor_node->get_key(0), file_header_->key_length_);
        rid = *neighbor_node->get_rid(0);
        neighbor_node->erase_pair(0);
        node->insert_pairs(node->get_size(), key.data(), &rid, 1);
        moved_child_index = node->get_size() - 1;
    }
    neighbor_node.mark_dirty();
    node.mark_dirty();

    // 3. 更新父结点里的分隔 key：key[i] 始终是该孩子子树的最小 key。
    if (index > 0) {
        parent->set_key(index - 1, neighbor_node->get_key(0));
        parent->set_key(index, node->get_key(0));
    } else {
        parent->set_key(0, node->get_key(0));
        parent->set_key(1, neighbor_node->get_key(0));
    }
    parent.mark_dirty();

    // 4. 内部结点搬走的是孩子指针，孩子的父结点要改成 node。
    if (!node->is_leaf_page()) {
        update_child_parent(node, moved_child_index);
    }
}

/**
 * @brief 合并(Coalesce)函数是将node和其直接前驱进行合并，也就是和它左边的neighbor_node进行合并；
 * 假设node一定在右边。如果上层传入的index=0，说明node在左边，那么交换node和neighbor_node，保证node在右边；
 * 合并到左结点，实际上就是删除了右结点；
 *
 * @param neighbor_node sibling page of input "node"
 * @param node input from method coalesceOrRedistribute()
 * @param parent parent page of input "node"
 * @param index node在parent中的rid_idx
 * @param transaction 当前事务
 * @param held 自根到 node 的父结点的路径
 * @param idx node 在路径中的层号
 * @return true means parent node should be deleted, false means no deletion happend
 */
bool BPlusTree::coalesce(IndexNode& neighbor_node,
                         IndexNode& node,
                         IndexNode& parent,
                         int index,
                         Transaction* transaction,
                         std::vector<IndexNode>& held,
                         size_t idx) {
    // 统一约定：把右边的结点并入左边的结点，被删除的是右边的那个。
    //   index > 0：neighbor 是左兄弟、node 是右兄弟 → node（右）被删除。
    //   index == 0：node 是左兄弟、neighbor 是右兄弟 → neighbor（右）被删除。
    const bool node_is_left = (index == 0);
    IndexNode& left = node_is_left ? node : neighbor_node;
    IndexNode& right = node_is_left ? neighbor_node : node;
    const int right_index = node_is_left ? index + 1 : index;

    const int left_size = left->get_size();
    const int right_size = right->get_size();

    // 1. 把右边的键值对整体搬到左边的结点。
    if (right_size > 0) {
        left->insert_pairs(left_size, right->get_key(0), right->get_rid(0), right_size);
    }
    left.mark_dirty();

    // 2. 内部结点：被搬走的孩子要改父指针。
    if (!right->is_leaf_page()) {
        for (int i = 0; i < right_size; i++) {
            update_child_parent(left, left_size + i);
        }
    }

    // 3. 叶子结点：维护叶子链表，最右叶子也要同步更新。
    if (right->is_leaf_page()) {
        // right 在叶子链上的前驱就是 left（同一父结点下的相邻叶子在链上也相邻），
        // left 已经被本线程独占，因此只需要处理后继。
        unlink_leaf(right, left);
        page_id_t first_leaf = INDEX_LEAF_HEADER_PAGE;
        page_id_t last_leaf = INDEX_LEAF_HEADER_PAGE;
        read_leaf_endpoints(&first_leaf, &last_leaf);
        if (last_leaf == right->get_page_no()) {
            write_leaf_endpoints(first_leaf, left->get_page_no());
        }
    }

    const page_id_t deleted_page = right->get_page_no();

    // 4. 父结点中删除右边孩子的键值对。
    parent->erase_pair(right_index);
    parent.mark_dirty();

    // 5. 右边结点已被移出树：解除 pin 后回收页面，并更新文件头中的页面计数。
    right = IndexNode();
    buffer_pool_manager_->delete_page(PageId{.fd = file_descriptor_, .page_no = deleted_page});
    record_page_deletion();

    // 6. 父结点可能因此下溢，继续向上处理。
    if (parent->is_root_page()) {
        return adjust_root(parent, held, idx - 1);
    }
    if (parent->get_size() < parent->get_min_size()) {
        return coalesce_or_redistribute(parent, held, idx - 1, transaction);
    }
    return false;
}

/**
 * @brief 将索引扫描位置转换为表记录位置 Rid。
 *
 * @param position 叶子页号和页内槽号。
 * @return 对应索引项保存的 Rid。
 */
Rid BPlusTree::get_rid(const IndexPosition& position) const {
    IndexNode node = fetch_node(position.page_no);
    if (!node.valid() || position.slot_no < 0 || position.slot_no >= node->get_size()) {
        throw IndexEntryNotFoundError();
    }
    return *node->get_rid(position.slot_no);
}

/**
 * @brief 返回整棵树中第一个 key >= 目标 key 的索引项位置。
 *
 * @param key 目标 key
 * @return IndexPosition 可作为 IndexScan 的起点
 */
IndexPosition BPlusTree::lower_bound(const char* key) {
    std::scoped_lock lock{tree_latch_};
    if (is_empty()) {
        return leaf_end_locked();
    }
    auto located = find_leaf_page(key, IndexOperation::Find, nullptr, false, nullptr);
    IndexNode node = std::move(located.first);
    if (!node.valid()) {
        return leaf_end_locked();
    }

    while (node->get_size() > 0 &&
        compare_index_key(node->get_key(0), key, file_header_->column_types_, file_header_->column_lengths_) == 0) {
        if (node->get_prev_leaf() == INDEX_LEAF_HEADER_PAGE) {
            break;
        }
        IndexNode prev = fetch_node(node->get_prev_leaf());
        if (!prev.valid() || prev->get_size() == 0) {
            break;
        }
        if (compare_index_key(prev->get_key(prev->get_size() - 1), key, file_header_->column_types_,
                                file_header_->column_lengths_) < 0) {
            break;
        }
        node = std::move(prev);
    }

    const int slot = node->lower_bound(key);
    if (slot < node->get_size()) {
        return {.page_no = node->get_page_no(), .slot_no = slot};
    }

    const page_id_t next_page = node->get_next_leaf();
    if (next_page == INDEX_LEAF_HEADER_PAGE) {
        return leaf_end_locked();
    }
    return {.page_no = next_page, .slot_no = 0};
}

/**
 * @brief 返回整棵树中第一个 key > 目标 key 的索引项位置。
 *
 * @param key 目标 key
 * @return IndexPosition 可作为 IndexScan 的终点
 */
IndexPosition BPlusTree::upper_bound(const char* key) {
    std::scoped_lock lock{tree_latch_};
    if (is_empty()) {
        return leaf_end_locked();
    }
    auto located = find_leaf_page(key, IndexOperation::Find, nullptr, false, nullptr);
    IndexNode node = std::move(located.first);
    if (!node.valid()) {
        return leaf_end_locked();
    }

    const int slot = node->upper_bound(key);
    if (slot < node->get_size()) {
        return {.page_no = node->get_page_no(), .slot_no = slot};
    }

    // 本叶子里的 key 全部 <= 目标 key，答案在下一个叶子。
    const page_id_t next_page = node->get_next_leaf();
    if (next_page == INDEX_LEAF_HEADER_PAGE) {
        return leaf_end_locked();
    }
    return {.page_no = next_page, .slot_no = 0};
}

/**
 * @brief 指向最后一个叶子的最后一个结点的后一个
 * 用处在于可以作为IndexScan的最后一个
 *
 * @return IndexPosition
 */
IndexPosition BPlusTree::leaf_end() const {
    std::scoped_lock lock{tree_latch_};
    return leaf_end_locked();
}

/**
 * @brief 指向第一个叶子的第一个结点
 * 用处在于可以作为IndexScan的第一个
 *
 * @return IndexPosition
 */
IndexPosition BPlusTree::leaf_begin() const {
    std::scoped_lock lock{tree_latch_};
    // find_first = true：取叶子链表的最左端（key 被忽略）。
    auto located = find_leaf_page(nullptr, IndexOperation::Find, nullptr, true, nullptr);
    IndexNode node = std::move(located.first);
    if (!node.valid()) {
        // 空树：叶子链的首端仍是哨兵页。
        return {.page_no = INDEX_LEAF_HEADER_PAGE, .slot_no = 0};
    }
    return {.page_no = node->get_page_no(), .slot_no = 0};
}

/** @brief leaf_end 的无锁版本（调用方必须持有 tree_latch_）。 */
IndexPosition BPlusTree::leaf_end_locked() const {
    page_id_t last_leaf = INDEX_LEAF_HEADER_PAGE;
    read_leaf_endpoints(nullptr, &last_leaf);
    IndexNode node = fetch_node(last_leaf);
    if (!node.valid()) {
        throw InternalError("failed to fetch last leaf for index scan");
    }
    return {.page_no = last_leaf, .slot_no = node->get_size()};
}

IndexNode BPlusTree::fetch_node(page_id_t page_no) const {
    PageGuard guard = buffer_pool_manager_->fetch_page_guard(PageId{.fd = file_descriptor_, .page_no = page_no});
    return {file_header_.get(), std::move(guard)};
}

IndexNode BPlusTree::create_node() {
    PageId new_page_id = {.fd = file_descriptor_, .page_no = INVALID_PAGE_ID};
    PageGuard guard = buffer_pool_manager_->new_page_guard(&new_page_id);
    if (!guard) {
        return {};
    }
    // page_count_ 的修改都在 tree_latch_ 下完成。
    file_header_->page_count_++;
    IndexNode node{file_header_.get(), std::move(guard)};
    return node;
}

/**
 * @brief 同步祖先结点里保存的分隔 key。
 *
 * 内部结点的 key[i] 必须始终等于第 i 个孩子子树的最小 key；叶子的最小 key 变了，
 * 祖先就得跟着改。这里沿着已经取到页的路径自底向上逐层修正。
 *
 * @param node 最小 key 发生变化的结点（通常是叶子）。
 * @param held 自根到 node 的父结点的路径。
 * @param ancestor_count 需要同步的祖先层数（held[0..ancestor_count-1]）。
 */
void BPlusTree::update_ancestor_keys(IndexNode& node, std::vector<IndexNode>& held, size_t ancestor_count) {
    for (size_t j = ancestor_count; j > 0; --j) {
        IndexNode& child = (j == ancestor_count) ? node : held[j];
        IndexNode& parent = held[j - 1];
        const int child_index = parent->find_child(&child.node());
        if (memcmp(parent->get_key(child_index), child->get_key(0), file_header_->key_length_) != 0) {
            parent->set_key(child_index, child->get_key(0));
            parent.mark_dirty();
        }
    }
}

/**
 * @brief 把叶子从叶子链表中摘下来。
 *
 * @param leaf 被摘下来的叶子（右边的那个）。
 * @param prev_held leaf 在叶子链上的前驱（合并时的左结点）。
 * @note 调用方必须持有 tree_latch_。
 */
void BPlusTree::unlink_leaf(IndexNode& leaf, IndexNode& prev_held) {
    if (!leaf.valid() || !leaf->is_leaf_page()) {
        throw InternalError("unlink_leaf requires a valid leaf node");
    }

    const page_id_t next_page = leaf->get_next_leaf();

    // 前驱已经在手，直接把它的后继改到 leaf 的后继。
    prev_held->set_next_leaf(next_page);
    prev_held.mark_dirty();

    if (next_page != INDEX_LEAF_HEADER_PAGE) {
        IndexNode next = fetch_node(next_page);
        if (!next.valid()) {
            throw InternalError("unlink_leaf failed to fetch next leaf");
        }
        next->set_prev_leaf(prev_held->get_page_no());
        next.mark_dirty();
    } else {
        // leaf 原本是最后一个叶子：哨兵页的前驱要改成 prev_held。
        IndexNode sentinel = fetch_node(INDEX_LEAF_HEADER_PAGE);
        if (!sentinel.valid()) {
            throw InternalError("unlink_leaf failed to fetch the leaf sentinel");
        }
        sentinel->set_prev_leaf(prev_held->get_page_no());
        sentinel.mark_dirty();
    }
}

void BPlusTree::record_page_deletion() { file_header_->page_count_--; }

void BPlusTree::update_child_parent(IndexNode& node, int child_idx) {
    if (!node.valid() || node->is_leaf_page()) {
        return;
    }
    IndexNode child = fetch_node(node->value_at(child_idx));
    if (!child.valid()) {
        return;
    }
    child->set_parent_page_no(node->get_page_no());
    child.mark_dirty();
}

// ===========================================================================
//  叶子链表端点与根页号
//
//  粗粒度锁下这些字段只在 tree_latch_ 保护下读写，因此不需要单独的一把锁；
//  但 IndexScan（框架代码）会直接读 file_header_->last_leaf_，保留无锁的
//  只读辅助函数以兼容该调用方式。
// ===========================================================================

void BPlusTree::read_leaf_endpoints(page_id_t* first_leaf, page_id_t* last_leaf) const {
    if (first_leaf != nullptr) {
        *first_leaf = file_header_->first_leaf_;
    }
    if (last_leaf != nullptr) {
        *last_leaf = file_header_->last_leaf_;
    }
}

void BPlusTree::write_leaf_endpoints(page_id_t first_leaf, page_id_t last_leaf) {
    file_header_->first_leaf_ = first_leaf;
    file_header_->last_leaf_ = last_leaf;
}
