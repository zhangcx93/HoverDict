<div align="center">

<img src="docs/assets/icon.svg" width="88" height="88" alt="HoverDict App Icon" />

# HoverDict

**The native OS-wide reading, contextual translation, and real-time bilingual Live Caption layer for Windows & macOS.**

Point at any word anywhere on screen — across LaTeX papers, PDFs, browsers, videos, games, or live subtitles — for **0 ms offline definitions**, **Vision-LLM context**, and **streaming bilingual captions**, powered by **100% local `llama.cpp`** or **1-key Cloud AI**.

[![Latest Release](https://img.shields.io/github/v/release/zhangcx93/HoverDict?style=flat-square&label=release&color=1A5FE2)](https://github.com/zhangcx93/HoverDict/releases/latest)
[![CI](https://img.shields.io/github/actions/workflow/status/zhangcx93/HoverDict/ci.yml?branch=main&style=flat-square&label=build)](https://github.com/zhangcx93/HoverDict/actions/workflows/ci.yml)
[![Platform](https://img.shields.io/badge/platform-Windows%20x64%20%7C%20macOS%2013%2B%20(ARM64%20%26%20Intel)-1E2B3E?style=flat-square)](https://github.com/zhangcx93/HoverDict/releases/latest)
[![License: MIT](https://img.shields.io/badge/license-MIT-0F766E?style=flat-square)](LICENSE)
[![UI Languages](https://img.shields.io/badge/UI-13%20languages-475569?style=flat-square)](CHANGELOG.md)

[**Download Latest Release**](https://github.com/zhangcx93/HoverDict/releases/latest) · [Why HoverDict](#why-hoverdict) · [Capabilities](#capabilities) · [AI & Speech Engines](#local-split-or-cloud--your-choice) · [Controls](#default-controls) · [Build](#build-from-source)

</div>

<p align="center">
  <img src="docs/assets/hero-showcase.png" width="100%" alt="HoverDict — Hover Word Lookup with Bidirectional Alignment and Real-Time Bilingual Live Caption" />
</p>

## Why HoverDict?

- **Zero plugins, native everywhere:** Built with **Direct2D / DirectWrite** on Windows and **AppKit / CoreGraphics** on macOS (`60–500 Hz` VSync-paced UI, `0 Hz` idle). One lightweight app works uniformly across PDFs, browsers, Zotero, IDEs, slides, videos, native UI, and Borderless games — no text selection, no copy hacks, and no per-app extensions.
- **Engineered for scientific papers & real media:** Inspects rendered pixels instead of fragile PDF text layers — rejoining hyphenated breaks, isolating terms beside LaTeX equations or inline code, protecting look-alike CJK glyphs, and sending an unoccluded close-up around your cursor to a Vision LLM whenever typography is tiny or ambiguous.
- **Calm, zero-reflow reading focus:** Offline definitions appear instantaneously at a fixed anchor without stealing window focus while contextual AI meanings stream smoothly underneath. Live Caption tracks a 2D eye focal point across line splits and freezes scroll automatically while you hover a subtitle word.
- **Offline-first & private by design:** Zero telemetry. Run 100% offline with local dictionaries and an on-demand `llama.cpp` runtime (auto-unloading when idle), connect local servers, or paste a single **Gemini** / **OpenAI** key.

## Capabilities

### 1. Instant Hover Word Lookup & Language Learning
- **0 ms Perceived Delay & Adaptive Highlighter:** Multi-key hold speculatively warms screen capture, local OCR, offline lookup, and local AI on key-down (cloud calls wait until hold confirms so accidental taps cost zero tokens), painting a click-through backdrop-adaptive highlight over the picked word that clears automatically on scroll.
- **Offline Dictionaries + AI Typo & Gap Recovery:** Queries `.hdict` (ECDICT), StarDict, MDict (`.mdx`), and built-in **macOS System Dictionaries** (Oxford EN–ZH, Oxford English, Apple Dictionary) with automatic lemmatization, **AI spelling typo correction** (`homeostacis` → `homeostasis`), homograph disambiguation, and on-the-fly IPA/definition gap-filling.
- **Interactive Bidirectional Alignment & Click-to-Speak:** Hover any word or phrase in the extracted sentence to highlight its exact counterpart in the translation — or hover any translated term to trace straight back to the original terminology. Click any aligned span for contextual System, Local Neural, or Streaming Cloud pronunciation, backed by deduplicated **multi-context lookup history**.

<p align="center">
  <img src="docs/assets/alignment-showcase.png" width="100%" alt="HoverDict Interactive Bidirectional Word Alignment — Source to Translation and Translation to Source Trace with Click-to-Speak" />
</p>

### 2. Real-Time Bilingual Live Caption & Subtitles
- **System + Microphone Dual-Stream Audio:** Streams live transcription and bilingual subtitles over lectures, broadcasts, meetings, and games — combining boost-only quiet-speech leveling with prosody-aware VAD failover so speech stays locked in even across continuous background music and musical interludes.
- **Semantic Clause Splitting & Hover-Inside-Captions:** Grammar-driven Stage-2 splitting peels completed thoughts into concise subtitle rows without pause-collapse or duplicate turn replays. Switch effortlessly between an **Always-on-Top Card** and a **Click-Through Frosted Glass Overlay**, and hover any word *directly inside live captions* for instant dictionary lookup.

### 3. Drag & Snip Streaming Paragraph Translation
- Hold-and-drag over any abstract, figure caption, or game dialog — or press the crosshair snip shortcut — for side-by-side live-streaming translation (or instant local OCR + Copy when AI is off) with one-click Pin locking.

## Local, Split, or Cloud — Your Choice

<p align="center">
  <img src="docs/assets/ai-engines-showcase.png" width="100%" alt="HoverDict AI & Speech Engines and Scientific Paper Lookup" />
</p>

| Mode | Vision & Word Lookup | Context & Translation | Live Caption ASR | Pronunciation (TTS) |
| --- | --- | --- | --- | --- |
| **Built-in Local (`llama.cpp`)** | `Qwen3-VL` / `Qwen3.5` *(Metal, GPU/NPU/CPU)* | Unified VLM or Split MT (`Hy-MT3`) | Offline `Qwen3-ASR` | OS Voice or Local Neural (`LFM3-Audio`) |
| **Official 1-Key Cloud** | **Gemini** (`Gemini Helium`) or **OpenAI** | Smart Multi-API progressive streaming | Gemini Live / OpenAI Realtime | Streaming Cloud Neural TTS *(disk-cached)* |
| **External Local / Custom** | `Ollama`, `LM Studio`, `DeepSeek`, `OpenRouter`, OpenAI-compatible | Custom or split endpoint | Whisper / `Qwen3-ASR` / Deepgram | `Kokoro` / `/v1/audio/speech` / OS Voice |
| **Pure Offline Dictionary** | WinRT / Apple Vision OCR + `.hdict` / StarDict / `.mdx` / macOS Dict | Local OCR + Copy | — | Native OS TTS (`WinRT` / `AVSpeech`) |

## Default Controls

All shortcuts, hold delays, and trackpad gestures are customizable in **Settings → General**.

| Action | Windows | macOS |
| --- | --- | --- |
| **Hover word lookup** | Hold `Ctrl + Shift + Alt` (200 ms), or **Three-Finger Tap** *(touchpad)* | **Three-Finger Tap / Force Click**, or hold `Option` (200 ms) |
| **Toggle Live Caption** | `Ctrl + Shift + F7` (or `[CC]` in Main Window / Tray) | `Ctrl + Shift + F7` (or `[CC]` in Main Window / Menu Bar) |
| **Box-drag paragraph** | Hold `Mouse5` + drag, or `Alt` + Left-Click drag *(touchpad)* | `Option` + Left-Click drag *(trackpad)* or `Option` + Right-Click drag |
| **Crosshair snip** | `Ctrl + Shift + Q` | `Option + Shift + Q` |

## Download & Install

Prebuilt packages for **Windows 10/11 (x64)** and **macOS 13+ (Apple Silicon & Intel)** are available on [**GitHub Releases**](https://github.com/zhangcx93/HoverDict/releases/latest), with lightweight in-app updates and 13-language release notes (`en`, `zh-Hans`, `zh-Hant`, `tr`, `ja`, `ko`, `es`, `fr`, `de`, `ru`, `ar`, `pt`, `it`).

- **Windows:** Extract `HoverDict-v*-win-x64.zip` anywhere and launch `HoverDict.exe` — offline dictionaries and `llama.cpp` models can be downloaded straight from the onboarding wizard or **Settings**.
- **macOS:** Open the `.dmg`, drag `HoverDict.app` to `Applications`, and follow the first-run guide to grant **Screen Recording** and **Accessibility** permissions (*Microphone* is requested only if you enable Mic mode in Live Caption).

## Build from Source

**Windows** *(Visual Studio 2022 C++ Build Tools + CMake)*:
```powershell
.\build.ps1 -RunTests
.\build\HoverDict.exe
```

**macOS** *(macOS 13+, Xcode Command Line Tools + `brew install cmake ninja`)*:
```bash
./build.sh --test
open build/macos-release/HoverDict.app
```

## Contributing, Privacy & License

- **Contributing & Architecture:** See [CONTRIBUTING.md](CONTRIBUTING.md) for module layout, cross-platform invariants, and packaging scripts (`scripts/package_windows.ps1`, `scripts/package_macos.sh`).
- **Privacy & Security:** Zero telemetry; screen crops and audio never leave your device unless you enable a Cloud API. See [SECURITY.md](SECURITY.md).
- **Changelog & Notices:** Full version history in [CHANGELOG.md](CHANGELOG.md) and attributions in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **License:** Released under the [MIT License](LICENSE).
