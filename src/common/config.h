#pragma once

#include "common/types.h"
#include "platform/platform.h"
#include <string>
#include <vector>

namespace hoverdict {

struct OfficialCloudApiSpec {
    CloudApiMode mode = CloudApiMode::GeminiOfficial;
    const char* modeKey = "gemini";
    const char* endpoint = "";
    const char* primaryModel = "";
    bool fastPipeline = false;
    const char* translateModel = "";
    const char* decisionModel = "";
    const char* keyPlaceholder = "";
};

const OfficialCloudApiSpec& officialCloudApiSpec(CloudApiMode mode);
CloudApiMode inferCloudApiMode(const AiConfig& ai);
void applyOfficialCloudApiMode(AiConfig& ai, CloudApiMode mode);

struct GeminiTranslateOption {
    const char* id = "";           // e.g. "gemini-helium", "qwen4-35b-a3b", "qwen3.8-livetranslate-flash-realtime"
    const char* displayName = "";  // Human-readable name shown in Settings
    const char* textModel = "";    // Text/Stage-2 model stored in ai.cloudTranslateModel
    bool useLiveTranslate = false; // true = native live speech-translation WS; false = 2-stage
};

inline constexpr bool officialCloudModeHasTranslateOptions(CloudApiMode mode) {
    return mode == CloudApiMode::GeminiOfficial || mode == CloudApiMode::BailianOfficial;
}

const std::vector<GeminiTranslateOption>& officialGeminiTranslateOptions();
const std::vector<GeminiTranslateOption>& officialBailianTranslateOptions();
const std::vector<GeminiTranslateOption>& officialCloudTranslateOptions(CloudApiMode mode);
bool isOfficialGeminiTranslateModel(const std::string& model);
bool isOfficialBailianTranslateModel(const std::string& model);
int findOfficialGeminiTranslateOptionIdx(const AppConfig& cfg);
int findOfficialCloudTranslateOptionIdx(const AppConfig& cfg, CloudApiMode mode);
void applyOfficialGeminiTranslateOption(AppConfig& cfg, int idx);
void applyOfficialCloudTranslateOption(AppConfig& cfg, CloudApiMode mode, int idx);

std::string cloudApiKeyForMode(const AiConfig& ai, CloudApiMode mode);
void setCloudApiKeyForMode(AiConfig& ai, CloudApiMode mode, const std::string& key);
void stashCloudProfile(AppConfig& cfg, CloudApiMode mode);
void activateCloudProfile(AppConfig& cfg, CloudApiMode mode);
void switchCloudProfile(AppConfig& cfg, CloudApiMode prevMode, CloudApiMode nextMode);
void syncCloudProfilesOnLoad(AppConfig& cfg);

std::string vkToKeyName(int vk);
int keyNameToVk(const std::string& name);
std::string formatShortcut(const std::vector<int>& vks);
void applyFreshInstallTouchpadDefaults(AppConfig& cfg, const platform::TouchpadCapabilities& tp);

// Preserves runtime-only overlay & toggle state (mutated directly from Live Caption,
// Main Window, or Tray/Status Menu rather than Settings/Onboarding forms).
inline void syncRuntimeOverlayState(AppConfig& dst, const AppConfig& live) {
    dst.enabled            = live.enabled;
    dst.captionSource      = live.captionSource;
    dst.captionDisplayMode = live.captionDisplayMode;
    dst.captionFontSize    = live.captionFontSize;
    dst.captionPosX        = live.captionPosX;
    dst.captionPosY        = live.captionPosY;
    dst.captionWidth       = live.captionWidth;
    dst.captionHeight      = live.captionHeight;
    dst.captionTransparent = live.captionTransparent;
    dst.captionAlwaysOnTop = live.captionAlwaysOnTop;
}

inline bool captureCaptionWindowState(AppConfig& cfg,
                                      bool transparent,
                                      bool alwaysOnTop,
                                      int fontPt,
                                      const std::string& srcStr,
                                      const std::string& modeStr) {
    const bool changed = (cfg.captionTransparent != transparent) ||
                         (cfg.captionAlwaysOnTop != alwaysOnTop) ||
                         (cfg.captionFontSize != fontPt) ||
                         (cfg.captionSource != srcStr) ||
                         (cfg.captionDisplayMode != modeStr);
    cfg.captionTransparent = transparent;
    cfg.captionAlwaysOnTop = alwaysOnTop;
    cfg.captionFontSize    = fontPt;
    cfg.captionSource      = srcStr;
    cfg.captionDisplayMode = modeStr;
    return changed;
}

bool loadConfig(const std::wstring& path, AppConfig& outCfg);
bool saveConfig(const std::wstring& path, const AppConfig& cfg);
bool loadConfigUtf8(const std::string& pathUtf8, AppConfig& outCfg);
bool saveConfigUtf8(const std::string& pathUtf8, const AppConfig& cfg);
std::wstring getDefaultConfigPath();
std::string getDefaultConfigPathUtf8();

} // namespace hoverdict
