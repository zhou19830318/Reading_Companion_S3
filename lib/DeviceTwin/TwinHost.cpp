#include "TwinHost.h"

#include <atomic>

namespace DeviceTwin {
namespace {
std::atomic<uint64_t> gLocalInputSequence{0};
}

void notifyLocalInput() { gLocalInputSequence.fetch_add(1, std::memory_order_relaxed); }

uint64_t localInputSequence() { return gLocalInputSequence.load(std::memory_order_relaxed); }

}  // namespace DeviceTwin
