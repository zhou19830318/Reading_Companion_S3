#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "./FileBrowserActivity.h"
#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"
#include "util/ButtonNavigator.h"

struct RecentBook;
struct Rect;

class HomeActivity final : public Activity {
  int selectorIndex = 0;  // 0 = preview card, 1..N = grid tiles
  int previewIndex = 0;   // which preview book the cover card shows
  // Hold a direction to cross several tiles per refresh: same fast cadence as
  // the list menus (interval, start delay).
  ButtonNavigator buttonNavigator{120, 450};
  bool recentsLoading = false;
  bool recentsLoaded = false;
  bool coverRendered = false;      // Track if cover has been rendered once
  bool coverBufferStored = false;  // Track if cover buffer is stored
  uint8_t* coverBuffer = nullptr;  // HomeActivity's own buffer for cover image
  size_t coverBufferSize = 0;      // Bytes allocated to coverBuffer
  // Logical rect last passed to drawRecentBookCover. The cover snapshot only
  // needs to cover this region, not the entire framebuffer, so we cache the
  // tile instead of all 48 KB. Set in render() before the call.
  int coverRectX = 0;
  int coverRectY = 0;
  int coverRectW = 0;
  int coverRectH = 0;
  std::vector<RecentBook> recentBooks;
  std::vector<std::string> gridLabels;
  std::vector<UIIcon> gridIcons;
  const HomeMenuItem initialMenuItem;

  // Home menu grid is fixed at four columns x three rows. Four columns is the
  // narrowest cell that still fits a four-character CJK label on one line at
  // the 10 pt UI font with the SD-loaded fallback face.
  static constexpr int GRID_COLUMNS = 4;

  // Convert HomeMenuItem to menu index (used in onEnter)
  static int menuItemToIndex(HomeMenuItem item) {
    switch (item) {
      case HomeMenuItem::FILE_BROWSER:
        return 0;
      case HomeMenuItem::RECENTS:
        return 1;
      case HomeMenuItem::REVIEW:
        return 2;
      case HomeMenuItem::CALENDAR:
        return 3;
      case HomeMenuItem::MANAGEMENT:
        return 4;
      case HomeMenuItem::WEREAD:
        return 5;
      case HomeMenuItem::MARKETS:
        return 6;
      case HomeMenuItem::VOICE:
        return 7;
#if defined(ONEPAGE_S3)
      case HomeMenuItem::MULTIMEDIA:
        return 8;
      case HomeMenuItem::FILE_TRANSFER:
        return 9;
      case HomeMenuItem::PIGEON:
        return 10;
      case HomeMenuItem::SETTINGS_MENU:
        return 11;
#else
      case HomeMenuItem::FILE_TRANSFER:
        return 8;
      case HomeMenuItem::PIGEON:
        return 9;
      case HomeMenuItem::SETTINGS_MENU:
        return 10;
#endif
      default:
        return 0;
    }
  }

  // Convert menu index to HomeMenuItem (used in loop)
  static HomeMenuItem indexToMenuItem(int idx) {
    switch (idx) {
      case 0:
        return HomeMenuItem::FILE_BROWSER;
      case 1:
        return HomeMenuItem::RECENTS;
      case 2:
        return HomeMenuItem::REVIEW;
      case 3:
        return HomeMenuItem::CALENDAR;
      case 4:
        return HomeMenuItem::MANAGEMENT;
      case 5:
        return HomeMenuItem::WEREAD;
      case 6:
        return HomeMenuItem::MARKETS;
      case 7:
        return HomeMenuItem::VOICE;
#if defined(ONEPAGE_S3)
      case 8:
        return HomeMenuItem::MULTIMEDIA;
      case 9:
        return HomeMenuItem::FILE_TRANSFER;
      case 10:
        return HomeMenuItem::PIGEON;
      case 11:
        return HomeMenuItem::SETTINGS_MENU;
#else
      case 8:
        return HomeMenuItem::FILE_TRANSFER;
      case 9:
        return HomeMenuItem::PIGEON;
      case 10:
        return HomeMenuItem::SETTINGS_MENU;
#endif
      default:
        return HomeMenuItem::NONE;
    }
  }
  void onSelectBook(const std::string& path);
  void onFileBrowserOpen();
  void onRecentsOpen();
  void onSettingsOpen();
  void onFileTransferOpen();
  void onReviewOpen();
  void onVoiceOpen();
  void onPigeonOpen();

  void buildMenu();
  void activateMenuItem(HomeMenuItem item);
  void moveFocus(int dir);
  bool storeCoverBuffer();    // Store frame buffer for cover image
  bool restoreCoverBuffer();  // Restore frame buffer from stored cover
  void freeCoverBuffer();     // Free the stored cover buffer
  void loadRecentBooks(int maxBooks);
  void loadRecentCovers(int coverHeight);

 public:
  explicit HomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                        HomeMenuItem initialMenuItemValue = HomeMenuItem::NONE)
      : Activity("Home", renderer, mappedInput), initialMenuItem(initialMenuItemValue) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool allowPreIndex() const override { return true; }

  // digital-twin ui hooks
  bool twinUiInfo(DeviceTwin::UiInfo& info) override;
  DeviceTwin::UiActionStatus twinUiList(int32_t page, int32_t count, DeviceTwin::UiListPage& out) override;
  DeviceTwin::UiActionStatus twinUiSelect(const char* item, bool hasItem, int32_t index, bool hasIndex) override;
  DeviceTwin::UiActionStatus twinUiBack() override;
};
