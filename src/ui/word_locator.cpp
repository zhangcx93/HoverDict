#include "ui/word_highlight_core.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace hoverdict {

namespace {

struct WordVisualMetrics {
    int totalCps = 0;
    int cjkCps = 0;
    int spaceCount = 0;
    float visualEmWidth = 0.0f;

    bool isSingleCjk() const { return totalCps == 1 && cjkCps == 1 && spaceCount == 0; }
    bool isCjkDominant() const { return cjkCps > 0 && cjkCps * 2 >= totalCps; }
};

WordVisualMetrics measureWordVisualMetrics(const std::string& word) {
    WordVisualMetrics m;
    bool prevWasSpace = true;
    size_t pos = 0;
    while (pos < word.size()) {
        const uint32_t cp = decodeUtf8Codepoint(word, pos);
        if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x00A0 || cp == 0x3000) {
            if (!prevWasSpace) {
                ++m.spaceCount;
                m.visualEmWidth += 0.38f;
                prevWasSpace = true;
            }
            continue;
        }
        prevWasSpace = false;
        ++m.totalCps;
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp) || (cp >= 0xFF01 && cp <= 0xFF60)) {
            ++m.cjkCps;
            m.visualEmWidth += 1.00f;
        } else if (cp == 'i' || cp == 'l' || cp == 'I' || cp == '1' || cp == 'j' || cp == 't' ||
                   cp == 'f' || cp == 'r' || cp == '\'' || cp == '.' || cp == ',' || cp == ':' ||
                   cp == ';' || cp == '!' || cp == '|') {
            m.visualEmWidth += 0.34f;
        } else if (cp == 'm' || cp == 'w' || cp == 'M' || cp == 'W' || cp == '@' || cp == '%') {
            m.visualEmWidth += 0.82f;
        } else if (isUnicodeUpperCp(cp)) {
            m.visualEmWidth += 0.66f;
        } else {
            m.visualEmWidth += 0.56f;
        }
    }
    if (prevWasSpace && m.spaceCount > 0) {
        --m.spaceCount;
        m.visualEmWidth = std::max(0.0f, m.visualEmWidth - 0.38f);
    }
    return m;
}

int findSubCharIndexInWord(const std::string& word, const std::string& subChar) {
    if (word.empty() || subChar.empty()) return -1;
    size_t subPos = 0;
    const uint32_t targetCp = decodeUtf8Codepoint(subChar, subPos);
    if (subPos != subChar.size() || targetCp == 0) return -1;

    int idx = 0;
    size_t pos = 0;
    while (pos < word.size()) {
        const uint32_t cp = decodeUtf8Codepoint(word, pos);
        if (cp == ' ' || cp == '\t') continue;
        if (cp == targetCp) return idx;
        ++idx;
    }
    return -1;
}

int computeMedianInt(std::vector<int>& v) {
    if (v.empty()) return 128;
    const size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(mid), v.end());
    return v[mid];
}

int snapToColValley(const std::vector<float>& colSum, int targetX, int minX, int maxX, int searchRadius) {
    const int lo = std::max(minX, targetX - searchRadius);
    const int hi = std::min(maxX, targetX + searchRadius);
    if (lo > hi) return std::clamp(targetX, minX, maxX);
    int bestX = std::clamp(targetX, lo, hi);
    float bestScore = 1e18f;
    for (int x = lo; x <= hi; ++x) {
        const float distPen = static_cast<float>(std::abs(x - targetX)) * 0.04f;
        const float sc = colSum[static_cast<size_t>(x)] + distPen;
        if (sc < bestScore) {
            bestScore = sc;
            bestX = x;
        }
    }
    return bestX;
}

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

float estimateWordVisualEmWidth(const std::string& word) {
    return measureWordVisualMetrics(word).visualEmWidth;
}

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
    // This locks onto button fills, cards, and dark/light panels without outer chrome contamination.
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

    // 1) Detect the horizontal text line band [lineTop..lineBot] containing the cursor.
    int lineTop = -1, lineBot = -1;
    const bool hasKnown = (!hint.knownCharRect.empty() &&
                           hint.knownCharRect.width() >= 5 && hint.knownCharRect.height() >= 6);
    int kL = 0, kT = 0, kR = 0, kB = 0;
    if (hasKnown) {
        kL = std::clamp(static_cast<int>(std::floor((hint.knownCharRect.left   - img.screenX) * pxScale)) - x0, 0, w - 1);
        kT = std::clamp(static_cast<int>(std::floor((hint.knownCharRect.top    - img.screenY) * pxScale)) - y0, 0, h - 1);
        kR = std::clamp(static_cast<int>(std::ceil ((hint.knownCharRect.right  - img.screenX) * pxScale)) - 1 - x0, kL, w - 1);
        kB = std::clamp(static_cast<int>(std::ceil ((hint.knownCharRect.bottom - img.screenY) * pxScale)) - 1 - y0, kT, h - 1);
        const int padY = std::max(2, (kB - kT + 1) / 5);
        lineTop = std::max(0, kT - padY);
        lineBot = std::min(h - 1, kB + padY);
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
        // Suppress isolated full-width 1-2px UI borders/dividers so button frames never fuse to text.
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
    }

    const int lineH = lineBot - lineTop + 1;
    const int minLineH = std::max(6, static_cast<int>(std::lround(6.0f * pxScale)));
    const int maxLineH = static_cast<int>(std::lround(96.0f * effScale));
    if (lineH < minLineH || lineH > maxLineH) return fallbackOrEmpty();

    // 2) Column projection along [lineTop..lineBot], masking out vertical UI dividers / button borders.
    std::vector<float> colSum(static_cast<size_t>(w), 0.0f);
    const int wallExt = std::max(4, static_cast<int>(std::lround(lineH * 0.55f)));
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
    const int nearRx = std::min(w / 2, std::max(lineH * 2, static_cast<int>(std::lround(36.0f * effScale))));
    for (int x = std::max(0, lcx - nearRx); x < std::min(w, lcx + nearRx); ++x) {
        maxColNear = std::max(maxColNear, colSum[static_cast<size_t>(x)]);
    }
    if (maxColNear < 0.8f) return fallbackOrEmpty();
    const float colThresh = std::max(0.35f, maxColNear * 0.08f);

    // 3) Segment the horizontal word span [bx0..bx1] using script-aware metrics.
    int bx0 = -1, bx1 = -1;
    const float expectedW = static_cast<float>(lineH) * std::max(0.65f, metrics.visualEmWidth);

    if (metrics.isCjkDominant()) {
        const int runGapMax = std::max(4, static_cast<int>(std::lround(lineH * 0.45f)));
        int seedX = lcx;
        if (colSum[static_cast<size_t>(seedX)] <= colThresh) {
            int bestD = lineH + 1;
            for (int dx = -lineH; dx <= lineH; ++dx) {
                const int xx = lcx + dx;
                if (xx >= 0 && xx < w && colSum[static_cast<size_t>(xx)] > colThresh && std::abs(dx) < bestD) {
                    bestD = std::abs(dx);
                    seedX = xx;
                }
            }
        }
        if (colSum[static_cast<size_t>(seedX)] <= colThresh) return fallbackOrEmpty();

        int runL = seedX, runR = seedX;
        for (int x = seedX - 1, gap = 0; x >= 0; --x) {
            if (colSum[static_cast<size_t>(x)] > colThresh) { runL = x; gap = 0; }
            else if (++gap > runGapMax) break;
        }
        for (int x = seedX + 1, gap = 0; x < w; ++x) {
            if (colSum[static_cast<size_t>(x)] > colThresh) { runR = x; gap = 0; }
            else if (++gap > runGapMax) break;
        }
        const int runW = runR - runL + 1;
        const float charW = hasKnown
            ? std::clamp(static_cast<float>(kR - kL + 1), lineH * 0.65f, lineH * 1.30f)
            : (static_cast<float>(lineH) * 0.96f);
        const float cjkExpW = static_cast<float>(metrics.totalCps) * charW +
                              static_cast<float>(std::max(0, metrics.totalCps - 1)) * (lineH * 0.08f);

        if (metrics.totalCps >= 2 && runW >= static_cast<int>(cjkExpW * 0.72f) &&
            runW <= static_cast<int>(cjkExpW * 1.38f)) {
            bx0 = runL;
            bx1 = runR;
        } else {
            const float pitch = charW * 1.06f;
            const int charL = hasKnown ? kL : std::max(runL, lcx - static_cast<int>(std::lround(charW * 0.5f)));
            const int charR = hasKnown ? kR : std::min(runR, charL + static_cast<int>(std::lround(charW)) - 1);
            const int subIdx = findSubCharIndexInWord(word, hint.anchoredSubChar);
            int targetL = charL;
            int targetR = charR;
            if (metrics.totalCps >= 2) {
                if (subIdx >= 0 && subIdx < metrics.totalCps) {
                    targetL = charL - static_cast<int>(std::lround(static_cast<float>(subIdx) * pitch));
                    targetR = charR + static_cast<int>(std::lround(static_cast<float>(metrics.totalCps - 1 - subIdx) * pitch));
                } else {
                    const int halfSpan = static_cast<int>(std::lround(cjkExpW * 0.5f));
                    const int mid = (charL + charR) / 2;
                    targetL = mid - halfSpan;
                    targetR = targetL + static_cast<int>(std::lround(cjkExpW)) - 1;
                }
                if (targetL < runL) { targetR += (runL - targetL); targetL = runL; }
                if (targetR > runR) { targetL -= (targetR - runR); targetR = runR; }
                targetL = std::clamp(targetL, runL, runR);
                targetR = std::clamp(targetR, targetL, runR);
            }
            const int snapRad = std::max(3, static_cast<int>(std::lround(charW * 0.30f)));
            bx0 = (targetL <= runL + 2) ? runL : snapToColValley(colSum, targetL, runL, std::max(runL, charL), snapRad);
            bx1 = (targetR >= runR - 2) ? runR : snapToColValley(colSum, targetR, std::min(runR, charR), runR, snapRad);
            while (bx0 < bx1 && colSum[static_cast<size_t>(bx0)] <= colThresh * 0.5f) ++bx0;
            while (bx1 > bx0 && colSum[static_cast<size_t>(bx1)] <= colThresh * 0.5f) --bx1;
        }
    } else {
        struct ColSpan { int l; int r; };
        std::vector<ColSpan> strokes;
        for (int x = 0; x < w; ) {
            if (colSum[static_cast<size_t>(x)] <= colThresh) { ++x; continue; }
            int sL = x;
            while (x < w && colSum[static_cast<size_t>(x)] > colThresh) ++x;
            strokes.push_back({ sL, x - 1 });
        }
        if (strokes.empty()) return fallbackOrEmpty();

        const int intraGap = std::max(static_cast<int>(std::lround(2.5f * pxScale)),
                                      static_cast<int>(std::lround(lineH * 0.24f)));
        std::vector<ColSpan> clusters;
        for (const auto& st : strokes) {
            if (!clusters.empty() && (st.l - clusters.back().r - 1) <= intraGap) {
                clusters.back().r = st.r;
            } else {
                clusters.push_back(st);
            }
        }

        int seedIdx = -1;
        int bestDist = std::max(static_cast<int>(std::lround(8.0f * effScale)), lineH);
        for (int i = 0; i < static_cast<int>(clusters.size()); ++i) {
            const int d = (lcx < clusters[static_cast<size_t>(i)].l) ? (clusters[static_cast<size_t>(i)].l - lcx)
                        : ((lcx > clusters[static_cast<size_t>(i)].r) ? (lcx - clusters[static_cast<size_t>(i)].r) : 0);
            if (d < bestDist) { bestDist = d; seedIdx = i; }
        }
        if (seedIdx < 0) return fallbackOrEmpty();

        int spanStart = seedIdx;
        int spanEnd = seedIdx;
        if (metrics.spaceCount > 0) {
            const int maxSpaceGap = std::max(static_cast<int>(std::lround(6.0f * pxScale)),
                                             static_cast<int>(std::lround(lineH * 0.90f)));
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
                                      static_cast<float>(std::abs((b - a + 1) - wantTokens)) * (lineH * 0.6f);
                    if (err < bestErr) { bestErr = err; spanStart = a; spanEnd = b; }
                }
            }
        } else {
            const int curW = clusters[static_cast<size_t>(seedIdx)].r - clusters[static_cast<size_t>(seedIdx)].l + 1;
            if (static_cast<float>(curW) < expectedW * 0.52f && metrics.totalCps >= 2) {
                const int trackGapMax = std::max(static_cast<int>(std::lround(4.0f * pxScale)),
                                                 static_cast<int>(std::lround(lineH * 0.55f)));
                const float capW = expectedW * 1.30f;
                for (;;) {
                    const int curSpanW = clusters[static_cast<size_t>(spanEnd)].r - clusters[static_cast<size_t>(spanStart)].l + 1;
                    if (static_cast<float>(curSpanW) >= expectedW * 0.85f) break;
                    const int gapL = (spanStart > 0)
                        ? (clusters[static_cast<size_t>(spanStart)].l - clusters[static_cast<size_t>(spanStart - 1)].r - 1) : 99999;
                    const int gapR = (spanEnd + 1 < static_cast<int>(clusters.size()))
                        ? (clusters[static_cast<size_t>(spanEnd + 1)].l - clusters[static_cast<size_t>(spanEnd)].r - 1) : 99999;
                    const bool canL = (gapL <= trackGapMax) &&
                        static_cast<float>(clusters[static_cast<size_t>(spanEnd)].r - clusters[static_cast<size_t>(spanStart - 1)].l + 1) <= capW;
                    const bool canR = (gapR <= trackGapMax) &&
                        static_cast<float>(clusters[static_cast<size_t>(spanEnd + 1)].r - clusters[static_cast<size_t>(spanStart)].l + 1) <= capW;
                    if (!canL && !canR) break;
                    if (canL && (!canR || gapL <= gapR)) --spanStart;
                    else ++spanEnd;
                }
            }
        }
        bx0 = clusters[static_cast<size_t>(spanStart)].l;
        bx1 = clusters[static_cast<size_t>(spanEnd)].r;
    }

    if (bx0 < 0 || bx1 <= bx0 + 2) return fallbackOrEmpty();

    // 4) Tighten vertical bounds strictly inside [bx0..bx1] (preserving dots/diacritics, ignoring borders).
    int by0 = lineTop;
    int by1 = lineBot;
    const int diacriticGap = std::max(3, static_cast<int>(std::lround(4.0f * pxScale)));
    const int scanTop = std::max(0, lineTop - diacriticGap);
    const int scanBot = std::min(h - 1, lineBot + diacriticGap);
    const int spanCols = bx1 - bx0 + 1;
    int tightTop = -1, tightBot = -1;
    for (int y = scanTop; y <= scanBot; ++y) {
        float s = 0.0f;
        int cnt = 0;
        for (int x = bx0; x <= bx1; ++x) {
            const float v = mask[static_cast<size_t>(y) * w + x];
            if (v > 0.25f) { s += v; ++cnt; }
        }
        if ((y < lineTop || y > lineBot) && spanCols >= 12 && cnt * 100 >= spanCols * 88) continue;
        if (s > 0.35f) {
            if (tightTop < 0) tightTop = y;
            tightBot = y;
        }
    }
    if (tightTop >= 0 && tightBot > tightTop + 3) {
        by0 = tightTop;
        by1 = tightBot;
    }

    // 5) Convert back to screen coordinates and validate bounds before returning.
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
    if (!out.contains(img.cursorX, img.cursorY, std::max(14, out.width() / 2), std::max(12, out.height() / 2))) {
        return fallbackOrEmpty();
    }
    return out;
}

} // namespace hoverdict
