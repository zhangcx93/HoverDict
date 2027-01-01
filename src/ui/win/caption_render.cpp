#include "ui/win/caption_window.h"

#include "common/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace hoverdict {

namespace {

D2D1_COLOR_F lerpColorF(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t) {
    const float u = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(a.r + (b.r - a.r) * u,
                        a.g + (b.g - a.g) * u,
                        a.b + (b.b - a.b) * u,
                        a.a + (b.a - a.a) * u);
}

} // namespace

void CaptionWindow::renderFrame(bool isRetry) {
    if (!hwnd_ || minimized_ || winWPx_ <= 0 || winHPx_ <= 0) return;
    singleFramePending_ = false;

    const auto frameT0 = std::chrono::steady_clock::now();
    const bool fastResizing = isActivelyResizing();
    if (layoutDirty_ || pendingResizeLayout_) {
        const bool wasResize = pendingResizeLayout_;
        layoutDirty_ = false;
        pendingResizeLayout_ = false;
        rebuildChromeAndTextLayouts(/*viewportOnly=*/fastResizing, /*snapScrollImmediate=*/wasResize);
        if (state_.isScrollMoving() && !frameDriver_.isAnimating()) {
            startAnimTimer();
        }
    }

    if (!surf_.beginDraw(winWPx_, winHPx_, dpiScale_, /*layeredGrayscale=*/true,
                         textRenderParams_.Get(), /*allowOversizeDib=*/fastResizing)) {
        return;
    }

    ID2D1DCRenderTarget* rt = surf_.rt();
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    if (cachedBrushRt_ != rt || !scratchBrushA_ || !scratchBrushB_) {
        scratchBrushA_.Reset();
        scratchBrushB_.Reset();
        if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &scratchBrushA_)) ||
            FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &scratchBrushB_))) {
            surf_.endDrawToLayeredWindow(hwnd_, { winLeftPx_, winTopPx_ }, 255);
            return;
        }
        cachedBrushRt_ = rt;
    }
    auto brushA = [&](const D2D1_COLOR_F& c) -> ID2D1SolidColorBrush* {
        scratchBrushA_->SetColor(c);
        return scratchBrushA_.Get();
    };
    auto brushB = [&](const D2D1_COLOR_F& c) -> ID2D1SolidColorBrush* {
        scratchBrushB_->SetColor(c);
        return scratchBrushB_.Get();
    };

    const ui::UiPalette cardPal = ui::getPalette(dark_);
    const ui::UiPalette darkPal = ui::getPalette(true);
    const float sc = std::max(1.0f, dpiScale_);
    const float wDip = static_cast<float>(winWPx_) / sc;
    const float hDip = static_cast<float>(winHPx_) / sc;

    const float bm = std::clamp(state_.backdropMix, 0.0f, 1.0f);
    const float transMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
    const float paneGlass = state_.locked ? 0.0f : std::clamp(state_.glassMix, 0.0f, 1.0f);
    const float glassHover = paneGlass * transMix;
    const ui::UiPalette& pal = cardPal;

    // 1. Rounded Card / Frosted Liquid Glass / 1-of-255 Transparent Hit Fill
    const D2D1_RECT_F cardRect = D2D1::RectF(0.5f, 0.5f, wDip - 0.5f, hDip - 0.5f);
    const D2D1_ROUNDED_RECT cardRR = D2D1::RoundedRect(cardRect, ui::kRadiusCard, ui::kRadiusCard);

    const float baseBgAlpha = dark_ ? (state_.locked ? 0.88f : 0.94f) : (state_.locked ? 0.92f : 0.97f);
    float bgAlpha = baseBgAlpha * bm;
    const bool invisibleHitFill = (!state_.locked && bgAlpha < (1.0f / 255.0f) && paneGlass <= 0.01f);
    if (invisibleHitFill) bgAlpha = 1.0f / 255.0f;

    const D2D1_COLOR_F cardFillCol = invisibleHitFill
        ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f / 255.0f)
        : ui::withAlpha(cardPal.popupBg, bgAlpha);
    const D2D1_COLOR_F borderCol = ui::withAlpha(
        cardPal.popupBorder,
        ((state_.mouseInside && !state_.locked) ? 0.96f : 0.84f) * bm);

    if (paneGlass > 0.01f) {
        glassSurface_.drawFrostedGlassPane(rt, cardRR, wDip, hDip, paneGlass, !fastResizing);
    }
    if (invisibleHitFill) {
        rt->FillRectangle(cardRect, brushA(cardFillCol));
    } else if (bgAlpha > 0.0f) {
        rt->FillRoundedRectangle(cardRR, brushA(cardFillCol));
    }

    auto drawPillLabel = [&](const RectF& r, ToolbarLabelSlot slot, const D2D1_COLOR_F& col, float leftInset = 0.0f) {
        const auto& cl = toolbarLabelLayouts_[slot];
        if (!cl.layout || cl.widthDip <= 0.0f) return;
        const float x = (leftInset > 0.0f)
            ? (r.left + leftInset)
            : (r.left + (r.width() - cl.widthDip) * 0.5f);
        const float y = (r.top - 0.5f) + ((r.height() + 0.5f) - cl.heightDip) * 0.5f;
        const bool needClip = (x < r.left + 1.0f) || (x + cl.widthDip > r.right - 1.0f);
        if (needClip) {
            rt->PushAxisAlignedClip(D2D1::RectF(r.left + 1.0f, r.top, r.right - 1.0f, r.bottom),
                                    D2D1_ANTIALIAS_MODE_ALIASED);
        }
        rt->DrawTextLayout(D2D1::Point2F(x, y), cl.layout.Get(), brushA(col));
        if (needClip) rt->PopAxisAlignedClip();
    };

    // 2. Unobtrusive Top-Left Live Dot & 3-Bar Meter (or PAUSED Badge)
    const D2D1_COLOR_F liveCoral = D2D1::ColorF(0.95f, 0.30f, 0.32f, 1.0f);
    const D2D1_COLOR_F statusDotCol = state_.displayedSnapshot.paused ? pal.warning : liveCoral;
    const float unhoveredBase = state_.locked
        ? (0.85f * (1.0f - std::clamp(state_.unlockReveal, 0.0f, 1.0f)))
        : std::max(0.0f, 1.0f - state_.toolbarReveal * 1.35f);
    const float unhoveredAlpha = state_.displayedSnapshot.paused ? unhoveredBase : (unhoveredBase * bm);

    if (unhoveredAlpha > 0.02f) {
        if (state_.displayedSnapshot.paused) {
            const float pw = 18.0f + toolbarMeasure_.pausedTextW + 8.0f;
            const RectF pr{ 12.0f, 7.0f, 12.0f + pw, 25.0f };
            const D2D1_ROUNDED_RECT prr = D2D1::RoundedRect(D2D1::RectF(pr.left, pr.top, pr.right, pr.bottom), 5.0f, 5.0f);
            rt->FillRoundedRectangle(prr, brushA(ui::withAlpha(
                transMix > 0.3f ? D2D1::ColorF(0.07f, 0.09f, 0.13f, 1.0f) : pal.warning,
                (transMix > 0.3f ? 0.88f : 0.16f) * unhoveredAlpha)));
            rt->DrawRoundedRectangle(prr, brushA(ui::withAlpha(
                pal.warning, (transMix > 0.3f ? 0.82f : 0.56f) * unhoveredAlpha)), 0.95f);
            const D2D1_COLOR_F pFgCol = ui::withAlpha(
                transMix > 0.3f ? D2D1::ColorF(1.0f, 0.82f, 0.32f, 1.0f) : pal.warning,
                std::min(1.0f, 0.96f * (transMix > 0.3f ? 1.0f : unhoveredAlpha)));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pr.left + 8.5f, (pr.top + pr.bottom) * 0.5f), 2.8f, 2.8f), brushA(pFgCol));
            drawPillLabel(pr, kTbPaused, pFgCol, 16.0f);
        } else {
            const D2D1_POINT_2F dotPt = D2D1::Point2F(18.0f, 15.5f);
            rt->FillEllipse(D2D1::Ellipse(dotPt, 5.2f, 5.2f), brushA(ui::withAlpha(statusDotCol, 0.22f * unhoveredAlpha)));
            rt->FillEllipse(D2D1::Ellipse(dotPt, 3.1f, 3.1f), brushA(ui::withAlpha(statusDotCol, 0.90f * unhoveredAlpha)));
            ui::drawThreeBarAudioMeter(rt, 26.0f, 15.5f, state_.liveMeterSmoothed, false,
                                       brushA(ui::withAlpha(pal.accentText, 0.78f * unhoveredAlpha)),
                                       brushB(ui::withAlpha(pal.textMuted, 0.34f * unhoveredAlpha)));
        }
    }

    // 3. Locked Mode [Unlock] Pill OR Unlocked Hover Micro-Toolbar
    if (state_.locked) {
        if (state_.unlockReveal > 0.01f) {
            const float ua = std::clamp(state_.unlockReveal, 0.0f, 1.0f);
            const bool darkPill = state_.transparentMode || dark_;
            const D2D1_COLOR_F bgCol = darkPill
                ? D2D1::ColorF(0.07f, 0.09f, 0.13f, (state_.unlockPillHovered ? 0.96f : 0.90f) * ua)
                : ui::withAlpha(state_.unlockPillHovered ? cardPal.controlHover : cardPal.controlBg, 0.96f * ua);
            const D2D1_COLOR_F bdCol = darkPill
                ? (state_.unlockPillHovered ? D2D1::ColorF(0.38f, 0.68f, 1.0f, 0.96f * ua) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.32f * ua))
                : ui::withAlpha(state_.unlockPillHovered ? cardPal.accentBorder : cardPal.surfaceBorder, 0.96f * ua);
            const D2D1_COLOR_F fgCol = darkPill
                ? D2D1::ColorF(1.0f, 1.0f, 1.0f, ua)
                : ui::withAlpha(cardPal.textPrimary, ua);
            const auto& ur = chrome_.unlockPillDip;
            const D2D1_ROUNDED_RECT urr = D2D1::RoundedRect(D2D1::RectF(ur.left, ur.top, ur.right, ur.bottom), ui::kRadiusControl, ui::kRadiusControl);
            rt->FillRoundedRectangle(urr, brushA(bgCol));
            rt->DrawRoundedRectangle(urr, brushA(bdCol), 1.0f);
            ui::drawLockPadlockIcon(rt, ur.left + 12.0f, (ur.top + ur.bottom) * 0.5f, true, brushA(fgCol));
            drawPillLabel({ ur.left + 21.0f, ur.top, ur.right - 6.0f, ur.bottom }, kTbUnlockTip, fgCol, 1.0f);
        }
    } else if (state_.toolbarReveal > 0.01f) {
        const float ta = state_.toolbarReveal;
        if (glassHover > 0.02f) {
            const RectF& leadBtn = chrome_.primaryModeBtnDip();
            glassSurface_.drawFrostedGlassCapsule(rt, std::max(4.0f, leadBtn.left - 4.5f),
                                                  chrome_.clearBtnDip.right + 4.5f, glassHover);
            glassSurface_.drawFrostedGlassCapsule(rt, chrome_.sourceSystemDip.left - 4.5f,
                                                  std::min(wDip - 4.0f, chrome_.closeBtnDip.right + 4.5f), glassHover);
        }

        const float gm = glassHover;
        auto mixUi = [&](const D2D1_COLOR_F& cardC, float cardA, const D2D1_COLOR_F& glassC) {
            return lerpColorF(ui::withAlpha(cardC, cardA * ta), ui::withAlpha(glassC, glassC.a * ta), gm);
        };
        const D2D1_COLOR_F cPillBg   = mixUi(pal.controlBg, 0.88f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f));
        const D2D1_COLOR_F cPillHov  = mixUi(pal.controlHover, 0.98f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f));
        const D2D1_COLOR_F cPillBd   = mixUi(pal.surfaceBorder, 0.92f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f));
        const D2D1_COLOR_F cPriFg    = mixUi(pal.textPrimary, 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        const D2D1_COLOR_F cSecFg    = mixUi(pal.textSecondary, 0.86f, D2D1::ColorF(0.88f, 0.93f, 0.99f, 0.86f));
        const D2D1_COLOR_F cAccBg    = mixUi(pal.segActiveBg, 0.98f, D2D1::ColorF(0.22f, 0.74f, 0.97f, 0.30f));
        const D2D1_COLOR_F cAccBd    = mixUi(pal.segActiveBorder, 0.96f, D2D1::ColorF(0.49f, 0.84f, 1.0f, 0.72f));
        const D2D1_COLOR_F cAccFg    = mixUi(pal.accentText, 1.0f, D2D1::ColorF(0.55f, 0.88f, 1.0f, 1.0f));
        const D2D1_COLOR_F cWarnBg   = mixUi(pal.warning, 0.22f, ui::withAlpha(darkPal.warning, 0.28f));
        const D2D1_COLOR_F cWarnBd   = mixUi(pal.warning, 0.62f, ui::withAlpha(darkPal.warning, 0.78f));
        const D2D1_COLOR_F cWarnFg   = mixUi(pal.warning, 1.0f, D2D1::ColorF(1.0f, 0.84f, 0.34f, 1.0f));
        const D2D1_COLOR_F cMeterAct = mixUi(pal.accentText, 1.0f, D2D1::ColorF(0.49f, 0.84f, 1.0f, 1.0f));
        const D2D1_COLOR_F cMeterDim = mixUi(pal.textMuted, 0.42f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f));

        auto drawBtnShell = [&](const RectF& r, ui::CaptionControlHit id, bool accentActive = false, bool warnActive = false) {
            const bool hov = (hoveredControl_ == id);
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), ui::kRadiusControl, ui::kRadiusControl);
            if (warnActive) {
                rt->FillRoundedRectangle(rr, brushA(hov ? cPillHov : cWarnBg));
                rt->DrawRoundedRectangle(rr, brushA(cWarnBd), 0.9f);
            } else if (accentActive) {
                rt->FillRoundedRectangle(rr, brushA(cAccBg));
                rt->DrawRoundedRectangle(rr, brushA(cAccBd), 0.9f);
            } else {
                rt->FillRoundedRectangle(rr, brushA(hov ? cPillHov : cPillBg));
                rt->DrawRoundedRectangle(rr, brushA(cPillBd), 0.8f);
            }
        };

        const float midY = (chrome_.pauseBtnDip.top + chrome_.pauseBtnDip.bottom) * 0.5f;
        const bool paused = state_.displayedSnapshot.paused;

        drawBtnShell(chrome_.pauseBtnDip, ui::CaptionControlHit::LivePauseToggle, false, paused);
        glassSurface_.drawPausePlayIcon(rt, surf_.factory(),
                                        (chrome_.pauseBtnDip.left + chrome_.pauseBtnDip.right) * 0.5f, midY,
                                        paused, brushA(paused ? cWarnFg : cPriFg));

        ui::drawThreeBarAudioMeter(rt, chrome_.meterSlotDip.left + 2.0f, midY, state_.liveMeterSmoothed,
                                   paused, brushA(cMeterAct), brushB(cMeterDim));

        const bool hasContent = !state_.displayedSnapshot.segments.empty();
        drawBtnShell(chrome_.clearBtnDip, ui::CaptionControlHit::ClearTranscript);
        const D2D1_COLOR_F clearFg = hasContent
            ? ((hoveredControl_ == ui::CaptionControlHit::ClearTranscript) ? cPriFg : cSecFg)
            : ui::withAlpha(cSecFg, 0.42f);
        ui::drawClearTrashIcon(rt, (chrome_.clearBtnDip.left + chrome_.clearBtnDip.right) * 0.5f, midY, brushA(clearFg));

        const bool sysOn = (state_.displayedSnapshot.source == AudioCaptureSource::System ||
                            state_.displayedSnapshot.source == AudioCaptureSource::Both);
        const bool micOn = (state_.displayedSnapshot.source == AudioCaptureSource::Microphone ||
                            state_.displayedSnapshot.source == AudioCaptureSource::Both);

        drawBtnShell(chrome_.sourceSystemDip, ui::CaptionControlHit::SourceSystemToggle, sysOn);
        if (chrome_.compactSourceIcons) {
            glassSurface_.drawSpeakerIcon(rt, surf_.factory(),
                                          (chrome_.sourceSystemDip.left + chrome_.sourceSystemDip.right) * 0.5f, midY,
                                          brushA(sysOn ? cAccFg : cSecFg));
        } else {
            glassSurface_.drawSpeakerIcon(rt, surf_.factory(), chrome_.sourceSystemDip.left + 11.5f, midY,
                                          brushA(sysOn ? cAccFg : cSecFg));
            drawPillLabel(chrome_.sourceSystemDip, kTbSourceSystem, sysOn ? cPriFg : cSecFg, 20.0f);
        }

        drawBtnShell(chrome_.sourceMicDip, ui::CaptionControlHit::SourceMicToggle, micOn);
        if (chrome_.compactSourceIcons) {
            glassSurface_.drawMicIcon(rt, surf_.factory(),
                                      (chrome_.sourceMicDip.left + chrome_.sourceMicDip.right) * 0.5f, midY,
                                      brushA(micOn ? cAccFg : cSecFg));
        } else {
            glassSurface_.drawMicIcon(rt, surf_.factory(), chrome_.sourceMicDip.left + 11.0f, midY,
                                      brushA(micOn ? cAccFg : cSecFg));
            drawPillLabel(chrome_.sourceMicDip, kTbSourceMic, micOn ? cPriFg : cSecFg, 19.5f);
        }

        const D2D1_ROUNDED_RECT trackRR = D2D1::RoundedRect(
            D2D1::RectF(chrome_.modeTrackDip.left, chrome_.modeTrackDip.top,
                        chrome_.modeTrackDip.right, chrome_.modeTrackDip.bottom),
            ui::kRadiusControl, ui::kRadiusControl);
        rt->FillRoundedRectangle(trackRR, brushA(cPillBg));
        rt->DrawRoundedRectangle(trackRR, brushA(cPillBd), 0.8f);

        auto drawSeg = [&](const RectF& sr, CaptionDisplayMode m, ui::CaptionControlHit hitId, ToolbarLabelSlot slot) {
            const bool active = (state_.displayedSnapshot.displayMode == m);
            const bool hov = (hoveredControl_ == hitId);
            if (active || hov) {
                const D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(
                    D2D1::RectF(sr.left, sr.top, sr.right, sr.bottom), ui::kRadiusSegThumb, ui::kRadiusSegThumb);
                rt->FillRoundedRectangle(srr, brushA(active ? cAccBg : cPillHov));
                if (active) rt->DrawRoundedRectangle(srr, brushA(cAccBd), 0.8f);
            }
            drawPillLabel(sr, slot, active ? cPriFg : cSecFg);
        };
        drawSeg(chrome_.modeOrigDip, CaptionDisplayMode::OriginalOnly, ui::CaptionControlHit::ModeOrig, kTbModeOrig);
        drawSeg(chrome_.modeTransDip, CaptionDisplayMode::TranslationOnly, ui::CaptionControlHit::ModeTrans, kTbModeTrans);
        drawSeg(chrome_.modeBilingualDip, CaptionDisplayMode::Bilingual, ui::CaptionControlHit::ModeBilingual, kTbModeBilingual);

        drawBtnShell(chrome_.transparentBtnDip, ui::CaptionControlHit::TransparentToggle, state_.transparentMode);
        ui::drawTransparentToggleIcon(
            rt, (chrome_.transparentBtnDip.left + chrome_.transparentBtnDip.right) * 0.5f, midY, state_.transparentMode,
            brushA(state_.transparentMode ? cAccFg
                                          : ((hoveredControl_ == ui::CaptionControlHit::TransparentToggle) ? cPriFg : cSecFg)));

        if (!chrome_.lockBtnDip.empty()) {
            drawBtnShell(chrome_.lockBtnDip, ui::CaptionControlHit::LockToggle);
            ui::drawLockPadlockIcon(rt, (chrome_.lockBtnDip.left + chrome_.lockBtnDip.right) * 0.5f, midY, false,
                                    brushA((hoveredControl_ == ui::CaptionControlHit::LockToggle) ? cPriFg : cSecFg));
        } else if (!chrome_.alwaysOnTopBtnDip.empty()) {
            drawBtnShell(chrome_.alwaysOnTopBtnDip, ui::CaptionControlHit::AlwaysOnTopToggle, state_.alwaysOnTop);
            glassSurface_.drawPinIcon(
                rt, surf_.factory(),
                (chrome_.alwaysOnTopBtnDip.left + chrome_.alwaysOnTopBtnDip.right) * 0.5f, midY,
                state_.alwaysOnTop,
                brushA(state_.alwaysOnTop
                           ? cAccFg
                           : ((hoveredControl_ == ui::CaptionControlHit::AlwaysOnTopToggle) ? cPriFg : cSecFg)));
        }

        const bool minHov = (hoveredControl_ == ui::CaptionControlHit::MinimizeButton);
        if (minHov) {
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(chrome_.minimizeBtnDip.left, chrome_.minimizeBtnDip.top,
                                              chrome_.minimizeBtnDip.right, chrome_.minimizeBtnDip.bottom),
                                  ui::kRadiusControl, ui::kRadiusControl),
                brushA(cPillHov));
        }
        ID2D1Brush* minFg = brushA(minHov ? cPriFg : cSecFg);
        const float minMidX = (chrome_.minimizeBtnDip.left + chrome_.minimizeBtnDip.right) * 0.5f;
        const float minY = (std::floor(midY * sc) + 0.5f) / sc;
        rt->DrawLine(D2D1::Point2F(minMidX - 4.2f, minY), D2D1::Point2F(minMidX + 4.2f, minY), minFg, 1.35f);

        const bool closeHov = (hoveredControl_ == ui::CaptionControlHit::CloseButton);
        if (closeHov) {
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(chrome_.closeBtnDip.left, chrome_.closeBtnDip.top,
                                              chrome_.closeBtnDip.right, chrome_.closeBtnDip.bottom),
                                  ui::kRadiusControl, ui::kRadiusControl),
                brushA(ui::withAlpha(pal.dangerSoft, ta)));
        }
        ID2D1Brush* closeFg = brushA(closeHov ? ui::withAlpha(pal.danger, ta) : cSecFg);
        const float xMid = (chrome_.closeBtnDip.left + chrome_.closeBtnDip.right) * 0.5f;
        rt->DrawLine(D2D1::Point2F(xMid - 3.6f, midY - 3.6f), D2D1::Point2F(xMid + 3.6f, midY + 3.6f), closeFg, 1.35f);
        rt->DrawLine(D2D1::Point2F(xMid + 3.6f, midY - 3.6f), D2D1::Point2F(xMid - 3.6f, midY + 3.6f), closeFg, 1.35f);

        if (gm > 0.02f) {
            ID2D1Brush* gripSh = brushA(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.34f * gm * ta));
            rt->DrawLine(D2D1::Point2F(wDip - 11.0f, hDip - 3.5f), D2D1::Point2F(wDip - 3.5f, hDip - 11.0f), gripSh, 1.8f);
            rt->DrawLine(D2D1::Point2F(wDip - 7.5f, hDip - 3.5f), D2D1::Point2F(wDip - 3.5f, hDip - 7.5f), gripSh, 1.8f);
        }
        ID2D1Brush* gripBr = brushA(mixUi(pal.textMuted, 0.38f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.65f)));
        rt->DrawLine(D2D1::Point2F(wDip - 11.0f, hDip - 4.5f), D2D1::Point2F(wDip - 4.5f, hDip - 11.0f), gripBr, 1.0f);
        rt->DrawLine(D2D1::Point2F(wDip - 7.5f, hDip - 4.5f), D2D1::Point2F(wDip - 4.5f, hDip - 7.5f), gripBr, 1.0f);
    }

    // 4. Unified Continuous Flowing Transcript Viewport
    const RectF& vp = chrome_.feedViewportDip;
    const float clipPadX = (transMix > 0.02f && transStyle_.lineStripAlpha > 0.01f) ? 8.0f : 3.0f;
    const float clipBottom = std::min(hDip - 2.5f, vp.bottom + 6.0f);
    rt->PushAxisAlignedClip(D2D1::RectF(vp.left - clipPadX, vp.top, vp.right + clipPadX, clipBottom),
                            D2D1_ANTIALIAS_MODE_ALIASED);

    if (visualBlocks_.empty()) {
        telemetry_.hasSourceCaret = telemetry_.hasTransCaret = false;
        telemetry_.sourceCaretAlpha = telemetry_.transCaretAlpha = 0.0f;
        telemetry_.blocks.clear();
        if (!errorBannerContent_.visible) {
            ensureStatusTextLayout(vp.width());
            const auto& stLay = statusLayout_.value();
            if (stLay.layout) {
                const float sy = std::max(vp.top, vp.bottom - 4.0f - stLay.heightDip);
                if (transMix > 0.05f) {
                    ID2D1Brush* stSh = brushA(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.90f * transMix));
                    static constexpr float kOffsets[4][2] = { {-1.1f, 0.0f}, {1.1f, 0.0f}, {0.0f, -1.1f}, {0.0f, 1.5f} };
                    for (const auto& o : kOffsets) {
                        rt->DrawTextLayout(D2D1::Point2F(vp.left + o[0], sy + o[1]), stLay.layout.Get(), stSh);
                    }
                }
                const D2D1_COLOR_F cardStCol = state_.displayedSnapshot.isErrorStatus
                    ? cardPal.warning
                    : ui::withAlpha(cardPal.textSecondary, 0.86f);
                const D2D1_COLOR_F transStCol = state_.displayedSnapshot.isErrorStatus
                    ? D2D1::ColorF(1.0f, 0.86f, 0.38f, 1.0f)
                    : D2D1::ColorF(transStyle_.textColor.r, transStyle_.textColor.g, transStyle_.textColor.b, 1.0f);
                rt->DrawTextLayout(D2D1::Point2F(vp.left, sy), stLay.layout.Get(),
                                   brushA(lerpColorF(cardStCol, transStCol, transMix)));
            }
        }
    } else {
        const float effScrollY = state_.effectiveScrollY(dpiScale_);
        const float baseY = vp.top - effScrollY;
        for (auto& blk : visualBlocks_) {
            const float bTop = baseY + blk.feedTopDip;
            float cy = bTop;
            if (blk.origLineIdx >= 0) {
                auto& rl = renderedLines_[static_cast<size_t>(blk.origLineIdx)];
                const float h = rl.rectDip.height();
                rl.rectDip.top = cy;
                rl.rectDip.bottom = cy + h;
                cy += h;
            }
            if (blk.transLineIdx >= 0) {
                if (blk.origLineIdx >= 0) cy += ui::kCaptionSegmentLineGapDip;
                auto& rl = renderedLines_[static_cast<size_t>(blk.transLineIdx)];
                const float h = rl.rectDip.height();
                rl.rectDip.top = cy;
                rl.rectDip.bottom = cy + h;
            }
            blk.topDip = bTop;
        }

        const D2D1_COLOR_F cardPri = dark_ ? D2D1::ColorF(0.98f, 0.99f, 1.0f, 1.0f) : cardPal.textPrimary;
        const D2D1_COLOR_F cardSec = dark_ ? D2D1::ColorF(0.84f, 0.88f, 0.94f, 1.0f) : cardPal.textSecondary;
        const D2D1_COLOR_F transCol = D2D1::ColorF(
            transStyle_.textColor.r, transStyle_.textColor.g, transStyle_.textColor.b, 1.0f);
        const bool heavyResizeSpike = fastResizing && (lastResizeRenderCostMs_ > 8.5f);
        const uint64_t curBitmapGen = ++bitmapRenderGen_;
        const bool scrollMoving = state_.isScrollMoving();
        const D2D1_PIXEL_FORMAT premulPf =
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);

        auto bakeLineIntoTarget = [&](ID2D1BitmapRenderTarget* compRt,
                                      ID2D1SolidColorBrush* fgBr,
                                      ID2D1SolidColorBrush* shBr,
                                      const RenderedLineHit& rl,
                                      bool pureTrans,
                                      float padDip,
                                      UINT pxW,
                                      UINT pxH,
                                      float exactDipW,
                                      float exactDipH) -> bool {
            if (!compRt || !fgBr) return false;
            if (pureTrans && transStyle_.drawOutline) {
                if (scratchMaskParentRt_ != rt || !scratchMaskRt_ || !scratchMaskBr_ ||
                    std::fabs(scratchMaskScale_ - sc) > 1e-3f ||
                    scratchMaskWPx_ < pxW || scratchMaskHPx_ < pxH) {
                    scratchMaskRt_.Reset();
                    scratchMaskBr_.Reset();
                    scratchMaskParentRt_ = nullptr;
                    const UINT allocW = std::min<UINT>(4096u, std::max<UINT>(scratchMaskWPx_, ((pxW + 127u) / 128u) * 128u));
                    const UINT allocH = std::min<UINT>(4096u, std::max<UINT>(scratchMaskHPx_, ((pxH + 63u) / 64u) * 64u));
                    const D2D1_SIZE_F mDipSz = D2D1::SizeF(static_cast<float>(allocW) / sc, static_cast<float>(allocH) / sc);
                    const D2D1_SIZE_U mPxSz = D2D1::SizeU(allocW, allocH);
                    if (SUCCEEDED(rt->CreateCompatibleRenderTarget(
                            &mDipSz, &mPxSz, &premulPf, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &scratchMaskRt_)) &&
                        scratchMaskRt_ &&
                        SUCCEEDED(scratchMaskRt_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &scratchMaskBr_)) &&
                        scratchMaskBr_) {
                        scratchMaskRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                        scratchMaskRt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                        if (textRenderParams_) scratchMaskRt_->SetTextRenderingParams(textRenderParams_.Get());
                        scratchMaskParentRt_ = rt;
                        scratchMaskWPx_ = allocW;
                        scratchMaskHPx_ = allocH;
                        scratchMaskScale_ = sc;
                    }
                }
                Microsoft::WRL::ComPtr<ID2D1Bitmap> maskBmp;
                if (scratchMaskRt_ && scratchMaskBr_) {
                    // Full clear ensures bilinear sampling at srcSub's boundary always sees pure (0,0,0,0).
                    scratchMaskRt_->BeginDraw();
                    scratchMaskRt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                    scratchMaskRt_->DrawTextLayout(D2D1::Point2F(padDip, padDip), rl.layout.Get(), scratchMaskBr_.Get());
                    if (SUCCEEDED(scratchMaskRt_->EndDraw())) scratchMaskRt_->GetBitmap(&maskBmp);
                }
                if (!maskBmp) return false;
                const D2D1_RECT_F srcSub = D2D1::RectF(0.0f, 0.0f, exactDipW, exactDipH);
                compRt->BeginDraw();
                compRt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                auto stamp = [&](float dx, float dy, float opacity) {
                    compRt->DrawBitmap(maskBmp.Get(),
                                       D2D1::RectF(dx, dy, dx + exactDipW, dy + exactDipH),
                                       opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &srcSub);
                };
                if (transStyle_.drawShadow) stamp(0.0f, 1.85f, 0.68f);
                constexpr float kCard = 1.20f, kDiag = 0.90f;
                stamp(-kCard, 0.0f, 0.96f);
                stamp(kCard, 0.0f, 0.96f);
                stamp(0.0f, -kCard, 0.96f);
                stamp(0.0f, kCard, 0.96f);
                stamp(-kDiag, -kDiag, 0.86f);
                stamp(kDiag, -kDiag, 0.86f);
                stamp(-kDiag, kDiag, 0.86f);
                stamp(kDiag, kDiag, 0.86f);
                compRt->DrawTextLayout(D2D1::Point2F(padDip, padDip), rl.layout.Get(), fgBr);
                return SUCCEEDED(compRt->EndDraw());
            }

            compRt->BeginDraw();
            compRt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            if (shBr) {
                if (pureTrans && transStyle_.drawShadow) {
                    shBr->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.88f));
                    compRt->DrawTextLayout(D2D1::Point2F(padDip, padDip + 1.85f), rl.layout.Get(), shBr);
                    if (transStyle_.lineStripAlpha <= 0.01f) {
                        shBr->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.80f));
                        compRt->DrawTextLayout(D2D1::Point2F(padDip + 0.85f, padDip + 1.15f), rl.layout.Get(), shBr);
                    }
                } else if (!pureTrans && dark_) {
                    shBr->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.52f));
                    compRt->DrawTextLayout(D2D1::Point2F(padDip + 0.8f, padDip + 1.0f), rl.layout.Get(), shBr);
                }
            }
            compRt->DrawTextLayout(D2D1::Point2F(padDip, padDip), rl.layout.Get(), fgBr);
            return SUCCEEDED(compRt->EndDraw());
        };

        auto drawLine = [&](int lineIdx, float fillAlpha, float primaryToneMix, bool hasActiveCaret,
                            float& outActualX, float& outActualY, bool& outHasGlide) {
            outHasGlide = false;
            if (lineIdx < 0) return false;
            const auto& rl = renderedLines_[static_cast<size_t>(lineIdx)];
            if (!rl.layout) return false;
            float lx = rl.rectDip.left;
            float ly = rl.rectDip.top;
            const auto* tr = state_.textAnim.findTransferForTarget(rl.segmentId, rl.isTranslation);
            const bool hasGlide = (tr != nullptr) &&
                tr->resolveGlideOrigin(rl.rectDip.left, rl.rectDip.top, vp.right, effScrollY, vp.top, lx, ly);
            outActualX = lx;
            outActualY = ly;
            outHasGlide = hasGlide;
            const float lh = rl.rectDip.height();
            if (ly + lh <= vp.top + 1.0f || ly >= clipBottom - 0.5f) return true;

            if (transMix > 0.02f && transStyle_.lineStripAlpha > 0.01f) {
                const float rightPad = hasActiveCaret ? 14.0f : 7.0f;
                const float stripRight = std::min(vp.right + 6.0f, lx + rl.contentWidthDip + rightPad);
                rt->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(lx - 7.0f, ly - 1.5f, stripRight, ly + lh + 1.5f), 5.0f, 5.0f),
                    brushA(D2D1::ColorF(0.02f, 0.03f, 0.05f, transStyle_.lineStripAlpha * transMix)));
            }

            const float cardSlotAlpha = (bm > 0.01f)
                ? std::clamp((fillAlpha - transMix) / std::max(0.01f, bm), 0.0f, 1.0f)
                : 1.0f;
            const bool primaryTone = (primaryToneMix >= 0.5f);
            const D2D1_COLOR_F cardCol = lerpColorF(cardSec, cardPri, primaryToneMix);
            const bool pureTrans = (transMix >= 0.99f);
            const bool pureCard = (bm >= 0.99f);
            bool drawnViaBitmap = false;

            if (!fastResizing && rl.layoutVersion != 0) {
                auto blitCachedBitmap = [&](ID2D1Bitmap* bmp, float wB, float hB, float padB,
                                            bool hasSubRect, float opacity) {
                    if (opacity <= 0.004f) return;
                    const float drawX = lx - padB;
                    const float drawY = ly - padB;
                    const bool pixelAligned = !scrollMoving && !hasGlide &&
                        std::fabs(drawX * sc - std::round(drawX * sc)) < 0.06f &&
                        std::fabs(drawY * sc - std::round(drawY * sc)) < 0.06f;
                    const D2D1_RECT_F dstR = D2D1::RectF(drawX, drawY, drawX + wB, drawY + hB);
                    const D2D1_RECT_F srcR = D2D1::RectF(0.0f, 0.0f, wB, hB);
                    rt->DrawBitmap(bmp, dstR, opacity,
                                   pixelAligned ? D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                                                : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                                   hasSubRect ? &srcR : nullptr);
                };

                auto resolveModeBitmap = [&](bool wantTrans, ID2D1Bitmap*& outBmp,
                                             float& outW, float& outH, float& outPad, bool& outSubRect) -> bool {
                    outBmp = nullptr;
                    const uint64_t lineKey = (((rl.segmentId << 1u) | (rl.isTranslation ? 1u : 0u)) << 1u) |
                                             (wantTrans ? 1u : 0u);
                    const D2D1_COLOR_F bakedFg = wantTrans ? transCol : (primaryTone ? cardPri : cardSec);
                    uint32_t styleKey = (wantTrans ? 1u : 0u) | (dark_ ? 2u : 0u);
                    if (wantTrans) {
                        if (transStyle_.drawOutline) styleKey |= 4u;
                        if (transStyle_.drawShadow) styleKey |= 8u;
                        if (transStyle_.lineStripAlpha > 0.01f) styleKey |= 32u;
                        styleKey |= (static_cast<uint32_t>(std::lround(transStyle_.textColor.r * 255.0f)) << 8u) |
                                    (static_cast<uint32_t>(std::lround(transStyle_.textColor.g * 255.0f)) << 16u) |
                                    (static_cast<uint32_t>(std::lround(transStyle_.textColor.b * 255.0f)) << 24u);
                    } else if (primaryTone) {
                        styleKey |= 16u;
                    }

                    for (auto& slot : activeLineSurfs_) {
                        if (slot.bitmap && slot.parentRt == rt &&
                            slot.key == lineKey && slot.layoutVersion == rl.layoutVersion &&
                            slot.styleKey == styleKey && std::fabs(slot.dpiScale - sc) <= 1e-3f) {
                            slot.lastUsedGen = ++activeSurfUseSeq_;
                            outBmp = slot.bitmap.Get();
                            outW = slot.widthDip; outH = slot.heightDip; outPad = slot.padDip;
                            outSubRect = true;
                            return true;
                        }
                    }

                    const float padDip = std::ceil(5.0f * sc) / sc;
                    const float rawW = std::max(16.0f, std::min(rl.rectDip.width(), rl.contentWidthDip) + 4.0f) + padDip * 2.0f;
                    const float rawH = std::max(14.0f, lh) + padDip * 2.0f;
                    const UINT pxW = static_cast<UINT>(std::clamp<int>(static_cast<int>(std::ceil(rawW * sc)), 1, 4096));
                    const UINT pxH = static_cast<UINT>(std::clamp<int>(static_cast<int>(std::ceil(rawH * sc)), 1, 4096));
                    const float exactDipW = static_cast<float>(pxW) / sc;
                    const float exactDipH = static_cast<float>(pxH) / sc;

                    if (state_.textAnim.isLineAnimating(rl.segmentId, rl.isTranslation) && (pureTrans || pureCard)) {
                        ActiveLineSurface* targetSlot = nullptr;
                        for (auto& slot : activeLineSurfs_) if (slot.key == lineKey) { targetSlot = &slot; break; }
                        if (!targetSlot) for (auto& slot : activeLineSurfs_) if (!slot.rt || slot.key == 0) { targetSlot = &slot; break; }
                        if (!targetSlot) {
                            targetSlot = &activeLineSurfs_[0];
                            for (size_t si = 1; si < activeLineSurfs_.size(); ++si) {
                                if (activeLineSurfs_[si].lastUsedGen < targetSlot->lastUsedGen) targetSlot = &activeLineSurfs_[si];
                            }
                        }
                        auto& activeSlot = *targetSlot;
                        if (activeSlot.parentRt != rt || !activeSlot.rt || !activeSlot.fgBr || !activeSlot.shBr ||
                            std::fabs(activeSlot.dpiScale - sc) > 1e-3f ||
                            activeSlot.capWPx < pxW || activeSlot.capHPx < pxH) {
                            const UINT prevW = (activeSlot.parentRt == rt && std::fabs(activeSlot.dpiScale - sc) <= 1e-3f) ? activeSlot.capWPx : 0u;
                            const UINT prevH = (activeSlot.parentRt == rt && std::fabs(activeSlot.dpiScale - sc) <= 1e-3f) ? activeSlot.capHPx : 0u;
                            activeSlot.reset();
                            const UINT allocW = std::min<UINT>(4096u, std::max<UINT>(prevW, ((pxW + 127u) / 128u) * 128u));
                            const UINT allocH = std::min<UINT>(4096u, std::max<UINT>(prevH, ((pxH + 63u) / 64u) * 64u));
                            const D2D1_SIZE_F aDipSz = D2D1::SizeF(static_cast<float>(allocW) / sc, static_cast<float>(allocH) / sc);
                            const D2D1_SIZE_U aPxSz = D2D1::SizeU(allocW, allocH);
                            if (SUCCEEDED(rt->CreateCompatibleRenderTarget(
                                    &aDipSz, &aPxSz, &premulPf, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &activeSlot.rt)) &&
                                activeSlot.rt &&
                                SUCCEEDED(activeSlot.rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &activeSlot.fgBr)) &&
                                SUCCEEDED(activeSlot.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &activeSlot.shBr)) &&
                                activeSlot.fgBr && activeSlot.shBr) {
                                activeSlot.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                                activeSlot.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                                if (textRenderParams_) activeSlot.rt->SetTextRenderingParams(textRenderParams_.Get());
                                activeSlot.parentRt = rt;
                                activeSlot.capWPx = allocW;
                                activeSlot.capHPx = allocH;
                                activeSlot.dpiScale = sc;
                            } else {
                                activeSlot.reset();
                            }
                        }
                        if (activeSlot.rt && activeSlot.fgBr && activeSlot.shBr) {
                            activeSlot.fgBr->SetColor(bakedFg);
                            if (bakeLineIntoTarget(activeSlot.rt.Get(), activeSlot.fgBr.Get(), activeSlot.shBr.Get(),
                                                   rl, wantTrans, padDip, pxW, pxH, exactDipW, exactDipH) &&
                                SUCCEEDED(activeSlot.rt->GetBitmap(&activeSlot.bitmap)) && activeSlot.bitmap) {
                                activeSlot.key = lineKey;
                                activeSlot.layoutVersion = rl.layoutVersion;
                                activeSlot.lastUsedGen = ++activeSurfUseSeq_;
                                activeSlot.styleKey = styleKey;
                                activeSlot.widthDip = exactDipW;
                                activeSlot.heightDip = exactDipH;
                                activeSlot.padDip = padDip;
                                outBmp = activeSlot.bitmap.Get();
                                outW = exactDipW; outH = exactDipH; outPad = padDip;
                                outSubRect = true;
                                return true;
                            }
                        }
                        return false;
                    }

                    auto& cached = lineBitmapCache_[lineKey];
                    if (!cached.bitmap || cached.rt != rt || cached.layoutVersion != rl.layoutVersion ||
                        std::fabs(cached.dpiScale - sc) > 1e-3f || cached.styleKey != styleKey) {
                        cached = CachedLineBitmap{};
                        const D2D1_SIZE_F dipSz = D2D1::SizeF(exactDipW, exactDipH);
                        const D2D1_SIZE_U pxSz = D2D1::SizeU(pxW, pxH);
                        Microsoft::WRL::ComPtr<ID2D1BitmapRenderTarget> compRt;
                        if (SUCCEEDED(rt->CreateCompatibleRenderTarget(
                                &dipSz, &pxSz, &premulPf, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &compRt)) &&
                            compRt) {
                            compRt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                            compRt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                            if (textRenderParams_) compRt->SetTextRenderingParams(textRenderParams_.Get());
                            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fgBr, shBr;
                            compRt->CreateSolidColorBrush(bakedFg, &fgBr);
                            compRt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &shBr);
                            if (fgBr &&
                                bakeLineIntoTarget(compRt.Get(), fgBr.Get(), shBr.Get(),
                                                   rl, wantTrans, padDip, pxW, pxH, exactDipW, exactDipH) &&
                                SUCCEEDED(compRt->GetBitmap(&cached.bitmap)) && cached.bitmap) {
                                cached.rt = rt;
                                cached.layoutVersion = rl.layoutVersion;
                                cached.dpiScale = sc;
                                cached.widthDip = exactDipW;
                                cached.heightDip = exactDipH;
                                cached.padDip = padDip;
                                cached.styleKey = styleKey;
                            }
                        }
                    }
                    if (cached.bitmap) {
                        cached.usedRenderGen = curBitmapGen;
                        outBmp = cached.bitmap.Get();
                        outW = cached.widthDip; outH = cached.heightDip; outPad = cached.padDip;
                        outSubRect = false;
                        return true;
                    }
                    return false;
                };

                ID2D1Bitmap* bmpA = nullptr;
                float wA = 0.0f, hA = 0.0f, padA = 0.0f;
                bool subA = false;
                if (pureTrans || pureCard) {
                    if (resolveModeBitmap(pureTrans, bmpA, wA, hA, padA, subA)) {
                        blitCachedBitmap(bmpA, wA, hA, padA, subA, fillAlpha);
                        drawnViaBitmap = true;
                    }
                } else {
                    ID2D1Bitmap* bmpT = nullptr;
                    float wT = 0.0f, hT = 0.0f, padT = 0.0f;
                    bool subT = false;
                    if (resolveModeBitmap(false, bmpA, wA, hA, padA, subA) &&
                        resolveModeBitmap(true, bmpT, wT, hT, padT, subT)) {
                        blitCachedBitmap(bmpA, wA, hA, padA, subA, cardSlotAlpha * bm);
                        blitCachedBitmap(bmpT, wT, hT, padT, subT, transMix);
                        drawnViaBitmap = true;
                    }
                }
            }

            if (!drawnViaBitmap) {
                if (transMix > 0.02f) {
                    if (transStyle_.drawShadow && (!fastResizing || heavyResizeSpike)) {
                        const float shA = (transStyle_.drawOutline && !heavyResizeSpike ? 0.68f : 0.88f) * transMix;
                        rt->DrawTextLayout(D2D1::Point2F(lx, ly + 1.85f), rl.layout.Get(),
                                           brushA(D2D1::ColorF(0.0f, 0.0f, 0.0f, shA)));
                        if (!transStyle_.drawOutline && transStyle_.lineStripAlpha <= 0.01f && !fastResizing) {
                            rt->DrawTextLayout(D2D1::Point2F(lx + 0.85f, ly + 1.15f), rl.layout.Get(),
                                               brushA(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.80f * transMix)));
                        }
                    }
                    if (transStyle_.drawOutline && !heavyResizeSpike) {
                        constexpr float kCard = 1.20f, kDiag = 0.90f;
                        ID2D1Brush* edgeCard = brushA(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.96f * transMix));
                        rt->DrawTextLayout(D2D1::Point2F(lx - kCard, ly), rl.layout.Get(), edgeCard);
                        rt->DrawTextLayout(D2D1::Point2F(lx + kCard, ly), rl.layout.Get(), edgeCard);
                        rt->DrawTextLayout(D2D1::Point2F(lx, ly - kCard), rl.layout.Get(), edgeCard);
                        rt->DrawTextLayout(D2D1::Point2F(lx, ly + kCard), rl.layout.Get(), edgeCard);
                        if (!fastResizing) {
                            ID2D1Brush* edgeDiag = brushA(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.86f * transMix));
                            rt->DrawTextLayout(D2D1::Point2F(lx - kDiag, ly - kDiag), rl.layout.Get(), edgeDiag);
                            rt->DrawTextLayout(D2D1::Point2F(lx + kDiag, ly - kDiag), rl.layout.Get(), edgeDiag);
                            rt->DrawTextLayout(D2D1::Point2F(lx - kDiag, ly + kDiag), rl.layout.Get(), edgeDiag);
                            rt->DrawTextLayout(D2D1::Point2F(lx + kDiag, ly + kDiag), rl.layout.Get(), edgeDiag);
                        }
                    }
                } else if (dark_ && bm > 0.05f) {
                    rt->DrawTextLayout(D2D1::Point2F(lx + 0.8f, ly + 1.0f), rl.layout.Get(),
                                       brushA(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.52f * bm * cardSlotAlpha)));
                }

                rt->DrawTextLayout(D2D1::Point2F(lx, ly), rl.layout.Get(),
                                   brushA(ui::withAlpha(lerpColorF(cardCol, transCol, transMix), fillAlpha)));
            }
            return true;
        };

        auto updateCaretAnchorFromLine = [&](int lineIdx, float lx, float ly, bool hasGlide, bool isTransCursor) {
            if (lineIdx < 0) return;
            const auto& rl = renderedLines_[static_cast<size_t>(lineIdx)];
            if (!rl.layout || !rl.text || rl.text->u16.empty()) return;
            UINT32 hitIdx = static_cast<UINT32>(rl.text->u16.size() - 1u);
            if (hitIdx > 0 && rl.text->u16[hitIdx] >= 0xDC00u && rl.text->u16[hitIdx] <= 0xDFFFu) --hitIdx;
            FLOAT hx = 0.0f, hy = 0.0f;
            DWRITE_HIT_TEST_METRICS hm{};
            if (SUCCEEDED(rl.layout->HitTestTextPosition(hitIdx, TRUE, &hx, &hy, &hm))) {
                const float cx = std::clamp(lx + hx + 2.2f, vp.left, vp.right - 3.6f);
                const float caretH = std::max(13.0f, hm.height * 0.76f);
                const float feedY = (ly - vp.top + effScrollY) + hy + std::max(1.0f, (hm.height - caretH) * 0.5f);
                state_.textAnim.setCursorTarget(isTransCursor, cx, feedY, caretH, /*snapImmediate=*/false, hasGlide);
            }
        };

        const D2D1_COLOR_F amberPulseCol = D2D1::ColorF(0.99f, 0.75f, 0.22f, 1.0f);
        const D2D1_COLOR_F srcBaseCol = lerpColorF(
            dark_ ? D2D1::ColorF(0.22f, 0.74f, 0.97f, 1.0f) : D2D1::ColorF(0.01f, 0.52f, 0.78f, 1.0f),
            D2D1::ColorF(0.28f, 0.82f, 1.0f, 1.0f), transMix);
        const D2D1_COLOR_F trBaseCol = lerpColorF(
            dark_ ? D2D1::ColorF(0.20f, 0.83f, 0.60f, 1.0f) : D2D1::ColorF(0.02f, 0.59f, 0.41f, 1.0f),
            D2D1::ColorF(0.24f, 0.90f, 0.66f, 1.0f), transMix);

        telemetry_.blocks.clear();
        telemetry_.blocks.reserve(visualBlocks_.size());
        telemetry_.effectiveScrollYDip = effScrollY;
        ++telemetry_.frameCount;

        bool matchedSrcAnchor = false;
        bool matchedTrAnchor = false;
        for (size_t bi = 0; bi < visualBlocks_.size(); ++bi) {
            const auto& blk = visualBlocks_[bi];
            const auto& srcCurSnap = state_.textAnim.sourceCursor();
            const auto& trCurSnap = state_.textAnim.translationCursor();
            const float focus = state_.textAnim.segmentFocusFactor(blk.segmentId, blk.isTail, chrome_.tallFeedMode);
            const float cardSlotAlpha = 0.72f + 0.28f * focus;
            const float fillAlpha = cardSlotAlpha + (1.0f - cardSlotAlpha) * transMix;
            const bool origIsPrimary = (blk.origLineIdx >= 0) &&
                renderedLines_[static_cast<size_t>(blk.origLineIdx)].singlePrimary;
            const bool origHasCaret = (blk.origLineIdx >= 0 && blk.segmentId == srcCurSnap.segId && srcCurSnap.alpha > 0.02f);
            const bool transUsesSrcCaret = (blk.origLineIdx < 0 && blk.transLineIdx >= 0 &&
                                            blk.segmentId == srcCurSnap.segId && srcCurSnap.alpha > 0.02f &&
                                            !(blk.segmentId == trCurSnap.segId && trCurSnap.alpha > 0.02f));
            const bool transHasCaret = (blk.transLineIdx >= 0 &&
                                        ((blk.segmentId == trCurSnap.segId && trCurSnap.alpha > 0.02f) || transUsesSrcCaret));

            FocalPointTelemetry::BlockPos bp{};
            bp.segmentId = blk.segmentId;
            bp.viewportTopDip = blk.topDip;
            bp.heightDip = blk.heightDip;

            float ox = 0.0f, oy = 0.0f, tx = 0.0f, ty = 0.0f;
            bool oGlide = false, tGlide = false;
            bp.hasOrig = drawLine(blk.origLineIdx, fillAlpha, origIsPrimary ? focus : 0.0f, origHasCaret, ox, oy, oGlide);
            bp.origX = ox;
            bp.origY = oy;
            bp.hasTrans = drawLine(blk.transLineIdx, fillAlpha, focus, transHasCaret, tx, ty, tGlide);
            bp.transX = tx;
            bp.transY = ty;
            telemetry_.blocks.push_back(bp);

            if (blk.origLineIdx >= 0 && blk.segmentId == srcCurSnap.segId) {
                updateCaretAnchorFromLine(blk.origLineIdx, ox, oy, oGlide, /*isTransCursor=*/false);
                matchedSrcAnchor = true;
            }
            if (blk.transLineIdx >= 0) {
                if (blk.segmentId == trCurSnap.segId) {
                    updateCaretAnchorFromLine(blk.transLineIdx, tx, ty, tGlide, /*isTransCursor=*/true);
                    matchedTrAnchor = true;
                } else if (transUsesSrcCaret) {
                    updateCaretAnchorFromLine(blk.transLineIdx, tx, ty, tGlide, /*isTransCursor=*/false);
                    matchedSrcAnchor = true;
                }
            }
        }

        auto drawFocusCursor = [&](const ui::CaptionTextAnimator::FocusCursorState& cur,
                                   bool hasAnchorLine,
                                   const D2D1_COLOR_F& baseCol,
                                   bool& outHas, float& outX, float& outY, float& outAlpha,
                                   float& outPulse, uint64_t& outSegId) {
            outAlpha = cur.alpha;
            outPulse = cur.correctPulse;
            outSegId = cur.segId;
            if (!hasAnchorLine || cur.alpha <= 0.02f || !cur.hasVisualPos) {
                outHas = false;
                return;
            }
            const float cAlpha = std::clamp(cur.alpha, 0.0f, 1.0f);
            const float pulse = std::clamp(cur.correctPulse, 0.0f, 1.0f);
            const D2D1_COLOR_F col = lerpColorF(baseCol, amberPulseCol, pulse * 0.85f);
            const float cx = std::clamp(cur.visualX, vp.left, vp.right - 3.6f);
            const float caretH = std::max(13.0f, cur.visualH);
            const float cyTop = vp.top + cur.visualFeedY - effScrollY;
            outHas = true;
            outX = cx;
            outY = cyTop;
            if (cyTop + caretH <= vp.top + 0.5f || cyTop >= clipBottom) return;
            if (transMix > 0.05f) {
                rt->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx - 1.1f, cyTop - 1.0f, cx + 3.5f, cyTop + caretH + 1.0f), 2.1f, 2.1f),
                    brushA(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.80f * transMix * cAlpha)));
            }
            const float haloPad = 1.5f + 0.9f * pulse;
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx - haloPad, cyTop - 1.2f, cx + 2.4f + haloPad, cyTop + caretH + 1.2f), 2.4f, 2.4f),
                brushA(ui::withAlpha(col, (0.24f + 0.16f * pulse) * cAlpha)));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx, cyTop, cx + 2.4f, cyTop + caretH), 1.2f, 1.2f),
                brushA(ui::withAlpha(col, 0.96f * cAlpha)));
        };

        const auto& srcCur = state_.textAnim.sourceCursor();
        const auto& trCur = state_.textAnim.translationCursor();
        drawFocusCursor(srcCur, matchedSrcAnchor, srcBaseCol,
                        telemetry_.hasSourceCaret, telemetry_.sourceCaretX, telemetry_.sourceCaretY,
                        telemetry_.sourceCaretAlpha, telemetry_.sourceCorrectPulse, telemetry_.sourceSegId);
        drawFocusCursor(trCur, matchedTrAnchor, trBaseCol,
                        telemetry_.hasTransCaret, telemetry_.transCaretX, telemetry_.transCaretY,
                        telemetry_.transCaretAlpha, telemetry_.transCorrectPulse, telemetry_.transSegId);

        if (lineBitmapCache_.size() > 48) {
            for (auto it = lineBitmapCache_.begin(); it != lineBitmapCache_.end(); ) {
                if (it->second.usedRenderGen != curBitmapGen) it = lineBitmapCache_.erase(it);
                else ++it;
            }
        }

        const float scrollRange = state_.scrollRangeDip();
        if (scrollRange > 1.0f && (state_.mouseInside || !state_.pinnedToLive || (chrome_.tallFeedMode && bm > 0.12f))) {
            const float trackTop = vp.top + 2.0f;
            const float trackH = std::max(18.0f, vp.height() - 4.0f);
            const float thumbH = std::max(18.0f, trackH * (vp.height() / std::max(vp.height(), state_.totalFeedHeightDip)));
            const float clampedSc = std::clamp(effScrollY, state_.minScrollY, state_.maxScrollY);
            const float thumbY = trackTop + ((clampedSc - state_.minScrollY) / scrollRange) * (trackH - thumbH);
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(wDip - 6.0f, thumbY, wDip - 3.0f, thumbY + thumbH), 1.5f, 1.5f),
                brushA(pal.scrollThumb));
        }
    }

    rt->PopAxisAlignedClip();

    // 4b. Graceful Inline Error Notice Banner (visible even alongside active transcript & in Transparent Mode)
    if (!chrome_.errorBannerDip.empty() && errorBannerContent_.visible) {
        const auto& er = chrome_.errorBannerDip;
        const D2D1_ROUNDED_RECT errRR = D2D1::RoundedRect(
            D2D1::RectF(er.left, er.top, er.right, er.bottom), ui::kRadiusControl, ui::kRadiusControl);
        const D2D1_COLOR_F eBg = lerpColorF(
            cardPal.warningSoft, D2D1::ColorF(0.07f, 0.09f, 0.13f, 0.90f), transMix);
        const D2D1_COLOR_F eBd = lerpColorF(
            cardPal.warningBorder, ui::withAlpha(darkPal.warning, 0.72f), transMix);
        const D2D1_COLOR_F eDot = lerpColorF(
            cardPal.warning, D2D1::ColorF(1.0f, 0.84f, 0.34f, 1.0f), transMix);
        const D2D1_COLOR_F eFg = lerpColorF(
            cardPal.textPrimary, D2D1::ColorF(0.99f, 0.96f, 0.90f, 0.98f), transMix);
        const D2D1_COLOR_F eSec = lerpColorF(
            cardPal.textSecondary, D2D1::ColorF(0.88f, 0.92f, 0.98f, 0.86f), transMix);
        const D2D1_COLOR_F eBtnBg = lerpColorF(
            ui::withAlpha(cardPal.controlBg, 0.92f), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f), transMix);
        const D2D1_COLOR_F eBtnHov = lerpColorF(
            cardPal.controlHover, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), transMix);
        const D2D1_COLOR_F eBtnBd = lerpColorF(
            cardPal.surfaceBorder, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f), transMix);
        const D2D1_COLOR_F eRetryHovBd = lerpColorF(
            cardPal.warningBorder, ui::withAlpha(darkPal.warning, 0.85f), transMix);
        const D2D1_COLOR_F eSwitchHovBd = lerpColorF(
            cardPal.accentBorder, D2D1::ColorF(0.49f, 0.84f, 1.0f, 0.78f), transMix);

        rt->FillRoundedRectangle(errRR, brushA(eBg));
        rt->DrawRoundedRectangle(errRR, brushA(eBd), 0.95f);

        const float textMidY = (chrome_.errorTextDip.top + chrome_.errorTextDip.bottom) * 0.5f;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(er.left + 10.5f, textMidY), 2.8f, 2.8f), brushA(eDot));

        ensureErrorTextLayout(chrome_.errorTextDip.width());
        const auto& errLay = errorTextLayout_.value();
        if (errLay.layout) {
            const auto& tr = chrome_.errorTextDip;
            const float ty = (tr.top - 0.5f) + ((tr.height() + 0.5f) - errLay.heightDip) * 0.5f;
            rt->PushAxisAlignedClip(D2D1::RectF(tr.left, tr.top, tr.right, tr.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
            rt->DrawTextLayout(D2D1::Point2F(tr.left, ty), errLay.layout.Get(), brushA(eFg));
            rt->PopAxisAlignedClip();
        }

        auto drawErrPill = [&](const RectF& r, ui::CaptionControlHit hitId, ToolbarLabelSlot slot,
                               const D2D1_COLOR_F& hovBd) {
            if (r.empty()) return;
            const bool hov = (hoveredControl_ == hitId);
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(r.left, r.top, r.right, r.bottom), ui::kRadiusSegThumb, ui::kRadiusSegThumb);
            rt->FillRoundedRectangle(rr, brushA(hov ? eBtnHov : eBtnBg));
            rt->DrawRoundedRectangle(rr, brushA(hov ? hovBd : eBtnBd), 0.85f);
            drawPillLabel(r, slot, eFg);
        };
        drawErrPill(chrome_.errorRetryBtnDip, ui::CaptionControlHit::ErrorRetry, kTbErrorRetry, eRetryHovBd);
        drawErrPill(chrome_.errorSwitchModelBtnDip, ui::CaptionControlHit::ErrorSwitchModel,
                    kTbErrorSwitchModel, eSwitchHovBd);

        if (!chrome_.errorDismissBtnDip.empty()) {
            const auto& dr = chrome_.errorDismissBtnDip;
            const bool dhov = (hoveredControl_ == ui::CaptionControlHit::ErrorDismiss);
            if (dhov) {
                rt->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(dr.left, dr.top, dr.right, dr.bottom),
                                      ui::kRadiusSegThumb, ui::kRadiusSegThumb),
                    brushA(eBtnHov));
            }
            ID2D1Brush* xBr = brushA(dhov ? eFg : eSec);
            const float cx = (dr.left + dr.right) * 0.5f, cy = (dr.top + dr.bottom) * 0.5f;
            rt->DrawLine(D2D1::Point2F(cx - 2.9f, cy - 2.9f), D2D1::Point2F(cx + 2.9f, cy + 2.9f), xBr, 1.2f);
            rt->DrawLine(D2D1::Point2F(cx + 2.9f, cy - 2.9f), D2D1::Point2F(cx - 2.9f, cy + 2.9f), xBr, 1.2f);
        }
    }

    // 5. [Jump Live] Pill when scrolled up into history
    if (!chrome_.jumpLivePillDip.empty() && !state_.locked) {
        const auto& jr = chrome_.jumpLivePillDip;
        const bool hov = (hoveredControl_ == ui::CaptionControlHit::JumpLivePill);
        const D2D1_ROUNDED_RECT jrr = D2D1::RoundedRect(D2D1::RectF(jr.left, jr.top, jr.right, jr.bottom), 11.0f, 11.0f);
        rt->FillRoundedRectangle(jrr, brushA(hov ? pal.accentHover : pal.accent));
        rt->DrawRoundedRectangle(jrr, brushA(pal.accentBorder), 0.9f);
        drawPillLabel(jr, kTbJumpLive, pal.onAccent);
    }

    rt->SetTransform(D2D1::Matrix3x2F::Identity());

    // 6. Crisp outer card border OR prismatic frosted-glass bevel rim
    if (bm > 0.01f) {
        rt->DrawRoundedRectangle(cardRR, brushA(borderCol), 1.0f);
        rt->DrawLine(D2D1::Point2F(ui::kRadiusCard, 1.0f),
                     D2D1::Point2F(wDip - ui::kRadiusCard, 1.0f),
                     brushA(ui::withAlpha(cardPal.topSpecular, 0.85f * bm)), 0.8f);
    }
    if (glassHover > 0.01f) {
        glassSurface_.drawFrostedGlassRim(rt, cardRR, wDip, hDip, glassHover, !fastResizing);
    }

    const BYTE alphaByte = static_cast<BYTE>(std::lround(255.0f * std::max(0.05f, std::min(1.0f, state_.fadeAlpha))));
    if (!surf_.endDrawToLayeredWindow(hwnd_, { winLeftPx_, winTopPx_ }, alphaByte)) {
        scratchBrushA_.Reset();
        scratchBrushB_.Reset();
        cachedBrushRt_ = nullptr;
        scratchMaskRt_.Reset();
        scratchMaskBr_.Reset();
        scratchMaskParentRt_ = nullptr;
        scratchMaskWPx_ = scratchMaskHPx_ = 0;
        scratchMaskScale_ = 0.0f;
        for (auto& slot : activeLineSurfs_) slot.reset();
        lineBitmapCache_.clear();
        glassSurface_.reset();
        if (!isRetry) {
            logWarn("CaptionWindow: D2DERR_RECREATE_TARGET — recreating surface");
            renderFrame(true);
        }
        return;
    }

    if (fastResizing) {
        const float ms = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - frameT0).count();
        lastResizeRenderCostMs_ = lastResizeRenderCostMs_ * 0.5f + ms * 0.5f;
    } else {
        lastResizeRenderCostMs_ = 0.0f;
    }
}

} // namespace hoverdict
