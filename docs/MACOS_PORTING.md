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
│   ├── display.h             # Cursor monitor/workArea/DPI/backingScale & highlight anchor capture
│   ├── win/                  # Windows implementations (*.cpp)
│   └── macos/                # macOS implementations (*.mm / *.cpp)
├── common/                   # 100% shared: config, key_codes, utf8, fs_utils, i18n, json_lite, log, startup, types
├── dict/                     # 100% shared: .hdict, StarDict, MDict (.mdx), lemmatizer, catalog, builder, downloader
├── ocr/                      # Shared: tokenizer, quality, paragraph, sentence_extractor, cjk_glyph_matcher, IOcrEngine
│   ├── win/                  # WinRT OCR (WinrtOcrEngine)
│   └── macos/                # Apple Vision OCR (VisionOcrEngine via VNRecognizeTextRequest + per-char CJK boxes)
├── capture/                  # Shared: IScreenCapture, vlm_image_encoder (cursor marker + JPEG, Retina pixelScale-aware)
│   ├── win/                  # DXGI Desktop Duplication + BitBlt + screen context
│   └── macos/                # MacScreenCapture (ScreenCaptureKit SCScreenshotManager / macOS 13 SCStream fallback)
├── input/                    # Shared: hotkey_events, hotkey_state (pure state machine), HotkeyMonitor PIMPL
│   ├── win/                  # Win32 WH_KEYBOARD_LL / WH_MOUSE_LL hooks
│   └── macos/                # CGEventTap implementation
├── audio/                    # Shared: tts_engine.h interface
│   ├── win/                  # WinRT SpeechSynthesizer
│   └── macos/                # AVFoundation AVSpeechSynthesizer
├── ai/                       # Shared: protocol, connectors, client, highlight matcher/reconcile, hardware probe (Metal MTL0),
│   │                         #         local_runtime, model catalog/manager/downloader
│   ├── win/                  # WinHTTP pooled client
│   └── macos/                # Pooled NSURLSession client (sync, SSE streaming, stale-socket retry, resumable download)
├── app/                      # Shared: app_types, ui_presenters (IPopupPresenter / IWordHighlightPresenter),
│   │                         #         LookupOrchestrator (capture -> OCR -> dict -> prefetch -> AI pipeline)
│   ├── win/                  # Win32 entry point (main_win.cpp)
│   └── macos/                # Full AppKit controller & menu bar app (main_mac.mm)
├── ui/                       # Shared: theme_tokens, typography, layout, popup_layout, word_highlight_core,
│   │                         #         speaker_controller, settings_presets
│   ├── win/                  # Direct2D / DirectWrite / Win32 windows & settings
│   └── macos/                # Native AppKit & CoreGraphics UI:
│                             #   macos_popup_panel.mm       (NSPanel floating popup, animations, alignment hover, streaming)
│                             #   macos_word_highlight.mm    (Click-through organic chisel-tip highlighter overlay)
│                             #   macos_region_overlay.mm    (Mouse-drag box & multi-monitor crosshair snip mode)
│                             #   macos_main_window.mm       (Search/translate window, hover sandbox, quick examples)
│                             #   macos_settings_window.mm   (4-tab Settings: AI Setup, Model Library, General, Dictionaries)
│                             #   macos_onboarding_window.mm (4-step setup & live macOS Permissions wizard)
└── qa/win/                   # Windows live GUI QA harness

resources/
├── win/                      # app.rc, icons, manifest
└── macos/                    # Info.plist.in, AppIcon.icns, entitlements.plist
```

### Automated Cross-Platform Guardrails
`tests/test_ui_core.cpp` includes `testCrossPlatformSourceInvariants()`, which scans every shared directory (`src/common`, `src/dict`, `src/ocr`, `src/ai`, `src/input`, `src/capture`, `src/audio`, `src/app`, `src/ui`, `src/platform`, excluding `win/` and `macos/`) and fails the test suite if any shared file reintroduces `<windows.h>`, Win32 APIs (`CreateFileW`, `GetTickCount64`, `Sleep`, `VK_*`, `WM_APP`), or MSVC-only extensions (`_stricmp`, `_wfsopen`, etc.).

---

## 2. Coordinate System & Retina Scaling Model

On macOS, Quartz (`CGEventGetLocation`, `CGDisplayBounds`, `SCDisplay.frame`, `kCGWindowBounds`) uses **global top-left points** (`1 pt == 1 DIP`), while AppKit (`NSScreen`, `NSWindow`) uses **global bottom-left points**, and Retina displays render at `backingScaleFactor` (2× on built-in Retina).

HoverDict keeps all multi-monitor and Retina math unified and exact:
- **Screen / UI Space**: `display_mac.mm` reports `monitorRect`, `workRect`, and `cursor` in global top-left points with `dpi = 96` (`1 screen unit == 1 DIP`), eliminating monitor-seam discontinuities across mixed 2× Retina + 1× external setups.
- **Full-Resolution Retina Capture**: `MacScreenCapture` captures native Retina pixels via `ScreenCaptureKit` (`width = roi.width * backingScale`, `height = roi.height * backingScale`) and records `CapturedImage::pixelScale = backingScale`.
- **Pixel-Scale-Aware Pipeline**: `VisionOcrEngine`, `vlm_image_encoder.cpp`, `word_highlight_core.cpp`, `cjk_glyph_matcher.cpp`, and `lookup_orchestrator.cpp` honor `CapturedImage::pixelScale` (always `1.0f` on Windows) so OCR, VLM cursor markers, CJK glyph matching, and word backdrop sampling operate at full native 2× Retina sharpness while emitting global point rectangles.

---

## 3. Build, Test & Packaging Workflow on macOS

### Prerequisites
```bash
xcode-select --install
brew install cmake ninja
# Optional: install Metal-enabled llama-server for Built-in Local AI
brew install llama.cpp
```

### Build & Run Unit Tests
```bash
# Check toolchain & environment
./build.sh --doctor

# Build shared core library + macOS backends + run full CTest suite
./build.sh --core-only --config Debug --test

# Full Release HoverDict.app build + unit tests
./build.sh --config Release --test

# Launch HoverDict.app (or preview popup card directly)
open build/macos-release/HoverDict.app
./build/macos-release/HoverDict.app/Contents/MacOS/HoverDict --preview
```

### Code Signing, Notarization & `.dmg` Packaging
```bash
# Local ad-hoc signed HoverDict.app + .dmg in ./dist/
./scripts/package_macos.sh

# Bundle Metal llama-server & offline ecdict.hdict into HoverDict.app/Contents/Resources/
./scripts/package_macos.sh \
  --llama-server /opt/homebrew/bin/llama-server \
  --ecdict ./dicts/ecdict.hdict

# Production Developer ID signing + Apple notarization & stapling
./scripts/package_macos.sh \
  --sign "Developer ID Application: Your Name (TEAMID)" \
  --notarize-profile AC_NOTARY_PROFILE
```

### macOS Runtime Permissions & Default Shortcuts
- **Fresh-install shortcuts on macOS**: `Option + Shift` (hold 200 ms) for hover lookup; `Option + Shift + Q` for crosshair paragraph snip (configurable in **Settings → General**).
- **Permissions**: Granted interactively via the built-in **Setup & Permissions** onboarding wizard (or **System Settings → Privacy & Security**):
  1. **Screen & System Audio Recording** (`ScreenCaptureKit` capture around cursor, excluding HoverDict's own windows).
  2. **Accessibility** & **Input Monitoring** (global `CGEventTap` hold-to-lookup & dismiss).

---

## 4. Storage Paths: Windows Portable vs macOS Bundle

- **Windows**: Portable layout — `exeDir == resourceDir == userDataDir`.
- **macOS**: Signed `.app` bundles are read-only, so `platform_mac.mm` separates:
  - **Resources** (`getResourceDirUtf8()`): `HoverDict.app/Contents/Resources` (bundled `dicts/`, `runtime/llama-server`)
  - **User Data** (`getUserDataDirUtf8()`): `~/Library/Application Support/HoverDict` (`config.json`, downloaded dicts/models)
  - **Cache** (`getAppCacheDirUtf8()`): `~/Library/Caches/HoverDict` (`hoverdict.log`, CJK glyph template cache)
  - Set `HOVERDICT_PORTABLE=1` in the environment during local development to force all paths next to the executable if desired.

---

## 5. Completed macOS Migration Checklist

- [x] **Green Core & Tests (`hoverdict_core` + `hoverdict_tests`)**: Zero Apple Clang warnings, persistent pooled `NSURLSession` with normalized error mapping, keep-alive stale-socket retry, and low-latency SSE streaming.
- [x] **Coordinate System & Retina Scaling Audit**: Unified global top-left point space (`dpi = 96`) + `CapturedImage::pixelScale` full Retina capture across `display_mac.mm`, `hotkey_monitor_mac.mm`, `screen_capture_mac.mm`, `vision_ocr.mm`, `vlm_image_encoder.cpp`, `word_highlight_core`, and all AppKit presenters.
- [x] **ScreenCaptureKit Capture Backend**: `SCScreenshotManager` (macOS 14+) + `SCStream` single-frame fallback (macOS 13), excluding HoverDict's own app windows cleanly and collecting `CGWindowListCopyWindowInfo` window context.
- [x] **Hotkey UX & Permissions Onboarding**: `CGEventTap` hold/prefetch/dismiss/wheel/region drag, macOS-friendly fresh-install defaults (`Option + Shift` / `Option + Shift + Q`), and live-polled `CGPreflightScreenCaptureAccess` + `AXIsProcessTrusted` onboarding wizard.
- [x] **Native macOS UI (AppKit + CoreGraphics)**: Floating non-activating `NSPanel` popup (cubic ease-out expansion, colored POS pills, clickable lemma chip, bidirectional alignment hover + click-to-speak, TTS pulsing waves, pin toggle, streaming paragraph card), click-through organic chisel-tip word highlighter overlay, multi-monitor region selection & crosshair snip overlay, menu bar `NSStatusItem`, Main Window, 4-tab Settings Window, and Onboarding Window.
- [x] **Local Metal LLM Runtime & Packaging**: Apple Silicon `MTL0` Metal GPU detection + `-ngl 99` offload + Homebrew `llama-server` fallback + clean child process teardown + `scripts/package_macos.sh` (`codesign`, `notarytool`, `.dmg`).
