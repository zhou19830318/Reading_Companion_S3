#pragma once
#include <Logging.h>
#include <TwinHost.h>

#include <cassert>
#include <memory>
#include <string>
#include <utility>

#include "ActivityManager.h"  // for using the ActivityManager singleton
#include "ActivityResult.h"
#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "RenderLock.h"
#include "util/ScreenshotInfo.h"

class Activity {
  friend class ActivityManager;

 protected:
  std::string name;
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;

  ActivityResultHandler resultHandler;
  ActivityResult result;

 public:
  explicit Activity(std::string name, GfxRenderer& renderer, MappedInputManager& mappedInput)
      : name(std::move(name)), renderer(renderer), mappedInput(mappedInput) {}
  virtual ~Activity() = default;
  virtual void onEnter();
  virtual void onExit();
  // Called when another activity is pushed on top of this one (the activity
  // stays alive on the stack). Use it to quiesce background work that must not
  // run while the user is elsewhere — e.g. tasks that touch fonts or SD caches
  // a pushed settings screen may swap out from under them.
  virtual void onPause() {}
  virtual void loop() {}

  virtual void render(RenderLock&&) {}

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  virtual void requestUpdate(bool immediate = false);

  // Request an immediate render and block until it completes.
  virtual void requestUpdateAndWait();

  virtual bool skipLoopDelay() { return false; }
  virtual bool preventAutoSleep() { return false; }
  // True while a repaint would preempt a live microphone capture: an e-ink
  // refresh blocks the activity loop ~0.8 s, and that loop is the only thing
  // draining the 8 ms I2S DMA ring — audio recorded during a refresh never
  // exists on device (measured: server frame counts short by exactly the
  // refresh window). Gates the automatic post-result repaint; activities with
  // explicit requestUpdate() calls still own those.
  virtual bool preventAutoUpdate() const { return false; }
  // True while the power key is held as a capture control (PTT dictation):
  // the main loop skips the power-hold deep sleep for the duration, or a
  // hold-to-talk utterance would put the device to sleep mid-speech.
  virtual bool suppressPowerSleep() const { return false; }
  virtual bool isReaderActivity() const { return false; }
  virtual bool isBootAnimationComplete() const { return true; }
  // True when a local wake-word detection may open the voice screen on top of
  // this activity. Screens that own the microphone (voice, meeting, dictation)
  // return false so the detector never competes with a live capture.
  virtual bool allowVoiceWake() const { return true; }
  // True for idle browsing screens where PreIndexer may run its background
  // book indexing (also requires no reader anywhere on the activity stack).
  virtual bool allowPreIndex() const { return false; }
  virtual ScreenshotInfo getScreenshotInfo() const { return {}; }

  // ── digital-twin hooks (see DeviceTwin::TwinHost) ────────────────────
  // Called on the main loop only (never from a WebSocket callback or the
  // render task). Activities that own reader state or TTS override these;
  // every default reports "unsupported" so the executor can reject cleanly.
  virtual void twinCollectState(DeviceTwin::StateData& state) { (void)state; }
  // Starts navigation on the activity. Returns false when the activity cannot
  // apply the request (wrong screen, not initialized, ...).
  virtual bool twinNavigate(const DeviceTwin::NavigationRequest& request) {
    (void)request;
    return false;
  }
  // Polls an in-progress navigation. Settled means the target page is active;
  // the executor additionally checks the settled-frame counter before success.
  virtual DeviceTwin::NavigationPoll twinPollNavigation(const DeviceTwin::NavigationRequest& request,
                                                        uint32_t settledFrames) const {
    (void)request;
    (void)settledFrames;
    return DeviceTwin::NavigationPoll::Failed;
  }
  virtual void twinCancelNavigation() {}
  virtual bool twinStopPlayback() { return false; }
  // Returns whether the reader can currently execute a reader.* action
  // (e.g. reader.open_sync needs stored KOReader credentials). Used before a
  // deferred action is queued under the Voice overlay so a no-op is reported
  // as NOT_AVAILABLE instead of a false success.
  virtual bool twinCanOpenReaderAction(const char* action) const {
    (void)action;
    return false;
  }
  // Executes one reader.* menu operation (chapter list, bookmarks, settings,
  // ...) named by its exact protocol action string. Only readers accept it.
  virtual bool twinOpenReaderAction(const char* action) {
    (void)action;
    return false;
  }

  // ── digital-twin ui/settings projection hooks ────────────────────────
  // Fill a compact projection of the activity's active menu. The manager
  // fills info.screen before calling; the activity sets menu/title/selection.
  virtual bool twinUiInfo(DeviceTwin::UiInfo& info) {
    (void)info;
    return false;
  }
  virtual DeviceTwin::UiActionStatus twinUiList(int32_t page, int32_t count, DeviceTwin::UiListPage& out) {
    (void)page;
    (void)count;
    (void)out;
    return DeviceTwin::UiActionStatus::NotAvailable;
  }
  // Selects and activates a row by stable item id or 0-based index.
  virtual DeviceTwin::UiActionStatus twinUiSelect(const char* item, bool hasItem, int32_t index, bool hasIndex) {
    (void)item;
    (void)hasItem;
    (void)index;
    (void)hasIndex;
    return DeviceTwin::UiActionStatus::NotAvailable;
  }
  // Acts like the UI Back button on the active screen.
  virtual DeviceTwin::UiActionStatus twinUiBack() { return DeviceTwin::UiActionStatus::NotAvailable; }
  // Handles ui.open targets local to this screen (e.g. settings categories)
  // before ActivityManager falls back to its global screen table.
  virtual DeviceTwin::UiActionStatus twinUiOpenTarget(const char* target) {
    (void)target;
    return DeviceTwin::UiActionStatus::NotAvailable;
  }
  // Project the settings surface (only SettingsActivity overrides).
  virtual bool twinSettingsInfo(DeviceTwin::SettingsInfo& info) {
    (void)info;
    return false;
  }
  // Called after settings.set mutates a key while this screen is visible so
  // screens that cache derived setting rows (SettingsActivity) can refresh.
  virtual void twinOnSettingsChanged() {}

  // Start a new activity without destroying the current one
  // Note: requestUpdate() will be invoked automatically once resultHandler finishes
  void startActivityForResult(std::unique_ptr<Activity>&& activity, ActivityResultHandler resultHandler);

  // Set the result to be passed back to the previous activity when this activity finishes
  void setResult(ActivityResult&& result);

  // Finish this activity and return to the previous one on the stack (if any)
  void finish();

  // Convenience method to facilitate API transition to ActivityManager
  // TODO: remove this in near future
  void onGoHome(HomeMenuItem item = HomeMenuItem::NONE);
  void onSelectBook(const std::string& path);
};
