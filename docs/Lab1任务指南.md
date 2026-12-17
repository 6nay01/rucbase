# RUCBase 仓库架构与 Lab1 任务指南

> 本文根据仓库当前源码梳理模块、文件与 Lab1 作业接口。若与课程当期讲义或评分要求不一致，以课程讲义、评分平台及源码接口契约为准。本文说明任务边界，不提供核心实验函数的可直接提交实现。

## 1. 整体架构

RUCBase 是数据库课程使用的教学型关系数据库。服务端接收 SQL，请求依次经过解析、语义分析、计划生成、执行器构造和算子执行；执行器经由系统管理、记录管理、索引管理访问数据页；缓冲池和磁盘管理负责页面缓存与持久化。事务、锁和日志为读写提供并发控制与恢复支持。

~~~mermaid
flowchart LR
    Client[rucbase_client] --> Net[src/net]
    Net --> Server[src/server + src/rmdb.cpp]
    Server --> Parser[src/parser]
    Parser --> Analyze[src/analyze]
    Analyze --> Optimizer[src/optimizer]
    Optimizer --> Portal[src/portal]
    Portal --> Execution[src/execution]
    Execution --> System[src/system]
    Execution --> Record[src/record]
    Execution --> Index[src/index]
    Record --> Buffer[src/storage: BufferPoolManager]
    Index --> Buffer
    Buffer --> Disk[src/storage: DiskManager]
    Execution -.事务接口.-> Txn[src/transaction]
    Execution -.日志接口.-> Recovery[src/recovery]
~~~

查询结果沿反向链路返回客户端。数据页访问顺序是：上层以文件描述符和页号构造 PageId；BufferPoolManager 命中则增加 pin 计数，未命中则取空闲帧或按 LRU 淘汰；脏 victim 由 DiskManager 写回，新页由 DiskManager 读入；使用结束后 unpin，计数归零的帧才可被替换器选择。记录模块再把数据页解释为页头、bitmap 和定长槽位。

## 2. 仓库文件和目录职责

以下覆盖维护中的源码、测试、文档和构建配置；构建产物、Git 元数据、依赖缓存不属于项目源文件。

### 根目录与构建

| 文件/目录 | 功能 |
| --- | --- |
| README.md | 仓库首页、项目简介和入口链接。 |
| AGENTS.md | 协作和课程学术诚信规则；要求 AI 辅导，不代写评分核心。 |
| LICENSE | 项目许可证。 |
| .gitmodules | Git 子模块定义。 |
| .gitignore | Git 忽略规则。 |
| .gitattributes | Git 文件属性。 |
| .editorconfig | 编辑器缩进、换行约定。 |
| .clang-format | C/C++ 格式化规则。 |
| .clang-tidy | 静态检查配置。 |
| CMakeLists.txt | 顶层构建配置、依赖、选项和子目录入口。 |
| CMakePresets.json | Debug、Release、Sanitizer、TSan、CTest 预设。 |
| cmake/Quality.cmake | 编译警告、质量选项和 Sanitizer 配置。 |
| .devcontainer/devcontainer.json | VS Code 容器开发环境配置。 |
| .github/workflows/ci.yml | CI 构建和测试工作流。 |
| .github/workflows/slsa-provenance.yml | 发布构建来源证明工作流。 |
| docker/Dockerfile | 容器镜像定义。 |
| docker/README.md | Docker 使用说明。 |
| rucbase_client/CMakeLists.txt | 课程客户端构建目标。 |
| rucbase_client/main.cpp | 交互式及命令行客户端入口。 |

### 文档

| 文件/目录 | 功能 |
| --- | --- |
| docs/README.md | 文档索引和实验入口。 |
| docs/RUCBase使用文档.md | 环境准备、编译、运行和测试。 |
| docs/RUCBase开发文档.md | 开发流程、模块和实现约定。 |
| docs/RUCBase通信协议.md | 客户端/服务端 wire 协议。 |
| docs/RUCBase项目结构.md | 高层模块关系和 SQL 执行链路。 |
| docs/RUCBase仓库架构与Lab1任务指南.md | 仓库文件职责索引、模块执行链路和 Lab1 函数级任务清单。 |
| docs/RUCBase-Lab1[存储管理].md | Lab1 存储管理实验要求和评分测试。 |
| docs/RUCBase-Lab2[索引管理].md | Lab2 B+ 树索引实验。 |
| docs/RUCBase-Lab3[查询执行].md | Lab3 查询执行实验。 |
| docs/RUCBase-Lab4[并发控制].md | Lab4 事务与并发实验。 |
| docs/pics/Lab1流程图.png 至 Lab4流程图.png | 四个实验流程图。 |
| docs/pics/B+树插入流程.png、B+树删除流程.png、B+树的结构.png | Lab2 B+ 树图示。 |
| docs/pics/RUCBase.png | 项目插图。 |

### 构建入口

| 文件 | 功能 |
| --- | --- |
| src/CMakeLists.txt | 组装 rucbase_core、rmdb，并加入测试子目录。 |
| src/rmdb.cpp | 数据库服务端入口。 |
| src/parser/CMakeLists.txt | 构建 SQL 解析器和词法分析器。 |
| src/net/CMakeLists.txt | 定义 wire 通信库。 |
| src/test/CMakeLists.txt | 注册 GoogleTest/pytest 测试及 CTest 标签。 |

### SQL 与服务层

| 文件 | 功能 |
| --- | --- |
| src/server/server.h、server.cpp | 服务端监听、请求处理和请求上下文衔接。 |
| src/net/wire.h、wire.cpp | 请求/响应 wire 格式编码与解码。 |
| src/net/client.h、client.cpp | C++ 客户端通信封装。 |
| src/parser/lex.l | Flex 词法规则，将 SQL 字符流转成 token。 |
| src/parser/yacc.y | Bison 文法及语法动作。 |
| src/parser/ast.h | SQL 抽象语法树节点。 |
| src/parser/expression.h | SQL 表达式和值类型。 |
| src/parser/parser.h、parser.cpp | 对外 SQL 解析接口和封装。 |
| src/parser/parser_internal.h | 解析器内部辅助声明。 |
| src/parser/README.md | parser 模块说明。 |
| src/analyze/analyzer.h、analyzer.cpp | AST 名称、类型及语义检查，生成分析查询对象。 |
| src/analyze/analyzed_query.h | 分析阶段输出类型。 |
| src/optimizer/plan.h | 查询计划节点类型。 |
| src/optimizer/optimizer.h | 优化器接口。 |
| src/optimizer/planner.h、planner.cpp | 分析查询转换成计划及规则入口。 |
| src/portal/portal.h、portal.cpp | SQL 语句分发和计划到执行器的构造。 |
| src/execution/execution_manager.h、execution_manager.cpp | 执行调度和结果管理。 |
| src/execution/executor_abstract.h | 执行器公共接口/基类。 |
| src/execution/executor_seq_scan.h | 顺序扫描执行器声明。 |
| src/execution/executor_index_scan.h | 索引扫描执行器声明。 |
| src/execution/executor_projection.h | 投影执行器声明。 |
| src/execution/executor_nestedloop_join.h | 嵌套循环连接执行器声明。 |
| src/execution/executor_merge_join.h | 归并连接执行器声明。 |
| src/execution/execution_sort.h | 排序执行器声明。 |
| src/execution/executor_insert.h | 插入执行器声明。 |
| src/execution/executor_delete.h | 删除执行器声明。 |
| src/execution/executor_update.h | 更新执行器声明。 |
| src/execution/.clang-tidy | execution 目录局部静态检查规则。 |

### 元数据、记录、索引和存储

| 文件 | 功能 |
| --- | --- |
| src/system/sm.h | 系统管理聚合入口。 |
| src/system/sm_defs.h | 数据库、表、索引元数据类型。 |
| src/system/sm_meta.h、sm_meta.cpp | 元数据序列化、反序列化和转换。 |
| src/system/sm_manager.h、sm_manager.cpp | 数据库、表、索引生命周期、DDL 和元数据管理。 |
| src/record/rm.h | 记录模块聚合入口。 |
| src/record/rm_defs.h | RID、记录文件头/页头及布局常量。 |
| src/record/bitmap.h | 记录槽占用状态 bitmap 位操作。 |
| src/record/rm_manager.h | 记录文件创建、打开、关闭、删除。 |
| src/record/rm_file_handle.h、rm_file_handle.cpp | 单记录文件的读、插、删、改和页面辅助逻辑。 |
| src/record/rm_scan.h、rm_scan.cpp | 按页号、槽号遍历记录。 |
| src/record/README.md | 记录页布局、生命周期和不变量。 |
| src/storage/page.h | Page 帧数据、页号、pin 计数和 dirty 状态。 |
| src/storage/disk_manager.h、disk_manager.cpp | 页面/日志 I/O、fd 映射、页号分配和文件操作。 |
| src/storage/buffer_pool_manager.h、buffer_pool_manager.cpp | Page 帧、页表、空闲帧、pin/unpin、刷盘和替换。 |
| src/storage/page_guard.h、page_guard.cpp | 框架提供的 Page RAII pin 管理，Lab1 不实现。 |
| src/replacer/replacer.h | 替换器抽象接口。 |
| src/replacer/lru_replacer.h、lru_replacer.cpp | LRU 策略及链表/哈希索引。 |
| src/index/index_types.h、index_types.cpp | 索引键、RID 比较和索引页类型。 |
| src/index/b_plus_tree.h、b_plus_tree.cpp | B+ 树接口及 Lab2 算法实现。 |
| src/index/index_manager.h、index_manager.cpp | 索引文件生命周期和索引操作管理。 |
| src/index/index_scan.h、index_scan.cpp | 索引扫描接口和迭代。 |
| src/index/README.md | 索引布局和 Lab2 范围。 |

### 事务、恢复和公共类型

| 文件 | 功能 |
| --- | --- |
| src/common/config.h | 页面大小、ID 和公共配置常量。 |
| src/common/defs.h | 公共 ID、RID 和扫描基础类型。 |
| src/common/errors.h | 项目错误/异常类型。 |
| src/common/common.h | 常用公共声明聚合。 |
| src/common/context.h、context.cpp | 执行上下文，承载事务、锁、日志等运行状态。 |
| src/common/banner.h | 终端启动横幅。 |
| src/common/wire_result.h | wire 结果类型。 |
| src/transaction/transaction.h | 事务对象和状态。 |
| src/transaction/txn_defs.h | 事务 ID、状态和并发控制定义。 |
| src/transaction/transaction_manager.h、transaction_manager.cpp | 事务开始、提交和回滚管理。 |
| src/transaction/concurrency/lock_manager.h、lock_manager.cpp | 锁请求、授予和释放。 |
| src/recovery/log_defs.h | 日志类型和布局。 |
| src/recovery/log_manager.h、log_manager.cpp | 日志追加、缓冲和刷写。 |
| src/recovery/log_recovery.h、log_recovery.cpp | 重启恢复框架。 |

## 3. 测试目录

测试由 src/test/CMakeLists.txt 注册。CMakePresets.json 的 lab1 预设按 CTest 标签筛选；具体评分以课程说明为准。

| 路径 | 覆盖内容 |
| --- | --- |
| src/test/storage/disk_manager_test.cpp | 文件操作、页面读写、页号分配。 |
| src/test/storage/lru_replacer_test.cpp | LRU 顺序、pin/unpin、混合操作和并发。 |
| src/test/storage/buffer_pool_manager_test.cpp | 缓存命中/缺页、脏页、淘汰、删除、刷盘和容量边界。 |
| src/test/storage/page_guard_test.cpp | 框架 PageGuard 生命周期。 |
| src/test/storage/record_manager_test.cpp | 记录文件和记录操作/扫描综合测试。 |
| src/test/record/rm_record_test.cpp | RmRecord 数据对象。 |
| src/test/record/rm_page_layout_test.cpp | 记录页头、bitmap、槽布局与容量。 |
| src/test/record/rm_page_guard_test.cpp | 框架 RmPageGuard 生命周期。 |
| src/test/index/ | B+ 树增删、重复键、并发、布局和索引管理。 |
| src/test/execution/ | 排序、归并连接和 mock executor 测试。 |
| src/test/parser/、src/test/query/ | SQL 解析、分析/计划；query_sql 保存 SQL 与预期结果。 |
| src/test/transaction/、src/test/concurrency/ | C++ 客户端、Python 驱动和 SQL 场景；输出文件保存期望结果。 |
| src/test/blackbox/ | pytest 夹具、查询/事务/并发套件和类型化断言。 |
| src/test/regress/ | 回归测试客户端和公共逻辑。 |
| src/test/net/、src/test/common/、src/test/system/ | wire、公共错误和元数据框架测试。 |
| src/test/typed_result.h、typed_result.cpp | 黑盒结果的类型化表示与断言辅助。 |
| src/test/run_blackbox.py | 黑盒测试辅助入口。 |
| src/test/.clang-tidy | 测试目录静态检查规则。 |

### 测试文件逐项索引

上一张表按职责概述测试目录；下面把常用测试源文件和数据夹具逐项列出，便于从失败目标反查文件。

| 文件 | 功能 |
| --- | --- |
| src/test/storage/disk_manager_test.cpp | DiskManager 文件创建/打开/关闭/删除、页号分配、读写测试。 |
| src/test/storage/lru_replacer_test.cpp | LRU 基本顺序、混合 pin/unpin、并发测试。 |
| src/test/storage/buffer_pool_manager_test.cpp | 缓冲池命中、脏页、替换、删除和刷盘测试。 |
| src/test/storage/page_guard_test.cpp | PageGuard 自动释放、移动等框架行为测试。 |
| src/test/storage/record_manager_test.cpp | RmFileHandle 与 RmScan 的综合评分测试。 |
| src/test/record/rm_record_test.cpp | RmRecord 拷贝、长度和数据所有权测试。 |
| src/test/record/rm_page_layout_test.cpp | 记录文件/数据页布局与容量约束测试。 |
| src/test/record/rm_page_guard_test.cpp | RmPageGuard 生命周期测试。 |
| src/test/index/b_plus_tree_insert_test.cpp | B+ 树插入、查找和结构不变量测试。 |
| src/test/index/b_plus_tree_delete_test.cpp | B+ 树删除、合并/再分配及结构不变量测试。 |
| src/test/index/b_plus_tree_duplicate_test.cpp | 重复 key 与唯一索引行为测试。 |
| src/test/index/b_plus_tree_concurrent_test.cpp | 并发索引操作测试。 |
| src/test/index/b_plus_tree_invariant_checker.h、.cpp | 多个 B+ 树测试共用的结构不变量检查器。 |
| src/test/index/index_layout_test.cpp | 索引页面布局测试。 |
| src/test/index/index_manager_test.cpp | 索引管理器文件和元数据行为测试。 |
| src/test/index/index_node_test.cpp | 已提供索引节点基础行为测试。 |
| src/test/execution/sort_test.cpp | Sort executor 排序语义测试。 |
| src/test/execution/merge_join_test.cpp | Merge join executor 测试。 |
| src/test/execution/mock_executor.h | 执行器单测使用的 mock child executor。 |
| src/test/parser/parser_test.cpp | SQL parser 文法解析测试。 |
| src/test/query/analyze_planner_test.cpp | 语义分析和查询计划测试。 |
| src/test/query/query_test.cpp | 回归/查询客户端测试驱动。 |
| src/test/query/query_unit_test.py | 查询单测脚本入口。 |
| src/test/query/query_test_basic.py | 基础查询脚本入口。 |
| src/test/query/query_sql/basic_query_test1.sql 至 basic_query_test7.sql | 七组基础查询 SQL 输入。 |
| src/test/query/query_sql/basic_query_answer1.txt 至 basic_query_answer7.txt | 上述 SQL 的文本期望输出。 |
| src/test/query/query_sql/basic_query_answer1.typed.jsonl 至 basic_query_answer7.typed.jsonl | 上述 SQL 的类型化期望结果，用于稳定比较字段类型和值。 |
| src/test/net/wire_test.cpp | wire 协议消息编码/解码测试。 |
| src/test/common/error_test.cpp | 公共错误和异常测试。 |
| src/test/system/sm_meta_test.cpp | 系统目录/元数据转换测试。 |
| src/test/typed_result.h、typed_result.cpp | 黑盒客户端使用的类型化 SQL 结果解析与比较。 |
| src/test/run_blackbox.py | pytest/C++ 客户端黑盒套件的公共启动辅助。 |
| src/test/blackbox/conftest.py | pytest 参数、临时数据库、服务进程和端口 fixture。 |
| src/test/blackbox/test_query.py | 查询套件与回归 SQL 套件入口。 |
| src/test/blackbox/test_transaction.py | 事务 SQL 场景的 pytest 包装。 |
| src/test/blackbox/test_concurrency.py | 并发 SQL 场景的 pytest 包装。 |
| src/test/blackbox/wire_assertions.py | wire 结果的公共断言函数。 |
| src/test/blackbox/test_wire_assertions.py | 公共 wire 断言的自身测试。 |
| src/test/transaction/transaction_test.cpp | 事务场景 C++ 客户端。 |
| src/test/transaction/transaction_test.py | 事务场景运行脚本。 |
| src/test/transaction/transaction_test_bonus.py | 事务扩展场景运行脚本。 |
| src/test/transaction/transaction_unit_test.py | 事务测试辅助/单测入口。 |
| src/test/transaction/transaction_ownership_test.cpp | 事务对象所有权框架测试。 |
| src/test/transaction/transaction_sql/commit_test.sql、abort_test.sql | 基础提交和回滚输入。 |
| src/test/transaction/transaction_sql/commit_index_test.sql、abort_index_test.sql | 索引事务扩展输入。 |
| src/test/transaction/transaction_sql/*_output.txt、*_output.typed.jsonl | 对应事务脚本的文本及类型化预期结果。 |
| src/test/concurrency/concurrency_test_main.cpp、concurrency_test.cpp、concurrency_test.h | 并发场景 C++ 客户端主体、用例定义和声明。 |
| src/test/concurrency/concurrency_test.py | 基础并发场景运行脚本。 |
| src/test/concurrency/concurrency_test_bonus.py | 并发扩展场景运行脚本。 |
| src/test/concurrency/concurrency_unit_test.py | 并发测试辅助/单测入口。 |
| src/test/concurrency/concurrency_sql/concurrency_test.sql | 基础并发工作负载。 |
| src/test/concurrency/concurrency_sql/concurrency_read_test.sql | 并发只读场景。 |
| src/test/concurrency/concurrency_sql/dirty_read_test.sql、dirty_write_test.sql | 脏读、脏写场景。 |
| src/test/concurrency/concurrency_sql/lost_update_test.sql | 丢失更新场景。 |
| src/test/concurrency/concurrency_sql/unrepeatable_read_test.sql、unrepeatable_read_test_hard.sql | 不可重复读及较难变体。 |
| src/test/concurrency/concurrency_sql/phantom_read_test_1.sql 至 phantom_read_test_4.sql | 四个幻读扩展场景。 |
| src/test/concurrency/concurrency_sql/*_output.txt、*_output.typed.jsonl | 并发 SQL 用例的文本及类型化预期结果。 |
| src/test/regress/regress_test_main.cpp、regress_test.cpp、regress_test.h | 回归客户端入口、回归逻辑及接口声明。 |

上表用文件名区间或通配模式描述内容完全同类的一组期望输出文件；每个编号的 SQL 输入和输出均在其所在目录中独立存在。

## 4. Lab1 总目标与边界

Lab1 建立“磁盘文件 → 页面缓冲池 → 定长记录”的存储基础。评分手册列出磁盘管理 10 分、LRU 替换 20 分、缓冲池管理 40 分、记录管理 30 分。当前 CMake 还把 PageGuard、记录类型和布局测试标记为 Lab1；它们验证框架支撑代码，不表示要重写这些类型。

### 框架已提供，不应重写

- src/storage/page.h 中的 Page 已提供。
- src/storage/page_guard.h 和 page_guard.cpp 已提供；源码明确要求 Lab1 不实现或改写 PageGuard。
- src/record/rm_file_handle.h 中的 RmPageHandle 是非拥有型页面视图，不负责 unpin。
- src/record/rm_manager.h 中的 RmManager 生命周期封装已提供。
- RmFileHandle 构造函数已实现文件头读取和起始页号设置。
- insert_record(const Rid&, const char*) 是恢复/回滚扩展，源码注明不属于 Lab1 评分接口。
- 按手册范围，不修改实验要求的公有函数声明。

## 5. Lab1 逐文件、逐函数清单

以下依据当前源码中的 Todo、占位返回值和空函数核对。签名以当前仓库头文件为准，例如记录缓冲参数是 const char*。本文只描述要求，不给出可直接提交的核心算法。

### 5.1 src/storage/disk_manager.cpp：磁盘文件和页面 I/O

声明在 src/storage/disk_manager.h。文件描述符由 path2fd_、fd2path_ 双向映射维护，页号由 fd2pageno_ 保存。

| 函数 | 当前状态 | 完成要求 |
| --- | --- | --- |
| DiskManager::write_page(int fd, page_id_t page_no, const char* offset, int num_bytes) | Todo 空缺 | 按页号定位偏移并写指定长度；支持小于 PAGE_SIZE 的页头访问；检查系统调用失败和短写，使用项目异常。 |
| DiskManager::read_page(int fd, page_id_t page_no, char* offset, int num_bytes) | Todo 空缺 | 按相同规则读指定长度；检查定位失败、读失败和短读；依据测试确认空文件/越界页契约。 |
| DiskManager::create_file(const std::string& path) | Todo 空缺 | 创建新文件；同路径重复创建必须报错；系统调用失败转为项目异常。 |
| DiskManager::destroy_file(const std::string& path) | Todo 空缺 | 仅删除存在且已关闭的文件；成功后路径消失；处理删除失败。 |
| DiskManager::open_file(const std::string& path) | Todo，当前返回 -1 | 只打开存在文件；避免同路径重复打开；更新双向映射并返回有效 fd。 |
| DiskManager::close_file(int fd) | Todo 空缺 | 只关闭打开列表内的 fd；成功后清理双向映射；无效或重复关闭按异常契约处理。 |

构造函数、allocate_page(int fd)（按文件递增分配）、is_file(path)、目录操作、文件大小和日志读写已有实现。deallocate_page 虽为空函数，但不属于手册列出的 Lab1 评分接口。

### 5.2 src/replacer/lru_replacer.cpp：LRU 可淘汰帧集合

lru_replacer.h 定义链表顺序和帧到链表迭代器的哈希表；latch_ 用于并发保护。

| 函数 | 当前状态 | 完成要求 |
| --- | --- | --- |
| bool LRUReplacer::victim(frame_id_t* frame_id) | Todo，当前无条件返回 true | 有候选时移除最久未 unpin 的帧并写出编号，返回 true；集合空时返回 false；链表和哈希表保持一致。 |
| void LRUReplacer::pin(frame_id_t frame_id) | Todo 空缺 | 从可淘汰集合移除该帧；帧不存在时不改变状态；两种索引一致。 |
| void LRUReplacer::unpin(frame_id_t frame_id) | Todo 空缺 | 把帧加入最近 unpin 端；重复 unpin 不产生重复条目；并发安全。 |

构造、析构、Size() 已实现。测试关注空集合、替换顺序、重复操作和并发行为。

### 5.3 src/storage/buffer_pool_manager.cpp：页面帧生命周期

成员定义在 buffer_pool_manager.h。构造函数已分配 Page 数组、LRU 替换器，并把全部帧加入 free_list_。page_table_ 保存 PageId(fd,page_no) 到 frame id 的映射。

| 函数 | 当前状态 | 完成要求 |
| --- | --- | --- |
| bool BufferPoolManager::find_victim_page(frame_id_t* frame_id) | Todo，当前总返回 false | 优先从 free_list_ 取空闲帧，否则向替换器取 victim；都没有时失败；帧不能同时在空闲表和可淘汰集合。 |
| void BufferPoolManager::update_page(Page* page, PageId new_page_id, frame_id_t new_frame_id) | Todo 空缺 | 覆盖帧前按旧身份写回脏页；移除旧页表键；重置数据/元数据并绑定新身份；不可用新 PageId 写旧脏页。 |
| Page* BufferPoolManager::fetch_page(PageId page_id) | Todo，当前总返回 nullptr | 命中时 pin 并从 LRU 移除；缺页时取帧、处理脏 victim、读取磁盘页、登记映射和 pin 状态；无帧时返回 nullptr。 |
| Page* BufferPoolManager::new_page(PageId* page_id) | 当前总返回 nullptr | 取可用帧并处理旧页；由 DiskManager 分配新页号；清空帧、设置 PageId 和初始 pin/dirty 状态；写出 PageId 并返回。无帧时返回 nullptr。 |
| bool BufferPoolManager::unpin_page(PageId page_id, bool is_dirty) | Todo，当前固定返回 true | 页不存在或 pin 已为零时失败；否则减一次计数、累计 dirty；计数降为零时加入 LRU。 |
| bool BufferPoolManager::flush_page(PageId page_id) | Todo，当前固定返回 true | 页不在缓冲池时返回 false；无论脏与否、是否 pin 都按接口写回；写回后清除 dirty。 |
| void BufferPoolManager::flush_all_pages(int fd) | 空函数 | 遍历该 fd 的缓冲页并写回。头文件把关闭文件前移除页面交给框架 discard_file_pages，不要混淆刷盘和移除。 |
| bool BufferPoolManager::delete_page(PageId page_id) | 当前固定返回 true | 页不存在按接口视为成功；已 pin 页不能删除；可删页按手册写回目标页，再从页表/替换器移除、重置帧并回收进 free_list_。 |

fetch_page 和 new_page 共用取帧与替换逻辑；覆盖身份/数据前必须先处理脏页。PageGuard、discard_file_pages 和 get_pin_snapshot 是框架功能，不是学生要新增的算法。

### 5.4 src/record/rm_file_handle.cpp：定长记录操作

RmPageHandle 按 Page 公共头、RmPageHdr、bitmap、固定长度 slots 的顺序解释页面。每次页面访问必须与 unpin 配对；修改后需传 dirty。

| 函数 | 当前状态 | 完成要求 |
| --- | --- | --- |
| std::unique_ptr<RmRecord> RmFileHandle::get_record(const Rid& rid, Context* context) const | Todo，当前返回 nullptr | 验证页/槽合法且 bitmap 表示占用；复制固定长度数据到独立 RmRecord；释放 pin，不能返回缓冲池内部裸指针。 |
| Rid RmFileHandle::insert_record(const char* buf, Context* context) | Todo，当前返回无效 RID | 取未满页、找空槽、复制 record_size 字节并更新 bitmap/记录计数；插满时更新空闲页链；返回实际页槽 RID；标脏并 unpin。 |
| void RmFileHandle::delete_record(const Rid& rid, Context* context) | Todo 空缺 | 验证记录并清 bitmap、更新计数；页从满变非满时调用 release_page_handle；标脏并 unpin。 |
| void RmFileHandle::update_record(const Rid& rid, const char* buf, Context* context) | Todo 空缺 | 确认记录存在，覆盖固定长度槽；记录数和 bitmap 不变；标脏并 unpin。 |
| RmPageHandle RmFileHandle::fetch_page_handle(int page_no) const | Todo，当前空 Page | 验证数据页号并从缓冲池取页，构造有效视图；取页失败按接口错误契约处理。 |
| RmPageHandle RmFileHandle::create_new_page_handle() | Todo，当前空 Page | 从缓冲池创建新页，初始化页头、bitmap、空闲链元数据，更新文件头页数和空闲页入口；返回仍 pinned 的视图。 |
| RmPageHandle RmFileHandle::create_page_handle() | Todo，当前空 Page | 有空闲页则获取链表首项，否则创建新页；返回能容纳记录且仍 pinned 的页面。 |
| void RmFileHandle::release_page_handle(RmPageHandle& page_handle) | Todo 空缺 | 满页变非满页时更新页头 next_free_page_no 和文件头 first_free_page_no；避免重复入链或链断裂。 |

构造函数已读入文件头并设置后续页号。insert_record(const Rid&, const char*) 是恢复/回滚扩展，不计入 Lab1。辅助函数不一定被测试单独调用，但公有记录操作依赖它们。

### 5.5 src/record/rm_scan.cpp：记录扫描器

| 函数 | 当前状态 | 完成要求 |
| --- | --- | --- |
| RmScan::RmScan(const RmFileHandle* file_handle) | Todo 空缺 | 保存文件句柄并把 RID 设为首条有效记录；空表或全空页直接进入结束状态。 |
| void RmScan::next() | Todo 空缺 | 从当前 RID 后找 bitmap 置位槽；当前页无记录时继续下一页；跳过空槽、空页和已删除记录。 |
| bool RmScan::is_end() const | Todo，当前固定 false | 用一致结束哨兵判断末尾；空表、末页末槽之后都能终止。 |

rid() 已实现。检查首条恰为末条、空文件、全空页、末尾后再次 next 等情况，避免访问越界页。

## 6. 测试与验收

| 任务 | 主要测试文件 | 手册分值 |
| --- | --- | ---: |
| 磁盘管理 | src/test/storage/disk_manager_test.cpp | 10 |
| LRU 替换器 | src/test/storage/lru_replacer_test.cpp | 20 |
| 缓冲池管理 | src/test/storage/buffer_pool_manager_test.cpp | 40 |
| 记录管理和扫描 | src/test/storage/record_manager_test.cpp | 30 |

当前 CMake 还把 page_guard_test.cpp、rm_record_test.cpp、rm_page_layout_test.cpp、rm_page_guard_test.cpp 标为 Lab1，用于框架类型和布局回归；是否计分以课程说明为准。

~~~bash
cmake --preset debug
cmake --build --preset debug --target lab1_disk_manager_test -j 4
./build/debug/bin/lab1_disk_manager_test
cmake --build --preset debug --target lab1_lru_replacer_test -j 4
./build/debug/bin/lab1_lru_replacer_test
cmake --build --preset debug --target lab1_buffer_pool_manager_test -j 4
./build/debug/bin/lab1_buffer_pool_manager_test
cmake --build --preset debug --target lab1_record_manager_test -j 4
./build/debug/bin/lab1_record_manager_test
ctest --preset lab1 --output-on-failure
~~~

### 边界情况核对

- DiskManager：重复 create/open、关闭无效 fd、删除仍打开文件、跨页 I/O、部分页 I/O、系统调用失败或短读写。
- LRU：空集合 victim、重复 unpin、pin 不存在帧、victim 后再 unpin、并发操作不丢帧且无重复帧。
- BufferPool：容量为 1、所有帧 pinned 后取帧失败、脏页淘汰、重复 fetch 的 pin 计数、重复 unpin 不下溢、flush clean page、删除 pinned page。
- Record：文件头页/首数据页边界、最后槽位、页满再删、槽位复用、非法 RID、update 不改记录数、跨页扫描、空表和全空页扫描。
- 页面所有权：fetch/new 后最终 unpin；修改时标 dirty；失败路径释放已取得的页面。

## 7. 建议阅读顺序

1. 阅读 Lab1 手册、src/storage/page.h、src/record/rm_defs.h 和 src/record/README.md，确认页面与记录布局。
2. 先看头文件接口，再完成磁盘访问层并运行单测。
3. 对照 LRU 测试追踪 unpin、pin、victim 顺序。
4. 顺着 find_victim_page → update_page → fetch/new/unpin/flush/delete 检查缓冲池状态转换。
5. 阅读 RmPageHandle、bitmap 和记录测试，再看记录文件操作与扫描。
6. 每层完成后跑对应测试；失败时先构造最小复现，检查 PageId、pin_count、dirty、bitmap 和空闲页链不变量。

## 8. 配套资料

- [项目结构概览](RUCBase项目结构.md)
- [Lab1 实验说明](RUCBase-Lab1[存储管理].md)
- [编译与测试文档](RUCBase使用文档.md)
- [记录页布局与不变量](../src/record/README.md)
- [索引模块说明](../src/index/README.md)
- [通信协议说明](RUCBase通信协议.md)

