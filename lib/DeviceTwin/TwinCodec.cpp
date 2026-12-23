#include "TwinCodec.h"

#include <StreamingJsonParser.h>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "TwinJsonWriter.h"

namespace DeviceTwin {
namespace {

constexpr int64_t kMaxSafeInteger = 9007199254740991LL;

using JsonWriter = detail::JsonWriter;

void writeDevice(JsonWriter& w, const DeviceInfo& d) {
  w.ch('{');
  w.key("firmware_version");
  w.quoted(d.firmwareVersion);
  w.ch(',');
  w.key("board");
  w.quoted(d.board);
  w.ch(',');
  w.key("wifi");
  w.quoted(d.wifi);
  w.ch(',');
  w.key("battery_percent");
  w.num(d.batteryPercent);
  w.ch(',');
  w.key("audio_state");
  w.quoted(d.audioState);
  w.ch('}');
}

void writeReader(JsonWriter& w, const ReaderInfo& r) {
  w.ch('{');
  w.key("screen");
  w.quoted(r.screen);
  w.ch(',');
  w.key("book_id");
  w.quoted(r.bookId);
  w.ch(',');
  w.key("book_title");
  w.quoted(r.bookTitle);
  w.ch(',');
  w.key("chapter_index");
  w.num(r.chapterIndex);
  w.ch(',');
  w.key("chapter_title");
  w.quoted(r.chapterTitle);
  w.ch(',');
  w.key("page_index");
  w.num(r.pageIndex);
  w.ch(',');
  w.key("page_count");
  w.num(r.pageCount);
  w.ch(',');
  w.key("progress");
  w.progress(r.progress);
  w.ch(',');
  w.key("position_anchor");
  w.ch('{');
  w.key("spine_index");
  w.num(r.positionAnchor.spineIndex);
  w.ch(',');
  w.key("page_index");
  w.num(r.positionAnchor.pageIndex);
  w.ch(',');
  w.key("paragraph_index");
  if (r.positionAnchor.paragraphIndex < 0)
    w.raw("null");
  else
    w.num(r.positionAnchor.paragraphIndex);
  w.ch(',');
  w.key("xpath");
  w.quoted(r.positionAnchor.xpath);
  w.ch('}');
  w.ch('}');
}

void writeSelection(JsonWriter& w, const SelectionInfo& s) {
  w.ch('{');
  w.key("active");
  w.boolean(s.active);
  w.ch(',');
  w.key("text");
  w.quoted(s.text);
  w.ch(',');
  w.key("passage_ids");
  w.ch('[');
  const uint8_t count = s.passageCount > Limit::kPassageIds ? Limit::kPassageIds : s.passageCount;
  for (uint8_t i = 0; i < count; ++i) {
    if (i > 0) w.ch(',');
    w.quoted(s.passageIds[i]);
  }
  w.ch(']');
  w.ch('}');
}

void writePlayback(JsonWriter& w, const PlaybackInfo& p) {
  w.ch('{');
  w.key("tts");
  w.quoted(p.tts);
  w.ch(',');
  w.key("music");
  w.quoted(p.music);
  w.ch(',');
  w.key("track_title");
  w.quoted(p.trackTitle);
  w.ch(',');
  w.key("track_index");
  w.num(p.trackIndex);
  w.ch(',');
  w.key("track_count");
  w.num(p.trackCount);
  w.ch('}');
}

void writeCapabilities(JsonWriter& w, const StateData& s) {
  w.ch('{');
  const uint8_t count = s.capabilityCount > Limit::kCapabilities ? Limit::kCapabilities : s.capabilityCount;
  for (uint8_t i = 0; i < count; ++i) {
    if (i > 0) w.ch(',');
    w.quoted(s.capabilities[i].key);
    w.ch(':');
    w.boolean(s.capabilities[i].enabled);
  }
  w.ch('}');
}

void writeUi(JsonWriter& w, const UiInfo& u) {
  w.ch('{');
  w.key("screen");
  w.quoted(u.screen);
  w.ch(',');
  w.key("menu");
  w.quoted(u.menu);
  w.ch(',');
  w.key("title");
  w.quoted(u.title);
  w.ch(',');
  w.key("selected_index");
  w.num(u.selectedIndex);
  w.ch(',');
  w.key("item_count");
  w.num(u.itemCount);
  w.ch(',');
  w.key("can_back");
  w.boolean(u.canBack);
  w.ch('}');
}

void writeSettings(JsonWriter& w, const SettingsInfo& st) {
  w.ch('{');
  w.key("available");
  w.boolean(st.available);
  w.ch(',');
  w.key("category");
  w.quoted(st.category);
  w.ch(',');
  w.key("category_index");
  w.num(st.categoryIndex);
  w.ch(',');
  w.key("category_count");
  w.num(st.categoryCount);
  w.ch(',');
  w.key("selected_index");
  w.num(st.selectedIndex);
  w.ch(',');
  w.key("item_count");
  w.num(st.itemCount);
  w.ch(',');
  w.key("setting_count");
  w.num(st.settingCount);
  w.ch('}');
}

void writeChanges(JsonWriter& w, const StateData& s, uint32_t sections) {
  w.ch('{');
  bool first = true;
  auto sep = [&]() {
    if (!first) w.ch(',');
    first = false;
  };
  if (sections & kSectionDevice) {
    sep();
    w.key("device");
    writeDevice(w, s.device);
  }
  if (sections & kSectionReader) {
    sep();
    w.key("reader");
    writeReader(w, s.reader);
  }
  if (sections & kSectionSelection) {
    sep();
    w.key("selection");
    writeSelection(w, s.selection);
  }
  if (sections & kSectionPlayback) {
    sep();
    w.key("playback");
    writePlayback(w, s.playback);
  }
  if (sections & kSectionCapabilities) {
    sep();
    w.key("capabilities");
    writeCapabilities(w, s);
  }
  if (sections & kSectionUi) {
    sep();
    w.key("ui");
    writeUi(w, s.ui);
  }
  if (sections & kSectionSettings) {
    sep();
    w.key("settings");
    writeSettings(w, s.settings);
  }
  w.ch('}');
}

void writeStateHeader(JsonWriter& w, const char* type, const char* deviceId, const TwinState& state,
                      const char* eventId, const char* observedAt) {
  (void)eventId;
  (void)observedAt;
  w.key("type");
  w.quoted(type);
  w.ch(',');
  w.key("protocol_version");
  w.num(kControlProtocolVersion);
  w.ch(',');
  w.key("device_id");
  w.quoted(deviceId != nullptr ? deviceId : "");
  w.ch(',');
  w.key("schema_version");
  w.num(kStateSchemaVersion);
  w.ch(',');
  w.key("boot_id");
  w.quoted(state.bootId());
  w.ch(',');
  w.key("state_version");
  w.unum(state.version());
}

void writeObserved(JsonWriter& w, const char* observedAt) {
  w.ch(',');
  w.key("observed_at");
  w.quoted(observedAt != nullptr ? observedAt : "");
}

// ── Frame parser ─────────────────────────────────────────────────────────

enum JType : uint8_t { J_Missing, J_String, J_Number, J_Bool, J_Null, J_Object, J_Array };

enum FieldId : uint8_t {
  F_None = 0,
  F_Type,
  F_ProtocolVersion,
  F_CommandId,
  F_TaskId,
  F_DeviceId,
  F_BootId,
  F_ExpectedVersion,
  F_IssuedAt,
  F_ExpiresInMs,
  F_Action,
  F_Params,
  F_Priority,
  F_RequiresConfirmation,
  F_Reason,
  F_Code,
  F_Message,
  F_Count,
  F_Page,
  F_Index,
  F_Target,
  F_Item,
  F_Key,
  F_Value,
  F_Category,
  F_Query,
  F_FieldCount
};

bool isParamField(FieldId f) {
  return f == F_Count || f == F_Page || f == F_Index || f == F_Target || f == F_Item || f == F_Key || f == F_Value ||
         f == F_Category || f == F_Query;
}

enum class FrameTag : uint8_t { RootObject, ParamsObject, Other };

struct StackFrame {
  bool isObject = true;
  FrameTag tag = FrameTag::Other;
  char key[33] = {};
  bool keyOverflow = false;
  bool hasKey = false;
};

struct ParseCtx {
  RelayFrame* out = nullptr;
  JType fields[F_FieldCount] = {};
  bool seen[F_FieldCount] = {};
  bool overflow[F_FieldCount] = {};
  size_t strLen[F_FieldCount] = {};
  bool numBad[F_FieldCount] = {};

  char typeBuf[40] = {};
  int64_t protocolVersion = 0;
  int64_t expectedVersion = 0;
  int64_t expiresInMs = 0;
  bool requiresConfirmation = false;

  bool rootSeen = false;
  bool rootClosed = false;
  bool structuralError = false;
  bool unknownField = false;
  bool paramsMalformedSeen = false;
  bool paramsHasUnknownKey = false;
  ParamValue count{};
  ParamValue page{};
  ParamValue index{};
  ParamValue target{};
  ParamValue item{};
  ParamValue key{};
  ParamValue value{};
  ParamValue category{};
  ParamValue query{};

  // The control protocol nests at most root + params; 8 levels is plenty and
  // saves ~1.3 KB of loopTask stack in parseRelayFrame() on the 16 KB C61.
  StackFrame stack[8] = {};
  int depth = 0;

  StackFrame* top() { return depth > 0 ? &stack[depth - 1] : nullptr; }
  const StackFrame* top() const { return depth > 0 ? &stack[depth - 1] : nullptr; }
};

FieldId lookupRootKey(const char* key) {
  if (std::strcmp(key, "type") == 0) return F_Type;
  if (std::strcmp(key, "protocol_version") == 0) return F_ProtocolVersion;
  if (std::strcmp(key, "command_id") == 0) return F_CommandId;
  if (std::strcmp(key, "task_id") == 0) return F_TaskId;
  if (std::strcmp(key, "device_id") == 0) return F_DeviceId;
  if (std::strcmp(key, "boot_id") == 0) return F_BootId;
  if (std::strcmp(key, "expected_state_version") == 0) return F_ExpectedVersion;
  if (std::strcmp(key, "issued_at") == 0) return F_IssuedAt;
  if (std::strcmp(key, "expires_in_ms") == 0) return F_ExpiresInMs;
  if (std::strcmp(key, "action") == 0) return F_Action;
  if (std::strcmp(key, "params") == 0) return F_Params;
  if (std::strcmp(key, "priority") == 0) return F_Priority;
  if (std::strcmp(key, "requires_confirmation") == 0) return F_RequiresConfirmation;
  if (std::strcmp(key, "reason") == 0) return F_Reason;
  if (std::strcmp(key, "code") == 0) return F_Code;
  if (std::strcmp(key, "message") == 0) return F_Message;
  return F_None;
}

FieldId lookupParamKey(const char* key) {
  if (std::strcmp(key, "count") == 0) return F_Count;
  if (std::strcmp(key, "page") == 0) return F_Page;
  if (std::strcmp(key, "index") == 0) return F_Index;
  if (std::strcmp(key, "target") == 0) return F_Target;
  if (std::strcmp(key, "item") == 0) return F_Item;
  if (std::strcmp(key, "key") == 0) return F_Key;
  if (std::strcmp(key, "value") == 0) return F_Value;
  if (std::strcmp(key, "category") == 0) return F_Category;
  if (std::strcmp(key, "query") == 0) return F_Query;
  return F_None;
}

struct StrRef {
  char* buf = nullptr;
  size_t cap = 0;
};

StrRef stringRef(ParseCtx& c, FieldId f) {
  switch (f) {
    case F_Type:
      return {c.typeBuf, sizeof(c.typeBuf)};
    case F_CommandId:
      return {c.out->request.commandId, sizeof(c.out->request.commandId)};
    case F_TaskId:
      return {c.out->request.taskId, sizeof(c.out->request.taskId)};
    case F_DeviceId:
      return {c.out->request.deviceId, sizeof(c.out->request.deviceId)};
    case F_BootId:
      return {c.out->request.bootId, sizeof(c.out->request.bootId)};
    case F_IssuedAt:
      return {c.out->request.issuedAt, sizeof(c.out->request.issuedAt)};
    case F_Action:
      return {c.out->request.action, sizeof(c.out->request.action)};
    case F_Priority:
      return {c.out->request.priority, sizeof(c.out->request.priority)};
    case F_Reason:
      return {c.out->reason, sizeof(c.out->reason)};
    case F_Code:
      return {c.out->relayCode, sizeof(c.out->relayCode)};
    case F_Message:
      return {c.out->relayMessage, sizeof(c.out->relayMessage)};
    case F_Target:
      return {c.out->request.targetValue, sizeof(c.out->request.targetValue)};
    case F_Item:
      return {c.out->request.itemValue, sizeof(c.out->request.itemValue)};
    case F_Key:
      return {c.out->request.keyValue, sizeof(c.out->request.keyValue)};
    case F_Value:
      return {c.out->request.valueString, sizeof(c.out->request.valueString)};
    case F_Category:
      return {c.out->request.categoryValue, sizeof(c.out->request.categoryValue)};
    case F_Query:
      return {c.out->request.queryValue, sizeof(c.out->request.queryValue)};
    default:
      return {};
  }
}

void appendString(ParseCtx& c, FieldId f, const char* data, size_t len) {
  if (c.fields[f] == J_Missing) c.fields[f] = J_String;
  if (c.fields[f] != J_String) return;
  const StrRef ref = stringRef(c, f);
  if (ref.buf == nullptr || ref.cap == 0) return;
  const size_t maxContent = ref.cap - 1;
  size_t cur = c.strLen[f];
  if (cur >= maxContent) {
    c.overflow[f] = len > 0;
    return;
  }
  size_t take = len;
  if (cur + take > maxContent) {
    c.overflow[f] = true;
    take = maxContent - cur;
  }
  std::memcpy(ref.buf + cur, data, take);
  cur += take;
  ref.buf[cur] = '\0';
  c.strLen[f] = cur;
}

bool parseStrictInt(const char* s, size_t len, int64_t& out) {
  if (s == nullptr || len == 0 || len > 19) return false;
  size_t i = 0;
  bool neg = false;
  if (s[0] == '-') {
    neg = true;
    i = 1;
    if (i == len) return false;
  }
  uint64_t val = 0;
  for (; i < len; ++i) {
    if (s[i] < '0' || s[i] > '9') return false;
    const uint64_t digit = static_cast<uint64_t>(s[i] - '0');
    if (val > (0x7FFFFFFFFFFFFFFFULL - digit) / 10ULL) return false;
    val = val * 10ULL + digit;
  }
  if (neg) {
    if (val > 0x8000000000000000ULL) return false;
    out = (val == 0x8000000000000000ULL) ? INT64_MIN : -static_cast<int64_t>(val);
  } else {
    out = static_cast<int64_t>(val);
  }
  return true;
}

ParamValue& paramSlot(ParseCtx& c, FieldId f) {
  switch (f) {
    case F_Count:
      return c.count;
    case F_Page:
      return c.page;
    case F_Index:
      return c.index;
    case F_Target:
      return c.target;
    case F_Item:
      return c.item;
    case F_Key:
      return c.key;
    case F_Category:
      return c.category;
    case F_Query:
      return c.query;
    default:
      return c.value;
  }
}

void setParamScalar(ParseCtx& c, FieldId f, JType type, const char* num, size_t numLen, bool boolVal) {
  ParamValue& pv = paramSlot(c, f);
  if (type == J_String) {
    if (pv.type == ParamValue::Type::Missing) pv.type = ParamValue::Type::String;
    if (c.fields[f] == J_Missing) c.fields[f] = J_String;
    if (c.fields[f] == J_String) appendString(c, f, num, numLen);
    return;
  }
  pv = ParamValue{};
  c.fields[f] = type;
  if (type == J_Number) {
    pv.type = ParamValue::Type::Int;
    if (!parseStrictInt(num, numLen, pv.intValue)) pv.numberInvalid = true;
  } else if (type == J_Bool) {
    pv.type = ParamValue::Type::Bool;
    pv.intValue = boolVal ? 1 : 0;
  } else if (type == J_Null) {
    pv.type = ParamValue::Type::Null;
  } else {
    pv.type = ParamValue::Type::Other;
  }
}

void pushFrame(ParseCtx& c, bool isObject, FrameTag tag) {
  if (c.depth >= static_cast<int>(sizeof(c.stack) / sizeof(c.stack[0]))) {
    c.structuralError = true;
    return;
  }
  StackFrame& f = c.stack[c.depth++];
  f = StackFrame{};
  f.isObject = isObject;
  f.tag = tag;
}

void cbKey(void* raw, const char* key, size_t len) {
  auto& c = *static_cast<ParseCtx*>(raw);
  StackFrame* t = c.top();
  if (t == nullptr || !t->isObject) return;
  t->hasKey = true;
  t->keyOverflow = len > sizeof(t->key) - 1;
  const size_t take = len > sizeof(t->key) - 1 ? sizeof(t->key) - 1 : len;
  if (take > 0) std::memcpy(t->key, key, take);
  t->key[take] = '\0';
  if (t->tag == FrameTag::RootObject && !t->keyOverflow) {
    const FieldId f = lookupRootKey(t->key);
    if (f != F_None) c.seen[f] = true;
  } else if (t->tag == FrameTag::ParamsObject && !t->keyOverflow) {
    const FieldId f = lookupParamKey(t->key);
    if (f != F_None)
      c.seen[f] = true;
    else
      c.paramsHasUnknownKey = true;
  }
}

void routeScalar(ParseCtx& c, JType type, const char* text, size_t textLen, bool boolVal) {
  StackFrame* t = c.top();
  if (t == nullptr) {
    c.structuralError = true;
    return;
  }
  if (!t->isObject) return;  // values inside arrays are ignored
  if (t->keyOverflow) {
    if (t->tag == FrameTag::RootObject) c.unknownField = true;
    if (t->tag == FrameTag::ParamsObject) c.paramsMalformedSeen = true;
    return;
  }
  if (t->tag == FrameTag::RootObject) {
    const FieldId f = lookupRootKey(t->key);
    if (f == F_None) {
      c.unknownField = true;
      return;
    }
    if (isParamField(f)) {
      // Not a top-level field; only valid inside params.
      c.unknownField = true;
      return;
    }
    if (type == J_String) {
      // appendString sets J_String only if still Missing; force type for
      // first string callback, but preserve wrong-type if already set.
      if (c.fields[f] == J_Missing) c.fields[f] = J_String;
      if (c.fields[f] == J_String) appendString(c, f, text, textLen);
      return;
    }
    if (c.fields[f] == J_String && type != J_String) return;
    c.fields[f] = type;
    if (type == J_Number) {
      if (f == F_ProtocolVersion) {
        if (!parseStrictInt(text, textLen, c.protocolVersion)) c.numBad[f] = true;
      } else if (f == F_ExpectedVersion) {
        if (!parseStrictInt(text, textLen, c.expectedVersion)) c.numBad[f] = true;
      } else if (f == F_ExpiresInMs) {
        if (!parseStrictInt(text, textLen, c.expiresInMs)) c.numBad[f] = true;
      }
    } else if (type == J_Bool && f == F_RequiresConfirmation) {
      c.requiresConfirmation = boolVal;
    }
    return;
  }
  if (t->tag == FrameTag::ParamsObject) {
    const FieldId f = lookupParamKey(t->key);
    if (isParamField(f)) {
      setParamScalar(c, f, type, text, textLen, boolVal);
    } else {
      c.paramsHasUnknownKey = true;
    }
  }
}

void cbString(void* raw, const char* value, size_t len) {
  auto& c = *static_cast<ParseCtx*>(raw);
  routeScalar(c, J_String, value, len, false);
}

void cbStringPart(void* raw, const char* chunk, size_t len) {
  auto& c = *static_cast<ParseCtx*>(raw);
  routeScalar(c, J_String, chunk, len, false);
}

void cbNumber(void* raw, const char* value, size_t len) {
  auto& c = *static_cast<ParseCtx*>(raw);
  routeScalar(c, J_Number, value, len, false);
}

void cbBool(void* raw, bool value) {
  auto& c = *static_cast<ParseCtx*>(raw);
  routeScalar(c, J_Bool, nullptr, 0, value);
}

void cbNull(void* raw) {
  auto& c = *static_cast<ParseCtx*>(raw);
  routeScalar(c, J_Null, nullptr, 0, false);
}

void cbObjectStart(void* raw) {
  auto& c = *static_cast<ParseCtx*>(raw);
  if (c.depth == 0) {
    if (c.rootSeen) {
      c.structuralError = true;
      return;
    }
    c.rootSeen = true;
    pushFrame(c, true, FrameTag::RootObject);
    return;
  }
  StackFrame* parent = c.top();
  if (parent->tag == FrameTag::RootObject) {
    if (parent->keyOverflow) {
      c.unknownField = true;
      pushFrame(c, true, FrameTag::Other);
      return;
    }
    if (std::strcmp(parent->key, "params") == 0) {
      c.fields[F_Params] = J_Object;
      pushFrame(c, true, FrameTag::ParamsObject);
      return;
    }
    const FieldId f = lookupRootKey(parent->key);
    if (f == F_None || isParamField(f)) {
      c.unknownField = true;
    } else {
      c.fields[f] = J_Object;
    }
    pushFrame(c, true, FrameTag::Other);
    return;
  }
  if (parent->tag == FrameTag::ParamsObject) {
    c.paramsMalformedSeen = true;
  }
  pushFrame(c, true, FrameTag::Other);
}

void cbObjectEnd(void* raw) {
  auto& c = *static_cast<ParseCtx*>(raw);
  if (c.depth <= 0) {
    c.structuralError = true;
    return;
  }
  const StackFrame done = c.stack[--c.depth];
  if (done.tag == FrameTag::RootObject) c.rootClosed = true;
}

void cbArrayStart(void* raw) {
  auto& c = *static_cast<ParseCtx*>(raw);
  if (c.depth == 0) {
    c.structuralError = true;
    c.rootSeen = true;
    return;
  }
  StackFrame* parent = c.top();
  if (parent->tag == FrameTag::RootObject) {
    if (parent->keyOverflow) {
      c.unknownField = true;
    } else if (std::strcmp(parent->key, "params") == 0) {
      c.fields[F_Params] = J_Array;
      c.paramsMalformedSeen = true;
    } else {
      const FieldId f = lookupRootKey(parent->key);
      if (f == F_None || isParamField(f))
        c.unknownField = true;
      else
        c.fields[f] = J_Array;
    }
  } else if (parent->tag == FrameTag::ParamsObject) {
    c.paramsMalformedSeen = true;
  }
  pushFrame(c, false, FrameTag::Other);
}

void cbArrayEnd(void* raw) {
  auto& c = *static_cast<ParseCtx*>(raw);
  if (c.depth <= 0) {
    c.structuralError = true;
    return;
  }
  --c.depth;
}

bool failParse(RelayFrame& out, const char* message) {
  out.kind = RelayFrameKind::Invalid;
  std::snprintf(out.errorCode, sizeof(out.errorCode), "BAD_PROTOCOL");
  copyUtf8(out.errorMessage, sizeof(out.errorMessage), message);
  return false;
}

bool validCommandIdChars(const char* s) {
  for (const char* p = s; *p != '\0'; ++p) {
    const char c = *p;
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                    c == '.' || c == ':' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool parseCommandRequest(ParseCtx& c, RelayFrame& out) {
  if (c.fields[F_CommandId] != J_String || c.overflow[F_CommandId] || out.request.commandId[0] == '\0' ||
      !validCommandIdChars(out.request.commandId)) {
    return failParse(out, "invalid command_id");
  }
  if (c.seen[F_TaskId] && (c.fields[F_TaskId] != J_String || c.overflow[F_TaskId])) {
    return failParse(out, "invalid task_id");
  }
  if (c.seen[F_DeviceId] && (c.fields[F_DeviceId] != J_String || c.overflow[F_DeviceId])) {
    return failParse(out, "invalid device_id");
  }
  if (c.fields[F_BootId] != J_String || c.overflow[F_BootId] || out.request.bootId[0] == '\0') {
    return failParse(out, "invalid boot_id");
  }
  if (c.fields[F_ExpectedVersion] != J_Number || c.numBad[F_ExpectedVersion] || c.expectedVersion < 0 ||
      c.expectedVersion > kMaxSafeInteger) {
    return failParse(out, "invalid expected_state_version");
  }
  if (c.fields[F_ExpiresInMs] != J_Number || c.numBad[F_ExpiresInMs]) {
    return failParse(out, "invalid expires_in_ms");
  }
  if (c.fields[F_Action] != J_String || c.overflow[F_Action] || out.request.action[0] == '\0') {
    return failParse(out, "invalid action");
  }
  if (c.seen[F_IssuedAt] && (c.fields[F_IssuedAt] != J_String || c.overflow[F_IssuedAt])) {
    return failParse(out, "invalid issued_at");
  }
  if (c.seen[F_Priority] && (c.fields[F_Priority] != J_String || c.overflow[F_Priority])) {
    return failParse(out, "invalid priority");
  }
  if (c.seen[F_RequiresConfirmation] && c.fields[F_RequiresConfirmation] != J_Bool) {
    return failParse(out, "invalid requires_confirmation");
  }
  if (out.request.priority[0] == '\0') copyAscii(out.request.priority, sizeof(out.request.priority), "normal");

  out.kind = RelayFrameKind::CommandRequest;
  out.request.expectedStateVersion = c.expectedVersion;
  out.request.expiresInMs = c.expiresInMs;
  out.request.requiresConfirmation = c.requiresConfirmation;
  out.request.paramsSeen = c.seen[F_Params];
  out.request.paramsIsObject = c.fields[F_Params] == J_Object;
  out.request.paramsMalformed = c.paramsMalformedSeen;
  out.request.paramsHasUnknownKey = c.paramsHasUnknownKey;
  out.request.paramsOverflow = c.overflow[F_Target] || c.overflow[F_Item] || c.overflow[F_Key] || c.overflow[F_Value] ||
                               c.overflow[F_Category] || c.overflow[F_Query];
  out.request.count = c.count;
  out.request.page = c.page;
  out.request.index = c.index;
  out.request.target = c.target;
  out.request.item = c.item;
  out.request.key = c.key;
  out.request.value = c.value;
  out.request.category = c.category;
  out.request.query = c.query;
  out.request.hasUnknownField = c.unknownField;
  return true;
}

bool parseCancel(ParseCtx& c, RelayFrame& out) {
  if (c.fields[F_CommandId] != J_String || c.overflow[F_CommandId] || out.request.commandId[0] == '\0' ||
      !validCommandIdChars(out.request.commandId)) {
    return failParse(out, "invalid command_id");
  }
  if (c.seen[F_Reason] && c.fields[F_Reason] != J_String) return failParse(out, "invalid reason");
  copyUtf8(out.commandId, sizeof(out.commandId), out.request.commandId);
  // reason was already collected into out.reason (truncated if oversized)
  out.kind = RelayFrameKind::CommandCancel;
  return true;
}

bool parseSnapshotRequest(ParseCtx& c, RelayFrame& out) {
  if (c.seen[F_Reason] && c.fields[F_Reason] != J_String) return failParse(out, "invalid reason");
  out.kind = RelayFrameKind::RequestSnapshot;
  return true;
}

bool parseProtocolError(ParseCtx& c, RelayFrame& out) {
  if (c.seen[F_Code] && (c.fields[F_Code] != J_String || c.overflow[F_Code])) {
    return failParse(out, "invalid error code");
  }
  if (c.seen[F_Message] && c.fields[F_Message] != J_String) {
    return failParse(out, "invalid error message");
  }
  out.kind = RelayFrameKind::ProtocolError;
  return true;
}

bool parseRoot(ParseCtx& c, RelayFrame& out) {
  if (c.structuralError || !c.rootSeen || !c.rootClosed || c.depth != 0) {
    return failParse(out, "invalid JSON frame");
  }
  if (c.fields[F_ProtocolVersion] != J_Number || c.numBad[F_ProtocolVersion] ||
      c.protocolVersion != kControlProtocolVersion) {
    return failParse(out, "unsupported control protocol version");
  }
  if (c.fields[F_Type] != J_String || c.overflow[F_Type] || c.typeBuf[0] == '\0') {
    return failParse(out, "missing frame type");
  }
  out.hasUnknownField = c.unknownField;
  if (std::strcmp(c.typeBuf, "command.request") == 0) return parseCommandRequest(c, out);
  if (std::strcmp(c.typeBuf, "command.cancel") == 0) return parseCancel(c, out);
  if (std::strcmp(c.typeBuf, "state.request_snapshot") == 0) return parseSnapshotRequest(c, out);
  if (std::strcmp(c.typeBuf, "protocol.error") == 0) return parseProtocolError(c, out);
  return failParse(out, "unknown control type");
}

}  // namespace

// ── Public parser ────────────────────────────────────────────────────────

bool parseRelayFrame(const char* json, size_t len, RelayFrame& out) {
  out = RelayFrame{};
  if (json == nullptr || len == 0) return failParse(out, "empty frame");
  ParseCtx ctx;
  ctx.out = &out;
  JsonCallbacks cb{};
  cb.ctx = &ctx;
  cb.onKey = cbKey;
  cb.onString = cbString;
  cb.onStringPart = cbStringPart;
  cb.onNumber = cbNumber;
  cb.onBool = cbBool;
  cb.onNull = cbNull;
  cb.onObjectStart = cbObjectStart;
  cb.onObjectEnd = cbObjectEnd;
  cb.onArrayStart = cbArrayStart;
  cb.onArrayEnd = cbArrayEnd;
  StreamingJsonParser parser(cb);
  parser.reset();
  parser.feed(json, len);
  if (parser.hasError()) return failParse(out, "invalid JSON");
  return parseRoot(ctx, out);
}

// ── Action helpers ───────────────────────────────────────────────────────

Action parseAction(const char* action) {
  if (action == nullptr) return Action::Unknown;
  if (std::strcmp(action, "device.get_state") == 0) return Action::GetState;
  if (std::strcmp(action, "reader.next_page") == 0) return Action::NextPage;
  if (std::strcmp(action, "reader.previous_page") == 0) return Action::PreviousPage;
  if (std::strcmp(action, "reader.goto_page") == 0) return Action::GotoPage;
  if (std::strcmp(action, "tts.stop") == 0) return Action::TtsStop;
  if (std::strcmp(action, "media.play") == 0) return Action::MediaPlay;
  if (std::strcmp(action, "app.open_calendar") == 0) return Action::OpenCalendar;
  if (std::strcmp(action, "app.go_home") == 0) return Action::GoHome;
  if (std::strcmp(action, "app.open_book") == 0) return Action::OpenBook;
  if (std::strcmp(action, "ui.list") == 0) return Action::UiList;
  if (std::strcmp(action, "ui.open") == 0) return Action::UiOpen;
  if (std::strcmp(action, "ui.select") == 0) return Action::UiSelect;
  if (std::strcmp(action, "ui.back") == 0) return Action::UiBack;
  if (std::strcmp(action, "settings.list") == 0) return Action::SettingsList;
  if (std::strcmp(action, "settings.get") == 0) return Action::SettingsGet;
  if (std::strcmp(action, "settings.set") == 0) return Action::SettingsSet;
  if (std::strncmp(action, "app.open_", 9) == 0) return Action::OpenApp;
  if (std::strncmp(action, "reader.", 7) == 0) return Action::ReaderMenu;
  return Action::Unknown;
}

const char* actionName(Action action) {
  switch (action) {
    case Action::GetState:
      return "device.get_state";
    case Action::NextPage:
      return "reader.next_page";
    case Action::PreviousPage:
      return "reader.previous_page";
    case Action::GotoPage:
      return "reader.goto_page";
    case Action::TtsStop:
      return "tts.stop";
    case Action::MediaPlay:
      return "media.play";
    case Action::OpenCalendar:
      return "app.open_calendar";
    case Action::GoHome:
      return "app.go_home";
    case Action::OpenBook:
      return "app.open_book";
    case Action::OpenApp:
      return "app.open";
    case Action::ReaderMenu:
      return "reader";
    case Action::UiList:
      return "ui.list";
    case Action::UiOpen:
      return "ui.open";
    case Action::UiSelect:
      return "ui.select";
    case Action::UiBack:
      return "ui.back";
    case Action::SettingsList:
      return "settings.list";
    case Action::SettingsGet:
      return "settings.get";
    case Action::SettingsSet:
      return "settings.set";
    default:
      return "unknown";
  }
}

bool isSupportedOpenAction(const char* action) {
  if (action == nullptr) return false;
  static const char* const kSupported[] = {
      "app.open_settings",
      "app.open_files",
      "app.open_recents",
      "app.open_review",
      "app.open_management",
      "app.open_weread",
      "app.open_markets",
      "app.open_ai",
      "app.open_voice",
      "app.open_multimedia",
      "app.open_transfer",
      "app.open_pigeon",
      "reader.open_menu",
      "reader.open_chapters",
      "reader.open_footnotes",
      "reader.open_bookmarks",
      "reader.toggle_bookmark",
      "reader.open_ask_ai",
      "reader.open_chapter_summary",
      "reader.open_book_intro",
      "reader.start_read_aloud",
      "reader.open_voice_note",
      "reader.open_dictionary",
      "reader.open_progress",
      "reader.open_qr",
      "reader.open_ruled_lines",
      "reader.open_settings",
      "reader.open_sync",
      "reader.open_focus_timer",
      "reader.end_focus_timer",
      "reader.rotate_screen",
      "reader.toggle_auto_page_turn",
      "reader.take_screenshot",
      "reader.delete_cache",
  };
  for (const char* candidate : kSupported) {
    if (std::strcmp(action, candidate) == 0) return true;
  }
  return false;
}

// ── Builders ─────────────────────────────────────────────────────────────

size_t buildSnapshot(char* out, size_t cap, const char* deviceId, const TwinState& state, const char* eventId,
                     const char* observedAt) {
  JsonWriter w(out, cap);
  w.ch('{');
  writeStateHeader(w, "state.snapshot", deviceId, state, eventId, observedAt);
  w.ch(',');
  w.key("event_id");
  w.quoted(eventId != nullptr ? eventId : "");
  writeObserved(w, observedAt);
  w.ch(',');
  w.key("device");
  writeDevice(w, state.data().device);
  w.ch(',');
  w.key("reader");
  writeReader(w, state.data().reader);
  w.ch(',');
  w.key("selection");
  writeSelection(w, state.data().selection);
  w.ch(',');
  w.key("playback");
  writePlayback(w, state.data().playback);
  w.ch(',');
  w.key("capabilities");
  writeCapabilities(w, state.data());
  w.ch(',');
  w.key("ui");
  writeUi(w, state.data().ui);
  w.ch(',');
  w.key("settings");
  writeSettings(w, state.data().settings);
  w.ch('}');
  return w.finish();
}

size_t buildDelta(char* out, size_t cap, const char* deviceId, const TwinState& state, const char* eventId,
                  const char* observedAt, uint32_t sections) {
  const uint32_t mask = sections & kSectionAll;
  if (mask == 0) return 0;
  JsonWriter w(out, cap);
  w.ch('{');
  writeStateHeader(w, "state.delta", deviceId, state, eventId, observedAt);
  w.ch(',');
  w.key("base_state_version");
  w.unum(state.publishedVersion());
  w.ch(',');
  w.key("event_id");
  w.quoted(eventId != nullptr ? eventId : "");
  writeObserved(w, observedAt);
  w.ch(',');
  w.key("changes");
  writeChanges(w, state.data(), mask);
  w.ch('}');
  return w.finish();
}

size_t buildHeartbeat(char* out, size_t cap, const char* deviceId, const TwinState& state, const char* eventId,
                      const char* observedAt) {
  JsonWriter w(out, cap);
  w.ch('{');
  writeStateHeader(w, "state.heartbeat", deviceId, state, eventId, observedAt);
  w.ch(',');
  w.key("event_id");
  w.quoted(eventId != nullptr ? eventId : "");
  writeObserved(w, observedAt);
  w.ch('}');
  return w.finish();
}

size_t buildCapabilities(char* out, size_t cap, const char* deviceId, const StateData& state) {
  JsonWriter w(out, cap);
  w.ch('{');
  w.key("type");
  w.quoted("device.capabilities");
  w.ch(',');
  w.key("protocol_version");
  w.num(kControlProtocolVersion);
  w.ch(',');
  w.key("device_id");
  w.quoted(deviceId != nullptr ? deviceId : "");
  w.ch(',');
  w.key("capabilities");
  writeCapabilities(w, state);
  w.ch('}');
  return w.finish();
}

size_t buildCommandAccepted(char* out, size_t cap, const char* deviceId, const char* commandId, const char* taskId,
                            int64_t stateVersion) {
  JsonWriter w(out, cap);
  w.ch('{');
  w.key("type");
  w.quoted("command.accepted");
  w.ch(',');
  w.key("protocol_version");
  w.num(kControlProtocolVersion);
  w.ch(',');
  w.key("command_id");
  w.quoted(commandId != nullptr ? commandId : "");
  w.ch(',');
  w.key("task_id");
  w.quoted(taskId != nullptr ? taskId : "");
  w.ch(',');
  w.key("device_id");
  w.quoted(deviceId != nullptr ? deviceId : "");
  w.ch(',');
  w.key("state_version");
  w.num(stateVersion);
  w.ch('}');
  return w.finish();
}

size_t buildCommandProgress(char* out, size_t cap, const char* commandId, const char* taskId, const char* stage,
                            int64_t stateVersion) {
  JsonWriter w(out, cap);
  w.ch('{');
  w.key("type");
  w.quoted("command.progress");
  w.ch(',');
  w.key("protocol_version");
  w.num(kControlProtocolVersion);
  w.ch(',');
  w.key("command_id");
  w.quoted(commandId != nullptr ? commandId : "");
  w.ch(',');
  w.key("task_id");
  w.quoted(taskId != nullptr ? taskId : "");
  w.ch(',');
  w.key("stage");
  w.quoted(stage != nullptr ? stage : "");
  w.ch(',');
  w.key("state_version");
  w.num(stateVersion);
  w.ch('}');
  return w.finish();
}

size_t buildCommandResult(char* out, size_t cap, const char* deviceId, const char* bootId, const char* commandId,
                          const char* taskId, const char* status, int64_t startedVersion, int64_t completedVersion,
                          const CommandResultSummary& result, const CommandErrorInfo* error) {
  JsonWriter w(out, cap);
  w.ch('{');
  w.key("type");
  w.quoted("command.result");
  w.ch(',');
  w.key("protocol_version");
  w.num(kControlProtocolVersion);
  w.ch(',');
  w.key("command_id");
  w.quoted(commandId != nullptr ? commandId : "");
  w.ch(',');
  w.key("task_id");
  w.quoted(taskId != nullptr ? taskId : "");
  w.ch(',');
  w.key("device_id");
  w.quoted(deviceId != nullptr ? deviceId : "");
  w.ch(',');
  w.key("boot_id");
  w.quoted(bootId != nullptr ? bootId : "");
  w.ch(',');
  w.key("status");
  w.quoted(status != nullptr ? status : "failed");
  w.ch(',');
  w.key("started_state_version");
  w.num(startedVersion);
  w.ch(',');
  w.key("completed_state_version");
  w.num(completedVersion);
  w.ch(',');
  w.key("result");
  w.ch('{');
  bool first = true;
  auto sep = [&]() {
    if (!first) w.ch(',');
    first = false;
  };
  if (result.hasPageIndex) {
    sep();
    w.key("page_index");
    w.num(result.pageIndex);
  }
  if (result.hasPageCount) {
    sep();
    w.key("page_count");
    w.num(result.pageCount);
  }
  if (result.hasScreen) {
    sep();
    w.key("screen");
    w.quoted(result.screen);
  }
  if (result.hasTrackTitle) {
    sep();
    w.key("track_title");
    w.quoted(result.trackTitle);
  }
  if (result.hasTrackIndex) {
    sep();
    w.key("track_index");
    w.num(result.trackIndex);
  }
  if (result.hasTrackCount) {
    sep();
    w.key("track_count");
    w.num(result.trackCount);
  }
  if (result.hasBookTitle) {
    sep();
    w.key("book_title");
    w.quoted(result.bookTitle);
  }
  if (result.hasQuery) {
    sep();
    w.key("query");
    w.quoted(result.query);
  }
  if (result.hasCustomResult && result.customResult[0] != '\0') {
    sep();
    w.raw(result.customResult);
  }
  w.ch('}');
  w.ch(',');
  w.key("error");
  if (error != nullptr && error->code[0] != '\0') {
    w.ch('{');
    w.key("code");
    w.quoted(error->code);
    w.ch(',');
    w.key("message");
    w.quoted(error->message);
    w.ch('}');
  } else {
    w.raw("null");
  }
  w.ch('}');
  return w.finish();
}

size_t buildCommandRejected(char* out, size_t cap, const char* deviceId, const char* bootId, const char* commandId,
                            const char* taskId, int64_t stateVersion, const char* code, const char* message) {
  JsonWriter w(out, cap);
  w.ch('{');
  w.key("type");
  w.quoted("command.rejected");
  w.ch(',');
  w.key("protocol_version");
  w.num(kControlProtocolVersion);
  w.ch(',');
  w.key("command_id");
  w.quoted(commandId != nullptr ? commandId : "");
  w.ch(',');
  w.key("task_id");
  w.quoted(taskId != nullptr ? taskId : "");
  w.ch(',');
  w.key("device_id");
  w.quoted(deviceId != nullptr ? deviceId : "");
  w.ch(',');
  w.key("boot_id");
  w.quoted(bootId != nullptr ? bootId : "");
  w.ch(',');
  w.key("state_version");
  w.num(stateVersion);
  w.ch(',');
  w.key("code");
  w.quoted(code != nullptr ? code : "INTERNAL_ERROR");
  w.ch(',');
  w.key("message");
  w.quoted(message != nullptr ? message : "");
  w.ch('}');
  return w.finish();
}

size_t buildProtocolError(char* out, size_t cap, const char* code, const char* message) {
  JsonWriter w(out, cap);
  w.ch('{');
  w.key("type");
  w.quoted("protocol.error");
  w.ch(',');
  w.key("protocol_version");
  w.num(kControlProtocolVersion);
  w.ch(',');
  w.key("code");
  w.quoted(code != nullptr ? code : "BAD_PROTOCOL");
  w.ch(',');
  w.key("message");
  w.quoted(message != nullptr ? message : "");
  w.ch('}');
  return w.finish();
}

}  // namespace DeviceTwin
