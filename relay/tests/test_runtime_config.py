"""Runtime capacity limits: recommendation, live apply and the /admin surface.

The environment file is the deployment default; these tests pin the contract of
the page-side override on top of it: validated, persisted, applied without a
restart, and restorable to the environment values.
"""

from __future__ import annotations

import json

import pytest
from fastapi.testclient import TestClient

from relay import admin_page, ratelimit, runtime
from relay.config import get_settings, reload_settings
from relay.main import app

ADMIN = {"X-Admin-Token": "test-admin-token"}
JSON_HEADERS = {**ADMIN, "Content-Type": "application/json"}


@pytest.fixture(autouse=True)
def _isolated_runtime():
    """No test may inherit a limit another test saved."""
    settings = get_settings()
    settings.runtime_config_path.unlink(missing_ok=True)
    runtime.reset(settings)
    ratelimit.admin_auth.reset()
    yield
    settings = get_settings()
    settings.runtime_config_path.unlink(missing_ok=True)
    runtime.reset(settings)
    ratelimit.admin_auth.reset()


# ------------------------------------------------------------------ recommendation


def test_recommendation_follows_cores_and_memory(monkeypatch):
    monkeypatch.setattr(runtime, "capacity", lambda: (2, 512))
    small = runtime.recommend(get_settings())
    assert small["max_concurrent_sessions"] == 8
    # One device speaks one turn at a time at this size.
    assert small["max_sessions_per_device"] == 1

    monkeypatch.setattr(runtime, "capacity", lambda: (16, 4096))
    large = runtime.recommend(get_settings())
    assert large["max_concurrent_sessions"] == 64
    assert large["max_ws_connections"] >= large["max_concurrent_sessions"]
    assert large["tts_max_concurrent"] == 8


def test_recommendation_respects_the_account_quota(monkeypatch):
    settings = get_settings()
    monkeypatch.setattr(runtime, "capacity", lambda: (16, 4096))
    original = settings.asr_account_concurrency
    settings.asr_account_concurrency = 4
    try:
        # Cores alone would allow 64; the ASR quota is the real ceiling.
        assert runtime.recommend(settings)["max_concurrent_sessions"] == 4
    finally:
        settings.asr_account_concurrency = original


def test_recommendation_is_bounded_by_available_memory(monkeypatch):
    monkeypatch.setattr(runtime, "capacity", lambda: (16, 48))
    offered = runtime.recommend(get_settings())
    # 48 MB / 8 MB per accepted session, even with cores to spare.
    assert offered["max_concurrent_sessions"] == 6


# --------------------------------------------------------------------- apply


def test_update_applies_live_and_survives_a_reload():
    settings = get_settings()
    runtime.apply(settings)
    baseline = settings.max_concurrent_sessions

    runtime.update(settings, {"max_concurrent_sessions": 12})
    assert settings.max_concurrent_sessions == 12
    saved = json.loads(settings.runtime_config_path.read_text(encoding="utf-8"))
    assert saved["limits"] == {"max_concurrent_sessions": 12}

    # A restart re-reads the environment and then layers the file on top.
    restarted = reload_settings()
    runtime.apply(restarted)
    assert restarted.max_concurrent_sessions == 12

    runtime.reset(restarted)
    assert restarted.max_concurrent_sessions == baseline
    assert not restarted.runtime_config_path.exists()


def test_a_bad_value_is_refused_and_nothing_is_applied():
    settings = get_settings()
    runtime.update(settings, {"max_concurrent_sessions": 6})

    with pytest.raises(ValueError, match="between 10 and 3600"):
        runtime.update(settings, {"max_concurrent_sessions": 7, "session_idle_timeout_seconds": 5})
    # All or nothing: the valid half of that request was not applied either.
    assert settings.max_concurrent_sessions == 6

    with pytest.raises(ValueError, match="must be an integer"):
        runtime.update(settings, {"tts_max_concurrent": "many"})
    with pytest.raises(ValueError, match="unknown limit"):
        runtime.update(settings, {"nope": 1})


# ----------------------------------------------------------------- admin routes


def test_admin_settings_requires_the_admin_token():
    client = TestClient(app)
    assert client.get("/admin/settings").status_code == 403
    assert client.post("/admin/settings", json={"limits": {"maxWsConnections": 8}}).status_code == 403


def test_admin_settings_survive_a_round_trip():
    with TestClient(app) as client:
        before = client.get("/admin/settings", headers=ADMIN).json()
        assert set(before["limits"]) == {
            "maxConcurrentSessions",
            "maxSessionsPerDevice",
            "maxWsConnections",
            "idleTimeoutSeconds",
            "ttsMaxConcurrent",
        }
        assert before["source"]["maxConcurrentSessions"] == "environment"

        saved = client.post(
            "/admin/settings",
            headers=JSON_HEADERS,
            json={"limits": {"maxConcurrentSessions": 6, "ttsMaxConcurrent": 2}},
        )
        assert saved.status_code == 200
        assert saved.json()["source"]["maxConcurrentSessions"] == "runtime"
        assert saved.json()["limits"]["maxConcurrentSessions"] == 6

        after = client.get("/admin/settings", headers=ADMIN).json()
        assert after["limits"]["ttsMaxConcurrent"] == 2

        refused = client.post(
            "/admin/settings", headers=JSON_HEADERS, json={"limits": {"maxWsConnections": 0}}
        )
        assert refused.status_code == 400
        assert "between 1 and 1024" in refused.json()["message"]

        restored = client.post("/admin/settings", headers=JSON_HEADERS, json={"reset": True})
        assert restored.json()["source"]["maxConcurrentSessions"] == "environment"
        assert restored.json()["action"] == "reset"


def test_admin_auto_adapts_to_the_host(monkeypatch):
    monkeypatch.setattr(runtime, "capacity", lambda: (4, 2048))
    with TestClient(app) as client:
        body = client.post("/admin/settings", headers=JSON_HEADERS, json={"auto": True}).json()
        assert body["action"] == "auto"
        assert body["limits"]["maxConcurrentSessions"] == 16
        assert body["source"]["maxConcurrentSessions"] == "runtime"


# -------------------------------------------------------------------- security


def test_admin_page_is_unframeable_and_uncacheable(monkeypatch):
    monkeypatch.setattr(admin_page, "_is_loopback", lambda request: True)
    page = TestClient(app).get("/admin")
    assert page.status_code == 200
    assert page.headers["cache-control"] == "no-store"
    assert page.headers["x-frame-options"] == "DENY"
    assert page.headers["referrer-policy"] == "no-referrer"
    # The admin token is removed from the address bar once the page has it.
    assert 'history.replaceState({}, "", "/admin")' in page.text


def test_a_proxied_request_is_not_the_host_operator(monkeypatch):
    # TestClient's peer is not loopback; pin the host case explicitly.
    monkeypatch.setattr(admin_page, "LOOPBACK_HOSTS", {"testclient"})
    client = TestClient(app)
    # Direct from the host: no token.
    assert client.get("/admin/status").status_code == 200
    # Through nginx: the relay trusts X-Real-IP and nginx overwrites it, so
    # this is a remote caller and needs the token.
    assert client.get("/admin/status", headers={"X-Real-IP": "203.0.113.9"}).status_code == 403
    assert (
        client.get(
            "/admin/status",
            headers={"X-Real-IP": "203.0.113.9", "X-Admin-Token": "test-admin-token"},
        ).status_code
        == 200
    )


def test_a_client_cannot_claim_to_be_loopback(monkeypatch):
    monkeypatch.setattr(admin_page, "LOOPBACK_HOSTS", {"testclient"})
    client = TestClient(app)
    for headers in (
        # A proxy that appends keeps the claimed loopback leftmost and the
        # real peer last: the last entry is what the relay reads.
        {"X-Forwarded-For": "127.0.0.1, 203.0.113.9"},
        # An unparseable claim is remote, never "no header".
        {"X-Real-IP": "127.0.0.1, 203.0.113.9"},
    ):
        assert client.get("/admin/status", headers=headers).status_code == 403


def test_a_proxied_address_is_throttled_on_its_own():
    client = TestClient(app)
    for _ in range(ratelimit.admin_auth.max_failures):
        client.get("/admin/status", headers={"X-Real-IP": "203.0.113.9", "X-Admin-Token": "wrong"})
    assert (
        client.get(
            "/admin/status",
            headers={"X-Real-IP": "203.0.113.9", "X-Admin-Token": "test-admin-token"},
        ).status_code
        == 403
    )
    # Another client address is untouched by that lockout.
    assert (
        client.get(
            "/admin/status",
            headers={"X-Real-IP": "198.51.100.7", "X-Admin-Token": "test-admin-token"},
        ).status_code
        == 200
    )


def test_a_basic_auth_site_can_mark_the_request(monkeypatch):
    # The 8443 site (TLS + basic auth) proxies /admin and sets the marker;
    # its operator keeps working without pasting the token a second time.
    monkeypatch.setattr(admin_page, "LOOPBACK_HOSTS", {"testclient"})
    client = TestClient(app)
    assert (
        client.get(
            "/admin/status",
            headers={"X-Real-IP": "203.0.113.9", "X-Admin-Proxy": "1"},
        ).status_code
        == 200
    )


def test_the_marker_is_ignored_from_a_non_loopback_peer():
    # TestClient's peer is not loopback: the marker alone proves nothing, so
    # it cannot be used to bypass the token from the public port.
    client = TestClient(app)
    assert (
        client.get(
            "/admin/status",
            headers={"X-Real-IP": "203.0.113.9", "X-Admin-Proxy": "1"},
        ).status_code
        == 403
    )


def test_repeated_wrong_admin_tokens_lock_the_address_out():
    client = TestClient(app)
    for _ in range(ratelimit.admin_auth.max_failures):
        assert client.get("/admin/status", headers={"X-Admin-Token": "wrong"}).status_code == 403
    # The correct token is refused too while the address is locked out: a
    # guess that eventually lands must not be rewarded.
    assert client.get("/admin/status", headers=ADMIN).status_code == 403
