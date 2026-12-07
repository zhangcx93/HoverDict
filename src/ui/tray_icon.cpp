#include "ui/tray_icon.h"
#include "ui/resource_ids.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"

#include <commctrl.h>

namespace hoverdict {

bool isSystemTaskbarLight() {
    DWORD val = 0;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val != 0;
    }
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val != 0;
    }
    return false;
}

HICON loadAppIconMetric(HINSTANCE hInst, bool large) {
    if (!hInst) hInst = GetModuleHandleW(nullptr);
    HICON hIcon = nullptr;
    if (SUCCEEDED(LoadIconMetric(hInst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                 large ? LIM_LARGE : LIM_SMALL, &hIcon)) && hIcon) {
        return hIcon;
    }
    int cx = GetSystemMetrics(large ? SM_CXICON : SM_CXSMICON);
    int cy = GetSystemMetrics(large ? SM_CYICON : SM_CYSMICON);
    hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                          IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR));
    return hIcon ? hIcon : CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
}

HICON loadTrayIconForTheme(HINSTANCE hInst, bool lightTaskbar) {
    if (!hInst) hInst = GetModuleHandleW(nullptr);
    const WORD resId = lightTaskbar ? IDI_TRAY_LIGHT : IDI_TRAY_DARK;
    HICON hIcon = nullptr;
    if (SUCCEEDED(LoadIconMetric(hInst, MAKEINTRESOURCEW(resId), LIM_SMALL, &hIcon)) && hIcon) {
        return hIcon;
    }
    int cx = GetSystemMetrics(SM_CXSMICON);
    int cy = GetSystemMetrics(SM_CYSMICON);
    hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(resId),
                                          IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR));
    if (hIcon) return hIcon;
    return loadAppIconMetric(hInst, false);
}

void applyAppIconToWndClass(WNDCLASSEXW& wc, HINSTANCE hInst) {
    if (!hInst) hInst = GetModuleHandleW(nullptr);
    int bigW = GetSystemMetrics(SM_CXICON);
    int bigH = GetSystemMetrics(SM_CYICON);
    int smW  = GetSystemMetrics(SM_CXSMICON);
    int smH  = GetSystemMetrics(SM_CYSMICON);
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                             IMAGE_ICON, bigW, bigH, LR_DEFAULTCOLOR | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                               IMAGE_ICON, smW, smH, LR_DEFAULTCOLOR | LR_SHARED));
}

void AppIconHandles::load(HINSTANCE hInst) {
    reset();
    bigIcon = loadAppIconMetric(hInst, true);
    smallIcon = loadAppIconMetric(hInst, false);
}

void AppIconHandles::applyTo(HWND hwnd) const {
    if (!hwnd) return;
    if (bigIcon)   SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
    if (smallIcon) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
}

void AppIconHandles::reset() {
    if (bigIcon)   { DestroyIcon(bigIcon);   bigIcon = nullptr; }
    if (smallIcon) { DestroyIcon(smallIcon); smallIcon = nullptr; }
}

TrayIcon::~TrayIcon() {
    destroy();
}

bool TrayIcon::create(HWND ownerHwnd) {
    owner_ = ownerHwnd;
    lightTaskbar_ = isSystemTaskbarLight();
    if (icon_) { DestroyIcon(icon_); icon_ = nullptr; }
    icon_ = loadTrayIconForTheme(GetModuleHandleW(nullptr), lightTaskbar_);

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = icon_;
    wcscpy_s(nid.szTip, L"HoverDict");
    added_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    return added_;
}

void TrayIcon::readdAfterExplorerRestart() {
    if (!owner_) return;
    lightTaskbar_ = isSystemTaskbarLight();
    HICON next = loadTrayIconForTheme(GetModuleHandleW(nullptr), lightTaskbar_);
    if (next) {
        if (icon_) DestroyIcon(icon_);
        icon_ = next;
    }
    if (!icon_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = icon_;
    wcscpy_s(nid.szTip, L"HoverDict");
    added_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

void TrayIcon::updateThemeIcon() {
    if (!added_ || !owner_) return;
    bool nowLight = isSystemTaskbarLight();
    if (nowLight == lightTaskbar_ && icon_) return;
    HICON next = loadTrayIconForTheme(GetModuleHandleW(nullptr), nowLight);
    if (!next) return;

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_;
    nid.uID = 1;
    nid.uFlags = NIF_ICON;
    nid.hIcon = next;
    if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        if (icon_) DestroyIcon(icon_);
        icon_ = next;
        lightTaskbar_ = nowLight;
    } else {
        DestroyIcon(next);
    }
}

void TrayIcon::destroy() {
    if (added_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = owner_;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        added_ = false;
    }
    if (icon_) {
        DestroyIcon(icon_);
        icon_ = nullptr;
    }
}

void TrayIcon::updateTooltip(const AppConfig& cfg) {
    if (!added_) return;
    UiLang lang = resolveUiLanguage(cfg.uiLanguage);
    std::wstring wtip = L"HoverDict (" + utf8ToWide(formatShortcut(cfg.shortcutVks)) +
                        L" " + std::to_wstring(cfg.holdMs) + L"ms)";
    if (!cfg.enabled) wtip += L" " + trW(lang, StrId::TrayPausedTag);

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_;
    nid.uID = 1;
    nid.uFlags = NIF_TIP;
    wcsncpy_s(nid.szTip, wtip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayIcon::showContextMenu(const AppConfig& cfg) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    UiLang lang = resolveUiLanguage(cfg.uiLanguage);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN_MAIN, trW(lang, StrId::TrayOpenMain).c_str());
    SetMenuDefaultItem(menu, IDM_TRAY_OPEN_MAIN, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    std::wstring enLabel = trFmtW(lang, StrId::TrayEnabledFmt,
                                  utf8ToWide(formatShortcut(cfg.shortcutVks)),
                                  std::to_wstring(cfg.holdMs));
    AppendMenuW(menu, MF_STRING | (cfg.enabled ? MF_CHECKED : MF_UNCHECKED),
                IDM_TRAY_TOGGLE_ENABLED, enLabel.c_str());
    AppendMenuW(menu, MF_STRING | (cfg.autoReadOnHover ? MF_CHECKED : MF_UNCHECKED),
                IDM_TRAY_TOGGLE_AUTOREAD, trW(lang, StrId::TrayAutoRead).c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_TEST_POPUP, trW(lang, StrId::TrayPreviewPopup).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_IMPORT_DICT, trW(lang, StrId::TrayImportDict).c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_SETUP_GUIDE, trW(lang, StrId::TraySetupGuide).c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_SETTINGS, trW(lang, StrId::TraySettings).c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN_CONFIG, trW(lang, StrId::TrayOpenConfig).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_QUIT, trW(lang, StrId::TrayQuit).c_str());

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(owner_);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, owner_, nullptr);
    PostMessageW(owner_, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

} // namespace hoverdict
