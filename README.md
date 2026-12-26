# OnePage Reader — 固件

**当前固件版本：1.20.0**

> **1.20.0 更新要点**
> - **本体模型 + 数字孪生语音路由**：新增轻量、版本化的语义动作索引，复用现有 `tool_registry` 与 `voice_commands` 的规范动作和 ASR 变体；支持中文同音错字与拼音型 ASR 候选召回，并结合当前 Reader/Home Twin 上下文排序。
> - **候选约束的 LLM 解析**：LLM 只接收当前语音对应的有限候选动作；候选集合外的 action 在服务端直接拒绝，随后仍经过参数、实时 Twin 前置条件和设备真实回执校验，不把模型回复当作执行成功。
> - **服务端测试与调研**：新增本体候选召回、拼音容错、上下文排序和候选越权拒绝测试；保留 `docs/ontology-twin-intent-research.md` 调研报告供后续 SHACL/RDF 评估。

> **1.19.7 更新要点**
> - **修复更新时看门狗重启**：固件校验/写入期间暂停本地唤醒词任务，并在校验分块间让出 CPU；避免 S3 在下载完镜像后校验阶段触发任务看门狗重启（更新实际未写入）。

> **1.19.6 更新要点**
> - **增强检查更新可靠性（国内网络可用）**：固件更新改为从中继服务器镜像读取 `<relay>/firmware/manifest.json`（未配置中继时回退到 `http://118.25.20.250:8080/firmware/manifest.json`），并从同一服务器下载对应板卡的合并镜像；不再直连 GitHub API/Release（存在每 IP 60 次/小时限制，且国内网络常无法访问 `github.com` 发布资产）。服务端可用 `relay/tools/sync-firmware.sh` 同步最新 Release 固件。

> **1.19.5 更新要点**
> - **修复“检查更新”**：改为查询本仓库（`zhou19830318/Reading_Companion_S3`）的 GitHub Releases，按板卡选择 `onepage-s3-firmware-*.bin` 或 `onepage-c61-firmware-*.bin`，正确比较 `v` 前缀版本号；下载到 SD 卡后按原始分区方式写入备用 OTA 分区并切换启动分区，不再使用会拒绝 OnePage 镜像的 `esp_https_ota`。检查结果会立即刷新界面。
> - **修复“SD 卡固件更新”**：支持直接选择官方 Release 的合并 0x0 镜像（bootloader @0x0、分区表 @0x8000、应用 @0x10000）或本地构建的 app-only `firmware.bin`，校验应用切片的大小/校验和/SHA256 后只写入应用分区；不再把合并镜像误判为无效固件。

> **1.19.4 更新要点**
> - **敏感语音操作二次确认**：删除书籍缓存、修改 KOReader 账号等敏感动作先口述确认再执行；确认绑定设备启动 ID 与稳定状态摘要，默认 60 秒过期；取消只发送停止朗读，不执行原动作。
> - **多轮语音自动续听**：确认提示、澄清提问、书目多选等待回答的回复会带 `followUp`，TTS 播完后自动重新开麦，不需要再次唤醒；按返回键可退出续听。
> - **低质量转写澄清与就绪等待**：空文本、纯符号、重复噪声等不执行命令并请用户重说；设备离线或状态未就绪时有界等待并如实回复；`session.done` 上报分段时延。
> - **语音控制评测基线**：新增离线固定任务测试（`relay/tests/test_voice_eval_baseline.py`）与真机串口 PCM 验证记录（`docs/voice-eval-baseline.md`）。

> **1.19.3 更新要点**
> - **语音采集与命令路由优化**：修复软件 PDM CIC 解码中的错误直流偏置；降低音频实时日志负载；VAD 增加启动环境噪声基线和自适应阈值，改善远场/低音量语音采集；扩大语音意图路由对“帮我/请/我想”等祈使表达的覆盖，同时继续经过严格工具校验和设备状态门禁。

> **1.19.2 更新要点**
> - **修复语音采集卡顿**：语音聊天/键盘听写在采集期间暂停中继写入，采集结束后一次性上传缓冲 PCM；会议助手改用 PSRAM 环形缓冲与独立采集任务，主循环阻塞时麦克风仍持续采集，避免丢帧与卡顿。
> - **手动语音确认模式**：手动模式下先执行设备指令；未命中指令时停在转写确认页，由用户确认后再发送，不再自动调用 LLM。
> - **服务端朗读文本净化**：LLM 系统提示改为纯文本口语输出；TTS 朗读前清理 Markdown 标题、列表、代码块、链接、表格与表情符号等装饰字符，避免把标记读出来。

> **1.19.1 更新要点**
> - **修复本地匹配未过滤表情符号**：`BookMatch` 规范化现在会丢弃表情符号、变体选择符与常见符号区段，与 relay 的 ASR 文本清理保持一致；修复书名/歌名在 ASR 附带 😔 等表情时匹配失败的问题。

> **1.19.0 更新要点**
> - **书籍目录同步与解析**：设备通过数字孪生通道把本地书单目录同步到 relay；relay 对“打开某书 / 继续阅读 / 上一本”等语音请求按书名、拼音与上下文解析，支持模糊音、追问候选与直接返回本地路径，不再依赖 LLM 猜书名。
> - **本地书籍匹配加固**：固件按 Unicode 码点规范化书名（忽略大小写、全半角、标点与“的”），支持精确路径、`@recent` / `@previous` 打开；媒体查询同样清理 SenseVoice 的 `mp3` 前缀噪声，较弱的近期记录不再挡住 SD 卡更匹配的书。
> - **语音动作即时执行**：数字孪生命令排队后立即执行，不再等待 TTS 播放或多余的首页刷新，翻页/打开书籍/媒体播放响应更快。
> - **ASR 文本与热词**：relay 统一清理识别结果中的表情符号、控制符和特殊标签，语音命令忽略句末标点；新增可选工具按设备书籍目录生成 DashScope ASR 热词表（`ASR_VOCABULARY_ID`）。

> **1.18.1 更新要点**
> - **修复 C61 语音控制重启**：把数字孪生控制指令的大结构移出主循环栈，ESP32-C61 上通过电源键语音打开设置、日历等指令不再因 `loopTask` 栈溢出而重启；S3 行为不变。

> **1.18.0 更新要点**
> - **实时检索**：聊天/语音的天气问题由 relay 基于 Open-Meteo 生成确定性中文回答（支持城市名/自然语言问句）；可选网页搜索 provider（Tavily/Brave/SerpAPI/SeArXNG/Bing/自定义），未配置时如实回复「未配置」，不编造。
> - **天气服务增强**：`/api/v1/weather` 支持 `city` / `query` 参数，按解析后的城市键控缓存；`/readyz` 报告 `search` 状态。
> - **VoiceRelay 数字孪生与意图路由**：复合指令、相对调整、设置查询/打开设置分页、媒体播放与停止、Home 恢复；设置语音控制支持越界澄清。
> - **C61 固件**：编译期屏蔽喇叭、加速度传感器、温湿度相关功能与菜单，保留 PDM 麦克风、Wi-Fi/蓝牙、会议助手、阅读引擎等其余功能。
> - **relay 部署**：env 示例新增 `WEB_SEARCH_*` 配置与别名；离线字典与 systemd/nginx 不变。

> **1.17.0 更新要点**
> - **语音数字孪生与意图路由**：新增 `VoiceRelay` 数字孪生控制通道（`lib/DeviceTwin/`、`relay/relay/twin_service.py`、`tool_registry.py`），设备状态投影、命令下发与回执；语音命令经分层意图路由（精确短语快速路径 → LLM 严格 JSON 计划 → 确定性校验门）执行，非命令问题回退原聊天 LLM；支持复合指令、相对调整（音量/字号）、设置查询/打开设置分页、媒体播放与停止、Home 恢复等。
> - **设置语音控制**：支持音量、字号、行距、字体、方向、休眠、开关类设置的直接设置与查询；越界值（如音量 -5、休眠 100 分钟、字号 4）返回澄清，不静默夹到边界。
> - **生字词切换重启修复**：主循环任务提前释放 ESP-SR 唤醒模型，避免 TTS worker 释放 PSRAM 引发堆损坏；生字词右/左切换不再重启。
> - **relay 部署**：`install.sh` 幂等升级、环境文件保留、systemd/nginx、离线字典；生产 release 时间戳随部署更新。

> **1.16.7 更新要点**
> - **恢复 C61 的会议助手**：会议助手只依赖 PDM 麦克风（录音 → 中继逐句转写 → 生成纪要，结果在屏幕上阅读），不需要 MAX98357A 功放，因此 C61 镜像重新提供 AI 中心第三张卡片「会议助手」，与 S3 一致。C61 其余 `BOARD_HAS_*`（温湿度、RTC、扬声器、加速度计）仍按板级能力在编译期排除。
>
> **1.16.6 更新要点**
> - **C61 旧板移除会议助手**：该板没有 MAX98357A 功放（也未装 SHT30 / RTC / 加速度计），AI 中心第三张卡片「会议助手」在 C61 构建中不再出现，相关界面与代码一并从该镜像编译排除；S3 构建不受影响，仍是 AI 对话 / AI 生图 / 会议助手三张卡片。
> - **Releases 同时提供两块板固件**：`onepage-s3-firmware-*.bin`（ESP32-S3R8）与新增的 `onepage-c61-firmware-*.bin`（ESP32-C61，`[env:onepage]` 构建）。两者都是含 bootloader 与分区表的 `0x0` 合并镜像；网页安装器的 `manifest.json` 仍只指向 S3。
> - 板级能力开关集中到 `lib/hal/BoardFeatures.h`：C61 用 `BOARD_HAS_*` 在编译期排除温湿度、RTC、扬声器、加速度计与会议助手，S3 路径行为不变。
>
> **1.16.5 更新要点**
> - 修复未联网时点开收藏电台导致设备重启：Wi-Fi 未连接时播放器不再直接发起 DNS / TLS；收藏列表仍可离线查看，点播会先打开 Wi-Fi 选择页，连接成功后再播放。
>
> **1.16.4 更新要点**
> - 网络电台首页改为 **收藏电台 / 华语 / 国际 / 搜索** 四个入口；长按确认收藏 / 取消收藏，收藏单独保存在 `/.crosspoint/radio_favs.bin`。
> - 华语 / 国际列表先探测候选流，只显示能返回音频的电台，结果缓存 12 小时；列表第一行为「重新扫描」。
> - 未联网时，搜索与重新扫描会先自动连接已保存网络，失败或取消则留在当前列表。
>
> **1.16.3 更新要点**
> - Web 设置页：修复开关（toggle）被行标签的 `flex:1` 拉满整行的问题，恢复为右侧 44×24 开关；移动端与桌面端排版对齐。
> - 「恢复默认 / 重启」按钮不再把标签折成两行；四个 Web 页面共用同一设计系统，已一并更新。
>
> **1.16.2 更新要点（无功能变更）**
> - 仓库文档收敛：只保留当前有效的使用、部署、架构与硬件事实文档；已完成的任务记录、开发计划、UI 走查与历史 PRD 移出仓库（可在 git 历史中追溯）。
> - 新增 [硬件与构建事实](./docs/hardware.md)：SoC / flash / PSRAM、完整引脚表、分区、工具链与真机验证清单。
> - 删除重复的 `lib/open-onepage-sdk/` 副本；修正用户指南、文件格式（`book.bin` v8 / `section.bin` v28）与 relay 部署文档中的过期描述。
> - 固件行为与 1.16.1 相同，仅重新构建以对齐仓库状态。
>
> **1.16.1 更新要点**
> - 修正会议助手「开始会议纪要」按钮提示超出屏幕右边缘的问题（改用短标签「开始」，正文仍完整说明会做什么）。
>
> **1.16.0 更新要点**
> - **微信读书**：扫码登录后同步书架与阅读进度；书架首行可直接搜索书城，选中即下载整本并缓存为 EPUB 到 SD 卡 `/微信读书`，之后离线阅读；打开书籍时读取手机端章节位置，退出时把本机进度排队，下次在线进入书架自动上传。
> - **会议助手**（AI 中心第三张卡片）：一次长录音对应一个 relay `meeting` 会话，逐句转写并按分钟分段时间轴；结束后由 relay 用整场逐字稿生成结构化纪要（主题 / 要点 / 待办），设备上分页查看纪要与逐字稿。
> - **阅读管理**：首页把「阅读统计」与「阅读计划」合并为「阅读管理」一个入口，磁贴恢复 8 格。
> - **语音链路**：录音期间关闭 Wi-Fi modem sleep，避免 40 ms PCM 帧被拉长导致整段识别为空白；上行发送失败会记录前几次错误，便于定位断连。
> - **relay**：本地 SenseVoice 按 `LOCAL_ASR_CHUNK_SECONDS`（默认 20 s）分块顺序转写，支持超过 30 秒的会议；分块使用独立的批量读取超时 `LOCAL_ASR_TIMEOUT_SECONDS`（默认 60 s），不占用 `ASR_FINISH_TIMEOUT` 的实时预算，本地端点显式直连、不继承宿主机代理；会议模式拥有独立的音频上限、纪要 token 预算与超时。
> - **构建**：`gh_release` / `gh_release_rc` / `slim` 统一继承 `onepage_s3_common`，发布固件固定为 OnePage S3（ESP32-S3R8）板卡，避免误用 C3 板卡定义。
>
> **1.15.0 更新要点**
> - 全新「生字词」：中文查字成功自动收录，英文词卡可手动「加入生词」；首页按「中文生字 / 英文生词」分栏复习，支持「想不起来 / 有点印象 / 这词我会」自评，离线可用，联网后同步 relay。
> - 英文词卡整页显示 IPA 音标、释义与例句；音标使用内置回退字体，缺字时仍可读。
> - 新增多媒体（仅 OnePage S3）：播放 SD 卡 `/music` 的 MP3，或收听 Radio Browser 网络电台；冷启动可播放内嵌 5.6 秒开机音效。
> - 首页磁贴与各菜单支持首尾环绕，长按方向键可跨多格快跳；阅读计划的目标书籍改为从设备书单选择，不再手动输入路径。
> - relay 生产部署：新增管理页远程 token、运行时容量配置、请求限流、TTS 缓存与上游连接池，补齐 nginx dev / prod 站点、systemd 与一键安装脚本。
> - 其他：开机动画、AI Hub 双卡片、生字词卡片排版统一，以及查字 / 键盘 / 列表界面的长按连续移动。

> **基于 [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader)**（MIT 许可 © Dave Allie）。
> 本项目是 CrossPoint 移植到自研 **OnePage** 电子书阅读器（**ESP32-S3R8**，V3.1 板）的**独立移植版**。
> 上游面向 ESP32-C3 的 Xteink X4/X3；本仓库将固件适配到 OnePage 硬件，同时保留早期的 ESP32-C61 构建环境（`[env:onepage]`）。
> 与 CrossPoint 项目及 Xteink 均无关联。

CrossPoint 是开源电子书阅读器固件——社区共建、完全可折腾、永久免费。本移植保留其引擎核心，并适配 OnePage 设备。

**运行于：** 自研 **OnePage** 阅读器（ESP32-S3R8，240 MHz，16 MB QIO flash + 8 MB OPI PSRAM，800×480 单色电子纸；C61 旧板仍可用 `[env:onepage]` 构建）。OnePage 开源硬件项目的一部分——固件 · 板卡（PCB）· 3D 外壳 · 网站。

引脚、分区、工具链与真机验证清单集中在 [硬件与构建事实](./docs/hardware.md)；本页只保留使用与开发入口。

## 特色功能一览

> 以下均为 OnePage S3 实机截图（固件 1.15–1.16），点击图片可查看原图。

| AI 书童 | 语音书签 | 查字典 |
| :---: | :---: | :---: |
| <a href="docs/images/features/ai-tutor.png"><img src="docs/images/features/ai-tutor.png" width="220" alt="AI 书童"></a> | <a href="docs/images/features/voice-bookmark.png"><img src="docs/images/features/voice-bookmark.png" width="220" alt="语音书签"></a> | <a href="docs/images/features/dictionary.png"><img src="docs/images/features/dictionary.png" width="220" alt="查字典"></a> |
| 选中书页文字提问，或从“这页在说什么”“帮我记住这页”等预设问题开始；回答可就地朗读。 | 按住说话，把一段语音或文字书签存到当前页；书签跟着书走，可回听、可跳回原页。 | 在书页上框选汉字，查询拼音、部首笔画、释义与组词；查过的字自动进入生字词。 |

| 复习生字词 | 黄历 | 市场行情 |
| :---: | :---: | :---: |
| <a href="docs/images/features/review-words.png"><img src="docs/images/features/review-words.png" width="220" alt="复习生字词"></a> | <a href="docs/images/features/calendar.png"><img src="docs/images/features/calendar.png" width="220" alt="黄历"></a> | <a href="docs/images/features/markets.png"><img src="docs/images/features/markets.png" width="220" alt="市场行情"></a> |
| 中文生字 / 英文生词分栏，按到期队列逐张复习；先回想，再看释义，最后自评。 | 月历、农历、节气与每日宜忌一屏看完；支持前后翻月、回到今天。 | 指数与个股卡片显示点位、涨跌幅和分时走势；数据由自建 relay 提供。 |

| MP3 播放 | 网络电台 | 飞鸽传书 |
| :---: | :---: | :---: |
| <a href="docs/images/features/mp3-player.png"><img src="docs/images/features/mp3-player.png" width="220" alt="MP3 播放"></a> | <a href="docs/images/features/internet-radio.png"><img src="docs/images/features/internet-radio.png" width="220" alt="网络电台"></a> | <a href="docs/images/features/pigeon.png"><img src="docs/images/features/pigeon.png" width="220" alt="飞鸽传书"></a> |
| 播放 SD 卡 `/music` 目录里的 MP3；支持播放 / 暂停、上一首 / 下一首与音量调整。 | 收藏、华语 / 国际、搜索三类电台入口；自动探测并只列出可播放的 Radio Browser 电台，长按确认收藏。 | 两台 OnePage 通过同一个 relay 互发文字或语音消息；对方离线时存储转发，上线后送达。 |

> AI 书童、语音书签、查字典、市场行情与飞鸽传书由自建 [VoiceRelay](./relay/README.md) 提供；网络电台需要 Wi-Fi，MP3 从 SD 卡本地播放。

## 相对上游 CrossPoint 的新增 / 改动

- **OnePage 板卡支持** —— ESP32-S3R8 的 `onepage_s3` 环境（默认开发/发布目标）与 ESP32-C61 的 `onepage` 环境、板卡定义、内嵌板卡 SDK（`open-onepage-sdk`，非子模块），以及核心与 HAL 各处的 `ONEPAGE_S3` / `ONEPAGE_C61` 保护。
- **简体与繁体中文界面** —— 新增 i18n 翻译与 SD 卡 CJK 字体回退。
- **AI 语音助手** —— 按住说话、流式语音识别与模型回答：录音实时流式送往内置 **VoiceRelay** 服务器，识别文本与回答以事件返回。设备端聊天历史与云端 API 密钥只存放在你自己的服务器上；relay 是唯一后端，没有本机 STT 或其它网关兜底。
- **飞鸽传书** —— 两台 OnePage 通过同一个自建 relay 互发消息：在线实时收取、离线存储转发；支持语音转文字直达发送、键盘输入、按“当天 / 昨天 / 日期”显示消息时间，以及一键清空双方会话。消息由 relay 保存，默认保留 7 天 / 每接收方 100 条。
- **AI 生图** —— 设备端文生图：生成、浏览设备端历史画廊、删除图片、或设为书籍封面——由 relay 的 t2i 提供方驱动。
- **会议助手（两块板通用）** —— 一次长录音对应一个 relay `meeting` 会话：逐句转写，结束后由 relay 用整场逐字稿生成结构化纪要（主题 / 要点 / 待办），设备上分页查看纪要与逐字稿。功能只用到 PDM 麦克风，不依赖功放，C61 与 S3 都提供。
- **离线词典查询** —— 不离开书籍即可查词，由 relay 的离线词典卡（`relay/dict-data/`，无云端调用）提供。
- **自建 VoiceRelay 服务器** —— 仓库自带 FastAPI 服务（`relay/`）：实时语音识别、流式 LLM 与图片生成统一在一个 API 之下，附 systemd / nginx（dev 与 prod TLS 两套站点）、Ubuntu 一键安装与 Windows 安装包、管理页（本机 / 远程 token、运行时容量与限流）、测试与离线词典数据。
- **行情看板** —— 由 relay 的 `/api/v1/markets` 上游数据驱动的指数 / 个股卡片，在设备上即可查看当日与区间走势。
- **阅读记录与统计** —— 每次阅读结束时把会话（时长、前进页数、结束位置、书籍）追加到 SD 卡 JSONL；按天流式合并为年度聚合文件，首页显示 12 周阅读热力图，并提供周 / 月 / 年汇总的阅读统计页。全部离线，不依赖 relay。
- **阅读计划** —— 为目标书籍设定期限、每周分钟数（可选每周页数）、优先级与状态，并记录每周可阅读的空余时段；编辑页给出离线建议（“每天约 N 分钟”+ 今天可读的时段），只依据计划与最近 14 天的实际阅读速度，无网络、无 AI。可选开启“阅读提醒”后，睡眠页底部用一行显示今天还差几分钟，并可在计划列表里“今日跳过”。
- **微信读书** —— 连接 Wi-Fi 后扫码登录，同步书架（含服务器返回的每本书阅读进度，显示为「已下载 · N%」）并把整本书的目录与正文缓存为 EPUB 到 SD 卡 `/微信读书`，之后完全离线阅读；书架首行「搜索书城」可直接按书名 / 作者 / 拼音搜索微信读书书城（公开搜索接口，不需要登录），选中结果即下载并打开；打开书时读取手机端的章节位置，退出时把本机进度排入队列，下次在线进入书架时上传（断网、失败都不丢位置）。
- **生字词** —— 中文查字成功自动收录，英文词卡可手动「加入生词」；首页按「中文生字 / 英文生词」分栏，按到期队列逐张复习：先回想，再看释义，最后自评「想不起来 / 有点印象 / 这词我会」。释义与评分缓存在 SD 卡，离线也能复习；联网后把结果同步到 relay。英文词卡整页显示 IPA、释义与例句。
- **AI 书灵** —— 1-bit 卡通角色，在 AI 助手、语音书签、查字典、生图与 AI 书童的空白/等待/失败状态中出现（7 种姿势，无动画、零额外帧缓冲）。
- **小白泽主题** —— 可选 UI 主题：首页顶部是问候语与小白泽插画，快捷入口改为四列；插画为 1-bit 位图（约 2 KB Flash、零堆分配），其余页面沿用 Lyra 布局。
- **多媒体播放（仅 OnePage S3）** —— 首页「多媒体」两个 Tab：「本地音乐」播放 SD 卡 `/music` 目录里的 MP3；「网络电台」提供收藏、华语、国际与搜索入口，分类列表会先探测候选流、只显示可播放的 Radio Browser 电台（镜像自动轮换，检测结果缓存 12 小时）。`HalAudio` 按曲目实际采样率重配 I2S（8–48 kHz），minimp3（CC0，替代许可不兼容的 Helix）就地解码、立体声降混为单声道、按系统音量缩放；播放页支持播放 / 暂停、上一首 / 下一首、音量调整，曲名过长时按屏幕宽度换行显示完整标题；按返回即停止并恢复 16 kHz。X4 / X3 没有功放，入口与实现都不参与编译。提示音开启时，冷启动还会播放内嵌的 5.6 秒开机音效（`docs/boot_sound/boot_sound.wav`，16 kHz 单声道 PCM，按系统音量缩放）。
- **重新设计的 Web 界面** —— 四个浏览器页面（首页 / 文件 / 设置 / 字体）共用一套设计系统，完全双语（中文 / EN），设置按类别分栏，并新增保存 / 恢复默认 / 重启控件，以及配置 Relay URL、设备 ID 与 Token 的云服务面板（存于 NVS，绝不回显）。
- **蓝牙翻页器** —— BLE HID 主机，可学习任意遥控器的按键。
- **功耗优化** —— BLE 活跃空闲电流 42 → 23 mA（控制器 modem-sleep + 32.768 kHz 睡眠时钟 + CPU DFS）。
- **80 MHz flash 时钟**、OnePage 开机动画（可选开机音效）、阅读页横线排版选项。

下文列出的阅读引擎功能继承自 CrossPoint。


## CrossPoint 能做什么？

- **阅读引擎**：EPUB 2/3 渲染（含嵌入样式选项）、图片处理、断字连字、字距调整、章节导航、脚注、书签、跳转到百分比、自动翻页、方向控制、专注阅读、KOReader 进度同步等。

- **多种格式**：原生支持 `.epub`、`.xtc/.xtch`、`.txt` 与 `.bmp`。

- **截图**（OnePage 上为 电源键 + 下键）。

- **自定义字体**：把喜欢的字体装到 SD 卡，包括 CJK 字族。

- **倾斜翻页** —— X3 用 QMI8658 陀螺仪，OnePage V3.1 用 MSA311 加速度计，统一由 `HalTiltGesture` 处理；没有运动传感器的板卡不显示该设置（角速度 + 累计角度双阈值，拿起后 300 ms 不触发）。

- **书库工作流**：文件夹浏览、隐藏文件开关、长按删除、最近阅读、SD 缓存管理。

- **无线工作流**：

  - 文件传输 Web 界面
  - EPUB 优化器
  - Web 设置界面 / API（在浏览器中修改大量设备设置）
  - WebSocket 快速上传
  - WebDAV 处理器
  - AP 模式（热点）与 STA 模式（加入现有 Wi-Fi），均带二维码助手
  - Calibre 无线连接流程
  - OPDS 浏览器：保存服务器（最多 8 个）、搜索、分页、直接下载
  - Wi-Fi 凭据、OPDS 服务器与云服务密钥均在浏览器中管理（密钥存于设备、绝不回传给界面）
  - 从 GitHub Releases 检查并安装 OTA 更新：查询本仓库最新 Release，按板卡选择 `onepage-s3-firmware-*.bin` / `onepage-c61-firmware-*.bin`，下载到 SD 卡后写入备用 OTA 分区并重启（也可在 **设置 → 系统 → SD 卡固件更新** 选择镜像文件离线更新）。

- **个性化**：多套主题（Classic、Lyra、Lyra Extended、RoundedRaff、小白泽）、睡眠屏幕模式、前 / 侧键重映射、状态栏控制、电源键行为、刷新节奏等。

- **AI 工具**：语音助手、会议纪要、AI 书童（阅读内预设提问 / 划句提问）、章节摘要 / 全书导读、查字典、语音书签、带设备端历史的文生图，以及设备间 **飞鸽传书**——全部由自建的 [VoiceRelay](./relay/README.md) 支撑；模型回复在设备端就地去除 Markdown 标记后显示与朗读。

- **本地化**：28 种界面语言（含简体与繁体中文），支持 RTL（希伯来语）。Web 界面单独双语（中文 / EN），不依赖设备语言。

### 即将推出：

- 更多主题。

- 更多内容！敬请期待。

---

## USB 锁定设备（Xteink Unlocker）

> **与 OnePage 无关。** 本节描述 Xteink 品牌设备。OnePage 板为开源硬件，出厂无 USB 锁——直接用 `esptool` 或 `pio run -e onepage -t upload` 烧录即可。此处仅作参考保留。

<details>
<summary>Xteink USB 锁背景（上游 X3/X4 硬件）</summary>

部分从第三方店铺（如 AliExpress）购买的 Xteink 设备出厂即锁定 USB 烧录。
若你的设备被锁定，需先使用 https://crosspointreader.com/#unlock-tool 提供的 **Xteink Unlocker** 工具，
然后才能刷入 CrossPoint。

**如果你直接从 xteink.com 购买，则无需此工具**，那些设备没有锁。

**不确定设备是否锁定？** 开机、接上 USB-C 线，先尝试网页烧录器（见下文[安装固件](#安装固件)）。
若浏览器的串口设备选择器没有出现你的设备，先换 USB 口或浏览器再下结论；
只有当设备仍不出现时，才考虑使用解锁器。

> ### ⚠️ 警告：使用解锁器前必读 ⚠️
>
> **解锁工具官方支持的固件只有 CrossPoint 与 CrossInk。**
>
> 在 USB 锁定设备上刷入其他任何固件，可能**永久变砖**，或**永久卡在该固件上且无法恢复**。
> 一旦 USB 烧录被重新锁定，唯一的出路是 OTA——若所刷固件不支持 OTA，**将无路可走**。
>
> **Papyrix 分支已从代码中移除 OTA 更新支持。** 若在 USB 锁定设备上刷入 Papyrix，
> 你将**没有任何更新或恢复途径**并被永远卡在它上面。**切勿在锁定设备上刷入 Papyrix（或其他不支持的固件）。**

</details>

## 安装固件

> **OnePage 提示：** crosspointreader.com 上的网页安装器只提供上游 **X3/X4（ESP32-C3）** 的构建——**不能**刷 OnePage（C61 或 S3）。
> 请自行构建 `firmware.bin`（见[开发快速上手](#开发快速上手)），再用下方命令行烧录。
> 后文的网页安装器章节仅为上游 X 系列流程的参考。

### 命令行（OnePage / ESP32-S3R8）

1. 安装 [`esptool`](https://github.com/espressif/esptool)（`pip install esptool`）。
2. 自行构建（`~/.platformio/penv/bin/pio run -e onepage_s3`）或从本仓库的 [Releases](https://github.com/zhou19830318/Reading_Companion_S3/releases) 页面下载 `onepage-s3-firmware-*.bin`。
   Release 产物是从 `0x0` 开始的合并镜像；自己构建的 `.pio/build/onepage_s3/firmware.bin` 则从 `0x10000` 烧录（或直接用 `pio run -e onepage_s3 -t upload`）。
   **C61 旧板**请改用同一 Release 里的 `onepage-c61-firmware-*.bin`（对应 `[env:onepage]`），烧录参数为 `--chip esp32c61`；两块板的镜像不可互换。
3. 用 USB-C 连接；找到串口（macOS 上为 `ls /dev/cu.usbmodem*`）。
4. **烧录方式取决于板载 SPI flash 厂商** —— 先探测：`esptool --chip esp32s3 -p <port> flash-id`，读取 Manufacturer 字节：
   - **Winbond**（`ef`）：支持 stub + 压缩，较快：
     ```bash
     esptool --chip esp32s3 -p <port> -b 921600 write-flash \
       --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 onepage-s3-firmware-*.bin
     ```
   - **Puya** PY25Q128HA（`85`，V3.1 板常见）：stub 压缩会崩溃 —— **必须**加 `--no-stub`（约 380 秒）：
     ```bash
     esptool --chip esp32s3 --no-stub -p <port> -b 115200 write-flash \
       --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 onepage-s3-firmware-*.bin
     ```
   > **注意：** 合并镜像包含 bootloader，`write-flash` 的 `--flash-mode` 会重写它的头。
   > 本板必须用 `dio`；用 `qio` 会把 bootloader 头改成 QIO，设备会以 `TG0WDT_SYS_RST` 循环重启。
   > 只烧 `firmware.bin` 到 `0x10000` 时不受此影响。
   成功与否以输出中的 "Hash of data verified" 行为准，不要依据 esptool 的退出码判断。

<details>
<summary>上游 X3/X4（ESP32-C3）安装流程 —— 参考</summary>

### 网页安装器（推荐）

1. 用 USB-C 将设备连到电脑并唤醒 / 解锁设备
2. 打开 https://crosspointreader.com/#flash-tools，选择设备（X3 或 X4），挑选官方 CrossPoint 发布版本

### 网页安装器（指定版本）

1. 用 USB-C 将设备连到电脑并唤醒 / 解锁设备
2. 从 [Releases](https://github.com/crosspoint-reader/crosspoint-reader/releases)、本地构建或 CI 产物中下载 `firmware.bin`。
3. 打开 https://crosspointreader.com/#flash-tools，选择设备（X3 或 X4），点击 "Custom .bin" 并上传 `firmware.bin`。

### 恢复官方固件

要恢复官方固件，也可以通过 https://crosspointreader.com/#flash-tools 刷入最新官方固件。

### 命令行

1. 安装 [`esptool`](https://github.com/espressif/esptool)：

```bash
pip install esptool
```

2. 从 [releases 页面](https://github.com/crosspoint-reader/crosspoint-reader/releases) 下载 `firmware.bin`。
3. 用 USB-C 连接设备。
4. 找到设备串口。Linux 上连接后执行 `dmesg`；macOS 上：

```bash
log stream --predicate 'subsystem == "com.apple.iokit"' --info
```

5. 烧录：

```bash
esptool.py --chip esp32c3 --port /dev/ttyACM0 --baud 921600 write_flash 0x10000 /path/to/firmware.bin
```

按你的系统实际情况修改 `/dev/ttyACM0`。

### 手动方式

参见下文[开发快速上手](#开发快速上手)。

</details>

---

## 自定义 SD 卡字体

把你自己的 TTF/OTF 文件转换成从 SD 卡加载的 `.cpfont` 文件，无需重刷固件。

1. 打开 https://crosspointreader.com/fonts，进入「SD-card font builder」表单。
2. 最多上传四种样式（常规、粗体、斜体、粗斜体），设置字族名、磅值与 Unicode 范围。
3. 下载生成的 `.cpfont` 文件。
4. 复制到 SD 卡的 `/fonts/YourFont/`（或 `/.fonts/YourFont/` 以隐藏该文件夹）。
5. 在设备的字体设置中选择该字体。

转换过程原样调用固件仓库的 `lib/EpdFont/scripts/fontconvert_sdcard.py` 脚本，因此产物与本地主机构建完全一致。

---

## 飞鸽传书（设备间消息）

两台（或多台）OnePage 共用同一个 [VoiceRelay](./relay/README.md)，即可通过它的
`/api/v1/pigeon/` API 互发消息；不依赖任何第三方消息服务。

**准备**

1. 按 [部署手册](./relay/DEPLOY.md) 安装或升级 relay；设备与 relay 之间的 token 沿用 VoiceRelay 配置。
2. 每台设备在 Web UI 的 **Voice Relay** 卡片填写相同的 Relay URL 和 Token，但 **Device ID 必须不同**（例如 `reading-companion-001` / `reading-companion-002`）；Device ID 同时作为联系人显示名。
3. 两台设备都进入一次 **飞鸽传书**，让 relay 通过 heartbeat 完成设备注册。已注册的设备离线时仍会出现在联系人列表中，消息会保留到对方下次上线。

**使用**

- 首页 → **飞鸽传书** → 选择联系人。
- `Confirm`：按住说话，松开后先做语音识别，识别成功即直接发送。
- `Left`：键盘输入。
- `Up` / `Down`：滚动消息。
- `Right`：清空当前会话；会同时删除双方设备上的消息，需二次确认且不可恢复。
- 设备不保存长期聊天记录；打开会话时从 relay 拉取历史，打开期间每秒轮询新消息。relay 默认保留 7 天、每接收方最多 100 条，可用 `PIGEON_MESSAGE_TTL_DAYS` / `PIGEON_MAX_MESSAGES_PER_RECIPIENT` 调整（见 [relay/README.md](./relay/README.md)）。

---

## 多媒体（本地音乐 / 网络电台）

OnePage S3 有 MAX98357A 功放，可以播放 SD 卡上的 MP3，也能直接听网络电台。

`Left` / `Right` 在「音乐」与「网络电台」两个 Tab 之间切换。

### 本地音乐（/music）

**准备**

1. 在 SD 卡根目录建 `/music` 文件夹。
2. 把 `.mp3` 文件复制进去（支持任意采样率 / 单双声道；中文文件名按 UTF-8 存储才能正常显示）。
3. 首页 → **多媒体**，列表按文件名排序（最多 128 首，不解析 ID3 标签，文件名即标题）。

**使用**

- `Confirm`：播放选中曲目；在播放页再次按下为暂停 / 继续。
- `Left` / `Right`：音量 -/+（每次 5%，与「系统设置 → 音量」是同一个设置，会一并保存）。
- `Up` / `Down`：上一首 / 下一首（播放页内），屏幕右侧会用 ↑ / ↓ 箭头标出这两个侧键。
- 一曲播完自动播放下一首；最后一首播完停止（手动 `Down` 仍会从最后一首回到第一首，`Confirm` 可重播当前曲目）。
- `Back`：停止播放并返回列表；退出多媒体后 I2S 恢复 16 kHz，提示音与 TTS 正常。

### 网络电台

1. 首次进入会请求 Wi-Fi：已保存过凭据就直接连接，否则弹出 Wi-Fi 选择页。
2. 电台页是菜单：**收藏电台 / 华语 / 国际 / 搜索**。未联网时，播放收藏、分类、重新扫描与搜索都会先拉起 Wi-Fi 选择页自动连接已保存网络，再进入对应流程。
3. 「华语」「国际」从 [Radio Browser](https://www.radio-browser.info) 取候选（MP3、`hidebroken`、`lastcheckok=1`、码率 ≤192 kbps、按点击量排序，最多 12 个候选），再按播放器相同的 HTTP(S) 路径逐个探测：跟随跳转、要求 `200`、拒绝 `text/html` 错误页；只有能应答的电台才进入列表，探测时显示 `正在检测 n/12` 进度。列表第一行是 **重新扫描**，选中后忽略 12 小时缓存重新探测。
4. 选中电台 `Confirm` 播放；**长按 `Confirm` 收藏 / 取消收藏**。播放页 `Confirm` 暂停 / 继续、`Up` / `Down` 切上一台 / 下一台、`Left` / `Right` 调音量（- / +，每次 5%），`Back` 停止回到列表。
5. 通过检测的列表缓存 12 小时（`/.crosspoint/radio_<地区>.bin`），收藏单独存 `/.crosspoint/radio_favs.bin`，搜索每次重新探测；收藏列表离线也能打开查看，点播时再连接 Wi-Fi。断流或超时会显示「播放失败」，不会无限重连。

播放时按键音会被静音（避免把 I2S 时钟切回 16 kHz 打断音乐），暂停时允许设备自动休眠。

---

## 文档

完整索引：[docs/README.md](./docs/README.md)。

**使用**

- [用户指南](./USER_GUIDE.md)
- [VoiceRelay 服务器搭建与协议](./relay/README.md)
- [VoiceRelay 部署手册（安装 / 运维）](./relay/DEPLOY.md)
- [Web 服务器使用](./docs/webserver.md)
- [Web 服务器端点](./docs/webserver-endpoints.md)
- [SD 卡字体](./docs/sd-card-fonts.md)
- [故障排查](./docs/troubleshooting.md)

**架构与硬件**

- [硬件与构建事实](./docs/hardware.md) —— SoC / flash / PSRAM、引脚映射、分区表、工具链与真机验证清单
- [Activity 管理器](./docs/activity-manager.md) —— 页面栈与生命周期
- [文件格式](./docs/file-formats.md) —— `book.bin` v8、`section.bin` v28 与 SD 卡布局
- [AI 原生 V1 接口契约](./docs/ai-native/api-v1.md) —— passage_id、引用问答与离线同步
- [i18n](./docs/i18n.md) —— 翻译与 CJK 字体覆盖
- [专注阅读](./docs/focus-reading.md)
- [翻页性能基线](./docs/reading-page-turn-baseline.md)

**贡献**

- [贡献者文档](./docs/contributing/README.md)
- [翻译指南](./docs/translators.md)
- [项目范围](./SCOPE.md) / [治理](./GOVERNANCE.md)

> 已完成的开发计划、任务记录与 UI 走查不再保留在仓库中；需要追溯时用
> `git log -- docs/` 查看历史版本。

---

## 开发快速上手

### 前置条件

- [pioarduino](https://github.com/pioarduino/pioarduino)，或 VS Code + pioarduino 插件
- Python 3.10+
- `clang-format` 21
- 支持数据传输的 USB-C 线

### 环境搭建

```bash
git clone https://github.com/zhou19830318/Reading_Companion_S3.git
cd Reading_Companion_S3
```

无需子模块：板卡 SDK（`open-onepage-sdk/` —— EInkDisplay、InputManager、
BatteryMonitor、SDCardManager）已内嵌仓库，并通过 `platformio.ini`
中的 `symlink://` 条目接入。

### 构建 / 烧录 / 监控

```bash
# pio 需运行在 Python 3.10+ 上；若你的 `pio` 用的是旧版 Python，请用 penv 里的那个：
~/.platformio/penv/bin/pio run -e onepage_s3            # 构建（S3，默认目标）
~/.platformio/penv/bin/pio run -e onepage_s3 -t upload  # 构建 + 烧录
~/.platformio/penv/bin/pio run -e gh_release            # 发布构建（日志级别 INFO，同为 S3）
~/.platformio/penv/bin/pio run -e onepage               # 早期 C61 板仍可构建
```

Web 页面是生成产物 —— 编辑 `src/network/html/` 下的任何内容后：

```bash
python3 scripts/sync_web_core.py   # 把共享设计系统的 CSS/JS 重新注入全部 4 个页面
python3 scripts/build_html.py      # 压缩 + gzip + 生成 src/network/html/*.generated.h
```

`sync_web_core.py --check` 会在页面与共享核心不一致时失败，因此也可当作门禁使用。

要从上游 CrossPoint 拉取个别改进（本仓库是独立移植，与上游无共享 git 历史——不要 `git merge` 上游）：

```bash
git remote add upstream https://github.com/crosspoint-reader/crosspoint-reader.git
git fetch upstream
git cherry-pick <commit>   # 挑选与板卡无关的阅读引擎修复
```

### 贡献者 PR 前检查

```bash
./bin/clang-format-fix                # 格式化代码树（clang-format 21）
pio check --fail-on-defect medium --fail-on-defect high   # 与 CI 一致
python3 scripts/sync_web_core.py --check   # 共享 Web CSS/JS 漂移门禁
python3 scripts/build_html.py         # 重新生成内联的 Web 页面
pio run -e onepage_s3                 # S3 目标必须构建无警告错误
```

构建成功只代表可编译；改动显示、输入、音频、SD 或电源相关代码后，按
[硬件与构建事实](./docs/hardware.md#5-真机验证清单) 的清单在真机上复测。

### 调试

刷入新功能后，建议从串口采集详细日志。

首先确认所需 Python 依赖已安装：

```python
python3 -m pip install pyserial colorama matplotlib
```

然后运行脚本：

```sh
# Linux
# 在 Debian 上测试通过，多数 Linux 系统应可直接使用。
python3 scripts/debugging_monitor.py

# macOS
python3 scripts/debugging_monitor.py /dev/cu.usbmodem2101
```

Windows 上可能需要少量调整。

---

## 仓库结构

| 路径 | 内容 |
|------|------|
| `src/` | 固件入口（`main.cpp`）、设置 / 状态存储、逻辑→物理按键映射、Web 服务器、OPDS 存储 |
| `src/activities/` | 每个界面对应一个子包，由 Activity 生命周期驱动（`onEnter` → `loop` → `onExit`）；Activity 堆上分配、退出即删除 |
| `lib/Epub`、`lib/GfxRenderer`、`lib/ZipFile`、`lib/InflateReader`、`lib/uzlib` | 阅读引擎：EPUB 解析、布局缓存、墨水屏渲染、归档 / 解压 |
| `lib/ReadingHistory`、`src/activities/stats/` | 阅读记录：会话 JSONL、按年每日聚合（流式合并）、首页热力图、阅读统计页 |
| `lib/ReadingPlan`、`src/activities/plan/` | 阅读计划与空余时段：plans.json / slots.json、列表与编辑页、本地阅读建议（纯公式）；阅读管理把统计与计划收在一个入口 |
| `lib/WeRead`、`src/activities/weread/` | 微信读书：扫码登录、书架缓存、章节下载与 EPUB 组装、离线阅读与进度双向同步 |
| `lib/hal` | 硬件抽象 —— `HalDisplay` / `HalGPIO` / `HalStorage`；**所有** SD 访问都经由 `HalStorage`（SdFat 非线程安全） |
| `lib/EpdFont`、`lib/I18n`、`lib/Logging`、`lib/Memory` | 字体、翻译、日志、分配辅助（`makeUniqueNoThrow`、PSRAM 分配器） |
| `lib/VoiceRelay`、`lib/voice`、`lib/ChatLog`、`lib/Notes`、`lib/Markets`、`lib/NetBootstrap`、`lib/OpdsParser` | AI 与云服务客户端：VoiceRelay 语音 / 文本 / 图片协议、录音、聊天历史、书签、行情、网络与 OPDS 辅助 |
| `lib/Pigeon`、`src/activities/pigeon/` | 飞鸽传书：relay HTTP 客户端、设备列表、会话界面、语音 / 键盘发送、按时间显示与双向清空 |
| `open-onepage-sdk/` | 内嵌的 OnePage 板卡 SDK（EInkDisplay、InputManager、BatteryMonitor、SDCardManager；C61 / S3 共用）—— 非子模块，经 `platformio.ini` 的 `symlink://` 条目接入 |
| `boards/`、`partitions.csv` | PlatformIO 板卡定义（`onepage-s3.json` / `onepage-c61.json`）、双 OTA 分区表 |
| `docs/hardware.md` | 固定硬件事实：SoC / flash / PSRAM、完整引脚表、分区与构建工具链 |
| `.agents/skills/` | 项目技能：`esp32-project-development`（ESP32 生产级开发）与 `ui-ux-pro-max` |
| `scripts/` | 构建辅助 —— `build_html.py`、`sync_web_core.py`、`gen_i18n.py`、`generate_mascot_icons.py`、`debugging_monitor.py`、真机截图 `device_test.py` |
| `src/network/html/` | Web 界面源页面；`*.generated.h` 产物已 gitignore，每次构建重新生成 |
| `relay/` | 自建 **VoiceRelay** FastAPI 服务器 —— 实时 ASR、流式 LLM、图片生成、行情上游、飞鸽传书消息存储（`relay/relay/`）、离线词典数据（`dict-data/`）、部署脚本与测试 |
| `docs/` | 完整文档索引（[docs/README.md](./docs/README.md)） |
| `test/`、`simulator/` | 可在主机运行的单元测试与 WASM/Arduino 主机模拟器 |

克隆与构建无需额外步骤：`.pio/`、`*.generated.h`、生成的 i18n 头文件以及 `lib/EpdFont/fontsrc` 下的原始字体均已 gitignore，由构建重新生成。

---

## 内部机制

CrossPoint Reader 在把数据缓存到 SD 卡以最小化 RAM 占用方面非常彻底。ESP32-C3 只有约 380KB 可用 RAM，必须精打细算；固件设计中的许多决策都源于这一约束。

**OnePage 说明：** 两代 OnePage 板都保持了这套 SD 优先设计，但带有 PSRAM，因此少数大缓冲——例如语音助手的聊天缓冲——特意从 `MALLOC_CAP_SPIRAM` 分配。在 C61 构建上 `ESP.getPsramSize()` 汇报不准（`psramFound()` 返回 false 而 SPIRAM 堆实际在用），所以周期性的 `MEM` 日志行改用 `heap_caps_*`。

### 数据缓存

书籍章节首次加载时会缓存到 SD 卡，之后的加载直接命中缓存。缓存目录位于 SD 卡的 `.crosspoint`，结构如下：

```text
.crosspoint/
├── epub_<hash>/         # 每本书一个目录，按内容哈希命名
│   ├── progress.bin     # 阅读位置（章节、页等）
│   ├── cover.bmp        # 生成的封面图
│   ├── book.bin         # 元数据：标题、作者、spine、目录
│   ├── css_rules.cache  # 已解析 CSS 规则缓存
│   ├── img_*            # 渲染后的图片缓存文件
│   └── sections/        # 按章节的布局缓存
│       ├── 0.bin
│       ├── 1.bin
│       └── ...
├── history/             # 阅读会话，每天一个 YYYY-MM-DD.jsonl
├── aggregate/           # 按年聚合的每日汇总，YYYY.json
├── plans/               # plans.json（阅读计划）、slots.json（空余时段）
├── settings.json        # 设备设置
├── state.json           # 恢复 / 运行时状态
└── recent.json          # 最近阅读列表
```

删除 `/.crosspoint` 会清空全部缓存元数据，下次打开时强制完整重建。通过固件或 Web 界面进行的书籍删除、覆盖与移动会同步清理或重键匹配缓存；手动改动 SD 卡可能留下过期缓存目录。

更多内部文件结构细节见[文件格式文档](./docs/file-formats.md)。

---

## 贡献

欢迎贡献。如果你刚接触代码库，先看[贡献者文档](./docs/contributing/README.md)。想找可做的事项，看看[想法讨论区](https://github.com/crosspoint-reader/crosspoint-reader/discussions/categories/ideas)——动手前请先留言，避免重复劳动。

这里人人都是志愿者，请保持尊重与耐心。治理与社区规范见 [GOVERNANCE.md](./GOVERNANCE.md)。

---

## 社区分支

开源最棒的一点是任何人都能把代码带向不同的方向。如果你需要的东西超出 CrossPoint 的[范围](./SCOPE.md)，可以看看这些社区分支：

- [CrossInk](https://github.com/uxjulia/CrossInk) —— 排版与阅读追踪：Bionic Reading（加粗词干形成注视点）、词间引导点、改进的段首缩进，并以 ChareInk/Lexend/Bitter 替换默认字体。

- [papyrix-reader](https://github.com/bigbag/papyrix-reader) —— 增加 FB2 与 MD 格式支持，积极维护并支持阿拉伯文，可通过 SD 卡自定义主题。

- [crosspet](https://github.com/trilwu/crosspet) —— 越南语分支，加入一只随你阅读里程碑（页数、连续天数、照料）成长的电子鸡。另有抽认卡、天气、番茄钟与小游戏。

- [crosspoint-reader-cjk](https://github.com/aBER0724/crosspoint-reader-cjk) —— 面向中日韩阅读专门打造。

- [inx](https://github.com/obijuankenobiii/inx) —— 以标签页导航彻底重新设计的界面。

- ~~[PlusPoint](https://github.com/ngxson/pluspoint-reader) —— 自定义 JS 应用支持。~~（已停止维护）

- [crosspoint-reader-papers3](https://github.com/juicecultus/crosspoint-reader-papers3) —— CrossPoint 移植到 M5Stack Paper S3。

- [t5s3-reader](https://github.com/ShallowGreen123/t5s3-reader) —— CrossPoint 移植到 LilyGo T5 ePaper S3 / T5S3 4.7 英寸墨水屏设备。

**注：** 这些功能许多会随时间进入 CrossPoint。我们节奏较慢，以确保绝对稳定、把 bug 扼杀在到达你的设备之前。

想自己造一台设备？别忘了看看 [de-link](https://github.com/iandchasse/de-link) 项目。

---

CrossPoint Reader **与 Xteink 或任何设备制造商均无关联**。

特别致谢 [diy-esp32-epub-reader](https://github.com/atomic14/diy-esp32-epub-reader)，它启发了本项目。
