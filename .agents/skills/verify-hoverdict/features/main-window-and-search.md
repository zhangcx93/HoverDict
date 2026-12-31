# Main Window, Search & History

## Preconditions

- Any running `HoverDict.exe` process is terminated so `release/HoverDict.exe` is up to date.
- Offline dictionaries are present under `release/dictionaries/`.

## Actions

1. Run behavioral history, theme/layout, and dictionary view-model tests:
   ```powershell
   Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -TestFilter "History,DictCard,ThemeTypography,UiSource"
   ```
2. Run live `MainWindow`, startup anti-freeze, and cross-monitor DPI QA:
   ```powershell
   .\build.ps1 -RunQaSmoke -QaFilter "startup,main,dpi"
   ```

## Expected Outcomes

- Startup completes in `< 300ms` with hook installation on a dedicated background thread (`hookTid != uiTid`), and UI/DWM ping latency stays `< 120ms` while windows open and render.
- `MainWindow` renders Home (`qa_9_main_home.png`), word lookup (`qa_10_main_word.png`), and sentence translation (`qa_11_main_sentence.png`) cleanly without clipped text or blank Direct2D surfaces.
- Cross-monitor `WM_DPICHANGED` (`200% -> 100%`) honors the suggested outer rect without stale `WM_GETMINMAXINFO` clamping, and custom titlebar `WM_NCHITTEST` returns `HTCAPTION`, `HTMINBUTTON`, `HTMAXBUTTON`, and `HTCLOSE` at exact scaled coordinates.

## Edge Cases

- Rapid display/HDR/DPI invalidation (`capture.invalidate()` + `handleDisplayOrThemeChange()`) must keep `MainWindow` visible and responsive.
- History rail UI updates (`HistoryUiSyncGate`) must defer while `PopupWindow` or `WordHighlightOverlay` is actively visible so hover lookups never stutter.
