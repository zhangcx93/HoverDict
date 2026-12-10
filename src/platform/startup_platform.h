#pragma once

#include <string>

namespace hoverdict {
namespace platform {

// Registers or removes HoverDict from OS user login startup
// (HKCU\...\Run on Windows; ~/Library/LaunchAgents/com.hoverdict.app.plist on macOS).
bool syncStartupRegistrationPlatform(bool enable,
                                     bool clearDisabledApproval = false,
                                     std::string* outErr = nullptr);

} // namespace platform
} // namespace hoverdict
