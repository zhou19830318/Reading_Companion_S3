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
//              entry, Back steps up one level.
//
// Radio is a small hub rather than one long station dump:
//   收藏电台 / 华语 / 国际 / 搜索
// Selecting a region (or a search) fetches candidates, probes each stream and
// shows only the ones that answer. A region list starts with a 重新扫描 row that
// bypasses the 12-hour cache and probes again. Confirm plays; holding Confirm
// toggles the highlighted station in 收藏电台. Back from a station list returns
// to the hub, Back from the hub returns to the tab bar, and Back there leaves
// the screen.
class MultimediaActivity final : public Activity {
 public:
  // autoPlayTrack >= 0 opens the local list with that track selected and
  // pushes MediaPlayerActivity on the next loop iteration (media.play).
  explicit MultimediaActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, int autoPlayTrack = -1)
      : Activity("Multimedia", renderer, mappedInput), autoPlayTrack(autoPlayTrack) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Tab : uint8_t { Local, Radio };
  enum class Focus : uint8_t { Tabs, List };
  enum class RadioPane : uint8_t { Menu, Stations };
  enum class RadioMode : uint8_t { None, Favorites, Chinese, Worldwide, Search };

  // Long enough for "城市广播 FM97.4" and well under the URL budget.
  static constexpr size_t kMaxQueryLength = 32;
  static constexpr int kRadioMenuRows = 4;
  // Hold window that turns Confirm into "toggle favourite" instead of "play".
  static constexpr uint32_t kFavoriteHoldMs = 800;

  void loadTracks();
  void openTrack();
  void enterTab();
  void moveRow(int delta);
  int rowCount() const;
  int listSelection() const;

  // Radio hub / list state.
  void startRadioMode(RadioMode mode, bool ignoreCache = false);
  void openRadioMenuRow();
  void openStation();
  // Region lists expose a 重新扫描 row at index 0; it maps to stationIndex -1.
  bool canRescan() const;
  void rescanStations();
  void loadFavorites();
  void toggleFavorite();
  const Radio::Station* currentStations() const;
  int currentStationCount() const;

  // Radio fetch needs Wi-Fi, which the user may have to pick first.
  void ensureWifiAndLoadRadio();
  void loadRadio();
  void startSearch();
  static void scanProgress(int done, int total);

  Tab tab = Tab::Local;
  int tabCursor = 0;
  Focus focus = Focus::Tabs;
  std::vector<std::string> tracks;
  int trackIndex = 0;
  int autoPlayTrack = -1;
  bool autoPlayPending = false;

  // Fixed-size station table: 24 x 243 B, no per-refresh allocation.
  Radio::Station stations[Radio::MAX_STATIONS]{};
  int stationCount = 0;
  Radio::Station favorites[Radio::MAX_FAVORITES]{};
  int favoriteCount = 0;
  int stationIndex = 0;
  int menuIndex = 0;
  RadioPane radioPane = RadioPane::Menu;
  RadioMode radioMode = RadioMode::None;
  bool radioLoaded = false;
  bool radioLoading = false;
  bool radioFailed = false;
  bool radioPendingFetch = false;
  // Set while the search flow waits for Wi-Fi, so the keyboard opens only after
  // the link is up (or not at all if the user cancels the Wi-Fi page).
  bool searchPendingKeyboard = false;
  // Likewise for 重新扫描: connect first, then start the scan without clearing
  // the current list; a cancelled connection leaves that list untouched.
  bool rescanPending = false;
  // Likewise for playback: a favourite can be opened from the local list with
  // the radio off. Connect first (openStream() refuses to run without lwIP),
  // then start the player from loop() where pushing an activity is safe.
  bool stationPendingPlay = false;
  // Set by 重新扫描; consumed by the next loadRadio() and cleared after it.
  bool radioIgnoreCache = false;
  // Empty = the default list; otherwise the last keyword.
  std::string searchQuery;

  // Progress of the on-device stream probe, shown in the loading popup.
  static MultimediaActivity* scanOwner;
  int scanDone = 0;
  int scanTotal = 0;
  bool favoriteHoldHandled = false;
  uint32_t confirmPressMs = 0;

  std::vector<TabInfo> tabInfos;

  ButtonNavigator buttonNavigator;
};
