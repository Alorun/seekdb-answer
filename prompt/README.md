# Prompt 材料编写指南（2026 决赛：基于 seekdb 的图文混合检索）

> **读者**：之后要编写或修改 `agent/conversation.json` 的 Agent。
> **目标**：读完这一份，就能在不重复历史错误的前提下，写出符合官方规则、能通过结构校验、且不超过已证明体积的材料。
> **优先原则**：先保证有效，再谈分数；已验证的材料不覆盖。

---

## 0. 先记住这 8 条硬约束

1. **只提交一个文件**：`agent/conversation.json`，UTF-8、顶层 JSON object。评审只读这个文件，不读仓库其他文件、外部链接或平台日志。
2. **体积上限**：官方硬上限 128 KiB；本项目已验证的上限是 **77,010 B**（`efe84fc97`，平台 41 分）。后续任何材料都必须 **≤ 77,010 B**。
3. **已验证版本不要改**：`efe84fc97` 的 40 单元/77,010 B 材料是有效归档。新想法放 `agent/candidates/`，不要覆盖正式文件。
4. **本项目规模上限**：40 个单元；25–30 个也完全可以。**不要为了加分加单元**，要加新链路就合并或替换低价值单元。
5. **一个单元只对应一个问题/实验/修正链**，只选一个维度计一次；同一问题拆成多个单元不会加分。
6. **不写本地或平台分数**：不出现 `E=`、`prompt=`、`总分=`、`score 135` 这类可能触发 0–100 范围拒收的值。只写小于 100 的分项（QPS、ms、MB、ns）。
7. **不编造**：只记录真实发生过的实验和结果；学生第一人称必须由学生本人复核。没有执行的内容就标注未执行。
8. **结构校验必须 PASS**：提交前用官方校验器跑一遍（见 §8）。

> 完整历史过程记录已复制到 `prompt/references/`（round2 的三份台账、扩单元计划、证据流程、45.5 成功材料）。先读 `prompt/references/README.md`，再读 `PROMPT_PERF_LESSONS.md` 第 6 节和 `FAILURE_LEDGER.md` 第 2 节。

---

## 1. 竞赛与评分规则（来自 `test.md` §3.4）

材料使用 `agent-learning-evidence-v3-unbounded`。评审只看 `conversation.json`，按五个维度累计独立实例得分：

| 维度 | 评价依据 |
| --- | --- |
| 问题理解与自主拆解 | 解释约束、识别难点、有依据地拆解或调整任务 |
| 技术理解与迁移 | 用自己的话解释机制、预测行为，并在新场景应用和验证 |
| 独立验证与质疑 | 设计独立验证、反例或交叉检查，识别错误或适用边界 |
| 实验与反馈迭代 | 假设、实验、结果解释、修正和复测形成闭环 |
| 取舍与反思 | 结合测量解释代价、失败原因、适用条件与局限 |

**独立实例**：每个不同的问题、实验或修正链算一个 unit，只取最高适用档位，不累加规划/验证/修正/迁移。

| 档位 | 必须具备的证据 |
| ---: | --- |
| 0.5 | 有具体问题、预测或验证方案，但没有实际结果 |
| 1 | 参与验证，有实际验证结果 |
| 1.5 | 解释结果、据此修正方案并复测，形成完整链 |
| 2 | 在同一实例中迁移到新场景、完成验证，并结合结果分析局限 |

**证据要求**：
- `student_evidence`：学生自身贡献的原文位置与片段。
- `result_evidence`：实际结果的原文位置与片段；高于 0.5 必须提供，0.5 必须为空。
- 引用必须定位到 JSON 内字符串字段，使用 RFC6901 JSON Pointer，原文 ≤240 字符且精确匹配。
- 学生证据与结果证据不能共用同一片段；同一证据不得跨实例/跨维度重复计分。
- 三轮评审取各维度中位数相加；`NEEDS_REVIEW` 与材料零分是两件事。
- 排名折算：`max(40 − 0.5 × (r − 1), 0)`。

---

## 2. 官方结构校验器

官方校验器源码在 `2026-competition-round2` 分支的 `scripts/check_prompt_material.py`；当前工作树里只有缓存字节码：

```bash
# 方式一：从 round2 分支取源码
git show 2026-competition-round2:scripts/check_prompt_material.py > /tmp/check_prompt_material.py
python3 /tmp/check_prompt_material.py agent/conversation.json

# 方式二：用当前仓库缓存字节码（放到 scripts/ 下，使 parents[1] 指向仓库根）
cp scripts/__pycache__/check_prompt_material.cpython-312.pyc scripts/_check.pyc
python3 scripts/_check.pyc agent/conversation.json
rm -f scripts/_check.pyc
```

它只做结构校验，不认证真实性、不计分。检查项：

- 文件 ≤128 KiB；顶层必须是 object；**重复 JSON key 直接失败**。
- `conversations`、`experiments`、`user_prompts`、`units`、`historical_context_index` 五个 section 内 `id` 唯一。
- 任意以 `_pointer` 结尾的 key，解析结果必须是字符串。
- `units[].student_evidence` / `result_evidence`：≤240 字符；非空时必须是 `*_pointer` 指向字符串的精确子串。
- 可选 `development_prompt.content`：若存在，必须与 `agent/development_prompt.md` 逐字一致。**本题不要求该字段；没有就完全不要加，也不要留一个空壳。**

---

## 3. 已验证材料的结构（41 分版本）

**归档**：`efe84fc97`，40 单元，77,010 B，sha256 `3cedec7e460bb7ccc7e63d431ef8b1b7eb80f29e4c97d68d0de32fe1844b3a12`，内部 `commit` 为 `3b298bf5a`。五维 6/11/10/8/5，自评 1×0.5 + 17×1.5 + 22×2.0 = 70.0。

顶层 key 固定为这 16 个（顺序也保持一致）：

```json
{
  "schema_version": 2,
  "synthetic": false,
  "commit": "<代码基线短 SHA>",
  "material_commit_note": "本文件所在提交是上述代码提交的子提交；源码、固定输入与本文件在同一最终提交树中。",
  "verified_at": "<ISO 时间>",
  "status": {},
  "material_notes": "<来源、脱敏、复核、无本地分数>",
  "user_prompts": [],
  "conversations": [],
  "experiments": [],
  "units": [],
  "historical_context": "<历史失败与回退，不参与本次计分>",
  "retrospective": "<整体复盘>",
  "limitations": [],
  "summary": "<40 个独立单元覆盖……>",
  "material_summary": "<单元数 + 五维分布>"
}
```

### 3.1 `user_prompts`

每条一个真实用户指令的脱敏节选，**不要写数值型本地分数**。

```json
{"id": "P1", "source": "用户原话（节选，已脱敏、去掉数值）", "content": "……"}
```

### 3.2 `conversations`

**每个 unit 一条学生陈述**，不写 Agent 回合，不写工具日志。工具结果放到 `experiments`。

```json
{
  "id": "C01",
  "role": "student",
  "prompt_ref": "P1",
  "content": "<与 unit.student_evidence 完全一致>",
  "note": "<短标签>"
}
```

### 3.3 `experiments`

**每个 unit 一条实验**（唯一的纯规划 0.5 单元可以没有）。`output` 必须等于该 unit 的 `result_evidence`。

```json
{
  "id": "E01",
  "name": "<短名称>",
  "command": "<实际命令或可复现的探针描述>",
  "output": "<结果证据原文，≤240 字符>",
  "context": "<环境/版本/补充行>",
  "exit_code": 0,
  "analysis": "<一句话结论>",
  "commit": "<该实验执行时的代码基线短 SHA>"
}
```

### 3.4 `units`

```json
{
  "id": "U02",
  "dimension": "实验与反馈迭代",
  "score": 1.5,
  "problem": "<一句话，只问一个问题>",
  "student_evidence": "<学生原话，与 conversations[1].content 一致>",
  "student_pointer": "/conversations/1/content",
  "reason": "<结果解释 + 为什么是这个档位>",
  "independence": "<这条不覆盖什么，与相邻单元的区别>",
  "result_evidence": "<与 experiments[0].output 一致>",
  "result_pointer": "/experiments/0/output",
  "transfer": "<可选：迁移到新场景，必须被同一实验覆盖>",
  "limitation": "<可选但 2.0 必须有：适用边界>"
}
```

字段规则：

- `score` 可用 `0.5`、`1.0`、`1.5`、`2.0`；已验证的 40 单元材料只用了 `0.5`/`1.5`/`2.0`。
- `score == 0.5`：`result_evidence` 为空字符串，且**不要**写 `result_pointer`。
- `score > 0.5`：必须有结果证据。
- `score == 2.0`：必须有 `transfer` + `limitation`，且 `transfer` 描述的新场景要能在**同一条实验**里找到证据。
- `independence` 用一句话说明“只处理什么、不涉及什么”，避免与相邻单元被判定为同一链。
- `reason` 里出现的数字必须在 `output` 或 `context` 里找得到，不能只在 reason 里出现。

### 3.5 指针与索引

- 第 `i` 个 unit（0-based）的 `student_pointer` 固定是 `/conversations/{i}/content`。
- 除纯规划单元外，第 `i` 个 unit 的 `result_pointer` 固定是 `/experiments/{i-1}/output`（前提是 experiments 与 units 同序）。
- **重排/插入 unit 后必须重算所有指针和 id**，并重新校验。

---

## 4. 单元设计规范

### 4.1 一个单元只问一个问题

- 不要把“测量 → 回退 → 保留证据”拆成两个单元；它们在语义上是同一条修正链。
- 不要把同一现象的不同断言拆成多个单元（例如 HNSW 预过滤的分支/边界与 VID 类型宽度是两个不同问题，可以分开；但同一个“22 项边界”实验不能同时作为两个 unit 的结果）。
- 不要把三个不相关改动硬塞进一个 unit；如果是同一提交的“组合效果”，必须在 `problem` 里写成“这几处合起来能否成立”，并在 `limitation` 里声明不能拆分因果。

### 4.2 五维怎么选

| 维度 | 适合放什么 |
| --- | --- |
| 问题理解与自主拆解 | 评分口径、用例映射、失败分类、资源/前置条件、验收清单 |
| 技术理解与迁移 | 机制解释 + 修正 + 迁移（过滤语义、RRF、事务、索引、JSON、距离） |
| 独立验证与质疑 | 否定一个路线、发现计划缓存/类型/可见性缺陷、噪声与配对、成本归属 |
| 实验与反馈迭代 | 逐个功能缺陷的复现—修正—复测（CSV、JSONL、typed 输入、唤醒时序等） |
| 取舍与反思 | 回退、负结果、配置取舍、固定数据与构建可复现性、最终冻结 |

每个 unit 只选一个维度，不要重复计分。

### 4.3 档位判断

- **0.5**：只有规划/预测，没有实际结果。整个材料通常只保留 1 条。
- **1.0**：参与验证，有实际结果，但没有“修正后复测”的完整链。
- **1.5**：有复现、修正、复测；不需要迁移。
- **2.0**：在 1.5 的基础上有“迁移到新场景 + 验证 + 局限分析”。`transfer` 必须被同一实验结果支持。
- 不要为了凑 raw 分改档位；已验证材料的档位分布不要动。

---

## 5. 证据规范

1. `student_evidence` 是**学生自己的话**：预测、解释、实验设计、对结果的解读。不是 Agent 的解释。
2. `result_evidence` 是**实际结果**：命令输出、测试断言、测量值。不能是未来计划。
3. 两条证据必须来自不同片段，不能用同一句。
4. 所有引文 ≤240 字符；必须是所指向字符串的精确子串（区分全角/半角、空格、换行）。
5. 全部引文唯一；不能一个引文是另一个引文的子串。
6. 语义必须匹配：结果要真的回答 `problem`；`reason` 里引用的数字必须在 `output`/`context` 里。
7. 不写本地/平台分数，不写 `E=`、`prompt=`、`总分=`、`score 135`。
8. 结果属于哪个代码版本就写哪个 `commit`；不要把旧版本的套件结果挂到新二进制上。

---

## 6. 编写流程

1. **读规则和已验证文件**：`test.md` §3.4、`efe84fc97:agent/conversation.json`、round2 的三份台账。
2. **盘点真实工作**：`git log`、`docs/competition-final.md`、测试结果目录（`build/mm-mysqltest-*`、`/tmp/mm-stack-*`）。
3. **列 unit 清单**：每个问题一行，标维度、档位、实验、结果。先控制在 25–35 条，按价值排序。
4. **逐条写四段**：学生陈述（≤240）→ 实验输出（≤240）→ reason/independence → transfer/limitation（2.0）。
5. **组装 JSON**：conversations 与 units 同序；experiments 与 units（除 U01）同序；写指针。
6. **写顶层元数据**：status（逐项注明版本）、material_notes（来源/脱敏/复核/无分数）、historical_context（历史失败，不参与计分）、retrospective、limitations、summary/material_summary（数量与五维分布必须一致）。
7. **校验**：官方校验器 + 体积 + 指针/引文/ID + 风险词 grep（见 §8）。
8. **冻结**：有效版本单独归档，不再改写。

---

## 7. 本次实际踩过的错误与高风险检查点

> 本次真实出现的是 #1、#2、#4–#8、#11、#14–#16；#3 是 round2 的历史失败；#9、#10、#12、#13、#17 是高风险检查点（本次靠检查避开，但很容易发生，别当它们没风险）。

| # | 错误 | 症状 | 正确做法 |
| --- | --- | --- | --- |
| 1 | `result_pointer` 指向 `/conversations/...` | 结构能过，但评审看不到独立实验输出 | 一律指向 `/experiments/{i-1}/output` |
| 2 | 写入本地分数 | `总分=103.80`、`score 135`、`E=...` 触发 0–100 范围拒收 | 只写分项 QPS/ms/MB；不写合计、不写“总分/score” |
| 3 | 在已验证材料上追加单元/元数据/压缩 JSON | round2 出现 85,815 B、81,971 B 两次失效 | 已验证文件不改；新版本单独做候选 |
| 4 | 同一问题拆成多个单元 | HNSW 22 边界与预过滤分支重复；同步 NULL 与缺失输入重复 | 合并或替换为真正不同的问题 |
| 5 | `transfer` 是同义反复或未被同一实验覆盖 | 写“迁移到 X”，实验里没有 X | 只写实验输出能证明的迁移；否则删掉 transfer，档位降到 1.5 |
| 6 | 元数据版本错配 | U40 写成首轮二进制 SHA；U11/U19/U31 commit 归属错 | 每个实验的 `commit` 与 `status` 都按实际执行版本写 |
| 7 | `reason` 引用了结果证据里没有的数字 | 例如引用 HTTP 回放 3.3%，但 output 没有 | 把数字写进 output/context，或从 reason 删除 |
| 8 | 过度声称 | “文本对象仍按字符串发送”“空标签仍可参与过滤”，实验没测 | reason 只写实验覆盖的内容 |
| 9 | `summary/material_summary` 数量不一致 | 加到 41 单元但 summary 还写 40 | 每次增删单元同步更新 |
| 10 | 重排后指针/ID 没重算 | student/result pointer 与数组下标错位 | 重排后统一重算 id 与 pointer，再校验 |
| 11 | 单元顺序与维度块不一致 | D4 单元排在 D5 之后 | 按 D1→D5 分组，或在维度字段上可解释 |
| 12 | `development_prompt` 与 `agent/development_prompt.md` 不一致 | 校验器直接失败 | 本题不要求该字段，直接不写；也不要留空壳 |
| 13 | 把单轮自测说成正式通过 | 本地 `contest_passed=false` 却写“正式通过” | 只引用 `performance_passed`，并在 limitation 写清单轮 |
| 14 | 为加优化而增大文件 | 41 单元/79,942 B 超过已验证的 77,010 B | 合并/替换单元，不加体积；或另做候选 |
| 15 | 档位与证据不匹配 | 2.0 没有 transfer/limitation；0.5 带了结果 | 按 §4.3 检查 |
| 16 | 证据重复或互相包含 | 两条引文相同/一条是另一条子串 | 每条 unit 用不同片段 |
| 17 | 学生证据其实是 Agent 的话 | 评审不计学生贡献 | 用学生第一人称的预测/解释/质疑 |

### 历史失败（round2，格式参考）

- 18/20/24 单元的旧材料被判无效；26 单元/55 KiB 得 28.5；40 单元/84,549 B 得 45.5，之后任何改写（85,815 B、81,971 B）都失效。
- 结论：**数量不是分数**；已验证归档只能冻结，不能同步、压缩、追加元数据。
- 那是另一道题（MiniVectorDB），只参考它的 Prompt 格式/证据规范，不要复用内容。

---

## 8. 提交前检查清单

```bash
# 1) 体积（硬上限 77,010 B）
wc -c agent/conversation.json

# 2) 官方结构校验
git show 2026-competition-round2:scripts/check_prompt_material.py > /tmp/check_prompt_material.py
python3 /tmp/check_prompt_material.py agent/conversation.json

# 3) 本地补充校验：ID、指针、引文、重复、风险词
python3 - <<'PY'
import json, re
raw = open('agent/conversation.json','rb').read()
d = json.loads(raw)
assert len(raw) <= 77010
for i,u in enumerate(d['units']):
    assert u['student_pointer'] == f'/conversations/{i}/content'
    assert u['student_evidence'] == d['conversations'][i]['content']
    if u['score'] == 0.5:
        assert u['result_evidence'] == '' and 'result_pointer' not in u
    else:
        assert u['result_pointer'] == f'/experiments/{i-1}/output'
        assert u['result_evidence'] == d['experiments'][i-1]['output']
    assert len(u['student_evidence']) <= 240
    assert len(u.get('result_evidence','')) <= 240
qs = [u['student_evidence'] for u in d['units']] + [u['result_evidence'] for u in d['units'] if u['result_evidence']]
assert len(qs) == len(set(qs))
txt = raw.decode('utf-8')
for bad in ['E=', 'prompt=', '总分=', 'score=']:
    assert bad not in txt, bad
print('manual checks PASS', len(raw))
PY
```

还需要人工确认：

- [ ] 顶层 key 与已验证版本一致，没有多余字段。
- [ ] `summary`/`material_summary` 的单元数与五维分布一致。
- [ ] 每个 2.0 单元有 `transfer` + `limitation`，且迁移被同一实验覆盖。
- [ ] 每个 `reason` 的数字都能在 output/context 找到。
- [ ] `status` 里每个套件都注明是在哪个 commit 上跑的。
- [ ] 没有把旧二进制的套件结果写成新二进制的。
- [ ] 学生本人已复核第一人称表述。

---

## 9. JSON 骨架（从 0 开始写时复制）

下面是一个两单元的最小示例：U01 是纯规划（0.5，无实验），U02 是带结果（1.5，一条实验）。真实材料按同样形状扩展。

```json
{
  "schema_version": 2,
  "synthetic": false,
  "commit": "<代码基线短 SHA>",
  "material_commit_note": "本文件所在提交是上述代码提交的子提交；源码、固定输入与本文件在同一最终提交树中。",
  "verified_at": "<ISO 时间>",
  "status": {},
  "material_notes": "材料来自本仓库本次开发与本地测评；user_prompts 是用户原话节选（脱敏）；conversations 是学生视角的第一人称整理，提交前由学生本人复核；experiments 的 output 是本地结果的关键行；units 每个只对应一个独立问题。没有把本地或平台分数写进任何计分字段。",
  "user_prompts": [
    {"id": "P1", "source": "用户原话（节选，已脱敏、去掉数值）", "content": "……"}
  ],
  "conversations": [
    {"id": "C01", "role": "student", "prompt_ref": "P1", "content": "<学生规划/预测>", "note": "<短标签>"},
    {"id": "C02", "role": "student", "prompt_ref": "P1", "content": "<学生解释+实验设计>", "note": "<短标签>"}
  ],
  "experiments": [
    {"id": "E01", "name": "<实验名>", "command": "<命令>", "output": "<结果>", "context": "<环境/补充>", "exit_code": 0, "analysis": "<结论>", "commit": "<短 SHA>"}
  ],
  "units": [
    {
      "id": "U01",
      "dimension": "问题理解与自主拆解",
      "score": 0.5,
      "problem": "<一个问题>",
      "student_evidence": "<学生规划/预测>",
      "student_pointer": "/conversations/0/content",
      "reason": "只有规划、没有结果，按 0.5 计。",
      "independence": "只描述约束，不涉及具体实现。",
      "result_evidence": ""
    },
    {
      "id": "U02",
      "dimension": "实验与反馈迭代",
      "score": 1.5,
      "problem": "<另一个问题>",
      "student_evidence": "<学生解释+实验设计>",
      "student_pointer": "/conversations/1/content",
      "reason": "<结果解释 + 为什么是 1.5>",
      "independence": "只处理这个问题，不涉及相邻单元。",
      "result_evidence": "<与 E01.output 一致>",
      "result_pointer": "/experiments/0/output"
    }
  ],
  "historical_context": "<历史失败与回退，不作为本次计分结果>",
  "retrospective": "<整体复盘>",
  "limitations": ["<适用边界>"],
  "summary": "<N 个独立单元覆盖五个维度……>",
  "material_summary": "<N 个单元，五个维度 a/b/c/d/e；除 U01 外每个单元各有独立实验输出。>"
}
```

## 10. 文件与命令

| 用途 | 位置/命令 |
| --- | --- |
| 正式材料 | `agent/conversation.json` |
| 候选材料 | `agent/candidates/conversation.<主题>-<大小>.json` |
| 已验证 41 分归档 | `git show efe84fc97:agent/conversation.json`（77,010 B） |
| 41 单元未验证版本 | `git show 038151ac6:agent/conversation.json`（79,942 B，不要当正式材料） |
| 官方校验器 | `2026-competition-round2:scripts/check_prompt_material.py` |
| 历史经验（本地副本） | `prompt/references/PROMPT_PERF_LESSONS.md`、`FAILURE_LEDGER.md`、`PROMPT_AUDIT_2026-11-14.md`（原始在 `2026-competition-round2:docs/`） |
| 过程记录与格式参考 | `prompt/references/NEXT_PROMPT_PLAN.md`、`EVIDENCE_WORKFLOW.md`、`conversation.frozen45-84549.json`（见 `references/README.md`） |
| 项目实现记录 | `docs/competition-final.md` |

---

## 11. 变更管理

1. **正式材料只来自已验证归档**。`efe84fc97` 的 40 单元/77,010 B 是唯一被平台确认有效的版本。
2. **任何新内容先做候选**：`agent/candidates/conversation.<日期>-<主题>.json`，并记录它与正式材料的差异、大小、校验结果。
3. **加内容必须先减内容**：如果新候选超过 77,010 B，先合并/删除低价值单元，保证不超过上限。
4. **每次提交前留回退点**：记录 commit SHA、材料 SHA-256、大小、五维分布、raw 分。
5. **不要把“本地跑得快”当成“材料会加分”**。Prompt 分数取决于独立实例和证据质量，不取决于性能数字。
6. **不要在已验证材料上同步新代码**。代码可以前进，材料保持冻结；新代码的结果另做候选。

---

## 12. 一句话总结

> 一个文件、≤77,010 B、≤40 个独立单元、每单元一个问题、学生证据与实验结果分开引用、不写本地分数、不覆盖已验证归档、提交前跑官方校验器。
