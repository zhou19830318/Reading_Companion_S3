#include "TwinExecutor.h"

#include <cstdio>
#include <cstring>

#include "TwinJsonWriter.h"

namespace DeviceTwin {
namespace {

constexpr int64_t kMaxExpiresMs = 600000;

const char* kErrBadProtocol = "BAD_PROTOCOL";
const char* kErrDeviceNotAllowed = "DEVICE_NOT_ALLOWED";
const char* kErrUnsupportedAction = "UNSUPPORTED_ACTION";
const char* kErrInvalidParams = "INVALID_PARAMS";
const char* kErrConfirmationRequired = "CONFIRMATION_REQUIRED";
const char* kErrBootMismatch = "BOOT_MISMATCH";
const char* kErrCommandExpired = "COMMAND_EXPIRED";
const char* kErrStaleState = "STALE_STATE";
const char* kErrOutOfRange = "OUT_OF_RANGE";
const char* kErrNotFound = "NOT_FOUND";
const char* kErrNotAvailable = "NOT_AVAILABLE";
const char* kErrDuplicateCommand = "DUPLICATE_COMMAND";
const char* kErrCancelled = "CANCELLED";
const char* kErrInternal = "INTERNAL_ERROR";

bool same(const char* a, const char* b) { return std::strcmp(a, b) == 0; }

bool isNavigation(Action a) { return a == Action::NextPage || a == Action::PreviousPage || a == Action::GotoPage; }

bool isPriorityValid(const char* p) {
  return same(p, "low") || same(p, "normal") || same(p, "high") || same(p, "emergency");
}

bool validUtf8Query(const char* s) {
  if (s == nullptr || s[0] == '\0') return false;
  const auto isCont = [](unsigned char c) { return (c & 0xC0) == 0x80; };
  bool hasContent = false;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
  while (*p != '\0') {
    const unsigned char c = *p;
    if (c < 0x80) {
      if (c < 0x20 || c == 0x7F) return false;
      if (c != ' ') hasContent = true;
      ++p;
    } else if (c >= 0xC2 && c <= 0xDF) {
      if (p[1] == '\0' || !isCont(p[1])) return false;
      hasContent = true;
      p += 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      if (p[1] == '\0' || p[2] == '\0' || !isCont(p[1]) || !isCont(p[2])) return false;
      if (c == 0xE0 && p[1] < 0xA0) return false;
      if (c == 0xED && p[1] >= 0xA0) return false;
      hasContent = true;
      p += 3;
    } else if (c >= 0xF0 && c <= 0xF4) {
      if (p[1] == '\0' || p[2] == '\0' || p[3] == '\0' || !isCont(p[1]) || !isCont(p[2]) || !isCont(p[3])) {
        return false;
      }
      if (c == 0xF0 && p[1] < 0x90) return false;
      if (c == 0xF4 && p[1] >= 0x90) return false;
      hasContent = true;
      p += 4;
    } else {
      return false;
    }
  }
  return hasContent;
}

bool validParamToken(const char* s) {
  if (s == nullptr || s[0] == '\0') return false;
  for (const char* p = s; *p != '\0'; ++p) {
    const char c = *p;
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                    c == '-' || c == '.' || c == ':';
    if (!ok) return false;
  }
  return true;
}

void writeCustomOptions(detail::JsonWriter& w, const SettingDetailInfo& d) {
  w.key("options");
  w.ch('[');
  for (uint8_t i = 0; i < d.optionsReturned && i < Limit::kSettingMaxOptions; ++i) {
    if (i > 0) w.ch(',');
    w.ch('{');
    w.key("value");
    w.num(d.options[i].value);
    w.ch(',');
    w.key("label");
    w.quoted(d.options[i].label);
    w.ch('}');
  }
  w.ch(']');
}

bool buildUiListResult(const UiListPage& page, CommandResultSummary& out) {
  out = CommandResultSummary{};
  detail::JsonWriter w(out.customResult, sizeof(out.customResult));
  w.key("menu");
  w.quoted(page.menu);
  w.ch(',');
  w.key("title");
  w.quoted(page.title);
  w.ch(',');
  w.key("selected_index");
  w.num(page.selectedIndex);
  w.ch(',');
  w.key("can_back");
  w.boolean(page.canBack);
  w.ch(',');
  w.key("page");
  w.num(page.page);
  w.ch(',');
  w.key("count");
  w.num(page.count);
  w.ch(',');
  w.key("total");
  w.num(page.total);
  w.ch(',');
  w.key("items");
  w.ch('[');
  const int64_t baseIndex = static_cast<int64_t>(page.page - 1) * page.count;
  for (uint8_t i = 0; i < page.itemCount && i < Limit::kUiPageMaxItems; ++i) {
    if (i > 0) w.ch(',');
    const auto& item = page.items[i];
    w.ch('{');
    w.key("index");
    w.num(baseIndex + i);
    w.ch(',');
    w.key("id");
    w.quoted(item.id);
    w.ch(',');
    w.key("label");
    w.quoted(item.label);
    w.ch(',');
    w.key("kind");
    w.quoted(item.kind);
    w.ch(',');
    w.key("value");
    w.quoted(item.value);
    w.ch('}');
  }
  w.ch(']');
  if (w.finish() == 0) return false;
  out.hasCustomResult = true;
  return true;
}

bool buildUiInfoResult(const UiInfo& info, CommandResultSummary& out) {
  out = CommandResultSummary{};
  if (info.screen[0] != '\0') {
    out.hasScreen = true;
    copyUtf8(out.screen, sizeof(out.screen), info.screen);
  }
  detail::JsonWriter w(out.customResult, sizeof(out.customResult));
  w.key("menu");
  w.quoted(info.menu);
  w.ch(',');
  w.key("title");
  w.quoted(info.title);
  w.ch(',');
  w.key("selected_index");
  w.num(info.selectedIndex);
  w.ch(',');
  w.key("item_count");
  w.num(info.itemCount);
  w.ch(',');
  w.key("can_back");
  w.boolean(info.canBack);
  if (w.finish() == 0) return false;
  out.hasCustomResult = true;
  return true;
}

bool buildSettingListResult(const SettingListPage& page, CommandResultSummary& out) {
  out = CommandResultSummary{};
  detail::JsonWriter w(out.customResult, sizeof(out.customResult));
  w.key("category");
  w.quoted(page.category);
  w.ch(',');
  w.key("page");
  w.num(page.page);
  w.ch(',');
  w.key("count");
  w.num(page.count);
  w.ch(',');
  w.key("total");
  w.num(page.total);
  w.ch(',');
  w.key("items");
  w.ch('[');
  for (uint8_t i = 0; i < page.itemCount && i < Limit::kUiPageMaxItems; ++i) {
    if (i > 0) w.ch(',');
    const auto& item = page.items[i];
    w.ch('{');
    w.key("key");
    w.quoted(item.key);
    w.ch(',');
    w.key("name");
    w.quoted(item.name);
    w.ch(',');
    w.key("type");
    w.quoted(item.type);
    w.ch(',');
    w.key("category");
    w.quoted(item.category);
    w.ch(',');
    w.key("sensitive");
    w.boolean(item.sensitive);
    if (item.sensitive) {
      // Never emit secrets in list responses.
    } else if (same(item.type, "toggle")) {
      w.ch(',');
      w.key("value");
      w.boolean(item.boolValue);
    } else if (same(item.type, "string")) {
      w.ch(',');
      w.key("value");
      w.quoted(item.stringValue);
    } else {
      w.ch(',');
      w.key("value");
      w.num(item.intValue);
    }
    w.ch('}');
  }
  w.ch(']');
  if (w.finish() == 0) return false;
  out.hasCustomResult = true;
  return true;
}

bool buildSettingDetailResult(const SettingDetailInfo& detail, bool changed, bool includeChanged,
                              CommandResultSummary& out) {
  out = CommandResultSummary{};
  detail::JsonWriter w(out.customResult, sizeof(out.customResult));
  w.key("key");
  w.quoted(detail.key);
  w.ch(',');
  w.key("name");
  w.quoted(detail.name);
  w.ch(',');
  w.key("type");
  w.quoted(detail.type);
  w.ch(',');
  w.key("category");
  w.quoted(detail.category);
  w.ch(',');
  w.key("sensitive");
  w.boolean(detail.sensitive);
  if (detail.sensitive) {
    w.ch(',');
    w.key("has_value");
    w.boolean(detail.hasValue);
  } else if (same(detail.type, "toggle")) {
    w.ch(',');
    w.key("value");
    w.boolean(detail.boolValue);
  } else if (same(detail.type, "string")) {
    w.ch(',');
    w.key("value");
    w.quoted(detail.stringValue);
  } else {
    w.ch(',');
    w.key("value");
    w.num(detail.intValue);
  }
  if (same(detail.type, "value")) {
    w.ch(',');
    w.key("min");
    w.num(detail.min);
    w.ch(',');
    w.key("max");
    w.num(detail.max);
    w.ch(',');
    w.key("step");
    w.num(detail.step);
  }
  if (same(detail.type, "enum")) {
    w.ch(',');
    w.key("option_count");
    w.num(detail.optionCount);
    w.ch(',');
    w.key("options_truncated");
    w.boolean(detail.optionsTruncated);
    w.ch(',');
    writeCustomOptions(w, detail);
  }
  if (includeChanged) {
    w.ch(',');
    w.key("changed");
    w.boolean(changed);
  }
  if (w.finish() == 0) return false;
  out.hasCustomResult = true;
  return true;
}

}  // namespace

void TwinExecutor::configure(const char* deviceId, const char* bootId, OutboundSink sink) {
  copyAscii(deviceId_, sizeof(deviceId_), deviceId);
  copyAscii(bootId_, sizeof(bootId_), bootId);
  sink_ = sink;
  queueCount_ = 0;
  active_ = false;
  activeJob_ = CommandJob{};
  activeReq_ = NavigationRequest{};
  activeStartedVersion_ = 0;
  activeStartSettledFrames_ = 0;
  activeBookId_[0] = '\0';
  for (auto& ce : cache_) ce = CacheEntry{};
  cacheNext_ = 0;
  lastLocalInputSeq_ = localInputSequence();
}

void TwinExecutor::resetBoot(const char* bootId) {
  copyAscii(bootId_, sizeof(bootId_), bootId);
  queueCount_ = 0;
  active_ = false;
  activeJob_ = CommandJob{};
  activeReq_ = NavigationRequest{};
  activeStartedVersion_ = 0;
  activeStartSettledFrames_ = 0;
  activeBookId_[0] = '\0';
  for (auto& ce : cache_) ce = CacheEntry{};
  cacheNext_ = 0;
  lastLocalInputSeq_ = localInputSequence();
}

bool TwinExecutor::readerScreenOk(const char* screen) {
  if (screen == nullptr) return false;
  return same(screen, "reader") || (std::strncmp(screen, "reader.", 7) == 0);
}

uint32_t TwinExecutor::signatureFor(const CommandRequestMsg& r) {
  uint32_t h = 2166136261u;
  auto mixByte = [&h](uint8_t b) {
    h ^= b;
    h *= 16777619u;
  };
  auto mixStr = [&](const char* s) {
    if (s == nullptr) return;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p != '\0'; ++p) mixByte(*p);
    mixByte(0);
  };
  auto mixI64 = [&](int64_t v) {
    const uint64_t u = static_cast<uint64_t>(v);
    for (int i = 0; i < 8; ++i) mixByte(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
  };
  mixStr(r.action);
  mixByte(static_cast<uint8_t>(r.paramsSeen));
  mixByte(static_cast<uint8_t>(r.paramsIsObject));
  mixByte(static_cast<uint8_t>(r.paramsMalformed));
  mixByte(static_cast<uint8_t>(r.paramsHasUnknownKey));
  mixByte(static_cast<uint8_t>(r.count.type));
  mixByte(static_cast<uint8_t>(r.count.numberInvalid));
  mixI64(r.count.intValue);
  mixByte(static_cast<uint8_t>(r.page.type));
  mixByte(static_cast<uint8_t>(r.page.numberInvalid));
  mixI64(r.page.intValue);
  mixByte(static_cast<uint8_t>(r.index.type));
  mixByte(static_cast<uint8_t>(r.index.numberInvalid));
  mixI64(r.index.intValue);
  auto mixParam = [&](const ParamValue& p) {
    mixByte(static_cast<uint8_t>(p.type));
    mixByte(static_cast<uint8_t>(p.numberInvalid));
    mixI64(p.intValue);
  };
  mixParam(r.target);
  mixParam(r.item);
  mixParam(r.key);
  mixParam(r.value);
  mixParam(r.category);
  mixParam(r.query);
  mixStr(r.targetValue);
  mixStr(r.itemValue);
  mixStr(r.keyValue);
  mixStr(r.valueString);
  mixStr(r.categoryValue);
  mixStr(r.queryValue);
  mixByte(static_cast<uint8_t>(r.paramsOverflow));
  return h;
}

void TwinExecutor::resultSummaryFromState(const StateData& data, CommandResultSummary& out) {
  out = CommandResultSummary{};
  out.hasScreen = true;
  copyUtf8(out.screen, sizeof(out.screen), data.reader.screen);
  out.hasPageIndex = true;
  out.pageIndex = data.reader.pageIndex;
  out.hasPageCount = true;
  out.pageCount = data.reader.pageCount;
}

const char* TwinExecutor::errorCodeForUiStatus(UiActionStatus status) {
  switch (status) {
    case UiActionStatus::Ok:
      return "";
    case UiActionStatus::InvalidParams:
      return kErrInvalidParams;
    case UiActionStatus::OutOfRange:
      return kErrOutOfRange;
    case UiActionStatus::NotAvailable:
    default:
      return kErrNotAvailable;
  }
}

const char* TwinExecutor::errorMessageForUiStatus(UiActionStatus status) {
  switch (status) {
    case UiActionStatus::Ok:
      return "";
    case UiActionStatus::InvalidParams:
      return "invalid ui parameters";
    case UiActionStatus::OutOfRange:
      return "index or page is outside the available range";
    case UiActionStatus::NotAvailable:
    default:
      return "screen or menu is not available";
  }
}

const char* TwinExecutor::errorCodeForSettingStatus(SettingStatus status) {
  switch (status) {
    case SettingStatus::Ok:
      return "";
    case SettingStatus::InvalidParams:
      return kErrInvalidParams;
    case SettingStatus::OutOfRange:
      return kErrOutOfRange;
    case SettingStatus::ReadOnly:
    case SettingStatus::NotFound:
    default:
      return kErrNotAvailable;
  }
}

const char* TwinExecutor::errorMessageForSettingStatus(SettingStatus status) {
  switch (status) {
    case SettingStatus::Ok:
      return "";
    case SettingStatus::InvalidParams:
      return "invalid setting value or parameters";
    case SettingStatus::OutOfRange:
      return "setting value is outside the allowed range";
    case SettingStatus::ReadOnly:
      return "setting is read-only";
    case SettingStatus::NotFound:
    default:
      return "setting not found";
  }
}

TwinExecutor::CacheEntry* TwinExecutor::findCache(const char* commandId) {
  if (commandId == nullptr || commandId[0] == '\0') return nullptr;
  for (auto& ce : cache_) {
    if (ce.valid && same(ce.commandId, commandId)) return &ce;
  }
  return nullptr;
}

TwinExecutor::CacheEntry* TwinExecutor::allocCache(const char* commandId) {
  (void)commandId;
  // Prefer an unused slot, then the next terminal slot (never evict an
  // accepted/active command).
  for (auto& ce : cache_) {
    if (!ce.valid) return &ce;
  }
  for (size_t i = 0; i < kCacheSize; ++i) {
    const size_t idx = (cacheNext_ + i) % kCacheSize;
    if (cache_[idx].phase == CachePhase::Terminal) {
      cacheNext_ = static_cast<uint8_t>((idx + 1) % kCacheSize);
      return &cache_[idx];
    }
  }
  return nullptr;
}

void TwinExecutor::updateCacheActive(const CommandJob& job, int64_t startedVersion) {
  CacheEntry* ce = findCache(job.commandId);
  if (ce == nullptr) return;
  ce->phase = CachePhase::Active;
  ce->startedVersion = startedVersion;
}

void TwinExecutor::updateCacheTerminal(const CommandJob& job, const char* status, const char* errorCode,
                                       const char* errorMessage, int64_t startedVersion, int64_t completedVersion,
                                       const CommandResultSummary* result) {
  CacheEntry* ce = findCache(job.commandId);
  if (ce == nullptr) return;
  ce->phase = CachePhase::Terminal;
  copyAscii(ce->status, sizeof(ce->status), status);
  copyUtf8(ce->errorCode, sizeof(ce->errorCode), errorCode != nullptr ? errorCode : "");
  copyUtf8(ce->errorMessage, sizeof(ce->errorMessage), errorMessage != nullptr ? errorMessage : "");
  ce->startedVersion = startedVersion;
  ce->completedVersion = completedVersion;
  if (result != nullptr)
    ce->result = *result;
  else
    ce->result = CommandResultSummary{};
}

void TwinExecutor::sendRaw(size_t len) {
  if (len > 0 && sink_.send != nullptr) sink_.send(sink_.ctx, txBuf_, len);
}

void TwinExecutor::sendAccepted(const CommandJob& job, int64_t stateVersion) {
  const size_t n = buildCommandAccepted(txBuf_, sizeof(txBuf_), deviceId_, job.commandId, job.taskId, stateVersion);
  sendRaw(n);
}

void TwinExecutor::sendProgress(const CommandJob& job, const char* stage, int64_t stateVersion) {
  const size_t n = buildCommandProgress(txBuf_, sizeof(txBuf_), job.commandId, job.taskId, stage, stateVersion);
  sendRaw(n);
}

void TwinExecutor::beginSyncCommand(CommandJob& job, TwinState& state) {
  job.acceptedStateVersion = state.version();
  CacheEntry* ce = allocCache(job.commandId);
  if (ce != nullptr) {
    *ce = CacheEntry{};
    ce->valid = true;
    ce->phase = CachePhase::Active;
    ce->signature = job.signature;
    copyAscii(ce->commandId, sizeof(ce->commandId), job.commandId);
    copyAscii(ce->taskId, sizeof(ce->taskId), job.taskId);
    ce->acceptedVersion = state.version();
  }
  sendAccepted(job, state.version());
}

void TwinExecutor::finishSyncCommand(const CommandJob& job, const char* status, const char* errorCode,
                                     const char* errorMessage, const CommandResultSummary& result, TwinState& state) {
  updateCacheTerminal(job, status, errorCode, errorMessage, job.acceptedStateVersion, state.version(), &result);
  sendResult(job.commandId, job.taskId, status, job.acceptedStateVersion, state.version(), result,
             errorCode != nullptr ? errorCode : "", errorMessage != nullptr ? errorMessage : "");
}

void TwinExecutor::sendRejected(const char* commandId, const char* taskId, int64_t stateVersion, const char* code,
                                const char* message, uint32_t signature, bool cacheIt) {
  const size_t n =
      buildCommandRejected(txBuf_, sizeof(txBuf_), deviceId_, bootId_, commandId, taskId, stateVersion, code, message);
  sendRaw(n);
  if (cacheIt) {
    CacheEntry* ce = allocCache(commandId);
    if (ce != nullptr) {
      *ce = CacheEntry{};
      ce->valid = true;
      ce->phase = CachePhase::Terminal;
      ce->signature = signature;
      copyAscii(ce->commandId, sizeof(ce->commandId), commandId);
      copyAscii(ce->taskId, sizeof(ce->taskId), taskId);
      copyAscii(ce->status, sizeof(ce->status), "rejected");
      copyUtf8(ce->errorCode, sizeof(ce->errorCode), code != nullptr ? code : "");
      copyUtf8(ce->errorMessage, sizeof(ce->errorMessage), message != nullptr ? message : "");
      ce->startedVersion = stateVersion;
      ce->completedVersion = stateVersion;
    }
  }
}

void TwinExecutor::sendResult(const char* commandId, const char* taskId, const char* status, int64_t startedVersion,
                              int64_t completedVersion, const CommandResultSummary& result, const char* errorCode,
                              const char* errorMessage) {
  CommandErrorInfo err{};
  const CommandErrorInfo* errPtr = nullptr;
  if (errorCode != nullptr && errorCode[0] != '\0') {
    copyUtf8(err.code, sizeof(err.code), errorCode);
    copyUtf8(err.message, sizeof(err.message), errorMessage != nullptr ? errorMessage : "");
    errPtr = &err;
  }
  const size_t n = buildCommandResult(txBuf_, sizeof(txBuf_), deviceId_, bootId_, commandId, taskId, status,
                                      startedVersion, completedVersion, result, errPtr);
  sendRaw(n);
}

bool TwinExecutor::validate(const CommandRequestMsg& request, int64_t nowMs, int64_t receivedAtMs,
                            const StateData& data, int64_t stateVersion, CommandJob& job, const char*& code,
                            const char*& message) const {
  (void)data;
  job.action = parseAction(request.action);
  if (request.hasUnknownField) {
    code = kErrBadProtocol;
    message = "unknown command field";
    return false;
  }
  if (deviceId_[0] != '\0' && !same(request.deviceId, deviceId_)) {
    code = kErrDeviceNotAllowed;
    message = "command is addressed to another device";
    return false;
  }
  if (job.action == Action::Unknown) {
    code = kErrUnsupportedAction;
    message = "unsupported action";
    return false;
  }
  if ((job.action == Action::OpenApp || job.action == Action::ReaderMenu) && !isSupportedOpenAction(request.action)) {
    code = kErrUnsupportedAction;
    message = "unsupported action";
    return false;
  }
  if (!isPriorityValid(request.priority)) {
    code = kErrInvalidParams;
    message = "invalid priority";
    return false;
  }
  if (request.requiresConfirmation) {
    code = kErrConfirmationRequired;
    message = "command requires confirmation";
    return false;
  }
  if (request.expiresInMs <= 0 || request.expiresInMs > kMaxExpiresMs) {
    code = kErrInvalidParams;
    message = "invalid expires_in_ms";
    return false;
  }
  if (!request.paramsSeen || !request.paramsIsObject || request.paramsMalformed || request.paramsHasUnknownKey) {
    code = kErrInvalidParams;
    message = "params must be an object with supported keys";
    return false;
  }
  if (request.paramsOverflow) {
    code = kErrInvalidParams;
    message = "parameter string is too long";
    return false;
  }

  job.count = 1;
  job.page = 0;
  job.mediaIndex = 0;
  const auto missing = ParamValue::Type::Missing;
  const auto isStrictInt = [](const ParamValue& p) { return p.type == ParamValue::Type::Int && !p.numberInvalid; };
  const auto hasExtraParams = [&request, missing]() {
    return request.target.type != missing || request.item.type != missing || request.key.type != missing ||
           request.value.type != missing || request.category.type != missing;
  };
  const auto hasAnyParams = [&request, missing]() {
    return request.count.type != missing || request.page.type != missing || request.index.type != missing ||
           request.target.type != missing || request.item.type != missing || request.key.type != missing ||
           request.value.type != missing || request.category.type != missing || request.query.type != missing;
  };
  const auto parsePageCount = [&](int32_t& pageOut, uint32_t& countOut, int32_t maxCount) {
    pageOut = 1;
    countOut = static_cast<uint32_t>(maxCount);
    if (request.page.type != missing) {
      if (!isStrictInt(request.page) || request.page.intValue < 1 || request.page.intValue > 1000) {
        code = kErrInvalidParams;
        message = "page must be an integer between 1 and 1000";
        return false;
      }
      pageOut = static_cast<int32_t>(request.page.intValue);
    }
    if (request.count.type != missing) {
      if (!isStrictInt(request.count) || request.count.intValue < 1 || request.count.intValue > maxCount) {
        code = kErrInvalidParams;
        message = "count is outside the supported range";
        return false;
      }
      countOut = static_cast<uint32_t>(request.count.intValue);
    }
    return true;
  };
  switch (job.action) {
    case Action::GetState:
    case Action::TtsStop:
    case Action::OpenCalendar:
    case Action::GoHome:
    case Action::OpenApp:
    case Action::ReaderMenu:
      if (hasAnyParams()) {
        code = kErrInvalidParams;
        message = "action takes no parameters";
        return false;
      }
      break;
    case Action::NextPage:
    case Action::PreviousPage:
      if (request.page.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter page";
        return false;
      }
      if (request.index.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter index";
        return false;
      }
      if (request.query.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter query";
        return false;
      }
      if (hasExtraParams()) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      job.count = 1;
      if (request.count.type != missing) {
        if (!isStrictInt(request.count) || request.count.intValue < 1 || request.count.intValue > 20) {
          code = kErrInvalidParams;
          message = "count must be an integer between 1 and 20";
          return false;
        }
        job.count = static_cast<uint32_t>(request.count.intValue);
      }
      break;
    case Action::GotoPage:
      if (request.count.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter count";
        return false;
      }
      if (request.index.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter index";
        return false;
      }
      if (request.query.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter query";
        return false;
      }
      if (hasExtraParams()) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      if (!isStrictInt(request.page) || request.page.intValue < 1 || request.page.intValue > 1000000) {
        code = kErrInvalidParams;
        message = "page must be a positive integer";
        return false;
      }
      job.page = static_cast<uint32_t>(request.page.intValue);
      break;
    case Action::MediaPlay: {
      if (request.count.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter count";
        return false;
      }
      if (request.page.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter page";
        return false;
      }
      if (hasExtraParams()) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      job.mediaIndex = 0;
      job.hasQuery = false;
      job.query[0] = '\0';
      const bool hasIndex = request.index.type != missing;
      const bool hasQuery = request.query.type != missing;
      if (hasIndex && hasQuery) {
        code = kErrInvalidParams;
        message = "provide exactly one of index or query";
        return false;
      }
      if (hasQuery) {
        if (request.query.type != ParamValue::Type::String || !validUtf8Query(request.queryValue)) {
          code = kErrInvalidParams;
          message = "query must be a non-empty UTF-8 string";
          return false;
        }
        job.hasQuery = true;
        copyUtf8(job.query, sizeof(job.query), request.queryValue);
        job.mediaIndex = -1;
      } else if (hasIndex) {
        if (!isStrictInt(request.index) || request.index.intValue < 0 || request.index.intValue > 127) {
          code = kErrInvalidParams;
          message = "index must be an integer between 0 and 127";
          return false;
        }
        job.mediaIndex = static_cast<int32_t>(request.index.intValue);
      }
      break;
    }
    case Action::OpenBook: {
      if (request.count.type != missing || request.page.type != missing || request.index.type != missing ||
          hasExtraParams()) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      if (request.query.type != ParamValue::Type::String || !validUtf8Query(request.queryValue)) {
        code = kErrInvalidParams;
        message = "query must be a non-empty UTF-8 string";
        return false;
      }
      job.hasQuery = true;
      copyUtf8(job.query, sizeof(job.query), request.queryValue);
      break;
    }
    case Action::UiList: {
      if (request.index.type != missing || request.query.type != missing || hasExtraParams()) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      int32_t page = 1;
      uint32_t count = static_cast<uint32_t>(Limit::kUiPageMaxItems);
      if (!parsePageCount(page, count, static_cast<int32_t>(Limit::kUiPageMaxItems))) return false;
      job.page = static_cast<uint32_t>(page);
      job.count = count;
      break;
    }
    case Action::UiOpen:
      if (request.count.type != missing || request.page.type != missing || request.index.type != missing ||
          request.item.type != missing || request.key.type != missing || request.value.type != missing ||
          request.category.type != missing || request.query.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      if (request.target.type != ParamValue::Type::String || !validParamToken(request.targetValue)) {
        code = kErrInvalidParams;
        message = "target must be a non-empty identifier";
        return false;
      }
      copyUtf8(job.target, sizeof(job.target), request.targetValue);
      break;
    case Action::UiSelect: {
      if (request.count.type != missing || request.page.type != missing || request.target.type != missing ||
          request.key.type != missing || request.value.type != missing || request.category.type != missing ||
          request.query.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      const bool hasItem = request.item.type == ParamValue::Type::String && request.itemValue[0] != '\0';
      const bool hasIndex = request.index.type != missing;
      if (request.item.type != missing && !hasItem) {
        code = kErrInvalidParams;
        message = "item must be a non-empty identifier";
        return false;
      }
      if (hasItem == hasIndex) {
        code = kErrInvalidParams;
        message = "provide exactly one of item or index";
        return false;
      }
      if (hasItem) {
        if (!validParamToken(request.itemValue)) {
          code = kErrInvalidParams;
          message = "item must be a non-empty identifier";
          return false;
        }
        job.hasItem = true;
        copyUtf8(job.item, sizeof(job.item), request.itemValue);
      } else {
        if (!isStrictInt(request.index) || request.index.intValue < 0 || request.index.intValue > 1000) {
          code = kErrInvalidParams;
          message = "index must be a non-negative integer";
          return false;
        }
        job.hasIndex = true;
        job.index = static_cast<int32_t>(request.index.intValue);
      }
      break;
    }
    case Action::UiBack:
      if (hasAnyParams()) {
        code = kErrInvalidParams;
        message = "action takes no parameters";
        return false;
      }
      break;
    case Action::SettingsList: {
      if (request.index.type != missing || request.target.type != missing || request.item.type != missing ||
          request.key.type != missing || request.value.type != missing || request.query.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      if (request.category.type != missing) {
        if (request.category.type != ParamValue::Type::String ||
            (request.categoryValue[0] != '\0' && !validParamToken(request.categoryValue))) {
          code = kErrInvalidParams;
          message = "category must be an identifier";
          return false;
        }
        copyUtf8(job.category, sizeof(job.category), request.categoryValue);
      }
      int32_t page = 1;
      uint32_t count = static_cast<uint32_t>(Limit::kUiPageMaxItems);
      if (!parsePageCount(page, count, static_cast<int32_t>(Limit::kUiPageMaxItems))) return false;
      job.page = static_cast<uint32_t>(page);
      job.count = count;
      break;
    }
    case Action::SettingsGet:
      if (request.count.type != missing || request.page.type != missing || request.index.type != missing ||
          request.target.type != missing || request.item.type != missing || request.value.type != missing ||
          request.category.type != missing || request.query.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      if (request.key.type != ParamValue::Type::String || !validParamToken(request.keyValue)) {
        code = kErrInvalidParams;
        message = "key must be a non-empty identifier";
        return false;
      }
      copyUtf8(job.key, sizeof(job.key), request.keyValue);
      break;
    case Action::SettingsSet:
      if (request.count.type != missing || request.page.type != missing || request.index.type != missing ||
          request.target.type != missing || request.item.type != missing || request.category.type != missing ||
          request.query.type != missing) {
        code = kErrInvalidParams;
        message = "unknown parameter";
        return false;
      }
      if (request.key.type != ParamValue::Type::String || !validParamToken(request.keyValue)) {
        code = kErrInvalidParams;
        message = "key must be a non-empty identifier";
        return false;
      }
      if (request.value.type == missing || request.value.type == ParamValue::Type::Null ||
          request.value.type == ParamValue::Type::Other ||
          (request.value.type == ParamValue::Type::Int && request.value.numberInvalid)) {
        code = kErrInvalidParams;
        message = "value must be a boolean, integer or string";
        return false;
      }
      copyUtf8(job.key, sizeof(job.key), request.keyValue);
      job.value = request.value;
      if (request.value.type == ParamValue::Type::String) {
        copyUtf8(job.valueString, sizeof(job.valueString), request.valueString);
      }
      break;
    case Action::Unknown:
      break;
  }

  if (job.action != Action::TtsStop) {
    if (!same(request.bootId, bootId_)) {
      code = kErrBootMismatch;
      message = "command boot_id does not match this device boot";
      return false;
    }
  }
  if (nowMs > receivedAtMs + request.expiresInMs) {
    code = kErrCommandExpired;
    message = "command TTL expired before execution";
    return false;
  }
  // App navigation is idempotent and may follow a voice command while the
  // overlay's state is still settling, so it skips the exact-version gate.
  const bool versionFree =
      job.action == Action::TtsStop || job.action == Action::MediaPlay || job.action == Action::OpenCalendar ||
      job.action == Action::GoHome || job.action == Action::OpenBook || job.action == Action::OpenApp ||
      job.action == Action::ReaderMenu || job.action == Action::UiList || job.action == Action::UiOpen ||
      job.action == Action::UiSelect || job.action == Action::UiBack || job.action == Action::SettingsList ||
      job.action == Action::SettingsGet || job.action == Action::SettingsSet;
  if (!versionFree && request.expectedStateVersion != stateVersion) {
    code = kErrStaleState;
    message = "expected_state_version does not match current state";
    return false;
  }
  job.expectedStateVersion = request.expectedStateVersion;
  job.receivedAtMs = receivedAtMs;
  job.deadlineMs = receivedAtMs + request.expiresInMs;
  return true;
}

bool TwinExecutor::validateReaderPreconditions(const CommandJob& job, const StateData& data, const char*& code,
                                               const char*& message, uint32_t& targetPage) const {
  if (!isNavigation(job.action)) return true;
  if (!readerScreenOk(data.reader.screen)) {
    code = kErrNotAvailable;
    message = "device is not in the reader";
    return false;
  }
  if (data.reader.pageIndex == 0 || data.reader.pageCount == 0) {
    code = kErrNotAvailable;
    message = "reader has no open page";
    return false;
  }
  if (data.reader.pageIndex > data.reader.pageCount) {
    code = kErrNotAvailable;
    message = "reader page state is inconsistent";
    return false;
  }
  uint64_t target = 0;
  if (job.action == Action::NextPage) {
    target = static_cast<uint64_t>(data.reader.pageIndex) + job.count;
    if (target > data.reader.pageCount) {
      code = kErrOutOfRange;
      message = "target page is outside the current page range";
      return false;
    }
  } else if (job.action == Action::PreviousPage) {
    if (job.count >= data.reader.pageIndex) {
      code = kErrOutOfRange;
      message = "target page is outside the current page range";
      return false;
    }
    target = static_cast<uint64_t>(data.reader.pageIndex) - job.count;
  } else {
    if (job.page > data.reader.pageCount) {
      code = kErrOutOfRange;
      message = "target page is outside the current page range";
      return false;
    }
    target = job.page;
  }
  targetPage = static_cast<uint32_t>(target);
  return true;
}

void TwinExecutor::submit(const CommandRequestMsg& request, int64_t receivedAtMs, int64_t nowMs, TwinState& state,
                          TwinHost& host) {
  const uint32_t signature = signatureFor(request);

  if (CacheEntry* existing = findCache(request.commandId)) {
    if (existing->signature == signature) {
      if (existing->phase == CachePhase::Queued || existing->phase == CachePhase::Active) {
        const size_t n = buildCommandAccepted(txBuf_, sizeof(txBuf_), deviceId_, existing->commandId, existing->taskId,
                                              existing->acceptedVersion);
        sendRaw(n);
      } else if (same(existing->status, "rejected")) {
        const size_t n =
            buildCommandRejected(txBuf_, sizeof(txBuf_), deviceId_, bootId_, existing->commandId, existing->taskId,
                                 existing->completedVersion, existing->errorCode, existing->errorMessage);
        sendRaw(n);
      } else {
        CommandErrorInfo err{};
        const CommandErrorInfo* errPtr = nullptr;
        if (existing->errorCode[0] != '\0') {
          copyUtf8(err.code, sizeof(err.code), existing->errorCode);
          copyUtf8(err.message, sizeof(err.message), existing->errorMessage);
          errPtr = &err;
        }
        const size_t n = buildCommandResult(txBuf_, sizeof(txBuf_), deviceId_, bootId_, existing->commandId,
                                            existing->taskId, existing->status, existing->startedVersion,
                                            existing->completedVersion, existing->result, errPtr);
        sendRaw(n);
      }
      return;
    }
    sendRejected(request.commandId, request.taskId, state.version(), kErrDuplicateCommand,
                 "command_id was already used with a different action/params", signature, false);
    return;
  }

  CommandJob& job = jobScratch_;
  job = CommandJob{};
  copyAscii(job.commandId, sizeof(job.commandId), request.commandId);
  copyAscii(job.taskId, sizeof(job.taskId), request.taskId);
  job.signature = signature;
  const char* code = nullptr;
  const char* message = nullptr;
  if (!validate(request, nowMs, receivedAtMs, state.data(), state.version(), job, code, message)) {
    sendRejected(request.commandId, request.taskId, state.version(), code, message, signature, true);
    return;
  }

  uint32_t targetPage = 0;
  if (isNavigation(job.action)) {
    if (!validateReaderPreconditions(job, state.data(), code, message, targetPage)) {
      sendRejected(request.commandId, request.taskId, state.version(), code, message, signature, true);
      return;
    }
  }

  if (job.action == Action::TtsStop) {
    preemptAll("emergency_stop", nowMs, state, host);
    job.acceptedStateVersion = state.version();
    CacheEntry* ce = allocCache(job.commandId);
    if (ce != nullptr) {
      *ce = CacheEntry{};
      ce->valid = true;
      ce->phase = CachePhase::Active;
      ce->signature = signature;
      copyAscii(ce->commandId, sizeof(ce->commandId), job.commandId);
      copyAscii(ce->taskId, sizeof(ce->taskId), job.taskId);
      ce->acceptedVersion = state.version();
    }
    sendAccepted(job, state.version());
    if (host.twinStopPlayback()) hostTouched_ = true;
    CommandResultSummary& summary = summaryScratch_;
    summary = CommandResultSummary{};
    updateCacheTerminal(job, "succeeded", "", "", state.version(), state.version(), &summary);
    sendResult(job.commandId, job.taskId, "succeeded", state.version(), state.version(), summary, "", "");
    return;
  }

  if (job.action == Action::OpenCalendar || job.action == Action::GoHome || job.action == Action::OpenApp ||
      job.action == Action::ReaderMenu) {
    preemptAll("navigation_override", nowMs, state, host);
    job.acceptedStateVersion = state.version();
    CacheEntry* ce = allocCache(job.commandId);
    if (ce != nullptr) {
      *ce = CacheEntry{};
      ce->valid = true;
      ce->phase = CachePhase::Active;
      ce->signature = signature;
      copyAscii(ce->commandId, sizeof(ce->commandId), job.commandId);
      copyAscii(ce->taskId, sizeof(ce->taskId), job.taskId);
      ce->acceptedVersion = state.version();
    }
    sendAccepted(job, state.version());
    bool ok = false;
    if (job.action == Action::OpenCalendar) {
      ok = host.twinOpenCalendar();
    } else if (job.action == Action::GoHome) {
      ok = host.twinGoHome();
    } else {
      ok = host.twinOpenAction(request.action);
    }
    if (ok) hostTouched_ = true;
    if (!ok) {
      failAcceptedJob(job, kErrNotAvailable, "device cannot open that screen now", nowMs, state);
      return;
    }
    CommandResultSummary& summary = summaryScratch_;
    summary = CommandResultSummary{};
    updateCacheTerminal(job, "succeeded", "", "", state.version(), state.version(), &summary);
    sendResult(job.commandId, job.taskId, "succeeded", state.version(), state.version(), summary, "", "");
    return;
  }

  if (job.action == Action::OpenBook) {
    preemptAll("navigation_override", nowMs, state, host);
    job.acceptedStateVersion = state.version();
    CacheEntry* ce = allocCache(job.commandId);
    if (ce != nullptr) {
      *ce = CacheEntry{};
      ce->valid = true;
      ce->phase = CachePhase::Active;
      ce->signature = signature;
      copyAscii(ce->commandId, sizeof(ce->commandId), job.commandId);
      copyAscii(ce->taskId, sizeof(ce->taskId), job.taskId);
      ce->acceptedVersion = state.version();
    }
    sendAccepted(job, state.version());
    BookOpenInfo info{};
    const BookOpenStatus status = host.twinOpenBook(job.query, info);
    CommandResultSummary& summary = summaryScratch_;
    summary = CommandResultSummary{};
    summary.hasQuery = true;
    copyUtf8(summary.query, sizeof(summary.query), job.query);
    if (info.bookTitle[0] != '\0') {
      summary.hasBookTitle = true;
      copyUtf8(summary.bookTitle, sizeof(summary.bookTitle), info.bookTitle);
    }
    if (status == BookOpenStatus::Ok) {
      hostTouched_ = true;
      updateCacheTerminal(job, "succeeded", "", "", state.version(), state.version(), &summary);
      sendResult(job.commandId, job.taskId, "succeeded", state.version(), state.version(), summary, "", "");
      return;
    }
    const bool notFound = status == BookOpenStatus::NotFound;
    const char* errCode = notFound ? kErrNotFound : kErrNotAvailable;
    const char* errMsg = notFound ? "no matching local book" : "device cannot open that book now";
    updateCacheTerminal(job, "failed", errCode, errMsg, state.version(), state.version(), &summary);
    sendResult(job.commandId, job.taskId, "failed", state.version(), state.version(), summary, errCode, errMsg);
    return;
  }

  if (job.action == Action::MediaPlay) {
    preemptAll("navigation_override", nowMs, state, host);
    job.acceptedStateVersion = state.version();
    CacheEntry* ce = allocCache(job.commandId);
    if (ce != nullptr) {
      *ce = CacheEntry{};
      ce->valid = true;
      ce->phase = CachePhase::Active;
      ce->signature = signature;
      copyAscii(ce->commandId, sizeof(ce->commandId), job.commandId);
      copyAscii(ce->taskId, sizeof(ce->taskId), job.taskId);
      ce->acceptedVersion = state.version();
    }
    sendAccepted(job, state.version());

    MediaPlayInfo info{};
    info.trackIndex = job.hasQuery ? -1 : job.mediaIndex;
    const MediaPlayStatus status =
        job.hasQuery ? host.twinMediaPlayQuery(job.query, info) : host.twinMediaPlay(job.mediaIndex, info);
    CommandResultSummary& summary = summaryScratch_;
    summary = CommandResultSummary{};
    if (job.hasQuery) {
      summary.hasQuery = true;
      copyUtf8(summary.query, sizeof(summary.query), job.query);
    }
    if (info.trackTitle[0] != '\0') {
      summary.hasTrackTitle = true;
      copyUtf8(summary.trackTitle, sizeof(summary.trackTitle), info.trackTitle);
    }
    if (info.trackIndex >= 0) {
      summary.hasTrackIndex = true;
      summary.trackIndex = info.trackIndex;
    }
    if (info.hasTrackCount) {
      summary.hasTrackCount = true;
      summary.trackCount = info.trackCount;
    }
    if (status == MediaPlayStatus::Ok) {
      hostTouched_ = true;
      updateCacheTerminal(job, "succeeded", "", "", state.version(), state.version(), &summary);
      sendResult(job.commandId, job.taskId, "succeeded", state.version(), state.version(), summary, "", "");
      return;
    }
    if (!summary.hasTrackIndex && job.mediaIndex >= 0) {
      summary.hasTrackIndex = true;
      summary.trackIndex = job.mediaIndex;
    }
    const char* errCode = kErrNotAvailable;
    const char* errMsg = "no playable music is available";
    if (status == MediaPlayStatus::OutOfRange) {
      errCode = kErrOutOfRange;
      errMsg = "requested track index is outside the music library";
    } else if (status == MediaPlayStatus::NotFound) {
      errCode = kErrNotFound;
      errMsg = "no matching track in the music library";
    }
    updateCacheTerminal(job, "failed", errCode, errMsg, state.version(), state.version(), &summary);
    sendResult(job.commandId, job.taskId, "failed", state.version(), state.version(), summary, errCode, errMsg);
    return;
  }

  if (job.action == Action::GetState) {
    job.acceptedStateVersion = state.version();
    CacheEntry* ce = allocCache(job.commandId);
    if (ce != nullptr) {
      *ce = CacheEntry{};
      ce->valid = true;
      ce->phase = CachePhase::Active;
      ce->signature = signature;
      copyAscii(ce->commandId, sizeof(ce->commandId), job.commandId);
      copyAscii(ce->taskId, sizeof(ce->taskId), job.taskId);
      ce->acceptedVersion = state.version();
    }
    sendAccepted(job, state.version());
    CommandResultSummary& summary = summaryScratch_;
    summary = CommandResultSummary{};
    resultSummaryFromState(state.data(), summary);
    updateCacheTerminal(job, "succeeded", "", "", state.version(), state.version(), &summary);
    sendResult(job.commandId, job.taskId, "succeeded", state.version(), state.version(), summary, "", "");
    return;
  }

  if (job.action == Action::UiList || job.action == Action::UiOpen || job.action == Action::UiSelect ||
      job.action == Action::UiBack || job.action == Action::SettingsList || job.action == Action::SettingsGet ||
      job.action == Action::SettingsSet) {
    if (job.action == Action::UiOpen || job.action == Action::UiSelect || job.action == Action::UiBack) {
      preemptAll("ui_override", nowMs, state, host);
    }
    beginSyncCommand(job, state);
    CommandResultSummary& summary = summaryScratch_;
    summary = CommandResultSummary{};
    const char* errCode = nullptr;
    const char* errMsg = nullptr;
    bool ok = false;
    bool payloadError = false;

    if (job.action == Action::UiList) {
      UiListPage& page = uiPageScratch_;
      page = UiListPage{};
      page.page = static_cast<int32_t>(job.page);
      page.count = static_cast<int32_t>(job.count);
      const UiActionStatus st = host.twinUiList(static_cast<int32_t>(job.page), static_cast<int32_t>(job.count), page);
      if (st == UiActionStatus::Ok) {
        if (buildUiListResult(page, summary)) {
          ok = true;
        } else {
          payloadError = true;
        }
      } else {
        errCode = errorCodeForUiStatus(st);
        errMsg = errorMessageForUiStatus(st);
      }
    } else if (job.action == Action::UiOpen || job.action == Action::UiSelect || job.action == Action::UiBack) {
      UiActionStatus st = UiActionStatus::NotAvailable;
      if (job.action == Action::UiOpen) {
        st = host.twinUiOpen(job.target);
      } else if (job.action == Action::UiSelect) {
        st = host.twinUiSelect(job.item, job.hasItem, job.index, job.hasIndex);
      } else {
        st = host.twinUiBack();
      }
      if (st == UiActionStatus::Ok) {
        hostTouched_ = true;
        UiInfo info{};
        if (!host.twinUiInfo(info) || buildUiInfoResult(info, summary)) {
          ok = true;
        } else {
          payloadError = true;
        }
      } else {
        errCode = errorCodeForUiStatus(st);
        errMsg = errorMessageForUiStatus(st);
      }
    } else if (job.action == Action::SettingsList) {
      SettingListPage& page = settingPageScratch_;
      page = SettingListPage{};
      page.page = static_cast<int32_t>(job.page);
      page.count = static_cast<int32_t>(job.count);
      const SettingStatus st =
          host.twinSettingsList(job.category, static_cast<int32_t>(job.page), static_cast<int32_t>(job.count), page);
      if (st == SettingStatus::Ok) {
        if (buildSettingListResult(page, summary)) {
          ok = true;
        } else {
          payloadError = true;
        }
      } else {
        errCode = errorCodeForSettingStatus(st);
        errMsg = errorMessageForSettingStatus(st);
      }
    } else if (job.action == Action::SettingsGet) {
      SettingDetailInfo& detail = settingDetailScratch_;
      detail = SettingDetailInfo{};
      const SettingStatus st = host.twinSettingsGet(job.key, detail);
      if (st == SettingStatus::Ok) {
        if (buildSettingDetailResult(detail, false, false, summary)) {
          ok = true;
        } else {
          payloadError = true;
        }
      } else {
        errCode = errorCodeForSettingStatus(st);
        errMsg = errorMessageForSettingStatus(st);
      }
    } else {  // SettingsSet
      SettingValueRef ref{};
      ref.type = job.value.type;
      ref.intValue = job.value.intValue;
      ref.boolValue = job.value.type == ParamValue::Type::Bool && job.value.intValue != 0;
      ref.stringValue = job.valueString;
      SettingDetailInfo& detail = settingDetailScratch_;
      detail = SettingDetailInfo{};
      bool changed = false;
      const SettingStatus st = host.twinSettingsSet(job.key, ref, detail, changed);
      if (st == SettingStatus::Ok) {
        if (changed) hostTouched_ = true;
        if (buildSettingDetailResult(detail, changed, true, summary)) {
          ok = true;
        } else {
          payloadError = true;
        }
      } else {
        errCode = errorCodeForSettingStatus(st);
        errMsg = errorMessageForSettingStatus(st);
      }
    }

    if (!ok) {
      summary = CommandResultSummary{};
      if (payloadError) {
        errCode = kErrInternal;
        errMsg = "result payload exceeds device limit";
      }
      finishSyncCommand(job, "failed", errCode, errMsg, summary, state);
    } else {
      finishSyncCommand(job, "succeeded", nullptr, nullptr, summary, state);
    }
    return;
  }

  if (queueCount_ >= kQueueSize) {
    sendRejected(request.commandId, request.taskId, state.version(), kErrNotAvailable, "command queue is full",
                 signature, true);
    return;
  }
  job.acceptedStateVersion = state.version();
  CacheEntry* ce = allocCache(job.commandId);
  if (ce != nullptr) {
    *ce = CacheEntry{};
    ce->valid = true;
    ce->phase = CachePhase::Queued;
    ce->signature = signature;
    copyAscii(ce->commandId, sizeof(ce->commandId), job.commandId);
    copyAscii(ce->taskId, sizeof(ce->taskId), job.taskId);
    ce->acceptedVersion = state.version();
  }
  queue_[queueCount_++] = job;
  sendAccepted(job, state.version());
}

void TwinExecutor::failAcceptedJob(const CommandJob& job, const char* errorCode, const char* errorMessage,
                                   int64_t nowMs, TwinState& state) {
  (void)nowMs;
  const CommandResultSummary& empty = emptySummaryScratch_;
  updateCacheTerminal(job, "failed", errorCode, errorMessage, job.acceptedStateVersion, state.version(), &empty);
  sendResult(job.commandId, job.taskId, "failed", job.acceptedStateVersion, state.version(), empty, errorCode,
             errorMessage);
}

void TwinExecutor::finishActive(const char* status, const char* errorCode, const char* errorMessage,
                                const CommandResultSummary& result, int64_t nowMs, TwinState& state, TwinHost& host,
                                bool cancelHostNavigation) {
  (void)nowMs;
  const CommandJob job = activeJob_;
  const int64_t started = activeStartedVersion_;
  const int64_t completed = state.version();
  if (cancelHostNavigation) {
    host.twinCancelNavigation();
    hostTouched_ = true;
  }
  active_ = false;
  activeJob_ = CommandJob{};
  activeReq_ = NavigationRequest{};
  activeBookId_[0] = '\0';
  updateCacheTerminal(job, status, errorCode, errorMessage, started, completed, &result);
  sendResult(job.commandId, job.taskId, status, started, completed, result, errorCode, errorMessage);
}

void TwinExecutor::preemptAll(const char* reason, int64_t nowMs, TwinState& state, TwinHost& host) {
  (void)nowMs;
  if (active_) {
    const CommandJob job = activeJob_;
    host.twinCancelNavigation();
    hostTouched_ = true;
    active_ = false;
    activeJob_ = CommandJob{};
    activeReq_ = NavigationRequest{};
    activeBookId_[0] = '\0';
    const CommandResultSummary& empty = emptySummaryScratch_;
    updateCacheTerminal(job, "cancelled", kErrCancelled, reason, activeStartedVersion_, state.version(), &empty);
    sendResult(job.commandId, job.taskId, "cancelled", activeStartedVersion_, state.version(), empty, kErrCancelled,
               reason);
  }
  while (queueCount_ > 0) {
    const CommandJob job = queue_[0];
    for (uint8_t i = 1; i < queueCount_; ++i) queue_[i - 1] = queue_[i];
    --queueCount_;
    const CommandResultSummary& empty = emptySummaryScratch_;
    updateCacheTerminal(job, "cancelled", kErrCancelled, reason, job.acceptedStateVersion, state.version(), &empty);
    sendResult(job.commandId, job.taskId, "cancelled", job.acceptedStateVersion, state.version(), empty, kErrCancelled,
               reason);
  }
}

void TwinExecutor::cancelJob(const CommandJob& job, const char* reason, int64_t nowMs, TwinState& state,
                             bool wasActive) {
  (void)nowMs;
  const CommandResultSummary& empty = emptySummaryScratch_;
  const int64_t started = wasActive ? activeStartedVersion_ : job.acceptedStateVersion;
  if (wasActive) {
    active_ = false;
    activeJob_ = CommandJob{};
    activeReq_ = NavigationRequest{};
    activeBookId_[0] = '\0';
  }
  updateCacheTerminal(job, "cancelled", kErrCancelled, reason, started, state.version(), &empty);
  sendResult(job.commandId, job.taskId, "cancelled", started, state.version(), empty, kErrCancelled, reason);
}

void TwinExecutor::handleCancel(const char* commandId, const char* reason, int64_t nowMs, TwinState& state,
                                TwinHost& host) {
  if (commandId == nullptr || commandId[0] == '\0') return;
  if (active_ && same(activeJob_.commandId, commandId)) {
    host.twinCancelNavigation();
    hostTouched_ = true;
    const CommandJob job = activeJob_;
    cancelJob(job, reason != nullptr && reason[0] != '\0' ? reason : "cancelled", nowMs, state, true);
    return;
  }
  for (uint8_t i = 0; i < queueCount_; ++i) {
    if (!same(queue_[i].commandId, commandId)) continue;
    const CommandJob job = queue_[i];
    for (uint8_t j = i + 1; j < queueCount_; ++j) queue_[j - 1] = queue_[j];
    --queueCount_;
    cancelJob(job, reason != nullptr && reason[0] != '\0' ? reason : "cancelled", nowMs, state, false);
    return;
  }
}

void TwinExecutor::driveQueue(int64_t nowMs, TwinState& state, TwinHost& host) {
  while (!active_ && queueCount_ > 0) {
    const CommandJob job = queue_[0];
    for (uint8_t i = 1; i < queueCount_; ++i) queue_[i - 1] = queue_[i];
    --queueCount_;

    if (nowMs > job.deadlineMs) {
      failAcceptedJob(job, kErrCommandExpired, "command TTL expired while queued", nowMs, state);
      continue;
    }
    if (job.expectedStateVersion < 0 || static_cast<uint64_t>(job.expectedStateVersion) != state.version()) {
      failAcceptedJob(job, kErrStaleState, "state changed before command started", nowMs, state);
      continue;
    }
    const char* code = nullptr;
    const char* message = nullptr;
    uint32_t targetPage = 0;
    if (!validateReaderPreconditions(job, state.data(), code, message, targetPage)) {
      failAcceptedJob(job, code, message, nowMs, state);
      continue;
    }

    NavigationRequest req{};
    if (job.action == Action::NextPage)
      req.kind = NavigationKind::NextPage;
    else if (job.action == Action::PreviousPage)
      req.kind = NavigationKind::PreviousPage;
    else
      req.kind = NavigationKind::GotoPage;
    req.count = job.count;
    req.page = job.page;
    req.targetPage = targetPage;
    req.startedStateVersion = static_cast<uint32_t>(state.version());

    const uint32_t startFrames = host.twinSettledFrames();
    if (!host.twinNavigate(req)) {
      failAcceptedJob(job, kErrNotAvailable, "reader navigation is not available", nowMs, state);
      continue;
    }
    hostTouched_ = true;
    active_ = true;
    activeJob_ = job;
    activeReq_ = req;
    activeStartedVersion_ = state.version();
    activeStartSettledFrames_ = startFrames;
    copyUtf8(activeBookId_, sizeof(activeBookId_), state.data().reader.bookId);
    updateCacheActive(job, activeStartedVersion_);
    sendProgress(job, "navigating", activeStartedVersion_);
    return;
  }
}

bool TwinExecutor::poll(int64_t nowMs, TwinState& state, TwinHost& host) {
  hostTouched_ = false;
  const uint64_t inputSeq = localInputSequence();
  if (inputSeq != lastLocalInputSeq_) {
    lastLocalInputSeq_ = inputSeq;
    preemptAll("local_input", nowMs, state, host);
  }

  if (active_) {
    const StateData& data = state.data();
    const bool screenOk = readerScreenOk(data.reader.screen);
    const bool bookOk = activeBookId_[0] == '\0' || same(activeBookId_, data.reader.bookId);
    const bool pageOk = data.reader.pageIndex > 0 && data.reader.pageCount > 0;
    if (!screenOk || !bookOk || !pageOk) {
      const CommandResultSummary& empty = emptySummaryScratch_;
      finishActive("failed", kErrNotAvailable, "reader context changed while navigating", empty, nowMs, state, host,
                   true);
    } else if (nowMs > activeJob_.deadlineMs) {
      const CommandResultSummary& empty = emptySummaryScratch_;
      finishActive("failed", kErrCommandExpired, "command TTL expired during execution", empty, nowMs, state, host,
                   true);
    } else {
      const uint32_t settled = host.twinSettledFrames();
      const NavigationPoll np = host.twinPollNavigation(activeReq_, settled);
      if (np == NavigationPoll::Failed) {
        const CommandResultSummary& empty = emptySummaryScratch_;
        finishActive("failed", kErrInternal, "navigation failed", empty, nowMs, state, host, true);
      } else if (np == NavigationPoll::Cancelled) {
        const CommandResultSummary& empty = emptySummaryScratch_;
        finishActive("cancelled", kErrCancelled, "navigation cancelled", empty, nowMs, state, host, true);
      } else if (np == NavigationPoll::Settled) {
        if (settled > activeStartSettledFrames_) {
          if (state.data().reader.pageIndex != activeReq_.targetPage) {
            const CommandResultSummary& empty = emptySummaryScratch_;
            finishActive("failed", kErrInternal, "target page verification failed", empty, nowMs, state, host, true);
          } else {
            CommandResultSummary& summary = summaryScratch_;
            summary = CommandResultSummary{};
            resultSummaryFromState(state.data(), summary);
            finishActive("succeeded", "", "", summary, nowMs, state, host, false);
          }
        }
      }
    }
  }

  if (!active_) driveQueue(nowMs, state, host);
  return hostTouched_;
}

}  // namespace DeviceTwin
