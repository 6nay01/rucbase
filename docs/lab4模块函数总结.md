# `src/transaction` 模块函数总结（Lab 4）

> 覆盖 `src/transaction` 下全部 6 个文件（含 `concurrency/` 子目录），约 **452 行**、**15 个枚举/类型**、**约 60 个函数与成员函数**。
> 标注 **[Todo]** 的条目表示当前仍是实验骨架、等待学生实现；标注 **[框架]** 的条目表示框架已经实现，可直接调用。
> 评分口径对应 [Lab 4：并发控制](RUCBase-Lab4[并发控制].md)：实验一（事务管理器，40 分）与实验二（并发控制，60 分）落在本文范围内。

## 一、模块总览

### 1.1 文件清单

| 文件 | 行数 | 主要职责 | 核心类型 | 函数数 |
|------|------|----------|----------|--------|
| `transaction/txn_defs.h` | 159 | 事务状态、写记录、锁对象标识、事务中止异常 | `WriteRecord`、`LockDataId`、`TransactionAbortException` | 16 |
| `transaction/transaction.h` | 63 | 一条事务的状态与持有资源 | `Transaction` | 16 |
| `transaction/transaction_manager.h` | 69 | 事务表与事务生命周期 | `TransactionManager` | 8 |
| `transaction/transaction_manager.cpp` | 33 | `begin` / `commit` / `abort` 的骨架 | — | 3 |
| `transaction/concurrency/lock_manager.h` | 67 | 锁表、锁请求队列与加锁接口 | `LockManager` | 10 |
| `transaction/concurrency/lock_manager.cpp` | 61 | 7 个加解锁接口的骨架 | — | 7 |

### 1.2 模块结构

```
                    ┌──────────────────────────┐
                    │      TransactionManager    │  事务表 txn_map_
                    │  begin / commit / abort    │  next_txn_id_ / next_timestamp_
                    └───────┬───────────┬────────┘
                            │           │  借用指针
                            ▼           ▼
                    ┌───────────┐   ┌──────────────┐
                    │ Transaction│   │  LockManager │  锁表 lock_table_
                    │ write_set_│   │  多粒度锁      │  LockDataId → LockRequestQueue
                    │ lock_set_ │   └──────────────┘
                    └─────┬─────┘
                          │ 写操作 / 锁申请
                          ▼
              RmFileHandle::insert_record / update_record / delete_record
              （记录层接口已带 Context*，是加锁与写集的挂载点）
```

### 1.3 关键类型速查

| 类型 | 定义位置 | 作用 |
|------|----------|------|
| `TransactionState` | `txn_defs.h:19` | `DEFAULT` → `GROWING` → `SHRINKING` → `COMMITTED` / `ABORTED` |
| `IsolationLevel` | `txn_defs.h:22` | `READ_UNCOMMITTED` / `REPEATABLE_READ` / `READ_COMMITTED` / `SERIALIZABLE`（本赛题用可串行化） |
| `WType` | `txn_defs.h:25` | `INSERT_TUPLE` / `DELETE_TUPLE` / `UPDATE_TUPLE` |
| `WriteRecord` | `txn_defs.h:38` | 一条写操作的逆操作日志，回滚时按它撤销 |
| `LockDataType` | `txn_defs.h:71` | `TABLE`（表级）/ `RECORD`（行级） |
| `LockDataId` | `txn_defs.h:76` | 锁对象唯一标识：`fd` + `Rid` + 类型 |
| `AbortReason` | `txn_defs.h:124` | `LOCK_ON_SHIRINKING` / `UPGRADE_CONFLICT` / `DEADLOCK_PREVENTION` |
| `TransactionAbortException` | `txn_defs.h:127` | 事务被中止时抛出，由 `server.cpp:310` 捕获并回滚 |
| `ConcurrencyMode` | `transaction_manager.h:18` | `TWO_PHASE_LOCKING` / `BASIC_TO` |

> 类型别名（`src/common/config.h`）：`txn_id_t = int32_t`、`lsn_t = int32_t`、`timestamp_t = int32_t`，`INVALID_TXN_ID = -1`、`INVALID_LSN = -1`。

### 1.4 事务与框架的接线点（已由框架提供）

| 位置 | 说明 |
|------|------|
| `server.cpp:328` `Server::prepare_transaction()` | 每条语句执行前把会话事务挂到 `Context`；会话无事务或事务已结束时调 `transaction_manager_.begin()` 新开一个，并置 `txn_mode = false`（自动提交模式） |
| `server.cpp:338` `Server::finish_session_transaction()` | 清除 `Context` 里的事务并把会话的 `transaction_id` 置为 `INVALID_TXN_ID` |
| `server.cpp:343` `Server::cleanup_failed_request()` | 请求出错时，对非显式事务（`txn_mode == false`）调用 `abort()` 回滚 |
| `server.cpp:310` | 捕获 `TransactionAbortException` → 调 `abort()` → 回 `kTagTransactionAbort` 帧 |
| `server.cpp:301-307` | 注释掉的 `RUCBASE_LAB4_AUTO_COMMIT` 段：Lab 4 需按实验文档启用“非显式事务语句结束即提交” |
| `execution/execution_manager.cpp:109-136` | `begin` / `commit` / `abort` / `rollback` 语句目前抛 `NotImplementedError("Lab 4 transaction control")`，需要按 Lab 4 实验文档接上 `TransactionManager` |
| `record/rm_file_handle.h:117-126` | `get_record` / `insert_record` / `delete_record` / `update_record` 均已带 `Context*` 参数，是申请行级锁与登记写集的挂载点 |

---

## 二、`src/transaction/txn_defs.h`

### 2.1 `enum class TransactionState` [框架]

`DEFAULT`（初始）、`GROWING`（只能加新锁，不能释放）、`SHRINKING`（只能释放锁，不能加新锁）、`COMMITTED`、`ABORTED`。

> 两阶段封锁的状态机就靠这三个状态约束：`GROWING` 期间申请 `SHRINKING` 锁要抛 `TransactionAbortException(LOCK_ON_SHIRINKING)`。

### 2.2 `enum class IsolationLevel` [框架]

四个取值，当前赛题统一使用 `SERIALIZABLE`。

### 2.3 `enum class WType` [框架]

`INSERT_TUPLE = 0`、`DELETE_TUPLE`、`UPDATE_TUPLE`。**注意 `INSERT_TUPLE` 的值是 0**，所以 `WriteRecord::wtype_` 的默认值就是插入。

### 2.4 `class WriteRecord` [框架]

事务的写操作记录，回滚时按它逆操作。

**成员**：`wtype_`、`tab_name_`、`rid_`、`record_`（被删除/更新前的旧记录内容）。

| 函数 | 说明 |
|------|------|
| `WriteRecord() = default` | 默认构造 |
| `WriteRecord(WType wtype, std::string tab_name, const Rid& rid)` | 插入操作（无旧值） |
| `WriteRecord(WType wtype, std::string tab_name, const Rid& rid, RmRecord record)` | 删除 / 更新操作（携带旧值，用于回滚） |
| `~WriteRecord() = default` | 默认析构 |
| `[[nodiscard]] WType write_type() const noexcept` | 写操作类型 |
| `[[nodiscard]] const std::string& table_name() const noexcept` | 目标表名 |
| `[[nodiscard]] const Rid& rid() const noexcept` | 记录位置 |
| `[[nodiscard]] const RmRecord& record() const noexcept` | 旧记录内容 |

### 2.5 `enum class LockDataType` [框架]

`TABLE = 0`（表级锁）、`RECORD = 1`（行级锁）。

### 2.6 `class LockDataId` [框架]

加锁对象的唯一标识：`(fd, rid, type)`。

| 函数 | 说明 |
|------|------|
| `LockDataId(int fd, LockDataType type)` | 表级锁。`assert(type == TABLE)`，`rid` 置为 `(-1, -1)` |
| `LockDataId(int fd, const Rid& rid, LockDataType type)` | 行级锁。`assert(type == RECORD)` |
| `uint64_t hash_key() const noexcept` | 编码为无符号哈希输入：表级取 `fd_`；行级为 `type << 63 \| fd << 31 \| page_no << 16 \| slot_no`（全部转成无符号，避免有符号移位） |
| `bool operator==(const LockDataId&) const noexcept` | 类型、`fd_`、`rid_` 三者都相同才相等 |

| 成员 | 说明 |
|------|------|
| `fd_` | 表的文件描述符 |
| `rid_` | 行级锁的记录位置；表级锁为 `(-1,-1)` |
| `type_` | 锁粒度 |

**配套**：`template <> struct std::hash<LockDataId>`（`txn_defs.h:118`）把 `hash_key()` 接进标准哈希，供 `std::unordered_map<LockDataId, LockRequestQueue>` 使用。

### 2.7 `enum class AbortReason` [框架]

`LOCK_ON_SHIRINKING = 0`（在收缩阶段申请新锁）、`UPGRADE_CONFLICT`（锁升级与等待升级的事务冲突）、`DEADLOCK_PREVENTION`（no-wait 死锁预防触发）。

### 2.8 `class TransactionAbortException` [框架]

事务中止异常，继承 `std::exception`。

| 函数 | 说明 |
|------|------|
| `explicit TransactionAbortException(txn_id_t txn_id, AbortReason abort_reason)` | 构造函数 |
| `txn_id_t get_transaction_id() const noexcept` | 被中止的事务 ID |
| `[[nodiscard]] AbortReason abort_reason() const noexcept` | 中止原因 |
| `[[nodiscard]] std::string info() const` | 生成人类可读的中止说明（按原因分三种文案） |

> `server.cpp:310` 会捕获这个异常并调用 `transaction_manager_.abort()` 回滚，然后给客户端回一个 `kTagTransactionAbort` 帧。

---

## 三、`src/transaction/transaction.h`

### 3.1 `class Transaction` [框架]

一条事务的状态与它持有的资源。

**成员**

| 字段 | 说明 |
|------|------|
| `txn_mode_` | 是否处于显式事务模式（`BEGIN` 之后为 true）。false 表示自动提交：语句结束即提交 |
| `state_` | 事务状态机（见 2.1） |
| `isolation_level_` | 隔离级别 |
| `thread_id_` | 创建事务的线程 ID |
| `prev_lsn_` | 上一条日志的 LSN，供恢复/回滚沿日志链回溯 |
| `txn_id_` | 事务 ID |
| `start_ts_` | 开始时间戳 |
| `write_set_` | 写集（`std::deque<WriteRecord>`），回滚时逆序撤销 |
| `lock_set_` | 该事务持有的锁（`std::unordered_set<LockDataId>`），提交/回滚时统一释放 |

**函数清单**

| 函数 | 说明 |
|------|------|
| `explicit Transaction(txn_id_t txn_id, IsolationLevel isolation_level = IsolationLevel::SERIALIZABLE)` | 构造函数；记录线程 ID，`prev_lsn_` 初值 `INVALID_LSN` |
| `[[nodiscard]] txn_id_t get_transaction_id() const noexcept` | 事务 ID |
| `[[nodiscard]] std::thread::id get_thread_id() const noexcept` | 创建线程 ID |
| `void set_txn_mode(bool txn_mode)` | 设置显式/自动提交模式 |
| `[[nodiscard]] bool get_txn_mode() const noexcept` | 是否显式事务模式 |
| `void set_start_ts(timestamp_t start_ts)` | 设置开始时间戳 |
| `[[nodiscard]] timestamp_t get_start_ts() const noexcept` | 开始时间戳 |
| `[[nodiscard]] IsolationLevel get_isolation_level() const noexcept` | 隔离级别 |
| `[[nodiscard]] TransactionState get_state() const noexcept` | 当前状态 |
| `void set_state(TransactionState state)` | 设置状态 |
| `[[nodiscard]] lsn_t get_prev_lsn() const noexcept` | 上一条日志 LSN |
| `void set_prev_lsn(lsn_t prev_lsn)` | 设置上一条日志 LSN |
| `void append_write_record(WriteRecord record)` | 追加一条写记录到写集 |
| `[[nodiscard]] std::deque<WriteRecord>& write_set() noexcept` | 可写写集引用 |
| `[[nodiscard]] const std::deque<WriteRecord>& write_set() const noexcept` | 只读写集引用 |
| `[[nodiscard]] std::unordered_set<LockDataId>& lock_set() noexcept` | 可写锁集引用 |
| `[[nodiscard]] const std::unordered_set<LockDataId>& lock_set() const noexcept` | 只读锁集引用 |

> 写集用 `std::deque` 而非 `vector`：回滚要**从后往前**撤销，`deque` 的 `push_back`/`back()`/`pop_back()` 语义最直接。

---

## 四、`src/transaction/transaction_manager.h` / `.cpp`

### 4.1 `enum class ConcurrencyMode` [框架]

`TWO_PHASE_LOCKING = 0`（本赛题默认）、`BASIC_TO`（基础时间戳排序）。

### 4.2 `class TransactionManager` [部分框架 / 部分 Todo]

**成员**

| 字段 | 说明 |
|------|------|
| `concurrency_mode_` | 并发控制算法 |
| `next_txn_id_` | 原子自增的事务 ID 分配器 |
| `next_timestamp_` | 原子自增的时间戳分配器 |
| `latch_` | 保护事务表的互斥量 |
| `txn_map_` | 事务表：`txn_id → unique_ptr<Transaction>`，**由本类独占** |
| `sm_manager_` | 用于回滚时访问表与索引的元数据管理器 |
| `lock_manager_` | 锁管理器 |

**函数清单**

| 函数 | 状态 | 说明 |
|------|------|------|
| `explicit TransactionManager(LockManager*, SmManager*, ConcurrencyMode = TWO_PHASE_LOCKING)` | 框架 | 构造函数 |
| `Transaction* begin(LogManager* log_manager)` | **[Todo]** | 开始新事务：分配新的 `txn_id`，`make_unique<Transaction>`，移入 `txn_map_`，返回表中的借用指针。源码注释明确要求**不要从外部传入 `Transaction*`**，所有事务都必须由本函数创建并登记 |
| `void commit(Transaction* txn, LogManager* log_manager)` | **[Todo]** | 提交：释放该事务持有的全部锁、清理写集、从事务表中移除（`unique_ptr` 析构即释放对象），并把状态置为 `COMMITTED` |
| `void abort(Transaction* txn, LogManager* log_manager)` | **[Todo]** | 回滚：**从后往前**撤销 `write_set()` 中的写操作（先删索引项、再删/恢复记录），释放锁，再从事务表中移除事务，状态置为 `ABORTED` |
| `[[nodiscard]] ConcurrencyMode get_concurrency_mode() const noexcept` | 框架 | 读取并发控制算法 |
| `void set_concurrency_mode(ConcurrencyMode)` | 框架 | 设置并发控制算法 |
| `[[nodiscard]] LockManager* get_lock_manager() const noexcept` | 框架 | 取得锁管理器指针 |
| `[[nodiscard]] Transaction* get_transaction(txn_id_t txn_id)` | 框架 | 按 ID 查找事务；`INVALID_TXN_ID` 或查不到返回 `nullptr`；返回的是表中借用指针，有效期直到该事务被移除 |

**框架注释给出的实现要点**（`transaction_manager.cpp` 内的 Todo 说明）

- `begin`：①分配新 `txn_id` → ②`make_unique<Transaction>` → ③移入 `txn_map_` → ④返回借用指针。
- `commit`：释放锁 → 清理写集 → 从 `txn_map_` 移除。
- `abort`：按 `write_set()` 逆序撤销写操作 → 释放锁 → 从 `txn_map_` 移除。
  - 实验文档补充：**同一条记录上连续更新多次，只有按相反顺序撤销才能恢复到事务开始前的值**。

> ⚠️ `commit`/`abort` 里对 `txn_map_` 的删除要持 `latch_`；`get_transaction()` 返回的是借用指针，取用后不要再假设它长期有效。

---

## 五、`src/transaction/concurrency/lock_manager.h` / `.cpp`

### 5.1 锁模式与队列模式 [框架]

| 枚举 | 取值 | 含义 |
|------|------|------|
| `LockManager::LockMode` | `SHARED`、`EXCLUSIVE`、`INTENTION_SHARED`、`INTENTION_EXCLUSIVE`、`S_IX` | 单个加锁申请的模式。`S_IX` = 意向排他 + 共享 |
| `LockManager::GroupLockMode` | `NON_LOCK`、`IS`、`IX`、`S`、`X`、`SIX` | 一个数据项上**所有已授予锁的汇总模式**（排队中最强的那个） |

`inline constexpr const char* GroupLockModeStr[] = {"NON_LOCK", "IS", "IX", "S", "X", "SIX"};`（`lock_manager.h:17`）与枚举顺序一一对应，可直接用它把 `GroupLockMode` 转成可读字符串。

### 5.2 `class LockManager::LockRequest` [框架]

| 成员 | 说明 |
|------|------|
| `txn_id_` | 申请加锁的事务 ID |
| `lock_mode_` | 申请的模式 |
| `granted_` | 该申请是否已被授予 |

构造函数：`LockRequest(txn_id_t txn_id, LockMode lock_mode)`，初始 `granted_ = false`。

### 5.3 `class LockManager::LockRequestQueue` [框架]

某个数据项上的加锁队列。

| 成员 | 说明 |
|------|------|
| `request_queue_` | `std::list<LockRequest>`，按到达顺序排队的申请 |
| `cv_` | 条件变量，用于唤醒等待中的申请（no-wait 策略下通常用不到） |
| `group_lock_mode_` | 队列当前的汇总锁模式，初值 `NON_LOCK` |

### 5.4 `class LockManager` [部分框架 / 部分 Todo]

**成员**

| 字段 | 说明 |
|------|------|
| `latch_` | 保护锁表的互斥量 |
| `lock_table_` | 全局锁表：`LockDataId → LockRequestQueue` |

**函数清单**

| 函数 | 状态 | 说明 |
|------|------|------|
| `LockManager() = default` | 框架 | 默认构造 |
| `~LockManager() = default` | 框架 | 默认析构 |
| `bool lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd)` | **[Todo]** | 申请行级共享锁（S）。需要阻塞直到成功或失败；成功返回 true，否则 false |
| `bool lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd)` | **[Todo]** | 申请行级排他锁（X）。需要阻塞直到成功或失败；成功返回 true，否则 false |
| `bool lock_shared_on_table(Transaction* txn, int tab_fd)` | **[Todo]** | 申请表级共享锁（S） |
| `bool lock_exclusive_on_table(Transaction* txn, int tab_fd)` | **[Todo]** | 申请表级排他锁（X） |
| `bool lock_IS_on_table(Transaction* txn, int tab_fd)` | **[Todo]** | 申请表级意向共享锁（IS） |
| `bool lock_IX_on_table(Transaction* txn, int tab_fd)` | **[Todo]** | 申请表级意向排他锁（IX） |
| `bool unlock(Transaction* txn, LockDataId lock_data_id)` | **[Todo]** | 释放指定锁；更新锁表，成功返回 true |

> `lock_manager.cpp` 中这 7 个函数目前都是 `{ return true; }` 的空壳（注释保留了参数说明），需要整体实现。
> 行级锁的 `LockDataId` 用 `LockDataId(tab_fd, rid, LockDataType::RECORD)`；表级与意向锁用 `LockDataId(tab_fd, LockDataType::TABLE)`。

---

## 六、待实现清单（`[Todo]` 汇总）

### 6.1 事务管理器（实验一，40 分）

| 文件 | 函数 | 分值归属 |
|------|------|----------|
| `transaction/transaction_manager.cpp` | `TransactionManager::begin(LogManager*)` | `commit_test` / `abort_test` 各 20 分 |
| `transaction/transaction_manager.cpp` | `TransactionManager::commit(Transaction*, LogManager*)` | 同上 |
| `transaction/transaction_manager.cpp` | `TransactionManager::abort(Transaction*, LogManager*)` | 同上 |

### 6.2 锁管理器（实验二任务 1，60 分中的基础部分）

| 文件 | 函数 | 说明 |
|------|------|------|
| `concurrency/lock_manager.cpp` | `lock_shared_on_record` | 行级读锁 |
| `concurrency/lock_manager.cpp` | `lock_exclusive_on_record` | 行级写锁 |
| `concurrency/lock_manager.cpp` | `lock_shared_on_table` | 表级读锁 |
| `concurrency/lock_manager.cpp` | `lock_exclusive_on_table` | 表级写锁 |
| `concurrency/lock_manager.cpp` | `lock_IS_on_table` | 表级意向读锁 |
| `concurrency/lock_manager.cpp` | `lock_IX_on_table` | 表级意向写锁 |
| `concurrency/lock_manager.cpp` | `unlock` | 解锁 |

### 6.3 两阶段封锁的接线点（实验二任务 2，框架之外）

框架已把接口留好，**这些文件也要改**：

| 文件 | 接口 | 要做的事 |
|------|------|----------|
| `src/record/rm_file_handle.cpp` | `get_record(const Rid&, Context*)` | 读记录前申请该元组上的行级共享锁 |
| `src/record/rm_file_handle.cpp` | `delete_record(const Rid&, Context*)` | 删除前申请行级排他锁，并登记 `WriteRecord`（带旧值） |
| `src/record/rm_file_handle.cpp` | `update_record(const Rid&, const char*, Context*)` | 更新前申请行级排他锁，并登记 `WriteRecord`（带旧值） |
| `src/system/sm_manager.cpp` | `create_table` / `drop_table` / `create_index` / `drop_index` | 申请表级意向锁（IX / IS），保护元数据结构 |
| `src/execution/execution_manager.cpp` | `run_cmd_utility()` | 接上 `begin` / `commit` / `abort` / `rollback` 语句（当前抛 `NotImplementedError`） |
| `src/server/server.cpp` | `RUCBASE_LAB4_AUTO_COMMIT` 段 | 按实验文档启用“非显式事务语句结束即提交” |
| `src/execution/executor_insert.h` | `InsertExecutor::next()` | 插入成功后把 `(表名, rid)` 登记进事务写集 |

---

## 七、阅读与实现提示

1. **先画锁相容矩阵，再写代码**。实验文档要求“先画出锁相容矩阵，再进行加锁解锁流程的梳理”。矩阵的两个维度是：申请模式（`S/X/IS/IX/S_IX`）× 已授予的汇总模式（`NON_LOCK/IS/IX/S/X/SIX`）。

2. **意向锁的语义**：`IS`/`IX` 是给表加的“提示锁”，声明“我迟早要锁这张表里的某些行”。因此它自身与行级锁相容，但会与表级 `X` 冲突；判断冲突时要**沿层次自上而下**检查（表级队列 → 行级队列）。

3. **多粒度加锁的顺序不能反**：先表级意向锁、后行级记录锁；释放时顺序相反。顺序反了会与自己持有的意向锁冲突（自己与自己不冲突是必要条件）。

4. **no-wait 死锁预防**：申请锁时如果发现与**其他事务**已授予的锁冲突，不等待，直接中止当前事务并抛 `TransactionAbortException(txn_id, AbortReason::DEADLOCK_PREVENTION)`。与**自己**已持有的锁不冲突（支持同一事务重复加锁与锁升级）。

5. **锁升级冲突**：事务想把已持有的 `S` 升级成 `X` 时，如果队列中已有其他事务在等待升级，按实验要求抛 `TransactionAbortException(..., AbortReason::UPGRADE_CONFLICT)`，避免升级等待引发的死锁。

6. **两阶段封锁的状态约束**：
   - `GROWING` 阶段只能申请新锁、不能释放；
   - `SHRINKING` 阶段只能释放、不能再申请新锁，否则抛 `TransactionAbortException(..., AbortReason::LOCK_ON_SHIRINKING)`；
   - `set_state(SHRINKING)` 是提交/回滚的第一步。

7. **回滚必须逆序**：`write_set()` 是 `std::deque`，用 `rbegin()/rend()` 逆序撤销。同一行被更新多次时，只有逆序撤销才能回到事务开始前的值。

8. **回滚要同时撤销索引项**：`InsertExecutor` 插入时会写索引；回滚插入时，除了删记录，还要按 `(key, rid)` 删掉索引里对应的那一项（普通索引同 key 可能多条，不能删错）。`UpdateExecutor` 同理。

9. **删记录的位置问题**：实验文档专门提问“回滚删除操作时，是否必须插入到 record 的原位置”。`RmFileHandle` 提供了 `insert_record(const Rid&, const char*)` 这个带 RID 的重载，就是为回滚准备的——用它把记录放回原 `Rid`，才能保证其它事务看到的记录位置稳定。

10. **锁的持有与释放要对称**：`Transaction::lock_set()` 记录事务持有的所有 `LockDataId`；提交/回滚时遍历它逐个 `unlock()`。加锁成功时必须把 `LockDataId` 记进 `lock_set()`，否则锁永远不会被释放。

11. **`Context` 是加锁的入口**：算子和记录层通过 `context->transaction()` 拿事务、`context->lock_manager()` 拿锁管理器。不要在算子里直接持有 `TransactionManager`。

12. **测试建议**：
    - 事务管理器：`cd src/test/transaction && python3 transaction_test.py`（或 `ctest --preset lab4-transaction`）；
    - 并发控制：`cd src/test/concurrency && python3 concurrency_test.py`，覆盖 `dirty_read` / `dirty_write` / `lost_update` / `unrepeatable_read` / `phantom_read` 等异常；
    - 失败日志在 `build/debug/test-logs`，服务端与客户端日志分开。
