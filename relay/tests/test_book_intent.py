from __future__ import annotations

import pytest

from relay.book_intent import Book, BookIntent
from relay.control_protocol import parse_device_control_event
from relay.tool_registry import ToolError, _validate_open_book
from relay.voice_commands import parse_voice_plan

BOOKS = [
    Book("/books/三体.epub", "三体", "刘慈欣"),
    Book("/books/活着 - 余华.epub", "活着", "余华"),
    Book("/books/红楼梦.txt", "红楼梦"),
    Book("/books/平凡的世界.epub", "平凡的世界"),
    Book("/books/天气之子.epub", "天气之子"),
    Book("/books/哈利波特与魔法石.epub", "哈利波特与魔法石"),
    Book("/books/哈利波特与密室.epub", "哈利波特与密室"),
]


def opened(text: str, books=BOOKS, intent: BookIntent | None = None):
    intent = intent or BookIntent()
    outcome = intent.interpret("dev", text, books, parse_voice_plan(text))
    if outcome is None:
        return None
    return outcome.reply or [step.params["query"] for step in outcome.plan if step.action == "app.open_book"]


@pytest.mark.parametrize(
    "text",
    [
        "打开三体。", "帮我把三体打开", "打开三题", "打开山体", "打开三体可以吗", "打开电子书三体",
        "打开一本叫三体的书", "接着读三体", "找一下三体", "三体", "嗯，打开三体这本书。",
    ],
)
def test_phrasings_and_homophones_resolve_to_the_catalog_path(text):
    assert opened(text) == ["/books/三体.epub"]


@pytest.mark.parametrize(
    "text,path",
    [
        ("我想读余华的活着", "/books/活着 - 余华.epub"),
        ("翻开红楼梦", "/books/红楼梦.txt"),
        ("打开平凡世界", "/books/平凡的世界.epub"),
    ],
)
def test_author_and_dropped_particle(text, path):
    assert opened(text) == [path]


@pytest.mark.parametrize("text", ["继续阅读", "接着上次看", "打开刚才那本书。", "打开上次看的书", "打开上次看的书😔"])
def test_recent_references(text):
    assert opened(text) == ["@recent"]


@pytest.mark.parametrize(
    "text",
    ["打开三体😔", "帮我打开三体😊", "三体😔"],
)
def test_asr_emotion_symbols_do_not_break_book_matching(text):
    assert opened(text) == ["/books/三体.epub"]


@pytest.mark.parametrize(
    "text,query",
    [
        ("播放邓紫棋的泡沫😔", "邓紫棋的泡沫"),
        ("播放 mp 三邓紫棋的泡沫😔", "邓紫棋的泡沫"),
        ("播放mp3邓紫棋的泡沫", "邓紫棋的泡沫"),
    ],
)
def test_media_query_drops_asr_emoji_and_mp3_noise(text, query):
    plan = parse_voice_plan(text)
    assert plan is not None
    assert [(step.action, step.params) for step in plan] == [("media.play", {"query": query})]


@pytest.mark.parametrize("text", ["看天气", "今天天气怎么样", "打开设置。", "下一页", "这本书讲了什么"])
def test_unrelated_utterances_are_left_alone(text):
    assert opened(text) is None


def test_ambiguous_title_asks_then_accepts_an_ordinal():
    intent = BookIntent()
    reply = opened("打开哈利波特", intent=intent)
    assert "第一本" in reply and "第二本" in reply
    second = opened("第二个", intent=intent)
    assert len(second) == 1 and second[0].startswith("/books/哈利波特")


def test_follow_up_can_name_the_book_or_cancel_and_expires():
    intent = BookIntent()
    opened("打开哈利波特", intent=intent)
    assert opened("密室", intent=intent) == ["/books/哈利波特与密室.epub"]
    opened("打开哈利波特", intent=intent)
    assert opened("算了", intent=intent) == "好的，已取消。"

    now = [0.0]
    intent = BookIntent(clock=lambda: now[0])
    opened("打开哈利波特", intent=intent)
    now[0] = 61.0
    assert opened("第二个", intent=intent) is None


def test_without_a_catalog_nothing_changes():
    assert opened("打开三体", books=[]) is None


def test_long_paths_pass_validation_but_long_titles_do_not():
    path = "/books/" + "a" * 120 + ".epub"
    assert _validate_open_book({"query": path}) == {"query": path}
    with pytest.raises(ToolError):
        _validate_open_book({"query": "a" * 120})


def test_catalog_chunk_frame_parses():
    frame = (
        '{"protocol_version":2,"type":"catalog.chunk","device_id":"d","offset":0,"total":1,'
        '"books":[{"path":"/a.epub","title":"a","author":""}]}'
    )
    assert parse_device_control_event(frame).books[0].path == "/a.epub"
