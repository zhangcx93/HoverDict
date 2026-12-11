# HoverDict

A fast, native hover dictionary and contextual translator for **Windows** and **macOS** — point at any word anywhere on screen, with no app plugins, no text selection, no mojibake, and no focus-scrambling layout jumps.

## Why HoverDict?

HoverDict exists because most desktop dictionary tools still get in the way of reading:

- **They don't feel like modern software.** Too many dictionary apps feel clumsy — forcing you to select text, trigger copy hacks, wait on sluggish popups, or lose window focus just to check a word. Worse, when online definitions or translations stream in, the card abruptly reflows and pushes the text you were already reading right out from under your eyes.
- **Word pickup breaks on scientific papers.** Readers who live in academic PDFs know the frustration: traditional text-layer and accessibility pickers constantly pull mojibake, broken ligatures, shattered characters, or mangled math tokens out of LaTeX papers and two-column layouts.
- **"One plugin per app" is the wrong model.** Installing and maintaining separate extensions for your browser, PDF reader, Zotero, IDE, and note-taking app — only to hit a wall on figures, slides, videos, or native UI — shouldn't be necessary just to look up a word.

HoverDict takes a different approach. Built as a lightweight native app (**Direct2D / DirectWrite** on Windows, **AppKit / CoreGraphics** on macOS), it reads directly from the screen and pairs instant offline dictionaries with **Vision LLM-assisted word picking**:

- **Calm, zero-reflow popup card:** Offline definitions appear immediately in a fixed anchor near the word without stealing focus. Contextual AI explanations and translations expand smoothly underneath without shifting what you are already reading.
- **High-accuracy word picking — even on dense papers:** HoverDict inspects rendered pixels rather than fragile PDF text layers, automatically detects OCR mojibake, rejoins hyphenated line breaks, isolates terms next to equations or code, and sends an unoccluded magnified close-up around your cursor to a Vision LLM whenever fonts are small, stylized, or ambiguous.
- **Works uniformly everywhere with zero plugins:** One app covers PDFs, browsers, figures, slides, videos, native UI, and Borderless / Fullscreen games *(legacy Windows Exclusive Fullscreen cannot be overlaid without invasive injection)*.

## Highlights

- **0 ms Perceived Delay (Speculative Pre-Lookup):** On multi-key shortcuts, screen capture, local OCR, offline dictionary lookup, and local AI warm up the instant you press the keys (cloud API calls wait until the hold confirms so accidental taps never waste tokens).
- **Backdrop-Adaptive In-Place Highlighter:** Paints a subtle, click-through highlighter stroke directly over the picked word that adapts to light, dark, or tinted backgrounds. On Windows, it tracks the pixels underneath and clears automatically when you scroll or switch scenes.
- **Offline Dictionaries First:** Instant lookup across `.hdict` (ECDICT), StarDict, MDict (`.mdx`), and built-in **macOS System Dictionaries** (Oxford EN–ZH, Oxford English, Apple Dictionary), complete with automatic lemmatization and an in-app dictionary catalog.
- **Scene-Aware Context & CJK Look-Alike Protection:** Uses active app and visual context to distinguish homographs (e.g., `"Play"` in a game menu vs. a music player), fills missing definitions or phonetics on the fly, and pairs magnified Vision inspection with a font-independent local pixel-stroke matcher so rare or similar CJK characters aren't misread.
- **Interactive Bidirectional Alignment & Click-to-Speak:** Hover any word or phrase in the extracted sentence to highlight its exact counterpart in the translation — and hover the translation to trace back to the original. Click any aligned word or phrase to hear native OS pronunciation.
- **Drag & Snip Streaming Paragraph Translation:** Hold and drag over any paragraph, abstract, figure caption, or dialog box — or trigger crosshair snip — for live-streaming region translation (or instant local OCR + Copy when AI is off).
- **Local, Split, or Cloud AI — Your Choice:**
  - **Built-in Local AI:** 100% offline and private via an on-demand `llama.cpp` runtime (Metal on Apple Silicon; GPU / NPU / CPU on Windows) with an in-app Model Library and Hugging Face GGUF browser. Optionally enable a **Split Local Pipeline** pairing a fast vision model (e.g. `Qwen3-VL 4B`) with a dedicated translator (e.g. `Hy-MT3`).
  - **External Local or Cloud:** Connect Ollama, LM Studio, OpenAI, Gemini, DeepSeek, OpenRouter, or any OpenAI-compatible endpoint — or disable AI completely for pure offline dictionary speed.
- **Context-Cached Lookup History & 13-Language UI:** Revisiting past lookups restores their source app, sentence, and contextual explanation instantly without re-running AI. Includes built-in update checks and a 13-language interface.

## Default Controls

All triggers are customizable in **Settings → General**.

| Action | Windows | macOS |
| --- | --- | --- |
| Hover word lookup | Hold `Ctrl + Shift + Alt` (200 ms), or **Three-Finger Tap** *(touchpad)* | **Three-Finger Tap / Force Click**, or hold `Option` (200 ms) |
| Box-drag paragraph translate | Hold `Mouse5` + drag *(short click = Forward)*, or `Alt` + Left-Click drag *(touchpad)* | `Option` + Left-Click drag *(trackpad)* or `Option` + Right-Click drag *(mouse)* |
| Crosshair snip translate | `Ctrl + Shift + Q` | `Option + Shift + Q` |

## Download

Prebuilt packages for **Windows (x64)** and **macOS (Apple Silicon & Intel, macOS 13+)** are published on [GitHub Releases](https://github.com/zhangcx93/HoverDict/releases), with lightweight in-app updates built in.

On macOS, the first-run setup guide walks through granting **Screen Recording** and **Accessibility** permissions so hover lookup and global shortcuts work across apps.

## Build from Source

### Windows

Requires Visual Studio C++ Build Tools and CMake:

```powershell
.\build.ps1 -RunTests
.\build\HoverDict.exe
```

### macOS

Requires macOS 13+, Xcode Command Line Tools, and CMake/Ninja (`brew install cmake ninja`):

```bash
./build.sh --test
open build/macos-release/HoverDict.app
```

To package a `.app` and `.dmg` in `dist/`:

```bash
./scripts/package_macos.sh
```
