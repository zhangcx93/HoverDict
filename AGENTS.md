# HoverDict Agent Guide

## Hard Rules

- Before building, copying to `release/HoverDict.exe`, or running QA tests, always kill any running `HoverDict.exe` process instead of leaving `release/HoverDict.exe` outdated due to a file lock.
- Keep shared `src/` code OS-neutral (route Win32/macOS calls through `src/platform/`). Never edit shared header signatures without checking all `src/**/*.mm` callers.
- Prefer deleting dead code and reusing existing primitives over introducing parallel helpers.
- **First-Principles Verification (`pstack`: Test Behavior, Prove It Works, Subtract Before You Add)**:
  - **Ask whether the test can catch the real failure**: Before writing any test, ask: *"If the wiring in the real app is broken—or if internals are refactored while user-facing behavior stays intact—does this test do the right thing?"* Never extract trivial struct-copy/getter/plumbing helpers into `hoverdict_core` just to unit-test them in isolation (a test asserting `sync(a, b)` copies `a.x = b.x` passes even when `SettingsWindow` forgets to call `sync`), and never mock the boundary where the bug actually lives.
  - **Verify at the boundary where the behavior lives**:
    - **UI, window lifecycle, Settings/Onboarding state, overlays, OCR, and app wiring**: Prove end-to-end in the real desktop binary via `.\build.ps1 -RunQaSmoke` or `.\build.ps1 -QaFilter "<section>"` (`.agents/skills/verify-hoverdict/SKILL.md`) and inspect rendered PNGs in `build/qa_out/`. When live QA exercises the real behavior, do **not** add a redundant unit test.
    - **Pure cross-platform algorithms, parsers, wire protocols, and state machines** (where combinatorial framing, malformed input, or timing/rollover edge cases cannot be practically driven through UI): Test observable input -> output contracts at the module's public boundary using real data / loopback I/O, never hardcoded catalog counts or internal call order. Update or replace superseded assertions instead of appending per-bug regression blocks.
- **Empirical Streaming Debugging**: Never guess causes of streaming/ASR/AI bugs from high-level app logs or patch over them with content-based filters or downstream reconciler band-aids. Capture raw wire frames (`RealtimeCaptionCallbacks::onWireTrace`) on the exact failing media, isolate variables with controlled parallel A/B runs (one factor per arm), fix the upstream protocol/state-machine cause, and verify over the real failure horizon (`> 4–5` minutes of real audio including music interludes, plus 60-FPS UI & low-volume BGM QA) — never rely solely on 15-second TTS/mock clips.
- **Gemini Live (`gemini-transcribe-live-1`) Protocol Invariants (Do Not Regress)**:
  - `usageMetadata.totalTokenCount` is **per-turn**, not cumulative; always sum (`+=`) per socket.
  - `interimInputTranscription` collapses into CoT/math hallucinations and old-turn replays once a single connection exceeds `~4,000` cumulative tokens (`~140s`) — even in pure Auto-VAD with raw PCM and no `customVocabulary`. Keep `DedicatedTranscribe` pre-warmed fresh rollovers strictly below that cliff (`~2,300` soft / `~3,100` hard tokens, swapping at natural turn boundaries).
  - Pure-music manual-VAD turns return `ACTIVITY_END` without `inputTranscription`; count `ACTIVITY_END`-only empty turns and revert zero-speech failover probes back to Auto-VAD (without gating on `!manualActivityOpen` across the standby handshake) so musical interludes never trap sessions in `[manual-vad]`.
  - Authoritative `inputTranscription` finals with repaired leading words must replace their open turn in-place; never split turns on client-sent `activityEnd` or leading-prefix-only checks (`isDisjointPostActivityUtterance` must check n-gram overlap).
- **Async WebSocket Test Synchronization**: Never call `flushActiveSpeech()` or send single-shot post-rollover audio right after a standby-connect callback + fixed `sleepMs` (standby connects before promotion, and promotion strips premature `FlushEnd`). Synchronize deterministically on observed wire activity (e.g. `conn2SawAudio`) so slower macOS x64 CI runners never flake.
- **Version Bump & Multilingual Changelog Rule**: **Never bump `VERSION` or edit `changelogs/releases.json` / `CHANGELOG.md` unless the user explicitly asks to bump the version or cut a release** (the user may make multiple commits before calling for a release). When the user explicitly requests a release/version bump, bump `VERSION` strictly by scope: **`patch` (`x.y.Z`)** whenever changes consist only of bug fixes, quality/accuracy/performance improvements, or minor tweaks/refinements to existing features (even large internal refactors); **`minor` (`x.Y.0`)** only when significant new user-facing functionality is introduced; **`major` (`X.0.0`)** for breaking changes or major product milestones. Add full 13-locale highlights (`en`, `zh-Hans`, `zh-Hant`, `tr`, `ja`, `ko`, `es`, `fr`, `de`, `ru`, `ar`, `pt`, `it`) to `changelogs/releases.json`, and run `python scripts/bump_version.py --sync-changelog` + `python scripts/bump_version.py --check` before committing. Pushing a new `VERSION` to `main` automatically builds Windows x64 + macOS arm64 + macOS x64 and publishes the GitHub Release & `update-manifest.json`.

## Build, Test & Live QA

- **Windows fast live Win32 GUI smoke QA (~4s on isolated hidden desktop — primary check for UI/app/config fixes)**:
  `Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -RunQaSmoke`
  (Target specific live QA sections with `-QaFilter "hover,settings,caption"`; read `.agents/skills/verify-hoverdict/SKILL.md` before verifying bug fixes.)
- **Windows fast build + core protocol/parser unit tests** (Ninja + PCH; PowerShell 5.1; use `;`, not `&&`):
  `Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -RunTests`
  (Target specific suites in `< 0.2s` with `-TestFilter "SuiteA|SuiteB"`.)
- **Windows full verification + 53-check live UI/VLM/OCR/Caption/leak QA**:
  `Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -RunTests -RunQa`
- **macOS build + unit tests**: `./build.sh --test` (or `./build.sh --core-only --test`)

## Architecture Map (`src/`)

- `common/`: config, JSON (`json_lite.h`), UTF-8/FS utils, structured cancellation (`cancel_signal.h`: `signalCancel`, `ScopedCancelWatch`, `LatestCancelSlot`), i18n (`i18n_en.inc` single source of truth; sorted locale tables in `i18n_zh.cpp`, `i18n_tr.cpp`, `i18n_locales.cpp`).
- `platform/`: OS abstractions (`platform.h`, `mapped_file.h`, `net.h`, `win/win32_window_utils.h`, `win/window_driver_win.h`, `win/pointer_watch_win.h`, `macos/`).
- `dict/`: offline dictionary engines (`hdict`, StarDict, MDX, macOS system dict), lemmatizer, phonetic normalization, downloader/catalog.
- `ocr/`: WinRT/Vision OCR, tokenizer, paragraph layout, CJK glyph look-alike matcher.
- `capture/`: screen/window capture + VLM ROI/region JPEG encoding (`screen_capture.*`).
- `ai/`: prompts (`ai_prompts.cpp`), transport/SSE/JSON (`ai_transport.cpp`), provider connectors (`ai_connectors.cpp`), client orchestration (`ai_client.cpp`), highlight reconciliation & word/dict alignment (`highlight_reconcile.cpp`, `word_alignment.cpp`, `dict_alignment.cpp`), managed `llama-server` & model catalog/manager.
- `input/` & `audio/`: global hotkey state machine + Win32/macOS hooks; TTS engine.
- `app/`: lookup orchestrator, lookup history store, app services, Win32 (`win/main_win.cpp`) & macOS entrypoints.
- `ui/`: shared theme tokens, typography, layout engine, reactive primitives (`reactive_kit.h`: `MemoCell`, `DeadlineTable`, `ReactiveFrameController`), popup placement, dictionary view-model, word-highlight geometry; Win32 D2D UI (`ui/win/` + `ui/win/settings/`); macOS Cocoa UI (`ui/macos/`).
- `qa/win/`: live Windows QA harness (`qa_ui_runner.cpp`, `qa_ocr_vision.cpp`, `qa_helpers.cpp`) invoked via `HoverDict.exe --qa-test <dir>`.

## Enforced Invariants (Rule -> Enforcer)

| Invariant | Enforced By |
| --- | --- |
| No blocking Win32 calls, hardware D3D/D2D, raw `SetTimer`, or raw `VsyncFramePacer` in `src/ui/win/` | `testNonBlockingUiSourceInvariants()` in `tests/test_codebase_invariants.cpp` |
| No short-timeout `WaitForSingleObject(<50ms)` polling in Win32 audio/AI or raw `cancel*->store(true)` bypassing `signalCancel()` | `testNonBlockingUiSourceInvariants()` in `tests/test_codebase_invariants.cpp` |
| No Windows/MSVC headers or APIs in shared `src/` layer | `testCrossPlatformSourceInvariants()` in `tests/test_codebase_invariants.cpp` |
| Non-macOS `.cpp` files stay `<= 1,050` lines (keep modules split cleanly) | `testStructuralCodebaseInvariants()` in `tests/test_codebase_invariants.cpp` |
| Zero unused `StrId` keys in `src/common/i18n_en.inc` | `testStructuralCodebaseInvariants()` in `tests/test_codebase_invariants.cpp` |
| Locale tables sorted strictly by `StrId` enum order | `testI18nFullCatalogInvariants()` in `tests/test_common.cpp` |
| Settings top-level ownership, `WM_PRINT`, UI latency `< 120ms`, GDI/USER/handle/mem budgets | `release/HoverDict.exe --qa-test` (`src/qa/win/qa_ui_runner.cpp`) |
