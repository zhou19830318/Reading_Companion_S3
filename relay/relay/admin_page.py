"""Loopback-only setup page shared by the Linux and Windows deployments.

The page answers the one question a first-time installer has: what do I paste
into the reader's Settings -> Voice Relay card? It is reachable only from the
host itself (127.0.0.1 / ::1) so the device token never leaks to the LAN by
default. On a headless Ubuntu box use an SSH tunnel:

    ssh -L 8000:127.0.0.1:8000 user@server
    open http://127.0.0.1:8000/admin

When RELAY_ADMIN_TOKEN is set the page also accepts
`?token=<admin-token>` / `X-Admin-Token:` so an operator who knows the admin
secret can read it remotely. Both shipped nginx sites expose /admin behind
that token with a request-rate limit (limit_req); a proxied request is not the
host operator, see _client_address below.

Capacity is managed here too: /admin/settings reads and writes the runtime
limits (session and socket ceilings, idle timeout, TTS concurrency) and offers
values computed from the host's cores and free memory. Saving applies
immediately — no restart, no release swap.

The admin secret is throttled per client address (ratelimit.py): it is a
long-lived token that can arrive in a URL, so it must not be guessable at
network speed. Responses are no-store and unframeable for the same reason.
"""

from __future__ import annotations

import ipaddress
import logging
import os
import platform
import socket
import time

from fastapi import BackgroundTasks, FastAPI, Request, Response
from fastapi.responses import HTMLResponse, JSONResponse
from starlette.datastructures import UploadFile as StarletteUploadFile

from . import SERVICE_NAME, __version__, admin_ui, library_api, metrics, ratelimit, runtime, tts
from .auth import constant_time_eq
from .config import Settings, get_settings
from .providers import pool

log = logging.getLogger("relay.admin")

LOOPBACK_HOSTS = {"127.0.0.1", "::1", "::ffff:127.0.0.1"}
DEFAULT_DEVICE_ID = "reading-companion-001"
# Sample text for the admin page's 试听 buttons: long enough to hear the prosody.
PREVIEW_TEXT_ZH = "这是一段试听：音色、语速、音量和音调都按当前设置朗读。"
PREVIEW_TEXT_EN = "This is a preview: voice, rate, volume and pitch follow the current settings."
# The page shows a device token, so no browser or proxy may keep a copy. A
# referrer is suppressed because the admin token can arrive in the URL, and
# framing is refused so the token cannot be clicked through on another site.
SECURITY_HEADERS = {
    "Cache-Control": "no-store",
    "Referrer-Policy": "no-referrer",
    "X-Content-Type-Options": "nosniff",
    "X-Frame-Options": "DENY",
}


def _client_address(request: Request) -> tuple[str, bool]:
    """(client address, is_loopback) with the proxy chain taken into account.

    uvicorn binds 127.0.0.1 and nginx is the only way in from outside, so a
    request that arrives on loopback *with* a forwarding header came through
    the proxy and is not the host operator. Trusting the peer address alone
    would turn every proxied request into a loopback request and skip the token
    check entirely. The nginx locations set X-Real-IP / X-Forwarded-For with
    plain proxy_set_header (not $proxy_add_x_forwarded_for), so nginx overwrites
    whatever the client sent: a client cannot claim to be 127.0.0.1.

    A direct request (SSH tunnel, local curl) carries neither header and is
    still the host operator.
    """
    forwarded = (request.headers.get("x-real-ip") or "").strip()
    if not forwarded:
        # The shipped sites overwrite X-Forwarded-For with $remote_addr (one
        # entry). A deployment that appends ($proxy_add_x_forwarded_for) puts
        # the real peer last and leaves the client's own claim leftmost, so
        # the last entry is the one a client cannot choose.
        forwarded = (request.headers.get("x-forwarded-for") or "").split(",")[-1].strip()
    if forwarded:
        try:
            address = str(ipaddress.ip_address(forwarded))
        except ValueError:
            # A malformed header must not be read as "no header": an
            # unparseable claimed address is treated as remote.
            return forwarded[:64], False
        return address, ipaddress.ip_address(address).is_loopback
    client = request.client
    peer = client.host if client is not None else ""
    return peer, peer in LOOPBACK_HOSTS


def _is_loopback(request: Request) -> bool:
    return _client_address(request)[1]


def _client_key(request: Request) -> str:
    return _client_address(request)[0] or "unknown"


def _proxy_authenticated(request: Request) -> bool:
    """nginx already required HTTP basic auth for this request.

    The 8443 site (TLS + basic auth) proxies /admin to the loopback port and
    marks the request; the relay cannot verify a password itself. The marker
    is honoured only from the loopback peer, and every token-gated location
    overwrites the header with an empty value, so a client on the public port
    cannot smuggle it in.
    """
    if (request.headers.get("x-admin-proxy") or "").strip() != "1":
        return False
    client = request.client
    return client is not None and client.host in LOOPBACK_HOSTS


def _authorized(request: Request, settings: Settings) -> bool:
    """Loopback, or a valid admin token from an address that is not locked out.

    A blocked address answers 403 even with the correct token: letting the right
    guess through after the lockout would defeat the only purpose the limit has.
    """
    key = _client_key(request)
    if ratelimit.admin_auth.blocked(key):
        metrics.admin_auth_failures_total.labels(reason="blocked").inc()
        return False
    if _proxy_authenticated(request):
        ratelimit.admin_auth.clear(key)
        return True
    if _is_loopback(request):
        ratelimit.admin_auth.clear(key)
        return True
    token = settings.relay_admin_token
    if not token:
        return False
    supplied = request.headers.get("x-admin-token") or request.query_params.get("token") or ""
    if supplied and constant_time_eq(supplied, token):
        ratelimit.admin_auth.clear(key)
        return True
    metrics.admin_auth_failures_total.labels(reason="mismatch" if supplied else "missing").inc()
    ratelimit.admin_auth.fail(key)
    return False


def _lan_ips() -> list[str]:
    """Best-effort LAN addresses. The UDP probe sends no packets; it only asks
    the routing table which local address the default route would use, which
    works on both Linux and Windows."""
    found: list[str] = []
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.connect(("8.8.8.8", 80))
            found.append(probe.getsockname()[0])
    except OSError:
        pass
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            found.append(info[4][0])
    except OSError:
        pass
    unique: list[str] = []
    for ip in found:
        if ip in unique:
            continue
        try:
            addr = ipaddress.ip_address(ip)
        except ValueError:
            continue
        # Loopback and APIPA (169.254.x.x) never reach a reader.
        if addr.is_loopback or addr.is_link_local:
            continue
        unique.append(ip)
    return unique


def device_credentials(settings: Settings) -> tuple[str, str]:
    """(deviceId, token) a reader should use.

    A shared RELAY_DEVICE_TOKEN wins; otherwise the first entry of the
    per-device map is shown. ALLOWED_DEVICE_IDS may narrow the id list, in
    which case the first allowed id is paired with the shared token.
    """
    allowed = [item.strip() for item in settings.allowed_device_ids.split(",") if item.strip()]
    token = settings.relay_device_token.strip()
    if token:
        return (allowed[0] if allowed else DEFAULT_DEVICE_ID), token
    for pair in settings.relay_device_tokens.split(","):
        if ":" not in pair:
            continue
        device_id, _, per_device_token = pair.partition(":")
        device_id = device_id.strip()
        per_device_token = per_device_token.strip()
        if device_id and per_device_token:
            return device_id, per_device_token
    return (allowed[0] if allowed else DEFAULT_DEVICE_ID), ""


def _status(settings: Settings, devices: list[dict] | None = None) -> dict:
    report = settings.ready_report()
    ready = report["asr"] == "configured" and report["llm"] == "configured"
    device_id, token = device_credentials(settings)
    lan_ips = _lan_ips()
    relay_url = settings.relay_public_url.strip()
    # Once /admin/devices has rows the registry is authoritative; show the
    # first managed device rather than the now-unused environment fallback.
    if devices:
        first = devices[0]
        device_id = first.get("deviceId") or device_id
        token = first.get("deviceToken") or ""
        relay_url = first.get("relayUrl") or relay_url
    if not relay_url:
        host = lan_ips[0] if lan_ips else "<this-host-ip>"
        relay_url = f"ws://{host}:{settings.relay_port}/api/v1/voice/stream"
    return {
        "service": SERVICE_NAME,
        "version": settings.relay_version,
        "relayVersion": __version__,
        "env": settings.relay_env,
        "ready": ready,
        "status": report,
        "bind": settings.relay_bind,
        "port": settings.relay_port,
        "lanIps": lan_ips,
        "relayUrl": relay_url,
        "deviceId": device_id,
        "deviceToken": token,
        "limits": {
            "maxSessions": settings.max_concurrent_sessions,
            "maxSessionsPerDevice": settings.max_sessions_per_device,
            "maxConnections": settings.max_ws_connections,
            "idleTimeoutSeconds": settings.session_idle_timeout_seconds,
        },
    }


ADMIN_HTML = admin_ui.PAGE



def register_admin_routes(app: FastAPI) -> None:
    @app.get("/admin", response_class=HTMLResponse)
    async def admin_page(request: Request):  # noqa: ANN202 - FastAPI route
        settings = get_settings()
        if not _authorized(request, settings):
            return HTMLResponse(
                "<h1>403</h1><p>This page is only available from the relay host "
                "(127.0.0.1). Use an SSH tunnel or set RELAY_ADMIN_TOKEN.</p>",
                status_code=403,
            )
        return HTMLResponse(ADMIN_HTML, headers=SECURITY_HEADERS)

    @app.get("/admin/status")
    async def admin_status(request: Request):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"error": "forbidden"})
        store = getattr(request.app.state, "devices", None)
        devices = store.list() if store is not None else []
        started = getattr(request.app.state, "started_monotonic", None)
        # The payload carries a device token: no proxy or browser may keep it.
        return JSONResponse(
            content={
                **_status(settings, devices),
                "uptimeSeconds": int(time.monotonic() - started) if started else None,
                "pid": os.getpid(),
                "python": platform.python_version(),
                "platform": platform.platform(),
            },
            headers=SECURITY_HEADERS,
        )

    @app.get("/admin/metrics")
    async def admin_metrics(request: Request):
        """Counters and latencies for the page's telemetry section."""
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        started = getattr(request.app.state, "started_monotonic", None)
        return JSONResponse(
            content={
                "ok": True,
                "samples": metrics.snapshot(),
                "cache": tts.cache_stats(settings),
                "uptimeSeconds": int(time.monotonic() - started) if started else None,
            },
            headers=SECURITY_HEADERS,
        )

    @app.get("/admin/tts/preview")
    async def admin_tts_preview(request: Request):
        """One MP3 of the page's unsaved voice and prosody, for 试听.

        Nothing is written to runtime.json: the operator hears the pending
        values before deciding to save them.
        """
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        query = request.query_params
        try:
            voice = runtime.check_tts_value("voice", query.get("voice"))
            rate = runtime.check_tts_value("percent", query.get("rate") or "+0%")
            volume = runtime.check_tts_value("percent", query.get("volume") or "+0%")
            pitch = runtime.check_tts_value("pitch", query.get("pitch") or "+0Hz")
        except ValueError as exc:
            return JSONResponse(
                status_code=400,
                content={"ok": False, "error": "invalid_voice", "message": str(exc)},
            )
        lang = str(query.get("lang") or "").lower()
        text = PREVIEW_TEXT_EN if lang.startswith("en") else PREVIEW_TEXT_ZH
        try:
            mp3 = await tts.preview_mp3(
                text, voice, rate=rate, volume=volume, pitch=pitch
            )
        except tts.TtsError as exc:
            return JSONResponse(
                status_code=exc.status, content={"ok": False, "error": exc.code}
            )
        return Response(content=mp3, media_type="audio/mpeg", headers=SECURITY_HEADERS)

    def _capacity(request: Request) -> dict:
        state = request.app.state
        active = sum(1 for session in getattr(state, "sessions", ()) if not session.finished)
        return {
            "active_sessions": active,
            "ws_connections": getattr(state, "ws_connections", 0),
            "tts_active": getattr(state, "tts_active", 0),
        }

    @app.get("/admin/settings")
    async def admin_settings(request: Request):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        return JSONResponse(
            content={
                "ok": True,
                **runtime.describe(settings, **_capacity(request)),
                "cache": tts.cache_stats(settings),
            },
            headers=SECURITY_HEADERS,
        )

    @app.post("/admin/settings")
    async def admin_settings_save(request: Request):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        try:
            payload = await request.json()
        except Exception:  # noqa: BLE001 - malformed admin body
            return JSONResponse(status_code=400, content={"ok": False, "error": "invalid_json"})
        if not isinstance(payload, dict):
            return JSONResponse(status_code=400, content={"ok": False, "error": "invalid_json"})
        try:
            if payload.get("cacheClear"):
                # Decoded TTS audio is a cache, never state: dropping it only
                # costs a re-synthesis on the next page.
                tts.cache_clear()
                applied = {}
                action = ""
            elif isinstance(payload.get("tts"), dict):
                # Voice and prosody: same all-or-nothing write as the limits,
                # in the same runtime.json.
                runtime.update_tts(settings, payload["tts"])
                applied = {}
                action = ""
            elif payload.get("auto"):
                applied = runtime.update(settings, runtime.recommend(settings))
                action = "auto"
            elif payload.get("reset"):
                applied = runtime.reset(settings)
                action = "reset"
            else:
                limits = payload.get("limits") or {}
                if not isinstance(limits, dict):
                    raise ValueError("limits must be an object")
                applied = runtime.update(settings, runtime.from_labels(limits))
                action = "manual"
        except ValueError as exc:
            return JSONResponse(
                status_code=400,
                content={"ok": False, "error": "invalid_limits", "message": str(exc)},
            )
        if action:
            metrics.runtime_limit_changes_total.labels(action=action).inc()
        # The upstream pool is sized from the session limit: rebuild it so a
        # raised limit is not capped by the old, smaller pool.
        await pool.reset()
        log.info(
            "runtime limits updated",
            extra={"action": action, "limits": {name: value for name, value in applied.items()}},
        )
        return JSONResponse(
            content={
                "ok": True,
                "action": action,
                "applied": applied,
                **runtime.describe(settings, **_capacity(request)),
                "cache": tts.cache_stats(settings),
            },
            headers=SECURITY_HEADERS,
        )

    def _devices_store(request: Request):
        store = getattr(request.app.state, "devices", None)
        if store is None:
            return None, JSONResponse(status_code=503, content={"ok": False, "error": "devices_unavailable"})
        return store, None

    def _device_id_param(request: Request) -> str:
        return request.query_params.get("deviceId", "").strip()

    @app.get("/admin/devices")
    async def admin_devices(request: Request):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        store, error = _devices_store(request)
        if error is not None:
            return error
        return JSONResponse(content={"ok": True, "devices": store.list()})

    @app.post("/admin/devices")
    async def admin_devices_save(request: Request):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        store, error = _devices_store(request)
        if error is not None:
            return error
        try:
            payload = await request.json()
        except Exception:  # noqa: BLE001 - malformed admin form body
            return JSONResponse(status_code=400, content={"ok": False, "error": "invalid_json"})
        if not isinstance(payload, dict):
            return JSONResponse(status_code=400, content={"ok": False, "error": "invalid_json"})
        try:
            device = store.upsert(
                payload.get("deviceId", ""),
                name=payload.get("name") if "name" in payload else None,
                relay_url=payload.get("relayUrl") if "relayUrl" in payload else None,
                token=payload.get("deviceToken") or None,
            )
        except ValueError as exc:
            return JSONResponse(status_code=400, content={"ok": False, "error": "invalid_device", "message": str(exc)})
        return JSONResponse(content={"ok": True, "device": device})

    @app.delete("/admin/devices")
    async def admin_devices_delete(request: Request):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        store, error = _devices_store(request)
        if error is not None:
            return error
        device_id = _device_id_param(request)
        if not device_id:
            return JSONResponse(status_code=400, content={"ok": False, "error": "device_id_required"})
        deleted = store.delete(device_id)
        return JSONResponse(content={"ok": True, "deleted": deleted, "deviceId": device_id})

    # ------------------------------------------------------------------
    # Reading library workbench (admin token, not device token). The device
    # API stays under /api/v1/books; these routes only serve the local page.
    # ------------------------------------------------------------------

    def _library(request: Request):
        store = getattr(request.app.state, "library", None)
        if store is None:
            return None, JSONResponse(status_code=503, content={"ok": False, "error": "library_unavailable"})
        return store, None

    @app.get("/admin/library")
    async def admin_library(request: Request):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        store, error = _library(request)
        if error is not None:
            return error
        return JSONResponse(
            content={
                "ok": True,
                "books": store.list_books(limit=200),
                "annotations": store.list_annotations(limit=100),
            }
        )

    @app.post("/admin/library/upload")
    async def admin_library_upload(request: Request, background_tasks: BackgroundTasks):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        store, error = _library(request)
        if error is not None:
            return error
        try:
            form = await request.form()
        except Exception:  # noqa: BLE001 - malformed admin form body
            return JSONResponse(status_code=400, content={"ok": False, "error": "invalid_multipart"})
        upload = form.get("file")
        if not isinstance(upload, StarletteUploadFile):
            return JSONResponse(
                status_code=400, content={"ok": False, "error": "file_required", "message": "请选择 EPUB 或 TXT 文件"}
            )
        try:
            book, duplicate, path = await library_api.store_upload(
                store,
                upload,
                title=str(form.get("title") or ""),
                author=str(form.get("author") or ""),
                max_bytes=settings.max_book_bytes,
            )
        except library_api.UploadError as exc:
            return JSONResponse(
                status_code=exc.status, content={"ok": False, "error": exc.code, "message": exc.message}
            )
        if duplicate:
            return JSONResponse(content={"ok": True, "duplicate": True, "book": book})
        assert path is not None
        await library_api.start_ingest(
            store,
            book["book_id"],
            path,
            sync=settings.book_ingest_sync,
            background_tasks=background_tasks,
        )
        return JSONResponse(
            status_code=201,
            content={"ok": True, "duplicate": False, "book": store.get_book(book["book_id"]) or book},
        )

    @app.delete("/admin/library/books")
    async def admin_library_delete(request: Request):
        settings = get_settings()
        if not _authorized(request, settings):
            return JSONResponse(status_code=403, content={"ok": False, "error": "forbidden"})
        store, error = _library(request)
        if error is not None:
            return error
        book_id = request.query_params.get("bookId", "").strip()
        if not book_id:
            return JSONResponse(status_code=400, content={"ok": False, "error": "book_id_required"})
        deleted = store.delete_book(book_id)
        return JSONResponse(content={"ok": True, "deleted": deleted, "bookId": book_id})

