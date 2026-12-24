#include "TwinService.h"

#include <cstring>

namespace DeviceTwin {

void Service::configure(const char* deviceId, const char* bootId, Transport* transport, TwinHost* host) {
  copyAscii(deviceId_, sizeof(deviceId_), deviceId);
  copyAscii(bootId_, sizeof(bootId_), bootId);
  transport_ = transport;
  host_ = host;
  state_.reset(bootId_);
  OutboundSink sink{};
  sink.ctx = this;
  sink.send = &Service::executorSink;
  executor_.configure(deviceId_, bootId_, sink);
  inboundHead_ = 0;
  inboundCount_ = 0;
  inboundOverflow_ = false;
  droppedFrames_ = 0;
  lastConnectGeneration_ = transport_ != nullptr ? transport_->connectGeneration() : 0;
  sawTransportState_ = false;
  lastConnected_ = false;
  lastHeartbeatMs_ = 0;
  heartbeatArmed_ = false;
  stateFrame_[0] = '\0';
}

void Service::executorSink(void* ctx, const char* data, size_t len) {
  auto* self = static_cast<Service*>(ctx);
  if (self != nullptr) self->sendFrame(data, len);
}

bool Service::sendFrame(const char* data, size_t len) {
  if (transport_ == nullptr || !transport_->connected() || data == nullptr || len == 0) return false;
  return transport_->sendText(data, len);
}

void Service::sendProtocolError(const char* code, const char* message) {
  char buf[512];
  const size_t n = buildProtocolError(buf, sizeof(buf), code, message);
  if (n > 0) sendFrame(buf, n);
}

void Service::onTextFrame(const char* data, size_t len) {
  if (inboundCount_ >= kInboundQueueSize) {
    inboundOverflow_ = true;
    ++droppedFrames_;
    return;
  }
  // Parse straight into the queue slot. RelayFrame is 2.3 KB and this callback
  // runs deep in the main loop's WebSocketsClient dispatch; a local copy here
  // overflowed the C61 loopTask stack (16 KB) when a twin command arrived.
  const uint8_t tail = static_cast<uint8_t>((inboundHead_ + inboundCount_) % kInboundQueueSize);
  RelayFrame& frame = inbound_[tail];
  const bool ok = parseRelayFrame(data, len, frame);
  if (!ok) {
    frame.kind = RelayFrameKind::Invalid;
    if (frame.errorCode[0] == '\0') copyAscii(frame.errorCode, sizeof(frame.errorCode), "BAD_PROTOCOL");
  }
  ++inboundCount_;
}

void Service::requestSnapshot() { state_.markNeedsSnapshot(); }

void Service::refreshState() {
  if (host_ == nullptr) return;
  scratch_ = StateData{};
  host_->twinCollectState(scratch_);
  state_.apply(scratch_);
}

void Service::drainInbound(int64_t nowMs) {
  const bool connected = transport_ != nullptr && transport_->connected() && host_ != nullptr;
  while (inboundCount_ > 0) {
    const uint8_t slot = inboundHead_;
    inboundHead_ = static_cast<uint8_t>((inboundHead_ + 1) % kInboundQueueSize);
    --inboundCount_;
    if (!connected) continue;
    // Use the queued slot directly instead of copying the 2.3 KB frame onto
    // the loopTask stack. The queue only changes on the main loop, and this
    // slot is free again after the switch returns.
    const RelayFrame& frame = inbound_[slot];
    switch (frame.kind) {
      case RelayFrameKind::CommandRequest:
        executor_.submit(frame.request, nowMs, nowMs, state_, *host_);
        break;
      case RelayFrameKind::CommandCancel:
        executor_.handleCancel(frame.commandId, frame.reason, nowMs, state_, *host_);
        break;
      case RelayFrameKind::RequestSnapshot:
        state_.markNeedsSnapshot();
        break;
      case RelayFrameKind::ProtocolError:
        break;
      case RelayFrameKind::Invalid:
      default:
        sendProtocolError(frame.errorCode[0] != '\0' ? frame.errorCode : "BAD_PROTOCOL",
                          frame.errorMessage[0] != '\0' ? frame.errorMessage : "bad control frame");
        break;
    }
  }
  if (inboundOverflow_) {
    inboundOverflow_ = false;
    if (connected) sendProtocolError("BAD_PROTOCOL", "inbound control queue overflow");
  }
}

void Service::publishState(int64_t nowMs) {
  const bool connected = transport_ != nullptr && transport_->connected();
  if (!connected) return;

  if (!state_.needsSnapshot() && state_.pendingSections() != 0 && !state_.canSendDelta()) {
    state_.markNeedsSnapshot();
  }

  if (state_.needsSnapshot()) {
    char eventId[Limit::kEventId + 1];
    state_.nextEventId(eventId, sizeof(eventId));
    const size_t n = buildSnapshot(stateFrame_, sizeof(stateFrame_), deviceId_, state_, eventId, "");
    if (n > 0 && sendFrame(stateFrame_, n)) {
      state_.markSnapshotSent();
      lastHeartbeatMs_ = nowMs;
      heartbeatArmed_ = true;
    }
    return;
  }

  if (state_.canSendDelta()) {
    char eventId[Limit::kEventId + 1];
    state_.nextEventId(eventId, sizeof(eventId));
    const size_t n =
        buildDelta(stateFrame_, sizeof(stateFrame_), deviceId_, state_, eventId, "", state_.pendingSections());
    if (n > 0 && sendFrame(stateFrame_, n)) {
      state_.markDeltaSent();
      lastHeartbeatMs_ = nowMs;
      heartbeatArmed_ = true;
    }
    return;
  }

  if (heartbeatArmed_ && nowMs - lastHeartbeatMs_ >= kHeartbeatIntervalMs) {
    char eventId[Limit::kEventId + 1];
    state_.nextEventId(eventId, sizeof(eventId));
    const size_t n = buildHeartbeat(stateFrame_, sizeof(stateFrame_), deviceId_, state_, eventId, "");
    if (n > 0 && sendFrame(stateFrame_, n)) lastHeartbeatMs_ = nowMs;
    return;
  }

  // Lowest priority: at most one catalog chunk per poll.
  if (host_ != nullptr) {
    const size_t n = host_->twinCatalogNextFrame(deviceId_, stateFrame_, sizeof(stateFrame_));
    if (n > 0 && sendFrame(stateFrame_, n)) host_->twinCatalogFrameSent();
  }
}

void Service::poll(int64_t nowMs) {
  const bool connected = transport_ != nullptr && transport_->connected();
  const uint32_t generation = transport_ != nullptr ? transport_->connectGeneration() : 0;

  if (connected && host_ != nullptr &&
      (!sawTransportState_ || !lastConnected_ || generation != lastConnectGeneration_)) {
    host_->twinCatalogReset();
  }

  if (!sawTransportState_) {
    sawTransportState_ = true;
    lastConnectGeneration_ = generation;
    lastConnected_ = connected;
    if (connected) {
      state_.markNeedsSnapshot();
      lastHeartbeatMs_ = nowMs;
      heartbeatArmed_ = true;
    }
  } else {
    if (generation != lastConnectGeneration_) {
      lastConnectGeneration_ = generation;
      if (connected) {
        state_.markNeedsSnapshot();
        lastHeartbeatMs_ = nowMs;
        heartbeatArmed_ = true;
      }
    }
    if (connected && !lastConnected_) {
      state_.markNeedsSnapshot();
      lastHeartbeatMs_ = nowMs;
      heartbeatArmed_ = true;
    } else if (!connected && lastConnected_) {
      state_.markNeedsSnapshot();
      heartbeatArmed_ = false;
    }
    lastConnected_ = connected;
  }

  drainInbound(nowMs);
  refreshState();
  // The post-poll refresh is only needed when the executor actually invoked a
  // host mutation (navigation, open-screen, stop-playback, cancel). Refreshing
  // unconditionally doubled the SD-backed collector cost on every poll.
  if (host_ != nullptr && executor_.poll(nowMs, state_, *host_)) {
    refreshState();
  }
  publishState(nowMs);
}

}  // namespace DeviceTwin
