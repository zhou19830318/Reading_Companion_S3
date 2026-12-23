#pragma once

#include <cstddef>
#include <cstdint>

#include "TwinState.h"

namespace DeviceTwin {

enum class Action : uint8_t {
  Unknown,
  GetState,
  NextPage,
  PreviousPage,
  GotoPage,
  TtsStop,
  MediaPlay,
  OpenCalendar,
  GoHome,
  // Open a local book by title/filename query (app.open_book).
  OpenBook,
  // Generic app-screen open (app.open_*): the exact screen is carried by the
  // raw action string and validated with isSupportedOpenAction().
  OpenApp,
  // Reader menu operation (reader.*): exact operation carried by the raw
  // action string and executed by the active reader.
  ReaderMenu,
  // Generic UI/menu operations.
  UiList,
  UiOpen,
  UiSelect,
  UiBack,
  // Settings query/write operations.
  SettingsList,
  SettingsGet,
  SettingsSet,
};

Action parseAction(const char* action);
const char* actionName(Action action);
// True for the exact app.open_* / reader.* action strings the firmware executes.
bool isSupportedOpenAction(const char* action);

struct ParamValue {
  enum class Type : uint8_t { Missing, Int, String, Bool, Null, Other };
  Type type = Type::Missing;
  int64_t intValue = 0;
  bool numberInvalid = false;
};

struct CommandRequestMsg {
  char commandId[Limit::kCommandId + 1] = {};
  char taskId[Limit::kTaskId + 1] = {};
  char deviceId[Limit::kDeviceId + 1] = {};
  char bootId[Limit::kBootId + 1] = {};
  int64_t expectedStateVersion = 0;
  char issuedAt[65] = {};
  int64_t expiresInMs = 0;
  char action[Limit::kAction + 1] = {};
  char priority[17] = "normal";
  bool requiresConfirmation = false;

  bool paramsSeen = false;
  bool paramsIsObject = false;
  bool paramsMalformed = false;
  bool paramsHasUnknownKey = false;
  bool paramsOverflow = false;
  ParamValue count{};
  ParamValue page{};
  ParamValue index{};
  ParamValue target{};
  ParamValue item{};
  ParamValue key{};
  ParamValue value{};
  ParamValue category{};
  ParamValue query{};
  char targetValue[Limit::kUiTarget + 1] = {};
  char itemValue[Limit::kUiItem + 1] = {};
  char keyValue[Limit::kSettingKey + 1] = {};
  char valueString[Limit::kSettingValue + 1] = {};
  char categoryValue[Limit::kSettingCategory + 1] = {};
  char queryValue[Limit::kQuery + 1] = {};

  bool hasUnknownField = false;
};

enum class RelayFrameKind : uint8_t { Invalid, CommandRequest, CommandCancel, RequestSnapshot, ProtocolError };

struct RelayFrame {
  RelayFrameKind kind = RelayFrameKind::Invalid;
  CommandRequestMsg request{};
  char commandId[Limit::kCommandId + 1] = {};  // command.cancel
  char reason[257] = {};                       // cancel / snapshot reason
  char relayCode[Limit::kErrorCode + 1] = {};  // protocol.error
  char relayMessage[Limit::kErrorMessage + 1] = {};
  bool hasUnknownField = false;
  char errorCode[32] = {};
  char errorMessage[128] = {};
};

// Parses one relay -> device v2 frame. On malformed input returns false and
// fills errorCode/errorMessage (normally BAD_PROTOCOL). Syntactically valid
// frames that violate semantic rules (unknown action, unknown params) are
// returned with kind set so the executor can emit command.rejected instead of
// protocol.error.
bool parseRelayFrame(const char* json, size_t len, RelayFrame& out);

struct CommandResultSummary {
  bool hasPageIndex = false;
  int64_t pageIndex = 0;
  bool hasPageCount = false;
  int64_t pageCount = 0;
  bool hasScreen = false;
  char screen[Limit::kScreen + 1] = {};
  bool hasTrackTitle = false;
  char trackTitle[Limit::kTitle + 1] = {};
  bool hasTrackIndex = false;
  int64_t trackIndex = -1;
  bool hasTrackCount = false;
  int64_t trackCount = 0;
  bool hasBookTitle = false;
  char bookTitle[Limit::kTitle + 1] = {};
  bool hasQuery = false;
  char query[Limit::kQuery + 1] = {};
  // Pre-serialized JSON object members (no surrounding braces) for UI/settings
  // command results. buildCommandResult appends these fields inside "result".
  bool hasCustomResult = false;
  char customResult[Limit::kResultJson + 1] = {};
};

struct CommandErrorInfo {
  char code[Limit::kErrorCode + 1] = {};
  char message[Limit::kErrorMessage + 1] = {};
};

// Frame builders return the byte length (excluding NUL), or 0 when `cap` is
// too small. Generated JSON is always NUL terminated.
size_t buildSnapshot(char* out, size_t cap, const char* deviceId, const TwinState& state, const char* eventId,
                     const char* observedAt);
size_t buildDelta(char* out, size_t cap, const char* deviceId, const TwinState& state, const char* eventId,
                  const char* observedAt, uint32_t sections);
size_t buildHeartbeat(char* out, size_t cap, const char* deviceId, const TwinState& state, const char* eventId,
                      const char* observedAt);
size_t buildCapabilities(char* out, size_t cap, const char* deviceId, const StateData& state);

size_t buildCommandAccepted(char* out, size_t cap, const char* deviceId, const char* commandId, const char* taskId,
                            int64_t stateVersion);
size_t buildCommandProgress(char* out, size_t cap, const char* commandId, const char* taskId, const char* stage,
                            int64_t stateVersion);
size_t buildCommandResult(char* out, size_t cap, const char* deviceId, const char* bootId, const char* commandId,
                          const char* taskId, const char* status, int64_t startedVersion, int64_t completedVersion,
                          const CommandResultSummary& result, const CommandErrorInfo* error);
size_t buildCommandRejected(char* out, size_t cap, const char* deviceId, const char* bootId, const char* commandId,
                            const char* taskId, int64_t stateVersion, const char* code, const char* message);
size_t buildProtocolError(char* out, size_t cap, const char* code, const char* message);

}  // namespace DeviceTwin
