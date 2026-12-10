#include "input/hotkey_monitor.h"
#include "common/log.h"
#include "platform/display.h"
#include "platform/platform.h"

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

bool isCanonicalVkPhysicallyDownMac(int vk) {
    CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
    switch (vk) {
        case KeyCode::Control: return (flags & kCGEventFlagMaskControl) != 0;
        case KeyCode::Shift:   return (flags & kCGEventFlagMaskShift) != 0;
        case KeyCode::Alt:     return (flags & kCGEventFlagMaskAlternate) != 0;
        case KeyCode::Super:   return (flags & kCGEventFlagMaskCommand) != 0;
        default: return false;
    }
}

} // namespace

struct HotkeyMonitor::Impl {
    EventCallback onEvent;
    const TestHooks* testHooks = nullptr;
    std::atomic<bool> running{ false };
    std::atomic<uint64_t> threadId{ 0 };
    std::thread tapThread;
    CFRunLoopRef runLoop = nullptr;
    CFMachPortRef eventTap = nullptr;
    CFRunLoopTimerRef holdTimer = nullptr;
    std::mutex mu;

    mutable std::atomic<uint32_t> popupSeq{ 0 };
    PopupSnapshot popupSnap{};
    uint64_t popupGenCounter = 0;

    HotkeyStateMachine state;

    bool readPopupSnapshotLockFree(PopupSnapshot& out) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            uint32_t s1 = popupSeq.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0) continue;
            PopupSnapshot tmp = popupSnap;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (s1 == popupSeq.load(std::memory_order_acquire)) { out = tmp; return true; }
        }
        out = PopupSnapshot{};
        return false;
    }

    static void holdTimerCallback(CFRunLoopTimerRef /*timer*/, void* info) {
        auto* self = static_cast<Impl*>(info);
        if (self) self->state.onHoldTimer(self->makeOps());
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
            [](void* ctx, PopupSnapshot& out) -> bool {
                return static_cast<Impl*>(ctx)->readPopupSnapshotLockFree(out);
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
                // Replay synthetic mouse click on macOS using CGEventPost with kReplayMouseMagicUserData.
                CGPoint loc = CGPointZero;
                if (CGEventRef cur = CGEventCreate(nullptr)) {
                    loc = CGEventGetLocation(cur);
                    CFRelease(cur);
                }
                CGMouseButton btn = kCGMouseButtonCenter;
                CGEventType downType = kCGEventOtherMouseDown;
                CGEventType upType = kCGEventOtherMouseUp;
                if (mouseVk == KeyCode::RButton) {
                    btn = kCGMouseButtonRight; downType = kCGEventRightMouseDown; upType = kCGEventRightMouseUp;
                } else if (mouseVk == KeyCode::XButton1) {
                    btn = static_cast<CGMouseButton>(3);
                } else if (mouseVk == KeyCode::XButton2) {
                    btn = static_cast<CGMouseButton>(4);
                }
                if (CGEventRef dn = CGEventCreateMouseEvent(nullptr, downType, loc, btn)) {
                    CGEventSetIntegerValueField(dn, kCGEventSourceUserData, kReplayMouseMagicUserData);
                    CGEventPost(kCGHIDEventTap, dn);
                    CFRelease(dn);
                }
                if (CGEventRef up = CGEventCreateMouseEvent(nullptr, upType, loc, btn)) {
                    CGEventSetIntegerValueField(up, kCGEventSourceUserData, kReplayMouseMagicUserData);
                    CGEventPost(kCGHIDEventTap, up);
                    CFRelease(up);
                }
            },
            this
        };
    }

    static CGEventRef tapCallback(CGEventTapProxy /*proxy*/, CGEventType type, CGEventRef event, void* refcon) {
        auto* self = static_cast<Impl*>(refcon);
        if (!self) return event;
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            if (self->eventTap) CGEventTapEnable(self->eventTap, true);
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
                    isDown = isCanonicalVkPhysicallyDownMac(HotkeyStateMachine::canonicalVk(vk));
                }
                if (self->state.handleKey({ vk, isDown }, self->makeOps())) {
                    return nullptr;
                }
            }
            return event;
        }

        CGPoint loc = CGEventGetLocation(event);
        MouseEvent mev{};
        mev.point = { static_cast<int>(std::lround(loc.x)), static_cast<int>(std::lround(loc.y)) };
        bool handled = true;
        switch (type) {
            case kCGEventMouseMoved:
            case kCGEventLeftMouseDragged:
            case kCGEventRightMouseDragged:
            case kCGEventOtherMouseDragged:
                mev.kind = MouseEventKind::Move;
                break;
            case kCGEventLeftMouseDown:
                mev.kind = MouseEventKind::ButtonDown; mev.button = MouseButton::Left; break;
            case kCGEventLeftMouseUp:
                mev.kind = MouseEventKind::ButtonUp;   mev.button = MouseButton::Left; break;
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
            case kCGEventScrollWheel:
                mev.kind = MouseEventKind::Wheel;
                mev.wheelDelta = static_cast<int>(CGEventGetIntegerValueField(event, kCGScrollWheelEventDeltaAxis1)) * 120;
                break;
            default:
                handled = false;
                break;
        }
        if (handled && self->state.handleMouse(mev, self->makeOps())) {
            return nullptr;
        }
        return event;
    }
};

HotkeyMonitor::HotkeyMonitor() : impl_(std::make_unique<Impl>()) {}
HotkeyMonitor::~HotkeyMonitor() { stop(); }

bool HotkeyMonitor::start(EventCallback onEvent, const AppConfig& cfg) {
    stop();
    impl_->onEvent = std::move(onEvent);
    impl_->testHooks = nullptr;
    HookConfig initialCfg = HotkeyStateMachine::buildHookConfig(cfg);
    impl_->state.reset(initialCfg, true);

    std::atomic<bool> ready{ false };
    std::atomic<bool> ok{ false };
    impl_->tapThread = std::thread([this, &ready, &ok]() {
        @autoreleasepool {
            CGEventMask mask =
                CGEventMaskBit(kCGEventKeyDown) |
                CGEventMaskBit(kCGEventKeyUp) |
                CGEventMaskBit(kCGEventFlagsChanged) |
                CGEventMaskBit(kCGEventMouseMoved) |
                CGEventMaskBit(kCGEventLeftMouseDown) |
                CGEventMaskBit(kCGEventLeftMouseUp) |
                CGEventMaskBit(kCGEventRightMouseDown) |
                CGEventMaskBit(kCGEventRightMouseUp) |
                CGEventMaskBit(kCGEventOtherMouseDown) |
                CGEventMaskBit(kCGEventOtherMouseUp) |
                CGEventMaskBit(kCGEventLeftMouseDragged) |
                CGEventMaskBit(kCGEventRightMouseDragged) |
                CGEventMaskBit(kCGEventOtherMouseDragged) |
                CGEventMaskBit(kCGEventScrollWheel);

            CFMachPortRef tap = CGEventTapCreate(
                kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                mask, Impl::tapCallback, impl_.get());
            if (!tap) {
                logErr("Failed to create macOS CGEventTap (grant Accessibility / Input Monitoring permission)");
                ok.store(false, std::memory_order_release);
                ready.store(true, std::memory_order_release);
                return;
            }

            CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
            CFRunLoopRef rl = CFRunLoopGetCurrent();
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->eventTap = tap;
                impl_->runLoop = rl;
            }
            CFRunLoopAddSource(rl, src, kCFRunLoopCommonModes);
            CGEventTapEnable(tap, true);

            impl_->running.store(true, std::memory_order_release);
            ok.store(true, std::memory_order_release);
            ready.store(true, std::memory_order_release);

            CFRunLoopRun();

            impl_->cancelHoldTimerOnTapThread();
            CGEventTapEnable(tap, false);
            CFRunLoopRemoveSource(rl, src, kCFRunLoopCommonModes);
            CFRelease(src);
            CFRelease(tap);
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->eventTap = nullptr;
                impl_->runLoop = nullptr;
            }
            impl_->running.store(false, std::memory_order_release);
        }
    });

    while (!ready.load(std::memory_order_acquire)) platform::sleepMs(5);
    if (!ok.load(std::memory_order_acquire)) {
        stop();
        return false;
    }
    return true;
}

void HotkeyMonitor::stop() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->runLoop) CFRunLoopStop(impl_->runLoop);
    }
    if (impl_->tapThread.joinable()) impl_->tapThread.join();
    impl_->onEvent = nullptr;
}

void HotkeyMonitor::updateConfig(const AppConfig& cfg) {
    HookConfig next = HotkeyStateMachine::buildHookConfig(cfg);
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->runLoop) {
        CFRunLoopPerformBlock(impl_->runLoop, kCFRunLoopCommonModes, ^{
            auto ops = impl_->makeOps();
            impl_->state.cancelActiveRegionDrag(ops);
            impl_->state.cancelPendingHold(ops);
            impl_->state.reset(next, false);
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
        });
        CFRunLoopWakeUp(impl_->runLoop);
    }
}

void HotkeyMonitor::resetAndReinstall() {
    resetKeyState();
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->eventTap) CGEventTapEnable(impl_->eventTap, true);
}

void HotkeyMonitor::updatePopupState(bool visible, const RectI& cardRect, const RectI& anchorWordRect,
                                     bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave) {
    uint64_t nextGen = impl_->popupGenCounter;
    if (visible && (!impl_->popupSnap.visible || isNewShow)) nextGen = ++impl_->popupGenCounter;

    uint32_t seq = impl_->popupSeq.load(std::memory_order_relaxed);
    impl_->popupSeq.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    impl_->popupSnap = { visible, nextGen, cardRect, anchorWordRect,
                         visible && pinned,
                         visible && requireEnterBeforeAutoLeave };
    std::atomic_thread_fence(std::memory_order_release);
    impl_->popupSeq.store(seq + 2, std::memory_order_release);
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

void HotkeyMonitor::resetKeyStateForTest() {
    auto ops = impl_->makeOps();
    impl_->state.cancelActiveRegionDrag(ops);
    impl_->state.cancelPendingHold(ops);
    impl_->state.resetKeys();
}

} // namespace hoverdict
