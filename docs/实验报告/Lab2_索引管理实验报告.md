# RUCBase Lab 2 实验报告：索引管理

姓名：石岩
学号：2024201503

## 一、实验目标与运行结果

### 1.1 实验目标

在 RUCBase 已有存储管理层（Lab 1：磁盘管理、缓冲池、记录管理）之上，实现一套完整的二级索引：

| 层次 | 类 | 职责 |
|---|---|---|
| 文件管理层 | `IndexManager` | 索引文件的创建 / 打开 / 关闭 / 删除，文件头持久化 |
| 算法层 | `BPlusTree` + `BPlusTreeNode` | B+ 树的查找、插入、删除、范围定位，页布局与分裂/合并 |
| 扫描层 | `IndexScan` | 沿叶子链表顺序遍历索引项，支持等值与区间扫描 |

### 1.2 实验环境

| 项           | 值                                                           |
| ------------ | ------------------------------------------------------------ |
| 操作系统     | Ubuntu 24.04.3 LTS (WSL2, x86_64)                            |
| 内核         | 6.18.58.1-microsoft-standard-WSL2                            |
| 编译器       | GCC 13                                                       |
| 构建系统     | CMake 4.4.4 + Unix Makefiles                                 |
| 测试框架     | GoogleTest / CTest                                           |
| 页面大小     | `PAGE_SIZE = 4096` 字节（4 KB）                              |
| 页面布局常量 | `sizeof(IndexPageHeader) = 24`，`sizeof(Rid) = 8`，`alignof(Rid) = 4` |

### 1.3 任务清单与完成情况

Lab 2 的测试包括`src/test/index/` 下的 6 个 CTest 目标、20 个 GoogleTest 用例实现，共 100 分。

运行以下命令进行测试，

```bash
cmake --preset debug
cmake --build --preset debug -j 4
ctest --preset lab2
```

得到结果如下：

```bash
Test project /home/shiyanleo/rucbase-lab/build/debug
    Start  9: lab2_b_plus_tree_insert_test
1/6 Test  #9: lab2_b_plus_tree_insert_test .......   Passed    0.13 sec
    Start 10: lab2_b_plus_tree_delete_test
2/6 Test #10: lab2_b_plus_tree_delete_test .......   Passed    0.44 sec
    Start 11: lab2_b_plus_tree_duplicate_test
3/6 Test #11: lab2_b_plus_tree_duplicate_test ....   Passed    0.15 sec
    Start 12: lab2_b_plus_tree_concurrent_test
4/6 Test #12: lab2_b_plus_tree_concurrent_test ...   Passed    4.78 sec
    Start 13: lab2_index_layout_test
5/6 Test #13: lab2_index_layout_test .............   Passed    0.00 sec
    Start 14: lab2_index_manager_test
6/6 Test #14: lab2_index_manager_test ............   Passed    0.00 sec

100% tests passed out of 6

Label Time Summary:
lab2    =   5.51 sec*proc (6 tests)
unit    =   5.51 sec*proc (6 tests)

Total Test time (real) =   5.52 sec
```

由测试结果，lab2 共 6 个测试目标、20 个 gtest 用例，均正确通过，0 失败。

---

## 二、索引模块总体设计与磁盘页布局

### 2.1 对象关系

```
IndexManager ──open_index()──> BPlusTree ──lower_bound()/upper_bound()──> IndexScan
     │                           │
     │                           └── fetch_node() ──> IndexNode ──> BPlusTreeNode
     │                                                   ▲
     └── create_index()/close_index() ──> IndexFileHeader┘
```

各对象的特性：

- `IndexManager` **不实现任何 B+ 树算法**，只负责文件生命周期与文件头持久化；算法全部在 `BPlusTree` 中。
- `BPlusTreeNode` 是**页内视图**（page-internal view），不拥有 `Page`，也不负责 pin/unpin。它只是把 `Page::get_data()` 按固定布局重新解释为若干字段的指针。
- `IndexNode` 是**进页句柄**（RAII guard），持有一个 `PageGuard`（负责 pin/unpin/dirty），离开作用域自动 unpin。

### 2.2 索引文件的前三页

索引文件是普通的磁盘文件，前三页被框架预留：

| 页号 | 常量 | 内容 |
|---|---|---|
| 0 | `INDEX_FILE_HEADER_PAGE` | `IndexFileHeader` 的序列化数据 |
| 1 | `INDEX_LEAF_HEADER_PAGE` | 叶子链表**哨兵页**（前后指向头尾叶结点，构成环） |
| 2 | `INDEX_INITIAL_ROOT_PAGE` | 初始根页，同时也是空树唯一的叶子页 |

### 2.3 普通结点的页内布局

```
偏移 0                                                        偏移 PAGE_SIZE
┌───────────────┬──────────────────────────────┬──────────────────┐
│IndexPageHeader│  键区 keys_region_size_ 字节  │   Rid 数组        │
│    24 字节     │   定长键，紧凑排列             │  (order+1)×8 字节 │
└───────────────┴──────────────────────────────┴──────────────────┘
                ↑ keys_                        ↑ rids_
```

`IndexPageHeader`定义如下：

```cpp
struct IndexPageHeader {
    page_id_t next_free_page;      // 空闲页链表指针（当前实验未使用）
    page_id_t parent_page;         // 父结点页号；根结点为 INDEX_NO_PAGE
    int key_count;                 // 当前结点中的键值对数量
    bool is_leaf;                  // 是否为叶结点
    page_id_t previous_leaf_page;  // 前一叶结点页号（仅叶子有效）
    page_id_t next_leaf_page;      // 后一叶结点页号（仅叶子有效）
};
```

`BPlusTreeNode` 构造时只需三个指针即可完成"页 → 视图"的映射：

```cpp
BPlusTreeNode::BPlusTreeNode(const IndexFileHeader* file_header, Page* page)
    : file_header_(file_header), page_(page) {
    page_header_ = reinterpret_cast<IndexPageHeader*>(page_->get_data());
    keys_ = page_->get_data() + sizeof(IndexPageHeader);
    rids_ = reinterpret_cast<Rid*>(keys_ + file_header_->keys_region_size_);
}
```

键与 Rid 使用**同一下标**一一对应。语义上：

- **叶结点**：`rids_[i]` 是表记录的物理位置 `Rid{page_no, slot_no}`。
- **内部结点**：`rids_[i].page_no` 是第 `i` 个孩子的页号，`rids_[i].slot_no` 不使用。

### 2.4 结点容量

1. 一个结点能容纳的最大键值对数 `max_size = tree_order + 1`。之所以保留 `order + 1` 个槽位，是因为插入与删除的**临时中间态**可能让结点短暂多出一个键值对（例如 `insert_pairs` 先搬移再改 `key_count`）。

2. 一个结点必须容纳的最少键值对数 `min_size = max_size / 2`，即 B+ 树的半满下溢阈值。

---

## 三、索引管理器 IndexManager：实现原理与细节

### 3.1 职责边界

`IndexManager` 只做四件事，**不含任何树算法**：

1. **命名**：把 `(表名, 索引列)` 映射为索引文件名。
2. **创建**：校验列定义 → 推导树序 → 写文件头与哨兵页 → 建初始根页。
3. **打开/关闭**：打开文件描述符、构造 `BPlusTree`；关闭时把内存中的文件头序列化回 0 号页。
4. **删除**：销毁索引文件。

### 3.2 索引命名规则（`make_index_name`）

将索引文件命名为 `表名_列1_列2….idx`。例如表 `student` 上对 `s_id` 建索引得到 `student_s_id.idx`。索引名由列顺序决定，因此 `(a, b)` 与 `(b, a)` 是两个不同的索引文件。

存在性判断 `exists()` 直接落到 `disk_manager_->is_file(name)`，不需要额外的元数据表。

### 3.3 `create_index`：从列定义到可用的索引文件

`create_index(const IndexMeta& index)` 的完整流程：

**① 列定义校验**

要点：
- `INT` / `FLOAT` 的长度必须**严格等于** 4 / 8，否则抛 `InvalidColLengthError`；否则后续 `compare_index_key` 的 `memcpy` 会越界。
- 复合键总长受 `INDEX_MAX_KEY_LENGTH = 512` 约束。
- 列数受 `IndexFileHeader::max_serialized_columns() = 506` 约束（文件头必须放得进一页）。

**② 推导树序**，并用 `page_layout_fits()` 做二次校验。

**③ 写文件头**

`IndexFileHeader` 的序列化是**手写**的定长布局（`src/index/index_types.cpp:64`），字段顺序为：

```
serialized_size | first_free_page | page_count | root_page | column_count
| column_types[0..n) | column_lengths[0..n) | key_length | tree_order
| keys_region_size | first_leaf | last_leaf | unique_flag
```

`deserialize()` 反向读取时会**重算** `keys_region_size_` 并与文件中记录的值比对，同时校验 `col_len_sum == key_length_`、`tree_order_ > 2`、`page_layout_fits()`，任何不一致都抛 `InternalError`。这使得被损坏或手工改写的索引文件不会以"看似正常"的形态进入内存。

**④ 写哨兵页与初始根页**

```cpp
// 1 号页：叶子链表哨兵，初始条件前后均指向初始根节点（也就是初始唯一的叶子节点）
leaf_header->is_leaf = true;
leaf_header->previous_leaf_page = INDEX_INITIAL_ROOT_PAGE;
leaf_header->next_leaf_page = INDEX_INITIAL_ROOT_PAGE;

// 2 号页：初始根节点，空树时唯一的叶子
root_header->is_leaf = true;
root_header->previous_leaf_page = INDEX_LEAF_HEADER_PAGE;
root_header->next_leaf_page = INDEX_LEAF_HEADER_PAGE;
```

哨兵页把叶子链表首尾**闭合成环**：`last_leaf → 哨兵 → first_leaf`。这样"遍历到最后一个叶子"只需判断 `next_leaf == INDEX_LEAF_HEADER_PAGE`，不需要额外的空指针判断；`leaf_begin()` 在空树时返回的正是哨兵页。

**⑤ 设置页分配高水位**

```cpp
disk_manager_->set_fd2pageno(file_descriptor, INDEX_INITIAL_PAGE_COUNT);   // = 3
```

前 3 页已占用，因此新页从 3 号开始分配。

### 3.4 `open_index` / `close_index` 的资源管理

`open_index` 会打开对应的索引文件并获取相应fd，进而构造一个BPlusTree。构造失败时必须回收 fd 以免泄露。`BPlusTree` 构造函数读取 0 号页反序列化文件头，并**重置页分配高水位**：这里用 `max(page_count_, 实际文件页数)` 而不是直接用 `page_count_`，时因为 `page_count_` 会在删除结点时递减（`record_page_deletion()`），若中途崩溃，文件里的实际页数可能大于 `page_count_`。取两者的最大值保证**新分配的页号永远不与文件中已存在的页冲突**——这是避免"页号复用导致旧数据被误读"的关键。

`close_index` 的执行顺序为：先把内存文件头序列化、写回并移出缓存页，再关闭底层文件描述符。若顺序颠倒，缓冲池里残留的脏页可能被后来的、同 fd 编号的另一个文件覆盖，或在淘汰时写回错误的文件。

---

## 四、B+ 树算法：BPlusTree 与 BPlusTreeNode

### 4.1 关键语义前提

**约定 1：内部结点的 `key[i]` 是第 `i` 个孩子子树的最小 key。**

这条约定贯穿了插入、删除、合并、重分配的全过程。内部结点的孩子数等于 key 数。找到 key 所属的孩子利用了这一约定，用一次二分即可查找最后一个包含key值的孩子。

```cpp
page_id_t BPlusTreeNode::internal_lookup(const char* key) {
    int idx = upper_bound(key);            // 第一个 > key 的位置
    if (idx == 0) {
        return get_rid(idx)->page_no;      // 比所有 key 都小 → 第 0 个孩子
    }
    return get_rid(idx - 1)->page_no;      // 最后一个 <= key 的孩子
}
```

**约定 2：比较键时必须按列的语义比较，而不是按字节比较。**

```cpp
int compare_index_key(const char* left, const char* right, ColType type, int column_length) {
    switch (type) {
        case TYPE_INT:   // memcpy 出来按 int 比较
        case TYPE_FLOAT: // memcpy 出来按 float 比较
        case TYPE_STRING: return memcmp(left, right, column_length);
    }
}
```

复合键按列顺序逐列比较，第一列相等才比较第二列（`src/index/b_plus_tree.cpp:56`）。

**约定 3：结点 latch 的加锁顺序是"父 → 子"，且写路径必须自上而下。**

### 4.2 BPlusTreeNode：页内视图的算法

`BPlusTreeNode` 提供了页内的查找、插入和删除算法。

**（1）查找**

`lower_bound` 和 `upper_bound()`是两个二分查找算法，分别返回第一个 >= target的键值对序号和第一个 > target的键值对序号。

`leaf_lookup` 和 `internal_lookup` 封装了上述函数，分别用于叶子结点根据key来查找该结点中的键值对是否存在、内部结点查找目标key所在的孩子结点（子树），分别返回目标key存在与否、目标key所在子树的页号。

**（2）页内插入**

`void BPlusTreeNode::insert_pairs` 将pos右侧的所有键值对从大到小依次向右移动 n 个（避免覆盖），再在空出的pos到pos+n-1部分插入参数给定的键值对。

```cpp
void BPlusTreeNode::insert_pairs(int pos, const char* key, const Rid* rid, int n) {
    for (int i = get_size() - 1; i >= pos; i--) {   // 从后往前搬，避免覆盖
        set_key(i + n, get_key(i));
        set_rid(i + n, *get_rid(i));
    }
    for (int i = 0; i < n; i++) {
        set_key(pos + i, key + i * file_header_->key_length_);
        set_rid(pos + i, rid[i]);
    }
    set_size(get_size() + n);
}
```

`void BPlusTreeNode::insert`是插入一组键值对，逻辑与 `insert_pairs` 完全相同。

**（3）页内删除**

`erase_pair` 逻辑与 `insert` 恰对称，将pos右侧的所有键值对从小到大依次向左搬移即可。

`remove`则是利用 **`(key, Rid)` 二元组**定向删除特定的键值对，两者必须分别完全相同才会删除。

### 4.3 定位叶子：`find_leaf_page` 单趟下行

查找、插入、删除三类操作都在整棵树一把互斥锁（`tree_latch_`）的保护下执行，因此**树的结构在操作期间保持稳定**，下行只需要走一趟，不需要乐观并发的"探测 + 确认"两段式，也不需要逐结点的读写锁。

框架骨架给定的 `find_leaf_page` 就是这条下行路径的唯一实现——查找、插入、删除、范围定位全部调用它，内部结点路由也直接内联在它的循环体里：

1. find_first 为真：直接取叶子链最左端。遍历查找。如果为空树直接返回，否则找到对应的叶节点并返回。
2. 否则利用B+树索引进行查找。如果为空树直接返回，否则利用 `internal_lookup` 找到最后一个 **key <= 目标 key** 的叶节点。必要时记录查找的路径。

关键点：

1. **一次下行**。下行过程中树的结构不会变化（别的线程拿不到锁），所以**不需要路径校验、换根校验**。
2. **路径顺手在过程中收集**。`path` 是可选出参：插入/删除传入 `&path`，下行的同时把祖先结点留在里面，后续的 `update_ancestor_keys`（同步祖先分隔 key）、`insert_into_parent`（向上插入）、`coalesce_or_redistribute`（合并/重分配）都要用这条路径，因此祖先页在操作期间保持 pinned；只读路径（查找、范围定位）传 `nullptr`，祖先页取完即释放 pin。
3. **函数自己不加锁**。`tree_latch_` 不可重入，如果 `find_leaf_page` 在内部再加一次锁，那么"持锁调用它"的路径会立刻自死锁。因此约定：**所有公开操作在入口处加锁，`find_leaf_page` 假定锁已被调用方持有**。
4. **返回值里的 `bool` 恒为 `false`**。粗粒度单锁下没有"根锁"这个概念，整棵树的锁由调用方从头持有到尾。

### 4.4 `get_value`：重复 key 跨叶子的回溯

**同一个 key 的多条记录可能因为分裂而分布在多个相邻叶子里**，而下行只能到达"最后一个 key ≤ 目标 key 的叶子"，因此需要在所找的key是当前叶子最小key时继续到左边的相邻叶子结点去查找。

整个查找逻辑为：在利用 `find_leaf_page` 找到叶子节点后，从第 `upper_bound(key) - 1` 项开始按照以下逻辑不断向左循环查找

1. **正常路径**是 `idx--`——在当前页里从右往左逐槽位比对，相等就放入结果向量中；
2. **`idx` 减到 -1（本页扫完）**时，沿叶子链取上一页，把 `idx` 置为该页的**最大索引**，继续同一个循环；
3. **终止条件**是"当前槽位的 key 不等于目标"——此时它必然**小于**目标，因此本页更左的槽位、以及更左的页面都不可能再命中。

### 4.5 插入：一次下行 + 条件化的祖先同步

插入流程在整棵树锁的保护下简化为以下逻辑：

```
insert_entry
 ├─ ① 空树 → create_root_leaf()
 ├─ ② find_leaf_page()      一次下行，收集路径
 ├─ ③ 唯一性检查（必须在任何修改之前）
 ├─ ④ leaf->insert()
 ├─ ⑤ 叶子最小 key 变了？→ update_ancestor_keys()
 └─ ⑥ 叶子满了？→ split() + insert_into_parent()
```

**三个实现细节**：

1. **唯一性检查必须在任何修改之前**。如果先插入再检查并抛异常，树里会残留一条不该存在的记录。`lab2_b_plus_tree_duplicate_test.UniqueRejectionLeavesTreeUnchanged` 正是校验这一点。

2. **祖先同步条件化可提高效率**。内部结点的 `key[i]` 必须始终等于第 `i` 个孩子子树的最小 key；只有当新 key 真的成了叶子的最小 key 时，祖先才需要改。若无条件地每次都走一遍祖先链（每层含一次 `find_child` 线性扫描），插入会明显变慢。

3. **祖先同步必须在分裂之前**。分裂可能让父结点一分为二，届时叶子所在的父结点就换人了，顺序反了就会同步到错误的结点。

### 4.6 分裂与向上插入

分裂节点 `split(node)` ：

1. **定位分界**：`mid = node->get_size() / 2`，以中位数为界把原结点一分为二；
2. **建新页**：`create_node()` 申请一页，`set_size(0)` 清空键值对数（新建页的页头是旧内容，必须显式清零），`set_parent_page_no()` 继承父指针；
3. **搬右半**：`insert_pairs(0, node->get_key(mid), node->get_rid(mid), node->get_size() - mid)` 把右半部分**复制**进新页；紧接着 `node->set_size(mid)` 把原结点**截断**为左半部分——右半部分的字节仍物理留在原页里，但不再计入 `key_count`；
4. **叶子结点**：新页插在 `node` 与其后继叶子之间——改写 `node` 的 `next_leaf`、新页的 `prev/next_leaf`，并修正后继叶子的 `prev_leaf`；若 `node` 原本就是最后一个叶子，还要更新叶子链表的 `last_leaf` 端点与哨兵页；
5. **内部结点**：新页标记为非叶子，逐个孩子调用 `update_child_parent()` 修正父指针。

向上插入 `insert_into_parent(old_node, key, new_node, …)` ，把新结点接到父结点：

1. 如果 **`idx == 0`（`old_node` 是根）**，新建一个根结点，用 `insert_pair()` 放入两个孩子指针——分隔 key 分别是 `old_node->get_key(0)` 与 `new_node->get_key(0)`；两个孩子改父指针，`write_root_page()` 更新根页号；
2. 不是根，则取父结点 `held[idx - 1]`，用 `find_child()` 定位 `old_node` 的下标，再 `insert_pair(child_index + 1, key, …)` 把新结点插在**指向 old_node 的孩子指针之后**；
3. **父结点也满了**：`split(parent)` 递归分裂，对上一层再调用 `insert_into_parent()`。

这里体现了**约定 1**：新结点插入到父结点中"指向 old_node 的孩子指针之后"，并且父结点用 `new_node->get_key(0)`（新子树的最小 key）作为分隔 key。

### 4.7 删除

删除在整棵树锁的保护下逻辑为：下行 → 定位 → 删除 → 同步祖先 → 处理下溢。

`delete_entry(key, rid, txn)` 的核心步骤为：

1. 入口加锁 `tree_latch_`；空树直接返回 false；
2. `find_leaf_page(key, …, &path)` 一次下行拿到叶子，并顺手收集祖先路径；
3. `find_entry(leaf, key, rid)` 定位槽号——`idx < 0` 说明目标不在这一页，转 ④；否则转 ⑤；
4. **回溯**：`find_in_leaf_chain()` 沿叶子链向左找回真正持有该 Rid 的叶子，命中则交给 `delete_cross_leaf()`，找不到则返回 false；
5. `leaf->remove(key, rid)` 删除该键值对并 `mark_dirty()`；
6. **同步祖先**：`idx == 0`（删掉的正是最小 key）→ `update_ancestor_keys()`；
7. **处理下溢**：根叶子 → `adjust_root()` 收缩树高；非根且 `get_size() < get_min_size()` → `coalesce_or_redistribute()`。

删除路径上有三个分支点：

1. **目标不在路由到的叶子里**（`idx < 0`）：同一个 key 可能分布在多个相邻叶子（因分裂所致），下行只能到达其中最右的一个，需要沿叶子链向左回溯。
2. **目标是最小 key**（`idx == 0`）：祖先里保存的分隔 key 要同步更新。
3. **删除后下溢**（`leaf->get_size() < leaf->get_min_size()`）：需要合并或重分配；根结点则由 `adjust_root` 收缩树高。



**跨叶子删除 `delete_cross_leaf`：** 当同一个 key 分布在多个叶子时，必须找到真正持有该 Rid 的叶子，再沿 parent 指针向上收集祖先、自顶向下取页。

`delete_cross_leaf(key, rid, target_leaf)` 的核心步骤：

1. 从目标叶子沿 `parent` 指针上溯到根，收集页号链；
2. `std::reverse` 把页号链翻成"根 → 叶子"；
3. **自顶向下**逐页 `fetch_node()` 取页，保持"根 → 叶子"的顺序（与其它地方的路径约定一致），祖先页在整个操作期间保持 pinned；
4. 在目标叶子里删除该键值对、必要时同步祖先分隔 key、处理下溢。



**下溢处理 `coalesce_or_redistribute`：**在节点中键值对数量过少时向左右兄弟节点借键值对，如果都不够则合并节点，向上更新。

`coalesce_or_redistribute(node, held, idx, txn)` 的核心步骤：

1. **根结点**不需要合并或重分配，只需要处理树高收缩 → `adjust_root()`；
2. 取父结点 `held[idx - 1]`，用 `find_child()` 定位 `node` 在父结点中的下标 `index`；
3. **选兄弟**：优先取前驱（`index > 0`），没有前驱时取后继；
4. `fetch_node()` 取兄弟结点——粗粒度锁下同一时刻只有一个线程在树里，可以直接**同时持有**兄弟两个结点，不存在锁顺序问题；
5. **判断策略**：两个结点合起来能撑起两个最小结点（`size + neighbor_size >= 2 * min_size`）→ `redistribute()`，随后 `update_ancestor_keys()`；否则 → `coalesce()`。



**合并 `coalesce`：** `coalesce(neighbor_node, node, parent, index, …)` 统一约定"**把右边的结点并入左边的结点，被删除的是右边的那个**"：

1. 由 `index == 0` 判断谁是左（`node` 还是 `neighbor_node`），据此确定 `left` / `right` 以及右孩子在父结点中的下标 `right_index`；
2. `left->insert_pairs(left->get_size(), right->get_key(0), right->get_rid(0), right->get_size())` 把右边的键值对整体搬到左边；
3. **内部结点**：被搬走的孩子要改父指针（`update_child_parent()`）；**叶子结点**：维护叶子链表（`unlink_leaf()`），最右叶子也要同步更新；
4. `parent->erase_pair(right_index)` 删除父结点中右边孩子的键值对；
5. 右边结点已被移出树：**先** `right = IndexNode()` 销毁对右边节点的引用以解除 pin，**再**回收该页、`record_page_deletion()` 记账；
6. 父结点可能因此下溢，继续向上处理。



**根收缩 `adjust_root`：**

`adjust_root(old_root_node, held, idx)` 的核心步骤：

1. **根不是叶子**（树高 > 1）：
   1. 此时根如果恰好只有 1 个孩子，用 `value_at(0)` 取到唯一孩子，`set_parent_page_no(INDEX_NO_PAGE)` 解除它的父指针，`write_root_page(child_page)` **换根**；
   2. 旧根页回收：先 `old_root_node = IndexNode()` 销毁对旧根节点引用以解除 pin，再回收该页、`record_page_deletion()` 记账；

2. **根是叶子且被删空**：整棵树变空——`write_root_page(INDEX_NO_PAGE)` 清空根指针，并复位叶子链表哨兵 `write_leaf_endpoints(INDEX_LEAF_HEADER_PAGE, INDEX_LEAF_HEADER_PAGE)`。

### 4.8 范围定位：`lower_bound` / `upper_bound`

这两个函数返回的是**扫描位置**（`IndexPosition`），而不是 Rid：

```cpp
struct IndexPosition {
    page_id_t page_no{INDEX_NO_PAGE};
    int slot_no{-1};
};
```



`lower_bound(key)` 的核心步骤：

1. 入口加锁；空树 → `leaf_end_locked()`；
2. `find_leaf_page()` 一次下行拿到叶子；
3. **条件化向左回溯**：本页的最小 key 等于目标 key 时才回溯，因为同一个 key 可能跨叶子分裂，此时"第一个 ≥ key"的槽位落在更左边的叶子里；回溯时只要前驱叶子的最大 key 仍然 `>=` 目标 key 就继续往前；
4. 页内 `lower_bound(key)` 二分出槽号；`slot < size` 则返回 `{page_no, slot}`；
5. 本页的 key 全部小于目标 key （仅对应第2步找到的叶子节点中所有key都小的情况） → 答案在下一个叶子的第 0 位：读 `get_next_leaf()`，若是哨兵页则返回 `leaf_end_locked()`，否则返回 `{next_page, 0}`。



`upper_bound(key)` 核心步骤：

1. 入口加锁；空树 → `leaf_end_locked()`；
2. `find_leaf_page()` 一次下行拿到叶子；
3. 页内 `upper_bound(key)` 二分出槽号；命中（`slot < size`）则返回 `{page_no, slot}`；
4. 本页的 key 全部 `<=` 目标 key → 答案在下一页的第 0 位：取 `get_next_leaf()`，若是哨兵页则返回 `leaf_end_locked()`，否则返回 `{next_page, 0}`。



`leaf_begin()` / `leaf_end()` 给出全表扫描的起止位置：

1. `leaf_begin()`：入口加锁 → `find_leaf_page(find_first = true)` 取叶子链最左端 → 返回 `{page_no, 0}`；空树时返回哨兵页 `{INDEX_LEAF_HEADER_PAGE, 0}`；
2. `leaf_end()`：入口加锁 → `leaf_end_locked()` 读叶子链尾端点 → 返回 `{last_leaf, size}`。

`leaf_begin()` 就是 `find_leaf_page(find_first = true)` 分支的对外包装，`leaf_end()` 则直接读叶子链尾端点。`leaf_end()` 指向"最后一个叶子的最后一个槽位之后"，正是 `IndexScan` 的终止哨兵。

### 4.9 并发控制：粗粒度单锁

并发控制采用实验任务 4 的"**粗粒度并发**"：对整棵树加一把锁，让查找、插入、删除互斥。

```cpp
mutable std::mutex tree_latch_;
```

| 锁 | 类型 | 保护对象 | 持有时长 |
|---|---|---|---|
| `tree_latch_` | `std::mutex` | 整棵索引树（页内内容 + 父子关系 + 叶子链表） | 整个公开操作 |

**设计要点**：

- **锁的粒度覆盖整棵树**，所以树的结构在整个操作期间稳定。这带来三个直接简化：
  1. 写路径只需要**一次下行**（不需要乐观并发的"探测 + 确认"两段式，也不需要路径校验与重试循环）；
  2. 不需要逐结点的读写锁，也就不需要结点 latch 表、结构锁、根锁；
  3. 合并/重分配时可以**同时持有兄弟两个结点**，不存在 AB-BA 死锁环，也就不需要"先放手再按页号顺序拿锁"的规避逻辑。
- **所有公开操作在入口处加锁**：`get_value` / `insert_entry` / `delete_entry` / `lower_bound` / `upper_bound` / `leaf_begin` / `leaf_end`。
- **内部辅助函数一律不加锁**：`find_leaf_page` / `find_in_leaf_chain` / `find_entry` / `leaf_end_locked` 等只在已持锁的上下文中调用。`std::mutex` 不可重入，任何"持锁时再调用会加锁的公开函数"的路径都会自死锁。
- **`IndexNode` 的 latch 接口保留但不再使用**：`IndexNode` 类本身未改动（框架测试 `framework_index_node_test` 依赖它的 pin 语义），`release_latch()` / `relatch()` 仍在类中，但索引实现不再调用。

---

## 五、索引扫描器 IndexScan：实现原理与细节

### 5.1 接口与职责

`IndexScan` 实现框架定义的 `RecScan` 抽象接口（`src/common/defs.h:43`）：

```cpp
class RecScan {
public:
    virtual ~RecScan() = default;
    virtual void next() = 0;
    virtual bool is_end() const = 0;
    virtual Rid rid() const = 0;
};
```

它把 B+ 树的**结构化定位**（`lower_bound`/`upper_bound` 返回的 `IndexPosition`）与**顺序遍历**解耦：

```cpp
class IndexScan : public RecScan {
private:
    const BPlusTree* tree_;
    IndexPosition position_;   // 当前扫描位置
    IndexPosition end_;        // 终止位置

public:
    IndexScan(const BPlusTree* tree, const IndexPosition& begin, const IndexPosition& end)
        : tree_(tree), position_(begin), end_(end) {}

    void next() override;
    bool is_end() const override { return position_ == end_; }
    Rid rid() const override;
    const IndexPosition& position() const noexcept { return position_; }
};
```

### 5.2 `next()`：跨页推进

`IndexScan::next()` 的核心步骤（框架代码，未改动）：

1. `tree_->fetch_node(position_.page_no)` 取当前叶子页（**每次 next() 取一次页**）；
2. 槽号加一 `++position_.slot_no`；
3. 如果当前页**不是**最后一个叶子，且槽号越过了本叶子的末尾 → 槽号归零、跳到 `node->get_next_leaf()`；
4. 如果当前页已经是最后一个叶子，则允许槽号越界，此时 `position_` 恰好等于 `leaf_end()`（`{last_leaf, size}`），`is_end()` 转真，扫描结束。

**这就是 `leaf_end()` 的设计意图**：`end_` 不是一个独立的哨兵值，而是"最后一个叶子的最后一个槽位之后"这个真实位置，因此 `is_end()` 只是一次相等比较，无需额外标志位。

### 5.3 `rid()`：从扫描位置取回记录位置

`IndexScan::rid()` 只是把当前扫描位置转交给 `tree_->get_rid(position_)`。`BPlusTree::get_rid(position)` 的核心步骤：

1. `fetch_node(position.page_no)` 取该位置所在的叶子页；
2. 校验位置有效（页有效且 `slot_no` 落在 `[0, size)` 内），否则抛 `IndexEntryNotFoundError()`；
3. 返回 `*node->get_rid(position.slot_no)`——即该槽位记录的物理位置。

### 5.4 两种典型使用范式

**范式 A：等值扫描（取某个 key 的所有记录）**

```cpp
std::vector<Rid> ScanKey(int key) {
    std::vector<Rid> rids;
    for (IndexScan scan(tree_.get(),
                        tree_->lower_bound(reinterpret_cast<const char*>(&key)),
                        tree_->upper_bound(reinterpret_cast<const char*>(&key)));
         !scan.is_end();
         scan.next()) {
        rids.push_back(scan.rid());
    }
    return rids;
}
```

**范式 B：全表顺序扫描**

```cpp
for (IndexScan scan(tree_.get(), tree_->leaf_begin(), tree_->leaf_end());
     !scan.is_end();
     scan.next()) {
    Rid rid = scan.rid();     // 表记录的物理位置
    // …按 rid 回表取记录…
}
```

### 5.5 实现细节与边界

| 细节 | 说明 |
|---|---|
| 不持有 latch | `IndexScan::next()` 调用的是 `fetch_node()`（无锁），不是 `fetch_node_latched()`。因此扫描期间若树发生结构变化，扫描可能读到不一致的视图。框架层的顺序扫描（`SeqScanExecutor`）同样是无锁的，这与 Lab 3 的隔离级别要求一致。 |

---

## 六、性能瓶颈分析

### 6.1 存在的瓶颈

| 类别 | 来源 | 涉及瓶颈 |
|---|---|---|
| ① **规范强制** | 实验规范明确要求 | 页内线性搬移、二分查找的比较次数 |
| ② **框架 / Lab 1 ** | `index_scan.cpp`（框架提供）、`buffer_pool_manager.cpp`（Lab 1） | 扫描每行 2 次取页、缓冲池全局锁 |

Lab 1 的 `BufferPoolManager` 目前用一把全局锁把所有页访问串行化，导致**索引层再提供细粒度并发也换不来任何并行度**——上层根本不让两个页访问同时发生。在不修改Lab1的相关内容的前提下，仅在Lab2的索引相关代码中实现细粒度并发不会带来收益而只会增加成本。

### 6.2 瓶颈一：`IndexScan` 每读一行就要取两次页

**现象**：全表扫描 10 万行需要 **200,001 次缓冲池取页**，而实际只需要读 458 个叶子页——多做了 **436 倍**的无效取页。

**代码位置**：`src/index/index_scan.cpp:11`（框架代码，未被本实验改动）

```cpp
void IndexScan::next() {
    IndexNode node = tree_->fetch_node(position_.page_no);   // ← 每次取一次页
    ...
}
Rid IndexScan::rid() const { return tree_->get_rid(position_); }  // ← 又取一次页
```

`next()` 为了判断"槽号是否越界、是否要跳到下一个叶子"，必须读一次当前叶子；而 `rid()` 为了取出槽位对应的 Rid，又把同一个叶子取了一次。

**实测代价**：

| 方式 | 每行延迟 | 10 万行耗时 |
|---|---:|---:|
| `IndexScan`（next + rid） | 0.346 µs | 34.6 ms |
| `IndexScan`（仅 next） | 0.192 µs | 19.2 ms |
| 逐叶子页遍历（理想） | 0.0016 µs | 0.2 ms |

**改进方向**：让 `IndexScan` 缓存当前叶子的 `IndexNode`，只在跨页时重新取页。这样每行的取页次数从 2 次降到约 0 次（跨页时 1 次），全表扫描的缓冲池操作减少两个数量级。需要注意缓存的 `IndexNode` 会持有 pin，必须在 `IndexScan` 析构时释放（`IndexNode` 已是 RAII，直接作为成员即可）。

### 6.3 瓶颈二：缓冲池的全局互斥锁

**现象**：多线程点查**不随线程数加速，甚至变慢**：

| 线程数 | 吞吐 | 相对单线程 |
|---:|---:|---:|
| 1 | 19,794,827 ops/s | 1.00× |
| 2 | 9,302,142 ops/s | 0.47× |
| 4 | 11,623,312 ops/s | 0.59× |
| 8 | 7,911,347 ops/s | 0.40× |

```cpp
mutable std::mutex latch_;   ///< 保护页表、空闲链表、帧内容、磁盘读写和诊断快照

Page* BufferPoolManager::fetch_page(PageId page_id) {
    std::scoped_lock lock{latch_};     // ← 全局锁
    auto iter = page_table_.find(page_id);
    ...
    disk_manager_->read_page(page_id.fd, page_id.page_no, page->get_data(), PAGE_SIZE);
    // ↑ 磁盘 I/O 也在锁内！
    ...
}
```

**根因**：一把 `std::mutex` 同时保护了**页表查找、空闲链表、帧内容、磁盘读写**四件事。这意味着：

- 任何一次页访问（哪怕是纯内存的哈希查找）都要抢全局锁；
- **磁盘 I/O 发生在锁内**，一次缺页会把所有其他线程的页访问全部阻塞住。

索引层的细粒度 latch 再精细，也被这一层全局锁抵消了——这正是上表中"线程越多越慢"的原因，也是"在 Lab 2 范围内再怎么优化并发也换不来并行度"的根本原因。

**改进方向**：

1. 把 `latch_` 拆成"页表锁"和"帧/磁盘锁"两把，页表查找用 `std::shared_mutex`；
2. 缺页时**先在锁外读磁盘**，再进锁安装到帧（用版本号或状态机避免竞态）；
3. 更彻底的做法是分片页表（sharded page table）或用 `std::shared_mutex` + 每帧独立 latch。

### 6.4 瓶颈三：删除路径仍然比插入贵

实测（Release，10 万条）：

| 操作 | 延迟 | 每操作取页 |
|---|---:|---:|
| 顺序插入 | 0.757 µs | 2.18 |
| 随机插入 | 1.978 µs | 2.18 |
| 删除 | 2.882 µs | 2.48 |

删除比随机插入贵约 46%，原因组合：删除除了下行查找，还要判断是否下溢（需要取兄弟结点页）、可能取父结点页、以及 `delete_page` 回收页面；跨叶子删除还要额外做一次叶子链回溯。

**改进方向**：对 `find_in_leaf_chain` 加"同叶子优先 + 缓存前驱叶页"的短路。

### 6.5 瓶颈四：键比较函数的间接寻址开销

复合键比较的逻辑是"**逐列比较**"：`offset` 从 0 开始，对每一列调用单列版的 `compare_index_key()`；某一列不等就立即返回该列的比较结果，相等则把 `offset` 前移该列长度、继续比下一列；所有列都相等则返回 0。

问题有三层：

1. 二分查找的**每一次**比较都会调用这个函数，调用次数为 `O(log₂(max_size) × 列数)`，即单列 int 索引约 9 次/查找；
2. 每次调用都要访问两个 `std::vector` 的元素（它们是**类的成员**，通过 `file_header_` 指针访问，编译器难以内联和缓存）；
3. 复合索引下每次比较还要循环。

另外 `TYPE_INT` 的比较每次都做 `memcpy` 出一个 `int` 再比较——这是必要的（不能 `memcmp`，负数字节序相反），但可以针对单列 int 走一条特化路径。

**改进方向**：把列类型/长度展开成固定大小的 POD 数组放进 `IndexFileHeader`，或把 `compare_index_key` 移到头文件并声明为 `inline`，让编译器看到定义；对"单列 int"走特化快路径。

## 七、实验总结

本实验实现了完整的数据库索引管理：`IndexManager` 管索引文件生命周期与文件头持久化，`BPlusTree`/`BPlusTreeNode` 完成查找、插入、删除、分裂合并与范围定位，`IndexScan` 沿叶子链表支持等值与区间扫描，并发采用整树一把互斥锁。6 个测试目标、20 个用例全部通过；随机插入 1.978 µs、删除 2.882 µs。剩余瓶颈在于扫描每行两次取页、缓冲池全局锁等位置，可以在未来进一步进行优化。

