# `src/index` 模块函数总结

> 覆盖 `src/index` 下全部 4 组头/源文件，共 **8 个文件**、**99 个函数/成员函数**（含构造函数、内联实现与运算符重载）。
> 标注 **[Todo]** 的条目表示当前仍是实验骨架、等待学生实现；标注 **[框架]** 的条目表示框架已经实现，可直接调用。

## 一、模块总览

| 文件 | 行数 | 主要职责 | 核心类型 | 函数数 |
|------|------|----------|----------|--------|
| `index_types.h` / `index_types.cpp` | 95 / 160 | 页布局常量、`IndexPageHeader`、`IndexFileHeader` 序列化、`IndexPosition` | `IndexFileHeader`、`IndexPosition` | 12 |
| `b_plus_tree.h` / `b_plus_tree.cpp` | 272 / 608 | 键比较、页内视图、RAII 页句柄、B+ 树查找/插入/删除/分裂/合并 | `BPlusTreeNode`、`IndexNode`、`BPlusTree` | 71 |
| `index_manager.h` / `index_manager.cpp` | 50 / 179 | 索引文件的创建、打开、关闭、删除、命名 | `IndexManager` | 11 |
| `index_scan.h` / `index_scan.cpp` | 31 / 23 | 沿叶子链表顺序遍历索引项 | `IndexScan` | 5 |

### 层与调用关系

```
IndexManager  ──创建/打开──►  BPlusTree  ──fetch_node/create_node──►  IndexNode  ──operator->──►  BPlusTreeNode
     │                                                                                          │
     │ 写文件头                                                                        操作页内键值对
     ▼                                                                                          ▼
IndexFileHeader (磁盘页 0)                                          IndexPageHeader + keys[] + rids[]
```

### 磁盘页布局

索引文件前三页由框架预留：

| 页号 | 内容 |
|------|------|
| 0 | `IndexFileHeader` 的序列化数据 |
| 1 | 叶子链表哨兵页（`is_leaf = true`，前后均指向初始根） |
| 2 | 初始根页，也是空树唯一的叶子页 |

普通节点页的内存布局：`IndexPageHeader` → 定长键数组（长度 `keys_region_size_`）→ `Rid` 数组。
键与 `Rid` 使用同一下标一一对应；内部节点的 `Rid::page_no` 表示孩子页号，叶节点的 `Rid` 表示表记录位置。

### 模块级常量（`index_types.h`）

| 常量 | 值 | 含义 |
|------|-----|------|
| `INDEX_NO_PAGE` | `-1` | 无效页号哨兵 |
| `INDEX_FILE_HEADER_PAGE` | `0` | 文件头所在页 |
| `INDEX_LEAF_HEADER_PAGE` | `1` | 叶子链表哨兵页 |
| `INDEX_INITIAL_ROOT_PAGE` | `2` | 初始根页 |
| `INDEX_INITIAL_PAGE_COUNT` | `3` | 初始已分配页数 |
| `INDEX_MAX_KEY_LENGTH` | `512` | 复合键最大字节数 |

---

## 二、`index_types.h` / `index_types.cpp`

### 2.1 `struct IndexPageHeader` [框架]

节点页开头的固定布局，所有字段均为 POD。

| 字段 | 类型 | 含义 |
|------|------|------|
| `next_free_page` | `page_id_t` | 空闲页链表指针，当前实验暂未使用 |
| `parent_page` | `page_id_t` | 父节点页号；根节点为 `INDEX_NO_PAGE` |
| `key_count` | `int` | 当前节点中的键值对数量 |
| `is_leaf` | `bool` | 是否为叶节点 |
| `previous_leaf_page` | `page_id_t` | 前一叶节点页号，仅叶节点有效 |
| `next_leaf_page` | `page_id_t` | 后一叶节点页号，仅叶节点有效 |

伴随 `static_assert(sizeof(IndexPageHeader) % alignof(Rid) == 0)`，保证后续 `Rid` 数组的对齐。

### 2.2 `class IndexFileHeader` [框架]

索引文件头在内存中的表示，并负责稳定的磁盘序列化。

**成员变量**

| 字段 | 含义 |
|------|------|
| `first_free_page_` | 第一个空闲页页号 |
| `page_count_` | 已分配页面数量 |
| `root_page_` | 根节点页号 |
| `column_count_` | 复合索引包含的列数 |
| `column_types_` | 各列类型，顺序即复合键顺序 |
| `column_lengths_` | 各列定长字节数 |
| `key_length_` | 一个完整复合键的字节数 |
| `tree_order_` | 单个节点可容纳的最大键值对数 |
| `keys_region_size_` | 对齐后的键数组区域字节数 |
| `first_leaf_` / `last_leaf_` | 首/末叶节点页号 |
| `unique_` | 是否为唯一索引；默认允许重复键 |
| `serialized_size_` | 文件头序列化后的字节数 |

**函数清单**

| 函数 | 类型 | 说明 |
|------|------|------|
| `static constexpr size_t fixed_serialized_size()` | 静态 | 固定部分序列化长度 = `sizeof(page_id_t) * 4 + sizeof(int) * 7` |
| `static constexpr size_t max_serialized_columns()` | 静态 | 单页文件头能容纳的最大列数 = `(PAGE_SIZE - fixed) / (sizeof(ColType) + sizeof(int))` |
| `static constexpr size_t serialized_size(size_t column_count)` | 静态 | 给定列数时文件头的序列化总字节数 |
| `static int calculate_keys_region_size(int tree_order, int key_length)` | 静态 | 计算按 `alignof(Rid)` 对齐后的键区字节数；参数非法时抛 `InternalError` |
| `static bool page_layout_fits(int tree_order, int key_length)` | 静态 | 校验 `sizeof(IndexPageHeader) + keys_region + (order+1) * sizeof(Rid) <= PAGE_SIZE` |
| `IndexFileHeader()` | 构造函数 | 默认构造，所有字段取默认值 |
| `IndexFileHeader(first_free_page, page_count, root_page, column_count, key_length, tree_order, keys_region_size, first_leaf, last_leaf, unique = false)` | 构造函数 | 全参构造 |
| `void update_serialized_size()` | 方法 | 依据 `column_count_` 刷新 `serialized_size_`；列数越界抛 `InternalError` |
| `void serialize(char* dest) const` | 方法 | 按固定顺序写出文件头；各字段长度自洽性校验失败抛 `InternalError` |
| `void deserialize(const char* src, size_t src_len = PAGE_SIZE)` | 方法 | 从页首字节读回文件头；键长/树阶/布局一致性校验失败抛 `InternalError` |

> 序列化字段顺序：`serialized_size_` → `first_free_page_` → `page_count_` → `root_page_` → `column_count_` → `column_types_[]` → `column_lengths_[]` → `key_length_` → `tree_order_` → `keys_region_size_` → `first_leaf_` → `last_leaf_` → `unique_`。

### 2.3 `struct IndexPosition` [框架]

叶子页号 + 槽号组成的扫描位置。

| 成员 | 说明 |
|------|------|
| `page_no` | 叶子页号，默认 `INDEX_NO_PAGE` |
| `slot_no` | 页内槽号，默认 `-1` |

| 函数 | 说明 |
|------|------|
| `friend bool operator==(const IndexPosition&, const IndexPosition&) noexcept` | 页号与槽号都相同则相等 |
| `friend bool operator!=(const IndexPosition&, const IndexPosition&) noexcept` | `!(lhs == rhs)` |

> 注意语义差别：`IndexPosition` 描述**索引内部位置**，`Rid` 描述**表记录位置**，二者不可混用。

---

## 三、`b_plus_tree.h` / `b_plus_tree.cpp`

### 3.1 `enum class IndexOperation` [框架]

查找叶节点时的操作类型：`Find`、`Insert`、`Delete`。写操作后续需配合并发控制。

### 3.2 自由函数：键比较 [框架]

| 函数 | 说明 |
|------|------|
| `int compare_index_key(const char* left, const char* right, ColType type, int column_length)` | 按字段类型比较两个定长索引键。`TYPE_INT` 要求长度恰为 `sizeof(int)`，`TYPE_FLOAT` 要求恰为 `sizeof(float)`，`TYPE_STRING` 用 `memcmp`；返回 `-1/0/1`。参数非法抛 `InternalError` |
| `int compare_index_key(const char* left, const char* right, const std::vector<ColType>& column_types, const std::vector<int>& column_lengths)` | 复合键按列序逐列比较，首个不相等列的结果即返回值；两个数组长度不一致抛 `InternalError` |

### 3.3 `class BPlusTreeNode` — 页内视图 [部分框架 / 部分 Todo]

页内视图：键、Rid、孩子页号。**不拥有 Page，也不负责 pin**；不要单独 `new`，通过 `IndexNode::operator->` 使用。

**私有成员**

| 字段 | 含义 |
|------|------|
| `file_header_` | 节点所在索引文件的元数据 |
| `page_` | 缓冲池中固定的页面 |
| `page_header_` | 页面头（`IndexPageHeader*`） |
| `keys_` | 连续存放的定长键 |
| `rids_` | 与键位置一一对应的 `Rid` |

**函数清单**

| 函数 | 状态 | 说明 |
|------|------|------|
| `BPlusTreeNode()` | 框架 | 默认构造，空视图 |
| `BPlusTreeNode(const IndexFileHeader* file_header, Page* page)` | 框架 | 由页首字节重定位出 `page_header_`、`keys_`、`rids_` 三个视图指针 |
| `int get_size() const noexcept` | 框架 | 当前键值对数量 = `page_header_->key_count` |
| `void set_size(int size)` | 框架 | 设置键值对数量 |
| `int get_max_size() const noexcept` | 框架 | 最大键值对数 = `tree_order_ + 1` |
| `int get_min_size() const noexcept` | 框架 | 最小键值对数 = `get_max_size() / 2` |
| `int key_at(int i) const` | 框架 | 读出第 `i` 个键的 `int` 值（按 `sizeof(int)` 拷贝） |
| `page_id_t value_at(int i) const noexcept` | 框架 | 第 `i` 个孩子结点的页号 = `get_rid(i)->page_no` |
| `page_id_t get_page_no() const noexcept` | 框架 | 当前节点页号 |
| `PageId get_page_id() const noexcept` | 框架 | 当前节点的 `PageId`（含 fd） |
| `page_id_t get_next_leaf() const noexcept` | 框架 | 后一叶节点页号 |
| `page_id_t get_prev_leaf() const noexcept` | 框架 | 前一叶节点页号 |
| `page_id_t get_parent_page_no() const noexcept` | 框架 | 父节点页号 |
| `bool is_leaf_page() const noexcept` | 框架 | 是否叶节点 |
| `bool is_root_page() const noexcept` | 框架 | 父页号是否为 `INDEX_NO_PAGE` |
| `void set_next_leaf(page_id_t page_no)` | 框架 | 设置后一叶节点页号 |
| `void set_prev_leaf(page_id_t page_no)` | 框架 | 设置前一叶节点页号 |
| `void set_parent_page_no(page_id_t parent)` | 框架 | 设置父节点页号 |
| `char* get_key(int key_idx) const` | 框架 | 第 `key_idx` 个键的字节地址 = `keys_ + idx * key_length_` |
| `Rid* get_rid(int rid_idx) const` | 框架 | 第 `rid_idx` 个 `Rid` 的地址 |
| `void set_key(int key_idx, const char* key)` | 框架 | 拷贝 `key_length_` 字节到第 `key_idx` 个键 |
| `void set_rid(int rid_idx, const Rid& rid)` | 框架 | 设置第 `rid_idx` 个 `Rid` |
| `int lower_bound(const char* target) const` | **[Todo]** | 查找第一个 `>= target` 的键下标，范围 `[0, num_key)`；返回 `num_key` 表示目标大于最后一个键。建议用 `compare_index_key()` 二分比较 |
| `int upper_bound(const char* target) const` | **[Todo]** | 查找第一个 `> target` 的键下标，范围 `[0, num_key]`。内部节点定位孩子时返回 `0` 表示目标比第一个键还小（只出现在最左路径） |
| `void insert_pairs(int pos, const char* key, const Rid* rid, int n)` | **[Todo]** | 在 `pos` 处插入 `n` 个连续键值对，分别插入键区与 Rid 区，并更新键数量 |
| `page_id_t internal_lookup(const char* key)` | **[Todo]** | 内部节点查找目标键所在孩子子树，返回其页号；目标小于第一个键时走第一个孩子 |
| `bool leaf_lookup(const char* key, Rid** value)` | **[Todo]** | 叶节点按键查找，命中时通过传出参数 `value` 返回 `Rid` |
| `int insert(const char* key, const Rid& value)` | **[Todo]** | 在节点中按序插入单个键值对，返回插入后的键值对数量；相同 key 可并存，插在已有相同 key 之后 |
| `void insert_pair(int pos, const char* key, const Rid& rid)` | 框架（内联） | `insert_pairs(pos, key, &rid, 1)` 的单键包装 |
| `void erase_pair(int pos)` | **[Todo]** | 删除 `pos` 处的键与 Rid，并更新键数量 |
| `int remove(const char* key, const Rid& rid)` | **[Todo]** | 删除指定的 `(key, rid)` 键值对，返回删除后的键值对数量；同一 key 可能有多条，须同时匹配 rid |
| `page_id_t remove_and_return_only_child()` | 框架 | 内部节点只含 1 个键时，取出唯一孩子页号并清空自身；前后各有 `assert` 校验 |
| `int find_child(const BPlusTreeNode* child) const` | 框架 | 在父节点中查找 `child` 所在下标，命中范围 `[0, key_count)`；未命中触发 `assert` |

### 3.4 `class IndexNode` — 进页句柄（RAII）[框架]

离开作用域即 unpin。`operator->` 得到页内视图 `BPlusTreeNode`。

| 函数 | 说明 |
|------|------|
| `IndexNode() noexcept = default` | 默认构造，空句柄（`valid()` 为 false） |
| `IndexNode(const IndexFileHeader* file_header, PageGuard guard)` | 接管 guard，并构造页内视图 |
| `IndexNode(IndexNode&& other) noexcept` | 移动构造，转移 guard 并清空源对象的视图 |
| `IndexNode& operator=(IndexNode&& other) noexcept` | 移动赋值，自赋值检查 |
| `IndexNode(const IndexNode&) = delete` | 禁止拷贝 |
| `IndexNode& operator=(const IndexNode&) = delete` | 禁止拷贝赋值 |
| `bool valid() const noexcept` | 是否持有有效页面 |
| `BPlusTreeNode* operator->() noexcept` | 可写页内视图 |
| `const BPlusTreeNode* operator->() const noexcept` | 只读页内视图 |
| `BPlusTreeNode& node() noexcept` | 可写视图引用 |
| `const BPlusTreeNode& node() const noexcept` | 只读视图引用 |
| `void mark_dirty() noexcept` | 标记页面为脏 |
| `PageGuard release() noexcept` | 交出 pin（仅任务 4 选做「蟹行」需要），同时清空本地视图 |

### 3.5 `class BPlusTree` [部分框架 / 部分 Todo]

管理一个索引文件中的 B+ 树。拥有 `IndexFileHeader`，不拥有磁盘管理器和缓冲池管理器。
友元：`IndexScan`、`IndexManager`、`BPlusTreeInvariantChecker`。

**私有成员**

| 字段 | 含义 |
|------|------|
| `disk_manager_` | 非拥有指针 |
| `buffer_pool_manager_` | 非拥有指针 |
| `file_descriptor_` | 索引文件描述符 |
| `file_header_` | 独占的内存文件头副本 |
| `root_latch_` | 根节点闩锁（并发控制用） |

**函数清单**

| 函数 | 状态 | 说明 |
|------|------|------|
| `BPlusTree(DiskManager*, BufferPoolManager*, int file_descriptor)` | 框架 | 打开索引：读取页 0 反序列化文件头；用 `max(page_count_, 物理页数)` 设置 fd→pageno 映射，避免复用已存在页 |
| `~BPlusTree() = default` | 框架 | 默认析构 |
| `bool get_value(const char* key, std::vector<Rid>* result, Transaction* transaction)` | **[Todo]** | 查找指定 key 对应的全部 `Rid`（非唯一索引同一 key 可能有多条，且可能跨叶子分布） |
| `std::pair<IndexNode, bool> find_leaf_page(const char* key, IndexOperation operation, Transaction* transaction, bool find_first = false)` | **[Todo]** | 从根向下找到目标键所在叶节点，返回 `{叶子节点, 根是否加锁}`；`find_first = true` 时从叶子链最左端开始 |
| `page_id_t insert_entry(const char* key, const Rid& value, Transaction* transaction)` | **[Todo]** | 插入键值对，返回插入到的叶节点页号。唯一索引下 key 已存在时抛 `DuplicateKeyError` 且树保持不变 |
| `IndexNode split(IndexNode& node)` | **[Todo]** | 把节点平均拆成左右两半，右半部分成为新右兄弟节点；叶子需维护 prev/next 叶子链，内部节点需更新孩子的父指针 |
| `void insert_into_parent(IndexNode& old_node, const char* key, IndexNode& new_node, Transaction* transaction)` | **[Todo]** | 分裂后向上递归：把新节点的首键插入父节点，父节点满了则继续分裂；旧节点为根时新建根 |
| `bool delete_entry(const char* key, const Rid& rid, Transaction* transaction)` | **[Todo]** | 删除指定的 `(key, rid)`，同一 key 的其他记录保留；成功后调用 `coalesce_or_redistribute` |
| `bool coalesce_or_redistribute(IndexNode& node, Transaction* transaction = nullptr, bool* root_is_latched = nullptr)` | **[Todo]** | 删除后判断是否需要合并/重分配。兄弟 + 本节点键数 `>= 2 * min_size` 则重分配，否则合并；根节点走 `adjust_root` |
| `bool adjust_root(IndexNode& old_root_node)` | **[Todo]** | 根节点处理：内部根只剩 1 个键则其孩子升为新根；叶根变空则更新 root 页号；其余情况不动 |
| `void redistribute(IndexNode& neighbor_node, IndexNode& node, IndexNode& parent, int index)` | **[Todo]** | 与兄弟重分配一个键值对。`index == 0` 时兄弟在右侧，取兄弟首键移到 node 末尾；`index > 0` 时兄弟在左侧，取兄弟末键移到 node 开头。同时更新父节点分隔键与孩子父指针 |
| `bool coalesce(IndexNode& neighbor_node, IndexNode& node, IndexNode& parent, int index, Transaction* transaction, bool* root_is_latched)` | **[Todo]** | 合并 node 与其前驱。若传入时 node 在左（`index == 0`）先交换两者，保证 node 在右；把 node 键值对移入前驱、删除 node 页、从父节点移除 node 条目，返回父节点是否需要被删除 |
| `IndexPosition lower_bound(const char* key)` | **[Todo]** | 全树中第一个 `key >= 目标` 的索引项位置。位置规范：落在非末叶末尾（`slot_no == size`）时应改为下一叶的第 0 槽；全部小于目标时返回 `leaf_end()` |
| `IndexPosition upper_bound(const char* key)` | **[Todo]** | 全树中第一个 `key > 目标` 的索引项位置，位置规范同 `lower_bound()` |
| `IndexPosition leaf_end() const` | 框架 | 指向最后叶子最后一个槽位之后，可作为 `IndexScan` 终点；取页失败抛 `InternalError` |
| `IndexPosition leaf_begin() const` | 框架 | 指向第一个叶子的第 0 槽，可作为 `IndexScan` 起点 |
| `IndexNode fetch_node(page_id_t page_no) const` | 框架 | 通过缓冲池 `fetch_page_guard` 取页并构造 `IndexNode` |
| `IndexNode create_node()` | 框架 | 分配新页并构造 `IndexNode`，同时 `page_count_++`；分配失败返回空 `IndexNode` |
| `void update_ancestor_keys(IndexNode& node)` | 框架 | 沿父链向上，用子节点首键修正父节点中对应的分隔键；相同则提前结束 |
| `void unlink_leaf(IndexNode& leaf)` | 框架 | 从叶子链表中摘除该叶子（修补前后叶的互指）；失败时回滚，属框架内部实现 |
| `void record_page_deletion()` | 框架 | `page_count_--` |
| `void update_child_parent(IndexNode& node, int child_idx)` | 框架 | 把 `node` 的第 `child_idx` 个孩子的父页号更新为 `node` 的页号；叶节点直接跳过 |
| `Rid get_rid(const IndexPosition& position) const` | 框架 | 由索引位置取出 `Rid`；位置非法时抛 `IndexEntryNotFoundError` |
| `bool is_unique() const` | 框架 | 该索引是否施加唯一约束（读 `file_header_->unique_`） |
| `void set_root_page(page_id_t root)` | 框架（私有内联） | 设置 `file_header_->root_page_` |
| `bool is_empty() const` | 框架（私有内联） | `root_page_ == INDEX_NO_PAGE` 即为空树 |

---

## 四、`index_manager.h` / `index_manager.cpp`

### `class IndexManager` [框架]

管理索引文件的生命周期。不实现 B+ 树算法，只负责准备索引文件、持久化文件头，并为已打开的索引创建 `BPlusTree` 对象。

**私有成员**：`disk_manager_`、`buffer_pool_manager_`（均为非拥有指针）。

| 函数 | 说明 |
|------|------|
| `IndexManager(DiskManager* disk_manager, BufferPoolManager* buffer_pool_manager)` | 构造函数 |
| `std::string make_index_name(const std::string& table_name, const std::vector<std::string>& index_columns) const` | 由表名与列名拼出 `表名_列1_列2.idx` |
| `std::string make_index_name(const std::string& table_name, const std::vector<ColMeta>& index_columns) const` | 同上，使用 `ColMeta::name` |
| `bool exists(const std::string& table_name, const std::vector<ColMeta>& index_columns) const` | 索引文件是否已存在（`disk_manager_->is_file`） |
| `bool exists(const std::string& table_name, const std::vector<std::string>& index_columns) const` | 同上 |
| `void create_index(const IndexMeta& index)` | 创建索引文件：校验列数与列长（`TYPE_INT` 需等于 4，`TYPE_FLOAT` 需等于 4，字符串任意）；计算 `key_length`（上限 `INDEX_MAX_KEY_LENGTH`）；推导 `tree_order` 并逐级下调直到 `page_layout_fits`；写文件头、哨兵页、初始根页；设置 fd→pageno 映射 |
| `void destroy_index(const std::string& table_name, const std::vector<ColMeta>& index_columns)` | 删除索引文件 |
| `void destroy_index(const std::string& table_name, const std::vector<std::string>& index_columns)` | 删除索引文件 |
| `std::unique_ptr<BPlusTree> open_index(const std::string& table_name, const std::vector<ColMeta>& index_columns)` | 打开索引并构造 `BPlusTree`；构造失败时关闭 fd 后重抛 |
| `std::unique_ptr<BPlusTree> open_index(const std::string& table_name, const std::vector<std::string>& index_columns)` | 同上 |
| `void close_index(const BPlusTree* index)` | 写回文件头 → `discard_file_pages` 丢弃缓冲页 → 关闭 fd（顺序不可颠倒，fd 会被后续打开的文件复用） |

---

## 五、`index_scan.h` / `index_scan.cpp`

### `class IndexScan : public RecScan` [框架]

沿 B+ 树叶子链表顺序遍历记录位置。

**私有成员**：`tree_`（`const BPlusTree*`）、`position_`（当前位置）、`end_`（结束位置）。

| 函数 | 说明 |
|------|------|
| `IndexScan(const BPlusTree* tree, const IndexPosition& begin, const IndexPosition& end)` | 构造函数，设置起点与终点 |
| `void next() override` | 前进到下一个索引项；当前页槽位用尽且不是最后叶子时，跨到后继叶子页的第 0 槽 |
| `bool is_end() const override` | `position_ == end_` |
| `Rid rid() const override` | 当前位置对应的表记录位置（委托 `BPlusTree::get_rid`） |
| `const IndexPosition& position() const noexcept` | 返回当前索引位置引用 |

---

## 六、待实现清单（`[Todo]` 汇总）

`b_plus_tree.cpp` 中共 **20 个**待补全函数，全部集中在 `BPlusTreeNode` 与 `BPlusTree` 两个类。

### `BPlusTreeNode`（8 个）

| 函数 | 归属实验要求 |
|------|--------------|
| `lower_bound(const char* target) const` | 页内二分定位第一个 `>= target` |
| `upper_bound(const char* target) const` | 页内二分定位第一个 `> target` |
| `leaf_lookup(const char* key, Rid** value)` | 叶节点按键取值 |
| `internal_lookup(const char* key)` | 内部节点定位孩子子树 |
| `insert_pairs(int pos, const char* key, const Rid* rid, int n)` | 页内键值对插入（带移位） |
| `insert(const char* key, const Rid& value)` | 页内有序插入单个键值对 |
| `erase_pair(int pos)` | 页内删除单个键值对 |
| `remove(const char* key, const Rid& rid)` | 按 `(key, rid)` 精确删除 |

### `BPlusTree`（12 个）

| 函数 | 归属实验要求 |
|------|--------------|
| `find_leaf_page(...)` | 查找目标键所在叶节点 |
| `get_value(...)` | 查找 key 对应的全部 `Rid` |
| `split(IndexNode& node)` | 节点分裂 |
| `insert_into_parent(...)` | 分裂后向上插入父节点（递归） |
| `insert_entry(...)` | 插入键值对入口 |
| `delete_entry(...)` | 删除 `(key, rid)` 入口 |
| `coalesce_or_redistribute(...)` | 合并/重分配决策 |
| `adjust_root(IndexNode& old_root_node)` | 根节点收缩/替换 |
| `redistribute(...)` | 与兄弟重分配一个键值对 |
| `coalesce(...)` | 与前驱合并 |
| `lower_bound(const char* key)` | 全树下界位置 |
| `upper_bound(const char* key)` | 全树上界位置 |

---

## 七、阅读与实现提示

1. **两条铁律**（来自 `b_plus_tree.h` 顶部注释）
   - `IndexNode node = fetch_node(p);` 后用 `node->...`；离开作用域自动 unpin，不要手动 unpin。
   - `BPlusTreeNode` 是页内视图，通过 `node->` 使用，不要自己 `new`。

2. **键比较统一走 `compare_index_key()`**：它支持单列与复合键，并按 `ColType` 解释字节。用 `memcmp` 比较定长整数键在字节序上是错的（负数会排到正数后面）。
   - 参考：`BPlusTree::update_ancestor_keys()`（框架实现）用的是 `memcmp`，仅在键为定长整数且等长时才等价；自己实现查找/插入时应改用 `compare_index_key()`。

3. **位置规范（`lower_bound` / `upper_bound`）**：返回值必须与 `IndexScan::next()` 产生的位置可直接比较，即落在非末叶末尾时要规整到下一叶第 0 槽，全部小于目标时返回 `leaf_end()`。

4. **重复键的三个易错点**
   - 同一 key 的记录可能因分裂分布在**多个相邻叶子**中：查找、删除、范围扫描都要考虑「第一条不一定在第一次找到的叶子里」。
   - 叶节点插入要把新键插在**已有相同 key 之后**，保持稳定顺序。
   - 内部节点的分隔键代表「左子树 ≤ key < 右子树」的边界，删除导致子树边界变化时要同步修正。

5. **删除路径的连锁反应**：删除 → `coalesce_or_redistribute` → 可能 `coalesce` / `redistribute` → 父节点键数减少 → 父节点可能也需要合并 → 递归向上 → 根节点特殊处理（`adjust_root`）。设计时把「父节点自身也变空/变小」考虑进去。

6. **pin 的生命周期**：`fetch_node` / `create_node` 返回的 `IndexNode` 持有 pin；`split` 返回的新节点也持有新页的 pin。父节点的 pin 需要在递归插入期间一直存活。
