#pragma once

#include "audio/audio_capture.h"
#include "caption/caption_types.h"
#include "common/i18n.h"
#include "common/types.h"
#include "ui/theme_tokens.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {
namespace ui {

inline constexpr float kCaptionMinWidthDip      = 360.0f;
inline constexpr float kCaptionMaxWidthDip      = 1600.0f;
inline constexpr float kCaptionMinHeightDip     = 84.0f;
inline constexpr float kCaptionMaxHeightDip     = 680.0f;
inline constexpr float kCaptionDefaultWidthDip  = 680.0f;
inline constexpr float kCaptionDefaultHeightDip = 156.0f;

inline constexpr int kCaptionMinFontSizePt     = 13;
inline constexpr int kCaptionMaxFontSizePt     = 34;
inline constexpr int kCaptionDefaultFontSizePt = 17;

inline constexpr float kCaptionHeaderLaneDip      = 30.0f;
inline constexpr float kCaptionPadXDip            = 18.0f;
inline constexpr float kCaptionPadBottomDip       = 12.0f;
inline constexpr float kCaptionResizeGripDip      = 7.0f;
inline constexpr float kCaptionSegmentLineGapDip  = 2.0f;
inline constexpr float kCaptionSegmentBlockGapDip = 9.0f;
inline constexpr float kCaptionFeedTopPadDip      = 2.0f;
inline constexpr size_t kCaptionMaxFeedSegments   = 80;

struct CaptionToolbarLabels {
    std::string pausedBadge;
    std::string sourceSystem;
    std::string sourceMic;
    std::string modeOrig;
    std::string modeTrans;
    std::string modeBilingual;
    std::string lockTip;
    std::string unlockTip;
    std::string jumpLive;
    std::string errorRetry;
    std::string errorSwitchModel;
};

struct CaptionToolbarMeasure {
    float pausedTextW       = 44.0f;
    float sourceSystemW     = 44.0f;
    float sourceMicW        = 28.0f;
    float modeOrigW         = 54.0f;
    float modeTransW        = 44.0f;
    float modeBilingualW    = 62.0f;
    float unlockTextW       = 52.0f;
    float jumpLiveTextW     = 48.0f;
    float errorRetryW       = 36.0f;
    float errorSwitchModelW = 74.0f;
};

struct CaptionErrorBannerContent {
    bool visible = false;
    bool showRetry = false;
    bool showSwitchModel = false;
    std::string text;
};

struct CaptionChromeLayout {
    RectF windowRectDip{};
    RectF headerBarDip{};
    RectF pauseBtnDip{};
    RectF meterSlotDip{};
    RectF clearBtnDip{};         // Purge existing transcript content
    RectF sourceSystemDip{};
    RectF sourceMicDip{};
    bool compactSourceIcons = false;
    RectF modeTrackDip{};
    RectF modeOrigDip{};
    RectF modeTransDip{};
    RectF modeBilingualDip{};
    RectF transparentBtnDip{}; // Toggle fully transparent native-subtitle overlay mode
    RectF alwaysOnTopBtnDip{}; // Normal mode: Always-on-Top pin toggle (empty in Transparent mode)
    RectF lockBtnDip{};        // Transparent mode: Click-Through Lock toggle (empty in Normal mode)
    RectF minimizeBtnDip{};
    RectF closeBtnDip{};
    RectF unlockPillDip{};       // Compact top-left pill active when Click-Through Lock is ON
    RectF unlockRevealZoneDip{}; // Generous top-left hover zone that reveals unlockPillDip
    RectF bodyViewportDip{};     // Constant regardless of hover state (zero hover text shift)
    RectF feedViewportDip{};     // Transcript feed viewport (equals bodyViewportDip when no error banner)
    RectF errorBannerDip{};      // Inline graceful error notice bar (empty when no active error)
    RectF errorTextDip{};        // Message + recovery tip area inside errorBannerDip
    RectF errorRetryBtnDip{};    // Inline [Retry] pill (empty when locked or !showRetry)
    RectF errorSwitchModelBtnDip{}; // Inline [Switch Model] pill (empty when locked or !showSwitchModel)
    RectF errorDismissBtnDip{};  // Inline [×] dismiss icon (empty when locked)
    RectF jumpLivePillDip{};
    bool tallFeedMode = false;

    const RectF& primaryModeBtnDip() const {
        return !lockBtnDip.empty() ? lockBtnDip : alwaysOnTopBtnDip;
    }
};

enum class CaptionControlHit : uint8_t {
    None = 0,
    LivePauseToggle,
    ClearTranscript,
    SourceSystemToggle,
    SourceMicToggle,
    ModeOrig,
    ModeTrans,
    ModeBilingual,
    TransparentToggle,
    AlwaysOnTopToggle,
    LockToggle,
    MinimizeButton,
    CloseButton,
    JumpLivePill,
    ErrorRetry,
    ErrorSwitchModel,
    ErrorDismiss
};

enum class CaptionDragKind : uint8_t {
    None = 0,
    MoveWindow,
    ResizeL, ResizeR, ResizeT, ResizeB,
    ResizeTL, ResizeTR, ResizeBL, ResizeBR
};

CaptionDragKind hitTestCaptionResizeGripDip(float xDip,
                                            float yDip,
                                            float widthDip,
                                            float heightDip,
                                            bool locked);

RectI computeCaptionDraggedRect(CaptionDragKind kind,
                                const RectI& startRectPx,
                                int dxPx,
                                int dyPx,
                                float dpiScale = 1.0f);

struct CaptionWordHitSpan {
    bool found = false;
    std::string word;
    uint32_t utf16Start = 0;
    uint32_t utf16Length = 0;
    size_t utf8Offset = std::string::npos;
    size_t utf8Length = 0;
    bool isProvisionalCjkChar = false;
};

int clampCaptionFontSizePt(int fontSizePt);

// Independent System / Mic toggle helper (always keeps at least one input active; both ON = Both).
AudioCaptureSource toggleCaptionAudioSource(AudioCaptureSource current, bool toggleMic);

CaptionToolbarLabels buildCaptionToolbarLabels(UiLang lang,
                                               bool paused,
                                               AudioCaptureSource source);

CaptionToolbarMeasure estimateCaptionToolbarMeasure(const CaptionToolbarLabels& labels);

CaptionErrorBannerContent buildCaptionErrorBannerContent(UiLang lang, const CaptionViewSnapshot& snap);

// Computes initial or restored screen-coordinate window placement clamped safely to monitor bounds.
// When savedX/savedY <= -99999, places bottom-centered 72 DIP above `workArea.bottom`.
RectI computeCaptionWindowPlacement(int savedX,
                                    int savedY,
                                    int savedWidthDip,
                                    int savedHeightDip,
                                    float dpiScale,
                                    const RectI& workArea,
                                    const RectI& monitorRect);

// Computes pure OS-neutral micro-toolbar and body viewport layout in DIP.
// `bodyViewportDip` never moves when hover state toggles, guaranteeing zero glyph jump on hover.
CaptionChromeLayout computeCaptionChromeLayout(float widthDip,
                                               float heightDip,
                                               int fontSizePt,
                                               bool locked,
                                               bool showJumpLivePill,
                                               const CaptionToolbarMeasure& measure,
                                               bool showErrorBanner = false,
                                               bool showErrorRetry = false,
                                               bool showErrorSwitchModel = false,
                                               bool transparentMode = false);

CaptionControlHit hitTestCaptionControls(const CaptionChromeLayout& chrome,
                                         float xDip,
                                         float yDip,
                                         bool locked,
                                         bool toolbarVisible);

struct CaptionTransStyle {
    RgbaColor textColor{ 1.0f, 1.0f, 1.0f, 1.0f }; // Pure crisp white default — no gray washout
    bool drawOutline = true;
    bool drawShadow  = true;
    float lineStripAlpha = 0.0f;                   // > 0 for translucent dark cinema subtitle strip
};

// Resolves user-configured Transparent Mode subtitle font color & background style presets.
CaptionTransStyle resolveCaptionTransStyle(const std::string& fontColorKey,
                                           const std::string& bgStyleKey);

struct CaptionSegmentDisplayLines {
    std::string originalText;
    std::string translationText;
    // True only when Original is the sole permanent row for this segment (OriginalOnly, or
    // Bilingual + confirmed sameLanguage). Never flips true transiently during the async gap
    // after ASR commit (!seg.streaming) while translation tokens are still in flight.
    bool origIsPrimary = false;
};

CaptionSegmentDisplayLines resolveCaptionSegmentDisplayLines(
    CaptionDisplayMode mode,
    const CaptionSegment& seg,
    const std::string& animatedOriginal,
    const std::string& animatedTranslation);

// Converts UTF-8 string to UTF-16 (`std::u16string`) with parallel byte-offset table (`utf16ToUtf8Byte` of size `u16.size() + 1`).
std::u16string utf8ToUtf16WithOffsets(const std::string& utf8,
                                      std::vector<size_t>* outUtf16ToUtf8Byte = nullptr);

// Extracts the lookup word at UTF-16 index `hitPos16` inside `sentenceUtf8` (with optional CJK dictionary compound expansion).
CaptionWordHitSpan extractCaptionWordAtUtf16(const std::string& sentenceUtf8,
                                             const char16_t* utf16,
                                             size_t utf16Len,
                                             const std::vector<size_t>& utf16ToUtf8Byte,
                                             uint32_t hitPos16,
                                             const std::function<bool(const std::string&)>& dictContains = {});

// Builds a direct-hit `OcrHit` for `LookupOrchestrator` from a resolved caption word span.
OcrHit buildCaptionDirectOcrHit(const CaptionWordHitSpan& span,
                                const std::string& sentenceUtf8,
                                const RectI& wordScreenRect,
                                const RectI& paragraphScreenRect);

} // namespace ui
} // namespace hoverdict
