from __future__ import annotations

import asyncio
from contextlib import suppress

import httpx

from ..config import Settings
from ..protocol import ErrorCode
from .base import AsrContract, AsrProvider, AsrResult, ProviderError

contract = AsrContract(
    name="local-sensevoice-onnx-int8",
    endpoint="http://127.0.0.1:18100/v1/asr",
    auth="local loopback",
    region="local",
    model="SenseVoiceSmall-onnx-int8",
    input_format="pcm_s16le, 16000 Hz, mono",
    chunk_ms=0,
    events={
        "audio.end": "POST buffered PCM",
        "asr.final": "local transcription",
    },
    heartbeat="none",
    reconnect="session retry",
)

# 16 kHz mono s16le: 32 bytes per millisecond.
_BYTES_PER_MS = 32
_FRAME_BYTES = 1280  # 40 ms, the device frame contract


class LocalSenseVoiceProvider(AsrProvider):
    """Chunked local SenseVoice transcription.

    The loopback service takes a whole PCM file per request, so buffering a
    meeting until audio.end would both hit the old 30 s voice-turn cap and grow
    without bound. Audio is cut into ``LOCAL_ASR_CHUNK_SECONDS`` chunks and a
    single worker posts them in order, so transcripts stay ordered and memory
    stays around one chunk (plus the small queue).
    """

    contract = contract

    def __init__(self, settings: Settings):
        super().__init__()
        self.settings = settings
        self._buffer = bytearray()
        chunk_bytes = int(settings.local_asr_chunk_seconds * 1000 * _BYTES_PER_MS)
        # Keep cuts on device frame boundaries so no sample is split.
        self._chunk_bytes = max(_FRAME_BYTES, chunk_bytes // _FRAME_BYTES * _FRAME_BYTES)
        self._queued_bytes = 0
        self._emitted = False
        self._error: ProviderError | None = None
        self._client: httpx.AsyncClient | None = None
        self._queue: asyncio.Queue[tuple[bytes, int] | None] | None = None
        self._worker: asyncio.Task[None] | None = None

    def _timeout(self) -> httpx.Timeout:
        # ASR_FINISH_TIMEOUT is the realtime "final after audio.end" budget
        # (8 s); one batch chunk can take longer on a CPU worker.
        return httpx.Timeout(connect=2, read=self.settings.local_asr_timeout_seconds, write=5, pool=2)

    async def start(self) -> None:
        if self._client is None:
            # The loopback worker is addressed explicitly; an ALL_PROXY/HTTP_PROXY
            # in the relay host's environment (common on dev machines) would send
            # 127.0.0.1 through a proxy that cannot reach it.
            self._client = httpx.AsyncClient(timeout=self._timeout(), trust_env=False)
        self._queue = asyncio.Queue(maxsize=3)
        self._worker = asyncio.create_task(self._run())

    async def push_audio(self, pcm: bytes) -> None:
        if not pcm:
            return
        self._buffer.extend(pcm)
        while len(self._buffer) >= self._chunk_bytes:
            chunk = bytes(self._buffer[: self._chunk_bytes])
            del self._buffer[: self._chunk_bytes]
            self._queued_bytes += len(chunk)
            await self._put((chunk, self._queued_bytes // _BYTES_PER_MS))

    async def finish(self) -> None:
        if self._queue is None or self._worker is None:
            raise ProviderError(ErrorCode.ASR_CONNECTION_ERROR, "local asr not started")
        if self._buffer:
            tail = bytes(self._buffer)
            self._buffer.clear()
            self._queued_bytes += len(tail)
            await self._queue.put((tail, self._queued_bytes // _BYTES_PER_MS))
        await self._queue.put(None)
        await self._worker
        self._worker = None
        if self._error is not None:
            raise self._error
        if not self._emitted:
            raise ProviderError(ErrorCode.ASR_NO_SPEECH, "local asr empty")

    async def close(self) -> None:
        if self._worker is not None:
            self._worker.cancel()
            with suppress(asyncio.CancelledError):
                await self._worker
            self._worker = None
        self._queue = None
        if self._client is not None:
            await self._client.aclose()
            self._client = None
        self._buffer.clear()

    async def _put(self, item: tuple[bytes, int]) -> None:
        assert self._queue is not None
        await self._queue.put(item)

    async def _run(self) -> None:
        assert self._queue is not None
        while True:
            item = await self._queue.get()
            if item is None:
                self._queue.task_done()
                return
            chunk, end_ms = item
            if self._error is not None:
                self._queue.task_done()
                continue
            try:
                text = await self._transcribe(chunk)
                if text:
                    self._emitted = True
                    await self._emit(AsrResult(text=text, is_final=True, end_ms=end_ms))
            except ProviderError as exc:
                # Keep draining so push_audio/finish never block on a full
                # queue; finish() surfaces the stored error.
                self._error = exc
            except Exception as exc:  # never let a provider bug kill the task
                self._error = ProviderError(ErrorCode.INTERNAL_ERROR, f"local asr: {exc}")
            finally:
                self._queue.task_done()

    async def _transcribe(self, pcm: bytes) -> str:
        assert self._client is not None
        try:
            response = await self._client.post(
                self.settings.asr_local_url,
                files={"file": ("audio.pcm", pcm, "application/octet-stream")},
                data={"sample_rate": "16000", "format": "pcm_s16le"},
            )
            if response.status_code >= 500:
                raise ProviderError(ErrorCode.ASR_CONNECTION_ERROR, f"local asr http {response.status_code}")
            if response.status_code >= 400:
                raise ProviderError(ErrorCode.INTERNAL_ERROR, f"local asr http {response.status_code}")
            return str(response.json().get("text") or "").strip()
        except ProviderError:
            raise
        except Exception as exc:
            raise ProviderError(ErrorCode.ASR_CONNECTION_ERROR, f"local asr request: {exc}") from exc
