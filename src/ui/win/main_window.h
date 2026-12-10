#pragma once

#include "common/types.h"
#include "ui/win/d2d_surface.h"
#include "ui/win/d2d_widgets.h"
#include "ui/win/dict_card_primitives.h"
#include "ui/speaker_controller.h"
#include "ui/win/tray_icon.h"
#include "ui/win/window_chrome.h"

#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <deque>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

class MainWindow {
public:
    struct Callbacks {
        std::function<DictEntry(const std::string& word)> onOfflineLookup;
        std::function<void(uint64_t reqId, const std::string& query)> onAiQuery;
        std::function<uint64_t(const std::string& text)> onSpeak;
        std::function<void()> onStopSpeak;
        std::function<void()> onOpenSettings;
        std::function<void()> onOpenOnboarding;
        std::function<void()> onToggleHoverEnabled;
        std::function<void()> onPreviewPopup;
    };

    MainWindow() = default;
    ~MainWindow();

    bool create(HINSTANCE hInst, const AppConfig& cfg, size_t totalDictEntries, Callbacks cbs);
    void destroy();

    void showAndFocus();
    void hide();
    bool isVisible() const { return hwnd_ && IsWindowVisible(hwnd_); }
    HWND hwnd() const { return hwnd_; }

    void updateConfig(const AppConfig& cfg, size_t totalDictEntries);
    void setAiServerStatus(const std::string& statusText, bool ready);
    const std::string& aiStatusText() const { return aiStatusText_; }
    bool aiReady() const { return aiReady_; }
    void applyAiResult(uint64_t reqId, const AiExplainResult& ai);
    void setSpeaking(uint64_t gen, bool speaking);
    void handleDisplayOrThemeChange();
    void setQueryAndTrigger(const std::string& query, bool runAi);

private:
    struct ChipBtn {
        std::string label;
        RectF rect;
    };

    static LRESULT CALLBACK editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR uid, DWORD_PTR refData);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool initD2D();
    void rebuildTextFormats();
    void updateThemeAndTitlebar();
    void updateSearchEditFontAndLayout();
    void updateTooltips();
    std::wstring formatHoverPillText() const;
    void hitTest(float x, float y, int& outCtrl, int& outChip, bool& outHist) const;

    void onSearchTextChanged();
    void onSubmitQuery();
    void addHistory(const std::string& word);
    void rebuildContentLayouts();

    // Implemented in main_window_render.cpp
    void renderToDC(HDC targetDc);
    float drawWelcomeView(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                          UiLang uiLang, float startY, float contentW);
    float drawResultView(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                         UiLang uiLang, float startY, float contentW);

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

    AppConfig cfg_;
    size_t totalDictEntries_ = 0;
    Callbacks cbs_;

    bool dark_ = true;
    float dpiScale_ = 1.0f;
    float clientW_ = 740.0f;
    float clientH_ = 540.0f;

    std::string aiStatusText_ = "Starting local AI...";
    bool aiReady_ = false;
    SpeakerController speaker_;
    bool copiedToast_ = false;
    uint64_t copiedToastEndTick_ = 0;

    std::string currentQuery_;
    DictEntry dict_;
    std::vector<bool> expandedBlocks_;
    AiExplainResult ai_;
    bool hasAi_ = false;
    bool aiLoading_ = false;
    uint64_t nextReqId_ = 1;
    uint64_t activeReqId_ = 0;
    std::deque<std::string> history_;

    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float contentBottomY_ = 0.0f;

    RectF searchBoxRect_{}, clearBtnRect_{}, translateBtnRect_{};
    RectF hoverPillRect_{}, settingsBtnRect_{}, previewBtnRect_{}, setupGuideBtnRect_{};
    RectF lemmaChipRect_{}, wordSpeakerRect_{}, sentSpeakerRect_{}, copyAiBtnRect_{};
    std::vector<ChipBtn> sampleChips_;
    std::vector<ChipBtn> historyChips_;

    int hoveredCtrl_ = 0; // 1=clear,2=translate,3=hoverPill,4=settings,5=preview,6=wordSpk,7=sentSpk,8=copyAi,9=lemmaChip,10=setupGuide
    int hoveredChipIdx_ = -1;
    int hoveredToggleBlock_ = -1;
    bool hoveredChipIsHist_ = false;
    float senseBlockX_ = 0.0f;
    float senseBlockY_ = 0.0f;
    float sentenceBoxX_ = 0.0f;
    float sentenceBoxY_ = 0.0f;
    ui::SentenceWordHover sentenceHover_{};

    ui::D2DSurface surf_;
    AppIconHandles appIcons_;
    ui::DictTextFormats dictFmt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSmall_;
    ui::DictSenseBlock senseBlock_;
    ui::BilingualSentenceBlock sentenceBlock_;
};

} // namespace hoverdict
