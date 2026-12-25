"""Intent router: LLM plan parsing, deterministic validation and twin wiring."""

from __future__ import annotations

import asyncio
import json

import pytest

from relay.config import Settings
from relay.control_protocol import parse_device_control_event
from relay.intent_router import (
    IntentDecision,
    LlmIntentRouter,
    _guard_out_of_range,
    is_command_like,
    parse_intent_response,
)
from relay.twin_service import TwinService
from relay.twin_store import TwinStore
from relay.voice_commands import parse_voice_command, parse_voice_plan


class FakeProvider:
    def __init__(self, reply: str = "", *, raises: Exception | None = None, delay: float = 0.0) -> None:
        self.reply = reply
        self.raises = raises
        self.delay = delay
        self.calls: list[dict] = []

    async def stream(self, prompt, history, max_tokens, on_delta, system=None):
        self.calls.append({"prompt": prompt, "history": history, "max_tokens": max_tokens, "system": system})
        if self.delay:
            await asyncio.sleep(self.delay)
        if self.raises is not None:
            raise self.raises

        class Usage:
            input_tokens = 1
            output_tokens = 1

        return self.reply, Usage()


def _settings(**extra) -> Settings:
    values = {
        "RELAY_DEVICE_TOKEN": "t",
        "TWIN_RESULT_GRACE_MS": "0",
        "TWIN_VOICE_COMMAND_WAIT_MS": "500",
        "LLM_PROVIDER": "dashscope",
        "DASHSCOPE_API_KEY": "test-key",
    }
    values.update(extra)
    return Settings(**values)


def _snapshot(screen: str = "home") -> dict:
    return {
        "type": "state.snapshot",
        "protocol_version": 2,
        "device_id": "dev1",
        "schema_version": 2,
        "boot_id": "boot-a",
        "state_version": 1,
        "event_id": "ev1",
        "device": {"firmware_version": "1.16.7", "board": "onepage-s3", "wifi": "connected", "audio_state": "idle"},
        "reader": {
            "screen": screen,
            "book_id": "b1" if screen == "reader" else "",
            "book_title": "测试书" if screen == "reader" else "",
            "chapter_index": 0,
            "chapter_title": "",
            "page_index": 3 if screen == "reader" else 0,
            "page_count": 10 if screen == "reader" else 0,
            "progress": 0.3 if screen == "reader" else 0.0,
        },
        "selection": {"active": False, "text": "", "passage_ids": []},
        "playback": {"tts": "idle", "music": "idle"},
        "capabilities": {},
        "ui": {"screen": screen, "menu": "home" if screen == "home" else "reader", "title": "", "selected_index": 0,
               "item_count": 0, "can_back": screen != "home"},
    }


def test_command_gate_keeps_chat_out():
    assert is_command_like("请帮我打开设置")
    assert is_command_like("把声音调大一点")
    assert is_command_like("我想看今天几号")
    assert is_command_like("给朋友传句话")
    assert is_command_like("菜单在哪")
    assert is_command_like("截一下当前页")
    assert not is_command_like("今天天气怎么样")
    assert not is_command_like("这本书讲了什么")
    assert not is_command_like("请打开" + "很长的描述" * 30)


def test_polite_prefix_and_variant_fast_paths():
    assert parse_voice_command("帮我打开设置").action == "app.open_settings"
    assert parse_voice_command("请把音量调大一点").params == {"key": "volume", "delta": 10}
    assert parse_voice_command("打开一下日历吧").action == "app.open_calendar"
    assert parse_voice_command("去主页").action == "app.go_home"
    assert parse_voice_command("切换到横屏").params == {"key": "orientation", "value": 1}
    assert parse_voice_command("把休眠时间调成从不").params == {"key": "sleepTimeoutMinutes", "value": 31}
    # Exact phrases keep their literal meaning.
    assert parse_voice_command("停一下").action == "tts.stop"
    assert parse_voice_plan("想听音乐了")[0].action == "media.play"
    assert parse_voice_plan("把音乐停掉")[0].action == "tts.stop"
    assert parse_voice_plan("别放了")[0].action == "tts.stop"
    assert parse_voice_plan("往回翻")[0].action == "reader.previous_page"
    assert parse_voice_plan("去第30页")[0].params == {"page": 30}
    # Signs and decimals must not be stripped into a valid-looking value.
    assert parse_voice_plan("把音量调到-5") is None
    assert parse_voice_plan("把音量调到1.5") is None
    assert parse_voice_plan("把音量调到负五") is None


def test_parse_control_plan_normalizes_friendly_values():
    raw = json.dumps(
        {
            "intent": "control",
            "steps": [
                {"action": "ui.open", "params": {"target": "显示设置"}},
                {"action": "settings.set", "params": {"key": "volume", "value": "最大"}},
                {"action": "settings.set", "params": {"key": "fontSize", "value": "特大"}},
                {"action": "settings.set", "params": {"key": "soundFeedback", "value": "关闭"}},
            ],
        }
    )
    decision = parse_intent_response(raw, {"state": {"reader": {"screen": "home"}}})
    assert decision is not None and decision.kind == "control"
    assert [(s.action, s.params) for s in decision.steps] == [
        ("ui.open", {"target": "settings.display"}),
        ("settings.set", {"key": "volume", "value": 100}),
        ("settings.set", {"key": "fontSize", "value": 3}),
        ("settings.set", {"key": "soundFeedback", "value": False}),
    ]


def test_out_of_range_explicit_values_require_clarify():
    cases = [
        ('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"volume","value":0}}]}', "把音量调到-5", "音量范围"),
        ('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"sleepTimeoutMinutes","value":31}}]}', "把休眠时间设为100分钟", "休眠时间范围"),
        ('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"fontSize","value":3}}]}', "把字号调到10级", "允许范围"),
    ]
    for raw, text, phrase in cases:
        decision = parse_intent_response(raw)
        assert decision is not None
        guarded = _guard_out_of_range(decision, text)
        assert guarded.kind == "clarify" and phrase in guarded.reply

    valid = parse_intent_response('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"volume","value":5}}]}')
    assert valid is not None
    assert _guard_out_of_range(valid, "把音量调到5") == valid


def test_parse_relative_adjust_and_clarify_chat():
    raw = '```json\n{"intent":"control","steps":[{"action":"settings.adjust","params":{"key":"volume","delta":"10"}}]}\n```'
    decision = parse_intent_response(raw)
    assert decision is not None and decision.steps[0].action == "settings.adjust"
    assert decision.steps[0].params == {"key": "volume", "delta": 10}

    clarify = parse_intent_response('{"intent":"clarify","reply":"你想打开哪个设置页？"}')
    assert clarify == IntentDecision("clarify", reply="你想打开哪个设置页？")
    assert parse_intent_response('{"intent":"chat"}') == IntentDecision("chat")


@pytest.mark.parametrize(
    "raw,device",
    [
        ("not json", None),
        ('{"intent":"control","steps":[]}', None),
        ('{"intent":"control","steps":[{"action":"open_settings","params":{}}]}', None),
        ('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"koPassword","value":"x"}}]}', None),
        ('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"volume","value":101}}]}', None),
        ('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"koUsername","value":"x"}}]}', None),
        ('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"volume","value":50,"extra":1}}]}', None),
        ('{"intent":"control","steps":[{"action":"settings.adjust","params":{"key":"volume","delta":0}}]}', None),
        ('{"intent":"control","steps":[{"action":"settings.adjust","params":{"key":"volume","delta":10,"x":1}}]}', None),
        ('{"intent":"control","steps":[{"action":"reader.next_page","params":{}}]}', {"state": {"reader": {"screen": "home"}}}),
        ('{"intent":"control","steps":[{"action":"reader.goto_page","params":{"page":99}}]}',
         {"state": {"reader": {"screen": "reader", "page_count": 10}}}),
        ('{"intent":"control","steps":[{"action":"ui.back","params":{}}]} trailing', None),
        ('{"intent":"control","steps":[{"action":"ui.list","params":{"count":9}}]}', None),
        ('{"intent":"clarify","reply":""}', None),
    ],
)
def test_parse_rejects_invalid_or_unsafe_plans(raw, device):
    assert parse_intent_response(raw, device) is None


def test_reader_action_allowed_in_reader_context():
    raw = '{"intent":"control","steps":[{"action":"reader.next_page","params":{"count":2}}]}'
    decision = parse_intent_response(raw, {"state": {"reader": {"screen": "reader", "page_count": 10}}})
    assert decision is not None and decision.steps[0].params == {"count": 2}


@pytest.mark.asyncio
async def test_router_calls_provider_and_returns_decision():
    provider = FakeProvider('{"intent":"control","steps":[{"action":"app.open_calendar","params":{}}]}')
    router = LlmIntentRouter(_settings(), provider_factory=lambda: provider)
    assert router.enabled
    decision = await router.resolve("我想去看一下日历", {"state": {"reader": {"screen": "home"}}})
    assert decision is not None and decision.steps[0].action == "app.open_calendar"
    assert provider.calls and provider.calls[0]["prompt"] == "用户语音转写：我想去看一下日历"
    assert "当前设备状态" in provider.calls[0]["system"]
    assert "settings.adjust" in provider.calls[0]["system"]


@pytest.mark.asyncio
async def test_router_gate_skips_chat_and_deterministic_commands():
    provider = FakeProvider('{"intent":"chat"}')
    router = LlmIntentRouter(_settings(), provider_factory=lambda: provider)
    assert await router.resolve("今天天气怎么样") is None
    assert await router.resolve("打开设置") is None
    assert await router.resolve("帮我打开设置") is None  # now fast path
    assert provider.calls == []


@pytest.mark.asyncio
async def test_router_provider_errors_and_timeouts_fall_back():
    class Boom(Exception):
        pass

    router = LlmIntentRouter(_settings(), provider_factory=lambda: FakeProvider(raises=Boom("x")))
    assert await router.resolve("我想去看一下日历") is None
    router = LlmIntentRouter(_settings(), provider_factory=lambda: FakeProvider(delay=0.2))
    router.settings.intent_router_timeout_seconds = 0.01
    assert await router.resolve("我想去看一下日历") is None


class FakeWebSocket:
    def __init__(self) -> None:
        self.sent: list[dict] = []

    async def send_text(self, frame: str) -> None:
        self.sent.append(json.loads(frame))

    async def close(self, code: int = 1000, reason: str = "") -> None:
        pass


async def _run_twin_turn(tmp_path, text: str, provider: FakeProvider):
    settings = _settings()
    store = TwinStore(tmp_path / "twin.db", stale_seconds=30)
    store.open()
    router = LlmIntentRouter(settings, provider_factory=lambda: provider)
    svc = TwinService(settings, store, intent_router=router)
    ws = FakeWebSocket()
    conn = await svc.connect("dev1", ws)
    await svc.handle_event("dev1", parse_device_control_event(json.dumps(_snapshot())))

    async def device_loop():
        seen = 0
        try:
            while True:
                while seen < len(ws.sent):
                    msg = ws.sent[seen]
                    seen += 1
                    if msg.get("type") != "command.request":
                        continue
                    result = {"page_index": 4} if msg["action"] == "reader.next_page" else {}
                    await svc.handle_event(
                        "dev1",
                        parse_device_control_event(
                            json.dumps(
                                {
                                    "type": "command.result",
                                    "protocol_version": 2,
                                    "command_id": msg["command_id"],
                                    "task_id": msg.get("task_id", ""),
                                    "device_id": "dev1",
                                    "boot_id": "boot-a",
                                    "status": "succeeded",
                                    "started_state_version": 1,
                                    "completed_state_version": 1,
                                    "result": result,
                                }
                            )
                        ),
                    )
                await asyncio.sleep(0.005)
        except asyncio.CancelledError:
            return

    task = asyncio.create_task(device_loop())
    try:
        turn = await svc.handle_voice_turn("dev1", text)
        requests = [m for m in ws.sent if m.get("type") == "command.request"]
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
        await conn.stop()
        await svc.shutdown()
        store.close()
    return turn, requests


async def _run_twin(tmp_path, text: str, provider: FakeProvider):
    turn, requests = await _run_twin_turn(tmp_path, text, provider)
    return turn.reply, requests


@pytest.mark.asyncio
async def test_twin_voice_uses_router_plan_for_paraphrase(tmp_path):
    provider = FakeProvider('{"intent":"control","steps":[{"action":"app.open_calendar","params":{}}]}')
    reply, requests = await _run_twin(tmp_path, "我想去看一下日历", provider)
    assert reply == "已打开万年历。"
    assert len(requests) == 1 and requests[0]["action"] == "app.open_calendar"


@pytest.mark.asyncio
async def test_twin_voice_router_clarify_returns_reply_without_command(tmp_path):
    provider = FakeProvider('{"intent":"clarify","reply":"你想打开哪个设置页？"}')
    reply, requests = await _run_twin(tmp_path, "帮我打开那个设置", provider)
    assert reply == "你想打开哪个设置页？"
    assert requests == []


@pytest.mark.asyncio
async def test_twin_voice_router_marks_clarify_for_follow_up_but_not_control(tmp_path):
    clarify = FakeProvider('{"intent":"clarify","reply":"你想打开哪个设置页？"}')
    turn, requests = await _run_twin_turn(tmp_path / "clarify", "帮我打开那个设置", clarify)
    assert turn.reply == "你想打开哪个设置页？"
    assert turn.follow_up is True
    assert requests == []

    control = FakeProvider('{"intent":"control","steps":[{"action":"app.open_calendar","params":{}}]}')
    turn, requests = await _run_twin_turn(tmp_path / "control", "我想去看一下日历", control)
    assert turn.reply == "已打开万年历。"
    assert turn.follow_up is False
    assert len(requests) == 1


@pytest.mark.asyncio
async def test_twin_voice_router_chat_or_failure_returns_none(tmp_path):
    for provider in (
        FakeProvider('{"intent":"chat"}'),
        FakeProvider("not json"),
        FakeProvider(raises=RuntimeError("boom")),
    ):
        reply, requests = await _run_twin(tmp_path / f"c{id(provider)}", "我想去看一下日历", provider)
        assert reply is None
        assert requests == []


@pytest.mark.asyncio
async def test_twin_voice_router_does_not_bypass_tool_validation(tmp_path):
    provider = FakeProvider('{"intent":"control","steps":[{"action":"settings.set","params":{"key":"volume","value":500}}]}')
    reply, requests = await _run_twin(tmp_path, "把声音开到好大声", provider)
    assert reply is None
    assert requests == []
