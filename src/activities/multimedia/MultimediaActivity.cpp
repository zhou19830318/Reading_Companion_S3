#include "MultimediaActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <WifiIdleManager.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>
#include <variant>

#include "MappedInputManager.h"
#include "activities/multimedia/MediaPlayerActivity.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr const char* kMusicDir = "/music";
constexpr const char* kRadioCountry = "CN";
constexpr size_t kNameBufferSize = 128;

bool hasMp3Extension(const char* name) {
  const size_t len = strlen(name);
  if (len < 4) return false;
  const char* ext = name + len - 4;
  return ext[0] == '.' && (ext[1] == 'm' || ext[1] == 'M') && (ext[2] == 'p' || ext[2] == 'P') && (ext[3] == '3');
}

std::string stemOf(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}
}  // namespace

MultimediaActivity* MultimediaActivity::scanOwner = nullptr;

void MultimediaActivity::loadTracks() {
  tracks.clear();
  trackIndex = 0;

  auto dir = Storage.open(kMusicDir);
  if (!dir || !dir.isDirectory()) {
    LOG_INF("MM", "no %s directory", kMusicDir);
    return;
  }
  dir.rewindDirectory();

  char name[kNameBufferSize];
  // Reserve the ceiling: push_back growth would copy every path three times.
  tracks.reserve(kMaxTracks);
  for (auto file = dir.openNextFile(); file && static_cast<int>(tracks.size()) < kMaxTracks;
       file = dir.openNextFile()) {
    if (file.isDirectory()) {
      continue;
    }
    const size_t nameLen = file.getName(name, sizeof(name));
    if (nameLen == 0 || name[0] == '.' || !hasMp3Extension(name)) {
      continue;
    }
    std::string path = kMusicDir;
    path += '/';
    path += name;
    tracks.push_back(std::move(path));
  }
  dir.close();

  std::sort(tracks.begin(), tracks.end());
  LOG_INF("MM", "%u tracks in %s", static_cast<unsigned>(tracks.size()), kMusicDir);
}

void MultimediaActivity::onEnter() {
  Activity::onEnter();
  // Labels never change while this screen is up (the language picker is a
  // different activity), so the tab vector is built once.
  tabInfos = {{tr(STR_MUSIC), true}, {tr(STR_RADIO), false}};
  loadTracks();
  loadFavorites();
  requestUpdate();
}

void MultimediaActivity::onExit() {
  Activity::onExit();
  scanOwner = nullptr;
  tracks.clear();
  tracks.shrink_to_fit();
  searchQuery.clear();
  searchQuery.shrink_to_fit();
}

int MultimediaActivity::rowCount() const {
  if (tab == Tab::Local) {
    return static_cast<int>(tracks.size());
  }
  if (radioPane == RadioPane::Menu) {
    return kRadioMenuRows;
  }
  return currentStationCount() + (canRescan() ? 1 : 0);
}

bool MultimediaActivity::canRescan() const {
  // Favourites are local and search is uncached, so only the auto-scanned
  // regions have a 12-hour cache worth bypassing.
  return radioMode == RadioMode::Chinese || radioMode == RadioMode::Worldwide;
}

int MultimediaActivity::listSelection() const {
  if (focus != Focus::List) {
    return -1;
  }
  if (tab == Tab::Local) {
    return trackIndex;
  }
  if (radioPane == RadioPane::Menu) {
    return menuIndex;
  }
  // stationIndex -1 is the 重新扫描 row; actual stations start at row 1.
  if (canRescan()) {
    return stationIndex < 0 ? 0 : stationIndex + 1;
  }
  return stationIndex;
}

const Radio::Station* MultimediaActivity::currentStations() const {
  return radioMode == RadioMode::Favorites ? favorites : stations;
}

int MultimediaActivity::currentStationCount() const {
  return radioMode == RadioMode::Favorites ? favoriteCount : stationCount;
}

void MultimediaActivity::loadFavorites() {
  favoriteCount = Radio::loadFavorites(favorites, Radio::MAX_FAVORITES);
  if (favoriteCount < 0) {
    favoriteCount = 0;
  }
}

void MultimediaActivity::openTrack() {
  if (trackIndex < 0 || trackIndex >= static_cast<int>(tracks.size())) {
    return;
  }
  // Hand the whole playlist over so the player can go previous/next without
  // reaching back into this screen.
  std::vector<MediaItem> playlist;
  playlist.reserve(tracks.size());
  for (const std::string& path : tracks) {
    playlist.push_back({stemOf(path), path, /*stream=*/false});
  }
  // Push, not replace: stopping playback lands back on the list.
  activityManager.pushActivity(
      std::make_unique<MediaPlayerActivity>(renderer, mappedInput, std::move(playlist), trackIndex));
}

void MultimediaActivity::openStation() {
  const int count = currentStationCount();
  if (stationIndex < 0 || stationIndex >= count) {
    return;
  }
  // A stream needs the radio up before the player task runs: without Wi-Fi the
  // first socket/DNS call asserts inside lwIP (tcpip core lock is NULL). The
  // favourites list lives on SD and is reachable offline, so ask for the link
  // here and play once it is up; a cancelled connection stays on the list.
  if (!WiFi.isConnected()) {
    auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
    if (!wifi) {
      LOG_ERR("MM", "OOM: Wi-Fi selection");
      return;
    }
    stationPendingPlay = true;
    startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
      if (result.isCancelled || !WiFi.isConnected()) {
        stationPendingPlay = false;
      }
    });
    return;
  }
  const Radio::Station* list = currentStations();
  std::vector<MediaItem> playlist;
  playlist.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    playlist.push_back({list[i].name, list[i].url, /*stream=*/true});
  }
  activityManager.pushActivity(
      std::make_unique<MediaPlayerActivity>(renderer, mappedInput, std::move(playlist), stationIndex));
}

void MultimediaActivity::toggleFavorite() {
  const int count = currentStationCount();
  if (stationIndex < 0 || stationIndex >= count) {
    return;
  }
  const Radio::Station& target = currentStations()[stationIndex];

  int found = -1;
  for (int i = 0; i < favoriteCount; ++i) {
    if (Radio::sameStation(favorites[i], target)) {
      found = i;
      break;
    }
  }

  if (found >= 0) {
    for (int i = found; i + 1 < favoriteCount; ++i) {
      favorites[i] = favorites[i + 1];
    }
    --favoriteCount;
    if (radioMode == RadioMode::Favorites) {
      stationCount = favoriteCount;
      if (stationIndex >= stationCount) {
        stationIndex = std::max(0, stationCount - 1);
      }
    }
    LOG_INF("MM", "removed favorite: %s", target.name);
  } else {
    if (favoriteCount >= Radio::MAX_FAVORITES) {
      LOG_INF("MM", "favorite list full");
      return;
    }
    favorites[favoriteCount++] = target;
    LOG_INF("MM", "added favorite: %s", target.name);
  }

  Radio::saveFavorites(favorites, favoriteCount);
  requestUpdate();
}

void MultimediaActivity::startRadioMode(RadioMode mode, bool ignoreCache) {
  radioMode = mode;
  radioIgnoreCache = ignoreCache;
  radioPane = RadioPane::Stations;
  stationIndex = 0;
  stationCount = 0;
  radioLoaded = false;
  radioFailed = false;
  favoriteHoldHandled = false;
  if (mode != RadioMode::Search) {
    searchQuery.clear();
  }

  if (mode == RadioMode::Favorites) {
    radioIgnoreCache = false;
    loadFavorites();
    stationCount = favoriteCount;
    radioLoaded = true;
    requestUpdate();
    return;
  }

  ensureWifiAndLoadRadio();
  requestUpdate();
}

void MultimediaActivity::openRadioMenuRow() {
  switch (menuIndex) {
    case 0:
      startRadioMode(RadioMode::Favorites);
      break;
    case 1:
      startRadioMode(RadioMode::Chinese);
      break;
    case 2:
      startRadioMode(RadioMode::Worldwide);
      break;
    case 3:
      startSearch();
      break;
    default:
      break;
  }
}

void MultimediaActivity::loadRadio() {
  if (radioLoading || radioMode == RadioMode::Favorites || radioMode == RadioMode::None) {
    return;
  }
  radioLoading = true;
  radioFailed = false;
  scanDone = 0;
  scanTotal = 0;
  // Paint the popup before the blocking fetch: a 2-5 s dead frame reads as a hang.
  requestUpdateAndWait();

  WIFI_IDLE.arm();
  WIFI_IDLE.hold();
  const char* country = radioMode == RadioMode::Worldwide ? nullptr : kRadioCountry;
  scanOwner = this;
  if (radioMode == RadioMode::Search) {
    stationCount = Radio::searchStations(stations, Radio::MAX_STATIONS, searchQuery.c_str(), country, &scanProgress);
  } else {
    stationCount = Radio::fetchStations(stations, Radio::MAX_STATIONS, country, &scanProgress, radioIgnoreCache);
  }
  radioIgnoreCache = false;
  scanOwner = nullptr;
  WIFI_IDLE.release();

  radioLoading = false;
  radioLoaded = true;
  radioFailed = stationCount < 0;
  if (radioFailed) {
    stationCount = 0;
  }
  // An empty region list leaves the 重新扫描 row selected, so Confirm can retry
  // immediately instead of pointing at a row that does not exist.
  stationIndex = stationCount > 0 || !canRescan() ? 0 : -1;
  requestUpdate();
}

void MultimediaActivity::rescanStations() {
  if (!canRescan() || radioLoading || rescanPending) {
    return;
  }
  // Reconnect before clearing the station list. WifiSelectionActivity tries the
  // saved networks first; a cancel/failure returns to the existing list instead
  // of showing the generic "no Wi-Fi" error screen.
  if (!WiFi.isConnected()) {
    auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
    if (!wifi) {
      LOG_ERR("MM", "OOM: Wi-Fi selection");
      return;
    }
    rescanPending = true;
    startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
      if (result.isCancelled || !WiFi.isConnected()) {
        rescanPending = false;
      }
    });
    return;
  }
  LOG_INF("MM", "rescan requested for region %d", static_cast<int>(radioMode));
  startRadioMode(radioMode, /*ignoreCache=*/true);
}

void MultimediaActivity::scanProgress(int done, int total) {
  if (scanOwner == nullptr) {
    return;
  }
  scanOwner->scanDone = done;
  scanOwner->scanTotal = total;
  // loadRadio() is blocking the main loop, so a deferred update would never be
  // painted. Waiting here is what makes the probe progress visible.
  scanOwner->requestUpdateAndWait();
}

void MultimediaActivity::ensureWifiAndLoadRadio() {
  if (WiFi.isConnected()) {
    loadRadio();
    return;
  }
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    LOG_ERR("MM", "OOM: Wi-Fi selection");
    radioFailed = true;
    radioLoaded = true;
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled || !WiFi.isConnected()) {
      radioFailed = true;
      radioLoaded = true;
      requestUpdate();
      return;
    }
    // The result handler runs inside the activity manager's loop; the blocking
    // fetch gets its own iteration.
    radioPendingFetch = true;
  });
}

void MultimediaActivity::startSearch() {
  // Ask for Wi-Fi before the keyboard: typing first and only then discovering
  // that the link is down is the confusing "no Wi-Fi" error users hit before.
  // WifiSelectionActivity auto-connects a saved network and falls back to the
  // network list, so this is one prompt either way.
  if (!WiFi.isConnected()) {
    auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
    if (!wifi) {
      LOG_ERR("MM", "OOM: Wi-Fi selection");
      return;
    }
    searchPendingKeyboard = true;
    startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
      if (result.isCancelled || !WiFi.isConnected()) {
        // No error screen: a cancelled or failed connection just returns to
        // the radio hub, where the user can pick another entry.
        searchPendingKeyboard = false;
      }
    });
    return;
  }

  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_RADIO_SEARCH), searchQuery,
                                                           kMaxQueryLength, InputType::Text);
  if (!keyboard) {
    LOG_ERR("MM", "OOM: search keyboard");
    return;
  }
  // Typing takes longer than the idle timeout, so keep the radio up while the
  // keyboard owns the screen; the fetch itself arm/holds again afterwards.
  WIFI_IDLE.arm();
  WIFI_IDLE.hold();
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    WIFI_IDLE.release();
    if (result.isCancelled || !std::holds_alternative<KeyboardResult>(result.data)) {
      return;
    }
    const std::string& text = std::get<KeyboardResult>(result.data).text;
    if (text.empty()) {
      return;
    }
    searchQuery = text;
    radioMode = RadioMode::Search;
    radioPane = RadioPane::Stations;
    stationIndex = 0;
    stationCount = 0;
    radioLoaded = false;
    radioFailed = false;
    radioPendingFetch = true;
    requestUpdate();
  });
}

void MultimediaActivity::enterTab() {
  tab = tabCursor == 0 ? Tab::Local : Tab::Radio;
  focus = Focus::List;
  if (tab == Tab::Radio) {
    radioPane = RadioPane::Menu;
    menuIndex = 0;
  }
  requestUpdate();
}

void MultimediaActivity::moveRow(int delta) {
  if (tab == Tab::Local) {
    const int rows = static_cast<int>(tracks.size());
    if (rows <= 0) {
      return;
    }
    trackIndex =
        delta > 0 ? ButtonNavigator::nextIndex(trackIndex, rows) : ButtonNavigator::previousIndex(trackIndex, rows);
    return;
  }

  if (radioPane == RadioPane::Menu) {
    menuIndex = delta > 0 ? ButtonNavigator::nextIndex(menuIndex, kRadioMenuRows)
                          : ButtonNavigator::previousIndex(menuIndex, kRadioMenuRows);
    return;
  }

  const int rows = rowCount();
  if (rows <= 0) {
    return;
  }
  // Move the visible row (the rescan action plus the stations), then map it
  // back to the station index; -1 still means the rescan row.
  int row = canRescan() ? stationIndex + 1 : stationIndex;
  row = delta > 0 ? ButtonNavigator::nextIndex(row, rows) : ButtonNavigator::previousIndex(row, rows);
  stationIndex = canRescan() ? row - 1 : row;
}

void MultimediaActivity::loop() {
  // The Wi-Fi page has popped; its result handler cannot push the keyboard
  // itself, so open it here on the next loop iteration.
  if (searchPendingKeyboard) {
    searchPendingKeyboard = false;
    startSearch();
    return;
  }
  if (rescanPending) {
    rescanPending = false;
    rescanStations();
    return;
  }
  // Wi-Fi picker from openStation() has popped: start the player now that the
  // radio is up. Pushing an activity from a result handler is not allowed, so
  // the request is carried over to this loop iteration.
  if (stationPendingPlay) {
    stationPendingPlay = false;
    if (WiFi.isConnected()) {
      openStation();
    }
    return;
  }

  if (radioPendingFetch && !radioLoading) {
    radioPendingFetch = false;
    if (WiFi.isConnected()) {
      loadRadio();
    } else {
      ensureWifiAndLoadRadio();
    }
    return;
  }

  if (focus == Focus::Tabs) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      tabCursor = 0;
      requestUpdate();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      tabCursor = 1;
      requestUpdate();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        mappedInput.wasReleased(MappedInputManager::Button::Down)) {
      enterTab();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      onGoHome(HomeMenuItem::MULTIMEDIA);
    }
    return;
  }

  // List focus: Back steps up one level instead of leaving the screen. From a
  // station list that is the radio hub, from the hub it is the tab bar.
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (tab == Tab::Radio && radioPane == RadioPane::Stations) {
      radioPane = RadioPane::Menu;
      favoriteHoldHandled = false;
    } else {
      focus = Focus::Tabs;
      tabCursor = tab == Tab::Local ? 0 : 1;
    }
    requestUpdate();
    return;
  }

  // Left/Right are handled by the navigator together with Up/Down. Handling them
  // here as well moved every row twice per press.
  if (rowCount() > 0) {
    buttonNavigator.onNext([this] {
      moveRow(+1);
      requestUpdate();
    });
    buttonNavigator.onPrevious([this] {
      moveRow(-1);
      requestUpdate();
    });
  }

  // Long-press Confirm toggles the highlighted station in 收藏电台; a short
  // press plays it. The rescan row (-1) only reacts to a short press.
  if (tab == Tab::Radio && radioPane == RadioPane::Stations && rowCount() > 0) {
    // Measure the Confirm press itself: getHeldTime() starts at the first key
    // of the sequence, so a direction still held when Confirm goes down would
    // otherwise look like a long press immediately.
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      confirmPressMs = millis();
    }
    if (stationIndex >= 0 && mappedInput.isPressed(MappedInputManager::Button::Confirm) && confirmPressMs != 0 &&
        millis() - confirmPressMs >= kFavoriteHoldMs && !favoriteHoldHandled) {
      favoriteHoldHandled = true;
      toggleFavorite();
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      const bool wasFavoriteHold = favoriteHoldHandled;
      favoriteHoldHandled = false;
      confirmPressMs = 0;
      if (!wasFavoriteHold) {
        if (stationIndex < 0) {
          rescanStations();
        } else {
          openStation();
        }
      }
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (tab == Tab::Local) {
      openTrack();
    } else if (radioPane == RadioPane::Menu) {
      openRadioMenuRow();
    }
  }
}

void MultimediaActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  const char* headerTitle = tr(STR_MULTIMEDIA);
  const char* headerSubtitle = nullptr;
  if (tab == Tab::Radio) {
    headerTitle = tr(STR_RADIO);
    if (focus == Focus::List && radioPane == RadioPane::Stations) {
      switch (radioMode) {
        case RadioMode::Favorites:
          headerTitle = tr(STR_RADIO_FAVORITES);
          break;
        case RadioMode::Chinese:
          headerTitle = tr(STR_RADIO_CN);
          break;
        case RadioMode::Worldwide:
          headerTitle = tr(STR_RADIO_WORLD);
          break;
        case RadioMode::Search:
          headerTitle = tr(STR_RADIO_SEARCH);
          break;
        default:
          break;
      }
      headerSubtitle = tr(STR_RADIO_FAVORITE_HINT);
    }
  }
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, headerTitle, headerSubtitle);

  const int tabTop = metrics.topPadding + metrics.headerHeight;
  // Mark the tab under the cursor while the tab bar has focus, so the two levels
  // are unambiguous; once the list owns the keys the active tab stays marked.
  const int activeTab = tab == Tab::Local ? 0 : 1;
  tabInfos[0].selected = focus == Focus::Tabs ? tabCursor == 0 : activeTab == 0;
  tabInfos[1].selected = focus == Focus::Tabs ? tabCursor == 1 : activeTab == 1;
  GUI.drawTabBar(renderer, Rect{0, tabTop, pageWidth, metrics.tabBarHeight}, tabInfos, focus == Focus::Tabs);

  const int contentTop = tabTop + metrics.tabBarHeight + metrics.verticalSpacing;
  const int contentHeight = pageHeight - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing * 2;
  const int selection = listSelection();

  if (tab == Tab::Local) {
    const int count = static_cast<int>(tracks.size());
    if (count == 0) {
      // The Chinese empty-state line is wider than a portrait screen, and this
      // frame is painted once before the track scan finishes. Wrap it rather
      // than drawing clipped pixels off both edges (and logging GFX errors).
      const int emptyWidth = pageWidth - metrics.contentSidePadding * 2;
      const auto emptyLines = renderer.wrappedText(UI_10_FONT_ID, tr(STR_NO_MUSIC), emptyWidth, 3);
      const int lineHeight = std::max(1, renderer.getLineHeight(UI_10_FONT_ID));
      int emptyY = contentTop + contentHeight / 2 - (static_cast<int>(emptyLines.size()) - 1) * lineHeight / 2;
      for (const auto& line : emptyLines) {
        renderer.drawCenteredText(UI_10_FONT_ID, emptyY, line.c_str());
        emptyY += lineHeight;
      }
    } else {
      GUI.drawList(
          renderer, Rect{0, contentTop, pageWidth, contentHeight}, count, selection,
          [this](int index) { return stemOf(tracks[index]); }, nullptr, [](int) { return UIIcon::Media; });
    }
  } else if (radioPane == RadioPane::Menu) {
    GUI.drawList(
        renderer, Rect{0, contentTop, pageWidth, contentHeight}, kRadioMenuRows, selection,
        [](int index) {
          switch (index) {
            case 0:
              return std::string(tr(STR_RADIO_FAVORITES));
            case 1:
              return std::string(tr(STR_RADIO_CN));
            case 2:
              return std::string(tr(STR_RADIO_WORLD));
            default:
              return std::string(tr(STR_RADIO_SEARCH));
          }
        },
        [this](int index) { return index == 0 ? std::to_string(favoriteCount) : std::string(); },
        [](int) { return UIIcon::Media; });
  } else if (radioLoading) {
    char message[64];
    if (scanTotal > 0) {
      snprintf(message, sizeof(message), tr(STR_RADIO_SCAN), scanDone, scanTotal);
    } else {
      snprintf(message, sizeof(message), "%s", tr(STR_RADIO_LOADING));
    }
    const Rect popup = GUI.drawPopup(renderer, message, scanTotal > 0);
    if (scanTotal > 0) {
      GUI.fillPopupProgress(renderer, popup, scanDone * 100 / scanTotal);
    }
  } else if (radioFailed) {
    renderer.drawCenteredText(UI_10_FONT_ID, contentTop + contentHeight / 2 - 12, tr(STR_RADIO_FAILED));
    renderer.drawCenteredText(SMALL_FONT_ID, contentTop + contentHeight / 2 + 14, tr(STR_RADIO_NEED_WIFI));
  } else {
    // The rescan action occupies row 0 in the auto-scanned region lists; every
    // other row maps to a station by subtracting that offset.
    const int stationOffset = canRescan() ? 1 : 0;
    GUI.drawList(
        renderer, Rect{0, contentTop, pageWidth, contentHeight}, rowCount(), selection,
        [this, stationOffset](int index) {
          if (stationOffset == 1 && index == 0) {
            return std::string(tr(STR_RADIO_RESCAN));
          }
          return std::string(currentStations()[index - stationOffset].name);
        },
        nullptr, [](int) { return UIIcon::Media; });
    if (currentStationCount() == 0) {
      const char* empty = radioMode == RadioMode::Favorites ? tr(STR_RADIO_FAVORITES_EMPTY) : tr(STR_RADIO_SCAN_EMPTY);
      renderer.drawCenteredText(SMALL_FONT_ID, contentTop + contentHeight - 30, empty);
    }
  }

  const auto labels = focus == Focus::Tabs
                          ? mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT))
                          : mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
