#include "ui/win/tray_icon.h"
#include "ui/win/resource_ids.h"
#include "platform/win/win32_window_utils.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"

#include <commctrl.h>

namespace hoverdict {

namespace {

bool readPersonalizeDword(const wchar_t* name, DWORD& out) {
    DWORD sz = sizeof(out);
    return RegGetValueW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                        name, RRF_RT_REG_DWORD, nullptr, &out, &sz) == ERROR_SUCCESS;
}

HICON loadIconRes(HINSTANCE hInst, WORD resId, bool large) {
    if (!hInst) hInst = GetModuleHandleW(nullptr);
    HICON hIcon = nullptr;
    if (SUCCEEDED(LoadIconMetric(hInst, MAKEINTRESOURCEW(resId), large ? LIM_LARGE : LIM_SMALL, &hIcon)) && hIcon) {
        return hIcon;
    }
    int cx = GetSystemMetrics(large ? SM_CXICON : SM_CXSMICON);
    int cy = GetSystemMetrics(large ? SM_CYICON : SM_CYSMICON);
    return static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(resId), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR));
}

NOTIFYICONDATAW makeBaseNid(HWND owner, UINT flags = 0) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner;
    nid.uID = 1;
    nid.uFlags = flags;
    return nid;
}

} // namespace

bool isSystemTaskbarLight() {
    DWORD val = 0;
    if (readPersonalizeDword(L"SystemUsesLightTheme", val)) return val != 0;
    if (readPersonalizeDword(L"AppsUseLightTheme", val)) return val != 0;
    return false;
}

HICON loadAppIconMetric(HINSTANCE hInst, bool large) {
    HICON hIcon = loadIconRes(hInst, IDI_APP_ICON, large);
    return hIcon ? hIcon : CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
}

HICON loadTrayIconForTheme(HINSTANCE hInst, bool lightTaskbar) {
    HICON hIcon = loadIconRes(hInst, lightTaskbar ? IDI_TRAY_LIGHT : IDI_TRAY_DARK, false);
    return hIcon ? hIcon : loadAppIconMetric(hInst, false);
}

void applyAppIconToWndClass(WNDCLASSEXW& wc, HINSTANCE hInst) {
    if (!hInst) hInst = GetModuleHandleW(nullptr);
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
                                             LR_DEFAULTCOLOR | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                               LR_DEFAULTCOLOR | LR_SHARED));
}

void AppIconHandles::load(HINSTANCE hInst) {
    reset();
    bigIcon = loadAppIconMetric(hInst, true);
    smallIcon = loadAppIconMetric(hInst, false);
}

void AppIconHandles::applyTo(HWND hwnd) const {
    if (!hwnd) return;
    if (bigIcon) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
    if (smallIcon) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
}

void AppIconHandles::reset() {
    if (bigIcon) { DestroyIcon(bigIcon); bigIcon = nullptr; }
    if (smallIcon) { DestroyIcon(smallIcon); smallIcon = nullptr; }
}

TrayIcon::~TrayIcon() { destroy(); }

bool TrayIcon::create(HWND ownerHwnd) {
    owner_ = ownerHwnd;
    readdAfterExplorerRestart();
    return added_;
}

void TrayIcon::readdAfterExplorerRestart() {
    if (!owner_) return;
    lightTaskbar_ = isSystemTaskbarLight();
    if (HICON next = loadTrayIconForTheme(GetModuleHandleW(nullptr), lightTaskbar_)) {
        if (icon_) DestroyIcon(icon_);
        icon_ = next;
    }
    if (!icon_) return;
    NOTIFYICONDATAW nid = makeBaseNid(owner_, NIF_MESSAGE | NIF_ICON | NIF_TIP);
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

    NOTIFYICONDATAW nid = makeBaseNid(owner_, NIF_ICON);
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
        NOTIFYICONDATAW nid = makeBaseNid(owner_);
        Shell_NotifyIconW(NIM_DELETE, &nid);
        added_ = false;
    }
    if (icon_) { DestroyIcon(icon_); icon_ = nullptr; }
}

void TrayIcon::updateTooltip(const AppConfig& cfg, bool captionActive) {
    if (!added_) return;
    UiLang lang = resolveUiLanguage(cfg.uiLanguage);
    std::wstring wtip = L"HoverDict (" + utf8ToWide(formatShortcut(cfg.shortcutVks)) +
                        L" " + std::to_wstring(cfg.holdMs) + L"ms)";
    if (captionActive) wtip += L" " + trW(lang, StrId::TrayLiveTag);
    if (!cfg.enabled) wtip += L" " + trW(lang, StrId::TrayPausedTag);

    NOTIFYICONDATAW nid = makeBaseNid(owner_, NIF_TIP);
    wcsncpy_s(nid.szTip, wtip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayIcon::showContextMenu(const AppConfig& cfg, bool captionActive) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    UiLang lang = resolveUiLanguage(cfg.uiLanguage);

    // Group 1: Open UI
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN_MAIN, trW(lang, StrId::TrayOpenMain).c_str());
    SetMenuDefaultItem(menu, IDM_TRAY_OPEN_MAIN, FALSE);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_SETTINGS, trW(lang, StrId::TraySettings).c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_SETUP_GUIDE, trW(lang, StrId::TraySetupGuide).c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_CHECK_UPDATES, trW(lang, StrId::TrayCheckUpdates).c_str());

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    // Group 2: Functions / Actions
    std::wstring captionLabel = captionActive
        ? trW(lang, StrId::TrayLiveCaptionStop)
        : (cfg.captionShortcutVks.empty()
            ? trW(lang, StrId::TrayLiveCaption)
            : trFmtW(lang, StrId::TrayLiveCaptionFmt, utf8ToWide(formatShortcut(cfg.captionShortcutVks))));
    AppendMenuW(menu, MF_STRING | (captionActive ? MF_CHECKED : MF_UNCHECKED),
                IDM_TRAY_LIVE_CAPTION, captionLabel.c_str());

    std::wstring regionLabel = cfg.paragraphShortcutVks.empty()
        ? trW(lang, StrId::TrayTranslateRegion)
        : trFmtW(lang, StrId::TrayTranslateRegionFmt, utf8ToWide(formatShortcut(cfg.paragraphShortcutVks)));
    AppendMenuW(menu, MF_STRING, IDM_TRAY_TRANSLATE_REGION, regionLabel.c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_IMPORT_DICT, trW(lang, StrId::TrayImportDict).c_str());

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    // Group 3: Toggle Options
    std::wstring enLabel = trFmtW(lang, StrId::TrayEnabledFmt,
                                  utf8ToWide(formatShortcut(cfg.shortcutVks)),
                                  std::to_wstring(cfg.holdMs));
    AppendMenuW(menu, MF_STRING | (cfg.enabled ? MF_CHECKED : MF_UNCHECKED), IDM_TRAY_TOGGLE_ENABLED, enLabel.c_str());
    AppendMenuW(menu, MF_STRING | (cfg.autoReadOnHover ? MF_CHECKED : MF_UNCHECKED), IDM_TRAY_TOGGLE_AUTOREAD, trW(lang, StrId::TrayAutoRead).c_str());
    AppendMenuW(menu, MF_STRING | (cfg.runAsAdmin ? MF_CHECKED : MF_UNCHECKED), IDM_TRAY_TOGGLE_ADMIN, trW(lang, StrId::TrayRunAsAdmin).c_str());

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    // Group 4: Quit
    AppendMenuW(menu, MF_STRING, IDM_TRAY_QUIT, trW(lang, StrId::TrayQuit).c_str());

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(owner_);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, owner_, nullptr);
    PostMessageW(owner_, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

} // namespace hoverdict
