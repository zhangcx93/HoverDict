#pragma once

#include "app/ui_presenters.h"
#include "common/i18n.h"
#include "common/types.h"
#include "platform/win/window_driver_win.h"
#include "platform/win/win32_window_utils.h"
#include "ui/reactive_kit.h"
#include "ui/win/d2d_surface.h"
#include "ui/win/dict_card_primitives.h"
#include "ui/popup_layout.h"
#include "ui/speaker_controller.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <functional>
#include <string>
#include <tuple>

namespace hoverdict {

class PopupWindow final : public IPopupPresenter {
public:
    using SpeakCallback = std::function<uint64_t(const std::string& text, const std::string& langHint)>;
    using StopSpeakCallback = std::function<void()>;
    using LookupCallback = std::function<DictEntry(const std::string& word)>;
    using ContainsCallback = std::function<bool(const std::string& word)>;
    using StateCallback = std::function<void(bool visible, const RectI& cardRect, const RectI& wordRect,
                                             bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave,
                                             bool ttsHoldAutoLeave)>;

    PopupWindow();
    ~PopupWindow() override;

    bool create(HINSTANCE hInst);
    void destroy();

    void setSpeakCallback(SpeakCallback cb) { onSpeak_ = std::move(cb); }
    void setStopSpeakCallback(StopSpeakCallback cb) { onStopSpeak_ = std::move(cb); }
    void setLookupCallback(LookupCallback cb) { onLookup_ = std::move(cb); }
    void setContainsCallback(ContainsCallback cb) { onContains_ = std::move(cb); }
    void setStateCallback(StateCallback cb) { onStateChanged_ = std::move(cb); }

    void showOffline(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                     const CapturedImage& capInfo, const AppConfig& cfg, bool aiPending) override;
    void showVisionFallbackPending(uint64_t requestId, const CapturedImage& capInfo, const AppConfig& cfg) override;

    void applyAiResult(uint64_t requestId, const AiExplainResult& ai, const DictEntry* correctedDict = nullptr) override;
    void updateAiAlignments(uint64_t requestId, const std::vector<WordAlignment>& alignments) override;
    void updateAnchorWordRect(uint64_t requestId, const RectI& wordRect) override;
    void finishAiPending(uint64_t requestId, bool hideIfBlank = false, const std::string& errorMessage = "") override;

    // Side-by-side streaming whole-paragraph translation mode (no original text echoed).
    void showParagraphPending(uint64_t requestId, const RectI& regionRect, const CapturedImage& capInfo,
                              const AppConfig& cfg, const std::string& providerLabel) override;
    void appendParagraphStreamChunk(uint64_t requestId, const std::string& deltaUtf8) override;
    void finishParagraphStream(uint64_t requestId, bool ok,
                               const std::string& finalProviderLabel = "",
                               const std::string& errorMessage = "") override;

    void setSpeaking(uint64_t gen, bool speaking);
    void speakWord() override;
    void toggleSentenceSpeak();

    void hide() override;
    void hideImmediate() override;
    void finishDismissIfFading() override;
    void setPinned(bool pinned);
    void togglePin();
    bool isPinned() const override { return pinned_; }
    void handleDisplayOrDpiChange();
    bool isVisible() const { return visible_; }
    HWND hwnd() const { return hwnd_; }

    RectI visibleCardScreenRect() const;
    void handleWheelDelta(int wheelDelta);

    // QA / diagnostic helpers
    void finishAnimationsNow();
    float fadeAlphaForQa() const { return fadeAlpha_; }
    bool isFadingOutForQa() const { return !visible_ && fadePhase_ == FadePhase::FadingOut; }
    std::string displayedHeadword() const { return dict_.headword.empty() ? dict_.queriedWord : dict_.headword; }
    std::string displayedPhonetic() const;
    std::string displayedLemma() const { return dict_.lemma; }
    std::string displayedTypoOriginal() const { return dict_.typoOriginal; }
    bool hasVisibleLemmaChip() const { return layLemma_ != nullptr && !lemmaChipRect_.empty(); }
    bool hasVisibleTypoChip() const { return lemmaChipIsTypo_ && hasVisibleLemmaChip(); }
    RectF sentenceSpeakerRectDip() const { return sentenceSpeakerBtn_; }
    RectF pinButtonRectDip() const { return pinBtn_; }
    float sentenceBoxTopDip() const { return sentenceBoxY_; }
    float sentenceBoxBottomDip() const { return sentenceBoxY_ + sentenceBlock_.boxH; }
    bool hasSentenceBox() const { return sentenceBlock_.boxH > 4.0f; }
    size_t sentenceAlignmentCount() const {
        return !sentenceBlock_.alignRanges.empty() ? sentenceBlock_.alignRanges.size() : lastSentenceAlignmentCount_;
    }
    bool setSentenceHoverAlignmentForQa(size_t alignIdx, ui::SentenceSide side);
    void clearSentenceHoverForQa();
    std::string clickSentenceWordForQa(size_t alignIdx, ui::SentenceSide side);
    std::string activeSourceLang() const;
    const std::string& lastSpokenTextForQa() const { return lastSpokenTextForQa_; }
    const std::string& lastSpokenLangForQa() const { return lastSpokenLangForQa_; }
    bool hasOfflineContent() const { return hasOfflineContent_; }
    bool isVisionFallbackPending() const { return visionFallbackPending_; }
    bool isAiPendingForQa() const { return aiPending_; }
    const AiExplainResult& displayedAiResultForQa() const { return ai_; }
    const DictEntry& displayedDictEntryForQa() const { return dict_; }
    const std::string& displayedAiErrorForQa() const { return aiErrorText_; }
    float offlineContentHeightForQa() const { return offlineContentH_; }
    int blockMatchedReelIdxForQa(size_t bi) const {
        return (bi < senseBlock_.blocks.size()) ? senseBlock_.blocks[bi].matchedReelIdx : -1;
    }
    int blockMatchedRowIdxForQa(size_t bi) const {
        return (bi < senseBlock_.blocks.size()) ? senseBlock_.blocks[bi].matchedRowIdx : -1;
    }
    float blockReelScrollYForQa(size_t bi) const {
        return (bi < senseBlock_.blocks.size()) ? senseBlock_.blocks[bi].reelScrollY : 0.0f;
    }
    void toggleDictBlockExpandForQa(size_t bi) { toggleDictBlockExpand(bi); }
    bool isStreamingParagraph() const { return paragraphMode_ && (aiPending_ || paraDisplayedUtf8_.size() < paraReceivedUtf8_.size()); }
    const std::string& displayedParagraphText() const { return paraDisplayedUtf8_; }
    bool saveCardSnapshotPng(const std::wstring& path, uint32_t backdropRgb = 0x262B36) const;

private:
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool initFactoriesAndFormats();
    void rebuildTextFormats(UiLang uiLang);
    void notifyStateChanged(bool isNewShow = false);

    void beginPresent(uint64_t requestId, const AppConfig& cfg, bool paragraphMode);
    void commitPresent(float initialContentH, bool forceZeroScroll = false);
    void presentPopup(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                      const CapturedImage& capInfo, const AppConfig& cfg,
                      bool aiPending, bool visionFallback);
    void reconcileHeightToContent(bool rebuildAll);
    void triggerCopiedToast();
    bool anyHoverActive() const;
    void toggleLemmaView();
    void toggleDictBlockExpand(size_t blockIndex);
    void resetDismissState();
    void setLayeredClickThrough(bool enable);
    void completeFadeOut();
    void requestVsyncRepaint();
    bool tickAnimation(const ui::FrameTime& ft);
    float scrollConvergenceEpsDip() const;
    bool isActivelyScrolling() const;
    void updateHoverStateAtClientPt(int clientX, int clientY, bool scheduleRepaint);
    float cardTopLocalDip() const;
    uint64_t dispatchSpeak(const std::string& text, const std::string& langHint);

    // Implemented in popup_render.cpp
    void releaseCachedLayoutsAndSurface();
    void invalidateOnlineMemos();
    void buildOfflineLayouts();
    void syncOfflineSenseMatches(bool snapImmediate = false);
    void rebuildEmptyHintLayout();
    void buildOnlineLayouts();
    void buildAiErrorLayout();
    void buildParagraphLayouts();
    void updateParagraphBodyLayout();
    void renderParagraphContent(ID2D1RenderTarget* rt, IDWriteFactory* dw, const ui::UiPalette& pal,
                                float pad, float cardTop, float cardW, float cardH,
                                ID2D1Brush* textPrimaryBr, ID2D1Brush* textMutedBr,
                                ID2D1Brush* accentTextBr);
    void renderFrame(bool isRetry = false);
    bool advanceParagraphReveal(float dt);
    void updateParagraphHeightTarget();

    HWND hwnd_ = nullptr;
    bool visible_ = false;
    bool pinned_ = false;
    bool dark_ = true;
    bool highContrast_ = false;
    size_t lastSentenceAlignmentCount_ = 0;
    UiLang uiLang_ = UiLang::En;
    std::string targetLang_ = "Simplified Chinese";
    std::vector<std::string> sourceLangs_;
    std::string lastSpokenTextForQa_;
    std::string lastSpokenLangForQa_;
    uint64_t activeRequestId_ = 0;
    SpeakCallback onSpeak_;
    StopSpeakCallback onStopSpeak_;
    LookupCallback onLookup_;
    ContainsCallback onContains_;
    StateCallback onStateChanged_;

    DictEntry dict_;
    DictEntry preLemmaDict_;
    bool viewingLemma_ = false;
    std::vector<bool> expandedBlocks_;
    OcrHit ocrHit_;
    AiExplainResult ai_;
    bool hasOfflineContent_ = false;
    bool hasAi_ = false;
    bool aiPending_ = false;
    bool visionFallbackPending_ = false;
    RectI wordRect_{};
    RectI capMonitorRect_{}, capWorkRect_{};
    bool capIsFullscreen_ = false;
    uint32_t capDpi_ = 96;
    float maxHeightDip_ = 520.0f;
    PopupPlacement placement_{};

    float minHeightDip_ = 96.0f;
    float currentCardH_ = 120.0f;
    float animStartH_ = 120.0f;
    float animTargetH_ = 120.0f;
    bool animatingHeight_ = false;
    std::chrono::steady_clock::time_point heightAnimStart_;
    static constexpr float kExpandDurationMs = 230.0f;

    bool replacingEmptyHint_ = false;
    float aiRevealProgress_ = 1.0f;
    std::chrono::steady_clock::time_point aiRevealStart_;
    static constexpr float kAiRevealDurationMs = 250.0f;

    enum class FadePhase : uint8_t { Hidden = 0, FadingIn, Steady, FadingOut };
    static constexpr float kFadeInDurationMs = 115.0f;
    static constexpr float kFadeOutDurationMs = 95.0f;
    FadePhase fadePhase_ = FadePhase::Hidden;
    float fadeAlpha_ = 0.0f;
    float fadeStartAlpha_ = 0.0f;
    float fadeDurationMs_ = kFadeInDurationMs;
    std::chrono::steady_clock::time_point fadePhaseStart_{};
    bool clickThroughApplied_ = false;
    ui::SmoothScroller scroll_;
    float scrollCueAlpha_ = 0.0f;
    float shimmerPhase_ = 0.0f, speakPulse_ = 0.0f;
    SpeakerController speaker_;
    bool copiedToastActive_ = false;

    RectF headwordRect_{}, lemmaChipRect_{}, wordSpeakerBtn_{}, sentenceSpeakerBtn_{}, pinBtn_{};
    std::wstring lemmaChipWord_;
    bool lemmaChipClickable_ = false;
    bool lemmaChipIsTypo_ = false;
    bool hoverWordSpeaker_ = false, hoverSentenceSpeaker_ = false;
    bool hoverHeadword_ = false, hoverLemma_ = false, hoverPin_ = false;
    int hoveredToggleBlock_ = -1;
    bool trackingMouseLeave_ = false;
    bool hasCursorClientPt_ = false;
    POINT lastCursorClientPt_{};
    ui::SentenceWordHover sentenceHover_{};

    enum DeadlineSlot : size_t { kDeadlineCopiedToast = 0 };
    platform::win32::WindowFrameDriver frameDriver_;
    bool hasPresentedFrame_ = false;

    using SenseMatchKey = std::tuple<uint64_t, bool, std::string, std::string>;
    using TextMemoKey = std::tuple<std::string, int32_t, UiLang, bool>;
    uint64_t offlineLayoutVer_ = 0;
    ui::MemoCell<SenseMatchKey> senseMatchMemo_;
    ui::MemoCell<TextMemoKey, float> aiHeaderMemo_, aiProviderMemo_, aiContextMemo_, aiErrorMemo_;

    float headwordMidY_ = 0.0f, phoneticY_ = 0.0f, stickyHeaderH_ = 56.0f;
    float emptyHintY_ = 0.0f, emptyHintH_ = 0.0f;
    float offlineContentH_ = 0.0f, onlineStartY_ = 0.0f, totalContentH_ = 0.0f;

    ui::D2DSurface surf_;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> textRenderParams_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> scratchBrush_;
    ID2D1RenderTarget* scratchBrushRt_ = nullptr;
    ui::DictTextFormats dictFmt_;

    Microsoft::WRL::ComPtr<IDWriteTextLayout> layHeadword_, layLemma_, layPhonetic_, layTags_, layEmptyHint_;
    ui::DictSenseBlock senseBlock_;

    Microsoft::WRL::ComPtr<IDWriteTextLayout> layAiHeader_, layAiProvider_, layContextMeaning_, layAiError_;
    ui::BilingualSentenceBlock sentenceBlock_;
    std::string aiErrorText_;
    float aiHeaderY_ = 0.0f, aiHeaderMidY_ = 0.0f, contextMeaningY_ = 0.0f, sentenceBoxY_ = 0.0f, aiErrorY_ = 0.0f;

    // Paragraph streaming mode state
    bool paragraphMode_ = false;
    bool paraStreamDone_ = false;
    bool paraError_ = false;
    bool streamingHeightLerp_ = false;
    bool hoverParaCopy_ = false;
    std::string paraReceivedUtf8_;
    std::string paraDisplayedUtf8_;
    std::string paraProviderLabel_;
    std::string paraStatusText_;
    double paraRevealBudget_ = 0.0;
    RectF paraCopyBtn_{};
    float paraHeaderMidY_ = 0.0f, paraBoxTopY_ = 0.0f, paraBoxH_ = 0.0f, paraBodyY_ = 0.0f, paraStatusY_ = 0.0f;
    bool hasParaCaret_ = false;
    float paraCaretX_ = 0.0f, paraCaretY_ = 0.0f;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layParaTitle_, layParaProvider_, layParaCopy_, layParaCopied_, layParaBody_, layParaStatus_;
};

} // namespace hoverdict
