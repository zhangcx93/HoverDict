#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

namespace hoverdict {

struct PointI {
    int x = 0;
    int y = 0;
};

struct RectI {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    int width() const { return right - left; }
    int height() const { return bottom - top; }
    bool empty() const { return right <= left || bottom <= top; }
    bool contains(int x, int y, int padX = 0, int padY = 0) const {
        return x >= (left - padX) && x <= (right + padX) &&
               y >= (top - padY) && y <= (bottom + padY);
    }
};

struct RectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    float width() const { return right - left; }
    float height() const { return bottom - top; }
    bool empty() const { return right <= left || bottom <= top; }
    bool contains(float x, float y) const {
        return x >= left && x <= right && y >= top && y <= bottom;
    }
};

inline RectI clampAndRebalanceRect(int cx, int cy, int halfW, int halfH, const RectI& bounds) {
    int l = cx - halfW, r = cx + halfW;
    int t = cy - halfH, b = cy + halfH;
    if (l < bounds.left)   { r += (bounds.left - l); l = bounds.left; }
    if (r > bounds.right)  { l -= (r - bounds.right); r = bounds.right; }
    if (t < bounds.top)    { b += (bounds.top - t); t = bounds.top; }
    if (b > bounds.bottom) { t -= (b - bounds.bottom); b = bounds.bottom; }
    return { std::max(bounds.left, l), std::max(bounds.top, t),
             std::min(bounds.right, r), std::min(bounds.bottom, b) };
}

struct ScreenContext {
    std::string surfaceKind;     // "window", "fullscreen", "desktop", "taskbar"
    std::string windowTitle;     // Top-level window title under cursor (e.g. "Spotify", "Elden Ring")
    std::string processName;     // Executable basename (e.g. "Spotify.exe", "chrome.exe", "explorer.exe")
    RectI targetWindowRect;      // Physical screen rect of target top-level window (empty for desktop/taskbar)

    bool empty() const {
        return surfaceKind.empty() && windowTitle.empty() && processName.empty();
    }
};

struct CapturedImage {
    int width = 0;
    int height = 0;
    // Physical screen origin of pixel (0, 0)
    int screenX = 0;
    int screenY = 0;
    // Cursor location in physical screen coordinates
    int cursorX = 0;
    int cursorY = 0;
    // Monitor DPI at cursor (screen-coordinate units per DIP * 96: Windows monitor DPI; macOS 96 in point space)
    uint32_t dpi = 96;
    // Pixel density ratio of `bgra` pixels per screen coordinate unit (1.0 on Windows; 2.0 on macOS Retina)
    float pixelScale = 1.0f;
    // Monitor bounding rects in physical screen coords
    RectI monitorRect;
    RectI workRect;
    bool isFullscreenApp = false;
    ScreenContext context;
    // Anchor & capture-backend metadata for smart word-highlight content-loss monitoring
    uintptr_t targetRootHwnd = 0;
    uintptr_t foregroundHwnd = 0;
    bool capturedViaDxgi = false;
    bool capturedHdr = false;
    // BGRA8 top-down tightly packed (stride = width * 4)
    std::vector<uint8_t> bgra;

    bool valid() const {
        return width > 0 && height > 0 && bgra.size() == static_cast<size_t>(width) * height * 4;
    }

    // Copies lightweight geometry, monitor, DPI, and window context without copying `bgra` pixels.
    CapturedImage cloneMetadata() const {
        CapturedImage meta;
        meta.width = width;
        meta.height = height;
        meta.screenX = screenX;
        meta.screenY = screenY;
        meta.cursorX = cursorX;
        meta.cursorY = cursorY;
        meta.dpi = dpi;
        meta.pixelScale = pixelScale;
        meta.monitorRect = monitorRect;
        meta.workRect = workRect;
        meta.isFullscreenApp = isFullscreenApp;
        meta.context = context;
        meta.targetRootHwnd = targetRootHwnd;
        meta.foregroundHwnd = foregroundHwnd;
        meta.capturedViaDxgi = capturedViaDxgi;
        meta.capturedHdr = capturedHdr;
        return meta;
    }
};

struct OcrWordBox {
    std::string text;      // UTF-8
    RectI screenRect;      // Physical screen coordinates
};

struct OcrLineBox {
    std::string text;
    std::vector<OcrWordBox> words;
    RectI screenRect;
};

struct OcrHit {
    bool found = false;
    std::string word;            // Cleaned lookup token (any prioritized script)
    std::string rawToken;        // Exact OCR token under cursor
    std::string hoveredWordPart; // Non-empty when `word` spans multiple lines and `wordRect` covers only the hovered half
    RectI wordRect;              // Screen rect of hovered word (or hovered half when cross-line)
    std::vector<RectI> extraWordRects; // Additional screen rects for cross-line hyphenated/wrapped words
    RectI paragraphRect;         // Screen rect of clustered paragraph containing hovered word
    std::string sentence;        // Extracted containing sentence (or local line text when not in a sentence)
    std::string sentenceLines;   // Optional \n-separated line-preserving draft when sentence spans >= 2 OCR lines
    std::string paragraphContext; // Full clustered paragraph around `sentence` when wider than `sentence` (for LLM boundary recovery)
    std::string hoveredLine;     // Unformatted single hovered line around cursor (structured source for cursor grounding)
    std::string spatialLinesContext; // Nearby OCR lines in reading order with layout cues & [CUR] [[word]] marker for LLM semantic judgment
    size_t wordOffsetInSentence = std::string::npos;
    size_t wordLenInSentence = 0;
    size_t wordOffsetInParagraph = std::string::npos;
    size_t wordLenInParagraph = 0;
    size_t wordOffsetInLine = std::string::npos;
    size_t wordLenInLine = 0;
    bool isProvisionalCjkChar = false; // Single CJK char awaiting LLM/VLM compound expansion
    bool fromDirectText = false;       // True when picked directly from OS selectable text (UIA/AX/Edit), not pixel OCR
    bool hasSentenceContext = false;   // True when hovered word sits inside a real sentence/clause/statement
    bool sentenceTruncated = false;    // True when extracted sentence hit max-length clamp mid-sentence
    bool hasUninstalledRequestedScript = false; // True when requested non-Latin source script lacks an installed local OCR pack
    int lineSubstantiveWords = 0;      // Count of substantive word/segment units on the hovered OCR line
    int lineKnownWords = 0;            // Count of offline-dictionary-recognized multi-char words on the hovered OCR line
    std::vector<OcrWordBox> lineWords; // OCR word boxes from the hovered line (for LLM highlight refinement)
    std::vector<OcrWordBox> prevLineWords; // Boundary word boxes from preceding line (cross-line LLM refinement)
    std::vector<OcrWordBox> nextLineWords; // Boundary word boxes from following line (cross-line LLM refinement)
    std::vector<std::string> nearbyUiTexts; // Concise nearby OCR labels outside hovered paragraph
    std::string visualGlyphHint;       // Optional high-confidence local pixel-stroke CJK match hint
    bool ocrContradictedByGlyphMatch = false; // True when pixel-stroke geometry decisively contradicts provisional OCR char
    double elapsedMs = 0.0;
};

struct DictSense {
    std::string pos;       // e.g. "n.", "v.", "adj."
    std::string zh;        // Chinese definition
    std::string en;        // Optional concise English definition
};

struct DictRichSection {
    std::string heading;             // e.g. "adj.", "n.", "PHRASES", "DERIVATIVES", "ORIGIN", or ""
    std::vector<std::string> lines;  // Full formatted lines (numbered senses, ▸ examples, • sub-senses, notes)
    bool isAppendix = false;         // True for supplementary sections (phrases, collocations, notes, derivatives, origin)
};

struct DictSourceBlock {
    std::string source;              // Real dictionary name (e.g. "牛津英汉汉英词典", "Oxford Dictionary of English", "ECDICT Core")
    std::string headwordLang;        // Headword language inferred at load time ("en", "zh", or "" if multilingual/unspecified)
    std::string headword;            // Headword in this dictionary (may differ, e.g. "Apple Inc." or lemma)
    std::string phonetic;            // Phonetic / Pinyin from this dictionary
    std::string tags;                // Optional exam / frequency tags from this dictionary
    std::vector<DictSense> senses;   // Structured concise senses
    std::vector<DictSense> enSenses; // Optional English senses
    std::vector<DictRichSection> fullSections; // Complete untruncated content (all senses, examples, phrases, derivatives, origin)
    std::string rawFallback;         // Fallback raw text when unstructured
};

struct DictEntry {
    bool found = false;
    bool aiFilledPhonetic = false; // True when phonetic was filled by LLM
    bool aiFilledSenses = false;   // True when lexical senses were filled by LLM
    std::string headword;
    std::string queriedWord;
    std::string lemma;          // Non-empty if resolved via lemmatization
    std::string typoOriginal;   // Non-empty when corrected from an unmistakable spelling typo (e.g. "Juestic")
    std::string phonetic;       // IPA, tone-marked Pinyin, or reading (e.g. "ɪˈfemərəl" / "shén jīng")
    std::string tags;           // e.g. "CET6 · GRE"
    std::string source;         // Primary dictionary name (e.g. "牛津英汉汉英词典", "ECDICT Core")
    std::string headwordLang;   // Primary dictionary headword language ("en", "zh", or "")
    std::vector<DictSense> senses;   // Primary concise definitions (used for AI context & compact fallback)
    std::vector<DictSense> enSenses; // Optional English definitions (used when translate-to is non-Chinese)
    std::string rawFallback;    // Fallback raw text for unstructured StarDict/MDX
    std::vector<DictSourceBlock> dictBlocks; // All matched dictionaries in priority order with complete content
    std::vector<std::string> spellingSuggestions; // Top close offline-dictionary neighbors when lookup missed (evidence for LLM typo judgment)
};

struct TextSpan {
    size_t start = 0;   // UTF-16 code unit offset (or byte offset before conversion)
    size_t length = 0;
    bool operator==(const TextSpan& o) const { return start == o.start && length == o.length; }
};

struct HighlightedText {
    std::string text;               // Clean UTF-8 text with [[...]] markers removed
    std::vector<TextSpan> highlights; // Byte spans in `text`
};

struct WordAlignment {
    std::vector<TextSpan> sourceSpans;      // Byte spans in sentence.text
    std::vector<TextSpan> translationSpans; // Byte spans in translation.text
    bool operator==(const WordAlignment& o) const {
        return sourceSpans == o.sourceSpans && translationSpans == o.translationSpans;
    }
};

struct AiExplainResult {
    bool ok = false;
    std::string word;                   // Confirmed / VLM-corrected / typo-corrected word
    std::string sourceLang;             // LLM-detected / context-inferred language code of source word/sentence (e.g. "ja", "ko", "zh-CN", "fr")
    std::string typoOf;                 // Original misspelled surface token when confirmed as a spelling typo
    std::string phonetic;               // LLM-filled pronunciation (tone-marked Pinyin / IPA / Kana+IPA)
    std::string lemma;                  // LLM-filled base/dictionary form when `word` is inflected
    std::string dictDef;                // LLM-filled concise POS + lexical definitions when offline dict missed
    HighlightedText sentence;           // Source sentence with hovered word highlighted (empty if not in a sentence)
    HighlightedText translation;        // Translated sentence with corresponding word highlighted (empty if not in a sentence)
    std::vector<WordAlignment> alignments; // Bidirectional word/phrase alignment map between `sentence` and `translation`
    std::string contextMeaning;         // Concise contextual explanation grounded in full visual/app/text context
    std::string providerLabel;          // e.g. "Local VLM" or "OpenAI API"
    std::string errorMessage;
    double elapsedMs = 0.0;
    bool isPartial = false;             // True for early progressive stage updates (e.g. fast sense before translation)
    bool hasLlmAlignments = false;      // True when `alignments` came from an explicit LLM alignment array (not auto-seed)
    int matchedSenseIdx = -1;           // Optional 0-based index into extracted offline SenseCandidates when disambiguated

    bool hasSentence() const {
        return !sentence.text.empty() || !translation.text.empty();
    }
};

enum class AiProvider {
    BuiltinLocal = 0,   // "builtin_local"  — HoverDict managed llama-server (official GGUF models)
    ExternalLocal = 1,  // "external_local" — External local server (Ollama, LM Studio, custom local URL)
    CloudApi = 2,       // "cloud_api"      — Cloud or custom OpenAI-compatible API endpoint
    Off = 3             // "off"            — Offline dictionaries only (AI disabled)
};

enum class CloudApiMode {
    GeminiOfficial  = 0, // "gemini"  — Official Google Gemini API (key-only; auto-managed official models)
    BailianOfficial = 1, // "bailian" — Official Alibaba Cloud Bailian / Qwen API (key-only; auto-managed official models)
    OpenAiOfficial  = 2, // "openai"  — Official OpenAI API (key-only; auto-managed official models)
    Custom          = 3  // "custom"  — Custom / third-party API endpoint & manual model names
};

inline std::string aiProviderToString(AiProvider p) {
    switch (p) {
        case AiProvider::BuiltinLocal:  return "builtin_local";
        case AiProvider::ExternalLocal: return "external_local";
        case AiProvider::CloudApi:      return "cloud_api";
        case AiProvider::Off:           return "off";
    }
    return "builtin_local";
}

inline std::string cloudApiModeToString(CloudApiMode m) {
    switch (m) {
        case CloudApiMode::GeminiOfficial:  return "gemini";
        case CloudApiMode::BailianOfficial: return "bailian";
        case CloudApiMode::OpenAiOfficial:  return "openai";
        case CloudApiMode::Custom:          return "custom";
    }
    return "custom";
}

struct ManagedLlamaConfig {
    bool autoStart = false;
    std::string serverExe;            // Path to llama-server.exe
    std::string modelPath;            // Path to primary/vision GGUF model
    std::string mmprojPath;           // Path to mmproj GGUF for vision
    std::string modelAlias;           // API model alias (falls back to ai.model)
    int port = 18080;
    int gpuLayers = 99;
    int ctxSize = 4096;

    // Hardware acceleration control for built-in llama-server:
    // "auto" = best available (GPU -> NPU -> CPU)
    // "gpu"  = GPU offload (Vulkan / CUDA / ROCm / SYCL)
    // "npu"  = NPU offload (OpenVINO / QNN / Hexagon / DirectML if runtime supports it, else safe CPU fallback)
    // "cpu"  = Pure CPU (--device none -ngl 0 --no-mmproj-offload --no-op-offload)
    std::string accelMode = "auto";
    std::string accelDevice;          // Optional explicit --device override (e.g. "Vulkan0", "HTP0")
    std::string flashAttn = "auto";   // "auto", "on", "off"
    int cpuThreads = 0;               // 0 = auto

    // Optional managed second llama-server for split-mode dedicated translator
    bool translateAutoStart = false;
    std::string translateModelPath;   // Path to dedicated translator GGUF model
    std::string translateModelAlias;  // API model alias (falls back to ai.translateModel)
    int translatePort = 18081;
    int translateGpuLayers = 99;
    int translateCtxSize = 2048;

    bool operator==(const ManagedLlamaConfig& o) const {
        auto tie = [](const ManagedLlamaConfig& c) {
            return std::tie(c.autoStart, c.serverExe, c.modelPath, c.mmprojPath, c.modelAlias,
                            c.port, c.gpuLayers, c.ctxSize, c.accelMode, c.accelDevice,
                            c.flashAttn, c.cpuThreads, c.translateAutoStart, c.translateModelPath,
                            c.translateModelAlias, c.translatePort, c.translateGpuLayers, c.translateCtxSize);
        };
        return tie(*this) == tie(o);
    }
    bool operator!=(const ManagedLlamaConfig& o) const { return !(*this == o); }
};

struct AiConfig {
    bool enabled = true;
    // Exclusive active provider: "builtin_local", "external_local", "cloud_api", "off"
    std::string provider = "builtin_local";
    // Legacy/pipeline mode kept synchronized for backwards compatibility:
    // "local_vlm", "local_split", "openai_api", "off"
    std::string mode = "local_vlm";
    bool visionEnabled = true;

    // Selected built-in local model IDs (empty translate ID = use vision model for both;
    // empty TTS ID = OS built-in System voice)
    std::string activeVisionModelId;
    std::string activeTranslateModelId;
    std::string activeSpeechModelId;
    std::string activeTtsModelId;
    bool translateIsDedicatedMt = false;

    // Built-in / legacy primary endpoint (OpenAI-compatible /v1/chat/completions)
    std::string endpoint = "http://127.0.0.1:18080/v1/chat/completions";
    std::string model = "qwen3-vl-4b";
    std::string apiKey;

    // Built-in / legacy optional dedicated translation endpoint (when mode == "local_split")
    std::string translateEndpoint = "http://127.0.0.1:18081/v1/chat/completions";
    std::string translateModel;
    std::string translateApiKey;

    // External local server profile (Ollama / LM Studio / custom local OpenAI-compatible server)
    // Preserved independently so switching providers never overwrites user URLs/models!
    std::string externalEndpoint = "http://127.0.0.1:11434/v1/chat/completions";
    std::string externalModel;
    std::string externalApiKey;
    std::string externalTranslateEndpoint;
    std::string externalTranslateModel;
    std::string externalTranslateApiKey;
    bool externalVisionEnabled = true;

    // External Local Live Caption Speech (ASR):
    // "builtin"  = On-demand local Speech model (Model Library) or audio-capable primary omni model
    // "external" = External ASR server (/v1/audio/transcriptions, /inference, or /v1/chat/completions input_audio)
    std::string externalAsrMode = "builtin";
    std::string externalAsrEndpoint;      // Optional; blank inherits externalEndpoint
    std::string externalAsrModel;         // e.g. "whisper-1", "qwen3-asr", "gemma4:e2b"
    std::string externalAsrApiKey;        // Optional; blank inherits externalApiKey

    // External Local Pronunciation Voice (TTS):
    // "system"   = OS built-in voice (WinRT / AVSpeech)
    // "builtin"  = On-demand local neural TTS model from Model Library (activeTtsModelId)
    // "external" = External TTS server (/v1/audio/speech or llama-server /tts)
    std::string externalTtsMode = "system";
    std::string externalTtsEndpoint;      // Optional; blank inherits externalEndpoint
    std::string externalTtsModel;         // e.g. "kokoro", "tts-1"
    std::string externalTtsVoice;         // e.g. "af_heart", "alloy"
    std::string externalTtsApiKey;        // Optional; blank inherits externalApiKey
    double externalTtsSpeed = 1.0;        // Speaking rate (0.5..2.0)

    // Cloud / Custom OpenAI-compatible API profile (used when provider == "cloud_api")
    // Cloud API mode: "gemini" (official Gemini key-only), "openai" (official OpenAI key-only),
    // "custom" (manual endpoint & model names), or "" (auto-inferred from endpoint/models for legacy configs).
    std::string cloudApiMode;
    std::string cloudEndpoint = "https://api.openai.com/v1/chat/completions";
    std::string cloudModel = "gpt-4o-mini";
    std::string cloudApiKey;
    bool cloudVisionEnabled = true;
    // Generalized Cloud multi-API / smart parallel pipeline (optional; blank models reuse cloudModel)
    bool cloudFastPipeline = false;
    std::string cloudTranslateModel;     // Optional fast translator (e.g. "gemini-helium"; empty = cloudModel)
    std::string cloudDecisionModel;      // Optional fast classifier/decision model (e.g. "gemini-decision-2")

    // Decoupled per-provider Cloud profiles so switching between Gemini, Bailian, OpenAI, and Custom
    // never overwrites another provider's API key, endpoint, translation model, or TTS voice settings.
    std::string geminiApiKey;
    std::string geminiTranslateOption;
    std::string geminiTtsVoice = "Kore";
    double geminiTtsSpeed = 1.0;
    std::string geminiTtsStyle;          // "", "clear", "warm", "calm", "cheerful"
    std::string bailianApiKey;
    std::string bailianTranslateOption;
    std::string bailianTtsVoice; // Empty = Smart Auto (longanlingxin_v3.1 multilingual + Abby/Emily EN)
    double bailianTtsSpeed = 1.0;
    double bailianTtsPitch = 1.0;
    std::string openaiApiKey;
    std::string openaiTtsVoice = "coral";
    double openaiTtsSpeed = 1.0;
    std::string openaiTtsStyle;          // "", "clear", "warm", "calm", "cheerful"
    std::string customCloudEndpoint;
    std::string customCloudModel;
    std::string customCloudApiKey;
    bool customCloudFastPipeline = false;
    std::string customCloudTranslateModel;
    std::string customCloudDecisionModel;
    std::string customCloudTtsModel;
    std::string customCloudTtsVoice;
    double customCloudTtsSpeed = 1.0;

    // Decoupled per-model-family Built-in Local Neural TTS voices & speaking speed
    std::string localTtsVoiceKokoro;             // Empty = Auto (US af_heart / UK bf_emma)
    double localTtsSpeedKokoro = 1.0;
    std::string localTtsVoiceLfm = "female";     // "female" or "male"
    double localTtsSpeedLfm = 1.0;
    std::string localTtsVoiceTinyVoca = "F2";    // "F2" or "M2"
    double localTtsSpeedTinyVoca = 1.0;
    std::string localTtsVoiceCustom;             // Empty = GGUF model default
    double localTtsSpeedCustom = 1.0;

    // Hugging Face model market download settings
    std::string hfMirrorUrl = "https://huggingface.co";
    std::string hfToken;

    int timeoutMs = 20000;
    ManagedLlamaConfig managedLlama;

    AiProvider effectiveProvider() const {
        if (!enabled || provider == "off") return AiProvider::Off;
        if (provider == "cloud_api") return AiProvider::CloudApi;
        if (provider == "external_local") return AiProvider::ExternalLocal;
        if (provider == "builtin_local") return AiProvider::BuiltinLocal;
        // Fallback for uninitialized legacy structs where `provider` is empty/unrecognized
        if (mode == "off") return AiProvider::Off;
        if (mode == "openai_api") return AiProvider::CloudApi;
        return managedLlama.autoStart ? AiProvider::BuiltinLocal : AiProvider::ExternalLocal;
    }

    std::string effectivePrimaryEndpoint() const {
        switch (effectiveProvider()) {
            case AiProvider::CloudApi:      return cloudEndpoint;
            case AiProvider::ExternalLocal: return externalEndpoint;
            case AiProvider::BuiltinLocal:  return endpoint;
            case AiProvider::Off:           return {};
        }
        return {};
    }

    std::string effectivePrimaryModel() const {
        switch (effectiveProvider()) {
            case AiProvider::CloudApi:      return cloudModel;
            case AiProvider::ExternalLocal: return externalModel;
            case AiProvider::BuiltinLocal:  return model;
            case AiProvider::Off:           return {};
        }
        return {};
    }

    std::string effectivePrimaryApiKey() const {
        switch (effectiveProvider()) {
            case AiProvider::CloudApi:      return cloudApiKey;
            case AiProvider::ExternalLocal: return externalApiKey;
            case AiProvider::BuiltinLocal:  return apiKey;
            case AiProvider::Off:           return {};
        }
        return {};
    }

    bool effectiveVisionEnabled() const {
        switch (effectiveProvider()) {
            case AiProvider::CloudApi:      return cloudVisionEnabled;
            case AiProvider::ExternalLocal: return externalVisionEnabled;
            case AiProvider::BuiltinLocal:  return visionEnabled;
            case AiProvider::Off:           return false;
        }
        return false;
    }

    bool effectiveIsSplit() const {
        AiProvider p = effectiveProvider();
        if (p == AiProvider::BuiltinLocal)  return mode == "local_split" && !translateEndpoint.empty() && !translateModel.empty();
        if (p == AiProvider::ExternalLocal) {
            return !externalTranslateModel.empty() &&
                   (externalTranslateModel != externalModel ||
                    (!externalTranslateEndpoint.empty() && externalTranslateEndpoint != externalEndpoint));
        }
        return false;
    }

    std::string effectiveTranslateEndpoint() const {
        AiProvider p = effectiveProvider();
        if (p == AiProvider::CloudApi)      return cloudEndpoint;
        if (p == AiProvider::ExternalLocal) return externalTranslateEndpoint.empty() ? externalEndpoint : externalTranslateEndpoint;
        return (p == AiProvider::BuiltinLocal) ? translateEndpoint : std::string{};
    }

    std::string effectiveTranslateModel() const {
        AiProvider p = effectiveProvider();
        if (p == AiProvider::CloudApi)      return cloudTranslateModel.empty() ? cloudModel : cloudTranslateModel;
        if (p == AiProvider::ExternalLocal) return externalTranslateModel;
        return (p == AiProvider::BuiltinLocal) ? translateModel : std::string{};
    }

    std::string effectiveTranslateApiKey() const {
        AiProvider p = effectiveProvider();
        if (p == AiProvider::CloudApi)      return cloudApiKey;
        if (p == AiProvider::ExternalLocal) return externalTranslateApiKey.empty() ? externalApiKey : externalTranslateApiKey;
        return (p == AiProvider::BuiltinLocal) ? translateApiKey : std::string{};
    }

    std::string effectiveExternalAsrEndpoint() const {
        return externalAsrEndpoint.empty() ? externalEndpoint : externalAsrEndpoint;
    }

    std::string effectiveExternalAsrApiKey() const {
        return externalAsrApiKey.empty() ? externalApiKey : externalAsrApiKey;
    }

    std::string effectiveExternalTtsEndpoint() const {
        return externalTtsEndpoint.empty() ? externalEndpoint : externalTtsEndpoint;
    }

    std::string effectiveExternalTtsApiKey() const {
        return externalTtsApiKey.empty() ? externalApiKey : externalTtsApiKey;
    }

    bool isExplicitOfficialCloudMode() const {
        return cloudApiMode == "gemini" || cloudApiMode == "bailian" || cloudApiMode == "openai";
    }

    bool operator==(const AiConfig& o) const {
        auto tie = [](const AiConfig& c) {
            return std::tie(c.enabled, c.provider, c.mode, c.visionEnabled,
                            c.activeVisionModelId, c.activeTranslateModelId, c.activeSpeechModelId,
                            c.activeTtsModelId, c.translateIsDedicatedMt,
                            c.endpoint, c.model, c.apiKey,
                            c.translateEndpoint, c.translateModel, c.translateApiKey,
                            c.externalEndpoint, c.externalModel, c.externalApiKey,
                            c.externalTranslateEndpoint, c.externalTranslateModel, c.externalTranslateApiKey,
                            c.externalVisionEnabled,
                            c.externalAsrMode, c.externalAsrEndpoint, c.externalAsrModel, c.externalAsrApiKey,
                            c.externalTtsMode, c.externalTtsEndpoint, c.externalTtsModel, c.externalTtsVoice,
                            c.externalTtsApiKey, c.externalTtsSpeed,
                            c.cloudApiMode, c.cloudEndpoint, c.cloudModel, c.cloudApiKey, c.cloudVisionEnabled,
                            c.cloudFastPipeline, c.cloudTranslateModel, c.cloudDecisionModel,
                            c.geminiApiKey, c.geminiTranslateOption, c.geminiTtsVoice, c.geminiTtsSpeed, c.geminiTtsStyle,
                            c.bailianApiKey, c.bailianTranslateOption, c.bailianTtsVoice, c.bailianTtsSpeed, c.bailianTtsPitch,
                            c.openaiApiKey, c.openaiTtsVoice, c.openaiTtsSpeed, c.openaiTtsStyle,
                            c.customCloudEndpoint, c.customCloudModel, c.customCloudApiKey,
                            c.customCloudFastPipeline, c.customCloudTranslateModel, c.customCloudDecisionModel,
                            c.customCloudTtsModel, c.customCloudTtsVoice, c.customCloudTtsSpeed,
                            c.localTtsVoiceKokoro, c.localTtsSpeedKokoro,
                            c.localTtsVoiceLfm, c.localTtsSpeedLfm,
                            c.localTtsVoiceTinyVoca, c.localTtsSpeedTinyVoca,
                            c.localTtsVoiceCustom, c.localTtsSpeedCustom,
                            c.hfMirrorUrl, c.hfToken, c.timeoutMs, c.managedLlama);
        };
        return tie(*this) == tie(o);
    }
    bool operator!=(const AiConfig& o) const { return !(*this == o); }
};

struct AppConfig {
    bool enabled = true;
    // Virtual key codes for hold shortcut (default: Ctrl+Shift+Alt)
    std::vector<int> shortcutVks = { 0x11, 0x10, 0x12 }; // VK_CONTROL, VK_SHIFT, VK_MENU
    int holdMs = 200;
    // Background speculative prefetch while holding shortcut:
    // "auto" = enabled automatically for multi-key combos, disabled for single-key shortcuts (e.g. Ctrl)
    // "on"   = always prefetch on key press
    // "off"  = never prefetch before holdMs elapses
    std::string prefetchMode = "auto";

    bool shouldPrefetchOnPress() const {
        if (prefetchMode == "on") return true;
        if (prefetchMode == "off") return false;
        return shortcutVks.size() >= 2;
    }

    // Whole-paragraph region translation (hold mouse button & drag box, or tap snip shortcut)
    bool paragraphTranslateEnabled = true;
    // Mouse button drag trigger (default: Mouse5 / VK_XBUTTON2 = 0x06). Short clicks replay original action.
    // Empty = disabled (keyboard snip shortcut only).
    std::vector<int> paragraphDragVks = { 0x06 }; // VK_XBUTTON2 (Mouse5 / Forward)
    // Keyboard snip shortcut (tap immediately with 0ms hold delay to enter crosshair box-select mode).
    // Default: Ctrl + Shift + Q. Empty = disabled.
    std::vector<int> paragraphShortcutVks = { 0x11, 0x10, 'Q' };

    // Live Caption floating bar settings & toggle shortcut (default: Ctrl + Shift + F7; empty = disabled)
    std::vector<int> captionShortcutVks = { 0x11, 0x10, 0x76 };
    std::string captionSource = "system";       // "system", "mic", "both"
    std::string captionDisplayMode = "bilingual"; // "orig", "trans", "bilingual"
    int captionFontSize = 17;                   // Primary caption font size in DIPs (13..34)
    int captionPosX = -100000;                  // -100000 = auto bottom-center on monitor
    int captionPosY = -100000;
    int captionWidth = 680;                     // Outer width in DIPs (360..1600)
    int captionHeight = 156;                    // Outer height in DIPs (84..680)
    bool captionTransparent = false;            // Fully transparent native-subtitle overlay mode
    bool captionAlwaysOnTop = false;            // Normal-mode Always on Top pin (Transparent mode is always on top by default)
    std::string captionTransFontColor = "white"; // "white", "yellow", "cyan", "green"
    std::string captionTransBgStyle = "outline"; // "outline", "pill", "shadow"
    bool captionUseLiveTranslate = false;        // Gemini Live: false = 2-stage transcribe + translator (default); true = gemini-4-live-translate

    // Theme: "auto", "dark", "light"
    std::string theme = "auto";

    // Popup sizing (in DIPs)
    int popupWidth = 396;
    int popupMinHeight = 96;
    int popupMaxHeight = 440;
    bool autoDismissOnLeave = true;
    bool highlightPickedWord = true;

    // Audio / TTS
    bool autoReadOnHover = false;
    // "us" or "uk"
    std::string ttsAccent = "us";
    std::string ttsVoiceHint;          // Legacy cross-OS voice hint (migrated cleanly into per-OS slots)
    std::string ttsSystemVoiceWin;     // Windows WinRT SpeechSynthesizer voice ID/hint (empty = Auto)
    std::string ttsSystemVoiceMac;     // macOS AVSpeechSynthesizer voice identifier/hint (empty = Auto)
    double ttsSystemSpeed = 1.0;       // OS System TTS speaking speed (0.5..2.0)
    double ttsSystemPitch = 1.0;       // OS System TTS voice pitch (0.5..2.0)
    // Cloud API voice engine (only active when ai.effectiveProvider() == CloudApi):
    // "system" (OS built-in WinRT/AVSpeech) or "cloud" (Cloud Neural TTS w/ disk cache & OS fallback)
    std::string ttsProvider = "system";
    // Active Cloud TTS fields (automatically synced with active CloudApiMode profile;
    // optional overrides for custom endpoints)
    std::string ttsCloudEndpoint;
    std::string ttsCloudModel;
    std::string ttsCloudApiKey;
    std::string ttsCloudVoice = "Kore";

    std::string effectiveSystemTtsVoice() const {
#ifdef __APPLE__
        return !ttsSystemVoiceMac.empty() ? ttsSystemVoiceMac : ttsVoiceHint;
#else
        return !ttsSystemVoiceWin.empty() ? ttsSystemVoiceWin : ttsVoiceHint;
#endif
    }

    void setEffectiveSystemTtsVoice(const std::string& voiceId) {
#ifdef __APPLE__
        ttsSystemVoiceMac = voiceId;
#else
        ttsSystemVoiceWin = voiceId;
#endif
        ttsVoiceHint = voiceId;
    }

    // Local dictionaries (relative to exe dir or absolute path)
    std::vector<std::string> dictionaries = { "dicts/ecdict.hdict" };
    // Multi-dictionary match policy: "first" (primary + backup fallback) or "all" (show all matching dictionaries)
    std::string dictMatchMode = "all";
    // Include host OS built-in dictionary when available (macOS DictionaryServices: Oxford EN-ZH, Oxford EN, Apple Dict)
    bool useSystemDictionary = true;

    // Touchpad lookup gesture (Windows Precision/legacy touchpads & macOS trackpads):
    // "quicklook" (Three-Finger Tap, plus Force Click on Force-Touch devices), "force_click", or "off"
    std::string trackpadLookupGesture = "quicklook";

    // UI display language: "auto" (follows host OS system UI language) or explicit BCP-47 code
    // ("en", "zh-Hans", "zh-Hant", "tr", "ja", "ko", "es", "fr", "de", "ru", "ar", "pt", "it")
    std::string uiLanguage = "auto";

    // Prioritized reading / word-pickup languages (soft tip for fast OCR; any unselected language
    // still works automatically via Vision LLM fallback)
    std::vector<std::string> sourceLanguages = { "en" };

    // Translate-to language for AI explanations & sentence translations
    std::string targetLanguage = "Simplified Chinese";

    // Whether the first-run setup & download tutorial has been completed
    bool onboardingCompleted = false;
    // Persisted onboarding step index (0..3) so relaunching after macOS Screen Recording grant resumes seamlessly
    int onboardingStep = 0;

    // Startup behavior
    bool launchAtStartup = false;
    bool startMinimized = false;
    // Windows opt-in Administrator Mode so global hotkeys & hover pickup cross UIPI into elevated games
    bool runAsAdmin = false;

    // Lookup & search history (false disables history UI, recording, and persistence completely)
    bool historyEnabled = true;

    // Automatically check GitHub Releases for app updates in the background on launch
    bool autoCheckUpdates = true;

    // AI / Context extraction & translation
    AiConfig ai;

    bool operator==(const AppConfig& o) const {
        auto tie = [](const AppConfig& c) {
            return std::tie(c.enabled, c.shortcutVks, c.holdMs, c.prefetchMode,
                            c.paragraphTranslateEnabled, c.paragraphDragVks, c.paragraphShortcutVks,
                            c.captionShortcutVks, c.captionSource, c.captionDisplayMode,
                            c.captionFontSize, c.captionPosX, c.captionPosY, c.captionWidth, c.captionHeight,
                            c.captionTransparent, c.captionAlwaysOnTop, c.captionTransFontColor, c.captionTransBgStyle,
                            c.captionUseLiveTranslate,
                            c.theme, c.popupWidth, c.popupMinHeight, c.popupMaxHeight,
                            c.autoDismissOnLeave, c.highlightPickedWord,
                            c.autoReadOnHover, c.ttsAccent, c.ttsVoiceHint,
                            c.ttsSystemVoiceWin, c.ttsSystemVoiceMac, c.ttsSystemSpeed, c.ttsSystemPitch,
                            c.ttsProvider, c.ttsCloudEndpoint, c.ttsCloudModel, c.ttsCloudApiKey, c.ttsCloudVoice,
                            c.dictionaries, c.dictMatchMode, c.useSystemDictionary, c.trackpadLookupGesture,
                            c.uiLanguage, c.sourceLanguages, c.targetLanguage,
                            c.onboardingCompleted, c.onboardingStep,
                            c.launchAtStartup, c.startMinimized, c.runAsAdmin, c.historyEnabled,
                            c.autoCheckUpdates, c.ai);
        };
        return tie(*this) == tie(o);
    }
    bool operator!=(const AppConfig& o) const { return !(*this == o); }
};

} // namespace hoverdict
