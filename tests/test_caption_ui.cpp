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

    // 4) Grapheme-cluster-safe UTF-8 reveal & calm single-frame in-place updates (combining marks, kana dakuten, ZWJ emoji)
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

        // Diverging accent (`Cafe` + acute -> `Cafe` + grave) updates cleanly in-place without exposing naked `"Cafe"`
        ui::CaptionTextAnimator::LineState acc;
        acc.shown = "Cafe\xCC\x81";
        acc.target = "Cafe\xCC\x80";
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(acc, 1.0f / 120.0f, false));
        EXPECT_EQ(acc.shown, std::string("Cafe\xCC\x80"));

        // Spaced script reveals word-atomically (never wraps mid-word at right margin!)
        ui::CaptionTextAnimator::LineState wordLine;
        wordLine.target = "Streaming smoothly today";
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(wordLine, 0.0f, false));
        EXPECT_EQ(wordLine.shown, std::string("Streaming"));
        wordLine.budget = 1.0;
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(wordLine, 1.0f / 120.0f, false));
        EXPECT_EQ(wordLine.shown, std::string("Streaming smoothly"));
    }

    // 5) Bottom-edge wrap lag clamp, smooth context-focus dimming, hover-freeze & dip-free glass morph
    {
        // Zero Frame-0 jump on normal line wraps (+30 DIP) & splits (+58 DIP), with bounded burst ceiling:
        ui::CaptionPresentationState growSt;
        std::vector<ui::CaptionFeedBlockMetric> b1{ { 1, 2.0f, 180.0f } };
        growSt.reconcileFeedScroll(b1, 186.0f, 180.0f, growSt.captureScrollAnchor({}), true);
        EXPECT_TRUE(std::fabs(growSt.scrollY - 6.0f) < 0.01f);
        const auto ancBeforeWrap = growSt.captureScrollAnchor(b1);
        std::vector<ui::CaptionFeedBlockMetric> b2{ { 1, 2.0f, 210.0f } };
        growSt.reconcileFeedScroll(b2, 216.0f, 180.0f, ancBeforeWrap, false);
        // Frame 0 MUST hold 6.0f (0.0 DIP teleport!) and glide smoothly upward to targetScrollY = 36.0f!
        EXPECT_TRUE(std::fabs(growSt.scrollY - 6.0f) < 0.01f);
        EXPECT_TRUE(std::fabs(growSt.targetScrollY - 36.0f) < 0.01f);
        EXPECT_TRUE(growSt.isScrollMoving());
        float prevGrowY = growSt.scrollY;
        for (int f = 0; f < 60 && growSt.isScrollMoving(); ++f) {
            growSt.stepScroll(1.0f / 60.0f);
            EXPECT_TRUE(growSt.scrollY >= prevGrowY - 0.001f);
            prevGrowY = growSt.scrollY;
        }
        EXPECT_TRUE(!growSt.isScrollMoving());
        EXPECT_TRUE(std::fabs(growSt.scrollY - 36.0f) < 0.01f);

        // Massive multi-paragraph burst (+300 DIP) clamps lag to `max(84, bodyH * 0.72)` = 129.6 DIP
        const auto ancBeforeBurst = growSt.captureScrollAnchor(b2);
        std::vector<ui::CaptionFeedBlockMetric> bBurst{ { 1, 2.0f, 510.0f } };
        growSt.reconcileFeedScroll(bBurst, 516.0f, 180.0f, ancBeforeBurst, false);
        EXPECT_TRUE(growSt.targetScrollY - growSt.scrollY <= 130.0f);
        EXPECT_TRUE(growSt.isScrollMoving());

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
        EXPECT_TRUE(ps.textAnim.tick(1.0f / 240.0f, true, &firstTickDirty)); // Immediate word-atomic first-VBlank reveal!
        EXPECT_TRUE(firstTickDirty);
        EXPECT_EQ(ps.textAnim.displayedOriginal(extSnap.segments[0]), std::string("Hello world"));

        // Idle audio meter: zero work when hidden in unhovered Transparent Mode, updates only on change in Normal Mode
        EXPECT_TRUE(!ps.isMeterVisible());
        EXPECT_TRUE(!ps.stepIdleMeter(0.07f, 0.9f));
        ps.setTransparent(false);
        ps.snapAllAnimations();
        EXPECT_TRUE(ps.isMeterVisible());
        EXPECT_TRUE(ps.stepIdleMeter(0.07f, 0.8f));
        for (int i = 0; i < 60; ++i) ps.stepIdleMeter(0.07f, 0.0f);
        EXPECT_TRUE(!ps.stepIdleMeter(0.07f, 0.0f));

        // Normal mode Always on Top toggle + Transparent mode default Always on Top & lock auto-clear on exit
        {
            ui::CaptionPresentationState modeSt;
            modeSt.resetForShow(baseSnap, /*initialTransparent=*/false, 1000, 0, /*initialAlwaysOnTop=*/false);
            EXPECT_TRUE(!modeSt.shouldKeepTopmost());
            EXPECT_TRUE(modeSt.setAlwaysOnTop(true));
            EXPECT_TRUE(modeSt.shouldKeepTopmost());
            EXPECT_TRUE(modeSt.setAlwaysOnTop(false));
            EXPECT_TRUE(!modeSt.shouldKeepTopmost());

            EXPECT_TRUE(modeSt.setTransparent(true));
            EXPECT_TRUE(modeSt.shouldKeepTopmost()); // Transparent mode is always on top by default
            modeSt.locked = true;
            EXPECT_TRUE(modeSt.setTransparent(false));
            EXPECT_TRUE(!modeSt.locked);             // Leaving Transparent mode clears click-through lock
            EXPECT_TRUE(!modeSt.shouldKeepTopmost()); // Restores Normal mode's non-topmost state

            modeSt.setAlwaysOnTop(true);
            modeSt.setTransparent(true);
            EXPECT_TRUE(modeSt.shouldKeepTopmost());
            modeSt.setTransparent(false);
            EXPECT_TRUE(modeSt.shouldKeepTopmost()); // Restores Normal mode's pinned Always on Top state
        }

        // Restarting a stopped session must never reopen stuck click-through
        ps.locked = true;
        ps.resetForHide();
        EXPECT_TRUE(!ps.locked);
    }

    // 7) Calm single-frame in-place updates (zero backspace jitter), split & merge_prev carry continuity,
    //    display-mode-filtered animation (zero hidden-track VSync), and zero stuck green caret!
    {
        // 7a) Chinese 1-char mid-sentence fix updates cleanly in-place on Frame 1 (zero backspace jitter!)
        ui::CaptionTextAnimator::LineState zhMid;
        zhMid.shown  = "\xE4\xBB\x96\xE9\x97\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80\xE4\xBC\x9A";
        zhMid.target = "\xE4\xBB\x96\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80\xE4\xBC\x9A";
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(zhMid, 1.0f / 60.0f, false));
        EXPECT_EQ(zhMid.shown, zhMid.target);

        // 7b) Simultaneous early fix + substantial tail append: replaces already-shown span in-place on Frame 1,
        //     then reveals the newly appended tail smoothly without ever dropping the unchanged middle!
        ui::CaptionTextAnimator::LineState zhSimul;
        zhSimul.shown  = "\xE4\xBB\x96\xE9\x97\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80";
        zhSimul.target = "\xE4\xBB\x96\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80\xE4\xBC\x9A\xE8\xAE\xA8\xE8\xAE\xBA\xE9\xA1\xB9\xE7\x9B\xAE";
        const std::string zhAnchor = "\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9\xE8\xA6\x81\xE5\xBC\x80";
        for (int f = 0; f < 160 && zhSimul.shown != zhSimul.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(zhSimul, 1.0f / 60.0f, false);
            EXPECT_TRUE(zhSimul.shown.find(zhAnchor) != std::string::npos);
        }
        EXPECT_EQ(zhSimul.shown, zhSimul.target);

        // 7c) English early word fix + tail streaming snaps edited prefix cleanly and reveals new words atomically
        ui::CaptionTextAnimator::LineState enSimul;
        enSimul.shown  = "We built a new role for speech";
        enSimul.target = "We built a neural network for speech recognition today";
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(enSimul, 1.0f / 60.0f, false));
        EXPECT_TRUE(enSimul.shown.find("neural network") != std::string::npos);
        for (int f = 0; f < 60 && enSimul.shown != enSimul.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(enSimul, 1.0f / 60.0f, false);
        }
        EXPECT_EQ(enSimul.shown, enSimul.target);

        // 7d) Display-mode-aware animation:
        //     - TranslationOnly snaps hidden `orig` silently (0 VSync spin for hidden track!)
        //     - TranslationOnly + sameLanguage animates `orig` & reports `isLineAnimating(id, true) == true`!
        //     - OriginalOnly snaps hidden `trans` silently!
        {
            ui::CaptionTextAnimator modeAnim;
            std::vector<CaptionSegment> foreignSegs{ CaptionSegment{ 1, "Hello everyone streaming fast", "", true, false, 100 } };
            modeAnim.syncFromSegments(foreignSegs, false, CaptionDisplayMode::TranslationOnly);
            EXPECT_EQ(modeAnim.displayedOriginal(foreignSegs[0]), foreignSegs[0].original);
            EXPECT_TRUE(!modeAnim.hasActiveTyping());
            EXPECT_EQ(modeAnim.sourceCursor().segId, static_cast<uint64_t>(0));

            CaptionSegment sameSeg;
            sameSeg.id = 2;
            sameSeg.original = "Hello everyone streaming fast";
            sameSeg.streaming = true;
            sameSeg.updatedAtMs = 200;
            sameSeg.sameLanguage = true;
            std::vector<CaptionSegment> sameSegs{ sameSeg };
            modeAnim.syncFromSegments(sameSegs, false, CaptionDisplayMode::TranslationOnly);
            EXPECT_TRUE(modeAnim.isLineAnimating(2, /*isTranslation=*/true));
            EXPECT_EQ(modeAnim.sourceCursor().segId, static_cast<uint64_t>(2));

            ui::CaptionTextAnimator origOnlyAnim;
            std::vector<CaptionSegment> biSegs{ CaptionSegment{ 3, "Done.", "\xE5\xAE\x8C\xE6\x88\x90\xE4\xBA\x86\xE3\x80\x82", false, false, 300 } };
            origOnlyAnim.syncFromSegments(biSegs, false, CaptionDisplayMode::OriginalOnly);
            EXPECT_EQ(origOnlyAnim.displayedTranslation(biSegs[0]), biSegs[0].translation);
            EXPECT_EQ(origOnlyAnim.translationCursor().segId, static_cast<uint64_t>(0));
        }

        // 7e) No stuck green `transCursor_` on previous finalized segment when a new live tail starts!
        {
            ui::CaptionTextAnimator curAnim;
            std::vector<CaptionSegment> segs{
                CaptionSegment{ 1, "First sentence.", "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE3\x80\x82", false, false, 100 },
                CaptionSegment{ 2, "Second live tail", "", true, false, 200 }
            };
            curAnim.syncFromSegments(segs, /*snapImmediate=*/true, CaptionDisplayMode::Bilingual);
            EXPECT_TRUE(curAnim.sourceCursor().alpha >= 0.99f);
            EXPECT_EQ(curAnim.sourceCursor().segId, static_cast<uint64_t>(2));
            EXPECT_TRUE(curAnim.translationCursor().alpha <= 0.01f); // Must NOT stay stuck on finalized seg 1!
        }

        // 7f) When focus dimming is inactive (tallFeedMode / transparent mode), appending a new tail
        //     segment must NOT report hasActiveVisualTransition(false) or dirty frames via invisible focus decay!
        ui::CaptionTextAnimator noFocusAnim;
        std::vector<CaptionSegment> nfSegs{ CaptionSegment{ 1, "First sentence.", "", false, false, 100 } };
        noFocusAnim.syncFromSegments(nfSegs, /*snapImmediate=*/true);
        nfSegs.push_back(CaptionSegment{ 2, "Second sentence.", "", false, false, 200 });
        noFocusAnim.syncFromSegments(nfSegs, /*snapImmediate=*/false);
        EXPECT_TRUE(noFocusAnim.hasActiveVisualTransition(/*focusDimEnabled=*/true));
        EXPECT_TRUE(!noFocusAnim.hasActiveVisualTransition(/*focusDimEnabled=*/false));
        for (int f = 0; f < 80; ++f) noFocusAnim.tick(1.0f / 30.0f, true, nullptr, /*focusDimEnabled=*/false);
        bool afterSnapDirty = false;
        noFocusAnim.tick(1.0f / 30.0f, true, &afterSnapDirty, /*focusDimEnabled=*/false);
        EXPECT_TRUE(!afterSnapDirty);
        EXPECT_TRUE(!noFocusAnim.needsContinuousVSync(true, /*focusDimEnabled=*/false));

        // 7g) Split continuity (BOTH orig & trans) AND `merge_prev` fold continuity (zero re-type from char 0!)
        ui::CaptionTextAnimator splitAnim;
        std::vector<CaptionSegment> preSplit{
            CaptionSegment{
                1,
                "First complete sentence. Second sentence already streaming",
                "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xAE\x8C\xE6\x95\xB4\xE7\x9A\x84\xE8\xAF\x9D\xE3\x80\x82"
                "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE8\xAF\x9D\xE5\xB7\xB2\xE7\xBB\x8F\xE5\xBC\x80\xE5\xA7\x8B",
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
                "Second sentence already streaming smoothly",
                "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE8\xAF\x9D\xE5\xB7\xB2\xE7\xBB\x8F\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB5\x81\xE5\xBC\x8F\xE8\xBE\x93\xE5\x87\xBA",
                true, false, 200
            }
        };
        splitAnim.syncFromSegments(postSplit, /*snapImmediate=*/false);
        EXPECT_EQ(splitAnim.displayedOriginal(postSplit[0]), postSplit[0].original);
        EXPECT_EQ(splitAnim.displayedTranslation(postSplit[0]), postSplit[0].translation);
        EXPECT_EQ(splitAnim.displayedOriginal(postSplit[1]), std::string("Second sentence already streaming"));
        EXPECT_EQ(splitAnim.displayedTranslation(postSplit[1]),
                  std::string("\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE8\xAF\x9D\xE5\xB7\xB2\xE7\xBB\x8F\xE5\xBC\x80\xE5\xA7\x8B"));

        // `merge_prev` fold: seg 2 ("insects today") folds back into seg 1 ("He studied") ->
        // seg 1 immediately carries "insects today" as already shown (zero re-typing from char 0!)
        ui::CaptionTextAnimator mergeAnim;
        std::vector<CaptionSegment> preMerge{
            CaptionSegment{ 10, "He studied", "\xE4\xBB\x96\xE7\xA0\x94\xE7\xA9\xB6\xE4\xBA\x86", false, false, 100 },
            CaptionSegment{ 11, "insects today", "\xE6\x98\x86\xE8\x99\xAB", true, false, 200 }
        };
        mergeAnim.syncFromSegments(preMerge, /*snapImmediate=*/true);
        std::vector<CaptionSegment> postMerge{
            CaptionSegment{ 10, "He studied insects today closely",
                            "\xE4\xBB\x96\xE7\xA0\x94\xE7\xA9\xB6\xE4\xBA\x86\xE6\x98\x86\xE8\x99\xAB\xE5\xBE\x88\xE4\xB9\x85", true, false, 300 }
        };
        mergeAnim.syncFromSegments(postMerge, /*snapImmediate=*/false);
        EXPECT_EQ(mergeAnim.displayedOriginal(postMerge[0]), std::string("He studied insects today"));
        EXPECT_EQ(mergeAnim.displayedTranslation(postMerge[0]), std::string("\xE4\xBB\x96\xE7\xA0\x94\xE7\xA9\xB6\xE4\xBA\x86\xE6\x98\x86\xE8\x99\xAB"));

        // 7h) 1 -> 3 multi-child split sequential peeling + smooth middle-row focus inheritance
        {
            ui::CaptionTextAnimator multiSplitAnim;
            std::vector<CaptionSegment> pre3{
                CaptionSegment{
                    1,
                    "First thought. Second thought. Third live tail",
                    "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE3\x80\x82\xE7\xAC\xAC\xE4\xB8\x89\xE5\x8F\xA5\xE5\xBC\x80\xE5\xA7\x8B",
                    true, false, 100
                }
            };
            multiSplitAnim.syncFromSegments(pre3, /*snapImmediate=*/true);

            std::vector<CaptionSegment> post3{
                CaptionSegment{ 1, "First thought.", "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE3\x80\x82", false, false, 200 },
                CaptionSegment{ 2, "Second thought.", "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE3\x80\x82", false, false, 200 },
                CaptionSegment{ 3, "Third live tail growing", "\xE7\xAC\xAC\xE4\xB8\x89\xE5\x8F\xA5\xE5\xBC\x80\xE5\xA7\x8B\xE5\xA2\x9E\xE9\x95\xBF", true, false, 200 }
            };
            multiSplitAnim.syncFromSegments(post3, /*snapImmediate=*/false);
            EXPECT_EQ(multiSplitAnim.displayedOriginal(post3[1]), std::string("Second thought."));
            EXPECT_TRUE(multiSplitAnim.segmentFocusFactor(2, /*isTail=*/false, /*tallFeedMode=*/false) >= 0.95f);
            EXPECT_EQ(multiSplitAnim.displayedOriginal(post3[2]), std::string("Third live tail"));
            EXPECT_EQ(multiSplitAnim.displayedTranslation(post3[2]),
                      std::string("\xE7\xAC\xAC\xE4\xB8\x89\xE5\x8F\xA5\xE5\xBC\x80\xE5\xA7\x8B"));
        }

        // 7i) Period-smoothed & SOV-reordered `merge_prev` carry (zero reset to byte 0)
        {
            ui::CaptionTextAnimator sovMergeAnim;
            std::vector<CaptionSegment> preSov{
                CaptionSegment{ 20, "Because the cache.", "\xE3\x82\xAD\xE3\x83\xA3\xE3\x83\x83\xE3\x82\xB7\xE3\x83\xA5\xE3\x81\x8C\xE3\x80\x82", false, false, 100 },
                CaptionSegment{ 21, "was cold today", "\xE5\x86\xB7\xE3\x81\x9F\xE3\x81\x8B\xE3\x81\xA3\xE3\x81\x9F\xE3\x81\xAE\xE3\x81\xA7", true, false, 200 }
            };
            sovMergeAnim.syncFromSegments(preSov, /*snapImmediate=*/true);
            std::vector<CaptionSegment> postSov{
                CaptionSegment{
                    20,
                    "Because the cache was cold today now",
                    "\xE4\xBB\x8A\xE6\x97\xA5\xE3\x81\xAF\xE3\x82\xAD\xE3\x83\xA3\xE3\x83\x83\xE3\x82\xB7\xE3\x83\xA5\xE3\x81\x8C\xE5\x86\xB7\xE3\x81\x9F\xE3\x81\x8B\xE3\x81\xA3\xE3\x81\x9F\xE3\x81\xAE\xE3\x81\xA7\xE9\x81\x85\xE5\xBB\xB6",
                    true, false, 300
                }
            };
            sovMergeAnim.syncFromSegments(postSov, /*snapImmediate=*/false);
            EXPECT_EQ(sovMergeAnim.displayedOriginal(postSov[0]), std::string("Because the cache was cold today"));
            EXPECT_TRUE(sovMergeAnim.displayedTranslation(postSov[0]).size() >= preSov[0].translation.size());
        }

        // 7j) Incremental (`snapImmediate=false`) new tail segment immediately expires stale historical `transCursor_`
        {
            ui::CaptionTextAnimator staleCurAnim;
            std::vector<CaptionSegment> s1{
                CaptionSegment{ 1, "First sentence.", "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5", true, false, 100 }
            };
            staleCurAnim.syncFromSegments(s1, /*snapImmediate=*/true);
            s1[0].translation = "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xAE\x8C\xE6\x88\x90\xE3\x80\x82";
            s1[0].streaming = false;
            staleCurAnim.syncFromSegments(s1, /*snapImmediate=*/false);
            for (int f = 0; f < 10; ++f) staleCurAnim.tick(1.0f / 60.0f, true);
            EXPECT_TRUE(staleCurAnim.translationCursor().alpha > 0.5f);
            EXPECT_EQ(staleCurAnim.translationCursor().segId, static_cast<uint64_t>(1));

            // Append new streaming Segment 2 incrementally -> Segment 1's hold timer must expire immediately!
            s1.push_back(CaptionSegment{ 2, "Second utterance", "", true, false, 300 });
            staleCurAnim.syncFromSegments(s1, /*snapImmediate=*/false);
            staleCurAnim.tick(1.0f / 60.0f, true);
            EXPECT_TRUE(staleCurAnim.translationCursor().alpha < 0.99f);
        }

        // 7k) Scroll anchor `idx - 1` fallback when pinned tail folds into predecessor (`merge_prev`)
        {
            ui::CaptionPresentationState pState;
            pState.pinnedToLive = false;
            pState.scrollY = 180.0f;
            std::vector<ui::CaptionFeedBlockMetric> prevBlocks{
                { 10, 0.0f, 80.0f },
                { 11, 88.0f, 80.0f },
                { 12, 176.0f, 70.0f }
            };
            const ui::CaptionScrollAnchor anc = pState.captureScrollAnchor(prevBlocks);
            EXPECT_TRUE(anc.hadBlocks);
            EXPECT_EQ(anc.primarySegId, static_cast<uint64_t>(12));
            EXPECT_EQ(anc.fallbackSegId, static_cast<uint64_t>(11));
        }
    }

    // 8) Clear button layout, CaptionErrorState resilience, localized error banner & hit-testing
    {
        // 8a) Error classification across HTTP codes and natural messages
        EXPECT_TRUE(classifyCaptionError("HTTP 503: Model temporarily overloaded") == CaptionErrorKind::Overloaded);
        EXPECT_TRUE(classifyCaptionError("This model is currently experiencing high demand") == CaptionErrorKind::Overloaded);
        EXPECT_TRUE(classifyCaptionError("HTTP 504: Gateway timeout") == CaptionErrorKind::Overloaded);
        EXPECT_TRUE(classifyCaptionError("HTTP 429: Rate limit exceeded") == CaptionErrorKind::RateLimited);
        EXPECT_TRUE(classifyCaptionError("HTTP 401: Invalid API key") == CaptionErrorKind::AuthOrBilling);
        EXPECT_TRUE(classifyCaptionError("HTTP 402: Insufficient credits") == CaptionErrorKind::AuthOrBilling);
        EXPECT_TRUE(classifyCaptionError("HTTP 404: model_not_found") == CaptionErrorKind::ModelNotFound);
        EXPECT_TRUE(classifyCaptionError("Receive timed out") == CaptionErrorKind::NetworkTimeout);
        EXPECT_TRUE(classifyCaptionError("Anything", /*isUnconfigured=*/true) == CaptionErrorKind::Unconfigured);
        EXPECT_TRUE(classifyCaptionError("Unexpected audio driver error") == CaptionErrorKind::General);

        // 8b) CaptionErrorState: healthy ASR turns NEVER clobber a translation 503 error;
        //     translation recovery clears it; dismiss suppresses repeated identical errors until recovery
        CaptionErrorState es;
        EXPECT_TRUE(es.recordTranslation("HTTP 503: Model temporarily overloaded"));
        es.clearAsr(); // Simulates healthy ASR turn arriving while Stage-2 translation is overloaded
        CaptionViewSnapshot s503;
        s503.active = true;
        s503.displayMode = CaptionDisplayMode::Bilingual;
        es.applyToSnapshot(s503, "Listening...");
        EXPECT_TRUE(s503.isErrorStatus);
        EXPECT_TRUE(s503.errorIsTranslation);
        EXPECT_TRUE(s503.errorKind == CaptionErrorKind::Overloaded);
        EXPECT_EQ(s503.errorMessage, std::string("HTTP 503: Model temporarily overloaded"));

        // Switching to OriginalOnly hides translation error cleanly
        CaptionViewSnapshot sOrig;
        sOrig.active = true;
        sOrig.displayMode = CaptionDisplayMode::OriginalOnly;
        es.applyToSnapshot(sOrig, "Listening...");
        EXPECT_TRUE(sOrig.errorMessage.empty());
        EXPECT_TRUE(!sOrig.isErrorStatus);

        // Dismissing suppresses repeated 503s during the same outage
        EXPECT_TRUE(es.dismissActive(CaptionDisplayMode::Bilingual));
        EXPECT_TRUE(!es.recordTranslation("HTTP 503: Model temporarily overloaded"));
        CaptionViewSnapshot sDismissed;
        sDismissed.displayMode = CaptionDisplayMode::Bilingual;
        es.applyToSnapshot(sDismissed, "Listening...");
        EXPECT_TRUE(sDismissed.errorMessage.empty());

        // A different error kind (429) surfaces even after 503 was dismissed
        EXPECT_TRUE(es.recordTranslation("HTTP 429: Rate limit exceeded"));
        CaptionViewSnapshot s429;
        s429.displayMode = CaptionDisplayMode::Bilingual;
        es.applyToSnapshot(s429, "Listening...");
        EXPECT_TRUE(s429.errorKind == CaptionErrorKind::RateLimited);

        // Recovery clears error & suppression so a later 503 surfaces again
        EXPECT_TRUE(es.clearTranslation());
        EXPECT_TRUE(es.recordTranslation("HTTP 503: Model temporarily overloaded"));
        CaptionViewSnapshot sRe503;
        sRe503.displayMode = CaptionDisplayMode::Bilingual;
        es.applyToSnapshot(sRe503, "Listening...");
        EXPECT_TRUE(sRe503.errorKind == CaptionErrorKind::Overloaded);

        // Single speculative (`isFinalJob=false`) TTFB timeout does NOT flash a false-alarm error banner;
        // real persistent timeout (2nd consecutive speculative timeout OR any `isFinalJob=true` timeout) surfaces immediately!
        EXPECT_TRUE(es.clearTranslation());
        EXPECT_TRUE(!es.recordTranslation("Receive timed out [phase=server_ttfb]", /*isFinalJob=*/false));
        CaptionViewSnapshot sSpec1;
        sSpec1.displayMode = CaptionDisplayMode::Bilingual;
        es.applyToSnapshot(sSpec1, "Listening...");
        EXPECT_TRUE(sSpec1.errorMessage.empty());
        es.clearTranslation(); // Immediate next draft succeeds -> resets transient timeout streak
        EXPECT_TRUE(!es.recordTranslation("Receive timed out [phase=server_ttfb]", /*isFinalJob=*/false));
        EXPECT_TRUE(es.recordTranslation("Receive timed out [phase=server_ttfb]", /*isFinalJob=*/false));
        CaptionViewSnapshot sSpec2;
        sSpec2.displayMode = CaptionDisplayMode::Bilingual;
        es.applyToSnapshot(sSpec2, "Listening...");
        EXPECT_TRUE(sSpec2.errorKind == CaptionErrorKind::NetworkTimeout);
        EXPECT_TRUE(es.clearTranslation());
        EXPECT_TRUE(es.recordTranslation("Receive timed out [phase=server_ttfb]", /*isFinalJob=*/true));
        EXPECT_TRUE(es.recordTranslation("HTTP 503: Busy", /*isFinalJob=*/false));

        // Localized banner formatting (English & Chinese + Unconfigured hides Retry)
        const auto bannerEn = ui::buildCaptionErrorBannerContent(UiLang::En, sRe503);
        EXPECT_TRUE(bannerEn.visible && bannerEn.showRetry && bannerEn.showSwitchModel);
        EXPECT_TRUE(bannerEn.text.find("503") != std::string::npos);

        const auto bannerZh = ui::buildCaptionErrorBannerContent(UiLang::ZhHans, sRe503);
        EXPECT_TRUE(bannerZh.visible && bannerZh.showRetry && bannerZh.showSwitchModel);
        EXPECT_TRUE(bannerZh.text.find("503") != std::string::npos);

        CaptionViewSnapshot sUncfg;
        sUncfg.errorMessage = "Need model";
        sUncfg.errorKind = CaptionErrorKind::Unconfigured;
        const auto bannerUncfg = ui::buildCaptionErrorBannerContent(UiLang::En, sUncfg);
        EXPECT_TRUE(bannerUncfg.visible && !bannerUncfg.showRetry && bannerUncfg.showSwitchModel);

        // 8c) Layout geometry: Clear button + single-row / two-row / locked error banner + zero overlap
        const auto lbls = ui::buildCaptionToolbarLabels(UiLang::En, false, AudioCaptureSource::System);
        const auto meas = ui::estimateCaptionToolbarMeasure(lbls);
        for (float wDip : { ui::kCaptionDefaultWidthDip, ui::kCaptionMinWidthDip }) {
            const auto chClean = ui::computeCaptionChromeLayout(wDip, ui::kCaptionDefaultHeightDip, 17, false, false, meas);
            EXPECT_TRUE(!chClean.clearBtnDip.empty());
            EXPECT_TRUE(chClean.meterSlotDip.right < chClean.clearBtnDip.left);
            EXPECT_TRUE(chClean.clearBtnDip.right < chClean.sourceSystemDip.left);
            EXPECT_EQ(chClean.feedViewportDip.top, chClean.bodyViewportDip.top);
            EXPECT_TRUE(chClean.errorBannerDip.empty());

            const float clrCx = (chClean.clearBtnDip.left + chClean.clearBtnDip.right) * 0.5f;
            const float clrCy = (chClean.clearBtnDip.top + chClean.clearBtnDip.bottom) * 0.5f;
            EXPECT_TRUE(ui::hitTestCaptionControls(chClean, clrCx, clrCy, false, true) == ui::CaptionControlHit::ClearTranscript);
            EXPECT_TRUE(ui::hitTestCaptionControls(chClean, clrCx, clrCy, false, false) == ui::CaptionControlHit::None);
            EXPECT_TRUE(ui::hitTestCaptionControls(chClean, clrCx, clrCy, true, true) != ui::CaptionControlHit::ClearTranscript);

            const auto chErr = ui::computeCaptionChromeLayout(
                wDip, ui::kCaptionDefaultHeightDip, 17, false, false, meas,
                /*showErrorBanner=*/true, /*showErrorRetry=*/true, /*showErrorSwitchModel=*/true);
            EXPECT_EQ(chErr.bodyViewportDip.top, chClean.bodyViewportDip.top);
            EXPECT_TRUE(!chErr.errorBannerDip.empty());
            EXPECT_TRUE(chErr.feedViewportDip.top > chErr.errorBannerDip.bottom);
            EXPECT_TRUE(!chErr.errorRetryBtnDip.empty() && !chErr.errorSwitchModelBtnDip.empty() && !chErr.errorDismissBtnDip.empty());
            EXPECT_TRUE(chErr.errorRetryBtnDip.right < chErr.errorSwitchModelBtnDip.left);
            EXPECT_TRUE(chErr.errorBannerDip.contains(chErr.errorRetryBtnDip.left + 1.0f, chErr.errorRetryBtnDip.top + 1.0f));
            EXPECT_TRUE(chErr.errorBannerDip.contains(chErr.errorSwitchModelBtnDip.left + 1.0f, chErr.errorSwitchModelBtnDip.top + 1.0f));
            EXPECT_TRUE(chErr.errorBannerDip.contains(chErr.errorDismissBtnDip.left + 1.0f, chErr.errorDismissBtnDip.top + 1.0f));

            // Error action buttons remain clickable even when toolbarVisible == false (Transparent mode!)
            const float rCx = (chErr.errorRetryBtnDip.left + chErr.errorRetryBtnDip.right) * 0.5f;
            const float rCy = (chErr.errorRetryBtnDip.top + chErr.errorRetryBtnDip.bottom) * 0.5f;
            const float sCx = (chErr.errorSwitchModelBtnDip.left + chErr.errorSwitchModelBtnDip.right) * 0.5f;
            const float sCy = (chErr.errorSwitchModelBtnDip.top + chErr.errorSwitchModelBtnDip.bottom) * 0.5f;
            const float dCx = (chErr.errorDismissBtnDip.left + chErr.errorDismissBtnDip.right) * 0.5f;
            const float dCy = (chErr.errorDismissBtnDip.top + chErr.errorDismissBtnDip.bottom) * 0.5f;
            EXPECT_TRUE(ui::hitTestCaptionControls(chErr, rCx, rCy, false, false) == ui::CaptionControlHit::ErrorRetry);
            EXPECT_TRUE(ui::hitTestCaptionControls(chErr, sCx, sCy, false, false) == ui::CaptionControlHit::ErrorSwitchModel);
            EXPECT_TRUE(ui::hitTestCaptionControls(chErr, dCx, dCy, false, false) == ui::CaptionControlHit::ErrorDismiss);

            // Locked mode keeps error banner visible (read-only) while hiding unclickable buttons
            const auto chErrLocked = ui::computeCaptionChromeLayout(
                wDip, ui::kCaptionDefaultHeightDip, 17, true, false, meas, true, true, true);
            EXPECT_TRUE(!chErrLocked.errorBannerDip.empty());
            EXPECT_TRUE(chErrLocked.errorRetryBtnDip.empty() && chErrLocked.errorSwitchModelBtnDip.empty() && chErrLocked.errorDismissBtnDip.empty());
        }

        // 8d) Presentation state immediately flags visual change when error appears or clears (0 Hz on duplicate)
        ui::CaptionPresentationState errPs;
        CaptionViewSnapshot base;
        base.active = true;
        base.segments.push_back(CaptionSegment{ 1, "Live line.", "", false, false, 100 });
        errPs.resetForShow(base, false, 1000, 0);

        CaptionViewSnapshot withErr = base;
        withErr.isErrorStatus = true;
        withErr.errorMessage = "HTTP 503: Model temporarily overloaded";
        withErr.errorKind = CaptionErrorKind::Overloaded;
        withErr.errorIsTranslation = true;
        bool immErr = false;
        EXPECT_TRUE(errPs.receiveSnapshot(withErr, &immErr) && immErr);
        bool immDup = true;
        EXPECT_TRUE(!errPs.receiveSnapshot(withErr, &immDup) && !immDup);
        bool immClr = false;
        EXPECT_TRUE(errPs.receiveSnapshot(base, &immClr) && immClr);
    }

    // 9) Dual-track `SplitCarryTransfer` 2D peeled-word glide + continuous 2D `FocusCursorState`
    //    tracking (word reveal, carriage-return wrap, split glide lock, merge_prev fold, & amber correction pulse)
    {
        ui::CaptionTextAnimator anim;
        std::vector<CaptionSegment> pre{
            CaptionSegment{
                1,
                "First complete thought. Second clause gliding",
                "\xE7\xAC\xAC\xE4\xB8\x80\xE4\xB8\xAA\xE5\xAE\x8C\xE6\x95\xB4\xE8\xA7\x82\xE7\x82\xB9\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE4\xB8\xAA\xE5\x88\x86\xE5\x8F\xA5\xE5\xB9\xB3\xE6\xBB\x91",
                true, false, 100
            }
        };
        anim.syncFromSegments(pre, /*snapImmediate=*/true);
        anim.setCursorTarget(/*isTranslation=*/false, 540.0f, 6.0f, 14.0f, /*snapImmediate=*/true);
        anim.setCursorTarget(/*isTranslation=*/true, 490.0f, 30.0f, 15.0f, /*snapImmediate=*/true);
        EXPECT_TRUE(std::fabs(anim.sourceCursor().visualX - 540.0f) < 0.01f);
        EXPECT_TRUE(std::fabs(anim.translationCursor().visualX - 490.0f) < 0.01f);

        // 9a) Split 1 -> 2 peels already-shown trailing words onto child segment 2 on BOTH tracks!
        std::vector<CaptionSegment> postSplit{
            CaptionSegment{
                1,
                "First complete thought.",
                "\xE7\xAC\xAC\xE4\xB8\x80\xE4\xB8\xAA\xE5\xAE\x8C\xE6\x95\xB4\xE8\xA7\x82\xE7\x82\xB9\xE3\x80\x82",
                false, false, 200
            },
            CaptionSegment{
                2,
                "Second clause gliding",
                "\xE7\xAC\xAC\xE4\xBA\x8C\xE4\xB8\xAA\xE5\x88\x86\xE5\x8F\xA5\xE5\xB9\xB3\xE6\xBB\x91",
                true, false, 200
            }
        };
        anim.syncFromSegments(postSplit, /*snapImmediate=*/false);
        EXPECT_EQ(anim.activeTransfers().size(), static_cast<size_t>(2));
        for (auto& tr : anim.activeTransfers()) {
            EXPECT_EQ(tr.fromSegId, static_cast<uint64_t>(1));
            EXPECT_EQ(tr.toSegId, static_cast<uint64_t>(2));
            tr.fromX = tr.isTranslation ? 290.0f : 320.0f;
            tr.fromFeedY = tr.isTranslation ? 30.0f : 6.0f;
            tr.carriedWidthDip = tr.isTranslation ? 200.0f : 220.0f;
            tr.originCaptured = true;
        }

        const auto* origTr = anim.findTransferForTarget(2, /*isTranslation=*/false);
        const auto* transTr = anim.findTransferForTarget(2, /*isTranslation=*/true);
        EXPECT_TRUE(origTr != nullptr && transTr != nullptr);

        // Frame 0: peeled child lines start at their exact pre-split (X, Y) glyph origins (0.0 DIP jump!)
        float gx = 18.0f, gy = 98.0f;
        EXPECT_TRUE(origTr->resolveGlideOrigin(18.0f, 98.0f, 660.0f, 0.0f, 34.0f, gx, gy));
        EXPECT_TRUE(std::fabs(gx - 320.0f) < 0.01f);
        EXPECT_TRUE(std::fabs(gy - 40.0f) < 0.01f); // vp.top(34) + fromFeedY(6) - scroll(0)

        // Step 60 FPS across 0.25s: child line & locked cursor glide monotonically to (18, 98) and retire cleanly
        float prevGx = gx, prevGy = gy;
        int glideFrames = 0;
        for (int f = 0; f < 20; ++f) {
            bool vd = false;
            anim.tick(1.0f / 60.0f, true, &vd);
            const auto* curTr = anim.findTransferForTarget(2, false);
            if (curTr) {
                float nx = 18.0f, ny = 98.0f;
                EXPECT_TRUE(curTr->resolveGlideOrigin(18.0f, 98.0f, 660.0f, 0.0f, 34.0f, nx, ny));
                EXPECT_TRUE(nx <= prevGx + 0.01f && ny >= prevGy - 0.01f);
                anim.setCursorTarget(false, nx + 220.0f, (ny - 34.0f), 14.0f, false, /*lockToActiveGlide=*/true);
                EXPECT_TRUE(std::fabs(anim.sourceCursor().visualX - (nx + 220.0f)) < 0.5f);
                prevGx = nx;
                prevGy = ny;
                ++glideFrames;
            }
        }
        EXPECT_TRUE(glideFrames >= 10);
        EXPECT_TRUE(anim.activeTransfers().empty());

        // 9b) Carriage-return line wrap (`(610, 64) -> (74, 87)`): zero 536-DIP single-frame teleport!
        anim.setCursorTarget(false, 610.0f, 64.0f, 14.0f, /*snapImmediate=*/true);
        anim.setCursorTarget(false, 74.0f, 87.0f, 14.0f, /*snapImmediate=*/false);
        EXPECT_TRUE(anim.needsContinuousVSync(true, /*focusDimEnabled=*/false));
        float prevWrapX = anim.sourceCursor().visualX;
        float maxSingleFrameWrapStep = 0.0f;
        int wrapIntermediateFrames = 0;
        for (int f = 0; f < 30 && std::fabs(anim.sourceCursor().visualX - 74.0f) > 0.25f; ++f) {
            bool vd = false;
            anim.tick(1.0f / 60.0f, true, &vd, /*focusDimEnabled=*/false);
            EXPECT_TRUE(vd);
            const float step = std::hypot(anim.sourceCursor().visualX - prevWrapX,
                                          anim.sourceCursor().visualFeedY - 64.0f);
            maxSingleFrameWrapStep = std::max(maxSingleFrameWrapStep, std::fabs(anim.sourceCursor().visualX - prevWrapX));
            prevWrapX = anim.sourceCursor().visualX;
            ++wrapIntermediateFrames;
        }
        EXPECT_TRUE(wrapIntermediateFrames >= 6);
        EXPECT_TRUE(maxSingleFrameWrapStep < 220.0f); // Smooth multi-frame sweep instead of 536-DIP 1-frame jump!
        EXPECT_TRUE(std::fabs(anim.sourceCursor().visualX - 74.0f) <= 0.25f);
        EXPECT_TRUE(std::fabs(anim.sourceCursor().visualFeedY - 87.0f) <= 0.25f);

        // 9c) Calm in-place `R:` translation correction triggers warm-amber `correctPulse` & decays back to 0 Hz
        postSplit[1].translation =
            "\xE7\xAC\xAC\xE4\xBA\x8C\xE4\xB8\xAA\xE5\xAD\x90\xE5\x8F\xA5\xE4\xB8\x9D\xE6\xBB\x91\xE8\xBF\x87\xE6\xB8\xA1";
        anim.syncFromSegments(postSplit, /*snapImmediate=*/false);
        bool revDirty = false;
        anim.tick(1.0f / 60.0f, true, &revDirty, /*focusDimEnabled=*/false);
        EXPECT_TRUE(anim.translationCursor().correctPulse > 0.85f);
        EXPECT_TRUE(anim.needsContinuousVSync(true, /*focusDimEnabled=*/false));
        for (int f = 0; f < 40 && anim.translationCursor().correctPulse > 0.0f; ++f) {
            anim.tick(1.0f / 60.0f, true, nullptr, /*focusDimEnabled=*/false);
        }
        EXPECT_EQ(anim.translationCursor().correctPulse, 0.0f);
        EXPECT_TRUE(!anim.needsContinuousVSync(true, /*focusDimEnabled=*/false)); // Back to 0 Hz idle!
    }
}
