#include "qa/win/qa_helpers.h"
#include "audio/tts_cloud.h"
#include "caption/caption_client.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_stream_align.h"
#include "caption/realtime_caption_session.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace hoverdict {
namespace qa {

void runLiveCaptionQa(QaAppContext& ctx, Reporter& rep, const std::wstring& outDir) {
    AppConfig capDark = ctx.cfg;
    capDark.theme = "dark";
    capDark.uiLanguage = "en";
    capDark.captionWidth = 680;
    capDark.captionHeight = 156;
    capDark.captionFontSize = 17;
    capDark.captionPosX = -100000;
    capDark.captionPosY = -100000;
    capDark.captionTransparent = false;
    capDark.captionAlwaysOnTop = false;
    capDark.captionTransFontColor = "white";
    capDark.captionTransBgStyle = "outline";

    CaptionViewSnapshot snap2;
    snap2.active = true;
    snap2.paused = false;
    snap2.source = AudioCaptureSource::System;
    snap2.displayMode = CaptionDisplayMode::Bilingual;
    snap2.meterLevel = 0.42f;
    snap2.lastSpeechMs = platform::monotonicMs();
    snap2.segments.push_back(CaptionSegment{
        1,
        "Official subtitles are often missing on live streams.",
        "\xE7\x9B\xB4\xE6\x92\xAD\xE8\xA7\x86\xE9\xA2\x91\xE5\xBE\x80\xE5\xBE\x80\xE7\xBC\xBA\xE5\xB0\x91\xE5\xAE\x98\xE6\x96\xB9\xE5\xAD\x97\xE5\xB9\x95\xE3\x80\x82",
        false, false, snap2.lastSpeechMs
    });
    snap2.segments.push_back(CaptionSegment{
        2,
        "The ephemeral beauty of cherry blossoms fades within days.",
        "\xE6\xA8\xB1\xE8\x8A\xB1\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84\xE7\xBE\x8E\xE5\x9C\xA8\xE5\x87\xA0\xE5\xA4\xA9\xE5\x86\x85\xE4\xBE\xBF\xE4\xBC\x9A\xE6\xB6\x88\xE9\x80\x9D\xE3\x80\x82",
        true, false, snap2.lastSpeechMs
    });

    const auto tCapOpen0 = std::chrono::steady_clock::now();
    ctx.captionWnd.show(capDark, snap2);
    ctx.captionWnd.finishAnimationsNow();
    const double capOpenMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tCapOpen0).count();

    const LONG_PTR style = GetWindowLongPtrW(ctx.captionWnd.hwnd(), GWL_STYLE);
    const LONG_PTR exStyle = GetWindowLongPtrW(ctx.captionWnd.hwnd(), GWL_EXSTYLE);
    const bool normalAppWindowPolicy =
        ctx.captionWnd.isVisible() &&
        !ctx.captionWnd.isTopmostApplied() &&
        ((exStyle & WS_EX_TOPMOST) == 0) &&
        ((exStyle & WS_EX_APPWINDOW) != 0) &&
        ((exStyle & WS_EX_TOOLWINDOW) == 0) &&
        ((exStyle & WS_EX_LAYERED) != 0) &&
        ((style & WS_MINIMIZEBOX) != 0) &&
        ((style & WS_SYSMENU) != 0);

    // End-to-end Win32 message click test on MainWindow [CC] button (WM_NCHITTEST + WM_LBUTTONDOWN/UP):
    // verifies [CC] starts AND stops Live Caption without being swallowed as HTCAPTION!
    ctx.captionWnd.hide();
    ctx.caption.stopAsync();
    if (!ctx.mainWnd.hwnd()) {
        ctx.mainWnd.showAndFocus();
        pumpMessages(60);
        ctx.mainWnd.hide();
    }
    const RectF ccDip = ctx.mainWnd.captionButtonRectDip();
    const float mainSc = std::max(1.0f, ctx.mainWnd.dpiScale());
    const int mainCcX = static_cast<int>(std::lround(((ccDip.left + ccDip.right) * 0.5f) * mainSc));
    const int mainCcY = static_cast<int>(std::lround(((ccDip.top + ccDip.bottom) * 0.5f) * mainSc));
    POINT mainCcScreen{ mainCcX, mainCcY };
    ClientToScreen(ctx.mainWnd.hwnd(), &mainCcScreen);
    const LPARAM mainCcLp = MAKELPARAM(mainCcX, mainCcY);
    const LRESULT mainCcHit = SendMessageW(ctx.mainWnd.hwnd(), WM_NCHITTEST, 0, MAKELPARAM(mainCcScreen.x, mainCcScreen.y));
    SendMessageW(ctx.mainWnd.hwnd(), WM_MOUSEMOVE, 0, mainCcLp);
    SendMessageW(ctx.mainWnd.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, mainCcLp);
    SendMessageW(ctx.mainWnd.hwnd(), WM_LBUTTONUP, 0, mainCcLp);
    const bool mainCcClickStarted = ctx.captionWnd.isVisible() && ctx.mainWnd.isLiveCaptionActive();
    SendMessageW(ctx.mainWnd.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, mainCcLp);
    SendMessageW(ctx.mainWnd.hwnd(), WM_LBUTTONUP, 0, mainCcLp);
    const bool mainCcBtnValid = (mainCcHit == HTCLIENT) && mainCcClickStarted &&
                                !ctx.captionWnd.isVisible() && !ctx.mainWnd.isLiveCaptionActive();

    ctx.captionWnd.show(capDark, snap2);
    ctx.captionWnd.finishAnimationsNow();
    const bool snap2SlotOk = ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43_live_caption_2slot_dark.png", 0x141822);

    const RectI wndR = ctx.captionWnd.windowScreenRect();
    bool foundDirectWord = false;
    OcrHit directHit{};
    for (int sy = wndR.top + 32; sy < wndR.bottom - 10 && !foundDirectWord; sy += 6) {
        for (int sx = wndR.left + 20; sx < wndR.right - 20; sx += 10) {
            OcrHit cand{};
            if (ctx.captionWnd.tryResolveWordAtScreenPoint(
                    sx, sy, [&](const std::string& w) { return ctx.dictMgr.containsWord(w); }, cand) &&
                cand.found && cand.word == "ephemeral") {
                foundDirectWord = true; directHit = cand; break;
            }
        }
    }

    // Hover-lookup freeze holds visual display steady while new segment arrives, then catches up on unfreeze
    ctx.captionWnd.setHoverLookupFreeze(true);
    CaptionViewSnapshot snap3 = snap2;
    snap3.segments.push_back(CaptionSegment{
        3,
        "Live streaming subtitles now float smoothly over video.",
        "\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xE7\x8E\xB0\xE5\xB7\xB2\xE5\xB9\xB3\xE6\xBB\x91\xE6\xB5\xAE\xE4\xBA\x8E\xE8\xA7\x86\xE9\xA2\x91\xE4\xB9\x8B\xE4\xB8\x8A\xE3\x80\x82",
        true, false, snap2.lastSpeechMs
    });
    ctx.captionWnd.applySnapshot(snap3);
    OcrHit frozenCheck{};
    const int midWordX = (directHit.wordRect.left + directHit.wordRect.right) / 2;
    const int midWordY = (directHit.wordRect.top + directHit.wordRect.bottom) / 2;
    const bool stayedFrozenOnWord = foundDirectWord &&
        ctx.captionWnd.tryResolveWordAtScreenPoint(midWordX, midWordY, {}, frozenCheck) &&
        frozenCheck.word == "ephemeral";
    ctx.captionWnd.setHoverLookupFreeze(false);
    ctx.captionWnd.finishAnimationsNow();

    // Real Win32 mouse-click verification across EVERY CaptionWindow micro-toolbar control
    auto clickCapDip = [&](const RectF& rDip) -> bool {
        const float sc = std::max(1.0f, ctx.captionWnd.dpiScale());
        const int cx = static_cast<int>(std::lround(((rDip.left + rDip.right) * 0.5f) * sc));
        const int cy = static_cast<int>(std::lround(((rDip.top + rDip.bottom) * 0.5f) * sc));
        POINT sp{ cx, cy }; ClientToScreen(ctx.captionWnd.hwnd(), &sp);
        if (SendMessageW(ctx.captionWnd.hwnd(), WM_NCHITTEST, 0, MAKELPARAM(sp.x, sp.y)) != HTCLIENT) return false;
        const LPARAM lp = MAKELPARAM(cx, cy);
        SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSEMOVE, 0, lp);
        SendMessageW(ctx.captionWnd.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lp);
        SendMessageW(ctx.captionWnd.hwnd(), WM_LBUTTONUP, 0, lp);
        return true;
    };

    const auto ch0 = ctx.captionWnd.chromeLayoutDip();
    const bool pauseClickOk = clickCapDip(ch0.pauseBtnDip) && ctx.captionWnd.isPaused() &&
                              clickCapDip(ctx.captionWnd.chromeLayoutDip().pauseBtnDip) && !ctx.captionWnd.isPaused();
    // Capture toolbar-revealed dark snapshot so we can visually verify Pause + [System] + [Mic] buttons!
    ctx.captionWnd.finishAnimationsNow();
    (void)ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43b_live_caption_toolbar_dark.png", 0x10141D);

    // Two clean independent toggles: System -> click Mic -> Both -> click System -> Mic -> click Mic -> System
    const bool srcClickOk = clickCapDip(ctx.captionWnd.chromeLayoutDip().sourceMicDip) &&
                            ctx.captionWnd.currentSource() == AudioCaptureSource::Both &&
                            clickCapDip(ctx.captionWnd.chromeLayoutDip().sourceSystemDip) &&
                            ctx.captionWnd.currentSource() == AudioCaptureSource::Microphone &&
                            clickCapDip(ctx.captionWnd.chromeLayoutDip().sourceMicDip) &&
                            ctx.captionWnd.currentSource() == AudioCaptureSource::System;
    const bool modeClickOk = clickCapDip(ctx.captionWnd.chromeLayoutDip().modeOrigDip) &&
                             ctx.captionWnd.currentDisplayMode() == CaptionDisplayMode::OriginalOnly &&
                             clickCapDip(ctx.captionWnd.chromeLayoutDip().modeTransDip) &&
                             ctx.captionWnd.currentDisplayMode() == CaptionDisplayMode::TranslationOnly &&
                             clickCapDip(ctx.captionWnd.chromeLayoutDip().modeBilingualDip) &&
                             ctx.captionWnd.currentDisplayMode() == CaptionDisplayMode::Bilingual;
    // Transparent native-subtitle mode click test + zero word repositioning + white/dark backdrop captures!
    OcrHit beforeTransHit{};
    int probeTransX = 0, probeTransY = 0;
    {
        const auto wr = ctx.captionWnd.windowScreenRect();
        const auto vp = ctx.captionWnd.chromeLayoutDip().bodyViewportDip;
        const float sc = std::max(1.0f, ctx.captionWnd.dpiScale());
        for (float fy = vp.top + 8.0f; fy < vp.bottom - 4.0f && !beforeTransHit.found; fy += 10.0f) {
            for (float fx = vp.left + 12.0f; fx < vp.right - 12.0f && !beforeTransHit.found; fx += 24.0f) {
                const int sx = wr.left + static_cast<int>(std::lround(fx * sc));
                const int sy = wr.top  + static_cast<int>(std::lround(fy * sc));
                if (ctx.captionWnd.tryResolveWordAtScreenPoint(sx, sy, {}, beforeTransHit) && beforeTransHit.found) {
                    probeTransX = sx;
                    probeTransY = sy;
                }
            }
        }
    }
    const bool transOnOk = clickCapDip(ctx.captionWnd.chromeLayoutDip().transparentBtnDip) &&
                           ctx.captionWnd.isTransparentMode() &&
                           ctx.captionWnd.isTopmostApplied();
    // Capture frosted-glass Transparent HOVER overlay (floating glass control capsules, zero gray box over text!)
    ctx.captionWnd.finishAnimationsNow();
    (void)ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43g_live_caption_transparent_hover_glass_white.png", 0xFFFFFF);
    (void)ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43h_live_caption_transparent_hover_glass_dark.png", 0x10141D);
    (void)ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43i_live_caption_transparent_hover_glass_color.png", 0x3B76B8);
    SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSELEAVE, 0, 0);
    ctx.captionWnd.finishAnimationsNow();
    OcrHit afterTransHit{};
    const bool samePosInTransparent = beforeTransHit.found &&
        ctx.captionWnd.tryResolveWordAtScreenPoint(probeTransX, probeTransY, {}, afterTransHit) &&
        afterTransHit.word == beforeTransHit.word &&
        afterTransHit.wordRect.left == beforeTransHit.wordRect.left && afterTransHit.wordRect.top == beforeTransHit.wordRect.top &&
        afterTransHit.wordRect.right == beforeTransHit.wordRect.right && afterTransHit.wordRect.bottom == beforeTransHit.wordRect.bottom;
    const bool snapTransWhiteOk = ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43c_live_caption_transparent_on_white.png", 0xFFFFFF);
    const bool snapTransDarkOk = ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43d_live_caption_transparent_on_dark.png", 0x000000);
    {
        AppConfig capStrip = capDark; capStrip.captionTransparent = true; capStrip.captionTransFontColor = "white"; capStrip.captionTransBgStyle = "pill";
        ctx.captionWnd.applyConfig(capStrip); ctx.captionWnd.finishAnimationsNow();
        (void)ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43e_live_caption_transparent_strip_white.png", 0xFFFFFF);
        capStrip.captionTransBgStyle = "outline"; ctx.captionWnd.applyConfig(capStrip); ctx.captionWnd.finishAnimationsNow();
    }
    // Hover & click Transparent toggle back OFF cleanly -> returns to normal non-topmost window
    const bool transOffOk = clickCapDip(ctx.captionWnd.chromeLayoutDip().transparentBtnDip) &&
                            !ctx.captionWnd.isTransparentMode() &&
                            !ctx.captionWnd.isTopmostApplied();

    // Anti-freeze stress test: rapid Transparent toggle + 60-seg live drag-move & edge resize!
    double maxTransToggleMs = 0.0, avgMove60Ms = 0.0, avgResize60Ms = 0.0;
    bool dragMoveWorked = false, dragResizeWorked = false;
    int movedDx = 0, resizedDw = 0;
    {
        CaptionViewSnapshot heavySnap = snap3;
        for (uint64_t sid = 4; sid <= 60; ++sid) {
            heavySnap.segments.push_back(CaptionSegment{
                sid,
                "Live dictation segment number " + std::to_string(sid) + " with streaming clauses.",
                "\xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE8\xBD\xAC\xE5\x86\x99\xE7\xAC\xAC " + std::to_string(sid) + " \xE5\x8F\xA5\xE6\xB5\x81\xE5\xBC\x8F\xE5\xAD\x97\xE5\xB9\x95\xE3\x80\x82",
                (sid == 60), false, snap2.lastSpeechMs + sid * 100
            });
        }
        ctx.captionWnd.applySnapshot(heavySnap);
        ctx.captionWnd.finishAnimationsNow();
        for (int iter = 0; iter < 10; ++iter) {
            heavySnap.segments.back().original += " more";
            heavySnap.segments.back().translation += "\xE6\x9B\xB4\xE6\xB5\x81\xE7\x95\x85";
            auto t0 = std::chrono::steady_clock::now();
            ctx.captionWnd.applySnapshot(heavySnap);
            ctx.captionWnd.setTransparentMode((iter % 2) == 0);
            ctx.captionWnd.finishAnimationsNow();
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (ms > maxTransToggleMs) maxTransToggleMs = ms;
        }
        ctx.captionWnd.setTransparentMode(true);
        ctx.captionWnd.finishAnimationsNow();
        const RectI wr0 = ctx.captionWnd.windowScreenRect();
        const int midCx = wr0.width() / 2, midCy = wr0.height() / 2;
        const LPARAM lpMid = MAKELPARAM(midCx, midCy);
        SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSEMOVE, 0, lpMid);
        SendMessageW(ctx.captionWnd.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpMid);
        auto tm0 = std::chrono::steady_clock::now();
        for (int step = 1; step <= 16; ++step) {
            const RectI curR = ctx.captionWnd.windowScreenRect();
            const int targetScreenX = wr0.left + midCx + step * 4;
            SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(targetScreenX - curR.left, midCy));
            SendMessageW(ctx.captionWnd.hwnd(), WM_APP + 188, 0, 0);
        }
        avgMove60Ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tm0).count() / 16.0;
        movedDx = ctx.captionWnd.windowScreenRect().left - wr0.left;
        dragMoveWorked = (movedDx >= 48);
        SendMessageW(ctx.captionWnd.hwnd(), WM_LBUTTONUP, 0, lpMid);
        const RectI wr1 = ctx.captionWnd.windowScreenRect();
        const int edgeCx = wr1.width() - 2, edgeCy = wr1.height() / 2;
        const LPARAM lpEdge = MAKELPARAM(edgeCx, edgeCy);
        SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSEMOVE, 0, lpEdge);
        SendMessageW(ctx.captionWnd.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpEdge);
        auto tr0 = std::chrono::steady_clock::now();
        for (int step = 1; step <= 16; ++step) {
            SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(edgeCx + step * 5, edgeCy));
            SendMessageW(ctx.captionWnd.hwnd(), WM_APP + 188, 0, 0);
        }
        avgResize60Ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tr0).count() / 16.0;
        resizedDw = ctx.captionWnd.windowScreenRect().width() - wr1.width();
        dragResizeWorked = (resizedDw >= 60);
        SendMessageW(ctx.captionWnd.hwnd(), WM_LBUTTONUP, 0, lpEdge);
        ctx.captionWnd.setTransparentMode(false);
        ctx.captionWnd.applySnapshot(snap3);
        ctx.captionWnd.finishAnimationsNow();
    }
    const bool transStressNoFreeze = (maxTransToggleMs < 40.0) && dragMoveWorked && dragResizeWorked &&
                                     (avgMove60Ms < 4.0) && (avgResize60Ms < 12.0);

    // Normal Mode: Always on Top pin toggle (no click-through lock in Normal Mode!)
    const bool normalPinOk =
        !ctx.captionWnd.chromeLayoutDip().alwaysOnTopBtnDip.empty() &&
        ctx.captionWnd.chromeLayoutDip().lockBtnDip.empty() &&
        !ctx.captionWnd.isAlwaysOnTop() &&
        !ctx.captionWnd.isTopmostApplied() &&
        clickCapDip(ctx.captionWnd.chromeLayoutDip().alwaysOnTopBtnDip) &&
        ctx.captionWnd.isAlwaysOnTop() &&
        ctx.captionWnd.isTopmostApplied() &&
        !ctx.captionWnd.isClickThroughLocked() &&
        ((GetWindowLongPtrW(ctx.captionWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0);
    // Attempting to click-through lock in Normal Mode must be ignored
    ctx.captionWnd.setClickThroughLocked(true);
    const bool normalRefusesLockOk = !ctx.captionWnd.isClickThroughLocked() &&
                                     ((GetWindowLongPtrW(ctx.captionWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0);
    const bool normalUnpinOk =
        clickCapDip(ctx.captionWnd.chromeLayoutDip().alwaysOnTopBtnDip) &&
        !ctx.captionWnd.isAlwaysOnTop() &&
        !ctx.captionWnd.isTopmostApplied();

    // Transparent Mode: always on top by default + Click-Through Lock padlock for cursor penetration!
    ctx.captionWnd.setTransparentMode(true);
    ctx.captionWnd.finishAnimationsNow();
    const bool transLockSlotOk =
        ctx.captionWnd.isTopmostApplied() &&
        !ctx.captionWnd.chromeLayoutDip().lockBtnDip.empty() &&
        ctx.captionWnd.chromeLayoutDip().alwaysOnTopBtnDip.empty();
    const bool lockClickOk = transLockSlotOk &&
                             clickCapDip(ctx.captionWnd.chromeLayoutDip().lockBtnDip) &&
                             ctx.captionWnd.isClickThroughLocked() &&
                             ctx.captionWnd.isTopmostApplied() &&
                             ((GetWindowLongPtrW(ctx.captionWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0);
    ctx.captionWnd.setClickThroughLocked(false);
    const bool unlockCleared = ((GetWindowLongPtrW(ctx.captionWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0) &&
                               ctx.captionWnd.isTopmostApplied(); // Still topmost in Transparent mode!
    // Leaving Transparent Mode while locked clears click-through lock and restores Normal Mode topmost state
    ctx.captionWnd.setClickThroughLocked(true);
    ctx.captionWnd.setTransparentMode(false);
    ctx.captionWnd.finishAnimationsNow();
    const bool exitTransClearsLockOk =
        !ctx.captionWnd.isTransparentMode() &&
        !ctx.captionWnd.isClickThroughLocked() &&
        ((GetWindowLongPtrW(ctx.captionWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0) &&
        !ctx.captionWnd.isTopmostApplied() &&
        !ctx.captionWnd.chromeLayoutDip().alwaysOnTopBtnDip.empty() &&
        ctx.captionWnd.chromeLayoutDip().lockBtnDip.empty();
    const bool pinAndLockPolicyOk = normalPinOk && normalRefusesLockOk && normalUnpinOk &&
                                    lockClickOk && unlockCleared && exitTransClearsLockOk;

    // Real Minimize button click -> pauses dictation; Restore / call to top -> resumes dictation
    // while preserving Normal (non-topmost) vs Transparent (always-on-top) Z-order policy!
    ctx.caption.start(capDark);
    const bool minNormClicked = clickCapDip(ctx.captionWnd.chromeLayoutDip().minimizeBtnDip);
    OcrHit whileMinHit{};
    const bool minNormPausedOk =
        minNormClicked &&
        (IsIconic(ctx.captionWnd.hwnd()) != FALSE) &&
        ctx.captionWnd.isMinimized() &&
        ctx.captionWnd.isPaused() &&
        ctx.caption.isPaused() &&
        !ctx.captionWnd.tryResolveWordAtScreenPoint(midWordX, midWordY, {}, whileMinHit);
    ShowWindow(ctx.captionWnd.hwnd(), SW_RESTORE);
    ctx.captionWnd.finishAnimationsNow();
    const bool restoreNormResumedOk =
        (IsIconic(ctx.captionWnd.hwnd()) == FALSE) &&
        !ctx.captionWnd.isMinimized() &&
        !ctx.captionWnd.isPaused() &&
        !ctx.caption.isPaused() &&
        !ctx.captionWnd.isTopmostApplied();

    ctx.captionWnd.setTransparentMode(true);
    ctx.captionWnd.finishAnimationsNow();
    const bool minTransPausedOk =
        ctx.captionWnd.isTopmostApplied() &&
        clickCapDip(ctx.captionWnd.chromeLayoutDip().minimizeBtnDip) &&
        ctx.captionWnd.isMinimized() &&
        ctx.caption.isPaused();
    // Clicking MainWindow [CC] while minimized calls the caption window back to the top and resumes
    SendMessageW(ctx.mainWnd.hwnd(), WM_MOUSEMOVE, 0, mainCcLp);
    SendMessageW(ctx.mainWnd.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, mainCcLp);
    SendMessageW(ctx.mainWnd.hwnd(), WM_LBUTTONUP, 0, mainCcLp);
    ctx.captionWnd.finishAnimationsNow();
    const bool restoreTransTopmostResumedOk =
        ctx.captionWnd.isVisible() &&
        !ctx.captionWnd.isMinimized() &&
        !ctx.captionWnd.isPaused() &&
        !ctx.caption.isPaused() &&
        ctx.captionWnd.isTopmostApplied();
    ctx.captionWnd.setTransparentMode(false);
    ctx.captionWnd.finishAnimationsNow();
    const bool minimizePauseResumeOk = minNormPausedOk && restoreNormResumedOk &&
                                       minTransPausedOk && restoreTransTopmostResumedOk &&
                                       !ctx.captionWnd.isTopmostApplied();

    const bool closeClickOk = clickCapDip(ctx.captionWnd.chromeLayoutDip().closeBtnDip) &&
                              !ctx.captionWnd.isVisible();
    ctx.caption.stopAsync();

    // Clear (purge) toolbar button + Graceful 503 translation error banner (Dark / Light / Transparent / Narrow)
    bool clearAndErrorBannerOk = false;
    {
        CaptionViewSnapshot errSnap = snap2;
        errSnap.segments[1].translation.clear();
        errSnap.segments[1].streaming = false;
        errSnap.isErrorStatus = true;
        errSnap.errorMessage = "HTTP 503: Model temporarily overloaded";
        errSnap.errorKind = CaptionErrorKind::Overloaded;
        errSnap.errorIsTranslation = true;

        ctx.captionWnd.show(capDark, errSnap);
        ctx.captionWnd.finishAnimationsNow();
        const auto chErr = ctx.captionWnd.chromeLayoutDip();
        const bool bannerVisible = ctx.captionWnd.hasActiveErrorBanner() &&
                                   !chErr.errorRetryBtnDip.empty() &&
                                   !chErr.errorSwitchModelBtnDip.empty() &&
                                   !chErr.errorDismissBtnDip.empty();
        // Verify word lookup does NOT hit inside the error banner
        OcrHit bannerHit{};
        const RectI errWr = ctx.captionWnd.windowScreenRect();
        const float errSc = std::max(1.0f, ctx.captionWnd.dpiScale());
        const bool noWordInsideBanner = !ctx.captionWnd.tryResolveWordAtScreenPoint(
            errWr.left + static_cast<int>(std::lround((chErr.errorTextDip.left + 20.0f) * errSc)),
            errWr.top  + static_cast<int>(std::lround(((chErr.errorBannerDip.top + chErr.errorBannerDip.bottom) * 0.5f) * errSc)),
            {}, bannerHit);

        const bool snapErrDark = ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43j_live_caption_error_503_dark.png", 0x10141D);

        AppConfig capErrLight = capDark;
        capErrLight.theme = "light";
        ctx.captionWnd.applyConfig(capErrLight);
        ctx.captionWnd.finishAnimationsNow();
        const bool snapErrLight = ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43k_live_caption_error_503_light.png", 0xECEFF4);

        AppConfig capErrTrans = capDark;
        capErrTrans.captionTransparent = true;
        ctx.captionWnd.applyConfig(capErrTrans);
        SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSELEAVE, 0, 0);
        ctx.captionWnd.finishAnimationsNow();
        const bool snapErrTrans = ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43l_live_caption_error_503_transparent_white.png", 0xFFFFFF);

        AppConfig capErrNarrow = capDark;
        capErrNarrow.captionWidth = 360;
        capErrNarrow.captionHeight = 156;
        ctx.captionWnd.show(capErrNarrow, errSnap);
        ctx.captionWnd.finishAnimationsNow();
        const bool snapErrNarrow = ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43m_live_caption_error_503_narrow.png", 0x10141D);

        // Restore default width, verify Dismiss [x] clears banner, re-apply and verify Retry clears banner, then Clear purges content!
        ctx.captionWnd.show(capDark, errSnap);
        ctx.captionWnd.finishAnimationsNow();
        const bool dismissClickOk = clickCapDip(ctx.captionWnd.chromeLayoutDip().errorDismissBtnDip) &&
                                    !ctx.captionWnd.hasActiveErrorBanner();
        ctx.captionWnd.applySnapshot(errSnap);
        ctx.captionWnd.finishAnimationsNow();
        const bool retryClickOk = ctx.captionWnd.hasActiveErrorBanner() &&
                                  clickCapDip(ctx.captionWnd.chromeLayoutDip().errorRetryBtnDip) &&
                                  !ctx.captionWnd.hasActiveErrorBanner();
        const bool clearClickOk = (ctx.captionWnd.displayedSegmentCount() == 2u) &&
                                  clickCapDip(ctx.captionWnd.chromeLayoutDip().clearBtnDip) &&
                                  (ctx.captionWnd.displayedSegmentCount() == 0u);
        ctx.captionWnd.hide();
        clearAndErrorBannerOk = bannerVisible && noWordInsideBanner && snapErrDark && snapErrLight &&
                                snapErrTrans && snapErrNarrow && dismissClickOk && retryClickOk && clearClickOk;
    }

    const bool allToolbarClicksOk = pauseClickOk && srcClickOk && modeClickOk &&
                                    transOnOk && samePosInTransparent && snapTransWhiteOk &&
                                    snapTransDarkOk && transOffOk && transStressNoFreeze &&
                                    pinAndLockPolicyOk && minimizePauseResumeOk &&
                                    closeClickOk && clearAndErrorBannerOk;

    // Tall Multi-Row Transcript Feed mode (Light theme) + Bottom-Anchored Initial Generation check!
    AppConfig capLight = capDark;
    capLight.theme = "light";
    capLight.captionHeight = 250;
    CaptionViewSnapshot singleSnap = snap2;
    singleSnap.segments.clear();
    singleSnap.segments.push_back(snap2.segments.back()); // Single segment ("ephemeral") in 250 DIP tall window
    ctx.captionWnd.show(capLight, singleSnap);
    ctx.captionWnd.finishAnimationsNow();
    const bool tallModeActive = ctx.captionWnd.chromeLayoutDip().tallFeedMode;
    bool bottomAnchoredSingleOk = false;
    {
        const RectI wr = ctx.captionWnd.windowScreenRect();
        const int midY = wr.top + wr.height() / 2;
        OcrHit botHit{};
        for (int sy = midY; sy < wr.bottom - 6 && !bottomAnchoredSingleOk; sy += 6) {
            for (int sx = wr.left + 20; sx < wr.right - 20; sx += 12) {
                if (ctx.captionWnd.tryResolveWordAtScreenPoint(sx, sy, {}, botHit) &&
                    botHit.found && botHit.word == "ephemeral") {
                    bottomAnchoredSingleOk = (botHit.wordRect.top >= midY);
                    break;
                }
            }
        }
    }
    // Locked + Transparent unhovered snapshot over pure white (verifies bottom anchor + hidden unlock pill!)
    {
        AppConfig capLockTrans = capDark;
        capLockTrans.captionHeight = 250;
        capLockTrans.captionTransparent = true;
        ctx.captionWnd.applyConfig(capLockTrans);
        ctx.captionWnd.setClickThroughLocked(true);
        SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSELEAVE, 0, 0);
        ctx.captionWnd.finishAnimationsNow();
        (void)ctx.captionWnd.saveSnapshotPng(
            outDir + L"\\qa_43f_live_caption_bottom_anchor_locked_white.png", 0xFFFFFF);
        ctx.captionWnd.setClickThroughLocked(false);
    }
    // Verify TranslationOnly waits silently for translation (NEVER flashes foreign original text!)
    bool transOnlyNoOrigFlash = true;
    {
        CaptionViewSnapshot waitSnap = snap2;
        waitSnap.displayMode = CaptionDisplayMode::TranslationOnly;
        waitSnap.segments.clear();
        waitSnap.segments.push_back(CaptionSegment{ 99, "ephemeral waiting sentence", "", true, false, snap2.lastSpeechMs, false });
        ctx.captionWnd.applySnapshot(waitSnap);
        ctx.captionWnd.finishAnimationsNow();
        const RectI wr = ctx.captionWnd.windowScreenRect();
        for (int sy = wr.top + 24; sy < wr.bottom - 6 && transOnlyNoOrigFlash; sy += 8) {
            for (int sx = wr.left + 16; sx < wr.right - 16; sx += 16) {
                OcrHit h{};
                if (ctx.captionWnd.tryResolveWordAtScreenPoint(sx, sy, {}, h) && h.found) {
                    transOnlyNoOrigFlash = false;
                    break;
                }
            }
        }
    }
    ctx.captionWnd.show(capLight, snap3);
    ctx.captionWnd.finishAnimationsNow();
    const bool snapTallLightOk = ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_44_live_caption_tall_light.png", 0xECEFF4);

    // Session restart responsiveness check: locking, hiding, and restarting in Transparent Mode
    // must ALWAYS reopen unlocked (no stale WS_EX_TRANSPARENT) and respond immediately to toolbar clicks.
    ctx.captionWnd.setClickThroughLocked(true);
    ctx.captionWnd.hide();
    AppConfig capRestart = capDark;
    capRestart.captionTransparent = true;
    ctx.captionWnd.show(capRestart, snap3);
    ctx.captionWnd.finishAnimationsNow();
    const bool restartUnlockedOk = !ctx.captionWnd.isClickThroughLocked() &&
        ctx.captionWnd.isTopmostApplied() &&
        ((GetWindowLongPtrW(ctx.captionWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0);
    const bool restartClickOk = clickCapDip(ctx.captionWnd.chromeLayoutDip().pauseBtnDip) &&
                                ctx.captionWnd.isPaused() &&
                                clickCapDip(ctx.captionWnd.chromeLayoutDip().pauseBtnDip) &&
                                !ctx.captionWnd.isPaused();

    // Event-driven Transparent Mode streaming verification with cursor outside:
    // verifies 0 Hz idle sleep at rest, zero wakeup on metadata-only snapshots, immediate on-demand
    // reveal & atomic presentation when streaming text arrives, and automatic return to 0 Hz sleep.
    bool transStreamEventDrivenOk = false;
    {
        AppConfig cfgT = capDark;
        cfgT.captionTransparent = true;
        cfgT.captionHeight = 250;
        CaptionViewSnapshot baseSnap = snap3;
        baseSnap.segments.back().streaming = true;
        ctx.captionWnd.show(cfgT, baseSnap);
        SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSELEAVE, 0, 0);
        ctx.captionWnd.finishAnimationsNow();

        const bool asleepInitially = !ctx.captionWnd.isAnimTimerRunning();

        CaptionViewSnapshot metaOnly = baseSnap;
        metaOnly.hearingSpeech = true;
        metaOnly.meterLevel = 0.92f;
        ctx.captionWnd.applySnapshot(metaOnly);
        const bool ignoredMetaOnly = !ctx.captionWnd.isAnimTimerRunning();

        CaptionViewSnapshot streamSnap = baseSnap;
        streamSnap.segments.back().original += " quantum";
        ctx.captionWnd.applySnapshot(streamSnap);
        const bool wokeOnText = ctx.captionWnd.isAnimTimerRunning();

        for (int i = 0; i < 40 && ctx.captionWnd.isAnimTimerRunning(); ++i) {
            Sleep(5);
            SendMessageW(ctx.captionWnd.hwnd(), WM_APP + 188, 0, 0);
        }
        const bool sleptAfterReveal = !ctx.captionWnd.isAnimTimerRunning();

        bool resolvedNewWord = false;
        const RectI wr = ctx.captionWnd.windowScreenRect();
        for (int sy = wr.top + 28; sy < wr.bottom - 6 && !resolvedNewWord; sy += 6) {
            for (int sx = wr.left + 16; sx < wr.right - 16; sx += 10) {
                OcrHit h{};
                if (ctx.captionWnd.tryResolveWordAtScreenPoint(sx, sy, {}, h) &&
                    h.found && h.word == "quantum") {
                    resolvedNewWord = true;
                    break;
                }
            }
        }
        transStreamEventDrivenOk = asleepInitially && ignoredMetaOnly && wokeOnText &&
                                   sleptAfterReveal && resolvedNewWord;
    }
    ctx.captionWnd.hide();

    // End-to-end Reopen State Persistence QA (including open SettingsWindow save regression):
    // 1) Start with captionTransparent=true and open real SettingsWindow (which snapshots cfg).
    // 2) Open Live Caption via MainWindow [CC], switch Transparent Mode OFF, pin Always on Top,
    //    switch to ModeOrig, wheel-zoom font size, and close via real CloseButton click.
    // 3) Save a change in the still-open SettingsWindow -> must NOT clobber Live Caption back to transparent!
    // 4) Reopen via MainWindow [CC] -> verifies solid card mode + pin + ModeOrig + font size all persisted.
    // 5) Toggle Transparent Mode ON, close, and reopen via MainWindow [CC] -> verifies transparent mode also persists.
    bool reopenStatePersistOk = false;
    {
        const AppConfig savedQaCfg = ctx.cfg;
        auto clickMainCc = [&]() {
            SendMessageW(ctx.mainWnd.hwnd(), WM_MOUSEMOVE, 0, mainCcLp);
            SendMessageW(ctx.mainWnd.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, mainCcLp);
            SendMessageW(ctx.mainWnd.hwnd(), WM_LBUTTONUP, 0, mainCcLp);
        };

        AppConfig initTransCfg = savedQaCfg;
        initTransCfg.captionTransparent = true;
        initTransCfg.captionAlwaysOnTop = false;
        initTransCfg.captionDisplayMode = "bilingual";
        initTransCfg.captionFontSize = 17;
        ctx.applyConfig(initTransCfg);

        ctx.settings.show(ctx.hInst, ctx.ctrlHwnd, ctx.cfg, &ctx.modelMgr,
                          ctx.applyConfig,
                          nullptr, &ctx.dictDownloader, nullptr, nullptr, nullptr, 0);
        qa::pumpMessages(30);

        clickMainCc();
        ctx.captionWnd.finishAnimationsNow();
        const bool openedInitiallyTrans = ctx.captionWnd.isVisible() && ctx.captionWnd.isTransparentMode();

        const bool switchedToSolid =
            clickCapDip(ctx.captionWnd.chromeLayoutDip().transparentBtnDip) &&
            !ctx.captionWnd.isTransparentMode() &&
            clickCapDip(ctx.captionWnd.chromeLayoutDip().alwaysOnTopBtnDip) &&
            ctx.captionWnd.isAlwaysOnTop() &&
            clickCapDip(ctx.captionWnd.chromeLayoutDip().modeOrigDip) &&
            ctx.captionWnd.currentDisplayMode() == CaptionDisplayMode::OriginalOnly;
        SendMessageW(ctx.captionWnd.hwnd(), WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA), 0);
        const int expectedFontPt = ctx.captionWnd.fontSizePt();

        const bool closedFromSolid =
            clickCapDip(ctx.captionWnd.chromeLayoutDip().closeBtnDip) &&
            !ctx.captionWnd.isVisible();

        // Mutate & save in the still-open SettingsWindow (opened earlier when captionTransparent was true!)
        ctx.settings.toggleAutoReadForQa();
        const bool settingsSavedOk = ctx.settings.clickSaveForQa();
        qa::pumpMessages(20);

        // Reopen Live Caption via MainWindow [CC]: must remain in Solid Card mode with user's last state!
        clickMainCc();
        ctx.captionWnd.finishAnimationsNow();
        const bool reopenedInSolid =
            ctx.captionWnd.isVisible() &&
            !ctx.captionWnd.isTransparentMode() &&
            ctx.captionWnd.isAlwaysOnTop() &&
            ctx.captionWnd.currentDisplayMode() == CaptionDisplayMode::OriginalOnly &&
            ctx.captionWnd.fontSizePt() == expectedFontPt &&
            !ctx.cfg.captionTransparent;

        // Now switch back to Transparent Mode, close, and reopen -> must reopen in Transparent Mode!
        const bool switchedBackToTrans =
            clickCapDip(ctx.captionWnd.chromeLayoutDip().transparentBtnDip) &&
            ctx.captionWnd.isTransparentMode() &&
            clickCapDip(ctx.captionWnd.chromeLayoutDip().closeBtnDip) &&
            !ctx.captionWnd.isVisible();
        clickMainCc();
        ctx.captionWnd.finishAnimationsNow();
        const bool reopenedInTrans =
            ctx.captionWnd.isVisible() &&
            ctx.captionWnd.isTransparentMode() &&
            ctx.cfg.captionTransparent;

        clickMainCc(); // stop Live Caption cleanly
        ctx.settings.close();
        ctx.settings.waitForBackgroundTasks();
        ctx.applyConfig(savedQaCfg);

        reopenStatePersistOk = openedInitiallyTrans && switchedToSolid && closedFromSolid &&
                               settingsSavedOk && reopenedInSolid && switchedBackToTrans && reopenedInTrans;
    }

    // Region selection clean-box rendering & HiDPI BindDC resize preservation verification:
    // drag across draft -> initial ready -> larger resized -> smaller resized rects and snapshot both themes.
    ctx.regionOverlay.updateDragRect({ 200, 200, 224, 218 }, true);
    qa::pumpMessages(20);
    ctx.regionOverlay.updateDragRect({ 200, 200, 440, 320 }, true);
    qa::pumpMessages(35);
    ctx.regionOverlay.updateDragRect({ 200, 200, 620, 420 }, true);
    qa::pumpMessages(35);
    const bool regionDarkOk = ctx.regionOverlay.isVisible() &&
        ctx.regionOverlay.saveBoxSnapshotPng(outDir + L"\\qa_45_region_box_dark.png", 0x161B26);
    ctx.regionOverlay.updateDragRect({ 220, 220, 560, 390 }, false);
    qa::pumpMessages(35);
    const bool regionLightOk = ctx.regionOverlay.isVisible() &&
        ctx.regionOverlay.saveBoxSnapshotPng(outDir + L"\\qa_45b_region_box_light.png", 0xF7F9FC);
    ctx.regionOverlay.hideImmediate();

    // Verify D2DSurface::beginDraw preserves HiDPI scale across multiple allowOversizeDib=true resizes
    bool d2dOversizeDpiOk = false;
    {
        ui::D2DSurface testSurf;
        if (testSurf.initMinimal(false) &&
            testSurf.beginDraw(180, 120, 1.5f, true, nullptr, true)) {
            FLOAT dx1 = 0.0f, dy1 = 0.0f;
            testSurf.rt()->GetDpi(&dx1, &dy1);
            testSurf.rt()->EndDraw();
            if (testSurf.beginDraw(320, 210, 1.5f, true, nullptr, true)) {
                FLOAT dx2 = 0.0f, dy2 = 0.0f;
                testSurf.rt()->GetDpi(&dx2, &dy2);
                testSurf.rt()->EndDraw();
                if (testSurf.beginDraw(480, 300, 2.0f, true, nullptr, true)) {
                    FLOAT dx3 = 0.0f, dy3 = 0.0f;
                    testSurf.rt()->GetDpi(&dx3, &dy3);
                    testSurf.rt()->EndDraw();
                    d2dOversizeDpiOk = (std::fabs(dx1 - 144.0f) < 0.1f) &&
                                       (std::fabs(dx2 - 144.0f) < 0.1f) &&
                                       (std::fabs(dx3 - 192.0f) < 0.1f);
                }
            }
        }
        testSurf.release();
    }

    rep.check("Live Caption floating overlay & real Win32 button clicks (Main CC + toolbar controls)",
              normalAppWindowPolicy && capOpenMs < 120.0 && mainCcBtnValid && allToolbarClicksOk &&
              snap2SlotOk && tallModeActive && bottomAnchoredSingleOk && transOnlyNoOrigFlash && snapTallLightOk &&
              restartUnlockedOk && restartClickOk && transStreamEventDrivenOk && reopenStatePersistOk &&
              regionDarkOk && regionLightOk && d2dOversizeDpiOk,
              "open=" + std::to_string(static_cast<int>(capOpenMs)) + "ms transToggle60Seg=" +
              std::to_string(static_cast<int>(maxTransToggleMs)) + "ms moveAvg=" +
              std::to_string(static_cast<int>(std::lround(avgMove60Ms * 10.0)) / 10) + "." +
              std::to_string(static_cast<int>(std::lround(avgMove60Ms * 10.0)) % 10) + "ms(dx=" + std::to_string(movedDx) +
              ") resize60Avg=" + std::to_string(static_cast<int>(std::lround(avgResize60Ms * 10.0)) / 10) + "." +
              std::to_string(static_cast<int>(std::lround(avgResize60Ms * 10.0)) % 10) + "ms(dw=" + std::to_string(resizedDw) +
              ") bottomAnchor=" +
              std::to_string(bottomAnchoredSingleOk ? 1 : 0) + " transOnlyClean=" +
              std::to_string(transOnlyNoOrigFlash ? 1 : 0) + " mainCC=" +
              std::to_string(mainCcBtnValid ? 1 : 0) + " toolbar=" + std::to_string(allToolbarClicksOk ? 1 : 0) +
              " minPauseResume=" + std::to_string(minimizePauseResumeOk ? 1 : 0) +
              " restart=" + std::to_string((restartUnlockedOk && restartClickOk) ? 1 : 0) +
              " reopenPersist=" + std::to_string(reopenStatePersistOk ? 1 : 0) +
              " transEventDriven=" + std::to_string(transStreamEventDrivenOk ? 1 : 0) +
              " regionBox=" + std::to_string((regionDarkOk && regionLightOk && d2dOversizeDpiOk) ? 1 : 0));
    rep.check("Live Caption direct hover word pickup, freeze-on-lookup & click-through lock",
              foundDirectWord && directHit.hasSentenceContext && stayedFrozenOnWord && pinAndLockPolicyOk,
              "word='" + directHit.word + "'");

    runLiveCaptionStreamingAndFocusQa(ctx, rep, outDir, capDark);
}

} // namespace qa
} // namespace hoverdict
