#include "platform/startup_platform.h"
#include "platform/win/win32_window_utils.h"
#include "common/startup.h"

#include <windows.h>
#include <sddl.h>
#include <vector>

namespace hoverdict {

namespace {

constexpr wchar_t kElevatedStartupTaskName[] = L"HoverDict_AutoStart";
constexpr wchar_t kTaskCacheTreeSubkey[] =
    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Schedule\\TaskCache\\Tree\\HoverDict_AutoStart";
constexpr wchar_t kHoverDictRegSubkey[] = L"Software\\HoverDict";
constexpr wchar_t kAdminTaskStampValueName[] = L"HoverDictAdminTaskPath";

std::wstring escapeXmlW(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size() + 16);
    for (wchar_t ch : raw) {
        switch (ch) {
            case L'&':  out += L"&amp;"; break;
            case L'<':  out += L"&lt;"; break;
            case L'>':  out += L"&gt;"; break;
            case L'"':  out += L"&quot;"; break;
            case L'\'': out += L"&apos;"; break;
            default:    out.push_back(ch); break;
        }
    }
    return out;
}

std::wstring queryCurrentUserSidStringW() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) || !tok) return {};
    DWORD cb = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &cb);
    std::wstring sidStr;
    if (cb > 0) {
        std::vector<BYTE> buf(cb);
        if (GetTokenInformation(tok, TokenUser, buf.data(), cb, &cb)) {
            auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
            LPWSTR rawSid = nullptr;
            if (tu->User.Sid && ConvertSidToStringSidW(tu->User.Sid, &rawSid) && rawSid) {
                sidStr = rawSid;
                LocalFree(rawSid);
            }
        }
    }
    CloseHandle(tok);
    return sidStr;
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

bool scheduledTaskExistsInRegistry() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kTaskCacheTreeSubkey, 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        RegCloseKey(hKey);
        return true;
    }
    return false;
}

bool writeRegSzValue(const wchar_t* subkey, const wchar_t* valueName, const std::wstring& val) {
    if (!subkey || !*subkey || !valueName || !*valueName) return false;
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, subkey, 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD byteLen = static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t));
    const LONG rc = RegSetValueExW(hKey, valueName, 0, REG_SZ,
                                   reinterpret_cast<const BYTE*>(val.c_str()), byteLen);
    RegCloseKey(hKey);
    return rc == ERROR_SUCCESS;
}

bool runSchtasksHidden(const std::wstring& args) {
    wchar_t sysDir[MAX_PATH]{};
    UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    std::wstring exe = std::wstring(sysDir, n) + L"\\schtasks.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    std::wstring cmd = L"\"" + exe + L"\" " + args;
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    DWORD waitRc = WaitForSingleObject(pi.hProcess, 8000);
    DWORD exitCode = 1;
    if (waitRc == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exitCode);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return waitRc == WAIT_OBJECT_0 && exitCode == 0;
}

} // namespace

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

std::wstring buildElevatedStartupTaskXml(const std::wstring& exePath,
                                         const std::wstring& userSid) {
    if (exePath.empty()) return {};
    std::wstring workDir = exePath;
    const size_t slash = workDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) workDir.resize(slash);
    else workDir.clear();

    const std::wstring escExe = escapeXmlW(exePath);
    const std::wstring escSid = escapeXmlW(userSid);
    const std::wstring escDir = escapeXmlW(workDir);

    std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"  <Triggers>\r\n"
        L"    <LogonTrigger>\r\n"
        L"      <Enabled>true</Enabled>\r\n";
    if (!escSid.empty()) {
        xml += L"      <UserId>" + escSid + L"</UserId>\r\n";
    }
    xml +=
        L"    </LogonTrigger>\r\n"
        L"  </Triggers>\r\n"
        L"  <Principals>\r\n"
        L"    <Principal id=\"Author\">\r\n";
    if (!escSid.empty()) {
        xml += L"      <UserId>" + escSid + L"</UserId>\r\n";
    }
    xml +=
        L"      <LogonType>InteractiveToken</LogonType>\r\n"
        L"      <RunLevel>HighestAvailable</RunLevel>\r\n"
        L"    </Principal>\r\n"
        L"  </Principals>\r\n"
        L"  <Settings>\r\n"
        L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
        L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
        L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
        L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
        L"    <StartWhenAvailable>false</StartWhenAvailable>\r\n"
        L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
        L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
        L"    <Enabled>true</Enabled>\r\n"
        L"    <Hidden>false</Hidden>\r\n"
        L"    <RunOnlyIfIdle>false</RunOnlyIfIdle>\r\n"
        L"    <WakeToRun>false</WakeToRun>\r\n"
        L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
        L"    <Priority>4</Priority>\r\n"
        L"  </Settings>\r\n"
        L"  <Actions Context=\"Author\">\r\n"
        L"    <Exec>\r\n"
        L"      <Command>\"" + escExe + L"\"</Command>\r\n";
    if (!escDir.empty()) {
        xml += L"      <WorkingDirectory>" + escDir + L"</WorkingDirectory>\r\n";
    }
    xml +=
        L"    </Exec>\r\n"
        L"  </Actions>\r\n"
        L"</Task>\r\n";
    return xml;
}

namespace platform {

bool syncStartupRegistrationPlatform(bool enable,
                                     bool clearDisabledApproval,
                                     std::string* outErr,
                                     bool runAsAdmin) {
    const std::wstring exePath = enable ? getCurrentExePathW() : std::wstring{};
    if (enable && runAsAdmin && win32::isCurrentProcessElevated() && !exePath.empty()) {
        // Boot-time fast path: when the ONLOGON Scheduled Task already exists in TaskCache and our
        // HKCU path stamp matches `exePath`, skip writing `%TEMP%` XML and spawning `schtasks.exe`.
        if (!clearDisabledApproval && scheduledTaskExistsInRegistry()) {
            std::wstring stampedPath;
            if (readStartupCommandFromReg(kHoverDictRegSubkey, kAdminTaskStampValueName, stampedPath) &&
                stampedPath == exePath) {
                syncStartupRegistrationInReg(
                    kWindowsRunRegSubkey, kWindowsStartupApprovedSubkey, kStartupValueName,
                    std::wstring{}, /*enable=*/false, false, nullptr);
                return true;
            }
        }

        bool taskCreated = false;
        wchar_t tmpDir[MAX_PATH]{};
        DWORD tmpLen = GetTempPathW(MAX_PATH, tmpDir);
        const std::wstring xml = buildElevatedStartupTaskXml(exePath, queryCurrentUserSidStringW());
        if (tmpLen > 0 && tmpLen < MAX_PATH && !xml.empty()) {
            const std::wstring xmlPath = std::wstring(tmpDir, tmpLen) +
                L"hd_autostart_" + std::to_wstring(GetCurrentProcessId()) + L".xml";
            HANDLE hFile = CreateFileW(xmlPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                const WORD bom = 0xFEFF;
                DWORD wr1 = 0, wr2 = 0;
                const DWORD xmlBytes = static_cast<DWORD>(xml.size() * sizeof(wchar_t));
                const bool wroteOk =
                    WriteFile(hFile, &bom, sizeof(bom), &wr1, nullptr) && wr1 == sizeof(bom) &&
                    WriteFile(hFile, xml.data(), xmlBytes, &wr2, nullptr) && wr2 == xmlBytes;
                CloseHandle(hFile);
                if (wroteOk) {
                    taskCreated = runSchtasksHidden(
                        L"/Create /F /TN \"" + std::wstring(kElevatedStartupTaskName) +
                        L"\" /XML \"" + xmlPath + L"\"");
                }
                DeleteFileW(xmlPath.c_str());
            }
        }
        if (!taskCreated) {
            std::wstring createArgs =
                L"/Create /F /SC ONLOGON /RL HIGHEST /IT /TN \"" + std::wstring(kElevatedStartupTaskName) +
                L"\" /TR \"\\\"" + exePath + L"\\\"\"";
            taskCreated = runSchtasksHidden(createArgs);
        }
        if (taskCreated) {
            writeRegSzValue(kHoverDictRegSubkey, kAdminTaskStampValueName, exePath);
            syncStartupRegistrationInReg(
                kWindowsRunRegSubkey, kWindowsStartupApprovedSubkey, kStartupValueName,
                std::wstring{}, /*enable=*/false, clearDisabledApproval, nullptr);
            return true;
        }
    }

    if (scheduledTaskExistsInRegistry()) {
        runSchtasksHidden(L"/Delete /F /TN \"" + std::wstring(kElevatedStartupTaskName) + L"\"");
    }
    if (!scheduledTaskExistsInRegistry()) {
        deleteRegValueIfPresent(kHoverDictRegSubkey, kAdminTaskStampValueName);
    }

    return syncStartupRegistrationInReg(
        kWindowsRunRegSubkey, kWindowsStartupApprovedSubkey, kStartupValueName,
        exePath, enable, clearDisabledApproval, outErr);
}

} // namespace platform
} // namespace hoverdict
