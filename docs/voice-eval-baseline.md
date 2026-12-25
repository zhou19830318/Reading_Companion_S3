# 语音控制固定任务级评测基线

本文是语音控制与数字孪生在 relay 侧和真机侧的可复现评测基线。它对应
`relay/tests/test_voice_eval_baseline.py` 中的离线固定任务，以及真机上只通过
串口 PCM（`CMD:VOICE_RX_BUF`）注入的等效任务。

评测只覆盖可观测事实：路由结果分类、设备实际执行的动作与 `command.result`
回执、确定性回复文本、审计事件，以及 `session.done.latencyMs` 中的分段时延。
`AsrResult` 没有置信度字段，因此不评测也不伪造置信度；低质量转写只按空文本、
纯符号、单字符、重复字符、填充词/噪声等可观测信号分类。

## 1. 离线固定任务基线

运行方式（不需要网络、云端凭据、固件或音频硬件）：

```bash
cd relay
.venv/bin/python -m pytest -q tests/test_voice_eval_baseline.py
# 或运行完整回归
.venv/bin/python -m pytest -q
```

测试使用真实语音路由链（`TwinService.handle_voice_transcript` /
`handle_voice_turn` 与 `VoiceSession`）和按固件行为回 `command.result` +
`state.delta` 的脚本设备，不 mock 路由逻辑。

### 1.1 控制任务（control）

| 任务 | 口述 | 期望设备动作 | 期望回复 |
|---|---|---|---|
| `open_book` | 打开三体 | `app.open_book` | 已打开《三体》。 |
| `compound_navigation` | 翻到第 4 页，然后下一页 | `reader.goto_page` → `reader.next_page` | 已翻到第 4 页。已翻到下一页，第 5 页。 |
| `stop_then_navigate` | 停止朗读，然后翻到第 5 页 | `tts.stop` → `reader.goto_page` | 已停止。已翻到第 5 页。 |

每个动作恰好对应一条设备命令，任务级命令记录全部为 `succeeded`；复合计划按
顺序等待上一条状态更新，不重发、不跳过。

### 1.2 敏感动作确认（confirmation）

| 步骤 | 口述 | 期望结果 |
|---|---|---|
| 1 | 删除书籍缓存 | 回复要求确认/取消；不下发设备命令；`pending_commands` 为空；审计 `voice.confirmation_required` |
| 2 | 确认 | 下发 `reader.delete_cache`，线上帧 `requires_confirmation=false`；命令记录 `requires_confirmation=true`；回复 `已删除书籍缓存并返回首页。`；审计 `voice.confirmation_confirmed` |

确认绑定 `boot_id` 与稳定状态投影摘要（对 `device.state` 递归规范化并剔除
`device.audio_state`、`device.battery_percent`、`playback.tts` 后取 SHA-256）。
相关回归测试还覆盖：

- 仅上述易抖动字段变化时确认仍成功（`test_voice_confirmation_survives_voice_screen_and_battery_jitter`），
  审计不含字段值；
- `reader.screen`、`reader.page_index` 或 `boot_id` 变化时以
  `voice.confirmation_stale` 拒绝，审计只含 `changedPaths`，不含字段值。
- 暂存 TTL 过期、新指令覆盖旧暂存、服务重启丢弃内存待确认计划。
- `handle_voice_transcript` 保持 `str | None` 兼容；`handle_voice_turn` 返回
  `VoiceTurnResult(reply, follow_up)`；HTTP `/voice` 同步返回 `followUp`。

### 1.3 取消与低质量澄清（cancel / clarify）

| 任务 | 口述 | 期望 | 审计 / 设备 |
|---|---|---|---|
| 取消待确认 | 删除书籍缓存 → 取消 | 回复 `已取消。` | 仅发送 `tts.stop`；`voice.confirmation_cancelled` |
| 无待确认时说确认 | 确认（无暂存） | 回复 `当前没有等待确认的操作。` | 不下发设备命令 |
| 填充词/噪声 | 嗯嗯嗯、。 | 回复 `没有听清，请再说一遍。` | 不下发命令；每次 `voice.clarification` |
| 未命中问题 | 这本书讲了什么 | 快路径返回 `None`，进入 Review/LLM 路径 | 不下发设备命令 |

多轮续听相关回归覆盖：

- 敏感确认提示、待确认低质量回复 `没有听清，请说确认或取消。`、低质量澄清、
  书目多选提问（`BookIntent._ask`）和 LLM 意图路由 `clarify` 均标记
  `follow_up=True`；对应的 `session.done` 带 `"followUp": true`。
- 已执行命令、普通一问一答、Review 未命中问题、最终结果不带 `followUp`。
- `protocol.session_done(..., follow_up=...)` 仅在 `follow_up=True` 时输出该字段；
  固件 `VoiceRelayCodecTest` 验证解析缺失/`true`/`false` 三种情况。

### 1.4 就绪等待与错误分类（error）

| 场景 | 期望回复 | 审计 / 设备 |
|---|---|---|
| 状态投影 stale（`TWIN_CONTROL_READY_WAIT_MS` 超时） | 当前状态已变化，请重试。 | `voice.readiness_timeout`，`code=STALE_STATE`；不下发命令 |
| 控制连接离线 | 设备控制连接未就绪，无法执行。 | `voice.readiness_timeout`，`code=DEVICE_OFFLINE`；不下发命令 |
| 空 ASR（`ASR_NO_SPEECH`） | `error` 帧，`code=ASR_NO_SPEECH` | 不进入命令处理 |

### 1.5 会话分段时延

`VoiceSession` 快路径与会议模式测试断言 `session.done.latencyMs` 含
`connect`、`asrFirstPartial`、`asrFinal`、`llmFirstToken`、`llmFinal`、
`visibleTotal` 中对应已发生阶段的整数毫秒值（`mock` provider 下均 ≥ 0，
快路径 LLM 阶段立即记 0 左右）；`/metrics` 以
`voice_latency_ms{stage}` 暴露同名字段。Review 模式未命中问题不创建 LLM
任务，也不发送 `llm.start` / `llm.delta`。

## 2. 真机串口 PCM 复现方法

真机验证**只允许通过串口 PCM 注入**，不得用电脑喇叭、`paplay`、TTS 外放或
WAV 外放代替；保持设备手动确认模式（`voiceAutoSend=0`）与
`mode="review"`，验证结束后必须回到 Home。

1. 准备 16 kHz 单声道 s16le PCM 片段（工具与片段位于
   `/tmp/opencode/voice-review-test/`，如 `delete_cache.pcm`、`confirm.pcm`、
   `cancel.pcm`、`noise.pcm`、`open_book.pcm`）。
2. 串口 `/dev/ttyACM0`（115200），先发送 `CMD:GO_HOME`，等待设备进入 Home。
3. 发送 `CMD:GO_VOICE` 进入全屏 Voice（`mode="review"`），等待
   `VOICE_RX_BUF ready <samples> bytes`。
4. 发送 `CMD:VOICE_RX_BUF <samples>`（samples = 字节数 / 2），按 512 字节 /
   ~8 ms 写入 PCM；等待 `buffered PCM upload done` 与
   `buffered capture end accepted`。
5. 等待串口日志出现 `VRC] session.done` 与设备 TTS/界面结算；确认流程可见
   `follow-up listening`。此时**不需要再次唤醒或重新 `GO_VOICE`**，直接发送下一段
   `CMD:VOICE_RX_BUF <samples>`，固件会在同一轮自动续听中由外部 PCM 接管录音。
6. 每轮通过 relay API 读取 `/api/v1/twin/<device>/state`、`/commands`、`/audit`
   并核对串口日志：`state_version` 单调增加、命令记录
   `requires_confirmation=true`/`status=succeeded`、下发帧
   `requires_confirmation=false`、审计出现 `voice.confirmation_required` /
   `voice.confirmation_confirmed` / `voice.confirmation_cancelled` /
   `voice.clarification` / `voice.confirmation_stale` 等预期事件。
7. 结束前发送 `CMD:GO_HOME`，并回读投影确认 `ui.screen=home`（或在预期阅读
   场景回到 Reader 后再回 Home）。

### 真机矩阵

| 场景 | 注入序列 | 关键断言 |
|---|---|---|
| 打开书籍进入 Reader | `open_book.pcm` | 投影 `reader.screen=reader`、书已打开、TTS 后回到 idle |
| 敏感确认 + 自动续听确认 | `delete_cache.pcm` → 等 `follow-up listening` → `confirm.pcm` | 第一轮不下发命令且 `session.done.followUp=true`；第二轮自动开录且无需再唤醒；`command.request.requires_confirmation=false`；命令记录 `requires_confirmation=true, confirmed`；最终回 Home/缓存清除回执 |
| 待确认取消 | `delete_cache.pcm` → `cancel.pcm` | 仅下发 `tts.stop`；`voice.confirmation_cancelled`；无 delete_cache 命令 |
| 低质量转写澄清 | `noise.pcm` | 回复澄清文案、无设备命令、`voice.clarification`；`followUp=true` 后自动续听 |
| 过期/状态冲突 | 暂存后修改投影再 `confirm.pcm` | 拒绝并记录 `voice.confirmation_stale`，无命令下发 |

> 说明：串口 PCM 注入仅验证设备端 VAD/外部录音接管、协议解析、自动续听状态机、
> 命令执行和回执；声学 PDM 麦克风路径仍以真实声学录音另行验证。

## 3. 当前基线记录

- 离线：`relay/tests/` 全量 `801 passed`（2026-12-25，Python 3.12，
  `/tmp/opencode/relay-venv`）。
- 固件主机测试：`VoiceRelayCodecTest` 51/51、`DeviceTwinTest` 36/36
  （2026-12-25）。
- 服务端部署：relay release `20261225-142223`（2026-12-25 14:22 CST，
  服务 `active`，nginx 8080 `/api/v1/health` 返回 200）。
- 固件：`onepage_s3` 1.19.3 构建（含 `followUp` 解析与自动续听，2026-12-25
  13:56 烧录到设备 `reading-companion-S003`；发布版本 1.19.4 仅版本号与文档
  更新，固件由 GitHub Release `v1.19.4` 提供）。
- 真机串口 PCM：`followup_verify.py` 5 个场景全部断言通过（2026-12-25
  14:24-14:27：打开书籍、低质量澄清续听+孤立确认无动作、暂存后取消、
  暂存后低质量再确认删除缓存、TTL 过期拒绝），结束后回到 Home。详见
  `docs/voice-ops-coverage.md` 的 “2026-12-25 语音控制 P0/P1 增量”小节。
- 说明：录音期间固件按设计暂停 twin 控制轮询以保护 I2S 采集，因此 API 投影
  不会在 `listening` 瞬间更新 `audio_state`；真机验证以串口
  `follow-up listening` / `listening (vad ...)` 日志为自动续听开录依据，
  API 侧核对审计事件、命令回执和最终投影。
