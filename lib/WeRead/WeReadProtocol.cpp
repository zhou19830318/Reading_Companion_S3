/* Adapted from the CrossMux WeRead client via the OnePage WeRead port.
MIT License

Copyright (c) 2025 Dave Allie
Copyright (c) 2026 FreeInk
Copyright (c) 2026 EEGO A4 Template Firmware contributors
Copyright (c) 2025 CrossPoint Reader organization

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/
#include "WeReadProtocol.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace WeReadProtocol {
namespace {

bool append(char* out, size_t outSize, size_t& pos, const char* value, size_t len) {
  if (pos + len >= outSize) return false;
  memcpy(out + pos, value, len);
  pos += len;
  out[pos] = '\0';
  return true;
}

bool appendChar(char* out, size_t outSize, size_t& pos, char value) { return append(out, outSize, pos, &value, 1); }

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

uint8_t base64Value(uint8_t c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '-' || c == '+') return 62;
  if (c == '_' || c == '/') return 63;
  return 0xFF;
}

size_t decimalDigits(size_t value) {
  size_t digits = 1;
  while (value >= 10) {
    value /= 10;
    ++digits;
  }
  return digits;
}

uint32_t parseDecimal(const char* value, size_t len) {
  uint32_t result = 0;
  for (size_t i = 0; i < len; ++i) {
    if (value[i] < '0' || value[i] > '9') return 0;
    result = result * 10 + static_cast<uint32_t>(value[i] - '0');
  }
  return result;
}

bool normalizeHttpsUrl(const char* source, char* output, size_t outputSize, const char*& path, const char*& pathEnd) {
  if (!source || !output || outputSize < 10) return false;
  size_t written = 0;
  if (source[0] == '/' && source[1] == '/') {
    static constexpr char kScheme[] = "https:";
    if (sizeof(kScheme) - 1 >= outputSize) return false;
    memcpy(output, kScheme, sizeof(kScheme) - 1);
    written = sizeof(kScheme) - 1;
  } else {
    static constexpr char kScheme[] = "https://";
    for (size_t i = 0; i < sizeof(kScheme) - 1; ++i) {
      if (!source[i] || std::tolower(static_cast<unsigned char>(source[i])) != kScheme[i]) return false;
      output[written++] = kScheme[i];
    }
    source += sizeof(kScheme) - 1;
  }

  while (*source && *source != '#') {
    if (written + 1 >= outputSize) return false;
    const unsigned char value = static_cast<unsigned char>(*source);
    if (value <= 0x20 || value == 0x7F || value == '"' || value == '\'' || value == '<' || value == '>' ||
        value == '\\') {
      return false;
    }
    if (strncmp(source, "&amp;", 5) == 0) {
      output[written++] = '&';
      source += 5;
      continue;
    }
    output[written++] = *source++;
  }
  output[written] = '\0';

  const char* host = output + 8;
  path = strchr(host, '/');
  if (!path || path == host || host[0] == '.' || path[-1] == '.') return false;
  bool previousDot = false;
  for (const char* cursor = host; cursor < path; ++cursor) {
    const unsigned char value = static_cast<unsigned char>(*cursor);
    if (!std::isalnum(value) && value != '.' && value != '-') return false;
    if (value == '.' && previousDot) return false;
    previousDot = value == '.';
  }
  pathEnd = strchr(path, '?');
  if (!pathEnd) pathEnd = output + written;
  return pathEnd > path && pathEnd[-1] != '/';
}

ImageType imageTypeFromPath(const char* path, const char* pathEnd) {
  const char* extension = pathEnd;
  while (extension > path && extension[-1] != '.') --extension;
  if (extension == path || extension[-1] != '.') return ImageType::None;
  const size_t extensionLen = static_cast<size_t>(pathEnd - extension);
  const auto extensionIs = [extension, extensionLen](const char* expected) {
    if (strlen(expected) != extensionLen) return false;
    for (size_t i = 0; i < extensionLen; ++i) {
      if (std::tolower(static_cast<unsigned char>(extension[i])) != expected[i]) return false;
    }
    return true;
  };
  if (extensionIs("jpg") || extensionIs("jpeg")) return ImageType::Jpeg;
  return extensionIs("png") ? ImageType::Png : ImageType::None;
}

}  // namespace

bool extractImageAttributes(const char* tag, char* source, size_t sourceSize, char* alt, size_t altSize) {
  if (!tag || !source || sourceSize < 2 || !alt || altSize == 0) return false;
  source[0] = '\0';
  alt[0] = '\0';
  const char* cursor = tag;
  while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
  // Callers pass the complete tag including the opening '<'; leaving it in
  // made the tag-name check below fail for every image, so every <img> became
  // the "[Image unavailable]" placeholder.
  if (*cursor == '<') ++cursor;
  if (*cursor == '/') return false;
  const char* name = cursor;
  while (std::isalnum(static_cast<unsigned char>(*cursor))) ++cursor;
  const size_t tagLen = static_cast<size_t>(cursor - name);
  const bool imgTag = tagLen == 3 && std::tolower(static_cast<unsigned char>(name[0])) == 'i' &&
                      std::tolower(static_cast<unsigned char>(name[1])) == 'm' &&
                      std::tolower(static_cast<unsigned char>(name[2])) == 'g';
  const bool imageTag = tagLen == 5 && std::tolower(static_cast<unsigned char>(name[0])) == 'i' &&
                        std::tolower(static_cast<unsigned char>(name[1])) == 'm' &&
                        std::tolower(static_cast<unsigned char>(name[2])) == 'a' &&
                        std::tolower(static_cast<unsigned char>(name[3])) == 'g' &&
                        std::tolower(static_cast<unsigned char>(name[4])) == 'e';
  if (!imgTag && !imageTag) return false;

  // data-src holds the real CDN URL; src is a transparent placeholder. The
  // attributes can appear in either order, so track data-src explicitly
  // instead of letting the last one win.
  bool haveDataSrc = false;
  while (*cursor) {
    while (std::isspace(static_cast<unsigned char>(*cursor)) || *cursor == '/') ++cursor;
    if (!*cursor) break;
    const char* attribute = cursor;
    while (*cursor && !std::isspace(static_cast<unsigned char>(*cursor)) && *cursor != '=' && *cursor != '/') {
      ++cursor;
    }
    const size_t nameLen = static_cast<size_t>(cursor - attribute);
    // WeRead's reader markup lazy-loads with data-src and wraps covers in
    // <image xlink:href="...">; the plain src-only scan dropped both and left
    // the placeholder "[Image unavailable]" in every downloaded book.
    const bool srcAttribute = nameLen == 3 && std::tolower(static_cast<unsigned char>(attribute[0])) == 's' &&
                              std::tolower(static_cast<unsigned char>(attribute[1])) == 'r' &&
                              std::tolower(static_cast<unsigned char>(attribute[2])) == 'c';
    const bool dataSrcAttribute = nameLen == 8 && std::tolower(static_cast<unsigned char>(attribute[0])) == 'd' &&
                                  std::tolower(static_cast<unsigned char>(attribute[1])) == 'a' &&
                                  std::tolower(static_cast<unsigned char>(attribute[2])) == 't' &&
                                  std::tolower(static_cast<unsigned char>(attribute[3])) == 'a' &&
                                  attribute[4] == '-' &&
                                  std::tolower(static_cast<unsigned char>(attribute[5])) == 's' &&
                                  std::tolower(static_cast<unsigned char>(attribute[6])) == 'r' &&
                                  std::tolower(static_cast<unsigned char>(attribute[7])) == 'c';
    const bool hrefAttribute = (nameLen == 4 && std::tolower(static_cast<unsigned char>(attribute[0])) == 'h' &&
                                std::tolower(static_cast<unsigned char>(attribute[1])) == 'r' &&
                                std::tolower(static_cast<unsigned char>(attribute[2])) == 'e' &&
                                std::tolower(static_cast<unsigned char>(attribute[3])) == 'f') ||
                               (nameLen == 10 && std::tolower(static_cast<unsigned char>(attribute[0])) == 'x' &&
                                std::tolower(static_cast<unsigned char>(attribute[1])) == 'l' &&
                                std::tolower(static_cast<unsigned char>(attribute[2])) == 'i' &&
                                std::tolower(static_cast<unsigned char>(attribute[3])) == 'n' &&
                                std::tolower(static_cast<unsigned char>(attribute[4])) == 'k' && attribute[5] == ':' &&
                                std::tolower(static_cast<unsigned char>(attribute[6])) == 'h' &&
                                std::tolower(static_cast<unsigned char>(attribute[7])) == 'r' &&
                                std::tolower(static_cast<unsigned char>(attribute[8])) == 'e' &&
                                std::tolower(static_cast<unsigned char>(attribute[9])) == 'f');
    const bool sourceAttribute = srcAttribute || dataSrcAttribute || hrefAttribute;
    const bool altAttribute = nameLen == 3 && std::tolower(static_cast<unsigned char>(attribute[0])) == 'a' &&
                              std::tolower(static_cast<unsigned char>(attribute[1])) == 'l' &&
                              std::tolower(static_cast<unsigned char>(attribute[2])) == 't';
    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
    if (*cursor != '=') {
      while (*cursor && !std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
      continue;
    }
    ++cursor;
    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
    if (*cursor != '"' && *cursor != '\'') {
      if (sourceAttribute || altAttribute) return false;
      while (*cursor && !std::isspace(static_cast<unsigned char>(*cursor)) && *cursor != '/') ++cursor;
      continue;
    }
    const char quote = *cursor++;
    const char* value = cursor;
    while (*cursor && *cursor != quote) ++cursor;
    if (*cursor != quote) return false;
    const size_t valueLen = static_cast<size_t>(cursor - value);
    ++cursor;

    if (sourceAttribute) {
      if (dataSrcAttribute) {
        if (valueLen >= sourceSize) return false;
        if (valueLen > 0) {
          memcpy(source, value, valueLen);
          source[valueLen] = '\0';
          haveDataSrc = true;
        }
      } else if (!haveDataSrc) {
        if (valueLen >= sourceSize) return false;
        memcpy(source, value, valueLen);
        source[valueLen] = '\0';
      }
    } else if (altAttribute) {
      if (valueLen >= altSize) {
        alt[0] = '\0';
        continue;
      }
      memcpy(alt, value, valueLen);
      alt[valueLen] = '\0';
    }
  }
  return source[0] != '\0';
}

ImageType normalizeImageUrl(const char* source, char* output, const size_t outputSize) {
  const char* path = nullptr;
  const char* pathEnd = nullptr;
  if (!normalizeHttpsUrl(source, output, outputSize, path, pathEnd)) return ImageType::None;
  return imageTypeFromPath(path, pathEnd);
}

ImageType normalizeCoverImageUrl(const char* source, char* output, const size_t outputSize) {
  const char* path = nullptr;
  const char* pathEnd = nullptr;
  if (!normalizeHttpsUrl(source, output, outputSize, path, pathEnd)) return ImageType::None;
  const ImageType type = imageTypeFromPath(path, pathEnd);
  if (type != ImageType::None) return type;
  const char* filename = pathEnd;
  while (filename > path && filename[-1] != '/') --filename;
  return filename < pathEnd && memchr(filename, '.', static_cast<size_t>(pathEnd - filename)) == nullptr
             ? ImageType::Detect
             : ImageType::None;
}

bool normalizeAssetUrl(const char* source, char* output, const size_t outputSize) {
  const char* path = nullptr;
  const char* pathEnd = nullptr;
  return normalizeHttpsUrl(source, output, outputSize, path, pathEnd);
}

bool PsvtsExtractor::reset() {
  keyOffset_ = 0;
  valueLength_ = 0;
  state_ = State::SearchKey;
  if (!out_ || outSize_ < 2 || !key_ || keyLength_ == 0) return false;
  out_[0] = '\0';
  return true;
}

void PsvtsExtractor::resumeSearch(const uint8_t value) {
  state_ = State::SearchKey;
  keyOffset_ = value == '"' ? 1 : 0;
}

bool PsvtsExtractor::feed(const uint8_t* data, const size_t len) {
  if ((!data && len != 0) || !out_ || outSize_ < 2 || !key_ || keyLength_ == 0) return false;
  for (size_t i = 0; i < len; ++i) {
    const uint8_t value = data[i];
    switch (state_) {
      case State::SearchKey:
        if (keyOffset_ == 0) {
          if (value == '"') keyOffset_ = 1;
        } else {
          const size_t keyIndex = keyOffset_ - 1;
          const uint8_t expected =
              keyIndex < keyLength_ ? static_cast<uint8_t>(key_[keyIndex]) : static_cast<uint8_t>('"');
          if (value == expected) {
            ++keyOffset_;
            if (keyOffset_ == keyLength_ + 2) state_ = State::ExpectColon;
          } else {
            resumeSearch(value);
          }
        }
        break;
      case State::ExpectColon:
        if (std::isspace(value)) break;
        if (value == ':') {
          state_ = State::ExpectQuote;
        } else {
          resumeSearch(value);
        }
        break;
      case State::ExpectQuote:
        if (std::isspace(value)) break;
        if (value == '"') {
          valueLength_ = 0;
          state_ = State::ReadValue;
        } else {
          resumeSearch(value);
        }
        break;
      case State::ReadValue:
        if (value == '"') {
          if (valueLength_ == 0) {
            state_ = State::Invalid;
          } else {
            out_[valueLength_] = '\0';
            state_ = State::Complete;
          }
        } else if ((std::isalnum(value) || value == '-' || value == '_') && valueLength_ + 1 < outSize_) {
          out_[valueLength_++] = static_cast<char>(value);
        } else {
          out_[0] = '\0';
          state_ = State::Invalid;
        }
        break;
      case State::Complete:
      case State::Invalid:
        break;
    }
  }
  return true;
}

bool encodeId(const char* value, Md5Function md5, char* out, size_t outSize) {
  if (!value || !value[0] || !md5 || !out || outSize < 24) return false;

  const size_t valueLen = strlen(value);
  char firstHash[33] = {};
  if (!md5(reinterpret_cast<const uint8_t*>(value), valueLen, firstHash)) return false;

  size_t pos = 0;
  out[0] = '\0';
  if (!append(out, outSize, pos, firstHash, 3)) return false;

  bool numeric = true;
  for (size_t i = 0; i < valueLen; ++i) {
    if (value[i] < '0' || value[i] > '9') {
      numeric = false;
      break;
    }
  }
  if (!appendChar(out, outSize, pos, numeric ? '3' : '4') || !appendChar(out, outSize, pos, '2') ||
      !append(out, outSize, pos, firstHash + 30, 2)) {
    return false;
  }

  if (numeric) {
    for (size_t offset = 0; offset < valueLen; offset += 9) {
      if (offset != 0 && !appendChar(out, outSize, pos, 'g')) return false;
      const size_t count = std::min<size_t>(9, valueLen - offset);
      uint32_t number = 0;
      for (size_t i = 0; i < count; ++i) number = number * 10 + static_cast<uint32_t>(value[offset + i] - '0');
      char chunk[16];
      const int chunkLen = snprintf(chunk, sizeof(chunk), "%x", static_cast<unsigned>(number));
      char lengthHex[3];
      snprintf(lengthHex, sizeof(lengthHex), "%02x", chunkLen);
      if (!append(out, outSize, pos, lengthHex, 2) ||
          !append(out, outSize, pos, chunk, static_cast<size_t>(chunkLen))) {
        return false;
      }
    }
  } else {
    char encoded[260];
    size_t encodedLen = 0;
    encoded[0] = '\0';
    for (size_t i = 0; i < valueLen; ++i) {
      char byteHex[3];
      const int count = snprintf(byteHex, sizeof(byteHex), "%x", static_cast<unsigned char>(value[i]));
      if (!append(encoded, sizeof(encoded), encodedLen, byteHex, static_cast<size_t>(count))) return false;
    }
    char lengthHex[3];
    snprintf(lengthHex, sizeof(lengthHex), "%02x", static_cast<unsigned>(encodedLen));
    if (!append(out, outSize, pos, lengthHex, 2) || !append(out, outSize, pos, encoded, encodedLen)) return false;
  }

  while (pos < 20) {
    const size_t count = std::min<size_t>(20 - pos, 32);
    if (!append(out, outSize, pos, firstHash, count)) return false;
  }

  char finalHash[33] = {};
  if (!md5(reinterpret_cast<const uint8_t*>(out), pos, finalHash)) return false;
  return append(out, outSize, pos, finalHash, 3);
}

bool matchesMd5(const char* expected, const size_t expectedLen, const char* actual, const size_t actualLen) {
  if (!expected || !actual || expectedLen != 32 || actualLen != 32) return false;
  for (size_t i = 0; i < 32; ++i) {
    const int expectedNibble = hexValue(expected[i]);
    if (expectedNibble < 0 || expectedNibble != hexValue(actual[i])) return false;
  }
  return true;
}

bool signQuery(const char* query, char* out, size_t outSize) {
  if (!query || !out || outSize < 9) return false;
  const size_t length = strlen(query);
  int64_t a = 0x15051505;
  int64_t b = a;
  size_t i = length;
  while (i > 1) {
    const auto current = static_cast<uint8_t>(query[i - 1]);
    const auto previous = static_cast<uint8_t>(query[i - 2]);
    a = (a ^ (static_cast<int64_t>(current) << ((length - i + 1) % 30))) & 0x7fffffff;
    b = (b ^ (static_cast<int64_t>(previous) << ((i - 1) % 30))) & 0x7fffffff;
    i -= 2;
  }
  return snprintf(out, outSize, "%llx", static_cast<unsigned long long>(a + b)) > 0;
}

bool urlEncode(const char* value, char* out, size_t outSize) {
  if (!value || !out || outSize == 0) return false;
  static constexpr char kHex[] = "0123456789ABCDEF";
  size_t pos = 0;
  out[0] = '\0';
  for (const auto* p = reinterpret_cast<const uint8_t*>(value); *p; ++p) {
    const uint8_t c = *p;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
        c == '.' || c == '~') {
      if (!appendChar(out, outSize, pos, static_cast<char>(c))) return false;
    } else {
      const char encoded[] = {'%', kHex[c >> 4], kHex[c & 0x0F]};
      if (!append(out, outSize, pos, encoded, sizeof(encoded))) return false;
    }
  }
  return true;
}

size_t swapPositions(const size_t encodedLength, const uint8_t* tail, const size_t tailLen, uint32_t out[10]) {
  if (!out || encodedLength < 4) return 0;
  if (encodedLength < 11) {
    out[0] = 0;
    out[1] = 2;
    return 2;
  }

  const size_t expectedTail = std::min<size_t>(4, (encodedLength + 9) / 10);
  if (!tail || tailLen != expectedTail) return 0;

  char decimal[64] = {};
  size_t decimalLen = 0;
  for (size_t i = tailLen; i > 0; --i) {
    const uint8_t value = tail[i - 1];
    uint32_t transformed = 0;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      if ((value >> bit) & 1U) transformed += 1U << (2U * bit);
    }
    const int written = snprintf(decimal + decimalLen, sizeof(decimal) - decimalLen, "%u", transformed);
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(decimal) - decimalLen) return 0;
    decimalLen += static_cast<size_t>(written);
  }

  const size_t modulus = encodedLength - expectedTail - 2;
  if (modulus == 0) return 0;
  const size_t step = decimalDigits(modulus);
  size_t count = 0;
  for (size_t i = 0; count < 10 && i + step < decimalLen; i += step) {
    out[count++] = parseDecimal(decimal + i, step) % modulus;
    out[count++] = parseDecimal(decimal + i + 1, step) % modulus;
  }
  return count;
}

bool Base64UrlDecoder::feed(const uint8_t* data, const size_t len) {
  if (failed_ || (!data && len != 0)) return false;
  for (size_t i = 0; i < len; ++i) {
    const uint8_t value = base64Value(data[i]);
    if (value == 0xFF) continue;
    quartet_[quartetLen_++] = value;
    if (quartetLen_ == 4 && !emit(3)) return false;
  }
  return true;
}

bool Base64UrlDecoder::finish() {
  if (failed_) return false;
  if (quartetLen_ == 1) {
    failed_ = true;
    return false;
  }
  if (quartetLen_ == 0) return true;
  return emit(quartetLen_ - 1);
}

bool Base64UrlDecoder::emit(const size_t count) {
  const uint8_t decoded[3] = {
      static_cast<uint8_t>((quartet_[0] << 2) | (quartet_[1] >> 4)),
      static_cast<uint8_t>((quartet_[1] << 4) | (quartet_[2] >> 2)),
      static_cast<uint8_t>((quartet_[2] << 6) | quartet_[3]),
  };
  quartetLen_ = 0;
  if (!sink_ || !sink_(ctx_, decoded, count)) {
    failed_ = true;
    return false;
  }
  return true;
}

}  // namespace WeReadProtocol
