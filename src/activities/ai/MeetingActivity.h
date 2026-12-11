#pragma once

#include <BoardFeatures.h>

// The meeting assistant needs the board's full audio set (see BoardFeatures.h):
// the C61 build has no amplifier and compiles this activity out entirely, so
// the header is empty there and the AI hub drops its third card.
#if BOARD_HAS_MEETING

#include <VoiceRelayClient.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"

// 会议助手: one long relay "meeting" session.
//
// The mic power rail shares GPIO27 with EPD_RST, so the panel must not be
// refreshed while the microphone is live (the same rule VoiceActivity follows:
// paint the recording screen, wait for it, then power the mic). Minute texts
// therefore accumulate in RAM and are shown after the meeting stops, together
// with the AI minutes the relay writes from the full transcript.
//
// The relay keeps the whole transcript; meeting-mode asr.final frames carry one
// new sentence each (the 512-byte device event cannot hold an hour of text).
class MeetingActivity final : public Activity {
 public:
  MeetingActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  ~MeetingActivity() override;

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

  // Debug: stream a PCM capture from the serial console (CMD:VOICE_RX) in
  // place of the microphone, so the relay path can be exercised without sound.
  static bool injectAudioBegin();
  static size_t injectAudioChunk(const int16_t* pcm, size_t samples);
  static bool injectAudioEnd();

 private:
  enum class State : uint8_t { Idle, Connecting, Recording, Summarizing, Minutes, Error };

  static constexpr size_t PCM_CHUNK_SAMPLES = 1600;  // 100 ms at 16 kHz
  static constexpr size_t TRANSCRIPT_CAP = 20000;
  static constexpr size_t SUMMARY_CAP = 8000;
  static constexpr uint32_t CONNECT_TIMEOUT_MS = 12000;
  static constexpr uint32_t MINUTE_MS = 60000;
  static constexpr int MAX_LINES = 400;

  std::unique_ptr<VoiceRelay::Client> relay_;
  std::unique_ptr<int16_t[]> pcm_;
  std::string transcript_;
  std::string summary_;
  // One timestamped slice of the transcript: the byte offset where it ends and
  // the meeting minute it belongs to. Silent minutes produce no mark, so the
  // clock label cannot be derived from the vector index.
  struct MinuteMark {
    uint32_t offset;
    uint16_t minute;
  };
  std::vector<MinuteMark> minuteMarks_;
  std::vector<std::string> lines_;
  size_t lastMarkSize_ = 0;
  uint16_t lastMarkMinute_ = 0;
  uint32_t startedAtMs_ = 0;
  uint32_t connectingAtMs_ = 0;
  int page_ = 0;
  bool emptyResult_ = false;
  bool wifiHeld_ = false;
  bool externalAudio_ = false;
  State state_ = State::Idle;
  static MeetingActivity* activeInstance_;

  static void onRelayEvent(void* ctx, const VoiceRelay::Event& event);
  volatile bool relayDirty_ = false;

  void startMeeting();
  void launchWifi();
  void beginCapture();
  void stopCapture();
  void finishSummary();
  void cancelAndExit();
  void showError();
  void showEmpty();
  void processEvents();
  void noteMinute();
  void buildLines();
  void holdRadio();
  void releaseRadio();
  void appendTranscript(const char* text);
  void appendSummary(const char* text);

  bool hasRelayConfig() const;
};

#endif  // BOARD_HAS_MEETING
