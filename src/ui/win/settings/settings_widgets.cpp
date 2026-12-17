#include "ui/win/settings/settings_widgets.h"
#include "platform/win/win32_window_utils.h"

#include <commctrl.h>
#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace settings_ui {

// =============================================================================
// NativeEditHost
// =============================================================================

void NativeEditHost::attach(HWND parent, HINSTANCE hInst, Callbacks cb) {
    parent_ = parent;
    hInst_ = hInst;
    cb_ = std::move(cb);
}

HWND NativeEditHost::createEdit(int id, DWORD extraStyle, const wchar_t* cue) {
    if (!parent_) return nullptr;
    HWND h = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
        0, 0, 100, 22,
        parent_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    if (h) {
        if (cue && *cue) {
            SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue));
        }
        SetWindowSubclass(h, subProc, 1, reinterpret_cast<DWORD_PTR>(this));
        edits_.push_back(h);
    }
    return h;
}

void NativeEditHost::setCue(HWND h, const std::wstring& cue) const {
    if (h) SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue.c_str()));
}

void NativeEditHost::updateTheme(bool dark) {
    const auto pal = ui::getPalette(dark);
    if (bgBrush_) { DeleteObject(bgBrush_); bgBrush_ = nullptr; }
    if (disabledBgBrush_) { DeleteObject(disabledBgBrush_); disabledBgBrush_ = nullptr; }
    bgBrush_ = CreateSolidBrush(pal.inputBgRef);
    disabledBgBrush_ = CreateSolidBrush(pal.inputBgDisabledRef);
    for (HWND e : edits_) {
        if (e) InvalidateRect(e, nullptr, TRUE);
    }
}

LRESULT NativeEditHost::handleCtlColor(HDC hdc, HWND ctrl, bool dark) const {
    const auto pal = ui::getPalette(dark);
    bool en = (!ctrl || IsWindowEnabled(ctrl));
    SetTextColor(hdc, en ? pal.inputFgRef : pal.inputFgDisabledRef);
    SetBkColor(hdc, en ? pal.inputBgRef : pal.inputBgDisabledRef);
    HBRUSH br = en ? bgBrush_ : disabledBgBrush_;
    return reinterpret_cast<LRESULT>(br ? br : GetStockObject(BLACK_BRUSH));
}

void NativeEditHost::ensureFont(float dpiScale, UiLang uiLang) {
    if (!parent_) return;
    if (font_ && std::fabs(fontDpi_ - dpiScale) <= 0.01f && fontLang_ == uiLang) return;

    int fontPx = -static_cast<int>(std::round(13.0f * dpiScale));
    HFONT newFont = CreateFontW(fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                ui::preferredEditFontForUiLang(uiLang));
    if (!newFont) return;

    for (HWND e : edits_) {
        if (e) SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(newFont), FALSE);
    }
    if (font_) DeleteObject(font_);
    font_ = newFont;
    fontDpi_ = dpiScale;
    fontLang_ = uiLang;

    HDC dc = GetDC(parent_);
    HGDIOBJ old = SelectObject(dc, font_);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(parent_, dc);
    editHeightPx_ = std::max(16, static_cast<int>(tm.tmHeight + 2));
}

void NativeEditHost::place(HWND h,
                           const RectF& frameDoc,
                           float dpiScale,
                           bool visible,
                           bool enabled,
                           float rightReserve,
                           float scrollY,
                           float clipTop,
                           float clipBot,
                           const RectF* occluder) const {
    if (!h) return;
    EnableWindow(h, enabled ? TRUE : FALSE);
    if (!visible || frameDoc.empty()) {
        ShowWindow(h, SW_HIDE);
        return;
    }
    RectF fv{ frameDoc.left, frameDoc.top - scrollY, frameDoc.right, frameDoc.bottom - scrollY };
    if (fv.top < clipTop || fv.bottom > clipBot || (occluder && !occluder->empty() && ui::rectsOverlap(fv, *occluder))) {
        ShowWindow(h, SW_HIDE);
        return;
    }
    int topPx = static_cast<int>(std::round(fv.top * dpiScale));
    int hPx = static_cast<int>(std::round(fv.height() * dpiScale));
    int ey = topPx + (hPx - editHeightPx_) / 2;
    int ex = static_cast<int>(std::round((fv.left + 10.0f) * dpiScale));
    int ew = static_cast<int>(std::round((fv.width() - 10.0f - rightReserve) * dpiScale));
    MoveWindow(h, ex, ey, std::max(24, ew), editHeightPx_, TRUE);
    ShowWindow(h, SW_SHOW);
}

bool NativeEditHost::focusAt(std::initializer_list<std::pair<RectF, HWND>> fields, float x, float yDoc) const {
    for (const auto& kv : fields) {
        if (!kv.first.empty() && kv.second && IsWindowVisible(kv.second) &&
            IsWindowEnabled(kv.second) && kv.first.contains(x, yDoc)) {
            SetFocus(kv.second);
            return true;
        }
    }
    return false;
}

void NativeEditHost::destroyEdits() {
    for (HWND e : edits_) {
        if (e) RemoveWindowSubclass(e, subProc, 1);
    }
    edits_.clear();
    parent_ = nullptr;
}

void NativeEditHost::resetResources() {
    if (font_) { DeleteObject(font_); font_ = nullptr; fontDpi_ = 0.0f; }
    if (bgBrush_) { DeleteObject(bgBrush_); bgBrush_ = nullptr; }
    if (disabledBgBrush_) { DeleteObject(disabledBgBrush_); disabledBgBrush_ = nullptr; }
}

LRESULT CALLBACK NativeEditHost::subProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                         UINT_PTR, DWORD_PTR refData) {
    auto* self = reinterpret_cast<NativeEditHost*>(refData);
    if (msg == WM_KEYDOWN && wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE && self && self->cb_.onEscape) {
        self->cb_.onEscape();
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_RETURN && self && self->cb_.onEnter) {
        self->cb_.onEnter(hwnd);
        return 0;
    }
    if ((msg == WM_SETFOCUS || msg == WM_KILLFOCUS) && self && self->cb_.onFocusChanged) {
        self->cb_.onFocusChanged();
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

// =============================================================================
// DropdownOverlay
// =============================================================================

void DropdownOverlay::open(int tag,
                           std::vector<DropdownItem> items,
                           const RectF& anchorWinRect,
                           float minLeft,
                           float maxRight,
                           float minTop,
                           float maxBottom,
                           float itemH,
                           bool twoLine,
                           float maxH,
                           float minW) {
    tag_ = tag;
    items_ = std::move(items);
    itemH_ = itemH;
    twoLine_ = twoLine;
    hoverIdx_ = -1;

    float fullH = static_cast<float>(items_.size()) * itemH_ + 10.0f;
    float dropH = std::min(maxH, fullH);
    scrollY_ = 0.0f;
    maxScrollY_ = std::max(0.0f, fullH - dropH);

    float dropW = std::max(anchorWinRect.width(), minW);
    float left = anchorWinRect.left;
    if (left + dropW > maxRight) left = std::max(minLeft, maxRight - dropW);

    float top = anchorWinRect.bottom + 4.0f;
    if (top + dropH > maxBottom && anchorWinRect.top - 4.0f - dropH > minTop) {
        top = anchorWinRect.top - 4.0f - dropH;
    }
    rect_ = { left, top, left + dropW, top + dropH };
    open_ = true;
}

bool DropdownOverlay::close() {
    if (!open_) return false;
    open_ = false;
    tag_ = 0;
    hoverIdx_ = -1;
    return true;
}

bool DropdownOverlay::clearHover() {
    if (hoverIdx_ < 0) return false;
    hoverIdx_ = -1;
    return true;
}

int DropdownOverlay::hitTest(float x, float y) const {
    if (!open_ || !rect_.contains(x, y)) return -1;
    int idx = static_cast<int>((y + scrollY_ - (rect_.top + 5.0f)) / itemH_);
    return (idx >= 0 && idx < static_cast<int>(items_.size())) ? idx : -1;
}

bool DropdownOverlay::handleMouseMove(float x, float y) {
    if (!open_) return false;
    int next = hitTest(x, y);
    if (next == hoverIdx_) return false;
    hoverIdx_ = next;
    return true;
}

bool DropdownOverlay::handleWheel(int delta) {
    if (!open_ || maxScrollY_ <= 0.5f) return false;
    const float stepDip = platform::win32::querySystemWheelScrollDip(
        delta, std::max(14.0f, itemH_ * 0.55f), std::max(itemH_, rect_.height()));
    float next = std::max(0.0f, std::min(maxScrollY_, scrollY_ - stepDip));
    if (std::fabs(next - scrollY_) <= 0.1f) return false;
    scrollY_ = next;
    return true;
}

void DropdownOverlay::render(const ui::UiPainter& p) const {
    if (!open_ || items_.empty()) return;

    ComPtr<ID2D1SolidColorBrush> shBr;
    p.rt->CreateSolidColorBrush(ui::withAlpha(p.pal.shadowColor, 0.52f), &shBr);
    p.drawBox({ rect_.left - 3.0f, rect_.top - 1.0f, rect_.right + 3.0f, rect_.bottom + 6.0f },
              ui::kRadiusInset + 2.0f, shBr.Get());
    p.drawBox(rect_, ui::kRadiusInset, p.br.surface.Get(), p.br.border.Get());

    p.rt->PushAxisAlignedClip(
        D2D1::RectF(rect_.left + 2.0f, rect_.top + 3.0f, rect_.right - 2.0f, rect_.bottom - 3.0f),
        D2D1_ANTIALIAS_MODE_ALIASED);

    float iy = rect_.top + 5.0f - scrollY_;
    const float rightInset = (maxScrollY_ > 1.0f) ? 12.0f : 5.0f;
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        const auto& it = items_[i];
        RectF ir{ rect_.left + 5.0f, iy, rect_.right - rightInset, iy + itemH_ };
        if (ir.bottom >= rect_.top && ir.top <= rect_.bottom) {
            if (it.selected || i == hoverIdx_) {
                p.drawBox({ ir.left, ir.top + 1.0f, ir.right, ir.bottom - 1.0f },
                          ui::kRadiusControl, it.selected ? p.br.accentSoft.Get() : p.br.ctrlHover.Get());
            }
            RectF txtArea{ ir.left + 10.0f, ir.top, ir.right - 26.0f, ir.bottom };
            ID2D1Brush* titleBr = it.selected ? p.br.accentTxt.Get() : p.br.primary.Get();
            if (twoLine_ && !it.subtitle.empty()) {
                ui::TwoLineSlot lines = ui::layoutTwoLines(txtArea, 17.0f, 15.0f, 2.0f);
                p.drawVCentered(it.title, ui::text::caption(true), lines.line1, titleBr);
                p.drawVCentered(it.subtitle, ui::text::caption(), lines.line2, p.br.muted.Get());
            } else {
                p.drawVCentered(it.title, ui::text::kDropdownItem(it.selected), txtArea, titleBr);
            }
            if (it.selected) {
                float cx = ir.right - 14.0f, cy = (ir.top + ir.bottom) * 0.5f;
                p.rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy), D2D1::Point2F(cx - 1.0f, cy + 3.0f), p.br.accent.Get(), 1.65f);
                p.rt->DrawLine(D2D1::Point2F(cx - 1.0f, cy + 3.0f), D2D1::Point2F(cx + 4.5f, cy - 3.5f), p.br.accent.Get(), 1.65f);
            }
        }
        iy += itemH_;
    }
    p.rt->PopAxisAlignedClip();

    p.drawScrollbar(rect_, scrollY_, maxScrollY_, rect_.height() + maxScrollY_);
}

} // namespace settings_ui
} // namespace hoverdict
