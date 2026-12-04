# 首页改版 · 多媒体 · AI 图标 · 开机音效 方案

> 状态：**P1–P7 全部完成并在 OnePage S3 真机验证（12 格首页、本地 MP3、网络电台、AI Hub 双卡片、开机动画与开机音效）；已随固件 1.15.0 发布。构建、clang-format、cppcheck、主机测试与文档均已收口。**  
> 日期：2026-12-01  
> 目标设备：OnePage ESP32-S3R8（`onepage_s3`，16MB Flash / 8MB PSRAM）  
> 设备范围：**本项目只面向 OnePage S3**（2026-12-01 所有者确认），不再以 X4/X3 构建为验收门；代码里的 `#if defined(ONEPAGE_S3)` 保留为内部隔离。

---

## 0. 结论摘要

| 需求 | 可行性 | 关键结论 |
|---|---|---|
| 首页去问候语/吉祥物 | 高 | 只改 `BaizeTheme::drawHomeGreeting()` 与 `BaizeMetrics::homeTopPadding`，保留电池 |
| 应用区 3 行 × 4 列 | 高 | 固定 4 列 × 3 行、12 格；图标装进圆角框，文字单行放在框外 |
| 新增「多媒体」 | 中 | 可做；需要给 `HalAudio` 增加动态采样率，MP3 用 minimp3（CC0），不要直接搬 Helix（RPSL） |
| AI Hub 换两张图 | 高 | 从 `docs/对话生图.png` 裁切/二值化，生成 96×96 1-bit 图标；Hub 改成两张 96px 卡片（已定） |
| 开机音效 | 高 | 内嵌 `docs/boot_sound/boot_sound.wav` 的 16kHz 单声道 PCM，独立任务异步播放，不阻塞首帧 |

**工作量**：P1 半天 + P2 半天 + P3 2–3 天 + P4 2 天 + P5 半天 + P6 半天 + P7 1 天，合计约 **6–8 个开发日**。P1/P2/P5/P6 互不依赖，可先并行落地；P3/P4 依赖 `HalAudio` 改造，放在后面。

**已拍板**

1. 多媒体继续做，并更新 `SCOPE.md`：多媒体是 OnePage S3 的例外；代码用 `#if defined(ONEPAGE_S3)` 隔离入口与实现。项目只维护 S3（见第 5 条）。
2. 首页固定 12 格；已配置的 OPDS 移到「浏览文件」根目录（见 §2.3）。
3. AI Hub 改成两张 96px 大卡片（见 §4.2）。
4. 开机音效跟随现有 `SETTINGS.soundFeedback` 开关；不新增设置。该开关默认关，因此默认听不到（见 §5.3）。
5. **设备范围**：只维护 `onepage_s3`；其他目标不再作为构建/功能验收项。`#if defined(ONEPAGE_S3)` 继续保留，避免无关目标把多媒体代码拖进链接。

---

## 1. 调研证据（现状）

### 1.1 首页

| 现状 | 证据 |
|---|---|
| 首页 11 个固定入口，OPDS 可选时 12 个；没有多媒体 | `src/activities/home/HomeActivity.cpp:31-45` |
| 当前默认 3 列，Baize 强制 4 列；`gridColumnsFor()` 会按高度在 3/4 列之间回退 | `src/activities/home/HomeActivity.h:40-58`、`HomeActivity.cpp:47-53` |
| 栅格绘制在 Lyra 主题：32px 图标 + 单行 `UI_10` 标签 | `src/components/themes/lyra/LyraTheme.cpp:583-619` |
| Baize 顶部 176px 问候区：标题、tagline、吉祥物、电池 | `src/components/themes/baize/BaizeTheme.cpp:444-470`、`BaizeTheme.h:25` |
| 截图里标签会换行（旧版栅格），当前 Lyra 代码是 `truncatedText()` 单行 | 对比 `.screenshots/baize-v4/home_portrait.png` 与 `LyraTheme.cpp:615-618` |
| 封面卡高度 242px，栅格从 `homeTopPadding + 242 + 16` 开始 | `BaizeTheme.h:25-31`、`HomeActivity.cpp:298-306` |

### 1.2 多媒体 / 音频

| 现状 | 证据 |
|---|---|
| 功放 MAX98357A，I2S_NUM_1，`AUDIO_EN=GPIO43` | `lib/hal/HalGPIO.h:41-44`、`lib/hal/HalAudio.h:8-13` |
| HAL 固定 16kHz 单声道，`SAMPLE_RATE = 16000` | `lib/hal/HalAudio.h:20`、`HalAudio.cpp:46-48` |
| S3 的 IDF 头文件提供 `i2s_channel_reconfig_std_clock()` | `framework-arduinoespressif32-libs/esp32s3/include/esp_driver_i2s/include/driver/i2s_std.h:332` |
| UI 音效自行管理功放开关与 16kHz，`tone()` 是方波 | `src/util/UiSound.cpp:19-33`、`HalAudio.cpp:117-165` |
| TTS 固定 16kHz，依赖 relay 的 `tts.meta` | `lib/VoiceRelay/TtsPlayer.cpp:230-300` |
| 已有 HTTPS/CA、PSRAM-first TLS 分配器 | `src/network/HttpDownloader.cpp:64-90`、`lib/NetBootstrap/NetBootstrap.cpp:33-80` |
| 已有 Wi-Fi 选择页与 `WIFI_IDLE` 空闲关射频机制 | `src/activities/markets/MarketActivity.cpp:91-105`、`lib/WifiIdleManager/WifiIdleManager.h` |
| SD 卡访问统一走 `HalStorage`/`HalFile` 互斥 | `lib/hal/HalStorage.h:24-60`、`HalStorage.cpp:107-166` |
| 参考实现 avocatOS：`/music/*.mp3`、64KB 输入缓冲、Helix 解码 | `/home/conor/esp32/avocatOS/components/avo_board/src/board_sd_music.c:15-64,172-300` |
| avocatOS 电台：Radio Browser API、镜像、MP3 流 | `board_cloud.c:51-63,304-360,758+` |
| Helix 源码是 RPSL/RCSL，不是 MIT 兼容许可 | `managed_components/chmorgan__esp-libhelix-mp3/libhelix-mp3/RPSL.txt` |
| 本项目是 MIT | `LICENSE:1-5` |

**结论**：多媒体逻辑可以“照思路移植”，但解码器不能直接复制 Helix。选 **minimp3**（CC0，单头文件，调用方提供 `mp3dec_t`，无 malloc）更干净。

### 1.3 AI Hub / 开机

| 现状 | 证据 |
|---|---|
| AI Hub 顶部是 128px 吉祥物，列表两行用 24px 的 `Mic`/`Image` 图标 | `src/activities/ai/AiHubActivity.cpp:62-82`、`LyraTheme.cpp:51-105` |
| 吉祥物 128×128 1-bit，`drawIcon()` 使用 | `src/components/CompanionMascot.h:14-26` |
| 源图 1774×887，左右两张 887×887 深色圆角图 | `docs/对话生图.png`（已裁切预览确认） |
| 开机动画 20 帧，首帧全刷、后续快刷，末帧停 1.6s | `src/activities/boot_sleep/BootActivity.cpp:10-46`、`src/images/BootAnimationFrames.h:1-10` |
| 现有 UI 音效开关默认关、音量默认 20 | `src/CrossPointSettings.h:294-303`、`SettingsList.h:226-232` |

---

## 2. 首页改版

### 2.1 去掉问候文字与吉祥物

**改法**

- `BaizeTheme::drawHomeGreeting()` 只保留电池绘制，删除：
  - `companion(renderer, ...)` 吉祥物
  - `STR_BAIZE_HOME_TITLE` / `STR_BAIZE_TAGLINE` 的排版
- `BaizeMetrics::homeTopPadding` 从 `176` 降到 **40**（顶部 5px padding + 12px 电池 + 余量）。
- 保留电池右上角，不新增状态栏。
- `STR_BAIZE_HOME_TITLE` / `STR_BAIZE_TAGLINE` 先保留在翻译表（删除会牵动多语言生成与潜在引用），仅代码不再使用。

**影响**

- `HomeActivity::render()` 的 `homeHeaderRect` 高度自动变为 40，封面卡从 y=40 开始。
- `drawRecentBookCover()` 的封面高度不变（242），下方栅格空间从 326px 增加到 462px。
- Lyra/Classic 主题没有这句问候语，不受影响。

### 2.2 3 行 × 4 列栅格

**目标布局（竖屏 480×800，Baize）**

```
y=0    电池（右上，只有电池）
y=40   最近在读封面卡（242）
y=298  应用区（3 行 × 4 列，可用高 462）
        行距 = gridH / 3 = 154，每格内容在行内垂直居中
        ┌────────────────┐
        │   ╭────────╮   │  ← 圆角框 72×72，32px 图标居中
        │   │  icon  │   │     未选中 1px 描边 / 选中 3px 描边
        │   ╰────────╯   │
        │    浏览文件     │  ← UI_10，单行，框外 6px
        └────────────────┘
y=760  按键提示（40）
```

- 格宽 = `(rect.width - 2*inset) / 4`：Baize `inset=20` → 110px；Lyra `contentSidePadding=20` → 110px。
- 标签可用宽 `tileW - 8` = 102px。4 个中文在 10pt CJK 回退字下约 96px，能单行放下；英文照旧截断。
- 图标框 `box = clamp(tileW - 24, 56, 72)` → 竖屏 72px，横屏窄屏最低 56px。
- 行距用 `rect.height / rows`（`rows = ceil(itemCount / 4)`），不写死 92/154，横竖屏和主题自动适配。
- 选中格只画 3px 框，不填整格：12 格全屏反白在 e-ink 上太黑，也更容易残影。

**实现点**

1. `HomeActivity.h` / `.cpp`
   - `GRID_COLUMNS = 4`，删除 `gridColumnsFor()` 的 3/4 列回退逻辑，调用处直接传 4。
   - `preferredHomeColumns()`：`BaseTheme` 默认从 3 改为 4（Baize 已是 4；Lyra 继承 Base）。
   - `HomeActivity::render()` 用 `const bool showCover = pageWidth < pageHeight;` 决定是否画封面。
2. `LyraTheme::drawHomeIconGrid()`（Baize 覆盖）
   - `rows = (itemCount + columns - 1) / columns`，`rowH = rect.height / rows`，内容块高 = `box + 6 + labelLine`，在行内居中。
   - 图标框：`drawRoundedRect(boxX, boxY, box, box, selected ? 3 : 1, radius, true)`。
   - 标签：`renderer.truncatedText(UI_10_FONT_ID, label, tileW - 8)`，居中画在框下 6px。
   - 不再使用 `fillRoundedRect` 整格反白。
3. `BaizeTheme::drawHomeIconGrid()` 同步改：去掉 `drawSurface` 整卡 + `textBlock` 两行标签，改成与 Lyra 相同的“框 + 单行标签”。Baize 只保留自己的 `inset` 和圆角半径。
4. `HomeActivity::buildMenu()`
   - 去掉 `reviewLabel` 的动态数字（`"今天的词 1"` 这类 6+ 字符会挤压单行标签）；首页固定显示 `tr(STR_REVIEW_TODAY)`。
   - 同时删除 `reviewDue` / `reviewLabel` 成员和 `onEnter()` 里的 `ReviewStore::loadDue()`：数量不再显示，没必要每次回首页读一次缓存。
   - 复习数量已在「今日复习」页面显示，本次不加角标。
5. 12 个固定入口（顺序）

| 行 | 入口 |
|---|---|
| 1 | 浏览文件 · 最近书籍 · 今日复习 · 万年历 |
| 2 | 阅读统计 · 阅读计划 · 市场行情 · AI 助手 |
| 3 | **多媒体** · 文件传输 · 飞鸽传书 · 系统设置 |

**横屏回退（已定）**

- `pageWidth > pageHeight` 时：
  - 跳过 `drawRecentBookCover()`，`coverRectH = 0`，不申请/恢复封面快照缓冲；
  - `gridY = metrics.homeTopPadding + metrics.homeMenuTopOffset`（Baize 50 / Lyra 50），`gridH = pageHeight - gridY - buttonHintsHeight`；
  - 仍保持 4 列 × 3 行，`box` 按 `clamp` 自动缩到 56。
- **焦点环**：封面不显示时，`selectorIndex` 不能停在 0。`loop()` 里用 `const int minIndex = coverVisible ? 0 : 1;` 做环绕；`onEnter()` 若横屏且 `initialMenuItem == NONE`，`selectorIndex = 1`。否则会出现“选中一个看不见的封面、按确认直接打开书”的怪行为。
- 竖屏保留封面；横屏不裁切、不出现第 4 行。Lyra 主题当前横屏栅格本来就被 400px 封面挤出屏幕，这个改动顺带修好。

### 2.3 OPDS 的 12 格冲突（已拍板：移到文件浏览器）

**现状**：`hasOpdsServers` 时在索引 2 插入 OPDS，变成 13 格 → 4 行，和 3×4 冲突。  
**决定**：把 OPDS 入口移到「浏览文件」根目录的**伪行**（不写进 `files` 向量）：

- `FileBrowserActivity` 增加 `bool showOpdsRow = (mode == Mode::Books && basepath == "/" && OPDS_STORE.hasServers());`
  - 列表总数 `itemCount = files.size() + (showOpdsRow ? 1 : 0)`；
  - 伪行固定在第 0 行，文件索引 = 列表索引 - 1；
  - 伪行的图标用 `Library`，标题 `tr(STR_OPDS_BROWSER)`，无扩展名；
  - 长按删除、`findEntry()`、进入目录后的 `selectorIndex` 都要经过索引映射，伪行不可删除；
  - `render()` 的空列表判断用 `itemCount == 0`，不能再用 `files.empty()`（只有 OPDS 时列表不是空）。
- `ActivityManager`：`goToBrowser()` 改名/替换为 `goToOpds()`，用 **`pushActivity`** 打开 `OpdsServerListActivity`/`OpdsBookBrowserActivity`，让文件浏览器留在栈底；
- `OpdsServerListActivity` 选择服务器时仍是 `replaceActivity`（picker 被浏览器替换，返回不会回到 picker）；
- 返回语义（已定）：
  - `OpdsServerListActivity` picker 模式的 Back：`goHome(OPDS_BROWSER)` → **`finish()`**，回到文件浏览器；
  - `OpdsBookBrowserActivity` 根部 Back / CHECK_WIFI Back：`onGoHome()` → **`finish()`**；
  - 但 `OpdsBookBrowserActivity::onExit()` 在 Wi-Fi 开启时仍执行 `silentRestart()`（`OpdsBookBrowserActivity.cpp:42-52`，用于清理 Wi-Fi 会话后的堆碎片）。所以**只要联网浏览过 OPDS，退出时仍会重启到首页**；只有在 Wi-Fi 未启动/未连接的情况下才会真正回到文件浏览器。这是保留现有 Wi-Fi 清理策略的取舍，不为了“返回文件浏览器”去动 `silentRestart()`。
- `HomeActivity`：删除 `hasOpdsServers`、`onOpdsBrowserOpen()`、`menuItemToIndex/indexToMenuItem` 里的 OPDS 分支；
- `ActivityManager`：删除 `HomeMenuItem::OPDS_BROWSER` 与 `goHome()` 里按 activity 名回填 OPDS 的分支（`OpdsBookBrowserActivity.cpp:132` 的标题用 `STR_OPDS_BROWSER`，与枚举无关，保留）。

**备选**

- 保留第 13 格，允许 4 行（破坏 3×4 的硬要求）；
- 首页分页（12 格/页，左右翻页；13 格时第 2 页只有 1 个，观感差）。

### 2.4 多媒体入口

- `ActivityManager.h`：`HomeMenuItem` 增加 `MULTIMEDIA`（插在 `VOICE` 后，保持“第 9 格”）。
- `ActivityManager`：新增 `goToMultimedia()`，`replaceActivity(makeUniqueNoThrow<MultimediaActivity>(...))`；`MultimediaActivity` 构造失败时 `LOG_ERR` 并返回。
- `HomeActivity`：`gridLabels` 第 9 项插入 `tr(STR_MULTIMEDIA)`；`gridIcons` 插入 `UIIcon::Media`；`indexToMenuItem`/`switch` 增加分支。
- 多媒体入口/实现用 `#if defined(ONEPAGE_S3)` 包裹；本项目只维护 OnePage S3，其他目标不作为验收项（保留隔离只是避免无关目标把音频代码拖进链接）。
  - `HomeActivity::buildMenu()` 用 `#if defined(ONEPAGE_S3)` 决定是否插入第 9 项；S3 固定 12 格（3 行 × 4 列）。
- `UIIcon` 增加 `Media`；`LyraTheme::iconForName()` 32px 分支返回新的 `media.h` 位图。
- 新图标：`src/components/icons/media.h`（32×32，1-bit，预旋转 90° CCW，和现有图标一致），用 `scripts/convert_icon.py` 从简单音符 SVG/PNG 生成。图标缺失时 `iconBitmap()` 返回 `nullptr`，格子只显示标签，不崩。

---

## 3. 多媒体应用

### 3.1 页面结构（控制新增 Activity 数量）

只新增 **2 个 Activity**：

1. `MultimediaActivity`（入口 + 两个 Tab）
   - 顶部 header：`STR_MULTIMEDIA`
   - Tab：`本地音乐` / `网络电台`（Left/Right 切换）
   - 列表：本地 MP3 或电台；Up/Down 选择，Confirm 播放
   - 底部按键提示
2. `MediaPlayerActivity`（播放页）
   - 显示：来源、标题/台名、状态（播放中/暂停/缓冲）、采样率
   - 标题/台名按可用宽度自动换行（`GfxRenderer::wrappedText()`），不省略；行数多时向上扩展，避免压到状态块
   - Confirm 播放/暂停；Left/Right 音量 -/+（按键提示显示 `-` / `+`）；Up/Down 上一首/下一首（本地）或切台（电台），屏幕右侧边缘用 ↑/↓ 箭头标出这两个侧键；Back 停止并返回
   - 本地曲目播完自动播放下一首，最后一首播完停止；解码/打开失败停在错误页，不静默跳过；停止状态下 Confirm 重播当前条目
   - **不做每秒进度条**：e-ink 每秒刷新会闪烁、耗电；只在状态变化时重绘，暂停时显示一次已播放时长

`MultimediaActivity` 的列表复用 `GUI.drawList()`；`MediaPlayerActivity` 用简单文本 + 按键提示，不引入新主题组件。

### 3.2 解码与播放核心

**选型**

| 方案 | 许可 | 结论 |
|---|---|---|
| Helix（avocatOS 使用） | RPSL/RCSL | 不直接搬；与 MIT 项目混用有许可风险 |
| **minimp3** | CC0 | **采用**；单头文件、无 malloc、调用方给 `mp3dec_t` |
| ESP-ADF / ESP32-audioI2S | 依赖重、Flash 大 | 不采用 |

**新增 `lib/MediaPlayer/`**

```
MediaPlayer.h/.cpp     // 播放任务、状态机、命令、PCM 输出
Mp3Source.h/.cpp       // 文件源 / HTTP 流源，统一 read()
```

- 解码循环：
  1. 读取 MP3 字节到 16KB 输入缓冲（PSRAM）；
  2. 用 `mp3dec_decode_frame()` 解出一帧；
  3. 立体声就地降混为单声道（`(L+R)/2`）；
  4. 按 `SETTINGS.volume` 做整数缩放；
  5. `AUDIO.writePcm()` 写入 I2S DMA；
  6. 帧间检查 stop/pause/next 命令。
- 缓冲与栈：
  - `mp3dec_t` 约 9KB、一帧 PCM 最大 1152×2 样本（4.6KB）、16KB 输入缓冲全部放 PSRAM 的 `MediaPlayer` 上下文里，播放任务栈只用 8KB，不放大局部数组；
  - 单声道输出复用同一块 PCM 缓冲（左声道位置写 `(L+R)/2`），不额外分配 2.3KB。
- 文件源：
  - `Storage.openFileForRead()` + `HalFile::read()`；
  - 开头识别并跳过 ID3v2（10 字节头 + syncsafe size）；结尾 ID3v1 忽略；
  - 文件名作为标题（不做 ID3 文本解析，控制复杂度）。
- HTTP 源：
  - 复用 `esp_http_client` 的 `open/fetch_headers/read` 模式（参考 `HttpDownloader.cpp:64-220`）；
  - `NetBootstrap::ensureTlsAllocator()` + `ensureSystemTime()`（HTTPS 必须）；
  - 请求头 `Icy-MetaData: 0`，避免 ICY 元数据混进 MP3；
  - 重定向最多 5 跳；
  - 读超时 10s；stop 时由 `esp_http_client` 的 `is_async`/关闭句柄中止，或让 `read` 在 10s 超时后返回；
  - 断线/超时给出 `STR_RADIO_ERROR`，不自动无限重连。
- 采样率：
  - 解码帧头给出 `info.hz`（8k–48k）；
  - 第一次播放/换台时调用 `AUDIO.setSampleRate(info.hz)`；
  - 不做 44.1k→16k 重采样（省 CPU、省代码、保音质）。

### 3.3 `HalAudio` 扩展

**新增**

```cpp
static constexpr uint32_t DEFAULT_SAMPLE_RATE = 16000;
uint32_t sampleRate() const;
bool setSampleRate(uint32_t hz);   // 关功放 -> disable -> reconfig clock -> enable
```

**实现**

- `setSampleRate(hz)`：
  - `begin()` 确保通道已建（`begin()` 里把 `currentRate` 初始化为 `DEFAULT_SAMPLE_RATE`，`end()` 归零）；
  - 相同则直接返回；
  - `setEnabled(false)`；
  - `i2s_channel_disable(tx)`；
  - `i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(hz)`；
  - `i2s_channel_reconfig_std_clock(tx, &clk)`；
  - `i2s_channel_enable(tx)`；
  - 更新 `currentRate`（原子量，UI 任务只读）。
  - 任一步失败：`LOG_ERR`、保持 `currentRate` 不变、重新 `enable` 并返回 false；播放器收到 false 后停止本次播放，不把错误吞掉。
- `tone()` / `beep()` 内部把 `SAMPLE_RATE` 改成 `currentRate()`，否则 44.1k 下按键音会低 2.75 倍。
- **DMA 环**：当前 8×512 samples 在 16k 是 256ms，但在 44.1k 只有 93ms；Wi-Fi 读暂停会直接欠载。改为 `dma_desc_num = 8, dma_frame_num = 1024`，16k 下 512ms / 44.1k 下 186ms，代价是 **+8KB 内部 DRAM**（DMA 描述符必须放内部 RAM，不能 PSRAM）。这个分配只在 `AUDIO.begin()` 时发生一次。
- 保留 `SAMPLE_RATE` 作为兼容别名（`constexpr uint32_t SAMPLE_RATE = DEFAULT_SAMPLE_RATE;`），避免 TTS/UI 代码大改。
- **TTS 保护**：`TtsPlayer::speak()` 开头调用 `AUDIO.setSampleRate(DEFAULT_SAMPLE_RATE)`，防止多媒体把 I2S 留在 44.1k。
- **UI 音效保护**：`MediaPlayer` 暴露 `static bool isPlaying()`（原子全局，播放/暂停都算 true，直到 stop）；`UiSound::play()` 在它为 true 时直接返回，避免播放音乐时按键音把时钟切回 16k 打断音乐。不要用 `AUDIO.isStreamActive()` 做这个判断——UI 自己的 tone 也会刷新该时间戳，会把连续翻页音吞掉。
- 多媒体退出时 `AUDIO.setSampleRate(DEFAULT_SAMPLE_RATE)` + 关功放。

### 3.4 电台目录

- API：`https://de1.api.radio-browser.info/json/stations/search?...`
  - `codec=MP3&hidebroken=true&hls=0&bitrateMax=192&order=clickcount&reverse=true&limit=24`
  - 默认 `countrycode=CN`；Tab 内提供「华语 / 国际」切换（删除 countrycode）。
  - 请求头必须带 `User-Agent: CrossPoint/<version>`，Radio Browser 会拒绝空 UA。
- 镜像：`de1`、`de2`、`nl1`、`nl2`、`at1`、`fr1`，失败轮换（参考 `board_cloud.c:54-63`）。
- 解析：ArduinoJson 只取 `name`、`url_resolved`、`countrycode`，用固定 `char[64]`/`char[192]` 存储，最多 24 台；**不要**整段 JSON 常驻。URL 超过 191 字节直接跳过该台，不截断（截断的 URL 必然 404）。
- 播放流：`esp_http_client_config_t` 里 https 必须设 `.crt_bundle_attach = esp_crt_bundle_attach`，否则 HTTPS 电台握手失败；http 电台不需要。
- 缓存：默认列表（华语 / 国际）写入 `/.crosspoint/radio_<cc|world>.bin`，24 小时 TTL；时钟未同步时视为未命中。搜索不缓存。格式见 [file-formats.md](file-formats.md#网络电台缓存-crosspointradio_regionbin)。
- Wi-Fi：未连接时 `startActivityForResult(WifiSelectionActivity)`，模式照 `MarketActivity.cpp:91-105`；播放期间 `WIFI_IDLE.arm()/hold()`，退出 `release()`。

### 3.5 生命周期 / 资源

- `MultimediaActivity`：
  - `onEnter()`：扫 `/music`，最多 128 首；`reserve()` 后 `push_back`；
  - `onExit()`：清空列表，释放 PSRAM。
- `MediaPlayerActivity`：
  - `onEnter()`：调用 `MediaPlayer::start(source)`；播放任务（栈 8192 B，优先级 2）由 `MediaPlayer` 单例持有，**Activity 不持有任务上下文**，所以 Activity 销毁后残留任务不会 use-after-free；
  - **先取锁，再碰 I2S**：`UiSound.cpp:39-62` 记录过 10 MHz 低功耗档下 `i2s_channel_enable()` 永不返回；`HalPowerManager::Lock` 由 `MediaPlayer` 单例持有（不是 Activity），`start()` 里先取锁再 `AUDIO.begin()`/`setSampleRate()`；暂停时释放锁，恢复/换台时在任务内重新取锁；
  - `onExit()`：`MediaPlayer::stop()` 置停止标志并等待 done 信号量（最多 1s），然后关功放、恢复 16k。**不 `vTaskDelete` 强杀**：任务可能阻塞在 `i2s_channel_write()`/HTTP read 里，强杀会留下 I2S 写锁或半关闭的 socket。任务自己检查标志、清理 `HalFile`/HTTP、释放锁、自删；1s 未退出时 Activity 仍然退出，任务在 10s 读超时后自行结束（所有状态都在单例里，不碰 Activity）；
  - `MediaPlayer::start()` 在上一任务仍处于 `Stopping` 时返回 false，UI 显示“正在停止…”而不是叠加第二个解码器；
  - `preventAutoSleep()` 返回 `isPlaying()`（暂停时允许休眠）；
  - UI 只轮询原子状态，播放任务不碰 renderer。
- SD 并发：播放任务只持有自己的 `HalFile`；扫描在 UI 任务完成后再启动播放，避免和播放任务抢文件位置；所有访问仍走 `HalStorage` 互斥。

---

## 4. AI Hub 图标

### 4.1 图片处理

源图 `docs/对话生图.png`：1774×887，左右两张 887×887。

新增 `scripts/generate_ai_hub_icons.py`（或扩展 `convert_icon.py`）：

1. 裁左/右两半；
2. 按圆角矩形遮罩，把圆角外区域填白（1 = 纸面/透明），保留图标自身的圆角白边；
3. 灰度 + 阈值（建议 110–140，生成 2–3 档预览挑一档）；
4. 旋转 90° CCW（与 `drawIcon()` 的存储方向一致）；
5. 输出：
   - `src/components/icons/ai_chat96.h` / `ai_image96.h`（96×96，1.15KB each）
   - 可选 `ai_chat32.h` / `ai_image32.h`（32×32，128B each，用于小列表回退）

### 4.2 Hub 布局

**已拍板：两张 96px 卡片**

```
┌──────────────────────────────┐
│  AI 助手                      │
│  ╭──────────────────────────╮ │
│  │        ╭──────────╮      │ │
│  │        │ 96×96 图 │      │ │  ← 图标在卡片内居中
│  │        ╰──────────╯      │ │
│  │           对话            │ │
│  │      ────────────         │ │
│  │        和书灵聊聊          │ │
│  ╰──────────────────────────╯ │
│  ╭──────────────────────────╮ │
│  │        ╭──────────╮      │ │
│  │        │ 96×96 图 │      │ │
│  │        ╰──────────╯      │ │
│  │           生图            │ │
│  ╰──────────────────────────╯ │
└──────────────────────────────┘
```

**实现（复用现有主题组件，不新写一套卡片）**

- `BaseTheme.h` 的 `ChoiceCard` 增加一个字段：
  ```cpp
  struct ChoiceCard {
    const char* label;
    const char* hint;      // optional caption under the divider, nullptr for none
    const uint8_t* icon;   // optional 1-bit bitmap for GfxRenderer::drawIcon()
    int iconSize = 64;     // NEW: bitmap edge in px; 0/absent => 64
  };
  ```
  聚合初始化保持兼容：现有调用点只写 3 个字段，第 4 个用默认值。
- `BaseTheme::drawChoiceCards()` 把 `constexpr int iconSize = 64` 改成 `const int iconSize = card.iconSize > 0 ? card.iconSize : 64;`，其余布局不变（图标居中、标签换行、hint 在分隔线下）。
- `BaizeTheme::drawChoiceCards()` 也硬编码了 64（`BaizeTheme.cpp:335`）；同样改用 `cards[i].iconSize`，并把 `height >= 150` 的图标门槛按 `iconSize + 80` 计算，避免 96px 图标在小卡片里被跳过。
- `AiHubActivity::render()`：
  - 删除 `CompanionMascot` 引用和 hero 计算；
  - `ChoiceCard cards[2] = {{tr(STR_AI_CHAT), tr(STR_AI_HUB_TAGLINE), AiChat96, 96}, {tr(STR_AI_IMAGE), tr(STR_AI_IMAGE_HINT), AiImage96, 96}};`
  - `GUI.drawChoiceCards(renderer, Rect{screen.x, contentTop, screen.width, contentHeight}, 2, selectedIndex, cards);`
  - 卡片在 content 区内均分（两张卡各约 330px 高，竖屏）；横屏各约 170px，`drawChoiceCards` 的 hint 容量计算会自动丢掉 hint，不压边。
- 保留 `AiHubActivity` 的 `selectedIndex`/Confirm/Back 逻辑；
- 图标缺失（`drawIcon` 收到 nullptr）时回退到 `Mic`/`Image` 24px 列表的旧布局？**不**：`ChoiceCard.icon == nullptr` 时只画文字卡片，不崩，也不混两套布局。
- `STR_AI_HUB_TAGLINE` 目前是「你的阅读伙伴」，用于对话卡；生图卡用新键 `STR_AI_IMAGE_HINT`（“把想象画出来”），中英文各加一条。

**备选**：保留顶部吉祥物，只把两行列表图标换成 32×32 版本。缺点是 32px 下龙角/画笔细节会糊成黑块，不推荐。

### 4.3 资源

- 96×96 1-bit = 1,152 B/张，两张 2.3KB Flash；无堆分配。
- 预览图放 `.screenshots/` 或 `/tmp/opencode`，不提交。

---

## 5. 开机音效

### 5.1 声音设计

- **音源固定为 `docs/boot_sound/boot_sound.wav`**（5.6s，44.1kHz 立体声），不再运行时合成。
- `scripts/gen_boot_sound.py` 生成 `src/util/BootSoundData.h`：取左声道（源左右声道接近反相，直接平均会抵消约一半能量），线性重采样到 16kHz 单声道（源能量几乎全在 1kHz 以下，重采样无感），16-bit PCM 共 89,600 样本 / 约 175KB Flash。
- 幅度：直接按 `sample * SETTINGS.volume / 100` 缩放；源峰值约 -1.4dBFS，音量 20 时峰值约 5,570，安静但清楚。
- 只在首帧显示后播放；不跟随后续帧，避免和动画刷新抢 CPU。

### 5.2 实现

- `src/util/BootChime.h/.cpp`
  - `void startIfEnabled()`：`SETTINGS.soundFeedback && SETTINGS.volume > 0` 才继续；**先取 `HalPowerManager::Lock`**（`UiSound.cpp:39-62`：10 MHz 下 `i2s_channel_enable()` 会卡死），再 `AUDIO.begin()`、`setSampleRate(16000)`、`setEnabled(true)`、`delay(2)`，最后创建 4096B 任务（优先级 1）；
  - 任务内用 256 样本 `int16_t` 缓冲（512B 栈），从 `kBootSoundPcm` 分块读取、按音量缩放后 `writePcm()`；结束时 `drain(40)` 再关功放，并把采样率恢复为 `HalAudio::DEFAULT_SAMPLE_RATE`，防止 44.1kHz 残留影响后续提示音/TTS；
  - `void stop()`：置 atomic 停止标志，等待任务自己退出（最多 300ms）。**不要**在 `i2s_channel_write()` 阻塞时 `vTaskDelete` 强杀——I2S 驱动的写锁可能留在半释放状态，后续 UI 音效会卡死。任务每 256 样本（16ms）检查一次停止标志，退出前 `drain(40)`、`AUDIO.setEnabled(false)`、释放 `HalPowerManager::Lock`，最后 `vTaskDelete(nullptr)` 自删；300ms 没退出就只 `LOG_DBG` 并返回，任务会在本次 chunk 后自行结束（开机阶段没有别的东西会删它）。
  - 静态 `TaskHandle_t` + `std::atomic<bool>`；重复 `start()` 先 `stop()`，防止两次开机动画叠加。
- `BootActivity::onEnter()`：
  - `requestUpdateAndWait()` 首帧完成后调用 `BootChime::startIfEnabled()`；
  - `onExit()` 调 `BootChime::stop()`。
- 与 `UiSound` 共用 `AUDIO`，但开机阶段没有其它音频消费者，不需要抢锁。
- 深睡唤醒不走 `BootActivity`（`main.cpp` 的 `BootResume::QuickResume` 直接回阅读器），因此只有冷启动/复位会响；这是预期行为，不额外加唤醒音。

### 5.3 开关（已拍板：跟随现有提示音开关）

- 不新增设置字段、不加 SettingsList 行、不加翻译。
- 条件：`SETTINGS.soundFeedback && SETTINGS.volume > 0`。
- `soundFeedback` 默认是 `0`，所以**默认开机静音**；用户需要在系统设置里打开“提示音”后才会听到。验收时要明确记录这一点，避免误判为音效没实现。
- `CrossPointSettings.h:294-303` 的注释已经把这个开关描述为按钮/翻页反馈音；实现时把注释改成“按钮/翻页/开机提示音”，避免语义漂移。

---

## 6. 资源预算

| 项目 | 估算 | 说明 |
|---|---|---|
| Flash：首页/图标/文案 | ~10KB | 代码 + 2 张 96px 图标 |
| Flash：minimp3 + 播放器 | ~25–40KB | 解码器 + 状态机 + HTTP 源 |
| Flash：开机音效 PCM | ~175KB | 5.6s × 16kHz × 16-bit 单声道，`BootSoundData.h` |
| **Flash 合计** | **<60KB** | app 槽 0x7F0000 = 7.94MB；当前固件 5.93MB（71.3%），余量 2.28MiB |
| PSRAM：decoder + 输入/流缓冲 | ~50KB | `mp3dec_t` 9KB、16KB 输入、16KB 流缓冲、4.6KB PCM |
| PSRAM：曲目/电台表 | ~30KB | 128 首 × ~200B；24 台 × ~256B |
| 内部 DRAM：任务栈 | ~24KB | 播放 20KB + chime 4KB（实测 chime 结束仍余 2.1KB） |
| 内部 DRAM：DMA 环 | +8KB | 8×512 → 8×1024 samples（44.1k 下 93ms → 186ms 余量） |
| 堆分配方式 | PSRAM-first | `heap_caps_malloc(MALLOC_CAP_SPIRAM)`，失败回退 internal；检查 nullptr |

> 说明：S3 有 8MB PSRAM，和 C3 的 380KB 约束不同；但仍禁止在热路径用 `std::string`、禁止无 `reserve()` 的 `push_back`、禁止裸 `new`。所有新分配用 `makeUniqueNoThrow` 或 `heap_caps_*` + 明确释放。

### 6.1 风险与对策

| 风险 | 触发条件 | 对策 |
|---|---|---|
| 44.1k 下 I2S 欠载 | Wi-Fi 读暂停 >93ms | DMA 环 8×1024（186ms）；播放任务优先级 2；读超时 10s |
| 4 字中文标签仍被截断 | CJK 回退字宽 >25.5px | 标签先用 `tileW - 8`；设备截图确认后若仍截断，放宽到 `tileW`（110px），不再缩字号 |
| 电台流帧边界 | TCP 分片任意切 MP3 帧 | 16KB 字节队列 + `mp3dec_decode_frame` 返回 0 时保留尾部、继续读；不做逐字节扫描 |
| Wi-Fi 会话堆碎片 | OPDS/电台退出 | OPDS 保留 `silentRestart`；电台用 `WIFI_IDLE` + `disconnect`，不额外 reboot |
| 用户已有开机动画改动 | `BootActivity.cpp`/`BootAnimationFrames.h` 已修改未提交 | 只在 `onEnter/onExit` 加 chime 调用，不重排帧、不改帧数据 |
| `setSampleRate` 失败 | 时钟不支持/通道忙 | 返回 false，播放器停止并显示 `STR_RADIO_ERROR`/`STR_PLAYBACK_FAILED`，不静默继续 |
| AI 图标 96px 糊 | 阈值过低/缩放 | 已用 96px 直接阈值预览确认可辨；脚本保留 2–3 档阈值，选最清楚的一档 |

---

## 7. 实施顺序与 TODO

> 这是本次更新的任务清单；按依赖顺序执行，每个阶段可独立构建/验收。

### P0 · 方案确认（已完成）

- [x] 确认 `SCOPE.md` 媒体播放例外（仅 OnePage S3）
- [x] 确认 OPDS 处理方式（移到文件浏览器）
- [x] 确认 AI Hub 布局（两张 96px 卡片）
- [x] 确认开机音效开关策略（跟随 `soundFeedback`）

### P1 · 首页（0.5–1 天）

- [x] H1 `BaizeTheme::drawHomeGreeting()` 去掉标题/tagline/吉祥物，只留电池（`BaizeTheme.cpp:444-470`）
- [x] H2 `homeTopPadding` 176 → 40（`BaizeTheme.h:25`）；竖屏封面卡与栅格重新对齐
- [x] H3 `GRID_COLUMNS=4`、`BaseTheme::preferredHomeColumns()=4`；`gridColumnsFor()` 删除，调用处直接传 4
- [x] H4 `LyraTheme::drawHomeIconGrid()`：72px 圆角框 + 框外单行 UI_10 标签 + 选中 3px 框
- [x] H5 `BaizeTheme::drawHomeIconGrid()`：同样结构，保留 `inset`/圆角
- [x] H6 12 个入口顺序；删除 `reviewDue`/`reviewLabel`/`loadDue()`；`buildMenu()` 用 `#if defined(ONEPAGE_S3)` 插入多媒体
- [x] H7 横屏：`pageWidth > pageHeight` 跳过封面、`coverRectH=0`、栅格从 `homeTopPadding + homeMenuTopOffset` 开始；焦点环最小索引改为 1
- [x] H8 OPDS 伪行：`FileBrowserActivity` 索引映射、渲染、删除保护；`goToOpds()` 用 `pushActivity`
- [x] H9 返回语义：picker Back / OPDS 根部 Back 改 `finish()`；删除 `HomeMenuItem::OPDS_BROWSER` 与首页入口
- [ ] H10 竖屏 + 横屏 + 4 方向截图走查（先只验证首页）

### P2 · 多媒体入口与图标（0.5 天）

- [x] M1 `HomeMenuItem::MULTIMEDIA` + `ActivityManager::goToMultimedia()`
- [x] M2 `UIIcon::Media` + `media.h` 32px 图标 + `iconForName()` 映射
- [x] M3 `STR_MULTIMEDIA` 等 i18n 键（中/英）
- [x] M4 空列表/错误状态文案

### P3 · 音频 HAL 与本地 MP3（2–3 天）

- [x] A1 `HalAudio::setSampleRate()` + `currentRate()` 原子量；`tone()`/`beep()` 用当前采样率
- [x] A2 DMA 环 8×512 → 8×1024；验证 16k TTS 不受影响
- [x] A3 `TtsPlayer::speak()` 播放前重置 16k；`UiSound::play()` 在 `MediaPlayer::isPlaying()` 时跳过
- [x] A4 vendor minimp3（`lib/minimp3/minimp3.h` + 一个 `minimp3.cpp` 定义 `MINIMP3_IMPLEMENTATION`，附 CC0 LICENSE 说明）
- [x] A5 `lib/MediaPlayer`：文件源、ID3v2 跳过、解码、降混、音量、I2S 输出
- [x] A6 `MediaPlayer` 单例：播放任务/命令/状态机；stop/pause/next；任务自删、`HalFile`/HTTP 清理、`Stopping` 状态防重入
- [x] A7 `MultimediaActivity` 本地音乐 Tab + `MediaPlayerActivity`
- [x] A8 44.1k/48k/32k/22.05k、单/立体声、中文文件名实测
- [x] A9 堆/栈水位日志（内部堆、PSRAM、任务 high-water）

### P4 · 网络电台（2 天）

- [x] R1 `lib/Radio`：Radio Browser 镜像轮换 + `User-Agent` + ArduinoJson 过滤解析
- [x] R2 HTTP MP3 流源：`esp_http_client`、重定向、超时、`Icy-MetaData: 0`、https 的 `crt_bundle_attach`
- [x] R3 `NetBootstrap` TLS/时间；Wi-Fi 选择页与 `WIFI_IDLE`
- [x] R4 电台 Tab、华语/国际切换、缓冲/错误状态
- [x] R5 播放中切台/停止/退出；HTTP 句柄释放
- [ ] R6 弱网/断流/403/重定向实测

### P5 · AI Hub 图标（0.5–1 天）

- [x] I1 裁切/遮罩/阈值脚本 + 2–3 档预览（`/tmp/opencode` 已确认 96px 直接阈值可辨）
- [x] I2 生成 `ai_chat96.h` / `ai_image96.h`
- [x] I3 `ChoiceCard.iconSize` 字段 + `BaseTheme`/`BaizeTheme::drawChoiceCards` 支持
- [x] I4 `AiHubActivity` 两卡片布局；竖屏/横屏；新增 `STR_AI_IMAGE_HINT`
- [x] I5 删除 hero 吉祥物引用（`VoiceActivity`/`AiImageActivity` 自己的吉祥物保留）

### P6 · 开机音效（0.5 天）

- [x] B1 `BootChime` 生成器 + 任务 + stop
- [x] B2 `BootActivity` 首帧后启动、`onExit` 停止
- [x] B3 复用 `SETTINGS.soundFeedback`（默认关）+ `SETTINGS.volume`，不新增设置；更新字段注释为“按钮/翻页/开机提示音”
- [x] B4 提示音开/关、音量 0、冷启动实测，确认无爆音、首帧不延迟


### P3/P6 真机验证记录（2026-12-01，OnePage S3）

- 烧录 `onepage_s3` 后首页显示 12 格、第 9 格为「多媒体」；`/music` 44 首全部列出。
- 播放 44.1 kHz / 2ch / 320 kbps 曲目：日志 `AUD sample rate 44100 Hz amp=1`、`MP3 44100 Hz 2 ch 320 kbps`，
  声音正常；暂停 / 继续、音量 ±5% 生效并写入设置；返回后 `sample rate 16000 Hz`、任务自删；
  内部堆 139 592 → 112 408（播放中，含 20 KB 栈）→ 134 740（返回），PSRAM 回到基线附近，无泄漏。
- 任务栈水位：`session end, stack high-water 2900 B`（20 KB 栈 ≈ 用 17.5 KB，余量 2.9 KB）。
- 开机 chime：`CHM boot chime started (volume 30)`，随后 `AUD MAX98357A I2S TX up at 16000 Hz`，无爆音日志、首帧不延迟。
- 真机发现并修复的两个问题（构建阶段无法发现）：
  1. `mp3dec_scratch_t` 实测 16 256 B 是 `mp3dec_decode_frame()` 的局部变量，8 KB 任务栈第一帧即 panic
     （BREAK/illegal instruction）→ 栈提升到 20 KB。
  2. `HalAudio::setSampleRate()` 先 `setEnabled(false)` 却没恢复功放，而播放任务在首帧定采样率前就已开功放，
     导致整段音乐无声 → 现在保存并恢复 `wasEnabled`（真机已确认有声）。
- 列表图标补了 24 px 版本（`media24.h`），之前只有 32 px，24 px 列表里图标为空。


### P4 真机验证记录（2026-12-01，OnePage S3）

- 电台 Tab：Wi-Fi 自动连上已保存网络（Prefoco，-53 dBm），`de1.api.radio-browser.info` 返回 27 014 B → `parsed 24 stations`；
  切到「国际」后重新拉取 28 207 B。镜像轮换、`User-Agent`、`crt_bundle_attach` 均生效。
- 播放 `https://lhttp.qtfm.cn/live/15318317/64k.mp3`（CNR-1 中国之声）：`stream open` → `sample rate 48000 Hz amp=1`
  → `48000 Hz 2 ch 64 kbps`，暂停 / 继续 / 返回停止都正常；返回后 `sample rate 16000 Hz amp=0`。
- 内存：内部堆 90 724 → 61 624（TLS + 20 KB 栈）→ 90 724；PSRAM 7 967 776 → 7 874 576 → 7 961 572。
  连续 start/stop 三轮后两个数字都精确回到同一值，无泄漏（首次 -6 KB 为 mbedTLS 常驻池）。
- 任务栈水位：流式会话 2 760–2 792 B 空闲（20 KB 栈）。
- 失效电台（`lhttp.qingting.fm/live/4804/64k.mp3`）在 `esp_http_client_open` 阶段失败，界面显示「播放失败」，不崩溃、不无限重连。
- 真机修正：流式会话的采样率要等 HTTP 建连后才知道，播放页原来只在 state 变化时重绘，导致 48 000 Hz 一行始终不出现 →
  现在 loop() 同时跟踪 `sampleRate()` 变化并补一次重绘。
- 后续补充：默认列表已加 24 小时缓存（`/.crosspoint/radio_<cc|world>.bin`，见 [file-formats.md](file-formats.md#网络电台缓存-crosspointradio_regionbin)），搜索仍每次拉取；没有「按点击量排序」以外的筛选；断流后不自动重连（符合方案 §3.4）。

### 播放列表导航（2026-12-01 补充实现 + 真机验证）

- 方案 §3.1 里的上一首/下一首之前没做：播放页只拿了单个路径。现在把整张列表（`MediaItem{title, source, stream}`）**按值**移交播放页——播放页是 push 上去的、且要拿到前后元素，按引用会让它依赖列表页的生命周期。44 首约 5 KB 堆，退出即释放。按键在 P7 调整为：Left/Right 音量 -/+，Up/Down 上一首/下一首（本地）或切台（电台）。
- 切曲/切台 = `stop()`（等旧会话自删，实测 1 s 内）→ `start*()`，不存在两个解码器并存。表头副标题显示 `n / N` 便于定位。
- 真机：本地 44 首 `1/44 → 2/44 → 3/44 → 2/44`，每首都 `44100 Hz 2 ch 320 kbps` 正常起播；电台 `2/24 CNR-1 中国之声 → 3/24 清晨音乐台 → 2/24`，每次约 1.2 s 完成切台，`48000 Hz` 正常出声。
- 边界：卡死的流站会拒绝切换（旧任务仍在 `read` 里），表现为「播放失败」，不会叠两个解码器。

### P7 · 收口（1 天）

- [x] V1 `pio run -e onepage_s3` 0 error/warning
- [x] V2 `clang-format`、`pio check`
- [x] V3 主机测试（若新增纯逻辑）
- [ ] V4 设备：4 方向首页、SD 音乐、电台、AI 图标、开机音效
  - 已复核（2026-12-01 下午）：竖屏首页 12 格、本地音乐播放 / 暂停 / 上一首 / 下一首 / 退出、超长曲名换行、开机 chime；播放页 Left/Right 音量 -/+（底部提示 `-` / `+`）、Up/Down 切歌（3/44 ↔ 4/44）实测正常；
  - 待复核：4 方向首页、网络电台、AI Hub 96px 图标。
- [ ] V5 堆日志：播放前后内部堆/PSRAM 差值；无泄漏
  - 已复核：连续两首播放 + 返回，内部堆 134 844 → 105 856（含 20KB 栈）→ 134 736 B，PSRAM 会话间稳定在 7 964 840 B；
  - 待复核：异常退出、播放中断流/坏文件。
- [x] V6 更新 `SCOPE.md`、README 与 USER_GUIDE 的多媒体说明

### P7 交互微调（2026-12-01 晚）

- 本地音乐播完自动切下一首，最后一首停止；流媒体不自动切台，坏文件停在「播放失败」。
- 播放页按键：`Left/Right` 音量 `-`/`+`（底部提示同步改名），`Up/Down` 上一首/下一首；侧键在屏幕右缘用 ↑/↓ 箭头标出（`BaseTheme::drawSideButtonArrows()`，单曲/单台不显示）。
- 真机已复核自动切歌键位与音量：本地 3/44 ↔ 4/44、音量 100 → 95 → 100。
- [x] 真机复核（2026-12-02）：右缘 ↑/↓ 箭头在本地音乐与网络电台播放页都显示，位置与两个侧键对应；本地 `1/44 ↔ 44/44`、电台 `1/24 ↔ 24/24` 切换生效；超长曲名仍完整换行；单曲/单台时箭头隐藏（按 `items.size() > 1` 分支实现）。
- [ ] 待真机：一曲播完自动切下一首并继续出声；最后一首停住，`Confirm` 重播；坏文件停在错误页。
- [x] 真机复核（2026-12-02）：电台切台后采样率/标题随之更新（44100 Hz → 48000 Hz），返回时直播流 `stop timed out` 约 2.3 s 后自行结束（`session end, stack high-water 2836 B`），未崩溃；内部堆播放中最低 56 336 B，PSRAM 从约 7.95 MB 降至 7.87 MB（TLS/解码缓冲），会话结束后回收。
- [x] 修复：进入多媒体列表的首帧会先画一次空态文案；中文 `STR_NO_MUSIC` 在竖屏约 500 px，超出 480 px 屏宽并产生 148 条 `[ERR] [GFX] !! Outside range`。现按内容宽度换行（最多 3 行）并居中；重新烧录后复入列表，串口 `Outside range` 与 `[ERR]` 均为 0 条。
- [x] 本机构建/静态检查：`pio run -e onepage_s3` SUCCESS；`pio check -e onepage_s3 --skip-packages` PASSED（0 medium/high）。

### P7 收口记录（2026-12-01）

- **构建**：`pio run -e onepage_s3` SUCCESS，0 error/warning；Flash 5,930,944 / 8,323,072 B（71.3%，app 槽 0x7F0000），DIRAM 208,783 B。
- **Flash 分区**：`partitions.csv` 删除从未使用的 3.375MiB SPIFFS，双 app 槽 0x640000 → 0x7F0000（6.25 → 7.94MiB），OTA 余量 623KB → 2.28MiB；真机回读分区表一致。代码与脚本均未引用 SPIFFS，用户数据全部在 SD 卡。注意：分区表只随 USB 全量烧录更新，其他设备要从本版起获得新槽位，需要一次 USB 烧录；旧分区上的 OTA 仍按 6.25MiB 槽校验。
- **真机复核（2026-12-01 下午）**：重新烧录后串口无 `[ERR]`；首页 12 格；`/music` 44 首；首曲 `44100 Hz 2 ch 320 kbps`，超长曲名完整换行（不再省略号），暂停 / 下一首 / 返回均正常；播放页按键确定为 `Left/Right` 音量 `-`/`+`（底部提示同步改名）、`Up/Down` 上一首/下一首——本地 3/44 ↔ 4/44 切歌、音量 100 → 95 →（电台页）100 均实测生效；返回后内部堆 134 736 B（播放入口前 134 844 B），PSRAM 两轮会话稳定在 7 964 840 B；播放任务栈空闲 2 752 B（20KB 栈）。开机 chime 任务改 4KB 栈后结束水位 2 120 B（原 2KB 栈仅余 72 B）。
- **格式**：本次新增/修改的 C++ 文件全部过 `clang-format`；第三方 `minimp3.h` 与生成的图标/动画帧头文件不格式化。
- **静态检查**：`pio check -e onepage_s3 --skip-packages` PASSED；修复了 `MultimediaActivity::stations` 未初始化（cppcheck medium）与 `FileBrowserActivity::findEntry()` 找不到条目时误落到 OPDS 伪行的问题。
- **主机测试**：`cmake -S test -B build/test && cmake --build build/test && ctest --test-dir build/test` → **412/412 passed**；本次新增逻辑均为设备/网络相关，没有新增纯逻辑测试。
- **文档**：`SCOPE.md` 媒体例外、README「多媒体」章节、USER_GUIDE §3.1/§3.14、`docs/file-formats.md` 电台缓存格式均已补齐；`BootChime` 结束时打印任务栈 high-water，`MediaPlayer` 在会话开始/结束打印内部堆、最大块与 PSRAM 余量，供 V5 真机核对。
- **剩余（需真机）**：V4 的 4 方向首页 / 网络电台 / AI Hub 图标、V5 异常退出与断流、H10 四方向截图走查、R6 弱网/断流/403/重定向实测。按所有者 2026-12-01 裁定，只测 OnePage S3。

---

## 8. 验收标准

### 首页

- 竖屏：无问候语/吉祥物；电池可见；封面卡 + 3×4 栅格 + 按键提示不重叠。
- 每个标签单行，不出现第二行；4 个中文字符完整显示。
- 图标在圆角框内，文字在框外；选中框 3px，未选中 1px；没有整格反白。
- 横屏：不裁切、不出现第 4 行；封面卡隐藏，栅格从 header 下开始。
- OPDS（若配置）：首页仍 12 格；「浏览文件」根目录第一行是 OPDS；从那里进入 OPDS 正常。
- OPDS 退出：联网浏览后仍会重启到首页（现有 `silentRestart` 策略）；未联网时 Back 回到文件浏览器。验收时按这个语义记录，不算缺陷。

### 多媒体

- `/music` 下 MP3 可播放、暂停、上一首/下一首、退出停止。
- 44.1k/48k 曲目不变调、不加速；I2S 时钟切换无爆音。
- 中文文件名正常显示；无 ID3 也能播；曲名超过一行时换行显示完整标题，不出现省略号。
- 本地曲目播完自动切到下一首并继续出声；最后一首播完停止，不循环；坏文件停在「播放失败」，不自动跳过；停止后 `Confirm` 重播当前条目。
- 播放页 `Left/Right` 为音量 `-`/`+`，`Up/Down` 切歌/切台；屏幕右缘的 ↑/↓ 箭头与两个侧键对得上，单曲/单台时不显示。
- 电台：Wi-Fi 未连接时能进入选择页；连接后能拉列表并播放；断流显示错误，不卡死。
- 播放时按键不触发 UI 音效打断音乐；TTS 在多媒体退出后仍是正常语速。
- 退出播放页后内部堆回到基线（±2KB），PSRAM 释放。

### AI Hub

- 两张图清晰可辨（龙/书、画笔/画架），96px 卡片不糊成黑块。
- 选中/确认/返回行为与现在一致；无图标时只显示文字卡片，不崩。
- 竖屏/横屏都不重叠；横屏允许省略 hint，不压边。

### 开机音效

- 首帧出现后约 0–100ms 开始，播放约 5.6s；无爆音/咔哒。
- 音量 0 或开关关时完全静音。
- 不延迟首帧；开机动画节奏不变。
- 只有冷启动/复位走 `BootActivity`，会响；深睡唤醒直接回阅读器，不响（预期）。
- 不残留 I2S 任务；连续两次开机不会叠加两遍音效。

---

## 9. 已拍板

| # | 问题 | 决定 |
|---|---|---|
| 1 | `SCOPE.md` 明确排除媒体播放，是否继续？ | 继续；`SCOPE.md` 记录“OnePage S3 多媒体为例外”，代码用 `#if defined(ONEPAGE_S3)` 隔离；项目只维护 S3（2026-12-01） |
| 2 | 首页 12 格后 OPDS 放哪？ | 移到「浏览文件」根目录伪行（第 0 行，不写入 `files`） |
| 3 | AI Hub 两张图怎么用？ | 改成两张 96px 卡片，去掉顶部吉祥物；复用 `ChoiceCard` + `iconSize` |
| 4 | 开机音效如何控制？ | 跟随现有 `SETTINGS.soundFeedback`；默认关，音量缩放 |
| 5 | OPDS 退出是否回到文件浏览器？ | 联网浏览后保留 `silentRestart()`，重启到首页；未联网才 `finish()` 回文件浏览器。不为此改动 Wi-Fi 堆清理策略 |
| 6 | 44.1k 下 I2S DMA 余量不足怎么办？ | DMA 环从 8×512 提到 8×1024（+8KB 内部 DRAM），不做重采样 |

### 本次不做（明确边界）

- 不做播放进度条/拖动、不做后台播放（离开播放页即停止）、不做播放列表编辑/收藏。
- 不解析 ID3 文本、不显示专辑封面；文件名即标题。
- 不做电台收藏、不做 HLS、不做 AAC/FLAC（默认列表的 24 小时缓存已实现，见 §3.4）。
- 不做首页分页、不做第 4 行、不做 OPDS 角标。
- 不改首页焦点模型：四个方向键仍按现有逻辑逐格步进（一个按键 = 下一个/上一个格子），不改成“左右同排、上下同列”的二维导航。这是现有行为，本次只改布局。
- 不修改 `docs/boot_images/` 和现有 `BootAnimationFrames.h` 的帧内容（用户已有未提交改动，保留）。

按 P1 → P2 → P3 → P4 → P5 → P6 → P7 执行；P1/P2/P5/P6 可并行，P3/P4 依赖 `HalAudio` 改造。
