#include "ui/macos/macos_status_menu.h"
#include "platform/platform.h"
#include "ui/macos/macos_ui_common.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>

namespace {

constexpr CGFloat kMenuPadX = 5.0;
constexpr CGFloat kMenuPadY = 5.0;
constexpr CGFloat kRowHeight = 24.0;
constexpr CGFloat kSepHeight = 9.0;
constexpr CGFloat kRowInsetX = 6.0;
constexpr CGFloat kCheckColW = 18.0;
constexpr CGFloat kShortcutGap = 18.0;
constexpr CGFloat kCornerRadius = 12.0;
constexpr CGFloat kMinWidth = 228.0;
constexpr CGFloat kMaxWidth = 372.0;

struct RowLayout {
    size_t entryIdx = 0;
    NSRect rect = NSZeroRect;
    NSString* nsTitle = nil;
    NSString* nsKey = nil;
    CGFloat titleH = 0.0;
    CGFloat keyW = 0.0;
    CGFloat keyH = 0.0;
};

} // namespace

@interface HoverDictStatusMenuView : NSView {
@public
    std::vector<hoverdict::MacStatusMenuEntry> _entries;
    std::vector<RowLayout> _rows;
    int _hoveredIdx;
    std::function<void(size_t)> _onActivate;
}
- (void)setEntries:(std::vector<hoverdict::MacStatusMenuEntry>)entries
        outSize:(NSSize*)outSize;
- (void)moveHighlightBy:(int)delta;
- (void)activateHighlighted;
@end

@implementation HoverDictStatusMenuView

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        _hoveredIdx = -1;
        self.wantsLayer = YES;
        self.layer.cornerRadius = kCornerRadius;
        self.layer.masksToBounds = YES;
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea* ta in [self.trackingAreas copy]) {
        [self removeTrackingArea:ta];
    }
    NSTrackingAreaOptions opts = NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                 NSTrackingActiveAlways | NSTrackingInVisibleRect;
    [self addTrackingArea:[[NSTrackingArea alloc] initWithRect:self.bounds options:opts owner:self userInfo:nil]];
}

- (void)setEntries:(std::vector<hoverdict::MacStatusMenuEntry>)entries
           outSize:(NSSize*)outSize {
    _entries = std::move(entries);
    _rows.clear();
    _hoveredIdx = -1;

    NSFont* titleFont = [NSFont menuFontOfSize:13.0];
    NSFont* keyFont = [NSFont menuFontOfSize:12.5];
    NSDictionary* titleAttrs = @{ NSFontAttributeName : titleFont };
    NSDictionary* keyAttrs = @{ NSFontAttributeName : keyFont };

    bool anyCheckable = false;
    for (const auto& e : _entries) {
        if (!e.isSeparator && e.checkable) { anyCheckable = true; break; }
    }
    const CGFloat leftGutter = anyCheckable ? kCheckColW : 4.0;

    CGFloat maxRowW = kMinWidth;
    CGFloat y = kMenuPadY;
    for (size_t i = 0; i < _entries.size(); ++i) {
        const auto& e = _entries[i];
        if (e.isSeparator) {
            _rows.push_back({ i, NSMakeRect(0, y, 0, kSepHeight), nil, nil, 0.0, 0.0, 0.0 });
            y += kSepHeight;
        } else {
            NSString* nsTitle = hoverdict::macui::nsFromUtf8(e.title);
            NSSize ts = [nsTitle sizeWithAttributes:titleAttrs];
            CGFloat w = kMenuPadX * 2.0 + kRowInsetX * 2.0 + leftGutter +
                        std::ceil(ts.width) + 10.0;
            NSString* nsKey = nil;
            NSSize ks = NSZeroSize;
            if (!e.shortcutHint.empty()) {
                nsKey = hoverdict::macui::nsFromUtf8(e.shortcutHint);
                ks = [nsKey sizeWithAttributes:keyAttrs];
                w += kShortcutGap + std::ceil(ks.width);
            }
            maxRowW = std::max(maxRowW, w);
            _rows.push_back({ i, NSMakeRect(0, y, 0, kRowHeight), nsTitle, nsKey, ts.height, std::ceil(ks.width), ks.height });
            y += kRowHeight;
        }
    }
    y += kMenuPadY;

    const CGFloat finalW = std::clamp(std::ceil(maxRowW), kMinWidth, kMaxWidth);
    for (auto& r : _rows) {
        r.rect.size.width = finalW;
    }
    if (outSize) *outSize = NSMakeSize(finalW, std::ceil(y));
    [self setNeedsDisplay:YES];
}

- (int)hitTestRowAtPoint:(NSPoint)pt {
    for (size_t i = 0; i < _rows.size(); ++i) {
        const auto& r = _rows[i];
        if (_entries[r.entryIdx].isSeparator) continue;
        if (NSPointInRect(pt, r.rect)) return static_cast<int>(r.entryIdx);
    }
    return -1;
}

- (void)mouseMoved:(NSEvent*)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    int idx = [self hitTestRowAtPoint:pt];
    if (idx != _hoveredIdx) {
        _hoveredIdx = idx;
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    if (_hoveredIdx != -1) {
        _hoveredIdx = -1;
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseDown:(NSEvent*)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    int idx = [self hitTestRowAtPoint:pt];
    if (idx != _hoveredIdx) {
        _hoveredIdx = idx;
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseDragged:(NSEvent*)event {
    [self mouseMoved:event];
}

- (void)mouseUp:(NSEvent*)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    int idx = [self hitTestRowAtPoint:pt];
    if (idx >= 0 && static_cast<size_t>(idx) < _entries.size() && !_entries[static_cast<size_t>(idx)].isSeparator) {
        if (_onActivate) _onActivate(static_cast<size_t>(idx));
    }
}

- (void)moveHighlightBy:(int)delta {
    if (_entries.empty()) return;
    int n = static_cast<int>(_entries.size());
    int cur = _hoveredIdx;
    for (int step = 0; step < n; ++step) {
        if (cur < 0) cur = (delta > 0) ? 0 : (n - 1);
        else cur = (cur + delta + n) % n;
        if (!_entries[static_cast<size_t>(cur)].isSeparator) {
            _hoveredIdx = cur;
            [self setNeedsDisplay:YES];
            return;
        }
    }
}

- (void)activateHighlighted {
    if (_hoveredIdx >= 0 && static_cast<size_t>(_hoveredIdx) < _entries.size() &&
        !_entries[static_cast<size_t>(_hoveredIdx)].isSeparator) {
        if (_onActivate) _onActivate(static_cast<size_t>(_hoveredIdx));
    }
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    const BOOL isDark = hoverdict::macui::isDarkAppearance(self.effectiveAppearance);

    // Subtle outer hairline matching native macOS popover/menu chrome
    NSBezierPath* border = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5)
                                                           xRadius:kCornerRadius - 0.5
                                                           yRadius:kCornerRadius - 0.5];
    [[NSColor colorWithWhite:(isDark ? 1.0 : 0.0) alpha:(isDark ? 0.16 : 0.10)] setStroke];
    border.lineWidth = 0.8;
    [border stroke];

    bool anyCheckable = false;
    for (const auto& e : _entries) {
        if (!e.isSeparator && e.checkable) { anyCheckable = true; break; }
    }
    const CGFloat leftGutter = anyCheckable ? kCheckColW : 4.0;

    NSFont* titleFont = [NSFont menuFontOfSize:13.0];
    NSFont* keyFont = [NSFont menuFontOfSize:12.5];
    NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
    ps.lineBreakMode = NSLineBreakByTruncatingTail;

    NSColor* sepColor = [NSColor colorWithWhite:(isDark ? 1.0 : 0.0) alpha:(isDark ? 0.14 : 0.10)];
    NSColor* textNormal = [NSColor labelColor];
    NSColor* keyNormal = [NSColor secondaryLabelColor];
    NSColor* textSelected = [NSColor alternateSelectedControlTextColor];
    NSColor* keySelected = [[NSColor alternateSelectedControlTextColor] colorWithAlphaComponent:0.78];

    for (const auto& r : _rows) {
        const auto& e = _entries[r.entryIdx];
        if (e.isSeparator) {
            CGFloat lineY = std::floor(NSMidY(r.rect)) + 0.5;
            [sepColor setFill];
            NSRectFillUsingOperation(NSMakeRect(kMenuPadX + 9.0, lineY, self.bounds.size.width - (kMenuPadX + 9.0) * 2.0, 1.0),
                                     NSCompositingOperationSourceOver);
            continue;
        }

        const bool sel = (static_cast<int>(r.entryIdx) == _hoveredIdx);
        NSRect pillRect = NSMakeRect(kMenuPadX, r.rect.origin.y, self.bounds.size.width - kMenuPadX * 2.0, r.rect.size.height);
        if (sel) {
            [[NSColor selectedContentBackgroundColor] setFill];
            [[NSBezierPath bezierPathWithRoundedRect:pillRect xRadius:6.0 yRadius:6.0] fill];
        }

        const CGFloat textX = kMenuPadX + kRowInsetX + leftGutter;
        CGFloat rightLimit = self.bounds.size.width - kMenuPadX - kRowInsetX - 2.0;

        if (e.checkable && e.checked) {
            CGContextRef cg = [[NSGraphicsContext currentContext] CGContext];
            if (cg) {
                const CGFloat cx = kMenuPadX + kRowInsetX + 2.0;
                const CGFloat cy = r.rect.origin.y + r.rect.size.height * 0.5;
                CGContextSaveGState(cg);
                [(sel ? textSelected : textNormal) setStroke];
                CGContextSetLineWidth(cg, 1.65);
                CGContextSetLineCap(cg, kCGLineCapRound);
                CGContextSetLineJoin(cg, kCGLineJoinRound);
                CGContextBeginPath(cg);
                CGContextMoveToPoint(cg, cx + 0.5, cy + 0.3);
                CGContextAddLineToPoint(cg, cx + 3.4, cy + 3.3);
                CGContextAddLineToPoint(cg, cx + 8.8, cy - 3.3);
                CGContextStrokePath(cg);
                CGContextRestoreGState(cg);
            }
        }

        if (r.nsKey) {
            NSDictionary* kAttrs = @{
                NSFontAttributeName : keyFont,
                NSForegroundColorAttributeName : (sel ? keySelected : keyNormal)
            };
            CGFloat kx = rightLimit - r.keyW;
            CGFloat ky = r.rect.origin.y + std::round((r.rect.size.height - r.keyH) * 0.5) - 0.5;
            [r.nsKey drawAtPoint:NSMakePoint(kx, ky) withAttributes:kAttrs];
            rightLimit = kx - 10.0;
        }

        NSString* nsTitle = r.nsTitle ? r.nsTitle : hoverdict::macui::nsFromUtf8(e.title);
        NSDictionary* tAttrs = @{
            NSFontAttributeName : titleFont,
            NSForegroundColorAttributeName : (sel ? textSelected : textNormal),
            NSParagraphStyleAttributeName : ps
        };
        CGFloat ty = r.rect.origin.y + std::round((r.rect.size.height - r.titleH) * 0.5) - 0.5;
        NSRect tRect = NSMakeRect(textX, ty, std::max<CGFloat>(20.0, rightLimit - textX), std::ceil(r.titleH) + 2.0);
        [nsTitle drawInRect:tRect withAttributes:tAttrs];
    }
}

@end

namespace hoverdict {

struct MacStatusMenuPanel::Impl {
    NSPanel* panel = nil;
    NSView* glassSurface = nil;
    HoverDictStatusMenuView* menuView = nil;
    NSStatusBarButton* __weak anchorButton = nil;
    id globalMonitor = nil;
    id localMonitor = nil;
    uint64_t lastCloseMs = 0;
    uint64_t suppressToggleUntilMs = 0;
    NSRect lastAnchorRect = NSZeroRect;
    CGFloat lastAnchorX = 0.0;
    bool visible = false;
    std::function<void()> onHidden;

    void removeMonitors() {
        if (globalMonitor) {
            [NSEvent removeMonitor:globalMonitor];
            globalMonitor = nil;
        }
        if (localMonitor) {
            [NSEvent removeMonitor:localMonitor];
            localMonitor = nil;
        }
    }

    void ensurePanel() {
        if (panel) return;
        NSRect frame = NSMakeRect(0, 0, kMinWidth, 160);
        panel = [[NSPanel alloc] initWithContentRect:frame
                                           styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                                             backing:NSBackingStoreBuffered
                                               defer:NO];
        panel.floatingPanel = YES;
        panel.hidesOnDeactivate = NO;
        panel.canHide = NO;
        panel.worksWhenModal = YES;
        panel.level = NSPopUpMenuWindowLevel + 2;
        panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                   NSWindowCollectionBehaviorFullScreenAuxiliary |
                                   NSWindowCollectionBehaviorTransient |
                                   NSWindowCollectionBehaviorIgnoresCycle;
        panel.opaque = NO;
        panel.hasShadow = YES;
        panel.backgroundColor = [NSColor clearColor];
        panel.ignoresMouseEvents = NO;
        panel.sharingType = NSWindowSharingNone;
        panel.acceptsMouseMovedEvents = NO;

        NSRect bounds = NSMakeRect(0, 0, frame.size.width, frame.size.height);
        glassSurface = macui::makeGlassSurface(bounds, kCornerRadius, /*interactive=*/false,
                                               nil, NSVisualEffectMaterialMenu);
        glassSurface.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

        menuView = [[HoverDictStatusMenuView alloc] initWithFrame:bounds];
        menuView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

        NSView* container = [[NSView alloc] initWithFrame:bounds];
        container.wantsLayer = YES;
        container.layer.cornerRadius = kCornerRadius;
        container.layer.masksToBounds = YES;
        [container addSubview:glassSurface];
        [container addSubview:menuView];
        panel.contentView = container;
    }

    void hidePanel() {
        const bool wasVisible = visible;
        removeMonitors();
        if (anchorButton) {
            anchorButton.highlighted = NO;
            anchorButton = nil;
        }
        if (panel && visible) {
            panel.acceptsMouseMovedEvents = NO;
            [panel orderOut:nil];
        }
        visible = false;
        lastCloseMs = platform::monotonicMs();
        if (wasVisible && onHidden) onHidden();
    }

    void installMonitors() {
        removeMonitors();
        Impl* rawSelf = this;

        auto handleOutsideDown = [rawSelf](NSPoint pt) {
            if (!rawSelf || !rawSelf->visible || !rawSelf->panel) return;
            if (NSPointInRect(pt, rawSelf->panel.frame)) return;
            // If the user clicked back on the menu bar status icon itself, suppress the follow-up
            // button mouseUp action so even a slow click toggles closed cleanly instead of reopening.
            bool clickedStatusIcon = (!NSIsEmptyRect(rawSelf->lastAnchorRect) &&
                                      NSPointInRect(pt, NSInsetRect(rawSelf->lastAnchorRect, -12.0, -8.0)));
            if (!clickedStatusIcon && rawSelf->panel.screen) {
                NSRect sf = rawSelf->panel.screen.frame;
                if (pt.y >= NSMaxY(sf) - 42.0 && std::fabs(pt.x - rawSelf->lastAnchorX) <= 28.0) {
                    clickedStatusIcon = true;
                }
            }
            if (clickedStatusIcon) {
                rawSelf->suppressToggleUntilMs = platform::monotonicMs() + 1000ULL;
            }
            rawSelf->hidePanel();
        };

        NSEventMask clickMask = NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown;
        globalMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:clickMask handler:^(NSEvent* /*ev*/) {
            handleOutsideDown([NSEvent mouseLocation]);
        }];
        localMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:(clickMask | NSEventMaskKeyDown)
                                                             handler:^NSEvent*(NSEvent* ev) {
            if (!rawSelf || !rawSelf->visible || !rawSelf->panel) return ev;
            if (ev.type == NSEventTypeKeyDown) {
                if (ev.keyCode == 53) { // Escape
                    rawSelf->hidePanel();
                    return nil;
                }
                if (ev.keyCode == 125) { // Down arrow
                    [rawSelf->menuView moveHighlightBy:1];
                    return nil;
                }
                if (ev.keyCode == 126) { // Up arrow
                    [rawSelf->menuView moveHighlightBy:-1];
                    return nil;
                }
                if (ev.keyCode == 36 || ev.keyCode == 76) { // Return / Enter
                    [rawSelf->menuView activateHighlighted];
                    return nil;
                }
                return ev;
            }
            handleOutsideDown([NSEvent mouseLocation]);
            return ev;
        }];
    }
};

MacStatusMenuPanel::MacStatusMenuPanel() : impl_(std::make_unique<Impl>()) {}
MacStatusMenuPanel::~MacStatusMenuPanel() {
    @autoreleasepool {
        if (impl_) {
            impl_->hidePanel();
            impl_->panel = nil;
        }
    }
}

void MacStatusMenuPanel::toggle(NSStatusBarButton* anchorButton,
                                std::vector<MacStatusMenuEntry> entries,
                                const std::string& themePref) {
    @autoreleasepool {
        if (impl_->visible) {
            impl_->hidePanel();
            return;
        }
        const uint64_t nowMs = platform::monotonicMs();
        if (nowMs < impl_->suppressToggleUntilMs || (nowMs - impl_->lastCloseMs) < 140) {
            impl_->suppressToggleUntilMs = 0;
            return;
        }

        impl_->ensurePanel();
        macui::applyWindowAppearanceForTheme(impl_->panel, themePref);

        NSSize menuSize = NSMakeSize(kMinWidth, 160);
        [impl_->menuView setEntries:std::move(entries) outSize:&menuSize];

        Impl* rawImpl = impl_.get();
        impl_->menuView->_onActivate = [rawImpl](size_t idx) {
            if (!rawImpl || !rawImpl->menuView) return;
            if (idx >= rawImpl->menuView->_entries.size()) return;
            auto action = rawImpl->menuView->_entries[idx].action;
            rawImpl->hidePanel();
            if (action) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    action();
                });
            }
        };

        // Locate exact screen & anchor coordinate using NSEvent.mouseLocation (reliable even under
        // macOS Tahoe MenuBarAgent remote status items and auto-hidden fullscreen menu bars).
        NSPoint mouse = [NSEvent mouseLocation];
        NSScreen* targetScreen = nil;
        for (NSScreen* sc in [NSScreen screens]) {
            if (NSPointInRect(mouse, sc.frame)) {
                targetScreen = sc;
                break;
            }
        }
        if (!targetScreen) targetScreen = [NSScreen mainScreen];

        NSRect screenFrame = targetScreen ? targetScreen.frame : NSMakeRect(0, 0, 1440, 900);
        NSRect visFrame = targetScreen ? targetScreen.visibleFrame : screenFrame;

        CGFloat anchorX = mouse.x - 14.0;
        CGFloat anchorTopY = NSMaxY(visFrame) - 4.0;
        if (NSMaxY(screenFrame) - NSMaxY(visFrame) < 16.0) {
            // Auto-hidden menu bar (e.g. fullscreen Space): place right below the revealed menu bar.
            anchorTopY = std::min<CGFloat>(mouse.y - 8.0, NSMaxY(screenFrame) - 32.0);
        }

        impl_->lastAnchorRect = NSZeroRect;
        impl_->lastAnchorX = mouse.x;
        if (anchorButton && anchorButton.window) {
            NSRect btnInWin = [anchorButton convertRect:anchorButton.bounds toView:nil];
            NSRect btnScreen = [anchorButton.window convertRectToScreen:btnInWin];
            if (btnScreen.size.width > 0.0 && btnScreen.size.height > 0.0 &&
                NSPointInRect(mouse, NSInsetRect(btnScreen, -48.0, -48.0))) {
                anchorX = NSMinX(btnScreen);
                anchorTopY = NSMinY(btnScreen) - 4.0;
                impl_->lastAnchorRect = btnScreen;
                impl_->lastAnchorX = NSMidX(btnScreen);
            }
        }

        CGFloat panelX = std::clamp(anchorX,
                                    NSMinX(screenFrame) + 6.0,
                                    std::max(NSMinX(screenFrame) + 6.0, NSMaxX(screenFrame) - menuSize.width - 6.0));
        CGFloat panelY = std::clamp(anchorTopY - menuSize.height,
                                    NSMinY(screenFrame) + 6.0,
                                    std::max(NSMinY(screenFrame) + 6.0, NSMaxY(screenFrame) - menuSize.height - 4.0));

        NSRect panelFrame = NSMakeRect(std::round(panelX), std::round(panelY), menuSize.width, menuSize.height);
        [impl_->panel setFrame:panelFrame display:NO];
        NSRect bounds = NSMakeRect(0, 0, menuSize.width, menuSize.height);
        impl_->panel.contentView.frame = bounds;
        impl_->glassSurface.frame = bounds;
        impl_->menuView.frame = bounds;
        [impl_->menuView setNeedsDisplay:YES];

        impl_->anchorButton = anchorButton;
        if (anchorButton) anchorButton.highlighted = YES;
        impl_->visible = true;
        impl_->panel.acceptsMouseMovedEvents = YES;
        [impl_->panel orderFrontRegardless];
        impl_->installMonitors();
    }
}

void MacStatusMenuPanel::setHiddenCallback(std::function<void()> cb) {
    if (impl_) impl_->onHidden = std::move(cb);
}

void MacStatusMenuPanel::hide() {
    @autoreleasepool {
        if (impl_) impl_->hidePanel();
    }
}

bool MacStatusMenuPanel::isVisible() const {
    return impl_ && impl_->visible;
}

uint32_t MacStatusMenuPanel::windowNumber() const {
    if (!impl_ || !impl_->visible || !impl_->panel || !impl_->panel.isVisible) return 0;
    NSInteger wn = impl_->panel.windowNumber;
    return wn > 0 ? static_cast<uint32_t>(wn) : 0;
}

} // namespace hoverdict
