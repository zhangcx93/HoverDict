#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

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

struct PointI {
    int x = 0;
    int y = 0;
};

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
    // Monitor DPI at cursor
    uint32_t dpi = 96;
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
    RectI wordRect;              // Screen rect of hovered word
    RectI paragraphRect;         // Screen rect of clustered paragraph containing hovered word
    std::string sentence;        // Extracted containing sentence (or local line text when not in a sentence)
    size_t wordOffsetInSentence = std::string::npos;
    size_t wordLenInSentence = 0;
    bool isProvisionalCjkChar = false; // Single CJK char awaiting VLM compound expansion
    bool hasSentenceContext = false;   // True when hovered word sits inside a real sentence/clause/statement
    std::vector<std::string> nearbyUiTexts; // Concise nearby OCR labels outside hovered paragraph
    double elapsedMs = 0.0;
};

struct DictSense {
    std::string pos;       // e.g. "n.", "v.", "adj."
    std::string zh;        // Chinese definition
    std::string en;        // Optional concise English definition
};

struct DictEntry {
    bool found = false;
    std::string headword;
    std::string queriedWord;
    std::string lemma;          // Non-empty if resolved via lemmatization
    std::string phonetic;       // IPA or Pinyin (e.g. "ɪˈfem.ər.əl" / "shen2 jing1")
    std::string tags;           // e.g. "CET6 · GRE"
    std::string source;         // Dictionary name (e.g. "ECDICT", "Oxford", "CC-CEDICT")
    std::vector<DictSense> senses;   // Primary definitions (e.g. zh for ECDICT, native for others)
    std::vector<DictSense> enSenses; // Optional English definitions (used when translate-to is non-Chinese)
    std::string rawFallback;    // Fallback raw text for unstructured StarDict/MDX
};

struct TextSpan {
    size_t start = 0;   // UTF-16 code unit offset (or byte offset before conversion)
    size_t length = 0;
};

struct HighlightedText {
    std::string text;               // Clean UTF-8 text with [[...]] markers removed
    std::vector<TextSpan> highlights; // Byte spans in `text`
};

struct AiExplainResult {
    bool ok = false;
    std::string word;                   // Confirmed / VLM-corrected word
    HighlightedText sentence;           // Source sentence with hovered word highlighted (empty if not in a sentence)
    HighlightedText translation;        // Translated sentence with corresponding word highlighted (empty if not in a sentence)
    std::string contextMeaning;         // Concise contextual explanation grounded in full visual/app/text context
    std::string providerLabel;          // e.g. "Local VLM" or "OpenAI API"
    std::string errorMessage;
    double elapsedMs = 0.0;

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

inline std::string aiProviderToString(AiProvider p) {
    switch (p) {
        case AiProvider::BuiltinLocal:  return "builtin_local";
        case AiProvider::ExternalLocal: return "external_local";
        case AiProvider::CloudApi:      return "cloud_api";
        case AiProvider::Off:           return "off";
    }
    return "builtin_local";
}

inline AiProvider aiProviderFromString(const std::string& s) {
    if (s == "builtin_local")  return AiProvider::BuiltinLocal;
    if (s == "external_local") return AiProvider::ExternalLocal;
    if (s == "cloud_api" || s == "openai_api") return AiProvider::CloudApi;
    if (s == "off")            return AiProvider::Off;
    return AiProvider::BuiltinLocal;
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
        return autoStart == o.autoStart &&
               serverExe == o.serverExe &&
               modelPath == o.modelPath &&
               mmprojPath == o.mmprojPath &&
               modelAlias == o.modelAlias &&
               port == o.port &&
               gpuLayers == o.gpuLayers &&
               ctxSize == o.ctxSize &&
               accelMode == o.accelMode &&
               accelDevice == o.accelDevice &&
               flashAttn == o.flashAttn &&
               cpuThreads == o.cpuThreads &&
               translateAutoStart == o.translateAutoStart &&
               translateModelPath == o.translateModelPath &&
               translateModelAlias == o.translateModelAlias &&
               translatePort == o.translatePort &&
               translateGpuLayers == o.translateGpuLayers &&
               translateCtxSize == o.translateCtxSize;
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

    // Selected built-in local model IDs (empty translate ID = use vision model for both)
    std::string activeVisionModelId;
    std::string activeTranslateModelId;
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

    // Cloud / Custom OpenAI-compatible API profile (used when provider == "cloud_api")
    std::string cloudEndpoint = "https://api.openai.com/v1/chat/completions";
    std::string cloudModel = "gpt-4o-mini";
    std::string cloudApiKey;
    bool cloudVisionEnabled = true;

    // Hugging Face model market download settings
    std::string hfMirrorUrl = "https://huggingface.co";
    std::string hfToken;

    int timeoutMs = 20000;
    ManagedLlamaConfig managedLlama;

    AiProvider effectiveProvider() const {
        if (!enabled || provider == "off" || mode == "off") return AiProvider::Off;
        if (provider == "cloud_api" || mode == "openai_api") return AiProvider::CloudApi;
        if (provider == "external_local") return AiProvider::ExternalLocal;
        if (provider == "builtin_local") return AiProvider::BuiltinLocal;
        // Fallback for uninitialized legacy structs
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
        if (p == AiProvider::BuiltinLocal) {
            return mode == "local_split" && !translateEndpoint.empty() && !translateModel.empty();
        }
        if (p == AiProvider::ExternalLocal) {
            return !externalTranslateModel.empty() && externalTranslateModel != externalModel;
        }
        return false;
    }

    std::string effectiveTranslateEndpoint() const {
        AiProvider p = effectiveProvider();
        if (p == AiProvider::ExternalLocal) {
            return externalTranslateEndpoint.empty() ? externalEndpoint : externalTranslateEndpoint;
        }
        if (p == AiProvider::BuiltinLocal) {
            return translateEndpoint;
        }
        return {};
    }

    std::string effectiveTranslateModel() const {
        AiProvider p = effectiveProvider();
        if (p == AiProvider::ExternalLocal) return externalTranslateModel;
        if (p == AiProvider::BuiltinLocal)  return translateModel;
        return {};
    }

    std::string effectiveTranslateApiKey() const {
        AiProvider p = effectiveProvider();
        if (p == AiProvider::ExternalLocal) {
            return externalTranslateApiKey.empty() ? externalApiKey : externalTranslateApiKey;
        }
        if (p == AiProvider::BuiltinLocal) return translateApiKey;
        return {};
    }

    bool operator==(const AiConfig& o) const {
        return enabled == o.enabled &&
               provider == o.provider &&
               mode == o.mode &&
               visionEnabled == o.visionEnabled &&
               activeVisionModelId == o.activeVisionModelId &&
               activeTranslateModelId == o.activeTranslateModelId &&
               translateIsDedicatedMt == o.translateIsDedicatedMt &&
               endpoint == o.endpoint &&
               model == o.model &&
               apiKey == o.apiKey &&
               translateEndpoint == o.translateEndpoint &&
               translateModel == o.translateModel &&
               translateApiKey == o.translateApiKey &&
               externalEndpoint == o.externalEndpoint &&
               externalModel == o.externalModel &&
               externalApiKey == o.externalApiKey &&
               externalTranslateEndpoint == o.externalTranslateEndpoint &&
               externalTranslateModel == o.externalTranslateModel &&
               externalTranslateApiKey == o.externalTranslateApiKey &&
               externalVisionEnabled == o.externalVisionEnabled &&
               cloudEndpoint == o.cloudEndpoint &&
               cloudModel == o.cloudModel &&
               cloudApiKey == o.cloudApiKey &&
               cloudVisionEnabled == o.cloudVisionEnabled &&
               hfMirrorUrl == o.hfMirrorUrl &&
               hfToken == o.hfToken &&
               timeoutMs == o.timeoutMs &&
               managedLlama == o.managedLlama;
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
    // "winrt" or "online_with_fallback"
    std::string ttsMode = "winrt";
    // "us" or "uk"
    std::string ttsAccent = "us";
    std::string ttsVoiceHint;

    // Local dictionaries (relative to exe dir or absolute path)
    std::vector<std::string> dictionaries = { "dicts/ecdict.hdict" };

    // UI display language: "auto" (follows Windows system UI language) or explicit BCP-47 code
    // ("en", "zh-Hans", "zh-Hant", "tr", "ja", "ko", "es", "fr", "de", "ru", "ar", "pt", "it")
    std::string uiLanguage = "auto";

    // Prioritized reading / word-pickup languages (soft tip for fast OCR; any unselected language
    // still works automatically via Vision LLM fallback)
    std::vector<std::string> sourceLanguages = { "en" };

    // Translate-to language for AI explanations & sentence translations
    std::string targetLanguage = "Simplified Chinese";

    // Whether the first-run setup & download tutorial has been completed
    bool onboardingCompleted = false;

    // Startup behavior
    bool launchAtStartup = false;
    bool startMinimized = false;

    // AI / Context extraction & translation
    AiConfig ai;
};

} // namespace hoverdict
