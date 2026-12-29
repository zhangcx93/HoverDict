# Contributing to HoverDict

Thanks for your interest in contributing to HoverDict! HoverDict is a native C++17 / Objective-C++ desktop application built with zero Electron or web-view overhead.

## Prerequisites

- **Windows 10 / 11 (x64)**:
  - Visual Studio 2022 (or Build Tools) with **Desktop development with C++** and Windows 10/11 SDK
  - CMake 3.16+ and Windows PowerShell 5.1+
- **macOS 13.0+ (Apple Silicon `arm64` or Intel `x64`)**:
  - Xcode Command Line Tools (`xcode-select --install`)
  - CMake 3.16+ (`ninja` optional, used automatically when installed)

## Build & Test in 2 Commands

### Windows (PowerShell)

```powershell
git clone https://github.com/zhangcx93/HoverDict.git
cd HoverDict
.\build.ps1 -RunTests
```

To also run the automated live Win32 UI, OCR, latency (`< 120ms`), and handle/GDI leak QA suite:

```powershell
.\build.ps1 -RunTests -RunQa
```

### macOS

```bash
git clone https://github.com/zhangcx93/HoverDict.git && cd HoverDict
./build.sh --test
```

Use `./build.sh --doctor` to verify toolchain prerequisites, or `./build.sh --core-only --test` for headless core/unit test builds.

## Repository & Module Map (`src/`)

| Directory | Responsibility |
| --- | --- |
| `src/common/` | Config serialization, lightweight JSON (`json_lite.h`), UTF-8/FS utilities, updater, and 13-locale i18n (`i18n_en.inc` + locale tables). |
| `src/platform/` | OS abstraction boundary (`platform.h`, `mapped_file.h`, `net.h`, `process.h`) with `win/` and `macos/` implementations. |
| `src/dict/` | Memory-mapped offline dictionary engines (`.hdict`, StarDict, MDX, macOS `DictionaryServices`), lemmatizer, phonetic normalizer, and catalog downloader. |
| `src/ocr/` | Native OS text pickup & OCR (UI Automation / Accessibility + WinRT / Apple Vision OCR), tokenizer, paragraph clustering, and CJK glyph matching. |
| `src/capture/` | Multi-monitor DPI-aware screen/window capture (DXGI/GDI on Windows, ScreenCaptureKit/CoreGraphics on macOS) and VLM ROI JPEG encoding. |
| `src/ai/` | Prompting, streaming SSE/JSON parser, cloud & local connectors, highlight/word alignment, managed `llama-server` lifecycle, and GGUF model catalog. |
| `src/caption/` | Real-time Live Caption pipeline: VAD chunking, local `llama-server` speech streaming, cloud WebSocket sessions, and bilingual stream reconciliation. |
| `src/audio/` | System loopback & microphone audio capture plus pronunciation TTS (OS voices, local neural GGUF TTS, and cached cloud TTS). |
| `src/input/` | Non-blocking global hotkey, mouse-drag snip, and Precision Touchpad / Mac trackpad lookup state machines and OS hooks. |
| `src/ui/` | Shared layout, theme tokens, typography, and view-models; native Direct2D/DirectWrite UI (`ui/win/`) and Cocoa/CoreGraphics UI (`ui/macos/`). |
| `src/app/` | Lookup orchestrator, history store, background worker services, and platform entrypoints (`app/win/`, `app/macos/`). |
| `src/qa/` & `tests/` | Automated live Win32 UI/OCR/leak QA runner (`HoverDict.exe --qa-test`) and cross-platform CTest unit & invariant suites. |

## Enforced Codebase Invariants

HoverDict's CTest suite (`tests/test_codebase_invariants.cpp` and `tests/test_common.cpp`) enforces architectural invariants automatically on every test run:

1. **OS-Neutral Shared Layer**: Shared files in `src/` (outside `win/` and `macos/` subdirectories) must never include Windows/MSVC (`<windows.h>`, `<winhttp.h>`, `<d2d1.h>`) or macOS headers directly. Route OS calls through `src/platform/`, and check all `src/**/*.mm` callers whenever modifying shared header signatures.
2. **Non-Blocking UI & Input Hooks**: Never run synchronous sleeps, `WaitForSingleObject`, synchronous disk scans, config persistence, detached threads, or hardware D3D/DXGI device creation on UI threads or input hooks. Win32 GDI-backed UI targets must go through `ui::createUiDCRenderTarget`; macOS animations must use `macui::MacDisplayFramePacer` rather than hardcoded 60 Hz timers.
3. **Clean Module Size Ceilings**: Every non-macOS `.cpp` file and every `tests/*.{cpp,h}` file must stay `<= 1,050` lines (top-level `test*()` functions `<= 350` lines). Keep modules cohesive and delete dead code rather than adding parallel wrappers.
4. **13-Locale i18n Integrity**: `src/common/i18n_en.inc` is the single source of truth with zero unused `StrId` keys. All locale tables (`i18n_zh.cpp`, `i18n_tr.cpp`, `i18n_locales.cpp`) must remain strictly sorted by `StrId` enum order with matching `{0}`/`{1}`/`{2}` placeholders across all 13 UI languages (`en`, `zh-Hans`, `zh-Hant`, `tr`, `ja`, `ko`, `es`, `fr`, `de`, `ru`, `ar`, `pt`, `it`).
5. **Deterministic Offline Unit Tests**: Unit tests under `tests/` must run fast and deterministically without opening real network sockets (use `tests/test_net_mocks.h`) or relying on fixed-sleep race windows in async WebSocket tests.
6. **Empirical Streaming & ASR Debugging**: For Live Caption or streaming AI issues, diagnose root protocol/state-machine causes from raw wire traces (`onWireTrace`) and verify across multi-minute real audio rather than adding downstream text-filter band-aids.

## Code Style & Conventions

- **Standard**: Modern C++17 (and Objective-C++17 in `src/**/macos/*.mm`) with RAII ownership and zero third-party GUI frameworks.
- **Formatting & Encoding**: 4-space indentation, UTF-8 without BOM, LF line endings for POSIX/macOS files (`*.sh`, `*.py`, `*.mm`), and clean header boundaries (`#pragma once`).
- **Paths & Strings**: Keep internal strings UTF-8 (`std::string`); convert to UTF-16 (`utf8ToWide` / `fsPathFromUtf8`) only at Win32 API boundaries inside `src/**/win/`.

## Pull Request Guidelines

- Keep pull requests focused on a single bug fix, refactor, or feature.
- Run `.\build.ps1 -RunTests` (Windows) or `./build.sh --test` (macOS) locally and ensure all tests pass before opening a PR.
- For Win32 UI, rendering, or hotkey changes, also run `.\build.ps1 -RunTests -RunQa` to verify zero GDI/USER handle leaks and `< 120ms` UI responsiveness.
- **Do not** bump `VERSION` or edit `CHANGELOG.md` / `changelogs/releases.json` in contributor PRs; release versioning and 13-locale release notes are cut separately by maintainers.
- By submitting a contribution, you agree that your contribution is licensed under the project's [MIT License](LICENSE).
