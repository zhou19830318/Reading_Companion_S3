from __future__ import annotations

import httpx
import pytest

from relay.config import Settings
from relay.protocol import ErrorCode
from relay.providers.base import ProviderError
from relay.providers.local_asr import LocalSenseVoiceProvider


def local_settings(**env) -> Settings:
    values = {"ASR_PROVIDER": "local-sensevoice", "LLM_PROVIDER": "mock", **env}
    return Settings(**values)


def mock_provider(provider: LocalSenseVoiceProvider, handler) -> None:
    """Inject a mock transport, then start the chunk worker."""
    provider._client = httpx.AsyncClient(transport=httpx.MockTransport(handler))


@pytest.mark.parametrize("name", ["local", "sensevoice", "local-sensevoice", "local_sensevoice"])
def test_local_sensevoice_names_are_normalized_and_ready(name: str):
    settings = local_settings(ASR_PROVIDER=name)
    assert settings.asr_provider == "local_sensevoice"
    assert settings._asr_ready()


def test_local_sensevoice_requires_an_endpoint():
    assert not local_settings(ASR_LOCAL_URL="")._asr_ready()


@pytest.mark.asyncio
async def test_chunks_use_the_batch_read_timeout_not_the_realtime_finish_budget(monkeypatch):
    # ASR_FINISH_TIMEOUT (8 s by default) is a realtime "final after audio.end"
    # budget. A 20 s batch chunk on a CPU SenseVoice worker can exceed it, so the
    # local request must read with LOCAL_ASR_TIMEOUT_SECONDS instead. A proxy in
    # the host environment must not be applied to the loopback worker either.
    monkeypatch.setenv("ALL_PROXY", "socks://127.0.0.1:9")
    provider = LocalSenseVoiceProvider(local_settings(ASR_FINISH_TIMEOUT="2", LOCAL_ASR_TIMEOUT_SECONDS="45"))
    await provider.start()
    try:
        assert provider._client is not None
        assert provider._client.timeout.read == 45
    finally:
        await provider.close()


@pytest.mark.asyncio
async def test_buffered_pcm_is_posted_and_final_text_is_emitted():
    seen = {}

    def handler(request: httpx.Request) -> httpx.Response:
        seen["url"] = str(request.url)
        seen["form"] = request.content
        return httpx.Response(200, json={"text": "  今天天气很好  "})

    provider = LocalSenseVoiceProvider(local_settings())
    mock_provider(provider, handler)
    await provider.start()
    results = []

    async def record(result):
        results.append(result)

    provider.on_result(record)
    await provider.push_audio(b"\x01\x00" * 3200)
    await provider.finish()
    await provider.close()

    assert seen["url"] == "http://127.0.0.1:18100/v1/asr"
    assert b'name="sample_rate"\r\n\r\n16000' in seen["form"]
    assert b'name="format"\r\n\r\npcm_s16le' in seen["form"]
    assert len(results) == 1
    assert results[0].text == "今天天气很好"
    assert results[0].is_final is True
    assert results[0].end_ms == 200


@pytest.mark.asyncio
async def test_long_audio_is_chunked_instead_of_rejected():
    posts = []

    def handler(request: httpx.Request) -> httpx.Response:
        posts.append(request.content)
        return httpx.Response(200, json={"text": f"第{len(posts)}段"})

    # MAX_AUDIO_SECONDS=1 used to reject anything longer than 1 s; the local
    # provider now cuts the stream instead of failing the session. 0.52 s is
    # frame-aligned (13 x 40 ms), so the cut sizes are exact.
    provider = LocalSenseVoiceProvider(local_settings(LOCAL_ASR_CHUNK_SECONDS="0.52", MAX_AUDIO_SECONDS="1"))
    mock_provider(provider, handler)
    await provider.start()
    results = []

    async def record(result):
        results.append(result)

    provider.on_result(record)
    await provider.push_audio(b"\x01\x00" * 24960)  # 1.56 s
    await provider.finish()
    await provider.close()

    assert len(posts) == 3
    assert [r.text for r in results] == ["第1段", "第2段", "第3段"]
    assert [r.end_ms for r in results] == [520, 1040, 1560]


@pytest.mark.asyncio
async def test_empty_local_transcription_is_reported():
    provider = LocalSenseVoiceProvider(local_settings())
    mock_provider(provider, lambda request: httpx.Response(200, json={"text": ""}))
    await provider.start()
    await provider.push_audio(b"\x01\x00" * 3200)

    with pytest.raises(ProviderError) as excinfo:
        await provider.finish()
    await provider.close()

    assert excinfo.value.code == ErrorCode.ASR_NO_SPEECH


@pytest.mark.asyncio
async def test_chunk_failure_is_reported_at_finish():
    provider = LocalSenseVoiceProvider(local_settings(LOCAL_ASR_CHUNK_SECONDS="0.5"))
    mock_provider(provider, lambda request: httpx.Response(503))
    await provider.start()
    await provider.push_audio(b"\x01\x00" * 16000)

    with pytest.raises(ProviderError) as excinfo:
        await provider.finish()
    await provider.close()

    assert excinfo.value.code == ErrorCode.ASR_CONNECTION_ERROR
