#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Host-testable digital-twin device model. This library is deliberately free
// of Arduino/WebSockets dependencies so the protocol and executor can be
// exercised by the host gtest suite (test/device_twin).
namespace DeviceTwin {

constexpr int kControlProtocolVersion = 2;
constexpr int kStateSchemaVersion = 2;

namespace Limit {
constexpr size_t kDeviceId = 128;
constexpr size_t kBootId = 128;
constexpr size_t kEventId = 128;
constexpr size_t kCommandId = 64;
constexpr size_t kTaskId = 64;
constexpr size_t kAction = 64;
constexpr size_t kErrorCode = 64;
constexpr size_t kErrorMessage = 256;
constexpr size_t kPingMessage = 64;

constexpr size_t kFirmwareVersion = 64;
constexpr size_t kBoard = 32;
constexpr size_t kWifi = 16;
constexpr size_t kAudioState = 16;
constexpr size_t kScreen = 32;
constexpr size_t kBookId = 64;
constexpr size_t kTitle = 256;
constexpr size_t kXpath = 256;
constexpr size_t kSelectionText = 1024;
constexpr size_t kPassageIds = 32;
constexpr size_t kPassageId = 64;
constexpr size_t kPlaybackState = 16;
constexpr size_t kCapabilities = 32;
constexpr size_t kCapabilityKey = 32;

// UI / settings protocol extensions (v2 incremental).
constexpr size_t kUiTarget = 64;
constexpr size_t kUiItem = 64;
constexpr size_t kSettingKey = 48;
constexpr size_t kSettingCategory = 24;
constexpr size_t kSettingValue = 256;
constexpr size_t kUiMenuId = 32;
constexpr size_t kUiMenuTitle = 64;
constexpr size_t kUiItemLabel = 80;
constexpr size_t kUiItemKind = 16;
constexpr size_t kUiItemValue = 48;
constexpr size_t kUiPageMaxItems = 8;
constexpr size_t kSettingName = 80;
constexpr size_t kSettingType = 16;
constexpr size_t kSettingOptionLabel = 48;
constexpr size_t kSettingMaxOptions = 8;
constexpr size_t kResultJson = 2048;
constexpr size_t kQuery = 256;
}  // namespace Limit

// Copies valid UTF-8 bytes from src, truncating at a codepoint boundary so the
// result still fits in a JSON string and never exceeds cap-1 content bytes.
// Invalid input bytes are replaced with '?' so generated JSON stays valid.
void copyUtf8(char* dst, size_t cap, const char* src);

// Returns the byte length of a valid UTF-8 prefix of src that is <= maxBytes.
size_t utf8PrefixLength(const char* src, size_t maxBytes);

void copyAscii(char* dst, size_t cap, const char* src);

enum SectionMask : uint32_t {
  kSectionNone = 0,
  kSectionDevice = 1u << 0,
  kSectionReader = 1u << 1,
  kSectionSelection = 1u << 2,
  kSectionPlayback = 1u << 3,
  kSectionCapabilities = 1u << 4,
  kSectionUi = 1u << 5,
  kSectionSettings = 1u << 6,
  kSectionAll = kSectionDevice | kSectionReader | kSectionSelection | kSectionPlayback | kSectionCapabilities |
                kSectionUi | kSectionSettings,
};

struct PositionAnchor {
  uint32_t spineIndex = 0;
  uint32_t pageIndex = 0;
  // -1 encodes JSON null (no paragraph anchor known).
  int32_t paragraphIndex = -1;
  char xpath[Limit::kXpath + 1] = {};
};

struct ReaderInfo {
  char screen[Limit::kScreen + 1] = {};
  char bookId[Limit::kBookId + 1] = {};
  char bookTitle[Limit::kTitle + 1] = {};
  uint32_t chapterIndex = 0;
  char chapterTitle[Limit::kTitle + 1] = {};
  // 1-based. EPUB pages are chapter-local; TXT pages are whole-book.
  uint32_t pageIndex = 0;
  uint32_t pageCount = 0;
  double progress = 0.0;
  PositionAnchor positionAnchor{};
};

struct SelectionInfo {
  bool active = false;
  char text[Limit::kSelectionText + 1] = {};
  char passageIds[Limit::kPassageIds][Limit::kPassageId + 1] = {};
  uint8_t passageCount = 0;
};

struct PlaybackInfo {
  char tts[Limit::kPlaybackState + 1] = "idle";
  char music[Limit::kPlaybackState + 1] = "idle";
  char trackTitle[Limit::kTitle + 1] = {};
  // 0-based index into the local /music playlist; -1 when nothing is loaded.
  int32_t trackIndex = -1;
  int32_t trackCount = 0;
};

struct DeviceInfo {
  char firmwareVersion[Limit::kFirmwareVersion + 1] = {};
  char board[Limit::kBoard + 1] = {};
  char wifi[Limit::kWifi + 1] = "unknown";
  int batteryPercent = -1;
  char audioState[Limit::kAudioState + 1] = "idle";
};

struct Capability {
  char key[Limit::kCapabilityKey + 1] = {};
  bool enabled = false;
};

// Projection of the currently active menu/screen, if it exposes a menu.
struct UiInfo {
  char screen[Limit::kScreen + 1] = {};
  char menu[Limit::kUiMenuId + 1] = {};
  char title[Limit::kUiMenuTitle + 1] = {};
  // 0-based index into the active menu, or -1 when nothing is selected.
  int32_t selectedIndex = -1;
  int32_t itemCount = 0;
  bool canBack = false;
};

// Projection of the settings surface. Values are fetched on demand through
// settings.list/get so the state frame stays small and secrets are never
// projected on every delta.
struct SettingsInfo {
  bool available = false;
  char category[Limit::kSettingCategory + 1] = {};
  int32_t categoryIndex = 0;
  int32_t categoryCount = 0;
  // 0-based row index in the active category, or -1 when the category tab
  // selector is focused / the settings screen is not open.
  int32_t selectedIndex = -1;
  int32_t itemCount = 0;
  int32_t settingCount = 0;
};

struct StateData {
  DeviceInfo device{};
  ReaderInfo reader{};
  SelectionInfo selection{};
  PlaybackInfo playback{};
  Capability capabilities[Limit::kCapabilities]{};
  uint8_t capabilityCount = 0;
  UiInfo ui{};
  SettingsInfo settings{};

  void clearCapabilities() {
    capabilityCount = 0;
    for (auto& cap : capabilities) cap = Capability{};
  }

  void setCapability(const char* key, bool enabled) {
    if (key == nullptr || key[0] == '\0') return;
    char k[Limit::kCapabilityKey + 1];
    copyAscii(k, sizeof(k), key);
    for (uint8_t i = 0; i < capabilityCount; ++i) {
      if (std::strcmp(capabilities[i].key, k) == 0) {
        capabilities[i].enabled = enabled;
        return;
      }
    }
    if (capabilityCount >= Limit::kCapabilities) return;
    auto& slot = capabilities[capabilityCount++];
    copyAscii(slot.key, sizeof(slot.key), k);
    slot.enabled = enabled;
  }

  bool capability(const char* key, bool fallback = false) const;
  bool equalsSection(const StateData& other, uint32_t sectionMask) const;
};

}  // namespace DeviceTwin
