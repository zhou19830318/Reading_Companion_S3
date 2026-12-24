#include "CatalogUploader.h"

#include <Arduino.h>
#include <CatalogFrame.h>
#include <TwinTypes.h>
#include <esp_heap_caps.h>

#include <cstring>
#include <string>

#include "LocalBooks.h"
#include "RecentBooksStore.h"

namespace {

// Parsed metadata exists only for recently opened books; others use the file name.
void describe(const std::string& path, std::string& title, std::string& author) {
  title.clear();
  author.clear();
  for (const RecentBook& book : RECENT_BOOKS.getBooks()) {
    if (book.path == path) {
      title = book.title;
      author = book.author;
      break;
    }
  }
  if (title.empty()) title = LocalBooks::stemOf(path);
}

uint32_t fnv1a(uint32_t hash, const std::string& text) {
  for (const char c : text) hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
  return (hash ^ 0xFFu) * 16777619u;
}

}  // namespace

void CatalogUploader::reset() {
  if (sentHash_ != 0 && millis() - sentAtMs_ < kRescanMs && paths_ == nullptr) return;
  pending_ = true;
  cursor_ = 0;
  index_ = 0;
  release();
}

bool CatalogUploader::scan() {
  paths_ = static_cast<char*>(heap_caps_malloc(kPathBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (paths_ == nullptr) return false;
  used_ = 0;
  total_ = 0;
  hash_ = 2166136261u;
  LocalBooks::forEach([this](const std::string& path) {
    if (path.size() > 255) return true;  // cannot be sent back as a query
    if (used_ + path.size() + 1 > kPathBytes) return false;
    std::memcpy(paths_ + used_, path.c_str(), path.size() + 1);
    used_ += path.size() + 1;
    ++total_;
    std::string title;
    std::string author;
    describe(path, title, author);
    hash_ = fnv1a(fnv1a(hash_, path), title);
    return true;
  });
  return true;
}

size_t CatalogUploader::nextFrame(const char* deviceId, char* out, size_t cap) {
  if (!pending_) return 0;
  if (paths_ == nullptr) {
    if (!scan()) {
      pending_ = false;
      return 0;
    }
    if (hash_ == sentHash_) {
      finish();
      return 0;
    }
  }
  DeviceTwin::CatalogChunkBuilder chunk(out, cap, deviceId, index_, total_);
  takenBytes_ = 0;
  taken_ = 0;
  while (cursor_ + takenBytes_ < used_) {
    const std::string path = paths_ + cursor_ + takenBytes_;
    std::string title;
    std::string author;
    describe(path, title, author);
    char safeTitle[DeviceTwin::Limit::kTitle + 1];
    DeviceTwin::copyUtf8(safeTitle, sizeof(safeTitle), title.c_str());
    char safeAuthor[97];
    DeviceTwin::copyUtf8(safeAuthor, sizeof(safeAuthor), author.c_str());
    if (!chunk.add(path.c_str(), safeTitle, safeAuthor)) break;
    takenBytes_ += path.size() + 1;
    ++taken_;
  }
  return chunk.finish();
}

void CatalogUploader::frameSent() {
  cursor_ += takenBytes_;
  index_ += taken_;
  if (index_ >= total_) finish();
}

void CatalogUploader::finish() {
  sentHash_ = hash_;
  sentAtMs_ = millis();
  pending_ = false;
  release();
}

void CatalogUploader::release() {
  if (paths_ != nullptr) heap_caps_free(paths_);
  paths_ = nullptr;
}
