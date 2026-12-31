---
name: verify-hoverdict
description: Mandatory verification workflow whenever fixing bugs or modifying HoverDict UI, Settings/Onboarding, config persistence, hover lookup, OCR, TTS, or Live Caption. Drives the real HoverDict desktop app on an isolated hidden desktop (-RunQaSmoke / -QaFilter) instead of adding bloated unit tests.
---

# Verify HoverDict

Follow `pstack` (`prove-it-works` + `test-behavior-not-implementation` + `subtract-before-you-add`):
- **Ask what can actually fail**: A test only earns its keep if it fails when user-visible behavior breaks and stays green when internals are refactored. Never extract trivial struct-copy/getter/plumbing helpers into `hoverdict_core` just to write an isolated unit test for a UI or app-wiring bug, and never mock the boundary where the bug lives.
- **Verify at the real boundary**: Prove UI, window lifecycle, Settings/Onboarding, config persistence, OCR, popup, and overlay changes by driving the real `HoverDict.exe` desktop app (`-RunQaSmoke` / `-QaFilter`) and inspecting its report + rendered PNG screenshots. Do not add redundant unit tests for behavior already proven in live QA.
- **Keep unit tests for genuine algorithmic/protocol boundaries**: Reserve `tests/` for pure cross-platform parsers, wire protocols, and state machines whose combinatorial/malformed-input/timing edge cases cannot practically be exercised via UI—and update or replace superseded cases rather than stacking per-bug regression blocks.

Read [features/README.md](features/README.md) for feature-specific end-to-end verification playbooks.

## Launch

Always terminate any running `HoverDict.exe` first so `release/HoverDict.exe` is never locked or stale:

```powershell
# Fast (~2-3s) real Win32 GUI smoke verification on an isolated hidden desktop (CreateDesktopW):
Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -RunQaSmoke

# Targeted section verification (tags: startup, main, hover, settings, dpi, popup, ocr, caption, leak):
Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -QaFilter "hover,settings"

# Targeted behavioral unit suite(s) (< 1s):
Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -TestFilter "CjkGlyph|AiTransport"

# Full pre-ship verification (all behavioral suites + 53-check live UI/VLM/OCR/Caption/leak QA):
Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -RunTests -RunQa
```

## Doctor

Before trusting any QA run, confirm:
1. `build/HoverDict.exe` and `release/HoverDict.exe` have matching file size and recent `LastWriteTime` (proving no stale binary ran due to a file lock).
2. `build/qa_out/qa_report.txt` exists, was freshly written, and contains zero `[FAIL]` lines.
3. For full `-RunQa` runs that exercise local VLM checks (`vlm`, `ocr`), confirm `release/models/` has an installed GGUF VLM model so `llama-server.exe` reaches `[PASS] Local llama-server health & async ready status`.

## Drive

`HoverDict.exe --qa-test <outDir>` automatically spawns a child process on an isolated Windows desktop (`winsta0\HoverDict_QA_<pid>` via `CreateDesktopW`), so real `ScreenCapture`, `WinrtOcrEngine`, `SendMessageW` mouse/wheel/DPI events, `PrintWindow` / `WM_PRINT`, and topmost overlays (`PopupWindow`, `WordHighlightOverlay`, `CaptionWindow`, `DropdownOverlay`) execute against real Win32 HWNDs without stealing focus or moving the user's physical cursor.

- `--qa-smoke`: Skips 35s `llama-server` GGUF boot and 300-popup leak stress loop; runs startup latency, hook thread isolation, dictionary load, UI/DWM `< 120ms` anti-freeze watchdog, `MainWindow` search, live `LookupOrchestrator::onHoldTriggeredAt` hover lookup (`ScreenCapture` -> `WinRT OCR` -> `DictManager` -> `PopupWindow` + `WordHighlightOverlay`), live `SettingsWindow` `DropdownOverlay` HWND mouse-click + dirty Save & Apply, cross-monitor `WM_DPICHANGED`, and `PopupWindow` streaming/sense-reel/alignment checks in ~2–3 seconds.
- `--qa-filter=<csv>`: Comma- or pipe-separated section filter (`startup`, `main`, `hover`, `settings`, `dpi`, `popup`, `ocr`, `caption`, `leak`, or `all`).

## Evidence

Never rely on exit code `0` alone for UI or rendering changes:
1. Read `build/qa_out/qa_report.txt` and check measured metrics (`maxUiPing`, `maxDwmFrame`, `dGDI`, `dUSER`, `dHandles`, `dMemTot`, DPI dimensions, alignment counts).
2. Visually inspect the generated PNG screenshots in `build/qa_out/` using `read_file` on the relevant PNGs:
   - `qa_smoke_hover_popup.png` — live end-to-end hover lookup popup card
   - `qa_smoke_settings_dropdown.png` — live `SettingsWindow` with open `DropdownOverlay` child HWND
   - `qa_9_main_home.png`, `qa_10_main_word.png`, `qa_11_main_sentence.png` — `MainWindow` states
   - `qa_8_settings_light.png`, `qa_16b_settings_cloud_gemini_dark.png`, `qa_16b2_settings_cloud_bailian_dark.png` — `SettingsWindow` light/dark & official cloud modes
   - `qa_40_para_stream_dark.png`, `qa_42_align_hover_dark.png`, `qa_44_sense_reel_collapsed_dark.png` — `PopupWindow` streaming, bilingual word alignment, and sense reel
   - `qa_cap_*.png` (when `caption` runs) — `CaptionWindow` opaque/transparent glass, toolbar, and 60-FPS feed

## Cleanup

1. Ensure no stray `HoverDict.exe` or orphaned `llama-server.exe` test processes remain if a run was interrupted:
   ```powershell
   Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force
   ```
2. Do not commit `build/` artifacts or temporary scratch captures.

## Helpers

- `src/qa/win/qa_ui_runner.cpp` — Top-level `--qa-test` / `--qa-smoke` / `--qa-filter` orchestrator, UI/DWM anti-freeze watchdog, cross-monitor `WM_DPICHANGED` harness, and 300-popup steady-state GDI/USER/handle/memory leak gate.
- `src/qa/win/qa_helpers.{h,cpp}` — `qa::TextWindow` (real topmost GDI text window with sub-word pixel measurement), `saveHwndToPng`, `runHoverLookupForQa`, and `runLiveInteractionSmokeQa`.
- `src/qa/win/qa_ocr_vision.cpp` — Multilingual ClearType/CJK/RTL OCR + local VLM + `WordHighlightOverlay` pixel-bounds & content-loss verification.
- `src/qa/win/qa_caption.cpp` & `src/qa/win/qa_caption_live.cpp` — Live Caption overlay layout, transparent glass styles, drag/resize, 60-FPS focal-point continuity, and live streaming caption QA.
