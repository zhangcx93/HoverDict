#pragma once

#include "app/ui_presenters.h"

#include <functional>
#include <memory>
#include <string>

namespace hoverdict {

// macOS floating non-activating NSPanel popup presenter (scaffold ready for full AppKit polish on macOS).
class MacPopupPresenter final : public IPopupPresenter {
public:
    using SpeakCallback = std::function<uint64_t(const std::string&)>;
    using StateCallback = std::function<void(bool visible, const RectI& cardRect, const RectI& wordRect,
                                             bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave)>;

    MacPopupPresenter();
    ~MacPopupPresenter() override;

    void setSpeakCallback(SpeakCallback cb);
    void setStateCallback(StateCallback cb);

    void showOffline(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                     const CapturedImage& capInfo, const AppConfig& cfg, bool aiPending) override;
    void showVisionFallbackPending(uint64_t requestId, const CapturedImage& capInfo, const AppConfig& cfg) override;
    void applyAiResult(uint64_t requestId, const AiExplainResult& ai,
                       const DictEntry* correctedDict = nullptr) override;
    void finishAiPending(uint64_t requestId, bool hideIfBlank = false,
                         const std::string& errorMessage = "") override;

    void showParagraphPending(uint64_t requestId, const RectI& regionRect, const CapturedImage& capInfo,
                              const AppConfig& cfg, const std::string& providerLabel) override;
    void appendParagraphStreamChunk(uint64_t requestId, const std::string& deltaUtf8) override;
    void finishParagraphStream(uint64_t requestId, bool ok,
                               const std::string& finalProviderLabel = "",
                               const std::string& errorMessage = "") override;

    void speakWord() override;
    void hide() override;
    bool isPinned() const override { return false; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// macOS click-through word highlight overlay presenter (scaffold for CoreGraphics/CALayer stroke).
class MacWordHighlightPresenter final : public IWordHighlightPresenter {
public:
    MacWordHighlightPresenter() = default;
    ~MacWordHighlightPresenter() override = default;

    void showWord(uint64_t requestId,
                  const RectI& wordRect,
                  uint32_t dpi,
                  const RectI& monitorRect,
                  const WordBackdropStyle& backdrop,
                  const WordContentSignature& signature,
                  const WordHighlightAnchor& anchor,
                  float fadeInMs,
                  bool armed) override;

    bool promoteOrAcknowledgeArmed(uint64_t requestId) override;
    void cancelUnarmed(uint64_t requestId = 0) override;
    void onPopupDismissed(bool quickFade) override;
    void hideImmediate() override;
    bool isVisible() const override { return visible_; }
    uint64_t activeRequestId() const override { return activeReqId_; }

private:
    bool visible_ = false;
    bool armed_ = false;
    uint64_t activeReqId_ = 0;
};

} // namespace hoverdict
