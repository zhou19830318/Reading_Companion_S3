#pragma once

// Startup sound: the 5.6 s clip in docs/boot_sound/boot_sound.wav, embedded as
// 16 kHz mono PCM by scripts/gen_boot_sound.py. Follows the existing prompt-
// sound switch (SETTINGS.soundFeedback, off by default) and SETTINGS.volume.
//
// Playback runs in its own 4 KB task so the boot animation's first frame is not
// delayed. A deep-sleep resume never goes through BootActivity, so the sound is
// cold-boot only.
namespace BootChime {

// Starts the sound when prompt sounds are enabled and the volume is non-zero.
// Safe to call when audio hardware is absent (the S3-only amp reports failure
// and the task exits).
void startIfEnabled();

// Requests a stop and waits up to 300 ms for the task to unwind. The task is
// never vTaskDelete()d: it may be blocked in i2s_channel_write(), and killing it
// there leaves the I2S write lock half-released, which hangs the next audio user.
void stop();

}  // namespace BootChime
