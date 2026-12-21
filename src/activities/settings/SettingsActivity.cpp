#include "SettingsActivity.h"

#include <GfxRenderer.h>
#include <Logging.h>
#include <WifiIdleManager.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "AiSyncActivity.h"
#include "BoardFeatures.h"
#include "ButtonRemapActivity.h"
#if defined(ONEPAGE_C61) && defined(CONFIG_BT_ENABLED)
#include "BlePageTurnerActivity.h"
#include "bluetooth/BleHidHost.h"
#endif
#include "ClearCacheActivity.h"
#include "CrossPointSettings.h"
#include "FontDownloadActivity.h"
#include "FontSelectionActivity.h"
#include "KOReaderSettingsActivity.h"
#include "LanguageSelectActivity.h"
#include "MappedInputManager.h"
#include "OpdsServerListActivity.h"
#include "OtaUpdateActivity.h"
#include "SdCardFontSystem.h"
#include "SdFirmwareUpdateActivity.h"
#include "SettingsList.h"
#include "StatusBarSettingsActivity.h"
#include "TwinSettings.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/IntervalSelectionActivity.h"
#include "activities/util/KeyTestActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

const StrId SettingsActivity::categoryNames[categoryCount] = {StrId::STR_CAT_DISPLAY, StrId::STR_CAT_READER,
                                                              StrId::STR_CAT_CONTROLS, StrId::STR_CAT_SYSTEM};

void SettingsActivity::rebuildSettingsLists() {
  displaySettings.clear();
  readerSettings.clear();
  controlsSettings.clear();
  systemSettings.clear();

  // Pick up any fonts uploaded/deleted over the web server since the last
  // reader activity ran — otherwise the font-family picker shows stale list.
  sdFontSystem.refreshIfDirty();

  keyedSettingCount = 0;
  for (auto& setting : getSettingsList(&sdFontSystem.registry())) {
    if (setting.key != nullptr) ++keyedSettingCount;
    if (setting.category == StrId::STR_NONE_OPT) continue;
    if (setting.category == StrId::STR_CAT_DISPLAY) {
      displaySettings.push_back(setting);
    } else if (setting.category == StrId::STR_CAT_READER) {
      readerSettings.push_back(setting);
    } else if (setting.category == StrId::STR_CAT_CONTROLS) {
      if (setting.valuePtr == &CrossPointSettings::pwrBtnFootnoteBack &&
          SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::FOOTNOTES) {
        continue;
      }
      controlsSettings.push_back(setting);
    } else if (setting.category == StrId::STR_CAT_SYSTEM) {
      systemSettings.push_back(setting);
    }
  }

  // Append device-only ACTION items
  controlsSettings.insert(controlsSettings.begin(),
                          SettingInfo::Action(StrId::STR_REMAP_FRONT_BUTTONS, SettingAction::RemapFrontButtons));
#if defined(ONEPAGE_C61) && defined(CONFIG_BT_ENABLED)
  controlsSettings.push_back(SettingInfo::Toggle(StrId::STR_BLE_PAGE_TURNER, &CrossPointSettings::blePageTurnerOn));
#endif
  systemSettings.push_back(SettingInfo::Action(StrId::STR_WIFI_NETWORKS, SettingAction::Network));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_KOREADER_SYNC, SettingAction::KOReaderSync));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_AI_SYNC, SettingAction::AiSync));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_OPDS_SERVERS, SettingAction::OPDSBrowser));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_CLEAR_READING_CACHE, SettingAction::ClearCache));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_KEY_TEST, SettingAction::KeyTest));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_CHECK_UPDATES, SettingAction::CheckForUpdates));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_SD_FIRMWARE_UPDATE, SettingAction::SdFirmwareUpdate));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_LANGUAGE, SettingAction::Language));
  // Insert "Manage Fonts" right after the font family setting so users discover it naturally
  readerSettings.insert(readerSettings.begin() + 1,
                        SettingInfo::Action(StrId::STR_MANAGE_FONTS, SettingAction::DownloadFonts));
  readerSettings.push_back(SettingInfo::Action(StrId::STR_CUSTOMISE_STATUS_BAR, SettingAction::CustomiseStatusBar));

  // Update currentSettings pointer and count for the active category
  switch (selectedCategoryIndex) {
    case 0:
      currentSettings = &displaySettings;
      break;
    case 1:
      currentSettings = &readerSettings;
      break;
    case 2:
      currentSettings = &controlsSettings;
      break;
    case 3:
      currentSettings = &systemSettings;
      break;
  }
  settingsCount = static_cast<int>(currentSettings->size());
}

void SettingsActivity::onEnter() {
  Activity::onEnter();

  // Reset selection to first category; when opened from the reader, land on the
  // Reader (typography) category so the book's settings are immediately visible.
  // ui.open may request a specific tab explicitly.
  if (initialCategory >= 0 && initialCategory < categoryCount) {
    selectedCategoryIndex = initialCategory;
  } else {
    selectedCategoryIndex = embedded ? 1 : 0;
  }
  selectedSettingIndex = 0;
  preserveQuickResumeTimeoutOn =
      SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT;
  quickResumeTimeoutAutoEnabled = false;
  syncQuickResumeTimeoutForSleepScreen(/*sleepScreenChanged=*/true, /*quickResumeTimeoutChanged=*/false);

  rebuildSettingsLists();

  // Trigger first update
  requestUpdate();
}

void SettingsActivity::onExit() {
  Activity::onExit();

  UITheme::getInstance().reload();  // Re-apply theme in case it was changed
}

void SettingsActivity::loop() {
  bool hasChangedCategory = false;

  // Handle actions with early return
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    if (selectedSettingIndex == 0) {
      selectedCategoryIndex = (selectedCategoryIndex < categoryCount - 1) ? (selectedCategoryIndex + 1) : 0;
      hasChangedCategory = true;
      requestUpdate();
    } else {
      toggleCurrentSetting();
      requestUpdate();
      return;
    }
  }

  // Embedded (in-reader) must fire Back on *release*, like the other in-reader
  // sub-activities (EpubReaderMenuActivity / RuledLineSettingsActivity). A
  // wasPressed() handler pops one frame before the release edge is latched, so
  // the reader's short-Back handler sees that release and sends the book Home.
  const bool backEvent = embedded ? mappedInput.wasReleased(MappedInputManager::Button::Back)
                                  : mappedInput.wasPressed(MappedInputManager::Button::Back);
  if (backEvent) {
    if (selectedSettingIndex > 0) {
      selectedSettingIndex = 0;
      requestUpdate();
    } else {
      if (settingsDirty) {
        SETTINGS.saveToFile();
        settingsDirty = false;
      }
      // Embedded (launched from the reader menu) returns to the book; the
      // root launch keeps its long-standing go-home behaviour.
      if (embedded) {
        finish();
      } else {
        onGoHome();
      }
    }
    return;
  }

  // Handle navigation. A hold walks the rows quickly (next/previous use the
  // shared 450 ms start + 120 ms repeat), same as the other menus. Categories
  // are still switched by confirming the top row (its hint names the next tab).
  buttonNavigator.onNext([this] {
    selectedSettingIndex = ButtonNavigator::nextIndex(selectedSettingIndex, settingsCount + 1);
    requestUpdate();
  });

  buttonNavigator.onPrevious([this] {
    selectedSettingIndex = ButtonNavigator::previousIndex(selectedSettingIndex, settingsCount + 1);
    requestUpdate();
  });

  if (hasChangedCategory) {
    selectedSettingIndex = (selectedSettingIndex == 0) ? 0 : 1;
    switch (selectedCategoryIndex) {
      case 0:
        currentSettings = &displaySettings;
        break;
      case 1:
        currentSettings = &readerSettings;
        break;
      case 2:
        currentSettings = &controlsSettings;
        break;
      case 3:
        currentSettings = &systemSettings;
        break;
    }
    settingsCount = static_cast<int>(currentSettings->size());
  }
}

void SettingsActivity::toggleCurrentSetting() {
  int selectedSetting = selectedSettingIndex - 1;
  if (selectedSetting < 0 || selectedSetting >= settingsCount) {
    return;
  }

  const auto& setting = (*currentSettings)[selectedSetting];
  const bool sleepScreenChanged = setting.valuePtr == &CrossPointSettings::sleepScreen;
  const bool quickResumeTimeoutChanged = setting.valuePtr == &CrossPointSettings::quickResumeSleepScreen;

  if (setting.nameId == StrId::STR_TIME_TO_SLEEP) {
    openSleepTimeoutPicker();
    return;
  }

#if BOARD_HAS_SPEAKER
  if (setting.nameId == StrId::STR_VOLUME) {
    openVolumePicker();
    return;
  }
#endif

#if defined(ONEPAGE_C61) && defined(CONFIG_BT_ENABLED)
  // BLE page-turner switch: flip on/off, then start/stop BLE. Turning on with no
  // pairing yet opens the pairing page; turning on when already paired just
  // reconnects. Turning off stops BLE but keeps the bound device + learned keys.
  if (setting.valuePtr == &CrossPointSettings::blePageTurnerOn) {
    const bool turningOn = !SETTINGS.blePageTurnerOn;
    SETTINGS.blePageTurnerOn = turningOn;
    SETTINGS.saveToFile();
    if (turningOn) {
      const bool paired = SETTINGS.bleDeviceValid && SETTINGS.bleFwdLen > 0 && SETTINGS.bleBackLen > 0;
      startActivityForResult(std::make_unique<BlePageTurnerActivity>(renderer, mappedInput),
                             [this](const ActivityResult&) {
                               SETTINGS.saveToFile();
                               rebuildSettingsLists();
                             });
      (void)paired;  // BlePageTurnerActivity::onEnter decides discover vs reconnect
    } else {
      BLE_HID_HOST.stop();
    }
    return;
  }
#endif

  if (setting.type == SettingType::TOGGLE && setting.valuePtr != nullptr) {
    // Toggle the boolean value using the member pointer
    const bool currentValue = SETTINGS.*(setting.valuePtr);
    SETTINGS.*(setting.valuePtr) = !currentValue;
  } else if (setting.type == SettingType::ENUM && setting.valuePtr != nullptr) {
    const uint8_t currentValue = SETTINGS.*(setting.valuePtr);
    SETTINGS.*(setting.valuePtr) = (currentValue + 1) % static_cast<uint8_t>(setting.enumValues.size());
  } else if (setting.type == SettingType::ENUM && setting.valueGetter && setting.valueSetter) {
    if (setting.nameId == StrId::STR_FONT_FAMILY) {
      // Launch font selection submenu instead of cycling
      startActivityForResult(std::make_unique<FontSelectionActivity>(renderer, mappedInput, &sdFontSystem.registry()),
                             [this](const ActivityResult&) {
                               SETTINGS.saveToFile();
                               rebuildSettingsLists();
                             });
      return;
    }
    const uint8_t totalValues = setting.enumStringValues.empty()
                                    ? static_cast<uint8_t>(setting.enumValues.size())
                                    : static_cast<uint8_t>(setting.enumStringValues.size());
    const uint8_t cur = setting.valueGetter();
    setting.valueSetter((cur + 1) % totalValues);
  } else if (setting.type == SettingType::VALUE && setting.valuePtr != nullptr) {
    const int8_t currentValue = SETTINGS.*(setting.valuePtr);
    if (currentValue + setting.valueRange.step > setting.valueRange.max) {
      SETTINGS.*(setting.valuePtr) = setting.valueRange.min;
    } else {
      SETTINGS.*(setting.valuePtr) = currentValue + setting.valueRange.step;
    }
  } else if (setting.type == SettingType::ACTION) {
    auto resultHandler = [this](const ActivityResult&) { SETTINGS.saveToFile(); };

    switch (setting.action) {
      case SettingAction::RemapFrontButtons:
        startActivityForResult(std::make_unique<ButtonRemapActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::CustomiseStatusBar:
        startActivityForResult(std::make_unique<StatusBarSettingsActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::KOReaderSync:
        startActivityForResult(std::make_unique<KOReaderSettingsActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::OPDSBrowser:
        startActivityForResult(std::make_unique<OpdsServerListActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::Network:
        // The Wi-Fi list connects to whatever the user picks; arm the idle
        // manager so that connection is not left resident after Settings is
        // left (the manager powers it down once quiet, or does nothing when
        // nothing was connected).
        WIFI_IDLE.arm();
        startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput, false), resultHandler);
        break;
      case SettingAction::ClearCache:
        startActivityForResult(std::make_unique<ClearCacheActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::KeyTest:
        startActivityForResult(std::make_unique<KeyTestActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::CheckForUpdates:
        startActivityForResult(std::make_unique<OtaUpdateActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::SdFirmwareUpdate:
        startActivityForResult(std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::DownloadFonts:
        startActivityForResult(std::make_unique<FontDownloadActivity>(renderer, mappedInput),
                               [this](const ActivityResult&) {
                                 SETTINGS.saveToFile();
                                 rebuildSettingsLists();
                               });
        break;
      case SettingAction::Language:
        startActivityForResult(std::make_unique<LanguageSelectActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::AiSync:
        startActivityForResult(std::make_unique<AiSyncActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::None:
        // Do nothing
        break;
    }
    return;  // Results will be handled in the result handler, so we can return early here
  } else {
    return;
  }

  syncQuickResumeTimeoutForSleepScreen(sleepScreenChanged, quickResumeTimeoutChanged);
  SETTINGS.saveToFile();
  settingsDirty = false;
  rebuildSettingsLists();
  selectedSettingIndex = std::min(selectedSettingIndex, settingsCount);
}

void SettingsActivity::syncQuickResumeTimeoutForSleepScreen(bool sleepScreenChanged, bool quickResumeTimeoutChanged) {
  if (quickResumeTimeoutChanged) {
    preserveQuickResumeTimeoutOn =
        SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT;
    quickResumeTimeoutAutoEnabled = false;
  }

  if (SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME) {
    if (SETTINGS.quickResumeSleepScreen != CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT) {
      SETTINGS.quickResumeSleepScreen = CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT;
      settingsDirty = true;
      quickResumeTimeoutAutoEnabled = !preserveQuickResumeTimeoutOn;
    } else if (sleepScreenChanged && !preserveQuickResumeTimeoutOn) {
      quickResumeTimeoutAutoEnabled = true;
    }
    return;
  }

  if (sleepScreenChanged && quickResumeTimeoutAutoEnabled && !preserveQuickResumeTimeoutOn) {
    SETTINGS.quickResumeSleepScreen = CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_NEVER;
    settingsDirty = true;
    quickResumeTimeoutAutoEnabled = false;
  }
}

void SettingsActivity::openSleepTimeoutPicker() {
  startActivityForResult(
      std::make_unique<IntervalSelectionActivity>(
          renderer, mappedInput, "SleepTimeoutInterval", StrId::STR_TIME_TO_SLEEP, StrId::STR_SLEEP_TIMER_STEP_HINT,
          SETTINGS.sleepTimeoutMinutes, CrossPointSettings::MIN_SLEEP_TIMEOUT_MINUTES,
          CrossPointSettings::MAX_SLEEP_TIMEOUT_MINUTES, 1, 5, StrId::STR_SLEEP_TIMER_VALUE_FORMAT, false, true,
          StrId::STR_SLEEP_NEVER),
      [this](const ActivityResult& result) {
        if (!result.isCancelled) {
          SETTINGS.sleepTimeoutMinutes = static_cast<uint8_t>(std::get<IntervalResult>(result.data).value);
          SETTINGS.saveToFile();
        }
        requestUpdate();
      });
}

#if BOARD_HAS_SPEAKER
void SettingsActivity::openVolumePicker() {
  // Same picker design as the sleep timeout: big value + level bar. Both axes
  // step by 5, matching the player's volume keys so 0-100 is reachable in the
  // same increments everywhere.
  startActivityForResult(std::make_unique<IntervalSelectionActivity>(
                             renderer, mappedInput, "VolumeInterval", StrId::STR_VOLUME, StrId::STR_VOLUME_STEP_HINT,
                             SETTINGS.volume, 0, 100, 5, 5, StrId::STR_VOLUME_VALUE_FORMAT, false, true),
                         [this](const ActivityResult& result) {
                           if (!result.isCancelled) {
                             SETTINGS.volume = static_cast<uint8_t>(std::get<IntervalResult>(result.data).value);
                             SETTINGS.saveToFile();
                           }
                           requestUpdate();
                         });
}
#endif

std::string SettingsActivity::settingValueText(const SettingInfo& setting) const {
  if (setting.type == SettingType::TOGGLE && setting.valuePtr != nullptr) {
    const bool value = SETTINGS.*(setting.valuePtr);
    return value ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
  }
  if (setting.type == SettingType::ENUM && setting.valuePtr != nullptr && !setting.enumValues.empty()) {
    const uint8_t value = SETTINGS.*(setting.valuePtr);
    if (value < setting.enumValues.size()) return I18N.get(setting.enumValues[value]);
    return "";
  }
  if (setting.type == SettingType::ENUM && setting.valueGetter) {
    const uint8_t value = setting.valueGetter();
    if (!setting.enumStringValues.empty() && value < setting.enumStringValues.size()) {
      return setting.enumStringValues[value];
    }
    if (value < setting.enumValues.size()) return I18N.get(setting.enumValues[value]);
    return "";
  }
  if (setting.type == SettingType::VALUE && setting.valuePtr != nullptr) {
    if (setting.nameId == StrId::STR_TIME_TO_SLEEP) {
      char valueBuffer[32];
      if (SETTINGS.sleepTimeoutMinutes >= CrossPointSettings::SLEEP_TIMEOUT_NEVER_MINUTES) {
        return tr(STR_SLEEP_NEVER);
      }
      snprintf(valueBuffer, sizeof(valueBuffer), tr(STR_SLEEP_TIMER_VALUE_FORMAT),
               static_cast<unsigned int>(SETTINGS.*(setting.valuePtr)));
      return valueBuffer;
    }
    if (setting.nameId == StrId::STR_VOLUME) {
#if BOARD_HAS_SPEAKER
      char valueBuffer[16];
      snprintf(valueBuffer, sizeof(valueBuffer), tr(STR_VOLUME_VALUE_FORMAT),
               static_cast<unsigned int>(SETTINGS.*(setting.valuePtr)));
      return valueBuffer;
#else
      return "";
#endif
    }
    return std::to_string(SETTINGS.*(setting.valuePtr));
  }
  if (setting.type == SettingType::STRING) {
    if (setting.stringGetter) return setting.stringGetter();
    if (setting.stringMaxLen > 0) {
      const char* ptr = reinterpret_cast<const char*>(&SETTINGS) + setting.stringOffset;
      return std::string(ptr, strnlen(ptr, setting.stringMaxLen));
    }
  }
  return "";
}

void SettingsActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  const auto& metrics = UITheme::getInstance().getMetrics();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_SETTINGS_TITLE),
                 CROSSPOINT_VERSION);

  std::vector<TabInfo> tabs;
  tabs.reserve(categoryCount);
  for (int i = 0; i < categoryCount; i++) {
    tabs.push_back({I18N.get(categoryNames[i]), selectedCategoryIndex == i});
  }
  GUI.drawTabBar(renderer, Rect{0, metrics.topPadding + metrics.headerHeight, pageWidth, metrics.tabBarHeight}, tabs,
                 selectedSettingIndex == 0);

  const auto& settings = *currentSettings;
  GUI.drawList(
      renderer,
      Rect{0, metrics.topPadding + metrics.headerHeight + metrics.tabBarHeight + metrics.verticalSpacing, pageWidth,
           pageHeight - (metrics.topPadding + metrics.headerHeight + metrics.tabBarHeight + metrics.buttonHintsHeight +
                         metrics.verticalSpacing * 2)},
      settingsCount, selectedSettingIndex - 1,
      [&settings](int index) { return std::string(I18N.get(settings[index].nameId)); }, nullptr, nullptr,
      [this, &settings](int i) { return settingValueText(settings[i]); },
      true);

  // Draw help text
  const bool opensPicker =
      selectedSettingIndex > 0 && ((*currentSettings)[selectedSettingIndex - 1].nameId == StrId::STR_TIME_TO_SLEEP
#if BOARD_HAS_SPEAKER
                                   || (*currentSettings)[selectedSettingIndex - 1].nameId == StrId::STR_VOLUME
#endif
                                  );
  const auto confirmLabel = (selectedSettingIndex == 0)
                                ? I18N.get(categoryNames[(selectedCategoryIndex + 1) % categoryCount])
                                : (opensPicker ? tr(STR_SELECT) : tr(STR_TOGGLE));
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  // Always use standard refresh for settings screen
  renderer.displayBuffer();
}

// ── digital-twin ui/settings hooks ─────────────────────────────────────────

bool SettingsActivity::twinUiInfo(DeviceTwin::UiInfo& info) {
  if (currentSettings == nullptr) rebuildSettingsLists();
  DeviceTwin::copyAscii(info.menu, sizeof(info.menu), "settings");
  DeviceTwin::copyUtf8(info.title, sizeof(info.title), tr(STR_SETTINGS_TITLE));
  info.selectedIndex = selectedSettingIndex > 0 ? selectedSettingIndex - 1 : -1;
  info.itemCount = settingsCount;
  info.canBack = true;
  return true;
}

DeviceTwin::UiActionStatus SettingsActivity::twinUiList(int32_t page, int32_t count,
                                                        DeviceTwin::UiListPage& out) {
  if (page < 1 || count < 1 || static_cast<size_t>(count) > DeviceTwin::Limit::kUiPageMaxItems) {
    return DeviceTwin::UiActionStatus::InvalidParams;
  }
  if (currentSettings == nullptr) rebuildSettingsLists();
  const int32_t total = settingsCount;
  const int64_t offset = static_cast<int64_t>(page - 1) * count;
  if (offset >= total && !(page == 1 && total == 0)) return DeviceTwin::UiActionStatus::OutOfRange;
  out = DeviceTwin::UiListPage{};
  DeviceTwin::copyAscii(out.menu, sizeof(out.menu), "settings");
  DeviceTwin::copyUtf8(out.title, sizeof(out.title), tr(STR_SETTINGS_TITLE));
  out.selectedIndex = selectedSettingIndex > 0 ? selectedSettingIndex - 1 : -1;
  out.canBack = true;
  out.page = page;
  out.count = count;
  out.total = total;
  uint8_t written = 0;
  for (int32_t index = static_cast<int32_t>(offset);
       index < total && written < DeviceTwin::Limit::kUiPageMaxItems && written < count; ++index) {
    const SettingInfo& setting = (*currentSettings)[static_cast<size_t>(index)];
    auto& item = out.items[written++];
    TwinSettings::settingRowId(setting, index, item.id, sizeof(item.id));
    DeviceTwin::copyUtf8(item.label, sizeof(item.label), I18N.get(setting.nameId));
    DeviceTwin::copyAscii(item.kind, sizeof(item.kind), setting.type == SettingType::ACTION ? "action" : "setting");
    DeviceTwin::copyUtf8(item.value, sizeof(item.value), settingValueText(setting).c_str());
  }
  out.itemCount = written;
  return DeviceTwin::UiActionStatus::Ok;
}

DeviceTwin::UiActionStatus SettingsActivity::twinUiSelect(const char* item, bool hasItem, int32_t index,
                                                          bool hasIndex) {
  if (currentSettings == nullptr) rebuildSettingsLists();
  int targetRow = -1;
  if (hasItem) {
    if (item == nullptr || item[0] == '\0') return DeviceTwin::UiActionStatus::InvalidParams;
    for (int i = 0; i < settingsCount; ++i) {
      char id[DeviceTwin::Limit::kUiItem + 1] = {};
      TwinSettings::settingRowId((*currentSettings)[static_cast<size_t>(i)], i, id, sizeof(id));
      if (std::strcmp(id, item) == 0) {
        targetRow = i;
        break;
      }
    }
    if (targetRow < 0) return DeviceTwin::UiActionStatus::InvalidParams;
  } else if (hasIndex) {
    if (index < 0 || index >= settingsCount) return DeviceTwin::UiActionStatus::OutOfRange;
    targetRow = index;
  } else {
    return DeviceTwin::UiActionStatus::InvalidParams;
  }
  selectedSettingIndex = targetRow + 1;
  toggleCurrentSetting();
  requestUpdate();
  return DeviceTwin::UiActionStatus::Ok;
}

DeviceTwin::UiActionStatus SettingsActivity::twinUiBack() {
  if (selectedSettingIndex > 0) {
    selectedSettingIndex = 0;
    requestUpdate();
    return DeviceTwin::UiActionStatus::Ok;
  }
  if (settingsDirty) {
    SETTINGS.saveToFile();
    settingsDirty = false;
  }
  if (embedded) {
    finish();
  } else {
    onGoHome();
  }
  return DeviceTwin::UiActionStatus::Ok;
}

DeviceTwin::UiActionStatus SettingsActivity::twinUiOpenTarget(const char* target) {
  if (target == nullptr || target[0] == '\0') return DeviceTwin::UiActionStatus::InvalidParams;
  if (std::strcmp(target, "settings") == 0) {
    requestUpdate();
    return DeviceTwin::UiActionStatus::Ok;
  }
  const char* suffix = nullptr;
  if (std::strncmp(target, "settings.", 9) == 0) {
    suffix = target + 9;
  } else if (std::strncmp(target, "settings:", 9) == 0) {
    suffix = target + 9;
  } else {
    return DeviceTwin::UiActionStatus::NotAvailable;
  }
  const int category = TwinSettings::deviceCategoryIndex(suffix);
  if (category < 0) return DeviceTwin::UiActionStatus::InvalidParams;
  selectedCategoryIndex = category;
  selectedSettingIndex = 0;
  rebuildSettingsLists();
  requestUpdate();
  return DeviceTwin::UiActionStatus::Ok;
}

bool SettingsActivity::twinSettingsInfo(DeviceTwin::SettingsInfo& info) {
  if (currentSettings == nullptr) rebuildSettingsLists();
  info = DeviceTwin::SettingsInfo{};
  info.available = true;
  const StrId categoryId = categoryNames[selectedCategoryIndex];
  DeviceTwin::copyAscii(info.category, sizeof(info.category), TwinSettings::categoryToken(categoryId));
  info.categoryIndex = selectedCategoryIndex;
  info.categoryCount = categoryCount;
  info.selectedIndex = selectedSettingIndex > 0 ? selectedSettingIndex - 1 : -1;
  info.itemCount = settingsCount;
  info.settingCount = keyedSettingCount;
  return true;
}

void SettingsActivity::twinOnSettingsChanged() {
  rebuildSettingsLists();
  if (selectedSettingIndex > settingsCount) selectedSettingIndex = settingsCount;
  requestUpdate();
}
