#include "TwinClient.h"

// clang-format off
// Arduino.h first (WebSockets pulls lwip, which needs the Arduino headers
// visible before it).
#include <Arduino.h>
// clang-format on
#include <Logging.h>
#include <Memory.h>
#include <VoiceRelayCodec.h>
#include <WebSocketsClient.h>
#include <WiFi.h>

#include <cstdio>
#include <cstring>

// Same link-time ESP-IDF certificate bundle VoiceRelay::Client uses, so
// wss:// dials validate the chain instead of falling back to setInsecure().
extern "C" {
extern const uint8_t _binary_x509_crt_bundle_start[];
extern const uint8_t _binary_x509_crt_bundle_end[];
}
namespace {
size_t defaultBundleSize() { return static_cast<size_t>(_binary_x509_crt_bundle_end - _binary_x509_crt_bundle_start); }
constexpr const char* kTwinPath = "/api/v1/twin/stream";
constexpr size_t kMaxTokenLen = 192;
}  // namespace

namespace DeviceTwin {

Client::Client() = default;

Client::~Client() { releaseSocket(); }

bool Client::configure(const char* url, const char* token, const char* deviceId) {
  if (url == nullptr || token == nullptr || deviceId == nullptr) {
    clearConfig();
    return false;
  }

  const VoiceRelay::ParsedUrl parsed = VoiceRelay::parseRelayUrl(url);
  const size_t tokenLen = std::strlen(token);
  const size_t deviceLen = std::strlen(deviceId);
  if (!parsed.valid || tokenLen == 0 || tokenLen > kMaxTokenLen || deviceLen == 0 ||
      deviceLen >= sizeof(deviceId_)) {
    LOG_ERR("TWC", "bad config: url=%d tokenLen=%u deviceLen=%u", parsed.valid ? 1 : 0,
            static_cast<unsigned>(tokenLen), static_cast<unsigned>(deviceLen));
    clearConfig();
    return false;
  }

  const bool same = configured_ && tls_ == parsed.tls && port_ == parsed.port &&
                    std::strcmp(host_, parsed.host) == 0 && std::strcmp(token_, token) == 0 &&
                    std::strcmp(deviceId_, deviceId) == 0;
  if (same) return true;

  releaseSocket();
  tls_ = parsed.tls;
  port_ = parsed.port;
  std::snprintf(host_, sizeof(host_), "%s", parsed.host);
  std::snprintf(token_, sizeof(token_), "%s", token);
  std::snprintf(deviceId_, sizeof(deviceId_), "%s", deviceId);
  configured_ = true;
  LOG_INF("TWC", "configured %s://%s:%u%s", tls_ ? "wss" : "ws", host_, static_cast<unsigned>(port_), kTwinPath);
  return true;
}

void Client::clearConfig() {
  releaseSocket();
  configured_ = false;
  token_[0] = '\0';
  deviceId_[0] = '\0';
  host_[0] = '\0';
  port_ = 0;
}

void Client::releaseSocket() {
  connected_ = false;
  if (ws_) {
    ws_->disconnect();
    ws_.reset();
  }
}

void Client::loop() {
  if (!configured_) return;
  if (WiFi.status() != WL_CONNECTED) {
    if (ws_) releaseSocket();
    return;
  }

  if (!ws_) {
    ws_ = makeUniqueNoThrow<WebSocketsClient>();
    if (!ws_) {
      LOG_ERR("TWC", "OOM: WebSocketsClient");
      return;
    }

    char auth[TOKEN_CAP];
    std::snprintf(auth, sizeof(auth), "Bearer %s", token_);
    char headers[HEADERS_CAP];
    std::snprintf(headers, sizeof(headers), "X-Device-Id: %s\r\nX-Control-Protocol: %d", deviceId_,
                  kControlProtocolVersion);

    ws_->onEvent([this](WStype_t type, uint8_t* payload, size_t length) {
      onWsEvent(static_cast<int>(type), payload, length);
    });
    ws_->setReconnectInterval(REDIAL_INTERVAL_MS);
    ws_->enableHeartbeat(PING_INTERVAL_MS, PONG_TIMEOUT_MS, PONG_TIMEOUT_COUNT);
    if (!tls_) {
      ws_->begin(host_, port_, kTwinPath, "");
    } else {
      LOG_INF("TWC", "TLS: IDF cert bundle, %u bytes", static_cast<unsigned>(defaultBundleSize()));
      ws_->beginSslWithBundle(host_, port_, kTwinPath, _binary_x509_crt_bundle_start, defaultBundleSize(), "");
    }
    // After begin(): begin() zeroes the upgrade header fields, so the Bearer
    // and device/protocol headers must be installed afterwards.
    ws_->setAuthorization(auth);
    ws_->setExtraHeaders(headers);
    LOG_INF("TWC", "dialing %s://%s:%u%s", tls_ ? "wss" : "ws", host_, static_cast<unsigned>(port_), kTwinPath);
  }

  ws_->loop();
}

void Client::onWsEvent(int type, uint8_t* payload, size_t length) {
  switch (static_cast<WStype_t>(type)) {
    case WStype_CONNECTED:
      connected_ = true;
      ++connectGeneration_;
      LOG_INF("TWC", "ws open gen=%lu", static_cast<unsigned long>(connectGeneration_));
      break;
    case WStype_TEXT:
      if (service_ != nullptr && payload != nullptr && length > 0) {
        service_->onTextFrame(reinterpret_cast<const char*>(payload), length);
      }
      break;
    case WStype_DISCONNECTED:
      if (connected_) LOG_INF("TWC", "ws closed");
      connected_ = false;
      break;
    case WStype_ERROR:
      connected_ = false;
      LOG_DBG("TWC", "ws error");
      break;
    default:
      break;
  }
}

bool Client::sendText(const char* data, size_t len) {
  if (!connected_ || !ws_ || data == nullptr || len == 0) return false;
  return ws_->sendTXT(data, len);
}

}  // namespace DeviceTwin
