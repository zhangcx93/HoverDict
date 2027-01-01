#pragma once

#include "app/ui_presenters.h"

#include <functional>
#include <memory>
#include <string>

namespace hoverdict {

// Full native macOS floating non-activating NSPanel popup presenter:
// - Smooth cubic ease-out height expansion (downward or upward above bottom-edge text)
// - Rich offline dictionary layout (colored POS pills, clickable lemma chip, headword copy toast, pin toggle)
// - AI contextual explanation + bilingual sentence box with editorial highlights & bidirectional hover alignment
// - Headword, sentence, and inline word click-to-speak TTS with pulsing soundwaves
// - Live streaming whole-paragraph translation card with Copy button & pulsing caret
// - Smooth mouse-wheel scrolling + fade cues + shimmer loading bar
class MacPopupPresenter final : public IPopupPresenter {
public:
    using SpeakCallback = std::function<uint64_t(const std::string&, const std::string&)>;
    using StopSpeakCallback = std::function<void()>;
    using LookupCallback = std::function<DictEntry(const std::string&)>;
    using ContainsCallback = std::function<bool(const std::string&)>;
    using StateCallback = std::function<void(bool visible, const RectI& cardRect, const RectI& wordRect,
                                             bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave,
                                             bool ttsHoldAutoLeave)>;

    MacPopupPresenter();
    ~MacPopupPresenter() override;

    void setSpeakCallback(SpeakCallback cb);
    void setStopSpeakCallback(StopSpeakCallback cb);
    void setLookupCallback(LookupCallback cb);
    void setContainsCallback(ContainsCallback cb);
    void setStateCallback(StateCallback cb);

    void onTtsStateChanged(uint64_t generation, bool speaking);
    void handleScrollWheelDelta(int wheelDelta);

    void showOffline(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                     const CapturedImage& capInfo, const AppConfig& cfg, bool aiPending) override;
    void showVisionFallbackPending(uint64_t requestId, const CapturedImage& capInfo, const AppConfig& cfg) override;
    void applyAiResult(uint64_t requestId, const AiExplainResult& ai,
                       const DictEntry* correctedDict = nullptr) override;
    void updateAiAlignments(uint64_t requestId, const std::vector<WordAlignment>& alignments) override;
    void updateAnchorWordRect(uint64_t requestId, const RectI& wordRect) override;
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
    void hideImmediate() override;
    void finishDismissIfFading() override;
    bool isPinned() const override;
    uint32_t windowNumber() const;

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

// Native macOS click-through organic chisel-tip highlighter overlay presenter.
class MacWordHighlightPresenter final : public IWordHighlightPresenter {
public:
    MacWordHighlightPresenter();
    ~MacWordHighlightPresenter() override;

    void showWord(uint64_t requestId,
                  const RectI& wordRect,
                  uint32_t dpi,
                  const RectI& monitorRect,
                  const WordBackdropStyle& backdrop,
                  const WordContentSignature& signature,
                  const WordHighlightAnchor& anchor,
                  float fadeInMs,
                  bool armed,
                  const std::vector<RectI>& extraWordRects = {}) override;

    bool promoteOrAcknowledgeArmed(uint64_t requestId) override;
    void cancelUnarmed(uint64_t requestId = 0) override;
    void onPopupDismissed(bool quickFade) override;
    void hideImmediate() override;
    bool isVisible() const override;
    uint64_t activeRequestId() const override;
    uint32_t windowNumber() const;
    void setHiddenCallback(std::function<void()> cb);

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
