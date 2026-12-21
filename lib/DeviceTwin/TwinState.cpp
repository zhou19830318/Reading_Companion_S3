#include "TwinState.h"

#include <cstdio>

namespace DeviceTwin {

void TwinState::reset(const char* bootId, uint64_t startVersion) {
  data_ = StateData{};
  copyAscii(bootId_, sizeof(bootId_), bootId != nullptr ? bootId : "boot");
  if (bootId_[0] == '\0') copyAscii(bootId_, sizeof(bootId_), "boot");
  version_ = startVersion;
  eventSeq_ = 0;
  publishedVersion_ = startVersion;
  pendingSections_ = kSectionAll;
  needsSnapshot_ = true;
  hasPublished_ = false;
}

bool TwinState::apply(const StateData& next, uint32_t sections) {
  const uint32_t mask = sections & kSectionAll;
  uint32_t changed = 0;
  if (!data_.equalsSection(next, mask)) {
    // Find the changed sections individually so deltas stay narrow.
    for (uint32_t bit = 1; bit <= kSectionSettings; bit <<= 1) {
      if (!(mask & bit)) continue;
      if (!data_.equalsSection(next, bit)) changed |= bit;
    }
  }
  if (changed == 0) return false;
  data_ = next;
  ++version_;
  pendingSections_ |= changed;
  return true;
}

uint64_t TwinState::touch(uint32_t sections) {
  const uint32_t mask = sections & kSectionAll;
  if (mask == 0) return version_;
  ++version_;
  pendingSections_ |= mask;
  return version_;
}

void TwinState::nextEventId(char* out, size_t cap) {
  if (out == nullptr || cap == 0) return;
  ++eventSeq_;
  std::snprintf(out, cap, "e%llu", static_cast<unsigned long long>(eventSeq_));
}

bool TwinState::canSendDelta() const {
  return hasPublished_ && !needsSnapshot_ && pendingSections_ != 0 && version_ == publishedVersion_ + 1;
}

void TwinState::markNeedsSnapshot() { needsSnapshot_ = true; }

void TwinState::markSnapshotSent() {
  publishedVersion_ = version_;
  pendingSections_ = kSectionNone;
  needsSnapshot_ = false;
  hasPublished_ = true;
}

void TwinState::markDeltaSent() {
  publishedVersion_ = version_;
  pendingSections_ = kSectionNone;
  hasPublished_ = true;
}

}  // namespace DeviceTwin
