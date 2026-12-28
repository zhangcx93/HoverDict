#include "ui/win/caption_window.h"

#include "common/utf8.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

size_t countLeadingAsciiTrimBytes(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && static_cast<unsigned char>(s[i]) <= 0x20u) ++i;
    return i;
}

uint32_t utf8ByteToUtf16Index(const std::vector<size_t>& u16ToU8, size_t u8Byte) {
    if (u16ToU8.empty()) return 0;
    const auto it = std::lower_bound(u16ToU8.begin(), u16ToU8.end(), u8Byte);
    if (it == u16ToU8.end()) return static_cast<uint32_t>(u16ToU8.size() - 1u);
    return static_cast<uint32_t>(it - u16ToU8.begin());
}

template <typename SlotT>
void buildUnwrappedStaticLayout(IDWriteFactory* dw,
                                IDWriteTextFormat* tf,
                                const std::string& utf8,
                                float maxW,
                                int fontPt,
                                UiLang lang,
                                float& outWidthDip,
                                float minWidthFloor,
                                SlotT& outSlot) {
    outSlot.utf8 = utf8;
    outSlot.maxWidthDip = maxW;
    outSlot.fontPt = fontPt;
    outSlot.uiLang = lang;
    outSlot.layout.Reset();
    outSlot.widthDip = 0.0f;
    outSlot.heightDip = 0.0f;
    if (!dw || !tf || utf8.empty()) {
        outWidthDip = minWidthFloor;
        return;
    }
    const std::wstring w = utf8ToWide(utf8);
    if (w.empty()) {
        outWidthDip = minWidthFloor;
        return;
    }
    if (SUCCEEDED(dw->CreateTextLayout(w.c_str(), static_cast<UINT32>(w.size()),
                                       tf, std::max(32.0f, maxW), 48.0f, &outSlot.layout)) &&
        outSlot.layout) {
        outSlot.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(outSlot.layout->GetMetrics(&tm))) {
            outSlot.widthDip = std::ceil(tm.widthIncludingTrailingWhitespace);
            outSlot.heightDip = tm.height;
        }
    }
    outWidthDip = std::max(minWidthFloor, outSlot.widthDip);
}

} // namespace

void CaptionWindow::resetTextAndRenderCaches() {
    renderedLines_.clear();
    visualBlocks_.clear();
    lineLayoutCache_.clear();
    lineBitmapCache_.clear();
    for (auto& slot : toolbarLabelLayouts_) slot = CachedStaticTextLayout{};
    statusLayout_ = CachedStaticTextLayout{};
    errorTextLayout_ = CachedStaticTextLayout{};
    toolbarMeasureValid_ = false;
    scratchBrushA_.Reset();
    scratchBrushB_.Reset();
    cachedBrushRt_ = nullptr;
    scratchMaskRt_.Reset();
    scratchMaskBr_.Reset();
    scratchMaskParentRt_ = nullptr;
    scratchMaskWPx_ = scratchMaskHPx_ = 0;
    scratchMaskScale_ = 0.0f;
    for (auto& slot : activeLineSurfs_) slot.reset();
    glassSurface_.reset();
}

void CaptionWindow::clearDisplayedTranscriptState() {
    state_.displayedSnapshot.segments.clear();
    state_.liveSnapshot.segments.clear();
    state_.hasPendingFrozenSnapshot = false;
    state_.textAnim.clear();
    state_.pinnedToLive = true;
    state_.scrollY = state_.targetScrollY = state_.minScrollY = state_.maxScrollY = state_.totalFeedHeightDip = 0.0f;
    if (state_.displayedSnapshot.errorKind != CaptionErrorKind::Unconfigured) {
        state_.displayedSnapshot.errorMessage.clear();
        state_.displayedSnapshot.errorKind = CaptionErrorKind::None;
        state_.displayedSnapshot.isErrorStatus = false;
        state_.liveSnapshot.errorMessage.clear();
        state_.liveSnapshot.errorKind = CaptionErrorKind::None;
        state_.liveSnapshot.isErrorStatus = false;
    }
    renderedLines_.clear();
    visualBlocks_.clear();
    lineLayoutCache_.clear();
    lineBitmapCache_.clear();
    for (auto& slot : activeLineSurfs_) slot.reset();
    telemetry_ = FocalPointTelemetry{};
    cancelCaretFadeTimer();
}

void CaptionWindow::capturePendingTransferOrigins() {
    auto& transfers = state_.textAnim.activeTransfers();
    if (transfers.empty() || renderedLines_.empty()) return;
    for (auto& tr : transfers) {
        if (tr.originCaptured) continue;
        for (const auto& rl : renderedLines_) {
            if (rl.segmentId != tr.fromSegId || rl.isTranslation != tr.isTranslation) continue;
            if (!rl.layout || !rl.text || rl.text->u16.empty()) break;
            const size_t adjStart = (tr.fromSplitUtf8Byte > rl.leadingTrimBytes)
                ? (tr.fromSplitUtf8Byte - rl.leadingTrimBytes)
                : 0u;
            const uint32_t maxIdx = static_cast<uint32_t>(rl.text->u16.size() - 1u);
            const uint32_t startU16 = std::min(maxIdx, utf8ByteToUtf16Index(rl.text->u16ToU8, adjStart));
            FLOAT hx = 0.0f, hy = 0.0f;
            DWRITE_HIT_TEST_METRICS hm{};
            if (SUCCEEDED(rl.layout->HitTestTextPosition(startU16, FALSE, &hx, &hy, &hm))) {
                const uint32_t endU16 = std::min(
                    static_cast<uint32_t>(rl.text->u16.size()),
                    utf8ByteToUtf16Index(rl.text->u16ToU8, adjStart + tr.carriedUtf8Bytes));
                FLOAT ex = hx, ey = hy;
                DWRITE_HIT_TEST_METRICS ehm{};
                const bool hasEnd = (endU16 > startU16) &&
                    SUCCEEDED(rl.layout->HitTestTextPosition(endU16 - 1u, TRUE, &ex, &ey, &ehm));
                if (hasEnd && ey > hy + 4.0f) {
                    // Peeled clause already wrapped onto a lower visual line inside `fromSegId`:
                    // glide vertically from that lower line without yanking words back to the right margin.
                    tr.fromX = rl.rectDip.left;
                    tr.fromFeedY = rl.feedTopDip + ey;
                    tr.carriedWidthDip = std::max(16.0f, ex);
                } else {
                    tr.fromX = rl.rectDip.left + hx;
                    tr.fromFeedY = rl.feedTopDip + hy;
                    tr.carriedWidthDip = (hasEnd && ex > hx)
                        ? std::max(16.0f, ex - hx)
                        : std::max(16.0f, rl.contentWidthDip - hx);
                }
                tr.originCaptured = true;
            }
            break;
        }
    }
}

void CaptionWindow::syncCursorTargetsFromLayouts(bool snapImmediate) {
    if (visualBlocks_.empty()) return;
    const RectF& vp = chrome_.feedViewportDip;
    const float effScrollY = state_.effectiveScrollY(dpiScale_);
    const auto& srcCur = state_.textAnim.sourceCursor();
    const auto& trCur = state_.textAnim.translationCursor();

    auto updateFromLine = [&](int lineIdx, bool isTranslationCursor) {
        if (lineIdx < 0) return;
        const auto& rl = renderedLines_[static_cast<size_t>(lineIdx)];
        if (!rl.layout || !rl.text || rl.text->u16.empty()) return;
        float lx = rl.rectDip.left;
        float ly = vp.top + rl.feedTopDip - effScrollY;
        const auto* tr = state_.textAnim.findTransferForTarget(rl.segmentId, rl.isTranslation);
        const bool hasGlide = (tr != nullptr) &&
            tr->resolveGlideOrigin(rl.rectDip.left, ly, vp.right, effScrollY, vp.top, lx, ly);
        UINT32 hitIdx = static_cast<UINT32>(rl.text->u16.size() - 1u);
        if (hitIdx > 0 && rl.text->u16[hitIdx] >= 0xDC00u && rl.text->u16[hitIdx] <= 0xDFFFu) --hitIdx;
        FLOAT hx = 0.0f, hy = 0.0f;
        DWRITE_HIT_TEST_METRICS hm{};
        if (SUCCEEDED(rl.layout->HitTestTextPosition(hitIdx, TRUE, &hx, &hy, &hm))) {
            const float cx = std::clamp(lx + hx + 2.2f, vp.left, vp.right - 3.6f);
            const float caretH = std::max(13.0f, hm.height * 0.76f);
            const float feedY = (ly - vp.top + effScrollY) + hy + std::max(1.0f, (hm.height - caretH) * 0.5f);
            state_.textAnim.setCursorTarget(isTranslationCursor, cx, feedY, caretH, snapImmediate, hasGlide);
        }
    };

    for (const auto& blk : visualBlocks_) {
        if (blk.origLineIdx >= 0 && blk.segmentId == srcCur.segId) {
            updateFromLine(blk.origLineIdx, /*isTranslationCursor=*/false);
        }
        if (blk.transLineIdx >= 0) {
            if (blk.segmentId == trCur.segId) {
                updateFromLine(blk.transLineIdx, /*isTranslationCursor=*/true);
            } else if (blk.origLineIdx < 0 && blk.segmentId == srcCur.segId) {
                updateFromLine(blk.transLineIdx, /*isTranslationCursor=*/false);
            }
        }
    }
}

bool CaptionWindow::tryResolveWordAtScreenPoint(int screenX,
                                                int screenY,
                                                const DictContainsFn& dictContains,
                                                OcrHit& outHit,
                                                bool checkWindowOcclusion) const {
    outHit = OcrHit{};
    if (!visible_ || minimized_) return false;
    if ((layoutDirty_ || pendingResizeLayout_) && hwnd_) {
        auto* self = const_cast<CaptionWindow*>(this);
        self->layoutDirty_ = false;
        self->pendingResizeLayout_ = false;
        self->rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/false);
    }
    if (renderedLines_.empty()) return false;
    if (screenX < winLeftPx_ || screenX >= winLeftPx_ + winWPx_ ||
        screenY < winTopPx_  || screenY >= winTopPx_ + winHPx_) {
        return false;
    }
    if (checkWindowOcclusion && !shouldKeepTopmost() && hwnd_) {
        const POINT pt{ screenX, screenY };
        for (HWND above = GetWindow(hwnd_, GW_HWNDPREV); above != nullptr; above = GetWindow(above, GW_HWNDPREV)) {
            if (!IsWindowVisible(above) || IsIconic(above)) continue;
            RECT roughWr{};
            if (!GetWindowRect(above, &roughWr) || !PtInRect(&roughWr, pt)) continue;
            if (platform::win32::isHoverDictOverlayWindow(above) || platform::win32::isWindowCloaked(above)) continue;
            const LONG_PTR ex = GetWindowLongPtrW(above, GWL_EXSTYLE);
            if ((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED)) continue;
            RECT wr{};
            if (platform::win32::queryExtendedWindowRect(above, wr) && PtInRect(&wr, pt)) {
                return false;
            }
        }
    }

    const float sc = std::max(1.0f, dpiScale_);
    const float xDip = static_cast<float>(screenX - winLeftPx_) / sc;
    const float yDip = static_cast<float>(screenY - winTopPx_) / sc;

    if (!chrome_.feedViewportDip.contains(xDip, yDip)) return false;
    if (!chrome_.errorBannerDip.empty() && chrome_.errorBannerDip.contains(xDip, yDip)) return false;
    if (!chrome_.jumpLivePillDip.empty() && chrome_.jumpLivePillDip.contains(xDip, yDip)) return false;

    for (const auto& line : renderedLines_) {
        if (!line.layout || !line.text || line.text->utf8.empty() || line.text->u16.empty()) continue;
        if (xDip < line.rectDip.left - 3.0f || xDip > line.rectDip.right + 3.0f ||
            yDip < line.rectDip.top  - 2.5f || yDip > line.rectDip.bottom + 2.5f) {
            continue;
        }

        const float lx = xDip - line.rectDip.left;
        const float ly = yDip - line.rectDip.top;
        BOOL isTrailing = FALSE, isInside = FALSE;
        DWRITE_HIT_TEST_METRICS htm{};
        if (FAILED(line.layout->HitTestPoint(lx, ly, &isTrailing, &isInside, &htm))) continue;
        if (htm.textPosition >= line.text->u16.size()) continue;
        if (!isInside) {
            if (lx < htm.left - 3.0f || lx > htm.left + htm.width + 3.0f ||
                ly < htm.top  - 3.0f || ly > htm.top  + htm.height + 3.0f) {
                continue;
            }
        }

        const auto span = ui::extractCaptionWordAtUtf16(
            line.text->utf8, line.text->u16.data(), line.text->u16.size(), line.text->u16ToU8,
            htm.textPosition, dictContains);
        if (!span.found || span.utf16Length == 0) continue;

        UINT32 rangeCnt = 0;
        line.layout->HitTestTextRange(span.utf16Start, span.utf16Length, 0.0f, 0.0f, nullptr, 0, &rangeCnt);
        if (rangeCnt == 0) continue;
        std::vector<DWRITE_HIT_TEST_METRICS> boxes(rangeCnt);
        if (FAILED(line.layout->HitTestTextRange(
                span.utf16Start, span.utf16Length, 0.0f, 0.0f,
                boxes.data(), rangeCnt, &rangeCnt)) || rangeCnt == 0) {
            continue;
        }

        DWRITE_HIT_TEST_METRICS chosen = boxes[0];
        for (UINT32 bi = 0; bi < rangeCnt; ++bi) {
            const auto& b = boxes[bi];
            if (lx >= b.left - 3.0f && lx <= b.left + b.width + 3.0f &&
                ly >= b.top  - 3.0f && ly <= b.top  + b.height + 3.0f) {
                chosen = b;
                break;
            }
        }

        const RectI wordScreen{
            winLeftPx_ + static_cast<int>(std::floor((line.rectDip.left + chosen.left) * sc)),
            winTopPx_  + static_cast<int>(std::floor((line.rectDip.top  + chosen.top) * sc)),
            winLeftPx_ + static_cast<int>(std::ceil((line.rectDip.left + chosen.left + chosen.width) * sc)),
            winTopPx_  + static_cast<int>(std::ceil((line.rectDip.top  + chosen.top  + chosen.height) * sc))
        };
        const RectI paraScreen{
            winLeftPx_ + static_cast<int>(std::floor(line.rectDip.left * sc)),
            winTopPx_  + static_cast<int>(std::floor(line.rectDip.top * sc)),
            winLeftPx_ + static_cast<int>(std::ceil(line.rectDip.right * sc)),
            winTopPx_  + static_cast<int>(std::ceil(line.rectDip.bottom * sc))
        };
        if (wordScreen.empty()) continue;

        outHit = ui::buildCaptionDirectOcrHit(span, line.text->utf8, wordScreen, paraScreen);
        return outHit.found;
    }

    return false;
}

void CaptionWindow::rebuildCaptionTextFormats() {
    IDWriteFactory* dw = surf_.dwrite();
    if (!dw) return;
    const int pt = ui::clampCaptionFontSizePt(fontSizePt_);
    if (builtFontSizePt_ == pt && builtUiLang_ == uiLang_ && fmtTransLatin_ && fmtOrigLatin_) {
        return;
    }

    const auto fams = ui::resolveFontFamilies(dw, uiLang_);
    const float transSz = static_cast<float>(pt);
    const float origSz  = std::max(12.5f, std::round(transSz * 0.88f * 2.0f) * 0.5f);

    ui::createTextFormat(dw, fams.ui.c_str(), fams.uiLocale.c_str(),
                         DWRITE_FONT_WEIGHT_REGULAR, origSz, true, origSz * 1.38f, fmtOrigLatin_);
    ui::createTextFormat(dw, fams.cjk.c_str(), fams.cjkLocale.c_str(),
                         DWRITE_FONT_WEIGHT_REGULAR, origSz, true, origSz * 1.38f, fmtOrigCjk_);

    ui::createTextFormat(dw, fams.ui.c_str(), fams.uiLocale.c_str(),
                         DWRITE_FONT_WEIGHT_SEMI_BOLD, transSz, true, transSz * 1.38f, fmtTransLatin_);
    ui::createTextFormat(dw, fams.cjk.c_str(), fams.cjkLocale.c_str(),
                         DWRITE_FONT_WEIGHT_SEMI_BOLD, transSz, true, transSz * 1.38f, fmtTransCjk_);

    ui::createTextFormat(dw, fams.ui.c_str(), fams.uiLocale.c_str(),
                         DWRITE_FONT_WEIGHT_MEDIUM, 11.5f, false, 0.0f, fmtToolbar_);
    ui::createTextFormat(dw, fams.ui.c_str(), fams.uiLocale.c_str(),
                         DWRITE_FONT_WEIGHT_REGULAR, std::max(12.5f, origSz * 0.92f), true, 0.0f, fmtStatus_);

    for (auto* tf : { fmtOrigLatin_.Get(), fmtOrigCjk_.Get(), fmtTransLatin_.Get(), fmtTransCjk_.Get(), fmtStatus_.Get() }) {
        if (tf) tf->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    }

    builtFontSizePt_ = pt;
    builtUiLang_ = uiLang_;
}

void CaptionWindow::ensureStatusTextLayout(float maxWidthDip) {
    const std::string& st = state_.displayedSnapshot.statusText;
    if (st.empty()) {
        statusLayout_ = CachedStaticTextLayout{};
        return;
    }
    const float clampedW = std::max(80.0f, maxWidthDip);
    if (statusLayout_.layout &&
        statusLayout_.utf8 == st &&
        std::fabs(statusLayout_.maxWidthDip - clampedW) < 0.5f &&
        statusLayout_.fontPt == builtFontSizePt_ &&
        statusLayout_.uiLang == builtUiLang_) {
        return;
    }
    statusLayout_.utf8 = st;
    statusLayout_.maxWidthDip = clampedW;
    statusLayout_.fontPt = builtFontSizePt_;
    statusLayout_.uiLang = builtUiLang_;
    statusLayout_.layout.Reset();
    statusLayout_.widthDip = 0.0f;
    statusLayout_.heightDip = 0.0f;

    IDWriteFactory* dw = surf_.dwrite();
    if (!dw || !fmtStatus_) return;
    const std::wstring ws = utf8ToWide(st);
    if (ws.empty()) return;
    if (SUCCEEDED(dw->CreateTextLayout(ws.c_str(), static_cast<UINT32>(ws.size()),
                                       fmtStatus_.Get(), clampedW, 400.0f, &statusLayout_.layout)) &&
        statusLayout_.layout) {
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(statusLayout_.layout->GetMetrics(&tm))) {
            statusLayout_.widthDip = tm.widthIncludingTrailingWhitespace;
            statusLayout_.heightDip = tm.height;
        }
    }
}

void CaptionWindow::ensureErrorTextLayout(float maxWidthDip) {
    const std::string& txt = errorBannerContent_.text;
    if (!errorBannerContent_.visible || txt.empty()) {
        errorTextLayout_ = CachedStaticTextLayout{};
        return;
    }
    const float clampedW = std::max(24.0f, maxWidthDip);
    if (errorTextLayout_.layout &&
        errorTextLayout_.utf8 == txt &&
        std::fabs(errorTextLayout_.maxWidthDip - clampedW) < 0.5f &&
        errorTextLayout_.fontPt == builtFontSizePt_ &&
        errorTextLayout_.uiLang == builtUiLang_) {
        return;
    }
    errorTextLayout_.utf8 = txt;
    errorTextLayout_.maxWidthDip = clampedW;
    errorTextLayout_.fontPt = builtFontSizePt_;
    errorTextLayout_.uiLang = builtUiLang_;
    errorTextLayout_.layout.Reset();
    errorTextLayout_.widthDip = 0.0f;
    errorTextLayout_.heightDip = 0.0f;

    IDWriteFactory* dw = surf_.dwrite();
    if (!dw || !fmtToolbar_) return;
    const std::wstring ws = utf8ToWide(txt);
    if (ws.empty()) return;
    if (SUCCEEDED(dw->CreateTextLayout(ws.c_str(), static_cast<UINT32>(ws.size()),
                                       fmtToolbar_.Get(), clampedW, 24.0f, &errorTextLayout_.layout)) &&
        errorTextLayout_.layout) {
        errorTextLayout_.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        ui::applyEllipsisTrimming(dw, fmtToolbar_.Get(), errorTextLayout_.layout.Get());
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(errorTextLayout_.layout->GetMetrics(&tm))) {
            errorTextLayout_.widthDip = tm.widthIncludingTrailingWhitespace;
            errorTextLayout_.heightDip = tm.height;
        }
    }
}

void CaptionWindow::rebuildChromeAndTextLayouts(bool viewportOnly, bool snapScrollImmediate) {
    IDWriteFactory* dw = surf_.dwrite();
    if (!dw) return;
    rebuildCaptionTextFormats();

    const float sc = std::max(1.0f, dpiScale_);
    const float wDip = std::max(ui::kCaptionMinWidthDip, static_cast<float>(winWPx_) / sc);
    const float hDip = std::max(ui::kCaptionMinHeightDip, static_cast<float>(winHPx_) / sc);

    // Pre-build & cache unwrapped toolbar IDWriteTextLayouts once per (uiLang_, builtFontSizePt_)
    // so both layout measurement and 60-240Hz `renderFrame()` perform zero `DrawText`/`utf8ToWide`.
    if (!toolbarMeasureValid_ || measuredToolbarLang_ != uiLang_ || measuredToolbarFontPt_ != builtFontSizePt_) {
        labels_ = ui::buildCaptionToolbarLabels(uiLang_, state_.displayedSnapshot.paused, state_.displayedSnapshot.source);
        toolbarMeasure_ = ui::estimateCaptionToolbarMeasure(labels_);
        if (fmtToolbar_) {
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.pausedBadge, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.pausedTextW, 32.0f, toolbarLabelLayouts_[kTbPaused]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.sourceSystem, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.sourceSystemW, 30.0f, toolbarLabelLayouts_[kTbSourceSystem]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.sourceMic, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.sourceMicW, 22.0f, toolbarLabelLayouts_[kTbSourceMic]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.modeOrig, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.modeOrigW, 36.0f, toolbarLabelLayouts_[kTbModeOrig]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.modeTrans, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.modeTransW, 34.0f, toolbarLabelLayouts_[kTbModeTrans]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.modeBilingual, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.modeBilingualW, 40.0f, toolbarLabelLayouts_[kTbModeBilingual]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.unlockTip, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.unlockTextW, 36.0f, toolbarLabelLayouts_[kTbUnlockTip]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.jumpLive, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.jumpLiveTextW, 36.0f, toolbarLabelLayouts_[kTbJumpLive]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.errorRetry, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.errorRetryW, 28.0f, toolbarLabelLayouts_[kTbErrorRetry]);
            buildUnwrappedStaticLayout(dw, fmtToolbar_.Get(), labels_.errorSwitchModel, 320.0f, builtFontSizePt_, uiLang_,
                                       toolbarMeasure_.errorSwitchModelW, 48.0f, toolbarLabelLayouts_[kTbErrorSwitchModel]);
        }
        measuredToolbarLang_ = uiLang_;
        measuredToolbarFontPt_ = builtFontSizePt_;
        toolbarMeasureValid_ = true;
    }

    std::vector<ui::CaptionFeedBlockMetric> prevMetrics;
    prevMetrics.reserve(visualBlocks_.size());
    for (const auto& blk : visualBlocks_) {
        prevMetrics.push_back({ blk.segmentId, blk.feedTopDip, blk.heightDip });
    }
    const ui::CaptionScrollAnchor scrollAnchor = state_.captureScrollAnchor(prevMetrics);

    errorBannerContent_ = ui::buildCaptionErrorBannerContent(uiLang_, state_.displayedSnapshot);
    const bool showJumpPill = !state_.pinnedToLive && state_.scrollRangeDip() > 4.0f;
    chrome_ = ui::computeCaptionChromeLayout(wDip, hDip, fontSizePt_, state_.locked, showJumpPill, toolbarMeasure_,
                                             errorBannerContent_.visible, errorBannerContent_.showRetry,
                                             errorBannerContent_.showSwitchModel, state_.transparentMode);
    if (!errorBannerContent_.visible &&
        (hoveredControl_ == ui::CaptionControlHit::ErrorRetry ||
         hoveredControl_ == ui::CaptionControlHit::ErrorSwitchModel ||
         hoveredControl_ == ui::CaptionControlHit::ErrorDismiss)) {
        hoveredControl_ = ui::CaptionControlHit::None;
    }
    if (errorBannerContent_.visible) ensureErrorTextLayout(chrome_.errorTextDip.width());

    renderedLines_.clear();
    visualBlocks_.clear();

    const auto& segs = state_.displayedSnapshot.segments;
    if (segs.empty()) {
        state_.reconcileFeedScroll({}, 0.0f, chrome_.feedViewportDip.height(), scrollAnchor, true);
        return;
    }

    const CaptionDisplayMode mode = state_.displayedSnapshot.displayMode;
    const float textMaxW = std::max(120.0f, chrome_.feedViewportDip.width() - 4.0f);
    const float bodyH = std::max(32.0f, chrome_.feedViewportDip.height());
    const uint64_t curGen = ++layoutBuildGen_;

    auto buildLineLayout = [&](uint64_t segId,
                               const std::string& trimmedText,
                               size_t leadingTrimBytes,
                               bool isTrans,
                               bool singlePrimary,
                               bool cjkDominant) -> int {
        if (trimmedText.empty()) return -1;

        const uint64_t cacheKey = (segId << 1u) | (isTrans ? 1u : 0u);
        auto it = lineLayoutCache_.find(cacheKey);
        if (it != lineLayoutCache_.end() &&
            it->second.layout &&
            it->second.text &&
            it->second.text->utf8 == trimmedText &&
            std::fabs(it->second.maxW - textMaxW) < 0.25f &&
            it->second.fontPt == builtFontSizePt_ &&
            it->second.uiLang == builtUiLang_ &&
            it->second.singlePrimary == singlePrimary &&
            it->second.cjkDominant == cjkDominant) {
            it->second.usedGen = curGen;
            RenderedLineHit item;
            item.segmentId = segId;
            item.layoutVersion = it->second.layoutVersion;
            item.isTranslation = isTrans;
            item.singlePrimary = singlePrimary;
            item.leadingTrimBytes = leadingTrimBytes;
            item.text = it->second.text;
            item.layout = it->second.layout;
            item.contentWidthDip = it->second.contentWidthDip;
            item.rectDip = { chrome_.bodyViewportDip.left, 0.0f, chrome_.bodyViewportDip.left + textMaxW, it->second.heightDip };
            const int idx = static_cast<int>(renderedLines_.size());
            renderedLines_.push_back(std::move(item));
            return idx;
        }

        auto blob = std::make_shared<LineTextBlob>();
        blob->utf8 = trimmedText;
        blob->u16 = ui::utf8ToUtf16WithOffsets(blob->utf8, &blob->u16ToU8);
        if (blob->u16.empty()) return -1;

        CachedLineLayout fresh;
        fresh.maxW = textMaxW;
        fresh.fontPt = builtFontSizePt_;
        fresh.uiLang = builtUiLang_;
        fresh.singlePrimary = singlePrimary;
        fresh.cjkDominant = cjkDominant;
        fresh.layoutVersion = ++nextLayoutVersion_;
        fresh.usedGen = curGen;
        fresh.text = blob;

        IDWriteTextFormat* tf = (isTrans || singlePrimary)
            ? (cjkDominant ? fmtTransCjk_.Get() : fmtTransLatin_.Get())
            : (cjkDominant ? fmtOrigCjk_.Get() : fmtOrigLatin_.Get());
        if (!tf) return -1;

        const wchar_t* wptr = reinterpret_cast<const wchar_t*>(blob->u16.data());
        if (FAILED(dw->CreateTextLayout(
                wptr, static_cast<UINT32>(blob->u16.size()),
                tf, textMaxW, 800.0f, &fresh.layout)) || !fresh.layout) {
            return -1;
        }

        DWRITE_TEXT_METRICS tm{};
        fresh.layout->GetMetrics(&tm);
        fresh.heightDip = std::max(14.0f, tm.height);
        fresh.contentWidthDip = std::min(textMaxW, std::max(16.0f, std::max(tm.width, tm.left + tm.width)));

        RenderedLineHit item;
        item.segmentId = segId;
        item.layoutVersion = fresh.layoutVersion;
        item.isTranslation = isTrans;
        item.singlePrimary = singlePrimary;
        item.leadingTrimBytes = leadingTrimBytes;
        item.text = fresh.text;
        item.layout = fresh.layout;
        item.contentWidthDip = fresh.contentWidthDip;
        item.rectDip = { chrome_.bodyViewportDip.left, 0.0f, chrome_.bodyViewportDip.left + textMaxW, fresh.heightDip };

        lineLayoutCache_[cacheKey] = std::move(fresh);
        const int idx = static_cast<int>(renderedLines_.size());
        renderedLines_.push_back(std::move(item));
        return idx;
    };

    const size_t startIdx = (segs.size() > ui::kCaptionMaxFeedSegments)
        ? (segs.size() - ui::kCaptionMaxFeedSegments)
        : 0;

    auto makeBlockForSeg = [&](size_t i, SegmentVisualBlock& outBlk) -> bool {
        const CaptionSegment& seg = segs[i];
        const bool isTail = (i + 1 == segs.size());
        const std::string& effOrigSrc  = state_.textAnim.displayedOriginal(seg);
        const std::string& effTransSrc = state_.textAnim.displayedTranslation(seg);
        const auto resolved = ui::resolveCaptionSegmentDisplayLines(mode, seg, effOrigSrc, effTransSrc);

        outBlk = SegmentVisualBlock{};
        outBlk.segmentId = seg.id;
        outBlk.isTail = isTail;
        float h = 0.0f;
        if (!resolved.originalText.empty()) {
            const std::string& fullOrig = !seg.original.empty() ? seg.original : resolved.originalText;
            outBlk.origLineIdx = buildLineLayout(
                seg.id, resolved.originalText, countLeadingAsciiTrimBytes(effOrigSrc),
                false, resolved.origIsPrimary, isCjkDominantUtf8(fullOrig));
            if (outBlk.origLineIdx >= 0) h += renderedLines_[static_cast<size_t>(outBlk.origLineIdx)].rectDip.height();
        }
        if (!resolved.translationText.empty()) {
            if (outBlk.origLineIdx >= 0) h += ui::kCaptionSegmentLineGapDip;
            const std::string& fullTrans = !seg.translation.empty()
                ? seg.translation
                : ((seg.sameLanguage && !seg.original.empty()) ? seg.original : resolved.translationText);
            outBlk.transLineIdx = buildLineLayout(
                seg.id, resolved.translationText, countLeadingAsciiTrimBytes(effTransSrc),
                true, true, isCjkDominantUtf8(fullTrans));
            if (outBlk.transLineIdx >= 0) h += renderedLines_[static_cast<size_t>(outBlk.transLineIdx)].rectDip.height();
        }
        if (outBlk.origLineIdx < 0 && outBlk.transLineIdx < 0) return false;
        outBlk.heightDip = h;
        return true;
    };

    float y = ui::kCaptionFeedTopPadDip;
    size_t loBuilt = startIdx;
    size_t hiBuilt = segs.size();
    if (viewportOnly && state_.pinnedToLive && segs.size() > startIdx + 10) {
        std::vector<SegmentVisualBlock> revBlocks;
        float accumH = 0.0f;
        const float needH = bodyH + 72.0f;
        loBuilt = segs.size();
        for (size_t i = segs.size(); i > startIdx; --i) {
            loBuilt = i - 1;
            SegmentVisualBlock blk;
            if (!makeBlockForSeg(i - 1, blk)) continue;
            accumH += blk.heightDip + ui::kCaptionSegmentBlockGapDip;
            revBlocks.push_back(blk);
            if (accumH >= needH) break;
        }
        visualBlocks_.reserve(revBlocks.size());
        for (auto it = revBlocks.rbegin(); it != revBlocks.rend(); ++it) {
            it->feedTopDip = y;
            it->topDip = y;
            visualBlocks_.push_back(*it);
            y += it->heightDip + ui::kCaptionSegmentBlockGapDip;
        }
    } else {
        size_t lo = startIdx;
        size_t hi = segs.size();
        if (viewportOnly && !state_.pinnedToLive && scrollAnchor.primarySegId != 0 && segs.size() > startIdx + 18) {
            for (size_t i = startIdx; i < segs.size(); ++i) {
                if (segs[i].id == scrollAnchor.primarySegId) {
                    lo = (i > startIdx + 4) ? (i - 4) : startIdx;
                    hi = std::min(segs.size(), i + 14);
                    if (hi - lo < 18) lo = (hi > startIdx + 18) ? (hi - 18) : startIdx;
                    break;
                }
            }
        }
        loBuilt = lo;
        hiBuilt = hi;
        for (size_t i = lo; i < hi; ++i) {
            SegmentVisualBlock blk;
            if (!makeBlockForSeg(i, blk)) continue;
            blk.feedTopDip = y;
            blk.topDip = y;
            visualBlocks_.push_back(blk);
            y += blk.heightDip + ui::kCaptionSegmentBlockGapDip;
        }
    }

    float totalFeedH = (y > ui::kCaptionFeedTopPadDip) ? (y - 3.0f) : 0.0f;
    const size_t totalWindowSegs = segs.size() - startIdx;
    const size_t coveredSegs = (hiBuilt > loBuilt) ? (hiBuilt - loBuilt) : 0;
    if (viewportOnly && !visualBlocks_.empty() && coveredSegs > 0 && coveredSegs < totalWindowSegs) {
        const float slicePitch = (y - ui::kCaptionFeedTopPadDip) / static_cast<float>(coveredSegs);
        const float prevAvgPitch = (state_.totalFeedHeightDip > bodyH)
            ? (state_.totalFeedHeightDip / static_cast<float>(totalWindowSegs))
            : slicePitch;
        const float estPitch = std::max(slicePitch, prevAvgPitch);
        const float leadOffset = static_cast<float>(loBuilt - startIdx) * estPitch;
        const float tailExtra = static_cast<float>(segs.size() - hiBuilt) * estPitch;
        if (leadOffset > 0.0f) {
            for (auto& blk : visualBlocks_) {
                blk.feedTopDip += leadOffset;
                blk.topDip += leadOffset;
            }
        }
        totalFeedH = std::max(totalFeedH + leadOffset + tailExtra, state_.totalFeedHeightDip);
    }
    if (!viewportOnly && lineLayoutCache_.size() > renderedLines_.size() + 32) {
        for (auto it = lineLayoutCache_.begin(); it != lineLayoutCache_.end(); ) {
            if (it->second.usedGen != curGen) it = lineLayoutCache_.erase(it);
            else ++it;
        }
    }

    std::vector<ui::CaptionFeedBlockMetric> newMetrics;
    newMetrics.reserve(visualBlocks_.size());
    for (const auto& blk : visualBlocks_) {
        newMetrics.push_back({ blk.segmentId, blk.feedTopDip, blk.heightDip });
    }
    state_.reconcileFeedScroll(newMetrics, totalFeedH, bodyH, scrollAnchor, snapScrollImmediate);

    const float baseY = chrome_.feedViewportDip.top - state_.effectiveScrollY(dpiScale_);
    for (auto& blk : visualBlocks_) {
        float feedCy = blk.feedTopDip;
        if (blk.origLineIdx >= 0) {
            auto& rl = renderedLines_[static_cast<size_t>(blk.origLineIdx)];
            const float h = rl.rectDip.height();
            rl.feedTopDip = feedCy;
            rl.rectDip.top = baseY + feedCy;
            rl.rectDip.bottom = rl.rectDip.top + h;
            feedCy += h;
        }
        if (blk.transLineIdx >= 0) {
            if (blk.origLineIdx >= 0) feedCy += ui::kCaptionSegmentLineGapDip;
            auto& rl = renderedLines_[static_cast<size_t>(blk.transLineIdx)];
            const float h = rl.rectDip.height();
            rl.feedTopDip = feedCy;
            rl.rectDip.top = baseY + feedCy;
            rl.rectDip.bottom = rl.rectDip.top + h;
        }
        blk.topDip = baseY + blk.feedTopDip;
    }

    const bool nowJump = !state_.pinnedToLive && state_.scrollRangeDip() > 4.0f;
    if (nowJump != showJumpPill) {
        chrome_ = ui::computeCaptionChromeLayout(wDip, hDip, fontSizePt_, state_.locked, nowJump, toolbarMeasure_,
                                                 errorBannerContent_.visible, errorBannerContent_.showRetry,
                                                 errorBannerContent_.showSwitchModel, state_.transparentMode);
    }
    syncCursorTargetsFromLayouts(snapScrollImmediate);
}

void CaptionWindow::queryMonitorBounds(HMONITOR hMon, RectI& outWork, RectI& outMon, float& outScale) {
    if (!hMon) hMon = ui::monitorForCursor(true);
    MONITORINFO mi{ sizeof(mi) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        outWork = { mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
        outMon  = { mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
    } else {
        const int sw = GetSystemMetrics(SM_CXSCREEN);
        const int sh = GetSystemMetrics(SM_CYSCREEN);
        outWork = outMon = { 0, 0, std::max(800, sw), std::max(600, sh) };
    }
    outScale = ui::dpiToScale(platform::win32::queryMonitorDpi(hMon));
}

void CaptionWindow::setAlwaysOnTop(bool alwaysOnTop) {
    if (!state_.setAlwaysOnTop(alwaysOnTop)) return;
    syncTopmostPolicy();
    if (visible_ && !minimized_) requestVsyncRepaint();
}

void CaptionWindow::applyConfig(const AppConfig& cfg) {
    const bool newDark = ui::resolveDarkTheme(cfg.theme);
    const UiLang newLang = resolveUiLanguage(cfg.uiLanguage);
    const int newFontPt = ui::clampCaptionFontSizePt(cfg.captionFontSize);
    const ui::CaptionTransStyle newTransStyle =
        ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
    if (!cfg.captionTransparent && state_.locked) setClickThroughLocked(false);
    const bool transChanged = state_.setTransparent(cfg.captionTransparent);
    const bool topChanged = state_.setAlwaysOnTop(cfg.captionAlwaysOnTop);
    const bool styleChanged =
        (newDark != dark_) ||
        (newTransStyle.textColor.r != transStyle_.textColor.r ||
         newTransStyle.textColor.g != transStyle_.textColor.g ||
         newTransStyle.textColor.b != transStyle_.textColor.b ||
         newTransStyle.drawOutline != transStyle_.drawOutline ||
         newTransStyle.drawShadow != transStyle_.drawShadow ||
         newTransStyle.lineStripAlpha != transStyle_.lineStripAlpha);
    const bool layoutChanged = (newLang != uiLang_ || newFontPt != fontSizePt_);

    dark_ = newDark;
    uiLang_ = newLang;
    fontSizePt_ = newFontPt;
    transStyle_ = newTransStyle;
    if (transChanged || topChanged) {
        syncTopmostPolicy();
    }
    if (transChanged) {
        syncMeterWakeTimer();
    }

    if (layoutChanged) {
        updateWindowTitle();
        lineLayoutCache_.clear();
        lineBitmapCache_.clear();
        for (auto& slot : activeLineSurfs_) slot.reset();
        statusLayout_ = CachedStaticTextLayout{};
        errorTextLayout_ = CachedStaticTextLayout{};
        toolbarMeasureValid_ = false;
        rebuildCaptionTextFormats();
        if (visible_) {
            layoutDirty_ = true;
            if (!minimized_) {
                startAnimTimer();
                requestVsyncRepaint();
            }
        }
    } else if (visible_ && (transChanged || topChanged || styleChanged)) {
        if (transChanged) layoutDirty_ = true;
        if (styleChanged) {
            lineBitmapCache_.clear();
            for (auto& slot : activeLineSurfs_) slot.reset();
        }
        if (!minimized_) {
            if (transChanged) startAnimTimer();
            requestVsyncRepaint();
        }
    }
}

void CaptionWindow::handleDisplayOrDpiChange() {
    applyDisplayOrDpiChange(0, nullptr);
}

void CaptionWindow::applyDisplayOrDpiChange(UINT explicitDpi, const RECT* suggestedRect) {
    if (!hwnd_) return;
    const float prevScale = std::max(1.0f, dpiScale_);
    const int prevLeft = winLeftPx_, prevTop = winTopPx_;
    const int prevW = std::max(1, winWPx_), prevH = std::max(1, winHPx_);
    const int curWDip = static_cast<int>(std::lround(static_cast<float>(prevW) / prevScale));
    const int curHDip = static_cast<int>(std::lround(static_cast<float>(prevH) / prevScale));

    POINT probePt = (activeDrag_ != DragKind::None)
        ? dragLastScreenPt_
        : POINT{ prevLeft + prevW / 2, prevTop + prevH / 2 };
    if (activeDrag_ != DragKind::None && dragUseHardwareCursor_) {
        GetCursorPos(&probePt);
        dragLastScreenPt_ = probePt;
    }

    HMONITOR hMon = MonitorFromPoint(probePt, MONITOR_DEFAULTTONEAREST);
    RectI workR{}, monR{};
    float queriedScale = prevScale;
    queryMonitorBounds(hMon, workR, monR, queriedScale);
    dpiScale_ = (explicitDpi >= 72u) ? ui::dpiToScale(explicitDpi) : queriedScale;

    if (activeDrag_ != DragKind::None) {
        // Re-anchor active drag cleanly around the cursor so crossing a 100% <-> 200% DPI monitor
        // boundary preserves exact DIP window size with zero jump, freeze, or config corruption.
        const float rx = std::clamp(static_cast<float>(probePt.x - prevLeft) / static_cast<float>(prevW), 0.0f, 1.0f);
        const float ry = std::clamp(static_cast<float>(probePt.y - prevTop)  / static_cast<float>(prevH), 0.0f, 1.0f);
        winWPx_ = std::max(1, static_cast<int>(std::lround(static_cast<float>(curWDip) * dpiScale_)));
        winHPx_ = std::max(1, static_cast<int>(std::lround(static_cast<float>(curHDip) * dpiScale_)));
        winLeftPx_ = probePt.x - static_cast<int>(std::lround(rx * static_cast<float>(winWPx_)));
        winTopPx_  = probePt.y - static_cast<int>(std::lround(ry * static_cast<float>(winHPx_)));
        dragStartScreenPt_ = probePt;
        dragStartWinRect_ = windowScreenRect();
    } else {
        const int targetX = (suggestedRect && suggestedRect->right > suggestedRect->left) ? suggestedRect->left : winLeftPx_;
        const int targetY = (suggestedRect && suggestedRect->bottom > suggestedRect->top) ? suggestedRect->top : winTopPx_;
        const RectI clamped = ui::computeCaptionWindowPlacement(
            targetX, targetY, curWDip, curHDip, dpiScale_, workR, monR);
        winLeftPx_ = clamped.left;
        winTopPx_  = clamped.top;
        winWPx_    = clamped.width();
        winHPx_    = clamped.height();
    }

    if (visible_ && !minimized_) {
        SetWindowPos(hwnd_, nullptr, winLeftPx_, winTopPx_, winWPx_, winHPx_,
                     SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING);
        if (vsyncReady_) {
            vsyncPacer_.updateTargetMonitorAt({ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 });
        }
        rebuildChromeAndTextLayouts(/*viewportOnly=*/isActivelyResizing(),
                                    /*snapScrollImmediate=*/state_.pinnedToLive);
        renderFrame();
    } else if (visible_) {
        layoutDirty_ = true;
    }
}

bool CaptionWindow::saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb) const {
    return ui::savePremulDibSnapshotPng(surf_.backBuffer(), path, backdropRgb);
}

} // namespace hoverdict
