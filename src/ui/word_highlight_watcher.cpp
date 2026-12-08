#include "ui/word_highlight_watcher.h"
#include "ui/d2d_surface.h"

#include <dwmapi.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace hoverdict {

namespace {

bool isHoverDictWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[96]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    return wcscmp(cls, L"HoverDict_PopupCardWnd") == 0 ||
           wcscmp(cls, L"HoverDict_WordHighlightWnd") == 0 ||
           wcscmp(cls, L"HoverDict_ControllerWnd") == 0;
}

bool isWindowCloakedWin32(HWND hwnd) {
    DWORD cloaked = 0;
    return hwnd && SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

bool queryRawWindowRect(HWND hwnd, RECT& outRc) {
    if (!hwnd) return false;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &outRc, sizeof(outRc))) ||
           GetWindowRect(hwnd, &outRc) != FALSE;
}

bool isDesktopOrTaskbarClass(const wchar_t* cls) {
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
           wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0;
}

HWND findTargetRootWindowAtPoint(POINT pt) {
    HWND hHit = WindowFromPoint(pt);
    HWND hRoot = hHit ? GetAncestor(hHit, GA_ROOT) : nullptr;
    if (!hRoot) hRoot = hHit;

    if (hRoot && isHoverDictWindow(hRoot)) {
        HWND walk = GetWindow(hRoot, GW_HWNDNEXT), found = nullptr;
        while (walk) {
            if (IsWindowVisible(walk) && !IsIconic(walk) && !isWindowCloakedWin32(walk) && !isHoverDictWindow(walk)) {
                LONG_PTR ex = GetWindowLongPtrW(walk, GWL_EXSTYLE);
                RECT wr{};
                if (!((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED)) &&
                    queryRawWindowRect(walk, wr) && PtInRect(&wr, pt)) {
                    found = walk;
                    break;
                }
            }
            walk = GetWindow(walk, GW_HWNDNEXT);
        }
        hRoot = found;
    }
    if (!hRoot) return nullptr;
    wchar_t cls[96]{};
    GetClassNameW(hRoot, cls, static_cast<int>(std::size(cls)));
    return isDesktopOrTaskbarClass(cls) ? nullptr : hRoot;
}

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

WordHighlightAnchor captureWordHighlightAnchor(const CapturedImage& capInfo, const RectI& wordRect) {
    WordHighlightAnchor a;
    a.isFullscreenApp = capInfo.isFullscreenApp;
    a.initialForegroundHwnd = reinterpret_cast<HWND>(capInfo.foregroundHwnd);
    if (!a.initialForegroundHwnd) a.initialForegroundHwnd = GetForegroundWindow();
    a.preferDxgiWatch = (capInfo.capturedHdr || (capInfo.isFullscreenApp && capInfo.capturedViaDxgi));
    a.enableContentWatch = true;

    HWND root = reinterpret_cast<HWND>(capInfo.targetRootHwnd);
    if (!wordRect.empty()) {
        if (HWND atWord = findTargetRootWindowAtPoint({ (wordRect.left + wordRect.right) / 2,
                                                        (wordRect.top + wordRect.bottom) / 2 })) {
            root = atWord;
        }
    }
    if (root && IsWindow(root)) {
        a.targetRootHwnd = root;
        a.hasInitialWindowRect = queryRawWindowRect(root, a.initialWindowRect);
    }
    return a;
}

bool checkStructuralAnchorIntact(const WordHighlightAnchor& anchor, const RectI& wordRect) {
    if (!anchor.enableContentWatch) return true;
    if (anchor.isFullscreenApp) {
        HWND fg = GetForegroundWindow();
        if (anchor.initialForegroundHwnd && fg && fg != anchor.initialForegroundHwnd && !isHoverDictWindow(fg)) {
            return false;
        }
    }
    HWND root = anchor.targetRootHwnd;
    if (!root) return true;
    if (!IsWindow(root) || !IsWindowVisible(root) || IsIconic(root) || isWindowCloakedWin32(root)) return false;

    RECT curRc{};
    if (!queryRawWindowRect(root, curRc)) return false;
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
        if (!IsWindowVisible(walk) || IsIconic(walk) || isWindowCloakedWin32(walk) || isHoverDictWindow(walk)) continue;
        LONG_PTR ex = GetWindowLongPtrW(walk, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED)) continue;
        if (ex & WS_EX_LAYERED) {
            BYTE bAlpha = 255;
            DWORD dwFlags = 0;
            if (GetLayeredWindowAttributes(walk, nullptr, &bAlpha, &dwFlags) && (dwFlags & LWA_ALPHA) && bAlpha < 20) {
                continue;
            }
        }
        RECT wr{};
        if (queryRawWindowRect(walk, wr) && PtInRect(&wr, center)) return false;
    }
    return true;
}

bool captureWindowPatchPrintWindow(HWND targetRootHwnd, const RectI& sampleRect, CapturedImage& outPatch) {
    if (!targetRootHwnd || !IsWindow(targetRootHwnd) || sampleRect.empty()) return false;
    RECT wr{};
    if (!GetWindowRect(targetRootHwnd, &wr)) return false;
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    if (ww <= 0 || wh <= 0 || ww > 8192 || wh > 8192) return false;

    int cl = std::max<int>(wr.left, sampleRect.left), ct = std::max<int>(wr.top, sampleRect.top);
    int cr = std::min<int>(wr.right, sampleRect.right), cb = std::min<int>(wr.bottom, sampleRect.bottom);
    if (cr <= cl || cb <= ct) return false;

    ui::DibBuffer dib;
    if (!dib.ensure(ww, wh)) return false;
    BOOL prOk = PrintWindow(targetRootHwnd, dib.dc(), PW_RENDERFULLCONTENT);
    if (!prOk) prOk = PrintWindow(targetRootHwnd, dib.dc(), 0);
    if (!prOk) return false;

    int cw = cr - cl, ch = cb - ct, ox = cl - wr.left, oy = ct - wr.top;
    outPatch.width = cw; outPatch.height = ch; outPatch.screenX = cl; outPatch.screenY = ct;
    outPatch.bgra.resize(static_cast<size_t>(cw) * ch * 4);
    const auto* src = static_cast<const uint8_t*>(dib.bits());
    for (int y = 0; y < ch; ++y) {
        const uint8_t* sRow = src + (static_cast<size_t>(oy + y) * ww + ox) * 4;
        uint8_t* dRow = outPatch.bgra.data() + static_cast<size_t>(y) * cw * 4;
        std::memcpy(dRow, sRow, static_cast<size_t>(cw) * 4);
        for (int x = 0; x < cw; ++x) dRow[x * 4 + 3] = 255;
    }
    return true;
}

void WordContentWatcher::startThread(HWND notifyHwnd, ScreenCapture* capture,
                                     UINT msgContentLost, UINT msgSampleLocal) {
    notifyHwnd_ = notifyHwnd;
    capture_ = capture;
    msgContentLost_ = msgContentLost;
    msgSampleLocal_ = msgSampleLocal;
    shutdown_.store(false, std::memory_order_release);
    if (!thread_.joinable()) thread_ = std::thread([this]() { workerLoop(); });
}

void WordContentWatcher::shutdown() {
    stopSession();
    shutdown_.store(true, std::memory_order_release);
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void WordContentWatcher::startSession(uint64_t sessionId, const WordContentSignature& sig,
                                      const WordHighlightAnchor& anchor) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        job_ = { true, sessionId, sig, anchor.targetRootHwnd, anchor.isFullscreenApp, anchor.preferDxgiWatch };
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
    uint64_t lastSessionId = 0;
    int consecutiveMisses = 0;
    bool useDxgi = false;

    while (true) {
        WatchJob job;
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (!job_.active) {
                scratch.release();
                cv_.wait(lk, [this]() { return shutdown_.load(std::memory_order_acquire) || job_.active; });
                if (shutdown_.load(std::memory_order_acquire)) break;
            } else {
                const uint64_t prevId = lastSessionId;
                cv_.wait_for(lk, std::chrono::milliseconds(95), [this, prevId]() {
                    return shutdown_.load(std::memory_order_acquire) || !job_.active || job_.sessionId != prevId;
                });
                if (shutdown_.load(std::memory_order_acquire)) break;
                if (!job_.active) continue;
            }
            job = job_;
        }

        if (job.sessionId != lastSessionId) {
            lastSessionId = job.sessionId;
            consecutiveMisses = 0;
            useDxgi = job.preferDxgi;
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(75), [this, job]() {
                return shutdown_.load(std::memory_order_acquire) || !job_.active || job_.sessionId != job.sessionId;
            });
            if (shutdown_.load(std::memory_order_acquire)) break;
            if (!job_.active || job_.sessionId != job.sessionId) continue;
        }
        if (!job.refSig.valid || job.refSig.sampleRect.empty()) continue;

        WordContentSignature curSig;
        bool haveSample = false, dxgiUnchanged = false;

        if (!useDxgi) {
            bool allBlack = false;
            if (capturePatchGdi(scratch, job.refSig.sampleRect, allBlack)) {
                if (job.isFullscreenApp && allBlack && capture_) {
                    useDxgi = true;
                } else {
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
        if (!haveSample && job.targetRootHwnd && IsWindow(job.targetRootHwnd)) {
            DWORD winPid = 0;
            GetWindowThreadProcessId(job.targetRootHwnd, &winPid);
            if (winPid == GetCurrentProcessId()) {
                if (notifyHwnd_) PostMessageW(notifyHwnd_, msgSampleLocal_, static_cast<WPARAM>(job.sessionId), 0);
                continue;
            }
            DWORD_PTR pingRes = 0;
            CapturedImage pwPatch;
            if (SendMessageTimeoutW(job.targetRootHwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 60, &pingRes) &&
                captureWindowPatchPrintWindow(job.targetRootHwnd, job.refSig.sampleRect, pwPatch) && pwPatch.valid()) {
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
    scratch.release();
}

} // namespace hoverdict
