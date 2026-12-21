#include "MediaPlayerActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <MediaPlayer.h>

#include <algorithm>
#include <cstdio>
#include <utility>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr uint8_t kVolumeStep = 5;

const char* stateLabel(MediaPlayer::State state, bool failed) {
  if (failed) {
    return tr(STR_PLAYBACK_FAILED);
  }
  switch (state) {
    case MediaPlayer::State::Playing:
      return tr(STR_PLAYING);
    case MediaPlayer::State::Paused:
      return tr(STR_PAUSED);
    default:
      return tr(STR_STOPPED);
  }
}
}  // namespace

void MediaPlayerActivity::onEnter() {
  Activity::onEnter();
  startCurrent();
}

void MediaPlayerActivity::onExit() {
  Activity::onExit();
  // Synchronous stop: the task tears down its own file handle, HTTP client,
  // buffers and amp.
  MEDIA_PLAYER.stop();
}

bool MediaPlayerActivity::preventAutoSleep() { return MEDIA_PLAYER.isPlaying(); }

void MediaPlayerActivity::twinCollectState(DeviceTwin::StateData& state) {
  const MediaPlayer::State mp = MEDIA_PLAYER.state();
  const bool playing = mp == MediaPlayer::State::Playing;
  const bool paused = mp == MediaPlayer::State::Paused;
  DeviceTwin::copyAscii(state.playback.music, sizeof(state.playback.music),
                        playing ? "playing" : (paused ? "paused" : "idle"));
  DeviceTwin::copyUtf8(state.playback.trackTitle, sizeof(state.playback.trackTitle), trackTitle.c_str());
  state.playback.trackIndex = static_cast<int32_t>(index);
  state.playback.trackCount = static_cast<int32_t>(items.size());
  if (playing) {
    DeviceTwin::copyAscii(state.device.audioState, sizeof(state.device.audioState), "playing");
  }
}

bool MediaPlayerActivity::twinStopPlayback() {
  const MediaPlayer::State mp = MEDIA_PLAYER.state();
  if (mp != MediaPlayer::State::Playing && mp != MediaPlayer::State::Paused) {
    return false;
  }
  MEDIA_PLAYER.stop();
  failed = false;
  lastStateValue = static_cast<uint8_t>(MEDIA_PLAYER.state());
  requestUpdate();
  return true;
}

void MediaPlayerActivity::startCurrent() {
  if (items.empty()) {
    failed = true;
    requestUpdate();
    return;
  }
  index = std::clamp(index, 0, static_cast<int>(items.size()) - 1);
  const MediaItem& item = items[index];

  // Switching entries reuses the singleton, so the previous session must unwind
  // first. It checks the stop flag between frames (a live stream: between reads),
  // which is why a stalled stream can refuse the switch instead of stacking two
  // decoders.
  MEDIA_PLAYER.stop();

  trackTitle = item.title;
  isStream = item.stream;
  failed = false;
  lastRate = 0;
  lastStateValue = static_cast<uint8_t>(MediaPlayer::State::Idle);

  const bool started = isStream ? MEDIA_PLAYER.startStream(item.source.c_str(), SETTINGS.volume)
                                : MEDIA_PLAYER.start(item.source.c_str(), SETTINGS.volume);
  if (!started) {
    failed = true;
    LOG_ERR("MM", "start failed: %s", item.source.c_str());
  }
  lastStateValue = static_cast<uint8_t>(MEDIA_PLAYER.state());
  requestUpdate();
}

void MediaPlayerActivity::step(int delta) {
  if (items.size() < 2) {
    return;
  }
  const int count = static_cast<int>(items.size());
  index = delta > 0 ? (index + 1) % count : (index + count - 1) % count;
  startCurrent();
}

void MediaPlayerActivity::adjustVolume(int delta) {
  const int next = std::clamp(static_cast<int>(SETTINGS.volume) + delta * kVolumeStep, 0, 100);
  if (next == SETTINGS.volume) {
    return;  // do not touch SPIFFS for a no-op step
  }
  SETTINGS.volume = static_cast<uint8_t>(next);
  SETTINGS.saveToFile();
  MEDIA_PLAYER.setVolume(SETTINGS.volume);
}

void MediaPlayerActivity::loop() {
  // Back is handled first so a track ending at the same moment cannot swallow
  // the exit request while auto-advance starts the next file.
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    MEDIA_PLAYER.stop();
    finish();
    return;
  }

  // A track can end (or fail) on its own; repaint once when the state moves.
  const auto stateValue = static_cast<uint8_t>(MEDIA_PLAYER.state());
  if (stateValue != lastStateValue) {
    lastStateValue = stateValue;
    if (stateValue == static_cast<uint8_t>(MediaPlayer::State::Idle)) {
      failed = MEDIA_PLAYER.lastError() != nullptr;
      // Local tracks advance through the playlist on their own. Streams are not
      // switched behind the user's back, and a decode/open failure stays on
      // screen instead of silently skipping a bad file. The last track stops.
      if (!failed && !isStream && index + 1 < static_cast<int>(items.size())) {
        ++index;
        startCurrent();
        return;
      }
    }
    requestUpdate();
  }

  const uint32_t rate = MEDIA_PLAYER.sampleRate();
  if (rate != lastRate) {
    lastRate = rate;
    requestUpdate();
  }

  // Front Left/Right are the on-screen -/+ volume buttons; the side Up/Down
  // keys page through the playlist/stations.
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    adjustVolume(-1);
    requestUpdate();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    adjustVolume(+1);
    requestUpdate();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    // After the last track ends (or a file fails to open) the player is Idle;
    // Confirm then retries/replays the current entry instead of being a dead
    // key. While playing it remains pause/continue.
    if (MEDIA_PLAYER.state() == MediaPlayer::State::Idle) {
      startCurrent();
      return;
    }
    MEDIA_PLAYER.togglePause();
    lastStateValue = static_cast<uint8_t>(MEDIA_PLAYER.state());
    requestUpdate();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    step(-1);
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    step(+1);
  }
}

void MediaPlayerActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  char position[16] = {};
  snprintf(position, sizeof(position), "%d / %u", index + 1, static_cast<unsigned>(items.size()));
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 isStream ? tr(STR_RADIO) : tr(STR_MUSIC), position);

  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = pageHeight - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing * 2;
  const int sidePad = metrics.contentSidePadding * 2;

  // Up/Down (the physical side keys) step through the playlist/stations. Put
  // the mapping on the edge chips next to those keys; a one-item list has
  // nothing to step to, so leave the screen clean in that case.
  const bool showStepHints = items.size() > 1;
  if (showStepHints) {
    GUI.drawSideButtonArrows(renderer, true, true);
  }
  // Keep the centered title clear of the right-edge chips when they are shown.
  const int titleWidth = pageWidth - sidePad - (showStepHints ? metrics.sideButtonHintsWidth + 8 : 0);

  // Song titles come from file names and are often longer than one line. Wrap
  // them instead of ellipsizing; a short title keeps the old one-line position,
  // while a long one grows downward and is pushed up before it can collide with
  // the state block below.
  const int titleLineHeight = std::max(1, renderer.getLineHeight(UI_12_FONT_ID));
  const int stateY = contentTop + contentHeight / 2;
  constexpr int titleGap = 24;
  const int titleMaxBottom = stateY - titleGap;
  const int titleMaxLines = std::max(1, (titleMaxBottom - contentTop) / titleLineHeight);
  const auto titleLines = renderer.wrappedText(UI_12_FONT_ID, trackTitle.c_str(), titleWidth, titleMaxLines);
  const int titleHeight = static_cast<int>(titleLines.size()) * titleLineHeight;
  int titleY = contentTop + contentHeight / 3;
  if (titleY + titleHeight > titleMaxBottom) {
    titleY = std::max(contentTop, titleMaxBottom - titleHeight);
  }
  for (const auto& line : titleLines) {
    renderer.drawCenteredText(UI_12_FONT_ID, titleY, line.c_str());
    titleY += titleLineHeight;
  }

  const MediaPlayer::State state = MEDIA_PLAYER.state();
  renderer.drawCenteredText(UI_10_FONT_ID, stateY, stateLabel(state, failed));

  const uint32_t rate = MEDIA_PLAYER.sampleRate();
  if (rate > 0) {
    char rateBuf[32];
    snprintf(rateBuf, sizeof(rateBuf), "%lu Hz", static_cast<unsigned long>(rate));
    renderer.drawCenteredText(UI_10_FONT_ID, contentTop + contentHeight / 2 + 24, rateBuf);
  }

  char valueBuf[16];
  snprintf(valueBuf, sizeof(valueBuf), tr(STR_VOLUME_VALUE_FORMAT), static_cast<unsigned>(SETTINGS.volume));
  char volumeBuf[64];
  snprintf(volumeBuf, sizeof(volumeBuf), "%s %s", tr(STR_VOLUME), valueBuf);
  renderer.drawCenteredText(UI_10_FONT_ID, contentTop + contentHeight / 2 + 48, volumeBuf);

  // The volume buttons are bound to logical Left/Right, which are not
  // orientation-flipped; mapLabels would swap a previous/next pair in rotated
  // orientations, so hand it the pair pre-swapped to keep - on the Left key.
  const bool swapped = mappedInput.isNavDirectionSwapped();
  const char* minus = tr(STR_VOLUME_MINUS);
  const char* plus = tr(STR_VOLUME_PLUS);
  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), state == MediaPlayer::State::Playing ? tr(STR_PAUSE) : tr(STR_PLAY),
                            swapped ? plus : minus, swapped ? minus : plus);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
