#pragma once

#include <WeReadClient.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "I18n.h"
#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// 微信读书 browser: QR sign-in, shelf, and chapter download. Network work runs
// on a worker task (see Job) so the e-ink UI keeps painting the QR code and
// download progress; the task owns its data and the activity only reads the
// atomics, which keeps a Back press from tearing down a request mid-flight.
class WeReadActivity final : public Activity {
 public:
  WeReadActivity(GfxRenderer& renderer, MappedInputManager& mappedInput) : Activity("WeRead", renderer, mappedInput) {}
  ~WeReadActivity() override;

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class State : uint8_t { Loading, Login, Shelf, Store, Results, Working, Error };
  enum class JobKind : uint8_t { Login, Shelf, Search, Download };
  enum class Retry : uint8_t { Login, Shelf, Search, Download };
  enum class Pending : uint8_t { None, Begin, Login, Shelf, Search, Download };
  enum class Filter : uint8_t { All, Free, Member };

  struct Job;

  WeRead::Client client_;
  std::vector<WeRead::Book> books_;
  std::vector<uint8_t> downloaded_;
  std::vector<WeRead::SearchResult> allResults_;
  std::vector<WeRead::SearchResult> results_;
  WeRead::Book retryBook_;
  std::shared_ptr<Job> job_;
  std::string query_;

  State state_ = State::Loading;
  Retry retry_ = Retry::Login;
  Pending pending_ = Pending::None;
  int selectedIndex_ = 0;
  int storeIndex_ = 0;
  int resultIndex_ = 0;
  Filter filter_ = Filter::All;
  int lastProgress_ = -1;
  bool exitWhenDone_ = false;
  StrId errorText_ = StrId::STR_WEREAD_SHELF_FAILED;
  std::string qrPayload_;
  ButtonNavigator buttonNavigator;

  void beginSession();
  void startLogin();
  void startShelfJob();
  void startSearch();
  void startDownload();
  void startJob(JobKind kind);
  void cancelJob();
  void handleJobDone();
  void refreshDownloadedFlags();
  // Shelf rows are the books followed by the sign-out row; the store is a
  // separate tab, so browsing it never mixes with the user's own shelf.
  int shelfCount() const { return static_cast<int>(books_.size()) + 1; }
  int signOutRow() const { return static_cast<int>(books_.size()); }
  void openStore();
  void openSearch();
  bool matchesFilter(const WeRead::SearchResult& result) const;
  void applyFilter();
  // Append EPUBs already on the SD card that this account's shelf no longer
  // lists (older downloads, or books removed from the phone shelf).
  void mergeLocalBooks();
  void openSelectedBook(int index);
  void openSelectedResult();
  void signOut();

  void requestWifi(Pending action);
  void runAction(Pending action);
  void performAction(Pending action);
  Pending pendingForRetry() const;
  void showError(StrId text, Retry retry);
  void showResultError(WeRead::Result result, Retry retry);

  static void taskEntry(void* arg);
};
