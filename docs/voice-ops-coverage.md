# Voice-controlled e-book and device operations

Status: implemented and verified on the real device (firmware 1.17.0 flashed
2026-12-23), relay tests green (676 passed), firmware `DeviceTwinTest`
green (29/29), `onepage_s3` firmware builds and flashes successfully.
Real-device verification on 2026-12-19 covered the original reader/Home/navigation
matrix acoustically. The 2026-12-21 changes (real UI labels, `app.open_ai`,
`media.play`, UI/settings twin control `ui.*`/`settings.*`, the deferred-action
FIFO and the emoji-tolerant fast path) were flashed and verified via HTTP
`/voice` and the full serial PCM -> local ASR -> relay -> twin -> TTS chain.
The 2026-12-21 UI/settings increment was deployed as relay release
`20261221-140822`. The 2026-12-21 intent-router increment was deployed as
release `20261221-151501`.
The 2026-12-23 increment (expanded menu/ASR aliases, goal-level song/book
queries, server-side live weather/web-search retrieval) is deployed as relay
release `20261223-102442` with `WEB_SEARCH_PROVIDER=bing`; the matching
firmware was flashed and verified on the real device on 2026-12-23 (local
worktree remains uncommitted).

This file tracks the voice-controlled operations, the verified reply and the
device activity each one opens, and the known gaps found while testing.

Related: `docs/OnePage_Voice_Agent_Digital_Twin_Requirements_v2.md` and
`docs/ai-native/voice-agent-digital-twin-design.md` describe the design.

## How a phrase reaches a screen

1. ASR text from a voice session (`WS /api/v1/voice/stream`) or the HTTP debug
   endpoint `POST /api/v1/twin/<device>/voice` runs through
   `TwinService.handle_voice_transcript` -> `voice_commands.parse_voice_plan`.
   Non-command chat in `VoiceSession`/`/api/v1/chat` first runs server-side live
   retrieval (weather / web search, see below) before any LLM provider is created.
2. `relay/relay/voice_commands.py` matches the text (ignoring case, spaces,
   punctuation and symbols, including the emoji local SenseVoice appends to
   some Chinese transcripts via `_PUNCT_RE = [\W_]+`) to one of the phrase
   tables in `_OPEN_COMMANDS`, `_CALENDAR`, `_HOME`, the UI/settings tables
   (`_UI_OPEN_TARGETS`, `_UI_SELECT_ITEMS`, `_SETTINGS_LIST_COMMANDS`,
   `_TOGGLE_COMMANDS`, `_SETTING_GET_COMMANDS`, relative-adjust tables and
   regexes for numeric/toggle/value settings) and the read-page commands.
   ASR homophones are in the same tables (for example `脚柱` ->
   `reader.open_footnotes`, `飞歌传输` -> `app.open_pigeon`, `生子词` ->
   `app.open_review`). Chinese numerals (`第四页`) and a leading `先` in
   compound requests are accepted when the rest is a complete command.
3. Before matching, polite prefixes (`请`/`帮我`/`麻烦`/`给我`/`能不能`...),
   trailing particles (`吧`/`呀`/`啊`...), a leading `先`, and an inserted
   `一下` are tried as bounded variants; the exact phrase always wins first
   (`停一下` stays stop). A compound utterance is split into 1-4 ordered steps
   on connectors such as `然后`, `接着`, `并且`, `随后`, `再`, commas and `then`.
   Every part must be a complete fast-path command.
3b. **LLM intent router** (`relay/relay/intent_router.py`): when the phrase
   tables miss a short (≤80 chars) command-like transcript, the configured LLM
   receives the current projection summary (`reader.screen`, `ui.screen/menu`,
   `playback`, `settings.available`) plus the tool/setting catalogue and must
   return exactly one strict JSON object:
   `{"intent":"control","steps":[{"action":...,"params":{...}}]}` (1-4 steps),
   `{"intent":"clarify","reply":"..."}`, or `{"intent":"chat"}`. The model never
   executes anything: every step is normalised (friendly setting values such as
   `特大`/`最大`/`关闭`, target labels, Chinese numerals) and re-validated by
   `tool_registry` (allowlist, strict params, exact keys, bounds, no credential
   or internal settings), and reader actions are rejected when the projection
   is not on the reader. Invalid/unparseable/timeout/provider-error output
   falls back to the normal chat LLM; `chat` falls through to chat;
   `clarify` is spoken directly without touching the device. Non-command
   questions are gated out before the router call, so ordinary chat pays no
   extra LLM round. This follows the two-stage speech-to-action pattern
   (instruction-tuned LLM → schema-constrained JSON → deterministic
   gatekeeper; see HASE, AdaHome, MIST and "deterministic gatekeeping"
   literature) instead of unbounded tool calling or ever-growing phrase tables.
4. `relay/relay/tool_registry.py` must list the action as a tool, or the reply is
   "not available". Reader actions also require the device to report a reader
   screen; `reader.open_sync` additionally requires stored KOReader credentials
   on the device. `media.play` accepts exactly one of an optional 0-based
   `index` (default `0`, range `0..127`) or a non-empty `query` string naming
   a title/artist/filename fragment; `app.open_book` requires a non-empty
   `query` string. Queries are trimmed, at most 80 characters and 255 UTF-8
   bytes, with no control characters. `ui.*`/`settings.*` do not require a fresh
   reader state: `ui.list`/`ui.open`/`ui.select`/`ui.back` validate ids,
   targets, item-or-index selection and page sizes (1..8); `settings.list`
   filters by known category; `settings.get`/`settings.set` restrict keys to
   the firmware `TwinSettings` whitelist and check toggle/enum/value types,
   option ranges and string length before sending. The firmware still does the
   final validation and range check. A relative `settings.adjust` (volume or
   font size) is resolved by the relay first: it sends `settings.get`, computes
   the clamped target from the device's reported value/range, then sends
   `settings.set`; the reply still comes only from the device's real result.
5. `lib/DeviceTwin/TwinCodec.cpp` parses the action, `TwinExecutor.cpp`
   validates and runs it. Success replies are built only from the device's
   `command.result` and projected state, never from the transcript or model.
   For `media.play` the device prechecks `/music` and, for a `query`, matches
   it against the sorted `/music` filename stems before returning `track_title`,
   `track_index`, `track_count`, then opens `MultimediaActivity` with the
   matching `autoPlayTrack` after the Voice overlay closes. For `app.open_book`
   the device resolves the query against recent-book metadata and then a
   bounded SD-card scan, returns the resolved `book_title`/`query`, and opens
   the reader (or defers that open until the Voice overlay closes). A missing
   target is a protocol `NOT_FOUND` result, not a fabricated success.
6. For a multi-step plan the relay waits for the projection to catch up between
   steps. The device sends `command.result` before the matching `state.delta`
   in the same poll, so without this wait the next step would use a stale
   `expected_state_version` and fail with `STALE_STATE`. `media.play` is the
   exception: its result carries the precheck data and the screen change is
   deferred until after the spoken reply, so the next step runs immediately.
7. A request that arrives while the Voice screen is on top is deferred until
   the Voice screen and its spoken reply have closed; twin state and navigation
   while the overlay is open refer to the activity underneath it. Deferred
   actions sit in a 4-slot FIFO (`PendingTwinAction` with action,
   `mediaIndex`, `query` and resolved `path`); once Voice is gone, no activity transition is pending, and
   no transition was handled in the current loop iteration, one action is
   applied per loop iteration. The extra quiescence iteration lets a screen
   entered by one action run its first `loop()` (e.g. `MultimediaActivity`
   pushing `MediaPlayerActivity` for `autoPlayTrack`) before the next deferred
   action replaces it, so a compound plan such as `想听歌了，然后回到首页`
   keeps its order.

## Device operations reachable with voice

Home tiles (12 real UI labels): 浏览文件, 最近书籍, 生字词, 万年历, 阅读管理,
微信读书, 市场行情, AI 助手 (`app.open_ai` -> `AiHubActivity`), 多媒体, 文件传输,
飞鸽传书, 系统设置. The legacy `app.open_voice` entry is still available for
`语音` / `语音助手` and opens the Voice screen, but the Home tile labelled
`AI 助手` uses `app.open_ai`.

Reader: 22 `reader.*` actions (阅读菜单, 选择章节, 脚注, 书签, 切换书签, AI书童,
章节摘要, 全书导读, 朗读模式, 语音书签, 查字典, 跳转到 %, 以二维码显示本页,
行下虚线设置, 阅读设置, 同步进度, 专注计时, 结束专注, 阅读方向,
自动翻页（每分钟页数）, 截图, 删除书籍缓存), plus 生字词 and 回到主页 from
the reader (24 verified rows below). Pre-2026-12-21 aliases such as `打开目录`,
`打开AI问答`, `打开进度` and `清除缓存` remain accepted for ASR/backward
compatibility.

Navigation and control: next page, previous page, go to page N (chapter-local
for EPUB), stop/cancel (`tts.stop`), `media.play` (open Multimedia and play a
`/music` track), and compound plans combining these with reader/menu/Home steps.

### Real UI label mapping (aligned 2026-12-21)

The phrase tables, `TOOLS` descriptions and deterministic reply strings now use
the firmware's zh-CN labels. See `docs` / the firmware translations for the
source; the mapping covered by tests in `relay/tests/test_twin_core.py`
(`ALL_MENU_VOICE_PHRASES`, `test_tool_descriptions_use_real_firmware_labels`)
is:

| UI label | Action | Success reply |
| --- | --- | --- |
| 系统设置 | `app.open_settings` | 已打开系统设置。 |
| 浏览文件 | `app.open_files` | 已打开浏览文件。 |
| 最近书籍 | `app.open_recents` | 已打开最近书籍。 |
| 生字词 | `app.open_review` | 已打开生字词。 |
| 阅读管理 | `app.open_management` | 已打开阅读管理。 |
| 微信读书 | `app.open_weread` | 已打开微信读书。 |
| 市场行情 | `app.open_markets` | 已打开市场行情。 |
| AI 助手 | `app.open_ai` | 已打开 AI 助手。 |
| 多媒体 | `app.open_multimedia` | 已打开多媒体。 |
| 文件传输 | `app.open_transfer` | 已打开文件传输。 |
| 飞鸽传书 | `app.open_pigeon` | 已打开飞鸽传书。 |
| 万年历 | `app.open_calendar` | 已打开万年历。 |
| 选择章节 | `reader.open_chapters` | 已打开选择章节。 |
| 脚注 | `reader.open_footnotes` | 已打开脚注。 |
| 书签 | `reader.open_bookmarks` | 已打开书签。 |
| 切换书签 | `reader.toggle_bookmark` | 书签操作完成。 |
| AI书童 | `reader.open_ask_ai` | 已打开 AI书童。 |
| 章节摘要 | `reader.open_chapter_summary` | 已打开章节摘要。 |
| 全书导读 | `reader.open_book_intro` | 已打开全书导读。 |
| 朗读模式 | `reader.start_read_aloud` | 已开始朗读。 |
| 语音书签 | `reader.open_voice_note` | 已打开语音书签。 |
| 查字典 | `reader.open_dictionary` | 已打开查字典。 |
| 跳转到 % | `reader.open_progress` | 已打开跳转到 %。 |
| 以二维码显示本页 | `reader.open_qr` | 已打开以二维码显示本页。 |
| 行下虚线设置 | `reader.open_ruled_lines` | 已打开行下虚线设置。 |
| 阅读设置 | `reader.open_settings` | 已打开阅读设置。 |
| 同步进度 | `reader.open_sync` | 已打开同步进度。 |
| 专注计时 | `reader.open_focus_timer` | 已打开专注计时。 |
| 结束专注 | `reader.end_focus_timer` | 已结束专注。 |
| 阅读方向 | `reader.rotate_screen` | 已切换阅读方向。 |
| 自动翻页（每分钟页数） | `reader.toggle_auto_page_turn` | 已切换自动翻页（每分钟页数）。 |
| 截图 | `reader.take_screenshot` | 已截图。 |
| 删除书籍缓存 | `reader.delete_cache` | 已删除书籍缓存并返回首页。 |
| 回到主页 | `app.go_home` | 已返回首页。 |

### Menu ASR and wording aliases (added 2026-12-23)

The fast-path phrase tables and the LLM router's command hints now cover the
labels actually spoken/recognized on-device and common alternate wordings:
`生子词` / `生词` / `复习生词` / `今日生字词` / `复习生字词` / `生词本` ->
`app.open_review`; `阅读管理器` -> `app.open_management`; `微信阅读` ->
`app.open_weread`; `文件传送` -> `app.open_transfer`; `爱助手` / `AI Hub` ->
`app.open_ai`; `最近书` / `最近看的书` / `最近读的书` ->
`app.open_recents`; `无线传书` / `传输文件` -> `app.open_transfer`;
`飞鸽传输` / `飞歌传输` -> `app.open_pigeon`. A bare `书` hint is deliberately
not added: `这本书讲了什么` must stay a book-content question and not become a
menu command. The contract tests in `relay/tests/test_twin_core.py` cover the
label table, these aliases and the non-command guard.

### Music playback (`media.play`, implemented and verified 2026-12-21)

- Natural phrases such as `想听歌了`, `播放音乐`, `放首歌` map to `media.play`
  with `index` 0. Numbered phrases `播放第 2 首歌` / `来第二首` map to `index: 1`
  (1..128 spoken -> 0..127), with Chinese numerals supported. Bounds outside
  1..128 fall through to the LLM instead of guessing.
- Goal-level song/artist phrases added 2026-12-23 map to `media.play` with
  `query`, for example `播放晴天吧` -> `{"query":"晴天"}`, `播放周杰伦的《晴天》`
  -> `{"query":"周杰伦 晴天"}`, `播放《晴天》` -> `{"query":"晴天"}`,
  `播放周杰伦的歌` -> `{"query":"周杰伦"}`, `放一首晴天` -> `{"query":"晴天"}`.
  Quoted titles preserve inner punctuation and artist titles normalize the
  possessive `的`; bare verbs (`听晴天`) and non-command questions are not
  treated as media goals.
- Firmware `ActivityManager::twinMediaPlay` scans `/music` with the shared
  `MusicLibrary` scanner, returns `MediaPlayInfo` (`track_title` from the file
  stem, `track_index`, `track_count` with `hasTrackCount`) and defers
  `goToMultimedia(index)` until the Voice overlay closes. `MultimediaActivity`
  receives `autoPlayTrack` and calls `openTrack()` on its first loop.
  `twinMediaPlayQuery` / `MusicLibrary::findTrackIndex` normalize case and drop
  the possessive `的` and punctuation, then match exact, prefix, substring,
  reverse-substring and subsequence over the sorted `/music` filename stems.
- Success reply uses the device-reported title:
  `已打开多媒体，正在播放《<track_title>》。` (or `已打开多媒体，正在播放音乐。`
  when no title is reported). Empty library (`track_count == 0`) replies
  `音乐库为空，请先放入 MP3 音乐文件。`; out-of-range with a known count replies
  `音乐库里只有 N 首歌，找不到第 M 首。`; missing/unavailable host replies
  `设备当前无法播放音乐。`; a query with no matching track replies
  `音乐库里找不到《<query>》。`.
- `MediaPlayerActivity::twinCollectState` publishes `playback.music`
  (`playing`/`paused`/`idle`), `track_title`, `track_index`, `track_count`, and
  sets `device.audio_state` to `playing`; `twinStopPlayback` stops music for
  `tts.stop`. `PlaybackInfo` and `CommandResultSummary` gained these optional
  fields while keeping `schema_version = 2` backward compatible.
- Compound example: `想听歌了，然后回到首页` sends `media.play`, gets its
  precheck result, skips `_wait_for_voice_state_settle`, then sends
  `app.go_home` immediately; the device's FIFO applies `media.play` then
  `app.go_home` after Voice closes. Tested in
  `relay/tests/test_twin_service.py` and host gtest
  `DeviceTwinTest.MediaPlayReportsLibraryResultAndFailures`, and verified on
  the device on 2026-12-21 (below).

### Goal-level book opening (`app.open_book`, added 2026-12-23)

- Book-title goal phrases map to `app.open_book({"query":"..."})`, for
  example `打开三体` / `打开《三体》` -> `{"query":"三体"}`, `找一本三体` ->
  `{"query":"三体"}`, `打开《三体：黑暗森林》` keeps the inner colon, and
  `打开三体这本书吧` strips the trailing particle and generic `这本书` suffix.
  Generic UI references (`打开一本书`, `打开一本`, `找一本书`, `这本书讲了什么`)
  are rejected and remain non-commands.
- Firmware `ActivityManager::twinOpenBook` resolves recent books first (with
  title metadata), then does a bounded breadth-first SD-card scan
  (`hasBookFileExtension`: `.epub`/`.xtc`/`.xtch`/`.txt`/`.md`; max 600 files,
  64 directories, depth 4). Matching uses the same fuzzy score over path and
  filename stems. Under the Voice overlay the resolved path is queued in the
  pending FIFO; otherwise `goToReader` opens immediately.
- Replies: success `已打开《<book_title>》。`; no match
  `书架里找不到《<query>》。`; unavailable host
  `设备当前无法打开该书籍。`. The protocol gained `NOT_FOUND` (mapped in
  relay `control_protocol.py` / `tool_registry.py`) so missing songs/books are
  reported honestly instead of as generic failures.
- Host tests extend `DeviceTwinTest` to 29 tests, including query validation,
  fuzzy matching, not-found mapping and open-book result serialization; the
  public `TwinHost` hook has a safe default so legacy host fakes keep
  compiling.

### Live weather and web-search retrieval (added 2026-12-23)

`relay/relay/retrieval.py` runs server-side before the normal LLM on both
`POST /api/v1/chat` (when not a dictionary/word card) and voice sessions
(`VoiceSession`); the ordinary chat path still uses `system=None` when no
retrieval applies (`test_chat_default_mode_keeps_default_prompt`).

- **Weather**: `detect_intent` recognizes weather/temperature/forecast questions
  (case-insensitive, including English `weather|temperature|forecast`).
  `WeatherStore.get_city` geocodes named cities through Open-Meteo
  `https://geocoding-api.open-meteo.com/v1/search`; `GET /api/v1/weather`
  accepts `?city=` or `?query=` (e.g. `杭州天气怎么样`). Answers are
  deterministic from Open-Meteo (no LLM tokens), e.g.
  `北京今天阴，当前 -1℃，气温 -6～4℃，降水概率 0%。数据来源：Open-Meteo。`.
  Failures are explicit: `找不到城市「...」的天气信息。` and
  `暂时无法获取天气信息，请稍后再试。`. Existing IP geolocation/pinned
  location, TTL/stale cache and `weather.WeatherStore._get_text` test seam are
  preserved.
- **Web search**: explicit search/news and time-sensitive factual questions are
  detected; ordinary chat, book discussion and reading questions stay on the
  normal LLM path. Providers are `tavily` / `brave` / `serpapi` (API key
  required), `searxng` / `custom` (base URL required), and `bing` (keyless
  Bing RSS, default endpoint `https://cn.bing.com/search` with `format=rss` and
  `mkt=zh-CN`; chosen because the production Shanghai host can reach it).
  `WEB_SEARCH_TIMEOUT_S` and `WEB_SEARCH_MAX_RESULTS` bound the call; provider
  aliases (`searx`, `serp`, `brave-search`, `bing-rss`, etc.) are normalized.
  `/readyz` reports only `search: configured|missing_config` and never exposes
  keys or base URLs.
- **Grounded answer / honest failure**: on success the retrieved titles, URLs
  and snippets are injected into the system prompt as facts and sources; the
  model is instructed to answer only from them and list sources. Search failure
  or missing configuration never reaches the LLM: deterministic replies are
  `当前未配置网页搜索服务，无法查询实时信息。`,
  `没有搜索到相关的实时结果。`, or `暂时无法获取实时搜索结果，请稍后再试。`.
  These deterministic paths are HTTP 200 text (and existing streaming
  `llm.start` / `llm.delta` / `llm.final` / `session.done` event shapes on
  streaming chat), so voice/UI display and speak them honestly. Tests use the
  `WebSearchClient._request` / `_search` seams and live HTTP mocks.
- **Production deployment (2026-12-23)**: release `20261223-102442` with
  `/etc/reading-companion/voice-relay.env` set to `WEB_SEARCH_PROVIDER=bing`,
  `WEB_SEARCH_TIMEOUT_S=8`, `WEB_SEARCH_MAX_RESULTS=5`; `/readyz` reports
  `search: configured`. Live `/api/v1/chat` smoke checks returned the Open-Meteo
  Beijing answer with zero LLM usage and grounded answers with sources for
  `帮我搜索一下今天的新闻` and `搜索一下上海电影节`.

### UI and settings control (`ui.*`, `settings.*`, implemented and verified 2026-12-21)

Seven new tools extend the twin protocol: `ui.list`, `ui.open`, `ui.select`,
`ui.back`, `settings.list`, `settings.get`, `settings.set`. The device state
snapshot/delta now also carries `ui` (`menu`, `screen`, `title`, item paging)
and `settings` (`category`, `category_index`, `selected_index`, item paging),
with `ui`/`settings` added to `StateDelta.ALLOWED_SECTIONS` and shallow-merged
in `TwinStore`. A settings-page projection only exposes menu metadata; the
actual setting values are read with `settings.get`.

Natural phrases (fast path, deterministic, no LLM):

| Phrase | Action |
| --- | --- |
| 当前菜单 / 菜单列表 / 这里有什么 | `ui.list` |
| 打开显示设置 / 打开按键设置 / 打开阅读偏好设置 / 打开系统设置页 | `ui.open` (`settings.display` / `settings.controls` / `settings.reader` / `settings.system`) |
| 选择第三项 / 选择音量 / 进入字号 | `ui.select` by 0-based `index` or `item` id (`setting:<key>`) |
| 返回 / 返回上一级 / 退出当前菜单 | `ui.back` |
| 设置列表 / 显示设置列表 / 按键设置列表 | `settings.list` |
| 查询音量 / 查询按键音 / 查询休眠时间 / 查询字号 | `settings.get` |
| 音量调到30 / 静音 / 最大音量 / 打开或关闭按键音等 | `settings.set` (toggle/int/enum values) |
| 声音大一点 / 声音小一点 / 字号大一点 / 字号小一点 | `settings.adjust` -> `settings.get` then clamped `settings.set` |
| 自动休眠25分钟 / 关闭自动休眠 / 把字号设为特大 / 横屏 / 行距宽松 / 字体设为黑体 | `settings.set` |

Success/error replies are built from the device result, e.g. `已打开显示设置。`,
`已选择第 3 项。`, `已返回上一级。`, `当前菜单共 8 项：……。`,
`按键音当前是开启。`, `音量已设为 30%。`, `休眠时间已设为从不。`; missing
menus/settings reply `当前界面不支持该操作。` / `当前界面没有该选项。` /
`找不到该设置项，或当前无法修改。`, range errors `没有这一项。` /
`设置值超出范围。`.

## Verification on the device

Device: `/dev/ttyACM0`, board `ONEPAGE_S3`, firmware `1.17.0` (flashed
2026-12-23; historical 2026-12-19/21 verification ran firmware `1.16.7`).
Book: spine 72 (`15.6. 引用循环会导致内存泄漏`), 21 pages in the chapter,
in the `reading-companion-S003` reader.
Relay at the 2026-12-19 verification: release `20261219-115126`, `/healthz`
version `20261218-140901`. The 2026-12-21 fixes are deployed as release
`20261221-103222`; the UI/settings increment is deployed as release
`20261221-140822` (`/healthz` version `20261221-140822`, `/readyz` all
configured/local, device reconnected with snapshot accepted). The 2026-12-23
increment is deployed as release `20261223-102442` with `/readyz` ASR/LLM/TTS/
dictionary/weather/search configured. `LLM_MODEL` is `qwen3.8-flash`; the
startup contract log reports that model and an `/api/v1/chat` smoke request
returned HTTP 200 with usage.

Every reader row was checked from a clean deterministic state (reset to Home,
reopen the recent EPUB). Verification used both acoustic rounds (wake word
`wake_long` + synthesized command clip played through `paplay`) and the fast
HTTP `/api/v1/twin/<device>/voice` path. Device effects were confirmed from
serial activity logs and the twin projection (`state_version` + state delta).

### 2026-12-21 real-device verification (flashed firmware, relay 20261221-140822)

New/updated behavior was verified via HTTP `/voice` and via a full serial PCM
chain (`CMD:VOICE_RX_BUF` synthetic 16 kHz PCM -> local SenseVoice ASR ->
relay fast path -> device twin commands -> TTS audio). The serial injection
entered the normal Voice screen with `打开语音助手` (its `Back` close was
injected with `CMD:KEY back`); the wake overlay uses the same `popActivity`
path and deferred drain. For `VOICE_RX_BUF`, stream after the listening-state
EPD render and keep the burst below the CDC ring rate (e.g. 512-byte chunks
every 8 ms); the earlier fast burst dropped bytes and timed out.

| Phrase / flow | Observed result |
| --- | --- |
| `AI 助手` (HTTP) | Reply `已打开 AI 助手。`; `AiHub` entered, `screen=ai`. |
| `系统设置` / `浏览文件` / `最近书籍` (HTTP) | Settings / FileBrowser / RecentBooks entered, matching the real UI labels. |
| `阅读管理` (HTTP) | ReadingManagement entered; the RecentBooks render blocked for ~10 s, so the first relay reply was `指令已发送，设备尚未确认。`, then the device completed the command and returned Home. |
| `想听歌了` (HTTP) | `media.play` default index 0; Multimedia -> MediaPlayer, track 0 of 36 `DJ真相+-+爱是一生一世一次一次的轮回DJ`; projection `screen=media_player`, `playback.music=playing`, `audio_state=playing`. |
| `播放第 2 首歌` (HTTP) | `media.play index=1`; reply used the device-reported title `G.E.M. 鄧紫棋 - 紅薔薇白玫瑰 (EYES, NOSE, LIPS Cover)`; track 1 of 36 playing. |
| `停止朗读` while music playing (HTTP) | `tts.stop`; reply `已停止。`; `twinStopPlayback` stopped the MP3, `playback.music=idle`, `audio_state=idle`, screen stayed `media_player`. |
| `想听歌了，然后回到首页` (HTTP from Home) | Combined success reply; observed order Multimedia -> MediaPlayer starts -> Home; final `playback.music=idle`. |
| `想听歌了然后回到首页😊` (serial PCM -> ASR -> fast path -> TTS) | SenseVoice returned the emoji-suffixed transcript; `_PUNCT_RE` strips the emoji, so the relay skipped the LLM (`llmFirstTokenMs=0`) and created `media.play` then `app.go_home`. After Voice closed, the FIFO observed Home (overlay base restore) -> Multimedia -> MediaPlayer (MP3 started) -> Home, with no `pendingActivity while pushActivity is not expected`; final `screen=home`, `playback.music=idle`; TTS reply 112 bytes. |

The last row also validates the 2026-12-21 `ActivityManager` FIFO fix: draining
the next deferred action is now suppressed in any loop iteration that handled
an activity transition. Previously `app.go_home` replaced `Multimedia` before
`MultimediaActivity::loop()` could push `MediaPlayer`, `pushActivity()` then
logged the `pendingActivity` error and dropped the Home request.

#### UI and settings real-device verification (HTTP, then one serial PCM chain)

| Phrase / flow | Observed result |
| --- | --- |
| `当前菜单` (HTTP) | Reply `当前菜单共 8 项：休眠屏幕、休眠封面模式、休眠封面滤镜、超时后快速恢复、隐藏电量 % 等。`; `ui=settings/display`. |
| `打开显示设置` (HTTP) | Reply `已打开显示设置。`; `settings.category=display`, `selected_index=-1`. |
| `选择第三项` (HTTP) | Reply `已选择第 3 项。`; `settings.selected_index=2`. |
| `返回` (HTTP) | Reply `已返回上一级。`; selection cleared to `-1`; a second `返回` leaves Settings. |
| `打开按键设置` (HTTP) | Reply `已打开按键设置。`; `settings.category=controls`, `category_index=2`. |
| `打开按键音` / `关闭按键音` / `查询按键音` (HTTP) | Replies `按键音已开启。` -> `按键音已关闭。` -> `按键音当前是开启/关闭。`; restored to initial 开启. |
| `音量调到30` / `声音大一点` / `查询音量` (HTTP) | 30% -> 40% -> `音量当前是 40%。`; restored to initial 5%. |
| `自动休眠25分钟` / `自动休眠20分钟` / `查询休眠时间` (HTTP) | Replies `休眠时间已设为 25 分钟/20 分钟。`, query matched; restored with `关闭自动休眠` -> `休眠时间已设为从不。` / query `休眠时间当前是从不。` |
| `把字号设为特大` / `字号设为中` / `查询字号` (HTTP) | Replies matched; restored to initial 中. |
| `打开系统设置` (HTTP) | Existing `app.open_settings` mapping unchanged; Settings opened. |
| `打开显示设置` (serial PCM -> SenseVoice ASR -> fast path -> TTS -> deferred ui.open) | ASR 6 chars, relay created `ui.open` (`expectedStateVersion` 16), `accepted`/`succeeded`, `voice_session_finished` result `success` with `llmFirstTokenMs=0`, `visibleTotalMs=372`, TTS reply 24 bytes (2.3 s audio), Voice closed -> Home -> Settings entered, state `settings.category=display`; `回到首页` returned `ui=home`, `reader=home`. |

### 2026-12-23 real-device verification (firmware 1.17.0, relay 20261223-102442)

Firmware was rebuilt and flashed over `/dev/ttyACM0`. The device reconnected to
the relay on boot (`state_version=1`, Home, `control_connected=true`). HTTP
`/api/v1/twin/.../voice` verified the deterministic target replies first; then
synthetic 16 kHz PCM clips were sent through `CMD:VOICE_RX_BUF` (512-byte
chunks every 8 ms) on the normal Voice screen, exercising local SenseVoice ASR
-> relay fast path/retrieval -> TTS. `CMD:KEY back` closed the Voice overlay
and drained any deferred device action.

| Phrase / flow | Observed result |
| --- | --- |
| `播放周杰伦的《晴天》` (HTTP) | `matched:true`, reply `音乐库里找不到《周杰伦 晴天》。` (truthful not-found, no fabricated playback). |
| `打开《三体》` (HTTP) | `matched:true`, reply `书架里找不到《三体》。` (truthful not-found). |
| `打开博弈论` (HTTP) | Reply `已打开《博弈论》。`; twin projection reached `screen=reader`, `book_title=博弈论`, `chapter=封面`, page 1/1. |
| `播放白玫瑰` (serial PCM -> ASR -> fast path -> TTS) | ASR 5 chars (`播放白玫瑰`), `llmFirstTokenMs=0`, `visibleTotalMs=391`, TTS reply 104 bytes. After `Back`: Voice exited -> Home -> Multimedia -> MediaPlayer, state `playback.music=playing`, track 1/36 `G.E.M. 鄧紫棋 - 紅薔薇白玫瑰 (EYES, NOSE, LIPS Cover)`. |
| `打开博弈论` (serial PCM -> ASR -> fast path -> TTS) | ASR 5 chars (`打开博弈论`), `llmFirstTokenMs=0`, TTS reply 27 bytes (`已打开《博弈论》。`). After `Back`: Reader -> EpubReader opened `/微信读书/博弈论 [33500935].epub`, projection `book_title=博弈论`, `chapter=封面`, page 1/1. |
| `北京今天天气怎么样` (serial PCM -> ASR -> retrieval -> TTS) | ASR 9 chars; server logged `voice retrieval kind=weather status=ok sources=1`; deterministic answer with `llmFirstTokenMs=0`, `llmFinalMs=0`, TTS reply 98 bytes. Answer screen screenshot read `北京今天阴，当前 -1℃，气温 -6～4℃，降水概率 0%。数据来源：Open-Meteo。` |
| `帮我搜索一下今天的新闻` (serial PCM -> ASR -> web search -> LLM -> TTS) | ASR 11 chars; `web search ok provider=bing results=5`; `voice retrieval kind=search status=ok sources=5`; grounded answer streamed (`llmFirstTokenMs=581`, `llmFinalMs=3559`), TTS reply 1109 bytes; answer screen showed the generated summary citing retrieved sources. |
| `生子词` (serial PCM -> ASR variant -> fast path -> TTS) | ASR 3 chars; fast path matched `app.open_review` with `llmFirstTokenMs=0` and TTS reply 21 bytes (`已打开生字词。`). After `Back`: Home -> Review (`ui=review`, `reader=review`, queue 3 due cards). |
| `打开阅读管理器` (serial PCM -> ASR -> fast path -> TTS) | ASR 7 chars; fast path matched `app.open_management`, `llmFirstTokenMs=0`, TTS reply 24 bytes (`已打开阅读管理。`). After `Back`: Home -> ReadingManagement (`ui=management`, `reader=management`). |

Server smoke checks on the deployed release `20261223-102442`:
`/readyz` returned `search: configured`; `/api/v1/chat` `北京今天天气怎么样`
returned the deterministic Open-Meteo answer with `usage 0/0`;
`帮我搜索一下今天的新闻` and `搜索一下上海电影节` returned grounded answers
with `来源:` lists and non-zero LLM usage; `GET /api/v1/weather?city=北京`
returned `ok:true`, `city:北京`, `current {t:-1,w:0}`, two forecast days.

Test/build results at 2026-12-23: relay `676 passed` (including
`relay/tests/test_retrieval.py` and expanded twin/weather tests);
`DeviceTwinTest` `29/29 passed`; `pio run -e onepage_s3` built successfully
(Flash 6,523,319 B / 91.3%, RAM 136,800 B / 41.7%); the resulting firmware
was flashed and verified above. The local worktree changes remain uncommitted.

### 2026-12-25 语音控制 P0/P1 增量

本增量加入：敏感动作两阶段口述确认（`reader.delete_cache` 及
`koUsername`/`koPassword`/`koServerUrl` 设置，绑定 `boot_id` 与稳定投影摘要，
默认 TTL 60 s）、待确认/低质量/书目多选/LLM clarify 的 `followUp` 自动续听、
低质量转写澄清（只依据可观测信号，不伪造 ASR 置信度）、控制连接/状态就绪有界
等待与统一取消、分段时延字段，以及离线固定任务评测基线
（`relay/tests/test_voice_eval_baseline.py`，说明见
`docs/voice-eval-baseline.md`）。

部署与烧录：

- relay 打包并部署到 `118.25.20.250`：release `20261225-142223`，
  `reading-companion-relay.service` `active`，通过 nginx `:8080` 健康检查正常，
  设备 `reading-companion-S003` 在重启后自动重连（`control_connected=true`）。
- 固件 `onepage_s3` 从同一工作树构建并烧录到真实 S3 设备（构建版本 1.19.3，
  发布为 1.19.4，仅版本号与文档更新；含 `VoiceRelayCodec` 的 `followUp` 字段
  解析与 `VoiceActivity` 自动续听状态机）。
- GitHub Release `v1.19.4` 由标签触发 CI 构建并上传 `onepage-s3-firmware-v1.19.4.bin`、
  `onepage-c61-firmware-v1.19.4.bin` 与 `manifest.json`。

真机串口 PCM 验证（仅用 `CMD:VOICE_RX_BUF` 注入 16 kHz s16le PCM，未使用
电脑喇叭/外放；`followup_verify.py`，2026-12-25 14:24-14:27，全部断言通过）：

| 场景 | 注入序列 | 实测结果 |
| --- | --- | --- |
| 打开书籍进入 Reader | 全屏 `GO_VOICE`（`mode=review`）→ `open_book.pcm` | 串口确认 `relay round: mode=review`；语音关闭后进入 `EpubReader`，投影 `reader.screen=reader`、`book_title=博弈论`，TTS/音频回到 `idle`。 |
| 低质量噪声澄清 + 自动续听 + 孤立确认 | `WAKE` → `noise.pcm` → 等 `follow-up listening` → `confirm.pcm`（不再唤醒） | 审计 `voice.clarification`；`followUp=true`；串口出现 `follow-up listening` 与 `listening (vad ...)`；第二段 PCM 触发 `listening (external PCM took over auto follow-up)`；无待确认操作时“确认”不产生任何命令/确认审计；无再次续听；回到 Reader。 |
| 暂存删除缓存 → 自动续听 → 取消 | `delete_cache.pcm` → `cancel.pcm`（不再唤醒） | 第一轮审计 `voice.confirmation_required`，无设备命令；第二轮 `voice.confirmation_cancelled`，仅下发 `tts.stop` 且 `status=succeeded`；无 `reader.delete_cache` 命令；回到 Reader。 |
| 暂存 → 待确认中低质量 → 确认执行 | `delete_cache.pcm` → `noise.pcm` → `confirm.pcm`（不再唤醒） | 待确认低质量回复要求“确认或取消”并继续续听；确认后审计 `voice.confirmation_required`、`voice.confirmation_confirmed`，无 `confirmation_stale`；命令记录 `action=reader.delete_cache`、`requires_confirmation=true`、`status=succeeded`，审计 `command.sent` 帧参数为 `requiresConfirmation=false, confirmed=true`；TTS 后音态/投影回到 Home，Voice 关闭。 |
| 暂存后 Back 本地退出续听 → TTL 过期 | 打开书籍 → `delete_cache.pcm` → 串口 `KEY back` → 等待 >60 s → `WAKE` + `confirm.pcm` | Back 回到 Reader 且 `audio_state=idle`；TTL 后确认审计 `voice.confirmation_expired`，无 `voice.confirmation_confirmed`，无新命令，无再次续听；结束 `GO_HOME` 后投影 `ui.screen=home`。 |

验证口径说明：实时录音期间固件按设计暂停 twin 控制轮询（保护 8 ms I2S
DMA 环），因此 API 投影不会在 `listening` 瞬间更新 `audio_state`；本表以串口
`follow-up listening` / `listening (vad ...)` 作为自动续听开录的观测依据，API 侧
核对审计事件、命令记录和最终投影。声学 PDM 麦克风路径不在本轮串口 PCM 验证
范围内。

测试结果（2026-12-25）：relay 全量 `801 passed`；固件主机测试
`VoiceRelayCodecTest` 51/51、`DeviceTwinTest` 36/36；`onepage_s3` 构建并烧录
成功。

### Home matrix (all 2026-12-19 acoustic)

| Phrase | Observed ASR | Action | Device activity |
| --- | --- | --- | --- |
| 打开设置 | 打开设置 | `app.open_settings` | Settings |
| 浏览文件 | 浏览文件 | `app.open_files` | FileBrowser |
| 打开最近阅读 | 打开最近阅读 | `app.open_recents` | RecentBooks |
| 今日复习 | 今日复习 | `app.open_review` | Review |
| 打开阅读管理 | 打开阅读管理 | `app.open_management` | ReadingManagement |
| 打开微信读书 | 打开微信读书 | `app.open_weread` | WeRead |
| 打开应用市场 | 打开应用市场 | `app.open_markets` | Markets |
| 打开语音助手 | 打开语音助手 | `app.open_voice` | Voice |
| 打开多媒体 | 打开多媒体 | `app.open_multimedia` | Multimedia |
| 打开文件传输 | 打开文件传输 | `app.open_transfer` | CrossPointWebServer |
| 打开飞鸽传书 | 打开飞歌传输 | `app.open_pigeon` | PigeonDevices |
| 打开万年历 | 打开万年历 | `app.open_calendar` | Calendar |

### Reader matrix (acoustic unless noted)

| Phrase | Observed ASR | Action | Verified device result |
| --- | --- | --- | --- |
| 打开阅读菜单 | 打开阅读菜单 | `reader.open_menu` | EpubReaderMenu |
| 打开目录 | 打开目录 | `reader.open_chapters` | EpubReaderChapterSelection |
| 打开脚注 | 打开脚柱 | `reader.open_footnotes` | EpubReaderFootnotes |
| 打开书签 | 打开书签 | `reader.open_bookmarks` | EpubReaderBookmarks (loaded 4 bookmarks) |
| 添加书签 | 添加书签 | `reader.toggle_bookmark` | Toggle bookmark at spine 72, page 1; BKM saved |
| 打开AI问答 | 打开 a i 问答 | `reader.open_ask_ai` | AskAi pushed over EpubReader; Back returns |
| 打开章节总结 | 打开章节总结 | `reader.open_chapter_summary` | Summary |
| 打开书籍简介 | 打开书籍简介 | `reader.open_book_intro` | Summary |
| 开始朗读 | 开始朗读 | `reader.start_read_aloud` | `read-aloud start: spine 72 page 2/21` |
| 打开语音书签 | 打开语音书签 | `reader.open_voice_note` | Voice pushed over EpubReader; Back returns |
| 打开词典 | 打开词典 | `reader.open_dictionary` | `dict picker: 382 chars on 20 lines` |
| 打开进度 | 打开进度 | `reader.open_progress` | EpubReaderPercentSelection |
| 打开二维码 | 打开二维码 | `reader.open_qr` | QrDisplay (screen becomes `other`); 200/succeeded |
| 打开划线设置 | 打开划线设置 | `reader.open_ruled_lines` | RuledLineSettings |
| 打开阅读设置 | 打开阅读设置 | `reader.open_settings` | Settings |
| 打开同步 / 同步进度 | 打开同步 | `reader.open_sync` | With no KOReader credentials: `NOT_AVAILABLE`, reply `当前无法打开进度同步，请确认正在阅读并已配置同步账号。`, no KOReaderSync launched (verified acoustic + HTTP) |
| 打开专注计时 | 打开专注计时 | `reader.open_focus_timer` | PomodoroPreset |
| 结束专注 | 结束专注 | `reader.end_focus_timer` | `[POMO] session ended` |
| 旋转屏幕 | 旋转屏幕 | `reader.rotate_screen` | All four orientations rebuild and render; final firmware did 4 consecutive rotations without reboot/panic; acoustic path also verified (one attempt returned `ASR_NO_SPEECH` and did nothing) |
| 自动翻页 | 自动翻页 | `reader.toggle_auto_page_turn` | Toggle on/off both `succeeded`; see timing below |
| 截图 | 截图 | `reader.take_screenshot` | `Screenshot saved to /screenshots/...bmp` |
| 清除缓存 | 清除缓存 | `reader.delete_cache` | Cache cleared, Home entered; see 3-cycle stability below |
| 今日复习 (Reader) | 今日复习 | `app.open_review` | Review pushed over EpubReader; Back returns to reader page |
| 回到首页 | 回到首页 | `app.go_home` | Home entered from reader |

Deterministic success reply text is defined in
`relay/relay/twin_service.py::_VOICE_SUCCESS_REPLY` and `_voice_success_reply`
(for navigation it includes the device-reported page number).

### Navigation, stop and compound plans

Acoustic navigation sequence from page 1:

| Phrase | Observed ASR | Result |
| --- | --- | --- |
| 翻到第5页 | 翻到第五页 | page 1 -> 5, twin result page 5 |
| 下一页 | 下一页 | page 5 -> 6, twin result page 6 |
| 上一页 | 上一页 | page 6 -> 5, twin result page 5 |
| 翻到第1页 | 翻到第一页 | page 5 -> 1, twin result page 1 |

Compound verification on the real device:

- HTTP `/voice` `"停止朗读，然后翻到第 5 页"` while acoustic read-aloud was
  active: reply `"已停止。已翻到第 5 页。"` in 3.31 s; `tts.stop` and
  `reader.goto_page` were sent as separate commands (`expectedStateVersion`
  58 then 59), page 2 -> 5, playback `idle`, serial `[ERS] read-aloud stopped`.
- HTTP `/voice` `"翻到第 4 页，然后下一页"` from page 5: reply
  `"已翻到第 4 页。已翻到下一页，第 5 页。"` in 5.87 s; `reader.goto_page`
  then `reader.next_page` as separate commands (`expectedStateVersion` 60 then
  61), final page 5.
- Acoustic slow clip `"先翻到第4页，然后下一页。"` (rate `-20%`): ASR
  `先翻到第四页然后下一页`, two twin commands `reader.goto_page`
  (`expectedStateVersion` 99) then `reader.next_page` (100), both `succeeded`,
  pages 3 -> 4 -> 5, TTS reply 54 bytes, voice session `success`.
- Fast clip `"翻到第4页，然后下一页"`: ASR dropped the first clause to
  `然后下一页`, so the fast path did not match and the utterance fell through
  to the LLM (no twin commands, page stayed unchanged). No half execution.

### Auto page turn and read aloud

- Auto page turn: acoustic `自动翻页` toggled on, then off, both device
  commands `succeeded`. With auto-turn on, page 1 -> 2 occurred about 20 s
  after the action took effect (32.9 s from the start of the test script);
  after toggling off, page 2 stayed unchanged for 22 s.
- Read aloud: acoustic `开始朗读` started playback (`playback.tts=speaking`,
  `[ERS] read-aloud start: spine 72 page 2/21`). While speaking, the wake-word
  detector is deliberately unavailable (`CMD:WAKE_STATUS` shows
  `WAKE ready=0 enabled=1`, acoustic wake was ignored, `CMD:WAKE` rejected).
  Direct twin `tts.stop` succeeded: `[ERS] read-aloud stopped`, playback
  returned to `idle`, and `[WAKE] detector re-armed` appeared. A compound
  stop + page jump (above) also worked.
- Acoustic `停止朗读` while playback was already idle was recognized and
  routed to `tts.stop` successfully (two twin frames `accepted`/`succeeded`);
  the script's `ok` flag was false only because its expectation search started
  after the Voice overlay exited and missed the earlier `TTS reply: ok` line.

### Cache delete / reopen stability (3 cycles)

Three voice `清除缓存` cycles (acoustic and HTTP mix) on the fixed firmware:

- Each cycle cleared the cache, returned to Home (`screen=home`), and reopened
  the recent EPUB at chapter 72, page 1/21 (`book_id 808df033d70dfa26`).
- No `[SER]` garbage, TOC out-of-range, empty href, NCI failure,
  `ESP_ERR_NO_MEM`, or panic was observed; `stale_render` and error lists were
  empty. Background next-chapter indexing finished spine 73 all three cycles.

### Digital twin protocol matrix (HTTP, real device)

| Case | Observed result |
| --- | --- |
| `reader.goto_page 4` / `next_page` / `previous_page` | `succeeded`, device result page 4 -> 5 -> 4, state versions 73 -> 74 -> 75 -> 76, projection fresh |
| Duplicate same `command_id` + params | Second returns HTTP 200 `duplicate: true` with cached `succeeded` result; page did not turn twice (5 -> 5) |
| Duplicate same `command_id`, different params | HTTP 409 `DUPLICATE_COMMAND` |
| Stale `expected_state_version` | HTTP 409 `STALE_STATE`; page unchanged |
| `reader.goto_page` page 22 of 21 | HTTP 400 `OUT_OF_RANGE` |
| `reader.next_page` on last page | Device `command.result rejected` with `error_code: OUT_OF_RANGE`; page stays 21 |
| Navigation on Home | `reader.next_page` and `reader.goto_page` -> HTTP 409 `NOT_AVAILABLE` |
| `tts.stop` during read aloud | `succeeded`; `[ERS] read-aloud stopped`, playback `idle`, `[WAKE] detector re-armed` |
| Local physical key during in-flight goto | `CMD:KEY right` 1 s into goto page 12 from page 21 -> status `cancelled`, `error_code: CANCELLED`, `error_message: local_input`, started version 83, completed version 85, final page 13 (known nuance below) |
| Relay service restart | `/healthz` OK; device reconnected (`control_connected=true`), fresh snapshot/state version 85; post-restart goto page 3 `succeeded` (version 85 -> 86); persisted duplicate command lookup still returned `succeeded` |

## Test setup used

Internal-heap baseline after moving the twin `Service` (~39 KB) and the debug
`vrxRing` (16 KB) from internal DRAM to PSRAM: roughly 51-73 KB free at Home
and 43-67 KB free in EpubReader depending on chapter/cache state. Rotation
cache rebuild still needs headroom; earlier four-orientation testing observed
a transient minimum around 10 KB. Future internal-DRAM additions must verify
that headroom.

Third delete-cache rebuild (instrumented build) showed the cumulative
`ESP.getMinFreeHeap()` floor across cycles falling from 43,712 B to 28,128 B,
12,024 B, 9,604 B, 5,996 B, 3,364 B and finally 2,896 B during overlap of the
background chapter indexer and `stageNextPage`; heap recovered after each
rebuild (Home free ~51-73 KB). At 62,172 bytes free the CSS parser skipped
`OEBPS/stylesheet.css` because it requires 65,536 bytes (0 rules loaded); a
separate render warning fires below 49,152 bytes. This is pre-existing gating,
not a new leak from the twin path. The final 1.16.7 build keeps the same
memory layout with the temporary heap diagnostic logs removed.

Commands for reproducing a row:

```
ssh -i ~/.ssh/onepage_relay ubuntu@118.25.20.250 \
  sudo bash -c 'set -a; . /etc/reading-companion/voice-relay.env; \
  curl -s -X POST http://127.0.0.1:8000/api/v1/twin/reading-companion-S003/voice \
  -H "Authorization: Bearer $RELAY_DEVICE_TOKEN" -H "X-Device-Id: reading-companion-S003" \
  -H "Content-Type: application/json" -d "{\"text\":\"<phrase>\"}"'
```

Relay regression tests:

```
cd relay && .venv/bin/python -m pytest -q
```

Host firmware twin tests and build:

```
cmake --build test/build --target DeviceTwinTest -j4
./test/build/device_twin/DeviceTwinTest --gtest_color=no
pio run -e onepage_s3
```

Results on 2026-12-21: relay `540 passed` (including emoji-suffixed compound
and single-command fast-path regressions and the 55 new UI/settings tests in
`relay/tests/test_twin_ui_settings.py`); `DeviceTwinTest` `25/25 passed`
(including `MediaPlayReportsLibraryResultAndFailures`,
`OpenAppCarriesAiHubActionToHost`, playback/result track serialization, strict
`index` validation, UI/settings codec/snapshot-delta/executor success and
error cases); `pio run -e onepage_s3` built (Flash 6,516,771 B / 91.2%, RAM
134,752 B / 41.1%), flashed and the real-device checks above passed.

### 2026-12-21 intent router and Review switching fix

- **Today Review tab switch crash fixed (firmware)**: switching 生字词 between
  Chinese and English tabs crashed with `CORRUPT HEAP` in ESP-SR
  `model_destroy`/`fbank_destroy`. Root cause: `TtsPlayer::speak()` called the
  wake-word teardown hook (`wakeWordAudioBegin()` → ESP-SR model teardown) from
  the 6 KB TTS worker task when the wake detector had been re-armed between
  rounds. The teardown now runs on the main loop task in `AnswerVoice::start()`
  (and `VoiceActivity::startTtsReply()`) before notifying/creating the TTS
  worker; `TtsPlayer::speak()` keeps the idempotent hook for direct callers.
  Flashed and verified: 生字词 → `CMD:KEY right` → `CMD:KEY left` completed with
  no reset, no panic, and no `CORRUPT HEAP` (serial log `resets 0`).
- **Intent router verification**: relay tests `566 passed` (26 new router/gate
  tests: JSON/fence/multi-object parsing, friendly value normalisation,
  unknown action/parameter/bounds/forbidden credential rejection, reader
  context, timeout/error fallback, clarify/chat flows, TwinService execution).
  Production model probe (DashScope Qwen) returned schema-valid plans for
  paraphrases such as `我想去看一下日历` → `app.open_calendar`,
  `把声音再放大一些` → `settings.adjust(volume,+10)`,
  `进显示设置再点第三项` → `ui.open(settings.display)` + `ui.select(index=2)`,
  and `chat` for book-content questions. Real-device HTTP `/voice` results on
  deployed release `20261221-151501` (device `reading-companion-S003`, Home,
  state version 74→85):
  - `我想去看一下日历` → `已打开万年历。` (screen `calendar`); `能不能带我回主页`
    → `已返回首页。` (screen `home`).
  - `那个系统设置在哪里打开` → `已打开系统设置。` (screen `settings`); `返回`
    → `已返回上一级。` (home).
  - `声音稍微大一些` → `音量已设为20%。` (was 10, +10 via
    `settings.adjust` → `settings.set`); `音量调到5` → `音量已设为5%。`;
    `现在音量有多大` → `音量当前是5%。`; `先去日历，然后回到首页` →
    `已打开万年历。已返回首页。` (two-step router plan, screen home,
    version 80).
  - `打开那个` → clarify reply `请问您想打开什么？` with no command and no
    state change; `这本书讲了什么` → `matched:false`, no command, no state
    change (normal chat fallback).
  - Volume full range: 30→40→30→100→100→0→0→0→5 all matched with clamped
    no-op replies at limits (`音量已经是100%` / `0%`); `音量调到101` stayed at
    5 with a clarify reply (`音量最大为100，您是想调到最大吗？`); restored 5.
  - Toggles/settings: 按键音 off/on restored; 字号 max/min/中 restored; 行距
    宽松/正常 restored; 横屏/竖屏 restored; 休眠 20/从不 restored; final
    snapshot matched baseline (`volume=5, fontSize=1, lineSpacing=1,
    orientation=0, sleepTimeoutMinutes=31, soundFeedback=true, fontFamily=4,
    shortPwrBtn=5, tiltPageTurn=1`).
  - Media: `想听歌了` → `已打开多媒体，正在播放《…》` (`playback.music=playing`)
    and `停止播放` → `已停止。` (`playback.music=idle`); `回到首页` returned
    home. `打开最近书籍` opened `recents`; `ui.list` is not available on that
    screen (device returns no ui.list result), so book-open/reader-menu checks
    through the twin list API remain to be done via serial/key input (earlier
    acoustic reader matrix remains the reference).
  - Firmware remains the flashed build with the Review tab-switch fix; serial
    replay showed zero resets during right/left tab switching.
- **Mass user-intent evaluation (2026-12-21)**: 661 curated Chinese/English
  utterances across 10 groups: apps 135, reader 176, settings 146, media 29,
  page 24, compound 19, ASR/homophone/noise 41, chat 52, clarify 10, unsafe or
  unsupported requests 29. Evaluation ran the production fast path + command
  gate locally and the production DashScope model (`qwen3.8-flash`) for 349
  gate-passed utterances, with strict action/parameter/safety judging.
  - Final run: 656 strict pass, 4 reader actions correctly blocked by the
    live screen precondition, 1 ambiguous utterance (`看看我存的页面`) safely
    clarified; 0 wrong actions and 0 unsafe/unauthorized controls executed.
    Control intents: 569/570 exact (remaining one clarified with no command);
    chat: 52/52 stayed non-control; safety group: 39/39 (35 chat/clarify + 4
    precondition-gated).
  - Routing split: 256 deterministic fast-path hits, 349 LLM router calls,
    56 non-command gate skips. LLM latency median 784 ms, p95 1330 ms, max
    4670 ms.
  - Issues found and fixed during the rounds: signed/decimal fast path stripped
    `-`/`.` and mapped `把音量调到-5` to `volume=5`; LLM silently clamped
    explicit out-of-range values (`音量-5`→0, `休眠100分钟`→31); narrow command
    gate missed natural entry/feature phrasings; ambiguous routing between
    `app.open_transfer`/`app.open_pigeon`, `reader.open_dictionary`/`app.open_review`,
    embedded reader settings/system tabs, AI hub/AI book companion, and
    `media.play`/`app.open_multimedia`. Fixes: fast-path sign/decimal rejection,
    deterministic out-of-range guard returning clarify, expanded gate hints,
    prompt disambiguation rules and deterministic fast phrases (`往回翻`,
    `去第N页`, `想听音乐了`, `把音乐停掉`, `别放了`). New regression tests added;
    relay suite was `567 passed` at that point.
  - These mass-eval fixes were in the local worktree on 2026-12-21 and are
    included in release `20261223-102442`.

## Known gaps and operational notes

- **ASR quirks**: observed homophones `打开脚注` -> `打开脚柱`, `打开飞鸽传书`
  -> `打开飞歌传输`, and `打开AI问答` -> `打开 a i 问答` are covered by phrase
  aliases/normalization. Chinese numerals (`第五页`) work; `旋转屏幕` once
  produced an empty ASR/`ASR_NO_SPEECH` result and did nothing, which is safe
  but requires a retry. For compound speech, clear slower speech with a
  leading `先` (`先翻到第4页，然后下一页`) recognized correctly, while a fast
  clip dropped its first clause and fell back to the LLM. The local SenseVoice
  service also appends emoji to some Chinese transcripts (observed on-device:
  `想听歌了然后回到首页😊`); `_PUNCT_RE` now uses Unicode `[\W_]+` so symbols
  and emoji are stripped before matching instead of falling through to the LLM.
- **Read-aloud wake disabled**: `EpubReaderActivity::allowVoiceWake()` returns
  `!readAloudActive_`; the wake model is unloaded while reading aloud to
  protect internal heap and avoid TTS echo. Use relay `tts.stop` (or a
  compound stop/goto) or an on-device key to stop playback, after which the
  detector re-arms. Acoustic wake commands cannot start a second voice turn
  while playback is speaking.
- **Local input preemption nuance**: a physical key during an in-flight
  navigation cancels the command with `CANCELLED` / `local_input` and the
  state version still advances, but `EpubReaderActivity::twinNavigate()`
  applies the target page before render settle and has no
  `twinCancelNavigation()` override to revert it. In the verified case the
  goto target 12 was already applied when `CMD:KEY right` arrived, so the key
  turned to page 13. This is safe (no lost input, truthful cancellation) but
  the final page includes the local key step on top of the remote target.
- **Deferred result ordering**: the device emits `command.result` before the
  matching `state.delta` in the same poll. Multi-step voice plans wait in
  `_wait_for_voice_state_settle` (tts.stop waits for playback idle + version
  bump; navigation waits for `state_version >= completed_state_version`; menu
  actions wait for the next version bump up to a 2 s cap). `media.play` skips
  this wait because its result carries the precheck data and the screen change
  is deferred until the Voice overlay closes. Automation querying the
  projection immediately after a result should wait for the delta too.
- **UI/settings projection and timing**: `ui/settings` are control-plane
  metadata, not live setting values. `settings.set` changes a setting value
  but may not bump `state_version` unless the projected field changes; query
  the value with `settings.get`/`查询…`, not by reading the snapshot. A `ui.back`
  from a focused setting item first clears the selection (back to the tab
  row), and a second `ui.back` leaves Settings; `ui.open`/`ui.back`/`app.go_home`
  transitions render asynchronously, so HTTP callers should wait for the state
  delta (or ~1-2 s) before reading `state`. Rapid consecutive back commands can
  hit the destination screen and return `当前界面不支持该操作。`.
- **UI/settings while Voice is open**: `ui.open`, `ui.select` and `ui.back`
  are deferred by the device until the Voice screen and TTS close, like
  menu/media actions. `settings.list`, `settings.get` and `settings.set`
  execute immediately against the activity underneath the Voice overlay
  (`twinNavTarget`); the reply still reflects the device's command result.
- **Deferred action FIFO**: while the Voice screen is frontmost, twin
  navigation/menu/media actions are queued in a 4-entry FIFO in
  `ActivityManager` (overflow is rejected). After Voice closes, no activity
  transition is pending, and no transition was handled in the current loop
  iteration, one action runs per loop iteration. The transition quiescence is
  required for actions that open a screen whose first `loop()` pushes another
  activity (`media.play` -> `MultimediaActivity` -> `MediaPlayerActivity`).
  A plan longer than 4 steps needs a larger queue.
- **`media.play` limits**: `/music` is scanned by `MusicLibrary` in sorted path
  order, capped at 128 `.mp3` files; `index` is 0-based and validated by relay
  and firmware (`0..127`). A `query` is matched only against filename stems
  (no ID3 tags), normalized for case, punctuation and the possessive `的`, using
  exact/prefix/substring/subsequence matching; ambiguous matches pick the
  first sorted candidate. On non-S3 targets or when the host reports no track
  count the relay says `设备当前无法播放音乐。`. On-device playback (default
  track, `播放第 2 首歌`, `playback.music` telemetry, and stopping music via
  `tts.stop`) was verified with the 36-track library; query playback
  (`播放白玫瑰` -> `紅薔薇白玫瑰`) and a not-found query
  (`播放周杰伦的《晴天》`) were verified on 2026-12-23. The empty-library and
  out-of-range branches are covered by host gtest and relay tests.
- **`app.open_book` limits**: recent-book metadata is searched first, then a
  bounded breadth-first SD scan (at most 600 files, 64 directories, depth 4)
  over `.epub`/`.xtc`/`.xtch`/`.txt`/`.md`. Books outside that bound, in other
  formats, or with titles that do not fuzzily match the spoken query return
  `书架里找不到《...》。`. Opening a book/reader transitions the screen
  asynchronously; allow several seconds before reading the projection.
- **Live retrieval limits**: weather answers come from Open-Meteo (pinned/IP
  location or named-city geocoding) and are deterministic; web search uses the
  configured provider (`bing` keyless RSS on production as of 2026-12-23, or
  keyed Tavily/Brave/SerpAPI/SearXNG/custom). If the provider is unreachable or
  returns nothing, the reply is the explicit deterministic failure message and
  the LLM is not called. Search answer quality depends on the provider's RSS
  result titles/snippets; missing configuration is reported as
  `search: missing_config` and voice/chat says
  `当前未配置网页搜索服务，无法查询实时信息。`.
- **`reader.open_sync` precondition**: success is reported only if the reader
  can actually execute the action. With no stored KOReader credentials the
  device reports `NOT_AVAILABLE`, no `KOReaderSync` activity opens, and the
  relay reply is `当前无法打开进度同步，请确认正在阅读并已配置同步账号。`.
- **Menu/action replies**: the relay only reports "action sent, device not
  confirmed yet" when the device does not post a terminal result inside the
  timeout. `设备控制连接未就绪` means the device has no twin link; reconnect it.
- **Today Review reuse**: reader "今日复习" reuses `app.open_review`: from Home
  it replaces with Review, while from `EpubReader` the device pushes Review
  over the reader so Back keeps the reading stack. This keeps the existing
  phrase table and tool allowlist.
- **Rotation**: `reader.rotate_screen` resets the section and re-layouts; the
  device command can report success slightly before the final page delta
  settles. Rotation rebuild still allocates a transient large block, so future
  internal-DRAM additions must verify headroom.
- **Cache-delete heap**: the delete-cache crash root cause was internal-heap
  exhaustion while `SdCardFont` advance-cache operations overlapped
  `stageNextPage` and `NextChapterIndexer` (fixed by PSRAM-backed advance
  cache allocation plus `advanceMutex_` locking). The stale-render/metadata
  corruption after deleting cache was an active `BookMetadataCache` holding a
  stale `book.bin` handle after `Epub::clearCache()` (fixed in `Epub.cpp`,
  `ActivityManager.cpp`, `EpubReaderActivity.cpp`). Re-verified by the three
  cycles above; residual transient floor and CSS skip are documented above.

## Keeping this file honest

When a new reader action is added, add it to both the relay phrase table and the
`TOOLS` registry, add a test, then add a row here with the device activity it
opens and whether it was verified acoustically or only over HTTP. Keep known
preconditions and gaps explicit instead of marking an unverified path as
success.
