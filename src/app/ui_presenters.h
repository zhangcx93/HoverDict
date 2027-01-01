#pragma once

#include "common/types.h"
#include "ui/word_highlight_core.h"

#include <cstdint>
#include <string>

namespace hoverdict {

// Platform-neutral popup card presentation interface consumed by shared LookupOrchestrator
// (implemented by Win32/Direct2D PopupWindow on Windows and NSPanel on macOS).
class IPopupPresenter {
public:
    virtual ~IPopupPresenter() = default;

    virtual void showOffline(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                             const CapturedImage& capInfo, const AppConfig& cfg, bool aiPending) = 0;
    virtual void showVisionFallbackPending(uint64_t requestId, const CapturedImage& capInfo,
                                           const AppConfig& cfg) = 0;
    virtual void applyAiResult(uint64_t requestId, const AiExplainResult& ai,
                               const DictEntry* correctedDict = nullptr) = 0;
    virtual void updateAiAlignments(uint64_t requestId, const std::vector<WordAlignment>& alignments) {
        (void)requestId;
        (void)alignments;
    }
    virtual void updateAnchorWordRect(uint64_t requestId, const RectI& wordRect) {
        (void)requestId;
        (void)wordRect;
    }
    virtual void finishAiPending(uint64_t requestId, bool hideIfBlank = false,
                                 const std::string& errorMessage = "") = 0;

    virtual void showParagraphPending(uint64_t requestId, const RectI& regionRect,
                                      const CapturedImage& capInfo, const AppConfig& cfg,
                                      const std::string& providerLabel) = 0;
    virtual void appendParagraphStreamChunk(uint64_t requestId, const std::string& deltaUtf8) = 0;
    virtual void finishParagraphStream(uint64_t requestId, bool ok,
                                       const std::string& finalProviderLabel = "",
                                       const std::string& errorMessage = "") = 0;

    virtual void speakWord() = 0;
    virtual void hide() = 0;
    virtual void hideImmediate() { hide(); }
    virtual void finishDismissIfFading() {}
    virtual bool isPinned() const = 0;
};

// Platform-neutral picked-word highlighter overlay interface consumed by shared LookupOrchestrator.
class IWordHighlightPresenter {
public:
    virtual ~IWordHighlightPresenter() = default;

    virtual void showWord(uint64_t requestId,
                          const RectI& wordRect,
                          uint32_t dpi,
                          const RectI& monitorRect,
                          const WordBackdropStyle& backdrop,
                          const WordContentSignature& signature,
                          const WordHighlightAnchor& anchor,
                          float fadeInMs,
                          bool armed,
                          const std::vector<RectI>& extraWordRects = {}) = 0;

    virtual bool promoteOrAcknowledgeArmed(uint64_t requestId) = 0;
    virtual void cancelUnarmed(uint64_t requestId = 0) = 0;
    virtual void onPopupDismissed(bool quickFade) = 0;
    virtual void hideImmediate() = 0;
    virtual bool isVisible() const = 0;
    virtual uint64_t activeRequestId() const = 0;
};

} // namespace hoverdict
