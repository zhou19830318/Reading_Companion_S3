"""TwinService lifecycle, idempotency, timeout, cancel and voice fast path."""

from __future__ import annotations

import asyncio
import json

import pytest

from relay import control_protocol
from relay.config import Settings
from relay.control_protocol import parse_device_control_event
from relay.twin_service import TwinError, TwinService
from relay.twin_store import TwinStore


class FakeWebSocket:
    def __init__(self) -> None:
        self.sent: list[dict] = []
        self.closed: tuple[int, str] | None = None

    async def send_text(self, frame: str) -> None:
        self.sent.append(json.loads(frame))

    async def close(self, code: int = 1000, reason: str = "") -> None:
        self.closed = (code, reason)


def snapshot(version: int = 1, event: str = "ev1", boot: str = "boot-a", page: int = 3, count: int = 10):
    return {
        "type": "state.snapshot",
        "protocol_version": 2,
        "device_id": "dev1",
        "schema_version": 2,
        "boot_id": boot,
        "state_version": version,
        "event_id": event,
        "device": {"firmware_version": "1.16.7", "board": "onepage-s3", "wifi": "connected", "audio_state": "idle"},
        "reader": {
            "screen": "reader",
            "book_id": "book123",
            "book_title": "测试书",
            "chapter_index": 0,
            "chapter_title": "第一章",
            "page_index": page,
            "page_count": count,
            "progress": 0.3,
        },
        "selection": {"active": False, "text": "", "passage_ids": []},
        "playback": {"tts": "idle", "music": "idle"},
        "capabilities": {"reader_navigation": True},
    }


def frame(event_type: str, **fields):
    return parse_device_control_event(json.dumps({"type": event_type, "protocol_version": 2, **fields}))


async def wait_frame(ws: FakeWebSocket, event_type: str, timeout: float = 1.0) -> dict:
    deadline = asyncio.get_running_loop().time() + timeout
    while True:
        for i, msg in enumerate(ws.sent):
            if msg.get("type") == event_type:
                return ws.sent.pop(i)
        if asyncio.get_running_loop().time() > deadline:
            raise AssertionError(f"no {event_type} frame; saw {[m.get('type') for m in ws.sent]}")
        await asyncio.sleep(0.01)


async def setup(tmp_path, **env):
    values = {
        "RELAY_DEVICE_TOKEN": "t",
        "TWIN_RESULT_GRACE_MS": "0",
        "TWIN_STALE_SECONDS": "30",
        "TWIN_VOICE_COMMAND_WAIT_MS": "1000",
    }
    values.update(env)
    settings = Settings(**values)
    store = TwinStore(tmp_path / "twin.db", stale_seconds=settings.twin_stale_seconds)
    store.open()
    svc = TwinService(settings, store)
    ws = FakeWebSocket()
    conn = await svc.connect("dev1", ws)
    await svc.handle_event("dev1", frame("state.snapshot", **{k: v for k, v in snapshot().items() if k not in ("type", "protocol_version")}))
    await wait_frame(ws, "state.request_snapshot")
    return svc, store, ws, conn


async def cleanup(svc, store, conn):
    await conn.stop()
    await svc.shutdown()
    store.close()


@pytest.mark.asyncio
async def test_command_roundtrip_wait_and_audit(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(
            svc.submit_command(
                "dev1",
                "reader.next_page",
                {"count": 1},
                command_id="cmd-1",
                task_id="task-1",
                request_id="req-1",
                wait_ms=2000,
            )
        )
        req = await wait_frame(ws, "command.request")
        assert req["command_id"] == "cmd-1"
        assert req["task_id"] == "task-1"
        assert req["action"] == "reader.next_page"
        assert req["expected_state_version"] == 1
        assert req["protocol_version"] == 2
        await svc.handle_event(
            "dev1",
            frame("command.accepted", command_id="cmd-1", task_id="task-1", state_version=1),
        )
        await svc.handle_event(
            "dev1",
            frame("command.progress", command_id="cmd-1", task_id="task-1", stage="rendering", state_version=1),
        )
        assert store.get_command("cmd-1")["status"] == "executing"
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id="cmd-1",
                task_id="task-1",
                device_id="dev1",
                boot_id="boot-a",
                status="succeeded",
                started_state_version=1,
                completed_state_version=2,
                result={"page_index": 4, "page_count": 10},
            ),
        )
        record = await asyncio.wait_for(task, timeout=1)
        assert record["status"] == "succeeded"
        assert record["result"]["page_index"] == 4
        assert record["completed_state_version"] == 2
        audit_events = [entry["event"] for entry in store.list_audit("dev1")]
        assert "command.created" in audit_events
        assert "command.sent" in audit_events
        assert "command.accepted" in audit_events
        assert "command.progress" in audit_events
        assert "command.succeeded" in audit_events
        accepted_audit = next(e for e in store.list_audit("dev1") if e["event"] == "command.accepted")
        assert accepted_audit["task_id"] == "task-1"
        assert accepted_audit["request_id"] == "req-1"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_stale_state_rejects_reader_command(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        # A gap sets needs_snapshot => projection is stale.
        await svc.handle_event(
            "dev1",
            frame(
                "state.delta",
                device_id="dev1",
                schema_version=2,
                boot_id="boot-a",
                state_version=4,
                base_state_version=1,
                event_id="gap",
                changes={"reader": {"page_index": 5}},
            ),
        )
        assert store.get_device("dev1")["freshness"] == "stale"
        with pytest.raises(TwinError) as exc:
            await svc.submit_command("dev1", "reader.next_page", {})
        assert exc.value.code == "STALE_STATE"
        # The gap requested a fresh snapshot; no command.request was sent.
        await wait_frame(ws, "state.request_snapshot")
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        # Emergency stop is allowed even on a stale projection.
        await svc.submit_command("dev1", "tts.stop", {})
        stop_req = await wait_frame(ws, "command.request")
        assert stop_req["action"] == "tts.stop" and stop_req["priority"] == "emergency"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_duplicate_command_id_never_re_executes(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        first = await svc.submit_command("dev1", "reader.next_page", {}, command_id="dup-1")
        assert first["status"] == "sent"
        req = await wait_frame(ws, "command.request")
        assert req["command_id"] == "dup-1"
        second = await svc.submit_command("dev1", "reader.next_page", {}, command_id="dup-1")
        assert second["duplicate"] is True
        await asyncio.sleep(0.05)
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        with pytest.raises(TwinError) as exc:
            await svc.submit_command("dev1", "reader.previous_page", {}, command_id="dup-1")
        assert exc.value.code == "DUPLICATE_COMMAND"
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id="dup-1",
                status="succeeded",
                completed_state_version=2,
                result={"page_index": 4},
            ),
        )
        third = await svc.submit_command("dev1", "reader.next_page", {}, command_id="dup-1")
        assert third["duplicate"] is True and third["status"] == "succeeded"
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_command_ttl_timeout_and_device_expired_rejection(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        await svc.submit_command("dev1", "reader.goto_page", {"page": 5}, command_id="ttl-1", expires_in_ms=100)
        await wait_frame(ws, "command.request")
        await asyncio.sleep(0.25)
        record = store.get_command("ttl-1")
        assert record["status"] == "timeout"
        assert record["error_code"] == "TIMEOUT"
        assert any(e["event"] == "command.timeout" for e in store.list_audit("dev1"))

        await svc.submit_command("dev1", "reader.next_page", {}, command_id="exp-1")
        await wait_frame(ws, "command.request")
        await svc.handle_event(
            "dev1",
            frame("command.rejected", command_id="exp-1", code="COMMAND_EXPIRED", message="ttl"),
        )
        assert store.get_command("exp-1")["status"] == "rejected"
        assert store.get_command("exp-1")["error_code"] == "COMMAND_EXPIRED"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_cancel_sends_frame_and_waits_for_device_result(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        await svc.submit_command("dev1", "reader.goto_page", {"page": 8}, command_id="slow-1")
        req = await wait_frame(ws, "command.request")
        assert req["command_id"] == "slow-1"
        cancelled = await svc.cancel_command("dev1", "slow-1", "user_cancel")
        assert cancelled["status"] == "cancel_requested"
        cancel_frame = await wait_frame(ws, "command.cancel")
        assert cancel_frame["command_id"] == "slow-1"
        await svc.handle_event("dev1", frame("command.result", command_id="slow-1", status="cancelled"))
        record = store.get_command("slow-1")
        assert record["status"] == "cancelled" and record["error_code"] == "CANCELLED"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_disconnect_fails_inflight_and_offline_submit_is_rejected(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        await svc.submit_command("dev1", "reader.next_page", {}, command_id="inflight-1")
        await wait_frame(ws, "command.request")
        await svc.disconnect("dev1", conn)
        record = store.get_command("inflight-1")
        assert record["status"] == "failed" and record["error_code"] == "DEVICE_OFFLINE"
        assert store.get_device("dev1")["freshness"] == "stale"
        with pytest.raises(TwinError) as exc:
            await svc.submit_command("dev1", "reader.next_page", {})
        assert exc.value.code == "DEVICE_OFFLINE"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_fast_path_uses_device_result(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "翻到第 4 页"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "reader.goto_page"
        assert req["params"] == {"page": 4}
        await svc.handle_event(
            "dev1",
            frame("command.result", command_id=req["command_id"], status="succeeded",
                  completed_state_version=2, result={"page_index": 4}),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply is not None and "第 4 页" in reply and "已翻到" in reply
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_stop_cancels_pending_and_sends_emergency_stop(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        await svc.submit_command("dev1", "reader.goto_page", {"page": 9}, command_id="slow-2")
        await wait_frame(ws, "command.request")
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "停止朗读"))
        # First the open navigation command is cancelled, then tts.stop is sent.
        cancel_frame = await wait_frame(ws, "command.cancel")
        assert cancel_frame["command_id"] == "slow-2"
        stop_req = await wait_frame(ws, "command.request")
        assert stop_req["action"] == "tts.stop" and stop_req["priority"] == "emergency"
        await svc.handle_event(
            "dev1",
            frame("command.result", command_id=stop_req["command_id"], status="succeeded"),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply is not None and "停止" in reply
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_compound_stop_then_goto_waits_for_projection_delta(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        speaking = snapshot(event="ev-speak")
        speaking["playback"] = {"tts": "speaking", "music": "idle"}
        await svc.handle_event(
            "dev1",
            frame("state.snapshot", **{k: v for k, v in speaking.items() if k not in ("type", "protocol_version")}),
        )
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "停止朗读，然后翻到第 5 页"))
        stop_req = await wait_frame(ws, "command.request")
        assert stop_req["action"] == "tts.stop"
        assert stop_req["priority"] == "emergency"
        assert stop_req["expected_state_version"] == 1
        # Device reports stop success before publishing the playback delta.
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=stop_req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=1,
                result={},
            ),
        )
        await asyncio.sleep(0.1)
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        await svc.handle_event(
            "dev1",
            frame(
                "state.delta",
                device_id="dev1",
                schema_version=2,
                boot_id="boot-a",
                state_version=2,
                base_state_version=1,
                event_id="ev-stop-delta",
                observed_at="2026-01-01T00:00:02Z",
                changes={"playback": {"tts": "idle"}},
            ),
        )
        goto_req = await wait_frame(ws, "command.request")
        assert goto_req["action"] == "reader.goto_page"
        assert goto_req["params"] == {"page": 5}
        assert goto_req["expected_state_version"] == 2
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=goto_req["command_id"],
                status="succeeded",
                started_state_version=2,
                completed_state_version=3,
                result={"page_index": 5},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已停止。已翻到第 5 页。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_compound_navigation_waits_for_projection_before_next_command(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "翻到第 4 页，然后下一页"))
        goto_req = await wait_frame(ws, "command.request")
        assert goto_req["action"] == "reader.goto_page"
        assert goto_req["params"] == {"page": 4}
        assert goto_req["expected_state_version"] == 1
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=goto_req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=2,
                result={"page_index": 4},
            ),
        )
        await asyncio.sleep(0.1)
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        await svc.handle_event(
            "dev1",
            frame(
                "state.delta",
                device_id="dev1",
                schema_version=2,
                boot_id="boot-a",
                state_version=2,
                base_state_version=1,
                event_id="ev-goto-delta",
                observed_at="2026-01-01T00:00:02Z",
                changes={"reader": {"page_index": 4}},
            ),
        )
        next_req = await wait_frame(ws, "command.request")
        assert next_req["action"] == "reader.next_page"
        assert next_req["params"] == {"count": 1}
        assert next_req["expected_state_version"] == 2
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=next_req["command_id"],
                status="succeeded",
                started_state_version=2,
                completed_state_version=3,
                result={"page_index": 5},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已翻到第 4 页。已翻到下一页，第 5 页。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_compound_reader_menu_waits_for_projection_before_home(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开目录，然后回到首页"))
        menu_req = await wait_frame(ws, "command.request")
        assert menu_req["action"] == "reader.open_chapters"
        assert menu_req["expected_state_version"] == 1
        # Menu opens synchronously; the result carries the old version and the
        # device publishes the new reader screen in the following delta.
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=menu_req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=1,
                result={},
            ),
        )
        await asyncio.sleep(0.1)
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        await svc.handle_event(
            "dev1",
            frame(
                "state.delta",
                device_id="dev1",
                schema_version=2,
                boot_id="boot-a",
                state_version=2,
                base_state_version=1,
                event_id="ev-menu-delta",
                observed_at="2026-01-01T00:00:02Z",
                changes={"reader": {"screen": "other"}},
            ),
        )
        home_req = await wait_frame(ws, "command.request")
        assert home_req["action"] == "app.go_home"
        assert home_req["expected_state_version"] == 2
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=home_req["command_id"],
                status="succeeded",
                started_state_version=2,
                completed_state_version=2,
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已打开选择章节。已返回首页。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_open_calendar_sends_app_command_and_replies(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开万年历"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "app.open_calendar"
        assert req["params"] == {}
        await svc.handle_event(
            "dev1",
            frame("command.result", command_id=req["command_id"], status="succeeded",
                  completed_state_version=2, result={}),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply is not None and "万年历" in reply
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_open_sync_not_available_reply_explains_precondition(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开同步"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "reader.open_sync"
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "NOT_AVAILABLE", "message": "sync credentials not configured"},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "当前无法打开同步进度，请确认正在阅读并已配置同步账号。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_media_play_opens_multimedia_and_uses_track_title(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "想听歌了"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "media.play"
        assert req["params"] == {"index": 0}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={"track_title": "晴天", "track_index": 0, "track_count": 3},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已打开多媒体，正在播放《晴天》。"

        # "播放第 2 首歌" maps to 0-based index 1 and replies with the real
        # title reported by the device.
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "播放第 2 首歌"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "media.play"
        assert req["params"] == {"index": 1}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=3,
                result={"track_title": "七里香", "track_index": 1, "track_count": 3},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已打开多媒体，正在播放《七里香》。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_media_play_failure_replies_use_device_result(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        # Empty library: NOT_AVAILABLE with track_count=0.
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "想听歌了"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "media.play"
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "NOT_AVAILABLE", "message": "music library is empty"},
                result={"track_index": 0, "track_count": 0},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "音乐库为空，请先放入 MP3 音乐文件。"

        # Out-of-range index: OUT_OF_RANGE with the real library size.
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "播放第 5 首歌"))
        req = await wait_frame(ws, "command.request")
        assert req["params"] == {"index": 4}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "OUT_OF_RANGE", "message": "track index out of range"},
                result={"track_index": 4, "track_count": 2},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "音乐库里只有 2 首歌，找不到第 5 首。"

        # Host did not report a track count (e.g. unsupported device/firmware).
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开多媒体"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "app.open_multimedia"
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=4,
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已打开多媒体。"

        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "想听歌了"))
        req = await wait_frame(ws, "command.request")
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "NOT_AVAILABLE", "message": "multimedia unavailable"},
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "设备当前无法播放音乐。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_compound_media_play_skips_state_settle_and_runs_next_step(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "想听歌了，然后回到首页"))
        play_req = await wait_frame(ws, "command.request")
        assert play_req["action"] == "media.play"
        assert play_req["params"] == {"index": 0}
        assert play_req["expected_state_version"] == 1
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=play_req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=1,
                result={"track_title": "晴天", "track_index": 0, "track_count": 3},
            ),
        )
        # media.play reports its precheck result before the device publishes the
        # screen delta, so the next step must not wait for a projection update.
        home_req = await wait_frame(ws, "command.request", timeout=0.3)
        assert home_req["action"] == "app.go_home"
        assert home_req["expected_state_version"] == 1
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=home_req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=2,
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已打开多媒体，正在播放《晴天》。已返回首页。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_media_play_query_and_not_found_replies(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "播放周杰伦的《晴天》"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "media.play"
        assert req["params"] == {"query": "周杰伦 晴天"}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={
                    "track_title": "晴天",
                    "track_index": 2,
                    "track_count": 10,
                    "query": "周杰伦 晴天",
                },
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已打开多媒体，正在播放《晴天》。"

        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "播放《不存在的歌》"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "media.play"
        assert req["params"] == {"query": "不存在的歌"}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "NOT_FOUND", "message": "track not found"},
                result={"query": "不存在的歌", "track_count": 4},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "音乐库里找不到《不存在的歌》。"

        # Older firmware results may omit the echoed query; fall back to the
        # command params so the reply still names what was requested.
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "播放晴天"))
        req = await wait_frame(ws, "command.request")
        assert req["params"] == {"query": "晴天"}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "NOT_FOUND", "message": "track not found"},
                result={"track_count": 2},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "音乐库里找不到《晴天》。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_open_book_success_not_found_and_unavailable(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开《三体》"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "app.open_book"
        assert req["params"] == {"query": "三体"}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={"book_title": "三体", "query": "三体"},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已打开《三体》。"

        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开不存在的书"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "app.open_book"
        assert req["params"] == {"query": "不存在的书"}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "NOT_FOUND", "message": "book not found"},
                result={"query": "不存在的书"},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "书架里找不到《不存在的书》。"

        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开三体"))
        req = await wait_frame(ws, "command.request")
        assert req["params"] == {"query": "三体"}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "NOT_FOUND", "message": "book not found"},
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "书架里找不到《三体》。"

        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开《三体》"))
        req = await wait_frame(ws, "command.request")
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="failed",
                error={"code": "NOT_AVAILABLE", "message": "book unavailable"},
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "设备当前无法打开该书籍。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_compound_open_book_skips_state_settle_and_runs_next_step(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "打开《三体》，然后回到首页"))
        book_req = await wait_frame(ws, "command.request")
        assert book_req["action"] == "app.open_book"
        assert book_req["params"] == {"query": "三体"}
        assert book_req["expected_state_version"] == 1
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=book_req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=1,
                result={"book_title": "三体", "query": "三体"},
            ),
        )
        # Opening is deferred until Voice closes; the next step must not wait
        # for a projection update.
        home_req = await wait_frame(ws, "command.request", timeout=0.3)
        assert home_req["action"] == "app.go_home"
        assert home_req["expected_state_version"] == 1
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=home_req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=2,
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已打开《三体》。已返回首页。"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_fast_path_unmatched_returns_none(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        assert await svc.handle_voice_transcript("dev1", "请解释一下这句话") is None
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
    finally:
        await cleanup(svc, store, conn)


def test_control_builder_roundtrips_v2_error_code():
    assert control_protocol.CONTROL_PROTOCOL_VERSION == 2


@pytest.mark.asyncio
async def test_voice_open_book_uses_uploaded_catalog_path_without_llm(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        books = [{"path": "/books/三体.epub", "title": "三体", "author": ""}, {"path": "/b/活着.txt", "title": "活着"}]
        await svc.handle_event("dev1", frame("catalog.chunk", offset=0, total=2, books=books[:1]))
        assert store.get_catalog("dev1") == []  # committed only when complete
        await svc.handle_event("dev1", frame("catalog.chunk", offset=1, total=2, books=books[1:]))
        assert len(store.get_catalog("dev1")) == 2

        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "帮我打开山体。"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "app.open_book"
        assert req["params"] == {"query": "/books/三体.epub"}
        await svc.handle_event(
            "dev1",
            frame("command.result", command_id=req["command_id"], status="succeeded",
                  completed_state_version=2, result={"book_title": "三体"}),
        )
        assert await asyncio.wait_for(task, timeout=1) == "已打开《三体》。"
    finally:
        await cleanup(svc, store, conn)


# --------------------------------------------- sensitive confirm / clarification
@pytest.mark.asyncio
async def test_delete_cache_voice_needs_confirmation_then_executes(tmp_path):
    from relay.transcript import LOW_QUALITY_CLARIFY_REPLY
    from relay.voice_commands import VoiceTurnResult

    svc, store, ws, conn = await setup(tmp_path)
    try:
        turn = await svc.handle_voice_turn("dev1", "删除书籍缓存")
        prompt = turn.reply
        assert prompt is not None and "确认" in prompt and "取消" in prompt
        assert turn.follow_up is True
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        assert store.pending_commands("dev1") == []
        assert LOW_QUALITY_CLARIFY_REPLY != prompt

        task = asyncio.create_task(svc.handle_voice_turn("dev1", "确认"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "reader.delete_cache"
        # The relay already confirmed; the firmware must not be asked to
        # confirm again (it treats requires_confirmation=true as a refusal).
        assert req["requires_confirmation"] is False
        record = store.get_command(req["command_id"])
        assert record["requires_confirmation"] is True
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=2,
                result={},
            ),
        )
        result = await asyncio.wait_for(task, timeout=1)
        assert isinstance(result, VoiceTurnResult)
        assert result.reply == "已删除书籍缓存并返回首页。"
        assert result.follow_up is False
        events = [e["event"] for e in store.list_audit("dev1")]
        assert "voice.confirmation_required" in events
        assert "voice.confirmation_confirmed" in events
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_delete_cache_unconfirmed_http_is_blocked_at_relay(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        with pytest.raises(TwinError) as exc:
            await svc.submit_command("dev1", "reader.delete_cache", {})
        assert exc.value.code == "CONFIRMATION_REQUIRED"
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)

        task = asyncio.create_task(
            svc.submit_command("dev1", "reader.delete_cache", {}, confirmed=True, wait_ms=1000)
        )
        req = await wait_frame(ws, "command.request")
        assert req["requires_confirmation"] is False
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={},
            ),
        )
        record = await asyncio.wait_for(task, timeout=1)
        assert record["status"] == "succeeded"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_sensitive_settings_require_confirmation_and_send_plain_frame(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        with pytest.raises(TwinError) as exc:
            await svc.submit_command(
                "dev1", "settings.set", {"key": "koPassword", "value": "not-a-real-secret"}
            )
        assert exc.value.code == "CONFIRMATION_REQUIRED"
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)

        task = asyncio.create_task(
            svc.submit_command(
                "dev1",
                "settings.set",
                {"key": "koPassword", "value": "not-a-real-secret"},
                confirmed=True,
                wait_ms=1000,
            )
        )
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "settings.set"
        assert req["requires_confirmation"] is False
        assert store.get_command(req["command_id"])["requires_confirmation"] is True
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={"changed": True},
            ),
        )
        record = await asyncio.wait_for(task, timeout=1)
        assert record["status"] == "succeeded"
        # Audit records the action/confirmation flags, never the secret value.
        assert "not-a-real-secret" not in str(store.list_audit("dev1"))
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_confirmation_cancel_clears_pending_and_sends_stop(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        prompt = await svc.handle_voice_transcript("dev1", "删除书籍缓存")
        assert prompt is not None
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "取消"))
        stop_req = await wait_frame(ws, "command.request")
        assert stop_req["action"] == "tts.stop"
        assert not any(msg.get("action") == "reader.delete_cache" for msg in ws.sent)
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=stop_req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已取消。"
        assert "dev1" not in svc._pending_confirmations
        assert await svc.handle_voice_transcript("dev1", "确认") == "当前没有等待确认的操作。"
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        events = [e["event"] for e in store.list_audit("dev1")]
        assert "voice.confirmation_cancelled" in events
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_confirmation_expires(tmp_path):
    svc, store, ws, conn = await setup(tmp_path, TWIN_CONFIRMATION_TTL_SECONDS="0.05")
    try:
        prompt = await svc.handle_voice_transcript("dev1", "删除书籍缓存")
        assert prompt is not None
        await asyncio.sleep(0.09)
        reply = await svc.handle_voice_transcript("dev1", "确认")
        assert "过期" in reply
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        assert any(e["event"] == "voice.confirmation_expired" for e in store.list_audit("dev1"))
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_confirmation_rejected_when_state_version_changes(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        prompt = await svc.handle_voice_transcript("dev1", "删除书籍缓存")
        assert prompt is not None
        await svc.handle_event(
            "dev1",
            frame(
                "state.delta",
                device_id="dev1",
                schema_version=2,
                boot_id="boot-a",
                state_version=2,
                base_state_version=1,
                event_id="ev-confirm-change",
                observed_at="2026-01-01T00:00:02Z",
                changes={"reader": {"page_index": 4}},
            ),
        )
        reply = await svc.handle_voice_transcript("dev1", "确认")
        assert "状态已变化" in reply
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        assert any(e["event"] == "voice.confirmation_stale" for e in store.list_audit("dev1"))
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_confirmation_survives_voice_screen_and_battery_jitter(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        prompt = await svc.handle_voice_transcript("dev1", "删除书籍缓存")
        assert prompt is not None
        # The voice screen itself moves audio_state / playback.tts while it
        # records or speaks, and battery percentage drifts independently. Those
        # fields must not invalidate the staged spoken confirmation.
        await svc.handle_event(
            "dev1",
            frame(
                "state.delta",
                device_id="dev1",
                schema_version=2,
                boot_id="boot-a",
                state_version=2,
                base_state_version=1,
                event_id="ev-jitter",
                observed_at="2026-01-01T00:00:02Z",
                changes={
                    "device": {"audio_state": "speaking", "battery_percent": 71},
                    "playback": {"tts": "speaking"},
                },
            ),
        )
        assert store.get_device("dev1")["state_version"] == 2
        assert store.get_device("dev1")["state"]["device"]["audio_state"] == "speaking"

        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "确认"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "reader.delete_cache"
        assert req["requires_confirmation"] is False
        assert store.get_command(req["command_id"])["requires_confirmation"] is True
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                started_state_version=2,
                completed_state_version=3,
                result={},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已删除书籍缓存并返回首页。"
        events = [e["event"] for e in store.list_audit("dev1")]
        assert "voice.confirmation_stale" not in events
        assert "voice.confirmation_confirmed" in events
        confirmation_entries = [
            e for e in store.list_audit("dev1") if e["event"].startswith("voice.confirmation_")
        ]
        # Audit records action names/hashes only, never jitter field values.
        for entry in confirmation_entries:
            detail = entry.get("detail") or {}
            assert "audio_state" not in detail and "battery_percent" not in detail
            assert "tts" not in detail and "speaking" not in json.dumps(detail)
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_confirmation_stale_audit_records_paths_without_values(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        prompt = await svc.handle_voice_transcript("dev1", "删除书籍缓存")
        assert prompt is not None
        await svc.handle_event(
            "dev1",
            frame(
                "state.delta",
                device_id="dev1",
                schema_version=2,
                boot_id="boot-a",
                state_version=2,
                base_state_version=1,
                event_id="ev-screen-change",
                observed_at="2026-01-01T00:00:02Z",
                changes={"reader": {"screen": "menu"}},
            ),
        )
        assert await svc.handle_voice_transcript("dev1", "确认") == "设备状态已变化，请重新说出指令。"
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        stale = next(e for e in store.list_audit("dev1") if e["event"] == "voice.confirmation_stale")
        assert stale["detail"]["changedPaths"] == ["reader.screen"]
        assert "menu" not in json.dumps(stale["detail"])
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_confirmation_rejected_when_boot_id_changes(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        prompt = await svc.handle_voice_transcript("dev1", "删除书籍缓存")
        assert prompt is not None
        new_boot = snapshot(boot="boot-b", event="ev-reboot")
        await svc.handle_event(
            "dev1",
            frame("state.snapshot", **{k: v for k, v in new_boot.items() if k not in ("type", "protocol_version")}),
        )
        reply = await svc.handle_voice_transcript("dev1", "确认")
        assert "状态已变化" in reply
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_confirmation_survives_noise_and_is_superseded_by_new_command(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        prompt = await svc.handle_voice_transcript("dev1", "删除书籍缓存")
        assert prompt is not None
        noise_turn = await svc.handle_voice_turn("dev1", "嗯")
        assert noise_turn.reply == "没有听清，请说确认或取消。"
        assert noise_turn.follow_up is True
        assert "dev1" in svc._pending_confirmations

        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "下一页"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "reader.next_page"
        assert not any(msg.get("action") == "reader.delete_cache" for msg in ws.sent)
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={"page_index": 4},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已翻到下一页，第 4 页。"
        assert "dev1" not in svc._pending_confirmations
        assert any(e["event"] == "voice.confirmation_superseded" for e in store.list_audit("dev1"))
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_low_quality_transcripts_clarify_without_device_or_llm(tmp_path):
    from relay.transcript import LOW_QUALITY_CLARIFY_REPLY

    svc, store, ws, conn = await setup(tmp_path)
    try:
        for text in ("", "。", "嗯", "嗯嗯嗯", "啊啊", "呃那个"):
            turn = await svc.handle_voice_turn("dev1", text)
            assert turn.reply == LOW_QUALITY_CLARIFY_REPLY
            assert turn.follow_up is True
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        events = [e["event"] for e in store.list_audit("dev1")]
        assert events.count("voice.clarification") == 6
        # A normal unmatched question still falls through (to review/LLM).
        unmatched = await svc.handle_voice_turn("dev1", "请解释一下这句话")
        assert unmatched.reply is None
        assert unmatched.follow_up is False
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_book_choice_question_marks_follow_up_and_next_turn_executes(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        books = [
            {"path": "/books/三体一.epub", "title": "三体一"},
            {"path": "/books/三体二.epub", "title": "三体二"},
        ]
        await svc.handle_event("dev1", frame("catalog.chunk", offset=0, total=1, books=books))
        ask = await svc.handle_voice_turn("dev1", "打开三体")
        assert ask.reply is not None and "第一本" in ask.reply and "第二本" in ask.reply
        assert ask.follow_up is True
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)

        task = asyncio.create_task(svc.handle_voice_turn("dev1", "第二本"))
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "app.open_book"
        assert req["params"] == {"query": "/books/三体二.epub"}
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={"book_title": "三体二"},
            ),
        )
        result = await asyncio.wait_for(task, timeout=1)
        assert result.reply == "已打开《三体二》。"
        assert result.follow_up is False
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_cancel_all_interrupts_compound_plan_between_steps(tmp_path):
    svc, store, ws, conn = await setup(tmp_path)
    try:
        task = asyncio.create_task(
            svc.handle_voice_transcript("dev1", "翻到第 4 页，然后下一页")
        )
        req = await wait_frame(ws, "command.request")
        assert req["action"] == "reader.goto_page"
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                started_state_version=1,
                completed_state_version=2,
                result={"page_index": 4},
            ),
        )
        await svc.cancel_all_commands("dev1", "user_cancel")
        await svc.handle_event(
            "dev1",
            frame(
                "state.delta",
                device_id="dev1",
                schema_version=2,
                boot_id="boot-a",
                state_version=2,
                base_state_version=1,
                event_id="ev-cancel-delta",
                observed_at="2026-01-01T00:00:02Z",
                changes={"reader": {"page_index": 4}},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已翻到第 4 页。已取消。"
        await asyncio.sleep(0.05)
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        assert any(e["event"] == "voice.plan_cancelled" for e in store.list_audit("dev1"))
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_waits_briefly_for_reconnecting_known_device(tmp_path):
    svc, store, ws, conn = await setup(tmp_path, TWIN_CONTROL_READY_WAIT_MS="500")
    ws2 = FakeWebSocket()
    try:
        await svc.disconnect("dev1", conn)
        task = asyncio.create_task(svc.handle_voice_transcript("dev1", "下一页"))
        await asyncio.sleep(0.05)
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        conn2 = await svc.connect("dev1", ws2)
        await wait_frame(ws2, "state.request_snapshot")
        await svc.handle_event(
            "dev1",
            frame("state.snapshot", **{k: v for k, v in snapshot(event="ev-reconnect").items() if k not in ("type", "protocol_version")}),
        )
        req = await wait_frame(ws2, "command.request")
        assert req["action"] == "reader.next_page"
        await svc.handle_event(
            "dev1",
            frame(
                "command.result",
                command_id=req["command_id"],
                status="succeeded",
                completed_state_version=2,
                result={"page_index": 4},
            ),
        )
        reply = await asyncio.wait_for(task, timeout=1)
        assert reply == "已翻到下一页，第 4 页。"
        events = [e["event"] for e in store.list_audit("dev1")]
        assert "voice.readiness_recovered" in events
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_voice_readiness_timeout_is_bounded_and_audited(tmp_path):
    svc, store, ws, conn = await setup(tmp_path, TWIN_CONTROL_READY_WAIT_MS="60")
    try:
        await svc.disconnect("dev1", conn)
        loop = asyncio.get_running_loop()
        started = loop.time()
        reply = await svc.handle_voice_transcript("dev1", "下一页")
        elapsed = loop.time() - started
        assert reply == "设备控制连接未就绪，无法执行。"
        assert elapsed < 0.5
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
        timeout_audit = next(e for e in store.list_audit("dev1") if e["event"] == "voice.readiness_timeout")
        assert timeout_audit["detail"]["code"] == "DEVICE_OFFLINE"
    finally:
        await cleanup(svc, store, conn)


@pytest.mark.asyncio
async def test_never_seen_device_fails_fast_without_readiness_wait(tmp_path):
    svc, store, ws, conn = await setup(tmp_path, TWIN_CONTROL_READY_WAIT_MS="2000")
    try:
        loop = asyncio.get_running_loop()
        started = loop.time()
        reply = await svc.handle_voice_transcript("ghost", "下一页")
        assert reply == "设备控制连接未就绪，无法执行。"
        assert loop.time() - started < 0.2
        assert not any(msg.get("type") == "command.request" for msg in ws.sent)
    finally:
        await cleanup(svc, store, conn)
