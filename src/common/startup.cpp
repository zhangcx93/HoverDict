#include "common/startup.h"

#include <windows.h>
#include <vector>

namespace hoverdict {

namespace {

std::wstring trimOuterWhitespaceAndQuotes(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    if (b - a >= 2 && s[a] == L'"' && s[b - 1] == L'"') { ++a; --b; }
    return s.substr(a, b - a);
}

bool regValueExists(const wchar_t* subkey, const wchar_t* valueName) {
    if (!subkey || !*subkey || !valueName || !*valueName) return false;
    LONG rc = RegGetValueW(HKEY_CURRENT_USER, subkey, valueName, RRF_RT_ANY, nullptr, nullptr, nullptr);
    return rc == ERROR_SUCCESS || rc == ERROR_MORE_DATA;
}

bool deleteRegValueIfPresent(const wchar_t* subkey, const wchar_t* valueName, std::string* outErr = nullptr) {
    if (!regValueExists(subkey, valueName)) return true;
    HKEY hKey = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_SET_VALUE, &hKey);
    if (rc == ERROR_FILE_NOT_FOUND) return true;
    if (rc != ERROR_SUCCESS) {
        if (outErr) *outErr = "RegOpenKeyExW failed (" + std::to_string(rc) + ")";
        return false;
    }
    rc = RegDeleteValueW(hKey, valueName);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
        if (outErr) *outErr = "RegDeleteValueW failed (" + std::to_string(rc) + ")";
        return false;
    }
    return true;
}

} // namespace

std::wstring getCurrentExePathW() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1 || buf.size() >= 32768) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

std::wstring buildStartupCommand(const std::wstring& exePath) {
    std::wstring clean = trimOuterWhitespaceAndQuotes(exePath);
    return clean.empty() ? std::wstring{} : (L"\"" + clean + L"\"");
}

bool resolveStartMinimized(bool cfgStartMinimized, bool cliMinimized,
                           bool cliShow, bool forceOnboarding) {
    if (forceOnboarding) return false;
    if (cliMinimized) return true;
    if (cliShow) return false;
    return cfgStartMinimized;
}

bool readStartupCommandFromReg(const wchar_t* runSubkey,
                               const wchar_t* valueName,
                               std::wstring& outCommand) {
    outCommand.clear();
    if (!runSubkey || !*runSubkey || !valueName || !*valueName) return false;

    DWORD type = 0, cbData = 0;
    const DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;
    if (RegGetValueW(HKEY_CURRENT_USER, runSubkey, valueName, flags, &type, nullptr, &cbData) != ERROR_SUCCESS ||
        cbData == 0) {
        return false;
    }
    std::vector<wchar_t> buf((cbData + sizeof(wchar_t) - 1) / sizeof(wchar_t) + 1, L'\0');
    DWORD readBytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, runSubkey, valueName, flags, &type, buf.data(), &readBytes) != ERROR_SUCCESS) {
        return false;
    }
    size_t n = readBytes / sizeof(wchar_t);
    while (n > 0 && buf[n - 1] == L'\0') --n;
    outCommand.assign(buf.data(), n);
    return true;
}

bool syncStartupRegistrationInReg(const wchar_t* runSubkey,
                                  const wchar_t* approvedSubkey,
                                  const wchar_t* valueName,
                                  const std::wstring& exePath,
                                  bool enable,
                                  bool clearDisabledApproval,
                                  std::string* outErr) {
    if (!runSubkey || !*runSubkey || !valueName || !*valueName) {
        if (outErr) *outErr = "Invalid startup registry key";
        return false;
    }

    if (enable) {
        std::wstring desiredCmd = buildStartupCommand(exePath);
        if (desiredCmd.empty()) {
            if (outErr) *outErr = "Empty executable path";
            return false;
        }
        std::wstring existingCmd;
        if (!readStartupCommandFromReg(runSubkey, valueName, existingCmd) || existingCmd != desiredCmd) {
            HKEY hKey = nullptr;
            LONG rc = RegCreateKeyExW(HKEY_CURRENT_USER, runSubkey, 0, nullptr,
                                      REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
            if (rc != ERROR_SUCCESS) {
                if (outErr) *outErr = "RegCreateKeyExW failed (" + std::to_string(rc) + ")";
                return false;
            }
            const DWORD byteLen = static_cast<DWORD>((desiredCmd.size() + 1) * sizeof(wchar_t));
            rc = RegSetValueExW(hKey, valueName, 0, REG_SZ,
                                reinterpret_cast<const BYTE*>(desiredCmd.c_str()), byteLen);
            RegCloseKey(hKey);
            if (rc != ERROR_SUCCESS) {
                if (outErr) *outErr = "RegSetValueExW failed (" + std::to_string(rc) + ")";
                return false;
            }
        }
    } else if (!deleteRegValueIfPresent(runSubkey, valueName, outErr)) {
        return false;
    }

    if (clearDisabledApproval && approvedSubkey && *approvedSubkey) {
        deleteRegValueIfPresent(approvedSubkey, valueName);
    }
    return true;
}

bool syncStartupRegistration(bool enable, bool clearDisabledApproval, std::string* outErr) {
    return syncStartupRegistrationInReg(
        kWindowsRunRegSubkey, kWindowsStartupApprovedSubkey, kStartupValueName,
        enable ? getCurrentExePathW() : std::wstring{}, enable, clearDisabledApproval, outErr);
}

} // namespace hoverdict
