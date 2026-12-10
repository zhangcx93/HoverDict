#pragma once

#include "common/types.h"
#include "ocr/sentence_extractor.h"

#include <string>

namespace hoverdict {

// Platform-neutral local OCR interface (WinRT OCR on Windows, Apple Vision on macOS).
class IOcrEngine {
public:
    virtual ~IOcrEngine() = default;

    // Runs fast local OCR on the captured ROI, prioritizing `opts.sourceLanguages`,
    // and extracts the hovered word, bounding box, paragraph rect, and containing sentence.
    virtual OcrHit recognizeAtCursor(const CapturedImage& img,
                                     const WordExistsFn& isKnownWord = nullptr,
                                     const OcrPickupOptions& opts = {}) = 0;

    // Extracts full paragraph text in reading order across the entire captured region.
    virtual std::string recognizeRegionText(const CapturedImage& img,
                                            const OcrPickupOptions& opts = {}) = 0;
};

} // namespace hoverdict
