#pragma once

// Per-board peripheral inventory.
//
// OnePage V3.1 (ESP32-S3R8) carries the full sensor/audio set: SHT30
// temperature/humidity (I2C 0x44), PCF8563 RTC (I2C 0x51), MAX98357A I2S
// speaker (AUDIO_EN/BCLK/LRCLK/DIN) and MSA311 accelerometer (I2C).
//
// The early ESP32-C61 board (docs/hardware.md) has none of them: its pin map
// defines no I2C bus, no I2S pins/amp switch and no motion sensor. Probing
// those buses there is not merely useless — Wire is never initialised on that
// board, and touching an unclocked I2C bus hangs the CPU.
//
// These switches compile the drivers (and, where it matters, their call sites)
// out of the C61 image. The S3 feature set is the reference, so ONEPAGE_S3
// resolves to exactly the code it had before this header existed. The legacy
// X3/X4 default environment keeps its DS3231 RTC and QMI8658 gyro paths.
#if defined(ONEPAGE_C61)

#define BOARD_HAS_ENV_SENSOR 0
#define BOARD_HAS_RTC 0
#define BOARD_HAS_SPEAKER 0
#define BOARD_HAS_ACCEL 0
#define BOARD_HAS_TILT_GYRO 0

#elif defined(ONEPAGE_S3)

#define BOARD_HAS_ENV_SENSOR 1
#define BOARD_HAS_RTC 1
#define BOARD_HAS_SPEAKER 1
#define BOARD_HAS_ACCEL 1
#define BOARD_HAS_TILT_GYRO 1

#else  // legacy X3/X4 (ESP32-C3 default environment)

#define BOARD_HAS_ENV_SENSOR 0
#define BOARD_HAS_RTC 1  // DS3231, probed at runtime via deviceIsX3()
#define BOARD_HAS_SPEAKER 0
#define BOARD_HAS_ACCEL 0  // X3 uses the QMI8658 gyro instead of the MSA311
#define BOARD_HAS_TILT_GYRO 1

#endif

// True when the board can answer tilt gestures at all (gyro or accelerometer).
#if BOARD_HAS_ACCEL || BOARD_HAS_TILT_GYRO
#define BOARD_HAS_TILT 1
#else
#define BOARD_HAS_TILT 0
#endif

// The meeting assistant (AI hub third card) is a long-session audio feature: it
// captures for up to two hours and reviews the transcript afterwards. Only the
// OnePage V3.1 audio set (PDM mic + MAX98357A speaker) ships it; the C61 board
// has no amplifier, so its AI hub offers chat and image generation only.
#if BOARD_HAS_SPEAKER
#define BOARD_HAS_MEETING 1
#else
#define BOARD_HAS_MEETING 0
#endif
