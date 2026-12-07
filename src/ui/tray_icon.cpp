#include "ui/tray_icon.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace hoverdict {

HICON createAppIcon() {
    return TrayIcon::createProgrammaticIcon();
}

TrayIcon::~TrayIcon() {
    destroy();
}

HICON TrayIcon::createProgrammaticIcon() {
    constexpr int W = 32, H = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = W;
    bi.bV5Height = -H;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP colorBmp = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi),
                                        DIB_RGB_COLORS, &bits, nullptr, 0);
    HBITMAP maskBmp = CreateBitmap(W, H, 1, 1, nullptr);
    ReleaseDC(nullptr, dc);
    if (!colorBmp || !bits) {
        if (colorBmp) DeleteObject(colorBmp);
        if (maskBmp) DeleteObject(maskBmp);
        return LoadIconW(nullptr, IDI_APPLICATION);
    }

    auto* px = static_cast<uint32_t*>(bits);
    std::memset(px, 0, W * H * 4);

    // Draw modern rounded indigo-violet gradient badge with crisp white "H"
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            // Rounded square SDF (margin 2px, radius 7px)
            float cx = std::fabs((x + 0.5f) - 16.0f) - 7.0f;
            float cy = std::fabs((y + 0.5f) - 16.0f) - 7.0f;
            float dist = std::sqrt(std::max(cx, 0.0f) * std::max(cx, 0.0f) +
                                   std::max(cy, 0.0f) * std::max(cy, 0.0f)) +
                         std::min(std::max(cx, cy), 0.0f) - 7.0f;
            float alpha = std::max(0.0f, std::min(1.0f, 0.5f - dist));
            if (alpha <= 0.0f) continue;

            float t = (x + y) / 64.0f;
            uint8_t r = static_cast<uint8_t>(79 + t * 48);
            uint8_t g = static_cast<uint8_t>(70 + t * 32);
            uint8_t b = static_cast<uint8_t>(229 + t * 18);

            // Crisp bold "H" letter centered inside
            bool inH = ((x >= 9 && x <= 12) || (x >= 19 && x <= 22)) && (y >= 8 && y <= 23);
            if (x >= 12 && x <= 19 && y >= 14 && y <= 17) inH = true;
            if (inH) { r = 255; g = 255; b = 255; }

            uint8_t a = static_cast<uint8_t>(alpha * 255.0f);
            px[y * W + x] = (static_cast<uint32_t>(a) << 24) |
                            (static_cast<uint32_t>(r) << 16) |
                            (static_cast<uint32_t>(g) << 8)  |
                            static_cast<uint32_t>(b);
        }
    }

    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = maskBmp;
    ii.hbmColor = colorBmp;
    HICON hIcon = CreateIconIndirect(&ii);
    DeleteObject(colorBmp);
    DeleteObject(maskBmp);
    return hIcon ? hIcon : LoadIconW(nullptr, IDI_APPLICATION);
}

bool TrayIcon::create(HWND ownerHwnd) {
    owner_ = ownerHwnd;
    icon_ = createProgrammaticIcon();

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
    if (!owner_ || !icon_) return;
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
