# minimp3 (vendored)

MP3 decoder used by `lib/MediaPlayer` on the OnePage S3 build.

- Upstream: <https://github.com/lieff/minimp3>
- Version vendored: `master` @ 2026-12-01 (`minimp3.h`, 80,975 bytes)
- License: **CC0 1.0 Universal** (public domain dedication, see the header of
  `minimp3.h`). This is why it was chosen over Helix, whose RPSL/RCSL license is
  not MIT-compatible; this project is MIT (`LICENSE`).
- `minimp3.cpp` is the only translation unit that defines
  `MINIMP3_IMPLEMENTATION`.

Do not edit `minimp3.h`: re-download it to upgrade. `MINIMP3_ONLY_MP3` is set in
`minimp3.cpp` because layer I/II are not used.

Usage (see `lib/MediaPlayer/MediaPlayer.cpp`): the caller owns one `mp3dec_t`
(~9 KB), an input byte buffer and a `MINIMP3_MAX_SAMPLES_PER_FRAME` PCM buffer;
`mp3dec_decode_frame()` never allocates.
