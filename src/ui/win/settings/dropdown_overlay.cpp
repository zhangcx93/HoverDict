#include "ui/win/settings/dropdown_overlay.h"
#include "platform/win/win32_window_utils.h"

#include <windowsx.h>
#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace settings_ui {

namespace {

constexpr wchar_t kDropdownOverlayClass[] = L"HoverDict_DropdownOverlayWnd";
constexpr UINT WM_APP_DROPDOWN_VSYNC = WM_APP + 58;
constexpr UINT_PTR kDropdownFallbackAnimTimerId = 1058;

void drawPlayIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* br) {
    ComPtr<ID2D1Factory> fac;
    rt->GetFactory(&fac);
    ComPtr<ID2D1PathGeometry> geo;
    if (!fac || FAILED(fac->CreatePathGeometry(&geo))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return;
    sink->BeginFigure(D2D1::Point2F(cx - 3.2f, cy - 4.4f), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(cx + 4.4f, cy));
    sink->AddLine(D2D1::Point2F(cx - 3.2f, cy + 4.4f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->FillGeometry(geo.Get(), br);
}

void drawStopIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* br) {
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(cx - 3.6f, cy - 3.6f, cx + 3.6f, cy + 3.6f), 1.2f, 1.2f),
        br);
}

void drawLoadingDots(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* br) {
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 4.2f, cy), 1.4f, 1.4f), br);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.4f, 1.4f), br);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.2f, cy), 1.4f, 1.4f), br);
}

} // namespace

void DropdownOverlay::attach(HWND parent, HINSTANCE hInst, Callbacks cb) {
    destroy();
    parent_ = parent;
    hInst_ = hInst;
    cb_ = std::move(cb);
}

void DropdownOverlay::destroy() {
    open_ = false;
    tag_ = 0;
    frameDriver_.reset();
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
    surface_.release();
    parent_ = nullptr;
    hInst_ = nullptr;
    items_.clear();
    demoChips_.clear();
    chipRectsLocal_.clear();
}

void DropdownOverlay::setAppearance(bool dark, UiLang uiLang, float dpiScale) {
    dark_ = dark;
    uiLang_ = uiLang;
    dpiScale_ = std::max(0.5f, dpiScale);
    if (surface_.factory()) {
        surface_.setUiLanguage(uiLang_);
    }
    if (open_) {
        layoutInternal();
        syncWindowGeometry();
        repaintOverlay();
    }
}

bool DropdownOverlay::ensureChildWindow() {
    if (!parent_) return false;
    if (!surface_.factory()) {
        if (!surface_.init(uiLang_)) return false;
    } else {
        surface_.setUiLanguage(uiLang_);
    }
    if (hwnd_) return true;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = ui::windowThunk<DropdownOverlay, &DropdownOverlay::hwnd_,
                                     &DropdownOverlay::handleMessage>;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kDropdownOverlayClass;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        0, kDropdownOverlayClass, L"",
        WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 10, 10,
        parent_, nullptr, hInst_, this);
    if (hwnd_) {
        frameDriver_.attach(hwnd_, WM_APP_DROPDOWN_VSYNC, 0, kDropdownFallbackAnimTimerId, true);
        frameDriver_.updateTargetMonitor();
    }
    return hwnd_ != nullptr;
}

void DropdownOverlay::layoutInternal() {
    float dropW = std::max(anchorWinRect_.width(), minW_);
    if (!demoChips_.empty()) {
        dropW = std::max(dropW, std::min(510.0f, maxRight_ - minLeft_));
    }
    dropW = std::min(dropW, std::max(200.0f, maxRight_ - minLeft_));

    float left = anchorWinRect_.left;
    if (left + dropW > maxRight_) left = std::max(minLeft_, maxRight_ - dropW);

    auto measureCaptionW = [&](const std::wstring& s, bool bold) -> float {
        if (s.empty()) return 0.0f;
        if (surface_.dwrite()) {
            return std::ceil(surface_.measureTextW(s, ui::text::caption(bold), 260.0f));
        }
        float w = 0.0f;
        for (wchar_t ch : s) w += (ch > 0x024F) ? 11.5f : 6.5f;
        return w;
    };

    headerH_ = 0.0f;
    chipRectsLocal_.clear();
    if (!demoChips_.empty()) {
        const float padX = 10.0f, gapX = 5.0f, gapY = 5.0f, chipH = 22.0f;
        const float prefixW = demoPrefix_.empty() ? 0.0f : (measureCaptionW(demoPrefix_, true) + 8.0f);
        float cx = padX + prefixW;
        float cy = 8.0f;
        int rowCount = 1;
        const float maxRowX = dropW - padX;
        for (const auto& c : demoChips_) {
            std::wstring lbl = c.isTarget ? (c.label + L" \x2605") : c.label;
            const float cw = std::clamp(measureCaptionW(lbl, c.active) + 14.0f, 36.0f, 156.0f);
            if (cx + cw > maxRowX && cx > padX + 2.0f) {
                cx = padX;
                cy += chipH + gapY;
                ++rowCount;
            }
            chipRectsLocal_.push_back({ cx, cy, std::min(maxRowX, cx + cw), cy + chipH });
            cx += cw + gapX;
        }
        headerH_ = 8.0f + static_cast<float>(rowCount) * chipH +
                   static_cast<float>(std::max(0, rowCount - 1)) * gapY + 9.0f;
    }

    footerErrH_ = 0.0f;
    if (!errorNotice_.empty()) {
        const float textW = std::max(120.0f, dropW - 20.0f);
        float textH = 16.0f;
        if (surface_.dwrite()) {
            textH = std::ceil(surface_.measureTextH(errorNotice_, ui::text::captionWrap(), textW));
        }
        footerErrH_ = std::clamp(textH + 14.0f, 28.0f, 56.0f);
    }

    const float listFullH = static_cast<float>(items_.size()) * itemH_ + 10.0f;
    const float maxListH = std::max(itemH_ * 2.0f + 10.0f, maxH_ - headerH_ - footerErrH_);
    const float listH = std::min(maxListH, listFullH);
    const float dropH = headerH_ + listH + footerErrH_;

    scroll_.syncMax(std::max(0.0f, listFullH - listH), frameDriver_.isAnimating());

    float top = anchorWinRect_.bottom + 4.0f;
    if (top + dropH > maxBottom_ && anchorWinRect_.top - 4.0f - dropH > minTop_) {
        top = anchorWinRect_.top - 4.0f - dropH;
    } else if (top + dropH > maxBottom_) {
        top = std::max(minTop_, maxBottom_ - dropH);
    }
    rect_ = { left, top, left + dropW, top + dropH };
    listRectLocal_ = { 0.0f, headerH_, dropW, headerH_ + listH };
}

void DropdownOverlay::syncWindowGeometry() {
    if (!hwnd_ || !open_) return;
    const int xPx = static_cast<int>(std::round(rect_.left * dpiScale_));
    const int yPx = static_cast<int>(std::round(rect_.top * dpiScale_));
    const int wPx = std::max(24, static_cast<int>(std::round(rect_.width() * dpiScale_)));
    const int hPx = std::max(24, static_cast<int>(std::round(rect_.height() * dpiScale_)));

    const int radPx = std::max(4, static_cast<int>(std::round(ui::kRadiusInset * dpiScale_)));
    HRGN rgn = CreateRoundRectRgn(0, 0, wPx + 1, hPx + 1, radPx * 2, radPx * 2);
    SetWindowPos(hwnd_, HWND_TOP, xPx, yPx, wPx, hPx, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    if (rgn) SetWindowRgn(hwnd_, rgn, TRUE);
}

void DropdownOverlay::repaintOverlay() const {
    if (hwnd_ && open_) InvalidateRect(hwnd_, nullptr, FALSE);
}

RectF DropdownOverlay::playButtonRectLocal(const RectF& ir) const {
    const float btnW = 28.0f, btnH = 26.0f;
    const float cy = (ir.top + ir.bottom) * 0.5f;
    return { ir.right - btnW - 4.0f, cy - btnH * 0.5f, ir.right - 4.0f, cy + btnH * 0.5f };
}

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
    anchorWinRect_ = anchorWinRect;
    minLeft_ = minLeft;
    maxRight_ = maxRight;
    minTop_ = minTop;
    maxBottom_ = maxBottom;
    itemH_ = itemH;
    twoLine_ = twoLine;
    maxH_ = maxH;
    minW_ = minW;
    demoPrefix_.clear();
    demoChips_.clear();
    chipRectsLocal_.clear();
    hasPlaying_ = false;
    hasLoading_ = false;
    playingId_.clear();
    loadingId_.clear();
    errorNotice_.clear();
    footerErrH_ = 0.0f;
    hoverIdx_ = -1;
    hoverPlayIdx_ = -1;
    hoverChipIdx_ = -1;
    frameDriver_.cancelAnimation();
    scroll_.reset();

    if (!ensureChildWindow()) {
        open_ = false;
        return;
    }
    open_ = true;
    layoutInternal();
    syncWindowGeometry();
    repaintOverlay();
}

void DropdownOverlay::setDemoHeader(std::wstring prefixLabel, std::vector<DropdownDemoChip> chips) {
    demoPrefix_ = std::move(prefixLabel);
    demoChips_ = std::move(chips);
    hoverChipIdx_ = -1;
    if (open_) {
        layoutInternal();
        syncWindowGeometry();
        repaintOverlay();
    }
}

void DropdownOverlay::setPlaybackState(bool playing, std::string playingId,
                                       bool loading, std::string loadingId) {
    hasPlaying_ = playing;
    playingId_ = std::move(playingId);
    hasLoading_ = loading;
    loadingId_ = std::move(loadingId);
    repaintOverlay();
}

void DropdownOverlay::setErrorNotice(std::wstring err) {
    if (errorNotice_ == err) return;
    errorNotice_ = std::move(err);
    if (open_) {
        layoutInternal();
        syncWindowGeometry();
        repaintOverlay();
    }
}

void DropdownOverlay::updateItemsPreservingScroll(std::vector<DropdownItem> items) {
    items_ = std::move(items);
    hoverIdx_ = -1;
    hoverPlayIdx_ = -1;
    if (open_) {
        layoutInternal();
        syncWindowGeometry();
        repaintOverlay();
    }
}

bool DropdownOverlay::close() {
    if (!open_) return false;
    open_ = false;
    tag_ = 0;
    frameDriver_.cancelAnimation();
    hoverIdx_ = -1;
    hoverPlayIdx_ = -1;
    hoverChipIdx_ = -1;
    trackingLeave_ = false;
    demoChips_.clear();
    chipRectsLocal_.clear();
    errorNotice_.clear();
    footerErrH_ = 0.0f;
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    surface_.releaseBackBuffer();
    return true;
}

DropdownHit DropdownOverlay::hitTestActionLocal(float x, float y) const {
    if (!open_ || x < 0.0f || y < 0.0f || x > rect_.width() || y > rect_.height()) return {};
    for (size_t i = 0; i < chipRectsLocal_.size() && i < demoChips_.size(); ++i) {
        if (chipRectsLocal_[i].contains(x, y)) {
            return { DropdownHit::Kind::DemoChip, static_cast<int>(i), demoChips_[i].langCode };
        }
    }
    if (!listRectLocal_.contains(x, y)) return {};
    const float effScrollY = scroll_.snappedDip(dpiScale_);
    const int idx = static_cast<int>((y + effScrollY - (listRectLocal_.top + 5.0f)) / itemH_);
    if (idx < 0 || idx >= static_cast<int>(items_.size())) return {};
    const float rightInset = (scroll_.maxScroll > 1.0f) ? 12.0f : 5.0f;
    const float iy = listRectLocal_.top + 5.0f - effScrollY + static_cast<float>(idx) * itemH_;
    const RectF ir{ listRectLocal_.left + 5.0f, iy, listRectLocal_.right - rightInset, iy + itemH_ };
    if (items_[static_cast<size_t>(idx)].playable && playButtonRectLocal(ir).contains(x, y)) {
        return { DropdownHit::Kind::PlayItem, idx, items_[static_cast<size_t>(idx)].id };
    }
    return { DropdownHit::Kind::SelectItem, idx, items_[static_cast<size_t>(idx)].id };
}

bool DropdownOverlay::tickAnimation(const ui::FrameTime& ft) {
    if (!open_ || !hwnd_) return false;
    const bool keepRunning = scroll_.step(ft.dt, dpiScale_);
    RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    return keepRunning;
}

bool DropdownOverlay::handleWheel(int delta) {
    if (!open_ || scroll_.maxScroll <= 0.5f) return false;
    const float stepDip = platform::win32::querySystemWheelScrollDip(
        delta, std::max(14.0f, itemH_ * 0.55f), std::max(itemH_, listRectLocal_.height()));
    if (!scroll_.addStep(-stepDip, delta)) return false;
    hoverIdx_ = hoverPlayIdx_ = -1;
    frameDriver_.requestAnimation();
    return true;
}

void DropdownOverlay::renderShadowOnParent(const ui::UiPainter& p) const {
    if (!open_ || items_.empty()) return;
    ComPtr<ID2D1SolidColorBrush> shBr;
    p.rt->CreateSolidColorBrush(ui::withAlpha(p.pal.shadowColor, 0.45f), &shBr);
    if (shBr) {
        p.drawBox({ rect_.left - 3.0f, rect_.top - 1.0f, rect_.right + 3.0f, rect_.bottom + 5.0f },
                  ui::kRadiusInset + 2.0f, shBr.Get());
    }
}

void DropdownOverlay::paintToDC(HDC targetDc) {
    if (!hwnd_ || !targetDc || !open_ || items_.empty()) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int wPx = rc.right - rc.left;
    const int hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0 || !surface_.beginDraw(wPx, hPx, dpiScale_, false, nullptr, true)) return;

    const auto pal = ui::getPalette(dark_);
    const ui::UiBrushes& br = surface_.brushes(pal, dark_);
    ui::UiPainter p{ surface_.rt(), surface_.dwrite(), pal, surface_.formats(), br, dark_ };

    const float w = static_cast<float>(wPx) / dpiScale_;
    const float h = static_cast<float>(hPx) / dpiScale_;
    p.rt->Clear(pal.surface);
    p.drawBox({ 0.5f, 0.5f, w - 0.5f, h - 0.5f }, ui::kRadiusInset, p.br.surface.Get(), p.br.border.Get(), 1.0f);

    if (headerH_ > 0.0f && !demoChips_.empty()) {
        if (!demoPrefix_.empty() && !chipRectsLocal_.empty()) {
            const float prefRight = std::max(10.0f, chipRectsLocal_[0].left - 4.0f);
            p.drawVCentered(demoPrefix_, ui::text::caption(true),
                            { 10.0f, 8.0f, prefRight, 30.0f }, p.br.muted.Get());
        }
        for (size_t i = 0; i < demoChips_.size() && i < chipRectsLocal_.size(); ++i) {
            const auto& c = demoChips_[i];
            const RectF& cr = chipRectsLocal_[i];
            const bool hov = (static_cast<int>(i) == hoverChipIdx_);
            p.drawBox(cr, 5.0f,
                      c.active ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.inset.Get()),
                      c.active ? p.br.accentBd.Get() : p.br.border.Get(),
                      c.active ? 1.15f : 0.85f);
            std::wstring lbl = c.isTarget ? (c.label + L" \x2605") : c.label;
            p.drawCentered(lbl, ui::text::caption(c.active), cr,
                           c.active ? p.br.accentTxt.Get() : p.br.sec.Get());
        }
        p.rt->DrawLine(D2D1::Point2F(1.0f, listRectLocal_.top),
                       D2D1::Point2F(w - 1.0f, listRectLocal_.top),
                       p.br.div.Get(), 1.0f);
    }

    p.rt->PushAxisAlignedClip(
        D2D1::RectF(listRectLocal_.left + 2.0f, listRectLocal_.top + 3.0f,
                    listRectLocal_.right - 2.0f, listRectLocal_.bottom - 3.0f),
        D2D1_ANTIALIAS_MODE_ALIASED);

    const float effScrollY = scroll_.snappedDip(dpiScale_);
    float iy = listRectLocal_.top + 5.0f - effScrollY;
    const float rightInset = (scroll_.maxScroll > 1.0f) ? 12.0f : 5.0f;
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        const auto& it = items_[i];
        RectF ir{ listRectLocal_.left + 5.0f, iy, listRectLocal_.right - rightInset, iy + itemH_ };
        if (ir.bottom >= listRectLocal_.top && ir.top <= listRectLocal_.bottom) {
            const bool rowHov = (i == hoverIdx_ || i == hoverPlayIdx_);
            if (it.selected || rowHov) {
                p.drawBox({ ir.left, ir.top + 1.0f, ir.right, ir.bottom - 1.0f },
                          ui::kRadiusControl, it.selected ? p.br.accentSoft.Get() : p.br.ctrlHover.Get());
            }
            const float rightReserve = it.playable ? 58.0f : 26.0f;
            RectF txtArea{ ir.left + 10.0f, ir.top, ir.right - rightReserve, ir.bottom };
            ID2D1Brush* titleBr = it.selected ? p.br.accentTxt.Get() : p.br.primary.Get();
            if (twoLine_ && !it.subtitle.empty()) {
                ui::TwoLineSlot lines = ui::layoutTwoLines(txtArea, 17.0f, 15.0f, 2.0f);
                p.drawVCentered(it.title, ui::text::caption(true), lines.line1, titleBr);
                p.drawVCentered(it.subtitle, ui::text::caption(), lines.line2, p.br.muted.Get());
            } else {
                p.drawVCentered(it.title, ui::text::kDropdownItem(it.selected), txtArea, titleBr);
            }
            if (it.selected) {
                float cx = ir.right - (it.playable ? 44.0f : 14.0f);
                float cy = (ir.top + ir.bottom) * 0.5f;
                p.rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy), D2D1::Point2F(cx - 1.0f, cy + 3.0f), p.br.accent.Get(), 1.65f);
                p.rt->DrawLine(D2D1::Point2F(cx - 1.0f, cy + 3.0f), D2D1::Point2F(cx + 4.5f, cy - 3.5f), p.br.accent.Get(), 1.65f);
            }
            if (it.playable) {
                const RectF pb = playButtonRectLocal(ir);
                const bool isPlaying = hasPlaying_ && playingId_ == it.id;
                const bool isLoading = hasLoading_ && loadingId_ == it.id;
                const bool playHov = (i == hoverPlayIdx_);
                p.drawBox(pb, 6.0f,
                          isPlaying ? p.br.accent.Get()
                                    : (isLoading || playHov ? p.br.accentSoft.Get() : p.br.ctrl.Get()),
                          (isPlaying || isLoading || playHov) ? p.br.accentBd.Get() : p.br.border.Get(),
                          0.95f);
                const float pcx = (pb.left + pb.right) * 0.5f;
                const float pcy = (pb.top + pb.bottom) * 0.5f;
                if (isPlaying) drawStopIcon(p.rt, pcx, pcy, p.br.onAccent.Get());
                else if (isLoading) drawLoadingDots(p.rt, pcx, pcy, p.br.accentTxt.Get());
                else drawPlayIcon(p.rt, pcx, pcy, playHov ? p.br.accentTxt.Get() : p.br.sec.Get());
            }
        }
        iy += itemH_;
    }
    p.rt->PopAxisAlignedClip();
    p.drawScrollbar(listRectLocal_, effScrollY, scroll_.maxScroll, listRectLocal_.height() + scroll_.maxScroll);
    if (footerErrH_ > 0.0f && !errorNotice_.empty()) {
        const RectF errBox{ 1.0f, listRectLocal_.bottom, w - 1.0f, h - 1.0f };
        p.rt->FillRectangle(D2D1::RectF(errBox.left, errBox.top, errBox.right, errBox.bottom),
                            p.br.dangerSoft.Get());
        p.rt->DrawLine(D2D1::Point2F(1.0f, listRectLocal_.bottom),
                       D2D1::Point2F(w - 1.0f, listRectLocal_.bottom),
                       p.br.dangerBd.Get(), 1.0f);
        p.drawText(errorNotice_, ui::text::captionWrap(),
                   RectF{ errBox.left + 9.0f, errBox.top + 6.0f, errBox.right - 9.0f, errBox.bottom - 5.0f },
                   p.br.danger.Get());
    }
    surface_.endDrawAndBlit(targetDc, wPx, hPx);
}

LRESULT DropdownOverlay::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            paintToDC(dc);
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_PRINTCLIENT:
            paintToDC(reinterpret_cast<HDC>(wParam));
            return 0;

        case WM_MOUSEMOVE: {
            if (!trackingLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingLeave_ = true;
            }
            const float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            const auto h = hitTestActionLocal(x, y);
            const int nextItem = (h.kind == DropdownHit::Kind::SelectItem) ? h.index : -1;
            const int nextPlay = (h.kind == DropdownHit::Kind::PlayItem) ? h.index : -1;
            const int nextChip = (h.kind == DropdownHit::Kind::DemoChip) ? h.index : -1;
            if (nextItem != hoverIdx_ || nextPlay != hoverPlayIdx_ || nextChip != hoverChipIdx_) {
                hoverIdx_ = nextItem;
                hoverPlayIdx_ = nextPlay;
                hoverChipIdx_ = nextChip;
                repaintOverlay();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingLeave_ = false;
            if (hoverIdx_ >= 0 || hoverPlayIdx_ >= 0 || hoverChipIdx_ >= 0) {
                hoverIdx_ = hoverPlayIdx_ = hoverChipIdx_ = -1;
                repaintOverlay();
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, hasHover() ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_MOUSEWHEEL:
            handleWheel(GET_WHEEL_DELTA_WPARAM(wParam));
            return 0;

        case WM_APP_DROPDOWN_VSYNC:
            frameDriver_.handleVsync([this](const ui::FrameTime& ft) { return tickAnimation(ft); });
            return 0;

        case WM_TIMER:
            if (frameDriver_.handleTimer(
                    wParam,
                    [this](const ui::FrameTime& ft) { return tickAnimation(ft); },
                    [](size_t) {})) {
                return 0;
            }
            break;

        case WM_LBUTTONUP: {
            const float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            const DropdownHit hit = hitTestActionLocal(x, y);
            if (hit.kind != DropdownHit::Kind::None && cb_.onHit) {
                const int activeTag = tag_;
                cb_.onHit(activeTag, hit);
            }
            return 0;
        }

        case WM_DESTROY:
            frameDriver_.reset();
            hwnd_ = nullptr;
            open_ = false;
            surface_.release();
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace settings_ui
} // namespace hoverdict
