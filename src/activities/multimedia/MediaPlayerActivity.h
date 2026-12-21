#pragma once

#include <string>
#include <utility>
#include <vector>

#include "activities/Activity.h"
#include "activities/multimedia/MediaItem.h"

// Now-playing screen for one entry of a playlist (a local MP3 or a radio
// station). Confirm pauses/resumes, Left/Right switch entries, Up/Down change the
// volume, Back stops and returns to the list. Deliberately no progress bar: a
// per-second e-ink repaint flickers and costs battery (plan §3.1).
class MediaPlayerActivity final : public Activity {
 public:
  // The playlist is copied in: this activity is pushed on top of the list but
  // must not depend on that screen's lifetime, and it needs its neighbours for
  // previous/next.
  MediaPlayerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::vector<MediaItem> playlist,
                      int startIndex)
      : Activity("MediaPlayer", renderer, mappedInput), items(std::move(playlist)), index(startIndex) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  // Keep the CPU awake while a session is live: deep sleep is a reset, which
  // would end playback silently.
  bool preventAutoSleep() override;
  // Playback owns the audio path and needs the internal RAM the wake-word
  // model holds: main.cpp ends the detector while this screen is frontmost.
  bool allowVoiceWake() const override { return false; }
  void twinCollectState(DeviceTwin::StateData& state) override;
  bool twinStopPlayback() override;

 private:
  void startCurrent();
  void step(int delta);
  void adjustVolume(int delta);

  std::vector<MediaItem> items;
  int index = 0;
  std::string trackTitle;
  bool isStream = false;
  uint8_t lastStateValue = 0;
  // A stream's rate is only known once the first frame arrives (after the HTTP
  // connect), so the repaint that shows it is driven by this.
  uint32_t lastRate = 0;
  bool failed = false;
};
