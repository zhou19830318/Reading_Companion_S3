#pragma once

#include <cstddef>
#include <cstdint>

// Local wake-word detection for the OnePage S3 voice agent.
//
// Uses ESP-SR MultiNet with the custom Chinese phrase "小白" (MultiNet pinyin
// "xiao bai") and reads 16 kHz mono PCM from HalMicrophone. A dedicated
// FreeRTOS task drains the I2S ring continuously (a main-loop poll could not
// keep up with real-time audio while the Home pre-indexer was busy). The task
// never touches activities: it only sets a detected flag that the main loop
// consumes and turns into a VoiceActivity launch. All ESP-SR headers stay
// private to the .cpp; non-S3 builds compile a stub.
class WakeWordDetector {
 public:
  // Wake phrase in MultiNet pinyin format (space separated syllables).
  static constexpr const char* kWakePinyin = "xiao bai";
  // Long form is registered as a second phrase id: repeating the wake word is
  // the more reliable utterance for a 2-syllable phrase.
  static constexpr const char* kWakePinyinLong = "xiao bai xiao bai";

  static WakeWordDetector& getInstance();

  // Load the MultiNet model from the "model" partition, register the wake
  // phrases and start the detection task. Idempotent; returns false on non-S3
  // or when the partition/model is missing.
  bool begin();
  // Stop the task, release the model, command list and microphone.
  void end();
  bool isReady() const;

  // Pause the detection task and wait until it has released the microphone.
  // Must be called on the main loop before Recorder / MeetingActivity starts
  // a capture (both use the same I2S channel). Idempotent; safe if not started.
  void suspend();
  // Let the task listen again. Idempotent.
  void resume();
  bool isSuspended() const;

  // Audio output (relay TTS / read-aloud) needs the internal RAM the model
  // holds, and the main loop must not re-arm the detector while it plays.
  // setAudioBusy(true) suspends the task and releases the model.
  void setAudioBusy(bool busy);
  bool isAudioBusy() const { return audioBusy_; }

  // True once after the task recognized the wake phrase. The main loop calls
  // this and then opens the voice screen with an armed capture.
  bool takeDetected();

  // Debug/test path: feed 16 kHz mono int16 PCM into the detector instead of
  // the microphone. The ring lives in PSRAM and is only allocated while an
  // injection session is active. Used by CMD:WAKE_FEED* to verify MultiNet
  // recognition without a speaker.
  bool injectBegin(size_t maxSamples);
  bool injectPcm(const int16_t* samples, size_t count);
  void injectEnd();

  // Size in samples of one MultiNet input chunk (0 when not ready).
  size_t chunkSamples() const;
  uint32_t chunksProcessed() const;

 private:
  WakeWordDetector() = default;
  WakeWordDetector(const WakeWordDetector&) = delete;
  WakeWordDetector& operator=(const WakeWordDetector&) = delete;

  static WakeWordDetector instance;
  static void taskTrampoline(void* ctx);

  bool ready_ = false;
  volatile bool running_ = false;
  volatile bool pauseRequested_ = false;
  volatile bool audioBusy_ = false;
  volatile bool detected_ = false;
  volatile uint32_t chunksProcessed_ = 0;
  void* taskHandle_ = nullptr;
  void* pauseAck_ = nullptr;

  // Opaque pointers so this header does not pull ESP-SR/IDF headers into the
  // C61 or host builds. Owned by the .cpp under ONEPAGE_S3.
  void* models_ = nullptr;
  void* iface_ = nullptr;
  void* modelData_ = nullptr;
  int16_t* pcm_ = nullptr;
  size_t chunkSamples_ = 0;

  int16_t* injectRing_ = nullptr;
  size_t injectCap_ = 0;
  volatile size_t injectHead_ = 0;
  volatile size_t injectTail_ = 0;
  volatile bool injectMode_ = false;

  void taskLoop();
  void processChunk();
};

#define WAKE_WORD WakeWordDetector::getInstance()
