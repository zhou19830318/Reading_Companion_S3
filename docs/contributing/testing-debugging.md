# Testing and Debugging

The firmware runs on real hardware, so debugging usually combines local build
checks and on-device logs. Host unit tests cover pure logic (layout helpers,
serialization, progress slots, review formats); everything touching GPIO, SPI,
I2C, audio or Wi-Fi needs the device.

## Local checks

Make sure `clang-format` 21+ is installed and available in `PATH` before running
the formatting step. If needed, see [Getting Started](./getting-started.md).

```sh
./bin/clang-format-fix
pio check --fail-on-defect medium --fail-on-defect high
python3 scripts/sync_web_core.py --check   # shared web CSS/JS drift gate
python3 scripts/build_html.py              # regenerate the inlined web pages
cmake -S test -B build/test -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/test && ctest --test-dir build/test --output-on-failure -j
pio run -e onepage_s3
```

## Flash and monitor

```sh
# Board / flash identification: record this in bug reports
~/.platformio/penv/bin/python -m esptool --chip esp32s3 -p /dev/ttyACM0 flash-id

# Build + flash
~/.platformio/penv/bin/pio run -e onepage_s3 -t upload

# Serial log
~/.platformio/penv/bin/pio device monitor -b 115200
```

If the upload stage fails on a Puya-flash board, flash manually with
`esptool --no-stub` (see the [README](../../README.md#安装固件)).

Optional enhanced monitor:

```sh
python3 -m pip install pyserial colorama matplotlib
python3 scripts/debugging_monitor.py
```

## Boot acceptance (real hardware)

A healthy boot log should show, in order:

1. chip / PSRAM detection and the build version (`CROSSPOINT_VERSION`)
2. SD card mount (no retry loop)
3. display controller init (SSD1677)
4. input / sensor init
5. Wi-Fi state, then the home screen

`src/HardwareSelfTest.cpp` reports sensor and audio links under the `HW` log
tag: SHT30 temperature/humidity, PCF8563 time, MSA311 acceleration, microphone
RMS/peak and the speaker loopback. Use it to confirm a board after assembly or
after touching `lib/hal/`. It does not replace visual checks of the panel, keys,
sleep current or wireless range.

## OnePage serial commands

The main loop reads `CMD:` lines from the debug serial port, which makes the UI
drivable without hands on the buttons (see `src/main.cpp`):

| Command | Effect |
|---------|--------|
| `CMD:SCREENSHOT` | Dumps the whole framebuffer (`SCREENSHOT_START:<len>` … raw bytes … `SCREENSHOT_END`) plus a pointer/CRC line |
| `CMD:KEY back\|ok\|left\|right\|up\|down` | Injects one synthetic press, released on the next `update()` |
| `CMD:GO_VOICE` | Jump straight to the voice assistant screen |
| `CMD:VOICE_TX <text>` | Stands in for the STT step: sends `<text>` as a chat round trip to the relay |
| `CMD:POMODORO [workMin] [breakMin]`, `CMD:POMODORO_STATE` | Drive and inspect the focus timer without the menu |

Notes:

- The framebuffer dump is 800×480 at 1 bit per pixel and needs a 90° rotation to
  look right on a screen-grab viewer.
- `CMD:KEY` deliberately excludes **Power** — that key feeds the sleep and
  screenshot combinations — so a device already in the sleep overlay cannot be
  woken over serial. Recover with a reset instead:
  `~/.platformio/penv/bin/python -m esptool --chip esp32s3 --before default-reset --after hard-reset -p <port> read-mac`.
- `GET /api/settings` is served without cache headers, so a browser can show a
  stale settings list after a write. Append a cache-buster (`?_=<timestamp>`)
  when verifying a change from the UI or a script.
- mDNS is not compiled in; use the IP printed on screen.

## Useful bug report contents

- Firmware version and build environment (`pio run -e onepage_s3`)
- SoC / flash revision from `esptool flash-id` and the exact board revision
- Exact steps to reproduce
- Expected vs actual behavior
- Serial logs from boot through failure
- Whether the issue reproduces after clearing `.crosspoint/` cache on SD card

## Common troubleshooting references

- [Hardware facts and pin map](../hardware.md)
- [User Guide troubleshooting section](../../USER_GUIDE.md#7-问题排查与退出启动循环)
- [Web / network troubleshooting](../troubleshooting.md)
