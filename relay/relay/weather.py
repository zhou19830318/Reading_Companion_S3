"""IP-located five-day forecast for the reader's calendar page.

The device never talks to a weather provider and has no city setting: it asks
the relay, and the relay decides where "here" is from the caller's public
address. That keeps the relay the single backend (SCOPE.md) and means a device
that moves between networks gets the right weather without any configuration.

Location resolution, in order (see resolve_client_ip + WeatherStore.get):

1. The caller's public address, as seen by the relay. uvicorn runs without
   ``--proxy-headers``, so behind the shipped nginx site ``request.client.host``
   is nginx itself and X-Forwarded-For / X-Real-IP carry the caller. A direct
   caller has no forwarding header and its socket peer is used.
2. When the caller's address is private/loopback (relay and device on the same
   LAN) the relay's own egress address is used: on that topology "where the
   device is" and "where the relay is" are the same place.
3. WEATHER_LAT/WEATHER_LON, when set, skip all of the above.

Geocoding tries ip.sb, then ipinfo, then ip-api. The order is a reachability
fact, not a preference: the relay runs in mainland China, where ip-api.com does
not answer at all and api.ipify.org returns nothing, while ip.sb and ipinfo.io
both do. Providers disagree about smaller Chinese cities often enough that one
is not enough, and the relay has nothing else to correct them with — the
returned name is used verbatim, and the card shows a city, never a district.
"""

from __future__ import annotations

import ipaddress
import logging
import re
import time
from collections import OrderedDict
from dataclasses import dataclass

import httpx

from .config import Settings

log = logging.getLogger("relay.weather")

IPSB_GEO_URL = "https://api.ip.sb/geoip/{ip}"
IPSB_IP_URL = "https://api.ip.sb/ip"
IPINFO_URL = "https://ipinfo.io/{ip}/json"
IPINFO_SELF_URL = "https://ipinfo.io/json"
IPAPI_URL = "http://ip-api.com/json/{ip}"
IPAPI_FIELDS = "status,message,city,regionName,lat,lon"
OPEN_METEO_URL = "https://api.open-meteo.com/v1/forecast"
OPEN_METEO_GEOCODING_URL = "https://geocoding-api.open-meteo.com/v1/search"

# Same labels as the firmware's weather card (STR_WX_*).
WEATHER_LABELS = ("晴", "多云", "阴", "雾", "小雨", "大雨", "雪", "雷")

# One geocode per source address per day: a device reconnecting all evening
# must not spend the provider's rate limit, and addresses rarely move.
GEO_TTL_S = 86400.0
MAX_GEO_KEYS = 64
MAX_CACHE_KEYS = 64

# open-meteo weather codes collapsed to the eight categories the firmware can
# name. Anything unrecognised is reported as "cloudy" rather than dropped: a
# forecast line with a temperature and no condition reads better than a gap.
WEATHER_CATEGORIES = 8
_WMO_TO_CATEGORY = {
    0: 0, 1: 0,                                   # clear
    2: 1,                                         # partly cloudy
    3: 2,                                         # overcast
    45: 3, 48: 3,                                 # fog
    51: 4, 53: 4, 55: 4, 56: 4, 57: 4,            # drizzle
    61: 4, 63: 5, 65: 5, 66: 5, 67: 5,            # rain
    80: 4, 81: 5, 82: 5,                          # showers
    71: 6, 73: 6, 75: 6, 77: 6, 85: 6, 86: 6,     # snow
    95: 7, 96: 7, 99: 7,                          # thunder
}
UNKNOWN_CATEGORY = 2


class WeatherError(Exception):
    def __init__(self, code: str, status: int = 502):
        super().__init__(code)
        self.code, self.status = code, status


@dataclass(frozen=True)
class Place:
    city: str
    lat: float
    lon: float


_WEATHER_KEYWORD_RE = re.compile(
    r"天气|气温|温度|下雨|下雪|降雨|降雪|晴天|阴天|刮风|风力|空气质量|预报|多少度|穿什么|带伞|"
    r"weather|temperature|forecast",
    re.IGNORECASE,
)
_TIME_WORDS = (
    "大后天", "未来三天", "未来几天", "未来一周", "这周末", "下周末", "今天", "今日", "明天", "明日",
    "后天", "现在", "目前", "当前", "今晚", "早上", "上午", "中午", "下午", "晚上", "白天", "夜间",
    "夜里", "未来", "这几天", "最近", "本周", "这周", "周末",
)
_REQUEST_PREFIXES = (
    "帮我看看", "帮我查一下", "帮我查查", "帮我查询", "帮我查", "帮我", "帮忙", "麻烦", "请问",
    "查一下", "查一查", "查查", "查询", "搜索一下", "搜一下", "搜索", "搜搜", "看看", "看一下",
    "告诉我", "我想知道", "想知道", "想问一下", "问一下", "请问一下", "说说",
)
_GENERIC_LOCATIONS = {
    "这里", "这儿", "那里", "那儿", "本地", "当地", "外面", "附近", "这边", "那边", "我们", "我这",
    "我这边", "家", "家里", "这", "那", "哪", "哪里", "哪儿",
}


def _clean_location_fragment(text: str) -> str:
    value = re.sub(r"[\s，。！？、,.!?：:；;\"\'“”‘’《》()（）]", "", text)
    for _ in range(4):
        before = value
        for word in _TIME_WORDS:
            value = value.replace(word, "")
        for prefix in _REQUEST_PREFIXES:
            if value.startswith(prefix):
                value = value[len(prefix):]
        value = value.strip("的在去从到")
        for suffix in ("会不会", "是不是", "会", "要", "有", "怎么样", "如何", "多少", "什么", "吗", "呢"):
            if value.endswith(suffix):
                value = value[: -len(suffix)]
        value = value.strip("的在去从到")
        if value == before:
            break
    if value.endswith("市") and len(value) >= 3:
        value = value[:-1]
    if len(value) < 2 or len(value) > 8:
        return ""
    if value in _GENERIC_LOCATIONS:
        return ""
    if re.search(r"怎么样|多少|什么|如何|吗|呢|是不是|会不会|天气|气温|温度|下雨|下雪", value):
        return ""
    if not re.fullmatch(r"[\u4e00-\u9fff]+|[A-Za-z][A-Za-z .'-]+", value):
        return ""
    return value.strip()


def extract_city(text: str) -> str | None:
    """Extract an explicit city name from a Chinese/English weather question.

    Returns None for "here" questions ("今天天气怎么样") and generic locations
    ("外面", "本地"), so callers fall back to IP-based location.
    """
    if not isinstance(text, str):
        return None
    raw = text.strip()
    if not raw:
        return None
    match = re.search(r"(?:天气|气温|温度|weather|temperature|forecast).*?\bin\s+([A-Za-z][A-Za-z .'-]{1,30})", raw, re.I)
    if match:
        candidate = re.sub(r"[?.!]+$", "", match.group(1)).strip()
        if candidate:
            return candidate
    keyword = _WEATHER_KEYWORD_RE.search(raw)
    if keyword is None:
        return None
    before = raw[: keyword.start()]
    city = _clean_location_fragment(before)
    return city or None


def format_weather_answer(payload: dict, query: str = "") -> str:
    """Turn a forecast payload into a short deterministic Chinese answer."""
    city = str(payload.get("city") or "").strip() or "当地"
    days = payload.get("days") if isinstance(payload.get("days"), list) else []
    current = payload.get("current") if isinstance(payload.get("current"), dict) else {}

    day_index = 0
    day_prefix = "今天"
    if "大后天" in query:
        day_index, day_prefix = 3, "大后天"
    elif "后天" in query:
        day_index, day_prefix = 2, "后天"
    elif "明天" in query or "明日" in query:
        day_index, day_prefix = 1, "明天"

    parts: list[str] = []
    selected = days[day_index] if day_index < len(days) and isinstance(days[day_index], dict) else None
    if selected is None and days and isinstance(days[0], dict):
        selected = days[0]
        if day_index != 0:
            day_prefix = "今天"
    if selected is not None:
        try:
            category = int(selected.get("w", UNKNOWN_CATEGORY))
        except (TypeError, ValueError):
            category = UNKNOWN_CATEGORY
        label = WEATHER_LABELS[category] if 0 <= category < len(WEATHER_LABELS) else "阴"
        parts.append(f"{city}{day_prefix}{label}")
        if day_index == 0 and isinstance(current, dict) and current.get("t") is not None:
            parts.append(f"当前 {_as_int(current.get('t'))}℃")
        hi = selected.get("hi")
        lo = selected.get("lo")
        if hi is not None and lo is not None:
            parts.append(f"气温 {_as_int(lo)}～{_as_int(hi)}℃")
        if selected.get("rain") is not None:
            parts.append(f"降水概率 {_as_int(selected.get('rain'))}%")
    elif isinstance(current, dict) and current.get("t") is not None:
        category = category_for(current.get("w"))
        label = WEATHER_LABELS[category] if 0 <= category < len(WEATHER_LABELS) else "阴"
        parts.append(f"{city}现在{label}")
        parts.append(f"{_as_int(current.get('t'))}℃")
    else:
        return "暂时无法获取天气信息，请稍后再试。"
    answer = f"{parts[0]}，" + "，".join(parts[1:]) + "。" if len(parts) > 1 else parts[0] + "。"
    if payload.get("stale"):
        answer += "以上为最近一次缓存的天气数据。"
    return answer + "数据来源：Open-Meteo。"


def resolve_client_ip(forwarded_for: str | None, client_host: str | None) -> str:
    """The caller's address: first X-Forwarded-For hop, else the socket peer.

    XFF is a comma-separated chain where the leftmost entry is the originating
    client. Empty/whitespace entries are skipped — some proxies emit ", " when
    they have nothing to add.
    """
    for candidate in (forwarded_for or "").split(","):
        value = candidate.strip()
        if value:
            return value
    return (client_host or "").strip()


def is_private_address(host: str) -> bool:
    """True for loopback/RFC1918/link-local — anything that cannot be located.

    An unparsable host also counts as private: a garbage value must fall back
    to the relay's own address, not be sent to a geocoder.
    """
    try:
        address = ipaddress.ip_address(host)
    except ValueError:
        return True
    return address.is_private or address.is_loopback or address.is_link_local or address.is_unspecified


def category_for(wmo_code: object) -> int:
    try:
        return _WMO_TO_CATEGORY.get(int(wmo_code), UNKNOWN_CATEGORY)  # type: ignore[arg-type]
    except (TypeError, ValueError):
        return UNKNOWN_CATEGORY


def _as_int(value: object, default: int = 0) -> int:
    try:
        return int(round(float(value)))  # type: ignore[arg-type]
    except (TypeError, ValueError):
        return default


class WeatherStore:
    """Geocode with a day TTL, forecast with the configured TTL, per city.

    Only one refresh per city runs at a time: five devices in one household
    should produce one upstream call per TTL window, not five.
    """

    def __init__(self, settings: Settings):
        self.settings = settings
        self.geo: OrderedDict[str, tuple[float, Place]] = OrderedDict()
        self.cache: OrderedDict[str, tuple[float, dict]] = OrderedDict()
        self._inflight: dict[str, object] = {}
        self._egress_ip: str | None = None

    # ---------------------------------------------------------------- helpers
    def _client(self, timeout: float) -> httpx.AsyncClient:
        # trust_env=False: an ambient proxy setting must not break weather (the
        # same rule MarketStore follows).
        return httpx.AsyncClient(timeout=timeout, follow_redirects=False, trust_env=False)

    async def _get_text(self, url: str, params: dict | None = None, timeout: float | None = None) -> str:
        try:
            async with self._client(timeout or self.settings.weather_timeout_s) as client:
                response = await client.get(url, params=params)
        except httpx.HTTPError as exc:
            raise WeatherError("upstream_unavailable") from exc
        if response.status_code != 200:
            raise WeatherError("upstream_status", 502)
        return response.text

    async def _get_json(self, url: str, params: dict | None = None, timeout: float | None = None) -> dict:
        import orjson

        text = await self._get_text(url, params, timeout)
        try:
            payload = orjson.loads(text.encode())
        except orjson.JSONDecodeError as exc:
            raise WeatherError("upstream_payload") from exc
        if not isinstance(payload, dict):
            raise WeatherError("upstream_payload")
        return payload

    def _pinned_place(self) -> Place | None:
        pin = self.settings.weather_pin
        if pin is None:
            return None
        return Place(self.settings.weather_city.strip(), pin[0], pin[1])

    async def _egress_address(self) -> str:
        """The relay's own public address (LAN deployments, pinned IP unknown).

        ip.sb answers with the bare address; ipinfo's self lookup is the backup
        for the same reason the geocoders are ordered — ipify is not reachable
        from the production host.
        """
        if self._egress_ip:
            return self._egress_ip
        for fetch in (self._egress_ipsb, self._egress_ipinfo):
            try:
                address = await fetch()
            except WeatherError:
                continue
            if address:
                self._egress_ip = address
                return address
        return ""

    async def _egress_ipsb(self) -> str:
        return (await self._get_text(IPSB_IP_URL, timeout=self.settings.weather_geo_timeout_s)).strip()

    async def _egress_ipinfo(self) -> str:
        payload = await self._get_json(IPINFO_SELF_URL, timeout=self.settings.weather_geo_timeout_s)
        return str(payload.get("ip", "")).strip()

    # --------------------------------------------------------------- geocode
    async def _geocode_ipsb(self, address: str) -> Place | None:
        payload = await self._get_json(IPSB_GEO_URL.format(ip=address),
                                       timeout=self.settings.weather_geo_timeout_s)
        return self._place_from(payload.get("city"), payload.get("region"),
                                payload.get("latitude"), payload.get("longitude"))

    async def _geocode_ipinfo(self, address: str) -> Place | None:
        payload = await self._get_json(IPINFO_URL.format(ip=address),
                                       timeout=self.settings.weather_geo_timeout_s)
        loc = str(payload.get("loc", ""))
        lat, _, lon = loc.partition(",")
        return self._place_from(payload.get("city"), payload.get("region"), lat, lon)

    async def _geocode_ipapi(self, address: str) -> Place | None:
        payload = await self._get_json(
            IPAPI_URL.format(ip=address), params={"fields": IPAPI_FIELDS},
            timeout=self.settings.weather_geo_timeout_s,
        )
        if str(payload.get("status", "")) == "fail":
            return None
        return self._place_from(payload.get("city"), payload.get("regionName"),
                                payload.get("lat"), payload.get("lon"))

    @staticmethod
    def _place_from(city: object, region: object, lat: object, lon: object) -> Place | None:
        name = str(city or "").strip() or str(region or "").strip()
        try:
            lat_f, lon_f = float(lat), float(lon)  # type: ignore[arg-type]
        except (TypeError, ValueError):
            return None
        if not name or not (-90.0 <= lat_f <= 90.0) or not (-180.0 <= lon_f <= 180.0):
            return None
        return Place(name, lat_f, lon_f)

    async def place_for(self, address: str) -> Place:
        pinned = self._pinned_place()
        if pinned is not None:
            return pinned

        if not address or is_private_address(address):
            # LAN deployment: the caller's address says nothing about where it
            # is, and geocoding a private range returns the provider's guess at
            # the relay's own datacenter. Use the relay's egress address — on
            # this topology the two machines are in the same place anyway.
            try:
                address = await self._egress_address()
            except WeatherError as exc:
                raise WeatherError("geo_failed") from exc
            if not address:
                raise WeatherError("geo_failed")

        now = time.time()
        hit = self.geo.get(address)
        if hit is not None and now - hit[0] < GEO_TTL_S:
            self.geo.move_to_end(address)
            return hit[1]

        errors: list[str] = []
        for geocoder in (self._geocode_ipsb, self._geocode_ipinfo, self._geocode_ipapi):
            try:
                place = await geocoder(address)
            except WeatherError as exc:
                errors.append(exc.code)
                continue
            if place is None:
                errors.append("no_match")
                continue
            self.geo[address] = (now, place)
            self.geo.move_to_end(address)
            while len(self.geo) > MAX_GEO_KEYS:
                self.geo.popitem(last=False)
            log.info("weather geo ok", extra={"city": place.city, "source": geocoder.__name__})
            return place

        log.warning("weather geo failed", extra={"errors": errors})
        # A stale geocode beats no forecast at all — a moved address still
        # resolves to the last place this device was seen (six-hour forecast
        # windows make a day-old city a small risk).
        if hit is not None:
            return hit[1]
        raise WeatherError("geo_failed")

    # -------------------------------------------------------------- named city
    async def _geocode_city(self, city: str) -> Place | None:
        payload = await self._get_json(
            OPEN_METEO_GEOCODING_URL,
            params={"name": city, "count": 1, "language": "zh", "format": "json"},
            timeout=self.settings.weather_geo_timeout_s,
        )
        results = payload.get("results")
        if not isinstance(results, list) or not results:
            return None
        item = results[0]
        if not isinstance(item, dict):
            return None
        name = str(item.get("name") or city).strip()
        return self._place_from(name, item.get("admin1") or item.get("country"), item.get("latitude"),
                                item.get("longitude"))

    async def place_for_city(self, city: str) -> Place:
        name = (city or "").strip()
        if not name or len(name) > 60 or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in name):
            raise WeatherError("city_not_found", 404)
        key = "city:" + name.lower()
        now = time.time()
        hit = self.geo.get(key)
        if hit is not None and now - hit[0] < GEO_TTL_S:
            self.geo.move_to_end(key)
            return hit[1]

        candidates = [name]
        if name.endswith("市") and len(name) >= 3:
            candidates.append(name[:-1])
        had_match = False
        errors: list[str] = []
        for candidate in candidates:
            try:
                place = await self._geocode_city(candidate)
            except WeatherError as exc:
                errors.append(exc.code)
                continue
            if place is None:
                continue
            had_match = True
            self.geo[key] = (now, place)
            self.geo.move_to_end(key)
            while len(self.geo) > MAX_GEO_KEYS:
                self.geo.popitem(last=False)
            log.info("weather city geo ok", extra={"city": place.city})
            return place
        if not had_match and not errors:
            raise WeatherError("city_not_found", 404)
        if had_match:  # pragma: no cover - defensive
            return hit[1]  # type: ignore[index]
        if hit is not None:
            return hit[1]
        if all(code in ("upstream_unavailable", "upstream_status", "upstream_payload") for code in errors):
            raise WeatherError("geo_failed", 502)
        raise WeatherError("city_not_found", 404)

    # ---------------------------------------------------------------- forecast
    async def _fetch_forecast(self, place: Place, days: int) -> dict:
        payload = await self._get_json(
            OPEN_METEO_URL,
            params={
                "latitude": f"{place.lat:.4f}",
                "longitude": f"{place.lon:.4f}",
                "current": "temperature_2m,weather_code",
                "daily": "temperature_2m_max,temperature_2m_min,weather_code,precipitation_probability_max",
                "timezone": "auto",
                "forecast_days": str(days),
            },
        )
        daily = payload.get("daily")
        if not isinstance(daily, dict):
            raise WeatherError("upstream_payload")
        dates = daily.get("time")
        highs = daily.get("temperature_2m_max")
        lows = daily.get("temperature_2m_min")
        codes = daily.get("weather_code")
        rain = daily.get("precipitation_probability_max")
        if not (isinstance(dates, list) and isinstance(highs, list) and isinstance(lows, list)):
            raise WeatherError("upstream_payload")

        out_days = []
        for index, day in enumerate(dates[:days]):
            if index >= len(highs) or index >= len(lows):
                break
            out_days.append(
                {
                    "d": str(day),
                    "hi": _as_int(highs[index]),
                    "lo": _as_int(lows[index]),
                    "w": category_for(codes[index] if isinstance(codes, list) and index < len(codes) else None),
                    "rain": _as_int(rain[index]) if isinstance(rain, list) and index < len(rain) else 0,
                }
            )
        if not out_days:
            raise WeatherError("upstream_payload")

        current = payload.get("current") if isinstance(payload.get("current"), dict) else {}
        return {
            "city": place.city,
            "current": {
                "t": _as_int(current.get("temperature_2m")),
                "w": category_for(current.get("weather_code")),
            },
            "days": out_days,
        }

    async def get(self, address: str, days: int = 5) -> dict:
        place = await self.place_for(address)
        return await self._get_for_place(place, days)

    async def get_city(self, city: str, days: int = 5) -> dict:
        place = await self.place_for_city(city)
        return await self._get_for_place(place, days)

    async def _get_for_place(self, place: Place, days: int = 5) -> dict:
        key = place.city.lower() or f"{place.lat:.2f},{place.lon:.2f}"
        now = time.time()

        hit = self.cache.get(key)
        if hit is not None and now - hit[0] < self.settings.weather_ttl_s:
            self.cache.move_to_end(key)
            return {**hit[1], "stamp": int(hit[0]), "stale": False}

        lock = self._inflight.get(key)
        if lock is None:
            import asyncio

            lock = asyncio.Lock()
            self._inflight[key] = lock
        async with lock:  # type: ignore[union-attr]
            # Re-check inside the lock: a second device in the same city was
            # waiting on this refresh, not queueing its own upstream call.
            hit = self.cache.get(key)
            now = time.time()
            if hit is not None and now - hit[0] < self.settings.weather_ttl_s:
                self.cache.move_to_end(key)
                return {**hit[1], "stamp": int(hit[0]), "stale": False}
            try:
                payload = await self._fetch_forecast(place, days)
            except WeatherError:
                if hit is not None and now - hit[0] < self.settings.weather_stale_s:
                    log.warning("weather upstream failed; serving stale", extra={"city": key})
                    return {**hit[1], "stamp": int(hit[0]), "stale": True}
                raise
            self.cache[key] = (now, payload)
            self.cache.move_to_end(key)
            while len(self.cache) > MAX_CACHE_KEYS:
                self.cache.popitem(last=False)
            return {**payload, "stamp": int(now), "stale": False}
