#pragma once

#include "common/types.h"
#include "ocr/sentence_extractor.h"

#include <string>
#include <vector>

namespace hoverdict {

// Platform-neutral local OCR interface (WinRT OCR on Windows, Apple Vision on macOS).
class IOcrEngine {
public:
    virtual ~IOcrEngine() = default;

    // Optional OS-neutral hook invoked right before screen capture begins so engines with
    // IPC-based direct-text pickers (e.g. macOS Accessibility) can overlap direct-text pickup
    // concurrently with screen capture instead of running them back-to-back.
    virtual void beginDirectPickupAtCursor(int /*cursorX*/, int /*cursorY*/,
                                           const WordExistsFn& /*isKnownWord*/ = nullptr,
                                           const OcrPickupOptions& /*opts*/ = {}) {}

    // Runs fast local OCR on the captured ROI, prioritizing `opts.sourceLanguages`,
    // and extracts the hovered word, bounding box, paragraph rect, and containing sentence.
    virtual OcrHit recognizeAtCursor(const CapturedImage& img,
                                     const WordExistsFn& isKnownWord = nullptr,
                                     const OcrPickupOptions& opts = {}) = 0;

    // Extracts full paragraph text in reading order across the entire captured region.
    virtual std::string recognizeRegionText(const CapturedImage& img,
                                            const OcrPickupOptions& opts = {}) = 0;

    // Runs fast local OCR on an image-pixel sub-rectangle of `img` and returns reading-order lines
    // with per-word/per-character screen bounding boxes (used for language-agnostic geometric
    // alignment of drifted DirectText boxes, 2x merged-box splitting, and LLM-corrected highlights).
    virtual std::vector<OcrLineBox> recognizeLinesInRegion(const CapturedImage& /*img*/,
                                                           const RectI& /*imgPixelSubRect*/,
                                                           bool /*upscale2x*/,
                                                           const OcrPickupOptions& /*opts*/ = {}) {
        return {};
    }
};

} // namespace hoverdict
