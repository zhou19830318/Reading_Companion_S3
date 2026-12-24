#pragma once

#include <cstddef>
#include <cstdint>

// Offers the SD card's book list to the relay, one frame per main-loop poll, so
// the relay can match spoken titles (including homophones) against real books.
class CatalogUploader {
 public:
  ~CatalogUploader() { release(); }

  void reset();  // new control connection
  size_t nextFrame(const char* deviceId, char* out, size_t cap);
  void frameSent();

 private:
  static constexpr size_t kPathBytes = 64 * 1024;  // PSRAM, ~1000 paths
  static constexpr unsigned long kRescanMs = 10 * 60 * 1000UL;

  bool scan();
  void finish();
  void release();

  char* paths_ = nullptr;  // NUL-separated
  size_t used_ = 0;
  size_t cursor_ = 0;
  size_t takenBytes_ = 0;
  uint32_t index_ = 0;
  uint32_t taken_ = 0;
  uint32_t total_ = 0;
  uint32_t hash_ = 0;
  uint32_t sentHash_ = 0;
  unsigned long sentAtMs_ = 0;
  bool pending_ = false;
};
