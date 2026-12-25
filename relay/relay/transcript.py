"""Cleanup for ASR transcripts (SenseVoice appends emoji / non-speech symbols).

Local SenseVoice runs with rich text enabled, so transcripts arrive with an
emotion symbol glued to the end ("打开上次看的书😔") and occasionally a music
symbol for sung speech. Those symbols are display decoration, not part of the
user's request: they break exact command phrases and become part of book/song
queries. Strip them centrally before anything downstream sees the transcript.
"""

from __future__ import annotations

import re
import unicodedata

_SPECIAL_TAG_RE = re.compile(r"<\|[^|>]*\|>")
_SPACE_RE = re.compile(r"\s+")
_COMPACT_RE = re.compile(r"[\W_]+", re.UNICODE)
_FILLER_CHARS = frozenset("嗯恩啊呃额哦噢喔哈嘿唉哎诶欸呀哇喂唔哼")
_FILLER_RE = re.compile(
    r"^(?:(?:那个|这个|然后|就是|嗯|恩|啊|呃|额|哦|噢|喔|哈|嘿|唉|哎|诶|欸|呀|哇|喂|唔|哼|um|uh|hmm|ah|eh|oh|well))+$",
    re.IGNORECASE,
)
LOW_QUALITY_CLARIFY_REPLY = "没有听清，请再说一遍。"


def _is_symbol(ch: str) -> bool:
    cp = ord(ch)
    if ch in "\u200d\ufe0e\ufe0f\u20e3":
        return True
    if 0x1F000 <= cp <= 0x1FAFF:  # pictographs, emoticons, transport, flags
        return True
    if 0x2600 <= cp <= 0x27BF:  # misc symbols and dingbats
        return True
    if 0x1F1E6 <= cp <= 0x1F1FF:  # regional indicators
        return True
    category = unicodedata.category(ch)
    return category in ("So", "Cf")  # other symbols, format/ZWJ controls


def strip_symbols(text: str) -> str:
    """Remove display-decoration symbols and variation selectors."""
    return "".join(ch for ch in text if not _is_symbol(ch))


def sanitize_transcript(text: object) -> str:
    """Remove ASR tags, emoji and join/format controls; collapse whitespace."""
    if not isinstance(text, str):
        return ""
    cleaned = _SPECIAL_TAG_RE.sub("", text)
    out = strip_symbols(cleaned)
    return _SPACE_RE.sub(" ", out).strip()


def compact_transcript(text: object) -> str:
    """Letters/digits/CJK only, for phrase tables and quality checks."""
    return _COMPACT_RE.sub("", sanitize_transcript(text)).lower()


def transcript_is_low_quality(text: object) -> bool:
    """Detect empty/filler/repeated-noise ASR output.

    ``AsrResult`` has no confidence field, so this is deliberately a
    conservative observable-signal check, not a fabricated confidence score.
    It runs only after the deterministic fast path and book intent have had a
    chance to claim an utterance, so legitimate short commands still work.
    """
    raw = sanitize_transcript(text)
    if not raw:
        return True
    compact = _COMPACT_RE.sub("", raw).lower()
    if not compact:
        return True
    if len(compact) == 1:
        return True
    if len(set(compact)) == 1:
        return True
    if all(ch in _FILLER_CHARS for ch in compact):
        return True
    return bool(_FILLER_RE.fullmatch(compact))
