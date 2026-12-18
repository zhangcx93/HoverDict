#include "ui/win/window_chrome.h"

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

float snapHalfPx(float dip, float dpiScale) {
    return (std::floor(dip * dpiScale) + 0.5f) / dpiScale;
}

bool isCaptionBtn(int hit) {
    return hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE;
}

} // namespace

SIZE CustomWindowChrome::outerSizeForClient(int clientWPx, int clientHPx, UINT dpi) {
    if (dpi < 96) dpi = 96;
    int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    return { clientWPx + fx * 2, clientHPx + fy };
}

void CustomWindowChrome::attach(HWND hwnd) {
    if (!hwnd) return;
    DWORD corner = kDwmwcpRound;
    DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &corner, sizeof(corner));
    MARGINS m{ 0, 0, 1, 0 };
    DwmExtendFrameIntoClientArea(hwnd, &m);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void CustomWindowChrome::updateLayout(float clientWDip) {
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
    if (BOOL cmd = TrackPopupMenu(sysMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr)) {
        PostMessageW(hwnd, WM_SYSCOMMAND, static_cast<WPARAM>(cmd), 0);
    }
}

bool CustomWindowChrome::handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, float dpiScale,
                                       const std::function<bool(float, float)>& isClientInteractive,
                                       LRESULT& outResult) {
    switch (msg) {
        case WM_NCCALCSIZE: {
            if (wParam != TRUE || !lParam) return false;
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            UINT dpi = (dpiScale > 0.5f)
                ? std::max<UINT>(96, static_cast<UINT>(std::lround(dpiScale * 96.0f)))
                : std::max<UINT>(96, GetDpiForWindow(hwnd));
            int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
            int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
            RECT* rc = &params->rgrc[0];
            rc->left += fx; rc->right -= fx; rc->bottom -= fy;
            if (IsZoomed(hwnd)) rc->top += fy;
            outResult = 0;
            return true;
        }
        case WM_NCHITTEST: {
            const float sc = std::max(1.0f, dpiScale);
            POINT ptClient{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &ptClient);
            const bool resizable = (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_THICKFRAME) != 0;
            const bool zoomed = IsZoomed(hwnd) != FALSE;
            const int topResizePx = (!resizable || zoomed) ? 0 : std::max(4, static_cast<int>(std::round(5.0f * sc)));
            const int cornerPx = std::max(10, static_cast<int>(std::round(12.0f * sc)));

            LRESULT defHit = DefWindowProcW(hwnd, msg, wParam, lParam);
            if (defHit != HTCLIENT) {
                if (resizable && !zoomed && ptClient.y < topResizePx) {
                    if (defHit == HTLEFT)  { outResult = HTTOPLEFT;  return true; }
                    if (defHit == HTRIGHT) { outResult = HTTOPRIGHT; return true; }
                }
                outResult = defHit;
                return true;
            }
            RECT cr{};
            GetClientRect(hwnd, &cr);
            int wPx = cr.right - cr.left;
            if (resizable && !zoomed && ptClient.y >= 0 && ptClient.y < topResizePx) {
                outResult = (ptClient.x < cornerPx) ? HTTOPLEFT : (ptClient.x >= wPx - cornerPx ? HTTOPRIGHT : HTTOP);
                return true;
            }
            float xDip = static_cast<float>(ptClient.x) / sc;
            float yDip = static_cast<float>(ptClient.y) / sc;
            if (yDip >= 0.0f && yDip < titleBarH_) {
                if (closeRect_.contains(xDip, yDip)) { outResult = HTCLOSE;     return true; }
                if (maxRect_.contains(xDip, yDip))   { outResult = HTMAXBUTTON; return true; }
                if (minRect_.contains(xDip, yDip))   { outResult = HTMINBUTTON; return true; }
                outResult = (isClientInteractive && isClientInteractive(xDip, yDip)) ? HTCLIENT : HTCAPTION;
                return true;
            }
            outResult = HTCLIENT;
            return true;
        }
        case WM_ACTIVATE: {
            bool nowActive = (LOWORD(wParam) != WA_INACTIVE);
            if (nowActive != active_ || (!nowActive && (hoveredBtn_ != 0 || pressedBtn_ != 0))) {
                active_ = nowActive;
                if (!active_) { hoveredBtn_ = 0; pressedBtn_ = 0; }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return false;
        }
        case WM_NCMOUSEMOVE: {
            int hit = static_cast<int>(wParam);
            int nextHover = isCaptionBtn(hit) ? hit : 0;
            if (nextHover != 0 && !trackingNcLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE | TME_NONCLIENT, hwnd, 0 };
                if (TrackMouseEvent(&tme)) trackingNcLeave_ = true;
            }
            if (nextHover != hoveredBtn_) { hoveredBtn_ = nextHover; InvalidateRect(hwnd, nullptr, FALSE); }
            return false;
        }
        case WM_NCMOUSELEAVE:
            trackingNcLeave_ = false;
            if (clearCaptionHover(true)) InvalidateRect(hwnd, nullptr, FALSE);
            return false;

        case WM_NCLBUTTONDOWN: {
            int hit = static_cast<int>(wParam);
            if (isCaptionBtn(hit)) {
                pressedBtn_ = hoveredBtn_ = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
                outResult = 0;
                return true;
            }
            return false;
        }
        case WM_NCLBUTTONDBLCLK:
            if (isCaptionBtn(static_cast<int>(wParam))) { outResult = 0; return true; }
            return false;

        case WM_NCLBUTTONUP: {
            int hit = static_cast<int>(wParam);
            if (isCaptionBtn(hit)) {
                int triggered = (pressedBtn_ == hit) ? hit : 0;
                pressedBtn_ = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
                if (triggered == HTMINBUTTON) PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
                else if (triggered == HTMAXBUTTON) PostMessageW(hwnd, WM_SYSCOMMAND, IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
                else if (triggered == HTCLOSE) PostMessageW(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
                outResult = 0;
                return true;
            }
            if (pressedBtn_ != 0) { pressedBtn_ = 0; InvalidateRect(hwnd, nullptr, FALSE); }
            return false;
        }
        case WM_NCRBUTTONUP:
            if (wParam == HTCAPTION) {
                showSystemMenu(hwnd, { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });
                outResult = 0;
                return true;
            }
            return false;

        default: return false;
    }
}

void CustomWindowChrome::renderCaptionButtons(HWND hwnd, ID2D1RenderTarget* rt,
                                              const UiPalette& pal, float dpiScale) const {
    if (!rt) return;
    const D2D1_COLOR_F glyphCol = withAlpha(pal.textPrimary, active_ ? 0.88f : 0.44f);
    ComPtr<ID2D1SolidColorBrush> brBg, brFg;

    auto drawBg = [&](const RectF& r, int hitId, bool isClose) {
        bool hov = (hoveredBtn_ == hitId), prs = (pressedBtn_ == hitId && hov);
        if (!hov && !prs) return;
        D2D1_COLOR_F c = isClose ? (prs ? rgba(178, 36, 22) : rgba(196, 43, 28))
                                 : (prs ? pal.captionPressBg : pal.captionHoverBg);
        rt->CreateSolidColorBrush(c, &brBg);
        rt->FillRectangle(D2D1::RectF(r.left, r.top, r.right, r.bottom), brBg.Get());
    };

    // Minimize ("—")
    {
        drawBg(minRect_, HTMINBUTTON, false);
        rt->CreateSolidColorBrush(hoveredBtn_ == HTMINBUTTON ? pal.textPrimary : glyphCol, &brFg);
        float cx = (minRect_.left + minRect_.right) * 0.5f;
        float cy = snapHalfPx((minRect_.top + minRect_.bottom) * 0.5f, dpiScale);
        rt->DrawLine(D2D1::Point2F(std::round((cx - 5.0f) * dpiScale) / dpiScale, cy),
                     D2D1::Point2F(std::round((cx + 5.0f) * dpiScale) / dpiScale, cy), brFg.Get(), 1.0f);
    }
    // Maximize / Restore ("□" / "❐")
    {
        drawBg(maxRect_, HTMAXBUTTON, false);
        rt->CreateSolidColorBrush(hoveredBtn_ == HTMAXBUTTON ? pal.textPrimary : glyphCol, &brFg);
        float cx = (maxRect_.left + maxRect_.right) * 0.5f, cy = (maxRect_.top + maxRect_.bottom) * 0.5f;
        if (!(hwnd && IsZoomed(hwnd))) {
            rt->DrawRectangle(D2D1::RectF(snapHalfPx(cx - 4.5f, dpiScale), snapHalfPx(cy - 4.5f, dpiScale),
                                          snapHalfPx(cx + 4.5f, dpiScale), snapHalfPx(cy + 4.5f, dpiScale)),
                              brFg.Get(), 1.0f);
        } else {
            float fl = snapHalfPx(cx - 5.0f, dpiScale), ft = snapHalfPx(cy - 3.0f, dpiScale);
            float fr = snapHalfPx(cx + 3.0f, dpiScale), fb = snapHalfPx(cy + 5.0f, dpiScale);
            rt->DrawRectangle(D2D1::RectF(fl, ft, fr, fb), brFg.Get(), 1.0f);
            float bl = snapHalfPx(cx - 3.0f, dpiScale), bt = snapHalfPx(cy - 5.0f, dpiScale);
            float br = snapHalfPx(cx + 5.0f, dpiScale), bb = snapHalfPx(cy + 3.0f, dpiScale);
            rt->DrawLine(D2D1::Point2F(bl, ft), D2D1::Point2F(bl, bt), brFg.Get(), 1.0f);
            rt->DrawLine(D2D1::Point2F(bl, bt), D2D1::Point2F(br, bt), brFg.Get(), 1.0f);
            rt->DrawLine(D2D1::Point2F(br, bt), D2D1::Point2F(br, bb), brFg.Get(), 1.0f);
            rt->DrawLine(D2D1::Point2F(fr, bb), D2D1::Point2F(br, bb), brFg.Get(), 1.0f);
        }
    }
    // Close ("×")
    {
        drawBg(closeRect_, HTCLOSE, true);
        rt->CreateSolidColorBrush(hoveredBtn_ == HTCLOSE ? rgba(255, 255, 255) : glyphCol, &brFg);
        float cx = (closeRect_.left + closeRect_.right) * 0.5f, cy = (closeRect_.top + closeRect_.bottom) * 0.5f;
        constexpr float d = 4.6f;
        rt->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), brFg.Get(), 1.05f);
        rt->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), brFg.Get(), 1.05f);
    }
}

void drawGearGlyph(ID2D1Factory* factory, ID2D1RenderTarget* rt, const RectF& btnRect,
                   bool hovered, bool windowActive, const UiPalette& pal) {
    if (!factory || !rt) return;
    ComPtr<ID2D1SolidColorBrush> br;
    if (hovered) {
        rt->CreateSolidColorBrush(pal.controlHover, &br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(btnRect.left, btnRect.top, btnRect.right, btnRect.bottom),
                                                   6.0f, 6.0f), br.Get());
    }
    rt->CreateSolidColorBrush(hovered ? pal.textPrimary : withAlpha(pal.textSecondary, windowActive ? 0.92f : 0.48f), &br);

    const float cx = (btnRect.left + btnRect.right) * 0.5f, cy = (btnRect.top + btnRect.bottom) * 0.5f;
    ComPtr<ID2D1PathGeometry> gear;
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(factory->CreatePathGeometry(&gear)) && SUCCEEDED(gear->Open(&sink))) {
        constexpr int kTeeth = 8;
        constexpr float step = 6.28318530718f / static_cast<float>(kTeeth), kRI = 4.85f, kRO = 6.65f;
        for (int i = 0; i < kTeeth; ++i) {
            float a0 = i * step - step * 0.34f, a1 = i * step - step * 0.16f;
            float a2 = i * step + step * 0.16f, a3 = i * step + step * 0.34f;
            auto p = [&](float r, float a) { return D2D1::Point2F(cx + r * std::cos(a), cy + r * std::sin(a)); };
            if (i == 0) sink->BeginFigure(p(kRI, a0), D2D1_FIGURE_BEGIN_HOLLOW);
            else sink->AddLine(p(kRI, a0));
            sink->AddLine(p(kRO, a1));
            sink->AddLine(p(kRO, a2));
            sink->AddLine(p(kRI, a3));
        }
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        rt->DrawGeometry(gear.Get(), br.Get(), 1.25f);
    }
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.15f, 2.15f), br.Get(), 1.25f);
}

void drawLiveCaptionTitleGlyph(ID2D1RenderTarget* rt,
                               ID2D1Factory* /*factory*/,
                               const RectF& btnRect,
                               bool liveActive,
                               bool hovered,
                               const UiPalette& pal) {
    if (!rt || btnRect.empty()) return;

    const D2D1_COLOR_F liveRed = D2D1::ColorF(0.95f, 0.28f, 0.30f, 1.0f);
    const D2D1_ROUNDED_RECT btnRR = D2D1::RoundedRect(
        D2D1::RectF(btnRect.left, btnRect.top, btnRect.right, btnRect.bottom),
        kRadiusControl, kRadiusControl);

    if (liveActive) {
        ComPtr<ID2D1SolidColorBrush> bgBr, bdBr;
        rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.30f, hovered ? 0.24f : 0.15f), &bgBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.30f, hovered ? 0.58f : 0.40f), &bdBr);
        rt->FillRoundedRectangle(btnRR, bgBr.Get());
        rt->DrawRoundedRectangle(btnRR, bdBr.Get(), 1.0f);
    } else if (hovered) {
        ComPtr<ID2D1SolidColorBrush> hBr;
        rt->CreateSolidColorBrush(pal.controlHover, &hBr);
        rt->FillRoundedRectangle(btnRR, hBr.Get());
    }

    const float cx = (btnRect.left + btnRect.right) * 0.5f;
    const float cy = (btnRect.top + btnRect.bottom) * 0.5f;

    ComPtr<ID2D1SolidColorBrush> fgBr;
    const D2D1_COLOR_F fgCol = liveActive ? liveRed : (hovered ? pal.accentText : pal.textSecondary);
    rt->CreateSolidColorBrush(fgCol, &fgBr);

    const D2D1_ROUNDED_RECT box = D2D1::RoundedRect(
        D2D1::RectF(cx - 8.2f, cy - 5.8f, cx + 8.2f, cy + 5.8f), 2.5f, 2.5f);
    rt->DrawRoundedRectangle(box, fgBr.Get(), 1.25f);

    auto drawMiniC = [&](float xMid) {
        const float l = xMid - 2.0f, r = xMid + 1.9f;
        const float t = cy - 2.5f,   b = cy + 2.5f;
        rt->DrawLine(D2D1::Point2F(r, t), D2D1::Point2F(l + 0.5f, t), fgBr.Get(), 1.3f);
        rt->DrawLine(D2D1::Point2F(l, t + 0.4f), D2D1::Point2F(l, b - 0.4f), fgBr.Get(), 1.3f);
        rt->DrawLine(D2D1::Point2F(l + 0.5f, b), D2D1::Point2F(r, b), fgBr.Get(), 1.3f);
    };
    drawMiniC(cx - 3.2f);
    drawMiniC(cx + 3.0f);

    if (liveActive) {
        ComPtr<ID2D1SolidColorBrush> dotBr, haloBr;
        rt->CreateSolidColorBrush(liveRed, &dotBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.30f, 0.32f), &haloBr);
        const D2D1_POINT_2F dotPt = D2D1::Point2F(cx + 8.2f, cy - 5.8f);
        rt->FillEllipse(D2D1::Ellipse(dotPt, 4.0f, 4.0f), haloBr.Get());
        rt->FillEllipse(D2D1::Ellipse(dotPt, 2.3f, 2.3f), dotBr.Get());
    }
}

} // namespace ui
} // namespace hoverdict
