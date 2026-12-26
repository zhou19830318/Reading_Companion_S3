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
    assert "followUp" not in h.frames[-1]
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


@pytest.mark.parametrize(
    "text",
    [
        "",
        "   ",
        "。",
        "！！",
        "😊",
        "嗯",
        "嗯嗯",
        "啊啊",
        "呃那个",
        "嗯，那个",
        "哈哈",
        "um",
        "hmm",
    ],
)
def test_transcript_quality_flags_empty_filler_and_noise(text):
    from relay.transcript import transcript_is_low_quality

    assert transcript_is_low_quality(text) is True


@pytest.mark.parametrize(
    "text",
    ["下一页", "确认", "好的", "打开设置", "今天天气怎么样", "OK"],
)
def test_transcript_quality_keeps_short_commands_and_questions(text):
    from relay.transcript import transcript_is_low_quality

    assert transcript_is_low_quality(text) is False


def test_single_char_stop_is_claimed_before_low_quality_clarification():
    from relay.transcript import transcript_is_low_quality

    # The quality heuristic conservatively flags any single character; the
    # deterministic phrase table runs before it so "停" still stops playback.
    assert transcript_is_low_quality("停") is True
    assert parse_voice_plan("停") is not None


def test_compact_transcript_strips_symbols_and_case():
    from relay.transcript import compact_transcript

    assert compact_transcript("  下一页！ ") == "下一页"
    assert compact_transcript("OK 😊") == "ok"
    assert compact_transcript(None) == ""


@pytest.mark.parametrize(
    "text",
    ["确认", "确认！", " 确认吧 ", "确定执行", "执行吧", "好的", "行", "可以", "yes"],
)
def test_confirmation_reply_parser_accepts_confirm_phrases(text):
    from relay.voice_commands import parse_confirmation_reply

    assert parse_confirmation_reply(text) == "confirm"


@pytest.mark.parametrize(
    "text",
    ["取消", "取消吧", "算了", "不用了", "不要", "不确认", "停止", "stop", "cancel", "别"],
)
def test_confirmation_reply_parser_accepts_cancel_phrases(text):
    from relay.voice_commands import parse_confirmation_reply

    assert parse_confirmation_reply(text) == "cancel"


@pytest.mark.parametrize("text", ["", "嗯", "确认一下", "打开设置", None])
def test_confirmation_reply_parser_leaves_ambiguous_phrases_unmatched(text):
    from relay.voice_commands import parse_confirmation_reply

    assert parse_confirmation_reply(text) is None


def test_explicit_confirmation_is_strict_for_orphan_replies():
    from relay.voice_commands import is_explicit_confirmation

    for text in ("确认", "确认！", "确认吧", "确定执行", "执行吧", "yes"):
        assert is_explicit_confirmation(text) is True
    for text in ("好的", "行", "可以", "没问题", "嗯", "确认一下", ""):
        assert is_explicit_confirmation(text) is False


def test_voice_plan_keeps_stop_cancel_and_sensitive_action_distinct():
    from relay.voice_commands import parse_voice_plan

    assert parse_voice_plan("确认") is None
    assert [(c.action, c.kind) for c in parse_voice_plan("停止")] == [("tts.stop", "stop")]
    assert [(c.action, c.kind) for c in parse_voice_plan("取消")] == [("tts.stop", "cancel")]
    assert [(c.action, c.kind) for c in parse_voice_plan("删除书籍缓存")] == [
        ("reader.delete_cache", "reader.delete_cache")
    ]


@pytest.mark.asyncio
async def test_fast_path_voice_turn_propagates_follow_up_to_session_done():
    from relay.voice_commands import VoiceTurnResult

    async def handler(device_id: str, text: str) -> VoiceTurnResult:
        assert device_id == "debug-client"
        assert text == "删除书籍缓存"
        return VoiceTurnResult("要删除书籍缓存吗？请说“确认”或“取消”。", True)

    h = Harness(handler=handler, asr_text="删除书籍缓存")
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert session._llm_task is None
    assert h.frames[-1]["type"] == "session.done"
    assert h.frames[-1]["followUp"] is True
    final = next(f for f in h.frames if f["type"] == "llm.final")
    assert final["text"] == "要删除书籍缓存吗？请说“确认”或“取消”。"


@pytest.mark.asyncio
async def test_fast_path_voice_turn_final_result_omits_follow_up():
    from relay.voice_commands import VoiceTurnResult

    async def handler(device_id: str, text: str) -> VoiceTurnResult:
        return VoiceTurnResult("已删除书籍缓存并返回首页。", False)

    h = Harness(handler=handler, asr_text="删除书籍缓存")
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert h.frames[-1]["type"] == "session.done"
    assert "followUp" not in h.frames[-1]


@pytest.mark.asyncio
async def test_review_mode_unmatched_question_has_no_follow_up():
    h = Harness(asr_text="这本书讲了什么")
    h.mode = "review"
    session = await h.run_session()
    assert session.state == SessionState.DONE
    assert session._llm_task is None
    assert "followUp" not in h.frames[-1]
