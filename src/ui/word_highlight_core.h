#pragma once

#include "common/types.h"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

// Visual backdrop summary sampled around the picked word so the translucent
// highlighter stroke adapts harmoniously to light pages, dark games/IDEs,
// and saturated blue/cyan UI buttons.
struct WordBackdropStyle {
    float luminance = 0.15f;         // 0.0 (black) .. 1.0 (white)
    uint8_t bgR = 24;
    uint8_t bgG = 28;
    uint8_t bgB = 38;
    bool isDarkBackdrop = true;
    bool isBlueTintedBackdrop = false;
};

// Compact, illumination-robust visual fingerprint of the screen patch under a picked word.
// Captures both global spatial luminance structure (for ZNCC) and foreground glyph ink mask
// (so crisp subtitles/HUD text remain matched even over slowly moving 3D game backgrounds).
struct WordContentSignature {
    static constexpr int kMinGridW = 8;
    static constexpr int kMaxGridW = 48;
    static constexpr int kMinGridH = 8;
    static constexpr int kMaxGridH = 16;

    bool valid = false;
    RectI sampleRect{};              // Physical screen rect that was sampled
    int gridW = 0;
    int gridH = 0;
    float meanLum = 0.0f;
    float stdLum = 0.0f;
    float bgLum = 0.0f;
    float inkPolarity = 0.0f;        // +1 = light text on dark bg, -1 = dark text on light bg, 0 = mixed
    int inkPixelCount = 0;
    std::vector<uint8_t> lumGrid;    // gridW * gridH box-averaged luminance [0..255]
    std::vector<uint8_t> inkMask;    // gridW * gridH: 1 if pixel belongs to high-contrast glyph ink
};

enum class ContentMatchVerdict : uint8_t {
    Intact = 0,     // Same word clearly present at the anchor rect
    Uncertain = 1,  // Borderline drop (e.g. brief cursor/particle overlap) -> confirm on next tick
    Lost = 2        // Scrolled, moved, replaced word, vanished subtitle, or scene cut
};

struct WordContentMatchResult {
    ContentMatchVerdict verdict = ContentMatchVerdict::Intact;
    float zncc = 1.0f;               // Zero-mean normalized cross-correlation [-1..1]
    float inkF1 = 1.0f;              // Dice/F1 overlap of foreground glyph-stroke pixels [0..1]
    float stdRatio = 1.0f;           // Current contrast relative to reference contrast
    float meanAbsDiff = 0.0f;        // Mean absolute luminance delta [0..255]
};

struct PointF {
    float x = 0.0f;
    float y = 0.0f;
};

inline PointF evalCubicBezier(PointF p0, PointF p1, PointF p2, PointF p3, float t) {
    float u = 1.0f - t, tt = t * t, uu = u * u;
    return {
        uu * u * p0.x + 3.0f * uu * t * p1.x + 3.0f * u * tt * p2.x + tt * t * p3.x,
        uu * u * p0.y + 3.0f * uu * t * p1.y + 3.0f * u * tt * p2.y + tt * t * p3.y
    };
}

inline PointF evalCubicBezierTangent(PointF p0, PointF p1, PointF p2, PointF p3, float t) {
    float u = 1.0f - t;
    return {
        3.0f * u * u * (p1.x - p0.x) + 6.0f * u * t * (p2.x - p1.x) + 3.0f * t * t * (p3.x - p2.x),
        3.0f * u * u * (p1.y - p0.y) + 6.0f * u * t * (p2.y - p1.y) + 3.0f * t * t * (p3.y - p2.y)
    };
}

// Platform-neutral structural window anchor captured alongside a highlighted word
// (HWND on Windows, CGWindowID / active app PID on macOS).
struct WordHighlightAnchor {
    uintptr_t targetRootHandle = 0;
    RectI initialWindowRect{};
    bool hasInitialWindowRect = false;
    bool isFullscreenApp = false;
    uintptr_t initialForegroundHandle = 0;
    bool preferDxgiWatch = false;
    bool enableContentWatch = true;
    bool disablePixelWatch = false;
};

// Deterministic organic chisel-tip highlighter marker geometry in local surface DIPs.
// Surface bounds include full safety padding for slant overhang, soft feathered ink bleed,
// and the tapered natural baseline accent stroke.
struct NaturalStrokeSpec {
    bool valid = false;
    float dpiScale = 1.0f;

    // Layered overlay window physical screen bounds
    int surfaceLeftPx = 0;
    int surfaceTopPx = 0;
    int surfaceWidthPx = 0;
    int surfaceHeightPx = 0;

    // Surface size & word bounds in surface-local DIPs
    float surfaceWidthDip = 0.0f;
    float surfaceHeightDip = 0.0f;
    RectF wordLocalDip{};

    // Organic chisel-tip highlighter body (top left -> top right -> bottom right -> bottom left)
    PointF topStart{};
    PointF topCtrl1{};
    PointF topCtrl2{};
    PointF topEnd{};
    PointF rightCtrl{};
    PointF botEnd{};
    PointF botCtrl1{};
    PointF botCtrl2{};
    PointF botStart{};
    PointF leftCtrl{};

    // Tapered hand-drawn accent stroke hugging beneath the word baseline
    PointF underlineStart{};
    PointF underlineCtrl1{};
    PointF underlineCtrl2{};
    PointF underlineEnd{};
    float underlineThicknessDip = 1.8f;

    // Horizontal span of stroke ink for left-to-right sweep reveal
    float inkLeftDip = 0.0f;
    float inkRightDip = 0.0f;
};

// Samples border pixels around `wordRect` in `img` to estimate local background luminance & tint.
WordBackdropStyle analyzeWordBackdrop(const CapturedImage& img, const RectI& wordRect);

// Computes the tight screen patch rect (with tiny safety margin) used for content-loss monitoring.
RectI computeWordSampleRect(const RectI& wordRect, const RectI& boundsRect);

// Extracts a compact, illumination-robust visual signature of `sampleRect` from a tightly-packed
// 32bpp BGRA image whose top-left pixel corresponds to physical screen coordinate `(imgScreenX, imgScreenY)`.
WordContentSignature extractWordContentSignature(const uint8_t* bgra,
                                                 int imgW,
                                                 int imgH,
                                                 int imgScreenX,
                                                 int imgScreenY,
                                                 const RectI& sampleRect);

inline WordContentSignature extractWordContentSignature(const CapturedImage& img,
                                                        const RectI& wordRect) {
    if (!img.valid() || wordRect.empty()) return {};
    const float pxScale = std::max(1.0f, img.pixelScale);
    if (pxScale <= 1.01f) {
        RectI imgBounds{ img.screenX, img.screenY, img.screenX + img.width, img.screenY + img.height };
        RectI sampleRect = computeWordSampleRect(wordRect, imgBounds);
        return extractWordContentSignature(img.bgra.data(), img.width, img.height,
                                           img.screenX, img.screenY, sampleRect);
    }
    RectI imgBounds{
        img.screenX,
        img.screenY,
        img.screenX + static_cast<int>(std::lround(static_cast<double>(img.width) / pxScale)),
        img.screenY + static_cast<int>(std::lround(static_cast<double>(img.height) / pxScale))
    };
    RectI sampleRect = computeWordSampleRect(wordRect, imgBounds);
    if (sampleRect.empty()) return {};
    RectI pxRect{
        static_cast<int>(std::floor((sampleRect.left - img.screenX) * pxScale)),
        static_cast<int>(std::floor((sampleRect.top - img.screenY) * pxScale)),
        static_cast<int>(std::ceil((sampleRect.right - img.screenX) * pxScale)),
        static_cast<int>(std::ceil((sampleRect.bottom - img.screenY) * pxScale))
    };
    WordContentSignature sig = extractWordContentSignature(img.bgra.data(), img.width, img.height, 0, 0, pxRect);
    if (sig.valid) sig.sampleRect = sampleRect;
    return sig;
}

// Evaluates whether `cur` still represents the same word content as `ref`.
WordContentMatchResult evaluateWordContentMatch(const WordContentSignature& ref,
                                                const WordContentSignature& cur);

// Computes smooth highlight fade-in duration paced cleanly within the user's configured `holdMs`.
// - When `duringHoldWait` is true (prefetch picked word while user is still holding), paces the
//   reveal to complete right as `holdMs` elapses (with a smooth floor so late OCR never snaps).
// - When `duringHoldWait` is false (non-prefetch trigger), uses a crisp smooth fade synced to `holdMs`.
float computeHighlightFadeInMs(int holdMs, float elapsedSincePressMs, bool duringHoldWait);

// Builds deterministic organic chisel-tip highlighter marker geometry around `wordRect`.
NaturalStrokeSpec buildNaturalStrokeSpec(const RectI& wordRect,
                                         const RectI& monitorRect,
                                         uint32_t dpi);

// Unioned multi-segment highlighter layout for cross-line hyphenated words (e.g. "dual-" + "color").
// All segment coordinates are shifted into the union surface's local DIP space.
struct MultiStrokeLayout {
    bool valid = false;
    float dpiScale = 1.0f;
    int surfaceLeftPx = 0;
    int surfaceTopPx = 0;
    int surfaceWidthPx = 0;
    int surfaceHeightPx = 0;
    float surfaceWidthDip = 0.0f;
    float surfaceHeightDip = 0.0f;
    std::vector<NaturalStrokeSpec> segments;
};

MultiStrokeLayout buildMultiStrokeLayout(const std::vector<RectI>& wordRects,
                                         const RectI& monitorRect,
                                         uint32_t dpi);

// Hints passed to `locateWordRectAtCursor` when offline OCR missed or returned a partial fragment
// and the Vision LLM identified the actual hovered word.
struct WordLocateHint {
    RectI knownCharRect{};               // Optional known anchor box (e.g. CjkGlyphMatch or OCR wordRect)
    std::string anchoredSubChar;         // Optional UTF-8 single char known to sit at `knownCharRect`
    std::string knownText;               // Optional UTF-8 OCR text known to sit at `knownCharRect`
    std::vector<OcrWordBox> lineWords;   // Optional OCR word boxes on the hovered line
    std::string leftContext;             // Optional cleaned sentence text immediately before `word`
    std::string rightContext;            // Optional cleaned sentence text immediately after `word`
    bool allowSyntheticFallback = true;  // Return a tasteful cursor-centered estimate if noisy bg blocks ink isolation
};

// Estimates the relative visual width (in em units) of a UTF-8 word for highlight box sizing/comparison.
float estimateWordVisualEmWidth(const std::string& word);

// Returns true when an LLM word correction (`ocrWord` -> `correctedWord`) likely changes the
// on-screen bounding box enough to warrant refining the picked-word highlight rect.
bool shouldRefineHighlightRectForCorrection(const std::string& ocrWord,
                                            const std::string& correctedWord,
                                            const RectI& ocrWordRect,
                                            bool isProvisionalCjkChar = false,
                                            bool hadExtraWordRects = false);

// Extracts left/right sentence context around the highlighted `targetWord` span into `hint`.
void attachSentenceContextToLocateHint(const HighlightedText& sentence,
                                       const std::string& targetWord,
                                       WordLocateHint& hint);

// Locates the tight screen bounding box of `word` around `(img.cursorX, img.cursorY)` directly from `img.bgra`.
// Works cross-platform across Latin, CJK, Kana, Hangul, Arabic, Cyrillic, and stylized UI/game text.
RectI locateWordRectAtCursor(const CapturedImage& img,
                             const std::string& word,
                             const WordLocateHint& hint = {});

// Refines an offline OCR `hit.wordRect` directly against `img` foreground glyph ink:
// - Tightens bloated raw OCR boxes (vertical line-height padding / horizontal side-bearings) to real glyph ink.
// - Snaps sub-token slices (e.g. words inside quotes/brackets/code/mixed CJK+Latin boxes) to true pixel glyph boundaries.
RectI refineOcrWordRectToInk(const CapturedImage& img,
                             const OcrHit& hit);

} // namespace hoverdict

