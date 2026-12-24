#pragma once

#include <TwinHost.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "util/CatalogUploader.h"
#include "util/ScreenshotInfo.h"

class Activity;    // forward declaration
class RenderLock;  // forward declaration

enum class HomeMenuItem {
  NONE,
  FILE_BROWSER,
  RECENTS,
  REVIEW,
  CALENDAR,
  MANAGEMENT,
  WEREAD,
  MARKETS,
  VOICE,
  MULTIMEDIA,
  FILE_TRANSFER,
  PIGEON,
  SETTINGS_MENU
};

/**
 * ActivityManager
 *
 * This mirrors the same concept of Activity in Android, where an activity represents a single screen of the UI. The
 * manager is responsible for launching activities, and ensuring that only one activity is active at a time.
 *
 * It also provides a stack mechanism to allow activities to launch sub-activities and get back the results when the
 * sub-activity is done. For example, the WebServer activity can launch a WifiSelect activity to let the user choose a
 * wifi network, and get back the selected network when the user is done.
 *
 * Main differences from Android's ActivityManager:
 * - No onResume (a resumed activity is repainted via requestUpdate); onPause is kept, since a pushed activity can
 *   rewire shared state (fonts, caches) while the stacked one has background work running
 * - onActivityResult is implemented via a callback instead of a separate method, for simplicity
 */
class ActivityManager : public DeviceTwin::TwinHost {
  friend class RenderLock;

 protected:
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;
  std::vector<std::unique_ptr<Activity>> stackActivities;
  std::unique_ptr<Activity> currentActivity;

  void exitActivity(const RenderLock& lock);

  // Pending activity to be launched on next loop iteration
  std::unique_ptr<Activity> pendingActivity;
  enum class PendingAction { None, Push, Pop, Replace, ReplaceCurrent };
  PendingAction pendingAction = PendingAction::None;

  // App-navigation / reader-menu / media.play twin commands received while
  // the Voice overlay is active are deferred until the Voice screen closes,
  // so the spoken reply can finish before the screen changes. A small FIFO
  // preserves the order of a multi-step voice plan; one action is applied per
  // loop iteration once no activity transition is pending.
  struct PendingTwinAction {
    char action[DeviceTwin::Limit::kAction + 1] = {};
    char target[DeviceTwin::Limit::kUiTarget + 1] = {};
    char item[DeviceTwin::Limit::kUiItem + 1] = {};
    char query[DeviceTwin::Limit::kQuery + 1] = {};
    char path[256] = {};
    int32_t mediaIndex = 0;
    int32_t index = 0;
    bool hasItem = false;
    bool hasIndex = false;
  };
  static constexpr size_t kMaxPendingTwinActions = 4;
  CatalogUploader catalogUploader_;
  PendingTwinAction pendingTwinActions[kMaxPendingTwinActions] = {};
  size_t pendingTwinActionCount = 0;

  // Task to render and display the activity
  TaskHandle_t renderTaskHandle = nullptr;
  static void renderTaskTrampoline(void* param);
  [[noreturn]] virtual void renderTaskLoop();

  // Set by requestUpdateAndWait(); read and cleared by the render task after render completes.
  // Note: only one waiting task is supported at a time
  TaskHandle_t waitingTaskHandle = nullptr;

  // Mutex to protect rendering operations from race conditions
  // Must only be used via RenderLock
  SemaphoreHandle_t renderingMutex = nullptr;

  // Whether to trigger a render after the current loop()
  // This variable must only be set by the main loop, to avoid race conditions
  bool requestedUpdate = false;

  // Monotonic count of completed render frames, bumped by the render task
  // while it still owns the render lock. DeviceTwin uses it to know a
  // navigation's target page actually reached the panel before reporting
  // success.
  std::atomic<uint32_t> settledFrames_{0};

 public:
  explicit ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : renderer(renderer), mappedInput(mappedInput), renderingMutex(xSemaphoreCreateMutex()) {
    assert(renderingMutex != nullptr && "Failed to create rendering mutex");
    stackActivities.reserve(10);
  }
  ~ActivityManager() { assert(false); /* should never be called */ };

  void begin();
  void loop();

  // True while a twin command waits for the Voice screen to close.
  bool hasPendingTwinAction() const { return pendingTwinActionCount > 0; }

  // Will replace currentActivity and drop all activities on stack
  void replaceActivity(std::unique_ptr<Activity>&& newActivity);

  // Replace only the top activity, keeping the stack beneath it. Used when a
  // pushed picker hands off to its detail screen (e.g. OPDS server picker ->
  // browser) so Back still returns to the screen that launched the picker.
  void replaceCurrentActivity(std::unique_ptr<Activity>&& newActivity);

  // goTo... functions are convenient wrapper for replaceActivity()
  void goToFileTransfer();
  void goToSettings();
  void goToFileBrowser(std::string path = {});
  void goToRecentBooks();
  // OPDS is reached from the file browser root, so it is pushed on top of it
  // (unlike goTo... wrappers, which replace the current activity).
  void goToOpds();
  void goToReader(std::string path);
  void goToReview();
  void goToMarkets();
  bool goToCalendar();
  void goToReadingManagement();
  void goToWeRead();
  void goToVoice();
  void goToAiAssistant();
  // OnePage S3 only: every other target has no audio hardware, so the call is a
  // no-op there (returns false) and HomeActivity does not show the tile.
  // autoPlayTrack >= 0 opens Multimedia and starts that /music playlist entry.
  bool goToMultimedia(int autoPlayTrack = -1);
  void goToPigeon();
  void goToSleep(bool fromTimeout = false);
  void goToBoot();
  void waitForBootAnimation();
  void goToFullScreenMessage(std::string message, EpdFontFamily::Style style = EpdFontFamily::REGULAR);
  void goToCrashReport();
  void goHome(HomeMenuItem initialMenuItem = HomeMenuItem::NONE, bool inheritCurrentTile = true);

  // Debug: inject one voice transcript from the serial console (CMD:VOICE_TX)
  // instead of recording it. False when VoiceActivity is not current.
  bool injectVoiceTranscript(const char* text);

  // Debug: stream one external PCM capture from the serial console
  // (CMD:VOICE_RX) instead of recording it. Same guards as injectVoiceTranscript.
  bool injectVoiceAudioBegin();
  size_t injectVoiceAudioChunk(const int16_t* pcm, size_t samples);
  bool injectVoiceAudioEnd();

  // Debug: the CMD:VOICE_RX upload targets whichever screen is capturing
  // voice right now (voice assistant or meeting assistant).
  bool injectAudioBegin();
  size_t injectAudioChunk(const int16_t* pcm, size_t samples);
  bool injectAudioEnd();

  // This will move current activity to stack instead of deleting it
  void pushActivity(std::unique_ptr<Activity>&& activity);

  // Remove the currentActivity, returning the last one on stack
  // Note: if popActivity() on last activity on the stack, we will goHome()
  void popActivity();

  bool preventAutoSleep() const;
  bool suppressPowerSleep() const;
  // Local wake word: the main loop may open the voice screen on top of the
  // current activity. Rejected while another capture/repaint owns the loop or
  // the current screen does not allow wake (voice, meeting, boot animation).
  bool allowVoiceWake() const;
  bool triggerWakeVoice();
  // True while a push/pop/replace is queued for the next ActivityManager loop.
  // The main loop uses this to defer MultiNet wake re-arm (model load ~245 ms)
  // until the transition's target frame is entering, not blocking it.
  bool hasPendingTransition() const { return pendingActivity != nullptr || pendingAction != PendingAction::None; }
  // True while a live microphone capture would be disturbed by a repaint/dial
  // (see Activity::preventAutoUpdate). The digital-twin loop skips its socket
  // and state pump for the duration.
  bool preventAutoUpdate() const;
  bool isReaderActivity() const;
  // True only when the *top* activity is a reader. isReaderActivity() also
  // reports true for anything stacked above a reader (dictionary, word card),
  // which is why input-sound routing needs the narrower question.
  bool isTopReaderActivity() const;
  bool skipLoopDelay() const;
  ScreenshotInfo getScreenshotInfo() const;

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  void requestUpdate(bool immediate = false);

  // Trigger a render and block until it completes.
  // Must NOT be called from the render task or while holding a RenderLock.
  void requestUpdateAndWait();

  // True while a render job owns the rendering mutex (drawing + EPD refresh).
  // Used by the serial screenshot path to avoid dumping a half-drawn frame.
  bool isRendering() const;

  // ── DeviceTwin::TwinHost ─────────────────────────────────────────────
  // Implemented in ActivityManager.cpp. Only ever called from the main loop
  // (the DeviceTwin service poll), never from a WebSocket callback or the
  // render task.
  void twinCollectState(DeviceTwin::StateData& state) override;
  bool twinNavigate(const DeviceTwin::NavigationRequest& request) override;
  bool twinOpenCalendar() override;
  bool twinGoHome() override;
  bool twinOpenAction(const char* action) override;
  DeviceTwin::MediaPlayStatus twinMediaPlay(int index, DeviceTwin::MediaPlayInfo& info) override;
  DeviceTwin::MediaPlayStatus twinMediaPlayQuery(const char* query, DeviceTwin::MediaPlayInfo& info) override;
  DeviceTwin::BookOpenStatus twinOpenBook(const char* query, DeviceTwin::BookOpenInfo& info) override;
  DeviceTwin::NavigationPoll twinPollNavigation(const DeviceTwin::NavigationRequest& request,
                                                uint32_t settledFrames) override;
  void twinCancelNavigation() override;
  bool twinStopPlayback() override;
  uint32_t twinSettledFrames() const override { return settledFrames_.load(std::memory_order_relaxed); }

  void twinCatalogReset() override { catalogUploader_.reset(); }
  size_t twinCatalogNextFrame(const char* deviceId, char* out, size_t cap) override;
  void twinCatalogFrameSent() override { catalogUploader_.frameSent(); }

  // ── DeviceTwin::TwinHost ui/settings hooks ───────────────────────────
  bool twinUiInfo(DeviceTwin::UiInfo& info) override;
  DeviceTwin::UiActionStatus twinUiList(int32_t page, int32_t count, DeviceTwin::UiListPage& out) override;
  DeviceTwin::UiActionStatus twinUiOpen(const char* target) override;
  DeviceTwin::UiActionStatus twinUiSelect(const char* item, bool hasItem, int32_t index, bool hasIndex) override;
  DeviceTwin::UiActionStatus twinUiBack() override;
  DeviceTwin::SettingStatus twinSettingsList(const char* category, int32_t page, int32_t count,
                                             DeviceTwin::SettingListPage& out) override;
  DeviceTwin::SettingStatus twinSettingsGet(const char* key, DeviceTwin::SettingDetailInfo& out) override;
  DeviceTwin::SettingStatus twinSettingsSet(const char* key, const DeviceTwin::SettingValueRef& value,
                                            DeviceTwin::SettingDetailInfo& out, bool& changed) override;

 private:
  // While the Voice overlay sits on top, twin state and navigation refer to the
  // activity underneath it (the reader or whatever screen the user was on).
  Activity* twinNavTarget() const;
  // Pops and executes the oldest deferred twin action.
  void runNextPendingTwinAction();
  // True when the oldest deferred action replaces the whole screen (open book, settings, ...).
  bool nextTwinActionReplacesScreen() const;
  bool enqueueTwinAction(const char* action, int32_t mediaIndex = 0, const char* query = nullptr,
                         const char* path = nullptr);
  bool enqueueTwinUiAction(const char* action, const char* target, const char* item, int32_t index, bool hasItem,
                           bool hasIndex);
  bool applyTwinOpenAction(const char* action, int32_t mediaIndex = 0, const char* query = nullptr,
                           const char* path = nullptr);
  DeviceTwin::UiActionStatus applyUiOpenTargetNow(const char* target);
  DeviceTwin::UiActionStatus applyUiSelectNow(const char* item, bool hasItem, int32_t index, bool hasIndex);
  DeviceTwin::UiActionStatus applyUiBackNow();
};

extern ActivityManager activityManager;  // singleton, to be defined in main.cpp
