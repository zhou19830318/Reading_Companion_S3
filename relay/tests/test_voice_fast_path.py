"""VoiceSession deterministic fast-path integration and v1 preservation."""

from __future__ import annotations

import json

import pytest
from relay.voice_commands import parse_voice_plan

from relay.config import Settings
from relay.protocol import AudioEnd, AudioStart, SessionStart
from relay.session import SessionState, VoiceSession


def make_start(**overrides) -> SessionStart:
    data = {
        "type": "session.start",
        "requestId": "req-fast",
        "deviceId": "debug-client",
        "audio": {"sampleRate": 16000, "channels": 1, "format": "pcm_s16le", "frameMs": 40},
        "mode": "relay",
    }
    data.update(overrides)
    return SessionStart.model_validate(data)


def frame(ms: int = 40) -> bytes:
    return b"\x01\x02" * (16 * ms)


class Harness:
    def __init__(self, *, mode: str = "relay", handler=None, asr_text: str = "下一页"):
        self.settings = Settings(
            **{
                "ASR_PROVIDER": "mock",
                "LLM_PROVIDER": "mock",
                "MOCK_ASR_TEXT": asr_text,
                "MOCK_ASR_PARTIAL_INTERVAL_MS": "50",
                "MOCK_ASR_FINAL_DELAY_MS": "10",
                "MOCK_LLM_DELTA_INTERVAL_MS": "1",
                "RELAY_DEVICE_TOKEN": "t",
            }
        )
        self.frames: list[dict] = []
        self.calls: list[tuple[str, str]] = []
        self.mode = mode
        self.handler = handler

    def send(self, raw: str) -> None:
        self.frames.append(json.loads(raw))

    async def run_session(self) -> VoiceSession:
        async def command_handler(device_id: str, text: str) -> str | None:
            self.calls.append((device_id, text))
            if self.handler is not None:
                return await self.handler(device_id, text)
            return None

        session = VoiceSession(
            self.settings, self.send, make_start(mode=self.mode), None, command_handler=command_handler
        )
        await session.handle_session_start()
        await session.handle_audio_start(AudioStart(requestId="req-fast", sessionId=session.session_id))
        for _ in range(25):
            await session.handle_binary(frame(40))
        await session.handle_audio_end(AudioEnd(requestId="req-fast", sessionId=session.session_id))
        if session._llm_task is not None:
            await session._llm_task
        return session

    def types(self) -> list[str]:
        return [f["type"] for f in self.frames]


@pytest.mark.asyncio
async def test_fast_path_reply_uses_existing_v1_events_without_llm():
    async def handler(device_id: str, text: str) -> str:
        assert device_id == "debug-client"
        assert text == "下一页"
        return "已翻到下一页，第 4 页。"

    h = Harness(handler=handler)
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert session._llm_task is None
    assert h.calls == [("debug-client", "下一页")]
    types = h.types()
    assert "asr.final" in types
    assert "llm.start" in types
    assert "llm.delta" in types
    assert "llm.final" in types
    assert types[-1] == "session.done"
    final = next(f for f in h.frames if f["type"] == "llm.final")
    assert final["text"] == "已翻到下一页，第 4 页。"
    assert session._history == []


@pytest.mark.asyncio
async def test_fast_path_unmatched_falls_back_to_original_llm():
    async def handler(device_id: str, text: str) -> None:
        return None

    h = Harness(handler=handler, asr_text="今天天气怎么样")
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert session._llm_task is not None
    assert h.calls == [("debug-client", "今天天气怎么样")]
    types = h.types()
    assert "llm.delta" in types
    assert "session.done" == types[-1]


@pytest.mark.asyncio
async def test_fast_path_exception_falls_back_to_llm():
    async def handler(device_id: str, text: str) -> str:
        raise RuntimeError("boom")

    h = Harness(handler=handler)
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert session._llm_task is not None
    assert h.calls == [("debug-client", "下一页")]
    assert "llm.delta" in h.types()


@pytest.mark.asyncio
async def test_dictation_does_not_enter_fast_path():
    async def handler(device_id: str, text: str) -> str:
        raise AssertionError("dictation must not call command handler")

    h = Harness(mode="dictation", handler=handler)
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert h.calls == []
    assert "llm.start" not in h.types()


@pytest.mark.asyncio
async def test_meeting_mode_does_not_enter_fast_path():
    async def handler(device_id: str, text: str) -> str:
        raise AssertionError("meeting must not call command handler")

    h = Harness(mode="meeting", handler=handler, asr_text="今天讨论项目进度与下周计划并确认分工。")
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert h.calls == []


@pytest.mark.parametrize("text", ["打开三体。", "帮我打开三体？", "打开《三体》！"])
def test_asr_trailing_punctuation_does_not_break_book_fast_path(text):
    plan = parse_voice_plan(text)
    assert plan is not None
    assert [(c.action, c.params) for c in plan] == [("app.open_book", {"query": "三体"})]


@pytest.mark.asyncio
async def test_asr_emoji_is_stripped_before_handler_and_device_display():
    async def handler(device_id: str, text: str) -> str:
        return "已打开。"

    h = Harness(handler=handler, asr_text="打开上次看的书😔")
    await h.run_session()
    assert h.calls == [("debug-client", "打开上次看的书")]
    final = next(f for f in h.frames if f["type"] == "asr.final")
    assert final["text"] == "打开上次看的书"


def test_transcript_sanitizer_removes_sensevoice_decorations():
    from relay.transcript import sanitize_transcript

    assert sanitize_transcript("打开上次看的书😔") == "打开上次看的书"
    assert sanitize_transcript("播放邓紫棋的泡沫🎼😊") == "播放邓紫棋的泡沫"
    assert sanitize_transcript("看天气") == "看天气"
    assert sanitize_transcript("  <|zh|>你好  世界 😊 ") == "你好 世界"
    assert sanitize_transcript(None) == ""


@pytest.mark.asyncio
async def test_review_mode_runs_a_device_command_without_waiting_for_confirm():
    async def handler(device_id: str, text: str) -> str:
        return "已打开《三体》。"

    h = Harness(handler=handler, asr_text="打开三体。")
    h.mode = "review"
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert session._llm_task is None
    assert next(f for f in h.frames if f["type"] == "llm.final")["text"] == "已打开《三体》。"


@pytest.mark.asyncio
async def test_review_mode_stops_at_the_transcript_for_questions():
    async def handler(device_id: str, text: str) -> None:
        return None

    h = Harness(handler=handler, asr_text="这本书讲了什么")
    h.mode = "review"
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert session._llm_task is None
    assert "llm.delta" not in h.types()
    assert h.types()[-1] == "session.done"


@pytest.mark.asyncio
async def test_dictation_never_executes_commands():
    async def handler(device_id: str, text: str) -> str:
        raise AssertionError("dictated text must not reach the device")

    h = Harness(handler=handler, asr_text="打开三体")
    h.mode = "dictation"
    session = await h.run_session()
    assert session.state == SessionState.DONE
