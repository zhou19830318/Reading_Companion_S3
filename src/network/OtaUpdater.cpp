#include "OtaUpdater.h"

// clang-format off
// HttpDownloader.h/FirmwareFlasher.h pull Arduino/SdFat, whose macros collide
// with lwip's ip4_addr.h unless seen before the ESP networking headers. Pin
// this order; clang-format would otherwise sort the local headers last.
#include "FirmwareFlasher.h"
#include "HttpDownloader.h"
#include <CloudConfig.h>
#include <FirmwareManifestParser.h>
#include <HalStorage.h>
#include <Logging.h>
#include <esp_wifi.h>
// clang-format on

#include <cstdio>
#include <cstring>
#include <string>

namespace {
// OTA firmware is mirrored on the relay server and fetched from
// <relay>/firmware/manifest.json. GitHub's REST API is capped at 60 requests
// per hour per shared IP (403 once exhausted), and github.com release assets
// are unreachable from many domestic networks. When no relay URL is configured
// on the device, fall back to the project's public relay mirror.
constexpr char defaultManifestUrl[] = "http://118.25.20.250:8080/firmware/manifest.json";
#if defined(ONEPAGE_C61)
constexpr char s3AssetPrefix[] = "onepage-s3-firmware-";
constexpr char boardAssetPrefix[] = "onepage-c61-firmware-";
#endif
constexpr char otaTempPath[] = "/.crosspoint/ota_firmware.bin";
constexpr char otaTempDir[] = "/.crosspoint";

std::string stripLeadingV(const char* version) {
  if (version == nullptr) return {};
  while (*version == 'v' || *version == 'V') ++version;
  return std::string(version);
}

bool parseSemver(const char* version, int& major, int& minor, int& patch) {
  major = 0;
  minor = 0;
  patch = 0;
  const std::string normalized = stripLeadingV(version);
  return std::sscanf(normalized.c_str(), "%d.%d.%d", &major, &minor, &patch) == 3;
}

std::string firmwareManifestUrl() {
  const char* relay = CLOUD_CFG.relayUrl;
  if (relay == nullptr || relay[0] == '\0') return defaultManifestUrl;
  std::string base(relay);
  if (base.rfind("ws://", 0) == 0) {
    base.replace(0, 5, "http://");
  } else if (base.rfind("wss://", 0) == 0) {
    base.replace(0, 6, "https://");
  } else if (base.rfind("http://", 0) != 0 && base.rfind("https://", 0) != 0) {
    return defaultManifestUrl;
  }
  const size_t schemeEnd = base.find("://");
  if (schemeEnd == std::string::npos) return defaultManifestUrl;
  const size_t hostEnd = base.find('/', schemeEnd + 3);
  if (hostEnd != std::string::npos) base.resize(hostEnd);
  if (base.empty() || base.size() <= schemeEnd + 3) return defaultManifestUrl;
  return base + "/firmware/manifest.json";
}

std::string selectBoardAssetUrl(const std::string& manifestPath) {
#if defined(ONEPAGE_C61)
  const size_t pos = manifestPath.find(s3AssetPrefix);
  if (pos != std::string::npos) {
    return manifestPath.substr(0, pos) + boardAssetPrefix + manifestPath.substr(pos + strlen(s3AssetPrefix));
  }
#endif
  return manifestPath;
}

std::string resolveAssetUrl(const std::string& manifestUrl, const std::string& assetPath) {
  if (assetPath.rfind("http://", 0) == 0 || assetPath.rfind("https://", 0) == 0) return assetPath;
  if (!assetPath.empty() && assetPath[0] == '/') {
    const size_t schemeEnd = manifestUrl.find("://");
    if (schemeEnd != std::string::npos) {
      const size_t hostEnd = manifestUrl.find('/', schemeEnd + 3);
      const std::string origin = manifestUrl.substr(0, hostEnd);
      return origin + assetPath;
    }
  }
  return assetPath;
}
}  // namespace

OtaUpdater::OtaUpdaterError OtaUpdater::checkForUpdate() {
  LOG_DBG("OTA", "Checking for update (current: %s)", CROSSPOINT_VERSION);

  // Stream the manifest straight into the parser as it arrives.
  // Buffering the whole body in a std::string would add a growing allocation
  // on top of the TLS session's heap during the fetch; with -fno-exceptions an
  // OOM there aborts. fetchUrl handles the verified-https GET, redirects, and
  // User-Agent (see HttpDownloader).
  const std::string manifestUrl = firmwareManifestUrl();
  LOG_DBG("OTA", "Fetching manifest from %s", manifestUrl.c_str());
  FirmwareManifestParser manifestParser;
  const bool ok = HttpDownloader::fetchUrl(manifestUrl, [&manifestParser](const uint8_t* data, size_t len) {
    manifestParser.feed(reinterpret_cast<const char*>(data), len);
    return true;
  });
  if (!ok) {
    LOG_ERR("OTA", "Release manifest fetch failed");
    return HTTP_ERROR;
  }

  LOG_DBG("OTA", "Manifest results: version=%s firmware=%s", manifestParser.foundVersion() ? "yes" : "no",
          manifestParser.foundFirmware() ? "yes" : "no");

  if (!manifestParser.foundVersion()) {
    LOG_ERR("OTA", "No version in release manifest");
    return JSON_PARSE_ERROR;
  }

  if (!manifestParser.foundFirmware()) {
    LOG_ERR("OTA", "No firmware path in release manifest");
    return NO_UPDATE;
  }

  const std::string rawVersion = stripLeadingV(manifestParser.getVersion());
  if (rawVersion.empty()) {
    LOG_ERR("OTA", "Empty version in release manifest");
    return JSON_PARSE_ERROR;
  }
  latestVersion = "v" + rawVersion;
  otaUrl = resolveAssetUrl(manifestUrl, selectBoardAssetUrl(manifestParser.getFirmwareUrl()));
  otaSize = 0;
  totalSize = 0;
  updateAvailable = true;

  LOG_DBG("OTA", "Found update: tag=%s", latestVersion.c_str());
  LOG_DBG("OTA", "Firmware URL: %s", otaUrl.c_str());
  return OK;
}

bool OtaUpdater::isUpdateNewer() const {
  if (!updateAvailable || latestVersion.empty()) {
    return false;
  }

  int currentMajor = 0, currentMinor = 0, currentPatch = 0;
  int latestMajor = 0, latestMinor = 0, latestPatch = 0;
  if (!parseSemver(CROSSPOINT_VERSION, currentMajor, currentMinor, currentPatch) ||
      !parseSemver(latestVersion.c_str(), latestMajor, latestMinor, latestPatch)) {
    return false;
  }

  if (latestMajor != currentMajor) return latestMajor > currentMajor;
  if (latestMinor != currentMinor) return latestMinor > currentMinor;
  if (latestPatch != currentPatch) return latestPatch > currentPatch;

  // If we reach here, it means all segments are equal. On an RC build the
  // matching stable release is newer.
  if (strstr(CROSSPOINT_VERSION, "-rc") != nullptr) {
    return true;
  }

  return false;
}

const std::string& OtaUpdater::getLatestVersion() const { return latestVersion; }

OtaUpdater::OtaUpdaterError OtaUpdater::installUpdate(ProgressCallback onProgress, void* ctx) {
  if (!isUpdateNewer()) {
    return UPDATE_OLDER_ERROR;
  }
  if (otaUrl.empty()) {
    return HTTP_ERROR;
  }

  // Download the release image to SD first, then flash the app slice through
  // the raw partition writer. esp_https_ota validates the image with the
  // running IDF's esp_image_verify, which rejects OnePage's patched images,
  // so both OTA and SD updates share firmware_flash (raw write + otadata).
  if (!Storage.ensureDirectoryExists(otaTempDir)) {
    LOG_ERR("OTA", "cannot create %s", otaTempDir);
    return OOM_ERROR;
  }
  Storage.remove(otaTempPath);

  processedSize = 0;
  totalSize = otaSize;
  int lastReportedPct = -1;
  auto downloadProgress = [this, &lastReportedPct, onProgress, ctx](size_t downloaded, size_t total) {
    processedSize = downloaded;
    if (total > 0) totalSize = total;
    if (onProgress && totalSize > 0) {
      const int pct = static_cast<int>(static_cast<uint64_t>(processedSize) * 100 / totalSize);
      if (pct != lastReportedPct) {
        lastReportedPct = pct;
        onProgress(ctx);
      }
    }
  };

  /* For better timing and connectivity, we disable power saving for WiFi */
  esp_wifi_set_ps(WIFI_PS_NONE);
  const auto downloadRes = HttpDownloader::downloadToFile(otaUrl, otaTempPath, downloadProgress);
  if (downloadRes != HttpDownloader::OK) {
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    Storage.remove(otaTempPath);
    LOG_ERR("OTA", "Download failed: %d", static_cast<int>(downloadRes));
    return downloadRes == HttpDownloader::HTTP_ERROR || downloadRes == HttpDownloader::ABORTED ? HTTP_ERROR
                                                                                               : INTERNAL_UPDATE_ERROR;
  }

  // Verify the downloaded file length before touching flash.
  {
    HalFile file;
    if (!Storage.openFileForRead("OTA", otaTempPath, file) || !file) {
      esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
      Storage.remove(otaTempPath);
      LOG_ERR("OTA", "Downloaded file open failed");
      return INTERNAL_UPDATE_ERROR;
    }
    const size_t downloadedSize = file.fileSize();
    file.close();
    if (otaSize > 0 && downloadedSize != otaSize) {
      esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
      Storage.remove(otaTempPath);
      LOG_ERR("OTA", "Downloaded size mismatch: got=%u expected=%zu", static_cast<unsigned>(downloadedSize), otaSize);
      return HTTP_ERROR;
    }
  }

  struct FlashProgressCtx {
    OtaUpdater* self;
    ProgressCallback cb;
    void* ctx;
    int lastPct;
  };
  FlashProgressCtx flashCtx{this, onProgress, ctx, -1};
  auto flashCb = +[](size_t written, size_t total, void* raw) {
    auto* c = static_cast<FlashProgressCtx*>(raw);
    c->self->processedSize = written;
    if (total > 0) c->self->totalSize = total;
    if (c->cb && c->self->totalSize > 0) {
      const int pct = static_cast<int>(static_cast<uint64_t>(written) * 100 / c->self->totalSize);
      if (pct != c->lastPct) {
        c->lastPct = pct;
        c->cb(c->ctx);
      }
    }
  };

  const auto flashRes = firmware_flash::flashFromSdPath(otaTempPath, flashCb, &flashCtx);
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  Storage.remove(otaTempPath);
  if (flashRes != firmware_flash::Result::OK) {
    LOG_ERR("OTA", "Flash failed: %s", firmware_flash::resultName(flashRes));
    return INTERNAL_UPDATE_ERROR;
  }

  LOG_INF("OTA", "Update completed");
  return OK;
}
