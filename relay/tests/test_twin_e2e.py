"""End-to-end v2 control WebSocket + HTTP twin surface through FastAPI."""

from __future__ import annotations

import time
import uuid

import pytest
from fastapi.testclient import TestClient
from starlette.websockets import WebSocketDisconnect

from relay.config import reload_settings
from relay.main import app

DEVICE = "debug-client"
TWIN_HEADERS = {
    "Authorization": "Bearer test-device-token",
    "X-Device-Id": DEVICE,
    "X-Control-Protocol": "2",
}
VOICE_HEADERS = {
    "Authorization": "Bearer test-device-token",
    "X-Device-Id": DEVICE,
    "X-Voice-Protocol": "1",
}
ADMIN_HEADERS = {"Authorization": "Bearer test-admin-token"}
FRAME_40MS = b"\x01\x02" * 640


@pytest.fixture()
def client():
    reload_settings()
    with TestClient(app) as c:
        yield c


def snapshot(boot: str, event: str = "e2e-snap-1", version: int = 1, page: int = 3):
    return {
        "type": "state.snapshot",
        "protocol_version": 2,
        "device_id": DEVICE,
        "schema_version": 2,
        "boot_id": boot,
        "state_version": version,
        "event_id": event,
        "observed_at": "2026-01-01T00:00:00Z",
        "device": {
            "firmware_version": "1.16.7",
            "board": "onepage-s3",
            "wifi": "connected",
            "battery_percent": 80,
            "audio_state": "idle",
        },
        "reader": {
            "screen": "reader",
            "book_id": "book123",
            "book_title": "测试书",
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


def poll_device(client, headers=TWIN_HEADERS, predicate=None, timeout=2.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        r = client.get(f"/api/v1/twin/{DEVICE}", headers=headers)
        last = r
        if r.status_code == 200 and (predicate is None or predicate(r.json())):
            return r.json()
        time.sleep(0.02)
    raise AssertionError(f"condition not met; last={last.status_code} {last.text if last else ''}")


def poll_command(client, command_id: str, predicate, timeout=2.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        r = client.get(f"/api/v1/twin/{DEVICE}/commands/{command_id}", headers=TWIN_HEADERS)
        last = r
        if r.status_code == 200 and predicate(r.json()):
            return r.json()
        time.sleep(0.02)
    raise AssertionError(f"command condition not met; last={last.status_code if last else ''}")


def test_twin_simulate_voice_fast_path_matching(client):
    # The /voice debug hook runs a transcript through the deterministic
    # voice-command fast path. A short navigation utterance matches and, with
    # no twin connection, reports the offline reply; an unmatched utterance
    # returns matched=false with no reply (it would fall back to the LLM).
    r = client.post(f"/api/v1/twin/{DEVICE}/voice", headers=TWIN_HEADERS, json={"text": "下一页"})
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["ok"] is True
    assert body["matched"] is True
    assert "未就绪" in body["reply"]  # device control connection is offline

    r = client.post(f"/api/v1/twin/{DEVICE}/voice", headers=TWIN_HEADERS, json={"text": "今天天气怎么样"})
    assert r.status_code == 200
    body = r.json()
    assert body["ok"] is True and body["matched"] is False and body["reply"] is None

    # Auth: a missing token is rejected like the other twin endpoints.
    r = client.post(
        f"/api/v1/twin/{DEVICE}/voice",
        headers={"Authorization": "Bearer wrong", "X-Device-Id": DEVICE},
        json={"text": "下一页"},
    )
    assert r.status_code == 401


def test_twin_ws_auth_and_protocol_header_gate(client):
    with pytest.raises(WebSocketDisconnect) as exc:
        with client.websocket_connect(
            "/api/v1/twin/stream",
            headers={k: v for k, v in TWIN_HEADERS.items() if k != "X-Control-Protocol"},
        ):
            pass
    assert exc.value.code == 4400
    with pytest.raises(WebSocketDisconnect) as exc:
        with client.websocket_connect(
            "/api/v1/twin/stream",
            headers={**TWIN_HEADERS, "Authorization": "Bearer wrong"},
        ):
            pass
    assert exc.value.code == 4401


def test_twin_e2e_snapshot_command_result_delta_and_reconnect_calibration(client):
    boot = f"boot-{uuid.uuid4().hex[:12]}"
    with client.websocket_connect("/api/v1/twin/stream", headers=TWIN_HEADERS) as ws:
        hello = ws.receive_json()
        assert hello["type"] == "state.request_snapshot"
        assert hello["protocol_version"] == 2
        ws.send_json(snapshot(boot))
        state = poll_device(client, predicate=lambda b: b["freshness"] == "fresh" and b["boot_id"] == boot)
        assert state["online"] is True
        assert state["control_connected"] is True
        assert state["state"]["reader"]["page_index"] == 3
        assert state["state"]["reader"]["book_title"] == "测试书"

        command_id = f"e2e-cmd-{uuid.uuid4().hex[:10]}"
        r = client.post(
            f"/api/v1/twin/{DEVICE}/commands",
            headers=TWIN_HEADERS,
            json={
                "command_id": command_id,
                "task_id": "task-e2e",
                "request_id": "req-e2e",
                "action": "reader.next_page",
                "params": {"count": 1},
            },
        )
        assert r.status_code == 200, r.text
        body = r.json()
        assert body["ok"] is True and body["status"] == "sent"
        request = ws.receive_json()
        assert request["type"] == "command.request"
        assert request["command_id"] == command_id
        assert request["task_id"] == "task-e2e"
        assert request["expected_state_version"] == 1
        assert request["protocol_version"] == 2

        # Idempotent HTTP retry must not send a second command frame.
        dup = client.post(
            f"/api/v1/twin/{DEVICE}/commands",
            headers=TWIN_HEADERS,
            json={
                "command_id": command_id,
                "task_id": "task-e2e",
                "request_id": "req-e2e",
                "action": "reader.next_page",
                "params": {"count": 1},
            },
        )
        assert dup.status_code == 200 and dup.json()["duplicate"] is True
        next_id = f"e2e-cmd-{uuid.uuid4().hex[:10]}"
        r2 = client.post(
            f"/api/v1/twin/{DEVICE}/commands",
            headers=TWIN_HEADERS,
            json={"command_id": next_id, "action": "reader.previous_page", "params": {}},
        )
        assert r2.status_code == 200
        second_request = ws.receive_json()
        assert second_request["type"] == "command.request" and second_request["command_id"] == next_id

        ws.send_json(
            {
                "type": "command.accepted",
                "protocol_version": 2,
                "command_id": command_id,
                "task_id": "task-e2e",
                "device_id": DEVICE,
                "state_version": 1,
            }
        )
        ws.send_json(
            {
                "type": "command.result",
                "protocol_version": 2,
                "command_id": command_id,
                "task_id": "task-e2e",
                "device_id": DEVICE,
                "boot_id": boot,
                "status": "succeeded",
                "started_state_version": 1,
                "completed_state_version": 2,
                "result": {"page_index": 4, "page_count": 10},
            }
        )
        ws.send_json(
            {
                "type": "state.delta",
                "protocol_version": 2,
                "device_id": DEVICE,
                "schema_version": 2,
                "boot_id": boot,
                "state_version": 2,
                "base_state_version": 1,
                "event_id": f"e2e-delta-{uuid.uuid4().hex[:8]}",
                "observed_at": "2026-01-01T00:00:02Z",
                "changes": {"reader": {"page_index": 4, "progress": 0.4}},
            }
        )
        done = poll_command(client, command_id, lambda b: b["status"] == "succeeded")
        assert done["result"]["page_index"] == 4
        assert done["completed_state_version"] == 2
        state = poll_device(client, predicate=lambda b: b["state_version"] == 2)
        assert state["state"]["reader"]["page_index"] == 4
        assert state["freshness"] == "fresh"

        # Audit trail carries request/task/command ids and no token.
        audit = client.get(f"/api/v1/twin/{DEVICE}/audit", headers=TWIN_HEADERS).json()
        events = [e["event"] for e in audit["entries"]]
        assert "command.created" in events and "command.succeeded" in events
        assert "test-device-token" not in str(audit)

        # Complete the second command so the connection has no pending work.
        ws.send_json(
            {
                "type": "command.result",
                "protocol_version": 2,
                "command_id": next_id,
                "status": "succeeded",
                "completed_state_version": 2,
                "result": {"page_index": 4},
            }
        )
        poll_command(client, next_id, lambda b: b["status"] == "succeeded")

    state = poll_device(client, predicate=lambda b: b["online"] is False and b["freshness"] == "stale")
    assert state["control_connected"] is False
    assert state["state"]["reader"]["page_index"] == 4


def test_twin_ws_bad_frame_gets_protocol_error_and_connection_survives(client):
    boot = f"boot-{uuid.uuid4().hex[:12]}"
    with client.websocket_connect("/api/v1/twin/stream", headers=TWIN_HEADERS) as ws:
        assert ws.receive_json()["type"] == "state.request_snapshot"
        ws.send_text("not-json")
        err = ws.receive_json()
        assert err["type"] == "protocol.error"
        assert err["code"] == "BAD_PROTOCOL"
        ws.send_json(snapshot(boot))
        poll_device(client, predicate=lambda b: b["freshness"] == "fresh" and b["boot_id"] == boot)


def test_twin_http_auth_scope_and_unknown_device(client):
    r = client.get(f"/api/v1/twin/{DEVICE}")
    assert r.status_code == 401
    r = client.get("/api/v1/twin/other-device", headers=TWIN_HEADERS)
    assert r.status_code == 403
    r = client.get("/api/v1/twin/ghost-device-never-seen", headers=ADMIN_HEADERS)
    assert r.status_code == 404
    assert r.json()["error"]["code"] == "DEVICE_NOT_FOUND"


def test_voice_v1_still_serves_chat_and_dictation(client):
    # Regression check that the new control channel did not alter v1 frames.
    def start(mode="relay"):
        return {
            "type": "session.start",
            "requestId": f"v1-{mode}-{uuid.uuid4().hex[:6]}",
            "deviceId": DEVICE,
            "audio": {"sampleRate": 16000, "channels": 1, "format": "pcm_s16le", "frameMs": 40},
            "mode": mode,
        }

    with client.websocket_connect("/api/v1/voice/stream", headers=VOICE_HEADERS) as ws:
        s = start()
        ws.send_json(s)
        started = ws.receive_json()
        assert started["type"] == "session.started"
        ws.send_json({"type": "audio.start", "requestId": s["requestId"], "sessionId": started["sessionId"]})
        ws.send_bytes(FRAME_40MS)
        ws.send_json({"type": "audio.end", "requestId": s["requestId"], "sessionId": started["sessionId"]})
        types = []
        for _ in range(100):
            msg = ws.receive_json()
            types.append(msg["type"])
            if msg["type"] in ("session.done", "error"):
                break
        assert types[-1] == "session.done"
        assert "llm.final" in types
