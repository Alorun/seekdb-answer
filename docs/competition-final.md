# 决赛项目记录

项目基于 seekdb 的 `2026-competition-final` 分支，基线提交为 `93a86f57d5cafb1ac30297d9c17b446fb0bc2ec1`。项目处理文件导入、图文派生、混合召回以及持续更新时的查询一致性。提交用的真实对话位于 `agent/conversation.json`。

## 数据流与正确性

| 阶段 | 实现路径 | 行为约束 |
| --- | --- | --- |
| 导入 | File SQL 的 `read_csv`、`read_json` 和 `read_parquet`，结合 `INSERT … SELECT` | 在同一条 DML 中写入业务列。导入回滚或批次主键冲突时保持原有行集。 |
| 图文派生 | `VECTOR` AI 列通过 `AI_EMBED` 处理带类型的文本与图片 URI，图片输入包含 revision | 空输入保持空向量。源列修改使对应派生值失效，业务行和任务一起提交或回滚。 |
| 异步发布 | `src/observer/omt/ob_ai_service.cpp` | 按任务组请求模型，写回时校验业务行的请求、待处理状态、AI 列定义及任务租约。写回和租约清理在同一事务内。 |
| 多路检索 | 两个 HNSW 向量索引、全文索引和按路计算的 RRF | 文搜文、文搜图、图搜图和全文各自生成候选。根据身份、标签和时间范围过滤，使用 `Σ w/(60 + rank)` 融合，最终按分数降序与文档 ID 升序决定名次。 |
| 快照读取 | 查询连接以 REPEATABLE READ 启动事务，并先读一条业务行以建立快照 | 召回、业务版本校验与可见性复核使用同一快照。未提交、回滚和已删除记录遵循事务可见性规则。 |
| 重启 | 持久化 AI 任务和租约期限 | 重启后可扫描已提交的待处理任务，到期的运行中租约可被重新领取。写回仍经请求及租约校验。 |

SQL 示例和预期结果位于 [multimodal_search mysqltest](../tools/deploy/mysql_test/test_suite/multimodal_search/README.md)。性能测试的 SQL 映射见 [数据库适配器](../tests/performance/multimodal_search/database_adapter.py)。

固定负载同时覆盖主键范围、租户隔离、公开和私有 ACL、标签合取、时间半开区间以及短列表召回。写请求可能先变更业务代次，再等派生向量和索引都能被读取。模型仍在处理旧输入时提交新代次，旧响应只能被丢弃。数据库在事务内完成基础行更新和索引维护，并在同一个事务内删除已发布任务的租约记录。发布前对持久化的 AI 列定义加锁，避免 ALTER 已提交新定义而业务行尚在回填时接收旧定义的结果。

## 复现评测

从仓库根目录运行，确保 Bazel 构建产物为 `build/bin/src/observer/seekdb`，以及 2881、19129、19130、18080 端口空闲。

```bash
./build.py init
./build.py build seekdb

python3 -m venv /tmp/seekdb-mm-venv
/tmp/seekdb-mm-venv/bin/python -m pip install PyMySQL PyYAML

/tmp/seekdb-mm-venv/bin/python tools/deploy/mysqltest.py run \
  --suite multimodal_search \
  --base-dir "$PWD/build/mm-mysqltest-instance" \
  --work-dir "$PWD/build/mm-mysqltest-results" --port 2881

/tmp/seekdb-mm-venv/bin/python \
  tests/performance/multimodal_search/run_throughput_stack.py
```

从 `build/mm-mysqltest-results/seekdb_result.json` 检查 8 项结果，从性能驱动输出目录的 `benchmark/summary.json` 检查 `performance_passed`、两轮 `query_qps`、各自 P99 和更新向量就绪 P99。两轮使用同一份固定输入进行基线和改动对照，包括质量检查点里的召回、排名、可见性、写入和资源采样。

公开仓库的数据集标记为 `development-only`，以 4 维向量验证通路。默认性能驱动使用 32 个闭环查询工作线程。本机是 Ryzen 7 5800H，8 核 16 线程，约 13 GiB 可见内存。用户补充的正式评测机规格是 24 核、48 GiB。本机吞吐和延迟用于验证和同机对照。

## 构建与固定输入

- Flex 与 Bison 使用 Bazel 显式声明的同一个 GNU M4。Linux 生成动作即使从空环境启动，也能定位所需工具。
- 三份固定 CSV 使用 CRLF 分隔记录，引用字段内部有 LF。按清单 SHA-256 恢复这三份文件的字节，并用 Git 属性保持原始换行。清单、写入请求里的哈希、质量阈值和压测驱动均沿用赛题版本。
- 本机用 `--config=line_tables_only --disk_cache=` 编译，保留默认 `-O2`。Ubuntu 24.04 的运行环境通过 `LD_LIBRARY_PATH="$PWD/deps/3rd/usr/local/oceanbase/deps/devel/lib"` 加载 SDK 自带的 `libaio.so.1`。
- 吞吐对照使用同一启动配置 `log_disk_size=2G`、`syslog_level=WARN` 和默认的 8 个 AI worker。mysqltest 用 `--parameter` 传入设置，性能驱动用 `--binary` 指向只设置启动参数再 `exec` 原二进制的脚本。使用原始的 Python 驱动、适配器和数据校验。

在这台机器上复现性能对照，先导出动态库目录，再使用已有驱动的 `--binary` 参数。

```bash
export LD_LIBRARY_PATH="$PWD/deps/3rd/usr/local/oceanbase/deps/devel/lib"
export SEEKDB_MM_BINARY="$PWD/build/bin/src/observer/seekdb"
cat >/tmp/seekdb-mm-local-binary <<'SH'
#!/bin/sh
exec "$SEEKDB_MM_BINARY" --log-level WARN --parameter syslog_level=WARN \
  --parameter log_disk_size=2G "$@"
SH
chmod +x /tmp/seekdb-mm-local-binary
/tmp/seekdb-mm-venv/bin/python tests/performance/multimodal_search/run_throughput_stack.py \
  --binary /tmp/seekdb-mm-local-binary
```

## 功能修复

| 基线发现 | 实现 |
| --- | --- |
| `COPY (SELECT … UNION ALL …)` 的 CSV 缺少表头 | 在普通查询、集合查询和 UNION 转 VALUES 都完成投影后，统一从最终投影获取列名。 |
| JSONL 推断或扫描遇到嵌套值时中止 | 将数组和对象序列化为合法 JSON 文本，通过 SQL 的现有转换写入原生 JSON 列。 |
| `AI_EMBED` 拒绝 SQL NULL 和 JSON | 接受 SQL JSON 文本和图片对象，保留完整对象和 `image_revision`，在 OpenAI 兼容端点中按对象发送。普通字符串调用继续按字符串发送。批量结果按实际发送的行号映射回原位置，空输入跳过 HTTP 请求。 |
| 异步 AI 列拒绝 `NULLIF`，并把缺失结果当成模型失败 | 将确定性的 `NULLIF` 纳入 DDL 递归校验。异步任务可以将 SQL NULL 发布为正常完成，在同一事务内处理状态和租约。 |
| 无变化的 UPDATE 也使向量失效 | 保存可能受影响的旧列作为默认投影。执行时按行比较实际依赖值和主键，只有真实变更或指定回填才生成任务。发布任务依据事务实际写入的新请求 ID。 |
| 事务中的 ANN 仍返回已清空的旧 AI 向量 | 覆写运行时 AI 值后清除依赖表达式的求值缓存。基础行和向量索引维护使用同一个更新后的向量值。 |
| 重启后已持久化的待处理任务可见，但 worker 可能等到约 60 秒的定时扫描 | 数据和元数据恢复就绪后主动唤醒 AI worker。定时补扫和原 300 秒运行中租约继续生效。 |

## 性能对照

按功能修复版、第一轮优化、候选缓存版的顺序测试。原始提交在功能测评中复现了无效向量、CSV 表头和 AI_EMBED 类型错误，性能适配器也因 `NULLIF` 触发的 DDL 返回 1235 而无法开始计分。功能修复版作为可完整复现的吞吐基线。

| 本机版本 | 静态 QPS | 更新 QPS | 合计 | 静态查询 P99 (ms) | 更新查询 P99 (ms) | 更新就绪 P99 (ms) | 静态、更新准备 (s) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 功能修复版 | 56.75 | 47.05 | 103.80 | 995.86 | 1290.52 | 847.17 | 22.23 / 43.39 |
| 第一轮优化 | 55.05 | 46.25 | 101.30 | 1016.91 | 1272.55 | 1155.01 | 15.24 / 25.91 |
| 候选缓存版 | 57.35 | 47.95 | 105.30 | 1008.96 | 1262.96 | 1004.00 | 14.84 / 24.29 |
| 最终版首测 | 54.60 | 45.55 | 100.15 | 1128.81 | 1327.07 | 1057.76 | 15.28 / 23.25 |
| 最终版复测 | 57.75 | 51.55 | 109.30 | 1061.77 | 1352.10 | 952.83 | 14.88 / 22.94 |

每次运行的 6 个质量检查点均通过，最差分桶 Recall@10 与 nDCG@10 均为 1.00。每个持续更新窗口提交 10/10 次写入，查询错误和并发可见性审计违规均为 0。最终二进制的两次运行得到 100.15 和 109.30 QPS，吞吐增益尚不稳定。相比功能修复版，最终版两次静态准备都缩短了约三成，更新准备缩短了约四成半。最终版两次更新就绪 P99 都高于功能修复版。

- AI worker 按待处理、待重试和租约到期三类状态分别探测其调度索引，只对最多三条候选做最终排序。发布完成后按租约批量清理同组任务，保持每个已写回任务都由本租约拥有的检查。成功组继续处理就绪任务，失败仍按已有退避路径等待。
- HNSW 预过滤对小候选集使用 64 项内联空间，较大的候选集按需增长至既有上限。保留候选上限、位图切换和精确回退，精确排名的内部 VID 保持 64 位。
- 原生 JSON 针对标量和扁平数组避免构建临时遍历结构。SQL 对短常量字符串候选在执行上下文中保留一个已解析值，以实际参数内容匹配。嵌套 JSON 使用带深度和循环检测的完整遍历。

在 Rust 1.100.0 优化构建下，对已解码的二进制 JSON 做 7 次交替测量。原生比较中，标签匹配和未匹配的中位耗时分别由 611.12、624.89 ns 降到 334.65、337.62 ns。本机各轮对照使用默认的 8 个 AI worker。

## 首轮提交的验收证据

二进制 `build/bin/src/observer/seekdb` 的 SHA-256 为 `0d139e82e7b83f56888ae36394845b9d865425274c0dcb4c8cff26fc0c440b38`。

| 检查 | 结果 | 本机产物 |
| --- | --- | --- |
| 官方 `multimodal_search` | 8/8 通过 | `build/mm-mysqltest-final-results/seekdb_result.json` |
| 额外 mysqltest | AI 列 DDL、DML、重试、worker、向量维护，两个快照用例及 File SQL 共 8/8 通过 | `build/mm-mysqltest-final-regression-results/seekdb_result.json` |
| 官方性能驱动 | 两次运行的两个场景均通过。最差分桶 Recall@10 和 nDCG@10 均为 1.00。首测 2,919 次、复测 3,102 次可见性审计共 0 次违规。 | `/tmp/mm-stack-mesiw_jv/benchmark/summary.json` 和 `/tmp/mm-stack-uxee98wo/benchmark/summary.json` |
| 原生 JSON | Bazel `//rust/json:test` 通过 121/121 | `build/testlogs/rust/json/test/test.log` |
| 预过滤边界 | 复合主键表和堆表共 22 项，覆盖 0、64、65、16,384、20,000、20,001 等候选数。实际 ANN TopK 与 SQL 精确结果一致。 | `/tmp/seekdb-mm-hnsw-final.jsonl` |
| SQL 参数、缺失输入 | 同一预编译语句切换不同的 JSON 参数，结果正确。异步缺失图片任务正常退出队列，向量为 SQL NULL，Mock 收到 0 个请求。 | `/tmp/seekdb-mm-final-extra.log` |
| 崩溃恢复 | 实际 SIGKILL 并重启。同一请求在 300 秒租约自然到期后以新租约重新领取，向量恢复且是 HNSW 最近邻。迟到的旧代响应未覆盖新值，任务最终清空。 | `/tmp/seekdb-ai-restart-result-f07147_4/evidence.jsonl` |

64 位 VID 修改在定义与使用处核对了类型。边界探针通过普通 SQL 生成数据，内部 VID 未达到 32 位整数上限。

启动唤醒改动前，SQL 被探测到就绪后约 58.75 秒才读到待处理向量。最终版本两次探测之间相隔 47 ms。运行中任务的两次模型请求相隔 300.039 秒，保留了租约期限与请求版本校验。恢复实验使用隔离实例、单 worker 和本机 Mock。

## 全文点查与 AI 发布的追加优化

以首轮本地提交 `819b46a93ebcadd15809d6ad869ecf4773e5a619` 的二进制为基线。负载中的一个联合查询计划累计使用 12.53 秒 CPU，两类单向量计划合计 9.88 秒。联合查询在主表候选集上用全文倒排索引点查并取分。实验中强制从全文索引先召回，96 对查询的候选、分数和可见性结果一致，但中位耗时从 8.90 ms 升至 15.34 ms。保留原有计划选择。

- 全文倒排扫描以一个检索词和一批文档 ID 构造点查范围。提前预留范围空间，每批一次性分配行键对象，并由同一迭代器 arena 持有共享的词元字节。词元排序规则、文档 ID、范围顺序、分组号、聚合统计和快照均按原语义执行。[全文倒排扫描实现](../src/sql/das/iter/ob_das_text_retrieval_iter.cpp)
- AI 任务发布按任务组的主键批量执行定义行锁查询。逐列核对返回的定义版本，已失效或已删除的定义退出发布集合。同一事务继续校验业务行请求、待处理状态和租约归属。[AI 任务发布实现](../src/observer/omt/ob_ai_service.cpp)

只启用全文改动，直接连接同一份固定数据上的数据库，执行适配器生成的原生 SQL。每次重启后预热 1 轮，再执行 4 轮，每轮 128 条固定查询。按基线、改动、改动、基线顺序执行。四次运行的 128 个完整结果哈希一致。

| 查询路径 | 基线两次中位耗时 | 全文改动两次中位耗时 |
| --- | ---: | ---: |
| 图文联合 | 8.80 / 8.52 ms | 8.16 / 8.36 ms |
| 单向量 | 2.38 / 2.29 ms | 2.29 / 2.29 ms |

图文联合查询的两次中位数均值下降 4.6%。该实验反映 SQL 执行路径的同机差异，整栈分数还受并发调度、HTTP 适配器和更新负载影响。完整对照记录在 `/tmp/seekdb-mm-perf-next/paired-direct.log`。

在同一实例数据上，用单 worker 和本地 Mock 交替运行两次基线、两次改动版。每次按单列及八列两种任务组各检查 70 次更新，其中后 60 次计时。每次轮询中整组结果要么待处理，要么全部为预期的新值。每次测试结束时任务表清空。

| AI 列数 | 基线两次就绪中位耗时 | 改动版两次就绪中位耗时 |
| --- | ---: | ---: |
| 1 | 7.08 / 7.26 ms | 5.67 / 6.28 ms |
| 8 | 11.23 / 13.41 ms | 11.50 / 11.93 ms |

八列任务组的定义锁 SQL 每组由 8 条合为 1 条。计划统计在对应 70 个任务组内分别增加约 560 和 71 次定义锁查询。八列组的端到端耗时仍有波动。原始记录在 `/tmp/seekdb-mm-perf-next/grouped-update.log`。

### 官方本地负载

四次运行均通过静态和持续更新门槛。每次的 6 个质量检查点全部通过，最差分桶 Recall@10 与 nDCG@10 均为 1.00。各更新窗口的写入均提交 10/10 次，查询错误为 0。改动版两次共执行 5,777 次可见性审计，违规为 0。

| 同机运行 | 静态 QPS | 更新 QPS | 总 QPS | 静态 / 更新查询 P99 | 更新就绪 P99 | 结果文件 |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| 基线首测 | 57.55 | 54.15 | 111.70 | 1,199 / 1,090 ms | 1,065 ms | `/tmp/mm-stack-ti1d0918/benchmark/summary.json` |
| 改动首测 | 55.60 | 46.15 | 101.75 | 1,088 / 1,230 ms | 997 ms | `/tmp/mm-stack-6g3hkvmb/benchmark/summary.json` |
| 基线复测 | 48.65 | 46.85 | 95.50 | 1,112 / 1,196 ms | 946 ms | `/tmp/mm-stack-a9fza2ya/benchmark/summary.json` |
| 改动复测 | 50.00 | 45.50 | 95.50 | 1,102 / 1,214 ms | 958 ms | `/tmp/mm-stack-lwotfvpl/benchmark/summary.json` |

改动版有可复测的全文路径收益，整栈总吞吐尚未显示稳定提升。改动版二进制的 SHA-256 为 `c64b44f2c6d27b51f8f1c7895d17f0787d89075e7b8305c93a8e8a2addc9522c`。评测数据、驱动、适配器及质量阈值沿用首轮提交。

| 同一二进制的功能回归 | 通过结果 | 本机产物 |
| --- | --- | --- |
| 官方 `multimodal_search` | 8/8 | `build/mm-mysqltest-perf-next-results/seekdb_result.json` |
| 全文索引 `fts_index` | 15/15 | `build/mm-mysqltest-perf-next-fts-results/seekdb_result.json` |
| AI 列、向量快照和 File SQL | 8/8 | `build/mm-mysqltest-perf-next-regression-results/seekdb_result.json` |
| HNSW 预过滤边界、预编译 JSON、异步空输入 | 22 个 HNSW 检查均与精确 TopK 一致。JSON 参数切换和缺失图片任务排空均通过。 | `/tmp/seekdb-mm-perf-next/hnsw.jsonl` 和 `/tmp/seekdb-mm-perf-next/extra-probes.log` |
| 原生 Rust JSON | 121/121 | `build/testlogs/rust/json/test/test.log` |
| SIGKILL 和租约恢复 | 从同一数据目录重启后恢复待处理任务。运行中任务的两次模型请求间隔 300.040 秒，按相同请求 ID 和不同租约恢复。旧代响应未覆盖新值，HNSW 返回恢复的向量，任务表最终清空。 | `/tmp/seekdb-ai-restart-result-dfkx6iil/evidence.jsonl` |

### 存储环境与用量

用户补充的官方环境为 24 核、48 GiB，ext4 位于 200 GB 阿里云 NVMe 云盘，报告带宽 180 MB/s。本机同样使用 ext4，设备为本地 NVMe。沿用官方适配器在每个负载窗口内记录的进程树 I/O 字节计数。改动版两次运行的各采样间隔内，读带宽最高约 0.009 MB/s，写带宽最高约 0.15 MB/s。

改动版从进程启动到首次完成静态导入、派生和建索引，累计写约 65 MB。从静态准备完成到持续更新准备完成的计数差约为 38 MB，计入其间的静态查询窗口与检查点。本地公开数据的计数反映进程树的读写量。官方数据规模下的持续写入量、随机 I/O 和提交时延仍需在评测环境实测。原始计数在各结果目录的 `static-1` 与 `update-1` 下，`reset.json` 记录准备完成时的累计量，各 `window-*/resources.json` 记录负载窗口内采样值。

## 主键范围内的精确向量 TopN

以上一轮提交 `db4d38d43fca0914df3fa69680c1542f57d19697` 为基线。基线的 HNSW 预过滤先读带权限和业务条件的主键范围，再映射向量 ID、计算距离并回表。范围足够小时，直接读同一快照中的向量并维护 TopN 可以减少中间访问。pgvector 用过滤列索引缩小精确搜索范围，Qdrant 按过滤后的基数选择精确扫描或图搜索。这里沿用 seekdb 的 SQL 范围估算和现有 TopN 算子。[pgvector 过滤策略](https://github.com/pgvector/pgvector#filtering) · [Qdrant 查询规划](https://github.com/qdrant/landing_page/blob/master/qdrant-landing/content/documentation/search/search.md#query-planning)

诊断时用同一条适配器 SQL 对比现有向量计划、CTE 内联提示和显式精确排序。内联提示未改变计划。精确排序在固定数据上保持了全部结果，联合查询中位耗时由 7.99 降至 4.12 ms。这组实验用于定位执行路径，官方测评依然执行原始 SQL。

- 优化器在无显式索引提示、已匹配普通 HNSW 且选择预过滤、只有一个主表访问路径时考虑精确 TopN。适用于升序 L2 或余弦距离、静态查询向量和可估算的主键范围。预算为最多估算 4,096 条物理记录和 128 KiB 向量数据，向量维度从列定义取得。大范围、显式索引提示、特殊查询参数和其他索引类型沿用向量索引访问路径。[优化器实现](../src/sql/optimizer/ob_join_order.cpp)
- 普通范围扫描遵循事务快照与原有过滤条件。TopN 前排除 NULL 向量和未定义的距离，保留对余弦零向量的预过滤语义。执行时在扫描前检查查询向量类型和维度，空范围也会返回与基线一致的参数错误。对外的 `VECTOR_DIMS` 仍接受一个参数。[向量表达式实现](../src/sql/engine/expr/ob_expr_vector.cpp)
- 普通范围的精确计划将主键边界和 LIMIT 参数绑定到已有计划缓存约束。交替查询小范围与 6,500 行范围时，两种绑定各命中自己的计划两次。显式索引提示和无过滤查询也验证了向量索引路径。边界对照覆盖 NULL、余弦零向量、L2、错误维度、非法输入、空范围、`LIMIT 0` 及两连接的 REPEATABLE READ 更新可见性。证据在 `/tmp/seekdb-mm-breakthrough/final-limit-check.log` 和 `/tmp/seekdb-mm-breakthrough/edge-final.log`。

同数据、同一主机交替运行基线、候选、候选、基线。每次先预热一轮，再执行四轮 128 条固定 SQL，核对每条查询完整结果的哈希。四次结果吻合。

| 查询类型 | 基线两次中位耗时 | 候选两次中位耗时 | 两次中位数均值降幅 |
| --- | ---: | ---: | ---: |
| 单向量 | 2.173 / 2.218 ms | 1.189 / 1.171 ms | 46.3% |
| 图文联合 | 8.168 / 8.286 ms | 4.081 / 4.006 ms | 50.9% |

最终版四组结果位于 `/tmp/seekdb-mm-breakthrough/final-limit-paired-direct.log`。这一测量直接连接数据库，整栈测评另外包含 HTTP 适配器、连接建立、审计与写入确认。

8 个独立客户端连接各自预热 128 条查询，再执行两遍相同 SQL。每条查询调用适配器原有的读取快照逻辑，核对全部候选的合法性并回滚读事务。每次执行 2,048 条查询，四次按相同顺序交替复跑。

| 8 连接原生 SQL | 基线首测 | 候选首测 | 候选复测 | 基线复测 |
| --- | ---: | ---: | ---: | ---: |
| 查询/秒 | 950.66 | 1,383.77 | 1,424.13 | 853.54 |
| 查询 P99 | 36.10 ms | 32.20 ms | 34.05 ms | 41.59 ms |

最终版两次的平均吞吐由 902.10 提升到 1,403.95 查询/秒，增幅为 55.6%。每次读取均通过可见性检查。原始记录在 `/tmp/seekdb-mm-breakthrough/final-limit-concurrent.log`。

### 本地功能回归

完整补充套件使用 SHA-256 为 `364c1eb21dcd31f6a8bf396f54b9c978a1b4c549ea48d37333aa28dee342075a` 的第一版候选二进制。新增 mysqltest 发现了 `LIMIT 0` 与正数 LIMIT 共用计划时的参数校验差异。最终版限制精确路径使用正数 LIMIT，并把值纳入计划缓存约束。新增用例的期望输出从基线生成，最终版跑正式比较通过。[新增 mysqltest](../tools/deploy/mysql_test/test_suite/vector_index/t/vector_index_exact_range.test)

| 检查 | 结果 | 本机产物 |
| --- | --- | --- |
| 官方 `multimodal_search` | 8/8 | `build/mm-mysqltest-breakthrough-results/seekdb_result.json` |
| `vector_index`、`fts_index` | 25/25、15/15 | `build/mm-breakthrough-index-results/seekdb_result.json` |
| AI 列、File SQL | 6/6 | `build/mm-breakthrough-ai-results/seekdb_result.json` |
| HNSW 预过滤边界、预编译 JSON、异步空输入 | 22 项精确 TopK 对照及两项 SQL 探针均通过 | `/tmp/seekdb-mm-breakthrough/hnsw.jsonl` 和 `/tmp/seekdb-mm-breakthrough/extra-probes.log` |
| 原生 Rust JSON | 121/121 | `build/testlogs/rust/json/test/test.log` |
| SIGKILL 和租约恢复 | 同一请求在第二次模型调用时换租约，两次调用相隔 300.038 秒，旧代响应被丢弃，HNSW 可召回恢复的向量，任务表清空 | `/tmp/seekdb-ai-restart-result-eny6tkbf/evidence.jsonl` |

`vector_index_ivfflat_scan` 首次建索引时触发本机磁盘空间保护。框架清理该测试实例后自动重试并通过，完整索引套件最终无失败。

### 原版测评驱动的端到端对照

沿用 32 并发的官方负载、固定数据和 SQL 适配器，在同机 ext4 上跑两次基线、三次第一版候选和一次最终版。每次静态和持续更新均通过，6 个质量检查点的最差分桶 Recall@10 和 nDCG@10 均为 1.00，两个更新窗口均提交 10/10 次。两个候选二进制共执行 11,547 次可见性审计，违规和查询错误均为零。

| 二进制 | 静态 QPS | 更新 QPS | 总 QPS | 静态 / 更新查询 P99 | 更新就绪 P99 | 结果文件 |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| 基线首测 | 56.20 | 48.85 | 105.05 | 992 / 1,141 ms | 894 ms | `/tmp/mm-stack-u61fo8jz/benchmark/summary.json` |
| 基线复测 | 58.75 | 47.80 | 106.55 | 940 / 1,166 ms | 943 ms | `/tmp/mm-stack-haywxqfi/benchmark/summary.json` |
| 候选首测 | 48.05 | 44.50 | 92.55 | 1,283 / 1,366 ms | 1,105 ms | `/tmp/mm-stack-nofe3smx/benchmark/summary.json` |
| 候选复测 | 49.80 | 47.95 | 97.75 | 1,166 / 1,131 ms | 1,099 ms | `/tmp/mm-stack-zguyne25/benchmark/summary.json` |
| 候选释放磁盘空间后复测 | 52.65 | 48.15 | 100.80 | 1,124 / 1,196 ms | 1,129 ms | `/tmp/mm-stack-62xcwxes/benchmark/summary.json` |
| 最终版 | 55.20 | 47.85 | 103.05 | 1,133 / 1,305 ms | 1,325 ms | `/tmp/mm-stack-u589tice/benchmark/summary.json` |

第一版候选另用官方 HTTP 客户端、适配器和静态负载窗口，在同一份预热数据上交替测量读路径。基线两次为 51.60 和 49.00 QPS，候选为 52.40 和 51.50 QPS，均值差约 3.3%。原始记录在 `/tmp/seekdb-mm-breakthrough/adapter-replay.log`。

最终版二进制 SHA-256 为 `f17faec69d25426542ffb6b02b4b9c94edc3362a08eaf4ceeceb6b382db15bd9`。官方功能 8/8、新增边界用例和 6 项定向回归均已在此二进制上复验。性能驱动含 2,977 次最终版可见性审计，违规为零。最终版留作本地候选，公开场景的最高端到端成绩仍来自基线，官方配置未实测。

## 按性能排名复测

以下对照以原版驱动输出的 `performance_passed=true` 为前提，总分取静态查询 QPS 与持续更新查询 QPS 之和。对照沿用同一个公开数据集、32 并发、HTTP 适配器、Mock AI、质量阈值和本机 ext4。每个完整运行都从独立的数据目录启动。

用户补充正式评测的 P99 上限约为 30 秒，超限可能导致性能成绩无效。本地公开清单将更新向量就绪 P99 限制在 30,000 ms，查询 P99 由驱动记录，公开配置的 `p99_max_ms` 为 `null`。这轮同时核对静态查询、更新查询以及更新就绪三个 P99。正式阈值适用的指标以评测平台为准。[公开清单](../tests/performance/multimodal_search/data/manifest.json#L85)

### 每次请求重建连接的开销

适配器为普通查询新建 PyMySQL 连接，设置会话变量，在事务内建立快照，然后执行检索和候选可见性校验。单客户端依次测量相同请求时，连接约 13.5 ms，会话设置约 0.67 ms，建立快照约 0.28 ms，搜索在基线上约 2.90 ms、在精确范围候选上约 1.67 ms。8 个独立客户端的每条请求仍新建连接。两次精确范围候选为 242.25 和 244.23 查询/秒，叠加会话整数快速转换后两次为 241.79 和 240.79 查询/秒。这个转换实验从最终源码中撤回。原始计时在 `/tmp/seekdb-mm-rank/connection-replay.log`。

单独测量 PyMySQL 1.2.4 的连接对象构造，即使延迟发起网络连接，两次测量的中位数仍约为 13.0–13.8 ms。该路径调用 `ssl.create_default_context()`，单独计时约 12.9–13.6 ms。真实连接读取服务端问候、认证、设置字符集的中位数分别约为 0.07、0.36 和 0.16 ms。TLS 上下文在数据库握手前构造。在无网络的构造器测试中，4–16 个线程总共只能构造约 67–95 个对象/秒。本机满负载的一次进程采样也看到 CPU 主要耗在 Python 适配器与驱动。所有整栈运行沿用客户端默认行为和原有数据库连接方式。原始计时在 `/tmp/seekdb-mm-rank/login-phases.log` 和 `/tmp/seekdb-mm-rank/client-constructor.log`。

### AI worker 提交唤醒

基线调度在一次提交后唤醒所有空闲 worker。单行更新时，多个 worker 往往选中同一个可领取任务。当前实现先唤醒一个 worker，该 worker 提交领取事务后，在模型调用前唤醒下一位。连续任务可以逐步占用全部 worker，关闭服务时仍广播唤醒所有线程。[AI worker 实现](../src/observer/omt/ob_ai_service.cpp)

按基线、候选、候选、基线执行定向 SQL 测试，默认配置为 8 个 worker，Mock 的每个模型调用等待 20 ms。每次单行提交并等待派生结果 40 次，再将 64 行通过一条语句提交，重复四批。基线两次分别执行 639 次任务探测 SQL，候选两次为 120 和 125 次，均值下降约 80.8%。单行发布中位数由 28.07–28.82 ms 降到 27.23–27.65 ms。候选的 8 个批次均达到 8 个并发模型请求，最后一行就绪耗时为 244–394 ms。所有运行均核对派生值，任务表最终为空。原始记录在 `/tmp/seekdb-mm-rank/worker-dispatch.log`。

### 完整驱动结果

| 数据库二进制和启动配置 | 静态 QPS | 更新 QPS | 总分 | 静态 / 更新查询 P99 | 更新就绪 P99 | 结果文件 |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| `db4d38d43` 默认线程 | 55.65 | 55.65 | 111.30 | 1,031 / 1,036 ms | 953 ms | `/tmp/mm-stack-5vrngqt9/benchmark/summary.json` |
| 精确范围候选加会话整数转换 | 57.45 | 49.35 | 106.80 | 976 / 1,167 ms | 1,016 ms | `/tmp/mm-stack-kcy4lppq/benchmark/summary.json` |
| `db4d38d43`，SQL 网络线程 16 | 48.10 | 47.20 | 95.30 | 1,122 / 1,274 ms | 820 ms | `/tmp/mm-stack-n9jpmgk4/benchmark/summary.json` |
| `db4d38d43`，`cpu_count=8`，SQL 网络线程 4 | 48.05 | 47.80 | 95.85 | 1,204 / 1,122 ms | 1,314 ms | `/tmp/mm-stack-p7zxtxw8/benchmark/summary.json` |
| `db4d38d43` 默认线程复测 | 48.35 | 47.20 | 95.55 | 1,124 / 1,193 ms | 1,119 ms | `/tmp/mm-stack-crgq4v9v/benchmark/summary.json` |
| `819b46a93` 默认线程复测 | 49.70 | 48.70 | 98.40 | 1,105 / 1,169 ms | 965 ms | `/tmp/mm-stack-uouekz66/benchmark/summary.json` |
| `676bf020b` 精确范围候选复测 | 48.55 | 45.60 | 94.15 | 1,207 / 1,256 ms | 1,198 ms | `/tmp/mm-stack-yewaznz5/benchmark/summary.json` |
| AI worker 候选 | 51.15 | 50.50 | 101.65 | 1,122 / 1,126 ms | 813 ms | `/tmp/mm-stack-u40p97x8/benchmark/summary.json` |
| AI worker 候选冷却后复测 | 56.70 | 47.15 | 103.85 | 1,126 / 1,205 ms | 949 ms | `/tmp/mm-stack-vq4d95nc/benchmark/summary.json` |
| `db4d38d43` 默认线程冷却后配对复测 | 54.55 | 47.00 | 101.55 | 1,047 / 1,151 ms | 1,149 ms | `/tmp/mm-stack-y_2fbgwl/benchmark/summary.json` |

以上 10 次运行的静态和持续更新门槛全部通过。每次的 6 个质量检查点均通过，最差分桶 Recall@10 和 nDCG@10 为 1.00，每个更新窗口提交 10/10 次，查询错误及并发可见性违规为零。各次运行的三项场景 P99 均低于 1.32 秒。

当前版本恢复 `db4d38d43` 的查询路径和默认线程配置，保留单点唤醒 AI worker 的改动。相邻配对中的总分由 101.55 升到 103.85，更新就绪 P99 由 1,149 ms 降到 949 ms。该对照开始前均冷却 30 秒，CPU 温度相差 0.75 °C。两次 AI worker 候选分别为 101.65 和 103.85 QPS，历史本机最高仍为 `819b46a93` 的 111.70 QPS。主键精确范围候选保存在本地历史提交 `676bf020b`，当前版本保留原结果和参数边界的 mysqltest。

本轮选用的二进制 SHA-256 为 `c3b77f68e48eb1c676ee2e8021481db4c6d7b38faf354947ba64f3b3a36ca623`。正式机 24 核、48 GiB，数据规模和 Python 运行环境以正式测评为准，因此公开数据上的分数与 P99 只用于本机对照。

### 最终二进制功能验收

| 检查 | 结果 | 本机产物 |
| --- | --- | --- |
| 官方 `multimodal_search` | 8/8 | `/tmp/seekdb-mm-rank/qualify-official-results/seekdb_result.json` |
| 向量索引和全文索引 | 26/26、15/15 | `/tmp/seekdb-mm-rank/qualify-indexes-results/seekdb_result.json` |
| AI 列与 File SQL 定向 | 6/6 | `/tmp/seekdb-mm-rank/qualify-directed-results/seekdb_result.json` |
| HNSW 预过滤、预编译 JSON、异步空图片 | 22 项 HNSW 对照与两项 SQL 探针通过 | `/tmp/seekdb-mm-rank/hnsw.jsonl` 和 `/tmp/seekdb-mm-rank/extra-probes.log` |
| 原生 Rust JSON | 121/121 | `build/testlogs/rust/json/test/test.log` |
| 实际 SIGKILL 后恢复 | 待处理任务从持久化目录恢复。运行中任务在原租约到期后以相同请求 ID 和新租约被领取，两次模型调用相隔 300.055 秒。迟到的旧代响应被丢弃，恢复结果可经 HNSW 召回，任务表排空。 | `/tmp/seekdb-ai-restart-result-i9uehkei/evidence.jsonl` |
