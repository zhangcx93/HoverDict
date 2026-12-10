# HoverDict macOS Porting & Architecture Guide

This repository is structured so that **~85%+ of HoverDict's codebase is shared, pure C++17** across Windows and macOS, with thin OS-specific backends isolated under `win/` and `macos/` subdirectories.

---

## 1. Codebase Architecture (Shared vs Platform-Specific)

```text
src/
├── platform/                 # Cross-platform OS abstraction contracts (8 headers)
│   ├── platform.h            # Time, dirs (exe/resource/userData/cache), dark mode, locale, NPU, thread init
│   ├── mapped_file.h         # Read-only RAII memory-mapped files (MapViewOfFile / mmap)
│   ├── process.h             # Managed background processes, stdout capture, tar extraction
│   ├── net.h                 # Localhost IPv4/IPv6 port listening probes
│   ├── image_codec.h         # BGRA -> JPEG encoding (WIC / ImageIO)
│   ├── glyph_rasterizer.h    # CJK glyph rasterization (GDI / CoreText)
│   ├── startup_platform.h    # Login startup sync (Registry / LaunchAgent plist)
│   ├── display.h             # Cursor monitor/workArea/DPI & highlight anchor capture
│   ├── win/                  # Windows implementations (*.cpp)
│   └── macos/                # macOS implementations (*.mm / *.cpp)
├── common/                   # 100% shared: config, key_codes, utf8, fs_utils, i18n, json_lite, log, startup, types
├── dict/                     # 100% shared: .hdict, StarDict, MDict (.mdx), lemmatizer, catalog, builder, downloader
├── ocr/                      # Shared: tokenizer, quality, paragraph, sentence_extractor, cjk_glyph_matcher, IOcrEngine
│   ├── win/                  # WinRT OCR (WinrtOcrEngine)
│   └── macos/                # Apple Vision OCR (VisionOcrEngine via VNRecognizeTextRequest)
├── capture/                  # Shared: IScreenCapture, vlm_image_encoder (cursor marker + JPEG)
│   ├── win/                  # DXGI Desktop Duplication + BitBlt + screen context
│   └── macos/                # MacScreenCapture (CGDisplay / ScreenCaptureKit target)
├── input/                    # Shared: hotkey_events, hotkey_state (pure state machine), HotkeyMonitor PIMPL
│   ├── win/                  # Win32 WH_KEYBOARD_LL / WH_MOUSE_LL hooks
│   └── macos/                # CGEventTap implementation
├── audio/                    # Shared: tts_engine.h interface
│   ├── win/                  # WinRT SpeechSynthesizer
│   └── macos/                # AVFoundation AVSpeechSynthesizer
├── ai/                       # Shared: protocol, connectors, client, highlight matcher/reconcile, hardware probe,
│   │                         #         local_runtime, model catalog/manager/downloader
│   ├── win/                  # WinHTTP client
│   └── macos/                # NSURLSession client (sync, SSE streaming, resumable file download)
├── app/                      # Shared: app_types, ui_presenters (IPopupPresenter / IWordHighlightPresenter),
│   │                         #         LookupOrchestrator (capture -> OCR -> dict -> prefetch -> AI pipeline)
│   ├── win/                  # Win32 entry point (main_win.cpp)
│   └── macos/                # AppKit entry point & menu bar scaffold (main_mac.mm)
├── ui/                       # Shared: theme_tokens, typography, layout, popup_layout, word_highlight_core,
│   │                         #         speaker_controller, settings_presets
│   ├── win/                  # Direct2D / DirectWrite / Win32 windows & settings
│   └── macos/                # AppKit NSPanel popup & highlight presenter scaffolds (macos_presenters.mm)
└── qa/win/                   # Windows live GUI QA harness

resources/
├── win/                      # app.rc, icons, manifest
└── macos/                    # Info.plist.in, AppIcon.icns
```

### Automated Cross-Platform Guardrails
`tests/test_ui_core.cpp` includes `testCrossPlatformSourceInvariants()`, which scans every shared directory (`src/common`, `src/dict`, `src/ocr`, `src/ai`, `src/input`, `src/capture`, `src/audio`, `src/app`, `src/ui`, `src/platform`, excluding `win/` and `macos/`) and fails the test suite if any shared file reintroduces `<windows.h>`, Win32 APIs (`CreateFileW`, `GetTickCount64`, `Sleep`, `VK_*`, `WM_APP`), or MSVC-only extensions (`_stricmp`, `_wfsopen`, etc.).

---

## 2. All-in-One Build & Test Workflow

HoverDict provides three consistent entry points backed by the same `CMakeLists.txt` + `CTest` targets (`hoverdict_core`, `HoverDict`, `hoverdict_tests`):

| Task | Cross-Platform Python CLI | Windows PowerShell | macOS / POSIX Shell |
|---|---|---|---|
| Check toolchain & assets | `python3 scripts/dev.py doctor` | `uv run python scripts/dev.py doctor` | `./build.sh --doctor` |
| Build core + run tests only | `python3 scripts/dev.py test --core-only --config Debug` | `.\build.ps1 -CoreOnly -RunTests` | `./build.sh --core-only --config Debug --test` |
| Full Release build + tests | `python3 scripts/dev.py all` | `.\build.ps1 -Config Release -RunTests` | `./build.sh --config Release --test` |
| Clean build | `python3 scripts/dev.py all --clean` | `.\build.ps1 -Clean -RunTests` | `./build.sh --clean --test` |
| CMake Presets | `cmake --preset macos-debug && cmake --build --preset macos-debug && ctest --preset macos-debug` | `cmake --preset windows-release` | `cmake --preset macos-release` |

---

## 3. Day-1 Bring-Up on a Real Mac

### Prerequisites
```bash
xcode-select --install
brew install cmake ninja
```

### Step 1: Verify Core Library + All Unit Tests First
Build and test `hoverdict_core` + `hoverdict_tests` without UI distractions:
```bash
./build.sh --doctor
./build.sh --core-only --config Debug --test
```
This compiles and tests:
- All shared common/dict/OCR/AI/hotkey/layout/orchestrator modules under Apple Clang (`-std=c++17 -Wall -Wextra`)
- All `src/platform/macos/*` backends (`MappedFile`, `ManagedProcess`, `net_mac`, `image_codec_mac`, `glyph_rasterizer_mac`, `startup_mac`, `display_mac`, `platform_mac`)
- `src/ai/macos/http_client_mac.mm` (tested live against the cross-platform POSIX `LoopbackMockServer`)
- `src/input/macos/hotkey_monitor_mac.mm`

### Step 2: Build & Run the macOS App Bundle Scaffold
```bash
./build.sh --config Debug --test
open build/macos-debug/HoverDict.app --args --preview
```
To view stdout/stderr logs live during development, launch the bundle binary directly from Terminal:
```bash
./build/macos-debug/HoverDict.app/Contents/MacOS/HoverDict --preview
```

### Step 3: Grant macOS Permissions (During Dev)
When running from Terminal (or running `HoverDict.app` directly), grant:
1. **System Settings → Privacy & Security → Screen & System Audio Recording** (for screen capture around cursor)
2. **System Settings → Privacy & Security → Accessibility** and **Input Monitoring** (for global `CGEventTap` hold-to-lookup hotkey detection)

---

## 4. Storage Paths: Windows Portable vs macOS Bundle

- **Windows**: Portable layout — `exeDir == resourceDir == userDataDir`, so `release/config.json`, `release/dicts/`, `release/models/`, and `release/runtime/llama-server.exe` stay co-located beside `HoverDict.exe`.
- **macOS**: Signed `.app` bundles are read-only, so `platform_mac.mm` separates:
  - **Resources** (`getResourceDirUtf8()`): `HoverDict.app/Contents/Resources` (bundled `dicts/`, `runtime/llama-server`)
  - **User Data** (`getUserDataDirUtf8()`): `~/Library/Application Support/HoverDict` (`config.json`, downloaded dicts/models)
  - **Cache** (`getAppCacheDirUtf8()`): `~/Library/Caches/HoverDict` (`hoverdict.log`, CJK glyph template cache)
  - Set `HOVERDICT_PORTABLE=1` in the environment during local development to force all paths next to the executable if desired.

---

## 5. Prioritized macOS Development Checklist (Next Session)

1. **Green Core & Tests (`hoverdict_core` + `hoverdict_tests`)**
   - Resolve any Apple Clang warnings or Objective-C++ edge cases in `src/platform/macos/*`, `src/ai/macos/http_client_mac.mm`, and `src/input/macos/hotkey_monitor_mac.mm`.
   - Verify SSE streaming chunk latency in `http_client_mac.mm` against a local `llama-server` or mock streaming server.
2. **Coordinate System & Retina Scaling Audit**
   - Quartz (`CGEvent`, `CGDisplayBounds`) uses **global points** with top-left primary origin; `AppKit` (`NSScreen`, `NSWindow`) uses **global points** with bottom-left primary origin; `CGImage` pixels are scaled by `backingScaleFactor` (2× on Retina).
   - Verify end-to-end consistency across `display_mac.mm` → `hotkey_monitor_mac.mm` → `screen_capture_mac.mm` → `vision_ocr.mm` → `macos_presenters.mm` on both built-in Retina and external multi-monitor setups.
3. **Upgrade Screen Capture to ScreenCaptureKit**
   - `screen_capture_mac.mm` currently uses `CGDisplayCreateImageForRect` as a compiling baseline, which Apple deprecated in macOS 14 and removed in the macOS 15 SDK.
   - Replace with `ScreenCaptureKit` (`SCScreenshotManager` on macOS 14+ / `SCStream` single-frame fallback on macOS 13), keeping `IScreenCapture` unchanged.
4. **Hotkey UX & Permissions Onboarding**
   - Verify `CGEventTap` hold-to-lookup, Escape/click-outside dismiss, and region drag-to-translate on macOS.
   - Consider macOS-friendly fresh-install shortcut default (e.g., `Option+Shift` or `Cmd+Option`, already parsed by `config.cpp` via `cmd`/`opt` aliases) without changing Windows defaults (`Ctrl+Shift+Alt`).
   - Add `AXIsProcessTrustedWithOptions` / `CGPreflightScreenCaptureAccess` checks in onboarding UI.
5. **Native macOS UI Implementation (AppKit / SwiftUI)**
   - Replace the minimal scaffold in `src/ui/macos/macos_presenters.mm` with full native presenters reusing shared `theme_tokens.h`, `typography.h`, `layout.h`, `popup_layout.h`, `word_highlight_core.h`, and `speaker_controller.h`:
     - **Floating `NSPanel` Popup**: smooth cubic ease-out height expansion, scrollable AI section, highlighted translation spans, headword/sentence TTS speaker buttons, pin toggle.
     - **Word Highlight Overlay**: click-through borderless `NSWindow` (`ignoresMouseEvents = YES`) tracking the hovered word using `word_highlight_core.h`.
     - **Region Selection Overlay**: translucent full-display drag box for paragraph translation.
     - **Menu Bar (`NSStatusItem`) + Main / Settings / Onboarding Windows**: bind directly to shared `AppConfig`, `DictManager`, `ModelManager`, `LocalRuntimeManager`, and `i18n.h`.
6. **Local Metal LLM Runtime & Packaging**
   - Bundle Apple Silicon Metal-enabled `llama-server` into `HoverDict.app/Contents/Resources/runtime/llama-server` and `ecdict.hdict` into `Resources/dicts/ecdict.hdict`.
   - Verify `LocalRuntimeManager` startup, `-ngl 99` Metal offload, and clean shutdown on app termination.
   - Add code signing (`codesign`), notarization (`notarytool`), and `.dmg` packaging script.
