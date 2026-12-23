"""Live retrieval: intent detection, search providers, weather answers and chat wiring."""

from __future__ import annotations

import asyncio
import json

import httpx
import pytest
from fastapi.testclient import TestClient

from relay import retrieval, weather
from relay.config import Settings, reload_settings
from relay.main import app
from relay.protocol import AudioEnd, AudioStart, SessionStart
from relay.providers.base import LlmUsage
from relay.retrieval import (
    RetrievalService,
    SearchError,
    SearchSource,
    WebSearchClient,
)
from relay.session import MEETING_SYSTEM_PROMPT, SessionState, VoiceSession

HEADERS = {
    "Authorization": "Bearer test-device-token",
    "X-Device-Id": "debug-client",
    "X-Voice-Protocol": "1",
}
ADMIN = {"Authorization": "Bearer test-admin-token"}

GEOCODING_URL = "https://geocoding-api.open-meteo.com/v1/search"
OPEN_METEO_URL = "https://api.open-meteo.com/v1/forecast"
CITY_GEO_JSON = {
    "results": [{"name": "北京", "latitude": 39.9042, "longitude": 116.4074, "country": "中国"}]
}
IP_GEO_PREFIX = "https://api.ip.sb/geoip/"
IP_GEO_JSON = {"ip": "223.5.5.5", "city": "常州", "latitude": 31.7736, "longitude": 119.9540}
OPEN_METEO_JSON = {
    "current": {"temperature_2m": 21.4, "weather_code": 3},
    "daily": {
        "time": ["2026-11-16", "2026-11-17", "2026-11-18", "2026-11-19", "2026-11-20"],
        "temperature_2m_max": [21.2, 20.0, 18.4, 19.0, 22.0],
        "temperature_2m_min": [13.4, 12.2, 11.0, 10.4, 13.1],
        "weather_code": [2, 3, 61, 45, 0],
        "precipitation_probability_max": [10, 20, 80, 30, 5],
    },
}
BEIJING_ANSWER = "北京今天多云，当前 21℃，气温 13～21℃，降水概率 10%。数据来源：Open-Meteo。"
CHANGZHOU_TOMORROW_ANSWER = "常州明天阴，气温 12～20℃，降水概率 20%。数据来源：Open-Meteo。"


def make_settings(**overrides) -> Settings:
    values = {
        "RELAY_DEVICE_TOKEN": "t",
        "WEB_SEARCH_PROVIDER": "",
        "WEB_SEARCH_API_KEY": "",
        "WEB_SEARCH_BASE_URL": "",
    }
    values.update(overrides)
    return Settings(**values)


class WeatherHTTP:
    def __init__(self, responses: dict[str, object]):
        self.responses = responses
        self.calls: list[tuple[str, dict | None]] = []

    async def __call__(self, url: str, params=None, timeout=None):
        self.calls.append((url, params))
        for prefix, payload in self.responses.items():
            if url.startswith(prefix):
                if callable(payload):
                    payload = payload(url, params)
                if isinstance(payload, Exception):
                    raise payload
                return payload if isinstance(payload, str) else json.dumps(payload)
        raise weather.WeatherError("upstream_unavailable")


class StubWeatherStore:
    def __init__(self, outcome=None, *, fail: bool = False):
        self.outcome = outcome
        self.fail = fail
        self.calls: list[tuple[str, str, int]] = []

    async def get(self, address: str, days: int = 5):
        self.calls.append(("ip", address, days))
        if self.fail:
            raise AssertionError("weather must not be called")
        if isinstance(self.outcome, Exception):
            raise self.outcome
        return self.outcome

    async def get_city(self, city: str, days: int = 5):
        self.calls.append(("city", city, days))
        if self.fail:
            raise AssertionError("weather must not be called")
        if isinstance(self.outcome, Exception):
            raise self.outcome
        return self.outcome


class StubSearchClient:
    def __init__(self, outcome, *, fail: bool = False):
        self.outcome = outcome
        self.fail = fail
        self.queries: list[str] = []

    async def search(self, query: str):
        self.queries.append(query)
        if self.fail:
            raise AssertionError("search must not be called")
        if isinstance(self.outcome, Exception):
            raise self.outcome
        return self.outcome


def install_search_http(monkeypatch, payload, calls: list[dict]):
    async def fake_request(
        self, method, url, *, params=None, headers=None, json_body=None, timeout=None
    ):
        calls.append(
            {
                "method": method,
                "url": url,
                "params": params,
                "headers": headers,
                "json_body": json_body,
            }
        )
        if isinstance(payload, Exception):
            raise payload
        return payload if isinstance(payload, str) else json.dumps(payload)

    monkeypatch.setattr(WebSearchClient, "_request", fake_request)


# ------------------------------------------------------------ intent helpers


@pytest.mark.parametrize(
    "text,expected",
    [
        ("今天天气怎么样", "weather"),
        ("北京今天天气怎么样", "weather"),
        ("上海明天会下雨吗", "weather"),
        ("What's the weather in Beijing?", "weather"),
        ("帮我搜索一下今天的新闻", "search"),
        ("搜索一下量子计算最新进展", "search"),
        ("今天黄金价格多少钱", "search"),
        ("今天股市怎么样", "search"),
        ("帮我查一下明天北京限行", "search"),
        ("百度一下上海电影节", "search"),
        ("你好", None),
        ("这本书讲了什么", None),
        ("下一页", None),
        ("今天适合读书吗", None),
    ],
)
def test_detect_intent(text, expected):
    assert retrieval.detect_intent(text) == expected


@pytest.mark.parametrize(
    "text,expected",
    [
        ("帮我搜索一下今天的新闻", "今天的新闻"),
        ("请帮我查一下上海电影节", "上海电影节"),
        ("麻烦你搜一搜量子计算", "量子计算"),
        ("搜索一下《三体》最新消息？", "《三体》最新消息"),
        ("你好", "你好"),
    ],
)
def test_clean_search_query(text, expected):
    assert retrieval.clean_search_query(text) == expected


# ------------------------------------------------------------- search config


def test_search_provider_aliases_and_readiness():
    assert make_settings(WEB_SEARCH_PROVIDER="searx").web_search_provider == "searxng"
    assert make_settings(WEB_SEARCH_PROVIDER="serp").web_search_provider == "serpapi"
    assert make_settings(WEB_SEARCH_PROVIDER="none").web_search_provider == ""
    assert make_settings(WEB_SEARCH_PROVIDER="brave-search").web_search_provider == "brave"
    assert make_settings(WEB_SEARCH_PROVIDER="bing-rss").web_search_provider == "bing"
    assert Settings(
        RELAY_DEVICE_TOKEN="t", SEARCH_PROVIDER="tavily", TAVILY_API_KEY="tk"
    ).web_search_provider == "tavily"
    assert Settings(
        RELAY_DEVICE_TOKEN="t", SEARCH_PROVIDER="brave", BRAVE_SEARCH_API_KEY="bk"
    ).web_search_api_key == "bk"
    assert Settings(
        RELAY_DEVICE_TOKEN="t", SEARCH_BASE_URL="https://searx.example"
    ).web_search_base_url == "https://searx.example"


def test_ready_report_reports_search_readiness_without_secrets():
    configured = make_settings(WEB_SEARCH_PROVIDER="tavily", WEB_SEARCH_API_KEY="super-secret-key")
    report = configured.ready_report()
    assert report["search"] == "configured"
    assert "super-secret-key" not in json.dumps(report)

    assert make_settings(WEB_SEARCH_PROVIDER="tavily").ready_report()["search"] == "missing_config"
    assert make_settings(WEB_SEARCH_PROVIDER="brave").ready_report()["search"] == "missing_config"
    searx = make_settings(WEB_SEARCH_PROVIDER="searx", WEB_SEARCH_BASE_URL="https://searx.example")
    assert searx.ready_report()["search"] == "configured"
    assert make_settings(WEB_SEARCH_PROVIDER="searx").ready_report()["search"] == "missing_config"
    custom = make_settings(WEB_SEARCH_PROVIDER="custom", WEB_SEARCH_BASE_URL="https://search.internal")
    assert custom.ready_report()["search"] == "configured"
    assert make_settings(WEB_SEARCH_PROVIDER="custom").ready_report()["search"] == "missing_config"
    assert make_settings(WEB_SEARCH_PROVIDER="bing").ready_report()["search"] == "configured"
    assert make_settings(WEB_SEARCH_PROVIDER="unknown").ready_report()["search"] == "missing_config"


def test_web_search_missing_config_is_explicit(monkeypatch):
    for overrides in (
        {"WEB_SEARCH_PROVIDER": ""},
        {"WEB_SEARCH_PROVIDER": "tavily", "WEB_SEARCH_API_KEY": ""},
        {"WEB_SEARCH_PROVIDER": "brave", "WEB_SEARCH_API_KEY": ""},
        {"WEB_SEARCH_PROVIDER": "searxng", "WEB_SEARCH_BASE_URL": ""},
        {"WEB_SEARCH_PROVIDER": "custom", "WEB_SEARCH_BASE_URL": ""},
        {"WEB_SEARCH_PROVIDER": "unknown"},
    ):
        client = WebSearchClient(make_settings(**overrides))
        assert client.configured is False
        with pytest.raises(SearchError) as excinfo:
            asyncio.run(client.search("今天的新闻"))
        assert excinfo.value.code == "missing_config"


# ---------------------------------------------------------- provider parsers


def test_tavily_search_parses_results_and_sends_key(monkeypatch):
    calls: list[dict] = []
    install_search_http(
        monkeypatch,
        {
            "results": [
                {"title": "Bad", "url": "ftp://invalid.example", "content": "ignore"},
                {"title": "A", "url": "https://a.example/1", "content": "alpha"},
                {"title": "B", "url": "https://b.example/2", "snippet": "beta"},
            ]
        },
        calls,
    )
    client = WebSearchClient(
        make_settings(WEB_SEARCH_PROVIDER="tavily", WEB_SEARCH_API_KEY="secret")
    )
    sources = asyncio.run(client.search("今天的新闻"))
    assert sources == [
        SearchSource("A", "https://a.example/1", "alpha"),
        SearchSource("B", "https://b.example/2", "beta"),
    ]
    assert calls[0]["method"] == "POST"
    assert calls[0]["url"] == "https://api.tavily.com/search"
    assert calls[0]["headers"]["Authorization"] == "Bearer secret"
    assert calls[0]["json_body"]["query"] == "今天的新闻"
    assert calls[0]["json_body"]["max_results"] == 5


def test_brave_search_parses_results_and_sends_token(monkeypatch):
    calls: list[dict] = []
    install_search_http(
        monkeypatch,
        {
            "web": {
                "results": [
                    {"title": "Brave", "url": "https://brave.example", "description": "desc"},
                    {"title": "Skip", "url": "javascript:void(0)", "description": "x"},
                ]
            }
        },
        calls,
    )
    client = WebSearchClient(
        make_settings(
            WEB_SEARCH_PROVIDER="brave",
            WEB_SEARCH_API_KEY="bk",
            WEB_SEARCH_MAX_RESULTS="3",
        )
    )
    sources = asyncio.run(client.search("latest news"))
    assert sources == [SearchSource("Brave", "https://brave.example", "desc")]
    assert calls[0]["method"] == "GET"
    assert calls[0]["url"] == "https://api.search.brave.com/res/v1/web/search"
    assert calls[0]["params"] == {"q": "latest news", "count": 3}
    assert calls[0]["headers"]["X-Subscription-Token"] == "bk"


def test_serpapi_search_alias_parses_organic_results(monkeypatch):
    calls: list[dict] = []
    install_search_http(
        monkeypatch,
        {
            "organic_results": [
                {"title": "Serp", "link": "https://serp.example", "snippet": "snip"}
            ]
        },
        calls,
    )
    client = WebSearchClient(
        make_settings(WEB_SEARCH_PROVIDER="serp", WEB_SEARCH_API_KEY="sk")
    )
    sources = asyncio.run(client.search("今日金价"))
    assert sources == [SearchSource("Serp", "https://serp.example", "snip")]
    assert calls[0]["method"] == "GET"
    assert calls[0]["url"] == "https://serpapi.com/search.json"
    assert calls[0]["params"]["q"] == "今日金价"
    assert calls[0]["params"]["api_key"] == "sk"


def test_searxng_search_appends_search_path(monkeypatch):
    calls: list[dict] = []
    install_search_http(
        monkeypatch,
        {"results": [{"title": "Searx", "url": "https://searx.example/r", "content": "body"}]},
        calls,
    )
    client = WebSearchClient(
        make_settings(
            WEB_SEARCH_PROVIDER="searx",
            WEB_SEARCH_BASE_URL="https://searx.example/",
        )
    )
    sources = asyncio.run(client.search("今日油价"))
    assert sources == [SearchSource("Searx", "https://searx.example/r", "body")]
    assert calls[0]["method"] == "GET"
    assert calls[0]["url"] == "https://searx.example/search"
    assert calls[0]["params"] == {
        "q": "今日油价",
        "format": "json",
        "language": "zh-CN",
        "safesearch": 1,
    }


def test_bing_search_parses_rss_and_skips_invalid_links(monkeypatch):
    calls: list[dict] = []
    rss = """<?xml version="1.0" encoding="utf-8"?>
    <rss version="2.0"><channel>
      <item><title>Bad</title><link>ftp://bad.example</link><description>x</description></item>
      <item><title>必应结果 &amp; 标题</title><link>https://bing.example/a</link><description>新闻摘要 &lt;b&gt;正文&lt;/b&gt;</description></item>
      <item><title>Second</title><link>https://bing.example/b</link><description>second</description></item>
    </channel></rss>"""
    install_search_http(monkeypatch, rss, calls)
    client = WebSearchClient(
        make_settings(WEB_SEARCH_PROVIDER="bing", WEB_SEARCH_MAX_RESULTS="1")
    )
    sources = asyncio.run(client.search("上海 新闻"))
    assert sources == [
        SearchSource("必应结果 & 标题", "https://bing.example/a", "新闻摘要 <b>正文</b>")
    ]
    assert calls[0]["method"] == "GET"
    assert calls[0]["url"] == "https://cn.bing.com/search"
    assert calls[0]["params"] == {"q": "上海 新闻", "format": "rss", "mkt": "zh-CN"}
    assert "Mozilla" in calls[0]["headers"]["User-Agent"]


def test_bing_search_bad_rss_is_unavailable(monkeypatch):
    calls: list[dict] = []
    install_search_http(monkeypatch, "<rss><broken>", calls)
    client = WebSearchClient(make_settings(WEB_SEARCH_PROVIDER="bing"))
    with pytest.raises(SearchError) as excinfo:
        asyncio.run(client.search("query"))
    assert excinfo.value.code == "unavailable"


def test_custom_search_posts_json_with_optional_bearer(monkeypatch):
    calls: list[dict] = []
    install_search_http(
        monkeypatch,
        {
            "items": [
                {
                    "title": "Custom",
                    "link": "https://custom.example/1",
                    "description": "result",
                }
            ]
        },
        calls,
    )
    client = WebSearchClient(
        make_settings(
            WEB_SEARCH_PROVIDER="custom",
            WEB_SEARCH_BASE_URL="https://search.internal/api",
            WEB_SEARCH_API_KEY="ck",
            WEB_SEARCH_MAX_RESULTS="4",
        )
    )
    sources = asyncio.run(client.search("上海电影节"))
    assert sources == [SearchSource("Custom", "https://custom.example/1", "result")]
    assert calls[0]["method"] == "POST"
    assert calls[0]["url"] == "https://search.internal/api"
    assert calls[0]["headers"]["Authorization"] == "Bearer ck"
    assert calls[0]["json_body"] == {"query": "上海电影节", "max_results": 4}


def test_web_search_empty_query_and_no_results(monkeypatch):
    client = WebSearchClient(
        make_settings(WEB_SEARCH_PROVIDER="tavily", WEB_SEARCH_API_KEY="secret")
    )
    with pytest.raises(SearchError) as excinfo:
        asyncio.run(client.search("   "))
    assert excinfo.value.code == "no_results"

    calls: list[dict] = []
    install_search_http(monkeypatch, {"results": []}, calls)
    with pytest.raises(SearchError) as excinfo:
        asyncio.run(client.search("no hits"))
    assert excinfo.value.code == "no_results"


class _FakeHttpResponse:
    def __init__(self, status_code: int, text: str):
        self.status_code = status_code
        self.text = text


class _FakeHttpClient:
    def __init__(self, outcome):
        self.outcome = outcome

    async def __aenter__(self):
        return self

    async def __aexit__(self, exc_type, exc, tb):
        return False

    async def request(self, *args, **kwargs):
        if isinstance(self.outcome, Exception):
            raise self.outcome
        return self.outcome


def test_web_search_request_maps_transport_status_and_bad_json_to_unavailable(monkeypatch):
    client = WebSearchClient(
        make_settings(WEB_SEARCH_PROVIDER="tavily", WEB_SEARCH_API_KEY="secret")
    )

    monkeypatch.setattr(
        retrieval.httpx,
        "AsyncClient",
        lambda **kwargs: _FakeHttpClient(httpx.ConnectError("boom")),
    )
    with pytest.raises(SearchError) as excinfo:
        asyncio.run(client.search("query"))
    assert excinfo.value.code == "unavailable"

    monkeypatch.setattr(
        retrieval.httpx,
        "AsyncClient",
        lambda **kwargs: _FakeHttpClient(_FakeHttpResponse(500, "{}")),
    )
    with pytest.raises(SearchError) as excinfo:
        asyncio.run(client.search("query"))
    assert excinfo.value.code == "unavailable"

    monkeypatch.setattr(
        retrieval.httpx,
        "AsyncClient",
        lambda **kwargs: _FakeHttpClient(_FakeHttpResponse(200, "not json")),
    )
    with pytest.raises(SearchError) as excinfo:
        asyncio.run(client.search("query"))
    assert excinfo.value.code == "unavailable"


# -------------------------------------------------------- RetrievalService


def test_service_weather_named_city_is_deterministic_and_grounded(monkeypatch):
    settings = make_settings()
    fake = WeatherHTTP({GEOCODING_URL: CITY_GEO_JSON, OPEN_METEO_URL: OPEN_METEO_JSON})
    monkeypatch.setattr(weather.WeatherStore, "_get_text", fake)
    service = RetrievalService(
        settings,
        weather_store=weather.WeatherStore(settings),
        search_client=StubSearchClient([], fail=True),
    )

    result = asyncio.run(service.run("北京今天天气怎么样", address="127.0.0.1"))
    assert result.kind == "weather"
    assert result.status == "ok"
    assert result.answer == BEIJING_ANSWER
    assert result.query == "北京今天天气怎么样"
    assert result.sources[0].title == "Open-Meteo"
    assert result.sources[0].url == "https://open-meteo.com/"
    assert "2026-11-16 多云 13~21℃ 降水10%" in result.facts[0]
    assert fake.calls[0][0].startswith(GEOCODING_URL)
    assert fake.calls[0][1]["name"] == "北京"
    assert not any("ip.sb" in call[0] or "ipinfo" in call[0] or "ip-api" in call[0] for call in fake.calls)


def test_service_weather_ip_fallback_and_explicit_city(monkeypatch):
    settings = make_settings()
    fake = WeatherHTTP(
        {
            IP_GEO_PREFIX: IP_GEO_JSON,
            GEOCODING_URL: CITY_GEO_JSON,
            OPEN_METEO_URL: OPEN_METEO_JSON,
        }
    )
    monkeypatch.setattr(weather.WeatherStore, "_get_text", fake)
    service = RetrievalService(
        settings,
        weather_store=weather.WeatherStore(settings),
        search_client=StubSearchClient([], fail=True),
    )

    result = asyncio.run(service.run("明天会下雨吗", address="223.5.5.5"))
    assert result.answer == CHANGZHOU_TOMORROW_ANSWER
    assert fake.calls[0][0].startswith(IP_GEO_PREFIX)

    result = asyncio.run(service.run("今天天气怎么样", address="223.5.5.5", city="北京"))
    assert result.answer == BEIJING_ANSWER
    assert fake.calls[-2][0].startswith(GEOCODING_URL)


def test_service_weather_city_not_found_and_unavailable(monkeypatch):
    settings = make_settings()
    fake = WeatherHTTP({GEOCODING_URL: {"results": []}})
    monkeypatch.setattr(weather.WeatherStore, "_get_text", fake)
    service = RetrievalService(settings, weather_store=weather.WeatherStore(settings))

    result = asyncio.run(service.run("火星今天天气怎么样", city="火星"))
    assert result.kind == "weather"
    assert result.status == "city_not_found"
    assert result.answer == "找不到城市「火星」的天气信息。"

    for outcome in (weather.WeatherError("upstream_unavailable"), RuntimeError("boom")):
        store = StubWeatherStore(outcome)
        service = RetrievalService(settings, weather_store=store, search_client=StubSearchClient([]))
        result = asyncio.run(service.run("今天天气怎么样", address="223.5.5.5"))
        assert result.kind == "weather"
        assert result.status == "unavailable"
        assert result.answer == "暂时无法获取天气信息，请稍后再试。"


def test_service_search_success_builds_grounded_prompt_from_sources():
    settings = make_settings()
    stub = StubSearchClient(
        [
            SearchSource("新闻标题", "https://news.example/a", "今日内容"),
            SearchSource("第二条", "https://news.example/b", "更多内容"),
        ]
    )
    service = RetrievalService(
        settings, weather_store=StubWeatherStore(fail=True), search_client=stub
    )

    result = asyncio.run(service.run("帮我搜索一下今天的新闻"))
    assert stub.queries == ["今天的新闻"]
    assert result.kind == "search"
    assert result.status == "ok"
    assert result.answer is None
    assert result.query == "今天的新闻"
    assert result.sources == tuple(stub.outcome)
    assert result.facts == (
        "[1] 新闻标题\nURL: https://news.example/a\n摘要: 今日内容",
        "[2] 第二条\nURL: https://news.example/b\n摘要: 更多内容",
    )
    prompt = service.grounded_system_prompt(result)
    assert settings.llm_system_prompt in prompt
    assert "检索资料：" in prompt
    assert "新闻标题" in prompt and "https://news.example/a" in prompt
    assert "今日内容" in prompt
    assert "不要编造" in prompt
    assert "来源：" in prompt


@pytest.mark.parametrize(
    "error,status,answer",
    [
        (SearchError("missing_config", 503), "missing_config", "当前未配置网页搜索服务，无法查询实时信息。"),
        (SearchError("no_results", 404), "no_results", "没有搜索到相关的实时结果。"),
        (SearchError("unavailable", 502), "unavailable", "暂时无法获取实时搜索结果，请稍后再试。"),
        (RuntimeError("boom"), "unavailable", "暂时无法获取实时搜索结果，请稍后再试。"),
    ],
)
def test_service_search_failures_are_honest(error, status, answer):
    settings = make_settings()
    stub = StubSearchClient(error)
    service = RetrievalService(
        settings, weather_store=StubWeatherStore(fail=True), search_client=stub
    )
    result = asyncio.run(service.run("搜索一下今天的新闻"))
    assert result.kind == "search"
    assert result.status == status
    assert result.answer == answer
    assert stub.queries == ["今天的新闻"]


def test_service_non_retrieval_skips_both_providers():
    service = RetrievalService(
        make_settings(),
        weather_store=StubWeatherStore(fail=True),
        search_client=StubSearchClient([], fail=True),
    )
    result = asyncio.run(service.run("你好"))
    assert result.kind == "none"
    assert result.status == "skipped"
    assert result.answer is None
    assert result.query == "你好"


# ------------------------------------------------------------- /api/v1/chat


class CapturingProvider:
    def __init__(self, text: str = "来自模型的回答"):
        self.text = text
        self.calls: list[dict] = []

    async def stream(self, prompt, history, max_tokens, on_delta, system=None):
        self.calls.append(
            {
                "prompt": prompt,
                "history": history,
                "max_tokens": max_tokens,
                "system": system,
            }
        )
        await on_delta(self.text)
        return self.text, LlmUsage(input_tokens=3, output_tokens=4)

    async def close(self):
        return None


def _boom_provider(settings):
    raise AssertionError("LLM must not be consulted for retrieval answers")


def _clear_search_env(monkeypatch):
    for key in (
        "WEB_SEARCH_PROVIDER",
        "SEARCH_PROVIDER",
        "WEB_SEARCH_API_KEY",
        "SEARCH_API_KEY",
        "TAVILY_API_KEY",
        "BRAVE_SEARCH_API_KEY",
        "WEB_SEARCH_BASE_URL",
        "SEARCH_BASE_URL",
    ):
        monkeypatch.delenv(key, raising=False)


def test_chat_weather_answer_is_deterministic_and_streams_without_llm(monkeypatch):
    fake = WeatherHTTP({GEOCODING_URL: CITY_GEO_JSON, OPEN_METEO_URL: OPEN_METEO_JSON})
    monkeypatch.setattr(weather.WeatherStore, "_get_text", fake)
    monkeypatch.setattr("relay.main.make_llm_provider", _boom_provider)
    _clear_search_env(monkeypatch)
    reload_settings()

    with TestClient(app) as client:
        r = client.post(
            "/api/v1/chat",
            json={"text": "北京今天天气怎么样", "stream": False},
            headers=ADMIN,
        )
        assert r.status_code == 200
        body = r.json()
        assert body["text"] == BEIJING_ANSWER
        assert body["usage"] == {"inputTokens": 0, "outputTokens": 0}

        with client.stream(
            "POST",
            "/api/v1/chat",
            json={"text": "北京明天会下雨吗", "stream": True},
            headers=ADMIN,
        ) as sr:
            assert sr.status_code == 200
            lines = [line for line in sr.iter_lines() if line.startswith("data: ")]
        events = [json.loads(line[6:]) for line in lines]
        assert [e["type"] for e in events] == ["llm.start", "llm.delta", "session.done"]
        assert events[1]["text"] == "北京明天阴，气温 12～20℃，降水概率 20%。数据来源：Open-Meteo。"


def test_chat_web_search_missing_config_returns_honest_answer(monkeypatch):
    _clear_search_env(monkeypatch)
    reload_settings()
    monkeypatch.setattr("relay.main.make_llm_provider", _boom_provider)
    try:
        with TestClient(app) as client:
            ready = client.get("/readyz").json()
            assert ready["search"] == "missing_config"
            r = client.post(
                "/api/v1/chat",
                json={"text": "帮我搜索一下今天的新闻", "stream": False},
                headers=ADMIN,
            )
            assert r.status_code == 200
            body = r.json()
            assert body["text"] == "当前未配置网页搜索服务，无法查询实时信息。"
            assert body["usage"] == {"inputTokens": 0, "outputTokens": 0}
    finally:
        _clear_search_env(monkeypatch)
        reload_settings()


def test_chat_web_search_success_grounds_model_on_retrieved_sources(monkeypatch):
    monkeypatch.setenv("WEB_SEARCH_PROVIDER", "tavily")
    monkeypatch.setenv("WEB_SEARCH_API_KEY", "test-search-key")
    monkeypatch.setenv("WEB_SEARCH_BASE_URL", "")
    reload_settings()
    provider = CapturingProvider("根据检索结果回答。")

    async def fake_search(self, query):
        assert query == "今天的新闻"
        return [SearchSource("新闻标题", "https://news.example/a", "今日内容")]

    monkeypatch.setattr(WebSearchClient, "search", fake_search)
    monkeypatch.setattr("relay.main.make_llm_provider", lambda settings: provider)
    try:
        with TestClient(app) as client:
            ready = client.get("/readyz").json()
            assert ready["search"] == "configured"
            assert "test-search-key" not in json.dumps(ready)
            r = client.post(
                "/api/v1/chat",
                json={"text": "帮我搜索一下今天的新闻", "stream": False},
                headers=ADMIN,
            )
            assert r.status_code == 200
            assert r.json()["text"] == "根据检索结果回答。"
            assert len(provider.calls) == 1
            system = provider.calls[0]["system"]
            assert system is not None
            assert "检索资料：" in system
            assert "新闻标题" in system
            assert "https://news.example/a" in system
            assert "今日内容" in system
    finally:
        for key in ("WEB_SEARCH_PROVIDER", "WEB_SEARCH_API_KEY", "WEB_SEARCH_BASE_URL"):
            monkeypatch.delenv(key, raising=False)
        reload_settings()


def test_chat_web_search_failure_is_honest_without_llm(monkeypatch):
    monkeypatch.setenv("WEB_SEARCH_PROVIDER", "tavily")
    monkeypatch.setenv("WEB_SEARCH_API_KEY", "test-search-key")
    monkeypatch.setenv("WEB_SEARCH_BASE_URL", "")
    reload_settings()

    async def failing_search(self, query):
        raise SearchError("unavailable", 502)

    monkeypatch.setattr(WebSearchClient, "search", failing_search)
    monkeypatch.setattr("relay.main.make_llm_provider", _boom_provider)
    try:
        with TestClient(app) as client:
            r = client.post(
                "/api/v1/chat",
                json={"text": "帮我搜索一下今天的新闻", "stream": False},
                headers=ADMIN,
            )
            assert r.status_code == 200
            assert r.json()["text"] == "暂时无法获取实时搜索结果，请稍后再试。"
            assert r.json()["usage"] == {"inputTokens": 0, "outputTokens": 0}
    finally:
        for key in ("WEB_SEARCH_PROVIDER", "WEB_SEARCH_API_KEY", "WEB_SEARCH_BASE_URL"):
            monkeypatch.delenv(key, raising=False)
        reload_settings()


# ---------------------------------------------------------- VoiceSession


def make_start(mode: str = "relay") -> SessionStart:
    return SessionStart.model_validate(
        {
            "type": "session.start",
            "requestId": "req-retrieval",
            "deviceId": "debug-client",
            "audio": {"sampleRate": 16000, "channels": 1, "format": "pcm_s16le", "frameMs": 40},
            "mode": mode,
        }
    )


def frame(ms: int = 40) -> bytes:
    return b"\x01\x02" * (16 * ms)


class VoiceHarness:
    def __init__(
        self,
        *,
        asr_text: str,
        service: RetrievalService | None = None,
        mode: str = "relay",
        client_address: str = "",
    ):
        self.settings = make_settings(
            ASR_PROVIDER="mock",
            LLM_PROVIDER="mock",
            MOCK_ASR_TEXT=asr_text,
            MOCK_ASR_PARTIAL_INTERVAL_MS="50",
            MOCK_ASR_FINAL_DELAY_MS="10",
            MOCK_LLM_DELTA_INTERVAL_MS="1",
        )
        self.frames: list[dict] = []
        self.service = service
        self.mode = mode
        self.client_address = client_address

    def send(self, raw: str) -> None:
        self.frames.append(json.loads(raw))

    async def run(self) -> VoiceSession:
        async def command_handler(device_id: str, text: str):
            return None

        session = VoiceSession(
            self.settings,
            self.send,
            make_start(self.mode),
            None,
            command_handler=command_handler,
            retrieval=self.service,
            client_address=self.client_address,
        )
        await session.handle_session_start()
        await session.handle_audio_start(
            AudioStart(requestId="req-retrieval", sessionId=session.session_id)
        )
        for _ in range(25):
            await session.handle_binary(frame(40))
        await session.handle_audio_end(
            AudioEnd(requestId="req-retrieval", sessionId=session.session_id)
        )
        if session._llm_task is not None:
            await session._llm_task
        return session

    def types(self) -> list[str]:
        return [item["type"] for item in self.frames]


@pytest.mark.asyncio
async def test_voice_weather_reply_is_deterministic_without_provider(monkeypatch):
    fake = WeatherHTTP({GEOCODING_URL: CITY_GEO_JSON, OPEN_METEO_URL: OPEN_METEO_JSON})
    monkeypatch.setattr(weather.WeatherStore, "_get_text", fake)
    monkeypatch.setattr("relay.session.make_llm_provider", _boom_provider)
    settings = make_settings()
    service = RetrievalService(
        settings,
        weather_store=weather.WeatherStore(settings),
        search_client=StubSearchClient([], fail=True),
    )
    harness = VoiceHarness(asr_text="北京今天天气怎么样", service=service)
    session = await harness.run()

    assert session.state == SessionState.DONE
    types = harness.types()
    assert "asr.final" in types
    assert "llm.start" in types
    assert "llm.delta" in types
    assert "llm.final" in types
    assert types[-1] == "session.done"
    delta = next(item for item in harness.frames if item["type"] == "llm.delta")
    final = next(item for item in harness.frames if item["type"] == "llm.final")
    assert delta["text"] == BEIJING_ANSWER
    assert final["text"] == BEIJING_ANSWER
    assert session._history == [
        {"role": "user", "content": "北京今天天气怎么样"},
        {"role": "assistant", "content": BEIJING_ANSWER},
    ]


@pytest.mark.asyncio
async def test_voice_search_missing_config_returns_honest_answer(monkeypatch):
    monkeypatch.setattr("relay.session.make_llm_provider", _boom_provider)
    settings = make_settings()
    service = RetrievalService(
        settings,
        weather_store=StubWeatherStore(fail=True),
        search_client=WebSearchClient(settings),
    )
    harness = VoiceHarness(asr_text="帮我搜索一下今天的新闻", service=service)
    session = await harness.run()

    assert session.state == SessionState.DONE
    final = next(item for item in harness.frames if item["type"] == "llm.final")
    assert final["text"] == "当前未配置网页搜索服务，无法查询实时信息。"
    assert harness.types()[-1] == "session.done"


@pytest.mark.asyncio
async def test_voice_search_success_passes_grounded_system_prompt(monkeypatch):
    async def fake_search(self, query):
        assert query == "今天的新闻"
        return [SearchSource("新闻标题", "https://news.example/a", "今日内容")]

    monkeypatch.setattr(WebSearchClient, "search", fake_search)
    provider = CapturingProvider("根据实时资料回答。")
    monkeypatch.setattr("relay.session.make_llm_provider", lambda settings: provider)
    settings = make_settings(WEB_SEARCH_PROVIDER="tavily", WEB_SEARCH_API_KEY="test-key")
    service = RetrievalService(
        settings,
        weather_store=StubWeatherStore(fail=True),
        search_client=WebSearchClient(settings),
    )
    harness = VoiceHarness(asr_text="帮我搜索一下今天的新闻", service=service)
    session = await harness.run()

    assert session.state == SessionState.DONE
    assert len(provider.calls) == 1
    system = provider.calls[0]["system"]
    assert system is not None
    assert "检索资料：" in system
    assert "https://news.example/a" in system
    assert "今日内容" in system
    final = next(item for item in harness.frames if item["type"] == "llm.final")
    assert final["text"] == "根据实时资料回答。"


@pytest.mark.asyncio
async def test_voice_ordinary_chat_keeps_default_system_prompt(monkeypatch):
    provider = CapturingProvider("普通回答")
    monkeypatch.setattr("relay.session.make_llm_provider", lambda settings: provider)
    settings = make_settings()
    service = RetrievalService(
        settings,
        weather_store=StubWeatherStore(fail=True),
        search_client=StubSearchClient([], fail=True),
    )
    harness = VoiceHarness(asr_text="你好", service=service)
    session = await harness.run()

    assert session.state == SessionState.DONE
    assert len(provider.calls) == 1
    assert provider.calls[0]["system"] is None


@pytest.mark.asyncio
async def test_voice_meeting_mode_skips_live_retrieval(monkeypatch):
    provider = CapturingProvider("会议纪要")
    monkeypatch.setattr("relay.session.make_llm_provider", lambda settings: provider)
    settings = make_settings()
    service = RetrievalService(
        settings,
        weather_store=StubWeatherStore(fail=True),
        search_client=StubSearchClient([], fail=True),
    )
    transcript = "今天天气怎么样我们下午要不要出去走走顺便买点水果回来"
    harness = VoiceHarness(asr_text=transcript, service=service, mode="meeting")
    session = await harness.run()

    assert session.state == SessionState.DONE
    assert len(provider.calls) == 1
    assert provider.calls[0]["system"] == MEETING_SYSTEM_PROMPT
