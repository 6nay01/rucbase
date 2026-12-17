# Lab1 存储管理 实验报告

姓名：石岩
学号：2024201503
实验环境：Ubuntu 22.04 (WSL2)，GCC，CMake 3.22+

# 一、实验结果及分析

## 1. 总体验证结果

构建与测试环境：Ubuntu (WSL2)，Debug 预设（`-O0 -g`），页面大小 `PAGE_SIZE = 4096 B`，缓冲池默认 `BUFFER_POOL_SIZE = 65536` 帧（256 MB）。

运行以下命令进行测试：

```
cmake --preset debug && cmake --build --preset debug -j 4
ctest --preset lab1
```

| 编号 | 测试用例 | 结果 | 耗时 |
|------|----------|------|------|
| 1 | `DiskManagerTest.FileOperation` | PASS | 1 ms |
| 2 | `DiskManagerTest.PageOperation` | PASS | 10 ms |
| 3 | `LRUReplacerTest.SimpleTest` | PASS | 0 ms |
| 4 | `LRUReplacerTest.MixTest` | PASS | 10 ms |
| 5 | `LRUReplacerTest.ConcurrencyTest` | PASS | 82 ms |
| 6 | `BufferPoolManagerTest.SimpleTest` | PASS | 0 ms |
| 7 | `BufferPoolManagerTest.LargeScaleTest` | PASS | 147 ms |
| 8 | `BufferPoolManagerTest.MultipleFilesTest` | PASS | 1023 ms |
| 9 | `BufferPoolManagerTest.ConcurrencyTest` | PASS | 2757 ms |
| 10 | `RecordManagerTest.SimpleTest` | PASS | 598 ms |
| 11 | `RecordManagerTest.MultipleFilesTest` | PASS | 106 ms |
| 12 | `lab1_page_guard_test` / `lab1_rm_page_guard_test` / `lab1_record_layout_test` / `lab1_record_types_test` | PASS | < 1 ms |

由测试结果，lab1共 8 个测试目标、21 个 gtest 用例，均正确通过，0 失败。

---

## 2. 磁盘管理器 DiskManager

在该程序中，主要实现了两个内容，分别为磁盘页读写，以及文件管理。

### 实现原理

磁盘管理器是存储层次的最底层，它将文件句柄和页号翻译成文件内字节偏移，并封装了POSIX 中的读写文件函数。核心寻址关系为：$offset(page\_no) = page\_no * \text{PAGE\_SIZE}$ 。页号在文件内是连续编址的，因此 `lseek(fd, page_no * PAGE_SIZE, SEEK_SET)` 定位到需要读/写的页首，再用 `read()/write()` 完成一次页的磁盘读/写。

管理器同时维护`fd2path_` 与 `path2fd_` 两张互逆映射，并封装了POSIX文件生命周期管理的相关函数，实现了文件的创建、打开、关闭、删除。

### 实现细节

1. **页读写**（`write_page` / `read_page`）
   1. 首先通过`lseek`将文件指针修改到需要读写的页的页首，再通过调用`read()/write()` 将该页内容加载到内存相应位置/将内存对应位置内容写到该页。两者都支持 `num_bytes < PAGE_SIZE` 的子块读写。
   2. 对于报错，主要有以下两个方面
      1. `lseek` 定位失败抛 `UnixError()`（携带 errno）；
      2. `read()/write()` 返回字节数与 `num_bytes` 不等时抛 `InternalError`，
        避免"写了一半却被当成成功"造成数据静默丢失；

2. **文件生命周期**
   1. `create_file`：先 `is_file()` 判重，再用`open(path, O_CREAT|O_RDWR, 0644)` 创建文件，而后立即 `close`；
   2. `open_file`：确认存在后，用`open(path, O_RDWR)` 打开文件，成功后同时写入 `fd2path_`、`path2fd_`；
   3. `close_file`：确认存在后，用`close(fd)`关闭文件，成功后**双向**擦除映射，防止 fd 被操作系统复用后仍被误认为属于旧文件；
   4. `destroy_file`：确认存在且关闭后，用 `unlink `删除文件。
   5. 对于报错，主要有以下几个方面
     1. 创建时 `is_file()` 为真抛 `FileExistsError` ，其他情况 `is_file()` 为假抛 `FileNotFoundError`
     2. 打开/删除文件时，如果文件在打开状态（即哈希表 `path2fd_` 中仍有对应映射存在），则抛 `FileNotClosedError`
     3. 调用POSIX函数时出现异常，则抛 `UnixError()`


---

## 3. 缓冲替换策略 LRU_Replacer

### 实现原理

替换器维护"当前可被淘汰的帧集合"，采用 **双向链表 + 哈希索引** 的经典组合：

- `LRUlist_`（`std::list<frame_id_t>`）：链表头 = 最近一次被 unpin 的帧，链表尾 = 最久未被 unpin 的帧，即下一个 victim；
- `LRUhash_`（`std::unordered_map<frame_id_t, list<frame_id_t>::iterator>`）：帧号 → 链表节点迭代器，使 `pin` 能以 O(1) 定位并删除任意节点。

两个索引互为冗余：链表负责顺序，哈希负责定位，因此 `pin/unpin/victim` 均为 O(1)，不会退化成链表的 O(n) 查找。

`victim` 函数用于从链表尾部取出淘汰帧。`pin` 函数用于固定帧，将正在使用的帧从集合中删除。`unpin` 则将不再使用的帧添加到链表头部。

### 实现细节

| 接口 | 实现要点 |
|------|----------|
| `victim(frame_id_t*)` | 集合为空时写回 `INVALID_FRAME_ID` 并返回 `false`；否则取 `LRUlist_.back()`，`pop_back()` 后同步 `LRUhash_.erase()`，两张索引始终一致 |
| `pin(frame_id_t)` | 若帧在可淘汰集合中，则 `LRUlist_.erase(迭代器)` + `LRUhash_.erase()`；帧不存在时**不做任何操作** |
| `unpin(frame_id_t)` | 若帧不在集合中，`push_front` 并记录迭代器；帧存在时**不做任何操作** |

**并发控制**：三个接口统一使用 `std::scoped_lock lock{latch_}`（`std::mutex`），RAII 保证异常路径也解锁；`scoped_lock` 可一次性获取多个锁且不会死锁。

**与缓冲池的配合语义**：页被固定（`pin_count > 0`）时，帧必须从替换器集合中移除；只有当引用计数归零、缓冲池调用 `unpin` 时，帧才重新进入可淘汰集合。

---

## 4. 缓冲池管理器 Buffer_Pool_Manager

### 实现原理

缓冲池把"磁盘页"与"内存帧"解耦，用三张结构协同完成地址转换与生命周期管理：

```
page_table_ : PageId(fd, page_no) → frame_id   // 已缓存页的映射
free_list_  : frame_id 链表                     // 尚未承载任何磁盘页的空帧
replacer_   : 可淘汰帧集合（LRU）                 // 已缓存但当前无人使用的帧
pages_[]    : 帧数组，下标即 frame_id
```

每个帧在任意时刻恰处于三种状态之一，三者互斥且完备：

1. 在 `free_list_` 中 —— 空帧，直接取用；
2. 在 `replacer_` 中 —— 已缓存、`pin_count == 0`，可被淘汰；
3. `pin_count > 0` —— 正在被使用，任何路径都不得淘汰。

页的查找顺序为：`page_table_` 命中 → 利用找到的 frame_id 到pages_中找到页数据使用；未命中 → 从空帧/无人使用帧集合中取帧 → （脏页写回）→ 读盘写页 → 登记。

### 实现细节

1. **`find_victim_page`**
   - 优先取 `free_list_` 链表头的页；空链表时则调用 `replacer_->victim()`并返回淘汰的页。
2. **`update_page`**
   - 如果原页为脏页，则**必须按"旧身份"写回**——用 `page->get_page_id()` 的fd/page_no 写入磁盘对应位置。而后移除 `page_table_` 中的映射。
   - 重置页的数据及元数据：`reset_memory()` 清零整页、`pin_count_ = 0`、`is_dirty_ = false`，最后登记新 `PageId → frame_id` 映射。
3. **`fetch_page`**
  - 命中：找到对应页后，`pin_count_++`、`replacer_->pin(frame_id)`（从可淘汰集合摘除）、返回页指针；
  - 未命中：`find_victim_page` 取帧 → `update_page` → `read_page` 读入 →`pin_count_ = 1`、`replacer_->pin`；
  - 无可用帧（池满且全部被 pin）返回 `nullptr`（调用方负责判空）。
4. **`unpin_page`**
   - 页不在页表或引用数已经不大于0时直接返回 `false`（可检测重复 unpin）；
   - 其他情况将引用数减1，`pin_count_--`，**只有归零时**才调用 `replacer_->unpin(frame_id)`；
   - 脏标记**只累加不清除**：`is_dirty=true` 置位，但 `is_dirty=false` 不会把已修改页面的脏标记抹掉。
5. **`flush_page` / `flush_all_pages`**
   - `flush_page` 是"强制刷新"：找到目标页后，无论脏标记与引用计数，一律写盘并清脏标记；
   - `flush_all_pages(fd)` 只处理指定 fd 的页。通过遍历页表映射，找到所有属于对应fd的页，一律写盘并清脏标记。这里直接完成写盘逻辑而**不调用 `flush_page()`**，因为后者会再次加锁，而 `latch_` 是不可重入的 `std::mutex`，会自死锁。
6. **`new_page`（第 155–186 行）**
  - 首先，取帧 → 旧脏页写回 → 清除页表旧映射
  - 根据传入参数得到该页所属的文件描述符fd， 用`disk_manager_->allocate_page()` 分配新页号 ，然后清空页数据并更新元数据`reset_memory()`、`pin_count_ = 1` ，同时登记页表
  - 同时，**立即把空页内容写盘**，保证磁盘文件长度覆盖新分配的页号； 否则该页若始终未被置脏，之后被读取时因文件长度不足而 `read` 失败。
  - 最后更新传入参数pageid，并返回新页。
7. **`delete_page`（第 193–219 行）**
   - 页不存在则直接返回`true`；如果还有引用`pin_count != 0` 则不可以删除，直接返回 `false`
   - 否则写盘，从页表中删除映射，重置元数据和数据。
   - 利用**`replacer_->pin(frame_id)` 把帧从可淘汰集合摘除** （否则帧既在 free_list_ 又在替换器里，会被重复分配），再将帧归还 `free_list_`。
8. **并发控制**：全部公有接口用 `std::scoped_lock lock{latch_}` 保护页表、空闲链表、帧内容与磁盘读写；替换器另有独立锁，锁序固定为 BPM → LRU，替换器从不反向获取 BPM 锁，不存在环路等待。

### 与框架的接口衔接

- `PageGuard`（`src/storage/page_guard.cpp`）以 RAII 方式在析构时 `unpin_page`，保证异常路径也不会泄漏 pin 计数；`mark_dirty()` 把脏标记交给守卫，统一在 unpin 时上报。
- `discard_file_pages(fd)`：关闭文件前先 `flush_all_pages(fd)` 再逐页 `delete_page`，把该 fd 的页全部移出缓冲池。**这一步是必需的**——操作系统会复用已关闭的 fd，若旧文件的页仍以 `(fd, page_no)` 留在页表里，之后打开的新文件会读到过期页面。

## 5. 记录管理器 Record_Manager

### 实现原理

记录管理器把"字节序列"解释为"定长记录 + 位图"，并管理记录页的组织方式。

**文件布局**（第 0 页为文件头，第 1 页起为数据页）：

```
┌────────────┬────────────────────┬─────────────┬────────────────────────┐
│ Page 公共头 │ RmPageHdr          │ bitmap      │ 定长记录槽 slot[0..k-1]  │
│ LSN (4 B)  │ next_free_page_no  │ 1 bit / 槽  │ 每槽 record_size 字节    │
│            │ num_records (8 B)  │ bitmap_size │                        │
└────────────┴────────────────────┴─────────────┴────────────────────────┘
```

- **文件头 `RmFileHdr`**（写在第 0 页）：包含`record_size`、`num_pages`、
  `num_records_per_page`、`first_free_page_no`、`bitmap_size` 等元数据；
- **页头 `RmPageHdr`**：`next_free_page_no`（空闲页链表后继）、`num_records`（本页记录数）；
- **bitmap**：每一位表示一个槽位是否被占用；空槽用位图查找，删除只需清位、空间立即可复用；
- **空闲页链表**：由 `file_hdr_.first_free_page_no` 与各页 `page_hdr_.next_free_page_no`
  串成的单链表，**恰好包含所有未满的数据页**，插入时直接取链表头即可保证有空闲槽位。

### 实现细节

1. **`fetch_page_handle`**
   - 页号越界（`< RM_FIRST_RECORD_PAGE` 或 `≥ num_pages`）抛 `PageNotExistError`；
   - 利用 `fetch_page` 找到相应页面后，返回该页面的句柄。
2. **`create_new_page_handle`**
  - 利用 `new_page` 创建新的页面后，创建该页面的句柄，更新元数据（页头清零、bitmap 清零），更新文件句柄的元数据 `file_hdr_`
  - 把新页挂到空闲页链表头，标记为脏页（页头与 bitmap 被改写，不标脏则淘汰时不会写回），最后返回该页面句柄。
3. **`create_page_handle`** ：如果还有空闲页则调用 `fetch_page_handle`，否则调用 `create_new_page_handle`
4. **`release_page_handle`** ：当page从已满变成未满后，将它插在空闲页链表头部
5. **`insert_record`**
   - 用 `create_page_handle` 获取空闲页句柄后，用`Bitmap::first_bit(false, ...)` 找第一个空槽 → `memcpy` 写入 → 置位 bitmap、`num_records++` → 标记脏；
   - **页面被填满时必须摘链**：`file_hdr_.first_free_page_no = page_hdr->next_free_page_no`，并置 `next_free_page_no = RM_NO_PAGE`。此处因为插入总是取链表头，所以摘的正是链表头，无需遍历。
6. **`delete_record`**
   - 根据传入参数找到对应页的句柄之后，校验 slot 范围与 bitmap（槽位必须已占用，否则 `RecordNotFoundError`）；
   - 清 bitmap 位、`num_records--`，标记脏；
   - 对于删除导致"由满变未满"的页，重新挂回空闲页链表（用删除前的 `was_full` 判断）。
7. **`update_record`**：根据传入参数找到对应页的句柄，校验 slot 范围与 bitmap定长记录之后，用 `get_slot` 找到槽位并直接用 `memcpy` 覆盖对应位置，标记脏。
8. **`get_record`**：根据传入参数找到对应页的句柄，校验 slot 范围与 bitmap，之后利用 `make_unique` 从槽位复制出一份独立记录返回（页面随后被 unpin，调用方不持有页引用，语义安全）。
9. **`RmScan`**
   - 初始 `rid = {RM_FIRST_RECORD_PAGE, -1} `
   - `next()` 用`Bitmap::next_bit(true, bitmap, num_records_per_page, rid_.slot_no)` 找同页下一个被占用的槽，本页扫完则 `page_no++`、`slot_no = -1` 翻页；
   - `is_end()` 以 `rid_.page_no >= num_pages` 判断。
10.  在所有与记录相关的函数中，都会在初始位置创建PinReleaser对象，以确保异常路径下也能正确 unpin（否则缓冲池的 pin 会泄漏），同时能够正确的标记脏页。

---

## 6. 性能瓶颈分析

### 系统调用实测画像

为定位瓶颈来源，用 `strace -c` 对缓冲池各用例单独计数（`read` / `write` / `lseek`）：

| 用例 | 工作集 / 池大小 | read | write | lseek | 合计 |
|------|----------------|------|-------|-------|------|
| `SimpleTest` | 10 帧池 | 5 | 39 | 32 | 76 |
| `LargeScaleTest` | 10000 页 / **10 帧池** | 10004 | **30008** | 40000 | 80012 |
| `MultipleFilesTest` | 32 文件 × 128 页 | 8197 | 8200 | 16385 | 32782 |
| `ConcurrencyTest` | 5 线程 × 50 轮 / 50 帧池 | 6844 | **189650** | 196482 | 392976 |

`BufferPoolManagerTest` 四个用例合计：`read 24899`、`write 227868`、`lseek 252749`，共 **505516** 次系统调用（无 strace 时四用例总耗时 4.72 s，加 strace 后为 70.9 s，即系统调用本身就是主要开销来源）。

由此得到两个直接结论：

1. **`lseek` 次数 ≈ `read + write` 次数**（除 `SimpleTest` 外均成立：252749 ≈ 252767、40000 ≈ 40012、196482 ≈ 196494），即每传输一页数据要两次系统调用，定位开销占 50%；
2. **写远多于读**（227868 : 24899 ≈ 9:1），且 `LargeScaleTest` 中写:读 = 3:1。该用例的写次数可以精确拆解为：
   
   ```
   30000 次写 = 10000 次 new_page 的“新页立即写盘”
              + 10000 次“脏页被淘汰时写回”
              + 10000 次 delete_page 的“删除前写回”
   ```
   
   也就是说，**每创建一个并最终删除一个页，磁盘上要落 3 次 4 KB 数据，而真正承载业务有效内容的只有 1 次**——这就是写放大的量化来源。
   
3. **并发用例是 I/O 的绝对大头**：`ConcurrencyTest` 一个用例就贡献了392976 / 505516 ≈ **78%** 的系统调用，其中写:读 ≈ 28:1。该用例反复 `new_page` + `unpin(dirty=true)`，在 50 帧的小池中制造持续的淘汰与写回，且所有线程在同一把 `latch_` 上排队——**这正是并发瓶颈的直接量化证据**。

### 当前存在的性能瓶颈

#### 1. 全局互斥量把磁盘 I/O 包进了临界区 —— 并发度的主要瓶颈

`fetch_page`、`new_page`、`flush_all_pages` 都在持有 `latch_` 的状态下执行`lseek + read/write`。磁盘 I/O 的耗时（微秒~毫秒级）远大于内存操作，导致**所有线程在 I/O 期间串行等待**。

改进方向：分片锁（按 `page_no` 分桶）或页级锁；"锁内摘帧 + 锁外读盘 + 锁内登记"的两阶段 fetch；或引入后台写回线程把脏页落盘移出临界区。

#### 2. 每页 I/O 两次系统调用

`lseek` 次数（427）≈ `read + write` 次数（441），每次页传输都要两次系统调用。改用 `pread(fd, buf, n, offset)` / `pwrite` 可减半系统调用，且天然规避共享文件偏移的竞争。

#### 3. 写放大：整页回写 + 关闭路径上的重复写

- 淘汰、`delete_page`、`flush_page` 都是**无条件写满 4 KB**，即使该页只被改动了一条记录（89 B）也按 4 KB 落盘；
- `flush_page` 语义是"强制刷新"（讲义要求），但 `flush_all_pages(fd)`同样把**干净页**也写了一遍；
- `discard_file_pages(fd)` = `flush_all_pages(fd)` + 逐页 `delete_page(fd)`，而 `delete_page` 内部又写一次盘 → **每个常驻页在每次关闭文件时被写两遍**
- 磁盘 I/O 与脏标记不同步：`update_record` 只置脏位，不立即落盘，真正的写发生在淘汰或显式 flush，时机不可控。

改进方向：脏页写回只写"脏区间"或采用页级增量日志；关闭路径去掉重复写；引入后台延迟写回/组提交（group commit）合并多次写。

#### 4. 文件头页绕过缓冲池

`RmFileHandle` 构造函数直接 `disk_manager_->read_page(fd, RM_FILE_HDR_PAGE, ...)`读盘，`RmManager::close_file` 直接 `write_page` 写头。后果是：第 0 页**永不驻留缓冲池**，每次 open/close 至少多一次 `lseek+read`/`lseek+write`；`strace` 中 160 次 `read` 与 160 次 `openat/close` 印证了这条路径的调用密度。同时文件头不受脏标记与崩溃恢复机制保护。

改进方向：把文件头页也纳入缓冲池统一管理，用 PageGuard 承载。

#### 5. 缓冲池一次性预分配 256 MB

`pages_` 是 `std::unique_ptr<Page[]>`，每个 `Page` 内联 4 KB 数据区，65536 帧在构造时一次性分配 256 MB 物理内存并被清零。
这使得：启动即付出 256 MB 的分配与缺页触碰成本；内存不能按需增长；且 `Page` 的数据区是内联数组，帧数组的内存局部性不如独立的页池。

改进方向：分块（chunk）分配或按需 `mmap`；把数据区从 `Page` 对象中剥离为独立的页池。

#### 6. LRU 结构的分配开销

每次 `unpin` 都要 `push_front` 分配一个 list 节点 + 插入一个 hash 条目；每次 `pin` 都要 `erase` 节点并释放。在"每取一页就 unpin 一次"的扫描场景下，分配器压力显著（`MixTest` 中 10000 帧反复 pin/unpin 是典型模式）。

改进方向：用帧内嵌的 `prev/next` 指针实现 intrusive 链表，消除节点分配；哈希表改用开放寻址或固定容量表。

#### 7. LRU 语义为近似

命中不会刷新帧的最近使用位置（框架 `Replacer` 无 `RecordAccess` 接口），热点页若长期被 pin，其在链表中的位置会持续"变旧"，可能在仍被高频访问时被淘汰，造成命中率下降与额外 I/O。

改进方向：为 `Replacer` 增加访问记录接口（时间戳或 second-chance/时钟位），把淘汰依据从"最近 unpin"升级为"最近访问"。

#### 8. 记录层的 O(n) 扫描与逐记录取页

- `Bitmap::first_bit/next_bit` 是**逐位扫描**（无位运算加速）：填充一页的累计开销约 O(k²/64)（k = 每页槽位数，实测 45 → 每页约 16K 次位判断）；
- `RmScan::next()` **每推进一条记录都重新 `fetch_page_guard`**，同一页内的 45 条记录要做 45 次页表哈希查找 + pin/unpin；实测 `check_equal` 的全量扫描在 1000 轮中反复执行，是记录测试耗时的主要来源之一。

改进方向：用 `__builtin_ctzll` 等按字扫描 bitmap；扫描器内部缓存当前页的 PageGuard，仅在跨页时重新获取。

#### 9. 缓冲池容量与工作集不匹配

单测中缓冲池仅 10 / 50 帧，而工作集达 128 页以上，命中率低、磁盘 I/O 主导；生产配置为 65536 帧（256 MB）。**在页缺失集中时会出现长时间阻塞**：所有线程阻塞在同一把锁上串行地做磁盘读。

改进方向：顺序扫描时预取后续页（readahead）、批量读入；对热点页提高 pin 优先级。

---

## 二、实验总结

本次实验实现磁盘管理、LRU 替换、缓冲池与记录管理四个模块：磁盘层按 fd 加页号寻址页面；替换器用链表加哈希表完成常数时间淘汰；缓冲池用页表与空闲链表换入换出帧保证并发安全；记录层用位图与定长槽实现增删改查与扫描。测试全部通过，但磁盘I/O、LRU淘汰机制和记录扫描等位置仍存在一定的优化空间，可以在未来进一步进行优化。

