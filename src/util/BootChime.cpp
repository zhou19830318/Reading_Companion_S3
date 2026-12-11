#include "BootChime.h"

#include <BoardFeatures.h>

#if BOARD_HAS_SPEAKER

#include <HalAudio.h>
#include <HalPowerManager.h>
#include <Logging.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "BootSoundData.h"
#include "CrossPointSettings.h"

namespace {

constexpr size_t kChunk = 256;  // 16 ms at 16 kHz
// writePcm() and the I2S/logging call chain need more than 2 KB on the S3; 4 KB
// keeps a full KB of margin and only lives for the 5.6 s sound.
constexpr uint32_t kTaskStackBytes = 4096;

std::atomic<bool> stopRequested{false};
std::atomic<bool> running{false};
TaskHandle_t taskHandle = nullptr;
SemaphoreHandle_t doneSemaphore = nullptr;

// Static rather than a local: the project limits locals to 256 B per frame and
// only this one task ever touches it.
int16_t chunk[kChunk];

void taskMain(void*) {
  // Full speed before touching I2S: with the CPU parked at LOW_POWER_FREQ the
  // channel never enables (see UiSound.cpp for the bench measurement).
  HalPowerManager::Lock powerLock;

  const int32_t volume = SETTINGS.volume;
  if (volume > 0 && AUDIO.begin() && AUDIO.setSampleRate(kBootSoundSampleRate)) {
    AUDIO.setEnabled(true);
    delay(2);  // MAX98357A ground-switch / bias settle

    size_t pos = 0;
    while (pos < kBootSoundSamples && !stopRequested.load(std::memory_order_relaxed)) {
      const size_t n = (kBootSoundSamples - pos) < kChunk ? (kBootSoundSamples - pos) : kChunk;
      for (size_t i = 0; i < n; ++i) {
        chunk[i] = static_cast<int16_t>(static_cast<int32_t>(kBootSoundPcm[pos + i]) * volume / 100);
      }
      if (!AUDIO.writePcm(chunk, n)) {
        LOG_ERR("CHM", "boot sound write failed at sample %u", static_cast<unsigned>(pos));
        break;
      }
      pos += n;
    }

    // Let the ring empty before the amp is switched off, or the tail is cut.
    AUDIO.drain(40);
    AUDIO.setEnabled(false);
    // Do not leak a non-default clock into UI tones or TTS after the boot.
    AUDIO.setSampleRate(HalAudio::DEFAULT_SAMPLE_RATE);
  }
  LOG_INF("CHM", "boot sound end, stack high-water %u B",
          static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));

  running.store(false, std::memory_order_relaxed);
  taskHandle = nullptr;
  auto sem = static_cast<SemaphoreHandle_t>(doneSemaphore);
  if (sem != nullptr) {
    xSemaphoreGive(sem);
  }
  vTaskDelete(nullptr);
}

}  // namespace

namespace BootChime {

void stop() {
  if (!running.load(std::memory_order_relaxed)) {
    return;
  }
  stopRequested.store(true, std::memory_order_relaxed);
  if (taskHandle == nullptr) {
    return;
  }
  auto sem = static_cast<SemaphoreHandle_t>(doneSemaphore);
  if (sem != nullptr) {
    xSemaphoreTake(sem, pdMS_TO_TICKS(300));
  }
}

void startIfEnabled() {
  if (!SETTINGS.soundFeedback || SETTINGS.volume == 0) {
    return;
  }
  // Never stack two sounds (a repeated boot animation must not double the task).
  stop();
  if (doneSemaphore == nullptr) {
    doneSemaphore = xSemaphoreCreateBinary();
    if (doneSemaphore == nullptr) {
      LOG_ERR("CHM", "OOM: done semaphore");
      return;
    }
  }
  xSemaphoreTake(static_cast<SemaphoreHandle_t>(doneSemaphore), 0);

  stopRequested.store(false, std::memory_order_relaxed);
  running.store(true, std::memory_order_relaxed);
  if (xTaskCreate(taskMain, "chime", kTaskStackBytes, nullptr, 1, &taskHandle) != pdPASS) {
    running.store(false, std::memory_order_relaxed);
    taskHandle = nullptr;
    LOG_ERR("CHM", "task create failed");
    return;
  }
  LOG_INF("CHM", "boot sound started (volume %u)", static_cast<unsigned>(SETTINGS.volume));
}

}  // namespace BootChime

#else  // !BOARD_HAS_SPEAKER (C61: no I2S amplifier)

namespace BootChime {

void stop() {}
void startIfEnabled() {}

}  // namespace BootChime

#endif  // BOARD_HAS_SPEAKER
