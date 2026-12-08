#include "RadioBrowser.h"

#if defined(ONEPAGE_S3)

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>
#include <NetBootstrap.h>
#include <Serialization.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "HttpDownloader.h"

namespace Radio {
namespace {

// Mirror rotation: the directory has no single authoritative host and individual
// mirrors do go down. Trying them in order costs one failed TLS attempt at worst
// and needs no health check.
constexpr const char* kMirrors[] = {
    "de1.api.radio-browser.info", "de2.api.radio-browser.info", "nl1.api.radio-browser.info",
    "nl2.api.radio-browser.info", "at1.api.radio-browser.info", "fr1.api.radio-browser.info",
};

// 64 KB is far above a 24-station body; anything bigger means a captive portal or
// an error page and is dropped instead of parsed.
constexpr size_t kMaxBodyBytes = 64 * 1024;

constexpr char kCacheDir[] = "/.crosspoint";
// v2 stores only stations that passed the on-device probe, so a cache hit can
// skip the scan. v1 held the raw directory list and is discarded on upgrade.
constexpr uint8_t kCacheVersion = 2;
constexpr char kFavoritesPath[] = "/.crosspoint/radio_favs.bin";
constexpr uint8_t kFavoritesVersion = 1;
// Redirect chains are rare (url_resolved is normally final) and each hop costs
// another handshake; three is plenty to reach the real stream.
constexpr int kMaxProbeRedirects = 3;

// "/.crosspoint/radio_CN.bin" or ".../radio_world.bin". The region comes from our
// own query, never from the directory response, so it is safe in a path.
void cachePath(char* out, size_t size, const char* countryCode) {
  const bool hasCountry = countryCode != nullptr && countryCode[0] != '\0';
  snprintf(out, size, "%s/radio_%s.bin", kCacheDir, hasCountry ? countryCode : "world");
}

// Percent-encode a UTF-8 keyword for the query string. A Chinese keyword grows
// to 3x its bytes, which is why the URL is built in a std::string.
void appendEncoded(std::string& out, const char* text) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p != '\0'; ++p) {
    const unsigned char c = *p;
    const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
                            c == '_' || c == '.' || c == '~';
    if (unreserved) {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0x0F];
    }
  }
}

std::string buildUrl(const char* host, int max, const char* countryCode, const char* query) {
  const bool hasCountry = countryCode != nullptr && countryCode[0] != '\0';
  std::string url;
  url.reserve(256);
  char head[192];
  snprintf(head, sizeof(head),
           "https://%s/json/stations/search?codec=MP3&hidebroken=true&lastcheckok=1&hls=0&bitrateMax=192"
           "&order=clickcount&reverse=true&limit=%d",
           host, max);
  url = head;
  if (hasCountry) {
    url += "&countrycode=";
    url += countryCode;
  }
  if (query != nullptr && query[0] != '\0') {
    // A name filter matches substrings, so "97.4" finds FM 97.4 and "中国" finds
    // every station whose title carries it.
    url += "&name=";
    appendEncoded(url, query);
  }
  return url;
}

// One cheap request that mirrors the player's openStream(): send GET, follow
// redirects, require 200 and reject an HTML error page. The body is never read,
// so this costs headers only. A single static buffer keeps the 192-byte URL out
// of the task stack; scans are sequential and owned by one activity.
char probeBuffer[sizeof(Station::url)];

bool probeStream(const char* url) {
  snprintf(probeBuffer, sizeof(probeBuffer), "%s", url);

  for (int hop = 0; hop <= kMaxProbeRedirects; ++hop) {
    esp_http_client_config_t config = {};
    config.url = probeBuffer;
    config.timeout_ms = PROBE_TIMEOUT_MS;
    config.buffer_size = 2048;
    config.buffer_size_tx = 512;
    // Same verified-TLS model as playback; plain http:// ignores the bundle.
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.keep_alive_enable = false;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
      return false;
    }
    esp_http_client_set_header(client, "User-Agent", "CrossPoint-ESP32-" CROSSPOINT_VERSION);
    esp_http_client_set_header(client, "Icy-MetaData", "0");

    if (esp_http_client_open(client, 0) != ESP_OK) {
      esp_http_client_cleanup(client);
      return false;
    }
    esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);

    if (status >= 300 && status < 400) {
      char* location = nullptr;
      const bool hasLocation =
          esp_http_client_get_header(client, "Location", &location) == ESP_OK && location != nullptr;
      if (!hasLocation || location[0] == '\0' || strlen(location) >= sizeof(probeBuffer)) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
      }
      snprintf(probeBuffer, sizeof(probeBuffer), "%s", location);
      esp_http_client_close(client);
      esp_http_client_cleanup(client);
      continue;
    }

    bool playable = status == 200;
    // A dead stream often answers 200 with a web page on the same host.
    char* contentType = nullptr;
    if (playable && esp_http_client_get_header(client, "Content-Type", &contentType) == ESP_OK &&
        contentType != nullptr && strstr(contentType, "text/html") != nullptr) {
      playable = false;
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return playable;
  }
  return false;
}

// Network half of the fetch: mirror rotation, JSON parse, no cache.
int fetchInto(Station* out, int max, const char* countryCode, const char* query) {
  std::string body;
  body.reserve(16 * 1024);
  bool fetched = false;

  for (const char* host : kMirrors) {
    const std::string url = buildUrl(host, max, countryCode, query);
    body.clear();
    if (HttpDownloader::fetchUrl(url, body) && !body.empty()) {
      fetched = true;
      LOG_INF("RADIO", "%s returned %u bytes", host, static_cast<unsigned>(body.size()));
      break;
    }
    LOG_INF("RADIO", "mirror %s failed", host);
  }

  if (!fetched) {
    return -1;
  }
  if (body.size() > kMaxBodyBytes) {
    LOG_ERR("RADIO", "body too large: %u bytes", static_cast<unsigned>(body.size()));
    return -1;
  }

  // Filter before parsing: only three fields are used, and the full records carry
  // tags, logos and stream URLs of every codec, several times this size.
  JsonDocument filter;
  filter[0]["name"] = true;
  filter[0]["url_resolved"] = true;
  filter[0]["countrycode"] = true;

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  if (err) {
    LOG_ERR("RADIO", "json parse failed: %s", err.c_str());
    return -1;
  }

  int count = 0;
  for (JsonObject entry : doc.as<JsonArray>()) {
    const char* name = entry["name"] | "";
    const char* streamUrl = entry["url_resolved"] | "";
    const char* country = entry["countrycode"] | "";
    if (name[0] == '\0' || streamUrl[0] == '\0') {
      continue;
    }
    // A truncated URL is guaranteed to 404; skip the station instead.
    if (strlen(streamUrl) >= sizeof(out[count].url)) {
      continue;
    }
    snprintf(out[count].name, sizeof(out[count].name), "%s", name);
    snprintf(out[count].url, sizeof(out[count].url), "%s", streamUrl);
    snprintf(out[count].country, sizeof(out[count].country), "%s", country);
    if (++count >= max) {
      break;
    }
  }
  LOG_INF("RADIO", "parsed %d stations", count);
  return count;
}

// Returns the cached station count, or -1 on any miss (no file, old version,
// stale, torn record). The clock gate matters: without SNTP the timestamps are
// 1970 and every cache would look fresh forever.
int loadCache(Station* out, int max, const char* countryCode) {
  if (!NetBootstrap::systemTimeValid()) {
    return -1;
  }
  char path[48];
  cachePath(path, sizeof(path), countryCode);

  HalFile file;
  if (!Storage.openFileForRead("RADIO", path, file)) {
    return -1;
  }

  uint8_t version = 0;
  uint8_t count = 0;
  uint16_t reserved = 0;
  uint32_t stamp = 0;
  serialization::readPod(file, version);
  serialization::readPod(file, count);
  serialization::readPod(file, reserved);
  serialization::readPod(file, stamp);
  if (version != kCacheVersion || count == 0 || count > max) {
    return -1;
  }

  const uint32_t now = static_cast<uint32_t>(time(nullptr));
  if (now < stamp || now - stamp > CACHE_TTL_SECONDS) {
    LOG_INF("RADIO", "cache expired (%u s old)", static_cast<unsigned>(now - stamp));
    return -1;
  }

  for (int i = 0; i < count; ++i) {
    serialization::readPod(file, out[i]);
    // A torn write leaves the tail zeroed; dropping the whole list is cheaper
    // than showing blank rows.
    if (out[i].name[0] == '\0' || out[i].url[0] == '\0' ||
        strnlen(out[i].name, sizeof(out[i].name)) == sizeof(out[i].name)) {
      LOG_ERR("RADIO", "cache record %d invalid", i);
      return -1;
    }
  }
  LOG_INF("RADIO", "cache hit: %d stations (%u s old)", count, static_cast<unsigned>(now - stamp));
  return count;
}

void storeCache(const Station* in, int count, const char* countryCode) {
  if (count <= 0 || !NetBootstrap::systemTimeValid()) {
    return;
  }
  Storage.mkdir(kCacheDir);
  char path[48];
  cachePath(path, sizeof(path), countryCode);

  HalFile file;
  if (!Storage.openFileForWrite("RADIO", path, file)) {
    LOG_ERR("RADIO", "cache write open failed: %s", path);
    return;
  }
  serialization::writePod(file, kCacheVersion);
  serialization::writePod(file, static_cast<uint8_t>(count));
  serialization::writePod(file, static_cast<uint16_t>(0));
  serialization::writePod(file, static_cast<uint32_t>(time(nullptr)));
  for (int i = 0; i < count; ++i) {
    serialization::writePod(file, in[i]);
  }
  LOG_INF("RADIO", "cached %d stations to %s", count, path);
}

// Probe each candidate in place and compact the survivors to the front. The
// callback drives a progress popup; repainting every three probes keeps the
// e-ink refresh cost well below the network cost.
int verifyStations(Station* out, int count, void (*onProgress)(int, int)) {
  if (count <= 0) {
    return count;
  }
  NetBootstrap::ensureTlsAllocator();
  if (onProgress != nullptr) {
    onProgress(0, count);
  }

  int kept = 0;
  for (int i = 0; i < count; ++i) {
    if (probeStream(out[i].url)) {
      if (kept != i) {
        out[kept] = out[i];
      }
      ++kept;
    } else {
      LOG_INF("RADIO", "filtered dead stream: %s", out[i].name);
    }
    if (onProgress != nullptr && ((i + 1) % 3 == 0 || i + 1 == count)) {
      onProgress(i + 1, count);
    }
  }
  LOG_INF("RADIO", "%d/%d stations playable", kept, count);
  return kept;
}

}  // namespace

int fetchStations(Station* out, int max, const char* countryCode, void (*onProgress)(int, int), bool ignoreCache) {
  if (out == nullptr || max <= 0) {
    return -1;
  }
  if (max > MAX_STATIONS) {
    max = MAX_STATIONS;
  }

  if (!ignoreCache) {
    const int cached = loadCache(out, max, countryCode);
    if (cached > 0) {
      return cached;
    }
  }

  const int candidates = std::min(max, MAX_SCAN_CANDIDATES);
  const int count = fetchInto(out, candidates, countryCode, nullptr);
  if (count <= 0) {
    return count;
  }
  const int playable = verifyStations(out, count, onProgress);
  if (playable > 0) {
    storeCache(out, playable, countryCode);
  }
  return playable;
}

int searchStations(Station* out, int max, const char* query, const char* countryCode, void (*onProgress)(int, int)) {
  if (out == nullptr || max <= 0 || query == nullptr || query[0] == '\0') {
    return -1;
  }
  if (max > MAX_STATIONS) {
    max = MAX_STATIONS;
  }
  const int candidates = std::min(max, MAX_SCAN_CANDIDATES);
  const int count = fetchInto(out, candidates, countryCode, query);
  if (count <= 0) {
    return count;
  }
  // Search results are keyword-specific and user-driven: caching them would only
  // fill the card with lists nobody looks at twice, so probe every time.
  return verifyStations(out, count, onProgress);
}

bool sameStation(const Station& a, const Station& b) { return strcmp(a.url, b.url) == 0; }

int loadFavorites(Station* out, int max) {
  if (out == nullptr || max <= 0) {
    return 0;
  }
  if (max > MAX_FAVORITES) {
    max = MAX_FAVORITES;
  }

  HalFile file;
  if (!Storage.openFileForRead("RADIO", kFavoritesPath, file)) {
    return 0;
  }
  uint8_t version = 0;
  uint8_t count = 0;
  serialization::readPod(file, version);
  serialization::readPod(file, count);
  if (version != kFavoritesVersion || count > max) {
    LOG_ERR("RADIO", "favorite list header invalid");
    return 0;
  }
  for (int i = 0; i < count; ++i) {
    serialization::readPod(file, out[i]);
    if (out[i].name[0] == '\0' || out[i].url[0] == '\0') {
      LOG_ERR("RADIO", "favorite %d invalid", i);
      return 0;
    }
  }
  return count;
}

bool saveFavorites(const Station* in, int count) {
  if (count < 0 || count > MAX_FAVORITES || (count > 0 && in == nullptr)) {
    return false;
  }
  Storage.mkdir(kCacheDir);
  HalFile file;
  if (!Storage.openFileForWrite("RADIO", kFavoritesPath, file)) {
    LOG_ERR("RADIO", "favorite write open failed");
    return false;
  }
  serialization::writePod(file, kFavoritesVersion);
  serialization::writePod(file, static_cast<uint8_t>(count));
  for (int i = 0; i < count; ++i) {
    serialization::writePod(file, in[i]);
  }
  LOG_INF("RADIO", "saved %d favorites", count);
  return true;
}

}  // namespace Radio

#else  // !ONEPAGE_S3

namespace Radio {
int fetchStations(Station*, int, const char*, void (*)(int, int), bool) { return -1; }
int searchStations(Station*, int, const char*, const char*, void (*)(int, int)) { return -1; }
int loadFavorites(Station*, int) { return 0; }
bool saveFavorites(const Station*, int) { return false; }
bool sameStation(const Station&, const Station&) { return false; }
}  // namespace Radio

#endif  // ONEPAGE_S3
