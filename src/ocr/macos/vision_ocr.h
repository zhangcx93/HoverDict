#pragma once

#include "ocr/ocr_engine.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

// Native macOS word pickup & OCR engine:
// - Tier-0: Ultra-fast (<5ms) Accessibility API word + sentence + glyph-bounds pickup
//   (overlapped concurrently with ScreenCaptureKit via beginDirectPickupAtCursor)
// - Tier-1: Pre-warmed Apple Vision (VNRecognizeTextRequest) + Retina pixel ink-tightening
//   + outlined game subtitle rescue feeding word/line boxes into sentence_extractor.
class VisionOcrEngine final : public IOcrEngine {
public:
    VisionOcrEngine() = default;
    ~VisionOcrEngine() override;

    // Runs a lightweight background warmup pass so Apple Vision pre-compiles its ANE/Metal
    // recognition graph at startup instead of stalling the user's first lookup/snip.
    void warmupAsync(const std::vector<std::string>& sourceLanguages);

    void beginDirectPickupAtCursor(int cursorX, int cursorY,
                                   const WordExistsFn& isKnownWord = nullptr,
                                   const OcrPickupOptions& opts = {}) override;

    OcrHit recognizeAtCursor(const CapturedImage& img,
                             const WordExistsFn& isKnownWord = nullptr,
                             const OcrPickupOptions& opts = {}) override;

    std::string recognizeRegionText(const CapturedImage& img,
                                    const OcrPickupOptions& opts = {}) override;

    std::vector<OcrLineBox> recognizeLinesInRegion(const CapturedImage& img,
                                                   const RectI& imgPixelSubRect,
                                                   bool upscale2x,
                                                   const OcrPickupOptions& opts = {}) override;

private:
    struct PendingAxPickup;
    std::mutex pendingMu_;
    std::shared_ptr<PendingAxPickup> pendingAx_;
};

} // namespace hoverdict
