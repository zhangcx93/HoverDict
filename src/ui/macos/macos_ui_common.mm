#import "ui/macos/macos_ui_common.h"

#include <cmath>

namespace {

// AppKitDefined event subtypes emitted by macOS WindowServer for server-side window drags
// (dispatched by -[NSApplication _handleAppKitDefinedEvent:]).
constexpr short kAppKitSubtypeWindowMoveStart = 20;
constexpr short kAppKitSubtypeWindowMoveEnd = 21;

struct ServerDragGuard {
    bool active = false;
    NSInteger windowNumber = 0;
    NSPoint location = NSZeroPoint;
    CFAbsoluteTime startedAt = 0.0;
    id eventMonitor = nil;

    static ServerDragGuard& shared() {
        static ServerDragGuard instance;
        return instance;
    }

    void clear() {
        active = false;
        windowNumber = 0;
        location = NSZeroPoint;
        startedAt = 0.0;
    }

    void ensureMonitorInstalled() {
        if (eventMonitor) return;
        const NSEventMask mask = NSEventMaskAppKitDefined | NSEventMaskLeftMouseUp;
        eventMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask
                                                             handler:^NSEvent*(NSEvent* ev) {
            if (ev.type == NSEventTypeAppKitDefined) {
                const short sub = ev.subtype;
                if (sub == kAppKitSubtypeWindowMoveStart) {
                    active = true;
                    windowNumber = ev.windowNumber;
                    location = ev.locationInWindow;
                    startedAt = CFAbsoluteTimeGetCurrent();
                } else if (sub == kAppKitSubtypeWindowMoveEnd) {
                    if (!active || ev.windowNumber == windowNumber) {
                        clear();
                    }
                } else if (sub == NSEventSubtypeApplicationDeactivated) {
                    clear();
                }
            } else if (ev.type == NSEventTypeLeftMouseUp) {
                clear();
            }
            return ev;
        }];
    }

    bool shouldSuppressDuplicateDrag(NSWindow* win, NSEvent* ev) const {
        if (!active || !win || !ev) return false;
        if (ev.type != NSEventTypeLeftMouseDown) return false;
        if (win.windowNumber != windowNumber) return false;
        if (std::fabs(CFAbsoluteTimeGetCurrent() - startedAt) > 0.5) return false;
        const NSPoint pt = ev.locationInWindow;
        return std::fabs(pt.x - location.x) <= 2.0 && std::fabs(pt.y - location.y) <= 2.0;
    }
};

} // namespace

@implementation HoverDictStandardWindow

- (instancetype)initWithContentRect:(NSRect)contentRect
                          styleMask:(NSWindowStyleMask)style
                            backing:(NSBackingStoreType)backingStoreType
                              defer:(BOOL)flag {
    self = [super initWithContentRect:contentRect styleMask:style backing:backingStoreType defer:flag];
    if (self) {
        ServerDragGuard::shared().ensureMonitorInstalled();
    }
    return self;
}

- (void)performWindowDragWithEvent:(NSEvent*)event {
    // On macOS 26/27 (NSAppDeferWindowWillMove), windows with titlebarAppearsTransparent = YES
    // receive BOTH a WindowServer server-side drag start (AppKitDefined subtype 20) and a
    // LeftMouseDown event that causes -[NSWindow _handleLeftMouseDownEvent:isDelayedEvent:] /
    // -[NSWindow mouseDown:] to redundantly invoke performWindowDragWithEvent:. Starting a
    // second drag cancels the first with subtype 21, tripping AppKit's deferred-move monitor
    // into _windowFailedToMoveWithEvent: so _windowIsBeingMoved stays NO for the entire drag
    // and crossing displays triggers _setFrameAfterMove: screen remapping (offsetting the window).
    if (ServerDragGuard::shared().shouldSuppressDuplicateDrag(self, event)) {
        return;
    }
    [super performWindowDragWithEvent:event];
}

@end
