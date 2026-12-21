#pragma once

#include <BoardFeatures.h>
#include <I18n.h>
#include <TwinHost.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "SdCardFontSystem.h"
#include "SettingsList.h"

// Shared helpers that project and mutate the SettingsList schema for the
// digital-twin `settings.*` protocol and the SettingsActivity `ui.*` rows.
// Keeping them in one place guarantees settings.get/settings.set and the
// on-device menu agree on types, ranges, labels and redaction rules.
namespace TwinSettings {

using namespace DeviceTwin;

inline const char* categoryToken(StrId category) {
  switch (category) {
    case StrId::STR_CAT_DISPLAY:
      return "display";
    case StrId::STR_CAT_READER:
      return "reader";
    case StrId::STR_CAT_CONTROLS:
      return "controls";
    case StrId::STR_CAT_SYSTEM:
      return "system";
    case StrId::STR_KOREADER_SYNC:
      return "koreader_sync";
    case StrId::STR_CUSTOMISE_STATUS_BAR:
      return "status_bar";
    default:
      return "";
  }
}

inline bool categoryFromToken(const char* token, StrId& out) {
  if (token == nullptr || token[0] == '\0') return false;
  if (std::strcmp(token, "display") == 0) {
    out = StrId::STR_CAT_DISPLAY;
    return true;
  }
  if (std::strcmp(token, "reader") == 0) {
    out = StrId::STR_CAT_READER;
    return true;
  }
  if (std::strcmp(token, "controls") == 0) {
    out = StrId::STR_CAT_CONTROLS;
    return true;
  }
  if (std::strcmp(token, "system") == 0) {
    out = StrId::STR_CAT_SYSTEM;
    return true;
  }
  if (std::strcmp(token, "koreader_sync") == 0) {
    out = StrId::STR_KOREADER_SYNC;
    return true;
  }
  if (std::strcmp(token, "status_bar") == 0) {
    out = StrId::STR_CUSTOMISE_STATUS_BAR;
    return true;
  }
  return false;
}

inline const char* typeName(SettingType type) {
  switch (type) {
    case SettingType::TOGGLE:
      return "toggle";
    case SettingType::ENUM:
      return "enum";
    case SettingType::VALUE:
      return "value";
    case SettingType::STRING:
      return "string";
    case SettingType::ACTION:
      return "action";
    default:
      return "unknown";
  }
}

inline bool isSensitive(const SettingInfo& s) {
  if (s.obfuscated) return true;
  if (s.key == nullptr) return false;
  return std::strcmp(s.key, "koPassword") == 0 || std::strcmp(s.key, "koToken") == 0;
}

inline int enumCount(const SettingInfo& s) {
  return s.enumStringValues.empty() ? static_cast<int>(s.enumValues.size())
                                    : static_cast<int>(s.enumStringValues.size());
}

inline const char* enumLabel(const SettingInfo& s, int index) {
  if (!s.enumStringValues.empty() && index >= 0 && index < static_cast<int>(s.enumStringValues.size())) {
    return s.enumStringValues[static_cast<size_t>(index)].c_str();
  }
  if (index >= 0 && index < static_cast<int>(s.enumValues.size())) {
    return I18N.get(s.enumValues[static_cast<size_t>(index)]);
  }
  return "";
}

inline bool readBool(const SettingInfo& s) {
  if (s.valuePtr != nullptr) return (SETTINGS.*(s.valuePtr)) != 0;
  if (s.valueGetter) return s.valueGetter() != 0;
  return false;
}

inline int readInt(const SettingInfo& s) {
  if (s.valuePtr != nullptr) return static_cast<int>(SETTINGS.*(s.valuePtr));
  if (s.valueGetter) return static_cast<int>(s.valueGetter());
  return 0;
}

inline std::string readString(const SettingInfo& s) {
  if (s.stringGetter) return s.stringGetter();
  if (s.stringMaxLen > 0) {
    const char* ptr = reinterpret_cast<const char*>(&SETTINGS) + s.stringOffset;
    return std::string(ptr, strnlen(ptr, s.stringMaxLen));
  }
  return "";
}

inline void fillListItem(const SettingInfo& s, SettingListItemInfo& item) {
  item = SettingListItemInfo{};
  if (s.key != nullptr) copyUtf8(item.key, sizeof(item.key), s.key);
  copyUtf8(item.name, sizeof(item.name), I18N.get(s.nameId));
  copyUtf8(item.type, sizeof(item.type), typeName(s.type));
  copyUtf8(item.category, sizeof(item.category), categoryToken(s.category));
  item.sensitive = isSensitive(s);
  switch (s.type) {
    case SettingType::TOGGLE:
      item.hasValue = true;
      item.boolValue = readBool(s);
      break;
    case SettingType::ENUM:
      item.hasValue = true;
      item.intValue = readInt(s);
      break;
    case SettingType::VALUE:
      item.hasValue = true;
      item.intValue = readInt(s);
      break;
    case SettingType::STRING: {
      const std::string value = readString(s);
      if (item.sensitive) {
        // Only reveal whether a secret is configured; never project the value.
        item.hasValue = !value.empty();
        item.intValue = 0;
      } else {
        item.hasValue = true;
        copyUtf8(item.stringValue, sizeof(item.stringValue), value.c_str());
      }
      break;
    }
    default:
      break;
  }
}

inline void fillDetail(const SettingInfo& s, SettingDetailInfo& out) {
  out = SettingDetailInfo{};
  if (s.key != nullptr) copyUtf8(out.key, sizeof(out.key), s.key);
  copyUtf8(out.name, sizeof(out.name), I18N.get(s.nameId));
  copyUtf8(out.type, sizeof(out.type), typeName(s.type));
  copyUtf8(out.category, sizeof(out.category), categoryToken(s.category));
  out.sensitive = isSensitive(s);
  switch (s.type) {
    case SettingType::TOGGLE:
      out.hasValue = true;
      out.boolValue = readBool(s);
      break;
    case SettingType::ENUM: {
      out.hasValue = true;
      out.intValue = readInt(s);
      const int total = enumCount(s);
      out.optionCount = static_cast<uint8_t>(std::min(total, 255));
      out.optionsReturned = static_cast<uint8_t>(std::min(total, static_cast<int>(Limit::kSettingMaxOptions)));
      out.optionsTruncated = total > static_cast<int>(out.optionsReturned);
      for (uint8_t i = 0; i < out.optionsReturned; ++i) {
        out.options[i].value = static_cast<int32_t>(i);
        copyUtf8(out.options[i].label, sizeof(out.options[i].label), enumLabel(s, i));
      }
      break;
    }
    case SettingType::VALUE:
      out.hasValue = true;
      out.intValue = readInt(s);
      out.min = s.valueRange.min;
      out.max = s.valueRange.max;
      out.step = s.valueRange.step;
      break;
    case SettingType::STRING: {
      const std::string value = readString(s);
      if (out.sensitive) {
        out.hasValue = !value.empty();
      } else {
        out.hasValue = true;
        copyUtf8(out.stringValue, sizeof(out.stringValue), value.c_str());
      }
      break;
    }
    default:
      break;
  }
}

inline bool matchesCategory(const SettingInfo& s, StrId filter, bool hasFilter) {
  if (!hasFilter) return true;
  return s.category == filter;
}

inline SettingStatus list(const char* category, int32_t page, int32_t count, SettingListPage& out) {
  out = SettingListPage{};
  if (page < 1 || count < 1 || static_cast<size_t>(count) > Limit::kUiPageMaxItems) {
    return SettingStatus::InvalidParams;
  }
  bool hasFilter = false;
  StrId filter = StrId::STR_NONE_OPT;
  const char* canonicalCategory = "all";
  if (category != nullptr && category[0] != '\0' && std::strcmp(category, "all") != 0) {
    if (!categoryFromToken(category, filter)) return SettingStatus::InvalidParams;
    hasFilter = true;
    canonicalCategory = categoryToken(filter);
  }

  sdFontSystem.refreshIfDirty();
  const std::vector<SettingInfo> settings = getSettingsList(&sdFontSystem.registry());

  int32_t total = 0;
  for (const auto& s : settings) {
    if (s.key == nullptr) continue;
    if (!matchesCategory(s, filter, hasFilter)) continue;
    ++total;
  }
  out.page = page;
  out.count = count;
  out.total = total;
  copyUtf8(out.category, sizeof(out.category), canonicalCategory);
  const int64_t offset = static_cast<int64_t>(page - 1) * count;
  if (offset >= total && !(page == 1 && total == 0)) return SettingStatus::OutOfRange;
  if (offset < 0) return SettingStatus::InvalidParams;

  int32_t index = 0;
  uint8_t written = 0;
  for (const auto& s : settings) {
    if (s.key == nullptr) continue;
    if (!matchesCategory(s, filter, hasFilter)) continue;
    if (index >= offset && index < offset + count && written < Limit::kUiPageMaxItems) {
      fillListItem(s, out.items[written++]);
    }
    ++index;
    if (index >= offset + count) break;
  }
  out.itemCount = written;
  return SettingStatus::Ok;
}

inline const SettingInfo* findByKey(const std::vector<SettingInfo>& settings, const char* key) {
  if (key == nullptr || key[0] == '\0') return nullptr;
  for (const auto& s : settings) {
    if (s.key != nullptr && std::strcmp(s.key, key) == 0) return &s;
  }
  return nullptr;
}

inline SettingStatus get(const char* key, SettingDetailInfo& out) {
  out = SettingDetailInfo{};
  if (key == nullptr || key[0] == '\0') return SettingStatus::InvalidParams;
  sdFontSystem.refreshIfDirty();
  const std::vector<SettingInfo> settings = getSettingsList(&sdFontSystem.registry());
  const SettingInfo* found = findByKey(settings, key);
  if (found == nullptr) return SettingStatus::NotFound;
  fillDetail(*found, out);
  return SettingStatus::Ok;
}

inline SettingStatus set(const char* key, const SettingValueRef& value, SettingDetailInfo& out, bool& changed) {
  changed = false;
  out = SettingDetailInfo{};
  if (key == nullptr || key[0] == '\0') return SettingStatus::InvalidParams;
  sdFontSystem.refreshIfDirty();
  const std::vector<SettingInfo> settings = getSettingsList(&sdFontSystem.registry());
  const SettingInfo* found = findByKey(settings, key);
  if (found == nullptr) return SettingStatus::NotFound;
  const SettingInfo& s = *found;

  switch (s.type) {
    case SettingType::TOGGLE: {
      if (s.valuePtr == nullptr) return SettingStatus::ReadOnly;
      bool next = false;
      if (value.type == ParamValue::Type::Bool) {
        next = value.boolValue;
      } else if (value.type == ParamValue::Type::Int && (value.intValue == 0 || value.intValue == 1)) {
        next = value.intValue != 0;
      } else {
        return SettingStatus::InvalidParams;
      }
      const bool old = (SETTINGS.*(s.valuePtr)) != 0;
      if (old != next) {
        SETTINGS.*(s.valuePtr) = next ? 1 : 0;
        changed = true;
      }
      break;
    }
    case SettingType::ENUM: {
      if (value.type != ParamValue::Type::Int) return SettingStatus::InvalidParams;
      const int total = enumCount(s);
      if (value.intValue < 0 || value.intValue >= total) return SettingStatus::OutOfRange;
      if (s.valuePtr == nullptr && !s.valueSetter) return SettingStatus::ReadOnly;
      const int next = static_cast<int>(value.intValue);
      const int old = readInt(s);
      if (old != next) {
        if (s.valuePtr != nullptr) {
          SETTINGS.*(s.valuePtr) = static_cast<uint8_t>(next);
        } else {
          s.valueSetter(static_cast<uint8_t>(next));
        }
        changed = true;
      }
      break;
    }
    case SettingType::VALUE: {
      if (value.type != ParamValue::Type::Int) return SettingStatus::InvalidParams;
      if (value.intValue < s.valueRange.min || value.intValue > s.valueRange.max) {
        return SettingStatus::OutOfRange;
      }
      if (s.valuePtr == nullptr) return SettingStatus::ReadOnly;
      const int next = static_cast<int>(value.intValue);
      const int old = static_cast<int>(SETTINGS.*(s.valuePtr));
      if (old != next) {
        SETTINGS.*(s.valuePtr) = static_cast<uint8_t>(next);
        changed = true;
      }
      break;
    }
    case SettingType::STRING: {
      if (value.type != ParamValue::Type::String) return SettingStatus::InvalidParams;
      const std::string next = value.stringValue != nullptr ? value.stringValue : "";
      const size_t maxContent = s.stringMaxLen > 0 ? s.stringMaxLen - 1 : Limit::kSettingValue;
      if (next.size() > maxContent) return SettingStatus::InvalidParams;
      if (s.stringSetter) {
        const std::string old = s.stringGetter ? s.stringGetter() : std::string();
        if (old != next) {
          s.stringSetter(next);
          changed = true;
        }
      } else if (s.stringMaxLen > 0) {
        char* ptr = reinterpret_cast<char*>(&SETTINGS) + s.stringOffset;
        const std::string old(ptr, strnlen(ptr, s.stringMaxLen));
        if (old != next) {
          std::memcpy(ptr, next.c_str(), next.size());
          ptr[next.size()] = '\0';
          changed = true;
        }
      } else {
        return SettingStatus::ReadOnly;
      }
      break;
    }
    default:
      return SettingStatus::ReadOnly;
  }

  // Match SettingsActivity's sleep-screen coupling: quick-resume sleep mode
  // always resolves to the timeout variant when sleepScreen is set to it.
  bool extraSave = false;
  if (changed && s.key != nullptr && std::strcmp(s.key, "sleepScreen") == 0) {
    if (SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME &&
        SETTINGS.quickResumeSleepScreen != CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT) {
      SETTINGS.quickResumeSleepScreen = CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT;
      extraSave = true;
    }
  }
  // Persist after every mutation. Most setters only touch CrossPointSettings,
  // but KOReader's dynamic setters already persist themselves; an extra
  // settings.json write there is harmless and keeps the rule uniform.
  if (changed || extraSave) {
    SETTINGS.saveToFile();
  }
  fillDetail(s, out);
  return SettingStatus::Ok;
}

inline const char* actionToken(SettingAction action) {
  switch (action) {
    case SettingAction::RemapFrontButtons:
      return "RemapFrontButtons";
    case SettingAction::CustomiseStatusBar:
      return "CustomiseStatusBar";
    case SettingAction::KOReaderSync:
      return "KOReaderSync";
    case SettingAction::OPDSBrowser:
      return "OPDSBrowser";
    case SettingAction::Network:
      return "Network";
    case SettingAction::ClearCache:
      return "ClearCache";
    case SettingAction::KeyTest:
      return "KeyTest";
    case SettingAction::CheckForUpdates:
      return "CheckForUpdates";
    case SettingAction::SdFirmwareUpdate:
      return "SdFirmwareUpdate";
    case SettingAction::Language:
      return "Language";
    case SettingAction::DownloadFonts:
      return "DownloadFonts";
    case SettingAction::BlePageTurner:
      return "BlePageTurner";
    case SettingAction::AiSync:
      return "AiSync";
    case SettingAction::None:
    default:
      return "None";
  }
}

// Map the four on-device SettingsActivity categories to their tab index.
inline int deviceCategoryIndex(const char* token) {
  if (token == nullptr) return -1;
  if (std::strcmp(token, "display") == 0) return 0;
  if (std::strcmp(token, "reader") == 0) return 1;
  if (std::strcmp(token, "controls") == 0) return 2;
  if (std::strcmp(token, "system") == 0) return 3;
  return -1;
}

// Stable id for a device SettingsActivity row (used by ui.list / ui.select).
inline void settingRowId(const SettingInfo& s, int rowIndex, char* out, size_t cap) {
  if (s.key != nullptr) {
    std::snprintf(out, cap, "setting:%s", s.key);
  } else if (s.type == SettingType::ACTION) {
    std::snprintf(out, cap, "action:%s", actionToken(s.action));
  } else {
    std::snprintf(out, cap, "row:%d", rowIndex);
  }
}

}  // namespace TwinSettings
