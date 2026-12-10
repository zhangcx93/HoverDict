#pragma once

#include "ocr/ocr_engine.h"

#include <string>
#include <vector>

namespace hoverdict {

// Native macOS word pickup & OCR engine:
// - Tier-0: Ultra-fast (<5ms) Accessibility API word + sentence + glyph-bounds pickup
// - Tier-1: Pre-warmed Apple Vision (VNRecognizeTextRequest) + Retina pixel ink-tightening
// feeding word/line boxes directly into the shared sentence_extractor pipeline.
class VisionOcrEngine final : public IOcrEngine {
public:
    VisionOcrEngine() = default;
    ~VisionOcrEngine() override = default;

    // Runs a lightweight background warmup pass so Apple Vision pre-compiles its ANE/Metal
    // recognition graph at startup instead of stalling the user's first lookup/snip.
    void warmupAsync(const std::vector<std::string>& sourceLanguages);

    OcrHit recognizeAtCursor(const CapturedImage& img,
                             const WordExistsFn& isKnownWord = nullptr,
                             const OcrPickupOptions& opts = {}) override;

    std::string recognizeRegionText(const CapturedImage& img,
                                    const OcrPickupOptions& opts = {}) override;
};

} // namespace hoverdict
