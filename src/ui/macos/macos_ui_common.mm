#import "ui/macos/macos_ui_common.h"

#import <QuartzCore/QuartzCore.h>

#include <atomic>
#include <cmath>
#include <memory>
#include <utility>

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

namespace {

struct MacFramePacerState;

} // namespace

@interface HoverDictDisplayLinkProxy : NSObject
- (instancetype)initWithState:(std::weak_ptr<MacFramePacerState>)state;
- (void)onTick:(id)sender;
@end

namespace {

struct MacFramePacerState {
    std::atomic<bool> running{ false };
    __weak NSWindow* weakWindow = nil;
    __weak NSScreen* lastScreen = nil;
    bool boundToWindow = false;
    double activeTimerHz = 0.0;
    id displayLink = nil;
    NSTimer* fallbackTimer = nil;
    id screenObserver = nil;
    HoverDictDisplayLinkProxy* proxy = nil;
    std::function<void()> callback;
};

NSScreen* resolveTargetScreen(NSWindow* window) {
    if (window && window.screen) return window.screen;
    if (NSScreen* mainScr = [NSScreen mainScreen]) return mainScr;
    NSArray<NSScreen*>* screens = [NSScreen screens];
    return screens.count > 0 ? screens.firstObject : nil;
}

double queryScreenRefreshHz(NSScreen* screen) {
    NSScreen* scr = screen ? screen : resolveTargetScreen(nullptr);
    double hz = 0.0;
    if (scr) {
        NSNumber* num = scr.deviceDescription[@"NSScreenNumber"];
        const CGDirectDisplayID dispId = num
            ? static_cast<CGDirectDisplayID>(num.unsignedIntValue)
            : CGMainDisplayID();
        if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(dispId)) {
            hz = CGDisplayModeGetRefreshRate(mode);
            CGDisplayModeRelease(mode);
        }
        const double maxFps = static_cast<double>(scr.maximumFramesPerSecond);
        if (hz < 1.0 || maxFps > hz) {
            hz = maxFps;
        }
    }
    if (hz < 1.0) hz = 60.0;
    return std::clamp(hz, 30.0, 500.0);
}

void tearDownPacerScheduling(MacFramePacerState& st) {
    if (st.displayLink) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
        if (@available(macOS 14.0, *)) {
            [(CADisplayLink*)st.displayLink invalidate];
        }
#endif
        st.displayLink = nil;
    }
    if (st.fallbackTimer) {
        [st.fallbackTimer invalidate];
        st.fallbackTimer = nil;
    }
    if (st.screenObserver) {
        [[NSNotificationCenter defaultCenter] removeObserver:st.screenObserver];
        st.screenObserver = nil;
    }
    st.boundToWindow = false;
    st.activeTimerHz = 0.0;
}

void refreshTargetScreenRate(const std::shared_ptr<MacFramePacerState>& st) {
    if (!st || !st->running.load(std::memory_order_acquire)) return;
    NSWindow* win = st->weakWindow;
    NSScreen* scr = resolveTargetScreen(win);
    st->lastScreen = scr;
    const double hz = queryScreenRefreshHz(scr);

#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if (@available(macOS 14.0, *)) {
        if (st->displayLink) {
            CADisplayLink* dl = (CADisplayLink*)st->displayLink;
            const float maxHz = static_cast<float>(hz);
            const float minHz = std::min(60.0f, maxHz);
            dl.preferredFrameRateRange = CAFrameRateRangeMake(minHz, maxHz, maxHz);
            return;
        }
    }
#endif

    if (st->proxy && (!st->fallbackTimer || std::fabs(hz - st->activeTimerHz) > 0.5)) {
        if (st->fallbackTimer) {
            [st->fallbackTimer invalidate];
            st->fallbackTimer = nil;
        }
        st->activeTimerHz = hz;
        NSTimer* t = [NSTimer timerWithTimeInterval:(1.0 / hz)
                                             target:st->proxy
                                           selector:@selector(onTick:)
                                           userInfo:nil
                                            repeats:YES];
        [[NSRunLoop mainRunLoop] addTimer:t forMode:NSRunLoopCommonModes];
        st->fallbackTimer = t;
    }
}

void installScreenObserver(const std::shared_ptr<MacFramePacerState>& st, NSWindow* win) {
    if (st->screenObserver) {
        [[NSNotificationCenter defaultCenter] removeObserver:st->screenObserver];
        st->screenObserver = nil;
    }
    if (!win) return;
    std::weak_ptr<MacFramePacerState> weakSt = st;
    st->screenObserver = [[NSNotificationCenter defaultCenter]
        addObserverForName:NSWindowDidChangeScreenNotification
                    object:win
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification*) {
                    auto locked = weakSt.lock();
                    if (!locked || !locked->running.load(std::memory_order_acquire)) return;
                    refreshTargetScreenRate(locked);
                }];
}

void schedulePacerLinkOrTimer(const std::shared_ptr<MacFramePacerState>& st) {
    if (!st || !st->proxy) return;
    NSWindow* win = st->weakWindow;
    NSScreen* scr = resolveTargetScreen(win);

#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if (@available(macOS 14.0, *)) {
        CADisplayLink* dl = nil;
        if (win) {
            dl = [win displayLinkWithTarget:st->proxy selector:@selector(onTick:)];
            st->boundToWindow = (dl != nil);
        } else if (scr) {
            dl = [scr displayLinkWithTarget:st->proxy selector:@selector(onTick:)];
            st->boundToWindow = false;
        }
        if (dl) {
            st->lastScreen = scr;
            const float maxHz = static_cast<float>(queryScreenRefreshHz(scr));
            const float minHz = std::min(60.0f, maxHz);
            dl.preferredFrameRateRange = CAFrameRateRangeMake(minHz, maxHz, maxHz);
            [dl addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
            st->displayLink = dl;
            installScreenObserver(st, win);
            return;
        }
    }
#endif

    installScreenObserver(st, win);
    refreshTargetScreenRate(st);
}

} // namespace

@implementation HoverDictDisplayLinkProxy {
    std::weak_ptr<MacFramePacerState> _weakState;
}

- (instancetype)initWithState:(std::weak_ptr<MacFramePacerState>)state {
    self = [super init];
    if (self) {
        _weakState = std::move(state);
    }
    return self;
}

- (void)onTick:(id)sender {
    (void)sender;
    auto st = _weakState.lock();
    if (!st || !st->running.load(std::memory_order_acquire)) return;
    auto cb = st->callback;
    if (cb) cb();
}

@end

namespace hoverdict {
namespace macui {

struct MacDisplayFramePacer::Impl {
    std::shared_ptr<MacFramePacerState> state;
};

MacDisplayFramePacer::MacDisplayFramePacer() : impl_(new Impl()) {}

MacDisplayFramePacer::~MacDisplayFramePacer() {
    stop();
    delete impl_;
    impl_ = nullptr;
}

void MacDisplayFramePacer::start(NSWindow* window, std::function<void()> onFrame) {
    if (!impl_ || !onFrame) return;
    if (isRunning()) {
        impl_->state->callback = std::move(onFrame);
        updateWindow(window);
        return;
    }
    stop();

    auto st = std::make_shared<MacFramePacerState>();
    st->weakWindow = window;
    st->callback = std::move(onFrame);
    st->running.store(true, std::memory_order_release);
    st->proxy = [[HoverDictDisplayLinkProxy alloc] initWithState:st];
    impl_->state = st;

    schedulePacerLinkOrTimer(st);
}

void MacDisplayFramePacer::updateWindow(NSWindow* window) {
    if (!impl_ || !impl_->state) return;
    auto st = impl_->state;
    NSWindow* prev = st->weakWindow;
    if (prev == window) {
        if (st->running.load(std::memory_order_acquire) &&
            resolveTargetScreen(window) != st->lastScreen) {
            refreshTargetScreenRate(st);
        }
        return;
    }

    st->weakWindow = window;
    if (!st->running.load(std::memory_order_acquire)) return;

#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if (@available(macOS 14.0, *)) {
        if (window && (st->displayLink == nil || !st->boundToWindow || prev != window)) {
            tearDownPacerScheduling(*st);
            schedulePacerLinkOrTimer(st);
            return;
        }
    }
#endif

    installScreenObserver(st, window);
    refreshTargetScreenRate(st);
}

void MacDisplayFramePacer::stop() {
    if (!impl_ || !impl_->state) return;
    auto st = std::move(impl_->state);
    st->running.store(false, std::memory_order_release);
    tearDownPacerScheduling(*st);
    st->proxy = nil;
    st->weakWindow = nil;
    st->lastScreen = nil;
    st->callback = nullptr;
}

bool MacDisplayFramePacer::isRunning() const {
    return impl_ && impl_->state && impl_->state->running.load(std::memory_order_acquire);
}

} // namespace macui
} // namespace hoverdict
