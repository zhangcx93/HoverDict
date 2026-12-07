#pragma once

#include "common/types.h"
#include <string>
#include <vector>

namespace hoverdict {

std::string vkToKeyName(int vk);
int keyNameToVk(const std::string& name);
std::string formatShortcut(const std::vector<int>& vks);

bool loadConfig(const std::wstring& path, AppConfig& outCfg);
bool saveConfig(const std::wstring& path, const AppConfig& cfg);
std::wstring getDefaultConfigPath();

} // namespace hoverdict
