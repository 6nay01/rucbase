# `src/analyze` / `src/optimizer` / `src/portal` / `src/execution` 模块函数总结（Lab 3）

> 覆盖 Lab 3 涉及的 4 组目录，共 **21 个文件**（17 个头文件 + 4 个源文件），约 **2334 行**。
> 标注 **[Todo]** 的条目表示当前仍是实验骨架、等待学生实现；标注 **[框架]** 的条目表示框架已经实现，可直接调用。
> 评分口径对应 [Lab 3：查询执行](RUCBase-Lab3[查询执行].md)：实验一（元数据与 DDL，20 分）在 `src/system/`，不在本文范围；实验二（DML，60 分）与实验三（排序归并连接，20 分）落在本文范围内。

## 一、模块总览

### 1.1 文件清单

| 文件 | 行数 | 主要职责 | 核心类型 | 函数数 |
|------|------|----------|----------|--------|
| `analyze/analyzed_query.h` | 45 | 语义分析后的查询中间结果 | `AnalyzedQuery` | 1 |
| `analyze/analyzer.h` | 47 | 表/列绑定、谓词展平、类型检查 | `Analyzer` | 15 |
| `analyze/analyzer.cpp` | 487 | 上述 14 个函数的实现 | — | — |
| `optimizer/plan.h` | 213 | 逻辑执行计划的类型体系 | `Plan` 及 11 个子类 | 13 |
| `optimizer/planner.h` | 81 | 查询对象 → 查询计划 | `Planner` | 18 |
| `optimizer/planner.cpp` | 336 | 上述函数的实现 | — | — |
| `optimizer/optimizer.h` | 60 | 语句类别 → 计划入口 | `Optimizer` | 2 |
| `portal/portal.h` | 67 | 计划 → 执行器树的转换 | `Portal`、`PortalStmt` | 6 |
| `portal/portal.cpp` | 123 | 上述函数的实现 + `collect_rids` | — | 1 |
| `execution/executor_abstract.h` | 62 | 执行器统一接口（火山模型） | `AbstractExecutor` | 11 |
| `execution/executor_seq_scan.h` | 79 | 顺序扫描算子 | `SeqScanExecutor` | 8 |
| `execution/executor_index_scan.h` | 89 | 索引扫描算子 | `IndexScanExecutor` | 8 |
| `execution/executor_projection.h` | 49 | 投影算子 | `ProjectionExecutor` | 5 |
| `execution/execution_sort.h` | 46 | 排序算子（ORDER BY / 归并连接输入） | `SortExecutor` | 5 |
| `execution/executor_nestedloop_join.h` | 53 | 嵌套循环连接算子 | `NestedLoopJoinExecutor` | 5 |
| `execution/executor_merge_join.h` | 75 | 排序归并连接算子 | `MergeJoinExecutor` | 5 |
| `execution/executor_insert.h` | 90 | 插入算子（框架已完整实现） | `InsertExecutor` | 3 |
| `execution/executor_delete.h` | 51 | 删除算子 | `DeleteExecutor` | 3 |
| `execution/executor_update.h` | 55 | 更新算子 | `UpdateExecutor` | 3 |
| `execution/execution_manager.h` | 40 | 执行层入口分发 | `QlManager` | 5 |
| `execution/execution_manager.cpp` | 186 | 上述函数的实现 + `help_info` | — | — |

### 1.2 数据流与调用关系

```
SQL 文本
   │  parser（框架）
   ▼
ast::Statement ──analyze──► AnalyzedQuery ──plan_query──► Plan ──convert_plan_executor──► AbstractExecutor 树
                                     │                         │                                  │
                                     │                         │                    begin/next_tuple/next/is_end
                                     │                         │                                  ▼
                                     │                         └── 归属 / 生成         RmRecord → WireResult
                                     ▼
                        bound_cols / bound_conds / bound_tables / bound_values
```

| 阶段 | 入口 | 产出 |
|------|------|------|
| 语义分析 | `Analyzer::analyze()` | `AnalyzedQuery`：已绑定的列、条件、值 |
| 计划生成 | `Optimizer::plan_query()` / `Planner::do_planner()` | `Plan` 树（`ScanPlan`/`JoinPlan`/`SortPlan`/`ProjectionPlan`/…） |
| 算子构建 | `Portal::convert_plan_executor()` | `AbstractExecutor` 树 |
| 执行 | `QlManager::select_from()` / `run_dml()` / `run_mutli_query()` | 结果写进 `Context::result()` |

> 关键约束：**计划与执行器是两套独立的类型体系**。`Portal::start()` 在计划仍被 `PortalStmt` 持有时就递归构造执行器树，因此构造器可以安全读取计划节点的成员（如 `ScanPlan::cols_`、`JoinPlan::conds_`）。

### 1.3 贯穿四层的数据结构（定义在 `src/common/common.h`、`src/system/sm_meta.h`）

| 类型 | 定义位置 | 含义 |
|------|----------|------|
| `TabCol` | `common/common.h:16` | `(tab_name, col_name)` 二元组，列的限定名 |
| `Value` | `common/common.h:25` | 带类型的字面量；`raw` 是按列长度预编码的定长缓冲 |
| `CompOp` | `common/common.h:69` | `OP_EQ / OP_NE / OP_LT / OP_GT / OP_LE / OP_GE` |
| `Condition` | `common/common.h:71` | 一个比较条件：左列 + 算子 + 右值或右列 |
| `SetClause` | `common/common.h:79` | UPDATE 的 `列 = 值` |
| `ColMeta` | `system/sm_meta.h:17` | 列元数据：`name / type / len / offset / index` |
| `IndexMeta` | `system/sm_meta.h:32` | 索引元数据：`cols / col_tot_len / unique`，可 `make_key()` 生成索引键 |
| `TabMeta` | `system/sm_meta.h:72` | 表元数据：`cols / indexes`，提供 `get_col()`、`get_index_meta()` |
| `Rid` | `record/rm_defs.h` | 记录位置 `(page_no, slot_no)`，扫描类算子的输出坐标 |

> `Value::init_raw(len)` 会按列的物理长度把字面量编码成定长字节（字符串补 `\0`）。Analyzer 已经调用过一次，Insert/Update 算子里只需要 `memcpy` 到记录缓冲。

---

## 二、`src/analyze`

### 2.1 `struct AnalyzedQuery` [框架]

语义分析产物。`bound_statement` 保留只读原始 AST 供语句分派与 DDL 载荷使用，DML 的绑定结果全部放在其余字段。

| 字段 | 类型 | 含义 |
|------|------|------|
| `bound_statement` | `shared_ptr<const ast::Statement>` | 只读原始 AST |
| `bound_target_table` | `std::string` | INSERT/UPDATE/DELETE 的目标表 |
| `bound_conds` | `std::vector<Condition>` | 已完成列绑定与类型检查的 WHERE 条件 |
| `bound_cols` | `std::vector<TabCol>` | SELECT 的投影列（`*` 已展开） |
| `bound_tables` | `std::vector<std::string>` | FROM 表名，保持源码从左到右顺序 |
| `bound_order_col` | `std::optional<TabCol>` | ORDER BY 列；空表示无排序 |
| `bound_order_desc` | `bool` | ORDER BY 是否降序 |
| `bound_set_clauses` | `std::vector<SetClause>` | UPDATE 的 SET 子句，目标列与右值均已绑定 |
| `bound_values` | `std::vector<Value>` | INSERT 的值列表，已按目标列长度编码 |
| `bound_knob_name` / `bound_knob_value` | `std::string` / `bool` | `SET` 语句的设置项名（小写）与布尔取值 |

| 函数 | 说明 |
|------|------|
| `explicit AnalyzedQuery(std::shared_ptr<const ast::Statement> statement)` | 构造函数；只初始化 `bound_statement`，其余字段取默认值 |

### 2.2 `class Analyzer` [框架]

**成员**：`sm_manager_`（非拥有指针），用于查表元数据。

**函数清单**

| 函数 | 状态 | 说明 |
|------|------|------|
| `explicit Analyzer(SmManager* sm_manager)` | 框架 | 构造函数 |
| `std::shared_ptr<AnalyzedQuery> analyze(const std::shared_ptr<ast::Statement>& statement)` | 框架 | 按 AST 根节点分派；空指针抛 `InternalError`。DDL 与辅助语句（Help/Show/Txn*/Create*/Drop*/DescTable）不做列绑定，直接返回只含 AST 的结果 |
| `void analyze_select(const ast::SelectStmt&, AnalyzedQuery&) const` | 框架 | ①展开 FROM 为表名列表 → ②收集可见列 → ③绑定投影（支持列、`*`、`table.*`）→ ④处理 ORDER BY（仅单列、仅列表达式）→ ⑤展平并检查 WHERE。GROUP BY / HAVING / LIMIT / 表别名 / 外连接 / 派生表 / JOIN ON / 多列 ORDER BY 显式抛 `NotImplementedError` |
| `void analyze_update(const ast::UpdateStmt&, AnalyzedQuery&) const` | 框架 | 绑定目标表与 SET 子句：左值必须是目标表列，右值只接受字面量；类型不一致抛 `IncompatibleTypeError`；按目标列长度 `init_raw()` 预编码；WHERE 走同一套条件展平 |
| `void analyze_delete(const ast::DeleteStmt&, AnalyzedQuery&) const` | 框架 | 确认目标表存在，把 WHERE 绑定到该表的列空间 |
| `void analyze_insert(const ast::InsertStmt&, AnalyzedQuery&) const` | 框架 | 值个数必须等于表列数（否则 `InvalidValueCountError`）；逐值做类型检查并 `init_raw()` 预编码 |
| `static void analyze_set_knob(const ast::SetKnobStmt&, AnalyzedQuery&)` | 框架 | 校验设置项名与取值（均不区分大小写）；未知设置项或取值非 true/false 抛 `InvalidKnobError` |
| `static std::vector<std::string> get_table_names(const std::shared_ptr<ast::FromNode>&)` | 框架 | 递归 FROM 树，按源码从左到右收集表名；别名与派生表抛 `NotImplementedError` |
| `static TabCol check_column(const std::vector<ColMeta>& all_cols, TabCol target)` | 框架 | 已限定列：表名+列名必须命中可见范围；未限定列：在可见列中唯一匹配，否则抛 `AmbiguousColumnError` / `ColumnNotFoundError` |
| `std::vector<ColMeta> get_all_cols(const std::vector<std::string>& tab_names) const` | 框架 | 按 FROM 顺序收集列元数据；`get_table()` 顺带完成表存在性校验 |
| `static void get_clause(const std::shared_ptr<ast::Expr>&, std::vector<Condition>&)` | 框架 | 清空并填充条件列表；谓词为空时结果为空（下游按“无过滤”处理） |
| `static void append_clause(const std::shared_ptr<ast::Expr>&, std::vector<Condition>&)` | 框架 | 展平谓词树：AND 递归展开；OR / NOT 抛 `NotImplementedError`；比较谓词生成一条 `Condition`（右操作数可以是字面量或列） |
| `void check_clause(const std::vector<ColMeta>&, std::vector<Condition>&) const` | 框架 | 先绑定两侧列，再比较两侧类型是否一致（不做隐式转换），最后按左侧列长度编码字面量 |
| `static Value convert_ast_value(const ast::Value&)` | 框架 | AST 字面量 → `Value`；非字面量节点抛 `InternalError` |
| `static CompOp convert_ast_comp_op(ast::CompOp)` | 框架 | AST 比较符 → `CompOp`；未知算子抛 `InternalError` |

---

## 三、`src/optimizer`

### 3.1 `enum class PlanTag`（`plan.h:18`）[框架]

计划节点标签，共 24 个取值（`T_Invalid` 为无效哨兵）。分四类：

| 类别 | 取值 |
|------|------|
| 辅助语句 | `T_Help`、`T_ShowDatabase`、`T_ShowTable`、`T_DescTable`、`T_SetKnob` |
| DDL / DML | `T_CreateTable`、`T_DropTable`、`T_CreateIndex`、`T_DropIndex`、`T_Insert`、`T_Update`、`T_Delete` |
| 事务控制 | `T_Transaction_begin`、`T_Transaction_commit`、`T_Transaction_abort`、`T_Transaction_rollback` |
| 执行算子 | `T_select`、`T_SeqScan`、`T_IndexScan`、`T_NestLoop`、`T_SortMerge`、`T_Sort`、`T_Projection` |

### 3.2 `class Plan` 及其子类（`plan.h`）[框架]

所有计划节点的公共基类，只有 `tag` 一个字段。

| 类 | 关键成员 | 说明 |
|----|----------|------|
| `Plan` | `PlanTag tag` | 多态基类；`explicit Plan(PlanTag)` + 虚析构 |
| `ScanPlan` | `tab_name_`、`cols_`、`conds_`、`len_`、`fed_conds_`、`index_col_names_` | 扫描计划。构造时从 `SmManager` 取表元数据填 `cols_`/`len_`；`tag` 为 `T_SeqScan` 或 `T_IndexScan`，后者用 `index_col_names_` 指明走哪个索引 |
| `JoinPlan` | `left_`、`right_`、`conds_`、`type` | 两个子计划的内连接。`conds_` 中每个列-列条件的 `lhs_col` 来自左子树、`rhs_col` 来自右子树；`tag` 为 `T_NestLoop` 或 `T_SortMerge`，后者 `conds_[0]` 是归并键 |
| `ProjectionPlan` | `subplan_`、`sel_cols_` | 投影计划 |
| `SortPlan` | `subplan_`、`sel_col_`、`is_desc_` | 排序计划；用于 ORDER BY 与归并连接的输入 |
| `SelectPlan` | `projection_` | SELECT 顶层计划，固定 `T_select` |
| `InsertPlan` | `table_`、`values_` | 插入计划 |
| `DeletePlan` | `scan_`、`table_`、`conds_` | 删除计划，`scan_` 是定位待删行的扫描子计划 |
| `UpdatePlan` | `scan_`、`table_`、`conds_`、`set_clauses_` | 更新计划 |
| `DDLPlan` | `tab_name_`、`tab_col_names_`、`cols_`、`unique_` | DDL 计划；`unique_` 区分 `CREATE INDEX` 与 `CREATE UNIQUE INDEX` |
| `OtherPlan` | `tab_name_` | 辅助语句计划（help/show/desc/事务控制） |
| `SetKnobPlan` | `knob_`、`value_` | `SET name = value` 计划，继承 `OtherPlan` |

> 每个子类都只有一个构造函数，构造时把 `tag` 传给 `Plan`。`Plan` 家族没有虚函数除析构外，因此 `Portal` 用 `dynamic_cast` 分派。

### 3.3 `class Planner`（`planner.h` / `planner.cpp`）[框架 / 部分 Todo]

**成员**：`sm_manager_`（非拥有指针）、`enable_sortmerge_`（`std::atomic<bool>`，服务端全局开关）、私有枚举 `ConditionCoverage { None, Lhs, Rhs, Both }`。

**函数清单**

| 函数 | 状态 | 说明 |
|------|------|------|
| `explicit Planner(SmManager*)` | 框架 | 构造函数 |
| `std::unique_ptr<Plan> do_planner(std::shared_ptr<AnalyzedQuery>, Context*)` | 框架 | 按语句类别生成计划：DDL → `DDLPlan`，INSERT → `InsertPlan`，DELETE/UPDATE → 先 `make_scan_plan()` 再包 `DeletePlan`/`UpdatePlan`，SELECT → `plan_select()` |
| `void set_enable_sortmerge(bool) noexcept` | 框架 | 设置归并连接开关（`SET enable_sortmerge`） |
| `[[nodiscard]] bool enable_sortmerge() const noexcept` | 框架 | 读取开关；默认关闭，即全部使用嵌套循环连接 |
| `std::shared_ptr<AnalyzedQuery> logical_optimization(std::shared_ptr<AnalyzedQuery>, Context*)` | **[Todo]** | 逻辑优化：改写查询结构。当前原样返回 `query`，源码中留有 `TODO 实现逻辑优化规则` |
| `std::unique_ptr<Plan> physical_optimization(const AnalyzedQuery&, Context*)` | 框架 | 物理优化：`build_from_plan()` 建树 → `choose_join_algorithm()` 选连接算法 → 若有 ORDER BY 则在最外层套 `SortPlan` |
| `std::unique_ptr<SelectPlan> plan_select(std::shared_ptr<AnalyzedQuery>, Context*)` | 框架 | 逻辑优化 + 物理优化 + 最外层套 `ProjectionPlan` |
| `std::unique_ptr<Plan> build_from_plan(const AnalyzedQuery&)` | 框架 | 把 FROM 的每张表做成扫描计划；谓词下推：`take_table_conditions()` 把单表条件取走，剩余的列-列条件成为连接条件。单表直接返回扫描计划，多表走 `build_join_tree()` |
| `std::unique_ptr<Plan> build_join_tree(const std::vector<std::string>&, std::vector<std::unique_ptr<Plan>>, std::vector<Condition>)` | 框架 | 构建左深连接树：以第一个连接条件连接两表，随后逐个把新表或剩余条件挂到已有树上；`attach_join_condition()` 尝试把条件下推到已有子树 |
| `std::unique_ptr<Plan> make_scan_plan(const std::string& table, std::vector<Condition> conds) const` | 框架 | 决定用索引扫描还是顺序扫描：有可用索引 → `T_IndexScan`，否则 `T_SeqScan` |
| `std::unique_ptr<Plan> choose_join_algorithm(std::unique_ptr<Plan>) const` | 框架 | 递归下降连接树；开关打开且连接条件含列-列等值时，把该条件 `rotate` 到 `conds_` 首位作归并键，`tag` 改为 `T_SortMerge`，并在左右孩子各套一个升序 `SortPlan` |
| `bool choose_index(const std::string& table, const std::vector<Condition>&, std::vector<std::string>&) const` | 框架 | 选取“所有列都存在等值条件”的最宽索引；返回是否命中 |
| `static std::vector<Condition> take_table_conditions(std::vector<Condition>&, const std::string& table)` | 框架 | 从条件列表中摘出属于该表的单表条件（列-值 与 同表列-列）并从原列表移除 |
| `static std::size_t table_index(const std::vector<std::string>&, const std::string&)` | 框架 | 表名 → 下标；未知表抛 `InternalError` |
| `static std::unique_ptr<Plan> take_scan_plan(std::size_t, std::vector<bool>&, std::vector<std::unique_ptr<Plan>>&)` | 框架 | 取走并标记一个已使用的扫描计划；状态异常抛 `InternalError` |
| `static ConditionCoverage attach_join_condition(Condition&, Plan&)` | 框架 | 尝试把连接条件下推到计划树；必要时交换左右并反转比较符（`reverse_comparison`），使 `lhs` 来自左子树 |
| `static CompOp reverse_comparison(CompOp)` | 框架 | 比较符取反：`LT↔GT`、`LE↔GE`、`EQ/NE` 不变 |
| `static ColType interpret_type(ast::DataType)` | 框架 | AST 类型 → `ColType`；未知类型抛 `InternalError` |

### 3.4 `class Optimizer`（`optimizer.h`）[框架]

| 函数 | 说明 |
|------|------|
| `Optimizer(SmManager*, Planner*)` | 构造函数 |
| `std::unique_ptr<Plan> plan_query(const std::shared_ptr<AnalyzedQuery>&, Context*) const` | 语句类别 → 计划：辅助语句直接构造 `OtherPlan`/`SetKnobPlan`；DDL 与 DML 交给 `planner_->do_planner()`；未知类别抛 `InternalError` |

---

## 四、`src/portal`

### 4.1 `enum class PortalType`（`portal.h:24`）[框架]

`Select`（执行器树 + 投影列）、`Dml`（执行器树）、`Ddl`（只有计划）、`Utility`（只有计划）。

### 4.2 `struct PortalStmt`（`portal.h:32`）[框架]

Portal 为执行阶段准备的一条语句，持有计划与执行器的所有权（禁止拷贝）。

| 字段 | 说明 |
|------|------|
| `type` | 语句类别 |
| `sel_cols` | SELECT 的投影列（用于结果列名） |
| `root` | 执行器树根；DDL / Utility 为空 |
| `plan` | 计划根；执行期间始终有效 |

| 函数 | 说明 |
|------|------|
| `PortalStmt(PortalType, std::vector<TabCol>, std::unique_ptr<AbstractExecutor>, std::unique_ptr<Plan>)` | 构造函数，四个成员按值 move 进来 |
| `~PortalStmt()` | 默认析构 |
| 拷贝构造 / 拷贝赋值 | 被 `delete`，因为持有 `unique_ptr` |

### 4.3 `class Portal`（`portal.h:53` / `portal.cpp`）[框架]

| 函数 | 说明 |
|------|------|
| `explicit Portal(SmManager*)` | 构造函数；不拥有数据库组件 |
| `std::unique_ptr<PortalStmt> start(std::unique_ptr<Plan> plan, Context*)` | 计划 → `PortalStmt`：`OtherPlan` → Utility，`DDLPlan` → Ddl，`SelectPlan` → 构造执行器树后转 Select，`UpdatePlan`/`DeletePlan` → 先执行扫描收集 `Rid` 列表再构造对应算子，`InsertPlan` → 构造 `InsertExecutor`；未知类型抛 `InternalError` |
| `void run(std::unique_ptr<PortalStmt>, QlManager*, txn_id_t*, Context*)` | 按 `PortalStmt::type` 分发到 `select_from` / `run_dml` / `run_mutli_query` / `run_cmd_utility` |
| `std::unique_ptr<AbstractExecutor> convert_plan_executor(Plan&, Context*)` | 递归构建执行器树：`ProjectionPlan`→`ProjectionExecutor`；`ScanPlan`→`SeqScanExecutor` 或 `IndexScanExecutor`；`JoinPlan`→`MergeJoinExecutor`（`T_SortMerge`）或 `NestedLoopJoinExecutor`；`SortPlan`→`SortExecutor`；其他抛 `NotImplementedError` |

**文件内自由函数**（`portal.cpp:26`，匿名命名空间）

| 函数 | 说明 |
|------|------|
| `std::vector<Rid> collect_rids(AbstractExecutor* scan)` | 完整扫描一遍扫描算子，收集所有命中的 `Rid`。UPDATE/DELETE 的执行器拿到的是“待改/待删行”的位置列表 |

> `collect_rids` 只在构造 `UpdateExecutor`/`DeleteExecutor` 时调用一次，因此这两个算子不需要在执行时再扫描。

---

## 五、`src/execution`

### 5.1 `class AbstractExecutor`（`executor_abstract.h`）[框架]

火山模型（Volcano）的算子基类：所有算子都实现“取下一条元组”的迭代接口。

**成员**

| 字段 | 说明 |
|------|------|
| `abstract_rid_` | 供 `rid()` 返回的占位 `Rid`；不持有真实记录位置的算子（投影、连接、排序）返回它 |
| `context_` | 当前请求上下文，提供事务、日志管理器 |

**函数清单**

| 函数 | 状态 | 说明 |
|------|------|------|
| `virtual ~AbstractExecutor() = default` | 框架 | 虚析构 |
| `virtual size_t tuple_len() const` | 框架（抛异常） | 一条记录的字节长度；基类抛 `NotImplementedError`，**每个输出型算子都必须重写** |
| `virtual const std::vector<ColMeta>& cols() const` | 框架（抛异常） | 输出记录的字段布局；基类抛 `NotImplementedError`，**每个输出型算子都必须重写** |
| `virtual std::string executor_type()` | 框架 | 算子名，默认返回 `"AbstractExecutor"` |
| `virtual void begin_tuple()` | 框架（抛异常） | 定位到第一条结果 |
| `virtual void next_tuple()` | 框架（抛异常） | 前进到下一条结果 |
| `virtual bool is_end() const` | 框架（抛异常） | 是否已无结果；基类抛 `NotImplementedError`，**所有被迭代的算子都必须重写** |
| `virtual Rid& rid() = 0` | 纯虚 | 当前记录位置 |
| `virtual std::unique_ptr<RmRecord> next() = 0` | 纯虚 | 返回当前结果记录 |
| `virtual ColMeta get_col_offset(const TabCol&)` | 框架（抛异常） | 目标列在输出记录中的位置与类型 |
| `static std::vector<ColMeta>::const_iterator get_col(const std::vector<ColMeta>&, const TabCol&)` | 框架 | 按 `tab_name + col_name` 在字段列表中查找；找不到抛 `ColumnNotFoundError` |

> ⚠️ `cols()` / `tuple_len()` / `is_end()` 在基类里没有标记 `Todo`，但**必须重写**，否则连接算子构造时读孩子的 `cols()`、`Portal::collect_rids()` 读 `is_end()` 都会直接抛异常。

### 5.2 `class SeqScanExecutor`（`executor_seq_scan.h`）[部分框架 / 部分 Todo]

**成员**：`tab_name_`、`conds_`、`fh_`（表文件句柄）、`cols_`、`len_`、`fed_conds_`（与 `conds_` 同内容）、`rid_`、`scan_`（`std::unique_ptr<RecScan>`）、`sm_manager_`。

| 函数 | 状态 | 说明 |
|------|------|------|
| `SeqScanExecutor(SmManager*, std::string tab_name, std::vector<Condition> conds, Context*)` | 框架 | 构造时取表元数据、文件句柄、字段布局与记录长度 |
| `void begin_tuple() override` | **[Todo]** | 构造/重置表迭代器，定位到第一条满足谓词的记录并写入 `rid_` |
| `void next_tuple() override` | **[Todo]** | 前进到下一条满足谓词的记录 |
| `std::unique_ptr<RmRecord> next() override` | **[Todo]** | 取出当前记录的副本 |
| `size_t tuple_len() const override` | **[Todo]** | 返回 `len_` |
| `const std::vector<ColMeta>& cols() const override` | **[Todo]** | 返回 `cols_` |
| `ColMeta get_col_offset(const TabCol&) override` | **[Todo]** | 返回目标列的 `ColMeta` |
| `Rid& rid() override` | 框架 | 返回 `rid_` |

### 5.3 `class IndexScanExecutor`（`executor_index_scan.h`）[部分框架 / 部分 Todo]

在 Lab 2 索引之上的扫描算子。构造时完成了两件重要的事：

1. 通过 `tab_.get_index_meta(index_col_names_)` 取出要使用的索引元数据；
2. 对每条条件做**左右互换规范化**：若条件的左列不属于本表，则断言右列属于本表，然后交换 `lhs_col`/`rhs_col` 并把算子取反（`swap_op` 映射表：`LT↔GT`、`LE↔GE`）。

| 函数 | 状态 | 说明 |
|------|------|------|
| `IndexScanExecutor(SmManager*, std::string tab_name, std::vector<Condition> conds, std::vector<std::string> index_col_names, Context*)` | 框架 | 上述规范化都在这里完成 |
| `void begin_tuple() override` | **[Todo]** | 用索引定位起始位置，开始沿索引扫描 |
| `void next_tuple() override` | **[Todo]** | 前进到下一条满足谓词的记录 |
| `std::unique_ptr<RmRecord> next() override` | **[Todo]** | 取出当前记录的副本 |
| `size_t tuple_len() const override` | **[Todo]** | 返回 `len_` |
| `const std::vector<ColMeta>& cols() const override` | **[Todo]** | 返回 `cols_` |
| `ColMeta get_col_offset(const TabCol&) override` | **[Todo]** | 返回目标列的 `ColMeta` |
| `Rid& rid() override` | 框架 | 返回 `rid_` |

### 5.4 `class ProjectionExecutor`（`executor_projection.h`）[部分框架 / 部分 Todo]

**成员**：`prev_`（孩子算子）、`cols_`（投影后的字段）、`len_`、`sel_idxs_`（每个投影列在孩子输出中的下标）。

构造函数已经完成绑定工作：在孩子的 `cols()` 中定位每个选中列（`get_col()`），记录下标，并把字段 `offset` 重新按投影顺序紧凑排列（`curr_offset` 累加）。

| 函数 | 状态 | 说明 |
|------|------|------|
| `ProjectionExecutor(std::unique_ptr<AbstractExecutor> prev, const std::vector<TabCol>& sel_cols)` | 框架 | 计算 `sel_idxs_`、重排后的 `cols_` 与 `len_` |
| `void begin_tuple() override` | **[Todo]** | 调用孩子的 `begin_tuple()` |
| `void next_tuple() override` | **[Todo]** | 调用孩子的 `next_tuple()` |
| `std::unique_ptr<RmRecord> next() override` | **[Todo]** | 按 `sel_idxs_` 从孩子记录中挑出各列，拼成新记录 |
| `Rid& rid() override` | 框架 | 返回 `abstract_rid_`（投影后已无单一源记录位置） |

> 投影算子**没有重写** `cols()` / `tuple_len()` / `is_end()`，需要自行补上。

### 5.5 `class SortExecutor`（`execution_sort.h`）[部分框架 / 部分 Todo]

用于 ORDER BY，也作为排序归并连接两侧的输入。**框架只支持单个排序键**，输出记录的字段布局与孩子完全相同。

**成员**：`prev_`、`sort_col_`（排序字段在孩子输出中的位置与类型）、`is_desc_`；其余状态（缓存的记录、迭代位置）需自行添加。

| 函数 | 状态 | 说明 |
|------|------|------|
| `SortExecutor(std::unique_ptr<AbstractExecutor> prev, const TabCol& sel_cols, bool is_desc)` | 框架 | 绑定排序字段 |
| `void begin_tuple() override` | **[Todo]** | 读完孩子的全部输出（孩子的 `begin_tuple()` 只调用一次），排序后定位到第一条 |
| `void next_tuple() override` | **[Todo]** | 前进到下一条已排序记录 |
| `std::unique_ptr<RmRecord> next() override` | **[Todo]** | 返回当前已排序记录 |
| `Rid& rid() override` | 框架 | 返回 `abstract_rid_` |

### 5.6 `class NestedLoopJoinExecutor`（`executor_nestedloop_join.h`）[部分框架 / 部分 Todo]

**成员**：`left_`、`right_`、`len_`（两侧长度之和）、`cols_`（右孩子字段的 `offset` 已加上左记录长度）、`fed_conds_`（连接条件）、`is_end_`。

| 函数 | 状态 | 说明 |
|------|------|------|
| `NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right, std::vector<Condition> conds)` | 框架 | 计算输出布局与长度；连接条件放在 `fed_conds_` |
| `void begin_tuple() override` | **[Todo]** | 初始化两侧游标，定位到第一对满足连接条件的记录 |
| `void next_tuple() override` | **[Todo]** | 推进到下一对满足条件的记录（右孩子需要从头重扫） |
| `std::unique_ptr<RmRecord> next() override` | **[Todo]** | 把左右两条记录拼成一条输出记录 |
| `Rid& rid() override` | 框架 | 返回 `abstract_rid_` |

### 5.7 `class MergeJoinExecutor`（`executor_merge_join.h`）[部分框架 / 部分 Todo]

排序归并连接。左右孩子的输出已按各自连接键**升序**排列（`Planner::choose_join_algorithm` 会在两侧各加一个 `SortPlan`）。

**成员**

| 字段 | 说明 |
|------|------|
| `left_` / `right_` | 左右孩子 |
| `len_` / `cols_` | 输出记录长度与字段布局（与嵌套循环连接一致：左在前、右在后） |
| `merge_cond_` | 归并键条件（`conds[0]`，列与列的 `OP_EQ`） |
| `left_key_` / `right_key_` | 连接键在左右孩子记录中的位置与类型 |
| `residual_conds_` | 其余连接条件，键相等后继续检查 |

| 函数 | 状态 | 说明 |
|------|------|------|
| `MergeJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right, std::vector<Condition> conds)` | 框架 | 校验 `conds[0]` 必须是列-列等值条件，否则抛 `InternalError`；计算输出布局、`left_key_`/`right_key_`/`residual_conds_` |
| `void begin_tuple() override` | **[Todo]** | 初始化两侧游标，推进到第一对键相等的记录 |
| `void next_tuple() override` | **[Todo]** | 归并推进：左<右推左，左>右推右，键相等则输出组内两两组合 |
| `std::unique_ptr<RmRecord> next() override` | **[Todo]** | 返回当前匹配对拼接出的记录 |
| `Rid& rid() override` | 框架 | 返回 `abstract_rid_` |

### 5.8 `class InsertExecutor`（`executor_insert.h`）[框架]

**框架已完整实现**，是 Delete/Update 的参考样板。

| 函数 | 说明 |
|------|------|
| `InsertExecutor(SmManager*, const std::string& tab_name, std::vector<Value> values, Context*)` | 校验值个数与表列数一致（否则 `InvalidValueCountError`），类型不符抛 `IncompatibleTypeError` |
| `std::unique_ptr<RmRecord> next() override` | ①按列 `offset` 把各值 `memcpy` 进记录缓冲；②`fh_->insert_record()` 拿到 `rid_`；③逐个维护索引：`index.make_key(rec.data)` 生成键后 `insert_entry(key, rid, txn)`；④任一唯一索引抛 `DuplicateKeyError` 时，**逆序**撤销已写入的索引项，再删除记录，然后重抛异常。返回 `nullptr` |
| `Rid& rid() override` | 返回插入后的 `rid_` |

### 5.9 `class DeleteExecutor`（`executor_delete.h`）[部分框架 / 部分 Todo]

**成员**：`tab_`、`conds_`、`fh_`、`rids_`（待删记录位置，由 `Portal::collect_rids()` 填好）、`tab_name_`、`sm_manager_`。

| 函数 | 状态 | 说明 |
|------|------|------|
| `DeleteExecutor(SmManager*, const std::string&, std::vector<Condition>, std::vector<Rid>, Context*)` | 框架 | 构造函数 |
| `std::unique_ptr<RmRecord> next() override` | **[Todo]** | 按 `rids_` 逐条删除记录，并按 `(key, rid)` 删除它在每个索引中的那一项 |
| `Rid& rid() override` | 框架 | 返回 `abstract_rid_` |

> ⚠️ 普通索引中同一 key 可能对应多条记录，删除时必须用 `(key, rid)` 精确匹配，不能只按 key 删。

### 5.10 `class UpdateExecutor`（`executor_update.h`）[部分框架 / 部分 Todo]

**成员**：`tab_`、`conds_`、`fh_`、`rids_`、`tab_name_`、`set_clauses_`、`sm_manager_`。

| 函数 | 状态 | 说明 |
|------|------|------|
| `UpdateExecutor(SmManager*, const std::string&, std::vector<SetClause>, std::vector<Condition>, std::vector<Rid>, Context*)` | 框架 | 构造函数 |
| `std::unique_ptr<RmRecord> next() override` | **[Todo]** | 按 `rids_` 逐条更新记录，并维护表上的全部索引。与唯一索引冲突时抛 `DuplicateKeyError`，且**冲突的这一行**（记录本身 + 所有索引项）必须保持原状；把唯一键更新为原值不算冲突 |
| `Rid& rid() override` | 框架 | 返回 `abstract_rid_` |

### 5.11 `class QlManager`（`execution_manager.h` / `execution_manager.cpp`）[框架]

执行层的入口分发器。

**成员**：`sm_manager_`、`txn_mgr_`、`planner_`（保存 `SET` 修改的查询设置，非拥有指针）。

| 函数 | 说明 |
|------|------|
| `QlManager(SmManager*, TransactionManager*, Planner*)` | 构造函数 |
| `void run_mutli_query(const Plan& plan, Context*) const` | 执行 DDL：`DDLPlan` → `sm_manager_` 的 `create_table` / `drop_table` / `create_index` / `drop_index`；其他标签抛 `InternalError` |
| `void run_cmd_utility(const Plan& plan, txn_id_t* txn_id, Context*)` | 执行辅助语句：`help` / `show database` / `show tables` / `desc table` / `set enable_sortmerge`（转调 `planner_->set_enable_sortmerge`）/ `begin` / `commit` / `abort` / `rollback`。事务控制分支当前抛 `NotImplementedError("Lab 4 transaction control")` |
| `static void select_from(std::unique_ptr<AbstractExecutor>, const std::vector<TabCol>&, Context*)` | 执行 SELECT：先用 `executor_tree_root->cols()` 设置结果列（列名优先用 `sel_cols`，否则用元数据），再循环 `begin_tuple()/is_end()/next_tuple()/next()` 把每条记录按字段类型解码进 `WireResultCell`，写入 `context->result()` |
| `static void run_dml(std::unique_ptr<AbstractExecutor> exec)` | 执行 DML：只调用一次 `exec->next()` |

**文件内常量**

| 名称 | 说明 |
|------|------|
| `help_info` | `help;` 命令输出的 SQL 语法说明（`execution_manager.cpp:25`） |

---

## 六、待实现清单（`[Todo]` 汇总）

### 6.1 按文件统计

| 文件 | 待实现函数数 | 说明 |
|------|--------------|------|
| `execution/executor_seq_scan.h` | 6 | `begin_tuple`、`next_tuple`、`next`、`tuple_len`、`cols`、`get_col_offset` |
| `execution/executor_index_scan.h` | 6 | 同上（Lab 3 实验二不要求，实验二/三的 SQL 测试会走到） |
| `execution/executor_projection.h` | 3 | `begin_tuple`、`next_tuple`、`next` |
| `execution/execution_sort.h` | 3 | `begin_tuple`、`next_tuple`、`next` |
| `execution/executor_nestedloop_join.h` | 3 | `begin_tuple`、`next_tuple`、`next` |
| `execution/executor_merge_join.h` | 3 | `begin_tuple`、`next_tuple`、`next` |
| `execution/executor_delete.h` | 1 | `next` |
| `execution/executor_update.h` | 1 | `next` |
| `optimizer/planner.h` | 1 | `logical_optimization` |
| **合计** | **27** | |

### 6.2 必须自行补写、但框架未声明的重写项

基类里 `cols()` / `tuple_len()` / `is_end()` 抛 `NotImplementedError`，下列算子**没有重写**它们，需要在自己的类里新增：

| 算子 | 需补写 | 原因 |
|------|--------|------|
| `SeqScanExecutor` | `is_end()` | `Portal::collect_rids()` 与 `select_from()` 都靠 `is_end()` 结束迭代 |
| `IndexScanExecutor` | `is_end()` | 同上 |
| `ProjectionExecutor` | `cols()`、`tuple_len()`、`is_end()` | 上层算子要读孩子的 `cols()`/`tuple_len()` |
| `SortExecutor` | `cols()`、`tuple_len()`、`is_end()` | 排序算子要读孩子的 `cols()`，上层要读它的 `cols()`/`tuple_len()` |
| `NestedLoopJoinExecutor` | `cols()`、`tuple_len()`、`is_end()` | 连接算子可能被排序算子包裹 |
| `MergeJoinExecutor` | `cols()`、`tuple_len()`、`is_end()` | 同上 |

### 6.3 归属实验要求

| 函数 | 归属 |
|------|------|
| `SeqScanExecutor::begin_tuple/next_tuple/next` | 实验二 DML（20+20+20 分项中的扫描部分） |
| `ProjectionExecutor::begin_tuple/next_tuple/next` | 实验二 |
| `NestedLoopJoinExecutor::begin_tuple/next_tuple/next` | 实验二 |
| `DeleteExecutor::next` | 实验二 |
| `UpdateExecutor::next` | 实验二 |
| `SortExecutor::begin_tuple/next_tuple/next` | 实验三（5 分单元测试） |
| `MergeJoinExecutor::begin_tuple/next_tuple/next` | 实验三（10 分单元测试 + 5 分 SQL 测试） |
| `IndexScanExecutor::*` | 实验二不要求，但优化器会自动选用，需保证不崩 |
| `Planner::logical_optimization` | 逻辑优化规则，实验未强制要求 |

---

## 七、阅读与实现提示

1. **先看 `Portal::convert_plan_executor()`，再看算子**。它决定了每个算子构造函数的参数含义，以及哪些算子会互相调用。构造器已由框架写好（`cols_`、`len_` 的计算），你要写的是“迭代三件套”。

2. **迭代三件套的契约**：
   - `begin_tuple()`：定位到第一条**满足条件**的结果；
   - `next_tuple()`：前进到下一条满足条件的结果；
   - `is_end()`：是否已无结果；
   - `next()`：返回当前结果（`std::unique_ptr<RmRecord>`）。
   `Portal::collect_rids()` 和 `QlManager::select_from()` 都按 `begin_tuple() → (next() + next_tuple())* → is_end()` 的顺序驱动算子树。

3. **算子树形状由 Planner 决定，不由你决定**。默认连接方式是“连接算子作为右孩子”（`select * from A,B,C` 得到 `P → L2 → (A, L1 → (B, C))`）。所以 `NestedLoopJoinExecutor` 的左右孩子的记录长度可能差别很大。

4. **连接条件在 `fed_conds_` 里**：`Condition` 的 `lhs_col` 来自左子树、`rhs_col` 来自右子树；`is_rhs_val == true` 表示右侧是常量。判断一条连接记录是否匹配时，两侧的列偏移要分别按左右孩子的 `cols()` 取。

5. **比较定长字符串**：列是 `char(n)`，比较时要用 `std::string_view` 之类按 `\0` 截断（`Value::str_val` 与记录缓冲里的定长字段长度可能不同），否则 `char(8)` 与 `char(16)` 的等值判断会与嵌套循环连接不一致。

6. **归并连接的两难**：火山模型的孩子只能向前迭代。两侧都有一组相同连接键时，需要输出两组的笛卡尔积，因此要把“当前这一组”的记录先缓存下来，再逐对输出。

7. **索引维护的三条规则**（`InsertExecutor` 是标准答案）：
   - 删除：按 `(key, rid)` 精确删除，普通索引同 key 多条时不能删错；
   - 更新：新值与唯一索引冲突时抛 `DuplicateKeyError`，且冲突行必须完全保持原状（记录 + 所有索引项）；
   - 索引键由 `IndexMeta::make_key(record_data)` 生成，不要自己拼字节。

8. **`SORT` 与归并连接的开关**：`set enable_sortmerge = true;` 是服务端全局设置，调试时先关掉，用嵌套循环连接的结果做对照。

9. **`Context` 是唯一的事务入口**：`context_->transaction()` 拿事务、`context_->lock_manager()` / `log_manager()` 在 Lab 4 用。算子不直接持有 `TransactionManager`。

10. **测试建议**：`ctest --preset lab3 -R "sort_executor|merge_join" --output-on-failure` 验证两个单元测试，再跑 `src/test/query/query_unit_test.py basic_query_test7.sql` 验证 SQL 路径；失败日志在 `build/debug/test-logs`。
