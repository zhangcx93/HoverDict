#pragma once

#include <string>

namespace hoverdict {

#ifdef _WIN32
inline constexpr wchar_t kWindowsRunRegSubkey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr wchar_t kWindowsStartupApprovedSubkey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
inline constexpr wchar_t kStartupValueName[] = L"HoverDict";
#endif

// Returns the full path of the currently running executable.
std::string getCurrentExePathUtf8();
std::wstring getCurrentExePathW();

// Builds a properly quoted command line for OS login startup.
std::wstring buildStartupCommand(const std::wstring& exePath);

// Resolves effective boot-to-minimize behavior from config + CLI flags.
// `--minimized` / `--tray` always starts minimized; `--show` or `--onboarding` always shows UI;
// otherwise follows `cfgStartMinimized`.
bool resolveStartMinimized(bool cfgStartMinimized,
                           bool cliMinimized,
                           bool cliShow,
                           bool forceOnboarding);

#ifdef _WIN32
// Low-level testable registry helpers operating on an arbitrary HKCU subkey/value.
bool readStartupCommandFromReg(const wchar_t* runSubkey,
                               const wchar_t* valueName,
                               std::wstring& outCommand);

bool syncStartupRegistrationInReg(const wchar_t* runSubkey,
                                  const wchar_t* approvedSubkey,
                                  const wchar_t* valueName,
                                  const std::wstring& exePath,
                                  bool enable,
                                  bool clearDisabledApproval,
                                  std::string* outErr = nullptr);

// Builds a Windows Task Scheduler v1.2 XML definition for zero-UAC ONLOGON interactive startup
// at Normal desktop priority without battery/72-hour termination limits.
std::wstring buildElevatedStartupTaskXml(const std::wstring& exePath,
                                         const std::wstring& userSid);
#endif

#ifdef __APPLE__
// Builds a macOS LaunchAgent property list XML for user login startup.
std::string buildMacLaunchAgentPlist(const std::string& label, const std::string& exePath);
#endif

// Cross-platform login startup sync (Windows HKCU Run or ONLOGON Scheduled Task; macOS SMAppService / LaunchAgent).
bool syncStartupRegistration(bool enable,
                             bool clearDisabledApproval = false,
                             std::string* outErr = nullptr,
                             bool runAsAdmin = false);

} // namespace hoverdict
