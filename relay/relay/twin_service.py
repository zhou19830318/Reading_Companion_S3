"""Digital-twin orchestration: control connections, command lifecycle, voice fast path.

The device is the source of truth. This service only:
- keeps a projected snapshot in TwinStore,
- validates commands through the strict ToolRegistry,
- sends v2 command frames to one persistent control WebSocket per device,
- correlates accepted/progress/result/rejected frames with pending commands,
- enforces idempotent command ids, device-side state preconditions, TTL and
  cancellation, and writes traceable audit records,
- replies to the deterministic voice fast path with the real device result.

No reading action is ever executed on the relay. Every write is confirmed by
the device's own state delta and command.result.
"""

from __future__ import annotations

import asyncio
import hashlib
import json
import logging
import re
import time
from dataclasses import dataclass
from typing import Any, Awaitable, Callable

from . import control_protocol, tool_registry
from .book_intent import Book, BookIntent, book_label
from .config import Settings
from .transcript import LOW_QUALITY_CLARIFY_REPLY, sanitize_transcript, transcript_is_low_quality
from .intent_router import IntentDecision, LlmIntentRouter
from .control_protocol import (
    CatalogChunk,
    CommandAccepted,
    CommandErrorCode,
    CommandProgress,
    CommandRejected,
    CommandResult,
    DeviceCapabilities,
    StateDelta,
    StateHeartbeat,
    StateSnapshot,
)
from .tool_registry import ToolError
from .twin_store import TERMINAL_COMMAND_STATUSES, TwinStore
from .voice_commands import (
    VoiceCommand,
    VoiceTurnResult,
    is_explicit_confirmation,
    parse_confirmation_reply,
    parse_voice_plan,
)

log = logging.getLogger("relay.twin")

_CMD_ID_RE = re.compile(r"^[A-Za-z0-9_.:-]{1,64}$")
_PRIORITIES = frozenset({"low", "normal", "high", "emergency"})

_ERROR_STATUS = {
    tool_registry.UNSUPPORTED_ACTION: 400,
    tool_registry.INVALID_PARAMS: 400,
    tool_registry.OUT_OF_RANGE: 400,
    tool_registry.NOT_FOUND: 404,
    tool_registry.STALE_STATE: 409,
    tool_registry.NOT_AVAILABLE: 409,
    tool_registry.CONFIRMATION_REQUIRED: 409,
    "DUPLICATE_COMMAND": 409,
    "COMMAND_EXPIRED": 409,
    "DEVICE_OFFLINE": 503,
    "DEVICE_NOT_ALLOWED": 403,
    "UNAUTHORIZED": 401,
    "TIMEOUT": 504,
    "UNKNOWN_COMMAND": 404,
}


class TwinError(Exception):
    def __init__(
        self,
        code: str,
        message: str = "",
        *,
        status: int | None = None,
        command_id: str = "",
        request_id: str = "",
        task_id: str = "",
    ) -> None:
        super().__init__(message)
        self.code = code
        self.message = message or code
        self.status = status if status is not None else _ERROR_STATUS.get(code, 409)
        self.command_id = command_id
        self.request_id = request_id
        self.task_id = task_id


class TwinConnection:
    """One accepted v2 control WebSocket with a serialized outbound queue."""

    QUEUE_MAX = 256

    def __init__(self, device_id: str, websocket: Any) -> None:
        self.device_id = device_id
        self.websocket = websocket
        self.queue: asyncio.Queue[str] = asyncio.Queue(maxsize=self.QUEUE_MAX)
        self.closed = False
        self.writer_task: asyncio.Task | None = asyncio.create_task(self._writer())

    async def _writer(self) -> None:
        try:
            while True:
                frame = await self.queue.get()
                await self.websocket.send_text(frame)
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # socket went away; the receive loop will finish
            log.info("twin control writer stopped", extra={"deviceId": self.device_id, "error": type(exc).__name__})
            self.closed = True

    def send_nowait(self, frame: str) -> bool:
        if self.closed:
            return False
        try:
            self.queue.put_nowait(frame)
            return True
        except asyncio.QueueFull:
            log.error("twin outbound queue full", extra={"deviceId": self.device_id})
            return False

    async def close(self, *, code: int = 1000, reason: str = "") -> None:
        if self.closed:
            return
        self.closed = True
        try:
            await self.websocket.close(code=code, reason=reason)
        except Exception:
            pass

    async def stop(self) -> None:
        self.closed = True
        task = self.writer_task
        self.writer_task = None
        if task is not None and not task.done():
            task.cancel()
            try:
                await task
            except (asyncio.CancelledError, Exception):
                pass


@dataclass
class _PendingConfirmation:
    plan: list[VoiceCommand]
    created_at: float
    expires_at: float
    boot_id: str
    state_version: int
    projection_hash: str
    projection_snapshot: dict[str, Any]
    task_id: str


# Observable twin jitter that must not invalidate a staged spoken
# confirmation: the voice screen itself flips audio_state/tts while recording
# or speaking (and battery percentage drifts independently). Only stable
# projection fields (reader screen/page/book, settings, playback.music, ui,
# capabilities, ...) participate in confirmation binding.
_CONFIRMATION_JITTER_PATHS = frozenset(
    {
        ("device", "audio_state"),
        ("device", "battery_percent"),
        ("playback", "tts"),
    }
)


def _sanitize_confirmation_state(node: Any, path: tuple[str, ...] = ()) -> Any:
    if isinstance(node, dict):
        cleaned: dict[str, Any] = {}
        for key in sorted(node, key=str):
            key_str = str(key)
            child_path = path + (key_str,)
            if child_path in _CONFIRMATION_JITTER_PATHS:
                continue
            cleaned[key_str] = _sanitize_confirmation_state(node[key], child_path)
        return cleaned
    if isinstance(node, (list, tuple)):
        return [_sanitize_confirmation_state(item, path) for item in node]
    return node


def _confirmation_projection(device: dict[str, Any]) -> tuple[dict[str, Any], str]:
    state = device.get("state")
    snapshot = _sanitize_confirmation_state(state if isinstance(state, dict) else {})
    assert isinstance(snapshot, dict)
    payload = json.dumps(snapshot, ensure_ascii=False, sort_keys=True, separators=(",", ":"), default=str)
    return snapshot, hashlib.sha256(payload.encode("utf-8")).hexdigest()


def _confirmation_changed_paths(before: Any, after: Any) -> list[str]:
    """Field paths that differ between two sanitized projections (no values)."""
    changed: list[str] = []

    def walk(left: Any, right: Any, path: str) -> None:
        if isinstance(left, dict) and isinstance(right, dict):
            for key in sorted(set(left) | set(right), key=str):
                key_str = str(key)
                child = f"{path}.{key_str}" if path else key_str
                if key not in left or key not in right:
                    changed.append(child)
                else:
                    walk(left[key], right[key], child)
            return
        if isinstance(left, list) and isinstance(right, list):
            if len(left) != len(right):
                changed.append(f"{path}[]" if path else "[]")
            for index, (a, b) in enumerate(zip(left, right)):
                walk(a, b, f"{path}[{index}]")
            return
        if left != right:
            changed.append(path or "$")

    walk(before, after, "")
    return sorted(changed)


class TwinService:
    def __init__(
        self,
        settings: Settings,
        store: TwinStore,
        intent_router: LlmIntentRouter | None = None,
    ) -> None:
        self.settings = settings
        self.store = store
        self.intent_router = intent_router if intent_router is not None else LlmIntentRouter(settings)
        self._connections: dict[str, TwinConnection] = {}
        self._waiters: dict[str, list[asyncio.Future[dict[str, Any]]]] = {}
        self._timeout_tasks: dict[str, asyncio.Task[None]] = {}
        self._shutting_down = False
        self.book_intent = BookIntent()
        self._catalog_staging: dict[str, list[dict[str, str]]] = {}
        self._pending_confirmations: dict[str, _PendingConfirmation] = {}
        self._cancel_generations: dict[str, int] = {}

    # ------------------------------------------------------------ connections
    @property
    def connection_count(self) -> int:
        return len(self._connections)

    def connected(self, device_id: str) -> bool:
        conn = self._connections.get(device_id)
        return conn is not None and not conn.closed

    async def connect(self, device_id: str, websocket: Any) -> TwinConnection:
        conn = TwinConnection(device_id, websocket)
        previous = self._connections.get(device_id)
        self._connections[device_id] = conn
        self.store.mark_online(device_id)
        self.store.audit("control.connected", device_id=device_id)
        log.info("twin control connected", extra={"deviceId": device_id})
        if previous is not None and previous is not conn:
            previous.send_nowait(
                control_protocol.protocol_error_event(
                    CommandErrorCode.BAD_PROTOCOL.value, "connection replaced by a newer control stream"
                )
            )
            await previous.close(code=1000, reason="replaced")
        # The device also sends an immediate snapshot; requesting one here
        # makes reconnect calibration explicit even if its first send raced.
        conn.send_nowait(control_protocol.request_snapshot("connect"))
        return conn

    async def disconnect(self, device_id: str, conn: TwinConnection) -> None:
        if self._connections.get(device_id) is not conn:
            return
        self._connections.pop(device_id, None)
        self.store.mark_offline(device_id)
        log.info("twin control disconnected", extra={"deviceId": device_id})
        # Commands in flight cannot be silently retried: the device may have
        # received the frame. Fail them honestly; the reconnect snapshot tells
        # the relay what actually happened on the reader.
        for command in self.store.pending_commands(device_id):
            self._cancel_timeout(command["command_id"])
            updated = self.store.update_command(
                command["command_id"],
                status="failed",
                error_code=CommandErrorCode.DEVICE_OFFLINE.value,
                error_message="device control connection closed",
                completed_at=time.time(),
                now=time.time(),
            )
            if updated is not None:
                self.store.audit(
                    "command.failed",
                    device_id=device_id,
                    command_id=command["command_id"],
                    task_id=command.get("task_id", ""),
                    request_id=command.get("request_id", ""),
                    detail={"code": "DEVICE_OFFLINE", "stage": "transport"},
                )
                self._notify(updated)

    # --------------------------------------------------------------- event rx
    def _stage_catalog(self, device_id: str, msg: CatalogChunk) -> dict[str, Any]:
        if msg.device_id and msg.device_id != device_id:
            raise TwinError(CommandErrorCode.DEVICE_NOT_ALLOWED.value, "event device_id does not match authenticated device")
        staged = [] if msg.offset == 0 else self._catalog_staging.pop(device_id, [])
        if len(staged) != msg.offset:  # a chunk went missing: wait for a restart
            return {"accepted": False, "reason": "catalog_gap"}
        staged += [book.model_dump() for book in msg.books]
        if len(staged) >= msg.total:
            self._catalog_staging.pop(device_id, None)
            self.store.save_catalog(device_id, staged)
            log.info("twin book catalog stored", extra={"deviceId": device_id, "books": len(staged)})
        else:
            self._catalog_staging[device_id] = staged
        return {"accepted": True}

    def _catalog(self, device_id: str) -> list[Book]:
        return [Book(b["path"], b.get("title", ""), b.get("author", "")) for b in self.store.get_catalog(device_id)]

    async def handle_event(self, device_id: str, msg: Any) -> Any:
        if isinstance(msg, CatalogChunk):
            return self._stage_catalog(device_id, msg)
        if isinstance(msg, (StateSnapshot, StateDelta, StateHeartbeat, DeviceCapabilities)):
            msg_device = getattr(msg, "device_id", "")
            if msg_device and msg_device != device_id:
                self.store.audit(
                    "control.device_mismatch",
                    device_id=device_id,
                    detail={"eventType": getattr(msg, "type", type(msg).__name__)},
                )
                raise TwinError(CommandErrorCode.DEVICE_NOT_ALLOWED.value, "event device_id does not match authenticated device")
            result = self.store.apply_event(device_id, msg)
            if result.get("request_snapshot"):
                conn = self._connections.get(device_id)
                if conn is not None:
                    conn.send_nowait(control_protocol.request_snapshot(str(result.get("reason") or "resync")))
            log.info(
                "twin state event",
                extra={
                    "deviceId": device_id,
                    "eventType": getattr(msg, "type", type(msg).__name__),
                    "accepted": result.get("accepted"),
                    "duplicate": result.get("duplicate"),
                    "reason": result.get("reason"),
                    "stateVersion": result.get("state_version"),
                    "bootId": result.get("boot_id"),
                },
            )
            return result

        if isinstance(msg, (CommandAccepted, CommandProgress, CommandResult, CommandRejected)):
            record = self.store.record_command_frame(device_id, msg)
            if record is None:
                self.store.audit(
                    "command.unknown_frame",
                    device_id=device_id,
                    command_id=getattr(msg, "command_id", ""),
                    detail={"frameType": getattr(msg, "type", "")},
                )
                log.warning(
                    "twin command frame for unknown command",
                    extra={"deviceId": device_id, "commandId": getattr(msg, "command_id", ""), "frameType": getattr(msg, "type", "")},
                )
                return None
            if record["status"] in TERMINAL_COMMAND_STATUSES:
                self._cancel_timeout(record["command_id"])
                self._notify(record)
            log.info(
                "twin command frame",
                extra={
                    "deviceId": device_id,
                    "commandId": record["command_id"],
                    "taskId": record.get("task_id", ""),
                    "status": record["status"],
                    "errorCode": record.get("error_code", ""),
                },
            )
            return record
        return None

    # -------------------------------------------------------------- submission
    async def submit_command(
        self,
        device_id: str,
        action: str,
        params: dict[str, Any] | None = None,
        *,
        command_id: str | None = None,
        task_id: str = "",
        request_id: str = "",
        expected_state_version: int | None = None,
        expires_in_ms: int | None = None,
        priority: str = "normal",
        requires_confirmation: bool = False,
        confirmed: bool = False,
        actor: str = "api",
        wait_ms: int = 0,
    ) -> dict[str, Any]:
        if not isinstance(device_id, str) or not device_id:
            raise TwinError(CommandErrorCode.BAD_PROTOCOL.value, "device_id is required", status=400)
        if command_id is None:
            command_id = control_protocol.new_id()
        if not isinstance(command_id, str) or not _CMD_ID_RE.fullmatch(command_id):
            raise TwinError(
                tool_registry.INVALID_PARAMS,
                "command_id must be 1..64 chars of letters, digits, _ . : -",
                status=400,
            )
        if not isinstance(task_id, str) or len(task_id) > 64:
            raise TwinError(tool_registry.INVALID_PARAMS, "task_id is too long", status=400)
        if not isinstance(request_id, str) or len(request_id) > 64:
            raise TwinError(tool_registry.INVALID_PARAMS, "request_id is too long", status=400)
        if not isinstance(priority, str) or priority not in _PRIORITIES:
            raise TwinError(tool_registry.INVALID_PARAMS, "priority must be low/normal/high/emergency", status=400)
        if params is None:
            params = {}
        if not isinstance(params, dict):
            raise TwinError(tool_registry.INVALID_PARAMS, "params must be an object", status=400)
        if not isinstance(requires_confirmation, bool) or not isinstance(confirmed, bool):
            raise TwinError(tool_registry.INVALID_PARAMS, "confirmation flags must be booleans", status=400)

        task_id = task_id or control_protocol.new_id()
        request_id = request_id or control_protocol.new_id()

        try:
            spec = tool_registry.get_tool(action)
        except ToolError as exc:
            self.store.audit(
                "command.validation_rejected",
                device_id=device_id,
                command_id=command_id,
                task_id=task_id,
                request_id=request_id,
                detail={"code": exc.code, "action": str(action)[:64]},
            )
            raise TwinError(exc.code, exc.message, status=_ERROR_STATUS.get(exc.code, 400),
                            command_id=command_id, request_id=request_id, task_id=task_id) from exc

        # Idempotency first: a retried command_id never creates or sends a
        # second execution, even if state has since moved. Parameters are
        # compared after per-tool normalization (so {} equals {count: 1} for
        # next/previous page) to recognize honest retries without letting a
        # conflicting payload borrow an old command id.
        existing = self.store.get_command(command_id)
        if existing is not None:
            if existing["device_id"] != device_id:
                raise TwinError(
                    tool_registry.INVALID_PARAMS,
                    "command_id already belongs to another device",
                    status=409,
                    command_id=command_id,
                    request_id=request_id,
                    task_id=task_id,
                )
            try:
                incoming_params = spec.validator(params)
            except ToolError as exc:
                raise TwinError(
                    exc.code,
                    exc.message,
                    status=_ERROR_STATUS.get(exc.code, 400),
                    command_id=command_id,
                    request_id=request_id,
                    task_id=task_id,
                ) from exc
            if existing["action"] != action or existing.get("params", {}) != incoming_params:
                raise TwinError(
                    CommandErrorCode.DUPLICATE_COMMAND.value,
                    "command_id was already used with a different action/params",
                    status=409,
                    command_id=command_id,
                    request_id=request_id,
                    task_id=task_id,
                )
            self.store.audit(
                "command.duplicate",
                device_id=device_id,
                command_id=command_id,
                task_id=existing.get("task_id", ""),
                request_id=request_id,
                detail={"action": action},
            )
            result = dict(existing)
            if wait_ms > 0 and result["status"] not in TERMINAL_COMMAND_STATUSES:
                result = await self.wait_for_command(command_id, wait_ms)
            result["duplicate"] = True
            return result

        need_confirm = bool(spec.requires_confirmation or requires_confirmation)
        if need_confirm and not confirmed:
            self.store.audit(
                "command.validation_rejected",
                device_id=device_id,
                command_id=command_id,
                task_id=task_id,
                request_id=request_id,
                detail={"code": tool_registry.CONFIRMATION_REQUIRED, "action": action},
            )
            raise TwinError(
                tool_registry.CONFIRMATION_REQUIRED,
                "command requires explicit confirmation",
                status=409,
                command_id=command_id,
                request_id=request_id,
                task_id=task_id,
            )

        conn = self._connections.get(device_id)
        if conn is None or conn.closed:
            self.store.audit(
                "command.validation_rejected",
                device_id=device_id,
                command_id=command_id,
                task_id=task_id,
                request_id=request_id,
                detail={"code": "DEVICE_OFFLINE", "action": action},
            )
            raise TwinError(
                CommandErrorCode.DEVICE_OFFLINE.value,
                "device control connection is offline",
                status=503,
                command_id=command_id,
                request_id=request_id,
                task_id=task_id,
            )

        device = self.store.get_device(device_id)
        try:
            validated = tool_registry.validate_command(
                action,
                params,
                device,
                expected_state_version=expected_state_version,
                confirmed=confirmed,
                default_expires_ms=self.settings.twin_default_expires_ms,
                max_expires_ms=self.settings.twin_max_expires_ms,
            )
        except ToolError as exc:
            self.store.audit(
                "command.validation_rejected",
                device_id=device_id,
                command_id=command_id,
                task_id=task_id,
                request_id=request_id,
                detail={"code": exc.code, "action": action},
            )
            raise TwinError(exc.code, exc.message, status=_ERROR_STATUS.get(exc.code, 409),
                            command_id=command_id, request_id=request_id, task_id=task_id) from exc

        # Per-parameter confirmation policy (e.g. sensitive settings keys) is
        # evaluated on the normalized params before any command is persisted.
        need_confirm = bool(validated.get("requires_confirmation") or requires_confirmation)
        if need_confirm and not confirmed:
            self.store.audit(
                "command.validation_rejected",
                device_id=device_id,
                command_id=command_id,
                task_id=task_id,
                request_id=request_id,
                detail={"code": tool_registry.CONFIRMATION_REQUIRED, "action": action},
            )
            raise TwinError(
                tool_registry.CONFIRMATION_REQUIRED,
                "command requires explicit confirmation",
                status=409,
                command_id=command_id,
                request_id=request_id,
                task_id=task_id,
            )

        # Expiry override validation (the per-tool default is already bounded).
        if expires_in_ms is None:
            expires_ms = min(int(spec.default_expires_ms or self.settings.twin_default_expires_ms),
                             int(self.settings.twin_max_expires_ms))
        else:
            if isinstance(expires_in_ms, bool) or not isinstance(expires_in_ms, int):
                raise TwinError(tool_registry.INVALID_PARAMS, "expires_in_ms must be an integer", status=400,
                                command_id=command_id, request_id=request_id, task_id=task_id)
            if expires_in_ms < 100 or expires_in_ms > int(self.settings.twin_max_expires_ms):
                raise TwinError(
                    tool_registry.INVALID_PARAMS,
                    f"expires_in_ms must be 100..{self.settings.twin_max_expires_ms}",
                    status=400,
                    command_id=command_id,
                    request_id=request_id,
                    task_id=task_id,
                )
            expires_ms = int(expires_in_ms)

        now = time.time()
        # State precondition for the device. Emergency stop / read-only probe
        # skip the freshness requirement in ToolRegistry; they still carry the
        # current version when known, and the device ignores it for stop.
        if expected_state_version is not None:
            expected_version = int(expected_state_version)
        elif device is not None and device.get("state"):
            expected_version = int(device.get("state_version", 0))
        else:
            expected_version = 0
        if spec.emergency and priority == "normal":
            priority = "emergency"
        deadline = now + (expires_ms + int(self.settings.twin_result_grace_ms)) / 1000.0
        record = self.store.create_command(
            {
                "command_id": command_id,
                "device_id": device_id,
                "task_id": task_id,
                "request_id": request_id,
                "action": action,
                "params": validated["params"],
                "status": "pending",
                "risk": validated["risk"],
                "priority": priority,
                "requires_confirmation": need_confirm,
                "actor": actor[:32],
                "created_at": now,
                "updated_at": now,
                "expires_at": deadline,
            }
        )
        self.store.audit(
            "command.created",
            device_id=device_id,
            command_id=command_id,
            task_id=task_id,
            request_id=request_id,
            boot_id=str((device or {}).get("boot_id", "")),
            state_version=expected_version,
            detail={"action": action, "risk": validated["risk"], "priority": priority,
                    "expiresInMs": expires_ms, "actor": actor[:32]},
        )
        log.info(
            "twin command created",
            extra={
                "deviceId": device_id,
                "commandId": command_id,
                "taskId": task_id,
                "requestId": request_id,
                "action": action,
                "risk": validated["risk"],
                "expectedStateVersion": expected_version,
                "expiresInMs": expires_ms,
            },
        )
        frame = control_protocol.command_request(
            command_id=command_id,
            task_id=task_id,
            device_id=device_id,
            boot_id=str((device or {}).get("boot_id", "")),
            expected_state_version=expected_version,
            action=action,
            params=validated["params"],
            expires_in_ms=expires_ms,
            priority=priority,
            # Confirmation is enforced relay-side; the firmware executor treats
            # requires_confirmation=true as a refusal (CONFIRMATION_REQUIRED),
            # not as a UI prompt, so a confirmed command must not carry it.
            requires_confirmation=False,
        )
        if not conn.send_nowait(frame):
            failed = self.store.update_command(
                command_id,
                status="failed",
                error_code=CommandErrorCode.DEVICE_OFFLINE.value,
                error_message="control connection cannot send",
                completed_at=time.time(),
                now=time.time(),
            )
            self.store.audit(
                "command.send_failed",
                device_id=device_id,
                command_id=command_id,
                task_id=task_id,
                request_id=request_id,
                detail={"code": "DEVICE_OFFLINE"},
            )
            if failed is not None:
                self._notify(failed)
                raise TwinError(
                    CommandErrorCode.DEVICE_OFFLINE.value,
                    "device control connection cannot send",
                    status=503,
                    command_id=command_id,
                    request_id=request_id,
                    task_id=task_id,
                )
            raise TwinError(CommandErrorCode.INTERNAL_ERROR.value, "command send failed", status=500,
                            command_id=command_id, request_id=request_id, task_id=task_id)

        record = self.store.update_command(command_id, status="sent", now=time.time()) or record
        self.store.audit(
            "command.sent",
            device_id=device_id,
            command_id=command_id,
            task_id=task_id,
            request_id=request_id,
            boot_id=str((device or {}).get("boot_id", "")),
            state_version=expected_version,
            detail={"requiresConfirmation": need_confirm, "confirmed": bool(confirmed)},
        )
        self._schedule_timeout(command_id, deadline)
        if wait_ms and wait_ms > 0:
            record = await self.wait_for_command(command_id, min(int(wait_ms), 60000))
        return record

    # ------------------------------------------------------------ command wait
    async def wait_for_command(self, command_id: str, wait_ms: int = 5000) -> dict[str, Any]:
        record = self.store.get_command(command_id)
        if record is None:
            raise TwinError("UNKNOWN_COMMAND", "command not found", status=404, command_id=command_id)
        if record["status"] in TERMINAL_COMMAND_STATUSES:
            return record
        loop = asyncio.get_running_loop()
        future: asyncio.Future[dict[str, Any]] = loop.create_future()
        self._waiters.setdefault(command_id, []).append(future)
        try:
            return await asyncio.wait_for(future, timeout=max(0, int(wait_ms)) / 1000.0)
        except asyncio.TimeoutError:
            return self.store.get_command(command_id) or record
        finally:
            waiters = self._waiters.get(command_id)
            if waiters and future in waiters:
                waiters.remove(future)
                if not waiters:
                    self._waiters.pop(command_id, None)

    def _notify(self, record: dict[str, Any] | None) -> None:
        if record is None or record.get("status") not in TERMINAL_COMMAND_STATUSES:
            return
        waiters = self._waiters.pop(record["command_id"], [])
        for future in waiters:
            if not future.done():
                future.set_result(record)

    # ---------------------------------------------------------------- timeouts
    def _schedule_timeout(self, command_id: str, deadline: float) -> None:
        old = self._timeout_tasks.pop(command_id, None)
        if old is not None and not old.done():
            old.cancel()
        try:
            task = asyncio.create_task(self._timeout_command(command_id, deadline))
        except RuntimeError:
            return
        self._timeout_tasks[command_id] = task

    def _cancel_timeout(self, command_id: str) -> None:
        task = self._timeout_tasks.pop(command_id, None)
        if task is not None and not task.done() and task is not asyncio.current_task():
            task.cancel()

    async def _timeout_command(self, command_id: str, deadline: float) -> None:
        try:
            delay = deadline - time.time()
            if delay > 0:
                await asyncio.sleep(delay)
        except asyncio.CancelledError:
            return
        self._timeout_tasks.pop(command_id, None)
        if self._shutting_down:
            return
        record = self.store.get_command(command_id)
        if record is None or record["status"] in TERMINAL_COMMAND_STATUSES:
            return
        now = time.time()
        updated = self.store.update_command(
            command_id,
            status="timeout",
            error_code=CommandErrorCode.TIMEOUT.value,
            error_message="device did not return a result before timeout",
            completed_at=now,
            now=now,
        )
        if updated is not None:
            self.store.audit(
                "command.timeout",
                device_id=updated["device_id"],
                command_id=command_id,
                task_id=updated.get("task_id", ""),
                request_id=updated.get("request_id", ""),
                detail={"action": updated.get("action", "")},
            )
            log.warning(
                "twin command timed out",
                extra={
                    "deviceId": updated["device_id"],
                    "commandId": command_id,
                    "taskId": updated.get("task_id", ""),
                    "action": updated.get("action", ""),
                    "lastStatus": record["status"],
                },
            )
            self._notify(updated)

    # ------------------------------------------------------------- cancellation
    def _cancel_generation(self, device_id: str) -> int:
        return self._cancel_generations.get(device_id, 0)

    def _bump_cancel_generation(self, device_id: str) -> int:
        generation = self._cancel_generation(device_id) + 1
        self._cancel_generations[device_id] = generation
        return generation

    async def cancel_command(
        self,
        device_id: str,
        command_id: str,
        reason: str = "user_cancel",
        *,
        bump_generation: bool = True,
    ) -> dict[str, Any]:
        record = self.store.get_command(command_id)
        if record is None or record["device_id"] != device_id:
            raise TwinError("UNKNOWN_COMMAND", "command not found", status=404, command_id=command_id)
        if record["status"] in TERMINAL_COMMAND_STATUSES:
            return record
        if bump_generation:
            self._bump_cancel_generation(device_id)
        now = time.time()
        conn = self._connections.get(device_id)
        if conn is None or conn.closed:
            updated = self.store.update_command(
                command_id,
                status="cancelled",
                error_code=CommandErrorCode.CANCELLED.value,
                error_message="cancelled while device offline",
                completed_at=now,
                now=now,
            )
            self._cancel_timeout(command_id)
            if updated is not None:
                self.store.audit(
                    "command.cancelled",
                    device_id=device_id,
                    command_id=command_id,
                    task_id=record.get("task_id", ""),
                    request_id=record.get("request_id", ""),
                    detail={"reason": reason[:64], "stage": "relay"},
                )
                self._notify(updated)
            return updated or record
        frame = control_protocol.command_cancel(command_id, reason[:64] or "user_cancel")
        if not conn.send_nowait(frame):
            raise TwinError(
                CommandErrorCode.DEVICE_OFFLINE.value,
                "cannot send cancel; control connection queue unavailable",
                status=503,
                command_id=command_id,
            )
        updated = self.store.update_command(command_id, status="cancel_requested", now=now) or record
        self.store.audit(
            "command.cancel_requested",
            device_id=device_id,
            command_id=command_id,
            task_id=record.get("task_id", ""),
            request_id=record.get("request_id", ""),
            detail={"reason": reason[:64]},
        )
        return updated

    async def cancel_all_commands(
        self,
        device_id: str,
        reason: str = "user_cancel",
        *,
        skip_actions: set[str] | None = None,
        bump_generation: bool = True,
    ) -> list[dict[str, Any]]:
        if bump_generation:
            # Bump even when no command is currently pending: a multi-step
            # voice plan is between steps and must not start its next one.
            self._bump_cancel_generation(device_id)
        skip = skip_actions or set()
        results: list[dict[str, Any]] = []
        for command in self.store.pending_commands(device_id):
            if command.get("action") in skip:
                continue
            try:
                results.append(
                    await self.cancel_command(
                        device_id, command["command_id"], reason, bump_generation=False
                    )
                )
            except TwinError as exc:
                log.warning(
                    "twin cancel failed",
                    extra={"deviceId": device_id, "commandId": command["command_id"], "code": exc.code},
                )
        return results

    # -------------------------------------------------------------- voice path
    async def handle_voice_transcript(self, device_id: str, text: str) -> str | None:
        """Compatibility wrapper returning only the spoken reply."""
        return (await self.handle_voice_turn(device_id, text)).reply

    async def handle_voice_turn(self, device_id: str, text: str) -> VoiceTurnResult:
        """Voice fast path: transcript -> validated plan -> device -> reply.

        A short utterance may name several ordered goals ("停止朗读，然后翻到
        第 5 页"). Each step is a strictly validated twin command that waits for
        the device's own result before the next step starts. Sensitive actions
        are staged first and only execute after an explicit spoken confirmation
        against an unchanged boot id and stable projection digest (jitter-only
        fields such as audio_state/battery/tts are excluded). The reply is
        built from real device results, never from the transcript alone.
        ``follow_up`` marks prompts that need another spoken answer."""
        text = sanitize_transcript(text)
        pending = self._pending_confirmations.get(device_id)
        if pending is not None:
            now = time.monotonic()
            phrase = parse_confirmation_reply(text)
            if now > pending.expires_at:
                self._pending_confirmations.pop(device_id, None)
                self.store.audit(
                    "voice.confirmation_expired",
                    device_id=device_id,
                    task_id=pending.task_id,
                    boot_id=pending.boot_id,
                    state_version=pending.state_version,
                    detail={"actions": [step.action for step in pending.plan]},
                )
                if phrase == "confirm":
                    return VoiceTurnResult("确认已过期，请重新说出指令。")
                if phrase == "cancel":
                    return VoiceTurnResult("已取消。")
            elif phrase == "confirm":
                self._pending_confirmations.pop(device_id, None)
                return VoiceTurnResult(await self._confirm_pending(device_id, pending))
            elif phrase == "cancel":
                self._pending_confirmations.pop(device_id, None)
                self.store.audit(
                    "voice.confirmation_cancelled",
                    device_id=device_id,
                    task_id=pending.task_id,
                    boot_id=pending.boot_id,
                    state_version=pending.state_version,
                    detail={"actions": [step.action for step in pending.plan]},
                )
                return VoiceTurnResult(await self._cancel_pending(device_id, pending))
            elif transcript_is_low_quality(text):
                return VoiceTurnResult("没有听清，请说确认或取消。", True)
            else:
                self._pending_confirmations.pop(device_id, None)
                self.store.audit(
                    "voice.confirmation_superseded",
                    device_id=device_id,
                    task_id=pending.task_id,
                    boot_id=pending.boot_id,
                    state_version=pending.state_version,
                    detail={"actions": [step.action for step in pending.plan]},
                )

        plan = parse_voice_plan(text)
        if not plan:
            if is_explicit_confirmation(text):
                return VoiceTurnResult("当前没有等待确认的操作。")
            if transcript_is_low_quality(text):
                # Observable-signal clarification: do not spend an LLM call or
                # execute anything on empty/filler/repeated-noise transcripts.
                self.store.audit(
                    "voice.clarification",
                    device_id=device_id,
                    detail={"reason": "low_quality"},
                )
                return VoiceTurnResult(LOW_QUALITY_CLARIFY_REPLY, True)
        books = self._catalog(device_id)
        # Book requests are resolved against the real catalog before any LLM call.
        outcome = self.book_intent.interpret(device_id, text, books, plan)
        if outcome is not None:
            if outcome.reply is not None:
                return VoiceTurnResult(outcome.reply, outcome.follow_up)
            plan = outcome.plan
        if not plan:
            # Exact phrase tables missed: let the LLM propose a structured plan
            # (or a clarification / plain chat), then validate every step in
            # the deterministic gate before touching the device.
            decision = await self.intent_router.resolve(
                text, self.store.get_device(device_id), book_titles=[b.title for b in books]
            )
            if decision is None or decision.kind == "chat":
                return VoiceTurnResult()
            if decision.kind == "clarify":
                return VoiceTurnResult(decision.reply, True)
            if decision.kind != "control" or not decision.steps:
                return VoiceTurnResult()
            plan = list(decision.steps)
            routed = self.book_intent.resolve_plan(device_id, plan, books)
            if routed is not None:
                if routed.reply is not None:
                    return VoiceTurnResult(routed.reply, routed.follow_up)
                plan = routed.plan
        if any(self._step_requires_confirmation(step) for step in plan):
            return await self._stage_confirmation(device_id, plan)
        return VoiceTurnResult(await self._execute_voice_plan(device_id, plan))

    def _step_requires_confirmation(self, step: VoiceCommand) -> bool:
        if step.kind in ("stop", "cancel"):
            return False
        try:
            spec = tool_registry.get_tool(step.action)
        except ToolError:
            return False
        return tool_registry.command_requires_confirmation(step.action, step.params, spec=spec)

    def _step_needs_fresh_state(self, step: VoiceCommand) -> bool:
        if step.kind in ("stop", "cancel") or step.action == "settings.adjust":
            return False
        try:
            return bool(tool_registry.get_tool(step.action).requires_fresh_state)
        except ToolError:
            return False

    async def _wait_voice_ready(self, device_id: str, *, needs_state: bool) -> str | None:
        """Bounded wait for a known device's control link / fresh projection.

        A device the relay has never seen fails immediately (no artificial
        delay for offline/unpaired tests). A known device whose link is
        reconnecting or whose state is waiting for a snapshot gets a short
        bounded wait before an honest offline/stale reply.
        """
        if self.store.get_device(device_id) is None:
            return CommandErrorCode.DEVICE_OFFLINE.value
        wait_ms = int(self.settings.twin_control_ready_wait_ms)
        loop = asyncio.get_running_loop()
        started = loop.time()
        deadline = started + max(0, wait_ms) / 1000.0
        while True:
            conn = self._connections.get(device_id)
            connected = conn is not None and not conn.closed
            device = self.store.get_device(device_id)
            state_ready = (
                not needs_state
                or (
                    device is not None
                    and bool(device.get("online"))
                    and device.get("freshness") == "fresh"
                )
            )
            if connected and state_ready:
                waited_ms = int((loop.time() - started) * 1000)
                if waited_ms >= 20:
                    self.store.audit(
                        "voice.readiness_recovered",
                        device_id=device_id,
                        detail={"waitMs": waited_ms, "needsState": needs_state},
                    )
                return None
            now = loop.time()
            if now >= deadline:
                code = (
                    CommandErrorCode.DEVICE_OFFLINE.value
                    if not connected
                    else tool_registry.STALE_STATE
                )
                self.store.audit(
                    "voice.readiness_timeout",
                    device_id=device_id,
                    detail={
                        "code": code,
                        "waitMs": wait_ms,
                        "needsState": needs_state,
                    },
                )
                log.warning(
                    "voice readiness wait timed out",
                    extra={"deviceId": device_id, "code": code, "needsState": needs_state},
                )
                return code
            await asyncio.sleep(0.02)

    @staticmethod
    def _confirmation_prompt(plan: list[VoiceCommand]) -> str:
        labels: list[str] = []
        for step in plan:
            label = _voice_action_text(step)
            if label and label not in labels:
                labels.append(label)
        action_text = "、".join(labels) if labels else "该操作"
        return f"要{action_text}吗？请说“确认”或“取消”。"

    async def _stage_confirmation(self, device_id: str, plan: list[VoiceCommand]) -> VoiceTurnResult:
        needs_state = any(self._step_needs_fresh_state(step) for step in plan)
        code = await self._wait_voice_ready(device_id, needs_state=needs_state)
        if code is not None:
            return VoiceTurnResult(_voice_error_reply(code, plan[0]))
        device = self.store.get_device(device_id)
        normalized: list[VoiceCommand] = []
        for step in plan:
            if step.kind in ("stop", "cancel") or step.action == "settings.adjust":
                normalized.append(step)
                continue
            try:
                validated = tool_registry.validate_command(
                    step.action,
                    step.params,
                    device,
                    confirmed=True,
                    default_expires_ms=self.settings.twin_default_expires_ms,
                    max_expires_ms=self.settings.twin_max_expires_ms,
                )
            except ToolError as exc:
                return VoiceTurnResult(_voice_error_reply(exc.code, step))
            normalized.append(VoiceCommand(validated["action"], validated["params"], step.kind))
        now = time.monotonic()
        ttl = float(self.settings.twin_confirmation_ttl_seconds)
        snapshot, projection_hash = _confirmation_projection(device or {})
        pending = _PendingConfirmation(
            plan=normalized,
            created_at=now,
            expires_at=now + ttl,
            boot_id=str((device or {}).get("boot_id", "")),
            state_version=int((device or {}).get("state_version", 0) or 0),
            projection_hash=projection_hash,
            projection_snapshot=snapshot,
            task_id=control_protocol.new_id(),
        )
        self._pending_confirmations[device_id] = pending
        self.store.audit(
            "voice.confirmation_required",
            device_id=device_id,
            task_id=pending.task_id,
            boot_id=pending.boot_id,
            state_version=pending.state_version,
            detail={
                "actions": [step.action for step in normalized],
                "ttlSeconds": ttl,
                "projectionHash": pending.projection_hash,
            },
        )
        log.info(
            "voice confirmation staged",
            extra={
                "deviceId": device_id,
                "taskId": pending.task_id,
                "actions": [step.action for step in normalized],
            },
        )
        return VoiceTurnResult(self._confirmation_prompt(normalized), True)

    async def _confirm_pending(self, device_id: str, pending: _PendingConfirmation) -> str:
        needs_state = any(self._step_needs_fresh_state(step) for step in pending.plan)
        code = await self._wait_voice_ready(device_id, needs_state=needs_state)
        if code is not None:
            self.store.audit(
                "voice.confirmation_unavailable",
                device_id=device_id,
                task_id=pending.task_id,
                boot_id=pending.boot_id,
                state_version=pending.state_version,
                detail={"code": code, "actions": [step.action for step in pending.plan]},
            )
            return _voice_error_reply(code, pending.plan[0])
        device = self.store.get_device(device_id) or {}
        current_boot = str(device.get("boot_id", ""))
        try:
            current_version = int(device.get("state_version", 0) or 0)
        except (TypeError, ValueError):
            current_version = -1
        current_snapshot, current_hash = _confirmation_projection(device)
        if current_boot != pending.boot_id or current_hash != pending.projection_hash:
            changed_paths = _confirmation_changed_paths(pending.projection_snapshot, current_snapshot)
            self.store.audit(
                "voice.confirmation_stale",
                device_id=device_id,
                task_id=pending.task_id,
                boot_id=current_boot,
                state_version=current_version,
                detail={
                    "expectedBootId": pending.boot_id,
                    "expectedStateVersion": pending.state_version,
                    "expectedProjectionHash": pending.projection_hash,
                    "currentProjectionHash": current_hash,
                    "changedPaths": changed_paths[:24],
                    "actions": [step.action for step in pending.plan],
                },
            )
            log.info(
                "voice confirmation stale",
                extra={
                    "deviceId": device_id,
                    "taskId": pending.task_id,
                    "changedPaths": changed_paths[:24],
                },
            )
            return "设备状态已变化，请重新说出指令。"
        self.store.audit(
            "voice.confirmation_confirmed",
            device_id=device_id,
            task_id=pending.task_id,
            boot_id=pending.boot_id,
            state_version=pending.state_version,
            detail={
                "actions": [step.action for step in pending.plan],
                "projectionHash": pending.projection_hash,
            },
        )
        log.info(
            "voice confirmation accepted",
            extra={
                "deviceId": device_id,
                "taskId": pending.task_id,
                "actions": [step.action for step in pending.plan],
            },
        )
        return await self._execute_voice_plan(
            device_id, pending.plan, confirmed=True, task_id=pending.task_id
        )

    async def _cancel_pending(self, device_id: str, pending: _PendingConfirmation) -> str:
        # Clear the staged plan and apply the same stop/cancel path as any
        # other voice cancellation (cancels in-flight commands, stops TTS).
        reply = await self._execute_voice_plan(
            device_id, [VoiceCommand("tts.stop", {}, "cancel")]
        )
        if not reply:
            return "已取消。"
        if "未就绪" in reply:
            return "已取消。"
        return reply

    async def _execute_voice_plan(
        self,
        device_id: str,
        plan: list[VoiceCommand],
        *,
        confirmed: bool = False,
        task_id: str | None = None,
    ) -> str:
        if task_id is None:
            task_id = control_protocol.new_id()
        # A standalone stop/cancel interrupts any other multi-step voice plan.
        # A compound plan that merely starts with stop ("停止朗读，然后翻页")
        # must keep its own generation so its later steps still run.
        if len(plan) == 1 and plan[0].kind in ("stop", "cancel"):
            self._bump_cancel_generation(device_id)
        generation = self._cancel_generation(device_id)
        replies: list[str] = []
        previous: tuple[VoiceCommand, int, str, dict[str, Any] | None] | None = None
        for index, parsed in enumerate(plan):
            if self._cancel_generation(device_id) != generation:
                self.store.audit(
                    "voice.plan_cancelled",
                    device_id=device_id,
                    task_id=task_id,
                    detail={"atStep": index, "actions": [step.action for step in plan]},
                )
                replies.append("已取消。")
                return "".join(replies)
            if index > 0 and previous is not None:
                await self._wait_for_voice_state_settle(device_id, *previous)
            if self._cancel_generation(device_id) != generation:
                self.store.audit(
                    "voice.plan_cancelled",
                    device_id=device_id,
                    task_id=task_id,
                    detail={"atStep": index, "actions": [step.action for step in plan]},
                )
                replies.append("已取消。")
                return "".join(replies)
            code = await self._wait_voice_ready(
                device_id, needs_state=self._step_needs_fresh_state(parsed)
            )
            if code is not None:
                if parsed.kind in ("stop", "cancel") and code == CommandErrorCode.DEVICE_OFFLINE.value:
                    reply = "设备控制连接未就绪，停止命令未送达。"
                else:
                    reply = _voice_error_reply(code, parsed)
                replies.append(reply)
                if index > 0 and index + 1 < len(plan):
                    return "".join(replies) + "后续步骤未执行。"
                return "".join(replies)
            before_version, before_tts = self._voice_projection_sync(device_id)
            reply, failed, record = await self._run_voice_step(
                device_id, parsed, task_id, confirmed=confirmed
            )
            previous = (parsed, before_version, before_tts, record)
            replies.append(reply)
            if failed:
                if index > 0 and index + 1 < len(plan):
                    return "".join(replies) + "后续步骤未执行。"
                return "".join(replies)
        return "".join(replies)

    def _voice_projection_sync(self, device_id: str) -> tuple[int, str]:
        device = self.store.get_device(device_id) or {}
        state = device.get("state") if isinstance(device.get("state"), dict) else {}
        playback = state.get("playback") if isinstance(state.get("playback"), dict) else {}
        try:
            version = int(device.get("state_version") or 0)
        except (TypeError, ValueError):
            version = 0
        return version, str(playback.get("tts") or "")

    async def _wait_for_voice_state_settle(
        self,
        device_id: str,
        previous: VoiceCommand,
        before_version: int,
        before_tts: str,
        record: dict[str, Any] | None,
        *,
        timeout: float | None = None,
    ) -> None:
        """Let the relay projection catch up with a step before the next one.

        The device sends ``command.result`` before the matching ``state.delta``
        in the same poll (stop releases playback immediately; navigation reports
        the target page before publishing the delta). A multi-step voice plan
        must not build the next command from the stale projection/state_version.
        """
        completed = 0
        if isinstance(record, dict):
            raw = record.get("completed_state_version")
            if isinstance(raw, int) and not isinstance(raw, bool):
                completed = raw
        if previous.action == "tts.stop":
            if before_tts != "speaking":
                return
        elif previous.action in ("media.play", "app.open_book"):
            # media.play / app.open_book return their resolution result
            # immediately (track title or book title, index/count). The actual
            # screen transition is deferred until the Voice overlay closes
            # after the spoken reply, so waiting for a new state version here
            # would always stall until timeout.
            return
        elif previous.action in ("ui.list", "settings.list", "settings.get"):
            # Read-only probes never change the projection/state version.
            return
        elif previous.action == "settings.set" and isinstance(record, dict):
            # A no-op set (already at the requested value) emits no delta.
            if _record_result(record).get("changed") is False:
                return
        elif previous.action in (
            "reader.next_page",
            "reader.previous_page",
            "reader.goto_page",
        ) and completed <= before_version:
            # Navigation results carry the already-bumped target version;
            # nothing else to wait for if the version did not move.
            return
        limit = self.settings.twin_voice_command_wait_ms / 1000.0 if timeout is None else timeout
        deadline = asyncio.get_running_loop().time() + max(0.05, min(2.0, limit))
        while True:
            current_version, current_tts = self._voice_projection_sync(device_id)
            if previous.action == "tts.stop":
                if current_tts != "speaking" and current_version > before_version:
                    return
            elif completed > before_version:
                if current_version >= completed:
                    return
            elif current_version > before_version:
                return
            if asyncio.get_running_loop().time() >= deadline:
                return
            await asyncio.sleep(0.02)

    async def _run_voice_step(
        self,
        device_id: str,
        parsed: VoiceCommand,
        task_id: str,
        *,
        confirmed: bool = False,
    ) -> tuple[str, bool, dict[str, Any] | None]:
        """Execute one validated voice step. Returns (spoken reply, failed, record)."""
        if parsed.kind in ("stop", "cancel"):
            try:
                await self.cancel_all_commands(
                    device_id,
                    reason=f"voice_{parsed.kind}",
                    skip_actions={"tts.stop"},
                    bump_generation=False,
                )
            except Exception:
                log.warning("twin voice cancel-all failed", extra={"deviceId": device_id})
            stop_reply = "已取消。" if parsed.kind == "cancel" else "已停止。"
            try:
                record = await self.submit_command(
                    device_id,
                    "tts.stop",
                    {},
                    task_id=task_id,
                    actor="voice",
                    priority="emergency",
                    confirmed=confirmed,
                    wait_ms=min(1500, int(self.settings.twin_voice_command_wait_ms)),
                )
            except TwinError as exc:
                if exc.code == CommandErrorCode.DEVICE_OFFLINE.value:
                    return "设备控制连接未就绪，停止命令未送达。", True, None
                return _voice_error_reply(exc.code, parsed), True, None
            if record["status"] in ("accepted", "executing", "pending", "sent", "cancel_requested"):
                return stop_reply + "停止请求已发送。", False, record
            if record["status"] in ("failed", "rejected", "timeout"):
                return "停止请求未得到设备确认。", True, record
            return stop_reply, False, record

        if parsed.kind == "settings.adjust":
            resolved, error_reply, error_record = await self._resolve_setting_adjust(
                device_id, parsed, task_id, confirmed=confirmed
            )
            if resolved is None:
                return error_reply, True, error_record
            parsed = resolved

        try:
            record = await self.submit_command(
                device_id,
                parsed.action,
                parsed.params,
                task_id=task_id,
                actor="voice",
                confirmed=confirmed,
                wait_ms=int(self.settings.twin_voice_command_wait_ms),
            )
        except TwinError as exc:
            return _voice_error_reply(exc.code, parsed), True, None
        if record["status"] == "succeeded":
            return _voice_success_reply(parsed, record, self.store.get_device(device_id)), False, record
        if record["status"] in ("pending", "sent", "accepted", "executing", "cancel_requested"):
            return f"{_voice_action_text(parsed)}指令已发送，设备尚未确认。", True, record
        code = record.get("error_code") or ""
        return _voice_error_reply(code, parsed, record), True, record

    async def _resolve_setting_adjust(
        self,
        device_id: str,
        parsed: VoiceCommand,
        task_id: str,
        *,
        confirmed: bool = False,
    ) -> tuple[VoiceCommand | None, str, dict[str, Any] | None]:
        """Resolve a relative settings step (volume/font size) via settings.get.

        The relative request has no fixed target value, so the relay reads the
        current value/range from the device, clamps the new value and turns the
        step into a concrete settings.set before submitting it."""
        key = str(parsed.params.get("key") or "")
        delta = parsed.params.get("delta")
        if not key or not _strict_int(delta) or delta == 0:
            return None, "无法调整该设置。", None
        get_cmd = VoiceCommand("settings.get", {"key": key}, "settings.get")
        try:
            record = await self.submit_command(
                device_id,
                "settings.get",
                {"key": key},
                task_id=task_id,
                actor="voice",
                confirmed=confirmed,
                wait_ms=int(self.settings.twin_voice_command_wait_ms),
            )
        except TwinError as exc:
            return None, _voice_error_reply(exc.code, get_cmd), None
        if record["status"] != "succeeded":
            code = record.get("error_code") or ""
            return None, _voice_error_reply(code, get_cmd, record), record
        result = _record_result(record)
        current = result.get("value")
        stype = result.get("type")
        if not _strict_int(current):
            return None, "该设置不支持加大或减小。", record
        if stype == "enum":
            count = result.get("option_count") if _strict_int(result.get("option_count")) else None
            if count is None or count <= 0:
                options = result.get("options")
                count = len(options) if isinstance(options, list) else 0
            if count <= 0:
                return None, "该设置不支持加大或减小。", record
            next_value = min(max(current + int(delta), 0), count - 1)
        elif stype == "value":
            lo = result.get("min") if _strict_int(result.get("min")) else None
            hi = result.get("max") if _strict_int(result.get("max")) else None
            next_value = current + int(delta)
            if lo is not None:
                next_value = max(next_value, lo)
            if hi is not None:
                next_value = min(next_value, hi)
        else:
            return None, "该设置不支持加大或减小。", record
        return VoiceCommand("settings.set", {"key": key, "value": next_value}, "settings.set"), "", record

    # ---------------------------------------------------------------- shutdown
    async def shutdown(self) -> None:
        self._shutting_down = True
        for task in list(self._timeout_tasks.values()):
            task.cancel()
        if self._timeout_tasks:
            await asyncio.gather(*self._timeout_tasks.values(), return_exceptions=True)
        self._timeout_tasks.clear()
        for waiters in list(self._waiters.values()):
            for future in waiters:
                if not future.done():
                    future.cancel()
        self._waiters.clear()
        self._pending_confirmations.clear()
        self._cancel_generations.clear()
        for device_id, conn in list(self._connections.items()):
            try:
                await conn.close(code=1001, reason="server_shutdown")
            except Exception:
                pass
            try:
                await conn.stop()
            except Exception:
                pass
            try:
                self.store.mark_offline(device_id)
            except Exception:
                pass
        self._connections.clear()


_VOICE_ACTION_TEXT: dict[str, str] = {
    "app.open_calendar": "打开万年历",
    "app.go_home": "返回首页",
    "app.open_settings": "打开系统设置",
    "app.open_files": "打开浏览文件",
    "app.open_recents": "打开最近书籍",
    "app.open_review": "打开生字词",
    "app.open_management": "打开阅读管理",
    "app.open_weread": "打开微信读书",
    "app.open_markets": "打开市场行情",
    "app.open_ai": "打开 AI 助手",
    "app.open_voice": "打开语音助手",
    "app.open_multimedia": "打开多媒体",
    "app.open_transfer": "打开文件传输",
    "app.open_pigeon": "打开飞鸽传书",
    "app.open_book": "打开书籍",
    "media.play": "播放推荐歌曲",
    "reader.open_menu": "打开阅读菜单",
    "reader.open_chapters": "打开选择章节",
    "reader.open_footnotes": "打开脚注",
    "reader.open_bookmarks": "打开书签",
    "reader.toggle_bookmark": "切换书签",
    "reader.open_ask_ai": "打开 AI书童",
    "reader.open_chapter_summary": "打开章节摘要",
    "reader.open_book_intro": "打开全书导读",
    "reader.start_read_aloud": "打开朗读模式",
    "reader.open_voice_note": "打开语音书签",
    "reader.open_dictionary": "打开查字典",
    "reader.open_progress": "打开跳转到 %",
    "reader.open_qr": "打开以二维码显示本页",
    "reader.open_ruled_lines": "打开行下虚线设置",
    "reader.open_settings": "打开阅读设置",
    "reader.open_sync": "打开同步进度",
    "reader.open_focus_timer": "打开专注计时",
    "reader.end_focus_timer": "结束专注",
    "reader.rotate_screen": "切换阅读方向",
    "reader.toggle_auto_page_turn": "切换自动翻页（每分钟页数）",
    "reader.take_screenshot": "截图",
    "reader.delete_cache": "删除书籍缓存",
    "ui.list": "读取菜单",
    "settings.list": "读取设置列表",
    "settings.get": "读取设置",
    "ui.back": "返回上一级",
}

_UI_OPEN_LABELS: dict[str, str] = {
    "home": "首页",
    "go_home": "首页",
    "app.go_home": "首页",
    "settings": "系统设置",
    "app.open_settings": "系统设置",
    "settings.display": "显示设置",
    "settings.reader": "阅读设置",
    "settings.controls": "按键设置",
    "settings.system": "系统设置",
    "files": "浏览文件",
    "file_browser": "浏览文件",
    "browse_files": "浏览文件",
    "app.open_files": "浏览文件",
    "recents": "最近书籍",
    "recent_books": "最近书籍",
    "app.open_recents": "最近书籍",
    "review": "生字词",
    "review_today": "生字词",
    "vocabulary": "生字词",
    "app.open_review": "生字词",
    "calendar": "万年历",
    "app.open_calendar": "万年历",
    "management": "阅读管理",
    "reading_management": "阅读管理",
    "app.open_management": "阅读管理",
    "weread": "微信读书",
    "app.open_weread": "微信读书",
    "markets": "市场行情",
    "app.open_markets": "市场行情",
    "ai": " AI 助手",
    "ai_hub": " AI 助手",
    "ai_assistant": " AI 助手",
    "app.open_ai": " AI 助手",
    "voice": "语音助手",
    "app.open_voice": "语音助手",
    "multimedia": "多媒体",
    "app.open_multimedia": "多媒体",
    "transfer": "文件传输",
    "file_transfer": "文件传输",
    "app.open_transfer": "文件传输",
    "pigeon": "飞鸽传书",
    "app.open_pigeon": "飞鸽传书",
    "reader_menu": "阅读菜单",
    "reader.menu": "阅读菜单",
}

_VOICE_SUCCESS_REPLY: dict[str, str] = {
    "app.open_calendar": "已打开万年历。",
    "app.go_home": "已返回首页。",
    "app.open_settings": "已打开系统设置。",
    "app.open_files": "已打开浏览文件。",
    "app.open_recents": "已打开最近书籍。",
    "app.open_review": "已打开生字词。",
    "app.open_management": "已打开阅读管理。",
    "app.open_weread": "已打开微信读书。",
    "app.open_markets": "已打开市场行情。",
    "app.open_ai": "已打开 AI 助手。",
    "app.open_voice": "已打开语音助手。",
    "app.open_multimedia": "已打开多媒体。",
    "app.open_transfer": "已打开文件传输。",
    "app.open_pigeon": "已打开飞鸽传书。",
    "reader.open_menu": "已打开阅读菜单。",
    "reader.open_chapters": "已打开选择章节。",
    "reader.open_footnotes": "已打开脚注。",
    "reader.open_bookmarks": "已打开书签。",
    "reader.toggle_bookmark": "书签操作完成。",
    "reader.open_ask_ai": "已打开 AI书童。",
    "reader.open_chapter_summary": "已打开章节摘要。",
    "reader.open_book_intro": "已打开全书导读。",
    "reader.start_read_aloud": "已开始朗读。",
    "reader.open_voice_note": "已打开语音书签。",
    "reader.open_dictionary": "已打开查字典。",
    "reader.open_progress": "已打开跳转到 %。",
    "reader.open_qr": "已打开以二维码显示本页。",
    "reader.open_ruled_lines": "已打开行下虚线设置。",
    "reader.open_settings": "已打开阅读设置。",
    "reader.open_sync": "已打开同步进度。",
    "reader.open_focus_timer": "已打开专注计时。",
    "reader.end_focus_timer": "已结束专注。",
    "reader.rotate_screen": "已切换阅读方向。",
    "reader.toggle_auto_page_turn": "已切换自动翻页（每分钟页数）。",
    "reader.take_screenshot": "已截图。",
    "reader.delete_cache": "已删除书籍缓存并返回首页。",
}


def _voice_action_text(cmd: VoiceCommand) -> str:
    if cmd.action == "settings.set":
        key = cmd.params.get("key")
        if key in tool_registry.SENSITIVE_SETTING_KEYS:
            return "修改账号或同步设置"
        if key == "volume":
            return "调整音量"
        if key == "fontSize":
            return "调整字号"
        if key in ("fontFamily", "lineSpacing", "orientation"):
            return "调整阅读设置"
        if key == "sleepTimeoutMinutes":
            return "调整休眠时间"
        return "修改设置"
    if cmd.action == "settings.adjust":
        return "调整设置"
    if cmd.action == "app.open_book":
        query = cmd.params.get("query")
        return f"打开《{book_label(query)}》" if isinstance(query, str) and query.strip() else "打开书籍"
    if cmd.action == "media.play":
        query = cmd.params.get("query")
        return f"播放《{query}》" if isinstance(query, str) and query.strip() else "播放推荐歌曲"
    if cmd.action == "ui.open":
        return "打开界面"
    if cmd.action == "ui.select":
        return "选择项目"
    if cmd.action in _VOICE_ACTION_TEXT:
        return _VOICE_ACTION_TEXT[cmd.action]
    if cmd.action.startswith("reader."):
        return "翻页"
    return "停止"


def _record_result(record: dict[str, Any] | None) -> dict[str, Any]:
    if not isinstance(record, dict):
        return {}
    result = record.get("result")
    return result if isinstance(result, dict) else {}


def _strict_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _format_setting_value(result: dict[str, Any]) -> str:
    key = str(result.get("key") or "")
    stype = result.get("type")
    if result.get("sensitive"):
        return "已设置" if result.get("has_value") else "未设置"
    value = result.get("value")
    if stype == "toggle":
        return "开启" if value is True else "关闭"
    if stype == "enum":
        options = result.get("options")
        if isinstance(options, list):
            for option in options:
                if isinstance(option, dict) and option.get("value") == value:
                    label = option.get("label")
                    if isinstance(label, str) and label.strip():
                        return label.strip()
        return str(value)
    if stype == "value":
        if key == "volume" and _strict_int(value):
            return f"{value}%"
        if key == "sleepTimeoutMinutes" and _strict_int(value):
            return "从不" if value >= 31 else f"{value} 分钟"
        if _strict_int(value):
            return str(value)
    if isinstance(value, bool):
        return "开启" if value else "关闭"
    if value is None:
        return "未知"
    return str(value)


def _voice_error_reply(code: str, cmd: VoiceCommand, record: dict[str, Any] | None = None) -> str:
    action_text = _voice_action_text(cmd)
    result = _record_result(record)
    if cmd.action == "media.play":
        track_count = result.get("track_count") if _strict_int(result.get("track_count")) else None
        raw_index = result.get("track_index")
        requested_index = raw_index if _strict_int(raw_index) and raw_index >= 0 else cmd.params.get("index", 0)
        query = result.get("query") if isinstance(result.get("query"), str) and result.get("query").strip() else None
        if not query:
            param_query = cmd.params.get("query")
            if isinstance(param_query, str) and param_query.strip():
                query = param_query.strip()
        if code == tool_registry.NOT_FOUND and query:
            return f"音乐库里找不到《{query}》。"
        if code == tool_registry.OUT_OF_RANGE:
            if isinstance(track_count, int) and track_count > 0:
                return f"音乐库里只有 {track_count} 首歌，找不到第 {int(requested_index) + 1} 首。"
            return "找不到指定的歌曲。"
        if code == tool_registry.NOT_AVAILABLE:
            if track_count == 0:
                return "音乐库为空，请先放入 MP3 音乐文件。"
            return "设备当前无法播放音乐。"
    if cmd.action == "app.open_book":
        query = result.get("query") if isinstance(result.get("query"), str) and result.get("query").strip() else None
        if not query:
            param_query = cmd.params.get("query")
            if isinstance(param_query, str) and param_query.strip():
                query = param_query.strip()
        if code == tool_registry.NOT_FOUND:
            return f"书架里找不到《{query}》。" if query else "书架里找不到这本书。"
    if cmd.action == "ui.open":
        not_available = "设备当前无法打开该界面。"
    elif cmd.action == "ui.select":
        not_available = "当前界面没有该选项。"
    elif cmd.action.startswith("ui."):
        not_available = "当前界面不支持该操作。"
    elif cmd.action.startswith("settings."):
        not_available = "找不到该设置项，或当前无法修改。"
    elif cmd.action == "app.open_calendar":
        not_available = "设备当前无法打开万年历。"
    elif cmd.action == "app.go_home":
        not_available = "设备当前无法返回首页。"
    elif cmd.action == "app.open_book":
        not_available = "设备当前无法打开该书籍。"
    elif cmd.action == "reader.open_sync":
        not_available = "当前无法打开同步进度，请确认正在阅读并已配置同步账号。"
    elif cmd.action.startswith("reader."):
        not_available = "当前不在阅读界面，无法打开该菜单。"
    elif cmd.action.startswith("app.") or cmd.action == "media.play":
        not_available = "设备当前无法打开该界面。"
    else:
        not_available = "当前不在阅读界面，无法翻页。"
    if code == tool_registry.OUT_OF_RANGE:
        if cmd.action == "ui.select":
            return "没有这一项。"
        if cmd.action == "ui.list":
            return "菜单没有更多项目。"
        if cmd.action == "settings.list":
            return "设置列表没有更多项目。"
        if cmd.action in ("settings.set", "settings.adjust"):
            return "设置值超出范围。"
        if cmd.action.startswith("settings."):
            return "找不到该设置项。"
    if code == tool_registry.INVALID_PARAMS and cmd.action in ("settings.set", "settings.adjust"):
        return "设置值格式不正确。"
    mapping = {
        tool_registry.STALE_STATE: "当前状态已变化，请重试。",
        tool_registry.OUT_OF_RANGE: "页码超出范围。",
        tool_registry.NOT_AVAILABLE: not_available,
        tool_registry.INVALID_PARAMS: "无法执行该操作。",
        tool_registry.UNSUPPORTED_ACTION: "无法执行该操作。",
        "COMMAND_EXPIRED": "命令已过期，请重试。",
        "TIMEOUT": f"{action_text}超时，请稍后重试。",
        "CANCELLED": "已取消。",
        "DEVICE_OFFLINE": "设备控制连接未就绪，无法执行。",
        "BOOT_MISMATCH": "设备已重启，请重试。",
        tool_registry.CONFIRMATION_REQUIRED: "该操作需要确认后执行。",
    }
    return mapping.get(code, f"{action_text}失败，请稍后重试。")


def _voice_success_reply(
    cmd: VoiceCommand, record: dict[str, Any], device: dict[str, Any] | None
) -> str:
    result = _record_result(record)
    if cmd.action == "media.play":
        title = result.get("track_title")
        if isinstance(title, str) and title.strip():
            return f"已打开多媒体，正在播放《{title.strip()}》。"
        return "已打开多媒体，正在播放音乐。"
    if cmd.action == "app.open_book":
        title = result.get("book_title")
        if not (isinstance(title, str) and title.strip()):
            query = cmd.params.get("query")
            title = book_label(query) if isinstance(query, str) and query.strip() else None
        if title is not None:
            return f"已打开《{title.strip()}》。"
        return "已打开书籍。"
    if cmd.action == "ui.open":
        target = str(cmd.params.get("target") or "")
        label = _UI_OPEN_LABELS.get(target)
        if label:
            return "已返回首页。" if label == "首页" else f"已打开{label}。"
        title = result.get("title")
        if isinstance(title, str) and title.strip():
            return f"已打开{title.strip()}。"
        return "已打开。"
    if cmd.action == "ui.select":
        if "item" in cmd.params:
            return "已选择该设置项。"
        index = cmd.params.get("index")
        if _strict_int(index):
            return f"已选择第 {int(index) + 1} 项。"
        return "已选择。"
    if cmd.action == "ui.back":
        if result.get("screen") == "home":
            return "已返回首页。"
        return "已返回上一级。"
    if cmd.action == "ui.list":
        items = result.get("items") if isinstance(result.get("items"), list) else []
        labels = []
        for item in items:
            if isinstance(item, dict):
                label = item.get("label")
                if isinstance(label, str) and label.strip():
                    labels.append(label.strip())
        total = result.get("total") if _strict_int(result.get("total")) else len(labels)
        if not labels:
            return "当前菜单没有项目。"
        shown = "、".join(labels[:5])
        if len(labels) > 5:
            shown += " 等"
        return f"当前菜单共 {total} 项：{shown}。"
    if cmd.action == "settings.list":
        items = result.get("items") if isinstance(result.get("items"), list) else []
        names = []
        for item in items:
            if isinstance(item, dict):
                name = item.get("name")
                if isinstance(name, str) and name.strip():
                    names.append(name.strip())
        total = result.get("total") if _strict_int(result.get("total")) else len(names)
        if not names:
            return "没有找到设置项。"
        shown = "、".join(names[:5])
        if len(names) > 5:
            shown += " 等"
        return f"共 {total} 项设置：{shown}。"
    if cmd.action == "settings.get":
        name = str(result.get("name") or cmd.params.get("key") or "该设置")
        return f"{name}当前是{_format_setting_value(result)}。"
    if cmd.action == "settings.set":
        name = str(result.get("name") or cmd.params.get("key") or "该设置")
        formatted = _format_setting_value(result)
        stype = result.get("type")
        if result.get("changed") is False:
            if stype == "toggle":
                return f"{name}已经是{formatted}状态。"
            return f"{name}已经是{formatted}。"
        if stype == "toggle":
            return f"{name}已{formatted}。"
        return f"{name}已设为{formatted}。"
    page = result.get("page_index") if _strict_int(result.get("page_index")) else None
    if page is None and device is not None:
        reader = (device.get("state") or {}).get("reader") or {}
        raw = reader.get("page_index")
        if _strict_int(raw):
            page = raw
    if cmd.kind == "goto":
        return f"已翻到第 {page if page is not None else cmd.params['page']} 页。"
    if cmd.kind == "next":
        return f"已翻到下一页，第 {page} 页。" if page is not None else "已翻到下一页。"
    if cmd.kind == "prev":
        return f"已翻到上一页，第 {page} 页。" if page is not None else "已翻到上一页。"
    if cmd.action in _VOICE_SUCCESS_REPLY:
        return _VOICE_SUCCESS_REPLY[cmd.action]
    return "操作完成。"
