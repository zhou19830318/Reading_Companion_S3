#include "ReviewActivity.h"

#include <CloudConfig.h>
#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <VoiceRelayChatClient.h>
#include <WiFi.h>
#include <WifiIdleManager.h>
#include <esp_random.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "CrossPointSettings.h"
#include "LearningClient.h"
#include "LearningSync.h"
#include "MappedInputManager.h"
#include "ReviewStore.h"
#include "WordBook.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/CardTextLayout.h"
#include "components/CompanionUi.h"
#include "components/PhoneticFont.h"
#include "components/UITheme.h"

namespace {
// 【词】/【字】 — the relay echoes the canonical form on its own card line. The
// review screen draws the word above the rule already, so both labels are
// skipped instead of repeating it under the title.
constexpr char WORD_LABEL[] = "\xE3\x80\x90\xE8\xAF\x8D\xE3\x80\x91";
constexpr char HANZI_LABEL[] = "\xE3\x80\x90\xE5\xAD\x97\xE3\x80\x91";
}  // namespace

void ReviewActivity::onEnter() {
  Activity::onEnter();
  tabInfos_.clear();
  tabInfos_.reserve(2);
  tabInfos_.push_back({tr(STR_REVIEW_HANZI), false});
  tabInfos_.push_back({tr(STR_REVIEW_WORDS), false});
  WIFI_IDLE.arm();
  CLOUD_CFG.load();
  relayConfigured_ = SETTINGS.voiceRelayEnabled != 0 && CLOUD_CFG.relayUrl[0] != '\0' &&
                     CLOUD_CFG.relayToken[0] != '\0' && CLOUD_CFG.relayDeviceId[0] != '\0';
  card_ = makeUniqueNoThrow<char[]>(REPLY_CAP + 1);
  if (!card_) {
    LOG_ERR("REVIEW", "OOM: card buffer %u bytes", static_cast<unsigned>(REPLY_CAP + 1));
    failText_ = tr(STR_MIC_OOM);
    state_ = State::Failed;
  } else {
    card_[0] = '\0';
  }
  // The radio may have powered itself down (WifiIdleManager, 60 s of quiet):
  // the offline branch in loadQueue() never reconnects, so a configured relay
  // would stay unreachable for the whole session. Offer the picker the way
  // Voice/WordCard do; WifiSelection auto-connects the strongest saved network and
  // the LoadingQueue branch runs loadQueue() once the result lands.
  // started_ guards the one loop() that may run before the push is processed.
  if (state_ != State::Failed && relayConfigured_ && WiFi.status() != WL_CONNECTED) {
    LOG_INF("REVIEW", "no network, opening Wi-Fi selection");
    started_ = true;
    startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { started_ = false; });
    requestUpdate();
    return;
  }
  requestUpdate();
}

void ReviewActivity::onExit() {
  voice_.stop();
  card_.reset();
  queue_.clear();
  view_.clear();
  lines_.clear();
  linePhonetic_.clear();
  lineBold_.clear();
  tabInfos_.clear();
  Activity::onExit();
}

const char* ReviewActivity::currentWord() const { return index_ < view_.size() ? queue_[view_[index_]].word : ""; }

bool ReviewActivity::currentIsHanzi() const { return Learning::WordBookFormat::isHanziWord(currentWord()); }

void ReviewActivity::rebuildView() {
  view_.clear();
  view_.reserve(queue_.size());
  const bool wantHanzi = tab_ == Tab::Hanzi;
  for (size_t i = 0; i < queue_.size(); ++i) {
    if (Learning::WordBookFormat::isHanziWord(queue_[i].word) == wantHanzi) view_.push_back(i);
  }
  if (index_ >= view_.size()) index_ = 0;
}

void ReviewActivity::chooseInitialTab() {
  bool hasHanzi = false;
  bool hasWords = false;
  for (const auto& entry : queue_) {
    if (Learning::WordBookFormat::isHanziWord(entry.word)) {
      hasHanzi = true;
    } else {
      hasWords = true;
    }
    if (hasHanzi && hasWords) break;
  }
  // A tab with due cards is the useful landing tab; fall back to 中文生字 when
  // both are empty (the tab bar still lets the reader look at the other one).
  tab_ = (!hasHanzi && hasWords) ? Tab::Words : Tab::Hanzi;
  index_ = 0;
  rebuildView();
}

void ReviewActivity::switchTab(const int delta) {
  const Tab next = static_cast<Tab>((static_cast<int>(tab_) + delta + 2) % 2);
  if (next == tab_) return;
  tab_ = next;
  voice_.stop();
  index_ = 0;
  scrollLine_ = 0;
  maxScroll_ = 0;
  cardReady_ = false;
  cardAttempted_ = false;
  linesBuilt_ = false;
  lines_.clear();
  linePhonetic_.clear();
  lineBold_.clear();
  rebuildView();
  if (view_.empty()) {
    state_ = State::Empty;
  } else {
    showFront();
  }
  requestUpdate();
}

void ReviewActivity::updateDueCache() {
  if (due_ >= 0 && !Learning::ReviewStore::saveDue(due_, static_cast<uint32_t>(time(nullptr)))) {
    LOG_ERR("REVIEW", "due-count cache write failed");
  }
}

void ReviewActivity::loadCachedQueue() {
  auto entries = makeUniqueNoThrow<Learning::ReviewFormat::QueueEntry[]>(QUEUE_CAP);
  if (!entries) {
    failText_ = tr(STR_MIC_OOM);
    state_ = State::Failed;
    return;
  }
  const size_t count = Learning::ReviewStore::loadQueue(entries.get(), QUEUE_CAP);
  queue_.assign(entries.get(), entries.get() + count);
  index_ = 0;
  uint32_t checkedAt = 0;
  int32_t cachedDue = 0;
  due_ = Learning::ReviewStore::loadDue(cachedDue, checkedAt) ? cachedDue : static_cast<int32_t>(count);
  const size_t dropped = dropRemovedWords();  // a snapshot predates an offline 移出生词
  if (dropped > 0) {
    // The badge mirrors reviewable words only, so it must fall with the filter.
    due_ = std::max(due_ - static_cast<int32_t>(dropped), static_cast<int32_t>(queue_.size()));
  }
  chooseInitialTab();
  if (queue_.empty()) {
    state_ = State::Empty;
  } else {
    showFront();
  }
}

void ReviewActivity::loadQueue() {
  if (!card_) {
    failText_ = tr(STR_MIC_OOM);
    state_ = State::Failed;
    requestUpdate();
    return;
  }
  if (!relayConfigured_ || WiFi.status() != WL_CONNECTED) {
    status_ = Status::Offline;
    loadCachedQueue();
    requestUpdate();
    return;
  }

  const auto words =
      Learning::LearningSync::syncPending(CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId);
  const auto reviews =
      Learning::LearningSync::syncReviews(CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId);
  if (reviews.error != nullptr) {
    LOG_ERR("REVIEW", "pending ratings could not sync: %s", reviews.error);
    status_ = Status::SyncFailed;
    loadCachedQueue();
    requestUpdate();
    return;
  }

  auto items = makeUniqueNoThrow<VoiceRelay::ReviewItem[]>(QUEUE_CAP);
  if (!items) {
    failText_ = tr(STR_MIC_OOM);
    state_ = State::Failed;
    requestUpdate();
    return;
  }
  size_t stored = 0;
  int32_t due = 0;
  VoiceRelay::LearningClient::Stats stats;
  const auto result = VoiceRelay::LearningClient::fetchReviewQueue(
      CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId, items.get(), QUEUE_CAP, stored, due, &stats);
  if (result != VoiceRelay::LearningClient::Result::Ok) {
    LOG_ERR("REVIEW", "queue failed: %s (http %d)", VoiceRelay::LearningClient::resultName(result), stats.httpStatus);
    status_ = Status::Offline;
    loadCachedQueue();
    requestUpdate();
    return;
  }

  queue_.clear();
  queue_.reserve(stored);
  for (size_t i = 0; i < stored; ++i) {
    Learning::ReviewFormat::QueueEntry entry;
    entry.lastRating = items[i].lastRating;
    snprintf(entry.word, sizeof(entry.word), "%s", items[i].word);
    queue_.push_back(entry);
  }
  const size_t dropped = dropRemovedWords();  // server drift (a removal still in
                                              // flight, or an add ack whose SD
                                              // rewrite failed) never reaches the screen
  // The badge must count what this screen can actually review: words the relay
  // queued from rows this book no longer has shrink it on the spot.
  due_ = std::max(due - static_cast<int32_t>(dropped), static_cast<int32_t>(queue_.size()));
  chooseInitialTab();
  if (!Learning::ReviewStore::saveQueue(queue_.data(), queue_.size())) {
    LOG_ERR("REVIEW", "queue cache write failed");
  }
  updateDueCache();
  LOG_INF("REVIEW", "review queue: %u cards (due %d)", static_cast<unsigned>(queue_.size()), static_cast<int>(due_));
  status_ = words.error != nullptr ? Status::SyncFailed : Status::None;
  if (queue_.empty()) {
    state_ = State::Empty;
  } else {
    showFront();
  }
  requestUpdate();
}

size_t ReviewActivity::dropRemovedWords() {
  // A word whose line left the book (移出生词 on the card, acked or not) is
  // not reviewable: the relay still queues it only from 'active' rows, but a
  // cached snapshot or an in-flight removal can lag one session behind.
  const auto newEnd = std::remove_if(queue_.begin(), queue_.end(), [](const Learning::ReviewFormat::QueueEntry& entry) {
    return !Learning::WordBook::contains(entry.word);
  });
  if (newEnd == queue_.end()) return 0;
  const size_t dropped = static_cast<size_t>(std::distance(newEnd, queue_.end()));
  LOG_DBG("REVIEW", "dropped %u removed words from the queue", static_cast<unsigned>(dropped));
  queue_.erase(newEnd, queue_.end());
  return dropped;
}

void ReviewActivity::showFront() {
  state_ = State::Front;
  cardReady_ = false;
  cardAttempted_ = false;
  linesBuilt_ = false;
  scrollLine_ = 0;
  maxScroll_ = 0;
  ratingChoice_ = 0;
  if (card_) card_[0] = '\0';
  // Hearing the word is the recall prompt; the gloss stays silent until reveal.
  if (relayConfigured_) voice_.start(currentWord(), currentIsHanzi() ? "zh" : "en");
}

void ReviewActivity::reveal() {
  if (!card_ || index_ >= view_.size()) return;
  {
    RenderLock lock(*this);
    cardReady_ = Learning::ReviewStore::loadCard(currentWord(), card_.get(), REPLY_CAP + 1) > 0;
    linesBuilt_ = false;
    scrollLine_ = 0;
    if (cardReady_ || !relayConfigured_ || WiFi.status() != WL_CONNECTED) {
      state_ = State::Back;
    } else {
      cardAttempted_ = false;
      state_ = State::FetchingCard;
    }
  }
  if (state_ == State::Back && cardReady_) voice_.start(card_.get());
  requestUpdate();
}

void ReviewActivity::fetchCard() {
  bool truncated = false;
  VoiceRelay::ChatClient::Stats stats;
  // Hanzi cards come from the dictionary prompt (pinyin, radical, meanings);
  // the English word prompt would not produce a character entry.
  const char* mode = currentIsHanzi() ? "dict" : "word";
  const auto result =
      VoiceRelay::ChatClient::ask(CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId, currentWord(),
                                  card_.get(), REPLY_CAP + 1, truncated, nullptr, 0, mode, &stats);
  cardReady_ = result == VoiceRelay::ChatClient::Result::Ok && card_[0] != '\0';
  if (cardReady_) {
    if (!Learning::ReviewStore::saveCard(currentWord(), card_.get())) {
      LOG_ERR("REVIEW", "card cache write failed: %s", currentWord());
    }
  } else {
    LOG_ERR("REVIEW", "card failed for %s: %s (http %d)", currentWord(), VoiceRelay::ChatClient::resultName(result),
            stats.httpStatus);
    card_[0] = '\0';
    status_ = Status::SyncFailed;
  }
  linesBuilt_ = false;
  state_ = State::Back;
  if (cardReady_) voice_.start(card_.get());
  requestUpdate();
}

void ReviewActivity::openRating(const int choice) {
  voice_.stop();
  ratingChoice_ = std::max(0, std::min(2, choice));
  state_ = State::Rating;
  requestUpdate();
}

void ReviewActivity::submitRating() {
  if (index_ >= view_.size()) return;
  // The entry is erased from queue_ below, which invalidates currentWord();
  // keep a copy for the status log.
  char word[Learning::WordBookFormat::WORD_CAP];
  snprintf(word, sizeof(word), "%s", currentWord());
  char eventId[Learning::ReviewFormat::EVENT_ID_CAP];
  VoiceRelay::formatRequestId(eventId, esp_random(), esp_random(), esp_random(), esp_random());
  if (!Learning::ReviewStore::enqueue(word, static_cast<uint8_t>(ratingChoice_ + 1), eventId)) {
    LOG_ERR("REVIEW", "rating queue write failed: %s", word);
    status_ = Status::SaveFailed;
    requestUpdate();
    return;
  }

  {
    RenderLock lock(*this);
    const size_t queueIndex = view_[index_];
    queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(queueIndex));
    rebuildView();
    if (view_.empty()) {
      state_ = State::Done;
    } else {
      showFront();
    }
  }
  if (state_ == State::Done) voice_.stop();
  if (due_ > 0) --due_;
  updateDueCache();
  if (!Learning::ReviewStore::saveQueue(queue_.data(), queue_.size())) {
    LOG_ERR("REVIEW", "queue cache update failed");
  }

  if (!relayConfigured_ || WiFi.status() != WL_CONNECTED) {
    // The rating is already in reviews.tsv; a powered-down radio is not a
    // failed sync. Say "pending" instead of flashing an error the reader
    // cannot act on, and let the next online session push it.
    LOG_INF("REVIEW", "rating queued offline: %s", word);
    status_ = Status::Pending;
    requestUpdate();
    return;
  }
  status_ = Status::Syncing;
  requestUpdateAndWait();
  const auto outcome =
      Learning::LearningSync::syncReviews(CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId);
  status_ = outcome.error == nullptr ? Status::Synced : Status::SyncFailed;
  if (outcome.error != nullptr) LOG_ERR("REVIEW", "rating sync failed: %s", outcome.error);
  requestUpdate();
}

void ReviewActivity::moveCard(const int delta) {
  if (view_.empty()) return;
  voice_.stop();  // before the render lock: start() below must not wait under it
  const int count = static_cast<int>(view_.size());
  {
    RenderLock lock(*this);
    // Wrap like every other menu: Down on the last card returns to the first.
    index_ = static_cast<size_t>((static_cast<int>(index_) + delta + count) % count);
    showFront();
  }
  requestUpdate();
}

void ReviewActivity::moveRating(const int delta) {
  ratingChoice_ = (ratingChoice_ + delta + 3) % 3;
  requestUpdate();
}

void ReviewActivity::buildLines(const int fontId, const int textWidth) {
  lines_.clear();
  linePhonetic_.clear();
  lineBold_.clear();
  linesBuilt_ = true;
  builtFontId_ = fontId;
  builtWidth_ = textWidth;
  if (!cardReady_ || !card_) return;

  const auto pushLine = [&](std::string text, const bool phonetic, const bool bold) {
    lines_.push_back(std::move(text));
    linePhonetic_.push_back(phonetic ? 1 : 0);
    lineBold_.push_back(bold ? 1 : 0);
  };

  // Same 【label】 handling as the word card: the label owns its line and is
  // drawn bold, while the payload goes through the numbered-sense / punctuation
  // normaliser. The review card's own title already shows the word, so returned
  // 【词】/【字】 lines would only duplicate it.
  const char* p = card_.get();
  while (*p != '\0') {
    const char* nl = strchr(p, '\n');
    const size_t len = nl != nullptr ? static_cast<size_t>(nl - p) : strlen(p);
    size_t begin = 0;
    while (begin < len && (p[begin] == ' ' || p[begin] == '\t' || p[begin] == '\r')) ++begin;
    size_t end = len;
    while (end > begin && (p[end - 1] == ' ' || p[end - 1] == '\t' || p[end - 1] == '\r')) --end;

    if (end > begin) {
      std::string line(p + begin, end - begin);
      std::string label;
      std::string rest;
      if (CardTextLayout::parseLabel(line, label, rest)) {
        if (label != WORD_LABEL && label != HANZI_LABEL) {
          pushLine(label, false, true);
          if (!rest.empty()) {
            const bool phonetic = label == PHONETIC_LABEL;
            const int contentFont = phonetic ? IPA_FONT_ID : fontId;
            auto wrapped = CardTextLayout::wrap(renderer, contentFont, rest, textWidth);
            for (auto& wrappedLine : wrapped) pushLine(std::move(wrappedLine), phonetic, false);
          }
        }
      } else {
        auto wrapped = CardTextLayout::wrap(renderer, fontId, line, textWidth);
        for (auto& wrappedLine : wrapped) pushLine(std::move(wrappedLine), false, false);
      }
    } else {
      pushLine(std::string(), false, false);
    }
    if (nl == nullptr) break;
    p = nl + 1;
  }
}

void ReviewActivity::loop() {
  voice_.tick();
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    voice_.stop();
    if (state_ == State::Rating) {
      state_ = State::Back;
      requestUpdate();
    } else if (state_ == State::Back) {
      {
        RenderLock lock(*this);
        showFront();
      }
      requestUpdate();
    } else {
      finish();
    }
    return;
  }

  // Tab switching is available on every settled layer except the rating sheet,
  // where Left/Right must not throw away an unsubmitted choice.
  if (state_ == State::Front || state_ == State::Back || state_ == State::Empty || state_ == State::Done) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      switchTab(-1);
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      switchTab(1);
      return;
    }
  }

  switch (state_) {
    case State::LoadingQueue:
      if (!started_) {
        started_ = true;
        requestUpdateAndWait();
        loadQueue();
      }
      break;
    case State::FetchingCard:
      if (!cardAttempted_) {
        cardAttempted_ = true;
        requestUpdateAndWait();
        fetchCard();
      }
      break;
    case State::Failed:
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        started_ = false;
        failText_ = nullptr;
        state_ = State::LoadingQueue;
        requestUpdate();
      }
      break;
    case State::Empty:
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        started_ = false;
        state_ = State::LoadingQueue;
        requestUpdate();
      }
      break;
    case State::Front:
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        reveal();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                 mappedInput.wasReleased(MappedInputManager::Button::PageBack)) {
        moveCard(-1);
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
                 mappedInput.wasReleased(MappedInputManager::Button::PageForward)) {
        moveCard(1);
      }
      break;
    case State::Back: {
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        openRating(0);
        break;
      }
      // The card can be many lines; holding a side key repeats the scroll.
      constexpr unsigned long REPEAT_DELAY_MS = 450;
      constexpr unsigned long REPEAT_INTERVAL_MS = 120;
      const unsigned long now = millis();
      const bool repeatDue = mappedInput.getHeldTime() > REPEAT_DELAY_MS &&
                             (scrollRepeatMs_ == 0 || now - scrollRepeatMs_ > REPEAT_INTERVAL_MS);
      const bool upActive = mappedInput.isPressed(MappedInputManager::Button::Up) ||
                            mappedInput.isPressed(MappedInputManager::Button::PageBack);
      const bool downActive = mappedInput.isPressed(MappedInputManager::Button::Down) ||
                              mappedInput.isPressed(MappedInputManager::Button::PageForward);
      const bool upPressed = mappedInput.wasPressed(MappedInputManager::Button::Up) ||
                             mappedInput.wasPressed(MappedInputManager::Button::PageBack);
      const bool downPressed = mappedInput.wasPressed(MappedInputManager::Button::Down) ||
                               mappedInput.wasPressed(MappedInputManager::Button::PageForward);
      if ((upPressed || (upActive && repeatDue)) && scrollLine_ > 0) {
        --scrollLine_;
        scrollRepeatMs_ = now;
        requestUpdate();
      } else if ((downPressed || (downActive && repeatDue)) && scrollLine_ < maxScroll_) {
        ++scrollLine_;
        scrollRepeatMs_ = now;
        requestUpdate();
      }
      break;
    }
    case State::Rating:
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        submitRating();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                 mappedInput.wasReleased(MappedInputManager::Button::PageBack)) {
        moveRating(-1);
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
                 mappedInput.wasReleased(MappedInputManager::Button::PageForward)) {
        moveRating(1);
      }
      break;
    case State::Done:
      break;
  }
}

void ReviewActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, true);
  const int bodyFont = SETTINGS.getReaderFontId();
  const int left = safe.x + metrics.contentSidePadding;
  const int right = safe.x + safe.width - metrics.contentSidePadding;
  const int textWidth = right - left;
  const int lineH = renderer.getLineHeight(bodyFont);

  char title[80];
  if (index_ < view_.size()) {
    snprintf(title, sizeof(title), "%s %u / %u", tr(STR_REVIEW_TODAY), static_cast<unsigned>(index_ + 1),
             static_cast<unsigned>(view_.size()));
  } else {
    snprintf(title, sizeof(title), "%s", tr(STR_REVIEW_TODAY));
  }
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.headerHeight}, title);

  const int tabTop = metrics.topPadding + metrics.headerHeight;
  tabInfos_[0].selected = tab_ == Tab::Hanzi;
  tabInfos_[1].selected = tab_ == Tab::Words;
  GUI.drawTabBar(renderer, Rect{0, tabTop, renderer.getScreenWidth(), metrics.tabBarHeight}, tabInfos_, false);

  const int contentTop = tabTop + metrics.tabBarHeight + metrics.verticalSpacing;
  const int bodyTop = contentTop + 12;  // clears the session progress bar

  const char* statusText = nullptr;
  switch (status_) {
    case Status::Offline:
      statusText = tr(STR_REVIEW_OFFLINE);
      break;
    case Status::Syncing:
      statusText = tr(STR_WORD_SYNCING);
      break;
    case Status::Synced:
      statusText = tr(STR_WORD_SYNCED);
      break;
    case Status::Pending:
      statusText = tr(STR_WORD_PENDING);
      break;
    case Status::SyncFailed:
      statusText = tr(STR_WORD_SYNC_FAILED);
      break;
    case Status::SaveFailed:
      statusText = tr(STR_WORD_SAVE_FAILED);
      break;
    case Status::None:
      break;
  }
  const int statusH = statusText != nullptr ? lineH + 4 : 0;
  const int contentBottom = safe.y + safe.height - metrics.verticalSpacing - statusH;

  // Session progress for the active tab: a thin rule that fills with the card
  // position. It is the one persistent orientation cue on every review state.
  if (!view_.empty() && textWidth > 2) {
    renderer.drawRect(left, contentTop, textWidth, 4, true);
    const size_t done = std::min(index_, view_.size());
    const int fillW = static_cast<int>((static_cast<uint64_t>(textWidth - 2) * done) / view_.size());
    if (fillW > 0) renderer.fillRect(left + 1, contentTop + 1, fillW, 2, true);
  }

  const auto centered = [&](const char* text, const int y, const bool bold = false) {
    if (text == nullptr) return;
    const auto style = bold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
    const int width = renderer.getTextWidth(bodyFont, text, style);
    renderer.drawText(bodyFont, left + (textWidth - width) / 2, y, text, true, style);
  };

  if (state_ == State::LoadingQueue) {
    centered(tr(STR_REVIEW_LOADING), bodyTop + lineH * 2);
  } else if (state_ == State::Failed) {
    centered(tr(STR_REVIEW_FAILED), bodyTop + lineH * 2, true);
    centered(failText_, bodyTop + lineH * 3 + 8);
  } else if (state_ == State::Empty) {
    centered(tr(STR_REVIEW_DONE), bodyTop + lineH * 2, true);
    auto hint = renderer.wrappedText(bodyFont, tr(STR_REVIEW_EMPTY_HINT), textWidth, 3);
    int y = bodyTop + lineH * 4;
    for (const auto& line : hint) {
      centered(line.c_str(), y);
      y += lineH + 4;
    }
  } else if (state_ == State::Done) {
    centered(tr(STR_REVIEW_COMPLETE), bodyTop + lineH * 2, true);
  } else if (state_ == State::Front) {
    // The word is the page: one grey plate, large quiet whitespace, and the
    // reveal action named only in the bottom hint bar.
    const auto wordLines = renderer.wrappedText(bodyFont, currentWord(), textWidth - 24, 2);
    const int plateH = lineH * static_cast<int>(wordLines.size()) + 28;
    renderer.fillRoundedRect(left, bodyTop + lineH, textWidth, plateH, 8, Color::LightGray);
    int wy = bodyTop + lineH + 14;
    for (const auto& line : wordLines) {
      centered(line.c_str(), wy, true);
      wy += lineH;
    }
  } else if (state_ == State::Rating) {
    const int sectionH = CompanionUi::drawSectionLabel(renderer, left, bodyTop, textWidth, tr(STR_REVIEW_RATE_TITLE));
    const char* choices[] = {tr(STR_REVIEW_FORGOT), tr(STR_REVIEW_FUZZY), tr(STR_REVIEW_KNOWN)};
    const int rowsTop = bodyTop + sectionH + metrics.verticalSpacing;
    const int gap = 6;
    int optionH = (contentBottom - rowsTop - gap * 2) / 3;
    optionH = std::min(56, std::max(34, optionH));
    const int rowsWidth = textWidth - metrics.sideButtonHintsWidth;
    int y = rowsTop;
    for (int i = 0; i < 3; ++i) {
      CompanionUi::drawSelectRow(renderer, Rect{left, y, rowsWidth, optionH}, i + 1, choices[i], nullptr,
                                 i == ratingChoice_);
      y += optionH + gap;
    }
  } else {
    const int sectionH =
        CompanionUi::drawSectionLabel(renderer, left, bodyTop, textWidth, tr(STR_COMPANION_REVIEW_SECTION));
    const int wordY = bodyTop + sectionH + 6;
    centered(currentWord(), wordY, true);
    const int ruleY = wordY + lineH + 6;
    renderer.drawLine(left, ruleY, right - 1, ruleY, true);
    const int bodyTextTop = ruleY + 12;
    if (state_ == State::FetchingCard) {
      centered(tr(STR_REVIEW_LOADING), bodyTextTop + lineH);
    } else if (!cardReady_) {
      centered(tr(STR_REVIEW_NO_CARD), bodyTextTop + lineH);
    } else {
      const int bodyWidth = textWidth - metrics.sideButtonHintsWidth;
      if (!linesBuilt_ || builtFontId_ != bodyFont || builtWidth_ != bodyWidth) buildLines(bodyFont, bodyWidth);
      // The IPA face may be taller than a small reader body; keep one line box
      // that fits both so a phonetic row never overlaps its neighbour.
      const int bodyLineH = std::max(lineH, renderer.getLineHeight(IPA_FONT_ID)) + 2;
      const int visibleLines = bodyLineH > 0 ? (contentBottom - bodyTextTop) / bodyLineH : 0;
      maxScroll_ = std::max(0, static_cast<int>(lines_.size()) - visibleLines);
      scrollLine_ = std::min(scrollLine_, maxScroll_);
      int y = bodyTextTop;
      for (size_t i = static_cast<size_t>(scrollLine_); i < lines_.size() && y <= contentBottom - bodyLineH; ++i) {
        const bool phonetic = i < linePhonetic_.size() && linePhonetic_[i] != 0;
        const bool bold = i < lineBold_.size() && lineBold_[i] != 0;
        renderer.drawText(phonetic ? IPA_FONT_ID : bodyFont, left, y, lines_[i].c_str(), true,
                          bold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
        y += bodyLineH;
      }
    }
  }

  if (statusText != nullptr) {
    centered(statusText, safe.y + safe.height - metrics.verticalSpacing - lineH);
  }
  if (state_ == State::Back && maxScroll_ > 0) {
    GUI.drawSideButtonHints(renderer, tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  } else if (state_ == State::Front) {
    GUI.drawSideButtonHints(renderer, tr(STR_REVIEW_PREV), tr(STR_REVIEW_NEXT));
  } else if (state_ == State::Rating) {
    GUI.drawSideButtonHints(renderer, tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  }

  const char* confirm = "";
  if (state_ == State::Front) {
    confirm = tr(STR_REVIEW_REVEAL);
  } else if (state_ == State::Back) {
    confirm = tr(STR_COMPANION_RATE);
  } else if (state_ == State::Rating) {
    confirm = tr(STR_REVIEW_SUBMIT);
  } else if (state_ == State::Failed) {
    confirm = tr(STR_RETRY);
  } else if (state_ == State::Empty) {
    // Nothing failed here: the queue is simply empty and Confirm reloads it.
    confirm = tr(STR_REFRESH);
  }
  const bool tabsActive =
      state_ == State::Front || state_ == State::Back || state_ == State::Empty || state_ == State::Done;
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirm, tabsActive ? tr(STR_DIR_LEFT) : "",
                                            tabsActive ? tr(STR_DIR_RIGHT) : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
