#include "test_harness.h"

#include "ui/caption_animator.h"
#include "ui/caption_layout.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace hoverdict;

namespace {

bool hasDanglingCombiningOrZwjTail(const std::string& utf8, const std::string& fullTarget) {
    if (utf8.empty()) return false;
    // Check if the last decoded codepoint in `utf8` is a ZWJ (`U+200D`), or if `fullTarget`
    // immediately continues at `utf8.size()` with a combining mark / variation selector / ZWJ
    // when `utf8` is a prefix of `fullTarget`.
    size_t pos = 0;
    uint32_t lastCp = 0;
    while (pos < utf8.size()) {
        lastCp = decodeUtf8Codepoint(utf8, pos);
    }
    if (lastCp == 0x200Du) return true;

    if (utf8.size() < fullTarget.size() && fullTarget.compare(0, utf8.size(), utf8) == 0) {
        size_t nextPos = utf8.size();
        const uint32_t nextCp = decodeUtf8Codepoint(fullTarget, nextPos);
        if ((nextCp >= 0x0300u && nextCp <= 0x036Fu) ||
            nextCp == 0x3099u || nextCp == 0x309Au ||
            nextCp == 0x200Du ||
            (nextCp >= 0xFE00u && nextCp <= 0xFE0Fu) ||
            (nextCp >= 0x1F3FBu && nextCp <= 0x1F3FFu)) {
            return true;
        }
    }
    return false;
}

} // namespace

void testCaptionUiPresentationAndAnimation() {
    // 1) Bilingual draft-to-committed handoff never pops font size (`origIsPrimary` stays false
    //    during the async gap after `!seg.streaming` while translation SSE is still in flight)
    {
        CaptionSegment seg;
        seg.id = 7;
        seg.original = "Real-time speech recognition commits before translation finishes.";
        seg.translation.clear();
        seg.streaming = true;
        seg.sameLanguage = false;

        const auto draftBi = ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::Bilingual, seg, seg.original, seg.translation);
        EXPECT_EQ(draftBi.originalText, seg.original);
        EXPECT_TRUE(draftBi.translationText.empty());
        EXPECT_TRUE(!draftBi.origIsPrimary);

        // ASR commits (`streaming` -> false), async translation still empty: MUST NOT promote to primary!
        seg.streaming = false;
        const auto committedAwaitingTrans = ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::Bilingual, seg, seg.original, seg.translation);
        EXPECT_TRUE(!committedAwaitingTrans.origIsPrimary);

        // TranslationOnly waits silently during this gap (never flashes foreign original text)
        const auto transOnlyWaiting = ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::TranslationOnly, seg, seg.original, seg.translation);
        EXPECT_TRUE(transOnlyWaiting.originalText.empty());
        EXPECT_TRUE(transOnlyWaiting.translationText.empty());

        // First translation token arrives -> `origIsPrimary` remains false with zero font-size jump
        seg.translation = "\xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB";
        const auto withTrans = ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::Bilingual, seg, seg.original, seg.translation);
        EXPECT_TRUE(!withTrans.origIsPrimary);
        EXPECT_EQ(withTrans.translationText, seg.translation);

        // Confirmed `sameLanguage` promotes cleanly when no translation row is needed
        CaptionSegment sameLangSeg = seg;
        sameLangSeg.translation.clear();
        sameLangSeg.sameLanguage = true;
        const auto biSame = ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::Bilingual, sameLangSeg, sameLangSeg.original, "");
        EXPECT_TRUE(biSame.origIsPrimary);
        const auto trSame = ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::TranslationOnly, sameLangSeg, sameLangSeg.original, "");
        EXPECT_EQ(trSame.translationText, sameLangSeg.original);

        const auto origOnly = ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::OriginalOnly, seg, seg.original, seg.translation);
        EXPECT_TRUE(origOnly.origIsPrimary);
        EXPECT_TRUE(origOnly.translationText.empty());
    }

    // 2) Smooth bidirectional scroll damping: line unwrap/shrink glides smoothly instead of
    //    downward-teleporting in 1 frame, using subpixel positions while moving and pixel-snap at rest
    {
        ui::CaptionPresentationState st;
        CaptionViewSnapshot snap;
        snap.active = true;
        snap.segments.push_back(CaptionSegment{ 1, "Two-line wrapped caption segment", "", true, false, 100 });
        st.resetForShow(snap, /*initialTransparent=*/false, 1000, 2400);

        const float bodyH = 210.0f;
        std::vector<ui::CaptionFeedBlockMetric> wrappedBlocks{ { 1, 2.0f, 62.0f } };
        const auto initAnchor = st.captureScrollAnchor({});
        st.reconcileFeedScroll(wrappedBlocks, /*newTotalFeedHeightDip=*/68.0f, bodyH, initAnchor, /*snapImmediate=*/true);
        EXPECT_TRUE(std::fabs(st.scrollY - (-142.0f)) < 0.01f);
        EXPECT_TRUE(std::fabs(st.targetScrollY - (-142.0f)) < 0.01f);

        // Segment unwraps from 62 DIP -> 40 DIP (`maxScrollY` drops from -142 -> -164 DIP)
        const auto preShrinkAnchor = st.captureScrollAnchor(wrappedBlocks);
        std::vector<ui::CaptionFeedBlockMetric> unwrappedBlocks{ { 1, 2.0f, 40.0f } };
        st.reconcileFeedScroll(unwrappedBlocks, /*newTotalFeedHeightDip=*/46.0f, bodyH, preShrinkAnchor, /*snapImmediate=*/false);

        // Frame 0 MUST hold `-142.0f` (zero downward teleport!) and target `-164.0f` smoothly
        EXPECT_TRUE(std::fabs(st.scrollY - (-142.0f)) < 0.01f);
        EXPECT_TRUE(std::fabs(st.targetScrollY - (-164.0f)) < 0.01f);
        EXPECT_TRUE(st.isScrollMoving());

        bool sawSubpixelWhileMoving = false;
        float prevY = st.scrollY;
        for (int f = 0; f < 120 && st.isScrollMoving(); ++f) {
            st.stepScroll(1.0f / 120.0f);
            EXPECT_TRUE(st.scrollY <= prevY + 0.001f); // Strictly monotonic glide
            prevY = st.scrollY;
            if (st.isScrollMoving()) {
                const float eff = st.effectiveScrollY(1.0f);
                if (std::fabs(eff - std::round(eff)) > 0.02f) {
                    sawSubpixelWhileMoving = true;
                }
            }
        }
        EXPECT_TRUE(sawSubpixelWhileMoving);
        EXPECT_TRUE(!st.isScrollMoving());
        EXPECT_TRUE(std::fabs(st.scrollY - (-164.0f)) < 0.01f);
        // At rest (`!isScrollMoving()`), `effectiveScrollY` snaps cleanly to device pixel grid
        st.scrollY = st.targetScrollY = -164.37f;
        EXPECT_TRUE(!st.isScrollMoving());
        EXPECT_TRUE(std::fabs(st.effectiveScrollY(2.0f) - (-164.5f)) < 0.001f);
    }

    // 3) 80-segment top-of-ring eviction preserves exact viewport anchor via 2-anchor fallback
    {
        ui::CaptionPresentationState st;
        std::vector<ui::CaptionFeedBlockMetric> blocks1To80;
        float y = 2.0f;
        for (uint64_t id = 1; id <= 80; ++id) {
            blocks1To80.push_back({ id, y, 41.0f });
            y += 50.0f;
        }
        const float total80 = y - 5.0f;
        st.reconcileFeedScroll(blocks1To80, total80, 200.0f, st.captureScrollAnchor({}), true);

        // Case A: user scrolled mid-history reading segment #10 (`feedTopDip = 452.0f`, +14 DIP inside)
        st.pinnedToLive = false;
        st.scrollY = st.targetScrollY = 466.0f;
        const float seg10ViewportOffsetBefore = blocks1To80[9].feedTopDip - st.scrollY; // -14.0f
        const auto midAnchor = st.captureScrollAnchor(blocks1To80);

        // Segment #81 arrives, evicting #1 and shifting segments #2..#80 up by -50 DIP in feed space
        std::vector<ui::CaptionFeedBlockMetric> blocks2To81;
        y = 2.0f;
        for (uint64_t id = 2; id <= 81; ++id) {
            blocks2To81.push_back({ id, y, 41.0f });
            y += 50.0f;
        }
        st.reconcileFeedScroll(blocks2To81, y - 5.0f, 200.0f, midAnchor, false);
        const float seg10ViewportOffsetAfter = blocks2To81[8].feedTopDip - st.scrollY;
        EXPECT_TRUE(std::fabs(seg10ViewportOffsetAfter - seg10ViewportOffsetBefore) < 0.01f);

        // Case B: user scrolled near the very top inside segment #1 (`scrollY = 24.0f`), then #1 evicts
        st.reconcileFeedScroll(blocks1To80, total80, 200.0f, st.captureScrollAnchor({}), true);
        st.pinnedToLive = false;
        st.scrollY = st.targetScrollY = 24.0f;
        const auto topEvictAnchor = st.captureScrollAnchor(blocks1To80);
        EXPECT_EQ(topEvictAnchor.primarySegId, static_cast<uint64_t>(1));
        EXPECT_EQ(topEvictAnchor.fallbackSegId, static_cast<uint64_t>(2));
        st.reconcileFeedScroll(blocks2To81, y - 5.0f, 200.0f, topEvictAnchor, false);
        // Must clamp cleanly to top of surviving segment #2 (`0.0f`), never jumping +24 DIP into #2!
        EXPECT_TRUE(std::fabs(st.scrollY) < 0.01f);
        EXPECT_TRUE(std::fabs(st.targetScrollY) < 0.01f);
    }

    // 4) Grapheme-cluster-safe UTF-8 reveal & backspace (combining marks, kana dakuten, ZWJ emoji)
    //    + sub-step divergence jitter guard (`retyping` never latches before an actual erase)
    {
        // Decomposed 'e' + U+0301, Japanese 'か' + U+3099, and Woman Technologist ZWJ sequence
        const std::string richTarget =
            "Cafe\xCC\x81 \xE3\x81\x8B\xE3\x82\x99 \xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB ok";
        ui::CaptionTextAnimator::LineState ls;
        ls.target = richTarget;
        for (int f = 0; f < 240 && ls.shown != ls.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(ls, 1.0f / 240.0f, false);
            EXPECT_TRUE(!hasDanglingCombiningOrZwjTail(ls.shown, richTarget));
        }
        EXPECT_EQ(ls.shown, richTarget);

        // Diverging accent (`Cafe` + acute -> `Cafe` + grave) erases the whole `e\xCC\x81` cluster atomically
        ui::CaptionTextAnimator::LineState acc;
        acc.shown = "Cafe\xCC\x81";
        acc.target = "Cafe\xCC\x80";
        bool sawNakedBaseE = false;
        for (int f = 0; f < 120 && acc.shown != acc.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(acc, 1.0f / 120.0f, false);
            if (acc.shown == "Cafe") sawNakedBaseE = true;
        }
        EXPECT_TRUE(!sawNakedBaseE);
        EXPECT_EQ(acc.shown, std::string("Cafe\xCC\x80"));

        // Sub-step jitter: target diverges for 0.5ms (`step == 0`, 0 chars erased) then extends cleanly
        ui::CaptionTextAnimator::LineState jit;
        jit.shown = "Streaming fast";
        jit.target = "Streaming slow";
        EXPECT_TRUE(!ui::CaptionTextAnimator::advanceLine(jit, 0.0005f, false));
        EXPECT_TRUE(jit.erasing && !jit.retyping);
        jit.target = "Streaming faster now";
        ui::CaptionTextAnimator::advanceLine(jit, 1.0f / 60.0f, false);
        EXPECT_TRUE(!jit.erasing && !jit.retyping);
    }

    // 5) Feed-space `SplitCarryTransfer` tracking, smooth context-focus dimming, & dip-free glass morph
    {
        ui::CaptionTextAnimator::SplitCarryTransfer tr;
        tr.originCaptured = true;
        tr.hasFeedAnchor = true;
        tr.fromX = 310.0f;
        tr.fromViewportY = 82.0f;
        tr.fromFeedY = 182.0f; // Captured when `scrollY == 100.0f`
        tr.carriedWidthDip = 94.0f;
        tr.progress = 0.35f;

        float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
        // As `toSegId` streams additional words (`fallbackContentWidthDip` grows 94 -> 340 DIP),
        // `outDrawX` must NOT jump backward mid-glide; and scrolling `100 -> 120` shifts originY by -20 DIP.
        tr.resolveGlideOrigin(18.0f, 86.0f, 640.0f, /*currentScrollY=*/100.0f, 94.0f, x1, y1);
        tr.resolveGlideOrigin(18.0f, 86.0f, 640.0f, /*currentScrollY=*/120.0f, 340.0f, x2, y2);
        EXPECT_TRUE(std::fabs(x1 - x2) < 0.001f);
        EXPECT_TRUE(y2 < y1 - 5.0f);

        // Smooth context-focus dimming when segment 2 pushes segment 1 out of the primary slot
        ui::CaptionPresentationState st;
        CaptionViewSnapshot s1;
        s1.active = true;
        s1.segments.push_back(CaptionSegment{ 1, "First active line.", "", false, false, 100 });
        st.resetForShow(s1, /*initialTransparent=*/false, 1000, 2400);
        st.mouseInside = true;
        EXPECT_TRUE(std::fabs(st.textAnim.segmentFocusFactor(1, true, false) - 1.0f) < 0.001f);

        CaptionViewSnapshot s2 = s1;
        s2.segments.push_back(CaptionSegment{ 2, "New live tail line", "", true, false, 200 });
        EXPECT_TRUE(st.receiveSnapshot(s2));
        // Frame 0 right after seg 2 starts: seg 1 is still near 1.0 focus (no 1-frame snap to 0.0!)
        const float f0 = st.textAnim.segmentFocusFactor(1, false, false);
        EXPECT_TRUE(f0 > 0.95f);
        st.textAnim.tick(0.08f, true);
        const float fMid = st.textAnim.segmentFocusFactor(1, false, false);
        EXPECT_TRUE(fMid > 0.15f && fMid < 0.85f);
        for (int i = 0; i < 40; ++i) st.textAnim.tick(1.0f / 60.0f, true);
        EXPECT_TRUE(st.textAnim.segmentFocusFactor(1, false, false) < 0.02f);

        // Hover-lookup freeze queues incoming snapshots and flushes cleanly on unfreeze
        st.setHoverFreeze(true, /*outThawedSnapshot=*/s2.paused);
        CaptionViewSnapshot s3 = s2;
        s3.segments.push_back(CaptionSegment{ 3, "Held while frozen", "", true, false, 300 });
        EXPECT_TRUE(!st.receiveSnapshot(s3));
        EXPECT_EQ(st.displayedSnapshot.segments.size(), static_cast<size_t>(2));
        bool thawed = false;
        EXPECT_TRUE(st.setHoverFreeze(false, thawed) && thawed);
        EXPECT_EQ(st.displayedSnapshot.segments.size(), static_cast<size_t>(3));

        // Dip-free Solid Card -> Frosted Glass morph while hovered (`max(backdropMix, glassMix) == 1.0f`)
        EXPECT_TRUE(st.setTransparent(true));
        for (int i = 0; i < 30; ++i) {
            bool ch = false, vd = false;
            st.stepChromeAndMeter(1.0f / 60.0f, 2000 + static_cast<uint64_t>(i * 16), false, 0.0f, ch, vd);
            EXPECT_TRUE(std::max(st.backdropMix, st.glassMix) >= 0.99f);
        }

        // Shared 8-way resize grip hit-test, minimize/close button layout, & DPI-scaled min/max drag rect clamping
        const auto labelsEn = ui::buildCaptionToolbarLabels(UiLang::En, false, AudioCaptureSource::System);
        const auto measEn = ui::estimateCaptionToolbarMeasure(labelsEn);
        for (float wDip : { ui::kCaptionDefaultWidthDip, ui::kCaptionMinWidthDip }) {
            const auto ch = ui::computeCaptionChromeLayout(wDip, ui::kCaptionDefaultHeightDip, 17, false, false, measEn);
            EXPECT_TRUE(!ch.minimizeBtnDip.empty() && !ch.closeBtnDip.empty());
            EXPECT_TRUE(ch.minimizeBtnDip.right < ch.closeBtnDip.left);
            EXPECT_TRUE((ch.closeBtnDip.left - ch.minimizeBtnDip.right) <= 6.0f);
            EXPECT_TRUE(std::fabs(ch.minimizeBtnDip.top - ch.closeBtnDip.top) < 0.01f);
            EXPECT_TRUE(std::fabs(ch.minimizeBtnDip.bottom - ch.closeBtnDip.bottom) < 0.01f);
            EXPECT_TRUE(ch.meterSlotDip.right < ch.sourceSystemDip.left);
            EXPECT_TRUE(ch.sourceSystemDip.right < ch.sourceMicDip.left);
            EXPECT_TRUE(ch.sourceMicDip.right < ch.modeTrackDip.left);
            EXPECT_TRUE(ch.modeTrackDip.right < ch.minimizeBtnDip.left);

            const float minCx = (ch.minimizeBtnDip.left + ch.minimizeBtnDip.right) * 0.5f;
            const float minCy = (ch.minimizeBtnDip.top + ch.minimizeBtnDip.bottom) * 0.5f;
            const float clsCx = (ch.closeBtnDip.left + ch.closeBtnDip.right) * 0.5f;
            const float clsCy = (ch.closeBtnDip.top + ch.closeBtnDip.bottom) * 0.5f;
            EXPECT_TRUE(ui::hitTestCaptionControls(ch, minCx, minCy, false, true) == ui::CaptionControlHit::MinimizeButton);
            EXPECT_TRUE(ui::hitTestCaptionControls(ch, clsCx, clsCy, false, true) == ui::CaptionControlHit::CloseButton);
            EXPECT_TRUE(ui::hitTestCaptionControls(ch, minCx, minCy, false, false) == ui::CaptionControlHit::None);
            EXPECT_TRUE(ui::hitTestCaptionControls(ch, minCx, minCy, true, true) == ui::CaptionControlHit::None);
        }

        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(2.0f, 2.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeTL);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(678.0f, 154.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeBR);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(678.0f, 80.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeR);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(2.0f, 2.0f, 680.0f, 156.0f, true) == ui::CaptionDragKind::None);
        const RectI start200{ 200, 200, 1560, 512 }; // 680x156 DIP @ 200% DPI
        const RectI clampedMin = ui::computeCaptionDraggedRect(ui::CaptionDragKind::ResizeR, start200, -2000, 0, 2.0f);
        EXPECT_EQ(clampedMin.width(), static_cast<int>(ui::kCaptionMinWidthDip * 2.0f));
    }

    // 6) Uncapped native high-refresh-rate (240 Hz & 500 Hz) wall-clock convergence,
    //    event-driven 0 Hz idle sleep, zero-latency wakeup, and restart lock-reset
    {
        auto simulateScrollAfter250Ms = [](int hz) -> float {
            ui::CaptionPresentationState s;
            s.scrollY = 0.0f;
            s.targetScrollY = 120.0f;
            const float dt = 1.0f / static_cast<float>(hz);
            const int frames = hz / 4; // 250 ms
            for (int f = 0; f < frames; ++f) s.stepScroll(dt);
            return s.scrollY;
        };
        const float y60  = simulateScrollAfter250Ms(60);
        const float y240 = simulateScrollAfter250Ms(240);
        const float y500 = simulateScrollAfter250Ms(500);
        EXPECT_TRUE(std::fabs(y60 - y240) < 0.05f);
        EXPECT_TRUE(std::fabs(y240 - y500) < 0.05f);

        // Event-driven caret lifecycle: smooth 240 Hz fade-in -> 0 Hz steady rest -> one-shot hold expiry -> smooth 240 Hz fade-out
        ui::CaptionTextAnimator anim240;
        std::vector<CaptionSegment> segs{ CaptionSegment{ 1, "Hi", "", true, false, 100 } };
        anim240.syncFromSegments(segs, /*snapImmediate=*/false);
        EXPECT_TRUE(anim240.needsContinuousVSync(true));
        int fadeInDirty = 0;
        for (int f = 0; f < 160 && anim240.needsContinuousVSync(true); ++f) {
            bool vd = false;
            anim240.tick(1.0f / 240.0f, /*sessionLiveUnpaused=*/true, &vd);
            if (vd) ++fadeInDirty;
        }
        EXPECT_TRUE(fadeInDirty >= 10);
        EXPECT_TRUE(anim240.sourceCursor().alpha >= 0.99f);
        EXPECT_TRUE(!anim240.needsContinuousVSync(true)); // Sleeps at 0 Hz while waiting between words

        int restDirtyFrames = 0;
        for (int f = 0; f < 60; ++f) {
            bool vd = false;
            anim240.tick(1.0f / 240.0f, true, &vd);
            if (vd) ++restDirtyFrames;
        }
        EXPECT_EQ(restDirtyFrames, 0);

        segs[0].streaming = false;
        anim240.syncFromSegments(segs, false);
        EXPECT_TRUE(!anim240.needsContinuousVSync(true));
        EXPECT_TRUE(anim240.hasPendingCursorHold(true));
        anim240.expireCursorHolds();
        EXPECT_TRUE(anim240.needsContinuousVSync(true));

        int fadeOutDirty = 0;
        for (int f = 0; f < 300 && anim240.needsContinuousVSync(true); ++f) {
            bool vd = false;
            anim240.tick(1.0f / 240.0f, true, &vd);
            if (vd) ++fadeOutDirty;
        }
        EXPECT_TRUE(fadeOutDirty >= 15);
        EXPECT_TRUE(anim240.sourceCursor().alpha <= 0.001f);
        EXPECT_TRUE(!anim240.hasActiveMotion(true));
        bool idleDirty = false;
        EXPECT_TRUE(!anim240.tick(1.0f / 240.0f, true, &idleDirty));
        EXPECT_TRUE(!idleDirty);

        // Non-visual metadata filtering + zero-latency wakeup when caught-up streaming resumes
        ui::CaptionPresentationState ps;
        CaptionViewSnapshot baseSnap;
        baseSnap.active = true;
        baseSnap.segments.push_back(CaptionSegment{ 1, "Hello ", "", true, false, 100 });
        ps.resetForShow(baseSnap, /*initialTransparent=*/true, 1000, 0);
        ps.snapAllAnimations();

        CaptionViewSnapshot metaOnly = baseSnap;
        metaOnly.hearingSpeech = true;
        metaOnly.meterLevel = 0.85f;
        bool immMeta = true;
        EXPECT_TRUE(!ps.receiveSnapshot(metaOnly, &immMeta));
        EXPECT_TRUE(!immMeta);

        CaptionViewSnapshot extSnap = baseSnap;
        extSnap.segments[0].original = "Hello world";
        bool immExt = true;
        EXPECT_TRUE(ps.receiveSnapshot(extSnap, &immExt));
        EXPECT_TRUE(!immExt); // Queued future typing without redundant immediate layout rebuild
        EXPECT_TRUE(ps.textAnim.needsContinuousVSync(true));
        bool firstTickDirty = false;
        EXPECT_TRUE(ps.textAnim.tick(1.0f / 240.0f, true, &firstTickDirty)); // Immediate first-VBlank reveal!
        EXPECT_TRUE(firstTickDirty);
        EXPECT_EQ(ps.textAnim.displayedOriginal(extSnap.segments[0]), std::string("Hello w"));

        // Idle audio meter: zero work when hidden in unhovered Transparent Mode, updates only on change in Normal Mode
        EXPECT_TRUE(!ps.isMeterVisible());
        EXPECT_TRUE(!ps.stepIdleMeter(0.07f, 0.9f));
        ps.setTransparent(false);
        ps.snapAllAnimations();
        EXPECT_TRUE(ps.isMeterVisible());
        EXPECT_TRUE(ps.stepIdleMeter(0.07f, 0.8f));
        for (int i = 0; i < 60; ++i) ps.stepIdleMeter(0.07f, 0.0f);
        EXPECT_TRUE(!ps.stepIdleMeter(0.07f, 0.0f));

        // Restarting a stopped session must never reopen stuck click-through
        ps.locked = true;
        ps.resetForHide();
        EXPECT_TRUE(!ps.locked);
    }

    // 7) Minimal-diff in-place auto-correction: only differing spans are erased/inserted,
    //    never wiping unchanged text after the edit (including simultaneous tail streaming),
    //    and `caretUtf8Byte` tracks the exact in-place edit point!
    {
        // 7a) Chinese 1-char mid-sentence fix ("他门今天下午三点要开会" -> "他们今天下午三点要开会")
        ui::CaptionTextAnimator::LineState zhMid;
        zhMid.shown  = "\xE4\xBB\x96\xE9\x97\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80\xE4\xBC\x9A";
        zhMid.target = "\xE4\xBB\x96\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80\xE4\xBC\x9A";
        const std::string zhTail = "\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80\xE4\xBC\x9A";
        bool sawInPlaceCaret = false;
        bool sawOnlyWrongCharRemoved = false;
        for (int f = 0; f < 120 && zhMid.shown != zhMid.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(zhMid, 1.0f / 60.0f, false);
            // Unchanged suffix after "门" must NEVER disappear on any animation frame!
            EXPECT_TRUE(zhMid.shown.find(zhTail) != std::string::npos);
            if (zhMid.shown == std::string("\xE4\xBB\x96") + zhTail) sawOnlyWrongCharRemoved = true;
            if (zhMid.caretUtf8Byte != std::string::npos && zhMid.caretUtf8Byte <= 6u) sawInPlaceCaret = true;
        }
        EXPECT_EQ(zhMid.shown, zhMid.target);
        EXPECT_TRUE(sawOnlyWrongCharRemoved);
        EXPECT_TRUE(sawInPlaceCaret);
        EXPECT_EQ(zhMid.caretUtf8Byte, std::string::npos);

        // 7b) Simultaneous Chinese mid-sentence fix + tail append ("他门今天下午三点要开" -> "他们今天下午三点要开会讨论")
        ui::CaptionTextAnimator::LineState zhSimul;
        zhSimul.shown  = "\xE4\xBB\x96\xE9\x97\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80";
        zhSimul.target = "\xE4\xBB\x96\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80\xE4\xBC\x9A\xE8\xAE\xA8\xE8\xAE\xBA";
        const std::string zhAnchor = "\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80";
        for (int f = 0; f < 160 && zhSimul.shown != zhSimul.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(zhSimul, 1.0f / 60.0f, false);
            EXPECT_TRUE(zhSimul.shown.find(zhAnchor) != std::string::npos);
        }
        EXPECT_EQ(zhSimul.shown, zhSimul.target);
        EXPECT_EQ(zhSimul.caretUtf8Byte, std::string::npos);

        // 7c) Pure mid-line Chinese punctuation insertion: ZERO characters erased!
        ui::CaptionTextAnimator::LineState zhIns;
        zhIns.shown  = "\xE6\x88\x91\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x8E\xBB\xE5\x8C\x97\xE4\xBA\xAC\xE5\xBC\x80\xE4\xBC\x9A";
        zhIns.target = "\xE6\x88\x91\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x8E\xBB\xE5\x8C\x97\xE4\xBA\xAC\xEF\xBC\x8C\xE5\xBC\x80\xE4\xBC\x9A";
        bool sawEraseOnPureInsert = false;
        for (int f = 0; f < 80 && zhIns.shown != zhIns.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(zhIns, 1.0f / 60.0f, false);
            if (zhIns.erasing) sawEraseOnPureInsert = true;
            EXPECT_TRUE(zhIns.shown.find("\xE5\xBC\x80\xE4\xBC\x9A") != std::string::npos);
        }
        EXPECT_TRUE(!sawEraseOnPureInsert);
        EXPECT_EQ(zhIns.shown, zhIns.target);

        // 7d) Multiple disjoint Chinese edits keep unchanged middle & tail intact on every frame
        ui::CaptionTextAnimator::LineState zhMulti;
        zhMulti.shown  = "\xE6\x88\x91\xE9\x97\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x8E\xBB\xE4\xB8\x8A\xE5\xAE\xB3\xE5\xBC\x80\xE4\xBC\x9A";
        zhMulti.target = "\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x8E\xBB\xE4\xB8\x8A\xE6\xB5\xB7\xE5\xBC\x80\xE4\xBC\x9A";
        for (int f = 0; f < 160 && zhMulti.shown != zhMulti.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(zhMulti, 1.0f / 60.0f, false);
            EXPECT_TRUE(zhMulti.shown.find("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x8E\xBB\xE4\xB8\x8A") != std::string::npos);
            EXPECT_TRUE(zhMulti.shown.find("\xE5\xBC\x80\xE4\xBC\x9A") != std::string::npos);
        }
        EXPECT_EQ(zhMulti.shown, zhMulti.target);

        // 7e) English mid-sentence word correction + tail streaming keeps " for speech" intact on every frame!
        ui::CaptionTextAnimator::LineState enSimul;
        enSimul.shown  = "We built a new role for speech";
        enSimul.target = "We built a neural network for speech recognition";
        for (int f = 0; f < 180 && enSimul.shown != enSimul.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(enSimul, 1.0f / 60.0f, false);
            EXPECT_TRUE(enSimul.shown.find(" for speech") != std::string::npos);
        }
        EXPECT_EQ(enSimul.shown, enSimul.target);

        // 7f) FocusCursorState exposes mid-line caret byte during active correction and resets to npos afterward
        ui::CaptionTextAnimator animCaret;
        std::vector<CaptionSegment> cSegs{ CaptionSegment{ 1, zhMid.target, "", true, false, 100 } };
        cSegs[0].original = "\xE4\xBB\x96\xE9\x97\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80\xE4\xBC\x9A";
        animCaret.syncFromSegments(cSegs, /*snapImmediate=*/true);
        cSegs[0].original = zhMid.target;
        animCaret.syncFromSegments(cSegs, /*snapImmediate=*/false);
        bool cursorTrackedMidLine = false;
        for (int f = 0; f < 120; ++f) {
            animCaret.tick(1.0f / 60.0f, true);
            if (animCaret.sourceCursor().correcting &&
                animCaret.sourceCursor().caretUtf8Byte != std::string::npos &&
                animCaret.sourceCursor().caretUtf8Byte < zhMid.target.size()) {
                cursorTrackedMidLine = true;
            }
            if (animCaret.displayedOriginal(cSegs[0]) == zhMid.target) break;
        }
        EXPECT_TRUE(cursorTrackedMidLine);
        EXPECT_EQ(animCaret.sourceCursor().caretUtf8Byte, std::string::npos);

        // 7g) When focus dimming is inactive (tallFeedMode / transparent mode), appending a new tail
        //     segment must NOT report hasActiveVisualTransition(false) or dirty frames via invisible focus decay!
        ui::CaptionTextAnimator noFocusAnim;
        std::vector<CaptionSegment> nfSegs{ CaptionSegment{ 1, "First sentence.", "", false, false, 100 } };
        noFocusAnim.syncFromSegments(nfSegs, /*snapImmediate=*/true);
        nfSegs.push_back(CaptionSegment{ 2, "Second sentence.", "", false, false, 200 });
        noFocusAnim.syncFromSegments(nfSegs, /*snapImmediate=*/false);
        // When focusDimEnabled=true (compact non-transparent mode), focus transition IS active
        EXPECT_TRUE(noFocusAnim.hasActiveVisualTransition(/*focusDimEnabled=*/true));
        // When focusDimEnabled=false (tallFeedMode or transparent mode), focus transition MUST NOT spin 60Hz VSync!
        EXPECT_TRUE(!noFocusAnim.hasActiveVisualTransition(/*focusDimEnabled=*/false));
        for (int f = 0; f < 80; ++f) noFocusAnim.tick(1.0f / 30.0f, true, nullptr, /*focusDimEnabled=*/false);
        bool afterSnapDirty = false;
        noFocusAnim.tick(1.0f / 30.0f, true, &afterSnapDirty, /*focusDimEnabled=*/false);
        EXPECT_TRUE(!afterSnapDirty);
        EXPECT_TRUE(!noFocusAnim.needsContinuousVSync(true, /*focusDimEnabled=*/false));

        // 7h) Split-carry snaps frozen parent translation cleanly (zero backwards Chinese deletion animation!)
        //     and large multi-clause translation rewrites snap immediately instead of playing slow deletion sweeps.
        ui::CaptionTextAnimator splitAnim;
        std::vector<CaptionSegment> preSplit{
            CaptionSegment{
                1,
                "First complete sentence. Second sentence already streaming",
                "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xAE\x8C\xE6\x95\xB4\xE7\x9A\x84\xE8\xAF\x9D\xE3\x80\x82"
                "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE8\xAF\x9D\xE5\xB7\xB2\xE7\xBB\x8F\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB5\x81\xE5\xBC\x8F\xE8\xBE\x93\xE5\x87\xBA\xE4\xBA\x86",
                true, false, 100
            }
        };
        splitAnim.syncFromSegments(preSplit, /*snapImmediate=*/true);

        std::vector<CaptionSegment> postSplit{
            CaptionSegment{
                1,
                "First complete sentence.",
                "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xAE\x8C\xE6\x95\xB4\xE7\x9A\x84\xE8\xAF\x9D\xE3\x80\x82",
                false, false, 200
            },
            CaptionSegment{
                2,
                "Second sentence already streaming",
                "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE8\xAF\x9D\xE5\xB7\xB2\xE7\xBB\x8F\xE5\xBC\x80\xE5\xA7\x8B",
                true, false, 200
            }
        };
        splitAnim.syncFromSegments(postSplit, /*snapImmediate=*/false);
        EXPECT_EQ(splitAnim.displayedTranslation(postSplit[0]), postSplit[0].translation);
        EXPECT_TRUE(!splitAnim.isSegmentCorrecting(1, /*isTranslation=*/true));
        EXPECT_TRUE(!splitAnim.isSegmentCorrecting(1, /*isTranslation=*/false));

        // Large CJK translation rewrite (>10 chars erased) snaps immediately on tick 1 with zero backspace sweep
        ui::CaptionTextAnimator::LineState bigTrans;
        bigTrans.shown =
            "\xE6\x8C\x89\xE7\x90\x86\xE8\xAF\xB4\xE5\xBA\x94\xE8\xAF\xA5\xE6\x98\xAF\xE5\x8A\xA3\xE5\x8A\xBF\xE7\x8C\xAA\xE6\x8C\x89\xE4\xBA\x86\xE6\x9D\xA0\xE6\x9D\x86\xE8\x80\x8C\xE4\xBC\x98\xE5\x8A\xBF\xE7\x8C\xAA\xE6\x8B\xBF\xE5\x88\xB0\xE4\xBA\x86\xE9\xA3\x9F\xE7\x89\xA9";
        bigTrans.target =
            "\xE6\x8C\x89\xE7\x90\x86\xE8\xAF\xB4\xE5\xBA\x94\xE8\xAF\xA5\xE6\x98\xAF\xE5\x8A\xA3\xE5\x8A\xBF\xE7\x8C\xAA\xE3\x80\x82";
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(bigTrans, 1.0f / 60.0f, /*isTranslation=*/true));
        EXPECT_EQ(bigTrans.shown, bigTrans.target);
        EXPECT_TRUE(!bigTrans.erasing && !bigTrans.retyping);
    }
}
