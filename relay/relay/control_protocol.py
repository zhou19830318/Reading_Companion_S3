"""Digital-twin control protocol v2.

This is deliberately separate from ``protocol.py`` (the v1 voice/audio
protocol).  v1 keeps its exact wire format; v2 is carried on its own
WebSocket endpoint (``/api/v1/twin/stream``) with the ``X-Control-Protocol: 2``
header gate.

Message direction::

    device -> relay: state.snapshot, state.delta, state.heartbeat,
                     command.accepted, command.progress, command.result,
                     command.rejected, device.capabilities
    relay  -> device: command.request, command.cancel, state.request_snapshot,
                     protocol.error

State ordering always uses ``(boot_id, state_version)``; wall clocks are
informational only.  Every frame carries ``protocol_version: 2``.
"""

from __future__ import annotations

import time
import uuid
from enum import Enum
from typing import Any, ClassVar, Literal

import orjson
from pydantic import BaseModel, ConfigDict, Field, StrictBool, StrictInt, ValidationError, field_validator, model_validator

CONTROL_PROTOCOL_VERSION = 2
STATE_SCHEMA_VERSION = 2

CONTROL_HEADER = "x-control-protocol"


class CommandErrorCode(str, Enum):
    BAD_PROTOCOL = "BAD_PROTOCOL"
    UNAUTHORIZED = "UNAUTHORIZED"
    DEVICE_NOT_ALLOWED = "DEVICE_NOT_ALLOWED"
    STALE_STATE = "STALE_STATE"
    BOOT_MISMATCH = "BOOT_MISMATCH"
    COMMAND_EXPIRED = "COMMAND_EXPIRED"
    DUPLICATE_COMMAND = "DUPLICATE_COMMAND"
    UNSUPPORTED_ACTION = "UNSUPPORTED_ACTION"
    INVALID_PARAMS = "INVALID_PARAMS"
    NOT_AVAILABLE = "NOT_AVAILABLE"
    OUT_OF_RANGE = "OUT_OF_RANGE"
    NOT_FOUND = "NOT_FOUND"
    CANCELLED = "CANCELLED"
    CONFIRMATION_REQUIRED = "CONFIRMATION_REQUIRED"
    DEVICE_OFFLINE = "DEVICE_OFFLINE"
    TIMEOUT = "TIMEOUT"
    INTERNAL_ERROR = "INTERNAL_ERROR"


class ControlProtocolError(Exception):
    def __init__(self, code: str, detail: str = "") -> None:
        super().__init__(detail)
        self.code = code
        self.detail = detail


def new_id() -> str:
    return uuid.uuid4().hex


def utc_now_iso() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def _check_version(value: int) -> int:
    if value != CONTROL_PROTOCOL_VERSION:
        raise ValueError("unsupported control protocol version")
    return value


class _Versioned(BaseModel):
    model_config = ConfigDict(extra="ignore")

    protocol_version: StrictInt

    @field_validator("protocol_version")
    @classmethod
    def _version(cls, v: int) -> int:
        return _check_version(v)


# --------------------------------------------------------------------------
# State model
# --------------------------------------------------------------------------


class DeviceInfo(BaseModel):
    model_config = ConfigDict(extra="ignore")

    firmware_version: str = Field("", max_length=64)
    board: str = Field("", max_length=32)
    wifi: str = Field("unknown", max_length=16)
    battery_percent: StrictInt = Field(-1, ge=-1, le=100)
    audio_state: str = Field("idle", max_length=16)


class PositionAnchor(BaseModel):
    model_config = ConfigDict(extra="ignore")

    spine_index: StrictInt = Field(0, ge=0, le=100000)
    page_index: StrictInt = Field(0, ge=0, le=1000000)
    paragraph_index: StrictInt | None = Field(None, ge=0, le=1000000)
    xpath: str = Field("", max_length=256)


class ReaderInfo(BaseModel):
    model_config = ConfigDict(extra="ignore")

    screen: str = Field("unknown", max_length=32)
    book_id: str = Field("", max_length=64)
    book_title: str = Field("", max_length=256)
    chapter_index: StrictInt = Field(0, ge=0, le=100000)
    chapter_title: str = Field("", max_length=256)
    # 1-based. EPUB pages are chapter-local (reflowable); TXT pages are global.
    page_index: StrictInt = Field(0, ge=0, le=1000000)
    page_count: StrictInt = Field(0, ge=0, le=1000000)
    progress: float = Field(0.0, ge=0.0, le=1.0)
    position_anchor: PositionAnchor = Field(default_factory=PositionAnchor)

    @field_validator("progress", mode="before")
    @classmethod
    def _progress(cls, v: Any) -> Any:
        if isinstance(v, bool):
            raise ValueError("boolean is not a progress value")
        if isinstance(v, (int, float)) and v > 1.0 and v <= 100.0:
            # Tolerate a firmware sending percent; normalise to 0..1.
            return float(v) / 100.0
        return v


class SelectionInfo(BaseModel):
    model_config = ConfigDict(extra="ignore")

    active: bool = False
    text: str = Field("", max_length=1024)
    passage_ids: list[str] = Field(default_factory=list)

    @field_validator("passage_ids")
    @classmethod
    def _ids(cls, v: list[str]) -> list[str]:
        if len(v) > 32:
            raise ValueError("too many passage ids")
        return [str(item)[:64] for item in v]


class PlaybackInfo(BaseModel):
    model_config = ConfigDict(extra="ignore")

    tts: str = Field("idle", max_length=16)
    music: str = Field("idle", max_length=16)
    track_title: str = Field("", max_length=256)
    track_index: StrictInt = Field(-1, ge=-1, le=100000)
    track_count: StrictInt = Field(0, ge=0, le=100000)


class UiInfo(BaseModel):
    model_config = ConfigDict(extra="ignore")

    screen: str = Field("unknown", max_length=32)
    menu: str = Field("", max_length=32)
    title: str = Field("", max_length=64)
    selected_index: StrictInt = Field(-1, ge=-1, le=100000)
    item_count: StrictInt = Field(0, ge=0, le=100000)
    can_back: bool = False


class SettingsInfo(BaseModel):
    model_config = ConfigDict(extra="ignore")

    available: bool = False
    category: str = Field("", max_length=24)
    category_index: StrictInt = Field(-1, ge=-1, le=100)
    category_count: StrictInt = Field(0, ge=0, le=100)
    selected_index: StrictInt = Field(-1, ge=-1, le=100000)
    item_count: StrictInt = Field(0, ge=0, le=100000)
    setting_count: StrictInt = Field(0, ge=0, le=100000)


class StateSnapshot(_Versioned):
    type: Literal["state.snapshot"]
    device_id: str = Field("", max_length=128)
    schema_version: StrictInt = STATE_SCHEMA_VERSION
    boot_id: str = Field(..., min_length=1, max_length=128)
    state_version: StrictInt = Field(..., ge=0, le=9007199254740991)
    event_id: str = Field(..., min_length=1, max_length=128)
    observed_at: str = Field("", max_length=64)
    device: DeviceInfo = Field(default_factory=DeviceInfo)
    reader: ReaderInfo = Field(default_factory=ReaderInfo)
    selection: SelectionInfo = Field(default_factory=SelectionInfo)
    playback: PlaybackInfo = Field(default_factory=PlaybackInfo)
    capabilities: dict[str, bool] = Field(default_factory=dict)
    ui: UiInfo = Field(default_factory=UiInfo)
    settings: SettingsInfo = Field(default_factory=SettingsInfo)
    state_hash: str = Field("", max_length=128)

    @field_validator("schema_version")
    @classmethod
    def _schema(cls, v: int) -> int:
        if v != STATE_SCHEMA_VERSION:
            raise ValueError("unsupported state schema version")
        return v

    @field_validator("capabilities")
    @classmethod
    def _caps(cls, v: dict[str, bool]) -> dict[str, bool]:
        if len(v) > 32:
            raise ValueError("too many capabilities")
        return {str(k)[:32]: bool(val) for k, val in v.items()}


class StateDelta(_Versioned):
    type: Literal["state.delta"]
    device_id: str = Field("", max_length=128)
    schema_version: StrictInt = STATE_SCHEMA_VERSION
    boot_id: str = Field(..., min_length=1, max_length=128)
    state_version: StrictInt = Field(..., ge=0, le=9007199254740991)
    base_state_version: StrictInt | None = Field(None, ge=0, le=9007199254740991)
    event_id: str = Field(..., min_length=1, max_length=128)
    observed_at: str = Field("", max_length=64)
    changes: dict[str, Any] = Field(default_factory=dict)

    ALLOWED_SECTIONS: ClassVar[frozenset[str]] = frozenset(
        {"device", "reader", "selection", "playback", "capabilities", "ui", "settings"}
    )

    @field_validator("schema_version")
    @classmethod
    def _schema(cls, v: int) -> int:
        if v != STATE_SCHEMA_VERSION:
            raise ValueError("unsupported state schema version")
        return v

    @field_validator("changes")
    @classmethod
    def _changes(cls, v: dict[str, Any]) -> dict[str, Any]:
        if not v:
            raise ValueError("changes must not be empty")
        unknown = set(v) - cls.ALLOWED_SECTIONS
        if unknown:
            raise ValueError(f"unknown state sections: {sorted(unknown)[:4]}")
        return v


class StateHeartbeat(_Versioned):
    type: Literal["state.heartbeat"]
    device_id: str = Field("", max_length=128)
    schema_version: StrictInt = STATE_SCHEMA_VERSION
    boot_id: str = Field(..., min_length=1, max_length=128)
    state_version: StrictInt = Field(..., ge=0, le=9007199254740991)
    event_id: str = Field(..., min_length=1, max_length=128)
    observed_at: str = Field("", max_length=64)

    @field_validator("schema_version")
    @classmethod
    def _schema(cls, v: int) -> int:
        if v != STATE_SCHEMA_VERSION:
            raise ValueError("unsupported state schema version")
        return v


# --------------------------------------------------------------------------
# Device -> relay command lifecycle frames
# --------------------------------------------------------------------------


class CommandAccepted(_Versioned):
    type: Literal["command.accepted"]
    command_id: str = Field(..., min_length=1, max_length=64)
    task_id: str = Field("", max_length=64)
    device_id: str = Field("", max_length=128)
    state_version: StrictInt = Field(0, ge=0, le=9007199254740991)


class CommandProgress(_Versioned):
    type: Literal["command.progress"]
    command_id: str = Field(..., min_length=1, max_length=64)
    task_id: str = Field("", max_length=64)
    stage: str = Field(..., min_length=1, max_length=40)
    state_version: StrictInt = Field(0, ge=0, le=9007199254740991)


class CommandError(BaseModel):
    model_config = ConfigDict(extra="ignore")

    code: str = Field("INTERNAL_ERROR", max_length=64)
    message: str = Field("", max_length=256)

    @field_validator("code", mode="before")
    @classmethod
    def _code(cls, v: Any) -> Any:
        if isinstance(v, Enum):
            return v.value
        return v


class CommandResult(_Versioned):
    type: Literal["command.result"]
    command_id: str = Field(..., min_length=1, max_length=64)
    task_id: str = Field("", max_length=64)
    device_id: str = Field("", max_length=128)
    boot_id: str = Field("", max_length=128)
    status: Literal["succeeded", "failed", "cancelled"]
    started_state_version: StrictInt = Field(0, ge=0, le=9007199254740991)
    completed_state_version: StrictInt = Field(0, ge=0, le=9007199254740991)
    result: dict[str, Any] = Field(default_factory=dict)
    error: CommandError | None = None

    @field_validator("error", mode="before")
    @classmethod
    def _error(cls, v: Any) -> Any:
        if isinstance(v, str):
            return {"code": v, "message": ""}
        return v


class CommandRejected(_Versioned):
    type: Literal["command.rejected"]
    command_id: str = Field(..., min_length=1, max_length=64)
    task_id: str = Field("", max_length=64)
    device_id: str = Field("", max_length=128)
    boot_id: str = Field("", max_length=128)
    state_version: StrictInt = Field(0, ge=0, le=9007199254740991)
    code: str = Field(..., min_length=1, max_length=64)
    message: str = Field("", max_length=256)


class DeviceCapabilities(_Versioned):
    type: Literal["device.capabilities"]
    device_id: str = Field("", max_length=128)
    capabilities: dict[str, bool] = Field(default_factory=dict)


class RelayToDeviceAck(_Versioned):
    """Reserved for future relay-side acks (not required by MVP)."""

    type: Literal["protocol.error"]
    code: str = Field("BAD_PROTOCOL", max_length=64)
    message: str = Field("", max_length=256)


class CatalogBook(BaseModel):
    model_config = ConfigDict(extra="ignore")

    path: str = Field(..., min_length=2, max_length=256)
    title: str = Field("", max_length=256)
    author: str = Field("", max_length=128)


class CatalogChunk(_Versioned):
    """A slice of the device's local book list (committed once complete)."""

    type: Literal["catalog.chunk"]
    device_id: str = Field("", max_length=128)
    offset: StrictInt = Field(..., ge=0, le=5000)
    total: StrictInt = Field(..., ge=0, le=5000)
    books: list[CatalogBook] = Field(default_factory=list, max_length=100)


DEVICE_EVENTS: dict[str, type[BaseModel]] = {
    "catalog.chunk": CatalogChunk,
    "state.snapshot": StateSnapshot,
    "state.delta": StateDelta,
    "state.heartbeat": StateHeartbeat,
    "command.accepted": CommandAccepted,
    "command.progress": CommandProgress,
    "command.result": CommandResult,
    "command.rejected": CommandRejected,
    "device.capabilities": DeviceCapabilities,
}


def parse_device_control_event(raw: bytes | str) -> BaseModel:
    """Parse one v2 frame from the device. Raises ControlProtocolError."""
    try:
        msg = orjson.loads(raw)
    except orjson.JSONDecodeError as exc:
        raise ControlProtocolError(CommandErrorCode.BAD_PROTOCOL.value, "invalid JSON") from exc
    if not isinstance(msg, dict):
        raise ControlProtocolError(CommandErrorCode.BAD_PROTOCOL.value, "frame must be an object")
    etype = msg.get("type")
    model = DEVICE_EVENTS.get(etype) if isinstance(etype, str) else None
    if model is None:
        raise ControlProtocolError(CommandErrorCode.BAD_PROTOCOL.value, f"unknown control type {etype!r}")
    try:
        return model.model_validate(msg)
    except ValidationError as exc:
        raise ControlProtocolError(CommandErrorCode.BAD_PROTOCOL.value, f"bad {etype}") from exc


# --------------------------------------------------------------------------
# Relay -> device builders
# --------------------------------------------------------------------------


def _dumps(obj: dict[str, Any]) -> str:
    return orjson.dumps(obj).decode()


def command_request(
    *,
    command_id: str,
    task_id: str,
    device_id: str,
    boot_id: str,
    expected_state_version: int,
    action: str,
    params: dict[str, Any] | None = None,
    expires_in_ms: int = 5000,
    priority: str = "normal",
    requires_confirmation: bool = False,
    issued_at: str | None = None,
) -> str:
    return _dumps(
        {
            "type": "command.request",
            "protocol_version": CONTROL_PROTOCOL_VERSION,
            "command_id": command_id,
            "task_id": task_id,
            "device_id": device_id,
            "boot_id": boot_id,
            "expected_state_version": expected_state_version,
            "issued_at": issued_at or utc_now_iso(),
            "expires_in_ms": expires_in_ms,
            "action": action,
            "params": params or {},
            "priority": priority,
            "requires_confirmation": requires_confirmation,
        }
    )


def command_cancel(command_id: str, reason: str = "user_cancel") -> str:
    return _dumps(
        {
            "type": "command.cancel",
            "protocol_version": CONTROL_PROTOCOL_VERSION,
            "command_id": command_id,
            "reason": reason,
        }
    )


def request_snapshot(reason: str = "resync") -> str:
    return _dumps(
        {
            "type": "state.request_snapshot",
            "protocol_version": CONTROL_PROTOCOL_VERSION,
            "reason": reason,
        }
    )


def protocol_error_event(code: str, message: str = "") -> str:
    return _dumps(
        {
            "type": "protocol.error",
            "protocol_version": CONTROL_PROTOCOL_VERSION,
            "code": code,
            "message": message[:256],
        }
    )
