# HoverDict

A minimalist, ultra-fast, modern hover dictionary — focused purely on **user experience, lookup accuracy, and speed** with zero bloat. Ships natively on **Windows** (Win32 / Direct2D / WinRT) and **macOS** (AppKit / CoreGraphics / ScreenCaptureKit / Apple Vision / Metal) from a shared C++17 core.

## Key Features

- **Tiny Native Footprint**: Pure C++17 + Win32 + Direct2D / DirectWrite + WinRT + WinHTTP (`HoverDict.exe` < 1 MB, ~15 MB idle RAM; zero Electron / Chromium / WebView2 overhead).
- **Works Everywhere Without Interrupting the UI**: Uses DXGI Desktop Duplication (with Per-Monitor DPI v2 and automatic `BitBlt` fallback) so hovering works across browsers, PDF readers, system UI, and Borderless / Fullscreen Optimizations (FSO) games (including non-native scaled resolutions) with zero screen freeze and zero focus stealing.
  > Note: On Windows, legacy true Exclusive Fullscreen (FSE) cannot be overlaid by any external Win32 window without invasive DLL injection (which risks anti-cheat bans). Borderless Windowed and Windows 11 Fullscreen Optimizations (DXGI Flip Model) are fully supported.
- **Hold-to-Lookup Trigger + Speculative Pre-Lookup**: Hover over any word and hold your shortcut combo (default **`Ctrl+Shift+Alt` for 200 ms**, configurable in Settings or `config.json`). For multi-key combos, capture + OCR + local dict + model lookup start **immediately on key press in the background** (without showing the UI yet) so when 200 ms arrives, the popup appears with **0 ms delay** and the AI translation finishes ~200 ms sooner! This prefetch is automatically disabled by default when using a single-key shortcut (such as single `Ctrl`).
- **Dynamic Position-Aware Popup Expansion**:
  - Instant offline dictionary card (< 50 ms, or 0 ms with prefetch) sized precisely before appearing — zero layout flash.
  - When online/local AI context & sentence translation arrives, the card **expands directly with a smooth cubic ease-out animation** up to a comfortable height dynamically computed from the popup's screen position (downward when placed below, or upward above bottom-edge text/game subtitles without covering the word), and seamlessly becomes mouse-wheel scrollable if content exceeds that height.
- **Smart Sentence Extraction & Highlighted Translation**:
  - Stage 1: Built-in WinRT OCR (2× upscaled + automatic dark-UI contrast retry) extracts the exact word bounding box and paragraph-bounded sentence immediately.
  - Stage 2 (Async): Sends a cursor-marked ROI crop to a **local Vision-Language Model** (managed `llama-server`, Ollama, or LM Studio), an optional **Split Local Pipeline** (fast local VLM for word/sentence detection + dedicated local translator such as `Hy-MT3 7B` / `Hy-MT3 1.8B` / `Qwen3 14B` for higher translation fluency), or any **OpenAI-compatible Cloud API** (OpenAI, Gemini, DeepSeek, OpenRouter).
- **Built-in Model Hub & Storage Management**:
  - Responsive Settings window with sidebar navigation (`AI & Models`, `Model Library`, `General`, `Dictionaries`).
  - **Official Pareto-Frontier Recommendations**: One-click download & activation for curated local VLMs (`Qwen3.5 2B / 4B / 9B`, `Qwen3-VL 4B`, `Gemma 4 12B / 26B-A4B`, `Qwen3.8 27B`) and Dedicated Translators (`Hy-MT3 1.8B / 7B / 30B-A3B`, `Qwen3 14B`) balanced for quality, VRAM, and disk size.
  - **Hugging Face Market & Local Model Management**: Search or inspect any Hugging Face GGUF repository by `owner/repo` (or URL / `:quant`), add existing local `.gguf` files manually, inspect exact per-model storage usage, and safely delete models to reclaim disk space.
  - **Advanced Configuration Popup**: Tune GPU layers, context size, server ports, Hugging Face download mirrors (`huggingface.co` / `hf-mirror.com`), external local servers (Ollama / LM Studio), and API keys without cluttering the main UI.
- **Multi-Format Offline Dictionaries**:
  - Native compact memory-mapped **`.hdict`** built from open-source **ECDICT** (< 0.05 ms lookup)
  - Native **StarDict** (`.ifo` + `.idx`/`.idx.gz` + `.dict`/`.dict.dz` random-access)
  - Native **MDict / Eudic** (`.mdx` v1.2/v2.0 with RIPEMD-128 + zlib + `@@@LINK=` redirects)
- **Built-in Pronunciation (TTS)**: Optional auto-read on hover + clickable speaker buttons for both headword and sentence (Windows WinRT `SpeechSynthesizer`).

## Quick Start (Ready-to-Run Portable Package)

Everything is pre-built and packaged in `release/` (`HoverDict.exe` + 770k `dicts/ecdict.hdict` + portable Vulkan GPU `runtime/llama-server.exe` + `models/Qwen3-VL-4B-Instruct-Q4_K_M.gguf` + `mmproj-F16.gguf`):

```powershell
.\release\HoverDict.exe
# Or launch with an immediate live popup preview card:
.\release\HoverDict.exe --preview
```

`HoverDict.exe` automatically starts the local `Qwen3-VL-4B` Vision + Translation server on GPU and shuts it down cleanly when you quit HoverDict. Right-click the **H** icon in the Windows system tray to open **Settings** (change shortcut, hold duration, theme, import `.hdict` / StarDict `.ifo` / MDict `.mdx` dictionaries, or switch to a **Cloud OpenAI-Compatible API**).

## Building & Testing from Source

HoverDict uses a unified CMake + CTest build across Windows and macOS, wrapped by cross-platform convenience scripts:

### Windows
```powershell
# All-in-one PowerShell build + CTest unit tests + stage release/HoverDict.exe:
.\build.ps1 -Config Release -RunTests

# Or via the cross-platform Python CLI (also supports `doctor`, `build`, `test`, `qa`, `clean`):
uv run python scripts/dev.py all
```

### macOS (Apple Silicon & Intel, macOS 13+)
```bash
# Check toolchain prerequisites:
./build.sh --doctor

# Build shared core library + macOS backends + run full CTest suite:
./build.sh --core-only --config Debug --test

# Build full native HoverDict.app bundle + run tests:
./build.sh --config Release --test

# Launch HoverDict.app (or preview popup card directly):
open build/macos-release/HoverDict.app
./build/macos-release/HoverDict.app/Contents/MacOS/HoverDict --preview

# Package signed HoverDict.app + distributable .dmg (supports --llama-server, --ecdict, --sign, --notarize-profile):
./scripts/package_macos.sh
```

See [docs/MACOS_PORTING.md](docs/MACOS_PORTING.md) for the shared-vs-platform architecture map, Retina scaling details, permissions setup, and macOS packaging guide.

### Rebuild Offline ECDICT Dictionary
```powershell
# Compact core edition (~100k+ frequency/exam words, smaller footprint):
uv run python .\tools\build_ecdict.py --compact --out .\release\dicts\ecdict.hdict

# Or full ECDICT (~770k words):
uv run python .\tools\build_ecdict.py --full --out .\release\dicts\ecdict.hdict
```

### Optional Ollama Setup (Alternative to Built-in Managed llama-server)
```powershell
.\tools\setup_local_model.ps1 -Mode probe
.\tools\setup_local_model.ps1 -Mode ollama_vlm
```
