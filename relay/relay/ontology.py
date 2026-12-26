"""Lightweight ontology index for voice intent resolution.

This is intentionally a small, dependency-free semantic layer.  It does not
execute commands and it does not replace tool_registry: it maps noisy ASR
phrases to a bounded set of canonical action candidates, using the current
Twin context as a ranking signal.  The validated tool registry remains the
execution authority.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from typing import Any

from pypinyin import lazy_pinyin

from . import tool_registry
from .transcript import sanitize_transcript

ONTOLOGY_VERSION = "1.0.0"

# Canonical labels shared by the device UI, ASR confusion pairs and user
# phrasing.  Keep this list small and reviewable; adding a label must not add a
# new capability unless the action already exists in tool_registry.
_ACTION_ALIASES: dict[str, tuple[str, ...]] = {
    "app.go_home": ("首页", "主页", "主界面", "回桌面", "回到首页", "回到主页"),
    "app.open_calendar": ("日历", "万年历", "打开日历", "打开万年历"),
    "app.open_settings": ("设置", "系统设置", "打开设置", "设置菜单"),
    "app.open_files": ("文件", "文件浏览", "浏览文件", "文件管理"),
    "app.open_recents": ("最近书籍", "最近阅读", "最近看的书", "最近读的书"),
    "app.open_review": ("生字词", "生子词", "生词", "今日复习", "复习生词", "复习"),
    "app.open_management": ("阅读管理", "阅读管理器", "管理书籍", "整理书库"),
    "app.open_weread": ("微信读书", "微信阅读"),
    "app.open_markets": ("市场行情", "应用市场", "股票行情"),
    "app.open_ai": ("AI助手", "ai助手", "爱助手", "人工智能助手"),
    "app.open_voice": ("语音助手", "语音功能", "打开语音"),
    "app.open_multimedia": ("多媒体", "本地音乐", "音乐播放器"),
    "app.open_transfer": ("文件传输", "无线传书", "传书到设备"),
    "app.open_pigeon": ("飞鸽传书", "飞歌传书", "传句话", "发飞鸽消息"),
    "app.open_book": ("打开书", "找书", "打开这本书", "我想看这本书", "我要读这本书"),
    "media.play": ("播放", "放歌", "听歌", "听音乐", "来一首", "播放音乐"),
    "reader.next_page": ("下一页", "下一面", "往后翻", "翻下一页", "翻页"),
    "reader.previous_page": ("上一页", "上一面", "往前翻", "往回翻", "翻上一页"),
    "reader.goto_page": ("跳到第", "翻到第", "去第", "第几页", "跳转到"),
    "reader.open_menu": ("阅读菜单", "打开阅读菜单"),
    "reader.open_chapters": ("章节", "目录", "选择章节"),
    "reader.open_footnotes": ("脚注", "页脚", "注释"),
    "reader.open_bookmarks": ("书签", "打开书签", "做书签"),
    "reader.open_ask_ai": ("AI书童", "问AI这一页", "问一下AI"),
    "reader.open_chapter_summary": ("章节摘要", "总结这一章", "概括这一章"),
    "reader.open_book_intro": ("全书导读", "全书简介", "介绍这本书"),
    "reader.start_read_aloud": ("开始朗读", "读给我听", "朗读这一页"),
    "reader.open_voice_note": ("语音书签", "语音笔记"),
    "reader.open_dictionary": ("查字典", "查字", "查汉字", "脚柱"),
    "reader.open_progress": ("阅读进度", "打开进度", "跳到百分比"),
    "reader.open_qr": ("二维码", "扫码看这一页"),
    "reader.open_ruled_lines": ("虚线", "行下虚线", "下划线设置"),
    "reader.open_settings": ("阅读设置", "字体设置", "阅读偏好"),
    "reader.open_sync": ("同步进度", "阅读同步"),
    "reader.open_focus_timer": ("专注计时", "番茄钟"),
    "reader.end_focus_timer": ("结束专注", "停止专注"),
    "reader.rotate_screen": ("旋转屏幕", "阅读方向", "横屏", "竖屏"),
    "reader.toggle_auto_page_turn": ("自动翻页", "开启自动翻页", "关闭自动翻页"),
    "reader.take_screenshot": ("截图", "截屏", "截个图", "保存成图片"),
    "reader.delete_cache": ("删除缓存", "清除缓存", "删除书籍缓存"),
    "tts.stop": ("停止朗读", "停止播放", "停一下", "取消", "别读了", "别放了"),
    "ui.list": ("菜单列表", "列出菜单", "当前菜单有什么"),
    "ui.open": ("打开界面", "打开分页", "打开设置页"),
    "ui.select": ("选择菜单", "选中菜单", "点击菜单"),
    "ui.back": ("返回上一级", "返回上一层", "关闭当前页面"),
    "settings.list": ("设置列表", "列出设置", "查看设置"),
    "settings.get": ("当前音量", "当前字号", "当前设置", "音量是多少", "字号多大"),
    "settings.set": ("设置音量", "调整音量", "设置字号", "设置字体", "设置行距", "设置休眠"),
    "settings.adjust": ("音量调大", "音量调小", "声音调大", "声音调小", "字号调大", "字号调小"),
}

_COMPACT_RE = re.compile(r"[\W_]+", re.UNICODE)


@dataclass(frozen=True)
class OntologyCandidate:
    action: str
    score: float
    matched_terms: tuple[str, ...]
    context_match: bool


def compact_text(text: str) -> str:
    return _COMPACT_RE.sub("", sanitize_transcript(text).lower())


def phonetic_text(text: str) -> str:
    """Normalize Chinese and Latin ASR output to a compact pinyin form."""
    return compact_text("".join(lazy_pinyin(text, errors="default")))


def _action_context_match(action: str, device: dict[str, Any] | None) -> bool:
    if not action.startswith("reader."):
        return True
    if not isinstance(device, dict):
        return False
    state = device.get("state") if isinstance(device.get("state"), dict) else {}
    reader = state.get("reader") if isinstance(state.get("reader"), dict) else {}
    screen = str(reader.get("screen") or "")
    return screen == "reader" or screen.startswith("reader.")


def resolve_candidates(
    text: str, device: dict[str, Any] | None = None, *, limit: int = 5
) -> tuple[OntologyCandidate, ...]:
    """Return bounded canonical actions suggested by the utterance.

    The resolver is deliberately conservative: no match means no control
    route, and context only ranks candidates.  It never rejects a command by
    itself; live preconditions are checked later by intent_router/tool_registry.
    """
    compact = compact_text(text)
    phonetic = phonetic_text(text)
    if not compact:
        return ()
    found: dict[str, OntologyCandidate] = {}
    for action, aliases in _ACTION_ALIASES.items():
        # settings.adjust is a validated composite handled by TwinService,
        # while all other ontology actions must be registered tools.
        if action not in tool_registry.TOOLS and action != "settings.adjust":
            continue
        matches_list: list[str] = []
        for term in aliases:
            term_compact = compact_text(term)
            if term_compact in compact:
                matches_list.append(term)
                continue
            # Only use pinyin for multi-character labels. One-syllable labels
            # create too many accidental matches in ordinary Latin text.
            if len(term_compact) >= 2 and phonetic_text(term) in phonetic:
                matches_list.append(f"拼音:{term}")
        matches = tuple(matches_list)
        if not matches:
            continue
        context_match = _action_context_match(action, device)
        longest = max(len(compact_text(term.removeprefix("拼音:"))) for term in matches)
        # Longer phrase matches are stronger. Context is a ranking signal, not
        # an execution permission.
        score = min(1.0, 0.55 + longest / 80.0 + (0.12 if context_match else 0.0))
        found[action] = OntologyCandidate(action, score, matches, context_match)
    return tuple(sorted(found.values(), key=lambda item: (-item.score, item.action))[: max(1, limit)])


def candidate_actions(candidates: tuple[OntologyCandidate, ...]) -> tuple[str, ...]:
    return tuple(candidate.action for candidate in candidates)


def render_candidates(candidates: tuple[OntologyCandidate, ...]) -> str:
    if not candidates:
        return "无候选设备动作。"
    lines = []
    for candidate in candidates:
        terms = "/".join(candidate.matched_terms)
        context = "当前场景匹配" if candidate.context_match else "当前场景不匹配，需澄清"
        lines.append(f"- {candidate.action}: 证据={terms}; {context}; score={candidate.score:.2f}")
    return "\n".join(lines)
