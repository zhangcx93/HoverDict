#include "capture/macos/screen_capture_mac.h"
#include "common/log.h"
#include "platform/display.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hoverdict {

namespace {

bool captureRectCoreGraphics(const RectI& roi, CapturedImage& outImg) {
    if (roi.empty()) return false;
    @autoreleasepool {
        // TODO(macos-dev): Upgrade to ScreenCaptureKit (SCShareableContent / SCScreenshotManager)
        // on macOS 14+ to avoid CGWindowListCreateImage deprecation warnings and exclude HoverDict windows cleanly.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CGRect cgRect = CGRectMake(roi.left, roi.top, roi.width(), roi.height());
        CGImageRef cgImg = CGWindowListCreateImage(
            cgRect, kCGWindowListOptionOnScreenOnly, kCGNullWindowID, kCGWindowImageBestResolution);
#pragma clang diagnostic pop
        if (!cgImg) {
            logWarn("macOS screen capture failed (check Screen Recording permission in System Settings)");
            return false;
        }

        const size_t w = CGImageGetWidth(cgImg);
        const size_t h = CGImageGetHeight(cgImg);
        if (w == 0 || h == 0) {
            CGImageRelease(cgImg);
            return false;
        }

        outImg.width = static_cast<int>(w);
        outImg.height = static_cast<int>(h);
        outImg.bgra.assign(w * h * 4, 0);

        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGBitmapInfo info = kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst;
        CGContextRef ctx = CGBitmapContextCreate(outImg.bgra.data(), w, h, 8, w * 4, cs, info);
        CGColorSpaceRelease(cs);
        if (!ctx) {
            CGImageRelease(cgImg);
            return false;
        }
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), cgImg);
        CGContextRelease(ctx);
        CGImageRelease(cgImg);
        return true;
    }
}

} // namespace

bool MacScreenCapture::captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg) {
    outImg = CapturedImage{};
    auto disp = platform::getCursorDisplayInfo();
    outImg.cursorX = cursorX;
    outImg.cursorY = cursorY;
    outImg.dpi = disp.dpi;
    outImg.monitorRect = disp.monitorRect;
    outImg.workRect = disp.workRect;

    const int halfW = 600;
    const int halfH = 380;
    RectI roi = clampAndRebalanceRect(cursorX, cursorY, halfW, halfH, disp.monitorRect);
    outImg.screenX = roi.left;
    outImg.screenY = roi.top;

    @autoreleasepool {
        if (NSRunningApplication* front = [[NSWorkspace sharedWorkspace] frontmostApplication]) {
            outImg.foregroundHwnd = static_cast<uintptr_t>(front.processIdentifier);
            if (front.localizedName) outImg.context.processName = std::string([front.localizedName UTF8String]);
            outImg.context.surfaceKind = "window";
        }
    }
    return captureRectCoreGraphics(roi, outImg);
}

bool MacScreenCapture::captureRegion(const RectI& regionRect, CapturedImage& outImg) {
    outImg = CapturedImage{};
    if (regionRect.empty()) return false;
    auto disp = platform::getCursorDisplayInfo();
    outImg.cursorX = (regionRect.left + regionRect.right) / 2;
    outImg.cursorY = (regionRect.top + regionRect.bottom) / 2;
    outImg.dpi = disp.dpi;
    outImg.monitorRect = disp.monitorRect;
    outImg.workRect = disp.workRect;
    outImg.screenX = regionRect.left;
    outImg.screenY = regionRect.top;
    return captureRectCoreGraphics(regionRect, outImg);
}

void MacScreenCapture::invalidate() {
    // No persistent DXGI session to reset on CoreGraphics; ScreenCaptureKit stream invalidation goes here.
}

} // namespace hoverdict
