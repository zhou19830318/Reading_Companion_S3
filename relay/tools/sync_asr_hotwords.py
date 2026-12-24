#!/usr/bin/env python3
"""Turn a device's book catalog into a DashScope ASR hotword list.

    python tools/sync_asr_hotwords.py <device_id>          # create, prints the id
    python tools/sync_asr_hotwords.py <device_id> --print  # dry run

Set ASR_VOCABULARY_ID to the printed id and restart the relay. When the id is
already set, the same list is replaced in place. Precompiled hotwords for
paraformer-realtime-v2 are a Beijing-region, main-workspace feature.
"""

from __future__ import annotations

import json
import sqlite3
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import httpx  # noqa: E402

from relay.config import Settings  # noqa: E402

MAX_WORDS = 500  # Paraformer limit per list
MAX_CHARS = 15  # limit for text containing non-ASCII characters


def build_vocabulary(books: list[dict[str, str]]) -> list[dict]:
    words: dict[str, None] = {}
    for book in books:
        for raw in (book.get("title", ""), book.get("author", "")):
            # Drop subtitles and series notes: "三体（全三册）" -> "三体".
            text = raw.split("（")[0].split("(")[0].split("：")[0].split("_")[0].strip(" 《》")
            fits = len(text.split()) <= 7 if text.isascii() else len(text) <= MAX_CHARS
            if len(text) >= 2 and fits:
                words.setdefault(text)
    return [{"text": text, "weight": 4} for text in list(words)[:MAX_WORDS]]


def read_catalog(db_path: Path, device_id: str) -> list[dict[str, str]]:
    # Read-only on purpose: TwinStore.open() marks every device offline.
    with sqlite3.connect(f"file:{db_path.resolve()}?mode=ro", uri=True) as conn:
        row = conn.execute("SELECT books_json FROM book_catalog WHERE device_id = ?", (device_id,)).fetchone()
    return json.loads(row[0]) if row else []


def main() -> None:
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    settings = Settings()
    vocabulary = build_vocabulary(read_catalog(settings.twin_db_path, sys.argv[1]))
    if not vocabulary:
        raise SystemExit("no catalog for this device yet")
    if "--print" in sys.argv:
        print(json.dumps(vocabulary, ensure_ascii=False, indent=1))
        return
    request: dict = {"action": "create_vocabulary", "target_model": settings.asr_model, "prefix": "books"}
    if settings.asr_vocabulary_id:
        request = {"action": "update_vocabulary", "vocabulary_id": settings.asr_vocabulary_id}
    response = httpx.post(
        f"{settings.dashscope_t2i_base_url()}/services/audio/asr/customization",
        headers={"Authorization": f"Bearer {settings.dashscope_api_key}"},
        json={"model": "speech-biasing", "input": {**request, "vocabulary": vocabulary}},
        timeout=30,
    )
    response.raise_for_status()
    created = response.json().get("output", {}).get("vocabulary_id")
    print(f"ASR_VOCABULARY_ID={created or settings.asr_vocabulary_id}  ({len(vocabulary)} words)")


if __name__ == "__main__":
    main()
