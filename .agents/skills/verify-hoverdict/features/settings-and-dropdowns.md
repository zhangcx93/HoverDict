# Settings, Official Cloud Modes & Dropdowns

## Preconditions

- Any running `HoverDict.exe` process is stopped before building.
- All `StrId` keys in `src/common/i18n_en.inc` are referenced in production code and locale tables remain strictly sorted by `StrId` enum order.

## Actions

1. Run config migration, official cloud presets, TTS voice catalog, and i18n/structural invariants:
   ```powershell
   Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -TestFilter "Structural,I18n,Config,OfficialCloud,Tts"
   ```
2. Run fast live `SettingsWindow` + `DropdownOverlay` HWND mouse-click + DPI smoke QA:
   ```powershell
   .\build.ps1 -RunQaSmoke -QaFilter "settings,dpi"
   ```
3. When modifying tab layouts, localization strings, or modal dialogs (`ModelLibraryDialog`, `DictCatalogDialog`), run the full localized Settings & Onboarding capture suite:
   ```powershell
   .\build.ps1 -QaFilter "settings,dpi"
   ```

## Expected Outcomes

- `SettingsWindow` opens as an independent top-level window (`GW_OWNER == nullptr`), starts clean (`!hasPendingChanges()`), ignores no-op Save clicks, enables Save & Apply when a control changes, and stays open with `hasPendingChanges() == false` after saving.
- Opening `DropdownOverlay` creates a visible `WS_CHILD | WS_CLIPSIBLINGS` top-Z-order child HWND that overlaps sibling native `EDIT` controls (`edCloudApiKey_` remains visible underneath without flicker), highlights rows on `WM_MOUSEMOVE` (`qa_smoke_settings_dropdown.png`), selects the clicked option on `WM_LBUTTONUP`, closes the overlay, and marks the draft dirty.
- Switching across Gemini Official, Bailian Official, OpenAI Official, and Custom Cloud modes preserves each provider's API key, translation option, and TTS voice/speed/style/pitch independently (`isCurrentTabLayoutCleanForQa() == true`).

## Edge Cases

- Cross-monitor `WM_DPICHANGED` (`150% -> 100%`) on both `SettingsWindow` and `ModelLibraryDialog` must resize smoothly without clamping to stale high-DPI `minTrackSize`.
- Closing `SettingsWindow` while background storage/voice/probe tasks are in flight (`waitForBackgroundTasks()`) must never block the UI thread or access destroyed HWNDs.
