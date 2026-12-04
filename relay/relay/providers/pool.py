"""One keep-alive HTTP client shared by every model call.

A model stream costs a TCP connect and a TLS handshake before the first token
arrives. The provider used to build a client per stream and close it in the
``finally``, so every question, every summary and every voice turn paid that
handshake again — the one cost that is pure latency and buys nothing.

One pooled client keeps those connections warm between turns and between
devices. Its ceiling follows the session limit, so raising capacity from
/admin raises the pool too (``reset`` rebuilds it); the pool belongs to the
serving event loop and is closed by the lifespan.
"""

from __future__ import annotations

import httpx

from ..config import Settings

_client: httpx.AsyncClient | None = None


def shared_client(settings: Settings) -> httpx.AsyncClient:
    global _client
    if _client is None or _client.is_closed:
        _client = httpx.AsyncClient(
            timeout=httpx.Timeout(
                connect=settings.asr_connect_timeout,
                read=settings.upstream_total_timeout,
                write=10.0,
                pool=5.0,
            ),
            # One connection per concurrent stream, plus headroom for the text
            # endpoints that share the same upstream.
            limits=httpx.Limits(
                max_connections=settings.max_concurrent_sessions + 8,
                max_keepalive_connections=settings.max_concurrent_sessions,
                keepalive_expiry=60.0,
            ),
            # The upstream is fixed by configuration. Inheriting HTTP_PROXY /
            # ALL_PROXY from the service environment would route prompts and
            # the API key through an unrelated host, and a socks:// value fails
            # client construction outright. Weather already opts out.
            trust_env=False,
        )
    return _client


async def reset() -> None:
    """Drop the pool so the next call rebuilds it at the current limit."""
    global _client
    client, _client = _client, None
    if client is not None:
        await client.aclose()


async def close() -> None:
    await reset()
