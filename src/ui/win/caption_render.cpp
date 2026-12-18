#include "ui/win/caption_window.h"

#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

D2D1_COLOR_F lerpColorF(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t) {
    const float u = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(a.r + (b.r - a.r) * u, a.g + (b.g - a.g) * u, a.b + (b.b - a.b) * u, a.a + (b.a - a.a) * u);
}

} // namespace

void CaptionWindow::syncStreamTargetFromSnapshot(bool snapImmediate) {
    textAnim_.syncFromSegments(displayedSnapshot_.segments, snapImmediate);
    if (!snapImmediate) {
        capturePendingTransferOrigins();
    }
}

void CaptionWindow::capturePendingTransferOrigins() {
    auto& transfers = textAnim_.activeTransfers();
    if (transfers.empty() || renderedLines_.empty()) return;
    for (auto& tr : transfers) {
        if (tr.originCaptured) continue;
        for (const auto& rl : renderedLines_) {
            if (rl.segmentId != tr.fromSegId || rl.isTranslation || !rl.layout || rl.u16.empty()) continue;
            UINT32 splitU16 = 0;
            for (size_t k = 0; k < rl.u16.size() && k < rl.u16ToU8.size(); ++k) {
                splitU16 = static_cast<UINT32>(k);
                if (rl.u16ToU8[k] >= tr.fromSplitUtf8Byte) break;
            }
            FLOAT hx = 0.0f, hy = 0.0f;
            DWRITE_HIT_TEST_METRICS hm{};
            if (SUCCEEDED(rl.layout->HitTestTextPosition(splitU16, FALSE, &hx, &hy, &hm))) {
                tr.fromX = rl.rectDip.left + hx;
                tr.fromViewportY = rl.rectDip.top + hy;
                tr.originCaptured = true;
            }
            break;
        }
    }
}

bool CaptionWindow::isActivelyRevealingStream() const {
    const bool liveUnpaused = displayedSnapshot_.active && !displayedSnapshot_.paused;
    return textAnim_.hasActiveMotion(liveUnpaused);
}

bool CaptionWindow::advanceStreamReveal(float dt) {
    const bool liveUnpaused = displayedSnapshot_.active && !displayedSnapshot_.paused;
    return textAnim_.tick(dt, liveUnpaused);
}

bool CaptionWindow::tryResolveWordAtScreenPoint(int screenX,
                                                int screenY,
                                                const DictContainsFn& dictContains,
                                                OcrHit& outHit) const {
    outHit = OcrHit{};
    if (!visible_ || renderedLines_.empty()) return false;
    if (screenX < winLeftPx_ || screenX >= winLeftPx_ + winWPx_ ||
        screenY < winTopPx_  || screenY >= winTopPx_ + winHPx_) {
        return false;
    }

    const float sc = std::max(1.0f, dpiScale_);
    const float xDip = static_cast<float>(screenX - winLeftPx_) / sc;
    const float yDip = static_cast<float>(screenY - winTopPx_) / sc;

    if (!chrome_.bodyViewportDip.contains(xDip, yDip)) return false;
    if (!chrome_.jumpLivePillDip.empty() && chrome_.jumpLivePillDip.contains(xDip, yDip)) return false;

    for (const auto& line : renderedLines_) {
        if (!line.layout || line.utf8.empty() || line.u16.empty()) continue;
        if (xDip < line.rectDip.left - 3.0f || xDip > line.rectDip.right + 3.0f ||
            yDip < line.rectDip.top  - 2.5f || yDip > line.rectDip.bottom + 2.5f) {
            continue;
        }

        const float lx = xDip - line.rectDip.left;
        const float ly = yDip - line.rectDip.top;
        BOOL isTrailing = FALSE, isInside = FALSE;
        DWRITE_HIT_TEST_METRICS htm{};
        if (FAILED(line.layout->HitTestPoint(lx, ly, &isTrailing, &isInside, &htm))) continue;
        if (htm.textPosition >= line.u16.size()) continue;
        if (!isInside) {
            if (lx < htm.left - 3.0f || lx > htm.left + htm.width + 3.0f ||
                ly < htm.top  - 3.0f || ly > htm.top  + htm.height + 3.0f) {
                continue;
            }
        }

        const auto span = ui::extractCaptionWordAtUtf16(
            line.utf8, line.u16.data(), line.u16.size(), line.u16ToU8,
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

        outHit = ui::buildCaptionDirectOcrHit(span, line.utf8, wordScreen, paraScreen);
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
                         DWRITE_FONT_WEIGHT_REGULAR, origSz, true, origSz * 1.36f, fmtOrigLatin_);
    ui::createTextFormat(dw, fams.cjk.c_str(), fams.cjkLocale.c_str(),
                         DWRITE_FONT_WEIGHT_REGULAR, origSz, true, origSz * 1.40f, fmtOrigCjk_);

    ui::createTextFormat(dw, fams.ui.c_str(), fams.uiLocale.c_str(),
                         DWRITE_FONT_WEIGHT_SEMI_BOLD, transSz, true, transSz * 1.36f, fmtTransLatin_);
    ui::createTextFormat(dw, fams.cjk.c_str(), fams.cjkLocale.c_str(),
                         DWRITE_FONT_WEIGHT_SEMI_BOLD, transSz, true, transSz * 1.40f, fmtTransCjk_);

    ui::createTextFormat(dw, fams.ui.c_str(), fams.uiLocale.c_str(),
                         DWRITE_FONT_WEIGHT_MEDIUM, 11.5f, false, 0.0f, fmtToolbar_);
    ui::createTextFormat(dw, fams.ui.c_str(), fams.uiLocale.c_str(),
                         DWRITE_FONT_WEIGHT_REGULAR, std::max(12.5f, origSz * 0.92f), true, 0.0f, fmtStatus_);

    builtFontSizePt_ = pt;
    builtUiLang_ = uiLang_;
}

void CaptionWindow::rebuildChromeAndTextLayouts(bool viewportOnly) {
    IDWriteFactory* dw = surf_.dwrite();
    if (!dw) return;
    rebuildCaptionTextFormats();

    const float sc = std::max(1.0f, dpiScale_);
    const float wDip = std::max(ui::kCaptionMinWidthDip, static_cast<float>(winWPx_) / sc);
    const float hDip = std::max(ui::kCaptionMinHeightDip, static_cast<float>(winHPx_) / sc);

    // Cache static toolbar label widths per (uiLang_, builtFontSizePt_) so active resize & streaming
    // do ZERO DirectWrite toolbar measurements per frame!
    if (!toolbarMeasureValid_ || measuredToolbarLang_ != uiLang_ || measuredToolbarFontPt_ != builtFontSizePt_) {
        labels_ = ui::buildCaptionToolbarLabels(uiLang_, displayedSnapshot_.paused, displayedSnapshot_.source);
        toolbarMeasure_ = ui::estimateCaptionToolbarMeasure(labels_);
        if (fmtToolbar_) {
            toolbarMeasure_.pausedTextW    = std::max(32.0f, ui::measureTextWidth(dw, fmtToolbar_.Get(), utf8ToWide(labels_.pausedBadge)));
            toolbarMeasure_.sourceSystemW  = std::max(30.0f, ui::measureTextWidth(dw, fmtToolbar_.Get(), utf8ToWide(labels_.sourceSystem)));
            toolbarMeasure_.sourceMicW     = std::max(22.0f, ui::measureTextWidth(dw, fmtToolbar_.Get(), utf8ToWide(labels_.sourceMic)));
            toolbarMeasure_.modeOrigW      = std::max(36.0f, ui::measureTextWidth(dw, fmtToolbar_.Get(), utf8ToWide(labels_.modeOrig)));
            toolbarMeasure_.modeTransW     = std::max(34.0f, ui::measureTextWidth(dw, fmtToolbar_.Get(), utf8ToWide(labels_.modeTrans)));
            toolbarMeasure_.modeBilingualW = std::max(40.0f, ui::measureTextWidth(dw, fmtToolbar_.Get(), utf8ToWide(labels_.modeBilingual)));
            toolbarMeasure_.unlockTextW    = std::max(36.0f, ui::measureTextWidth(dw, fmtToolbar_.Get(), utf8ToWide(labels_.unlockTip)));
            toolbarMeasure_.jumpLiveTextW  = std::max(36.0f, ui::measureTextWidth(dw, fmtToolbar_.Get(), utf8ToWide(labels_.jumpLive)));
        }
        measuredToolbarLang_ = uiLang_;
        measuredToolbarFontPt_ = builtFontSizePt_;
        toolbarMeasureValid_ = true;
    }

    // Preserve exact visual reading anchor on EVERY rebuild (both live-pinned and scrolled-up!)
    // so rolling old rows off the top (>80 segs) or an off-screen row gaining a translation NEVER
    // causes a backward bounce or sudden focus jump!
    const bool hadBlocksBefore = !visualBlocks_.empty();
    uint64_t anchorSegId = 0;
    float anchorRelY = 0.0f;
    if (hadBlocksBefore) {
        for (const auto& blk : visualBlocks_) {
            if (blk.feedTopDip + blk.heightDip >= scrollY_) {
                anchorSegId = blk.segmentId;
                anchorRelY = scrollY_ - blk.feedTopDip;
                break;
            }
        }
    }

    const float prevScrollRange = std::max(0.0f, maxScrollY_ - minScrollY_);
    const bool showJumpPill = !pinnedToLive_ && prevScrollRange > 4.0f;
    chrome_ = ui::computeCaptionChromeLayout(wDip, hDip, fontSizePt_, locked_, showJumpPill, toolbarMeasure_);

    renderedLines_.clear();
    visualBlocks_.clear();

    const auto& segs = displayedSnapshot_.segments;
    if (segs.empty()) {
        totalFeedHeightDip_ = 0.0f;
        minScrollY_ = maxScrollY_ = scrollY_ = targetScrollY_ = 0.0f;
        pinnedToLive_ = true;
        return;
    }

    const CaptionDisplayMode mode = displayedSnapshot_.displayMode;
    const float textMaxW = std::max(120.0f, chrome_.bodyViewportDip.width() - 4.0f);
    const float bodyH = std::max(32.0f, chrome_.bodyViewportDip.height());
    const uint64_t curGen = ++layoutBuildGen_;

    // O(1) per-segment incremental DirectWrite layout cache: during 60/120/144Hz live dictation,
    // unchanged historical rows hit the cache with zero UTF-16 conversion or CreateTextLayout cost!
    auto buildLineLayout = [&](uint64_t segId,
                               const std::string& rawText,
                               bool isTrans,
                               bool dimmedCtx,
                               bool singlePrimary) -> int {
        std::string txt = trimAscii(rawText);
        if (txt.empty()) return -1;

        const uint64_t cacheKey = (segId << 1u) | (isTrans ? 1u : 0u);
        auto it = lineLayoutCache_.find(cacheKey);
        if (it != lineLayoutCache_.end() &&
            it->second.layout &&
            it->second.utf8 == txt &&
            std::fabs(it->second.maxW - textMaxW) < 0.25f &&
            it->second.fontPt == builtFontSizePt_ &&
            it->second.uiLang == builtUiLang_ &&
            it->second.singlePrimary == singlePrimary) {
            it->second.usedGen = curGen;
            RenderedLineHit item;
            item.segmentId = segId;
            item.isTranslation = isTrans;
            item.dimmedSlot = dimmedCtx;
            item.utf8 = it->second.utf8;
            item.u16 = it->second.u16;
            item.u16ToU8 = it->second.u16ToU8;
            item.layout = it->second.layout;
            item.contentWidthDip = it->second.contentWidthDip;
            item.rectDip = { chrome_.bodyViewportDip.left, 0.0f, chrome_.bodyViewportDip.left + textMaxW, it->second.heightDip };
            const int idx = static_cast<int>(renderedLines_.size());
            renderedLines_.push_back(std::move(item));
            return idx;
        }

        CachedLineLayout fresh;
        fresh.utf8 = std::move(txt);
        fresh.maxW = textMaxW;
        fresh.fontPt = builtFontSizePt_;
        fresh.uiLang = builtUiLang_;
        fresh.singlePrimary = singlePrimary;
        fresh.usedGen = curGen;
        fresh.u16 = ui::utf8ToUtf16WithOffsets(fresh.utf8, &fresh.u16ToU8);
        if (fresh.u16.empty()) return -1;

        const bool cjk = isCjkDominantUtf8(fresh.utf8);
        IDWriteTextFormat* tf = (isTrans || singlePrimary)
            ? (cjk ? fmtTransCjk_.Get() : fmtTransLatin_.Get())
            : (cjk ? fmtOrigCjk_.Get() : fmtOrigLatin_.Get());
        if (!tf) return -1;

        const wchar_t* wptr = reinterpret_cast<const wchar_t*>(fresh.u16.data());
        if (FAILED(dw->CreateTextLayout(
                wptr, static_cast<UINT32>(fresh.u16.size()),
                tf, textMaxW, 800.0f, &fresh.layout)) || !fresh.layout) {
            return -1;
        }

        DWRITE_TEXT_METRICS tm{};
        fresh.layout->GetMetrics(&tm);
        fresh.heightDip = std::max(14.0f, tm.height);
        fresh.contentWidthDip = std::min(textMaxW, std::max(16.0f, tm.widthIncludingTrailingWhitespace));

        RenderedLineHit item;
        item.segmentId = segId;
        item.isTranslation = isTrans;
        item.dimmedSlot = dimmedCtx;
        item.utf8 = fresh.utf8;
        item.u16 = fresh.u16;
        item.u16ToU8 = fresh.u16ToU8;
        item.layout = fresh.layout;
        item.contentWidthDip = fresh.contentWidthDip;
        item.rectDip = { chrome_.bodyViewportDip.left, 0.0f, chrome_.bodyViewportDip.left + textMaxW, fresh.heightDip };

        lineLayoutCache_[cacheKey] = std::move(fresh);
        const int idx = static_cast<int>(renderedLines_.size());
        renderedLines_.push_back(std::move(item));
        return idx;
    };

    // Unified continuous flowing transcript stream (at every window height!):
    // - During active live resize (`viewportOnly`), lay out ONLY the visible ~3-8 segments covering
    //   the viewport (O(visible) instead of rebuilding up to 160 off-screen DirectWrite layouts per pixel!).
    // - Full 80-segment history is rebuilt cleanly in one pass on mouse release.
    const size_t startIdx = (segs.size() > 80) ? (segs.size() - 80) : 0;
    auto makeBlockForSeg = [&](size_t i, SegmentVisualBlock& outBlk) -> bool {
        const CaptionSegment& seg = segs[i];
        const bool isTail = (i + 1 == segs.size());
        const bool dimmedCtx = !isTail && !chrome_.tallFeedMode;
        const std::string& effOrigSrc  = textAnim_.displayedOriginal(seg);
        const std::string& effTransSrc = textAnim_.displayedTranslation(seg);
        const bool wantOrig  = (mode == CaptionDisplayMode::OriginalOnly || mode == CaptionDisplayMode::Bilingual);
        const bool wantTrans = (mode == CaptionDisplayMode::TranslationOnly || mode == CaptionDisplayMode::Bilingual);

        std::string origStr = wantOrig ? effOrigSrc : std::string();
        std::string transStr = wantTrans ? effTransSrc : std::string();
        if (mode == CaptionDisplayMode::TranslationOnly && transStr.empty() &&
            seg.sameLanguage && !effOrigSrc.empty()) {
            transStr = effOrigSrc;
        }
        const bool singlePrimary = (mode != CaptionDisplayMode::Bilingual) ||
                                   origStr.empty() ||
                                   (transStr.empty() && !seg.streaming);

        outBlk = SegmentVisualBlock{};
        outBlk.segmentId = seg.id;
        outBlk.streaming = isTail && (seg.streaming || isActivelyRevealingStream());
        outBlk.dimmedContext = dimmedCtx;
        float h = 0.0f;
        if (!origStr.empty()) {
            outBlk.origLineIdx = buildLineLayout(seg.id, origStr, false, dimmedCtx, singlePrimary);
            if (outBlk.origLineIdx >= 0) h += renderedLines_[static_cast<size_t>(outBlk.origLineIdx)].rectDip.height();
        }
        if (!transStr.empty()) {
            if (outBlk.origLineIdx >= 0) h += 2.0f;
            outBlk.transLineIdx = buildLineLayout(seg.id, transStr, true, dimmedCtx, true);
            if (outBlk.transLineIdx >= 0) h += renderedLines_[static_cast<size_t>(outBlk.transLineIdx)].rectDip.height();
        }
        if (outBlk.origLineIdx < 0 && outBlk.transLineIdx < 0) return false;
        outBlk.heightDip = h;
        return true;
    };

    float y = 2.0f;
    if (viewportOnly && pinnedToLive_ && segs.size() > startIdx + 10) {
        // Walk backwards from tail until viewport + small margin is covered (typically 3-8 rows!)
        std::vector<SegmentVisualBlock> revBlocks;
        float accumH = 0.0f;
        const float needH = bodyH + 72.0f;
        for (size_t i = segs.size(); i > startIdx; --i) {
            SegmentVisualBlock blk;
            if (!makeBlockForSeg(i - 1, blk)) continue;
            accumH += blk.heightDip + 9.0f;
            revBlocks.push_back(blk);
            if (accumH >= needH) break;
        }
        visualBlocks_.reserve(revBlocks.size());
        for (auto it = revBlocks.rbegin(); it != revBlocks.rend(); ++it) {
            it->feedTopDip = y;
            it->topDip = y;
            visualBlocks_.push_back(*it);
            y += it->heightDip + 9.0f;
        }
    } else {
        size_t lo = startIdx;
        size_t hi = segs.size();
        if (viewportOnly && !pinnedToLive_ && anchorSegId != 0 && segs.size() > startIdx + 18) {
            for (size_t i = startIdx; i < segs.size(); ++i) {
                if (segs[i].id == anchorSegId) {
                    lo = (i > startIdx + 4) ? (i - 4) : startIdx;
                    hi = std::min(segs.size(), i + 14);
                    break;
                }
            }
        }
        for (size_t i = lo; i < hi; ++i) {
            SegmentVisualBlock blk;
            if (!makeBlockForSeg(i, blk)) continue;
            blk.feedTopDip = y;
            blk.topDip = y;
            visualBlocks_.push_back(blk);
            y += blk.heightDip + 9.0f;
        }
    }

    totalFeedHeightDip_ = (y > 2.0f) ? (y - 5.0f) : 0.0f;
    if (!viewportOnly && lineLayoutCache_.size() > renderedLines_.size() + 32) {
        for (auto it = lineLayoutCache_.begin(); it != lineLayoutCache_.end(); ) {
            if (it->second.usedGen != curGen) it = lineLayoutCache_.erase(it);
            else ++it;
        }
    }
    // Bottom-anchored unified scroll space:
    // When content <= viewport (`totalFeedHeightDip_ < bodyH`), `maxScrollY_` is negative so the first
    // generated line starts right at the bottom edge (giving a clear position/height reference), and
    // each subsequent line rolls smoothly upward via VSync `scrollY_` with zero discontinuity.
    const float bottomScrollY = totalFeedHeightDip_ - bodyH;
    minScrollY_ = std::min(0.0f, bottomScrollY);
    maxScrollY_ = bottomScrollY;
    const float liveMinClamp = std::min(minScrollY_, -bodyH);
    if (anchorSegId != 0) {
        for (const auto& blk : visualBlocks_) {
            if (blk.segmentId == anchorSegId) {
                const float lo = pinnedToLive_ ? liveMinClamp : minScrollY_;
                const float anchored = std::clamp(blk.feedTopDip + anchorRelY, lo, maxScrollY_);
                scrollY_ = anchored;
                if (!pinnedToLive_) targetScrollY_ = anchored;
                break;
            }
        }
    }
    if (!hadBlocksBefore && pinnedToLive_) {
        scrollY_ = targetScrollY_ = maxScrollY_;
    } else if (pinnedToLive_) {
        scrollY_ = std::clamp(scrollY_, liveMinClamp, maxScrollY_);
        targetScrollY_ = maxScrollY_;
    } else {
        targetScrollY_ = std::clamp(targetScrollY_, minScrollY_, maxScrollY_);
        scrollY_ = std::clamp(scrollY_, minScrollY_, maxScrollY_);
    }

    const float scrollRange = std::max(0.0f, maxScrollY_ - minScrollY_);
    const bool nowJump = !pinnedToLive_ && scrollRange > 4.0f;
    if (nowJump != showJumpPill) {
        chrome_ = ui::computeCaptionChromeLayout(wDip, hDip, fontSizePt_, locked_, nowJump, toolbarMeasure_);
    }
}

void CaptionWindow::renderFrame(bool isRetry) {
    if (!hwnd_ || winWPx_ <= 0 || winHPx_ <= 0) return;
    const bool fastResizing = isActivelyResizing();
    if (layoutDirty_ || pendingResizeLayout_) {
        const bool wasResize = pendingResizeLayout_;
        layoutDirty_ = false;
        pendingResizeLayout_ = false;
        rebuildChromeAndTextLayouts(/*viewportOnly=*/fastResizing);
        if (pinnedToLive_) {
            if (wasResize) scrollY_ = targetScrollY_ = maxScrollY_;
            else targetScrollY_ = maxScrollY_;
        }
    }
    if (!surf_.beginDraw(winWPx_, winHPx_, dpiScale_, /*layeredGrayscale=*/true,
                         textRenderParams_.Get(), /*allowOversizeDib=*/fastResizing)) {
        return;
    }

    ID2D1DCRenderTarget* rt = surf_.rt();
    IDWriteFactory* dw = surf_.dwrite();
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const ui::UiPalette cardPal = ui::getPalette(dark_);
    const ui::UiPalette darkPal = ui::getPalette(true);
    const float sc = std::max(1.0f, dpiScale_);
    const auto snapPx = [sc](float dip) { return std::round(dip * sc) / sc; };
    const float wDip = static_cast<float>(winWPx_) / sc;
    const float hDip = static_cast<float>(winHPx_) / sc;

    // Direct smooth morph between Solid Card (bm=1), Frosted Glass Hover (bm=0, paneGlass=1),
    // and Pure Transparent Subtitles (bm=0, paneGlass=0).
    // `paneGlass` sits underneath the dissolving solid card so Card <-> Glass is strictly monotonic
    // (ZERO transparent dip!), while `glassHover = paneGlass * transMix` smoothly cross-fades the
    // beveled glass rim, capsules, and toolbar button colors!
    const float bm = std::clamp(backdropMix_, 0.0f, 1.0f);
    const float transMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
    const float paneGlass = locked_ ? 0.0f : std::clamp(glassMix_, 0.0f, 1.0f);
    const float glassHover = paneGlass * transMix;
    const ui::UiPalette& pal = cardPal;

    // 1. Rounded Card (solid card cross-fades directly into frosted liquid glass on toggle;
    //    pure 1/255 invisible hit-test alpha when unhovered in Transparent mode!)
    const D2D1_RECT_F cardRect = D2D1::RectF(0.5f, 0.5f, wDip - 0.5f, hDip - 0.5f);
    const D2D1_ROUNDED_RECT cardRR = D2D1::RoundedRect(cardRect, ui::kRadiusCard, ui::kRadiusCard);

    const float baseBgAlpha = dark_ ? (locked_ ? 0.88f : 0.94f) : (locked_ ? 0.92f : 0.97f);
    float bgAlpha = baseBgAlpha * bm;
    const bool invisibleHitFill = (!locked_ && bgAlpha < (1.0f / 255.0f) && paneGlass <= 0.01f);
    if (invisibleHitFill) bgAlpha = 1.0f / 255.0f;

    const D2D1_COLOR_F glassCol = invisibleHitFill
        ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f / 255.0f)
        : ui::withAlpha(cardPal.popupBg, bgAlpha);
    const D2D1_COLOR_F borderCol = ui::withAlpha(
        cardPal.popupBorder,
        ((mouseInside_ && !locked_) ? 0.96f : 0.84f) * bm);

    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, specBr;
    rt->CreateSolidColorBrush(glassCol, &bgBr);
    rt->CreateSolidColorBrush(borderCol, &bdBr);
    rt->CreateSolidColorBrush(ui::withAlpha(cardPal.topSpecular, 0.85f * bm), &specBr);
    if (paneGlass > 0.01f) {
        glassSurface_.drawFrostedGlassPane(rt, cardRR, wDip, hDip, paneGlass);
    }
    if (bgAlpha > 0.0f) {
        rt->FillRoundedRectangle(cardRR, bgBr.Get());
    }

    auto drawPillLabel = [&](const RectF& r, const std::string& utf8, ID2D1Brush* fg, float leftInset = 0.0f) {
        if (!fmtToolbar_ || utf8.empty()) return;
        std::wstring w = utf8ToWide(utf8);
        fmtToolbar_->SetTextAlignment(leftInset > 0.0f ? DWRITE_TEXT_ALIGNMENT_LEADING : DWRITE_TEXT_ALIGNMENT_CENTER);
        fmtToolbar_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        rt->DrawText(w.c_str(), static_cast<UINT32>(w.size()), fmtToolbar_.Get(),
                     D2D1::RectF(r.left + leftInset, r.top - 0.5f, r.right, r.bottom), fg);
    };

    // 2. Unobtrusive Top-Left Live Dot & 3-Bar Meter (hidden cleanly in pure Transparent mode so
    //    floating subtitles look native over video; PAUSED badge remains softly visible when paused)
    const D2D1_COLOR_F liveCoral = D2D1::ColorF(0.95f, 0.30f, 0.32f, 1.0f);
    const D2D1_COLOR_F statusDotCol = displayedSnapshot_.paused ? pal.warning : liveCoral;

    const float unhoveredBase = locked_
        ? (0.85f * (1.0f - std::clamp(unlockReveal_, 0.0f, 1.0f)))
        : std::max(0.0f, 1.0f - toolbarReveal_ * 1.35f);
    const float unhoveredAlpha = displayedSnapshot_.paused
        ? unhoveredBase
        : (unhoveredBase * bm);
    if (unhoveredAlpha > 0.02f) {
        ComPtr<ID2D1SolidColorBrush> dotBr, haloBr, meterActiveBr, meterDimBr;
        rt->CreateSolidColorBrush(ui::withAlpha(statusDotCol, 0.90f * unhoveredAlpha), &dotBr);
        rt->CreateSolidColorBrush(ui::withAlpha(statusDotCol, (displayedSnapshot_.paused ? 0.0f : 0.22f) * unhoveredAlpha), &haloBr);
        rt->CreateSolidColorBrush(ui::withAlpha(pal.accentText, 0.78f * unhoveredAlpha), &meterActiveBr);
        rt->CreateSolidColorBrush(ui::withAlpha(pal.textMuted, 0.34f * unhoveredAlpha), &meterDimBr);

        if (displayedSnapshot_.paused) {
            const float pw = 18.0f + toolbarMeasure_.pausedTextW + 8.0f;
            const RectF pr{ 12.0f, 7.0f, 12.0f + pw, 25.0f };
            ComPtr<ID2D1SolidColorBrush> pBg, pBd, pFg;
            rt->CreateSolidColorBrush(ui::withAlpha(
                transMix > 0.3f ? D2D1::ColorF(0.07f, 0.09f, 0.13f, 1.0f) : pal.warning,
                (transMix > 0.3f ? 0.88f : 0.16f) * unhoveredAlpha), &pBg);
            rt->CreateSolidColorBrush(ui::withAlpha(pal.warning, (transMix > 0.3f ? 0.82f : 0.56f) * unhoveredAlpha), &pBd);
            rt->CreateSolidColorBrush(ui::withAlpha(
                transMix > 0.3f ? D2D1::ColorF(1.0f, 0.82f, 0.32f, 1.0f) : pal.warning,
                std::min(1.0f, 0.96f * (transMix > 0.3f ? 1.0f : unhoveredAlpha))), &pFg);
            D2D1_ROUNDED_RECT prr = D2D1::RoundedRect(D2D1::RectF(pr.left, pr.top, pr.right, pr.bottom), 5.0f, 5.0f);
            rt->FillRoundedRectangle(prr, pBg.Get());
            rt->DrawRoundedRectangle(prr, pBd.Get(), 0.95f);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pr.left + 8.5f, (pr.top + pr.bottom) * 0.5f), 2.8f, 2.8f), pFg.Get());
            drawPillLabel(pr, labels_.pausedBadge, pFg.Get(), 16.0f);
        } else {
            const D2D1_POINT_2F dotPt = D2D1::Point2F(18.0f, 15.5f);
            rt->FillEllipse(D2D1::Ellipse(dotPt, 5.2f, 5.2f), haloBr.Get());
            rt->FillEllipse(D2D1::Ellipse(dotPt, 3.1f, 3.1f), dotBr.Get());
            ui::drawThreeBarAudioMeter(rt, 26.0f, 15.5f, liveMeterSmoothed_, false,
                                       meterActiveBr.Get(), meterDimBr.Get());
        }
    }

    // 3. Locked Mode Top-Right [Unlock] Pill (hover-only + high contrast on light/dark backgrounds)
    //    OR Unlocked Hover Micro-Toolbar
    if (locked_) {
        if (unlockReveal_ > 0.01f) {
            const float ua = std::clamp(unlockReveal_, 0.0f, 1.0f);
            const bool darkPill = transparentMode_ || dark_;
            const D2D1_COLOR_F bgCol = darkPill
                ? D2D1::ColorF(0.07f, 0.09f, 0.13f, (unlockPillHovered_ ? 0.96f : 0.90f) * ua)
                : ui::withAlpha(unlockPillHovered_ ? cardPal.controlHover : cardPal.controlBg, 0.96f * ua);
            const D2D1_COLOR_F bdCol = darkPill
                ? (unlockPillHovered_ ? D2D1::ColorF(0.38f, 0.68f, 1.0f, 0.96f * ua) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.32f * ua))
                : ui::withAlpha(unlockPillHovered_ ? cardPal.accentBorder : cardPal.surfaceBorder, 0.96f * ua);
            const D2D1_COLOR_F fgCol = darkPill
                ? D2D1::ColorF(1.0f, 1.0f, 1.0f, ua)
                : ui::withAlpha(cardPal.textPrimary, ua);
            ComPtr<ID2D1SolidColorBrush> uBg, uBd, uFg;
            rt->CreateSolidColorBrush(bgCol, &uBg);
            rt->CreateSolidColorBrush(bdCol, &uBd);
            rt->CreateSolidColorBrush(fgCol, &uFg);
            const auto& ur = chrome_.unlockPillDip;
            D2D1_ROUNDED_RECT urr = D2D1::RoundedRect(D2D1::RectF(ur.left, ur.top, ur.right, ur.bottom), ui::kRadiusControl, ui::kRadiusControl);
            rt->FillRoundedRectangle(urr, uBg.Get());
            rt->DrawRoundedRectangle(urr, uBd.Get(), 1.0f);
            ui::drawLockPadlockIcon(rt, ur.left + 12.0f, (ur.top + ur.bottom) * 0.5f, true, uFg.Get());
            drawPillLabel({ ur.left + 21.0f, ur.top, ur.right - 6.0f, ur.bottom }, labels_.unlockTip, uFg.Get(), 1.0f);
        }
    } else if (toolbarReveal_ > 0.01f) {
        const float ta = toolbarReveal_;
        if (glassHover > 0.02f) {
            glassSurface_.drawFrostedGlassCapsule(rt, std::max(4.0f, chrome_.lockBtnDip.left - 4.5f),
                                                  chrome_.meterSlotDip.right + 4.5f, glassHover);
            glassSurface_.drawFrostedGlassCapsule(rt, chrome_.sourceSystemDip.left - 4.5f,
                                                  std::min(wDip - 4.0f, chrome_.closeBtnDip.right + 4.5f), glassHover);
        }

        // Smoothly interpolate EVERY toolbar color from Card palette -> Frosted Glass palette
        // using `gm = glassHover` so toggling Transparent NEVER snaps or flashes buttons!
        const float gm = glassHover;
        auto mixUi = [&](const D2D1_COLOR_F& cardC, float cardA, const D2D1_COLOR_F& glassC) {
            return lerpColorF(ui::withAlpha(cardC, cardA * ta), ui::withAlpha(glassC, glassC.a * ta), gm);
        };
        ComPtr<ID2D1SolidColorBrush> pillBg, pillHov, pillBd, priFg, secFg, accBg, accBd, accFg, warnBg, warnBd, warnFg, meterAct, meterDim;
        rt->CreateSolidColorBrush(mixUi(pal.controlBg, 0.88f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f)), &pillBg);
        rt->CreateSolidColorBrush(mixUi(pal.controlHover, 0.98f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f)), &pillHov);
        rt->CreateSolidColorBrush(mixUi(pal.surfaceBorder, 0.92f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f)), &pillBd);
        rt->CreateSolidColorBrush(mixUi(pal.textPrimary, 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)), &priFg);
        rt->CreateSolidColorBrush(mixUi(pal.textSecondary, 0.86f, D2D1::ColorF(0.88f, 0.93f, 0.99f, 0.86f)), &secFg);
        rt->CreateSolidColorBrush(mixUi(pal.segActiveBg, 0.98f, D2D1::ColorF(0.22f, 0.74f, 0.97f, 0.30f)), &accBg);
        rt->CreateSolidColorBrush(mixUi(pal.segActiveBorder, 0.96f, D2D1::ColorF(0.49f, 0.84f, 1.0f, 0.72f)), &accBd);
        rt->CreateSolidColorBrush(mixUi(pal.accentText, 1.0f, D2D1::ColorF(0.55f, 0.88f, 1.0f, 1.0f)), &accFg);
        rt->CreateSolidColorBrush(mixUi(pal.warning, 0.22f, ui::withAlpha(darkPal.warning, 0.28f)), &warnBg);
        rt->CreateSolidColorBrush(mixUi(pal.warning, 0.62f, ui::withAlpha(darkPal.warning, 0.78f)), &warnBd);
        rt->CreateSolidColorBrush(mixUi(pal.warning, 1.0f, D2D1::ColorF(1.0f, 0.84f, 0.34f, 1.0f)), &warnFg);
        rt->CreateSolidColorBrush(mixUi(pal.accentText, 1.0f, D2D1::ColorF(0.49f, 0.84f, 1.0f, 1.0f)), &meterAct);
        rt->CreateSolidColorBrush(mixUi(pal.textMuted, 0.42f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f)), &meterDim);

        auto drawBtnShell = [&](const RectF& r, ui::CaptionControlHit id, bool accentActive = false, bool warnActive = false) {
            const bool hov = (hoveredControl_ == id);
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), ui::kRadiusControl, ui::kRadiusControl);
            if (warnActive) {
                rt->FillRoundedRectangle(rr, hov ? pillHov.Get() : warnBg.Get());
                rt->DrawRoundedRectangle(rr, warnBd.Get(), 0.9f);
            } else if (accentActive) {
                rt->FillRoundedRectangle(rr, accBg.Get());
                rt->DrawRoundedRectangle(rr, accBd.Get(), 0.9f);
            } else {
                rt->FillRoundedRectangle(rr, hov ? pillHov.Get() : pillBg.Get());
                rt->DrawRoundedRectangle(rr, pillBd.Get(), 0.8f);
            }
        };

        const float midY = (chrome_.pauseBtnDip.top + chrome_.pauseBtnDip.bottom) * 0.5f;

        // Explicit Pause (❚❚) / Resume (▶) button
        drawBtnShell(chrome_.pauseBtnDip, ui::CaptionControlHit::LivePauseToggle, false, displayedSnapshot_.paused);
        ui::drawPausePlayIcon(rt, surf_.factory(),
                              (chrome_.pauseBtnDip.left + chrome_.pauseBtnDip.right) * 0.5f, midY,
                              displayedSnapshot_.paused,
                              displayedSnapshot_.paused ? warnFg.Get() : priFg.Get());

        // Subtle live 3-bar audio meter next to Pause button
        ui::drawThreeBarAudioMeter(rt, chrome_.meterSlotDip.left + 2.0f, midY, liveMeterSmoothed_,
                                   displayedSnapshot_.paused, meterAct.Get(), meterDim.Get());

        // Two clean independent toggle pills: [🔊 System] and [🎙 Mic] (no confusing dropdown chevron!)
        const bool sysOn = (displayedSnapshot_.source == AudioCaptureSource::System ||
                            displayedSnapshot_.source == AudioCaptureSource::Both);
        const bool micOn = (displayedSnapshot_.source == AudioCaptureSource::Microphone ||
                            displayedSnapshot_.source == AudioCaptureSource::Both);

        drawBtnShell(chrome_.sourceSystemDip, ui::CaptionControlHit::SourceSystemToggle, sysOn);
        if (chrome_.compactSourceIcons) {
            ui::drawSpeakerIcon(rt, surf_.factory(),
                                (chrome_.sourceSystemDip.left + chrome_.sourceSystemDip.right) * 0.5f, midY,
                                sysOn ? accFg.Get() : secFg.Get());
        } else {
            ui::drawSpeakerIcon(rt, surf_.factory(), chrome_.sourceSystemDip.left + 11.5f, midY,
                                sysOn ? accFg.Get() : secFg.Get());
            drawPillLabel(chrome_.sourceSystemDip, labels_.sourceSystem,
                          sysOn ? priFg.Get() : secFg.Get(), 20.0f);
        }

        drawBtnShell(chrome_.sourceMicDip, ui::CaptionControlHit::SourceMicToggle, micOn);
        if (chrome_.compactSourceIcons) {
            ui::drawMicIcon(rt, surf_.factory(),
                            (chrome_.sourceMicDip.left + chrome_.sourceMicDip.right) * 0.5f, midY,
                            micOn ? accFg.Get() : secFg.Get());
        } else {
            ui::drawMicIcon(rt, surf_.factory(), chrome_.sourceMicDip.left + 11.0f, midY,
                            micOn ? accFg.Get() : secFg.Get());
            drawPillLabel(chrome_.sourceMicDip, labels_.sourceMic,
                          micOn ? priFg.Get() : secFg.Get(), 19.5f);
        }

        D2D1_ROUNDED_RECT trackRR = D2D1::RoundedRect(
            D2D1::RectF(chrome_.modeTrackDip.left, chrome_.modeTrackDip.top,
                        chrome_.modeTrackDip.right, chrome_.modeTrackDip.bottom), ui::kRadiusControl, ui::kRadiusControl);
        rt->FillRoundedRectangle(trackRR, pillBg.Get());
        rt->DrawRoundedRectangle(trackRR, pillBd.Get(), 0.8f);

        auto drawSeg = [&](const RectF& sr, CaptionDisplayMode m, ui::CaptionControlHit hitId, const std::string& lbl) {
            const bool active = (displayedSnapshot_.displayMode == m);
            const bool hov = (hoveredControl_ == hitId);
            if (active || hov) {
                D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(
                    D2D1::RectF(sr.left, sr.top, sr.right, sr.bottom), ui::kRadiusSegThumb, ui::kRadiusSegThumb);
                rt->FillRoundedRectangle(srr, active ? accBg.Get() : pillHov.Get());
                if (active) rt->DrawRoundedRectangle(srr, accBd.Get(), 0.8f);
            }
            drawPillLabel(sr, lbl, active ? priFg.Get() : secFg.Get());
        };
        drawSeg(chrome_.modeOrigDip, CaptionDisplayMode::OriginalOnly, ui::CaptionControlHit::ModeOrig, labels_.modeOrig);
        drawSeg(chrome_.modeTransDip, CaptionDisplayMode::TranslationOnly, ui::CaptionControlHit::ModeTrans, labels_.modeTrans);
        drawSeg(chrome_.modeBilingualDip, CaptionDisplayMode::Bilingual, ui::CaptionControlHit::ModeBilingual, labels_.modeBilingual);

        // Transparent Native-Subtitle Overlay toggle button (right next to Lock)
        drawBtnShell(chrome_.transparentBtnDip, ui::CaptionControlHit::TransparentToggle, transparentMode_);
        ui::drawTransparentToggleIcon(
            rt, (chrome_.transparentBtnDip.left + chrome_.transparentBtnDip.right) * 0.5f, midY, transparentMode_,
            transparentMode_ ? accFg.Get()
                             : ((hoveredControl_ == ui::CaptionControlHit::TransparentToggle) ? priFg.Get() : secFg.Get()));

        drawBtnShell(chrome_.lockBtnDip, ui::CaptionControlHit::LockToggle);
        ui::drawLockPadlockIcon(rt, (chrome_.lockBtnDip.left + chrome_.lockBtnDip.right) * 0.5f, midY, false,
                                (hoveredControl_ == ui::CaptionControlHit::LockToggle) ? priFg.Get() : secFg.Get());

        const bool closeHov = (hoveredControl_ == ui::CaptionControlHit::CloseButton);
        ComPtr<ID2D1SolidColorBrush> closeBg, closeFg, gripBr, gripSh;
        if (closeHov) {
            rt->CreateSolidColorBrush(ui::withAlpha(pal.dangerSoft, ta), &closeBg);
            rt->CreateSolidColorBrush(ui::withAlpha(pal.danger, ta), &closeFg);
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(chrome_.closeBtnDip.left, chrome_.closeBtnDip.top, chrome_.closeBtnDip.right, chrome_.closeBtnDip.bottom), ui::kRadiusControl, ui::kRadiusControl), closeBg.Get());
        } else {
            closeFg = secFg;
        }
        const float xMid = (chrome_.closeBtnDip.left + chrome_.closeBtnDip.right) * 0.5f;
        rt->DrawLine(D2D1::Point2F(xMid - 3.6f, midY - 3.6f), D2D1::Point2F(xMid + 3.6f, midY + 3.6f), closeFg.Get(), 1.35f);
        rt->DrawLine(D2D1::Point2F(xMid + 3.6f, midY - 3.6f), D2D1::Point2F(xMid - 3.6f, midY + 3.6f), closeFg.Get(), 1.35f);

        if (gm > 0.02f) {
            rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.34f * gm * ta), &gripSh);
            rt->DrawLine(D2D1::Point2F(wDip - 11.0f, hDip - 3.5f), D2D1::Point2F(wDip - 3.5f, hDip - 11.0f), gripSh.Get(), 1.8f);
            rt->DrawLine(D2D1::Point2F(wDip - 7.5f, hDip - 3.5f), D2D1::Point2F(wDip - 3.5f, hDip - 7.5f), gripSh.Get(), 1.8f);
        }
        rt->CreateSolidColorBrush(mixUi(pal.textMuted, 0.38f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.65f)), &gripBr);
        rt->DrawLine(D2D1::Point2F(wDip - 11.0f, hDip - 4.5f), D2D1::Point2F(wDip - 4.5f, hDip - 11.0f), gripBr.Get(), 1.0f);
        rt->DrawLine(D2D1::Point2F(wDip - 7.5f, hDip - 4.5f), D2D1::Point2F(wDip - 4.5f, hDip - 7.5f), gripBr.Get(), 1.0f);
    }

    // 4. Unified Continuous Flowing Transcript Viewport (Top-Left Stable + Smooth VSync Teleprompter Scroll)
    const RectF& vp = chrome_.bodyViewportDip;
    const float effScrollY = snapPx(scrollY_);
    const float clipPadX = (transMix > 0.02f && transStyle_.lineStripAlpha > 0.01f) ? 8.0f : 3.0f;
    const D2D1_RECT_F vpClip = D2D1::RectF(vp.left - clipPadX, vp.top, vp.right + clipPadX, vp.bottom + 2.0f);
    rt->PushAxisAlignedClip(vpClip, D2D1_ANTIALIAS_MODE_ALIASED);

    if (visualBlocks_.empty()) {
        if (dw && fmtStatus_ && !displayedSnapshot_.statusText.empty()) {
            std::wstring ws = utf8ToWide(displayedSnapshot_.statusText);
            fmtStatus_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            fmtStatus_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_FAR);
            const D2D1_RECT_F stRect = D2D1::RectF(vp.left, vp.top, vp.right, std::max(vp.top + 18.0f, vp.bottom - 4.0f));
            if (transMix > 0.05f) {
                ComPtr<ID2D1SolidColorBrush> stSh;
                rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.90f * transMix), &stSh);
                const float offsets[4][2] = { {-1.1f, 0.0f}, {1.1f, 0.0f}, {0.0f, -1.1f}, {0.0f, 1.5f} };
                for (const auto& o : offsets) {
                    rt->DrawText(ws.c_str(), static_cast<UINT32>(ws.size()), fmtStatus_.Get(),
                                 D2D1::RectF(stRect.left + o[0], stRect.top + o[1], stRect.right + o[0], stRect.bottom + o[1]),
                                 stSh.Get());
                }
            }
            ComPtr<ID2D1SolidColorBrush> stBr;
            const D2D1_COLOR_F cardStCol = displayedSnapshot_.isErrorStatus
                ? cardPal.warning
                : ui::withAlpha(cardPal.textSecondary, 0.86f);
            const D2D1_COLOR_F transStCol = displayedSnapshot_.isErrorStatus
                ? D2D1::ColorF(1.0f, 0.86f, 0.38f, 1.0f)
                : D2D1::ColorF(transStyle_.textColor.r, transStyle_.textColor.g, transStyle_.textColor.b, 1.0f);
            rt->CreateSolidColorBrush(lerpColorF(cardStCol, transStCol, transMix), &stBr);
            rt->DrawText(ws.c_str(), static_cast<UINT32>(ws.size()), fmtStatus_.Get(), stRect, stBr.Get());
        }
    } else {
        // Top-anchored base when content <= viewport (zero vertical bounce as words stream/wrap!),
        // smoothly scrolled upward via VSync `effScrollY` once content grows taller than viewport.
        const float baseY = vp.top - effScrollY;

        float runY = 2.0f;
        for (size_t bi = 0; bi < visualBlocks_.size(); ++bi) {
            auto& blk = visualBlocks_[bi];
            const float bTop = baseY + runY;
            float cy = bTop;
            if (blk.origLineIdx >= 0) {
                auto& rl = renderedLines_[static_cast<size_t>(blk.origLineIdx)];
                const float h = rl.rectDip.height();
                rl.rectDip.top = cy;
                rl.rectDip.bottom = cy + h;
                cy += h;
            }
            if (blk.transLineIdx >= 0) {
                if (blk.origLineIdx >= 0) cy += 2.0f;
                auto& rl = renderedLines_[static_cast<size_t>(blk.transLineIdx)];
                const float h = rl.rectDip.height();
                rl.rectDip.top = cy;
                rl.rectDip.bottom = cy + h;
                cy += h;
            }
            blk.topDip = bTop;
            runY += blk.heightDip + 9.0f;
        }

        // Pre-create shared subtitle brushes ONCE per frame (zero per-line COM allocations!)
        const D2D1_COLOR_F transTextCol = D2D1::ColorF(
            transStyle_.textColor.r, transStyle_.textColor.g, transStyle_.textColor.b, 1.0f);
        ComPtr<ID2D1SolidColorBrush> stripBr, shadowBr, shadowTightBr, edgeCardBr, edgeDiagBr, cardShBr;
        if (transMix > 0.02f) {
            if (transStyle_.lineStripAlpha > 0.01f) {
                rt->CreateSolidColorBrush(D2D1::ColorF(0.02f, 0.03f, 0.05f, transStyle_.lineStripAlpha * transMix), &stripBr);
            }
            if (transStyle_.drawShadow) {
                rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, (transStyle_.drawOutline ? 0.68f : 0.86f) * transMix), &shadowBr);
                if (!transStyle_.drawOutline && transStyle_.lineStripAlpha <= 0.01f) {
                    rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.80f * transMix), &shadowTightBr);
                }
            }
            if (transStyle_.drawOutline) {
                rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.96f * transMix), &edgeCardBr);
                rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.86f * transMix), &edgeDiagBr);
            }
        }
        if (dark_ && bm > 0.05f) {
            rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.52f * bm), &cardShBr);
        }

        ComPtr<ID2D1SolidColorBrush> fgBrush;
        rt->CreateSolidColorBrush(transTextCol, &fgBrush);

        // Independent Source (Sky Cyan) & Translation (Emerald Mint) focus cursors:
        // each has its own segment anchor, breathing phase, and amber correction highlight.
        const auto& srcCur = textAnim_.sourceCursor();
        const auto& trCur = textAnim_.translationCursor();
        const float srcBreath = 0.58f + 0.42f * (0.5f + 0.5f * std::sin(srcCur.pulse * 6.2831853f));
        const float trBreath = 0.58f + 0.42f * (0.5f + 0.5f * std::sin(trCur.pulse * 6.2831853f));
        const D2D1_COLOR_F srcCol = srcCur.correcting
            ? D2D1::ColorF(1.0f, 0.76f, 0.24f, 1.0f)
            : lerpColorF(dark_ ? D2D1::ColorF(0.22f, 0.74f, 0.97f, 1.0f) : D2D1::ColorF(0.01f, 0.52f, 0.78f, 1.0f),
                         D2D1::ColorF(0.28f, 0.82f, 1.0f, 1.0f), transMix);
        const D2D1_COLOR_F trCol = trCur.correcting
            ? D2D1::ColorF(1.0f, 0.58f, 0.24f, 1.0f)
            : lerpColorF(dark_ ? D2D1::ColorF(0.20f, 0.83f, 0.60f, 1.0f) : D2D1::ColorF(0.02f, 0.59f, 0.41f, 1.0f),
                         D2D1::ColorF(0.24f, 0.90f, 0.66f, 1.0f), transMix);

        for (size_t bi = 0; bi < visualBlocks_.size(); ++bi) {
            const auto& blk = visualBlocks_[bi];
            const float cardSlotAlpha = blk.dimmedContext ? 0.72f : 1.0f;
            const float fillAlpha = cardSlotAlpha + (1.0f - cardSlotAlpha) * transMix;

            auto paintLine = [&](int lineIdx, bool primaryTone, float caretAlpha, const D2D1_COLOR_F& caretCol) {
                if (lineIdx < 0) return;
                const auto& rl = renderedLines_[static_cast<size_t>(lineIdx)];
                if (!rl.layout) return;

                float lx = rl.rectDip.left;
                float ly = rl.rectDip.top;
                const float lh = rl.rectDip.height();
                if (!rl.isTranslation) {
                    if (const auto* tr = textAnim_.findTransferForTarget(rl.segmentId)) {
                        if (tr->originCaptured) {
                            const float u = std::clamp(tr->progress, 0.0f, 1.0f);
                            const float ease = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
                            const float safeFromX = std::min(tr->fromX, std::max(lx, vp.right - rl.contentWidthDip - 8.0f));
                            lx = safeFromX + (lx - safeFromX) * ease;
                            ly = tr->fromViewportY + (ly - tr->fromViewportY) * ease;
                        }
                    }
                }
                if (ly + lh <= vp.top + 1.5f || ly >= vp.bottom - 1.0f) return;

                if (transMix > 0.02f) {
                    if (stripBr) {
                        const float rightPad = (caretAlpha > 0.02f) ? 14.0f : 7.0f;
                        const float stripRight = std::min(vp.right + 6.0f, lx + rl.contentWidthDip + rightPad);
                        rt->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF(lx - 7.0f, ly - 1.5f, stripRight, ly + lh + 1.5f), 5.0f, 5.0f),
                            stripBr.Get());
                    }
                    if (shadowBr && !fastResizing) rt->DrawTextLayout(D2D1::Point2F(lx, ly + 1.85f), rl.layout.Get(), shadowBr.Get());
                    if (shadowTightBr && !fastResizing) rt->DrawTextLayout(D2D1::Point2F(lx + 0.85f, ly + 1.15f), rl.layout.Get(), shadowTightBr.Get());
                    if (edgeCardBr && edgeDiagBr) {
                        constexpr float kCard = 1.20f, kDiag = 0.90f;
                        rt->DrawTextLayout(D2D1::Point2F(lx - kCard, ly), rl.layout.Get(), edgeCardBr.Get());
                        rt->DrawTextLayout(D2D1::Point2F(lx + kCard, ly), rl.layout.Get(), edgeCardBr.Get());
                        rt->DrawTextLayout(D2D1::Point2F(lx, ly - kCard), rl.layout.Get(), edgeCardBr.Get());
                        rt->DrawTextLayout(D2D1::Point2F(lx, ly + kCard), rl.layout.Get(), edgeCardBr.Get());
                        if (!fastResizing) {
                            rt->DrawTextLayout(D2D1::Point2F(lx - kDiag, ly - kDiag), rl.layout.Get(), edgeDiagBr.Get());
                            rt->DrawTextLayout(D2D1::Point2F(lx + kDiag, ly - kDiag), rl.layout.Get(), edgeDiagBr.Get());
                            rt->DrawTextLayout(D2D1::Point2F(lx - kDiag, ly + kDiag), rl.layout.Get(), edgeDiagBr.Get());
                            rt->DrawTextLayout(D2D1::Point2F(lx + kDiag, ly + kDiag), rl.layout.Get(), edgeDiagBr.Get());
                        }
                    }
                } else if (cardShBr) {
                    cardShBr->SetOpacity(cardSlotAlpha);
                    rt->DrawTextLayout(D2D1::Point2F(lx + 0.8f, ly + 1.0f), rl.layout.Get(), cardShBr.Get());
                }

                const D2D1_COLOR_F cardCol = primaryTone
                    ? (dark_ ? D2D1::ColorF(0.98f, 0.99f, 1.0f, 1.0f) : cardPal.textPrimary)
                    : (dark_ ? D2D1::ColorF(0.84f, 0.88f, 0.94f, 1.0f) : cardPal.textSecondary);
                fgBrush->SetColor(ui::withAlpha(lerpColorF(cardCol, transTextCol, transMix), fillAlpha));
                rt->DrawTextLayout(D2D1::Point2F(lx, ly), rl.layout.Get(), fgBrush.Get());

                if (caretAlpha > 0.02f && !rl.u16.empty()) {
                    const UINT32 lastIdx = static_cast<UINT32>(rl.u16.size() - 1);
                    FLOAT hx = 0.0f, hy = 0.0f;
                    DWRITE_HIT_TEST_METRICS hm{};
                    if (SUCCEEDED(rl.layout->HitTestTextPosition(lastIdx, TRUE, &hx, &hy, &hm))) {
                        const float cAlpha = std::clamp(caretAlpha, 0.0f, 1.0f);
                        const float cx = std::min(lx + hx + 2.2f, vp.right - 3.6f);
                        const float caretH = std::max(13.0f, hm.height * 0.76f);
                        const float cyTop = ly + hy + std::max(1.0f, (hm.height - caretH) * 0.5f);
                        if (transMix > 0.05f) {
                            fgBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.80f * transMix * cAlpha));
                            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 1.1f, cyTop - 1.0f, cx + 3.5f, cyTop + caretH + 1.0f), 2.1f, 2.1f), fgBrush.Get());
                        }
                        fgBrush->SetColor(ui::withAlpha(caretCol, 0.24f * cAlpha));
                        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 1.5f, cyTop - 1.2f, cx + 3.9f, cyTop + caretH + 1.2f), 2.4f, 2.4f), fgBrush.Get());
                        fgBrush->SetColor(ui::withAlpha(caretCol, 0.96f * cAlpha));
                        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx, cyTop, cx + 2.4f, cyTop + caretH), 1.2f, 1.2f), fgBrush.Get());
                    }
                }
            };

            const bool singleLineSeg = (blk.origLineIdx < 0 || blk.transLineIdx < 0);
            const float origCaretA = (blk.origLineIdx >= 0 && blk.segmentId == srcCur.segId)
                ? (srcCur.alpha * (srcCur.activelyStreaming ? 1.0f : srcBreath))
                : 0.0f;
            float transCaretA = (blk.transLineIdx >= 0 && blk.segmentId == trCur.segId)
                ? (trCur.alpha * (trCur.activelyStreaming ? 1.0f : trBreath))
                : 0.0f;
            D2D1_COLOR_F effTrCol = trCol;
            if (transCaretA <= 0.02f && blk.origLineIdx < 0 && blk.transLineIdx >= 0 &&
                blk.segmentId == srcCur.segId && srcCur.alpha > 0.02f) {
                transCaretA = srcCur.alpha * (srcCur.activelyStreaming ? 1.0f : srcBreath);
                effTrCol = srcCol;
            }
            paintLine(blk.origLineIdx, singleLineSeg && !blk.dimmedContext, origCaretA, srcCol);
            paintLine(blk.transLineIdx, !blk.dimmedContext, transCaretA, effTrCol);
        }

        // Scrollbar thumb when scrollable (hidden cleanly in pure transparent unhovered mode)
        const float scrollRange = std::max(0.0f, maxScrollY_ - minScrollY_);
        if (scrollRange > 1.0f && (mouseInside_ || !pinnedToLive_ || (chrome_.tallFeedMode && bm > 0.12f))) {
            const float trackTop = vp.top + 2.0f;
            const float trackH = std::max(18.0f, vp.height() - 4.0f);
            const float thumbH = std::max(18.0f, trackH * (vp.height() / std::max(vp.height(), totalFeedHeightDip_)));
            const float thumbY = trackTop + ((std::clamp(effScrollY, minScrollY_, maxScrollY_) - minScrollY_) / scrollRange) * (trackH - thumbH);
            ComPtr<ID2D1SolidColorBrush> sbBr;
            rt->CreateSolidColorBrush(pal.scrollThumb, &sbBr);
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(wDip - 6.0f, thumbY, wDip - 3.0f, thumbY + thumbH), 1.5f, 1.5f),
                sbBr.Get());
        }
    }

    rt->PopAxisAlignedClip();

    // 5. [↓ Live] Jump Pill when scrolled up to read earlier history
    if (!chrome_.jumpLivePillDip.empty() && !locked_) {
        const auto& jr = chrome_.jumpLivePillDip;
        const bool hov = (hoveredControl_ == ui::CaptionControlHit::JumpLivePill);
        ComPtr<ID2D1SolidColorBrush> jBg, jBd, jFg;
        rt->CreateSolidColorBrush(hov ? pal.accentHover : pal.accent, &jBg);
        rt->CreateSolidColorBrush(pal.accentBorder, &jBd);
        rt->CreateSolidColorBrush(pal.onAccent, &jFg);
        D2D1_ROUNDED_RECT jrr = D2D1::RoundedRect(D2D1::RectF(jr.left, jr.top, jr.right, jr.bottom), 11.0f, 11.0f);
        rt->FillRoundedRectangle(jrr, jBg.Get());
        rt->DrawRoundedRectangle(jrr, jBd.Get(), 0.9f);
        drawPillLabel(jr, labels_.jumpLive, jFg.Get());
    }

    rt->SetTransform(D2D1::Matrix3x2F::Identity());

    // 6. Crisp outer border (solid card mode) OR prismatic chamfered frosted-glass bevel rim (transparent hover)
    if (bm > 0.01f) {
        rt->DrawRoundedRectangle(cardRR, bdBr.Get(), 1.0f);
        rt->DrawLine(D2D1::Point2F(ui::kRadiusCard, 1.0f), D2D1::Point2F(wDip - ui::kRadiusCard, 1.0f), specBr.Get(), 0.8f);
    }
    if (glassHover > 0.01f) {
        glassSurface_.drawFrostedGlassRim(rt, cardRR, wDip, hDip, glassHover);
    }

    const BYTE alphaByte = static_cast<BYTE>(std::lround(255.0f * std::max(0.05f, std::min(1.0f, fadeAlpha_))));
    if (!surf_.endDrawToLayeredWindow(hwnd_, { winLeftPx_, winTopPx_ }, alphaByte)) {
        glassSurface_.reset();
        if (!isRetry) {
            logWarn("CaptionWindow: D2DERR_RECREATE_TARGET — recreating surface");
            renderFrame(true);
        }
    }
}

bool CaptionWindow::saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb) const {
    return ui::savePremulDibSnapshotPng(surf_.backBuffer(), path, backdropRgb);
}

} // namespace hoverdict
