#include "ui/win/word_highlight_watcher.h"
#include "platform/win/win32_window_utils.h"
#include "ui/win/d2d_surface.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace hoverdict {

namespace {

bool capturePatchGdi(ui::DibBuffer& dib, const RectI& r, bool& outAllBlack) {
    outAllBlack = false;
    int w = r.width(), h = r.height();
    if (!dib.ensure(w, h)) return false;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;
    BOOL ok = BitBlt(dib.dc(), 0, 0, w, h, screenDc, r.left, r.top, SRCCOPY | CAPTUREBLT);
    if (!ok) ok = BitBlt(dib.dc(), 0, 0, w, h, screenDc, r.left, r.top, SRCCOPY);
    ReleaseDC(nullptr, screenDc);
    if (!ok) return false;

    const auto* px = static_cast<const uint8_t*>(dib.bits());
    const size_t totalBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
    bool allBlack = true;
    for (size_t i = 0; i + 3 < totalBytes; i += 4) {
        if ((px[i] | px[i + 1] | px[i + 2]) != 0) { allBlack = false; break; }
    }
    outAllBlack = allBlack;
    return true;
}

} // namespace

bool checkStructuralAnchorIntact(const WordHighlightAnchor& anchor, const RectI& wordRect) {
    if (!anchor.enableContentWatch) return true;
    if (anchor.isFullscreenApp) {
        HWND fg = GetForegroundWindow();
        HWND initFg = reinterpret_cast<HWND>(anchor.initialForegroundHandle);
        if (initFg && fg && fg != initFg && !platform::win32::isHoverDictOverlayWindow(fg)) {
            return false;
        }
    }
    HWND root = reinterpret_cast<HWND>(anchor.targetRootHandle);
    if (!root) return true;
    if (!IsWindow(root) || !IsWindowVisible(root) || IsIconic(root) || platform::win32::isWindowCloaked(root)) return false;

    RECT curRc{};
    if (!platform::win32::queryExtendedWindowRect(root, curRc)) return false;
    if (anchor.hasInitialWindowRect &&
        (std::abs(curRc.left - anchor.initialWindowRect.left) >= 2 ||
         std::abs(curRc.top  - anchor.initialWindowRect.top)  >= 2)) {
        return false;
    }
    if (wordRect.right <= curRc.left || wordRect.left >= curRc.right ||
        wordRect.bottom <= curRc.top || wordRect.top >= curRc.bottom) {
        return false;
    }

    POINT center{ (wordRect.left + wordRect.right) / 2, (wordRect.top + wordRect.bottom) / 2 };
    for (HWND walk = GetTopWindow(nullptr); walk && walk != root; walk = GetWindow(walk, GW_HWNDNEXT)) {
        if (!IsWindowVisible(walk) || IsIconic(walk)) continue;
        // Cheap user-mode tagWND bounds, click-through, and own-overlay prefilters skip
        // cross-process DwmGetWindowAttribute(DWMWA_CLOAKED) IPC for HoverDict overlays & HUDs.
        RECT roughWr{};
        if (!GetWindowRect(walk, &roughWr) || !PtInRect(&roughWr, center)) continue;
        const LONG_PTR ex = GetWindowLongPtrW(walk, GWL_EXSTYLE);
        if ((ex & (WS_EX_TRANSPARENT | WS_EX_LAYERED)) == (WS_EX_TRANSPARENT | WS_EX_LAYERED)) continue;
        if (platform::win32::isHoverDictOverlayWindow(walk)) continue;
        if (ex & WS_EX_LAYERED) {
            BYTE bAlpha = 255;
            DWORD dwFlags = 0;
            if (GetLayeredWindowAttributes(walk, nullptr, &bAlpha, &dwFlags) && (dwFlags & LWA_ALPHA) && bAlpha < 20) {
                continue;
            }
        }
        if (platform::win32::isWindowCloaked(walk)) continue;
        RECT wr{};
        if (platform::win32::queryExtendedWindowRect(walk, wr) && PtInRect(&wr, center)) return false;
    }
    return true;
}

namespace {

bool captureWindowPatchPrintWindowImpl(HWND targetRootHwnd, const RectI& sampleRect,
                                       CapturedImage& outPatch, ui::DibBuffer& dib,
                                       bool allowOversizeDib) {
    if (!targetRootHwnd || !IsWindow(targetRootHwnd) || sampleRect.empty()) return false;
    RECT wr{};
    if (!GetWindowRect(targetRootHwnd, &wr)) return false;
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    if (ww <= 0 || wh <= 0 || ww > 8192 || wh > 8192) return false;

    int cl = std::max<int>(wr.left, sampleRect.left), ct = std::max<int>(wr.top, sampleRect.top);
    int cr = std::min<int>(wr.right, sampleRect.right), cb = std::min<int>(wr.bottom, sampleRect.bottom);
    if (cr <= cl || cb <= ct) return false;

    if (!dib.ensure(ww, wh, allowOversizeDib)) return false;

    const size_t srcStride = dib.strideBytes();
    int cw = cr - cl, ch = cb - ct, ox = cl - wr.left, oy = ct - wr.top;
    auto extractPatch = [&]() -> bool {
        outPatch.width = cw; outPatch.height = ch; outPatch.screenX = cl; outPatch.screenY = ct;
        outPatch.bgra.resize(static_cast<size_t>(cw) * ch * 4);
        const auto* src = static_cast<const uint8_t*>(dib.bits());
        bool allBlack = true;
        for (int y = 0; y < ch; ++y) {
            const uint8_t* sRow = src + static_cast<size_t>(oy + y) * srcStride + static_cast<size_t>(ox) * 4;
            uint8_t* dRow = outPatch.bgra.data() + static_cast<size_t>(y) * cw * 4;
            std::memcpy(dRow, sRow, static_cast<size_t>(cw) * 4);
            for (int x = 0; x < cw; ++x) {
                if ((dRow[x * 4 + 0] | dRow[x * 4 + 1] | dRow[x * 4 + 2]) != 0) allBlack = false;
                dRow[x * 4 + 3] = 255;
            }
        }
        return !allBlack;
    };

    BOOL prOk = PrintWindow(targetRootHwnd, dib.dc(), PW_RENDERFULLCONTENT);
    if (prOk && extractPatch()) return true;

    std::memset(dib.bits(), 0, srcStride * static_cast<size_t>(wh));
    prOk = PrintWindow(targetRootHwnd, dib.dc(), 0);
    if (!prOk) return false;
    extractPatch();
    return true;
}

} // namespace

bool captureWindowPatchPrintWindow(HWND targetRootHwnd, const RectI& sampleRect, CapturedImage& outPatch) {
    ui::DibBuffer dib;
    return captureWindowPatchPrintWindowImpl(targetRootHwnd, sampleRect, outPatch, dib, false);
}

void WordContentWatcher::startThread(HWND notifyHwnd, ScreenCapture* capture,
                                     UINT msgContentLost, UINT msgSampleLocal) {
    shutdown();
    std::lock_guard<std::mutex> lk(mu_);
    notifyHwnd_ = notifyHwnd;
    capture_ = capture;
    msgContentLost_ = msgContentLost;
    msgSampleLocal_ = msgSampleLocal;
    shutdown_.store(false, std::memory_order_release);
    started_ = true;
    workerActive_ = false;
    activityGen_ = 0;
}

void WordContentWatcher::shutdown() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lk(mu_);
        started_ = false;
        job_.active = false;
        shutdown_.store(true, std::memory_order_release);
        workerActive_ = false;
        toJoin = std::move(thread_);
    }
    cv_.notify_all();
    if (toJoin.joinable()) toJoin.join();
}

void WordContentWatcher::startSession(uint64_t sessionId, const WordContentSignature& sig,
                                      const WordHighlightAnchor& anchor) {
    std::thread retired;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_ || shutdown_.load(std::memory_order_acquire)) return;
        job_ = { true, sessionId, sig, reinterpret_cast<HWND>(anchor.targetRootHandle),
                 anchor.isFullscreenApp, anchor.preferDxgiWatch };
        activeUntil_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(kActiveWindowMs);
        ++activityGen_;
        if (!workerActive_) {
            retired = std::move(thread_);
            thread_ = std::thread([this]() { workerLoop(); });
            workerActive_ = true;
        }
    }
    cv_.notify_one();
    if (retired.joinable()) retired.join();
}

void WordContentWatcher::notifyActivity() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_ || shutdown_.load(std::memory_order_acquire) || !job_.active) return;
        activeUntil_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(kActiveWindowMs);
        ++activityGen_;
    }
    cv_.notify_one();
}

void WordContentWatcher::stopSession() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        job_.active = false;
    }
    cv_.notify_one();
}

void WordContentWatcher::workerLoop() {
    ui::DibBuffer scratch;
    ui::DibBuffer printScratch;
    uint64_t lastSessionId = 0;
    int consecutiveMisses = 0;
    bool useDxgi = false;
    std::chrono::steady_clock::time_point lastSampleAt{};

    while (true) {
        WatchJob job;
        {
            std::unique_lock<std::mutex> lk(mu_);
            while (true) {
                if (shutdown_.load(std::memory_order_acquire)) {
                    workerActive_ = false;
                    lk.unlock();
                    scratch.release();
                    printScratch.release();
                    return;
                }
                if (!job_.active) {
                    scratch.release();
                    printScratch.release();
                    if (!cv_.wait_for(lk, std::chrono::milliseconds(3000), [this]() {
                            return shutdown_.load(std::memory_order_acquire) || job_.active;
                        })) {
                        if (!shutdown_.load(std::memory_order_acquire) && !job_.active) {
                            workerActive_ = false;
                            lk.unlock();
                            return;
                        }
                    }
                    continue;
                }

                const auto now = std::chrono::steady_clock::now();
                if (job_.sessionId != lastSessionId) {
                    lastSessionId = job_.sessionId;
                    consecutiveMisses = 0;
                    useDxgi = job_.preferDxgi;
                    lastSampleAt = now;
                }

                // Once stationary & verified intact across the 1,200ms active window, release
                // scratch DIBs and park cleanly at 0.0 Hz until input/window activity wakes us.
                if (now >= activeUntil_ && consecutiveMisses == 0) {
                    scratch.release();
                    printScratch.release();
                    const uint64_t parkedId = job_.sessionId;
                    const uint64_t parkedAct = activityGen_;
                    cv_.wait(lk, [this, parkedId, parkedAct]() {
                        return shutdown_.load(std::memory_order_acquire) ||
                               !job_.active ||
                               job_.sessionId != parkedId ||
                               activityGen_ != parkedAct;
                    });
                    continue;
                }

                const auto nextDue = lastSampleAt + std::chrono::milliseconds(kActiveSampleIntervalMs);
                if (now < nextDue) {
                    const uint64_t waitId = job_.sessionId;
                    cv_.wait_until(lk, nextDue, [this, waitId]() {
                        return shutdown_.load(std::memory_order_acquire) ||
                               !job_.active ||
                               job_.sessionId != waitId;
                    });
                    if (shutdown_.load(std::memory_order_acquire) || !job_.active || job_.sessionId != waitId) {
                        continue;
                    }
                }

                lastSampleAt = std::chrono::steady_clock::now();
                job = job_;
                break;
            }
        }

        if (!job.refSig.valid || job.refSig.sampleRect.empty()) continue;

        WordContentSignature curSig;
        bool haveSample = false, dxgiUnchanged = false;

        if (!useDxgi) {
            bool allBlack = false;
            if (capturePatchGdi(scratch, job.refSig.sampleRect, allBlack)) {
                if (job.isFullscreenApp && allBlack && capture_) {
                    useDxgi = true;
                } else if (!allBlack || !job.targetRootHwnd) {
                    curSig = extractWordContentSignature(static_cast<const uint8_t*>(scratch.bits()),
                                                         scratch.width(), scratch.height(),
                                                         job.refSig.sampleRect.left, job.refSig.sampleRect.top,
                                                         job.refSig.sampleRect);
                    haveSample = curSig.valid;
                }
            }
        }
        if (useDxgi && capture_) {
            CapturedImage dxgiPatch;
            if (capture_->tryCaptureFreshPatchDxgi(job.refSig.sampleRect, dxgiPatch, dxgiUnchanged)) {
                if (dxgiUnchanged) { consecutiveMisses = 0; continue; }
                if (dxgiPatch.valid()) {
                    curSig = extractWordContentSignature(dxgiPatch.bgra.data(), dxgiPatch.width, dxgiPatch.height,
                                                         dxgiPatch.screenX, dxgiPatch.screenY, job.refSig.sampleRect);
                    haveSample = curSig.valid;
                }
            }
        }
        if (!haveSample && !job.isFullscreenApp && job.targetRootHwnd && IsWindow(job.targetRootHwnd)) {
            wchar_t targetCls[96]{};
            GetClassNameW(job.targetRootHwnd, targetCls, static_cast<int>(std::size(targetCls)));
            if (platform::win32::isKnownGameEngineWindowClass(targetCls)) continue;
            DWORD winPid = 0;
            GetWindowThreadProcessId(job.targetRootHwnd, &winPid);
            if (winPid == GetCurrentProcessId()) {
                if (notifyHwnd_) PostMessageW(notifyHwnd_, msgSampleLocal_, static_cast<WPARAM>(job.sessionId), 0);
                continue;
            }
            DWORD_PTR pingRes = 0;
            CapturedImage pwPatch;
            if (SendMessageTimeoutW(job.targetRootHwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 60, &pingRes) &&
                captureWindowPatchPrintWindowImpl(job.targetRootHwnd, job.refSig.sampleRect, pwPatch, printScratch, true) &&
                pwPatch.valid()) {
                curSig = extractWordContentSignature(pwPatch.bgra.data(), pwPatch.width, pwPatch.height,
                                                     pwPatch.screenX, pwPatch.screenY, job.refSig.sampleRect);
                haveSample = curSig.valid;
            }
        }
        if (!haveSample) continue;

        auto match = evaluateWordContentMatch(job.refSig, curSig);
        if (match.verdict == ContentMatchVerdict::Intact) consecutiveMisses = 0;
        else if (match.verdict == ContentMatchVerdict::Uncertain) ++consecutiveMisses;
        else consecutiveMisses = 2;

        if (consecutiveMisses >= 2) {
            bool stillCurrent = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (job_.active && job_.sessionId == job.sessionId) { job_.active = false; stillCurrent = true; }
            }
            if (stillCurrent && notifyHwnd_) {
                PostMessageW(notifyHwnd_, msgContentLost_, static_cast<WPARAM>(job.sessionId), 0);
            }
        }
    }
}

} // namespace hoverdict
