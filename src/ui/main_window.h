#pragma once

#include "common/types.h"
#include "ui/design_system.h"
#include "ui/speaker_controller.h"
#include "ui/tray_icon.h"
#include "ui/window_chrome.h"

#include <windows.h>
#include <d2d1.h>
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

    // Triggered on WM_DISPLAYCHANGE / WM_SETTINGCHANGE / resolution / HDR / DPI change
    void handleDisplayOrThemeChange();

    // Programmatic helper for QA verification
    void setQueryAndTrigger(const std::string& query, bool runAi);

private:
    struct SenseRow {
        std::string pos;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> posLay;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> defLay;
        float y = 0.0f;
        float h = 0.0f;
    };

    struct ChipBtn {
        std::string label;
        RectF rect;
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR uid, DWORD_PTR refData);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool initD2D();
    void rebuildTextFormats();
    bool ensureBackBuffer(int wPx, int hPx);
    void releaseBackBuffer();
    void releaseRenderTarget();
    void updateThemeAndTitlebar();
    void updateSearchEditFontAndLayout();
    void updateTooltips();
    std::wstring formatHoverPillText() const;

    void onSearchTextChanged();
    void onSubmitQuery();
    void addHistory(const std::string& word);
    void rebuildContentLayouts();
    void renderToDC(HDC targetDc);

    HWND hwnd_ = nullptr;
    HWND searchEdit_ = nullptr;
    HWND tooltip_ = nullptr;
    HFONT editFont_ = nullptr;
    float editFontDpi_ = 0.0f;
    UiLang editFontLang_ = UiLang::En;
    UiLang formatsUiLang_ = UiLang::En;
    bool formatsBuilt_ = false;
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

    // Query & result state
    std::string currentQuery_;
    DictEntry dict_;
    AiExplainResult ai_;
    bool hasAi_ = false;
    bool aiLoading_ = false;
    uint64_t nextReqId_ = 1;
    uint64_t activeReqId_ = 0;
    std::deque<std::string> history_;

    // Scroll & hover interaction
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float contentBottomY_ = 0.0f;
    float posColW_ = 34.0f;

    RectF searchBoxRect_{};
    RectF clearBtnRect_{};
    RectF translateBtnRect_{};
    RectF hoverPillRect_{};
    RectF settingsBtnRect_{};
    RectF previewBtnRect_{};
    RectF setupGuideBtnRect_{};
    RectF lemmaChipRect_{};
    RectF wordSpeakerRect_{};
    RectF sentSpeakerRect_{};
    RectF copyAiBtnRect_{};
    std::vector<ChipBtn> sampleChips_;
    std::vector<ChipBtn> historyChips_;

    int hoveredCtrl_ = 0; // 1=clear, 2=translate, 3=hoverPill, 4=settings, 5=preview, 6=wordSpk, 7=sentSpk, 8=copyAi, 9=lemmaChip, 10=setupGuide
    int hoveredChipIdx_ = -1;
    bool hoveredChipIsHist_ = false;

    // Direct2D & DirectWrite (double-buffered DCRenderTarget: 0 resize flicker, HDR/DPI-change immune!)
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    HDC backDc_ = nullptr;
    HBITMAP backBmp_ = nullptr;
    HGDIOBJ backOldBmp_ = nullptr;
    int backW_ = 0;
    int backH_ = 0;
    AppIconHandles appIcons_;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtHeadword_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtPhonetic_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtBadge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtMeta_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtDef_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSection_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSentEn_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtBody_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSmall_;

    std::vector<SenseRow> senseRows_;
};

} // namespace hoverdict
