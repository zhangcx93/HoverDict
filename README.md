# HoverDict

A fast, zero-bloat native hover dictionary and contextual translator for **Windows** and **macOS** — point at any word or drag over any paragraph anywhere on screen, with no text selection, no copying, and no focus stealing.

## What Makes HoverDict Different

- **Point Anywhere — Even Over Images, Videos & Games**: Look up words across browsers, PDFs, UI buttons, videos, and Borderless / Fullscreen Optimizations games without selecting text, freezing the screen, or stealing focus *(legacy Windows Exclusive Fullscreen cannot be overlaid without invasive injection)*.
  - **macOS**: Native **Three-Finger Tap / Force Click** (replacing macOS Look Up) or hold `Option`, with sub-5 ms native text pickup and built-in **macOS System Dictionaries** (Oxford EN–ZH, Oxford English, Apple Dictionary) ready out of the box.
  - **Windows**: Hold `Ctrl + Shift + Alt` (configurable) with hardware-accelerated screen capture.
- **0 ms Perceived Delay (Speculative Pre-Lookup)**: On multi-key shortcuts, capture, OCR, offline lookup, and local AI start *the instant you press the keys* in the background (while cloud API calls wait until the hold confirms so accidental taps never waste tokens). When the 200 ms hold finishes, the popup appears immediately.
- **Backdrop-Adaptive In-Place Word Highlighter**: Paints a translucent, click-through highlighter stroke directly over the hovered word, adapting its color to light, dark, or tinted backgrounds. On Windows, it tracks the pixels underneath and disappears automatically if you scroll, switch scenes, or a subtitle vanishes.
- **Interactive Bidirectional Word Alignment & Click-to-Speak**: Hover any word or phrase in the extracted sentence to highlight its exact counterpart in the translation — and hover the translation to trace back to the original. Click any aligned word or phrase to hear it pronounced.
- **Scene-Aware Vision AI + CJK Look-Alike Protection**: Uses the active app and visual context to explain words accurately — skipping redundant sentence boxes on standalone UI buttons and filling missing dictionary definitions or phonetics on the fly. When OCR misses small fonts, stylized game/video text, or look-alike CJK characters, it automatically zooms into a magnified cursor view paired with local CJK stroke matching.
- **Instant Drag & Snip Streaming Paragraph Translation**: Hold and drag directly over any paragraph, dialog box, or comic panel (`Mouse5` + drag on Windows — short clicks still work as Forward; `Option` + Left-Click drag on macOS), or tap the snip shortcut for live-streaming whole-region translation (or instant local OCR + Copy when AI is off).
- **Zero-Setup Local AI & Split Local Pipeline**: Run 100% offline and private via the built-in hardware-accelerated local runtime (Metal on Apple Silicon; GPU/NPU/CPU on Windows) with an in-app Model Library and Hugging Face GGUF browser — no external daemon required. Optionally enable a **Split Local Pipeline** that pairs a fast local vision model (e.g. `Qwen3-VL 4B`) with a dedicated local translator (e.g. `Hy-MT3 1.8B / 7B / 30B-A3B`) for higher offline translation quality, or connect Ollama, LM Studio, or Cloud APIs.
- **Context-Cached Lookup History**: Every hover pick saves its source app, original sentence, and AI contextual explanation in a sliding pill rail — revisiting past lookups restores everything instantaneously without re-running AI.

## Default Controls

All triggers are customizable in **Settings → General**.

| Action | Windows | macOS |
| --- | --- | --- |
| Hover word lookup | Hold `Ctrl + Shift + Alt` (200 ms) | **Three-Finger Tap / Force Click**, or hold `Option` (200 ms) |
| Box-drag paragraph translate | Hold `Mouse5` + drag *(short click = Forward)* | `Option` + Left-Click drag |
| Crosshair snip translate | `Ctrl + Shift + Q` | `Option + Shift + Q` |

## Build from Source

### Windows
Requires Visual Studio C++ Build Tools and CMake:
```powershell
.\build.ps1 -RunTests
.\build\HoverDict.exe
```

### macOS (macOS 13+, Apple Silicon & Intel)
Requires Xcode Command Line Tools and CMake (`brew install cmake ninja`; optionally `brew install llama.cpp` to bundle local Metal AI):
```bash
./build.sh --test
open build/macos-release/HoverDict.app

# Or package a signed .app + .dmg in dist/:
./scripts/package_macos.sh
```

See [docs/MACOS_PORTING.md](docs/MACOS_PORTING.md) for macOS permissions, packaging, and notarization details.
