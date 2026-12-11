#include "ui/word_locator_internal.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace hoverdict {

namespace {

using namespace locator_detail;

RectI makeSyntheticWordFallbackRect(const CapturedImage& img,
                                    const WordVisualMetrics& metrics,
                                    const WordLocateHint& hint) {
    const float pxScale = std::max(1.0f, img.pixelScale);
    const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f);
    const RectI imgScreenBounds{
        img.screenX,
        img.screenY,
        img.screenX + static_cast<int>(std::lround(static_cast<double>(img.width) / pxScale)),
        img.screenY + static_cast<int>(std::lround(static_cast<double>(img.height) / pxScale))
    };

    const float em = std::max(0.8f, metrics.visualEmWidth);
    int h = static_cast<int>(std::lround(19.0f * dpiScale));
    int top = img.cursorY - h / 2;
    int bot = top + h;
    int w = std::clamp(static_cast<int>(std::lround(em * 13.5f * dpiScale)),
                       static_cast<int>(std::lround(22.0f * dpiScale)),
                       static_cast<int>(std::lround(210.0f * dpiScale)));
    int left = img.cursorX - w / 2;
    int right = left + w;

    if (!hint.knownCharRect.empty()) {
        if (metrics.isSingleCjk()) return hint.knownCharRect;
        h = std::clamp(hint.knownCharRect.height(),
                       static_cast<int>(std::lround(10.0f * dpiScale)),
                       static_cast<int>(std::lround(96.0f * dpiScale)));
        top = hint.knownCharRect.top;
        bot = hint.knownCharRect.bottom;
        w = std::clamp(static_cast<int>(std::lround(em * static_cast<float>(h) * 0.92f)),
                       hint.knownCharRect.width(),
                       static_cast<int>(std::lround(360.0f * dpiScale)));
        const int midX = (hint.knownCharRect.left + hint.knownCharRect.right) / 2;
        left = midX - w / 2;
        right = left + w;
    }

    if (!imgScreenBounds.empty()) {
        left  = std::clamp(left,  imgScreenBounds.left, std::max(imgScreenBounds.left, imgScreenBounds.right - 8));
        top   = std::clamp(top,   imgScreenBounds.top,  std::max(imgScreenBounds.top,  imgScreenBounds.bottom - 8));
        right = std::clamp(right, left + 8, imgScreenBounds.right);
        bot   = std::clamp(bot,   top + 8,  imgScreenBounds.bottom);
    }
    if (right <= left + 4 || bot <= top + 4) return {};
    return { left, top, right, bot };
}

} // namespace

RectI locateWordRectAtCursor(const CapturedImage& img,
                             const std::string& word,
                             const WordLocateHint& hint) {
    if (!img.valid() || word.empty()) return {};

    const WordVisualMetrics metrics = measureWordVisualMetrics(word);
    if (metrics.totalCps <= 0) return {};

    const float pxScale = std::max(1.0f, img.pixelScale);
    const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f);
    const float effScale = dpiScale * pxScale;

    // Fast path: single CJK character with an already pixel-segmented glyph box near cursor.
    if (metrics.isSingleCjk() && !hint.knownCharRect.empty()) {
        const int kw = hint.knownCharRect.width();
        const int kh = hint.knownCharRect.height();
        if (kw >= 6 && kh >= 6 &&
            hint.knownCharRect.contains(img.cursorX, img.cursorY, std::max(16, kw), std::max(14, kh))) {
            return hint.knownCharRect;
        }
    }

    auto fallbackOrEmpty = [&]() -> RectI {
        return hint.allowSyntheticFallback ? makeSyntheticWordFallbackRect(img, metrics, hint) : RectI{};
    };

    const int cx = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
    const int cy = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));
    if (cx < 0 || cy < 0 || cx >= img.width || cy >= img.height) return fallbackOrEmpty();

    const int halfW = static_cast<int>(std::round(
        std::clamp(metrics.visualEmWidth * 36.0f * effScale, 150.0f * effScale, 360.0f * effScale)));
    const int halfH = static_cast<int>(std::round(76.0f * effScale));

    const int x0 = std::max(0, cx - halfW);
    const int y0 = std::max(0, cy - halfH);
    const int x1 = std::min(img.width, cx + halfW);
    const int y1 = std::min(img.height, cy + halfH);
    const int w = x1 - x0;
    const int h = y1 - y0;
    if (w < 12 || h < 10) return fallbackOrEmpty();

    const int lcx = std::clamp(cx - x0, 0, w - 1);
    const int lcy = std::clamp(cy - y0, 0, h - 1);
    const size_t wh = static_cast<size_t>(w) * h;

    std::vector<int> lum(wh), sat(wh);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y0 + y) * img.width + x0) * 4;
        for (int x = 0; x < w; ++x) {
            const int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
            const size_t p = static_cast<size_t>(y) * w + x;
            lum[p] = (r * 77 + g * 150 + b * 29) >> 8;
            sat[p] = std::max({ r, g, b }) - std::min({ r, g, b });
        }
    }

    // Estimate local text background from low-gradient pixels in a focused neighborhood around cursor.
    const int bgRx = std::min(w / 2, static_cast<int>(std::lround(48.0f * effScale)));
    const int bgRy = std::min(h / 2, static_cast<int>(std::lround(24.0f * effScale)));
    const int bgX0 = std::max(1, lcx - bgRx), bgX1 = std::min(w - 1, lcx + bgRx);
    const int bgY0 = std::max(1, lcy - bgRy), bgY1 = std::min(h - 1, lcy + bgRy);

    std::vector<int> bgRs, bgGs, bgBs, allRs, allGs, allBs;
    bgRs.reserve(512); bgGs.reserve(512); bgBs.reserve(512);
    const int bgStep = std::max(1, static_cast<int>(std::lround(pxScale)));
    for (int y = bgY0; y < bgY1; y += bgStep) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y0 + y) * img.width + x0) * 4;
        for (int x = bgX0; x < bgX1; x += bgStep) {
            const size_t p = static_cast<size_t>(y) * w + x;
            const int gx = std::abs(lum[p + 1] - lum[p - 1]);
            const int gy = std::abs(lum[p + static_cast<size_t>(w)] - lum[p - static_cast<size_t>(w)]);
            const int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
            if (gx + gy <= 18) {
                bgRs.push_back(r); bgGs.push_back(g); bgBs.push_back(b);
            }
            allRs.push_back(r); allGs.push_back(g); allBs.push_back(b);
        }
    }
    const bool useLowGrad = (bgRs.size() >= 24);
    const int bgR = computeMedianInt(useLowGrad ? bgRs : allRs);
    const int bgG = computeMedianInt(useLowGrad ? bgGs : allGs);
    const int bgB = computeMedianInt(useLowGrad ? bgBs : allBs);
    const int bgLum = (bgR * 77 + bgG * 150 + bgB * 29) >> 8;
    const int bgSat = std::max({ bgR, bgG, bgB }) - std::min({ bgR, bgG, bgB });

    std::vector<float> distBg(wh), lumDist(wh);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y0 + y) * img.width + x0) * 4;
        for (int x = 0; x < w; ++x) {
            const int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
            const size_t p = static_cast<size_t>(y) * w + x;
            const float dr = static_cast<float>(r - bgR);
            const float dg = static_cast<float>(g - bgG);
            const float db = static_cast<float>(b - bgB);
            distBg[p] = std::sqrt(dr * dr + dg * dg + db * db);
            lumDist[p] = static_cast<float>(std::abs(lum[p] - bgLum));
        }
    }

    // Check local contrast and stylized dark-outlined video/game text right around cursor.
    const int crX = std::min(w / 3, static_cast<int>(std::lround(26.0f * effScale)));
    const int crY = std::min(h / 3, static_cast<int>(std::lround(20.0f * effScale)));
    const int c0x = std::max(0, lcx - crX), c1x = std::min(w, lcx + crX);
    const int c0y = std::max(0, lcy - crY), c1y = std::min(h, lcy + crY);
    int darkCnt = 0, fillCnt = 0, totC = 0;
    float maxL = 0.0f, maxC = 0.0f;
    for (int y = c0y; y < c1y; ++y) {
        for (int x = c0x; x < c1x; ++x) {
            const size_t p = static_cast<size_t>(y) * w + x;
            ++totC;
            if (lumDist[p] > maxL) maxL = lumDist[p];
            if (distBg[p] > maxC) maxC = distBg[p];
            if (lum[p] < 48 && bgLum > 75) ++darkCnt;
            if (lum[p] > 78 && (sat[p] > bgSat + 32 || lum[p] > bgLum + 20) && distBg[p] > 28.0f) ++fillCnt;
        }
    }
    const bool isOutlined = (totC > 0 && darkCnt * 100 >= totC * 8 && fillCnt * 100 >= totC * 8);

    std::vector<float> mask(wh, 0.0f);
    if (isOutlined) {
        for (size_t i = 0; i < wh; ++i) {
            const bool isFill = (lum[i] > 78) && (sat[i] > bgSat + 30 || lum[i] > bgLum + 18) && distBg[i] > 26.0f;
            mask[i] = isFill ? 1.0f : 0.0f;
        }
    } else {
        const bool useLum = (maxL >= 36.0f && maxL >= maxC * 0.45f);
        const auto& srcD = useLum ? lumDist : distBg;
        const float maxD = useLum ? maxL : maxC;
        if (maxD < 24.0f) return fallbackOrEmpty();
        const float lo = std::max(14.0f, maxD * 0.18f);
        const float hi = std::max(lo + 10.0f, maxD * 0.85f);
        const float invSpan = 1.0f / (hi - lo);
        for (size_t i = 0; i < wh; ++i) {
            mask[i] = std::clamp((srcD[i] - lo) * invSpan, 0.0f, 1.0f);
        }
    }

    // 1) Detect horizontal text line band [lineTop..lineBot] without inflating metricLineH into adjacent lines.
    int lineTop = -1, lineBot = -1;
    int metricLineH = 0;
    const bool hasKnown = (!hint.knownCharRect.empty() &&
                           hint.knownCharRect.width() >= 5 && hint.knownCharRect.height() >= 6);
    int kL = 0, kT = 0, kR = 0, kB = 0;
    if (hasKnown) {
        kL = std::clamp(static_cast<int>(std::floor((hint.knownCharRect.left   - img.screenX) * pxScale)) - x0, 0, w - 1);
        kT = std::clamp(static_cast<int>(std::floor((hint.knownCharRect.top    - img.screenY) * pxScale)) - y0, 0, h - 1);
        kR = std::clamp(static_cast<int>(std::ceil ((hint.knownCharRect.right  - img.screenX) * pxScale)) - 1 - x0, kL, w - 1);
        kB = std::clamp(static_cast<int>(std::ceil ((hint.knownCharRect.bottom - img.screenY) * pxScale)) - 1 - y0, kT, h - 1);
        metricLineH = kB - kT + 1;
        const int smallPadY = std::clamp(metricLineH / 10, 1, std::max(2, static_cast<int>(std::lround(3.0f * pxScale))));
        const int tx0 = std::max(0, std::min(kL, lcx) - metricLineH);
        const int tx1 = std::min(w, std::max(kR + 1, lcx + 1) + metricLineH);
        auto rowHasInk = [&](int ry) -> bool {
            float s = 0.0f;
            for (int x = tx0; x < tx1; ++x) {
                const float v = mask[static_cast<size_t>(ry) * w + x];
                if (v > 0.25f) s += v;
            }
            return s > 0.45f;
        };
        lineTop = kT;
        lineBot = kB;
        for (int y = kT - 1, gap = 0; y >= std::max(0, kT - smallPadY); --y) {
            if (rowHasInk(y)) { lineTop = y; gap = 0; }
            else if (++gap >= 2) break;
        }
        for (int y = kB + 1, gap = 0; y <= std::min(h - 1, kB + smallPadY); ++y) {
            if (rowHasInk(y)) { lineBot = y; gap = 0; }
            else if (++gap >= 2) break;
        }
    } else {
        const int stripRx = std::min(w / 2, static_cast<int>(std::lround(32.0f * effScale)));
        const int tx0 = std::max(0, lcx - stripRx);
        const int tx1 = std::min(w, lcx + stripRx);
        const int stripW = std::max(1, tx1 - tx0);

        std::vector<float> rowSum(static_cast<size_t>(h), 0.0f);
        std::vector<float> rowFrac(static_cast<size_t>(h), 0.0f);
        for (int y = 0; y < h; ++y) {
            float s = 0.0f;
            int cnt = 0;
            for (int x = tx0; x < tx1; ++x) {
                const float v = mask[static_cast<size_t>(y) * w + x];
                if (v > 0.25f) { s += v; ++cnt; }
            }
            rowSum[static_cast<size_t>(y)] = s;
            rowFrac[static_cast<size_t>(y)] = static_cast<float>(cnt) / static_cast<float>(stripW);
        }
        for (int y = 0; y < h; ++y) {
            if (rowFrac[static_cast<size_t>(y)] > 0.88f) {
                const float up = (y >= 2) ? rowFrac[static_cast<size_t>(y - 2)] : 0.0f;
                const float dn = (y + 2 < h) ? rowFrac[static_cast<size_t>(y + 2)] : 0.0f;
                if (up < 0.25f || dn < 0.25f) rowSum[static_cast<size_t>(y)] = 0.0f;
            }
        }

        const int seedRadiusY = static_cast<int>(std::lround(14.0f * effScale));
        int seedY = -1;
        int bestDistY = seedRadiusY + 1;
        for (int dy = -seedRadiusY; dy <= seedRadiusY; ++dy) {
            const int yy = lcy + dy;
            if (yy < 0 || yy >= h) continue;
            if (rowSum[static_cast<size_t>(yy)] > 0.75f && std::abs(dy) < bestDistY) {
                bestDistY = std::abs(dy);
                seedY = yy;
            }
        }
        if (seedY < 0) return fallbackOrEmpty();

        float peakRow = rowSum[static_cast<size_t>(seedY)];
        for (int yy = std::max(0, seedY - 8); yy <= std::min(h - 1, seedY + 8); ++yy) {
            peakRow = std::max(peakRow, rowSum[static_cast<size_t>(yy)]);
        }
        const float rThresh = isOutlined ? 1.5f : std::max(0.45f, peakRow * 0.08f);
        const int gAllow = isOutlined
            ? std::clamp(static_cast<int>(std::lround(3.5f * effScale)), 3, 6)
            : std::clamp(static_cast<int>(std::lround(2.0f * pxScale)), 2, 4);

        lineTop = seedY;
        lineBot = seedY;
        for (int y = seedY - 1, gap = 0; y >= 0; --y) {
            if (rowSum[static_cast<size_t>(y)] >= rThresh) { lineTop = y; gap = 0; }
            else if (++gap > gAllow) break;
        }
        for (int y = seedY + 1, gap = 0; y < h; ++y) {
            if (rowSum[static_cast<size_t>(y)] >= rThresh) { lineBot = y; gap = 0; }
            else if (++gap > gAllow) break;
        }
        metricLineH = lineBot - lineTop + 1;
    }

    const int lineH = lineBot - lineTop + 1;
    const int minLineH = std::max(6, static_cast<int>(std::lround(6.0f * pxScale)));
    const int maxLineH = static_cast<int>(std::lround(96.0f * effScale));
    if (lineH < minLineH || lineH > maxLineH) return fallbackOrEmpty();

    // 2) Column projection along [lineTop..lineBot], masking out vertical UI dividers / button borders.
    std::vector<float> colSum(static_cast<size_t>(w), 0.0f);
    const int wallExt = std::max(4, static_cast<int>(std::lround(metricLineH * 0.55f)));
    for (int x = 0; x < w; ++x) {
        int aboveInk = 0, belowInk = 0;
        const int a0 = std::max(0, lineTop - wallExt);
        for (int y = a0; y < lineTop; ++y) {
            if (mask[static_cast<size_t>(y) * w + x] > 0.35f) ++aboveInk;
        }
        const int b1 = std::min(h, lineBot + 1 + wallExt);
        for (int y = lineBot + 1; y < b1; ++y) {
            if (mask[static_cast<size_t>(y) * w + x] > 0.35f) ++belowInk;
        }
        const bool isVerticalWall =
            (lineTop - a0 >= 4 && aboveInk * 10 >= (lineTop - a0) * 8) ||
            (b1 - (lineBot + 1) >= 4 && belowInk * 10 >= (b1 - (lineBot + 1)) * 8);
        if (isVerticalWall) continue;

        float s = 0.0f;
        for (int y = lineTop; y <= lineBot; ++y) {
            const float v = mask[static_cast<size_t>(y) * w + x];
            if (v > 0.22f) s += v;
        }
        colSum[static_cast<size_t>(x)] = s;
    }

    float maxColNear = 0.0f;
    const int nearRx = std::min(w / 2, std::max(metricLineH * 2, static_cast<int>(std::lround(36.0f * effScale))));
    for (int x = std::max(0, lcx - nearRx); x < std::min(w, lcx + nearRx); ++x) {
        maxColNear = std::max(maxColNear, colSum[static_cast<size_t>(x)]);
    }
    if (maxColNear < 0.8f) return fallbackOrEmpty();
    const float colThresh = std::max(0.35f, maxColNear * 0.08f);

    // 3) Compute calibrated expected word width, OCR line-box guidance, and known-text anchor projection.
    const float fontEmPx = static_cast<float>(metricLineH);
    const std::string& anchorStr = !hint.knownText.empty() ? hint.knownText : hint.anchoredSubChar;

    float estPxPerEm = fontEmPx;
    if (hasKnown && !anchorStr.empty()) {
        const float aEm = estimateWordVisualEmWidth(anchorStr);
        if (aEm >= 1.35f) {
            estPxPerEm = std::clamp(static_cast<float>(kR - kL + 1) / aEm, fontEmPx * 0.55f, fontEmPx * 1.55f);
        }
    }
    const float expectedW = estPxPerEm * std::max(0.65f, metrics.visualEmWidth);
    const int lineHScreen = std::max(6, static_cast<int>(std::lround(static_cast<float>(metricLineH) / pxScale)));

    const OcrLineGuidance ocrGuide = analyzeOcrLineHints(
        word, hint, img.cursorX, img.cursorY, expectedW / pxScale, lineHScreen);

    int boundL = 0;
    int boundR = w - 1;
    if (ocrGuide.hasHardLeft) {
        boundL = std::clamp(static_cast<int>(std::floor((ocrGuide.hardLeftScreen - img.screenX) * pxScale)) - x0, 0, w - 1);
        // If a punctuation-trimmed neighbor box sliced straight through a glyph, step right to its trailing valley.
        if (ocrGuide.leftFromTrimmedPunct && boundL > 0 &&
            colSum[static_cast<size_t>(boundL)] > colThresh && colSum[static_cast<size_t>(boundL - 1)] > colThresh) {
            const int lim = std::min(w - 1, boundL + std::max(4, metricLineH));
            int p = boundL;
            while (p < lim && colSum[static_cast<size_t>(p)] > colThresh) ++p;
            if (p < lim && colSum[static_cast<size_t>(p)] <= colThresh) boundL = p;
        }
    }
    if (ocrGuide.hasHardRight) {
        boundR = std::clamp(static_cast<int>(std::ceil((ocrGuide.hardRightScreen - img.screenX) * pxScale)) - 1 - x0, boundL, w - 1);
        // If a punctuation-trimmed neighbor box (e.g. merged "《的") sliced into '的', step left to the valley before '的'.
        if (ocrGuide.rightFromTrimmedPunct && boundR + 1 < w &&
            colSum[static_cast<size_t>(boundR)] > colThresh && colSum[static_cast<size_t>(boundR + 1)] > colThresh) {
            const int lim = std::max(boundL, boundR - std::max(4, metricLineH));
            int p = boundR;
            while (p > lim && colSum[static_cast<size_t>(p)] > colThresh) --p;
            if (p > lim && colSum[static_cast<size_t>(p)] <= colThresh) boundR = p;
        }
    }

    const AnchorProjection anchorProj = hasKnown
        ? computeAnchorProjection(metrics, anchorStr, kL, kR, lcx, fontEmPx, boundL, boundR, colSum, colThresh)
        : AnchorProjection{};

    // 4) Segment horizontal word span [bx0..bx1] in priority order:
    //    (a) Exact contiguous OCR line-box match
    //    (b) Two-sided verified sentence-context bracket from OCR neighbor boxes
    //    (c) Known-text calibrated anchor projection snapped to column valleys / word gaps
    //    (d) Script-aware pixel segmentation inside [boundL..boundR] with oversized-cluster splitting
    int bx0 = -1, bx1 = -1;
    bool fromVerifiedOcrBounds = false;

    if (ocrGuide.hasExactRect) {
        int exL = std::clamp(static_cast<int>(std::floor((ocrGuide.exactScreenRect.left - img.screenX) * pxScale)) - x0, 0, w - 1);
        int exR = std::clamp(static_cast<int>(std::ceil((ocrGuide.exactScreenRect.right - img.screenX) * pxScale)) - 1 - x0, exL, w - 1);
        int tL = exL, tR = exR;
        trimEdgeInk(colSum, colThresh * 0.5f, tL, tR);
        if (tR > tL + 2 && (tR - tL + 1) * 100 >= (exR - exL + 1) * 65) {
            bx0 = tL;
            bx1 = tR;
        } else {
            bx0 = exL;
            bx1 = exR;
        }
        fromVerifiedOcrBounds = true;
    } else if (ocrGuide.hasHardLeft && ocrGuide.hasHardRight && boundR > boundL + 2) {
        bx0 = boundL;
        bx1 = boundR;
        trimEdgeInk(colSum, colThresh * 0.5f, bx0, bx1);
        if (anchorProj.valid && anchorProj.lockLeft && kL > bx0 &&
            (kL - bx0) <= static_cast<int>(std::lround(fontEmPx * 0.85f))) {
            int tL = std::clamp(kL, bx0, bx1);
            trimEdgeInk(colSum, colThresh * 0.5f, tL, bx1);
            if (bx1 > tL + 2) bx0 = tL;
        }
        if (anchorProj.valid && anchorProj.lockRight && kR < bx1 &&
            (bx1 - kR) <= static_cast<int>(std::lround(fontEmPx * 0.85f))) {
            int tR = std::clamp(kR, bx0, bx1);
            trimEdgeInk(colSum, colThresh * 0.5f, bx0, tR);
            if (tR > bx0 + 2) bx1 = tR;
        }
        fromVerifiedOcrBounds = true;
    } else if (anchorProj.valid) {
        const int runGapMax = metrics.isCjkDominant()
            ? std::max(4, static_cast<int>(std::lround(fontEmPx * 0.48f)))
            : (metrics.spaceCount > 0
                ? std::max(6, static_cast<int>(std::lround(fontEmPx * 0.95f)))
                : std::max(4, static_cast<int>(std::lround(fontEmPx * 0.34f))));

        int seedX = std::clamp((kL + kR) / 2, boundL, boundR);
        if (colSum[static_cast<size_t>(seedX)] <= colThresh) {
            for (int d = 1; d <= std::max(metricLineH, kR - kL + 1); ++d) {
                if (seedX - d >= boundL && colSum[static_cast<size_t>(seedX - d)] > colThresh) { seedX -= d; break; }
                if (seedX + d <= boundR && colSum[static_cast<size_t>(seedX + d)] > colThresh) { seedX += d; break; }
            }
        }
        int runL = std::clamp(kL, boundL, boundR);
        int runR = std::clamp(kR, boundL, boundR);
        if (colSum[static_cast<size_t>(seedX)] > colThresh) {
            runL = seedX;
            runR = seedX;
            for (int x = seedX - 1, gap = 0; x >= boundL; --x) {
                if (colSum[static_cast<size_t>(x)] > colThresh) { runL = x; gap = 0; }
                else if (++gap > runGapMax) break;
            }
            for (int x = seedX + 1, gap = 0; x <= boundR; ++x) {
                if (colSum[static_cast<size_t>(x)] > colThresh) { runR = x; gap = 0; }
                else if (++gap > runGapMax) break;
            }
        }

        const int snapRad = std::clamp(
            static_cast<int>(std::lround(anchorProj.pxPerEm * (metrics.isCjkDominant() ? 0.36f : 0.52f))),
            3, std::max(6, static_cast<int>(std::lround(expectedW * 0.28f))));
        const int wordSpaceMin = std::max(static_cast<int>(std::lround(2.5f * pxScale)),
                                          static_cast<int>(std::lround(fontEmPx * 0.22f)));

        auto findNearbyWordGapEdge = [&](int predX, int anchorEdge, int minX, int maxX, bool wantLeftEdge) -> int {
            if (metrics.isCjkDominant() || metrics.spaceCount > 0) return -1;
            const float extPx = static_cast<float>(std::abs(predX - anchorEdge));
            const int srByExt = std::max(snapRad, static_cast<int>(std::lround(extPx * 0.42f)));
            const int sr = std::clamp(std::min(static_cast<int>(std::lround(expectedW * 0.32f)), srByExt),
                                      snapRad, static_cast<int>(std::lround(fontEmPx * 2.2f)));
            const float gapThresh = std::min(colThresh, 0.45f);
            const int lo = std::max(boundL, std::min(minX, predX - sr) - (wantLeftEdge ? 1 : 0));
            const int hi = std::min(boundR, std::max(maxX, predX + sr) + (wantLeftEdge ? 0 : 1));
            int bestEdge = -1;
            int bestDist = sr + 1;
            for (int x = lo; x <= hi; ) {
                if (colSum[static_cast<size_t>(x)] > gapThresh) { ++x; continue; }
                int gL = x;
                while (x <= hi && colSum[static_cast<size_t>(x)] <= gapThresh) ++x;
                int gR = x - 1;
                int fullL = gL, fullR = gR;
                while (fullL > boundL && colSum[static_cast<size_t>(fullL - 1)] <= gapThresh) --fullL;
                while (fullR < boundR && colSum[static_cast<size_t>(fullR + 1)] <= gapThresh) ++fullR;
                if (fullR - fullL + 1 >= wordSpaceMin) {
                    const int edge = wantLeftEdge ? (fullR + 1) : (fullL - 1);
                    const int d = std::abs(edge - predX);
                    if (edge >= minX && edge <= maxX && d < bestDist) {
                        bestDist = d;
                        bestEdge = edge;
                    }
                }
            }
            return bestEdge;
        };

        if (anchorProj.lockLeft) {
            bx0 = std::clamp(kL, boundL, boundR);
            const int contMax = std::max(boundL, bx0 - std::max(2, static_cast<int>(std::lround(2.0f * pxScale))));
            while (bx0 > contMax && colSum[static_cast<size_t>(bx0 - 1)] > colThresh) --bx0;
        } else {
            const int minL = std::max(boundL, runL);
            const int maxL = anchorProj.isShrink ? std::clamp(kR, minL, boundR) : std::clamp(kL, minL, boundR);
            const int targetL = std::clamp(anchorProj.predL, minL, maxL);
            if (!anchorProj.isShrink && targetL <= runL + 2) {
                bx0 = runL;
            } else {
                const int gapEdge = findNearbyWordGapEdge(targetL, kL, minL, maxL, true);
                bx0 = (gapEdge >= 0) ? gapEdge : snapToColValley(colSum, colThresh, targetL, minL, maxL, snapRad);
            }
        }

        if (anchorProj.lockRight) {
            bx1 = std::clamp(kR, std::max(boundL, bx0), boundR);
            const int contMax = std::min(boundR, bx1 + std::max(2, static_cast<int>(std::lround(2.0f * pxScale))));
            while (bx1 < contMax && colSum[static_cast<size_t>(bx1 + 1)] > colThresh) ++bx1;
        } else {
            const int maxR = std::min(boundR, runR);
            const int minR = anchorProj.isShrink ? std::clamp(bx0 + 2, boundL, maxR) : std::clamp(kR, boundL, maxR);
            const int targetR = std::clamp(anchorProj.predR, minR, maxR);
            if (!anchorProj.isShrink && targetR >= runR - 2) {
                bx1 = runR;
            } else {
                const int gapEdge = findNearbyWordGapEdge(targetR, kR, minR, maxR, false);
                bx1 = (gapEdge >= 0) ? gapEdge : snapToColValley(colSum, colThresh, targetR, minR, maxR, snapRad);
            }
        }
        trimEdgeInk(colSum, colThresh * 0.5f, bx0, bx1);
    } else if (metrics.isCjkDominant()) {
        const int runGapMax = std::max(4, static_cast<int>(std::lround(fontEmPx * 0.45f)));
        int seedX = std::clamp(lcx, boundL, boundR);
        if (colSum[static_cast<size_t>(seedX)] <= colThresh) {
            int bestD = metricLineH + 1;
            for (int dx = -metricLineH; dx <= metricLineH; ++dx) {
                const int xx = seedX + dx;
                if (xx >= boundL && xx <= boundR && colSum[static_cast<size_t>(xx)] > colThresh && std::abs(dx) < bestD) {
                    bestD = std::abs(dx);
                    seedX = xx;
                }
            }
        }
        if (colSum[static_cast<size_t>(seedX)] <= colThresh) return fallbackOrEmpty();

        int runL = seedX, runR = seedX;
        for (int x = seedX - 1, gap = 0; x >= boundL; --x) {
            if (colSum[static_cast<size_t>(x)] > colThresh) { runL = x; gap = 0; }
            else if (++gap > runGapMax) break;
        }
        for (int x = seedX + 1, gap = 0; x <= boundR; ++x) {
            if (colSum[static_cast<size_t>(x)] > colThresh) { runR = x; gap = 0; }
            else if (++gap > runGapMax) break;
        }
        const int runW = runR - runL + 1;
        const float charW = hasKnown
            ? std::clamp(static_cast<float>(kR - kL + 1), fontEmPx * 0.65f, fontEmPx * 1.30f)
            : (fontEmPx * 0.96f);
        const float cjkExpW = static_cast<float>(metrics.totalCps) * charW +
                              static_cast<float>(std::max(0, metrics.totalCps - 1)) * (fontEmPx * 0.08f);

        if (metrics.totalCps >= 2 && runW >= static_cast<int>(cjkExpW * 0.72f) &&
            runW <= static_cast<int>(cjkExpW * 1.38f)) {
            bx0 = runL;
            bx1 = runR;
        } else {
            const int charL = hasKnown ? std::clamp(kL, runL, runR)
                                       : std::max(runL, lcx - static_cast<int>(std::lround(charW * 0.5f)));
            const int charR = hasKnown ? std::clamp(kR, charL, runR)
                                       : std::min(runR, charL + static_cast<int>(std::lround(charW)) - 1);
            int targetL = charL;
            int targetR = charR;
            if (metrics.totalCps >= 2) {
                const int halfSpan = static_cast<int>(std::lround(cjkExpW * 0.5f));
                const int mid = (charL + charR) / 2;
                targetL = mid - halfSpan;
                targetR = targetL + static_cast<int>(std::lround(cjkExpW)) - 1;
                if (targetL < runL) { targetR += (runL - targetL); targetL = runL; }
                if (targetR > runR) { targetL -= (targetR - runR); targetR = runR; }
                targetL = std::clamp(targetL, runL, runR);
                targetR = std::clamp(targetR, targetL, runR);
            }
            const int snapRad = std::max(3, static_cast<int>(std::lround(charW * 0.30f)));
            bx0 = (targetL <= runL + 2) ? runL : snapToColValley(colSum, colThresh, targetL, runL, std::max(runL, charL), snapRad);
            bx1 = (targetR >= runR - 2) ? runR : snapToColValley(colSum, colThresh, targetR, std::min(runR, charR), runR, snapRad);
            trimEdgeInk(colSum, colThresh * 0.5f, bx0, bx1);
        }
    } else {
        struct ColSpan { int l; int r; };
        std::vector<ColSpan> strokes;
        for (int x = boundL; x <= boundR; ) {
            if (colSum[static_cast<size_t>(x)] <= colThresh) { ++x; continue; }
            int sL = x;
            while (x <= boundR && colSum[static_cast<size_t>(x)] > colThresh) ++x;
            strokes.push_back({ sL, x - 1 });
        }
        if (strokes.empty()) return fallbackOrEmpty();

        const int intraGap = std::max(static_cast<int>(std::lround(1.6f * pxScale)),
                                      static_cast<int>(std::lround(fontEmPx * 0.16f)));
        std::vector<ColSpan> clusters;
        for (const auto& st : strokes) {
            if (!clusters.empty() && (st.l - clusters.back().r - 1) <= intraGap) {
                clusters.back().r = st.r;
            } else {
                clusters.push_back(st);
            }
        }

        const int clampedLcx = std::clamp(lcx, boundL, boundR);
        int seedIdx = -1;
        int bestDist = std::max(static_cast<int>(std::lround(8.0f * effScale)), metricLineH);
        for (int i = 0; i < static_cast<int>(clusters.size()); ++i) {
            const int d = (clampedLcx < clusters[static_cast<size_t>(i)].l) ? (clusters[static_cast<size_t>(i)].l - clampedLcx)
                        : ((clampedLcx > clusters[static_cast<size_t>(i)].r) ? (clampedLcx - clusters[static_cast<size_t>(i)].r) : 0);
            if (d < bestDist) { bestDist = d; seedIdx = i; }
        }
        if (seedIdx < 0) return fallbackOrEmpty();

        int spanStart = seedIdx;
        int spanEnd = seedIdx;
        if (metrics.spaceCount > 0) {
            const int maxSpaceGap = std::max(static_cast<int>(std::lround(6.0f * pxScale)),
                                             static_cast<int>(std::lround(fontEmPx * 0.90f)));
            const int wantTokens = metrics.spaceCount + 1;
            float bestErr = 1e18f;
            for (int a = std::max(0, seedIdx - metrics.spaceCount); a <= seedIdx; ++a) {
                const int bMax = std::min(static_cast<int>(clusters.size()) - 1, a + wantTokens - 1);
                for (int b = seedIdx; b <= bMax; ++b) {
                    bool gapsOk = true;
                    for (int k = a; k < b; ++k) {
                        if (clusters[static_cast<size_t>(k + 1)].l - clusters[static_cast<size_t>(k)].r - 1 > maxSpaceGap) {
                            gapsOk = false;
                            break;
                        }
                    }
                    if (!gapsOk) continue;
                    const float spanW = static_cast<float>(clusters[static_cast<size_t>(b)].r - clusters[static_cast<size_t>(a)].l + 1);
                    const float err = std::fabs(spanW - expectedW) +
                                      static_cast<float>(std::abs((b - a + 1) - wantTokens)) * (fontEmPx * 0.6f);
                    if (err < bestErr) { bestErr = err; spanStart = a; spanEnd = b; }
                }
            }
            bx0 = clusters[static_cast<size_t>(spanStart)].l;
            bx1 = clusters[static_cast<size_t>(spanEnd)].r;
        } else {
            const int curW = clusters[static_cast<size_t>(seedIdx)].r - clusters[static_cast<size_t>(seedIdx)].l + 1;
            if (static_cast<float>(curW) < expectedW * 0.52f && metrics.totalCps >= 2) {
                const int trackGapMax = std::max(static_cast<int>(std::lround(4.0f * pxScale)),
                                                 static_cast<int>(std::lround(fontEmPx * 0.55f)));
                const float capW = expectedW * 1.30f;
                int maxMergedGap = intraGap;
                for (;;) {
                    const int curSpanW = clusters[static_cast<size_t>(spanEnd)].r - clusters[static_cast<size_t>(spanStart)].l + 1;
                    const int gapL = (spanStart > 0)
                        ? (clusters[static_cast<size_t>(spanStart)].l - clusters[static_cast<size_t>(spanStart - 1)].r - 1) : 99999;
                    const int gapR = (spanEnd + 1 < static_cast<int>(clusters.size()))
                        ? (clusters[static_cast<size_t>(spanEnd + 1)].l - clusters[static_cast<size_t>(spanEnd)].r - 1) : 99999;
                    const int nextGap = std::min(gapL, gapR);
                    if (static_cast<float>(curSpanW) >= expectedW * 0.85f &&
                        (nextGap > maxMergedGap + 1 || static_cast<float>(curSpanW) >= expectedW * 1.15f)) {
                        break;
                    }
                    const bool canL = (gapL <= trackGapMax) &&
                        static_cast<float>(clusters[static_cast<size_t>(spanEnd)].r - clusters[static_cast<size_t>(spanStart - 1)].l + 1) <= capW;
                    const bool canR = (gapR <= trackGapMax) &&
                        static_cast<float>(clusters[static_cast<size_t>(spanEnd + 1)].r - clusters[static_cast<size_t>(spanStart)].l + 1) <= capW;
                    if (!canL && !canR) break;
                    if (canL && (!canR || gapL <= gapR)) { maxMergedGap = std::max(maxMergedGap, gapL); --spanStart; }
                    else { maxMergedGap = std::max(maxMergedGap, gapR); ++spanEnd; }
                }
            }
            bx0 = clusters[static_cast<size_t>(spanStart)].l;
            bx1 = clusters[static_cast<size_t>(spanEnd)].r;

            // Oversized cluster guard: splits fused tight-spaced words or unspaced CJK+Latin runs.
            const int clustW = bx1 - bx0 + 1;
            if (static_cast<float>(clustW) > expectedW * 1.45f) {
                std::vector<ColSpan> innerStrokes;
                for (const auto& st : strokes) {
                    if (st.l >= bx0 && st.r <= bx1) innerStrokes.push_back(st);
                }
                std::vector<int> innerGaps;
                for (size_t i = 1; i < innerStrokes.size(); ++i) {
                    innerGaps.push_back(innerStrokes[i].l - innerStrokes[i - 1].r - 1);
                }

                bool splitOk = false;
                if (!innerGaps.empty()) {
                    std::vector<int> sortedGaps = innerGaps;
                    const int medGap = computeMedianInt(sortedGaps);
                    const int maxGap = *std::max_element(innerGaps.begin(), innerGaps.end());
                    const int minSplitGap = std::max(medGap + 2, static_cast<int>(std::lround(1.8f * pxScale)));
                    if (maxGap >= minSplitGap) {
                        for (int thr = maxGap; thr >= minSplitGap; --thr) {
                            int segL = innerStrokes.front().l, segR = innerStrokes.front().r;
                            bool foundSeg = false;
                            size_t segStartIdx = 0;
                            for (size_t i = 0; i < innerStrokes.size(); ++i) {
                                const bool breaksAfter = (i + 1 == innerStrokes.size()) || (innerGaps[i] >= thr);
                                if (breaksAfter) {
                                    const int sL = innerStrokes[segStartIdx].l;
                                    const int sR = innerStrokes[i].r;
                                    if (clampedLcx >= sL - thr && clampedLcx <= sR + thr) {
                                        segL = sL; segR = sR; foundSeg = true; break;
                                    }
                                    segStartIdx = i + 1;
                                }
                            }
                            if (foundSeg) {
                                const float sw = static_cast<float>(segR - segL + 1);
                                if (sw >= expectedW * 0.50f && sw <= expectedW * 1.55f) {
                                    bx0 = segL;
                                    bx1 = segR;
                                    splitOk = true;
                                    break;
                                }
                            }
                        }
                    }
                }

                if (!splitOk && static_cast<float>(clustW) > std::max(expectedW * 1.62f, fontEmPx * 2.6f)) {
                    const int clustL = bx0, clustR = bx1;
                    const int wantW = std::max(8, static_cast<int>(std::lround(expectedW)));
                    int targetL = clampedLcx - wantW / 2;
                    int targetR = targetL + wantW - 1;
                    if (ocrGuide.hasHardLeft && !ocrGuide.hasHardRight) {
                        targetL = clustL;
                        targetR = std::min(clustR, targetL + wantW - 1);
                    } else if (ocrGuide.hasHardRight && !ocrGuide.hasHardLeft) {
                        targetR = clustR;
                        targetL = std::max(clustL, targetR - wantW + 1);
                    } else {
                        if (targetL < clustL) { targetR += (clustL - targetL); targetL = clustL; }
                        if (targetR > clustR) { targetL -= (targetR - clustR); targetR = clustR; }
                        targetL = std::clamp(targetL, clustL, clustR);
                        targetR = std::clamp(targetR, targetL, clustR);
                    }
                    const int snapRad = std::clamp(static_cast<int>(std::lround(fontEmPx * 0.55f)),
                                                   4, std::max(6, wantW / 4));
                    bx0 = (targetL <= clustL + 2) ? clustL
                                                  : snapToColValley(colSum, colThresh, targetL, clustL, std::max(clustL, clampedLcx), snapRad);
                    bx1 = (targetR >= clustR - 2) ? clustR
                                                  : snapToColValley(colSum, colThresh, targetR, std::min(clustR, clampedLcx), clustR, snapRad);
                    trimEdgeInk(colSum, colThresh * 0.5f, bx0, bx1);
                }
            }
        }
    }

    if (bx0 < 0 || bx1 <= bx0 + 2) return fallbackOrEmpty();

    // 5) Tighten vertical bounds strictly inside [bx0..bx1] (preserving umlauts/diacritics, never crossing line gaps).
    int by0 = lineTop;
    int by1 = lineBot;
    const int diacriticGap = std::max(2, static_cast<int>(std::lround(3.0f * pxScale)));
    const int scanTop = std::max(0, lineTop - diacriticGap);
    const int scanBot = std::min(h - 1, lineBot + diacriticGap);
    const int spanCols = bx1 - bx0 + 1;
    auto spanRowInk = [&](int y) -> float {
        float s = 0.0f;
        int cnt = 0;
        for (int x = bx0; x <= bx1; ++x) {
            const float v = mask[static_cast<size_t>(y) * w + x];
            if (v > 0.25f) { s += v; ++cnt; }
        }
        if ((y < lineTop || y > lineBot) && spanCols >= 12 && cnt * 100 >= spanCols * 88) return 0.0f;
        return s;
    };

    int tightTop = -1, tightBot = -1;
    for (int y = lineTop; y <= lineBot; ++y) {
        if (spanRowInk(y) > 0.35f) {
            if (tightTop < 0) tightTop = y;
            tightBot = y;
        }
    }
    if (tightTop >= 0 && tightBot > tightTop + 3) {
        const int maxDiacGap = std::max(2, static_cast<int>(std::lround(2.0f * pxScale)));
        for (int y = tightTop - 1, gap = 0; y >= scanTop; --y) {
            if (spanRowInk(y) > 0.35f) { tightTop = y; gap = 0; }
            else if (++gap > maxDiacGap) break;
        }
        for (int y = tightBot + 1, gap = 0; y <= scanBot; ++y) {
            if (spanRowInk(y) > 0.35f) { tightBot = y; gap = 0; }
            else if (++gap > maxDiacGap) break;
        }
        by0 = tightTop;
        by1 = tightBot;
    }

    // 6) Convert back to screen coordinates and validate proportional & spatial guardrails.
    RectI out{
        img.screenX + static_cast<int>(std::floor(static_cast<double>(x0 + bx0) / pxScale)),
        img.screenY + static_cast<int>(std::floor(static_cast<double>(y0 + by0) / pxScale)),
        img.screenX + static_cast<int>(std::ceil(static_cast<double>(x0 + bx1 + 1) / pxScale)),
        img.screenY + static_cast<int>(std::ceil(static_cast<double>(y0 + by1 + 1) / pxScale))
    };
    const float outWDip = static_cast<float>(out.width()) / dpiScale;
    const float outHDip = static_cast<float>(out.height()) / dpiScale;
    if (outWDip < 6.0f || outWDip > 520.0f || outHDip < 7.0f || outHDip > 120.0f) {
        return fallbackOrEmpty();
    }
    if (!fromVerifiedOcrBounds) {
        const float maxAllowedPx = std::max(expectedW * 1.95f, fontEmPx * 2.8f);
        if (static_cast<float>(bx1 - bx0 + 1) > maxAllowedPx) {
            return fallbackOrEmpty();
        }
    }
    const bool nearCursor = out.contains(img.cursorX, img.cursorY,
                                         std::max(14, out.width() / 2), std::max(12, out.height() / 2));
    const bool overlapsKnown = hasKnown &&
        out.right >= hint.knownCharRect.left - 4 && out.left <= hint.knownCharRect.right + 4 &&
        out.bottom >= hint.knownCharRect.top - 6 && out.top <= hint.knownCharRect.bottom + 6;
    if (!nearCursor && !overlapsKnown) {
        return fallbackOrEmpty();
    }
    return out;
}

} // namespace hoverdict
