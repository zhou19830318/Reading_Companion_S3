#include "components/AnswerVoice.h"

#if BOARD_HAS_SPEAKER

#include <CloudConfig.h>
#include <Logging.h>
#include <Memory.h>
#include <WifiIdleManager.h>

#include <cstring>

// Release the wake-word model before the worker task allocates its stack.
extern "C" void wakeWordAudioBegin() __attribute__((weak));
extern "C" void wakeWordAudioEnd() __attribute__((weak));

AnswerVoice::~AnswerVoice() {
  stop();
  if (task_ != nullptr) {
    vTaskDelete(task_);
    task_ = nullptr;
  }
}

const char* AnswerVoice::pickLang(const char* text) {
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p != '\0'; ++p) {
    if (*p >= 0x80) return "zh";
  }
  return "en";
}

void AnswerVoice::start(const char* text, const char* lang, const char* thenText, const char* thenLang) {
  if (text == nullptr || text[0] == '\0') return;
  stop();
  auto copy = makeUniqueNoThrow<char[]>(strlen(text) + 1);
  if (!copy) {
    LOG_ERR("SPK", "OOM: text buffer");
    return;
  }
  strcpy(copy.get(), text);
  text_ = std::move(copy);
  snprintf(lang_, sizeof(lang_), "%s", lang != nullptr ? lang : pickLang(text));
  thenText_.reset();
  if (thenText != nullptr && thenText[0] != '\0') {
    auto then = makeUniqueNoThrow<char[]>(strlen(thenText) + 1);
    if (then) {
      strcpy(then.get(), thenText);
      thenText_ = std::move(then);
      snprintf(thenLang_, sizeof(thenLang_), "%s", thenLang != nullptr ? thenLang : pickLang(thenText));
    }
  }
  if (player_ == nullptr) {
    player_ = makeUniqueNoThrow<VoiceRelay::TtsPlayer>();
    if (!player_) {
      LOG_ERR("SPK", "OOM: TTS player");
      return;
    }
  }
  // Tear down the wake-word model here on the main task, before creating the
  // worker or notifying it. Calling into ESP-SR model teardown from the 6 KB
  // TTS task corrupted the PSRAM heap (CORRUPT HEAP in model_destroy/fbank).
  if (wakeWordAudioBegin != nullptr) wakeWordAudioBegin();
  if (task_ == nullptr) {
    // Internal stack only (PSRAM stacks fault on NVS/flash access during
    // spi_flash cache-disable). 8 KB covers plain ws:// now that the JSON body
    // lives off the stack; wss:// TLS handshake keeps 12 KB.
    CLOUD_CFG.load();
    const bool tls = strncmp(CLOUD_CFG.relayUrl, "wss://", 6) == 0;
    // 6 KB measured: an 8 KB request missed the largest free block by 12 bytes
    // (8180); the TTS worker used ~3.6 KB of its 8 KB stack.
    const uint32_t stackBytes = tls ? 12288 : 6144;
    if (xTaskCreate(&trampoline, "CardTts", stackBytes, this, 1, &task_) != pdPASS) {
      if (wakeWordAudioEnd != nullptr) wakeWordAudioEnd();
      LOG_ERR("SPK", "TTS task create failed (stack=%u)", static_cast<unsigned>(stackBytes));
      task_ = nullptr;
      return;
    }
  }
  if (!held_) {
    WIFI_IDLE.hold();
    held_ = true;
  }
  cancelled_.store(false, std::memory_order_relaxed);
  done_.store(false, std::memory_order_relaxed);
  LOG_INF("SPK", "start (%u bytes, lang=%s)", static_cast<unsigned>(strlen(text)), lang_);
  xTaskNotifyGive(task_);
}

void AnswerVoice::loop() {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (player_ != nullptr && text_ != nullptr) {
      const VoiceRelay::TtsPlayer::Result result = player_->speak(text_.get(), lang_);
      LOG_INF("SPK", "round: %s", VoiceRelay::TtsPlayer::resultName(result));
      if (result == VoiceRelay::TtsPlayer::Result::Ok && thenText_ != nullptr &&
          !cancelled_.load(std::memory_order_relaxed)) {
        const VoiceRelay::TtsPlayer::Result then = player_->speak(thenText_.get(), thenLang_);
        LOG_INF("SPK", "round2: %s", VoiceRelay::TtsPlayer::resultName(then));
      }
    }
    done_.store(true, std::memory_order_relaxed);
  }
}

void AnswerVoice::stop() {
  if (task_ == nullptr || done_.load(std::memory_order_relaxed)) {
    releaseHold();
    return;
  }
  cancelled_.store(true, std::memory_order_relaxed);
  if (player_ != nullptr) player_->stop();
  // speak() can sit in one I2S write (1 s timeout) or a TLS read; 3 s covers
  // those without freezing an exit for the whole stream cap.
  for (int i = 0; i < 300 && !done_.load(std::memory_order_relaxed); ++i) delay(10);
  if (!done_.load(std::memory_order_relaxed)) LOG_ERR("SPK", "stop timeout");
  releaseHold();
}

void AnswerVoice::tick() {
  if (held_ && done_.load(std::memory_order_relaxed)) releaseHold();
}

void AnswerVoice::releaseHold() {
  if (held_) {
    WIFI_IDLE.release();
    held_ = false;
  }
}
#endif  // BOARD_HAS_SPEAKER
