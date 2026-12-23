"""Protocol, tool allowlist, store and voice-command parser tests (v2 twin)."""

from __future__ import annotations

import json
import time

import pytest

from relay import control_protocol, tool_registry
from relay.control_protocol import (
    ControlProtocolError,
    parse_device_control_event,
)
from relay.tool_registry import ToolError, validate_command
from relay.twin_store import TwinStore
from relay.voice_commands import parse_voice_command, parse_voice_plan


def snapshot(version: int = 1, event: str = "ev1", boot: str = "boot-a", **reader):
    reader_state = {
        "screen": "reader",
        "book_id": "book123",
        "book_title": "测试书",
        "chapter_index": 0,
        "chapter_title": "第一章",
        "page_index": 3,
        "page_count": 10,
        "progress": 0.3,
    }
    reader_state.update(reader)
    return {
        "type": "state.snapshot",
        "protocol_version": 2,
        "device_id": "dev1",
        "schema_version": 2,
        "boot_id": boot,
        "state_version": version,
        "event_id": event,
        "observed_at": "2026-01-01T00:00:00Z",
        "device": {"firmware_version": "1.16.7", "board": "onepage-s3", "wifi": "connected", "audio_state": "idle"},
        "reader": reader_state,
        "selection": {"active": False, "text": "", "passage_ids": []},
        "playback": {"tts": "idle", "music": "idle"},
        "capabilities": {"reader_navigation": True, "tts": True},
    }


def delta(version: int = 2, base: int = 1, event: str = "ev2", boot: str = "boot-a", **changes):
    return {
        "type": "state.delta",
        "protocol_version": 2,
        "device_id": "dev1",
        "schema_version": 2,
        "boot_id": boot,
        "state_version": version,
        "base_state_version": base,
        "event_id": event,
        "observed_at": "2026-01-01T00:00:01Z",
        "changes": changes or {"reader": {"page_index": 4}},
    }


def heartbeat(version: int = 1, event: str = "hb1", boot: str = "boot-a"):
    return {
        "type": "state.heartbeat",
        "protocol_version": 2,
        "device_id": "dev1",
        "schema_version": 2,
        "boot_id": boot,
        "state_version": version,
        "event_id": event,
        "observed_at": "2026-01-01T00:00:02Z",
    }


# ------------------------------------------------------------------ protocol


def test_parse_snapshot_and_builder_shapes():
    msg = parse_device_control_event(json.dumps(snapshot()))
    assert isinstance(msg, control_protocol.StateSnapshot)
    assert msg.reader.page_index == 3
    raw = json.loads(
        control_protocol.command_request(
            command_id="c1",
            task_id="t1",
            device_id="dev1",
            boot_id="boot-a",
            expected_state_version=1,
            action="reader.next_page",
            params={"count": 1},
        )
    )
    assert raw["type"] == "command.request"
    assert raw["protocol_version"] == 2
    assert raw["expected_state_version"] == 1
    assert raw["expires_in_ms"] == 5000
    cancel = json.loads(control_protocol.command_cancel("c1"))
    assert cancel == {"type": "command.cancel", "protocol_version": 2, "command_id": "c1", "reason": "user_cancel"}


@pytest.mark.parametrize(
    "raw",
    [
        "not json",
        "[]",
        json.dumps({"type": "nope", "protocol_version": 2}),
        json.dumps({**snapshot(), "protocol_version": 1}),
        json.dumps({**snapshot(), "schema_version": 3}),
        json.dumps({**snapshot(), "state_version": True}),
        json.dumps({"type": "state.delta", "protocol_version": 2, "boot_id": "b", "state_version": 1,
                    "event_id": "e", "changes": {"unknown": {}}}),
    ],
)
def test_parse_rejects_bad_control_frames(raw):
    with pytest.raises(ControlProtocolError) as exc:
        parse_device_control_event(raw)
    assert exc.value.code == "BAD_PROTOCOL"


def test_playback_info_track_fields_and_backward_compat(tmp_path):
    # Older firmware snapshots omit the new track fields; defaults stay valid.
    msg = parse_device_control_event(json.dumps(snapshot()))
    assert msg.playback.music == "idle"
    assert msg.playback.track_title == ""
    assert msg.playback.track_index == -1
    assert msg.playback.track_count == 0

    playing = snapshot(version=2, event="ev2")
    playing["playback"] = {
        "tts": "idle",
        "music": "playing",
        "track_title": "晴天",
        "track_index": 2,
        "track_count": 12,
    }
    parsed = parse_device_control_event(json.dumps(playing))
    assert isinstance(parsed, control_protocol.StateSnapshot)
    assert parsed.playback.music == "playing"
    assert parsed.playback.track_title == "晴天"
    assert parsed.playback.track_index == 2
    assert parsed.playback.track_count == 12

    store = TwinStore(tmp_path / "twin.db")
    store.open()
    store.apply_event("dev1", parse_device_control_event(json.dumps(snapshot())), now=100.0)
    # Deltas carry only the playback fields that changed; the store shallow-
    # merges them into the projected playback section.
    store.apply_event(
        "dev1",
        parse_device_control_event(
            json.dumps(
                delta(
                    version=2,
                    base=1,
                    event="ev-play",
                    playback={"music": "playing", "track_title": "晴天", "track_index": 0, "track_count": 3},
                )
            )
        ),
        now=101.0,
    )
    playback = store.get_device("dev1", now=102.0)["state"]["playback"]
    assert playback["tts"] == "idle"
    assert playback["music"] == "playing"
    assert playback["track_title"] == "晴天"
    assert playback["track_index"] == 0
    assert playback["track_count"] == 3
    store.close()


def test_command_result_normalizes_string_error():
    msg = parse_device_control_event(
        json.dumps(
            {
                "type": "command.result",
                "protocol_version": 2,
                "command_id": "c1",
                "status": "failed",
                "error": "OUT_OF_RANGE",
            }
        )
    )
    assert isinstance(msg, control_protocol.CommandResult)
    assert msg.error.code == "OUT_OF_RANGE"


# ---------------------------------------------------------------- voice parser


@pytest.mark.parametrize(
    "text,action,params,kind",
    [
        ("下一页。", "reader.next_page", {"count": 1}, "next"),
        ("下一頁", None, None, None),  # traditional not in MVP allowlist
        ("上一页", "reader.previous_page", {"count": 1}, "prev"),
        ("停止", "tts.stop", {}, "stop"),
        ("不要再读了", None, None, None),
        ("取消", "tts.stop", {}, "cancel"),
        ("翻到第 12 页", "reader.goto_page", {"page": 12}, "goto"),
        ("跳到第十二页", "reader.goto_page", {"page": 12}, "goto"),
        ("先翻到第四页", "reader.goto_page", {"page": 4}, "goto"),
        ("go to page 7", "reader.goto_page", {"page": 7}, "goto"),
        ("next page", "reader.next_page", {"count": 1}, "next"),
        ("下一页讲什么", None, None, None),
        ("今天天气怎么样", None, None, None),
        ("翻到第 0 页", None, None, None),
        ("打开万年历", "app.open_calendar", {}, "open_calendar"),
        ("打开日历", "app.open_calendar", {}, "open_calendar"),
        ("回到首页", "app.go_home", {}, "home"),
        ("打开万年历讲什么", None, None, None),
        # Real firmware UI labels.
        ("浏览文件", "app.open_files", {}, "app.open_files"),
        ("最近书籍", "app.open_recents", {}, "app.open_recents"),
        ("生字词", "app.open_review", {}, "app.open_review"),
        ("系统设置", "app.open_settings", {}, "app.open_settings"),
        ("市场行情", "app.open_markets", {}, "app.open_markets"),
        ("打开 AI 助手", "app.open_ai", {}, "app.open_ai"),
        ("打开语音助手", "app.open_voice", {}, "app.open_voice"),
        ("打开多媒体", "app.open_multimedia", {}, "app.open_multimedia"),
        ("选择章节", "reader.open_chapters", {}, "reader.open_chapters"),
        ("AI书童", "reader.open_ask_ai", {}, "reader.open_ask_ai"),
        ("章节摘要", "reader.open_chapter_summary", {}, "reader.open_chapter_summary"),
        ("全书导读", "reader.open_book_intro", {}, "reader.open_book_intro"),
        ("朗读模式", "reader.start_read_aloud", {}, "reader.start_read_aloud"),
        ("查字典", "reader.open_dictionary", {}, "reader.open_dictionary"),
        ("跳转到 %", "reader.open_progress", {}, "reader.open_progress"),
        ("以二维码显示本页", "reader.open_qr", {}, "reader.open_qr"),
        ("行下虚线设置", "reader.open_ruled_lines", {}, "reader.open_ruled_lines"),
        ("同步进度", "reader.open_sync", {}, "reader.open_sync"),
        ("结束专注", "reader.end_focus_timer", {}, "reader.end_focus_timer"),
        ("阅读方向", "reader.rotate_screen", {}, "reader.rotate_screen"),
        ("自动翻页（每分钟页数）", "reader.toggle_auto_page_turn", {}, "reader.toggle_auto_page_turn"),
        ("删除书籍缓存", "reader.delete_cache", {}, "reader.delete_cache"),
        # Natural music requests open Multimedia and auto-play the first track.
        ("想听歌了", "media.play", {}, "media.play"),
        ("播放音乐", "media.play", {}, "media.play"),
        ("播放第 2 首歌", "media.play", {"index": 1}, "media.play"),
        ("来第二首", "media.play", {"index": 1}, "media.play"),
        ("播放第128首", "media.play", {"index": 127}, "media.play"),
        ("播放第 129 首歌", None, None, None),
        ("播放第 0 首歌", None, None, None),
    ],
)
def test_parse_voice_command(text, action, params, kind):
    cmd = parse_voice_command(text)
    if action is None:
        assert cmd is None
    else:
        assert cmd is not None
        assert cmd.action == action
        assert cmd.params == params
        assert cmd.kind == kind


@pytest.mark.parametrize(
    "text,action",
    [
        # Observed on-device ASR transcripts for "打开飞鸽传书" and
        # "打开脚注" must still hit the deterministic fast path.
        ("打开飞歌传输", "app.open_pigeon"),
        ("飞歌传输", "app.open_pigeon"),
        ("打开飞鸽传输", "app.open_pigeon"),
        ("打开飞歌传书", "app.open_pigeon"),
        ("飞鸽传输", "app.open_pigeon"),
        ("打开飞哥传书", "app.open_pigeon"),
        ("打开脚柱", "reader.open_footnotes"),
        ("脚柱", "reader.open_footnotes"),
        ("打开脚住", "reader.open_footnotes"),
        ("打开角注", "reader.open_footnotes"),
        ("打开脚注列表", "reader.open_footnotes"),
    ],
)
def test_parse_voice_command_asr_homophones(text, action):
    cmd = parse_voice_command(text)
    assert cmd is not None, text
    assert cmd.action == action


@pytest.mark.parametrize(
    "text,action",
    [
        # Menu-label aliases and ASR variants beyond the canonical labels.
        ("生子词", "app.open_review"),
        ("打开生子词", "app.open_review"),
        ("生词本", "app.open_review"),
        ("打开生词本", "app.open_review"),
        ("今日生字词", "app.open_review"),
        ("复习生字词", "app.open_review"),
        ("打开阅读管理器", "app.open_management"),
        ("微信阅读", "app.open_weread"),
        ("文件传送", "app.open_transfer"),
        ("爱助手", "app.open_ai"),
        ("ai hub", "app.open_ai"),
    ],
)
def test_parse_voice_command_extended_menu_aliases(text, action):
    cmd = parse_voice_command(text)
    assert cmd is not None, text
    assert cmd.action == action


@pytest.mark.parametrize(
    "text,action,params",
    [
        ("播放周杰伦的《晴天》", "media.play", {"query": "周杰伦 晴天"}),
        ("我想听周杰伦的《晴天》", "media.play", {"query": "周杰伦 晴天"}),
        ("播放《晴天》", "media.play", {"query": "晴天"}),
        ("播放周杰伦的歌", "media.play", {"query": "周杰伦"}),
        ("放一首晴天", "media.play", {"query": "晴天"}),
        ("来一首晴天", "media.play", {"query": "晴天"}),
        ("我想听周杰伦的晴天", "media.play", {"query": "周杰伦的晴天"}),
        ("播放周杰伦的《七里香》这首歌", "media.play", {"query": "周杰伦 七里香"}),
        ("打开《三体》", "app.open_book", {"query": "三体"}),
        ("打开三体", "app.open_book", {"query": "三体"}),
        ("我想看三体这本书", "app.open_book", {"query": "三体"}),
        ("打开《三体：黑暗森林》", "app.open_book", {"query": "三体：黑暗森林"}),
        ("找一本三体", "app.open_book", {"query": "三体"}),
        ("打开三体这本书吧", "app.open_book", {"query": "三体"}),
        ("打开《再见》", "app.open_book", {"query": "再见"}),
        ("播放晴天吧", "media.play", {"query": "晴天"}),
    ],
)
def test_parse_voice_goal_targets(text, action, params):
    cmd = parse_voice_command(text)
    assert cmd is not None, text
    assert cmd.action == action
    assert cmd.params == params
    assert cmd.kind == action


@pytest.mark.parametrize(
    "text",
    [
        "帮我打开那个设置",
        "这本书讲了什么",
        "打开显示设置然后讲个故事",
        "听晴天",
        "听说明天会下雨",
        "看三体",
        "找一本书",
        "打开一本书",
        "打开一本",
    ],
)
def test_parse_voice_goal_guards_do_not_hijack_chat(text):
    assert parse_voice_command(text) is None


def test_parse_voice_plan_compound_goal_steps():
    plan = parse_voice_plan("播放周杰伦的《晴天》然后回到首页")
    assert [(c.action, c.params) for c in plan] == [
        ("media.play", {"query": "周杰伦 晴天"}),
        ("app.go_home", {}),
    ]
    plan = parse_voice_plan("打开《三体》，然后回到首页")
    assert [(c.action, c.params) for c in plan] == [
        ("app.open_book", {"query": "三体"}),
        ("app.go_home", {}),
    ]
    plan = parse_voice_plan("打开《三体》然后打开《活着》")
    assert [(c.action, c.params) for c in plan] == [
        ("app.open_book", {"query": "三体"}),
        ("app.open_book", {"query": "活着"}),
    ]
    assert parse_voice_plan("打开显示设置然后讲个故事") is None


def test_parse_voice_plan_compound():
    from relay.voice_commands import parse_voice_plan

    assert [c.action for c in parse_voice_plan("下一页")] == ["reader.next_page"]
    plan = parse_voice_plan("停止朗读，然后翻到第 5 页")
    assert plan is not None
    assert [(c.action, c.params) for c in plan] == [
        ("tts.stop", {}),
        ("reader.goto_page", {"page": 5}),
    ]
    # ASR transcript observed on-device for "先翻到第4页，然后下一页":
    # Chinese numeral plus leading sequencing word, no comma.
    plan = parse_voice_plan("先翻到第四页然后下一页")
    assert plan is not None
    assert [(c.action, c.params) for c in plan] == [
        ("reader.goto_page", {"page": 4}),
        ("reader.next_page", {"count": 1}),
    ]
    plan = parse_voice_plan("停止朗读，然后想听歌了")
    assert plan is not None
    assert [(c.action, c.params) for c in plan] == [
        ("tts.stop", {}),
        ("media.play", {}),
    ]
    plan = parse_voice_plan("打开多媒体，然后播放第 2 首歌")
    assert plan is not None
    assert [(c.action, c.params) for c in plan] == [
        ("app.open_multimedia", {}),
        ("media.play", {"index": 1}),
    ]
    # Local SenseVoice appends emoji to some Chinese transcripts; they must not
    # defeat the fast path (observed on-device: "想听歌了然后回到首页😊").
    plan = parse_voice_plan("想听歌了然后回到首页😊")
    assert plan is not None
    assert [(c.action, c.params) for c in plan] == [
        ("media.play", {}),
        ("app.go_home", {}),
    ]
    assert parse_voice_command("打开万年历😊").action == "app.open_calendar"
    # Every part must be a complete fast-path command; otherwise fall through
    # to the LLM so nothing is half executed.
    assert parse_voice_plan("下一页然后讲什么") is None
    assert parse_voice_plan("然后") is None
    assert parse_voice_plan("先讲什么") is None


# --------------------------------------------------------------- tool registry


def _device(store: TwinStore, now: float = 1000.0):
    store.open()
    store.apply_event("dev1", parse_device_control_event(json.dumps(snapshot())), now=now)
    return store.get_device("dev1", now=now)


def test_tool_registry_strict_schema_and_allowlist(tmp_path):
    store = TwinStore(tmp_path / "twin.db")
    dev = _device(store)
    assert validate_command("device.get_state", {}, dev)["action"] == "device.get_state"
    assert validate_command("reader.next_page", {"count": 2}, dev)["params"] == {"count": 2}
    with pytest.raises(ToolError) as exc:
        validate_command("reader.next_page", {"count": True}, dev)
    assert exc.value.code == "INVALID_PARAMS"
    with pytest.raises(ToolError) as exc:
        validate_command("reader.next_page", {"count": 1, "extra": 1}, dev)
    assert exc.value.code == "INVALID_PARAMS"
    with pytest.raises(ToolError) as exc:
        validate_command("system.exec", {}, dev)
    assert exc.value.code == "UNSUPPORTED_ACTION"
    with pytest.raises(ToolError) as exc:
        validate_command("reader.goto_page", {"page": 11}, dev)
    assert exc.value.code == "OUT_OF_RANGE"
    with pytest.raises(ToolError) as exc:
        validate_command("reader.next_page", {"count": 1}, dev, expected_state_version=9)
    assert exc.value.code == "STALE_STATE"
    # App navigation needs no fresh reader projection and takes no parameters.
    assert validate_command("app.open_calendar", {}, dev)["action"] == "app.open_calendar"
    assert validate_command("app.go_home", {}, dev)["action"] == "app.go_home"
    assert validate_command("app.open_ai", {}, dev)["action"] == "app.open_ai"
    with pytest.raises(ToolError) as exc:
        validate_command("app.open_calendar", {"page": 1}, dev)
    assert exc.value.code == "INVALID_PARAMS"
    # media.play takes an optional 0-based index in 0..127, or a query.
    assert validate_command("media.play", {}, dev)["params"] == {"index": 0}
    assert validate_command("media.play", {"index": 5}, dev)["params"] == {"index": 5}
    assert validate_command("media.play", {"index": 127}, dev)["params"] == {"index": 127}
    assert validate_command("media.play", {"query": " 周杰伦 晴天 "}, dev)["params"] == {
        "query": "周杰伦 晴天"
    }
    assert validate_command("app.open_book", {"query": " 三体 "}, dev)["params"] == {
        "query": "三体"
    }
    assert "app.open_book" in tool_registry.TOOLS
    assert control_protocol.CommandErrorCode.NOT_FOUND.value == "NOT_FOUND"
    assert tool_registry.NOT_FOUND == "NOT_FOUND"
    for bad in (
        {"index": -1},
        {"index": 128},
        {"index": True},
        {"index": "1"},
        {"index": 1.0},
        {"index": 1, "page": 2},
        {"count": 1},
        {"index": 1, "query": "晴天"},
        {"query": ""},
        {"query": "   "},
        {"query": 5},
        {"query": "a\nb"},
        {"query": "x" * 81},
        {"query": "😀" * 64},
        {"query": "晴天", "extra": 1},
    ):
        with pytest.raises(ToolError) as exc:
            validate_command("media.play", bad, dev)
        assert exc.value.code == "INVALID_PARAMS", bad
    for bad in (
        {},
        {"query": ""},
        {"query": "   "},
        {"query": 1},
        {"query": "a\tb"},
        {"query": "x" * 81},
        {"query": "三体", "index": 1},
        {"query": "三体", "page": 1},
    ):
        with pytest.raises(ToolError) as exc:
            validate_command("app.open_book", bad, dev)
        assert exc.value.code == "INVALID_PARAMS", bad
    store.close()


def test_tool_registry_requires_fresh_reader(tmp_path):
    store = TwinStore(tmp_path / "twin.db")
    dev = _device(store)
    home = _device(store)  # same snapshot; mutate projection through a delta
    store.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(delta(version=2, base=1, reader={"screen": "home"}))),
        now=1001.0,
    )
    dev = store.get_device("dev1", now=1001.0)
    with pytest.raises(ToolError) as exc:
        validate_command("reader.next_page", {}, dev)
    assert exc.value.code == "NOT_AVAILABLE"
    # stale projection (clock well past stale_seconds)
    dev = store.get_device("dev1", now=5000.0)
    with pytest.raises(ToolError) as exc:
        validate_command("reader.next_page", {}, dev)
    assert exc.value.code == "STALE_STATE"
    # emergency stop remains allowed on stale state
    assert validate_command("tts.stop", {}, dev)["emergency"] is True
    store.close()


# ------------------------------------------------------------------- twin store


def test_store_orders_snapshots_and_deltas(tmp_path):
    store = TwinStore(tmp_path / "twin.db", stale_seconds=30)
    store.open()
    r1 = store.apply_event("dev1", parse_device_control_event(json.dumps(snapshot())), now=100.0)
    assert r1["accepted"] and r1["state_version"] == 1
    rec = store.get_device("dev1", now=101.0)
    assert rec["freshness"] == "fresh"
    assert rec["state"]["reader"]["page_index"] == 3

    r2 = store.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(delta(version=2, base=1, reader={"page_index": 4}))),
        now=102.0,
    )
    assert r2["accepted"] and r2["state_version"] == 2
    assert store.get_device("dev1", now=103.0)["state"]["reader"]["page_index"] == 4

    # duplicate event id
    rdup = store.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(delta(version=2, base=1, event="ev2"))),
        now=104.0,
    )
    assert rdup["duplicate"] is True and not rdup["accepted"]

    # gap requires snapshot
    gap = store.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(delta(version=5, base=4, event="ev5"))),
        now=105.0,
    )
    assert gap["request_snapshot"] is True and gap["reason"] == "version_gap"
    rec = store.get_device("dev1", now=106.0)
    assert rec["needs_snapshot"] is True and rec["freshness"] == "stale"

    # stale version ignored
    stale = store.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(delta(version=2, base=1, event="ev-old"))),
        now=107.0,
    )
    assert stale["reason"] == "stale_version" and not stale["accepted"]

    # fresh snapshot calibrates and clears needs_snapshot
    snap = store.apply_event(
        "dev1", parse_device_control_event(json.dumps(snapshot(version=6, event="ev6"))), now=108.0
    )
    assert snap["accepted"] and not snap["request_snapshot"]
    rec = store.get_device("dev1", now=109.0)
    assert rec["freshness"] == "fresh" and rec["state_version"] == 6 and not rec["needs_snapshot"]
    store.close()


def test_store_boot_change_heartbeat_and_restart_recovery(tmp_path):
    db = tmp_path / "twin.db"
    store = TwinStore(db, stale_seconds=10)
    store.open()
    store.apply_event("dev1", parse_device_control_event(json.dumps(snapshot())), now=100.0)
    # heartbeat ahead triggers resync
    hb = store.apply_event("dev1", parse_device_control_event(json.dumps(heartbeat(version=3, event="hb3"))), now=101.0)
    assert hb["request_snapshot"] and store.get_device("dev1", now=102.0)["needs_snapshot"]
    # unknown boot delta cannot be projected
    other = store.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(delta(version=1, base=None, event="d-newboot", boot="boot-b"))),
        now=103.0,
    )
    assert other["request_snapshot"]
    # new boot snapshot replaces
    snap = store.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(snapshot(version=1, event="s-newboot", boot="boot-b"))),
        now=104.0,
    )
    assert snap["accepted"]
    assert store.get_device("dev1", now=105.0)["boot_id"] == "boot-b"
    # stale if time passes
    assert store.get_device("dev1", now=200.0)["freshness"] == "stale"
    store.close()

    # Restart: persisted snapshot stays, but must calibrate before fresh.
    store2 = TwinStore(db, stale_seconds=10)
    store2.open()
    rec = store2.get_device("dev1", now=201.0)
    assert rec["state_version"] == 1 and rec["boot_id"] == "boot-b"
    assert rec["online"] is False and rec["needs_snapshot"] is True and rec["freshness"] == "stale"
    # reconnect snapshot restores fresh
    store2.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(snapshot(version=2, event="s-reconnect", boot="boot-b"))),
        now=202.0,
    )
    assert store2.get_device("dev1", now=203.0)["freshness"] == "fresh"
    store2.close()


def test_store_never_seen_is_unknown(tmp_path):
    store = TwinStore(tmp_path / "twin.db")
    store.open()
    assert store.get_device("missing") is None
    store.mark_online("missing")
    rec = store.get_device("missing")
    assert rec["freshness"] == "unknown" and rec["online"] is True
    store.close()


def test_store_command_lifecycle_persists(tmp_path):
    db = tmp_path / "twin.db"
    store = TwinStore(db)
    store.open()
    store.create_command(
        {
            "command_id": "c1",
            "device_id": "dev1",
            "task_id": "t1",
            "request_id": "r1",
            "action": "reader.next_page",
            "params": {"count": 1},
            "status": "sent",
            "risk": "L1",
            "created_at": 1.0,
            "updated_at": 1.0,
            "expires_at": 10.0,
        }
    )
    accepted = store.record_command_frame(
        "dev1",
        parse_device_control_event(
            json.dumps({"type": "command.accepted", "protocol_version": 2, "command_id": "c1",
                        "task_id": "t1", "state_version": 1})
        ),
    )
    assert accepted["status"] == "accepted"
    result = store.record_command_frame(
        "dev1",
        parse_device_control_event(
            json.dumps(
                {
                    "type": "command.result",
                    "protocol_version": 2,
                    "command_id": "c1",
                    "task_id": "t1",
                    "status": "succeeded",
                    "started_state_version": 1,
                    "completed_state_version": 2,
                    "result": {"page_index": 4},
                }
            )
        ),
    )
    assert result["status"] == "succeeded" and result["result"]["page_index"] == 4
    assert result["completed_state_version"] == 2
    store.close()

    store2 = TwinStore(db)
    store2.open()
    rec = store2.get_command("c1")
    assert rec["status"] == "succeeded" and rec["params"] == {"count": 1}
    assert any(a["event"] == "command.succeeded" and a["command_id"] == "c1" for a in store2.list_audit("dev1"))
    store2.close()


# Every menu/screen action the relay can send must have a deterministic voice
# phrase, and every phrase must map to an allowlisted tool.
ALL_MENU_VOICE_PHRASES = {
    # Exact Home tile labels and Reader menu labels from the zh-CN firmware
    # translations, plus the media.play natural phrase.
    "app.open_settings": "系统设置",
    "app.open_files": "浏览文件",
    "app.open_recents": "最近书籍",
    "app.open_review": "生字词",
    "app.open_management": "阅读管理",
    "app.open_weread": "微信读书",
    "app.open_markets": "市场行情",
    "app.open_ai": "AI 助手",
    "app.open_voice": "语音助手",
    "app.open_multimedia": "多媒体",
    "app.open_transfer": "文件传输",
    "app.open_pigeon": "飞鸽传书",
    "media.play": "想听歌了",
    "reader.open_menu": "阅读菜单",
    "reader.open_chapters": "选择章节",
    "reader.open_footnotes": "脚注",
    "reader.open_bookmarks": "书签",
    "reader.toggle_bookmark": "切换书签",
    "reader.open_ask_ai": "AI书童",
    "reader.open_chapter_summary": "章节摘要",
    "reader.open_book_intro": "全书导读",
    "reader.start_read_aloud": "朗读模式",
    "reader.open_voice_note": "语音书签",
    "reader.open_dictionary": "查字典",
    "reader.open_progress": "跳转到 %",
    "reader.open_qr": "以二维码显示本页",
    "reader.open_ruled_lines": "行下虚线设置",
    "reader.open_settings": "阅读设置",
    "reader.open_sync": "同步进度",
    "reader.open_focus_timer": "专注计时",
    "reader.end_focus_timer": "结束专注",
    "reader.rotate_screen": "阅读方向",
    "reader.toggle_auto_page_turn": "自动翻页（每分钟页数）",
    "reader.take_screenshot": "截图",
    "reader.delete_cache": "删除书籍缓存",
}


def test_every_menu_operation_has_voice_phrase_and_tool():
    from relay.tool_registry import TOOLS

    for action, phrase in ALL_MENU_VOICE_PHRASES.items():
        assert action in TOOLS, action
        cmd = parse_voice_command(phrase)
        assert cmd is not None, phrase
        assert cmd.action == action, (phrase, cmd.action)


def test_tool_descriptions_use_real_firmware_labels():
    from relay.tool_registry import TOOLS

    labels = {
        "app.open_settings": "系统设置",
        "app.open_files": "浏览文件",
        "app.open_recents": "最近书籍",
        "app.open_review": "生字词",
        "app.open_management": "阅读管理",
        "app.open_weread": "微信读书",
        "app.open_markets": "市场行情",
        "app.open_ai": "AI 助手",
        "app.open_multimedia": "多媒体",
        "app.open_transfer": "文件传输",
        "app.open_pigeon": "飞鸽传书",
        "reader.open_chapters": "选择章节",
        "reader.open_ask_ai": "AI书童",
        "reader.open_chapter_summary": "章节摘要",
        "reader.open_book_intro": "全书导读",
        "reader.open_progress": "跳转到 %",
        "reader.open_qr": "以二维码显示本页",
        "reader.open_ruled_lines": "行下虚线设置",
        "reader.open_sync": "同步进度",
        "reader.end_focus_timer": "结束专注",
        "reader.rotate_screen": "阅读方向",
        "reader.toggle_auto_page_turn": "自动翻页（每分钟页数）",
        "reader.delete_cache": "删除书籍缓存",
    }
    for action, label in labels.items():
        assert label in TOOLS[action].description, action


def test_reader_menu_actions_require_reader_screen(tmp_path):
    store = TwinStore(tmp_path / "twin.db")
    dev = _device(store)
    assert validate_command("reader.open_chapters", {}, dev)["action"] == "reader.open_chapters"
    assert validate_command("reader.open_dictionary", {}, dev)["action"] == "reader.open_dictionary"
    store.apply_event(
        "dev1",
        parse_device_control_event(json.dumps(delta(version=2, base=1, reader={"screen": "home"}))),
        now=1001.0,
    )
    dev = store.get_device("dev1", now=1001.0)
    with pytest.raises(ToolError) as exc:
        validate_command("reader.open_chapters", {}, dev)
    assert exc.value.code == "NOT_AVAILABLE"
    assert validate_command("app.open_settings", {}, dev)["action"] == "app.open_settings"
    store.close()
