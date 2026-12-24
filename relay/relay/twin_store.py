"""SQLite persistence for the device digital twin.

The device is authoritative; this store is the relay's durable projection of
device state plus the command journal/audit log. Ordering is always
``(boot_id, state_version)`` — device clocks are never used to order events.

Design notes:
- One connection per process, opened in the FastAPI lifespan (same pattern as
  LearningStore/PigeonStore). WAL + a process lock keep short statements safe
  if a future background task reads concurrently.
- ``state.snapshot`` replaces the projection, ``state.delta`` applies only when
  it chains exactly from the currently projected version. Any gap, unknown
  boot, or version-bearing heartbeat mismatch sets ``needs_snapshot`` and asks
  the service to send ``state.request_snapshot``. The device then calibrates
  with a full snapshot; the relay never guesses.
- Every state event is de-duplicated by ``(device_id, event_id)``.
- ``freshness`` is computed from persisted facts (online, needs_snapshot,
  last observed time): ``unknown`` before the first snapshot, ``fresh`` while
  online/current/recent, ``stale`` otherwise. After a relay restart persisted
  devices are offline -> stale until they reconnect and calibrate.
"""

from __future__ import annotations

import json
import sqlite3
import threading
import time
from pathlib import Path
from typing import Any

import orjson

from .control_protocol import (
    CommandAccepted,
    CommandProgress,
    CommandRejected,
    CommandResult,
    DeviceCapabilities,
    StateDelta,
    StateHeartbeat,
    StateSnapshot,
)

SCHEMA_VERSION = 1
EVENT_RETENTION_PER_DEVICE = 1024
AUDIT_RETENTION = 5000

_SCHEMA = """
CREATE TABLE IF NOT EXISTS devices (
  device_id TEXT PRIMARY KEY,
  schema_version INTEGER NOT NULL DEFAULT 0,
  boot_id TEXT NOT NULL DEFAULT '',
  state_version INTEGER NOT NULL DEFAULT 0,
  last_event_id TEXT NOT NULL DEFAULT '',
  observed_at TEXT NOT NULL DEFAULT '',
  received_at REAL NOT NULL DEFAULT 0,
  state_json TEXT NOT NULL DEFAULT '',
  online INTEGER NOT NULL DEFAULT 0,
  needs_snapshot INTEGER NOT NULL DEFAULT 0,
  disconnected_at REAL NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS state_events (
  device_id TEXT NOT NULL,
  boot_id TEXT NOT NULL DEFAULT '',
  event_id TEXT NOT NULL,
  received_at REAL NOT NULL,
  PRIMARY KEY (device_id, boot_id, event_id)
);
CREATE TABLE IF NOT EXISTS commands (
  command_id TEXT PRIMARY KEY,
  device_id TEXT NOT NULL,
  task_id TEXT NOT NULL DEFAULT '',
  request_id TEXT NOT NULL DEFAULT '',
  action TEXT NOT NULL,
  params_json TEXT NOT NULL DEFAULT '{}',
  status TEXT NOT NULL DEFAULT 'pending',
  risk TEXT NOT NULL DEFAULT 'L0',
  priority TEXT NOT NULL DEFAULT 'normal',
  requires_confirmation INTEGER NOT NULL DEFAULT 0,
  actor TEXT NOT NULL DEFAULT '',
  created_at REAL NOT NULL,
  updated_at REAL NOT NULL,
  expires_at REAL NOT NULL DEFAULT 0,
  completed_at REAL NOT NULL DEFAULT 0,
  result_json TEXT NOT NULL DEFAULT '',
  error_code TEXT NOT NULL DEFAULT '',
  error_message TEXT NOT NULL DEFAULT '',
  started_state_version INTEGER NOT NULL DEFAULT 0,
  completed_state_version INTEGER NOT NULL DEFAULT 0,
  stage TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_commands_device_created
  ON commands(device_id, created_at DESC);
CREATE TABLE IF NOT EXISTS book_catalog (
    device_id TEXT PRIMARY KEY,
    books_json TEXT NOT NULL,
    updated_at REAL NOT NULL
);
CREATE TABLE IF NOT EXISTS audit_log (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  ts REAL NOT NULL,
  event TEXT NOT NULL,
  device_id TEXT NOT NULL DEFAULT '',
  request_id TEXT NOT NULL DEFAULT '',
  task_id TEXT NOT NULL DEFAULT '',
  command_id TEXT NOT NULL DEFAULT '',
  boot_id TEXT NOT NULL DEFAULT '',
  state_version INTEGER NOT NULL DEFAULT 0,
  detail_json TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_audit_device_ts ON audit_log(device_id, ts DESC);
"""

_TRACKED_FIELDS = (
    "device_id",
    "task_id",
    "request_id",
    "action",
    "params",
    "status",
    "risk",
    "priority",
    "requires_confirmation",
    "actor",
    "created_at",
    "updated_at",
    "expires_at",
    "completed_at",
    "result",
    "error_code",
    "error_message",
    "started_state_version",
    "completed_state_version",
    "stage",
)

_JSON_FIELDS = {"params", "result"}


def _now(now: float | None = None) -> float:
    return time.time() if now is None else float(now)


def _loads(raw: str, default: Any = None) -> Any:
    if not raw:
        return default
    try:
        return orjson.loads(raw)
    except (orjson.JSONDecodeError, TypeError):
        return default


def _dumps(value: Any) -> str:
    if value is None:
        return ""
    return orjson.dumps(value).decode()


class TwinStore:
    def __init__(self, db_path: Path, *, stale_seconds: float = 30.0) -> None:
        self.db_path = Path(db_path)
        self.stale_seconds = float(stale_seconds)
        self._conn: sqlite3.Connection | None = None
        self._lock = threading.RLock()

    # ------------------------------------------------------------- lifecycle
    def open(self) -> None:
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        conn = sqlite3.connect(str(self.db_path), timeout=5.0, check_same_thread=False)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA journal_mode=WAL")
        conn.execute("PRAGMA busy_timeout=5000")
        conn.execute("PRAGMA synchronous=NORMAL")
        conn.executescript(_SCHEMA)
        # No WebSocket survives a relay restart: whatever was online is now
        # offline and its projection is stale until the device reconnects.
        conn.execute("UPDATE devices SET online = 0, needs_snapshot = 1")
        conn.commit()
        self._conn = conn

    def close(self) -> None:
        with self._lock:
            if self._conn is not None:
                self._conn.close()
                self._conn = None

    @property
    def conn(self) -> sqlite3.Connection:
        if self._conn is None:
            raise RuntimeError("TwinStore is not open")
        return self._conn

    # --------------------------------------------------------------- helpers
    def _freshness(self, row: sqlite3.Row | dict | None, now: float) -> str:
        if row is None or not row["state_json"]:
            return "unknown"
        if row["online"] and not row["needs_snapshot"] and (now - float(row["received_at"] or 0)) <= self.stale_seconds:
            return "fresh"
        return "stale"

    def _row_device(self, device_id: str) -> sqlite3.Row | None:
        return self.conn.execute("SELECT * FROM devices WHERE device_id = ?", (device_id,)).fetchone()

    def _device_dict(self, row: sqlite3.Row | None, now: float) -> dict[str, Any] | None:
        if row is None:
            return None
        state = _loads(row["state_json"], {}) if row["state_json"] else {}
        return {
            "device_id": row["device_id"],
            "schema_version": int(row["schema_version"] or 0),
            "boot_id": row["boot_id"],
            "state_version": int(row["state_version"] or 0),
            "last_event_id": row["last_event_id"],
            "observed_at": row["observed_at"],
            "received_at": float(row["received_at"] or 0),
            "online": bool(row["online"]),
            "needs_snapshot": bool(row["needs_snapshot"]),
            "freshness": self._freshness(row, now),
            "state": state,
        }

    def _audit(
        self,
        event: str,
        *,
        device_id: str = "",
        request_id: str = "",
        task_id: str = "",
        command_id: str = "",
        boot_id: str = "",
        state_version: int = 0,
        detail: dict[str, Any] | None = None,
        ts: float | None = None,
    ) -> None:
        detail = detail or {}
        # Keep audit detail tiny and free of book text / secrets; callers pass
        # coded metadata only.
        clean = {str(k): v for k, v in detail.items() if v is not None}
        detail_json = _dumps(clean) if clean else ""
        if len(detail_json) > 1024:
            detail_json = detail_json[:1024]
        cur = self.conn.execute(
            "INSERT INTO audit_log(ts, event, device_id, request_id, task_id, command_id, boot_id, state_version, detail_json)"
            " VALUES(?,?,?,?,?,?,?,?,?)",
            (
                _now(ts),
                event[:64],
                device_id[:128],
                request_id[:64],
                task_id[:64],
                command_id[:64],
                boot_id[:128],
                int(state_version or 0),
                detail_json,
            ),
        )
        self.conn.execute(
            "DELETE FROM audit_log WHERE id <= (SELECT MAX(id) FROM audit_log) - ?",
            (AUDIT_RETENTION,),
        )
        _ = cur

    def _event_seen(self, device_id: str, boot_id: str, event_id: str, now: float) -> bool:
        """Return True when this event_id was already processed.

        Event ids are only unique within one device boot: a rebooted firmware
        may restart its sequence from the same value.
        """
        cur = self.conn.execute(
            "INSERT OR IGNORE INTO state_events(device_id, boot_id, event_id, received_at) VALUES(?,?,?,?)",
            (device_id, boot_id, event_id, now),
        )
        if cur.rowcount == 0:
            return True
        self.conn.execute(
            "DELETE FROM state_events WHERE device_id = ? AND rowid NOT IN ("
            " SELECT rowid FROM state_events WHERE device_id = ? ORDER BY received_at DESC LIMIT ?"
            ")",
            (device_id, device_id, EVENT_RETENTION_PER_DEVICE),
        )
        return False

    def _ensure_device(self, device_id: str) -> sqlite3.Row:
        row = self._row_device(device_id)
        if row is None:
            self.conn.execute("INSERT OR IGNORE INTO devices(device_id) VALUES(?)", (device_id,))
            row = self._row_device(device_id)
        assert row is not None
        return row

    def _set_needs_snapshot(self, device_id: str, value: bool, *, now: float, mark_online: bool = False) -> None:
        self.conn.execute(
            "UPDATE devices SET needs_snapshot = ?, online = CASE WHEN ? THEN 1 ELSE online END WHERE device_id = ?",
            (1 if value else 0, 1 if mark_online else 0, device_id),
        )

    # ------------------------------------------------------------ connection
    def mark_online(self, device_id: str, now: float | None = None) -> dict[str, Any] | None:
        moment = _now(now)
        with self._lock:
            self._ensure_device(device_id)
            self.conn.execute(
                "UPDATE devices SET online = 1, disconnected_at = 0 WHERE device_id = ?",
                (device_id,),
            )
            self.conn.commit()
            return self._device_dict(self._row_device(device_id), moment)

    def mark_offline(self, device_id: str, now: float | None = None) -> dict[str, Any] | None:
        moment = _now(now)
        with self._lock:
            row = self._row_device(device_id)
            if row is None:
                return None
            self.conn.execute(
                "UPDATE devices SET online = 0, disconnected_at = ? WHERE device_id = ?",
                (moment, device_id),
            )
            self.conn.commit()
            self._audit("device.offline", device_id=device_id, boot_id=row["boot_id"],
                        state_version=int(row["state_version"] or 0), ts=moment)
            self.conn.commit()
            return self._device_dict(self._row_device(device_id), moment)

    # ------------------------------------------------------------ state sync
    def apply_event(self, device_id: str, msg: Any, now: float | None = None) -> dict[str, Any]:
        """Apply one parsed device control state event.

        Returns ``{"accepted", "duplicate", "reason", "request_snapshot",
        "state_version", "boot_id"}``. Never raises for stale/gapped events.
        """
        moment = _now(now)
        with self._lock:
            if isinstance(msg, StateSnapshot):
                return self._apply_snapshot(device_id, msg, moment)
            if isinstance(msg, StateDelta):
                return self._apply_delta(device_id, msg, moment)
            if isinstance(msg, StateHeartbeat):
                return self._apply_heartbeat(device_id, msg, moment)
            if isinstance(msg, DeviceCapabilities):
                return self._apply_capabilities(device_id, msg, moment)
            return {"accepted": False, "duplicate": False, "reason": "unsupported_state_event",
                    "request_snapshot": False, "state_version": 0, "boot_id": ""}

    def _result(self, row: sqlite3.Row, *, accepted: bool, duplicate: bool, reason: str,
                request_snapshot: bool) -> dict[str, Any]:
        return {
            "accepted": accepted,
            "duplicate": duplicate,
            "reason": reason,
            "request_snapshot": request_snapshot,
            "state_version": int(row["state_version"] or 0),
            "boot_id": row["boot_id"],
        }

    def _apply_snapshot(self, device_id: str, msg: StateSnapshot, now: float) -> dict[str, Any]:
        row = self._ensure_device(device_id)
        if self._event_seen(device_id, msg.boot_id, msg.event_id, now):
            # A duplicate snapshot still proves the device is present; do not
            # let a reconnect resend reset the projection.
            self.conn.execute(
                "UPDATE devices SET online = 1, disconnected_at = 0 WHERE device_id = ?",
                (device_id,),
            )
            self.conn.commit()
            return self._result(row, accepted=False, duplicate=True, reason="duplicate_event",
                                request_snapshot=bool(row["needs_snapshot"]) and not row["state_json"])

        same_boot = bool(row["state_json"]) and row["boot_id"] == msg.boot_id
        current_version = int(row["state_version"] or 0)
        if same_boot and msg.state_version < current_version:
            self.conn.execute(
                "UPDATE devices SET online = 1, disconnected_at = 0 WHERE device_id = ?",
                (device_id,),
            )
            self._audit("state.snapshot_stale", device_id=device_id, boot_id=msg.boot_id,
                        state_version=current_version,
                        detail={"ignoredVersion": msg.state_version}, ts=now)
            self.conn.commit()
            return self._result(row, accepted=False, duplicate=False, reason="stale_version",
                                request_snapshot=False)

        payload = {
            "schema_version": msg.schema_version,
            "device": msg.device.model_dump(mode="json"),
            "reader": msg.reader.model_dump(mode="json"),
            "selection": msg.selection.model_dump(mode="json"),
            "playback": msg.playback.model_dump(mode="json"),
            "capabilities": {str(k)[:32]: bool(v) for k, v in msg.capabilities.items()},
            "ui": msg.ui.model_dump(mode="json"),
            "settings": msg.settings.model_dump(mode="json"),
        }
        self.conn.execute(
            "UPDATE devices SET schema_version = ?, boot_id = ?, state_version = ?, last_event_id = ?,"
            " observed_at = ?, received_at = ?, state_json = ?, online = 1, needs_snapshot = 0,"
            " disconnected_at = 0 WHERE device_id = ?",
            (
                int(msg.schema_version),
                msg.boot_id,
                int(msg.state_version),
                msg.event_id,
                msg.observed_at,
                now,
                json.dumps(payload, ensure_ascii=False, separators=(",", ":")),
                device_id,
            ),
        )
        self._audit("state.snapshot", device_id=device_id, boot_id=msg.boot_id,
                    state_version=int(msg.state_version), detail={"schema": msg.schema_version}, ts=now)
        self.conn.commit()
        row = self._row_device(device_id)
        assert row is not None
        return self._result(row, accepted=True, duplicate=False, reason="snapshot_applied",
                            request_snapshot=False)

    def _apply_delta(self, device_id: str, msg: StateDelta, now: float) -> dict[str, Any]:
        row = self._ensure_device(device_id)
        if self._event_seen(device_id, msg.boot_id, msg.event_id, now):
            return self._result(row, accepted=False, duplicate=True, reason="duplicate_event",
                                request_snapshot=bool(row["needs_snapshot"]))
        if not row["state_json"] or row["boot_id"] != msg.boot_id:
            self._set_needs_snapshot(device_id, True, now=now, mark_online=True)
            self._audit("state.resync_required", device_id=device_id, boot_id=msg.boot_id,
                        state_version=int(row["state_version"] or 0),
                        detail={"reason": "delta_without_snapshot"}, ts=now)
            self.conn.commit()
            row = self._row_device(device_id)
            assert row is not None
            return self._result(row, accepted=False, duplicate=False, reason="delta_without_snapshot",
                                request_snapshot=True)

        current_version = int(row["state_version"] or 0)
        if msg.state_version <= current_version:
            self._audit("state.delta_stale", device_id=device_id, boot_id=msg.boot_id,
                        state_version=current_version,
                        detail={"ignoredVersion": msg.state_version}, ts=now)
            self.conn.commit()
            return self._result(row, accepted=False, duplicate=False, reason="stale_version",
                                request_snapshot=False)

        base = msg.base_state_version
        if (base is not None and base != current_version) or msg.state_version != current_version + 1:
            self._set_needs_snapshot(device_id, True, now=now, mark_online=True)
            self._audit("state.resync_required", device_id=device_id, boot_id=msg.boot_id,
                        state_version=current_version,
                        detail={"base": base, "receivedVersion": msg.state_version}, ts=now)
            self.conn.commit()
            row = self._row_device(device_id)
            assert row is not None
            return self._result(row, accepted=False, duplicate=False, reason="version_gap",
                                request_snapshot=True)

        state = _loads(row["state_json"], {})
        if not isinstance(state, dict):
            state = {}
        for section, value in msg.changes.items():
            current = state.get(section)
            if isinstance(value, dict) and isinstance(current, dict):
                merged = dict(current)
                merged.update(value)
                state[section] = merged
            else:
                state[section] = value
        self.conn.execute(
            "UPDATE devices SET state_version = ?, last_event_id = ?, observed_at = ?, received_at = ?,"
            " state_json = ?, online = 1, needs_snapshot = 0, disconnected_at = 0 WHERE device_id = ?",
            (
                int(msg.state_version),
                msg.event_id,
                msg.observed_at,
                now,
                json.dumps(state, ensure_ascii=False, separators=(",", ":")),
                device_id,
            ),
        )
        self.conn.commit()
        row = self._row_device(device_id)
        assert row is not None
        return self._result(row, accepted=True, duplicate=False, reason="delta_applied",
                            request_snapshot=False)

    def _apply_heartbeat(self, device_id: str, msg: StateHeartbeat, now: float) -> dict[str, Any]:
        row = self._ensure_device(device_id)
        if self._event_seen(device_id, msg.boot_id, msg.event_id, now):
            return self._result(row, accepted=False, duplicate=True, reason="duplicate_event",
                                request_snapshot=bool(row["needs_snapshot"]))
        if not row["state_json"] or row["boot_id"] != msg.boot_id:
            self._set_needs_snapshot(device_id, True, now=now, mark_online=True)
            self._audit("state.resync_required", device_id=device_id, boot_id=msg.boot_id,
                        state_version=int(row["state_version"] or 0),
                        detail={"reason": "heartbeat_unknown_boot"}, ts=now)
            self.conn.commit()
            row = self._row_device(device_id)
            assert row is not None
            return self._result(row, accepted=False, duplicate=False, reason="heartbeat_unknown_boot",
                                request_snapshot=True)

        current_version = int(row["state_version"] or 0)
        if msg.state_version > current_version:
            # Heartbeat says the device moved on but we missed the deltas.
            self._set_needs_snapshot(device_id, True, now=now, mark_online=True)
            self._audit("state.resync_required", device_id=device_id, boot_id=msg.boot_id,
                        state_version=current_version,
                        detail={"heartbeatVersion": msg.state_version}, ts=now)
            self.conn.commit()
            row = self._row_device(device_id)
            assert row is not None
            return self._result(row, accepted=False, duplicate=False, reason="heartbeat_version_ahead",
                                request_snapshot=True)
        # Same boot and state version at or behind current: refresh liveness.
        self.conn.execute(
            "UPDATE devices SET online = 1, received_at = ?, disconnected_at = 0,"
            " observed_at = CASE WHEN ? = '' THEN observed_at ELSE ? END WHERE device_id = ?",
            (now, msg.observed_at, msg.observed_at, device_id),
        )
        self.conn.commit()
        row = self._row_device(device_id)
        assert row is not None
        return self._result(row, accepted=True, duplicate=False, reason="heartbeat",
                            request_snapshot=False)

    def _apply_capabilities(self, device_id: str, msg: DeviceCapabilities, now: float) -> dict[str, Any]:
        row = self._ensure_device(device_id)
        if not row["state_json"]:
            self._set_needs_snapshot(device_id, True, now=now, mark_online=True)
            self.conn.commit()
            row = self._row_device(device_id)
            assert row is not None
            return self._result(row, accepted=False, duplicate=False, reason="capabilities_without_snapshot",
                                request_snapshot=True)
        state = _loads(row["state_json"], {})
        caps = state.get("capabilities") if isinstance(state.get("capabilities"), dict) else {}
        caps = dict(caps)
        caps.update({str(k)[:32]: bool(v) for k, v in msg.capabilities.items()})
        state["capabilities"] = caps
        self.conn.execute(
            "UPDATE devices SET state_json = ?, online = 1 WHERE device_id = ?",
            (json.dumps(state, ensure_ascii=False, separators=(",", ":")), device_id),
        )
        self.conn.commit()
        row = self._row_device(device_id)
        assert row is not None
        return self._result(row, accepted=True, duplicate=False, reason="capabilities",
                            request_snapshot=False)

    # --------------------------------------------------------------- queries
    def get_device(self, device_id: str, now: float | None = None) -> dict[str, Any] | None:
        moment = _now(now)
        with self._lock:
            return self._device_dict(self._row_device(device_id), moment)

    def list_devices(self, now: float | None = None) -> list[dict[str, Any]]:
        moment = _now(now)
        with self._lock:
            rows = self.conn.execute("SELECT * FROM devices ORDER BY device_id").fetchall()
            return [self._device_dict(row, moment) for row in rows if row is not None]

    # -------------------------------------------------------------- commands
    def _row_command(self, row: sqlite3.Row | None) -> dict[str, Any] | None:
        if row is None:
            return None
        result: dict[str, Any] = {
            "command_id": row["command_id"],
            "device_id": row["device_id"],
            "task_id": row["task_id"],
            "request_id": row["request_id"],
            "action": row["action"],
            "params": _loads(row["params_json"], {}) or {},
            "status": row["status"],
            "risk": row["risk"],
            "priority": row["priority"],
            "requires_confirmation": bool(row["requires_confirmation"]),
            "actor": row["actor"],
            "created_at": float(row["created_at"] or 0),
            "updated_at": float(row["updated_at"] or 0),
            "expires_at": float(row["expires_at"] or 0),
            "completed_at": float(row["completed_at"] or 0),
            "result": _loads(row["result_json"], {}) if row["result_json"] else {},
            "error_code": row["error_code"],
            "error_message": row["error_message"],
            "started_state_version": int(row["started_state_version"] or 0),
            "completed_state_version": int(row["completed_state_version"] or 0),
            "stage": row["stage"],
        }
        return result

    def create_command(self, record: dict[str, Any]) -> dict[str, Any]:
        """Insert a new command row. Callers check duplicates first."""
        now = _now(record.get("created_at"))
        with self._lock:
            self.conn.execute(
                "INSERT INTO commands(command_id, device_id, task_id, request_id, action, params_json,"
                " status, risk, priority, requires_confirmation, actor, created_at, updated_at, expires_at)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                (
                    record["command_id"],
                    record["device_id"],
                    record.get("task_id", ""),
                    record.get("request_id", ""),
                    record["action"],
                    _dumps(record.get("params") or {}),
                    record.get("status", "pending"),
                    record.get("risk", "L0"),
                    record.get("priority", "normal"),
                    1 if record.get("requires_confirmation") else 0,
                    record.get("actor", ""),
                    float(record.get("created_at", now)),
                    float(record.get("updated_at", now)),
                    float(record.get("expires_at", 0)),
                ),
            )
            self.conn.commit()
            return self.get_command(record["command_id"])  # type: ignore[return-value]

    def update_command(self, command_id: str, *, now: float | None = None, **fields: Any) -> dict[str, Any] | None:
        unknown = set(fields) - set(_TRACKED_FIELDS)
        if unknown:
            raise ValueError(f"unknown command fields: {sorted(unknown)}")
        sets: list[str] = []
        params: list[Any] = []
        for key, value in fields.items():
            if key in _JSON_FIELDS:
                sets.append(f"{key}_json = ?")
                params.append(_dumps(value if value is not None else {}))
            elif key == "requires_confirmation":
                sets.append("requires_confirmation = ?")
                params.append(1 if value else 0)
            elif key in ("started_state_version", "completed_state_version"):
                sets.append(f"{key} = ?")
                params.append(int(value or 0))
            elif key in ("created_at", "updated_at", "expires_at", "completed_at"):
                sets.append(f"{key} = ?")
                params.append(float(value or 0))
            else:
                sets.append(f"{key} = ?")
                params.append(value)
        if "updated_at" not in fields:
            sets.append("updated_at = ?")
            params.append(_now(now))
        params.append(command_id)
        with self._lock:
            self.conn.execute(f"UPDATE commands SET {', '.join(sets)} WHERE command_id = ?", params)
            self.conn.commit()
            return self.get_command(command_id)

    def get_command(self, command_id: str) -> dict[str, Any] | None:
        with self._lock:
            row = self.conn.execute("SELECT * FROM commands WHERE command_id = ?", (command_id,)).fetchone()
            return self._row_command(row)

    def list_commands(
        self, device_id: str, *, limit: int = 50, status: str | None = None
    ) -> list[dict[str, Any]]:
        limit = max(1, min(500, int(limit)))
        sql = "SELECT * FROM commands WHERE device_id = ?"
        params: list[Any] = [device_id]
        if status:
            sql += " AND status = ?"
            params.append(status)
        sql += " ORDER BY created_at DESC, rowid DESC LIMIT ?"
        params.append(limit)
        with self._lock:
            rows = self.conn.execute(sql, params).fetchall()
            return [self._row_command(r) for r in rows if r is not None]  # type: ignore[misc]

    def pending_commands(self, device_id: str) -> list[dict[str, Any]]:
        with self._lock:
            rows = self.conn.execute(
                "SELECT * FROM commands WHERE device_id = ? AND status IN"
                " ('pending','sent','accepted','executing','cancel_requested')"
                " ORDER BY created_at, rowid",
                (device_id,),
            ).fetchall()
            return [self._row_command(r) for r in rows if r is not None]  # type: ignore[misc]

    # ---------------------------------------------------------- book catalog
    def save_catalog(self, device_id: str, books: list[dict[str, str]]) -> None:
        with self._lock:
            self.conn.execute(
                "INSERT INTO book_catalog(device_id, books_json, updated_at) VALUES (?, ?, ?) "
                "ON CONFLICT(device_id) DO UPDATE SET books_json=excluded.books_json, updated_at=excluded.updated_at",
                (device_id, orjson.dumps(books).decode(), time.time()),
            )
            self.conn.commit()

    def get_catalog(self, device_id: str) -> list[dict[str, str]]:
        with self._lock:
            row = self.conn.execute(
                "SELECT books_json FROM book_catalog WHERE device_id = ?", (device_id,)
            ).fetchone()
        return orjson.loads(row["books_json"]) if row else []

    # ----------------------------------------------------------------- audit
    def audit(self, event: str, **kwargs: Any) -> None:
        with self._lock:
            self._audit(event, **kwargs)
            self.conn.commit()

    def list_audit(self, device_id: str = "", *, limit: int = 100) -> list[dict[str, Any]]:
        limit = max(1, min(1000, int(limit)))
        with self._lock:
            if device_id:
                rows = self.conn.execute(
                    "SELECT * FROM audit_log WHERE device_id = ? ORDER BY id DESC LIMIT ?",
                    (device_id, limit),
                ).fetchall()
            else:
                rows = self.conn.execute(
                    "SELECT * FROM audit_log ORDER BY id DESC LIMIT ?", (limit,)
                ).fetchall()
        return [
            {
                "id": r["id"],
                "ts": float(r["ts"]),
                "event": r["event"],
                "device_id": r["device_id"],
                "request_id": r["request_id"],
                "task_id": r["task_id"],
                "command_id": r["command_id"],
                "boot_id": r["boot_id"],
                "state_version": int(r["state_version"]),
                "detail": _loads(r["detail_json"], {}) if r["detail_json"] else {},
            }
            for r in rows
        ]

    # -------------------------------------------------- command lifecycle help
    def record_command_frame(self, device_id: str, msg: Any, now: float | None = None) -> dict[str, Any] | None:
        """Apply a device command lifecycle frame and return the command row.

        Unknown command ids return None (the service records an audit entry).
        Terminal commands ignore later duplicate frames.
        """
        moment = _now(now)
        if isinstance(msg, (CommandAccepted, CommandProgress, CommandResult, CommandRejected)):
            command_id = msg.command_id
        else:
            return None
        with self._lock:
            current = self.get_command(command_id)
            if current is None or current["device_id"] != device_id:
                return None
            if current["status"] in TERMINAL_COMMAND_STATUSES:
                return current
            if isinstance(msg, CommandAccepted):
                if current["status"] in ("pending", "sent"):
                    updated = self.update_command(
                        command_id,
                        status="accepted",
                        started_state_version=msg.state_version,
                        now=moment,
                    )
                    self._audit("command.accepted", device_id=device_id, command_id=command_id,
                                task_id=current["task_id"], request_id=current["request_id"],
                                state_version=msg.state_version, ts=moment)
                    self.conn.commit()
                    return updated
                return current
            if isinstance(msg, CommandProgress):
                updated = self.update_command(
                    command_id, status="executing", stage=msg.stage, now=moment
                )
                self._audit("command.progress", device_id=device_id, command_id=command_id,
                            task_id=current["task_id"], request_id=current["request_id"],
                            state_version=msg.state_version, detail={"stage": msg.stage}, ts=moment)
                self.conn.commit()
                return updated
            if isinstance(msg, CommandResult):
                status = msg.status  # succeeded | failed | cancelled
                error_code = msg.error.code if msg.error else ""
                error_message = msg.error.message if msg.error else ""
                if status == "cancelled" and not error_code:
                    error_code = "CANCELLED"
                updated = self.update_command(
                    command_id,
                    status=status,
                    result=msg.result,
                    error_code=error_code,
                    error_message=error_message,
                    started_state_version=msg.started_state_version or current["started_state_version"],
                    completed_state_version=msg.completed_state_version,
                    completed_at=moment,
                    now=moment,
                )
                self._audit(f"command.{status}", device_id=device_id, command_id=command_id,
                            task_id=current["task_id"], request_id=current["request_id"],
                            boot_id=msg.boot_id, state_version=msg.completed_state_version,
                            detail={"code": error_code or None}, ts=moment)
                self.conn.commit()
                return updated
            if isinstance(msg, CommandRejected):
                updated = self.update_command(
                    command_id,
                    status="rejected",
                    error_code=msg.code,
                    error_message=msg.message,
                    completed_at=moment,
                    now=moment,
                )
                self._audit("command.rejected", device_id=device_id, command_id=command_id,
                            task_id=current["task_id"], request_id=current["request_id"],
                            boot_id=msg.boot_id, state_version=msg.state_version,
                            detail={"code": msg.code}, ts=moment)
                self.conn.commit()
                return updated
        return None


TERMINAL_COMMAND_STATUSES = frozenset(
    {"succeeded", "failed", "cancelled", "rejected", "expired", "timeout"}
)
