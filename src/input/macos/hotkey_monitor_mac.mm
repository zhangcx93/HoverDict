#include "input/hotkey_monitor.h"
#include "input/touchpad_gesture.h"
#include "common/log.h"
#include "platform/display.h"
#include "platform/platform.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

namespace hoverdict {

namespace {

constexpr int64_t kReplayMouseMagicUserData = 0x48445250LL; // "HDRP"

// Apple IOLLEvent device-dependent modifier masks (stable macOS ABI)
constexpr uint64_t kDevLeftCtrlMask   = 0x00000001ULL;
constexpr uint64_t kDevRightCtrlMask  = 0x00002000ULL;
constexpr uint64_t kDevLeftShiftMask  = 0x00000002ULL;
constexpr uint64_t kDevRightShiftMask = 0x00000004ULL;
constexpr uint64_t kDevLeftCmdMask    = 0x00000008ULL;
constexpr uint64_t kDevRightCmdMask   = 0x00000010ULL;
constexpr uint64_t kDevLeftOptMask    = 0x00000020ULL;
constexpr uint64_t kDevRightOptMask   = 0x00000040ULL;

// Maps macOS Carbon virtual keycodes to platform-neutral hoverdict::KeyCode.
int translateMacKeyCode(CGKeyCode keyCode) {
    switch (keyCode) {
        case kVK_Control:      return KeyCode::LControl;
        case kVK_RightControl: return KeyCode::RControl;
        case kVK_Shift:        return KeyCode::LShift;
        case kVK_RightShift:   return KeyCode::RShift;
        case kVK_Option:       return KeyCode::LAlt;
        case kVK_RightOption:  return KeyCode::RAlt;
        case kVK_Command:      return KeyCode::Super;
        case kVK_RightCommand: return KeyCode::RSuper;
        case kVK_CapsLock:     return KeyCode::CapsLock;
        case kVK_Tab:          return KeyCode::Tab;
        case kVK_Space:        return KeyCode::Space;
        case kVK_Escape:       return KeyCode::Escape;
        case kVK_ANSI_Grave:   return KeyCode::Grave;
        case kVK_F1:           return KeyCode::F1;
        case kVK_F2:           return KeyCode::F1 + 1;
        case kVK_F3:           return KeyCode::F1 + 2;
        case kVK_F4:           return KeyCode::F1 + 3;
        case kVK_F5:           return KeyCode::F1 + 4;
        case kVK_F6:           return KeyCode::F1 + 5;
        case kVK_F7:           return KeyCode::F1 + 6;
        case kVK_F8:           return KeyCode::F8;
        case kVK_F9:           return KeyCode::F9;
        case kVK_F10:          return KeyCode::F1 + 9;
        case kVK_F11:          return KeyCode::F1 + 10;
        case kVK_F12:          return KeyCode::F12;
        case kVK_ANSI_A: return 'A'; case kVK_ANSI_B: return 'B'; case kVK_ANSI_C: return 'C';
        case kVK_ANSI_D: return 'D'; case kVK_ANSI_E: return 'E'; case kVK_ANSI_F: return 'F';
        case kVK_ANSI_G: return 'G'; case kVK_ANSI_H: return 'H'; case kVK_ANSI_I: return 'I';
        case kVK_ANSI_J: return 'J'; case kVK_ANSI_K: return 'K'; case kVK_ANSI_L: return 'L';
        case kVK_ANSI_M: return 'M'; case kVK_ANSI_N: return 'N'; case kVK_ANSI_O: return 'O';
        case kVK_ANSI_P: return 'P'; case kVK_ANSI_Q: return 'Q'; case kVK_ANSI_R: return 'R';
        case kVK_ANSI_S: return 'S'; case kVK_ANSI_T: return 'T'; case kVK_ANSI_U: return 'U';
        case kVK_ANSI_V: return 'V'; case kVK_ANSI_W: return 'W'; case kVK_ANSI_X: return 'X';
        case kVK_ANSI_Y: return 'Y'; case kVK_ANSI_Z: return 'Z';
        case kVK_ANSI_0: return '0'; case kVK_ANSI_1: return '1'; case kVK_ANSI_2: return '2';
        case kVK_ANSI_3: return '3'; case kVK_ANSI_4: return '4'; case kVK_ANSI_5: return '5';
        case kVK_ANSI_6: return '6'; case kVK_ANSI_7: return '7'; case kVK_ANSI_8: return '8';
        case kVK_ANSI_9: return '9';
        default: return KeyCode::None;
    }
}

int translateCanonicalVkToMacKeyCode(int vk) {
    switch (vk) {
        case KeyCode::Tab:      return kVK_Tab;
        case KeyCode::Space:    return kVK_Space;
        case KeyCode::Escape:   return kVK_Escape;
        case KeyCode::Grave:    return kVK_ANSI_Grave;
        case KeyCode::F1:       return kVK_F1;
        case KeyCode::F1 + 1:   return kVK_F2;
        case KeyCode::F1 + 2:   return kVK_F3;
        case KeyCode::F1 + 3:   return kVK_F4;
        case KeyCode::F1 + 4:   return kVK_F5;
        case KeyCode::F1 + 5:   return kVK_F6;
        case KeyCode::F1 + 6:   return kVK_F7;
        case KeyCode::F8:       return kVK_F8;
        case KeyCode::F9:       return kVK_F9;
        case KeyCode::F1 + 9:   return kVK_F10;
        case KeyCode::F1 + 10:  return kVK_F11;
        case KeyCode::F12:      return kVK_F12;
        case 'A': return kVK_ANSI_A; case 'B': return kVK_ANSI_B; case 'C': return kVK_ANSI_C;
        case 'D': return kVK_ANSI_D; case 'E': return kVK_ANSI_E; case 'F': return kVK_ANSI_F;
        case 'G': return kVK_ANSI_G; case 'H': return kVK_ANSI_H; case 'I': return kVK_ANSI_I;
        case 'J': return kVK_ANSI_J; case 'K': return kVK_ANSI_K; case 'L': return kVK_ANSI_L;
        case 'M': return kVK_ANSI_M; case 'N': return kVK_ANSI_N; case 'O': return kVK_ANSI_O;
        case 'P': return kVK_ANSI_P; case 'Q': return kVK_ANSI_Q; case 'R': return kVK_ANSI_R;
        case 'S': return kVK_ANSI_S; case 'T': return kVK_ANSI_T; case 'U': return kVK_ANSI_U;
        case 'V': return kVK_ANSI_V; case 'W': return kVK_ANSI_W; case 'X': return kVK_ANSI_X;
        case 'Y': return kVK_ANSI_Y; case 'Z': return kVK_ANSI_Z;
        case '0': return kVK_ANSI_0; case '1': return kVK_ANSI_1; case '2': return kVK_ANSI_2;
        case '3': return kVK_ANSI_3; case '4': return kVK_ANSI_4; case '5': return kVK_ANSI_5;
        case '6': return kVK_ANSI_6; case '7': return kVK_ANSI_7; case '8': return kVK_ANSI_8;
        case '9': return kVK_ANSI_9;
        default: return -1;
    }
}

bool isCanonicalVkPhysicallyDownMac(int vk) {
    constexpr CGEventSourceStateID kSrc = kCGEventSourceStateCombinedSessionState;
    switch (vk) {
        case KeyCode::Control:
            return (CGEventSourceFlagsState(kSrc) & kCGEventFlagMaskControl) != 0;
        case KeyCode::Shift:
            return (CGEventSourceFlagsState(kSrc) & kCGEventFlagMaskShift) != 0;
        case KeyCode::Alt:
            return (CGEventSourceFlagsState(kSrc) & kCGEventFlagMaskAlternate) != 0;
        case KeyCode::Super:
            return (CGEventSourceFlagsState(kSrc) & kCGEventFlagMaskCommand) != 0;
        case KeyCode::CapsLock:
            return (CGEventSourceFlagsState(kSrc) & kCGEventFlagMaskAlphaShift) != 0;
        case KeyCode::LButton:
            return CGEventSourceButtonState(kSrc, kCGMouseButtonLeft);
        case KeyCode::RButton:
            return CGEventSourceButtonState(kSrc, kCGMouseButtonRight);
        case KeyCode::MButton:
            return CGEventSourceButtonState(kSrc, kCGMouseButtonCenter);
        case KeyCode::XButton1:
            return CGEventSourceButtonState(kSrc, static_cast<CGMouseButton>(3));
        case KeyCode::XButton2:
            return CGEventSourceButtonState(kSrc, static_cast<CGMouseButton>(4));
        default: {
            int cg = translateCanonicalVkToMacKeyCode(vk);
            return (cg >= 0) ? CGEventSourceKeyState(kSrc, static_cast<CGKeyCode>(cg)) : false;
        }
    }
}

bool isRawModifierDownInEvent(CGEventFlags flags, int rawVk) {
    const uint64_t f = static_cast<uint64_t>(flags);
    auto checkSide = [&](uint64_t genericMask, uint64_t sideMask, uint64_t otherSideMask) -> bool {
        if ((f & genericMask) == 0) return false;
        // Prefer device-specific left/right mask when present, else fall back to generic flag
        if ((f & (sideMask | otherSideMask)) != 0) return (f & sideMask) != 0;
        return true;
    };
    switch (rawVk) {
        case KeyCode::LControl: return checkSide(kCGEventFlagMaskControl, kDevLeftCtrlMask, kDevRightCtrlMask);
        case KeyCode::RControl: return checkSide(kCGEventFlagMaskControl, kDevRightCtrlMask, kDevLeftCtrlMask);
        case KeyCode::LShift:   return checkSide(kCGEventFlagMaskShift, kDevLeftShiftMask, kDevRightShiftMask);
        case KeyCode::RShift:   return checkSide(kCGEventFlagMaskShift, kDevRightShiftMask, kDevLeftShiftMask);
        case KeyCode::LAlt:     return checkSide(kCGEventFlagMaskAlternate, kDevLeftOptMask, kDevRightOptMask);
        case KeyCode::RAlt:     return checkSide(kCGEventFlagMaskAlternate, kDevRightOptMask, kDevLeftOptMask);
        case KeyCode::Super:    return checkSide(kCGEventFlagMaskCommand, kDevLeftCmdMask, kDevRightCmdMask);
        case KeyCode::RSuper:   return checkSide(kCGEventFlagMaskCommand, kDevRightCmdMask, kDevLeftCmdMask);
        case KeyCode::CapsLock: return (f & kCGEventFlagMaskAlphaShift) != 0;
        default: return false;
    }
}

int parseTrackpadGestureMode(const std::string& mode) {
    return static_cast<int>(parseTouchpadLookupMode(mode));
}

PointI currentCursorQuartzPoint(CGEventRef fallbackEvent) {
    if (fallbackEvent) {
        CGPoint loc = CGEventGetLocation(fallbackEvent);
        return { static_cast<int>(std::lround(loc.x)), static_cast<int>(std::lround(loc.y)) };
    }
    return platform::getCursorDisplayInfo().cursor;
}

} // namespace

struct HotkeyMonitor::Impl {
    EventCallback onEvent;
    AppConfig lastConfig;
    const TestHooks* testHooks = nullptr;
    std::atomic<bool> running{ false };
    std::atomic<bool> appEnabled{ true };
    std::atomic<bool> snipActive{ false };
    std::atomic<int> trackpadGestureMode{ 1 }; // 0=off, 1=quicklook, 2=force_click
    bool hasGestureTapMask = false;
    std::atomic<uint64_t> threadId{ 0 };
    std::thread tapThread;
    CFRunLoopRef runLoop = nullptr;
    CFMachPortRef eventTap = nullptr;
    CFMachPortRef moveTap = nullptr;
    bool moveTapEnabled = false;
    CFRunLoopTimerRef holdTimer = nullptr;
    CFRunLoopTimerRef dismissTimer = nullptr;
    std::mutex mu;

    std::atomic<int> lastPressureStage{ 0 };
    std::atomic<uint64_t> lastGestureTriggerMs{ 0 };
    std::atomic<uint64_t> lastForceTriggerMs{ 0 };
    std::atomic<bool> forceClickFiredThisPress{ false };
    std::atomic<bool> leftBtnDown{ false };
    std::atomic<int> leftDownX{ 0 };
    std::atomic<int> leftDownY{ 0 };

    std::shared_ptr<std::atomic<bool>> monitorAlive;
    bool pressureMonitorsInstalled = false;
    id globalPressureMonitor = nil;
    id localPressureMonitor = nil;

    // Trackpad gesture/QuickLook/Force Touch CGEventTap MUST run on CFRunLoopGetMain()
    // because unpacking CGEventType 29 (NSEventTypeGesture) via +[NSEvent eventWithCGEvent:]
    // enters HIToolbox/TSM which asserts dispatch_assert_queue(main_queue) on macOS 15/26+.
    std::shared_ptr<std::atomic<bool>> gestureTapAlive;
    CFMachPortRef gestureTap = nullptr;
    CFRunLoopSourceRef gestureTapSource = nullptr;
    bool gestureTapInstalled = false;

    bool isForceClickStationary(PointI curPt) const {
        if (!leftBtnDown.load(std::memory_order_acquire)) return true;
        const int64_t dx = static_cast<int64_t>(curPt.x) - leftDownX.load(std::memory_order_relaxed);
        const int64_t dy = static_cast<int64_t>(curPt.y) - leftDownY.load(std::memory_order_relaxed);
        return (dx * dx + dy * dy) <= (16LL * 16LL);
    }

    void tryEmitTrackpadLookup(const char* sourceTag, PointI pt, uint64_t cooldownMs) {
        if (CGCursorIsVisible() == 0) return;
        const uint64_t now = platform::monotonicMs();
        uint64_t prev = lastGestureTriggerMs.load(std::memory_order_acquire);
        while (true) {
            if (now >= prev && (now - prev) < cooldownMs) return;
            if (lastGestureTriggerMs.compare_exchange_weak(prev, now, std::memory_order_acq_rel)) break;
        }
        logInfo(std::string("Trackpad ") + sourceTag + " triggered lookup at (" +
                std::to_string(pt.x) + ", " + std::to_string(pt.y) + ")");
        HookEvent ev{};
        ev.kind = HookEventKind::Trigger;
        ev.point = pt;
        if (onEvent) onEvent(ev);
    }

    void installPressureMonitors() {
        const auto tpCaps = platform::detectTouchpadCapabilities();
        const bool want = appEnabled.load(std::memory_order_acquire) &&
                          trackpadGestureMode.load(std::memory_order_acquire) != 0 &&
                          tpCaps.supportsForceClick;
        if (!want) {
            removePressureMonitors();
            return;
        }
        if (pressureMonitorsInstalled) return;
        removePressureMonitors();
        pressureMonitorsInstalled = true;
        auto alive = std::make_shared<std::atomic<bool>>(true);
        monitorAlive = alive;
        Impl* rawSelf = this;

        auto setupBlock = ^{
            if (!alive->load(std::memory_order_acquire)) return;
            rawSelf->globalPressureMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskPressure
                handler:^(NSEvent* ev) {
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (!rawSelf->appEnabled.load(std::memory_order_acquire) || CGCursorIsVisible() == 0) return;
                    const int mode = rawSelf->trackpadGestureMode.load(std::memory_order_acquire);
                    if (mode != 1 && mode != 2) return;
                    const int stage = static_cast<int>(ev.stage);
                    const int prevStage = rawSelf->lastPressureStage.exchange(stage, std::memory_order_acq_rel);
                    if (stage >= 2) {
                        const NSEventModifierFlags mods = ev.modifierFlags &
                            (NSEventModifierFlagCommand | NSEventModifierFlagOption | NSEventModifierFlagControl);
                        PointI curPt = currentCursorQuartzPoint(nullptr);
                        const bool stationary = rawSelf->isForceClickStationary(curPt);
                        if (mods == 0 && stationary && prevStage < 2 &&
                            !rawSelf->forceClickFiredThisPress.load(std::memory_order_acquire)) {
                            rawSelf->forceClickFiredThisPress.store(true, std::memory_order_release);
                            rawSelf->lastForceTriggerMs.store(platform::monotonicMs(), std::memory_order_release);
                            rawSelf->tryEmitTrackpadLookup("Force Touch (AppKit)", curPt, 280ULL);
                        }
                    } else if (stage == 0) {
                        rawSelf->forceClickFiredThisPress.store(false, std::memory_order_release);
                    }
                }];
            rawSelf->localPressureMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskPressure
                handler:^NSEvent*(NSEvent* ev) {
                    if (!alive->load(std::memory_order_acquire)) return ev;
                    if (!rawSelf->appEnabled.load(std::memory_order_acquire) || CGCursorIsVisible() == 0) return ev;
                    const int mode = rawSelf->trackpadGestureMode.load(std::memory_order_acquire);
                    if (mode != 1 && mode != 2) return ev;
                    const int stage = static_cast<int>(ev.stage);
                    const int prevStage = rawSelf->lastPressureStage.exchange(stage, std::memory_order_acq_rel);
                    if (stage >= 2) {
                        const NSEventModifierFlags mods = ev.modifierFlags &
                            (NSEventModifierFlagCommand | NSEventModifierFlagOption | NSEventModifierFlagControl);
                        PointI curPt = currentCursorQuartzPoint(nullptr);
                        const bool stationary = rawSelf->isForceClickStationary(curPt);
                        if (mods == 0 && stationary) {
                            if (prevStage < 2 && !rawSelf->forceClickFiredThisPress.load(std::memory_order_acquire)) {
                                rawSelf->forceClickFiredThisPress.store(true, std::memory_order_release);
                                rawSelf->lastForceTriggerMs.store(platform::monotonicMs(), std::memory_order_release);
                                rawSelf->tryEmitTrackpadLookup("Force Touch (local)", curPt, 280ULL);
                            }
                            if (rawSelf->forceClickFiredThisPress.load(std::memory_order_acquire)) {
                                return nil;
                            }
                        }
                    } else if (stage == 0) {
                        rawSelf->forceClickFiredThisPress.store(false, std::memory_order_release);
                    }
                    return ev;
                }];
        };

        if ([NSThread isMainThread]) {
            setupBlock();
        } else {
            dispatch_async(dispatch_get_main_queue(), setupBlock);
        }
    }

    void removePressureMonitors() {
        pressureMonitorsInstalled = false;
        if (monitorAlive) {
            monitorAlive->store(false, std::memory_order_release);
            monitorAlive.reset();
        }
        id gm = globalPressureMonitor;
        id lm = localPressureMonitor;
        globalPressureMonitor = nil;
        localPressureMonitor = nil;
        if (!gm && !lm) return;
        auto cleanupBlock = ^{
            if (gm) [NSEvent removeMonitor:gm];
            if (lm) [NSEvent removeMonitor:lm];
        };
        if ([NSThread isMainThread]) {
            cleanupBlock();
        } else {
            dispatch_async(dispatch_get_main_queue(), cleanupBlock);
        }
    }

    void installGestureTap() {
        const auto tpCaps = platform::detectTouchpadCapabilities();
        const bool want = running.load(std::memory_order_acquire) &&
                          appEnabled.load(std::memory_order_acquire) &&
                          trackpadGestureMode.load(std::memory_order_acquire) != 0 &&
                          tpCaps.hasTouchpad &&
                          AXIsProcessTrusted();
        if (!want) {
            removeGestureTap();
            return;
        }
        if (gestureTapInstalled) {
            auto alive = gestureTapAlive;
            Impl* rawSelf = this;
            auto enableBlock = ^{
                if (!alive || !alive->load(std::memory_order_acquire)) return;
                if (rawSelf->gestureTap) {
                    const bool en = rawSelf->appEnabled.load(std::memory_order_acquire) &&
                                    rawSelf->trackpadGestureMode.load(std::memory_order_acquire) != 0;
                    CGEventTapEnable(rawSelf->gestureTap, en);
                }
            };
            if ([NSThread isMainThread]) enableBlock();
            else dispatch_async(dispatch_get_main_queue(), enableBlock);
            return;
        }
        removeGestureTap();
        gestureTapInstalled = true;
        auto alive = std::make_shared<std::atomic<bool>>(true);
        gestureTapAlive = alive;
        Impl* rawSelf = this;

        auto setupBlock = ^{
            if (!alive->load(std::memory_order_acquire)) return;
            CGEventMask gMask =
                CGEventMaskBit(static_cast<CGEventType>(NSEventTypeGesture)) |
                CGEventMaskBit(static_cast<CGEventType>(NSEventTypeQuickLook)) |
                CGEventMaskBit(static_cast<CGEventType>(NSEventTypePressure));
            CFMachPortRef gTap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                gMask, Impl::gestureTapCallback, rawSelf);
            if (!gTap) {
                logWarn("Failed to create main-thread macOS trackpad gesture CGEventTap");
                rawSelf->gestureTapInstalled = false;
                return;
            }
            CFRunLoopSourceRef gSrc = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, gTap, 0);
            if (!gSrc) {
                CFMachPortInvalidate(gTap);
                CFRelease(gTap);
                rawSelf->gestureTapInstalled = false;
                return;
            }
            CFRunLoopAddSource(CFRunLoopGetMain(), gSrc, kCFRunLoopCommonModes);
            const bool en = rawSelf->appEnabled.load(std::memory_order_acquire) &&
                            rawSelf->trackpadGestureMode.load(std::memory_order_acquire) != 0;
            CGEventTapEnable(gTap, en);
            rawSelf->gestureTap = gTap;
            rawSelf->gestureTapSource = gSrc;
        };

        if ([NSThread isMainThread]) {
            setupBlock();
        } else {
            dispatch_async(dispatch_get_main_queue(), setupBlock);
        }
    }

    void removeGestureTap() {
        const bool hadTap = gestureTapInstalled || gestureTap != nullptr || gestureTapSource != nullptr;
        gestureTapInstalled = false;
        if (gestureTapAlive) {
            gestureTapAlive->store(false, std::memory_order_release);
            gestureTapAlive.reset();
        }
        if (!hadTap) return;
        Impl* rawSelf = this;
        auto cleanupBlock = ^{
            if (rawSelf->gestureTap) {
                CGEventTapEnable(rawSelf->gestureTap, false);
                if (rawSelf->gestureTapSource) {
                    CFRunLoopRemoveSource(CFRunLoopGetMain(), rawSelf->gestureTapSource, kCFRunLoopCommonModes);
                    CFRelease(rawSelf->gestureTapSource);
                    rawSelf->gestureTapSource = nullptr;
                }
                CFMachPortInvalidate(rawSelf->gestureTap);
                CFRelease(rawSelf->gestureTap);
                rawSelf->gestureTap = nullptr;
            } else if (rawSelf->gestureTapSource) {
                CFRunLoopRemoveSource(CFRunLoopGetMain(), rawSelf->gestureTapSource, kCFRunLoopCommonModes);
                CFRelease(rawSelf->gestureTapSource);
                rawSelf->gestureTapSource = nullptr;
            }
        };
        if ([NSThread isMainThread]) {
            cleanupBlock();
        } else {
            dispatch_sync(dispatch_get_main_queue(), cleanupBlock);
        }
    }

    static CGEventRef gestureTapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            if (self->gestureTap &&
                self->appEnabled.load(std::memory_order_acquire) &&
                self->trackpadGestureMode.load(std::memory_order_acquire) != 0) {
                CGEventTapEnable(self->gestureTap, true);
            }
            return event;
        }
        if (!self->appEnabled.load(std::memory_order_acquire) || CGCursorIsVisible() == 0) {
            return event;
        }
        const int mode = self->trackpadGestureMode.load(std::memory_order_acquire);
        if (mode == 0) {
            return event;
        }

        const uint64_t rawType = static_cast<uint64_t>(type);
        if (rawType == static_cast<uint64_t>(NSEventTypeQuickLook)) {
            const uint64_t now = platform::monotonicMs();
            if (mode == 1) {
                self->tryEmitTrackpadLookup("QuickLook", currentCursorQuartzPoint(event), 260ULL);
                return nullptr;
            }
            if (mode == 2 && (self->forceClickFiredThisPress.load(std::memory_order_acquire) ||
                              (now - self->lastForceTriggerMs.load(std::memory_order_acquire) <= 220ULL))) {
                return nullptr;
            }
            return event;
        }

        // Unpack CGEventType 29 (NSEventTypeGesture) / Pressure strictly on the main thread
        // so HIToolbox/TSM's main-queue assertion never fires.
        if (![NSThread isMainThread]) {
            return event;
        }

        @autoreleasepool {
            NSEvent* nsEv = [NSEvent eventWithCGEvent:event];
            const NSEventType nsType = nsEv ? nsEv.type : static_cast<NSEventType>(rawType);

            if (nsType == NSEventTypeQuickLook) {
                const uint64_t now = platform::monotonicMs();
                if (mode == 1) {
                    self->tryEmitTrackpadLookup("QuickLook", currentCursorQuartzPoint(event), 260ULL);
                    // Suppress macOS built-in Dictionary/Look Up popover so HoverDict replaces it cleanly
                    return nullptr;
                }
                if (mode == 2 && (self->forceClickFiredThisPress.load(std::memory_order_acquire) ||
                                  (now - self->lastForceTriggerMs.load(std::memory_order_acquire) <= 220ULL))) {
                    return nullptr;
                }
                return event;
            }

            if (nsType == NSEventTypePressure) {
                const int stage = nsEv ? static_cast<int>(nsEv.stage) : 0;
                const int prevStage = self->lastPressureStage.exchange(stage, std::memory_order_acq_rel);
                if (stage >= 2) {
                    const CGEventFlags mods = CGEventGetFlags(event) &
                        (kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate | kCGEventFlagMaskControl);
                    PointI curPt = currentCursorQuartzPoint(event);
                    const bool stationary = self->isForceClickStationary(curPt);
                    if (mods == 0 && stationary) {
                        if (prevStage < 2 && !self->forceClickFiredThisPress.load(std::memory_order_acquire)) {
                            self->forceClickFiredThisPress.store(true, std::memory_order_release);
                            self->lastForceTriggerMs.store(platform::monotonicMs(), std::memory_order_release);
                            self->tryEmitTrackpadLookup("Force Touch", curPt, 280ULL);
                        }
                        if (self->forceClickFiredThisPress.load(std::memory_order_acquire)) {
                            // Suppress Stage-2 Force Click QuickLook preview while keeping Stage-1 normal clicks intact
                            return nullptr;
                        }
                    }
                } else if (stage == 0) {
                    self->forceClickFiredThisPress.store(false, std::memory_order_release);
                }
                return event;
            }
        }
        return event;
    }

    PopupSnapshotStore popupStore;

    HotkeyStateMachine state;

    void syncMoveTapEnabledOnTapThread() {
        if (!moveTap) return;
        PopupSnapshot snap{};
        popupStore.readLockFree(snap);
        const bool wantMove = appEnabled.load(std::memory_order_acquire) &&
                              state.needsMouseMoveTracking(snap);
        if (wantMove != moveTapEnabled) {
            moveTapEnabled = wantMove;
            CGEventTapEnable(moveTap, wantMove);
        }
    }

    static void holdTimerCallback(CFRunLoopTimerRef /*timer*/, void* info) {
        auto* self = static_cast<Impl*>(info);
        if (self) {
            self->state.onHoldTimer(self->makeOps());
            self->syncMoveTapEnabledOnTapThread();
        }
    }

    void cancelHoldTimerOnTapThread() {
        if (holdTimer) {
            CFRunLoopTimerInvalidate(holdTimer);
            CFRelease(holdTimer);
            holdTimer = nullptr;
        }
    }

    void scheduleHoldTimerOnTapThread(uint32_t delayMs) {
        cancelHoldTimerOnTapThread();
        if (!runLoop) return;
        CFRunLoopTimerContext ctx{ 0, this, nullptr, nullptr, nullptr };
        CFAbsoluteTime fireAt = CFAbsoluteTimeGetCurrent() + static_cast<double>(delayMs) / 1000.0;
        holdTimer = CFRunLoopTimerCreate(kCFAllocatorDefault, fireAt, 0, 0, 0, holdTimerCallback, &ctx);
        if (holdTimer) CFRunLoopAddTimer(runLoop, holdTimer, kCFRunLoopCommonModes);
    }

    static void dismissTimerCallback(CFRunLoopTimerRef /*timer*/, void* info) {
        auto* self = static_cast<Impl*>(info);
        if (self) {
            self->state.onDismissTimer(self->makeOps());
            self->syncMoveTapEnabledOnTapThread();
        }
    }

    void cancelDismissTimerOnTapThread() {
        if (dismissTimer) {
            CFRunLoopTimerInvalidate(dismissTimer);
            CFRelease(dismissTimer);
            dismissTimer = nullptr;
        }
    }

    void scheduleDismissTimerOnTapThread(uint32_t delayMs) {
        cancelDismissTimerOnTapThread();
        if (!runLoop) return;
        CFRunLoopTimerContext ctx{ 0, this, nullptr, nullptr, nullptr };
        CFAbsoluteTime fireAt = CFAbsoluteTimeGetCurrent() + static_cast<double>(delayMs) / 1000.0;
        dismissTimer = CFRunLoopTimerCreate(kCFAllocatorDefault, fireAt, 0, 0, 0, dismissTimerCallback, &ctx);
        if (dismissTimer) CFRunLoopAddTimer(runLoop, dismissTimer, kCFRunLoopCommonModes);
    }

    HotkeyOps makeOps() {
        return HotkeyOps{
            [](void* ctx) -> uint64_t {
                auto* s = static_cast<Impl*>(ctx);
                return (s->testHooks && s->testHooks->nowTickMs) ? s->testHooks->nowTickMs(s->testHooks->ctx) : platform::monotonicMs();
            },
            [](void* ctx, int vk) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                return (s->testHooks && s->testHooks->isVkPhysicallyDown)
                    ? s->testHooks->isVkPhysicallyDown(s->testHooks->ctx, vk)
                    : isCanonicalVkPhysicallyDownMac(vk);
            },
            [](void* ctx) -> PointI {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->getCursorPos) return s->testHooks->getCursorPos(s->testHooks->ctx);
                return platform::getCursorDisplayInfo().cursor;
            },
            [](void* ctx, const HookEvent& ev) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->postEvent) { s->testHooks->postEvent(s->testHooks->ctx, ev); return; }
                if (s->onEvent) s->onEvent(ev);
            },
            [](void* ctx, uint32_t delayMs) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->setHoldTimer) { s->testHooks->setHoldTimer(s->testHooks->ctx, delayMs); return; }
                s->scheduleHoldTimerOnTapThread(delayMs);
            },
            [](void* ctx) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->killHoldTimer) { s->testHooks->killHoldTimer(s->testHooks->ctx); return; }
                s->cancelHoldTimerOnTapThread();
            },
            [](void* ctx, uint32_t delayMs) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->setDismissTimer) { s->testHooks->setDismissTimer(s->testHooks->ctx, delayMs); return; }
                s->scheduleDismissTimerOnTapThread(delayMs);
            },
            [](void* ctx) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->killDismissTimer) { s->testHooks->killDismissTimer(s->testHooks->ctx); return; }
                s->cancelDismissTimerOnTapThread();
            },
            [](void* ctx, PopupSnapshot& out) -> bool {
                return static_cast<Impl*>(ctx)->popupStore.readLockFree(out);
            },
            [](void* ctx, PointI pt) -> uint32_t {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->getDpiAtPoint) return s->testHooks->getDpiAtPoint(s->testHooks->ctx, pt);
                return platform::getDpiAtPoint(pt);
            },
            [](void* ctx, int mouseVk) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->replayMouseClick) {
                    s->testHooks->replayMouseClick(s->testHooks->ctx, mouseVk);
                    return;
                }
                // Replay synthetic mouse click on macOS using CGEventPost with kReplayMouseMagicUserData,
                // preserving held modifier flags (so e.g. Option+Click on links/menu items still works natively!).
                PointI curPt = platform::getCursorDisplayInfo().cursor;
                CGPoint loc = CGPointMake(static_cast<CGFloat>(curPt.x), static_cast<CGFloat>(curPt.y));
                CGEventFlags modFlags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
                CGMouseButton btn = kCGMouseButtonCenter;
                CGEventType downType = kCGEventOtherMouseDown;
                CGEventType upType = kCGEventOtherMouseUp;
                if (mouseVk == KeyCode::LButton) {
                    btn = kCGMouseButtonLeft; downType = kCGEventLeftMouseDown; upType = kCGEventLeftMouseUp;
                } else if (mouseVk == KeyCode::RButton) {
                    btn = kCGMouseButtonRight; downType = kCGEventRightMouseDown; upType = kCGEventRightMouseUp;
                } else if (mouseVk == KeyCode::XButton1) {
                    btn = static_cast<CGMouseButton>(3);
                } else if (mouseVk == KeyCode::XButton2) {
                    btn = static_cast<CGMouseButton>(4);
                }
                if (CGEventRef dn = CGEventCreateMouseEvent(nullptr, downType, loc, btn)) {
                    CGEventSetFlags(dn, modFlags);
                    CGEventSetIntegerValueField(dn, kCGEventSourceUserData, kReplayMouseMagicUserData);
                    CGEventPost(kCGHIDEventTap, dn);
                    CFRelease(dn);
                }
                if (CGEventRef up = CGEventCreateMouseEvent(nullptr, upType, loc, btn)) {
                    CGEventSetFlags(up, modFlags);
                    CGEventSetIntegerValueField(up, kCGEventSourceUserData, kReplayMouseMagicUserData);
                    CGEventPost(kCGHIDEventTap, up);
                    CFRelease(up);
                }
            },
            this,
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isCursorVisible) return s->testHooks->isCursorVisible(s->testHooks->ctx);
                return CGCursorIsVisible() != 0;
            },
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isFullscreenGameActive) return s->testHooks->isFullscreenGameActive(s->testHooks->ctx);
                return CGCursorIsVisible() == 0;
            },
            [](void* ctx, PointI pt) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isCursorCenterWarp) return s->testHooks->isCursorCenterWarp(s->testHooks->ctx, pt);
                return false;
            },
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isSnipActive) return s->testHooks->isSnipActive(s->testHooks->ctx);
                return s->snipActive.load(std::memory_order_acquire);
            }
        };
    }

    static CGEventRef moveTapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            // Only re-enable if we intentionally want moveTap active; calling CGEventTapEnable(tap, false)
            // itself triggers kCGEventTapDisabledByUserInput and would loop if called again here!
            if (self->moveTap && self->moveTapEnabled) {
                CGEventTapEnable(self->moveTap, true);
            }
            return event;
        }
        if (!self->moveTapEnabled) return event;

        CGPoint loc = CGEventGetLocation(event);
        MouseEvent mev{};
        mev.kind = MouseEventKind::Move;
        mev.point = { static_cast<int>(std::lround(loc.x)), static_cast<int>(std::lround(loc.y)) };
        self->state.handleMouse(mev, self->makeOps());
        self->syncMoveTapEnabledOnTapThread();
        return event;
    }

    static CGEventRef tapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            if (self->eventTap && self->appEnabled.load(std::memory_order_acquire)) {
                CGEventTapEnable(self->eventTap, true);
            }
            return event;
        }
        if (!self->appEnabled.load(std::memory_order_acquire)) {
            return event;
        }
        if (CGEventGetIntegerValueField(event, kCGEventSourceUserData) == kReplayMouseMagicUserData) {
            return event;
        }

        if (type == kCGEventKeyDown || type == kCGEventKeyUp || type == kCGEventFlagsChanged) {
            CGKeyCode kc = static_cast<CGKeyCode>(CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode));
            int vk = translateMacKeyCode(kc);
            if (vk != KeyCode::None) {
                bool isDown = (type == kCGEventKeyDown);
                if (type == kCGEventFlagsChanged) {
                    CGEventFlags flags = CGEventGetFlags(event);
                    isDown = isRawModifierDownInEvent(flags, vk);
                }
                bool swallow = self->state.handleKey({ vk, isDown }, self->makeOps());
                self->syncMoveTapEnabledOnTapThread();
                if (swallow) return nullptr;
            }
            return event;
        }

        CGPoint loc = CGEventGetLocation(event);
        MouseEvent mev{};
        mev.point = { static_cast<int>(std::lround(loc.x)), static_cast<int>(std::lround(loc.y)) };
        bool handled = true;
        switch (type) {
            case kCGEventLeftMouseDown:
                mev.kind = MouseEventKind::ButtonDown; mev.button = MouseButton::Left;
                self->leftDownX.store(mev.point.x, std::memory_order_relaxed);
                self->leftDownY.store(mev.point.y, std::memory_order_relaxed);
                self->leftBtnDown.store(true, std::memory_order_release);
                self->forceClickFiredThisPress.store(false, std::memory_order_release);
                break;
            case kCGEventLeftMouseUp:
                mev.kind = MouseEventKind::ButtonUp;   mev.button = MouseButton::Left;
                self->leftBtnDown.store(false, std::memory_order_release);
                self->lastPressureStage.store(0, std::memory_order_release);
                self->forceClickFiredThisPress.store(false, std::memory_order_release);
                break;
            case kCGEventRightMouseDown:
                mev.kind = MouseEventKind::ButtonDown; mev.button = MouseButton::Right; break;
            case kCGEventRightMouseUp:
                mev.kind = MouseEventKind::ButtonUp;   mev.button = MouseButton::Right; break;
            case kCGEventOtherMouseDown:
            case kCGEventOtherMouseUp: {
                mev.kind = (type == kCGEventOtherMouseDown) ? MouseEventKind::ButtonDown : MouseEventKind::ButtonUp;
                int64_t btn = CGEventGetIntegerValueField(event, kCGMouseEventButtonNumber);
                if (btn == 2) mev.button = MouseButton::Middle;
                else if (btn == 3) mev.button = MouseButton::X1;
                else if (btn == 4) mev.button = MouseButton::X2;
                else handled = false;
                break;
            }
            default:
                handled = false;
                break;
        }
        if (handled) {
            bool swallow = self->state.handleMouse(mev, self->makeOps());
            self->syncMoveTapEnabledOnTapThread();
            if (swallow) return nullptr;
        }
        return event;
    }
};

HotkeyMonitor::HotkeyMonitor() : impl_(std::make_unique<Impl>()) {}
HotkeyMonitor::~HotkeyMonitor() { stop(); }

bool HotkeyMonitor::start(EventCallback onEvent, const AppConfig& cfg) {
    stop();
    impl_->onEvent = std::move(onEvent);
    impl_->lastConfig = cfg;
    impl_->appEnabled.store(cfg.enabled, std::memory_order_release);
    impl_->trackpadGestureMode.store(parseTrackpadGestureMode(cfg.trackpadLookupGesture), std::memory_order_release);
    impl_->testHooks = nullptr;
    HookConfig initialCfg = HotkeyStateMachine::buildHookConfig(cfg);
    impl_->state.reset(initialCfg, true);

    // IMPORTANT: Never call CGEventTapCreate before Accessibility is granted!
    // Calling CGEventTapCreate without Accessibility causes macOS TCC to pop up a confusing extra
    // "Input Monitoring" permission dialog before the user even reaches the onboarding tutorial.
    // With Accessibility granted, CGEventTapCreate succeeds with ONLY the 2 expected permissions.
    if (!AXIsProcessTrusted()) {
        logInfo("Deferring macOS CGEventTap creation until Accessibility permission is granted");
        return false;
    }

    const auto tpCaps = platform::detectTouchpadCapabilities();
    const bool wantGestureTap = tpCaps.hasTouchpad && (parseTrackpadGestureMode(cfg.trackpadLookupGesture) != 0);
    impl_->hasGestureTapMask = wantGestureTap;
    const bool initiallyEnabled = cfg.enabled;

    std::atomic<bool> ready{ false };
    std::atomic<bool> ok{ false };
    impl_->tapThread = std::thread([this, &ready, &ok, initiallyEnabled]() {
        @autoreleasepool {
            // Primary active tap on a dedicated background RunLoop handles ONLY pure CoreGraphics
            // discrete keyboard & mouse click events (never touches AppKit/HIToolbox).
            // Trackpad gesture/QuickLook/Force Touch interception runs on a separate main-thread tap.
            CGEventMask mask =
                CGEventMaskBit(kCGEventKeyDown) |
                CGEventMaskBit(kCGEventKeyUp) |
                CGEventMaskBit(kCGEventFlagsChanged) |
                CGEventMaskBit(kCGEventLeftMouseDown) |
                CGEventMaskBit(kCGEventLeftMouseUp) |
                CGEventMaskBit(kCGEventRightMouseDown) |
                CGEventMaskBit(kCGEventRightMouseUp) |
                CGEventMaskBit(kCGEventOtherMouseDown) |
                CGEventMaskBit(kCGEventOtherMouseUp);

            CFMachPortRef tap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                mask, Impl::tapCallback, impl_.get());
            if (!tap) {
                logWarn("Failed to create macOS CGEventTap despite Accessibility trust; will retry on health check");
                ok.store(false, std::memory_order_release);
                ready.store(true, std::memory_order_release);
                return;
            }

            // Secondary listen-only tap for mouse moves/drags: never blocks WindowServer and
            // remains disabled whenever HoverDict is idle (no popup, no hold, no region drag).
            CGEventMask moveMask =
                CGEventMaskBit(kCGEventMouseMoved) |
                CGEventMaskBit(kCGEventLeftMouseDragged) |
                CGEventMaskBit(kCGEventRightMouseDragged) |
                CGEventMaskBit(kCGEventOtherMouseDragged);
            CFMachPortRef mTap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionListenOnly,
                moveMask, Impl::moveTapCallback, impl_.get());

            CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
            CFRunLoopSourceRef mSrc = mTap ? CFMachPortCreateRunLoopSource(kCFAllocatorDefault, mTap, 0) : nullptr;
            CFRunLoopRef rl = CFRunLoopGetCurrent();
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->eventTap = tap;
                impl_->moveTap = mTap;
                impl_->moveTapEnabled = false;
                impl_->runLoop = rl;
            }
            CFRunLoopAddSource(rl, src, kCFRunLoopCommonModes);
            CGEventTapEnable(tap, initiallyEnabled);
            if (mTap && mSrc) {
                CFRunLoopAddSource(rl, mSrc, kCFRunLoopCommonModes);
                CGEventTapEnable(mTap, false);
            }

            impl_->threadId.store(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pthread_self())),
                                  std::memory_order_release);
            impl_->running.store(true, std::memory_order_release);
            ok.store(true, std::memory_order_release);
            ready.store(true, std::memory_order_release);

            CFRunLoopRun();

            impl_->cancelHoldTimerOnTapThread();
            impl_->cancelDismissTimerOnTapThread();
            CGEventTapEnable(tap, false);
            CFRunLoopRemoveSource(rl, src, kCFRunLoopCommonModes);
            CFRelease(src);
            CFRelease(tap);
            if (mTap) {
                CGEventTapEnable(mTap, false);
                if (mSrc) {
                    CFRunLoopRemoveSource(rl, mSrc, kCFRunLoopCommonModes);
                    CFRelease(mSrc);
                }
                CFRelease(mTap);
            }
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->eventTap = nullptr;
                impl_->moveTap = nullptr;
                impl_->moveTapEnabled = false;
                impl_->runLoop = nullptr;
            }
            impl_->running.store(false, std::memory_order_release);
        }
    });

    while (!ready.load(std::memory_order_acquire)) platform::sleepMs(5);
    if (!ok.load(std::memory_order_acquire)) {
        if (impl_->tapThread.joinable()) impl_->tapThread.join();
        return false;
    }
    impl_->installGestureTap();
    impl_->installPressureMonitors();
    return true;
}

void HotkeyMonitor::stop() {
    if (!impl_) return;
    impl_->removePressureMonitors();
    impl_->removeGestureTap();
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->runLoop) CFRunLoopStop(impl_->runLoop);
    }
    if (impl_->tapThread.joinable()) impl_->tapThread.join();
    impl_->onEvent = nullptr;
}

void HotkeyMonitor::updateConfig(const AppConfig& cfg) {
    impl_->lastConfig = cfg;
    const auto tpCaps = platform::detectTouchpadCapabilities();
    const int newGestureMode = parseTrackpadGestureMode(cfg.trackpadLookupGesture);
    const bool wantGestureTap = tpCaps.hasTouchpad && (newGestureMode != 0);
    impl_->hasGestureTapMask = wantGestureTap;

    impl_->appEnabled.store(cfg.enabled, std::memory_order_release);
    impl_->trackpadGestureMode.store(newGestureMode, std::memory_order_release);

    if (impl_->running.load(std::memory_order_acquire)) {
        if (cfg.enabled && wantGestureTap) {
            impl_->installGestureTap();
            impl_->installPressureMonitors();
        } else {
            impl_->removeGestureTap();
            impl_->removePressureMonitors();
        }
    }

    HookConfig next = HotkeyStateMachine::buildHookConfig(cfg);
    const bool enableTap = cfg.enabled;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->runLoop) {
        CFRunLoopPerformBlock(impl_->runLoop, kCFRunLoopCommonModes, ^{
            auto ops = impl_->makeOps();
            impl_->state.cancelActiveRegionDrag(ops);
            impl_->state.cancelPendingHold(ops);
            impl_->state.cancelDeferredAutoLeave(ops);
            impl_->state.reset(next, false);
            if (impl_->eventTap) CGEventTapEnable(impl_->eventTap, enableTap);
            impl_->syncMoveTapEnabledOnTapThread();
        });
        CFRunLoopWakeUp(impl_->runLoop);
    } else {
        impl_->state.reset(next, false);
    }
}

void HotkeyMonitor::resetKeyState() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->runLoop) {
        CFRunLoopPerformBlock(impl_->runLoop, kCFRunLoopCommonModes, ^{
            auto ops = impl_->makeOps();
            impl_->state.cancelActiveRegionDrag(ops);
            impl_->state.cancelPendingHold(ops);
            impl_->state.resetKeys();
            impl_->syncMoveTapEnabledOnTapThread();
        });
        CFRunLoopWakeUp(impl_->runLoop);
    }
}

bool HotkeyMonitor::isHealthy() const {
    if (!impl_ || !impl_->running.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (!impl_->eventTap) return false;
        if (!impl_->appEnabled.load(std::memory_order_acquire)) return true;
        if (!CGEventTapIsEnabled(impl_->eventTap)) return false;
    }
    if ([NSThread isMainThread] && impl_->gestureTap &&
        impl_->trackpadGestureMode.load(std::memory_order_acquire) != 0) {
        if (!CGEventTapIsEnabled(impl_->gestureTap)) return false;
    }
    return true;
}

void HotkeyMonitor::resetAndReinstall() {
    resetKeyState();
    const bool wantEnabled = impl_->appEnabled.load(std::memory_order_acquire);
    bool needRestart = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->eventTap) {
            CGEventTapEnable(impl_->eventTap, wantEnabled);
            if (wantEnabled && !CGEventTapIsEnabled(impl_->eventTap)) needRestart = true;
        } else {
            needRestart = true;
        }
    }
    if (needRestart && impl_->onEvent && AXIsProcessTrusted()) {
        EventCallback cb = impl_->onEvent;
        AppConfig cfg = impl_->lastConfig;
        logInfo("Reinstalling macOS CGEventTap");
        start(std::move(cb), cfg);
    } else if (impl_->running.load(std::memory_order_acquire)) {
        if (wantEnabled && impl_->hasGestureTapMask) {
            impl_->installGestureTap();
        } else {
            impl_->removeGestureTap();
        }
    }
}

void HotkeyMonitor::updatePopupState(bool visible, const RectI& cardRect, const RectI& anchorWordRect,
                                     bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave,
                                     bool ttsHoldAutoLeave) {
    // Only wake tap thread when visibility/pin/TTS-hold/generation changes (not on height animation frames).
    if (impl_->popupStore.update(visible, cardRect, anchorWordRect, isNewShow, pinned,
                                 requireEnterBeforeAutoLeave, ttsHoldAutoLeave)) {
        if (impl_->testHooks) {
            impl_->state.onPopupStateChanged(impl_->makeOps());
            return;
        }
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->runLoop) {
            CFRunLoopPerformBlock(impl_->runLoop, kCFRunLoopCommonModes, ^{
                impl_->state.onPopupStateChanged(impl_->makeOps());
                impl_->syncMoveTapEnabledOnTapThread();
            });
            CFRunLoopWakeUp(impl_->runLoop);
        }
    }
}

void HotkeyMonitor::setSnipActive(bool active) {
    if (impl_) impl_->snipActive.store(active, std::memory_order_release);
}

uint64_t HotkeyMonitor::hookThreadId() const {
    return impl_ ? impl_->threadId.load(std::memory_order_acquire) : 0ULL;
}

void HotkeyMonitor::attachTestHooks(const TestHooks* hooks, const AppConfig& cfg) {
    impl_->testHooks = hooks;
    impl_->state.reset(HotkeyStateMachine::buildHookConfig(cfg), true);
}

bool HotkeyMonitor::feedKeyForTest(const KeyEvent& ev) {
    return impl_->state.handleKey(ev, impl_->makeOps());
}

bool HotkeyMonitor::feedMouseForTest(const MouseEvent& ev) {
    return impl_->state.handleMouse(ev, impl_->makeOps());
}

void HotkeyMonitor::fireHoldTimerForTest() {
    impl_->state.onHoldTimer(impl_->makeOps());
}

void HotkeyMonitor::fireDismissTimerForTest() {
    impl_->state.onDismissTimer(impl_->makeOps());
}

void HotkeyMonitor::resetKeyStateForTest() {
    auto ops = impl_->makeOps();
    impl_->state.cancelActiveRegionDrag(ops);
    impl_->state.cancelPendingHold(ops);
    impl_->state.cancelDeferredAutoLeave(ops);
    impl_->state.resetKeys();
}

} // namespace hoverdict
