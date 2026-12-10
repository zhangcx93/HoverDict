#include "platform/display.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <cmath>

namespace hoverdict {
namespace platform {

namespace {

// Converts Cocoa bottom-left screen coordinates to top-left display coordinates.
RectI cocoaRectToTopLeft(NSRect r, CGFloat primaryHeight) {
    int left = static_cast<int>(std::lround(r.origin.x));
    int top = static_cast<int>(std::lround(primaryHeight - (r.origin.y + r.size.height)));
    int right = static_cast<int>(std::lround(r.origin.x + r.size.width));
    int bottom = static_cast<int>(std::lround(primaryHeight - r.origin.y));
    return { left, top, right, bottom };
}

} // namespace

uint32_t getDpiAtPoint(PointI pt) {
    @autoreleasepool {
        NSArray<NSScreen*>* screens = [NSScreen screens];
        if (screens.count == 0) return 96;
        CGFloat primaryH = screens[0].frame.size.height;
        for (NSScreen* scr in screens) {
            RectI r = cocoaRectToTopLeft(scr.frame, primaryH);
            if (r.contains(pt.x, pt.y)) {
                return static_cast<uint32_t>(std::lround(scr.backingScaleFactor * 96.0));
            }
        }
        return static_cast<uint32_t>(std::lround(screens[0].backingScaleFactor * 96.0));
    }
}

CursorDisplayInfo getCursorDisplayInfo() {
    CursorDisplayInfo info{};
    @autoreleasepool {
        CGEventRef ev = CGEventCreate(nullptr);
        if (ev) {
            CGPoint pt = CGEventGetLocation(ev);
            CFRelease(ev);
            info.cursor = { static_cast<int>(std::lround(pt.x)), static_cast<int>(std::lround(pt.y)) };
        }
        NSArray<NSScreen*>* screens = [NSScreen screens];
        if (screens.count > 0) {
            CGFloat primaryH = screens[0].frame.size.height;
            NSScreen* chosen = screens[0];
            for (NSScreen* scr in screens) {
                if (cocoaRectToTopLeft(scr.frame, primaryH).contains(info.cursor.x, info.cursor.y)) {
                    chosen = scr;
                    break;
                }
            }
            info.dpi = static_cast<uint32_t>(std::lround(chosen.backingScaleFactor * 96.0));
            info.monitorRect = cocoaRectToTopLeft(chosen.frame, primaryH);
            info.workRect = cocoaRectToTopLeft(chosen.visibleFrame, primaryH);
        }
    }
    return info;
}

WordHighlightAnchor captureWordHighlightAnchor(const CapturedImage& capInfo, const RectI& /*wordRect*/) {
    WordHighlightAnchor a;
    a.isFullscreenApp = capInfo.isFullscreenApp;
    a.targetRootHandle = capInfo.targetRootHwnd;
    a.initialForegroundHandle = capInfo.foregroundHwnd;
    a.initialWindowRect = capInfo.context.targetWindowRect;
    a.hasInitialWindowRect = !a.initialWindowRect.empty();
    a.preferDxgiWatch = false;
    a.enableContentWatch = true;

    @autoreleasepool {
        if (a.initialForegroundHandle == 0) {
            NSRunningApplication* front = [[NSWorkspace sharedWorkspace] frontmostApplication];
            if (front) a.initialForegroundHandle = static_cast<uintptr_t>(front.processIdentifier);
        }
    }
    return a;
}

} // namespace platform
} // namespace hoverdict
