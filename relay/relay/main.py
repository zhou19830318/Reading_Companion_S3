"""Voice Relay HTTP/WebSocket application.

Routes (docs section 17.5):
  GET  /healthz                 liveness probe, no auth, no upstream checks
  GET  /readyz                  config readiness, no auth
  GET  /admin                   setup page, host-only (loopback) + admin token
  GET  /admin/status            JSON backing the setup page
  GET  /api/v1/device/config    device capabilities, device token
  WSS  /api/v1/voice/stream     the device's realtime channel
  POST /api/v1/chat             admin or device token: text answer (SSE or JSON)
  POST /api/v1/image            admin or device token: 1-bit panel image card
  GET  /api/v1/learning/words   device token: word book listing
  POST /api/v1/learning/words   device token: word book batch add
  POST /api/v1/learning/review  device token: review event (idempotent)
  POST /api/v1/pomodoro/sessions device token: completed focus sessions (idempotent)
  GET  /api/v1/pomodoro/stats   device token: daily focus aggregates
  GET  /api/v1/markets/         device token: market snapshot
  GET  /api/v1/weather          device token: IP-located forecast for the calendar page
  WSS  /api/v1/tts              device token: edge-tts text in, 16 kHz PCM frames out
  POST /api/v1/pigeon/*         device token: Pigeon messaging data plane
  GET  /metrics                 prometheus, internal exposure only
"""

from __future__ import annotations

import asyncio
import logging
import time
from collections import deque
from contextlib import asynccontextmanager

import orjson
from fastapi import BackgroundTasks, FastAPI, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import JSONResponse, Response, StreamingResponse
from starlette.datastructures import UploadFile as StarletteUploadFile
from prometheus_client import CONTENT_TYPE_LATEST, generate_latest
from pydantic import BaseModel, Field

from . import SERVICE_NAME, __version__
from . import (
    admin_page,
    control_protocol,
    device_store,
    dict_source,
    learning_store,
    library_api,
    library_store,
    markets,
    metrics,
    pigeon_store,
    pomodoro_store,
    protocol,
    reader_query,
    retrieval,
    runtime,
    summary,
    t2i,
    tool_registry,
    tts,
    twin_service,
    intent_router,
    twin_store,
    weather,
)
from .auth import check_admin, check_device
from .config import Settings, get_settings
from .control_protocol import ControlProtocolError
from .logging_setup import setup_logging
from .protocol import ErrorCode, ProtocolError, parse_device_event
from .providers import contract_report, make_llm_provider, pool
from .providers.base import ProviderError
from .session import VoiceSession
from .twin_service import TwinError

log = logging.getLogger("relay.main")

WS_CLOSE_UNAUTHORIZED = 4401
WS_CLOSE_FORBIDDEN = 4403
WS_CLOSE_PROTOCOL = 4400

OUTBOUND_QUEUE_MAX = 512
AUTH_GRACE_MESSAGES = 8  # event frames accepted before session.start
# A proxy (nginx, Caddy, Cloudflare) buffers a response until it is complete
# unless told otherwise, which would hold every llm.delta until the answer is
# finished — the exact opposite of what /api/v1/chat streams for.
SSE_HEADERS = {"Cache-Control": "no-store", "X-Accel-Buffering": "no"}


@asynccontextmanager
async def lifespan(app: FastAPI):
    settings = get_settings()
    setup_logging(settings.relay_log_level)
    # Capacity overrides saved by /admin sit on top of the environment; they
    # are applied before the stores open so no request ever sees the defaults.
    overrides = runtime.apply(settings)
    log.info(
        "voice relay starting",
        extra={
            "service": SERVICE_NAME,
            "version": settings.relay_version,
            "env": settings.relay_env,
            "asr_provider": settings.asr_provider,
            "llm_provider": settings.llm_provider,
            "contracts": contract_report(settings),
            "limits": runtime.describe_limits(settings),
            "capacity": runtime.capacity(),
            "runtimeOverrides": sorted(overrides),
            "ttsCacheMb": settings.tts_cache_mb,
        },
    )
    app.state.sessions = set()
    app.state.ws_connections = 0
    app.state.started_monotonic = time.monotonic()
    # Vocabulary learning: one SQLite connection for the process (schema is
    # created idempotently; the directory must exist before the unit's
    # sandboxed write happens, which LearningStore handles).
    learning = learning_store.LearningStore(settings.learning_db_path)
    learning.open()
    app.state.learning = learning
    log.info("learning store ready", extra={"db": str(learning.db_path)})
    # Pomodoro focus sessions: same one-connection-per-process pattern.
    pomodoro = pomodoro_store.PomodoroStore(settings.pomodoro_db_path)
    pomodoro.open()
    app.state.pomodoro = pomodoro
    log.info("pomodoro store ready", extra={"db": str(pomodoro.db_path)})
    # Pigeon: durable store-and-forward plus ephemeral presence. Presence is
    # intentionally in-process (single worker); a restart just clears the
    # online list until the next heartbeat.
    pigeon = pigeon_store.PigeonStore(
        settings.pigeon_db_path,
        ttl_days=settings.pigeon_message_ttl_days,
        max_per_recipient=settings.pigeon_max_messages_per_recipient,
    )
    pigeon.open()
    app.state.pigeon = pigeon
    app.state.pigeon_presence = pigeon_store.PigeonPresence(settings.pigeon_presence_ttl_seconds)
    app.state.pigeon_rate = {}
    log.info("pigeon store ready", extra={"db": str(pigeon.db_path)})
    # Server-managed device registry. Environment tokens remain the fallback
    # for an unmanaged deployment; once devices.json has entries it is
    # authoritative for device URL/token.
    app.state.devices = device_store.make_store(settings)
    log.info(
        "device registry ready",
        extra={"path": str(app.state.devices.path), "devices": len(app.state.devices.ids())},
    )
    # AI-native reading library: books, passages, annotations and sync.
    library = library_store.LibraryStore(settings.library_db_path, settings.library_books_dir)
    library.open()
    app.state.library = library
    log.info("library store ready", extra={"db": str(library.db_path)})
    # Digital twin: durable device-state projection, command journal and audit.
    twin = twin_store.TwinStore(settings.twin_db_path, stale_seconds=settings.twin_stale_seconds)
    twin.open()
    app.state.twin_store = twin
    app.state.twin_service = twin_service.TwinService(
        settings,
        twin,
        intent_router=intent_router.LlmIntentRouter(settings, provider_factory=lambda: make_llm_provider(settings)),
    )
    log.info("twin store ready", extra={"db": str(twin.db_path)})
    app.state.markets = markets.MarketStore(settings)
    app.state.weather = weather.WeatherStore(settings)
    app.state.retrieval = retrieval.RetrievalService(settings, weather_store=app.state.weather)
    app.state.tts_active = 0
    log.info(
        "calendar services ready",
        extra={
            "weather": "pinned" if settings.weather_pin else "ip",
            "tts": settings.ready_report()["tts"],
            "tts_voice_zh": settings.tts_voice_zh,
            "tts_voice_en": settings.tts_voice_en,
        },
    )
    yield
    # Graceful shutdown: stop accepting, cancel upstream work in bounded time.
    sessions: set[VoiceSession] = app.state.sessions
    if sessions:
        log.info("cancelling sessions at shutdown", extra={"count": len(sessions)})
        await asyncio.gather(*(s.abort("server_shutdown") for s in list(sessions)), return_exceptions=True)
    await app.state.twin_service.shutdown()
    twin.close()
    library.close()
    pigeon.close()
    pomodoro.close()
    learning.close()
    # The upstream HTTP pool is process-wide: closing it here releases the
    # keep-alive sockets before the loop stops.
    await pool.close()


app = FastAPI(title="Reading Companion Voice Relay", version=__version__, lifespan=lifespan)
admin_page.register_admin_routes(app)


# --------------------------------------------------------------------------
# health / config
# --------------------------------------------------------------------------


@app.get("/healthz")
async def healthz():
    settings = get_settings()
    return {"status": "ok", "service": SERVICE_NAME, "version": settings.relay_version}


@app.get("/readyz")
async def readyz():
    settings = get_settings()
    report = settings.ready_report()
    ready = report["asr"] == "configured" and report["llm"] == "configured"
    return JSONResponse(status_code=200 if ready else 503, content={"status": "ready" if ready else "degraded", **report})


@app.get("/api/v1/device/config")
async def device_config(request: Request):
    settings = get_settings()
    try:
        device_id = check_device(
            settings,
            request.headers.get("authorization"),
            request.headers.get("x-device-id"),
            request.app.state.devices,
        )
    except ProtocolError as exc:
        return JSONResponse(status_code=401 if exc.code == ErrorCode.UNAUTHORIZED else 403, content={"error": exc.code.value})
    device = request.app.state.devices.config_for(device_id) or {}
    relay_url = device.get("relayUrl") or settings.relay_public_url.strip()
    return {
        "protocolVersion": protocol.PROTOCOL_VERSION,
        "audio": {
            "sampleRate": protocol.AUDIO_SAMPLE_RATE,
            "channels": protocol.AUDIO_CHANNELS,
            "format": protocol.AUDIO_FORMAT,
            "frameMs": protocol.AUDIO_FRAME_MS,
        },
        "limits": {
            "maxAudioSeconds": settings.max_audio_seconds,
            "maxReplyChars": settings.max_reply_chars,
        },
        "relay": {
            # Empty fields mean "keep the value already in the reader's NVS".
            # The token is returned so a server-side rotation can be picked up
            # by the same authenticated config pull.
            "url": relay_url,
            "deviceId": device_id,
            "token": device.get("token", ""),
        },
        "features": {
            "partialAsr": settings.asr_provider == "mock" or True,
            "streamingLlm": True,
            "legacyFallback": True,
            "textToImage": settings.t2i_provider == "mock" or bool(settings.dashscope_api_key),
            # Vocabulary learning: the store is opened in the lifespan (boot
            # fails without it), so reaching this endpoint means learning is
            # available. Firmware gates its learning menu on this key.
            "learning": True,
            # Pomodoro focus timer: same lifespan-store reasoning as learning.
            # Firmware gates its focus-timer menu on this key.
            "pomodoro": True,
            # Pigeon device-to-device messages (store-and-forward + presence).
            "pigeon": True,
            "markets": True,
            # Calendar page: weather is always served (it is one outbound HTTP
            # call); TTS is gated on its optional dependencies being installed.
            "weather": True,
            "tts": settings.tts_enabled and tts.available(),
            # AI-native reading: book ingest + citation-grounded query + sync.
            "readerQuery": True,
            "bookSync": True,
            "knowledgeCards": False,
            # Digital twin / v2 control channel: device state projection and
            # allowlisted reading commands over /api/v1/twin/stream.
            "digitalTwin": True,
        },
    }


def _device_or_error(request: Request) -> tuple[str | None, JSONResponse | None]:
    settings = get_settings()
    try:
        device_id = check_device(
            settings,
            request.headers.get("authorization"),
            request.headers.get("x-device-id"),
            request.app.state.devices,
        )
    except ProtocolError as exc:
        code = 401 if exc.code == ErrorCode.UNAUTHORIZED else 403
        return None, JSONResponse(status_code=code, content={"ok": False, "error": exc.code.value})
    return device_id, None


@app.get("/api/v1/markets/board")
async def market_board(request: Request, group: str = "cn"):
    _, error = _device_or_error(request)
    if error is not None:
        return error
    try:
        return JSONResponse(content=await request.app.state.markets.board(group),
                            headers={"Cache-Control": "no-store"})
    except markets.MarketError as exc:
        return JSONResponse(status_code=exc.status, content={"ok": False, "error": exc.code})


@app.get("/api/v1/markets/chart")
async def market_chart(request: Request, instrument: str = "sse", period: str = "1d"):
    _, error = _device_or_error(request)
    if error is not None:
        return error
    try:
        card = await request.app.state.markets.get(instrument, period)
        return JSONResponse(content={"ok": True, "card": card}, headers={"Cache-Control": "no-store"})
    except markets.MarketError as exc:
        return JSONResponse(status_code=exc.status, content={"ok": False, "error": exc.code})


@app.get("/api/v1/markets/lookup")
async def market_lookup(request: Request, code: str = "", period: str = "1d"):
    _, error = _device_or_error(request)
    if error is not None:
        return error
    try:
        card = await request.app.state.markets.get(code, period, stock=True)
        return JSONResponse(content={"ok": True, "card": card}, headers={"Cache-Control": "no-store"})
    except markets.MarketError as exc:
        return JSONResponse(status_code=exc.status, content={"ok": False, "error": exc.code})


def _client_address(request: Request) -> str:
    # uvicorn runs without --proxy-headers, so client.host stays the nginx
    # peer; X-Forwarded-For carries the caller behind the shipped nginx site
    # and resolve_client_ip also covers a deployment without that chain.
    return weather.resolve_client_ip(
        request.headers.get("x-forwarded-for"),
        request.client.host if request.client else None,
    )


@app.get("/api/v1/weather")
async def calendar_weather(
    request: Request,
    days: int | None = None,
    city: str = "",
    query: str = "",
):
    _, error = _device_or_error(request)
    if error is not None:
        return error
    settings = get_settings()
    wanted = days if isinstance(days, int) and 1 <= days <= settings.weather_days else settings.weather_days
    address = _client_address(request)
    # An explicit city (query param or text question) is geocoded by name;
    # otherwise the caller's public address (or the pinned location) is used.
    named_city = city.strip() or weather.extract_city(query)
    try:
        if named_city:
            payload = await request.app.state.weather.get_city(named_city, wanted)
        else:
            payload = await request.app.state.weather.get(address, wanted)
    except weather.WeatherError as exc:
        metrics.weather_requests_total.labels(result=exc.code).inc()
        return JSONResponse(status_code=exc.status, content={"ok": False, "error": exc.code})
    metrics.weather_requests_total.labels(result="stale" if payload.get("stale") else "ok").inc()
    return JSONResponse(content={"ok": True, **payload}, headers={"Cache-Control": "no-store"})


@app.get("/metrics")
async def prometheus_metrics():
    metrics.observe_rss()
    return Response(generate_latest(), media_type=CONTENT_TYPE_LATEST)


# --------------------------------------------------------------------------
# text-to-speech WebSocket (edge-tts -> 16 kHz mono PCM)
# --------------------------------------------------------------------------


def _tts_request_id(event: object) -> int:
    if not isinstance(event, dict):
        return 0
    try:
        return int(event.get("id", 0) or 0)
    except (TypeError, ValueError):
        return 0


async def _tts_send_error(websocket: WebSocket, request_id: int, code: str) -> None:
    await websocket.send_text(orjson.dumps({"type": "tts.error", "id": request_id, "code": code}).decode())


@app.websocket("/api/v1/tts")
async def tts_stream(websocket: WebSocket) -> None:
    """Text in, 16 kHz mono signed-16 PCM out as binary frames.

    One connection serves any number of sequential tts.start requests, so a
    page's remaining segments do not repay the TLS dial. Stopping playback is
    the device closing the socket: the next send then fails immediately and the
    pending synthesis is cancelled, rather than the relay burning an upstream
    call for audio nobody will hear.
    """
    settings = get_settings()
    try:
        device_id = check_device(
            settings,
            websocket.headers.get("authorization"),
            websocket.headers.get("x-device-id"),
            websocket.app.state.devices,
        )
    except ProtocolError as exc:
        log.warning("tts ws auth rejected", extra={"code": exc.code.value, "detail": exc.detail})
        code = WS_CLOSE_UNAUTHORIZED if exc.code == ErrorCode.UNAUTHORIZED else WS_CLOSE_FORBIDDEN
        await websocket.close(code=code, reason=exc.code.value)
        return

    if not settings.tts_enabled or not tts.available():
        await websocket.accept()
        await websocket.close(code=WS_CLOSE_FORBIDDEN, reason="tts_unavailable")
        return

    state = websocket.app.state
    if state.tts_active >= settings.tts_max_concurrent:
        metrics.ws_rejected_total.labels(reason="tts").inc()
        await websocket.accept()
        await websocket.close(code=1013, reason=ErrorCode.SERVER_OVERLOADED.value)
        return

    await websocket.accept()
    state.tts_active += 1
    log.info("tts ws connected", extra={"deviceId": device_id, "active": state.tts_active})
    try:
        while True:
            message = await websocket.receive()
            if message.get("type") == "websocket.disconnect":
                break
            text = message.get("text")
            if text is None:
                continue  # the device sends nothing up this channel; ignore stray binary
            try:
                event = orjson.loads(text)
            except orjson.JSONDecodeError:
                await _tts_send_error(websocket, 0, "bad_request")
                continue
            if not isinstance(event, dict) or event.get("type") != "tts.start":
                await _tts_send_error(websocket, _tts_request_id(event), "bad_request")
                continue

            request_id = _tts_request_id(event)
            voice = tts.voice_for(settings, str(event.get("lang", "zh")))
            cleaned, truncated = tts.prepare(str(event.get("text", "")), settings)
            if not cleaned:
                metrics.tts_requests_total.labels(result="bad_text").inc()
                await _tts_send_error(websocket, request_id, "bad_text")
                continue

            started = time.monotonic()
            await websocket.send_text(
                orjson.dumps(
                    {
                        "type": "tts.meta",
                        "id": request_id,
                        "rate": tts.SAMPLE_RATE,
                        "ch": 1,
                        "bits": 16,
                        "voice": voice,
                        "truncated": truncated,
                    }
                ).decode()
            )
            sent = 0
            try:
                async for frame in tts.pcm_frames(cleaned, voice, settings):
                    await websocket.send_bytes(frame)
                    if sent == 0:
                        metrics.tts_first_audio_ms.observe((time.monotonic() - started) * 1000.0)
                    sent += len(frame)
            except tts.TtsError as exc:
                metrics.tts_requests_total.labels(result=exc.code).inc()
                log.warning("tts round failed", extra={"deviceId": device_id, "code": exc.code})
                await _tts_send_error(websocket, request_id, exc.code)
                continue
            metrics.tts_requests_total.labels(result="ok").inc()
            await websocket.send_text(
                orjson.dumps(
                    {"type": "tts.end", "id": request_id, "ms": int(sent / 2 * 1000 / tts.SAMPLE_RATE)}
                ).decode()
            )
    except WebSocketDisconnect:
        pass
    finally:
        state.tts_active -= 1
        log.info("tts ws closed", extra={"deviceId": device_id, "active": state.tts_active})


# --------------------------------------------------------------------------
# realtime voice WebSocket
# --------------------------------------------------------------------------


@app.websocket("/api/v1/voice/stream")
async def voice_stream(websocket: WebSocket) -> None:
    settings = get_settings()
    if app.state.ws_connections >= settings.max_ws_connections:
        # Last-resort protection for multi-device deployments: one device in
        # a reconnect loop must not starve the others. 1013 = try again later.
        metrics.ws_rejected_total.labels(reason="connections").inc()
        log.warning(
            "ws connection rejected: at capacity",
            extra={"open": app.state.ws_connections, "limit": settings.max_ws_connections},
        )
        await websocket.accept()
        await websocket.close(code=1013, reason=ErrorCode.SERVER_OVERLOADED.value)
        return
    try:
        device_id = check_device(
            settings,
            websocket.headers.get("authorization"),
            websocket.headers.get("x-device-id"),
            websocket.app.state.devices,
        )
    except ProtocolError as exc:
        log.warning("ws auth rejected", extra={"code": exc.code.value, "detail": exc.detail})
        code = WS_CLOSE_UNAUTHORIZED if exc.code == ErrorCode.UNAUTHORIZED else WS_CLOSE_FORBIDDEN
        await websocket.close(code=code, reason=exc.code.value)
        return

    proto_version = websocket.headers.get("x-voice-protocol")
    if proto_version is not None and proto_version.strip() != str(protocol.PROTOCOL_VERSION):
        await websocket.close(code=WS_CLOSE_PROTOCOL, reason=ErrorCode.BAD_PROTOCOL.value)
        return
    if proto_version is None:
        log.warning("ws missing X-Voice-Protocol", extra={"deviceId": device_id})

    await websocket.accept()
    app.state.ws_connections += 1
    metrics.ws_connections_active.inc()
    log.info("ws connected", extra={"deviceId": device_id, "client": websocket.client.host if websocket.client else ""})

    outbound: asyncio.Queue[str] = asyncio.Queue(maxsize=OUTBOUND_QUEUE_MAX)
    writer = asyncio.create_task(_outbound_writer(websocket, outbound))

    session: VoiceSession | None = None
    pre_start_messages = 0

    def send_json(frame: str) -> None:
        try:
            outbound.put_nowait(frame)
        except asyncio.QueueFull:  # device not draining: drop rather than grow
            log.error("outbound queue full", extra={"deviceId": device_id})

    def on_finish(done: VoiceSession) -> None:
        nonlocal session
        if session is done:
            # Keep the object around (state DONE) so a duplicate audio.end or
            # late frame is answered without crashing; next session.start
            # replaces it.
            app.state.sessions.discard(done)

    try:
        while True:
            try:
                message = await asyncio.wait_for(
                    websocket.receive(), timeout=settings.session_idle_timeout_seconds
                )
            except asyncio.TimeoutError:
                if session is None or session.finished:
                    log.info("ws idle timeout", extra={"deviceId": device_id})
                    await websocket.close(code=1000, reason="idle_timeout")
                    break
                continue  # mid-session: keep waiting for upstream events

            if message.get("type") == "websocket.disconnect":
                break

            if (data := message.get("bytes")) is not None:
                pre_start_messages += 1
                if session is None:
                    if pre_start_messages > AUTH_GRACE_MESSAGES:
                        await websocket.close(code=WS_CLOSE_PROTOCOL, reason=ErrorCode.BAD_PROTOCOL.value)
                        break
                    continue  # binary before session.start: ignore a few
                await session.handle_binary(data)
                continue

            text = message.get("text")
            if text is None:
                continue
            try:
                event = parse_device_event(text)
            except ProtocolError as exc:
                log.warning("bad device frame", extra={"deviceId": device_id, "detail": exc.detail})
                code = exc.code
                if session is not None:
                    session._send(  # protocol error is always reported on the wire
                        protocol.error_event(session.request_id, session.session_id, code)
                    )
                else:
                    await websocket.close(code=WS_CLOSE_PROTOCOL, reason=code.value)
                    break
                continue

            # ---- session.start ----
            if event.type == "session.start":
                if session is not None and not session.finished:
                    session._send(
                        protocol.error_event(
                            session.request_id, session.session_id, ErrorCode.BAD_PROTOCOL
                        )
                    )
                    continue
                if not event.audio_supported():
                    send_json(
                        protocol.error_event(
                            event.requestId, protocol.new_id(), ErrorCode.AUDIO_FORMAT_UNSUPPORTED
                        )
                    )
                    continue
                active = [s for s in app.state.sessions if not s.finished]
                if len(active) >= settings.max_concurrent_sessions:
                    metrics.ws_rejected_total.labels(reason="sessions").inc()
                    log.warning(
                        "session rejected: global capacity",
                        extra={"deviceId": device_id, "active": len(active)},
                    )
                    send_json(
                        protocol.error_event(
                            event.requestId, protocol.new_id(), ErrorCode.SERVER_OVERLOADED
                        )
                    )
                    continue
                if sum(1 for s in active if s.device_id == device_id) >= settings.max_sessions_per_device:
                    metrics.ws_rejected_total.labels(reason="device_sessions").inc()
                    log.warning("session rejected: device capacity", extra={"deviceId": device_id})
                    send_json(
                        protocol.error_event(
                            event.requestId, protocol.new_id(), ErrorCode.SERVER_OVERLOADED
                        )
                    )
                    continue
                # The authenticated header identity wins over the message field
                # so per-device limits and logs cannot be dodged by a device
                # that sends a different deviceId per session.start.
                if device_id:
                    event.deviceId = device_id
                command_handler = None
                twin_service_obj = getattr(websocket.app.state, "twin_service", None)
                if twin_service_obj is not None:
                    async def _voice_command(dev_id: str, transcript: str, _svc=twin_service_obj):
                        return await _svc.handle_voice_turn(dev_id, transcript)

                    command_handler = _voice_command
                session = VoiceSession(
                    settings,
                    send_json,
                    event,
                    on_finish,
                    command_handler=command_handler,
                    retrieval=getattr(websocket.app.state, "retrieval", None),
                    client_address=_client_address(websocket),
                )
                app.state.sessions.add(session)
                await session.handle_session_start()
                continue

            if session is None:
                # Non-session.start before any session: reject the connection.
                await websocket.close(code=WS_CLOSE_PROTOCOL, reason=ErrorCode.BAD_PROTOCOL.value)
                break

            # ---- session-scoped events ----
            if getattr(event, "requestId", None) != session.request_id or (
                getattr(event, "sessionId", "") and event.sessionId != session.session_id
            ):
                session._send(
                    protocol.error_event(session.request_id, session.session_id, ErrorCode.BAD_PROTOCOL)
                )
                continue

            try:
                if event.type == "audio.start":
                    if session.finished:
                        session._send(
                            protocol.error_event(session.request_id, session.session_id, ErrorCode.BAD_PROTOCOL)
                        )
                        continue
                    await session.handle_audio_start(event)
                elif event.type == "audio.end":
                    if session.finished:
                        session._send(
                            protocol.error_event(session.request_id, session.session_id, ErrorCode.BAD_PROTOCOL)
                        )
                        continue
                    await session.handle_audio_end(event)
                elif event.type == "session.cancel":
                    await session.handle_cancel(event)
            except ProtocolError as exc:
                # Reported on the wire; the connection itself stays usable.
                session._send(protocol.error_event(session.request_id, session.session_id, exc.code))
    except WebSocketDisconnect:
        log.info("ws disconnected", extra={"deviceId": device_id})
    finally:
        if session is not None and not session.finished:
            await session.abort("device_disconnect")
        if session is not None:
            app.state.sessions.discard(session)
        writer.cancel()
        try:
            await writer
        except (asyncio.CancelledError, Exception):
            pass
        app.state.ws_connections -= 1
        metrics.ws_connections_active.dec()


async def _outbound_writer(websocket: WebSocket, queue: asyncio.Queue[str]) -> None:
    while True:
        frame = await queue.get()
        await websocket.send_text(frame)


# --------------------------------------------------------------------------
# digital-twin control channel (v2) + HTTP inspection/command surface
# --------------------------------------------------------------------------


def _twin_error_response(exc: TwinError) -> JSONResponse:
    return JSONResponse(
        status_code=exc.status,
        content={
            "ok": False,
            "error": {"code": exc.code, "message": exc.message, "request_id": exc.request_id},
            "command_id": exc.command_id,
            "task_id": exc.task_id,
        },
    )


def _twin_http_guard(request: Request, target_device_id: str) -> JSONResponse | None:
    settings = get_settings()
    authorization = request.headers.get("authorization")
    try:
        check_admin(settings, authorization)
        return None
    except ProtocolError:
        pass
    try:
        device_id = check_device(
            settings,
            authorization,
            request.headers.get("x-device-id"),
            request.app.state.devices,
        )
    except ProtocolError as exc:
        status = 401 if exc.code == ErrorCode.UNAUTHORIZED else 403
        return JSONResponse(
            status_code=status,
            content={"ok": False, "error": {"code": exc.code.value, "message": str(exc), "request_id": ""}},
        )
    if target_device_id and device_id != target_device_id:
        return JSONResponse(
            status_code=403,
            content={
                "ok": False,
                "error": {
                    "code": "DEVICE_NOT_ALLOWED",
                    "message": "device_id does not match the authenticated device",
                    "request_id": "",
                },
            },
        )
    return None


@app.websocket("/api/v1/twin/stream")
async def twin_stream(websocket: WebSocket) -> None:
    settings = get_settings()
    service = websocket.app.state.twin_service
    if service.connection_count >= settings.max_ws_connections:
        metrics.ws_rejected_total.labels(reason="twin_connections").inc()
        await websocket.accept()
        await websocket.close(code=1013, reason=ErrorCode.SERVER_OVERLOADED.value)
        return
    try:
        device_id = check_device(
            settings,
            websocket.headers.get("authorization"),
            websocket.headers.get("x-device-id"),
            websocket.app.state.devices,
        )
    except ProtocolError as exc:
        log.warning("twin ws auth rejected", extra={"code": exc.code.value, "detail": exc.detail})
        code = WS_CLOSE_UNAUTHORIZED if exc.code == ErrorCode.UNAUTHORIZED else WS_CLOSE_FORBIDDEN
        await websocket.close(code=code, reason=exc.code.value)
        return
    proto_header = websocket.headers.get("x-control-protocol")
    if proto_header is None or proto_header.strip() != str(control_protocol.CONTROL_PROTOCOL_VERSION):
        log.warning("twin ws bad protocol header", extra={"deviceId": device_id})
        await websocket.close(code=WS_CLOSE_PROTOCOL, reason="BAD_PROTOCOL")
        return

    await websocket.accept()
    conn = await service.connect(device_id, websocket)
    log.info("twin ws connected", extra={"deviceId": device_id})
    try:
        while True:
            try:
                message = await asyncio.wait_for(
                    websocket.receive(), timeout=settings.twin_connection_idle_seconds
                )
            except asyncio.TimeoutError:
                log.info("twin ws idle timeout", extra={"deviceId": device_id})
                await conn.close(code=1000, reason="idle_timeout")
                break
            if message.get("type") == "websocket.disconnect":
                break
            if message.get("bytes") is not None:
                conn.send_nowait(
                    control_protocol.protocol_error_event("BAD_PROTOCOL", "binary frames are not supported")
                )
                continue
            text = message.get("text")
            if text is None:
                continue
            try:
                event = control_protocol.parse_device_control_event(text)
            except ControlProtocolError as exc:
                log.warning(
                    "twin ws bad frame",
                    extra={"deviceId": device_id, "code": exc.code, "detail": exc.detail[:120]},
                )
                conn.send_nowait(control_protocol.protocol_error_event(exc.code, exc.detail))
                continue
            try:
                await service.handle_event(device_id, event)
            except TwinError as exc:
                conn.send_nowait(control_protocol.protocol_error_event(exc.code, exc.message))
            except Exception as exc:  # never kill the control link on a bad frame
                log.error("twin ws event handling failed", extra={"deviceId": device_id, "error": type(exc).__name__})
                conn.send_nowait(control_protocol.protocol_error_event("INTERNAL_ERROR", "event handling failed"))
    except WebSocketDisconnect:
        log.info("twin ws disconnected", extra={"deviceId": device_id})
    finally:
        await service.disconnect(device_id, conn)
        await conn.stop()
        log.info("twin ws closed", extra={"deviceId": device_id})


@app.get("/api/v1/twin/{device_id}")
async def twin_get_device(request: Request, device_id: str):
    denied = _twin_http_guard(request, device_id)
    if denied is not None:
        return denied
    record = request.app.state.twin_store.get_device(device_id)
    if record is None:
        return _twin_error_response(TwinError("DEVICE_NOT_FOUND", "device state unknown", status=404))
    return JSONResponse(
        content={
            "ok": True,
            **record,
            "control_connected": request.app.state.twin_service.connected(device_id),
        }
    )


@app.get("/api/v1/twin/{device_id}/commands")
async def twin_list_commands(request: Request, device_id: str, limit: int = 50, status: str | None = None):
    denied = _twin_http_guard(request, device_id)
    if denied is not None:
        return denied
    commands = request.app.state.twin_store.list_commands(device_id, limit=limit, status=status)
    return {"ok": True, "commands": commands}


@app.get("/api/v1/twin/{device_id}/commands/{command_id}")
async def twin_get_command(request: Request, device_id: str, command_id: str):
    denied = _twin_http_guard(request, device_id)
    if denied is not None:
        return denied
    record = request.app.state.twin_store.get_command(command_id)
    if record is None or record["device_id"] != device_id:
        return _twin_error_response(TwinError("UNKNOWN_COMMAND", "command not found", status=404, command_id=command_id))
    return {"ok": True, **record}


@app.get("/api/v1/twin/{device_id}/audit")
async def twin_audit(request: Request, device_id: str, limit: int = 100):
    denied = _twin_http_guard(request, device_id)
    if denied is not None:
        return denied
    return {"ok": True, "entries": request.app.state.twin_store.list_audit(device_id, limit=limit)}


class TwinCommandBody(BaseModel):
    command_id: str | None = Field(None, max_length=64)
    task_id: str = Field("", max_length=64)
    request_id: str = Field("", max_length=64)
    action: str = Field(..., min_length=1, max_length=64)
    params: dict = Field(default_factory=dict)
    expected_state_version: int | None = None
    expires_in_ms: int | None = None
    priority: str = "normal"
    requires_confirmation: bool = False
    confirmed: bool = False
    actor: str = "api"
    wait_ms: int = 0


@app.post("/api/v1/twin/{device_id}/commands")
async def twin_submit_command(request: Request, device_id: str, body: TwinCommandBody):
    denied = _twin_http_guard(request, device_id)
    if denied is not None:
        return denied
    try:
        record = await request.app.state.twin_service.submit_command(
            device_id,
            body.action,
            body.params,
            command_id=body.command_id,
            task_id=body.task_id,
            request_id=body.request_id,
            expected_state_version=body.expected_state_version,
            expires_in_ms=body.expires_in_ms,
            priority=body.priority,
            requires_confirmation=body.requires_confirmation,
            confirmed=body.confirmed,
            actor=body.actor or "api",
            wait_ms=body.wait_ms,
        )
    except TwinError as exc:
        return _twin_error_response(exc)
    return JSONResponse(status_code=200, content={"ok": True, **record})


class TwinCancelBody(BaseModel):
    command_id: str | None = Field(None, max_length=64)
    task_id: str | None = Field(None, max_length=64)
    reason: str = Field("user_cancel", max_length=64)


@app.post("/api/v1/twin/{device_id}/cancel")
async def twin_cancel(request: Request, device_id: str, body: TwinCancelBody | None = None):
    denied = _twin_http_guard(request, device_id)
    if denied is not None:
        return denied
    body = body or TwinCancelBody()
    service = request.app.state.twin_service
    store = request.app.state.twin_store
    try:
        if body.command_id:
            updated = await service.cancel_command(device_id, body.command_id, body.reason)
            return {"ok": True, **updated}
        if body.task_id:
            pending = [c for c in store.pending_commands(device_id) if c.get("task_id") == body.task_id]
            results = []
            for command in pending:
                results.append(await service.cancel_command(device_id, command["command_id"], body.reason))
        else:
            results = await service.cancel_all_commands(device_id, body.reason)
    except TwinError as exc:
        return _twin_error_response(exc)
    return {"ok": True, "cancelled": results, "count": len(results)}


class TwinVoiceBody(BaseModel):
    text: str = Field(..., min_length=1, max_length=256)


@app.post("/api/v1/twin/{device_id}/voice")
async def twin_simulate_voice(request: Request, device_id: str, body: TwinVoiceBody):
    """Debug/test hook: run a transcript through the deterministic voice-command
    fast path (parse_voice_command -> twin command -> device result reply) as if
    it had just been produced by ASR. Lets the voice->twin->device loop be
    verified without a microphone or a live ASR. Auth mirrors the other
    /api/v1/twin HTTP endpoints (device token + matching X-Device-Id).
    """
    denied = _twin_http_guard(request, device_id)
    if denied is not None:
        return denied
    service = request.app.state.twin_service
    turn = await service.handle_voice_turn(device_id, body.text.strip())
    return {
        "ok": True,
        "matched": turn.reply is not None,
        "reply": turn.reply,
        "followUp": turn.follow_up,
    }


# --------------------------------------------------------------------------
# text endpoint (admin token or relay device token; disabled when neither is
# configured). Used by the device for Ask-AI over relay.
# --------------------------------------------------------------------------


def _text_endpoint_guard(settings: Settings, request: Request) -> JSONResponse | None:
    """Shared auth for /chat and /image: admin OR device token. None = allowed."""
    if not settings.relay_admin_token and not settings.relay_device_token:
        return JSONResponse(status_code=404, content={"error": "disabled"})
    authorization = request.headers.get("authorization")
    try:
        check_admin(settings, authorization)
        return None
    except ProtocolError:
        pass
    try:
        check_device(settings, authorization, request.headers.get("x-device-id"), request.app.state.devices)
        return None
    except ProtocolError:
        return JSONResponse(status_code=401, content={"error": ErrorCode.UNAUTHORIZED.value})


class ChatRequest(BaseModel):
    requestId: str = ""
    deviceId: str = "debug-client"
    text: str
    stream: bool = True
    maxTokens: int | None = None
    mode: str = "ask"


@app.post("/api/v1/chat")
async def chat(request: Request, body: ChatRequest):
    settings = get_settings()
    guard = _text_endpoint_guard(settings, request)
    if guard is not None:
        return guard

    request_id = body.requestId or protocol.new_id()

    # Dictionary cards come from the offline data by default: the facts
    # (readings, radical, senses, 组词) must not be model output. DICT_SOURCE=llm
    # restores the generated cards; when the data is missing we degrade to the
    # LLM path rather than failing the lookup entirely.
    dict_mode = body.mode == "dict"
    word_mode = body.mode == "word"
    if dict_mode and settings.dict_source != "llm":
        source = dict_source.get_dict_source(settings.dict_data_dir)
        if source is not None:
            card = source.card(body.text)
            strokes = source.stroke_payload(body.text)
            log.info(
                "dict card served",
                extra={
                    "source": "local",
                    "bytes": len(card.encode("utf-8")),
                    "strokes": len(strokes or ""),
                },
            )
            if not body.stream:
                # "strokes" goes before "usage": the device reads the body
                # into a 4 KB window and a truncated tail must never cost the
                # card facts (usage is informational for this path).
                response = {"requestId": request_id, "text": card}
                if strokes:
                    response["strokes"] = strokes
                response["usage"] = {"inputTokens": 0, "outputTokens": 0}
                return response

            async def local_card_events():
                yield _sse({"type": "llm.start", "requestId": request_id})
                yield _sse({"type": "llm.delta", "requestId": request_id, "text": card})
                yield _sse({"type": "session.done", "requestId": request_id})

            return StreamingResponse(
                local_card_events(), media_type="text/event-stream", headers=SSE_HEADERS
            )
        log.warning("dict data unavailable; serving this card from the LLM")

    system = None
    if dict_mode:
        system = settings.llm_dict_system_prompt
    elif word_mode:
        system = settings.llm_word_system_prompt
    card_mode = dict_mode or word_mode
    max_tokens = body.maxTokens or (settings.dict_max_tokens if card_mode else settings.max_llm_output_tokens)

    # Live retrieval (weather + configured web search) for ordinary chat. Card
    # modes are dictionary/word lookups; they never trigger a web query.
    retrieval_result = retrieval.RetrievalResult("none", "skipped", query=body.text)
    service = None
    if not card_mode:
        service = getattr(request.app.state, "retrieval", None)
        if service is not None:
            retrieval_result = await service.run(body.text, address=_client_address(request))
            if retrieval_result.kind != "none":
                log.info(
                    "chat retrieval",
                    extra={
                        "kind": retrieval_result.kind,
                        "status": retrieval_result.status,
                        "sources": len(retrieval_result.sources),
                    },
                )
    if retrieval_result.kind != "none" and retrieval_result.answer is not None:
        # Deterministic weather answers and honest retrieval-failure replies
        # never pass through the model (which could invent facts).
        answer = retrieval_result.answer
        if not body.stream:
            return {
                "requestId": request_id,
                "text": answer,
                "usage": {"inputTokens": 0, "outputTokens": 0},
            }

        async def retrieval_events():
            yield _sse({"type": "llm.start", "requestId": request_id})
            yield _sse({"type": "llm.delta", "requestId": request_id, "text": answer})
            yield _sse({"type": "session.done", "requestId": request_id})

        return StreamingResponse(
            retrieval_events(), media_type="text/event-stream", headers=SSE_HEADERS
        )
    if retrieval_result.kind == "search" and retrieval_result.status == "ok" and service is not None:
        # Ground the model only on the fetched snippets; system=None is kept
        # for every ordinary chat turn (default provider prompt).
        system = service.grounded_system_prompt(retrieval_result)

    provider = make_llm_provider(settings)

    if not body.stream:
        try:
            text, usage = await provider.stream(body.text, [], max_tokens, _noop, system=system)
            metrics.llm_requests_total.labels(result="ok").inc()
            if card_mode:
                # The word-card path used to leave only a bare httpx line:
                # which word was served (and how long it took to generate)
                # was invisible in the journal.
                log.info(
                    "llm card served",
                    extra={"mode": body.mode, "word": body.text[:32], "chars": len(text), "outputTokens": usage.output_tokens},
                )
            return {
                "requestId": request_id,
                "text": text,
                "usage": {
                    "inputTokens": usage.input_tokens,
                    "outputTokens": usage.output_tokens,
                },
            }
        except ProviderError as exc:
            metrics.llm_requests_total.labels(result="error").inc()
            if card_mode:
                log.warning(
                    "llm card failed",
                    extra={"mode": body.mode, "word": body.text[:32], "code": exc.code.value},
                )
            return JSONResponse(status_code=502, content={"code": exc.code.value})

    async def events():
        chars = 0
        try:
            yield _sse({"type": "llm.start", "requestId": request_id})
            async for piece in _iter_deltas(provider, body.text, max_tokens, system):
                chars += len(piece)
                yield _sse({"type": "llm.delta", "requestId": request_id, "text": piece})
            if card_mode:
                log.info(
                    "llm card served",
                    extra={"mode": body.mode, "word": body.text[:32], "chars": chars},
                )
            yield _sse({"type": "session.done", "requestId": request_id})
        except ProviderError as exc:
            if card_mode:
                log.warning(
                    "llm card failed",
                    extra={"mode": body.mode, "word": body.text[:32], "code": exc.code.value},
                )
            yield _sse({"type": "error", "requestId": request_id, "code": exc.code.value})
        finally:
            close = getattr(provider, "close", None)
            if close is not None:
                try:
                    await close()
                except Exception:
                    pass

    return StreamingResponse(events(), media_type="text/event-stream", headers=SSE_HEADERS)


# --------------------------------------------------------------------------
# AI-native reading: books, passage-grounded queries, offline sync.
# Contract: docs/ai-native/api-v1.md.
# --------------------------------------------------------------------------


def _error(status: int, code: str, message: str, request_id: str = "") -> JSONResponse:
    return JSONResponse(
        status_code=status,
        content={"error": {"code": code, "message": message, "request_id": request_id}},
    )


async def _require_device(request: Request) -> tuple[str | None, JSONResponse | None]:
    settings = get_settings()
    try:
        device_id = check_device(
            settings,
            request.headers.get("authorization"),
            request.headers.get("x-device-id"),
            request.app.state.devices,
        )
    except ProtocolError as exc:
        code = 401 if exc.code == ErrorCode.UNAUTHORIZED else 403
        return None, _error(code, exc.code.value, str(exc))
    return device_id, None


def _upload_summary(book: dict, *, duplicate: bool) -> dict:
    return {
        "book_id": book["book_id"],
        "sha256": book["sha256"],
        "status": book["status"],
        "duplicate": duplicate,
    }


@app.post("/api/v1/books")
async def upload_book(request: Request, background_tasks: BackgroundTasks):
    # Authenticate before touching the multipart body: an unauthenticated POST
    # must be 401, not a 422 from the form parser.
    device_id, denied = await _require_device(request)
    if denied is not None:
        return denied
    settings = get_settings()
    store: library_store.LibraryStore = request.app.state.library

    try:
        form = await request.form()
    except Exception as exc:
        log.warning("book form parse failed", extra={"device": device_id, "error": str(exc)})
        return _error(400, "BAD_REQUEST", "malformed multipart body")
    upload = form.get("file")
    if not isinstance(upload, StarletteUploadFile):
        return _error(400, "BAD_REQUEST", "file field is required")

    try:
        book, duplicate, path = await library_api.store_upload(
            store,
            upload,
            title=str(form.get("title") or ""),
            author=str(form.get("author") or ""),
            max_bytes=settings.max_book_bytes,
        )
    except library_api.UploadError as exc:
        return _error(exc.status, exc.code, exc.message)

    if duplicate:
        current = store.get_book(book["book_id"]) or book
        if current["status"] == "failed":
            store.update_book_status(
                current["book_id"],
                status="pending",
                progress=0.0,
                chapters=0,
                passages=0,
            )
            await library_api.start_ingest(
                store,
                current["book_id"],
                store.books_dir / f"{current['sha256']}.{current['format']}",
                sync=settings.book_ingest_sync,
                background_tasks=background_tasks,
            )
            current = store.get_book(current["book_id"]) or current
        return JSONResponse(status_code=200, content=_upload_summary(current, duplicate=True))
    assert path is not None
    await library_api.start_ingest(
        store,
        book["book_id"],
        path,
        sync=settings.book_ingest_sync,
        background_tasks=background_tasks,
    )
    current = store.get_book(book["book_id"]) or book
    log.info(
        "book uploaded",
        extra={"device": device_id, "book_id": current["book_id"], "bytes": current["size"], "status": current["status"]},
    )
    return JSONResponse(status_code=202, content=_upload_summary(current, duplicate=False))


@app.get("/api/v1/books")
async def list_books(request: Request, limit: int = 100):
    _, denied = await _require_device(request)
    if denied is not None:
        return denied
    store: library_store.LibraryStore = request.app.state.library
    return {"books": store.list_books(limit=max(1, min(500, limit)))}


@app.get("/api/v1/books/by-hash/{sha256}")
async def get_book_by_hash(request: Request, sha256: str):
    _, denied = await _require_device(request)
    if denied is not None:
        return denied
    store: library_store.LibraryStore = request.app.state.library
    book = store.get_book_by_hash(sha256.lower())
    if book is None:
        return _error(404, "BOOK_NOT_FOUND", "book not found")
    return book


@app.get("/api/v1/books/{book_id}")
async def get_book(request: Request, book_id: str):
    _, denied = await _require_device(request)
    if denied is not None:
        return denied
    store: library_store.LibraryStore = request.app.state.library
    book = store.get_book(book_id)
    if book is None:
        return _error(404, "BOOK_NOT_FOUND", "book not found")
    return book


@app.get("/api/v1/books/{book_id}/processing")
async def book_processing(request: Request, book_id: str):
    _, denied = await _require_device(request)
    if denied is not None:
        return denied
    store: library_store.LibraryStore = request.app.state.library
    book = store.get_book(book_id)
    if book is None:
        return _error(404, "BOOK_NOT_FOUND", "book not found")
    return {
        "book_id": book["book_id"],
        "status": book["status"],
        "progress": book["progress"],
        "chapters": book["chapters"],
        "passages": book["passages"],
        "error": book["error"],
    }


@app.get("/api/v1/books/{book_id}/chapters")
async def book_chapters(request: Request, book_id: str):
    _, denied = await _require_device(request)
    if denied is not None:
        return denied
    store: library_store.LibraryStore = request.app.state.library
    if store.get_book(book_id) is None:
        return _error(404, "BOOK_NOT_FOUND", "book not found")
    return {"book_id": book_id, "chapters": store.list_chapters(book_id)}


@app.get("/api/v1/books/{book_id}/passages")
async def book_passages(
    request: Request,
    book_id: str,
    spine_index: int | None = None,
    limit: int = 200,
    after: str | None = None,
):
    _, denied = await _require_device(request)
    if denied is not None:
        return denied
    store: library_store.LibraryStore = request.app.state.library
    if store.get_book(book_id) is None:
        return _error(404, "BOOK_NOT_FOUND", "book not found")
    passages = store.list_passages(book_id, spine_index=spine_index, limit=limit, after=after)
    next_id = passages[-1]["passage_id"] if len(passages) >= max(1, min(1000, limit)) else None
    for p in passages:
        p.pop("seq", None)
    return {"book_id": book_id, "passages": passages, "next": next_id}


class ReaderQueryBody(BaseModel):
    request_id: str = Field(..., min_length=1, max_length=128)
    book_id: str = Field(..., min_length=1, max_length=64)
    spine_index: int | None = None
    passage_ids: list[str] = Field(default_factory=list, max_length=32)
    selected_text: str = ""
    question: str = ""
    intent: str = "explain"
    context_scope: str = "current_passage"
    response_style: str = "concise"
    language: str = "zh"
    max_output_tokens: int = 0


@app.post("/api/v1/reader/query")
async def reader_query_endpoint(request: Request, body: ReaderQueryBody):
    _, denied = await _require_device(request)
    if denied is not None:
        return denied
    settings = get_settings()
    store: library_store.LibraryStore = request.app.state.library
    if len(body.passage_ids) > settings.reader_max_passages:
        return _error(400, "BAD_REQUEST", f"too many passage_ids (max {settings.reader_max_passages})", body.request_id)
    query = reader_query.ReaderQuery(
        request_id=body.request_id,
        book_id=body.book_id,
        spine_index=body.spine_index,
        passage_ids=list(dict.fromkeys(body.passage_ids)),
        selected_text=body.selected_text,
        question=body.question,
        intent=body.intent,
        context_scope=body.context_scope,
        response_style=body.response_style,
        language=body.language,
        max_output_tokens=body.max_output_tokens or settings.reader_max_output_tokens,
    )
    try:
        return await reader_query.answer_reader_query(store, settings, query)
    except reader_query.ReaderQueryError as exc:
        return _error(exc.status, exc.code, exc.message, body.request_id)


@app.get("/api/v1/books/{book_id}/summary")
async def book_summary(
    request: Request,
    book_id: str,
    scope: str = "chapter",
    spine_index: int | None = None,
):
    _, denied = await _require_device(request)
    if denied is not None:
        return denied
    try:
        result = await summary.generate_summary(
            request.app.state.library,
            get_settings(),
            book_id=book_id,
            scope=scope,
            spine_index=spine_index,
        )
    except summary.SummaryError as exc:
        return _error(exc.status, exc.code, exc.message)
    return result.as_dict()


class SyncPushBody(BaseModel):
    device_id: str = ""
    batch_id: str = ""
    operations: list[dict] = Field(default_factory=list)


@app.post("/api/v1/sync/push")
async def sync_push(request: Request, body: SyncPushBody):
    device_id, denied = await _require_device(request)
    if denied is not None:
        return denied
    settings = get_settings()
    if body.device_id and body.device_id != device_id:
        return _error(403, "DEVICE_NOT_ALLOWED", "device_id does not match the authenticated device")
    if not body.operations:
        return _error(400, "BAD_REQUEST", "operations must not be empty")
    if len(body.operations) > settings.sync_batch_max_ops:
        return _error(400, "BAD_REQUEST", f"too many operations (max {settings.sync_batch_max_ops})")
    store: library_store.LibraryStore = request.app.state.library
    results = []
    for op in body.operations:
        if not isinstance(op, dict):
            results.append({"op_id": "", "status": "rejected", "server_id": "", "error": "operation must be an object"})
            continue
        results.append(store.apply_sync_operation(device_id or "", op))
    applied = sum(1 for r in results if r["status"] in ("applied", "duplicate"))
    log.info(
        "sync push",
        extra={"device": device_id, "batch": body.batch_id, "ops": len(results), "acked": applied},
    )
    return {"batch_id": body.batch_id or protocol.new_id(), "results": results}


@app.get("/api/v1/sync/pull")
async def sync_pull(request: Request, device_id: str = "", cursor: str = "0", limit: int = 100):
    authenticated, denied = await _require_device(request)
    if denied is not None:
        return denied
    if device_id and device_id != authenticated:
        return _error(403, "DEVICE_NOT_ALLOWED", "device_id does not match the authenticated device")
    try:
        cursor_value = int(cursor)
    except (TypeError, ValueError):
        return _error(400, "BAD_REQUEST", "cursor must be an integer")
    store: library_store.LibraryStore = request.app.state.library
    return store.pull_changes(authenticated or "", cursor_value, limit=max(1, min(200, limit)))


# --------------------------------------------------------------------------
# text-to-image endpoint (same auth as /chat). The generation call returns
# metadata + a waiting phrase; the device then fetches the BMP via the asset
# URL. Mock provider by default (see relay/t2i.py).
# --------------------------------------------------------------------------


class ImageRequest(BaseModel):
    requestId: str = ""
    text: str = ""
    # Optional generation parameters. style is a DashScope V1 enum value
    # (relay/t2i.py DASHSCOPE_STYLES); size is "W*H". Both are validated in
    # t2i.render and unknown values fail with T2I_BAD_PARAM (HTTP 400).
    style: str = ""
    size: str = ""
    # Optional edit source for the device's 修改 flow: {"data": <base64 BMP>,
    # "format": "bmp", ...}. Present = image-to-image instead of pure t2i.
    image: dict | None = None


@app.post("/api/v1/image")
async def generate_image(request: Request, body: ImageRequest):
    settings = get_settings()
    guard = _text_endpoint_guard(settings, request)
    if guard is not None:
        return guard

    request_id = body.requestId or protocol.new_id()
    started = time.monotonic()
    try:
        bmp = await t2i.render(settings, body.text, style=body.style, size=body.size, image=body.image)
    except t2i.T2iError as exc:
        metrics.t2i_requests_total.labels(result="error").inc()
        log.warning("t2i failed", extra={"code": exc.code, "detail": exc.detail})
        status = 400 if exc.code in ("T2I_EMPTY_PROMPT", "T2I_BAD_PARAM") else 502
        return JSONResponse(status_code=status, content={"requestId": request_id, "code": exc.code})

    asset_id = t2i.save_asset(settings, bmp)
    elapsed = time.monotonic() - started
    metrics.t2i_requests_total.labels(result="ok").inc()
    log.info(
        "t2i image served",
        extra={
            "provider": settings.t2i_provider,
            "bytes": len(bmp),
            "seconds": round(elapsed, 2),
        },
    )
    return {
        "requestId": request_id,
        "text": t2i.pick_phrase(),
        "image": {
            "id": asset_id,
            "url": f"/api/v1/image/{asset_id}",
            "width": settings.t2i_width,
            "height": settings.t2i_height,
            "bytes": len(bmp),
            "format": "bmp",
        },
        "usage": {"seconds": round(elapsed, 1)},
    }


@app.get("/api/v1/image/{asset_id}")
async def image_asset(asset_id: str, request: Request):
    settings = get_settings()
    guard = _text_endpoint_guard(settings, request)
    if guard is not None:
        return guard

    data = t2i.load_asset(settings, asset_id)
    if data is None:
        return JSONResponse(status_code=404, content={"error": "not_found"})
    return Response(
        content=data,
        media_type="image/bmp",
        headers={"Cache-Control": "private, max-age=3600"},
    )


# --------------------------------------------------------------------------
# vocabulary learning (device token; word book + review event sync)
# --------------------------------------------------------------------------

LEARNING_MAX_WORD_BATCH = 200


def _data_device(settings: Settings, request: Request, feature: str) -> tuple[str | None, JSONResponse | None]:
    """Auth for device data endpoints (/learning/*, /pomodoro/*): device token
    only (the device is the sole client of each).

    Returns (device_id, None) on success or (None, error_response).
    """
    try:
        device_id = check_device(
            settings,
            request.headers.get("authorization"),
            request.headers.get("x-device-id"),
            request.app.state.devices,
        )
        return device_id, None
    except ProtocolError as exc:
        # nginx keeps the status code, but only this line tells the operator
        # why a device call was rejected (bad token vs wrong device id).
        log.warning(f"{feature} auth rejected", extra={"code": exc.code.value, "detail": exc.detail})
        return None, JSONResponse(
            status_code=401 if exc.code == ErrorCode.UNAUTHORIZED else 403,
            content={"error": exc.code.value},
        )


def _learning_device(settings: Settings, request: Request) -> tuple[str | None, JSONResponse | None]:
    """Auth for /learning/* (log tag "learning auth rejected")."""
    return _data_device(settings, request, "learning")


class LearningWordsRequest(BaseModel):
    words: list[str]
    source: str = "lookup"


class LearningReviewRequest(BaseModel):
    word: str
    rating: int
    clientEventId: str
    occurredAt: str = ""


@app.get("/api/v1/learning/words")
async def learning_words(request: Request, state: str = "", limit: int = 500):
    settings = get_settings()
    device_id, error = _learning_device(settings, request)
    if error is not None:
        return error
    # "" and "all" mean no filter; anything outside the two real states is a
    # client bug — answering count:0 would read as "the word book is empty".
    if state and state not in ("all", "active", "removed"):
        return JSONResponse(
            status_code=400,
            content={"error": "invalid_state", "allowed": ["active", "removed"]},
        )
    rows = app.state.learning.list_words(device_id, None if state in ("", "all") else state, max(1, min(limit, 500)))
    log.info("learning word list", extra={"deviceId": device_id, "state": state or "all", "count": len(rows)})
    return {
        "count": len(rows),
        "words": [
            {"word": r["word"], "addedAt": r["added_at"], "state": r["state"], "source": r["source"]} for r in rows
        ],
    }


@app.post("/api/v1/learning/words")
async def learning_add_words(request: Request, body: LearningWordsRequest):
    settings = get_settings()
    device_id, error = _learning_device(settings, request)
    if error is not None:
        return error
    if not body.words or len(body.words) > LEARNING_MAX_WORD_BATCH:
        return JSONResponse(
            status_code=400,
            content={"error": "invalid_words", "max": LEARNING_MAX_WORD_BATCH},
        )
    added = app.state.learning.add_words(device_id, [(w, body.source) for w in body.words])
    log.info("learning word sync", extra={"deviceId": device_id, "requested": len(body.words), "added": added})
    return {"ok": True, "accepted": len(body.words), "added": added}


@app.post("/api/v1/learning/words/remove")
async def learning_remove_words(request: Request, body: LearningWordsRequest):
    settings = get_settings()
    device_id, error = _learning_device(settings, request)
    if error is not None:
        return error
    if not body.words or len(body.words) > LEARNING_MAX_WORD_BATCH:
        return JSONResponse(
            status_code=400,
            content={"error": "invalid_words", "max": LEARNING_MAX_WORD_BATCH},
        )
    removed = app.state.learning.remove_words(device_id, body.words)
    log.info("learning word removal", extra={"deviceId": device_id, "requested": len(body.words), "removed": removed})
    return {"ok": True, "accepted": len(body.words), "removed": removed}


@app.get("/api/v1/learning/review")
async def learning_review_queue(request: Request, limit: int = 20):
    settings = get_settings()
    device_id, error = _learning_device(settings, request)
    if error is not None:
        return error
    rows, due = app.state.learning.review_queue(device_id, limit=max(1, min(limit, 50)))
    log.info("learning review queue", extra={"deviceId": device_id, "served": len(rows), "due": due})
    return {"count": len(rows), "due": due, "words": rows}


@app.post("/api/v1/learning/review")
async def learning_review(request: Request, body: LearningReviewRequest):
    settings = get_settings()
    device_id, error = _learning_device(settings, request)
    if error is not None:
        return error
    word = body.word.strip()
    if not word or not body.clientEventId or not 1 <= body.rating <= 4:
        return JSONResponse(status_code=400, content={"error": "invalid_review"})
    extras = {"occurredAt": body.occurredAt} if body.occurredAt else None
    stored = app.state.learning.record_review(device_id, word, body.rating, body.clientEventId, extras)
    log.info(
        "learning review event",
        extra={"deviceId": device_id, "word": word, "rating": body.rating, "duplicate": not stored},
    )
    return {"ok": True, "duplicate": not stored}


# --------------------------------------------------------------------------
# pomodoro focus sessions (device token; session upload + daily stats)
# --------------------------------------------------------------------------

POMODORO_MAX_SESSION_BATCH = 50


class PomodoroSessionItem(BaseModel):
    clientEventId: str
    kind: str  # work | break | long_break (validated at the edge)
    startedAt: str  # device-local ISO8601 as written by the device clock
    endedAt: str
    minutes: int
    completed: bool = True  # False = user ended early (partial session)


class PomodoroSessionsRequest(BaseModel):
    sessions: list[PomodoroSessionItem]


def _pomodoro_device(settings: Settings, request: Request) -> tuple[str | None, JSONResponse | None]:
    """Auth for /pomodoro/* (log tag "pomodoro auth rejected")."""
    return _data_device(settings, request, "pomodoro")


@app.post("/api/v1/pomodoro/sessions")
async def pomodoro_sessions(request: Request, body: PomodoroSessionsRequest):
    settings = get_settings()
    device_id, error = _pomodoro_device(settings, request)
    if error is not None:
        return error
    sessions = body.sessions
    if not sessions or len(sessions) > POMODORO_MAX_SESSION_BATCH:
        return JSONResponse(
            status_code=400,
            content={"error": "invalid_sessions", "max": POMODORO_MAX_SESSION_BATCH},
        )
    entries: list[dict] = []
    for s in sessions:
        if (
            not s.clientEventId
            or s.kind not in pomodoro_store.SESSION_KINDS
            or not s.startedAt
            or not s.endedAt
            or not pomodoro_store.MIN_MINUTES <= s.minutes <= pomodoro_store.MAX_MINUTES
        ):
            return JSONResponse(
                status_code=400,
                content={"error": "invalid_session", "allowedKinds": list(pomodoro_store.SESSION_KINDS)},
            )
        entries.append(
            {
                "client_event_id": s.clientEventId,
                "kind": s.kind,
                "started_at": s.startedAt,
                "ended_at": s.endedAt,
                "minutes": s.minutes,
                "completed": 1 if s.completed else 0,
            }
        )
    stored = app.state.pomodoro.record_sessions(device_id, entries)
    log.info(
        "pomodoro session sync",
        extra={"deviceId": device_id, "requested": len(entries), "stored": stored},
    )
    return {"ok": True, "accepted": len(entries), "stored": stored}


@app.get("/api/v1/pomodoro/stats")
async def pomodoro_stats(request: Request, days: int = 30):
    settings = get_settings()
    device_id, error = _pomodoro_device(settings, request)
    if error is not None:
        return error
    days = max(1, min(days, 366))
    stats = app.state.pomodoro.stats(device_id, days)
    log.info("pomodoro stats", extra={"deviceId": device_id, "days": days, "rows": len(stats["days"])})
    return stats


# --------------------------------------------------------------------------
# pigeon device-to-device messages (device token; heartbeat + inbox + send)
# --------------------------------------------------------------------------

PIGEON_SEND_WINDOW_SECONDS = 60.0
PIGEON_MAX_CLIENT_EVENT_ID = 80


class PigeonHeartbeatRequest(BaseModel):
    name: str = ""


class PigeonSendRequest(BaseModel):
    to: str
    text: str
    clientEventId: str = ""


class PigeonAckRequest(BaseModel):
    ids: list[int] = Field(default_factory=list)
    upToId: int | None = None


def _pigeon_device(settings: Settings, request: Request) -> tuple[str | None, JSONResponse | None]:
    """Auth for /pigeon/* (log tag "pigeon auth rejected")."""
    return _data_device(settings, request, "pigeon")


def _pigeon_known_devices(settings: Settings) -> list[str]:
    """Ids the relay can address: pinned ids plus per-device token entries."""
    return sorted(set(settings.allowed_devices) | set(settings.device_token_map()))


def _pigeon_devices(settings: Settings, self_id: str) -> list[dict]:
    """All addressable peers, online or not.

    The durable device registry (written by every heartbeat) is what makes an
    offline device selectable. A configured deployment also lists pinned ids
    that have never checked in, so an admin can pre-provision a reader.
    """
    presence = app.state.pigeon_presence
    registered = {row["id"]: row for row in app.state.pigeon.devices(exclude_id=self_id)}
    known = _pigeon_known_devices(settings)
    ids = set(known) if known else set(registered)
    ids.discard(self_id)
    devices = [
        {
            "id": device_id,
            "name": presence.name(device_id) or registered.get(device_id, {}).get("name", "") or device_id,
            "online": presence.is_online(device_id),
        }
        for device_id in ids
    ]
    # Online first, then by display name/id, so the small firmware list cap
    # never hides a live peer behind a pile of stale registrations.
    devices.sort(key=lambda d: (not d["online"], d["name"].lower(), d["id"]))
    return devices


def _pigeon_rate_ok(device_id: str, limit: int) -> bool:
    now = time.monotonic()
    buckets: dict[str, deque[float]] = app.state.pigeon_rate
    bucket = buckets.setdefault(device_id, deque())
    while bucket and now - bucket[0] >= PIGEON_SEND_WINDOW_SECONDS:
        bucket.popleft()
    if len(bucket) >= max(1, limit):
        return False
    bucket.append(now)
    return True


@app.post("/api/v1/pigeon/heartbeat")
async def pigeon_heartbeat(request: Request, body: PigeonHeartbeatRequest | None = None):
    settings = get_settings()
    device_id, error = _pigeon_device(settings, request)
    if error is not None:
        return error
    name = (body.name if body else "") or request.headers.get("x-device-name", "")
    app.state.pigeon.touch_device(device_id, name)
    app.state.pigeon_presence.touch(device_id, name)
    log.info("pigeon heartbeat", extra={"deviceId": device_id, "deviceName": name[:32]})
    return {
        "ok": True,
        "self": {"id": device_id, "name": app.state.pigeon_presence.name(device_id) or device_id},
        "devices": _pigeon_devices(settings, device_id),
        "unread": app.state.pigeon.unread_count(device_id),
    }


@app.post("/api/v1/pigeon/send")
async def pigeon_send(request: Request, body: PigeonSendRequest):
    settings = get_settings()
    device_id, error = _pigeon_device(settings, request)
    if error is not None:
        return error
    text = body.text.strip()
    if not text:
        return JSONResponse(status_code=400, content={"error": "empty_text"})
    if len(text.encode("utf-8")) > settings.pigeon_max_text_bytes:
        return JSONResponse(
            status_code=400,
            content={"error": "text_too_long", "maxBytes": settings.pigeon_max_text_bytes},
        )
    if len(body.clientEventId) > PIGEON_MAX_CLIENT_EVENT_ID:
        return JSONResponse(status_code=400, content={"error": "client_event_id_too_long"})
    recipient = body.to.strip()
    if not recipient or recipient == device_id:
        return JSONResponse(status_code=400, content={"error": "invalid_recipient"})
    known = _pigeon_known_devices(settings)
    allowed = recipient in known if known else app.state.pigeon.has_device(recipient)
    if not allowed:
        return JSONResponse(status_code=404, content={"error": "unknown_recipient"})
    if not _pigeon_rate_ok(device_id, settings.pigeon_rate_limit_per_minute):
        log.warning("pigeon send rate limited", extra={"deviceId": device_id})
        return JSONResponse(status_code=429, content={"error": "rate_limited"})

    message = app.state.pigeon.send(device_id, recipient, text, body.clientEventId)
    log.info(
        "pigeon send",
        extra={
            "deviceId": device_id,
            "to": recipient,
            "messageId": message["id"],
            "duplicate": message["duplicate"],
            "bytes": len(text.encode("utf-8")),
        },
    )
    return {"ok": True, "message": message, "duplicate": message["duplicate"]}


@app.get("/api/v1/pigeon/inbox")
async def pigeon_inbox(request: Request, after: int = 0, limit: int = 50):
    settings = get_settings()
    device_id, error = _pigeon_device(settings, request)
    if error is not None:
        return error
    after = max(0, after)
    messages = app.state.pigeon.inbox(device_id, after_id=after, limit=limit)
    latest = messages[-1]["id"] if messages else after
    return {
        "messages": messages,
        "unread": app.state.pigeon.unread_count(device_id),
        "latestId": latest,
    }


@app.post("/api/v1/pigeon/ack")
async def pigeon_ack(request: Request, body: PigeonAckRequest):
    settings = get_settings()
    device_id, error = _pigeon_device(settings, request)
    if error is not None:
        return error
    if not body.ids and body.upToId is None:
        return JSONResponse(status_code=400, content={"error": "missing_ids"})
    acked = app.state.pigeon.ack(device_id, ids=body.ids, up_to_id=body.upToId)
    return {"ok": True, "acked": acked}


@app.get("/api/v1/pigeon/history")
async def pigeon_history(request: Request, peer: str = "", limit: int = 50):
    settings = get_settings()
    device_id, error = _pigeon_device(settings, request)
    if error is not None:
        return error
    peer = peer.strip()
    if not peer:
        return JSONResponse(status_code=400, content={"error": "missing_peer"})
    known = _pigeon_known_devices(settings)
    allowed = peer in known if known else app.state.pigeon.has_device(peer)
    if not allowed:
        return JSONResponse(status_code=404, content={"error": "unknown_peer"})
    return {
        "peer": peer,
        "messages": app.state.pigeon.history(device_id, peer, limit=limit),
    }


@app.post("/api/v1/pigeon/clear")
async def pigeon_clear(request: Request, peer: str = ""):
    settings = get_settings()
    device_id, error = _pigeon_device(settings, request)
    if error is not None:
        return error
    peer = peer.strip()
    if not peer:
        return JSONResponse(status_code=400, content={"error": "missing_peer"})
    known = _pigeon_known_devices(settings)
    allowed = peer in known if known else app.state.pigeon.has_device(peer)
    if not allowed:
        return JSONResponse(status_code=404, content={"error": "unknown_peer"})
    deleted = app.state.pigeon.clear_conversation(device_id, peer)
    return {"ok": True, "deleted": deleted}


async def _noop(_piece: str) -> None:
    return None


async def _iter_deltas(provider, text: str, max_tokens: int, system: str | None = None):
    """Bridge the callback-based provider into an async iterator."""
    queue: asyncio.Queue[str | None] = asyncio.Queue()

    async def on_delta(piece: str) -> None:
        await queue.put(piece)

    task = asyncio.create_task(provider.stream(text, [], max_tokens, on_delta, system=system))

    async def pump():
        try:
            await task
        finally:
            await queue.put(None)

    pump_task = asyncio.create_task(pump())
    try:
        while True:
            piece = await queue.get()
            if piece is None:
                break
            yield piece
        await pump_task
    finally:
        for t in (task, pump_task):
            if not t.done():
                t.cancel()


def _sse(obj: dict) -> str:
    return f"data: {orjson.dumps(obj).decode()}\n\n"
