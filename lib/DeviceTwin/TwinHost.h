#pragma once

#include <cstddef>
#include <cstdint>

#include "TwinCodec.h"

namespace DeviceTwin {

enum class NavigationKind : uint8_t { NextPage, PreviousPage, GotoPage };

enum class NavigationPoll : uint8_t {
  Pending,
  Settled,
  Failed,
  Cancelled,
};

struct NavigationRequest {
  NavigationKind kind = NavigationKind::NextPage;
  uint32_t count = 1;
  uint32_t page = 0;        // requested 1-based page (goto)
  uint32_t targetPage = 0;  // resolved 1-based target page
  uint32_t startedStateVersion = 0;
};

enum class MediaPlayStatus : uint8_t { Ok, NotAvailable, OutOfRange, NotFound };

enum class BookOpenStatus : uint8_t { Ok, NotFound, NotAvailable };

struct BookOpenInfo {
  char bookTitle[Limit::kTitle + 1] = {};
};

struct MediaPlayInfo {
  char trackTitle[Limit::kTitle + 1] = {};
  // Requested 0-based playlist index, or -1 when unknown.
  int32_t trackIndex = -1;
  int32_t trackCount = 0;
  // True when trackCount reflects the scanned local library (even when 0).
  bool hasTrackCount = false;
};

enum class UiActionStatus : uint8_t { Ok, NotAvailable, InvalidParams, OutOfRange };
enum class SettingStatus : uint8_t { Ok, NotFound, InvalidParams, OutOfRange, ReadOnly };

struct UiListItemInfo {
  char id[Limit::kUiItem + 1] = {};
  char label[Limit::kUiItemLabel + 1] = {};
  char kind[Limit::kUiItemKind + 1] = {};
  char value[Limit::kUiItemValue + 1] = {};
};

struct UiListPage {
  char menu[Limit::kUiMenuId + 1] = {};
  char title[Limit::kUiMenuTitle + 1] = {};
  int32_t selectedIndex = -1;
  bool canBack = false;
  int32_t page = 1;
  int32_t count = static_cast<int32_t>(Limit::kUiPageMaxItems);
  int32_t total = 0;
  uint8_t itemCount = 0;
  UiListItemInfo items[Limit::kUiPageMaxItems] = {};
};

struct SettingValueRef {
  ParamValue::Type type = ParamValue::Type::Missing;
  int64_t intValue = 0;
  bool boolValue = false;
  const char* stringValue = "";
};

struct SettingListItemInfo {
  char key[Limit::kSettingKey + 1] = {};
  char name[Limit::kSettingName + 1] = {};
  char type[Limit::kSettingType + 1] = {};
  char category[Limit::kSettingCategory + 1] = {};
  bool sensitive = false;
  bool hasValue = false;
  bool boolValue = false;
  int64_t intValue = 0;
  char stringValue[65] = {};
};

struct SettingListPage {
  char category[Limit::kSettingCategory + 1] = {};
  int32_t page = 1;
  int32_t count = static_cast<int32_t>(Limit::kUiPageMaxItems);
  int32_t total = 0;
  uint8_t itemCount = 0;
  SettingListItemInfo items[Limit::kUiPageMaxItems] = {};
};

struct SettingOptionInfo {
  int32_t value = 0;
  char label[Limit::kSettingOptionLabel + 1] = {};
};

struct SettingDetailInfo {
  char key[Limit::kSettingKey + 1] = {};
  char name[Limit::kSettingName + 1] = {};
  char type[Limit::kSettingType + 1] = {};
  char category[Limit::kSettingCategory + 1] = {};
  bool sensitive = false;
  bool hasValue = false;
  bool boolValue = false;
  int64_t intValue = 0;
  char stringValue[Limit::kSettingValue + 1] = {};
  int32_t min = 0;
  int32_t max = 0;
  int32_t step = 0;
  uint8_t optionCount = 0;      // total options reported
  uint8_t optionsReturned = 0;  // options copied into options[]
  bool optionsTruncated = false;
  SettingOptionInfo options[Limit::kSettingMaxOptions] = {};
};

// Implemented by ActivityManager. The executor calls these only from the
// main-loop poll (never from a WebSocket callback and never on the render
// task). Activities override the corresponding virtual hooks.
class TwinHost {
 public:
  virtual ~TwinHost() = default;
  // Fills the authoritative state sections visible right now.
  virtual void twinCollectState(StateData& state) = 0;
  // Starts navigation on the active reader. Returns false if unsupported or
  // the request cannot be applied (wrong activity, not initialized, ...).
  virtual bool twinNavigate(const NavigationRequest& request) = 0;
  // Polls the in-progress navigation. Settled means the target page is active
  // and a render completed; the executor additionally checks the page and
  // settled-frame counter before reporting success.
  virtual NavigationPoll twinPollNavigation(const NavigationRequest& request, uint32_t settledFrames) = 0;
  // Cancels any queued/in-progress local navigation state without waiting.
  virtual void twinCancelNavigation() = 0;
  // Stops local TTS / read-aloud playback immediately. Returns false when
  // there was nothing to stop; stop is idempotent either way.
  virtual bool twinStopPlayback() = 0;
  // Opens the calendar screen. When the voice overlay is on top the open is
  // deferred until the overlay closes (so the spoken reply can finish).
  // Default false: host that does not implement app navigation rejects it.
  virtual bool twinOpenCalendar() { return false; }
  // Returns to the home screen; deferred like twinOpenCalendar under Voice.
  virtual bool twinGoHome() { return false; }
  // Executes one app.open_* screen open or reader.* menu operation named by
  // its exact protocol action string. Deferred while the Voice overlay is open.
  virtual bool twinOpenAction(const char* action) {
    (void)action;
    return false;
  }
  // Prechecks the local music library and queues playing the 0-based index on
  // Multimedia. Ok means playback will start (immediately or once the Voice
  // overlay closes); failure fills info with the known library count/index.
  virtual MediaPlayStatus twinMediaPlay(int index, MediaPlayInfo& info) {
    (void)index;
    (void)info;
    return MediaPlayStatus::NotAvailable;
  }
  // Resolves a title/artist/filename query against the local music library and
  // queues playback the same way twinMediaPlay(index) does. Default hosts that
  // only implement index playback reject named queries truthfully.
  virtual MediaPlayStatus twinMediaPlayQuery(const char* query, MediaPlayInfo& info) {
    (void)query;
    (void)info;
    return MediaPlayStatus::NotAvailable;
  }
  // Resolves a book title/filename query against recent books and local SD
  // storage, and queues opening that book. Deferred under the Voice overlay.
  virtual BookOpenStatus twinOpenBook(const char* query, BookOpenInfo& info) {
    (void)query;
    (void)info;
    return BookOpenStatus::NotAvailable;
  }
  // ── local book catalog upload (relay-side title matching) ──
  // A new control connection is up: the catalog may need to be offered again.
  virtual void twinCatalogReset() {}
  // Builds the next "catalog.chunk" frame into out; 0 when there is nothing to send.
  virtual size_t twinCatalogNextFrame(const char* deviceId, char* out, size_t cap) {
    (void)deviceId;
    (void)out;
    (void)cap;
    return 0;
  }
  // The frame built last reached the socket.
  virtual void twinCatalogFrameSent() {}
  // Monotonic count of completed render frames.
  virtual uint32_t twinSettledFrames() const = 0;

  // ── UI/menu hooks (active screen, or the screen under the Voice overlay) ──
  // Fills a compact projection of the active menu without enumerating rows.
  virtual bool twinUiInfo(UiInfo& info) {
    (void)info;
    return false;
  }
  // Enumerates one page (1-based page, 1..Limit::kUiPageMaxItems items) of the
  // active menu. Returns false when no menu is available.
  virtual UiActionStatus twinUiList(int32_t page, int32_t count, UiListPage& out) {
    (void)page;
    (void)count;
    (void)out;
    return UiActionStatus::NotAvailable;
  }
  // Opens a named screen/menu target. Implementations return NotAvailable for
  // unknown/unreachable targets.
  virtual UiActionStatus twinUiOpen(const char* target) {
    (void)target;
    return UiActionStatus::NotAvailable;
  }
  // Selects and activates a menu row by stable item id or 0-based index.
  virtual UiActionStatus twinUiSelect(const char* item, bool hasItem, int32_t index, bool hasIndex) {
    (void)item;
    (void)hasItem;
    (void)index;
    (void)hasIndex;
    return UiActionStatus::NotAvailable;
  }
  // Acts like the hardware/UI Back button on the active menu/screen.
  virtual UiActionStatus twinUiBack() { return UiActionStatus::NotAvailable; }

  // ── settings hooks (all keyed entries from getSettingsList) ──────────────
  virtual SettingStatus twinSettingsList(const char* category, int32_t page, int32_t count, SettingListPage& out) {
    (void)category;
    (void)page;
    (void)count;
    (void)out;
    return SettingStatus::NotFound;
  }
  virtual SettingStatus twinSettingsGet(const char* key, SettingDetailInfo& out) {
    (void)key;
    (void)out;
    return SettingStatus::NotFound;
  }
  virtual SettingStatus twinSettingsSet(const char* key, const SettingValueRef& value, SettingDetailInfo& out,
                                        bool& changed) {
    (void)key;
    (void)value;
    (void)out;
    changed = false;
    return SettingStatus::NotFound;
  }
};

// Physical keys call this before their normal handler. It only bumps an atomic
// counter; the main-loop executor observes it and preempts conflicting work.
void notifyLocalInput();
uint64_t localInputSequence();

}  // namespace DeviceTwin
