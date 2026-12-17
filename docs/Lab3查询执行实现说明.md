# Lab3 查询执行实现说明

本文记录本仓库 Lab3 查询执行模块的实现范围、数据流、关键逻辑和建议覆盖的边界情况。

## 完成内容

### 元数据管理与 DDL

- `SmManager::open_db`：校验数据库目录，切换到数据库工作目录，读取 `db.meta`，依次打开表文件和索引文件；中途失败时关闭已打开句柄并恢复原工作目录。
- `SmManager::close_db`：保存目录元数据，关闭索引和表文件，清理内存句柄并返回数据库父目录。
- `drop_table`：删除表相关索引文件、记录文件和句柄，再更新目录元数据。
- `create_index`：按字段定义索引，创建索引文件后扫描表内旧记录并逐项回填；`UNIQUE` 冲突时关闭并删除新索引，不提交元数据。
- `drop_index`：支持字段名和字段元数据两种入口，关闭并删除索引，再更新索引列表和字段索引标记。

### 火山模型执行算子

- `SeqScanExecutor`：通过 `RmScan` 顺序遍历记录，逐条检查扫描条件；对外提供当前记录、字段布局和结束状态。
- `ProjectionExecutor`：沿用孩子的游标，按投影字段复制出新的紧凑记录，并重建字段偏移。
- `NestedLoopJoinExecutor`：固定当前左行，重扫右孩子，拼接候选记录并应用全部连接条件。
- `DeleteExecutor`：对定位到的每个 RID，先读取旧记录并按 `(key, RID)` 删除全部索引项，再删除记录。
- `UpdateExecutor`：构造新记录，逐个移除旧索引项并插入新索引项，最后更新记录；单行发生索引冲突时撤销这行已经完成的索引改动并恢复旧索引项。
- `SortExecutor`：只调用一次孩子的 `begin_tuple()`，将输出记录收集到内存后按指定字段稳定排序；记录字段布局不变。
- `MergeJoinExecutor`：左右孩子各扫描一次并在内存中缓存记录；按归并键比较两侧游标，遇到相同键时收集两侧完整键组并生成笛卡尔组合，再检查剩余连接条件。
- `executor_utils.h`：集中实现执行器共用的定长整数、浮点数和字符串比较，以及比较符和条件组求值。

## 模块实现逻辑

### 查询的执行路径

```text
SQL
  → Parser 生成 AST
  → Analyzer 绑定表、列、类型和条件
  → Planner 生成扫描、连接、排序和投影计划
  → Portal 将计划转换为执行器树
  → begin_tuple / next_tuple / next / is_end 驱动结果逐条产生
```

`AbstractExecutor` 规定统一迭代接口。扫描算子从存储层取得记录；投影和连接算子消费孩子的当前记录并生成自己的记录；排序与归并连接通过计划器注入。查询执行器不直接负责 SQL 解析和计划选择。

### 记录与条件

表记录是定长字节数组，`ColMeta::offset` 和 `len` 定位字段。执行条件时，执行器根据绑定后的表名和列名在当前输出 schema 中查列，再按其物理类型比较字段值。连接输出将右侧字段的偏移整体增加左记录长度，因此拼接后的记录可以沿用相同的条件求值函数。

### 索引维护和唯一约束

索引中的一项由索引键和 RID 共同确定。普通索引允许同一个键对应多个 RID，所以删除必须同时传入 key 与 RID。插入索引或更新索引遇到唯一键冲突时，底层 B+ 树在修改前抛出 `DuplicateKeyError`。更新算子据此撤销当前行已写入的新索引项，并重新写回旧索引项，保证该行与所有索引仍一致。

建立索引时先生成候选索引文件，再扫描现有记录进行回填，最后才把定义写入目录元数据。这样既保证后续写入能看到索引句柄，也能在唯一键冲突时删除尚未登记的索引文件。

### 排序与归并连接

排序算子在内存中保存孩子记录，并以字段类型比较排序键。归并连接要求孩子已按连接键升序排列。键不同时推进较小的一侧；键相等时识别两侧整组重复键并组合每一对记录。每对候选记录先满足归并键，再检查 `residual_conds_`。因此重复键不会因孩子只能前进而漏配，结果按连接键非递减。

当前归并实现缓存左右输入和最终结果，内存消耗约为两侧输入记录与连接结果总量。本实验数据量较小，符合实验要求；没有实现外部归并排序或流式键组缓存。

## 已修改函数逐项说明

本节按当前工作区代码差异说明 Lab3 查询执行及其直接依赖中的改动。工作区还包含 B+ 树、缓冲池、并发控制等其他实验的改动；只有被 Lab3 查询路径直接调用的部分在这里说明，其余算法改动仍归属各自模块。

### 执行器与查询计划

| 文件 / 函数 | 修改说明 |
|---|---|
| `SortExecutor::begin_tuple` | 扫描孩子一次，将记录缓存到内存并按排序字段稳定排序；支持升序、降序，排序键相同的行保持输入顺序。 |
| `SortExecutor::next_tuple`、`next`、`is_end` | 通过缓存位置逐条返回记录；结束后取值会抛错。 |
| `SortExecutor::tuple_len`、`cols`、`get_col_offset` | 保留孩子记录布局并提供对应 schema 查询。 |
| `InsertExecutor::next`（已实现） | 按列偏移编码新记录并分配 RID，逐索引插入键值；唯一键冲突时删除本次已写入的索引项和记录。插入成功后将表名和 RID 写入当前事务的写集合。 |
| `DeleteExecutor::next` | 对待删 RID 获取排他记录锁，先按旧记录计算各索引键并删除 `(key, RID)`，再删除记录；在事务写集合中记录旧记录以便回滚。 |
| `IndexScanExecutor` 构造函数、`advance_to_match` | 根据计划中的索引列找到 B+ 树句柄，并沿索引叶链遍历；每个 RID 回表读取记录，再检查过滤条件。 |
| `IndexScanExecutor::begin_tuple`、`next_tuple` | 从叶链表起点开始或继续遍历，事务存在时申请表级共享锁；跳过不满足条件的记录。当前实现遍历整条叶链并回表过滤，没有按谓词计算索引范围起点。 |
| `IndexScanExecutor::next`、`tuple_len`、`cols`、`get_col_offset`、`is_end` | 提供当前索引命中的表记录和统一 schema 查询接口，并在游标结束后拒绝读取。 |
| `MergeJoinExecutor::begin_tuple` | 各扫描左右孩子一次并缓存输入；双游标比较归并键，跳过较小键，遇到重复键时找出两侧完整键组并做组合，再应用剩余条件。 |
| `MergeJoinExecutor::next_tuple`、`next`、`is_end` | 通过结果缓存游标逐条返回拼接记录。 |
| `MergeJoinExecutor::tuple_len`、`cols`、`get_col_offset` | 提供左右 schema 拼接后的字段布局。 |
| `NestedLoopJoinExecutor::begin_tuple`、`advance_candidate`、`seek_match` | 初始化左右孩子；对每个左记录重扫右侧，对拼接记录检查连接条件，并把游标定位到下一个匹配组合。 |
| `NestedLoopJoinExecutor::next_tuple`、`next` | 推进到下一个匹配组合，或按左记录长度拼接当前左右记录返回。 |
| `NestedLoopJoinExecutor::tuple_len`、`cols`、`is_end`、`get_col_offset` | 提供拼接 schema、记录长度、匹配状态和列偏移。 |
| `ProjectionExecutor::begin_tuple`、`next_tuple` | 将游标初始化和推进转交给子执行器。 |
| `ProjectionExecutor::next` | 创建投影宽度的新定长记录，按选择列顺序从孩子记录复制字段；构造阶段准备的列偏移对应紧凑输出布局。 |
| `ProjectionExecutor::tuple_len`、`cols`、`is_end`、`get_col_offset` | 报告投影后 schema、长度和孩子游标状态。 |
| `SeqScanExecutor::begin_tuple`、`next_tuple` | 初始化 `RmScan` 并向前寻找满足下推条件的记录；事务存在时申请表级共享锁。到达末尾时设置无效 RID。 |
| `SeqScanExecutor::next`、`tuple_len`、`cols`、`is_end`、`get_col_offset` | 提供当前记录和执行器统一接口所需的记录长度、列 schema、结束状态与列偏移；越过末尾取记录会抛错。 |
| `UpdateExecutor::next` | 基于旧记录应用 SET 值，逐索引删除旧键并插入新键，最后更新记录；索引处理失败时撤销已插入的新键并恢复旧键。成功后将旧记录记入事务写集合。 |
| `execution/executor_utils.h`：`compare` | 按字段类型比较整数、浮点数和定长字符串；字符串长度不同时按零填充语义比较。不同类型和未知类型通过错误报告。 |
| `executor_utils.h`：`apply` | 把三路比较结果转换为 `=、!=、<、>、<=、>=` 的布尔判断。 |
| `executor_utils.h`：`condition`、`conditions` | 从当前记录 schema 定位条件左右列，或将列与已编码字面量比较；条件列表使用 AND 语义，空列表匹配全部记录。 |
| `optimizer/Planner::choose_index` | 在候选索引中选择较宽且可用的索引：复合索引各列有等值谓词时可精确使用；否则需要引用索引首列，作为扫描候选。 |

### 存储记录、系统管理及事务依赖

| 文件 / 函数 | 修改说明 |
|---|---|
| `SmManager::open_db`、`close_db` | 打开数据库时校验目录、加载元数据并逐一打开表和索引；失败时关闭已打开对象并恢复工作目录。关闭时保存元数据、关闭句柄并清理状态。 |
| `SmManager::drop_table` | 删除表关联索引文件、记录文件和内存句柄，再从目录元数据移除表定义。 |
| `SmManager::create_index` | 创建候选索引文件并扫描旧记录回填；唯一键冲突时关闭并删除候选文件，成功后才登记元数据。 |
| `SmManager::drop_index`（列名入口与列元数据入口） | 关闭并删除对应索引文件，同时更新表索引列表和列的索引标记。 |

以上服务端、存储和事务改动仅说明它们如何承接或支撑查询路径。缓冲池替换策略、磁盘文件扩展和 B+ 树平衡算法的独立实现属于其他模块，未逐项混入 Lab3 函数说明。

## 查询执行完整逻辑

一次 SELECT 从客户端请求到结果响应的调用链如下：

```text
Client 发送 SQL 请求
  → Server 接收并解码请求，建立/复用 ClientSession
  → Parser::parse 生成 AST
  → Analyzer::analyze 绑定表、列、类型、WHERE 与 ORDER BY
  → Optimizer::plan_query / Planner::plan_select 生成计划树
  → Portal::start 将计划转换为执行器树
  → Portal::run → QlManager::select_from
  → 根执行器 begin_tuple，循环 next / next_tuple，直到 is_end
  → Context 保存 WireResult，Server 编码并发送响应
```

### 1. 请求、分析与计划

服务端建立会话后，为请求创建带会话事务和锁管理器引用的 `Context`。Parser 将 SQL 解析为 AST。Analyzer 检查对象存在性、绑定限定或未限定列、展开 `*`、检查比较两侧类型，并将字面量编码为与目标列等长的定长数据。WHERE 中 AND 条件被展平为多个 `Condition`；不支持的表达式在分析阶段报错。

Optimizer 根据语句种类分派。SELECT 由 Planner 先为每张表生成扫描节点，将只涉及单表的谓词下推到扫描；可用索引时建立索引扫描计划，否则建立顺序扫描计划。多表查询基于列间条件构造连接树。若 `enable_sortmerge` 打开且存在等值连接条件，连接节点选择排序归并并为左右输入加排序节点，否则使用嵌套循环。ORDER BY 排序放在结果投影之前，投影再按 SELECT 列顺序生成最终 schema。

### 2. 计划构建与算子迭代

Portal 将 SELECT 的投影计划递归转换为执行器树。每个执行器实现同一套 `begin_tuple / next_tuple / next / is_end` 接口。`begin_tuple` 定位首条结果，`next` 读取当前记录但不推进，`next_tuple` 推进游标，`is_end` 判断是否结束。QlManager 按该约定循环消费根执行器，并根据投影列生成结果列名和行数据。

顺序扫描以 `RmScan` 遍历记录页和槽位，回表读取记录并检查下推条件。索引扫描顺叶子链表读取 RID，再回表读取记录并检查谓词。投影算子按目标列偏移拷贝字段。嵌套循环连接固定左侧当前行并从头扫描右侧，对拼接记录检查连接条件。排序算子先消费完整个子树，在内存稳定排序后输出。归并连接先缓存已排序的两侧输入，比较归并键并处理重复键组，再检查未作为归并键的剩余条件。

### 3. DML 与索引一致性

INSERT 算子根据列元数据组织记录，记录管理层分配 RID，随后为每个索引生成键并插入 `(key, RID)`；事务开启时写入写集合。DELETE/UPDATE 的计划先扫描目标行并收集 RID，因此修改阶段不会让扫描游标受行内容变更影响。DELETE 读取旧行，删除所有索引项，再删除记录；UPDATE 从旧行复制出新行，更新受影响索引后写回记录。更新索引失败时算子恢复已删除的旧索引项并删除新索引项。事务写集合保存撤销所需的旧记录或 RID。

CREATE INDEX 创建索引文件后扫描整张表回填已有记录，成功后登记元数据；唯一索引回填遇到重复键则清理候选文件。DROP INDEX 和 DROP TABLE 先清理对应文件与句柄，再更新内存中的目录定义。

### 4. 结果返回与事务控制

SELECT 结果保存在 `Context` 的 `WireResult` 中，服务端将其编码为协议响应写回客户端。Utility 和 DDL 语句不构造 SELECT 执行器，由 Portal 分流到 QlManager 的命令处理逻辑。BEGIN 为会话建立事务；COMMIT/ABORT 先验证会话事务仍存在，再由 TransactionManager 完成提交或撤销。查询与修改执行器通过 Context 获取当前事务及 LockManager，读操作申请共享锁，写操作申请意向排他锁与记录排他锁。

```text
SELECT: AST → 绑定查询 → 计划树 → 执行器树 → WireResult → 协议响应
INSERT: 计划 → 插入记录 → 更新所有索引 → 记录事务写集合
DELETE: 计划 → 扫描收集 RID → 删除索引项 → 删除记录 → 记录事务写集合
UPDATE: 计划 → 扫描收集 RID → 生成新记录 → 更新索引 → 写回记录 → 记录旧值
```

## 边界情况与建议测试

建议确认以下用例均有覆盖：

1. 空表、空扫描结果、扫描无匹配条件；顺序扫描的 `begin_tuple()` 和多次 `next_tuple()` 到末尾。
2. 无索引、单列索引、复合索引；在重复数据列创建唯一索引失败后，检查索引文件、内存句柄和目录元数据均未残留，并确认普通索引可以随后创建。
3. 普通索引中同键多条记录，删除其中一条后其余 RID 仍可查到；删表后所有关联索引和记录文件均消失。
4. 更新唯一键为原值、更新为其他行已有值、更新复合唯一键；冲突后检查记录和所有索引项仍指向旧值。
5. 投影字段顺序调整、只投影一个字段、空输入；验证紧凑记录长度和输出偏移。
6. 嵌套循环连接的空输入、无匹配、重复键和附加谓词；验证连接输出 schema 的左右列偏移。
7. 升序与降序排序、重复排序键、整数/浮点/字符串排序、空输入；确认孩子只扫描一次。
8. 归并连接的任一侧为空、两侧均空、无匹配、两侧重复键、浮点/字符串键、附加条件，以及字符串键字段长度不一致的场景；验证孩子各调用一次 `begin_tuple()`。
9. 打开不存在或元数据格式错误的数据库；确认失败后工作目录与句柄状态可恢复。关闭后重新打开，确认表和索引可用。

## 本次验证

- `cmake -S . -B build`：成功。
- `cmake --build build -j2`：成功。
- `lab3_sort_executor_test`：5 项通过。
- `lab3_merge_join_test`：8 项通过，覆盖重复键、空输入、残余谓词和随机结果对照。
- `framework_query_planning_test`：通过。
- `ctest --preset lab3-query`：黑盒用例因沙箱禁止创建本机 TCP socket 而未能启动服务端，需在允许本机 socket 的环境重跑。
