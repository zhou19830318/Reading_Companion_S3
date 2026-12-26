"""Lightweight ontology candidate recall and LLM action-boundary tests."""

from __future__ import annotations

import json

from relay.intent_router import parse_intent_response
from relay.ontology import resolve_candidates


def _device(screen: str) -> dict:
    return {"state": {"reader": {"screen": screen, "page_count": 10}}}


def test_standard_phrase_recalls_canonical_action():
    candidates = resolve_candidates("请打开日历", _device("home"))
    assert candidates
    assert candidates[0].action == "app.open_calendar"
    assert "日历" in candidates[0].matched_terms


def test_asr_confusion_phrase_recalls_action():
    candidates = resolve_candidates("打开生子词", _device("home"))
    assert candidates
    assert candidates[0].action == "app.open_review"


def test_pinyin_asr_phrase_recalls_action():
    candidates = resolve_candidates("xia yi ye", _device("reader"))
    assert candidates
    assert candidates[0].action == "reader.next_page"
    assert any(term.startswith("拼音:") for term in candidates[0].matched_terms)


def test_reader_context_is_used_for_ranking_without_bypassing_validation():
    in_reader = resolve_candidates("翻页", _device("reader"))
    on_home = resolve_candidates("翻页", _device("home"))
    assert in_reader and on_home
    assert in_reader[0].action == "reader.next_page"
    assert in_reader[0].context_match is True
    assert on_home[0].action == "reader.next_page"
    assert on_home[0].context_match is False


def test_llm_action_outside_candidate_set_is_rejected():
    raw = json.dumps({"intent": "control", "steps": [{"action": "app.open_settings", "params": {}}]})
    assert parse_intent_response(raw, _device("home"), allowed_actions={"app.open_calendar"}) is None


def test_clarify_is_allowed_when_candidates_are_ambiguous():
    raw = json.dumps({"intent": "clarify", "reply": "您要打开系统设置还是阅读设置？"})
    decision = parse_intent_response(raw, _device("home"), allowed_actions={"app.open_settings"})
    assert decision is not None and decision.kind == "clarify"
