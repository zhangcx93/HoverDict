#pragma once

#include "app/lookup_history.h"
#include "common/types.h"
#include "platform/display.h"
#include "platform/win/win32_window_utils.h"
#include "ui/win/d2d_surface.h"
#include "ui/win/d2d_widgets.h"
#include "ui/win/dict_card_primitives.h"
#include "ui/speaker_controller.h"
#include "ui/win/tray_icon.h"
#include "ui/win/window_chrome.h"

#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

class MainWindow {
public:
    struct Callbacks {
        std::function<DictEntry(const std::string& word)> onOfflineLookup;
        std::function<void(uint64_t reqId, const std::string& query)> onAiQuery;
        std::function<uint64_t(const std::string& text, const std::string& langHint)> onSpeak;
        std::function<void()> onStopSpeak;
        std::function<void()> onOpenSettings;
        std::function<void()> onOpenOnboarding;
        std::function<void()> onEnableAdminMode;
        std::function<void()> onToggleHoverEnabled;
        std::function<void()> onStartSnip;
        std::function<void()> onToggleLiveCaption;
        std::function<uint64_t(uint64_t reqId, const std::string& query, bool isSentence, const DictEntry* dict)> onRecordManualSearch;
        std::function<void(uint64_t reqId, uint64_t itemId)> onBindManualAiToItem;
        std::function<void(uint64_t id)> onDeleteHistory;
        std::function<void()> onClearHistory;
    };

    MainWindow() = default;
    ~MainWindow();

    bool create(HINSTANCE hInst, const AppConfig& cfg, size_t totalDictEntries,
                const LookupHistoryStore* history, Callbacks cbs);
    void destroy();

    void showAndFocus();
    void hide();
    bool isVisible() const { return hwnd_ && IsWindowVisible(hwnd_); }
    bool isHistoryRailVisible() const { return !pillSnapshots_.empty(); }
    HWND hwnd() const { return hwnd_; }
    float dpiScale() const { return dpiScale_; }

    void updateConfig(const AppConfig& cfg, size_t totalDictEntries);
    void setAiServerStatus(const std::string& statusText, bool ready);
    const std::string& aiStatusText() const { return aiStatusText_; }
    bool aiReady() const { return aiReady_; }
    void applyAiResult(uint64_t reqId, const AiExplainResult& ai,
                       const DictEntry* correctedDict = nullptr, uint64_t resolvedHistoryId = 0);
    void cancelPendingAiLoading();
    std::string displayedHeadword() const { return !dict_.headword.empty() ? dict_.headword : currentQuery_; }
    const std::string& displayedTypoOriginal() const { return dict_.typoOriginal; }
    const std::string& displayedTranslationForQa() const { return ai_.translation.text; }
    bool isAiLoadingForQa() const { return aiLoading_; }
    void onHistoryUpdated(uint64_t affectedId, bool scrollRailToStart);
    void setSpeaking(uint64_t gen, bool speaking);
    void setLiveCaptionActive(bool active);
    bool isLiveCaptionActive() const { return liveCaptionActive_; }
    RectF captionButtonRectDip() const { return captionBtnRect_; }
    void handleDisplayOrThemeChange();
    void setQueryAndTrigger(const std::string& query, bool runAi);

private:
    static constexpr float kTitleBarH = ui::kTitleBarH;
    static constexpr float kHeaderH = 94.0f;
    static constexpr float kRailH = 40.0f;
    static constexpr float kStatusBarH = 28.0f;
    static constexpr float kPadX = ui::kSpace2XL;
    static constexpr UINT_PTR kTimerCopiedToast = 7101;
    static constexpr UINT_PTR kTimerPillDeleteReveal = 7102;
    static constexpr UINT kPillDeleteRevealDelayMs = 260;
    static constexpr UINT WM_APP_MAIN_VSYNC = WM_APP + 46;

    enum MainCtrl : int {
        CtrlNone = 0,
        CtrlClearSearch,
        CtrlSubmit,
        CtrlHoverPill,
        CtrlSettings,
        CtrlWordSpeaker,
        CtrlSentSpeaker,
        CtrlCopyResult,
        CtrlLemmaChip,
        CtrlSetupGuide,
        CtrlEnableAdmin,
        CtrlSnipTop,
        CtrlLiveCaptionTop,
        CtrlGenerateAi,
        CtrlEncounterSpeaker
    };

    struct PillSnapshot {
        uint64_t id = 0;
        std::wstring label;
        float widthDip = 0.0f;
    };

    struct HistPillHit {
        uint64_t id = 0;
        RectF pillRect{};
        RectF deleteRect{};
    };

    struct WordEncounterLayout {
        int64_t timestampMs = 0;
        std::string providerLabel;
        std::string contextMeaning;
        std::string speakText;
        std::string sourceLang;
        bool hasAi = false;
        bool hasTranslation = false;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> ctxLay;
        float ctxHeightDip = 0.0f;
        ui::BilingualSentenceBlock sentBlock;
        float boxX = 0.0f;
        float boxY = 0.0f;
        RectF speakerRect{};
    };

    struct CachedTooltipSlot {
        UINT_PTR id = 0;
        bool added = false;
        RECT rectPx{};
        std::wstring text;
    };

    static LRESULT CALLBACK editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR uid, DWORD_PTR refData);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool ensureWindowCreated();
    bool initD2D();
    void rebuildTextFormats();
    void updateThemeAndTitlebar();
    void refreshElevatedGameBanner();
    void updateSearchEditFontAndLayout();
    void upsertTooltipRect(UINT_PTR id, const RectF& rDip, const wchar_t* text);
    void updateTooltips();
    void clampWindowToWorkArea(UINT extraFlags = 0);
    void clearSearchEditSilently(bool onlyIfNonEmpty = false);
    void resetPillHoverState();
    void clearHoverState();
    void populateWordDict(bool applyAiGaps);
    void scrollHistoryRailBy(float delta);
    void speakSentenceText(const std::string& text, const std::string& langHint);
    std::string activeSourceLang() const;
    void beginManualQuery(const std::string& q, int64_t timestampMs);
    void syncHistoryPills();
    void syncPillDeleteRevealTimer(int nextPillIdx);
    std::wstring formatHoverPillText() const;
    float currentBodyTopY() const;
    bool isPointInHistoryRail(float x, float y) const;
    void hitTest(float x, float y, int& outCtrl, int& outPillIdx, bool& outPillDel, int& outEncSpkIdx) const;
    RectF hoveredRegionDip(int ctrl, int pillIdx, int encIdx, int encSpkIdx,
                           const ui::SentenceWordHover& sentHov) const;
    void invalidateDipRect(const RectF& rDip);
    void refreshHoverAtCursor(bool forceRepaint = false);
    void startAnimPacer();
    void stopAnimPacer();
    void tickAnimation();

    // Implemented in main_window_rail.cpp
    void handleRailMouseDown(float x, float y);
    bool handleRailMouseMove(float x);
    void handleRailMouseUp(bool& outWasDragging, uint64_t& outDownPillId, bool& outDownPillDel);

    void onSearchTextChanged();
    void onSubmitQuery();
    void selectHistoryItem(uint64_t id, bool resetScroll = true);
    void clearDisplayState();
    void deleteHistoryItem(uint64_t id);
    void clearAllHistory();
    void requestOnDemandAi();
    void showPillContextMenu(uint64_t itemId, int screenX, int screenY);
    void rebuildContentLayouts();

    // Implemented in main_window_render.cpp / main_window_rail.cpp
    static void drawCenteredText(ID2D1RenderTarget* rt, IDWriteFactory* dw, const std::wstring& s,
                                 IDWriteTextFormat* fmt, float fontSize, const RectF& r, ID2D1Brush* br,
                                 DWRITE_TEXT_ALIGNMENT hAlign = DWRITE_TEXT_ALIGNMENT_CENTER,
                                 bool ellipsisTrim = false);
    static void drawRoundedBox(ID2D1RenderTarget* rt, const RectF& r, float rad,
                               ID2D1Brush* fill, ID2D1Brush* border = nullptr, float sw = 1.0f);
    void renderToDC(HDC targetDc, const RECT* clipPx = nullptr);
    void drawHistoryRail(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                         UiLang uiLang, float topY, float W);
    float drawWelcomeView(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                          UiLang uiLang, float startX, float startY, float contentW);
    float drawResultView(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                         UiLang uiLang, float startX, float startY, float contentW);
    void drawStatusBar(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                       UiLang uiLang, float topY, float W, float H);

    HWND hwnd_ = nullptr;
    HWND searchEdit_ = nullptr;
    HWND tooltip_ = nullptr;
    HFONT editFont_ = nullptr;
    float editFontDpi_ = 0.0f;
    UiLang editFontLang_ = UiLang::En;
    int editHeightPx_ = 22;
    HBRUSH editBgBrush_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    ui::CustomWindowChrome chrome_{ 40.0f };
    bool trackingMouseLeave_ = false;
    bool suppressEditChange_ = false;

    AppConfig cfg_;
    size_t totalDictEntries_ = 0;
    const LookupHistoryStore* history_ = nullptr;
    Callbacks cbs_;

    bool dark_ = true;
    float dpiScale_ = 1.0f;
    bool inDpiChange_ = false;
    float clientW_ = 780.0f;
    float clientH_ = 588.0f;

    std::string aiStatusText_ = "Starting local AI...";
    bool aiReady_ = false;
    bool hasTouchpad_ = false;
    SpeakerController speaker_;
    bool copiedToast_ = false;
    uint64_t copiedToastEndTick_ = 0;

    // Displayed detail state
    bool hasDisplay_ = false;
    bool displayIsSentence_ = false;
    uint64_t selectedHistoryId_ = 0;
    std::string searchText_;
    std::string currentQuery_;
    DictEntry dict_;
    AiExplainResult ai_;
    bool hasAi_ = false;
    bool aiLoading_ = false;
    LookupOrigin currentOrigin_ = LookupOrigin::ManualSearch;
    int currentLookupCount_ = 0;
    std::vector<LookupContextEntry> currentContexts_;
    int64_t currentTimestampMs_ = 0;

    uint64_t nextReqId_ = 1;
    uint64_t activeReqId_ = 0;

    // Detail vertical scroll + history pill rail horizontal scroll / drag-slide
    float scrollY_ = 0.0f;
    float targetScrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float historyScrollX_ = 0.0f;
    float targetHistoryScrollX_ = 0.0f;
    float historyMaxScrollX_ = 0.0f;
    float speakPulse_ = 0.0f;
    platform::win32::VsyncFramePacer vsyncPacer_;
    bool vsyncReady_ = false;
    bool animRunning_ = false;
    std::chrono::steady_clock::time_point lastAnimTick_{};
    bool railPointerDown_ = false;
    bool railDragging_ = false;
    uint64_t railDownPillId_ = 0;
    bool railDownPillDel_ = false;
    float railDragStartX_ = 0.0f;
    float railDragStartScrollX_ = 0.0f;
    float lastMouseX_ = -1.0f;
    float lastMouseY_ = -1.0f;
    POINT lastMouseClientPx_{ -99999, -99999 };

    RectF searchBoxRect_{}, clearBtnRect_{}, translateBtnRect_{};
    RectF hoverPillRect_{}, snipBtnRect_{}, captionBtnRect_{}, settingsBtnRect_{};
    bool liveCaptionActive_ = false;
    bool elevatedGameDetected_ = false;
    RectF setupGuideBtnRect_{}, adminGameBtnRect_{};
    RectF lemmaChipRect_{}, wordSpeakerRect_{}, copyResultRect_{}, sentSpeakerRect_{}, generateAiBtnRect_{};
    std::vector<PillSnapshot> pillSnapshots_;
    std::vector<HistPillHit> histPills_;

    int hoveredCtrl_ = CtrlNone;
    int hoveredPillIdx_ = -1;
    bool hoveredPillDelete_ = false;
    bool pillDeleteRevealed_ = false;
    uint64_t pillRevealTargetId_ = 0;
    int hoveredEncounterIdx_ = -1;
    int hoveredEncounterSpeakerIdx_ = -1;
    int activeEncounterSpeakerIdx_ = -1;
    float sentenceBoxX_ = 0.0f;
    float sentenceBoxY_ = 0.0f;
    ui::SentenceWordHover sentenceHover_{};

    ui::D2DSurface surf_;
    AppIconHandles appIcons_;
    ui::DictTextFormats dictFmt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSmall_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtPill_;
    ui::DictSenseBlock senseBlock_;
    ui::BilingualSentenceBlock sentenceBlock_;
    std::vector<WordEncounterLayout> wordEncounters_;
    std::array<CachedTooltipSlot, 4> cachedTips_{};
    float lastContentLayoutW_ = 0.0f;

    // Cached result-card DirectWrite layouts rebuilt only when displayed data or width changes
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layHeadword_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layTags_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layTypoChip_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layLemmaChip_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layPhonetic_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layMissingHint_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> laySentenceQuery_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> laySentenceNote_;
    std::wstring typoChipText_;
    std::wstring lemmaChipText_;
    float headwordWidthDip_ = 0.0f;
    float headwordHeightDip_ = 30.0f;
    float headwordOptMidDip_ = 13.0f;
    float rightTagsReserveDip_ = 0.0f;
    float typoChipWidthDip_ = 0.0f;
    float lemmaChipWidthDip_ = 0.0f;
    float phoneticWidthDip_ = 0.0f;
    float phoneticOptMidDip_ = 10.0f;
    float sentenceQueryHeightDip_ = 22.0f;
    float sentenceNoteHeightDip_ = 20.0f;
};

} // namespace hoverdict
