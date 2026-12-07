#include "WeReadActivity.h"

#include <Epub.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <WifiIdleManager.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "MappedInputManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/QrUtils.h"

namespace {
// WeRead rewrites the EPUB under the same filename, but the reader's cache is
// keyed by that path, so previously laid-out sections would keep rendering the
// old "[Image unavailable]" paragraphs. Drop everything derived from the file
// contents; progress*.bin is deliberately kept so an offline device keeps its
// place (the cloud position still wins when the account is reachable).
void invalidateReaderCache(const std::string& path) {
  Epub epub(path, "/.crosspoint");
  const auto cachePath = epub.getCachePath();
  if (!Storage.exists(cachePath.c_str())) return;
  Storage.removeDir((cachePath + "/sections").c_str());
  Storage.remove((cachePath + "/book.bin").c_str());
  Storage.remove((cachePath + "/cover.bmp").c_str());
  Storage.remove((cachePath + "/cover_crop.bmp").c_str());
  LOG_INF("WR", "invalidated reader cache for rebuilt book");
}
}  // namespace

struct WeReadActivity::Job {
  JobKind kind = JobKind::Shelf;
  WeRead::Client client;
  WeRead::Book book;
  std::string uid;
  std::string qrUrl;
  std::string keyword;
  std::atomic<bool> qrReady{false};
  std::atomic<bool> cancel{false};
  std::atomic<bool> done{false};
  std::atomic<int> progress{0};
  WeRead::Result result = WeRead::Result::Ok;
  WeRead::LoginStatus login = WeRead::LoginStatus::Waiting;
  std::vector<WeRead::Book> books;
  std::vector<WeRead::SearchResult> results;
  std::string path;
};

WeReadActivity::~WeReadActivity() = default;

void WeReadActivity::taskEntry(void* arg) {
  auto* holder = static_cast<std::shared_ptr<Job>*>(arg);
  std::shared_ptr<Job> job = *holder;
  delete holder;

  WIFI_IDLE.hold();
  WiFi.setSleep(false);
  LOG_INF("WR", "job start kind=%d", static_cast<int>(job->kind));

  switch (job->kind) {
    case JobKind::Login: {
      job->result = job->client.loginQr(job->qrUrl, job->uid);
      if (job->cancel.load(std::memory_order_acquire)) {
        job->login = WeRead::LoginStatus::Cancelled;
        break;
      }
      if (job->result != WeRead::Result::Ok) break;
      job->qrReady.store(true, std::memory_order_release);
      job->login = job->client.waitForLogin(job->uid, job->cancel);
      if (job->login != WeRead::LoginStatus::Confirmed) break;
      if (job->cancel.load(std::memory_order_acquire)) {
        job->login = WeRead::LoginStatus::Cancelled;
        break;
      }
      job->result = job->client.fetchShelf(job->books);
      break;
    }
    case JobKind::Shelf:
      job->result = job->client.fetchShelf(job->books);
      // Positions queued while reading are flushed once the shelf is known to
      // be reachable; a cached shelf is already on screen by this point, so
      // the extra round trips do not stall the first paint.
      if (job->result == WeRead::Result::Ok) job->client.flushProgressQueue();
      break;
    case JobKind::Search:
      job->result = job->client.search(job->keyword, job->results);
      break;
    case JobKind::Download:
      if (job->client.isDownloaded(job->book)) {
        job->path = WeRead::Client::bookPath(job->book);
        job->progress.store(100);
        job->result = WeRead::Result::Ok;
      } else {
        job->result = job->client.downloadBook(job->book, job->cancel, job->progress, job->path);
        if (job->result == WeRead::Result::Ok) invalidateReaderCache(job->path);
      }
      break;
  }

  WiFi.setSleep(true);
  WIFI_IDLE.release();
  LOG_INF("WR", "job end kind=%d result=%s login=%d", static_cast<int>(job->kind), WeRead::resultName(job->result),
          static_cast<int>(job->login));
  job->done.store(true, std::memory_order_release);
  vTaskDelete(nullptr);
}

void WeReadActivity::onEnter() {
  Activity::onEnter();
  WIFI_IDLE.arm();
  WIFI_IDLE.hold();
  selectedIndex_ = 0;
  resultIndex_ = 0;
  results_.clear();
  query_.clear();
  exitWhenDone_ = false;
  pending_ = Pending::None;
  qrPayload_.clear();
  state_ = State::Loading;
  client_.loadSession();
  LOG_DBG("WR", "enter session=%d wifi=%d", client_.hasSession() ? 1 : 0, static_cast<int>(WiFi.status()));
  runAction(Pending::Begin);
  requestUpdate();
}

void WeReadActivity::onExit() {
  cancelJob();
  job_.reset();
  pending_ = Pending::None;
  exitWhenDone_ = false;
  WIFI_IDLE.release();
  Activity::onExit();
}

void WeReadActivity::cancelJob() {
  if (job_) job_->cancel.store(true, std::memory_order_release);
}

void WeReadActivity::beginSession() {
  LOG_DBG("WR", "begin session=%d", client_.hasSession() ? 1 : 0);
  if (!client_.hasSession()) {
    startLogin();
    return;
  }

  std::vector<WeRead::Book> cached;
  if (client_.loadCachedShelf(cached) == WeRead::Result::Ok && !cached.empty()) {
    books_ = std::move(cached);
    mergeLocalBooks();
    selectedIndex_ = 0;
    state_ = State::Shelf;
  }
  // A cached list paints instantly; the request below replaces it when the
  // network answers, and keeps the cached list if it does not.
  startShelfJob();
}

void WeReadActivity::startLogin() {
  LOG_INF("WR", "start login");
  cancelJob();
  job_.reset();
  qrPayload_.clear();
  lastProgress_ = -1;
  state_ = State::Loading;
  startJob(JobKind::Login);
}

void WeReadActivity::startShelfJob() {
  cancelJob();
  job_.reset();
  lastProgress_ = -1;
  state_ = books_.empty() ? State::Working : State::Shelf;
  startJob(JobKind::Shelf);
}

void WeReadActivity::startSearch() {
  if (query_.empty()) {
    state_ = State::Shelf;
    requestUpdate();
    return;
  }
  cancelJob();
  job_.reset();
  lastProgress_ = -1;
  state_ = State::Working;
  startJob(JobKind::Search);
}

void WeReadActivity::startDownload() {
  if (retryBook_.id.empty()) {
    state_ = results_.empty() ? State::Shelf : State::Results;
    requestUpdate();
    return;
  }
  cancelJob();
  job_.reset();
  lastProgress_ = -1;
  state_ = State::Working;
  startJob(JobKind::Download);
}

void WeReadActivity::startJob(const JobKind kind) {
  auto job = std::shared_ptr<Job>(new (std::nothrow) Job());
  const Retry fallback = kind == JobKind::Login      ? Retry::Login
                         : kind == JobKind::Download ? Retry::Download
                         : kind == JobKind::Search   ? Retry::Search
                                                     : Retry::Shelf;
  if (!job) {
    LOG_ERR("WR", "OOM: job");
    showError(StrId::STR_WEREAD_FAILED, fallback);
    return;
  }
  job->kind = kind;
  job->client = client_;
  job->book = retryBook_;
  job->keyword = query_;

  auto* holder = new (std::nothrow) std::shared_ptr<Job>(job);
  if (!holder) {
    LOG_ERR("WR", "OOM: task argument");
    showError(StrId::STR_WEREAD_FAILED, fallback);
    return;
  }
  if (xTaskCreate(&WeReadActivity::taskEntry, "WeRead", 10240, holder, 1, nullptr) != pdPASS) {
    delete holder;
    LOG_ERR("WR", "could not create worker task");
    showError(StrId::STR_WEREAD_FAILED, fallback);
    return;
  }
  job_ = std::move(job);
  requestUpdate();
}

void WeReadActivity::handleJobDone() {
  const auto job = job_;
  if (!job || !job->done.load(std::memory_order_acquire)) return;
  RenderLock lock;
  job_.reset();
  LOG_DBG("WR", "handle kind=%d result=%s login=%d", static_cast<int>(job->kind), WeRead::resultName(job->result),
          static_cast<int>(job->login));

  if (exitWhenDone_) {
    exitWhenDone_ = false;
    // Go home through the manager so the 微信读书 tile keeps the focus;
    // finish() runs after the activity is destroyed and cannot inherit it.
    onGoHome(HomeMenuItem::WEREAD);
    return;
  }

  if (job->kind == JobKind::Login) {
    if (job->login == WeRead::LoginStatus::Confirmed) {
      client_.loadSession();
      if (job->result == WeRead::Result::Ok) {
        books_ = std::move(job->books);
        mergeLocalBooks();
        selectedIndex_ = 0;
        state_ = State::Shelf;
      } else if (job->result == WeRead::Result::SessionExpired) {
        client_.clearSession();
        showError(StrId::STR_WEREAD_SESSION_EXPIRED, Retry::Login);
        return;
      } else {
        showError(StrId::STR_WEREAD_SHELF_FAILED, Retry::Shelf);
        return;
      }
    } else if (job->login == WeRead::LoginStatus::Cancelled) {
      // Cancelled without a leave request (for example a new QR); stay put.
      state_ = State::Loading;
    } else if (job->result == WeRead::Result::Ok) {
      showError(StrId::STR_WEREAD_QR_FAILED, Retry::Login);
      return;
    } else if (job->login == WeRead::LoginStatus::Failed &&
               (job->result == WeRead::Result::Network || job->result == WeRead::Result::Ok)) {
      showError(StrId::STR_WEREAD_LOGIN_FAILED, Retry::Login);
      return;
    } else {
      showResultError(job->result, Retry::Login);
      return;
    }
  } else if (job->kind == JobKind::Shelf) {
    if (job->result == WeRead::Result::Ok) {
      books_ = std::move(job->books);
      mergeLocalBooks();
      if (selectedIndex_ >= shelfCount()) selectedIndex_ = 0;
      state_ = State::Shelf;
    } else if (job->result == WeRead::Result::SessionExpired) {
      client_.clearSession();
      books_.clear();
      downloaded_.clear();
      showError(StrId::STR_WEREAD_SESSION_EXPIRED, Retry::Login);
      return;
    } else if (!books_.empty()) {
      // Keep the cached shelf on a failed refresh instead of replacing a
      // readable list with an error page.
      LOG_ERR("WR", "shelf refresh failed (%s); keeping cached list", WeRead::resultName(job->result));
      state_ = State::Shelf;
    } else {
      showResultError(job->result, Retry::Shelf);
      return;
    }
  } else if (job->kind == JobKind::Search) {
    if (job->result == WeRead::Result::Ok) {
      allResults_ = std::move(job->results);
      applyFilter();
      resultIndex_ = 0;
      state_ = State::Results;
    } else if (job->result == WeRead::Result::Cancelled) {
      state_ = State::Store;
    } else {
      showResultError(job->result, Retry::Search);
      return;
    }
  } else {
    if (job->result == WeRead::Result::Ok && !job->path.empty()) {
      if (job->cancel.load(std::memory_order_acquire)) {
        refreshDownloadedFlags();
        state_ = State::Shelf;
        requestUpdate();
        return;
      }
      onSelectBook(job->path);
      return;
    }
    if (job->result == WeRead::Result::Cancelled) {
      state_ = results_.empty() ? State::Store : State::Results;
    } else if (job->result == WeRead::Result::SessionExpired) {
      client_.clearSession();
      books_.clear();
      downloaded_.clear();
      showError(StrId::STR_WEREAD_SESSION_EXPIRED, Retry::Login);
      return;
    } else {
      retryBook_ = job->book;
      showResultError(job->result, Retry::Download);
      return;
    }
  }

  requestUpdate();
}

void WeReadActivity::refreshDownloadedFlags() {
  downloaded_.assign(books_.size(), 0);
  for (size_t i = 0; i < books_.size(); ++i) {
    // isDownloaded() also requires the current download marker, so books built
    // before the image fix read as not-downloaded and are rebuilt on next open.
    downloaded_[i] = client_.isDownloaded(books_[i]) ? 1 : 0;
  }
}

void WeReadActivity::mergeLocalBooks() {
  // The shelf endpoint only knows the account's current shelf; books downloaded
  // earlier (or removed from the phone) would otherwise vanish from the device.
  // Filenames carry both fields: "Title [bookId].epub".
  std::vector<WeRead::Book> locals;
  HalFile dir = Storage.open(WeRead::DIRECTORY);
  if (dir && dir.isDirectory()) {
    for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
      char name[256] = {};
      if (!file.isDirectory() && file.getName(name, sizeof(name))) {
        const std::string filename = name;
        if (filename.size() > 5 && filename[0] != '.' && filename.compare(filename.size() - 5, 5, ".epub") == 0) {
          const auto path = std::string(WeRead::DIRECTORY) + "/" + filename;
          std::string id;
          if (WeRead::Client::bookIdFromPath(path, id) &&
              std::none_of(books_.begin(), books_.end(), [&id](const WeRead::Book& book) { return book.id == id; })) {
            WeRead::Book book;
            book.id = id;
            const auto bracket = filename.rfind(" [");
            book.title =
                bracket == std::string::npos ? filename.substr(0, filename.size() - 5) : filename.substr(0, bracket);
            locals.push_back(std::move(book));
          }
        }
      }
      file.close();
      yield();
    }
    dir.close();
  }
  std::sort(locals.begin(), locals.end(),
            [](const WeRead::Book& a, const WeRead::Book& b) { return a.title < b.title; });
  books_.insert(books_.end(), locals.begin(), locals.end());
  refreshDownloadedFlags();
}

void WeReadActivity::openStore() {
  state_ = State::Store;
  requestUpdate();
}

void WeReadActivity::openSearch() {
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_WEREAD_SEARCH), query_, 48);
  if (!keyboard) {
    LOG_ERR("WR", "OOM: search keyboard");
    showError(StrId::STR_WEREAD_FAILED, Retry::Search);
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    query_ = std::get<KeyboardResult>(result.data).text;
    if (query_.empty()) {
      state_ = State::Store;
      requestUpdate();
      return;
    }
    runAction(Pending::Search);
  });
}

void WeReadActivity::openSelectedBook(const int index) {
  if (index < 0 || index >= static_cast<int>(books_.size())) return;
  const auto& book = books_[index];
  // Checked live rather than trusting the row badge: a stale book (missing the
  // current download marker) must be rebuilt instead of opened with its
  // image-less cache.
  if (client_.isDownloaded(book)) {
    const auto path = WeRead::Client::bookPath(book);
    onSelectBook(path);
    return;
  }
  retryBook_ = book;
  runAction(Pending::Download);
}

bool WeReadActivity::matchesFilter(const WeRead::SearchResult& result) const {
  switch (filter_) {
    case Filter::All:
      return true;
    case Filter::Free:
      // Price is the paid flag; member-only titles carry payType bit 1 and no
      // price, so they must not show up as free.
      return result.price <= 0.0f && !result.member;
    case Filter::Member:
      return result.member;
  }
  return true;
}

void WeReadActivity::applyFilter() {
  results_.clear();
  results_.reserve(allResults_.size());
  for (const auto& result : allResults_) {
    if (matchesFilter(result)) results_.push_back(result);
  }
}

void WeReadActivity::openSelectedResult() {
  if (resultIndex_ < 0 || resultIndex_ >= static_cast<int>(results_.size())) return;
  const auto& result = results_[resultIndex_];
  retryBook_ = {};
  retryBook_.id = result.id;
  retryBook_.title = result.title;
  retryBook_.intro = result.intro;
  runAction(Pending::Download);
}

void WeReadActivity::signOut() {
  client_.clearSession();
  books_.clear();
  downloaded_.clear();
  retryBook_ = {};
  selectedIndex_ = 0;
  runAction(Pending::Login);
}

void WeReadActivity::requestWifi(const Pending action) {
  LOG_DBG("WR", "request wifi action=%d", static_cast<int>(action));
  pending_ = action;
  state_ = State::Loading;
  requestUpdate();

  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    LOG_ERR("WR", "OOM: Wi-Fi selection");
    pending_ = Pending::None;
    const Retry retry = action == Pending::Download ? Retry::Download
                        : action == Pending::Search ? Retry::Search
                                                    : Retry::Login;
    showError(StrId::STR_WEREAD_FAILED, retry);
    return;
  }
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    const Pending action = pending_;
    pending_ = Pending::None;
    if (result.isCancelled || WiFi.status() != WL_CONNECTED) {
      const Retry retry = action == Pending::Download ? Retry::Download
                          : action == Pending::Search ? Retry::Search
                          : action == Pending::Login  ? Retry::Login
                          : action == Pending::Begin  ? (client_.hasSession() ? Retry::Shelf : Retry::Login)
                                                      : Retry::Shelf;
      showError(StrId::STR_WEREAD_NO_WIFI, retry);
      return;
    }
    performAction(action);
  });
}

void WeReadActivity::runAction(const Pending action) {
  if (WiFi.status() != WL_CONNECTED) {
    requestWifi(action);
    return;
  }
  performAction(action);
}

void WeReadActivity::performAction(const Pending action) {
  LOG_DBG("WR", "action=%d", static_cast<int>(action));
  switch (action) {
    case Pending::Begin:
      beginSession();
      break;
    case Pending::Login:
      startLogin();
      break;
    case Pending::Shelf:
      startShelfJob();
      break;
    case Pending::Search:
      startSearch();
      break;
    case Pending::Download:
      startDownload();
      break;
    case Pending::None:
      break;
  }
}

WeReadActivity::Pending WeReadActivity::pendingForRetry() const {
  switch (retry_) {
    case Retry::Login:
      return Pending::Login;
    case Retry::Shelf:
      return Pending::Shelf;
    case Retry::Search:
      return Pending::Search;
    case Retry::Download:
      return Pending::Download;
  }
  return Pending::Login;
}

void WeReadActivity::showError(const StrId text, const Retry retry) {
  LOG_INF("WR", "error text=%d retry=%d", static_cast<int>(text), static_cast<int>(retry));
  state_ = State::Error;
  errorText_ = text;
  retry_ = retry;
  requestUpdate();
}

void WeReadActivity::showResultError(const WeRead::Result result, const Retry retry) {
  switch (result) {
    case WeRead::Result::NoWifi:
      showError(StrId::STR_WEREAD_NO_WIFI, retry);
      return;
    case WeRead::Result::Clock:
      showError(StrId::STR_WEREAD_CLOCK, retry);
      return;
    case WeRead::Result::SessionExpired:
      showError(StrId::STR_WEREAD_SESSION_EXPIRED, Retry::Login);
      return;
    default:
      showError(StrId::STR_WEREAD_FAILED, retry);
      return;
  }
}

void WeReadActivity::loop() {
  // The render task reads books_/results_/state_ from its own task. Without
  // the render mutex a shelf refresh landing mid-frame could replace the book
  // vector while a title was being copied, aborting on a torn std::string.
  RenderLock lock;
  if (job_) {
    if (job_->qrReady.load(std::memory_order_acquire) && state_ != State::Login) {
      qrPayload_ = job_->qrUrl;
      state_ = State::Login;
      requestUpdate();
    }
    if (job_->done.load(std::memory_order_acquire)) {
      handleJobDone();
      if (state_ == State::Login && !job_) {
        qrPayload_.clear();
      }
    }
  }

  if (state_ == State::Working && job_ && job_->kind == JobKind::Download) {
    const int progress = job_->progress.load(std::memory_order_relaxed);
    if (progress != lastProgress_ && (progress == 100 || progress / 10 != lastProgress_ / 10)) {
      lastProgress_ = progress;
      requestUpdate();
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    switch (state_) {
      case State::Loading:
        // Cancel and leave immediately. The job owns its own data (Job never
        // holds `this`), so the background login poll can unwind after the
        // activity is gone; waiting here was what made the QR screen feel
        // impossible to leave while a poll was in flight.
        cancelJob();
        onGoHome(HomeMenuItem::WEREAD);
        return;
      case State::Login:
        cancelJob();
        onGoHome(HomeMenuItem::WEREAD);
        return;
      case State::Shelf:
        onGoHome(HomeMenuItem::WEREAD);
        return;
      case State::Store:
        state_ = State::Shelf;
        requestUpdate();
        return;
      case State::Results:
        state_ = State::Store;
        requestUpdate();
        return;
      case State::Working:
        if (!job_) {
          onGoHome(HomeMenuItem::WEREAD);
          return;
        }
        cancelJob();
        if (job_->kind == JobKind::Download) {
          requestUpdate();
        } else if (job_->kind == JobKind::Search) {
          // Stay for the abort so the user lands back on the shelf instead of
          // leaving WeRead just because a search was in flight.
          state_ = State::Working;
        } else {
          exitWhenDone_ = true;
        }
        requestUpdate();
        return;
      case State::Error:
        onGoHome(HomeMenuItem::WEREAD);
        return;
    }
  }

  if (state_ == State::Shelf) {
    // Select on release, not press: the reader opens its menu on the Confirm
    // release edge, so an activity swap on press leaks that release into the
    // freshly opened book and immediately covers the first page.
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      if (selectedIndex_ == signOutRow()) {
        signOut();
      } else {
        openSelectedBook(selectedIndex_);
      }
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Left)) {
      runAction(Pending::Shelf);
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      openStore();
      return;
    }
    // Side Up/Down scroll the shelf (which always has the search row); the
    // front Left/Right buttons are the refresh and sign-out actions above, so
    // the list navigator must not also bind to them.
    //
    // One press = one row. The continuous variant repeats after a 500 ms hold,
    // but an e-ink key press (and the wait for a slow refresh) easily exceeds
    // that, so a single press jumped two or three books. Deterministic
    // single-step navigation is worth more here than hold-to-scroll.
    buttonNavigator.onPress({MappedInputManager::Button::Up}, [this] {
      selectedIndex_ = ButtonNavigator::previousIndex(selectedIndex_, shelfCount());
      requestUpdate();
    });
    buttonNavigator.onPress({MappedInputManager::Button::Down}, [this] {
      selectedIndex_ = ButtonNavigator::nextIndex(selectedIndex_, shelfCount());
      requestUpdate();
    });
    return;
  }

  if (state_ == State::Store) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      openSearch();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      if (storeIndex_ == 0) {
        openSearch();
      } else {
        // Toggle the same row again to clear the filter; a second tap on the
        // other row switches directly between free and member.
        const Filter wanted = storeIndex_ == 1 ? Filter::Free : Filter::Member;
        filter_ = filter_ == wanted ? Filter::All : wanted;
        applyFilter();
        if (!results_.empty()) {
          resultIndex_ = 0;
          state_ = State::Results;
        }
        requestUpdate();
      }
      return;
    }
    buttonNavigator.onPress({MappedInputManager::Button::Up}, [this] {
      storeIndex_ = ButtonNavigator::previousIndex(storeIndex_, 3);
      requestUpdate();
    });
    buttonNavigator.onPress({MappedInputManager::Button::Down}, [this] {
      storeIndex_ = ButtonNavigator::nextIndex(storeIndex_, 3);
      requestUpdate();
    });
    return;
  }

  if (state_ == State::Results) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      openSelectedResult();
      return;
    }
    if (!results_.empty()) {
      const int count = static_cast<int>(results_.size());
      buttonNavigator.onPress({MappedInputManager::Button::Up}, [this, count] {
        resultIndex_ = ButtonNavigator::previousIndex(resultIndex_, count);
        requestUpdate();
      });
      buttonNavigator.onPress({MappedInputManager::Button::Down}, [this, count] {
        resultIndex_ = ButtonNavigator::nextIndex(resultIndex_, count);
        requestUpdate();
      });
    }
    return;
  }

  if (state_ == State::Login && mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    startLogin();
    return;
  }

  if (state_ == State::Error && mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    runAction(pendingForRetry());
  }
}

void WeReadActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const bool showTabs = state_ == State::Shelf || state_ == State::Store || state_ == State::Results;
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing +
                         (showTabs ? metrics.tabBarHeight + metrics.verticalSpacing : 0);
  const int contentBottom = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing;

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_WEREAD));
  if (showTabs) {
    const std::vector<TabInfo> tabs = {
        {tr(STR_WEREAD_SHELF), state_ == State::Shelf},
        {tr(STR_WEREAD_STORE), state_ != State::Shelf},
    };
    GUI.drawTabBar(renderer, Rect{0, metrics.topPadding + metrics.headerHeight, pageWidth, metrics.tabBarHeight}, tabs,
                   false);
  }

  if (state_ == State::Login) {
    const int hintHeight = renderer.getLineHeight(UI_10_FONT_ID) + metrics.verticalSpacing;
    const int qrHeight = std::max(1, contentBottom - contentTop - hintHeight - metrics.verticalSpacing);
    QrUtils::drawQrCode(
        renderer, Rect{metrics.contentSidePadding, contentTop, pageWidth - metrics.contentSidePadding * 2, qrHeight},
        qrPayload_);
    renderer.drawCenteredText(UI_10_FONT_ID, contentTop + qrHeight + metrics.verticalSpacing, tr(STR_WEREAD_SCAN_HINT));
  } else if (state_ == State::Shelf) {
    GUI.drawList(
        renderer, Rect{0, contentTop, pageWidth, contentBottom - contentTop}, shelfCount(), selectedIndex_,
        [this](const int index) -> std::string {
          return index == signOutRow() ? std::string(tr(STR_WEREAD_LOGOUT)) : books_[index].title;
        },
        [this](const int index) -> std::string { return index == signOutRow() ? std::string() : books_[index].intro; },
        [this](const int index) { return index == signOutRow() ? UIIcon::Settings : UIIcon::Book; },
        [this](const int index) -> std::string {
          if (index == signOutRow()) return {};
          // The phone app's shelf shows each book's 进度; mirror it here.
          std::string status;
          if (index < static_cast<int>(downloaded_.size()) && downloaded_[index]) {
            status = tr(STR_WEREAD_DOWNLOADED);
          }
          if (books_[index].hasProgress) {
            char percent[8];
            snprintf(percent, sizeof(percent), "%d%%", static_cast<int>(books_[index].progress + 0.5f));
            if (!status.empty()) status += " · ";
            status += percent;
          }
          return status;
        },
        false, nullptr);
  } else if (state_ == State::Store) {
    GUI.drawList(
        renderer, Rect{0, contentTop, pageWidth, contentBottom - contentTop}, 3, storeIndex_,
        [](const int index) -> std::string {
          if (index == 0) return tr(STR_WEREAD_SEARCH);
          return index == 1 ? std::string(tr(STR_WEREAD_FREE)) : std::string(tr(STR_WEREAD_MEMBER));
        },
        [](const int index) -> std::string {
          return index == 0 ? std::string(tr(STR_WEREAD_SEARCH_HINT)) : std::string();
        },
        [](const int index) { return index == 0 ? UIIcon::Market : UIIcon::Settings; },
        [this](const int index) -> std::string {
          if (index == 1 && filter_ == Filter::Free) return tr(STR_WEREAD_FILTER_ON);
          if (index == 2 && filter_ == Filter::Member) return tr(STR_WEREAD_FILTER_ON);
          return {};
        },
        false, nullptr);
  } else if (state_ == State::Results) {
    if (results_.empty()) {
      renderer.drawCenteredText(UI_10_FONT_ID, contentTop + (contentBottom - contentTop) / 2,
                                tr(STR_WEREAD_SEARCH_EMPTY));
    } else {
      GUI.drawList(
          renderer, Rect{0, contentTop, pageWidth, contentBottom - contentTop}, static_cast<int>(results_.size()),
          resultIndex_, [this](const int index) -> std::string { return results_[index].title; },
          [this](const int index) -> std::string {
            const auto& result = results_[index];
            std::string subtitle = result.author;
            if (result.hasRating) {
              char percent[8];
              snprintf(percent, sizeof(percent), "%d%%", (result.rating + 5) / 10);
              if (!subtitle.empty()) subtitle += " · ";
              subtitle += percent;
            }
            if (result.price > 0.0f) {
              char price[24];
              snprintf(price, sizeof(price), "¥%.2f", result.price);
              if (!subtitle.empty()) subtitle += " · ";
              subtitle += tr(STR_WEREAD_PAID);
              subtitle += " ";
              subtitle += price;
            } else if (result.member) {
              if (!subtitle.empty()) subtitle += " · ";
              subtitle += tr(STR_WEREAD_MEMBER);
            } else if (!result.soldout) {
              if (!subtitle.empty()) subtitle += " · ";
              subtitle += tr(STR_WEREAD_FREE);
            }
            if (result.soldout) {
              if (!subtitle.empty()) subtitle += " · ";
              subtitle += tr(STR_WEREAD_UNAVAILABLE);
            }
            return subtitle;
          },
          [](int) { return UIIcon::Book; }, nullptr, false,
          [this](const int index) { return results_[index].soldout; });
    }
  } else if (state_ == State::Error) {
    GUI.drawHelpText(renderer,
                     Rect{metrics.contentSidePadding, contentTop, pageWidth - metrics.contentSidePadding * 2,
                          contentBottom - contentTop},
                     I18N.get(errorText_));
  } else if (state_ == State::Working) {
    const bool downloading = job_ && job_->kind == JobKind::Download && !job_->cancel.load();
    const char* message = downloading ? tr(STR_WEREAD_DOWNLOADING)
                                      : (job_ && job_->cancel.load() ? tr(STR_WEREAD_CANCELING) : tr(STR_LOADING));
    const Rect popup = GUI.drawPopup(renderer, message, downloading, false);
    if (downloading) {
      GUI.fillPopupProgress(renderer, popup, job_->progress.load(), true, false);
    }
  } else {
    renderer.drawCenteredText(UI_10_FONT_ID, contentTop + 40, tr(STR_LOADING));
  }

  const char* btn2 = nullptr;
  const char* btn3 = nullptr;
  const char* btn4 = nullptr;
  if (state_ == State::Login) {
    btn2 = tr(STR_WEREAD_LOGIN);
  } else if (state_ == State::Shelf) {
    btn2 = selectedIndex_ == signOutRow() ? tr(STR_WEREAD_LOGOUT) : tr(STR_OPEN);
    btn3 = tr(STR_REFRESH);
    btn4 = tr(STR_WEREAD_STORE);
  } else if (state_ == State::Store) {
    btn2 = tr(STR_WEREAD_SEARCH);
  } else if (state_ == State::Results) {
    btn2 = tr(STR_OPEN);
  } else if (state_ == State::Error) {
    btn2 = tr(STR_RETRY);
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), btn2 ? btn2 : "", btn3 ? btn3 : "", btn4 ? btn4 : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
