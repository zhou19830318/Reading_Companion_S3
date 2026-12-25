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
