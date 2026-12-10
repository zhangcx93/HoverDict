#pragma once

#include "ocr/ocr_engine.h"

namespace hoverdict {

// Native macOS OCR engine powered by Apple Vision (VNRecognizeTextRequest),
// feeding word/line boxes directly into the shared sentence_extractor pipeline.
class VisionOcrEngine final : public IOcrEngine {
public:
    VisionOcrEngine() = default;
    ~VisionOcrEngine() override = default;

    OcrHit recognizeAtCursor(const CapturedImage& img,
                             const WordExistsFn& isKnownWord = nullptr,
                             const OcrPickupOptions& opts = {}) override;

    std::string recognizeRegionText(const CapturedImage& img,
                                    const OcrPickupOptions& opts = {}) override;
};

} // namespace hoverdict
