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

    // 1) Detect horizontal text line band [lineTop..lineBot] capturing full ascenders/descenders
    //    on the current line without bleeding across inter-line whitespace gaps.
    auto measureRowProfile = [&](int rx0, int rx1) -> std::vector<float> {
        const int sw = std::max(1, rx1 - rx0);
        std::vector<float> rSum(static_cast<size_t>(h), 0.0f);
        std::vector<float> rFrac(static_cast<size_t>(h), 0.0f);
        for (int y = 0; y < h; ++y) {
            float s = 0.0f;
            int cnt = 0;
            for (int x = rx0; x < rx1; ++x) {
                const float v = mask[static_cast<size_t>(y) * w + x];
                if (v > 0.25f) { s += v; ++cnt; }
            }
            rSum[static_cast<size_t>(y)] = s;
            rFrac[static_cast<size_t>(y)] = static_cast<float>(cnt) / static_cast<float>(sw);
        }
        for (int y = 0; y < h; ++y) {
            if (rFrac[static_cast<size_t>(y)] > 0.88f) {
                const float up = (y >= 2) ? rFrac[static_cast<size_t>(y - 2)] : 0.0f;
                const float dn = (y + 2 < h) ? rFrac[static_cast<size_t>(y + 2)] : 0.0f;
                if (up < 0.25f || dn < 0.25f) rSum[static_cast<size_t>(y)] = 0.0f;
            }
        }
        return rSum;
    };

    int lineTop = -1, lineBot = -1;
    int metricLineH = 0;
    bool lineIsFlatXHeight = false;
    const bool hasKnown = (!hint.knownCharRect.empty() &&
                           hint.knownCharRect.width() >= 5 && hint.knownCharRect.height() >= 6);
    int kL = 0, kT = 0, kR = 0, kB = 0;
    if (hasKnown) {
        kL = std::clamp(static_cast<int>(std::floor((hint.knownCharRect.left   - img.screenX) * pxScale)) - x0, 0, w - 1);
        kT = std::clamp(static_cast<int>(std::floor((hint.knownCharRect.top    - img.screenY) * pxScale)) - y0, 0, h - 1);
        kR = std::clamp(static_cast<int>(std::ceil ((hint.knownCharRect.right  - img.screenX) * pxScale)) - 1 - x0, kL, w - 1);
        kB = std::clamp(static_cast<int>(std::ceil ((hint.knownCharRect.bottom - img.screenY) * pxScale)) - 1 - y0, kT, h - 1);
        const int kH = kB - kT + 1;
        const int expandStrip = std::max(kH * 3, static_cast<int>(std::lround(72.0f * effScale)));
        const int tx0 = std::max(0, std::min(kL, lcx) - expandStrip);
        const int tx1 = std::min(w, std::max(kR + 1, lcx + 1) + expandStrip);
        const std::vector<float> rowSum = measureRowProfile(tx0, tx1);

        // Expand outward from [kT..kB] to recover ascenders/descenders when OCR returned an x-height fragment
        // (e.g. "ene" or "cozum"), stopping immediately at any inter-line gap (>= gAllow blank rows).
        const int maxExpY = std::clamp(static_cast<int>(std::lround(kH * 0.65f)),
                                       std::max(4, static_cast<int>(std::lround(4.0f * effScale))),
                                       std::max(10, static_cast<int>(std::lround(20.0f * effScale))));
        const int gAllow = std::clamp(static_cast<int>(std::lround(1.5f * effScale)), 1, 3);
        lineTop = kT;
        lineBot = kB;
        for (int y = kT - 1, gap = 0; y >= std::max(0, kT - maxExpY); --y) {
            if (rowSum[static_cast<size_t>(y)] > 0.45f) { lineTop = y; gap = 0; }
            else if (++gap > gAllow) break;
        }
        for (int y = kB + 1, gap = 0; y <= std::min(h - 1, kB + maxExpY); ++y) {
            if (rowSum[static_cast<size_t>(y)] > 0.45f) { lineBot = y; gap = 0; }
            else if (++gap > gAllow) break;
        }
        metricLineH = lineBot - lineTop + 1;
    } else {
        const int stripRx = std::min(w / 2, static_cast<int>(std::lround(32.0f * effScale)));
        const int tx0 = std::max(0, lcx - stripRx);
        const int tx1 = std::min(w, lcx + stripRx);
        const std::vector<float> rowSum = measureRowProfile(tx0, tx1);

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

        const int peakRad = std::max(8, static_cast<int>(std::lround(8.0f * effScale)));
        float peakRow = rowSum[static_cast<size_t>(seedY)];
        for (int yy = std::max(0, seedY - peakRad); yy <= std::min(h - 1, seedY + peakRad); ++yy) {
            peakRow = std::max(peakRow, rowSum[static_cast<size_t>(yy)]);
        }
        const float rThresh = isOutlined ? 1.5f : std::clamp(peakRow * 0.04f, 0.45f, 1.6f * effScale);
        const int gAllow = isOutlined
            ? std::clamp(static_cast<int>(std::lround(3.5f * effScale)), 3, 6)
            : std::clamp(static_cast<int>(std::lround(2.0f * effScale)), 2, 4);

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

        // Expand vertically across the full contiguous text line (stopping at large inter-column
        // gaps or vertical UI walls) so hovering over x-height-only interiors of long words
        // (e.g. Cyrillic "Зеленський", "Современное", "меняет", Polish "zauważyć", Arabic "الاصطناعي",
        // Hebrew "משנה") recovers true ascenders, descenders, and fontEmPx without crossing lines.
        const int seedTop = lineTop;
        const int seedBot = lineBot;
        const int seedH = seedBot - seedTop + 1;
        const int maxLineReach = std::min(w / 2, static_cast<int>(std::lround(160.0f * effScale)));
        const int maxColGap = std::max(static_cast<int>(std::lround(32.0f * effScale)),
                                       static_cast<int>(std::lround(seedH * 2.8f)));
        const int wallCheckExt = std::max(10, static_cast<int>(std::lround(seedH * 1.4f)));
        auto isLongVerticalWall = [&](int x) -> bool {
            const int a0 = std::max(0, seedTop - wallCheckExt);
            const int b1 = std::min(h, seedBot + 1 + wallCheckExt);
            int upInk = 0, dnInk = 0;
            for (int y = a0; y < seedTop; ++y) if (mask[static_cast<size_t>(y) * w + x] > 0.35f) ++upInk;
            for (int y = seedBot + 1; y < b1; ++y) if (mask[static_cast<size_t>(y) * w + x] > 0.35f) ++dnInk;
            return (seedTop - a0 >= 10 && upInk * 10 >= (seedTop - a0) * 8) ||
                   (b1 - (seedBot + 1) >= 10 && dnInk * 10 >= (b1 - (seedBot + 1)) * 8);
        };
        auto colActiveInSeed = [&](int x) -> bool {
            for (int y = seedTop; y <= seedBot; ++y) {
                if (mask[static_cast<size_t>(y) * w + x] > 0.25f) return true;
            }
            return false;
        };
        int lineX0 = tx0;
        for (int x = std::max(0, lcx - 1), gap = 0; x >= std::max(0, lcx - maxLineReach); --x) {
            if (isLongVerticalWall(x)) break;
            if (colActiveInSeed(x)) { lineX0 = std::min(lineX0, x); gap = 0; }
            else if (++gap > maxColGap) break;
        }
        int lineX1 = tx1;
        for (int x = std::min(w - 1, lcx + 1), gap = 0; x <= std::min(w - 1, lcx + maxLineReach); ++x) {
            if (isLongVerticalWall(x)) break;
            if (colActiveInSeed(x)) { lineX1 = std::max(lineX1, x + 1); gap = 0; }
            else if (++gap > maxColGap) break;
        }
        if (lineX0 < tx0 || lineX1 > tx1) {
            const std::vector<float> wideRowSum = measureRowProfile(lineX0, lineX1);
            const int maxExpY = std::clamp(static_cast<int>(std::lround(seedH * 0.95f)),
                                           std::max(4, static_cast<int>(std::lround(5.0f * effScale))),
                                           std::max(12, static_cast<int>(std::lround(20.0f * effScale))));
            const float wideThresh = isOutlined ? 1.5f : std::max(0.55f, 0.70f * effScale);
            const int expGap = isOutlined ? gAllow : std::clamp(static_cast<int>(std::lround(1.8f * effScale)), 1, 3);
            for (int y = seedTop - 1, gap = 0; y >= std::max(0, seedTop - maxExpY); --y) {
                if (wideRowSum[static_cast<size_t>(y)] >= wideThresh) { lineTop = y; gap = 0; }
                else if (++gap > expGap) break;
            }
            for (int y = seedBot + 1, gap = 0; y <= std::min(h - 1, seedBot + maxExpY); ++y) {
                if (wideRowSum[static_cast<size_t>(y)] >= wideThresh) { lineBot = y; gap = 0; }
                else if (++gap > expGap) break;
            }
        }
        if (!metrics.hasTallOrDescenderGlyph && !metrics.isUnspacedDominant() &&
            !metrics.isHangulDominant() && !metrics.isArabicDominant() &&
            !metrics.isConnectedBrahmicDominant() &&
            lineTop == seedTop && lineBot == seedBot && seedH >= 6 &&
            rowSum[static_cast<size_t>(std::min(h - 1, lineTop + 1))] >= peakRow * 0.40f &&
            rowSum[static_cast<size_t>(std::max(0, lineBot - 1))] >= peakRow * 0.40f) {
            lineIsFlatXHeight = true;
        }
        metricLineH = lineBot - lineTop + 1;
    }

    const int lineH = lineBot - lineTop + 1;
    const int minLineH = std::max(6, static_cast<int>(std::lround(6.0f * effScale)));
    const int maxLineH = static_cast<int>(std::lround(96.0f * effScale));
    if (lineH < minLineH || lineH > maxLineH) return fallbackOrEmpty();

    // 2) Column projection along [lineTop..lineBot], preserving 1px horizontal strokes
    //    (hyphens, Arabic connectors, Devanagari shirorekha, Korean ㅡ) while masking UI walls.
    std::vector<float> colSum(static_cast<size_t>(w), 0.0f);
    std::vector<float> colMax(static_cast<size_t>(w), 0.0f);
    const int wallExt = std::max(5, static_cast<int>(std::lround(metricLineH * 0.60f)));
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
            (lineTop - a0 >= 5 && aboveInk * 10 >= (lineTop - a0) * 8) ||
            (b1 - (lineBot + 1) >= 5 && belowInk * 10 >= (b1 - (lineBot + 1)) * 8);
        if (isVerticalWall) continue;

        float s = 0.0f, mx = 0.0f;
        for (int y = lineTop; y <= lineBot; ++y) {
            const float v = mask[static_cast<size_t>(y) * w + x];
            if (v > 0.22f) s += v;
            if (v > mx) mx = v;
        }
        colSum[static_cast<size_t>(x)] = s;
        colMax[static_cast<size_t>(x)] = mx;
    }

    float maxColNear = 0.0f;
    const int nearRx = std::min(w / 2, std::max(metricLineH * 2, static_cast<int>(std::lround(36.0f * effScale))));
    for (int x = std::max(0, lcx - nearRx); x < std::min(w, lcx + nearRx); ++x) {
        maxColNear = std::max(maxColNear, colSum[static_cast<size_t>(x)]);
    }
    if (maxColNear < 0.8f) return fallbackOrEmpty();
    const float colThresh = std::clamp(maxColNear * 0.05f, 0.32f, 0.85f * effScale);
    auto colHasInk = [&](int x) -> bool {
        const size_t idx = static_cast<size_t>(x);
        if (colSum[idx] > colThresh) return true;
        return !isOutlined && colMax[idx] >= 0.55f && colSum[idx] >= 0.45f;
    };

    // 3) Compute calibrated expected word width, OCR line-box guidance, and known-text anchor projection.
    const float fontEmPx = static_cast<float>(metricLineH) * (lineIsFlatXHeight ? 1.45f : 1.0f);
    const std::string& anchorStr = !hint.knownText.empty() ? hint.knownText : hint.anchoredSubChar;

    float estPxPerEm = fontEmPx;
    if (hasKnown && !anchorStr.empty() && isAnchorCompatibleForScale(word, anchorStr)) {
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
        const int runGapMax = (metrics.isUnspacedDominant() || metrics.isHangulDominant())
            ? std::max(4, static_cast<int>(std::lround(fontEmPx * 0.48f)))
            : (metrics.spaceCount > 0
                ? std::max(6, static_cast<int>(std::lround(fontEmPx * 0.95f)))
                : std::max(4, static_cast<int>(std::lround(fontEmPx * 0.34f))));

        int seedX = std::clamp((kL + kR) / 2, boundL, boundR);
        if (!colHasInk(seedX)) {
            for (int d = 1; d <= std::max(metricLineH, kR - kL + 1); ++d) {
                if (seedX - d >= boundL && colHasInk(seedX - d)) { seedX -= d; break; }
                if (seedX + d <= boundR && colHasInk(seedX + d)) { seedX += d; break; }
            }
        }
        int runL = std::clamp(kL, boundL, boundR);
        int runR = std::clamp(kR, boundL, boundR);
        if (colHasInk(seedX)) {
            runL = seedX;
            runR = seedX;
            for (int x = seedX - 1, gap = 0; x >= boundL; --x) {
                if (colHasInk(x)) { runL = x; gap = 0; }
                else if (++gap > runGapMax) break;
            }
            for (int x = seedX + 1, gap = 0; x <= boundR; ++x) {
                if (colHasInk(x)) { runR = x; gap = 0; }
                else if (++gap > runGapMax) break;
            }
        }

        const int snapRad = std::clamp(
            static_cast<int>(std::lround(anchorProj.pxPerEm * (metrics.isUnspacedDominant() ? 0.36f : 0.52f))),
            3, std::max(6, static_cast<int>(std::lround(expectedW * 0.28f))));
        const int wordSpaceMin = std::max(static_cast<int>(std::lround(2.5f * effScale)),
                                          static_cast<int>(std::lround(fontEmPx * (metrics.isHangulDominant() ? 0.44f : 0.22f))));

        auto findNearbyWordGapEdge = [&](int predX, int anchorEdge, int minX, int maxX, bool wantLeftEdge) -> int {
            if (metrics.isUnspacedDominant() || metrics.spaceCount > 0) return -1;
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
            const int contMax = std::max(boundL, bx0 - std::max(2, static_cast<int>(std::lround(2.0f * effScale))));
            while (bx0 > contMax && colHasInk(bx0 - 1)) --bx0;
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
            const int contMax = std::min(boundR, bx1 + std::max(2, static_cast<int>(std::lround(2.0f * effScale))));
            while (bx1 < contMax && colHasInk(bx1 + 1)) ++bx1;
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
    } else if (metrics.isUnspacedDominant()) {
        const int runGapMax = std::max(4, static_cast<int>(std::lround(fontEmPx * 0.45f)));
        int seedX = std::clamp(lcx, boundL, boundR);
        if (!colHasInk(seedX)) {
            int bestD = metricLineH + 1;
            for (int dx = -metricLineH; dx <= metricLineH; ++dx) {
                const int xx = seedX + dx;
                if (xx >= boundL && xx <= boundR && colHasInk(xx) && std::abs(dx) < bestD) {
                    bestD = std::abs(dx);
                    seedX = xx;
                }
            }
        }
        if (!colHasInk(seedX)) return fallbackOrEmpty();

        int runL = seedX, runR = seedX;
        for (int x = seedX - 1, gap = 0; x >= boundL; --x) {
            if (colHasInk(x)) { runL = x; gap = 0; }
            else if (++gap > runGapMax) break;
        }
        for (int x = seedX + 1, gap = 0; x <= boundR; ++x) {
            if (colHasInk(x)) { runR = x; gap = 0; }
            else if (++gap > runGapMax) break;
        }
        const int runW = runR - runL + 1;
        const bool isCjk = metrics.isCjkDominant();
        const float charW = isCjk
            ? (hasKnown ? std::clamp(static_cast<float>(kR - kL + 1), fontEmPx * 0.65f, fontEmPx * 1.30f)
                        : (fontEmPx * 0.96f))
            : (fontEmPx * 0.46f);
        const float unspExpW = isCjk
            ? (static_cast<float>(metrics.totalCps) * charW +
               static_cast<float>(std::max(0, metrics.totalCps - 1)) * (fontEmPx * 0.08f))
            : expectedW;

        if (metrics.totalCps >= 2 && runW >= static_cast<int>(unspExpW * 0.72f) &&
            runW <= static_cast<int>(unspExpW * 1.38f)) {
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
                const int halfSpan = static_cast<int>(std::lround(unspExpW * 0.5f));
                const int mid = (charL + charR) / 2;
                targetL = mid - halfSpan;
                targetR = targetL + static_cast<int>(std::lround(unspExpW)) - 1;
                if (targetL < runL) { targetR += (runL - targetL); targetL = runL; }
                if (targetR > runR) { targetL -= (targetR - runR); targetR = runR; }
                targetL = std::clamp(targetL, runL, runR);
                targetR = std::clamp(targetR, targetL, runR);
            }
            const int snapRad = std::max(3, static_cast<int>(std::lround(std::max(charW, fontEmPx * 0.5f) * 0.30f)));
            bx0 = (targetL <= runL + 2) ? runL : snapToColValley(colSum, colThresh, targetL, runL, std::max(runL, charL), snapRad);
            bx1 = (targetR >= runR - 2) ? runR : snapToColValley(colSum, colThresh, targetR, std::min(runR, charR), runR, snapRad);
            trimEdgeInk(colSum, colThresh * 0.5f, bx0, bx1);
        }
    } else {
        struct ColSpan { int l; int r; };
        std::vector<ColSpan> strokes;
        for (int x = boundL; x <= boundR; ) {
            if (!colHasInk(x)) { ++x; continue; }
            int sL = x;
            while (x <= boundR && colHasInk(x)) ++x;
            strokes.push_back({ sL, x - 1 });
        }
        if (strokes.empty()) return fallbackOrEmpty();

        const int clampedLcx = std::clamp(lcx, boundL, boundR);
        const bool isHangul = metrics.isHangulDominant();
        const bool isArabic = metrics.isArabicDominant();
        const bool isConnectedBrahmic = metrics.isConnectedBrahmicDominant();

        // Line-adaptive bimodal gap analysis: separates the line's actual intra-word letter gaps
        // from its inter-word spaces across all scripts, weights, and DPIs (e.g. Cyrillic П-р=4px vs space=7px,
        // Hebrew intra=3px vs space=6px, Hangul syllable=5-6px vs space=8-12px, Devanagari shirorekha break=1-2px vs space=3-5px).
        int intraGap = isConnectedBrahmic
            ? std::max(1, static_cast<int>(std::lround(fontEmPx * 0.075f)))
            : std::max(
                static_cast<int>(std::lround((isHangul ? 2.2f : (isArabic ? 2.0f : 1.6f)) * effScale)),
                static_cast<int>(std::lround(fontEmPx * (isHangul ? 0.27f : (isArabic ? 0.22f : 0.19f)))));
        int detectedWordSpaceMin = isConnectedBrahmic
            ? std::max(static_cast<int>(std::lround(2.6f * effScale)),
                       static_cast<int>(std::lround(fontEmPx * 0.115f)))
            : 0;
        {
            const int localWin = std::max(static_cast<int>(std::lround(expectedW * 3.0f)),
                                          static_cast<int>(std::lround(fontEmPx * 14.0f)));
            const int maxCandGap = std::max(8, static_cast<int>(std::lround(fontEmPx * 1.25f)));
            std::vector<int> localGaps;
            localGaps.reserve(strokes.size());
            for (size_t i = 1; i < strokes.size(); ++i) {
                const int mid = (strokes[i - 1].r + strokes[i].l) / 2;
                if (std::abs(mid - clampedLcx) > localWin) continue;
                const int g = strokes[i].l - strokes[i - 1].r - 1;
                if (g >= 0 && g <= maxCandGap) localGaps.push_back(g);
            }
            if (localGaps.size() >= 4) {
                std::sort(localGaps.begin(), localGaps.end());
                const int baseGap = localGaps[localGaps.size() * 40 / 100];
                const int minWordSpace = std::max({
                    static_cast<int>(std::lround(2.5f * effScale)),
                    static_cast<int>(std::lround(fontEmPx * (isHangul ? 0.38f : (isConnectedBrahmic ? 0.115f : 0.23f)))),
                    baseGap + (isConnectedBrahmic ? 1 : 2)
                });
                const int maxIntraCap = isConnectedBrahmic
                    ? std::max(intraGap, static_cast<int>(std::lround(fontEmPx * 0.095f)))
                    : std::max({
                        intraGap + static_cast<int>(std::lround(2.0f * effScale)),
                        static_cast<int>(std::lround(fontEmPx * (isHangul ? 0.48f : (isArabic ? 0.32f : 0.26f))))
                    });
                const float idealSpace = fontEmPx * (isHangul ? 0.56f : (isConnectedBrahmic ? 0.15f : 0.34f));
                const int minGapStep = isConnectedBrahmic ? 1 : 2;
                float bestScore = -1e18f;
                int bestLo = -1, bestHi = -1;
                for (size_t k = 0; k + 1 < localGaps.size(); ++k) {
                    if ((k + 1) * 100 < localGaps.size() * 45) continue;
                    const int gLo = localGaps[k];
                    const int gHi = localGaps[k + 1];
                    if (gLo > maxIntraCap || gHi < minWordSpace || (gHi - gLo) < minGapStep) continue;
                    const int rightCnt = static_cast<int>(localGaps.size() - 1 - k);
                    const float score = (static_cast<float>(gHi - gLo) * 10.0f) / std::max(1.0f, static_cast<float>(gLo)) +
                                        (rightCnt >= 2 ? 2.0f : 0.0f) -
                                        std::fabs(static_cast<float>(gHi) - idealSpace) * 0.35f;
                    if (score > bestScore) {
                        bestScore = score;
                        bestLo = gLo;
                        bestHi = gHi;
                    }
                }
                if (bestLo >= 0 && bestHi > bestLo) {
                    detectedWordSpaceMin = bestHi;
                    intraGap = std::min(bestHi - 1, std::max(bestLo, (bestLo + bestHi - 1) / 2));
                }
            }
        }

        std::vector<ColSpan> clusters;
        for (const auto& st : strokes) {
            if (!clusters.empty() && (st.l - clusters.back().r - 1) <= intraGap) {
                clusters.back().r = st.r;
            } else {
                clusters.push_back(st);
            }
        }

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
            const int maxSpaceGap = std::max(static_cast<int>(std::lround(6.0f * effScale)),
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
            bool attachedLeftWord = false, attachedRightWord = false;
            int attachedLeftHangulCps = 0, attachedRightHangulCps = 0;
            checkAttachedContextNeighbors(hint, attachedLeftWord, attachedRightWord,
                                          &attachedLeftHangulCps, &attachedRightHangulCps);
            const bool hangulAttachedParticle = isHangul && (attachedLeftHangulCps > 0 || attachedRightHangulCps > 0);
            const float mergeTargetW = hangulAttachedParticle
                ? (expectedW + static_cast<float>(attachedLeftHangulCps + attachedRightHangulCps) * (1.09f * estPxPerEm))
                : expectedW;

            // Width-aware cluster merge (no rigid 52% cliff): recovers outlier intra-word splits
            // (e.g. wide kerning pair П-р, disconnected Arabic glyph, or full Hangul eojeol before particle slice)
            // while strictly respecting word spaces.
            if (metrics.totalCps >= 2) {
                const int mergeGapLimit = (detectedWordSpaceMin > 0)
                    ? (detectedWordSpaceMin - 1)
                    : std::max(static_cast<int>(std::lround(2.8f * effScale)),
                               static_cast<int>(std::lround(fontEmPx * (isHangul ? 0.36f : (isArabic ? 0.34f : 0.30f)))));
                const float capW = mergeTargetW * 1.32f;
                for (;;) {
                    const int curSpanW = clusters[static_cast<size_t>(spanEnd)].r - clusters[static_cast<size_t>(spanStart)].l + 1;
                    if (static_cast<float>(curSpanW) >= mergeTargetW * 1.15f) break;

                    auto evalMerge = [&](bool mergeLeft, int& outGap, float& outNewErr) -> bool {
                        const int nIdx = mergeLeft ? (spanStart - 1) : (spanEnd + 1);
                        if (nIdx < 0 || nIdx >= static_cast<int>(clusters.size())) return false;
                        const int gap = mergeLeft
                            ? (clusters[static_cast<size_t>(spanStart)].l - clusters[static_cast<size_t>(nIdx)].r - 1)
                            : (clusters[static_cast<size_t>(nIdx)].l - clusters[static_cast<size_t>(spanEnd)].r - 1);
                        if (gap > mergeGapLimit) return false;
                        const int newW = mergeLeft
                            ? (clusters[static_cast<size_t>(spanEnd)].r - clusters[static_cast<size_t>(nIdx)].l + 1)
                            : (clusters[static_cast<size_t>(nIdx)].r - clusters[static_cast<size_t>(spanStart)].l + 1);
                        if (static_cast<float>(newW) > capW) return false;
                        const float curErr = std::fabs(static_cast<float>(curSpanW) - mergeTargetW);
                        const float newErr = std::fabs(static_cast<float>(newW) - mergeTargetW);
                        if (static_cast<float>(curSpanW) >= mergeTargetW * 0.62f) {
                            const int nW = clusters[static_cast<size_t>(nIdx)].r - clusters[static_cast<size_t>(nIdx)].l + 1;
                            const bool isStrayFrag = static_cast<float>(nW) <= fontEmPx * 1.15f;
                            const bool hangulCloser = isHangul && (newErr + fontEmPx * 0.10f < curErr);
                            if (newErr > curErr + fontEmPx * (isHangul ? 0.26f : 0.20f)) return false;
                            if (gap > intraGap + 1 && !isStrayFrag && !hangulCloser) return false;
                        }
                        outGap = gap;
                        outNewErr = newErr;
                        return true;
                    };

                    int gapL = 99999, gapR = 99999;
                    float errL = 1e18f, errR = 1e18f;
                    const bool canL = evalMerge(true, gapL, errL);
                    const bool canR = evalMerge(false, gapR, errR);
                    if (!canL && !canR) break;
                    if (canL && (!canR || gapL < gapR || (gapL == gapR && errL <= errR))) --spanStart;
                    else ++spanEnd;
                }
            }
            bx0 = clusters[static_cast<size_t>(spanStart)].l;
            bx1 = clusters[static_cast<size_t>(spanEnd)].r;

            // Oversized cluster guard: splits fused tight-spaced words, unspaced CJK+Latin runs,
            // or sentence-evidenced attached Hangul suffixes.
            const int clustW = bx1 - bx0 + 1;
            const bool spaceBoundedCluster = (detectedWordSpaceMin > 0 &&
                (spanStart == 0 || (clusters[static_cast<size_t>(spanStart)].l - clusters[static_cast<size_t>(spanStart - 1)].r - 1) >= detectedWordSpaceMin) &&
                (spanEnd + 1 == static_cast<int>(clusters.size()) || (clusters[static_cast<size_t>(spanEnd + 1)].l - clusters[static_cast<size_t>(spanEnd)].r - 1) >= detectedWordSpaceMin));
            const bool squareGlyphOversized = isHangul && !hangulAttachedParticle && metrics.hangulCps >= 2 &&
                static_cast<float>(clustW) > expectedW * 1.30f;
            if (static_cast<float>(clustW) > expectedW * (hangulAttachedParticle ? 1.15f : (squareGlyphOversized ? 1.30f : 1.45f))) {
                std::vector<ColSpan> innerStrokes;
                for (const auto& st : strokes) if (st.l >= bx0 && st.r <= bx1) innerStrokes.push_back(st);
                std::vector<int> innerGaps;
                for (size_t i = 1; i < innerStrokes.size(); ++i) innerGaps.push_back(innerStrokes[i].l - innerStrokes[i - 1].r - 1);

                const bool singleHangulEojeolReadyForStemSlice =
                    (hangulAttachedParticle && static_cast<float>(clustW) <= mergeTargetW * 1.24f) || squareGlyphOversized;
                bool splitOk = false;
                if (!innerGaps.empty() && !singleHangulEojeolReadyForStemSlice) {
                    std::vector<int> sortedGaps = innerGaps;
                    const int medGap = computeMedianInt(sortedGaps);
                    const int maxGap = *std::max_element(innerGaps.begin(), innerGaps.end());
                    const int minSplitGap = isHangul
                        ? std::max(medGap + 1, static_cast<int>(std::lround(fontEmPx * 0.22f)))
                        : std::max(medGap + 2, static_cast<int>(std::lround(1.8f * effScale)));
                    if (maxGap >= minSplitGap) {
                        for (int thr = maxGap; thr >= minSplitGap; --thr) {
                            int segL = innerStrokes.front().l, segR = innerStrokes.front().r;
                            bool foundSeg = false;
                            size_t segStartIdx = 0;
                            for (size_t i = 0; i < innerStrokes.size(); ++i) {
                                if ((i + 1 == innerStrokes.size()) || (innerGaps[i] >= thr)) {
                                    const int sL = innerStrokes[segStartIdx].l, sR = innerStrokes[i].r;
                                    if (clampedLcx >= sL - thr && clampedLcx <= sR + thr) {
                                        segL = sL; segR = sR; foundSeg = true; break;
                                    }
                                    segStartIdx = i + 1;
                                }
                            }
                            if (foundSeg) {
                                const float sw = static_cast<float>(segR - segL + 1);
                                if (sw >= expectedW * (isHangul ? 0.70f : 0.50f) && sw <= expectedW * (isHangul ? 1.24f : 1.55f)) {
                                    bx0 = segL; bx1 = segR; splitOk = true; break;
                                }
                            }
                        }
                    }
                }

                const bool cleanlySpaceBounded = !hangulAttachedParticle && !squareGlyphOversized &&
                    (spaceBoundedCluster || (!metrics.hasTallOrDescenderGlyph && clusters.size() == 1));
                const float blindSliceMult = hangulAttachedParticle ? 1.15f : (squareGlyphOversized ? 1.30f : (cleanlySpaceBounded ? 2.30f : 1.62f));
                const float minSlicePx = (hangulAttachedParticle || squareGlyphOversized) ? (fontEmPx * 1.8f) : (fontEmPx * 2.6f);
                if (!splitOk && static_cast<float>(clustW) > std::max(expectedW * blindSliceMult, minSlicePx)) {
                    const int clustL = bx0, clustR = bx1;
                    const int explicitAttachSyls = attachedLeftHangulCps + attachedRightHangulCps;
                    const int totalEojeolSyls = (explicitAttachSyls > 0)
                        ? (metrics.hangulCps + explicitAttachSyls) : metrics.hangulCps;
                    const int wantW = (singleHangulEojeolReadyForStemSlice && metrics.hangulCps > 0 && totalEojeolSyls > metrics.hangulCps)
                        ? std::max(8, (clustW * metrics.hangulCps + totalEojeolSyls / 2) / totalEojeolSyls)
                        : std::max(8, static_cast<int>(std::lround(expectedW)));
                    const bool lockLeftEdge = (ocrGuide.hasHardLeft && !ocrGuide.hasHardRight) ||
                                              (isHangul && !attachedLeftWord && (attachedRightWord || squareGlyphOversized));
                    const bool lockRightEdge = (ocrGuide.hasHardRight && !ocrGuide.hasHardLeft) ||
                                               (isHangul && attachedLeftWord && !attachedRightWord);
                    int targetL = clampedLcx - wantW / 2, targetR = targetL + wantW - 1;
                    if (lockLeftEdge) {
                        targetL = clustL; targetR = std::min(clustR, targetL + wantW - 1);
                    } else if (lockRightEdge) {
                        targetR = clustR; targetL = std::max(clustL, targetR - wantW + 1);
                    } else {
                        if (hasKnown && kL >= clustL && kR <= clustR && (kR - kL + 1) <= wantW) {
                            const int mid = (kL + kR) / 2;
                            targetL = mid - wantW / 2; targetR = targetL + wantW - 1;
                        }
                        if (targetL < clustL) { targetR += (clustL - targetL); targetL = clustL; }
                        if (targetR > clustR) { targetL -= (targetR - clustR); targetR = clustR; }
                        targetL = std::clamp(targetL, clustL, clustR);
                        targetR = std::clamp(targetR, targetL, clustR);
                    }
                    const int snapRad = std::clamp(static_cast<int>(std::lround(fontEmPx * 0.55f)), 4, std::max(6, wantW / 4));
                    const int maxSnapL = lockRightEdge ? std::min(clustR, targetL + snapRad) : std::max(clustL, clampedLcx);
                    const int minSnapR = lockLeftEdge ? std::max(clustL, targetR - snapRad) : std::min(clustR, clampedLcx);
                    bx0 = (targetL <= clustL + 2) ? clustL : snapToColValley(colSum, colThresh, targetL, clustL, maxSnapL, snapRad);
                    bx1 = (targetR >= clustR - 2) ? clustR : snapToColValley(colSum, colThresh, targetR, minSnapR, clustR, snapRad);
                    trimEdgeInk(colSum, colThresh * 0.5f, bx0, bx1);
                }
            }

            // Trim attached trailing baseline punctuation (e.g. '.' or ',' on "learning." / "України,").
            if (!isArabic && !word.empty() && word.back() != '.' && word.back() != ',' && word.back() != ';') {
                std::vector<ColSpan> wordStrokes;
                for (const auto& st : strokes) if (st.l >= bx0 && st.r <= bx1) wordStrokes.push_back(st);
                if (wordStrokes.size() >= 2) {
                    const auto& tail = wordStrokes.back();
                    if ((tail.r - tail.l + 1) <= std::max(3, static_cast<int>(std::lround(fontEmPx * 0.24f)))) {
                        const int upperCutoff = lineTop + (lineH * 55) / 100;
                        bool hasUpperInk = false;
                        for (int y = lineTop; y < upperCutoff && !hasUpperInk; ++y) {
                            for (int x = tail.l; x <= tail.r; ++x) {
                                if (mask[static_cast<size_t>(y) * w + x] > 0.25f) { hasUpperInk = true; break; }
                            }
                        }
                        if (!hasUpperInk) bx1 = wordStrokes[wordStrokes.size() - 2].r;
                    }
                }
            }
        }
    }

    if (bx0 < 0 || bx1 <= bx0 + 2) return fallbackOrEmpty();

    // 5) Tighten vertical bounds strictly inside [bx0..bx1] (preserving umlauts/diacritics, never crossing line gaps).
    int by0 = lineTop;
    int by1 = lineBot;
    const int diacriticGap = std::max(2, static_cast<int>(std::lround(3.0f * effScale)));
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
        const int maxDiacGap = std::max(2, static_cast<int>(std::lround(2.0f * effScale)));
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
    if (outWDip < 3.0f || outWDip > 520.0f || outHDip < 7.0f || outHDip > 120.0f) {
        return fallbackOrEmpty();
    }
    if (!fromVerifiedOcrBounds) {
        const float maxAllowedMult = metrics.hasTallOrDescenderGlyph ? 2.10f : 2.55f;
        const float maxAllowedPx = std::max(expectedW * maxAllowedMult, fontEmPx * 2.8f);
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
