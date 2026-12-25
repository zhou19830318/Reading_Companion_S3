"""Digital-twin ui.* / settings.* protocol, tool, voice and service tests."""

from __future__ import annotations

import asyncio
import json
import uuid

import pytest

from relay import tool_registry
from relay.config import Settings
from relay.control_protocol import parse_device_control_event
from relay.tool_registry import ToolError, validate_command
from relay.twin_service import TwinService
from relay.twin_store import TwinStore
from relay.voice_commands import parse_voice_command, parse_voice_plan


def snapshot(version: int = 1) -> dict:
    return {
        "type": "state.snapshot",
        "protocol_version": 2,
        "device_id": "dev1",
        "schema_version": 2,
        "boot_id": "boot-a",
        "state_version": version,
        "event_id": f"ev{version}",
        "reader": {"screen": "home", "page_index": 0, "page_count": 0},
        "ui": {
            "screen": "settings",
            "menu": "settings",
            "title": "系统设置",
            "selected_index": -1,
            "item_count": 22,
            "can_back": True,
        },
        "settings": {
            "available": True,
            "category": "display",
            "category_index": 0,
            "category_count": 4,
            "selected_index": -1,
            "item_count": 8,
            "setting_count": 49,
        },
    }


def frame(event_type: str, **fields):
    return parse_device_control_event(json.dumps({"type": event_type, "protocol_version": 2, **fields}))


# ----------------------------------------------------------------- protocol


def test_snapshot_and_delta_project_ui_and_settings(tmp_path):
    store = TwinStore(tmp_path / "twin.db")
    store.open()
    try:
        store.apply_event("dev1", parse_device_control_event(json.dumps(snapshot())), now=1000.0)
        dev = store.get_device("dev1", now=1000.0)
        assert dev is not None
        assert dev["state"]["ui"]["menu"] == "settings"
        assert dev["state"]["ui"]["title"] == "系统设置"
        assert dev["state"]["settings"]["category"] == "display"
        assert dev["state"]["settings"]["category_count"] == 4

        delta = {
            "type": "state.delta",
            "protocol_version": 2,
            "device_id": "dev1",
            "schema_version": 2,
            "boot_id": "boot-a",
            "state_version": 2,
            "base_state_version": 1,
            "event_id": "ev2",
            "changes": {
                "ui": {"selected_index": 3, "title": "显示"},
                "settings": {"category": "system", "category_index": 3, "selected_index": 2, "item_count": 9},
            },
        }
        result = store.apply_event("dev1", parse_device_control_event(json.dumps(delta)), now=1001.0)
        assert result["accepted"] is True
        assert result["reason"] == "delta_applied"
        dev = store.get_device("dev1", now=1001.0)
        assert dev["state"]["ui"]["selected_index"] == 3
        assert dev["state"]["ui"]["menu"] == "settings"  # merged, not replaced
        assert dev["state"]["settings"]["category"] == "system"
        assert dev["state"]["settings"]["category_index"] == 3
        assert dev["state"]["settings"]["category_count"] == 4
    finally:
        store.close()


def test_delta_still_rejects_unknown_sections():
    bad = {
        "type": "state.delta",
        "protocol_version": 2,
        "device_id": "dev1",
        "schema_version": 2,
        "boot_id": "boot-a",
        "state_version": 2,
        "base_state_version": 1,
        "event_id": "ev2",
        "changes": {"bogus": {"x": 1}},
    }
    from relay.control_protocol import ControlProtocolError

    with pytest.raises(ControlProtocolError):
        parse_device_control_event(json.dumps(bad))


# ------------------------------------------------------------- tool registry


def test_ui_tools_validate_and_normalize():
    assert validate_command("ui.list", {}, None)["params"] == {"page": 1, "count": 8}
    assert validate_command("ui.list", {"page": 2, "count": 5}, None)["params"] == {"page": 2, "count": 5}
    for params in ({"page": 0}, {"page": True}, {"count": 9}, {"count": 0}, {"extra": 1}):
        with pytest.raises(ToolError) as exc:
            validate_command("ui.list", params, None)
        assert exc.value.code == "INVALID_PARAMS"

    assert validate_command("ui.open", {"target": "settings.display"}, None)["params"] == {
        "target": "settings.display"
    }
    assert validate_command("ui.open", {"target": "settings:system"}, None)["params"] == {"target": "settings.system"}
    assert validate_command("ui.open", {"target": "reader_menu"}, None)["params"] == {"target": "reader_menu"}
    for target in ("settings.status_bar", "nope", "bad target", "", "x" * 65):
        with pytest.raises(ToolError) as exc:
            validate_command("ui.open", {"target": target}, None)
        assert exc.value.code == "INVALID_PARAMS"
    with pytest.raises(ToolError) as exc:
        validate_command("ui.open", {}, None)
    assert exc.value.code == "INVALID_PARAMS"

    assert validate_command("ui.select", {"index": 0}, None)["params"] == {"index": 0}
    assert validate_command("ui.select", {"item": "setting:volume"}, None)["params"] == {
        "item": "setting:volume"
    }
    for params in (
        {},
        {"index": 1, "item": "setting:volume"},
        {"index": -1},
        {"index": 1001},
        {"index": True},
        {"item": "bad item"},
        {"item": ""},
    ):
        with pytest.raises(ToolError) as exc:
            validate_command("ui.select", params, None)
        assert exc.value.code == "INVALID_PARAMS"

    assert validate_command("ui.back", {}, None)["params"] == {}
    with pytest.raises(ToolError) as exc:
        validate_command("ui.back", {"x": 1}, None)
    assert exc.value.code == "INVALID_PARAMS"


def test_settings_tools_validate_types_ranges_and_keys():
    assert validate_command("settings.list", {}, None)["params"] == {"page": 1, "count": 8}
    assert validate_command("settings.list", {"category": "system"}, None)["params"] == {
        "page": 1,
        "count": 8,
        "category": "system",
    }
    assert validate_command("settings.list", {"category": "all"}, None)["params"] == {"page": 1, "count": 8}
    for params in ({"category": "bogus"}, {"category": 1}, {"page": 0}, {"count": 9}):
        with pytest.raises(ToolError) as exc:
            validate_command("settings.list", params, None)
        assert exc.value.code == "INVALID_PARAMS"

    assert validate_command("settings.get", {"key": "volume"}, None)["params"] == {"key": "volume"}
    with pytest.raises(ToolError) as exc:
        validate_command("settings.get", {"key": "notARealKey"}, None)
    assert exc.value.code == "NOT_AVAILABLE"
    with pytest.raises(ToolError) as exc:
        validate_command("settings.get", {"key": "bad key"}, None)
    assert exc.value.code == "INVALID_PARAMS"

    assert validate_command("settings.set", {"key": "volume", "value": 50}, None)["params"] == {
        "key": "volume",
        "value": 50,
    }
    assert validate_command("settings.set", {"key": "soundFeedback", "value": True}, None)["params"]["value"] is True
    assert validate_command("settings.set", {"key": "soundFeedback", "value": 1}, None)["params"]["value"] is True
    assert validate_command("settings.set", {"key": "fontSize", "value": 3}, None)["params"]["value"] == 3
    assert validate_command("settings.set", {"key": "koUsername", "value": "abc"}, None, confirmed=True)["params"]["value"] == "abc"

    cases = [
        ({"key": "volume", "value": 101}, "OUT_OF_RANGE"),
        ({"key": "volume", "value": -1}, "OUT_OF_RANGE"),
        ({"key": "volume", "value": "50"}, "INVALID_PARAMS"),
        ({"key": "volume", "value": True}, "INVALID_PARAMS"),
        ({"key": "fontSize", "value": 4}, "OUT_OF_RANGE"),
        ({"key": "sleepScreen", "value": 7}, "OUT_OF_RANGE"),
        ({"key": "soundFeedback", "value": "yes"}, "INVALID_PARAMS"),
        ({"key": "koUsername", "value": 3}, "INVALID_PARAMS"),
        ({"key": "koUsername", "value": "x" * 256}, "INVALID_PARAMS"),
        ({"key": "notARealKey", "value": 1}, "NOT_AVAILABLE"),
    ]
    for params, code in cases:
        with pytest.raises(ToolError) as exc:
            validate_command("settings.set", params, None, confirmed=True)
        assert exc.value.code == code

    # Sensitive credential/sync settings need an explicit confirmation, while
    # ordinary settings stay on the single-step path.
    for key in ("koUsername", "koPassword", "koServerUrl"):
        validated = validate_command("settings.set", {"key": key, "value": "x"}, None, confirmed=True)
        assert validated["requires_confirmation"] is True
        with pytest.raises(ToolError) as exc:
            validate_command("settings.set", {"key": key, "value": "x"}, None)
        assert exc.value.code == "CONFIRMATION_REQUIRED"
    assert validate_command("settings.set", {"key": "volume", "value": 50}, None)["requires_confirmation"] is False


# ------------------------------------------------------------------- voice


@pytest.mark.parametrize(
    "text,action,params",
    [
        ("打开显示设置", "ui.open", {"target": "settings.display"}),
        ("打开按键设置", "ui.open", {"target": "settings.controls"}),
        ("返回", "ui.back", {}),
        ("返回上一级", "ui.back", {}),
        ("当前菜单", "ui.list", {}),
        ("选择第三项", "ui.select", {"index": 2}),
        ("点击第2项", "ui.select", {"index": 1}),
        ("选中第四项", "ui.select", {"index": 3}),
        ("选择音量", "ui.select", {"item": "setting:volume"}),
        ("点字体", "ui.select", {"item": "setting:fontFamily"}),
        ("查看设置列表", "settings.list", {"category": "all"}),
        ("显示设置列表", "settings.list", {"category": "display"}),
        ("音量调到50", "settings.set", {"key": "volume", "value": 50}),
        ("把音量调到百分之八十", "settings.set", {"key": "volume", "value": 80}),
        ("音量调到百分之50", "settings.set", {"key": "volume", "value": 50}),
        ("最大音量", "settings.set", {"key": "volume", "value": 100}),
        ("静音", "settings.set", {"key": "volume", "value": 0}),
        ("声音大一点", "settings.adjust", {"key": "volume", "delta": 10}),
        ("声音小点", "settings.adjust", {"key": "volume", "delta": -10}),
        ("查询音量", "settings.get", {"key": "volume"}),
        ("当前音量是多少", "settings.get", {"key": "volume"}),
        ("音量现在多少", "settings.get", {"key": "volume"}),
        ("自动休眠30分钟", "settings.set", {"key": "sleepTimeoutMinutes", "value": 30}),
        ("把休眠时间设为15分钟", "settings.set", {"key": "sleepTimeoutMinutes", "value": 15}),
        ("关闭自动休眠", "settings.set", {"key": "sleepTimeoutMinutes", "value": 31}),
        ("把字号设为特大", "settings.set", {"key": "fontSize", "value": 3}),
        ("字号调大", "settings.adjust", {"key": "fontSize", "delta": 1}),
        ("字号小一点", "settings.adjust", {"key": "fontSize", "delta": -1}),
        ("字体设为黑体", "settings.set", {"key": "fontFamily", "value": 1}),
        ("字体换成Noto Serif", "settings.set", {"key": "fontFamily", "value": 0}),
        ("行距设为宽松", "settings.set", {"key": "lineSpacing", "value": 2}),
        ("横屏", "settings.set", {"key": "orientation", "value": 1}),
        ("竖屏", "settings.set", {"key": "orientation", "value": 0}),
        ("打开按键音", "settings.set", {"key": "soundFeedback", "value": True}),
        ("关闭按键音", "settings.set", {"key": "soundFeedback", "value": False}),
        ("查询按键音", "settings.get", {"key": "soundFeedback"}),
        ("按键音开了吗", "settings.get", {"key": "soundFeedback"}),
        ("显示隐藏文件", "settings.set", {"key": "showHiddenFiles", "value": True}),
        ("不显示隐藏文件", "settings.set", {"key": "showHiddenFiles", "value": False}),
    ],
)
def test_voice_ui_settings_phrases(text, action, params):
    cmd = parse_voice_command(text)
    assert cmd is not None, text
    assert cmd.action == action
    assert cmd.params == params


@pytest.mark.parametrize(
    "text",
    [
        "把音量调到两百",
        "音量调到101",
        "字号设为巨大",
        "自动休眠0分钟",
        "选择第0项",
        "今天天气怎么样",
        "切换阅读方向",  # must stay reader.rotate_screen, not ui.select
    ],
)
def test_voice_ui_settings_false_positives(text):
    cmd = parse_voice_command(text)
    if text == "切换阅读方向":
        assert cmd is not None and cmd.action == "reader.rotate_screen"
    else:
        assert cmd is None


def test_voice_ui_settings_compound_plan():
    plan = parse_voice_plan("打开显示设置然后选择第三项")
    assert plan is not None
    assert [(c.action, c.params) for c in plan] == [
        ("ui.open", {"target": "settings.display"}),
        ("ui.select", {"index": 2}),
    ]
    plan = parse_voice_plan("音量调到30然后返回")
    assert plan is not None
    assert [(c.action, c.params) for c in plan] == [
        ("settings.set", {"key": "volume", "value": 30}),
        ("ui.back", {}),
    ]
    assert parse_voice_plan("打开显示设置然后讲个故事") is None


# ----------------------------------------------------------------- service


class FakeWebSocket:
    def __init__(self) -> None:
        self.sent: list[dict] = []

    async def send_text(self, frame: str) -> None:
        self.sent.append(json.loads(frame))

    async def close(self, code: int = 1000, reason: str = "") -> None:
        pass


async def _run_voice(tmp_path, text, responder):
    settings = Settings(
        **{
            "RELAY_DEVICE_TOKEN": "t",
            "TWIN_RESULT_GRACE_MS": "0",
            "TWIN_STALE_SECONDS": "30",
            "TWIN_VOICE_COMMAND_WAIT_MS": "500",
        }
    )
    store = TwinStore(tmp_path / f"twin-{uuid.uuid4().hex}.db", stale_seconds=30)
    store.open()
    svc = TwinService(settings, store)
    ws = FakeWebSocket()
    conn = await svc.connect("dev1", ws)
    await svc.handle_event("dev1", parse_device_control_event(json.dumps(snapshot())))

    async def device_loop():
        seen = 0
        try:
            while True:
                while seen < len(ws.sent):
                    msg = ws.sent[seen]
                    seen += 1
                    if msg.get("type") != "command.request":
                        continue
                    await svc.handle_event(
                        "dev1",
                        frame(
                            "command.accepted",
                            command_id=msg["command_id"],
                            task_id=msg.get("task_id", ""),
                            device_id="dev1",
                            state_version=1,
                        ),
                    )
                    status, result, error = responder(msg)
                    fields = {
                        "command_id": msg["command_id"],
                        "task_id": msg.get("task_id", ""),
                        "device_id": "dev1",
                        "boot_id": "boot-a",
                        "status": status,
                        "started_state_version": 1,
                        "completed_state_version": 1,
                        "result": result,
                    }
                    if error:
                        fields["error"] = error
                    await svc.handle_event("dev1", frame("command.result", **fields))
                await asyncio.sleep(0.005)
        except asyncio.CancelledError:
            return

    task = asyncio.create_task(device_loop())
    try:
        reply = await svc.handle_voice_transcript("dev1", text)
        requests = [m for m in ws.sent if m.get("type") == "command.request"]
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
        await conn.stop()
        await svc.shutdown()
        store.close()
    return reply, requests


def _ok(msg, result):
    return ("succeeded", result, None)


@pytest.mark.asyncio
async def test_voice_ui_open_select_back_list(tmp_path):
    reply, reqs = await _run_voice(
        tmp_path,
        "打开显示设置",
        lambda msg: _ok(msg, {"screen": "settings", "menu": "settings", "title": "系统设置", "selected_index": -1, "item_count": 8, "can_back": True}),
    )
    assert reply == "已打开显示设置。"
    assert len(reqs) == 1 and reqs[0]["action"] == "ui.open"
    assert reqs[0]["params"] == {"target": "settings.display"}

    reply, reqs = await _run_voice(
        tmp_path,
        "选择第三项",
        lambda msg: _ok(msg, {"screen": "settings", "menu": "settings", "title": "系统设置", "selected_index": 2, "item_count": 8, "can_back": True}),
    )
    assert reply == "已选择第 3 项。"
    assert reqs[0]["action"] == "ui.select" and reqs[0]["params"] == {"index": 2}

    reply, reqs = await _run_voice(
        tmp_path,
        "返回",
        lambda msg: _ok(msg, {"menu": "home", "title": "首页", "selected_index": 0, "item_count": 12, "can_back": False}),
    )
    assert reply == "已返回上一级。"
    assert reqs[0]["action"] == "ui.back" and reqs[0]["params"] == {}

    reply, reqs = await _run_voice(
        tmp_path,
        "当前菜单",
        lambda msg: _ok(
            msg,
            {
                "menu": "settings",
                "title": "系统设置",
                "selected_index": 0,
                "can_back": True,
                "page": 1,
                "count": 8,
                "total": 3,
                "items": [
                    {"index": 0, "id": "setting:sleepScreen", "label": "休眠屏幕", "kind": "setting", "value": "深色"},
                    {"index": 1, "id": "setting:volume", "label": "音量", "kind": "setting", "value": "20%"},
                    {"index": 2, "id": "action:Network", "label": "WiFi 网络", "kind": "action", "value": ""},
                ],
            },
        ),
    )
    assert reply == "当前菜单共 3 项：休眠屏幕、音量、WiFi 网络。"
    assert reqs[0]["action"] == "ui.list" and reqs[0]["params"] == {"page": 1, "count": 8}


@pytest.mark.asyncio
async def test_voice_ui_open_not_available_reply(tmp_path):
    reply, reqs = await _run_voice(
        tmp_path,
        "打开显示设置",
        lambda msg: ("failed", {}, {"code": "NOT_AVAILABLE", "message": "screen or menu is not available"}),
    )
    assert reply == "设备当前无法打开该界面。"
    assert reqs[0]["action"] == "ui.open"


@pytest.mark.asyncio
async def test_voice_settings_list_get_set_and_adjust(tmp_path):
    reply, reqs = await _run_voice(
        tmp_path,
        "查看设置列表",
        lambda msg: _ok(
            msg,
            {
                "category": "all",
                "page": 1,
                "count": 8,
                "total": 2,
                "items": [
                    {"key": "volume", "name": "音量", "type": "value", "category": "system", "sensitive": False, "value": 20},
                    {"key": "fontSize", "name": "字体大小", "type": "enum", "category": "reader", "sensitive": False, "value": 1},
                ],
            },
        ),
    )
    assert reply == "共 2 项设置：音量、字体大小。"
    assert reqs[0]["action"] == "settings.list" and reqs[0]["params"] == {"page": 1, "count": 8}

    reply, reqs = await _run_voice(
        tmp_path,
        "查询音量",
        lambda msg: _ok(
            msg,
            {
                "key": "volume",
                "name": "音量",
                "type": "value",
                "category": "system",
                "sensitive": False,
                "value": 50,
                "min": 0,
                "max": 100,
                "step": 10,
            },
        ),
    )
    assert reply == "音量当前是50%。"
    assert reqs[0]["action"] == "settings.get" and reqs[0]["params"] == {"key": "volume"}

    reply, reqs = await _run_voice(
        tmp_path,
        "音量调到80",
        lambda msg: _ok(
            msg,
            {
                "key": "volume",
                "name": "音量",
                "type": "value",
                "category": "system",
                "sensitive": False,
                "value": 80,
                "min": 0,
                "max": 100,
                "step": 10,
                "changed": True,
            },
        ),
    )
    assert reply == "音量已设为80%。"
    assert reqs[0]["action"] == "settings.set"
    assert reqs[0]["params"] == {"key": "volume", "value": 80}

    reply, reqs = await _run_voice(
        tmp_path,
        "打开按键音",
        lambda msg: _ok(
            msg,
            {
                "key": "soundFeedback",
                "name": "按键音",
                "type": "toggle",
                "category": "controls",
                "sensitive": False,
                "value": True,
                "changed": True,
            },
        ),
    )
    assert reply == "按键音已开启。"
    assert reqs[0]["action"] == "settings.set"
    assert reqs[0]["params"] == {"key": "soundFeedback", "value": True}

    def adjust_responder(msg):
        if msg["action"] == "settings.get":
            return _ok(
                msg,
                {
                    "key": "volume",
                    "name": "音量",
                    "type": "value",
                    "category": "system",
                    "sensitive": False,
                    "value": 50,
                    "min": 0,
                    "max": 100,
                    "step": 10,
                },
            )
        assert msg["action"] == "settings.set"
        return _ok(
            msg,
            {
                "key": "volume",
                "name": "音量",
                "type": "value",
                "category": "system",
                "sensitive": False,
                "value": 60,
                "min": 0,
                "max": 100,
                "step": 10,
                "changed": True,
            },
        )

    reply, reqs = await _run_voice(tmp_path, "声音大一点", adjust_responder)
    assert reply == "音量已设为60%。"
    assert [r["action"] for r in reqs] == ["settings.get", "settings.set"]
    assert reqs[1]["params"] == {"key": "volume", "value": 60}


@pytest.mark.asyncio
async def test_voice_settings_error_reply_and_readonly_plan_step(tmp_path):
    # Relay's voice parser already rejects out-of-range values (falls to LLM).
    reply, reqs = await _run_voice(
        tmp_path,
        "音量调到200",
        lambda msg: ("failed", {}, {"code": "INVALID_PARAMS", "message": "bad"}),
    )
    assert reqs == []
    assert reply is None

    reply, reqs = await _run_voice(
        tmp_path,
        "字号设为特大",
        lambda msg: ("failed", {}, {"code": "OUT_OF_RANGE", "message": "bad"}),
    )
    assert len(reqs) == 1 and reqs[0]["action"] == "settings.set"
    assert reply == "设置值超出范围。"

    reply, reqs = await _run_voice(
        tmp_path,
        "查询不存在的设置",
        lambda msg: ("failed", {}, {"code": "INVALID_PARAMS", "message": "bad"}),
    )
    assert reqs == []
    assert reply is None

    def plan_responder(msg):
        if msg["action"] == "ui.list":
            return _ok(
                msg,
                {
                    "menu": "home",
                    "title": "首页",
                    "selected_index": 0,
                    "can_back": False,
                    "page": 1,
                    "count": 8,
                    "total": 1,
                    "items": [{"index": 0, "id": "settings", "label": "设置", "kind": "screen", "value": ""}],
                },
            )
        assert msg["action"] == "ui.back"
        return _ok(msg, {"menu": "home", "title": "首页", "selected_index": 0, "item_count": 12, "can_back": False})

    reply, reqs = await _run_voice(tmp_path, "当前菜单然后返回", plan_responder)
    assert [r["action"] for r in reqs] == ["ui.list", "ui.back"]
    assert reply == "当前菜单共 1 项：设置。已返回上一级。"
