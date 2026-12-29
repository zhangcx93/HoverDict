#include "platform/display.h"
#include "platform/win/win32_window_utils.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>

namespace hoverdict {
namespace platform {

namespace win32 {

namespace {

using WaitForCompositorClockFn = DWORD(WINAPI*)(UINT, const HANDLE*, DWORD);
using BoostCompositorClockFn = HRESULT(WINAPI*)(BOOL);

struct DCompClockApi {
    WaitForCompositorClockFn waitForClock = nullptr;
    BoostCompositorClockFn boostClock = nullptr;
};

const DCompClockApi& getDCompClockApi() {
    static const DCompClockApi api = []() {
        DCompClockApi out{};
        if (HMODULE mod = LoadLibraryW(L"dcomp.dll")) {
            out.waitForClock = reinterpret_cast<WaitForCompositorClockFn>(
                GetProcAddress(mod, "DCompositionWaitForCompositorClock"));
            out.boostClock = reinterpret_cast<BoostCompositorClockFn>(
                GetProcAddress(mod, "DCompositionBoostCompositorClock"));
        }
        return out;
    }();
    return api;
}

} // namespace

float computeWheelScrollStepDip(int wheelDelta,
                                float lineHeightDip,
                                float pageHeightDip,
                                UINT systemScrollLines) {
    if (wheelDelta == 0 || systemScrollLines == 0) return 0.0f;
    const float lineH = std::max(1.0f, lineHeightDip);
    const float perDetentDip = (systemScrollLines == WHEEL_PAGESCROLL)
        ? std::max(lineH, pageHeightDip - lineH)
        : (static_cast<float>(std::min<UINT>(systemScrollLines, 100u)) * lineH);
    return (static_cast<float>(wheelDelta) / static_cast<float>(WHEEL_DELTA)) * perDetentDip;
}

float querySystemWheelScrollDip(int wheelDelta, float lineHeightDip, float pageHeightDip) {
    if (wheelDelta == 0) return 0.0f;
    UINT lines = 3;
    if (!SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0)) {
        lines = 3;
    }
    return computeWheelScrollStepDip(wheelDelta, lineHeightDip, pageHeightDip, lines);
}

float querySystemHWheelScrollDip(int wheelDelta, float charWidthDip) {
    if (wheelDelta == 0) return 0.0f;
    UINT chars = 3;
    if (!SystemParametersInfoW(SPI_GETWHEELSCROLLCHARS, 0, &chars, 0)) {
        chars = 3;
    }
    if (chars == 0) return 0.0f;
    const float cw = std::max(1.0f, charWidthDip);
    return (static_cast<float>(wheelDelta) / static_cast<float>(WHEEL_DELTA)) *
           (static_cast<float>(std::min<UINT>(chars, 100u)) * cw);
}

namespace {
std::atomic<uint32_t> gMonitorHzCacheEpoch{ 1 };

uint32_t queryMonitorRefreshHzUncached(HMONITOR hMon) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmDisplayFrequency > 1) {
            return std::clamp<uint32_t>(dm.dmDisplayFrequency, 30u, 500u);
        }
    }
    return 60u;
}

uint32_t queryMonitorRefreshHzCached(HMONITOR hMon) {
    if (!hMon) return 60u;
    struct MonitorHzSlot {
        HMONITOR mon = nullptr;
        uint32_t epoch = 0;
        uint32_t hz = 60u;
    };
    thread_local MonitorHzSlot sSlot{};
    const uint32_t epoch = gMonitorHzCacheEpoch.load(std::memory_order_acquire);
    if (sSlot.mon == hMon && sSlot.epoch == epoch) {
        return sSlot.hz;
    }
    const uint32_t hz = queryMonitorRefreshHzUncached(hMon);
    sSlot = { hMon, epoch, hz };
    return hz;
}
} // namespace

uint32_t queryMonitorRefreshHzAtPoint(POINT ptScreen) {
    HMONITOR hMon = MonitorFromPoint(ptScreen, MONITOR_DEFAULTTONEAREST);
    return queryMonitorRefreshHzCached(hMon);
}

struct VsyncFramePacer::State {
    HWND targetHwnd = nullptr;
    UINT tickMsg = 0;
    HANDLE wakeEvent = nullptr;
    HANDLE interruptEvent = nullptr;
    HANDLE ackEvent = nullptr;
    std::atomic<bool> stop{ false };
    std::atomic<bool> active{ false };
    std::atomic<bool> singleFrame{ false };
    std::atomic<bool> tickQueued{ false };
    std::atomic<uint32_t> fallbackWaitMs{ 16 };
    std::atomic<HMONITOR> lastMonitor{ nullptr };
    std::atomic<uint32_t> lastMonitorEpoch{ 0 };
    std::thread worker;
};

bool VsyncFramePacer::start(HWND targetHwnd, UINT tickMessage) {
    shutdown();
    if (!targetHwnd || tickMessage == 0) return false;

    auto* st = new State();
    st->targetHwnd = targetHwnd;
    st->tickMsg = tickMessage;
    st->wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    st->interruptEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    st->ackEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!st->wakeEvent || !st->interruptEvent || !st->ackEvent) {
        if (st->wakeEvent) CloseHandle(st->wakeEvent);
        if (st->interruptEvent) CloseHandle(st->interruptEvent);
        if (st->ackEvent) CloseHandle(st->ackEvent);
        delete st;
        return false;
    }

    state_ = st;
    updateTargetMonitor(targetHwnd);
    st->worker = std::thread([st]() {
        const auto& dcomp = getDCompClockApi();
        bool boosted = false;

        auto setBoost = [&](bool want) {
            if (boosted == want) return;
            if (dcomp.boostClock) dcomp.boostClock(want ? TRUE : FALSE);
            boosted = want;
        };

        while (!st->stop.load(std::memory_order_acquire)) {
            const bool isAct = st->active.load(std::memory_order_acquire);
            const bool wantOne = st->singleFrame.load(std::memory_order_acquire);
            if (!isAct && !wantOne) {
                setBoost(false);
                WaitForSingleObject(st->wakeEvent, INFINITE);
                continue;
            }

            setBoost(isAct);

            // Never spin on VBlank while the previous frame is still rendering on the UI thread;
            // sleep cleanly until acknowledgeTick() signals ackEvent (or state/shutdown interrupts).
            if (st->tickQueued.load(std::memory_order_acquire)) {
                HANDLE waitHandles[2] = { st->interruptEvent, st->ackEvent };
                WaitForMultipleObjects(2, waitHandles, FALSE, 250);
                continue;
            }

            const DWORD fbMs = std::clamp<DWORD>(st->fallbackWaitMs.load(std::memory_order_relaxed), 2u, 33u);

            if (dcomp.waitForClock) {
                // With count=1: WAIT_OBJECT_0 => interruptEvent signaled; WAIT_OBJECT_0 + 1 => compositor VBlank tick.
                const DWORD clockTimeoutMs = std::clamp<DWORD>(fbMs + 6u, 8u, 25u);
                const DWORD rc = dcomp.waitForClock(1, &st->interruptEvent, clockTimeoutMs);
                if (rc == WAIT_OBJECT_0) {
                    continue;
                }
                if (rc != WAIT_OBJECT_0 + 1 && rc != WAIT_TIMEOUT) {
                    if (WaitForSingleObject(st->interruptEvent, fbMs) == WAIT_OBJECT_0) continue;
                }
            } else {
                if (FAILED(DwmFlush())) {
                    if (WaitForSingleObject(st->interruptEvent, fbMs) == WAIT_OBJECT_0) continue;
                }
            }

            if (st->stop.load(std::memory_order_acquire)) break;
            if (!st->active.load(std::memory_order_acquire) &&
                !st->singleFrame.load(std::memory_order_acquire)) {
                continue;
            }

            // Only consume singleFrame once tickQueued transitions false -> true so a single-frame
            // request arriving while a previous tick is still unacknowledged is never dropped.
            if (!st->tickQueued.exchange(true, std::memory_order_acq_rel)) {
                const bool consumedOne = st->singleFrame.exchange(false, std::memory_order_acq_rel);
                if (!st->active.load(std::memory_order_acquire) && !consumedOne) {
                    st->tickQueued.store(false, std::memory_order_release);
                    continue;
                }
                if (!PostMessageW(st->targetHwnd, st->tickMsg, 0, 0)) {
                    st->tickQueued.store(false, std::memory_order_release);
                }
            }
        }

        setBoost(false);
    });
    return true;
}

void VsyncFramePacer::shutdown() {
    if (!state_) return;
    State* st = state_;
    state_ = nullptr;

    st->stop.store(true, std::memory_order_release);
    st->active.store(false, std::memory_order_release);
    st->singleFrame.store(false, std::memory_order_release);
    if (st->interruptEvent) SetEvent(st->interruptEvent);
    if (st->ackEvent) SetEvent(st->ackEvent);
    if (st->wakeEvent) SetEvent(st->wakeEvent);
    if (st->worker.joinable()) st->worker.join();
    if (st->wakeEvent) CloseHandle(st->wakeEvent);
    if (st->interruptEvent) CloseHandle(st->interruptEvent);
    if (st->ackEvent) CloseHandle(st->ackEvent);
    delete st;
}

void VsyncFramePacer::setActive(bool active) {
    if (!state_) return;
    const bool prev = state_->active.exchange(active, std::memory_order_acq_rel);
    if (active) {
        if (!prev) SetEvent(state_->wakeEvent);
    } else {
        state_->tickQueued.store(false, std::memory_order_release);
        SetEvent(state_->ackEvent);
        if (prev && !state_->singleFrame.load(std::memory_order_acquire)) {
            SetEvent(state_->interruptEvent);
        }
    }
}

bool VsyncFramePacer::isActive() const {
    return state_ && state_->active.load(std::memory_order_acquire);
}

void VsyncFramePacer::requestSingleFrame() {
    if (!state_) return;
    const bool wasSet = state_->singleFrame.exchange(true, std::memory_order_acq_rel);
    if (!wasSet && !state_->active.load(std::memory_order_acquire)) {
        SetEvent(state_->wakeEvent);
    }
}

void VsyncFramePacer::acknowledgeTick() {
    if (!state_) return;
    state_->tickQueued.store(false, std::memory_order_release);
    SetEvent(state_->ackEvent);
}

void VsyncFramePacer::applyTargetMonitor(HMONITOR hMon) {
    const uint32_t epoch = gMonitorHzCacheEpoch.load(std::memory_order_acquire);
    if (state_ && hMon &&
        state_->lastMonitor.load(std::memory_order_relaxed) == hMon &&
        state_->lastMonitorEpoch.load(std::memory_order_relaxed) == epoch) {
        return;
    }
    const uint32_t hz = queryMonitorRefreshHzCached(hMon);
    cachedHz_ = static_cast<int>(hz);
    if (state_) {
        const uint32_t ms = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::lround(1000.0 / static_cast<double>(hz))), 2u, 33u);
        state_->fallbackWaitMs.store(ms, std::memory_order_relaxed);
        state_->lastMonitor.store(hMon, std::memory_order_relaxed);
        state_->lastMonitorEpoch.store(epoch, std::memory_order_relaxed);
    }
}

void VsyncFramePacer::updateTargetMonitor(HWND hwnd) {
    HMONITOR hMon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                         : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    applyTargetMonitor(hMon);
}

void VsyncFramePacer::updateTargetMonitorAt(POINT ptScreen) {
    applyTargetMonitor(MonitorFromPoint(ptScreen, MONITOR_DEFAULTTONEAREST));
}

} // namespace win32

uint32_t getDpiAtPoint(PointI pt) {
    HMONITOR hMon = MonitorFromPoint({ pt.x, pt.y }, MONITOR_DEFAULTTONEAREST);
    return win32::queryMonitorDpi(hMon);
}

void refreshDisplayCache() {
    win32::gMonitorHzCacheEpoch.fetch_add(1, std::memory_order_acq_rel);
}

CursorDisplayInfo getDisplayInfoAtPoint(PointI pt) {
    CursorDisplayInfo info{};
    info.cursor = pt;
    HMONITOR hMon = MonitorFromPoint({ pt.x, pt.y }, MONITOR_DEFAULTTONEAREST);
    info.dpi = win32::queryMonitorDpi(hMon);
    info.backingScale = 1.0f;

    MONITORINFO mi{ sizeof(mi) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        info.monitorRect = { mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
        info.workRect = { mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
    }
    return info;
}

CursorDisplayInfo getCursorDisplayInfo() {
    POINT pt{};
    GetCursorPos(&pt);
    return getDisplayInfoAtPoint({ pt.x, pt.y });
}

WordHighlightAnchor captureWordHighlightAnchor(const CapturedImage& capInfo, const RectI& wordRect) {
    WordHighlightAnchor a;
    a.isFullscreenApp = capInfo.isFullscreenApp;
    a.initialForegroundHandle = capInfo.foregroundHwnd;
    if (a.initialForegroundHandle == 0) {
        a.initialForegroundHandle = reinterpret_cast<uintptr_t>(GetForegroundWindow());
    }
    a.preferDxgiWatch = (capInfo.capturedHdr || (capInfo.isFullscreenApp && capInfo.capturedViaDxgi));
    a.enableContentWatch = true;

    HWND root = reinterpret_cast<HWND>(capInfo.targetRootHwnd);
    if (!wordRect.empty()) {
        if (HWND atWord = win32::findTargetRootWindowAtPoint({ (wordRect.left + wordRect.right) / 2,
                                                               (wordRect.top + wordRect.bottom) / 2 })) {
            root = atWord;
        }
    }
    if (root && IsWindow(root)) {
        a.targetRootHandle = reinterpret_cast<uintptr_t>(root);
        wchar_t cls[96]{};
        GetClassNameW(root, cls, static_cast<int>(std::size(cls)));
        if (win32::isKnownGameEngineWindowClass(cls)) {
            a.disablePixelWatch = true;
        }
        RECT rc{};
        if (win32::queryExtendedWindowRect(root, rc)) {
            a.initialWindowRect = { rc.left, rc.top, rc.right, rc.bottom };
            a.hasInitialWindowRect = true;
        }
    }
    if (a.isFullscreenApp) {
        a.disablePixelWatch = true;
    }
    return a;
}

} // namespace platform
} // namespace hoverdict
