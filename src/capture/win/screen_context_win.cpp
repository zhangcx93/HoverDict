#include "capture/win/screen_context_win.h"
#include "common/utf8.h"
#include "platform/win/win32_window_utils.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

std::string queryProcessBasenameUtf8(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(pathBuf));
    std::string out;
    if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &len) && len > 0) {
        std::wstring full(pathBuf, len);
        size_t slash = full.find_last_of(L"\\/");
        out = wideToUtf8((slash != std::wstring::npos) ? full.substr(slash + 1) : full);
    }
    CloseHandle(hProc);
    return out;
}

std::string sanitizeContextTitleUtf8(std::string s, size_t maxBytes = 120) {
    for (char& c : s) if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    return trimAscii(truncateUtf8Bytes(trimAscii(s), maxBytes));
}

RectI queryWindowScreenRect(HWND hwnd, const RectI& monitorRect) {
    RECT wr{};
    if (!platform::win32::queryExtendedWindowRect(hwnd, wr)) return {};
    RectI r{
        std::max(monitorRect.left, static_cast<int>(wr.left)),
        std::max(monitorRect.top, static_cast<int>(wr.top)),
        std::min(monitorRect.right, static_cast<int>(wr.right)),
        std::min(monitorRect.bottom, static_cast<int>(wr.bottom))
    };
    return r.empty() ? RectI{} : r;
}

} // namespace

bool detectFullscreenOnMonitor(HMONITOR targetMon, const RECT& monRect) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == GetDesktopWindow() || fg == GetShellWindow()) return false;
    wchar_t cls[64]{};
    GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return false;
    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) != targetMon) return false;
    RECT wr{};
    return GetWindowRect(fg, &wr) &&
           wr.left <= monRect.left && wr.top <= monRect.top &&
           wr.right >= monRect.right && wr.bottom >= monRect.bottom;
}

void captureScreenContextAtCursor(int cursorX, int cursorY, const RectI& monitorRect,
                                  bool isFullscreenApp, ScreenContext& outCtx,
                                  uintptr_t* outRootHwnd) {
    outCtx = ScreenContext{};
    if (outRootHwnd) *outRootHwnd = 0;
    POINT pt{ cursorX, cursorY };
    HWND hHit = WindowFromPoint(pt);
    HWND hRoot = hHit ? GetAncestor(hHit, GA_ROOT) : nullptr;
    if (!hRoot) hRoot = hHit;

    auto readClass = [](HWND h) -> std::wstring {
        wchar_t cls[96]{};
        if (h) GetClassNameW(h, cls, static_cast<int>(std::size(cls)));
        return cls;
    };

    std::wstring rootCls = readClass(hRoot);
    if (hRoot && platform::win32::isHoverDictOverlayClass(rootCls.c_str())) {
        hRoot = hHit = platform::win32::findWindowBelowHoverDict(hRoot, pt, false, true, false, false);
        rootCls = readClass(hRoot);
    }

    if (!hRoot) {
        outCtx.surfaceKind = isFullscreenApp ? "fullscreen" : "desktop";
        return;
    }

    std::wstring hitCls = readClass(hHit);
    if (rootCls == L"Progman" || rootCls == L"WorkerW" || hitCls == L"SHELLDLL_DefView" ||
        (hitCls == L"SysListView32" && (rootCls == L"Progman" || rootCls == L"WorkerW"))) {
        outCtx = { "desktop", "Windows Desktop", "explorer.exe", {} };
        return;
    }
    if (rootCls == L"Shell_TrayWnd" || rootCls == L"Shell_SecondaryTrayWnd" ||
        rootCls == L"NotifyIconOverflowWindow" || rootCls == L"TopLevelWindowForOverflowXamlIsland") {
        outCtx = { "taskbar", "Windows Taskbar", "explorer.exe", {} };
        return;
    }

    outCtx.surfaceKind = isFullscreenApp ? "fullscreen" : "window";
    if (outRootHwnd) *outRootHwnd = reinterpret_cast<uintptr_t>(hRoot);

    wchar_t titleBuf[256]{};
    DWORD rootPid = 0;
    GetWindowThreadProcessId(hRoot, &rootPid);
    int tlen = 0;
    if (rootPid == GetCurrentProcessId()) {
        DWORD_PTR resLen = 0;
        if (SendMessageTimeoutW(hRoot, WM_GETTEXT, static_cast<WPARAM>(std::size(titleBuf)),
                                reinterpret_cast<LPARAM>(titleBuf),
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 15, &resLen) && resLen > 0) {
            tlen = static_cast<int>(std::min<DWORD_PTR>(resLen, std::size(titleBuf) - 1));
        }
    } else {
        tlen = GetWindowTextW(hRoot, titleBuf, static_cast<int>(std::size(titleBuf)));
    }
    if (tlen > 0) outCtx.windowTitle = sanitizeContextTitleUtf8(wideToUtf8(std::wstring(titleBuf, tlen)));

    outCtx.processName = queryProcessBasenameUtf8(hRoot);
    if (toLowerAscii(outCtx.processName) == "applicationframehost.exe") {
        auto tryChild = [&](HWND h) {
            std::string p = h ? queryProcessBasenameUtf8(h) : "";
            if (!p.empty() && toLowerAscii(p) != "applicationframehost.exe") {
                outCtx.processName = std::move(p);
                return true;
            }
            return false;
        };
        if (!(hHit && hHit != hRoot && tryChild(hHit))) {
            tryChild(FindWindowExW(hRoot, nullptr, L"Windows.UI.Core.CoreWindow", nullptr));
        }
    }
    if (!isFullscreenApp) outCtx.targetWindowRect = queryWindowScreenRect(hRoot, monitorRect);
}

void populateSceneWindowContextWin32(HWND hRoot, DWORD rootPid, const RectI& clippedRect,
                                     bool isFullscreenApp, ScreenContext& outCtx) {
    outCtx = ScreenContext{};
    if (!hRoot || rootPid == 0 || rootPid == GetCurrentProcessId()) {
        outCtx.surfaceKind = isFullscreenApp ? "fullscreen" : "desktop";
        return;
    }
    outCtx.surfaceKind = isFullscreenApp ? "fullscreen" : "window";
    if (!isFullscreenApp) outCtx.targetWindowRect = clippedRect;

    wchar_t titleBuf[256]{};
    int tlen = 0;
    if (!IsHungAppWindow(hRoot)) {
        DWORD_PTR resLen = 0;
        if (SendMessageTimeoutW(hRoot, WM_GETTEXT, static_cast<WPARAM>(std::size(titleBuf)),
                                reinterpret_cast<LPARAM>(titleBuf),
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 15, &resLen) && resLen > 0) {
            tlen = static_cast<int>(std::min<DWORD_PTR>(resLen, std::size(titleBuf) - 1));
        } else {
            tlen = GetWindowTextW(hRoot, titleBuf, static_cast<int>(std::size(titleBuf)));
        }
    }
    if (tlen > 0) outCtx.windowTitle = sanitizeContextTitleUtf8(wideToUtf8(std::wstring(titleBuf, tlen)));

    outCtx.processName = queryProcessBasenameUtf8(hRoot);
    if (toLowerAscii(outCtx.processName) == "applicationframehost.exe") {
        if (HWND child = FindWindowExW(hRoot, nullptr, L"Windows.UI.Core.CoreWindow", nullptr)) {
            std::string p = queryProcessBasenameUtf8(child);
            if (!p.empty() && toLowerAscii(p) != "applicationframehost.exe") {
                outCtx.processName = std::move(p);
            }
        }
    }
}

} // namespace hoverdict
