#pragma once

#include "ocr/ocr_engine.h"

namespace hoverdict {

class WinrtOcrEngine final : public IOcrEngine {
public:
    WinrtOcrEngine();
    ~WinrtOcrEngine() override;

    // Overlaps Tier-0 UI Automation / Win32 Edit direct-text pickup concurrently with screen capture
    // on a lazy self-retiring (30s idle TTL) MTA worker thread.
    void beginDirectPickupAtCursor(int cursorX, int cursorY,
                                   const WordExistsFn& isKnownWord = nullptr,
                                   const OcrPickupOptions& opts = {}) override;

    // Runs fast local WinRT OCR on the captured ROI (with 2x upscaling + dark-UI retry),
    // prioritizing installed Windows OCR language packs matching `opts.sourceLanguages`,
    // and extracts the hovered word, bounding box, paragraph rect, and containing sentence.
    OcrHit recognizeAtCursor(const CapturedImage& img,
                             const WordExistsFn& isKnownWord = nullptr,
                             const OcrPickupOptions& opts = {}) override;

    // Extracts full paragraph text in reading order across the entire captured region
    // (used when Vision is disabled / text-only cloud endpoints / split MT translators).
    std::string recognizeRegionText(const CapturedImage& img,
                                    const OcrPickupOptions& opts = {}) override;

    std::vector<OcrLineBox> recognizeLinesInRegion(const CapturedImage& img,
                                                   const RectI& imgPixelSubRect,
                                                   bool upscale2x,
                                                   const OcrPickupOptions& opts = {}) override;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace hoverdict
