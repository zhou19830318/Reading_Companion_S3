#include "FirmwareManifestParser.h"

#include <cstring>

namespace {

void safeCopy(char* dst, size_t dstSize, const char* src, size_t srcLen) {
  size_t n = srcLen < dstSize - 1 ? srcLen : dstSize - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

bool isFirmwarePath(const char* value, size_t len) {
  constexpr size_t kSuffixLen = 4;  // ".bin"
  return len >= kSuffixLen && memcmp(value + len - kSuffixLen, ".bin", kSuffixLen) == 0;
}

}  // namespace

FirmwareManifestParser::FirmwareManifestParser()
    : parser(JsonCallbacks{this, sOnKey, sOnString, sOnNumber, sOnBool, sOnNull, sOnObjectStart, sOnObjectEnd,
                           sOnArrayStart, sOnArrayEnd}) {
  reset();
}

void FirmwareManifestParser::reset() {
  parser.reset();
  lastKey = LastKey::NONE;
  depth = 0;
  version[0] = '\0';
  firmwareUrl[0] = '\0';
  versionFound = false;
  firmwareFound = false;
}

void FirmwareManifestParser::feed(const char* data, size_t len) { parser.feed(data, len); }

void FirmwareManifestParser::sOnKey(void* ctx, const char* key, size_t len) {
  auto* self = static_cast<FirmwareManifestParser*>(ctx);
  if (self->depth == 1 && len == 7 && memcmp(key, "version", 7) == 0) {
    self->lastKey = LastKey::VERSION;
  } else if (len == 4 && memcmp(key, "path", 4) == 0) {
    self->lastKey = LastKey::PATH;
  } else {
    self->lastKey = LastKey::NONE;
  }
}

void FirmwareManifestParser::sOnString(void* ctx, const char* value, size_t len) {
  auto* self = static_cast<FirmwareManifestParser*>(ctx);
  if (self->lastKey == LastKey::VERSION && self->depth == 1) {
    safeCopy(self->version, sizeof(self->version), value, len);
    self->versionFound = true;
  } else if (self->lastKey == LastKey::PATH && !self->firmwareFound && isFirmwarePath(value, len)) {
    safeCopy(self->firmwareUrl, sizeof(self->firmwareUrl), value, len);
    self->firmwareFound = true;
  }
  self->lastKey = LastKey::NONE;
}

void FirmwareManifestParser::sOnNumber(void* ctx, const char* /*value*/, size_t /*len*/) {
  static_cast<FirmwareManifestParser*>(ctx)->lastKey = LastKey::NONE;
}

void FirmwareManifestParser::sOnBool(void* ctx, bool /*value*/) {
  static_cast<FirmwareManifestParser*>(ctx)->lastKey = LastKey::NONE;
}

void FirmwareManifestParser::sOnNull(void* ctx) { static_cast<FirmwareManifestParser*>(ctx)->lastKey = LastKey::NONE; }

void FirmwareManifestParser::sOnObjectStart(void* ctx) {
  auto* self = static_cast<FirmwareManifestParser*>(ctx);
  if (self->depth < 255) self->depth++;
  self->lastKey = LastKey::NONE;
}

void FirmwareManifestParser::sOnObjectEnd(void* ctx) {
  auto* self = static_cast<FirmwareManifestParser*>(ctx);
  if (self->depth > 0) self->depth--;
  self->lastKey = LastKey::NONE;
}

void FirmwareManifestParser::sOnArrayStart(void* ctx) {
  auto* self = static_cast<FirmwareManifestParser*>(ctx);
  if (self->depth < 255) self->depth++;
  self->lastKey = LastKey::NONE;
}

void FirmwareManifestParser::sOnArrayEnd(void* ctx) {
  auto* self = static_cast<FirmwareManifestParser*>(ctx);
  if (self->depth > 0) self->depth--;
  self->lastKey = LastKey::NONE;
}
