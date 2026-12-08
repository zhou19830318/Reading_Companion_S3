# Development Workflow

This page defines the expected local workflow before opening a pull request.

## 1) Fork and create a focused branch

- Fork the repository to your own GitHub account
- Clone your fork locally and add the upstream repository if needed
- Enable repo hooks once per clone: `git config core.hooksPath .githooks && chmod +x .githooks/pre-commit`

- Branch from `main`
- Keep each PR focused on one fix or feature area
- Never mix unrelated formatting, dependency bumps or renames into a fix

## 2) Implement with scope in mind

- Confirm your idea is in project scope: [SCOPE.md](../../SCOPE.md)
- Confirm the hardware facts you rely on: [hardware.md](../hardware.md)
- Prefer incremental changes over broad refactors
- Route SD access through `HalStorage`, input through `MappedInputManager`,
  drawing through `UITheme`/`GfxRenderer`, and user-facing text through `tr()`

## 3) Run local checks

These mirror CI (`.github/workflows/ci.yml`):

```sh
./bin/clang-format-fix
pio check --fail-on-defect medium --fail-on-defect high
cmake -S test -B build/test -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/test
ctest --test-dir build/test --output-on-failure -j
pio run -e onepage_s3        # the default target and the release board
```

If you touched anything under `src/network/html/`, also run
`python3 scripts/sync_web_core.py` and `python3 scripts/build_html.py`
(`--check` on the former is the drift gate).

CI enforces formatting, static analysis, the host unit tests and the S3 build.
Use clang-format 21+ locally to match CI.
If `clang-format` is missing or too old locally, see [Getting Started](./getting-started.md).

## 4) Verify on hardware when the change needs it

Compiling is not hardware verification. For display, input, audio, SD, power or
network changes, flash the device and record the result:

```sh
~/.platformio/penv/bin/pio run -e onepage_s3 -t upload
~/.platformio/penv/bin/pio device monitor -b 115200
```

State the chips/flash revision, the exact board, the firmware version and what
was actually observed. If you cannot test on hardware, say so in the PR; do not
claim the behaviour was verified.

## 5) Open the PR

- Use a semantic title (example: `fix: avoid crash when opening malformed epub`)
- Fill out `.github/PULL_REQUEST_TEMPLATE.md`
- Describe the problem, approach, and any tradeoffs
- Include reproduction and verification steps for bug fixes
- List which checks you ran and which hardware items remain unverified

## 6) Review etiquette

- Be explicit and concise in responses
- Keep discussions technical and respectful
- Assume good intent and focus on code-level feedback

For community expectations, see [GOVERNANCE.md](../../GOVERNANCE.md).
