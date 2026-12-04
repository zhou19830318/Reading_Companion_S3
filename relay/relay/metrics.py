"""Prometheus metrics (docs section 17.5.5).

No label ever carries user text, audio, tokens or request ids: cardinality
stays bounded and /metrics leaks nothing sensitive. ``snapshot`` feeds the
/admin telemetry section from the same objects.
"""

from __future__ import annotations

import os

from prometheus_client import Counter, Gauge, Histogram

voice_sessions_total = Counter(
    "voice_sessions_total",
    "Finished voice sessions by result",
    ["result"],
)
voice_sessions_active = Gauge(
    "voice_sessions_active",
    "Voice sessions currently active",
)
audio_frames_received_total = Counter(
    "audio_frames_received_total",
    "Binary audio frames received from devices",
)
audio_frames_dropped_total = Counter(
    "audio_frames_dropped_total",
    "Binary audio frames dropped (overflow/oversize/after end)",
)
asr_requests_total = Counter(
    "asr_requests_total",
    "ASR upstream requests by result",
    ["result"],
)
llm_requests_total = Counter(
    "llm_requests_total",
    "LLM upstream requests by result",
    ["result"],
)
reader_queries_total = Counter(
    "reader_queries_total",
    "Citation-grounded reader queries by result",
    ["result"],
)
reader_query_ms = Histogram(
    "reader_query_ms",
    "Reader query latency in milliseconds (retrieval + model + validation)",
    buckets=(200, 500, 1000, 2000, 4000, 8000, 15000, 30000, 60000, 120000),
)
summary_requests_total = Counter(
    "summary_requests_total",
    "Book summary requests by scope and result",
    ["scope", "result"],
)
summary_latency_ms = Histogram(
    "summary_latency_ms",
    "Summary generation latency in milliseconds",
    buckets=(200, 500, 1000, 2000, 4000, 8000, 15000, 30000, 60000),
)
t2i_requests_total = Counter(
    "t2i_requests_total",
    "Text-to-image generation requests by result",
    ["result"],
)
voice_latency_ms = Histogram(
    "voice_latency_ms",
    "Per-stage voice latency in milliseconds",
    ["stage"],
    buckets=(100, 200, 300, 500, 800, 1200, 2000, 3000, 5000, 10000, 30000),
)
upstream_reconnects_total = Counter(
    "upstream_reconnects_total",
    "Upstream reconnect/retry attempts",
    ["provider"],
)
websocket_disconnects_total = Counter(
    "websocket_disconnects_total",
    "Device WebSocket disconnects by reason",
    ["reason"],
)
ws_connections_active = Gauge(
    "ws_connections_active",
    "Device WebSocket connections currently open",
)
weather_requests_total = Counter(
    "weather_requests_total",
    "Calendar weather requests by result",
    ["result"],
)
tts_requests_total = Counter(
    "tts_requests_total",
    "Text-to-speech rounds by result",
    ["result"],
)
tts_first_audio_ms = Histogram(
    "tts_first_audio_ms",
    "Time from tts.start to the first PCM frame",
    buckets=(200, 400, 700, 1000, 1500, 2000, 3000, 5000, 8000, 15000),
)
tts_cache_events_total = Counter(
    "tts_cache_events_total",
    "Decoded TTS segment cache lookups by result",
    ["result"],
)
admin_auth_failures_total = Counter(
    "admin_auth_failures_total",
    "Admin page authentication failures by reason",
    ["reason"],
)
runtime_limit_changes_total = Counter(
    "runtime_limit_changes_total",
    "Runtime capacity limit changes by action",
    ["action"],
)
ws_rejected_total = Counter(
    "ws_rejected_total",
    "Connections or sessions rejected by capacity limits",
    ["reason"],
)
relay_process_rss_bytes = Gauge(
    "relay_process_rss_bytes",
    "Relay process resident set size",
)


def observe_rss() -> None:
    """Cheap RSS sampler; called by the metrics endpoint itself."""
    try:
        with open("/proc/self/statm", "rb") as fh:
            pages = int(fh.read().split()[1])
        relay_process_rss_bytes.set(pages * os.sysconf("SC_PAGE_SIZE"))
    except (OSError, ValueError, IndexError):
        pass


# What /admin/metrics exposes. Listing the objects explicitly keeps the
# python/process default collectors (and their label sets) out of the payload.
_ADMIN_METRICS = (
    voice_sessions_total,
    voice_sessions_active,
    audio_frames_received_total,
    audio_frames_dropped_total,
    asr_requests_total,
    llm_requests_total,
    reader_queries_total,
    reader_query_ms,
    summary_requests_total,
    summary_latency_ms,
    t2i_requests_total,
    voice_latency_ms,
    upstream_reconnects_total,
    websocket_disconnects_total,
    ws_connections_active,
    weather_requests_total,
    tts_requests_total,
    tts_first_audio_ms,
    tts_cache_events_total,
    admin_auth_failures_total,
    runtime_limit_changes_total,
    ws_rejected_total,
    relay_process_rss_bytes,
)


def snapshot() -> list[dict[str, object]]:
    """(name, labels, value) of every relay metric, for the admin page."""
    observe_rss()
    rows: list[dict[str, object]] = []
    for metric in _ADMIN_METRICS:
        for family in metric.collect():
            for sample in family.samples:
                rows.append(
                    {"name": sample.name, "labels": dict(sample.labels), "value": sample.value}
                )
    return rows
