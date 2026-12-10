#include "capture/macos/screen_capture_mac.h"
#include "common/log.h"
#include "platform/display.h"
#include "platform/platform.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

@interface HoverDictSingleFrameOutput : NSObject <SCStreamOutput>
@property (nonatomic, assign) dispatch_semaphore_t sem;
@property (nonatomic, assign) std::vector<uint8_t>* bgraOut;
@property (nonatomic, assign) int* widthOut;
@property (nonatomic, assign) int* heightOut;
@property (nonatomic, assign) std::atomic<bool>* captured;
@end

@implementation HoverDictSingleFrameOutput

- (void)stream:(SCStream*)stream
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
        ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !sampleBuffer || !CMSampleBufferIsValid(sampleBuffer)) return;
    if (!self.captured || self.captured->exchange(true, std::memory_order_acq_rel)) return;

    CVImageBufferRef imgBuf = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!imgBuf) {
        self.captured->store(false, std::memory_order_release);
        return;
    }

    CVPixelBufferLockBaseAddress(imgBuf, kCVPixelBufferLock_ReadOnly);
    const size_t w = CVPixelBufferGetWidth(imgBuf);
    const size_t h = CVPixelBufferGetHeight(imgBuf);
    const size_t bytesPerRow = CVPixelBufferGetBytesPerRow(imgBuf);
    const uint8_t* src = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(imgBuf));

    if (src && w > 0 && h > 0 && self.bgraOut && self.widthOut && self.heightOut) {
        const size_t dstStride = w * 4;
        self.bgraOut->resize(dstStride * h);
        for (size_t y = 0; y < h; ++y) {
            std::memcpy(self.bgraOut->data() + y * dstStride, src + y * bytesPerRow, dstStride);
        }
        *self.widthOut = static_cast<int>(w);
        *self.heightOut = static_cast<int>(h);
    }
    CVPixelBufferUnlockBaseAddress(imgBuf, kCVPixelBufferLock_ReadOnly);

    if (self.sem) dispatch_semaphore_signal(self.sem);
}

@end

namespace hoverdict {
namespace {

bool copyCgImageToBgra(CGImageRef cgImg, std::vector<uint8_t>& outBgra, int& outW, int& outH) {
    if (!cgImg) return false;
    const size_t w = CGImageGetWidth(cgImg);
    const size_t h = CGImageGetHeight(cgImg);
    if (w == 0 || h == 0) return false;

    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    outBgra.assign(w * h * 4, 0);

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    if (!cs) return false;
    CGBitmapInfo info = kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst;
    CGContextRef ctx = CGBitmapContextCreate(outBgra.data(), w, h, 8, w * 4, cs, info);
    CGColorSpaceRelease(cs);
    if (!ctx) return false;

    CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), cgImg);
    CGContextRelease(ctx);
    return true;
}

void populateWindowContextAtPoint(int x, int y, const RectI& monitorRect,
                                  const std::vector<uint32_t>& overlayWinIds,
                                  CapturedImage& outImg) {
    bool matched = false;
    auto isOverlayWin = [&](uint32_t wid) {
        return wid != 0 && std::find(overlayWinIds.begin(), overlayWinIds.end(), wid) != overlayWinIds.end();
    };

    CFArrayRef winList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (winList) {
        @autoreleasepool {
            NSArray* arr = (__bridge NSArray*)winList;
            for (NSDictionary* info in arr) {
                NSNumber* pidNum = info[(__bridge NSString*)kCGWindowOwnerPID];
                if (!pidNum) continue;

                NSNumber* winIdNum = info[(__bridge NSString*)kCGWindowNumber];
                uint32_t wid = winIdNum ? static_cast<uint32_t>([winIdNum unsignedIntValue]) : 0;
                if (isOverlayWin(wid)) continue;

                NSNumber* layerNum = info[(__bridge NSString*)kCGWindowLayer];
                int layer = layerNum ? [layerNum intValue] : 0;
                if (layer != 0) continue;

                NSNumber* alphaNum = info[(__bridge NSString*)kCGWindowAlpha];
                if (alphaNum && [alphaNum doubleValue] <= 0.01) continue;

                NSDictionary* boundsDict = info[(__bridge NSString*)kCGWindowBounds];
                CGRect b = CGRectZero;
                if (!boundsDict || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &b)) {
                    continue;
                }
                if (b.size.width < 8.0 || b.size.height < 8.0) continue;

                RectI wr{
                    static_cast<int>(std::lround(b.origin.x)),
                    static_cast<int>(std::lround(b.origin.y)),
                    static_cast<int>(std::lround(b.origin.x + b.size.width)),
                    static_cast<int>(std::lround(b.origin.y + b.size.height))
                };
                if (!wr.contains(x, y)) continue;

                if (winIdNum) outImg.targetRootHwnd = static_cast<uintptr_t>(wid);
                outImg.foregroundHwnd = static_cast<uintptr_t>([pidNum intValue]);

                NSString* owner = info[(__bridge NSString*)kCGWindowOwnerName];
                if (owner && owner.length > 0) outImg.context.processName = std::string([owner UTF8String]);
                NSString* title = info[(__bridge NSString*)kCGWindowName];
                if (title && title.length > 0) outImg.context.windowTitle = std::string([title UTF8String]);

                outImg.context.targetWindowRect = wr;
                const bool coversMonitor = !monitorRect.empty() &&
                    wr.left <= monitorRect.left + 4 &&
                    wr.top <= monitorRect.top + 4 &&
                    wr.right >= monitorRect.right - 4 &&
                    wr.bottom >= monitorRect.bottom - 4;
                outImg.isFullscreenApp = coversMonitor;
                outImg.context.surfaceKind = coversMonitor ? "fullscreen" : "window";
                matched = true;
                break;
            }
        }
        CFRelease(winList);
    }

    if (!matched) {
        @autoreleasepool {
            if (NSRunningApplication* front = [[NSWorkspace sharedWorkspace] frontmostApplication]) {
                outImg.foregroundHwnd = static_cast<uintptr_t>(front.processIdentifier);
                if (front.localizedName) outImg.context.processName = std::string([front.localizedName UTF8String]);
            }
        }
        outImg.context.surfaceKind = "desktop";
    }
}

} // namespace

struct MacScreenCapture::Impl {
    std::mutex mu;
    SCShareableContent* cachedContent = nil;
    uint64_t cachedAtMs = 0;
    uint64_t lastPermWarnMs = 0;
    OverlayWindowIdsProvider overlayIdsProvider;

    std::vector<uint32_t> queryOverlayWindowIds() {
        OverlayWindowIdsProvider fn;
        {
            std::lock_guard<std::mutex> lk(mu);
            fn = overlayIdsProvider;
        }
        return fn ? fn() : std::vector<uint32_t>{};
    }

    SCShareableContent* acquireShareableContent(bool forceRefresh) {
        const uint64_t now = platform::monotonicMs();
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!forceRefresh && cachedContent && (now - cachedAtMs) < 1200) {
                return cachedContent;
            }
        }

        __block SCShareableContent* fetched = nil;
        __block NSError* fetchErr = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                   onScreenWindowsOnly:YES
                                                     completionHandler:^(SCShareableContent* content, NSError* error) {
            fetched = content;
            fetchErr = error;
            dispatch_semaphore_signal(sem);
        }];

        dispatch_time_t waitTime = dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(2500LL * NSEC_PER_MSEC));
        if (dispatch_semaphore_wait(sem, waitTime) != 0) {
            logWarn("ScreenCaptureKit SCShareableContent query timed out");
            return nil;
        }
        if (!fetched) {
            if (now - lastPermWarnMs > 5000) {
                lastPermWarnMs = now;
                std::string msg = (fetchErr && fetchErr.localizedDescription)
                    ? std::string([fetchErr.localizedDescription UTF8String])
                    : "Screen Recording permission required";
                logWarn("ScreenCaptureKit shareable content unavailable: " + msg);
            }
            return nil;
        }

        std::lock_guard<std::mutex> lk(mu);
        cachedContent = fetched;
        cachedAtMs = platform::monotonicMs();
        return cachedContent;
    }

    void invalidateCache() {
        std::lock_guard<std::mutex> lk(mu);
        cachedContent = nil;
        cachedAtMs = 0;
    }

    bool captureRectScreenCaptureKit(const RectI& roi, uint32_t targetDisplayId, float backingScale,
                                     const std::vector<uint32_t>& overlayWinIds, CapturedImage& outImg) {
        if (roi.empty()) return false;
        @autoreleasepool {
            if (!CGPreflightScreenCaptureAccess()) {
                const uint64_t now = platform::monotonicMs();
                if (now - lastPermWarnMs > 5000) {
                    lastPermWarnMs = now;
                    logWarn("macOS Screen Recording permission not granted; open Onboarding/Settings to enable it.");
                }
                return false;
            }

            SCShareableContent* content = acquireShareableContent(false);
            if (!content || content.displays.count == 0) return false;

            const int cx = (roi.left + roi.right) / 2;
            const int cy = (roi.top + roi.bottom) / 2;
            SCDisplay* targetDisplay = nil;
            if (targetDisplayId != 0) {
                for (SCDisplay* d in content.displays) {
                    if (static_cast<uint32_t>(d.displayID) == targetDisplayId) {
                        targetDisplay = d;
                        break;
                    }
                }
            }
            if (!targetDisplay) {
                for (SCDisplay* d in content.displays) {
                    CGRect f = d.frame;
                    if (cx >= f.origin.x && cx < f.origin.x + f.size.width &&
                        cy >= f.origin.y && cy < f.origin.y + f.size.height) {
                        targetDisplay = d;
                        break;
                    }
                }
            }
            if (!targetDisplay) {
                // Retry once with fresh shareable content (e.g. monitor plug/unplug or wake)
                content = acquireShareableContent(true);
                if (!content || content.displays.count == 0) return false;
                for (SCDisplay* d in content.displays) {
                    if (targetDisplayId != 0 && static_cast<uint32_t>(d.displayID) == targetDisplayId) {
                        targetDisplay = d;
                        break;
                    }
                }
                if (!targetDisplay) targetDisplay = content.displays.firstObject;
            }

            CGRect dispFrame = targetDisplay.frame;
            // Clamp ROI to target display bounds so ScreenCaptureKit sourceRect is always valid.
            RectI clamped{
                std::max(roi.left, static_cast<int>(std::lround(dispFrame.origin.x))),
                std::max(roi.top, static_cast<int>(std::lround(dispFrame.origin.y))),
                std::min(roi.right, static_cast<int>(std::lround(dispFrame.origin.x + dispFrame.size.width))),
                std::min(roi.bottom, static_cast<int>(std::lround(dispFrame.origin.y + dispFrame.size.height)))
            };
            if (clamped.empty()) return false;
            outImg.screenX = clamped.left;
            outImg.screenY = clamped.top;

            // Exclude ONLY HoverDict's floating overlay windows (popup, word highlight, snip veil —
            // all live above normal windowLayer 0 or match explicit overlayWinIds).
            // Never exclude HoverDict's normal Main/Settings/Onboarding windows so the built-in
            // practice sandbox and any visible HoverDict text can be hovered & picked seamlessly!
            const pid_t selfPid = getpid();
            NSMutableArray<SCWindow*>* excludedWindows = [NSMutableArray array];
            for (SCWindow* win in content.windows) {
                const uint32_t wid = static_cast<uint32_t>(win.windowID);
                const bool explicitOverlay =
                    std::find(overlayWinIds.begin(), overlayWinIds.end(), wid) != overlayWinIds.end();
                const bool selfFloatingOverlay =
                    (win.owningApplication && win.owningApplication.processID == selfPid && win.windowLayer != 0);
                if (explicitOverlay || selfFloatingOverlay) {
                    [excludedWindows addObject:win];
                }
            }

            SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:targetDisplay
                                                              excludingWindows:excludedWindows];

            const float scale = std::clamp(backingScale, 1.0f, 4.0f);
            SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
            config.sourceRect = CGRectMake(
                static_cast<CGFloat>(clamped.left) - dispFrame.origin.x,
                static_cast<CGFloat>(clamped.top) - dispFrame.origin.y,
                static_cast<CGFloat>(clamped.width()),
                static_cast<CGFloat>(clamped.height()));
            config.width = static_cast<size_t>(std::max<long>(1, std::lround(clamped.width() * scale)));
            config.height = static_cast<size_t>(std::max<long>(1, std::lround(clamped.height() * scale)));
            config.showsCursor = NO;
            config.scalesToFit = NO;
            if (@available(macOS 14.0, *)) {
                config.captureResolution = SCCaptureResolutionBest;
            }
            config.pixelFormat = kCVPixelFormatType_32BGRA;

            if (@available(macOS 14.0, *)) {
                __block CGImageRef capturedImg = nullptr;
                __block NSError* capErr = nil;
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                [SCScreenshotManager captureImageWithFilter:filter
                                              configuration:config
                                          completionHandler:^(CGImageRef sampleBuffer, NSError* error) {
                    if (sampleBuffer) capturedImg = CGImageRetain(sampleBuffer);
                    capErr = error;
                    dispatch_semaphore_signal(sem);
                }];

                dispatch_time_t waitTime = dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(2500LL * NSEC_PER_MSEC));
                if (dispatch_semaphore_wait(sem, waitTime) != 0) {
                    logWarn("SCScreenshotManager capture timed out");
                    return false;
                }
                if (!capturedImg) {
                    invalidateCache();
                    if (capErr && capErr.localizedDescription) {
                        logWarn("SCScreenshotManager capture failed: " + std::string([capErr.localizedDescription UTF8String]));
                    }
                    return false;
                }
                bool ok = copyCgImageToBgra(capturedImg, outImg.bgra, outImg.width, outImg.height);
                CGImageRelease(capturedImg);
                if (!ok) return false;
            } else {
                // macOS 13 single-frame SCStream fallback
                std::atomic<bool> gotFrame{ false };
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                HoverDictSingleFrameOutput* output = [[HoverDictSingleFrameOutput alloc] init];
                output.sem = sem;
                output.bgraOut = &outImg.bgra;
                output.widthOut = &outImg.width;
                output.heightOut = &outImg.height;
                output.captured = &gotFrame;

                SCStream* stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:nil];
                dispatch_queue_t q = dispatch_queue_create("com.hoverdict.scstream.frame", DISPATCH_QUEUE_SERIAL);
                NSError* addErr = nil;
                if (![stream addStreamOutput:output type:SCStreamOutputTypeScreen sampleHandlerQueue:q error:&addErr]) {
                    invalidateCache();
                    return false;
                }

                __block NSError* startErr = nil;
                dispatch_semaphore_t startSem = dispatch_semaphore_create(0);
                [stream startCaptureWithCompletionHandler:^(NSError* error) {
                    startErr = error;
                    dispatch_semaphore_signal(startSem);
                }];
                dispatch_semaphore_wait(startSem, dispatch_time(DISPATCH_TIME_NOW, 1500LL * NSEC_PER_MSEC));
                if (startErr) {
                    invalidateCache();
                    return false;
                }

                dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 1500LL * NSEC_PER_MSEC));

                dispatch_semaphore_t stopSem = dispatch_semaphore_create(0);
                [stream stopCaptureWithCompletionHandler:^(NSError* /*error*/) {
                    dispatch_semaphore_signal(stopSem);
                }];
                dispatch_semaphore_wait(stopSem, dispatch_time(DISPATCH_TIME_NOW, 1000LL * NSEC_PER_MSEC));

                if (!outImg.valid()) return false;
            }

            outImg.pixelScale = (clamped.width() > 0)
                ? static_cast<float>(static_cast<double>(outImg.width) / static_cast<double>(clamped.width()))
                : scale;
            return outImg.valid();
        }
    }
};

MacScreenCapture::MacScreenCapture() : impl_(std::make_unique<Impl>()) {}
MacScreenCapture::~MacScreenCapture() = default;

void MacScreenCapture::setOverlayWindowNumbersProvider(OverlayWindowIdsProvider provider) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->overlayIdsProvider = std::move(provider);
}

bool MacScreenCapture::hasScreenCapturePermission() {
    return CGPreflightScreenCaptureAccess() == true;
}

bool MacScreenCapture::requestScreenCapturePermission() {
    return CGRequestScreenCaptureAccess() == true;
}

bool MacScreenCapture::captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg) {
    outImg = CapturedImage{};
    auto disp = platform::getDisplayInfoAtPoint({ cursorX, cursorY });
    outImg.cursorX = cursorX;
    outImg.cursorY = cursorY;
    outImg.dpi = disp.dpi; // 96 on macOS (global point coordinate space)
    outImg.monitorRect = disp.monitorRect;
    outImg.workRect = disp.workRect;

    // 840x440pt ROI (~1680x880px at 2x Retina) gives ~10-14 lines of context while cutting
    // Vision OCR pixel volume by ~60% for much snappier hover latency.
    const int halfW = 420;
    const int halfH = 220;
    RectI roi = clampAndRebalanceRect(cursorX, cursorY, halfW, halfH, disp.monitorRect);
    outImg.screenX = roi.left;
    outImg.screenY = roi.top;

    auto overlayIds = impl_->queryOverlayWindowIds();
    populateWindowContextAtPoint(cursorX, cursorY, disp.monitorRect, overlayIds, outImg);
    return impl_->captureRectScreenCaptureKit(roi, disp.displayId, disp.backingScale, overlayIds, outImg);
}

bool MacScreenCapture::captureRegion(const RectI& regionRect, CapturedImage& outImg) {
    outImg = CapturedImage{};
    if (regionRect.empty()) return false;
    PointI center{ (regionRect.left + regionRect.right) / 2, (regionRect.top + regionRect.bottom) / 2 };
    auto disp = platform::getDisplayInfoAtPoint(center);
    outImg.cursorX = center.x;
    outImg.cursorY = center.y;
    outImg.dpi = disp.dpi;
    outImg.monitorRect = disp.monitorRect;
    outImg.workRect = disp.workRect;
    outImg.screenX = regionRect.left;
    outImg.screenY = regionRect.top;

    auto overlayIds = impl_->queryOverlayWindowIds();
    populateWindowContextAtPoint(center.x, center.y, disp.monitorRect, overlayIds, outImg);
    return impl_->captureRectScreenCaptureKit(regionRect, disp.displayId, disp.backingScale, overlayIds, outImg);
}

void MacScreenCapture::invalidate() {
    if (impl_) impl_->invalidateCache();
}

} // namespace hoverdict
