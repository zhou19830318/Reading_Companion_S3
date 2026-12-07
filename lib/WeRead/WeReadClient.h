#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

// Client for the WeRead web endpoints used by the 微信读书 entry. The private
// API is the same one the OnePage/CrossMux port uses: QR sign-in, shelf sync,
// and chapter downloads that are assembled into a normal EPUB on the SD card.
//
// The class deliberately holds no large buffers. Every network call is
// blocking; callers run the long operations (sign-in polling, chapter
// downloads) from a worker task and paint a waiting frame first. SD access
// still goes through HalStorage, so it is serialized with the rest of the
// firmware.
namespace WeRead {

constexpr const char* DIRECTORY = "/微信读书";
constexpr const char* SHELF_PATH = "/微信读书/.shelf.json";
constexpr const char* ACCOUNT_PATH = "/微信读书/.shelf.account";
constexpr const char* PROGRESS_PATH = "/微信读书/.progress.json";

struct Book {
  std::string id;
  std::string title;
  std::string intro;
  uint64_t readUpdateTime = 0;
  // Whole-book percentage from the shelf's bookProgress list, when the server
  // reports one. Shown on the shelf row like the phone app's 进度 column.
  float progress = 0.0f;
  bool hasProgress = false;
};

// One store search hit. The web search endpoint is public (no session), so
// 书城 search works even when only the shelf call needs credentials.
struct SearchResult {
  std::string id;
  std::string title;
  std::string author;
  std::string intro;
  uint16_t rating = 0;  // newRating as reported (0..1000, i.e. percent x10)
  bool hasRating = false;
  bool soldout = false;
  // Store price in yuan (-1 when the store reports no one-time price). A
  // payType bit-1 hit means the title is included in the 会员 subscription.
  float price = -1.0f;
  bool member = false;
};

// Reading position as recorded by WeRead's own clients. The server usually
// reports a chapter uid plus a word offset inside it; the whole-book percentage
// is optional. `chapterFraction` is the offset resolved against the chapter's
// word count, ready to feed a section page jump.
struct CloudProgress {
  std::string chapterUid;
  uint32_t chapterOffset = 0;
  bool hasChapterOffset = false;
  uint32_t percent = 0;
  bool hasPercent = false;
  float chapterFraction = 0.0f;
  bool hasChapterFraction = false;
};

enum class Result : uint8_t {
  Ok,
  NoWifi,
  NoSession,
  SessionExpired,
  Network,
  Server,
  Json,
  NoData,
  Cancelled,
  Clock,
  Memory,
};

const char* resultName(Result result);

enum class LoginStatus : uint8_t { Waiting, Confirmed, Failed, Cancelled };

class Client {
 public:
  Client() = default;
  ~Client() = default;

  bool loadSession();
  bool hasSession() const { return !session_.empty(); }
  std::string account() const;
  void clearSession();

  // GET /api/auth/getLoginUid. `qrUrl` is the URL encoded in the QR code.
  Result loginQr(std::string& qrUrl, std::string& uid);

  // Poll /api/auth/getLoginInfo until the scan is confirmed or `timeoutMs`
  // elapses. On success the session cookie is stored in NVS.
  LoginStatus waitForLogin(const std::string& uid, const std::atomic<bool>& cancelled, uint32_t timeoutMs = 120000);

  // Refresh the shelf from the server. A successful response is cached on SD
  // under the signed-in account.
  Result fetchShelf(std::vector<Book>& out);

  // Load the last shelf snapshot when it belongs to the current session.
  Result loadCachedShelf(std::vector<Book>& out);

  // Search the public 书城 index (GET /web/search/global, e-books only).
  // `out` is capped at 20 entries; an empty list with Result::Ok means the
  // query simply had no hits.
  Result search(const std::string& keyword, std::vector<SearchResult>& out);

  // Download and assemble one book. Completed chapters are cached so a retry
  // resumes instead of re-fetching the whole book.
  Result downloadBook(const Book& book, const std::atomic<bool>& cancelled, std::atomic<int>& progress,
                      std::string& outPath);

  bool isDownloaded(const Book& book) const;
  static std::string bookPath(const Book& book);

  // Book id encoded in a downloaded path ("<DIRECTORY>/Title [id].epub").
  static bool bookIdFromPath(const std::string& path, std::string& out);

  // Whole-book position recorded by the account on the WeRead servers. This is
  // the position the phone resumed from, so opening a cached book here should
  // adopt it instead of the local progress.bin page.
  Result fetchProgress(const std::string& bookId, CloudProgress& out);

  // Store a local position until the network can carry it. The queue is keyed
  // by book and tagged with the signed-in account so switching accounts never
  // uploads one user's position as another's.
  bool queueProgress(const std::string& bookId, const std::string& chapterUid, float chapterFraction,
                     uint32_t bookPercent);
  bool hasPendingProgress(const std::string& bookId);

  // Upload every queued position. Successful entries are removed; failures are
  // left for the next call, so a flaky network never loses the position.
  Result flushProgressQueue();

 private:
  Result prepareNetwork() const;
  bool saveSession(const std::string& cookie);
  void saveShelfCache(const std::string& body) const;
  Result uploadProgress(const std::string& bookId, const std::string& chapterUid, float chapterFraction,
                        uint32_t bookPercent);
  std::string session_;
};

}  // namespace WeRead
