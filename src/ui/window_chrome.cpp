#include "ui/window_chrome.h"

#include <dwmapi.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

namespace {

constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwcpRound = 2;

// Snaps a DIP coordinate to the center of a physical pixel for razor-sharp 1px strokes at any DPI.
float snapHalfPx(float dip, float dpiScale) {
    float px = std::floor(dip * dpiScale) + 0.5f;
    return px / dpiScale;
}

} // namespace

SIZE CustomWindowChrome::outerSizeForClient(int clientWPx, int clientHPx, UINT dpi) {
    if (dpi < 96) dpi = 96;
    int frameX = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    return { clientWPx + frameX * 2, clientHPx + frameY };
}

void CustomWindowChrome::attach(HWND hwnd) {
    if (!hwnd) return;
    DWORD corner = kDwmwcpRound;
    DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &corner, sizeof(corner));

    // Extending a 1px top DWM margin keeps native top-edge drop shadow on Windows 10 while
    // staying well clear of client GDI child controls; our opaque D2D clear fills alpha=1.0.
    MARGINS m{ 0, 0, 1, 0 };
    DwmExtendFrameIntoClientArea(hwnd, &m);

    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void CustomWindowChrome::updateLayout(float clientWDip) {
    clientW_ = clientWDip;
    closeRect_ = { clientWDip - kCaptionBtnW,        0.0f, clientWDip,                    titleBarH_ };
    maxRect_   = { clientWDip - kCaptionBtnW * 2.0f, 0.0f, clientWDip - kCaptionBtnW,     titleBarH_ };
    minRect_   = { clientWDip - kCaptionBtnW * 3.0f, 0.0f, clientWDip - kCaptionBtnW * 2.0f, titleBarH_ };
}

bool CustomWindowChrome::clearCaptionHover(bool alsoClearPress) {
    bool changed = (hoveredBtn_ != 0) || (alsoClearPress && pressedBtn_ != 0);
    hoveredBtn_ = 0;
    if (alsoClearPress) pressedBtn_ = 0;
    return changed;
}

void CustomWindowChrome::showSystemMenu(HWND hwnd, POINT screenPt) const {
    HMENU sysMenu = GetSystemMenu(hwnd, FALSE);
    if (!sysMenu) return;

    const bool zoomed = IsZoomed(hwnd) != FALSE;
    EnableMenuItem(sysMenu, SC_RESTORE,  MF_BYCOMMAND | (zoomed ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(sysMenu, SC_MOVE,     MF_BYCOMMAND | (zoomed ? MF_GRAYED  : MF_ENABLED));
    EnableMenuItem(sysMenu, SC_SIZE,     MF_BYCOMMAND | (zoomed ? MF_GRAYED  : MF_ENABLED));
    EnableMenuItem(sysMenu, SC_MINIMIZE, MF_BYCOMMAND | MF_ENABLED);
    EnableMenuItem(sysMenu, SC_MAXIMIZE, MF_BYCOMMAND | (zoomed ? MF_GRAYED  : MF_ENABLED));
    EnableMenuItem(sysMenu, SC_CLOSE,    MF_BYCOMMAND | MF_ENABLED);
    SetMenuDefaultItem(sysMenu, zoomed ? SC_RESTORE : SC_MAXIMIZE, FALSE);

    BOOL cmd = TrackPopupMenu(sysMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                              screenPt.x, screenPt.y, 0, hwnd, nullptr);
    if (cmd) {
        PostMessageW(hwnd, WM_SYSCOMMAND, static_cast<WPARAM>(cmd), 0);
    }
}

bool CustomWindowChrome::handleMessage(HWND hwnd,
                                       UINT msg,
                                       WPARAM wParam,
                                       LPARAM lParam,
                                       float dpiScale,
                                       const std::function<bool(float xDip, float yDip)>& isClientInteractive,
                                       LRESULT& outResult) {
    switch (msg) {
        case WM_NCCALCSIZE: {
            if (wParam == TRUE && lParam) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                UINT dpi = GetDpiForWindow(hwnd);
                if (dpi < 96) dpi = 96;
                int frameX = GetSystemMetricsForDpi(SM_CXFRAME, dpi);
                int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi);
                int padding = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);

                RECT* rc = &params->rgrc[0];
                rc->left   += frameX + padding;
                rc->right  -= frameX + padding;
                rc->bottom -= frameY + padding;
                if (IsZoomed(hwnd)) {
                    rc->top += frameY + padding;
                }
                outResult = 0;
                return true;
            }
            return false;
        }

        case WM_NCHITTEST: {
            POINT ptScreen{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            POINT ptClient = ptScreen;
            ScreenToClient(hwnd, &ptClient);

            const bool zoomed = IsZoomed(hwnd) != FALSE;
            const int topResizePx = zoomed ? 0 : std::max(4, static_cast<int>(std::round(5.0f * dpiScale)));
            const int cornerPx = std::max(10, static_cast<int>(std::round(12.0f * dpiScale)));

            // Let Windows handle native outer left/right/bottom/bottom-corner resize borders.
            LRESULT defHit = DefWindowProcW(hwnd, msg, wParam, lParam);
            if (defHit != HTCLIENT) {
                if (!zoomed && ptClient.y < topResizePx) {
                    if (defHit == HTLEFT)  { outResult = HTTOPLEFT;  return true; }
                    if (defHit == HTRIGHT) { outResult = HTTOPRIGHT; return true; }
                }
                outResult = defHit;
                return true;
            }

            RECT cr{};
            GetClientRect(hwnd, &cr);
            int wPx = cr.right - cr.left;

            // Top resize border when not maximized (when maximized, y=0 hits caption buttons for Fitts's Law)
            if (!zoomed && ptClient.y >= 0 && ptClient.y < topResizePx) {
                if (ptClient.x < cornerPx)        { outResult = HTTOPLEFT;  return true; }
                if (ptClient.x >= wPx - cornerPx) { outResult = HTTOPRIGHT; return true; }
                outResult = HTTOP;
                return true;
            }

            float xDip = static_cast<float>(ptClient.x) / dpiScale;
            float yDip = static_cast<float>(ptClient.y) / dpiScale;

            if (yDip >= 0.0f && yDip < titleBarH_) {
                if (closeRect_.contains(xDip, yDip)) { outResult = HTCLOSE;     return true; }
                if (maxRect_.contains(xDip, yDip))   { outResult = HTMAXBUTTON; return true; }
                if (minRect_.contains(xDip, yDip))   { outResult = HTMINBUTTON; return true; }
                if (isClientInteractive && isClientInteractive(xDip, yDip)) {
                    outResult = HTCLIENT;
                    return true;
                }
                outResult = HTCAPTION;
                return true;
            }

            outResult = HTCLIENT;
            return true;
        }

        case WM_ACTIVATE: {
            bool nowActive = (LOWORD(wParam) != WA_INACTIVE);
            if (nowActive != active_ || (!nowActive && (hoveredBtn_ != 0 || pressedBtn_ != 0))) {
                active_ = nowActive;
                if (!active_) {
                    hoveredBtn_ = 0;
                    pressedBtn_ = 0;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return false; // Let DefWindowProcW complete normal activation
        }

        case WM_NCMOUSEMOVE: {
            int hit = static_cast<int>(wParam);
            int nextHover = (hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE) ? hit : 0;
            if (nextHover != 0 && !trackingNcLeave_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE | TME_NONCLIENT;
                tme.hwndTrack = hwnd;
                if (TrackMouseEvent(&tme)) trackingNcLeave_ = true;
            }
            if (nextHover != hoveredBtn_) {
                hoveredBtn_ = nextHover;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            // Forward to DefWindowProcW so Windows 11 Snap Layouts flyout tracks HTMAXBUTTON hover cleanly.
            return false;
        }

        case WM_NCMOUSELEAVE: {
            trackingNcLeave_ = false;
            if (hoveredBtn_ != 0 || pressedBtn_ != 0) {
                hoveredBtn_ = 0;
                pressedBtn_ = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return false;
        }

        case WM_NCLBUTTONDOWN: {
            int hit = static_cast<int>(wParam);
            if (hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE) {
                pressedBtn_ = hit;
                hoveredBtn_ = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
                outResult = 0;
                return true; // Swallow so DefWindowProcW never draws legacy classic caption buttons
            }
            return false;
        }

        case WM_NCLBUTTONDBLCLK: {
            int hit = static_cast<int>(wParam);
            if (hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE) {
                outResult = 0;
                return true;
            }
            return false; // HTCAPTION double-click maximizes/restores natively
        }

        case WM_NCLBUTTONUP: {
            int hit = static_cast<int>(wParam);
            if (hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE) {
                int triggered = (pressedBtn_ == hit) ? hit : 0;
                pressedBtn_ = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
                if (triggered == HTMINBUTTON) {
                    PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
                } else if (triggered == HTMAXBUTTON) {
                    PostMessageW(hwnd, WM_SYSCOMMAND, IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
                } else if (triggered == HTCLOSE) {
                    PostMessageW(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
                }
                outResult = 0;
                return true;
            }
            if (pressedBtn_ != 0) {
                pressedBtn_ = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return false;
        }

        case WM_NCRBUTTONUP: {
            if (wParam == HTCAPTION) {
                POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                showSystemMenu(hwnd, pt);
                outResult = 0;
                return true;
            }
            return false;
        }

        default:
            return false;
    }
}

void CustomWindowChrome::renderCaptionButtons(HWND hwnd,
                                              ID2D1RenderTarget* rt,
                                              const UiPalette& pal,
                                              bool dark,
                                              float dpiScale) const {
    if (!rt) return;

    const float glyphAlpha = active_ ? 0.88f : 0.44f;
    const D2D1_COLOR_F glyphCol = withAlpha(pal.textPrimary, glyphAlpha);
    const D2D1_COLOR_F closeHoverBg = rgba(196, 43, 28);   // Windows 11 Fluent Close hover red
    const D2D1_COLOR_F closePressBg = rgba(178, 36, 22);
    const D2D1_COLOR_F btnHoverBg = dark ? rgba(255, 255, 255, 0.075f) : rgba(15, 23, 42, 0.06f);
    const D2D1_COLOR_F btnPressBg = dark ? rgba(255, 255, 255, 0.12f)  : rgba(15, 23, 42, 0.105f);

    ComPtr<ID2D1SolidColorBrush> brBg, brFg;
    auto drawBg = [&](const RectF& r, int hitId, bool isClose) {
        bool hov = (hoveredBtn_ == hitId);
        bool prs = (pressedBtn_ == hitId && hov);
        if (!hov && !prs) return;
        D2D1_COLOR_F c = isClose ? (prs ? closePressBg : closeHoverBg) : (prs ? btnPressBg : btnHoverBg);
        rt->CreateSolidColorBrush(c, &brBg);
        rt->FillRectangle(D2D1::RectF(r.left, r.top, r.right, r.bottom), brBg.Get());
    };

    const float strokeW = 1.0f;
    const bool zoomed = (hwnd && IsZoomed(hwnd) != FALSE);

    // 1) Minimize button ("—")
    {
        drawBg(minRect_, HTMINBUTTON, false);
        rt->CreateSolidColorBrush(hoveredBtn_ == HTMINBUTTON ? pal.textPrimary : glyphCol, &brFg);
        float cx = (minRect_.left + minRect_.right) * 0.5f;
        float cy = snapHalfPx((minRect_.top + minRect_.bottom) * 0.5f, dpiScale);
        float x0 = std::round((cx - 5.0f) * dpiScale) / dpiScale;
        float x1 = std::round((cx + 5.0f) * dpiScale) / dpiScale;
        rt->DrawLine(D2D1::Point2F(x0, cy), D2D1::Point2F(x1, cy), brFg.Get(), strokeW);
    }

    // 2) Maximize / Restore button ("□" / "❐")
    {
        drawBg(maxRect_, HTMAXBUTTON, false);
        rt->CreateSolidColorBrush(hoveredBtn_ == HTMAXBUTTON ? pal.textPrimary : glyphCol, &brFg);
        float cx = (maxRect_.left + maxRect_.right) * 0.5f;
        float cy = (maxRect_.top + maxRect_.bottom) * 0.5f;
        if (!zoomed) {
            float l = snapHalfPx(cx - 4.5f, dpiScale);
            float t = snapHalfPx(cy - 4.5f, dpiScale);
            float r = snapHalfPx(cx + 4.5f, dpiScale);
            float b = snapHalfPx(cy + 4.5f, dpiScale);
            rt->DrawRectangle(D2D1::RectF(l, t, r, b), brFg.Get(), strokeW);
        } else {
            // Front 8x8 square (lower-left)
            float fl = snapHalfPx(cx - 5.0f, dpiScale);
            float ft = snapHalfPx(cy - 3.0f, dpiScale);
            float fr = snapHalfPx(cx + 3.0f, dpiScale);
            float fb = snapHalfPx(cy + 5.0f, dpiScale);
            rt->DrawRectangle(D2D1::RectF(fl, ft, fr, fb), brFg.Get(), strokeW);

            // Back L-frame peeking out top-right (+2, -2)
            float bl = snapHalfPx(cx - 3.0f, dpiScale);
            float bt = snapHalfPx(cy - 5.0f, dpiScale);
            float br = snapHalfPx(cx + 5.0f, dpiScale);
            float bb = snapHalfPx(cy + 3.0f, dpiScale);
            rt->DrawLine(D2D1::Point2F(bl, ft), D2D1::Point2F(bl, bt), brFg.Get(), strokeW);
            rt->DrawLine(D2D1::Point2F(bl, bt), D2D1::Point2F(br, bt), brFg.Get(), strokeW);
            rt->DrawLine(D2D1::Point2F(br, bt), D2D1::Point2F(br, bb), brFg.Get(), strokeW);
            rt->DrawLine(D2D1::Point2F(fr, bb), D2D1::Point2F(br, bb), brFg.Get(), strokeW);
        }
    }

    // 3) Close button ("×")
    {
        drawBg(closeRect_, HTCLOSE, true);
        bool hot = (hoveredBtn_ == HTCLOSE);
        rt->CreateSolidColorBrush(hot ? rgba(255, 255, 255) : glyphCol, &brFg);
        float cx = (closeRect_.left + closeRect_.right) * 0.5f;
        float cy = (closeRect_.top + closeRect_.bottom) * 0.5f;
        float d = 4.6f;
        rt->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), brFg.Get(), 1.05f);
        rt->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), brFg.Get(), 1.05f);
    }
}

void drawGearGlyph(ID2D1Factory* factory,
                   ID2D1RenderTarget* rt,
                   const RectF& btnRect,
                   bool hovered,
                   bool windowActive,
                   const UiPalette& pal) {
    if (!factory || !rt) return;

    ComPtr<ID2D1SolidColorBrush> br;
    if (hovered) {
        rt->CreateSolidColorBrush(pal.controlHover, &br);
        D2D1_ROUNDED_RECT bg = D2D1::RoundedRect(
            D2D1::RectF(btnRect.left, btnRect.top, btnRect.right, btnRect.bottom), 6.0f, 6.0f);
        rt->FillRoundedRectangle(bg, br.Get());
    }

    D2D1_COLOR_F fg = hovered
        ? pal.textPrimary
        : withAlpha(pal.textSecondary, windowActive ? 0.92f : 0.48f);
    rt->CreateSolidColorBrush(fg, &br);

    const float cx = (btnRect.left + btnRect.right) * 0.5f;
    const float cy = (btnRect.top + btnRect.bottom) * 0.5f;

    // 8-tooth Fluent-style stroked gear silhouette
    constexpr int kTeeth = 8;
    constexpr float kTwoPi = 6.28318530718f;
    constexpr float kRInner = 4.85f;
    constexpr float kROuter = 6.65f;

    ComPtr<ID2D1PathGeometry> gear;
    if (SUCCEEDED(factory->CreatePathGeometry(&gear))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(gear->Open(&sink))) {
            const float step = kTwoPi / static_cast<float>(kTeeth);
            for (int i = 0; i < kTeeth; ++i) {
                float a0 = i * step - step * 0.34f;
                float a1 = i * step - step * 0.16f;
                float a2 = i * step + step * 0.16f;
                float a3 = i * step + step * 0.34f;
                D2D1_POINT_2F p0 = D2D1::Point2F(cx + kRInner * std::cos(a0), cy + kRInner * std::sin(a0));
                D2D1_POINT_2F p1 = D2D1::Point2F(cx + kROuter * std::cos(a1), cy + kROuter * std::sin(a1));
                D2D1_POINT_2F p2 = D2D1::Point2F(cx + kROuter * std::cos(a2), cy + kROuter * std::sin(a2));
                D2D1_POINT_2F p3 = D2D1::Point2F(cx + kRInner * std::cos(a3), cy + kRInner * std::sin(a3));
                if (i == 0) sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
                else sink->AddLine(p0);
                sink->AddLine(p1);
                sink->AddLine(p2);
                sink->AddLine(p3);
            }
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->DrawGeometry(gear.Get(), br.Get(), 1.25f);
        }
    }

    // Center hub ring
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.15f, 2.15f), br.Get(), 1.25f);
}

} // namespace ui
} // namespace hoverdict
