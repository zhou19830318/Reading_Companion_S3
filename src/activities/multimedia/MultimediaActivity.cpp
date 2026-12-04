#include "MultimediaActivity.h"

#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <WifiIdleManager.h>

#include <algorithm>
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
  requestUpdate();
}

void MultimediaActivity::onExit() {
  Activity::onExit();
  tracks.clear();
  tracks.shrink_to_fit();
  searchQuery.clear();
  searchQuery.shrink_to_fit();
}

int MultimediaActivity::rowCount() const {
  if (tab == Tab::Local) {
    return static_cast<int>(tracks.size());
  }
  // The fixed rows exist even when the list is empty so the user can retry the
  // other region or search without leaving the screen.
  return kRadioFixedRows + stationCount;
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
  const int index = rowIndex - kRadioFixedRows;
  if (index < 0 || index >= stationCount) {
    return;
  }
  std::vector<MediaItem> playlist;
  playlist.reserve(static_cast<size_t>(stationCount));
  for (int i = 0; i < stationCount; ++i) {
    playlist.push_back({stations[i].name, stations[i].url, /*stream=*/true});
  }
  activityManager.pushActivity(
      std::make_unique<MediaPlayerActivity>(renderer, mappedInput, std::move(playlist), index));
}

void MultimediaActivity::loadRadio() {
  if (radioLoading) {
    return;
  }
  radioLoading = true;
  radioFailed = false;
  // Paint the popup before the blocking fetch: a 2-5 s dead frame reads as a hang.
  requestUpdateAndWait();

  WIFI_IDLE.arm();
  WIFI_IDLE.hold();
  const char* country = radioWorldwide ? nullptr : kRadioCountry;
  stationCount = searchQuery.empty()
                     ? Radio::fetchStations(stations, Radio::MAX_STATIONS, country)
                     : Radio::searchStations(stations, Radio::MAX_STATIONS, searchQuery.c_str(), country);
  WIFI_IDLE.release();

  radioLoading = false;
  radioLoaded = true;
  radioFailed = stationCount < 0;
  if (radioFailed) {
    stationCount = 0;
  }
  rowIndex = 0;
  requestUpdate();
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

void MultimediaActivity::toggleRadioRegion() {
  radioWorldwide = !radioWorldwide;
  radioLoaded = false;
  stationCount = 0;
  rowIndex = kRadioFixedRows - 1;  // stay on the region row
  radioPendingFetch = true;
  requestUpdate();
}

void MultimediaActivity::startSearch() {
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
    radioLoaded = false;
    stationCount = 0;
    radioPendingFetch = true;
    requestUpdate();
  });
}

void MultimediaActivity::clearSearch() {
  searchQuery.clear();
  radioLoaded = false;
  stationCount = 0;
  rowIndex = 0;
  radioPendingFetch = true;
  requestUpdate();
}

void MultimediaActivity::enterTab() {
  tab = tabCursor == 0 ? Tab::Local : Tab::Radio;
  focus = Focus::List;
  requestUpdate();
  if (tab == Tab::Radio && !radioLoaded && !radioLoading && !radioPendingFetch) {
    // First visit: ask for Wi-Fi (or use the live link) then fill the list.
    ensureWifiAndLoadRadio();
  }
}

void MultimediaActivity::moveRow(int delta) {
  const int rows = rowCount();
  if (rows <= 0) {
    return;
  }
  if (tab == Tab::Local) {
    trackIndex =
        delta > 0 ? ButtonNavigator::nextIndex(trackIndex, rows) : ButtonNavigator::previousIndex(trackIndex, rows);
  } else {
    rowIndex = delta > 0 ? ButtonNavigator::nextIndex(rowIndex, rows) : ButtonNavigator::previousIndex(rowIndex, rows);
  }
}

void MultimediaActivity::loop() {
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
      finish();
    }
    return;
  }

  // List focus: Back steps up to the tab bar instead of leaving the screen.
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    focus = Focus::Tabs;
    tabCursor = tab == Tab::Local ? 0 : 1;
    requestUpdate();
    return;
  }

  // Left/Right step exactly one row; Up/Down go through the navigator so holding
  // the key keeps scrolling.
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    moveRow(-1);
    requestUpdate();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    moveRow(+1);
    requestUpdate();
    return;
  }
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

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (tab == Tab::Local) {
      openTrack();
    } else if (rowIndex == 0) {
      if (searchQuery.empty()) {
        startSearch();
      } else {
        clearSearch();
      }
    } else if (rowIndex == 1) {
      toggleRadioRegion();
    } else {
      openStation();
    }
  }
}

void MultimediaActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_MULTIMEDIA),
                 searchQuery.empty() ? nullptr : searchQuery.c_str());

  const int tabTop = metrics.topPadding + metrics.headerHeight;
  // Mark the tab under the cursor while the tab bar has focus, so the two levels
  // are unambiguous; once the list owns the keys the active tab stays marked.
  const int activeTab = tab == Tab::Local ? 0 : 1;
  tabInfos[0].selected = focus == Focus::Tabs ? tabCursor == 0 : activeTab == 0;
  tabInfos[1].selected = focus == Focus::Tabs ? tabCursor == 1 : activeTab == 1;
  GUI.drawTabBar(renderer, Rect{0, tabTop, pageWidth, metrics.tabBarHeight}, tabInfos, focus == Focus::Tabs);

  const int contentTop = tabTop + metrics.tabBarHeight + metrics.verticalSpacing;
  const int contentHeight = pageHeight - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing * 2;
  const int selection = focus == Focus::List ? (tab == Tab::Local ? trackIndex : rowIndex) : -1;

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
  } else if (radioLoading) {
    GUI.drawPopup(renderer, tr(STR_RADIO_LOADING));
  } else if (radioFailed) {
    renderer.drawCenteredText(UI_10_FONT_ID, contentTop + contentHeight / 2 - 12, tr(STR_RADIO_FAILED));
    renderer.drawCenteredText(SMALL_FONT_ID, contentTop + contentHeight / 2 + 14, tr(STR_RADIO_NEED_WIFI));
  } else {
    GUI.drawList(
        renderer, Rect{0, contentTop, pageWidth, contentHeight}, rowCount(), selection,
        [this](int index) {
          if (index == 0) {
            return std::string(searchQuery.empty() ? tr(STR_RADIO_SEARCH) : tr(STR_RADIO_CLEAR_SEARCH));
          }
          if (index == 1) {
            return std::string(tr(STR_RADIO_REGION));
          }
          return std::string(stations[index - kRadioFixedRows].name);
        },
        nullptr, [](int) { return UIIcon::Media; },
        [this](int index) {
          if (index == 0) {
            return searchQuery;
          }
          if (index == 1) {
            return std::string(radioWorldwide ? tr(STR_RADIO_WORLD) : tr(STR_RADIO_CN));
          }
          return std::string();
        });
    if (stationCount == 0) {
      const char* empty = searchQuery.empty() ? tr(STR_RADIO_EMPTY) : tr(STR_RADIO_SEARCH_EMPTY);
      renderer.drawCenteredText(SMALL_FONT_ID, contentTop + contentHeight - 30, empty);
    }
  }

  const auto labels = focus == Focus::Tabs
                          ? mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT))
                          : mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
