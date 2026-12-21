#pragma once

#include <cstddef>
#include <cstdint>

#include "TwinTypes.h"

namespace DeviceTwin {

// Authoritative device state + monotonic versioning + publication tracking.
// Ordering on the relay is (boot_id, state_version), so wall clocks are never
// used here.
class TwinState {
 public:
  void reset(const char* bootId, uint64_t startVersion = 0);

  const char* bootId() const { return bootId_; }
  uint64_t version() const { return version_; }
  const StateData& data() const { return data_; }

  // Replaces the authoritative data snapshot. Compares sections and bumps
  // state_version at most once if anything actually changed. Returns true when
  // a new version was produced.
  bool apply(const StateData& next, uint32_t sections = kSectionAll);

  // Explicit version bump for state changes outside apply() (tests, or an
  // activity that must pin a version before a frame is emitted).
  uint64_t touch(uint32_t sections);

  // Event ids only need to be unique within (device_id, boot_id).
  void nextEventId(char* out, size_t cap);

  // Publication state used to choose snapshot vs delta:
  //   * a snapshot is required on first connect / resync / reconnect;
  //   * a delta is only valid when it advances the relay's projection by
  //     exactly one version, matching the relay's continuity check;
  //   * otherwise the service falls back to a full snapshot.
  bool needsSnapshot() const { return needsSnapshot_; }
  uint64_t publishedVersion() const { return publishedVersion_; }
  uint32_t pendingSections() const { return pendingSections_; }
  bool canSendDelta() const;
  void markNeedsSnapshot();
  void markSnapshotSent();
  void markDeltaSent();

 private:
  StateData data_{};
  char bootId_[Limit::kBootId + 1] = {};
  uint64_t version_ = 0;
  uint64_t eventSeq_ = 0;
  uint64_t publishedVersion_ = 0;
  uint32_t pendingSections_ = kSectionAll;
  bool needsSnapshot_ = true;
  bool hasPublished_ = false;
};

}  // namespace DeviceTwin
