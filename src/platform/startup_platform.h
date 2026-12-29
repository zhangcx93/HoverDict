#pragma once

#include <string>

namespace hoverdict {
namespace platform {

// Registers or removes HoverDict from OS user login startup
// (HKCU\...\Run or ONLOGON Scheduled Task on Windows; SMAppService / LaunchAgent on macOS).
bool syncStartupRegistrationPlatform(bool enable,
                                     bool clearDisabledApproval = false,
                                     std::string* outErr = nullptr,
                                     bool runAsAdmin = false);

} // namespace platform
} // namespace hoverdict
