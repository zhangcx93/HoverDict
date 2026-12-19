#include "ui/macos/macos_caption_panel.h"
#include "ui/macos/macos_ui_common.h"
#include "ui/caption_animator.h"

#include "common/i18n.h"
#include "common/utf8.h"
#include "platform/platform.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace hoverdict {

namespace {

size_t countLeadingAsciiTrimBytesMac(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && static_cast<unsigned char>(s[i]) <= 0x20u) ++i;
    return i;
}

uint32_t packTransStyleKey(const ui::CaptionTransStyle& st) {
    const uint32_t r = static_cast<uint32_t>(std::lround(std::clamp(st.textColor.r, 0.0f, 1.0f) * 255.0f));
    const uint32_t g = static_cast<uint32_t>(std::lround(std::clamp(st.textColor.g, 0.0f, 1.0f) * 255.0f));
    const uint32_t b = static_cast<uint32_t>(std::lround(std::clamp(st.textColor.b, 0.0f, 1.0f) * 255.0f));
    const uint32_t flags = (st.drawOutline ? 1u : 0u) | (st.drawShadow ? 2u : 0u);
    return (r << 24u) | (g << 16u) | (b << 8u) | flags;
}

void drawMacThreeBarMeter(CGContextRef ctx,
                          float leftX,
                          float midY,
                          float level,
                          bool paused,
                          const ui::RgbaColor& activeCol,
                          const ui::RgbaColor& dimCol,
                          float alphaMul) {
    const float clamped = paused ? 0.0f : std::clamp(level, 0.0f, 1.0f);
    static constexpr float kBaseH[3] = { 3.4f, 6.2f, 4.4f };
    static constexpr float kGainMul[3] = { 7.8f, 9.6f, 6.8f };
    const bool lit = !paused && (clamped > 0.03f);
    const ui::RgbaColor& col = lit ? activeCol : dimCol;
    for (int i = 0; i < 3; ++i) {
        const float bh = paused ? 2.4f : std::min(11.0f, kBaseH[i] + clamped * kGainMul[i]);
        const float bx = leftX + static_cast<float>(i) * 4.2f;
        macui::fillRoundedRect(ctx, CGRectMake(bx, midY - bh * 0.5f, 2.3, bh), 1.15, col, alphaMul);
    }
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
    // U-shaped cradle beneath the mic capsule (in flipped Y-down coords: angle 0 -> pi sweeps downward)
    CGContextBeginPath(ctx);
    CGContextAddArc(ctx, cx, cy - 0.6, 3.6, 0.0, M_PI, 0);
    CGContextStrokePath(ctx);
    // Stem + base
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

struct MacCaptionLineLayout {
    uint64_t segmentId = 0;
    bool isTranslation = false;
    size_t leadingTrimBytes = 0;
    std::string utf8;
    std::u16string u16;
    std::vector<size_t> u16ToU8;
    NSTextStorage* storage = nil;
    NSLayoutManager* layoutManager = nil;
    NSTextContainer* container = nil;
    float contentWidthDip = 0.0f;
    RectF rectDip{};
};

struct MacCachedLineLayout {
    std::string utf8;
    float maxW = 0.0f;
    int fontPt = 0;
    bool dark = true;
    bool singlePrimary = false;
    int transMixBucket = 0;
    uint32_t styleKey = 0;
    uint64_t usedGen = 0;
    std::u16string u16;
    std::vector<size_t> u16ToU8;
    NSTextStorage* storage = nil;
    NSLayoutManager* layoutManager = nil;
    NSTextContainer* container = nil;
    float heightDip = 0.0f;
    float contentWidthDip = 0.0f;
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

using MacDragKind = ui::CaptionDragKind;

} // namespace

} // namespace hoverdict

@interface HoverDictCaptionPanelWindow : NSWindow
@property(nonatomic, assign) hoverdict::MacCaptionPanel::Impl* captionOwner;
@end

@interface HoverDictCaptionWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) hoverdict::MacCaptionPanel::Impl* owner;
@end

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
    NSTimer* meterTimer = nil;
    NSTimer* lockHoverTimer = nil;

    bool visible = false;
    bool minimized = false;
    bool dark = true;
    std::string theme = "dark";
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
    UiLang measuredToolbarLang = UiLang::En;
    bool toolbarMeasureValid = false;
    ui::CaptionChromeLayout chrome;
    std::vector<MacCaptionLineLayout> renderedLines;
    std::vector<MacCaptionVisualBlock> visualBlocks;
    std::unordered_map<uint64_t, MacCachedLineLayout> lineLayoutCache;
    uint64_t layoutBuildGen = 0;

    bool isActivelyResizing() const {
        return activeDrag != MacDragKind::None && activeDrag != MacDragKind::MoveWindow;
    }

    bool shouldKeepTopmost() const {
        return state.locked || state.transparentMode;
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
            panel.level = NSStatusWindowLevel + 1;
            panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                       NSWindowCollectionBehaviorFullScreenAuxiliary;
        } else {
            panel.level = NSNormalWindowLevel;
            panel.collectionBehavior = NSWindowCollectionBehaviorDefault;
        }
    }

    void ensurePanelCreated() {
        if (panel) return;
        windowDelegate = [[HoverDictCaptionWindowDelegate alloc] init];
        windowDelegate.owner = this;

        NSRect initRect = NSMakeRect(120, 120, winWPts, winHPts);
        panel = [[HoverDictCaptionPanelWindow alloc]
            initWithContentRect:initRect
                      styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskMiniaturizable)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        panel.captionOwner = this;
        panel.delegate = windowDelegate;
        panel.releasedWhenClosed = NO;
        panel.excludedFromWindowsMenu = NO;
        panel.opaque = NO;
        panel.backgroundColor = [NSColor clearColor];
        panel.hasShadow = YES;
        panel.hidesOnDeactivate = NO;
        panel.sharingType = NSWindowSharingReadOnly;
        updateWindowTitle();
        syncTopmostPolicy();

        glassView = macui::makeGlassSurface(panel.contentView.bounds, 13.0, false, nil, NSVisualEffectMaterialHUDWindow);
        glassView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [panel.contentView addSubview:glassView];

        contentView = [[HoverDictCaptionContentView alloc] initWithFrame:panel.contentView.bounds];
        contentView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        contentView.owner = this;
        [panel.contentView addSubview:contentView];
    }

    void queryScreenBoundsForSavedOrCursor(int savedX, int savedY, RectI& outWork, RectI& outMon) const {
        const CGFloat pH = macui::primaryDisplayHeightPts();
        NSPoint targetPt = [NSEvent mouseLocation];
        if (savedX != std::numeric_limits<int>::min() && savedY != std::numeric_limits<int>::min()) {
            // Saved coordinates are in Quartz top-down global points; convert to AppKit bottom-up.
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

    void syncPanelBackdropProperties() {
        const float glassHover = state.locked ? 0.0f : std::clamp(state.glassMix, 0.0f, 1.0f);
        const float glassAlpha = std::max(state.backdropMix, 0.72f * glassHover);
        if (glassView) {
            glassView.alphaValue = glassAlpha;
            glassView.hidden = (glassAlpha <= 0.005f) ? YES : NO;
        }
        if (panel) panel.hasShadow = (state.backdropMix > 0.15f || glassHover > 0.15f) ? YES : NO;
    }

    void capturePendingTransferOrigins() {
        auto& transfers = state.textAnim.activeTransfers();
        if (transfers.empty() || renderedLines.empty()) return;
        const float curScrollY = state.effectiveScrollY(1.0f);

        for (auto& tr : transfers) {
            if (tr.originCaptured) continue;
            for (const auto& rl : renderedLines) {
                if (rl.segmentId != tr.fromSegId || rl.isTranslation || !rl.layoutManager || !rl.container || rl.u16.empty()) {
                    continue;
                }
                const size_t adjSplitByte = (tr.fromSplitUtf8Byte > rl.leadingTrimBytes)
                    ? (tr.fromSplitUtf8Byte - rl.leadingTrimBytes)
                    : 0;
                NSUInteger splitIdx = static_cast<NSUInteger>(rl.u16.size());
                for (size_t k = 0; k < rl.u16.size() && k < rl.u16ToU8.size(); ++k) {
                    if (rl.u16ToU8[k] >= adjSplitByte) {
                        splitIdx = static_cast<NSUInteger>(k);
                        break;
                    }
                }
                if (splitIdx < rl.u16.size()) {
                    NSRange g = [rl.layoutManager glyphRangeForCharacterRange:NSMakeRange(splitIdx, 1) actualCharacterRange:nullptr];
                    NSRect r = [rl.layoutManager boundingRectForGlyphRange:g inTextContainer:rl.container];
                    NSRange carryGr = [rl.layoutManager glyphRangeForCharacterRange:NSMakeRange(splitIdx, rl.u16.size() - splitIdx)
                                                               actualCharacterRange:nullptr];
                    NSRect carryR = [rl.layoutManager boundingRectForGlyphRange:carryGr inTextContainer:rl.container];
                    tr.fromX = rl.rectDip.left + static_cast<float>(r.origin.x);
                    tr.fromViewportY = rl.rectDip.top + static_cast<float>(r.origin.y);
                    tr.fromFeedY = tr.fromViewportY + curScrollY;
                    tr.hasFeedAnchor = true;
                    tr.carriedWidthDip = std::max(12.0f, static_cast<float>(carryR.size.width));
                    tr.originCaptured = true;
                }
                break;
            }
        }
    }

    void ensureLayoutsUpToDate() {
        if (!layoutDirty) return;
        layoutDirty = false;
        rebuildLayouts(isActivelyResizing(), false);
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
            measuredToolbarLang = uiLang;
            toolbarMeasureValid = true;
        }

        std::vector<ui::CaptionFeedBlockMetric> prevMetrics;
        prevMetrics.reserve(visualBlocks.size());
        for (const auto& blk : visualBlocks) {
            prevMetrics.push_back({ blk.segmentId, blk.feedTopDip, blk.heightDip });
        }
        const ui::CaptionScrollAnchor scrollAnchor = state.captureScrollAnchor(prevMetrics);

        const bool showJump = !state.pinnedToLive && state.scrollRangeDip() > 4.0f;
        chrome = ui::computeCaptionChromeLayout(
            static_cast<float>(winWPts), static_cast<float>(winHPts),
            fontSizePt, state.locked, showJump, measure);

        renderedLines.clear();
        visualBlocks.clear();
        const auto& segs = state.displayedSnapshot.segments;
        if (segs.empty()) {
            state.reconcileFeedScroll({}, 0.0f, chrome.bodyViewportDip.height(), scrollAnchor, true);
            return;
        }

        const ui::ThemePalette pal = ui::getThemePalette(dark);
        const CaptionDisplayMode mode = state.displayedSnapshot.displayMode;
        const float textMaxW = std::max(120.0f, chrome.bodyViewportDip.width());
        const float bodyH = std::max(32.0f, chrome.bodyViewportDip.height());
        const int clampedFontPt = ui::clampCaptionFontSizePt(fontSizePt);
        const CGFloat transSz = static_cast<CGFloat>(clampedFontPt);
        const CGFloat origSz  = std::max<CGFloat>(12.0, std::round(transSz * 0.88 * 2.0) * 0.5);
        const float transMix = std::clamp(1.0f - state.backdropMix, 0.0f, 1.0f);
        const int transMixBucket = static_cast<int>(std::lround(transMix * 32.0f));
        const uint32_t styleKey = packTransStyleKey(transStyle);
        const uint64_t curGen = ++layoutBuildGen;

        // O(1) per-segment TextKit layout cache: focus dimming is applied via CGContextSetAlpha
        // in `drawRect:`, so historical segments reuse cached NSTextStorage/NSLayoutManager!
        auto buildLine = [&](uint64_t segId,
                             const std::string& trimmedText,
                             size_t leadingTrimBytes,
                             bool isTrans,
                             bool singlePrimary) -> int {
            if (trimmedText.empty()) return -1;

            const uint64_t cacheKey = (segId << 1u) | (isTrans ? 1u : 0u);
            auto it = lineLayoutCache.find(cacheKey);
            if (it != lineLayoutCache.end() &&
                it->second.layoutManager &&
                it->second.container &&
                it->second.utf8 == trimmedText &&
                std::fabs(it->second.maxW - textMaxW) < 0.25f &&
                it->second.fontPt == clampedFontPt &&
                it->second.dark == dark &&
                it->second.singlePrimary == singlePrimary &&
                it->second.transMixBucket == transMixBucket &&
                it->second.styleKey == styleKey) {
                it->second.usedGen = curGen;
                MacCaptionLineLayout item;
                item.segmentId = segId;
                item.isTranslation = isTrans;
                item.leadingTrimBytes = leadingTrimBytes;
                item.utf8 = it->second.utf8;
                item.u16 = it->second.u16;
                item.u16ToU8 = it->second.u16ToU8;
                item.storage = it->second.storage;
                item.layoutManager = it->second.layoutManager;
                item.container = it->second.container;
                item.contentWidthDip = it->second.contentWidthDip;
                item.rectDip = { chrome.bodyViewportDip.left, 0.0f, chrome.bodyViewportDip.left + textMaxW, it->second.heightDip };
                const int idx = static_cast<int>(renderedLines.size());
                renderedLines.push_back(std::move(item));
                return idx;
            }

            MacCachedLineLayout fresh;
            fresh.utf8 = trimmedText;
            fresh.maxW = textMaxW;
            fresh.fontPt = clampedFontPt;
            fresh.dark = dark;
            fresh.singlePrimary = singlePrimary;
            fresh.transMixBucket = transMixBucket;
            fresh.styleKey = styleKey;
            fresh.usedGen = curGen;
            fresh.u16 = ui::utf8ToUtf16WithOffsets(fresh.utf8, &fresh.u16ToU8);
            if (fresh.u16.empty()) return -1;

            NSString* ns = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(fresh.u16.data())
                                                   length:fresh.u16.size()];
            if (!ns || ns.length == 0) return -1;

            const bool primary = (isTrans || singlePrimary);
            NSFont* font = primary ? macui::uiFont(transSz, NSFontWeightSemibold)
                                   : macui::uiFont(origSz, NSFontWeightRegular);
            NSColor* cardCol = primary ? macui::toNsColor(pal.textPrimary)
                                       : macui::toNsColor(pal.textSecondary, 0.90f);
            NSColor* cinemaCol = [NSColor colorWithSRGBRed:transStyle.textColor.r
                                                     green:transStyle.textColor.g
                                                      blue:transStyle.textColor.b
                                                     alpha:1.0];
            const float effTransMix = static_cast<float>(transMixBucket) / 32.0f;
            NSColor* col = (effTransMix > 0.02f)
                ? ([cardCol blendedColorWithFraction:effTransMix ofColor:cinemaCol] ?: cinemaCol)
                : cardCol;

            NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
            ps.lineSpacing = 2.2;
            ps.lineBreakMode = NSLineBreakByWordWrapping;

            NSMutableDictionary* attrs = [@{
                NSFontAttributeName : font,
                NSForegroundColorAttributeName : col,
                NSParagraphStyleAttributeName : ps
            } mutableCopy];
            if (effTransMix > 0.02f) {
                if (transStyle.drawOutline) {
                    attrs[NSStrokeColorAttributeName] = [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:(0.95 * effTransMix)];
                    attrs[NSStrokeWidthAttributeName] = @(-3.0 * effTransMix);
                }
                if (transStyle.drawShadow) {
                    NSShadow* sh = [[NSShadow alloc] init];
                    sh.shadowColor = [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:((transStyle.drawOutline ? 0.70 : 0.88) * effTransMix)];
                    sh.shadowOffset = NSMakeSize(0.0, -1.6);
                    sh.shadowBlurRadius = transStyle.drawOutline ? 2.0 : 2.6;
                    attrs[NSShadowAttributeName] = sh;
                }
            }

            fresh.storage = [[NSTextStorage alloc] initWithString:ns attributes:attrs];
            fresh.layoutManager = [[NSLayoutManager alloc] init];
            fresh.container = [[NSTextContainer alloc] initWithContainerSize:NSMakeSize(textMaxW, 2000.0)];
            fresh.container.lineFragmentPadding = 0.0;
            [fresh.layoutManager addTextContainer:fresh.container];
            [fresh.storage addLayoutManager:fresh.layoutManager];
            (void)[fresh.layoutManager glyphRangeForTextContainer:fresh.container];
            NSRect used = [fresh.layoutManager usedRectForTextContainer:fresh.container];
            fresh.heightDip = std::max(14.0f, static_cast<float>(std::ceil(used.size.height)));
            fresh.contentWidthDip = std::min(textMaxW, std::max(16.0f, static_cast<float>(std::ceil(used.size.width))));

            MacCaptionLineLayout item;
            item.segmentId = segId;
            item.isTranslation = isTrans;
            item.leadingTrimBytes = leadingTrimBytes;
            item.utf8 = fresh.utf8;
            item.u16 = fresh.u16;
            item.u16ToU8 = fresh.u16ToU8;
            item.storage = fresh.storage;
            item.layoutManager = fresh.layoutManager;
            item.container = fresh.container;
            item.contentWidthDip = fresh.contentWidthDip;
            item.rectDip = { chrome.bodyViewportDip.left, 0.0f, chrome.bodyViewportDip.left + textMaxW, fresh.heightDip };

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
        if (viewportOnly && state.pinnedToLive && segs.size() > startIdx + 10) {
            std::vector<MacCaptionVisualBlock> revBlocks;
            float accumH = 0.0f;
            const float needH = bodyH + 72.0f;
            for (size_t i = segs.size(); i > startIdx; --i) {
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
                        break;
                    }
                }
            }
            for (size_t i = lo; i < hi; ++i) {
                MacCaptionVisualBlock blk;
                if (!makeBlockForSeg(i, blk)) continue;
                blk.feedTopDip = y;
                blk.topDip = y;
                visualBlocks.push_back(blk);
                y += blk.heightDip + ui::kCaptionSegmentBlockGapDip;
            }
        }

        const float totalFeedH = (y > ui::kCaptionFeedTopPadDip) ? (y - 5.0f) : 0.0f;
        if (!viewportOnly && lineLayoutCache.size() > renderedLines.size() + 32) {
            for (auto it = lineLayoutCache.begin(); it != lineLayoutCache.end(); ) {
                if (it->second.usedGen != curGen) it = lineLayoutCache.erase(it);
                else ++it;
            }
        }

        std::vector<ui::CaptionFeedBlockMetric> newMetrics;
        newMetrics.reserve(visualBlocks.size());
        for (const auto& blk : visualBlocks) {
            newMetrics.push_back({ blk.segmentId, blk.feedTopDip, blk.heightDip });
        }
        state.reconcileFeedScroll(newMetrics, totalFeedH, bodyH, scrollAnchor, snapScrollImmediate);

        const float baseY = chrome.bodyViewportDip.top - state.effectiveScrollY(2.0f);
        for (auto& blk : visualBlocks) {
            float cy = baseY + blk.feedTopDip;
            if (blk.origLineIdx >= 0) {
                auto& rl = renderedLines[static_cast<size_t>(blk.origLineIdx)];
                const float h = rl.rectDip.height();
                rl.rectDip.top = cy;
                rl.rectDip.bottom = cy + h;
                cy += h;
            }
            if (blk.transLineIdx >= 0) {
                if (blk.origLineIdx >= 0) cy += ui::kCaptionSegmentLineGapDip;
                auto& rl = renderedLines[static_cast<size_t>(blk.transLineIdx)];
                const float h = rl.rectDip.height();
                rl.rectDip.top = cy;
                rl.rectDip.bottom = cy + h;
            }
            blk.topDip = baseY + blk.feedTopDip;
        }

        const bool nowJump = !state.pinnedToLive && state.scrollRangeDip() > 4.0f;
        if (nowJump != showJump) {
            chrome = ui::computeCaptionChromeLayout(
                static_cast<float>(winWPts), static_cast<float>(winHPts),
                fontSizePt, state.locked, nowJump, measure);
        }
    }

    MacDragKind hitTestResizeDip(float xDip, float yDip) const {
        return ui::hitTestCaptionResizeGripDip(
            xDip, yDip, static_cast<float>(winWPts), static_cast<float>(winHPts), state.locked);
    }

    void handleControlClick(ui::CaptionControlHit ctrl) {
        auto repaintImmediate = [&]() {
            rebuildLayouts(false, state.pinnedToLive);
            [contentView setNeedsDisplay:YES];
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
                state.setTransparent(nextTrans);
                syncTopmostPolicy();
                ensureAnimTimer();
                syncMeterTimer();
                [contentView setNeedsDisplay:YES];
                if (cbs.onToggleTransparent) cbs.onToggleTransparent(nextTrans);
                break;
            }
            case ui::CaptionControlHit::LockToggle:
                state.toolbarHoldUntilMs = 0;
                setLocked(!state.locked);
                break;
            case ui::CaptionControlHit::LivePauseToggle: {
                const bool nextP = !state.displayedSnapshot.paused;
                state.displayedSnapshot.paused = nextP;
                state.liveSnapshot.paused = nextP;
                if (nextP) state.liveMeterSmoothed = 0.0f;
                syncMeterTimer();
                repaintImmediate();
                if (cbs.onTogglePause) cbs.onTogglePause(nextP);
                break;
            }
            case ui::CaptionControlHit::SourceSystemToggle:
            case ui::CaptionControlHit::SourceMicToggle: {
                const bool toggleMic = (ctrl == ui::CaptionControlHit::SourceMicToggle);
                const auto nextSrc = ui::toggleCaptionAudioSource(state.displayedSnapshot.source, toggleMic);
                state.displayedSnapshot.source = nextSrc;
                state.liveSnapshot.source = nextSrc;
                repaintImmediate();
                if (cbs.onChangeSource) cbs.onChangeSource(nextSrc);
                break;
            }
            case ui::CaptionControlHit::ModeOrig:
                state.displayedSnapshot.displayMode = CaptionDisplayMode::OriginalOnly;
                state.liveSnapshot.displayMode = CaptionDisplayMode::OriginalOnly;
                repaintImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::OriginalOnly);
                break;
            case ui::CaptionControlHit::ModeTrans:
                state.displayedSnapshot.displayMode = CaptionDisplayMode::TranslationOnly;
                state.liveSnapshot.displayMode = CaptionDisplayMode::TranslationOnly;
                repaintImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::TranslationOnly);
                break;
            case ui::CaptionControlHit::ModeBilingual:
                state.displayedSnapshot.displayMode = CaptionDisplayMode::Bilingual;
                state.liveSnapshot.displayMode = CaptionDisplayMode::Bilingual;
                repaintImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::Bilingual);
                break;
            case ui::CaptionControlHit::JumpLivePill:
                state.pinnedToLive = true;
                state.targetScrollY = state.maxScrollY;
                rebuildLayouts(false, false);
                ensureAnimTimer();
                [contentView setNeedsDisplay:YES];
                break;
            default:
                break;
        }
    }

    void setLocked(bool newLocked) {
        if (state.locked == newLocked) return;
        state.locked = newLocked;
        state.unlockZoneHovered = false;
        state.unlockPillHovered = false;
        state.unlockReveal = 0.0f;
        hoveredControl = pressedControl = ui::CaptionControlHit::None;
        hoverResize = MacDragKind::None;
        if (panel) panel.ignoresMouseEvents = state.locked ? YES : NO;
        syncTopmostPolicy();
        [lockHoverTimer invalidate];
        lockHoverTimer = nil;
        if (state.locked && visible && !minimized) {
            Impl* raw = this;
            lockHoverTimer = [NSTimer timerWithTimeInterval:0.09 repeats:YES block:^(NSTimer*) {
                if (!raw->visible || !raw->state.locked || !raw->panel) return;
                PointI q = macui::appKitPointToQuartz([NSEvent mouseLocation]);
                float lx = static_cast<float>(q.x - raw->winLeftPts);
                float ly = static_cast<float>(q.y - raw->winTopPts);
                bool overZone = raw->chrome.unlockRevealZoneDip.contains(lx, ly);
                bool overPill = raw->chrome.unlockPillDip.contains(lx, ly);
                bool changed = false;
                if (overPill != raw->state.unlockPillHovered) {
                    raw->state.unlockPillHovered = overPill;
                    raw->panel.ignoresMouseEvents = overPill ? NO : YES;
                    raw->hoveredControl = overPill ? ui::CaptionControlHit::LockToggle : ui::CaptionControlHit::None;
                    changed = true;
                }
                if (overZone != raw->state.unlockZoneHovered) {
                    raw->state.unlockZoneHovered = overZone;
                    changed = true;
                }
                if (changed) {
                    raw->ensureAnimTimer();
                    [raw->contentView setNeedsDisplay:YES];
                }
            }];
            lockHoverTimer.tolerance = 0.025;
            [[NSRunLoop mainRunLoop] addTimer:lockHoverTimer forMode:NSRunLoopCommonModes];
        }
        rebuildLayouts(false, false);
        syncPanelBackdropProperties();
        ensureAnimTimer();
        syncMeterTimer();
        [contentView setNeedsDisplay:YES];
    }

    bool needsIdleMeterTimer() const {
        if (!visible || minimized) return false;
        if (state.toolbarHoldUntilMs != 0) return true;
        const bool liveUnpaused = state.isSessionLiveUnpaused();
        if (state.textAnim.hasPendingCursorHold(liveUnpaused)) return true;
        if (state.displayedSnapshot.active && state.isMeterVisible()) return true;
        return false;
    }

    void syncMeterTimer() {
        if (!needsIdleMeterTimer()) {
            if (meterTimer) {
                [meterTimer invalidate];
                meterTimer = nil;
            }
            return;
        }
        if (meterTimer) return;
        Impl* raw = this;
        meterTimer = [NSTimer timerWithTimeInterval:0.08 repeats:YES block:^(NSTimer*) {
            if (!raw->visible) {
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
            // Never wake repaints for an audio meter that is hidden (Locked or unhovered Transparent mode).
            // While idle, also let finite post-speech caret holds expire and kick off the smooth fade-out.
            if (raw->animPacer.isRunning()) return;
            const bool liveUnpaused = raw->state.isSessionLiveUnpaused();
            if (raw->state.textAnim.hasPendingCursorHold(liveUnpaused)) {
                raw->state.textAnim.tick(0.08f, liveUnpaused, nullptr);
                if (raw->state.textAnim.needsContinuousVSync(liveUnpaused)) {
                    raw->ensureAnimTimer();
                    return;
                }
            }
            if (!raw->state.displayedSnapshot.active || !raw->state.isMeterVisible()) {
                raw->syncMeterTimer();
                return;
            }
            const float rawMeter = raw->cbs.queryLiveMeter
                ? raw->cbs.queryLiveMeter()
                : 0.0f;
            if (raw->state.stepIdleMeter(0.08f, rawMeter)) {
                [raw->contentView setNeedsDisplay:YES];
            }
        }];
        meterTimer.tolerance = 0.025;
        [[NSRunLoop mainRunLoop] addTimer:meterTimer forMode:NSRunLoopCommonModes];
    }

    void tickAnimation() {
        if (!visible || minimized) {
            animPacer.stop();
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - lastAnimTick).count(), 0.0005f, 0.05f);
        lastAnimTick = now;

        const float prevTransBucket = std::round((1.0f - state.backdropMix) * 32.0f);
        const uint64_t nowMs = platform::monotonicMs();
        const bool sampleMeter = !isActivelyResizing();
        const float rawMeter = (sampleMeter && state.displayedSnapshot.active && cbs.queryLiveMeter)
            ? cbs.queryLiveMeter()
            : state.displayedSnapshot.meterLevel;

        bool keep = false;
        bool chromeMoving = false;
        bool visualDirty = false;
        if (state.stepChromeAndMeter(dt, nowMs, sampleMeter, rawMeter, chromeMoving, visualDirty)) {
            keep = true;
        }
        const float nextTransBucket = std::round((1.0f - state.backdropMix) * 32.0f);
        if (prevTransBucket != nextTransBucket) {
            layoutDirty = true;
        }

        const bool liveUnpaused = state.isSessionLiveUnpaused();
        if (state.textAnim.tick(dt, liveUnpaused, &visualDirty)) {
            layoutDirty = true;
            visualDirty = true;
        }
        if (state.textAnim.needsContinuousVSync(liveUnpaused)) {
            keep = true;
        }

        if (layoutDirty) {
            rebuildLayouts(isActivelyResizing(), false);
            visualDirty = true;
        }

        if (state.stepScroll(dt)) {
            visualDirty = true;
        }
        if (state.isScrollMoving()) {
            keep = true;
        }

        syncPanelBackdropProperties();
        if (visualDirty) {
            [contentView setNeedsDisplay:YES];
        }
        if (!keep) {
            animPacer.stop();
            syncMeterTimer();
        }
    }

    void ensureAnimTimer() {
        if (!visible || minimized || animPacer.isRunning()) return;
        lastAnimTick = std::chrono::steady_clock::now();
        Impl* raw = this;
        animPacer.start(panel, [raw]() { raw->tickAnimation(); });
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

            animPacer.stop();
            [meterTimer invalidate];
            meterTimer = nil;
            [lockHoverTimer invalidate];
            lockHoverTimer = nil;

            state.displayedSnapshot.paused = state.liveSnapshot.paused = true;
            state.liveMeterSmoothed = 0.0f;
            if (cbs.onTogglePause) cbs.onTogglePause(true);
            return;
        }

        state.displayedSnapshot.paused = state.liveSnapshot.paused = false;
        if (cbs.onTogglePause) cbs.onTogglePause(false);

        syncTopmostPolicy();
        applyPanelQuartzRect(true);
        if (state.locked) {
            bool prev = state.locked;
            state.locked = false;
            setLocked(prev);
        }
        rebuildLayouts(false, state.pinnedToLive);
        [contentView setNeedsDisplay:YES];
        syncMeterTimer();
        ensureAnimTimer();
    }
};

} // namespace hoverdict

@implementation HoverDictCaptionPanelWindow
- (BOOL)canBecomeKeyWindow { return !self.ignoresMouseEvents; }
- (BOOL)canBecomeMainWindow { return !self.ignoresMouseEvents; }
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
    _owner->ensureAnimTimer();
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
    _owner->ensureAnimTimer();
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
            if (@available(macOS 15.0, *)) {
                [[NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionTopLeft
                                            inDirections:NSCursorFrameResizeDirectionsAll] set];
            } else {
                [[NSCursor crosshairCursor] set];
            }
            return;
        case hoverdict::MacDragKind::ResizeTR:
            if (@available(macOS 15.0, *)) {
                [[NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionTopRight
                                            inDirections:NSCursorFrameResizeDirectionsAll] set];
            } else {
                [[NSCursor crosshairCursor] set];
            }
            return;
        case hoverdict::MacDragKind::ResizeBL:
            if (@available(macOS 15.0, *)) {
                [[NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionBottomLeft
                                            inDirections:NSCursorFrameResizeDirectionsAll] set];
            } else {
                [[NSCursor crosshairCursor] set];
            }
            return;
        case hoverdict::MacDragKind::ResizeBR:
            if (@available(macOS 15.0, *)) {
                [[NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionBottomRight
                                            inDirections:NSCursorFrameResizeDirectionsAll] set];
            } else {
                [[NSCursor crosshairCursor] set];
            }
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
                 _owner->state.mouseInside || _owner->state.toolbarReveal > 0.25f;
    auto ctrl = hoverdict::ui::hitTestCaptionControls(
        _owner->chrome, static_cast<float>(pt.x), static_cast<float>(pt.y), _owner->state.locked, tbVis);
    auto rsz = (ctrl == hoverdict::ui::CaptionControlHit::None)
        ? _owner->hitTestResizeDip(static_cast<float>(pt.x), static_cast<float>(pt.y))
        : hoverdict::MacDragKind::None;
    [self applyCursorForControl:ctrl resize:rsz];
    if (ctrl != _owner->hoveredControl || rsz != _owner->hoverResize) {
        _owner->hoveredControl = ctrl;
        _owner->hoverResize = rsz;
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseDown:(NSEvent*)event {
    if (!_owner) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    bool tbVis = _owner->state.locked || !_owner->state.transparentMode ||
                 _owner->state.mouseInside || _owner->state.toolbarReveal > 0.25f;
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
            [self setNeedsDisplay:YES];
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
                     _owner->state.mouseInside || _owner->state.toolbarReveal > 0.25f;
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
            _owner->rebuildLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/_owner->state.pinnedToLive);
            [self setNeedsDisplay:YES];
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
                [self setNeedsDisplay:YES];
                if (_owner->cbs.onChangeFontSize) _owner->cbs.onChangeFontSize(nextPt);
            }
        }
        return;
    }
    if (_owner->state.scrollRangeDip() <= 1.0f) return;
    const float dy = static_cast<float>(event.hasPreciseScrollingDeltas ? event.scrollingDeltaY : event.scrollingDeltaY * 14.0);
    if (_owner->state.applyWheelDeltaDip(dy)) {
        _owner->rebuildLayouts(false, false);
    }
    _owner->ensureAnimTimer();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (!_owner) return;
    _owner->ensureLayoutsUpToDate();
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    if (!ctx) return;

    const float bm = std::clamp(_owner->state.backdropMix, 0.0f, 1.0f);
    const float transMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
    const auto pal = hoverdict::ui::getThemePalette((_owner->state.transparentMode && transMix > 0.2f) ? true : _owner->dark);

    const float paneGlass = _owner->state.locked ? 0.0f : std::clamp(_owner->state.glassMix, 0.0f, 1.0f);
    if (paneGlass > 0.01f) {
        hoverdict::macui::fillRoundedRect(ctx, self.bounds, 13.0,
            hoverdict::ui::RgbaColor{ 0.82f, 0.90f, 1.0f, 0.18f }, paneGlass);
        CGRect topCrown = CGRectMake(1.0, 1.0, self.bounds.size.width - 2.0,
                                     std::min<CGFloat>(self.bounds.size.height - 2.0, 34.0));
        hoverdict::macui::fillRoundedRect(ctx, topCrown, 11.5,
            hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.16f }, paneGlass);
    }
    if (bm > 0.01f) {
        hoverdict::macui::fillRoundedRect(ctx, self.bounds, 13.0,
            _owner->dark ? hoverdict::ui::RgbaColor{ 0.06f, 0.07f, 0.10f, 0.88f }
                         : hoverdict::ui::RgbaColor{ 0.96f, 0.97f, 0.99f, 0.94f },
            bm);
        hoverdict::macui::strokeRoundedRect(ctx, CGRectInset(self.bounds, 0.5, 0.5), 12.5, 1.0, pal.surfaceBorder, bm);
    }

    auto toCg = [](const hoverdict::RectF& r) { return CGRectMake(r.left, r.top, r.width(), r.height()); };
    NSFont* tbFont = hoverdict::macui::uiFont(11.5, NSFontWeightMedium);
    auto drawPillText = [&](const hoverdict::RectF& r, const std::string& s, NSColor* col, CGFloat leftInset = 0.0) {
        if (s.empty()) return;
        NSString* ns = hoverdict::macui::nsFromUtf8(s);
        NSDictionary* attrs = @{ NSFontAttributeName : tbFont, NSForegroundColorAttributeName : col };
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
    };

    const bool paused = _owner->state.displayedSnapshot.paused;
    const hoverdict::ui::RgbaColor liveCol = paused
        ? pal.warning
        : hoverdict::ui::RgbaColor{ 0.95f, 0.30f, 0.32f, 1.0f };
    const float unhoveredBase = _owner->state.locked
        ? (0.85f * (1.0f - std::clamp(_owner->state.unlockReveal, 0.0f, 1.0f)))
        : std::max(0.0f, 1.0f - _owner->state.toolbarReveal * 1.35f);
    const float unhoveredAlpha = paused ? unhoveredBase : (unhoveredBase * bm);

    if (unhoveredAlpha > 0.02f) {
        if (paused) {
            const float pw = 18.0f + _owner->measure.pausedTextW + 8.0f;
            const hoverdict::RectF pr{ 12.0f, 7.0f, 12.0f + pw, 25.0f };
            const hoverdict::ui::RgbaColor pBg = (transMix > 0.3f)
                ? hoverdict::ui::RgbaColor{ 0.07f, 0.09f, 0.13f, 0.88f }
                : pal.warning.withAlpha(0.16f);
            hoverdict::macui::fillRoundedRect(ctx, toCg(pr), 5.0, pBg, unhoveredAlpha);
            hoverdict::macui::strokeRoundedRect(ctx, toCg(pr), 5.0, 0.95, pal.warning,
                                                (transMix > 0.3f ? 0.82f : 0.56f) * unhoveredAlpha);
            const hoverdict::ui::RgbaColor pFg = (transMix > 0.3f)
                ? hoverdict::ui::RgbaColor{ 1.0f, 0.82f, 0.32f, 1.0f }
                : pal.warning;
            const float pFgA = std::min(1.0f, 0.96f * (transMix > 0.3f ? 1.0f : unhoveredAlpha));
            hoverdict::macui::fillRoundedRect(ctx, CGRectMake(pr.left + 5.7, (pr.top + pr.bottom) * 0.5 - 2.8, 5.6, 5.6),
                                              2.8, pFg, pFgA);
            drawPillText(pr, _owner->labels.pausedBadge, hoverdict::macui::toNsColor(pFg, pFgA), 16.0);
        } else {
            hoverdict::macui::fillRoundedRect(ctx, CGRectMake(12.8, 10.3, 10.4, 10.4), 5.2, liveCol, 0.22f * unhoveredAlpha);
            hoverdict::macui::fillRoundedRect(ctx, CGRectMake(14.9, 12.4, 6.2, 6.2), 3.1, liveCol, 0.90f * unhoveredAlpha);
            hoverdict::drawMacThreeBarMeter(ctx, 26.0f, 15.5f, _owner->state.liveMeterSmoothed, false,
                                            pal.accentText, pal.textMuted, 0.78f * unhoveredAlpha);
        }
    }

    if (_owner->state.locked) {
        if (_owner->state.unlockReveal > 0.01f) {
            const float ua = std::clamp(_owner->state.unlockReveal, 0.0f, 1.0f);
            const bool darkPill = _owner->state.transparentMode || _owner->dark;
            const hoverdict::ui::RgbaColor bgCol = darkPill
                ? hoverdict::ui::RgbaColor{ 0.07f, 0.09f, 0.13f, _owner->state.unlockPillHovered ? 0.96f : 0.90f }
                : (_owner->state.unlockPillHovered ? pal.controlHover : pal.controlBg);
            const hoverdict::ui::RgbaColor bdCol = darkPill
                ? (_owner->state.unlockPillHovered ? hoverdict::ui::RgbaColor{ 0.38f, 0.68f, 1.0f, 0.96f }
                                                   : hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.32f })
                : (_owner->state.unlockPillHovered ? pal.accentBorder : pal.surfaceBorder);
            const hoverdict::ui::RgbaColor fgCol = darkPill
                ? hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 1.0f }
                : pal.textPrimary;
            const auto& ur = _owner->chrome.unlockPillDip;
            hoverdict::macui::fillRoundedRect(ctx, toCg(ur), 6.0, bgCol, ua);
            hoverdict::macui::strokeRoundedRect(ctx, toCg(ur), 6.0, 1.0, bdCol, ua);
            hoverdict::drawMacLockPadlockIcon(ctx, ur.left + 12.0f, (ur.top + ur.bottom) * 0.5f, true, fgCol, ua);
            drawPillText({ ur.left + 21.0f, ur.top, ur.right - 6.0f, ur.bottom },
                         _owner->labels.unlockTip, hoverdict::macui::toNsColor(fgCol, ua), 1.0);
        }
    } else if (_owner->state.toolbarReveal > 0.02f) {
        const float ta = _owner->state.toolbarReveal;
        const float glassHover = paneGlass * transMix;
        const auto darkPal = hoverdict::ui::getThemePalette(true);
        if (glassHover > 0.02f) {
            hoverdict::macui::strokeRoundedRect(ctx, CGRectInset(self.bounds, 0.5, 0.5), 12.5, 1.4,
                hoverdict::ui::RgbaColor{ 0.05f, 0.09f, 0.16f, 0.28f }, glassHover);
            hoverdict::macui::strokeRoundedRect(ctx, CGRectInset(self.bounds, 1.2, 1.2), 11.8, 1.2,
                hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.72f }, glassHover);
            hoverdict::macui::strokeRoundedRect(ctx, CGRectInset(self.bounds, 2.2, 2.2), 10.8, 0.8,
                hoverdict::ui::RgbaColor{ 0.85f, 0.94f, 1.0f, 0.34f }, glassHover);
            auto drawGlassCap = [&](CGFloat x0, CGFloat x1) {
                CGRect r = CGRectMake(x0, 3.0, std::max<CGFloat>(16.0, x1 - x0), 28.0);
                hoverdict::macui::fillRoundedRect(ctx, r, 9.5,
                    hoverdict::ui::RgbaColor{ 0.08f, 0.13f, 0.21f, 0.44f }, glassHover);
                hoverdict::macui::fillRoundedRect(ctx, CGRectMake(x0 + 1.0, 3.6, std::max<CGFloat>(14.0, x1 - x0 - 2.0), 12.5), 8.5,
                    hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.18f }, glassHover);
                hoverdict::macui::strokeRoundedRect(ctx, r, 9.5, 0.95,
                    hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.48f }, glassHover);
            };
            drawGlassCap(std::max<CGFloat>(4.0, _owner->chrome.lockBtnDip.left - 4.5), _owner->chrome.meterSlotDip.right + 4.5);
            drawGlassCap(_owner->chrome.sourceSystemDip.left - 4.5,
                         std::min<CGFloat>(self.bounds.size.width - 4.0, _owner->chrome.closeBtnDip.right + 4.5));
        }

        const float gm = glassHover;
        auto mixUi = [&](const hoverdict::ui::RgbaColor& cardC, float cardA, const hoverdict::ui::RgbaColor& glassC) {
            return hoverdict::lerpRgba(cardC.withAlpha(cardA * ta), glassC.withAlpha(glassC.a * ta), gm);
        };
        const auto cPillBg   = mixUi(pal.controlBg, 0.88f, { 1.0f, 1.0f, 1.0f, 0.09f });
        const auto cPillHov  = mixUi(pal.controlHover, 0.98f, { 1.0f, 1.0f, 1.0f, 0.20f });
        const auto cPillBd   = mixUi(pal.surfaceBorder, 0.92f, { 1.0f, 1.0f, 1.0f, 0.18f });
        const auto cPriFg    = mixUi(pal.textPrimary, 1.0f, { 1.0f, 1.0f, 1.0f, 1.0f });
        const auto cSecFg    = mixUi(pal.textSecondary, 0.86f, { 0.88f, 0.93f, 0.99f, 0.86f });
        const auto cAccBg    = mixUi(pal.segActiveBg, 0.98f, { 0.22f, 0.74f, 0.97f, 0.30f });
        const auto cAccBd    = mixUi(pal.segActiveBorder, 0.96f, { 0.49f, 0.84f, 1.0f, 0.72f });
        const auto cAccFg    = mixUi(pal.accentText, 1.0f, { 0.55f, 0.88f, 1.0f, 1.0f });
        const auto cWarnBg   = mixUi(pal.warning, 0.22f, darkPal.warning.withAlpha(0.28f));
        const auto cWarnBd   = mixUi(pal.warning, 0.62f, darkPal.warning.withAlpha(0.78f));
        const auto cWarnFg   = mixUi(pal.warning, 1.0f, { 1.0f, 0.84f, 0.34f, 1.0f });
        const auto cMeterAct = mixUi(pal.accentText, 1.0f, { 0.49f, 0.84f, 1.0f, 1.0f });
        const auto cMeterDim = mixUi(pal.textMuted, 0.42f, { 1.0f, 1.0f, 1.0f, 0.36f });

        auto drawBtnShell = [&](const hoverdict::RectF& r, hoverdict::ui::CaptionControlHit id,
                                bool accentActive = false, bool warnActive = false) {
            const bool hov = (_owner->hoveredControl == id);
            if (warnActive) {
                hoverdict::macui::fillRoundedRect(ctx, toCg(r), 6.0, hov ? cPillHov : cWarnBg);
                hoverdict::macui::strokeRoundedRect(ctx, toCg(r), 6.0, 0.9, cWarnBd);
            } else if (accentActive) {
                hoverdict::macui::fillRoundedRect(ctx, toCg(r), 6.0, cAccBg);
                hoverdict::macui::strokeRoundedRect(ctx, toCg(r), 6.0, 0.9, cAccBd);
            } else {
                hoverdict::macui::fillRoundedRect(ctx, toCg(r), 6.0, hov ? cPillHov : cPillBg);
                hoverdict::macui::strokeRoundedRect(ctx, toCg(r), 6.0, 0.8, cPillBd);
            }
        };

        const float midY = (_owner->chrome.pauseBtnDip.top + _owner->chrome.pauseBtnDip.bottom) * 0.5f;
        drawBtnShell(_owner->chrome.pauseBtnDip, hoverdict::ui::CaptionControlHit::LivePauseToggle, false, paused);
        hoverdict::drawMacPausePlayIcon(ctx, (_owner->chrome.pauseBtnDip.left + _owner->chrome.pauseBtnDip.right) * 0.5f,
                                        midY, paused, paused ? cWarnFg : cPriFg);

        hoverdict::drawMacThreeBarMeter(ctx, _owner->chrome.meterSlotDip.left + 2.0f, midY,
                                        _owner->state.liveMeterSmoothed, paused, cMeterAct, cMeterDim, 1.0f);

        const bool sysOn = (_owner->state.displayedSnapshot.source == hoverdict::AudioCaptureSource::System ||
                            _owner->state.displayedSnapshot.source == hoverdict::AudioCaptureSource::Both);
        const bool micOn = (_owner->state.displayedSnapshot.source == hoverdict::AudioCaptureSource::Microphone ||
                            _owner->state.displayedSnapshot.source == hoverdict::AudioCaptureSource::Both);

        drawBtnShell(_owner->chrome.sourceSystemDip, hoverdict::ui::CaptionControlHit::SourceSystemToggle, sysOn);
        if (_owner->chrome.compactSourceIcons) {
            hoverdict::drawMacSpeakerIcon(ctx, (_owner->chrome.sourceSystemDip.left + _owner->chrome.sourceSystemDip.right) * 0.5f,
                                          midY, sysOn ? cAccFg : cSecFg);
        } else {
            hoverdict::drawMacSpeakerIcon(ctx, _owner->chrome.sourceSystemDip.left + 11.5f, midY, sysOn ? cAccFg : cSecFg);
            drawPillText(_owner->chrome.sourceSystemDip, _owner->labels.sourceSystem,
                         hoverdict::macui::toNsColor(sysOn ? cPriFg : cSecFg), 20.0);
        }

        drawBtnShell(_owner->chrome.sourceMicDip, hoverdict::ui::CaptionControlHit::SourceMicToggle, micOn);
        if (_owner->chrome.compactSourceIcons) {
            hoverdict::drawMacMicIcon(ctx, (_owner->chrome.sourceMicDip.left + _owner->chrome.sourceMicDip.right) * 0.5f,
                                      midY, micOn ? cAccFg : cSecFg);
        } else {
            hoverdict::drawMacMicIcon(ctx, _owner->chrome.sourceMicDip.left + 11.0f, midY, micOn ? cAccFg : cSecFg);
            drawPillText(_owner->chrome.sourceMicDip, _owner->labels.sourceMic,
                         hoverdict::macui::toNsColor(micOn ? cPriFg : cSecFg), 19.5);
        }

        hoverdict::macui::fillRoundedRect(ctx, toCg(_owner->chrome.modeTrackDip), 6.0, cPillBg);
        hoverdict::macui::strokeRoundedRect(ctx, toCg(_owner->chrome.modeTrackDip), 6.0, 0.8, cPillBd);
        auto drawMode = [&](const hoverdict::RectF& r, hoverdict::CaptionDisplayMode m,
                            hoverdict::ui::CaptionControlHit id, const std::string& lbl) {
            const bool act = (_owner->state.displayedSnapshot.displayMode == m);
            const bool hov = (_owner->hoveredControl == id);
            if (act || hov) {
                hoverdict::macui::fillRoundedRect(ctx, toCg(r), 4.6, act ? cAccBg : cPillHov);
                if (act) hoverdict::macui::strokeRoundedRect(ctx, toCg(r), 4.6, 0.8, cAccBd);
            }
            drawPillText(r, lbl, hoverdict::macui::toNsColor(act ? cPriFg : cSecFg));
        };
        drawMode(_owner->chrome.modeOrigDip, hoverdict::CaptionDisplayMode::OriginalOnly, hoverdict::ui::CaptionControlHit::ModeOrig, _owner->labels.modeOrig);
        drawMode(_owner->chrome.modeTransDip, hoverdict::CaptionDisplayMode::TranslationOnly, hoverdict::ui::CaptionControlHit::ModeTrans, _owner->labels.modeTrans);
        drawMode(_owner->chrome.modeBilingualDip, hoverdict::CaptionDisplayMode::Bilingual, hoverdict::ui::CaptionControlHit::ModeBilingual, _owner->labels.modeBilingual);

        drawBtnShell(_owner->chrome.transparentBtnDip, hoverdict::ui::CaptionControlHit::TransparentToggle, _owner->state.transparentMode);
        hoverdict::drawMacTransparentToggleIcon(
            ctx, (_owner->chrome.transparentBtnDip.left + _owner->chrome.transparentBtnDip.right) * 0.5f,
            midY, _owner->state.transparentMode,
            _owner->state.transparentMode ? cAccFg
                : ((_owner->hoveredControl == hoverdict::ui::CaptionControlHit::TransparentToggle) ? cPriFg : cSecFg));

        drawBtnShell(_owner->chrome.lockBtnDip, hoverdict::ui::CaptionControlHit::LockToggle);
        hoverdict::drawMacLockPadlockIcon(
            ctx, (_owner->chrome.lockBtnDip.left + _owner->chrome.lockBtnDip.right) * 0.5f, midY, false,
            (_owner->hoveredControl == hoverdict::ui::CaptionControlHit::LockToggle) ? cPriFg : cSecFg);

        const bool minHov = (_owner->hoveredControl == hoverdict::ui::CaptionControlHit::MinimizeButton);
        if (minHov) {
            hoverdict::macui::fillRoundedRect(ctx, toCg(_owner->chrome.minimizeBtnDip), 6.0, cPillHov);
        }
        hoverdict::drawMacMinimizeIcon(
            ctx, (_owner->chrome.minimizeBtnDip.left + _owner->chrome.minimizeBtnDip.right) * 0.5f, midY,
            minHov ? cPriFg : cSecFg);

        const bool closeHov = (_owner->hoveredControl == hoverdict::ui::CaptionControlHit::CloseButton);
        if (closeHov) {
            hoverdict::macui::fillRoundedRect(ctx, toCg(_owner->chrome.closeBtnDip), 6.0, pal.dangerSoft, ta);
        }
        hoverdict::drawMacCloseIcon(
            ctx, (_owner->chrome.closeBtnDip.left + _owner->chrome.closeBtnDip.right) * 0.5f, midY,
            closeHov ? pal.danger.withAlpha(ta) : cSecFg);

        // Subtle bottom-right resize grip when unlocked & hovered
        const CGFloat wDip = self.bounds.size.width;
        const CGFloat hDip = self.bounds.size.height;
        CGContextSaveGState(ctx);
        CGContextSetLineCap(ctx, kCGLineCapRound);
        if (gm > 0.02f) {
            CGContextSetRGBStrokeColor(ctx, 0.0, 0.0, 0.0, 0.34 * gm * ta);
            CGContextSetLineWidth(ctx, 1.8);
            CGContextBeginPath(ctx);
            CGContextMoveToPoint(ctx, wDip - 11.0, hDip - 3.5); CGContextAddLineToPoint(ctx, wDip - 3.5, hDip - 11.0);
            CGContextMoveToPoint(ctx, wDip - 7.5, hDip - 3.5);  CGContextAddLineToPoint(ctx, wDip - 3.5, hDip - 7.5);
            CGContextStrokePath(ctx);
        }
        const auto gripCol = mixUi(pal.textMuted, 0.38f, { 1.0f, 1.0f, 1.0f, 0.65f });
        CGContextSetRGBStrokeColor(ctx, gripCol.r, gripCol.g, gripCol.b, gripCol.a);
        CGContextSetLineWidth(ctx, 1.0);
        CGContextBeginPath(ctx);
        CGContextMoveToPoint(ctx, wDip - 11.0, hDip - 4.5); CGContextAddLineToPoint(ctx, wDip - 4.5, hDip - 11.0);
        CGContextMoveToPoint(ctx, wDip - 7.5, hDip - 4.5);  CGContextAddLineToPoint(ctx, wDip - 4.5, hDip - 7.5);
        CGContextStrokePath(ctx);
        CGContextRestoreGState(ctx);
    }

    const auto& vp = _owner->chrome.bodyViewportDip;
    const float effScrollY = _owner->state.effectiveScrollY(2.0f);
    CGContextSaveGState(ctx);
    CGContextClipToRect(ctx, toCg(vp));

    if (_owner->visualBlocks.empty()) {
        if (!_owner->state.displayedSnapshot.statusText.empty()) {
            NSString* ns = hoverdict::macui::nsFromUtf8(_owner->state.displayedSnapshot.statusText);
            NSDictionary* attrs = @{
                NSFontAttributeName : hoverdict::macui::uiFont(13.5, NSFontWeightRegular),
                NSForegroundColorAttributeName : hoverdict::macui::toNsColor(
                    _owner->state.displayedSnapshot.isErrorStatus ? pal.warning : pal.textSecondary, 0.82f)
            };
            NSSize sz = [ns sizeWithAttributes:attrs];
            [ns drawAtPoint:NSMakePoint(vp.left, std::max<CGFloat>(vp.top, vp.bottom - sz.height - 4.0)) withAttributes:attrs];
        }
    } else {
        const float baseY = vp.top - effScrollY;
        float runY = hoverdict::ui::kCaptionFeedTopPadDip;
        for (auto& blk : _owner->visualBlocks) {
            float cy = baseY + runY;
            if (blk.origLineIdx >= 0) {
                auto& rl = _owner->renderedLines[static_cast<size_t>(blk.origLineIdx)];
                float h = rl.rectDip.height();
                rl.rectDip.top = cy; rl.rectDip.bottom = cy + h;
                cy += h;
            }
            if (blk.transLineIdx >= 0) {
                if (blk.origLineIdx >= 0) cy += hoverdict::ui::kCaptionSegmentLineGapDip;
                auto& rl = _owner->renderedLines[static_cast<size_t>(blk.transLineIdx)];
                float h = rl.rectDip.height();
                rl.rectDip.top = cy; rl.rectDip.bottom = cy + h;
                cy += h;
            }
            blk.topDip = baseY + runY;
            runY += blk.heightDip + hoverdict::ui::kCaptionSegmentBlockGapDip;
        }

        const auto& srcCur = _owner->state.textAnim.sourceCursor();
        const auto& trCur = _owner->state.textAnim.translationCursor();
        const hoverdict::ui::RgbaColor srcCol = srcCur.correcting
            ? hoverdict::ui::RgbaColor{ 1.0f, 0.76f, 0.24f, 1.0f }
            : ((_owner->dark || transMix > 0.25f)
                   ? hoverdict::ui::RgbaColor{ 0.22f, 0.74f, 0.97f, 1.0f }
                   : hoverdict::ui::RgbaColor{ 0.01f, 0.52f, 0.78f, 1.0f });
        const hoverdict::ui::RgbaColor trCol = trCur.correcting
            ? hoverdict::ui::RgbaColor{ 1.0f, 0.58f, 0.24f, 1.0f }
            : ((_owner->dark || transMix > 0.25f)
                   ? hoverdict::ui::RgbaColor{ 0.20f, 0.83f, 0.60f, 1.0f }
                   : hoverdict::ui::RgbaColor{ 0.02f, 0.59f, 0.41f, 1.0f });

        for (const auto& blk : _owner->visualBlocks) {
            const float focus = _owner->state.textAnim.segmentFocusFactor(
                blk.segmentId, blk.isTail, _owner->chrome.tallFeedMode);
            const float cardSlotAlpha = 0.72f + 0.28f * focus;
            const float lineAlpha = cardSlotAlpha + (1.0f - cardSlotAlpha) * transMix;

            auto drawMacLine = [&](int lineIdx, float caretAlpha, const hoverdict::ui::RgbaColor& caretCol) {
                if (lineIdx < 0) return;
                const auto& rl = _owner->renderedLines[static_cast<size_t>(lineIdx)];
                if (!rl.layoutManager || !rl.container) return;
                float lx = rl.rectDip.left;
                float ly = rl.rectDip.top;
                const float lh = rl.rectDip.height();
                NSRange gr = [rl.layoutManager glyphRangeForTextContainer:rl.container];
                if (!rl.isTranslation) {
                    if (const auto* tr = _owner->state.textAnim.findTransferForTarget(rl.segmentId)) {
                        tr->resolveGlideOrigin(lx, ly, vp.right, effScrollY, rl.contentWidthDip, lx, ly);
                    }
                }
                if (ly + lh <= vp.top + 1.5f || ly >= vp.bottom - 1.0f) return;

                if (transMix > 0.02f && _owner->transStyle.lineStripAlpha > 0.01f) {
                    const CGFloat rightPad = (caretAlpha > 0.02f) ? 14.0 : 7.0;
                    CGRect sr = CGRectMake(lx - 7.0, ly - 1.5,
                                           std::min<CGFloat>(vp.width() + 12.0, rl.contentWidthDip + 7.0 + rightPad),
                                           lh + 3.0);
                    hoverdict::macui::fillRoundedRect(ctx, sr, 5.0,
                        hoverdict::ui::RgbaColor{ 0.02f, 0.03f, 0.05f, _owner->transStyle.lineStripAlpha * transMix }, 1.0f);
                }

                if (lineAlpha < 0.995f) {
                    CGContextSaveGState(ctx);
                    CGContextSetAlpha(ctx, lineAlpha);
                    [rl.layoutManager drawGlyphsForGlyphRange:gr atPoint:NSMakePoint(lx, ly)];
                    CGContextRestoreGState(ctx);
                } else {
                    [rl.layoutManager drawGlyphsForGlyphRange:gr atPoint:NSMakePoint(lx, ly)];
                }

                if (caretAlpha > 0.02f && gr.length > 0) {
                    NSRect lastR = [rl.layoutManager boundingRectForGlyphRange:NSMakeRange(gr.location + gr.length - 1, 1)
                                                               inTextContainer:rl.container];
                    const float ca = std::clamp(caretAlpha, 0.0f, 1.0f);
                    const float cx = std::min(lx + static_cast<float>(NSMaxX(lastR)) + 2.2f, vp.right - 3.6f);
                    const float ch = std::max(13.0f, static_cast<float>(lastR.size.height) * 0.76f);
                    const float cyTop = ly + static_cast<float>(lastR.origin.y) +
                                        std::max(1.0f, (static_cast<float>(lastR.size.height) - ch) * 0.5f);
                    if (transMix > 0.05f) {
                        hoverdict::macui::fillRoundedRect(ctx, CGRectMake(cx - 1.1, cyTop - 1.0, 4.6, ch + 2.0), 2.1,
                            hoverdict::ui::RgbaColor{ 0.0f, 0.0f, 0.0f, 0.80f * transMix }, ca);
                    }
                    hoverdict::macui::fillRoundedRect(ctx, CGRectMake(cx, cyTop, 2.4, ch), 1.2, caretCol, 0.96f * ca);
                }
            };

            const float origA = (blk.origLineIdx >= 0 && blk.segmentId == srcCur.segId) ? srcCur.alpha : 0.0f;
            float transA = (blk.transLineIdx >= 0 && blk.segmentId == trCur.segId) ? trCur.alpha : 0.0f;
            hoverdict::ui::RgbaColor effTrCol = trCol;
            if (transA <= 0.02f && blk.origLineIdx < 0 && blk.transLineIdx >= 0 &&
                blk.segmentId == srcCur.segId && srcCur.alpha > 0.02f) {
                transA = srcCur.alpha;
                effTrCol = srcCol;
            }
            drawMacLine(blk.origLineIdx, origA, srcCol);
            drawMacLine(blk.transLineIdx, transA, effTrCol);
        }
    }
    CGContextRestoreGState(ctx);

    if (!_owner->chrome.jumpLivePillDip.empty() && !_owner->state.locked) {
        hoverdict::macui::fillRoundedRect(ctx, toCg(_owner->chrome.jumpLivePillDip), 11.0, pal.accent, 0.96f);
        drawPillText(_owner->chrome.jumpLivePillDip, _owner->labels.jumpLive, [NSColor whiteColor]);
    }
}

@end

namespace hoverdict {

MacCaptionPanel::MacCaptionPanel() : impl_(std::make_unique<Impl>()) {}

MacCaptionPanel::~MacCaptionPanel() {
    hide();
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

        impl_->state.resetForShow(initialSnap, cfg.captionTransparent, platform::monotonicMs(), 2200ULL);
        impl_->state.fadeAlpha = 1.0f;
        impl_->minimized = false;
        impl_->hoveredControl = impl_->pressedControl = ui::CaptionControlHit::None;
        impl_->hoverResize = impl_->activeDrag = MacDragKind::None;
        if (impl_->panel) {
            impl_->panel.ignoresMouseEvents = NO;
            if (impl_->panel.isMiniaturized) [impl_->panel deminiaturize:nil];
        }
        impl_->updateWindowTitle();
        impl_->syncTopmostPolicy();
        impl_->syncPanelBackdropProperties();

        impl_->applyPanelQuartzRect();
        impl_->rebuildLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/true);
        impl_->visible = true;
        if (impl_->shouldKeepTopmost()) {
            [impl_->panel orderFrontRegardless];
        } else {
            [impl_->panel makeKeyAndOrderFront:nil];
        }
        [NSApp addWindowsItem:impl_->panel title:impl_->panel.title filename:NO];
        impl_->animPacer.updateWindow(impl_->panel);
        [impl_->contentView setNeedsDisplay:YES];
        impl_->syncMeterTimer();
        impl_->ensureAnimTimer();
    }
}

void MacCaptionPanel::hide() {
    @autoreleasepool {
        impl_->visible = false;
        impl_->minimized = false;
        impl_->state.resetForHide();
        impl_->layoutDirty = false;
        impl_->animPacer.stop();
        [impl_->meterTimer invalidate];
        impl_->meterTimer = nil;
        [impl_->lockHoverTimer invalidate];
        impl_->lockHoverTimer = nil;
        impl_->hoveredControl = impl_->pressedControl = ui::CaptionControlHit::None;
        impl_->hoverResize = impl_->activeDrag = MacDragKind::None;
        impl_->renderedLines.clear();
        impl_->visualBlocks.clear();
        impl_->lineLayoutCache.clear();
        if (impl_->glassView) impl_->glassView.hidden = YES;
        if (impl_->panel) {
            impl_->panel.ignoresMouseEvents = NO;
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
        [impl_->panel makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
}

void MacCaptionPanel::applyConfig(const AppConfig& cfg) {
    @autoreleasepool {
        const bool newDark = ui::resolveDarkTheme(cfg.theme);
        const UiLang newLang = resolveUiLanguage(cfg.uiLanguage);
        const int newFontPt = ui::clampCaptionFontSizePt(cfg.captionFontSize);
        const bool layoutChanged = (newLang != impl_->uiLang || newFontPt != impl_->fontSizePt);
        const bool transChanged = impl_->state.setTransparent(cfg.captionTransparent);

        impl_->theme = cfg.theme;
        impl_->dark = newDark;
        impl_->uiLang = newLang;
        impl_->fontSizePt = newFontPt;
        impl_->transStyle = ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
        if (layoutChanged) {
            impl_->toolbarMeasureValid = false;
            impl_->lineLayoutCache.clear();
            impl_->updateWindowTitle();
        }
        if (transChanged) impl_->syncTopmostPolicy();
        if (impl_->panel) macui::applyWindowAppearanceForTheme(impl_->panel, cfg.theme);
        if (impl_->visible && !impl_->minimized) {
            impl_->layoutDirty = true;
            if (transChanged || layoutChanged) impl_->ensureAnimTimer();
            impl_->syncMeterTimer();
            [impl_->contentView setNeedsDisplay:YES];
        } else if (impl_->visible) {
            impl_->layoutDirty = true;
        }
    }
}

void MacCaptionPanel::applySnapshot(const CaptionViewSnapshot& snap) {
    @autoreleasepool {
        bool immediateVisual = false;
        if (!impl_->state.receiveSnapshot(snap, &immediateVisual)) {
            return;
        }
        impl_->capturePendingTransferOrigins();
        if (impl_->visible && !impl_->minimized) {
            if (immediateVisual) impl_->layoutDirty = true;
            const bool liveUnpaused = impl_->state.isSessionLiveUnpaused();
            if (impl_->state.textAnim.needsContinuousVSync(liveUnpaused) || impl_->state.isScrollMoving()) {
                impl_->ensureAnimTimer();
            } else if (immediateVisual) {
                [impl_->contentView setNeedsDisplay:YES];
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
        if (thawed) {
            impl_->capturePendingTransferOrigins();
            if (impl_->visible && !impl_->minimized) {
                impl_->layoutDirty = true;
                impl_->ensureAnimTimer();
                impl_->syncMeterTimer();
                [impl_->contentView setNeedsDisplay:YES];
            } else if (impl_->visible) {
                impl_->layoutDirty = true;
            }
        }
    }
}

void MacCaptionPanel::setClickThroughLocked(bool locked) {
    @autoreleasepool {
        impl_->setLocked(locked);
    }
}

bool MacCaptionPanel::isClickThroughLocked() const { return impl_->state.locked; }
bool MacCaptionPanel::isVisible() const { return impl_->visible; }
bool MacCaptionPanel::isMinimized() const { return impl_->minimized; }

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
                if (ownerPid == selfPid) {
                    // Popup / word-highlight overlays sit above NSNormalWindowLevel; only another app window
                    // or another normal-level HoverDict window occludes the caption body.
                    if (layer != 0) continue;
                }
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
        if (!impl_->chrome.bodyViewportDip.contains(xDip, yDip)) return false;
        if (!impl_->chrome.jumpLivePillDip.empty() && impl_->chrome.jumpLivePillDip.contains(xDip, yDip)) return false;
        if (impl_->renderedLines.empty()) return false;

        for (const auto& line : impl_->renderedLines) {
            if (!line.layoutManager || !line.container || line.u16.empty()) continue;
            if (xDip < line.rectDip.left - 3.0f || xDip > line.rectDip.right + 3.0f ||
                yDip < line.rectDip.top  - 2.5f || yDip > line.rectDip.bottom + 2.5f) {
                continue;
            }

            NSPoint localPt = NSMakePoint(xDip - line.rectDip.left, yDip - line.rectDip.top);
            CGFloat frac = 0.0;
            NSUInteger charIdx = [line.layoutManager characterIndexForPoint:localPt
                                                            inTextContainer:line.container
                                   fractionOfDistanceBetweenInsertionPoints:&frac];
            if (charIdx >= line.u16.size()) continue;

            NSRange glyphAtChar = [line.layoutManager glyphRangeForCharacterRange:NSMakeRange(charIdx, 1)
                                                             actualCharacterRange:nullptr];
            NSRect charRect = [line.layoutManager boundingRectForGlyphRange:glyphAtChar
                                                            inTextContainer:line.container];
            if (!NSPointInRect(localPt, NSInsetRect(charRect, -3.5, -3.0))) continue;

            const auto span = ui::extractCaptionWordAtUtf16(
                line.utf8, line.u16.data(), line.u16.size(), line.u16ToU8,
                static_cast<uint32_t>(charIdx), dictContains);
            if (!span.found || span.utf16Length == 0) continue;

            NSRange wordGlyphs = [line.layoutManager glyphRangeForCharacterRange:NSMakeRange(span.utf16Start, span.utf16Length)
                                                            actualCharacterRange:nullptr];
            NSRect wordBox = [line.layoutManager boundingRectForGlyphRange:wordGlyphs
                                                           inTextContainer:line.container];
            RectI wordScreen{
                impl_->winLeftPts + static_cast<int>(std::floor(line.rectDip.left + wordBox.origin.x)),
                impl_->winTopPts  + static_cast<int>(std::floor(line.rectDip.top  + wordBox.origin.y)),
                impl_->winLeftPts + static_cast<int>(std::ceil(line.rectDip.left + wordBox.origin.x + wordBox.size.width)),
                impl_->winTopPts  + static_cast<int>(std::ceil(line.rectDip.top  + wordBox.origin.y + wordBox.size.height))
            };
            RectI paraScreen{
                impl_->winLeftPts + static_cast<int>(std::floor(line.rectDip.left)),
                impl_->winTopPts  + static_cast<int>(std::floor(line.rectDip.top)),
                impl_->winLeftPts + static_cast<int>(std::ceil(line.rectDip.right)),
                impl_->winTopPts  + static_cast<int>(std::ceil(line.rectDip.bottom))
            };
            if (wordScreen.empty()) continue;

            outHit = ui::buildCaptionDirectOcrHit(span, line.utf8, wordScreen, paraScreen);
            return outHit.found;
        }
    }
    return false;
}

} // namespace hoverdict
