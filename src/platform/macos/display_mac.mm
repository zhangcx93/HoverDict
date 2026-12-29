#include "platform/display.h"
#include "platform/platform.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace hoverdict {
namespace platform {

namespace {

RectI cgRectToRectI(CGRect r) {
    int l = static_cast<int>(std::lround(r.origin.x));
    int t = static_cast<int>(std::lround(r.origin.y));
    int right = static_cast<int>(std::lround(r.origin.x + r.size.width));
    int bottom = static_cast<int>(std::lround(r.origin.y + r.size.height));
    return { l, t, std::max(l + 1, right), std::max(t + 1, bottom) };
}

RectI cocoaRectToTopLeft(NSRect r, CGFloat primaryHeight) {
    int left = static_cast<int>(std::lround(r.origin.x));
    int top = static_cast<int>(std::lround(primaryHeight - (r.origin.y + r.size.height)));
    int right = static_cast<int>(std::lround(r.origin.x + r.size.width));
    int bottom = static_cast<int>(std::lround(primaryHeight - r.origin.y));
    return { left, top, std::max(left + 1, right), std::max(top + 1, bottom) };
}

float queryBackingScaleForDisplay(CGDirectDisplayID did) {
    CGRect bounds = CGDisplayBounds(did);
    if (bounds.size.width > 1.0) {
        if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did)) {
            size_t pxW = CGDisplayModeGetPixelWidth(mode);
            CGDisplayModeRelease(mode);
            if (pxW > 0) {
                double ratio = static_cast<double>(pxW) / bounds.size.width;
                if (ratio >= 1.0 && ratio <= 4.0) {
                    return static_cast<float>(ratio);
                }
            }
        }
    }
    return 1.0f;
}

std::mutex& workRectCacheMutex() {
    static std::mutex mu;
    return mu;
}

std::unordered_map<uint32_t, RectI>& workRectCache() {
    static std::unordered_map<uint32_t, RectI> cache;
    return cache;
}

std::atomic<uint64_t>& workRectCacheRefreshedAtMs() {
    static std::atomic<uint64_t> ts{ 0 };
    return ts;
}

void refreshWorkRectCacheOnMainThread(bool force = true) {
    if (![NSThread isMainThread]) return;
    const uint64_t now = monotonicMs();
    if (!force) {
        const uint64_t last = workRectCacheRefreshedAtMs().load(std::memory_order_acquire);
        if (last != 0 && now >= last && (now - last) < 2000ULL) return;
    }
    @autoreleasepool {
        NSArray<NSScreen*>* screens = [NSScreen screens];
        if (screens.count == 0) return;
        CGFloat primaryH = CGDisplayBounds(CGMainDisplayID()).size.height;
        if (primaryH <= 0.0) primaryH = screens[0].frame.size.height;

        std::unordered_map<uint32_t, RectI> next;
        for (NSScreen* scr in screens) {
            NSNumber* num = scr.deviceDescription[@"NSScreenNumber"];
            if (!num) continue;
            uint32_t did = static_cast<uint32_t>([num unsignedIntValue]);
            next[did] = cocoaRectToTopLeft(scr.visibleFrame, primaryH);
        }
        {
            std::lock_guard<std::mutex> lk(workRectCacheMutex());
            workRectCache() = std::move(next);
        }
        workRectCacheRefreshedAtMs().store(now, std::memory_order_release);
    }
}

CGDirectDisplayID findDisplayAtPoint(PointI pt) {
    CGDirectDisplayID displays[16]{};
    uint32_t count = 0;
    if (CGGetActiveDisplayList(16, displays, &count) == kCGErrorSuccess && count > 0) {
        for (uint32_t i = 0; i < count; ++i) {
            RectI r = cgRectToRectI(CGDisplayBounds(displays[i]));
            if (r.contains(pt.x, pt.y)) return displays[i];
        }
        // Fallback to nearest display center when cursor is clamped on a display seam.
        CGDirectDisplayID best = displays[0];
        double bestDist = 1e30;
        for (uint32_t i = 0; i < count; ++i) {
            RectI r = cgRectToRectI(CGDisplayBounds(displays[i]));
            double cx = std::clamp(static_cast<double>(pt.x), static_cast<double>(r.left), static_cast<double>(r.right));
            double cy = std::clamp(static_cast<double>(pt.y), static_cast<double>(r.top), static_cast<double>(r.bottom));
            double dx = pt.x - cx, dy = pt.y - cy;
            double d = dx * dx + dy * dy;
            if (d < bestDist) { bestDist = d; best = displays[i]; }
        }
        return best;
    }
    return CGMainDisplayID();
}

} // namespace

uint32_t getDpiAtPoint(PointI /*pt*/) {
    // On macOS, Quartz & AppKit screen coordinates are global points (1 pt == 1 DIP),
    // so screen-coordinate space is always 96 DPI (scale 1.0). Native Retina density is
    // exposed via CursorDisplayInfo::backingScale and CapturedImage::pixelScale.
    return 96u;
}

void refreshDisplayCache() {
    refreshWorkRectCacheOnMainThread(/*force=*/true);
}

CursorDisplayInfo getDisplayInfoAtPoint(PointI pt) {
    CursorDisplayInfo info{};
    info.cursor = pt;
    info.dpi = 96u;

    refreshWorkRectCacheOnMainThread(/*force=*/false);

    CGDirectDisplayID did = findDisplayAtPoint(pt);
    info.displayId = static_cast<uint32_t>(did);
    CGRect bounds = CGDisplayBounds(did);
    info.monitorRect = cgRectToRectI(bounds);
    info.backingScale = queryBackingScaleForDisplay(did);

    bool foundWork = false;
    {
        std::lock_guard<std::mutex> lk(workRectCacheMutex());
        auto it = workRectCache().find(static_cast<uint32_t>(did));
        if (it != workRectCache().end() && !it->second.empty()) {
            info.workRect = it->second;
            foundWork = true;
        }
    }
    if (!foundWork) {
        info.workRect = info.monitorRect;
        if (did == CGMainDisplayID() && info.workRect.height() > 64) {
            info.workRect.top += 25; // Safe menu-bar inset before main thread caches NSScreen.visibleFrame
        }
    }
    return info;
}

CursorDisplayInfo getCursorDisplayInfo() {
    PointI pt{};
    if (CGEventRef ev = CGEventCreate(nullptr)) {
        CGPoint loc = CGEventGetLocation(ev);
        CFRelease(ev);
        pt = { static_cast<int>(std::lround(loc.x)), static_cast<int>(std::lround(loc.y)) };
    }
    return getDisplayInfoAtPoint(pt);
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
    a.disablePixelWatch = a.isFullscreenApp;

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
