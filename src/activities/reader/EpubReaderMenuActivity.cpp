#include "EpubReaderMenuActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>

#include <cstdio>

#include "BoardFeatures.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "pomodoro/PomodoroSession.h"

namespace {

const char* readerMenuActionId(EpubReaderMenuActivity::MenuAction action) {
  using MenuAction = EpubReaderMenuActivity::MenuAction;
  switch (action) {
    case MenuAction::SELECT_CHAPTER:
      return "reader.open_chapters";
    case MenuAction::FOOTNOTES:
      return "reader.open_footnotes";
    case MenuAction::BOOKMARKS:
      return "reader.open_bookmarks";
    case MenuAction::TOGGLE_BOOKMARK:
      return "reader.toggle_bookmark";
    case MenuAction::ASK_AI:
      return "reader.open_ask_ai";
    case MenuAction::CHAPTER_SUMMARY:
      return "reader.open_chapter_summary";
    case MenuAction::BOOK_INTRO:
      return "reader.open_book_intro";
    case MenuAction::READ_ALOUD:
      return "reader.start_read_aloud";
    case MenuAction::VOICE_NOTE:
      return "reader.open_voice_note";
    case MenuAction::DICTIONARY:
      return "reader.open_dictionary";
    case MenuAction::REVIEW:
      return "app.open_review";
    case MenuAction::ROTATE_SCREEN:
      return "reader.rotate_screen";
    case MenuAction::AUTO_PAGE_TURN:
      return "reader.toggle_auto_page_turn";
    case MenuAction::FOCUS_TIMER:
      return "reader.open_focus_timer";
    case MenuAction::FOCUS_END:
      return "reader.end_focus_timer";
    case MenuAction::GO_TO_PERCENT:
      return "reader.open_progress";
    case MenuAction::SCREENSHOT:
      return "reader.take_screenshot";
    case MenuAction::DISPLAY_QR:
      return "reader.open_qr";
    case MenuAction::RULED_LINE_SETTINGS:
      return "reader.open_ruled_lines";
    case MenuAction::READER_SETTINGS:
      return "reader.open_settings";
    case MenuAction::GO_HOME:
      return "app.go_home";
    case MenuAction::SYNC:
      return "reader.open_sync";
    case MenuAction::DELETE_CACHE:
      return "reader.delete_cache";
    default:
      return "action";
  }
}

}  // namespace

EpubReaderMenuActivity::EpubReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                               const std::string& title, const int currentPage, const int totalPages,
                                               const int bookProgressPercent, const uint8_t currentOrientation,
                                               const bool hasFootnotes, const bool hasBookmarks,
                                               const bool hasVoiceNote)
    : Activity("EpubReaderMenu", renderer, mappedInput),
      menuItems(buildMenuItems(hasFootnotes, hasBookmarks, hasVoiceNote)),
      title(title),
      pendingOrientation(currentOrientation),
      currentPage(currentPage),
      totalPages(totalPages),
      bookProgressPercent(bookProgressPercent) {}

std::vector<EpubReaderMenuActivity::MenuItem> EpubReaderMenuActivity::buildMenuItems(bool hasFootnotes,
                                                                                     bool hasBookmarks,
                                                                                     bool hasVoiceNote) {
  std::vector<MenuItem> items;
  items.reserve(24);
  items.push_back({MenuAction::SELECT_CHAPTER, StrId::STR_SELECT_CHAPTER});
  if (hasFootnotes) {
    items.push_back({MenuAction::FOOTNOTES, StrId::STR_FOOTNOTES});
  }
  if (hasBookmarks) {
    items.push_back({MenuAction::BOOKMARKS, StrId::STR_BOOKMARKS});
  }
  items.push_back({MenuAction::TOGGLE_BOOKMARK, StrId::STR_TOGGLE_BOOKMARK});
  // Ask AI sits next to the voice bookmark — both are "ask the gateway about
  // this page" entries, one spoken through the presets, one a bookmark. Ask AI
  // is unconditional: it needs no book-side data beyond the position capture
  // launchAskAi() arms itself.
  items.push_back({MenuAction::ASK_AI, StrId::STR_ASK_AI});
  items.push_back({MenuAction::CHAPTER_SUMMARY, StrId::STR_CHAPTER_SUMMARY});
  items.push_back({MenuAction::BOOK_INTRO, StrId::STR_BOOK_INTRO});
#if BOARD_HAS_SPEAKER
  items.push_back({MenuAction::READ_ALOUD, StrId::STR_READ_ALOUD});
#endif
  if (hasVoiceNote) {
    items.push_back({MenuAction::VOICE_NOTE, StrId::STR_VOICE_BOOKMARK});
  }
  items.push_back({MenuAction::DICTIONARY, StrId::STR_DICTIONARY});
  items.push_back({MenuAction::REVIEW, StrId::STR_REVIEW_TODAY});
  items.push_back({MenuAction::ROTATE_SCREEN, StrId::STR_ORIENTATION});
  items.push_back({MenuAction::AUTO_PAGE_TURN, StrId::STR_AUTO_TURN_PAGES_PER_MIN});
  // Focus timer: one dynamic row (start / pause / resume) plus an end row
  // that only exists while a session is active.
  items.push_back({MenuAction::FOCUS_TIMER,
                   POMODORO.isActive() ? (POMODORO.isPaused() ? StrId::STR_FOCUS_RESUME : StrId::STR_FOCUS_PAUSE)
                                       : StrId::STR_FOCUS_TIMER});
  if (POMODORO.isActive()) {
    items.push_back({MenuAction::FOCUS_END, StrId::STR_FOCUS_END});
  }
  items.push_back({MenuAction::GO_TO_PERCENT, StrId::STR_GO_TO_PERCENT});
  items.push_back({MenuAction::SCREENSHOT, StrId::STR_SCREENSHOT_BUTTON});
  items.push_back({MenuAction::DISPLAY_QR, StrId::STR_DISPLAY_QR});
  items.push_back({MenuAction::RULED_LINE_SETTINGS, StrId::STR_RULED_LINE_SETTINGS});
  items.push_back({MenuAction::READER_SETTINGS, StrId::STR_READER_SETTINGS});
  items.push_back({MenuAction::GO_HOME, StrId::STR_GO_HOME_BUTTON});
  items.push_back({MenuAction::SYNC, StrId::STR_SYNC_PROGRESS});
  items.push_back({MenuAction::DELETE_CACHE, StrId::STR_DELETE_CACHE});
  return items;
}

void EpubReaderMenuActivity::onEnter() {
  Activity::onEnter();
  LOG_INF("MENU", "sel=%d act=%d", selectedIndex, static_cast<int>(menuItems[selectedIndex].action));
  requestUpdate();
}

void EpubReaderMenuActivity::onExit() { Activity::onExit(); }

void EpubReaderMenuActivity::loop() {
  // Handle navigation
  buttonNavigator.onNext([this] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, static_cast<int>(menuItems.size()));
    LOG_INF("MENU", "sel=%d act=%d", selectedIndex, static_cast<int>(menuItems[selectedIndex].action));
    requestUpdate();
  });

  buttonNavigator.onPrevious([this] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, static_cast<int>(menuItems.size()));
    LOG_INF("MENU", "sel=%d act=%d", selectedIndex, static_cast<int>(menuItems[selectedIndex].action));
    requestUpdate();
  });

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    const auto selectedAction = menuItems[selectedIndex].action;
    if (selectedAction == MenuAction::ROTATE_SCREEN) {
      // Cycle orientation preview locally; actual rotation happens on menu exit.
      pendingOrientation = (pendingOrientation + 1) % orientationLabels.size();
      requestUpdate();
      return;
    }

    if (selectedAction == MenuAction::AUTO_PAGE_TURN) {
      selectedPageTurnOption = (selectedPageTurnOption + 1) % pageTurnLabels.size();
      requestUpdate();
      return;
    }

    setResult(MenuResult{static_cast<int>(selectedAction), pendingOrientation, selectedPageTurnOption});
    finish();
    return;
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    result.data = MenuResult{-1, pendingOrientation, selectedPageTurnOption};
    setResult(std::move(result));
    finish();
    return;
  }
}

void EpubReaderMenuActivity::render(RenderLock&&) {
  renderer.clearScreen();

  auto metrics = UITheme::getInstance().getMetrics();
  Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  GUI.drawHeader(renderer, Rect{screen.x, screen.y + metrics.topPadding, screen.width, metrics.headerHeight},
                 title.c_str());

  // Progress summary
  std::string progressLine;
  if (totalPages > 0) {
    progressLine = std::string(tr(STR_CHAPTER_PREFIX)) + std::to_string(currentPage) + "/" +
                   std::to_string(totalPages) + std::string(tr(STR_PAGES_SEPARATOR));
  }
  progressLine += std::string(tr(STR_BOOK_PREFIX)) + std::to_string(bookProgressPercent) + "%";
  GUI.drawSubHeader(
      renderer,
      Rect{screen.x, screen.y + metrics.topPadding + metrics.headerHeight, screen.width, metrics.tabBarHeight},
      progressLine.c_str());

  const int contentTop =
      screen.y + metrics.topPadding + metrics.headerHeight + metrics.tabBarHeight + metrics.verticalSpacing;
  const int contentHeight = screen.height - contentTop - metrics.verticalSpacing;

  GUI.drawList(
      renderer, Rect{screen.x, contentTop, screen.width, contentHeight}, menuItems.size(), selectedIndex,
      [this](int index) { return I18N.get(menuItems[index].labelId); }, nullptr, nullptr,
      [this](int index) {
        const auto value = menuItems[index].action;
        if (value == MenuAction::ROTATE_SCREEN) {
          // Render current orientation value on the right edge of the content area.
          return I18N.get(orientationLabels[pendingOrientation]);
        } else if (value == MenuAction::AUTO_PAGE_TURN) {
          // Render current page turn value on the right edge of the content area.
          return pageTurnLabels[selectedPageTurnOption];
        } else if (value == MenuAction::FOCUS_TIMER && POMODORO.blocksAutoSleep()) {
          // Live remaining time for the running (or paused) countdown. drawList
          // consumes the pointer before the next row, so one static buffer is
          // safe and keeps the lambda's const char* return type.
          static char remaining[24];
          snprintf(remaining, sizeof(remaining), tr(STR_SLEEP_TIMER_VALUE_FORMAT),
                   static_cast<unsigned>(POMODORO.remainingMinutes()));
          return static_cast<const char*>(remaining);
        } else {
          return "";
        }
      },
      true);

  // Footer / Hints
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}

// ── digital-twin ui hooks ──────────────────────────────────────────────────

bool EpubReaderMenuActivity::twinUiInfo(DeviceTwin::UiInfo& info) {
  DeviceTwin::copyAscii(info.menu, sizeof(info.menu), "reader_menu");
  DeviceTwin::copyUtf8(info.title, sizeof(info.title), title.c_str());
  info.selectedIndex = selectedIndex;
  info.itemCount = static_cast<int32_t>(menuItems.size());
  info.canBack = true;
  return true;
}

DeviceTwin::UiActionStatus EpubReaderMenuActivity::twinUiList(int32_t page, int32_t count,
                                                              DeviceTwin::UiListPage& out) {
  if (page < 1 || count < 1 || static_cast<size_t>(count) > DeviceTwin::Limit::kUiPageMaxItems) {
    return DeviceTwin::UiActionStatus::InvalidParams;
  }
  const int32_t total = static_cast<int32_t>(menuItems.size());
  const int64_t offset = static_cast<int64_t>(page - 1) * count;
  if (offset >= total && !(page == 1 && total == 0)) return DeviceTwin::UiActionStatus::OutOfRange;
  out = DeviceTwin::UiListPage{};
  DeviceTwin::copyAscii(out.menu, sizeof(out.menu), "reader_menu");
  DeviceTwin::copyUtf8(out.title, sizeof(out.title), title.c_str());
  out.selectedIndex = selectedIndex;
  out.canBack = true;
  out.page = page;
  out.count = count;
  out.total = total;
  uint8_t written = 0;
  for (int32_t i = static_cast<int32_t>(offset); i < total && written < count &&
                                                 written < DeviceTwin::Limit::kUiPageMaxItems;
       ++i) {
    const MenuItem& row = menuItems[static_cast<size_t>(i)];
    auto& item = out.items[written++];
    DeviceTwin::copyAscii(item.id, sizeof(item.id), readerMenuActionId(row.action));
    DeviceTwin::copyUtf8(item.label, sizeof(item.label), I18N.get(row.labelId));
    DeviceTwin::copyAscii(item.kind, sizeof(item.kind), "action");
    if (row.action == MenuAction::ROTATE_SCREEN) {
      const uint8_t orientation = pendingOrientation < orientationLabels.size() ? pendingOrientation : 0;
      DeviceTwin::copyUtf8(item.value, sizeof(item.value), I18N.get(orientationLabels[orientation]));
    } else if (row.action == MenuAction::AUTO_PAGE_TURN) {
      const uint8_t option =
          selectedPageTurnOption < pageTurnLabels.size() ? selectedPageTurnOption : 0;
      DeviceTwin::copyUtf8(item.value, sizeof(item.value), pageTurnLabels[option]);
    }
  }
  out.itemCount = written;
  return DeviceTwin::UiActionStatus::Ok;
}

DeviceTwin::UiActionStatus EpubReaderMenuActivity::twinUiSelect(const char* item, bool hasItem, int32_t index,
                                                                 bool hasIndex) {
  if (hasItem == hasIndex) return DeviceTwin::UiActionStatus::InvalidParams;
  int row = -1;
  const int total = static_cast<int>(menuItems.size());
  if (hasItem) {
    if (item == nullptr || item[0] == '\0') return DeviceTwin::UiActionStatus::InvalidParams;
    for (int i = 0; i < total; ++i) {
      if (std::strcmp(readerMenuActionId(menuItems[static_cast<size_t>(i)].action), item) == 0) {
        row = i;
        break;
      }
    }
    if (row < 0) return DeviceTwin::UiActionStatus::InvalidParams;
  } else {
    if (index < 0 || index >= total) return DeviceTwin::UiActionStatus::OutOfRange;
    row = index;
  }
  selectedIndex = row;
  requestUpdate();
  const MenuAction action = menuItems[static_cast<size_t>(row)].action;
  if (action == MenuAction::ROTATE_SCREEN) {
    pendingOrientation = (pendingOrientation + 1) % orientationLabels.size();
    requestUpdate();
    return DeviceTwin::UiActionStatus::Ok;
  }
  if (action == MenuAction::AUTO_PAGE_TURN) {
    selectedPageTurnOption = (selectedPageTurnOption + 1) % pageTurnLabels.size();
    requestUpdate();
    return DeviceTwin::UiActionStatus::Ok;
  }
  setResult(MenuResult{static_cast<int>(action), pendingOrientation, selectedPageTurnOption});
  finish();
  return DeviceTwin::UiActionStatus::Ok;
}

DeviceTwin::UiActionStatus EpubReaderMenuActivity::twinUiBack() {
  ActivityResult result;
  result.isCancelled = true;
  result.data = MenuResult{-1, pendingOrientation, selectedPageTurnOption};
  setResult(std::move(result));
  finish();
  return DeviceTwin::UiActionStatus::Ok;
}
