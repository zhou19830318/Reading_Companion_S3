#include "WakeWordDetector.h"

#include <Logging.h>

#if defined(ONEPAGE_S3)

#include <Arduino.h>
#include <HalMicrophone.h>
#include <Memory.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <cmath>

extern "C" {
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "model_path.h"
}

WakeWordDetector WakeWordDetector::instance;
WakeWordDetector& WakeWordDetector::getInstance() { return instance; }

// Weak hook called by Voice::Recorder::begin() before it touches the I2S
// channel. Defined here so lib/voice stays free of a src/ dependency.
extern "C" void wakeWordSuspendForCapture() { WakeWordDetector::getInstance().suspend(); }

// Weak hooks called by VoiceRelay::TtsPlayer around a spoken stream: release
// the model memory for the TTS task and keep the main loop from re-arming the
// detector until playback ends.
extern "C" void wakeWordAudioBegin() { WakeWordDetector::getInstance().setAudioBusy(true); }
extern "C" void wakeWordAudioEnd() { WakeWordDetector::getInstance().setAudioBusy(false); }

namespace {
srmodel_list_t* asModels(void* p) { return static_cast<srmodel_list_t*>(p); }
esp_mn_iface_t* asIface(void* p) { return static_cast<esp_mn_iface_t*>(p); }
model_iface_data_t* asData(void* p) { return static_cast<model_iface_data_t*>(p); }

constexpr uint32_t kTaskStackBytes = 4096;
constexpr size_t kChunkSamplesMax = 2048;

int16_t rmsOf(const int16_t* samples, size_t count) {
  int64_t sum = 0;
  for (size_t i = 0; i < count; i++) {
    const int32_t s = samples[i];
    sum += static_cast<int64_t>(s) * s;
  }
  return count > 0 ? static_cast<int16_t>(sqrtf(static_cast<float>(sum) / static_cast<float>(count))) : 0;
}
}  // namespace

bool WakeWordDetector::isReady() const { return ready_; }
size_t WakeWordDetector::chunkSamples() const { return chunkSamples_; }
uint32_t WakeWordDetector::chunksProcessed() const { return chunksProcessed_; }
bool WakeWordDetector::isSuspended() const { return pauseRequested_; }

bool WakeWordDetector::begin() {
  if (ready_) return true;

  srmodel_list_t* models = esp_srmodel_init("model");
  if (models == nullptr || models->num <= 0) {
    LOG_ERR("WAKE", "no ESP-SR models on 'model' partition (flash srmodels.bin)");
    return false;
  }
  models_ = models;

  char* modelName = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_CHINESE);
  if (modelName == nullptr) {
    LOG_ERR("WAKE", "no Chinese MultiNet model found (%d models in partition)", models->num);
    end();
    return false;
  }
  LOG_INF("WAKE", "MultiNet model: %s", modelName);

  esp_mn_iface_t* iface = esp_mn_handle_from_name(modelName);
  if (iface == nullptr) {
    LOG_ERR("WAKE", "esp_mn_handle_from_name failed for %s", modelName);
    end();
    return false;
  }
  model_iface_data_t* data = iface->create(modelName, 6000);
  if (data == nullptr) {
    LOG_ERR("WAKE", "MultiNet create failed");
    end();
    return false;
  }
  iface_ = iface;
  modelData_ = data;

  iface->set_det_threshold(data, 0.5f);
  esp_mn_commands_alloc(iface, data);
  esp_mn_commands_clear();

  const esp_err_t addShort = esp_mn_commands_add(1, kWakePinyin);
  const esp_err_t addLong = esp_mn_commands_add(2, kWakePinyinLong);
  LOG_INF("WAKE", "cmd add '%s'=%d, '%s'=%d", kWakePinyin, static_cast<int>(addShort), kWakePinyinLong,
          static_cast<int>(addLong));

  esp_mn_error_t* errors = esp_mn_commands_update();
  if (errors != nullptr && errors->num > 0) {
    for (int i = 0; i < errors->num; i++) {
      const char* bad =
          errors->phrases != nullptr && errors->phrases[i] != nullptr && errors->phrases[i]->string != nullptr
              ? errors->phrases[i]->string
              : "?";
      LOG_ERR("WAKE", "MultiNet rejected command: %s", bad);
    }
  }

  const int chunk = iface->get_samp_chunksize(data);
  const int rate = iface->get_samp_rate(data);
  if (chunk <= 0 || rate != 16000 || static_cast<size_t>(chunk) > kChunkSamplesMax) {
    LOG_ERR("WAKE", "unexpected MultiNet audio format: chunk=%d rate=%d", chunk, rate);
    end();
    return false;
  }

  auto pcm = makeUniqueNoThrow<int16_t[]>(static_cast<size_t>(chunk));
  if (!pcm) {
    LOG_ERR("WAKE", "OOM: wake PCM chunk (%d samples)", chunk);
    end();
    return false;
  }
  pcm_ = pcm.release();
  chunkSamples_ = static_cast<size_t>(chunk);
  chunksProcessed_ = 0;
  detected_ = false;
  pauseRequested_ = false;

  pauseAck_ = xSemaphoreCreateBinary();
  if (pauseAck_ == nullptr) {
    LOG_ERR("WAKE", "OOM: pause semaphore");
    end();
    return false;
  }
  running_ = true;
  ready_ = true;
  // Priority above the Arduino loop/render tasks: each 4 ms DMA block must be
  // drained promptly or the 2x128-frame ring overruns and the stream runs slow.
  TaskHandle_t handle = nullptr;
  if (xTaskCreate(&WakeWordDetector::taskTrampoline, "WakeWord", kTaskStackBytes, this, 2, &handle) != pdPASS) {
    LOG_ERR("WAKE", "failed to create wake task");
    running_ = false;
    ready_ = false;
    end();
    return false;
  }
  taskHandle_ = handle;

  LOG_INF("WAKE", "ready: phrase=\"%s\" (%s), threshold=0.50, chunk=%u samples, rate=%d", "小白", kWakePinyin,
          static_cast<unsigned>(chunkSamples_), rate);
  return true;
}

void WakeWordDetector::end() {
  // Idempotent: callers (wake trigger, TTS/audio busy hooks, main-loop screen
  // gating) may stop an already-stopped detector. Without this guard a second
  // call logs "detector stopped" and re-enters MultiNet teardown.
  if (!ready_ && models_ == nullptr && iface_ == nullptr && modelData_ == nullptr && pcm_ == nullptr &&
      taskHandle_ == nullptr && pauseAck_ == nullptr && injectRing_ == nullptr) {
    return;
  }
  running_ = false;
  pauseRequested_ = false;
  if (pauseAck_ != nullptr) xSemaphoreGive(static_cast<SemaphoreHandle_t>(pauseAck_));
  if (taskHandle_ != nullptr) {
    // Give the task time to leave MIC.read (bounded by its 200 ms timeout).
    for (int i = 0; i < 50 && taskHandle_ != nullptr; i++) vTaskDelay(pdMS_TO_TICKS(10));
    if (taskHandle_ != nullptr) {
      vTaskDelete(static_cast<TaskHandle_t>(taskHandle_));
      taskHandle_ = nullptr;
    }
  }
  if (MIC.isActive()) MIC.end();
  if (pauseAck_ != nullptr) {
    vSemaphoreDelete(static_cast<SemaphoreHandle_t>(pauseAck_));
    pauseAck_ = nullptr;
  }
  if (iface_ != nullptr && modelData_ != nullptr) {
    asIface(iface_)->destroy(asData(modelData_));
  }
  // MultiNet's iface->destroy() -> model_destroy() already frees the command
  // list via esp_mn_commands_free(); calling it again here hit an empty root
  // and logged "MN_COMMAND: esp_mn_commands_clear(69): The mn commands is not
  // initialized" on every teardown.
  modelData_ = nullptr;
  iface_ = nullptr;
  if (models_ != nullptr) {
    esp_srmodel_deinit(asModels(models_));
    models_ = nullptr;
  }
  injectMode_ = false;
  if (injectRing_ != nullptr) {
    heap_caps_free(injectRing_);
    injectRing_ = nullptr;
  }
  injectCap_ = 0;
  injectHead_ = 0;
  injectTail_ = 0;
  delete[] pcm_;
  pcm_ = nullptr;
  chunkSamples_ = 0;
  ready_ = false;
  LOG_INF("WAKE", "detector stopped");
}

void WakeWordDetector::suspend() {
  if (!ready_ || taskHandle_ == nullptr) return;
  if (pauseRequested_) return;
  pauseRequested_ = true;
  // Drain any stale acknowledge so the wait below matches this request.
  SemaphoreHandle_t ack = static_cast<SemaphoreHandle_t>(pauseAck_);
  if (ack != nullptr) {
    xSemaphoreTake(ack, 0);
    if (xSemaphoreTake(ack, pdMS_TO_TICKS(500)) != pdTRUE) {
      LOG_ERR("WAKE", "suspend ack timeout (task may still own I2S)");
    }
  }
}

void WakeWordDetector::resume() {
  if (!ready_) return;
  pauseRequested_ = false;
}

void WakeWordDetector::setAudioBusy(const bool busy) {
  if (busy) {
    // Idempotent: VoiceActivity arms the hook before creating the TTS task and
    // TtsPlayer arms it again for the stream; only the first should tear down.
    if (audioBusy_) return;
    audioBusy_ = true;
    suspend();
    end();
    return;
  }
  audioBusy_ = false;
}

bool WakeWordDetector::takeDetected() {
  if (!detected_) return false;
  detected_ = false;
  return true;
}

bool WakeWordDetector::injectBegin(size_t maxSamples) {
  if (!ready_ || maxSamples == 0) return false;
  if (injectRing_ != nullptr) {
    heap_caps_free(injectRing_);
    injectRing_ = nullptr;
  }
  injectRing_ =
      static_cast<int16_t*>(heap_caps_malloc(maxSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (injectRing_ == nullptr) {
    LOG_ERR("WAKE", "inject ring alloc failed (%u bytes)", static_cast<unsigned>(maxSamples * sizeof(int16_t)));
    return false;
  }
  injectCap_ = maxSamples;
  injectHead_ = 0;
  injectTail_ = 0;
  injectMode_ = true;
  LOG_INF("WAKE", "inject begin: %u samples", static_cast<unsigned>(maxSamples));
  return true;
}

bool WakeWordDetector::injectPcm(const int16_t* samples, size_t count) {
  if (!injectMode_ || injectRing_ == nullptr || samples == nullptr) return false;
  for (size_t i = 0; i < count; i++) {
    if (injectHead_ - injectTail_ >= injectCap_) return false;
    injectRing_[injectHead_ % injectCap_] = samples[i];
    injectHead_ = injectHead_ + 1;
  }
  return true;
}

void WakeWordDetector::injectEnd() {
  injectMode_ = false;
  if (injectRing_ != nullptr) {
    heap_caps_free(injectRing_);
    injectRing_ = nullptr;
  }
  injectCap_ = 0;
  injectHead_ = 0;
  injectTail_ = 0;
  LOG_INF("WAKE", "inject end");
}

void WakeWordDetector::taskTrampoline(void* ctx) { static_cast<WakeWordDetector*>(ctx)->taskLoop(); }

void WakeWordDetector::processChunk() {
  esp_mn_iface_t* iface = asIface(iface_);
  model_iface_data_t* data = asData(modelData_);
  chunksProcessed_ = chunksProcessed_ + 1;
  const esp_mn_state_t state = iface->detect(data, pcm_);
  if (state == ESP_MN_STATE_DETECTED) {
    esp_mn_results_t* result = iface->get_results(data);
    if (result != nullptr && result->num > 0) {
      LOG_INF("WAKE", "*** detected command_id=%d prob=%.3f text=%s ***", result->command_id[0], result->prob[0],
              result->string);
    } else {
      LOG_INF("WAKE", "*** detected (no result payload) ***");
    }
    iface->clean(data);
    detected_ = true;
  } else if (state == ESP_MN_STATE_TIMEOUT) {
    iface->clean(data);
  }
}

void WakeWordDetector::taskLoop() {
  uint32_t lastDiagMs = 0;
  int16_t peakRms = 0;
  bool micOwned = false;

  while (running_) {
    if (pauseRequested_) {
      // Release the I2S channel before acknowledging: Recorder/Meeting can
      // start their own MIC.begin() as soon as this returns.
      if (micOwned || MIC.isActive()) {
        MIC.end();
        micOwned = false;
      }
      SemaphoreHandle_t ack = static_cast<SemaphoreHandle_t>(pauseAck_);
      if (ack != nullptr) xSemaphoreGive(ack);
      while (running_ && pauseRequested_) vTaskDelay(pdMS_TO_TICKS(10));
      lastDiagMs = 0;
      peakRms = 0;
      continue;
    }

    if (injectMode_) {
      if (micOwned || MIC.isActive()) {
        MIC.end();
        micOwned = false;
      }
      if (injectRing_ != nullptr && (injectHead_ - injectTail_) >= chunkSamples_) {
        for (size_t i = 0; i < chunkSamples_; i++) {
          pcm_[i] = injectRing_[(injectTail_ + i) % injectCap_];
        }
        injectTail_ = injectTail_ + chunkSamples_;
        processChunk();
      } else {
        vTaskDelay(pdMS_TO_TICKS(5));
      }
      continue;
    }

    if (!micOwned) {
      if (!MIC.begin()) {
        LOG_ERR("WAKE", "microphone start failed");
        vTaskDelay(pdMS_TO_TICKS(200));
        continue;
      }
      micOwned = true;
    }

    size_t got = 0;
    if (!MIC.read(pcm_, chunkSamples_, got)) {
      LOG_ERR("WAKE", "microphone read failed");
      MIC.end();
      micOwned = false;
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if (got < chunkSamples_) continue;

    const uint32_t nowMs = millis();
    const int16_t rms = rmsOf(pcm_, chunkSamples_);
    if (rms > peakRms) peakRms = rms;
    if (lastDiagMs == 0 || nowMs - lastDiagMs >= 5000) {
      lastDiagMs = nowMs;
      LOG_INF("WAKE", "listening: chunks=%lu rms=%d peak=%d", static_cast<unsigned long>(chunksProcessed_), rms,
              peakRms);
      peakRms = 0;
    }

    processChunk();
  }

  if (micOwned || MIC.isActive()) MIC.end();
  taskHandle_ = nullptr;
  vTaskDelete(nullptr);
}

#else  // !ONEPAGE_S3

WakeWordDetector WakeWordDetector::instance;
WakeWordDetector& WakeWordDetector::getInstance() { return instance; }

bool WakeWordDetector::begin() {
  LOG_INF("WAKE", "local wake word is only available on OnePage S3");
  return false;
}
void WakeWordDetector::end() {}
bool WakeWordDetector::isReady() const { return false; }
void WakeWordDetector::suspend() {}
void WakeWordDetector::resume() {}
bool WakeWordDetector::isSuspended() const { return false; }
void WakeWordDetector::setAudioBusy(bool) {}
bool WakeWordDetector::takeDetected() { return false; }
bool WakeWordDetector::injectBegin(size_t) { return false; }
bool WakeWordDetector::injectPcm(const int16_t*, size_t) { return false; }
void WakeWordDetector::injectEnd() {}
size_t WakeWordDetector::chunkSamples() const { return 0; }
uint32_t WakeWordDetector::chunksProcessed() const { return 0; }

#endif  // ONEPAGE_S3
