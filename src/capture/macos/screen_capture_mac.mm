#include "capture/macos/screen_capture_mac.h"
#include "common/log.h"
#include "common/utf8.h"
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
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {
struct SingleFrameCaptureSlot {
    std::mutex mu;
    std::atomic<bool> captured{ false };
    bool abandoned = false;
    std::vector<uint8_t> bgra;
    int width = 0;
    int height = 0;
};
} // namespace hoverdict

@interface HoverDictSingleFrameOutput : NSObject <SCStreamOutput> {
@public
    std::shared_ptr<hoverdict::SingleFrameCaptureSlot> _slot;
    dispatch_semaphore_t _sem;
}
@end

@implementation HoverDictSingleFrameOutput

- (void)stream:(SCStream*)stream
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
        ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !sampleBuffer || !CMSampleBufferIsValid(sampleBuffer)) return;
    auto slot = _slot;
    if (!slot || slot->captured.exchange(true, std::memory_order_acq_rel)) return;

    CVImageBufferRef imgBuf = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!imgBuf) {
        slot->captured.store(false, std::memory_order_release);
        return;
    }

    CVPixelBufferLockBaseAddress(imgBuf, kCVPixelBufferLock_ReadOnly);
    const size_t w = CVPixelBufferGetWidth(imgBuf);
    const size_t h = CVPixelBufferGetHeight(imgBuf);
    const size_t bytesPerRow = CVPixelBufferGetBytesPerRow(imgBuf);
    const uint8_t* src = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(imgBuf));

    if (src && w > 0 && h > 0) {
        std::lock_guard<std::mutex> lk(slot->mu);
        if (!slot->abandoned) {
            const size_t dstStride = w * 4;
            slot->bgra.resize(dstStride * h);
            for (size_t y = 0; y < h; ++y) {
                std::memcpy(slot->bgra.data() + y * dstStride, src + y * bytesPerRow, dstStride);
            }
            slot->width = static_cast<int>(w);
            slot->height = static_cast<int>(h);
        }
    }
    CVPixelBufferUnlockBaseAddress(imgBuf, kCVPixelBufferLock_ReadOnly);

    if (_sem) dispatch_semaphore_signal(_sem);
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
    const size_t dstStride = w * 4;

    // Fast path: ScreenCaptureKit with kCVPixelFormatType_32BGRA already yields 32-bit
    // little-endian BGRA pixels. Copying directly from CGDataProvider avoids a ~6MB zero-fill
    // and avoids CPU Display-P3 -> DeviceRGB ColorSync conversion on Retina displays.
    const size_t bpp = CGImageGetBitsPerPixel(cgImg);
    const size_t bpc = CGImageGetBitsPerComponent(cgImg);
    const CGBitmapInfo bi = CGImageGetBitmapInfo(cgImg);
    const CGBitmapInfo byteOrder = bi & kCGBitmapByteOrderMask;
    const CGImageAlphaInfo alphaInfo = static_cast<CGImageAlphaInfo>(bi & kCGBitmapAlphaInfoMask);
    const bool isNativeBgra32 =
        (bpp == 32) && (bpc == 8) &&
        ((bi & kCGBitmapFloatComponents) == 0) &&
        (byteOrder == kCGBitmapByteOrder32Little) &&
        (alphaInfo == kCGImageAlphaPremultipliedFirst ||
         alphaInfo == kCGImageAlphaFirst ||
         alphaInfo == kCGImageAlphaNoneSkipFirst);

    if (isNativeBgra32) {
        if (CGDataProviderRef provider = CGImageGetDataProvider(cgImg)) {
            if (CFDataRef data = CGDataProviderCopyData(provider)) {
                const size_t srcStride = CGImageGetBytesPerRow(cgImg);
                const size_t dataLen = static_cast<size_t>(CFDataGetLength(data));
                const uint8_t* src = CFDataGetBytePtr(data);
                if (src && srcStride >= dstStride && dataLen >= (h - 1) * srcStride + dstStride) {
                    outBgra.resize(dstStride * h);
                    if (srcStride == dstStride) {
                        std::memcpy(outBgra.data(), src, dstStride * h);
                    } else {
                        for (size_t y = 0; y < h; ++y) {
                            std::memcpy(outBgra.data() + y * dstStride, src + y * srcStride, dstStride);
                        }
                    }
                    CFRelease(data);
                    return true;
                }
                CFRelease(data);
            }
        }
    }

    // Fallback: draw into the image's own RGB color space first (avoiding Display-P3 conversion)
    // using kCGBlendModeCopy (no redundant zero-fill); fall back to DeviceRGB for exotic/HDR spaces.
    outBgra.resize(dstStride * h);
    CGBitmapInfo info = kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst;
    CGContextRef ctx = nullptr;
    CGColorSpaceRef srcCs = CGImageGetColorSpace(cgImg);
    if (srcCs && CGColorSpaceGetModel(srcCs) == kCGColorSpaceModelRGB &&
        CGColorSpaceGetNumberOfComponents(srcCs) == 3) {
        ctx = CGBitmapContextCreate(outBgra.data(), w, h, 8, dstStride, srcCs, info);
    }
    if (!ctx) {
        CGColorSpaceRef devCs = CGColorSpaceCreateDeviceRGB();
        if (!devCs) return false;
        ctx = CGBitmapContextCreate(outBgra.data(), w, h, 8, dstStride, devCs, info);
        CGColorSpaceRelease(devCs);
    }
    if (!ctx) return false;

    CGContextSetBlendMode(ctx, kCGBlendModeCopy);
    CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), cgImg);
    CGContextRelease(ctx);
    return true;
}

bool isMacSystemShellOrOverlayProcess(pid_t pid, const std::string& lowOwner,
                                      std::unordered_map<pid_t, bool>& pidShellCache) {
    if (lowOwner == "dock" || lowOwner == "windowmanager" || lowOwner == "wallpaper" ||
        lowOwner == "control center" || lowOwner == "controlcenter" ||
        lowOwner == "notification center" || lowOwner == "notificationcenter" ||
        lowOwner == "systemuiserver" || lowOwner == "spotlight" ||
        lowOwner == "window server" || lowOwner == "cursoruiviewservice" ||
        lowOwner == "screencaptureui" || lowOwner == "loginwindow" ||
        lowOwner == "autofill") {
        return true;
    }
    if (pid <= 0) return false;
    auto it = pidShellCache.find(pid);
    if (it != pidShellCache.end()) return it->second;

    // Match by canonical bundleIdentifier so localized macOS UI names (e.g. "程序坞" for Dock,
    // "控制中心" for Control Center) never masquerade as fullscreen user apps/games.
    bool isShell = false;
    NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    NSString* bid = app ? app.bundleIdentifier : nil;
    if (bid && bid.length > 0) {
        const char* u8 = [bid UTF8String];
        const std::string lowBid = u8 ? toLowerAscii(std::string(u8)) : std::string{};
        isShell = (lowBid == "com.apple.dock" ||
                   lowBid == "com.apple.windowmanager" ||
                   lowBid == "com.apple.controlcenter" ||
                   lowBid == "com.apple.systemuiserver" ||
                   lowBid == "com.apple.notificationcenterui" ||
                   lowBid == "com.apple.spotlight" ||
                   lowBid == "com.apple.wallpaper.agent" ||
                   lowBid == "com.apple.wallpaper" ||
                   lowBid == "com.apple.screencaptureui" ||
                   lowBid == "com.apple.loginwindow" ||
                   lowBid == "com.apple.cursoruiviewservice" ||
                   lowBid == "com.apple.autofillpanelservice" ||
                   lowBid == "com.apple.textinputmenuagent" ||
                   lowBid == "com.apple.textinputswitcher");
    }
    pidShellCache[pid] = isShell;
    return isShell;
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
            NSRunningApplication* frontApp = [[NSWorkspace sharedWorkspace] frontmostApplication];
            const pid_t frontPid = frontApp ? frontApp.processIdentifier : -1;
            std::unordered_map<pid_t, bool> pidShellCache;

            NSArray* arr = (__bridge NSArray*)winList;
            for (NSDictionary* info in arr) {
                NSNumber* pidNum = info[(__bridge NSString*)kCGWindowOwnerPID];
                if (!pidNum) continue;
                const pid_t winPid = static_cast<pid_t>([pidNum intValue]);

                NSNumber* winIdNum = info[(__bridge NSString*)kCGWindowNumber];
                uint32_t wid = winIdNum ? static_cast<uint32_t>([winIdNum unsignedIntValue]) : 0;
                if (isOverlayWin(wid)) continue;

                NSNumber* layerNum = info[(__bridge NSString*)kCGWindowLayer];
                int layer = layerNum ? [layerNum intValue] : 0;
                // Native macOS apps use layer 0; SDL2/Unity/Unreal/CrossOver/GPTK borderless fullscreen
                // games commonly raise their active window up to NSStatusWindowLevel (25).
                if (layer < 0 || layer > 25) continue;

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

                NSString* owner = info[(__bridge NSString*)kCGWindowOwnerName];
                std::string ownerStr = (owner && owner.length > 0 && [owner UTF8String])
                    ? std::string([owner UTF8String]) : std::string{};
                if (isMacSystemShellOrOverlayProcess(winPid, toLowerAscii(trimAscii(ownerStr)), pidShellCache)) {
                    continue;
                }
                if (layer > 0) {
                    // Only the active frontmost app can be an elevated borderless fullscreen game;
                    // background daemons with layer > 0 overlays must never hijack window context.
                    if (winPid != frontPid) continue;
                    const bool covers90 = !monitorRect.empty() &&
                        wr.width() >= (monitorRect.width() * 9) / 10 &&
                        wr.height() >= (monitorRect.height() * 9) / 10;
                    if (!covers90) continue;
                }

                if (winIdNum) outImg.targetRootHwnd = static_cast<uintptr_t>(wid);
                outImg.foregroundHwnd = static_cast<uintptr_t>(winPid);

                if (!ownerStr.empty()) outImg.context.processName = std::move(ownerStr);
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
    std::vector<uint32_t> absentOverlayIds;
    std::atomic<uint64_t> lastPermWarnMs{ 0 };
    std::atomic<uint32_t> captionWindowId{ 0 };
    OverlayWindowIdsProvider overlayIdsProvider;

    bool shouldEmitPermWarn(uint64_t now) {
        uint64_t prev = lastPermWarnMs.load(std::memory_order_acquire);
        if (now >= prev && (now - prev) <= 5000) return false;
        return lastPermWarnMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel);
    }

    std::vector<uint32_t> queryOverlayWindowIds() {
        OverlayWindowIdsProvider fn;
        {
            std::lock_guard<std::mutex> lk(mu);
            fn = overlayIdsProvider;
        }
        return fn ? fn() : std::vector<uint32_t>{};
    }

    SCShareableContent* acquireShareableContent(bool forceRefresh, uint64_t maxAgeMs = 10000) {
        const uint64_t now = platform::monotonicMs();
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!forceRefresh && cachedContent && (now - cachedAtMs) < maxAgeMs) {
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
            if (shouldEmitPermWarn(now)) {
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
        absentOverlayIds.clear();
        return cachedContent;
    }

    void invalidateCache() {
        std::lock_guard<std::mutex> lk(mu);
        cachedContent = nil;
        cachedAtMs = 0;
        absentOverlayIds.clear();
    }

    bool captureRectScreenCaptureKit(const RectI& roi, uint32_t targetDisplayId, float backingScale,
                                     const std::vector<uint32_t>& overlayWinIds, CapturedImage& outImg,
                                     bool excludeAllSelfNormalWindows = false,
                                     bool excludeCaptionOverlay = true,
                                     int maxOutW = 0, int maxOutH = 0,
                                     const std::function<void()>& onInFlight = {}) {
        if (roi.empty()) return false;
        @autoreleasepool {
            if (!CGPreflightScreenCaptureAccess()) {
                const uint64_t now = platform::monotonicMs();
                if (shouldEmitPermWarn(now)) {
                    logWarn("macOS Screen Recording permission not granted; open Onboarding/Settings to enable it.");
                }
                return false;
            }

            // Reuse cached SCShareableContent for up to 60s (avoiding 40-80ms IPC per capture);
            // live window metadata is queried directly via CGWindowListCopyWindowInfo, and cache is
            // proactively invalidated on missing overlay IDs, Space/display/wake changes, or self-activation.
            constexpr uint64_t cacheTtlMs = 60000;
            SCShareableContent* content = acquireShareableContent(false, cacheTtlMs);
            if (!content || content.displays.count == 0) return false;

            // If a newly shown HoverDict overlay window isn't in the cached window list yet, refresh once.
            // Record any ID still absent after a fresh on-screen query so an async hide race never
            // defeats the 10s cache on subsequent hovers.
            if (!overlayWinIds.empty()) {
                bool missingOverlay = false;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    for (uint32_t oid : overlayWinIds) {
                        if (oid == 0) continue;
                        if (std::find(absentOverlayIds.begin(), absentOverlayIds.end(), oid) != absentOverlayIds.end()) {
                            continue;
                        }
                        bool found = false;
                        for (SCWindow* w in content.windows) {
                            if (static_cast<uint32_t>(w.windowID) == oid) { found = true; break; }
                        }
                        if (!found) { missingOverlay = true; break; }
                    }
                }
                if (missingOverlay) {
                    SCShareableContent* fresh = acquireShareableContent(true, cacheTtlMs);
                    if (fresh && fresh.displays.count > 0) {
                        content = fresh;
                        std::lock_guard<std::mutex> lk(mu);
                        for (uint32_t oid : overlayWinIds) {
                            if (oid == 0) continue;
                            bool found = false;
                            for (SCWindow* w in content.windows) {
                                if (static_cast<uint32_t>(w.windowID) == oid) { found = true; break; }
                            }
                            if (!found &&
                                std::find(absentOverlayIds.begin(), absentOverlayIds.end(), oid) == absentOverlayIds.end()) {
                                absentOverlayIds.push_back(oid);
                            }
                        }
                    }
                }
            }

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

            // Exclude HoverDict's floating overlay windows on normal hover/snip captures so the built-in
            // MainWindow practice sandbox stays hover-capturable, or exclude ALL selfPid windows on
            // background Live Caption scene captures (respecting `excludeCaptionOverlay`).
            const pid_t selfPid = getpid();
            const uint32_t capWid = captionWindowId.load(std::memory_order_acquire);
            NSMutableArray<SCWindow*>* excludedWindows = [NSMutableArray array];
            for (SCWindow* win in content.windows) {
                const uint32_t wid = static_cast<uint32_t>(win.windowID);
                const bool isSelfApp = (win.owningApplication && win.owningApplication.processID == selfPid);
                const bool explicitOverlay =
                    std::find(overlayWinIds.begin(), overlayWinIds.end(), wid) != overlayWinIds.end();
                bool shouldExclude = false;
                if (excludeAllSelfNormalWindows) {
                    if (isSelfApp) {
                        const bool isUnmaskedCaption = (!excludeCaptionOverlay && capWid != 0 && wid == capWid);
                        shouldExclude = !isUnmaskedCaption;
                    } else if (explicitOverlay) {
                        shouldExclude = true;
                    }
                } else {
                    shouldExclude = explicitOverlay || (isSelfApp && win.windowLayer != 0);
                }
                if (shouldExclude) {
                    [excludedWindows addObject:win];
                    continue;
                }
            }

            SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:targetDisplay
                                                              excludingWindows:excludedWindows];

            double effScale = std::clamp(static_cast<double>(backingScale), 1.0, 4.0);
            if (maxOutW > 0 && clamped.width() * effScale > maxOutW) {
                effScale = std::min(effScale, static_cast<double>(maxOutW) / std::max(1, clamped.width()));
            }
            if (maxOutH > 0 && clamped.height() * effScale > maxOutH) {
                effScale = std::min(effScale, static_cast<double>(maxOutH) / std::max(1, clamped.height()));
            }
            SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
            config.sourceRect = CGRectMake(
                static_cast<CGFloat>(clamped.left) - dispFrame.origin.x,
                static_cast<CGFloat>(clamped.top) - dispFrame.origin.y,
                static_cast<CGFloat>(clamped.width()),
                static_cast<CGFloat>(clamped.height()));
            config.width = static_cast<size_t>(std::max<long>(1, std::lround(clamped.width() * effScale)));
            config.height = static_cast<size_t>(std::max<long>(1, std::lround(clamped.height() * effScale)));
            config.showsCursor = NO;
            config.scalesToFit = (maxOutW > 0 || maxOutH > 0) ? YES : NO;
            if (@available(macOS 14.0, *)) {
                if (maxOutW <= 0 && maxOutH <= 0) {
                    config.captureResolution = SCCaptureResolutionBest;
                }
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

                if (onInFlight) onInFlight();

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
                // macOS 13 single-frame SCStream fallback (heap-owned slot survives async stream teardown)
                auto slot = std::make_shared<SingleFrameCaptureSlot>();
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                HoverDictSingleFrameOutput* output = [[HoverDictSingleFrameOutput alloc] init];
                output->_sem = sem;
                output->_slot = slot;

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
                    {
                        std::lock_guard<std::mutex> lk(slot->mu);
                        slot->abandoned = true;
                    }
                    invalidateCache();
                    return false;
                }

                if (onInFlight) onInFlight();
                dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 1500LL * NSEC_PER_MSEC));

                dispatch_semaphore_t stopSem = dispatch_semaphore_create(0);
                [stream stopCaptureWithCompletionHandler:^(NSError* /*error*/) {
                    dispatch_semaphore_signal(stopSem);
                }];
                dispatch_semaphore_wait(stopSem, dispatch_time(DISPATCH_TIME_NOW, 1000LL * NSEC_PER_MSEC));

                {
                    std::lock_guard<std::mutex> lk(slot->mu);
                    slot->abandoned = true;
                    outImg.bgra = std::move(slot->bgra);
                    outImg.width = slot->width;
                    outImg.height = slot->height;
                }
                if (!outImg.valid()) return false;
            }

            outImg.pixelScale = (clamped.width() > 0)
                ? static_cast<float>(static_cast<double>(outImg.width) / static_cast<double>(clamped.width()))
                : static_cast<float>(effScale);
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

void MacScreenCapture::setCaptionWindowNumber(uint32_t windowNumber) {
    if (impl_) impl_->captionWindowId.store(windowNumber, std::memory_order_release);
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
    return impl_->captureRectScreenCaptureKit(
        roi, disp.displayId, disp.backingScale, overlayIds, outImg,
        false, true, 0, 0,
        [&]() { populateWindowContextAtPoint(cursorX, cursorY, disp.monitorRect, overlayIds, outImg); });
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
    return impl_->captureRectScreenCaptureKit(
        regionRect, disp.displayId, disp.backingScale, overlayIds, outImg,
        false, true, 0, 0,
        [&]() { populateWindowContextAtPoint(center.x, center.y, disp.monitorRect, overlayIds, outImg); });
}

bool MacScreenCapture::querySceneWindowContextExcludingOverlays(const RectI& monitorRect,
                                                                ScreenContext& outCtx) {
    outCtx = ScreenContext{};
    if (monitorRect.empty()) return false;
    const pid_t selfPid = getpid();
    const auto overlayIds = impl_->queryOverlayWindowIds();
    auto isOverlayWin = [&](uint32_t wid) {
        return wid != 0 && std::find(overlayIds.begin(), overlayIds.end(), wid) != overlayIds.end();
    };
    bool matched = false;
    CFArrayRef winList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (winList) {
        @autoreleasepool {
            std::unordered_map<pid_t, bool> pidShellCache;
            NSArray* arr = (__bridge NSArray*)winList;
            for (NSDictionary* info in arr) {
                NSNumber* pidNum = info[(__bridge NSString*)kCGWindowOwnerPID];
                if (!pidNum || [pidNum intValue] == selfPid) continue;
                const pid_t winPid = static_cast<pid_t>([pidNum intValue]);
                NSNumber* winIdNum = info[(__bridge NSString*)kCGWindowNumber];
                const uint32_t wid = winIdNum ? static_cast<uint32_t>([winIdNum unsignedIntValue]) : 0;
                if (isOverlayWin(wid)) continue;
                NSNumber* layerNum = info[(__bridge NSString*)kCGWindowLayer];
                if (layerNum && [layerNum intValue] != 0) continue;
                NSNumber* alphaNum = info[(__bridge NSString*)kCGWindowAlpha];
                if (alphaNum && [alphaNum doubleValue] <= 0.01) continue;
                NSDictionary* boundsDict = info[(__bridge NSString*)kCGWindowBounds];
                CGRect b = CGRectZero;
                if (!boundsDict || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &b)) {
                    continue;
                }
                RectI wr{
                    std::max(monitorRect.left, static_cast<int>(std::lround(b.origin.x))),
                    std::max(monitorRect.top, static_cast<int>(std::lround(b.origin.y))),
                    std::min(monitorRect.right, static_cast<int>(std::lround(b.origin.x + b.size.width))),
                    std::min(monitorRect.bottom, static_cast<int>(std::lround(b.origin.y + b.size.height)))
                };
                if (wr.width() < 120 || wr.height() < 80) continue;
                NSString* owner = info[(__bridge NSString*)kCGWindowOwnerName];
                std::string ownerStr;
                if (owner && owner.length > 0) {
                    const char* utf8 = [owner UTF8String];
                    if (utf8) ownerStr = trimAscii(std::string(utf8));
                }
                const std::string lowOwner = toLowerAscii(ownerStr);
                if (lowOwner == "activity monitor" ||
                    isMacSystemShellOrOverlayProcess(winPid, lowOwner, pidShellCache)) {
                    continue;
                }
                NSString* title = info[(__bridge NSString*)kCGWindowName];
                std::string titleStr;
                if (title && title.length > 0) {
                    const char* utf8 = [title UTF8String];
                    if (utf8) {
                        std::string rawTitle(utf8);
                        for (char& ch : rawTitle) if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
                        titleStr = trimAscii(truncateUtf8Bytes(trimAscii(rawTitle), 120));
                    }
                }
                if (ownerStr.empty() && titleStr.empty()) continue;
                outCtx.processName = std::move(ownerStr);
                outCtx.windowTitle = std::move(titleStr);
                outCtx.targetWindowRect = wr;
                const bool coversMonitor =
                    wr.left <= monitorRect.left + 4 && wr.top <= monitorRect.top + 4 &&
                    wr.right >= monitorRect.right - 4 && wr.bottom >= monitorRect.bottom - 4;
                outCtx.surfaceKind = coversMonitor ? "fullscreen" : "window";
                matched = true;
                break;
            }
        }
        CFRelease(winList);
    }
    if (!matched) outCtx.surfaceKind = "desktop";
    return true;
}

bool MacScreenCapture::captureSceneExcludingOverlays(const RectI& monitorRect,
                                                     CapturedImage& outImg,
                                                     bool maskCaptionOverlay) {
    outImg = CapturedImage{};
    if (monitorRect.empty()) return false;
    PointI center{ (monitorRect.left + monitorRect.right) / 2, (monitorRect.top + monitorRect.bottom) / 2 };
    auto disp = platform::getDisplayInfoAtPoint(center);
    outImg.cursorX = center.x;
    outImg.cursorY = center.y;
    outImg.dpi = disp.dpi;
    outImg.monitorRect = disp.monitorRect;
    outImg.workRect = disp.workRect;
    outImg.screenX = monitorRect.left;
    outImg.screenY = monitorRect.top;

    // Use the exact same live CGWindowList window-context query as WindowSwitchProbe so
    // probe vs full-scene capture never disagree on window ordering or title normalization.
    querySceneWindowContextExcludingOverlays(monitorRect, outImg.context);
    outImg.isFullscreenApp = (outImg.context.surfaceKind == "fullscreen");

    auto overlayIds = impl_->queryOverlayWindowIds();
    const int maxW = (monitorRect.width() >= monitorRect.height()) ? 1920 : 1080;
    const int maxH = (monitorRect.width() >= monitorRect.height()) ? 1080 : 1920;
    return impl_->captureRectScreenCaptureKit(
        monitorRect, disp.displayId, disp.backingScale, overlayIds, outImg,
        /*excludeAllSelfNormalWindows=*/true,
        /*excludeCaptionOverlay=*/maskCaptionOverlay,
        maxW, maxH);
}

void MacScreenCapture::invalidate() {
    if (impl_) impl_->invalidateCache();
}

} // namespace hoverdict
