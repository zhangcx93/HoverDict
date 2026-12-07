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
    std::string word;            // Cleaned English lookup token
    std::string rawToken;        // Exact OCR token under cursor
    RectI wordRect;              // Screen rect of hovered word
    RectI paragraphRect;         // Screen rect of clustered paragraph containing hovered word
    std::string sentence;        // Extracted containing sentence
    size_t wordOffsetInSentence = std::string::npos;
    size_t wordLenInSentence = 0;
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
    std::string phonetic;       // IPA (e.g. "ɪˈfem.ər.əl")
    std::string tags;           // e.g. "CET6 · GRE"
    std::string source;         // Dictionary name (e.g. "ECDICT", "Oxford")
    std::vector<DictSense> senses;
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
    HighlightedText sentence;           // Source sentence with hovered word highlighted
    HighlightedText translation;        // Translated sentence with corresponding word highlighted
    std::string contextMeaning;         // Concise contextual explanation of word in this sentence
    std::string providerLabel;          // e.g. "Local VLM" or "OpenAI API"
    std::string errorMessage;
    double elapsedMs = 0.0;
};

struct ManagedLlamaConfig {
    bool autoStart = false;
    std::string serverExe;            // Path to llama-server.exe
    std::string modelPath;            // Path to primary/vision GGUF model
    std::string mmprojPath;           // Path to mmproj GGUF for vision
    std::string modelAlias;           // API model alias (falls back to ai.model)
    int port = 18080;
    int gpuLayers = 99;
    int ctxSize = 4096;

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
    // "local_vlm"   : Single local VLM (Ollama / LM Studio / llama-server) for context + translation
    // "local_split" : Local VLM for visual sentence extraction + separate local translator model
    // "openai_api"  : Cloud OpenAI-compatible API (Gemini, OpenAI, DeepSeek, OpenRouter, etc.)
    // "off"         : Offline dictionary only
    std::string mode = "local_vlm";
    bool visionEnabled = true;

    // Selected local model IDs (empty translate ID = use vision model for both)
    std::string activeVisionModelId;
    std::string activeTranslateModelId;
    bool translateIsDedicatedMt = false;

    // Primary / Vision endpoint (OpenAI-compatible /v1/chat/completions)
    std::string endpoint = "http://127.0.0.1:18080/v1/chat/completions";
    std::string model = "qwen3-vl-4b";
    std::string apiKey;

    // Optional dedicated translation endpoint (used when mode == "local_split")
    std::string translateEndpoint = "http://127.0.0.1:18081/v1/chat/completions";
    std::string translateModel;
    std::string translateApiKey;

    // Cloud OpenAI-compatible profile (used when mode == "openai_api")
    std::string cloudEndpoint = "https://api.openai.com/v1/chat/completions";
    std::string cloudModel = "gpt-4o-mini";
    std::string cloudApiKey;
    bool cloudVisionEnabled = true;

    // Hugging Face model market download settings
    std::string hfMirrorUrl = "https://huggingface.co";
    std::string hfToken;

    int timeoutMs = 20000;
    ManagedLlamaConfig managedLlama;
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

    // Audio / TTS
    bool autoReadOnHover = false;
    // "winrt" or "online_with_fallback"
    std::string ttsMode = "winrt";
    // "us" or "uk"
    std::string ttsAccent = "us";
    std::string ttsVoiceHint;

    // Local dictionaries (relative to exe dir or absolute path)
    std::vector<std::string> dictionaries = { "dicts/ecdict.hdict" };

    // Target language for AI/translation
    std::string targetLanguage = "Simplified Chinese";

    // AI / Context extraction & translation
    AiConfig ai;
};

} // namespace hoverdict
