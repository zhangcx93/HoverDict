# Changelog

All notable changes to HoverDict are documented here.
This file is automatically synchronized from `changelogs/releases.json` (which powers the in-app 13-language What's New view).

## v1.8.2 (2027-01-01)

- Live Caption stability and HTTP/2 connection-reset resilience: fixed WinHTTP 12032 resend errors and pooled keep-alive/GOAWAY resets via inline request bodies, bounded resend handling, and pre-response reset retries; simplified CaptionPieceObj, LlmTranslationWatcher, and CaptionTranslationPool to a single revision/settled invariant with pull-based concurrency-bounded dispatch — eliminating 'Translation backlog evicted' error flashes, metadata-induced cancel/resubmit storms, outbox stranding, and cross-session piece resurrections
- Reactive UI kit, smooth scrolling, and popup animations: introduced OS-neutral ReactiveFrameController, WindowFrameDriver, SmoothScroller (adaptive touchpad/wheel smoothing), structured event-driven cancellation, on-focus Direct2D edit rendering in Windows Settings (eliminating scroll desync and flicker), smooth fade-in/out animations for Windows and macOS hover popups, and macOS Settings scroll-offset and wrapping-layout fixes
- Precision multi-line word highlights: added OCR bounding-box alignment and cross-line multi-segment word highlighting for cleaner pickup overlays on wrapped text

## v1.8.1 (2027-01-01)

- Reactive zero-heuristic Live Caption architecture and flicker-free 60+ FPS translation rendering: replaced procedural content-heuristic caption reconcilers with an observable CaptionCenter domain model (CaptionPieceObj, Myers/LCS CaptionAsrTurn range-partition projection, MergeCheckpoint rollback, structured ASR language-tag fast path, and reactive LlmTranslationWatcher with zero-HTTP PromoteToFinal); enforced multi-job SSE prefix monotonicity, clean null focus translation slots, split-child cluster conservation, and bilingual mid-stream holds so live translations stream and refine smoothly without flash-deletions, re-typing animations, or vertical focus jumps
- Unified TOON (Token-Oriented Object Notation) structured LLM wire protocol powered by CToon: migrated structured AI prompts and incremental SSE stream decoders across hover word/phrase lookup, bilingual sentence/paragraph word alignment, context reasoning, and Live Caption to compact TOON tables and mappings — significantly reducing prompt/output token overhead while replacing fragile hand-rolled JSON stream parsers with fault-tolerant CToon decoding
- macOS Settings stability fix: fixed an Objective-C ARC selector return-type mismatch when constructing TTS voice selector rows in macOS Settings

## v1.8.0 (2026-12-31)

- Official Alibaba Cloud Bailian (Qwen) auto-managed mode and isolated multi-provider Cloud profiles: added one-key Bailian (Official) setup across Settings and Onboarding on Windows and macOS — preconfiguring hover lookup, vision OCR verification, fast 4-token logprobs & /systemone sense disambiguation, two-stage Live Caption (Qwen Audio 3.1 ASR + Qwen4 35B or prefix-cached Qwen 3.8 Flash), direct 60-language simultaneous speech translation (Qwen 3.8 Live Translate), and Cloud Neural TTS; isolated API keys, translation tiers, and voice settings across Gemini, Bailian, OpenAI, and Custom API profiles; and added fast-fail handling on fatal auth/account errors without redundant capability-downgrade retries
- Decoupled per-platform TTS voice catalog, live multilingual voice auditioning, and Speed/Pitch/Style controls: added curated and live-discovered voice catalogs across all 10 TTS backends (Windows WinRT & macOS AVSpeech OS voices, live-merged Gemini /v1beta/voices + 30 official voices, Bailian multilingual/dialect voices, OpenAI voices, Built-in Local Kokoro-82M / LFM3-Audio / Tiny-Voca, and External Local TTS) with independent per-platform voice slots; added interactive Try/Stop voice preview with 14-language demo chips, per-platform Speed, Pitch, and Delivery Style (Default, Clear & Slow, Warm, Calm, Cheerful) controls, and a bounded 48 MB LRU disk cache
- Pure-protocol Live Caption interim stabilization, tail-bleed suppression, and runtime overlay state preservation: introduced a language-agnostic RealtimeInterimStabilizer (punctuation-insensitive distinct-frame LocalAgreement-2, warmup heartbeat dwell confirmation, server-fixed prefix floors, and BPE subword-multiplicity onset guard) plus per-socket RealtimeTailBleedFilter to eliminate 1-frame speculative flashes and post-turn carryover across Gemini Live, Bailian, and OpenAI Realtime streams; extracted CaptionStage2Coordinator & CaptionSpeculativeGate for signal-paced live translation with in-flight catch-up latching; and preserved live Caption geometry, transparency, font size, source, and display mode across Settings/Onboarding saves
- 500-dim CJK stroke-geometry matcher v3, top-Z-order Settings DropdownOverlay, and Ninja + PCH + LTCG build pipeline: upgraded CjkGlyphMatcher to 40x40 binomially smoothed 10x10x5 DEF/HOG descriptors with dark-outlined stylized game/video subtitle fill extraction, minimax polynomial atan2, and scaled CoreText/GDI glyph rasterization; replaced inline Windows Settings dropdown drawing with a dedicated Direct2D child-HWND DropdownOverlay cleanly overlapping native text fields with scrollable two-line rows and inline voice preview buttons; and migrated Windows builds and release packaging to Ninja, precompiled headers, and Whole-Program Optimization (/GL + /LTCG)

## v1.7.0 (2026-12-29)

- Full macOS feature & UI parity, per-bundle System Dictionaries, and mouse/trackpad triggers: unified Settings, WCAG-compliant translucent popup glass, Live Caption overlay, Main Window, Onboarding, and Status Menu across macOS and Windows; upgraded macOS System Dictionary to per-bundle discovery and reordering alongside MDX/StarDict/HDICT with Oxford, Apple, and Chinese dictionary parsing; and added macOS 3-finger tap / Force Touch triggers plus configurable mouse-button hotkeys (Mouse4/Mouse5/Middle) on both platforms
- Structured HTML/MDX dictionary rendering, VSync sense-reel glide, and multi-dictionary matching: added a structured HTML/MDX DOM parser preserving part-of-speech sections, numbered senses, collocations, and bilingual examples, smooth zero-jump VSync sense-reel scrolling in collapsed cards with subtle expanded-view AI sense highlighting, and selectable Primary vs. All Enabled Dictionaries lookup modes
- Fullscreen & elevated game compatibility, borderless WGC capture, and game-subtitle OCR: added event-driven mouselook and cursor-lock tracking that suppresses accidental triggers and unhooks mouse taps in fullscreen and windowed 3D games without breaking desktop typing pointer-hide, borderless Windows 11 Graphics Capture (WGC) fallback for static/HDR flip-model swapchains, multi-pass game-subtitle OCR preprocessing on Windows and Retina macOS, and opt-in Windows Administrator Mode for elevated games
- Pure event-driven zero-idle-CPU/RAM architecture and unlocked native display-Hz rendering: replaced background polling loops, idle worker threads, and timer backoffs across AI hedging, WinHTTP/WebSocket rollovers, WASAPI/ScreenCaptureKit audio capture, input hooks, process watching, and word-highlight tracking with event-driven primitives (0.0 Hz when idle, paused, or silent); unlocked UI and animation pacing across all windows to native monitor refresh rates (120/144/240+ Hz, never locked to 60 Hz); and reduced idle RAM via lazy window creation, immediate surface/layout release on hide, and zero-copy MappedFile CJK glyph indexing

## v1.6.5 (2026-12-29)

- Eliminated multi-turn reasoning leaks, old-turn replays, and wire-tag artifacts on long BGM and multi-speaker Live Caption streams: lowered pre-warmed Gemini Live transcribe rollover to 1,400 soft / 2,000 hard tokens below the multi-genre degradation zone, keyed mid-turn bridge rollovers on frozen transcript silence so fluent monologues never chop mid-clause, stripped wire-level spk: tags, empty {} tokens, and un-fenced Markdown reasoning outlines before display or translation, and gated post-flush span appends on n-gram overlap to prevent revised-interim doubling
- Hardened live-to-final subtitle reconciliation, boundary-echo removal, and same-language stability without word lists or character-ratio thresholds: matched committed rows chronologically across multi-tier head and tail anchors with bounded short-string LCS and superseded-draft retirement so leading-word and homophone finals update rows in place without duplicates, stripped decimal-safe adjacent-turn acoustic echoes, preserved confirmed Chinese/Japanese streams across pure shared-Hanzi tokens and multi-brand technical terms, and allocated fresh segment IDs on unfinalized polarity flips to eliminate font-weight jumps
- Refined audio capture, quiet-speech leveling, local ASR fallback, and cross-platform overlay polish: made idle silence pacing, dual-stream mixing, and boost-only speech leveling sample-duration-aware with lock-free macOS microphone ring buffering and non-self-poisoning noise-floor tracking, isolated HTTP/2 pool resets to transport failures, added autoplay cross-language glossary expiry and idle local speech runtime unloading, and unified smooth Transparent-to-Card backdrop transitions and minimize-pause restoration across Windows and macOS

## v1.6.4 (2026-12-28)

- Added retrospective, content-driven Live Caption line splitting for fast and jump-cut edited speech: Stage-2 LLMs now judge sentence and clause breakpoints purely from grammar and meaning (independent of live/final ASR event state), monotonically peeling off completed leading thoughts into concise subtitle rows as soon as subsequent words confirm the boundary
- Improved upstream Gemini Live audio-boundary and VAD accuracy without text-overlap workarounds: used server ACTIVITY_END audio offsets for rollover handover with post-pause consonant-onset rescue, replaced 1 ms RX timestamp polling with monotonic sequence counters, kept normal/loud system audio at bit-exact 1.0x raw PCM via boost-only leveling, and stabilized dot/underscore tech identifiers (e.g. imageres.dll) during language detection
- Eliminated false-alarm connection-timeout banners on transient speculative Stage-2 delays: enabled adaptive token-bucket TTFB hedging on cloud live translation drafts, suppressed failure callbacks from already-superseded speculative revisions, and avoided flashing the network timeout banner on single isolated speculative delays while surfacing real server errors and persistent timeouts immediately

## v1.6.3 (2026-12-27)

- Fixed Live Caption collapsing previously split subtitle rows into one giant line when pausing a video or ending a long continuous turn: replaced the brittle leading-8-character check with full-turn script-adaptive n-gram survival and proportional truncation bounds so normal ASR final revisions never trigger false turn rollbacks
- Hardened live-to-final split boundary slicing and rollback hygiene: added live-tail opening anchor lookup and committed-anchor head fallback with sentence/word boundary snapping so finalizing long multi-split turns preserves every committed row and slices cleanly even across boundary spelling edits, restored mergedFromPrev cleanly on genuine rollbacks, and allowed proportional length slack for multi-sentence grounding

## v1.6.2 (2026-12-27)

- Eliminated long-session Live Caption transcription hallucinations and earlier-turn replays on Gemini Live (gemini-transcribe-live-1): accumulated per-turn usageMetadata tokens accurately and pre-warmed seamless natural turn-boundary rollovers (2,300 soft / 3,100 hard tokens) well before the server's ~4,000-token (~140s) interim attention degradation cliff
- Fixed duplicate-turn explosions and cascading caption reflows: upgraded post-activity utterance comparison with 3-gram overlap matching and tracked server vs. client activityEnd boundaries so authoritative inputTranscription finals with repaired leading words always replace their active turn in-place instead of sealing stale interims as duplicate rows
- Prevented musical interludes from trapping Live Caption in manual-VAD mode while preserving low-volume BGM recovery: counted ACTIVITY_END-only empty turns to revert zero-speech failover probes back to neural Auto-VAD with cooldown, raised post-speech failover patience to 11.5s (keeping fast 3.6s cold-start BGM rescue), eliminated mid-word unpunctuated bgmPause chops, and waited cleanly for in-flight manual finals before starting the next turn

## v1.6.1 (2026-12-26)

- Restored smooth Live Caption animations and 2D eye-focal-point continuity on Windows and macOS: eliminated 1-frame upward scroll jumps on line wraps and row splits, restored and generalized 2D peeled-word split glides across both Original and Translation tracks, added velocity-bounded 2D focus-cursor tracking across wraps, splits, and merge_prev folds with a subtle warm-amber pulse on calm in-place revisions, and improved Gemini Helium live R: prefix stability
- Decoupled Live Caption transcription from Stage-2 translation latency and hardened vocabulary grounding: anchored live splits onto concrete Stage-1 UTF-8 byte prefixes with mid-word boundary protection so live ASR streams uninterrupted during splits, retracted empty non-speech turns cleanly, and gated Stage-1 customVocabulary on dialogue-grounded context while keeping screenshot-only warmup in Stage-2 <scene>
- Fixed Live Caption speech pickup on quiet streams and continuous background music/SFX: combined adaptive speech gain leveling (AdaptiveSpeechLeveler16k) with voiced-BGM audioStreamEnd nudges, prosody-aware manual-VAD failover with uncommitted PCM replay, and 20k-token session windows to prevent Auto-VAD deafness during gameplay and live broadcasts

## v1.6.0 (2026-12-22)

- Added External Local ASR & TTS configuration on Windows and macOS: choose Local Neural or External API servers (Whisper, Qwen3-ASR, Ollama audio) for Live Caption speech and System, Local Neural, or External API servers (Kokoro, /v1/audio/speech) for pronunciation, complete with automatic ASR/TTS model detection, end-to-end connection testing, and Model Library Speech status badges
- Redesigned Live Caption window controls on Windows and macOS: Normal mode now features a persistent Always on Top pushpin toggle instead of click-through lock, while Transparent mode stays Always on Top by default with a dedicated Click-Through Lock button for cursor penetration (automatically unlocking when returning to Normal mode)
- Added a Clear Transcript toolbar button and non-intrusive localized inline error banners (Retry, Switch Model, Dismiss) to Live Caption, backed by independent ASR and translation error tracking so live transcription stays uninterrupted during 503/429/timeout translation outages
- Refined hover lookup and Live Caption audio pipelines: unified hover lookup orchestration with deferred Phase-2 word alignments for faster Stage-1 popups, cleaner single-sentence cursor grounding and highlight reconciliation, and adaptive speech gain leveling (AdaptiveSpeechLeveler16k) with BGM dip tracking and an 8-second cold-start/rollover PCM replay buffer

## v1.5.2 (2026-12-22)

- Upgraded Gemini Live session rotation to usageMetadata KV-token budgets with LA-2 progressive sentence confirmation and 0ms pause release, adaptive BGM manual-VAD noise-floor tracking and rollover persistence, deferred ACTIVITY_END cross-turn protection, dual input/output pause boundaries and live hot-reload for Gemini 4 Live Translate, strict FIFO ordering and <100ms commit padding for OpenAI Realtime, and codepoint-safe BPE overlap rollback for local Qwen3-ASR
- Added native Gemini Helium tagged-line live protocol (P, O:, T:, A:, R:, K, S) with markdown/fullwidth tolerance and partial-tag leak suppression, forward-monotonic n-gram source grounding against duplicate splits, non-atomic live split previews, unspaced-CJK cursor slicing, mixed-language CaptionLocalLines preservation, code-switch-aware BCP-47 same-language verification, and per-turn (ASR:wrong) source glossary repair
- Hardened translation pool concurrency and session routing with process-monotonic job revisions, maxRev-guarded post-split cancellation and cache seeding, native multi-turn dialogue historyTurns across cloud and local 4B translators, single-line final draft continuity, automatic schema rebuilds on model fallback, ordered WebSocket-to-REST PCM rescue, and clean open-turn reset on transcript clear
- Polished Live Caption animation, scrolling, and hover word lookup on Windows and macOS: sequential 1-to-N multi-line split peeling, period-smoothed and SOV-reordered merge_prev text carry, scroll-anchor fallback when rows fold, strict text/scroll freeze during hover lookup, DirectWrite overhang and UTF-16 surrogate hit-testing on Windows, and VSync-paced MacDisplayFramePacer rendering with RTL CTLine hit-testing and ghost-free carets on macOS

## v1.5.1 (2026-12-21)

- Upgraded Official Gemini default model to Gemini Helium (gemini-helium) across hover lookup, Vision, word alignment, and 2-stage Live Caption with automatic seamless migration from legacy 3.6/3.8 Flash configs, streamlining the Official Gemini Live Caption model selector to Gemini Helium, Gemini 3.5 Flash-Lite, and Gemini 4 Live Translate
- Optimized Gemini Helium wire payloads and compact JSON protocols across hover context, Vision, and Live Caption (schema-free minimal thinking with zero hidden vision thinking leaks, MEDIA_RESOLUTION_LOW default for Vision, Korean/CJK compound stem retention, and compact single-line JSON keys), lowering token usage, cost, and latency while preserving stronger translation and ASR correction quality
- Eliminated Live Caption freezes, dropped turns, and high live delay on bilingual/continuous speech: honored Gemini Live voiceActivity (ACTIVITY_START/ACTIVITY_END) turn boundaries with delayed/concatenated FINAL deduplication and music-pause stall-watchdog protection, upgraded turn-cursor slicing to unbounded anchor search with 4/3-CP suffix fallback and silent-reset recovery, enabled adaptive TTFB hedging and progressive SSE replace streaming on live cloud calls with snappier 300ms/1050ms cloud cadence, added speculative-cancel anti-starvation, fixed merge_prev to measure true inter-turn silence gaps (createdAtMs) with live cloud <prev> folding, and restored standard-tier context warmup
- Hardened Live Caption for noisy/BGM-heavy videos and finalized multi-line replies: added automatic failover to Gemini Live manual activity signaling (automaticActivityDetection.disabled with activityStart/activityEnd), a bounded post-ACTIVITY_END watchdog, and a lower low-volume audio wake floor so quiet or BGM-backed videos (including Chinese and multilingual streams) are captured continuously; also added flat-array pair recovery, clearer 2D-pair prompting, and tail-only merge_prev guards so source text never leaks into finalized translations

## v1.5.0 (2026-12-21)

- Added a selectable Gemini Live Caption Translation Model option in Official Gemini Settings (Windows & macOS), letting you choose between Live Transcribe + Gemini 3.6 Flash (balanced quality at ~8x lower cost), 3.8 Flash (highest Flash quality), 3.5 Flash-Lite (fastest & lowest cost), or direct Gemini Live Translate (gemini-4-live-translate)
- Upgraded 2-stage Cloud Gemini Live Caption to structured CaptionLiveDelta JSON streaming (append/replace/keep/already_target_lang, semantic line-break commits, and finalized-turn mid-sentence pause merge) with native BCP-47 same-language skipping and anchor-tracked turn cursors for real-time translation with stable reading focus
- Upgraded Local Offline Live Caption (Qwen3-ASR 1.7B + Qwen3.5-4B) to structured GBNF CaptionLocalLines JSON with pure model-driven semantic line breaking, native same-language detection, 2-decode language confirmation with BPE-token-safe monotonic assistant prefill, zero-rewind breath-pause window sliding, and finalized-turn merge_prev auto-correction
- Removed content-based line-splitting heuristics in favor of pure model outputs guarded by strict head+tail source grounding and <prev> echo stripping, prioritized spoken domain terms in Context Reasoner glossaries, and upgraded CaptionTextAnimator split-carry translation snapping and large-rewrite snapping to eliminate jarring deletion sweeps

## v1.4.0 (2026-12-20)

- Upgraded Gemini Live Caption bilingual and translation-only modes to native Gemini Live Translate (gemini-4-live-translate) over a single 60-minute WebSocket: simultaneous append-only transcription and translation (~180–380 ms lag, zero repeated translation rewrites), native same-language skipping, rich topic + glossary system instructions, zero-allocation audio-frame fast-path, session resumption & context compression, and automatic fallback to gemini-transcribe-live-1 with native 500 ms neural VAD
- Redesigned the Live Caption streaming engine around canonical turn-level adapters and pure model-driven line breaking with anchored minimal-diff LCS in-place editing, live <draft> continuity for 2-stage translators, native monotonic prefix prefill for local Qwen3-ASR, and single-thread full-GPU offload cutting local ASR CPU usage by 34x while accelerating inference by 18%
- Upgraded multilingual hover lookup and word alignment with a Win32 UIA selectable text picker, LLM-driven cross-script semantic word alignment, out-of-dictionary neighbor-word hijack protection, separated scene vs. cursor sentence scope with post-LLM cursor-line grounding, and refined contextual TTS language routing
- Improved macOS WindowServer and Live Caption rendering efficiency (-31% WindowServer CPU over video by removing SCStream visual filtering, retained CoreAnimation layers on MacCaptionPanel, removal of redundant dynamic shadows and Card-mode behind-window blur) alongside macOS TTS, system dictionary, screen capture, and Accessibility cancellation hardening

## v1.3.0 (2026-12-19)

- Added real-time streaming Live Caption & bilingual subtitles on Windows and macOS with dual-stream system + microphone audio capture, low-latency WebSocket ASR (Gemini Live with zero-drop pre-warmed session rotation & Local-Agreement stability confirmation, OpenAI Realtime, and Deepgram), visual/dialogue context sensing, backspace-retype auto-correction, LaTeX/Markdown normalization, frosted liquid-glass hover overlay, direct hover word lookup inside captions, click-through lock, Retina vector toolbar icons, and VSync-paced drag/resize
- Simplified official Gemini and OpenAI Cloud API setup in Onboarding and Settings—just paste an API key to auto-configure hover lookup, Vision, Smart Cloud Pipeline, Live Caption, and Cloud TTS, while retaining full Custom API support
- Cut macOS Vision OCR latency 30–50x via zero-copy cursor-band cropping, Fast mode with Accurate fallback, and ScreenCaptureKit BGRA caching; fixed the macOS trackpad/Force Touch HIToolbox crash by moving CGEventTap to the main run loop; and hardened macOS audio capture, AAC encoding, and WebSocket lifecycle locking
- Replaced idle polling with event-driven on-demand VSync wakeups (0 Hz idle sleep) and uncapped Windows/macOS UI animations, scrolling, and overlay dragging to native monitor refresh rates (60–500 Hz), added input-first anti-freeze pacing, moved model/dictionary disk scans and config saves off the UI thread, and reduced idle background threads from 23 to 8
- Hardened cross-script OCR/Vision routing (Cyrillic-as-Latin and kana-stripped Japanese CJK mojibake detection with lazy Vision JPEG fallback in Smart Cloud Pipeline), blocked mojibake AI word replacements, and refined multilingual word-highlight geometry across 14 scripts and HiDPI/Retina displays

## v1.2.2 (2026-12-17)

- Upgraded the Smart Cloud Pipeline to stream contextual meanings, LLM-cleaned source sentences, and live translations progressively while smart-gating redundant Decision API calls on prose, using multi-line spatial OCR blocks so the LLM cleanly strips UI/translation banners, author headers, @handles, and adjacent sentences in any language
- Added universal Unicode letter/combining-mark support (restoring full sentence context and highlights for Thai and unspaced scripts), Japanese cross-script OCR/Vision escalation with automatic Chinese CC-CEDICT disambiguation, same-baseline inline-code OCR coalescing, and reliable Phase-2 bidirectional word alignment across repeated words and inline quotes
- Synchronized popup scrolling and animations directly to the monitor's compositor VBlank clock with device-pixel snapping, crisp aliased sticky-header clipping, zero artificial framerate cap, and native Windows/macOS system wheel scroll distance
- Eliminated remaining UI/hook blocking calls, accelerated dictionary index-only lookups and HDR screen capture, coalesced history disk writes, and hardened HTTP connection pooling, retry budgets, and model/dictionary downloaders

## v1.2.1 (2026-12-16)

- Fixed incomplete Smart Multi-API translations and latency spikes on Gemini 3.7/3.8 Flash by using thinkingBudget: 0 (with safe LOW fallback and higher token floors), adding strict truncation/completeness guards, and streaming rich contextual meanings from the fast translation track
- Accelerated background word alignment by keeping it on fast Flash models with a ~50% leaner prompt, tightened Vision and Text prompts for consistent IPA/POS formatting and natural translations, and surfaced streaming phonetic/definition gap-fills earlier
- Hardened OCR sentence extraction around dotted inline code, wrapped decimals, number-unit endings, and inline parentheses, with automatic Vision/paragraph boundary recovery whenever an OCR excerpt is unbalanced or truncated

## v1.2.0 (2026-12-16)

- Added Smart Multi-API Cloud Acceleration for hover lookups (pairing fast Decision API sense selection with a dedicated translation model), automatic Gemini 3.6/3.8 thinking-level negotiation, and non-destructive provider presets that only fill blank model fields
- Accelerated screenshot and Vision pickup with progressive SSE streaming (showing the recognized word and contextual meaning as soon as they arrive), a ~55% slimmer Vision prompt, pre-hold JPEG encoding, and removal of sequential pre-Vision stalls
- Added Streaming Cloud Neural TTS (supporting Gemini streaming TTS and OpenAI-compatible TTS with local disk caching and automatic fallback to system voices) on both Windows and macOS
- Added live-stream and game-chat speaker nickname stripping (even without colons), cleaner inflection-stub dictionary resolution, and improved preposition word alignment

## v1.1.0 (2026-12-15)

- Added high-confidence AI spelling typo correction across both hover pickup and Main Window search, showing a correction chip with full dictionary definitions while storing only the corrected word in history
- Upgraded lookup history with per-word deduplication, lookup counts, and newest-first multi-context encounter lists that merge duplicate sentences and redundant meanings while keeping history pills clean without hover tooltips or app labels
- Omitted redundant sentence translations when the captured sentence is already in your target language, showing only the contextual meaning and highlighted original sentence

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
