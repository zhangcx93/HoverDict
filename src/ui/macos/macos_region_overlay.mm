#include "ui/macos/macos_region_overlay.h"
#include "ui/macos/macos_ui_common.h"
#include "input/hotkey_state.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>
#include <vector>

@interface HoverDictRegionBoxView : NSView
@property (nonatomic, assign) bool isDark;
@property (nonatomic, assign) bool isReady;
@property (nonatomic, assign) CGFloat pad;
@end

@implementation HoverDictRegionBoxView

- (BOOL)isFlipped { return YES; }

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    if (!ctx) return;

    const CGFloat pad = self.pad;
    CGRect box = CGRectInset(self.bounds, pad, pad);
    if (box.size.width < 2.0 || box.size.height < 2.0) return;

    const CGFloat rad = std::min<CGFloat>({ 6.0, box.size.width * 0.25, box.size.height * 0.25 });
    constexpr auto rgb = [](uint8_t r, uint8_t g, uint8_t b, float a) {
        return hoverdict::ui::RgbaColor::fromRgb8(r, g, b, a);
    };

    if (self.isReady) {
        auto fillCol   = self.isDark ? rgb(62, 178, 255, 0.13f)  : rgb(26, 118, 232, 0.11f);
        auto haloCol   = rgb(8, 12, 22, 0.42f);
        auto borderCol = self.isDark ? rgb(86, 206, 255, 0.96f)  : rgb(26, 118, 232, 0.94f);
        auto cornerCol = self.isDark ? rgb(195, 240, 255, 0.98f) : rgb(15, 92, 204, 0.98f);

        hoverdict::macui::fillRoundedRect(ctx, box, rad, fillCol);
        hoverdict::macui::strokeRoundedRect(ctx, box, rad, 3.4, haloCol);
        hoverdict::macui::strokeRoundedRect(ctx, box, rad, 1.75, borderCol);

        const CGFloat arm = std::min<CGFloat>({ 11.0, box.size.width * 0.28, box.size.height * 0.35 });
        if (arm >= 4.0) {
            CGContextSetRGBStrokeColor(ctx, cornerCol.r, cornerCol.g, cornerCol.b, cornerCol.a);
            CGContextSetLineWidth(ctx, 2.3);
            CGContextSetLineCap(ctx, kCGLineCapRound);
            auto drawCorner = [&](CGFloat x, CGFloat y, CGFloat dx, CGFloat dy) {
                CGContextBeginPath(ctx);
                CGContextMoveToPoint(ctx, x, y + dy);
                CGContextAddLineToPoint(ctx, x, y);
                CGContextAddLineToPoint(ctx, x + dx, y);
                CGContextStrokePath(ctx);
            };
            CGFloat x0 = CGRectGetMinX(box), y0 = CGRectGetMinY(box);
            CGFloat x1 = CGRectGetMaxX(box), y1 = CGRectGetMaxY(box);
            drawCorner(x0, y0,  arm,  arm);
            drawCorner(x1, y0, -arm,  arm);
            drawCorner(x0, y1,  arm, -arm);
            drawCorner(x1, y1, -arm, -arm);
        }
    } else {
        auto fillCol = rgb(148, 172, 204, 0.05f);
        auto dashCol = self.isDark ? rgb(180, 204, 232, 0.65f) : rgb(64, 92, 130, 0.65f);
        hoverdict::macui::fillRoundedRect(ctx, box, rad, fillCol);
        CGPathRef path = CGPathCreateWithRoundedRect(box, rad, rad, nullptr);
        CGFloat lengths[2] = { 5.0, 4.0 };
        CGContextSaveGState(ctx);
        CGContextSetLineDash(ctx, 0.0, lengths, 2);
        CGContextSetRGBStrokeColor(ctx, dashCol.r, dashCol.g, dashCol.b, dashCol.a);
        CGContextSetLineWidth(ctx, 1.5);
        CGContextAddPath(ctx, path);
        CGContextStrokePath(ctx);
        CGContextRestoreGState(ctx);
        CGPathRelease(path);
    }
}

@end

@interface HoverDictRegionBoxPanel : NSPanel
@end

@implementation HoverDictRegionBoxPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@interface HoverDictSnipVeilWindow : NSPanel
@property (nonatomic, assign) void* ownerImpl;
@end

@interface HoverDictSnipVeilView : NSView
@property (nonatomic, assign) void* ownerImpl;
@property (nonatomic, copy) NSString* hintText;
@property (nonatomic, assign) bool isDark;
@end

namespace hoverdict {

struct MacRegionSelectionOverlay::Impl {
    CommitCallback onCommit;
    HoverDictRegionBoxPanel* boxWindow = nil;
    HoverDictRegionBoxView* boxView = nil;

    std::vector<HoverDictSnipVeilWindow*> veilWindows;
    bool snipActive = false;
    bool snipDragging = false;
    bool dark = true;
    PointI dragAnchor{};
    RectI dragRect{};
    id localKeyMonitor = nil;
    id globalKeyMonitor = nil;

    ~Impl() {
        hideAll();
    }

    void ensureBoxWindow() {
        if (boxWindow) return;
        boxWindow = [[HoverDictRegionBoxPanel alloc]
            initWithContentRect:NSMakeRect(0, 0, 100, 100)
                      styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        boxWindow.floatingPanel = YES;
        boxWindow.hidesOnDeactivate = NO;
        boxWindow.canHide = NO;
        boxWindow.worksWhenModal = YES;
        boxWindow.level = NSPopUpMenuWindowLevel + 3;
        boxWindow.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                       NSWindowCollectionBehaviorFullScreenAuxiliary |
                                       NSWindowCollectionBehaviorTransient |
                                       NSWindowCollectionBehaviorIgnoresCycle;
        boxWindow.opaque = NO;
        boxWindow.hasShadow = NO;
        boxWindow.backgroundColor = [NSColor clearColor];
        boxWindow.ignoresMouseEvents = YES;
        boxWindow.sharingType = NSWindowSharingNone;

        boxView = [[HoverDictRegionBoxView alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)];
        boxView.pad = 12.0;
        boxView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        boxWindow.contentView = boxView;
    }

    void showBox(const RectI& r, bool darkMode) {
        if (r.empty()) {
            if (boxWindow) [boxWindow orderOut:nil];
            return;
        }
        ensureBoxWindow();
        const int pad = 12;
        RectI expanded{ r.left - pad, r.top - pad, r.right + pad, r.bottom + pad };
        NSRect frame = macui::quartzRectToAppKit(expanded);
        boxView.isDark = darkMode;
        boxView.isReady = HotkeyStateMachine::isIntentionalCropBox(r, 96u, 200);
        [boxWindow setFrame:frame display:NO];
        boxView.frame = NSMakeRect(0, 0, frame.size.width, frame.size.height);
        [boxWindow orderFrontRegardless];
        [boxView setNeedsDisplay:YES];
    }

    void stopSnipMode() {
        if (localKeyMonitor) {
            [NSEvent removeMonitor:localKeyMonitor];
            localKeyMonitor = nil;
        }
        if (globalKeyMonitor) {
            [NSEvent removeMonitor:globalKeyMonitor];
            globalKeyMonitor = nil;
        }
        snipActive = false;
        snipDragging = false;
        for (HoverDictSnipVeilWindow* w : veilWindows) {
            [w orderOut:nil];
        }
        veilWindows.clear();
        [[NSCursor arrowCursor] set];
    }

    void hideAll() {
        stopSnipMode();
        if (boxWindow) [boxWindow orderOut:nil];
    }

    void handleSnipMouseDown(NSPoint screenAppKitPt) {
        if (!snipActive) return;
        snipDragging = true;
        dragAnchor = macui::appKitPointToQuartz(screenAppKitPt);
        dragRect = { dragAnchor.x, dragAnchor.y, dragAnchor.x, dragAnchor.y };
        showBox(dragRect, dark);
    }

    void handleSnipMouseDragged(NSPoint screenAppKitPt) {
        if (!snipActive || !snipDragging) return;
        PointI cur = macui::appKitPointToQuartz(screenAppKitPt);
        dragRect = {
            std::min(dragAnchor.x, cur.x),
            std::min(dragAnchor.y, cur.y),
            std::max(dragAnchor.x, cur.x),
            std::max(dragAnchor.y, cur.y)
        };
        showBox(dragRect, dark);
    }

    void handleSnipMouseUp(NSPoint screenAppKitPt) {
        if (!snipActive || !snipDragging) return;
        PointI cur = macui::appKitPointToQuartz(screenAppKitPt);
        RectI finalRect{
            std::min(dragAnchor.x, cur.x),
            std::min(dragAnchor.y, cur.y),
            std::max(dragAnchor.x, cur.x),
            std::max(dragAnchor.y, cur.y)
        };
        hideAll();
        if (HotkeyStateMachine::isIntentionalCropBox(finalRect, 96u, 200) && onCommit) {
            onCommit(finalRect);
        }
    }
};

} // namespace hoverdict

@implementation HoverDictSnipVeilWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return NO; }
- (void)keyDown:(NSEvent*)event {
    if (event.keyCode == 53) { // Escape
        auto* impl = static_cast<hoverdict::MacRegionSelectionOverlay::Impl*>(self.ownerImpl);
        if (impl) impl->hideAll();
        return;
    }
    [super keyDown:event];
}
@end

@implementation HoverDictSnipVeilView

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }
- (NSView*)hitTest:(NSPoint)point {
    return NSPointInRect(point, self.frame) ? self : nil;
}

- (void)resetCursorRects {
    [super resetCursorRects];
    [self addCursorRect:self.bounds cursor:[NSCursor crosshairCursor]];
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea* area in self.trackingAreas) {
        [self removeTrackingArea:area];
    }
    NSTrackingArea* area = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingCursorUpdate | NSTrackingActiveAlways | NSTrackingInVisibleRect)
               owner:self
            userInfo:nil];
    [self addTrackingArea:area];
}

- (void)cursorUpdate:(NSEvent*)event {
    (void)event;
    [[NSCursor crosshairCursor] set];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    if (!ctx) return;

    // Subtle dimmed veil (the floating instruction HUD pill is rendered via native NSGlassEffectView subview)
    CGContextSetRGBFillColor(ctx, 10.0 / 255.0, 14.0 / 255.0, 22.0 / 255.0, 0.14);
    CGContextFillRect(ctx, self.bounds);
}

- (void)mouseDown:(NSEvent*)event {
    auto* impl = static_cast<hoverdict::MacRegionSelectionOverlay::Impl*>(self.ownerImpl);
    if (!impl) return;
    NSPoint screenPt = [self.window convertPointToScreen:event.locationInWindow];
    impl->handleSnipMouseDown(screenPt);
}

- (void)mouseDragged:(NSEvent*)event {
    auto* impl = static_cast<hoverdict::MacRegionSelectionOverlay::Impl*>(self.ownerImpl);
    if (!impl) return;
    NSPoint screenPt = [self.window convertPointToScreen:event.locationInWindow];
    impl->handleSnipMouseDragged(screenPt);
}

- (void)mouseUp:(NSEvent*)event {
    auto* impl = static_cast<hoverdict::MacRegionSelectionOverlay::Impl*>(self.ownerImpl);
    if (!impl) return;
    NSPoint screenPt = [self.window convertPointToScreen:event.locationInWindow];
    impl->handleSnipMouseUp(screenPt);
}

- (void)rightMouseDown:(NSEvent*)event {
    (void)event;
    auto* impl = static_cast<hoverdict::MacRegionSelectionOverlay::Impl*>(self.ownerImpl);
    if (impl) impl->hideAll();
}

@end

namespace hoverdict {

MacRegionSelectionOverlay::MacRegionSelectionOverlay() : impl_(std::make_unique<Impl>()) {}
MacRegionSelectionOverlay::~MacRegionSelectionOverlay() { hideImmediate(); }

void MacRegionSelectionOverlay::setCommitCallback(CommitCallback cb) {
    impl_->onCommit = std::move(cb);
}

void MacRegionSelectionOverlay::updateDragRect(const RectI& screenRect, bool dark) {
    @autoreleasepool {
        impl_->dark = dark;
        impl_->showBox(screenRect, dark);
    }
}

void MacRegionSelectionOverlay::startSnipMode(UiLang lang, bool dark) {
    @autoreleasepool {
        impl_->hideAll();
        impl_->dark = dark;
        impl_->snipActive = true;
        impl_->snipDragging = false;

        NSString* hint = macui::nsFromUtf8(trUtf8(lang, StrId::SnipHintBanner));
        NSArray<NSScreen*>* screens = [NSScreen screens];
        NSPoint mouseLoc = [NSEvent mouseLocation];
        HoverDictSnipVeilWindow* activeVeil = nil;
        for (NSUInteger i = 0; i < screens.count; ++i) {
            NSScreen* scr = screens[i];
            HoverDictSnipVeilWindow* w = [[HoverDictSnipVeilWindow alloc]
                initWithContentRect:scr.frame
                          styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                            backing:NSBackingStoreBuffered
                              defer:NO];
            w.ownerImpl = impl_.get();
            w.floatingPanel = YES;
            w.hidesOnDeactivate = NO;
            w.canHide = NO;
            w.worksWhenModal = YES;
            w.level = NSPopUpMenuWindowLevel + 2;
            w.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                   NSWindowCollectionBehaviorFullScreenAuxiliary |
                                   NSWindowCollectionBehaviorTransient |
                                   NSWindowCollectionBehaviorIgnoresCycle;
            w.opaque = NO;
            w.hasShadow = NO;
            w.backgroundColor = [NSColor clearColor];
            w.sharingType = NSWindowSharingNone;

            HoverDictSnipVeilView* v = [[HoverDictSnipVeilView alloc] initWithFrame:NSMakeRect(0, 0, scr.frame.size.width, scr.frame.size.height)];
            v.ownerImpl = impl_.get();
            // Show localized Liquid Glass HUD pill on every display (or cursor's display if >3 monitors)
            BOOL showHint = (screens.count <= 3) || NSPointInRect(mouseLoc, scr.frame);
            v.hintText = showHint ? hint : @"";
            v.isDark = dark;
            v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            if (showHint && hint.length > 0) {
                NSFont* f = macui::uiFont(13.0, NSFontWeightMedium);
                NSSize sz = [hint sizeWithAttributes:@{ NSFontAttributeName : f }];
                CGFloat pillH = 36.0;
                CGFloat pillW = std::ceil(sz.width) + 52.0;
                NSRect pillRect = NSMakeRect((scr.frame.size.width - pillW) * 0.5, 42.0, pillW, pillH);
                NSView* hudGlass = macui::makeGlassSurface(pillRect, pillH * 0.5, /*interactive=*/false,
                                                           nil, NSVisualEffectMaterialHUDWindow);
                NSStackView* hudRow = [[NSStackView alloc] init];
                hudRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                hudRow.alignment = NSLayoutAttributeCenterY;
                hudRow.spacing = 7.0;
                hudRow.edgeInsets = NSEdgeInsetsMake(0, 14, 0, 16);
                hudRow.translatesAutoresizingMaskIntoConstraints = NO;
                if (NSImage* ic = macui::symbolImage(@"viewfinder", nil, 13.5)) {
                    NSImageView* iv = [NSImageView imageViewWithImage:ic];
                    iv.contentTintColor = [NSColor controlAccentColor];
                    [hudRow addArrangedSubview:iv];
                }
                NSTextField* lbl = [NSTextField labelWithString:hint];
                lbl.font = f;
                lbl.textColor = [NSColor labelColor];
                [hudRow addArrangedSubview:lbl];
                macui::attachContentToGlassSurface(hudGlass, hudRow, /*useAutoLayout=*/true);
                [v addSubview:hudGlass];
            }
            w.contentView = v;
            [w orderFrontRegardless];
            impl_->veilWindows.push_back(w);
            if (!activeVeil || NSPointInRect(mouseLoc, scr.frame)) activeVeil = w;
        }
        if (activeVeil) {
            [activeVeil makeKeyAndOrderFront:nil];
        }
        [[NSCursor crosshairCursor] set];

        Impl* raw = impl_.get();
        impl_->localKeyMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^NSEvent*(NSEvent* ev) {
            if (ev.keyCode == 53) {
                raw->hideAll();
                return nil;
            }
            return ev;
        }];
        impl_->globalKeyMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^(NSEvent* ev) {
            if (ev.keyCode == 53) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (raw->snipActive) raw->hideAll();
                });
            }
        }];
    }
}

void MacRegionSelectionOverlay::hideImmediate() {
    @autoreleasepool {
        if (impl_) impl_->hideAll();
    }
}

bool MacRegionSelectionOverlay::isSnipActive() const {
    return impl_ && impl_->snipActive;
}

std::vector<uint32_t> MacRegionSelectionOverlay::windowNumbers() const {
    std::vector<uint32_t> ids;
    if (!impl_) return ids;
    if (impl_->boxWindow && impl_->boxWindow.windowNumber > 0) {
        ids.push_back(static_cast<uint32_t>(impl_->boxWindow.windowNumber));
    }
    for (HoverDictSnipVeilWindow* w : impl_->veilWindows) {
        if (w && w.windowNumber > 0) ids.push_back(static_cast<uint32_t>(w.windowNumber));
    }
    return ids;
}

} // namespace hoverdict
