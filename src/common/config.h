#pragma once

#include "common/types.h"
#include "platform/platform.h"
#include <string>
#include <vector>

namespace hoverdict {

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
