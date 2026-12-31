# HoverDict Feature Verification Playbooks

Use these feature playbooks when modifying a subsystem so verification exercises the real desktop binary and user-observable behavior rather than internal mocks:

- [Hover Lookup, OCR & Popup Card](hover-lookup.md) — `LookupOrchestrator`, `ScreenCapture`, `WinrtOcrEngine`, `CjkGlyphMatcher`, `PopupWindow`, and `WordHighlightOverlay`.
- [Main Window, Search & History](main-window-and-search.md) — `MainWindow` dictionary/sentence lookup, typo correction, history rail, and multi-DPI chrome hit-testing.
- [Settings, Official Cloud Modes & Dropdowns](settings-and-dropdowns.md) — `SettingsWindow`, top-Z-order `DropdownOverlay` child HWND, native `EDIT` coexistence, dirty-state gating, and modal dialogs.
- [Live Caption Overlay & Streaming Pipeline](live-caption-overlay.md) — `CaptionWindow`, realtime ASR/translation protocols (Gemini Live, Bailian, OpenAI, local), reconciler, and 60-FPS scroll continuity.
