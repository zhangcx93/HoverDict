# Follow-up Note for Windows: Cross-Monitor Drag & `WM_DPICHANGED`

> Context: While investigating and fixing the macOS cross-monitor drag jump (`HoverDictStandardWindow` in `src/ui/macos/macos_ui_common.mm`), we audited the Win32 window message loops and spotted a separate cross-monitor DPI scaling bug on Windows. Leaving this note here to verify and fix directly on the Windows machine (with Windows build + QA). Delete this file once fixed.

## What Was Found

### 1. Stale `dpiScale_` during `WM_DPICHANGED` -> `WM_GETMINMAXINFO` / `WM_NCCALCSIZE`
In all four Win32 top-level windows, `WM_DPICHANGED` calls `ui::applySuggestedDpiRect(hwnd_, lParam)` (`SetWindowPos`) **before** updating `dpiScale_`:

- `src/ui/win/main_window.cpp`
  - `WM_GETMINMAXINFO` (around lines 690–695): computes `ptMinTrackSize = { 600 * dpiScale_, 440 * dpiScale_ }`.
  - `WM_DPICHANGED` (around lines 701–705): calls `ui::applySuggestedDpiRect(hwnd_, lParam)` before `updateSearchEditFontAndLayout()` / `render()` refreshes `dpiScale_`.
- `src/ui/win/settings/settings_window.cpp`
  - `WM_GETMINMAXINFO` (around lines 473–479): computes `ptMinTrackSize = { 680 * sc, 540 * sc }` using `dpiScale_`.
  - `WM_DPICHANGED` (around lines 486–489): calls `ui::applySuggestedDpiRect(hwnd_, lParam)` before `relayoutAndRepaint()` refreshes `dpiScale_`.
- `src/ui/win/onboarding_window.cpp`
  - `WM_DPICHANGED` (around lines 371–374): calls `ui::applySuggestedDpiRect(hwnd_, lParam)` and `InvalidateRect(...)`, and **`dpiScale_` is never refreshed after `create()`** (line 76).
- `src/ui/win/settings/native_modal_dialog.cpp`
  - `WM_DPICHANGED` (around lines 217–220): calls `ui::applySuggestedDpiRect(hwnd_, lParam)` before `relayoutAndRepaint()` refreshes `dpiScale_`.

### Why This Matters During Mixed-DPI Cross-Monitor Drags
`SetWindowPos` inside `ui::applySuggestedDpiRect(hwnd_, lParam)` synchronously dispatches `WM_GETMINMAXINFO` and `WM_NCCALCSIZE`:
- When dragging from a higher-DPI monitor (e.g., 150% / 200%) to a lower-DPI monitor (e.g., 100%), `WM_GETMINMAXINFO` still uses the **old** monitor's larger `dpiScale_`, clamping the suggested resized rect to the old monitor's larger minimum track size (which can cause sudden size/position drift relative to the cursor).
- `chrome_.handleMessage(...)` (`src/ui/win/window_chrome.cpp`) also consumes `dpiScale_` during `WM_NCCALCSIZE` / `WM_NCHITTEST`.

## Suggested Fix & Checks on Windows
1. At the start of `WM_DPICHANGED` in `main_window.cpp`, `settings_window.cpp`, `onboarding_window.cpp`, and `native_modal_dialog.cpp` (before `ui::applySuggestedDpiRect`), update `dpiScale_`:
   ```cpp
   if (const UINT newDpi = HIWORD(wParam); newDpi > 0) {
       dpiScale_ = std::max(1.0f, static_cast<float>(newDpi) / 96.0f);
   }
   ```
2. In `WM_GETMINMAXINFO`, also consider querying `GetDpiForWindow(hwnd_)` (or ensuring `dpiScale_` is already updated) so the minimum track size always matches the target monitor's DPI.
3. Also test live dragging Main UI, Settings, and Onboarding across monitors with different DPI scales (e.g., 150%/200% ↔ 100%) to verify whether custom caption hit-testing / `WM_NCHITTEST` in `src/ui/win/window_chrome.cpp` exhibits any cursor offset mid-drag.
4. Build and run full Windows verification:
   ```powershell
   Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -RunTests -RunQa
   ```
5. Remove this note file (`docs/windows_cross_monitor_dpi_note.md`) after the Windows fix is verified.
