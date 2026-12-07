#include "HomeActivity.h"

#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Utf8.h>
#include <Xtc.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "components/UITheme.h"
#include "fontIds.h"

void HomeActivity::buildMenu() {
  gridLabels = {tr(STR_BROWSE_FILES),
                tr(STR_MENU_RECENT_BOOKS),
                tr(STR_REVIEW_TODAY),
                tr(STR_CALENDAR),
                tr(STR_READING_MANAGEMENT),
                tr(STR_WEREAD),
                tr(STR_MARKETS),
                tr(STR_VOICE)};
  // 万年历 reuses the clock tile: a dedicated bitmap would have to be authored
  // for every theme, and the clock already means "date/time" in this UI.
  // 阅读管理 groups stats and plans behind one reading tile; 微信读书 uses the
  // library icon so it does not read as another local-file shortcut.
  gridIcons = {Folder, Recent, Review, UIIcon::Recent, UIIcon::Book, UIIcon::Library, UIIcon::Market, Mic};

  // Room for the full 4 x 3 grid before the tail is appended, so the vectors do
  // not reallocate (and copy every std::string) on each push_back.
  gridLabels.reserve(12);
  gridIcons.reserve(12);

  // 多媒体 only exists where the MAX98357A does. Other targets keep 11 tiles.
#if defined(ONEPAGE_S3)
  gridLabels.push_back(tr(STR_MULTIMEDIA));
  gridIcons.push_back(UIIcon::Media);
#endif
  gridLabels.push_back(tr(STR_FILE_TRANSFER));
  gridIcons.push_back(Transfer);
  gridLabels.push_back(tr(STR_PIGEON));
  gridIcons.push_back(PigeonChat);
  gridLabels.push_back(tr(STR_SETTINGS_TITLE));
  gridIcons.push_back(Settings);
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book)) {
      continue;
    }

    recentBooks.push_back(book);
  }
}

void HomeActivity::loadRecentCovers(int coverHeight) {
  recentsLoading = true;
  bool showingLoading = false;
  Rect popupRect;

  int progress = 0;
  for (RecentBook& book : recentBooks) {
    if (!book.coverBmpPath.empty()) {
      std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, coverHeight);
      if (!Storage.exists(coverPath.c_str())) {
        // If epub, try to load the metadata for title/author and cover
        if (FsHelpers::hasEpubExtension(book.path)) {
          Epub epub(book.path, "/.crosspoint");
          // Skip loading css since we only need metadata here
          epub.load(false, true);

          // Try to generate thumbnail image for Continue Reading card
          if (!showingLoading) {
            showingLoading = true;
            popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
          }
          GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
          bool success = epub.generateThumbBmp(coverHeight);
          if (!success) {
            RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
            book.coverBmpPath = "";
          }
          coverRendered = false;
          requestUpdate();
        } else if (FsHelpers::hasXtcExtension(book.path)) {
          // Handle XTC file
          Xtc xtc(book.path, "/.crosspoint");
          if (xtc.load()) {
            // Try to generate thumbnail image for Continue Reading card
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            bool success = xtc.generateThumbBmp(coverHeight);
            if (!success) {
              RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
              book.coverBmpPath = "";
            }
            coverRendered = false;
            requestUpdate();
          }
        }
      }
    }
    progress++;
  }

  recentsLoaded = true;
  recentsLoading = false;
}

void HomeActivity::onEnter() {
  Activity::onEnter();

  const auto& metrics = UITheme::getInstance().getMetrics();
  loadRecentBooks(metrics.homeRecentBooksCount);
  buildMenu();

  // Focus space: 0 = preview card, 1.. = grid tiles. Landscape has no cover
  // card, so focus must start on the first tile instead of an invisible card.
  const bool coverVisible = renderer.getScreenWidth() <= renderer.getScreenHeight();
  if (initialMenuItem != HomeMenuItem::NONE) {
    selectorIndex = 1 + menuItemToIndex(initialMenuItem);
  } else {
    selectorIndex = coverVisible ? 0 : 1;
  }
  previewIndex = 0;

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
  Activity::onExit();

  // Free the stored cover buffer if any
  freeCoverBuffer();
}

bool HomeActivity::storeCoverBuffer() {
  // render() must have already set the cover rect; without it we'd be back to
  // cloning the whole framebuffer.
  if (coverRectW <= 0 || coverRectH <= 0) return false;
  freeCoverBuffer();
  const size_t needed = renderer.getRegionByteSize(coverRectX, coverRectY, coverRectW, coverRectH);
  if (needed == 0) return false;
  coverBuffer = static_cast<uint8_t*>(malloc(needed));
  if (!coverBuffer) {
    LOG_ERR("HOME", "OOM: cover buffer (%u bytes)", (unsigned)needed);
    return false;
  }
  coverBufferSize = needed;
  if (!renderer.copyRegionToBuffer(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize)) {
    free(coverBuffer);
    coverBuffer = nullptr;
    coverBufferSize = 0;
    return false;
  }
  return true;
}

bool HomeActivity::restoreCoverBuffer() {
  if (!coverBuffer || coverRectW <= 0 || coverRectH <= 0) return false;
  return renderer.copyBufferToRegion(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize);
}

void HomeActivity::freeCoverBuffer() {
  if (coverBuffer) {
    free(coverBuffer);
    coverBuffer = nullptr;
  }
  coverBufferSize = 0;
  coverBufferStored = false;
}

void HomeActivity::moveFocus(const int dir) {
  const int tileCount = static_cast<int>(gridLabels.size());
  const bool coverVisible = renderer.getScreenWidth() <= renderer.getScreenHeight();
  const int minIndex = coverVisible ? 0 : 1;
  // Focus ring: preview(0) -> tile 1..N -> preview. Down/Right move forward,
  // Up/Left backward. Landscape hides the preview card, so the ring wraps over
  // the tiles only.
  int next = selectorIndex + dir;
  if (next < minIndex) next = tileCount;
  if (next > tileCount) next = minIndex;
  if (next == selectorIndex) return;
  selectorIndex = next;
  requestUpdate();
}

void HomeActivity::loop() {
  const int bookCount = static_cast<int>(recentBooks.size());

  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up}, [this] { moveFocus(-1); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down}, [this] { moveFocus(1); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left}, [this] { moveFocus(-1); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right}, [this] { moveFocus(1); });

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (selectorIndex == 0) {
      if (bookCount > 0) onSelectBook(recentBooks[previewIndex].path);
    } else {
      switch (indexToMenuItem(selectorIndex - 1)) {
        case HomeMenuItem::FILE_BROWSER:
          onFileBrowserOpen();
          break;
        case HomeMenuItem::RECENTS:
          onRecentsOpen();
          break;
        case HomeMenuItem::REVIEW:
          onReviewOpen();
          break;
        case HomeMenuItem::CALENDAR:
          activityManager.goToCalendar();
          break;
        case HomeMenuItem::MANAGEMENT:
          activityManager.goToReadingManagement();
          break;
        case HomeMenuItem::WEREAD:
          activityManager.goToWeRead();
          break;
        case HomeMenuItem::MARKETS:
          activityManager.goToMarkets();
          break;
        case HomeMenuItem::VOICE:
          onVoiceOpen();
          break;
        case HomeMenuItem::MULTIMEDIA:
          activityManager.goToMultimedia();
          break;
        case HomeMenuItem::FILE_TRANSFER:
          onFileTransferOpen();
          break;
        case HomeMenuItem::PIGEON:
          onPigeonOpen();
          break;
        case HomeMenuItem::SETTINGS_MENU:
          onSettingsOpen();
          break;
        default:
          break;
      }
    }
  }
}

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  // Landscape has no room for both the cover card and three full grid rows;
  // dropping the card keeps all 12 tiles visible without scrolling or clipping.
  const bool coverVisible = pageWidth <= pageHeight;

  renderer.clearScreen();
  bool bufferRestored = coverVisible && coverBufferStored && restoreCoverBuffer();

  // Themes with a home greeting banner (Baize) paint the whole header area and
  // tell us so; the rest keep the one-line header.
  const Rect homeHeaderRect{0, metrics.topPadding, pageWidth, metrics.homeTopPadding};
  if (!GUI.drawHomeGreeting(renderer, homeHeaderRect, !recentBooks.empty())) {
    GUI.drawHeader(renderer, homeHeaderRect,
                   metrics.homeContinueReadingInMenu && !recentBooks.empty() ? recentBooks[0].title.c_str() : nullptr);
  }

  if (coverVisible) {
    // Record the tile rect so storeCoverBuffer (called from the theme) knows
    // which sub-region of the framebuffer to snapshot. ~16 KB in Portrait
    // instead of the 48 KB full framebuffer the previous bind captured.
    coverRectX = 0;
    coverRectY = metrics.homeTopPadding;
    coverRectW = pageWidth;
    coverRectH = metrics.homeCoverTileHeight;

    GUI.drawRecentBookCover(renderer, Rect{0, metrics.homeTopPadding, pageWidth, metrics.homeCoverTileHeight},
                            recentBooks, previewIndex, selectorIndex == 0, coverRendered, coverBufferStored,
                            bufferRestored, std::bind(&HomeActivity::storeCoverBuffer, this));
  } else {
    coverRectH = 0;
  }

  const int gridY = coverVisible ? metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset
                                 : metrics.homeTopPadding + metrics.homeMenuTopOffset;
  const int gridH = pageHeight - gridY - metrics.buttonHintsHeight;
  GUI.drawHomeIconGrid(
      renderer, Rect{0, gridY, pageWidth, gridH}, static_cast<int>(gridLabels.size()),
      selectorIndex > 0 ? selectorIndex - 1 : -1, GRID_COLUMNS, [this](int index) { return gridLabels[index]; },
      [this](int index) { return gridIcons[index]; });

  const auto labels = mappedInput.mapLabels("", tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();

  // Kick the cover loader as soon as this frame has been handed to the panel.
  // It used to be deferred behind a second render of the *same* frame
  // (firstRenderDone -> requestUpdate()), which cost a whole extra 597 ms
  // FAST refresh — two identical pushes back to back — on every return from a
  // top-level menu, because goHome() always builds a fresh HomeActivity and
  // firstRenderDone therefore resets each time. The loader runs after
  // displayBuffer() has already returned, so nothing needs that extra frame;
  // a thumb that really gets generated still calls requestUpdate() itself and
  // schedules the repaint that shows it.
  if (!recentsLoaded && !recentsLoading) {
    recentsLoading = true;
    loadRecentCovers(metrics.homeCoverHeight);
  }
}

void HomeActivity::onSelectBook(const std::string& path) { activityManager.goToReader(path); }

void HomeActivity::onFileBrowserOpen() { activityManager.goToFileBrowser(); }

void HomeActivity::onRecentsOpen() { activityManager.goToRecentBooks(); }

void HomeActivity::onSettingsOpen() { activityManager.goToSettings(); }

void HomeActivity::onFileTransferOpen() { activityManager.goToFileTransfer(); }

void HomeActivity::onReviewOpen() { activityManager.goToReview(); }

void HomeActivity::onVoiceOpen() { activityManager.goToAiAssistant(); }

void HomeActivity::onPigeonOpen() { activityManager.goToPigeon(); }
