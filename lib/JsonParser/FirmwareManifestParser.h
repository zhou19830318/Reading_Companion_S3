#pragma once

#include <cstddef>
#include <cstdint>

#include "StreamingJsonParser.h"

// Parses the release manifest.json published by .github/workflows/release.yml
// (the same file the web flasher reads):
//   { "name": "OnePage", "version": "1.19.5",
//     "builds": [{ "parts": [{ "path": "https://github.com/.../onepage-s3-firmware-v1.19.5.bin" }] }] }
// The device uses releases/latest/download/manifest.json instead of the GitHub
// REST API because unauthenticated API requests are limited to 60/hour per
// shared IP and return 403 once exhausted.
class FirmwareManifestParser {
 public:
  FirmwareManifestParser();

  FirmwareManifestParser(const FirmwareManifestParser&) = delete;
  FirmwareManifestParser& operator=(const FirmwareManifestParser&) = delete;

  void reset();
  void feed(const char* data, size_t len);

  bool foundVersion() const { return versionFound; }
  bool foundFirmware() const { return firmwareFound; }
  const char* getVersion() const { return version; }
  const char* getFirmwareUrl() const { return firmwareUrl; }

 private:
  enum class LastKey : uint8_t {
    NONE,
    VERSION,
    PATH,
  };

  static void sOnKey(void* ctx, const char* key, size_t len);
  static void sOnString(void* ctx, const char* value, size_t len);
  static void sOnNumber(void* ctx, const char* value, size_t len);
  static void sOnBool(void* ctx, bool value);
  static void sOnNull(void* ctx);
  static void sOnObjectStart(void* ctx);
  static void sOnObjectEnd(void* ctx);
  static void sOnArrayStart(void* ctx);
  static void sOnArrayEnd(void* ctx);

  StreamingJsonParser parser;
  LastKey lastKey;
  uint8_t depth;

  char version[32];
  char firmwareUrl[512];
  bool versionFound;
  bool firmwareFound;
};
