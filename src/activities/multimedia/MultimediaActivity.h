#pragma once

#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"
#include "network/RadioBrowser.h"
#include "util/ButtonNavigator.h"

// Entry screen for audio playback. Two levels of focus:
//   tab bar  — the selection starts here on 本地音乐; Left/Right move between
//              音乐 and 网络电台, Confirm opens the highlighted one.
//   list     — Up/Down or Left/Right move through the rows, Confirm plays the
//              entry, Back returns to the tab bar (and leaves from there).
//
// The radio list starts with two fixed rows: 搜索 (keyword, or 返回默认列表 while
// a search is active) and 地区 (华语 / 国际). Stations follow.
// Confirm pushes the player so Back lands back on this list.
class MultimediaActivity final : public Activity {
 public:
  explicit MultimediaActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("Multimedia", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Tab : uint8_t { Local, Radio };
  enum class Focus : uint8_t { Tabs, List };

  // 128 tracks x ~200 B of path is ~25 KB of heap, allocated once per visit.
  static constexpr int kMaxTracks = 128;
  // Long enough for "城市广播 FM97.4" and well under the URL budget.
  static constexpr size_t kMaxQueryLength = 32;
  // 搜索 + 地区 rows above the station list.
  static constexpr int kRadioFixedRows = 2;

  void loadTracks();
  void openTrack();
  void enterTab();
  void moveRow(int delta);
  int rowCount() const;

  // Radio: fetch needs Wi-Fi, which the user may have to pick first.
  void ensureWifiAndLoadRadio();
  void loadRadio();
  void openStation();
  void toggleRadioRegion();
  void startSearch();
  void clearSearch();

  Tab tab = Tab::Local;
  int tabCursor = 0;
  Focus focus = Focus::Tabs;
  std::vector<std::string> tracks;
  int trackIndex = 0;

  // Fixed-size station table: 24 x 243 B, no per-refresh allocation.
  Radio::Station stations[Radio::MAX_STATIONS]{};
  int stationCount = 0;
  int rowIndex = 0;  // 0 = search, 1 = region, 2.. = stations
  bool radioLoaded = false;
  bool radioLoading = false;
  bool radioFailed = false;
  bool radioPendingFetch = false;
  bool radioWorldwide = false;
  // Empty = the default most-clicked list; otherwise the last keyword.
  std::string searchQuery;
  std::vector<TabInfo> tabInfos;

  ButtonNavigator buttonNavigator;
};
