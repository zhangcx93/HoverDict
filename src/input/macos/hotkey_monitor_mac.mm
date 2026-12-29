#include "input/hotkey_monitor.h"
#include "input/touchpad_gesture.h"
#include "common/log.h"
#include "platform/display.h"
#include "platform/macos/cursor_state_mac.h"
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

struct PreHeldMacKeyPair {
    CGKeyCode cgKey;
    int vk;
};

constexpr PreHeldMacKeyPair kPreHeldNonModKeys[] = {
    { kVK_Tab, KeyCode::Tab }, { kVK_Space, KeyCode::Space }, { kVK_ANSI_Grave, KeyCode::Grave },
    { kVK_F1, KeyCode::F1 }, { kVK_F2, KeyCode::F1 + 1 }, { kVK_F3, KeyCode::F1 + 2 },
    { kVK_F4, KeyCode::F1 + 3 }, { kVK_F5, KeyCode::F1 + 4 }, { kVK_F6, KeyCode::F1 + 5 },
    { kVK_F7, KeyCode::F1 + 6 }, { kVK_F8, KeyCode::F8 }, { kVK_F9, KeyCode::F9 },
    { kVK_F10, KeyCode::F1 + 9 }, { kVK_F11, KeyCode::F1 + 10 }, { kVK_F12, KeyCode::F12 },
    { kVK_ANSI_A, 'A' }, { kVK_ANSI_B, 'B' }, { kVK_ANSI_C, 'C' }, { kVK_ANSI_D, 'D' },
    { kVK_ANSI_E, 'E' }, { kVK_ANSI_F, 'F' }, { kVK_ANSI_G, 'G' }, { kVK_ANSI_H, 'H' },
    { kVK_ANSI_I, 'I' }, { kVK_ANSI_J, 'J' }, { kVK_ANSI_K, 'K' }, { kVK_ANSI_L, 'L' },
    { kVK_ANSI_M, 'M' }, { kVK_ANSI_N, 'N' }, { kVK_ANSI_O, 'O' }, { kVK_ANSI_P, 'P' },
    { kVK_ANSI_Q, 'Q' }, { kVK_ANSI_R, 'R' }, { kVK_ANSI_S, 'S' }, { kVK_ANSI_T, 'T' },
    { kVK_ANSI_U, 'U' }, { kVK_ANSI_V, 'V' }, { kVK_ANSI_W, 'W' }, { kVK_ANSI_X, 'X' },
    { kVK_ANSI_Y, 'Y' }, { kVK_ANSI_Z, 'Z' },
    { kVK_ANSI_0, '0' }, { kVK_ANSI_1, '1' }, { kVK_ANSI_2, '2' }, { kVK_ANSI_3, '3' },
    { kVK_ANSI_4, '4' }, { kVK_ANSI_5, '5' }, { kVK_ANSI_6, '6' }, { kVK_ANSI_7, '7' },
    { kVK_ANSI_8, '8' }, { kVK_ANSI_9, '9' },
};

bool isMacSystemForceClickSuppressed() {
    CFPropertyListRef val = CFPreferencesCopyAppValue(
        CFSTR("ForceSuppressed"), CFSTR("com.apple.AppleMultitouchTrackpad"));
    if (!val) return false;
    bool suppressed = false;
    if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
        suppressed = (CFBooleanGetValue(static_cast<CFBooleanRef>(val)) == true);
    } else if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        int num = 0;
        if (CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberIntType, &num)) {
            suppressed = (num != 0);
        }
    }
    CFRelease(val);
    return suppressed;
}

bool isSystemSettingsBundleMac(const std::string& bundleIdUtf8) {
    const std::string low = toLowerAscii(bundleIdUtf8);
    return low == "com.apple.systempreferences" || low == "com.apple.preferences" ||
           low == "com.apple.settings";
}

// Excludes desktop shells, browsers, IDEs, terminals, and document viewers running in native
// macOS Full-Screen Spaces so fullscreen-game heuristics apply only to actual fullscreen games.
bool isKnownDesktopNonGameBundleMac(const std::string& bundleIdUtf8) {
    if (bundleIdUtf8.empty()) return false;
    const std::string low = toLowerAscii(bundleIdUtf8);
    static constexpr const char* kExactOrPrefixes[] = {
        "com.apple.finder",
        "com.apple.dock",
        "com.apple.safari",
        "com.apple.preview",
        "com.apple.terminal",
        "com.apple.dt.xcode",
        "com.apple.notes",
        "com.apple.mail",
        "com.apple.systempreferences",
        "com.apple.preferences",
        "com.apple.settings",
        "com.apple.iwork.",
        "com.google.chrome",
        "com.google.antigravity",
        "com.microsoft.edgemac",
        "com.microsoft.vscode",
        "com.microsoft.word",
        "com.microsoft.excel",
        "com.microsoft.powerpoint",
        "org.mozilla.firefox",
        "company.thebrowser.browser",
        "com.brave.browser",
        "com.operasoftware.opera",
        "com.vivaldi.vivaldi",
        "com.todesktop.",
        "com.googlecode.iterm2",
        "dev.warp.warp-stable",
        "com.mitchellh.ghostty",
        "com.github.wez.wezterm",
        "org.alacritty",
        "md.obsidian",
        "notion.id",
        "com.readdle.pdfexpert-mac",
    };
    for (const char* p : kExactOrPrefixes) {
        if (low.rfind(p, 0) == 0) return true;
    }
    return false;
}

// macOS CGEventType 29 (NSEventTypeGesture) wraps all trackpad HID sub-events; field 110 holds
// the underlying IOHIDEventType (11 = Digitizer 1-finger touch, 32 = Force Touch pressure stage).
constexpr CGEventField kCgGestureHidTypeField = static_cast<CGEventField>(110);
constexpr int64_t kIoHidEventTypeForce = 32;

} // namespace

struct HotkeyMonitor::Impl {
    enum FullscreenProbeState : int {
        kProbeNotGame = 0,
        kProbeNeeded  = 1,
        kProbeIsGame  = 2,
    };

    EventCallback onEvent;
    AppConfig lastConfig;
    bool hasLastConfig = false;
    const TestHooks* testHooks = nullptr;
    std::atomic<bool> running{ false };
    std::atomic<bool> appEnabled{ true };
    std::atomic<bool> snipActive{ false };
    std::atomic<bool> hasBareMouseDrag{ false };
    std::atomic<int> trackpadGestureMode{ 1 }; // 0=off, 1=quicklook, 2=force_click
    bool hasGestureTapMask = false;
    std::atomic<uint64_t> threadId{ 0 };
    std::thread tapThread;
    CFRunLoopRef runLoop = nullptr;
    CFMachPortRef flagsTap = nullptr;
    CFMachPortRef keyTap = nullptr;
    CFMachPortRef buttonTap = nullptr;
    CFMachPortRef leftClickWatchTap = nullptr;
    CFMachPortRef moveTap = nullptr;
    std::atomic<bool> keyTapEnabled{ false };
    std::atomic<bool> buttonTapEnabled{ false };
    std::atomic<bool> leftClickWatchTapEnabled{ false };
    std::atomic<bool> hasActiveTapState{ false };
    uint32_t activeButtonTapButtonsMask = 0;
    bool moveTapEnabled = false;
    bool wantStateMoveEvents = false;
    CFRunLoopTimerRef holdTimer = nullptr;
    CFRunLoopTimerRef dismissTimer = nullptr;
    CFRunLoopTimerRef forceArmTimer = nullptr;
    CFRunLoopTimerRef forceExpireTimer = nullptr;
    std::mutex mu;

    std::atomic<int> fullscreenProbeState{ kProbeNotGame };
    std::atomic<int> frontCandidatePid{ 0 };
    std::atomic<uint64_t> workspaceGen{ 0 };
    std::atomic<bool> lastFrontWasSysSettings{ false };
    std::atomic<bool> fullscreenGameActive{ false };
    std::atomic<int> fullscreenCenterX{ 0 };
    std::atomic<int> fullscreenCenterY{ 0 };
    std::atomic<bool> mouselookCursorLocked{ false };
    std::atomic<bool> hasLastMovePt{ false };
    std::atomic<int> lastMoveX{ 0 };
    std::atomic<int> lastMoveY{ 0 };
    std::atomic<int> lockedMoveStreak{ 0 };

    std::atomic<int> lastPressureStage{ 0 };
    std::atomic<uint64_t> lastGestureTriggerMs{ 0 };
    std::atomic<uint64_t> lastForceTriggerMs{ 0 };
    std::atomic<bool> forceClickFiredThisPress{ false };
    std::atomic<bool> supportsForceClick{ false };
    std::atomic<bool> forceSuppressed{ false };
    std::atomic<bool> leftBtnDown{ false };
    std::atomic<int> leftDownX{ 0 };
    std::atomic<int> leftDownY{ 0 };

    // Discrete QuickLook / Pressure tap (types 33 & 34 only — zero events on 1-finger cursor
    // move or 2-finger scroll) + on-demand Force Touch gesture tap (type 29, armed strictly after
    // 65ms stationary LeftMouseDown on Force-Touch trackpads). Both run on CFRunLoopGetMain()
    // because +[NSEvent eventWithCGEvent:] asserts main_queue on macOS 15/26+.
    std::shared_ptr<std::atomic<bool>> gestureTapAlive;
    CFMachPortRef gestureTap = nullptr;
    CFRunLoopSourceRef gestureTapSource = nullptr;
    std::mutex forceTapMu;
    CFMachPortRef forceGestureTap = nullptr;
    CFRunLoopSourceRef forceGestureTapSource = nullptr;
    std::atomic<bool> forceTapEnabled{ false };
    bool gestureTapInstalled = false;

    bool effectiveForceClickActive() const {
        const int gMode = trackpadGestureMode.load(std::memory_order_acquire);
        return appEnabled.load(std::memory_order_acquire) &&
               supportsForceClick.load(std::memory_order_acquire) &&
               !forceSuppressed.load(std::memory_order_acquire) &&
               (gMode == 1 || gMode == 2);
    }

    void updateBareMouseDragFlag(const HookConfig& hc) {
        hasBareMouseDrag.store(hc.enabled && hc.paragraphEnabled &&
                               hc.paraDragBtnVk != 0 && hc.paraDragModCount == 0,
                               std::memory_order_release);
    }

    void setMouselookLocked(bool locked) {
        mouselookCursorLocked.store(locked, std::memory_order_release);
        platform::setMacMouselookCursorLocked(locked);
    }

    bool isLiveCursorVisible() const {
        return !mouselookCursorLocked.load(std::memory_order_acquire);
    }

    bool queryIsFullscreenGameActive() {
        const int st = fullscreenProbeState.load(std::memory_order_acquire);
        if (st == kProbeIsGame) return true;
        if (st == kProbeNotGame) return false;

        const uint64_t snapGen = workspaceGen.load(std::memory_order_acquire);
        const int targetPid = frontCandidatePid.load(std::memory_order_acquire);
        if (targetPid <= 1 || targetPid == getpid()) {
            fullscreenProbeState.store(kProbeNotGame, std::memory_order_release);
            return false;
        }

        bool isFull = false;
        int centerX = 0;
        int centerY = 0;
        @autoreleasepool {
            CFArrayRef winList = CGWindowListCopyWindowInfo(
                kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                kCGNullWindowID);
            if (winList) {
                NSArray* arr = (__bridge NSArray*)winList;
                for (NSDictionary* info in arr) {
                    NSNumber* pidNum = info[(__bridge NSString*)kCGWindowOwnerPID];
                    if (!pidNum || [pidNum intValue] != targetPid) continue;
                    NSNumber* layerNum = info[(__bridge NSString*)kCGWindowLayer];
                    const int layer = layerNum ? [layerNum intValue] : 0;
                    if (layer < 0 || layer > 25) continue;
                    NSNumber* alphaNum = info[(__bridge NSString*)kCGWindowAlpha];
                    if (alphaNum && [alphaNum doubleValue] <= 0.01) continue;
                    NSDictionary* boundsDict = info[(__bridge NSString*)kCGWindowBounds];
                    CGRect b = CGRectZero;
                    if (!boundsDict || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &b)) {
                        continue;
                    }
                    if (b.size.width < 320.0 || b.size.height < 240.0) continue;
                    const int cx = static_cast<int>(std::lround(b.origin.x + b.size.width * 0.5));
                    const int cy = static_cast<int>(std::lround(b.origin.y + b.size.height * 0.5));
                    const auto disp = platform::getDisplayInfoAtPoint({ cx, cy });
                    if (disp.monitorRect.empty()) continue;
                    const RectI wr{
                        static_cast<int>(std::lround(b.origin.x)),
                        static_cast<int>(std::lround(b.origin.y)),
                        static_cast<int>(std::lround(b.origin.x + b.size.width)),
                        static_cast<int>(std::lround(b.origin.y + b.size.height))
                    };
                    if (wr.left <= disp.monitorRect.left + 4 &&
                        wr.top <= disp.monitorRect.top + 4 &&
                        wr.right >= disp.monitorRect.right - 4 &&
                        wr.bottom >= disp.monitorRect.bottom - 4) {
                        isFull = true;
                        centerX = cx;
                        centerY = cy;
                        break;
                    }
                }
                CFRelease(winList);
            }
        }

        if (workspaceGen.load(std::memory_order_acquire) == snapGen) {
            fullscreenCenterX.store(centerX, std::memory_order_relaxed);
            fullscreenCenterY.store(centerY, std::memory_order_relaxed);
            fullscreenGameActive.store(isFull, std::memory_order_release);
            fullscreenProbeState.store(isFull ? kProbeIsGame : kProbeNotGame, std::memory_order_release);
            if (!isFull) {
                hasLastMovePt.store(false, std::memory_order_release);
                lockedMoveStreak.store(0, std::memory_order_relaxed);
                setMouselookLocked(false);
            }
        }
        return isFull;
    }

    void handleWorkspaceChanged(int64_t frontPid, const std::string& bundleIdUtf8) {
        std::string resolvedBundle = bundleIdUtf8;
        if (frontPid <= 0) {
            @autoreleasepool {
                NSRunningApplication* front = [[NSWorkspace sharedWorkspace] frontmostApplication];
                if (front) {
                    frontPid = static_cast<int64_t>(front.processIdentifier);
                    if (front.bundleIdentifier) {
                        const char* raw = [front.bundleIdentifier UTF8String];
                        if (raw) resolvedBundle = raw;
                    }
                }
            }
        }

        workspaceGen.fetch_add(1, std::memory_order_acq_rel);
        hasLastMovePt.store(false, std::memory_order_release);
        lockedMoveStreak.store(0, std::memory_order_relaxed);
        setMouselookLocked(false);
        fullscreenGameActive.store(false, std::memory_order_release);

        if (frontPid <= 1 || frontPid == getpid() || isKnownDesktopNonGameBundleMac(resolvedBundle)) {
            frontCandidatePid.store(0, std::memory_order_relaxed);
            fullscreenProbeState.store(kProbeNotGame, std::memory_order_release);
        } else {
            frontCandidatePid.store(static_cast<int>(frontPid), std::memory_order_release);
            fullscreenProbeState.store(kProbeNeeded, std::memory_order_release);
        }

        const bool inSysSettings = isSystemSettingsBundleMac(resolvedBundle);
        const bool wasSysSettings = lastFrontWasSysSettings.exchange(inSysSettings, std::memory_order_acq_rel);
        bool forcePrefChanged = false;
        if (wasSysSettings && !inSysSettings) {
            const bool nextSuppressed = isMacSystemForceClickSuppressed();
            forcePrefChanged = (forceSuppressed.exchange(nextSuppressed, std::memory_order_acq_rel) != nextSuppressed);
        }

        if (forcePrefChanged || hasBareMouseDrag.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(mu);
            if (runLoop) {
                CFRunLoopPerformBlock(runLoop, kCFRunLoopCommonModes, ^{
                    syncTapsOnTapThread();
                });
                CFRunLoopWakeUp(runLoop);
            }
        }
    }

    bool isTouchpadLookupSuppressedInGame() {
        if (testHooks) {
            const bool inGame = testHooks->isFullscreenGameActive && testHooks->isFullscreenGameActive(testHooks->ctx);
            const bool curVis = !testHooks->isCursorVisible || testHooks->isCursorVisible(testHooks->ctx);
            return inGame && !curVis;
        }
        return queryIsFullscreenGameActive() && !isLiveCursorVisible();
    }

    bool isPointNearFullscreenCenter(PointI pt, int radiusPt = 24) {
        if (!queryIsFullscreenGameActive()) return false;
        const int cx = fullscreenCenterX.load(std::memory_order_relaxed);
        const int cy = fullscreenCenterY.load(std::memory_order_relaxed);
        return std::abs(pt.x - cx) <= radiusPt && std::abs(pt.y - cy) <= radiusPt;
    }

    bool isForceClickStationary(PointI curPt) const {
        if (!leftBtnDown.load(std::memory_order_acquire)) return true;
        const int64_t dx = static_cast<int64_t>(curPt.x) - leftDownX.load(std::memory_order_relaxed);
        const int64_t dy = static_cast<int64_t>(curPt.y) - leftDownY.load(std::memory_order_relaxed);
        return (dx * dx + dy * dy) <= (16LL * 16LL);
    }

    void tryEmitTrackpadLookup(const char* sourceTag, PointI pt, uint64_t cooldownMs) {
        if (isTouchpadLookupSuppressedInGame()) return;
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

    void setForceGestureTapEnabled(bool enable) {
        std::lock_guard<std::mutex> lk(forceTapMu);
        if (!forceGestureTap) {
            forceTapEnabled.store(false, std::memory_order_release);
            return;
        }
        if (forceTapEnabled.load(std::memory_order_relaxed) != enable) {
            forceTapEnabled.store(enable, std::memory_order_release);
            CGEventTapEnable(forceGestureTap, enable);
        }
    }

    void handlePressureEvent(CGEventRef event, int stage) {
        const int prevStage = lastPressureStage.exchange(stage, std::memory_order_acq_rel);
        if (stage >= 2) {
            const CGEventFlags mods = CGEventGetFlags(event) &
                (kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate | kCGEventFlagMaskControl);
            PointI curPt = currentCursorQuartzPoint(event);
            if (mods == 0 && isForceClickStationary(curPt) &&
                prevStage < 2 && !forceClickFiredThisPress.load(std::memory_order_acquire)) {
                forceClickFiredThisPress.store(true, std::memory_order_release);
                lastForceTriggerMs.store(platform::monotonicMs(), std::memory_order_release);
                tryEmitTrackpadLookup("Force Touch", curPt, 280ULL);
            }
        } else if (stage == 0) {
            forceClickFiredThisPress.store(false, std::memory_order_release);
        }
    }

    void installGestureTap() {
        const auto tpCaps = platform::detectTouchpadCapabilities();
        supportsForceClick.store(tpCaps.supportsForceClick, std::memory_order_release);
        forceSuppressed.store(isMacSystemForceClickSuppressed(), std::memory_order_release);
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
                    if (!en) rawSelf->setForceGestureTapEnabled(false);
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
        const bool wantForceSubTap = tpCaps.supportsForceClick;
        Impl* rawSelf = this;

        auto setupBlock = ^{
            if (!alive->load(std::memory_order_acquire)) return;
            // IMPORTANT: Do NOT include NSEventTypeGesture (CGEventType 29) in the always-on tap!
            // WindowServer broadcasts CGEventType 29 (hidType 11 Digitizer) at 120-240Hz on every
            // 1-finger trackpad cursor move. Keep the permanent tap strictly on discrete QuickLook
            // (33) and Pressure (34) so normal cursor movement & 2-finger scrolling trigger 0 wakeups.
            CGEventMask gMask =
                CGEventMaskBit(static_cast<CGEventType>(NSEventTypeQuickLook)) |
                CGEventMaskBit(static_cast<CGEventType>(NSEventTypePressure));
            CFMachPortRef gTap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                gMask, Impl::gestureTapCallback, rawSelf);
            if (!gTap) {
                logWarn("Failed to create main-thread macOS trackpad QuickLook CGEventTap");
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

            if (wantForceSubTap) {
                CGEventMask fMask = CGEventMaskBit(static_cast<CGEventType>(NSEventTypeGesture));
                CFMachPortRef fTap = CGEventTapCreate(
                    kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                    fMask, Impl::forceGestureTapCallback, rawSelf);
                if (fTap) {
                    CFRunLoopSourceRef fSrc = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, fTap, 0);
                    if (fSrc) {
                        CFRunLoopAddSource(CFRunLoopGetMain(), fSrc, kCFRunLoopCommonModes);
                        CGEventTapEnable(fTap, false);
                        std::lock_guard<std::mutex> lk(rawSelf->forceTapMu);
                        rawSelf->forceGestureTap = fTap;
                        rawSelf->forceGestureTapSource = fSrc;
                        rawSelf->forceTapEnabled.store(false, std::memory_order_release);
                    } else {
                        CFMachPortInvalidate(fTap);
                        CFRelease(fTap);
                    }
                }
            }
        };

        if ([NSThread isMainThread]) {
            setupBlock();
        } else {
            dispatch_async(dispatch_get_main_queue(), setupBlock);
        }
    }

    void removeGestureTap() {
        bool hasForce = false;
        {
            std::lock_guard<std::mutex> lk(forceTapMu);
            hasForce = (forceGestureTap != nullptr || forceGestureTapSource != nullptr);
        }
        const bool hadTap = gestureTapInstalled || gestureTap != nullptr || gestureTapSource != nullptr || hasForce;
        gestureTapInstalled = false;
        if (gestureTapAlive) {
            gestureTapAlive->store(false, std::memory_order_release);
            gestureTapAlive.reset();
        }
        if (!hadTap) return;
        Impl* rawSelf = this;
        auto cleanupBlock = ^{
            {
                std::lock_guard<std::mutex> lk(rawSelf->forceTapMu);
                rawSelf->forceTapEnabled.store(false, std::memory_order_release);
                if (rawSelf->forceGestureTap) {
                    CGEventTapEnable(rawSelf->forceGestureTap, false);
                    if (rawSelf->forceGestureTapSource) {
                        CFRunLoopRemoveSource(CFRunLoopGetMain(), rawSelf->forceGestureTapSource, kCFRunLoopCommonModes);
                        CFRelease(rawSelf->forceGestureTapSource);
                        rawSelf->forceGestureTapSource = nullptr;
                    }
                    CFMachPortInvalidate(rawSelf->forceGestureTap);
                    CFRelease(rawSelf->forceGestureTap);
                    rawSelf->forceGestureTap = nullptr;
                } else if (rawSelf->forceGestureTapSource) {
                    CFRunLoopRemoveSource(CFRunLoopGetMain(), rawSelf->forceGestureTapSource, kCFRunLoopCommonModes);
                    CFRelease(rawSelf->forceGestureTapSource);
                    rawSelf->forceGestureTapSource = nullptr;
                }
            }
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
        if (!self->appEnabled.load(std::memory_order_acquire) || self->isTouchpadLookupSuppressedInGame()) {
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

        if (rawType != static_cast<uint64_t>(NSEventTypePressure) || ![NSThread isMainThread]) {
            return event;
        }
        @autoreleasepool {
            NSEvent* nsEv = [NSEvent eventWithCGEvent:event];
            if (nsEv && nsEv.type == NSEventTypePressure) {
                self->handlePressureEvent(event, static_cast<int>(nsEv.stage));
                if (nsEv.stage >= 2 && self->forceClickFiredThisPress.load(std::memory_order_acquire)) {
                    return nullptr;
                }
            }
        }
        return event;
    }

    static CGEventRef forceGestureTapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            std::lock_guard<std::mutex> lk(self->forceTapMu);
            if (self->forceGestureTap && self->forceTapEnabled.load(std::memory_order_relaxed)) {
                CGEventTapEnable(self->forceGestureTap, true);
            }
            return event;
        }
        if (!self->forceTapEnabled.load(std::memory_order_acquire) ||
            !self->appEnabled.load(std::memory_order_acquire) ||
            self->isTouchpadLookupSuppressedInGame()) {
            return event;
        }
        // Fast C-level pre-filter: skip 1-finger Digitizer touch packets (hidType 11) in O(1)
        // without allocating an NSEvent or entering HIToolbox/_initTouches.
        if (CGEventGetIntegerValueField(event, kCgGestureHidTypeField) != kIoHidEventTypeForce) {
            return event;
        }
        if (!self->isForceClickStationary(currentCursorQuartzPoint(event))) {
            self->setForceGestureTapEnabled(false);
            return event;
        }
        if (![NSThread isMainThread]) {
            return event;
        }
        @autoreleasepool {
            NSEvent* nsEv = [NSEvent eventWithCGEvent:event];
            if (nsEv && nsEv.type == NSEventTypePressure) {
                self->handlePressureEvent(event, static_cast<int>(nsEv.stage));
                if (nsEv.stage >= 2 && self->forceClickFiredThisPress.load(std::memory_order_acquire)) {
                    return nullptr;
                }
            }
        }
        return event;
    }

    PopupSnapshotStore popupStore;

    HotkeyStateMachine state;

    void pruneStaleButtonTapMaskOnTapThread() {
        if (activeButtonTapButtonsMask == 0) return;
        constexpr CGEventSourceStateID kSrc = kCGEventSourceStateCombinedSessionState;
        auto checkBit = [&](uint32_t bit, CGMouseButton btn) {
            if ((activeButtonTapButtonsMask & bit) != 0 && !CGEventSourceButtonState(kSrc, btn)) {
                activeButtonTapButtonsMask &= ~bit;
            }
        };
        checkBit(1u << 0, kCGMouseButtonLeft);
        checkBit(1u << 1, kCGMouseButtonRight);
        checkBit(1u << 2, kCGMouseButtonCenter);
        checkBit(1u << 3, static_cast<CGMouseButton>(3));
        checkBit(1u << 4, static_cast<CGMouseButton>(4));
    }

    void syncTapsOnTapThread(bool fromButtonCallback = false) {
        const bool enabled = appEnabled.load(std::memory_order_acquire);
        if (!fromButtonCallback && activeButtonTapButtonsMask != 0) {
            pruneStaleButtonTapMaskOnTapThread();
        }
        if (!enabled) {
            activeButtonTapButtonsMask = 0;
            cancelForceArmTimerOnTapThread();
            cancelForceExpireTimerOnTapThread();
        }

        PopupSnapshot snap{};
        popupStore.readLockFree(snap);
        const bool snip = snipActive.load(std::memory_order_acquire);
        const HotkeyOps ops = makeOps();

        const bool wantKey = enabled && state.needsKeyDownUpTap(snap, snip);
        if (keyTap && wantKey != keyTapEnabled.load(std::memory_order_relaxed)) {
            keyTapEnabled.store(wantKey, std::memory_order_release);
            CGEventTapEnable(keyTap, wantKey);
        }

        const bool wantBtn = enabled &&
            (activeButtonTapButtonsMask != 0 || state.needsMouseButtonTapMac(snap, &ops));
        if (buttonTap && wantBtn != buttonTapEnabled.load(std::memory_order_relaxed)) {
            buttonTapEnabled.store(wantBtn, std::memory_order_release);
            CGEventTapEnable(buttonTap, wantBtn);
        }

        const bool wantLeftWatch = effectiveForceClickActive() && !wantBtn;
        if (leftClickWatchTap && wantLeftWatch != leftClickWatchTapEnabled.load(std::memory_order_relaxed)) {
            leftClickWatchTapEnabled.store(wantLeftWatch, std::memory_order_release);
            CGEventTapEnable(leftClickWatchTap, wantLeftWatch);
        }

        if (moveTap) {
            wantStateMoveEvents = enabled && state.needsMouseMoveTracking(snap);
            if (wantStateMoveEvents != moveTapEnabled) {
                moveTapEnabled = wantStateMoveEvents;
                if (!wantStateMoveEvents) {
                    hasLastMovePt.store(false, std::memory_order_release);
                    lockedMoveStreak.store(0, std::memory_order_relaxed);
                    setMouselookLocked(false);
                }
                CGEventTapEnable(moveTap, wantStateMoveEvents);
            }
        }

        hasActiveTapState.store(state.hasActiveState() || activeButtonTapButtonsMask != 0,
                                std::memory_order_release);
    }

    static void holdTimerCallback(CFRunLoopTimerRef /*timer*/, void* info) {
        auto* self = static_cast<Impl*>(info);
        if (self) {
            self->state.onHoldTimer(self->makeOps());
            self->syncTapsOnTapThread();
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
            self->syncTapsOnTapThread();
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

    void cancelForceArmTimerOnTapThread() {
        if (forceArmTimer) {
            CFRunLoopTimerInvalidate(forceArmTimer);
            CFRelease(forceArmTimer);
            forceArmTimer = nullptr;
        }
    }

    void cancelForceExpireTimerOnTapThread() {
        if (forceExpireTimer) {
            CFRunLoopTimerInvalidate(forceExpireTimer);
            CFRelease(forceExpireTimer);
            forceExpireTimer = nullptr;
        }
    }

    static void forceExpireTimerCallback(CFRunLoopTimerRef /*timer*/, void* info) {
        auto* self = static_cast<Impl*>(info);
        if (!self) return;
        self->cancelForceExpireTimerOnTapThread();
        if (!self->forceClickFiredThisPress.load(std::memory_order_acquire) &&
            self->forceTapEnabled.load(std::memory_order_acquire)) {
            self->setForceGestureTapEnabled(false);
        }
    }

    void scheduleForceExpireTimerOnTapThread(uint32_t delayMs) {
        cancelForceExpireTimerOnTapThread();
        if (!runLoop) return;
        CFRunLoopTimerContext ctx{ 0, this, nullptr, nullptr, nullptr };
        CFAbsoluteTime fireAt = CFAbsoluteTimeGetCurrent() + static_cast<double>(delayMs) / 1000.0;
        forceExpireTimer = CFRunLoopTimerCreate(kCFAllocatorDefault, fireAt, 0, 0, 0, forceExpireTimerCallback, &ctx);
        if (forceExpireTimer) CFRunLoopAddTimer(runLoop, forceExpireTimer, kCFRunLoopCommonModes);
    }

    static void forceArmTimerCallback(CFRunLoopTimerRef /*timer*/, void* info) {
        auto* self = static_cast<Impl*>(info);
        if (!self) return;
        self->cancelForceArmTimerOnTapThread();
        if (!self->effectiveForceClickActive() ||
            !self->leftBtnDown.load(std::memory_order_acquire) ||
            self->isTouchpadLookupSuppressedInGame() ||
            !isCanonicalVkPhysicallyDownMac(KeyCode::LButton) ||
            !self->isForceClickStationary(platform::getCursorDisplayInfo().cursor)) {
            return;
        }
        self->setForceGestureTapEnabled(true);
        self->scheduleForceExpireTimerOnTapThread(500);
    }

    void scheduleForceArmTimerOnTapThread(uint32_t delayMs) {
        cancelForceArmTimerOnTapThread();
        if (!runLoop) return;
        CFRunLoopTimerContext ctx{ 0, this, nullptr, nullptr, nullptr };
        CFAbsoluteTime fireAt = CFAbsoluteTimeGetCurrent() + static_cast<double>(delayMs) / 1000.0;
        forceArmTimer = CFRunLoopTimerCreate(kCFAllocatorDefault, fireAt, 0, 0, 0, forceArmTimerCallback, &ctx);
        if (forceArmTimer) CFRunLoopAddTimer(runLoop, forceArmTimer, kCFRunLoopCommonModes);
    }

    void onLeftMouseDownForForceClickOnTapThread(CGEventRef event, PointI pt) {
        cancelForceArmTimerOnTapThread();
        cancelForceExpireTimerOnTapThread();
        leftDownX.store(pt.x, std::memory_order_relaxed);
        leftDownY.store(pt.y, std::memory_order_relaxed);
        leftBtnDown.store(true, std::memory_order_release);
        lastPressureStage.store(1, std::memory_order_release);
        forceClickFiredThisPress.store(false, std::memory_order_release);
        const CGEventFlags mods = CGEventGetFlags(event) &
            (kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate | kCGEventFlagMaskControl);
        if (effectiveForceClickActive() && mods == 0 && !isTouchpadLookupSuppressedInGame()) {
            scheduleForceArmTimerOnTapThread(65);
        }
    }

    void onLeftMouseUpForForceClickOnTapThread() {
        leftBtnDown.store(false, std::memory_order_release);
        lastPressureStage.store(0, std::memory_order_release);
        forceClickFiredThisPress.store(false, std::memory_order_release);
        cancelForceArmTimerOnTapThread();
        cancelForceExpireTimerOnTapThread();
        if (forceTapEnabled.load(std::memory_order_acquire)) {
            setForceGestureTapEnabled(false);
        }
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
                return s->isLiveCursorVisible();
            },
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isFullscreenGameActive) return s->testHooks->isFullscreenGameActive(s->testHooks->ctx);
                return s->queryIsFullscreenGameActive();
            },
            [](void* ctx, PointI pt) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isCursorCenterWarp) return s->testHooks->isCursorCenterWarp(s->testHooks->ctx, pt);
                return s->isPointNearFullscreenCenter(pt, 24);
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
        PointI curPt{ static_cast<int>(std::lround(loc.x)), static_cast<int>(std::lround(loc.y)) };

        if (self->queryIsFullscreenGameActive()) {
            const int64_t dx = CGEventGetIntegerValueField(event, kCGMouseEventDeltaX);
            const int64_t dy = CGEventGetIntegerValueField(event, kCGMouseEventDeltaY);
            const bool hadPrev = self->hasLastMovePt.exchange(true, std::memory_order_acq_rel);
            const int prevX = self->lastMoveX.exchange(curPt.x, std::memory_order_acq_rel);
            const int prevY = self->lastMoveY.exchange(curPt.y, std::memory_order_acq_rel);
            const int64_t deltaMag = std::abs(dx) + std::abs(dy);
            const int posMove = hadPrev ? (std::abs(curPt.x - prevX) + std::abs(curPt.y - prevY)) : 0;
            const bool nearCenter = self->isPointNearFullscreenCenter(curPt, 24);
            if (hadPrev && deltaMag >= 4 && (posMove <= 1 || nearCenter)) {
                if (self->lockedMoveStreak.fetch_add(1, std::memory_order_relaxed) + 1 >= 2) {
                    self->setMouselookLocked(true);
                }
            } else if (hadPrev && posMove >= 3 && !nearCenter) {
                self->lockedMoveStreak.store(0, std::memory_order_relaxed);
                self->setMouselookLocked(false);
            }
        }

        if (!self->wantStateMoveEvents) return event;
        MouseEvent mev{};
        mev.kind = MouseEventKind::Move;
        mev.point = curPt;
        self->state.handleMouse(mev, self->makeOps());
        self->syncTapsOnTapThread();
        return event;
    }

    static CGEventRef flagsTapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            if (self->flagsTap && self->appEnabled.load(std::memory_order_acquire)) {
                CGEventTapEnable(self->flagsTap, true);
            }
            return event;
        }
        if (type != kCGEventFlagsChanged || !self->appEnabled.load(std::memory_order_acquire)) {
            return event;
        }
        CGKeyCode kc = static_cast<CGKeyCode>(CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode));
        int vk = translateMacKeyCode(kc);
        if (vk != KeyCode::None) {
            const bool isDown = isRawModifierDownInEvent(CGEventGetFlags(event), vk);
            const HotkeyOps ops = self->makeOps();
            if (isDown && !self->keyTapEnabled.load(std::memory_order_relaxed)) {
                constexpr CGEventSourceStateID kSrc = kCGEventSourceStateCombinedSessionState;
                for (const auto& pair : kPreHeldNonModKeys) {
                    if (CGEventSourceKeyState(kSrc, pair.cgKey)) {
                        self->state.handleKey({ pair.vk, true }, ops);
                    }
                }
            }
            bool swallow = self->state.handleKey({ vk, isDown }, ops);
            self->syncTapsOnTapThread();
            if (swallow) return nullptr;
        }
        return event;
    }

    static CGEventRef keyTapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            if (self->keyTap && self->keyTapEnabled.load(std::memory_order_relaxed)) {
                CGEventTapEnable(self->keyTap, true);
            }
            return event;
        }
        if (!self->keyTapEnabled.load(std::memory_order_relaxed) ||
            !self->appEnabled.load(std::memory_order_acquire)) {
            return event;
        }
        if (type == kCGEventKeyDown || type == kCGEventKeyUp) {
            CGKeyCode kc = static_cast<CGKeyCode>(CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode));
            int vk = translateMacKeyCode(kc);
            if (vk != KeyCode::None) {
                bool swallow = self->state.handleKey({ vk, type == kCGEventKeyDown }, self->makeOps());
                self->syncTapsOnTapThread();
                if (swallow) return nullptr;
            }
        }
        return event;
    }

    static CGEventRef leftClickWatchTapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            if (self->leftClickWatchTap && self->leftClickWatchTapEnabled.load(std::memory_order_relaxed)) {
                CGEventTapEnable(self->leftClickWatchTap, true);
            }
            return event;
        }
        if (!self->leftClickWatchTapEnabled.load(std::memory_order_relaxed) ||
            !self->appEnabled.load(std::memory_order_acquire) ||
            CGEventGetIntegerValueField(event, kCGEventSourceUserData) == kReplayMouseMagicUserData) {
            return event;
        }
        if (type == kCGEventLeftMouseDown) {
            CGPoint loc = CGEventGetLocation(event);
            PointI pt{ static_cast<int>(std::lround(loc.x)), static_cast<int>(std::lround(loc.y)) };
            self->onLeftMouseDownForForceClickOnTapThread(event, pt);
        } else if (type == kCGEventLeftMouseUp) {
            self->onLeftMouseUpForForceClickOnTapThread();
        }
        return event;
    }

    static CGEventRef buttonTapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            if (self->buttonTap && self->buttonTapEnabled.load(std::memory_order_relaxed)) {
                CGEventTapEnable(self->buttonTap, true);
            }
            return event;
        }
        if (!self->buttonTapEnabled.load(std::memory_order_relaxed) ||
            !self->appEnabled.load(std::memory_order_acquire)) {
            return event;
        }
        if (CGEventGetIntegerValueField(event, kCGEventSourceUserData) == kReplayMouseMagicUserData) {
            return event;
        }

        CGPoint loc = CGEventGetLocation(event);
        MouseEvent mev{};
        mev.point = { static_cast<int>(std::lround(loc.x)), static_cast<int>(std::lround(loc.y)) };
        bool handled = true;
        uint32_t btnMaskBit = 0;
        switch (type) {
            case kCGEventLeftMouseDown:
                mev.kind = MouseEventKind::ButtonDown; mev.button = MouseButton::Left;
                btnMaskBit = 1u << 0;
                self->onLeftMouseDownForForceClickOnTapThread(event, mev.point);
                break;
            case kCGEventLeftMouseUp:
                mev.kind = MouseEventKind::ButtonUp;   mev.button = MouseButton::Left;
                btnMaskBit = 1u << 0;
                self->onLeftMouseUpForForceClickOnTapThread();
                break;
            case kCGEventRightMouseDown:
                mev.kind = MouseEventKind::ButtonDown; mev.button = MouseButton::Right;
                btnMaskBit = 1u << 1;
                break;
            case kCGEventRightMouseUp:
                mev.kind = MouseEventKind::ButtonUp;   mev.button = MouseButton::Right;
                btnMaskBit = 1u << 1;
                break;
            case kCGEventOtherMouseDown:
            case kCGEventOtherMouseUp: {
                mev.kind = (type == kCGEventOtherMouseDown) ? MouseEventKind::ButtonDown : MouseEventKind::ButtonUp;
                int64_t btn = CGEventGetIntegerValueField(event, kCGMouseEventButtonNumber);
                if (btn == 2) { mev.button = MouseButton::Middle; btnMaskBit = 1u << 2; }
                else if (btn == 3) { mev.button = MouseButton::X1; btnMaskBit = 1u << 3; }
                else if (btn == 4) { mev.button = MouseButton::X2; btnMaskBit = 1u << 4; }
                else handled = false;
                break;
            }
            default:
                handled = false;
                break;
        }
        if (handled) {
            if (mev.kind == MouseEventKind::ButtonDown) self->activeButtonTapButtonsMask |= btnMaskBit;
            else self->activeButtonTapButtonsMask &= ~btnMaskBit;
            bool swallow = self->state.handleMouse(mev, self->makeOps());
            self->syncTapsOnTapThread(/*fromButtonCallback=*/true);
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
    impl_->updateBareMouseDragFlag(initialCfg);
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
    impl_->supportsForceClick.store(tpCaps.supportsForceClick, std::memory_order_release);
    impl_->forceSuppressed.store(isMacSystemForceClickSuppressed(), std::memory_order_release);
    const bool wantGestureTap = tpCaps.hasTouchpad && (parseTrackpadGestureMode(cfg.trackpadLookupGesture) != 0);
    impl_->hasGestureTapMask = wantGestureTap;
    impl_->handleWorkspaceChanged(0, {});
    const bool initiallyEnabled = cfg.enabled;

    std::atomic<bool> ready{ false };
    std::atomic<bool> ok{ false };
    impl_->tapThread = std::thread([this, &ready, &ok, initiallyEnabled]() {
        @autoreleasepool {
            // Split discrete taps on dedicated background RunLoop:
            // 1) flagsTap: modifier transitions ONLY (0 wakeups on typing or mouse clicking!)
            // 2) keyTap: KeyDown/KeyUp, enabled strictly on demand (modifier held, popup/snip Esc, or bare key chord)
            // 3) buttonTap: mouse Down/Up, enabled strictly on demand (unpinned popup, modifier+drag, or mouse trigger)
            // 4) leftClickWatchTap: listen-only LeftDown/Up when Force Click is active & buttonTap is idle
            // 5) moveTap: listen-only mouse move/drag when holdPending, regionDrag, or unpinned auto-dismiss popup
            CFMachPortRef fTap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                CGEventMaskBit(kCGEventFlagsChanged), Impl::flagsTapCallback, impl_.get());
            if (!fTap) {
                logWarn("Failed to create macOS flags CGEventTap despite Accessibility trust; will retry on health check");
                ok.store(false, std::memory_order_release);
                ready.store(true, std::memory_order_release);
                return;
            }

            CGEventMask keyMask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp);
            CFMachPortRef kTap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                keyMask, Impl::keyTapCallback, impl_.get());

            CGEventMask btnMask =
                CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp) |
                CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp) |
                CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp);
            CFMachPortRef bTap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                btnMask, Impl::buttonTapCallback, impl_.get());

            CGEventMask lwMask = CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp);
            CFMachPortRef lwTap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionListenOnly,
                lwMask, Impl::leftClickWatchTapCallback, impl_.get());

            CGEventMask moveMask =
                CGEventMaskBit(kCGEventMouseMoved) | CGEventMaskBit(kCGEventLeftMouseDragged) |
                CGEventMaskBit(kCGEventRightMouseDragged) | CGEventMaskBit(kCGEventOtherMouseDragged);
            CFMachPortRef mTap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionListenOnly,
                moveMask, Impl::moveTapCallback, impl_.get());

            CFRunLoopRef rl = CFRunLoopGetCurrent();
            auto attachTap = [&](CFMachPortRef tap, bool en) -> CFRunLoopSourceRef {
                if (!tap) return nullptr;
                CFRunLoopSourceRef s = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
                if (s) {
                    CFRunLoopAddSource(rl, s, kCFRunLoopCommonModes);
                    CGEventTapEnable(tap, en);
                }
                return s;
            };

            CFRunLoopSourceRef fSrc  = attachTap(fTap, initiallyEnabled);
            CFRunLoopSourceRef kSrc  = attachTap(kTap, false);
            CFRunLoopSourceRef bSrc  = attachTap(bTap, false);
            CFRunLoopSourceRef lwSrc = attachTap(lwTap, false);
            CFRunLoopSourceRef mSrc  = attachTap(mTap, false);

            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->flagsTap = fTap;
                impl_->keyTap = kTap;
                impl_->buttonTap = bTap;
                impl_->leftClickWatchTap = lwTap;
                impl_->moveTap = mTap;
                impl_->keyTapEnabled.store(false, std::memory_order_release);
                impl_->buttonTapEnabled.store(false, std::memory_order_release);
                impl_->leftClickWatchTapEnabled.store(false, std::memory_order_release);
                impl_->hasActiveTapState.store(false, std::memory_order_release);
                impl_->activeButtonTapButtonsMask = 0;
                impl_->moveTapEnabled = false;
                impl_->runLoop = rl;
            }
            impl_->syncTapsOnTapThread();

            impl_->threadId.store(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pthread_self())),
                                  std::memory_order_release);
            impl_->running.store(true, std::memory_order_release);
            ok.store(true, std::memory_order_release);
            ready.store(true, std::memory_order_release);

            CFRunLoopRun();

            impl_->cancelHoldTimerOnTapThread();
            impl_->cancelDismissTimerOnTapThread();
            impl_->cancelForceArmTimerOnTapThread();
            impl_->cancelForceExpireTimerOnTapThread();

            auto detachTap = [&](CFMachPortRef tap, CFRunLoopSourceRef s) {
                if (!tap) return;
                CGEventTapEnable(tap, false);
                if (s) {
                    CFRunLoopRemoveSource(rl, s, kCFRunLoopCommonModes);
                    CFRelease(s);
                }
                CFMachPortInvalidate(tap);
                CFRelease(tap);
            };
            detachTap(fTap, fSrc);
            detachTap(kTap, kSrc);
            detachTap(bTap, bSrc);
            detachTap(lwTap, lwSrc);
            detachTap(mTap, mSrc);

            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->flagsTap = nullptr;
                impl_->keyTap = nullptr;
                impl_->buttonTap = nullptr;
                impl_->leftClickWatchTap = nullptr;
                impl_->moveTap = nullptr;
                impl_->keyTapEnabled.store(false, std::memory_order_release);
                impl_->buttonTapEnabled.store(false, std::memory_order_release);
                impl_->leftClickWatchTapEnabled.store(false, std::memory_order_release);
                impl_->hasActiveTapState.store(false, std::memory_order_release);
                impl_->activeButtonTapButtonsMask = 0;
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
    return true;
}

void HotkeyMonitor::stop() {
    if (!impl_) return;
    impl_->hasLastConfig = false;
    impl_->removeGestureTap();
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->runLoop) CFRunLoopStop(impl_->runLoop);
    }
    if (impl_->tapThread.joinable()) impl_->tapThread.join();
    impl_->fullscreenGameActive.store(false, std::memory_order_release);
    impl_->fullscreenProbeState.store(Impl::kProbeNotGame, std::memory_order_release);
    impl_->hasLastMovePt.store(false, std::memory_order_release);
    impl_->lockedMoveStreak.store(0, std::memory_order_relaxed);
    impl_->setMouselookLocked(false);
    impl_->onEvent = nullptr;
}

void HotkeyMonitor::updateConfig(const AppConfig& cfg) {
    if (impl_->hasLastConfig) {
        const auto& prev = impl_->lastConfig;
        const bool same =
            (prev.enabled == cfg.enabled) &&
            (prev.shortcutVks == cfg.shortcutVks) &&
            (prev.holdMs == cfg.holdMs) &&
            (prev.autoDismissOnLeave == cfg.autoDismissOnLeave) &&
            (prev.paragraphTranslateEnabled == cfg.paragraphTranslateEnabled) &&
            (prev.paragraphDragVks == cfg.paragraphDragVks) &&
            (prev.paragraphShortcutVks == cfg.paragraphShortcutVks) &&
            (prev.captionShortcutVks == cfg.captionShortcutVks) &&
            (prev.trackpadLookupGesture == cfg.trackpadLookupGesture) &&
            (prev.prefetchMode == cfg.prefetchMode);
        if (same) return;
    }
    impl_->lastConfig = cfg;
    impl_->hasLastConfig = true;
    const auto tpCaps = platform::detectTouchpadCapabilities();
    impl_->supportsForceClick.store(tpCaps.supportsForceClick, std::memory_order_release);
    impl_->forceSuppressed.store(isMacSystemForceClickSuppressed(), std::memory_order_release);
    const int newGestureMode = parseTrackpadGestureMode(cfg.trackpadLookupGesture);
    const bool wantGestureTap = tpCaps.hasTouchpad && (newGestureMode != 0);
    impl_->hasGestureTapMask = wantGestureTap;

    impl_->appEnabled.store(cfg.enabled, std::memory_order_release);
    impl_->trackpadGestureMode.store(newGestureMode, std::memory_order_release);

    if (impl_->running.load(std::memory_order_acquire)) {
        if (cfg.enabled && wantGestureTap) {
            impl_->installGestureTap();
        } else {
            impl_->removeGestureTap();
        }
    }

    HookConfig next = HotkeyStateMachine::buildHookConfig(cfg);
    impl_->updateBareMouseDragFlag(next);
    const bool enableTap = cfg.enabled;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->runLoop) {
        CFRunLoopPerformBlock(impl_->runLoop, kCFRunLoopCommonModes, ^{
            auto ops = impl_->makeOps();
            impl_->state.cancelActiveRegionDrag(ops);
            impl_->state.cancelPendingHold(ops);
            impl_->state.cancelDeferredAutoLeave(ops);
            impl_->state.reset(next, false);
            impl_->activeButtonTapButtonsMask = 0;
            if (impl_->flagsTap) CGEventTapEnable(impl_->flagsTap, enableTap);
            impl_->syncTapsOnTapThread();
        });
        CFRunLoopWakeUp(impl_->runLoop);
    } else {
        impl_->state.reset(next, false);
    }
}

void HotkeyMonitor::resetKeyState() {
    if (!impl_) return;
    if (!impl_->hasActiveTapState.load(std::memory_order_acquire) &&
        !impl_->leftBtnDown.load(std::memory_order_acquire) &&
        !impl_->forceTapEnabled.load(std::memory_order_acquire)) {
        return;
    }
    impl_->leftBtnDown.store(false, std::memory_order_release);
    if (impl_->forceTapEnabled.load(std::memory_order_acquire)) {
        impl_->setForceGestureTapEnabled(false);
    }
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->runLoop) {
        CFRunLoopPerformBlock(impl_->runLoop, kCFRunLoopCommonModes, ^{
            auto ops = impl_->makeOps();
            impl_->state.cancelActiveRegionDrag(ops);
            impl_->state.cancelPendingHold(ops);
            impl_->state.resetKeys();
            impl_->activeButtonTapButtonsMask = 0;
            impl_->cancelForceArmTimerOnTapThread();
            impl_->cancelForceExpireTimerOnTapThread();
            impl_->syncTapsOnTapThread();
        });
        CFRunLoopWakeUp(impl_->runLoop);
    }
}

bool HotkeyMonitor::isHealthy() const {
    if (!impl_ || !impl_->running.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (!impl_->flagsTap || !impl_->keyTap || !impl_->buttonTap) return false;
        if (!impl_->appEnabled.load(std::memory_order_acquire)) return true;
        if (!CGEventTapIsEnabled(impl_->flagsTap)) return false;
        if (impl_->keyTapEnabled.load(std::memory_order_acquire) && !CGEventTapIsEnabled(impl_->keyTap)) return false;
        if (impl_->buttonTapEnabled.load(std::memory_order_acquire) && !CGEventTapIsEnabled(impl_->buttonTap)) return false;
    }
    if ([NSThread isMainThread] && impl_->gestureTap &&
        impl_->trackpadGestureMode.load(std::memory_order_acquire) != 0) {
        if (!CGEventTapIsEnabled(impl_->gestureTap)) return false;
    }
    return true;
}

void HotkeyMonitor::resetAndReinstall() {
    resetKeyState();
    impl_->forceSuppressed.store(isMacSystemForceClickSuppressed(), std::memory_order_release);
    const bool wantEnabled = impl_->appEnabled.load(std::memory_order_acquire);
    bool needRestart = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->flagsTap && impl_->keyTap && impl_->buttonTap) {
            CGEventTapEnable(impl_->flagsTap, wantEnabled);
            if (wantEnabled && !CGEventTapIsEnabled(impl_->flagsTap)) needRestart = true;
            else if (impl_->runLoop) {
                CFRunLoopPerformBlock(impl_->runLoop, kCFRunLoopCommonModes, ^{
                    impl_->syncTapsOnTapThread();
                });
                CFRunLoopWakeUp(impl_->runLoop);
            }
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
                impl_->syncTapsOnTapThread();
            });
            CFRunLoopWakeUp(impl_->runLoop);
        }
    }
}

void HotkeyMonitor::setSnipActive(bool active) {
    if (!impl_) return;
    if (impl_->snipActive.exchange(active, std::memory_order_acq_rel) == active) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->runLoop) {
        CFRunLoopPerformBlock(impl_->runLoop, kCFRunLoopCommonModes, ^{
            impl_->syncTapsOnTapThread();
        });
        CFRunLoopWakeUp(impl_->runLoop);
    }
}

void HotkeyMonitor::notifyWorkspaceChanged(int64_t frontPid, const std::string& bundleIdUtf8) {
    if (impl_) impl_->handleWorkspaceChanged(frontPid, bundleIdUtf8);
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
