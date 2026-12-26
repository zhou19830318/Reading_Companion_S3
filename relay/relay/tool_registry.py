"""Strict tool allowlist for digital-twin commands.

The relay never exposes a generic "execute anything" action. Every command
must name one of the small MVP tools below and pass strict parameter
validation (no unknown keys, no bool-as-int, explicit bounds). Reading tools
also require a fresh projection of the device state so the relay does not
command a stale page/screen.

Risk levels: L0 = read-only/emergency stop, L1 = low-risk reversible
navigation. A tool can require confirmation (``requires_confirmation``) and the
service rejects unconfirmed requests before anything is sent to the device.
Book content is data, never instructions: no free-text field here can alter
the allowlist or supply an action name.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from typing import Any, Callable

# Error codes mirror relay.control_protocol.CommandErrorCode.
UNSUPPORTED_ACTION = "UNSUPPORTED_ACTION"
INVALID_PARAMS = "INVALID_PARAMS"
STALE_STATE = "STALE_STATE"
NOT_AVAILABLE = "NOT_AVAILABLE"
OUT_OF_RANGE = "OUT_OF_RANGE"
NOT_FOUND = "NOT_FOUND"
CONFIRMATION_REQUIRED = "CONFIRMATION_REQUIRED"


class ToolError(Exception):
    def __init__(self, code: str, message: str = "") -> None:
        super().__init__(message)
        self.code = code
        self.message = message


@dataclass(frozen=True)
class ToolSpec:
    name: str
    risk: str
    description: str
    validator: Callable[[dict[str, Any]], dict[str, Any]]
    mutating: bool = False
    emergency: bool = False
    requires_confirmation: bool = False
    requires_fresh_state: bool = True
    default_expires_ms: int = 5000


def _require_dict(params: Any) -> dict[str, Any]:
    if not isinstance(params, dict):
        raise ToolError(INVALID_PARAMS, "params must be an object")
    return params


def _require_only(params: dict[str, Any], allowed: set[str]) -> None:
    extra = set(params) - allowed
    if extra:
        # Do not echo arbitrary values; key names are enough for a useful error.
        raise ToolError(INVALID_PARAMS, f"unknown parameter(s): {', '.join(sorted(str(k) for k in extra))[:120]}")


def _strict_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _validate_empty(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, set())
    return {}


def _make_count_validator() -> Callable[[dict[str, Any]], dict[str, Any]]:
    def validate(params: dict[str, Any]) -> dict[str, Any]:
        params = _require_dict(params)
        _require_only(params, {"count"})
        count = params.get("count", 1)
        if not _strict_int(count) or not (1 <= count <= 20):
            raise ToolError(INVALID_PARAMS, "count must be an integer between 1 and 20")
        return {"count": int(count)}

    return validate


def _validate_goto(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, {"page"})
    if "page" not in params:
        raise ToolError(INVALID_PARAMS, "page is required")
    page = params["page"]
    if not _strict_int(page) or page < 1 or page > 1_000_000:
        raise ToolError(INVALID_PARAMS, "page must be a positive integer")
    return {"page": int(page)}


def _validate_query_text(value: Any, name: str = "query") -> str:
    """Validate a target title/artist query: trimmed, safe UTF-8, bounded."""
    if not isinstance(value, str):
        raise ToolError(INVALID_PARAMS, f"{name} must be a string")
    text = value.strip()
    if not text:
        raise ToolError(INVALID_PARAMS, f"{name} must not be empty")
    if len(text) > 80:
        raise ToolError(INVALID_PARAMS, f"{name} must be at most 80 characters")
    if any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in text):
        raise ToolError(INVALID_PARAMS, f"{name} contains control characters")
    try:
        encoded = text.encode("utf-8")
    except UnicodeEncodeError as exc:
        raise ToolError(INVALID_PARAMS, f"{name} must be valid UTF-8") from exc
    if len(encoded) > 255:
        raise ToolError(INVALID_PARAMS, f"{name} is too long")
    return text


def _validate_media_play(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, {"index", "query"})
    has_index = "index" in params
    has_query = "query" in params
    if has_index and has_query:
        raise ToolError(INVALID_PARAMS, "provide exactly one of index or query")
    if has_query:
        return {"query": _validate_query_text(params["query"], "query")}
    index = params.get("index", 0)
    if not _strict_int(index) or index < 0 or index > 127:
        raise ToolError(INVALID_PARAMS, "index must be an integer between 0 and 127")
    return {"index": int(index)}


def _validate_open_book(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, {"query"})
    if "query" not in params:
        raise ToolError(INVALID_PARAMS, "query is required")
    query = params["query"]
    # A catalog path is longer than a spoken title; the firmware takes 256 bytes.
    if isinstance(query, str) and query.startswith("/"):
        if len(query.encode("utf-8", "replace")) > 255 or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in query):
            raise ToolError(INVALID_PARAMS, "query is not a valid book path")
        return {"query": query}
    return {"query": _validate_query_text(query, "query")}


# ── ui.* / settings.* (firmware digital-twin control-plane extension) ──────

_TOKEN_RE = re.compile(r"^[A-Za-z0-9_.:-]+$")
_UI_PAGE_MAX_ITEMS = 8

# Exact screen ids accepted by ActivityManager::parseUiOpenTarget / TwinExecutor.
_UI_OPEN_TARGETS = frozenset(
    {
        "home",
        "go_home",
        "app.go_home",
        "settings",
        "app.open_settings",
        "files",
        "file_browser",
        "browse_files",
        "app.open_files",
        "recents",
        "recent_books",
        "app.open_recents",
        "review",
        "review_today",
        "vocabulary",
        "app.open_review",
        "calendar",
        "app.open_calendar",
        "management",
        "reading_management",
        "app.open_management",
        "weread",
        "app.open_weread",
        "markets",
        "app.open_markets",
        "ai",
        "ai_hub",
        "ai_assistant",
        "app.open_ai",
        "voice",
        "app.open_voice",
        "multimedia",
        "app.open_multimedia",
        "transfer",
        "file_transfer",
        "app.open_transfer",
        "pigeon",
        "app.open_pigeon",
        "reader_menu",
        "reader.menu",
    }
)
# SettingsActivity has four device tabs (TwinSettings::deviceCategoryIndex).
_UI_SETTINGS_TABS = frozenset({"display", "reader", "controls", "system"})
_SETTING_LIST_CATEGORIES = frozenset(
    {"all", "display", "reader", "controls", "system", "koreader_sync", "status_bar"}
)

_SETTING_TOGGLE_KEYS = frozenset(
    {
        "fadingFix",
        "embeddedStyle",
        "focusReadingEnabled",
        "hyphenationEnabled",
        "extraParagraphSpacing",
        "textAntiAliasing",
        "ruledLines",
        "frontButtonFollowOrientation",
        "pwrBtnFootnoteBack",
        "soundFeedback",
        "showHiddenFiles",
        "removeReadBooksFromRecents",
        "moveFinishedToReadFolder",
        "voiceRelayEnabled",
        "chapterAiInvite",
        "planReminder",
        "statusBarChapterPageCount",
        "statusBarBookProgressPercentage",
        "statusBarBattery",
        "clockHasBeenSynced",
    }
)
# key -> exclusive option count; None allows SD-card font indices (>= 0).
_SETTING_ENUM_MAX: dict[str, int | None] = {
    "sleepScreen": 7,
    "sleepScreenCoverMode": 2,
    "sleepScreenCoverFilter": 3,
    "quickResumeSleepScreen": 2,
    "hideBatteryPercentage": 3,
    "refreshFrequency": 5,
    "uiTheme": 5,
    "fontFamily": None,
    "fontSize": 4,
    "lineSpacing": 3,
    "paragraphAlignment": 5,
    "orientation": 4,
    "ruledLineStyle": 5,
    "ruledLineThickness": 3,
    "ruledLineDash": 3,
    "imageRendering": 3,
    "sideButtonLayout": 3,
    "longPressButtonBehavior": 3,
    "longPressMenuFunction": 3,
    "shortPwrBtn": 6,
    "tiltPageTurn": 3,
    "koMatchMethod": 2,
    "statusBarProgressBar": 3,
    "statusBarProgressBarThickness": 3,
    "statusBarTitle": 3,
    "xtcStatusBarMode": 3,
    "statusBarClock": 3,
    "clockFormat": 2,
}
_SETTING_INT_RANGE: dict[str, tuple[int, int]] = {
    "screenMargin": (5, 40),
    "ruledLineOffset": (0, 20),
    "sleepTimeoutMinutes": (1, 31),
    "volume": (0, 100),
    "clockUtcOffsetQ": (0, 104),
}
_SETTING_STRING_KEYS = frozenset({"koUsername", "koPassword", "koServerUrl"})
_SETTING_KEYS = _SETTING_TOGGLE_KEYS | frozenset(_SETTING_ENUM_MAX) | frozenset(_SETTING_INT_RANGE) | _SETTING_STRING_KEYS
# Credentials / sync-account settings are sensitive: a spoken or API request
# must be explicitly confirmed before anything is sent to the device.
SENSITIVE_SETTING_KEYS = frozenset({"koUsername", "koPassword", "koServerUrl"})


def _require_token(value: Any, name: str, max_len: int) -> str:
    if not isinstance(value, str) or not value or len(value) > max_len or not _TOKEN_RE.fullmatch(value):
        raise ToolError(INVALID_PARAMS, f"{name} must be a non-empty identifier of at most {max_len} chars")
    return value


def _validate_page_count(params: dict[str, Any]) -> dict[str, Any]:
    _require_only(params, {"page", "count"})
    page = params.get("page", 1)
    count = params.get("count", _UI_PAGE_MAX_ITEMS)
    if not _strict_int(page) or page < 1 or page > 1000:
        raise ToolError(INVALID_PARAMS, "page must be an integer between 1 and 1000")
    if not _strict_int(count) or count < 1 or count > _UI_PAGE_MAX_ITEMS:
        raise ToolError(INVALID_PARAMS, f"count must be an integer between 1 and {_UI_PAGE_MAX_ITEMS}")
    return {"page": int(page), "count": int(count)}


def _validate_ui_list(params: dict[str, Any]) -> dict[str, Any]:
    return _validate_page_count(_require_dict(params))


def _validate_ui_open(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, {"target"})
    if "target" not in params:
        raise ToolError(INVALID_PARAMS, "target is required")
    target = _require_token(params["target"], "target", 64)
    if target.startswith("settings:"):
        target = "settings." + target[9:]
    if target.startswith("settings."):
        if target[9:] not in _UI_SETTINGS_TABS:
            raise ToolError(INVALID_PARAMS, "unknown settings tab")
        return {"target": target}
    if target not in _UI_OPEN_TARGETS:
        raise ToolError(INVALID_PARAMS, "unknown ui.open target")
    return {"target": target}


def _validate_ui_select(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, {"item", "index"})
    has_item = "item" in params
    has_index = "index" in params
    if has_item == has_index:
        raise ToolError(INVALID_PARAMS, "provide exactly one of item or index")
    if has_item:
        return {"item": _require_token(params["item"], "item", 64)}
    index = params["index"]
    if not _strict_int(index) or index < 0 or index > 1000:
        raise ToolError(INVALID_PARAMS, "index must be an integer between 0 and 1000")
    return {"index": int(index)}


def _validate_settings_list(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, {"category", "page", "count"})
    category = params.get("category", "all")
    if not isinstance(category, str) or category not in _SETTING_LIST_CATEGORIES:
        raise ToolError(INVALID_PARAMS, "unknown settings category")
    normalized = _validate_page_count({"page": params.get("page", 1), "count": params.get("count", _UI_PAGE_MAX_ITEMS)})
    if category != "all":
        normalized["category"] = category
    return normalized


def _validate_setting_key(params: dict[str, Any]) -> str:
    if "key" not in params:
        raise ToolError(INVALID_PARAMS, "key is required")
    key = _require_token(params["key"], "key", 48)
    if key not in _SETTING_KEYS:
        raise ToolError(NOT_AVAILABLE, "setting not found")
    return key


def _validate_settings_get(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, {"key"})
    return {"key": _validate_setting_key(params)}


def _validate_settings_set(params: dict[str, Any]) -> dict[str, Any]:
    params = _require_dict(params)
    _require_only(params, {"key", "value"})
    key = _validate_setting_key(params)
    if "value" not in params:
        raise ToolError(INVALID_PARAMS, "value is required")
    value = params["value"]
    if key in _SETTING_TOGGLE_KEYS:
        if isinstance(value, bool):
            return {"key": key, "value": value}
        if _strict_int(value) and value in (0, 1):
            return {"key": key, "value": bool(value)}
        raise ToolError(INVALID_PARAMS, "value must be a boolean for a toggle setting")
    if key in _SETTING_ENUM_MAX:
        if not _strict_int(value):
            raise ToolError(INVALID_PARAMS, "value must be an integer for an enum setting")
        upper = _SETTING_ENUM_MAX[key]
        if value < 0 or (upper is not None and value >= upper):
            raise ToolError(OUT_OF_RANGE, "value is outside the enum option range")
        return {"key": key, "value": int(value)}
    if key in _SETTING_INT_RANGE:
        if not _strict_int(value):
            raise ToolError(INVALID_PARAMS, "value must be an integer for a numeric setting")
        lo, hi = _SETTING_INT_RANGE[key]
        if value < lo or value > hi:
            raise ToolError(OUT_OF_RANGE, "value is outside the allowed range")
        return {"key": key, "value": int(value)}
    if not isinstance(value, str) or len(value) > 255:
        raise ToolError(INVALID_PARAMS, "value must be a string of at most 255 chars")
    return {"key": key, "value": value}


def _menu_tool(name: str, description: str, *, reader: bool = False) -> ToolSpec:
    return ToolSpec(
        name=name,
        risk="L1",
        description=description,
        validator=_validate_empty,
        mutating=True,
        requires_fresh_state=reader,
        default_expires_ms=8000,
    )


TOOLS: dict[str, ToolSpec] = {
    "device.get_state": ToolSpec(
        name="device.get_state",
        risk="L0",
        description="Read the current authoritative device snapshot/state.",
        validator=_validate_empty,
        mutating=False,
        requires_fresh_state=False,
        default_expires_ms=3000,
    ),
    "reader.next_page": ToolSpec(
        name="reader.next_page",
        risk="L1",
        description="Turn forward one or more pages in the active reader.",
        validator=_make_count_validator(),
        mutating=True,
        default_expires_ms=5000,
    ),
    "reader.previous_page": ToolSpec(
        name="reader.previous_page",
        risk="L1",
        description="Turn back one or more pages in the active reader.",
        validator=_make_count_validator(),
        mutating=True,
        default_expires_ms=5000,
    ),
    "reader.goto_page": ToolSpec(
        name="reader.goto_page",
        risk="L1",
        description="Jump to a 1-based page in the active reader (EPUB: current chapter page; TXT: whole-book page).",
        validator=_validate_goto,
        mutating=True,
        default_expires_ms=8000,
    ),
    "app.open_calendar": ToolSpec(
        name="app.open_calendar",
        risk="L1",
        description="Open the calendar screen on the device.",
        validator=_validate_empty,
        mutating=True,
        requires_fresh_state=False,
        default_expires_ms=8000,
    ),
    "app.go_home": ToolSpec(
        name="app.go_home",
        risk="L1",
        description="Return the device to the home screen.",
        validator=_validate_empty,
        mutating=True,
        requires_fresh_state=False,
        default_expires_ms=8000,
    ),
    # Device menus reachable from the Home screen. Descriptions use the real
    # firmware UI labels (zh-CN translations).
    "app.open_settings": _menu_tool("app.open_settings", "Open system settings (系统设置)."),
    "app.open_files": _menu_tool("app.open_files", "Open the file browser (浏览文件)."),
    "app.open_recents": _menu_tool("app.open_recents", "Open recent books (最近书籍)."),
    "app.open_review": _menu_tool("app.open_review", "Open today's vocabulary review (生字词)."),
    "app.open_management": _menu_tool("app.open_management", "Open reading management (阅读管理)."),
    "app.open_weread": _menu_tool("app.open_weread", "Open WeRead (微信读书)."),
    "app.open_markets": _menu_tool("app.open_markets", "Open market quotes (市场行情)."),
    # The Home tile labelled "AI 助手" opens AiHubActivity; app.open_voice
    # keeps the legacy voice/voice-assistant entry that opens VoiceActivity.
    "app.open_ai": _menu_tool("app.open_ai", "Open the AI assistant hub (AI 助手)."),
    "app.open_voice": _menu_tool("app.open_voice", "Open the voice assistant screen (语音助手)."),
    "app.open_multimedia": _menu_tool("app.open_multimedia", "Open multimedia (多媒体)."),
    "app.open_transfer": _menu_tool("app.open_transfer", "Open file transfer (文件传输)."),
    "app.open_pigeon": _menu_tool("app.open_pigeon", "Open Pigeon messaging (飞鸽传书)."),
    "app.open_book": ToolSpec(
        name="app.open_book",
        risk="L1",
        description="Open a local book by title/filename query from recent books or the SD card.",
        validator=_validate_open_book,
        mutating=True,
        requires_fresh_state=False,
        default_expires_ms=8000,
    ),
    "media.play": ToolSpec(
        name="media.play",
        risk="L1",
        description=(
            "Open Multimedia and play a local /music track by 0-based index (default 0, the "
            "recommended track) or by title/artist query (params: index OR query)."
        ),
        validator=_validate_media_play,
        mutating=True,
        requires_fresh_state=False,
        default_expires_ms=8000,
    ),
    # E-book reader menu operations (require an open reader screen).
    "reader.open_menu": _menu_tool("reader.open_menu", "Open the reader menu.", reader=True),
    "reader.open_chapters": _menu_tool("reader.open_chapters", "Open chapter selection (选择章节).", reader=True),
    "reader.open_footnotes": _menu_tool("reader.open_footnotes", "Open page footnotes (脚注).", reader=True),
    "reader.open_bookmarks": _menu_tool("reader.open_bookmarks", "Open bookmarks (书签).", reader=True),
    "reader.toggle_bookmark": _menu_tool("reader.toggle_bookmark", "Toggle bookmark on this page (切换书签).", reader=True),
    "reader.open_ask_ai": _menu_tool("reader.open_ask_ai", "Open AI tutor for the current page (AI书童).", reader=True),
    "reader.open_chapter_summary": _menu_tool(
        "reader.open_chapter_summary", "Summarize the current chapter (章节摘要).", reader=True
    ),
    "reader.open_book_intro": _menu_tool("reader.open_book_intro", "Show the whole-book guide (全书导读).", reader=True),
    "reader.start_read_aloud": _menu_tool("reader.start_read_aloud", "Start read-aloud mode (朗读模式).", reader=True),
    "reader.open_voice_note": _menu_tool("reader.open_voice_note", "Open voice bookmarks (语音书签).", reader=True),
    "reader.open_dictionary": _menu_tool("reader.open_dictionary", "Open the dictionary (查字典).", reader=True),
    "reader.open_progress": _menu_tool("reader.open_progress", "Jump to a percentage (跳转到 %).", reader=True),
    "reader.open_qr": _menu_tool("reader.open_qr", "Show this page as a QR code (以二维码显示本页).", reader=True),
    "reader.open_ruled_lines": _menu_tool(
        "reader.open_ruled_lines", "Open ruled-line settings (行下虚线设置).", reader=True
    ),
    "reader.open_settings": _menu_tool("reader.open_settings", "Open reading settings (阅读设置).", reader=True),
    "reader.open_sync": _menu_tool("reader.open_sync", "Open progress sync (同步进度).", reader=True),
    "reader.open_focus_timer": _menu_tool("reader.open_focus_timer", "Open the focus timer (专注计时).", reader=True),
    "reader.end_focus_timer": _menu_tool("reader.end_focus_timer", "End focus (结束专注).", reader=True),
    "reader.rotate_screen": _menu_tool("reader.rotate_screen", "Cycle reading orientation (阅读方向).", reader=True),
    "reader.toggle_auto_page_turn": _menu_tool(
        "reader.toggle_auto_page_turn", "Toggle auto page turn (自动翻页（每分钟页数）).", reader=True
    ),
    "reader.take_screenshot": _menu_tool("reader.take_screenshot", "Take a screenshot (截图).", reader=True),
    "reader.delete_cache": ToolSpec(
        name="reader.delete_cache",
        risk="L1",
        description="Delete this book's cache and return home (删除书籍缓存).",
        validator=_validate_empty,
        mutating=True,
        requires_confirmation=True,
        requires_fresh_state=True,
        default_expires_ms=8000,
    ),
    # Incremental UI/settings tools (firmware digital-twin control plane).
    "ui.list": ToolSpec(
        name="ui.list",
        risk="L0",
        description="List the rows of the active device menu (page/count; max 8 per page).",
        validator=_validate_ui_list,
        mutating=False,
        requires_fresh_state=False,
        default_expires_ms=5000,
    ),
    "ui.open": ToolSpec(
        name="ui.open",
        risk="L1",
        description="Open a screen or settings tab by target id (e.g. settings.display, settings).",
        validator=_validate_ui_open,
        mutating=True,
        requires_fresh_state=False,
        default_expires_ms=8000,
    ),
    "ui.select": ToolSpec(
        name="ui.select",
        risk="L1",
        description="Activate one row of the active menu by item id or 0-based index.",
        validator=_validate_ui_select,
        mutating=True,
        requires_fresh_state=False,
        default_expires_ms=8000,
    ),
    "ui.back": ToolSpec(
        name="ui.back",
        risk="L1",
        description="Act like the UI Back button on the active screen.",
        validator=_validate_empty,
        mutating=True,
        requires_fresh_state=False,
        default_expires_ms=8000,
    ),
    "settings.list": ToolSpec(
        name="settings.list",
        risk="L0",
        description="List keyed settings, optionally filtered by category (page/count; max 8 per page).",
        validator=_validate_settings_list,
        mutating=False,
        requires_fresh_state=False,
        default_expires_ms=5000,
    ),
    "settings.get": ToolSpec(
        name="settings.get",
        risk="L0",
        description="Read one setting's type, value, range and options by key (secrets stay redacted).",
        validator=_validate_settings_get,
        mutating=False,
        requires_fresh_state=False,
        default_expires_ms=5000,
    ),
    "settings.set": ToolSpec(
        name="settings.set",
        risk="L1",
        description="Change one setting by key; value type and range are validated before sending.",
        validator=_validate_settings_set,
        mutating=True,
        requires_fresh_state=False,
        default_expires_ms=8000,
    ),
    "tts.stop": ToolSpec(
        name="tts.stop",
        risk="L0",
        description="Immediately stop local TTS/read-aloud/voice playback.",
        validator=_validate_empty,
        mutating=True,
        emergency=True,
        requires_fresh_state=False,
        default_expires_ms=2000,
    ),
}


def tool_names() -> list[str]:
    return sorted(TOOLS)


def get_tool(action: str) -> ToolSpec:
    spec = TOOLS.get(action) if isinstance(action, str) else None
    if spec is None:
        raise ToolError(UNSUPPORTED_ACTION, f"unsupported action: {action!r}")
    return spec


def command_requires_confirmation(
    action: str, params: Any, *, spec: ToolSpec | None = None
) -> bool:
    """Whether this action/params pair needs an explicit confirmation.

    Static policy lives on ``ToolSpec.requires_confirmation``; sensitive
    settings keys add a per-parameter check so the relay blocks them before
    any device frame is queued.
    """
    spec = spec if spec is not None else get_tool(action)
    if spec.requires_confirmation:
        return True
    return (
        spec.name == "settings.set"
        and isinstance(params, dict)
        and params.get("key") in SENSITIVE_SETTING_KEYS
    )


def validate_command(
    action: str,
    params: Any,
    device: dict[str, Any] | None,
    *,
    expected_state_version: int | None = None,
    confirmed: bool = False,
    default_expires_ms: int = 5000,
    max_expires_ms: int = 30000,
) -> dict[str, Any]:
    """Validate one command against the allowlist and current projection.

    ``device`` is the record from ``TwinStore.get_device`` (or None when the
    relay has never seen the device). Returns the normalized command payload
    including risk/expiry metadata; raises ToolError with a protocol code.
    """
    spec = get_tool(action)
    if not isinstance(params, dict):
        raise ToolError(INVALID_PARAMS, "params must be an object")
    normalized = spec.validator(params)
    need_confirm = command_requires_confirmation(action, normalized, spec=spec)

    if need_confirm and not confirmed:
        raise ToolError(CONFIRMATION_REQUIRED, "command requires explicit confirmation")

    if spec.requires_fresh_state:
        if device is None:
            raise ToolError(STALE_STATE, "device state is unknown; wait for a snapshot")
        freshness = device.get("freshness", "unknown")
        if freshness != "fresh" or not device.get("online", False):
            raise ToolError(STALE_STATE, f"device state is {freshness}; refusing a reading command")
        state = device.get("state") or {}
        reader = state.get("reader") if isinstance(state, dict) else None
        if not isinstance(reader, dict):
            raise ToolError(NOT_AVAILABLE, "reader state is unavailable")
        screen = str(reader.get("screen", "unknown"))
        if not (screen == "reader" or screen.startswith("reader.")):
            raise ToolError(NOT_AVAILABLE, "device is not in the reader")
        page_index = reader.get("page_index", 0)
        page_count = reader.get("page_count", 0)
        if not _strict_int(page_index) or not _strict_int(page_count) or page_index <= 0 or page_count <= 0:
            raise ToolError(NOT_AVAILABLE, "reader has no open page")
        if action == "reader.goto_page" and normalized["page"] > page_count:
            raise ToolError(OUT_OF_RANGE, "page is outside the current page range")

    if expected_state_version is not None:
        if device is None or not device.get("state"):
            raise ToolError(STALE_STATE, "device state is unknown")
        current = int(device.get("state_version", 0))
        if int(expected_state_version) != current:
            raise ToolError(STALE_STATE, "expected_state_version does not match the device projection")

    expires = spec.default_expires_ms if spec.default_expires_ms > 0 else default_expires_ms
    expires = min(expires, max_expires_ms)
    return {
        "action": spec.name,
        "params": normalized,
        "risk": spec.risk,
        "requires_confirmation": need_confirm,
        "default_expires_ms": expires,
        "mutating": spec.mutating,
        "emergency": spec.emergency,
    }
