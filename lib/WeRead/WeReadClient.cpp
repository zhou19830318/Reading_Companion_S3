#include "WeReadClient.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <NetBootstrap.h>
#include <Preferences.h>
#include <Utf8.h>
#include <WiFi.h>
#include <ZipFile.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/md5.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <string_view>

#include "WeReadEpub.h"
#include "WeReadProtocol.h"

namespace WeRead {
namespace {

constexpr const char* kOrigin = "https://weread.qq.com";
constexpr const char* kDefaultReferer = "https://weread.qq.com/";
constexpr size_t kMaxBodyBytes = 4 * 1024 * 1024;
constexpr size_t kMaxImageBytes = 8 * 1024 * 1024;
constexpr size_t kMaxTextFileBytes = 4 * 1024 * 1024;
constexpr uint64_t kMinValidEpoch = 1700000000ULL;

struct Connection {
  esp_http_client_handle_t handle = nullptr;
  ~Connection() {
    if (handle) esp_http_client_cleanup(handle);
  }
};

struct ResponseSink {
  std::string* body = nullptr;
  HalFile* output = nullptr;
  WeReadProtocol::PsvtsExtractor* token = nullptr;
  bool failed = false;
  size_t received = 0;
};

esp_err_t onHttpData(esp_http_client_event_t* event) {
  if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
  auto* sink = static_cast<ResponseSink*>(event->user_data);
  if (!sink || sink->failed || event->data_len < 0) return ESP_FAIL;
  const auto length = static_cast<size_t>(event->data_len);
  sink->received += length;
  if (sink->token) {
    if (!sink->token->complete()) {
      sink->failed = !sink->token->feed(static_cast<const uint8_t*>(event->data), length);
    }
  } else if (sink->output) {
    sink->failed = sink->output->write(event->data, length) != length;
  } else if (sink->body) {
    if (sink->body->size() + length <= kMaxBodyBytes) {
      sink->body->append(static_cast<const char*>(event->data), length);
    } else {
      sink->failed = true;
    }
  }
  return sink->failed ? ESP_FAIL : ESP_OK;
}

bool request(Connection& connection, const char* stage, const std::string& path, const std::string& cookie,
             JsonDocument* json, std::string* raw, HalFile* output, WeReadProtocol::PsvtsExtractor* token,
             const std::string& post = {}, const char* referer = kDefaultReferer, bool longPoll = false,
             bool* timedOut = nullptr, int timeoutMs = 15000) {
  if (timedOut) *timedOut = false;
  const std::string url = std::string(kOrigin) + path;
  std::string localBody;
  std::string* body = raw ? raw : &localBody;
  if (raw) raw->clear();

  ResponseSink sink;
  if (!output && !token) sink.body = body;
  sink.output = output;
  sink.token = token;

  esp_http_client_config_t config{};
  config.url = url.c_str();
  config.timeout_ms = longPoll ? 25000 : timeoutMs;
  config.disable_auto_redirect = true;
  config.crt_bundle_attach = esp_crt_bundle_attach;
  config.user_data = &sink;
  config.event_handler = onHttpData;

  if (!connection.handle) connection.handle = esp_http_client_init(&config);
  auto* client = connection.handle;
  if (!client) {
    LOG_ERR("WR", "%s: could not create HTTP client", stage);
    return false;
  }
  if (esp_http_client_set_url(client, url.c_str()) != ESP_OK ||
      esp_http_client_set_user_data(client, &sink) != ESP_OK ||
      esp_http_client_set_timeout_ms(client, longPoll ? 25000 : timeoutMs) != ESP_OK) {
    LOG_ERR("WR", "%s: could not configure HTTP client", stage);
    return false;
  }
  esp_http_client_set_method(client, HTTP_METHOD_GET);
  esp_http_client_set_post_field(client, nullptr, 0);
  esp_http_client_delete_header(client, "Content-Type");
  esp_http_client_delete_header(client, "Origin");
  esp_http_client_set_header(client, "Referer", referer);
  esp_http_client_set_header(client, "Accept", "application/json");
  if (!cookie.empty()) esp_http_client_set_header(client, "Cookie", cookie.c_str());
  if (!post.empty()) {
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Origin", kOrigin);
    esp_http_client_set_post_field(client, post.data(), post.size());
  }

  esp_err_t result = esp_http_client_perform(client);
  int status = esp_http_client_get_status_code(client);
  if (!output && !token && !sink.failed && result != ESP_OK && body->empty()) {
    esp_http_client_close(client);
    result = esp_http_client_perform(client);
    status = esp_http_client_get_status_code(client);
  }
  esp_http_client_set_user_data(client, nullptr);

  if (timedOut && result == ESP_ERR_HTTP_EAGAIN && status <= 0) {
    *timedOut = true;
    return false;
  }
  if (sink.failed || result != ESP_OK || status != 200) {
    LOG_ERR("WR", "%s: HTTP %d, transport=%s, rejected=%d", stage, status, esp_err_to_name(result), sink.failed);
    return false;
  }
  if (token) return token->complete();
  // `raw` and `json` may both be requested: the shelf caches the exact body while
  // parsing it. Only a caller with no JsonDocument skips parsing.
  if (!json) return true;
  const auto error = deserializeJson(*json, *body);
  if (error) LOG_ERR("WR", "%s: JSON %s", stage, error.c_str());
  return !error;
}

bool validCookie(const char* value, const size_t length) {
  if (!value || length < 16 || length > 1024) return false;
  if (strncmp(value, "wr_vid=", 7) != 0) return false;
  if (strstr(value, "; wr_skey=") == nullptr) return false;
  for (size_t i = 0; i < length; ++i) {
    const unsigned char ch = static_cast<unsigned char>(value[i]);
    if (ch == '\r' || ch == '\n' || ch == 0) return false;
  }
  return true;
}

bool safeId(const std::string& value, size_t maxLength = 80) {
  if (value.empty() || value.size() > maxLength) return false;
  for (const char ch : value) {
    if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
      return false;
    }
  }
  return true;
}

std::string readTextFile(const std::string& path, size_t maxBytes = kMaxTextFileBytes) {
  HalFile file;
  if (!Storage.openFileForRead("WR", path, file)) return {};
  const uint64_t size = file.fileSize64();
  if (size == 0 || size > maxBytes) return {};
  std::string data;
  data.resize(static_cast<size_t>(size));
  size_t total = 0;
  while (total < data.size()) {
    const int got = file.read(&data[total], data.size() - total);
    if (got <= 0) break;
    total += static_cast<size_t>(got);
  }
  data.resize(total);
  return data;
}

bool writeTextFile(const std::string& path, const std::string& data) {
  HalFile file;
  if (!Storage.openFileForWrite("WR", path, file)) return false;
  const bool ok = data.empty() || file.write(data.data(), data.size()) == data.size();
  file.close();
  return ok;
}

bool md5Hex(const uint8_t* bytes, size_t length, char out[33]) {
  unsigned char digest[16];
  if (mbedtls_md5(bytes, length, digest) != 0) return false;
  for (size_t i = 0; i < sizeof(digest); ++i) snprintf(out + i * 2, 3, "%02x", digest[i]);
  return true;
}

bool appendDecoded(void* context, const uint8_t* bytes, size_t count) {
  static_cast<std::string*>(context)->append(reinterpret_cast<const char*>(bytes), count);
  return true;
}

bool decodeChapter(std::string& data, std::string& decoded) {
  if (data.size() < 4) return false;
  const size_t tail = std::min<size_t>(4, (data.size() + 9) / 10);
  uint32_t swaps[10]{};
  const size_t count = WeReadProtocol::swapPositions(
      data.size(), reinterpret_cast<const uint8_t*>(data.data() + data.size() - tail), tail, swaps);
  if (!count || count % 2) return false;
  for (size_t remaining = count; remaining >= 2; remaining -= 2) {
    for (int delta = 1; delta >= 0; --delta) {
      const size_t a = swaps[remaining - 1] + delta;
      const size_t b = swaps[remaining - 2] + delta;
      if (a < data.size() && b < data.size()) std::swap(data[a], data[b]);
    }
  }
  WeReadProtocol::Base64UrlDecoder decoder(appendDecoded, &decoded);
  return decoder.feed(reinterpret_cast<const uint8_t*>(data.data()), data.size()) && decoder.finish();
}

JsonArrayConst findChapters(JsonVariantConst node, unsigned depth = 0) {
  if (depth >= 12) return {};
  if (const auto array = node.as<JsonArrayConst>(); !array.isNull()) {
    if (array.size() && !array[0]["chapterUid"].isNull()) return array;
    for (const auto child : array) {
      if (const auto result = findChapters(child, depth + 1); !result.isNull()) return result;
    }
  } else if (const auto object = node.as<JsonObjectConst>(); !object.isNull()) {
    for (const auto field : object) {
      if (const auto result = findChapters(field.value(), depth + 1); !result.isNull()) return result;
    }
  }
  return {};
}

// Progress records report ids as JSON numbers while shelf/chapter responses
// quote them. Normalise either shape into the text form the rest of the client
// uses.
bool formatId(JsonVariantConst value, char* out, size_t size) {
  if (out == nullptr || size == 0) return false;
  out[0] = '\0';
  if (value.is<const char*>()) {
    const char* text = value.as<const char*>();
    if (!text || !*text) return false;
    snprintf(out, size, "%s", text);
    return true;
  }
  if (value.is<unsigned long>() || value.is<unsigned int>() || value.is<int>() || value.is<long>()) {
    snprintf(out, size, "%llu", static_cast<unsigned long long>(value.as<uint64_t>()));
    return true;
  }
  return false;
}

// WeRead wraps the remote position differently per endpoint (and per account
// version), so look for the record itself: an object carrying a chapter uid
// plus a percentage, owned by the requested book when it names one.
JsonObjectConst findProgressRecord(JsonVariantConst node, const std::string& bookId, unsigned depth = 0) {
  if (depth >= 8) return {};
  if (const auto object = node.as<JsonObjectConst>(); !object.isNull()) {
    char chapter[24] = {};
    if (!formatId(object["chapterUid"], chapter, sizeof(chapter))) {
      formatId(object["chapterId"], chapter, sizeof(chapter));
    }
    float percent = -1.0f;
    for (const char* key : {"progress", "readingProgress", "percent"}) {
      if (object[key].is<float>() || object[key].is<int>()) {
        percent = object[key].as<float>();
        break;
      }
    }
    const bool hasOffset = !object["chapterOffset"].isNull() || !object["chapterPos"].isNull();
    if (*chapter && (percent >= 0.0f || hasOffset)) {
      const char* owner = object["bookId"] | (object["book_id"] | "");
      if (!*owner || bookId == owner) return object;
    }
    for (const auto field : object) {
      if (const auto result = findProgressRecord(field.value(), bookId, depth + 1); !result.isNull()) return result;
    }
  } else if (const auto array = node.as<JsonArrayConst>(); !array.isNull()) {
    for (const auto child : array) {
      if (const auto result = findProgressRecord(child, bookId, depth + 1); !result.isNull()) return result;
    }
  }
  return {};
}

bool parseShelf(JsonDocument& json, std::vector<Book>& out) {
  const auto books = json["books"].as<JsonArrayConst>();
  if (books.isNull()) return false;
  out.clear();
  out.reserve(std::min<size_t>(books.size(), 400));
  for (const auto book : books) {
    const char* title = book["title"] | "";
    auto id = book["bookId"].as<std::string>();
    if (!*title || !safeId(id)) continue;
    Book entry;
    entry.id = std::move(id);
    entry.title = title;
    if (entry.title.size() > 160) {
      const int safe = utf8SafeTruncateBuffer(entry.title.c_str(), 160);
      entry.title.resize(static_cast<size_t>(safe));
    }
    entry.intro = static_cast<const char*>(book["intro"] | "");
    if (entry.intro.size() > 240) {
      const int safe = utf8SafeTruncateBuffer(entry.intro.c_str(), 240);
      entry.intro.resize(static_cast<size_t>(safe));
    }
    entry.readUpdateTime = book["readUpdateTime"] | static_cast<uint64_t>(0);
    out.push_back(std::move(entry));
  }
  // The shelf carries the per-book percentage in a flat side list, the same
  // "进度" column the phone app shows, rather than inside each book object.
  const auto progressList = json["bookProgress"].as<JsonArrayConst>();
  if (!progressList.isNull()) {
    for (const auto item : progressList) {
      const auto id = item["bookId"].as<std::string>();
      const auto value = item["progress"].isNull() ? item["readingProgress"] : item["progress"];
      if (id.empty() || (!value.is<int>() && !value.is<float>())) continue;
      for (auto& entry : out) {
        if (entry.id != id) continue;
        entry.progress = value.as<float>();
        entry.hasProgress = true;
        LOG_DBG("WR", "shelf progress %s = %.2f", entry.id.c_str(), entry.progress);
        break;
      }
    }
  }
  std::stable_sort(out.begin(), out.end(),
                   [](const Book& left, const Book& right) { return left.readUpdateTime > right.readUpdateTime; });
  return true;
}

std::string sanitizeTitle(const std::string& title) {
  std::string name = title;
  if (name.size() > 96) {
    const int safe = utf8SafeTruncateBuffer(name.c_str(), 96);
    name.resize(static_cast<size_t>(safe));
  }
  for (char& ch : name) {
    const unsigned char value = static_cast<unsigned char>(ch);
    if (value < 32 || std::string_view("<>:\"/\\|?*").find(ch) != std::string_view::npos) ch = '_';
  }
  while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();
  if (name.empty()) name = "book";
  return name;
}

struct ImageSink {
  HalFile* file = nullptr;
  std::string* mediaType = nullptr;
  size_t total = 0;
  bool failed = false;
  // HTTP events are not guaranteed to be >= 8 bytes: a 1-byte first event
  // used to set total=1, so the old `total == 0` guard never sniffed the PNG
  // signature on the next event and every such image was rejected. Keep the
  // first bytes across events and sniff once enough have arrived.
  uint8_t head[12] = {};
  size_t headLen = 0;
};

esp_err_t onImageData(esp_http_client_event_t* event) {
  if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
  auto* sink = static_cast<ImageSink*>(event->user_data);
  if (!sink || sink->failed || event->data_len < 0) return ESP_FAIL;
  const auto length = static_cast<size_t>(event->data_len);
  if (sink->total + length > kMaxImageBytes) {
    sink->failed = true;
    return ESP_FAIL;
  }
  if (sink->headLen < sizeof(sink->head)) {
    const size_t copy = std::min(length, sizeof(sink->head) - sink->headLen);
    memcpy(sink->head + sink->headLen, event->data, copy);
    sink->headLen += copy;
    if (sink->mediaType->empty() && sink->headLen >= 2) {
      if (sink->head[0] == 0xFF && sink->head[1] == 0xD8) {
        *sink->mediaType = "image/jpeg";
      } else if (sink->headLen >= 8 && memcmp(sink->head, "\x89PNG\r\n\x1a\n", 8) == 0) {
        *sink->mediaType = "image/png";
      }
    }
  }
  if (sink->file->write(event->data, length) != length) {
    sink->failed = true;
    return ESP_FAIL;
  }
  sink->total += length;
  return ESP_OK;
}

bool fetchImage(const std::string& source, const std::string& path, std::string& mediaType, const std::string& cookie,
                const char* referer = kDefaultReferer) {
  auto url = makeUniqueNoThrow<char[]>(1024);
  if (!url) return false;
  auto type = WeReadProtocol::normalizeCoverImageUrl(source.c_str(), url.get(), 1024);
  if (type == WeReadProtocol::ImageType::None) {
    type = WeReadProtocol::normalizeImageUrl(source.c_str(), url.get(), 1024);
  }
  if (type == WeReadProtocol::ImageType::None) return false;

  HalFile file;
  if (!Storage.openFileForWrite("WR", path, file)) return false;
  ImageSink sink;
  sink.file = &file;
  sink.mediaType = &mediaType;
  esp_http_client_config_t config{};
  config.url = url.get();
  config.crt_bundle_attach = esp_crt_bundle_attach;
  // res.weread.qq.com answers 302 to a signed COS URL; refusing redirects
  // turned every illustration into a failed fetch.
  config.disable_auto_redirect = false;
  config.timeout_ms = 8000;
  config.user_data = &sink;
  config.event_handler = onImageData;
  auto* client = esp_http_client_init(&config);
  bool ok = false;
  if (client) {
    // res.weread.qq.com serves chapter assets only to a signed-in reader; the
    // plain unauthenticated GET returned 403 and every illustration became a
    // blank placeholder. The Referer must be the reader URL, not the site
    // root: the chapter resource endpoint checks it (and the archive download
    // below uses the same value).
    esp_http_client_set_header(client, "Cookie", cookie.c_str());
    esp_http_client_set_header(client, "Referer", referer);
    esp_http_client_set_header(client, "Origin", kOrigin);
    // Prefer formats the e-ink decoder actually understands. Without Accept
    // some CDNs answer with WebP, which has no decoder here.
    esp_http_client_set_header(client, "Accept", "image/jpeg,image/png;q=0.9,image/*;q=0.8");
    const esp_err_t result = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    if (status != 200) LOG_ERR("WR", "image HTTP %d: %s", status, source.c_str());
    ok = result == ESP_OK && status == 200 && !sink.failed && sink.total > 0 && !mediaType.empty() &&
         esp_http_client_is_complete_data_received(client);
    if (status == 200 && sink.total > 0 && mediaType.empty()) {
      LOG_ERR("WR", "image is not JPEG/PNG (head=%02x %02x %02x %02x): %s", sink.head[0], sink.head[1], sink.head[2],
              sink.head[3], source.c_str());
    }
    esp_http_client_cleanup(client);
  }
  file.close();
  if (!ok) {
    LOG_ERR("WR", "image fetch failed: %s", source.c_str());
    Storage.remove(path.c_str());
  }
  return ok;
}

// ---------------------------------------------------------------------------
// Chapter resource archives
//
// WeRead's decoded chapter XHTML points illustrations at
// `https://res.weread.qq.com/wrepub/<entry>` (usually without a file
// extension). The same <entry> is stored in the catalog's per-chapter `tar`
// archive. Fetching the archive is both faster than one HTTP request per
// image and works when the CDN image endpoint is unavailable; exporters that
// only follow the remote URLs lose whole illustrations.
//
// The archive is a POSIX tar for normal EPUB books; cloud-converted books can
// point `tar` at a ZIP. Both are handled, and every entry is typed by magic
// bytes because entries frequently have no extension.

struct ChapterAsset {
  std::string key;
  std::string href;
  uint16_t order = 0;
  bool used = false;
};

constexpr size_t kMaxArchiveBytes = 64 * 1024 * 1024;
constexpr size_t kMaxChapterImages = 64;
constexpr size_t kMaxArchiveEntries = 256;
constexpr size_t kArchiveChunkBytes = 4096;

std::string pathBasename(std::string_view path) {
  const auto query = path.find_first_of("?#");
  if (query != std::string_view::npos) path = path.substr(0, query);
  const auto slash = path.find_last_of("/\\");
  if (slash != std::string_view::npos) path = path.substr(slash + 1);
  return std::string(path);
}

std::string pathStem(const std::string& name) {
  const auto dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}

// XHTML is XML, but WeRead has emitted upper-case <IMG>/<IMAGE> in some
// renditions and the old std::string::find("<img") scan silently left those
// chapters untouched. Compare ASCII case-insensitively without allocating.
size_t findIgnoreCase(const std::string& haystack, std::string_view needle, size_t from = 0) {
  if (needle.empty()) return from <= haystack.size() ? from : std::string::npos;
  if (from > haystack.size() || haystack.size() - from < needle.size()) return std::string::npos;
  const auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
  const char first = lower(needle[0]);
  for (size_t i = from; i + needle.size() <= haystack.size(); ++i) {
    if (lower(haystack[i]) != first) continue;
    size_t matched = 1;
    while (matched < needle.size() && lower(haystack[i + matched]) == lower(needle[matched])) ++matched;
    if (matched == needle.size()) return i;
  }
  return std::string::npos;
}

bool detectImageMagic(const uint8_t* head, size_t length, const char*& extension, const char*& mediaType) {
  if (length >= 2 && head[0] == 0xFF && head[1] == 0xD8) {
    extension = ".jpg";
    mediaType = "image/jpeg";
    return true;
  }
  static constexpr uint8_t kPngMagic[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (length >= sizeof(kPngMagic) && memcmp(head, kPngMagic, sizeof(kPngMagic)) == 0) {
    extension = ".png";
    mediaType = "image/png";
    return true;
  }
  return false;
}

std::string resolveAssetUrl(const std::string& source) {
  if (source.rfind("//", 0) == 0) return "https:" + source;
  if (source.rfind("http://", 0) == 0) return "https://" + source.substr(7);
  if (source.rfind("https://", 0) == 0) return source;
  if (!source.empty() && source[0] == '/') return std::string(kOrigin) + source;
  return std::string(kOrigin) + "/" + source;
}

std::string readerReferer(const std::string& bookId, const std::string& chapterUid) {
  char book[128] = {};
  char chapter[128] = {};
  if (WeReadProtocol::encodeId(bookId.c_str(), md5Hex, book, sizeof(book)) &&
      WeReadProtocol::encodeId(chapterUid.c_str(), md5Hex, chapter, sizeof(chapter))) {
    return std::string(kOrigin) + "/web/reader/" + book + "k" + chapter;
  }
  return kDefaultReferer;
}

struct RawSink {
  HalFile* file = nullptr;
  size_t total = 0;
  size_t max = 0;
  bool failed = false;
};

esp_err_t onRawData(esp_http_client_event_t* event) {
  if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
  auto* sink = static_cast<RawSink*>(event->user_data);
  if (!sink || sink->failed || event->data_len < 0) return ESP_FAIL;
  const auto length = static_cast<size_t>(event->data_len);
  if (sink->max != 0 && sink->total + length > sink->max) {
    sink->failed = true;
    return ESP_FAIL;
  }
  if (sink->file->write(event->data, length) != length) {
    sink->failed = true;
    return ESP_FAIL;
  }
  sink->total += length;
  return ESP_OK;
}

bool fetchAsset(const std::string& source, const std::string& path, const std::string& cookie, const char* referer,
                size_t maxBytes) {
  auto url = makeUniqueNoThrow<char[]>(1024);
  if (!url) return false;
  if (!WeReadProtocol::normalizeAssetUrl(source.c_str(), url.get(), 1024)) {
    LOG_ERR("WR", "asset URL rejected: %.160s", source.c_str());
    return false;
  }

  HalFile file;
  if (!Storage.openFileForWrite("WR", path, file)) return false;
  RawSink sink;
  sink.file = &file;
  sink.max = maxBytes;
  esp_http_client_config_t config{};
  config.url = url.get();
  config.crt_bundle_attach = esp_crt_bundle_attach;
  config.disable_auto_redirect = false;
  config.timeout_ms = 30000;
  config.user_data = &sink;
  config.event_handler = onRawData;
  auto* client = esp_http_client_init(&config);
  bool ok = false;
  if (client) {
    if (!cookie.empty()) esp_http_client_set_header(client, "Cookie", cookie.c_str());
    esp_http_client_set_header(client, "Referer", referer ? referer : kDefaultReferer);
    esp_http_client_set_header(client, "Origin", kOrigin);
    esp_http_client_set_header(client, "Accept", "*/*");
    const esp_err_t result = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    if (status != 200) LOG_ERR("WR", "asset HTTP %d: %s", status, source.c_str());
    ok = result == ESP_OK && status == 200 && !sink.failed && sink.total > 0 &&
         esp_http_client_is_complete_data_received(client);
    esp_http_client_cleanup(client);
  }
  file.close();
  if (!ok) {
    LOG_ERR("WR", "asset fetch failed: %s", source.c_str());
    Storage.remove(path.c_str());
  }
  return ok;
}

bool parseTarSize(const uint8_t* field, size_t length, uint64_t& value) {
  value = 0;
  if (length == 0) return false;
  if (field[0] & 0x80) {
    value = field[0] & 0x7F;
    for (size_t i = 1; i < length; ++i) value = (value << 8) | field[i];
    return true;
  }
  size_t i = 0;
  while (i < length && (field[i] == ' ' || field[i] == '\0')) ++i;
  if (i == length) return true;
  bool any = false;
  for (; i < length && field[i] >= '0' && field[i] <= '7'; ++i) {
    value = (value << 3) + static_cast<uint64_t>(field[i] - '0');
    any = true;
  }
  while (i < length && (field[i] == ' ' || field[i] == '\0')) ++i;
  return any && i == length;
}

std::string tarEntryName(const uint8_t* header) {
  char name[101] = {};
  memcpy(name, header, 100);
  std::string result(name);
  if (memcmp(header + 257, "ustar", 5) == 0) {
    char prefix[156] = {};
    memcpy(prefix, header + 345, 155);
    if (prefix[0]) result = std::string(prefix) + "/" + result;
  }
  return result;
}

void addAssetKey(std::vector<ChapterAsset>& assets, const std::string& entryName, const std::string& href,
                 const uint16_t order) {
  const auto base = pathBasename(entryName);
  if (base.empty()) return;
  const auto append = [&assets, &href, order](const std::string& key) {
    if (key.empty()) return;
    for (const auto& asset : assets) {
      if (asset.key == key) return;
    }
    assets.push_back({key, href, order, false});
  };
  append(base);
  append(pathStem(base));
}

ChapterAsset* findAsset(std::vector<ChapterAsset>& assets, const std::string& source) {
  const auto base = pathBasename(source);
  if (base.empty()) return nullptr;
  for (auto& asset : assets) {
    if (asset.key == base) return &asset;
  }
  const auto stem = pathStem(base);
  if (stem != base) {
    for (auto& asset : assets) {
      if (asset.key == stem) return &asset;
    }
  }
  return nullptr;
}

void markAssetOrderUsed(std::vector<ChapterAsset>& assets, const uint16_t order) {
  for (auto& asset : assets) {
    if (asset.order == order) asset.used = true;
  }
}

// WeRead's reader markup and its chapter `tar` archive use different CDN id
// schemes for the same artwork (the reader points at 5XgAMY... while the tar
// stores 50GAIR...), so the basename match above usually misses. The archive
// lists the chapter's images in document order, which is the only stable
// correspondence; take the first unused entry when names cannot decide.
const std::string* takeNextAsset(std::vector<ChapterAsset>& assets) {
  ChapterAsset* next = nullptr;
  for (auto& asset : assets) {
    if (asset.used) continue;
    if (next == nullptr || asset.order < next->order) next = &asset;
  }
  if (next == nullptr) return nullptr;
  const uint16_t order = next->order;
  markAssetOrderUsed(assets, order);
  return &next->href;
}

bool extractTarImages(const std::string& archivePath, const std::string& outPrefix, const size_t chapterIndex,
                      std::vector<WeReadEpubImage>& images, std::vector<ChapterAsset>& assets,
                      const std::atomic<bool>& cancelled) {
  HalFile archive;
  if (!Storage.openFileForRead("WR", archivePath, archive)) return false;
  auto chunk = makeUniqueNoThrow<uint8_t[]>(kArchiveChunkBytes);
  if (!chunk) return false;

  uint8_t header[512];
  size_t entryIndex = 0;
  size_t imageIndex = 0;
  bool ok = true;
  while (!cancelled) {
    const int got = archive.read(header, sizeof(header));
    if (got == 0) break;
    if (got != static_cast<int>(sizeof(header))) {
      ok = false;
      break;
    }
    bool allZero = true;
    for (size_t i = 0; i < sizeof(header); ++i) {
      if (header[i] != 0) {
        allZero = false;
        break;
      }
    }
    if (allZero) break;

    uint64_t size = 0;
    if (!parseTarSize(header + 124, 12, size)) {
      LOG_ERR("WR", "chapter %u: bad tar size at entry %u", static_cast<unsigned>(chapterIndex),
              static_cast<unsigned>(entryIndex));
      ok = false;
      break;
    }
    const char type = static_cast<char>(header[156]);
    const bool regular = type == '0' || type == '\0';
    const auto name = tarEntryName(header);

    if (size > kMaxImageBytes) {
      if (!archive.seekCur(static_cast<int64_t>(size))) {
        ok = false;
        break;
      }
      const uint64_t padding = (512 - (size % 512)) % 512;
      if (padding && !archive.seekCur(static_cast<int64_t>(padding))) {
        ok = false;
        break;
      }
      ++entryIndex;
      continue;
    }

    const size_t firstLen = static_cast<size_t>(std::min<uint64_t>(size, 16));
    uint8_t head[16] = {};
    if (firstLen > 0 && archive.read(head, firstLen) != static_cast<int>(firstLen)) {
      ok = false;
      break;
    }
    const char* extension = nullptr;
    const char* mediaType = nullptr;
    const bool image = regular && firstLen > 0 && imageIndex < kMaxChapterImages &&
                       detectImageMagic(head, firstLen, extension, mediaType);
    if (image) {
      const auto href = "asset-" + std::to_string(chapterIndex) + "-" + std::to_string(imageIndex) + extension;
      const auto assetPath = outPrefix + "-" + std::to_string(entryIndex) + extension;
      HalFile output;
      if (!Storage.openFileForWrite("WR", assetPath, output)) {
        ok = false;
        break;
      }
      bool entryOk = output.write(head, firstLen) == firstLen;
      size_t written = entryOk ? firstLen : 0;
      uint64_t remaining = size - firstLen;
      while (entryOk && remaining > 0) {
        if (cancelled) {
          entryOk = false;
          break;
        }
        const size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, kArchiveChunkBytes));
        const int read = archive.read(chunk.get(), want);
        if (read <= 0 || output.write(chunk.get(), static_cast<size_t>(read)) != static_cast<size_t>(read)) {
          entryOk = false;
          break;
        }
        remaining -= static_cast<size_t>(read);
        written += static_cast<size_t>(read);
      }
      output.close();
      if (entryOk && written == size) {
        images.push_back({href, assetPath, mediaType, false});
        addAssetKey(assets, name, href, static_cast<uint16_t>(imageIndex));
        ++imageIndex;
      } else {
        Storage.remove(assetPath.c_str());
        if (!cancelled) ok = false;
        break;
      }
    } else {
      const uint64_t remaining = size - firstLen;
      if (remaining > 0 && !archive.seekCur(static_cast<int64_t>(remaining))) {
        ok = false;
        break;
      }
    }

    const uint64_t padding = (512 - (size % 512)) % 512;
    if (padding && !archive.seekCur(static_cast<int64_t>(padding))) {
      ok = false;
      break;
    }
    ++entryIndex;
    vTaskDelay(1);
  }
  return ok && !cancelled;
}

// Print adapter that streams a ZIP entry straight to SD and keeps the first
// bytes for magic-byte detection. readFileToStream() only needs write(); using
// it avoids allocating a whole image just to inspect its header.
class AssetFileWriter : public Print {
 public:
  ~AssetFileWriter() override { close(); }

  bool open(const std::string& path) {
    if (file_.isOpen()) file_.close();
    return Storage.openFileForWrite("WR", path, file_);
  }
  bool close() {
    if (file_.isOpen()) file_.close();
    return !failed_;
  }
  size_t write(uint8_t value) override { return write(&value, 1); }
  size_t write(const uint8_t* data, size_t size) override {
    if (!file_.isOpen() || failed_) return 0;
    if (headLen_ < sizeof(head_)) {
      const size_t copy = std::min(size, sizeof(head_) - headLen_);
      memcpy(head_ + headLen_, data, copy);
      headLen_ += copy;
    }
    const size_t written = file_.write(data, size);
    if (written != size) {
      failed_ = true;
      return written;
    }
    total_ += written;
    return written;
  }

  const uint8_t* head() const { return head_; }
  size_t headLen() const { return headLen_; }
  size_t total() const { return total_; }
  bool failed() const { return failed_; }

 private:
  HalFile file_;
  uint8_t head_[16] = {};
  size_t headLen_ = 0;
  size_t total_ = 0;
  bool failed_ = false;
};

bool extractZipImages(const std::string& archivePath, const std::string& outPrefix, const size_t chapterIndex,
                      std::vector<WeReadEpubImage>& images, std::vector<ChapterAsset>& assets,
                      const std::atomic<bool>& cancelled) {
  std::vector<std::string> paths;
  paths.reserve(kMaxChapterImages);
  {
    ZipFile zip(archivePath);
    if (!zip.enumerateFilePaths([&paths](std::string_view path) {
          if (path.empty() || path.back() == '/') return;
          if (paths.size() < kMaxArchiveEntries) paths.emplace_back(path.data(), path.size());
        })) {
      return false;
    }
  }

  size_t imageIndex = 0;
  for (size_t index = 0; index < paths.size(); ++index) {
    if (cancelled) return false;
    if (imageIndex >= kMaxChapterImages) break;
    const auto temporary = outPrefix + "-zip-" + std::to_string(index) + ".part";
    AssetFileWriter writer;
    if (!writer.open(temporary)) return false;
    ZipFile zip(archivePath);
    const bool streamed = zip.readFileToStream(paths[index].c_str(), writer, kArchiveChunkBytes, &cancelled);
    writer.close();
    const char* extension = nullptr;
    const char* mediaType = nullptr;
    if (streamed && !writer.failed() && writer.total() > 0 &&
        detectImageMagic(writer.head(), writer.headLen(), extension, mediaType)) {
      const auto href = "asset-" + std::to_string(chapterIndex) + "-" + std::to_string(imageIndex) + extension;
      const auto assetPath = outPrefix + "-" + std::to_string(index) + extension;
      if (!Storage.rename(temporary.c_str(), assetPath.c_str())) {
        Storage.remove(temporary.c_str());
        return false;
      }
      images.push_back({href, assetPath, mediaType, false});
      addAssetKey(assets, paths[index], href, static_cast<uint16_t>(imageIndex));
      ++imageIndex;
    } else {
      Storage.remove(temporary.c_str());
    }
    vTaskDelay(1);
  }
  return true;
}

enum class ArchiveKind : uint8_t { Tar, Zip, Gzip, Unknown };

ArchiveKind detectArchiveKind(const std::string& path) {
  HalFile file;
  if (!Storage.openFileForRead("WR", path, file)) return ArchiveKind::Unknown;
  uint8_t signature[4] = {};
  const int got = file.read(signature, sizeof(signature));
  if (got <= 0) return ArchiveKind::Unknown;
  if (got >= 2 && signature[0] == 0x1F && signature[1] == 0x8B) return ArchiveKind::Gzip;
  if (got >= 2 && signature[0] == 'P' && signature[1] == 'K') return ArchiveKind::Zip;
  return ArchiveKind::Tar;
}

bool downloadChapterAssets(const WeReadEpubChapter& chapter, const size_t chapterIndex, const std::string& outPath,
                           const std::string& cookie, const char* referer, std::vector<WeReadEpubImage>& images,
                           std::vector<ChapterAsset>& assets, const std::atomic<bool>& cancelled) {
  assets.clear();
  if (chapter.imageArchive.empty() || cancelled) return false;
  const auto archivePath = outPath + ".chapter-" + std::to_string(chapterIndex) + ".assets.part";
  Storage.remove(archivePath.c_str());
  const auto url = resolveAssetUrl(chapter.imageArchive);
  LOG_INF("WR", "chapter %u: downloading image archive", static_cast<unsigned>(chapterIndex));
  if (!fetchAsset(url, archivePath, cookie, referer, kMaxArchiveBytes)) {
    Storage.remove(archivePath.c_str());
    return false;
  }

  const auto outPrefix = outPath + ".chapter-" + std::to_string(chapterIndex);
  const size_t imageStart = images.size();
  const auto kind = detectArchiveKind(archivePath);
  bool ok = false;
  if (kind == ArchiveKind::Zip) {
    ok = extractZipImages(archivePath, outPrefix, chapterIndex, images, assets, cancelled);
  } else if (kind == ArchiveKind::Gzip) {
    LOG_ERR("WR", "chapter %u: gzip resource archive is unsupported", static_cast<unsigned>(chapterIndex));
  } else if (kind == ArchiveKind::Tar) {
    ok = extractTarImages(archivePath, outPrefix, chapterIndex, images, assets, cancelled);
  } else {
    LOG_ERR("WR", "chapter %u: unreadable resource archive", static_cast<unsigned>(chapterIndex));
  }
  Storage.remove(archivePath.c_str());

  if (!ok) {
    for (size_t index = imageStart; index < images.size(); ++index) {
      Storage.remove(images[index].path.c_str());
    }
    images.resize(imageStart);
    assets.clear();
  }
  LOG_INF("WR", "chapter %u: %u images from archive", static_cast<unsigned>(chapterIndex),
          static_cast<unsigned>(images.size() - imageStart));
  return ok;
}

}  // namespace

const char* resultName(Result result) {
  switch (result) {
    case Result::Ok:
      return "ok";
    case Result::NoWifi:
      return "no-wifi";
    case Result::NoSession:
      return "no-session";
    case Result::SessionExpired:
      return "session-expired";
    case Result::Network:
      return "network";
    case Result::Server:
      return "server";
    case Result::Json:
      return "json";
    case Result::NoData:
      return "no-data";
    case Result::Cancelled:
      return "cancelled";
    case Result::Clock:
      return "clock";
    case Result::Memory:
      return "memory";
  }
  return "unknown";
}

bool Client::loadSession() {
  Preferences prefs;
  if (!prefs.begin("weread", true)) return false;
  const String value = prefs.getString("session", "");
  prefs.end();
  if (!validCookie(value.c_str(), value.length())) return false;
  session_.assign(value.c_str(), value.length());
  return true;
}

std::string Client::account() const {
  const auto separator = session_.find(';');
  return separator == std::string::npos ? session_ : session_.substr(0, separator);
}

void Client::clearSession() {
  session_.clear();
  Preferences prefs;
  if (prefs.begin("weread", false)) {
    prefs.remove("session");
    prefs.end();
  }
  Storage.remove(SHELF_PATH);
  Storage.remove(ACCOUNT_PATH);
}

bool Client::saveSession(const std::string& cookie) {
  if (!validCookie(cookie.c_str(), cookie.size())) return false;
  session_ = cookie;
  Preferences prefs;
  if (!prefs.begin("weread", false)) {
    LOG_ERR("WR", "could not open NVS namespace");
    return false;
  }
  prefs.putString("session", cookie.c_str());
  prefs.end();
  return true;
}

Result Client::prepareNetwork() const {
  if (WiFi.status() != WL_CONNECTED) return Result::NoWifi;
  NetBootstrap::ensureTlsAllocator();
  if (static_cast<uint64_t>(time(nullptr)) < kMinValidEpoch && !NetBootstrap::ensureSystemTime()) {
    return Result::Clock;
  }
  return Result::Ok;
}

Result Client::loginQr(std::string& qrUrl, std::string& uid) {
  qrUrl.clear();
  uid.clear();
  if (const auto ready = prepareNetwork(); ready != Result::Ok) return ready;
  Connection connection;
  JsonDocument json;
  if (!request(connection, "qr", "/api/auth/getLoginUid", {}, &json, nullptr, nullptr, nullptr)) {
    return Result::Network;
  }
  uid = json["uid"] | "";
  if (!safeId(uid, 127)) {
    LOG_ERR("WR", "QR response missing a usable uid");
    return Result::Json;
  }
  qrUrl = std::string(kOrigin) + "/web/confirm?uid=" + uid;
  return Result::Ok;
}

LoginStatus Client::waitForLogin(const std::string& uid, const std::atomic<bool>& cancelled, uint32_t timeoutMs) {
  if (prepareNetwork() != Result::Ok) return LoginStatus::Failed;
  Connection connection;
  const uint32_t started = millis();
  while (!cancelled && static_cast<uint32_t>(millis() - started) < timeoutMs) {
    vTaskDelay(pdMS_TO_TICKS(400));
    if (cancelled) return LoginStatus::Cancelled;

    JsonDocument json;
    bool timedOut = false;
    if (!request(connection, "login poll", "/api/auth/getLoginInfo?uid=" + uid + "&otp=", {}, &json, nullptr, nullptr,
                 nullptr, {}, kDefaultReferer, true, &timedOut)) {
      if (cancelled) return LoginStatus::Cancelled;
      if (timedOut) continue;
      return LoginStatus::Failed;
    }

    const auto succeed = json["succeed"];
    const bool confirmed = succeed.as<bool>() || succeed.as<int>() == 1 || succeed == "1" || succeed == "true";
    if (!confirmed) {
      const char* code = json["logicCode"] | "";
      if (*code && strcmp(code, "LOGIN_TIMEOUT") != 0) {
        LOG_ERR("WR", "login rejected: %s", code);
        return LoginStatus::Failed;
      }
      continue;
    }

    auto vid = json["webLoginVid"].as<std::string>();
    if (vid.empty()) vid = json["vid"].as<std::string>();
    if (vid.empty()) vid = json["userVid"].as<std::string>();
    if (vid.empty()) vid = json["user_vid"].as<std::string>();
    const auto token = json["accessToken"].as<std::string>();
    if (!safeId(vid, 127) || token.empty() || token.size() > 512 || token.find_first_of(";\r\n") != std::string::npos) {
      LOG_ERR("WR", "login confirmation missing a usable session");
      return LoginStatus::Failed;
    }
    if (!saveSession("wr_vid=" + vid + "; wr_skey=" + token)) {
      LOG_ERR("WR", "session could not be persisted; keeping it in RAM");
    }
    return LoginStatus::Confirmed;
  }
  return cancelled ? LoginStatus::Cancelled : LoginStatus::Failed;
}

Result Client::fetchShelf(std::vector<Book>& out) {
  if (const auto ready = prepareNetwork(); ready != Result::Ok) return ready;
  if (!hasSession() && !loadSession()) return Result::NoSession;

  Connection connection;
  JsonDocument json;
  std::string body;
  if (!request(connection, "shelf", "/web/shelf/sync", session_, &json, &body, nullptr, nullptr)) {
    return Result::Network;
  }
  const int error = json["errcode"] | (json["errCode"] | 0);
  if (error == -2012) {
    clearSession();
    return Result::SessionExpired;
  }
  if (error != 0) {
    LOG_ERR("WR", "shelf rejected: errcode=%d", error);
    return Result::Server;
  }
  if (!parseShelf(json, out)) {
    LOG_ERR("WR", "shelf response without books (%u bytes)", static_cast<unsigned>(body.size()));
    return Result::Json;
  }
  saveShelfCache(body);
  return Result::Ok;
}

Result Client::search(const std::string& keyword, std::vector<SearchResult>& out) {
  out.clear();
  // The on-screen keyboard leaves stray spaces when a key is mistimed; a
  // trailing space makes the server return no hits at all.
  const size_t begin = keyword.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return Result::NoData;
  const size_t end = keyword.find_last_not_of(" \t\r\n");
  const std::string query = keyword.substr(begin, end - begin + 1);
  if (query.size() > 64) return Result::NoData;
  if (const auto ready = prepareNetwork(); ready != Result::Ok) return ready;

  char escaped[256] = {};
  if (!WeReadProtocol::urlEncode(query.c_str(), escaped, sizeof(escaped))) return Result::NoData;

  Connection connection;
  JsonDocument json;
  std::string body;
  // Public endpoint: the Cookie only personalises ranking, so a device whose
  // session has lapsed can still browse the store while the shelf call needs
  // credentials.
  const std::string path = std::string("/web/search/global?keyword=") + escaped + "&scope=10&count=20";
  if (!request(connection, "search", path, session_, &json, &body, nullptr, nullptr)) return Result::Network;

  const auto books = json["books"].as<JsonArrayConst>();
  if (books.isNull()) {
    LOG_ERR("WR", "search response without books (%u bytes)", static_cast<unsigned>(body.size()));
    return Result::Json;
  }
  out.reserve(std::min<size_t>(books.size(), 20));
  for (const auto item : books) {
    const auto info = item["bookInfo"].as<JsonObjectConst>();
    if (info.isNull()) continue;
    const char* title = info["title"] | "";
    auto id = info["bookId"].as<std::string>();
    if (!*title || !safeId(id)) continue;

    SearchResult entry;
    entry.id = std::move(id);
    entry.title = title;
    if (entry.title.size() > 160) {
      const int safe = utf8SafeTruncateBuffer(entry.title.c_str(), 160);
      entry.title.resize(static_cast<size_t>(safe));
    }
    entry.author = info["author"].as<std::string>();
    if (entry.author.size() > 64) {
      const int safe = utf8SafeTruncateBuffer(entry.author.c_str(), 64);
      entry.author.resize(static_cast<size_t>(safe));
    }
    entry.intro = info["intro"].as<std::string>();
    if (entry.intro.size() > 240) {
      const int safe = utf8SafeTruncateBuffer(entry.intro.c_str(), 240);
      entry.intro.resize(static_cast<size_t>(safe));
    }
    if (const auto rating = info["newRating"]; rating.is<int>() && rating.as<int>() > 0) {
      const int value = std::min(rating.as<int>(), 1000);
      entry.rating = static_cast<uint16_t>(value);
      entry.hasRating = true;
    }
    const auto soldout = info["soldout"];
    entry.soldout = (soldout.is<int>() && soldout.as<int>() != 0) ||
                    (soldout.is<const char*>() && strcmp(soldout.as<const char*>(), "1") == 0);
    if (!info["price"].isNull()) entry.price = info["price"].as<float>();
    const long payType = info["payType"] | 0L;
    entry.member = (payType & 2L) != 0;
    out.push_back(std::move(entry));
  }
  return Result::Ok;
}

Result Client::loadCachedShelf(std::vector<Book>& out) {
  if (!hasSession() && !loadSession()) return Result::NoSession;
  if (readTextFile(ACCOUNT_PATH, 128) != account()) return Result::NoData;
  const auto body = readTextFile(SHELF_PATH);
  if (body.empty()) return Result::NoData;
  JsonDocument json;
  if (deserializeJson(json, body)) return Result::NoData;
  if (!parseShelf(json, out)) return Result::NoData;
  return Result::Ok;
}

void Client::saveShelfCache(const std::string& body) const {
  if (body.empty() || body.size() > kMaxBodyBytes) return;
  if (!Storage.ensureDirectoryExists(DIRECTORY)) return;
  if (!writeTextFile(SHELF_PATH, body)) LOG_ERR("WR", "could not cache shelf");
  if (!writeTextFile(ACCOUNT_PATH, account())) LOG_ERR("WR", "could not cache shelf account");
}

std::string Client::bookPath(const Book& book) {
  return std::string(DIRECTORY) + "/" + sanitizeTitle(book.title) + " [" + book.id + "].epub";
}

bool Client::isDownloaded(const Book& book) const {
  const auto path = bookPath(book);
  if (!Storage.exists(path.c_str())) return false;
  // Downloads made before the image fix have no marker: treat them as stale so
  // opening the book rebuilds it from the HTML rendition (which keeps images).
  // v8 also rebuilds v7 downloads: those were assembled while the per-chapter
  // resource archive was ignored, so every illustration was a placeholder.
  const auto marker = path + ".v8";
  if (!Storage.exists(marker.c_str())) return false;
  ZipFile zip(path);
  size_t containerSize = 0;
  const bool valid = zip.getInflatedFileSize("META-INF/container.xml", &containerSize) && containerSize > 0;
  zip.close();
  return valid;
}

Result Client::downloadBook(const Book& book, const std::atomic<bool>& cancelled, std::atomic<int>& progress,
                            std::string& outPath) {
  outPath = bookPath(book);
  progress.store(0);
  if (!safeId(book.id)) return Result::NoData;
  if (const auto ready = prepareNetwork(); ready != Result::Ok) return ready;
  if (!hasSession() && !loadSession()) return Result::NoSession;
  if (!Storage.ensureDirectoryExists(DIRECTORY)) return Result::Server;
  if (isDownloaded(book)) {
    progress.store(100);
    return Result::Ok;
  }
  if (Storage.exists(outPath.c_str())) Storage.remove(outPath.c_str());
  Storage.remove((outPath + ".v2").c_str());
  Storage.remove((outPath + ".v3").c_str());
  Storage.remove((outPath + ".v7").c_str());
  Storage.remove((outPath + ".v8").c_str());

  Connection connection;
  JsonDocument toc;
  const std::string tocPost = "{\"bookIds\":[\"" + book.id + "\"]}";
  if (!request(connection, "chapters", "/web/book/chapterInfos", session_, &toc, nullptr, nullptr, nullptr, tocPost)) {
    return Result::Network;
  }
  const int tocError = toc["errcode"] | (toc["errCode"] | 0);
  if (tocError == -2012) {
    clearSession();
    return Result::SessionExpired;
  }
  if (tocError != 0) return Result::Server;
  const auto chapters = findChapters(toc.as<JsonVariantConst>());
  if (chapters.isNull() || chapters.size() == 0) return Result::NoData;

  std::vector<WeReadEpubChapter> files;
  files.reserve(chapters.size());
  std::vector<WeReadEpubImage> images;
  std::vector<std::string> localizedChapters;
  std::vector<std::string> originalChapters;
  char token[128] = {};
  bool wholeBookProbed = false;
  bool wholeBookSaved = false;

  struct ChapterBuffers {
    char book[128] = {};
    char chapter[128] = {};
    char stamp[128] = {};
    char escaped[384] = {};
    char signature[32] = {};
    char query[1024] = {};
    char post[1536] = {};
  };
  auto buffers = makeUniqueNoThrow<ChapterBuffers>();
  if (!buffers) return Result::Memory;

  bool failed = false;
  for (const JsonVariantConst chapter : chapters) {
    if (cancelled) return Result::Cancelled;
    const auto uid = chapter["chapterUid"].as<std::string>();
    if (!safeId(uid)) {
      LOG_ERR("WR", "invalid chapter id at %u", static_cast<unsigned>(files.size() + 1));
      return Result::Server;
    }
    // v2: v1 caches hold the plain-text rendition, which has no <img> tags.
    // Bumping the suffix makes an existing download fetch the HTML rendition
    // instead of silently reusing an image-less chapter. v8 additionally
    // rebuilds v7 caches, whose illustrations were already replaced with the
    // "[Image unavailable]" placeholder.
    const auto cachePath = std::string(DIRECTORY) + "/." + book.id + "." + uid + ".xhtml.v8.cache";
    const auto legacyCachePath = std::string(DIRECTORY) + "/." + book.id + "." + uid + ".xhtml.cache";
    const auto legacyV2CachePath = std::string(DIRECTORY) + "/." + book.id + "." + uid + ".xhtml.v2.cache";
    const auto legacyV3CachePath = std::string(DIRECTORY) + "/." + book.id + "." + uid + ".xhtml.v3.cache";
    const auto legacyV4CachePath = std::string(DIRECTORY) + "/." + book.id + "." + uid + ".xhtml.v4.cache";
    const auto legacyV7CachePath = std::string(DIRECTORY) + "/." + book.id + "." + uid + ".xhtml.v7.cache";
    if (Storage.exists(cachePath.c_str())) {
      files.push_back({chapter["title"] | "", cachePath, uid, chapter["tar"] | ""});
      progress.store(static_cast<int>(100 * files.size() / chapters.size()));
      continue;
    }

    bool formatted = false;
    std::string decoded;
    bool chapterOk = false;
    for (int attempt = 0; attempt < 2 && !chapterOk; ++attempt) {
      if (cancelled) return Result::Cancelled;
      if (attempt != 0) token[0] = '\0';
      decoded.clear();

      if (!WeReadProtocol::encodeId(book.id.c_str(), md5Hex, buffers->book, sizeof(buffers->book)) ||
          !WeReadProtocol::encodeId(uid.c_str(), md5Hex, buffers->chapter, sizeof(buffers->chapter))) {
        return Result::Server;
      }
      const std::string readerPath = std::string("/web/reader/") + buffers->book + "k" + buffers->chapter;
      const std::string referer = std::string(kOrigin) + readerPath;

      if (!token[0]) {
        WeReadProtocol::PsvtsExtractor extractor(token, sizeof(token));
        if (!request(connection, "reader token", readerPath, session_, nullptr, nullptr, nullptr, &extractor, {},
                     referer.c_str())) {
          continue;
        }
      }
      if (!WeReadProtocol::urlEncode(token, buffers->escaped, sizeof(buffers->escaped))) continue;
      const auto now = static_cast<unsigned>(time(nullptr));
      if (now < kMinValidEpoch ||
          !WeReadProtocol::encodeId(std::to_string(now).c_str(), md5Hex, buffers->stamp, sizeof(buffers->stamp))) {
        return Result::Clock;
      }
      const unsigned random = millis() % 10000;
      snprintf(buffers->query, sizeof(buffers->query), "b=%s&c=%s&ct=%u&pc=%s&prevChapter=false&ps=%s&r=%u&sc=1&st=0",
               buffers->book, buffers->chapter, now, buffers->stamp, buffers->escaped, random * random);
      if (!WeReadProtocol::signQuery(buffers->query, buffers->signature, sizeof(buffers->signature))) continue;
      snprintf(buffers->post, sizeof(buffers->post),
               "{\"b\":\"%s\",\"c\":\"%s\",\"ct\":%u,\"pc\":\"%s\",\"ps\":\"%s\",\"prevChapter\":\"false\","
               "\"r\":%u,\"sc\":1,\"st\":0,\"s\":\"%s\"}",
               buffers->book, buffers->chapter, now, buffers->stamp, token, random * random, buffers->signature);

      // The server's whole-book EPUB ships the XHTML with remote
      // res.weread.qq.com image URLs already replaced by "[Image unavailable]",
      // so saving it verbatim can never show illustrations. Build the book from
      // the decoded chapter shards instead, which keep the <img> tags that the
      // localization pass below replaces with bundled files.
      constexpr bool kUseWholeBookEpub = false;
      if (kUseWholeBookEpub && !wholeBookProbed) {
        wholeBookProbed = true;
        const auto probePath = outPath + ".whole.part";
        HalFile output;
        if (Storage.openFileForWrite("WR", probePath, output)) {
          const bool received = request(connection, "whole epub", "/web/book/chapter/e_0", session_, nullptr, nullptr,
                                        &output, nullptr, buffers->post, referer.c_str());
          output.close();
          if (received && !cancelled) {
            ZipFile zip(probePath);
            size_t containerSize = 0;
            const bool valid = zip.getInflatedFileSize("META-INF/container.xml", &containerSize) && containerSize > 0;
            zip.close();
            if (valid && !Storage.exists(outPath.c_str()) && Storage.rename(probePath.c_str(), outPath.c_str())) {
              wholeBookSaved = true;
              chapterOk = true;
              break;
            }
          }
        }
        Storage.remove(probePath.c_str());
      }

      const auto fetchShards = [&](std::initializer_list<const char*> endpoints) -> bool {
        std::string combined;
        for (const char* endpoint : endpoints) {
          if (cancelled) return false;
          std::string fragment;
          if (!request(connection, "chapter text", endpoint, session_, nullptr, &fragment, nullptr, nullptr,
                       buffers->post, referer.c_str()) ||
              fragment.size() <= 33) {
            return false;
          }
          char md5[33] = {};
          if (!md5Hex(reinterpret_cast<const uint8_t*>(fragment.data() + 32), fragment.size() - 32, md5) ||
              !WeReadProtocol::matchesMd5(fragment.data(), 32, md5, 32)) {
            LOG_ERR("WR", "chapter shard integrity check failed");
            return false;
          }
          combined.append(fragment, combined.empty() ? 33 : 32, std::string::npos);
        }
        return decodeChapter(combined, decoded) && !decoded.empty();
      };

      // The plain-text shards (t_*) drop illustrations; the HTML rendition
      // (e_*) keeps the <img> tags, which is what the EPUB needs. Prefer e_*
      // and only fall back to the text shards when the HTML one is absent or
      // arrives without any markup (an EPUB-zip response decodes to garbage and
      // fails the shard integrity check first).
      formatted = fetchShards({"/web/book/chapter/e_0", "/web/book/chapter/e_1", "/web/book/chapter/e_3"});
      if (formatted && decoded.find('<') == std::string::npos) formatted = false;
      if (!formatted) {
        if (cancelled) return Result::Cancelled;
        decoded.clear();
        formatted = fetchShards({"/web/book/chapter/t_0", "/web/book/chapter/t_1"});
      }
      chapterOk = formatted || !decoded.empty();
    }

    if (wholeBookSaved) break;
    if (!chapterOk) {
      LOG_ERR("WR", "chapter %u failed after retry", static_cast<unsigned>(files.size() + 1));
      failed = true;
      break;
    }

    std::string xhtml;
    bool fullDocument = false;
    if (formatted) {
      // e_* shards are complete XHTML documents; keep them whole instead of
      // nesting an <html> inside another <body> (which also keeps the image
      // references in their original element).
      const size_t htmlStart = decoded.find("<html");
      const size_t htmlEnd = decoded.rfind("</html>");
      if (htmlStart != std::string::npos && htmlEnd != std::string::npos && htmlEnd > htmlStart) {
        xhtml.assign(decoded, htmlStart, htmlEnd - htmlStart + 7);
        fullDocument = true;
      }
    }
    if (!fullDocument) {
      xhtml =
          R"(<?xml version="1.0" encoding="UTF-8"?><html xmlns="http://www.w3.org/1999/xhtml"><head><title>Chapter</title></head><body><p>)";
      xhtml.reserve(decoded.size() + 256);
    }
    if (fullDocument) {
      // already a document
    } else if (formatted) {
      xhtml += "</p>" + decoded + "<p>";
    } else {
      for (const char ch : decoded) {
        switch (ch) {
          case '&':
            xhtml += "&amp;";
            break;
          case '<':
            xhtml += "&lt;";
            break;
          case '>':
            xhtml += "&gt;";
            break;
          case '\n':
            xhtml += "</p><p>";
            break;
          default:
            if (static_cast<unsigned char>(ch) >= 32) xhtml += ch;
            break;
        }
      }
    }
    if (!fullDocument) xhtml += "</p></body></html>";

    const auto temporary = cachePath + ".part";
    if (!writeTextFile(temporary, xhtml) || !Storage.rename(temporary.c_str(), cachePath.c_str())) {
      Storage.remove(temporary.c_str());
      LOG_ERR("WR", "chapter write failed at %u", static_cast<unsigned>(files.size() + 1));
      failed = true;
      break;
    }
    files.push_back({chapter["title"] | "", cachePath, uid, chapter["tar"] | ""});
    Storage.remove(legacyCachePath.c_str());
    Storage.remove(legacyV2CachePath.c_str());
    Storage.remove(legacyV3CachePath.c_str());
    Storage.remove(legacyV4CachePath.c_str());
    Storage.remove(legacyV7CachePath.c_str());
    progress.store(static_cast<int>(100 * files.size() / chapters.size()));
  }

  if (wholeBookSaved) {
    for (const auto& file : files) Storage.remove(file.path.c_str());
    writeTextFile(outPath + ".v8", "v8");
    progress.store(100);
    return Result::Ok;
  }
  if (failed || cancelled) {
    for (const auto& localized : localizedChapters) Storage.remove(localized.c_str());
    for (const auto& image : images) Storage.remove(image.path.c_str());
    return cancelled ? Result::Cancelled : Result::Network;
  }

  // Cover and inline images. A cover is optional: a shelf title is still
  // readable without one, so failures never abort the download.
  JsonDocument details;
  if (request(connection, "book info", "/web/book/info?bookId=" + book.id, session_, &details, nullptr, nullptr,
              nullptr)) {
    JsonVariantConst info = details["bookInfo"];
    if (info.isNull()) info = details.as<JsonVariantConst>();
    const char* coverSource = info["cover"] | (details["cover"] | "");
    if (coverSource[0]) {
      const auto sourcePath = outPath + ".cover.part";
      std::string type;
      if (!cancelled && fetchImage(coverSource, sourcePath, type, session_)) {
        images.push_back({"image-0" + std::string(type == "image/png" ? ".png" : ".jpg"), sourcePath, type, true});
      } else {
        Storage.remove(sourcePath.c_str());
      }
    }
  }

  const auto addImage = [&](const std::string& source, const std::string& stem, const char* referer) -> std::string {
    const auto sourcePath = outPath + "." + stem + ".part";
    std::string type;
    if (cancelled || !fetchImage(source, sourcePath, type, session_, referer)) return {};
    const auto name = stem + (type == "image/png" ? ".png" : ".jpg");
    images.push_back({name, sourcePath, type, false});
    return name;
  };

  for (size_t chapterIndex = 0; chapterIndex < files.size(); ++chapterIndex) {
    if (cancelled) break;
    auto& chapter = files[chapterIndex];
    auto xhtml = readTextFile(chapter.path);
    if (xhtml.empty()) continue;
    if (findIgnoreCase(xhtml, "<img") == std::string::npos && findIgnoreCase(xhtml, "<image") == std::string::npos) {
      continue;
    }
    // Cached chapters can end with a newline or whitespace after </html>; the
    // old exact-suffix test skipped those chapters entirely and left their
    // remote/archive src values unresolved.
    const auto referer = readerReferer(book.id, chapter.chapterUid);

    // The catalog's `tar` field points at the chapter's artwork archive. Its
    // entry names match the basename of the <img src> URL, so extracting it
    // first avoids one authenticated CDN request per image and still works
    // when res.weread.qq.com answers 4xx/5xx.
    std::vector<ChapterAsset> assets;
    if (!chapter.imageArchive.empty()) {
      if (!downloadChapterAssets(chapter, chapterIndex, outPath, session_, referer.c_str(), images, assets,
                                 cancelled)) {
        LOG_INF("WR", "chapter %u: archive unavailable, falling back to remote images",
                static_cast<unsigned>(chapterIndex));
      }
    }

    size_t position = 0;
    size_t imageIndex = 0;
    size_t tagsSeen = 0;
    size_t savedImages = 0;
    size_t archiveImages = 0;
    while (true) {
      const size_t imgPos = findIgnoreCase(xhtml, "<img", position);
      const size_t imagePos = findIgnoreCase(xhtml, "<image", position);
      const size_t tagPos = imgPos == std::string::npos     ? imagePos
                            : imagePos == std::string::npos ? imgPos
                                                            : std::min(imgPos, imagePos);
      if (tagPos == std::string::npos) break;
      const auto end = xhtml.find('>', tagPos);
      if (end == std::string::npos) break;
      const auto tag = xhtml.substr(tagPos, end - tagPos + 1);
      ++tagsSeen;
      char source[1024] = {};
      char alt[256] = {};
      std::string replacement = "<span>[Image unavailable]</span>";
      if (WeReadProtocol::extractImageAttributes(tag.c_str(), source, sizeof(source), alt, sizeof(alt))) {
        if (auto* mapped = findAsset(assets, source); mapped != nullptr) {
          replacement = "<img src=\"" + mapped->href + "\"/>";
          markAssetOrderUsed(assets, mapped->order);
          ++savedImages;
          ++archiveImages;
        } else if (const auto* positional = takeNextAsset(assets); positional != nullptr) {
          replacement = "<img src=\"" + *positional + "\"/>";
          ++savedImages;
          ++archiveImages;
        } else {
          const auto name = addImage(
              source, "inline-" + std::to_string(chapterIndex) + "-" + std::to_string(imageIndex++), referer.c_str());
          if (!name.empty()) {
            replacement = "<img src=\"" + name + "\"/>";
            ++savedImages;
          }
        }
      } else {
        LOG_ERR("WR", "chapter %u: no image source in: %.120s", static_cast<unsigned>(chapterIndex), tag.c_str());
      }
      xhtml.replace(tagPos, tag.size(), replacement);
      position = tagPos + replacement.size();
    }
    LOG_INF("WR", "chapter %u: %u image tags, %u saved (%u from archive)", static_cast<unsigned>(chapterIndex),
            static_cast<unsigned>(tagsSeen), static_cast<unsigned>(savedImages), static_cast<unsigned>(archiveImages));
    // SVG wrappers leave their own closing tag behind; the reader only knows
    // <img>, so drop it rather than emitting a stray </image>.
    for (size_t close = findIgnoreCase(xhtml, "</image>"); close != std::string::npos;
         close = findIgnoreCase(xhtml, "</image>")) {
      xhtml.erase(close, 8);
    }
    const auto localized = chapter.path + ".images.part";
    if (!writeTextFile(localized, xhtml)) break;
    localizedChapters.push_back(localized);
    originalChapters.push_back(chapter.path);
    chapter.path = localized;
  }

  if (cancelled) {
    for (const auto& localized : localizedChapters) Storage.remove(localized.c_str());
    for (const auto& image : images) Storage.remove(image.path.c_str());
    return Result::Cancelled;
  }

  LOG_INF("WR", "assembly: %u chapters, %u inline images", static_cast<unsigned>(files.size()),
          static_cast<unsigned>(images.size()));
  const bool written = writeWeReadEpub(outPath, book.id, book.title, files, images);
  for (const auto& image : images) Storage.remove(image.path.c_str());
  for (const auto& localized : localizedChapters) Storage.remove(localized.c_str());
  if (!written) {
    LOG_ERR("WR", "EPUB assembly failed for %s", book.id.c_str());
    return Result::Network;
  }
  for (const auto& original : originalChapters) Storage.remove(original.c_str());
  for (const auto& file : files) Storage.remove(file.path.c_str());
  if (!writeTextFile(outPath + ".v8", "v8")) {
    LOG_ERR("WR", "could not write download marker for %s", book.id.c_str());
    Storage.remove(outPath.c_str());
    return Result::Server;
  }
  progress.store(100);
  return Result::Ok;
}

bool Client::bookIdFromPath(const std::string& path, std::string& out) {
  out.clear();
  const std::string prefix = std::string(DIRECTORY) + "/";
  if (path.size() <= prefix.size() + 5 || path.compare(0, prefix.size(), prefix) != 0) return false;
  if (path.compare(path.size() - 5, 5, ".epub") != 0) return false;
  const auto base = path.substr(prefix.size(), path.size() - prefix.size() - 5);
  const auto bracket = base.rfind(" [");
  if (bracket == std::string::npos || base.back() != ']') return false;
  const auto id = base.substr(bracket + 2, base.size() - bracket - 3);
  if (!safeId(id)) return false;
  out = id;
  return true;
}

Result Client::fetchProgress(const std::string& bookId, CloudProgress& out) {
  out = {};
  if (!safeId(bookId)) return Result::NoData;
  if (const auto ready = prepareNetwork(); ready != Result::Ok) return ready;
  if (!hasSession() && !loadSession()) return Result::NoSession;

  Connection connection;
  JsonDocument json;
  const auto path = "/web/book/getProgress?bookId=" + bookId + "&_=" + std::to_string(millis());
  // Opening a book must not wait out a dead link: the local position is still
  // perfectly usable, so this request gets a short leash.
  if (!request(connection, "progress", path, session_, &json, nullptr, nullptr, nullptr, {}, kDefaultReferer, false,
               nullptr, 6000)) {
    return Result::Network;
  }
  const int error = json["errcode"] | (json["errCode"] | 0);
  if (error == -2012) {
    clearSession();
    return Result::SessionExpired;
  }
  if (error != 0) return Result::Server;

  const auto record = findProgressRecord(json.as<JsonVariantConst>(), bookId);
  if (record.isNull()) {
    LOG_DBG("WR", "getProgress: no position record");
    return Result::NoData;
  }
  char chapter[24] = {};
  if (!formatId(record["chapterUid"], chapter, sizeof(chapter))) {
    formatId(record["chapterId"], chapter, sizeof(chapter));
  }
  if (!chapter[0] || !safeId(chapter)) return Result::NoData;
  out.chapterUid = chapter;

  float percent = -1.0f;
  for (const char* key : {"progress", "readingProgress", "percent"}) {
    if (record[key].is<float>() || record[key].is<int>()) {
      percent = record[key].as<float>();
      break;
    }
  }
  if (percent >= 0.0f) {
    out.percent = static_cast<uint32_t>(std::min(100.0f, std::max(0.0f, percent)) + 0.5f);
    out.hasPercent = true;
  }

  const auto offsetValue = record["chapterOffset"].isNull() ? record["chapterPos"] : record["chapterOffset"];
  if (offsetValue.is<int>() || offsetValue.is<float>()) {
    out.chapterOffset = static_cast<uint32_t>(std::max(0.0f, offsetValue.as<float>()));
    out.hasChapterOffset = true;
  }

  // A word offset is the position WeRead's own clients resume from. Resolve it
  // against the chapter's word count so the reader can jump to the page instead
  // of ignoring the record when the account exposes no whole-book percentage.
  if (out.hasChapterOffset) {
    JsonDocument toc;
    if (request(connection, "progress chapters", "/web/book/chapterInfos", session_, &toc, nullptr, nullptr, nullptr,
                "{\"bookIds\":[\"" + bookId + "\"]}")) {
      for (const auto entry : findChapters(toc.as<JsonVariantConst>())) {
        char entryUid[24] = {};
        if (!formatId(entry["chapterUid"], entryUid, sizeof(entryUid)) || out.chapterUid != entryUid) continue;
        const auto words = entry["wordCount"].as<uint32_t>();
        if (words > 0) {
          out.chapterFraction = std::min(1.0f, static_cast<float>(out.chapterOffset) / static_cast<float>(words));
          out.hasChapterFraction = true;
        }
        break;
      }
    }
  }

  if (!out.hasChapterFraction && !out.hasPercent) return Result::NoData;
  return Result::Ok;
}

bool Client::hasPendingProgress(const std::string& bookId) {
  if (!safeId(bookId)) return false;
  if (!hasSession() && !loadSession()) return false;
  const auto body = readTextFile(PROGRESS_PATH);
  if (body.empty()) return false;
  JsonDocument json;
  if (deserializeJson(json, body)) return false;
  if ((json["account"] | "") != account()) return false;
  return !json["books"][bookId].isNull();
}

bool Client::queueProgress(const std::string& bookId, const std::string& chapterUid, const float chapterFraction,
                           const uint32_t bookPercent) {
  if (!safeId(bookId) || !safeId(chapterUid)) return false;
  if (!hasSession() && !loadSession()) return false;

  JsonDocument json;
  const auto body = readTextFile(PROGRESS_PATH);
  if (!body.empty()) deserializeJson(json, body);
  // Positions recorded under a different account are not ours to upload.
  if ((json["account"] | "") != account()) json.clear();
  json["account"] = account();
  auto entry = json["books"][bookId];
  entry["chapter"] = chapterUid;
  entry["fraction"] = std::min(1.0f, std::max(0.0f, chapterFraction));
  entry["percent"] = std::min<uint32_t>(100U, bookPercent);

  std::string out;
  serializeJson(json, out);
  if (!Storage.ensureDirectoryExists(DIRECTORY)) return false;
  return writeTextFile(PROGRESS_PATH, out);
}

Result Client::uploadProgress(const std::string& bookId, const std::string& chapterUid, const float chapterFraction,
                              const uint32_t bookPercent) {
  if (!safeId(bookId) || !safeId(chapterUid)) return Result::NoData;
  if (!hasSession() && !loadSession()) return Result::NoSession;
  const float fraction = std::min(1.0f, std::max(0.0f, chapterFraction));

  Connection connection;
  JsonDocument toc;
  if (!request(connection, "progress chapters", "/web/book/chapterInfos", session_, &toc, nullptr, nullptr, nullptr,
               "{\"bookIds\":[\"" + bookId + "\"]}")) {
    return Result::Network;
  }
  const int tocError = toc["errcode"] | (toc["errCode"] | 0);
  if (tocError == -2012) {
    clearSession();
    return Result::SessionExpired;
  }
  if (tocError != 0) return Result::Server;
  const auto chapters = findChapters(toc.as<JsonVariantConst>());
  if (chapters.isNull() || chapters.size() == 0) return Result::NoData;

  uint32_t offset = 0;
  int chapterIndex = 0;
  bool matched = false;
  int ordinal = 0;
  for (const auto chapter : chapters) {
    ++ordinal;
    char entryUid[24] = {};
    if (!formatId(chapter["chapterUid"], entryUid, sizeof(entryUid)) || chapterUid != entryUid) continue;
    chapterIndex = chapter["chapterIdx"] | ordinal;
    const auto words = chapter["wordCount"].as<uint32_t>();
    offset = static_cast<uint32_t>(fraction * static_cast<float>(words));
    matched = true;
    break;
  }
  if (!matched) return Result::NoData;

  char book[128] = {};
  char chapter[128] = {};
  char stamp[128] = {};
  char escaped[384] = {};
  char signature[32] = {};
  char token[128] = {};
  const auto now = static_cast<unsigned>(time(nullptr));
  if (now < kMinValidEpoch) return Result::Clock;
  if (!WeReadProtocol::encodeId(bookId.c_str(), md5Hex, book, sizeof(book)) ||
      !WeReadProtocol::encodeId(chapterUid.c_str(), md5Hex, chapter, sizeof(chapter)) ||
      !WeReadProtocol::encodeId(std::to_string(now).c_str(), md5Hex, stamp, sizeof(stamp))) {
    return Result::Server;
  }

  const std::string readerPath = std::string("/web/reader/") + book + "k" + chapter;
  const std::string referer = std::string(kOrigin) + readerPath;
  WeReadProtocol::PsvtsExtractor extractor(token, sizeof(token));
  if (!request(connection, "progress reader", readerPath, session_, nullptr, nullptr, nullptr, &extractor, {},
               referer.c_str()) ||
      !WeReadProtocol::urlEncode(token, escaped, sizeof(escaped))) {
    return Result::Network;
  }

  const unsigned percent = std::min<uint32_t>(100U, bookPercent);
  // Report 0 is the read itself; report 1 adds the app signature WeRead uses
  // to accept the position as an external client update.
  for (const bool report : {false, true}) {
    const unsigned random = millis() % 1000;
    const uint64_t timestamp = static_cast<uint64_t>(now) * 1000 + random;
    std::string query = "appId=wbOnePage&b=" + std::string(book) + "&c=" + chapter +
                        "&ci=" + std::to_string(chapterIndex) + "&co=" + std::to_string(offset) +
                        "&ct=" + std::to_string(now) + "&pc=" + stamp + "&pr=" + std::to_string(percent) +
                        "&ps=" + escaped;
    char hash[65] = {};
    if (report) {
      const std::string source = std::to_string(timestamp) + std::to_string(random) + "3c5c8717f3daf09iop3423zafeqoi";
      unsigned char digest[32] = {};
      if (mbedtls_sha256(reinterpret_cast<const unsigned char*>(source.data()), source.size(), digest, 0) != 0) {
        return Result::Server;
      }
      for (size_t i = 0; i < sizeof(digest); ++i) snprintf(hash + i * 2, 3, "%02x", digest[i]);
      query += "&rn=" + std::to_string(random) + "&sg=" + hash + "&sm=&ts=" + std::to_string(timestamp);
    } else {
      query += "&sm=";
    }
    if (!WeReadProtocol::signQuery(query.c_str(), signature, sizeof(signature))) return Result::Server;

    JsonDocument payload;
    payload["appId"] = "wbOnePage";
    payload["b"] = book;
    payload["c"] = chapter;
    payload["ci"] = chapterIndex;
    payload["co"] = offset;
    payload["ct"] = now;
    payload["pc"] = stamp;
    payload["pr"] = percent;
    payload["ps"] = token;
    payload["sm"] = "";
    payload["s"] = signature;
    if (report) {
      payload["rn"] = random;
      payload["sg"] = hash;
      payload["ts"] = timestamp;
    }
    std::string body;
    serializeJson(payload, body);

    // A 200 with an empty body is a normal acknowledgement for this endpoint.
    std::string response;
    if (!request(connection, "upload progress", "/web/book/read", session_, nullptr, &response, nullptr, nullptr, body,
                 referer.c_str())) {
      return Result::Network;
    }
    if (!response.empty()) {
      JsonDocument reply;
      if (deserializeJson(reply, response)) return Result::Json;
      const int error = reply["errcode"] | (reply["errCode"] | 0);
      if (error == -2012) {
        clearSession();
        return Result::SessionExpired;
      }
      if (error != 0) return Result::Server;
      const bool accepted = reply["succeed"].as<bool>() || reply["succ"].as<bool>() || !reply["synckey"].isNull();
      if (!accepted) return Result::Server;
    }
  }
  LOG_INF("WR", "progress uploaded: %s chapter %s", bookId.c_str(), chapterUid.c_str());
  return Result::Ok;
}

Result Client::flushProgressQueue() {
  if (const auto ready = prepareNetwork(); ready != Result::Ok) return ready;
  if (!hasSession() && !loadSession()) return Result::NoSession;
  const auto body = readTextFile(PROGRESS_PATH);
  if (body.empty()) return Result::Ok;
  JsonDocument json;
  if (deserializeJson(json, body)) return Result::Json;
  if ((json["account"] | "") != account()) return Result::NoData;
  JsonObject books = json["books"].as<JsonObject>();
  if (books.isNull() || books.size() == 0) return Result::Ok;

  std::vector<std::string> uploaded;
  uploaded.reserve(books.size());
  bool failed = false;
  for (JsonPair item : books) {
    const std::string id = item.key().c_str();
    const auto entry = item.value();
    const auto result = uploadProgress(id, entry["chapter"] | "", entry["fraction"] | 0.0f, entry["percent"] | 0U);
    if (result == Result::Ok) {
      uploaded.push_back(id);
    } else if (result == Result::SessionExpired) {
      return result;
    } else {
      LOG_ERR("WR", "progress upload failed (%s) for %s", resultName(result), id.c_str());
      failed = true;
    }
  }
  for (const auto& id : uploaded) books.remove(id.c_str());
  if (!uploaded.empty()) {
    std::string out;
    serializeJson(json, out);
    if (!writeTextFile(PROGRESS_PATH, out)) LOG_ERR("WR", "could not update the progress queue");
  }
  return failed ? Result::Network : Result::Ok;
}

}  // namespace WeRead
