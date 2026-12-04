"""Capacity limits that can be tuned from /admin while the relay runs.

The environment file is the deployment default. The page can override the five
limits that decide how much the relay accepts at once, and those overrides are
written to ``RELAY_RUNTIME_DIR/runtime.json`` (mode 0600) so they survive a
restart and a release swap. They are applied on top of the environment at
startup; a field the operator never touched keeps following its environment
value.

Validation lives here, once: the page's JSON body and the file both pass
through ``_checked``, so neither path can set a value the event loop cannot
serve. A value outside its bound is refused rather than clamped, so the page
can tell the operator what it refused.
"""

from __future__ import annotations

import json
import logging
import os
import re
import threading
from pathlib import Path
from typing import Any

from .config import Settings

log = logging.getLogger("relay.runtime")

# Settings attribute -> (admin label, minimum, maximum). The order here is the
# order the admin page renders the fields in.
LIMITS: dict[str, tuple[str, int, int]] = {
    "max_concurrent_sessions": ("maxConcurrentSessions", 1, 256),
    "max_sessions_per_device": ("maxSessionsPerDevice", 1, 16),
    "max_ws_connections": ("maxWsConnections", 1, 1024),
    "session_idle_timeout_seconds": ("idleTimeoutSeconds", 10, 3600),
    "tts_max_concurrent": ("ttsMaxConcurrent", 1, 64),
}

# Settings attribute -> (admin label, validator). These are text, not numbers:
# they are the strings edge-tts takes, and they are persisted beside the limits
# in the same runtime.json.
TTS_FIELDS: dict[str, tuple[str, str]] = {
    "tts_voice_zh": ("voiceZh", "voice"),
    "tts_voice_en": ("voiceEn", "voice"),
    "tts_rate": ("rate", "percent"),
    "tts_volume": ("volume", "percent"),
    "tts_pitch": ("pitch", "pitch"),
}

_PATTERNS = {
    # short names like zh-CN-XiaoxiaoNeural and en-GB-SoniaNeural.
    "voice": re.compile(r"^[A-Za-z]{2,3}-[A-Za-z0-9-]{2,40}Neural$"),
    "percent": re.compile(r"^[+-]\d{1,3}%$"),
    "pitch": re.compile(r"^[+-]\d{1,3}Hz$"),
}

# Memory budget per accepted session used by recommend(). A session's own
# buffers are bounded well below this (a 256 KB ASR prebuffer plus two decoded
# TTS segments), but it also pins an upstream TLS WebSocket and an HTTP stream,
# and CPython does not return freed arenas to the OS: the recommendation
# budgets for all of that rather than for the Python objects alone.
SESSION_MB = 8

_lock = threading.RLock()
# The values read from the environment before any override was applied, so
# "restore environment" can put back exactly what the deployment set.
_env_defaults: dict[str, int] | None = None
# The same for the voice fields, captured before any override was applied.
_env_tts_defaults: dict[str, str] | None = None
# Overrides currently in force. Kept in memory so the page's 5 s poll never
# touches the disk; a hand edit of runtime.json applies on the next start.
_applied: dict[str, int] = {}
_applied_tts: dict[str, str] = {}


def _label(name: str) -> str:
    return LIMITS[name][0]


def _checked(name: str, value: Any) -> int:
    """Coerce and range-check one limit; ValueError carries the page text."""
    label, low, high = LIMITS[name]
    if isinstance(value, bool):
        raise ValueError(f"{label} must be an integer")
    if isinstance(value, float) and not value.is_integer():
        raise ValueError(f"{label} must be an integer")
    try:
        number = int(value)
    except (TypeError, ValueError):
        raise ValueError(f"{label} must be an integer") from None
    if number < low or number > high:
        raise ValueError(f"{label} must be between {low} and {high}")
    return number


def from_labels(values: dict[str, Any]) -> dict[str, int]:
    """Admin JSON labels -> settings attributes. Unknown labels are refused."""
    by_label = {_label(name): name for name in LIMITS}
    out: dict[str, int] = {}
    for label, value in values.items():
        name = by_label.get(str(label))
        if name is None:
            raise ValueError(f"unknown limit: {label}")
        out[name] = _checked(name, value)
    return out


def describe_limits(settings: Settings) -> dict[str, int]:
    """Effective limits with their admin labels (startup log, status page)."""
    return {_label(name): int(getattr(settings, name)) for name in LIMITS}


def _read(path: Path) -> dict[str, int]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return {}
    except (OSError, ValueError):
        log.warning(
            "runtime overrides unreadable; using the environment",
            extra={"path": str(path)},
        )
        return {}
    limits = data.get("limits") if isinstance(data, dict) else None
    if not isinstance(limits, dict):
        return {}
    out: dict[str, int] = {}
    for name, value in limits.items():
        if name not in LIMITS:
            continue
        try:
            out[name] = _checked(name, value)
        except ValueError:
            log.warning("runtime override ignored", extra={"limit": name, "value": value})
    return out


def check_tts_value(kind: str, value: Any) -> str:
    """Validate one raw voice value by its kind (voice/percent/pitch).

    The page uses this for a preview of unsaved values; nothing is persisted.
    """
    text = str(value if value is not None else "").strip()
    if not _PATTERNS[kind].match(text):
        raise ValueError(f"{kind} has an invalid format")
    return text


def _checked_tts(name: str, value: Any) -> str:
    """Validate one voice field; ValueError carries the page text."""
    label, kind = TTS_FIELDS[name]
    try:
        return check_tts_value(kind, value)
    except ValueError:
        raise ValueError(f"{label} has an invalid format") from None


def _read_tts(path: Path) -> dict[str, str]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return {}
    except (OSError, ValueError):
        log.warning("runtime overrides unreadable; using the environment", extra={"path": str(path)})
        return {}
    fields = data.get("tts") if isinstance(data, dict) else None
    if not isinstance(fields, dict):
        return {}
    out: dict[str, str] = {}
    for name, value in fields.items():
        if name not in TTS_FIELDS:
            continue
        try:
            out[name] = _checked_tts(name, value)
        except ValueError:
            log.warning("tts override ignored", extra={"field": name})
    return out


def _write(path: Path, limits: dict[str, int], tts: dict[str, str]) -> None:
    """Atomic, 0600 write: a half-written file must never be applied."""
    path.parent.mkdir(parents=True, exist_ok=True)
    try:
        os.chmod(path.parent, 0o700)
    except OSError:
        pass
    temporary = path.with_suffix(path.suffix + ".tmp")
    payload = {"version": 1, "limits": limits, "tts": tts}
    fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            json.dump(payload, stream, ensure_ascii=False, indent=2, sort_keys=True)
            stream.write("\n")
        os.replace(temporary, path)
    finally:
        try:
            temporary.unlink(missing_ok=True)
        except OSError:
            pass


def apply(settings: Settings) -> dict[str, int]:
    """Startup hook: remember the environment values, then apply overrides."""
    global _env_defaults, _env_tts_defaults, _applied, _applied_tts
    with _lock:
        if _env_defaults is None:
            _env_defaults = {name: int(getattr(settings, name)) for name in LIMITS}
        if _env_tts_defaults is None:
            _env_tts_defaults = {name: str(getattr(settings, name)) for name in TTS_FIELDS}
        overrides = _read(settings.runtime_config_path)
        for name, value in overrides.items():
            setattr(settings, name, value)
        _applied = dict(overrides)
        voice = _read_tts(settings.runtime_config_path)
        for name, value in voice.items():
            setattr(settings, name, value)
        _applied_tts = dict(voice)
        return dict(overrides)


def update(settings: Settings, changes: dict[str, Any]) -> dict[str, int]:
    """Validate everything first, then persist and apply. All or nothing."""
    global _applied
    unknown = [name for name in changes if name not in LIMITS]
    if unknown:
        raise ValueError(f"unknown limit: {unknown[0]}")
    validated = {name: _checked(name, value) for name, value in changes.items()}
    if not validated:
        raise ValueError("no limits given")
    with _lock:
        merged = {**_applied, **validated}
        # Write before applying: a failed save must leave the running limits
        # exactly as they were.
        _write(settings.runtime_config_path, merged, _applied_tts)
        for name, value in validated.items():
            setattr(settings, name, value)
        _applied = merged
    log.info(
        "runtime limits applied",
        extra={"limits": {_label(name): value for name, value in validated.items()}},
    )
    return dict(validated)


def update_tts(settings: Settings, changes: dict[str, Any]) -> dict[str, str]:
    """Same all-or-nothing contract as update(), for the voice fields."""
    global _applied_tts
    by_label = {label: name for name, (label, _) in TTS_FIELDS.items()}
    validated: dict[str, str] = {}
    for label, value in changes.items():
        name = by_label.get(str(label))
        if name is None:
            raise ValueError(f"unknown tts field: {label}")
        validated[name] = _checked_tts(name, value)
    if not validated:
        raise ValueError("no tts fields given")
    with _lock:
        merged = {**_applied_tts, **validated}
        # Write before applying, like update(): a failed save changes nothing.
        _write(settings.runtime_config_path, _applied, merged)
        for name, value in validated.items():
            setattr(settings, name, value)
        _applied_tts = merged
    log.info(
        "tts voice updated",
        extra={"fields": {TTS_FIELDS[name][0]: value for name, value in validated.items()}},
    )
    return {TTS_FIELDS[name][0]: value for name, value in validated.items()}


def reset(settings: Settings) -> dict[str, int]:
    """Drop the overrides and go back to the environment values."""
    global _env_defaults, _env_tts_defaults, _applied, _applied_tts
    with _lock:
        path = settings.runtime_config_path
        try:
            path.unlink()
        except FileNotFoundError:
            pass
        except OSError as exc:
            raise ValueError(f"cannot remove {path}: {exc}") from exc
        if _env_defaults is None:
            _env_defaults = {name: int(getattr(settings, name)) for name in LIMITS}
        if _env_tts_defaults is None:
            _env_tts_defaults = {name: str(getattr(settings, name)) for name in TTS_FIELDS}
        for name, value in _env_defaults.items():
            setattr(settings, name, value)
        for name, value in _env_tts_defaults.items():
            setattr(settings, name, value)
        _applied = {}
        _applied_tts = {}
    log.info("runtime limits restored", extra={"limits": describe_limits(settings)})
    return dict(_env_defaults)


def _available_mb() -> int | None:
    """MemAvailable from /proc; None where the file is absent (non-Linux)."""
    try:
        with open("/proc/meminfo", "rb") as fh:
            for line in fh:
                if line.startswith(b"MemAvailable:"):
                    return int(line.split()[1]) // 1024
    except (OSError, ValueError, IndexError):
        pass
    return None


def capacity() -> tuple[int, int | None]:
    """(cores, available megabytes) of the host the relay runs on."""
    return os.cpu_count() or 1, _available_mb()


def recommend(settings: Settings) -> dict[str, int]:
    """What this host can serve: cores bound parallel streams, memory bounds
    how many can be resident. The idle timeout is a policy knob, not a capacity
    one, so a recommendation never rewrites it."""
    cpu, memory_mb = capacity()
    sessions = max(2, min(64, cpu * 4))
    if memory_mb:
        sessions = max(2, min(sessions, memory_mb // SESSION_MB))
    # The account's ASR concurrency quota is the other ceiling: accepting more
    # sessions than it allows only produces rate-limited rounds, so a host with
    # cores to spare must not be recommended past it.
    if settings.asr_account_concurrency:
        sessions = max(1, min(sessions, settings.asr_account_concurrency))
    return {
        "max_concurrent_sessions": sessions,
        # One device speaks one turn at a time; two allows a reconnect overlap
        # of a session that is still being torn down.
        "max_sessions_per_device": 2 if sessions >= 16 else 1,
        # A device may hold a voice socket and a TTS socket at once.
        "max_ws_connections": max(32, sessions * 4),
        "tts_max_concurrent": max(1, min(8, cpu)),
    }


def describe(
    settings: Settings,
    *,
    active_sessions: int = 0,
    ws_connections: int = 0,
    tts_active: int = 0,
) -> dict[str, Any]:
    """Everything /admin needs to render the capacity card in one payload."""
    cpu, memory_mb = capacity()
    offered = recommend(settings)
    return {
        "limits": describe_limits(settings),
        "source": {
            _label(name): ("runtime" if name in _applied else "environment") for name in LIMITS
        },
        "bounds": {
            _label(name): {"min": low, "max": high} for name, (_, low, high) in LIMITS.items()
        },
        "recommended": {
            _label(name): offered.get(name, int(getattr(settings, name))) for name in LIMITS
        },
        "capacity": {
            "cpu": cpu,
            "memoryMb": memory_mb,
            "upstreamConcurrency": settings.asr_account_concurrency,
        },
        "usage": {
            "activeSessions": active_sessions,
            "wsConnections": ws_connections,
            "ttsActive": tts_active,
        },
        "tts": {label: str(getattr(settings, name)) for name, (label, _) in TTS_FIELDS.items()},
        "ttsSource": {
            label: ("runtime" if name in _applied_tts else "environment")
            for name, (label, _) in TTS_FIELDS.items()
        },
    }
