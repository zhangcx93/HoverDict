#include "ui/word_highlight_core.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

namespace hoverdict {

namespace {

inline uint8_t bgrToLum(uint8_t b, uint8_t g, uint8_t r) {
    return static_cast<uint8_t>((static_cast<uint32_t>(r) * 77u +
                                 static_cast<uint32_t>(g) * 150u +
                                 static_cast<uint32_t>(b) * 29u) >> 8);
}

// Deterministic 32-bit hash for stable per-word organic micro-variation (zero frame jitter).
uint32_t hashWordRect(const RectI& r) {
    uint32_t h = 2166136261u;
    auto mix = [&](uint32_t v) {
        h ^= v;
        h *= 16777619u;
    };
    mix(static_cast<uint32_t>(r.left));
    mix(static_cast<uint32_t>(r.top));
    mix(static_cast<uint32_t>(r.right));
    mix(static_cast<uint32_t>(r.bottom));
    return h;
}

// Maps hash bits to a deterministic float in [-1.0, +1.0].
float hashSignedUnit(uint32_t h, int shift) {
    uint32_t v = (h >> shift) & 0xFFu;
    return (static_cast<float>(v) / 127.5f) - 1.0f;
}

uint8_t computeMedianU8(std::vector<uint8_t>& vals) {
    if (vals.empty()) return 128;
    size_t mid = vals.size() / 2;
    std::nth_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(mid), vals.end());
    return vals[mid];
}

} // namespace

WordBackdropStyle analyzeWordBackdrop(const CapturedImage& img, const RectI& wordRect) {
    WordBackdropStyle st;
    if (!img.valid() || wordRect.empty()) return st;

    const float pxScale = std::max(1.0f, img.pixelScale);
    const int x0 = std::max(0, std::min(img.width - 1, static_cast<int>(std::floor((wordRect.left - img.screenX) * pxScale))));
    const int y0 = std::max(0, std::min(img.height - 1, static_cast<int>(std::floor((wordRect.top - img.screenY) * pxScale))));
    const int x1 = std::max(x0 + 1, std::min(img.width, static_cast<int>(std::ceil((wordRect.right - img.screenX) * pxScale))));
    const int y1 = std::max(y0 + 1, std::min(img.height, static_cast<int>(std::ceil((wordRect.bottom - img.screenY) * pxScale))));

    // Sample a 2-3px ring immediately outside/along the word box perimeter where background
    // dominates over glyph strokes. Fall back to interior corners if word sits on capture edge.
    const int pad = std::max(3, static_cast<int>(std::lround(3.0f * pxScale)));
    const int ox0 = std::max(0, x0 - pad);
    const int oy0 = std::max(0, y0 - pad);
    const int ox1 = std::min(img.width - 1, x1 + pad - 1);
    const int oy1 = std::min(img.height - 1, y1 + pad - 1);

    std::vector<uint8_t> rs, gs, bs, lums;
    rs.reserve(128);
    gs.reserve(128);
    bs.reserve(128);
    lums.reserve(128);

    auto samplePx = [&](int px, int py) {
        if (px < 0 || py < 0 || px >= img.width || py >= img.height) return;
        const size_t idx = (static_cast<size_t>(py) * img.width + px) * 4;
        uint8_t b = img.bgra[idx + 0];
        uint8_t g = img.bgra[idx + 1];
        uint8_t r = img.bgra[idx + 2];
        bs.push_back(b);
        gs.push_back(g);
        rs.push_back(r);
        lums.push_back(bgrToLum(b, g, r));
    };

    const int stepX = std::max(1, (ox1 - ox0) / 24);
    const int stepY = std::max(1, (oy1 - oy0) / 10);
    for (int x = ox0; x <= ox1; x += stepX) {
        samplePx(x, oy0);
        samplePx(x, oy1);
    }
    for (int y = oy0 + stepY; y < oy1; y += stepY) {
        samplePx(ox0, y);
        samplePx(ox1, y);
    }

    if (lums.empty()) return st;

    st.bgR = computeMedianU8(rs);
    st.bgG = computeMedianU8(gs);
    st.bgB = computeMedianU8(bs);
    uint8_t medLum = computeMedianU8(lums);
    st.luminance = static_cast<float>(medLum) / 255.0f;
    st.isDarkBackdrop = (st.luminance < 0.52f);

    // Detect saturated blue or cyan buttons/selections (where sky/cyan highlighter would lose contrast)
    const int maxRg = std::max<int>(st.bgR, st.bgG);
    const int blueLead = static_cast<int>(st.bgB) - static_cast<int>(st.bgR);
    const int cyanLead = std::min<int>(st.bgB, st.bgG) - static_cast<int>(st.bgR);
    st.isBlueTintedBackdrop =
        (static_cast<int>(st.bgB) >= 120 && (static_cast<int>(st.bgB) - maxRg) >= 34) ||
        (static_cast<int>(st.bgB) >= 130 && blueLead >= 48 && cyanLead >= 32);

    return st;
}

RectI computeWordSampleRect(const RectI& wordRect, const RectI& boundsRect) {
    if (wordRect.empty()) return {};
    constexpr int kPad = 2;
    RectI r{
        wordRect.left - kPad,
        wordRect.top - kPad,
        wordRect.right + kPad,
        wordRect.bottom + kPad
    };
    if (!boundsRect.empty()) {
        r.left   = std::max(boundsRect.left,   r.left);
        r.top    = std::max(boundsRect.top,    r.top);
        r.right  = std::min(boundsRect.right,  r.right);
        r.bottom = std::min(boundsRect.bottom, r.bottom);
    }
    if (r.width() < 4 || r.height() < 4) return {};
    return r;
}

WordContentSignature extractWordContentSignature(const uint8_t* bgra,
                                                 int imgW,
                                                 int imgH,
                                                 int imgScreenX,
                                                 int imgScreenY,
                                                 const RectI& sampleRect) {
    WordContentSignature sig;
    if (!bgra || imgW <= 0 || imgH <= 0 || sampleRect.empty()) return sig;

    const int relL = std::max(0, std::min(imgW - 1, sampleRect.left - imgScreenX));
    const int relT = std::max(0, std::min(imgH - 1, sampleRect.top - imgScreenY));
    const int relR = std::max(relL + 1, std::min(imgW, sampleRect.right - imgScreenX));
    const int relB = std::max(relT + 1, std::min(imgH, sampleRect.bottom - imgScreenY));
    const int patchW = relR - relL;
    const int patchH = relB - relT;
    if (patchW < 4 || patchH < 4) return sig;

    sig.sampleRect = {
        imgScreenX + relL,
        imgScreenY + relT,
        imgScreenX + relR,
        imgScreenY + relB
    };
    sig.gridW = std::max(WordContentSignature::kMinGridW,
                         std::min(WordContentSignature::kMaxGridW, patchW));
    sig.gridH = std::max(WordContentSignature::kMinGridH,
                         std::min(WordContentSignature::kMaxGridH, patchH));

    const int totalCells = sig.gridW * sig.gridH;
    sig.lumGrid.resize(static_cast<size_t>(totalCells));

    // Exact box-averaged luminance grid: smooths subpixel anti-aliasing jitter while preserving glyph geometry.
    double sumLum = 0.0;
    for (int gy = 0; gy < sig.gridH; ++gy) {
        int py0 = relT + (gy * patchH) / sig.gridH;
        int py1 = relT + ((gy + 1) * patchH) / sig.gridH;
        if (py1 <= py0) py1 = std::min(relB, py0 + 1);

        for (int gx = 0; gx < sig.gridW; ++gx) {
            int px0 = relL + (gx * patchW) / sig.gridW;
            int px1 = relL + ((gx + 1) * patchW) / sig.gridW;
            if (px1 <= px0) px1 = std::min(relR, px0 + 1);

            uint32_t acc = 0;
            uint32_t cnt = 0;
            for (int py = py0; py < py1; ++py) {
                const uint8_t* row = bgra + static_cast<size_t>(py) * imgW * 4;
                for (int px = px0; px < px1; ++px) {
                    const uint8_t* p = row + px * 4;
                    acc += bgrToLum(p[0], p[1], p[2]);
                    ++cnt;
                }
            }
            uint8_t cell = cnt > 0 ? static_cast<uint8_t>((acc + (cnt >> 1)) / cnt) : 0;
            sig.lumGrid[static_cast<size_t>(gy * sig.gridW + gx)] = cell;
            sumLum += static_cast<double>(cell);
        }
    }

    sig.meanLum = static_cast<float>(sumLum / static_cast<double>(totalCells));

    double varAcc = 0.0;
    for (uint8_t v : sig.lumGrid) {
        double d = static_cast<double>(v) - static_cast<double>(sig.meanLum);
        varAcc += d * d;
    }
    sig.stdLum = static_cast<float>(std::sqrt(varAcc / static_cast<double>(totalCells)));

    // Estimate border background luminance using the perimeter cells of the sampled grid.
    std::vector<uint8_t> border;
    border.reserve(static_cast<size_t>((sig.gridW + sig.gridH) * 2));
    for (int gx = 0; gx < sig.gridW; ++gx) {
        border.push_back(sig.lumGrid[static_cast<size_t>(gx)]);
        border.push_back(sig.lumGrid[static_cast<size_t>((sig.gridH - 1) * sig.gridW + gx)]);
    }
    for (int gy = 1; gy + 1 < sig.gridH; ++gy) {
        border.push_back(sig.lumGrid[static_cast<size_t>(gy * sig.gridW)]);
        border.push_back(sig.lumGrid[static_cast<size_t>(gy * sig.gridW + (sig.gridW - 1))]);
    }
    sig.bgLum = static_cast<float>(computeMedianU8(border));

    // Extract foreground glyph-stroke ink mask relative to estimated border background.
    // Threshold adapts to local contrast so both crisp black-on-white and softer gray UI text work.
    const float inkThresh = std::max(14.0f, std::min(44.0f, sig.stdLum * 0.72f));
    sig.inkMask.assign(static_cast<size_t>(totalCells), 0);
    int posInk = 0;
    int negInk = 0;
    for (int i = 0; i < totalCells; ++i) {
        float diff = static_cast<float>(sig.lumGrid[static_cast<size_t>(i)]) - sig.bgLum;
        if (std::fabs(diff) >= inkThresh) {
            sig.inkMask[static_cast<size_t>(i)] = (diff > 0.0f) ? 2u : 1u; // 2=bright ink, 1=dark ink
            if (diff > 0.0f) ++posInk;
            else ++negInk;
        }
    }
    sig.inkPixelCount = posInk + negInk;
    if (posInk > negInk * 2 && posInk >= 3) {
        sig.inkPolarity = 1.0f;
    } else if (negInk > posInk * 2 && negInk >= 3) {
        sig.inkPolarity = -1.0f;
    } else {
        sig.inkPolarity = 0.0f;
    }

    sig.valid = true;
    return sig;
}

WordContentMatchResult evaluateWordContentMatch(const WordContentSignature& ref,
                                                const WordContentSignature& cur) {
    WordContentMatchResult res;
    if (!ref.valid || !cur.valid || ref.lumGrid.empty() || cur.lumGrid.empty()) {
        res.verdict = ContentMatchVerdict::Uncertain;
        res.zncc = 0.0f;
        res.inkF1 = 0.0f;
        return res;
    }
    if (ref.gridW != cur.gridW || ref.gridH != cur.gridH || ref.lumGrid.size() != cur.lumGrid.size()) {
        res.verdict = ContentMatchVerdict::Lost;
        res.zncc = 0.0f;
        res.inkF1 = 0.0f;
        return res;
    }

    const size_t n = ref.lumGrid.size();
    double dot = 0.0;
    double normA = 0.0;
    double normB = 0.0;
    double absDiffSum = 0.0;

    for (size_t i = 0; i < n; ++i) {
        double a = static_cast<double>(ref.lumGrid[i]) - static_cast<double>(ref.meanLum);
        double b = static_cast<double>(cur.lumGrid[i]) - static_cast<double>(cur.meanLum);
        dot += a * b;
        normA += a * a;
        normB += b * b;
        absDiffSum += std::fabs(static_cast<double>(ref.lumGrid[i]) - static_cast<double>(cur.lumGrid[i]));
    }

    res.meanAbsDiff = static_cast<float>(absDiffSum / static_cast<double>(n));
    res.stdRatio = (ref.stdLum > 0.5f) ? (cur.stdLum / ref.stdLum) : 1.0f;

    if (normA > 1e-4 && normB > 1e-4) {
        res.zncc = static_cast<float>(dot / std::sqrt(normA * normB));
    } else if (ref.stdLum < 5.0f && cur.stdLum < 5.0f) {
        res.zncc = (res.meanAbsDiff < 10.0f) ? 1.0f : 0.0f;
    } else {
        res.zncc = 0.0f;
    }

    // Bidirectional Dice / F1 overlap of polarity-matched glyph ink pixels:
    // High when the exact same letters stay in place (even if a 3D game background shifts behind them),
    // low when letters scroll, change into a different word, or disappear.
    int refInk = 0;
    int curInk = 0;
    int overlapInk = 0;
    const uint8_t wantCode = (ref.inkPolarity > 0.5f) ? 2u : ((ref.inkPolarity < -0.5f) ? 1u : 0u);
    for (size_t i = 0; i < n; ++i) {
        bool rIsInk = wantCode ? (ref.inkMask[i] == wantCode) : (ref.inkMask[i] != 0);
        bool cIsInk = wantCode ? (cur.inkMask[i] == wantCode) : (cur.inkMask[i] != 0);
        if (rIsInk) ++refInk;
        if (cIsInk) ++curInk;
        if (rIsInk && cIsInk && (wantCode || ref.inkMask[i] == cur.inkMask[i])) {
            ++overlapInk;
        }
    }
    if (refInk > 0 && curInk > 0) {
        res.inkF1 = (2.0f * static_cast<float>(overlapInk)) / static_cast<float>(refInk + curInk);
    } else if (refInk == 0 && curInk == 0) {
        res.inkF1 = (res.meanAbsDiff < 12.0f) ? 1.0f : 0.0f;
    } else {
        res.inkF1 = 0.0f;
    }

    // Very low-contrast reference patch (rare faint watermark text)
    if (ref.stdLum < 7.0f) {
        if (res.meanAbsDiff > 20.0f) {
            res.verdict = ContentMatchVerdict::Lost;
        } else if (res.meanAbsDiff > 11.0f) {
            res.verdict = ContentMatchVerdict::Uncertain;
        } else {
            res.verdict = ContentMatchVerdict::Intact;
        }
        return res;
    }

    // 1) Contrast collapsed dramatically -> text faded out or vanished into solid background
    if (cur.stdLum < 8.0f && res.stdRatio < 0.32f) {
        res.verdict = ContentMatchVerdict::Lost;
        return res;
    }

    // 2) Strong structural luminance match -> content is intact (even under dimming/tint changes)
    if (res.zncc >= 0.64f) {
        res.verdict = ContentMatchVerdict::Intact;
        return res;
    }

    // 3) Moving-background rescue for crisp game subtitles / translucent HUD overlays:
    // If the glyph strokes themselves match strongly with identical polarity, keep intact even when
    // background pixels behind the letters changed brightness/texture.
    if (refInk >= 6 && res.inkF1 >= 0.74f && res.zncc >= 0.42f) {
        res.verdict = ContentMatchVerdict::Intact;
        return res;
    }

    // 3b) Upper-body glyph invariance for web link hover underlines / bottom-edge focus rings:
    // A 1-2px underline at the bottom of a hovered link alters the bottom rows while leaving the
    // upper 75% of the glyph strokes intact; scrolling or text replacement disrupts the upper body too.
    if (ref.gridH >= 4 && res.stdRatio >= 0.45f) {
        const size_t upperN = static_cast<size_t>(ref.gridW) * static_cast<size_t>((ref.gridH * 3) / 4);
        if (upperN > 0 && upperN < n) {
            double uSumA = 0.0, uSumB = 0.0;
            for (size_t i = 0; i < upperN; ++i) {
                uSumA += static_cast<double>(ref.lumGrid[i]);
                uSumB += static_cast<double>(cur.lumGrid[i]);
            }
            const double uMeanA = uSumA / static_cast<double>(upperN);
            const double uMeanB = uSumB / static_cast<double>(upperN);
            double uDot = 0.0, uNormA = 0.0, uNormB = 0.0;
            int uRefInk = 0, uCurInk = 0, uOverlap = 0;
            for (size_t i = 0; i < upperN; ++i) {
                const double a = static_cast<double>(ref.lumGrid[i]) - uMeanA;
                const double b = static_cast<double>(cur.lumGrid[i]) - uMeanB;
                uDot += a * b; uNormA += a * a; uNormB += b * b;
                const bool rInk = wantCode ? (ref.inkMask[i] == wantCode) : (ref.inkMask[i] != 0);
                const bool cInk = wantCode ? (cur.inkMask[i] == wantCode) : (cur.inkMask[i] != 0);
                if (rInk) ++uRefInk;
                if (cInk) ++uCurInk;
                if (rInk && cInk && (wantCode || ref.inkMask[i] == cur.inkMask[i])) ++uOverlap;
            }
            const float uZncc = (uNormA > 1e-4 && uNormB > 1e-4)
                ? static_cast<float>(uDot / std::sqrt(uNormA * uNormB)) : 0.0f;
            const float uInkF1 = (uRefInk > 0 && uCurInk > 0)
                ? (2.0f * static_cast<float>(uOverlap)) / static_cast<float>(uRefInk + uCurInk) : 0.0f;
            if (uRefInk >= 6 && uInkF1 >= 0.80f && uZncc >= 0.58f) {
                res.verdict = ContentMatchVerdict::Intact;
                return res;
            }
        }
    }

    // 4) Unmistakable content loss (scrolled, moved, different word, scene cut)
    if (res.zncc < 0.40f && res.inkF1 < 0.56f) {
        res.verdict = ContentMatchVerdict::Lost;
        return res;
    }

    // 5) Moderate/borderline drop (e.g. partial software cursor or fleeting game bloom) ->
    // require consecutive confirmation so single-frame noise never causes flicker.
    res.verdict = ContentMatchVerdict::Uncertain;
    return res;
}

float computeHighlightFadeInMs(int holdMs, float elapsedSincePressMs, bool duringHoldWait) {
    const float clampedHold = std::max(50.0f, std::min(2000.0f, static_cast<float>(holdMs)));
    if (duringHoldWait) {
        const float elapsed = std::max(0.0f, elapsedSincePressMs);
        const float remaining = std::max(0.0f, clampedHold - elapsed);
        const float minSmooth = std::min(95.0f, clampedHold);
        return std::max(minSmooth, std::min(clampedHold, remaining));
    }
    return std::max(110.0f, std::min(260.0f, clampedHold));
}

NaturalStrokeSpec buildNaturalStrokeSpec(const RectI& wordRect,
                                         const RectI& monitorRect,
                                         uint32_t dpi) {
    NaturalStrokeSpec spec;
    if (wordRect.empty()) return spec;

    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    spec.dpiScale = scale;

    const float wordWDip = static_cast<float>(wordRect.width()) / scale;
    const float wordHDip = static_cast<float>(wordRect.height()) / scale;
    if (wordWDip < 1.0f || wordHDip < 1.0f) return spec;

    // Crisp typography-hugging marker padding (unified across Windows & macOS so adjacent words
    // across a single space and dense lines never suffer highlight overflow or collision)
    const float padLeftDip   = std::max(1.6f, std::min(3.4f, wordHDip * 0.11f));
    const float padRightDip  = std::max(1.6f, std::min(3.4f, wordHDip * 0.11f));
    const float padTopDip    = std::max(0.8f, std::min(1.8f, wordHDip * 0.052f));
    const float padBottomDip = std::max(0.95f, std::min(2.1f, wordHDip * 0.062f));

    // Chisel-tip slant (right-handed highlighter pen angle)
    const float slantDip = std::max(0.8f, std::min(1.8f, wordHDip * 0.07f));
    const float underlineThickDip = std::max(1.25f, std::min(2.0f, wordHDip * 0.075f));

    // Compact outer safety halo for feathered ink-bleed glow + organic curve swell
    const float safeX = padLeftDip + slantDip + 3.5f;
    const float safeTop = padTopDip + 3.5f;
    const float safeBot = padBottomDip + underlineThickDip + 4.0f;

    int sLeft   = wordRect.left   - static_cast<int>(std::ceil(safeX * scale));
    int sTop    = wordRect.top    - static_cast<int>(std::ceil(safeTop * scale));
    int sRight  = wordRect.right  + static_cast<int>(std::ceil((padRightDip + slantDip + 3.5f) * scale));
    int sBottom = wordRect.bottom + static_cast<int>(std::ceil(safeBot * scale));

    if (!monitorRect.empty()) {
        sLeft   = std::max(monitorRect.left,   sLeft);
        sTop    = std::max(monitorRect.top,    sTop);
        sRight  = std::min(monitorRect.right,  sRight);
        sBottom = std::min(monitorRect.bottom, sBottom);
    }
    if (sRight <= sLeft + 2 || sBottom <= sTop + 2) return spec;

    spec.surfaceLeftPx   = sLeft;
    spec.surfaceTopPx    = sTop;
    spec.surfaceWidthPx  = sRight - sLeft;
    spec.surfaceHeightPx = sBottom - sTop;
    spec.surfaceWidthDip  = static_cast<float>(spec.surfaceWidthPx) / scale;
    spec.surfaceHeightDip = static_cast<float>(spec.surfaceHeightPx) / scale;

    spec.wordLocalDip = {
        static_cast<float>(wordRect.left   - sLeft) / scale,
        static_cast<float>(wordRect.top    - sTop)  / scale,
        static_cast<float>(wordRect.right  - sLeft) / scale,
        static_cast<float>(wordRect.bottom - sTop)  / scale
    };

    const float wl = spec.wordLocalDip.left;
    const float wt = spec.wordLocalDip.top;
    const float wr = spec.wordLocalDip.right;
    const float wb = spec.wordLocalDip.bottom;

    // Subtle deterministic hand-drawn micro-undulation (keeps stroke alive & natural, never wobbly)
    const uint32_t h = hashWordRect(wordRect);
    const float waveAmp = std::max(0.25f, std::min(0.65f, wordHDip * 0.028f));
    const float u0 = hashSignedUnit(h, 0)  * waveAmp;
    const float u1 = hashSignedUnit(h, 8)  * waveAmp;
    const float u2 = hashSignedUnit(h, 16) * waveAmp;
    const float u3 = hashSignedUnit(h, 24) * waveAmp;

    const float bodyL = wl - padLeftDip;
    const float bodyR = wr + padRightDip;
    const float bodyT = wt - padTopDip;
    const float bodyB = wb + padBottomDip;
    const float bodyW = std::max(6.0f, bodyR - bodyL);

    // Chisel-tip silhouette: top edge shifted slightly right relative to bottom edge
    const float halfSlant = slantDip * 0.5f;
    spec.topStart = { bodyL + halfSlant, bodyT + u0 * 0.30f };
    spec.topEnd   = { bodyR + halfSlant, bodyT - u1 * 0.30f };
    spec.botEnd   = { bodyR - halfSlant, bodyB + u2 * 0.30f };
    spec.botStart = { bodyL - halfSlant, bodyB - u3 * 0.30f };

    // Smooth organic cubic Bézier curves across top and bottom edges
    spec.topCtrl1 = {
        spec.topStart.x + bodyW * 0.33f,
        bodyT - waveAmp * 0.35f + u1 * 0.45f
    };
    spec.topCtrl2 = {
        spec.topStart.x + bodyW * 0.67f,
        bodyT - waveAmp * 0.20f + u2 * 0.45f
    };
    spec.botCtrl1 = {
        spec.botEnd.x - bodyW * 0.33f,
        bodyB + waveAmp * 0.30f + u3 * 0.40f
    };
    spec.botCtrl2 = {
        spec.botEnd.x - bodyW * 0.67f,
        bodyB + waveAmp * 0.22f + u0 * 0.40f
    };

    // Softly rounded chisel-tip ends (quadratic control points bowed gently outward)
    const float endBow = std::max(0.65f, std::min(1.25f, wordHDip * 0.048f));
    spec.rightCtrl = {
        (spec.topEnd.x + spec.botEnd.x) * 0.5f + endBow,
        (spec.topEnd.y + spec.botEnd.y) * 0.5f
    };
    spec.leftCtrl = {
        (spec.topStart.x + spec.botStart.x) * 0.5f - endBow,
        (spec.topStart.y + spec.botStart.y) * 0.5f
    };

    // Tapered hand-drawn accent stroke hugging right below the word baseline
    const float ulInset = std::min(1.6f, bodyW * 0.05f);
    const float ulY = wb + padBottomDip * 0.55f + 0.3f;
    const float ulArch = std::max(0.20f, std::min(0.55f, wordHDip * 0.022f));
    spec.underlineStart = { bodyL - halfSlant * 0.25f + ulInset, ulY + ulArch * 0.20f };
    spec.underlineEnd   = { bodyR - halfSlant * 0.25f - ulInset, ulY - ulArch * 0.10f };
    spec.underlineCtrl1 = {
        spec.underlineStart.x + (spec.underlineEnd.x - spec.underlineStart.x) * 0.33f,
        ulY + ulArch * (0.45f + 0.30f * hashSignedUnit(h, 4))
    };
    spec.underlineCtrl2 = {
        spec.underlineStart.x + (spec.underlineEnd.x - spec.underlineStart.x) * 0.67f,
        ulY + ulArch * (0.35f + 0.30f * hashSignedUnit(h, 12))
    };
    spec.underlineThicknessDip = underlineThickDip;

    spec.inkLeftDip  = std::max(0.0f, spec.botStart.x - endBow - 0.55f);
    spec.inkRightDip = std::min(spec.surfaceWidthDip, spec.topEnd.x + endBow + 0.55f);
    spec.valid = true;
    return spec;
}

MultiStrokeLayout buildMultiStrokeLayout(const std::vector<RectI>& wordRects,
                                         const RectI& monitorRect,
                                         uint32_t dpi) {
    MultiStrokeLayout out;
    for (const auto& r : wordRects) {
        if (r.empty()) continue;
        NaturalStrokeSpec s = buildNaturalStrokeSpec(r, monitorRect, dpi);
        if (s.valid) out.segments.push_back(std::move(s));
    }
    if (out.segments.empty()) return out;
    std::sort(out.segments.begin(), out.segments.end(), [](const NaturalStrokeSpec& a, const NaturalStrokeSpec& b) {
        return (a.surfaceTopPx != b.surfaceTopPx) ? (a.surfaceTopPx < b.surfaceTopPx) : (a.surfaceLeftPx < b.surfaceLeftPx);
    });
    int minL = out.segments[0].surfaceLeftPx, minT = out.segments[0].surfaceTopPx;
    int maxR = minL + out.segments[0].surfaceWidthPx, maxB = minT + out.segments[0].surfaceHeightPx;
    for (size_t i = 1; i < out.segments.size(); ++i) {
        minL = std::min(minL, out.segments[i].surfaceLeftPx);
        minT = std::min(minT, out.segments[i].surfaceTopPx);
        maxR = std::max(maxR, out.segments[i].surfaceLeftPx + out.segments[i].surfaceWidthPx);
        maxB = std::max(maxB, out.segments[i].surfaceTopPx + out.segments[i].surfaceHeightPx);
    }
    out.dpiScale = out.segments[0].dpiScale;
    out.surfaceLeftPx = minL;
    out.surfaceTopPx = minT;
    out.surfaceWidthPx = std::max(1, maxR - minL);
    out.surfaceHeightPx = std::max(1, maxB - minT);
    out.surfaceWidthDip = static_cast<float>(out.surfaceWidthPx) / out.dpiScale;
    out.surfaceHeightDip = static_cast<float>(out.surfaceHeightPx) / out.dpiScale;
    for (auto& s : out.segments) {
        const float dx = static_cast<float>(s.surfaceLeftPx - minL) / out.dpiScale;
        const float dy = static_cast<float>(s.surfaceTopPx - minT) / out.dpiScale;
        auto sh = [&](PointF& p) { p.x += dx; p.y += dy; };
        sh(s.topStart); sh(s.topCtrl1); sh(s.topCtrl2); sh(s.topEnd); sh(s.rightCtrl);
        sh(s.botEnd); sh(s.botCtrl1); sh(s.botCtrl2); sh(s.botStart); sh(s.leftCtrl);
        sh(s.underlineStart); sh(s.underlineCtrl1); sh(s.underlineCtrl2); sh(s.underlineEnd);
        s.wordLocalDip.left += dx; s.wordLocalDip.right += dx;
        s.wordLocalDip.top += dy; s.wordLocalDip.bottom += dy;
        s.inkLeftDip += dx; s.inkRightDip += dx;
        s.surfaceLeftPx = minL; s.surfaceTopPx = minT;
        s.surfaceWidthPx = out.surfaceWidthPx; s.surfaceHeightPx = out.surfaceHeightPx;
        s.surfaceWidthDip = out.surfaceWidthDip; s.surfaceHeightDip = out.surfaceHeightDip;
    }
    out.valid = true;
    return out;
}

RectI refineOcrWordRectToInk(const CapturedImage& img, const OcrHit& hit) {
    const std::string& boxWord = !hit.hoveredWordPart.empty() ? hit.hoveredWordPart : hit.word;
    if (!img.valid() || hit.wordRect.empty() || boxWord.empty()) return hit.wordRect;

    const float pxScale = std::max(1.0f, img.pixelScale);
    auto toPxRect = [&](const RectI& sr) -> RectI {
        int l = std::max(0, std::min(img.width - 1, static_cast<int>(std::floor((sr.left - img.screenX) * pxScale))));
        int t = std::max(0, std::min(img.height - 1, static_cast<int>(std::floor((sr.top - img.screenY) * pxScale))));
        int r = std::max(l + 1, std::min(img.width, static_cast<int>(std::ceil((sr.right - img.screenX) * pxScale))));
        int b = std::max(t + 1, std::min(img.height, static_cast<int>(std::ceil((sr.bottom - img.screenY) * pxScale))));
        return { l, t, r, b };
    };
    auto toScreenRect = [&](int lPx, int tPx, int rPx, int bPx) -> RectI {
        return {
            img.screenX + static_cast<int>(std::floor(static_cast<double>(lPx) / pxScale)),
            img.screenY + static_cast<int>(std::floor(static_cast<double>(tPx) / pxScale)),
            img.screenX + static_cast<int>(std::ceil(static_cast<double>(rPx) / pxScale)),
            img.screenY + static_cast<int>(std::ceil(static_cast<double>(bPx) / pxScale))
        };
    };

    // Detect if `hit.word` came from a sub-token slice inside a larger OCR word box (e.g. quotes, parens,
    // brackets, CJK corner quotes 「現在地」, code calls mgr.gradient(loss), or mixed CJK+Latin boxes).
    std::string parentText;
    RectI parentScreenRect = hit.wordRect;
    bool isSubToken = false;

    const int hitMidX = (hit.wordRect.left + hit.wordRect.right) / 2;
    const int hitMidY = (hit.wordRect.top + hit.wordRect.bottom) / 2;
    for (const auto& wb : hit.lineWords) {
        if (wb.screenRect.empty() || wb.text.empty()) continue;
        if (wb.screenRect.contains(hitMidX, hitMidY, 2, 2) &&
            wb.screenRect.left <= hit.wordRect.left + 2 &&
            wb.screenRect.right >= hit.wordRect.right - 2) {
            if (wb.text != boxWord) {
                parentText = wb.text;
                parentScreenRect = wb.screenRect;
                isSubToken = true;
            }
            break;
        }
    }
    if (!isSubToken && hit.hoveredWordPart.empty() && !hit.rawToken.empty() && hit.rawToken != hit.word) {
        parentText = hit.rawToken;
        isSubToken = true;
    }

    const RectI pPx = toPxRect(parentScreenRect);
    if (pPx.width() < 3 || pPx.height() < 4) return hit.wordRect;

    // Sample local background median RGB from a 2-3px ring immediately outside `pPx`
    const int ring = std::max(2, static_cast<int>(std::lround(2.5f * pxScale)));
    const int ox0 = std::max(0, pPx.left - ring);
    const int oy0 = std::max(0, pPx.top - ring);
    const int ox1 = std::min(img.width - 1, pPx.right + ring - 1);
    const int oy1 = std::min(img.height - 1, pPx.bottom + ring - 1);
    std::vector<uint8_t> rs, gs, bs;
    rs.reserve(128); gs.reserve(128); bs.reserve(128);
    auto pushBg = [&](int x, int y) {
        const size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
        bs.push_back(img.bgra[idx + 0]);
        gs.push_back(img.bgra[idx + 1]);
        rs.push_back(img.bgra[idx + 2]);
    };
    const int stepX = std::max(1, (ox1 - ox0) / 28);
    const int stepY = std::max(1, (oy1 - oy0) / 12);
    for (int x = ox0; x <= ox1; x += stepX) { pushBg(x, oy0); pushBg(x, oy1); }
    for (int y = oy0 + stepY; y < oy1; y += stepY) { pushBg(ox0, y); pushBg(ox1, y); }
    if (rs.empty()) return hit.wordRect;

    const int bgR = computeMedianU8(rs);
    const int bgG = computeMedianU8(gs);
    const int bgB = computeMedianU8(bs);

    const int pw = pPx.width();
    const int ph = pPx.height();
    int maxContrast = 0;
    for (int y = pPx.top; y < pPx.bottom; ++y) {
        const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
        for (int x = pPx.left; x < pPx.right; ++x) {
            const int c = std::abs(static_cast<int>(row[x * 4 + 0]) - bgB) +
                          std::abs(static_cast<int>(row[x * 4 + 1]) - bgG) +
                          std::abs(static_cast<int>(row[x * 4 + 2]) - bgR);
            if (c > maxContrast) maxContrast = c;
        }
    }
    if (maxContrast < 42) return hit.wordRect;
    const int pixThr = std::max(34, std::min(110, (maxContrast * 28) / 100));

    // Build horizontal column contrast profile and tight box vertical ink span across `pPx`
    std::vector<int> colInk(static_cast<size_t>(pw), 0);
    int rawInkT = ph, rawInkB = 0;
    for (int y = pPx.top; y < pPx.bottom; ++y) {
        const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
        bool rowHasInk = false;
        for (int x = pPx.left; x < pPx.right; ++x) {
            const int c = std::abs(static_cast<int>(row[x * 4 + 0]) - bgB) +
                          std::abs(static_cast<int>(row[x * 4 + 1]) - bgG) +
                          std::abs(static_cast<int>(row[x * 4 + 2]) - bgR);
            if (c >= pixThr) {
                colInk[static_cast<size_t>(x - pPx.left)] += c;
                rowHasInk = true;
            }
        }
        if (rowHasInk) {
            const int ry = y - pPx.top;
            if (ry < rawInkT) rawInkT = ry;
            if (ry + 1 > rawInkB) rawInkB = ry + 1;
        }
    }

    int boxInkL = 0;
    while (boxInkL < pw && colInk[static_cast<size_t>(boxInkL)] == 0) ++boxInkL;
    int boxInkR = pw;
    while (boxInkR > boxInkL && colInk[static_cast<size_t>(boxInkR - 1)] == 0) --boxInkR;
    if (boxInkR <= boxInkL + 1 || rawInkB <= rawInkT) return hit.wordRect;

    // Strip tiny outer neighbor-word bleed slivers ONLY when a bloated single-word OCR box clipped
    // 1-3px into an adjacent word right at the outer box boundary (`boxInkL <= 1` or `boxInkR >= pw - 1`)
    // across a genuine inter-word blank space gap (never mistaking an internal narrow letter like 'l').
    if (!isSubToken) {
        const int rawInkH = std::max(6, rawInkB - rawInkT);
        const int minSpaceCols = std::max(3, static_cast<int>(std::lround(rawInkH * 0.22f)));
        const int maxSliverCols = std::max(2, std::min(pw / 6, static_cast<int>(std::lround(4.0f * pxScale))));
        if (boxInkL <= 1) {
            int lEnd = boxInkL;
            while (lEnd < boxInkR && colInk[static_cast<size_t>(lEnd)] > 0) ++lEnd;
            if (lEnd - boxInkL <= maxSliverCols) {
                int gapEnd = lEnd;
                while (gapEnd < boxInkR && colInk[static_cast<size_t>(gapEnd)] == 0) ++gapEnd;
                if (gapEnd - lEnd >= minSpaceCols && (boxInkR - gapEnd) > (lEnd - boxInkL) * 3) {
                    boxInkL = gapEnd;
                }
            }
        }
        if (boxInkR >= pw - 1) {
            int rStart = boxInkR;
            while (rStart > boxInkL && colInk[static_cast<size_t>(rStart - 1)] > 0) --rStart;
            if (boxInkR - rStart <= maxSliverCols) {
                int gapStart = rStart;
                while (gapStart > boxInkL && colInk[static_cast<size_t>(gapStart - 1)] == 0) --gapStart;
                if (rStart - gapStart >= minSpaceCols && (gapStart - boxInkL) > (boxInkR - rStart) * 3) {
                    boxInkR = gapStart;
                }
            }
        }
    }

    int subL = boxInkL;
    int subR = boxInkR;

    if (isSubToken && !parentText.empty()) {
        const std::string normParent = normalizeQuotesAndHyphens(parentText);
        const std::string normWord = normalizeQuotesAndHyphens(boxWord);
        const bool trMode = hasTurkishSpecificChars(normParent) || hasTurkishSpecificChars(normWord);

        // Compute cumulative calibrated em-width along `normParent`
        std::vector<float> byteToEm(normParent.size() + 1, 0.0f);
        float accEm = 0.0f;
        for (size_t pos = 0; pos < normParent.size(); ) {
            size_t b0 = pos;
            uint32_t cp = decodeUtf8Codepoint(normParent, pos);
            float w = visualEmWidthOfCp(cp);
            for (size_t k = b0; k < pos; ++k) byteToEm[k] = accEm;
            accEm += w;
            byteToEm[pos] = accEm;
        }

        if (accEm > 0.05f && !normWord.empty()) {
            const RectI hitPx = toPxRect(hit.wordRect);
            const float targetCenterRel = static_cast<float>((hitPx.left + hitPx.right) * 0.5 - pPx.left);
            size_t bestPos = std::string::npos;
            size_t matchLen = normWord.size();
            float bestCenterDist = std::numeric_limits<float>::max();

            auto considerMatches = [&](const std::string& hay, const std::string& needle) {
                if (needle.empty() || hay.size() != normParent.size()) return;
                size_t from = 0;
                while ((from = hay.find(needle, from)) != std::string::npos) {
                    const float e0 = byteToEm[from];
                    const float e1 = byteToEm[std::min(normParent.size(), from + needle.size())];
                    const float midPx = boxInkL + ((e0 + e1) * 0.5f / accEm) * (boxInkR - boxInkL);
                    const float d = std::fabs(midPx - targetCenterRel);
                    if (d < bestCenterDist) {
                        bestCenterDist = d;
                        bestPos = from;
                        matchLen = needle.size();
                    }
                    from += 1;
                }
            };
            considerMatches(normParent, normWord);
            if (bestPos == std::string::npos) {
                considerMatches(toLowerUtf8(normParent, trMode), toLowerUtf8(normWord, trMode));
            }

            if (bestPos != std::string::npos) {
                const float e0 = byteToEm[bestPos];
                const float e1 = byteToEm[std::min(normParent.size(), bestPos + matchLen)];
                const int inkSpanW = boxInkR - boxInkL;
                const int projL = boxInkL + static_cast<int>(std::lround((e0 / accEm) * inkSpanW));
                const int projR = boxInkL + static_cast<int>(std::lround((e1 / accEm) * inkSpanW));
                const bool touchesLeftEdge = (e0 <= 1e-4f);
                const bool touchesRightEdge = (e1 >= accEm - 1e-4f);

                int maxCol = 1;
                for (int x = boxInkL; x < boxInkR; ++x) {
                    if (colInk[static_cast<size_t>(x)] > maxCol) maxCol = colInk[static_cast<size_t>(x)];
                }
                const int radius = std::max(4, static_cast<int>(std::lround(ph * 0.45f)));
                const int lowFloor = maxCol / 14;
                const int projMid = (projL + projR) / 2;
                auto findBestValley = [&](int projX, int minX, int maxX) -> int {
                    int lo = std::max(minX, projX - radius);
                    int hi = std::min(maxX, projX + radius);
                    int bestX = std::max(minX, std::min(maxX, projX));
                    float bestScore = std::numeric_limits<float>::max();
                    for (int x = lo; x <= hi; ++x) {
                        const int v = (x >= 0 && x < pw) ? colInk[static_cast<size_t>(x)] : 0;
                        int runW = 0;
                        if (v <= lowFloor) {
                            int rl = x, rr = x;
                            while (rl > lo && colInk[static_cast<size_t>(rl - 1)] <= lowFloor) --rl;
                            while (rr + 1 <= hi && colInk[static_cast<size_t>(rr + 1)] <= lowFloor) ++rr;
                            runW = rr - rl + 1;
                        }
                        const float normInk = static_cast<float>(v) / static_cast<float>(maxCol);
                        const float distPen = 0.026f * static_cast<float>(std::abs(x - projX));
                        // Prefer wider wrapper-to-word valleys over 1px intra-quote tick splits,
                        // and gently prefer the valley side closer to the target word center.
                        const float widthBonus = 0.065f * static_cast<float>(std::min(8, runW));
                        const float centerDistPen = 0.004f * static_cast<float>(std::abs(x - projMid));
                        const float score = normInk + distPen + centerDistPen - widthBonus;
                        if (score < bestScore) {
                            bestScore = score;
                            bestX = x;
                        }
                    }
                    return bestX;
                };

                int candL = touchesLeftEdge ? boxInkL : findBestValley(projL, boxInkL, std::max(boxInkL, projR - 2));
                int candR = touchesRightEdge ? boxInkR : findBestValley(projR, std::min(boxInkR, candL + 2), boxInkR);

                // Trim blank/fringe outer columns and strip disconnected 2D outer quote/comma/hyphen
                // components that fail to span the word's measured [xTopY..baselineY] body band.
                // Doing this in 2D (rather than 1D column projection) keeps monospace foot serifs (e.g.
                // Consolas 'l' at y=baseline) completely separate from adjacent top curly quotes (y=ascender).
                const int wSpan = candR - candL;
                const int hSpan = rawInkB - rawInkT;
                if (wSpan > 3 && hSpan >= 6) {
                    const int coreThr = std::max(pixThr, (maxContrast * 38) / 100);
                    std::vector<uint8_t> mask(static_cast<size_t>(wSpan * hSpan), 0);
                    bool hasCore = false;
                    for (int ry = 0; ry < hSpan; ++ry) {
                        const uint8_t* row = img.bgra.data() + static_cast<size_t>(pPx.top + rawInkT + ry) * img.width * 4;
                        for (int rx = 0; rx < wSpan; ++rx) {
                            const int ax = pPx.left + candL + rx;
                            const int c = std::abs(static_cast<int>(row[ax * 4 + 0]) - bgB) +
                                          std::abs(static_cast<int>(row[ax * 4 + 1]) - bgG) +
                                          std::abs(static_cast<int>(row[ax * 4 + 2]) - bgR);
                            if (c >= coreThr) {
                                mask[static_cast<size_t>(ry * wSpan + rx)] = 2;
                                hasCore = true;
                            } else if (c >= pixThr) {
                                mask[static_cast<size_t>(ry * wSpan + rx)] = 1;
                            }
                        }
                    }

                    const uint8_t seedLevel = hasCore ? 2 : 1;
                    struct Comp2D { int minX, maxX, minY, maxY; };
                    std::vector<Comp2D> comps;
                    std::vector<uint8_t> vis(mask.size(), 0);
                    std::vector<int> q;
                    q.reserve(128);
                    for (int sy = 0; sy < hSpan; ++sy) {
                        for (int sx = 0; sx < wSpan; ++sx) {
                            const size_t sIdx = static_cast<size_t>(sy * wSpan + sx);
                            if (vis[sIdx] || mask[sIdx] < seedLevel) continue;
                            vis[sIdx] = 1;
                            q.clear();
                            q.push_back(static_cast<int>(sIdx));
                            Comp2D comp{ sx, sx + 1, sy, sy + 1 };
                            for (size_t qi = 0; qi < q.size(); ++qi) {
                                const int cur = q[qi];
                                const int cx = cur % wSpan;
                                const int cy = cur / wSpan;
                                comp.minX = std::min(comp.minX, cx);
                                comp.maxX = std::max(comp.maxX, cx + 1);
                                comp.minY = std::min(comp.minY, cy);
                                comp.maxY = std::max(comp.maxY, cy + 1);
                                for (int dy = -1; dy <= 1; ++dy) {
                                    const int ny = cy + dy;
                                    if (ny < 0 || ny >= hSpan) continue;
                                    for (int dx = -1; dx <= 1; ++dx) {
                                        const int nx = cx + dx;
                                        if (nx < 0 || nx >= wSpan) continue;
                                        const size_t nIdx = static_cast<size_t>(ny * wSpan + nx);
                                        if (!vis[nIdx] && mask[nIdx] >= seedLevel) {
                                            vis[nIdx] = 1;
                                            q.push_back(static_cast<int>(nIdx));
                                        }
                                    }
                                }
                            }
                            comps.push_back(comp);
                        }
                    }

                    if (!comps.empty()) {
                        int totalW = 0;
                        for (const auto& c : comps) totalW += std::max(1, c.maxX - c.minX);

                        auto weightedPercentile = [&](bool useMaxY, int pct) -> int {
                            std::vector<std::pair<int, int>> vals;
                            vals.reserve(comps.size());
                            for (const auto& c : comps) {
                                vals.push_back({ useMaxY ? c.maxY : c.minY, std::max(1, c.maxX - c.minX) });
                            }
                            std::sort(vals.begin(), vals.end(),
                                      [](const auto& a, const auto& b) { return a.first < b.first; });
                            const int target = (totalW * pct) / 100;
                            int acc = 0;
                            for (const auto& kv : vals) {
                                acc += kv.second;
                                if (acc >= target) return kv.first;
                            }
                            return vals.back().first;
                        };

                        const int xTopY = weightedPercentile(false, 65);
                        const int baselineY = std::max(xTopY + 3, weightedPercentile(true, 50));
                        const int xSpan = std::max(3, baselineY - xTopY);
                        const int topQuoteMaxY = baselineY - std::max(2, (xSpan * 30) / 100);
                        const int botPunctMinY = xTopY + std::max(2, (xSpan * 52) / 100);
                        const int maxPunctW = std::max(4, (hSpan * 55) / 100);

                        int allMinX = wSpan, allMaxX = 0;
                        int anchMinX = wSpan, anchMaxX = 0;
                        for (size_t i = 0; i < comps.size(); ++i) {
                            const auto& c = comps[i];
                            allMinX = std::min(allMinX, c.minX);
                            allMaxX = std::max(allMaxX, c.maxX);
                            const int cW = std::max(1, c.maxX - c.minX);
                            int uMinY = c.minY;
                            int uMaxY = c.maxY;
                            for (size_t j = 0; j < comps.size(); ++j) {
                                if (j == i) continue;
                                const int oW = std::max(1, comps[j].maxX - comps[j].minX);
                                const int ov = std::min(c.maxX, comps[j].maxX) - std::max(c.minX, comps[j].minX);
                                if (ov > 0 && ov * 2 >= std::min(cW, oW)) {
                                    uMinY = std::min(uMinY, comps[j].minY);
                                    uMaxY = std::max(uMaxY, comps[j].maxY);
                                }
                            }
                            const bool floatingPunct = (cW <= maxPunctW) &&
                                                       (uMaxY <= topQuoteMaxY || uMinY >= botPunctMinY);
                            if (!floatingPunct) {
                                anchMinX = std::min(anchMinX, c.minX);
                                anchMaxX = std::max(anchMaxX, c.maxX);
                            }
                        }

                        if (anchMinX < anchMaxX) {
                            // Restore 1px anti-aliased `pixThr` halo directly touching the anchored core edge
                            if (seedLevel == 2 && anchMinX > 0) {
                                bool haloL = false;
                                for (int ry = 0; ry < hSpan && !haloL; ++ry) {
                                    if (mask[static_cast<size_t>(ry * wSpan + anchMinX)] == 2) {
                                        for (int dy = -1; dy <= 1; ++dy) {
                                            const int ny = ry + dy;
                                            if (ny >= 0 && ny < hSpan &&
                                                mask[static_cast<size_t>(ny * wSpan + (anchMinX - 1))] >= 1) {
                                                haloL = true;
                                                break;
                                            }
                                        }
                                    }
                                }
                                if (haloL) --anchMinX;
                            }
                            if (seedLevel == 2 && anchMaxX < wSpan) {
                                bool haloR = false;
                                for (int ry = 0; ry < hSpan && !haloR; ++ry) {
                                    if (mask[static_cast<size_t>(ry * wSpan + (anchMaxX - 1))] == 2) {
                                        for (int dy = -1; dy <= 1; ++dy) {
                                            const int ny = ry + dy;
                                            if (ny >= 0 && ny < hSpan &&
                                                mask[static_cast<size_t>(ny * wSpan + anchMaxX)] >= 1) {
                                                haloR = true;
                                                break;
                                            }
                                        }
                                    }
                                }
                                if (haloR) ++anchMaxX;
                            }

                            const int newL = candL + (touchesLeftEdge ? allMinX : anchMinX);
                            const int newR = candL + (touchesRightEdge ? allMaxX : anchMaxX);
                            if (newR > newL + 1) {
                                candL = newL;
                                candR = newR;
                            }
                        }
                    }
                }

                const int projW = std::max(2, projR - projL);
                const int candW = candR - candL;
                if (candW >= (projW * 55) / 100 && candW <= (projW * 155) / 100 + 4) {
                    subL = candL;
                    subR = candR;
                } else {
                    subL = std::max(boxInkL, std::min(boxInkR - 1, projL));
                    subR = std::max(subL + 1, std::min(boxInkR, projR));
                }
            }
        }
    }

    // Tighten vertical top/bottom bounds strictly across the target word's horizontal ink span `[subL, subR)`
    const int absL = pPx.left + subL;
    const int absR = pPx.left + subR;
    std::vector<int> rowHits(static_cast<size_t>(ph), 0);
    for (int y = pPx.top; y < pPx.bottom; ++y) {
        const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
        int hits = 0;
        for (int x = absL; x < absR; ++x) {
            const int c = std::abs(static_cast<int>(row[x * 4 + 0]) - bgB) +
                          std::abs(static_cast<int>(row[x * 4 + 1]) - bgG) +
                          std::abs(static_cast<int>(row[x * 4 + 2]) - bgR);
            if (c >= pixThr) ++hits;
        }
        rowHits[static_cast<size_t>(y - pPx.top)] = hits;
    }

    int subT = 0;
    while (subT < ph && rowHits[static_cast<size_t>(subT)] == 0) ++subT;
    int subB = ph;
    while (subB > subT && rowHits[static_cast<size_t>(subB - 1)] == 0) --subB;
    if (subB <= subT + 2) return hit.wordRect;

    RectI refined = toScreenRect(absL, pPx.top + subT, absR, pPx.top + subB);
    return refined.empty() ? hit.wordRect : refined;
}

} // namespace hoverdict

