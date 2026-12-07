#pragma once

#include "ai/local_runtime.h"
#include "common/i18n.h"
#include "common/types.h"
#include "common/utf8.h"

#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>

namespace hoverdict {
namespace settings_ui {

constexpr UINT WM_APP_SETTINGS_ASYNC = WM_APP + 52;

constexpr float kTitleBarH = 40.0f;
constexpr float kHeaderH = 104.0f;
constexpr float kFooterH = 60.0f;
constexpr float kBodyPadX = 28.0f;
constexpr float kCardPadX = 20.0f;
constexpr float kCardPadY = 18.0f;
constexpr float kCardGap = 16.0f;
constexpr float kInputH = 34.0f;
constexpr float kDropItemH = 46.0f;
constexpr float kDropItemCompactH = 32.0f;

enum EditId : int {
    IDE_HOLD_MS = 4201,
    IDE_EXT_ENDPOINT,
    IDE_EXT_MODEL,
    IDE_EXT_TRANS_EP,
    IDE_EXT_TRANS_MODEL,
    IDE_EXT_KEY,
    IDE_CLOUD_ENDPOINT,
    IDE_CLOUD_MODEL,
    IDE_CLOUD_KEY,
    IDE_MARKET_QUERY
};

enum ActionKind : int {
    ACT_NONE = 0,
    ACT_NAV_TAB,
    ACT_SIDEBAR_STORAGE,
    ACT_OPEN_ADVANCED,
    ACT_OPEN_ADD_MANUAL,
    ACT_OPEN_MODELS_FOLDER,
    ACT_SELECT_PROVIDER,
    ACT_OPEN_VISION_DROP,
    ACT_OPEN_TRANS_DROP,
    ACT_ACCEL_SEG,
    ACT_GOTO_LIBRARY_CATALOG,
    ACT_BUILTIN_TEST,
    ACT_EXT_PRESET,
    ACT_EXT_AUTO_DETECT,
    ACT_EXT_TEST,
    ACT_CLOUD_PRESET,
    ACT_CLOUD_TEST,
    ACT_LIB_SUBTAB,
    ACT_CATALOG_FILTER,
    ACT_CATALOG_DOWNLOAD,
    ACT_CATALOG_CANCEL_DL,
    ACT_INSTALLED_DELETE,
    ACT_MARKET_LOOKUP,
    ACT_MARKET_INSPECT_HIT,
    ACT_MARKET_SELECT_QUANT,
    ACT_MARKET_TOGGLE_VISION,
    ACT_MARKET_TOGGLE_MT,
    ACT_MARKET_DOWNLOAD,
    ACT_SHORTCUT_DROP,
    ACT_UI_LANG_DROP,
    ACT_SOURCE_LANG_CHIP,
    ACT_TARGET_LANG_DROP,
    ACT_THEME_SEG,
    ACT_TTS_ACCENT_SEG,
    ACT_TOGGLE_PREFETCH,
    ACT_TOGGLE_LAUNCH_STARTUP,
    ACT_TOGGLE_START_MINIMIZED,
    ACT_TOGGLE_AUTOREAD,
    ACT_TOGGLE_AUTODISMISS,
    ACT_RUN_SETUP_GUIDE,
    ACT_DICT_SELECT,
    ACT_DICT_ADD,
    ACT_DICT_REMOVE,
    ACT_DICT_UP,
    ACT_DICT_DOWN,
    ACT_DICT_DOWNLOAD,
    ACT_DICT_CANCEL_DL,
    ACT_OPEN_DICT_CATALOG,
    ACT_SAVE,
    ACT_CANCEL
};

struct ShortcutPreset {
    const wchar_t* label;
    std::vector<int> vks;
};

inline const std::vector<ShortcutPreset>& shortcutPresets() {
    static const std::vector<ShortcutPreset> kPresets = {
        { L"Ctrl + Shift + Alt", { VK_CONTROL, VK_SHIFT, VK_MENU } },
        { L"Ctrl + Shift",       { VK_CONTROL, VK_SHIFT } },
        { L"Ctrl + Alt",         { VK_CONTROL, VK_MENU } },
        { L"Alt + Shift",        { VK_MENU, VK_SHIFT } },
        { L"Ctrl",               { VK_CONTROL } },
        { L"Alt",                { VK_MENU } },
        { L"Shift",              { VK_SHIFT } },
        { L"Mouse4 (XButton1)",  { VK_XBUTTON1 } },
        { L"Mouse5 (XButton2)",  { VK_XBUTTON2 } }
    };
    return kPresets;
}

inline const std::vector<hoverdict::TargetLangPreset>& targetLangPresets() {
    return hoverdict::targetLanguagePresets();
}

struct EndpointPreset {
    const wchar_t* label;
    const char* endpoint;
    const char* model;
};

inline const std::vector<EndpointPreset>& externalPresets() {
    static const std::vector<EndpointPreset> kPresets = {
        { L"Ollama (11434)",   "http://127.0.0.1:11434/v1/chat/completions", "qwen2.5vl:3b" },
        { L"LM Studio (1234)", "http://127.0.0.1:1234/v1/chat/completions",  "" }
    };
    return kPresets;
}

inline const std::vector<EndpointPreset>& cloudPresets() {
    static const std::vector<EndpointPreset> kPresets = {
        { L"OpenAI",     "https://api.openai.com/v1/chat/completions",                                 "gpt-4o-mini" },
        { L"Gemini",     "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions",   "gemini-2.5-flash" },
        { L"DeepSeek",   "https://api.deepseek.com/v1/chat/completions",                               "deepseek-chat" },
        { L"OpenRouter", "https://openrouter.ai/api/v1/chat/completions",                              "google/gemini-2.5-flash" }
    };
    return kPresets;
}

inline const wchar_t* providerDisplayNameW(AiProvider p) {
    switch (p) {
        case AiProvider::BuiltinLocal:  return L"Built-in Local (llama.cpp)";
        case AiProvider::ExternalLocal: return L"External Local (Ollama / LM Studio)";
        case AiProvider::CloudApi:      return L"Custom / Cloud API";
        case AiProvider::Off:           return L"Offline Only";
    }
    return L"Built-in Local (llama.cpp)";
}

inline std::wstring providerDisplayNameLocalized(UiLang lang, AiProvider p) {
    switch (p) {
        case AiProvider::BuiltinLocal:  return trW(lang, StrId::SetProvBuiltinTitle);
        case AiProvider::ExternalLocal: return trW(lang, StrId::SetProvExternalTitle);
        case AiProvider::CloudApi:      return trW(lang, StrId::SetProvCloudTitle);
        case AiProvider::Off:           return trW(lang, StrId::SetProvOffTitle);
    }
    return trW(lang, StrId::SetProvBuiltinTitle);
}

inline std::string accelDisplayTag(const std::string& mode) {
    std::string m = toLowerAscii(trimAscii(mode));
    if (m == "gpu") return "GPU";
    if (m == "npu") return "NPU";
    if (m == "cpu") return "CPU Only";
    return "Auto";
}

inline std::wstring accelDisplayTagLocalized(UiLang lang, const std::string& mode) {
    std::string m = toLowerAscii(trimAscii(mode));
    if (m == "gpu") return L"GPU";
    if (m == "npu") return L"NPU";
    if (m == "cpu") return trW(lang, StrId::SetAccelCpuOnly);
    return trW(lang, StrId::Auto);
}

inline std::wstring formatHwSummaryLocalized(UiLang lang, const HardwareAccelInventory& inv) {
    if (!inv.probed) return trW(lang, StrId::SetHwProbing);
    std::wstring gpuPart = inv.hasRuntimeGpu()
        ? (L"GPU: " + utf8ToWide(inv.primaryGpuDesc()) + L" (" + utf8ToWide(inv.primaryGpuId()) + L")")
        : trW(lang, StrId::SetHwGpuNone);
    if (gpuPart.size() > 54) {
        std::string d = inv.primaryGpuDesc();
        size_t lp = d.find('(');
        if (lp != std::string::npos && lp > 4) d = trimAscii(d.substr(0, lp));
        gpuPart = L"GPU: " + utf8ToWide(d) + L" (" + utf8ToWide(inv.primaryGpuId()) + L")";
    }

    std::wstring npuPart;
    if (inv.hasRuntimeNpu()) {
        std::string d = inv.primaryNpuDesc();
        size_t lp = d.find('(');
        if (lp != std::string::npos && lp > 4) d = trimAscii(d.substr(0, lp));
        npuPart = L"NPU: " + utf8ToWide(d) + L" (" + utf8ToWide(inv.primaryNpuId()) + L")";
    } else if (inv.hasSystemNpu()) {
        npuPart = L"NPU: " + utf8ToWide(inv.systemNpuNames[0]) + L" (" + trW(lang, StrId::SetHwNeedsNpuRuntime) + L")";
    } else {
        npuPart = trW(lang, StrId::SetHwNpuNone);
    }
    return gpuPart + L"  \x00B7  " + npuPart;
}

inline int accelModeToIdx(const std::string& mode) {
    std::string m = toLowerAscii(trimAscii(mode));
    if (m == "gpu") return 1;
    if (m == "npu") return 2;
    if (m == "cpu") return 3;
    return 0;
}

inline std::string accelIdxToMode(int idx) {
    static const char* kModes[4] = { "auto", "gpu", "npu", "cpu" };
    return kModes[std::max(0, std::min(3, idx))];
}

} // namespace settings_ui
} // namespace hoverdict
