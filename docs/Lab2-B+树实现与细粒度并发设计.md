# Lab2 索引管理：B+ 树实现与细粒度并发设计

> 本文记录 `src/index/b_plus_tree.{h,cpp}` 从"空壳函数"到"完整实现 + 细粒度并发（蟹行协议）"的
> 全部推导过程、设计取舍、踩过的坑与验证结果。
>
> 仓库：`/home/shiyanleo/rucbase-lab`（RUCBase Lab2）
> 规范来源：`docs/RUCBase-Lab2[索引管理].md`、`src/test/index/b_plus_tree_invariant_checker.cpp`
>
> **代码约定**：第二、三章中出现的**完整函数 / 完整类**代码块均为
> `src/index/b_plus_tree.cpp` / `src/index/b_plus_tree.h` 的**原文抽取**（未做改写或省略），
> 可与源码逐字对照阅读；正文中另有少量明确标注为"伪代码／示意"的片段，仅用于说明调用关系。

---

## 目录

1. [硬约束：先读懂规范](#一硬约束先读懂规范)
2. [第一阶段：算法实现](#二第一阶段算法实现)
3. [第二阶段：细粒度并发（蟹行协议）](#三第二阶段细粒度并发蟹行协议)
4. [调试过程中定位并修复的问题](#四调试过程中定位并修复的问题)
5. [锁序分析与 TSan 结论](#五锁序分析与-tsan-结论)
6. [验证结果](#六验证结果)
7. [已知限制与可改进方向](#七已知限制与可改进方向)
8. [附录：最终代码结构索引](#八附录最终代码结构索引)
9. [改动清单与逐函数说明（git 检索）](#九改动清单与逐函数说明git-检索)

---

## 一、硬约束：先读懂规范

索引页布局是这个作业所有实现的出发点，**先确认规范再写代码**，否则后面全是返工。

### 1.1 内部结点的 key 语义

规范（`docs/RUCBase-Lab2[索引管理].md` 第 60 行）与不变式检查器
（`src/test/index/b_plus_tree_invariant_checker.cpp`）共同定义了布局：

- 内部结点的 `key[i]` **等于第 i 个孩子子树的最小 key**；
- 键数组与 Rid 数组下标一一对应，**孩子数 == key 数**（`value_at(i)` 就是 `rid[i].page_no`）；
- `max_size = tree_order + 1`，`min_size = max_size / 2`；
- 任意结点 `size < max_size`；非根结点 `size >= min_size`；内部根至少 2 个孩子；
- `page_count_ == 可达页数 + 2`（额外的两页是文件头页 0 与叶子哨兵页 1）；
- 叶子哨兵页的 `prev/next` 分别指向链尾/链首，链上相邻叶子的 prev/next 必须互指。

这个布局有两个后果，后面所有设计都绕不开：

1. **父结点里的分隔 key 会随孩子内容变化而变化**（孩子最小 key 变了，父结点必须同步改）。
   这正是蟹行协议"能不能放开祖先"的核心判据。
2. **路由结果不是稳定的**：`upper_bound` 选出的"最后一个 key <= 目标 key 的孩子"，
   在兄弟结点最小 key 变化时可能指向不同的孩子。

### 1.2 分裂后新结点的插入位置

规范第 275 行：新结点插到父结点里**指向 old_node 的孩子指针之后**，即下标 `idx + 1`。
第一阶段实现时发现骨架代码写的是 `idx`，会导致父结点的 key 与孩子错位，必须修正。

### 1.3 删除流程

规范第 327–371 行给出删除的标准流程：删叶子 → 若删掉的是最小 key 则同步父结点分隔 key →
若下溢则与兄弟重分配或合并 → 父结点也可能下溢，递归向上 → 根结点只剩一个孩子则收缩树高。

---

## 二、第一阶段：算法实现

第一阶段的目标是：把骨架里 8 个空壳函数实现出来，并让单线程测试全绿。

### 2.1 `insert_entry`

思路分成五步，每一步都对应一个必须处理的边界：

1. **空树**：没有根结点 ⇒ 新建一个根叶子，并把它挂到哨兵页上
   （哨兵 `prev`/`next` 都指向它，文件头的 `first_leaf_`/`last_leaf_` 也指向它）。
2. **唯一索引的重复检查必须在任何修改之前完成**：先探测 + `leaf_lookup`，
   命中就抛 `DuplicateKeyError`，此时树完全没被改动（不变式检查器会验证这一点）。
3. **定位叶子**：`find_leaf_page` 走标准路由（`upper_bound`）。
4. **插入**：`BPlusTreeNode::insert` 用 `upper_bound` 定位，保证相同 key 的新记录排在已有记录之后。
5. **分裂与向上传播**：叶子 `size == max_size` 时分裂，把新结点的最小 key 插到父结点，
   父结点满了继续分裂、继续向上，直到根。

**`insert_entry`**（`src/index/b_plus_tree.cpp`）：

```cpp
page_id_t BPlusTree::insert_entry(const char* key, const Rid& value, Transaction* /*transaction*/) {
    for (int attempt = 0; attempt < 4096; ++attempt) {
        // 1. 探测阶段：只读下行，拿到路径与叶子快照。
        PathInfo path;
        LeafProbe probe;
        if (!probe_path(key, nullptr, &path, &probe)) {
            // 空树：新建一个根叶子（建根是结构变化，需要结构锁）。
            std::scoped_lock structure(structure_latch_);
            if (!create_root_leaf(key, value)) {
                continue;  // 别的线程已经建好了
            }
            return read_root_page();
        }

        // 2. 判断本次插入会不会改变树的结构。
        const bool need_structure = (probe.size + 1 >= probe.max_size) || probe.key_less_than_min;
        if (need_structure) {
            // 结构变化：整次操作放到结构锁下，树的结构在期间保持稳定。
            std::scoped_lock structure(structure_latch_);
            PathInfo locked_path;
            LeafProbe locked_probe;
            if (!probe_path(key, nullptr, &locked_path, &locked_probe)) {
                if (!create_root_leaf(key, value)) {
                    continue;
                }
                return read_root_page();
            }
            return insert_locked(key, value, locked_path);
        }

        // 3. 局部插入：只动一个叶子，祖先的锁在确认安全后立刻放开。
        page_id_t result = INDEX_NO_PAGE;
        if (insert_local(key, value, path, &result)) {
            return result;
        }
        // 4. 状态变了（叶子被别的线程塞满 / 路径被改写）→ 重新来一次。
    }
    throw InternalError("BPlusTree: insert_entry did not converge");
}
```

**`insert_local`**（`src/index/b_plus_tree.cpp`）：

```cpp
bool BPlusTree::insert_local(const char* key, const Rid& value, const PathInfo& path, page_id_t* result) {
    std::vector<IndexNode> held;
    IndexNode leaf;
    if (descend_write(key, path, SearchKind::kInsert, /*leaf_min_stable=*/true, /*keep_ancestors=*/false, &held,
                      &leaf) != DescendStatus::kOk) {
        return false;
    }
    if (!leaf.valid()) {
        return false;
    }
    // 叶子已经装不下了 → 需要分裂 → 走结构锁路径。
    if (leaf->get_size() + 1 >= leaf->get_max_size()) {
        return false;
    }
    // 唯一索引的重复检查必须在任何修改之前完成，此时树还没有被改动。
    if (is_unique()) {
        Rid* found = nullptr;
        if (leaf->leaf_lookup(key, &found)) {
            throw DuplicateKeyError();
        }
    }
    // 叶子的最小 key 不能变，否则祖先里保存的分隔 key 就得跟着改。
    if (leaf->get_size() > 0 &&
        compare_index_key(key, leaf->get_key(0), file_header_->column_types_, file_header_->column_lengths_) < 0) {
        return false;  // 走结构锁路径（那里会一路持有祖先）
    }
    // 蟹行：孩子的最小 key 不会变，祖先的锁可以全部放开。
    release_path(&held, 0);
    leaf->insert(key, value);
    leaf.mark_dirty();
    *result = leaf->get_page_no();
    return true;
}
```

**`insert_locked`**（`src/index/b_plus_tree.cpp`）：

```cpp
page_id_t BPlusTree::insert_locked(const char* key, const Rid& value, const PathInfo& path) {
    std::vector<IndexNode> held;
    IndexNode leaf;
    if (descend_write(key, path, SearchKind::kInsert, /*leaf_min_stable=*/true, /*keep_ancestors=*/true, &held,
                      &leaf) != DescendStatus::kOk) {
        throw InternalError("BPlusTree: insert_locked: the path changed under the structure latch");
    }
    if (is_unique()) {
        Rid* found = nullptr;
        if (leaf->leaf_lookup(key, &found)) {
            throw DuplicateKeyError();
        }
    }
    leaf->insert(key, value);
    leaf.mark_dirty();
    // 插入的 key 可能成为该叶子的最小 key，此时祖先里保存的分隔 key 必须同步更新。
    // 必须在分裂之前同步：分裂可能让父结点一分为二，届时叶子所在的父结点就换人了。
    update_ancestor_keys(leaf, held, held.size());
    if (leaf->get_size() >= leaf->get_max_size()) {
        IndexNode new_node = split(leaf);
        insert_into_parent(leaf, new_node->get_key(0), new_node, nullptr, held, held.size());
    }
    return leaf->get_page_no();
}
```

**`split`**（`src/index/b_plus_tree.cpp`）：

```cpp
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
            IndexNode next_leaf = fetch_node_latched(next_page, LatchMode::kExclusive);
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
            IndexNode headerpage = fetch_node_latched(INDEX_LEAF_HEADER_PAGE, LatchMode::kExclusive);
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
```

**`insert_into_parent`**（`src/index/b_plus_tree.cpp`）：

```cpp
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
        write_root_page(new_root->get_page_no());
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
```


### 2.2 `delete_entry`

难点是**同一个 key 可能跨多个叶子**（非唯一索引），而路由只能到最右那一个叶子。
做法是沿叶子链**向左回溯**：当前叶子删不掉且其最大 key 仍 >= 目标 key 时，
就跳到前驱叶子继续找。

顺序上有个坑：**必须先同步祖先分隔 key，再做合并**。如果先合并，父结点的孩子下标会变，
再回头找"自己是父结点的第几个孩子"就对不上了。

**`delete_entry`**（`src/index/b_plus_tree.cpp`）：

```cpp
bool BPlusTree::delete_entry(const char* key, const Rid& rid, Transaction* /*transaction*/) {
    for (int attempt = 0; attempt < 4096; ++attempt) {
        // 1. 探测阶段。
        PathInfo path;
        LeafProbe probe;
        if (!probe_path(key, &rid, &path, &probe)) {
            return false;  // 空树
        }

        // 2. 目标不在路由到的叶子里：可能是跨叶子的重复 key，也可能根本不存在。
        //    统一放到结构锁下处理：结构锁下叶子链是稳定的，沿链向左回溯的结果可靠。
        if (probe.target_index < 0) {
            std::scoped_lock structure(structure_latch_);
            page_id_t target_page = INDEX_NO_PAGE;
            int target_index = -1;
            if (!find_in_leaf_chain(probe.target_leaf, key, rid, &target_page, &target_index)) {
                return false;
            }
            return delete_cross_leaf(key, rid, target_page);
        }

        // 3. 判断本次删除会不会改变树的结构（下溢，或者最小 key 变化要同步祖先）。
        //    另外：目标落在另一个叶子（重复 key 跨叶子）时也必须走结构锁路径，
        //    因为局部分支只会下降到“路由到的那一个叶子”。
        const bool cross_leaf = (probe.target_leaf != path.pages.back());
        const bool need_structure = cross_leaf || (probe.size - 1 < probe.min_size) || (probe.target_index == 0);
        if (need_structure) {
            std::scoped_lock structure(structure_latch_);
            PathInfo locked_path;
            LeafProbe locked_probe;
            if (!probe_path(key, &rid, &locked_path, &locked_probe)) {
                return false;
            }
            return delete_locked(key, rid, locked_path, locked_probe);
        }

        // 4. 局部删除：只动一个叶子。
        if (delete_local(key, rid, path, probe)) {
            return true;
        }
        // 5. 状态变了 → 重新来一次。
    }
    throw InternalError("BPlusTree: delete_entry did not converge");
}
```

**`delete_local`**（`src/index/b_plus_tree.cpp`）：

```cpp
bool BPlusTree::delete_local(const char* key, const Rid& rid, const PathInfo& path, const LeafProbe& probe) {
    std::vector<IndexNode> held;
    IndexNode leaf;
    if (descend_write(key, path, SearchKind::kDelete, /*leaf_min_stable=*/probe.target_index != 0,
                      /*keep_ancestors=*/false, &held, &leaf) != DescendStatus::kOk) {
        return false;
    }
    if (!leaf.valid()) {
        return false;
    }
    // 重新确认目标还在同一个位置，并且删掉它不会引起下溢。
    const int idx = find_entry(leaf.node(), key, rid);
    if (idx < 0 || idx == 0) {
        return false;  // 目标没了 / 目标是最小 key（要改祖先）→ 走结构锁路径
    }
    if (leaf->get_size() - 1 < leaf->get_min_size()) {
        return false;  // 会下溢 → 走结构锁路径
    }
    // 蟹行：叶子最小 key 不会变，祖先的锁可以全部放开。
    release_path(&held, 0);
    leaf->remove(key, rid);
    leaf.mark_dirty();
    return true;
}
```

**`delete_locked`**（`src/index/b_plus_tree.cpp`）：

```cpp
bool BPlusTree::delete_locked(const char* key, const Rid& rid, const PathInfo& path, const LeafProbe& probe) {
    if (probe.target_index < 0) {
        // 目标不在路由到的叶子里：沿叶子链向左回溯（结构锁下链是稳定的）。
        page_id_t target_page = INDEX_NO_PAGE;
        int target_index = -1;
        if (!find_in_leaf_chain(path.pages.back(), key, rid, &target_page, &target_index)) {
            return false;  // 目标不存在
        }
        return delete_cross_leaf(key, rid, target_page);
    }
    if (probe.target_leaf != path.pages.back()) {
        // 目标落在另一个叶子（重复 key 跨父结点）→ 单独处理。
        return delete_cross_leaf(key, rid, probe.target_leaf);
    }

    std::vector<IndexNode> held;
    IndexNode leaf;
    if (descend_write(key, path, SearchKind::kDelete, /*leaf_min_stable=*/probe.target_index != 0,
                      /*keep_ancestors=*/true, &held, &leaf) != DescendStatus::kOk) {
        throw InternalError("BPlusTree: delete_locked: the path changed under the structure latch");
    }
    const int idx = find_entry(leaf.node(), key, rid);
    if (idx < 0) {
        return false;
    }
    leaf->remove(key, rid);
    leaf.mark_dirty();
    // 删掉的正好是最小 key：父结点里保存的分隔 key 要同步更新。
    if (idx == 0) {
        update_ancestor_keys(leaf, held, held.size());
    }
    // 删除后可能下溢：根结点收缩树高，非根结点合并或重分配。
    if (leaf->is_root_page()) {
        adjust_root(leaf, held, held.size());
    } else if (leaf->get_size() < leaf->get_min_size()) {
        coalesce_or_redistribute(leaf, held, held.size(), nullptr);
    }
    return true;
}
```


### 2.3 `coalesce_or_redistribute`

- 根结点不需要合并/重分配，只需 `adjust_root` 收缩树高；
- 非根：取父结点，用 `find_child` 找到自己在父结点中的下标；
- 兄弟优先取**前驱**（下标 0 时取后继）；
- `自己 + 兄弟 >= 2 * min_size` ⇒ 重分配，否则合并。

**`coalesce_or_redistribute`**（`src/index/b_plus_tree.cpp`）：

```cpp
bool BPlusTree::coalesce_or_redistribute(IndexNode& node, std::vector<IndexNode>& held, size_t idx, Transaction* transaction) {
    // 1. 根结点不需要合并或重分配，只需要处理树高收缩。
    if (node->is_root_page()) {
        return adjust_root(node, held, idx);
    }

    // 2. 取父结点，并确定 node 在父结点中的位置。
    IndexNode& parent = held[idx - 1];
    const int index = parent->find_child(&node.node());

    // 3. 兄弟结点优先取前驱；没有前驱时取后继。
    const page_id_t sibling_page = parent->value_at(index > 0 ? index - 1 : index + 1);
    const page_id_t node_page = node->get_page_no();

    // 叶子锁的全局顺序统一为“页号从小到大”：分裂时是“左 -> 右”，
    // 这里也必须按同样的顺序拿兄弟，否则两个线程会互相等待。
    // node 来自下行路径，它的页号可能比兄弟小，所以要先放开再按序重新获取。
    IndexNode neighbor;
    if (sibling_page < node_page) {
        node.release_latch();
        neighbor = fetch_node_latched(sibling_page, LatchMode::kExclusive);
        if (!neighbor.valid()) {
            throw InternalError("BPlusTree: cannot fetch sibling node");
        }
        node.relatch(node_latch(node_page), LatchMode::kExclusive);
    } else {
        neighbor = fetch_node_latched(sibling_page, LatchMode::kExclusive);
        if (!neighbor.valid()) {
            throw InternalError("BPlusTree: cannot fetch sibling node");
        }
    }

    // 放开 node 的那段时间里，它可能被并发写入过，这里重新确认它是否仍然下溢。
    if (node->get_size() >= node->get_min_size()) {
        return false;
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
```


### 2.4 `adjust_root`

- 内部根只剩一个孩子 ⇒ 孩子升为新根（`parent_page = NO_PAGE`，`root_page_ = child`）；
- 叶子根被删空 ⇒ 整棵树变空（`root_page_ = NO_PAGE`，首尾叶子都指向哨兵）；
- 两种情况都要**先解除 pin 再 `delete_page`**（`BufferPoolManager::delete_page` 要求 `pin_count == 0`），
  同时 `page_count_--`。

**`adjust_root`**（`src/index/b_plus_tree.cpp`）：

```cpp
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
        // 父指针只在结构锁下被读写，因此不需要再给孩子单独加锁
        // （这个孩子很可能就是调用方已经持有的结点）。
        IndexNode child = fetch_node(child_page);
        if (!child.valid()) {
            throw InternalError("BPlusTree: cannot fetch the only child of the root");
        }
        child->set_parent_page_no(INDEX_NO_PAGE);
        child.mark_dirty();
        write_root_page(child_page);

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
    write_root_page(INDEX_NO_PAGE);
    write_leaf_endpoints(INDEX_LEAF_HEADER_PAGE, INDEX_LEAF_HEADER_PAGE);
    IndexNode sentinel = fetch_node_latched(INDEX_LEAF_HEADER_PAGE, LatchMode::kExclusive);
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
```


### 2.5 `redistribute`

- 下标 > 0：兄弟是前驱 ⇒ 把兄弟的**最后一个**键值对搬到自己的**开头**；
- 下标 == 0：兄弟是后继 ⇒ 把兄弟的**第一个**键值对搬到自己的**末尾**；
- 搬完要同步父结点里的两个分隔 key；
- 内部结点搬的是孩子指针，孩子的 `parent_page` 要改成自己。

**`redistribute`**（`src/index/b_plus_tree.cpp`）：

```cpp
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
```


### 2.6 `coalesce`

统一约定：**把右边的结点并入左边的，右边的被删除**。
下标 == 0 时先交换，保证"node 在右"。
然后：搬键值对 → 改被搬走孩子的父指针 → 维护叶子链表 → 父结点删掉右孩子的条目 →
回收右结点页面 → 父结点若也下溢则递归。

**`coalesce`**（`src/index/b_plus_tree.cpp`）：

```cpp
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
```


### 2.7 `lower_bound` / `upper_bound`（树级）

返回位置必须能和 `IndexScan::next()` 产生的位置直接比较，所以有两条规范：

- 若答案落在某个**非最后**叶子的末尾（`slot_no == size`），要归一化成**下一个叶子的 0 号槽**；
- 若所有 key 都小于目标，返回 `leaf_end()`。

同样要处理"同一个 key 跨叶子"：先向左回溯到第一个可能的叶子再定位。

**`lower_bound`**（`src/index/b_plus_tree.cpp`）：

```cpp
IndexPosition BPlusTree::lower_bound(const char* key) {
    if (is_empty()) {
        return leaf_end();
    }
    IndexNode node = descend_read(key);
    if (!node.valid()) {
        return leaf_end();
    }

    // 同一个 key 可能分布在多个相邻叶子中，"第一个 >= key"的索引项可能在更左边的叶子里，
    // 因此只要前驱叶子的最大 key 仍然 >= key，就继续向左回溯。
    while (node->get_prev_leaf() != INDEX_LEAF_HEADER_PAGE) {
        IndexNode prev = prev_leaf_checked(node);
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

    // 本叶子里的 key 全部小于目标 key，答案在下一个叶子。
    const page_id_t next_page = node->get_next_leaf();
    if (next_page == INDEX_LEAF_HEADER_PAGE) {
        return leaf_end();
    }
    return {.page_no = next_page, .slot_no = 0};
}
```

**`upper_bound`**（`src/index/b_plus_tree.cpp`）：

```cpp
IndexPosition BPlusTree::upper_bound(const char* key) {
    if (is_empty()) {
        return leaf_end();
    }
    IndexNode node = descend_read(key);
    if (!node.valid()) {
        return leaf_end();
    }

    // 与 lower_bound 同样的回溯：前驱叶子的最大 key 仍然 > key 时，答案在更左边。
    while (node->get_prev_leaf() != INDEX_LEAF_HEADER_PAGE) {
        IndexNode prev = prev_leaf_checked(node);
        if (!prev.valid() || prev->get_size() == 0) {
            break;
        }
        if (compare_index_key(prev->get_key(prev->get_size() - 1), key, file_header_->column_types_,
                              file_header_->column_lengths_) <= 0) {
            break;
        }
        node = std::move(prev);
    }

    const int slot = node->upper_bound(key);
    if (slot < node->get_size()) {
        return {.page_no = node->get_page_no(), .slot_no = slot};
    }

    // 本叶子里的 key 全部 <= 目标 key，答案在下一个叶子。
    const page_id_t next_page = node->get_next_leaf();
    if (next_page == INDEX_LEAF_HEADER_PAGE) {
        return leaf_end();
    }
    return {.page_no = next_page, .slot_no = 0};
}
```


### 2.8 为让代码能工作而做的框架既有修正

这些是骨架里原本就有的 bug，不改则整个文件编译不过或行为错误：

| 位置 | 问题 | 修正 |
|---|---|---|
| `get_value` | `node->leaf_lookup(key, value)` 少一层 `&`，指针层级错误 | 改为 `&value` |
| `insert_into_parent` | 新结点插到 `idx` | 改为 `idx + 1`（规范第 275 行） |
| `insert_into_parent` | 父结点分裂条件 `> max_size` | 改为 `>= max_size` |
| `split()` | 分裂出最后一个叶子时没更新哨兵前驱 | 补上哨兵 `set_prev_leaf(new_node)` |

---

## 三、第二阶段：细粒度并发（蟹行协议）

### 3.1 为什么必须自己建 latch

框架的存储层只有 `BufferPoolManager` 的一把**全局** `latch_`（保护页表），
`Page` 本身没有任何 latch。也就是说：**缓冲池不提供页级锁**，细粒度并发必须在索引层自己实现。

所以第一件事是给每个索引页配一把读写锁：

**`src/index/b_plus_tree.h`**：

```cpp
    /**
     * @brief 每个索引页一个读写锁，实现细粒度并发（蟹行协议）。
     *
     * 页号在该索引文件生命周期内不会被复用，所以按页号缓存锁对象是安全的；
     * 用 unique_ptr 存放，保证哈希表扩容时锁对象本身不会被移动。
     */
    mutable std::mutex latch_table_latch_;
    std::unordered_map<page_id_t, std::unique_ptr<std::shared_mutex>> node_latches_;
```

**`src/index/b_plus_tree.cpp`**：

```cpp
std::shared_mutex& BPlusTree::node_latch(page_id_t page_no) {
    std::scoped_lock lock{latch_table_latch_};
    auto iter = node_latches_.find(page_no);
    if (iter == node_latches_.end()) {
        iter = node_latches_.emplace(page_no, std::make_unique<std::shared_mutex>()).first;
    }
    return *iter->second;
}

IndexNode BPlusTree::fetch_node_latched(page_id_t page_no, LatchMode mode) {
    PageGuard guard = buffer_pool_manager_->fetch_page_guard(PageId{.fd = file_descriptor_, .page_no = page_no});
    if (!guard) {
        return {};
    }
    return {file_header_.get(), std::move(guard), node_latch(page_no), mode};
}

```

- 用 `unique_ptr` 存放 ⇒ 哈希表扩容时**锁对象本身不会被移动**；
- 页号在该索引文件生命周期内**不复用**（页被删也只是断开链接，页号不回收），
  所以"按页号缓存锁对象"是安全的。

### 3.2 锁的层次

| 锁 | 类型 | 保护对象 | 获取时机 |
|---|---|---|---|
| `node_latches_[p]` | `shared_mutex` | 页内内容 | 父 → 子 |
| `structure_latch_` | `mutex` | 结构变化（分裂/合并/换根/叶子链） | **最外层**，且持结点锁时禁止申请 |
| `root_latch_` | `shared_mutex` | 文件头的 `root_page_ / first_leaf_ / last_leaf_` | 单独持有，或已持结点锁时 |

**为什么需要 `structure_latch_`**：结点锁只能保护"页内内容"，保护不了
"父子关系"和"叶子链表"的一致性——分裂要改父结点，合并要改父结点和叶子链。
把这些操作集中到一把结构锁下串行化，而**纯粹的"改一个叶子里的键值对"完全不碰它**，
读写之间因此保留细粒度并行度。

**为什么结构锁在最外层**：如果一个线程持有结点锁时去申请结构锁，
而另一个线程持有结构锁时去申请结点锁，就会形成环。
约定：**需要结构锁时，先释放所有结点锁，再申请结构锁，然后整段重来**。

### 3.3 `IndexNode` 携带 latch

**`src/index/b_plus_tree.h`**：

```cpp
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
```

- 构造时可选地以共享/独占模式加锁；
- **成员按声明逆序析构** ⇒ latch 先释放、pin 后释放，
  不会出现"页面已经归还缓冲池但 latch 仍然生效"的窗口；
- `release_latch()`：只放 latch，**保留 pin**（蟹行放手后调用方还要读父结点）；
- `relatch(latch, mode)`：放开当前 latch 再拿另一把（"先放手、再回头拿"的场景）。

### 3.4 读路径：蟹行下行

读路径只有一条规则：**共享锁下行，拿到孩子立刻放开父亲**。

- 读者之间**完全并行**（共享锁 + 立刻放父亲）；
- 换根用"读根页号 → 锁根结点 → 再读根页号，不一致就重来"的三段式协议解决。

**`descend_read`**（`src/index/b_plus_tree.cpp`）：

```cpp
IndexNode BPlusTree::descend_read(const char* key) {
    while (true) {
        const page_id_t root_page = read_root_page();
        if (root_page == INDEX_NO_PAGE) {
            return {};
        }

        IndexNode node = fetch_node_latched(root_page, LatchMode::kShared);
        if (!node.valid()) {
            throw InternalError("BPlusTree: cannot fetch root node");
        }
        // 换根校验：根页号变了就重新走一遍。
        if (read_root_page() != root_page) {
            continue;
        }

        while (!node->is_leaf_page()) {
            const int child_index = routing_index(node.node(), key);
            const page_id_t child_page = node->value_at(child_index);
            // 先锁孩子，再放开父结点：孩子的内容在下行期间因此保持稳定。
            IndexNode child = fetch_node_latched(child_page, LatchMode::kShared);
            if (!child.valid()) {
                throw InternalError("BPlusTree: cannot fetch child node");
            }
            node.release_latch();
            node = std::move(child);
        }
        return node;
    }
}
```


### 3.5 写路径：探测 + 确认 两段式蟹行

直接照搬经典蟹行会踩坑：经典蟹行假设**父结点的分隔 key 不会因为孩子的内容变化而变化**，
而本作业的布局恰恰相反。所以写路径拆成两段。

**第一段：探测 `probe_path()`**——只用共享锁、且**不保留任何锁**：

**`src/index/b_plus_tree.h`**：

```cpp
    /** @brief 蟹行下行过程中保留的路径信息。 */
    struct PathInfo {
        std::vector<page_id_t> pages;   ///< 根 -> 叶子
        std::vector<int> child_index;   ///< pages[i+1] 在 pages[i] 中的孩子下标
    };

    /** @brief 探测阶段拿到的叶子快照，用来判断本次操作是否需要结构锁。 */
    struct LeafProbe {
        int size = 0;
        int max_size = 0;
        int min_size = 0;
        int target_index = -1;       ///< 删除时目标在叶子中的下标，-1 表示没找到
        page_id_t target_leaf = INDEX_NO_PAGE;  ///< 删除时目标所在叶子
        bool key_less_than_min = false;        ///< 插入时 key < 叶子最小 key
    };

    /** @brief 确认阶段的结果。 */
    enum class DescendStatus { kOk, kRestart };
```

因为不持锁，探测结果只是**提示**：它告诉我们"这次操作大概会不会改结构"，
以及"下次确认时该重点校验什么"。

**第二段：确认 `descend_write()`**——自顶向下加**独占**锁，逐层校验：

```cpp
            const int child_index = routing_index(parent.node(), key);
            // 路径校验：父结点仍然把 key 路由到同一个孩子。
            if (child_index != path.child_index[i - 1] || parent->value_at(child_index) != path.pages[i]) {
                return DescendStatus::kRestart;
            }
            // 蟹行判定：祖先能不能放手？
```

校验的是"**父结点现在仍然把 key 路由到同一个孩子**"。任何一层对不上就整段重来。

**`probe_path`**（`src/index/b_plus_tree.cpp`）：

```cpp
bool BPlusTree::probe_path(const char* key, const Rid* target, PathInfo* path, LeafProbe* probe) {
    path->pages.clear();
    path->child_index.clear();
    *probe = LeafProbe{};

    const page_id_t root_page = read_root_page();
    if (root_page == INDEX_NO_PAGE) {
        return false;
    }
    path->pages.push_back(root_page);

    page_id_t current = root_page;
    while (true) {
        IndexNode node = fetch_node_latched(current, LatchMode::kShared);
        if (!node.valid()) {
            return false;
        }
        if (node->is_leaf_page()) {
            probe->size = node->get_size();
            probe->max_size = node->get_max_size();
            probe->min_size = node->get_min_size();
            probe->target_leaf = current;
            if (target != nullptr) {
                // 只检查路由到的这一个叶子；同一个 key 可能分布在多个相邻叶子里，
                // 剩下的部分由 find_in_leaf_chain() 沿叶子链向左回溯完成。
                probe->target_index = find_entry(node.node(), key, *target);
            } else {
                probe->key_less_than_min = node->get_size() > 0 &&
                                           compare_index_key(key, node->get_key(0), file_header_->column_types_,
                                                             file_header_->column_lengths_) < 0;
            }
            return true;
        }

        const int child_index = routing_index(node.node(), key);
        path->child_index.push_back(child_index);
        const page_id_t child_page = node->value_at(child_index);
        path->pages.push_back(child_page);
        current = child_page;
    }
}
```

**`descend_write`**（`src/index/b_plus_tree.cpp`）：

```cpp
BPlusTree::DescendStatus BPlusTree::descend_write(const char* key,
                                                   const PathInfo& path,
                                                   SearchKind kind,
                                                   bool leaf_min_stable,
                                                   bool keep_ancestors,
                                                   std::vector<IndexNode>* held,
                                                   IndexNode* leaf) {
    held->clear();
    for (size_t i = 0; i < path.pages.size(); ++i) {
        IndexNode node = fetch_node_latched(path.pages[i], LatchMode::kExclusive);
        if (!node.valid()) {
            return DescendStatus::kRestart;
        }
        if (i == 0) {
            if (read_root_page() != path.pages[0]) {
                return DescendStatus::kRestart;  // 根结点被换掉了
            }
        } else {
            IndexNode& parent = held->back();
            const int child_index = routing_index(parent.node(), key);
            // 路径校验：父结点仍然把 key 路由到同一个孩子。
            if (child_index != path.child_index[i - 1] || parent->value_at(child_index) != path.pages[i]) {
                return DescendStatus::kRestart;
            }
            // 蟹行判定：祖先能不能放手？
            //   插入：key 不小于孩子的最小 key ⇒ 孩子的最小 key 不会变 ⇒ 父结点里的分隔 key 不用改。
            //   删除：叶子最小 key 不会变 ⇒ 沿途所有子树的最小 key 都不会变 ⇒ 同样不用改。
            bool can_release = false;
            if (!keep_ancestors) {
                if (kind == SearchKind::kInsert) {
                    can_release = compare_index_key(key, node->get_key(0), file_header_->column_types_,
                                                    file_header_->column_lengths_) >= 0;
                } else {
                    can_release = leaf_min_stable;
                }
            }
            if (can_release) {
                release_path(held, 0);
            }
        }
        if (node->is_leaf_page()) {
            *leaf = std::move(node);
            return DescendStatus::kOk;
        }
        held->push_back(std::move(node));
    }
    return DescendStatus::kRestart;
}
```


### 3.6 释放祖先的判据（核心推导）

这是整个设计里最需要推导的一步。经典蟹行在"孩子安全"（不会分裂/下溢）时就放开父亲，
但本布局下还必须多问一句：**放开之后，父结点里的分隔 key 会不会需要改？**

**插入**：
- 插入 `K` 到叶子 `L`。`L` 的最小 key 只有在 `K < L.min` 时才会变。
- `K >= L.min` ⇒ `L` 的最小 key 不变 ⇒ 父结点里 `key[ci]` 不变 ⇒ 更上层也不变 ⇒ **可以放手**。
- `K < L.min` ⇒ 最小 key 变了 ⇒ 父结点（乃至根）都要改 ⇒ **不能放手**，
  必须一路持有到根（走结构路径）。

**删除**：
- 删掉 `(K, rid)`。只有当目标**不是叶子的第 0 个槽**时，叶子最小 key 才不变。
- 最小 key 不变 ⇒ 所有祖先的子树最小值都不变 ⇒ **可以放手**。
- 反之要一路持有一路改上去。

代码里就是这样实现的：

```cpp
            //   插入：key 不小于孩子的最小 key ⇒ 孩子的最小 key 不会变 ⇒ 父结点里的分隔 key 不用改。
            //   删除：叶子最小 key 不会变 ⇒ 沿途所有子树的最小 key 都不会变 ⇒ 同样不用改。
            bool can_release = false;
            if (!keep_ancestors) {
                if (kind == SearchKind::kInsert) {
                    can_release = compare_index_key(key, node->get_key(0), file_header_->column_types_,
                                                    file_header_->column_lengths_) >= 0;
                } else {
                    can_release = leaf_min_stable;
                }
            }
            if (can_release) {
                release_path(held, 0);
            }
```

**额外一层保险**：即使按判据可以放手，写路径在叶子锁下还会再检查一次
（插入：`key < leaf.min` 则放弃本轮；删除：目标下标变成 0 则放弃本轮），
因为"探测时安全"不等于"确认时还安全"（探测与确认之间叶子可能被并发改动）。
放弃后重走一遍即可，重试上限 4096 次。

### 3.7 局部路径 vs 结构路径

探测阶段就能判定这次操作会不会改结构：

| 操作 | 判定为"结构变化"的条件 |
|---|---|
| 插入 | `leaf.size + 1 >= max_size`（要分裂）或 `key < leaf.min`（最小 key 要变） |
| 删除 | `leaf.size - 1 < min_size`（会下溢）或 目标在叶子第 0 槽（最小 key 要变）或目标跨叶子 |

- **局部路径** `insert_local` / `delete_local`：只改一个叶子，祖先锁在确认安全后全部释放。
  不同子树之间的写操作互不阻塞 ⇒ 这就是细粒度并发的收益所在。
- **结构路径** `insert_locked` / `delete_locked`：在 `structure_latch_` 下执行，
  一路持有根→叶的完整路径，可以分裂、可以向上插到根、可以换根、可以合并重分配。

`insert_entry` / `delete_entry` 的骨架：

骨架的完整代码见 [§2.1 `insert_entry`](#21-insert_entry) 与
[§3.5 `descend_write`](#35-写路径探测--确认-两段式蟹行)，此处只保留调用关系示意
（**伪代码，非源码原文**）：

```cpp
for (int attempt = 0; attempt < 4096; ++attempt) {
    probe_path(...);                       // 探测（无锁）
    if (需要结构变化) {
        std::scoped_lock structure(structure_latch_);   // 结构锁
        probe_path(...);                   // 锁内重新探测
        insert_locked(...);                // 结构路径
    } else {
        if (insert_local(...)) return ...; // 局部路径
        // 状态变了 → 重新来一次
    }
}
```

### 3.8 叶子链表

叶子链的 prev/next 由**叶子自己的 latch** 保护（写在叶子的页头里）。

**关键陷阱**：如果同时持有两个相邻叶子的锁，"向前分裂"（持有 L、修改 L.next）和
"向后查找"（持有 L.prev、再拿 L）就会形成 AB-BA 死锁。

解决办法有两条，本实现都用了：

1. **沿链回溯时先放开当前叶子再拿前驱**——任何时刻一个线程只持有一把叶子锁：

```cpp
IndexNode BPlusTree::prev_leaf_checked(IndexNode& current) {
    const page_id_t prev_page = current->get_prev_leaf();
    current.release_latch();
    if (prev_page == INDEX_LEAF_HEADER_PAGE) {
        return {};
    }
    IndexNode prev = fetch_node_latched(prev_page, LatchMode::kShared);
    if (!prev.valid()) {
        return {};
    }
    return prev;
}
```

2. **合并时右兄弟在链上就是左兄弟的后继**，所以 `unlink_leaf` 直接复用已持有的左结点，
   不需要重复加锁（否则会自己等自己 → `EDEADLK`）。

**`unlink_leaf`**（`src/index/b_plus_tree.cpp`）：

```cpp
void BPlusTree::unlink_leaf(IndexNode& leaf, IndexNode& prev_held) {
    if (!leaf.valid() || !leaf->is_leaf_page()) {
        throw InternalError("unlink_leaf requires a valid leaf node");
    }

    const page_id_t next_page = leaf->get_next_leaf();

    // 前驱已经持有独占锁，直接把它的后继改到 leaf 的后继。
    prev_held->set_next_leaf(next_page);
    prev_held.mark_dirty();

    if (next_page != INDEX_LEAF_HEADER_PAGE) {
        IndexNode next = fetch_node_latched(next_page, LatchMode::kExclusive);
        if (!next.valid()) {
            throw InternalError("unlink_leaf failed to fetch next leaf");
        }
        next->set_prev_leaf(prev_held->get_page_no());
        next.mark_dirty();
    } else {
        // leaf 原本是最后一个叶子：哨兵页的前驱要改成 prev_held。
        IndexNode sentinel = fetch_node_latched(INDEX_LEAF_HEADER_PAGE, LatchMode::kExclusive);
        if (!sentinel.valid()) {
            throw InternalError("unlink_leaf failed to fetch the leaf sentinel");
        }
        sentinel->set_prev_leaf(prev_held->get_page_no());
        sentinel.mark_dirty();
    }
}
```


### 3.9 重复 key 跨叶子 / 跨父结点

非唯一索引下同一个 key 会分布在多个**相邻**叶子中，而下行只能到最右的那一个。
删除时要沿链向左回溯找目标。

更麻烦的是：目标叶子可能属于**另一个父结点**（父结点的下标边界处）。
处理方式（`delete_cross_leaf`）：

1. 结构锁下 ⇒ 树的结构稳定 ⇒ 沿 `parent_page` 指针自底向上收集祖先链（读父指针不加锁，
   因为所有父指针的读写都在结构锁下）；
2. **自顶向下**加锁（根 → … → 目标叶子），保持"父 → 子"的加锁顺序；
3. 删除后沿已持有的路径同步祖先分隔 key；
4. 若目标叶子下溢 ⇒ 同样在结构锁下走合并/重分配。

**`find_in_leaf_chain`**（`src/index/b_plus_tree.cpp`）：

```cpp
bool BPlusTree::find_in_leaf_chain(page_id_t start_leaf,
                                   const char* key,
                                   const Rid& rid,
                                   page_id_t* target_leaf,
                                   int* target_index) {
    *target_leaf = INDEX_NO_PAGE;
    *target_index = -1;
    IndexNode cur = fetch_node_latched(start_leaf, LatchMode::kShared);
    if (!cur.valid()) {
        return false;
    }
    while (true) {
        IndexNode prev = prev_leaf_checked(cur);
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
            prev.release_latch();
            return true;
        }
        cur = std::move(prev);
    }
    cur.release_latch();
    return false;
}
```

**`delete_cross_leaf`**（`src/index/b_plus_tree.cpp`）：

```cpp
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

    // 自顶向下加锁：根 -> ... -> 目标叶子。
    std::vector<IndexNode> held(chain.size());
    for (size_t i = chain.size(); i-- > 0;) {
        held[i] = fetch_node_latched(chain[i], LatchMode::kExclusive);
        if (!held[i].valid()) {
            return false;
        }
    }
    if (read_root_page() != chain.front()) {
        return false;  // 根结点变了，交给上层重试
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
```


### 3.10 唯一索引

唯一索引的重复检查必须**在任何修改之前**完成，并且要和插入**原子**：
检查与插入都在同一把叶子独占锁下完成 ⇒ 两个线程并发插同一个 key 时，
只有一个能成功，另一个看到 key 已存在并抛 `DuplicateKeyError`（此时树没被改动）。

---

## 四、调试过程中定位并修复的问题

这一节记录实现过程中真正卡住过的点，以及定位方法。

### 4.1 `find_child` 断言失败（父结点分裂后路径失效）

现象：`Assertion 'child_index < page_header_->key_count' failed`，在 `update_ancestor_keys` 里。

**定位**：调用栈显示是在分裂之后同步祖先 key 时找不到孩子。
**原因**：父结点 P 满时会被分裂成 P 和 P'，而**被分裂的叶子可能落在 P 的右半部分**，
也就是分裂后叶子的父结点换成了 P'——手里持有的 P 已经不是它的父亲了。
**修复**：把"同步祖先分隔 key"挪到**分裂之前**执行。分裂只会新增父结点的条目、
不会改变已有条目的值，所以先同步再分裂与先分裂再同步等价，但路径始终有效。

### 4.2 `EDEADLK`（Resource deadlock avoided）之一：`update_child_parent`

**现象**：`std::shared_mutex::lock` 抛 `EDEADLK`。

**定位**：gdb `catch throw` + `bt` 很快定位到
`adjust_root → fetch_node_latched(child_page)` 与 `coalesce → unlink_leaf → fetch_node_latched(prev_page)`。

**原因**：都是"**重复给自己已持有的结点加锁**"：

- `update_child_parent`：父结点分裂时，新结点的孩子里可能就包含调用方自己持有的那个叶子；
- `adjust_root`：合并后根只剩一个孩子，而这个孩子往往就是调用方还握在手里的左兄弟；
- `unlink_leaf`：被合并掉的右结点的链上前驱，正是已经持有锁的左兄弟。

**修复**：
- 父指针（`parent_page`）的读写**全部在结构锁下**进行（核查过：`is_root_page()`、
  `get_parent_page_no()`、`set_parent_page_no()` 的所有调用点都在结构锁内），
  因此 `update_child_parent` / `adjust_root` 不再给孩子单独加锁；
- `unlink_leaf` 改成接收"已持有锁的前驱"，只处理后继。

### 4.3 `EDEADLK` 之二：`create_node` 里 `relatch` 与已持有的锁

`IndexNode::relatch` 会先 `release_latch()` 再加新锁，本身不会自死锁；
真正的自死锁来自**同一个 `std::shared_mutex` 被同一线程重复独占获取**，
根因仍是"重复给自己持有的结点加锁"。修复同上。

### 4.4 跨叶子删除一直返回 false

**定位**：写了个最小复现程序（`/tmp/dup_repro.cpp`），打印叶子链与内部结构，
发现目标叶子是 12，而路由到的叶子是 43——同一个 key 分布在 20 多个叶子上。

**原因**：`delete_cross_leaf` 里自底向上收集的祖先链顺序是"叶子 → 根"，
但代码按"根 → 叶子"的约定去索引，`held.back()` 拿到的是**根**而不是目标叶子。
**修复**：`std::reverse(chain.begin(), chain.end())` 翻转成"根 → 叶子"，
并把根的校验从 `chain.back()` 改成 `chain.front()`。

### 4.5 局部删除找不到目标（`delete_entry did not converge`）

**原因**：`delete_local` 只下降到"路由到的那一个叶子"，
而目标在另一个叶子里 ⇒ 永远找不到 ⇒ 重试 4096 次后抛异常。
**修复**：判定里加上"目标跨叶子 ⇒ 走结构路径"，
并在结构锁下用 `find_in_leaf_chain()` 沿链找到目标叶子后再 `delete_cross_leaf`。

### 4.6 插入后不变式被破坏（`key[0] does not equal child 2 subtree minimum`）

**原因**：插入的 key 可能**小于**所在叶子的最小 key（路由在"key 比所有 key 都小"时会落到最左叶子），
此时叶子最小 key 变了，祖先里的分隔 key 必须同步——第一阶段的实现调用了 `update_ancestor_keys`，
但重写时我误以为"路由保证 key >= 叶子最小 key"而删掉了这次同步。
**修复**：`insert_locked` 里在分裂前调用 `update_ancestor_keys`；
并在 `insert_local` 里补上叶子级检查（`key < leaf.min` ⇒ 放弃本轮走结构路径）。

### 4.7 `get_value` 在重复 key 跨叶子时漏查

**原因**：向左回溯的触发条件写成了"叶子最小 key **==** 目标 key"，
但下行可能因为并发改动落到一个最小 key **大于**目标 key 的叶子（路由过期），此时也要回溯。
**修复**：条件改成 `>=`。

### 4.8 删除阶段耗时 12 秒（性能）

并发删除阶段有 49.5 万次删除尝试，其中绝大多数是"删除一个已经不存在的 key"，
每次都要"探测下降 + 结构锁 + 重新下降 + 沿链查找"，重复劳动太多。
**修复**：把"沿链查找"从探测阶段里拆出来，失败路径不再重复下降一次；
并让"目标不在路由叶子里"的分支直接在结构锁下沿链找，不再重新探测。
耗时从 12.1s 降到 10.8s（主要瓶颈其实是框架缓冲池的全局 latch 竞争）。

---

## 五、锁序分析与 TSan 结论

### 5.1 锁序规则（最终版）

1. **结构锁 → 结点锁**：持结点锁时禁止申请结构锁（需要时先全放、重来）。
2. **父 → 子**：下行永远先锁父亲再锁孩子；跨父结点的删除先自底向上收集路径、再自顶向下加锁。
3. **叶子锁按页号升序**：分裂是"左 → 右"，合并/重分配也必须"左 → 右"。
   为此在 `coalesce_or_redistribute` 里，若兄弟页号更小，则**先放开自己、再按升序重新拿**，
   并重新确认自己是否仍然下溢。
4. **沿链回溯时任何时刻只持有一把叶子锁**（先放开当前叶子再拿前驱）。
5. **`root_latch_`** 只在"单独持有"或"已持结点锁"时获取，绝不在持结点锁时与它交叉。

### 5.2 TSan 报告的 36 条 lock-order-inversion 是假阳性

TSan 用的是**时序无关**的全局锁序图，遇到"先 A 后 B"和"先 B 后 A"就报环。
本实现里这些环全部来自同一模式：**创建新结点时持有旧结点的 latch**
（`create_node → relatch`），而新页此刻**还没有挂进树**，没有任何别的线程能拿到它的 latch，
因此不存在真实死锁。真正的分裂与合并之间由结构锁串行化。

期间确实修掉了一个**真**反转：合并取兄弟的方向（"右 → 左"）与分裂（"左 → 右"）相反，
已按 5.1 第 3 条统一为页号升序。

> 复现命令（WSL2 下 TSan 需要关掉 ASLR）：
> `setarch $(uname -m) -R ./bin/lab2_b_plus_tree_concurrent_test`

---

## 六、验证结果

| 构建 | insert | delete | duplicate | concurrent |
|---|---|---|---|---|
| 普通 Debug | 2/2 ✅ | 3/3 ✅ | 8/8 ✅ | 2/2 ✅ |
| ASan + UBSan | 2/2 ✅ | 3/3 ✅ | 8/8 ✅ | 2/2 ✅（无 sanitizer 报错） |
| TSan | — | — | — | 2/2 通过，仅 36 条上述假阳性警告 |

- `ctest` 全量：**31 个用例 23 通过 / 8 失败**，与本次改动前的基线**完全一致**；
  失败项全部是 Lab3/Lab4 的既有桩（`AbstractExecutor::tuple_len`、`SmManager::open_db` 等），索引模块全绿。
- `-Wall -Wextra -Wpedantic`：**0 条告警**。
- 并发测试实测：插入 1~10000（50 线程，order=255）约 0.7s；
  混合插入 + 删除 1~9900 约 10.8s（普通构建）/ 56s（ASan 构建）。

---

## 七、已知限制与可改进方向

1. **本布局固有的窄窗口**：父结点存"孩子子树最小 key"意味着**路由结果会随兄弟最小 key 变化**。
   蟹行放手后，在极窄的窗口内可能出现一次"按旧路由插到偏左叶子"的情况。
   已用叶子级检查（`key < 叶子最小 key ⇒ 放弃并重来`）收敛，
   但要彻底消除需要父结点存**稳定分隔键**（经典 B+ 树的 separator 语义），
   而那与不变式检查器要求的 `key[i] == child[i] 子树最小值` 冲突——属于作业规范本身的取舍。
2. **TSan 假阳性**：如 5.2 所述，需要"创建结点时不持旧结点锁"才能彻底消除，
   但那要求预分配页面（会浪费页号、影响 `page_count_` 不变式），性价比不高。
3. **`IndexScan` 仍用无锁的 `fetch_node`**：扫描器属于另一个类，
   作业测试中的扫描都在并发写结束之后进行，本任务范围内未改动。
4. **删除阶段性能**：瓶颈在框架缓冲池的全局 latch（50 线程争抢同一把锁），
   若要更快，需要框架层提供页级 latch 或 latch striping。

---

## 八、附录：最终代码结构索引

### 头文件新增

| 成员 | 作用 |
|---|---|
| `enum class LatchMode { kNone, kShared, kExclusive }` | latch 模式 |
| `enum class SearchKind { kRead, kInsert, kDelete }` | 下行种类，决定释放祖先的判据 |
| `IndexNode::latched() / holds_exclusive_latch() / release_latch() / relatch()` | latch 生命周期管理 |
| `BPlusTree::root_latch_` | 文件头 root/first_leaf/last_leaf |
| `BPlusTree::latch_table_latch_` + `node_latches_` | 页级读写锁表 |
| `BPlusTree::structure_latch_` | 结构锁 |
| `BPlusTree::PathInfo / LeafProbe / DescendStatus` | 蟹行下行的内部结构 |

### 实现文件主要函数

| 函数 | 职责 |
|---|---|
| `node_latch` / `fetch_node_latched` | 取页级锁、按模式加锁取结点 |
| `read_root_page` / `write_root_page` / `read_leaf_endpoints` / `write_leaf_endpoints` | 文件头字段的加锁访问 |
| `descend_read` | 读路径蟹行下行（共享锁 + 立刻放父亲） |
| `probe_path` | 写路径探测阶段（无锁，拿路径与叶子快照） |
| `descend_write` | 写路径确认阶段（独占锁 + 逐层校验 + 按判据释放祖先） |
| `prev_leaf_checked` / `find_in_leaf_chain` | 沿叶子链向左回溯 |
| `find_entry` | 在结点里找 `(key, rid)` 的下标 |
| `insert_local` / `insert_locked` | 局部插入 / 结构锁下插入 |
| `delete_local` / `delete_locked` / `delete_cross_leaf` | 局部删除 / 结构锁下删除 / 跨父结点删除 |
| `split` / `insert_into_parent` | 分裂与向上传播（结构锁下） |
| `coalesce_or_redistribute` / `redistribute` / `coalesce` / `adjust_root` | 下溢处理（结构锁下） |
| `create_root_leaf` | 空树建根（结构锁下） |
| `update_ancestor_keys` | 沿已加锁的路径自底向上同步分隔 key |
| `unlink_leaf` | 把叶子从叶子链摘下（复用已持有的前驱） |
| `update_child_parent` | 改孩子的父指针（结构锁下，无需额外加锁） |

### 文档 ↔ 源码对照表

下表给出"本文档小节 → 源码位置"的对照，方便从设计叙述直接跳到实现
（行号对应 `src/index/b_plus_tree.cpp`；头文件另标 `h:`）。

| 文档小节 | 源码函数（行号） |
|---|---|
| 3.1 页级锁表 | `node_latch` (298)、`fetch_node_latched` (307)；`h:` 308–315 |
| 3.2 锁的层次 | `h:` `root_latch_` (306)、`structure_latch_` |
| 3.3 `IndexNode` 携带 latch | `h:` `class IndexNode` (170–280) |
| 3.4 读路径 | `descend_read` (357) |
| 3.5 写路径两段式 | `probe_path` (408)、`descend_write` (496)；`h:` `PathInfo`/`LeafProbe`/`DescendStatus` (405–422) |
| 3.6 释放祖先的判据 | `descend_write` 内 521–535 行 |
| 3.7 局部路径 vs 结构路径 | `insert_local` (675)、`insert_locked` (712)、`delete_local` (882)、`delete_locked` (910) |
| 3.8 叶子链表 | `prev_leaf_checked` (557)、`unlink_leaf` (1474) |
| 3.9 重复 key 跨叶子 | `find_in_leaf_chain` (459)、`delete_cross_leaf` (956) |
| 2.1 `insert_entry` | `insert_entry` (745)、`insert_local` (675)、`insert_locked` (712)、`split` (791)、`insert_into_parent` (845) |
| 2.2 `delete_entry` | `delete_entry` (1013)、`delete_local` (882)、`delete_locked` (910)、`delete_cross_leaf` (956) |
| 2.3 `coalesce_or_redistribute` | (1067) |
| 2.4 `adjust_root` | (1126) |
| 2.5 `redistribute` | (1182) |
| 2.6 `coalesce` | (1237) |
| 2.7 `lower_bound` / `upper_bound` | (1322) / (1364) |

其余辅助函数：`release_path` (341)、`find_entry` (391)、`get_value` (605)、
`create_root_leaf` (647)、`create_node` (1432)、`update_ancestor_keys` (1455)、
`update_child_parent` (1505)、`record_page_deletion` (1503)、`leaf_end` (1405)、
`leaf_begin` (1421)、`get_rid` (1308)、`fetch_node` (1427)。

---

## 九、改动清单与逐函数说明（git 检索）

本章是**用 `git diff` 检索**得到的完整改动清单：两个文件里每一个被改动的函数 / 成员
都逐条给出"原始状态 → 改了什么 → 为什么这么改 → 有什么坑"。

### 9.1 检索方法与总体统计

```bash
# 1. 总体规模
git diff --stat src/index/b_plus_tree.cpp src/index/b_plus_tree.h
#   b_plus_tree.cpp | 1337 +++++++++++++++++++++++++++++--------
#   b_plus_tree.h   |  264 ++++++++++++-
#   2 files changed, 1374 insertions(+), 227 deletions(-)

# 2. 列出所有变更块（-U0 让每个 hunk 最小化，便于定位到函数）
git diff -U0 src/index/b_plus_tree.cpp | grep '^@@'   # → 64 个 hunk
git diff -U0 src/index/b_plus_tree.h   | grep '^@@'   # → 17 个 hunk

# 3. 取基线版本，区分"原本就有但被改" vs "本来就空壳" vs "全新加的"
git show HEAD:src/index/b_plus_tree.cpp > /tmp/base.cpp
git show HEAD:src/index/b_plus_tree.h   > /tmp/base.h

# 4. 找出基线里所有空壳函数（骨架里带 "Todo:" 的）
git show HEAD:src/index/b_plus_tree.cpp | grep -n '// Todo:'
```

总体结论：

| 维度 | 数量 |
|---|---|
| `b_plus_tree.cpp` 变更块 | 64 个 hunk |
| `b_plus_tree.h` 变更块 | 17 个 hunk |
| 基线中带 `// Todo:` 的空壳函数 | **20 个**（`BPlusTreeNode` 8 个 + `BPlusTree` 12 个） |
| 本次**全新新增**的函数（基线中不存在） | **19 个**（`BPlusTree` 私有辅助） |
| 本次**被修改**的既有函数（基线中已有实现、但因并发需要改写） | **7 个**：`leaf_end`、`leaf_begin`、`create_node`、`update_ancestor_keys`、`unlink_leaf`、`record_page_deletion`、`update_child_parent` |
| 本次新增的**文件作用域**函数 | **1 个**：`routing_index()`（匿名命名空间） |
| **受影响的成员函数合计** | **46 个**（`BPlusTreeNode` 8 + `BPlusTree` 38） |
| 头文件新增类型 | `LatchMode`、`SearchKind`、`PathInfo`、`LeafProbe`、`DescendStatus` |

**三类改动要分开看**：

1. **补空壳**（20 个）：基线里只有 `// Todo:` 和 `return -1;`，现在有真正的实现。
2. **加并发**（19 个新函数 + 头文件的锁设施）：蟹行协议的骨架。
3. **改既有实现**（7 个 + 6 处签名变更 + 若干成员改动）：为了接入 latch，必须把"无锁地重新 fetch 一遍"
   的写法改成"沿着已经加好锁的路径操作"。

### 9.2 头文件 `b_plus_tree.h` 的改动

#### 9.2.1 顶部：include 与枚举

| 位置 | 改动 | 说明 |
|---|---|---|
| L10–11 | 新增 `#include <shared_mutex>`、`<unordered_map>` | `std::shared_mutex` 提供读写锁（读者共享 / 写者独占），`std::unordered_map` 用来做"页号 → 锁对象"的映射表 |
| L34 | `enum class IndexOperation` 的注释微调 | 原注释写"写操作后续需要配合并发控制"，并发控制现已在索引层内部实现，注释同步修正 |
| L36–42 | **新增** `enum class LatchMode { kNone, kShared, kExclusive }` | 结点 latch 的三种模式。`kNone` 用于不需要加锁的场景（如 `fetch_node`）；`kShared` 供读者；`kExclusive` 供写者。抽成枚举而不是用 `bool exclusive`，是因为"共享/独占"是三态里最容易出错的分支 |
| L44–52 | **新增** `enum class SearchKind { kRead, kInsert, kDelete }` | 决定下行时**什么时候可以放开祖先的锁**。读永远可以放；插入看"key 是否不小于孩子最小 key"；删除看"叶子最小 key 会不会变"。把判据挂在 `kind` 上，`descend_write` 里就不用到处传 `bool` |

#### 9.2.2 `class IndexNode`（L170–280）：让页句柄能携带锁

原始的 `IndexNode` 只做一件事：持有 `PageGuard`（pin），析构时自动 unpin。
并发改造后它还要**携带一把锁**，并能"先放锁、再换锁"。

| 位置 | 改动 | 说明 |
|---|---|---|
| L179–196 | **新增构造函数** `IndexNode(file_header, guard, latch, mode)` | 构造时按 `mode` 拿共享锁或独占锁并存进成员。**必须在构造时就加锁**——因为"取页"和"加锁"之间如果存在窗口，另一个线程可能已经把这个页分裂/合并掉了 |
| L198–206 | 移动构造 `IndexNode(IndexNode&&)` 增加 latch 成员转移 | 原来只转移 `guard_` 和 `view_`。现在必须额外转移 `latch_`/`shared_latch_`/`unique_latch_`，否则移动之后锁就丢了（会误以为"我没持锁"，实际锁对象还在被引用），或者转移后 `other` 仍持有锁导致重复释放 |
| L208–226 | 移动赋值 `operator=` 增加 latch 处理 | 赋值前**先释放自己持有的锁**（`unique_latch_ = {}` / `shared_latch_ = {}`），否则会出现"持有 A 页的锁，又去申请与之互斥的 B 页的锁"的自死锁——这是调试中真实踩到的 `EDEADLK` |
| L235 | **新增** `bool latched() const` | 查询当前句柄是否持锁，用于断言与自检 |
| L238 | **新增** `bool holds_exclusive_latch() const` | 查询是否持写锁，读路径用它确认自己拿到的不是共享锁 |
| L246–250 | **新增** `void release_latch()` | **只放锁、保留 pin**。蟹行协议的核心动作：拿到孩子的锁后立刻放开父亲。保留 pin 是为了调用方之后还能安全读父亲的内容（比如算"我是父结点的第几个孩子"） |
| L258–266 | **新增** `void relatch(latch, mode)` | 放掉旧锁、换上新锁。用于"先放手、再回头拿"的场景，例如换根后重新走一遍路径 |
| L274–279 | 私有成员新增 `latch_`、`shared_latch_`、`unique_latch_` | 成员**按声明逆序析构**，所以 `unique_latch_`/`shared_latch_` 会先于 `guard_` 析构 ⇒ 锁一定先于 pin 释放，不会出现"页面已归还缓冲池但锁还在生效"的窗口 |

#### 9.2.3 `class BPlusTree` 的锁成员（L286–330）

| 位置 | 改动 | 说明 |
|---|---|---|
| L306 | `std::mutex root_latch_` → `mutable std::shared_mutex root_latch_` | 保护内存文件头里会随结构变化的字段：`root_page_`、`first_leaf_`、`last_leaf_`。读远多于写，改成读写锁后并发读不再互斥。`mutable` 是因为 `read_root_page()` / `read_leaf_endpoints()` 是 `const` 方法 |
| L308–315 | **新增** `latch_table_latch_` + `node_latches_` | 每页一把读写锁。用 `unique_ptr` 存放，保证哈希表扩容时**锁对象本身不会被移动**（移动 `std::shared_mutex` 会导致已持有的锁失效）。页号在索引文件生命周期内不复用（删页只断链、不回收页号），所以"按页号缓存锁对象"是安全的 |
| L317–328 | **新增** `structure_latch_` | **结构锁**：串行化所有改变树结构的操作（分裂、合并、换根）。结点锁只能保护"页内内容"，无法保护"父子关系"和"叶子链表"——分裂要改父结点、合并要改父结点和叶子链。纯改叶子的操作完全不碰它，从而保留细粒度并行度。加锁顺序：结构锁 → 结点锁；**持有结点锁时不允许申请结构锁** |

#### 9.2.4 `class BPlusTree` 的签名变更

并发改造让"谁持有哪些锁、在路径的第几层"成为必须显式传递的信息，
因此一批函数签名被扩展：

| 函数 | 原签名 | 新签名 | 为什么改 |
|---|---|---|---|
| `insert_into_parent` | `(old_node, key, new_node, transaction)` | `+ std::vector<IndexNode>& held, size_t idx` | 向上传播时要**沿着已经加好锁的祖先链**走，而不是重新 `fetch` 一遍父结点（重新 fetch 拿不到锁，还可能拿到已被换掉的父结点） |
| `coalesce_or_redistribute` | `(node, transaction, bool* root_is_latched)` | `(node, held, idx, transaction)` | 原来用 `bool*` 出参回传"根是否被锁住"，现在由 `held` 路径本身表达；`idx` 表示 `node` 在路径中的层号，用来取父结点 `held[idx-1]` |
| `adjust_root` | `(old_root_node)` | `(old_root_node, held, idx)` | 换根时要操作"唯一的孩子"，而这个孩子很可能**已经**在 `held` 里被加过锁 → 重复加锁会自死锁 |
| `coalesce` | `(neighbor, node, parent, index, transaction, bool* root_is_latched)` | `+ std::vector<IndexNode>& held, size_t idx` | 同上，合并后要递归处理父结点下溢，需要拿到祖父链 |
| `update_ancestor_keys` | `(node)` | `(node, held, ancestor_count)` | 原来是自己沿 `parent_page` 指针一路 `fetch`（**无锁**）；现在改为在**已加锁**的 `held` 链上自底向上同步 key，全程持有锁 |
| `unlink_leaf` | `(leaf)` | `(leaf, IndexNode& prev_held)` | 摘链时前驱叶子**已经被本线程独占锁住**，复用即可；原实现会再次 fetch 前驱 → 对同一把 `shared_mutex` 重复加独占锁 → `EDEADLK` |
| `is_empty()` | `file_header_->root_page_ == INDEX_NO_PAGE` | `read_root_page() == INDEX_NO_PAGE` | 读根页号必须走 `root_latch_`，否则与换根并发时读到撕裂值 |

#### 9.2.5 `class BPlusTree` 新增的私有类型与声明

| 位置 | 名称 | 说明 |
|---|---|---|
| L405–409 | `struct PathInfo` | 蟹行下行记录的路径：`pages`（根→叶子）与 `child_index`（`pages[i+1]` 在 `pages[i]` 中的孩子下标）。有了它，确认阶段才能校验"父结点现在还路由到同一个孩子吗" |
| L411–419 | `struct LeafProbe` | 探测阶段拿到的叶子快照：`size`/`max_size`/`min_size`/`target_index`/`target_leaf`/`key_less_than_min`。它的作用是**在动手之前**判断这次写操作会不会改结构 |
| L421–422 | `enum class DescendStatus { kOk, kRestart }` | 确认阶段的结果。`kRestart` 表示"路径变了，整段重来" |
| L424–509 | 19 个新增私有方法声明 | 见 9.3 的逐条说明（`node_latch`、`fetch_node_latched`、`read_root_page`、`write_root_page`、`read_leaf_endpoints`、`write_leaf_endpoints`、`release_path`、`descend_read`、`probe_path`、`descend_write`、`prev_leaf_checked`、`find_in_leaf_chain`、`create_root_leaf`、`insert_local`、`insert_locked`、`find_entry`、`delete_local`、`delete_locked`、`delete_cross_leaf`） |

### 9.3 实现文件 `b_plus_tree.cpp` 的改动

#### 9.3.1 页内原语：`BPlusTreeNode` 的 8 个空壳

这 8 个函数在基线里全是 `// Todo:` + `return -1;`，是"算法实现"阶段的主体。

| 函数 | 位置 | 说明 |
|---|---|---|
| `lower_bound` | L114–125 | 二分查找第一个 `>= target` 的 key 下标。**用 `compare_index_key` 比较而不是 `memcmp`**，因为索引键可以是变长/非字符类型 |
| `upper_bound` | L133–144 | 二分查找第一个 `> target` 的 key 下标。与 `lower_bound` 只差一个比较符（`<=` vs `<`），但**语义完全相反**，混用会直接导致路由错误 |
| `leaf_lookup` | L154–161 | 在叶子里查 key，命中则把 `Rid*` 通过出参返回。**修掉了框架里的一个既有 bug**：原骨架写成 `*value = get_rid(idx)`（`get_rid` 返回 `Rid*`，多了一层 `&`），指针层级不对导致取值错误 |
| `internal_lookup` | L168–176 | 内部结点路由：取 `upper_bound(key)-1` 作为孩子下标；`upper_bound == 0` 时说明 key 比所有分隔 key 都小，应进第 0 个孩子 |
| `insert_pairs` | L187–200 | 在 `pos` 处批量插入 `n` 个键值对。**从后往前搬移**（`for i = size-1 down to pos`）避免覆盖；插入前校验 `pos` 合法性和 `n > 0` |
| `insert` | L210–223 | 插入单个键值对，用 `upper_bound` 定位 ⇒ **相同 key 的新记录排在已有记录之后**（非唯一索引要保留多条）。满了直接抛 `InternalError`，因为调用方必须先判断是否需要分裂 |
| `erase_pair` | L230–239 | 删除第 `pos` 个键值对，同样从前往后搬移；`pos` 越界抛异常 |
| `remove` | L247–257 | 删除指定的 `(key, rid)`。因为同一 key 可能有多条，要**在 `lower_bound` 之后继续向右扫描**直到 key 变化，找到 rid 匹配的那一条才删 |

> 说明：`BPlusTreeNode::find_child`（基线已有）保持不变，它按**指针值**在父结点的孩子数组里找下标，
> 是 `insert_into_parent` / `coalesce_or_redistribute` 定位"我是第几个孩子"的依据。

#### 9.3.2 锁基础设施（9 个新函数）

| 函数 | 位置 | 说明 |
|---|---|---|
| `node_latch` | L298–305 | 按页号取出（或首次创建）该页的读写锁。**必须返回引用**并保证锁对象存放在 `unique_ptr` 里，调用方拿到的引用在整个索引文件生命周期内有效 |
| `fetch_node_latched` | L307–313 | 取页 + 按模式加锁，一步到位。返回的 `IndexNode` 同时持有 pin 和锁，析构时自动释放 |
| `read_root_page` | L315–318 | 共享锁读根页号 |
| `write_root_page` | L320–323 | 独占锁写根页号 |
| `read_leaf_endpoints` | L325–333 | 共享锁读叶子链首/尾（两个出参可为 `nullptr` 表示不关心） |
| `write_leaf_endpoints` | L335–339 | 独占锁写叶子链首/尾 |
| `release_path` | L341–349 | 释放路径 `path` 中 `[0, keep)` 这些结点的锁与 pin。实现是不断 `pop_back()`，靠 `IndexNode` 析构来放锁 + unpin。**注意它只能从尾部弹**，所以路径必须保持"根 → 叶子"的顺序 |
| `descend_read` | L357–386 | 读路径蟹行：共享锁下行，**拿到孩子的锁之后立刻 `release_latch()` 放开父亲**，读者之间完全并行。根结点可能被换掉，所以加锁后要**再读一次根页号校验**（不一致就重来） |
| `find_entry` | L391–401 | 在结点里找 `(key, rid)` 的下标。同一 key 多条时要向右扫描 rid 匹配的那一条 |

#### 9.3.3 写路径两段式（4 个新函数）

| 函数 | 位置 | 说明 |
|---|---|---|
| `probe_path` | L408–448 | **探测阶段**：只用共享锁、**且不保留任何锁**（每个 `IndexNode` 出作用域即释放），一路下行拿到 `PathInfo` + `LeafProbe`。它回答两个问题：①目标在哪个叶子、哪个槽；②这次操作会不会改结构（`size + 1 >= max_size` 或 `key < 叶子最小 key`） |
| `descend_write` | L496–543 | **确认阶段**：自顶向下加**独占**锁，逐层校验路由是否仍与探测时一致；不一致返回 `kRestart` 让上层重来。按蟹行规则决定是否释放祖先：插入看 `key >= 孩子最小 key`，删除看 `leaf_min_stable` |
| `prev_leaf_checked` | L557–568 | 沿叶子链向左走一步。**先 `release_latch()` 放开当前叶子，再拿前驱**——否则"遍历是右→左、合并/分裂是左→右"会形成 AB-BA 死锁 |
| `find_in_leaf_chain` | L459–491 | 在叶子链上向左查找 `(key, rid)`，用于重复 key 跨叶子的情况。调用方应持有结构锁，保证查找期间链稳定 |

#### 9.3.4 局部 / 结构路径与入口（6 个新函数 + 2 个重写）

| 函数 | 位置 | 状态 | 说明 |
|---|---|---|---|
| `create_root_leaf` | L647–668 | 新增 | 建立根叶子并挂到哨兵页上。**调用方必须持有结构锁**；返回 `false` 表示"别人已经建好了" |
| `insert_local` | L675–707 | 新增 | **局部插入**：只改一个叶子。三个放弃条件——①路径变了；②叶子快满了（要分裂）；③`key < 叶子最小 key`（会改祖先的最小 key）。都放弃时返回 `false`，上层改走结构锁路径 |
| `insert_locked` | L712–735 | 新增 | **结构锁下插入**：一路持有祖先（`keep_ancestors=true`），插完先 `update_ancestor_keys` 同步分隔 key，**再**判断是否分裂（顺序不能反：分裂后父结点可能一分为二，路径就失效了） |
| `delete_local` | L882–905 | 新增 | **局部删除**：只改一个叶子。放弃条件——①路径变了；②目标已不在原位或变成第 0 个槽（最小 key 变了）；③删完会下溢 |
| `delete_locked` | L910–948 | 新增 | **结构锁下删除**：目标不在路由叶子里时先 `find_in_leaf_chain` 沿链回溯，命中后走 `delete_cross_leaf`；否则删除 → 若删的是最小 key 则同步祖先 → 若下溢则合并/重分配 |
| `delete_cross_leaf` | L956–1004 | 新增 | 目标落在**另一个叶子**（重复 key 跨父结点）时的删除。做法：沿 `parent_page` 收集祖先链 → **`std::reverse` 翻成"根→叶子"** → 自顶向下加独占锁 → 删除并处理下溢。链条顺序一开始写反了，导致永远返回 false，是调试中定位到的一个真实 bug |
| `insert_entry` | L745–783 | 空壳→重写 | 入口。循环结构：**探测 → 判是否需要结构锁 → （需要则取结构锁重新探测）→ 局部操作**，任何一步状态变了就重来，上限 4096 次。空树时在结构锁下 `create_root_leaf` |
| `delete_entry` | L1013–1056 | 空壳→重写 | 入口。结构同上，但多一个分支：目标不在路由叶子里（跨叶子重复 key）时**必须**走结构锁路径，因为局部分支只会下降到"路由到的那一个叶子" |

#### 9.3.5 结构操作：被重写的 8 个既有函数

| 函数 | 位置 | 说明 |
|---|---|---|
| `split` | L791–833 | 分裂。**修掉了框架既有缺陷**：分裂出最后一个叶子时没有更新哨兵页的前驱指针 → 补上了 `headerpage->set_prev_leaf(new_node)`。叶子分裂时还要维护 `prev/next` 链并更新 `last_leaf` |
| `insert_into_parent` | L845–875 | 向上传播。**修掉了两处框架既有 bug**：①新结点应插在"指向 `old_node` 的孩子指针**之后**"，即 `child_index + 1`（原为 `child_index`）；②父结点的分裂条件应为 `size >= max_size`（原为 `> max_size`，会漏掉刚好装满的情况）。另外 `idx == 0` 时新建根结点 |
| `coalesce_or_redistribute` | L1067–1117 | 下溢处理。兄弟优先取前驱。**兄弟的加锁顺序统一为"页号升序"**：如果兄弟页号更小，就先放开 `node` 再按序重新获取（`relatch`）——否则两个线程会互相等待（调试中修掉的一个**真实**锁序反转） |
| `adjust_root` | L1126–1172 | 根收缩。内部根只剩一个孩子 ⇒ 孩子升为新根；叶子根被删空 ⇒ 整树变空。两种情况都**先解除 pin 再 `delete_page`**（`delete_page` 要求 `pin_count == 0`）。**父指针只在结构锁下读写，所以给孩子改父指针时不再单独加锁**——这个孩子很可能就是调用方已持有的结点，加锁会自死锁 |
| `redistribute` | L1182–1221 | 重分配。`index > 0`（兄弟是前驱）⇒ 搬兄弟的**最后一个**到自己**开头**；`index == 0`（兄弟是后继）⇒ 搬兄弟的**第一个**到自己**末尾**。搬完要同步父结点里两个分隔 key；内部结点还要改被搬走孩子的父指针 |
| `coalesce` | L1237–1300 | 合并。统一约定"**把右边的并入左边的，删掉右边的**"；`index == 0` 时交换 `node`/`neighbor` 保证 node 在右。叶子合并时 `unlink_leaf(right, left)` **复用已持有的左结点**（不再重复加锁），并在右叶子是链尾时更新 `last_leaf` |
| `BPlusTree::lower_bound` | L1322–1356 | 树级下界。**位置必须与 `IndexScan::next()` 的位置可直接比较**：若答案落在非最后叶子的末尾（`slot == size`），归一化成"下一个叶子的 0 号槽"；若所有 key 都小于目标则返回 `leaf_end()`。另外要处理"同一 key 跨叶子"→ 向左回溯 |
| `BPlusTree::upper_bound` | L1364–1397 | 树级上界。回溯条件与 `lower_bound` 差一个符号：前驱叶子的最大 key **仍然 > 目标**才继续向左 |

#### 9.3.6 因并发需要整体重写的两个查询入口

| 函数 | 位置 | 原始状态 | 改了什么 |
|---|---|---|---|
| `find_leaf_page` | L578–594 | 空壳 | 改为走 `descend_read`（共享锁蟹行）；`find_first` 分支改为加锁读叶子链首。返回值里的 `bool`（原设计用来回传"根是否被锁住"）统一改成 `false`——锁现在由 `IndexNode` 自己携带 |
| `get_value` | L605–641 | 空壳 | 改为走 `descend_read`；**修掉了框架既有 bug**（`leaf_lookup(key, &found)` 少一层 `&`，指针层级不对）；补上"同一 key 跨叶子"的向左回溯收集 |

#### 9.3.7 被修改的既有实现（7 个）

| 函数 | 位置 | 改了什么 |
|---|---|---|
| `leaf_end` | L1405–1413 | `file_header_->last_leaf_` → 加锁读 `last_leaf` |
| `leaf_begin` | L1421–1425 | `file_header_->first_leaf_` → 加锁读 `first_leaf` |
| `create_node` | L1432–1443 | `page_count_++` 收敛到"只在结构锁下调用"的约定（注释显式说明） |
| `update_ancestor_keys` | L1455–1465 | 从"自己沿 `parent_page` 无锁 fetch"改为"在已加锁的 `held` 链上自底向上同步"。**漏掉这一步会直接破坏不变式**（`key[0] does not equal child 2 subtree minimum`） |
| `unlink_leaf` | L1474–1501 | 改为接受**已持有的前驱** `prev_held`，不再自己 fetch 前驱（避免对同一把锁重复加独占锁 → `EDEADLK`）；同时补上"摘掉的是链尾"时更新哨兵前驱 |
| `record_page_deletion` | L1503 | `page_count_--`，调用点收敛到结构锁下 |
| `update_child_parent` | L1505–1517 | **不再给孩子单独加锁**。父指针只在结构锁下被读写，加锁会与"调用方已持有该孩子"冲突 → 自死锁 |

#### 9.3.8 文件作用域新增（1 个）

| 位置 | 名称 | 说明 |
|---|---|---|
| L18–31 | `routing_index()`（匿名命名空间） | 内部结点路由的统一入口：`upper_bound(key) - 1`，`upper_bound == 0` 时返回 0。抽出来是为了让 `descend_read` / `probe_path` / `descend_write` 用**完全相同**的路由规则——一旦三处不一致，探测与确认就会互相打架 |

### 9.4 改动与 bug 的对应关系

| 症状 | 对应的改动 |
|---|---|
| `find_child` 断言失败 | 父结点分裂后路径失效 ⇒ 祖先 key 必须**同步挪到分裂前的位置**；`update_ancestor_keys` 改为在 `held` 链上自底向上同步 |
| `EDEADLK`（`update_child_parent`） | 孩子已被调用方加锁，再加一次就是自死锁 ⇒ 父指针读写全部收敛到结构锁下，`update_child_parent` 不再加锁 |
| `EDEADLK`（`unlink_leaf`） | 前驱已被持有，重复加锁 ⇒ 改为复用 `prev_held` |
| 跨叶子删除恒返回 false | 祖先链收集顺序是"叶子→根"，未翻转 ⇒ `std::reverse` |
| `delete_entry did not converge` | 局部路径只下降到路由叶子 ⇒ 跨叶子场景一律走结构锁路径 |
| 插入后不变式被破坏 | 漏掉 `update_ancestor_keys` ⇒ 补上，且必须在分裂**之前**同步 |
| `get_value` 漏查 | 回溯条件写成 `==`（前驱最大 key 恰等于目标才回溯）⇒ 改为 `>=` |
| 删除阶段 12s → 10.8s | 删除路径重复下降 ⇒ 去掉冗余下降 |
| TSan 报锁序反转 | 合并取兄弟的方向与分裂相反 ⇒ 统一为"页号升序" |
