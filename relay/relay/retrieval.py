"""Server-side live retrieval for weather and web-search questions.

The LLM is never trusted to invent current facts. Weather questions are
answered deterministically from Open-Meteo; web-search questions are answered
only after a configured search provider returns results, which are injected
into the model's system prompt as grounded facts and sources. When a provider
is not configured or unreachable the caller receives an explicit failure
message instead of an ungrounded model answer.
"""

from __future__ import annotations

import logging
import re
from dataclasses import dataclass, field

import httpx

from . import weather
from .config import Settings

log = logging.getLogger("relay.retrieval")

# Explicit search requests and time-sensitive factual questions. Ordinary
# chat, book discussion and reading questions stay on the normal LLM path.
_SEARCH_VERB_RE = re.compile(
    r"(?:搜索一下|搜一下|搜一搜|搜搜|搜索|百度一下|谷歌一下|google一下|上网查|网上查|查一下|查一查|查查|"
    r"帮我查|帮我搜|搜索查询|search)",
    re.IGNORECASE,
)
_SEARCH_NEWS_RE = re.compile(
    r"(?:新闻|最新消息|最新进展|最新动态|热搜|头条|实时|发布会|赛程|比分|赛果|放假安排|限行|"
    r"航班|列车|票房|新上映|上映时间|最新款|最新版本|最新价格|实时行情|实时汇率|今日油价|"
    r"今天油价|今日金价|今天金价|今天股市|今日股市)",
    re.IGNORECASE,
)
_TIME_CUE_RE = re.compile(
    r"(?:今天|今日|现在|目前|当前|最新|最近|实时|本周|今年|昨晚|明天|昨日|202[0-9]年)",
    re.IGNORECASE,
)
_CURRENT_FACT_RE = re.compile(
    r"(?:价格|多少钱|汇率|股价|油价|金价|比分|天气|成绩|排名|市值|总统|首相|主席|市长|"
    r"新闻|消息|发生|去世|出生|上映|发布|销量|政策|规定|限行|疫情|地震|台风)",
    re.IGNORECASE,
)

_SEARCH_CLEAN_PREFIXES = (
    "麻烦你", "麻烦", "请帮我", "请", "帮我", "帮忙", "给我", "你能", "你可以", "能不能",
    "搜索一下", "搜索", "搜一下", "搜一搜", "搜搜", "百度一下", "谷歌一下", "上网查一下", "上网查",
    "网上查一下", "网上查", "查一下", "查一查", "查查", "查询一下", "查询",
)


class SearchError(Exception):
    def __init__(self, code: str, status: int = 502):
        super().__init__(code)
        self.code, self.status = code, status


@dataclass(frozen=True)
class SearchSource:
    title: str
    url: str
    snippet: str = ""


@dataclass(frozen=True)
class RetrievalResult:
    kind: str  # "weather" | "search" | "none"
    status: str  # "ok" | "skipped" | "missing_config" | "unavailable" | "city_not_found" | "no_results"
    answer: str | None = None
    query: str = ""
    facts: tuple[str, ...] = ()
    sources: tuple[SearchSource, ...] = field(default_factory=tuple)
    payload: dict | None = None


def is_weather_query(text: str) -> bool:
    return isinstance(text, str) and weather._WEATHER_KEYWORD_RE.search(text) is not None


def is_web_search_query(text: str) -> bool:
    if not isinstance(text, str):
        return False
    raw = text.strip()
    if not raw or len(raw) > 400:
        return False
    if is_weather_query(raw):
        return False
    if _SEARCH_VERB_RE.search(raw) or _SEARCH_NEWS_RE.search(raw):
        return True
    return bool(_TIME_CUE_RE.search(raw) and _CURRENT_FACT_RE.search(raw))


def detect_intent(text: str) -> str | None:
    if is_weather_query(text):
        return "weather"
    if is_web_search_query(text):
        return "search"
    return None


def clean_search_query(text: str) -> str:
    value = text.strip()
    changed = True
    while changed:
        changed = False
        for prefix in _SEARCH_CLEAN_PREFIXES:
            if value.startswith(prefix) and len(value) > len(prefix):
                value = value[len(prefix):].lstrip(" ，,：:，、")
                changed = True
                break
    value = value.strip(" \t\r\n，,。？?！!：:；;")
    return value[:200] if value else text.strip()[:200]


def _normalize_snippet(text: object, limit: int = 600) -> str:
    value = re.sub(r"\s+", " ", str(text or "")).strip()
    if len(value) > limit:
        value = value[: limit - 1].rstrip() + "…"
    return value


def _safe_title(text: object, fallback: str = "搜索结果") -> str:
    value = re.sub(r"\s+", " ", str(text or "")).strip()
    return value[:160] if value else fallback


class WebSearchClient:
    """Minimal multi-provider web search adapter (Tavily/Brave/SerpAPI/SearXNG/Bing).

    Configuration is deliberately explicit; there is no fake fallback in
    production. Missing configuration raises ``SearchError("missing_config")``
    so the chat layer can answer honestly instead of letting the LLM guess.
    """

    def __init__(self, settings: Settings):
        self.settings = settings

    @property
    def provider(self) -> str:
        return (self.settings.web_search_provider or "").strip().lower()

    def status(self) -> str:
        provider = self.provider
        if provider in ("", "none", "disabled", "off"):
            return "missing_config"
        if provider in ("tavily", "brave", "serpapi", "serp"):
            return "configured" if self.settings.web_search_api_key.strip() else "missing_config"
        if provider in ("searxng", "searx"):
            return "configured" if self.settings.web_search_base_url.strip() else "missing_config"
        if provider == "custom":
            return "configured" if self.settings.web_search_base_url.strip() else "missing_config"
        if provider == "bing":
            return "configured"
        return "missing_config"

    @property
    def configured(self) -> bool:
        return self.status() == "configured"

    async def _request(
        self,
        method: str,
        url: str,
        *,
        params: dict | None = None,
        headers: dict[str, str] | None = None,
        json_body: dict | None = None,
        timeout: float | None = None,
    ) -> str:
        try:
            async with httpx.AsyncClient(
                timeout=timeout or self.settings.web_search_timeout_s,
                follow_redirects=False,
                trust_env=False,
            ) as client:
                response = await client.request(method, url, params=params, headers=headers, json=json_body)
        except httpx.HTTPError as exc:
            raise SearchError("unavailable", 502) from exc
        if response.status_code != 200:
            raise SearchError("unavailable", 502)
        return response.text

    async def _get_text(self, url: str, params: dict | None = None, timeout: float | None = None) -> str:
        return await self._request("GET", url, params=params, timeout=timeout)

    async def _get_json(
        self,
        method: str,
        url: str,
        *,
        params: dict | None = None,
        headers: dict[str, str] | None = None,
        json_body: dict | None = None,
    ) -> dict:
        import orjson

        text = await self._request(method, url, params=params, headers=headers, json_body=json_body)
        try:
            payload = orjson.loads(text.encode())
        except orjson.JSONDecodeError as exc:
            raise SearchError("unavailable", 502) from exc
        if not isinstance(payload, dict):
            raise SearchError("unavailable", 502)
        return payload

    def _base_or_default(self, default: str, suffix: str = "") -> str:
        base = self.settings.web_search_base_url.strip().rstrip("/")
        if not base:
            return default
        if suffix and not base.endswith(suffix):
            return base + suffix
        return base

    async def _search(self, query: str) -> list[SearchSource]:
        provider = self.provider
        limit = self.settings.web_search_max_results
        api_key = self.settings.web_search_api_key.strip()
        if provider in ("tavily",):
            if not api_key:
                raise SearchError("missing_config", 503)
            url = self._base_or_default("https://api.tavily.com/search", "/search")
            payload = await self._get_json(
                "POST",
                url,
                headers={"Authorization": f"Bearer {api_key}", "Content-Type": "application/json"},
                json_body={
                    "api_key": api_key,
                    "query": query,
                    "max_results": limit,
                    "search_depth": "basic",
                    "include_answer": False,
                },
            )
            raw = payload.get("results") if isinstance(payload.get("results"), list) else []
            return [
                SearchSource(
                    _safe_title(item.get("title"), "网页结果"),
                    str(item.get("url") or "").strip(),
                    _normalize_snippet(item.get("content") or item.get("snippet")),
                )
                for item in raw[:limit]
                if isinstance(item, dict) and str(item.get("url") or "").startswith(("http://", "https://"))
            ]
        if provider == "brave":
            if not api_key:
                raise SearchError("missing_config", 503)
            url = self._base_or_default("https://api.search.brave.com/res/v1/web/search", "/search")
            payload = await self._get_json(
                "GET",
                url,
                params={"q": query, "count": limit},
                headers={"X-Subscription-Token": api_key, "Accept": "application/json"},
            )
            web = payload.get("web") if isinstance(payload.get("web"), dict) else {}
            raw = web.get("results") if isinstance(web.get("results"), list) else []
            return [
                SearchSource(
                    _safe_title(item.get("title"), "网页结果"),
                    str(item.get("url") or "").strip(),
                    _normalize_snippet(item.get("description") or item.get("snippet")),
                )
                for item in raw[:limit]
                if isinstance(item, dict) and str(item.get("url") or "").startswith(("http://", "https://"))
            ]
        if provider in ("serpapi", "serp"):
            if not api_key:
                raise SearchError("missing_config", 503)
            url = self._base_or_default("https://serpapi.com/search.json")
            payload = await self._get_json(
                "GET",
                url,
                params={"q": query, "api_key": api_key, "num": limit, "engine": "google", "hl": "zh-cn"},
            )
            raw = payload.get("organic_results") if isinstance(payload.get("organic_results"), list) else []
            return [
                SearchSource(
                    _safe_title(item.get("title"), "网页结果"),
                    str(item.get("link") or item.get("url") or "").strip(),
                    _normalize_snippet(item.get("snippet") or item.get("content")),
                )
                for item in raw[:limit]
                if isinstance(item, dict)
                and str(item.get("link") or item.get("url") or "").startswith(("http://", "https://"))
            ]
        if provider in ("searxng", "searx"):
            base = self.settings.web_search_base_url.strip().rstrip("/")
            if not base:
                raise SearchError("missing_config", 503)
            url = base if base.endswith("/search") else base + "/search"
            payload = await self._get_json(
                "GET",
                url,
                params={"q": query, "format": "json", "language": "zh-CN", "safesearch": 1},
            )
            raw = payload.get("results") if isinstance(payload.get("results"), list) else []
            return [
                SearchSource(
                    _safe_title(item.get("title"), "网页结果"),
                    str(item.get("url") or "").strip(),
                    _normalize_snippet(item.get("content") or item.get("snippet")),
                )
                for item in raw[:limit]
                if isinstance(item, dict) and str(item.get("url") or "").startswith(("http://", "https://"))
            ]
        if provider == "bing":
            import xml.etree.ElementTree as ET

            url = self._base_or_default("https://cn.bing.com/search")
            text = await self._request(
                "GET",
                url,
                params={"q": query, "format": "rss", "mkt": "zh-CN"},
                headers={
                    "User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64)",
                    "Accept": "application/rss+xml, application/xml;q=0.9, */*;q=0.8",
                },
            )
            try:
                root = ET.fromstring(text)
            except ET.ParseError as exc:
                raise SearchError("unavailable", 502) from exc
            raw = root.findall("./channel/item")
            sources: list[SearchSource] = []
            for item in raw:
                link = str(item.findtext("link") or "").strip()
                if not link.startswith(("http://", "https://")):
                    continue
                sources.append(
                    SearchSource(
                        _safe_title(item.findtext("title"), "网页结果"),
                        link,
                        _normalize_snippet(item.findtext("description")),
                    )
                )
                if len(sources) >= limit:
                    break
            return sources
        if provider == "custom":
            url = self.settings.web_search_base_url.strip()
            if not url:
                raise SearchError("missing_config", 503)
            headers = {"Content-Type": "application/json"}
            if api_key:
                headers["Authorization"] = f"Bearer {api_key}"
            payload = await self._get_json(
                "POST",
                url,
                headers=headers,
                json_body={"query": query, "max_results": limit},
            )
            raw = payload.get("results") if isinstance(payload.get("results"), list) else payload.get("items")
            if not isinstance(raw, list):
                raw = []
            return [
                SearchSource(
                    _safe_title(item.get("title"), "网页结果"),
                    str(item.get("url") or item.get("link") or "").strip(),
                    _normalize_snippet(item.get("content") or item.get("snippet") or item.get("description")),
                )
                for item in raw[:limit]
                if isinstance(item, dict)
                and str(item.get("url") or item.get("link") or "").startswith(("http://", "https://"))
            ]
        raise SearchError("missing_config", 503)

    async def search(self, query: str) -> list[SearchSource]:
        text = (query or "").strip()
        if not text:
            raise SearchError("no_results", 404)
        if not self.configured:
            raise SearchError("missing_config", 503)
        results = await self._search(text)
        if not results:
            raise SearchError("no_results", 404)
        log.info("web search ok", extra={"provider": self.provider, "results": len(results)})
        return results


class RetrievalService:
    """Coordinates weather and web search for chat and voice sessions."""

    def __init__(
        self,
        settings: Settings,
        *,
        weather_store: weather.WeatherStore | None = None,
        search_client: WebSearchClient | None = None,
    ):
        self.settings = settings
        self.weather = weather_store or weather.WeatherStore(settings)
        self.search_client = search_client or WebSearchClient(settings)

    async def run(self, query: str, *, address: str = "", city: str | None = None) -> RetrievalResult:
        intent = detect_intent(query)
        if intent == "weather":
            return await self._run_weather(query, address=address, city=city)
        if intent == "search":
            return await self._run_search(query)
        return RetrievalResult("none", "skipped", query=query)

    async def _run_weather(self, query: str, *, address: str, city: str | None) -> RetrievalResult:
        named_city = (city or "").strip() or weather.extract_city(query)
        try:
            if named_city:
                payload = await self.weather.get_city(named_city, self.settings.weather_days)
            else:
                payload = await self.weather.get(address, self.settings.weather_days)
        except weather.WeatherError as exc:
            log.warning("weather retrieval failed", extra={"code": exc.code, "city": named_city or ""})
            if exc.code == "city_not_found":
                answer = f"找不到城市「{named_city}」的天气信息。" if named_city else "找不到该城市的天气信息。"
                return RetrievalResult("weather", "city_not_found", answer=answer, query=query)
            return RetrievalResult(
                "weather",
                "unavailable",
                answer="暂时无法获取天气信息，请稍后再试。",
                query=query,
            )
        except Exception:
            log.exception("weather retrieval crashed")
            return RetrievalResult(
                "weather",
                "unavailable",
                answer="暂时无法获取天气信息，请稍后再试。",
                query=query,
            )
        answer = weather.format_weather_answer(payload, query)
        facts = tuple(
            f"{day.get('d', '')} {weather.WEATHER_LABELS[int(day.get('w', 2))] if str(day.get('w', 2)).isdigit() and int(day.get('w', 2)) < len(weather.WEATHER_LABELS) else '阴'} "
            f"{day.get('lo', '')}~{day.get('hi', '')}℃ 降水{day.get('rain', 0)}%"
            for day in (payload.get("days") or [])
            if isinstance(day, dict)
        )
        return RetrievalResult(
            "weather",
            "ok",
            answer=answer,
            query=query,
            facts=facts,
            sources=(SearchSource("Open-Meteo", "https://open-meteo.com/", "实时天气预报数据"),),
            payload=payload,
        )

    async def _run_search(self, query: str) -> RetrievalResult:
        cleaned = clean_search_query(query)
        try:
            results = await self.search_client.search(cleaned)
        except SearchError as exc:
            log.warning("web search failed", extra={"code": exc.code})
            if exc.code == "missing_config":
                return RetrievalResult(
                    "search",
                    "missing_config",
                    answer="当前未配置网页搜索服务，无法查询实时信息。",
                    query=cleaned,
                )
            if exc.code == "no_results":
                return RetrievalResult(
                    "search",
                    "no_results",
                    answer="没有搜索到相关的实时结果。",
                    query=cleaned,
                )
            return RetrievalResult(
                "search",
                "unavailable",
                answer="暂时无法获取实时搜索结果，请稍后再试。",
                query=cleaned,
            )
        except Exception:
            log.exception("web search crashed")
            return RetrievalResult(
                "search",
                "unavailable",
                answer="暂时无法获取实时搜索结果，请稍后再试。",
                query=cleaned,
            )
        facts = tuple(
            f"[{index}] {item.title}\nURL: {item.url}\n摘要: {item.snippet}"
            for index, item in enumerate(results, 1)
        )
        return RetrievalResult(
            "search",
            "ok",
            query=cleaned,
            facts=facts,
            sources=tuple(results),
        )

    def grounded_system_prompt(self, result: RetrievalResult) -> str:
        lines = [
            self.settings.llm_system_prompt,
            "下面是从实时网络检索得到的资料。请仅依据这些资料回答用户问题，不要编造资料中没有的事实、数字或日期。",
            "如果资料不足以回答，请明确说明目前没有找到可靠信息。回答末尾用「来源：」列出引用资料。",
            "",
            "检索资料：",
            *result.facts,
        ]
        return "\n".join(lines)
