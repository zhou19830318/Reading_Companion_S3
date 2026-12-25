#include "MeetingActivity.h"

#include <CloudConfig.h>
#include <GfxRenderer.h>
#include <HalMicrophone.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <WifiIdleManager.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

#include "MappedInputManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "wakeword/WakeWordDetector.h"

MeetingActivity::MeetingActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("Meeting", renderer, mappedInput) {}

MeetingActivity::~MeetingActivity() = default;

MeetingActivity* MeetingActivity::activeInstance_ = nullptr;

bool MeetingActivity::injectAudioBegin() {
  if (activeInstance_ == nullptr) return false;
  MeetingActivity& self = *activeInstance_;
  if (self.state_ != State::Recording || self.externalAudio_ || !self.relay_) return false;
  // The upload replaces the microphone: stop the capture task before MIC.end()
  // so it cannot read a torn-down I2S channel.
  self.stopCaptureTask();
  self.releaseCaptureBuffers();
  self.externalAudio_ = true;
  LOG_INF("MTG", "external PCM capture armed");
  return true;
}

size_t MeetingActivity::injectAudioChunk(const int16_t* pcm, size_t samples) {
  if (activeInstance_ == nullptr || pcm == nullptr) return 0;
  MeetingActivity& self = *activeInstance_;
  if (self.state_ != State::Recording || !self.externalAudio_ || !self.relay_) return 0;
  if (!self.relay_->sendAudio(reinterpret_cast<const uint8_t*>(pcm), samples * sizeof(int16_t))) return 0;
  return samples;
}

bool MeetingActivity::injectAudioEnd() {
  if (activeInstance_ == nullptr) return false;
  MeetingActivity& self = *activeInstance_;
  if (self.state_ != State::Recording || !self.externalAudio_) return false;
  self.externalAudio_ = false;
  LOG_INF("MTG", "external PCM capture done");
  self.stopCapture();
  return true;
}

void MeetingActivity::onEnter() {
  Activity::onEnter();
  activeInstance_ = this;
  state_ = State::Idle;
  page_ = 0;
  transcript_.clear();
  summary_.clear();
  minuteMarks_.clear();
  lines_.clear();
  lastMarkSize_ = 0;
  lastMarkMinute_ = 0;
  wifiHeld_ = false;
  requestUpdate();
}

void MeetingActivity::onExit() {
  stopCaptureTask();
  releaseCaptureBuffers();
  if (relay_) {
    relay_->close();
    relay_.reset();
  }
  externalAudio_ = false;
  if (activeInstance_ == this) activeInstance_ = nullptr;
  releaseRadio();
  Activity::onExit();
}

void MeetingActivity::holdRadio() {
  if (wifiHeld_) return;
  // Real-time audio cannot survive modem sleep: the radio parks between DTIM
  // windows, and a blocking sendBIN then stretches one 40 ms frame to ~1 s
  // (measured on the V3.1 board). Keep the radio awake for the session, the
  // same way the WeRead and markets workers do, and hold the idle timer so it
  // is not powered down mid-meeting.
  WIFI_IDLE.arm();
  WIFI_IDLE.hold();
  WiFi.setSleep(false);
  wifiHeld_ = true;
  LOG_INF("MTG", "wifi awake (sleep=%d)", static_cast<int>(WiFi.getSleep()));
}

void MeetingActivity::releaseRadio() {
  if (!wifiHeld_) return;
  WiFi.setSleep(true);
  WIFI_IDLE.release();
  wifiHeld_ = false;
  LOG_INF("MTG", "wifi released (sleep=%d)", static_cast<int>(WiFi.getSleep()));
}

namespace {
bool asciiWordChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
}  // namespace

void MeetingActivity::appendTranscript(const char* text) {
  if (text == nullptr || text[0] == '\0' || transcript_.size() >= TRANSCRIPT_CAP) return;
  size_t room = TRANSCRIPT_CAP - transcript_.size();
  const size_t len = strnlen(text, room);
  if (len == 0) return;
  // Each sentence is its own asr.final; separate English words without
  // inserting spaces into Chinese text.
  if (!transcript_.empty() && room > 1 && asciiWordChar(transcript_.back()) && asciiWordChar(text[0])) {
    transcript_.push_back(' ');
    --room;
  }
  transcript_.append(text, std::min(len, room));
}

void MeetingActivity::appendSummary(const char* text) {
  if (text == nullptr || text[0] == '\0' || summary_.size() >= SUMMARY_CAP) return;
  summary_.append(text, strnlen(text, SUMMARY_CAP - summary_.size()));
}

void MeetingActivity::onRelayEvent(void* ctx, const VoiceRelay::Event& event) {
  // This runs on the activity task (Client::poll -> WebSocketsClient::loop),
  // so accumulating text here is safe; calling back into the client or
  // rendering from inside its dispatch is not. Copy every event as it arrives:
  // the client keeps only the last one, and one poll can dispatch several
  // asr.final / llm.delta frames.
  auto* self = static_cast<MeetingActivity*>(ctx);
  switch (event.type) {
    case VoiceRelay::EventType::AsrFinal:
      self->appendTranscript(event.text);
      break;
    case VoiceRelay::EventType::LlmDelta:
      self->appendSummary(event.text);
      break;
    case VoiceRelay::EventType::LlmFinal:
      if (self->summary_.empty()) self->appendSummary(event.text);
      break;
    default:
      break;
  }
  self->relayDirty_ = true;
}

bool MeetingActivity::hasRelayConfig() const {
  return SETTINGS.voiceRelayEnabled != 0 && CLOUD_CFG.relayUrl[0] != '\0' && CLOUD_CFG.relayToken[0] != '\0' &&
         CLOUD_CFG.relayDeviceId[0] != '\0';
}

void MeetingActivity::showError() {
  LOG_ERR("MTG", "meeting assistant failed");
  stopCaptureTask();
  releaseCaptureBuffers();
  if (relay_) {
    relay_->close();
    relay_.reset();
  }
  releaseRadio();
  emptyResult_ = false;
  state_ = State::Error;
  requestUpdate();
}

void MeetingActivity::showEmpty() {
  // Silence is not a relay failure: keep the retry screen but say what happened.
  LOG_INF("MTG", "no speech captured");
  stopCaptureTask();
  releaseCaptureBuffers();
  if (relay_) {
    relay_->close();
    relay_.reset();
  }
  releaseRadio();
  emptyResult_ = true;
  state_ = State::Error;
  requestUpdate();
}

void MeetingActivity::launchWifi() {
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    showError();
    return;
  }
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled || WiFi.status() != WL_CONNECTED) {
      showError();
      return;
    }
    startMeeting();
  });
}

void MeetingActivity::startMeeting() {
  CLOUD_CFG.load();  // NVS, idempotent; repopulates url/token/deviceId like VoiceActivity
  emptyResult_ = false;
  if (!hasRelayConfig()) {
    LOG_ERR("MTG", "relay url/token missing");
    showError();
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    launchWifi();
    return;
  }

  transcript_.clear();
  summary_.clear();
  // A meeting appends one sentence per ASR final; reserving up front keeps the
  // growth reallocations out of the capture loop.
  transcript_.reserve(8192);
  summary_.reserve(2048);
  minuteMarks_.clear();
  lines_.clear();
  lastMarkSize_ = 0;
  lastMarkMinute_ = 0;
  page_ = 0;
  relayDirty_ = false;
  ringOverflowLogged_ = false;
  holdRadio();

  relay_ = makeUniqueNoThrow<VoiceRelay::Client>();
  if (!relay_) {
    LOG_ERR("MTG", "OOM: relay client");
    showError();
    return;
  }
  relay_->setEventNotifier(this, &MeetingActivity::onRelayEvent);
  // Warm the socket before the mic opens: the dial blocks ~1 s and would
  // otherwise starve the opening seconds of the meeting.
  relay_->prepare(CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId);
  if (!relay_->start(CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId, "meeting")) {
    LOG_ERR("MTG", "relay start rejected");
    showError();
    return;
  }
  connectingAtMs_ = millis();
  state_ = State::Connecting;
  requestUpdate();
}

void MeetingActivity::beginCapture() {
  pcm_ = makeUniqueNoThrow<int16_t[]>(PCM_CHUNK_SAMPLES);
  if (!pcm_) {
    LOG_ERR("MTG", "OOM: %u sample chunk", static_cast<unsigned>(PCM_CHUNK_SAMPLES));
    showError();
    return;
  }
  ring_ = static_cast<int16_t*>(heap_caps_malloc(CAPTURE_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (ring_ == nullptr) {
    LOG_ERR("MTG", "OOM: %u byte capture ring", static_cast<unsigned>(CAPTURE_RING_BYTES));
    showError();
    return;
  }
  ringHead_.store(0, std::memory_order_relaxed);
  ringTail_.store(0, std::memory_order_relaxed);
  ringDropped_.store(0, std::memory_order_relaxed);
  ringOverflowLogged_ = false;
  captureStop_.store(false, std::memory_order_relaxed);
  captureDone_.store(false, std::memory_order_relaxed);
  captureError_.store(false, std::memory_order_relaxed);
  state_ = State::Recording;
  externalAudio_ = false;
  startedAtMs_ = millis();
  lastMarkSize_ = 0;
  // Paint BEFORE the mic rail comes up: EPD_RST shares GPIO27 with the mic
  // power switch, so a refresh mid-capture would cut the recording.
  requestUpdateAndWait();
  // Pause the wake-word task and wait for it to release the I2S channel so the
  // meeting capture starts from a clean ring instead of stale pre-wake audio.
  WAKE_WORD.suspend();
  if (MIC.isActive()) MIC.end();
  if (!MIC.begin()) {
    LOG_ERR("MTG", "microphone unavailable");
    showError();
    return;
  }
  TaskHandle_t handle = nullptr;
  if (xTaskCreate(&MeetingActivity::captureTaskTrampoline, "MtgCap", CAPTURE_TASK_STACK_BYTES, this, 2, &handle) !=
      pdPASS) {
    LOG_ERR("MTG", "capture task create failed (stack=%u largest=%u)", static_cast<unsigned>(CAPTURE_TASK_STACK_BYTES),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    showError();
    return;
  }
  captureTask_ = handle;
  LOG_INF("MTG", "recording: capture task started, ring %u samples (%u s)", static_cast<unsigned>(CAPTURE_RING_SAMPLES),
          static_cast<unsigned>(CAPTURE_RING_SAMPLES / HalMicrophone::SAMPLE_RATE));
}

void MeetingActivity::captureTaskTrampoline(void* ctx) { static_cast<MeetingActivity*>(ctx)->captureTaskMain(); }

void MeetingActivity::captureTaskMain() {
  int16_t* chunk = pcm_.get();
  while (!captureStop_.load(std::memory_order_acquire)) {
    size_t samples = 0;
    if (!MIC.read(chunk, PCM_CHUNK_SAMPLES, samples)) {
      if (!captureStop_.load(std::memory_order_acquire)) {
        LOG_ERR("MTG", "microphone read failed in capture task");
        captureError_.store(true, std::memory_order_release);
      }
      break;
    }
    if (samples == 0) {
      vTaskDelay(pdMS_TO_TICKS(1));
      continue;
    }
    const uint32_t head = ringHead_.load(std::memory_order_relaxed);
    const uint32_t tail = ringTail_.load(std::memory_order_acquire);
    const uint32_t used = head - tail;
    const uint32_t freeSamples = static_cast<uint32_t>(CAPTURE_RING_SAMPLES) - used;
    size_t toWrite = samples;
    if (toWrite > freeSamples) {
      // Ring full during a long send stall: keep the old audio and count the
      // loss (the main loop logs it once at the next observation).
      ringDropped_.fetch_add(static_cast<uint32_t>(toWrite - freeSamples), std::memory_order_relaxed);
      toWrite = freeSamples;
    }
    if (toWrite == 0) continue;
    const size_t first = std::min<size_t>(toWrite, CAPTURE_RING_SAMPLES - (head & CAPTURE_RING_MASK));
    memcpy(ring_ + (head & CAPTURE_RING_MASK), chunk, first * sizeof(int16_t));
    if (toWrite > first) {
      memcpy(ring_, chunk + first, (toWrite - first) * sizeof(int16_t));
    }
    ringHead_.store(head + static_cast<uint32_t>(toWrite), std::memory_order_release);
  }
  captureDone_.store(true, std::memory_order_release);
  vTaskDelete(nullptr);
}

void MeetingActivity::stopCaptureTask() {
  captureStop_.store(true, std::memory_order_release);
  if (captureTask_ != nullptr) {
    // HalMicrophone::read is bounded by its 200 ms driver timeout; give the
    // task 500 ms to leave it before forcing deletion.
    for (int i = 0; i < 50 && !captureDone_.load(std::memory_order_acquire); ++i) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!captureDone_.load(std::memory_order_acquire)) {
      LOG_ERR("MTG", "capture task stop timeout");
      vTaskDelete(static_cast<TaskHandle_t>(captureTask_));
    }
    captureTask_ = nullptr;
    LOG_INF("MTG", "capture task stopped");
  }
  if (MIC.isActive()) MIC.end();
}

void MeetingActivity::releaseCaptureBuffers() {
  if (ring_ != nullptr) {
    heap_caps_free(ring_);
    ring_ = nullptr;
  }
  ringHead_.store(0, std::memory_order_relaxed);
  ringTail_.store(0, std::memory_order_relaxed);
  ringDropped_.store(0, std::memory_order_relaxed);
  pcm_.reset();
}

bool MeetingActivity::drainRingToRelay() {
  if (ring_ == nullptr) return true;
  if (relay_ == nullptr || relay_->state() != VoiceRelay::Client::State::Active) return false;
  uint32_t tail = ringTail_.load(std::memory_order_relaxed);
  const uint32_t head = ringHead_.load(std::memory_order_acquire);
  while (tail != head) {
    const uint32_t available = head - tail;
    const uint32_t contiguous = static_cast<uint32_t>(CAPTURE_RING_SAMPLES) - (tail & CAPTURE_RING_MASK);
    const uint32_t sendCount = std::min<uint32_t>({available, contiguous, static_cast<uint32_t>(PCM_CHUNK_SAMPLES)});
    if (!relay_->sendAudio(reinterpret_cast<const uint8_t*>(ring_ + (tail & CAPTURE_RING_MASK)),
                           static_cast<size_t>(sendCount) * sizeof(int16_t))) {
      ringTail_.store(tail, std::memory_order_release);
      return false;
    }
    tail += sendCount;
    ringTail_.store(tail, std::memory_order_release);
  }
  return true;
}

void MeetingActivity::noteMinute() {
  const uint32_t minute = (millis() - startedAtMs_) / MINUTE_MS;
  // One segment per clock minute, stamped with the minute it happened in: a
  // silent stretch must not shift every later label, and a minute with several
  // sentences must not repeat its stamp.
  if (minute <= lastMarkMinute_ || transcript_.size() <= lastMarkSize_) return;
  const auto stamp = static_cast<uint16_t>(std::min<uint32_t>(minute, 0xFFFF));
  minuteMarks_.push_back({static_cast<uint32_t>(transcript_.size()), stamp});
  lastMarkSize_ = transcript_.size();
  lastMarkMinute_ = stamp;
}

void MeetingActivity::stopCapture() {
  stopCaptureTask();
  const uint32_t dropped = ringDropped_.load(std::memory_order_relaxed);
  if (dropped > 0) {
    LOG_ERR("MTG", "capture ring overflow: dropped %u samples (%u ms)", static_cast<unsigned>(dropped),
            static_cast<unsigned>(dropped * 1000ULL / HalMicrophone::SAMPLE_RATE));
  }
  // MIC is off now, so flushing the remaining ring cannot starve capture.
  // Only send audio.end once every buffered sample reached the client.
  if (relay_ && relay_->state() == VoiceRelay::Client::State::Active) {
    if (!drainRingToRelay()) {
      showError();
      return;
    }
  }
  releaseCaptureBuffers();
  if (transcript_.size() > lastMarkSize_) {
    const auto stamp = static_cast<uint16_t>(std::min<uint32_t>((millis() - startedAtMs_) / MINUTE_MS, 0xFFFF));
    // The tail of the current minute extends that minute's segment instead of
    // repeating its timestamp on a new line.
    if (!minuteMarks_.empty() && minuteMarks_.back().minute == stamp) {
      minuteMarks_.back().offset = static_cast<uint32_t>(transcript_.size());
    } else {
      minuteMarks_.push_back({static_cast<uint32_t>(transcript_.size()), stamp});
    }
    lastMarkSize_ = transcript_.size();
  }
  if (relay_) relay_->finishAudio("user_stop");
  state_ = State::Summarizing;
  connectingAtMs_ = millis();  // reused as the summary timeout anchor
  requestUpdate();
}

void MeetingActivity::finishSummary() {
  state_ = State::Minutes;
  buildLines();
  page_ = 0;
  if (relay_) {
    relay_->close();
    relay_.reset();
  }
  releaseRadio();
  requestUpdate();
}

void MeetingActivity::cancelAndExit() {
  stopCaptureTask();
  releaseCaptureBuffers();
  if (relay_) {
    relay_->close();
    relay_.reset();
  }
  releaseRadio();
  finish();
}

void MeetingActivity::processEvents() {
  if (!relay_) return;
  // Transcript and summary text is appended in the notifier, which sees every
  // frame. Only the terminal error still needs the last-event snapshot: it is
  // the final frame of a failed session by protocol.
  const auto& event = relay_->lastEvent();
  if (event.type == VoiceRelay::EventType::Error) {
    LOG_ERR("MTG", "relay error %s", VoiceRelay::errorCodeName(event.code));
    if (event.code == VoiceRelay::ErrorCode::AsrNoSpeech) {
      showEmpty();
    } else {
      showError();
    }
  }
}

void MeetingActivity::buildLines() {
  lines_.clear();
  if (state_ != State::Minutes) return;

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int width = renderer.getScreenWidth() - metrics.contentSidePadding * 2;
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentBottom = renderer.getScreenHeight() - metrics.buttonHintsHeight - metrics.verticalSpacing;
  std::string body;
  body.reserve(summary_.size() + transcript_.size() + 96);
  if (!summary_.empty()) {
    body += summary_;
  } else {
    body += tr(STR_MEETING_EMPTY);
  }
  body += "\n\n";
  body += tr(STR_MEETING_TRANSCRIPT);
  body += "\n";

  size_t previous = 0;
  size_t written = 0;
  for (const auto& mark : minuteMarks_) {
    const size_t end = std::min<size_t>(mark.offset, transcript_.size());
    if (end <= previous) continue;
    char stamp[16];
    snprintf(stamp, sizeof(stamp), "[%02u:%02u]\n", static_cast<unsigned>(mark.minute / 60),
             static_cast<unsigned>(mark.minute % 60));
    body += stamp;
    body += transcript_.substr(previous, end - previous);
    body += "\n";
    previous = end;
    ++written;
  }
  if (written == 0) {
    body += transcript_.empty() ? tr(STR_MEETING_EMPTY) : transcript_;
  }

  lines_ = renderer.wrappedText(UI_12_FONT_ID, body.c_str(), width, MAX_LINES);
  if (lines_.empty()) lines_.push_back(tr(STR_MEETING_EMPTY));
}

void MeetingActivity::loop() {
  if (relay_) {
    relay_->poll();
    if (relayDirty_) {
      relayDirty_ = false;
      processEvents();
      if (state_ == State::Error) return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (state_ == State::Idle || state_ == State::Minutes || state_ == State::Error) {
      finish();
    } else {
      cancelAndExit();
    }
    return;
  }

  switch (state_) {
    case State::Idle:
    case State::Error:
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) startMeeting();
      return;

    case State::Connecting:
      if (!relay_) return;
      if (relay_->state() == VoiceRelay::Client::State::Active) {
        beginCapture();
      } else if (relay_->state() == VoiceRelay::Client::State::Failed ||
                 millis() - connectingAtMs_ > CONNECT_TIMEOUT_MS) {
        showError();
      }
      return;

    case State::Recording: {
      if (!relay_ || relay_->state() != VoiceRelay::Client::State::Active) {
        showError();
        return;
      }
      if (captureError_.load(std::memory_order_acquire)) {
        showError();
        return;
      }
      if (!drainRingToRelay()) {
        showError();
        return;
      }
      const uint32_t dropped = ringDropped_.load(std::memory_order_relaxed);
      if (dropped > 0 && !ringOverflowLogged_) {
        ringOverflowLogged_ = true;
        LOG_ERR("MTG", "capture ring overflow: dropped %u samples (%u ms)", static_cast<unsigned>(dropped),
                static_cast<unsigned>(dropped * 1000ULL / HalMicrophone::SAMPLE_RATE));
      }
      noteMinute();
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        stopCapture();
      }
      return;
    }

    case State::Summarizing:
      if (!relay_) return;
      if (relay_->state() == VoiceRelay::Client::State::Done) {
        finishSummary();
      } else if (relay_->state() == VoiceRelay::Client::State::Failed || millis() - connectingAtMs_ > 120000) {
        showError();
      }
      return;

    case State::Minutes: {
      const auto& metrics = UITheme::getInstance().getMetrics();
      const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
      const int contentBottom = renderer.getScreenHeight() - metrics.buttonHintsHeight - metrics.verticalSpacing;
      const int fontHeight = renderer.getLineHeight(UI_12_FONT_ID);
      const int textBottom = contentBottom - fontHeight - metrics.verticalSpacing;  // leave the 1/N line
      const int linesPerPage = std::max(1, (textBottom - contentTop) / fontHeight);
      if (mappedInput.wasReleased(MappedInputManager::Button::Up) && page_ > 0) {
        --page_;
        requestUpdate();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Down) &&
                 static_cast<int>(lines_.size()) > (page_ + 1) * linesPerPage) {
        ++page_;
        requestUpdate();
      }
      return;
    }
  }
}

void MeetingActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentBottom = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing;
  const int centerY = contentTop + (contentBottom - contentTop) / 2;

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 state_ == State::Minutes ? tr(STR_MEETING_SUMMARY) : tr(STR_MEETING));

  switch (state_) {
    case State::Idle:
      renderer.drawCenteredText(UI_12_FONT_ID, centerY - renderer.getLineHeight(UI_12_FONT_ID), tr(STR_MEETING_START));
      renderer.drawCenteredText(UI_10_FONT_ID, centerY + renderer.getLineHeight(UI_12_FONT_ID), tr(STR_MEETING_HINT));
      break;
    case State::Connecting:
      renderer.drawCenteredText(UI_10_FONT_ID, centerY, tr(STR_MEETING_CONNECTING));
      break;
    case State::Recording:
      renderer.drawCenteredText(UI_12_FONT_ID, centerY - renderer.getLineHeight(UI_12_FONT_ID),
                                tr(STR_MEETING_RECORDING));
      renderer.drawCenteredText(UI_10_FONT_ID, centerY + renderer.getLineHeight(UI_12_FONT_ID),
                                tr(STR_MEETING_STOP_HINT));
      break;
    case State::Summarizing:
      renderer.drawCenteredText(UI_10_FONT_ID, centerY, tr(STR_MEETING_SUMMARIZING));
      break;
    case State::Error:
      GUI.drawHelpText(renderer,
                       Rect{metrics.contentSidePadding, contentTop, pageWidth - metrics.contentSidePadding * 2,
                            contentBottom - contentTop},
                       emptyResult_ ? tr(STR_MEETING_EMPTY) : tr(STR_MEETING_FAILED));
      break;
    case State::Minutes: {
      const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
      const int textBottom = contentBottom - lineHeight - metrics.verticalSpacing;
      const int linesPerPage = std::max(1, (textBottom - contentTop) / lineHeight);
      const int pageCount = std::max(1, static_cast<int>((lines_.size() + linesPerPage - 1) / linesPerPage));
      if (page_ >= pageCount) page_ = pageCount - 1;
      const int first = page_ * linesPerPage;
      int y = contentTop;
      for (int i = 0; i < linesPerPage && first + i < static_cast<int>(lines_.size()); ++i) {
        renderer.drawText(UI_12_FONT_ID, metrics.contentSidePadding, y, lines_[first + i].c_str(), true);
        y += lineHeight;
      }
      char footer[32];
      snprintf(footer, sizeof(footer), "%d/%d", page_ + 1, pageCount);
      renderer.drawCenteredText(UI_10_FONT_ID, contentBottom - lineHeight, footer);
      break;
    }
  }

  const char* btn2 = nullptr;
  const char* btn3 = nullptr;
  const char* btn4 = nullptr;
  if (state_ == State::Idle) {
    // The hint box is 106 px wide; the full STR_MEETING_START (6 CJK glyphs)
    // overflows the screen edge, so the button hint uses the short form while
    // the body above already spells out what starts.
    btn2 = tr(STR_START);
  } else if (state_ == State::Recording) {
    btn2 = tr(STR_MEETING_STOP);
  } else if (state_ == State::Error) {
    btn2 = tr(STR_RETRY);
  } else if (state_ == State::Minutes) {
    btn3 = tr(STR_DIR_UP);
    btn4 = tr(STR_DIR_DOWN);
  }
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), btn2 ? btn2 : "", btn3 ? btn3 : "", btn4 ? btn4 : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
