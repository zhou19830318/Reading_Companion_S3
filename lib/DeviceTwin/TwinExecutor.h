#pragma once

#include <cstddef>
#include <cstdint>

#include "TwinCodec.h"
#include "TwinHost.h"

namespace DeviceTwin {

struct OutboundSink {
  void* ctx = nullptr;
  void (*send)(void* ctx, const char* data, size_t len) = nullptr;
};

// Fixed-queue command executor. Runs on the main loop only. All validation,
// idempotency, TTL and activity scheduling happen here; the transport merely
// feeds parsed frames and drains the outbound JSON frames via OutboundSink.
class TwinExecutor {
 public:
  static constexpr size_t kQueueSize = 4;
  static constexpr size_t kCacheSize = 16;

  void configure(const char* deviceId, const char* bootId, OutboundSink sink);
  void resetBoot(const char* bootId);

  // Validates and accepts/rejects one command.request. Navigation commands are
  // accepted into the fixed queue; poll() starts them on the host. Read-only
  // and stop commands execute synchronously but still emit accepted + result.
  void submit(const CommandRequestMsg& request, int64_t receivedAtMs, int64_t nowMs, TwinState& state, TwinHost& host);

  // Relay command.cancel: cancels a matching active or queued command.
  void handleCancel(const char* commandId, const char* reason, int64_t nowMs, TwinState& state, TwinHost& host);

  // Preempts on local physical input, advances command lifecycle, and reports
  // verified results. Call once per main-loop iteration after snapping state.
  // Returns true when a host hook may have mutated visible device state, so
  // the caller knows a post-poll state refresh is required.
  bool poll(int64_t nowMs, TwinState& state, TwinHost& host);

  bool active() const { return active_; }
  const char* activeCommandId() const { return active_ ? activeJob_.commandId : ""; }
  size_t queuedCount() const { return queueCount_; }

 private:
  enum class CachePhase : uint8_t { Queued, Active, Terminal };

  struct CommandJob {
    char commandId[Limit::kCommandId + 1] = {};
    char taskId[Limit::kTaskId + 1] = {};
    Action action = Action::Unknown;
    uint32_t count = 1;
    uint32_t page = 0;
    int32_t mediaIndex = 0;
    bool hasQuery = false;
    char query[Limit::kQuery + 1] = {};
    // Generic ui.* / settings.* parameters.
    int32_t index = -1;
    bool hasItem = false;
    bool hasIndex = false;
    char target[Limit::kUiTarget + 1] = {};
    char item[Limit::kUiItem + 1] = {};
    char key[Limit::kSettingKey + 1] = {};
    char category[Limit::kSettingCategory + 1] = {};
    ParamValue value{};
    char valueString[Limit::kSettingValue + 1] = {};
    uint32_t signature = 0;
    int64_t expectedStateVersion = 0;
    int64_t receivedAtMs = 0;
    int64_t deadlineMs = 0;
    int64_t acceptedStateVersion = 0;
  };

  struct CacheEntry {
    bool valid = false;
    CachePhase phase = CachePhase::Terminal;
    uint32_t signature = 0;
    char commandId[Limit::kCommandId + 1] = {};
    char taskId[Limit::kTaskId + 1] = {};
    int64_t acceptedVersion = 0;
    char status[12] = {};
    char errorCode[Limit::kErrorCode + 1] = {};
    char errorMessage[128] = {};
    int64_t startedVersion = 0;
    int64_t completedVersion = 0;
    CommandResultSummary result{};
  };

  bool validate(const CommandRequestMsg& request, int64_t nowMs, int64_t receivedAtMs, const StateData& data,
                int64_t stateVersion, CommandJob& job, const char*& code, const char*& message) const;
  bool validateReaderPreconditions(const CommandJob& job, const StateData& data, const char*& code,
                                   const char*& message, uint32_t& targetPage) const;
  static bool readerScreenOk(const char* screen);
  static uint32_t signatureFor(const CommandRequestMsg& request);
  static void resultSummaryFromState(const StateData& data, CommandResultSummary& out);
  static const char* errorCodeForUiStatus(UiActionStatus status);
  static const char* errorMessageForUiStatus(UiActionStatus status);
  static const char* errorCodeForSettingStatus(SettingStatus status);
  static const char* errorMessageForSettingStatus(SettingStatus status);

  CacheEntry* findCache(const char* commandId);
  CacheEntry* allocCache(const char* commandId);
  void updateCacheActive(const CommandJob& job, int64_t startedVersion);
  void updateCacheTerminal(const CommandJob& job, const char* status, const char* errorCode, const char* errorMessage,
                           int64_t startedVersion, int64_t completedVersion, const CommandResultSummary* result);

  void beginSyncCommand(CommandJob& job, TwinState& state);
  void finishSyncCommand(const CommandJob& job, const char* status, const char* errorCode, const char* errorMessage,
                         const CommandResultSummary& result, TwinState& state);
  void sendAccepted(const CommandJob& job, int64_t stateVersion);
  void sendProgress(const CommandJob& job, const char* stage, int64_t stateVersion);
  void sendRejected(const char* commandId, const char* taskId, int64_t stateVersion, const char* code,
                    const char* message, uint32_t signature, bool cacheIt);
  void sendResult(const char* commandId, const char* taskId, const char* status, int64_t startedVersion,
                  int64_t completedVersion, const CommandResultSummary& result, const char* errorCode,
                  const char* errorMessage);
  void sendRaw(size_t len);

  void finishActive(const char* status, const char* errorCode, const char* errorMessage,
                    const CommandResultSummary& result, int64_t nowMs, TwinState& state, TwinHost& host,
                    bool cancelHostNavigation);
  void failAcceptedJob(const CommandJob& job, const char* errorCode, const char* errorMessage, int64_t nowMs,
                       TwinState& state);
  void preemptAll(const char* reason, int64_t nowMs, TwinState& state, TwinHost& host);
  void cancelJob(const CommandJob& job, const char* reason, int64_t nowMs, TwinState& state, bool wasActive);
  void driveQueue(int64_t nowMs, TwinState& state, TwinHost& host);

  char deviceId_[Limit::kDeviceId + 1] = {};
  char bootId_[Limit::kBootId + 1] = {};
  OutboundSink sink_{};
  char txBuf_[4096] = {};

  // Scratch storage for the large result/job/page structs used by submit() and
  // poll(). They total ~8 KB together and run inside the main loop's twin/WS
  // path; keeping them in the executor object (Service is allocated in PSRAM)
  // avoids overflowing the 16 KB C61 loopTask stack.
  CommandJob jobScratch_{};
  CommandResultSummary summaryScratch_{};
  CommandResultSummary emptySummaryScratch_{};
  UiListPage uiPageScratch_{};
  SettingListPage settingPageScratch_{};
  SettingDetailInfo settingDetailScratch_{};

  CommandJob queue_[kQueueSize] = {};
  uint8_t queueCount_ = 0;

  bool active_ = false;
  CommandJob activeJob_{};
  NavigationRequest activeReq_{};
  int64_t activeStartedVersion_ = 0;
  uint32_t activeStartSettledFrames_ = 0;
  char activeBookId_[Limit::kBookId + 1] = {};

  CacheEntry cache_[kCacheSize] = {};
  uint8_t cacheNext_ = 0;
  uint64_t lastLocalInputSeq_ = 0;
  bool hostTouched_ = false;
};

}  // namespace DeviceTwin
