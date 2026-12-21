"""Test environment: mock providers, a fixed device token, no external I/O."""

from __future__ import annotations

import os
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

# Must be set before relay.config first reads the environment.
os.environ.setdefault("RELAY_ENV", "test")
os.environ.setdefault("RELAY_LOG_LEVEL", "WARNING")
os.environ.setdefault("RELAY_DEVICE_TOKEN", "test-device-token")
os.environ.setdefault("RELAY_ADMIN_TOKEN", "test-admin-token")
os.environ.setdefault("ALLOWED_DEVICE_IDS", "debug-client")
os.environ.setdefault("ASR_PROVIDER", "mock")
os.environ.setdefault("LLM_PROVIDER", "mock")
os.environ.setdefault("MOCK_ASR_PARTIAL_INTERVAL_MS", "200")
os.environ.setdefault("MOCK_ASR_FINAL_DELAY_MS", "50")
os.environ.setdefault("MOCK_LLM_DELTA_INTERVAL_MS", "10")
os.environ.setdefault("MOCK_LLM_DELTA_CHARS", "4")
# Session-scoped scratch dirs: the learning and pomodoro stores open in every
# TestClient lifespan, and the default run/learning + run/pomodoro would land
# in the checkout.
os.environ.setdefault("RELAY_LEARNING_DIR", tempfile.mkdtemp(prefix="relay-learning-test-"))
os.environ.setdefault("RELAY_POMODORO_DIR", tempfile.mkdtemp(prefix="relay-pomodoro-test-"))
os.environ.setdefault("RELAY_PIGEON_DIR", tempfile.mkdtemp(prefix="relay-pigeon-test-"))
os.environ.setdefault("RELAY_DEVICE_DIR", tempfile.mkdtemp(prefix="relay-devices-test-"))
os.environ.setdefault("RELAY_LIBRARY_DIR", tempfile.mkdtemp(prefix="relay-library-test-"))
os.environ.setdefault("RELAY_TWIN_DIR", tempfile.mkdtemp(prefix="relay-twin-test-"))
# Capacity overrides saved by /admin: never write them into the checkout.
os.environ.setdefault("RELAY_RUNTIME_DIR", tempfile.mkdtemp(prefix="relay-runtime-test-"))
# Parse uploads inline in tests: the response is terminal, no polling race.
os.environ.setdefault("BOOK_INGEST_SYNC", "1")
