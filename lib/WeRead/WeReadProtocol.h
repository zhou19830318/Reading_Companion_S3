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
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// The small, self-contained parts of WeRead's web protocol: MD5-derived book
// and chapter IDs, the request signature, the chapter payload de-obfuscation
// (character swaps + base64url), and the streaming token extractor used while
// the reader response is still arriving. All buffers are caller-owned; none of
// these functions allocate.
namespace WeReadProtocol {

using Md5Function = bool (*)(const uint8_t* data, size_t len, char out[33]);
using ByteSink = bool (*)(void* ctx, const uint8_t* data, size_t len);

enum class ImageType : uint8_t { None, Detect, Jpeg, Png };

// Pull `psvts` out of a JSON response without buffering the whole body.
class PsvtsExtractor {
 public:
  PsvtsExtractor(char* out, size_t outSize, const char* key = "psvts")
      : out_(out), outSize_(outSize), key_(key), keyLength_(key ? strlen(key) : 0) {}

  bool reset();
  bool feed(const uint8_t* data, size_t len);
  bool complete() const { return state_ == State::Complete; }

 private:
  enum class State : uint8_t { SearchKey, ExpectColon, ExpectQuote, ReadValue, Complete, Invalid };

  void resumeSearch(uint8_t value);

  char* out_;
  size_t outSize_;
  const char* key_;
  size_t keyLength_;
  size_t keyOffset_ = 0;
  size_t valueLength_ = 0;
  State state_ = State::SearchKey;
};

bool encodeId(const char* value, Md5Function md5, char* out, size_t outSize);
bool matchesMd5(const char* expected, size_t expectedLen, const char* actual, size_t actualLen);
bool signQuery(const char* query, char* out, size_t outSize);
bool urlEncode(const char* value, char* out, size_t outSize);

bool extractImageAttributes(const char* tag, char* source, size_t sourceSize, char* alt, size_t altSize);
ImageType normalizeImageUrl(const char* source, char* output, size_t outputSize);
ImageType normalizeCoverImageUrl(const char* source, char* output, size_t outputSize);
// Normalises any HTTPS URL (protocol-relative accepted) without imposing an
// image extension. Chapter resource archives (`chapterInfos[].tar`) have no
// extension, so the image helpers above reject them.
bool normalizeAssetUrl(const char* source, char* output, size_t outputSize);

// Computes the pairs used by WeRead's reversible character shuffle. `tail`
// contains the final min(4, ceil(encodedLength / 10)) bytes in file order.
size_t swapPositions(size_t encodedLength, const uint8_t* tail, size_t tailLen, uint32_t out[10]);

class Base64UrlDecoder {
 public:
  Base64UrlDecoder(ByteSink sink, void* ctx) : sink_(sink), ctx_(ctx) {}

  bool feed(const uint8_t* data, size_t len);
  bool finish();

 private:
  bool emit(size_t count);

  ByteSink sink_;
  void* ctx_;
  uint8_t quartet_[4] = {};
  uint8_t quartetLen_ = 0;
  bool failed_ = false;
};

}  // namespace WeReadProtocol
