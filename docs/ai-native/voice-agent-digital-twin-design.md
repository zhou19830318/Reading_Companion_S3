# OnePage 语音 Agent 数字孪生：架构走查、协议与实施设计

对应需求：`docs/OnePage_Voice_Agent_Digital_Twin_Requirements_v2.md`。
本文档先记录基于当前代码的架构走查，再给出状态字段表、v2 控制协议草案、
设备命令执行上下文设计与测试计划；随后按此设计实现 Phase 1 数字孪生最小闭环
与 Phase 2 的确定性语音快路径。

## 1. 现有架构走查（代码事实）

### 1.1 语音链路

```
VoiceActivity (main task)
  ├─ Recorder (PDM/外接 PCM, 8 ms I2S DMA ring)
  ├─ VoiceRelay::Client  ──WSS /api/v1/voice/stream──▶ relay.voice_stream
  │     WebSocketsClient，由 VoiceActivity::loop() 调用 poll()
  │     WS 回调只设置标志/拷贝文本，不在回调中发帧或操作 Activity
  └─ TTS：VoiceRelay::TtsPlayer 在独立 TTS 任务中 speak()，
         stop() 可从主任务调用
relay.voice_stream
  └─ VoiceSession: session.start -> audio.start -> PCM -> audio.end
       -> ASR -> LLM -> llm.start/delta/final -> session.done
```

相关文件：

- `lib/VoiceRelay/VoiceRelayClient.{h,cpp}`：连接、会话、心跳、超时；回调线程规则。
- `lib/VoiceRelay/VoiceRelayCodec.{h,cpp}`：v1 控制帧编解码（host 可测）。
- `lib/VoiceRelay/TtsPlayer.{h,cpp}`：TTS 流式播放，`stop()` 线程安全。
- `relay/relay/protocol.py`、`session.py`、`main.py`：v1 协议与 `/api/v1/voice/stream`。

### 1.2 Activity 与任务模型

- `src/main.cpp` 主循环：读取串口命令 → Wi-Fi idle 管理 → 自动休眠判断 →
  `activityManager.loop()` → 延时/低功耗。
- `src/activities/ActivityManager.cpp`：当前 Activity 的 `loop()` 在主循环任务执行；
  独立渲染任务 `ActivityManagerRender` 获取 `RenderLock` 后调用当前 Activity 的
  `render()`，完成后通知等待者。
- `Activity::requestUpdateAndWait()` 会让主循环任务阻塞等待渲染任务完成。
- 约束：阅读动作不能在 WebSocket 回调或渲染任务中直接调用；渲染对象只在渲染锁内
  访问；不在 Activity 里随意新建 FreeRTOS 任务。

### 1.3 阅读状态来源

- `EpubReaderActivity`：`epub`（标题/路径/章节元数据）、`currentSpineIndex`、
  `section->currentPage`（章内 0-based）、`section->pageCount`（章内页数）、
  `readAloudActive_`；现有公开 `getCurrentPosition()` / `jumpToPercent()` /
  `pageTurn()`。EPUB 按章重新分页，设备没有全局书页号，只有全书进度百分比。
- `TxtReaderActivity`：`currentPage`（全书 0-based）、`totalPages`、`txt->getTitle()`。
- 书籍 ID：`util/BookIdentity.h::readCachedBookId(path)` 可复用（与 Relay
  SHA-256 前 16 位一致）；未缓存时为空，不阻塞 UI 路径。
- `CrossPointState`：`openEpubPath` 等全局状态；`CrossPointSettings`：音量等设置。

### 1.4 阅读性能约束

普通翻页面板刷新约 0.8 s；章节冷缓存构建可达数秒。因此命令结果必须区分
`accepted` → `executing` → `succeeded`，`succeeded` 只在目标页成为当前页且至少
完成一帧面板渲染后回报。

## 2. 总体设计

### 2.1 分层

```
设备 (权威)                                        Relay (投影 + 编排)
DeviceState (boot_id/state_version)  ──v2 WS──▶  TwinStore (SQLite 持久化)
CommandExecutor/队列                              TwinService (命令路由/超时/取消/审计)
Reader / TTS / Activity 主循环 ◀──v2 命令──────  ToolRegistry (白名单 + 严格参数校验)
```

- v1 语音协议与 `/api/v1/voice/stream` 保持不变。
- 新增独立 v2 控制 WebSocket：`/api/v1/twin/stream`，请求头
  `Authorization: Bearer ...`、`X-Device-Id`、`X-Control-Protocol: 2`。
- 状态与命令逻辑和音频会话解耦；音频会话结束不结束任务/状态投影。
- Relay 的 Twin 只是投影：写入类动作必须经设备执行并回报真实结果。
- 设备本地阅读、翻页、进度保存不依赖 Relay；断网时状态留在本地，Wi-Fi 恢复后
  重连发送全量快照校准。

### 2.2 连接生命周期

- 设备 `DeviceTwin::Client` 复用 `WebSocketsClient`，由主循环 `poll()` 驱动。
  回调只解析命令并放入固定大小的队列，不执行阅读动作。
- 连上后立即发送 `state.snapshot`；随后状态变化发送 `state.delta`；空闲时定时
  `state.heartbeat`。
- Relay 收到版本跳跃/新 `boot_id`/乱序增量时标记 `needs_snapshot` 并发送
  `state.request_snapshot`；设备回应全量快照。
- Relay 记录 `fresh/stale/unknown`：在线且近期有心跳/状态为 `fresh`；已有快照但
  断开或超过过期时间为 `stale`；从未收到为 `unknown`。Agent/工具校验不得把
  `stale` 投影当作当前事实执行写操作。

## 3. 状态字段表（设备权威 → Relay 投影）

结构版本 `schema_version = 2`。所有增量/快照都带 `boot_id + state_version +
event_id`；排序只看 `(boot_id, state_version)`，不依赖设备时间。

| 字段 | 设备来源 / 更新时机 | 说明 |
|---|---|---|
| `schema_version` | 固定 2 | 状态结构版本 |
| `device_id` | `CLOUD_CFG.relayDeviceId` | 认证身份优先 |
| `boot_id` | 每次启动生成 32 hex | 设备重启即变化 |
| `state_version` | 每次真实状态变化自增 | 本次启动内单调递增 |
| `event_id` | 每条事件生成 32 hex | 去重 |
| `observed_at` | 事件生成时间字符串 | 可为空/仅参考，不作排序 |
| `device.firmware_version` | `CROSSPOINT_VERSION` | 固件版本 |
| `device.board` | `ONEPAGE_S3` / `ONEPAGE_C61` | 板型 |
| `device.wifi` | `WiFi.status()` → `connected/disconnected` | 无 Wi-Fi 不伪造 |
| `device.battery_percent` | 电池服务可用时填写，未知 -1 | 可选 |
| `device.audio_state` | `idle/listening/speaking` | 语音/TTS 状态 |
| `reader.screen` | 当前 Activity：`reader/home/voice/...` | UI 场景 |
| `reader.book_id` | `readCachedBookId(path)` | 与 Relay 书籍 ID 一致；可为空 |
| `reader.book_title` | `Epub::getTitle()` / `Txt::getTitle()` | 截断到上限，写入 Twin 元数据 |
| `reader.chapter_index` | EPUB `currentSpineIndex`；TXT 为 0 | 0-based |
| `reader.chapter_title` | EPUB TOC 标题；TXT 为空 | 截断 |
| `reader.page_index` | EPUB `section->currentPage + 1`；TXT `currentPage + 1` | **1-based**；EPUB 为章内页 |
| `reader.page_count` | EPUB `section->pageCount`；TXT `totalPages` | EPUB 为章内页数，TXT 为全书页数 |
| `reader.progress` | EPUB `calculateProgress()`；TXT `(currentPage+1)/totalPages` | 0.0–1.0 全书进度 |
| `reader.position_anchor` | `{spine_index, page_index, paragraph_index?, xpath?}` | 稳定定位信息；不含正文 |
| `selection` | 阅读器选区/查词状态 | `active`, `text`（仅需要时短暂上报）, `passage_ids` |
| `playback.tts` | TTS 生命周期 | `idle/speaking`（朗读或语音回复） |
| `playback.music` | 多媒体播放 | `idle/playing`，默认 `idle` |
| `capabilities` | 设备能力 | `voice_wake=false`, `local_cancel=true`, `tts`, `reader_navigation=true`, `passage_query=true` |

明确不进入 Twin：整本书正文、完整聊天历史、原始麦克风音频、完整笔记列表。

EPUB 与 TXT 的页语义差异在协议中显式说明：EPUB 因排版重排只能提供章内页号与
全书进度，`reader.goto_page` 对 EPUB 表示跳到当前章指定页；TXT 表示全书页号。
设备端仍对所有页码做边界与前置条件校验。

## 4. v2 控制协议草案

所有帧包含 `"protocol_version": 2`（WebSocket 握手头 `X-Control-Protocol: 2`
作为版本门禁）。JSON 控制帧，不使用二进制帧。

### 4.1 设备 → Relay

| type | 关键字段 | 说明 |
|---|---|---|
| `state.snapshot` | `device_id, schema_version, boot_id, state_version, event_id, observed_at, device, reader, selection, playback, capabilities` | 全量状态 |
| `state.delta` | 上述信封 + `base_state_version, changes:{reader?,selection?,playback?,device?}` | 仅变更分节 |
| `state.heartbeat` | `device_id, boot_id, state_version, event_id, observed_at` | 保活/在线检测 |
| `command.accepted` | `command_id, task_id, state_version` | 已接受，尚未完成 |
| `command.progress` | `command_id, task_id, stage, state_version` | 执行阶段（如 `rendering`） |
| `command.result` | `command_id, task_id, device_id, boot_id, status, started_state_version, completed_state_version, result, error` | 终态；`status=succeeded/failed/cancelled` |
| `command.rejected` | `command_id, task_id, device_id, boot_id, state_version, code, message` | 未执行即拒绝（过期/状态冲突/参数非法等） |

### 4.2 Relay → 设备

| type | 关键字段 |
|---|---|
| `command.request` | `protocol_version, command_id, task_id, device_id, boot_id, expected_state_version, issued_at, expires_in_ms, action, params, priority, requires_confirmation` |
| `command.cancel` | `protocol_version, command_id, reason` |
| `state.request_snapshot` | `protocol_version`（版本跳跃/新连接/心跳失配时请求校准） |
| `protocol.error` | `protocol_version, code, message` |

### 4.3 命令动作与参数白名单（MVP）

| action | 参数 Schema | 风险 | 说明 |
|---|---|---|---|
| `device.get_state` | `{}`，禁止额外字段 | L0 | 返回当前状态摘要；可作只读重试探针 |
| `reader.next_page` | `{"count"?: int 1..20}` | L1 | 默认 1 |
| `reader.previous_page` | `{"count"?: int 1..20}` | L1 | 默认 1 |
| `reader.goto_page` | `{"page": int >=1}` | L1 | 需在当前页数范围内；EPUB 为章内页 |
| `tts.stop` | `{}` | 紧急 | 本地停止 TTS/朗读 |

未列出的 action 一律 `UNSUPPORTED_ACTION`；参数未知字段、类型错误（含把布尔当
整数）、越界一律 `INVALID_PARAMS`。上表是 Phase 1 MVP 的导航/停止白名单；为覆盖
真实语音操作，后续在同一严格注册表上增加了 Home 与 Reader 菜单动作（`app.open_*`、
`reader.open_*`、`reader.toggle_*`、`reader.rotate_screen`、`reader.delete_cache`
等，完整清单与真机结果见 `docs/voice-ops-coverage.md`）。注册表仍不接受任意
action 或未知参数；`reader.goto_chapter`、打开任意书、任意笔记写入等不在表中，
不提供万能执行接口。

### 4.4 设备执行语义

1. 回调只解析并投递命令；主循环消费队列。
2. 校验：协议版本、白名单、参数、`boot_id`、`expected_state_version`、
   `expires_in_ms`（按设备接收时刻起算）、读前置条件与页码范围。
3. `command_id` 进入最近 32 条已处理/执行中缓存：重复 ID 直接回放已缓存结果或
   已发送的接受状态，**不重复执行**。
4. 接受后先发 `command.accepted`。翻页/跳页经 Activity 在主循环应用，等至少一帧
   渲染完成且目标页验证一致后才发 `command.result succeeded`，并带上
   `started_state_version/completed_state_version` 和设备当前页/页数。
5. 本地实体按键输入触发抢占：未开始队列清空、正在执行的可取消命令取消并回报
   `cancelled`，状态照常递增并上报。`tts.stop`/本地停止优先级最高。
   真机验证注意：`EpubReaderActivity::twinNavigate()` 在渲染 settle 之前就写入
   目标页，当前没有 `twinCancelNavigation()` 覆盖来撤销已写入目标；因此本地按键
   抢占时目标页可能已应用，本地按键会在其上继续（实测 goto 12 被取消后 right
   键落到 13）。结果仍如实回报 `cancelled/CANCELLED/local_input` 和递增后的状态
   版本，不谎报成功；该细节记录在 `docs/voice-ops-coverage.md`。

### 4.5 错误码

`BAD_PROTOCOL`、`UNAUTHORIZED`、`STALE_STATE`、`BOOT_MISMATCH`、
`COMMAND_EXPIRED`、`DUPLICATE_COMMAND`、`UNSUPPORTED_ACTION`、`INVALID_PARAMS`、
`NOT_AVAILABLE`、`OUT_OF_RANGE`、`CANCELLED`、`DEVICE_OFFLINE`、`TIMEOUT`、
`INTERNAL_ERROR`。

## 5. Relay 模块设计

- `relay/relay/control_protocol.py`：v2 Pydantic 模型、解析与帧构建器、严格版本检查。
- `relay/relay/twin_store.py`：SQLite（默认 `run/twin/twin.db`，可通过
  `RELAY_TWIN_DIR` 配置）。表：
  - `devices`：最新快照 JSON、boot_id/state_version/event_id、received_at、
    freshness、needs_snapshot、online。
  - `events`：按 `(device_id,event_id)` 去重并限量清理。
  - `commands`：`command_id, device_id, task_id, request_id, action, params,
    status, created_at, completed_at, result, error_code, error_message`，用于
    可追踪日志与重启后审计。
- `relay/relay/tool_registry.py`：白名单、风险等级、参数校验（strict
  `additionalProperties=false`、整数/范围检查）、结合 Twin 的页码/场景校验。
- `relay/relay/twin_service.py`：控制连接注册、状态入库、命令未来对象/超时、
  `command.accepted/progress/result/rejected` 处理、`command.cancel`、任务取消、
  审计日志（request/task/command/device/boot/state_version，错误不泄露 token/正文）。
- `relay/relay/main.py`：
  - lifespan 打开/关闭 TwinStore 与 TwinService；
  - 新增 `WS /api/v1/twin/stream`（独立 v2 协议，认证复用 `check_device` 与
    `X-Control-Protocol: 2` 门禁）；
  - 新增 `GET /api/v1/twin/{device_id}`、`GET /api/v1/twin/{device_id}/commands`、
    `POST /api/v1/twin/{device_id}/commands`、`POST /api/v1/twin/{device_id}/cancel`
    便于 Agent/测试；
  - v1 `VoiceSession` 增加可选确定性快路径回调，不改 v1 帧格式；未命中或回调异常
    时照常走原 LLM。

### 5.1 确定性语音快路径

在 ASR final 后、LLM 之前匹配单步或复合命令（中英文）：

- 停止/取消：“停”、“停止”、“停一下”、“停止朗读”、“别读了”、“取消”、“算了”、
  “stop”、“cancel” 等 → 取消进行中任务/命令，向设备下发 `tts.stop`（尽力而为），
  回复“已停止。”/“已取消。”；
- 下一页 / 上一页 / “翻到第 N 页 / 跳到第 N 页 / 第 N 页 / go to page N”；
  数字支持阿拉伯数字与中文数字（“第十二页”、“第四页”），ASR 常保留的引导词
  “先”（“先翻到第四页”）在剩余部分是完整命令时也接受；
- Home 与 Reader 菜单动作（`app.open_*`、`reader.open_*`、`reader.toggle_*` 等，
  见 `voice_commands.py` 的分词表）；ASR 同音/空格差异（“脚柱”、“飞歌传输”、
  “打开 a i 问答”）用别名和去标点归一化覆盖；
- 其余语句返回未命中，继续原 LLM 回答（AI 书童、问答、会议、语音书签不受影响）。

复合计划（`parse_voice_plan`）：

- 用连接词（`然后`、`接着`、`并且`、`随后`、`再`、逗号/句号、`then` 等）拆成
  1-4 步；每一步都必须单独解析为完整快路径命令，否则整句返回未命中并走原 LLM，
  绝不半执行。
- 每步仍是严格校验的 twin command，按顺序执行并共享 `task_id`；每一步都等设备
  自己的 `command.result` 再决定下一步和播报内容。

#### 5.1.1 结果先于状态增量的投影追赶

设备在同一个主循环轮询里先发 `command.result`，再发匹配的 `state.delta`
（`TwinService.cpp` 的入站处理 → 刷新状态 → executor 轮询 → 发布顺序）。
因此复合计划下一步若立刻读取 Relay 投影，会拿到旧的 `state_version` 并在设备
侧 `expected_state_version` 校验失败（`STALE_STATE`）。`TwinService` 在两步之间
调用 `_wait_for_voice_state_settle`：

- 上一步是 `tts.stop`：若执行前投影为 `speaking`，等待投影
  `playback.tts != speaking` 且 `state_version > before_version`；本来未朗读则跳过；
- 上一步是导航（`next_page`/`previous_page`/`goto_page`）：等待
  `state_version >= completed_state_version`；若 `completed <= before_version`
  （版本未推进）则跳过；
- 上一步是菜单/应用动作且结果携带旧版本：等待下一次版本推进；
- 等待上限为 `min(2.0 s, twin_voice_command_wait_ms)`，超时不阻塞后续步骤，但
  下一步仍会由设备重新校验并在必要时返回真实错误。

所有成功播报使用设备 `command.result` 与设备真实状态，不把模型回复当执行结果。
`reader.open_sync` 增加真前置条件：设备无 KOReader 凭据时 `twinCanOpenReaderAction`
返回 false，Relay 收到 `NOT_AVAILABLE` 并回复
“当前无法打开进度同步，请确认正在阅读并已配置同步账号。”，不会误报成功或启动
`KOReaderSync`。

### 5.2 语音覆盖层下的延迟执行

语音快路径发出的命令若在 Voice 覆盖层仍位于栈顶时到达，设备把 Reader/Home
动作延迟到 Voice 及其 TTS 回复关闭后执行；覆盖层打开期间，twin 状态与导航指向
下层 Activity（`ActivityManager::twinNavTarget()`），因此不会因覆盖层的
`screen=voice` 拒绝阅读命令。

## 6. 设备端执行上下文设计

```
WebSocket 回调 (主任务 poll 内)
  └─ TwinCodec::parseCommandRequest -> enqueue(Command)   // 只入固定队列
主循环 main.cpp
  ├─ DeviceTwin::Service::poll(nowMs)
  │    ├─ 处理队列：校验/幂等/TTL -> command.accepted/rejected
  │    ├─ 通过 TwinHost (ActivityManager) 调度当前 Activity
  │    └─ 轮询活动命令：渲染完成且目标匹配 -> command.result
  ├─ activityManager.loop()  // 当前 Activity loop 中应用导航/按键抢占
  └─ DeviceTwin 状态发布：snapshot / delta / heartbeat
ActivityManager render task
  └─ render() 完成后递增原子帧序号（DeviceTwin/ActivityManager 查询）
```

- `DeviceTwin` 是独立 host-testable 库（`lib/DeviceTwin`），不依赖 WebSockets：
  - `TwinState`：权威状态、版本/事件 ID、字段更新与快照/增量序列化；
  - `TwinCodec`：JSON 帧解析（`StreamingJsonParser`）与构建、转义/截断；
  - `TwinExecutor`：命令队列、TTL、版本校验、白名单参数、幂等缓存、
    活动命令状态机、取消与抢占；通过 `TwinHost` 抽象调用 UI；
  - `TwinClient`：设备传输（WebSocketsClient + 固定发送队列 + 重连/心跳）。
- Activity 基类新增虚拟钩子（默认不支持）：`twinCollectState/twinNavigate/
  twinPollNavigation/twinCancelNavigation/twinStopPlayback`（`TwinHost` 接口的
  一一对应，导航“不支持”由 `twinNavigate` 返回 `false` 表达）。
  `EpubReaderActivity` 与 `TxtReaderActivity` 实现导航与状态发布；
  `VoiceActivity` 实现 `twinStopPlayback()`（调用 `stopTts()`）与语音/音频状态。
- `ActivityManager` 实现 `TwinHost`（含 `twinSettledFrames()`：渲染任务在持有
  RenderLock 时递增的原子帧计数器），只从主循环被 `DeviceTwin::Service` 调用，
  不新建任务、不在 WS 回调执行阅读动作。物理按键在阅读器 loop 中触发
  `DeviceTwin::notifyLocalInput()` 抢占命令。
- 断网/未配置 Relay 时只更新本地状态、不发起网络连接；Wi-Fi 恢复后重连发送
  全量快照。连接拨号遵守语音捕获规则（`preventAutoUpdate()` 时不拨号），避免
  抢占总线/阻塞主循环导致录音丢帧。

## 7. 测试计划

### 7.1 Relay 单元/集成测试（pytest）

- v2 协议解析：版本不符、未知类型、缺字段、严格参数校验。
- TwinStore：快照持久化、重启恢复、同 event_id 去重、乱序/旧版本忽略、
  版本跳跃触发重同步、新 boot_id 覆盖、heartbeat、fresh/stale/unknown、
  断线标记。
- ToolRegistry：白名单、未知 action、额外参数、布尔伪装整数、越界页码、
  非阅读界面、stale Twin 拒绝。
- TwinService：命令下发 → accepted → result 闭环成功；失败/拒绝映射；
  TTL 过期；重复 command_id 幂等；超时后查询状态不盲目重试；断开时失败；
  `command.cancel`；按键抢占产生 cancelled；审计记录含 request/task/command。
- VoiceSession 快路径：mock ASR 文本“下一页/停止/翻到第 12 页”触发回调并只
  用设备结果回复；未命中继续原 LLM；回调异常回退原流程；v1 原测试全过。
- `/api/v1/twin/stream` 端到端：认证/版本头、快照同步、命令下发/回报、重连
  校准、`GET /api/v1/twin/{id}` 与命令日志。

### 7.2 设备 host 测试（CMake/gtest，`test/device_twin`）

- TwinCodec：构建/解析 snapshot、delta、heartbeat、command.request（含转义、
  截断、参数严格性、未知字段标记）、command.result/rejected。
- TwinState：版本递增、boot_id/event_id、reader/playback 更新、delta 变更分节。
- TwinExecutor：白名单、参数校验、TTL（注入时钟）、expected_state_version
  不匹配 `STALE_STATE`、boot_id 不匹配、重复 command_id 不重复执行、队列、
  `get_state`、执行中取消、本地按键抢占、未 settled 不发 succeeded、
  目标页验证成功后 result。
- 全量 CMake 测试回归现有 `voice_relay_codec` 等。

### 7.3 构建与真机验收（可行时）

- `pio run -e onepage_s3` 验证 S3 构建；C61 相关路径保持无 S3 专属依赖
  （TTS 停止走虚拟钩子，无扬声器板上为 no-op）。
- 真机脚本（需硬件）：Relay 下发下一页/跳页 → 设备屏幕与状态版本回报一致；
  重复 command_id 不重复翻页；本地按键中断；断网阅读与恢复快照。

## 8. 风险与当前取舍

- **Wi-Fi 功耗**：设备端控制连接仅在 Wi-Fi 已连接时维护，不为了 Twin 长期强制
  开启射频；断网阅读不受影响，恢复后校准。持久后台在线属后续电源策略项。
- **EPUB 页号语义**：受按章分页限制，使用章内页 + 全书进度，避免声称不存在的
  全局书页号。
- **真机 e-paper 验证**：host 测试覆盖执行器状态机；真机渲染完成与章节冷缓存
  耗时需实测，命令超时在 Relay 侧可配置且不自动重试翻页。
- **连接拨号阻塞**：控制连接拨号沿用 `WebSocketsClient` 的 ~0.9 s 阻塞特性，
  在语音捕获期间禁止拨号；控制连接与语音连接并发占用的内存需真机观察。
- **当前范围**：Phase 1 闭环与 Phase 2 确定性快路径已扩展到 Home/Reader 菜单
  动作、朗读/自动翻页/旋转/删除缓存以及最多 4 步的复合计划（完整操作与真机结果
  见 `docs/voice-ops-coverage.md`）；打开任意书、笔记全文、全书问答等仍保留注册表
  扩展点，不提供万能执行接口。

## 9. ESP-SR 本地唤醒（“小白”）

- 模型：ESP-SR MultiNet 中文 `mn5q8_cn`（`lib/esp-sr/model/mn5q8_cn/`），
  由 `scripts/build_srmodels.py` 打包为 `build/srmodels.bin`（2,203,819 B）。
  `esp_mn_handle_from_name()` 仅支持 mn5q8/mn6/mn7，mn4q8 不可用。
- 分区：`partitions.csv` 新增 `model` 分区（0xDB0000，0x220000），两个 OTA
  app slot 各 0x6D0000；固件约 6.52 MB（91.3% slot）。
- 检测器：`src/wakeword/WakeWordDetector.{h,cpp}`。S3 上使用独立 FreeRTOS
  任务（优先级 2，栈 4096 B）持续读取 `HalMicrophone` 的 16 kHz PCM，每 512
  样本调用一次 MultiNet；主循环只消费 `takeDetected()`，不直接读麦。
- 命令：注册 `xiao bai`（id=1）与 `xiao bai xiao bai`（id=2），阈值 0.50。
- 音频互斥：`suspend()` 等待任务释放 I2S 后才返回；`Recorder::begin()` 通过
  弱符号 `wakeWordSuspendForCapture()` 调用，`MeetingActivity` 直接调用；
  `VoiceActivity`/`WifiSelection`/`KeyboardEntry`/`Sleep`/`Meeting` 禁止唤醒；
  `EpubReaderActivity::allowVoiceWake()` 返回 `!readAloudActive_`，朗读播放期间
  卸载唤醒模型（保护内部堆并避免 TTS 回声），停止朗读后重新 armed。S3 的
  `HalMicrophone` DMA ring 扩为 8×128（4096 B，32 ms），避免 MultiNet detect
  期间丢帧；实测稳定 31.25 chunks/s（16 kHz）。
- 调试命令：`CMD:WAKE`（模拟触发）、`CMD:WAKE_STATUS`、
  `CMD:WAKE_FEED_BEGIN <samples>` / `CMD:WAKE_FEED <hex>` / `CMD:WAKE_FEED_END`
  （向检测器注入 16 kHz mono int16 PCM，用于无扬声器验证）。
- 真机验证（2026-12-18，/dev/ttyACM0）：
  - 启动日志：`MultiNet model: mn5q8_cn`、`cmd add 'xiao bai'=0, 'xiao bai xiao bai'=0`、
    `ready: phrase="小白" ... chunk=512 samples, rate=16000`、`local wake word enabled`。
  - 注入 `xiaobai2.mp3`（“小白，小白”，16 kHz 单声道，30,720 样本）：
    `*** detected command_id=2 prob=0.827 text=xiaobaixiaobai ***` →
    `wake word detected; opening voice capture` → `Entering activity: Voice` →
    `WifiSelection` → `relay round: mode=relay` → `listening`。
  - `CMD:WAKE` 同样触发 VoiceActivity 自动录音与 Relay 会话；短词“小白”单次
    TTS 注入未触发（长词已覆盖唤醒场景，短词阈值/发音待真人口述复核）。
  - 唤醒任务运行期间内部空闲堆约 62 KB；进入 VoiceActivity 后最低约 7.9 KB，
    需继续观察 WiFi/TLS 并发余量。

## 10. 真机验证与实现补充（2026-12-19）

设备 `/dev/ttyACM0`（`ONEPAGE_S3`，固件 `1.16.7`，书籍 spine 72），Relay 活动
发布 `20261219-115126`（`/healthz` 版本 `20261218-140901`）。完整操作矩阵、
ASR 观测和复现命令见 `docs/voice-ops-coverage.md`。

### 10.1 覆盖结果

- Home 12 项全部通过声学唤醒 → ASR → 快路径 → 设备动作 → 串口 Activity 确认；
- Reader 22 个 `reader.*` 动作（菜单、目录、脚注、书签/切换书签、AI 问答章节
  总结、书籍简介、朗读、语音书签、词典、进度、二维码、划线设置、阅读设置、同步、
  专注计时开始/结束、旋转、自动翻页、截图、删除缓存）以及从阅读器调用的今日复习、
  回首页，共 24 项均在真机确认；下一页/上一页/翻到第 N 页通过声学验证；
- `reader.open_sync` 无 KOReader 凭据时：HTTP `/voice` 返回
  “当前无法打开进度同步，请确认正在阅读并已配置同步账号。”；声学轮次收到
  `NOT_AVAILABLE` 拒绝且未启动 `KOReaderSync`，说明设备侧
  `twinCanOpenReaderAction` 与 Relay 错误播报一致；
- 删除缓存做了 3 轮声学/HTTP 混合的“清除缓存 → Home → 重开 EPUB”循环，均回到
  chapter 72 page 1/21，无崩溃、无 stale render、无 TOC/NCI 错误。

### 10.2 复合计划与投影追赶（真机）

- 声学 `开始朗读` 进入 `speaking` 后，HTTP `/voice`
  “停止朗读，然后翻到第 5 页” 返回 `{"ok":true,"matched":true}`，
  `reply="已停止。已翻到第 5 页。"`，耗时 3.31 s，设备 page 2 → 5，playback
  `idle`，串口 `[ERS] read-aloud stopped`；Relay 依次创建 `tts.stop`
  （expectedStateVersion 58）和 `reader.goto_page`（59），两步均 succeeded。
- HTTP `/voice` “翻到第 4 页，然后下一页” 返回
  `reply="已翻到第 4 页。已翻到下一页，第 5 页。"`，耗时 5.87 s，最终 page 5；
  两步 expectedStateVersion 60 → 61，均 succeeded。
- 慢速声学片段 `先翻到第4页，然后下一页`（rate `-20%`）被 ASR 识别为
  `先翻到第四页然后下一页`，触发 `reader.goto_page`（expectedStateVersion 99）
  和 `reader.next_page`（100）两条 succeeded 命令，page 3 → 5，TTS 回复 54
  bytes，session `success`。不加停顿的快速片段 ASR 只识别到 `然后下一页`，整句
  未命中快路径并回退原 LLM，没有半执行；这是当前 ASR 对复合句的已知限制。
- 上述行为验证了 `_wait_for_voice_state_settle` 的必要性：设备先上报
  `command.result` 再发布 `state.delta`，中间若不等投影就会出现下一步
  `STALE_STATE`。

### 10.3 v2 协议矩阵（真机 HTTP）

- 导航成功：`goto_page 4`、`next_page`、`previous_page` 均 `succeeded`，设备
  结果 page 4 → 5 → 4，状态版本 73 → 74 → 75 → 76，投影 `fresh` 且与结果一致。
- 幂等：相同 `command_id` + 相同参数重发返回 HTTP 200 且 `duplicate:true`、缓存
  的 `succeeded` 结果，page 5 未再次翻页；相同 ID + 不同参数返回 409
  `DUPLICATE_COMMAND`。
- 前置与越界：旧 `expected_state_version` → 409 `STALE_STATE`；goto 22/21 →
  400 `OUT_OF_RANGE`；末页 `next_page` → 设备 `command.result rejected`
  (`OUT_OF_RANGE`)，page 保持 21；Home 上 next/goto → 409 `NOT_AVAILABLE`。
- 紧急停止：朗读中 `tts.stop` 成功，串口 `[ERS] read-aloud stopped`、投影
  playback `idle`、`[WAKE] detector re-armed`。
- Relay 重启：服务 `/healthz` OK，设备重新连接 `control_connected=true` 并发送
  新快照，投影 `fresh`（版本 85）；重启后 `reader.goto_page 3` 成功（版本
  85 → 86），SQLite 中持久化的重复命令查询仍返回 `succeeded`。

### 10.4 本地输入抢占（真机）

从 page 21 发起 `reader.goto_page 12`，1 秒后注入 `CMD:KEY right`：命令回报
`status=cancelled`、`error_code=CANCELLED`、`error_message=local_input`，
`started_state_version=83`、`completed_state_version=85`，最终 page 13。
原因与取舍：`twinNavigate()` 在渲染 settle 前就写入目标页 12，且当前没有
`twinCancelNavigation()` 覆盖来撤销；本地右键在已写入的目标页上生效。该行为
不会丢输入或谎报成功，但自动化/用户应知道取消时目标页可能已经进入渲染流程；
后续如需严格“取消即保持原页”，应在 `EpubReaderActivity` 实现
`twinCancelNavigation()` 或把目标页写入延后到可取消阶段。

### 10.5 朗读期间唤醒禁用（真机）

- `EpubReaderActivity::allowVoiceWake()` 在 `readAloudActive_` 时返回 false；
  朗读期间 `CMD:WAKE_STATUS` 为 `WAKE ready=0 enabled=1`，声学唤醒未触发，
  `CMD:WAKE` 返回 rejected。设计原因是朗读期间卸载 ESP-SR 模型以释放内部堆，
  并避免扬声器朗读被麦克风识别成新语音命令。
- 停止朗读的可用路径：Relay `tts.stop`（及复合计划中的停止步骤）成功停止，
  串口输出 `[ERS] read-aloud stopped` 后 `[WAKE] detector re-armed`；停止后
  声学 `停止朗读`（空闲状态）也正确路由到 `tts.stop` 并 succeeded。

### 10.6 缓存删除崩溃/元数据修复与堆余量

- 崩溃根因：内部堆耗尽发生在 `SdCardFont` advance-cache 操作与
  `stageNextPage`、`NextChapterIndexer` 并发时；修复为 advance-cache 分配迁到
  PSRAM 并加 `advanceMutex_` 串行化。
- 删除缓存后旧画面/元数据损坏根因：`Epub::clearCache()` 后仍存活的
  `BookMetadataCache` 持有过期 `book.bin` 句柄；修复在 `Epub.cpp`、
  `ActivityManager.cpp`、`EpubReaderActivity.cpp` 清理失效缓存状态。
- 真机三轮删除/重开验证无 panic、无 stale render、无 TOC/NCI 异常。诊断构建
  观测到第三轮后台索引与 stage 重叠时内部堆瞬时低至约 2.9 KB（随后恢复），
  并在 62,172 B 空闲时跳过需 65,536 B 的 CSS 解析（0 rules）；最终 1.16.7 保留
  同样内存布局但移除了临时堆调试日志，后续增加内部 DRAM 占用前需复核余量。

### 10.7 测试结果

- Relay 全量测试：`450 passed`（1 个既有 Starlette/httpx deprecation warning）；
- 相关定向测试（`test_twin_core.py`、`test_twin_service.py`、
  `test_voice_fast_path.py`、`test_twin_e2e.py`）：`73 passed`；
- 新增回归覆盖：复合计划在投影追上前不发送下一步（stop→goto、导航→导航、
  菜单→首页）、`reader.open_sync` 无凭据错误播报、中文数字/引导词“先”的复合
  语音解析。
