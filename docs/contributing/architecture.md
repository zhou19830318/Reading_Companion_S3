# Architecture Overview

This repo is the CrossPoint port for the self-designed **OnePage V3.1** reader,
built with PlatformIO targeting the **ESP32-S3R8** (dual-core Xtensa LX7,
16 MB QIO flash, 8 MB OPI PSRAM). Upstream CrossPoint runs on the Xteink X4/X3
with an ESP32-C3; the architecture below is shared, and board-specific behaviour
is isolated in `lib/hal/` plus `ONEPAGE_S3` / `ONEPAGE_C61` guards. The early
C61 board still builds as `[env:onepage]` but is not a release target.

Pin map, partitions and toolchain facts are in [hardware.md](../hardware.md).

At a high level, it is firmware that uses an activity-driven application
architecture loop with persistent settings/state, SD-card-first caching, and a
rendering pipeline optimized for e-ink constraints.

## System at a glance

```mermaid
graph TD
    A[Hardware: OnePage V3.1 / ESP32-S3R8 + SD + E-ink + keys] --> B[open-onepage-sdk]
    B --> C[lib/hal wrappers]
    C --> D[src/main.cpp runtime loop]
    D --> E[Activities layer]
    D --> F[State and settings]
    E --> G[Reader flows]
    E --> H[Home/Library/Settings flows]
    E --> I[Network/Web server flows]
    G --> J[lib/Epub parsing + layout + hyphenation]
    J --> K[SD cache in .crosspoint]
    E --> L[GfxRenderer]
    L --> M[E-ink display buffer]
```

All SD access goes through `HalStorage` (SdFat is not thread-safe); all buttons
go through `MappedInputManager` logical buttons; all UI drawing goes through
`UITheme`/`GfxRenderer`.

## Runtime lifecycle

Primary entry point is `src/main.cpp`.

```mermaid
flowchart TD
    A[Boot] --> B[Init GPIO and optional serial]
    B --> C[Init SD storage]
    C --> D[Load settings and app state]
    D --> E[Init display and fonts]
    E --> F{Resume reader?}
    F -->|No| G[Enter Home activity]
    F -->|Yes| H[Enter Reader activity]
    G --> I[Main loop]
    H --> I
    I --> J[Poll input and run current activity]
    J --> K{Sleep condition met?}
    K -->|No| I
    K -->|Yes| L[Persist state and enter deep sleep]
```

In each loop iteration, the firmware updates input, runs the active activity,
handles auto-sleep/power behavior, and applies a short delay policy to balance
responsiveness and power.

## Activity model

Activities are screen-level controllers deriving from `src/activities/Activity.h`.
Some flows use `src/activities/ActivityWithSubactivity.h` to host nested activities.

- `onEnter()` and `onExit()` manage setup/teardown
- `loop()` handles per-frame behavior
- `skipLoopDelay()` and `preventAutoSleep()` are used by long-running flows (for example web server mode)

Activities are heap-allocated and deleted on exit. Free resources in reverse
order in `onExit()`, and delete FreeRTOS tasks before the activity object.

Top-level activity groups:

- `src/activities/home/`: home and library navigation
- `src/activities/reader/`: EPUB/XTC/TXT reading flows
- `src/activities/settings/`: settings menus and configuration
- `src/activities/network/`: Wi-Fi selection, AP/STA mode, file transfer server
- `src/activities/boot_sleep/`: boot and sleep transitions
- `src/activities/voice/`, `markets/`, `pigeon/`, `weread/`, `learning/`,
  `stats/`, `plan/`: OnePage cloud, commerce and reading-management flows

## Reader and content pipeline

Reader orchestration starts in `src/activities/reader/ReaderActivity.h` and dispatches to format-specific readers.
EPUB processing is implemented in `lib/Epub/`.

```mermaid
flowchart LR
    A[Select book] --> B[ReaderActivity]
    B --> C{Format}
    C -->|EPUB| D[lib/Epub/Epub]
    C -->|XTC| E[lib/Xtc reader]
    C -->|TXT| F[lib/Txt reader]
    D --> G[Parse OPF/TOC and collect CSS refs]
    G --> H[Build/load book.bin and css_rules.cache]
    H --> I[Layout pages/sections]
    I --> J[Write section cache]
    J --> K[Render current page via GfxRenderer]
```

Why caching matters:

- SRAM is tight, so expensive parsed/layout data is persisted to SD; only a few
  large one-off buffers opt into PSRAM
- repeat opens/page navigation reuse cached data instead of reparsing

Current cache versions (`book.bin` v8, `section.bin` v28) are documented in
[file-formats.md](../file-formats.md). Any layout-affecting setting or format
change must bump the version so old caches rebuild.

## State and persistence

Two singletons are central:

- `src/CrossPointSettings.h` (`SETTINGS`): user preferences and behavior flags
- `src/CrossPointState.h` (`APP_STATE`): runtime/session state such as current book and sleep context

Typical persisted areas on SD:

```text
/.crosspoint/
  epub_<hash>/
    book.bin
    css_rules.cache
    progress.bin
    cover.bmp
    sections/*.bin
    img_* cache files
  settings.json
  state.json
```

`sections/*.bin` contains rendered pages plus anchor, paragraph, and list-item
lookup tables used for TOC/footnote jumps and KOReader sync refinement. For
binary cache formats, see `docs/file-formats.md`.

## Networking architecture

Network file transfer is controlled by `src/activities/network/CrossPointWebServerActivity.h` and served by `src/network/CrossPointWebServer.h`.

Modes:

- STA: join existing Wi-Fi network
- AP: create hotspot
- Calibre Wireless: STA flow specialized for Calibre plugin uploads

Server behavior:

- HTTP server on port 80
- WebSocket upload server on port 81
- WebDAV handler on the HTTP server
- UDP discovery listener for upload clients
- file operations backed by SD storage
- browser APIs for file management, settings, fonts, OPDS servers, and saved Wi-Fi networks
- activity requests faster loop responsiveness while server is running

Endpoint reference: `docs/webserver-endpoints.md`. mDNS is not compiled in
(the Arduino `ESPmDNS` API is stubbed), so only the printed IP address works.

Cloud features (voice, AI tutor, dictionary, notes, markets, Pigeon, WeRead) go
through the self-hosted VoiceRelay; the device holds only the relay URL,
Device ID and token. See [relay/README.md](../../relay/README.md).

## Build-time generated assets

Some sources are generated and should not be edited manually.

- `scripts/build_html.py` generates `src/network/html/*.generated.h` from HTML files
- `scripts/gen_i18n.py` generates `lib/I18n/I18nKeys.h`, `I18nStrings.h`, and `I18nStrings.cpp`
- `scripts/generate_hyphenation_trie.py` generates hyphenation headers under `lib/Epub/Epub/hyphenation/generated/`

When editing related source assets, regenerate via normal build steps/scripts.

## Key directories

- `src/`: app orchestration, settings/state, and activity implementations
- `src/network/`: web server and OTA/update networking
- `src/components/`: theming and shared UI components
- `lib/hal/`: hardware abstraction wrappers around the board SDK
- `lib/Epub/`: EPUB parser, layout, CSS handling, and hyphenation
- `lib/`: supporting libraries (fonts, text, filesystem helpers, etc.)
- `open-onepage-sdk/`: vendored board SDK (display, input, storage, battery), consumed through the `symlink://` lib_deps in `platformio.ini`
- `src/activities/voice/`, `src/activities/markets/`, `src/activities/pigeon/`: OnePage-only activities (relay voice assistant, market board, Pigeon messaging)
- `lib/VoiceRelay/`, `lib/Markets/`, `lib/Pigeon/`, `lib/ChatLog/`, `lib/Notes/`: the server-backed clients, chat history and voice-bookmark store
- `src/network/html/`: the four web UI page sources; `scripts/sync_web_core.py` + `scripts/build_html.py` turn them into the inlined `*.generated.h` assets
- `.agents/skills/`: project skills, including `esp32-project-development`
  (ESP32 production checklist) and `ui-ux-pro-max`
- `docs/`: current reference documentation only (see [docs/README.md](../README.md))

## Embedded constraints that shape design

- constrained RAM drives SD-first caching and careful allocations
- e-ink refresh cost drives render/update batching choices
- main loop responsiveness matters for input, power handling, and watchdog safety
- background/network flows must cooperate with sleep and loop timing logic

## Scope guardrails

Before implementing larger ideas, check:

- [SCOPE.md](../../SCOPE.md)
- [GOVERNANCE.md](../../GOVERNANCE.md)
