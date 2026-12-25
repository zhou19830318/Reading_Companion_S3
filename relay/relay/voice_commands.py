"""Deterministic local parser for the voice-command fast path.

Only short, fully matched navigation/stop utterances are handled without the
LLM. Anything else (questions, book discussion, dictation, meetings) returns
None and follows the existing relay pipeline unchanged. Book/note content is
never consulted here, so prompt injection cannot turn free-form content into
an action.
"""

from __future__ import annotations

import re
from dataclasses import dataclass

from .transcript import sanitize_transcript

MAX_COMMAND_CHARS = 32

_STOP = {
    "停",
    "停下",
    "停一下",
    "停止",
    "停止朗读",
    "停止播放",
    "停止播报",
    "停止阅读",
    "别读了",
    "别念了",
    "不要读了",
    "不要念了",
    "pause",
    "stop",
    "stopreading",
    "别放了",
    "不要放了",
    "把音乐停掉",
}
_CANCEL = {
    "取消",
    "取消操作",
    "算了",
    "不用了",
    "不要了",
    "cancel",
    "nevermind",
    "forgetit",
}
_CONFIRM = {
    "确认",
    "确定",
    "确认执行",
    "确定执行",
    "执行",
    "执行吧",
    "确认吧",
    "好的",
    "好",
    "可以",
    "是的",
    "对",
    "没问题",
    "行",
    "yes",
    "confirm",
    "ok",
    "okay",
}
_CONFIRM_STRICT = {
    "确认",
    "确定",
    "确认执行",
    "确定执行",
    "执行",
    "执行吧",
    "确认吧",
    "yes",
    "confirm",
}
_NEXT = {
    "下一页",
    "翻下一页",
    "翻到下一页",
    "下一面",
    "下一张",
    "翻页",
    "往后翻",
    "往后翻页",
    "向后翻页",
    "next",
    "nextpage",
    "turnpage",
    "turnthepage",
    "gotonextpage",
}
_PREV = {
    "上一页",
    "翻上一页",
    "翻到上一页",
    "上一面",
    "往前翻一页",
    "往前翻",
    "往回翻",
    "往前翻页",
    "向前翻页",
    "previous",
    "prev",
    "previouspage",
    "prevpage",
    "gopreviouspage",
    "gobackapage",
}

_CALENDAR = {
    "打开万年历",
    "打开日历",
    "打开万年历吧",
    "打开日历吧",
    "看日历",
    "看万年历",
    "打开日历应用",
    "打开万年历应用",
    "看看万年历",
    "看万年历",
    "看日历",
    "查看万年历",
    "查看日历",
    "万年历",
    "日历",
    "open calendar",
    "open the calendar",
    "opencalendar",
    "calendar",
}
_HOME = {
    "回到首页",
    "回到主页",
    "返回首页",
    "返回主页",
    "回首页",
    "回主页",
    "打开首页",
    "打开主页",
    "回到主界面",
    "返回主界面",
    "去首页",
    "去主页",
    "回桌面",
    "回到桌面",
    "返回桌面",
    "退出到首页",
    "退出到主页",
    "主界面",
    "go home",
    "go back home",
    "gohome",
    "home",
}

# Every menu/screen and reader operation reachable from the Home screen and
# the reader menu. Keys are in the same compact form used for lookups below
# (lowercase, spaces and punctuation removed). Values are exact tool actions.
_OPEN_COMMANDS = {
    # Home tiles / device screens
    "设置": "app.open_settings",
    "系统设置": "app.open_settings",
    "打开设置": "app.open_settings",
    "打开系统设置": "app.open_settings",
    "设置菜单": "app.open_settings",
    "settings": "app.open_settings",
    "opensettings": "app.open_settings",
    "文件": "app.open_files",
    "文件浏览": "app.open_files",
    "浏览文件": "app.open_files",
    "文件管理": "app.open_files",
    "打开文件": "app.open_files",
    "打开文件浏览": "app.open_files",
    "打开文件管理": "app.open_files",
    "files": "app.open_files",
    "browsefiles": "app.open_files",
    "最近阅读": "app.open_recents",
    "打开最近书籍": "app.open_recents",
    "最近的书": "app.open_recents",
    "最近书籍": "app.open_recents",
    "打开最近阅读": "app.open_recents",
    "打开最近的书": "app.open_recents",
    "最近书": "app.open_recents",
    "打开最近书": "app.open_recents",
    "最近看的书": "app.open_recents",
    "最近读的书": "app.open_recents",
    "打开最近看的书": "app.open_recents",
    "打开最近读的书": "app.open_recents",
    "recents": "app.open_recents",
    "recentbooks": "app.open_recents",
    "生字词": "app.open_review",
    "打开生字词": "app.open_review",
    "今日复习": "app.open_review",
    "复习": "app.open_review",
    "打开今日复习": "app.open_review",
    "打开复习": "app.open_review",
    # ASR variants observed on-device ("生字词" -> "生子词"/"生词").
    "生子词": "app.open_review",
    "打开生子词": "app.open_review",
    "生词": "app.open_review",
    "打开生词": "app.open_review",
    "复习生词": "app.open_review",
    "打开复习生词": "app.open_review",
    "今日生词": "app.open_review",
    "打开今日生词": "app.open_review",
    "生字": "app.open_review",
    "打开生字": "app.open_review",
    "今日生字词": "app.open_review",
    "打开今日生字词": "app.open_review",
    "复习生字词": "app.open_review",
    "打开复习生字词": "app.open_review",
    "生词本": "app.open_review",
    "打开生词本": "app.open_review",
    "单词复习": "app.open_review",
    "打开单词复习": "app.open_review",
    "review": "app.open_review",
    "阅读管理": "app.open_management",
    "打开阅读管理": "app.open_management",
    "阅读管理器": "app.open_management",
    "打开阅读管理器": "app.open_management",
    "readingmanagement": "app.open_management",
    "微信读书": "app.open_weread",
    "打开微信读书": "app.open_weread",
    "微信阅读": "app.open_weread",
    "打开微信阅读": "app.open_weread",
    "weread": "app.open_weread",
    "市场": "app.open_markets",
    "应用市场": "app.open_markets",
    "市场行情": "app.open_markets",
    "打开市场行情": "app.open_markets",
    "打开市场": "app.open_markets",
    "打开应用市场": "app.open_markets",
    "markets": "app.open_markets",
    "语音": "app.open_voice",
    "语音助手": "app.open_voice",
    "打开语音": "app.open_voice",
    "打开语音助手": "app.open_voice",
    "打开语音助手吧": "app.open_voice",
    "ai助手": "app.open_ai",
    "打开ai助手": "app.open_ai",
    "进入ai助手": "app.open_ai",
    "打开ai": "app.open_ai",
    "ai hub": "app.open_ai",
    "aihub": "app.open_ai",
    "爱助手": "app.open_ai",
    "ai 助手": "app.open_ai",
    "voice": "app.open_voice",
    "多媒体": "app.open_multimedia",
    "本地音乐": "app.open_multimedia",
    "打开多媒体": "app.open_multimedia",
    "音乐": "app.open_multimedia",
    "打开音乐": "app.open_multimedia",
    "音乐播放器": "app.open_multimedia",
    # Natural requests to listen to music open Multimedia and auto-play the
    # first (recommended) track from /music.
    "想听歌": "media.play",
    "想听歌了": "media.play",
    "我想听歌": "media.play",
    "我想听歌了": "media.play",
    "我要听歌": "media.play",
    "想听音乐": "media.play",
    "想听音乐了": "media.play",
    "我想听音乐": "media.play",
    "想听点音乐": "media.play",
    "我想听点音乐": "media.play",
    "听歌": "media.play",
    "听音乐": "media.play",
    "听点音乐": "media.play",
    "听首歌": "media.play",
    "放首歌": "media.play",
    "放歌": "media.play",
    "放点音乐": "media.play",
    "放音乐": "media.play",
    "来首歌": "media.play",
    "来点音乐": "media.play",
    "播放音乐": "media.play",
    "播放歌曲": "media.play",
    "播放推荐歌曲": "media.play",
    "推荐一首歌": "media.play",
    "推荐首歌": "media.play",
    "随便放首歌": "media.play",
    "playsong": "media.play",
    "playmusic": "media.play",
    "music": "app.open_multimedia",
    "multimedia": "app.open_multimedia",
    "文件传输": "app.open_transfer",
    "打开文件传输": "app.open_transfer",
    "无线传书": "app.open_transfer",
    "打开无线传书": "app.open_transfer",
    "传输文件": "app.open_transfer",
    "传书": "app.open_transfer",
    "打开传书": "app.open_transfer",
    "文件传送": "app.open_transfer",
    "打开文件传送": "app.open_transfer",
    "filetransfer": "app.open_transfer",
    "飞鸽": "app.open_pigeon",
    "飞鸽传书": "app.open_pigeon",
    "打开飞鸽": "app.open_pigeon",
    "打开飞鸽传书": "app.open_pigeon",
    # ASR homophones observed on-device ("飞鸽" -> "飞歌"/"飞哥",
    # "传书" -> "传输").
    "飞歌": "app.open_pigeon",
    "飞歌传书": "app.open_pigeon",
    "打开飞歌": "app.open_pigeon",
    "打开飞歌传书": "app.open_pigeon",
    "飞歌传输": "app.open_pigeon",
    "打开飞歌传输": "app.open_pigeon",
    "飞鸽传输": "app.open_pigeon",
    "打开飞鸽传输": "app.open_pigeon",
    "飞哥传书": "app.open_pigeon",
    "打开飞哥传书": "app.open_pigeon",
    "pigeon": "app.open_pigeon",
    # Reader menu entries
    "菜单": "reader.open_menu",
    "阅读菜单": "reader.open_menu",
    "打开菜单": "reader.open_menu",
    "打开阅读菜单": "reader.open_menu",
    "readermenu": "reader.open_menu",
    "目录": "reader.open_chapters",
    "章节": "reader.open_chapters",
    "选择章节": "reader.open_chapters",
    "打开选择章节": "reader.open_chapters",
    "章节列表": "reader.open_chapters",
    "打开目录": "reader.open_chapters",
    "打开章节": "reader.open_chapters",
    "打开章节列表": "reader.open_chapters",
    "chapters": "reader.open_chapters",
    "tableofcontents": "reader.open_chapters",
    "脚注": "reader.open_footnotes",
    "打开脚注": "reader.open_footnotes",
    "脚注列表": "reader.open_footnotes",
    "打开脚注列表": "reader.open_footnotes",
    # ASR homophones observed on-device ("脚注" -> "脚柱").
    "脚柱": "reader.open_footnotes",
    "打开脚柱": "reader.open_footnotes",
    "脚住": "reader.open_footnotes",
    "打开脚住": "reader.open_footnotes",
    "脚祝": "reader.open_footnotes",
    "打开脚祝": "reader.open_footnotes",
    "角注": "reader.open_footnotes",
    "打开角注": "reader.open_footnotes",
    "footnotes": "reader.open_footnotes",
    "书签": "reader.open_bookmarks",
    "书签列表": "reader.open_bookmarks",
    "打开书签": "reader.open_bookmarks",
    "打开书签列表": "reader.open_bookmarks",
    "bookmarks": "reader.open_bookmarks",
    "切换书签": "reader.toggle_bookmark",
    "打开切换书签": "reader.toggle_bookmark",
    "添加书签": "reader.toggle_bookmark",
    "标记书签": "reader.toggle_bookmark",
    "收藏这一页": "reader.toggle_bookmark",
    "togglebookmark": "reader.toggle_bookmark",
    "addbookmark": "reader.toggle_bookmark",
    "ai问答": "reader.open_ask_ai",
    "ai书童": "reader.open_ask_ai",
    "打开ai问答": "reader.open_ask_ai",
    "打开ai书童": "reader.open_ask_ai",
    "问ai": "reader.open_ask_ai",
    "askai": "reader.open_ask_ai",
    "章节摘要": "reader.open_chapter_summary",
    "打开章节摘要": "reader.open_chapter_summary",
    "章节总结": "reader.open_chapter_summary",
    "总结这一章": "reader.open_chapter_summary",
    "打开章节总结": "reader.open_chapter_summary",
    "chaptersummary": "reader.open_chapter_summary",
    "全书导读": "reader.open_book_intro",
    "打开全书导读": "reader.open_book_intro",
    "书籍简介": "reader.open_book_intro",
    "书籍介绍": "reader.open_book_intro",
    "打开简介": "reader.open_book_intro",
    "打开书籍简介": "reader.open_book_intro",
    "bookintro": "reader.open_book_intro",
    "朗读模式": "reader.start_read_aloud",
    "打开朗读模式": "reader.start_read_aloud",
    "进入朗读模式": "reader.start_read_aloud",
    "开启朗读模式": "reader.start_read_aloud",
    "朗读": "reader.start_read_aloud",
    "开始朗读": "reader.start_read_aloud",
    "朗读这一页": "reader.start_read_aloud",
    "读给我听": "reader.start_read_aloud",
    "readaloud": "reader.start_read_aloud",
    "语音书签": "reader.open_voice_note",
    "打开语音书签": "reader.open_voice_note",
    "voicenote": "reader.open_voice_note",
    "词典": "reader.open_dictionary",
    "字典": "reader.open_dictionary",
    "查字典": "reader.open_dictionary",
    "查词典": "reader.open_dictionary",
    "打开词典": "reader.open_dictionary",
    "打开字典": "reader.open_dictionary",
    "dictionary": "reader.open_dictionary",
    "进度": "reader.open_progress",
    "跳转到": "reader.open_progress",
    "跳转到百分比": "reader.open_progress",
    "跳到百分比": "reader.open_progress",
    "跳转进度": "reader.open_progress",
    "打开进度": "reader.open_progress",
    "翻到百分之": "reader.open_progress",
    "gotopercent": "reader.open_progress",
    "二维码": "reader.open_qr",
    "以二维码显示本页": "reader.open_qr",
    "打开以二维码显示本页": "reader.open_qr",
    "打开二维码": "reader.open_qr",
    "显示二维码": "reader.open_qr",
    "qr": "reader.open_qr",
    "showqr": "reader.open_qr",
    "划线设置": "reader.open_ruled_lines",
    "行下虚线设置": "reader.open_ruled_lines",
    "打开行下虚线设置": "reader.open_ruled_lines",
    "打开划线设置": "reader.open_ruled_lines",
    "ruledlines": "reader.open_ruled_lines",
    "阅读设置": "reader.open_settings",
    "打开阅读设置": "reader.open_settings",
    "字体设置": "reader.open_settings",
    "打开字体设置": "reader.open_settings",
    "readersettings": "reader.open_settings",
    "同步": "reader.open_sync",
    "同步进度": "reader.open_sync",
    "同步阅读进度": "reader.open_sync",
    "打开同步": "reader.open_sync",
    "koreadersync": "reader.open_sync",
    "kosync": "reader.open_sync",
    "专注计时": "reader.open_focus_timer",
    "继续专注计时": "reader.open_focus_timer",
    "暂停专注计时": "reader.open_focus_timer",
    "继续专注": "reader.open_focus_timer",
    "暂停专注": "reader.open_focus_timer",
    "打开继续专注计时": "reader.open_focus_timer",
    "打开暂停专注计时": "reader.open_focus_timer",
    "番茄钟": "reader.open_focus_timer",
    "打开专注计时": "reader.open_focus_timer",
    "打开番茄钟": "reader.open_focus_timer",
    "focustimer": "reader.open_focus_timer",
    "截图": "reader.take_screenshot",
    "截屏": "reader.take_screenshot",
    "保存截图": "reader.take_screenshot",
    "screenshot": "reader.take_screenshot",
    "阅读方向": "reader.rotate_screen",
    "切换阅读方向": "reader.rotate_screen",
    "旋转屏幕": "reader.rotate_screen",
    "旋转": "reader.rotate_screen",
    "切换横屏": "reader.rotate_screen",
    "切换竖屏": "reader.rotate_screen",
    "rotatescreen": "reader.rotate_screen",
    "自动翻页": "reader.toggle_auto_page_turn",
    "自动翻页每分钟页数": "reader.toggle_auto_page_turn",
    "打开自动翻页每分钟页数": "reader.toggle_auto_page_turn",
    "打开自动翻页": "reader.toggle_auto_page_turn",
    "autopageturn": "reader.toggle_auto_page_turn",
    "删除缓存": "reader.delete_cache",
    "删除书籍缓存": "reader.delete_cache",
    "清除书籍缓存": "reader.delete_cache",
    "清理书籍缓存": "reader.delete_cache",
    "清理缓存": "reader.delete_cache",
    "清除缓存": "reader.delete_cache",
    "deletecache": "reader.delete_cache",
    "结束专注": "reader.end_focus_timer",
    "结束专注计时": "reader.end_focus_timer",
    "打开结束专注": "reader.end_focus_timer",
    "endfocus": "reader.end_focus_timer",
}

_CN_DIGITS = {
    "零": 0,
    "〇": 0,
    "一": 1,
    "二": 2,
    "两": 2,
    "三": 3,
    "四": 4,
    "五": 5,
    "六": 6,
    "七": 7,
    "八": 8,
    "九": 9,
}
_CN_UNITS = {"十": 10, "百": 100, "千": 1000}

# Strip whitespace, punctuation and symbols, including the emoji that the
# local SenseVoice service appends to some Chinese transcripts ("...😊").
# Keep letters/digits/CJK (Python \w matches all of them).
_PUNCT_RE = re.compile(r"[\W_]+", re.UNICODE)
_SIGNED_OR_DECIMAL_RE = re.compile(
    r"(?:[-−－]\s*[0-9]+|\d+\s*\.\s*\d+|负\s*(?:[0-9]+|[零〇一二两三四五六七八九十百]+))"
)
_SETTING_OR_PAGE_RE = re.compile(r"音量|声音|字号|字体|休眠|睡眠|页|百分比|进度")


@dataclass(frozen=True)
class VoiceTurnResult:
    """One fast-path voice turn: optional reply plus follow-up hint.

    ``follow_up`` tells the device to reopen the microphone after the spoken
    reply (confirmation prompts, low-quality clarification, book-choice or
    intent-router clarification questions). Final receipts and executed command
    replies leave it False.
    """

    reply: str | None = None
    follow_up: bool = False


@dataclass(frozen=True)
class VoiceCommand:
    action: str
    params: dict
    kind: str


def _parse_chinese_number(text: str) -> int | None:
    if not text:
        return None
    if all(ch in _CN_DIGITS for ch in text) and len(text) > 1:
        # e.g. 一二 -> 12? Usually ASR writes 十二; reject ambiguous digit strings
        # longer than 4, accept positional style only with units.
        if len(text) > 4:
            return None
        value = 0
        for ch in text:
            value = value * 10 + _CN_DIGITS[ch]
        return value
    total = 0
    section = 0
    number = 0
    saw = False
    for ch in text:
        if ch in _CN_DIGITS:
            number = _CN_DIGITS[ch]
            saw = True
        elif ch in _CN_UNITS:
            unit = _CN_UNITS[ch]
            if number == 0 and unit == 10 and not saw:
                number = 1
            section += number * unit
            number = 0
            saw = True
        else:
            return None
    if not saw:
        return None
    total += section + number
    return total


def _parse_page(token: str) -> int | None:
    token = token.strip()
    if token.isdigit():
        value = int(token)
    else:
        value = _parse_chinese_number(token)
    if value is None or value < 1 or value > 1_000_000:
        return None
    return value


_CN_PAGE_RE = re.compile(
    r"^(?:(?:翻到|跳到|去到|转到|打开|去)第?|第)([0-9]+|[零〇一二两三四五六七八九十百千]+)页$"
)
_EN_PAGE_RE = re.compile(r"^(?:gotopage|jumptopage|turntopage|page|topage)([0-9]+)$")
_CN_MUSIC_RE = re.compile(
    r"^(?:播放|放|听|来)第?([0-9]+|[零〇一二两三四五六七八九十百千]+)首(?:歌|歌曲|音乐)?$"
)

# ── UI navigation and settings voice controls ────────────────────────────

_UI_BACK = {
    "返回",
    "返回上一级",
    "返回上级",
    "上一级",
    "后退",
    "退出菜单",
    "退出当前菜单",
    "关闭菜单",
    "back",
    "goback",
}

_UI_LIST = {
    "当前菜单",
    "查看菜单",
    "列出菜单",
    "菜单列表",
    "当前界面",
    "这里有什么",
    "有什么选项",
    "列出选项",
    "listmenu",
    "currentmenu",
    "showmenu",
}

_UI_OPEN_TARGETS = {
    # SettingsActivity tabs (display/reader/controls/system). "打开系统设置"
    # keeps its existing app.open_settings mapping in _OPEN_COMMANDS.
    "显示设置": "settings.display",
    "打开显示设置": "settings.display",
    "显示设置页": "settings.display",
    "按键设置": "settings.controls",
    "打开按键设置": "settings.controls",
    "按键设置页": "settings.controls",
    "阅读偏好": "settings.reader",
    "阅读偏好设置": "settings.reader",
    "打开阅读偏好设置": "settings.reader",
    "系统设置页": "settings.system",
    "打开系统设置页": "settings.system",
}

_SETTINGS_LIST_COMMANDS = {
    "设置列表": "all",
    "所有设置": "all",
    "查看所有设置": "all",
    "查看设置列表": "all",
    "列出所有设置": "all",
    "列出设置": "all",
    "有哪些设置": "all",
    "settingslist": "all",
    "显示设置列表": "display",
    "查看显示设置": "display",
    "列出显示设置": "display",
    "按键设置列表": "controls",
    "查看按键设置": "controls",
    "列出按键设置": "controls",
    "系统设置列表": "system",
    "查看系统设置": "system",
    "列出系统设置": "system",
    "阅读设置列表": "reader",
    "查看阅读设置列表": "reader",
}

_SELECT_LABEL_IDS = {
    "音量": "setting:volume",
    "字体": "setting:fontFamily",
    "字体大小": "setting:fontSize",
    "字号": "setting:fontSize",
    "行距": "setting:lineSpacing",
    "页边距": "setting:screenMargin",
    "段落对齐": "setting:paragraphAlignment",
    "对齐方式": "setting:paragraphAlignment",
    "屏幕方向": "setting:orientation",
    "阅读方向": "setting:orientation",
    "休眠屏幕": "setting:sleepScreen",
    "睡眠屏幕": "setting:sleepScreen",
    "休眠时间": "setting:sleepTimeoutMinutes",
    "自动休眠": "setting:sleepTimeoutMinutes",
    "主题": "setting:uiTheme",
    "界面主题": "setting:uiTheme",
    "刷新频率": "setting:refreshFrequency",
    "隐藏电池": "setting:hideBatteryPercentage",
    "按键布局": "setting:sideButtonLayout",
    "长按行为": "setting:longPressButtonBehavior",
    "短按电源键": "setting:shortPwrBtn",
    "文字抗锯齿": "setting:textAntiAliasing",
    "断字": "setting:hyphenationEnabled",
    "专注阅读": "setting:focusReadingEnabled",
    "隐藏文件": "setting:showHiddenFiles",
    "语音中继": "setting:voiceRelayEnabled",
    "计划提醒": "setting:planReminder",
    "按键音": "setting:soundFeedback",
}
_UI_SELECT_ITEMS: dict[str, str] = {}
for _label, _item_id in _SELECT_LABEL_IDS.items():
    for _verb in ("选择", "选", "点击", "点", "选中", "进入"):
        _UI_SELECT_ITEMS[_verb + _label] = _item_id

# key -> natural Chinese labels used for toggles / state queries.
_SETTING_LABELS: dict[str, tuple[str, ...]] = {
    "soundFeedback": ("按键音", "按键声音", "声音反馈"),
    "fadingFix": ("防残影", "残影修复"),
    "embeddedStyle": ("嵌入样式", "内嵌样式"),
    "focusReadingEnabled": ("专注阅读",),
    "hyphenationEnabled": ("断字", "连字符", "自动断字"),
    "extraParagraphSpacing": ("段间距", "段落间距"),
    "textAntiAliasing": ("文字抗锯齿", "字体抗锯齿"),
    "ruledLines": ("行下虚线", "划线"),
    "showHiddenFiles": ("显示隐藏文件",),
    "removeReadBooksFromRecents": ("读完移除最近",),
    "moveFinishedToReadFolder": ("读完移动到已读",),
    "voiceRelayEnabled": ("语音中继", "云端语音"),
    "chapterAiInvite": ("章节邀请", "章节结束邀请"),
    "planReminder": ("计划提醒", "阅读计划提醒"),
    "frontButtonFollowOrientation": ("按键跟随方向", "前键跟随方向"),
    "pwrBtnFootnoteBack": ("电源键脚注返回",),
    "statusBarBattery": ("状态栏电池", "状态栏电量"),
    "statusBarChapterPageCount": ("状态栏章节页数",),
    "statusBarBookProgressPercentage": ("状态栏进度百分比",),
}

_TOGGLE_COMMANDS: dict[str, tuple[str, bool]] = {}
for _key, _labels in _SETTING_LABELS.items():
    for _label in _labels:
        for _prefix in ("打开", "开启", "启用", "开", "启动"):
            _TOGGLE_COMMANDS[_prefix + _label] = (_key, True)
        for _prefix in ("关闭", "关掉", "禁用", "取消", "关"):
            _TOGGLE_COMMANDS[_prefix + _label] = (_key, False)
_TOGGLE_COMMANDS.update(
    {
        "显示隐藏文件": ("showHiddenFiles", True),
        "不显示隐藏文件": ("showHiddenFiles", False),
        "隐藏隐藏文件": ("showHiddenFiles", False),
        "静音": ("volume", 0),
    }
)

_SETTING_GET_COMMANDS: dict[str, str] = {}
for _key, _labels in _SETTING_LABELS.items():
    for _label in _labels:
        for _prefix in ("查询", "查看", "当前", "是否开启", "是否打开"):
            _SETTING_GET_COMMANDS[_prefix + _label] = _key
        for _suffix in ("状态", "是多少", "多少", "开了吗", "打开了吗"):
            _SETTING_GET_COMMANDS[_label + _suffix] = _key
for _key, _labels in {
    "volume": ("音量", "声音"),
    "fontSize": ("字号", "字体大小"),
    "fontFamily": ("字体", "阅读字体"),
    "sleepTimeoutMinutes": ("休眠时间", "自动休眠"),
    "uiTheme": ("主题", "界面主题"),
    "lineSpacing": ("行距",),
    "sleepScreen": ("休眠屏幕", "睡眠屏幕"),
}.items():
    for _label in _labels:
        for _prefix in ("查询", "查看", "当前", "现在"):
            _SETTING_GET_COMMANDS[_prefix + _label] = _key
            for _suffix in ("状态", "是多少", "多少"):
                _SETTING_GET_COMMANDS[_prefix + _label + _suffix] = _key
        for _suffix in ("状态", "是多少", "多少", "现在是多少", "现在多少"):
            _SETTING_GET_COMMANDS[_label + _suffix] = _key

_VOLUME_RELATIVE: dict[str, int] = {}
for _phrase in (
    "音量大一点", "音量大点", "声音大一点", "声音大点", "大一点声", "大点声", "大一点声音",
    "调大音量", "音量调大", "音量增大", "增大音量", "声音大一些",
):
    _VOLUME_RELATIVE[_phrase] = 10
for _phrase in (
    "音量小一点", "音量小点", "声音小一点", "声音小点", "小一点声", "小点声", "小一点声音",
    "调小音量", "音量调小", "音量减小", "减小音量", "声音小一些", "音量减小一点",
    "音量降低", "音量再小一点", "声音调小", "声音调小一点", "声音再小一点", "小声一点", "小声点",
):
    _VOLUME_RELATIVE[_phrase] = -10

_FONT_SIZE_RELATIVE: dict[str, int] = {}
for _phrase in (
    "字号大一点", "字号大点", "字体大一点", "字体大点", "字大一点", "字大点",
    "字号调大", "字体调大", "字号增大", "字号加大", "字号再大一点", "字体再大一点",
    "字太小了", "字大一些", "字体大一些",
):
    _FONT_SIZE_RELATIVE[_phrase] = 1
for _phrase in (
    "字号小一点", "字号小点", "字体小一点", "字体小点", "字小一点", "字小点",
    "字号调小", "字体调小", "字号减小", "字号缩小", "字号再小一点", "字体再小一点",
    "字太大了", "字小一些", "字体小一些",
):
    _FONT_SIZE_RELATIVE[_phrase] = -1

_SELECT_INDEX_RE = re.compile(
    r"^(?:选择|选|点击|点|选中|打开|进入|按)第?([0-9]+|[零〇一二两三四五六七八九十百千]+)(?:项|个|条|行)?$"
)
_VOLUME_SET_RE = re.compile(
    r"^(?:把|将)?(?:音量|声音)(?:调到|调至|调整到|调整为|设为|设置为|设成|改成|到|为)?(?:百分之)?([0-9]+|[零〇一二两三四五六七八九十百]+)$"
)
_VOLUME_RELATIVE_RE = re.compile(
    r"^(?:把|将)?(?:音量|声音)(?:再)?(调大|大|调高|提高|开大|加大|增大|调小|小|调低|降低|关小|减小)(?:一点|一些|点|些)?$"
)
_FONT_SIZE_RELATIVE_RE = re.compile(
    r"^(?:把|将)?(?:字号|字体大小|字体|字)(?:再)?(调大|大|放大|调小|小|缩小)(?:一点|一些|点|些)?$"
)
_SLEEP_SET_RE = re.compile(
    r"^(?:把|将)?(?:休眠时间|自动休眠时间|自动休眠|睡眠时间|休眠)(?:设为|设置为|设成|改成|调到|调为|为|调成)?([0-9]+|[零〇一二两三四五六七八九十百]+)(?:分钟)?$"
)
_SLEEP_NEVER_RE = re.compile(
    r"^(?:把|将)?(?:休眠时间|自动休眠时间|自动休眠|睡眠时间|休眠)(?:设为|设置为|设成|改成|调到|调为|为|调成)?(从不|永不|从不休眠|关闭)$"
)
_FONT_SIZE_RE = re.compile(
    r"^(?:把|将)?(?:字号|字体大小|字大小)(?:设为|设置为|设成|调为|调到|改成|为)?(小|中|大|特大|超大)$"
)
_FONT_FAMILY_RE = re.compile(
    r"^(?:把|将)?(?:阅读)?字体(?:设为|设置为|设成|改成|换为|换成|调为|为)?(?:为)?"
    r"(notoserif|serif|宋体|衬线体|衬线|notosans|sans|黑体|无衬线|无衬线体)$"
)
_LINE_SPACING_RE = re.compile(
    r"^(?:把|将)?行距(?:设为|设置为|设成|调为|调到|改成|为)?(紧凑|正常|宽松|紧|宽)$"
)
_ORIENTATION_COMMANDS = {
    "竖屏": 0,
    "竖屏显示": 0,
    "屏幕竖屏": 0,
    "横屏": 1,
    "横屏显示": 1,
    "屏幕横屏": 1,
    "横屏顺时针": 1,
    "横屏逆时针": 3,
    "反向横屏": 3,
    "倒置": 2,
    "屏幕倒置": 2,
    "倒置显示": 2,
    "切换到竖屏": 0,
    "切换为竖屏": 0,
    "设置成竖屏": 0,
    "竖屏模式": 0,
    "切换到横屏": 1,
    "切换为横屏": 1,
    "设置成横屏": 1,
    "横屏模式": 1,
    "横屏顺时针模式": 1,
    "切换到横屏顺时针": 1,
    "切换到横屏逆时针": 3,
    "切换为横屏逆时针": 3,
    "横屏逆时针模式": 3,
    "反向横屏模式": 3,
    "切换到倒置": 2,
    "切换为倒置": 2,
    "屏幕倒置显示": 2,
}


def _match_voice_command(compact: str) -> VoiceCommand | None:
    if compact in _CANCEL:
        return VoiceCommand("tts.stop", {}, "cancel")
    if compact in _STOP:
        return VoiceCommand("tts.stop", {}, "stop")
    if compact in _NEXT:
        return VoiceCommand("reader.next_page", {"count": 1}, "next")
    if compact in _PREV:
        return VoiceCommand("reader.previous_page", {"count": 1}, "prev")
    if compact in _CALENDAR:
        return VoiceCommand("app.open_calendar", {}, "open_calendar")
    if compact in _HOME:
        return VoiceCommand("app.go_home", {}, "home")
    if compact in _UI_BACK:
        return VoiceCommand("ui.back", {}, "ui.back")
    if compact in _UI_LIST:
        return VoiceCommand("ui.list", {}, "ui.list")
    if compact in _UI_OPEN_TARGETS:
        return VoiceCommand("ui.open", {"target": _UI_OPEN_TARGETS[compact]}, "ui.open")
    if compact in _UI_SELECT_ITEMS:
        return VoiceCommand("ui.select", {"item": _UI_SELECT_ITEMS[compact]}, "ui.select")
    if compact in _TOGGLE_COMMANDS:
        key, enabled = _TOGGLE_COMMANDS[compact]
        if key == "volume":
            return VoiceCommand("settings.set", {"key": "volume", "value": int(enabled)}, "settings.set")
        return VoiceCommand("settings.set", {"key": key, "value": enabled}, "settings.set")
    if compact in _SETTINGS_LIST_COMMANDS:
        return VoiceCommand("settings.list", {"category": _SETTINGS_LIST_COMMANDS[compact]}, "settings.list")
    if compact in _SETTING_GET_COMMANDS:
        return VoiceCommand("settings.get", {"key": _SETTING_GET_COMMANDS[compact]}, "settings.get")
    if compact in _VOLUME_RELATIVE:
        return VoiceCommand("settings.adjust", {"key": "volume", "delta": _VOLUME_RELATIVE[compact]}, "settings.adjust")
    match = _VOLUME_RELATIVE_RE.fullmatch(compact)
    if match:
        verb = match.group(1)
        delta = 10 if verb in ("调大", "大", "调高", "提高", "开大", "加大", "增大") else -10
        return VoiceCommand("settings.adjust", {"key": "volume", "delta": delta}, "settings.adjust")
    if compact in _FONT_SIZE_RELATIVE:
        return VoiceCommand("settings.adjust", {"key": "fontSize", "delta": _FONT_SIZE_RELATIVE[compact]}, "settings.adjust")
    match = _FONT_SIZE_RELATIVE_RE.fullmatch(compact)
    if match:
        verb = match.group(1)
        delta = 1 if verb in ("调大", "大", "放大") else -1
        return VoiceCommand("settings.adjust", {"key": "fontSize", "delta": delta}, "settings.adjust")
    if compact in _ORIENTATION_COMMANDS:
        return VoiceCommand("settings.set", {"key": "orientation", "value": _ORIENTATION_COMMANDS[compact]}, "settings.set")
    if compact in _OPEN_COMMANDS:
        action = _OPEN_COMMANDS[compact]
        return VoiceCommand(action, {}, action)

    match = _CN_PAGE_RE.fullmatch(compact)
    if match:
        page = _parse_page(match.group(1))
        if page is not None:
            return VoiceCommand("reader.goto_page", {"page": page}, "goto")
        return None
    match = _EN_PAGE_RE.fullmatch(compact)
    if match:
        page = _parse_page(match.group(1))
        if page is not None:
            return VoiceCommand("reader.goto_page", {"page": page}, "goto")
    match = _CN_MUSIC_RE.fullmatch(compact)
    if match:
        token = match.group(1)
        number = int(token) if token.isdigit() else _parse_chinese_number(token)
        if number is not None and 1 <= number <= 128:
            return VoiceCommand("media.play", {"index": number - 1}, "media.play")
        return None
    match = _SELECT_INDEX_RE.fullmatch(compact)
    if match:
        token = match.group(1)
        number = int(token) if token.isdigit() else _parse_chinese_number(token)
        if number is not None and 1 <= number <= 1001:
            return VoiceCommand("ui.select", {"index": number - 1}, "ui.select")
        return None
    match = _VOLUME_SET_RE.fullmatch(compact)
    if match:
        token = match.group(1)
        number = int(token) if token.isdigit() else _parse_chinese_number(token)
        if number is not None and 0 <= number <= 100:
            return VoiceCommand("settings.set", {"key": "volume", "value": number}, "settings.set")
        return None
    match = _SLEEP_SET_RE.fullmatch(compact)
    if match:
        token = match.group(1)
        number = int(token) if token.isdigit() else _parse_chinese_number(token)
        if number is not None and 1 <= number <= 31:
            return VoiceCommand("settings.set", {"key": "sleepTimeoutMinutes", "value": number}, "settings.set")
        return None
    if compact in ("关闭自动休眠", "从不休眠", "休眠时间从不", "休眠时间设为从不", "休眠设为从不") or _SLEEP_NEVER_RE.fullmatch(compact):
        return VoiceCommand("settings.set", {"key": "sleepTimeoutMinutes", "value": 31}, "settings.set")
    if compact in ("最大音量", "音量最大", "音量调到最大", "音量设为最大"):
        return VoiceCommand("settings.set", {"key": "volume", "value": 100}, "settings.set")
    if compact in ("字号最大", "字号调到最大", "字号设为最大", "最大字号"):
        return VoiceCommand("settings.set", {"key": "fontSize", "value": 3}, "settings.set")
    if compact in ("字号最小", "字号调到最小", "字号设为最小", "最小字号"):
        return VoiceCommand("settings.set", {"key": "fontSize", "value": 0}, "settings.set")
    if compact in ("最小音量", "音量最小", "音量调到最小", "音量设为最小"):
        return VoiceCommand("settings.set", {"key": "volume", "value": 0}, "settings.set")
    match = _FONT_SIZE_RE.fullmatch(compact)
    if match:
        value = {"小": 0, "中": 1, "大": 2, "特大": 3, "超大": 3}[match.group(1)]
        return VoiceCommand("settings.set", {"key": "fontSize", "value": value}, "settings.set")
    match = _FONT_FAMILY_RE.fullmatch(compact)
    if match:
        family = match.group(1)
        value = 0 if family in ("notoserif", "serif", "宋体", "衬线体", "衬线") else 1
        return VoiceCommand("settings.set", {"key": "fontFamily", "value": value}, "settings.set")
    match = _LINE_SPACING_RE.fullmatch(compact)
    if match:
        value = {"紧": 0, "紧凑": 0, "正常": 1, "宽": 2, "宽松": 2}[match.group(1)]
        return VoiceCommand("settings.set", {"key": "lineSpacing", "value": value}, "settings.set")
    return None


_POLITE_PREFIXES = (
    "请你帮我",
    "请帮我",
    "麻烦帮我",
    "帮我",
    "给我",
    "麻烦",
    "请你",
    "请",
    "能不能",
    "可以帮我",
    "可以",
)
_TRAILING_PARTICLES = ("吧", "呀", "啊", "吗", "嘛", "呢")


def _voice_candidates(compact: str) -> list[str]:
    """Bounded normalization variants (polite prefix / particles / 一下)."""
    out: list[str] = []
    seen: set[str] = set()
    queue = [compact]
    while queue and len(seen) < 24:
        cur = queue.pop(0)
        if not cur or cur in seen:
            continue
        seen.add(cur)
        out.append(cur)
        if cur.startswith("先") and len(cur) > 1:
            queue.append(cur[1:])
        for prefix in _POLITE_PREFIXES:
            if cur.startswith(prefix) and len(cur) > len(prefix):
                queue.append(cur[len(prefix) :])
                break
        for particle in _TRAILING_PARTICLES:
            if cur.endswith(particle) and len(cur) > 1:
                queue.append(cur[:-1])
                break
        if "一下" in cur and len(cur) > 2:
            queue.append(cur.replace("一下", "", 1))
    return out


# ── Goal-level target resolution (named song/artist, book title) ──────────
# Exact menu phrases above win first. These helpers only run when no menu or
# numeric-index command matched, and extract the target from the original
# transcript so punctuation inside a title (e.g. 《三体：黑暗森林》) survives.

_GENERIC_UI_QUERIES = frozenset(
    {
        "设置",
        "系统设置",
        "文件",
        "文件浏览",
        "文件管理",
        "浏览文件",
        "最近阅读",
        "最近书籍",
        "最近书",
        "最近的书",
        "生字词",
        "生子词",
        "生词",
        "今日复习",
        "复习",
        "阅读管理",
        "阅读管理器",
        "微信读书",
        "微信阅读",
        "市场",
        "市场行情",
        "语音",
        "语音助手",
        "ai",
        "ai助手",
        "爱助手",
        "多媒体",
        "音乐",
        "本地音乐",
        "音乐播放器",
        "文件传输",
        "传书",
        "飞鸽传书",
        "飞鸽",
        "首页",
        "主页",
        "菜单",
        "阅读菜单",
        "目录",
        "章节",
        "书签",
        "词典",
        "字典",
        "进度",
        "二维码",
        "阅读设置",
        "字体设置",
        "同步",
        "番茄钟",
        "截图",
        "阅读方向",
        "自动翻页",
        "删除缓存",
        "结束专注",
        "日历",
        "万年历",
        "书",
        "书籍",
        "这本书",
        "那本书",
        "本书",
        "一书",
        "书架",
        "书库",
        "阅读器",
        "电子书",
        "天气",
        "新闻",
        "时间",
        "日期",
        "星期",
        "暂停",
        "继续",
        "停止",
        "下一首",
        "上一首",
    }
)

_GENERIC_MEDIA_QUERIES = _GENERIC_UI_QUERIES | frozenset(
    {
        "歌曲",
        "歌",
        "首歌",
        "点音乐",
        "点歌",
        "本地歌曲",
        "推荐歌曲",
        "推荐音乐",
        "播放",
        "听歌",
        "听音乐",
        "放歌",
        "音乐库",
        "纯音乐",
    }
)

_GENERIC_BOOK_QUERIES = _GENERIC_UI_QUERIES | frozenset(
    {
        "所有书",
        "全部书",
        "我的书",
        "本地书",
        "已读书",
        "未读书",
        "一本书",
        "一本",
        "这本",
        "那本",
    }
)

_QUESTION_QUERY_RE = re.compile(
    r"(?:什么|怎么|为什么|为何|哪[里个些儿]?|多少|几号|几点|几月|星期几|周几|"
    r"天气|温度|日期|时间|现在几点|吗|呢|[?？])"
)
_ORDINAL_MEDIA_RE = re.compile(
    r"^第?\s*[0-9零〇一二两三四五六七八九十百千]+\s*(?:首|首歌|歌曲|页|个|项)"
)
_GENERIC_BOOK_TARGET_RE = re.compile(
    r"^(?:那个|这个|哪个|那些|这些)?\s*(?:设置|系统设置|界面|页面|菜单|选项|应用|功能|模式|"
    r"助手|管理器|传输|同步|书库|书架|文件|目录|列表|中心)$"
)
_QUERY_HAS_CONTENT_RE = re.compile(r"[0-9A-Za-z\u3400-\u9fff]")

_QUOTE_PAIRS = (
    ("《", "》"),
    ("〈", "〉"),
    ("「", "」"),
    ("『", "』"),
    ("“", "”"),
    ("‘", "’"),
    ('"', '"'),
    ("'", "'"),
)

_MEDIA_QUOTE_PREFIX_RE = re.compile(
    r"^(?:(?:我想|我要|想|要)\s*)?(?:播放|放|听|来)\s*"
    r"(?:(?:一下|一首歌|一首|首歌曲|首|这首歌|那首歌|这首|那首|歌曲|歌|音乐|曲子|点|一些)\s*)?"
    r"(?:的\s*)?$"
)
_MEDIA_QUOTE_ARTIST_PREFIX_RE = re.compile(
    r"^(?:(?:我想|我要|想|要)\s*)?(?:播放|放|听|来)\s*"
    r"(?:(?:一下|一首歌|一首|首歌曲|首|这首歌|那首歌|这首|那首|歌曲|歌|音乐|曲子|点|一些)\s*)?"
    r"(?P<artist>[^\s《》〈〉「」『』“”‘’\"']{1,60}?)\s*的\s*$"
)
_MEDIA_QUERY_RE = re.compile(
    r"^(?:(?P<intent>我想|我要|想|要)\s*)?"
    r"(?P<verb>播放|放|听|来)\s*"
    r"(?:(?P<measure>一首歌|一首|首歌曲|首|首歌|这首歌曲|这首|那首|歌曲|歌|音乐|曲子|一下|一点|点|一些)\s*)?"
    r"(?P<rest>.+)$"
)
_BOOK_QUOTE_PREFIX_RE = re.compile(
    r"^(?:(?:我想|我要|想|要)\s*)?"
    r"(?P<verb>打开|找一下|找找|找|翻阅|阅读|看|读)?\s*"
    r"(?:(?:一下|这本|那本|本)\s*)?"
    r"(?:(?:书|书籍)\s*)?"
    r"(?:的\s*)?$"
)
_BOOK_QUERY_RE = re.compile(
    r"^(?:(?P<intent>我想|我要|想|要)\s*)?"
    r"(?P<verb>打开|找一下|找找|找|翻阅|阅读|看|读)\s*"
    r"(?:(?P<lead>一下|这本|那本|本|一本)\s*)?"
    r"(?P<rest>.+)$"
)


def _raw_voice_candidates(raw: str) -> list[str]:
    """Normalize polite prefixes / particles without stripping inner title punctuation."""
    out: list[str] = []
    seen: set[str] = set()
    queue = [raw.strip()]
    while queue and len(seen) < 24:
        cur = queue.pop(0).strip()
        if not cur or cur in seen:
            continue
        seen.add(cur)
        out.append(cur)
        squashed = re.sub(r"\s+", " ", cur)
        if squashed != cur:
            queue.append(squashed)
        if cur.startswith("先") and len(cur) > 1:
            queue.append(cur[1:].strip())
        for prefix in _POLITE_PREFIXES:
            if cur.startswith(prefix) and len(cur) > len(prefix):
                queue.append(cur[len(prefix) :].strip())
                break
        for particle in _TRAILING_PARTICLES + ("了",):
            if cur.endswith(particle) and len(cur) > 1:
                queue.append(cur[: -len(particle)].strip())
                break
    return out


def _extract_quoted(text: str) -> tuple[str, str, str] | None:
    """Return (prefix, inner, suffix) around the last quoted span, if any."""
    for open_q, close_q in _QUOTE_PAIRS:
        start = text.find(open_q)
        if start < 0:
            continue
        end = text.rfind(close_q)
        if end <= start:
            continue
        inner = text[start + len(open_q) : end].strip()
        if not inner:
            continue
        return text[:start].strip(), inner, text[end + len(close_q) :].strip()
    return None


def _valid_query_text(text: str, *, quoted: bool = False) -> str | None:
    if not isinstance(text, str):
        return None
    query = text.strip()
    if not query or len(query) > 80:
        return None
    if any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in query):
        return None
    try:
        encoded = query.encode("utf-8")
    except UnicodeEncodeError:
        return None
    if len(encoded) > 255:
        return None
    if not _QUERY_HAS_CONTENT_RE.search(query):
        return None
    if not quoted and _QUESTION_QUERY_RE.search(query):
        return None
    return query


# SenseVoice may insert "mp3"/"mp 三" before the song title; it is media-type
# noise, not part of the artist/title the music library stores.
_MEDIA_ASR_PREFIX_RE = re.compile(r"^(?:m\s*p\s*[3三])\s*[，,、:：\-]?\s*", re.IGNORECASE)


def _clean_media_query(text: str) -> str | None:
    query = text.strip().strip(" \t\"'“”‘’《》〈〉「」『』")
    query = _MEDIA_ASR_PREFIX_RE.sub("", query).strip()
    for particle in _TRAILING_PARTICLES:
        if query.endswith(particle) and len(query) > 1:
            query = query[: -len(particle)].strip()
            break
    if query.startswith("的"):
        query = query[1:].strip()
    for suffix in ("这首歌", "那首歌", "这首歌曲", "那首歌曲", "的歌曲", "的音乐", "的曲子", "的歌"):
        if query.endswith(suffix) and len(query) > len(suffix):
            query = query[: -len(suffix)].strip()
            break
    lowered = _PUNCT_RE.sub("", query).lower()
    if lowered in _GENERIC_MEDIA_QUERIES:
        return None
    if _ORDINAL_MEDIA_RE.match(query):
        return None
    return _valid_query_text(query)


def _clean_book_query(text: str) -> str | None:
    query = text.strip().strip(" \t\"'“”‘’《》〈〉「」『』")
    for particle in _TRAILING_PARTICLES:
        if query.endswith(particle) and len(query) > 1:
            query = query[: -len(particle)].strip()
            break
    if query.startswith("的"):
        query = query[1:].strip()
    raw_lowered = _PUNCT_RE.sub("", query).lower()
    if raw_lowered in _GENERIC_BOOK_QUERIES or _GENERIC_BOOK_TARGET_RE.match(raw_lowered):
        return None
    for suffix in ("这本书籍", "那本书籍", "这本书", "那本书", "本书", "一书"):
        if query.endswith(suffix) and len(query) > len(suffix):
            query = query[: -len(suffix)].strip()
            break
    lowered = _PUNCT_RE.sub("", query).lower()
    if lowered in _GENERIC_BOOK_QUERIES or _GENERIC_BOOK_TARGET_RE.match(lowered):
        return None
    return _valid_query_text(query)


def _match_media_goal(text: str) -> VoiceCommand | None:
    quoted = _extract_quoted(text)
    if quoted is not None:
        prefix, inner, suffix = quoted
        artist_prefix = _MEDIA_QUOTE_ARTIST_PREFIX_RE.fullmatch(prefix)
        if _MEDIA_QUOTE_PREFIX_RE.fullmatch(prefix) or artist_prefix is not None:
            cleaned_suffix = suffix
            for extra in ("这首歌", "那首歌", "这首歌曲", "那首歌曲", "这首", "那首", "歌曲", "歌"):
                if cleaned_suffix == extra:
                    cleaned_suffix = ""
                    break
            if cleaned_suffix == "":
                query_text = inner
                if artist_prefix is not None:
                    # "播放周杰伦的《晴天》" keeps both artist and title so the
                    # device can disambiguate same-titled tracks.
                    query_text = f"{artist_prefix.group('artist')} {inner}"
                query = _valid_query_text(query_text, quoted=True)
                if query:
                    return VoiceCommand("media.play", {"query": query}, "media.play")
        return None

    match = _MEDIA_QUERY_RE.fullmatch(text)
    if not match:
        return None
    intent = match.group("intent")
    verb = match.group("verb")
    measure = match.group("measure")
    rest = match.group("rest")
    if not rest.strip():
        return None
    strong_signal = bool(intent) or verb == "播放" or bool(measure)
    if not strong_signal:
        # Weak bare verbs (听/放/来) need a clear song marker, otherwise common
        # chit-chat such as "听说明天会下雨" would be mistaken for a query.
        if not rest.strip().endswith(("的歌", "的歌曲", "的音乐", "的曲子", "这首歌", "那首歌", "这首", "那首")):
            return None
    query = _clean_media_query(rest)
    if query is None:
        return None
    return VoiceCommand("media.play", {"query": query}, "media.play")


def _match_book_goal(text: str) -> VoiceCommand | None:
    quoted = _extract_quoted(text)
    if quoted is not None:
        prefix, inner, suffix = quoted
        match = _BOOK_QUOTE_PREFIX_RE.fullmatch(prefix)
        if match and match.group("verb"):
            cleaned_suffix = suffix
            for extra in ("这本书籍", "那本书籍", "这本书", "那本书", "本书", "一书"):
                if cleaned_suffix == extra:
                    cleaned_suffix = ""
                    break
            if cleaned_suffix == "":
                query = _valid_query_text(inner, quoted=True)
                if query:
                    return VoiceCommand("app.open_book", {"query": query}, "app.open_book")
        return None

    match = _BOOK_QUERY_RE.fullmatch(text)
    if not match:
        return None
    intent = match.group("intent")
    verb = match.group("verb")
    lead = match.group("lead")
    rest = match.group("rest")
    if not rest.strip():
        return None
    if not intent and verb in ("看", "读", "阅读", "翻阅") and not lead:
        # Bare "看/读" without "我想/我要" or an explicit 这本书 should not
        # hijack chat such as "看书有什么用"; require a book cue.
        if not rest.strip().endswith(("这本书", "那本书", "本书", "一书")):
            return None
    if not intent and verb in ("找", "找一下", "找找") and not lead and "书" not in rest:
        return None
    query = _clean_book_query(rest)
    if query is None:
        return None
    return VoiceCommand("app.open_book", {"query": query}, "app.open_book")


_GOAL_BREAK_RE = re.compile(r"(?:然后|接着|并且|随后|[，,；;。]|then|andthen)", re.IGNORECASE)


def _strip_quoted_spans(text: str) -> str:
    out = text
    for open_q, close_q in _QUOTE_PAIRS:
        start = out.find(open_q)
        while start >= 0:
            end = out.find(close_q, start + len(open_q))
            if end < 0:
                break
            out = out[:start] + out[end + len(close_q) :]
            start = out.find(open_q)
    return out


def _match_goal_query(raw: str) -> VoiceCommand | None:
    # A multi-step utterance whose other step is not a fast-path command must
    # not be swallowed as a single goal query (e.g. "打开显示设置然后讲个故事").
    if _GOAL_BREAK_RE.search(_strip_quoted_spans(raw)):
        return None
    for candidate in _raw_voice_candidates(raw):
        for matcher in (_match_media_goal, _match_book_goal):
            cmd = matcher(candidate)
            if cmd is not None:
                return cmd
    return None


def parse_confirmation_reply(text: str) -> str | None:
    """Classify a pending-confirmation reply: "confirm", "cancel" or None."""
    if not isinstance(text, str):
        return None
    raw = sanitize_transcript(text)
    if not raw or len(raw) > 24:
        return None
    compact = _PUNCT_RE.sub("", raw).lower()
    if not compact:
        return None
    core = compact.rstrip("吧啊呀哦")
    if compact in _CONFIRM or core in _CONFIRM:
        return "confirm"
    cancel_extra = {"不确认", "取消确认", "不要", "不用", "别", "停止确认"}
    if compact in _CANCEL or compact in _STOP or core in _CANCEL or core in _STOP or core in cancel_extra:
        return "cancel"
    return None


def is_explicit_confirmation(text: str) -> bool:
    if not isinstance(text, str):
        return False
    return _PUNCT_RE.sub("", sanitize_transcript(text)).lower() in _CONFIRM_STRICT


def parse_voice_command(text: str) -> VoiceCommand | None:
    if not isinstance(text, str):
        return None
    raw = sanitize_transcript(text)
    if not raw or len(raw) > MAX_COMMAND_CHARS:
        return None
    # Do not strip a sign or decimal point and silently turn an invalid value
    # such as "-5" or "1.5" into a valid one ("5", "15").  Let the LLM/router
    # (or the normal chat path) handle these utterances instead.
    if _SIGNED_OR_DECIMAL_RE.search(raw) and _SETTING_OR_PAGE_RE.search(raw):
        return None
    compact = _PUNCT_RE.sub("", raw).lower()
    if not compact or len(compact) > MAX_COMMAND_CHARS:
        return None
    # Exact match first so phrases like "停一下" keep their literal meaning.
    cmd = _match_voice_command(compact)
    if cmd is not None:
        return cmd
    for candidate in _voice_candidates(compact):
        cmd = _match_voice_command(candidate)
        if cmd is not None:
            return cmd
    return _match_goal_query(raw)


# Connectors between two goal steps: "停止朗读，然后翻到第 5 页". A plan is
# only accepted when every part is a complete fast-path command; otherwise the
# whole utterance falls through to the LLM so nothing is half executed.
_PLAN_SPLIT_RE = re.compile(
    r"(?:然后|接着|并且|随后|再|，|,|；|;|。|\.|then|andthen)",
    re.IGNORECASE,
)
MAX_PLAN_STEPS = 4


def parse_voice_plan(text: str) -> list[VoiceCommand] | None:
    """Parse one utterance into ordered fast-path commands (1..4 steps).

    A single command is a one-step plan. Compound utterances separated by a
    conjunction or comma are split and each part must parse on its own; if any
    part is not a complete fast-path command, None is returned."""
    if not isinstance(text, str):
        return None
    # ASR 默认带标点和表情符号：句末标点/表情不属于命令，也不能进书名/歌名。
    raw = sanitize_transcript(text).rstrip("。！？!?.，,、～~ ")
    if not raw or len(raw) > MAX_COMMAND_CHARS * MAX_PLAN_STEPS:
        return None
    single = parse_voice_command(raw)
    parts = [part.strip() for part in _PLAN_SPLIT_RE.split(raw) if part.strip()]
    if len(parts) >= 2 and len(parts) <= MAX_PLAN_STEPS:
        steps: list[VoiceCommand] = []
        for part in parts:
            cmd = parse_voice_command(part)
            if cmd is None:
                steps = []
                break
            steps.append(cmd)
        if steps:
            return steps
    if single is not None:
        return [single]
    return None
