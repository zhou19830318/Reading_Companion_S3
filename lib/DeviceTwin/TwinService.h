#pragma once

#include <cstddef>
#include <cstdint>

#include "TwinCodec.h"
#include "TwinExecutor.h"
#include "TwinHost.h"
#include "TwinState.h"

namespace DeviceTwin {

// Device transport abstraction (implemented by the WebSockets-based Client on
// firmware and by fakes in host tests). sendText must only be called from the
// main loop and returns false when the frame could not be queued/sent.
class Transport {
 public:
  virtual ~Transport() = default;
  virtual bool connected() const = 0;
  // Monotonic counter incremented on every transition to connected.
  virtual uint32_t connectGeneration() const = 0;
  virtual bool sendText(const char* data, size_t len) = 0;
};

// Pure-C++ orchestrator: inbound queue, state publication (snapshot / delta /
// heartbeat / reconnect calibration), and executor driving. All methods must
// be called from the main loop; there are no worker tasks here.
class Service {
 public:
  static constexpr size_t kInboundQueueSize = 4;
  static constexpr size_t kStateFrameCap = 12288;
  static constexpr int64_t kHeartbeatIntervalMs = 10000;

  Service() = default;
  Service(const Service&) = delete;
  Service& operator=(const Service&) = delete;

  void configure(const char* deviceId, const char* bootId, Transport* transport, TwinHost* host);

  // WebSocket callback entry point: parses one relay frame and enqueues it.
  // Never executes reading actions or sends frames.
  void onTextFrame(const char* data, size_t len);

  // Main-loop pump: drains inbound frames, refreshes authoritative state,
  // drives command execution, and publishes state frames.
  void poll(int64_t nowMs);

  void requestSnapshot();
  const TwinState& state() const { return state_; }
  bool hasInboundOverflow() const { return inboundOverflow_; }
  uint64_t droppedFrames() const { return droppedFrames_; }

  // Test/diagnostic hooks.
  size_t inboundCount() const { return inboundCount_; }

 private:
  static void executorSink(void* ctx, const char* data, size_t len);
  bool sendFrame(const char* data, size_t len);
  void enqueueFrame(const RelayFrame& frame);
  void drainInbound(int64_t nowMs);
  void refreshState();
  void publishState(int64_t nowMs);
  void sendProtocolError(const char* code, const char* message);

  char deviceId_[Limit::kDeviceId + 1] = {};
  char bootId_[Limit::kBootId + 1] = {};
  Transport* transport_ = nullptr;
  TwinHost* host_ = nullptr;

  TwinState state_{};
  StateData scratch_{};
  TwinExecutor executor_{};

  RelayFrame inbound_[kInboundQueueSize] = {};
  uint8_t inboundHead_ = 0;
  uint8_t inboundCount_ = 0;
  bool inboundOverflow_ = false;
  uint64_t droppedFrames_ = 0;

  char stateFrame_[kStateFrameCap] = {};

  uint32_t lastConnectGeneration_ = 0;
  bool sawTransportState_ = false;
  bool lastConnected_ = false;
  int64_t lastHeartbeatMs_ = 0;
  bool heartbeatArmed_ = false;
};

}  // namespace DeviceTwin
