#pragma once

#include "common/types.h"
#include "ocr/sentence_extractor.h"

namespace hoverdict {

class WinrtOcrEngine {
public:
    WinrtOcrEngine();
    ~WinrtOcrEngine();

    // Runs fast local WinRT OCR on the captured ROI (with 2x upscaling + dark-UI retry)
    // and extracts the hovered word, bounding box, paragraph rect, and containing sentence.
    OcrHit recognizeAtCursor(const CapturedImage& img, const WordExistsFn& isKnownWord = nullptr);

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace hoverdict
