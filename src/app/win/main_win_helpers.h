#pragma once

#include "app/app_types.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/types.h"
#include "common/utf8.h"
#include "platform/process.h"
#include "platform/win/win32_window_utils.h"

#include <windows.h>

#include <algorithm>
#include <string>
#include <vector>

namespace hoverdict {
namespace win_app_detail {

inline bool dictsChanged(const AppConfig& prev, const AppConfig& next) {
    return (prev.dictionaries != next.dictionaries) ||
           (prev.ttsAccent != next.ttsAccent);
}

inline bool dictMatchChanged(const AppConfig& prev, const AppConfig& next) {
    return prev.dictMatchMode != next.dictMatchMode;
}

inline bool hotkeysChanged(const AppConfig& prev, const AppConfig& next) {
    return (prev.enabled != next.enabled) ||
           (prev.shortcutVks != next.shortcutVks) ||
           (prev.holdMs != next.holdMs) ||
           (prev.autoDismissOnLeave != next.autoDismissOnLeave) ||
           (prev.paragraphTranslateEnabled != next.paragraphTranslateEnabled) ||
           (prev.paragraphDragVks != next.paragraphDragVks) ||
           (prev.paragraphShortcutVks != next.paragraphShortcutVks) ||
           (prev.captionShortcutVks != next.captionShortcutVks) ||
           (prev.trackpadLookupGesture != next.trackpadLookupGesture) ||
           (prev.prefetchMode != next.prefetchMode);
}

inline bool ttsChanged(const AppConfig& prev, const AppConfig& next) {
    return (prev.ai != next.ai) ||
           (prev.ttsAccent != next.ttsAccent) ||
           (prev.ttsVoiceHint != next.ttsVoiceHint) ||
           (prev.ttsSystemVoiceWin != next.ttsSystemVoiceWin) ||
           (prev.ttsSystemVoiceMac != next.ttsSystemVoiceMac) ||
           (prev.ttsSystemSpeed != next.ttsSystemSpeed) ||
           (prev.ttsSystemPitch != next.ttsSystemPitch) ||
           (prev.ttsProvider != next.ttsProvider) ||
           (prev.ttsCloudEndpoint != next.ttsCloudEndpoint) ||
           (prev.ttsCloudModel != next.ttsCloudModel) ||
           (prev.ttsCloudApiKey != next.ttsCloudApiKey) ||
           (prev.ttsCloudVoice != next.ttsCloudVoice);
}

inline bool captionUiChanged(const AppConfig& prev, const AppConfig& next) {
    return (prev.theme != next.theme) ||
           (prev.uiLanguage != next.uiLanguage) ||
           (prev.captionFontSize != next.captionFontSize) ||
           (prev.captionTransparent != next.captionTransparent) ||
           (prev.captionAlwaysOnTop != next.captionAlwaysOnTop) ||
           (prev.captionTransFontColor != next.captionTransFontColor) ||
           (prev.captionTransBgStyle != next.captionTransBgStyle);
}

inline bool captionBackendChanged(const AppConfig& prev, const AppConfig& next) {
    return (prev.ai != next.ai) ||
           (prev.uiLanguage != next.uiLanguage) ||
           (prev.captionUseLiveTranslate != next.captionUseLiveTranslate) ||
           (prev.targetLanguage != next.targetLanguage) ||
           (prev.sourceLanguages != next.sourceLanguages) ||
           (prev.captionSource != next.captionSource) ||
           (prev.captionDisplayMode != next.captionDisplayMode);
}

inline bool trayTooltipChanged(const AppConfig& prev, const AppConfig& next) {
    return (prev.uiLanguage != next.uiLanguage) ||
           (prev.enabled != next.enabled) ||
           (prev.shortcutVks != next.shortcutVks) ||
           (prev.holdMs != next.holdMs);
}

inline void prependImportedDictPath(AppConfig& cfg, const std::string& rawSelectedPathUtf8) {
    std::string stored = toStoredPathUtf8(utf8ToWide(rawSelectedPathUtf8));
    std::replace(stored.begin(), stored.end(), '\\', '/');
    const std::string low = toLowerAscii(stored);
    cfg.dictionaries.erase(
        std::remove_if(cfg.dictionaries.begin(), cfg.dictionaries.end(), [&](const std::string& d) {
            std::string dn = toLowerAscii(d);
            std::replace(dn.begin(), dn.end(), '\\', '/');
            return dn == low;
        }),
        cfg.dictionaries.end());
    cfg.dictionaries.insert(cfg.dictionaries.begin(), std::move(stored));
}

inline bool runQaOnHiddenDesktop(const std::wstring& origCmdLine, int& outExitCode) {
    wchar_t exePath[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (n == 0 || n >= std::size(exePath)) return false;

    std::wstring deskName = L"HoverDict_QA_" + std::to_wstring(GetCurrentProcessId());
    HDESK hDesk = CreateDesktopW(deskName.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!hDesk) return false;

    std::wstring fullDesk = L"winsta0\\" + deskName;
    std::wstring childCmd = L"\"" + std::wstring(exePath) + L"\" --qa-desktop-child " + origCmdLine;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = fullDesk.data();
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exePath, childCmd.data(), nullptr, nullptr, FALSE,
                             0, nullptr, nullptr, &si, &pi);
    if (!ok) {
        CloseDesktop(hDesk);
        return false;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseDesktop(hDesk);
    outExitCode = static_cast<int>(code);
    return true;
}

inline std::wstring extractQaArgAfterFlagW(const std::wstring& cmdLine, const wchar_t* flag) {
    const size_t flen = wcslen(flag);
    const size_t p = cmdLine.find(flag);
    if (p == std::wstring::npos) return {};
    std::wstring rest = cmdLine.substr(p + flen);
    if (!rest.empty() && rest.front() == L'=') rest.erase(rest.begin());
    else {
        if (!rest.empty() && rest.front() != L' ' && rest.front() != L'\t') return {};
        while (!rest.empty() && (rest.front() == L' ' || rest.front() == L'\t')) rest.erase(rest.begin());
    }
    if (rest.empty()) return {};
    if (rest.front() == L'"') {
        const size_t q = rest.find(L'"', 1);
        return (q != std::wstring::npos) ? rest.substr(1, q - 1) : rest.substr(1);
    }
    const size_t sp = rest.find_first_of(L" \t");
    const std::wstring tok = (sp != std::wstring::npos) ? rest.substr(0, sp) : rest;
    return (!tok.empty() && tok.rfind(L"--", 0) != 0) ? tok : std::wstring{};
}

inline std::wstring extractQaOutputDirW(const std::wstring& cmdLine, const std::wstring& defaultOutDir) {
    std::wstring dir = extractQaArgAfterFlagW(cmdLine, L"--qa-test");
    if (dir.empty()) dir = extractQaArgAfterFlagW(cmdLine, L"--qa-smoke");
    return dir.empty() ? defaultOutDir : dir;
}

struct ParsedWinBootArgs {
    LaunchOptions opts;
    bool isQaDesktopChild = false;
    bool isQaVisible = false;
    bool isElevatedRelaunch = false;
    bool noAutoElevate = false;
};

inline ParsedWinBootArgs parseWinBootArgs(const std::wstring& cmdLine) {
    ParsedWinBootArgs out;
    out.opts.isQaSmoke = (cmdLine.find(L"--qa-smoke") != std::wstring::npos);
    out.opts.qaFilter = wideToUtf8(extractQaArgAfterFlagW(cmdLine, L"--qa-filter"));
    out.opts.isQaMode = (cmdLine.find(L"--qa-test") != std::wstring::npos) ||
                        out.opts.isQaSmoke || !out.opts.qaFilter.empty();
    out.isQaDesktopChild = (cmdLine.find(L"--qa-desktop-child") != std::wstring::npos);
    out.isQaVisible = (cmdLine.find(L"--qa-visible") != std::wstring::npos);
    out.opts.forceOnboarding = (cmdLine.find(L"--onboarding") != std::wstring::npos);
    out.opts.cliMinimized = (cmdLine.find(L"--minimized") != std::wstring::npos ||
                             cmdLine.find(L"--tray") != std::wstring::npos);
    out.opts.cliShow = (cmdLine.find(L"--show") != std::wstring::npos);
    out.isElevatedRelaunch = (cmdLine.find(L"--elevated-relaunch") != std::wstring::npos);
    out.noAutoElevate = out.opts.isQaMode || out.isElevatedRelaunch ||
                        (cmdLine.find(L"--no-elevate") != std::wstring::npos);
    return out;
}

inline bool tryAutoElevateBootProcessIfNeeded(const ParsedWinBootArgs& boot, const std::wstring& cmdLine) {
    if (boot.noAutoElevate ||
        platform::win32::isCurrentProcessElevated() ||
        platform::win32::hasCurrentProcessUiAccess()) {
        return false;
    }
    AppConfig bootCfg;
    if (loadConfig(getDefaultConfigPath(), bootCfg) && bootCfg.runAsAdmin) {
        std::wstring extra = L"--elevated-relaunch";
        if (!cmdLine.empty()) extra += L" " + cmdLine;
        return platform::tryRelaunchCurrentProcessElevated(extra);
    }
    return false;
}

inline bool tryAcquireSingleInstanceMutex(const ParsedWinBootArgs& boot,
                                          const wchar_t* controllerClass,
                                          UINT showMainMsg,
                                          HANDLE& outMutex) {
    outMutex = nullptr;
    if (boot.opts.isQaMode) return true;
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\HoverDict_SingleInstance_v1");
    if (!mutex) return true;
    const DWORD waitRes = WaitForSingleObject(mutex, boot.isElevatedRelaunch ? 4000 : 0);
    if (waitRes != WAIT_OBJECT_0 && waitRes != WAIT_ABANDONED) {
        if (!boot.opts.cliMinimized) {
            if (HWND existing = FindWindowW(controllerClass, nullptr)) {
                PostMessageW(existing, showMainMsg, 0, 0);
            }
        }
        CloseHandle(mutex);
        return false;
    }
    outMutex = mutex;
    return true;
}

} // namespace win_app_detail
} // namespace hoverdict
