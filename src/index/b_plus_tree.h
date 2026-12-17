// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/config.h"
#include "common/defs.h"
#include "index_types.h"
#include "storage/page_guard.h"

class BufferPoolManager;
class DiskManager;
class Page;
struct PageId;
class Transaction;

/**
 * Lab2 作业记住两件事：
 *   1. `IndexNode node = fetch_node(p);` 然后 `node->...`，离开作用域即 unpin。
 *   2. `BPlusTreeNode` 是页内视图，通过 `node->` 使用，不要自己 new。
 */

/** @brief 查找叶节点时的操作类型。 */
enum class IndexOperation { Find, Insert, Delete };

/** @brief 结点 latch 的模式（粗粒度实现中保留以兼容 IndexNode 接口）。 */
enum class LatchMode { kNone, kShared, kExclusive };

/** @brief 按字段类型比较两个定长索引键。 */
int compare_index_key(const char* left, const char* right, ColType type, int column_length);

/** @brief 按列顺序比较两个复合索引键。 */
int compare_index_key(const char* left,
                      const char* right,
                      const std::vector<ColType>& column_types,
                      const std::vector<int>& column_lengths);

/**
 * @brief 页内视图：键、Rid、孩子页号。不拥有 Page，也不负责 pin。
 * @note 作业通过 `IndexNode::operator->` 使用。不要单独构造，也不要手动 unpin。
 */
class BPlusTreeNode {
    friend class BPlusTree;
    friend class IndexScan;

private:
    const IndexFileHeader* file_header_;  // 节点所在索引文件的元数据
    Page* page_;                          // 缓冲池中固定的页面
    IndexPageHeader* page_header_;        // 页面头
    char* keys_;                          // 连续存放的定长键
    Rid* rids_;                           // 与键位置一一对应的 Rid

public:
    BPlusTreeNode() = default;

    BPlusTreeNode(const IndexFileHeader* file_header, Page* page);

    int get_size() const noexcept { return page_header_->key_count; }

    void set_size(int size) { page_header_->key_count = size; }

    int get_max_size() const noexcept { return file_header_->tree_order_ + 1; }

    int get_min_size() const noexcept { return get_max_size() / 2; }

    int key_at(int i) const {
        int key;
        memcpy(&key, get_key(i), sizeof(key));
        return key;
    }

    /* 得到第i个孩子结点的page_no */
    page_id_t value_at(int i) const noexcept { return get_rid(i)->page_no; }

    page_id_t get_page_no() const noexcept;

    PageId get_page_id() const noexcept;

    page_id_t get_next_leaf() const noexcept { return page_header_->next_leaf_page; }

    page_id_t get_prev_leaf() const noexcept { return page_header_->previous_leaf_page; }

    page_id_t get_parent_page_no() const noexcept { return page_header_->parent_page; }

    bool is_leaf_page() const noexcept { return page_header_->is_leaf; }

    bool is_root_page() const noexcept { return get_parent_page_no() == INDEX_NO_PAGE; }

    void set_next_leaf(page_id_t page_no) { page_header_->next_leaf_page = page_no; }

    void set_prev_leaf(page_id_t page_no) { page_header_->previous_leaf_page = page_no; }

    void set_parent_page_no(page_id_t parent) { page_header_->parent_page = parent; }

    char* get_key(int key_idx) const {
        return keys_ + static_cast<std::ptrdiff_t>(key_idx) * file_header_->key_length_;
    }

    Rid* get_rid(int rid_idx) const { return &rids_[rid_idx]; }

    void set_key(int key_idx, const char* key) {
        memcpy(keys_ + static_cast<std::ptrdiff_t>(key_idx) * file_header_->key_length_, key,
               file_header_->key_length_);
    }

    void set_rid(int rid_idx, const Rid& rid) { rids_[rid_idx] = rid; }

    int lower_bound(const char* target) const;

    int upper_bound(const char* target) const;

    void insert_pairs(int pos, const char* key, const Rid* rid, int n);

    page_id_t internal_lookup(const char* key);

    bool leaf_lookup(const char* key, Rid** value);

    int insert(const char* key, const Rid& value);

    // 用于在结点中的指定位置插入单个键值对
    void insert_pair(int pos, const char* key, const Rid& rid) { insert_pairs(pos, key, &rid, 1); }

    void erase_pair(int pos);

    int remove(const char* key, const Rid& rid);

    /**
     * @brief used in internal node to remove the last key in root node, and return the last child
     *
     * @return the last child
     */
    page_id_t remove_and_return_only_child();

    /**
     * @brief 由parent调用，寻找child，返回child在parent中的rid_idx∈[0,page_hdr->key_count)
     * @param child
     * @return int
     */
    int find_child(const BPlusTreeNode* child) const;
};

/**
 * @brief Lab2 进页句柄：离开作用域即 unpin。
 * @note `operator->` 得到页内视图 `BPlusTreeNode`。
 */
class IndexNode {
public:
    IndexNode() noexcept = default;
    IndexNode(const IndexFileHeader* file_header, PageGuard guard) : guard_(std::move(guard)) {
        if (guard_) {
            view_ = BPlusTreeNode(file_header, guard_.get());
        }
    }

    /**
     * @brief 带 latch 的结点句柄：构造时获取 latch，析构时自动释放。
     *
     * 成员按声明逆序析构，因此 latch 先于 pin 释放，
     * 不会出现"页面已经归还缓冲池但 latch 仍然生效"的窗口。
     */
    IndexNode(const IndexFileHeader* file_header, PageGuard guard, std::shared_mutex& latch, LatchMode mode)
        : guard_(std::move(guard)) {
        if (guard_) {
            view_ = BPlusTreeNode(file_header, guard_.get());
            if (mode == LatchMode::kShared) {
                shared_latch_ = std::shared_lock<std::shared_mutex>(latch);
            } else if (mode == LatchMode::kExclusive) {
                unique_latch_ = std::unique_lock<std::shared_mutex>(latch);
            }
            latch_ = &latch;
        }
    }

    IndexNode(IndexNode&& other) noexcept
        : guard_(std::move(other.guard_)),
          view_(other.view_),
          latch_(other.latch_),
          shared_latch_(std::move(other.shared_latch_)),
          unique_latch_(std::move(other.unique_latch_)) {
        other.latch_ = nullptr;
        other.view_ = BPlusTreeNode();
    }

    IndexNode& operator=(IndexNode&& other) noexcept {
        if (this != &other) {
            // 先释放自己持有的 latch，避免与新 latch 互斥时自锁。
            unique_latch_ = std::unique_lock<std::shared_mutex>{};
            shared_latch_ = std::shared_lock<std::shared_mutex>{};
            guard_ = std::move(other.guard_);
            view_ = other.view_;
            latch_ = other.latch_;
            shared_latch_ = std::move(other.shared_latch_);
            unique_latch_ = std::move(other.unique_latch_);
            other.latch_ = nullptr;
            other.view_ = BPlusTreeNode();
        }
        return *this;
    }

    IndexNode(const IndexNode&) = delete;
    IndexNode& operator=(const IndexNode&) = delete;

    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(guard_); }
    BPlusTreeNode* operator->() noexcept { return &view_; }
    const BPlusTreeNode* operator->() const noexcept { return &view_; }
    BPlusTreeNode& node() noexcept { return view_; }
    const BPlusTreeNode& node() const noexcept { return view_; }
    void mark_dirty() noexcept { guard_.mark_dirty(); }

    /** @brief 当前结点是否持有 latch。 */
    [[nodiscard]] bool latched() const noexcept { return shared_latch_.owns_lock() || unique_latch_.owns_lock(); }

    /** @brief 当前结点是否持有独占（写）latch。 */
    [[nodiscard]] bool holds_exclusive_latch() const noexcept { return unique_latch_.owns_lock(); }

    /**
     * @brief 提前释放 latch，但继续持有 pin。
     *
     * 蟹行协议里向下走到孩子之后，父结点如果已经"安全"就可以先放手；
     * 这里保留 pin 是为了让调用方还能安全地读取父结点。
     */
    void release_latch() noexcept {
        unique_latch_ = std::unique_lock<std::shared_mutex>{};
        shared_latch_ = std::shared_lock<std::shared_mutex>{};
        latch_ = nullptr;
    }

    /**
     * @brief 释放当前 latch，改为获取另一个 latch。
     *
     * 用于"先放手、再回头拿"的场景（例如换根之后重新走一遍路径）。
     * 注意：relatch 之前必须保证当前 latch 已经不再需要。
     */
    void relatch(std::shared_mutex& latch, LatchMode mode) {
        release_latch();
        if (mode == LatchMode::kShared) {
            shared_latch_ = std::shared_lock<std::shared_mutex>(latch);
        } else if (mode == LatchMode::kExclusive) {
            unique_latch_ = std::unique_lock<std::shared_mutex>(latch);
        }
        latch_ = &latch;
    }

    /** @brief 交出 pin。 */
    [[nodiscard]] PageGuard release() noexcept {
        view_ = BPlusTreeNode();
        return std::move(guard_);
    }

private:
    PageGuard guard_;
    BPlusTreeNode view_{};
    std::shared_mutex* latch_{nullptr};
    std::shared_lock<std::shared_mutex> shared_latch_{};
    std::unique_lock<std::shared_mutex> unique_latch_{};
};

/**
 * @brief 管理一个索引文件中的 B+ 树。
 * @note 拥有 IndexFileHeader，但不拥有磁盘管理器和缓冲池管理器。
 */
class BPlusTree {
    friend class IndexScan;
    friend class IndexManager;
    friend class BPlusTreeInvariantChecker;

private:
    DiskManager* disk_manager_;                     ///< 非拥有指针。
    BufferPoolManager* buffer_pool_manager_;        ///< 非拥有指针。
    int file_descriptor_;                           ///< 索引文件描述符。
    std::unique_ptr<IndexFileHeader> file_header_;  ///< 独占的内存文件头副本。

    /**
     * @brief 整棵树一把互斥锁（粗粒度并发）。
     *
     * 查找、插入、删除互斥。对应实验任务 4 的"方法一：粗粒度并发"，
     * 实现方式类似于实验一的缓冲池管理器的并发控制。
     *
     * 锁的粒度覆盖整棵树，因此树的结构（父子关系、叶子链表）在整个操作期间
     * 保持稳定：不需要乐观并发的两段式下行，也不需要逐结点的读写锁。
     */
    mutable std::mutex tree_latch_;

public:
    BPlusTree(DiskManager* disk_manager, BufferPoolManager* buffer_pool_manager, int file_descriptor);

    ~BPlusTree() = default;

    // for search
    bool get_value(const char* key, std::vector<Rid>* result, Transaction* transaction);

    /**
     * @brief 定位目标 key 所在的叶子结点：内部结点路由与叶子链左端定位的唯一入口。
     *
     * @param key 目标 key；find_first = true 时忽略。
     * @param operation 操作类型（粗粒度单锁下无需区分）。
     * @param transaction 事务指针（当前实现未使用）。
     * @param find_first true = 从叶子链表最左端开始定位（leaf_begin 用）。
     * @param[out] path 可选：根 → 叶子父结点的祖先链；插入/删除用它向上传播分隔 key。
     * @return {目标叶子结点, 是否仍持有根锁}。粗粒度单锁下没有"根锁"概念，恒为 false。
     * @note 调用方必须持有 tree_latch_。本函数不自己加锁——否则会与调用方持有的
     *       同一把锁自死锁（std::mutex 不可重入）。
     */
    std::pair<IndexNode, bool> find_leaf_page(const char* key,
                                              IndexOperation operation,
                                              Transaction* transaction,
                                              bool find_first = false,
                                              std::vector<IndexNode>* path = nullptr) const;

    // for insert
    page_id_t insert_entry(const char* key, const Rid& value, Transaction* transaction);

    IndexNode split(IndexNode& node);

    void insert_into_parent(IndexNode& old_node,
                            const char* key,
                            IndexNode& new_node,
                            Transaction* transaction,
                            std::vector<IndexNode>& held,
                            size_t idx);

    // for delete
    bool delete_entry(const char* key, const Rid& rid, Transaction* transaction);

    bool coalesce_or_redistribute(IndexNode& node,
                                   std::vector<IndexNode>& held,
                                   size_t idx,
                                   Transaction* transaction = nullptr);

    bool adjust_root(IndexNode& old_root_node, std::vector<IndexNode>& held, size_t idx);

    void redistribute(IndexNode& neighbor_node, IndexNode& node, IndexNode& parent, int index);

    bool coalesce(IndexNode& neighbor_node,
                  IndexNode& node,
                  IndexNode& parent,
                  int index,
                  Transaction* transaction,
                  std::vector<IndexNode>& held,
                  size_t idx);

    IndexPosition lower_bound(const char* key);

    IndexPosition upper_bound(const char* key);

    IndexPosition leaf_end() const;

    IndexPosition leaf_begin() const;

    [[nodiscard]] IndexNode fetch_node(page_id_t page_no) const;
    [[nodiscard]] IndexNode create_node();

    void update_ancestor_keys(IndexNode& node, std::vector<IndexNode>& held, size_t ancestor_count);

    void unlink_leaf(IndexNode& leaf, IndexNode& prev_held);

    void record_page_deletion();

    void update_child_parent(IndexNode& node, int child_idx);

    Rid get_rid(const IndexPosition& position) const;

    /** @brief 该索引是否施加唯一约束。 */
    [[nodiscard]] bool is_unique() const { return file_header_ != nullptr && file_header_->unique_; }

    [[nodiscard]] int file_descriptor() const noexcept { return file_descriptor_; }

private:
    void set_root_page(page_id_t root) { file_header_->root_page_ = root; }
    [[nodiscard]] bool is_empty() const { return file_header_->root_page_ == INDEX_NO_PAGE; }

    // ---------- 粗粒度并发辅助 ----------

    /**
     * @brief 在叶子链上向左查找 (key, rid)。
     * @param start_leaf 起始叶子（下行路由到的那一个）。
     * @param[out] target_leaf 命中时为目标叶子页号。
     * @param[out] target_index 命中时为目标在叶子中的槽号。
     * @note 调用方应持有 tree_latch_，叶子链在查找期间是稳定的。
     */
    bool find_in_leaf_chain(page_id_t start_leaf,
                            const char* key,
                            const Rid& rid,
                            page_id_t* target_leaf,
                            int* target_index);

    /** @brief 建立根叶子；返回 false 表示树不为空。 */
    bool create_root_leaf(const char* key, const Rid& value);

    /** @brief 读取叶子链表的两个端点。 */
    void read_leaf_endpoints(page_id_t* first_leaf, page_id_t* last_leaf) const;

    /** @brief 更新叶子链表的两个端点。 */
    void write_leaf_endpoints(page_id_t first_leaf, page_id_t last_leaf);

    /** @brief leaf_end 的无锁版本（调用方必须持有 tree_latch_）。 */
    [[nodiscard]] IndexPosition leaf_end_locked() const;

    /** @brief 在结点中查找 (key, rid) 的下标；找不到返回 -1。 */
    [[nodiscard]] int find_entry(const BPlusTreeNode& node, const char* key, const Rid& rid) const;

    /** @brief 目标落在另一个叶子（跨父结点的重复 key）时的删除。 */
    bool delete_cross_leaf(const char* key, const Rid& rid, page_id_t target_leaf);
};
