#pragma once

#include "caption/caption_orchestrator.h"
#include "common/i18n.h"
#include "common/types.h"
#include "platform/win/win32_window_utils.h"
#include "ui/caption_animator.h"
#include "ui/caption_layout.h"
#include "ui/win/caption_glass.h"
#include "ui/win/d2d_surface.h"
#include "ui/win/d2d_widgets.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {

namespace ui {
// Reusable titlebar CC glyph + active live dot painter shared with MainWindow titlebar.
void drawLiveCaptionTitleGlyph(ID2D1RenderTarget* rt,
                               ID2D1Factory* factory,
                               const RectF& btnRect,
                               bool liveActive,
                               bool hovered,
                               const UiPalette& pal);
} // namespace ui

class CaptionWindow {
public:
    struct Callbacks {
        std::function<void()> onCloseRequested;
        std::function<void(bool paused)> onTogglePause;
        std::function<void(AudioCaptureSource source)> onChangeSource;
        std::function<void(CaptionDisplayMode mode)> onChangeDisplayMode;
        std::function<void(bool transparent)> onToggleTransparent;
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
    void applyConfig(const AppConfig& cfg);
    void applySnapshot(const CaptionViewSnapshot& snap);

    void setHoverLookupFreeze(bool frozen);
    bool isHoverLookupFrozen() const { return hoverFrozen_; }

    void setClickThroughLocked(bool locked);
    bool isClickThroughLocked() const { return locked_; }
    void setTransparentMode(bool transparent);
    bool isTransparentMode() const { return transparentMode_; }
    bool isPaused() const { return displayedSnapshot_.paused; }
    AudioCaptureSource currentSource() const { return displayedSnapshot_.source; }
    CaptionDisplayMode currentDisplayMode() const { return displayedSnapshot_.displayMode; }

    void handleDisplayOrDpiChange();
    void reassertTopmostZOrder();

    bool tryResolveWordAtScreenPoint(int screenX,
                                     int screenY,
                                     const DictContainsFn& dictContains,
                                     OcrHit& outHit) const;

    bool isVisible() const { return visible_; }
    HWND hwnd() const { return hwnd_; }
    RectI windowScreenRect() const {
        return { winLeftPx_, winTopPx_, winLeftPx_ + winWPx_, winTopPx_ + winHPx_ };
    }
    float dpiScale() const { return dpiScale_; }
    int fontSizePt() const { return fontSizePt_; }
    const ui::CaptionChromeLayout& chromeLayoutDip() const { return chrome_; }

    void finishAnimationsNow();
    bool saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb = 0x141822) const;

private:
    enum class DragKind : uint8_t {
        None = 0,
        MoveWindow,
        ResizeL, ResizeR, ResizeT, ResizeB,
        ResizeTL, ResizeTR, ResizeBL, ResizeBR
    };

    struct RenderedLineHit {
        uint64_t segmentId = 0;
        bool isTranslation = false;
        bool dimmedSlot = false;
        std::string utf8;
        std::u16string u16;
        std::vector<size_t> u16ToU8;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        float contentWidthDip = 0.0f;
        RectF rectDip{};
    };

    struct CachedLineLayout {
        std::string utf8;
        float maxW = 0.0f;
        int fontPt = 0;
        UiLang uiLang = UiLang::En;
        bool singlePrimary = false;
        uint64_t usedGen = 0;
        std::u16string u16;
        std::vector<size_t> u16ToU8;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        float heightDip = 0.0f;
        float contentWidthDip = 0.0f;
    };

    struct SegmentVisualBlock {
        uint64_t segmentId = 0;
        bool streaming = false;
        bool dimmedContext = false;
        float feedTopDip = 0.0f; // Immutable feed-space Y for exact zero-jump scroll anchoring
        float topDip = 0.0f;     // Viewport-space Y updated during renderFrame()
        float heightDip = 0.0f;
        int origLineIdx = -1;
        int transLineIdx = -1;
    };

    static constexpr UINT_PTR kAnimTimerId       = 4201;
    static constexpr UINT_PTR kLockHoverTimerId  = 4202;
    static constexpr UINT_PTR kTopmostGuardTimer = 4203;
    static constexpr UINT_PTR kMeterWakeTimerId  = 4204;
    static constexpr UINT WM_APP_CAPTION_VSYNC   = WM_APP + 188;

    static void CALLBACK winEventHookProc(HWINEVENTHOOK hHook, DWORD event, HWND hwnd,
                                          LONG idObject, LONG idChild, DWORD dwEventThread, DWORD dwmsEventTime);

    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool initFactories();
    void rebuildCaptionTextFormats();
    void rebuildChromeAndTextLayouts(bool viewportOnly = false);
    void renderFrame(bool isRetry = false);
    bool isActivelyResizing() const {
        return activeDrag_ != DragKind::None && activeDrag_ != DragKind::MoveWindow;
    }
    bool computeActiveDragRect(POINT ptScreen, RectI& outRect) const;
    bool applyActiveDragAtCursor(bool& outSizeChanged, bool& outPosChanged);

    void syncStreamTargetFromSnapshot(bool snapImmediate);
    void capturePendingTransferOrigins();
    bool advanceStreamReveal(float dt);
    bool isActivelyRevealingStream() const;

    DragKind hitTestResizeGripDip(float xDip, float yDip) const;
    LPCWSTR cursorForDragKind(DragKind kind) const;
    void updateHoverStateAtClient(int clientX, int clientY, bool schedulePaint);
    void handleControlClick(ui::CaptionControlHit ctrl);
    void handleWheel(int wheelDelta, bool ctrlDown);
    void syncLayeredClickThroughStyle(bool passThrough);
    void tickLockUnlockHover();
    void tickMeterWakeCheck();

    void installForegroundTopmostHook();
    void uninstallForegroundTopmostHook();

    void startAnimTimer();
    void stopAnimTimer();
    void requestVsyncRepaint();
    void tickAnimation();

    HWND hwnd_ = nullptr;
    Callbacks cbs_;
    bool visible_ = false;
    bool dark_ = true;
    UiLang uiLang_ = UiLang::En;
    int fontSizePt_ = ui::kCaptionDefaultFontSizePt;
    float dpiScale_ = 1.0f;

    int winLeftPx_ = 100;
    int winTopPx_  = 100;
    int winWPx_    = 680;
    int winHPx_    = 136;

    CaptionViewSnapshot liveSnapshot_;
    CaptionViewSnapshot displayedSnapshot_;
    bool hasPendingFrozenSnapshot_ = false;
    bool hoverFrozen_ = false;

    // Per-segment full-VSync streaming reveal & backspace-retype auto-correction animator
    ui::CaptionTextAnimator textAnim_;

    bool transparentMode_ = false;
    ui::CaptionTransStyle transStyle_{};
    float backdropMix_ = 1.0f; // 1.0 = solid card, 0.0 = transparent mode
    float glassMix_ = 0.0f;    // 1.0 = frosted glass hover overlay in transparent mode, 0.0 = none

    bool locked_ = false;
    bool exTransparentApplied_ = false;
    bool unlockZoneHovered_ = false;
    bool unlockPillHovered_ = false;
    float unlockReveal_ = 0.0f;

    bool mouseInside_ = false;
    bool trackingMouseLeave_ = false;
    bool pendingResizeLayout_ = false;
    bool layoutDirty_ = false;
    uint64_t toolbarHoldUntilMs_ = 0;
    float toolbarReveal_ = 0.0f;
    float fadeAlpha_ = 1.0f;
    std::chrono::steady_clock::time_point showTime_;
    float liveMeterSmoothed_ = 0.0f;

    bool pinnedToLive_ = true;
    float scrollY_ = 0.0f;
    float targetScrollY_ = 0.0f;
    float minScrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float totalFeedHeightDip_ = 0.0f;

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
    uint64_t lastDragCommitMs_ = 0;
    uint64_t lastDragTextPaintMs_ = 0;

    ui::CaptionToolbarLabels labels_;
    ui::CaptionToolbarMeasure toolbarMeasure_;
    UiLang measuredToolbarLang_ = UiLang::En;
    int measuredToolbarFontPt_ = 0;
    bool toolbarMeasureValid_ = false;
    ui::CaptionChromeLayout chrome_;
    std::vector<RenderedLineHit> renderedLines_;
    std::vector<SegmentVisualBlock> visualBlocks_;
    std::unordered_map<uint64_t, CachedLineLayout> lineLayoutCache_;
    uint64_t layoutBuildGen_ = 0;

    ui::D2DSurface surf_;
    ui::CaptionGlassSurface glassSurface_;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> textRenderParams_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtOrigLatin_, fmtOrigCjk_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtTransLatin_, fmtTransCjk_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtToolbar_, fmtStatus_;
    int builtFontSizePt_ = 0;
    UiLang builtUiLang_ = UiLang::En;

    platform::win32::VsyncFramePacer vsyncPacer_;
    bool vsyncReady_ = false;
    bool animTimerRunning_ = false;
    std::chrono::steady_clock::time_point lastTick_;
    HWINEVENTHOOK fgEventHook_ = nullptr;
};

} // namespace hoverdict
