#include "TwinTypes.h"

#include <cstring>

namespace DeviceTwin {
namespace {

bool isCont(unsigned char c) { return (c & 0xC0) == 0x80; }

size_t utf8SeqLength(const unsigned char* p, size_t avail) {
  const unsigned char c = p[0];
  if (c < 0x80) return 1;
  size_t need = 0;
  if (c >= 0xC2 && c <= 0xDF)
    need = 2;
  else if (c >= 0xE0 && c <= 0xEF)
    need = 3;
  else if (c >= 0xF0 && c <= 0xF4)
    need = 4;
  else
    return 0;
  if (avail < need) return 0;
  for (size_t i = 1; i < need; ++i) {
    if (!isCont(p[i])) return 0;
  }
  // Reject overlong, surrogate and out-of-range forms.
  if (need == 3) {
    if (c == 0xE0 && p[1] < 0xA0) return 0;
    if (c == 0xED && p[1] >= 0xA0) return 0;
  } else if (need == 4) {
    if (c == 0xF0 && p[1] < 0x90) return 0;
    if (c == 0xF4 && p[1] >= 0x90) return 0;
  }
  return need;
}

bool streq(const char* a, const char* b) { return std::strcmp(a, b) == 0; }

bool capabilitiesEqual(const StateData& a, const StateData& b) {
  if (a.capabilityCount != b.capabilityCount) return false;
  for (uint8_t i = 0; i < a.capabilityCount; ++i) {
    const bool found = b.capability(a.capabilities[i].key, !a.capabilities[i].enabled) == a.capabilities[i].enabled;
    if (!found) return false;
  }
  return true;
}

}  // namespace

void copyAscii(char* dst, size_t cap, const char* src) {
  if (dst == nullptr || cap == 0) return;
  size_t out = 0;
  if (src != nullptr) {
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(src); *p != '\0' && out + 1 < cap; ++p) {
      const unsigned char c = *p;
      dst[out++] = (c >= 0x20 && c <= 0x7E) ? static_cast<char>(c) : '?';
    }
  }
  dst[out] = '\0';
}

size_t utf8PrefixLength(const char* src, size_t maxBytes) {
  if (src == nullptr) return 0;
  const auto* p = reinterpret_cast<const unsigned char*>(src);
  const size_t total = std::strlen(src);
  size_t pos = 0;
  while (pos < total) {
    const size_t need = utf8SeqLength(p + pos, total - pos);
    if (need == 0) {
      if (pos + 1 > maxBytes) break;
      ++pos;
      continue;
    }
    if (pos + need > maxBytes) break;
    pos += need;
  }
  return pos;
}

void copyUtf8(char* dst, size_t cap, const char* src) {
  if (dst == nullptr || cap == 0) return;
  size_t out = 0;
  const size_t maxContent = cap - 1;
  if (src != nullptr) {
    const auto* p = reinterpret_cast<const unsigned char*>(src);
    const size_t total = std::strlen(src);
    size_t pos = 0;
    while (pos < total && out < maxContent) {
      const size_t need = utf8SeqLength(p + pos, total - pos);
      if (need == 0) {
        dst[out++] = '?';
        ++pos;
        continue;
      }
      if (out + need > maxContent) break;
      std::memcpy(dst + out, p + pos, need);
      out += need;
      pos += need;
    }
  }
  dst[out] = '\0';
}

bool StateData::capability(const char* key, bool fallback) const {
  if (key == nullptr) return fallback;
  for (uint8_t i = 0; i < capabilityCount; ++i) {
    if (streq(capabilities[i].key, key)) return capabilities[i].enabled;
  }
  return fallback;
}

bool StateData::equalsSection(const StateData& other, uint32_t sectionMask) const {
  if (sectionMask & kSectionDevice) {
    if (!streq(device.firmwareVersion, other.device.firmwareVersion) || !streq(device.board, other.device.board) ||
        !streq(device.wifi, other.device.wifi) || device.batteryPercent != other.device.batteryPercent ||
        !streq(device.audioState, other.device.audioState)) {
      return false;
    }
  }
  if (sectionMask & kSectionReader) {
    const ReaderInfo& a = reader;
    const ReaderInfo& b = other.reader;
    if (!streq(a.screen, b.screen) || !streq(a.bookId, b.bookId) || !streq(a.bookTitle, b.bookTitle) ||
        a.chapterIndex != b.chapterIndex || !streq(a.chapterTitle, b.chapterTitle) || a.pageIndex != b.pageIndex ||
        a.pageCount != b.pageCount || a.progress != b.progress) {
      return false;
    }
    if (a.positionAnchor.spineIndex != b.positionAnchor.spineIndex ||
        a.positionAnchor.pageIndex != b.positionAnchor.pageIndex ||
        a.positionAnchor.paragraphIndex != b.positionAnchor.paragraphIndex ||
        !streq(a.positionAnchor.xpath, b.positionAnchor.xpath)) {
      return false;
    }
  }
  if (sectionMask & kSectionSelection) {
    const SelectionInfo& a = selection;
    const SelectionInfo& b = other.selection;
    if (a.active != b.active || !streq(a.text, b.text) || a.passageCount != b.passageCount) return false;
    for (uint8_t i = 0; i < a.passageCount; ++i) {
      if (!streq(a.passageIds[i], b.passageIds[i])) return false;
    }
  }
  if (sectionMask & kSectionPlayback) {
    if (!streq(playback.tts, other.playback.tts) || !streq(playback.music, other.playback.music) ||
        !streq(playback.trackTitle, other.playback.trackTitle) || playback.trackIndex != other.playback.trackIndex ||
        playback.trackCount != other.playback.trackCount) {
      return false;
    }
  }
  if (sectionMask & kSectionCapabilities) {
    if (!capabilitiesEqual(*this, other)) return false;
  }
  if (sectionMask & kSectionUi) {
    if (!streq(ui.screen, other.ui.screen) || !streq(ui.menu, other.ui.menu) || !streq(ui.title, other.ui.title) ||
        ui.selectedIndex != other.ui.selectedIndex || ui.itemCount != other.ui.itemCount ||
        ui.canBack != other.ui.canBack) {
      return false;
    }
  }
  if (sectionMask & kSectionSettings) {
    const SettingsInfo& a = settings;
    const SettingsInfo& b = other.settings;
    if (a.available != b.available || !streq(a.category, b.category) || a.categoryIndex != b.categoryIndex ||
        a.categoryCount != b.categoryCount || a.selectedIndex != b.selectedIndex || a.itemCount != b.itemCount ||
        a.settingCount != b.settingCount) {
      return false;
    }
  }
  return true;
}

}  // namespace DeviceTwin
