#pragma once

#include <string>

namespace hoverdict {

inline constexpr wchar_t kWindowsRunRegSubkey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr wchar_t kWindowsStartupApprovedSubkey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
inline constexpr wchar_t kStartupValueName[] = L"HoverDict";

// Returns the full path of the currently running executable.
std::wstring getCurrentExePathW();

// Builds a properly quoted command line for HKCU\...\Run.
std::wstring buildStartupCommand(const std::wstring& exePath);

// Resolves effective boot-to-minimize behavior from config + CLI flags.
// `--minimized` / `--tray` always starts minimized; `--show` or `--onboarding` always shows UI;
// otherwise follows `cfgStartMinimized`.
bool resolveStartMinimized(bool cfgStartMinimized,
                           bool cliMinimized,
                           bool cliShow,
                           bool forceOnboarding);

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

// Production helpers operating on HKCU\Software\Microsoft\Windows\CurrentVersion\Run\HoverDict.
bool isStartupRegistered(std::wstring* outCommand = nullptr);
bool syncStartupRegistration(bool enable,
                             bool clearDisabledApproval = false,
                             std::string* outErr = nullptr);

} // namespace hoverdict
