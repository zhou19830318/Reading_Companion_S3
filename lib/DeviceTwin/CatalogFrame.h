#pragma once

#include <cstddef>
#include <cstdint>

#include "TwinJsonWriter.h"

namespace DeviceTwin {

// Builds one "catalog.chunk" frame: a slice of the local book list. The relay
// stages chunks by offset and commits once offset + count reaches total.
class CatalogChunkBuilder {
 public:
  static constexpr uint32_t kMaxBooksPerChunk = 40;

  CatalogChunkBuilder(char* out, size_t cap, const char* deviceId, uint32_t offset, uint32_t total)
      : cap_(cap), writer_(out, cap) {
    writer_.raw("{\"protocol_version\":2,\"type\":\"catalog.chunk\",\"device_id\":");
    writer_.quoted(deviceId);
    writer_.raw(",\"offset\":");
    writer_.unum(offset);
    writer_.raw(",\"total\":");
    writer_.unum(total);
    writer_.raw(",\"books\":[");
  }

  // Returns false (and writes nothing) when the entry does not fit any more.
  bool add(const char* path, const char* title, const char* author) {
    if (count_ >= kMaxBooksPerChunk) return false;
    char entry[2048];
    detail::JsonWriter e(entry, sizeof(entry));
    e.raw("{\"path\":");
    e.quoted(path);
    e.raw(",\"title\":");
    e.quoted(title);
    e.raw(",\"author\":");
    e.quoted(author);
    e.ch('}');
    if (!e.ok() || writer_.size() + e.size() + 4 >= cap_) return false;
    if (count_ > 0) writer_.ch(',');
    writer_.raw(entry);
    ++count_;
    return true;
  }

  uint32_t count() const { return count_; }

  size_t finish() {
    writer_.raw("]}");
    return writer_.finish();
  }

 private:
  size_t cap_;
  detail::JsonWriter writer_;
  uint32_t count_ = 0;
};

}  // namespace DeviceTwin
