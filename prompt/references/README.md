# Prompt 过程记录（从 2026-competition-round2 复制）

> **来源**：分支 `2026-competition-round2`，tip `136066012845c1810188cdaa1d091bbaa5046ed4`。
> **复制时间**：2026-12-05。
> **性质**：逐字复制，未改写；用于给后续 Agent 提供完整的历史过程、失败台账和格式参考。
> **重要**：round2 是另一道题（MiniVectorDB），不是本轮的 seekdb 图文检索。**只参考它的 Prompt 格式、证据规范和失败教训，不要复用其中的数据库内容、性能数字或结论。**

## 文件说明

| 文件 | 大小 | 内容 | 怎么用 |
| --- | ---: | --- | --- |
| `PROMPT_PERF_LESSONS.md` | 12,306 B | Prompt 与性能的成功/失败全量记录：13/26/40 单元的历史结果、85,815 B 与 81,971 B 失效、最终 45.5 归档、性能 E 的历史 | 先读它，理解“规模不是分数”“已验证归档不能改写” |
| `FAILURE_LEDGER.md` | 18,158 B | 数据库/协议/Prompt 的真实失败台账，含 P1–P11 与 D1–D26 | 查自己是否在重复某类失败；重点看第 2 节 Prompt 失败和 P10/P11 |
| `PROMPT_AUDIT_2026-11-14.md` | 7,721 B | 对旧材料的审计：归属未核实、结果错配、重复编号、来源混用 | 理解证据“语义匹配”比“字符串匹配”更重要 |
| `NEXT_PROMPT_PLAN.md` | 5,908 B | 26 单元 → 40 单元的扩展计划：新增单元的原则、负结果、自评与兑现率 | 理解“每个新单元必须是独立问题 + 新命令输出” |
| `EVIDENCE_WORKFLOW.md` | 1,540 B | 真实证据的采集与确认流程：Agent 提问 → 学生回答 → 起草 → 逐条确认 → journal | 写学生第一人称时的合规流程 |
| `conversation.frozen45-84549.json` | 84,549 B | round2 的 40 单元成功材料（平台 45.5） | 只看格式：顶层 key、units 字段、pointer 组织、evidence 长度；**不要抄内容** |

## 与本轮的关系

- 本轮（seekdb 图文检索）的成功材料是 `agent/conversation.json` 的 `efe84fc97` 版本：40 单元、77,010 B、平台 41 分。
- 本目录的 `conversation.frozen45-84549.json` 是另一道题的成功材料，只作为格式参照；它的 84,549 B **不是**本轮的体积上限，本轮上限是 **77,010 B**。
- `PROMPT_PERF_LESSONS.md` 和 `FAILURE_LEDGER.md` 里包含历史 E 值和本地分数；**这些数字不能复制进正式材料**，只用于理解失败原因。

## 使用顺序

1. 读 `../README.md`（本轮的规则、结构、错误清单、模板）。
2. 读本目录的 `PROMPT_PERF_LESSONS.md` 第 6 节 + `FAILURE_LEDGER.md` 第 2 节，确认没有重复历史失败。
3. 需要写证据时读 `EVIDENCE_WORKFLOW.md`，不要编造学生回答。
4. 需要看格式时对照 `conversation.frozen45-84549.json`，只看结构不看内容。
5. `PROMPT_AUDIT` 与 `NEXT_PROMPT_PLAN` 作为“为什么这样设计”的背景。

## 不要做的事

- 不要修改本目录的复制文件；它们是历史归档。
- 不要把 round2 的数据库结论、性能数字、单元内容搬进本轮材料。
- 不要因为 `conversation.frozen45-84549.json` 是 84,549 B 就放宽本轮 77,010 B 的上限。
