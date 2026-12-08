# OnePage SDK — Arduino/PlatformIO board support (ESP32-C61 / ESP32-S3R8)

Board-support package (BSP) for the self-designed **OnePage** e-reader:
display, input, battery and SD-card drivers.

This copy is **vendored in the firmware tree** (`open-onepage-sdk/`) and wired in
through the `symlink://` entries in `platformio.ini` — it is not a git submodule
for this project, and a clone needs no `git submodule update`. The firmware only
uses the four libraries below; board-specific pin maps live in the firmware HAL
([`lib/hal/HalGPIO.h`](../lib/hal/HalGPIO.h)) and are documented in
[`docs/hardware.md`](../docs/hardware.md).

> **Based on the [OpenX4 E-Paper Community SDK](https://github.com/open-x4-epaper/community-sdk)**
> (MIT). Drivers are reworked for the OnePage hardware (Arduino framework).

## Contents

```text
open-onepage-sdk/
├── libs/
│   ├── hardware/
│   │   ├── BatteryMonitor/     battery voltage / charge state
│   │   ├── InputManager/       4-key front ADC ladder + side keys + power
│   │   └── SDCardManager/      SD card over SPI
│   └── display/
│       └── EInkDisplay/        SSD1677 e-paper driver (800×480)
└── tools/
```

Each lib is self-contained and PlatformIO-friendly (`library.json`).

## Targets

| Target | Board definition | Status |
|---|---|---|
| ESP32-S3R8 | `boards/onepage-s3.json` | default / release (`onepage_s3`) |
| ESP32-C61 | `boards/onepage-c61.json` | legacy (`onepage`); not a release target |

`InputManager` keeps both pin maps behind `ONEPAGE_S3` / `ONEPAGE_C61`.
`EInkDisplay` drives the same SSD1677 panel on both boards; the C61 shares the
EPD SPI bus with the SD card, while the S3 uses a separate HSPI bus for SD.

## Using it from another PlatformIO project

```ini
lib_deps =
  BatteryMonitor=symlink://open-onepage-sdk/libs/hardware/BatteryMonitor
  InputManager=symlink://open-onepage-sdk/libs/hardware/InputManager
  EInkDisplay=symlink://open-onepage-sdk/libs/display/EInkDisplay
  SDCardManager=symlink://open-onepage-sdk/libs/hardware/SDCardManager
```

## License

MIT — see [LICENSE](./LICENSE). Preserves the OpenX4 community-sdk copyright plus
the OnePage port.
