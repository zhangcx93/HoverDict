#pragma once

#include "caption/caption_types.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/types.h"
#include "platform/win/pointer_watch_win.h"
#include "platform/win/window_driver_win.h"
#include "platform/win/win32_window_utils.h"
#include "ui/caption_animator.h"
#include "ui/caption_layout.h"
#include "ui/win/caption_glass.h"
#include "ui/win/d2d_surface.h"
#include "ui/win/d2d_widgets.h"
#include "ui/win/tray_icon.h"
#include "ui/win/window_chrome.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace hoverdict {

class CaptionWindow {
public:
    struct Callbacks {
        std::function<void()> onCloseRequested;
        std::function<void(bool paused)> onTogglePause;
        std::function<void()> onClearTranscript;
        std::function<void()> onRetryError;
        std::function<void()> onOpenAiSettings;
        std::function<void()> onDismissError;
        std::function<void(AudioCaptureSource source)> onChangeSource;
        std::function<void(CaptionDisplayMode mode)> onChangeDisplayMode;
        std::function<void(bool transparent)> onToggleTransparent;
        std::function<void(bool alwaysOnTop)> onToggleAlwaysOnTop;
        std::function<void(int fontSizePt)> onChangeFontSize;
        std::function<void(int xPx, int yPx, int widthDip, int heightDip)> onGeometryChanged;
        std::function<float()> queryLiveMeter;
        std::function<void(HWND captionHwnd)> onEnsureOverlaysAbove;
    };

    using DictContainsFn = std::function<bool(const std::string& word)>;

    CaptionWindow();
    ~CaptionWindow();

    CaptionWindow(const CaptionWindow&) = delete;
    CaptionWindow& operator=(const CaptionWindow&) = delete;

    bool create(HINSTANCE hInst, Callbacks cbs);
    void destroy();

    void show(const AppConfig& cfg, const CaptionViewSnapshot& initialSnap);
    void hide();
    void minimize();
    void restore();
    void applyConfig(const AppConfig& cfg);
    void applySnapshot(const CaptionViewSnapshot& snap);

    void setHoverLookupFreeze(bool frozen);
    bool isHoverLookupFrozen() const { return state_.hoverFrozen; }

    void setClickThroughLocked(bool locked);
    bool isClickThroughLocked() const { return state_.locked; }
    void setAlwaysOnTop(bool alwaysOnTop);
    bool isAlwaysOnTop() const { return state_.alwaysOnTop; }
    void setTransparentMode(bool transparent);
    bool isTransparentMode() const { return state_.transparentMode; }
    bool isPaused() const { return state_.displayedSnapshot.paused; }
    bool hasActiveErrorBanner() const { return !chrome_.errorBannerDip.empty(); }
    size_t displayedSegmentCount() const { return state_.displayedSnapshot.segments.size(); }
    AudioCaptureSource currentSource() const { return state_.displayedSnapshot.source; }
    CaptionDisplayMode currentDisplayMode() const { return state_.displayedSnapshot.displayMode; }

    void handleDisplayOrDpiChange();
    void reassertTopmostZOrder();

    bool tryResolveWordAtScreenPoint(int screenX,
                                     int screenY,
                                     const DictContainsFn& dictContains,
                                     OcrHit& outHit,
                                     bool checkWindowOcclusion = false) const;

    bool isVisible() const { return visible_; }
    bool isMinimized() const { return minimized_; }
    bool shouldKeepTopmost() const { return state_.shouldKeepTopmost(); }
    bool isTopmostApplied() const;
    bool isAnimTimerRunning() const { return frameDriver_.isAnimating(); }
    HWND hwnd() const { return hwnd_; }
    RectI windowScreenRect() const {
        return { winLeftPx_, winTopPx_, winLeftPx_ + winWPx_, winTopPx_ + winHPx_ };
    }
    float dpiScale() const { return dpiScale_; }
    int fontSizePt() const { return fontSizePt_; }
    const ui::CaptionChromeLayout& chromeLayoutDip() const { return chrome_; }

    struct FocalPointTelemetry {
        struct BlockPos {
            uint64_t segmentId = 0;
            float viewportTopDip = 0.0f;
            float heightDip = 0.0f;
            float origX = 0.0f;
            float origY = 0.0f;
            float transX = 0.0f;
            float transY = 0.0f;
            bool hasOrig = false;
            bool hasTrans = false;
        };
        bool hasSourceCaret = false;
        float sourceCaretX = 0.0f;
        float sourceCaretY = 0.0f;
        float sourceCaretAlpha = 0.0f;
        float sourceCorrectPulse = 0.0f;
        uint64_t sourceSegId = 0;

        bool hasTransCaret = false;
        float transCaretX = 0.0f;
        float transCaretY = 0.0f;
        float transCaretAlpha = 0.0f;
        float transCorrectPulse = 0.0f;
        uint64_t transSegId = 0;

        float effectiveScrollYDip = 0.0f;
        uint64_t frameCount = 0;
        std::vector<BlockPos> blocks;
    };

    void finishAnimationsNow();
    bool saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb = 0x141822) const;
    const FocalPointTelemetry& focalPointTelemetry() const { return telemetry_; }

private:
    using DragKind = ui::CaptionDragKind;

    enum ToolbarLabelSlot : size_t {
        kTbPaused = 0,
        kTbSourceSystem,
        kTbSourceMic,
        kTbModeOrig,
        kTbModeTrans,
        kTbModeBilingual,
        kTbUnlockTip,
        kTbJumpLive,
        kTbErrorRetry,
        kTbErrorSwitchModel,
        kTbSlotCount
    };

    struct CachedStaticTextLayout {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        float widthDip = 0.0f;
        float heightDip = 0.0f;
    };
    using StaticTextMemoKey = std::tuple<std::string, int32_t, int, UiLang>;

    struct LineTextBlob {
        std::string utf8;
        std::u16string u16;
        std::vector<size_t> u16ToU8;
    };

    struct RenderedLineHit {
        uint64_t segmentId = 0;
        uint64_t layoutVersion = 0;
        bool isTranslation = false;
        bool singlePrimary = false;
        size_t leadingTrimBytes = 0;
        float feedTopDip = 0.0f;
        std::shared_ptr<const LineTextBlob> text;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        float contentWidthDip = 0.0f;
        RectF rectDip{};
    };

    struct CachedLineLayout {
        float maxW = 0.0f;
        int fontPt = 0;
        UiLang uiLang = UiLang::En;
        bool singlePrimary = false;
        bool cjkDominant = false;
        uint64_t layoutVersion = 0;
        uint64_t usedGen = 0;
        std::shared_ptr<const LineTextBlob> text;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        float heightDip = 0.0f;
        float contentWidthDip = 0.0f;
    };

    struct ActiveLineSurface {
        ID2D1RenderTarget* parentRt = nullptr;
        UINT capWPx = 0;
        UINT capHPx = 0;
        float dpiScale = 0.0f;
        uint64_t key = 0;
        uint64_t layoutVersion = 0;
        uint64_t lastUsedGen = 0;
        uint32_t styleKey = 0;
        float widthDip = 0.0f;
        float heightDip = 0.0f;
        float padDip = 0.0f;
        Microsoft::WRL::ComPtr<ID2D1BitmapRenderTarget> rt;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fgBr;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> shBr;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;

        void reset() {
            bitmap.Reset();
            shBr.Reset();
            fgBr.Reset();
            rt.Reset();
            parentRt = nullptr;
            capWPx = capHPx = 0;
            dpiScale = 0.0f;
            key = layoutVersion = lastUsedGen = 0;
            styleKey = 0;
            widthDip = heightDip = padDip = 0.0f;
        }
    };

    struct CachedLineBitmap {
        ID2D1RenderTarget* rt = nullptr;
        uint64_t layoutVersion = 0;
        float dpiScale = 0.0f;
        float widthDip = 0.0f;
        float heightDip = 0.0f;
        float padDip = 0.0f;
        uint32_t styleKey = 0;
        uint64_t usedRenderGen = 0;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
    };

    struct SegmentVisualBlock {
        uint64_t segmentId = 0;
        bool isTail = false;
        float feedTopDip = 0.0f; // Immutable feed-space Y for exact zero-jump scroll anchoring
        float topDip = 0.0f;     // Viewport-space Y updated during layout & renderFrame()
        float heightDip = 0.0f;
        int origLineIdx = -1;
        int transLineIdx = -1;
    };

    static constexpr UINT_PTR kAnimTimerId          = 4201;
    static constexpr UINT_PTR kDeadlineTimerId      = 4202;
    static constexpr UINT WM_APP_CAPTION_VSYNC      = WM_APP + 188;
    static constexpr UINT WM_APP_CAPTION_METER_WAKE = WM_APP + 189;
    enum DeadlineSlot : size_t {
        kDeadlineToolbarHold = 0,
        kDeadlineCaretFade = 1
    };

    static void CALLBACK winEventHookProc(HWINEVENTHOOK hHook, DWORD event, HWND hwnd,
                                          LONG idObject, LONG idChild, DWORD dwEventThread, DWORD dwmsEventTime);

    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    static void queryMonitorBounds(HMONITOR hMon, RectI& outWork, RectI& outMon, float& outScale);
    bool ensureWindowCreated();
    bool initFactories();
    void resetTextAndRenderCaches();
    void clearDisplayedTranscriptState();
    void rebuildCaptionTextFormats();
    void ensureStatusTextLayout(float maxWidthDip);
    void ensureErrorTextLayout(float maxWidthDip);
    void capturePendingTransferOrigins();
    void syncCursorTargetsFromLayouts(bool snapImmediate);
    void rebuildChromeAndTextLayouts(bool viewportOnly = false, bool snapScrollImmediate = false);
    void renderFrame(bool isRetry = false);

    bool isActivelyResizing() const {
        return activeDrag_ != DragKind::None && activeDrag_ != DragKind::MoveWindow;
    }
    bool computeActiveDragRect(POINT ptScreen, RectI& outRect) const;
    bool applyActiveDragAtCursor(bool& outSizeChanged, bool& outPosChanged);
    void emitGeometryChanged();
    void applyDisplayOrDpiChange(UINT explicitDpi, const RECT* suggestedRect);
    void reassertTopmostInternal(bool forceOverlaySync);

    bool isFocusDimEnabled() const {
        return !state_.transparentMode && !chrome_.tallFeedMode;
    }
    void syncMeterWakeTarget();
    void syncMeterWakeTimer() { syncMeterWakeTarget(); }
    void armToolbarHoldTimerIfNeeded();

    DragKind hitTestResizeGripDip(float xDip, float yDip) const;
    LPCWSTR cursorForDragKind(DragKind kind) const;
    void updateHoverStateAtClient(int clientX, int clientY, bool schedulePaint);
    void handleControlClick(ui::CaptionControlHit ctrl);
    void handleWheel(int wheelDelta, bool ctrlDown);
    void syncLayeredClickThroughStyle(bool passThrough);
    void syncNoActivateStyle(bool noActivate);
    void syncLockHoverMonitorTimer();
    void tickLockUnlockHover();

    void updateWindowTitle();
    void syncTopmostPolicy(bool raiseNormalToTop = false);
    void syncMinimizedFromOsState();
    void handleMinimizedStateChanged(bool nowMinimized);
    void installForegroundTopmostHook();
    void uninstallForegroundTopmostHook();

    void startAnimTimer();
    void stopAnimTimer();
    void requestVsyncRepaint();
    void armCaretFadeTimerIfNeeded();
    void cancelCaretFadeTimer();
    bool tickAnimation(const ui::FrameTime& ft);

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    Callbacks cbs_;
    AppIconHandles appIcons_;
    bool visible_ = false;
    bool minimized_ = false;
    bool pausedByMinimize_ = false;
    bool dark_ = true;
    UiLang uiLang_ = UiLang::En;
    int fontSizePt_ = ui::kCaptionDefaultFontSizePt;
    float dpiScale_ = 1.0f;

    int winLeftPx_ = 100;
    int winTopPx_  = 100;
    int winWPx_    = 680;
    int winHPx_    = 136;

    ui::CaptionPresentationState state_;
    ui::CaptionTransStyle transStyle_{};

    bool exTransparentApplied_ = false;
    bool exNoActivateApplied_ = false;
    bool trackingMouseLeave_ = false;
    bool pendingResizeLayout_ = false;
    bool layoutDirty_ = false;
    bool singleFramePending_ = false;
    bool lockHoverDirty_ = false;
    std::chrono::steady_clock::time_point showTime_;

    ui::CaptionControlHit hoveredControl_ = ui::CaptionControlHit::None;
    ui::CaptionControlHit pressedControl_ = ui::CaptionControlHit::None;

    DragKind activeDrag_ = DragKind::None;
    DragKind hoverResizeKind_ = DragKind::None;
    POINT dragStartScreenPt_{};
    POINT dragLastScreenPt_{};
    RectI dragStartWinRect_{};
    bool dragMoved_ = false;
    bool dragPosDirty_ = false;
    bool dragUseHardwareCursor_ = false;
    float lastResizeRenderCostMs_ = 0.0f;

    ui::CaptionToolbarLabels labels_;
    ui::CaptionToolbarMeasure toolbarMeasure_;
    std::array<CachedStaticTextLayout, kTbSlotCount> toolbarLabelLayouts_;
    ui::MemoCell<StaticTextMemoKey, CachedStaticTextLayout> statusLayout_;
    ui::MemoCell<StaticTextMemoKey, CachedStaticTextLayout> errorTextLayout_;
    ui::CaptionErrorBannerContent errorBannerContent_;
    UiLang measuredToolbarLang_ = UiLang::En;
    int measuredToolbarFontPt_ = 0;
    bool toolbarMeasureValid_ = false;
    ui::CaptionChromeLayout chrome_;
    std::vector<RenderedLineHit> renderedLines_;
    std::vector<SegmentVisualBlock> visualBlocks_;
    std::unordered_map<uint64_t, CachedLineLayout> lineLayoutCache_;
    std::unordered_map<uint64_t, CachedLineBitmap> lineBitmapCache_;
    uint64_t layoutBuildGen_ = 0;
    uint64_t nextLayoutVersion_ = 0;
    uint64_t bitmapRenderGen_ = 0;

    ui::D2DSurface surf_;
    ui::CaptionGlassSurface glassSurface_;
    ID2D1RenderTarget* cachedBrushRt_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> scratchBrushA_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> scratchBrushB_;
    ID2D1RenderTarget* scratchMaskParentRt_ = nullptr;
    UINT scratchMaskWPx_ = 0;
    UINT scratchMaskHPx_ = 0;
    float scratchMaskScale_ = 0.0f;
    Microsoft::WRL::ComPtr<ID2D1BitmapRenderTarget> scratchMaskRt_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> scratchMaskBr_;
    std::array<ActiveLineSurface, 4> activeLineSurfs_{};
    uint64_t activeSurfUseSeq_ = 0;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> textRenderParams_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtOrigLatin_, fmtOrigCjk_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtTransLatin_, fmtTransCjk_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtToolbar_, fmtStatus_;
    int builtFontSizePt_ = 0;
    UiLang builtUiLang_ = UiLang::En;

    platform::win32::WindowFrameDriver frameDriver_;
    platform::win32::Win32BackgroundPointerWatch lockPointerWatch_;
    HWINEVENTHOOK fgEventHook_ = nullptr;
    FocalPointTelemetry telemetry_;
};

} // namespace hoverdict
