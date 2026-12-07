#pragma once

#include "common/i18n.h"
#include "common/types.h"
#include "ui/design_system.h"
#include "ui/popup_layout.h"
#include "ui/speaker_controller.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

class PopupWindow {
public:
    using SpeakCallback = std::function<uint64_t(const std::string& text)>;
    using StopSpeakCallback = std::function<void()>;
    using LookupCallback = std::function<DictEntry(const std::string& word)>;
    using StateCallback = std::function<void(bool visible, const RectI& cardRect, const RectI& wordRect, bool isNewShow)>;

    PopupWindow();
    ~PopupWindow();

    bool create(HINSTANCE hInst);
    void destroy();

    void setSpeakCallback(SpeakCallback cb) { onSpeak_ = std::move(cb); }
    void setStopSpeakCallback(StopSpeakCallback cb) { onStopSpeak_ = std::move(cb); }
    void setLookupCallback(LookupCallback cb) { onLookup_ = std::move(cb); }
    void setStateCallback(StateCallback cb) { onStateChanged_ = std::move(cb); }

    // Shows popup immediately with offline dictionary result (exact pre-measured size, zero flicker).
    // `requestId` guards against stale async AI callbacks.
    void showOffline(uint64_t requestId,
                     const DictEntry& entry,
                     const OcrHit& ocrHit,
                     const CapturedImage& capInfo,
                     const AppConfig& cfg,
                     bool aiPending);

    // Shows popup immediately while Vision LLM fallback identifies an unselected-language or hard-to-OCR word.
    // Handled with the exact same visual loading language (pulsing indicator + 2px bottom shimmer + smooth expansion)
    // as normal AI translation loading!
    void showVisionFallbackPending(uint64_t requestId,
                                   const CapturedImage& capInfo,
                                   const AppConfig& cfg);

    // Delivers asynchronous online/local-AI result for `requestId`.
    // When `correctedDict` is non-null (the bigger model corrected a misread OCR word or identified a fallback word),
    // replaces the displayed headword, phonetic, tags, and offline definitions before laying out AI content.
    // When offline lookup found senses, smoothly expands to reveal AI context below.
    // When offline lookup missed the word, smoothly crossfades & replaces the not-found hint!
    void applyAiResult(uint64_t requestId,
                       const AiExplainResult& ai,
                       const DictEntry* correctedDict = nullptr);

    // Called if AI fails or returns empty so shimmer & pending hint settle cleanly.
    // When `hideIfBlank` is true during a Vision fallback lookup, hides the popup cleanly.
    void finishAiPending(uint64_t requestId, bool hideIfBlank = false);

    // Triggers subtle pulse animation on speaker icon while TTS plays for the matching utterance `gen`.
    void setSpeaking(uint64_t gen, bool speaking);
    // Speaks (or re-speaks) the currently displayed headword.
    void speakWord();
    // Toggles contextual sentence playback: stops if already active, starts otherwise.
    void toggleSentenceSpeak();

    void hide();
    void handleDisplayOrDpiChange();
    bool isVisible() const { return visible_; }
    HWND hwnd() const { return hwnd_; }

    // Screen-space bounding rect of the currently visible card (for click-outside / mouse-leave / wheel hit-test).
    RectI visibleCardScreenRect() const;
    RectI anchorWordScreenRect() const { return wordRect_; }

    // Scroll forwarded cleanly from WH_MOUSE_LL when cursor hovers card (works over fullscreen games
    // without ever activating or stealing focus!).
    void handleWheelDelta(int wheelDelta);

    // QA / diagnostic helpers (instant finish of transitions + WIC PNG capture of rendered card)
    void finishAnimationsNow();
    void setScrollImmediate(float scrollDip);
    float currentCardHeightDip() const { return currentCardH_; }
    float maxScrollDip() const { return maxScrollY_; }
    float offlineHeightDip() const { return offlineContentH_; }
    float totalHeightDip() const { return totalContentH_; }
    std::string displayedHeadword() const { return dict_.headword.empty() ? dict_.queriedWord : dict_.headword; }
    std::string displayedLemma() const { return dict_.lemma; }
    bool hasVisibleLemmaChip() const { return layLemma_ != nullptr && !lemmaChipRect_.empty(); }
    RectF sentenceSpeakerRectDip() const { return sentenceSpeakerBtn_; }
    float sentenceBoxTopDip() const { return sentenceBoxY_; }
    float sentenceBoxBottomDip() const { return sentenceBoxY_ + sentenceBoxH_; }
    bool hasSentenceBox() const { return sentenceBoxH_ > 4.0f; }
    std::string displayedContextMeaning() const { return ai_.contextMeaning; }
    bool hasOfflineContent() const { return hasOfflineContent_; }
    bool isVisionFallbackPending() const { return visionFallbackPending_; }
    bool isWordSpeaking() const { return speaker_.isWordPulsing(); }
    bool isSentenceSpeaking() const { return speaker_.isSentencePulsing(); }
    bool isSentenceSpeakActive() const { return speaker_.isSentenceActive(); }
    bool saveCardSnapshotPng(const std::wstring& path, uint32_t backdropRgb = 0x262B36) const;

private:
    struct SenseLayout {
        std::string pos;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> posLayout;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> defLayout;
        float y = 0.0f;
        float height = 0.0f;
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool initFactoriesAndFormats();
    void rebuildTextFormats(UiLang uiLang);
    bool initDeviceResources();
    bool ensureRenderSurface(int widthPx, int heightPx);
    void releaseRenderSurface();
    void notifyStateChanged(bool isNewShow = false);

    void buildOfflineLayouts();
    void rebuildEmptyHintLayout();
    void buildOnlineLayouts();
    void toggleLemmaView();

    void startAnimTimer();
    void stopAnimTimer();
    void tickAnimation();
    float cardTopLocalDip() const;
    void renderFrame(bool isRetry = false);

    HWND hwnd_ = nullptr;
    bool visible_ = false;
    bool dark_ = true;
    UiLang uiLang_ = UiLang::En;
    std::string targetLang_ = "Simplified Chinese";
    uint64_t activeRequestId_ = 0;
    SpeakCallback onSpeak_;
    StopSpeakCallback onStopSpeak_;
    LookupCallback onLookup_;
    StateCallback onStateChanged_;

    // Data
    DictEntry dict_;
    DictEntry preLemmaDict_;
    bool viewingLemma_ = false;
    OcrHit ocrHit_;
    AiExplainResult ai_;
    bool hasOfflineContent_ = false;
    bool hasAi_ = false;
    bool aiPending_ = false;
    bool visionFallbackPending_ = false;
    bool sentenceSrcIsCjk_ = false;
    bool sentenceTrIsCjk_ = false;
    RectI wordRect_{};
    PopupPlacement placement_{};

    // Animation state (all in DIPs / [0..1])
    float minHeightDip_ = 96.0f;
    float currentCardH_ = 120.0f;
    float animStartH_ = 120.0f;
    float animTargetH_ = 120.0f;
    bool animatingHeight_ = false;
    std::chrono::steady_clock::time_point heightAnimStart_;
    static constexpr float kExpandDurationMs = 230.0f;

    // Smooth crossfade/reveal when AI arrives (especially replacing not-found hint!)
    bool replacingEmptyHint_ = false;
    float aiRevealProgress_ = 1.0f;
    std::chrono::steady_clock::time_point aiRevealStart_;
    static constexpr float kAiRevealDurationMs = 250.0f;

    float fadeAlpha_ = 0.0f;
    std::chrono::steady_clock::time_point showTime_;

    float scrollY_ = 0.0f;
    float targetScrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float scrollCueAlpha_ = 0.0f;

    float shimmerPhase_ = 0.0f;
    SpeakerController speaker_;
    float speakPulse_ = 0.0f;

    bool copiedToastActive_ = false;
    std::chrono::steady_clock::time_point copiedToastStart_;

    // Interactive hit boxes (in card-local DIP coordinates, accounting for scroll)
    RectF headwordRect_{};
    RectF lemmaChipRect_{};
    std::wstring lemmaChipWord_;
    RectF wordSpeakerBtn_{};
    RectF sentenceSpeakerBtn_{};
    bool hoverWordSpeaker_ = false;
    bool hoverSentenceSpeaker_ = false;
    bool hoverHeadword_ = false;
    bool hoverLemma_ = false;

    bool animTimerRunning_ = false;
    std::chrono::steady_clock::time_point lastTick_;

    // Measured content geometry (DIPs)
    float headwordMidY_ = 0.0f;
    float phoneticY_ = 0.0f;
    float posColW_ = 32.0f;
    float emptyHintY_ = 0.0f;
    float emptyHintH_ = 0.0f;
    float offlineContentH_ = 0.0f;
    float onlineStartY_ = 0.0f;
    float totalContentH_ = 0.0f;

    // Direct2D / DirectWrite resources (software GDI-backed DCRenderTarget for zero GPU/DWM contention)
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> textRenderParams_;
    Microsoft::WRL::ComPtr<ID2D1Layer> clipLayer_;

    // Surface backing for zero-flicker atomic UpdateLayeredWindow
    int surfW_ = 0;
    int surfH_ = 0;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> dcRT_;
    HDC memDC_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;

    // Text formats
    UiLang formatsUiLang_ = UiLang::En;
    bool formatsBuilt_ = false;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtHeadword_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtPhonetic_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtBadge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtMeta_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtDef_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSectionLabel_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSentenceEn_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSentenceZh_;

    // Cached layouts
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layHeadword_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layLemma_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layPhonetic_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layTags_;
    std::vector<SenseLayout> senseLayouts_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layEmptyHint_;

    // Online layouts
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layAiHeader_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layAiProvider_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layContextMeaning_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> laySentenceEn_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> laySentenceZh_;
    std::vector<ui::HighlightRange16> enHighlights_;
    std::vector<ui::HighlightRange16> zhHighlights_;
    float aiHeaderY_ = 0.0f;
    float aiHeaderMidY_ = 0.0f;
    float contextMeaningY_ = 0.0f;
    float sentenceBoxY_ = 0.0f;
    float sentenceBoxH_ = 0.0f;
    float sentenceEnY_ = 0.0f;
    float sentenceZhY_ = 0.0f;
};

} // namespace hoverdict
