"""Fixed task-level voice evaluation baseline (P0).

Reusable, offline counterpart of the serial-PCM on-device tasks documented in
``docs/voice-eval-baseline.md``. It runs the real voice routing chain
(``TwinService.handle_voice_transcript`` / ``VoiceSession``) against a scripted
device control peer and asserts four things per fixed task:

* outcome classification (control / review / clarify / confirmation / cancel),
* exact device actions and truthful spoken reply,
* audit events for confirmations, clarifications and readiness errors,
* the segmented latency fields emitted on ``session.done``.

No network, cloud credentials, firmware or audio hardware are required.
"""

from __future__ import annotations

import asyncio
import json

import pytest

from relay.config import Settings
from relay.control_protocol import parse_device_control_event
from relay.protocol import AudioEnd, AudioStart, SessionStart
from relay.session import SessionState, VoiceSession
from relay.transcript import LOW_QUALITY_CLARIFY_REPLY
from relay.twin_service import TwinService
from relay.twin_store import TwinStore

DEVICE = "eval-device"
BOOT = "boot-eval"


class FakeWebSocket:
    def __init__(self) -> None:
        self.sent: list[dict] = []
        self.closed: tuple[int, str] | None = None

    async def send_text(self, frame: str) -> None:
        self.sent.append(json.loads(frame))

    async def close(self, code: int = 1000, reason: str = "") -> None:
        self.closed = (code, reason)


def snapshot(version: int = 1, page: int = 3) -> dict:
    return {
        "type": "state.snapshot",
        "protocol_version": 2,
        "device_id": DEVICE,
        "schema_version": 2,
        "boot_id": BOOT,
        "state_version": version,
        "event_id": "eval-snapshot-1",
        "observed_at": "2026-01-01T00:00:00Z",
        "device": {
            "firmware_version": "1.19.4",
            "board": "onepage-s3",
            "wifi": "connected",
            "battery_percent": 80,
            "audio_state": "idle",
        },
        "reader": {
            "screen": "reader",
            "book_id": "book-eval",
            "book_title": "评测书",
            "chapter_index": 0,
            "chapter_title": "第一章",
            "page_index": page,
            "page_count": 10,
            "progress": 0.3,
        },
        "selection": {"active": False, "text": "", "passage_ids": []},
        "playback": {"tts": "idle", "music": "idle"},
        "capabilities": {"reader_navigation": True, "local_cancel": True, "tts": True},
    }


def frame(event_type: str, **fields):
    return parse_device_control_event(
        json.dumps({"type": event_type, "protocol_version": 2, **fields})
    )


class ScriptedDevice:
    """Completes every command.request the way the firmware twin does.

    Like the device, it posts ``command.result`` first and the matching
    ``state.delta`` right after, bumping ``state_version`` on each mutation.
    """

    def __init__(self, svc: TwinService, ws: FakeWebSocket, *, respond: bool = True) -> None:
        self.svc = svc
        self.ws = ws
        self.respond = respond
        self.version = 1
        self.page = 3
        self.actions: list[str] = []
        self._task = asyncio.create_task(self._run())

    async def _run(self) -> None:
        while True:
            sent = self.ws.sent[:]
            self.ws.sent.clear()
            for msg in sent:
                if msg.get("type") != "command.request":
                    continue
                self.actions.append(msg["action"])
                if self.respond:
                    await self._complete(msg)
            await asyncio.sleep(0.005)

    async def _complete(self, req: dict) -> None:
        action = req["action"]
        params = req.get("params") or {}
        result: dict = {}
        changes: dict = {}
        if action == "reader.next_page":
            self.page += int(params.get("count", 1))
            result = {"page_index": self.page, "page_count": 10}
            changes = {"reader": {"page_index": self.page}}
        elif action == "reader.previous_page":
            self.page = max(1, self.page - int(params.get("count", 1)))
            result = {"page_index": self.page, "page_count": 10}
            changes = {"reader": {"page_index": self.page}}
        elif action == "reader.goto_page":
            self.page = int(params["page"])
            result = {"page_index": self.page, "page_count": 10}
            changes = {"reader": {"page_index": self.page}}
        elif action == "app.open_book":
            result = {"book_title": params.get("query", ""), "query": params.get("query", "")}
            changes = {"reader": {"screen": "reader"}}
        elif action == "reader.delete_cache":
            result = {}
            changes = {"reader": {"screen": "home", "page_index": 1}}
        elif action == "tts.stop":
            result = {}
            changes = {"playback": {"tts": "idle"}}
        else:
            result = {"changed": True}
            changes = {"reader": {"screen": "reader"}}

        prev = self.version
        self.version += 1
        await self.svc.handle_event(
            DEVICE,
            frame(
                "command.result",
                device_id=DEVICE,
                command_id=req["command_id"],
                task_id=req.get("task_id", ""),
                boot_id=BOOT,
                status="succeeded",
                started_state_version=prev,
                completed_state_version=self.version,
                result=result,
            ),
        )
        await self.svc.handle_event(
            DEVICE,
            frame(
                "state.delta",
                device_id=DEVICE,
                schema_version=2,
                boot_id=BOOT,
                state_version=self.version,
                base_state_version=prev,
                event_id=f"eval-delta-{self.version}",
                observed_at="2026-01-01T00:00:01Z",
                changes=changes,
            ),
        )

    async def stop(self) -> None:
        self._task.cancel()
        try:
            await self._task
        except asyncio.CancelledError:
            pass


async def setup(tmp_path, **env):
    values = {
        "RELAY_DEVICE_TOKEN": "t",
        "TWIN_RESULT_GRACE_MS": "0",
        "TWIN_STALE_SECONDS": "30",
        "TWIN_VOICE_COMMAND_WAIT_MS": "1000",
        "TWIN_CONFIRMATION_TTL_SECONDS": "60",
        "TWIN_CONTROL_READY_WAIT_MS": "100",
    }
    values.update(env)
    settings = Settings(**values)
    store = TwinStore(tmp_path / "twin.db", stale_seconds=settings.twin_stale_seconds)
    store.open()
    svc = TwinService(settings, store)
    ws = FakeWebSocket()
    conn = await svc.connect(DEVICE, ws)
    raw = snapshot()
    await svc.handle_event(
        DEVICE,
        frame("state.snapshot", **{k: v for k, v in raw.items() if k not in ("type", "protocol_version")}),
    )
    device = ScriptedDevice(svc, ws)
    return svc, store, ws, conn, device


async def cleanup(svc, store, conn, device) -> None:
    await device.stop()
    await conn.stop()
    await svc.shutdown()
    store.close()


# Fixed task table: (id, utterances, expected actions, expected replies)
FIXED_CONTROL_TASKS = [
    (
        "open_book",
        ["打开三体"],
        ["app.open_book"],
        ["已打开《三体》。"],
    ),
    (
        "compound_navigation",
        ["翻到第 4 页，然后下一页"],
        ["reader.goto_page", "reader.next_page"],
        ["已翻到第 4 页。已翻到下一页，第 5 页。"],
    ),
    (
        "stop_then_navigate",
        ["停止朗读，然后翻到第 5 页"],
        ["tts.stop", "reader.goto_page"],
        ["已停止。已翻到第 5 页。"],
    ),
]


@pytest.mark.asyncio
@pytest.mark.parametrize("task_id,utterances,actions,replies", FIXED_CONTROL_TASKS)
async def test_fixed_control_tasks(tmp_path, task_id, utterances, actions, replies):
    svc, store, ws, conn, device = await setup(tmp_path)
    try:
        got = [await svc.handle_voice_transcript(DEVICE, u) for u in utterances]
        assert got == replies, task_id
        assert device.actions == actions, task_id
        # Every step coordinates exactly one device command, completed from
        # its own device result (no relay-side retry/duplicate command).
        commands = store.list_commands(DEVICE)
        assert len(commands) == len(actions)
        assert all(c["status"] == "succeeded" for c in commands)
    finally:
        await cleanup(svc, store, conn, device)


@pytest.mark.asyncio
async def test_fixed_sensitive_confirmation_task(tmp_path):
    svc, store, ws, conn, device = await setup(tmp_path)
    try:
        prompt = await svc.handle_voice_transcript(DEVICE, "删除书籍缓存")
        assert prompt is not None and "确认" in prompt and "取消" in prompt
        assert device.actions == []
        assert store.pending_commands(DEVICE) == []

        reply = await svc.handle_voice_transcript(DEVICE, "确认")
        assert reply == "已删除书籍缓存并返回首页。"
        assert device.actions == ["reader.delete_cache"]
        created = store.list_commands(DEVICE)
        confirm_record = next(c for c in created if c["action"] == "reader.delete_cache")
        assert confirm_record["requires_confirmation"] is True
        events = [e["event"] for e in store.list_audit(DEVICE)]
        assert "voice.confirmation_required" in events
        assert "voice.confirmation_confirmed" in events
    finally:
        await cleanup(svc, store, conn, device)


@pytest.mark.asyncio
async def test_fixed_confirmation_cancel_and_low_quality_tasks(tmp_path):
    svc, store, ws, conn, device = await setup(tmp_path)
    try:
        # Confirmation cancel clears the staged plan and sends only tts.stop.
        prompt = await svc.handle_voice_transcript(DEVICE, "删除书籍缓存")
        assert prompt is not None
        assert await svc.handle_voice_transcript(DEVICE, "取消") == "已取消。"
        assert device.actions == ["tts.stop"]
        assert await svc.handle_voice_transcript(DEVICE, "确认") == "当前没有等待确认的操作。"

        # Filler/noise transcripts clarify without touching the device.
        before = len(device.actions)
        assert await svc.handle_voice_transcript(DEVICE, "嗯嗯嗯") == LOW_QUALITY_CLARIFY_REPLY
        assert await svc.handle_voice_transcript(DEVICE, "。") == LOW_QUALITY_CLARIFY_REPLY
        assert len(device.actions) == before
        events = [e["event"] for e in store.list_audit(DEVICE)]
        assert events.count("voice.clarification") == 2
        assert "voice.confirmation_cancelled" in events
    finally:
        await cleanup(svc, store, conn, device)


@pytest.mark.asyncio
async def test_fixed_unmatched_question_stays_non_control(tmp_path):
    svc, store, ws, conn, device = await setup(tmp_path)
    try:
        assert await svc.handle_voice_transcript(DEVICE, "这本书讲了什么") is None
        assert device.actions == []
    finally:
        await cleanup(svc, store, conn, device)


@pytest.mark.asyncio
async def test_fixed_error_classification_offline_and_stale(tmp_path):
    svc, store, ws, conn, device = await setup(tmp_path, TWIN_CONTROL_READY_WAIT_MS="50")
    try:
        # Stale projection: readiness wait times out with STALE_STATE and no
        # command is sent; the spoken reply is the classified stale message.
        await svc.handle_event(
            DEVICE,
            frame(
                "state.delta",
                device_id=DEVICE,
                schema_version=2,
                boot_id=BOOT,
                state_version=5,
                base_state_version=1,
                event_id="eval-gap",
                changes={"reader": {"page_index": 3}},
            ),
        )
        assert store.get_device(DEVICE)["freshness"] == "stale"
        reply = await svc.handle_voice_transcript(DEVICE, "下一页")
        assert reply == "当前状态已变化，请重试。"
        assert device.actions == []
        timeout = next(e for e in store.list_audit(DEVICE) if e["event"] == "voice.readiness_timeout")
        assert timeout["detail"]["code"] == "STALE_STATE"

        # Offline control link: bounded wait, then DEVICE_OFFLINE, no frame.
        await conn.stop()
        reply = await svc.handle_voice_transcript(DEVICE, "下一页")
        assert reply == "设备控制连接未就绪，无法执行。"
        assert device.actions == []
        # list_audit is newest-first.
        timeout = next(
            e for e in store.list_audit(DEVICE) if e["event"] == "voice.readiness_timeout"
        )
        assert timeout["detail"]["code"] == "DEVICE_OFFLINE"
    finally:
        await cleanup(svc, store, conn, device)


# ------------------------------------------------------------------ sessions


def make_start(**overrides) -> SessionStart:
    data = {
        "type": "session.start",
        "requestId": "eval-req",
        "deviceId": DEVICE,
        "audio": {"sampleRate": 16000, "channels": 1, "format": "pcm_s16le", "frameMs": 40},
        "mode": "relay",
    }
    data.update(overrides)
    return SessionStart.model_validate(data)


def pcm_frame(ms: int = 40) -> bytes:
    return b"\x01\x02" * (16 * ms)


async def run_voice_session(
    settings: Settings,
    *,
    mode: str = "relay",
    handler,
) -> tuple[VoiceSession, list[dict]]:
    frames: list[dict] = []

    def send(raw: str) -> None:
        frames.append(json.loads(raw))

    session = VoiceSession(settings, send, make_start(mode=mode), None, command_handler=handler)
    await session.handle_session_start()
    await session.handle_audio_start(AudioStart(requestId="eval-req", sessionId=session.session_id))
    for _ in range(25):
        await session.handle_binary(pcm_frame())
    await session.handle_audio_end(AudioEnd(requestId="eval-req", sessionId=session.session_id))
    if session._llm_task is not None:
        await session._llm_task
    return session, frames


def eval_settings(**overrides) -> Settings:
    values = {
        "ASR_PROVIDER": "mock",
        "LLM_PROVIDER": "mock",
        "MOCK_ASR_PARTIALS": "下一",
        "MOCK_ASR_PARTIAL_INTERVAL_MS": "50",
        "MOCK_ASR_FINAL_DELAY_MS": "10",
        "MOCK_LLM_DELTA_INTERVAL_MS": "1",
        "RELAY_DEVICE_TOKEN": "t",
    }
    values.update(overrides)
    return Settings(**values)


@pytest.mark.asyncio
async def test_fast_path_session_reports_segmented_latency(tmp_path):
    svc, store, ws, conn, device = await setup(tmp_path)
    try:
        settings = eval_settings(MOCK_ASR_TEXT="下一页")
        session, frames = await run_voice_session(
            settings, handler=svc.handle_voice_transcript
        )
        assert session.state == SessionState.DONE
        assert device.actions == ["reader.next_page"]
        assert frames[-1]["type"] == "session.done"
        latency = frames[-1]["latencyMs"]
        for key in (
            "connect",
            "asrFirstPartial",
            "asrFinal",
            "llmFirstToken",
            "llmFinal",
            "visibleTotal",
        ):
            assert key in latency
        assert all(isinstance(v, int) and v >= 0 for v in latency.values())
        assert latency["llmFirstToken"] is not None and latency["llmFinal"] is not None
        final = next(f for f in frames if f["type"] == "llm.final")
        assert final["text"] == "已翻到下一页，第 4 页。"
    finally:
        await cleanup(svc, store, conn, device)


@pytest.mark.asyncio
async def test_low_quality_session_clarifies_through_fast_path_without_device(tmp_path):
    svc, store, ws, conn, device = await setup(tmp_path)
    try:
        settings = eval_settings(MOCK_ASR_TEXT="嗯嗯嗯")
        session, frames = await run_voice_session(
            settings, handler=svc.handle_voice_transcript
        )
        assert session.state == SessionState.DONE
        assert device.actions == []
        final = next(f for f in frames if f["type"] == "llm.final")
        assert final["text"] == LOW_QUALITY_CLARIFY_REPLY
        assert "asr.final" in [f["type"] for f in frames]
        assert frames[-1]["type"] == "session.done"
        assert all(v is not None and v >= 0 for v in frames[-1]["latencyMs"].values())
    finally:
        await cleanup(svc, store, conn, device)


@pytest.mark.asyncio
async def test_review_mode_question_task_parks_without_llm_or_device(tmp_path):
    svc, store, ws, conn, device = await setup(tmp_path)
    try:
        settings = eval_settings(MOCK_ASR_TEXT="这本书讲了什么")
        session, frames = await run_voice_session(
            settings, mode="review", handler=svc.handle_voice_transcript
        )
        assert session.state == SessionState.DONE
        assert session._llm_task is None
        assert device.actions == []
        types = [f["type"] for f in frames]
        assert "llm.start" not in types and "llm.delta" not in types
        assert types[-1] == "session.done"
    finally:
        await cleanup(svc, store, conn, device)


@pytest.mark.asyncio
async def test_meeting_task_runs_summary_pipeline_with_latency(tmp_path):
    settings = eval_settings(
        MOCK_ASR_TEXT="今天讨论项目进度与下周计划并确认每个人负责的任务与时间安排"
    )

    async def handler(_device_id: str, _text: str) -> None:
        raise AssertionError("meeting mode must not run the voice command path")

    session, frames = await run_voice_session(
        settings, mode="meeting", handler=handler
    )
    assert session.state == SessionState.DONE
    assert session._llm_task is not None
    types = [f["type"] for f in frames]
    assert "llm.start" in types and "llm.delta" in types and "llm.final" in types
    latency = frames[-1]["latencyMs"]
    assert latency["llmFirstToken"] is not None and latency["asrFinal"] is not None


@pytest.mark.asyncio
async def test_error_classification_asr_no_speech(tmp_path):
    settings = eval_settings(MOCK_ASR_TEXT="")

    async def handler(_device_id: str, _text: str) -> None:
        raise AssertionError("empty transcript must not reach the command handler")

    session, frames = await run_voice_session(settings, handler=handler)
    assert session.state == SessionState.FAILED
    assert frames[-1]["type"] == "error"
    assert frames[-1]["code"] == "ASR_NO_SPEECH"
