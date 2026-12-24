#include "ActivityManager.h"

#include <BoardFeatures.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <esp_task_wdt.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "OpdsServerStore.h"
#include "PreIndexer.h"
#include "RecentBooksStore.h"
#include "ai/AiHubActivity.h"
#include "ai/MeetingActivity.h"
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "calendar/CalendarActivity.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#include "home/HomeActivity.h"
#include "home/RecentBooksActivity.h"
#include "learning/ReviewActivity.h"
#include "markets/MarketActivity.h"
#include "plan/ReadingManagementActivity.h"
#include "weread/WeReadActivity.h"
#if defined(ONEPAGE_S3)
#include "multimedia/MultimediaActivity.h"
#include "multimedia/MusicLibrary.h"
#endif
#include "TwinSettings.h"
#include "network/CrossPointWebServerActivity.h"
#include "pigeon/PigeonDeviceListActivity.h"
#include "reader/ReaderActivity.h"
#include "settings/OpdsServerListActivity.h"
#include "settings/SettingsActivity.h"
#include "util/FullScreenMessageActivity.h"
#include "voice/VoiceActivity.h"

// taskENTER_CRITICAL(nullptr) is only valid on the single-core RISC-V targets;
// on the dual-core ESP32-S3 it reaches spinlock_acquire(NULL) and asserts.
static portMUX_TYPE activityManagerMux = portMUX_INITIALIZER_UNLOCKED;

void ActivityManager::begin() {
  xTaskCreate(&renderTaskTrampoline, "ActivityManagerRender",
              8192,              // Stack size
              this,              // Parameters
              1,                 // Priority
              &renderTaskHandle  // Task handle
  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

void ActivityManager::renderTaskLoop() {
  // A cold font cache makes one render job read SD glyphs for seconds; without
  // a watchdog subscription every yield() in that path logs "task not found"
  // and IDLE0 starves into a TWDT reset. Subscribe so yields feed cleanly.
  esp_task_wdt_add(nullptr);
  while (true) {
    // Periodic wake so an idle render task still feeds the watchdog it joined;
    // portMAX_DELAY here would let the subscription itself trip the TWDT.
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000)) == 0) {
      esp_task_wdt_reset();
      continue;
    }
    esp_task_wdt_reset();
    // Acquire the lock before reading currentActivity to avoid a TOCTOU race
    // where the main task deletes the activity between the null-check and render().
    RenderLock lock;
    if (currentActivity) {
      HalPowerManager::Lock powerLock;  // Ensure we don't go into low-power mode while rendering
      LOG_DBG("RND", "rendering '%s'", currentActivity->name.c_str());
      currentActivity->render(std::move(lock));
      // The render lock is still held here, so bump the settled-frame counter
      // before any other task can observe the new frame. DeviceTwin uses this
      // to confirm a navigation's target page actually reached the panel.
      settledFrames_.fetch_add(1, std::memory_order_relaxed);
      // Every input path (physical key, injected key, tilt/auto page turn,
      // menus) ends in a render job whose panel push is done by now. Announce
      // the settled frame while the render lock is still held: the web bridge
      // uses this marker to pull a screenshot, and holding the lock keeps the
      // line from racing a binary frame dump. Unchanged frames are filtered
      // by the screenshot CRC on the host.
      static uint32_t screenSeq = 0;
      LOG_INF("DISP", "frame %lu '%s'", static_cast<unsigned long>(++screenSeq), currentActivity->name.c_str());
    }
    // Notify any task blocked in requestUpdateAndWait() that the render is done.
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL(&activityManagerMux);
    waiter = waitingTaskHandle;
    waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerMux);
    if (waiter) {
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

void ActivityManager::loop() {
  if (currentActivity) {
    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    currentActivity->loop();
  }

  // A transition handled in this iteration may have entered an activity whose
  // first loop() pushes another one (MultimediaActivity with autoPlayTrack ->
  // MediaPlayerActivity). Do not drain the deferred twin FIFO in the same
  // iteration as that transition, or the next deferred action (e.g. go_home)
  // replaces the middle activity before its first loop() runs and its push then
  // collides with the pending replacement.
  bool transitioned = false;

  while (pendingAction != PendingAction::None) {
    if (pendingAction == PendingAction::Pop) {
      RenderLock lock;
      transitioned = true;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction = PendingAction::None;
        continue;
      }

      ActivityResult pendingResult = std::move(currentActivity->result);
      const bool returnToReview = stackActivities.empty() && currentActivity->name == "Review";

      // Destroy the current activity
      exitActivity(lock);
      pendingAction = PendingAction::None;

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        // Voice was the root screen: open the requested target directly instead
        // of painting Home first (one full e-ink refresh saved).
        if (nextTwinActionReplacesScreen()) {
          PreIndexer::getInstance().suspend();
          runNextPendingTwinAction();
          if (currentActivity) continue;
        }
        goHome(returnToReview ? HomeMenuItem::REVIEW : HomeMenuItem::NONE);
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        stackActivities.pop_back();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          LOG_DBG("ACT", "Handling result for popped activity");

          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // Request an update to ensure the popped activity gets re-rendered —
        // unless it is holding a live microphone capture (a capture started
        // inside the result handler): the refresh would starve the I2S ring
        // for its whole duration and drop that much audio (VoiceActivity's
        // Wi-Fi detour before a recording does exactly this without the gate).
        // Also skip it when a deferred command is about to replace this screen.
        if (pendingAction == PendingAction::None && !currentActivity->preventAutoUpdate() &&
            !nextTwinActionReplacesScreen()) {
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched
      RenderLock lock;
      transitioned = true;

      if (pendingAction == PendingAction::Replace) {
        // Destroy the current activity
        exitActivity(lock);
        // Clear the stack
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
        }
      } else if (pendingAction == PendingAction::ReplaceCurrent) {
        // Destroy only the top activity; the stack beneath it survives.
        exitActivity(lock);
      } else if (pendingAction == PendingAction::Push) {
        // Move current activity to stack
        stackActivities.push_back(std::move(currentActivity));
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
        // The stacked activity stays alive but stops rendering; quiesce its
        // background work before the new activity can rewire shared state
        // (fonts, caches) underneath it.
        stackActivities.back()->onPause();
      }
      pendingAction = PendingAction::None;
      currentActivity = std::move(pendingActivity);

      lock.unlock();  // onEnter may acquire its own lock

      // Join the background pre-indexer before any onEnter(): the new activity
      // may be (or may stack under) a reader that builds its own caches, and
      // the two must never overlap. No-op when the worker is not running.
      // After the unlock on purpose: the wait (bounded, see PreIndexer) must
      // never run while holding the render lock, or a wedged worker freezes
      // all rendering on top of the main loop.
      PreIndexer::getInstance().suspend();

      currentActivity->onEnter();

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  // Deferred twin navigation/menu/media commands: run one per loop iteration
  // once the Voice screen (and its spoken reply) has closed, no transition is
  // pending, and the screen underneath is active again.
  if (!transitioned && pendingTwinActionCount > 0 && currentActivity != nullptr && currentActivity->name != "Voice" &&
      pendingAction == PendingAction::None && !pendingActivity) {
    runNextPendingTwinAction();
  }

  if (requestedUpdate) {
    requestedUpdate = false;
    // Never paint the outgoing activity when a pending transition already
    // replaces/pushes/pops it: a deferred twin action may have just torn down
    // state (e.g. delete_cache) that the stale render would touch.
    if (renderTaskHandle && pendingAction == PendingAction::None && !pendingActivity) {
      // Using direct notification to signal the render task to update
      // Increment counter so multiple rapid calls won't be lost
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  }

  // Background book pre-indexing: runs only on idle browsing screens with no
  // reader anywhere on the stack; tick(suspend) inside also covers readers
  // launched outside the pendingActivity path.
  const bool preIndexAllowed = !isReaderActivity() && currentActivity && currentActivity->allowPreIndex();
  PreIndexer::getInstance().tick(renderer, preIndexAllowed);
}

void ActivityManager::runNextPendingTwinAction() {
  PendingTwinAction pending = pendingTwinActions[0];
  for (size_t i = 1; i < pendingTwinActionCount; ++i) {
    pendingTwinActions[i - 1] = pendingTwinActions[i];
  }
  --pendingTwinActionCount;
  pendingTwinActions[pendingTwinActionCount] = PendingTwinAction{};
  bool ok = false;
  if (std::strcmp(pending.action, "ui.open") == 0) {
    ok = applyUiOpenTargetNow(pending.target) == DeviceTwin::UiActionStatus::Ok;
  } else if (std::strcmp(pending.action, "ui.select") == 0) {
    ok = applyUiSelectNow(pending.item, pending.hasItem, pending.index, pending.hasIndex) ==
         DeviceTwin::UiActionStatus::Ok;
  } else if (std::strcmp(pending.action, "ui.back") == 0) {
    ok = applyUiBackNow() == DeviceTwin::UiActionStatus::Ok;
  } else {
    ok = applyTwinOpenAction(pending.action, pending.mediaIndex, pending.query, pending.path);
  }
  if (!ok) {
    LOG_ERR("TWIN", "deferred action unavailable: %s", pending.action);
  }
}

bool ActivityManager::nextTwinActionReplacesScreen() const {
  if (pendingTwinActionCount == 0) return false;
  const char* action = pendingTwinActions[0].action;
  return std::strncmp(action, "app.open_", 9) == 0 || std::strcmp(action, "media.play") == 0;
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  if (currentActivity) {
    currentActivity->onExit();
    currentActivity.reset();
  }
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately
    currentActivity = std::move(newActivity);
    currentActivity->onEnter();
  }
}

void ActivityManager::replaceCurrentActivity(std::unique_ptr<Activity>&& newActivity) {
  if (currentActivity) {
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::ReplaceCurrent;
  } else {
    currentActivity = std::move(newActivity);
    currentActivity->onEnter();
  }
}

void ActivityManager::goToFileTransfer() {
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput));
}

void ActivityManager::goToSettings() { replaceActivity(std::make_unique<SettingsActivity>(renderer, mappedInput)); }

void ActivityManager::goToFileBrowser(std::string path) {
  replaceActivity(std::make_unique<FileBrowserActivity>(renderer, mappedInput, std::move(path)));
}

void ActivityManager::goToRecentBooks() {
  replaceActivity(std::make_unique<RecentBooksActivity>(renderer, mappedInput));
}

void ActivityManager::goToOpds() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured.
  if (servers.size() == 1) {
    pushActivity(std::make_unique<OpdsBookBrowserActivity>(renderer, mappedInput, servers[0]));
  } else {
    pushActivity(std::make_unique<OpdsServerListActivity>(renderer, mappedInput, true));
  }
}

void ActivityManager::goToReader(std::string path) {
  replaceActivity(std::make_unique<ReaderActivity>(renderer, mappedInput, std::move(path)));
}

void ActivityManager::goToReview() { replaceActivity(std::make_unique<ReviewActivity>(renderer, mappedInput)); }

bool ActivityManager::goToCalendar() {
  auto activity = makeUniqueNoThrow<CalendarActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("CAL", "OOM: activity");
    return false;
  }
  replaceActivity(std::move(activity));
  return true;
}

void ActivityManager::goToReadingManagement() {
  auto activity = makeUniqueNoThrow<ReadingManagementActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("READ", "OOM: activity");
    return;
  }
  replaceActivity(std::move(activity));
}

void ActivityManager::goToWeRead() {
  auto activity = makeUniqueNoThrow<WeReadActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("WR", "OOM: activity");
    return;
  }
  replaceActivity(std::move(activity));
}

void ActivityManager::goToMarkets() {
  auto activity = makeUniqueNoThrow<MarketActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("MARKET", "OOM: activity");
    return;
  }
  replaceActivity(std::move(activity));
}

void ActivityManager::goToVoice() { replaceActivity(std::make_unique<VoiceActivity>(renderer, mappedInput)); }

void ActivityManager::goToAiAssistant() { replaceActivity(std::make_unique<AiHubActivity>(renderer, mappedInput)); }

bool ActivityManager::goToMultimedia(int autoPlayTrack) {
#if defined(ONEPAGE_S3)
  auto activity = makeUniqueNoThrow<MultimediaActivity>(renderer, mappedInput, autoPlayTrack);
  if (!activity) {
    LOG_ERR("MM", "OOM: activity");
    return false;
  }
  replaceActivity(std::move(activity));
  return true;
#else
  (void)autoPlayTrack;
  LOG_INF("MM", "multimedia is OnePage S3 only");
  return false;
#endif
}

void ActivityManager::goToPigeon() {
  replaceActivity(std::make_unique<PigeonDeviceListActivity>(renderer, mappedInput));
}

bool ActivityManager::injectVoiceTranscript(const char* text) { return VoiceActivity::injectTranscript(text); }

bool ActivityManager::injectVoiceAudioBegin() { return VoiceActivity::injectAudioBegin(); }

size_t ActivityManager::injectVoiceAudioChunk(const int16_t* pcm, size_t samples) {
  return VoiceActivity::injectAudioChunk(pcm, samples);
}

bool ActivityManager::injectVoiceAudioEnd() { return VoiceActivity::injectAudioEnd(); }

bool ActivityManager::injectAudioBegin() {
  return VoiceActivity::injectAudioBegin() || MeetingActivity::injectAudioBegin();
}

size_t ActivityManager::injectAudioChunk(const int16_t* pcm, size_t samples) {
  const size_t accepted = VoiceActivity::injectAudioChunk(pcm, samples);
  return accepted > 0 ? accepted : MeetingActivity::injectAudioChunk(pcm, samples);
}

bool ActivityManager::injectAudioEnd() { return VoiceActivity::injectAudioEnd() || MeetingActivity::injectAudioEnd(); }

void ActivityManager::goToSleep(bool fromTimeout) {
  replaceActivity(std::make_unique<SleepActivity>(renderer, mappedInput, fromTimeout));
  loop();  // Important: sleep screen must be rendered immediately, the caller will go to sleep right after this returns
}

void ActivityManager::goToBoot() { replaceActivity(std::make_unique<BootActivity>(renderer, mappedInput)); }

void ActivityManager::waitForBootAnimation() {
  while (currentActivity && !currentActivity->isBootAnimationComplete()) {
    loop();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style) {
  replaceActivity(std::make_unique<FullScreenMessageActivity>(renderer, mappedInput, std::move(message), style));
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem, bool inheritCurrentTile) {
  if (inheritCurrentTile && initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "RecentBooks") {
      initialMenuItem = HomeMenuItem::RECENTS;
    } else if (activityName == "OpdsBookBrowser" || activityName == "OpdsServerList") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "CrossPointWebServer") {
      initialMenuItem = HomeMenuItem::FILE_TRANSFER;
    } else if (activityName == "Review") {
      initialMenuItem = HomeMenuItem::REVIEW;
    } else if (activityName == "ReadingManagement" || activityName == "ReadingStats" ||
               activityName == "ReadingPlans" || activityName == "ReadingPlanEdit" || activityName == "FreeTimeList" ||
               activityName == "FreeTimeEdit") {
      initialMenuItem = HomeMenuItem::MANAGEMENT;
    } else if (activityName == "Markets") {
      initialMenuItem = HomeMenuItem::MARKETS;
    } else if (activityName == "WeRead") {
      initialMenuItem = HomeMenuItem::WEREAD;
    } else if (activityName == "Voice") {
      initialMenuItem = HomeMenuItem::VOICE;
    } else if (activityName == "PigeonDevices" || activityName == "PigeonConversation") {
      initialMenuItem = HomeMenuItem::PIGEON;
    } else if (activityName == "Settings") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    }
  }
  replaceActivity(std::make_unique<HomeActivity>(renderer, mappedInput, initialMenuItem));
}
void ActivityManager::goToCrashReport() { replaceActivity(std::make_unique<CrashActivity>(renderer, mappedInput)); }

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

bool ActivityManager::preventAutoSleep() const { return currentActivity && currentActivity->preventAutoSleep(); }

bool ActivityManager::suppressPowerSleep() const { return currentActivity && currentActivity->suppressPowerSleep(); }

bool ActivityManager::allowVoiceWake() const {
  return currentActivity != nullptr && currentActivity->allowVoiceWake() && currentActivity->isBootAnimationComplete();
}

bool ActivityManager::triggerWakeVoice() {
  if (!allowVoiceWake() || preventAutoUpdate()) return false;
  if (pendingActivity || pendingAction != PendingAction::None) return false;
  auto voice = makeUniqueNoThrow<VoiceActivity>(renderer, mappedInput);
  if (!voice) {
    LOG_ERR("WAKE", "OOM: wake voice activity");
    return false;
  }
  // Pushing keeps the reader/home screen on the stack; Back or auto-exit
  // returns to it. The capture starts on the first loop tick, no key needed.
  // An overlay keeps the current screen in the framebuffer and draws only a
  // small REC / done indicator on top of it.
  voice->setOverlayMode(true);
  voice->setAutoStartCapture(true);
  pushActivity(std::move(voice));
  return true;
}

bool ActivityManager::preventAutoUpdate() const { return currentActivity && currentActivity->preventAutoUpdate(); }

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

bool ActivityManager::isTopReaderActivity() const { return currentActivity && currentActivity->isReaderActivity(); }

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

bool ActivityManager::isRendering() const {
  return renderingMutex != nullptr && xSemaphoreGetMutexHolder(renderingMutex) != nullptr;
}

namespace {
// Maps a current activity's class name to the twin `reader.screen` token. Only
// the readers matter for executor preconditions ("reader"), but the other
// values keep the projection human-readable and match the design doc.
const char* twinScreenForActivity(const char* name) {
  if (name == nullptr || name[0] == '\0') return "unknown";
  if (std::strcmp(name, "EpubReader") == 0 || std::strcmp(name, "TxtReader") == 0) return "reader";
  if (std::strcmp(name, "EpubReaderMenu") == 0) return "reader_menu";
  if (std::strcmp(name, "Voice") == 0) return "voice";
  if (std::strcmp(name, "Calendar") == 0) return "calendar";
  if (std::strcmp(name, "Home") == 0) return "home";
  if (std::strcmp(name, "Settings") == 0) return "settings";
  if (std::strcmp(name, "FileBrowser") == 0 || std::strcmp(name, "OpdsBookBrowser") == 0 ||
      std::strcmp(name, "OpdsServerList") == 0 || std::strcmp(name, "OpdsSettings") == 0) {
    return "files";
  }
  if (std::strcmp(name, "RecentBooks") == 0) return "recents";
  if (std::strcmp(name, "Review") == 0) return "review";
  if (std::strcmp(name, "ReadingManagement") == 0 || std::strcmp(name, "ReadingStats") == 0 ||
      std::strcmp(name, "ReadingPlans") == 0 || std::strcmp(name, "ReadingPlanEdit") == 0 ||
      std::strcmp(name, "FreeTimeList") == 0 || std::strcmp(name, "FreeTimeEdit") == 0) {
    return "management";
  }
  if (std::strcmp(name, "WeRead") == 0) return "weread";
  if (std::strcmp(name, "Markets") == 0) return "markets";
  if (std::strcmp(name, "AiHub") == 0) return "ai";
  if (std::strcmp(name, "AiImage") == 0) return "ai_image";
  if (std::strcmp(name, "Meeting") == 0) return "meeting";
  if (std::strcmp(name, "Multimedia") == 0) return "multimedia";
  if (std::strcmp(name, "MediaPlayer") == 0) return "media_player";
  if (std::strcmp(name, "CrossPointWebServer") == 0) return "transfer";
  if (std::strcmp(name, "PigeonDevices") == 0 || std::strcmp(name, "PigeonConversation") == 0) return "pigeon";
  if (std::strcmp(name, "Boot") == 0) return "boot";
  if (std::strcmp(name, "Sleep") == 0) return "sleep";
  return "other";
}

enum class UiOpenKind : uint8_t {
  Unknown,
  Invalid,
  Home,
  Settings,
  SettingsTab,
  Files,
  Recents,
  Review,
  Calendar,
  Management,
  WeRead,
  Markets,
  Ai,
  Voice,
  Multimedia,
  Transfer,
  Pigeon,
  ReaderMenu,
};

struct UiOpenSpec {
  UiOpenKind kind = UiOpenKind::Unknown;
  int category = -1;
};

UiOpenSpec parseUiOpenTarget(const char* target) {
  UiOpenSpec spec;
  if (target == nullptr || target[0] == '\0') {
    spec.kind = UiOpenKind::Invalid;
    return spec;
  }
  auto eq = [target](const char* value) { return std::strcmp(target, value) == 0; };
  if (eq("home") || eq("go_home") || eq("app.go_home")) {
    spec.kind = UiOpenKind::Home;
  } else if (eq("settings") || eq("app.open_settings")) {
    spec.kind = UiOpenKind::Settings;
  } else if (std::strncmp(target, "settings.", 9) == 0 || std::strncmp(target, "settings:", 9) == 0) {
    const int category = TwinSettings::deviceCategoryIndex(target + 9);
    if (category < 0) {
      spec.kind = UiOpenKind::Invalid;
    } else {
      spec.kind = UiOpenKind::SettingsTab;
      spec.category = category;
    }
  } else if (eq("files") || eq("file_browser") || eq("browse_files") || eq("app.open_files")) {
    spec.kind = UiOpenKind::Files;
  } else if (eq("recents") || eq("recent_books") || eq("app.open_recents")) {
    spec.kind = UiOpenKind::Recents;
  } else if (eq("review") || eq("review_today") || eq("vocabulary") || eq("app.open_review")) {
    spec.kind = UiOpenKind::Review;
  } else if (eq("calendar") || eq("app.open_calendar")) {
    spec.kind = UiOpenKind::Calendar;
  } else if (eq("management") || eq("reading_management") || eq("app.open_management")) {
    spec.kind = UiOpenKind::Management;
  } else if (eq("weread") || eq("app.open_weread")) {
    spec.kind = UiOpenKind::WeRead;
  } else if (eq("markets") || eq("app.open_markets")) {
    spec.kind = UiOpenKind::Markets;
  } else if (eq("ai") || eq("ai_hub") || eq("ai_assistant") || eq("app.open_ai")) {
    spec.kind = UiOpenKind::Ai;
  } else if (eq("voice") || eq("app.open_voice")) {
    spec.kind = UiOpenKind::Voice;
  } else if (eq("multimedia") || eq("app.open_multimedia")) {
    spec.kind = UiOpenKind::Multimedia;
  } else if (eq("transfer") || eq("file_transfer") || eq("app.open_transfer")) {
    spec.kind = UiOpenKind::Transfer;
  } else if (eq("pigeon") || eq("app.open_pigeon")) {
    spec.kind = UiOpenKind::Pigeon;
  } else if (eq("reader_menu") || eq("reader.menu")) {
    spec.kind = UiOpenKind::ReaderMenu;
  }
  return spec;
}
}  // namespace

void ActivityManager::twinCollectState(DeviceTwin::StateData& state) {
  DeviceTwin::copyUtf8(state.device.firmwareVersion, sizeof(state.device.firmwareVersion), CROSSPOINT_VERSION);
#if defined(ONEPAGE_S3)
  DeviceTwin::copyAscii(state.device.board, sizeof(state.device.board), "ONEPAGE_S3");
#elif defined(ONEPAGE_C61)
  DeviceTwin::copyAscii(state.device.board, sizeof(state.device.board), "ONEPAGE_C61");
#else
  DeviceTwin::copyAscii(state.device.board, sizeof(state.device.board), "ESP32");
#endif

  // Never fabricate a Wi-Fi connection: the twin connection only exists while
  // the radio is already up, and we report what the stack says right now.
  DeviceTwin::copyAscii(state.device.wifi, sizeof(state.device.wifi),
                        WiFi.status() == WL_CONNECTED ? "connected" : "disconnected");

  state.device.batteryPercent = static_cast<int>(powerManager.getBatteryPercentage());
  DeviceTwin::copyAscii(state.device.audioState, sizeof(state.device.audioState), "idle");

  // Constant device capabilities. `tts` reflects the board's speaker.
  state.setCapability("voice_wake", false);
  state.setCapability("local_cancel", true);
  state.setCapability("tts", BOARD_HAS_SPEAKER != 0);
  state.setCapability("reader_navigation", true);
  state.setCapability("passage_query", true);

  if (currentActivity) {
    // When the Voice overlay is on top, the projection describes the screen
    // underneath (reader/home/...) plus the overlay's audio state. Otherwise
    // the relay would reject reader commands while the overlay is open.
    Activity* base = twinNavTarget();
    if (base != nullptr && base != currentActivity.get()) {
      DeviceTwin::copyAscii(state.reader.screen, sizeof(state.reader.screen),
                            twinScreenForActivity(base->name.c_str()));
      base->twinCollectState(state);
      currentActivity->twinCollectState(state);
    } else {
      DeviceTwin::copyAscii(state.reader.screen, sizeof(state.reader.screen),
                            twinScreenForActivity(currentActivity->name.c_str()));
      currentActivity->twinCollectState(state);
    }
  } else {
    DeviceTwin::copyAscii(state.reader.screen, sizeof(state.reader.screen), "unknown");
  }

  state.ui = DeviceTwin::UiInfo{};
  state.settings = DeviceTwin::SettingsInfo{};
  Activity* uiBase = twinNavTarget();
  if (uiBase != nullptr) {
    twinUiInfo(state.ui);
    uiBase->twinSettingsInfo(state.settings);
  } else {
    DeviceTwin::copyAscii(state.ui.screen, sizeof(state.ui.screen), "unknown");
  }
}

Activity* ActivityManager::twinNavTarget() const {
  if (currentActivity == nullptr) return nullptr;
  if (currentActivity->name == "Voice" && !stackActivities.empty()) return stackActivities.back().get();
  return currentActivity.get();
}

bool ActivityManager::twinNavigate(const DeviceTwin::NavigationRequest& request) {
  Activity* target = twinNavTarget();
  return target != nullptr && target->twinNavigate(request);
}

DeviceTwin::NavigationPoll ActivityManager::twinPollNavigation(const DeviceTwin::NavigationRequest& request,
                                                               uint32_t settledFrames) {
  Activity* target = twinNavTarget();
  if (target == nullptr) return DeviceTwin::NavigationPoll::Failed;
  return target->twinPollNavigation(request, settledFrames);
}

void ActivityManager::twinCancelNavigation() {
  Activity* target = twinNavTarget();
  if (target != nullptr) target->twinCancelNavigation();
}

bool ActivityManager::twinOpenCalendar() { return twinOpenAction("app.open_calendar"); }

bool ActivityManager::twinGoHome() { return twinOpenAction("app.go_home"); }

namespace {
std::string normalizeTwinMatchText(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    // Drop the common possessive particle "的" (E7 9A 84) so "周杰伦的晴天"
    // matches "周杰伦 - 晴天" after punctuation is removed.
    if (c == 0xE7 && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0x9A &&
        static_cast<unsigned char>(text[i + 2]) == 0x84) {
      i += 3;
      continue;
    }
    if (c >= 0x80) {
      out.push_back(static_cast<char>(c));
    } else if (std::isalnum(c) != 0) {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
    ++i;
  }
  return out;
}

int twinFuzzyScore(const std::string& query, const std::string& candidate) {
  if (query.empty() || candidate.empty()) return 99;
  if (candidate == query) return 0;
  if (candidate.rfind(query, 0) == 0) return 1;
  if (candidate.find(query) != std::string::npos) return 2;
  if (query.find(candidate) != std::string::npos) return 3;
  size_t qi = 0;
  for (const char c : candidate) {
    if (qi < query.size() && c == query[qi]) ++qi;
  }
  return qi == query.size() ? 4 : 99;
}

std::string baseNameOfPath(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string stemOfPath(const std::string& path) {
  const std::string name = baseNameOfPath(path);
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}

bool hasBookFileExtension(const std::string& path) {
  return FsHelpers::hasEpubExtension(path) || FsHelpers::hasXtcExtension(path) || FsHelpers::hasTxtExtension(path) ||
         FsHelpers::hasMarkdownExtension(path);
}

struct ResolvedBook {
  std::string path;
  std::string title;
};

bool resolveLocalBook(const char* query, ResolvedBook& out) {
  out = ResolvedBook{};
  if (query == nullptr || query[0] == '\0') return false;
  const std::string q = normalizeTwinMatchText(query);
  if (q.empty()) return false;

  // Recent books carry parsed metadata titles, so prefer them (most-recent
  // first) before falling back to scanning the SD card.
  int bestScore = 99;
  for (const RecentBook& book : RECENT_BOOKS.getBooks()) {
    if (book.path.empty()) continue;
    int score = 99;
    if (!book.title.empty()) score = std::min(score, twinFuzzyScore(q, normalizeTwinMatchText(book.title)));
    score = std::min(score, twinFuzzyScore(q, normalizeTwinMatchText(stemOfPath(book.path))));
    score = std::min(score, twinFuzzyScore(q, normalizeTwinMatchText(baseNameOfPath(book.path))));
    if (score < bestScore) {
      bestScore = score;
      out.path = book.path;
      out.title = book.title.empty() ? stemOfPath(book.path) : book.title;
      if (score == 0) break;
    }
  }
  if (bestScore < 99) return true;

  // Bounded breadth-first SD scan for local books not in the recent list.
  struct ScanDir {
    std::string path;
    int depth = 0;
  };
  std::vector<ScanDir> dirs;
  dirs.push_back({"/", 0});
  std::string bestPath;
  size_t scanned = 0;
  constexpr size_t kMaxScannedFiles = 600;
  constexpr size_t kMaxScanDirs = 64;
  constexpr int kMaxScanDepth = 4;
  while (!dirs.empty() && scanned < kMaxScannedFiles) {
    ScanDir current = dirs.back();
    dirs.pop_back();
    auto dir = Storage.open(current.path.c_str());
    if (!dir || !dir.isDirectory()) continue;
    dir.rewindDirectory();
    char name[128];
    while (scanned < kMaxScannedFiles) {
      auto entry = dir.openNextFile();
      if (!entry) break;
      const size_t nameLen = entry.getName(name, sizeof(name));
      if (nameLen == 0 || name[0] == '.') continue;
      std::string child = current.path;
      if (child.empty() || child.back() != '/') child += '/';
      child += name;
      if (entry.isDirectory()) {
        if (current.depth < kMaxScanDepth && dirs.size() < kMaxScanDirs) {
          dirs.push_back({std::move(child), current.depth + 1});
        }
        continue;
      }
      ++scanned;
      if (!hasBookFileExtension(child)) continue;
      const int score = std::min(twinFuzzyScore(q, normalizeTwinMatchText(stemOfPath(child))),
                                 twinFuzzyScore(q, normalizeTwinMatchText(baseNameOfPath(child))));
      if (score < bestScore) {
        bestScore = score;
        bestPath = child;
        if (score == 0) break;
      }
    }
    dir.close();
    if (bestScore == 0) break;
  }
  if (bestScore >= 99) return false;
  out.path = bestPath;
  out.title = stemOfPath(bestPath);
  if (FsHelpers::hasEpubExtension(bestPath) || FsHelpers::hasXtcExtension(bestPath)) {
    const RecentBook meta = RECENT_BOOKS.getDataFromBook(bestPath);
    if (!meta.title.empty()) out.title = meta.title;
  }
  return true;
}
}  // namespace

bool ActivityManager::enqueueTwinAction(const char* action, int32_t mediaIndex, const char* query, const char* path) {
  if (action == nullptr || action[0] == '\0') return false;
  if (pendingTwinActionCount >= kMaxPendingTwinActions) return false;
  PendingTwinAction& slot = pendingTwinActions[pendingTwinActionCount++];
  slot = PendingTwinAction{};
  std::snprintf(slot.action, sizeof(slot.action), "%s", action);
  slot.mediaIndex = mediaIndex;
  DeviceTwin::copyUtf8(slot.query, sizeof(slot.query), query != nullptr ? query : "");
  DeviceTwin::copyUtf8(slot.path, sizeof(slot.path), path != nullptr ? path : "");
  return true;
}

bool ActivityManager::enqueueTwinUiAction(const char* action, const char* target, const char* item, int32_t index,
                                          bool hasItem, bool hasIndex) {
  if (action == nullptr || action[0] == '\0') return false;
  if (pendingTwinActionCount >= kMaxPendingTwinActions) return false;
  PendingTwinAction& slot = pendingTwinActions[pendingTwinActionCount++];
  slot = PendingTwinAction{};
  std::snprintf(slot.action, sizeof(slot.action), "%s", action);
  DeviceTwin::copyUtf8(slot.target, sizeof(slot.target), target != nullptr ? target : "");
  DeviceTwin::copyUtf8(slot.item, sizeof(slot.item), item != nullptr ? item : "");
  slot.index = index;
  slot.hasItem = hasItem;
  slot.hasIndex = hasIndex;
  return true;
}

bool ActivityManager::twinOpenAction(const char* action) {
  if (action == nullptr || action[0] == '\0') return false;
  const bool readerAction = std::strncmp(action, "reader.", 7) == 0;
  if (currentActivity != nullptr && currentActivity->name == "Voice") {
    // Reader operations need the reader underneath the overlay; reject before
    // deferring when there is no EPUB reader on the stack.
    if (readerAction) {
      Activity* target = twinNavTarget();
      if (target == nullptr || target->name != "EpubReader") return false;
      if (!target->twinCanOpenReaderAction(action)) return false;
    }
    return enqueueTwinAction(action);
  }
  return applyTwinOpenAction(action);
}

DeviceTwin::MediaPlayStatus ActivityManager::twinMediaPlay(int index, DeviceTwin::MediaPlayInfo& info) {
  info = DeviceTwin::MediaPlayInfo{};
  info.trackIndex = static_cast<int32_t>(index);
#if defined(ONEPAGE_S3)
  std::vector<std::string> tracks;
  MusicLibrary::loadTracks(tracks);
  info.hasTrackCount = true;
  info.trackCount = static_cast<int32_t>(tracks.size());
  if (tracks.empty()) return DeviceTwin::MediaPlayStatus::NotAvailable;
  if (index < 0 || index >= static_cast<int>(tracks.size())) return DeviceTwin::MediaPlayStatus::OutOfRange;
  DeviceTwin::copyUtf8(info.trackTitle, sizeof(info.trackTitle), MusicLibrary::stemOf(tracks[index]).c_str());
  if (currentActivity != nullptr && currentActivity->name == "Voice") {
    if (!enqueueTwinAction("media.play", index)) return DeviceTwin::MediaPlayStatus::NotAvailable;
  } else {
    if (!goToMultimedia(index)) return DeviceTwin::MediaPlayStatus::NotAvailable;
  }
  return DeviceTwin::MediaPlayStatus::Ok;
#else
  return DeviceTwin::MediaPlayStatus::NotAvailable;
#endif
}

DeviceTwin::MediaPlayStatus ActivityManager::twinMediaPlayQuery(const char* query, DeviceTwin::MediaPlayInfo& info) {
  info = DeviceTwin::MediaPlayInfo{};
  info.trackIndex = -1;
#if defined(ONEPAGE_S3)
  if (query == nullptr || query[0] == '\0') return DeviceTwin::MediaPlayStatus::NotFound;
  std::vector<std::string> tracks;
  MusicLibrary::loadTracks(tracks);
  info.hasTrackCount = true;
  info.trackCount = static_cast<int32_t>(tracks.size());
  if (tracks.empty()) return DeviceTwin::MediaPlayStatus::NotAvailable;
  const int index = MusicLibrary::findTrackIndex(tracks, query);
  if (index < 0) return DeviceTwin::MediaPlayStatus::NotFound;
  info.trackIndex = index;
  DeviceTwin::copyUtf8(info.trackTitle, sizeof(info.trackTitle), MusicLibrary::stemOf(tracks[index]).c_str());
  if (currentActivity != nullptr && currentActivity->name == "Voice") {
    if (!enqueueTwinAction("media.play", index)) return DeviceTwin::MediaPlayStatus::NotAvailable;
  } else {
    if (!goToMultimedia(index)) return DeviceTwin::MediaPlayStatus::NotAvailable;
  }
  return DeviceTwin::MediaPlayStatus::Ok;
#else
  (void)query;
  return DeviceTwin::MediaPlayStatus::NotAvailable;
#endif
}

DeviceTwin::BookOpenStatus ActivityManager::twinOpenBook(const char* query, DeviceTwin::BookOpenInfo& info) {
  info = DeviceTwin::BookOpenInfo{};
  ResolvedBook resolved;
  if (!resolveLocalBook(query, resolved)) return DeviceTwin::BookOpenStatus::NotFound;
  DeviceTwin::copyUtf8(info.bookTitle, sizeof(info.bookTitle), resolved.title.c_str());
  if (currentActivity != nullptr && currentActivity->name == "Voice") {
    if (!enqueueTwinAction("app.open_book", 0, query, resolved.path.c_str())) {
      return DeviceTwin::BookOpenStatus::NotAvailable;
    }
  } else {
    goToReader(resolved.path);
  }
  return DeviceTwin::BookOpenStatus::Ok;
}

bool ActivityManager::applyTwinOpenAction(const char* action, int32_t mediaIndex, const char* query, const char* path) {
  if (std::strcmp(action, "app.open_book") == 0) {
    if (path != nullptr && path[0] != '\0') {
      goToReader(path);
      return true;
    }
    ResolvedBook resolved;
    if (!resolveLocalBook(query, resolved)) return false;
    goToReader(resolved.path);
    return true;
  }
  if (std::strcmp(action, "app.open_calendar") == 0) return goToCalendar();
  if (std::strcmp(action, "app.go_home") == 0) {
    goHome();
    return true;
  }
  if (std::strcmp(action, "media.play") == 0) return goToMultimedia(mediaIndex);
  if (std::strncmp(action, "reader.", 7) == 0) {
    Activity* target = twinNavTarget();
    if (target == nullptr || target->name != "EpubReader") return false;
    return target->twinOpenReaderAction(action);
  }
  if (std::strcmp(action, "app.open_settings") == 0) {
    goToSettings();
  } else if (std::strcmp(action, "app.open_files") == 0) {
    goToFileBrowser();
  } else if (std::strcmp(action, "app.open_recents") == 0) {
    goToRecentBooks();
  } else if (std::strcmp(action, "app.open_review") == 0) {
    // The Reader menu's "生字词" pushes the review screen on top of the
    // reader (EpubReaderActivity::onReaderMenuConfirm) so Back returns to the
    // same page. Keep that stack when the voice action arrives during reading;
    // from Home or any other screen replace as before.
    Activity* target = twinNavTarget();
    if (target != nullptr && target->name == "EpubReader") {
      pushActivity(std::make_unique<ReviewActivity>(renderer, mappedInput));
    } else {
      goToReview();
    }
  } else if (std::strcmp(action, "app.open_management") == 0) {
    goToReadingManagement();
  } else if (std::strcmp(action, "app.open_weread") == 0) {
    goToWeRead();
  } else if (std::strcmp(action, "app.open_markets") == 0) {
    goToMarkets();
  } else if (std::strcmp(action, "app.open_ai") == 0) {
    goToAiAssistant();
  } else if (std::strcmp(action, "app.open_voice") == 0) {
    goToVoice();
  } else if (std::strcmp(action, "app.open_multimedia") == 0) {
    return goToMultimedia();
  } else if (std::strcmp(action, "app.open_transfer") == 0) {
    goToFileTransfer();
  } else if (std::strcmp(action, "app.open_pigeon") == 0) {
    goToPigeon();
  } else {
    return false;
  }
  return true;
}

bool ActivityManager::twinStopPlayback() {
  if (currentActivity != nullptr && currentActivity->twinStopPlayback()) return true;
  if (currentActivity != nullptr && currentActivity->name == "Voice" && !stackActivities.empty()) {
    return stackActivities.back()->twinStopPlayback();
  }
  return false;
}

// ── Digital-twin ui/settings hooks ─────────────────────────────────────────

bool ActivityManager::twinUiInfo(DeviceTwin::UiInfo& info) {
  Activity* target = twinNavTarget();
  if (target == nullptr) return false;
  info = DeviceTwin::UiInfo{};
  if (!target->twinUiInfo(info)) {
    info = DeviceTwin::UiInfo{};
  }
  DeviceTwin::copyAscii(info.screen, sizeof(info.screen), twinScreenForActivity(target->name.c_str()));
  return true;
}

DeviceTwin::UiActionStatus ActivityManager::twinUiList(int32_t page, int32_t count, DeviceTwin::UiListPage& out) {
  Activity* target = twinNavTarget();
  if (target == nullptr) return DeviceTwin::UiActionStatus::NotAvailable;
  return target->twinUiList(page, count, out);
}

DeviceTwin::UiActionStatus ActivityManager::twinUiOpen(const char* target) {
  if (target == nullptr || target[0] == '\0') return DeviceTwin::UiActionStatus::InvalidParams;
  Activity* nav = twinNavTarget();
  if (nav != nullptr) {
    const DeviceTwin::UiActionStatus local = nav->twinUiOpenTarget(target);
    if (local == DeviceTwin::UiActionStatus::Ok || local == DeviceTwin::UiActionStatus::InvalidParams) return local;
  }
  const UiOpenSpec spec = parseUiOpenTarget(target);
  if (spec.kind == UiOpenKind::Invalid) return DeviceTwin::UiActionStatus::InvalidParams;
  if (spec.kind == UiOpenKind::Unknown) return DeviceTwin::UiActionStatus::NotAvailable;
  if (currentActivity != nullptr && currentActivity->name == "Voice") {
    if (!enqueueTwinUiAction("ui.open", target, nullptr, 0, false, false)) {
      return DeviceTwin::UiActionStatus::NotAvailable;
    }
    return DeviceTwin::UiActionStatus::Ok;
  }
  return applyUiOpenTargetNow(target);
}

DeviceTwin::UiActionStatus ActivityManager::applyUiOpenTargetNow(const char* target) {
  const UiOpenSpec spec = parseUiOpenTarget(target);
  if (spec.kind == UiOpenKind::Invalid) return DeviceTwin::UiActionStatus::InvalidParams;
  if (spec.kind == UiOpenKind::Unknown) return DeviceTwin::UiActionStatus::NotAvailable;
  switch (spec.kind) {
    case UiOpenKind::Home:
      if (currentActivity != nullptr && currentActivity->name == "Home" && !pendingActivity &&
          pendingAction == PendingAction::None) {
        return DeviceTwin::UiActionStatus::Ok;
      }
      goHome();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Settings:
      replaceActivity(std::make_unique<SettingsActivity>(renderer, mappedInput));
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::SettingsTab:
      replaceActivity(std::make_unique<SettingsActivity>(renderer, mappedInput, false, spec.category));
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Files:
      goToFileBrowser();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Recents:
      goToRecentBooks();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Review: {
      Activity* targetActivity = twinNavTarget();
      if (targetActivity != nullptr && targetActivity->name == "EpubReader") {
        pushActivity(std::make_unique<ReviewActivity>(renderer, mappedInput));
      } else {
        goToReview();
      }
      return DeviceTwin::UiActionStatus::Ok;
    }
    case UiOpenKind::Calendar:
      return goToCalendar() ? DeviceTwin::UiActionStatus::Ok : DeviceTwin::UiActionStatus::NotAvailable;
    case UiOpenKind::Management:
      goToReadingManagement();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::WeRead:
      goToWeRead();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Markets:
      goToMarkets();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Ai:
      goToAiAssistant();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Voice:
      goToVoice();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Multimedia:
      return goToMultimedia() ? DeviceTwin::UiActionStatus::Ok : DeviceTwin::UiActionStatus::NotAvailable;
    case UiOpenKind::Transfer:
      goToFileTransfer();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::Pigeon:
      goToPigeon();
      return DeviceTwin::UiActionStatus::Ok;
    case UiOpenKind::ReaderMenu: {
      Activity* targetActivity = twinNavTarget();
      if (targetActivity == nullptr || !targetActivity->twinOpenReaderAction("reader.open_menu")) {
        return DeviceTwin::UiActionStatus::NotAvailable;
      }
      return DeviceTwin::UiActionStatus::Ok;
    }
    case UiOpenKind::Unknown:
    case UiOpenKind::Invalid:
    default:
      return DeviceTwin::UiActionStatus::NotAvailable;
  }
}

DeviceTwin::UiActionStatus ActivityManager::twinUiSelect(const char* item, bool hasItem, int32_t index, bool hasIndex) {
  if (currentActivity != nullptr && currentActivity->name == "Voice") {
    if (!enqueueTwinUiAction("ui.select", nullptr, item, index, hasItem, hasIndex)) {
      return DeviceTwin::UiActionStatus::NotAvailable;
    }
    return DeviceTwin::UiActionStatus::Ok;
  }
  return applyUiSelectNow(item, hasItem, index, hasIndex);
}

DeviceTwin::UiActionStatus ActivityManager::applyUiSelectNow(const char* item, bool hasItem, int32_t index,
                                                             bool hasIndex) {
  Activity* target = twinNavTarget();
  if (target == nullptr) return DeviceTwin::UiActionStatus::NotAvailable;
  return target->twinUiSelect(item, hasItem, index, hasIndex);
}

DeviceTwin::UiActionStatus ActivityManager::twinUiBack() {
  if (currentActivity != nullptr && currentActivity->name == "Voice") {
    if (!enqueueTwinUiAction("ui.back", nullptr, nullptr, 0, false, false)) {
      return DeviceTwin::UiActionStatus::NotAvailable;
    }
    return DeviceTwin::UiActionStatus::Ok;
  }
  return applyUiBackNow();
}

DeviceTwin::UiActionStatus ActivityManager::applyUiBackNow() {
  Activity* target = twinNavTarget();
  if (target == nullptr) return DeviceTwin::UiActionStatus::NotAvailable;
  return target->twinUiBack();
}

DeviceTwin::SettingStatus ActivityManager::twinSettingsList(const char* category, int32_t page, int32_t count,
                                                            DeviceTwin::SettingListPage& out) {
  return TwinSettings::list(category, page, count, out);
}

DeviceTwin::SettingStatus ActivityManager::twinSettingsGet(const char* key, DeviceTwin::SettingDetailInfo& out) {
  return TwinSettings::get(key, out);
}

DeviceTwin::SettingStatus ActivityManager::twinSettingsSet(const char* key, const DeviceTwin::SettingValueRef& value,
                                                           DeviceTwin::SettingDetailInfo& out, bool& changed) {
  const DeviceTwin::SettingStatus status = TwinSettings::set(key, value, out, changed);
  if (status == DeviceTwin::SettingStatus::Ok && changed) {
    Activity* target = twinNavTarget();
    if (target != nullptr) target->twinOnSettingsChanged();
    if (currentActivity != nullptr && currentActivity.get() != target) currentActivity->twinOnSettingsChanged();
  }
  return status;
}

void ActivityManager::requestUpdate(bool immediate) {
  if (immediate) {
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    requestedUpdate = true;
  }
}
void ActivityManager::requestUpdateAndWait() {
  if (!renderTaskHandle) {
    return;
  }

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerMux);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  auto mutexHolder = xSemaphoreGetMutexHolder(renderingMutex);
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  bool holdingRenderLock = (mutexHolder == currTaskHandler);
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
  }
  taskEXIT_CRITICAL(&activityManagerMux);

  // Render task cannot call requestUpdateAndWait() or it will cause a deadlock
  assert(!isRenderTask && "Render task cannot call requestUpdateAndWait()");

  // There should never be the case where 2 tasks are waiting for a render at the same time
  assert(!alreadyWaiting && "Already waiting for a render to complete");

  // Cannot call while holding RenderLock or it will cause a deadlock
  assert(!holdingRenderLock && "Cannot call requestUpdateAndWait() while holding RenderLock");

  xTaskNotify(renderTaskHandle, 1, eIncrement);
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

// RenderLock

RenderLock::RenderLock() {
  // Reentrant take: the render task already owns the mutex for the whole
  // render() call, and progress hooks inside a build (OpenBookProgress
  // report/finish, any nested RenderLock) run on that same task. FreeRTOS
  // mutexes are non-recursive — a second take would self-deadlock the render
  // task forever (observed: cold open frozen at the 40% popup). Same-task
  // re-entry therefore just joins the existing ownership; only the outermost
  // instance gives the mutex back.
  if (xSemaphoreGetMutexHolder(activityManager.renderingMutex) == xTaskGetCurrentTaskHandle()) {
    isOwned = false;
  } else {
    // The render task is subscribed to the task watchdog. A long activity
    // transition on the main task can hold the render lock for seconds while
    // it opens a book or rebuilds a section; feed the watchdog while waiting
    // instead of resetting the device.
    while (xSemaphoreTake(activityManager.renderingMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
      if (esp_task_wdt_status(nullptr) == ESP_OK) esp_task_wdt_reset();
    }
    isOwned = true;
  }
  isLocked = true;
}

RenderLock::RenderLock([[maybe_unused]] Activity&) {
  if (xSemaphoreGetMutexHolder(activityManager.renderingMutex) == xTaskGetCurrentTaskHandle()) {
    isOwned = false;
  } else {
    while (xSemaphoreTake(activityManager.renderingMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
      if (esp_task_wdt_status(nullptr) == ESP_OK) esp_task_wdt_reset();
    }
    isOwned = true;
  }
  isLocked = true;
}

RenderLock::~RenderLock() {
  if (isLocked && isOwned) {
    xSemaphoreGive(activityManager.renderingMutex);
  }
  isLocked = false;
}

void RenderLock::unlock() {
  if (isLocked && isOwned) {
    xSemaphoreGive(activityManager.renderingMutex);
  }
  isLocked = false;
}

/**
 *
 * Checks if renderingMutex is busy.
 *
 * @return true if renderingMutex is busy, otherwise false.
 *
 */
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingMutex, NULL, 0) != pdTRUE; };
