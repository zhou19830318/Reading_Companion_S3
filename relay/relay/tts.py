"""edge-tts to 16 kHz mono PCM, streamed as WebSocket binary frames.

The firmware has no audio decoder (``HalAudio::writePcm`` takes int16 PCM at a
fixed 16 kHz), and edge-tts can only emit MP3 — its ``outputFormat`` is pinned
to ``audio-24khz-48kbitrate-mono-mp3`` upstream. So the relay does the decoding
and resampling and hands the device raw samples. ``miniaudio`` ships as a pip
wheel with a bundled decoder, which keeps this a Python dependency rather than a
system package.

Synthesis is segmented: a whole page would be minutes of audio and the device
only buffers two seconds, so the text is cut into short segments that are
synthesised ahead of playback and pipelined. That way a ~1 s synthesis cost
never becomes a gap in the audio; the queue's backpressure paces production to
the device's consumption.

Decoded PCM is cached (``TTS_CACHE_MB``), keyed by voice and segment text: re-
reading a page, returning to it after a page turn, or a second device opening
the same dictionary card then starts speaking immediately instead of paying the
edge-tts dial plus the MP3 decode again.

Both third-party imports are lazy: a deployment that does not want TTS can leave
``edge-tts``/``miniaudio`` uninstalled and still boot — ``available()`` reports
why it is off instead of the process failing at import time.
"""

from __future__ import annotations

import asyncio
import html
import logging
import re
from collections import OrderedDict
from collections.abc import AsyncIterator

from . import metrics
from .config import Settings
from .transcript import strip_symbols

log = logging.getLogger("relay.tts")

SAMPLE_RATE = 16000
FRAME_BYTES = 8192  # one WebSocket binary message = 256 ms at 16 kHz mono
# Characters per synthesis segment. 120 CJK characters is ~30 s of audio, so
# segment boundaries are rarer and edge-tts has more context for natural
# prosody; a ~1 s synthesis round still hides behind the previous segment and
# the two-deep pipeline stays under a couple of megabytes per connection.
SEGMENT_CHARS = 120
PIPELINE_DEPTH = 2
SEGMENT_BREAKS = "。！？!?；;\n\r"
SOFT_BREAKS = "，、,：:）)】》"


class TtsError(Exception):
    def __init__(self, code: str, status: int = 502):
        super().__init__(code)
        self.code, self.status = code, status


# Decoded PCM per (voice, segment text); those two are the only inputs to the
# synthesis, so a hit is the same audio the provider would have returned. The
# bound is TTS_CACHE_MB, evicted least-recently-used first.
_cache: OrderedDict[tuple[str, ...], bytes] = OrderedDict()
_cache_bytes = 0


def _load_modules() -> tuple[object, object] | None:
    try:
        import edge_tts  # noqa: F401
        import miniaudio  # noqa: F401
    except ImportError:
        return None
    return edge_tts, miniaudio


def available() -> bool:
    return _load_modules() is not None


def voice_for(settings: Settings, lang: str) -> str:
    """Chinese unless the caller asked for English; unknown languages read Chinese.

    The device sends the card's language explicitly (a Hanzi card is zh, a word
    card is en) rather than letting the relay guess from the text: an English
    word inside a Chinese page must still be spoken by the English voice.
    """
    return settings.tts_voice_en if str(lang).lower().startswith("en") else settings.tts_voice_zh


_FENCE_RE = re.compile(r"^[ \t]*(?:`{3,}|~{3,})")
_HEADING_RE = re.compile(r"^[ \t]{0,3}#{1,6}(?:[ \t]+|$)")
_QUOTE_RE = re.compile(r"^[ \t]{0,3}>[ \t]?")
_BULLET_RE = re.compile(r"^[ \t]*(?:[-*+]|[•●▪◦])[ \t]+")
_HR_RE = re.compile(r"^[ \t]{0,3}([-*_])(?:[ \t]*\1){2,}[ \t]*$")
_SETEXT_RE = re.compile(r"^[ \t]{0,3}(?:=+|-+)[ \t]*$")
_TABLE_SEP_RE = re.compile(r"^[ \t]*\|?[ \t]*:?-{3,}:?[ \t]*(?:\|[ \t]*:?-{3,}:?[ \t]*)+\|?[ \t]*$")
_REF_DEF_RE = re.compile(r"^[ \t]*\[[^\]]+\]:[ \t]*\S.*$")
_IMAGE_RE = re.compile(r"!\[([^\]]*)\]\([^)]*\)")
_LINK_RE = re.compile(r"\[([^\]]+)\]\([^)]*\)")
_REF_LINK_RE = re.compile(r"\[([^\]]+)\]\[[^\]]*\]")
_HTML_BR_RE = re.compile(r"<br\s*/?>", re.IGNORECASE)
_HTML_TAG_RE = re.compile(r"</?[A-Za-z][^>]*>")


def _is_space(ch: str) -> bool:
    return ch in " \t\r"


def _is_ascii_alnum(ch: str) -> bool:
    return ("0" <= ch <= "9") or ("a" <= ch <= "z") or ("A" <= ch <= "Z")


def _is_boundary(ch: str) -> bool:
    if ch == "" or ch.isspace():
        return True
    # Treat CJK and other non-ASCII prose characters as word boundaries so
    # Chinese emphasis such as 这是*重点*文字 loses its markers.
    if ord(ch) > 0x7F:
        return True
    return ch in ",.;:!?\"'()[]<>/-_"


def _opens_marker(prev: str, nxt: str, marker: str) -> bool:
    if not nxt or nxt.isspace() or not _is_boundary(prev):
        return False
    return _is_ascii_alnum(nxt) if marker == "_" else True


def _closes_marker(prev: str, nxt: str, marker: str) -> bool:
    if not prev or prev.isspace():
        return False
    if nxt and not _is_boundary(nxt):
        return False
    return _is_ascii_alnum(prev) if marker == "_" else True


def _strip_inline_markers(line: str) -> str:
    """Drop inline code/emphasis markers while keeping arithmetic stars."""
    out: list[str] = []
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if ch == "`":
            i += 1
            continue
        if ch in "*_~":
            j = i + 1
            while j < n and line[j] == ch:
                j += 1
            if j - i >= 2:
                i = j
                continue
            prev = line[i - 1] if i > 0 else ""
            nxt = line[i + 1] if i + 1 < n else ""
            if ch != "~" and (_opens_marker(prev, nxt, ch) or _closes_marker(prev, nxt, ch)):
                i += 1
                continue
        out.append(ch)
        i += 1
    return "".join(out)


def strip_markdown(text: str) -> str:
    """Turn model Markdown into plain text suitable for speech synthesis.

    The LLM is asked for spoken prose, but may still return Markdown. TTS must
    never vocalise markup markers, links, tables or emoji, so strip them here
    before splitting into synthesis segments.
    """
    if not text:
        return ""
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    text = _HTML_BR_RE.sub("\n", text)
    text = _HTML_TAG_RE.sub("", text)
    text = _IMAGE_RE.sub(r"\1", text)
    text = _LINK_RE.sub(r"\1", text)
    text = _REF_LINK_RE.sub(r"\1", text)
    text = html.unescape(text)

    lines: list[str] = []
    for raw_line in text.split("\n"):
        line = raw_line
        if (
            _FENCE_RE.match(line)
            or _HR_RE.match(line)
            or _SETEXT_RE.match(line)
            or _REF_DEF_RE.match(line)
            or _TABLE_SEP_RE.match(line)
        ):
            continue
        while _QUOTE_RE.match(line):
            line = _QUOTE_RE.sub("", line, count=1)
        line = _HEADING_RE.sub("", line, count=1)
        line = _BULLET_RE.sub("", line, count=1)
        line = line.replace("|", " ")
        line = _strip_inline_markers(line)
        line = strip_symbols(line)
        lines.append(line.rstrip())

    out = "\n".join(lines).strip()
    return re.sub(r"\n{3,}", "\n\n", out)


def normalize_text(text: str) -> str:
    """Collapse whitespace and drop control characters.

    Layout text arrives with hard line breaks from the reader's page model;
    feeding those to the synthesiser produces unnatural long pauses, so a line
    break becomes a space unless it already follows sentence punctuation.
    """
    out: list[str] = []
    for ch in text:
        if ch in "\r\t":
            out.append(" ")
        elif ch == "\n":
            previous = out[-1] if out else ""
            out.append(" " if previous and previous not in SEGMENT_BREAKS else "")
        elif ch.isprintable() or ch == "\n":
            out.append(ch)
    return " ".join("".join(out).split()).strip()


def segment_text(text: str, limit: int = SEGMENT_CHARS) -> list[str]:
    """Split into synthesis segments at sentence, then clause, then character.

    Preferring a sentence break keeps prosody natural; the soft break exists so
    a long Chinese sentence (no spaces, punctuation only at the end) still cuts
    near a comma instead of mid-phrase.
    """
    if limit < 8:
        limit = 8
    segments: list[str] = []
    rest = text.strip()
    while rest:
        if len(rest) <= limit:
            segments.append(rest)
            break
        window = rest[:limit]
        cut = -1
        for index in range(len(window) - 1, 0, -1):
            if window[index] in SEGMENT_BREAKS:
                cut = index + 1
                break
        if cut <= 0:
            for index in range(len(window) - 1, 0, -1):
                if window[index] in SOFT_BREAKS:
                    cut = index + 1
                    break
        if cut <= 0:
            cut = limit
        segments.append(rest[:cut].strip())
        rest = rest[cut:].strip()
    return [segment for segment in segments if segment]


async def _synthesize_mp3(
    edge_tts: object,
    text: str,
    voice: str,
    timeout: float,
    rate: str = "+0%",
    volume: str = "+0%",
    pitch: str = "+0Hz",
) -> bytes:
    """One segment of MP3 with the operator's prosody. Raises TtsError."""

    async def collect() -> bytes:
        communicate = edge_tts.Communicate(  # type: ignore[attr-defined]
            text, voice, rate=rate, volume=volume, pitch=pitch
        )
        buffer = bytearray()
        async for chunk in communicate.stream():
            if chunk.get("type") == "audio":
                buffer.extend(chunk["data"])
                if len(buffer) > 8 * 1024 * 1024:
                    raise TtsError("upstream_too_large")
        return bytes(buffer)

    try:
        mp3 = await asyncio.wait_for(collect(), timeout=timeout)
    except asyncio.TimeoutError as exc:
        raise TtsError("upstream_timeout", 504) from exc
    except TtsError:
        raise
    except Exception as exc:  # edge-tts raises aiohttp/websocket errors of many types
        raise TtsError("upstream_failed") from exc
    if not mp3:
        raise TtsError("upstream_empty")
    return mp3


async def preview_mp3(
    text: str,
    voice: str,
    *,
    rate: str = "+0%",
    volume: str = "+0%",
    pitch: str = "+0Hz",
    timeout: float = 15.0,
) -> bytes:
    """One MP3 of the operator's sample text, for the /admin 试听 button.

    No caching: a preview is a one-off and must not evict device segments.
    """
    modules = _load_modules()
    if modules is None:
        raise TtsError("tts_unavailable", 503)
    return await _synthesize_mp3(
        modules[0], text, voice, timeout, rate=rate, volume=volume, pitch=pitch
    )


def _decode_pcm(miniaudio: object, mp3: bytes) -> bytes:
    """MP3 -> 16 kHz mono signed 16-bit little-endian PCM."""
    try:
        decoded = miniaudio.decode(  # type: ignore[attr-defined]
            mp3,
            output_format=miniaudio.SampleFormat.SIGNED16,  # type: ignore[attr-defined]
            nchannels=1,
            sample_rate=SAMPLE_RATE,
        )
    except Exception as exc:
        raise TtsError("decode_failed") from exc
    return decoded.samples.tobytes()


def cache_clear() -> None:
    """Drop every cached segment (tests, and an operator-facing reset)."""
    global _cache_bytes
    _cache.clear()
    _cache_bytes = 0


def cache_stats(settings: Settings) -> dict[str, int]:
    return {
        "entries": len(_cache),
        "bytes": _cache_bytes,
        "capacityBytes": settings.tts_cache_mb * 1024 * 1024,
    }


def _cache_key(voice: str, text: str, settings: Settings) -> tuple[str, ...]:
    """A tuning change produces different audio, so the prosody is part of it."""
    return (voice, settings.tts_rate, settings.tts_volume, settings.tts_pitch, text)


def _cache_lookup(voice: str, text: str, settings: Settings) -> bytes | None:
    if settings.tts_cache_mb <= 0:
        return None
    key = _cache_key(voice, text, settings)
    pcm = _cache.get(key)
    if pcm is None:
        metrics.tts_cache_events_total.labels(result="miss").inc()
        return None
    _cache.move_to_end(key)
    metrics.tts_cache_events_total.labels(result="hit").inc()
    return pcm


def _cache_store(voice: str, text: str, pcm: bytes, settings: Settings) -> None:
    global _cache_bytes
    capacity = settings.tts_cache_mb * 1024 * 1024
    if capacity <= 0 or len(pcm) > capacity // 2:
        # One oversized segment would evict everything else for no gain.
        return
    key = _cache_key(voice, text, settings)
    previous = _cache.pop(key, None)
    if previous is not None:
        _cache_bytes -= len(previous)
    _cache[key] = pcm
    _cache_bytes += len(pcm)
    while _cache_bytes > capacity and _cache:
        _, dropped = _cache.popitem(last=False)
        _cache_bytes -= len(dropped)
        metrics.tts_cache_events_total.labels(result="evicted").inc()


def prepare(text: str, settings: Settings) -> tuple[str, bool]:
    """Normalise and cap the text. Returns (speakable text, was_truncated)."""
    cleaned = normalize_text(strip_markdown(text))
    truncated = len(cleaned) > settings.tts_max_chars
    return (cleaned[: settings.tts_max_chars] if truncated else cleaned), truncated


async def pcm_frames(text: str, voice: str, settings: Settings) -> AsyncIterator[bytes]:
    """Yield PCM frames for ``text``, synthesising ahead of playback.

    The producer owns the timing: it fills a small queue of decoded segments and
    blocks once the device is behind, so memory stays bounded per connection
    while segment boundaries stay inaudible.
    """
    modules = _load_modules()
    if modules is None:
        raise TtsError("unavailable", 503)
    edge_tts, miniaudio = modules

    if not text.strip():
        raise TtsError("bad_text", 400)

    segments = segment_text(text, settings.tts_segment_chars)
    # Items are decoded PCM, a producer failure to re-raise, or None for "done".
    # The failure travels through the queue because the producer runs as a task:
    # a task's exception would otherwise be swallowed and the route would report
    # a clean tts.end after half a page.
    queue: asyncio.Queue[object] = asyncio.Queue(maxsize=PIPELINE_DEPTH)

    async def put(item: object) -> None:
        try:
            await queue.put(item)
        except asyncio.CancelledError:
            raise
        except Exception:  # consumer gone; nothing left to report to
            pass

    async def produce() -> None:
        try:
            for segment in segments:
                cached = _cache_lookup(voice, segment, settings)
                if cached is not None:
                    await put(cached)
                    continue
                mp3 = await _synthesize_mp3(
                    edge_tts,
                    segment,
                    voice,
                    settings.tts_timeout_s,
                    settings.tts_rate,
                    settings.tts_volume,
                    settings.tts_pitch,
                )
                pcm = await asyncio.to_thread(_decode_pcm, miniaudio, mp3)
                _cache_store(voice, segment, pcm, settings)
                await put(pcm)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            await put(exc)
        await put(None)

    producer = asyncio.create_task(produce())
    try:
        while True:
            block = await queue.get()
            if block is None:
                break
            if isinstance(block, BaseException):
                raise block
            for offset in range(0, len(block), FRAME_BYTES):  # type: ignore[arg-type]
                yield block[offset : offset + FRAME_BYTES]
    finally:
        if not producer.done():
            producer.cancel()
        await asyncio.gather(producer, return_exceptions=True)
