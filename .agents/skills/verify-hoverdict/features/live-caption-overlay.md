# Live Caption Overlay & Streaming Pipeline

## Preconditions

- Any running `HoverDict.exe` process is terminated before building.
- Review the `AGENTS.md` Hard Rules on **Empirical Streaming Debugging** and **Gemini Live (`gemini-transcribe-live-1`) Protocol Invariants** before editing any `src/caption/` file.

## Actions

1. Run behavioral realtime wire protocol, interim stabilizer, reconciler, VAD, UI feed, and WebSocket rollover suites:
   ```powershell
   Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -TestFilter "Realtime,Caption,GeminiLive,OpenAiRealtime,WebSocket,Vad"
   ```
2. Run live `CaptionWindow` Direct2D overlay, toolbar, transparent glass, and 60-segment drag/resize QA:
   ```powershell
   .\build.ps1 -QaFilter "caption"
   ```
3. For streaming ASR/translation protocol changes, capture raw wire frames (`RealtimeCaptionCallbacks::onWireTrace`) and verify over `> 4-5` minutes of real audio including musical interludes and low-volume BGM (never rely solely on short synthetic clips).

## Expected Outcomes

- `CaptionWindow` renders opaque and transparent glass themes (font colors + backdrop styles), toolbar controls, error banners, and 60-segment transcript scroll/resize smoothly at 60 FPS without focal-point jumps during turn split/merge.
- Gemini Live (`gemini-transcribe-live-1`) sums per-turn `usageMetadata.totalTokenCount` (`+=`), pre-warms and promotes fresh standby sockets below the `~4,000`-token hallucination cliff (`~2,300` soft / `~3,100` hard), reverts zero-speech manual-VAD music probes back to Auto-VAD, and replaces repaired `inputTranscription` finals in-place.
- Bailian BPE holdback (`>= 6` bytes with span-multiplicity matching) and Stage-2 incremental translation adapters preserve previously committed prefixes without flicker.

## Edge Cases

- Stopping Live Caption (`caption().stopAsync()` / `shutdownBlocking()`) must scale background translation/audio workers down to zero idle threads cleanly.
- Hovering a word directly inside `CaptionWindow` freezes caption feed scrolling (`setHoverLookupFreeze(true)`) and resolves the hovered word directly via `tryResolveWordAtScreenPoint` without OCR latency, unfreezing on dismiss.
