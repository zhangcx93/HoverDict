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
    const char* id = "";           // "gemini-3.6-flash", "gemini-3.8-flash", "gemini-3.5-flash-lite", "gemini-4-live-translate"
    const char* displayName = "";  // Human-readable name shown in Settings
    const char* textModel = "";    // Text/Stage-2 model stored in ai.cloudTranslateModel
    bool useLiveTranslate = false; // true = gemini-4-live-translate for Live Caption; false = 2-stage
};

const std::vector<GeminiTranslateOption>& officialGeminiTranslateOptions();
bool isOfficialGeminiTranslateModel(const std::string& model);
int findOfficialGeminiTranslateOptionIdx(const AppConfig& cfg);
void applyOfficialGeminiTranslateOption(AppConfig& cfg, int idx);

std::string vkToKeyName(int vk);
int keyNameToVk(const std::string& name);
std::string formatShortcut(const std::vector<int>& vks);
void applyFreshInstallTouchpadDefaults(AppConfig& cfg, const platform::TouchpadCapabilities& tp);

bool loadConfig(const std::wstring& path, AppConfig& outCfg);
bool saveConfig(const std::wstring& path, const AppConfig& cfg);
bool loadConfigUtf8(const std::string& pathUtf8, AppConfig& outCfg);
bool saveConfigUtf8(const std::string& pathUtf8, const AppConfig& cfg);
std::wstring getDefaultConfigPath();
std::string getDefaultConfigPathUtf8();

} // namespace hoverdict
