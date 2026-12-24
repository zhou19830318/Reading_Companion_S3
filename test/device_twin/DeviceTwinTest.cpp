#include <TwinCodec.h>
#include <TwinExecutor.h>
#include <TwinHost.h>
#include <TwinService.h>
#include <TwinState.h>
#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

using namespace DeviceTwin;

namespace {

std::string makeCommand(const std::string& id, const std::string& action, const std::string& params = "{}",
                        long long expected = 1, const std::string& boot = "boot-1", const std::string& device = "dev-1",
                        int expires = 5000, const std::string& priority = "normal", bool confirm = false,
                        const std::string& task = "task-1", const std::string& extra = "") {
  std::string s = "{";
  s += "\"type\":\"command.request\",\"protocol_version\":2";
  s += ",\"command_id\":\"" + id + "\"";
  s += ",\"task_id\":\"" + task + "\"";
  s += ",\"device_id\":\"" + device + "\"";
  s += ",\"boot_id\":\"" + boot + "\"";
  s += ",\"expected_state_version\":" + std::to_string(expected);
  s += ",\"issued_at\":\"2026-12-18T08:30:01Z\"";
  s += ",\"expires_in_ms\":" + std::to_string(expires);
  s += ",\"action\":\"" + action + "\"";
  s += ",\"params\":" + params;
  s += ",\"priority\":\"" + priority + "\"";
  s += std::string(",\"requires_confirmation\":") + (confirm ? "true" : "false");
  s += extra;
  s += "}";
  return s;
}

bool parseCommandJson(const std::string& json, RelayFrame& out) {
  return parseRelayFrame(json.c_str(), json.size(), out);
}

bool has(const std::string& frame, const std::string& needle) { return frame.find(needle) != std::string::npos; }

struct Capture {
  std::vector<std::string> frames;
  static void sink(void* ctx, const char* data, size_t len) {
    static_cast<Capture*>(ctx)->frames.emplace_back(data, len);
  }
  OutboundSink out() { return {this, &Capture::sink}; }
  const std::string& last() const { return frames.back(); }
  size_t count(const std::string& needle) const {
    size_t n = 0;
    for (const auto& f : frames)
      if (has(f, needle)) ++n;
    return n;
  }
};

struct FakeHost : TwinHost {
  StateData state;
  uint32_t settled = 0;
  bool navigateResult = true;
  bool stopResult = false;
  bool openResult = true;
  int stopCalls = 0;
  int cancelCalls = 0;
  NavigationPoll navPoll = NavigationPoll::Pending;
  std::vector<NavigationRequest> navigations;
  std::vector<std::string> openedActions;
  MediaPlayStatus mediaStatus = MediaPlayStatus::Ok;
  MediaPlayInfo mediaInfo{};
  int mediaPlayCalls = 0;
  int lastMediaIndex = -1;

  MediaPlayStatus mediaQueryStatus = MediaPlayStatus::Ok;
  std::string mediaQueryTitle;
  int mediaQueryIndex = -1;
  int mediaQueryCount = 0;
  bool mediaQueryHasCount = false;
  int mediaQueryCalls = 0;
  std::string lastMediaQuery;

  BookOpenStatus bookStatus = BookOpenStatus::Ok;
  std::string bookTitle;
  int bookOpenCalls = 0;
  std::string lastBookQuery;

  FakeHost() {
    state.reader.pageIndex = 5;
    state.reader.pageCount = 20;
    copyUtf8(state.reader.screen, sizeof(state.reader.screen), "reader");
  }

  void twinCollectState(StateData& out) override { out = state; }
  bool twinNavigate(const NavigationRequest& request) override {
    navigations.push_back(request);
    return navigateResult;
  }
  NavigationPoll twinPollNavigation(const NavigationRequest&, uint32_t) override { return navPoll; }
  void twinCancelNavigation() override {
    ++cancelCalls;
    navPoll = NavigationPoll::Pending;
  }
  bool twinStopPlayback() override {
    ++stopCalls;
    return stopResult;
  }
  bool twinOpenAction(const char* action) override {
    openedActions.emplace_back(action);
    return openResult;
  }
  MediaPlayStatus twinMediaPlay(int index, MediaPlayInfo& info) override {
    ++mediaPlayCalls;
    lastMediaIndex = index;
    info = mediaInfo;
    if (info.trackIndex < 0) info.trackIndex = index;
    return mediaStatus;
  }
  MediaPlayStatus twinMediaPlayQuery(const char* query, MediaPlayInfo& info) override {
    ++mediaQueryCalls;
    lastMediaQuery = query != nullptr ? query : "";
    info = MediaPlayInfo{};
    copyUtf8(info.trackTitle, sizeof(info.trackTitle), mediaQueryTitle.c_str());
    info.trackIndex = mediaQueryIndex;
    info.trackCount = mediaQueryCount;
    info.hasTrackCount = mediaQueryHasCount;
    return mediaQueryStatus;
  }
  BookOpenStatus twinOpenBook(const char* query, BookOpenInfo& info) override {
    ++bookOpenCalls;
    lastBookQuery = query != nullptr ? query : "";
    info = BookOpenInfo{};
    copyUtf8(info.bookTitle, sizeof(info.bookTitle), bookTitle.c_str());
    return bookStatus;
  }
  uint32_t twinSettledFrames() const override { return settled; }

  // ── ui/settings hooks ────────────────────────────────────────────────
  UiActionStatus uiOpenStatus = UiActionStatus::Ok;
  UiActionStatus uiSelectStatus = UiActionStatus::Ok;
  UiActionStatus uiBackStatus = UiActionStatus::Ok;
  UiActionStatus uiListStatus = UiActionStatus::Ok;
  UiInfo uiInfo{};
  UiListPage uiListPage{};
  std::string lastUiTarget;
  std::string lastUiItem;
  int lastUiIndex = -1;
  int uiOpenCalls = 0;
  int uiSelectCalls = 0;
  int uiBackCalls = 0;
  int uiListCalls = 0;

  SettingStatus settingsListStatus = SettingStatus::Ok;
  SettingStatus settingsGetStatus = SettingStatus::Ok;
  SettingStatus settingsSetStatus = SettingStatus::Ok;
  SettingListPage settingListPage{};
  SettingDetailInfo settingDetail{};
  bool settingChanged = false;
  std::string lastSettingKey;
  std::string lastSettingString;
  ParamValue::Type lastSettingType = ParamValue::Type::Missing;
  int64_t lastSettingInt = 0;
  bool lastSettingBool = false;
  int settingsSetCalls = 0;

  bool twinUiInfo(UiInfo& out) override {
    out = uiInfo;
    return true;
  }
  UiActionStatus twinUiList(int32_t page, int32_t count, UiListPage& out) override {
    ++uiListCalls;
    uiListPage.page = page;
    uiListPage.count = count;
    out = uiListPage;
    return uiListStatus;
  }
  UiActionStatus twinUiOpen(const char* target) override {
    ++uiOpenCalls;
    lastUiTarget = target != nullptr ? target : "";
    return uiOpenStatus;
  }
  UiActionStatus twinUiSelect(const char* item, bool hasItem, int32_t index, bool hasIndex) override {
    ++uiSelectCalls;
    lastUiItem = hasItem && item != nullptr ? item : "";
    lastUiIndex = hasIndex ? index : -1;
    return uiSelectStatus;
  }
  UiActionStatus twinUiBack() override {
    ++uiBackCalls;
    return uiBackStatus;
  }
  SettingStatus twinSettingsList(const char* category, int32_t page, int32_t count, SettingListPage& out) override {
    if (category != nullptr) copyUtf8(settingListPage.category, sizeof(settingListPage.category), category);
    settingListPage.page = page;
    settingListPage.count = count;
    out = settingListPage;
    return settingsListStatus;
  }
  SettingStatus twinSettingsGet(const char* key, SettingDetailInfo& out) override {
    lastSettingKey = key != nullptr ? key : "";
    out = settingDetail;
    return settingsGetStatus;
  }
  SettingStatus twinSettingsSet(const char* key, const SettingValueRef& value, SettingDetailInfo& out,
                                bool& changed) override {
    ++settingsSetCalls;
    lastSettingKey = key != nullptr ? key : "";
    lastSettingType = value.type;
    lastSettingInt = value.intValue;
    lastSettingBool = value.boolValue;
    lastSettingString = value.stringValue != nullptr ? value.stringValue : "";
    out = settingDetail;
    changed = settingChanged;
    return settingsSetStatus;
  }
};

// A host implementing only the original hooks must still compile and reject
// new goal actions truthfully through the default implementations.
struct LegacyHost : TwinHost {
  void twinCollectState(StateData&) override {}
  bool twinNavigate(const NavigationRequest&) override { return false; }
  NavigationPoll twinPollNavigation(const NavigationRequest&, uint32_t) override { return NavigationPoll::Failed; }
  void twinCancelNavigation() override {}
  bool twinStopPlayback() override { return false; }
  uint32_t twinSettledFrames() const override { return 0; }
};

TwinState makeState(int64_t& versionOut) {
  TwinState state;
  state.reset("boot-1");
  StateData data{};
  copyUtf8(data.device.board, sizeof(data.device.board), "ONEPAGE_S3");
  copyUtf8(data.reader.screen, sizeof(data.reader.screen), "reader");
  copyUtf8(data.reader.bookId, sizeof(data.reader.bookId), "book-1");
  data.reader.pageIndex = 5;
  data.reader.pageCount = 20;
  data.reader.progress = 0.25;
  copyUtf8(data.playback.tts, sizeof(data.playback.tts), "idle");
  state.apply(data);
  versionOut = static_cast<int64_t>(state.version());
  return state;
}

}  // namespace

// ── Codec ────────────────────────────────────────────────────────────────

TEST(TwinCodec, BuildsSnapshotWithEscapingAndStableFields) {
  TwinState state;
  state.reset("boot-1");
  StateData data{};
  copyUtf8(data.device.board, sizeof(data.device.board), "ONEPAGE_S3");
  data.device.batteryPercent = 76;
  copyUtf8(data.reader.screen, sizeof(data.reader.screen), "reader.epub");
  copyUtf8(data.reader.bookTitle, sizeof(data.reader.bookTitle), "A \"quote\"\nline");
  data.reader.pageIndex = 42;
  data.reader.pageCount = 320;
  data.reader.progress = 0.131;
  data.selection.active = true;
  copyUtf8(data.selection.text, sizeof(data.selection.text), "hello \"world\"");
  data.selection.passageIds[0][0] = 'p';
  data.selection.passageCount = 1;
  data.selection.passageIds[0][0] = '\0';
  copyUtf8(data.selection.passageIds[0], sizeof(data.selection.passageIds[0]), "p-1");
  copyUtf8(data.playback.music, sizeof(data.playback.music), "playing");
  copyUtf8(data.playback.trackTitle, sizeof(data.playback.trackTitle), "晴天");
  data.playback.trackIndex = 2;
  data.playback.trackCount = 12;
  data.setCapability("reader_navigation", true);
  data.setCapability("local_cancel", true);
  state.apply(data);

  char buf[4096];
  const size_t n = buildSnapshot(buf, sizeof(buf), "dev-1", state, "evt-1", "2026-12-18T08:30:00Z");
  ASSERT_GT(n, 0u);
  const std::string frame(buf, n);
  EXPECT_TRUE(has(frame, "\"type\":\"state.snapshot\""));
  EXPECT_TRUE(has(frame, "\"protocol_version\":2"));
  EXPECT_TRUE(has(frame, "\"device_id\":\"dev-1\""));
  EXPECT_TRUE(has(frame, "\"schema_version\":2"));
  EXPECT_TRUE(has(frame, "\"boot_id\":\"boot-1\""));
  EXPECT_TRUE(has(frame, "\"event_id\":\"evt-1\""));
  EXPECT_TRUE(has(frame, "\"book_title\":\"A \\\"quote\\\"\\nline\""));
  EXPECT_TRUE(has(frame, "\"page_index\":42"));
  EXPECT_TRUE(has(frame, "\"page_count\":320"));
  EXPECT_TRUE(has(frame, "\"progress\":0.131000"));
  EXPECT_TRUE(has(frame, "\"passage_ids\":[\"p-1\"]"));
  EXPECT_TRUE(has(frame, "\"music\":\"playing\""));
  EXPECT_TRUE(has(frame, "\"track_title\":\"晴天\""));
  EXPECT_TRUE(has(frame, "\"track_index\":2"));
  EXPECT_TRUE(has(frame, "\"track_count\":12"));
  EXPECT_TRUE(has(frame, "\"reader_navigation\":true"));

  // Too-small buffer fails cleanly and NUL terminates.
  char tiny[32];
  EXPECT_EQ(buildSnapshot(tiny, sizeof(tiny), "dev-1", state, "evt-1", ""), 0u);
}

TEST(TwinCodec, BuildsDeltaHeartbeatAndCommandFrames) {
  TwinState state;
  state.reset("boot-1");
  StateData data{};
  copyUtf8(data.reader.screen, sizeof(data.reader.screen), "reader");
  data.reader.pageIndex = 1;
  data.reader.pageCount = 10;
  state.apply(data);
  char buf[4096];
  ASSERT_GT(buildSnapshot(buf, sizeof(buf), "dev-1", state, "e1", ""), 0u);
  state.markSnapshotSent();
  data.reader.pageIndex = 2;
  state.apply(data);

  ASSERT_GT(buildDelta(buf, sizeof(buf), "dev-1", state, "e2", "", kSectionReader), 0u);
  std::string delta(buf);
  EXPECT_TRUE(has(delta, "\"type\":\"state.delta\""));
  EXPECT_TRUE(has(delta, "\"base_state_version\":1"));
  EXPECT_TRUE(has(delta, "\"state_version\":2"));
  EXPECT_TRUE(has(delta, "\"changes\":{\"reader\":"));
  EXPECT_FALSE(has(delta, "\"device\":"));

  ASSERT_GT(buildHeartbeat(buf, sizeof(buf), "dev-1", state, "e3", ""), 0u);
  EXPECT_TRUE(has(std::string(buf), "\"type\":\"state.heartbeat\""));
  EXPECT_TRUE(has(std::string(buf), "\"state_version\":2"));

  ASSERT_GT(buildCapabilities(buf, sizeof(buf), "dev-1", state.data()), 0u);
  EXPECT_TRUE(has(std::string(buf), "\"type\":\"device.capabilities\""));

  CommandResultSummary result{};
  result.hasPageIndex = true;
  result.pageIndex = 7;
  result.hasPageCount = true;
  result.pageCount = 20;
  result.hasScreen = true;
  copyUtf8(result.screen, sizeof(result.screen), "reader");
  result.hasTrackTitle = true;
  copyUtf8(result.trackTitle, sizeof(result.trackTitle), "晴天");
  result.hasTrackIndex = true;
  result.trackIndex = 0;
  result.hasTrackCount = true;
  result.trackCount = 12;
  ASSERT_GT(
      buildCommandResult(buf, sizeof(buf), "dev-1", "boot-1", "cmd-1", "task-1", "succeeded", 2, 3, result, nullptr),
      0u);
  std::string res(buf);
  EXPECT_TRUE(has(res, "\"type\":\"command.result\""));
  EXPECT_TRUE(has(res, "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(res, "\"page_index\":7"));
  EXPECT_TRUE(has(res, "\"track_title\":\"晴天\""));
  EXPECT_TRUE(has(res, "\"track_index\":0"));
  EXPECT_TRUE(has(res, "\"track_count\":12"));
  EXPECT_TRUE(has(res, "\"error\":null"));

  CommandErrorInfo err{};
  copyUtf8(err.code, sizeof(err.code), "STALE_STATE");
  copyUtf8(err.message, sizeof(err.message), "stale");
  ASSERT_GT(buildCommandRejected(buf, sizeof(buf), "dev-1", "boot-1", "cmd-1", "task-1", 4, "STALE_STATE", "stale"),
            0u);
  EXPECT_TRUE(has(std::string(buf), "\"type\":\"command.rejected\""));
}

TEST(TwinCodec, ParsesCommandRequestStrictParamsAndEscapes) {
  RelayFrame frame;
  const std::string json =
      "{\"type\":\"command.request\",\"protocol_version\":2,\"command_id\":\"c-1\",\"task_id\":\"t\\\"1\","
      "\"device_id\":\"dev-1\",\"boot_id\":\"boot-1\",\"expected_state_version\":3,"
      "\"issued_at\":\"2026-12-18T08:30:01Z\",\"expires_in_ms\":5000,\"action\":\"reader.next_page\","
      "\"params\":{\"count\":2},\"priority\":\"normal\",\"requires_confirmation\":false}";
  ASSERT_TRUE(parseRelayFrame(json.c_str(), json.size(), frame)) << frame.errorMessage;
  ASSERT_EQ(frame.kind, RelayFrameKind::CommandRequest);
  EXPECT_STREQ(frame.request.commandId, "c-1");
  EXPECT_STREQ(frame.request.taskId, "t\"1");
  EXPECT_STREQ(frame.request.deviceId, "dev-1");
  EXPECT_STREQ(frame.request.bootId, "boot-1");
  EXPECT_EQ(frame.request.expectedStateVersion, 3);
  EXPECT_EQ(frame.request.expiresInMs, 5000);
  EXPECT_STREQ(frame.request.action, "reader.next_page");
  EXPECT_TRUE(frame.request.paramsSeen);
  EXPECT_TRUE(frame.request.paramsIsObject);
  EXPECT_FALSE(frame.request.paramsMalformed);
  EXPECT_EQ(frame.request.count.type, ParamValue::Type::Int);
  EXPECT_EQ(frame.request.count.intValue, 2);
  EXPECT_EQ(frame.request.page.type, ParamValue::Type::Missing);
  EXPECT_EQ(frame.request.index.type, ParamValue::Type::Missing);
  EXPECT_FALSE(frame.request.hasUnknownField);

  // media.play carries an optional 0-based index inside params.
  ASSERT_TRUE(parseCommandJson(makeCommand("c-media", "media.play", "{\"index\":7}"), frame));
  EXPECT_EQ(parseAction(frame.request.action), Action::MediaPlay);
  EXPECT_STREQ(actionName(Action::MediaPlay), "media.play");
  ASSERT_EQ(frame.request.index.type, ParamValue::Type::Int);
  EXPECT_EQ(frame.request.index.intValue, 7);
  EXPECT_EQ(frame.request.count.type, ParamValue::Type::Missing);
  EXPECT_EQ(frame.request.page.type, ParamValue::Type::Missing);
  EXPECT_FALSE(frame.request.paramsHasUnknownKey);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-media-bool", "media.play", "{\"index\":true}"), frame));
  EXPECT_EQ(frame.request.index.type, ParamValue::Type::Bool);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-media-dec", "media.play", "{\"index\":1.5}"), frame));
  EXPECT_TRUE(frame.request.index.numberInvalid);
  // index is only valid inside params, never at the root.
  ASSERT_TRUE(parseCommandJson(makeCommand("c-root-index", "reader.next_page", "{}", 1, "boot-1", "dev-1", 5000,
                                           "normal", false, "task-1", ",\"index\":1"),
                               frame));
  EXPECT_TRUE(frame.request.hasUnknownField);
  EXPECT_TRUE(isSupportedOpenAction("app.open_ai"));
  EXPECT_FALSE(isSupportedOpenAction("app.open_unknown"));

  // Strict parameter markers: bool is not an int, decimals are not ints,
  // unknown/nested keys are flagged for the executor.
  ASSERT_TRUE(parseCommandJson(makeCommand("c-2", "reader.next_page", "{\"count\":true}"), frame));
  EXPECT_EQ(frame.request.count.type, ParamValue::Type::Bool);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-3", "reader.next_page", "{\"count\":2.5}"), frame));
  EXPECT_EQ(frame.request.count.type, ParamValue::Type::Int);
  EXPECT_TRUE(frame.request.count.numberInvalid);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-4", "reader.next_page", "{\"count\":1,\"extra\":1}"), frame));
  EXPECT_TRUE(frame.request.paramsHasUnknownKey);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-5", "reader.next_page", "{\"count\":{\"x\":1}}"), frame));
  EXPECT_TRUE(frame.request.paramsMalformed);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-6", "device.get_state", "[]"), frame));
  EXPECT_FALSE(frame.request.paramsIsObject);

  // Unknown outer field is marked.
  ASSERT_TRUE(parseCommandJson(makeCommand("c-7", "reader.next_page", "{\"count\":1}", 1, "boot-1", "dev-1", 5000,
                                           "normal", false, "task-1", ",\"surprise\":1"),
                               frame));
  EXPECT_TRUE(frame.request.hasUnknownField);
}

TEST(TwinCodec, RejectsBadProtocolAndHandlesChunkedLongStrings) {
  RelayFrame frame;
  const std::string badVersion = makeCommand("c-1", "reader.next_page", "{}", 1);
  std::string replaced = badVersion;
  replaced.replace(replaced.find("\"protocol_version\":2"), std::strlen("\"protocol_version\":2"),
                   "\"protocol_version\":3");
  EXPECT_FALSE(parseRelayFrame(replaced.c_str(), replaced.size(), frame));
  EXPECT_STREQ(frame.errorCode, "BAD_PROTOCOL");

  EXPECT_FALSE(parseRelayFrame("not json", 8, frame));
  EXPECT_STREQ(frame.errorCode, "BAD_PROTOCOL");
  EXPECT_FALSE(parseRelayFrame("{\"type\":\"unknown\",\"protocol_version\":2}", 38, frame));

  // A 600-byte command_id streams through onStringPart and is rejected as
  // oversized rather than truncated into a bogus id.
  std::string longId(600, 'a');
  EXPECT_FALSE(parseCommandJson(makeCommand(longId, "reader.next_page", "{}"), frame));
  EXPECT_STREQ(frame.errorCode, "BAD_PROTOCOL");

  // Long cancel reason also streams in chunks; it is truncated safely.
  std::string reason(600, 'r');
  std::string cancel =
      "{\"type\":\"command.cancel\",\"protocol_version\":2,\"command_id\":\"c-1\",\"reason\":\"" + reason + "\"}";
  ASSERT_TRUE(parseRelayFrame(cancel.c_str(), cancel.size(), frame));
  EXPECT_EQ(frame.kind, RelayFrameKind::CommandCancel);
  EXPECT_EQ(std::strlen(frame.reason), 256u);

  const char* cancelEsc =
      "{\"type\":\"command.cancel\",\"protocol_version\":2,\"command_id\":\"c-1\",\"reason\":\"a\\\"b\\n\"}";
  ASSERT_TRUE(parseRelayFrame(cancelEsc, std::strlen(cancelEsc), frame));
  EXPECT_STREQ(frame.reason, "a\"b\n");

  const char* snap = "{\"type\":\"state.request_snapshot\",\"protocol_version\":2,\"reason\":\"connect\"}";
  ASSERT_TRUE(parseRelayFrame(snap, std::strlen(snap), frame));
  EXPECT_EQ(frame.kind, RelayFrameKind::RequestSnapshot);
  EXPECT_STREQ(frame.reason, "connect");

  const char* perr =
      "{\"type\":\"protocol.error\",\"protocol_version\":2,\"code\":\"BAD_PROTOCOL\",\"message\":\"dup\"}";
  ASSERT_TRUE(parseRelayFrame(perr, std::strlen(perr), frame));
  EXPECT_EQ(frame.kind, RelayFrameKind::ProtocolError);
  EXPECT_STREQ(frame.relayCode, "BAD_PROTOCOL");
  EXPECT_STREQ(frame.relayMessage, "dup");
}

TEST(TwinCodec, SnapshotAndDeltaIncludeUiAndSettingsSections) {
  TwinState state;
  state.reset("boot-1");
  StateData data{};
  copyUtf8(data.reader.screen, sizeof(data.reader.screen), "settings");
  copyUtf8(data.ui.screen, sizeof(data.ui.screen), "settings");
  copyUtf8(data.ui.menu, sizeof(data.ui.menu), "settings");
  copyUtf8(data.ui.title, sizeof(data.ui.title), "系统设置");
  data.ui.selectedIndex = 2;
  data.ui.itemCount = 9;
  data.ui.canBack = true;
  data.settings.available = true;
  copyUtf8(data.settings.category, sizeof(data.settings.category), "display");
  data.settings.categoryIndex = 0;
  data.settings.categoryCount = 4;
  data.settings.selectedIndex = 2;
  data.settings.itemCount = 9;
  data.settings.settingCount = 49;
  state.apply(data);

  char buf[4096];
  const size_t n = buildSnapshot(buf, sizeof(buf), "dev-1", state, "e1", "");
  ASSERT_GT(n, 0u);
  const std::string snapshot(buf, n);
  EXPECT_TRUE(has(snapshot, "\"ui\":{\"screen\":\"settings\",\"menu\":\"settings\",\"title\":\"系统设置\""));
  EXPECT_TRUE(has(snapshot, "\"selected_index\":2,\"item_count\":9,\"can_back\":true"));
  EXPECT_TRUE(has(snapshot, "\"settings\":{\"available\":true,\"category\":\"display\""));
  EXPECT_TRUE(has(snapshot, "\"category_count\":4,\"selected_index\":2,\"item_count\":9,\"setting_count\":49"));
  state.markSnapshotSent();

  data.ui.selectedIndex = 3;
  data.settings.categoryIndex = 1;
  copyUtf8(data.settings.category, sizeof(data.settings.category), "reader");
  EXPECT_TRUE(state.apply(data));
  EXPECT_TRUE(state.pendingSections() & kSectionUi);
  EXPECT_TRUE(state.pendingSections() & kSectionSettings);
  ASSERT_GT(buildDelta(buf, sizeof(buf), "dev-1", state, "e2", "", kSectionUi | kSectionSettings), 0u);
  const std::string delta(buf);
  EXPECT_TRUE(has(delta, "\"changes\":{\"ui\":"));
  EXPECT_TRUE(has(delta, "\"selected_index\":3"));
  EXPECT_TRUE(has(delta, "\"settings\":"));
  EXPECT_TRUE(has(delta, "\"category\":\"reader\""));
}

TEST(TwinCodec, ParsesUiAndSettingsCommandParams) {
  RelayFrame frame;
  ASSERT_TRUE(parseCommandJson(makeCommand("c-ui-open", "ui.open", "{\"target\":\"settings.display\"}"), frame));
  EXPECT_EQ(parseAction(frame.request.action), Action::UiOpen);
  ASSERT_EQ(frame.request.target.type, ParamValue::Type::String);
  EXPECT_STREQ(frame.request.targetValue, "settings.display");

  ASSERT_TRUE(parseCommandJson(makeCommand("c-ui-select", "ui.select", "{\"index\":2}"), frame));
  EXPECT_EQ(parseAction(frame.request.action), Action::UiSelect);
  ASSERT_EQ(frame.request.index.type, ParamValue::Type::Int);
  EXPECT_EQ(frame.request.index.intValue, 2);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-ui-item", "ui.select", "{\"item\":\"setting:volume\"}"), frame));
  EXPECT_EQ(frame.request.item.type, ParamValue::Type::String);
  EXPECT_STREQ(frame.request.itemValue, "setting:volume");

  ASSERT_TRUE(parseCommandJson(
      makeCommand("c-set-list", "settings.list", "{\"category\":\"system\",\"page\":2,\"count\":5}"), frame));
  EXPECT_EQ(parseAction(frame.request.action), Action::SettingsList);
  EXPECT_STREQ(frame.request.categoryValue, "system");
  EXPECT_EQ(frame.request.page.intValue, 2);
  EXPECT_EQ(frame.request.count.intValue, 5);

  ASSERT_TRUE(parseCommandJson(makeCommand("c-set-get", "settings.get", "{\"key\":\"volume\"}"), frame));
  EXPECT_EQ(parseAction(frame.request.action), Action::SettingsGet);
  EXPECT_STREQ(frame.request.keyValue, "volume");

  ASSERT_TRUE(
      parseCommandJson(makeCommand("c-set-bool", "settings.set", "{\"key\":\"soundFeedback\",\"value\":true}"), frame));
  EXPECT_EQ(parseAction(frame.request.action), Action::SettingsSet);
  ASSERT_EQ(frame.request.value.type, ParamValue::Type::Bool);
  EXPECT_EQ(frame.request.value.intValue, 1);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-set-int", "settings.set", "{\"key\":\"volume\",\"value\":50}"), frame));
  ASSERT_EQ(frame.request.value.type, ParamValue::Type::Int);
  EXPECT_EQ(frame.request.value.intValue, 50);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-set-str", "settings.set", "{\"key\":\"koUsername\",\"value\":\"alice\"}"),
                               frame));
  ASSERT_EQ(frame.request.value.type, ParamValue::Type::String);
  EXPECT_STREQ(frame.request.valueString, "alice");
}

TEST(TwinCodec, ParsesQueryAndOpenBookParams) {
  RelayFrame frame;
  ASSERT_TRUE(parseCommandJson(makeCommand("c-media-query", "media.play", "{\"query\":\"周杰伦 晴天\"}"), frame));
  EXPECT_EQ(parseAction(frame.request.action), Action::MediaPlay);
  ASSERT_EQ(frame.request.query.type, ParamValue::Type::String);
  EXPECT_STREQ(frame.request.queryValue, "周杰伦 晴天");
  EXPECT_EQ(frame.request.index.type, ParamValue::Type::Missing);
  EXPECT_FALSE(frame.request.paramsOverflow);

  ASSERT_TRUE(parseCommandJson(makeCommand("c-book", "app.open_book", "{\"query\":\"三体\"}"), frame));
  EXPECT_EQ(parseAction(frame.request.action), Action::OpenBook);
  EXPECT_STREQ(actionName(Action::OpenBook), "app.open_book");
  ASSERT_EQ(frame.request.query.type, ParamValue::Type::String);
  EXPECT_STREQ(frame.request.queryValue, "三体");

  // Both index and query may be present at the parser layer; the executor
  // rejects the ambiguous combination.
  ASSERT_TRUE(parseCommandJson(makeCommand("c-both", "media.play", "{\"index\":1,\"query\":\"晴天\"}"), frame));
  EXPECT_EQ(frame.request.index.type, ParamValue::Type::Int);
  EXPECT_EQ(frame.request.query.type, ParamValue::Type::String);
  ASSERT_TRUE(parseCommandJson(makeCommand("c-query-bool", "media.play", "{\"query\":true}"), frame));
  EXPECT_EQ(frame.request.query.type, ParamValue::Type::Bool);

  // Overlong queries are flagged as overflow instead of silently truncated.
  const std::string oversized = "{\"query\":\"" + std::string(Limit::kQuery + 8, 'x') + "\"}";
  ASSERT_TRUE(parseCommandJson(makeCommand("c-query-long", "app.open_book", oversized), frame));
  EXPECT_TRUE(frame.request.paramsOverflow);
}

TEST(TwinTypes, Utf8CopyTruncatesSafely) {
  char out[8];
  copyUtf8(out, sizeof(out), "你好世界");  // each char 3 bytes, cap allows 7 bytes -> 2 chars
  EXPECT_EQ(std::strlen(out), 6u);
  EXPECT_EQ(std::string(out), "你好");
  char small[5];
  copyUtf8(small, sizeof(small), "你好");  // cap 5 -> 4 bytes -> only one 3-byte char
  EXPECT_EQ(std::string(small), "你");
  char invalid[8];
  const char bad[] = {'a', static_cast<char>(0xFF), 'b', '\0'};
  copyUtf8(invalid, sizeof(invalid), bad);
  EXPECT_STREQ(invalid, "a?b");
}

// ── State ────────────────────────────────────────────────────────────────

TEST(TwinState, VersionsEventsAndDeltaEligibility) {
  TwinState state;
  state.reset("boot-x");
  StateData data{};
  copyUtf8(data.reader.screen, sizeof(data.reader.screen), "reader");
  data.reader.pageIndex = 1;
  data.reader.pageCount = 10;
  copyUtf8(data.playback.tts, sizeof(data.playback.tts), "idle");
  EXPECT_TRUE(state.apply(data));
  EXPECT_EQ(state.version(), 1u);
  EXPECT_FALSE(state.apply(data));
  EXPECT_EQ(state.version(), 1u);
  EXPECT_TRUE(state.needsSnapshot());
  EXPECT_FALSE(state.canSendDelta());

  char evt1[32], evt2[32];
  state.nextEventId(evt1, sizeof(evt1));
  state.nextEventId(evt2, sizeof(evt2));
  EXPECT_STREQ(evt1, "e1");
  EXPECT_STREQ(evt2, "e2");

  char buf[2048];
  ASSERT_GT(buildSnapshot(buf, sizeof(buf), "dev-1", state, evt1, ""), 0u);
  state.markSnapshotSent();
  EXPECT_FALSE(state.needsSnapshot());
  EXPECT_EQ(state.publishedVersion(), 1u);

  data.reader.pageIndex = 2;
  copyUtf8(data.playback.tts, sizeof(data.playback.tts), "speaking");
  EXPECT_TRUE(state.apply(data));
  EXPECT_EQ(state.version(), 2u);
  EXPECT_TRUE(state.pendingSections() & kSectionReader);
  EXPECT_TRUE(state.pendingSections() & kSectionPlayback);
  EXPECT_TRUE(state.canSendDelta());
  state.markDeltaSent();
  EXPECT_EQ(state.publishedVersion(), 2u);
  EXPECT_FALSE(state.canSendDelta());

  // Two changes before a successful publish invalidate a single delta.
  data.reader.pageIndex = 3;
  EXPECT_TRUE(state.apply(data));
  data.reader.pageIndex = 4;
  EXPECT_TRUE(state.apply(data));
  EXPECT_FALSE(state.canSendDelta());
  state.markNeedsSnapshot();
  EXPECT_TRUE(state.needsSnapshot());
}

// ── Executor ─────────────────────────────────────────────────────────────

class ExecutorTest : public ::testing::Test {
 protected:
  void SetUp() override {
    host_ = FakeHost{};
    state_ = makeState(version_);
    host_.state = state_.data();
    capture_ = Capture{};
    executor_.configure("dev-1", "boot-1", capture_.out());
  }

  RelayFrame req(const std::string& id, const std::string& action, const std::string& params = "{}",
                 long long expected = -999, const std::string& jsonOverride = "") {
    if (!jsonOverride.empty()) {
      RelayFrame f;
      EXPECT_TRUE(parseCommandJson(jsonOverride, f));
      return f;
    }
    const long long exp = expected == -999 ? version_ : expected;
    RelayFrame f;
    EXPECT_TRUE(parseCommandJson(makeCommand(id, action, params, exp), f));
    return f;
  }

  void submit(const RelayFrame& f, int64_t nowMs = 1000) { executor_.submit(f.request, nowMs, nowMs, state_, host_); }

  void syncFromHost(TwinState& state, FakeHost& host) { state.apply(host.state); }

  FakeHost host_;
  TwinState state_;
  int64_t version_ = 0;
  Capture capture_;
  TwinExecutor executor_;
};

TEST_F(ExecutorTest, GetStateReturnsCurrentMetrics) {
  RelayFrame f = req("cmd-get", "device.get_state");
  submit(f, 100);
  ASSERT_EQ(capture_.frames.size(), 2u);
  EXPECT_TRUE(has(capture_.frames[0], "\"type\":\"command.accepted\""));
  EXPECT_TRUE(has(capture_.frames[1], "\"type\":\"command.result\""));
  EXPECT_TRUE(has(capture_.frames[1], "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(capture_.frames[1], "\"page_index\":5"));
  EXPECT_TRUE(has(capture_.frames[1], "\"page_count\":20"));
  executor_.poll(100, state_, host_);
  EXPECT_EQ(host_.navigations.size(), 0u);
}

TEST_F(ExecutorTest, NextPageWaitsForSettledRenderAndTargetPage) {
  RelayFrame f = req("cmd-next", "reader.next_page", "{\"count\":1}");
  submit(f, 1000);
  ASSERT_EQ(capture_.count("command.accepted"), 1u);
  executor_.poll(1010, state_, host_);
  ASSERT_EQ(host_.navigations.size(), 1u);
  EXPECT_EQ(host_.navigations[0].kind, NavigationKind::NextPage);
  EXPECT_EQ(host_.navigations[0].targetPage, 6u);
  EXPECT_TRUE(executor_.active());
  EXPECT_EQ(capture_.count("command.progress"), 1u);

  // Host claims settled but no frame has settled yet / page not updated.
  host_.navPoll = NavigationPoll::Settled;
  host_.settled = 0;
  executor_.poll(1020, state_, host_);
  EXPECT_EQ(capture_.count("command.result"), 0u);
  EXPECT_TRUE(executor_.active());

  // State updates its page but the render frame has not settled yet.
  host_.state.reader.pageIndex = 6;
  state_.apply(host_.state);
  executor_.poll(1030, state_, host_);
  EXPECT_EQ(capture_.count("command.result"), 0u);

  // Settled frame + target page -> succeeded with real page index.
  host_.settled = 1;
  executor_.poll(1040, state_, host_);
  EXPECT_FALSE(executor_.active());
  ASSERT_EQ(capture_.count("command.result"), 1u);
  const std::string& res = capture_.last();
  EXPECT_TRUE(has(res, "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(res, "\"page_index\":6"));
  EXPECT_TRUE(has(res, "\"completed_state_version\":2"));
  EXPECT_EQ(capture_.count("command.accepted"), 1u);
}

TEST_F(ExecutorTest, TargetMismatchFailsAfterSettle) {
  submit(req("cmd-next", "reader.next_page", "{}"), 1000);
  executor_.poll(1010, state_, host_);
  host_.navPoll = NavigationPoll::Settled;
  host_.settled = 1;  // frame settled but page did not reach target
  executor_.poll(1020, state_, host_);
  EXPECT_FALSE(executor_.active());
  ASSERT_EQ(capture_.count("command.result"), 1u);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"failed\""));
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INTERNAL_ERROR\""));
}

TEST_F(ExecutorTest, StrictValidationRejectsBadActionsParamsAndBounds) {
  submit(req("c-bool", "reader.next_page", "{\"count\":true}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("c-extra", "reader.next_page", "{\"count\":1,\"x\":2}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("c-unknown", "system.exec", "{}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"UNSUPPORTED_ACTION\""));
  submit(req("c-unknown-param", "tts.stop", "{\"x\":1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("c-count-range", "reader.next_page", "{\"count\":21}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("c-goto", "reader.goto_page", "{\"page\":21}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"OUT_OF_RANGE\""));
  submit(req("c-goto-zero", "reader.goto_page", "{\"page\":0}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("c-prev", "reader.previous_page", "{\"count\":1}"), 1000);
  EXPECT_EQ(executor_.queuedCount(), 1u);
  executor_.handleCancel("c-prev", "test_reset", 1000, state_, host_);
  EXPECT_EQ(executor_.queuedCount(), 0u);
  host_.state.reader.pageIndex = 1;
  state_.apply(host_.state);
  version_ = static_cast<int64_t>(state_.version());
  submit(req("c-prev1", "reader.previous_page", "{\"count\":1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"OUT_OF_RANGE\""));
  // Not in reader screen.
  copyUtf8(host_.state.reader.screen, sizeof(host_.state.reader.screen), "home");
  host_.state.reader.pageIndex = 5;
  state_.apply(host_.state);
  version_ = static_cast<int64_t>(state_.version());
  submit(req("c-home", "reader.next_page", "{}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"NOT_AVAILABLE\""));
  EXPECT_EQ(host_.navigations.size(), 0u);
  EXPECT_EQ(executor_.queuedCount(), 0u);
}

TEST_F(ExecutorTest, EnforcesBootTtlStaleVersionAndConfirmation) {
  RelayFrame stale;
  ASSERT_TRUE(parseCommandJson(makeCommand("c-stale", "reader.next_page", "{}", version_ + 5), stale));
  submit(stale, 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"STALE_STATE\""));

  RelayFrame boot;
  ASSERT_TRUE(parseCommandJson(makeCommand("c-boot", "reader.next_page", "{}", version_, "boot-other"), boot));
  submit(boot, 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"BOOT_MISMATCH\""));

  RelayFrame wrongDevice;
  ASSERT_TRUE(
      parseCommandJson(makeCommand("c-dev", "reader.next_page", "{}", version_, "boot-1", "dev-2"), wrongDevice));
  submit(wrongDevice, 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"DEVICE_NOT_ALLOWED\""));

  RelayFrame expired;
  ASSERT_TRUE(
      parseCommandJson(makeCommand("c-exp", "reader.next_page", "{}", version_, "boot-1", "dev-1", 100), expired));
  executor_.submit(expired.request, 1000, 1201, state_, host_);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"COMMAND_EXPIRED\""));

  RelayFrame confirm;
  ASSERT_TRUE(parseCommandJson(
      makeCommand("c-confirm", "reader.next_page", "{}", version_, "boot-1", "dev-1", 5000, "normal", true), confirm));
  submit(confirm, 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"CONFIRMATION_REQUIRED\""));

  // tts.stop is emergency and ignores boot/expected version preconditions.
  RelayFrame stop;
  ASSERT_TRUE(
      parseCommandJson(makeCommand("c-stop", "tts.stop", "{}", 999, "boot-old", "dev-1", 5000, "emergency"), stop));
  submit(stop, 1000);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));
  EXPECT_EQ(host_.stopCalls, 1);
}

TEST_F(ExecutorTest, MediaPlayReportsLibraryResultAndFailures) {
  host_.mediaStatus = MediaPlayStatus::Ok;
  host_.mediaInfo = MediaPlayInfo{};
  copyUtf8(host_.mediaInfo.trackTitle, sizeof(host_.mediaInfo.trackTitle), "晴天");
  host_.mediaInfo.trackIndex = 1;
  host_.mediaInfo.trackCount = 3;
  host_.mediaInfo.hasTrackCount = true;
  // media.play is version-free like app navigation.
  RelayFrame play;
  ASSERT_TRUE(parseCommandJson(makeCommand("mp-1", "media.play", "{\"index\":1}", 999), play));
  submit(play, 1000);
  EXPECT_EQ(host_.mediaPlayCalls, 1);
  EXPECT_EQ(host_.lastMediaIndex, 1);
  EXPECT_TRUE(has(capture_.frames[0], "\"type\":\"command.accepted\""));
  const std::string& ok = capture_.last();
  EXPECT_TRUE(has(ok, "\"type\":\"command.result\""));
  EXPECT_TRUE(has(ok, "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(ok, "\"track_title\":\"晴天\""));
  EXPECT_TRUE(has(ok, "\"track_index\":1"));
  EXPECT_TRUE(has(ok, "\"track_count\":3"));

  host_.mediaStatus = MediaPlayStatus::OutOfRange;
  host_.mediaInfo = MediaPlayInfo{};
  host_.mediaInfo.trackIndex = 5;
  host_.mediaInfo.trackCount = 2;
  host_.mediaInfo.hasTrackCount = true;
  submit(req("mp-2", "media.play", "{\"index\":5}"), 1000);
  EXPECT_EQ(host_.lastMediaIndex, 5);
  const std::string& oor = capture_.last();
  EXPECT_TRUE(has(oor, "\"status\":\"failed\""));
  EXPECT_TRUE(has(oor, "\"code\":\"OUT_OF_RANGE\""));
  EXPECT_TRUE(has(oor, "\"track_index\":5"));
  EXPECT_TRUE(has(oor, "\"track_count\":2"));

  // Default index 0 when params omit it; empty library reports track_count 0.
  host_.mediaStatus = MediaPlayStatus::NotAvailable;
  host_.mediaInfo = MediaPlayInfo{};
  host_.mediaInfo.trackCount = 0;
  host_.mediaInfo.hasTrackCount = true;
  submit(req("mp-3", "media.play", "{}"), 1000);
  EXPECT_EQ(host_.lastMediaIndex, 0);
  const std::string& empty = capture_.last();
  EXPECT_TRUE(has(empty, "\"status\":\"failed\""));
  EXPECT_TRUE(has(empty, "\"code\":\"NOT_AVAILABLE\""));
  EXPECT_TRUE(has(empty, "\"track_count\":0"));

  // Strict validation: index must be 0..127, no bool/unknown keys.
  const size_t callsBefore = static_cast<size_t>(host_.mediaPlayCalls);
  submit(req("mp-neg", "media.play", "{\"index\":-1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("mp-too-high", "media.play", "{\"index\":128}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("mp-bool", "media.play", "{\"index\":true}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("mp-dec", "media.play", "{\"index\":1.5}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("mp-extra", "media.play", "{\"index\":1,\"page\":2}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  RelayFrame stopWithIndex;
  ASSERT_TRUE(parseCommandJson(
      makeCommand("mp-on-stop", "tts.stop", "{\"index\":0}", 999, "boot-old", "dev-1", 5000, "emergency", false),
      stopWithIndex));
  submit(stopWithIndex, 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  EXPECT_EQ(static_cast<size_t>(host_.mediaPlayCalls), callsBefore);
}

TEST_F(ExecutorTest, MediaPlayQueryResolvesTrackAndReportsNotFound) {
  host_.mediaQueryStatus = MediaPlayStatus::Ok;
  host_.mediaQueryTitle = "晴天";
  host_.mediaQueryIndex = 2;
  host_.mediaQueryCount = 10;
  host_.mediaQueryHasCount = true;
  RelayFrame queryFrame;
  ASSERT_TRUE(parseCommandJson(makeCommand("mq-1", "media.play", "{\"query\":\"周杰伦 晴天\"}", 999), queryFrame));
  submit(queryFrame, 1000);
  EXPECT_EQ(host_.mediaQueryCalls, 1);
  EXPECT_EQ(host_.lastMediaQuery, "周杰伦 晴天");
  EXPECT_EQ(host_.mediaPlayCalls, 0);
  EXPECT_TRUE(has(capture_.frames[0], "\"type\":\"command.accepted\""));
  const std::string& ok = capture_.last();
  EXPECT_TRUE(has(ok, "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(ok, "\"track_title\":\"晴天\""));
  EXPECT_TRUE(has(ok, "\"track_index\":2"));
  EXPECT_TRUE(has(ok, "\"track_count\":10"));
  EXPECT_TRUE(has(ok, "\"query\":\"周杰伦 晴天\""));

  host_.mediaQueryStatus = MediaPlayStatus::NotFound;
  host_.mediaQueryTitle.clear();
  host_.mediaQueryIndex = -1;
  host_.mediaQueryCount = 4;
  host_.mediaQueryHasCount = true;
  submit(req("mq-2", "media.play", "{\"query\":\"找不到的歌\"}"), 1000);
  EXPECT_EQ(host_.lastMediaQuery, "找不到的歌");
  const std::string& missing = capture_.last();
  EXPECT_TRUE(has(missing, "\"status\":\"failed\""));
  EXPECT_TRUE(has(missing, "\"code\":\"NOT_FOUND\""));
  EXPECT_TRUE(has(missing, "\"query\":\"找不到的歌\""));
  EXPECT_TRUE(has(missing, "\"track_count\":4"));
  EXPECT_FALSE(has(missing, "\"track_index\""));

  host_.mediaQueryStatus = MediaPlayStatus::NotAvailable;
  host_.mediaQueryCount = 0;
  host_.mediaQueryHasCount = true;
  submit(req("mq-3", "media.play", "{\"query\":\"晴天\"}"), 1000);
  const std::string& unavailable = capture_.last();
  EXPECT_TRUE(has(unavailable, "\"status\":\"failed\""));
  EXPECT_TRUE(has(unavailable, "\"code\":\"NOT_AVAILABLE\""));
  EXPECT_TRUE(has(unavailable, "\"track_count\":0"));

  const size_t queryCallsBefore = static_cast<size_t>(host_.mediaQueryCalls);
  submit(req("mq-both", "media.play", "{\"index\":1,\"query\":\"晴天\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("mq-empty", "media.play", "{\"query\":\"\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("mq-blank", "media.play", "{\"query\":\"   \"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("mq-number", "media.play", "{\"query\":5}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("mq-control", "media.play", "{\"query\":\"a\\nb\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  const std::string overlong = "{\"query\":\"" + std::string(Limit::kQuery + 8, 'x') + "\"}";
  submit(req("mq-overflow", "media.play", overlong), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  RelayFrame stopWithQuery;
  ASSERT_TRUE(parseCommandJson(
      makeCommand("mq-on-stop", "tts.stop", "{\"query\":\"晴天\"}", 999, "boot-old", "dev-1", 5000, "emergency", false),
      stopWithQuery));
  submit(stopWithQuery, 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  EXPECT_EQ(static_cast<size_t>(host_.mediaQueryCalls), queryCallsBefore);
}

TEST_F(ExecutorTest, OpenBookResolvesTitleAndReportsNotFound) {
  host_.bookStatus = BookOpenStatus::Ok;
  host_.bookTitle = "三体";
  RelayFrame frame;
  ASSERT_TRUE(parseCommandJson(makeCommand("ob-1", "app.open_book", "{\"query\":\"三体\"}", 999), frame));
  submit(frame, 1000);
  EXPECT_EQ(host_.bookOpenCalls, 1);
  EXPECT_EQ(host_.lastBookQuery, "三体");
  EXPECT_TRUE(has(capture_.frames[0], "\"type\":\"command.accepted\""));
  const std::string& ok = capture_.last();
  EXPECT_TRUE(has(ok, "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(ok, "\"book_title\":\"三体\""));
  EXPECT_TRUE(has(ok, "\"query\":\"三体\""));

  host_.bookStatus = BookOpenStatus::NotFound;
  host_.bookTitle.clear();
  submit(req("ob-2", "app.open_book", "{\"query\":\"不存在的书\"}"), 1000);
  const std::string& missing = capture_.last();
  EXPECT_TRUE(has(missing, "\"status\":\"failed\""));
  EXPECT_TRUE(has(missing, "\"code\":\"NOT_FOUND\""));
  EXPECT_TRUE(has(missing, "\"query\":\"不存在的书\""));
  EXPECT_FALSE(has(missing, "\"book_title\""));

  host_.bookStatus = BookOpenStatus::NotAvailable;
  submit(req("ob-3", "app.open_book", "{\"query\":\"三体\"}"), 1000);
  const std::string& unavailable = capture_.last();
  EXPECT_TRUE(has(unavailable, "\"status\":\"failed\""));
  EXPECT_TRUE(has(unavailable, "\"code\":\"NOT_AVAILABLE\""));

  const size_t callsBefore = static_cast<size_t>(host_.bookOpenCalls);
  submit(req("ob-missing", "app.open_book", "{}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("ob-empty", "app.open_book", "{\"query\":\"\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("ob-blank", "app.open_book", "{\"query\":\" \\t \"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("ob-number", "app.open_book", "{\"query\":1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("ob-extra", "app.open_book", "{\"query\":\"三体\",\"index\":1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("ob-control", "app.open_book", "{\"query\":\"a\\nb\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  const std::string overlong = "{\"query\":\"" + std::string(Limit::kQuery + 8, 'x') + "\"}";
  submit(req("ob-overflow", "app.open_book", overlong), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  EXPECT_EQ(static_cast<size_t>(host_.bookOpenCalls), callsBefore);
}

TEST(TwinHost, LegacyHostDefaultsRejectGoalActionsSafely) {
  LegacyHost host;
  MediaPlayInfo mediaInfo{};
  EXPECT_EQ(host.twinMediaPlayQuery("晴天", mediaInfo), MediaPlayStatus::NotAvailable);
  EXPECT_EQ(mediaInfo.trackIndex, -1);
  BookOpenInfo bookInfo{};
  EXPECT_EQ(host.twinOpenBook("三体", bookInfo), BookOpenStatus::NotAvailable);
  EXPECT_STREQ(bookInfo.bookTitle, "");
  EXPECT_FALSE(host.twinOpenAction("app.open_book"));
}

TEST_F(ExecutorTest, OpenAppCarriesAiHubActionToHost) {
  submit(req("ai-1", "app.open_ai", "{}"), 1000);
  ASSERT_EQ(host_.openedActions.size(), 1u);
  EXPECT_EQ(host_.openedActions[0], "app.open_ai");
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));
}

TEST_F(ExecutorTest, DuplicateCommandIdReplaysWithoutReexecution) {
  RelayFrame f = req("dup-1", "reader.next_page", "{\"count\":1}", -999);
  submit(f, 1000);
  executor_.poll(1010, state_, host_);
  ASSERT_EQ(host_.navigations.size(), 1u);

  // Duplicate while active: accepted is replayed, no second navigation.
  submit(f, 1020);
  EXPECT_EQ(capture_.count("command.accepted"), 2u);
  executor_.poll(1030, state_, host_);
  EXPECT_EQ(host_.navigations.size(), 1u);

  // Finish once.
  host_.state.reader.pageIndex = 6;
  state_.apply(host_.state);
  host_.settled = 1;
  host_.navPoll = NavigationPoll::Settled;
  executor_.poll(1040, state_, host_);
  ASSERT_EQ(capture_.count("command.result"), 1u);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));

  const size_t framesBefore = capture_.frames.size();
  submit(f, 1050);
  EXPECT_EQ(capture_.frames.size(), framesBefore + 1);
  EXPECT_TRUE(has(capture_.last(), "\"type\":\"command.result\""));
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));
  EXPECT_EQ(host_.navigations.size(), 1u);
  EXPECT_EQ(capture_.count("command.result"), 2u);  // cached replay only

  // Same command_id with a different payload is rejected.
  RelayFrame conflicting = req("dup-1", "reader.next_page", "{\"count\":2}", -999);
  submit(conflicting, 1060);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"DUPLICATE_COMMAND\""));
  EXPECT_EQ(host_.navigations.size(), 1u);
}

TEST_F(ExecutorTest, RelayCancelQueuedAndActiveCommands) {
  // Start one and queue a second while active.
  submit(req("q-1", "reader.next_page", "{}"), 1000);
  executor_.poll(1010, state_, host_);
  submit(req("q-2", "reader.next_page", "{}"), 1020);
  EXPECT_EQ(executor_.queuedCount(), 1u);

  executor_.handleCancel("q-2", "user_cancel", 1030, state_, host_);
  EXPECT_EQ(executor_.queuedCount(), 0u);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"cancelled\""));
  EXPECT_TRUE(has(capture_.last(), "\"command_id\":\"q-2\""));

  executor_.handleCancel("q-1", "user_cancel", 1040, state_, host_);
  EXPECT_FALSE(executor_.active());
  EXPECT_EQ(host_.cancelCalls, 1);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"cancelled\""));
  EXPECT_TRUE(has(capture_.last(), "\"command_id\":\"q-1\""));
}

TEST_F(ExecutorTest, LocalInputPreemptsActiveAndQueuedThenStopPreempts) {
  submit(req("a-1", "reader.next_page", "{}"), 1000);
  executor_.poll(1010, state_, host_);
  submit(req("a-2", "reader.next_page", "{}"), 1020);
  ASSERT_EQ(executor_.queuedCount(), 1u);

  notifyLocalInput();
  executor_.poll(1030, state_, host_);
  EXPECT_FALSE(executor_.active());
  EXPECT_EQ(executor_.queuedCount(), 0u);
  EXPECT_GE(host_.cancelCalls, 1);
  EXPECT_EQ(capture_.count("\"status\":\"cancelled\""), 2u);

  // Active navigation is preempted by tts.stop emergency command.
  state_.apply(host_.state);
  RelayFrame next{};
  ASSERT_TRUE(
      parseCommandJson(makeCommand("b-1", "reader.next_page", "{}", static_cast<long long>(state_.version())), next));
  submit(next, 2000);
  executor_.poll(2010, state_, host_);
  ASSERT_TRUE(executor_.active());

  RelayFrame stop{};
  ASSERT_TRUE(parseCommandJson(makeCommand("b-stop", "tts.stop", "{}", static_cast<long long>(state_.version()),
                                           "boot-1", "dev-1", 5000, "emergency"),
                               stop));
  submit(stop, 2020);
  EXPECT_FALSE(executor_.active());
  EXPECT_EQ(host_.stopCalls, 1);
  const std::string& stopResult = capture_.last();
  EXPECT_TRUE(has(stopResult, "\"type\":\"command.result\""));
  EXPECT_TRUE(has(stopResult, "\"command_id\":\"b-stop\""));
  EXPECT_TRUE(has(stopResult, "\"status\":\"succeeded\""));
}

TEST_F(ExecutorTest, ContextChangeAndTimeoutFail) {
  submit(req("ctx-1", "reader.next_page", "{}"), 1000);
  executor_.poll(1010, state_, host_);
  copyUtf8(host_.state.reader.screen, sizeof(host_.state.reader.screen), "voice");
  state_.apply(host_.state);
  executor_.poll(1020, state_, host_);
  EXPECT_FALSE(executor_.active());
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"failed\""));
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"NOT_AVAILABLE\""));

  copyUtf8(host_.state.reader.screen, sizeof(host_.state.reader.screen), "reader");
  host_.state.reader.pageIndex = 6;
  state_.apply(host_.state);
  RelayFrame f;
  ASSERT_TRUE(parseCommandJson(
      makeCommand("ttl-1", "reader.next_page", "{}", static_cast<long long>(state_.version()), "boot-1", "dev-1", 100),
      f));
  submit(f, 2000);
  executor_.poll(2005, state_, host_);
  ASSERT_TRUE(executor_.active());
  executor_.poll(2101, state_, host_);
  EXPECT_FALSE(executor_.active());
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"COMMAND_EXPIRED\""));
}

TEST_F(ExecutorTest, QueueFullRejectsFifthAcceptedCommand) {
  // One active + four queued capacity: submit active start plus four queue,
  // fifth navigation is rejected.
  submit(req("f-0", "reader.next_page", "{}"), 1000);
  executor_.poll(1010, state_, host_);
  ASSERT_TRUE(executor_.active());
  for (int i = 1; i <= 4; ++i) {
    submit(req("f-" + std::to_string(i), "reader.next_page", "{}"), 1010 + i);
  }
  EXPECT_EQ(executor_.queuedCount(), 4u);
  submit(req("f-5", "reader.next_page", "{}"), 1020);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"NOT_AVAILABLE\""));
}

// ── Service ──────────────────────────────────────────────────────────────

struct FakeTransport : Transport {
  bool isConnected = true;
  uint32_t gen = 1;
  bool acceptSend = true;
  std::vector<std::string> sent;

  bool connected() const override { return isConnected; }
  uint32_t connectGeneration() const override { return gen; }
  bool sendText(const char* data, size_t len) override {
    if (!isConnected || !acceptSend) return false;
    sent.emplace_back(data, len);
    return true;
  }
  const std::string& last() const { return sent.back(); }
  void reconnect() {
    isConnected = true;
    ++gen;
  }
};

TEST_F(ExecutorTest, UiOpenSelectListAndBackReportUiInfo) {
  copyUtf8(host_.uiInfo.screen, sizeof(host_.uiInfo.screen), "settings");
  copyUtf8(host_.uiInfo.menu, sizeof(host_.uiInfo.menu), "settings");
  copyUtf8(host_.uiInfo.title, sizeof(host_.uiInfo.title), "系统设置");
  host_.uiInfo.selectedIndex = 1;
  host_.uiInfo.itemCount = 9;
  host_.uiInfo.canBack = true;

  submit(req("c-open", "ui.open", "{\"target\":\"settings.display\"}"), 1000);
  EXPECT_EQ(host_.uiOpenCalls, 1);
  EXPECT_EQ(host_.lastUiTarget, "settings.display");
  ASSERT_EQ(capture_.count("command.result"), 1u);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(capture_.last(), "\"menu\":\"settings\""));
  EXPECT_TRUE(has(capture_.last(), "\"title\":\"系统设置\""));
  EXPECT_TRUE(has(capture_.last(), "\"selected_index\":1"));

  submit(req("c-select-idx", "ui.select", "{\"index\":2}"), 1000);
  EXPECT_EQ(host_.uiSelectCalls, 1);
  EXPECT_EQ(host_.lastUiIndex, 2);
  EXPECT_TRUE(host_.lastUiItem.empty());
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));

  submit(req("c-select-item", "ui.select", "{\"item\":\"setting:volume\"}"), 1000);
  EXPECT_EQ(host_.uiSelectCalls, 2);
  EXPECT_EQ(host_.lastUiItem, "setting:volume");
  EXPECT_EQ(host_.lastUiIndex, -1);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));

  submit(req("c-back", "ui.back"), 1000);
  EXPECT_EQ(host_.uiBackCalls, 1);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));

  copyUtf8(host_.uiListPage.menu, sizeof(host_.uiListPage.menu), "settings");
  copyUtf8(host_.uiListPage.title, sizeof(host_.uiListPage.title), "系统设置");
  host_.uiListPage.total = 2;
  host_.uiListPage.itemCount = 2;
  copyUtf8(host_.uiListPage.items[0].id, sizeof(host_.uiListPage.items[0].id), "setting:volume");
  copyUtf8(host_.uiListPage.items[0].label, sizeof(host_.uiListPage.items[0].label), "音量");
  copyUtf8(host_.uiListPage.items[0].kind, sizeof(host_.uiListPage.items[0].kind), "setting");
  copyUtf8(host_.uiListPage.items[0].value, sizeof(host_.uiListPage.items[0].value), "20%");
  copyUtf8(host_.uiListPage.items[1].id, sizeof(host_.uiListPage.items[1].id), "action:Network");
  copyUtf8(host_.uiListPage.items[1].label, sizeof(host_.uiListPage.items[1].label), "WiFi 网络");
  copyUtf8(host_.uiListPage.items[1].kind, sizeof(host_.uiListPage.items[1].kind), "action");
  submit(req("c-list", "ui.list", "{\"page\":2,\"count\":5}"), 1000);
  EXPECT_EQ(host_.uiListCalls, 1);
  EXPECT_EQ(host_.uiListPage.page, 2);
  EXPECT_EQ(host_.uiListPage.count, 5);
  ASSERT_EQ(capture_.count("command.result"), 5u);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(capture_.last(), "\"total\":2"));
  EXPECT_TRUE(has(capture_.last(), "\"index\":5"));
  EXPECT_TRUE(has(capture_.last(), "\"label\":\"音量\""));
  EXPECT_TRUE(has(capture_.last(), "\"label\":\"WiFi 网络\""));
}

TEST_F(ExecutorTest, UiAndSettingsValidationRejectsBadParams) {
  submit(req("bad-open-empty", "ui.open", "{\"target\":\"\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-open-token", "ui.open", "{\"target\":\"a b\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-open-extra", "ui.open", "{\"target\":\"settings\",\"count\":1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));

  submit(req("bad-select-both", "ui.select", "{\"item\":\"setting:volume\",\"index\":1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-select-none", "ui.select", "{}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-select-neg", "ui.select", "{\"index\":-1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-select-item", "ui.select", "{\"item\":\"bad item\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));

  submit(req("bad-back", "ui.back", "{\"index\":1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));

  submit(req("bad-set-key", "settings.set", "{\"key\":\"\",\"value\":1}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-set-missing", "settings.set", "{\"key\":\"volume\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-set-null", "settings.set", "{\"key\":\"volume\",\"value\":null}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-list-count", "settings.list", "{\"count\":9}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
  submit(req("bad-list-cat", "settings.list", "{\"category\":\"a b\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"INVALID_PARAMS\""));
}

TEST_F(ExecutorTest, SettingsListGetSetReturnDeviceValuesAndErrors) {
  copyUtf8(host_.settingListPage.category, sizeof(host_.settingListPage.category), "system");
  host_.settingListPage.total = 1;
  host_.settingListPage.itemCount = 1;
  copyUtf8(host_.settingListPage.items[0].key, sizeof(host_.settingListPage.items[0].key), "volume");
  copyUtf8(host_.settingListPage.items[0].name, sizeof(host_.settingListPage.items[0].name), "音量");
  copyUtf8(host_.settingListPage.items[0].type, sizeof(host_.settingListPage.items[0].type), "value");
  copyUtf8(host_.settingListPage.items[0].category, sizeof(host_.settingListPage.items[0].category), "system");
  host_.settingListPage.items[0].hasValue = true;
  host_.settingListPage.items[0].intValue = 50;
  RelayFrame listFrame = req("set-list", "settings.list", "{\"category\":\"system\",\"page\":1,\"count\":8}");
  submit(listFrame, 1000);
  ASSERT_EQ(capture_.count("command.result"), 1u);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(capture_.last(), "\"category\":\"system\""));
  EXPECT_TRUE(has(capture_.last(), "\"key\":\"volume\""));
  EXPECT_TRUE(has(capture_.last(), "\"name\":\"音量\""));
  EXPECT_TRUE(has(capture_.last(), "\"value\":50"));

  copyUtf8(host_.settingDetail.key, sizeof(host_.settingDetail.key), "volume");
  copyUtf8(host_.settingDetail.name, sizeof(host_.settingDetail.name), "音量");
  copyUtf8(host_.settingDetail.type, sizeof(host_.settingDetail.type), "value");
  copyUtf8(host_.settingDetail.category, sizeof(host_.settingDetail.category), "system");
  host_.settingDetail.hasValue = true;
  host_.settingDetail.intValue = 50;
  host_.settingDetail.min = 0;
  host_.settingDetail.max = 100;
  host_.settingDetail.step = 10;
  submit(req("set-get", "settings.get", "{\"key\":\"volume\"}"), 1000);
  ASSERT_EQ(capture_.count("command.result"), 2u);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(capture_.last(), "\"key\":\"volume\""));
  EXPECT_TRUE(has(capture_.last(), "\"value\":50"));
  EXPECT_TRUE(has(capture_.last(), "\"min\":0"));
  EXPECT_TRUE(has(capture_.last(), "\"max\":100"));
  EXPECT_TRUE(has(capture_.last(), "\"step\":10"));

  host_.settingsGetStatus = SettingStatus::NotFound;
  submit(req("set-get-missing", "settings.get", "{\"key\":\"nope\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"failed\""));
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"NOT_AVAILABLE\""));
  host_.settingsGetStatus = SettingStatus::Ok;

  // Toggle set with changed=true.
  copyUtf8(host_.settingDetail.key, sizeof(host_.settingDetail.key), "soundFeedback");
  copyUtf8(host_.settingDetail.name, sizeof(host_.settingDetail.name), "按键音");
  copyUtf8(host_.settingDetail.type, sizeof(host_.settingDetail.type), "toggle");
  host_.settingDetail.intValue = 0;
  host_.settingDetail.boolValue = true;
  host_.settingChanged = true;
  submit(req("set-bool", "settings.set", "{\"key\":\"soundFeedback\",\"value\":true}"), 1000);
  EXPECT_EQ(host_.settingsSetCalls, 1);
  EXPECT_EQ(host_.lastSettingKey, "soundFeedback");
  EXPECT_EQ(host_.lastSettingType, ParamValue::Type::Bool);
  EXPECT_TRUE(host_.lastSettingBool);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"succeeded\""));
  EXPECT_TRUE(has(capture_.last(), "\"changed\":true"));
  EXPECT_TRUE(has(capture_.last(), "\"value\":true"));

  // String set.
  copyUtf8(host_.settingDetail.key, sizeof(host_.settingDetail.key), "koUsername");
  copyUtf8(host_.settingDetail.type, sizeof(host_.settingDetail.type), "string");
  copyUtf8(host_.settingDetail.stringValue, sizeof(host_.settingDetail.stringValue), "alice");
  submit(req("set-str", "settings.set", "{\"key\":\"koUsername\",\"value\":\"alice\"}"), 1000);
  EXPECT_EQ(host_.lastSettingType, ParamValue::Type::String);
  EXPECT_EQ(host_.lastSettingString, "alice");
  EXPECT_TRUE(has(capture_.last(), "\"value\":\"alice\""));

  // Sensitive detail is redacted in the result.
  copyUtf8(host_.settingDetail.key, sizeof(host_.settingDetail.key), "koPassword");
  host_.settingDetail.sensitive = true;
  host_.settingDetail.hasValue = true;
  copyUtf8(host_.settingDetail.stringValue, sizeof(host_.settingDetail.stringValue), "topsecretvalue");
  submit(req("get-redacted", "settings.get", "{\"key\":\"koPassword\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"sensitive\":true"));
  EXPECT_TRUE(has(capture_.last(), "\"has_value\":true"));
  EXPECT_FALSE(has(capture_.last(), "topsecretvalue"));
  EXPECT_FALSE(has(capture_.last(), "\"value\""));
  host_.settingDetail.sensitive = false;

  // Range and read-only errors map to protocol codes.
  host_.settingsSetStatus = SettingStatus::OutOfRange;
  submit(req("set-oor", "settings.set", "{\"key\":\"volume\",\"value\":120}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"status\":\"failed\""));
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"OUT_OF_RANGE\""));
  host_.settingsSetStatus = SettingStatus::ReadOnly;
  submit(req("set-ro", "settings.set", "{\"key\":\"volume\",\"value\":10}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"NOT_AVAILABLE\""));

  // UI errors map to protocol codes.
  host_.uiOpenStatus = UiActionStatus::NotAvailable;
  submit(req("open-na", "ui.open", "{\"target\":\"settings\"}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"NOT_AVAILABLE\""));
  host_.uiSelectStatus = UiActionStatus::OutOfRange;
  submit(req("select-oor", "ui.select", "{\"index\":99}"), 1000);
  EXPECT_TRUE(has(capture_.last(), "\"code\":\"OUT_OF_RANGE\""));
}

TEST(TwinService, PublishesSnapshotDeltaHeartbeatAndReconnectCalibration) {
  FakeHost host;
  FakeTransport transport;
  Service service;
  service.configure("dev-1", "boot-1", &transport, &host);
  copyUtf8(host.state.device.board, sizeof(host.state.device.board), "ONEPAGE_S3");
  copyUtf8(host.state.reader.screen, sizeof(host.state.reader.screen), "reader");
  copyUtf8(host.state.reader.bookId, sizeof(host.state.reader.bookId), "book-1");
  host.state.reader.pageIndex = 5;
  host.state.reader.pageCount = 20;

  service.poll(1000);
  ASSERT_GE(transport.sent.size(), 1u);
  EXPECT_TRUE(has(transport.sent[0], "\"type\":\"state.snapshot\""));
  EXPECT_TRUE(has(transport.sent[0], "\"device_id\":\"dev-1\""));
  EXPECT_TRUE(has(transport.sent[0], "\"boot_id\":\"boot-1\""));
  EXPECT_TRUE(has(transport.sent[0], "\"state_version\":1"));
  size_t sentAfterSnapshot = transport.sent.size();
  EXPECT_EQ(sentAfterSnapshot, 1u);

  // Idle poll sends nothing.
  service.poll(1100);
  EXPECT_EQ(transport.sent.size(), sentAfterSnapshot);

  // Reader change publishes a narrow delta with the previous version as base.
  host.state.reader.pageIndex = 6;
  service.poll(1200);
  ASSERT_GT(transport.sent.size(), sentAfterSnapshot);
  const std::string& delta = transport.last();
  EXPECT_TRUE(has(delta, "\"type\":\"state.delta\""));
  EXPECT_TRUE(has(delta, "\"base_state_version\":1"));
  EXPECT_TRUE(has(delta, "\"state_version\":2"));
  EXPECT_TRUE(has(delta, "\"changes\":{\"reader\":"));
  EXPECT_FALSE(has(delta, "\"device\":"));

  // Failed send keeps the delta pending; another change requires snapshot
  // fallback because a single delta can no longer advance by one version.
  transport.acceptSend = false;
  host.state.reader.pageIndex = 7;
  service.poll(1300);
  host.state.reader.pageIndex = 8;
  transport.acceptSend = true;
  service.poll(1400);
  ASSERT_GT(transport.sent.size(), 0u);
  EXPECT_TRUE(has(transport.last(), "\"type\":\"state.snapshot\""));
  EXPECT_TRUE(has(transport.last(), "\"state_version\":4"));

  // Heartbeat after the idle interval.
  const size_t beforeHeartbeat = transport.sent.size();
  service.poll(1400 + Service::kHeartbeatIntervalMs - 1);
  EXPECT_EQ(transport.sent.size(), beforeHeartbeat);
  service.poll(1400 + Service::kHeartbeatIntervalMs);
  ASSERT_EQ(transport.sent.size(), beforeHeartbeat + 1);
  EXPECT_TRUE(has(transport.last(), "\"type\":\"state.heartbeat\""));
  EXPECT_TRUE(has(transport.last(), "\"state_version\":4"));

  // Relay resync request defers to the main-loop poll and sends a snapshot.
  const std::string req = "{\"type\":\"state.request_snapshot\",\"protocol_version\":2,\"reason\":\"resync\"}";
  service.onTextFrame(req.c_str(), req.size());
  EXPECT_EQ(transport.sent.size(), beforeHeartbeat + 1);
  service.poll(20000);
  EXPECT_TRUE(has(transport.last(), "\"type\":\"state.snapshot\""));

  // Reconnect generation change forces a full snapshot even with no change.
  transport.isConnected = false;
  service.poll(20100);
  const size_t beforeReconnect = transport.sent.size();
  transport.reconnect();
  service.poll(20200);
  ASSERT_EQ(transport.sent.size(), beforeReconnect + 1);
  EXPECT_TRUE(has(transport.last(), "\"type\":\"state.snapshot\""));
}

TEST(TwinService, CallbackOnlyEnqueuesAndCommandLoopCloses) {
  FakeHost host;
  FakeTransport transport;
  Service service;
  service.configure("dev-1", "boot-1", &transport, &host);
  copyUtf8(host.state.reader.screen, sizeof(host.state.reader.screen), "reader");
  copyUtf8(host.state.reader.bookId, sizeof(host.state.reader.bookId), "book-1");
  host.state.reader.pageIndex = 5;
  host.state.reader.pageCount = 20;

  service.poll(1000);
  const size_t afterSnapshot = transport.sent.size();
  ASSERT_EQ(afterSnapshot, 1u);
  const long long version = static_cast<long long>(service.state().version());

  const std::string cmdJson = makeCommand("e2e-1", "reader.next_page", "{\"count\":1}", version);
  service.onTextFrame(cmdJson.c_str(), cmdJson.size());
  // Callback parsed and enqueued only: no frames sent, no navigation yet.
  EXPECT_EQ(transport.sent.size(), afterSnapshot);
  EXPECT_EQ(host.navigations.size(), 0u);
  EXPECT_EQ(service.inboundCount(), 1u);

  service.poll(1100);
  EXPECT_EQ(service.inboundCount(), 0u);
  ASSERT_EQ(host.navigations.size(), 1u);
  EXPECT_EQ(host.navigations[0].targetPage, 6u);
  EXPECT_GT(transport.sent.size(), afterSnapshot);
  EXPECT_GE(transport.sent.size(), afterSnapshot + 2u);
  EXPECT_TRUE(has(transport.sent[afterSnapshot], "\"type\":\"command.accepted\""));
  EXPECT_TRUE(has(transport.sent[afterSnapshot + 1], "\"type\":\"command.progress\""));

  // Simulate the reader applying the page jump and the render frame settling.
  host.state.reader.pageIndex = 6;
  host.settled = 1;
  host.navPoll = NavigationPoll::Settled;
  service.poll(1200);
  bool sawResult = false;
  for (size_t i = afterSnapshot; i < transport.sent.size(); ++i) {
    if (has(transport.sent[i], "\"type\":\"command.result\"")) {
      sawResult = true;
      EXPECT_TRUE(has(transport.sent[i], "\"command_id\":\"e2e-1\""));
      EXPECT_TRUE(has(transport.sent[i], "\"status\":\"succeeded\""));
      EXPECT_TRUE(has(transport.sent[i], "\"page_index\":6"));
    }
  }
  EXPECT_TRUE(sawResult);
  bool sawDelta = false;
  for (size_t i = afterSnapshot; i < transport.sent.size(); ++i) {
    if (has(transport.sent[i], "\"type\":\"state.delta\"")) {
      sawDelta = true;
      EXPECT_TRUE(has(transport.sent[i], "\"state_version\":2"));
      EXPECT_TRUE(has(transport.sent[i], "\"changes\":{\"reader\":"));
    }
  }
  EXPECT_TRUE(sawDelta);

  // Malformed inbound frame becomes protocol.error on the next poll.
  const std::string bad = "{\"type\":\"command.request\",\"protocol_version\":3}";
  const size_t beforeBad = transport.sent.size();
  service.onTextFrame(bad.c_str(), bad.size());
  EXPECT_EQ(transport.sent.size(), beforeBad);
  service.poll(1300);
  ASSERT_GT(transport.sent.size(), beforeBad);
  EXPECT_TRUE(has(transport.last(), "\"type\":\"protocol.error\""));
  EXPECT_TRUE(has(transport.last(), "\"code\":\"BAD_PROTOCOL\""));
}

struct CatalogHost : FakeHost {
  int resets = 0;
  int pendingChunks = 0;
  void twinCatalogReset() override {
    ++resets;
    pendingChunks = 2;
  }
  size_t twinCatalogNextFrame(const char*, char* out, size_t cap) override {
    if (pendingChunks == 0) return 0;
    return static_cast<size_t>(std::snprintf(out, cap, "{\"type\":\"catalog.chunk\"}"));
  }
  void twinCatalogFrameSent() override { --pendingChunks; }
};

TEST(TwinService, SendsCatalogAfterStateAndAgainOnReconnect) {
  CatalogHost host;
  FakeTransport transport;
  Service service;
  service.configure("dev-1", "boot-1", &transport, &host);

  service.poll(1000);  // snapshot has priority
  ASSERT_EQ(transport.sent.size(), 1u);
  EXPECT_TRUE(has(transport.sent[0], "state.snapshot"));
  service.poll(1100);
  service.poll(1200);
  service.poll(1300);
  ASSERT_EQ(transport.sent.size(), 3u);
  EXPECT_TRUE(has(transport.sent[2], "catalog.chunk"));
  EXPECT_EQ(host.resets, 1);

  transport.reconnect();
  service.poll(2000);
  EXPECT_EQ(host.resets, 2);
}
