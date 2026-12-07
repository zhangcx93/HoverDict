#pragma once

#include "common/types.h"
#include "ocr/sentence_extractor.h"

#include <string>
#include <vector>

namespace hoverdict {

class WinrtOcrEngine {
public:
    WinrtOcrEngine();
    ~WinrtOcrEngine();

    // Runs fast local WinRT OCR on the captured ROI (with 2x upscaling + dark-UI retry),
    // prioritizing installed Windows OCR language packs matching `opts.sourceLanguages`,
    // and extracts the hovered word, bounding box, paragraph rect, and containing sentence.
    OcrHit recognizeAtCursor(const CapturedImage& img,
                             const WordExistsFn& isKnownWord = nullptr,
                             const OcrPickupOptions& opts = {});

    // Returns BCP-47 tags of all installed Windows WinRT OCR recognizer languages.
    std::vector<std::string> availableLanguageTags();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace hoverdict
