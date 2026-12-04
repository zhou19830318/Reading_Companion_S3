"""Setup page (/admin): loopback-only access and the credential payload."""

from __future__ import annotations

from fastapi.testclient import TestClient

from relay import admin_page
from relay.main import app


def test_admin_endpoints_reject_non_loopback_without_token():
    client = TestClient(app)  # TestClient's peer address is "testclient", not loopback
    assert client.get("/admin").status_code == 403
    assert client.get("/admin/status").status_code == 403


def test_admin_status_accepts_admin_token():
    client = TestClient(app)
    response = client.get("/admin/status", headers={"X-Admin-Token": "test-admin-token"})
    assert response.status_code == 200
    body = response.json()
    assert body["deviceToken"] == "test-device-token"
    assert body["deviceId"] == "debug-client"
    assert body["relayUrl"].endswith("/api/v1/voice/stream")
    assert "asr" in body["status"]


def test_admin_page_renders_for_loopback(monkeypatch):
    monkeypatch.setattr(admin_page, "_is_loopback", lambda request: True)
    client = TestClient(app)
    page = client.get("/admin")
    assert page.status_code == 200
    assert "Voice Relay" in page.text
    # Voice pickers are closed dropdowns, not free-text inputs.
    assert '<select id="f-voice-zh">' in page.text
    assert '<select id="f-voice-en">' in page.text
    assert "<datalist" not in page.text
    assert 'id="ttsPreviewZh"' in page.text
    status = client.get("/admin/status")
    assert status.status_code == 200
    assert status.json()["deviceToken"] == "test-device-token"


def test_admin_metrics_expose_samples_only_with_the_admin_token():
    client = TestClient(app)
    assert client.get("/admin/metrics").status_code == 403
    response = client.get("/admin/metrics", headers={"X-Admin-Token": "test-admin-token"})
    assert response.status_code == 200
    body = response.json()
    assert body["ok"] is True
    assert any(sample["name"] == "ws_connections_active" for sample in body["samples"])


def test_admin_settings_store_the_tts_voice_and_prosody():
    client = TestClient(app)
    admin = {"X-Admin-Token": "test-admin-token"}
    response = client.post(
        "/admin/settings",
        json={"tts": {"voiceZh": "zh-CN-YunxiNeural", "rate": "+10%", "pitch": "-5Hz"}},
        headers=admin,
    )
    assert response.status_code == 200
    body = response.json()
    assert body["tts"]["voiceZh"] == "zh-CN-YunxiNeural"
    assert body["tts"]["rate"] == "+10%"
    assert body["ttsSource"]["voiceZh"] == "runtime"
    # Restore for the rest of the suite: reset drops the runtime.json file.
    restored = client.post("/admin/settings", json={"reset": True}, headers=admin)
    assert restored.json()["tts"]["voiceZh"] == "zh-CN-XiaoxiaoNeural"
    assert restored.json()["ttsSource"]["voiceZh"] == "environment"


def test_admin_settings_reject_an_invalid_voice_and_keep_the_old_one():
    client = TestClient(app)
    admin = {"X-Admin-Token": "test-admin-token"}
    response = client.post("/admin/settings", json={"tts": {"voiceZh": "not a voice"}}, headers=admin)
    assert response.status_code == 400
    assert response.json()["ok"] is False
    current = client.get("/admin/settings", headers=admin).json()["tts"]["voiceZh"]
    assert current == "zh-CN-XiaoxiaoNeural"


def test_admin_tts_preview_streams_an_mp3(monkeypatch):
    calls = {}

    async def fake(text, voice, *, rate, volume, pitch, timeout=15.0):
        calls.update(text=text, voice=voice, rate=rate, volume=volume, pitch=pitch)
        return b"ID3preview"

    monkeypatch.setattr(admin_page.tts, "preview_mp3", fake)
    client = TestClient(app)
    admin = {"X-Admin-Token": "test-admin-token"}
    query = "voice=zh-CN-YunxiNeural&rate=%2B10%25&volume=-5%25&pitch=%2B2Hz&lang=zh"
    assert client.get("/admin/tts/preview?" + query).status_code == 403
    response = client.get("/admin/tts/preview?" + query, headers=admin)
    assert response.status_code == 200
    assert response.headers["content-type"] == "audio/mpeg"
    assert response.content == b"ID3preview"
    assert calls["voice"] == "zh-CN-YunxiNeural"
    assert calls["rate"] == "+10%"
    assert calls["volume"] == "-5%"
    assert calls["pitch"] == "+2Hz"
    assert "试听" in calls["text"]


def test_admin_tts_preview_rejects_an_unknown_voice():
    client = TestClient(app)
    response = client.get(
        "/admin/tts/preview?voice=not%20a%20voice",
        headers={"X-Admin-Token": "test-admin-token"},
    )
    assert response.status_code == 400
    assert response.json()["ok"] is False


def test_admin_settings_clear_the_tts_cache_only_with_the_admin_token():
    client = TestClient(app)
    assert client.post("/admin/settings", json={"cacheClear": True}).status_code == 403
    response = client.post(
        "/admin/settings", json={"cacheClear": True}, headers={"X-Admin-Token": "test-admin-token"}
    )
    assert response.status_code == 200
    assert response.json()["ok"] is True
    assert response.json()["cache"]["entries"] == 0
