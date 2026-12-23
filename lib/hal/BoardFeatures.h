#pragma once

// Per-board peripheral inventory.
//
// OnePage V3.1 (ESP32-S3R8) carries the full sensor/audio set: SHT30
// temperature/humidity (I2C 0x44), PCF8563 RTC (I2C 0x51), MAX98357A I2S
// speaker (AUDIO_EN/BCLK/LRCLK/DIN), MSA311 accelerometer (I2C) and the PDM
// microphone.
//
// The ESP32-C61 board (docs/hardware.md) has the PDM microphone, Wi-Fi and
// Bluetooth, but no SHT30, no RTC, no I2S amplifier/speaker and no motion
// sensor. Probing the missing I2C buses there is not merely useless — Wire is
// never initialised on that board, and touching an unclocked I2C bus hangs the
// CPU.
//
// These switches compile the unavailable drivers (and, where it matters, their
// call sites) out of the C61 image. The S3 feature set is the reference, so
// ONEPAGE_S3 resolves to exactly the code it had before this header existed.
// The legacy X3/X4 default environment keeps its DS3231 RTC and QMI8658 gyro
// paths.
#if defined(ONEPAGE_C61)

#define BOARD_HAS_ENV_SENSOR 0
#define BOARD_HAS_RTC 0
#define BOARD_HAS_SPEAKER 0
#define BOARD_HAS_ACCEL 0
#define BOARD_HAS_TILT_GYRO 0
#define BOARD_HAS_MIC 1
// C61 has no backup RTC; wall-clock time comes from the SNTP-seeded system
// clock (RAM-only, re-synced after each boot once Wi-Fi is up).
#define BOARD_HAS_TIME_SOURCE 1

#elif defined(ONEPAGE_S3)

#define BOARD_HAS_ENV_SENSOR 1
#define BOARD_HAS_RTC 1
#define BOARD_HAS_SPEAKER 1
#define BOARD_HAS_ACCEL 1
#define BOARD_HAS_TILT_GYRO 1
#define BOARD_HAS_MIC 1
#define BOARD_HAS_TIME_SOURCE 1

#else  // legacy X3/X4 (ESP32-C3 default environment)

#define BOARD_HAS_ENV_SENSOR 0
#define BOARD_HAS_RTC 1  // DS3231, probed at runtime via deviceIsX3()
#define BOARD_HAS_SPEAKER 0
#define BOARD_HAS_ACCEL 0  // X3 uses the QMI8658 gyro instead of the MSA311
#define BOARD_HAS_TILT_GYRO 1
#define BOARD_HAS_MIC 0
#define BOARD_HAS_TIME_SOURCE 1

#endif

// True when the board can answer tilt gestures at all (gyro or accelerometer).
#if BOARD_HAS_ACCEL || BOARD_HAS_TILT_GYRO
#define BOARD_HAS_TILT 1
#else
#define BOARD_HAS_TILT 0
#endif
