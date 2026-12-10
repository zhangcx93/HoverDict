#include "ui/word_highlight_core.h"

#include <algorithm>
#include <cmath>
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

    // Proportional marker padding (tight vertically so adjacent lines in dense PDFs never collide)
    const float padLeftDip   = std::max(4.5f, std::min(12.0f, wordHDip * 0.22f));
    const float padRightDip  = std::max(4.5f, std::min(12.0f, wordHDip * 0.22f));
    const float padTopDip    = std::max(1.6f, std::min(5.0f,  wordHDip * 0.08f));
    const float padBottomDip = std::max(2.0f, std::min(5.5f,  wordHDip * 0.10f));

    // Chisel-tip slant (right-handed highlighter pen angle)
    const float slantDip = std::max(2.0f, std::min(5.2f, wordHDip * 0.14f));
    const float underlineThickDip = std::max(1.45f, std::min(2.6f, wordHDip * 0.082f));

    // Generous outer safety halo for soft feathered ink-bleed glow + organic curve swell
    const float safeX = padLeftDip + slantDip + 6.0f;
    const float safeTop = padTopDip + 5.0f;
    const float safeBot = padBottomDip + underlineThickDip + 6.0f;

    int sLeft   = wordRect.left   - static_cast<int>(std::ceil(safeX * scale));
    int sTop    = wordRect.top    - static_cast<int>(std::ceil(safeTop * scale));
    int sRight  = wordRect.right  + static_cast<int>(std::ceil((padRightDip + slantDip + 6.0f) * scale));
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
    const float waveAmp = std::max(0.45f, std::min(1.15f, wordHDip * 0.042f));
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
    spec.topStart = { bodyL + halfSlant, bodyT + u0 * 0.35f };
    spec.topEnd   = { bodyR + halfSlant, bodyT - u1 * 0.35f };
    spec.botEnd   = { bodyR - halfSlant, bodyB + u2 * 0.35f };
    spec.botStart = { bodyL - halfSlant, bodyB - u3 * 0.35f };

    // Smooth organic cubic Bézier curves across top and bottom edges
    spec.topCtrl1 = {
        spec.topStart.x + bodyW * 0.32f,
        bodyT - waveAmp * 0.45f + u1 * 0.55f
    };
    spec.topCtrl2 = {
        spec.topStart.x + bodyW * 0.68f,
        bodyT - waveAmp * 0.25f + u2 * 0.55f
    };
    spec.botCtrl1 = {
        spec.botEnd.x - bodyW * 0.32f,
        bodyB + waveAmp * 0.40f + u3 * 0.50f
    };
    spec.botCtrl2 = {
        spec.botEnd.x - bodyW * 0.68f,
        bodyB + waveAmp * 0.30f + u0 * 0.50f
    };

    // Softly rounded chisel-tip ends (quadratic control points bowed gently outward)
    const float endBow = std::max(1.4f, std::min(3.4f, wordHDip * 0.11f));
    spec.rightCtrl = {
        (spec.topEnd.x + spec.botEnd.x) * 0.5f + endBow,
        (spec.topEnd.y + spec.botEnd.y) * 0.5f
    };
    spec.leftCtrl = {
        (spec.topStart.x + spec.botStart.x) * 0.5f - endBow,
        (spec.topStart.y + spec.botStart.y) * 0.5f
    };

    // Tapered hand-drawn accent stroke hugging right below the word baseline
    const float ulInset = std::min(2.5f, bodyW * 0.06f);
    const float ulY = wb + padBottomDip * 0.65f + 0.4f;
    const float ulArch = std::max(0.35f, std::min(0.95f, wordHDip * 0.032f));
    spec.underlineStart = { bodyL - halfSlant * 0.35f + ulInset, ulY + ulArch * 0.25f };
    spec.underlineEnd   = { bodyR - halfSlant * 0.35f - ulInset, ulY - ulArch * 0.15f };
    spec.underlineCtrl1 = {
        spec.underlineStart.x + (spec.underlineEnd.x - spec.underlineStart.x) * 0.33f,
        ulY + ulArch * (0.45f + 0.35f * hashSignedUnit(h, 4))
    };
    spec.underlineCtrl2 = {
        spec.underlineStart.x + (spec.underlineEnd.x - spec.underlineStart.x) * 0.67f,
        ulY + ulArch * (0.35f + 0.35f * hashSignedUnit(h, 12))
    };
    spec.underlineThicknessDip = underlineThickDip;

    spec.inkLeftDip  = std::max(0.0f, spec.botStart.x - endBow - 2.0f);
    spec.inkRightDip = std::min(spec.surfaceWidthDip, spec.topEnd.x + endBow + 2.0f);
    spec.valid = true;
    return spec;
}

} // namespace hoverdict

