# Changelog

All notable changes to HoverDict are documented here.
This file is automatically synchronized from `changelogs/releases.json` (which powers the in-app 13-language What's New view).

## v1.0.2 (2026-12-11)

- Replaced the Windows self-updater with a native zero-console GUI updater, fixing silent update failures, console window flashes, and short-path installs
- Built macOS releases with the macOS 26 SDK to preserve native Liquid Glass appearance and hardened macOS binary update replacement

## v1.0.1 (2026-12-11)

- Built-in local AI now automatically unloads when idle or during system sleep and wakes seamlessly on demand
- Fixed cross-monitor window drag jumps on macOS and mixed-DPI scaling/clamping issues on Windows across Main, Settings, Onboarding, and modal windows
- Added a fullscreen-compatible macOS Liquid Glass menu bar panel and streamlined the tray/status menu
- Improved LLM-refined word highlight positioning accuracy for mixed CJK and Latin text

## v1.0.0 (2026-12-11)

- Instant hover word lookup and backdrop-adaptive word highlighter across Windows and macOS
- Box-drag & shortcut streaming paragraph translation with bidirectional word alignment
- Built-in version & update checker with minimal self-update packages and localized in-app changelogs
- On-demand local AI runtime (llama.cpp) download when using Built-in Local AI, keeping core downloads ultra-light
- Touchpad Three-Finger Tap / Force Click lookup gestures and context-cached lookup history
