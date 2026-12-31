#pragma once

#include "ai/local_runtime.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/key_codes.h"
#include "common/types.h"
#include "common/utf8.h"
#include "ui/layout.h"

#include <algorithm>
#include <string>
#include <vector>

namespace hoverdict {
namespace settings_ui {

constexpr float kTitleBarH = ui::kTitleBarH;
constexpr float kHeaderH = 104.0f;
constexpr float kFooterH = ui::kFooterH;
constexpr float kBodyPadX = ui::kSpace3XL;
constexpr float kCardPadX = ui::kSpaceXL;
constexpr float kCardPadY = 18.0f;
constexpr float kCardGap = ui::kSpaceLG;
constexpr float kInputH = ui::kInputH;
constexpr float kDropItemH = 46.0f;
constexpr float kDropItemCompactH = 32.0f;

enum EditId : int {
    IDE_HOLD_MS = 4201,
    IDE_EXT_ENDPOINT,
    IDE_EXT_MODEL,
    IDE_EXT_TRANS_EP,
    IDE_EXT_TRANS_MODEL,
    IDE_EXT_KEY,
    IDE_EXT_ASR_ENDPOINT,
    IDE_EXT_ASR_MODEL,
    IDE_EXT_TTS_ENDPOINT,
    IDE_EXT_TTS_MODEL,
    IDE_EXT_TTS_VOICE,
    IDE_CLOUD_ENDPOINT,
    IDE_CLOUD_MODEL,
    IDE_CLOUD_KEY,
    IDE_CLOUD_TRANS_MODEL,
    IDE_CLOUD_DECISION_MODEL,
    IDE_TTS_CLOUD_MODEL,
    IDE_TTS_CLOUD_VOICE
};

enum ActionKind : int {
    ACT_NONE = 0,
    ACT_NAV_TAB,
    ACT_SELECT_PROVIDER,
    ACT_OPEN_VISION_DROP,
    ACT_OPEN_TRANS_DROP,
    ACT_OPEN_SPEECH_DROP,
    ACT_OPEN_TTS_DROP,
    ACT_OPEN_MODEL_LIBRARY,
    ACT_BUILTIN_TEST,
    ACT_EXT_PRESET,
    ACT_EXT_AUTO_DETECT,
    ACT_EXT_TEST,
    ACT_TOGGLE_EXT_VISION,
    ACT_EXT_ASR_MODE_SEG,
    ACT_EXT_TTS_MODE_SEG,
    ACT_CLOUD_MODE_SEG,
    ACT_OPEN_GEMINI_TRANS_DROP,
    ACT_CLOUD_PRESET,
    ACT_CLOUD_TEST,
    ACT_TOGGLE_CLOUD_VISION,
    ACT_TOGGLE_CLOUD_FAST,
    ACT_TOUCHPAD_GESTURE_DROP,
    ACT_SHORTCUT_DROP,
    ACT_TOGGLE_PARA_ENABLED,
    ACT_PARA_DRAG_DROP,
    ACT_PARA_SHORTCUT_DROP,
    ACT_CAPTION_SHORTCUT_DROP,
    ACT_UI_LANG_DROP,
    ACT_SOURCE_LANG_CHIP,
    ACT_TARGET_LANG_DROP,
    ACT_THEME_SEG,
    ACT_CAP_TRANS_FONT_SEG,
    ACT_CAP_TRANS_BG_SEG,
    ACT_TTS_ACCENT_SEG,
    ACT_TTS_PROVIDER_SEG,
    ACT_OPEN_VOICE_DROP,
    ACT_VOICE_PREVIEW_TOGGLE,
    ACT_OPEN_TTS_SPEED_DROP,
    ACT_OPEN_TTS_STYLE_DROP,
    ACT_TTS_PITCH_SEG,
    ACT_TOGGLE_HISTORY,
    ACT_TOGGLE_HIGHLIGHT_WORD,
    ACT_TOGGLE_LAUNCH_STARTUP,
    ACT_TOGGLE_START_MINIMIZED,
    ACT_TOGGLE_RUN_AS_ADMIN,
    ACT_TOGGLE_AUTOREAD,
    ACT_TOGGLE_AUTODISMISS,
    ACT_RUN_SETUP_GUIDE,
    ACT_DICT_SELECT,
    ACT_DICT_ADD,
    ACT_DICT_REMOVE,
    ACT_DICT_UP,
    ACT_DICT_DOWN,
    ACT_DICT_MATCH_MODE_SEG,
    ACT_OPEN_DICT_CATALOG,
    ACT_ABOUT_CHECK_UPDATES,
    ACT_ABOUT_DOWNLOAD_UPDATE,
    ACT_ABOUT_CANCEL_UPDATE,
    ACT_ABOUT_RESTART_UPDATE,
    ACT_ABOUT_OPEN_RELEASES,
    ACT_TOGGLE_AUTO_CHECK_UPDATES,
    ACT_SAVE,
    ACT_CANCEL
};

inline StrId cloudTranslateOptionSubId(CloudApiMode mode, int idx) {
    if (mode == CloudApiMode::BailianOfficial) {
        switch (idx) {
            case 1:  return StrId::SetBailianTransQwen4Sub;
            case 2:  return StrId::SetBailianTransLive38Sub;
            default: return StrId::SetBailianTrans38FlashSub;
        }
    }
    switch (idx) {
        case 1:  return StrId::SetGemTrans35LiteSub;
        case 2:  return StrId::SetGemTransLive4Sub;
        default: return StrId::SetGemTransHeliumSub;
    }
}

inline StrId officialCloudModeLabelId(CloudApiMode mode) {
    if (mode == CloudApiMode::GeminiOfficial)  return StrId::SetCloudModeGemini;
    if (mode == CloudApiMode::BailianOfficial) return StrId::SetCloudModeBailian;
    if (mode == CloudApiMode::OpenAiOfficial)  return StrId::SetCloudModeOpenAi;
    return StrId::SetCloudModeCustom;
}

inline StrId officialCloudKeyLabelId(CloudApiMode mode) {
    if (mode == CloudApiMode::GeminiOfficial)  return StrId::SetLblGeminiApiKey;
    if (mode == CloudApiMode::BailianOfficial) return StrId::SetLblBailianApiKey;
    return StrId::SetLblOpenAiApiKey;
}

inline StrId officialCloudTitleId(CloudApiMode mode) {
    if (mode == CloudApiMode::GeminiOfficial)  return StrId::SetCloudOfficialGeminiTitle;
    if (mode == CloudApiMode::BailianOfficial) return StrId::SetCloudOfficialBailianTitle;
    return StrId::SetCloudOfficialOpenAiTitle;
}

inline StrId officialCloudDescId(CloudApiMode mode) {
    if (mode == CloudApiMode::GeminiOfficial)  return StrId::SetCloudOfficialGeminiDesc;
    if (mode == CloudApiMode::BailianOfficial) return StrId::SetCloudOfficialBailianDesc;
    return StrId::SetCloudOfficialOpenAiDesc;
}

inline StrId onboardingCloudKeyCueId(CloudApiMode mode) {
    if (mode == CloudApiMode::GeminiOfficial)  return StrId::OnbCloudKeyCueGemini;
    if (mode == CloudApiMode::BailianOfficial) return StrId::OnbCloudKeyCueBailian;
    return StrId::OnbCloudKeyCueOpenAi;
}

inline StrId onboardingCloudReadyId(CloudApiMode mode) {
    if (mode == CloudApiMode::GeminiOfficial)  return StrId::OnbCloudGeminiReady;
    if (mode == CloudApiMode::BailianOfficial) return StrId::OnbCloudBailianReady;
    return StrId::OnbCloudOpenAiReady;
}

struct ShortcutPreset {
    const wchar_t* label;
    std::vector<int> vks;
};

inline const std::vector<ShortcutPreset>& shortcutPresets() {
    static const std::vector<ShortcutPreset> kPresets = {
        { L"Ctrl + Shift + Alt", { KeyCode::Control, KeyCode::Shift, KeyCode::Alt } },
        { L"Alt + `",            { KeyCode::Alt, KeyCode::Grave } },
        { L"F8",                 { KeyCode::F8 } },
        { L"Ctrl + Shift",       { KeyCode::Control, KeyCode::Shift } },
        { L"Ctrl + Alt",         { KeyCode::Control, KeyCode::Alt } },
        { L"Alt + Shift",        { KeyCode::Alt, KeyCode::Shift } },
        { L"Ctrl",               { KeyCode::Control } },
        { L"Alt",                { KeyCode::Alt } },
        { L"Shift",              { KeyCode::Shift } },
        { L"Mouse4 (XButton1)",  { KeyCode::XButton1 } },
        { L"Mouse5 (XButton2)",  { KeyCode::XButton2 } }
    };
    return kPresets;
}

struct ParaDragPreset {
    StrId titleId;
    StrId subId;
    std::vector<int> vks;
};

inline const std::vector<ParaDragPreset>& paraDragPresets() {
    static const std::vector<ParaDragPreset> kPresets = {
        { StrId::SetParaDragMouse5,       StrId::SetParaDragMouse5Sub,       { KeyCode::XButton2 } },
        { StrId::SetParaDragMouse4,       StrId::SetParaDragMouse4Sub,       { KeyCode::XButton1 } },
        { StrId::SetParaDragMiddle,       StrId::SetParaDragMiddleSub,       { KeyCode::MButton } },
        { StrId::SetParaDragAltLeft,      StrId::SetParaDragAltLeftSub,      { KeyCode::Alt, KeyCode::LButton } },
        { StrId::SetParaDragAltShiftLeft, StrId::SetParaDragAltShiftLeftSub, { KeyCode::Alt, KeyCode::Shift, KeyCode::LButton } },
        { StrId::SetParaDragAltRight,     StrId::SetParaDragAltRightSub,     { KeyCode::Alt, KeyCode::RButton } },
        { StrId::SetParaTriggerOff,       StrId::SetParaTriggerOffSub,       {} }
    };
    return kPresets;
}

inline const std::vector<ShortcutPreset>& paraShortcutPresets() {
    static const std::vector<ShortcutPreset> kPresets = {
        { L"Ctrl + Shift + Q", { KeyCode::Control, KeyCode::Shift, 'Q' } },
        { L"Ctrl + Shift + X", { KeyCode::Control, KeyCode::Shift, 'X' } },
        { L"Ctrl + Alt + T",   { KeyCode::Control, KeyCode::Alt, 'T' } },
        { L"Alt + Shift + T",  { KeyCode::Alt, KeyCode::Shift, 'T' } },
        { L"Alt + Shift + S",  { KeyCode::Alt, KeyCode::Shift, 'S' } },
        { L"Alt + Q",          { KeyCode::Alt, 'Q' } },
        { L"Alt + S",          { KeyCode::Alt, 'S' } },
        { L"F8",               { KeyCode::F8 } },
        { L"F9",               { KeyCode::F9 } },
        { nullptr,             {} }
    };
    return kPresets;
}

inline const std::vector<ShortcutPreset>& captionShortcutPresets() {
    static const std::vector<ShortcutPreset> kPresets = {
        { L"Ctrl + Shift + F7", { KeyCode::Control, KeyCode::Shift, KeyCode::F7 } },
        { L"Ctrl + Shift + F8", { KeyCode::Control, KeyCode::Shift, KeyCode::F8 } },
        { L"Ctrl + Shift + F9", { KeyCode::Control, KeyCode::Shift, KeyCode::F9 } },
        { L"Alt + Shift + F7",  { KeyCode::Alt, KeyCode::Shift, KeyCode::F7 } },
        { nullptr,              {} }
    };
    return kPresets;
}

struct EndpointPreset {
    const wchar_t* label;
    const char* endpoint;
    const char* model;
    bool fastPipeline = false;
    const char* translateModel = "";
    const char* decisionModel = "";
};

inline const std::vector<EndpointPreset>& externalPresets() {
    static const std::vector<EndpointPreset> kPresets = {
        { L"Ollama (11434)",   "http://127.0.0.1:11434/v1/chat/completions", "qwen2.5vl:3b" },
        { L"LM Studio (1234)", "http://127.0.0.1:1234/v1/chat/completions",  "" }
    };
    return kPresets;
}

inline const std::vector<EndpointPreset>& cloudPresets() {
    static const std::vector<EndpointPreset> kPresets = []() {
        const auto& oai = officialCloudApiSpec(CloudApiMode::OpenAiOfficial);
        const auto& gem = officialCloudApiSpec(CloudApiMode::GeminiOfficial);
        const auto& bln = officialCloudApiSpec(CloudApiMode::BailianOfficial);
        return std::vector<EndpointPreset>{
            { L"OpenAI",     oai.endpoint, oai.primaryModel, oai.fastPipeline, oai.translateModel, oai.decisionModel },
            { L"Gemini",     gem.endpoint, gem.primaryModel, gem.fastPipeline, gem.translateModel, gem.decisionModel },
            { L"DeepSeek",   "https://api.deepseek.com/v1/chat/completions",  "deepseek-chat",               false, "", "" },
            { L"OpenRouter", "https://openrouter.ai/api/v1/chat/completions", "google/gemini-3.5-flash-lite", false, "", "" },
            { L"Bailian",    bln.endpoint, bln.primaryModel, bln.fastPipeline, bln.translateModel, bln.decisionModel }
        };
    }();
    return kPresets;
}

// Applies an external-local endpoint preset without overwriting a user-specified model name.
inline void applyExternalPreset(AiConfig& ai, const EndpointPreset& preset) {
    ai.externalEndpoint = preset.endpoint;
    if (trimAscii(ai.externalModel).empty() && preset.model && preset.model[0] != '\0') {
        ai.externalModel = preset.model;
    }
}

// Applies a cloud endpoint preset, filling model fields only when currently blank so existing
// user-selected models are never silently overwritten.
inline void applyCloudPreset(AiConfig& ai, const EndpointPreset& preset) {
    const bool switchingEndpoint =
        !trimAscii(ai.cloudEndpoint).empty() &&
        toLowerAscii(trimAscii(ai.cloudEndpoint)) != toLowerAscii(trimAscii(preset.endpoint));
    ai.cloudEndpoint = preset.endpoint;
    if (trimAscii(ai.cloudModel).empty() && preset.model && preset.model[0] != '\0') {
        ai.cloudModel = preset.model;
    }
    if (preset.fastPipeline) {
        ai.cloudFastPipeline = true;
        if (trimAscii(ai.cloudTranslateModel).empty() && preset.translateModel && preset.translateModel[0] != '\0') {
            ai.cloudTranslateModel = preset.translateModel;
        }
        if (trimAscii(ai.cloudDecisionModel).empty() && preset.decisionModel && preset.decisionModel[0] != '\0') {
            ai.cloudDecisionModel = preset.decisionModel;
        }
    } else if (switchingEndpoint) {
        ai.cloudFastPipeline = false;
    }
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

// Friendly, non-technical automatic runtime status for everyday users (no raw Vulkan0/MTL0/NPU jargon).
inline std::wstring formatAutoHwSummaryLocalized(UiLang lang, const HardwareAccelInventory& inv) {
    if (!inv.probed) return trW(lang, StrId::SetAutoRuntimeDefault);
    auto cleanName = [](std::string d) {
        size_t lp = d.find('(');
        if (lp != std::string::npos && lp > 2) d = trimAscii(d.substr(0, lp));
        return d;
    };
    if (inv.hasRuntimeGpu()) {
        std::string nm = cleanName(inv.primaryGpuDesc());
        if (nm.empty()) nm = "GPU";
        return trFmtW(lang, StrId::SetAutoRuntimeReadyFmt, utf8ToWide(nm));
    }
    if (inv.hasRuntimeNpu()) {
        std::string nm = cleanName(inv.primaryNpuDesc());
        if (nm.empty()) nm = "NPU";
        return trFmtW(lang, StrId::SetAutoRuntimeReadyFmt, utf8ToWide(nm));
    }
    return trFmtW(lang, StrId::SetAutoRuntimeReadyFmt, L"CPU");
}

} // namespace settings_ui
} // namespace hoverdict
