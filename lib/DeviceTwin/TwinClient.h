#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "TwinService.h"

class WebSocketsClient;

namespace DeviceTwin {

// Device-only control transport (v2 /api/v1/twin/stream). The host-testable
// protocol and state machine live in TwinService/TwinExecutor; this class only
// owns the WebSocket lifecycle, headers, reconnects and heartbeat, mirroring
// VoiceRelay::Client's connection rules:
//   * loop() runs on the main task; WS callbacks execute inside it,
//   * callbacks only update flags / enqueue parsed frames (no sends, no
//     reading actions),
//   * the socket is only created while Wi-Fi is already connected — Twin never
//     powers the radio on,
//   * the configured relay URL may point at /api/v1/voice/stream; the scheme,
//     host and port are preserved and the path becomes /api/v1/twin/stream.
class Client final : public Transport {
 public:
  static constexpr uint32_t CONNECT_TIMEOUT_MS = 8000;
  static constexpr uint32_t PING_INTERVAL_MS = 25000;
  static constexpr uint32_t PONG_TIMEOUT_MS = 5000;
  static constexpr uint8_t PONG_TIMEOUT_COUNT = 3;
  static constexpr uint32_t REDIAL_INTERVAL_MS = 1000;
  static constexpr size_t TOKEN_CAP = 200;  // "Bearer " + 192 + NUL
  static constexpr size_t HEADERS_CAP = 128;

  // Out-of-line: `unique_ptr<WebSocketsClient>` only sees a forward
  // declaration here, and defaulting these inline would instantiate the
  // unique_ptr destructor (which needs the complete type) in every TU that
  // includes this header.
  Client();
  ~Client() override;
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // Validates and stores url/token/deviceId. Reuses the live socket when the
  // values are unchanged. False on invalid config (logged; not configured).
  bool configure(const char* url, const char* token, const char* deviceId);
  void clearConfig();
  bool configured() const { return configured_; }

  // Inbound control frames are handed to the service's queue from the WS
  // callback; the service never executes commands there.
  void setService(Service* service) { service_ = service; }

  // Drives the socket. Call once per main-loop pass while not in a voice
  // capture window (a cold dial blocks for the handshake).
  void loop();

  bool connected() const override { return connected_; }
  uint32_t connectGeneration() const override { return connectGeneration_; }
  bool sendText(const char* data, size_t len) override;

 private:
  void onWsEvent(int type, uint8_t* payload, size_t length);
  void releaseSocket();

  bool configured_ = false;
  char token_[TOKEN_CAP] = {};
  char deviceId_[40] = {};
  bool tls_ = false;
  char host_[64] = {};
  uint16_t port_ = 0;

  std::unique_ptr<WebSocketsClient> ws_;
  bool connected_ = false;
  uint32_t connectGeneration_ = 0;
  Service* service_ = nullptr;
};

}  // namespace DeviceTwin
