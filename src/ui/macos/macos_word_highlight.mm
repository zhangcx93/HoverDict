#include "ui/macos/macos_presenters.h"
#include "ui/macos/macos_ui_common.h"
#include "platform/platform.h"
#include "ui/popup_layout.h"
#include "ui/word_highlight_core.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace hoverdict {
namespace {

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
    macui::MacDisplayFramePacer pacer;

    bool visible = false;
    bool armed = false;
    uint64_t activeReqId = 0;
    std::function<void()> onHidden;

    struct SegmentPaths {
        CGPathRef body = nullptr;
        CGPathRef outer = nullptr;
        CGPathRef underline = nullptr;
    };
    MultiStrokeLayout layout{};
    WordBackdropStyle backdrop{};
    std::vector<SegmentPaths> segPaths;

    enum class Phase { Hidden, FadingIn, Steady, FadingOut };
    Phase phase = Phase::Hidden;
    float alpha = 0.0f;
    float sweepProgress = 0.0f;
    float animStartAlpha = 0.0f;
    float animDurationMs = 150.0f;
    CFTimeInterval animStartSec = 0.0;

    ~Impl() {
        releasePaths();
        pacer.stop();
        if (window) { [window orderOut:nil]; window = nil; }
    }

    void releasePaths() {
        for (auto& sp : segPaths) {
            if (sp.body) CGPathRelease(sp.body);
            if (sp.outer) CGPathRelease(sp.outer);
            if (sp.underline) CGPathRelease(sp.underline);
        }
        segPaths.clear();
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
        window.level = NSFloatingWindowLevel;
        window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                    NSWindowCollectionBehaviorFullScreenAuxiliary |
                                    NSWindowCollectionBehaviorStationary |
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
        if (need) {
            if (!pacer.isRunning()) {
                pacer.start(window, [this]() { onTick(); });
            } else {
                pacer.updateWindow(window);
            }
        } else if (pacer.isRunning()) {
            pacer.stop();
        }
    }

    void onTick() {
        if (!visible) {
            ensureTimer();
            return;
        }
        const float elapsedMs = static_cast<float>((CACurrentMediaTime() - animStartSec) * 1000.0);
        float t = std::clamp(elapsedMs / std::max(16.0f, animDurationMs), 0.0f, 1.0f);
        bool needsRedraw = false;
        if (phase == Phase::FadingIn) {
            float e = easeOutCubic(t);
            sweepProgress = e;
            alpha = std::min(1.0f, 0.15f + 0.85f * e);
            needsRedraw = true;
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
        if (needsRedraw && view) [view setNeedsDisplay:YES];
        ensureTimer();
    }

    void hideNow() {
        const bool wasVisible = visible;
        visible = false;
        armed = false;
        phase = Phase::Hidden;
        alpha = 0.0f;
        pacer.stop();
        if (window) [window orderOut:nil];
        if (wasVisible && onHidden) onHidden();
    }

    void draw(CGContextRef ctx) {
        if (!visible || !layout.valid || layout.segments.size() != segPaths.size()) return;
        const HighlightInkPalette ink = resolveInkPalette(backdrop);
        static CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        if (!cs) return;

        float totalSpan = 0.0f;
        for (const auto& seg : layout.segments) totalSpan += std::max(8.0f, seg.inkRightDip - seg.inkLeftDip);
        totalSpan = std::max(8.0f, totalSpan);

        float accumSpan = 0.0f;
        for (size_t i = 0; i < layout.segments.size(); ++i) {
            const auto& seg = layout.segments[i];
            const auto& sp = segPaths[i];
            if (!sp.body) continue;
            const CGFloat inkL = seg.inkLeftDip;
            const CGFloat inkR = std::max<CGFloat>(inkL + 8.0, seg.inkRightDip);
            const float segSpan = static_cast<float>(inkR - inkL);

            float segSweep = 1.0f;
            if (phase == Phase::FadingIn && sweepProgress < 0.995f) {
                const float startFrac = accumSpan / totalSpan;
                const float endFrac = (accumSpan + segSpan) / totalSpan;
                segSweep = std::clamp((sweepProgress - startFrac) / std::max(1e-4f, endFrac - startFrac), 0.0f, 1.0f);
            }
            accumSpan += segSpan;
            if (phase == Phase::FadingIn && segSweep <= 0.001f) continue;

            CGContextSaveGState(ctx);
            if (phase == Phase::FadingIn && segSweep < 0.995f) {
                CGFloat clipRight = inkL + (inkR - inkL + 10.0) * segSweep;
                CGContextClipToRect(ctx, CGRectMake(0.0, 0.0, clipRight, layout.surfaceHeightDip));
            }

            if (sp.outer) {
                CGContextSetRGBFillColor(ctx, ink.bleed.r, ink.bleed.g, ink.bleed.b, ink.bleed.a);
                CGContextAddPath(ctx, sp.outer);
                CGContextFillPath(ctx);
            }

            {
                CGContextSaveGState(ctx);
                CGContextAddPath(ctx, sp.body);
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
                                            CGPointMake(0.0, seg.topStart.y),
                                            CGPointMake(0.0, seg.botStart.y),
                                            kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
                CGGradientRelease(vGrad);
                CGContextRestoreGState(ctx);
            }

            if (sp.underline) {
                CGContextSaveGState(ctx);
                CGContextAddPath(ctx, sp.underline);
                CGContextClip(ctx);
                CGFloat uComps[12] = {
                    ink.underline.r, ink.underline.g, ink.underline.b, std::min(1.0f, ink.underline.a * 0.82f),
                    ink.underline.r, ink.underline.g, ink.underline.b, std::min(1.0f, ink.underline.a * 1.00f),
                    ink.underline.r, ink.underline.g, ink.underline.b, std::min(1.0f, ink.underline.a * 0.72f)
                };
                CGFloat uLocs[3] = { 0.0, 0.45, 1.0 };
                CGGradientRef uGrad = CGGradientCreateWithColorComponents(cs, uComps, uLocs, 3);
                CGContextDrawLinearGradient(ctx, uGrad,
                                            CGPointMake(seg.underlineStart.x, 0.0),
                                            CGPointMake(seg.underlineEnd.x, 0.0),
                                            kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
                CGGradientRelease(uGrad);
                CGContextRestoreGState(ctx);
            }
            CGContextRestoreGState(ctx);
        }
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
                                         bool armed,
                                         const std::vector<RectI>& extraWordRects) {
    @autoreleasepool {
        std::vector<RectI> allRects;
        allRects.reserve(1 + extraWordRects.size());
        if (!wordRect.empty()) allRects.push_back(wordRect);
        for (const auto& er : extraWordRects) {
            if (!er.empty()) allRects.push_back(er);
        }
        MultiStrokeLayout layout = buildMultiStrokeLayout(allRects, monitorRect, dpi);
        if (!layout.valid) {
            hideImmediate();
            return;
        }
        const bool sameRequestUpdate = (requestId != 0 && impl_->visible &&
                                        impl_->activeReqId == requestId &&
                                        impl_->phase != Impl::Phase::FadingOut);
        impl_->ensureWindow();
        impl_->releasePaths();
        impl_->layout = layout;
        impl_->backdrop = backdrop;
        impl_->segPaths.reserve(layout.segments.size());
        for (const auto& seg : layout.segments) {
            Impl::SegmentPaths sp;
            sp.body = createOrganicBodyPath(seg, 0.0f);
            sp.outer = createOrganicBodyPath(seg, 0.65f);
            sp.underline = createTaperedUnderlinePath(seg);
            impl_->segPaths.push_back(sp);
        }

        impl_->activeReqId = requestId;
        impl_->armed = sameRequestUpdate ? (impl_->armed || armed) : armed;
        impl_->visible = true;
        if (!sameRequestUpdate) {
            impl_->phase = Impl::Phase::FadingIn;
            impl_->sweepProgress = 0.05f;
            impl_->alpha = 0.20f;
            impl_->animDurationMs = std::clamp(fadeInMs, 60.0f, 320.0f);
            impl_->animStartSec = CACurrentMediaTime();
        }

        RectI surfRect{ layout.surfaceLeftPx, layout.surfaceTopPx,
                        layout.surfaceLeftPx + layout.surfaceWidthPx,
                        layout.surfaceTopPx + layout.surfaceHeightPx };
        NSRect frame = macui::quartzRectToAppKit(surfRect);
        impl_->window.level = NSPopUpMenuWindowLevel;
        [impl_->window setFrame:frame display:YES];
        impl_->view.frame = NSMakeRect(0, 0, frame.size.width, frame.size.height);
        impl_->window.alphaValue = impl_->alpha;
        [impl_->window orderFrontRegardless];
        [impl_->view setNeedsDisplay:YES];
        if (impl_->phase == Impl::Phase::FadingIn) impl_->ensureTimer();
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
        impl_->animStartSec = CACurrentMediaTime();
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
    if (!impl_ || !impl_->visible || !impl_->window || !impl_->window.isVisible) return 0;
    NSInteger num = impl_->window.windowNumber;
    return (num > 0) ? static_cast<uint32_t>(num) : 0;
}

void MacWordHighlightPresenter::setHiddenCallback(std::function<void()> cb) {
    if (impl_) impl_->onHidden = std::move(cb);
}

} // namespace hoverdict
