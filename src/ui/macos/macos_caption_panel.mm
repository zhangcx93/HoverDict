#include "ui/macos/macos_caption_panel.h"
#include "ui/macos/macos_ui_common.h"
#include "ui/caption_animator.h"

#include "audio/macos/audio_meter_wake_mac.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "platform/platform.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

namespace hoverdict {

namespace {

size_t countLeadingAsciiTrimBytesMac(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && static_cast<unsigned char>(s[i]) <= 0x20u) ++i;
    return i;
}

ui::RgbaColor lerpRgba(const ui::RgbaColor& a, const ui::RgbaColor& b, float t) {
    const float u = std::clamp(t, 0.0f, 1.0f);
    return {
        a.r + (b.r - a.r) * u,
        a.g + (b.g - a.g) * u,
        a.b + (b.b - a.b) * u,
        a.a + (b.a - a.a) * u
    };
}

CGColorRef createCgColor(const ui::RgbaColor& c, float alphaMul = 1.0f) {
    return CGColorCreateSRGB(c.r, c.g, c.b, std::clamp(c.a * alphaMul, 0.0f, 1.0f));
}

void setLayerBg(CALayer* layer, const ui::RgbaColor& c, float alphaMul = 1.0f) {
    if (!layer) return;
    CGColorRef cg = createCgColor(c, alphaMul);
    layer.backgroundColor = cg;
    if (cg) CGColorRelease(cg);
}

void setLayerBorder(CALayer* layer, CGFloat width, const ui::RgbaColor& c, float alphaMul = 1.0f) {
    if (!layer) return;
    layer.borderWidth = width;
    CGColorRef cg = createCgColor(c, alphaMul);
    layer.borderColor = cg;
    if (cg) CGColorRelease(cg);
}

uint64_t packCardLineStyleSignature(bool dark, bool primaryTone, int scaleBucket) {
    return (1ULL << 62u) |
           (static_cast<uint64_t>(scaleBucket & 0x3FF) << 16u) |
           (primaryTone ? 2ULL : 0ULL) |
           (dark ? 1ULL : 0ULL);
}

uint64_t packTransLineStyleSignature(const ui::CaptionTransStyle& st, int scaleBucket) {
    const uint64_t r = static_cast<uint64_t>(std::lround(std::clamp(st.textColor.r, 0.0f, 1.0f) * 255.0f));
    const uint64_t g = static_cast<uint64_t>(std::lround(std::clamp(st.textColor.g, 0.0f, 1.0f) * 255.0f));
    const uint64_t b = static_cast<uint64_t>(std::lround(std::clamp(st.textColor.b, 0.0f, 1.0f) * 255.0f));
    const uint64_t flags = (st.drawOutline ? 16ULL : 0ULL) |
                           (st.drawShadow ? 32ULL : 0ULL);
    return (2ULL << 62u) |
           (static_cast<uint64_t>(scaleBucket & 0x3FF) << 40u) |
           (r << 24u) | (g << 16u) | (b << 8u) | flags;
}

void drawMacPausePlayIcon(CGContextRef ctx, float cx, float cy, bool paused,
                          const ui::RgbaColor& col, float alphaMul = 1.0f) {
    if (!paused) {
        macui::fillRoundedRect(ctx, CGRectMake(cx - 3.9, cy - 4.5, 2.6, 9.0), 0.9, col, alphaMul);
        macui::fillRoundedRect(ctx, CGRectMake(cx + 1.3, cy - 4.5, 2.6, 9.0), 0.9, col, alphaMul);
        return;
    }
    CGContextSaveGState(ctx);
    CGContextSetRGBFillColor(ctx, col.r, col.g, col.b, std::clamp(col.a * alphaMul, 0.0f, 1.0f));
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, cx - 3.0, cy - 4.6);
    CGContextAddLineToPoint(ctx, cx + 4.4, cy);
    CGContextAddLineToPoint(ctx, cx - 3.0, cy + 4.6);
    CGContextClosePath(ctx);
    CGContextFillPath(ctx);
    CGContextRestoreGState(ctx);
}

void drawMacSpeakerIcon(CGContextRef ctx, float cx, float cy,
                        const ui::RgbaColor& col, float alphaMul = 1.0f) {
    const float a = std::clamp(col.a * alphaMul, 0.0f, 1.0f);
    CGContextSaveGState(ctx);
    CGContextSetRGBFillColor(ctx, col.r, col.g, col.b, a);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, cx - 4.8, cy - 1.9);
    CGContextAddLineToPoint(ctx, cx - 2.4, cy - 1.9);
    CGContextAddLineToPoint(ctx, cx + 0.3, cy - 4.4);
    CGContextAddLineToPoint(ctx, cx + 0.3, cy + 4.4);
    CGContextAddLineToPoint(ctx, cx - 2.4, cy + 1.9);
    CGContextAddLineToPoint(ctx, cx - 4.8, cy + 1.9);
    CGContextClosePath(ctx);
    CGContextFillPath(ctx);

    CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, a);
    CGContextSetLineWidth(ctx, 1.2);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextBeginPath(ctx);
    CGContextAddArc(ctx, cx + 0.5, cy, 2.6, -0.78, 0.78, 0);
    CGContextStrokePath(ctx);
    CGContextBeginPath(ctx);
    CGContextAddArc(ctx, cx + 0.5, cy, 4.7, -0.82, 0.82, 0);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
}

void drawMacMicIcon(CGContextRef ctx, float cx, float cy,
                    const ui::RgbaColor& col, float alphaMul = 1.0f) {
    const float a = std::clamp(col.a * alphaMul, 0.0f, 1.0f);
    macui::fillRoundedRect(ctx, CGRectMake(cx - 2.0, cy - 5.0, 4.0, 5.6), 2.0, col, alphaMul);
    CGContextSaveGState(ctx);
    CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, a);
    CGContextSetLineWidth(ctx, 1.2);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextBeginPath(ctx);
    CGContextAddArc(ctx, cx, cy - 0.6, 3.6, 0.0, M_PI, 0);
    CGContextStrokePath(ctx);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, cx, cy + 3.0);
    CGContextAddLineToPoint(ctx, cx, cy + 4.9);
    CGContextMoveToPoint(ctx, cx - 2.3, cy + 4.9);
    CGContextAddLineToPoint(ctx, cx + 2.3, cy + 4.9);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
}

void drawMacTransparentToggleIcon(CGContextRef ctx, float cx, float cy, bool transparentActive,
                                  const ui::RgbaColor& col, float alphaMul = 1.0f) {
    const float a = std::clamp(col.a * alphaMul, 0.0f, 1.0f);
    const float l = cx - 5.2f, r = cx + 5.2f, t = cy - 4.3f, b = cy + 4.3f;
    if (transparentActive) {
        const float k = 2.6f;
        CGContextSaveGState(ctx);
        CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, a);
        CGContextSetLineWidth(ctx, 1.25);
        CGContextSetLineCap(ctx, kCGLineCapRound);
        CGContextSetLineJoin(ctx, kCGLineJoinRound);
        CGContextBeginPath(ctx);
        CGContextMoveToPoint(ctx, l, t + k); CGContextAddLineToPoint(ctx, l, t); CGContextAddLineToPoint(ctx, l + k, t);
        CGContextMoveToPoint(ctx, r - k, t); CGContextAddLineToPoint(ctx, r, t); CGContextAddLineToPoint(ctx, r, t + k);
        CGContextMoveToPoint(ctx, l, b - k); CGContextAddLineToPoint(ctx, l, b); CGContextAddLineToPoint(ctx, l + k, b);
        CGContextMoveToPoint(ctx, r - k, b); CGContextAddLineToPoint(ctx, r, b); CGContextAddLineToPoint(ctx, r, b - k);
        CGContextStrokePath(ctx);
        CGContextRestoreGState(ctx);
    } else {
        macui::strokeRoundedRect(ctx, CGRectMake(l, t, r - l, b - t), 1.8, 1.2, col, alphaMul);
    }
    macui::fillRoundedRect(ctx, CGRectMake(cx - 3.3, cy - 0.6, 6.6, 1.5), 0.7, col, alphaMul);
    macui::fillRoundedRect(ctx, CGRectMake(cx - 2.2, cy + 1.6, 4.4, 1.3), 0.65, col, alphaMul);
}

void drawMacLockPadlockIcon(CGContextRef ctx, float cx, float cy, bool locked,
                            const ui::RgbaColor& col, float alphaMul = 1.0f) {
    const float a = std::clamp(col.a * alphaMul, 0.0f, 1.0f);
    macui::strokeRoundedRect(ctx, CGRectMake(cx - 4.2, cy - 0.6, 8.4, 5.8), 1.4, 1.25, col, alphaMul);
    const float l = cx - 2.6f, r = cx + 2.6f, t = cy - 4.6f;
    CGContextSaveGState(ctx);
    CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, a);
    CGContextSetLineWidth(ctx, 1.25);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetLineJoin(ctx, kCGLineJoinRound);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, l, cy - 0.6);
    CGContextAddLineToPoint(ctx, l, t + 1.8);
    CGContextAddArc(ctx, cx, t + 1.8, 2.6, M_PI, 0.0, 0);
    CGContextAddLineToPoint(ctx, r, locked ? (cy - 0.6) : (cy - 2.3));
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
}

void drawMacPinIcon(CGContextRef ctx, float cx, float cy, bool pinned,
                    const ui::RgbaColor& col, float alphaMul = 1.0f) {
    const float a = std::clamp(col.a * alphaMul, 0.0f, 1.0f);
    CGContextSaveGState(ctx);
    CGContextTranslateCTM(ctx, cx, cy);
    if (!pinned) CGContextRotateCTM(ctx, 38.0 * M_PI / 180.0);
    CGContextSetRGBFillColor(ctx, col.r, col.g, col.b, a);
    CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, a);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetLineJoin(ctx, kCGLineJoinRound);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, -1.9, -4.4);
    CGContextAddLineToPoint(ctx, 1.9, -4.4);
    CGContextAddLineToPoint(ctx, 2.1, -0.5);
    CGContextAddLineToPoint(ctx, 4.0, 1.1);
    CGContextAddLineToPoint(ctx, -4.0, 1.1);
    CGContextAddLineToPoint(ctx, -2.1, -0.5);
    CGContextClosePath(ctx);
    if (pinned) {
        CGContextSetLineWidth(ctx, 0.75);
        CGContextDrawPath(ctx, kCGPathFillStroke);
    } else {
        CGContextSetLineWidth(ctx, 1.2);
        CGContextStrokePath(ctx);
    }
    CGContextSetLineWidth(ctx, pinned ? 1.55 : 1.3);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, -2.9, -4.4);
    CGContextAddLineToPoint(ctx, 2.9, -4.4);
    CGContextStrokePath(ctx);
    CGContextSetLineWidth(ctx, pinned ? 1.45 : 1.25);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, 0.0, 1.1);
    CGContextAddLineToPoint(ctx, 0.0, 5.1);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
}

void drawMacClearTrashIcon(CGContextRef ctx, float cx, float cy,
                           const ui::RgbaColor& col, float alphaMul = 1.0f) {
    const float a = std::clamp(col.a * alphaMul, 0.0f, 1.0f);
    macui::strokeRoundedRect(ctx, CGRectMake(cx - 3.3, cy - 3.1, 6.6, 7.8), 1.1, 1.2, col, alphaMul);
    CGContextSaveGState(ctx);
    CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, a);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetLineWidth(ctx, 1.2);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, cx - 1.5, cy - 3.3);
    CGContextAddLineToPoint(ctx, cx - 1.5, cy - 4.7);
    CGContextAddLineToPoint(ctx, cx + 1.5, cy - 4.7);
    CGContextAddLineToPoint(ctx, cx + 1.5, cy - 3.3);
    CGContextMoveToPoint(ctx, cx - 4.5, cy - 3.2);
    CGContextAddLineToPoint(ctx, cx + 4.5, cy - 3.2);
    CGContextStrokePath(ctx);
    CGContextSetLineWidth(ctx, 1.0);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, cx - 1.2, cy - 1.0);
    CGContextAddLineToPoint(ctx, cx - 1.2, cy + 2.8);
    CGContextMoveToPoint(ctx, cx + 1.2, cy - 1.0);
    CGContextAddLineToPoint(ctx, cx + 1.2, cy + 2.8);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
}

void drawMacMinimizeIcon(CGContextRef ctx, float cx, float cy,
                         const ui::RgbaColor& col, float alphaMul = 1.0f) {
    const float a = std::clamp(col.a * alphaMul, 0.0f, 1.0f);
    CGContextSaveGState(ctx);
    CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, a);
    CGContextSetLineWidth(ctx, 1.35);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, cx - 4.2, cy);
    CGContextAddLineToPoint(ctx, cx + 4.2, cy);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
}

void drawMacCloseIcon(CGContextRef ctx, float cx, float cy,
                      const ui::RgbaColor& col, float alphaMul = 1.0f) {
    const float a = std::clamp(col.a * alphaMul, 0.0f, 1.0f);
    CGContextSaveGState(ctx);
    CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, a);
    CGContextSetLineWidth(ctx, 1.35);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, cx - 3.6, cy - 3.6);
    CGContextAddLineToPoint(ctx, cx + 3.6, cy + 3.6);
    CGContextMoveToPoint(ctx, cx + 3.6, cy - 3.6);
    CGContextAddLineToPoint(ctx, cx - 3.6, cy + 3.6);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
}

void drawMacPillText(CGContextRef ctx,
                     const RectF& r,
                     const std::string& s,
                     NSFont* font,
                     NSColor* col,
                     CGFloat leftInset = 0.0) {
    if (s.empty() || !font || !col) return;
    NSString* ns = macui::nsFromUtf8(s);
    NSDictionary* attrs = @{ NSFontAttributeName : font, NSForegroundColorAttributeName : col };
    NSSize sz = [ns sizeWithAttributes:attrs];
    const CGFloat x = (leftInset > 0.0)
        ? (r.left + leftInset)
        : (r.left + (r.width() - sz.width) * 0.5);
    const CGFloat y = (r.top - 0.5) + ((r.height() + 0.5) - sz.height) * 0.5;
    const bool needClip = (x < r.left + 1.0) || (x + sz.width > r.right - 1.0);
    if (needClip) {
        CGContextSaveGState(ctx);
        CGContextClipToRect(ctx, CGRectMake(r.left + 1.0, r.top, std::max<CGFloat>(0.0, r.width() - 2.0), r.height()));
    }
    [ns drawAtPoint:NSMakePoint(x, y) withAttributes:attrs];
    if (needClip) {
        CGContextRestoreGState(ctx);
    }
}

struct MacCtLineMetric {
    CTLineRef line = nullptr;
    CGFloat originX = 0.0;
    CGFloat originY = 0.0;
    CGFloat ascent = 0.0;
    CGFloat descent = 0.0;
    CGFloat width = 0.0;
    float topDip = 0.0f;
    float bottomDip = 0.0f;
    CFRange strRange{ 0, 0 };

    MacCtLineMetric() = default;
    ~MacCtLineMetric() { if (line) CFRelease(line); }
    MacCtLineMetric(const MacCtLineMetric&) = delete;
    MacCtLineMetric& operator=(const MacCtLineMetric&) = delete;
    MacCtLineMetric(MacCtLineMetric&& o) noexcept
        : line(o.line), originX(o.originX), originY(o.originY),
          ascent(o.ascent), descent(o.descent), width(o.width),
          topDip(o.topDip), bottomDip(o.bottomDip), strRange(o.strRange) {
        o.line = nullptr;
    }
    MacCtLineMetric& operator=(MacCtLineMetric&& o) noexcept {
        if (this != &o) {
            if (line) CFRelease(line);
            line = o.line;
            originX = o.originX;
            originY = o.originY;
            ascent = o.ascent;
            descent = o.descent;
            width = o.width;
            topDip = o.topDip;
            bottomDip = o.bottomDip;
            strRange = o.strRange;
            o.line = nullptr;
        }
        return *this;
    }
};

struct MacCachedLineLayout {
    std::string utf8;
    float maxW = 0.0f;
    int fontPt = 0;
    bool singlePrimary = false;
    uint64_t usedGen = 0;
    std::u16string u16;
    std::vector<size_t> u16ToU8;
    std::vector<MacCtLineMetric> lines;
    float heightDip = 0.0f;
    float contentWidthDip = 0.0f;
    float caretX = 0.0f;
    float caretTop = 0.0f;
    float caretLineH = 0.0f;
    bool hasCaretAnchor = false;
};

struct MacCaptionLineLayout {
    uint64_t segmentId = 0;
    bool isTranslation = false;
    size_t leadingTrimBytes = 0;
    std::shared_ptr<const MacCachedLineLayout> cached;
    float feedTopDip = 0.0f;
    RectF rectDip{};
};

struct MacCaptionVisualBlock {
    uint64_t segmentId = 0;
    bool isTail = false;
    float feedTopDip = 0.0f;
    float topDip = 0.0f;
    float heightDip = 0.0f;
    int origLineIdx = -1;
    int transLineIdx = -1;
};

enum class MacChromeLayerKind : uint8_t {
    Toolbar = 0,
    UnhoveredBadge,
    UnlockPill,
    JumpLive,
    ResizeGrip,
    ErrorBanner
};

using MacDragKind = ui::CaptionDragKind;

} // namespace

} // namespace hoverdict

@interface HoverDictCaptionPanelWindow : NSPanel
@property(nonatomic, assign) hoverdict::MacCaptionPanel::Impl* captionOwner;
@end

@interface HoverDictCaptionWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) hoverdict::MacCaptionPanel::Impl* owner;
@end

// Single-endpoint GPU-cached glyph bitmap layer (pure Card OR pure Transparent endpoint).
// Never re-rasterized during Transparent <-> Card cross-fades, focus dimming, or scrolling.
@interface HoverDictCaptionLineBitmapLayer : CALayer {
@public
    std::shared_ptr<const hoverdict::MacCachedLineLayout> _layout;
    uint64_t _styleSig;
    hoverdict::ui::RgbaColor _fillCol;
    bool _transparentStyle;
    bool _drawOutline;
    bool _drawShadow;
    bool _drawCardShadow;
    float _padX;
    float _padY;
}
@end

// Zero-backing-store container layer per visible caption line: hosts at most 1 bitmap sublayer
// in steady state and cross-fades _cardLayer <-> _transLayer purely on GPU during mode transitions.
@interface HoverDictCaptionLineLayer : CALayer {
@public
    HoverDictCaptionLineBitmapLayer* _cardLayer;
    HoverDictCaptionLineBitmapLayer* _transLayer;
    uint64_t _usedGen;
    float _lastStripAlpha;
}
@end

// Lightweight GPU-cached chrome layer for static toolbar/badges/pills. Fades via CALayer.opacity
// without redrawing a single pixel; only re-rendered when chrome state or hover changes.
@interface HoverDictCaptionChromeLayer : CALayer
@property(nonatomic, assign) hoverdict::MacCaptionPanel::Impl* owner;
@property(nonatomic, assign) hoverdict::MacChromeLayerKind kind;
@end

// Pure input/tracking host view with zero monolithic drawRect: overhead.
@interface HoverDictCaptionContentView : NSView
@property(nonatomic, assign) hoverdict::MacCaptionPanel::Impl* owner;
@end

namespace hoverdict {

struct MacCaptionPanel::Impl {
    Callbacks cbs;
    HoverDictCaptionPanelWindow* panel = nil;
    HoverDictCaptionWindowDelegate* windowDelegate = nil;
    NSView* glassView = nil;
    HoverDictCaptionContentView* contentView = nil;
    NSTrackingArea* trackingArea = nil;
    macui::MacDisplayFramePacer animPacer;
    NSTimer* caretFadeTimer = nil;
    NSTimer* meterTimer = nil;
    id lockGlobalMouseMonitor = nil;
    id lockLocalMouseMonitor = nil;
    uint64_t lastLockHoverPollMs = 0;
    std::shared_ptr<std::atomic<bool>> aliveToken = std::make_shared<std::atomic<bool>>(true);

    // Native CoreAnimation retained layer tree (all sublayers of contentView.layer)
    CALayer* cardBackdropLayer = nil;
    CALayer* glassChromeLayer = nil;
    CALayer* glassTintLayer = nil;
    CALayer* glassTopCrownLayer = nil;
    CALayer* glassOuterRingLayer = nil;
    CALayer* glassInnerRingLayer = nil;
    CALayer* glassLeftCapLayer = nil;
    CALayer* glassRightCapLayer = nil;

    CALayer* bodyClipLayer = nil;
    CALayer* feedLayer = nil;
    CATextLayer* statusTextLayer = nil;
    CALayer* origCaretHaloLayer = nil;
    CALayer* origCaretLayer = nil;
    CALayer* transCaretHaloLayer = nil;
    CALayer* transCaretLayer = nil;

    HoverDictCaptionChromeLayer* unhoveredLayer = nil;
    HoverDictCaptionChromeLayer* unlockPillLayer = nil;
    HoverDictCaptionChromeLayer* toolbarLayer = nil;
    HoverDictCaptionChromeLayer* errorBannerLayer = nil;
    HoverDictCaptionChromeLayer* jumpLiveLayer = nil;
    HoverDictCaptionChromeLayer* resizeGripLayer = nil;
    CALayer* toolbarMeterLayers[3] = { nil, nil, nil };
    CALayer* unhoveredMeterLayers[3] = { nil, nil, nil };

    std::unordered_map<uint64_t, HoverDictCaptionLineLayer*> lineLayers;
    uint64_t lineLayerSyncGen = 0;

    bool visible = false;
    bool minimized = false;
    bool pausedByMinimize = false;
    uint32_t quietMeterTicks = 0;
    bool dark = true;
    std::string theme = "dark";
    std::string transFontColorKey;
    std::string transBgStyleKey;
    UiLang uiLang = UiLang::En;
    int fontSizePt = ui::kCaptionDefaultFontSizePt;

    int winLeftPts = 120;
    int winTopPts = 120;
    int winWPts = static_cast<int>(ui::kCaptionDefaultWidthDip);
    int winHPts = static_cast<int>(ui::kCaptionDefaultHeightDip);

    ui::CaptionPresentationState state;
    ui::CaptionTransStyle transStyle{};
    bool layoutDirty = false;
    std::chrono::steady_clock::time_point lastAnimTick;

    ui::CaptionControlHit hoveredControl = ui::CaptionControlHit::None;
    ui::CaptionControlHit pressedControl = ui::CaptionControlHit::None;
    MacDragKind activeDrag = MacDragKind::None;
    MacDragKind hoverResize = MacDragKind::None;
    PointI dragStartQuartz{};
    RectI dragStartRect{};
    bool dragMoved = false;

    ui::CaptionToolbarLabels labels;
    ui::CaptionToolbarMeasure measure;
    ui::CaptionErrorBannerContent errorBannerContent;
    UiLang measuredToolbarLang = UiLang::En;
    bool toolbarMeasureValid = false;
    ui::CaptionChromeLayout chrome;
    std::vector<MacCaptionLineLayout> renderedLines;
    std::vector<MacCaptionVisualBlock> visualBlocks;
    std::unordered_map<uint64_t, std::shared_ptr<MacCachedLineLayout>> lineLayoutCache;
    uint64_t layoutBuildGen = 0;

    struct CaretLayerCache {
        bool visible = false;
        bool haloVisible = false;
        CGRect pillFrame = CGRectZero;
        CGRect haloFrame = CGRectZero;
        float opacity = -1.0f;
        uint32_t colorKey = 0;
    };

    CTParagraphStyleRef ctParagraphStyle = nullptr;
    float lastGlassAlpha = -1.0f;
    int lastGlassHidden = -1;
    uint64_t lastMeterSampleMs = 0;
    uint64_t lastMeterSig = 0;
    float lastFeedScrollY = std::numeric_limits<float>::quiet_NaN();
    CaretLayerCache origCaretCache;
    CaretLayerCache transCaretCache;
    std::string lastStatusText;
    bool lastStatusError = false;
    int lastStatusStyleKey = -1;
    int lastBackdropStyleKey = -1;
    uint64_t lastToolbarSig = 0;
    uint64_t lastUnhoveredSig = 0;
    uint64_t lastUnlockSig = 0;
    uint64_t lastJumpSig = 0;
    uint64_t lastGripSig = 0;
    uint64_t lastErrorBannerSig = 0;

    bool isActivelyResizing() const {
        return activeDrag != MacDragKind::None && activeDrag != MacDragKind::MoveWindow;
    }

    bool shouldKeepTopmost() const {
        return state.shouldKeepTopmost();
    }

    CGFloat currentBackingScale() const {
        if (panel && panel.backingScaleFactor > 0.5) return panel.backingScaleFactor;
        if (NSScreen* sc = [NSScreen mainScreen]) return std::max<CGFloat>(1.0, sc.backingScaleFactor);
        return 2.0;
    }

    void updateWindowTitle() {
        if (!panel) return;
        std::string titleUtf8 = "HoverDict \xE2\x80\x94 " + std::string(trUtf8(uiLang, StrId::MainLiveCaption));
        panel.title = macui::nsFromUtf8(titleUtf8);
        if (visible) {
            [NSApp changeWindowsItem:panel title:panel.title filename:NO];
        }
    }

    void syncTopmostPolicy() {
        if (!panel) return;
        if (shouldKeepTopmost()) {
            // Use NSFloatingWindowLevel (3) rather than NSStatusWindowLevel + 1 (26) so third-party
            // screenshot overlays (e.g. WeChat for Mac at NSStatusWindowLevel = 25) and macOS menus
            // always layer naturally above Live Caption while still floating over Full-Screen Spaces.
            panel.floatingPanel = YES;
            panel.becomesKeyOnlyIfNeeded = YES;
            panel.level = NSFloatingWindowLevel;
            panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                       NSWindowCollectionBehaviorFullScreenAuxiliary |
                                       NSWindowCollectionBehaviorStationary |
                                       NSWindowCollectionBehaviorIgnoresCycle;
        } else {
            panel.floatingPanel = NO;
            panel.becomesKeyOnlyIfNeeded = NO;
            panel.level = NSNormalWindowLevel;
            panel.collectionBehavior = NSWindowCollectionBehaviorDefault;
        }
    }

    HoverDictCaptionChromeLayer* makeChromeLayer(MacChromeLayerKind kind, CGFloat zPos) {
        HoverDictCaptionChromeLayer* lyr = [HoverDictCaptionChromeLayer layer];
        lyr.owner = this;
        lyr.kind = kind;
        lyr.contentsFormat = kCAContentsFormatRGBA8Uint;
        lyr.contentsScale = currentBackingScale();
        lyr.zPosition = zPos;
        lyr.hidden = YES;
        return lyr;
    }

    void ensurePanelCreated() {
        if (panel) return;
        windowDelegate = [[HoverDictCaptionWindowDelegate alloc] init];
        windowDelegate.owner = this;

        NSRect initRect = NSMakeRect(120, 120, winWPts, winHPts);
        panel = [[HoverDictCaptionPanelWindow alloc]
            initWithContentRect:initRect
                      styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskMiniaturizable |
                                 NSWindowStyleMaskNonactivatingPanel)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        panel.captionOwner = this;
        panel.delegate = windowDelegate;
        panel.releasedWhenClosed = NO;
        panel.excludedFromWindowsMenu = NO;
        panel.opaque = NO;
        panel.backgroundColor = [NSColor clearColor];
        // Keep `hasShadow = NO` on this non-opaque borderless streaming window: macOS WindowServer
        // otherwise recomputes the dynamic alpha-derived window shadow on every CoreAnimation commit
        // (+10-15% WindowServer CPU during live typing/meter ticks). Card separation uses a crisp GPU border.
        panel.hasShadow = NO;
        panel.hidesOnDeactivate = NO;
        panel.canHide = NO;
        panel.sharingType = NSWindowSharingReadOnly;
        updateWindowTitle();
        syncTopmostPolicy();

        // Behind-window blur strictly for brief transparent-mode mouse-over hover; stays hidden & Inactive
        // in Card mode and unhovered Transparent mode so WindowServer performs zero live video blur.
        NSVisualEffectView* vev = [[NSVisualEffectView alloc] initWithFrame:panel.contentView.bounds];
        vev.material = NSVisualEffectMaterialHUDWindow;
        vev.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        vev.state = NSVisualEffectStateInactive;
        vev.hidden = YES;
        vev.wantsLayer = YES;
        vev.layer.cornerRadius = 13.0;
        vev.layer.masksToBounds = YES;
        glassView = vev;
        glassView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [panel.contentView addSubview:glassView];

        contentView = [[HoverDictCaptionContentView alloc] initWithFrame:panel.contentView.bounds];
        contentView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        contentView.wantsLayer = YES;
        contentView.owner = this;
        [panel.contentView addSubview:contentView];

        CALayer* root = contentView.layer;
        if (!root) return;
        root.geometryFlipped = YES;
        const CGFloat scale = currentBackingScale();

        // 1) Solid Card backdrop layer (pure GPU fill + border, zero drawInContext:)
        cardBackdropLayer = [CALayer layer];
        cardBackdropLayer.cornerRadius = 13.0;
        cardBackdropLayer.borderWidth = 1.0;
        cardBackdropLayer.zPosition = 1.0;
        [root addSublayer:cardBackdropLayer];

        // 2) Hover Frosted-Glass chrome overlay (pure GPU layers, zero drawInContext:)
        glassChromeLayer = [CALayer layer];
        glassChromeLayer.cornerRadius = 13.0;
        glassChromeLayer.masksToBounds = YES;
        glassChromeLayer.zPosition = 2.0;
        glassChromeLayer.hidden = YES;

        glassTintLayer = [CALayer layer];
        glassTintLayer.cornerRadius = 13.0;
        setLayerBg(glassTintLayer, { 0.82f, 0.90f, 1.0f, 0.18f });
        [glassChromeLayer addSublayer:glassTintLayer];

        glassTopCrownLayer = [CALayer layer];
        glassTopCrownLayer.cornerRadius = 11.5;
        setLayerBg(glassTopCrownLayer, { 1.0f, 1.0f, 1.0f, 0.16f });
        [glassChromeLayer addSublayer:glassTopCrownLayer];

        glassOuterRingLayer = [CALayer layer];
        glassOuterRingLayer.cornerRadius = 12.5;
        setLayerBorder(glassOuterRingLayer, 1.3, { 0.05f, 0.09f, 0.16f, 0.28f });
        [glassChromeLayer addSublayer:glassOuterRingLayer];

        glassInnerRingLayer = [CALayer layer];
        glassInnerRingLayer.cornerRadius = 11.8;
        setLayerBorder(glassInnerRingLayer, 1.15, { 1.0f, 1.0f, 1.0f, 0.72f });
        [glassChromeLayer addSublayer:glassInnerRingLayer];

        auto makeGlassCap = [&]() {
            CALayer* cap = [CALayer layer];
            cap.cornerRadius = 9.5;
            setLayerBg(cap, { 0.08f, 0.13f, 0.21f, 0.44f });
            setLayerBorder(cap, 0.95, { 1.0f, 1.0f, 1.0f, 0.48f });
            return cap;
        };
        glassLeftCapLayer = makeGlassCap();
        glassRightCapLayer = makeGlassCap();
        [glassChromeLayer addSublayer:glassLeftCapLayer];
        [glassChromeLayer addSublayer:glassRightCapLayer];
        [root addSublayer:glassChromeLayer];

        // 3) Clipped caption body + GPU-scrolled feed container
        bodyClipLayer = [CALayer layer];
        bodyClipLayer.masksToBounds = YES;
        bodyClipLayer.zPosition = 5.0;
        [root addSublayer:bodyClipLayer];

        feedLayer = [CALayer layer];
        [bodyClipLayer addSublayer:feedLayer];

        statusTextLayer = [CATextLayer layer];
        statusTextLayer.contentsFormat = kCAContentsFormatRGBA8Uint;
        statusTextLayer.contentsScale = scale;
        statusTextLayer.truncationMode = kCATruncationEnd;
        statusTextLayer.wrapped = NO;
        statusTextLayer.hidden = YES;
        statusTextLayer.zPosition = 2.0;
        [bodyClipLayer addSublayer:statusTextLayer];

        auto makeCaretHalo = [&]() {
            CALayer* h = [CALayer layer];
            h.cornerRadius = 2.1;
            h.zPosition = 9.0;
            h.hidden = YES;
            setLayerBg(h, { 0.0f, 0.0f, 0.0f, 0.80f });
            [feedLayer addSublayer:h];
            return h;
        };
        auto makeCaretPill = [&]() {
            CALayer* p = [CALayer layer];
            p.cornerRadius = 1.2;
            p.zPosition = 10.0;
            p.hidden = YES;
            [feedLayer addSublayer:p];
            return p;
        };
        origCaretHaloLayer = makeCaretHalo();
        origCaretLayer = makeCaretPill();
        transCaretHaloLayer = makeCaretHalo();
        transCaretLayer = makeCaretPill();

        // 4) Independent chrome layers (fade via GPU opacity, zero redraw on animations)
        unhoveredLayer = makeChromeLayer(MacChromeLayerKind::UnhoveredBadge, 8.0);
        unlockPillLayer = makeChromeLayer(MacChromeLayerKind::UnlockPill, 9.0);
        toolbarLayer = makeChromeLayer(MacChromeLayerKind::Toolbar, 9.0);
        errorBannerLayer = makeChromeLayer(MacChromeLayerKind::ErrorBanner, 10.5);
        jumpLiveLayer = makeChromeLayer(MacChromeLayerKind::JumpLive, 11.0);
        resizeGripLayer = makeChromeLayer(MacChromeLayerKind::ResizeGrip, 10.0);

        [root addSublayer:unhoveredLayer];
        [root addSublayer:unlockPillLayer];
        [root addSublayer:toolbarLayer];
        [root addSublayer:errorBannerLayer];
        [root addSublayer:jumpLiveLayer];
        [root addSublayer:resizeGripLayer];

        for (int i = 0; i < 3; ++i) {
            CALayer* tb = [CALayer layer];
            tb.cornerRadius = 1.15;
            tb.hidden = YES;
            [toolbarLayer addSublayer:tb];
            toolbarMeterLayers[i] = tb;

            CALayer* uh = [CALayer layer];
            uh.cornerRadius = 1.15;
            uh.hidden = YES;
            [unhoveredLayer addSublayer:uh];
            unhoveredMeterLayers[i] = uh;
        }
    }

    void queryScreenBoundsForSavedOrCursor(int savedX, int savedY, RectI& outWork, RectI& outMon) const {
        const CGFloat pH = macui::primaryDisplayHeightPts();
        NSPoint targetPt = [NSEvent mouseLocation];
        if (savedX != std::numeric_limits<int>::min() && savedY != std::numeric_limits<int>::min()) {
            targetPt = NSMakePoint(static_cast<CGFloat>(savedX) + 16.0, pH - (static_cast<CGFloat>(savedY) + 16.0));
        }
        NSScreen* target = nil;
        for (NSScreen* sc in [NSScreen screens]) {
            if (NSPointInRect(targetPt, sc.frame)) { target = sc; break; }
        }
        if (!target) {
            NSPoint mouseLoc = [NSEvent mouseLocation];
            for (NSScreen* sc in [NSScreen screens]) {
                if (NSPointInRect(mouseLoc, sc.frame)) { target = sc; break; }
            }
        }
        if (!target) target = [NSScreen mainScreen] ?: ([NSScreen screens].firstObject);
        if (!target) {
            outWork = outMon = { 0, 0, 1440, 900 };
            return;
        }
        NSRect mf = target.frame;
        NSRect vf = target.visibleFrame;
        outMon = {
            static_cast<int>(std::lround(mf.origin.x)),
            static_cast<int>(std::lround(pH - (mf.origin.y + mf.size.height))),
            static_cast<int>(std::lround(mf.origin.x + mf.size.width)),
            static_cast<int>(std::lround(pH - mf.origin.y))
        };
        outWork = {
            static_cast<int>(std::lround(vf.origin.x)),
            static_cast<int>(std::lround(pH - (vf.origin.y + vf.size.height))),
            static_cast<int>(std::lround(vf.origin.x + vf.size.width)),
            static_cast<int>(std::lround(pH - vf.origin.y))
        };
    }

    void applyPanelQuartzRect(bool redraw = true) {
        if (!panel) return;
        RectI q{ winLeftPts, winTopPts, winLeftPts + winWPts, winTopPts + winHPts };
        [panel setFrame:macui::quartzRectToAppKit(q) display:(redraw ? YES : NO)];
    }

    CGRect bodyClipCgRect() const {
        const auto& vp = chrome.feedViewportDip;
        const CGFloat x0 = std::max<CGFloat>(0.0, vp.left - 8.0);
        const CGFloat x1 = std::min<CGFloat>(static_cast<CGFloat>(winWPts), vp.right + 8.0);
        const CGFloat y1 = std::min<CGFloat>(static_cast<CGFloat>(winHPts) - 2.5, vp.bottom + 6.0);
        return CGRectMake(x0, vp.top, std::max<CGFloat>(0.0, x1 - x0), std::max<CGFloat>(0.0, y1 - vp.top));
    }

    static uint32_t utf8ByteToUtf16IdxMac(const std::vector<size_t>& u16ToU8, size_t u8Byte) {
        if (u16ToU8.empty()) return 0;
        const auto it = std::lower_bound(u16ToU8.begin(), u16ToU8.end(), u8Byte);
        if (it == u16ToU8.end()) return static_cast<uint32_t>(u16ToU8.size() - 1u);
        return static_cast<uint32_t>(it - u16ToU8.begin());
    }

    void capturePendingTransferOrigins() {
        auto& transfers = state.textAnim.activeTransfers();
        if (transfers.empty() || renderedLines.empty()) return;
        for (auto& tr : transfers) {
            if (tr.originCaptured) continue;
            for (const auto& rl : renderedLines) {
                if (rl.segmentId != tr.fromSegId || rl.isTranslation != tr.isTranslation) continue;
                if (!rl.cached || rl.cached->lines.empty() || rl.cached->u16.empty()) break;
                const auto& c = *rl.cached;
                const size_t adjStart = (tr.fromSplitUtf8Byte > rl.leadingTrimBytes)
                    ? (tr.fromSplitUtf8Byte - rl.leadingTrimBytes)
                    : 0u;
                const CFIndex startIdx = static_cast<CFIndex>(std::min<uint32_t>(
                    static_cast<uint32_t>(c.u16.size() - 1u), utf8ByteToUtf16IdxMac(c.u16ToU8, adjStart)));
                const MacCtLineMetric* hitLm = &c.lines.back();
                for (const auto& lm : c.lines) {
                    if (startIdx >= lm.strRange.location &&
                        startIdx < lm.strRange.location + std::max<CFIndex>(1, lm.strRange.length)) {
                        hitLm = &lm;
                        break;
                    }
                }
                if (hitLm && hitLm->line) {
                    const CGFloat offX = CTLineGetOffsetForStringIndex(hitLm->line, startIdx, nullptr);
                    const float hx = static_cast<float>(hitLm->originX + offX);
                    const CFIndex endIdx = static_cast<CFIndex>(std::min<uint32_t>(
                        static_cast<uint32_t>(c.u16.size()),
                        utf8ByteToUtf16IdxMac(c.u16ToU8, adjStart + tr.carriedUtf8Bytes)));
                    const MacCtLineMetric* endLm = hitLm;
                    if (endIdx > startIdx) {
                        const CFIndex probeIdx = endIdx - 1;
                        for (const auto& lm : c.lines) {
                            if (probeIdx >= lm.strRange.location &&
                                probeIdx < lm.strRange.location + std::max<CFIndex>(1, lm.strRange.length)) {
                                endLm = &lm;
                                break;
                            }
                        }
                    }
                    if (endLm && endLm != hitLm && endLm->topDip > hitLm->topDip + 4.0f) {
                        tr.fromX = rl.rectDip.left;
                        tr.fromFeedY = rl.feedTopDip + endLm->topDip;
                        tr.carriedWidthDip = std::max(16.0f, c.contentWidthDip);
                    } else {
                        tr.fromX = rl.rectDip.left + hx;
                        tr.fromFeedY = rl.feedTopDip + hitLm->topDip;
                        if (endIdx > startIdx && endIdx <= hitLm->strRange.location + hitLm->strRange.length) {
                            const CGFloat endOffX = CTLineGetOffsetForStringIndex(hitLm->line, endIdx, nullptr);
                            tr.carriedWidthDip = std::max(16.0f, static_cast<float>(endOffX - offX));
                        } else {
                            tr.carriedWidthDip = std::max(16.0f, c.contentWidthDip - hx);
                        }
                    }
                    tr.originCaptured = true;
                }
                break;
            }
        }
    }

    void syncCursorTargetsFromLayouts(bool snapImmediate) {
        if (visualBlocks.empty()) return;
        const auto& vp = chrome.feedViewportDip;
        const float effScrollY = state.effectiveScrollY(static_cast<float>(currentBackingScale()));
        const auto& srcCur = state.textAnim.sourceCursor();
        const auto& trCur = state.textAnim.translationCursor();

        auto updateFromLine = [&](int lineIdx, bool isTranslationCursor) {
            if (lineIdx < 0) return;
            const auto& rl = renderedLines[static_cast<size_t>(lineIdx)];
            if (!rl.cached || !rl.cached->hasCaretAnchor) return;
            const auto& c = *rl.cached;
            float winX = rl.rectDip.left;
            float winY = vp.top + rl.feedTopDip - effScrollY;
            const auto* tr = state.textAnim.findTransferForTarget(rl.segmentId, rl.isTranslation);
            const bool hasGlide = (tr != nullptr) &&
                tr->resolveGlideOrigin(rl.rectDip.left, winY, vp.right, effScrollY, vp.top, winX, winY);
            const float cx = std::clamp(winX + c.caretX + 2.2f, vp.left, vp.right - 3.6f);
            const float ch = std::max(13.0f, c.caretLineH * 0.76f);
            const float feedY = (winY - vp.top + effScrollY) + c.caretTop + std::max(1.0f, (c.caretLineH - ch) * 0.5f);
            state.textAnim.setCursorTarget(isTranslationCursor, cx, feedY, ch, snapImmediate, hasGlide);
        };

        for (const auto& blk : visualBlocks) {
            if (blk.origLineIdx >= 0 && blk.segmentId == srcCur.segId) {
                updateFromLine(blk.origLineIdx, false);
            }
            if (blk.transLineIdx >= 0) {
                if (blk.segmentId == trCur.segId) {
                    updateFromLine(blk.transLineIdx, true);
                } else if (blk.origLineIdx < 0 && blk.segmentId == srcCur.segId) {
                    updateFromLine(blk.transLineIdx, false);
                }
            }
        }
    }

    void syncPanelBackdropProperties() {
        // Activate behind-window blur strictly while in Transparent mode on mouse hover.
        // Deactivate NSVisualEffectView immediately on Transparent -> Card so WindowServer stops
        // expensive real-time BehindWindow Gaussian blur passes on Frame 0 while pure-GPU
        // glassChromeLayer smoothly cross-fades beneath cardBackdropLayer.
        const float bm = std::clamp(state.backdropMix, 0.0f, 1.0f);
        const float transMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
        const float paneGlass = (!state.transparentMode || state.locked)
            ? 0.0f
            : std::clamp(state.glassMix, 0.0f, 1.0f);
        const float glassAlpha = 0.72f * paneGlass * transMix;
        const int glassHidden = (glassAlpha <= 0.01f) ? 1 : 0;
        if (glassView) {
            NSVisualEffectView* vev = [glassView isKindOfClass:[NSVisualEffectView class]]
                ? static_cast<NSVisualEffectView*>(glassView)
                : nil;
            if (lastGlassHidden != glassHidden) {
                if (vev) {
                    vev.state = glassHidden ? NSVisualEffectStateInactive : NSVisualEffectStateActive;
                }
                glassView.hidden = glassHidden ? YES : NO;
                lastGlassHidden = glassHidden;
                if (glassHidden) lastGlassAlpha = -1.0f;
            }
            if (!glassHidden && (lastGlassAlpha < 0.0f || std::fabs(lastGlassAlpha - glassAlpha) >= 0.018f)) {
                glassView.alphaValue = glassAlpha;
                lastGlassAlpha = glassAlpha;
            }
        }
    }

    void syncChromeLayers() {
        if (!contentView || !contentView.layer) return;
        const CGFloat w = static_cast<CGFloat>(winWPts);
        const CGFloat h = static_cast<CGFloat>(winHPts);
        const CGRect bounds = CGRectMake(0.0, 0.0, w, h);
        const CGFloat scale = currentBackingScale();
        const int scaleBucket = static_cast<int>(std::lround(scale * 100.0));

        const float bm = std::clamp(state.backdropMix, 0.0f, 1.0f);
        const float transMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
        const float paneGlass = state.locked ? 0.0f : std::clamp(state.glassMix, 0.0f, 1.0f);
        const float glassHover = paneGlass * transMix;
        // Snap chrome raster signatures to discrete endpoints so transitions cross-fade on GPU
        // without re-rasterizing CoreGraphics/AppKit toolbar & badge bitmaps 25 times.
        const uint64_t transEndpointBit = (transMix >= 0.45f) ? 1ULL : 0ULL;
        const uint64_t glassEndpointBit = (glassHover >= 0.45f) ? 1ULL : 0ULL;
        const bool paused = state.displayedSnapshot.paused;
        const float ta = state.locked ? 0.0f : std::clamp(state.toolbarReveal, 0.0f, 1.0f);
        const float unhoveredBase = state.locked
            ? (0.85f * (1.0f - std::clamp(state.unlockReveal, 0.0f, 1.0f)))
            : std::max(0.0f, 1.0f - state.toolbarReveal * 1.35f);
        const float unhoveredAlpha = paused ? unhoveredBase : (unhoveredBase * bm);
        const float ua = state.locked ? std::clamp(state.unlockReveal, 0.0f, 1.0f) : 0.0f;

        [CATransaction begin];
        [CATransaction setDisableActions:YES];

        auto setFrameIfChanged = [](CALayer* lyr, CGRect f) {
            if (lyr && !CGRectEqualToRect(lyr.frame, f)) lyr.frame = f;
        };
        auto setHiddenIfChanged = [](CALayer* lyr, BOOL h) {
            if (lyr && lyr.hidden != h) lyr.hidden = h;
        };
        auto setOpacityIfChanged = [](CALayer* lyr, float op) {
            if (lyr && std::fabs(lyr.opacity - op) > 0.003f) lyr.opacity = op;
        };

        // 1) Solid Card backdrop (crisp contrast border replaces WindowServer dynamic alpha shadow)
        const int bgStyleKey = dark ? 1 : 0;
        if (lastBackdropStyleKey != bgStyleKey) {
            setLayerBg(cardBackdropLayer,
                       dark ? ui::RgbaColor{ 0.06f, 0.07f, 0.10f, 0.94f }
                            : ui::RgbaColor{ 0.97f, 0.98f, 0.99f, 0.97f });
            setLayerBorder(cardBackdropLayer, 1.0,
                           dark ? ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.15f }
                                : ui::RgbaColor{ 0.06f, 0.10f, 0.18f, 0.19f });
            lastBackdropStyleKey = bgStyleKey;
        }
        setFrameIfChanged(cardBackdropLayer, bounds);
        const BOOL cardHidden = (bm <= 0.01f) ? YES : NO;
        setHiddenIfChanged(cardBackdropLayer, cardHidden);
        if (!cardHidden) setOpacityIfChanged(cardBackdropLayer, bm);

        // 2) Hover Frosted-Glass chrome
        setFrameIfChanged(glassChromeLayer, bounds);
        const BOOL glassHidden = (glassHover <= 0.01f) ? YES : NO;
        setHiddenIfChanged(glassChromeLayer, glassHidden);
        if (!glassHidden) {
            setOpacityIfChanged(glassChromeLayer, glassHover);
            setFrameIfChanged(glassTintLayer, bounds);
            setFrameIfChanged(glassTopCrownLayer, CGRectMake(1.0, 1.0, std::max<CGFloat>(0.0, w - 2.0),
                                                             std::max<CGFloat>(0.0, std::min<CGFloat>(h - 2.0, 34.0))));
            setFrameIfChanged(glassOuterRingLayer, CGRectInset(bounds, 0.5, 0.5));
            setFrameIfChanged(glassInnerRingLayer, CGRectInset(bounds, 1.2, 1.2));

            const bool showCaps = (!state.locked && glassHover > 0.02f && ta > 0.02f);
            setHiddenIfChanged(glassLeftCapLayer, !showCaps);
            setHiddenIfChanged(glassRightCapLayer, !showCaps);
            if (showCaps) {
                const auto& leadBtn = chrome.primaryModeBtnDip();
                const CGFloat lx0 = std::max<CGFloat>(4.0, leadBtn.left - 4.5);
                const CGFloat lx1 = chrome.clearBtnDip.right + 4.5;
                setFrameIfChanged(glassLeftCapLayer, CGRectMake(lx0, 3.0, std::max<CGFloat>(16.0, lx1 - lx0), 28.0));
                const CGFloat rx0 = chrome.sourceSystemDip.left - 4.5;
                const CGFloat rx1 = std::min<CGFloat>(w - 4.0, chrome.closeBtnDip.right + 4.5);
                setFrameIfChanged(glassRightCapLayer, CGRectMake(rx0, 3.0, std::max<CGFloat>(16.0, rx1 - rx0), 28.0));
                setOpacityIfChanged(glassLeftCapLayer, ta);
                setOpacityIfChanged(glassRightCapLayer, ta);
            }
        }

        // 3) Unhovered indicator (live dot + meter OR paused badge)
        const CGFloat uhW = paused ? std::max<CGFloat>(80.0, 44.0 + measure.pausedTextW) : 52.0;
        setFrameIfChanged(unhoveredLayer, CGRectMake(0.0, 0.0, uhW, 30.0));
        setHiddenIfChanged(unhoveredLayer, (unhoveredAlpha <= 0.02f) ? YES : NO);
        if (unhoveredAlpha > 0.02f) {
            setOpacityIfChanged(unhoveredLayer, unhoveredAlpha);
            const uint64_t sig = (transEndpointBit << 28u) |
                                 (static_cast<uint64_t>(scaleBucket) << 16u) |
                                 (static_cast<uint64_t>(uiLang) << 8u) |
                                 (paused ? 1ULL : 0ULL) |
                                 (dark ? 2ULL : 0ULL);
            if (sig != lastUnhoveredSig) {
                lastUnhoveredSig = sig;
                unhoveredLayer.contentsScale = scale;
                [unhoveredLayer setNeedsDisplay];
            }
        }

        // 4) Unlock pill (Locked click-through mode)
        const auto& ur = chrome.unlockPillDip;
        setFrameIfChanged(unlockPillLayer, CGRectMake(ur.left, ur.top, std::max<CGFloat>(0.0, ur.width()), std::max<CGFloat>(0.0, ur.height())));
        setHiddenIfChanged(unlockPillLayer, (!state.locked || ua <= 0.01f) ? YES : NO);
        if (state.locked && ua > 0.01f) {
            setOpacityIfChanged(unlockPillLayer, ua);
            const uint64_t sig = (transEndpointBit << 28u) |
                                 (static_cast<uint64_t>(scaleBucket) << 16u) |
                                 (static_cast<uint64_t>(uiLang) << 8u) |
                                 (state.unlockPillHovered ? 1ULL : 0ULL) |
                                 (dark ? 2ULL : 0ULL);
            if (sig != lastUnlockSig) {
                lastUnlockSig = sig;
                unlockPillLayer.contentsScale = scale;
                [unlockPillLayer setNeedsDisplay];
            }
        }

        // 5) Micro-toolbar (drawn once per state change; opacity fades on GPU)
        const CGFloat tbH = std::max<CGFloat>(34.0, chrome.bodyViewportDip.top);
        setFrameIfChanged(toolbarLayer, CGRectMake(0.0, 0.0, w, tbH));
        setHiddenIfChanged(toolbarLayer, (state.locked || ta <= 0.02f) ? YES : NO);
        if (!state.locked && ta > 0.02f) {
            setOpacityIfChanged(toolbarLayer, ta);
            const uint64_t sig = (glassEndpointBit << 51u) |
                                 (static_cast<uint64_t>(state.alwaysOnTop ? 1ULL : 0ULL) << 49u) |
                                 (static_cast<uint64_t>(!state.displayedSnapshot.segments.empty() ? 1ULL : 0ULL) << 48u) |
                                 (static_cast<uint64_t>(winWPts & 0xFFFF) << 32u) |
                                 (static_cast<uint64_t>(scaleBucket & 0x3FF) << 22u) |
                                 (static_cast<uint64_t>(uiLang) << 16u) |
                                 (static_cast<uint64_t>(hoveredControl) << 10u) |
                                 (static_cast<uint64_t>(state.displayedSnapshot.displayMode) << 7u) |
                                 (static_cast<uint64_t>(state.displayedSnapshot.source) << 4u) |
                                 (paused ? 1ULL : 0ULL) |
                                 (dark ? 2ULL : 0ULL) |
                                 (state.transparentMode ? 4ULL : 0ULL) |
                                 (chrome.compactSourceIcons ? 8ULL : 0ULL);
            if (sig != lastToolbarSig) {
                lastToolbarSig = sig;
                toolbarLayer.contentsScale = scale;
                [toolbarLayer setNeedsDisplay];
            }
        }

        // 5b) Graceful Inline Error Notice Banner
        const bool showErr = !chrome.errorBannerDip.empty() && errorBannerContent.visible;
        setHiddenIfChanged(errorBannerLayer, !showErr);
        if (showErr) {
            const auto& er = chrome.errorBannerDip;
            setFrameIfChanged(errorBannerLayer, CGRectMake(er.left, er.top, er.width(), er.height()));
            const uint64_t txtHash = static_cast<uint64_t>(std::hash<std::string>{}(errorBannerContent.text));
            const uint64_t sig = (txtHash ^ (static_cast<uint64_t>(std::lround(er.width())) << 17u) ^
                                  (static_cast<uint64_t>(std::lround(er.height())) << 29u) ^
                                  (static_cast<uint64_t>(scaleBucket & 0x3FF) << 40u) ^
                                  (transEndpointBit << 50u) ^
                                  (static_cast<uint64_t>(hoveredControl) << 5u) ^
                                  (state.locked ? 1ULL : 0ULL) ^
                                  (dark ? 2ULL : 0ULL) ^
                                  (errorBannerContent.showRetry ? 8ULL : 0ULL) ^
                                  (errorBannerContent.showSwitchModel ? 16ULL : 0ULL)) | 1ULL;
            if (sig != lastErrorBannerSig) {
                lastErrorBannerSig = sig;
                errorBannerLayer.contentsScale = scale;
                [errorBannerLayer setNeedsDisplay];
            }
        }

        // 6) Jump-to-Live pill
        const bool showJump = !chrome.jumpLivePillDip.empty() && !state.locked;
        setHiddenIfChanged(jumpLiveLayer, !showJump);
        if (showJump) {
            const auto& jr = chrome.jumpLivePillDip;
            setFrameIfChanged(jumpLiveLayer, CGRectMake(jr.left, jr.top, jr.width(), jr.height()));
            const uint64_t sig = (static_cast<uint64_t>(scaleBucket) << 18u) |
                                 (static_cast<uint64_t>(uiLang) << 10u) |
                                 (static_cast<uint64_t>(std::lround(jr.width())) << 2u) |
                                 ((hoveredControl == ui::CaptionControlHit::JumpLivePill) ? 2ULL : 0ULL) |
                                 (dark ? 1ULL : 0ULL);
            if (sig != lastJumpSig) {
                lastJumpSig = sig;
                jumpLiveLayer.contentsScale = scale;
                [jumpLiveLayer setNeedsDisplay];
            }
        }

        // 7) Bottom-right resize grip
        const bool showGrip = (!state.locked && ta > 0.02f);
        setHiddenIfChanged(resizeGripLayer, !showGrip);
        if (showGrip) {
            setFrameIfChanged(resizeGripLayer, CGRectMake(w - 14.0, h - 14.0, 14.0, 14.0));
            setOpacityIfChanged(resizeGripLayer, ta);
            const uint64_t sig = (glassEndpointBit << 18u) |
                                 (static_cast<uint64_t>(scaleBucket) << 8u) |
                                 (dark ? 1ULL : 0ULL);
            if (sig != lastGripSig) {
                lastGripSig = sig;
                resizeGripLayer.contentsScale = scale;
                [resizeGripLayer setNeedsDisplay];
            }
        }

        [CATransaction commit];
    }

    void syncMeterLayers() {
        if (!contentView || !contentView.layer) return;
        const float bm = std::clamp(state.backdropMix, 0.0f, 1.0f);
        const float transMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
        const float paneGlass = state.locked ? 0.0f : std::clamp(state.glassMix, 0.0f, 1.0f);
        const float gm = (paneGlass * transMix >= 0.45f) ? 1.0f : 0.0f;
        const uint64_t gmBucket = (gm >= 0.5f) ? 1ULL : 0ULL;
        const auto pal = ui::getThemePalette(dark);
        const bool paused = state.displayedSnapshot.paused;
        const float clamped = paused ? 0.0f : std::clamp(state.liveMeterSmoothed, 0.0f, 1.0f);
        const bool lit = !paused && (clamped > 0.03f);
        static constexpr float kBaseH[3] = { 3.4f, 6.2f, 4.4f };
        static constexpr float kGainMul[3] = { 7.8f, 9.6f, 6.8f };
        float qH[3];
        for (int i = 0; i < 3; ++i) {
            const float rawH = paused ? 2.4f : std::min(11.0f, kBaseH[i] + clamped * kGainMul[i]);
            qH[i] = std::round(rawH); // 1pt quantization prevents subpixel WindowServer churn
        }

        const bool showToolbar = visible && !minimized && !state.locked && (state.toolbarReveal > 0.02f);
        const bool showUnhovered = visible && !minimized && !paused &&
                                   (bm > 0.02f) && (state.toolbarReveal < 0.74f);
        const float tbLeftX = chrome.meterSlotDip.left + 2.0f;
        const float tbMidY = (chrome.pauseBtnDip.top + chrome.pauseBtnDip.bottom) * 0.5f;

        const uint64_t meterSig =
            (showToolbar ? 1ULL : 0ULL) |
            (showUnhovered ? 2ULL : 0ULL) |
            (paused ? 4ULL : 0ULL) |
            (lit ? 8ULL : 0ULL) |
            (dark ? 16ULL : 0ULL) |
            ((gmBucket & 0x1FULL) << 44u) |
            (static_cast<uint64_t>(static_cast<int>(qH[0]) & 0x1F) << 8u) |
            (static_cast<uint64_t>(static_cast<int>(qH[1]) & 0x1F) << 13u) |
            (static_cast<uint64_t>(static_cast<int>(qH[2]) & 0x1F) << 18u) |
            (static_cast<uint64_t>(static_cast<int>(std::lround(tbLeftX)) & 0x3FF) << 24u) |
            (static_cast<uint64_t>(static_cast<int>(std::lround(tbMidY)) & 0xFF) << 34u) |
            (1ULL << 63u);
        if (meterSig == lastMeterSig) return;
        lastMeterSig = meterSig;

        auto updateTrio = [&](CALayer* __strong (&layers)[3], bool showTrio, float leftX, float midY,
                              const ui::RgbaColor& col, float alphaMul) {
            const float a = showTrio ? std::clamp(col.a * alphaMul, 0.0f, 1.0f) : 0.0f;
            if (a <= 0.01f) {
                for (int i = 0; i < 3; ++i) {
                    if (layers[i] && !layers[i].hidden) layers[i].hidden = YES;
                }
                return;
            }
            CGColorRef cg = CGColorCreateSRGB(col.r, col.g, col.b, a);
            for (int i = 0; i < 3; ++i) {
                CALayer* lyr = layers[i];
                if (!lyr) continue;
                const CGFloat bx = static_cast<CGFloat>(leftX) + static_cast<CGFloat>(i) * 4.2;
                const CGFloat topDip = static_cast<CGFloat>(midY) - static_cast<CGFloat>(qH[i]) * 0.5;
                if (lyr.hidden) lyr.hidden = NO;
                const CGRect f = CGRectMake(bx, topDip, 2.3, static_cast<CGFloat>(qH[i]));
                if (!CGRectEqualToRect(lyr.frame, f)) lyr.frame = f;
                lyr.backgroundColor = cg;
            }
            if (cg) CGColorRelease(cg);
        };

        const ui::RgbaColor cMeterAct = lerpRgba(pal.accentText, { 0.49f, 0.84f, 1.0f, 1.0f }, gm);
        const ui::RgbaColor cMeterDim = lerpRgba(pal.textMuted.withAlpha(0.42f), { 1.0f, 1.0f, 1.0f, 0.36f }, gm);

        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        updateTrio(toolbarMeterLayers, showToolbar, tbLeftX, tbMidY,
                   lit ? cMeterAct : cMeterDim, 1.0f);
        updateTrio(unhoveredMeterLayers, showUnhovered, 26.0f, 15.5f,
                   lit ? pal.accentText : pal.textMuted, 0.78f);
        [CATransaction commit];
    }

    void syncBodyLayers() {
        if (!bodyClipLayer || !feedLayer) return;
        const auto& vp = chrome.feedViewportDip;
        const CGRect clipCg = bodyClipCgRect();
        const float effScrollY = state.effectiveScrollY(static_cast<float>(currentBackingScale()));
        const CGFloat scale = currentBackingScale();
        const int scaleBucket = static_cast<int>(std::lround(scale * 100.0));
        const float bm = std::clamp(state.backdropMix, 0.0f, 1.0f);
        const float transMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
        const int transEndpointBit = (transMix >= 0.45f) ? 1 : 0;
        const auto cardPal = ui::getThemePalette(dark);

        [CATransaction begin];
        [CATransaction setDisableActions:YES];

        if (!CGRectEqualToRect(bodyClipLayer.frame, clipCg)) bodyClipLayer.frame = clipCg;
        const CGRect feedBounds = CGRectMake(0.0, 0.0, clipCg.size.width, clipCg.size.height);
        if (!CGRectEqualToRect(feedLayer.frame, feedBounds)) feedLayer.frame = feedBounds;
        if (std::isnan(lastFeedScrollY) || std::fabs(lastFeedScrollY - effScrollY) > 0.01f) {
            feedLayer.sublayerTransform = CATransform3DMakeTranslation(0.0, -effScrollY, 0.0);
            lastFeedScrollY = effScrollY;
        }

        if (visualBlocks.empty()) {
            for (auto& kv : lineLayers) {
                if (kv.second && !kv.second.hidden) kv.second.hidden = YES;
            }
            if (!origCaretLayer.hidden) origCaretLayer.hidden = YES;
            if (!origCaretHaloLayer.hidden) origCaretHaloLayer.hidden = YES;
            origCaretCache.visible = origCaretCache.haloVisible = false;
            if (!transCaretLayer.hidden) transCaretLayer.hidden = YES;
            if (!transCaretHaloLayer.hidden) transCaretHaloLayer.hidden = YES;
            transCaretCache.visible = transCaretCache.haloVisible = false;

            const std::string& stTxt = errorBannerContent.visible ? std::string{} : state.displayedSnapshot.statusText;
            if (!stTxt.empty()) {
                if (stTxt != lastStatusText || state.displayedSnapshot.isErrorStatus != lastStatusError) {
                    lastStatusText = stTxt;
                    lastStatusError = state.displayedSnapshot.isErrorStatus;
                    statusTextLayer.string = macui::nsFromUtf8(stTxt);
                    statusTextLayer.font = (__bridge CFTypeRef)macui::uiFont(13.5, NSFontWeightRegular);
                    statusTextLayer.fontSize = 13.5;
                }
                const int statusStyleKey = (state.displayedSnapshot.isErrorStatus ? 1 : 0) |
                                           (dark ? 2 : 0) |
                                           (transEndpointBit << 3) |
                                           (scaleBucket << 10);
                if (statusStyleKey != lastStatusStyleKey) {
                    lastStatusStyleKey = statusStyleKey;
                    const ui::RgbaColor cardSt = state.displayedSnapshot.isErrorStatus
                        ? cardPal.warning
                        : cardPal.textSecondary.withAlpha(0.86f);
                    const ui::RgbaColor transSt = state.displayedSnapshot.isErrorStatus
                        ? ui::RgbaColor{ 1.0f, 0.86f, 0.38f, 1.0f }
                        : ui::RgbaColor{ transStyle.textColor.r, transStyle.textColor.g, transStyle.textColor.b, 1.0f };
                    CGColorRef fg = createCgColor(transEndpointBit ? transSt : cardSt, 1.0f);
                    statusTextLayer.foregroundColor = fg;
                    if (fg) CGColorRelease(fg);
                    statusTextLayer.contentsScale = scale;
                }
                const CGFloat stH = 20.0;
                const CGRect stFrame = CGRectMake(vp.left - clipCg.origin.x,
                                                  std::max<CGFloat>(0.0, clipCg.size.height - stH - 4.0),
                                                  std::max<CGFloat>(40.0, vp.width()), stH);
                if (!CGRectEqualToRect(statusTextLayer.frame, stFrame)) statusTextLayer.frame = stFrame;
                if (statusTextLayer.hidden) statusTextLayer.hidden = NO;
            } else if (!statusTextLayer.hidden) {
                statusTextLayer.hidden = YES;
            }
            [CATransaction commit];
            return;
        }

        if (!statusTextLayer.hidden) statusTextLayer.hidden = YES;
        const uint64_t syncGen = ++lineLayerSyncGen;
        const ui::RgbaColor amberPulseCol{ 0.99f, 0.75f, 0.22f, 1.0f };
        const ui::RgbaColor srcBaseCol = lerpRgba(
            dark ? ui::RgbaColor{ 0.22f, 0.74f, 0.97f, 1.0f } : ui::RgbaColor{ 0.01f, 0.52f, 0.78f, 1.0f },
            ui::RgbaColor{ 0.28f, 0.82f, 1.0f, 1.0f }, transMix);
        const ui::RgbaColor trBaseCol = lerpRgba(
            dark ? ui::RgbaColor{ 0.20f, 0.83f, 0.60f, 1.0f } : ui::RgbaColor{ 0.02f, 0.59f, 0.41f, 1.0f },
            ui::RgbaColor{ 0.24f, 0.90f, 0.66f, 1.0f }, transMix);

        bool matchedOrigCaret = false;
        bool matchedTransCaret = false;

        auto placeCaretFromState = [&](CALayer* pill, CALayer* halo, CaretLayerCache& cache,
                                       const ui::CaptionTextAnimator::FocusCursorState& cur,
                                       bool hasAnchor, const ui::RgbaColor& baseCol) {
            if (!pill || !halo || !hasAnchor || cur.alpha <= 0.02f || !cur.hasVisualPos) return false;
            const float ca = std::clamp(cur.alpha, 0.0f, 1.0f);
            const float pulse = std::clamp(cur.correctPulse, 0.0f, 1.0f);
            const ui::RgbaColor col = lerpRgba(baseCol, amberPulseCol, pulse * 0.85f);
            const float minX = static_cast<float>(vp.left - clipCg.origin.x);
            const float maxX = static_cast<float>(vp.right - clipCg.origin.x) - 3.6f;
            const float cx = std::clamp(cur.visualX - static_cast<float>(clipCg.origin.x), minX, maxX);
            const float ch = std::max(13.0f, cur.visualH);
            const float cyTop = cur.visualFeedY;
            const CGRect nextPillFrame = CGRectMake(cx, cyTop, 2.4, ch);
            const CGRect nextHaloFrame = CGRectMake(cx - 1.1, cyTop - 1.0, 4.6, ch + 2.0);
            const uint32_t colKey =
                (static_cast<uint32_t>(std::lround(std::clamp(col.r, 0.0f, 1.0f) * 255.0f)) << 16u) |
                (static_cast<uint32_t>(std::lround(std::clamp(col.g, 0.0f, 1.0f) * 255.0f)) << 8u) |
                static_cast<uint32_t>(std::lround(std::clamp(col.b, 0.0f, 1.0f) * 255.0f)) |
                (1u << 24u);

            const float haloOp = ca * transMix;
            if (haloOp > 0.02f) {
                if (!CGRectEqualToRect(cache.haloFrame, nextHaloFrame)) {
                    halo.frame = nextHaloFrame;
                    cache.haloFrame = nextHaloFrame;
                }
                if (std::fabs(halo.opacity - haloOp) > 0.003f || !cache.haloVisible) {
                    halo.opacity = haloOp;
                }
                if (!cache.haloVisible) {
                    halo.hidden = NO;
                    cache.haloVisible = true;
                }
            } else if (cache.haloVisible) {
                halo.hidden = YES;
                cache.haloVisible = false;
            }
            if (!CGRectEqualToRect(cache.pillFrame, nextPillFrame)) {
                pill.frame = nextPillFrame;
                cache.pillFrame = nextPillFrame;
            }
            if (cache.colorKey != colKey) {
                setLayerBg(pill, col, 0.96f);
                cache.colorKey = colKey;
            }
            if (std::fabs(cache.opacity - ca) > 0.003f || !cache.visible) {
                pill.opacity = ca;
                cache.opacity = ca;
            }
            if (!cache.visible) {
                pill.hidden = NO;
                cache.visible = true;
            }
            return true;
        };

        // Constant padding keeps layer bounds invariant across Card <-> Transparent transitions
        // so CoreAnimation backing stores never resize or reallocate during cross-fades.
        constexpr float kLinePadX = 7.0f;
        constexpr float kLinePadY = 3.0f;
        constexpr float kLineRightPad = 14.0f;
        const bool needCard = (bm > 0.01f);
        const bool needTrans = (transMix > 0.01f);
        const float stripAlpha = (needTrans && transStyle.lineStripAlpha > 0.01f)
            ? (transStyle.lineStripAlpha * transMix)
            : 0.0f;
        const ui::RgbaColor cardPri = dark ? ui::RgbaColor{ 0.98f, 0.99f, 1.0f, 1.0f } : cardPal.textPrimary;
        const ui::RgbaColor cardSec = dark ? ui::RgbaColor{ 0.84f, 0.88f, 0.94f, 0.92f }
                                           : cardPal.textSecondary.withAlpha(cardPal.textSecondary.a * 0.92f);
        const ui::RgbaColor transFg{ transStyle.textColor.r, transStyle.textColor.g, transStyle.textColor.b, 1.0f };
        const uint64_t transStyleSig = packTransLineStyleSignature(transStyle, scaleBucket);

        for (const auto& blk : visualBlocks) {
            const auto& srcCurSnap = state.textAnim.sourceCursor();
            const auto& trCurSnap = state.textAnim.translationCursor();
            const float focus = state.textAnim.segmentFocusFactor(
                blk.segmentId, blk.isTail, chrome.tallFeedMode);
            const float cardSlotAlpha = 0.72f + 0.28f * focus;
            const float lineAlpha = cardSlotAlpha + (1.0f - cardSlotAlpha) * transMix;

            auto syncLineLayer = [&](int lineIdx, float primaryToneMix, bool updateCursorSlot, bool isTransCursorSlot) {
                if (lineIdx < 0) return;
                const auto& rl = renderedLines[static_cast<size_t>(lineIdx)];
                if (!rl.cached || rl.cached->lines.empty()) return;
                const auto& c = *rl.cached;

                float winX = rl.rectDip.left;
                float winY = vp.top + rl.feedTopDip - effScrollY;
                const auto* tr = state.textAnim.findTransferForTarget(rl.segmentId, rl.isTranslation);
                const bool hasGlide = (tr != nullptr) &&
                    tr->resolveGlideOrigin(rl.rectDip.left, winY, vp.right, effScrollY, vp.top, winX, winY);
                const float lh = rl.rectDip.height();
                if (winY + lh <= vp.top - 4.0f || winY >= vp.bottom + 8.0f) return;

                const uint64_t cacheKey = (rl.segmentId << 1u) | (rl.isTranslation ? 1u : 0u);
                HoverDictCaptionLineLayer* lyr = nil;
                auto it = lineLayers.find(cacheKey);
                if (it != lineLayers.end()) {
                    lyr = it->second;
                } else {
                    lyr = [HoverDictCaptionLineLayer layer];
                    lyr.zPosition = 0.0;
                    lyr->_lastStripAlpha = -1.0f;
                    [feedLayer addSublayer:lyr];
                    lineLayers[cacheKey] = lyr;
                }
                lyr->_usedGen = syncGen;

                const float localX = winX - static_cast<float>(clipCg.origin.x);
                const float feedY = (winY - vp.top) + effScrollY;
                const CGFloat layerW = std::min<CGFloat>(
                    clipCg.size.width,
                    std::ceil(static_cast<CGFloat>(c.contentWidthDip)) + kLinePadX + kLineRightPad);
                const CGFloat layerH = std::ceil(static_cast<CGFloat>(c.heightDip)) + kLinePadY * 2.0;
                const CGRect targetFrame = CGRectMake(localX - kLinePadX, feedY - kLinePadY, layerW, layerH);
                // Quantize bitmap sublayer width to 128pt buckets so streaming lines reuse the same
                // Retina IOSurface backing store across incremental word appends (lyr.frame stays
                // tight to layerW so transparent strip backgrounds still hug text width exactly).
                constexpr CGFloat kBmpBucketW = 128.0;
                const CGFloat bmpW = std::min<CGFloat>(
                    clipCg.size.width,
                    std::max<CGFloat>(layerW, std::ceil(layerW / kBmpBucketW) * kBmpBucketW));
                const CGRect subBounds = CGRectMake(0.0, 0.0, bmpW, layerH);

                if (!CGRectEqualToRect(lyr.frame, targetFrame)) {
                    lyr.frame = targetFrame;
                }
                if (stripAlpha > 0.004f) {
                    if (std::fabs(lyr->_lastStripAlpha - stripAlpha) > 0.004f) {
                        setLayerBg(lyr, { 0.02f, 0.03f, 0.05f, stripAlpha });
                        lyr.cornerRadius = 5.0;
                        lyr->_lastStripAlpha = stripAlpha;
                    }
                } else if (lyr->_lastStripAlpha > 0.0f) {
                    lyr.backgroundColor = nullptr;
                    lyr.cornerRadius = 0.0;
                    lyr->_lastStripAlpha = 0.0f;
                }

                auto syncEndpointSublayer = [&](HoverDictCaptionLineBitmapLayer* __strong & sub,
                                                CGFloat zPos,
                                                bool transparentEndpoint,
                                                uint64_t endpointSig,
                                                const ui::RgbaColor& fillCol,
                                                float endpointOpacity) {
                    if (!sub) {
                        sub = [HoverDictCaptionLineBitmapLayer layer];
                        sub.contentsFormat = kCAContentsFormatRGBA8Uint;
                        sub.zPosition = zPos;
                        [lyr addSublayer:sub];
                    }
                    const bool sizeChanged = !CGSizeEqualToSize(sub.bounds.size, subBounds.size);
                    if (!CGRectEqualToRect(sub.frame, subBounds)) {
                        sub.frame = subBounds;
                    }
                    if (sub->_layout.get() != rl.cached.get() || sub->_styleSig != endpointSig || sizeChanged) {
                        sub->_layout = rl.cached;
                        sub->_styleSig = endpointSig;
                        sub->_fillCol = fillCol;
                        sub->_transparentStyle = transparentEndpoint;
                        sub->_drawOutline = transStyle.drawOutline;
                        sub->_drawShadow = transStyle.drawShadow;
                        sub->_drawCardShadow = (!transparentEndpoint && dark);
                        sub->_padX = kLinePadX;
                        sub->_padY = kLinePadY;
                        sub.contentsScale = scale;
                        [sub setNeedsDisplay];
                    }
                    if (std::fabs(sub.opacity - endpointOpacity) > 0.003f) {
                        sub.opacity = endpointOpacity;
                    }
                    if (sub.hidden) sub.hidden = NO;
                };

                if (needCard) {
                    const bool primaryTone = (primaryToneMix >= 0.5f);
                    const uint64_t cardSig = packCardLineStyleSignature(dark, primaryTone, scaleBucket);
                    // Porter-Duff SourceOver compensation: holding cardOp=1.0 across bm in [0.33, 1.0]
                    // while _transLayer fades above it keeps shared glyph interior alpha at 1.0 (zero dip).
                    const float cardOp = needTrans ? std::clamp(bm * 3.0f, 0.0f, 1.0f) : 1.0f;
                    syncEndpointSublayer(lyr->_cardLayer, 0.0, false, cardSig,
                                         primaryTone ? cardPri : cardSec, cardOp);
                } else if (lyr->_cardLayer) {
                    [lyr->_cardLayer removeFromSuperlayer];
                    lyr->_cardLayer = nil;
                }

                if (needTrans) {
                    const float transOp = needCard ? transMix : 1.0f;
                    syncEndpointSublayer(lyr->_transLayer, 1.0, true, transStyleSig,
                                         transFg, transOp);
                } else if (lyr->_transLayer) {
                    [lyr->_transLayer removeFromSuperlayer];
                    lyr->_transLayer = nil;
                }

                if (std::fabs(lyr.opacity - lineAlpha) > 0.002f) {
                    lyr.opacity = lineAlpha;
                }
                if (lyr.hidden) lyr.hidden = NO;

                if (updateCursorSlot && c.hasCaretAnchor) {
                    const float cx = std::clamp(winX + c.caretX + 2.2f, vp.left, vp.right - 3.6f);
                    const float ch = std::max(13.0f, c.caretLineH * 0.76f);
                    const float anchorFeedY = feedY + c.caretTop + std::max(1.0f, (c.caretLineH - ch) * 0.5f);
                    state.textAnim.setCursorTarget(isTransCursorSlot, cx, anchorFeedY, ch, false, hasGlide);
                    if (isTransCursorSlot) matchedTransCaret = true;
                    else matchedOrigCaret = true;
                }
            };

            const bool origIsPrimary = (blk.origLineIdx >= 0) &&
                renderedLines[static_cast<size_t>(blk.origLineIdx)].cached &&
                renderedLines[static_cast<size_t>(blk.origLineIdx)].cached->singlePrimary;
            const bool origMatchesSrc = (blk.origLineIdx >= 0 && blk.segmentId == srcCurSnap.segId);
            const bool transMatchesTr = (blk.transLineIdx >= 0 && blk.segmentId == trCurSnap.segId);
            const bool transFallbackSrc = (!transMatchesTr && blk.origLineIdx < 0 && blk.transLineIdx >= 0 &&
                                           blk.segmentId == srcCurSnap.segId && srcCurSnap.alpha > 0.02f);
            syncLineLayer(blk.origLineIdx, origIsPrimary ? focus : 0.0f, origMatchesSrc, false);
            syncLineLayer(blk.transLineIdx, focus, transMatchesTr || transFallbackSrc, transMatchesTr);
        }

        const auto& srcCurNow = state.textAnim.sourceCursor();
        const auto& trCurNow = state.textAnim.translationCursor();
        const bool placedOrigCaret = placeCaretFromState(
            origCaretLayer, origCaretHaloLayer, origCaretCache, srcCurNow, matchedOrigCaret, srcBaseCol);
        const bool placedTransCaret = placeCaretFromState(
            transCaretLayer, transCaretHaloLayer, transCaretCache, trCurNow, matchedTransCaret, trBaseCol);

        if (!placedOrigCaret) {
            if (!origCaretLayer.hidden) origCaretLayer.hidden = YES;
            if (!origCaretHaloLayer.hidden) origCaretHaloLayer.hidden = YES;
            origCaretCache.visible = origCaretCache.haloVisible = false;
        }
        if (!placedTransCaret) {
            if (!transCaretLayer.hidden) transCaretLayer.hidden = YES;
            if (!transCaretHaloLayer.hidden) transCaretHaloLayer.hidden = YES;
            transCaretCache.visible = transCaretCache.haloVisible = false;
        }

        // Remove off-screen or evicted line layers so GPU layer count stays bounded (~6-10 layers).
        for (auto it = lineLayers.begin(); it != lineLayers.end(); ) {
            if (!it->second || it->second->_usedGen != syncGen) {
                if (it->second) [it->second removeFromSuperlayer];
                it = lineLayers.erase(it);
            } else {
                ++it;
            }
        }

        [CATransaction commit];
    }

    void syncAllLayers() {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        syncPanelBackdropProperties();
        syncChromeLayers();
        syncMeterLayers();
        syncBodyLayers();
        [CATransaction commit];
    }

    CTParagraphStyleRef ensureCtParagraphStyle() {
        if (ctParagraphStyle) return ctParagraphStyle;
        CGFloat lineSpacing = 2.2;
        CTLineBreakMode breakMode = kCTLineBreakByWordWrapping;
        CTParagraphStyleSetting settings[2] = {
            { kCTParagraphStyleSpecifierLineSpacingAdjustment, sizeof(lineSpacing), &lineSpacing },
            { kCTParagraphStyleSpecifierLineBreakMode, sizeof(breakMode), &breakMode }
        };
        ctParagraphStyle = CTParagraphStyleCreate(settings, 2);
        return ctParagraphStyle;
    }

    void ensureLayoutsUpToDate() {
        if (!layoutDirty) return;
        layoutDirty = false;
        rebuildLayouts(isActivelyResizing(), false);
        if (visible && !minimized) syncAllLayers();
    }

    void rebuildLayouts(bool viewportOnly = false, bool snapScrollImmediate = false) {
        layoutDirty = false;
        if (!toolbarMeasureValid || measuredToolbarLang != uiLang) {
            labels = ui::buildCaptionToolbarLabels(uiLang, state.displayedSnapshot.paused, state.displayedSnapshot.source);
            measure = ui::estimateCaptionToolbarMeasure(labels);
            NSFont* tbFont = macui::uiFont(11.5, NSFontWeightMedium);
            auto measW = [&](const std::string& s, float minW) -> float {
                if (s.empty()) return minW;
                NSSize sz = [macui::nsFromUtf8(s) sizeWithAttributes:@{ NSFontAttributeName : tbFont }];
                return std::max(minW, static_cast<float>(std::ceil(sz.width)));
            };
            measure.pausedTextW    = measW(labels.pausedBadge, 32.0f);
            measure.sourceSystemW  = measW(labels.sourceSystem, 30.0f);
            measure.sourceMicW     = measW(labels.sourceMic, 22.0f);
            measure.modeOrigW      = measW(labels.modeOrig, 36.0f);
            measure.modeTransW     = measW(labels.modeTrans, 34.0f);
            measure.modeBilingualW = measW(labels.modeBilingual, 40.0f);
            measure.unlockTextW    = measW(labels.unlockTip, 36.0f);
            measure.jumpLiveTextW  = measW(labels.jumpLive, 36.0f);
            measure.errorRetryW       = measW(labels.errorRetry, 28.0f);
            measure.errorSwitchModelW = measW(labels.errorSwitchModel, 48.0f);
            measuredToolbarLang = uiLang;
            toolbarMeasureValid = true;
        }

        std::vector<ui::CaptionFeedBlockMetric> prevMetrics;
        prevMetrics.reserve(visualBlocks.size());
        for (const auto& blk : visualBlocks) {
            prevMetrics.push_back({ blk.segmentId, blk.feedTopDip, blk.heightDip });
        }
        const ui::CaptionScrollAnchor scrollAnchor = state.captureScrollAnchor(prevMetrics);

        errorBannerContent = ui::buildCaptionErrorBannerContent(uiLang, state.displayedSnapshot);
        const bool showJump = !state.pinnedToLive && state.scrollRangeDip() > 4.0f;
        chrome = ui::computeCaptionChromeLayout(
            static_cast<float>(winWPts), static_cast<float>(winHPts),
            fontSizePt, state.locked, showJump, measure,
            errorBannerContent.visible, errorBannerContent.showRetry, errorBannerContent.showSwitchModel,
            state.transparentMode);
        if (!errorBannerContent.visible &&
            (hoveredControl == ui::CaptionControlHit::ErrorRetry ||
             hoveredControl == ui::CaptionControlHit::ErrorSwitchModel ||
             hoveredControl == ui::CaptionControlHit::ErrorDismiss)) {
            hoveredControl = ui::CaptionControlHit::None;
        }

        renderedLines.clear();
        visualBlocks.clear();
        const auto& segs = state.displayedSnapshot.segments;
        if (segs.empty()) {
            state.reconcileFeedScroll({}, 0.0f, chrome.feedViewportDip.height(), scrollAnchor, true);
            syncAllLayers();
            return;
        }

        const CaptionDisplayMode mode = state.displayedSnapshot.displayMode;
        const float textMaxW = std::max(120.0f, chrome.feedViewportDip.width() - 4.0f);
        const float bodyH = std::max(32.0f, chrome.feedViewportDip.height());
        const int clampedFontPt = ui::clampCaptionFontSizePt(fontSizePt);
        const CGFloat transSz = static_cast<CGFloat>(clampedFontPt);
        const CGFloat origSz  = std::max<CGFloat>(12.0, std::round(transSz * 0.88 * 2.0) * 0.5);
        CTParagraphStyleRef ctPs = ensureCtParagraphStyle();
        NSFont* primaryFont = macui::uiFont(transSz, NSFontWeightSemibold);
        NSFont* secondaryFont = macui::uiFont(origSz, NSFontWeightRegular);
        const uint64_t curGen = ++layoutBuildGen;

        auto buildLine = [&](uint64_t segId,
                             const std::string& trimmedText,
                             size_t leadingTrimBytes,
                             bool isTrans,
                             bool singlePrimary) -> int {
            if (trimmedText.empty()) return -1;

            const uint64_t cacheKey = (segId << 1u) | (isTrans ? 1u : 0u);
            auto it = lineLayoutCache.find(cacheKey);
            if (it != lineLayoutCache.end() &&
                it->second &&
                !it->second->lines.empty() &&
                it->second->utf8 == trimmedText &&
                std::fabs(it->second->maxW - textMaxW) < 0.25f &&
                it->second->fontPt == clampedFontPt &&
                it->second->singlePrimary == singlePrimary) {
                it->second->usedGen = curGen;
                MacCaptionLineLayout item;
                item.segmentId = segId;
                item.isTranslation = isTrans;
                item.leadingTrimBytes = leadingTrimBytes;
                item.cached = it->second;
                item.rectDip = { chrome.bodyViewportDip.left, 0.0f, chrome.bodyViewportDip.left + textMaxW, it->second->heightDip };
                const int idx = static_cast<int>(renderedLines.size());
                renderedLines.push_back(std::move(item));
                return idx;
            }

            auto fresh = std::make_shared<MacCachedLineLayout>();
            fresh->utf8 = trimmedText;
            fresh->maxW = textMaxW;
            fresh->fontPt = clampedFontPt;
            fresh->singlePrimary = singlePrimary;
            fresh->usedGen = curGen;
            fresh->u16 = ui::utf8ToUtf16WithOffsets(fresh->utf8, &fresh->u16ToU8);
            if (fresh->u16.empty()) return -1;

            NSString* ns = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(fresh->u16.data())
                                                   length:fresh->u16.size()];
            if (!ns || ns.length == 0) return -1;

            const bool primary = (isTrans || singlePrimary);
            NSFont* font = primary ? primaryFont : secondaryFont;
            NSDictionary* attrs = @{
                (id)kCTFontAttributeName : font,
                (id)kCTParagraphStyleAttributeName : (__bridge id)ctPs,
                (id)kCTForegroundColorFromContextAttributeName : @YES
            };
            NSAttributedString* attrStr = [[NSAttributedString alloc] initWithString:ns attributes:attrs];
            CTFramesetterRef fs = CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attrStr);
            if (!fs) return -1;

            CFRange fitRange = CFRangeMake(0, 0);
            CGSize suggested = CTFramesetterSuggestFrameSizeWithConstraints(
                fs, CFRangeMake(0, 0), nullptr, CGSizeMake(textMaxW, 2000.0), &fitRange);
            const float frameH = std::max(14.0f, static_cast<float>(std::ceil(suggested.height + 1.0)));
            CGPathRef path = CGPathCreateWithRect(CGRectMake(0.0, 0.0, textMaxW, frameH), nullptr);
            CTFrameRef frame = CTFramesetterCreateFrame(fs, CFRangeMake(0, 0), path, nullptr);
            CGPathRelease(path);
            CFRelease(fs);
            if (!frame) return -1;

            CFArrayRef ctLines = CTFrameGetLines(frame);
            const CFIndex nLines = ctLines ? CFArrayGetCount(ctLines) : 0;
            if (nLines <= 0) {
                CFRelease(frame);
                return -1;
            }
            std::vector<CGPoint> origins(static_cast<size_t>(nLines));
            CTFrameGetLineOrigins(frame, CFRangeMake(0, 0), origins.data());

            fresh->lines.reserve(static_cast<size_t>(nLines));
            float maxLineW = 16.0f;
            for (CFIndex li = 0; li < nLines; ++li) {
                CTLineRef rawLine = static_cast<CTLineRef>(CFArrayGetValueAtIndex(ctLines, li));
                if (!rawLine) continue;
                MacCtLineMetric m;
                m.line = static_cast<CTLineRef>(CFRetain(rawLine));
                m.originX = origins[static_cast<size_t>(li)].x;
                m.originY = origins[static_cast<size_t>(li)].y;
                CGFloat leading = 0.0;
                const double typW = CTLineGetTypographicBounds(rawLine, &m.ascent, &m.descent, &leading);
                m.width = std::max<CGFloat>(0.0, typW - CTLineGetTrailingWhitespaceWidth(rawLine));
                m.topDip = std::max(0.0f, frameH - static_cast<float>(m.originY + m.ascent));
                m.bottomDip = std::min(frameH, frameH - static_cast<float>(m.originY - m.descent));
                m.strRange = CTLineGetStringRange(rawLine);
                maxLineW = std::max(maxLineW, static_cast<float>(std::ceil(m.originX + m.width)));
                fresh->lines.push_back(std::move(m));
            }
            CFRelease(frame);
            if (fresh->lines.empty()) return -1;

            fresh->heightDip = frameH;
            fresh->contentWidthDip = std::min(textMaxW, maxLineW);
            const auto& lastLn = fresh->lines.back();
            fresh->caretX = static_cast<float>(lastLn.originX + lastLn.width);
            fresh->caretTop = lastLn.topDip;
            fresh->caretLineH = std::max(14.0f, lastLn.bottomDip - lastLn.topDip);
            fresh->hasCaretAnchor = true;

            MacCaptionLineLayout item;
            item.segmentId = segId;
            item.isTranslation = isTrans;
            item.leadingTrimBytes = leadingTrimBytes;
            item.cached = fresh;
            item.rectDip = { chrome.bodyViewportDip.left, 0.0f, chrome.bodyViewportDip.left + textMaxW, fresh->heightDip };

            lineLayoutCache[cacheKey] = std::move(fresh);
            const int idx = static_cast<int>(renderedLines.size());
            renderedLines.push_back(std::move(item));
            return idx;
        };

        const size_t startIdx = (segs.size() > ui::kCaptionMaxFeedSegments)
            ? (segs.size() - ui::kCaptionMaxFeedSegments)
            : 0;

        auto makeBlockForSeg = [&](size_t i, MacCaptionVisualBlock& outBlk) -> bool {
            const CaptionSegment& seg = segs[i];
            const bool isTail = (i + 1 == segs.size());
            const std::string& effOrig = state.textAnim.displayedOriginal(seg);
            const std::string& effTrans = state.textAnim.displayedTranslation(seg);
            const auto resolved = ui::resolveCaptionSegmentDisplayLines(mode, seg, effOrig, effTrans);

            outBlk = MacCaptionVisualBlock{};
            outBlk.segmentId = seg.id;
            outBlk.isTail = isTail;
            float h = 0.0f;
            if (!resolved.originalText.empty()) {
                outBlk.origLineIdx = buildLine(seg.id, resolved.originalText,
                                               countLeadingAsciiTrimBytesMac(effOrig),
                                               false, resolved.origIsPrimary);
                if (outBlk.origLineIdx >= 0) {
                    h += renderedLines[static_cast<size_t>(outBlk.origLineIdx)].rectDip.height();
                }
            }
            if (!resolved.translationText.empty()) {
                if (outBlk.origLineIdx >= 0) h += ui::kCaptionSegmentLineGapDip;
                outBlk.transLineIdx = buildLine(seg.id, resolved.translationText,
                                                countLeadingAsciiTrimBytesMac(effTrans),
                                                true, true);
                if (outBlk.transLineIdx >= 0) {
                    h += renderedLines[static_cast<size_t>(outBlk.transLineIdx)].rectDip.height();
                }
            }
            if (outBlk.origLineIdx < 0 && outBlk.transLineIdx < 0) return false;
            outBlk.heightDip = h;
            return true;
        };

        float y = ui::kCaptionFeedTopPadDip;
        size_t loBuilt = startIdx;
        size_t hiBuilt = segs.size();
        if (viewportOnly && state.pinnedToLive && segs.size() > startIdx + 10) {
            std::vector<MacCaptionVisualBlock> revBlocks;
            float accumH = 0.0f;
            const float needH = bodyH + 72.0f;
            loBuilt = segs.size();
            for (size_t i = segs.size(); i > startIdx; --i) {
                loBuilt = i - 1;
                MacCaptionVisualBlock blk;
                if (!makeBlockForSeg(i - 1, blk)) continue;
                accumH += blk.heightDip + ui::kCaptionSegmentBlockGapDip;
                revBlocks.push_back(blk);
                if (accumH >= needH) break;
            }
            visualBlocks.reserve(revBlocks.size());
            for (auto it = revBlocks.rbegin(); it != revBlocks.rend(); ++it) {
                it->feedTopDip = y;
                it->topDip = y;
                visualBlocks.push_back(*it);
                y += it->heightDip + ui::kCaptionSegmentBlockGapDip;
            }
        } else {
            size_t lo = startIdx;
            size_t hi = segs.size();
            if (viewportOnly && !state.pinnedToLive && scrollAnchor.primarySegId != 0 && segs.size() > startIdx + 18) {
                for (size_t i = startIdx; i < segs.size(); ++i) {
                    if (segs[i].id == scrollAnchor.primarySegId) {
                        lo = (i > startIdx + 4) ? (i - 4) : startIdx;
                        hi = std::min(segs.size(), i + 14);
                        if (hi - lo < 18) lo = (hi > startIdx + 18) ? (hi - 18) : startIdx;
                        break;
                    }
                }
            }
            loBuilt = lo;
            hiBuilt = hi;
            for (size_t i = lo; i < hi; ++i) {
                MacCaptionVisualBlock blk;
                if (!makeBlockForSeg(i, blk)) continue;
                blk.feedTopDip = y;
                blk.topDip = y;
                visualBlocks.push_back(blk);
                y += blk.heightDip + ui::kCaptionSegmentBlockGapDip;
            }
        }

        float totalFeedH = (y > ui::kCaptionFeedTopPadDip) ? (y - 3.0f) : 0.0f;
        const size_t totalWindowSegs = segs.size() - startIdx;
        const size_t coveredSegs = (hiBuilt > loBuilt) ? (hiBuilt - loBuilt) : 0;
        if (viewportOnly && !visualBlocks.empty() && coveredSegs > 0 && coveredSegs < totalWindowSegs) {
            const float slicePitch = (y - ui::kCaptionFeedTopPadDip) / static_cast<float>(coveredSegs);
            const float prevAvgPitch = (state.totalFeedHeightDip > bodyH)
                ? (state.totalFeedHeightDip / static_cast<float>(totalWindowSegs))
                : slicePitch;
            const float estPitch = std::max(slicePitch, prevAvgPitch);
            const float leadOffset = static_cast<float>(loBuilt - startIdx) * estPitch;
            const float tailExtra = static_cast<float>(segs.size() - hiBuilt) * estPitch;
            if (leadOffset > 0.0f) {
                for (auto& blk : visualBlocks) {
                    blk.feedTopDip += leadOffset;
                    blk.topDip += leadOffset;
                }
            }
            totalFeedH = std::max(totalFeedH + leadOffset + tailExtra, state.totalFeedHeightDip);
        }
        if (!viewportOnly && lineLayoutCache.size() > renderedLines.size() + 32) {
            for (auto it = lineLayoutCache.begin(); it != lineLayoutCache.end(); ) {
                if (!it->second || it->second->usedGen != curGen) it = lineLayoutCache.erase(it);
                else ++it;
            }
        }

        std::vector<ui::CaptionFeedBlockMetric> newMetrics;
        newMetrics.reserve(visualBlocks.size());
        for (const auto& blk : visualBlocks) {
            newMetrics.push_back({ blk.segmentId, blk.feedTopDip, blk.heightDip });
        }
        state.reconcileFeedScroll(newMetrics, totalFeedH, bodyH, scrollAnchor, snapScrollImmediate);

        const float baseY = chrome.feedViewportDip.top - state.effectiveScrollY(static_cast<float>(currentBackingScale()));
        for (auto& blk : visualBlocks) {
            float feedCy = blk.feedTopDip;
            if (blk.origLineIdx >= 0) {
                auto& rl = renderedLines[static_cast<size_t>(blk.origLineIdx)];
                const float h = rl.rectDip.height();
                rl.feedTopDip = feedCy;
                rl.rectDip.top = baseY + feedCy;
                rl.rectDip.bottom = rl.rectDip.top + h;
                feedCy += h;
            }
            if (blk.transLineIdx >= 0) {
                if (blk.origLineIdx >= 0) feedCy += ui::kCaptionSegmentLineGapDip;
                auto& rl = renderedLines[static_cast<size_t>(blk.transLineIdx)];
                const float h = rl.rectDip.height();
                rl.feedTopDip = feedCy;
                rl.rectDip.top = baseY + feedCy;
                rl.rectDip.bottom = rl.rectDip.top + h;
            }
            blk.topDip = baseY + blk.feedTopDip;
        }

        const bool nowJump = !state.pinnedToLive && state.scrollRangeDip() > 4.0f;
        if (nowJump != showJump) {
            chrome = ui::computeCaptionChromeLayout(
                static_cast<float>(winWPts), static_cast<float>(winHPts),
                fontSizePt, state.locked, nowJump, measure,
                errorBannerContent.visible, errorBannerContent.showRetry, errorBannerContent.showSwitchModel,
                state.transparentMode);
        }
        syncCursorTargetsFromLayouts(snapScrollImmediate);
    }

    MacDragKind hitTestResizeDip(float xDip, float yDip) const {
        return ui::hitTestCaptionResizeGripDip(
            xDip, yDip, static_cast<float>(winWPts), static_cast<float>(winHPts), state.locked);
    }

    void handleControlClick(ui::CaptionControlHit ctrl) {
        auto syncImmediate = [&]() {
            rebuildLayouts(false, state.pinnedToLive);
            syncAllLayers();
        };
        switch (ctrl) {
            case ui::CaptionControlHit::MinimizeButton:
                if (panel && visible && !minimized) [panel miniaturize:nil];
                break;
            case ui::CaptionControlHit::CloseButton:
                if (cbs.onCloseRequested) cbs.onCloseRequested();
                break;
            case ui::CaptionControlHit::TransparentToggle: {
                state.toolbarHoldUntilMs = 0;
                const bool nextTrans = !state.transparentMode;
                const bool wasLocked = state.locked;
                if (!nextTrans && wasLocked) setLocked(false);
                state.setTransparent(nextTrans);
                syncTopmostPolicy();
                if (!wasLocked) {
                    const bool showJump = !state.pinnedToLive && state.scrollRangeDip() > 4.0f;
                    chrome = ui::computeCaptionChromeLayout(
                        static_cast<float>(winWPts), static_cast<float>(winHPts),
                        fontSizePt, state.locked, showJump, measure,
                        errorBannerContent.visible, errorBannerContent.showRetry,
                        errorBannerContent.showSwitchModel, state.transparentMode);
                }
                syncAllLayers();
                ensureAnimTimer(/*fullRate=*/true);
                syncMeterTimer();
                if (cbs.onToggleTransparent) cbs.onToggleTransparent(nextTrans);
                break;
            }
            case ui::CaptionControlHit::AlwaysOnTopToggle: {
                state.toolbarHoldUntilMs = 0;
                const bool nextTop = !state.alwaysOnTop;
                state.setAlwaysOnTop(nextTop);
                syncTopmostPolicy();
                syncAllLayers();
                if (cbs.onToggleAlwaysOnTop) cbs.onToggleAlwaysOnTop(nextTop);
                break;
            }
            case ui::CaptionControlHit::LockToggle:
                state.toolbarHoldUntilMs = 0;
                setLocked(!state.locked);
                break;
            case ui::CaptionControlHit::LivePauseToggle: {
                pausedByMinimize = false;
                const bool nextP = !state.displayedSnapshot.paused;
                state.displayedSnapshot.paused = nextP;
                state.liveSnapshot.paused = nextP;
                if (nextP) state.liveMeterSmoothed = 0.0f;
                else quietMeterTicks = 0;
                cancelCaretFadeTimer();
                syncMeterTimer();
                syncImmediate();
                const bool focusDim = !state.transparentMode && !chrome.tallFeedMode;
                if (state.textAnim.needsContinuousVSync(state.isSessionLiveUnpaused(), focusDim)) {
                    ensureAnimTimer();
                } else {
                    armCaretFadeTimerIfNeeded();
                }
                if (cbs.onTogglePause) cbs.onTogglePause(nextP);
                break;
            }
            case ui::CaptionControlHit::ClearTranscript: {
                state.displayedSnapshot.segments.clear();
                state.liveSnapshot.segments.clear();
                state.hasPendingFrozenSnapshot = false;
                state.textAnim.clear();
                state.pinnedToLive = true;
                state.scrollY = state.targetScrollY = state.minScrollY = state.maxScrollY = state.totalFeedHeightDip = 0.0f;
                if (state.displayedSnapshot.errorKind != CaptionErrorKind::Unconfigured) {
                    state.displayedSnapshot.errorMessage.clear();
                    state.displayedSnapshot.errorKind = CaptionErrorKind::None;
                    state.displayedSnapshot.isErrorStatus = false;
                    state.liveSnapshot.errorMessage.clear();
                    state.liveSnapshot.errorKind = CaptionErrorKind::None;
                    state.liveSnapshot.isErrorStatus = false;
                }
                lineLayoutCache.clear();
                cancelCaretFadeTimer();
                syncImmediate();
                if (cbs.onClearTranscript) cbs.onClearTranscript();
                break;
            }
            case ui::CaptionControlHit::ErrorRetry:
            case ui::CaptionControlHit::ErrorDismiss: {
                const bool isRetry = (ctrl == ui::CaptionControlHit::ErrorRetry);
                auto clearErr = [](CaptionViewSnapshot& s) {
                    s.errorMessage.clear(); s.errorKind = CaptionErrorKind::None; s.isErrorStatus = false;
                };
                clearErr(state.displayedSnapshot);
                clearErr(state.liveSnapshot);
                syncImmediate();
                if (isRetry && cbs.onRetryError) cbs.onRetryError();
                else if (!isRetry && cbs.onDismissError) cbs.onDismissError();
                break;
            }
            case ui::CaptionControlHit::ErrorSwitchModel:
                if (cbs.onOpenAiSettings) cbs.onOpenAiSettings();
                break;
            case ui::CaptionControlHit::SourceSystemToggle:
            case ui::CaptionControlHit::SourceMicToggle: {
                const bool toggleMic = (ctrl == ui::CaptionControlHit::SourceMicToggle);
                const auto nextSrc = ui::toggleCaptionAudioSource(state.displayedSnapshot.source, toggleMic);
                state.displayedSnapshot.source = nextSrc;
                state.liveSnapshot.source = nextSrc;
                syncImmediate();
                if (cbs.onChangeSource) cbs.onChangeSource(nextSrc);
                break;
            }
            case ui::CaptionControlHit::ModeOrig:
                state.displayedSnapshot.displayMode = CaptionDisplayMode::OriginalOnly;
                state.liveSnapshot.displayMode = CaptionDisplayMode::OriginalOnly;
                state.textAnim.syncFromSegments(state.displayedSnapshot.segments, /*snapImmediate=*/true, CaptionDisplayMode::OriginalOnly);
                syncImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::OriginalOnly);
                break;
            case ui::CaptionControlHit::ModeTrans:
                state.displayedSnapshot.displayMode = CaptionDisplayMode::TranslationOnly;
                state.liveSnapshot.displayMode = CaptionDisplayMode::TranslationOnly;
                state.textAnim.syncFromSegments(state.displayedSnapshot.segments, /*snapImmediate=*/true, CaptionDisplayMode::TranslationOnly);
                syncImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::TranslationOnly);
                break;
            case ui::CaptionControlHit::ModeBilingual:
                state.displayedSnapshot.displayMode = CaptionDisplayMode::Bilingual;
                state.liveSnapshot.displayMode = CaptionDisplayMode::Bilingual;
                state.textAnim.syncFromSegments(state.displayedSnapshot.segments, /*snapImmediate=*/true, CaptionDisplayMode::Bilingual);
                syncImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::Bilingual);
                break;
            case ui::CaptionControlHit::JumpLivePill:
                state.pinnedToLive = true;
                state.targetScrollY = state.maxScrollY;
                rebuildLayouts(false, false);
                syncAllLayers();
                ensureAnimTimer(/*fullRate=*/true);
                break;
            default:
                break;
        }
    }

    void stopLockMouseMonitors() {
        if (lockGlobalMouseMonitor) {
            [NSEvent removeMonitor:lockGlobalMouseMonitor];
            lockGlobalMouseMonitor = nil;
        }
        if (lockLocalMouseMonitor) {
            [NSEvent removeMonitor:lockLocalMouseMonitor];
            lockLocalMouseMonitor = nil;
        }
    }

    void updateLockHoverFromMouse(bool force = false) {
        if (!visible || minimized || !state.locked || !panel) return;
        const uint64_t nowMs = platform::monotonicMs();
        if (!force && lastLockHoverPollMs != 0 && nowMs < lastLockHoverPollMs + 30ULL) return;
        lastLockHoverPollMs = nowMs;
        PointI q = macui::appKitPointToQuartz([NSEvent mouseLocation]);
        float lx = static_cast<float>(q.x - winLeftPts);
        float ly = static_cast<float>(q.y - winTopPts);
        bool overZone = chrome.unlockRevealZoneDip.contains(lx, ly);
        bool overPill = chrome.unlockPillDip.contains(lx, ly);
        bool changed = false;
        if (overPill != state.unlockPillHovered) {
            state.unlockPillHovered = overPill;
            panel.ignoresMouseEvents = overPill ? NO : YES;
            hoveredControl = overPill ? ui::CaptionControlHit::LockToggle : ui::CaptionControlHit::None;
            changed = true;
        }
        if (overZone != state.unlockZoneHovered) {
            state.unlockZoneHovered = overZone;
            changed = true;
        }
        if (changed) {
            syncChromeLayers();
            ensureAnimTimer(/*fullRate=*/true);
        }
    }

    void setLocked(bool newLocked) {
        if (newLocked && !state.transparentMode) newLocked = false;
        if (state.locked == newLocked) return;
        state.locked = newLocked;
        state.unlockZoneHovered = false;
        state.unlockPillHovered = false;
        state.unlockReveal = 0.0f;
        hoveredControl = pressedControl = ui::CaptionControlHit::None;
        hoverResize = MacDragKind::None;
        if (panel) {
            panel.ignoresMouseEvents = state.locked ? YES : NO;
            panel.acceptsMouseMovedEvents = state.locked ? NO : YES;
        }
        syncTopmostPolicy();
        stopLockMouseMonitors();
        lastLockHoverPollMs = 0;
        if (state.locked && visible && !minimized) {
            Impl* raw = this;
            auto tok = aliveToken;
            // Event-driven mouse-move monitors avoid 90ms polling wakeups while the pointer is still.
            lockGlobalMouseMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskMouseMoved
                                                                            handler:^(NSEvent*) {
                if (tok->load(std::memory_order_acquire)) raw->updateLockHoverFromMouse();
            }];
            lockLocalMouseMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskMouseMoved
                                                                          handler:^NSEvent*(NSEvent* ev) {
                if (tok->load(std::memory_order_acquire)) raw->updateLockHoverFromMouse();
                return ev;
            }];
            updateLockHoverFromMouse(/*force=*/true);
        }
        rebuildLayouts(false, false);
        syncAllLayers();
        ensureAnimTimer(/*fullRate=*/true);
        syncMeterTimer();
    }

    void cancelCaretFadeTimer() {
        if (caretFadeTimer) {
            [caretFadeTimer invalidate];
            caretFadeTimer = nil;
        }
    }

    void armCaretFadeTimerIfNeeded() {
        if (!visible || minimized || caretFadeTimer || state.hoverFrozen) return;
        if (!state.textAnim.hasPendingCursorHold(state.isSessionLiveUnpaused())) return;
        Impl* raw = this;
        caretFadeTimer = [NSTimer timerWithTimeInterval:1.60 repeats:NO block:^(NSTimer*) {
            raw->caretFadeTimer = nil;
            if (!raw->visible || raw->minimized || raw->state.hoverFrozen) return;
            raw->state.textAnim.expireCursorHolds();
            const bool focusDim = !raw->state.transparentMode && !raw->chrome.tallFeedMode;
            if (raw->state.textAnim.needsContinuousVSync(raw->state.isSessionLiveUnpaused(), focusDim)) {
                raw->ensureAnimTimer();
            }
        }];
        caretFadeTimer.tolerance = 0.08;
        [[NSRunLoop mainRunLoop] addTimer:caretFadeTimer forMode:NSRunLoopCommonModes];
    }

    bool needsIdleMeterTimer() const {
        if (!visible || minimized || animPacer.isRunning()) return false;
        if (state.toolbarHoldUntilMs != 0) return true;
        if (state.displayedSnapshot.active && state.isMeterVisible() &&
            state.isSessionLiveUnpaused() && quietMeterTicks < 8u) {
            return true;
        }
        return false;
    }

    void wakeMeterFromAudio() {
        if (!visible || minimized) return;
        const bool wasQuiet = (quietMeterTicks >= 8u);
        quietMeterTicks = 0;
        if (wasQuiet) {
            if (!animPacer.isRunning() && state.displayedSnapshot.active &&
                state.isMeterVisible() && state.isSessionLiveUnpaused()) {
                const float rawMeter = cbs.queryLiveMeter ? cbs.queryLiveMeter() : 0.0f;
                if (state.stepIdleMeter(0.16f, rawMeter)) {
                    syncMeterLayers();
                }
            }
            syncMeterTimer();
        }
    }

    void syncMeterTimer() {
        const bool sleepingOnMeter = visible && !minimized && !animPacer.isRunning() &&
            state.displayedSnapshot.active && state.isMeterVisible() &&
            state.isSessionLiveUnpaused() && quietMeterTicks >= 8u;
        setMacCaptionMeterSleeping(sleepingOnMeter);
        if (!needsIdleMeterTimer()) {
            if (meterTimer) {
                [meterTimer invalidate];
                meterTimer = nil;
            }
            return;
        }
        if (meterTimer) return;
        Impl* raw = this;
        meterTimer = [NSTimer timerWithTimeInterval:0.16 repeats:YES block:^(NSTimer*) {
            if (!raw->visible || raw->minimized) {
                [raw->meterTimer invalidate];
                raw->meterTimer = nil;
                return;
            }
            const uint64_t nowMs = platform::monotonicMs();
            if (raw->state.toolbarHoldUntilMs != 0 && nowMs >= raw->state.toolbarHoldUntilMs) {
                raw->state.toolbarHoldUntilMs = 0;
                if (!raw->state.mouseInside) raw->ensureAnimTimer();
                raw->syncMeterTimer();
                return;
            }
            if (raw->animPacer.isRunning() || !raw->state.displayedSnapshot.active ||
                !raw->state.isMeterVisible() || !raw->state.isSessionLiveUnpaused()) {
                raw->syncMeterTimer();
                return;
            }
            const float rawMeter = raw->cbs.queryLiveMeter ? raw->cbs.queryLiveMeter() : 0.0f;
            const float prevRendered = raw->state.lastRenderedMeter;
            const bool wasLit = (prevRendered > 0.03f);
            if (raw->state.stepIdleMeter(0.16f, rawMeter)) {
                const float cur = raw->state.liveMeterSmoothed;
                const bool settledZero = (prevRendered > 0.006f && cur <= 0.006f);
                if (prevRendered < 0.0f || wasLit != (cur > 0.03f) || settledZero ||
                    std::fabs(cur - prevRendered) >= 0.08f) {
                    raw->syncMeterLayers();
                } else {
                    raw->state.lastRenderedMeter = prevRendered;
                }
            }
            if (rawMeter <= 0.012f && raw->state.liveMeterSmoothed <= 0.008f) {
                ++raw->quietMeterTicks;
                if (raw->quietMeterTicks >= 8u && raw->state.toolbarHoldUntilMs == 0) {
                    raw->syncMeterTimer();
                }
            } else {
                raw->quietMeterTicks = 0;
            }
        }];
        meterTimer.tolerance = 0.04;
        [[NSRunLoop mainRunLoop] addTimer:meterTimer forMode:NSRunLoopCommonModes];
    }

    void stopAnimTimer() {
        animPacer.stop();
    }

    void ensureAnimTimer(bool /*fullRate*/ = true) {
        if (!visible || minimized) return;
        cancelCaretFadeTimer();
        if (animPacer.isRunning()) return;
        lastAnimTick = std::chrono::steady_clock::now();
        Impl* raw = this;
        animPacer.start(panel, [raw]() { raw->tickAnimation(); });
        syncMeterTimer();
    }

    void tickAnimation() {
        if (!visible || minimized) {
            stopAnimTimer();
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - lastAnimTick).count(), 0.0005f, 0.10f);
        lastAnimTick = now;
        const uint64_t nowMs = platform::monotonicMs();

        bool keep = false;
        bool chromeMoving = false;
        bool chromeDirty = false;
        const float prevBackdropMix = state.backdropMix;
        if (state.stepChromeAndMeter(dt, nowMs, /*sampleMeter=*/false, 0.0f, chromeMoving, chromeDirty)) {
            keep = true;
        }
        const bool backdropMixDirty = std::fabs(state.backdropMix - prevBackdropMix) > 0.001f;

        bool meterDirty = false;
        if (!isActivelyResizing() && state.displayedSnapshot.active && state.isMeterVisible() &&
            (lastMeterSampleMs == 0 || nowMs >= lastMeterSampleMs + 160ULL)) {
            const float meterDt = (lastMeterSampleMs == 0)
                ? 0.16f
                : std::clamp(static_cast<float>(nowMs - lastMeterSampleMs) / 1000.0f, 0.04f, 0.25f);
            lastMeterSampleMs = nowMs;
            const float rawMeter = cbs.queryLiveMeter ? cbs.queryLiveMeter() : state.displayedSnapshot.meterLevel;
            meterDirty = state.stepIdleMeter(meterDt, rawMeter);
        }

        bool bodyDirty = backdropMixDirty;
        const bool liveUnpaused = state.isSessionLiveUnpaused();
        const bool focusDim = !state.transparentMode && !chrome.tallFeedMode;
        if (!state.hoverFrozen) {
            bool textVisualDirty = false;
            if (state.textAnim.tick(dt, liveUnpaused, &textVisualDirty, focusDim)) {
                layoutDirty = true;
                bodyDirty = true;
            } else if (textVisualDirty) {
                bodyDirty = true;
            }
        }

        const bool prevJumpEmpty = chrome.jumpLivePillDip.empty();
        const bool prevErrVis = errorBannerContent.visible;
        const std::string prevErrText = errorBannerContent.text;
        const bool prevHasSegs = !state.displayedSnapshot.segments.empty();
        if (layoutDirty) {
            rebuildLayouts(isActivelyResizing(), false);
            bodyDirty = true;
            if (prevJumpEmpty != chrome.jumpLivePillDip.empty() ||
                prevErrVis != errorBannerContent.visible ||
                prevErrText != errorBannerContent.text ||
                prevHasSegs != !state.displayedSnapshot.segments.empty()) {
                chromeDirty = true;
            }
        }

        if (!state.hoverFrozen) {
            if (state.stepScroll(dt)) {
                bodyDirty = true;
            }
            if (state.isScrollMoving() || state.textAnim.needsContinuousVSync(liveUnpaused, focusDim)) {
                keep = true;
            }
        }

        if (chromeDirty || meterDirty || bodyDirty) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            if (chromeDirty) {
                syncPanelBackdropProperties();
                syncChromeLayers();
            }
            if (chromeDirty || meterDirty) {
                syncMeterLayers();
            }
            if (bodyDirty) {
                syncBodyLayers();
            }
            [CATransaction commit];
        }

        if (!keep) {
            stopAnimTimer();
            armCaretFadeTimerIfNeeded();
            syncMeterTimer();
        } else {
            ensureAnimTimer();
        }
    }

    void handleBackingPropertiesChanged() {
        if (!visible || minimized) return;
        lastToolbarSig = lastUnhoveredSig = lastUnlockSig = lastJumpSig = lastGripSig = lastErrorBannerSig = 0;
        syncAllLayers();
    }

    void handleMinimizedStateChanged(bool nowMinimized) {
        if (!visible || minimized == nowMinimized) return;
        minimized = nowMinimized;

        if (nowMinimized) {
            activeDrag = hoverResize = MacDragKind::None;
            dragMoved = false;
            hoveredControl = pressedControl = ui::CaptionControlHit::None;
            state.mouseInside = false;
            state.toolbarHoldUntilMs = 0;
            state.toolbarReveal = 0.0f;
            state.unlockZoneHovered = state.unlockPillHovered = false;
            state.unlockReveal = 0.0f;

            stopAnimTimer();
            cancelCaretFadeTimer();
            setMacCaptionMeterSleeping(false);
            [meterTimer invalidate];
            meterTimer = nil;
            stopLockMouseMonitors();

            if (!state.displayedSnapshot.paused) {
                pausedByMinimize = true;
                state.displayedSnapshot.paused = state.liveSnapshot.paused = true;
                state.liveMeterSmoothed = 0.0f;
                if (cbs.onTogglePause) cbs.onTogglePause(true);
            } else {
                pausedByMinimize = false;
            }
            if (cbs.onVisibilityChanged) cbs.onVisibilityChanged();
            return;
        }

        quietMeterTicks = 0;
        if (pausedByMinimize) {
            pausedByMinimize = false;
            state.displayedSnapshot.paused = state.liveSnapshot.paused = false;
            if (cbs.onTogglePause) cbs.onTogglePause(false);
        }

        syncTopmostPolicy();
        applyPanelQuartzRect(true);
        if (state.locked) {
            bool prev = state.locked;
            state.locked = false;
            setLocked(prev);
        }
        rebuildLayouts(false, state.pinnedToLive);
        syncAllLayers();
        syncMeterTimer();
        ensureAnimTimer(/*fullRate=*/true);
        if (cbs.onVisibilityChanged) cbs.onVisibilityChanged();
    }

    void drawChromeLayer(HoverDictCaptionChromeLayer* layer, CGContextRef ctx) {
        const auto toCg = [](const RectF& r) { return CGRectMake(r.left, r.top, r.width(), r.height()); };
        const float bm = std::clamp(state.backdropMix, 0.0f, 1.0f);
        const float rawTransMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
        const float paneGlass = state.locked ? 0.0f : std::clamp(state.glassMix, 0.0f, 1.0f);
        const float transMix = (rawTransMix >= 0.45f) ? 1.0f : 0.0f;
        const float gm = (paneGlass * rawTransMix >= 0.45f) ? 1.0f : 0.0f;
        const auto pal = ui::getThemePalette(dark);
        const auto darkPal = ui::getThemePalette(true);
        const bool paused = state.displayedSnapshot.paused;
        NSFont* tbFont = macui::uiFont(11.5, NSFontWeightMedium);

        CGContextSaveGState(ctx);
        if (!layer.contentsAreFlipped) {
            CGContextTranslateCTM(ctx, 0.0, layer.bounds.size.height);
            CGContextScaleCTM(ctx, 1.0, -1.0);
        }

        NSGraphicsContext* prevNsCtx = [NSGraphicsContext currentContext];
        [NSGraphicsContext setCurrentContext:[NSGraphicsContext graphicsContextWithCGContext:ctx flipped:YES]];

        switch (layer.kind) {
            case MacChromeLayerKind::UnhoveredBadge: {
                const ui::RgbaColor liveCol = paused
                    ? pal.warning
                    : ui::RgbaColor{ 0.95f, 0.30f, 0.32f, 1.0f };
                if (paused) {
                    const float pw = 18.0f + measure.pausedTextW + 8.0f;
                    const RectF pr{ 12.0f, 7.0f, 12.0f + pw, 25.0f };
                    const ui::RgbaColor pBg = lerpRgba(
                        pal.warning.withAlpha(0.16f), { 0.07f, 0.09f, 0.13f, 0.88f }, transMix);
                    macui::fillRoundedRect(ctx, toCg(pr), 5.0, pBg, 1.0f);
                    macui::strokeRoundedRect(ctx, toCg(pr), 5.0, 0.95, pal.warning, 0.56f + 0.26f * transMix);
                    const ui::RgbaColor pFg = lerpRgba(
                        pal.warning, { 1.0f, 0.82f, 0.32f, 1.0f }, transMix);
                    macui::fillRoundedRect(ctx, CGRectMake(pr.left + 5.7, (pr.top + pr.bottom) * 0.5 - 2.8, 5.6, 5.6),
                                           2.8, pFg, 0.96f);
                    drawMacPillText(ctx, pr, labels.pausedBadge, tbFont, macui::toNsColor(pFg, 0.96f), 16.0);
                } else {
                    macui::fillRoundedRect(ctx, CGRectMake(12.8, 10.3, 10.4, 10.4), 5.2, liveCol, 0.22f);
                    macui::fillRoundedRect(ctx, CGRectMake(14.9, 12.4, 6.2, 6.2), 3.1, liveCol, 0.90f);
                }
                break;
            }
            case MacChromeLayerKind::UnlockPill: {
                const float darkMix = dark ? 1.0f : transMix;
                const ui::RgbaColor bgCol = lerpRgba(
                    (state.unlockPillHovered ? pal.controlHover : pal.controlBg).withAlpha(0.96f),
                    { 0.07f, 0.09f, 0.13f, state.unlockPillHovered ? 0.96f : 0.90f }, darkMix);
                const ui::RgbaColor bdCol = lerpRgba(
                    (state.unlockPillHovered ? pal.accentBorder : pal.surfaceBorder).withAlpha(0.96f),
                    state.unlockPillHovered ? ui::RgbaColor{ 0.38f, 0.68f, 1.0f, 0.96f }
                                            : ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.32f }, darkMix);
                const ui::RgbaColor fgCol = lerpRgba(pal.textPrimary, { 1.0f, 1.0f, 1.0f, 1.0f }, darkMix);
                const CGRect b = layer.bounds;
                const RectF localUr{ 0.0f, 0.0f, static_cast<float>(b.size.width), static_cast<float>(b.size.height) };
                macui::fillRoundedRect(ctx, b, 6.0, bgCol, 1.0f);
                macui::strokeRoundedRect(ctx, b, 6.0, 1.0, bdCol, 1.0f);
                drawMacLockPadlockIcon(ctx, 12.0f, localUr.height() * 0.5f, true, fgCol, 1.0f);
                drawMacPillText(ctx, { 21.0f, 0.0f, localUr.right - 6.0f, localUr.bottom },
                                labels.unlockTip, tbFont, macui::toNsColor(fgCol, 1.0f), 1.0);
                break;
            }
            case MacChromeLayerKind::Toolbar: {
                auto mixUi = [&](const ui::RgbaColor& cardC, float cardA, const ui::RgbaColor& glassC) {
                    return lerpRgba(cardC.withAlpha(cardA), glassC, gm);
                };
                const auto cPillBg = mixUi(pal.controlBg, 0.88f, { 1.0f, 1.0f, 1.0f, 0.09f });
                const auto cPillHov = mixUi(pal.controlHover, 0.98f, { 1.0f, 1.0f, 1.0f, 0.20f });
                const auto cPillBd = mixUi(pal.surfaceBorder, 0.92f, { 1.0f, 1.0f, 1.0f, 0.18f });
                const auto cPriFg = mixUi(pal.textPrimary, 1.0f, { 1.0f, 1.0f, 1.0f, 1.0f });
                const auto cSecFg = mixUi(pal.textSecondary, 0.86f, { 0.88f, 0.93f, 0.99f, 0.86f });
                const auto cAccBg = mixUi(pal.segActiveBg, 0.98f, { 0.22f, 0.74f, 0.97f, 0.30f });
                const auto cAccBd = mixUi(pal.segActiveBorder, 0.96f, { 0.49f, 0.84f, 1.0f, 0.72f });
                const auto cAccFg = mixUi(pal.accentText, 1.0f, { 0.55f, 0.88f, 1.0f, 1.0f });
                const auto cWarnBg = mixUi(pal.warning, 0.22f, darkPal.warning.withAlpha(0.28f));
                const auto cWarnBd = mixUi(pal.warning, 0.62f, darkPal.warning.withAlpha(0.78f));
                const auto cWarnFg = mixUi(pal.warning, 1.0f, { 1.0f, 0.84f, 0.34f, 1.0f });

                auto drawBtnShell = [&](const RectF& r, ui::CaptionControlHit id,
                                        bool accentActive = false, bool warnActive = false) {
                    const bool hov = (hoveredControl == id);
                    if (warnActive) {
                        macui::fillRoundedRect(ctx, toCg(r), 6.0, hov ? cPillHov : cWarnBg);
                        macui::strokeRoundedRect(ctx, toCg(r), 6.0, 0.9, cWarnBd);
                    } else if (accentActive) {
                        macui::fillRoundedRect(ctx, toCg(r), 6.0, cAccBg);
                        macui::strokeRoundedRect(ctx, toCg(r), 6.0, 0.9, cAccBd);
                    } else {
                        macui::fillRoundedRect(ctx, toCg(r), 6.0, hov ? cPillHov : cPillBg);
                        macui::strokeRoundedRect(ctx, toCg(r), 6.0, 0.8, cPillBd);
                    }
                };

                const float midY = (chrome.pauseBtnDip.top + chrome.pauseBtnDip.bottom) * 0.5f;
                drawBtnShell(chrome.pauseBtnDip, ui::CaptionControlHit::LivePauseToggle, false, paused);
                drawMacPausePlayIcon(ctx, (chrome.pauseBtnDip.left + chrome.pauseBtnDip.right) * 0.5f,
                                     midY, paused, paused ? cWarnFg : cPriFg);

                const bool hasContent = !state.displayedSnapshot.segments.empty();
                drawBtnShell(chrome.clearBtnDip, ui::CaptionControlHit::ClearTranscript);
                const auto clearFg = hasContent
                    ? ((hoveredControl == ui::CaptionControlHit::ClearTranscript) ? cPriFg : cSecFg)
                    : cSecFg.withAlpha(0.42f);
                drawMacClearTrashIcon(ctx, (chrome.clearBtnDip.left + chrome.clearBtnDip.right) * 0.5f,
                                      midY, clearFg);

                const bool sysOn = (state.displayedSnapshot.source == AudioCaptureSource::System ||
                                    state.displayedSnapshot.source == AudioCaptureSource::Both);
                const bool micOn = (state.displayedSnapshot.source == AudioCaptureSource::Microphone ||
                                    state.displayedSnapshot.source == AudioCaptureSource::Both);

                drawBtnShell(chrome.sourceSystemDip, ui::CaptionControlHit::SourceSystemToggle, sysOn);
                if (chrome.compactSourceIcons) {
                    drawMacSpeakerIcon(ctx, (chrome.sourceSystemDip.left + chrome.sourceSystemDip.right) * 0.5f,
                                       midY, sysOn ? cAccFg : cSecFg);
                } else {
                    drawMacSpeakerIcon(ctx, chrome.sourceSystemDip.left + 11.5f, midY, sysOn ? cAccFg : cSecFg);
                    drawMacPillText(ctx, chrome.sourceSystemDip, labels.sourceSystem, tbFont,
                                    macui::toNsColor(sysOn ? cPriFg : cSecFg), 20.0);
                }

                drawBtnShell(chrome.sourceMicDip, ui::CaptionControlHit::SourceMicToggle, micOn);
                if (chrome.compactSourceIcons) {
                    drawMacMicIcon(ctx, (chrome.sourceMicDip.left + chrome.sourceMicDip.right) * 0.5f,
                                   midY, micOn ? cAccFg : cSecFg);
                } else {
                    drawMacMicIcon(ctx, chrome.sourceMicDip.left + 11.0f, midY, micOn ? cAccFg : cSecFg);
                    drawMacPillText(ctx, chrome.sourceMicDip, labels.sourceMic, tbFont,
                                    macui::toNsColor(micOn ? cPriFg : cSecFg), 19.5);
                }

                macui::fillRoundedRect(ctx, toCg(chrome.modeTrackDip), 6.0, cPillBg);
                macui::strokeRoundedRect(ctx, toCg(chrome.modeTrackDip), 6.0, 0.8, cPillBd);
                auto drawMode = [&](const RectF& r, CaptionDisplayMode m,
                                    ui::CaptionControlHit id, const std::string& lbl) {
                    const bool act = (state.displayedSnapshot.displayMode == m);
                    const bool hov = (hoveredControl == id);
                    if (act || hov) {
                        macui::fillRoundedRect(ctx, toCg(r), 4.6, act ? cAccBg : cPillHov);
                        if (act) macui::strokeRoundedRect(ctx, toCg(r), 4.6, 0.8, cAccBd);
                    }
                    drawMacPillText(ctx, r, lbl, tbFont, macui::toNsColor(act ? cPriFg : cSecFg));
                };
                drawMode(chrome.modeOrigDip, CaptionDisplayMode::OriginalOnly, ui::CaptionControlHit::ModeOrig, labels.modeOrig);
                drawMode(chrome.modeTransDip, CaptionDisplayMode::TranslationOnly, ui::CaptionControlHit::ModeTrans, labels.modeTrans);
                drawMode(chrome.modeBilingualDip, CaptionDisplayMode::Bilingual, ui::CaptionControlHit::ModeBilingual, labels.modeBilingual);

                drawBtnShell(chrome.transparentBtnDip, ui::CaptionControlHit::TransparentToggle, state.transparentMode);
                drawMacTransparentToggleIcon(
                    ctx, (chrome.transparentBtnDip.left + chrome.transparentBtnDip.right) * 0.5f,
                    midY, state.transparentMode,
                    state.transparentMode ? cAccFg
                        : ((hoveredControl == ui::CaptionControlHit::TransparentToggle) ? cPriFg : cSecFg));

                if (!chrome.lockBtnDip.empty()) {
                    drawBtnShell(chrome.lockBtnDip, ui::CaptionControlHit::LockToggle);
                    drawMacLockPadlockIcon(
                        ctx, (chrome.lockBtnDip.left + chrome.lockBtnDip.right) * 0.5f, midY, false,
                        (hoveredControl == ui::CaptionControlHit::LockToggle) ? cPriFg : cSecFg);
                } else if (!chrome.alwaysOnTopBtnDip.empty()) {
                    drawBtnShell(chrome.alwaysOnTopBtnDip, ui::CaptionControlHit::AlwaysOnTopToggle, state.alwaysOnTop);
                    drawMacPinIcon(
                        ctx, (chrome.alwaysOnTopBtnDip.left + chrome.alwaysOnTopBtnDip.right) * 0.5f, midY,
                        state.alwaysOnTop,
                        state.alwaysOnTop
                            ? cAccFg
                            : ((hoveredControl == ui::CaptionControlHit::AlwaysOnTopToggle) ? cPriFg : cSecFg));
                }

                const bool minHov = (hoveredControl == ui::CaptionControlHit::MinimizeButton);
                if (minHov) {
                    macui::fillRoundedRect(ctx, toCg(chrome.minimizeBtnDip), 6.0, cPillHov);
                }
                drawMacMinimizeIcon(
                    ctx, (chrome.minimizeBtnDip.left + chrome.minimizeBtnDip.right) * 0.5f, midY,
                    minHov ? cPriFg : cSecFg);

                const bool closeHov = (hoveredControl == ui::CaptionControlHit::CloseButton);
                if (closeHov) {
                    macui::fillRoundedRect(ctx, toCg(chrome.closeBtnDip), 6.0, pal.dangerSoft, 1.0f);
                }
                drawMacCloseIcon(
                    ctx, (chrome.closeBtnDip.left + chrome.closeBtnDip.right) * 0.5f, midY,
                    closeHov ? pal.danger : cSecFg);
                break;
            }
            case MacChromeLayerKind::ErrorBanner: {
                const float tm = transMix;
                const auto eBg = lerpRgba(pal.warningSoft, { 0.07f, 0.09f, 0.13f, 0.90f }, tm);
                const auto eBd = lerpRgba(pal.warningBorder, darkPal.warning.withAlpha(0.72f), tm);
                const auto eDot = lerpRgba(pal.warning, { 1.0f, 0.84f, 0.34f, 1.0f }, tm);
                const auto eFg = lerpRgba(pal.textPrimary, { 0.99f, 0.96f, 0.90f, 0.98f }, tm);
                const auto eSec = lerpRgba(pal.textSecondary, { 0.88f, 0.92f, 0.98f, 0.86f }, tm);
                const auto eBtnBg = lerpRgba(pal.controlBg.withAlpha(0.92f), { 1.0f, 1.0f, 1.0f, 0.11f }, tm);
                const auto eBtnHov = lerpRgba(pal.controlHover, { 1.0f, 1.0f, 1.0f, 0.22f }, tm);
                const auto eBtnBd = lerpRgba(pal.surfaceBorder, { 1.0f, 1.0f, 1.0f, 0.24f }, tm);
                const auto eRetryHovBd = lerpRgba(pal.warningBorder, darkPal.warning.withAlpha(0.85f), tm);
                const auto eSwitchHovBd = lerpRgba(pal.accentBorder, { 0.49f, 0.84f, 1.0f, 0.78f }, tm);

                const auto& er = chrome.errorBannerDip;
                auto toLocal = [&](const RectF& r) -> RectF {
                    return { r.left - er.left, r.top - er.top, r.right - er.left, r.bottom - er.top };
                };
                const CGRect b = layer.bounds;
                macui::fillRoundedRect(ctx, b, 6.0, eBg, 1.0f);
                macui::strokeRoundedRect(ctx, b, 6.0, 0.95, eBd, 1.0f);

                const RectF localTr = toLocal(chrome.errorTextDip);
                const float textMidY = (localTr.top + localTr.bottom) * 0.5f;
                macui::fillRoundedRect(ctx, CGRectMake(7.7, textMidY - 2.8, 5.6, 5.6), 2.8, eDot, 1.0f);

                if (!errorBannerContent.text.empty() && localTr.width() > 8.0f) {
                    NSString* ns = macui::nsFromUtf8(errorBannerContent.text);
                    NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
                    ps.lineBreakMode = NSLineBreakByTruncatingTail;
                    NSDictionary* attrs = @{
                        NSFontAttributeName : tbFont,
                        NSForegroundColorAttributeName : macui::toNsColor(eFg, 1.0f),
                        NSParagraphStyleAttributeName : ps
                    };
                    const CGFloat lineH = std::ceil(tbFont.ascender - tbFont.descender + tbFont.leading);
                    const CGFloat drawY = localTr.top + (localTr.height() - lineH) * 0.5 - 0.5;
                    [ns drawInRect:CGRectMake(localTr.left, drawY, localTr.width(), lineH + 2.0) withAttributes:attrs];
                }

                auto drawErrPill = [&](const RectF& r, ui::CaptionControlHit id, const std::string& lbl,
                                       const ui::RgbaColor& hovBd) {
                    if (r.empty()) return;
                    const RectF lr = toLocal(r);
                    const bool hov = (hoveredControl == id);
                    macui::fillRoundedRect(ctx, toCg(lr), 4.5, hov ? eBtnHov : eBtnBg, 1.0f);
                    macui::strokeRoundedRect(ctx, toCg(lr), 4.5, 0.85, hov ? hovBd : eBtnBd, 1.0f);
                    drawMacPillText(ctx, lr, lbl, tbFont, macui::toNsColor(eFg, 1.0f));
                };
                drawErrPill(chrome.errorRetryBtnDip, ui::CaptionControlHit::ErrorRetry, labels.errorRetry, eRetryHovBd);
                drawErrPill(chrome.errorSwitchModelBtnDip, ui::CaptionControlHit::ErrorSwitchModel,
                            labels.errorSwitchModel, eSwitchHovBd);

                if (!chrome.errorDismissBtnDip.empty()) {
                    const RectF dr = toLocal(chrome.errorDismissBtnDip);
                    const bool dhov = (hoveredControl == ui::CaptionControlHit::ErrorDismiss);
                    if (dhov) macui::fillRoundedRect(ctx, toCg(dr), 4.5, eBtnHov, 1.0f);
                    const auto xc = dhov ? eFg : eSec;
                    const float cx = (dr.left + dr.right) * 0.5f, cy = (dr.top + dr.bottom) * 0.5f;
                    CGContextSaveGState(ctx);
                    CGContextSetRGBStrokeColor(ctx, xc.r, xc.g, xc.b, xc.a);
                    CGContextSetLineWidth(ctx, 1.2);
                    CGContextSetLineCap(ctx, kCGLineCapRound);
                    CGContextBeginPath(ctx);
                    CGContextMoveToPoint(ctx, cx - 2.9, cy - 2.9); CGContextAddLineToPoint(ctx, cx + 2.9, cy + 2.9);
                    CGContextMoveToPoint(ctx, cx + 2.9, cy - 2.9); CGContextAddLineToPoint(ctx, cx - 2.9, cy + 2.9);
                    CGContextStrokePath(ctx);
                    CGContextRestoreGState(ctx);
                }
                break;
            }
            case MacChromeLayerKind::JumpLive: {
                const CGRect b = layer.bounds;
                const RectF localJr{ 0.0f, 0.0f, static_cast<float>(b.size.width), static_cast<float>(b.size.height) };
                const bool hov = (hoveredControl == ui::CaptionControlHit::JumpLivePill);
                macui::fillRoundedRect(ctx, b, 11.0, hov ? pal.accentHover : pal.accent, 0.96f);
                macui::strokeRoundedRect(ctx, b, 11.0, 0.9, pal.accentBorder, 1.0f);
                drawMacPillText(ctx, localJr, labels.jumpLive, tbFont, macui::toNsColor(pal.onAccent, 1.0f));
                break;
            }
            case MacChromeLayerKind::ResizeGrip: {
                const CGFloat wDip = layer.bounds.size.width;
                const CGFloat hDip = layer.bounds.size.height;
                CGContextSaveGState(ctx);
                CGContextSetLineCap(ctx, kCGLineCapRound);
                if (gm > 0.02f) {
                    CGContextSetRGBStrokeColor(ctx, 0.0, 0.0, 0.0, 0.34 * gm);
                    CGContextSetLineWidth(ctx, 1.8);
                    CGContextBeginPath(ctx);
                    CGContextMoveToPoint(ctx, wDip - 11.0, hDip - 3.5); CGContextAddLineToPoint(ctx, wDip - 3.5, hDip - 11.0);
                    CGContextMoveToPoint(ctx, wDip - 7.5, hDip - 3.5);  CGContextAddLineToPoint(ctx, wDip - 3.5, hDip - 7.5);
                    CGContextStrokePath(ctx);
                }
                const auto gripCol = lerpRgba(pal.textMuted.withAlpha(0.38f), { 1.0f, 1.0f, 1.0f, 0.65f }, gm);
                CGContextSetRGBStrokeColor(ctx, gripCol.r, gripCol.g, gripCol.b, gripCol.a);
                CGContextSetLineWidth(ctx, 1.0);
                CGContextBeginPath(ctx);
                CGContextMoveToPoint(ctx, wDip - 11.0, hDip - 4.5); CGContextAddLineToPoint(ctx, wDip - 4.5, hDip - 11.0);
                CGContextMoveToPoint(ctx, wDip - 7.5, hDip - 4.5);  CGContextAddLineToPoint(ctx, wDip - 4.5, hDip - 7.5);
                CGContextStrokePath(ctx);
                CGContextRestoreGState(ctx);
                break;
            }
        }

        [NSGraphicsContext setCurrentContext:prevNsCtx];
        CGContextRestoreGState(ctx);
    }
};

} // namespace hoverdict

@implementation HoverDictCaptionLineBitmapLayer
- (void)drawInContext:(CGContextRef)ctx {
    if (!ctx || !_layout || _layout->lines.empty()) return;
    const auto& c = *_layout;
    CGContextSaveGState(ctx);
    // CoreText draws in Y-up space; when contentsAreFlipped is YES (root layer flipped Y-down),
    // flip locally into the line's Y-up CoreText frame.
    if (self.contentsAreFlipped) {
        CGContextTranslateCTM(ctx, _padX, _padY + c.heightDip);
        CGContextScaleCTM(ctx, 1.0, -1.0);
    } else {
        CGContextTranslateCTM(ctx, _padX, _padY);
    }
    CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
    CGContextSetShouldSmoothFonts(ctx, false);

    auto drawLinesAt = [&](CGFloat dx, CGFloat dyUp) {
        for (const auto& lm : c.lines) {
            CGContextSetTextPosition(ctx, lm.originX + dx, lm.originY + dyUp);
            CTLineDraw(lm.line, ctx);
        }
    };

    if (_transparentStyle) {
        if (_drawShadow) {
            CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, _drawOutline ? 0.56 : 0.80);
            drawLinesAt(0.0, -1.65);
            if (!_drawOutline) {
                CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, 0.36);
                drawLinesAt(0.0, -2.55);
            }
        }
        if (_drawOutline) {
            CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, 0.90);
            constexpr CGFloat r = 0.92;
            drawLinesAt(-r, -r);
            drawLinesAt( r, -r);
            drawLinesAt(-r,  r);
            drawLinesAt( r,  r);
        }
    } else if (_drawCardShadow) {
        CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, 0.52);
        drawLinesAt(0.8, -1.0);
    }
    CGContextSetRGBFillColor(ctx, _fillCol.r, _fillCol.g, _fillCol.b, std::clamp<CGFloat>(_fillCol.a, 0.0, 1.0));
    drawLinesAt(0.0, 0.0);
    CGContextRestoreGState(ctx);
}
@end

@implementation HoverDictCaptionLineLayer
@end

@implementation HoverDictCaptionChromeLayer
- (void)drawInContext:(CGContextRef)ctx {
    if (!_owner || !ctx) return;
    _owner->drawChromeLayer(self, ctx);
}
@end

@implementation HoverDictCaptionPanelWindow
- (BOOL)canBecomeKeyWindow {
    return !self.ignoresMouseEvents && (!_captionOwner || !_captionOwner->shouldKeepTopmost());
}
- (BOOL)canBecomeMainWindow {
    return !self.ignoresMouseEvents && (!_captionOwner || !_captionOwner->shouldKeepTopmost());
}
- (void)performMiniaturize:(id)sender {
    (void)sender;
    if (!self.isMiniaturized) [self miniaturize:nil];
}
- (void)performClose:(id)sender {
    (void)sender;
    if (_captionOwner && _captionOwner->cbs.onCloseRequested) {
        _captionOwner->cbs.onCloseRequested();
    }
}
- (BOOL)validateMenuItem:(NSMenuItem*)menuItem {
    SEL act = menuItem.action;
    if (act == @selector(performMiniaturize:)) return !self.isMiniaturized;
    if (act == @selector(performClose:)) return YES;
    return [super validateMenuItem:menuItem];
}
@end

@implementation HoverDictCaptionWindowDelegate
- (void)windowDidMiniaturize:(NSNotification*)notification {
    (void)notification;
    if (_owner) _owner->handleMinimizedStateChanged(true);
}
- (void)windowDidDeminiaturize:(NSNotification*)notification {
    (void)notification;
    if (_owner) _owner->handleMinimizedStateChanged(false);
}
- (void)windowDidChangeBackingProperties:(NSNotification*)notification {
    (void)notification;
    if (_owner) _owner->handleBackingPropertiesChanged();
}
- (BOOL)windowShouldClose:(NSWindow*)sender {
    (void)sender;
    if (_owner && _owner->cbs.onCloseRequested) {
        _owner->cbs.onCloseRequested();
    }
    return NO;
}
@end

@implementation HoverDictCaptionContentView

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (!_owner) return;
    if (_owner->trackingArea) [self removeTrackingArea:_owner->trackingArea];
    _owner->trackingArea = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveAlways | NSTrackingInVisibleRect)
               owner:self
            userInfo:nil];
    [self addTrackingArea:_owner->trackingArea];
}

- (void)mouseEntered:(NSEvent*)event {
    (void)event;
    if (!_owner) return;
    _owner->state.mouseInside = true;
    _owner->quietMeterTicks = 0;
    _owner->ensureAnimTimer(/*fullRate=*/true);
    _owner->syncMeterTimer();
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    if (!_owner) return;
    _owner->state.mouseInside = false;
    _owner->state.toolbarHoldUntilMs = 0;
    _owner->hoveredControl = hoverdict::ui::CaptionControlHit::None;
    _owner->hoverResize = hoverdict::MacDragKind::None;
    [[NSCursor arrowCursor] set];
    _owner->syncChromeLayers();
    _owner->ensureAnimTimer(/*fullRate=*/true);
    _owner->syncMeterTimer();
}

- (void)applyCursorForControl:(hoverdict::ui::CaptionControlHit)ctrl resize:(hoverdict::MacDragKind)rsz {
    if (ctrl != hoverdict::ui::CaptionControlHit::None) {
        [[NSCursor pointingHandCursor] set];
        return;
    }
    switch (rsz) {
        case hoverdict::MacDragKind::ResizeL:
        case hoverdict::MacDragKind::ResizeR:
            [[NSCursor resizeLeftRightCursor] set];
            return;
        case hoverdict::MacDragKind::ResizeT:
        case hoverdict::MacDragKind::ResizeB:
            [[NSCursor resizeUpDownCursor] set];
            return;
        case hoverdict::MacDragKind::ResizeTL:
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
            if (@available(macOS 15.0, *)) {
                [[NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionTopLeft
                                            inDirections:NSCursorFrameResizeDirectionsAll] set];
                return;
            }
#endif
            [[NSCursor crosshairCursor] set];
            return;
        case hoverdict::MacDragKind::ResizeTR:
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
            if (@available(macOS 15.0, *)) {
                [[NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionTopRight
                                            inDirections:NSCursorFrameResizeDirectionsAll] set];
                return;
            }
#endif
            [[NSCursor crosshairCursor] set];
            return;
        case hoverdict::MacDragKind::ResizeBL:
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
            if (@available(macOS 15.0, *)) {
                [[NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionBottomLeft
                                            inDirections:NSCursorFrameResizeDirectionsAll] set];
                return;
            }
#endif
            [[NSCursor crosshairCursor] set];
            return;
        case hoverdict::MacDragKind::ResizeBR:
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
            if (@available(macOS 15.0, *)) {
                [[NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionBottomRight
                                            inDirections:NSCursorFrameResizeDirectionsAll] set];
                return;
            }
#endif
            [[NSCursor crosshairCursor] set];
            return;
        default:
            [[NSCursor arrowCursor] set];
            return;
    }
}

- (void)mouseMoved:(NSEvent*)event {
    if (!_owner) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    bool tbVis = _owner->state.locked || !_owner->state.transparentMode ||
                 _owner->state.mouseInside || _owner->state.toolbarReveal > 0.12f;
    auto ctrl = hoverdict::ui::hitTestCaptionControls(
        _owner->chrome, static_cast<float>(pt.x), static_cast<float>(pt.y), _owner->state.locked, tbVis);
    auto rsz = (ctrl == hoverdict::ui::CaptionControlHit::None)
        ? _owner->hitTestResizeDip(static_cast<float>(pt.x), static_cast<float>(pt.y))
        : hoverdict::MacDragKind::None;
    if (ctrl != _owner->hoveredControl || rsz != _owner->hoverResize) {
        [self applyCursorForControl:ctrl resize:rsz];
        _owner->hoveredControl = ctrl;
        _owner->hoverResize = rsz;
        _owner->syncChromeLayers();
    }
}

- (void)mouseDown:(NSEvent*)event {
    if (!_owner) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    bool tbVis = _owner->state.locked || !_owner->state.transparentMode ||
                 _owner->state.mouseInside || _owner->state.toolbarReveal > 0.12f;
    auto ctrl = hoverdict::ui::hitTestCaptionControls(
        _owner->chrome, static_cast<float>(pt.x), static_cast<float>(pt.y), _owner->state.locked, tbVis);
    if (ctrl != hoverdict::ui::CaptionControlHit::None) {
        _owner->pressedControl = ctrl;
        return;
    }
    if (!_owner->state.locked) {
        auto rsz = _owner->hitTestResizeDip(static_cast<float>(pt.x), static_cast<float>(pt.y));
        _owner->activeDrag = (rsz != hoverdict::MacDragKind::None) ? rsz : hoverdict::MacDragKind::MoveWindow;
        _owner->dragStartQuartz = hoverdict::macui::appKitPointToQuartz([NSEvent mouseLocation]);
        _owner->dragStartRect = { _owner->winLeftPts, _owner->winTopPts,
                                  _owner->winLeftPts + _owner->winWPts, _owner->winTopPts + _owner->winHPts };
        _owner->dragMoved = false;
    }
}

- (void)mouseDragged:(NSEvent*)event {
    (void)event;
    if (!_owner || _owner->activeDrag == hoverdict::MacDragKind::None) return;
    hoverdict::PointI cur = hoverdict::macui::appKitPointToQuartz([NSEvent mouseLocation]);
    const int dx = cur.x - _owner->dragStartQuartz.x;
    const int dy = cur.y - _owner->dragStartQuartz.y;
    if (std::abs(dx) >= 2 || std::abs(dy) >= 2) _owner->dragMoved = true;

    const hoverdict::RectI r = hoverdict::ui::computeCaptionDraggedRect(
        _owner->activeDrag, _owner->dragStartRect, dx, dy, 1.0f);
    const bool szChanged = (r.width() != _owner->winWPts || r.height() != _owner->winHPts);
    const bool posChanged = (r.left != _owner->winLeftPts || r.top != _owner->winTopPts);
    if (szChanged || posChanged) {
        _owner->winLeftPts = r.left; _owner->winTopPts = r.top;
        _owner->winWPts = r.width(); _owner->winHPts = r.height();
        _owner->applyPanelQuartzRect(szChanged);
        if (szChanged) {
            _owner->rebuildLayouts(/*viewportOnly=*/true, /*snapScrollImmediate=*/_owner->state.pinnedToLive);
            _owner->syncAllLayers();
        }
    }
}

- (void)mouseUp:(NSEvent*)event {
    if (!_owner) return;
    if (_owner->pressedControl != hoverdict::ui::CaptionControlHit::None) {
        auto fire = _owner->pressedControl;
        _owner->pressedControl = hoverdict::ui::CaptionControlHit::None;
        NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
        bool tbVis = _owner->state.locked || !_owner->state.transparentMode ||
                     _owner->state.mouseInside || _owner->state.toolbarReveal > 0.12f;
        auto cur = hoverdict::ui::hitTestCaptionControls(
            _owner->chrome, static_cast<float>(pt.x), static_cast<float>(pt.y), _owner->state.locked, tbVis);
        if (cur == fire) _owner->handleControlClick(fire);
        return;
    }
    if (_owner->activeDrag != hoverdict::MacDragKind::None) {
        const auto finishedDrag = _owner->activeDrag;
        const bool moved = _owner->dragMoved;
        _owner->activeDrag = hoverdict::MacDragKind::None;
        _owner->dragMoved = false;
        if (finishedDrag != hoverdict::MacDragKind::MoveWindow) {
            _owner->rebuildLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/true);
            _owner->syncAllLayers();
        }
        _owner->animPacer.updateWindow(_owner->panel);
        if (moved && _owner->cbs.onGeometryChanged) {
            _owner->cbs.onGeometryChanged(_owner->winLeftPts, _owner->winTopPts, _owner->winWPts, _owner->winHPts);
        }
    }
}

- (void)scrollWheel:(NSEvent*)event {
    if (!_owner || _owner->state.locked) return;
    if (event.modifierFlags & NSEventModifierFlagControl) {
        int step = (event.scrollingDeltaY > 0) ? 1 : ((event.scrollingDeltaY < 0) ? -1 : 0);
        if (step != 0) {
            int nextPt = hoverdict::ui::clampCaptionFontSizePt(_owner->fontSizePt + step);
            if (nextPt != _owner->fontSizePt) {
                _owner->fontSizePt = nextPt;
                _owner->rebuildLayouts(false, _owner->state.pinnedToLive);
                _owner->syncAllLayers();
                if (_owner->cbs.onChangeFontSize) _owner->cbs.onChangeFontSize(nextPt);
            }
        }
        return;
    }
    if (_owner->state.scrollRangeDip() <= 1.0f) return;
    const float dy = static_cast<float>(event.hasPreciseScrollingDeltas ? event.scrollingDeltaY : event.scrollingDeltaY * 14.0);
    if (_owner->state.applyWheelDeltaDip(dy)) {
        _owner->rebuildLayouts(false, false);
        _owner->syncAllLayers();
    }
    _owner->ensureAnimTimer(/*fullRate=*/true);
}

@end

namespace hoverdict {

MacCaptionPanel::MacCaptionPanel() : impl_(std::make_unique<Impl>()) {}

MacCaptionPanel::~MacCaptionPanel() {
    if (impl_ && impl_->aliveToken) {
        impl_->aliveToken->store(false, std::memory_order_release);
    }
    setMacCaptionMeterWakeHandler(nullptr, false);
    hide();
    if (impl_->toolbarLayer) impl_->toolbarLayer.owner = nullptr;
    if (impl_->errorBannerLayer) impl_->errorBannerLayer.owner = nullptr;
    if (impl_->unhoveredLayer) impl_->unhoveredLayer.owner = nullptr;
    if (impl_->unlockPillLayer) impl_->unlockPillLayer.owner = nullptr;
    if (impl_->jumpLiveLayer) impl_->jumpLiveLayer.owner = nullptr;
    if (impl_->resizeGripLayer) impl_->resizeGripLayer.owner = nullptr;
    if (impl_->contentView) {
        impl_->contentView.owner = nullptr;
        impl_->contentView = nil;
    }
    if (impl_->windowDelegate) {
        impl_->windowDelegate.owner = nullptr;
        impl_->windowDelegate = nil;
    }
    if (impl_->panel) {
        impl_->panel.captionOwner = nullptr;
        impl_->panel.delegate = nil;
        [impl_->panel close];
        impl_->panel = nil;
    }
    if (impl_->ctParagraphStyle) {
        CFRelease(impl_->ctParagraphStyle);
        impl_->ctParagraphStyle = nullptr;
    }
}

void MacCaptionPanel::setCallbacks(Callbacks cbs) {
    impl_->cbs = std::move(cbs);
}

void MacCaptionPanel::show(const AppConfig& cfg, const CaptionViewSnapshot& initialSnap) {
    @autoreleasepool {
        impl_->ensurePanelCreated();
        impl_->theme = cfg.theme;
        impl_->dark = ui::resolveDarkTheme(cfg.theme);
        impl_->uiLang = resolveUiLanguage(cfg.uiLanguage);
        impl_->fontSizePt = ui::clampCaptionFontSizePt(cfg.captionFontSize);
        impl_->transFontColorKey = cfg.captionTransFontColor;
        impl_->transBgStyleKey = cfg.captionTransBgStyle;
        impl_->transStyle = ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
        macui::applyWindowAppearanceForTheme(impl_->panel, cfg.theme);

        RectI workR{}, monR{};
        impl_->queryScreenBoundsForSavedOrCursor(cfg.captionPosX, cfg.captionPosY, workR, monR);
        RectI placed = ui::computeCaptionWindowPlacement(
            cfg.captionPosX, cfg.captionPosY, cfg.captionWidth, cfg.captionHeight,
            1.0f, workR, monR);
        impl_->winLeftPts = placed.left;
        impl_->winTopPts  = placed.top;
        impl_->winWPts    = placed.width();
        impl_->winHPts    = placed.height();

        impl_->state.resetForShow(initialSnap, cfg.captionTransparent, platform::monotonicMs(), 2200ULL, cfg.captionAlwaysOnTop);
        impl_->state.fadeAlpha = 1.0f;
        impl_->minimized = false;
        impl_->pausedByMinimize = false;
        impl_->quietMeterTicks = 0;
        impl_->hoveredControl = impl_->pressedControl = ui::CaptionControlHit::None;
        impl_->hoverResize = impl_->activeDrag = MacDragKind::None;
        impl_->lastBackdropStyleKey = -1;
        impl_->lastMeterSig = 0;
        impl_->lastFeedScrollY = std::numeric_limits<float>::quiet_NaN();
        impl_->origCaretCache = {};
        impl_->transCaretCache = {};
        impl_->lastToolbarSig = impl_->lastUnhoveredSig = impl_->lastUnlockSig = 0;
        impl_->lastJumpSig = impl_->lastGripSig = impl_->lastErrorBannerSig = 0;
        if (impl_->panel) {
            impl_->panel.ignoresMouseEvents = NO;
            impl_->panel.acceptsMouseMovedEvents = YES;
            if (impl_->panel.isMiniaturized) [impl_->panel deminiaturize:nil];
        }
        impl_->updateWindowTitle();
        impl_->syncTopmostPolicy();

        impl_->applyPanelQuartzRect();
        impl_->rebuildLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/true);
        impl_->visible = true;
        impl_->syncAllLayers();
        if (impl_->shouldKeepTopmost()) {
            if ([NSApp activationPolicy] != NSApplicationActivationPolicyRegular) {
                [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            }
            [impl_->panel orderFrontRegardless];
        } else {
            macui::presentStandardWindow(impl_->panel);
        }
        [NSApp addWindowsItem:impl_->panel title:impl_->panel.title filename:NO];
        impl_->animPacer.updateWindow(impl_->panel);
        {
            Impl* raw = impl_.get();
            auto tok = impl_->aliveToken;
            setMacCaptionMeterWakeHandler([raw, tok]() {
                if (tok->load(std::memory_order_acquire)) raw->wakeMeterFromAudio();
            }, false);
        }
        impl_->syncMeterTimer();
        impl_->ensureAnimTimer(/*fullRate=*/true);
    }
}

void MacCaptionPanel::hide() {
    @autoreleasepool {
        impl_->visible = false;
        impl_->minimized = false;
        impl_->pausedByMinimize = false;
        impl_->quietMeterTicks = 0;
        impl_->state.resetForHide();
        impl_->layoutDirty = false;
        setMacCaptionMeterWakeHandler(nullptr, false);
        impl_->stopAnimTimer();
        impl_->cancelCaretFadeTimer();
        [impl_->meterTimer invalidate];
        impl_->meterTimer = nil;
        impl_->stopLockMouseMonitors();
        impl_->hoveredControl = impl_->pressedControl = ui::CaptionControlHit::None;
        impl_->hoverResize = impl_->activeDrag = MacDragKind::None;
        impl_->renderedLines.clear();
        impl_->visualBlocks.clear();
        impl_->lineLayoutCache.clear();
        for (auto& kv : impl_->lineLayers) {
            if (kv.second) [kv.second removeFromSuperlayer];
        }
        impl_->lineLayers.clear();
        impl_->lastGlassAlpha = -1.0f;
        impl_->lastGlassHidden = -1;
        impl_->lastMeterSampleMs = 0;
        impl_->lastMeterSig = 0;
        impl_->lastFeedScrollY = std::numeric_limits<float>::quiet_NaN();
        impl_->origCaretCache = {};
        impl_->transCaretCache = {};
        impl_->lastStatusText.clear();
        impl_->lastToolbarSig = impl_->lastUnhoveredSig = impl_->lastUnlockSig = 0;
        impl_->lastJumpSig = impl_->lastGripSig = impl_->lastErrorBannerSig = 0;
        impl_->syncMeterLayers();
        if (impl_->glassView) {
            if ([impl_->glassView isKindOfClass:[NSVisualEffectView class]]) {
                static_cast<NSVisualEffectView*>(impl_->glassView).state = NSVisualEffectStateInactive;
            }
            impl_->glassView.hidden = YES;
        }
        if (impl_->panel) {
            impl_->panel.ignoresMouseEvents = NO;
            impl_->panel.acceptsMouseMovedEvents = NO;
            if (impl_->panel.isMiniaturized) [impl_->panel deminiaturize:nil];
            [NSApp removeWindowsItem:impl_->panel];
            [impl_->panel orderOut:nil];
        }
    }
}

void MacCaptionPanel::minimize() {
    @autoreleasepool {
        if (impl_->panel && impl_->visible && !impl_->minimized) {
            [impl_->panel miniaturize:nil];
        }
    }
}

void MacCaptionPanel::restore() {
    @autoreleasepool {
        if (!impl_->panel || !impl_->visible) return;
        if (impl_->panel.isMiniaturized) {
            [impl_->panel deminiaturize:nil];
        } else if (impl_->minimized) {
            impl_->handleMinimizedStateChanged(false);
        }
        if (impl_->shouldKeepTopmost()) {
            if ([NSApp activationPolicy] != NSApplicationActivationPolicyRegular) {
                [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            }
            [impl_->panel orderFrontRegardless];
        } else {
            macui::presentStandardWindow(impl_->panel);
        }
    }
}

void MacCaptionPanel::bringToFront() {
    @autoreleasepool {
        if (!impl_->panel || !impl_->visible) return;
        if (impl_->panel.isMiniaturized || impl_->minimized) {
            restore();
            return;
        }
        if (impl_->shouldKeepTopmost()) {
            if ([NSApp activationPolicy] != NSApplicationActivationPolicyRegular) {
                [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            }
            [impl_->panel orderFrontRegardless];
        } else {
            macui::presentStandardWindow(impl_->panel);
        }
    }
}

void MacCaptionPanel::applyConfig(const AppConfig& cfg) {
    @autoreleasepool {
        const bool newDark = ui::resolveDarkTheme(cfg.theme);
        const UiLang newLang = resolveUiLanguage(cfg.uiLanguage);
        const int newFontPt = ui::clampCaptionFontSizePt(cfg.captionFontSize);
        const bool themeChanged = (cfg.theme != impl_->theme || newDark != impl_->dark);
        const bool transStyleChanged = (cfg.captionTransFontColor != impl_->transFontColorKey ||
                                        cfg.captionTransBgStyle != impl_->transBgStyleKey);
        const bool layoutChanged = (newLang != impl_->uiLang || newFontPt != impl_->fontSizePt);
        const bool wasLocked = impl_->state.locked;
        if (!cfg.captionTransparent && wasLocked) impl_->setLocked(false);
        const bool transChanged = impl_->state.setTransparent(cfg.captionTransparent);
        const bool topChanged = impl_->state.setAlwaysOnTop(cfg.captionAlwaysOnTop);

        if (!themeChanged && !transStyleChanged && !layoutChanged && !transChanged && !topChanged) {
            return;
        }

        impl_->theme = cfg.theme;
        impl_->dark = newDark;
        impl_->uiLang = newLang;
        impl_->fontSizePt = newFontPt;
        impl_->transFontColorKey = cfg.captionTransFontColor;
        impl_->transBgStyleKey = cfg.captionTransBgStyle;
        impl_->transStyle = ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
        if (layoutChanged) {
            impl_->toolbarMeasureValid = false;
            impl_->lineLayoutCache.clear();
            impl_->updateWindowTitle();
        }
        if (transChanged || topChanged) impl_->syncTopmostPolicy();
        if (themeChanged && impl_->panel) macui::applyWindowAppearanceForTheme(impl_->panel, cfg.theme);
        if (impl_->visible && !impl_->minimized) {
            if (layoutChanged) {
                impl_->rebuildLayouts(false, impl_->state.pinnedToLive);
            } else if (transChanged && !wasLocked) {
                const bool showJump = !impl_->state.pinnedToLive && impl_->state.scrollRangeDip() > 4.0f;
                impl_->chrome = ui::computeCaptionChromeLayout(
                    static_cast<float>(impl_->winWPts), static_cast<float>(impl_->winHPts),
                    impl_->fontSizePt, impl_->state.locked, showJump, impl_->measure,
                    impl_->errorBannerContent.visible, impl_->errorBannerContent.showRetry,
                    impl_->errorBannerContent.showSwitchModel, impl_->state.transparentMode);
            }
            impl_->syncAllLayers();
            if (transChanged || layoutChanged) impl_->ensureAnimTimer(/*fullRate=*/true);
            impl_->syncMeterTimer();
        } else if (impl_->visible && (layoutChanged || transChanged)) {
            impl_->layoutDirty = true;
        }
    }
}

void MacCaptionPanel::applySnapshot(const CaptionViewSnapshot& snap) {
    @autoreleasepool {
        if (!impl_->minimized || !snap.paused) impl_->pausedByMinimize = false;
        if (snap.active && !snap.paused && (snap.hearingSpeech || snap.meterLevel > 0.015f)) {
            const bool wasQuiet = (impl_->quietMeterTicks >= 8u);
            impl_->quietMeterTicks = 0;
            if (wasQuiet && impl_->visible && !impl_->minimized) impl_->syncMeterTimer();
        }
        bool immediateVisual = false;
        if (!impl_->state.receiveSnapshot(snap, &immediateVisual)) {
            return;
        }
        impl_->capturePendingTransferOrigins();
        if (impl_->visible && !impl_->minimized) {
            impl_->cancelCaretFadeTimer();
            if (immediateVisual) impl_->layoutDirty = true;
            const bool liveUnpaused = impl_->state.isSessionLiveUnpaused();
            const bool focusDim = !impl_->state.transparentMode && !impl_->chrome.tallFeedMode;
            const bool needMotion = impl_->state.textAnim.needsContinuousVSync(liveUnpaused, focusDim) ||
                                    impl_->state.isScrollMoving() || impl_->layoutDirty;
            if (needMotion) {
                impl_->ensureAnimTimer();
            } else {
                impl_->armCaretFadeTimerIfNeeded();
            }
            impl_->syncMeterTimer();
        } else if (impl_->visible && immediateVisual) {
            impl_->layoutDirty = true;
        }
    }
}

void MacCaptionPanel::setHoverLookupFreeze(bool frozen) {
    @autoreleasepool {
        bool thawed = false;
        if (!impl_->state.setHoverFreeze(frozen, thawed)) return;
        if (thawed) impl_->capturePendingTransferOrigins();
        if (frozen) {
            impl_->cancelCaretFadeTimer();
            return;
        }
        if (impl_->visible && !impl_->minimized) {
            impl_->cancelCaretFadeTimer();
            if (thawed) {
                impl_->rebuildLayouts(false, false);
                impl_->syncAllLayers();
            }
            const bool liveUnpaused = impl_->state.isSessionLiveUnpaused();
            const bool focusDim = !impl_->state.transparentMode && !impl_->chrome.tallFeedMode;
            if (impl_->state.textAnim.needsContinuousVSync(liveUnpaused, focusDim) || impl_->state.isScrollMoving()) {
                impl_->ensureAnimTimer();
            } else {
                impl_->armCaretFadeTimerIfNeeded();
            }
            impl_->syncMeterTimer();
        } else if (impl_->visible && thawed) {
            impl_->layoutDirty = true;
        }
    }
}

void MacCaptionPanel::setClickThroughLocked(bool locked) {
    @autoreleasepool {
        impl_->setLocked(locked);
    }
}

bool MacCaptionPanel::isClickThroughLocked() const { return impl_->state.locked; }
void MacCaptionPanel::setAlwaysOnTop(bool alwaysOnTop) {
    @autoreleasepool {
        if (!impl_->state.setAlwaysOnTop(alwaysOnTop)) return;
        impl_->syncTopmostPolicy();
        if (impl_->visible && !impl_->minimized) impl_->syncAllLayers();
    }
}
bool MacCaptionPanel::isAlwaysOnTop() const { return impl_->state.alwaysOnTop; }
bool MacCaptionPanel::isTransparentMode() const { return impl_->state.transparentMode; }
int MacCaptionPanel::fontSizePt() const { return impl_->fontSizePt; }
AudioCaptureSource MacCaptionPanel::currentSource() const { return impl_->state.displayedSnapshot.source; }
CaptionDisplayMode MacCaptionPanel::currentDisplayMode() const { return impl_->state.displayedSnapshot.displayMode; }
bool MacCaptionPanel::isVisible() const { return impl_->visible; }
bool MacCaptionPanel::isMinimized() const { return impl_->minimized; }

uint32_t MacCaptionPanel::windowNumber() const {
    if (!impl_ || !impl_->visible || impl_->minimized || !impl_->panel || !impl_->panel.isVisible) return 0;
    NSInteger num = impl_->panel.windowNumber;
    return (num > 0) ? static_cast<uint32_t>(num) : 0;
}

bool MacCaptionPanel::tryResolveWordAtScreenPoint(int screenX,
                                                  int screenY,
                                                  const DictContainsFn& dictContains,
                                                  OcrHit& outHit,
                                                  bool checkWindowOcclusion) const {
    outHit = OcrHit{};
    if (!impl_->visible || impl_->minimized) return false;
    if (screenX < impl_->winLeftPts || screenX >= impl_->winLeftPts + impl_->winWPts ||
        screenY < impl_->winTopPts  || screenY >= impl_->winTopPts + impl_->winHPts) {
        return false;
    }
    if (checkWindowOcclusion && !impl_->shouldKeepTopmost() && impl_->panel && impl_->panel.windowNumber > 0) {
        const int selfPid = [[NSProcessInfo processInfo] processIdentifier];
        CFArrayRef aboveList = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenAboveWindow | kCGWindowListExcludeDesktopElements,
            static_cast<CGWindowID>(impl_->panel.windowNumber));
        if (aboveList) {
            bool occluded = false;
            const CFIndex cnt = CFArrayGetCount(aboveList);
            for (CFIndex i = 0; i < cnt; ++i) {
                auto info = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(aboveList, i));
                if (!info) continue;
                int layer = 0;
                if (auto lNum = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCGWindowLayer))) {
                    CFNumberGetValue(lNum, kCFNumberIntType, &layer);
                }
                if (layer < 0 || layer > 25) continue;
                int ownerPid = 0;
                if (auto pNum = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCGWindowOwnerPID))) {
                    CFNumberGetValue(pNum, kCFNumberIntType, &ownerPid);
                }
                if (ownerPid == selfPid && layer != 0) continue;
                double alpha = 1.0;
                if (auto aNum = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCGWindowAlpha))) {
                    CFNumberGetValue(aNum, kCFNumberDoubleType, &alpha);
                }
                if (alpha < 0.05) continue;
                if (auto bDict = static_cast<CFDictionaryRef>(CFDictionaryGetValue(info, kCGWindowBounds))) {
                    CGRect b{};
                    if (CGRectMakeWithDictionaryRepresentation(bDict, &b) &&
                        CGRectContainsPoint(b, CGPointMake(screenX, screenY))) {
                        occluded = true;
                        break;
                    }
                }
            }
            CFRelease(aboveList);
            if (occluded) return false;
        }
    }

    const float xDip = static_cast<float>(screenX - impl_->winLeftPts);
    const float yDip = static_cast<float>(screenY - impl_->winTopPts);

    @autoreleasepool {
        impl_->ensureLayoutsUpToDate();
        if (!impl_->chrome.feedViewportDip.contains(xDip, yDip)) return false;
        if (!impl_->chrome.errorBannerDip.empty() && impl_->chrome.errorBannerDip.contains(xDip, yDip)) return false;
        if (!impl_->chrome.jumpLivePillDip.empty() && impl_->chrome.jumpLivePillDip.contains(xDip, yDip)) return false;
        if (impl_->renderedLines.empty()) return false;

        const float effScrollY = impl_->state.effectiveScrollY(static_cast<float>(impl_->currentBackingScale()));
        const float baseY = impl_->chrome.feedViewportDip.top - effScrollY;

        for (const auto& line : impl_->renderedLines) {
            if (!line.cached || line.cached->lines.empty() || line.cached->u16.empty()) continue;
            const auto& c = *line.cached;
            const float lineTop = baseY + line.feedTopDip;
            const float lineBot = lineTop + line.rectDip.height();
            if (xDip < line.rectDip.left - 3.0f || xDip > line.rectDip.right + 3.0f ||
                yDip < lineTop - 2.5f || yDip > lineBot + 2.5f) {
                continue;
            }

            const float localX = xDip - line.rectDip.left;
            const float localY = yDip - lineTop;
            const MacCtLineMetric* hitLm = nullptr;
            for (const auto& lm : c.lines) {
                if (localY >= lm.topDip - 3.0f && localY <= lm.bottomDip + 3.0f) {
                    hitLm = &lm;
                    break;
                }
            }
            if (!hitLm || !hitLm->line || hitLm->strRange.length <= 0) continue;

            const CGFloat relX = static_cast<CGFloat>(localX) - hitLm->originX;
            if (relX < -3.5 || relX > hitLm->width + 3.5) continue;

            CFIndex idx = CTLineGetStringIndexForPosition(hitLm->line, CGPointMake(relX, 0.0));
            if (idx == kCFNotFound) continue;
            const CFIndex lineEnd = hitLm->strRange.location + hitLm->strRange.length;
            if (idx >= lineEnd) idx = lineEnd - 1;
            if (idx > hitLm->strRange.location) {
                const CGFloat caretAtIdx = CTLineGetOffsetForStringIndex(hitLm->line, idx, nullptr);
                const CGFloat prevOff = CTLineGetOffsetForStringIndex(hitLm->line, idx - 1, nullptr);
                if (relX >= std::min(prevOff, caretAtIdx) && relX < std::max(prevOff, caretAtIdx)) --idx;
            }
            if (idx < hitLm->strRange.location || idx >= static_cast<CFIndex>(c.u16.size())) continue;

            const CGFloat charL = CTLineGetOffsetForStringIndex(hitLm->line, idx, nullptr);
            const CGFloat charR = CTLineGetOffsetForStringIndex(hitLm->line, idx + 1, nullptr);
            if (relX < std::min(charL, charR) - 3.5 || relX > std::max(charL, charR) + 3.5) continue;

            const auto span = ui::extractCaptionWordAtUtf16(
                c.utf8, c.u16.data(), c.u16.size(), c.u16ToU8,
                static_cast<uint32_t>(idx), dictContains);
            if (!span.found || span.utf16Length == 0) continue;

            const CFIndex wStart = std::max(hitLm->strRange.location, static_cast<CFIndex>(span.utf16Start));
            const CFIndex wEnd = std::min(lineEnd, static_cast<CFIndex>(span.utf16Start + span.utf16Length));
            if (wEnd <= wStart) continue;
            const CGFloat x0 = hitLm->originX + CTLineGetOffsetForStringIndex(hitLm->line, wStart, nullptr);
            const CGFloat x1 = hitLm->originX + CTLineGetOffsetForStringIndex(hitLm->line, wEnd, nullptr);
            RectI wordScreen{
                impl_->winLeftPts + static_cast<int>(std::floor(line.rectDip.left + std::min(x0, x1))),
                impl_->winTopPts  + static_cast<int>(std::floor(lineTop + hitLm->topDip)),
                impl_->winLeftPts + static_cast<int>(std::ceil(line.rectDip.left + std::max(x0, x1))),
                impl_->winTopPts  + static_cast<int>(std::ceil(lineTop + hitLm->bottomDip))
            };
            RectI paraScreen{
                impl_->winLeftPts + static_cast<int>(std::floor(line.rectDip.left)),
                impl_->winTopPts  + static_cast<int>(std::floor(lineTop)),
                impl_->winLeftPts + static_cast<int>(std::ceil(line.rectDip.right)),
                impl_->winTopPts  + static_cast<int>(std::ceil(lineBot))
            };
            if (wordScreen.empty()) continue;

            outHit = ui::buildCaptionDirectOcrHit(span, c.utf8, wordScreen, paraScreen);
            return outHit.found;
        }
    }
    return false;
}

} // namespace hoverdict
