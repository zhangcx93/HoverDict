#include "ui/macos/macos_presenters.h"
#include "ui/macos/macos_ui_common.h"
#include "platform/platform.h"
#include "ui/popup_layout.h"
#include "ui/word_highlight_core.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace hoverdict {
namespace {

PointF evalCubicBezier(PointF p0, PointF p1, PointF p2, PointF p3, float t) {
    float u = 1.0f - t, tt = t * t, uu = u * u;
    return {
        uu * u * p0.x + 3.0f * uu * t * p1.x + 3.0f * u * tt * p2.x + tt * t * p3.x,
        uu * u * p0.y + 3.0f * uu * t * p1.y + 3.0f * u * tt * p2.y + tt * t * p3.y
    };
}

PointF evalCubicBezierTangent(PointF p0, PointF p1, PointF p2, PointF p3, float t) {
    float u = 1.0f - t;
    return {
        3.0f * u * u * (p1.x - p0.x) + 6.0f * u * t * (p2.x - p1.x) + 3.0f * t * t * (p3.x - p2.x),
        3.0f * u * u * (p1.y - p0.y) + 6.0f * u * t * (p2.y - p1.y) + 3.0f * t * t * (p3.y - p2.y)
    };
}

// Tightens the shared NaturalStrokeSpec proportions for crisp Retina macOS rendering
// so the organic chisel-tip highlighter hugs the exact picked word without spilling over
// neighboring words or adjacent lines.
void tightenStrokeSpecForMac(NaturalStrokeSpec& spec) {
    if (!spec.valid) return;
    const float wl = spec.wordLocalDip.left;
    const float wt = spec.wordLocalDip.top;
    const float wr = spec.wordLocalDip.right;
    const float wb = spec.wordLocalDip.bottom;
    const float wordHDip = std::max(8.0f, wb - wt);

    const float padLeftDip   = std::clamp(wordHDip * 0.14f, 1.8f, 3.8f);
    const float padRightDip  = std::clamp(wordHDip * 0.14f, 1.8f, 3.8f);
    const float padTopDip    = std::clamp(wordHDip * 0.05f, 0.8f, 1.8f);
    const float padBottomDip = std::clamp(wordHDip * 0.06f, 1.0f, 2.2f);
    const float slantDip     = std::clamp(wordHDip * 0.09f, 1.0f, 2.2f);
    const float waveAmp      = std::clamp(wordHDip * 0.028f, 0.25f, 0.65f);

    const float bodyL = wl - padLeftDip;
    const float bodyR = wr + padRightDip;
    const float bodyT = wt - padTopDip;
    const float bodyB = wb + padBottomDip;
    const float bodyW = std::max(6.0f, bodyR - bodyL);
    const float halfSlant = slantDip * 0.5f;

    spec.topStart = { bodyL + halfSlant, bodyT };
    spec.topEnd   = { bodyR + halfSlant, bodyT };
    spec.botEnd   = { bodyR - halfSlant, bodyB };
    spec.botStart = { bodyL - halfSlant, bodyB };

    spec.topCtrl1 = { spec.topStart.x + bodyW * 0.33f, bodyT - waveAmp * 0.35f };
    spec.topCtrl2 = { spec.topStart.x + bodyW * 0.67f, bodyT - waveAmp * 0.15f };
    spec.botCtrl1 = { spec.botEnd.x   - bodyW * 0.33f, bodyB + waveAmp * 0.30f };
    spec.botCtrl2 = { spec.botEnd.x   - bodyW * 0.67f, bodyB + waveAmp * 0.20f };

    const float ulInset = std::min(1.6f, bodyW * 0.05f);
    const float ulY = wb + padBottomDip * 0.55f + 0.3f;
    const float ulArch = std::clamp(wordHDip * 0.022f, 0.2f, 0.55f);
    spec.underlineStart = { bodyL - halfSlant * 0.25f + ulInset, ulY + ulArch * 0.2f };
    spec.underlineEnd   = { bodyR - halfSlant * 0.25f - ulInset, ulY - ulArch * 0.1f };
    spec.underlineCtrl1 = { spec.underlineStart.x + (spec.underlineEnd.x - spec.underlineStart.x) * 0.33f, ulY + ulArch * 0.5f };
    spec.underlineCtrl2 = { spec.underlineStart.x + (spec.underlineEnd.x - spec.underlineStart.x) * 0.67f, ulY + ulArch * 0.35f };
    spec.underlineThicknessDip = std::clamp(wordHDip * 0.075f, 1.25f, 2.0f);

    spec.inkLeftDip  = std::max(0.0f, spec.botStart.x - 1.5f);
    spec.inkRightDip = std::min(spec.surfaceWidthDip, spec.topEnd.x + 1.5f);
}

CGMutablePathRef createOrganicBodyPath(const NaturalStrokeSpec& spec, float expandDip) {
    CGMutablePathRef path = CGPathCreateMutable();
    const float ex = expandDip, ey = expandDip * 0.78f;
    const float hDip = std::max(8.0f, spec.botStart.y - spec.topStart.y);
    const float wDip = std::max(8.0f, spec.topEnd.x - spec.topStart.x);
    const float cX = std::min(wDip * 0.20f, std::max(2.2f, hDip * 0.18f));
    const float cY = std::min(hDip * 0.32f, std::max(2.0f, hDip * 0.24f));

    const float tlX = spec.topStart.x - ex * 0.45f, tlY = spec.topStart.y - ey;
    const float trX = spec.topEnd.x   + ex * 0.45f, trY = spec.topEnd.y   - ey;
    const float brX = spec.botEnd.x   + ex * 0.45f, brY = spec.botEnd.y   + ey;
    const float blX = spec.botStart.x - ex * 0.45f, blY = spec.botStart.y + ey;
    const float endPull = std::clamp(hDip * 0.06f, 0.5f, 1.2f) + ex * 0.35f;

    CGPathMoveToPoint(path, nullptr, tlX + cX, tlY);
    CGPathAddCurveToPoint(path, nullptr,
                          spec.topCtrl1.x, spec.topCtrl1.y - ey,
                          spec.topCtrl2.x, spec.topCtrl2.y - ey,
                          trX - cX, trY);
    CGPathAddCurveToPoint(path, nullptr,
                          trX + endPull * 0.45f, trY,
                          trX + endPull, trY + cY,
                          (trX + brX) * 0.5f + endPull * 0.85f, (trY + brY) * 0.5f);
    CGPathAddCurveToPoint(path, nullptr,
                          brX + endPull, brY - cY,
                          brX + endPull * 0.45f, brY,
                          brX - cX, brY);
    CGPathAddCurveToPoint(path, nullptr,
                          spec.botCtrl1.x, spec.botCtrl1.y + ey,
                          spec.botCtrl2.x, spec.botCtrl2.y + ey,
                          blX + cX, blY);
    CGPathAddCurveToPoint(path, nullptr,
                          blX - endPull * 0.45f, blY,
                          blX - endPull, blY - cY,
                          (tlX + blX) * 0.5f - endPull * 0.85f, (tlY + blY) * 0.5f);
    CGPathAddCurveToPoint(path, nullptr,
                          tlX - endPull, tlY + cY,
                          tlX - endPull * 0.45f, tlY,
                          tlX + cX, tlY);
    CGPathCloseSubpath(path);
    return path;
}

CGMutablePathRef createTaperedUnderlinePath(const NaturalStrokeSpec& spec) {
    CGMutablePathRef path = CGPathCreateMutable();
    constexpr int kSteps = 16;
    std::vector<CGPoint> upper, lower;
    upper.reserve(kSteps + 1);
    lower.reserve(kSteps + 1);
    const float maxHalfW = spec.underlineThicknessDip * 0.5f;
    for (int i = 0; i <= kSteps; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(kSteps);
        PointF c = evalCubicBezier(spec.underlineStart, spec.underlineCtrl1, spec.underlineCtrl2, spec.underlineEnd, t);
        PointF tan = evalCubicBezierTangent(spec.underlineStart, spec.underlineCtrl1, spec.underlineCtrl2, spec.underlineEnd, t);
        float len = std::sqrt(tan.x * tan.x + tan.y * tan.y);
        float nx = (len > 1e-4f) ? (-tan.y / len) : 0.0f;
        float ny = (len > 1e-4f) ? (tan.x / len) : 1.0f;
        float hw = maxHalfW * (0.24f + 0.76f * std::pow(std::max(0.0f, std::sin(3.14159265f * t)), 0.55f));
        upper.push_back(CGPointMake(c.x - nx * hw, c.y - ny * hw));
        lower.push_back(CGPointMake(c.x + nx * hw, c.y + ny * hw));
    }
    CGPathMoveToPoint(path, nullptr, upper.front().x, upper.front().y);
    for (size_t i = 1; i < upper.size(); ++i) CGPathAddLineToPoint(path, nullptr, upper[i].x, upper[i].y);
    for (size_t i = lower.size(); i > 0; --i) CGPathAddLineToPoint(path, nullptr, lower[i - 1].x, lower[i - 1].y);
    CGPathCloseSubpath(path);
    return path;
}

struct HighlightInkPalette {
    ui::RgbaColor fill;
    ui::RgbaColor bleed;
    ui::RgbaColor underline;
};

HighlightInkPalette resolveInkPalette(const WordBackdropStyle& bg) {
    constexpr auto rgb = [](uint8_t r, uint8_t g, uint8_t b, float a) {
        return ui::RgbaColor::fromRgb8(r, g, b, a);
    };
    if (bg.isBlueTintedBackdrop) {
        return { rgb(255, 236, 168, 0.28f), rgb(255, 226, 136, 0.11f), rgb(255, 212, 78, 0.92f) };
    }
    if (!bg.isDarkBackdrop) {
        return { rgb(56, 178, 255, 0.23f), rgb(56, 178, 255, 0.085f), rgb(26, 128, 226, 0.78f) };
    }
    return { rgb(71, 224, 255, 0.21f), rgb(71, 224, 255, 0.080f), rgb(71, 230, 255, 0.85f) };
}

} // namespace
} // namespace hoverdict

@interface HoverDictWordHighlightPanel : NSPanel
@end

@implementation HoverDictWordHighlightPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@interface HoverDictHighlightView : NSView
@property (nonatomic, assign) void* ownerImpl;
@end

namespace hoverdict {

struct MacWordHighlightPresenter::Impl {
    HoverDictWordHighlightPanel* window = nil;
    HoverDictHighlightView* view = nil;
    NSTimer* timer = nil;

    bool visible = false;
    bool armed = false;
    uint64_t activeReqId = 0;
    std::function<void()> onHidden;

    NaturalStrokeSpec spec{};
    WordBackdropStyle backdrop{};
    CGPathRef bodyPath = nullptr;
    CGPathRef outerPath = nullptr;
    CGPathRef underlinePath = nullptr;

    enum class Phase { Hidden, FadingIn, Steady, FadingOut };
    Phase phase = Phase::Hidden;
    float alpha = 0.0f;
    float sweepProgress = 0.0f;
    float animStartAlpha = 0.0f;
    float animDurationMs = 150.0f;
    uint64_t animStartMs = 0;

    ~Impl() {
        releasePaths();
        if (timer) { [timer invalidate]; timer = nil; }
        if (window) { [window orderOut:nil]; window = nil; }
    }

    void releasePaths() {
        if (bodyPath) { CGPathRelease(bodyPath); bodyPath = nullptr; }
        if (outerPath) { CGPathRelease(outerPath); outerPath = nullptr; }
        if (underlinePath) { CGPathRelease(underlinePath); underlinePath = nullptr; }
    }

    void ensureWindow() {
        if (window) return;
        // Must be a non-activating floating NSPanel (not a plain NSWindow) so macOS WindowServer
        // allows it to float above third-party native Full-Screen Spaces (e.g. Antigravity, Chrome,
        // VS Code) and modal sheets while HoverDict runs as a regular Dock/menu-bar app.
        window = [[HoverDictWordHighlightPanel alloc]
            initWithContentRect:NSMakeRect(0, 0, 100, 40)
                      styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        window.floatingPanel = YES;
        window.hidesOnDeactivate = NO;
        window.canHide = NO;
        window.worksWhenModal = YES;
        window.level = NSPopUpMenuWindowLevel;
        window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                    NSWindowCollectionBehaviorFullScreenAuxiliary |
                                    NSWindowCollectionBehaviorTransient |
                                    NSWindowCollectionBehaviorIgnoresCycle;
        window.opaque = NO;
        window.hasShadow = NO;
        window.backgroundColor = [NSColor clearColor];
        window.ignoresMouseEvents = YES;
        window.sharingType = NSWindowSharingNone;

        view = [[HoverDictHighlightView alloc] initWithFrame:NSMakeRect(0, 0, 100, 40)];
        view.ownerImpl = this;
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        window.contentView = view;
    }

    void ensureTimer() {
        bool need = visible && (phase == Phase::FadingIn || phase == Phase::FadingOut);
        if (need && !timer) {
            Impl* self = this;
            timer = [NSTimer scheduledTimerWithTimeInterval:(1.0 / 60.0) repeats:YES block:^(NSTimer* /*t*/) {
                self->onTick();
            }];
            [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
        } else if (!need && timer) {
            [timer invalidate];
            timer = nil;
        }
    }

    void onTick() {
        if (!visible) {
            ensureTimer();
            return;
        }
        const uint64_t now = platform::monotonicMs();
        float t = std::clamp(static_cast<float>(now - animStartMs) / std::max(16.0f, animDurationMs), 0.0f, 1.0f);
        if (phase == Phase::FadingIn) {
            float e = easeOutCubic(t);
            sweepProgress = e;
            alpha = std::min(1.0f, 0.15f + 0.85f * e);
            if (t >= 1.0f) {
                sweepProgress = 1.0f;
                alpha = 1.0f;
                phase = Phase::Steady;
            }
        } else if (phase == Phase::FadingOut) {
            float e = easeOutCubic(t);
            alpha = animStartAlpha * (1.0f - e);
            if (t >= 1.0f || alpha <= 0.01f) {
                hideNow();
                return;
            }
        }
        if (window) window.alphaValue = alpha;
        if (view) [view setNeedsDisplay:YES];
        ensureTimer();
    }

    void hideNow() {
        const bool wasVisible = visible;
        visible = false;
        armed = false;
        phase = Phase::Hidden;
        alpha = 0.0f;
        if (timer) { [timer invalidate]; timer = nil; }
        if (window) [window orderOut:nil];
        if (wasVisible && onHidden) onHidden();
    }

    void draw(CGContextRef ctx) {
        if (!visible || !spec.valid || !bodyPath) return;
        const HighlightInkPalette ink = resolveInkPalette(backdrop);
        const CGFloat inkL = spec.inkLeftDip;
        const CGFloat inkR = std::max<CGFloat>(inkL + 8.0, spec.inkRightDip);

        CGContextSaveGState(ctx);
        // Left-to-right marker sweep reveal
        if (phase == Phase::FadingIn && sweepProgress < 0.995f) {
            CGFloat span = inkR - inkL;
            CGFloat clipRight = inkL + (span + 10.0) * sweepProgress;
            CGContextClipToRect(ctx, CGRectMake(0.0, 0.0, clipRight, spec.surfaceHeightDip));
        }

        // 1) Soft outer ink-bleed halo
        if (outerPath) {
            CGContextSetRGBFillColor(ctx, ink.bleed.r, ink.bleed.g, ink.bleed.b, ink.bleed.a);
            CGContextAddPath(ctx, outerPath);
            CGContextFillPath(ctx);
        }

        // 2) Chisel-tip highlighter body with horizontal & vertical ink density gradients
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        {
            CGContextSaveGState(ctx);
            CGContextAddPath(ctx, bodyPath);
            CGContextClip(ctx);

            CGFloat hComps[16] = {
                ink.fill.r, ink.fill.g, ink.fill.b, std::min(1.0f, ink.fill.a * 1.24f),
                ink.fill.r, ink.fill.g, ink.fill.b, std::min(1.0f, ink.fill.a * 0.92f),
                ink.fill.r, ink.fill.g, ink.fill.b, std::min(1.0f, ink.fill.a * 0.96f),
                ink.fill.r, ink.fill.g, ink.fill.b, std::min(1.0f, ink.fill.a * 1.18f)
            };
            CGFloat hLocs[4] = { 0.0, 0.18, 0.82, 1.0 };
            CGGradientRef hGrad = CGGradientCreateWithColorComponents(cs, hComps, hLocs, 4);
            CGContextDrawLinearGradient(ctx, hGrad, CGPointMake(inkL, 0.0), CGPointMake(inkR, 0.0),
                                        kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
            CGGradientRelease(hGrad);

            CGFloat vComps[12] = {
                ink.fill.r, ink.fill.g, ink.fill.b, 0.0,
                ink.fill.r, ink.fill.g, ink.fill.b, std::min(1.0f, ink.fill.a * 0.24f),
                ink.fill.r, ink.fill.g, ink.fill.b, std::min(1.0f, ink.fill.a * 0.36f)
            };
            CGFloat vLocs[3] = { 0.0, 0.62, 1.0 };
            CGGradientRef vGrad = CGGradientCreateWithColorComponents(cs, vComps, vLocs, 3);
            CGContextDrawLinearGradient(ctx, vGrad,
                                        CGPointMake(0.0, spec.topStart.y),
                                        CGPointMake(0.0, spec.botStart.y),
                                        kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
            CGGradientRelease(vGrad);
            CGContextRestoreGState(ctx);
        }

        // 3) Tapered hand-drawn baseline underline ribbon
        if (underlinePath) {
            CGContextSaveGState(ctx);
            CGContextAddPath(ctx, underlinePath);
            CGContextClip(ctx);
            CGFloat uComps[12] = {
                ink.underline.r, ink.underline.g, ink.underline.b, std::min(1.0f, ink.underline.a * 0.82f),
                ink.underline.r, ink.underline.g, ink.underline.b, std::min(1.0f, ink.underline.a * 1.00f),
                ink.underline.r, ink.underline.g, ink.underline.b, std::min(1.0f, ink.underline.a * 0.72f)
            };
            CGFloat uLocs[3] = { 0.0, 0.45, 1.0 };
            CGGradientRef uGrad = CGGradientCreateWithColorComponents(cs, uComps, uLocs, 3);
            CGContextDrawLinearGradient(ctx, uGrad,
                                        CGPointMake(spec.underlineStart.x, 0.0),
                                        CGPointMake(spec.underlineEnd.x, 0.0),
                                        kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
            CGGradientRelease(uGrad);
            CGContextRestoreGState(ctx);
        }

        CGColorSpaceRelease(cs);
        CGContextRestoreGState(ctx);
    }
};

} // namespace hoverdict

@implementation HoverDictHighlightView

- (BOOL)isFlipped {
    return YES;
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    auto* impl = static_cast<hoverdict::MacWordHighlightPresenter::Impl*>(self.ownerImpl);
    if (!impl) return;
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    if (!ctx) return;
    impl->draw(ctx);
}

@end

namespace hoverdict {

MacWordHighlightPresenter::MacWordHighlightPresenter() : impl_(std::make_unique<Impl>()) {}
MacWordHighlightPresenter::~MacWordHighlightPresenter() { hideImmediate(); }

void MacWordHighlightPresenter::showWord(uint64_t requestId,
                                         const RectI& wordRect,
                                         uint32_t dpi,
                                         const RectI& monitorRect,
                                         const WordBackdropStyle& backdrop,
                                         const WordContentSignature& /*signature*/,
                                         const WordHighlightAnchor& /*anchor*/,
                                         float fadeInMs,
                                         bool armed) {
    @autoreleasepool {
        NaturalStrokeSpec spec = buildNaturalStrokeSpec(wordRect, monitorRect, dpi);
        if (!spec.valid) {
            hideImmediate();
            return;
        }
        tightenStrokeSpecForMac(spec);
        impl_->ensureWindow();
        impl_->releasePaths();
        impl_->spec = spec;
        impl_->backdrop = backdrop;
        impl_->bodyPath = createOrganicBodyPath(spec, 0.0f);
        impl_->outerPath = createOrganicBodyPath(spec, 0.65f);
        impl_->underlinePath = createTaperedUnderlinePath(spec);

        impl_->activeReqId = requestId;
        impl_->armed = armed;
        impl_->visible = true;
        impl_->phase = Impl::Phase::FadingIn;
        impl_->sweepProgress = 0.05f;
        impl_->alpha = 0.20f;
        impl_->animDurationMs = std::clamp(fadeInMs, 60.0f, 320.0f);
        impl_->animStartMs = platform::monotonicMs();

        RectI surfRect{ spec.surfaceLeftPx, spec.surfaceTopPx,
                        spec.surfaceLeftPx + spec.surfaceWidthPx,
                        spec.surfaceTopPx + spec.surfaceHeightPx };
        NSRect frame = macui::quartzRectToAppKit(surfRect);
        impl_->window.level = NSPopUpMenuWindowLevel;
        [impl_->window setFrame:frame display:YES];
        impl_->view.frame = NSMakeRect(0, 0, frame.size.width, frame.size.height);
        impl_->window.alphaValue = impl_->alpha;
        [impl_->window orderFrontRegardless];
        [impl_->view setNeedsDisplay:YES];
        impl_->ensureTimer();
    }
}

bool MacWordHighlightPresenter::promoteOrAcknowledgeArmed(uint64_t requestId) {
    if (!impl_->visible || impl_->activeReqId != requestId) return false;
    impl_->armed = true;
    if (impl_->window) {
        @autoreleasepool {
            [impl_->window orderFrontRegardless];
        }
    }
    return true;
}

void MacWordHighlightPresenter::cancelUnarmed(uint64_t requestId) {
    if (!impl_->visible || impl_->armed) return;
    if (requestId == 0 || impl_->activeReqId == requestId) {
        onPopupDismissed(true);
    }
}

void MacWordHighlightPresenter::onPopupDismissed(bool quickFade) {
    if (!impl_->visible) return;
    @autoreleasepool {
        impl_->phase = Impl::Phase::FadingOut;
        impl_->animStartAlpha = impl_->alpha;
        impl_->animDurationMs = quickFade ? 110.0f : 185.0f;
        impl_->animStartMs = platform::monotonicMs();
        impl_->ensureTimer();
    }
}

void MacWordHighlightPresenter::hideImmediate() {
    @autoreleasepool {
        if (impl_) impl_->hideNow();
    }
}

bool MacWordHighlightPresenter::isVisible() const {
    return impl_ && impl_->visible;
}

uint64_t MacWordHighlightPresenter::activeRequestId() const {
    return impl_ ? impl_->activeReqId : 0;
}

uint32_t MacWordHighlightPresenter::windowNumber() const {
    if (!impl_ || !impl_->window) return 0;
    NSInteger num = impl_->window.windowNumber;
    return (num > 0) ? static_cast<uint32_t>(num) : 0;
}

void MacWordHighlightPresenter::setHiddenCallback(std::function<void()> cb) {
    if (impl_) impl_->onHidden = std::move(cb);
}

} // namespace hoverdict
