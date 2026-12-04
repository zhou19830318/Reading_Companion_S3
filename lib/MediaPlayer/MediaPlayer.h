#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

// Local-file MP3 playback (OnePage S3 only; every other target gets the stubs
// at the bottom of MediaPlayer.cpp).
//
// One session = one background task. The singleton owns the task, its decode
// buffers and the I2S channel; activities only poll state(), so an activity can
// be destroyed while a session is still shutting down without a use-after-free
// (the task never touches the renderer or the activity).
//
// Threading contract:
//   - start()/stop()/togglePause()/setVolume() are called from the UI task.
//   - The task owns HalFile, the minimp3 state, the power lock and the amp.
//   - state()/isPlaying()/sampleRate() are safe from any task.
class MediaPlayer {
 public:
  enum class State : uint8_t { Idle, Playing, Paused, Stopping, Failed };

  static constexpr const char* MUSIC_DIR = "/music";

  static MediaPlayer& getInstance() { return instance; }

  // Start `path` (absolute SD path) at `volumePercent` (0-100, applied per PCM
  // sample). Returns false if the previous session is still stopping, the task
  // cannot be created, or setup fails. Volume is passed in rather than read
  // from SETTINGS: this library cannot include src/ headers, and the caller
  // already owns the setting's persistence.
  bool start(const char* path, uint8_t volumePercent = 20);

  // Play an HTTP(S) MP3 stream (a radio station). Same session rules and thread
  // contract as start(); the URL is opened with a verified TLS bundle and a 10 s
  // socket timeout, so a stalled stream ends the session instead of hanging the
  // task forever.
  bool startStream(const char* url, uint8_t volumePercent = 20);

  // Ask the task to stop and wait up to 1 s for it to exit. The task is never
  // killed: vTaskDelete() on a task blocked in i2s_channel_write() or SD I/O
  // leaves the driver lock half-released, which then hangs the next audio user.
  void stop();

  void togglePause();

  // 0-100, applied from the next decoded frame on. Runtime only; the caller
  // persists it.
  void setVolume(uint8_t percent);

  State state() const { return currentState.load(std::memory_order_relaxed); }
  // True from start() until the task has fully exited; paused counts as
  // playing. UiSound uses this to keep its 16 kHz tones from re-clocking I2S
  // under a stream it does not own.
  bool isPlaying() const;
  // Decoder rate of the current track, 0 when nothing is loaded.
  uint32_t sampleRate() const { return rateHz.load(std::memory_order_relaxed); }
  // Last failure ("open", "i2s", ...), or nullptr when the last run succeeded.
  const char* lastError() const { return error[0] == '\0' ? nullptr : error; }

 private:
  MediaPlayer() = default;
  MediaPlayer(const MediaPlayer&) = delete;
  MediaPlayer& operator=(const MediaPlayer&) = delete;

  static MediaPlayer instance;
  static void taskTrampoline(void* arg);
  void taskMain();
  void fail(const char* code);
  bool startSession(const char* target, bool isStream, uint8_t volumePercent);

  std::atomic<State> currentState{State::Idle};
  std::atomic<bool> stopRequested{false};
  std::atomic<bool> pauseRequested{false};
  std::atomic<uint32_t> rateHz{0};
  std::atomic<uint8_t> volume{20};
  // True when sessionPath holds a URL instead of an SD path. Written only by the
  // UI task before the playback task starts, read-only afterwards.
  bool streamSession = false;
  void* taskHandle = nullptr;
  void* doneSemaphore = nullptr;
  char sessionPath[256] = {};
  char error[40] = {};
};

#define MEDIA_PLAYER MediaPlayer::getInstance()
