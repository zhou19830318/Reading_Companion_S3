# 本体模型与数字孪生结合语音意图分析调研

本项目适合采用“ASR + LLM 语义解析 + 本体匹配 + 数字孪生校验 + 工具注册表执行”的混合架构。本体模型不替换 LLM，也不替换 `tool_registry.py`；它负责统一设备概念、动作能力、同义表达、上下文关系和执行约束。LLM 负责把自然语言转换为候选语义，本体和数字孪生负责判断候选语义是否对应真实设备能力、当前状态是否允许执行，以及多个候选之间是否存在歧义。

## 当前代码已经具备的基础

当前仓库已经有三个适合承载本体语义的模块。

- `relay/relay/voice_commands.py` 保存了大量中文、英文和 ASR 同音错字别名，但这些词表主要服务于确定性解析。
- `relay/relay/intent_router.py` 负责让 LLM 输出严格 JSON，再调用工具注册表验证动作和参数。
- `relay/relay/twin_store.py`、`twin_service.py` 和设备端 v2 控制协议保存设备快照、`boot_id`、`state_version`、页面、书籍、播放状态、设置和能力，并在执行前检查状态新鲜度、页面范围和命令幂等性。

因此，最合适的改造不是另起一套执行系统，而是把现有命令表、工具注册表和 Twin 状态投影整理成一个版本化的语义模型。现有 `tool_registry` 继续作为最后的执行门禁。

## “本体模型”在本项目中的准确含义

本体是对领域概念及其关系的形式化词汇。OWL 2 将本体描述为类、属性、个体和数据值，并支持类一致性、包含关系和实例检索等语义推理。[1]

本项目的本体可以描述以下概念：`Device`、`Screen`、`Reader`、`Book`、`Setting`、`Capability`、`Action`、`Parameter`、`State`、`Precondition`、`Effect`、`Alias` 和 `RiskPolicy`。例如，“下一页”不是一个仅靠字符串匹配的短语，而是一个具有如下关系的动作：

```text
“下一页”
  -> canonicalAction: reader.next_page
  -> target: Reader
  -> requires: reader.screen = reader
  -> parameter: count, integer, 1..20, default=1
  -> effect: reader.page_index increases
  -> risk: L1
  -> requiresFreshTwin: true
```

本体模型和数字孪生的分工如下：

| 层 | 表示什么 | 本项目的责任 |
|---|---|---|
| 本体 Schema | 概念、动作、参数、关系、规则 | 解释“什么动作属于什么能力” |
| 本体实例/语义索引 | 具体别名、书名、设置名、设备能力 | 把 ASR 文本映射到规范 ID |
| 数字孪生 | 某一台真实设备此刻的状态 | 判断当前是否可执行 |
| 工具注册表 | 可执行命令的严格代码校验 | 防止非法动作和参数进入设备 |
| Twin Executor | 设备命令发送、回执、幂等和审计 | 确认真实执行结果 |

## 外部标准对本项目的启发

W3C SHACL 专门用于按照一组形状和约束验证 RDF 图，并返回结构化验证报告。[2] 这与本项目需要的“模型候选已经生成，但当前页面、参数和前置条件是否满足”高度匹配。SHACL 更适合表达结构和约束，动作执行仍应由现有 Python 工具注册表和 TwinService 完成。

W3C Web of Things Thing Description 将设备交互能力划分为 Property、Action 和 Event，并用数据 Schema、语义标注和操作类型描述这些能力。[3] 本项目可以采用相同的划分：Twin 状态字段对应 Property，设备命令对应 Action，`state.delta`、`command.result` 和音频会话事件对应 Event。

DTDL 使用 JSON-LD 描述数字孪生的 Interface、Property、Relationship、Component、Command 和 Telemetry，并支持模型继承。[4] 微软 Azure Digital Twins 的文档也把模型定义为业务领域词汇，把关系用于构建 twin graph。[5] 本项目不需要引入 Azure Digital Twins，但可以借鉴 DTDL 的接口、能力、属性和版本化思想。

任务型对话研究通常把用户话语解析为 intent 和 slot。Gupta 等人的工作指出，单一 intent 和单一 slot 的表示难以表达复合请求，层次化语义表示可以支持组合命令。[6] 这与当前仓库支持“然后、接着、再”等 1 到 4 步复合命令的设计方向一致。本体层可以把复合命令表示为有顺序的 ActionPlan，而不是让 LLM 自由生成任意调用链。

## 推荐的服务端架构

建议把当前语音链路改成以下流程：

```text
PCM
  -> ASR final / partial / confidence / n-best
  -> 文本清洗与 ASR 候选归一化
  -> Ontology Candidate Retrieval
       ├─ 别名与同音词匹配
       ├─ Action/parameter 语义匹配
       ├─ 当前 Twin 上下文过滤
       └─ top-k 候选与歧义分数
  -> LLM constrained semantic parse
       输出 canonical action、参数、候选置信度、clarify reason
  -> Ontology + SHACL-like validation
       检查动作类型、参数范围、前置状态、权限、风险
  -> tool_registry.validate_command
  -> TwinService 发送 command.request
  -> device command.result
  -> Twin state settle
  -> 播报真实结果
```

其中有一个重要顺序：LLM 可以提出候选，但不能直接决定最终动作。最终动作必须是本体中的规范 Action ID，并且必须存在于当前版本的 `tool_registry` 中。

## 建议的本体模型

第一版不建议直接引入完整 OWL 推理器。可以先使用 JSON-LD 风格的 YAML 或 JSON 文件作为源模型，再编译成内存索引。这样符合当前 Python/FastAPI 工程，部署简单，查询延迟低，也便于和现有工具注册表做版本检查。

建议目录：

```text
relay/ontology/
  core.jsonld              # 概念、关系、命名空间
  actions.json              # 规范动作、别名、参数、前置条件和效果
  device_profiles.json      # S3/C61 能力差异
  settings.json             # 设置语义、枚举、范围和别名
  validation.json           # 结构化约束
  compiler.py               # 启动时编译为索引
  resolver.py               # 候选召回、打分和歧义处理
```

动作模型可以采用下面的结构：

```json
{
  "id": "reader.next_page",
  "type": "Action",
  "labels": ["下一页", "往后翻", "翻一页", "翻到后面"],
  "phoneticAliases": ["下页", "下一夜"],
  "target": "Reader",
  "parameters": {
    "count": {"type": "integer", "minimum": 1, "maximum": 20, "default": 1}
  },
  "preconditions": [
    {"path": "reader.screen", "operator": "in", "value": ["reader", "reader.menu"]},
    {"path": "device.online", "operator": "eq", "value": true}
  ],
  "effects": ["reader.page_index changes"],
  "risk": "L1",
  "requiresFreshTwin": true,
  "tool": "reader.next_page",
  "ontologyVersion": "1.0.0"
}
```

`tool` 字段是关键连接点。它把语义 Action 映射到现有 `tool_registry.TOOLS` 的规范动作。启动时应检查每个本体 Action 都有对应工具，并检查参数 Schema、风险级别和是否要求新鲜 Twin 状态一致。

## 语音意图匹配方法

### 先召回，再让模型判别

ASR 文本不应直接交给一个包含全部工具目录的大 Prompt。服务端可以先根据规范标签、别名、拼音、同音错误、编辑距离和当前页面召回 3 到 5 个候选。LLM 只处理候选集合和 Twin 摘要，输出规范 ID。

候选分数可以从以下部分组成：

```text
score(action) =
  0.35 * lexical_match
+ 0.25 * phonetic_match
+ 0.20 * semantic_match
+ 0.15 * twin_context_match
- 0.20 * ambiguity_penalty
```

权重不是固定标准，应通过真实录音集校准。高分且只有一个候选时可不调用 LLM。多个候选分数接近时返回澄清，而不是猜测。

### 把 ASR 不确定性传给语义层

当前链路主要使用最终文本。建议让 `AsrResult` 增加：

```text
text
is_final
confidence
language
start_ms
end_ms
alternatives[]
quality:
  rms
  peak
  clipping_ratio
  silence_ratio
  dropped_frames
```

如果 ASR 没有可靠 confidence，也可以使用多个 partial/final、一致性、音频质量和候选匹配稳定度形成内部质量分数。低质量文本可以进入候选匹配，但不应直接触发高风险动作。

### 参数必须由本体和工具双重校验

本体可以告诉模型“音量是 0 到 100 的整数”，但最终仍必须调用当前的 `tool_registry`。本体负责语义解释，工具注册表负责代码级安全校验。两者不一致时，以工具注册表和设备固件能力为准，并记录模型版本错误。

## 数字孪生如何提升匹配准确率

当前 Twin 已经包含 `reader.screen`、当前书籍、页码、播放状态、设置、在线状态、`boot_id` 和 `state_version`。本体层可以用这些字段消除同一句话的多个解释。

例如：

- “打开阅读设置”在 Home 页面应映射为 `app.open_settings` 或 `ui.open(settings.reader)`，在 Reader 页面可以优先映射为 `reader.open_settings`。
- “问 AI”在非阅读页面应映射为 `app.open_ai`，在 Reader 页面应映射为 `reader.open_ask_ai`。
- “下一页”在 Reader 页面可以执行，在 Home 页面应返回澄清或“请先打开书籍”。
- “打开那本书”缺少书名时，应从 Twin 的最近书籍和 Relay 书目候选中检索；有多个相似书名时，应展示候选而不是猜一个。
- “继续读”需要结合当前书籍和最近阅读位置，生成 `app.open_book` 或恢复阅读动作；如果 Twin 没有可靠最近位置，应请求澄清。

建议把当前 Twin 摘要从普通文本扩展为结构化上下文：

```json
{
  "device": {"online": true, "freshness": "fresh", "firmware": "1.19.3"},
  "context": {"screen": "reader", "activity": "EpubReaderActivity"},
  "reader": {
    "bookId": "...",
    "bookTitle": "...",
    "page": 12,
    "pageCount": 180,
    "progress": 0.08
  },
  "capabilities": ["reader.next_page", "reader.open_dictionary"],
  "activeTasks": [],
  "stateVersion": 42
}
```

模型只接收与当前候选有关的字段。完整 Twin 状态不应无条件塞入 Prompt。

## SHACL/OWL 是否应该立即引入

建议分阶段使用，而不是第一步就部署完整语义技术栈。

| 阶段 | 技术 | 适用范围 |
|---|---|---|
| MVP | JSON/YAML 本体 + Pydantic/JSON Schema | 动作、参数、别名、页面前置条件 |
| Phase 2 | RDFLib + SHACL 校验 | 需要跨实体关系、结构化验证报告、模型外部交换时 |
| Phase 3 | OWL 2 EL/RL 级别推理 | 设备类型继承、能力包含、跨版本语义推断 |
| 暂不建议 | 运行时全量 OWL-DL 推理 | 语音单次请求延迟、部署复杂度和排错成本较高 |

对当前项目而言，`reader.next_page` 的页面和页码检查属于程序化约束，直接由工具注册表完成更快。SHACL 更适合校验“模型定义”和“Twin 快照结构”是否符合规范。OWL 更适合定义“Reader 是 Device 的子类”“阅读设置属于 ReaderCapability”等可复用关系。

## 对当前代码的具体改造点

### 1. 从 `tool_registry` 生成规范动作目录

不要在 `intent_router.py` 中维护第二份动作描述。新增 `ontology_registry.py`，启动时读取本体并检查：

- Action ID 是否存在于 `tool_registry`；
- 参数 Schema 是否兼容；
- `risk`、`mutating`、`requiresFreshState` 是否一致；
- 设备 profile 是否声明该动作；
- 本体版本是否与固件能力版本兼容。

`intent_router.py` 只接收编译后的候选目录。

### 2. 将 `is_command_like` 改为候选召回门

现在的 `is_command_like` 依赖关键词。更好的方式是：

```text
sanitize transcript
  -> ontology resolver 召回候选
  -> candidate_count == 0: 走聊天
  -> 一个高置信候选: 快速路径
  -> 多个候选或低置信: LLM + clarify
```

这样“帮我弄一下”不会因为包含“帮我”就盲目调用模型，而是只有召回到具体设备能力时才进入控制路径。

### 3. 让 LLM 输出语义证据而不是自由文本

建议将输出格式扩展为：

```json
{
  "intent": "control",
  "candidates": [
    {
      "action": "reader.next_page",
      "params": {"count": 1},
      "evidence": ["下一夜 -> 下一页"],
      "confidence": 0.94
    }
  ],
  "clarify": null
}
```

服务端检查 `action` 是否在候选集合中，`evidence` 是否引用输入文本中的词，`confidence` 是否达到该动作的风险阈值。模型不得自行创建新 Action。

### 4. 在执行前增加语义计划校验

建议新增 `semantic_plan_validator.py`，按以下顺序校验：

1. Action ID 存在于本体。
2. Action ID 存在于工具注册表。
3. 参数符合本体 Schema。
4. 参数符合工具注册表严格校验。
5. 当前设备 profile 声明支持该能力。
6. Twin 状态新鲜且满足前置条件。
7. 复合计划的前一步效果与下一步前置条件一致。
8. 生成 `expected_state_version` 后交给 TwinService。

第 7 项可以显著减少复合命令中因为 Relay 投影延迟产生的 `STALE_STATE`，并让计划在发送前发现明显冲突。

## 准确率和效率的衡量方法

上线前应建立一套带标注的语音命令集。每条样本包含原始音频、ASR 文本、用户目标 Action、参数、设备页面、Twin 状态版本、是否允许执行和最终设备结果。

建议按以下指标比较现有方案与本体方案：

| 指标 | 定义 |
|---|---|
| Intent accuracy | 规范 Action ID 是否正确 |
| Slot accuracy | 参数和值是否正确 |
| Executable-plan rate | 生成计划通过全部校验的比例 |
| Safe execution rate | 执行且设备结果与用户目标一致的比例 |
| False execution rate | 用户未明确要求却执行了动作的比例 |
| Clarification precision | 需要澄清的请求是否确实存在歧义 |
| Twin rejection rate | 因页面、能力、状态版本拒绝的比例 |
| Median latency | 从 ASR final 到命令发送的中位延迟 |
| LLM call rate | 每条语音请求调用 LLM 的比例 |

重点观察 `false execution rate`。语音助手的优化目标不是让模型尽可能多执行，而是在不确定时保持澄清，并提高真正可执行请求的成功率。

## 分阶段实施计划

### Phase 0：建立语义契约和评测集

整理 `tool_registry`、`voice_commands`、Twin 状态字段和设备 profile，形成第一版 Action ID、参数 Schema、别名和前置条件。收集至少五类语音样本：标准命令、同音错字、弱 ASR 文本、复合命令和歧义命令。

### Phase 1：轻量本体索引

使用 JSON/YAML 本体，不引入图数据库。实现启动编译、别名索引、拼音和同音候选、当前 Twin 过滤、Action 与工具注册表一致性检查。将 `is_command_like` 替换为候选召回门。

### Phase 2：受约束的 LLM 语义解析

只把 top-k 候选、参数 Schema 和 Twin 摘要交给 LLM。要求模型输出规范 Action ID、参数、证据词和置信度。服务端拒绝候选集合外的动作，并统一返回 `clarify`、`chat` 或 `control`。

### Phase 3：图约束和模型验证

当动作数量、设备类型和跨实体关系增多后，引入 RDF/JSON-LD 表示。使用 SHACL 校验 Action、Twin 快照和计划结构。OWL 推理只采用受控 profile，避免把复杂推理放在每次语音请求的热路径上。

### Phase 4：闭环学习

记录脱敏后的候选、校验失败原因、用户澄清结果、设备真实回执和最终修正。用这些数据维护别名和混淆集，人工审核后才写入本体版本。不要让模型根据一次错误执行自动修改生产本体。

## 结论

本体模型值得引入，但第一阶段应采用轻量、版本化、可编译的 JSON-LD 风格语义模型。它最直接的价值不是增加一个“更聪明的模型”，而是把当前散落在 Prompt、命令表、工具注册表和 TwinService 中的语义规则集中起来。

推荐的最终职责边界是：ASR 提供文本和不确定性，LLM 生成受候选集合约束的语义计划，本体解析概念和关系，数字孪生提供设备当前事实，工具注册表执行严格参数和安全校验，TwinService 等待设备真实回执。这个边界可以同时改善命令匹配准确率、复合命令稳定性、模型调用效率和误执行控制。

第一步建议只实现 Phase 0 和 Phase 1。完成 Action 本体、Twin 上下文投影和离线评测后，再决定是否引入 RDFLib/SHACL。这样可以用当前仓库的 722 项后端测试体系快速验证，不会因为引入完整语义平台而扩大运行时故障面。

## References

[1]: https://www.w3.org/TR/owl2-overview/ "OWL 2 Web Ontology Language Document Overview"
[2]: https://www.w3.org/TR/shacl/ "Shapes Constraint Language (SHACL)"
[3]: https://www.w3.org/TR/wot-thing-description11/ "Web of Things Thing Description 1.1"
[4]: https://azure.github.io/opendigitaltwins-dtdl/DTDL/v3/DTDL.v3.html "Digital Twins Definition Language Version 3"
[5]: https://learn.microsoft.com/en-us/azure/digital-twins/concepts-models "DTDL models - Azure Digital Twins"
[6]: https://aclanthology.org/D18-1300/ "Semantic Parsing for Task Oriented Dialog using Hierarchical Representations"
