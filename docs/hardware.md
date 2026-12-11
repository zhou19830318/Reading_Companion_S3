# 硬件与构建事实（Hardware & Build Facts）

本页固定 OnePage 阅读器的硬件事实与构建边界，作为固件、文档和排障的共同依据。
**只记录能从仓库代码 / 板卡定义 / 真机读取中验证的内容**；无法确认的项标记为
`UNKNOWN`，不要在改动前凭经验补全。

- 板卡：OnePage V3.1（ESP32-S3R8）
- 固件：CrossPoint 的 OnePage 独立移植版，版本见 `platformio.ini` 的
  `[crosspoint] version`
- 目标环境：`onepage_s3`（默认）；ESP32-C61 旧板仅保留 `onepage` 环境
- 上游参考：Xteink X4/X3（ESP32-C3）——引脚与外设不同，不要混用

## 1. SoC、存储与显示

| 项目 | 事实 | 依据 |
|---|---|---|
| SoC | ESP32-S3R8，QFN56（真机 rev v0.2），双核 Xtensa LX7 @ 240 MHz | `boards/onepage-s3.json`；`esptool flash-id` |
| 内部 SRAM | 320 KB（PlatformIO 报告 RAM 327,680 B） | `boards/onepage-s3.json` |
| PSRAM | 8 MB，片内 Octal（OPI），`qio_opi` 镜像，3.3 V | `boards/onepage-s3.json` |
| Flash | 16 MB，QIO，80 MHz；真机为 Winbond `ef 4018`（3.3 V，quad） | `boards/onepage-s3.json`、`platformio.ini`；`esptool flash-id` |
| Flash 厂商差异 | 部分 V3.1 板使用 Puya PY25Q128HA（`85`），stub 压缩会失败，需 `--no-stub` | `README.md`「安装固件」 |
| 显示屏 | 800 × 480 单色电子纸，SSD1677 控制器，4.26 英寸 | `open-onepage-sdk/libs/display/EInkDisplay/include/EInkDisplay.h:27-30` |
| 帧缓冲 | 48,000 B（800 × 480 ÷ 8），**单缓冲** | `EINK_DISPLAY_SINGLE_BUFFER_MODE=1` |
| 存储 | Micro SD，SPI 模式（板载为 4-bit SDMMC，SdFat 无 ESP32 SDIO 驱动） | `lib/hal/HalGPIO.h:20-26` |

编译产物（`pio run -e onepage_s3`，2026-12-10 实测）：Flash 6,229,787 B /
8,323,072 B（74.8%），静态 RAM 142,440 B / 327,680 B（43.5%）。每个应用分区
7.94 MiB，本次构建的 OTA 余量约 2.0 MiB（`partitions.csv`）。

## 2. 引脚映射（OnePage V3.1 / ESP32-S3R8）

全部定义在 [`lib/hal/HalGPIO.h`](../lib/hal/HalGPIO.h)；这是唯一可信的引脚来源。

### 电子纸（FSPI，只写）

| 信号 | GPIO | 说明 |
|---|---|---|
| EPD_SCLK | 39 | SPI 时钟 |
| EPD_MOSI | 38 | 数据 |
| EPD_CS | 40 | 片选 |
| EPD_DC | 41 | 数据 / 命令 |
| EPD_RST | 42 | 面板复位（不是电源轨） |
| EPD_BUSY | 45 | 忙信号；**strapping 脚**，由面板驱动 |

### SD 卡（HSPI）

| 信号 | GPIO | 说明 |
|---|---|---|
| SD_CS | 8 | 片选（对应 D3） |
| SD_SCLK | 12 | 时钟 |
| SD_MOSI | 9 | 命令线（CMD） |
| SD_MISO | 11 | 数据线（D0） |
| SD_EN | 14 | MT9700 负载开关，高 = +SD3V3 |

### 按键

| 按键 | 连接 | 说明 |
|---|---|---|
| 正面 4 键 | GPIO1（ADC1_CH0）梯形电阻 | BACK / CONFIRM / LEFT / RIGHT，可重映射 |
| 侧键 PREV | GPIO15 | 逻辑 `Up`，低有效 |
| 侧键 NEXT | GPIO0 | 逻辑 `Down`，低有效；**BOOT strapping 脚** |
| 电源键 | GPIO21 | 低有效，不参与重映射 |

逻辑映射见 [`src/MappedInputManager.cpp`](../src/MappedInputManager.cpp)，
默认值见 [`src/CrossPointSettings.h`](../src/CrossPointSettings.h)。

### 电源与检测

| 信号 | GPIO | 说明 |
|---|---|---|
| BAT_GPIO0 | 2 | 电池电压（ADC1_CH1），5.1 M / 5.1 M 分压 → 读数 ×2 |
| BAT_CHG_EN | 5 | MSTP4056H CE；拉低暂停充电以采样电池 |
| POWER_HOLD | 18 | 软电源锁存，上电后尽快拉高并保持 |
| UART0_RXD | 13 | USB 检测（LM66200 ST 开漏，低 = USB 插入） |
| RTC_IRQ | 48 | PCF8563 `/INT`（开漏，低有效） |

### I²C 传感器（400 kHz）

| 器件 | 地址 | GPIO |
|---|---|---|
| SHT30 温湿度 | `0x44` | SDA 16 / SCL 17 |
| PCF8563 RTC | `0x51` | SDA 16 / SCL 17 |
| MSA311 加速度计 | `0x62`（备用 `0x63`） | SDA 16 / SCL 17 |

### 音频

| 信号 | GPIO | 说明 |
|---|---|---|
| PDM_CLK | 3 | 麦克风 PDM 时钟（MCU 输出） |
| PDM_DIN | 4 | 麦克风 PDM 数据（MCU 输入） |
| AUDIO_EN | 43 | Q2 功放接地开关，高 = MAX98357A 上电 |
| AUDIO_BCLK | 44 | I²S 位时钟 |
| AUDIO_LRCLK | 46 | I²S 声道选择；**strapping 脚**，保持低 / 悬空 |
| AUDIO_DIN | 47 | I²S 数据到 MAX98357A |

> **strapping 风险**：GPIO0、GPIO45、GPIO46 参与启动配置。改动这些引脚的
> 上下拉、复用或外设初始化顺序前，先对照原理图与 ESP32-S3 数据手册，并在真机
> 冷启动验证。不要用延时掩盖绑带竞争或电源跌落。

## 3. Flash 分区

[`partitions.csv`](../partitions.csv)：

| 名称 | 类型 | 偏移 | 大小 |
|---|---|---|---|
| nvs | data/nvs | `0x9000` | 20 KB |
| otadata | data/ota | `0xE000` | 8 KB |
| app0 | app/ota_0 | `0x10000` | 7.94 MiB |
| app1 | app/ota_1 | `0x800000` | 7.94 MiB |
| coredump | data/coredump | `0xFF0000` | 64 KB |

烧录偏移必须来自当前构建产物，不要手抄。`pio run -e onepage_s3 -t upload`
会读取分区表；手动烧录合并镜像时用 `0x0`，单独的 `firmware.bin` 用 `0x10000`。

## 4. 构建工具链

| 项目 | 值 |
|---|---|
| 构建系统 | PlatformIO + [pioarduino](https://github.com/pioarduino/pioarduino) |
| 平台包 | `platform-espressif32` 55.03.37（`platformio.ini` 中固定 zip URL） |
| 框架 | Arduino-ESP32（随平台包） |
| 语言 | C++20（`-std=gnu++2a`），`-fno-exceptions`，无 RTTI |
| 板卡定义 | [`boards/onepage-s3.json`](../boards/onepage-s3.json)（`onepage-c61.json` 为旧板） |
| 日志级别 | `default` / `onepage_s3` = 2（debug），`gh_release*` = 1（info），`slim` = 无串口 |

环境一览：

| 环境 | 目标 | 用途 |
|---|---|---|
| `onepage_s3` | S3 | 默认开发 / 日常烧录 |
| `gh_release` | S3 | 发布构建（LOG_LEVEL=1） |
| `gh_release_rc` | S3 | 候选发布，版本带 `-rc+<hash>` |
| `slim` | S3 | 无串口输出的精简构建 |
| `onepage` | C61 | 早期 C61 板，不用于 S3 真机 |
| `default` | C3 | 上游 X4 基线，仅编译参考 |

## 5. 真机验证清单

```bash
# 1. 识别芯片 / flash（不要用任意延时判断启动）
~/.platformio/penv/bin/python -m esptool --chip esp32s3 -p /dev/ttyACM0 flash-id

# 2. 构建
~/.platformio/penv/bin/pio run -e onepage_s3

# 3. 烧录（Winbond flash 可走 stub；Puya 板改 --no-stub + 115200）
~/.platformio/penv/bin/pio run -e onepage_s3 -t upload

# 4. 串口日志
~/.platformio/penv/bin/pio device monitor -b 115200
```

启动日志应至少确认：芯片型号、PSRAM 大小、SD 卡挂载、固件版本
（`CROSSPOINT_VERSION`）、显示初始化、Wi-Fi 状态与最终进入主界面。

`src/HardwareSelfTest.cpp` 提供传感器 / 音频自检（`HW` 日志：SHT30 温湿度、
PCF8563 时间、MSA311 加速度、麦克风 RMS 与扬声器回环）。它只验证链路，
不能替代对屏幕、按键、功耗和无线的人工验收。串口命令：`CMD:SENSORS`、
`CMD:MIC`、`CMD:SPKMAX`、`CMD:HWTEST`。

**最近一次实测（2026-12-08，本仓库 `onepage_s3` 构建）**：

- `esptool flash-id`：ESP32-S3 QFN56 rev v0.2，8 MB embedded PSRAM，
  Winbond `ef 4018` 16 MB。
- 烧录：`pio run -e onepage_s3 -t upload`，输出 `Hash of data verified`。
- 启动：`USB_UART_CHIP_RESET` → `SPI_FAST_FLASH_BOOT`，
  `Starting CrossPoint version 1.16.1`，SD 卡、SSD1677、SD 中文字体均正常。
- 内存：内部堆 Free 138,564 B（Min 137,908 B），PSRAM 8,388,608 B
  （Free 8,022,112 B）。
- 传感器：SHT30 19.9 °C / 46 %RH，PCF8563 01:03，MSA311 Z 轴 986 mg。
- 帧缓冲截图：主页 4×3 磁贴、书封与进度、侧键提示均正常渲染。

## 6. 已知边界与未验证项

- **面板具体型号**：代码按 SSD1677 驱动，面板厂牌 / 批次未记录，标记 `UNKNOWN`。
- **Flash 厂商**：真机为 Winbond；Puya 板的 `--no-stub` 流程来自历史记录，
  换板后需重新确认。
- **电池曲线**：电量估算基于 ADC 分压，未做逐批校准。
- **C61 旧板**：`onepage` 环境保留但不在本项目验收范围；不要用 S3 的引脚、
  分区或安全结论套到 C61。该板没有 SHT30 温湿度、PCF8563/DS3231 RTC、
  MSA311 三轴加速度计和 MAX98357A I2S 功放；`lib/hal/BoardFeatures.h` 的
  `BOARD_HAS_*` 在编译期隔离对应驱动、初始化路径和设置项，S3 路径不受影响。
  没有功放也就没有长会话音频的落地播放，因此 `BOARD_HAS_MEETING` 在 C61 为 0：
  AI 中心的「会议助手」卡片与 `MeetingActivity` 都不进入 C61 镜像。
  发布时两个目标分别产出合并镜像：`onepage-s3-firmware-*.bin`（`onepage_s3`）
  与 `onepage-c61-firmware-*.bin`（`onepage`），见 `.github/workflows/release.yml`。
  无 RTC 时万年历使用 Wi-Fi SNTP 得到的系统时间（掉电后需重新联网校时），
  无 SHT30 时隐藏室内温湿度行。
- **真机验收责任**：构建成功 ≠ 硬件已验证。每次改动后仍需人工确认四个方向、
  按键、休眠 / 唤醒、SD 读写与 Wi-Fi。
