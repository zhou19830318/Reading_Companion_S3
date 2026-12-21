#pragma once

#include <ReadingSessionTracker.h>
#include <Txt.h>

#include <atomic>
#include <vector>

#include "CrossPointSettings.h"
#include "activities/Activity.h"

class TxtReaderActivity final : public Activity {
  std::unique_ptr<Txt> txt;

  int currentPage = 0;
  int totalPages = 1;

  // Streaming text reader - stores file offsets for each page
  std::vector<size_t> pageOffsets;  // File offset for start of each page
  std::vector<std::string> currentPageLines;
  int linesPerPage = 0;
  int viewportWidth = 0;
  bool initialized = false;

  // Cached settings for cache validation (different fonts/margins require re-indexing)
  int cachedFontId = 0;
  uint8_t cachedScreenMargin = 0;
  uint8_t cachedParagraphAlignment = CrossPointSettings::LEFT_ALIGN;
  int cachedOrientedMarginTop = 0;
  int cachedOrientedMarginRight = 0;
  int cachedOrientedMarginBottom = 0;
  int cachedOrientedMarginLeft = 0;

  void renderPage();
  void renderStatusBar() const;

  void initializeReader();
  bool loadPageAtOffset(size_t offset, std::vector<std::string>& outLines, size_t& nextOffset);
  void buildPageIndex();
  bool loadPageIndexCache();
  void savePageIndexCache() const;
  void saveProgress();
  void loadProgress();
  uint16_t progressSeq_ = 0;  // dual-slot write counter (FR-01), seeded in loadProgress()

  // RH-01: reading session tracking. initializeReader() runs on the render
  // task and may spend minutes building the page index, so it only flags that
  // the first page is ready; the main loop starts the session.
  std::atomic<bool> readingSessionStartPending_{false};
  ReadingHistory::SessionTracker readingSession_;
  bool readingSessionPaused_ = false;
  void startReadingSession(int64_t nowSec);
  void flushReadingSession(const ReadingHistory::SessionRecord& record);
  void tickReadingSession(int64_t nowSec);
  void finishReadingSession();

 public:
  explicit TxtReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Txt> txt)
      : Activity("TxtReader", renderer, mappedInput), txt(std::move(txt)) {}
  void onEnter() override;
  void onExit() override;
  void onPause() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isReaderActivity() const override { return true; }
  ScreenshotInfo getScreenshotInfo() const override;

  // ── digital-twin hooks ──────────────────────────────────────────────
  // TXT pages are whole-book (1-based); the executor's range check already
  // bounds them, so navigation is a single deferred `currentPage` write.
  void twinCollectState(DeviceTwin::StateData& state) override;
  bool twinNavigate(const DeviceTwin::NavigationRequest& request) override;
  DeviceTwin::NavigationPoll twinPollNavigation(const DeviceTwin::NavigationRequest& request,
                                                uint32_t settledFrames) const override;

 private:
  // Book identity resolved once per session (sidecar read); the twin state
  // collector runs on the main loop and must not re-read the SD card each poll.
  std::string twinBookId_;
  bool twinBookIdResolved_ = false;
};
