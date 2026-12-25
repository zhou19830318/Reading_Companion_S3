"""Resolve spoken book requests against the catalog the device uploaded.

Deterministic and fast (no LLM): text + pinyin matching, "继续阅读 / 上一本"
references and a short-lived "which one?" follow-up. Without a catalog (older
firmware) every method leaves the existing pipeline untouched.
"""

from __future__ import annotations

import re
import time
import unicodedata
from dataclasses import dataclass
from difflib import SequenceMatcher
from functools import lru_cache
from typing import Callable

from pypinyin import lazy_pinyin

from .transcript import sanitize_transcript
from .voice_commands import VoiceCommand

RECENT = "@recent"
PREVIOUS = "@previous"

# Opening verbs accept a fuzzy title; weak verbs and bare titles must match by
# sound, so that "看天气" never opens a book called "天气之子".
STRONG = 0.75
WEAK = 0.93
BARE = 0.97
PENDING_TTL_SECONDS = 60.0

_PUNCT = "。！？!?.，,、～~ "
_LEADING = re.compile(
    r"^(?:(?:嗯+|呃+|啊+|那个|你好|请问|请|麻烦你?|能不能|能否|可不可以|可以|帮我|帮忙|给我|我现在|我想要|我想|我要)[，,、 ]*)+"
)
_TRAILING = re.compile(r"(?:[，,、 ]*(?:可以吗|行吗|好吗|好不好|谢谢你?|吧|啊|呀|呗|吗))+$")
_BA = re.compile(r"^把(?P<slot>.+?)(?:给我)?(?:打开|翻开)(?:一下|下)?$")
_STRONG_VERB = re.compile(r"^(?:打开|翻开|(?:继续|接着)(?:阅读|读|看))(?:一下|下)?(?P<slot>.+)$")
_WEAK_VERB = re.compile(r"^(?:阅读|看|读|找|搜索|搜|查看|切换到|切到|换成|换到)(?:一下|下)?(?P<slot>.+)$")
_SLOT_PREFIX = re.compile(r"^(?:(?:一本|那本|这本)?(?:叫做|叫作|名叫|叫)|(?:电子书|书籍|图书|小说))")
_SLOT_SUFFIX = re.compile(r"(?:的)?(?:这本电子书|那本电子书|这本书|那本书|这部小说|那部小说|电子书|这本|那本|这部|那部)$")
_RECENT = re.compile(
    r"^(?:继续阅读|继续看书|继续读书|继续看|继续读|接着看|接着读|接着上次(?:看|读)?|接着上次的地方看"
    r"|(?:打开|继续|看)?(?:刚才|刚刚|上次|最近)(?:在?(?:看|读)的?)?(?:那|这)?(?:一)?(?:本|部)?(?:书|小说)?)$"
)
_PREVIOUS = re.compile(r"^(?:打开|切换到|换成|换到|回到)?上一本(?:书|小说)?$")
_ORDINAL = re.compile(r"^(?:打开|选|要|就)?第?([一二两三123])(?:个|本|部)(?:书)?$|^第([一二两三123])$")
_CANCEL = re.compile(r"^(?:算了|取消|不用了|不要了|都不是)$")


@dataclass(frozen=True)
class Book:
    path: str
    title: str
    author: str = ""


@dataclass(frozen=True)
class BookOutcome:
    """Either a spoken reply (nothing to execute) or the plan to execute."""

    reply: str | None = None
    plan: list[VoiceCommand] | None = None
    follow_up: bool = False


def book_label(query: str) -> str:
    """Human-readable form of an app.open_book query (path or shortcut)."""
    if query == RECENT:
        return "上次阅读的书"
    if query == PREVIOUS:
        return "上一本书"
    if query.startswith("/"):
        return query.rsplit("/", 1)[-1].rsplit(".", 1)[0]
    return query


def clean_utterance(text: str) -> str:
    said = sanitize_transcript(text).rstrip(_PUNCT)
    said = _LEADING.sub("", said)
    return _TRAILING.sub("", said).strip(_PUNCT)


@lru_cache(maxsize=32768)  # >4 names x 1000 books, or every search misses
def _keys(text: str) -> tuple[str, str, str]:
    """(normalised text, pinyin syllables, accent-tolerant pinyin)."""
    folded = unicodedata.normalize("NFKC", text).lower()
    norm = "".join(ch for ch in folded if ch.isalnum() and ch != "的")
    syllables = lazy_pinyin(norm)
    # Frequent ASR confusions: zh/z, ch/c, sh/s, ng/n, l/n.
    loose = [re.sub(r"^l", "n", re.sub(r"ng$", "n", re.sub(r"^([zcs])h", r"\1", s))) for s in syllables]
    return norm, f" {' '.join(syllables)} ", f" {' '.join(loose)} "


def score(query: str, name: str) -> float:
    q, q_py, q_loose = _keys(query)
    t, t_py, t_loose = _keys(name)
    if not q or not t:
        return 0.0
    if q == t:
        return 1.0
    if len(q) < 2:
        return 0.0
    if q_py == t_py:
        return 0.97
    if q_loose == t_loose:
        return 0.93
    if t.startswith(q):
        return 0.90
    if q in t:
        return 0.85
    if q_py in t_py:
        return 0.82
    # "余华的活着" contains the title, but only trust it if the title is a big part.
    if len(t) >= 2 and t in q and len(t) * 2 >= len(q):
        return 0.80
    if q_loose in t_loose:
        return 0.78
    ratio = SequenceMatcher(None, q_loose, t_loose).ratio()
    return ratio * 0.85 if ratio >= 0.9 else 0.0


def search(slot: str, books: list[Book], minimum: float) -> list[Book]:
    """One book = confident match; several = ask the user; empty = no match."""
    scored: list[tuple[float, int, Book]] = []
    seen: set[str] = set()
    for book in books:
        stem = book_label(book.path)
        names = [book.title, stem]
        if book.author:
            names += [book.author + book.title, book.title + book.author]
        value = max(score(slot, name) for name in names if name)
        if value >= minimum:
            scored.append((value, len(book.title), book))
    scored.sort(key=lambda item: (-item[0], item[1]))
    if not scored:
        return []
    best = scored[0][0]
    close: list[Book] = []
    for value, _, book in scored:
        # The same book as epub + txt counts once.
        if value >= best - 0.04 and book.title not in seen:
            seen.add(book.title)
            close.append(book)
    return close[:3]


def extract_slot(said: str) -> tuple[str, float] | None:
    for pattern, minimum in ((_BA, STRONG), (_STRONG_VERB, STRONG), (_WEAK_VERB, WEAK)):
        match = pattern.match(said)
        if match:
            return _strip_slot(match.group("slot")), minimum
    return (_strip_slot(said), BARE) if said else None


def _strip_slot(slot: str) -> str:
    slot = slot.strip(_PUNCT + "《》“”\"'")
    stripped = _SLOT_SUFFIX.sub("", _SLOT_PREFIX.sub("", slot)).strip(_PUNCT + "《》“”\"'")
    return stripped or slot


def _open(query: str) -> VoiceCommand:
    return VoiceCommand("app.open_book", {"query": query}, "app.open_book")


class BookIntent:
    def __init__(self, clock: Callable[[], float] = time.monotonic) -> None:
        self._clock = clock
        self._pending: dict[str, tuple[float, list[Book]]] = {}

    def interpret(
        self, device_id: str, text: str, books: list[Book], plan: list[VoiceCommand] | None
    ) -> BookOutcome | None:
        """None means "not mine": continue with the normal pipeline."""
        if not books:
            return None
        said = clean_utterance(text)
        pending = self._pending.pop(device_id, None)
        if pending and self._clock() < pending[0]:
            answer = self._answer(said, pending[1])
            if answer is not None:
                return answer
        if plan:
            return self.resolve_plan(device_id, plan, books, said)
        if _PREVIOUS.match(said):
            return BookOutcome(plan=[_open(PREVIOUS)])
        if _RECENT.match(said):
            return BookOutcome(plan=[_open(RECENT)])
        extracted = extract_slot(said)
        if extracted is None:
            return None
        found = search(extracted[0], books, extracted[1])
        if len(found) == 1:
            return BookOutcome(plan=[_open(found[0].path)])
        return self._ask(device_id, found) if found else None

    def resolve_plan(
        self, device_id: str, plan: list[VoiceCommand], books: list[Book], said: str = ""
    ) -> BookOutcome | None:
        """Replace each app.open_book query with the exact catalog path."""
        if not books or not any(step.action == "app.open_book" for step in plan):
            return None
        single = len(plan) == 1
        if single and _PREVIOUS.match(said):
            return BookOutcome(plan=[_open(PREVIOUS)])
        if single and _RECENT.match(said):
            return BookOutcome(plan=[_open(RECENT)])
        resolved: list[VoiceCommand] = []
        for step in plan:
            if step.action != "app.open_book":
                resolved.append(step)
                continue
            query = str(step.params.get("query", ""))
            found = search(_strip_slot(clean_utterance(query)), books, STRONG)
            extracted = extract_slot(said) if single and said else None
            if len(found) != 1 and extracted and extracted[1] == STRONG:
                found = search(extracted[0], books, STRONG) or found
            if len(found) > 1:
                return self._ask(device_id, found)
            # Unknown here (stale catalog?): let the device try the raw query.
            resolved.append(_open(found[0].path) if found else step)
        return BookOutcome(plan=resolved)

    def _ask(self, device_id: str, found: list[Book]) -> BookOutcome:
        self._pending[device_id] = (self._clock() + PENDING_TTL_SECONDS, found)
        choices = "；".join(f"第{n}本，{book.title}" for n, book in zip("一二三", found))
        return BookOutcome(reply=f"找到{len(found)}本：{choices}。要打开第几本？", follow_up=True)

    def _answer(self, said: str, found: list[Book]) -> BookOutcome | None:
        if _CANCEL.match(said):
            return BookOutcome(reply="好的，已取消。")
        match = _ORDINAL.match(said)
        if match:
            index = {"一": 0, "1": 0, "二": 1, "两": 1, "2": 1, "三": 2, "3": 2}[match.group(1) or match.group(2)]
            return BookOutcome(plan=[_open(found[index].path)]) if index < len(found) else None
        extracted = extract_slot(said)
        picked = search(extracted[0], found, STRONG) if extracted else []
        return BookOutcome(plan=[_open(picked[0].path)]) if len(picked) == 1 else None
