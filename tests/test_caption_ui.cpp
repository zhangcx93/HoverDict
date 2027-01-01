#include "test_harness.h"

#include "caption/caption_center.h"
#include "ui/caption_animator.h"
#include "ui/caption_layout.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

using namespace hoverdict;

namespace {

bool hasDanglingCombiningOrZwjTail(const std::string& utf8, const std::string& fullTarget) {
    if (utf8.empty()) return false;
    size_t pos = 0;
    uint32_t lastCp = 0;
    while (pos < utf8.size()) lastCp = decodeUtf8Codepoint(utf8, pos);
    if (lastCp == 0x200Du) return true;

    if (utf8.size() < fullTarget.size() && fullTarget.compare(0, utf8.size(), utf8) == 0) {
        size_t nextPos = utf8.size();
        const uint32_t nextCp = decodeUtf8Codepoint(fullTarget, nextPos);
        if ((nextCp >= 0x0300u && nextCp <= 0x036Fu) ||
            nextCp == 0x3099u || nextCp == 0x309Au || nextCp == 0x200Du ||
            (nextCp >= 0xFE00u && nextCp <= 0xFE0Fu) ||
            (nextCp >= 0x1F3FBu && nextCp <= 0x1F3FFu)) {
            return true;
        }
    }
    return false;
}

void verifyMultiJobToonSseAntiBlink() {
    // Multi-job TOON SSE anti-blink invariant:
    //  (a) `focus` row in `buildLlmWindow` never echoes draft `t` (`t: null`),
    //  (b) quoted `t: "大脑：记得` stream preview strips unclosed quote without byte-0 flip,
    //  (c) Job 2/3 token-1 SSE prefixes ("大") & mid-stream `translate: false` glitches NEVER flash-delete shown translation,
    //  (d) `splits[2]` with reworded child translation conserves already-shown clusters on Frame 0 instead of resetting to 1 char.
    CaptionCenter nb("Simplified Chinese", CaptionDisplayMode::Bilingual, true);
    LlmTranslationWatcher nbW(nb, CaptionPacingPolicy::cloudDefault(), true);
    ui::CaptionPresentationState nbPs;
    auto pushToUi = [&]() {
        CaptionViewSnapshot s;
        s.active = true;
        s.displayMode = CaptionDisplayMode::Bilingual;
        nb.populateViewSnapshot(s);
        nbPs.receiveSnapshot(s);
        return s;
    };
    nbPs.resetForShow(pushToUi(), false, 1000, 0);

    CaptionTurnUpdate bu;
    bu.turnId = 1;
    bu.atomicTurnRow = true;
    bu.fullText = "The brain remembers how it was built";
    nb.applyTurnUpdate(bu, 1000);
    auto j1 = nbW.drainEffects();
    EXPECT_EQ(j1.size(), static_cast<size_t>(1));
    const uint64_t bpId = j1[0].pieceId;

    std::string qPrev1, qPrev2;
    EXPECT_TRUE(decodeCaptionToonStreamPreview(
        "merge: false\ntranslate: true\nt: \"\xE5\xA4\xA7\xE8\x84\x91\xEF\xBC\x9A\xE8\xAE\xB0\xE5\xBE\x97", qPrev1));
    EXPECT_TRUE(decodeCaptionToonStreamPreview(
        "merge: false\ntranslate: true\nt: \"\xE5\xA4\xA7\xE8\x84\x91\xEF\xBC\x9A\xE8\xAE\xB0\xE5\xBE\x97\xE5\xAE\x83\"", qPrev2));
    EXPECT_EQ(qPrev1, std::string("\xE5\xA4\xA7\xE8\x84\x91\xEF\xBC\x9A\xE8\xAE\xB0\xE5\xBE\x97"));
    EXPECT_EQ(qPrev2, std::string("\xE5\xA4\xA7\xE8\x84\x91\xEF\xBC\x9A\xE8\xAE\xB0\xE5\xBE\x97\xE5\xAE\x83"));

    nb.onLlmStreamDelta(CaptionLlmStreamDelta{ nb.epoch(), j1[0].jobId, bpId, qPrev1, false, 1100 });
    pushToUi();
    for (int f = 0; f < 30; ++f) nbPs.textAnim.tick(1.0f / 60.0f, true);

    CaptionLlmProposalCompleted p1Done;
    EXPECT_TRUE(parseCaptionToonWindowResponse(
        "merge: false\ntranslate: true\nt: \xE5\xA4\xA7\xE8\x84\x91\xE8\xAE\xB0\xE5\xBE\x97\xE5\xAE\x83\xE6\x98\xAF\xE5\xA6\x82\xE4\xBD\x95\xE8\xA2\xAB\xE6\x9E\x84\xE5\xBB\xBA\xE7\x9A\x84",
        j1[0], false, true, "qwen4-35b-a3b", 1300, p1Done));
    nb.onLlmProposalCompleted(p1Done);
    auto curSnap = pushToUi();
    for (int f = 0; f < 40; ++f) nbPs.textAnim.tick(1.0f / 60.0f, true);
    const size_t settledCps1 = countUtf8Codepoints(nbPs.textAnim.displayedTranslation(curSnap.segments[0]));
    EXPECT_TRUE(settledCps1 >= 11u);

    bu.fullText = "The brain remembers how it was built because every cell carries";
    nb.applyTurnUpdate(bu, 1500);
    auto j2 = nbW.tick(2200);
    EXPECT_EQ(j2.size(), static_cast<size_t>(1));
    EXPECT_TRUE(j2[0].window.toToon().find("The brain remembers how it was built because every cell carries\tnull") != std::string::npos);

    for (const char* partial : {
             "merge: false\ntranslate: true\nt: \xE5\xA4\xA7",
             "merge: false\ntranslate: true\nt: \xE5\xA4\xA7\xE8\x84\x91\xE8\xAE\xB0\xE5\xBE\x97",
             "merge: false\ntranslate: true\nt: \xE5\xA4\xA7\xE8\x84\x91\xE8\xAE\xB0\xE5\xBE\x97\xE5\xAE\x83\xE6\x98\xAF\xE5\xA6\x82\xE4\xBD\x95\xE8\xA2\xAB\xE6\x9E\x84\xE5\xBB\xBA\xE7\x9A\x84\xE3\x80\x82\xE6\xAF\x8F\xE4\xB8\x80\xE4\xB8\xAA\xE7\xBB\x86\xE8\x83\x9E\xE9\x83\xBD\xE5\xB8\xA6\xE7\x9D\x80"
         }) {
        std::string pv;
        EXPECT_TRUE(decodeCaptionToonStreamPreview(partial, pv));
        nb.onLlmStreamDelta(CaptionLlmStreamDelta{ nb.epoch(), j2[0].jobId, bpId, pv, false, 2300 });
        curSnap = pushToUi();
        nbPs.textAnim.tick(1.0f / 60.0f, true);
        const std::string& disp = nbPs.textAnim.displayedTranslation(curSnap.segments[0]);
        EXPECT_TRUE(countUtf8Codepoints(disp) >= settledCps1);
    }
    for (int f = 0; f < 40; ++f) nbPs.textAnim.tick(1.0f / 60.0f, true);

    CaptionLlmProposalCompleted falseSame;
    EXPECT_TRUE(parseCaptionToonWindowResponse(
        "merge: false\ntranslate: false\nt: null", j2[0], false, true, "qwen4-35b-a3b", 2500, falseSame));
    nb.onLlmProposalCompleted(falseSame);
    curSnap = pushToUi();
    EXPECT_TRUE(!curSnap.segments[0].sameLanguage && !nbPs.textAnim.displayedTranslation(curSnap.segments[0]).empty());

    bu.fullText = "The brain remembers how it was built. Every cell carries that memory";
    nb.applyTurnUpdate(bu, 2600);
    auto j3 = nbW.tick(3400);
    EXPECT_EQ(j3.size(), static_cast<size_t>(1));
    CaptionLlmProposalCompleted splitReword;
    EXPECT_TRUE(parseCaptionToonWindowResponse(
        "merge: false\n"
        "splits[2]:\n"
        "  - s: The brain remembers how it was built.\n"
        "    translate: true\n"
        "    t: \xE5\xA4\xA7\xE8\x84\x91\xE8\xAE\xB0\xE5\xBE\x97\xE5\xAE\x83\xE6\x98\xAF\xE5\xA6\x82\xE4\xBD\x95\xE8\xA2\xAB\xE6\x9E\x84\xE5\xBB\xBA\xE7\x9A\x84\xE3\x80\x82\n"
        "  - s: Every cell carries that memory\n"
        "    translate: true\n"
        "    t: \xE6\xAF\x8F\xE4\xB8\xAA\xE7\xBB\x86\xE8\x83\x9E\xE9\x83\xBD\xE6\x90\xBA\xE5\xB8\xA6\xE7\x9D\x80\xE9\x82\xA3\xE6\xAE\xB5\xE8\xAE\xB0\xE5\xBF\x86",
        j3[0], false, true, "qwen4-35b-a3b", 3500, splitReword));
    nb.onLlmProposalCompleted(splitReword);
    curSnap = pushToUi();
    EXPECT_EQ(curSnap.segments.size(), static_cast<size_t>(2));
    if (curSnap.segments.size() == 2u) {
        const std::string& childShown0 = nbPs.textAnim.displayedTranslation(curSnap.segments[1]);
        EXPECT_TRUE(countUtf8Codepoints(childShown0) >= 7u);
    }
}

} // namespace

void testCaptionDisplayLinesAndTransStyles() {
    // 1) 3 modes x 4 segment states table (origIsPrimary non-pop & TranslationOnly zero-foreign-flash)
    {
        const std::string kOrig = "Real-time speech commits before translation finishes.";
        const std::string kTrans = "\xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB";

        CaptionSegment sDraft{ 1, kOrig, "", /*streaming=*/true, false, 100, /*sameLanguage=*/false };
        CaptionSegment sAwait{ 2, kOrig, "", /*streaming=*/false, false, 120, /*sameLanguage=*/false };
        CaptionSegment sDone { 3, kOrig, kTrans, /*streaming=*/false, false, 150, /*sameLanguage=*/false };
        CaptionSegment sSame { 4, kOrig, "", /*streaming=*/false, false, 180, /*sameLanguage=*/true };

        struct DisplayCase {
            CaptionDisplayMode mode;
            const CaptionSegment* seg;
            const char* wantOrig;
            const char* wantTrans;
            bool wantOrigPrimary;
        };
        const DisplayCase table[12] = {
            { CaptionDisplayMode::OriginalOnly,    &sDraft, kOrig.c_str(), "",             true  },
            { CaptionDisplayMode::OriginalOnly,    &sAwait, kOrig.c_str(), "",             true  },
            { CaptionDisplayMode::OriginalOnly,    &sDone,  kOrig.c_str(), "",             true  },
            { CaptionDisplayMode::OriginalOnly,    &sSame,  kOrig.c_str(), "",             true  },
            { CaptionDisplayMode::TranslationOnly, &sDraft, "",            "",             false },
            { CaptionDisplayMode::TranslationOnly, &sAwait, kOrig.c_str(), "",             false },
            { CaptionDisplayMode::TranslationOnly, &sDone,  "",            kTrans.c_str(), false },
            { CaptionDisplayMode::TranslationOnly, &sSame,  "",            kOrig.c_str(),  false },
            { CaptionDisplayMode::Bilingual,       &sDraft, kOrig.c_str(), "",             false },
            { CaptionDisplayMode::Bilingual,       &sAwait, kOrig.c_str(), "",             false },
            { CaptionDisplayMode::Bilingual,       &sDone,  kOrig.c_str(), kTrans.c_str(), false },
            { CaptionDisplayMode::Bilingual,       &sSame,  kOrig.c_str(), "",             true  }
        };
        for (const auto& tc : table) {
            const auto out = ui::resolveCaptionSegmentDisplayLines(
                tc.mode, *tc.seg, tc.seg->original, tc.seg->translation);
            EXPECT_EQ(out.originalText, std::string(tc.wantOrig));
            EXPECT_EQ(out.translationText, std::string(tc.wantTrans));
            EXPECT_EQ(out.origIsPrimary, tc.wantOrigPrimary);
        }
    }

    // 2) Transparent subtitle style preset resolver
    {
        const auto stDef = ui::resolveCaptionTransStyle("white", "outline");
        EXPECT_TRUE(stDef.textColor.r == 1.0f && stDef.textColor.g == 1.0f && stDef.textColor.b == 1.0f);
        EXPECT_TRUE(stDef.drawOutline && stDef.drawShadow && stDef.lineStripAlpha == 0.0f);

        const auto stPill = ui::resolveCaptionTransStyle("yellow", "pill");
        EXPECT_TRUE(stPill.textColor.r == 1.0f && stPill.textColor.g > 0.85f && stPill.textColor.b < 0.5f);
        EXPECT_TRUE(!stPill.drawOutline && stPill.drawShadow && stPill.lineStripAlpha > 0.5f);

        const auto stShadow = ui::resolveCaptionTransStyle("cyan", "shadow");
        EXPECT_TRUE(stShadow.textColor.b == 1.0f && !stShadow.drawOutline && stShadow.drawShadow && stShadow.lineStripAlpha == 0.0f);

        const auto stGreen = ui::resolveCaptionTransStyle("green", "outline");
        EXPECT_TRUE(stGreen.textColor.g == 1.0f && stGreen.drawOutline);
    }
}

void testCaptionChromeLayoutAndWordHitInvariants() {
    // 1) Window placement, chrome non-overlap, hit-test center bijection, error banner, 8-way grips, & 200% DPI drag clamp
    {
        const RectI work{ 0, 0, 1920, 1040 }, mon{ 0, 0, 1920, 1080 };
        const RectI initR = ui::computeCaptionWindowPlacement(-100000, -100000, 680, 136, 1.0f, work, mon);
        EXPECT_TRUE(initR.width() == 680 && initR.height() == 136);
        EXPECT_TRUE(initR.left == (1920 - 680) / 2 && initR.bottom == 1040 - 72);

        const auto lbls = ui::buildCaptionToolbarLabels(UiLang::En, false, AudioCaptureSource::System);
        const auto meas = ui::estimateCaptionToolbarMeasure(lbls);
        const auto cNorm  = ui::computeCaptionChromeLayout(680.0f, 156.0f, 17, false, false, meas, false, false, false, false);
        const auto cTrans = ui::computeCaptionChromeLayout(680.0f, 156.0f, 17, false, false, meas, false, false, false, true);
        const auto cLock  = ui::computeCaptionChromeLayout(680.0f, 156.0f, 17, true,  false, meas, false, false, false, true);
        const auto cTall  = ui::computeCaptionChromeLayout(680.0f, 260.0f, 17, false, true,  meas);

        EXPECT_EQ(cNorm.bodyViewportDip.top, cLock.bodyViewportDip.top);
        EXPECT_EQ(cNorm.bodyViewportDip.left, cLock.bodyViewportDip.left);
        EXPECT_EQ(cNorm.bodyViewportDip.top, cTrans.bodyViewportDip.top);
        EXPECT_TRUE(!cNorm.tallFeedMode && cTall.tallFeedMode && !cTall.jumpLivePillDip.empty());
        EXPECT_TRUE(!cNorm.alwaysOnTopBtnDip.empty() && cNorm.lockBtnDip.empty());
        EXPECT_TRUE(!cTrans.lockBtnDip.empty() && cTrans.alwaysOnTopBtnDip.empty());
        EXPECT_EQ(cLock.unlockPillDip.left, cTrans.lockBtnDip.left);
        EXPECT_TRUE(cLock.unlockPillDip.left < 20.0f && cLock.unlockRevealZoneDip.right > cLock.unlockPillDip.right &&
                    cLock.unlockRevealZoneDip.bottom > cLock.unlockPillDip.bottom);

        // Strict left-to-right non-overlap chain & center hit-test bijection
        EXPECT_TRUE(cNorm.alwaysOnTopBtnDip.right < cNorm.transparentBtnDip.left &&
                    cNorm.transparentBtnDip.right < cNorm.pauseBtnDip.left &&
                    cNorm.pauseBtnDip.right < cNorm.meterSlotDip.left &&
                    cNorm.meterSlotDip.right < cNorm.clearBtnDip.left &&
                    cNorm.clearBtnDip.right < cNorm.sourceSystemDip.left &&
                    cNorm.sourceSystemDip.right < cNorm.sourceMicDip.left &&
                    cNorm.sourceMicDip.right < cNorm.modeTrackDip.left &&
                    cNorm.modeTrackDip.right < cNorm.minimizeBtnDip.left &&
                    cNorm.minimizeBtnDip.right < cNorm.closeBtnDip.left);

        struct HitCheck { RectF r; ui::CaptionControlHit want; };
        const HitCheck normHits[] = {
            { cNorm.alwaysOnTopBtnDip, ui::CaptionControlHit::AlwaysOnTopToggle },
            { cNorm.transparentBtnDip, ui::CaptionControlHit::TransparentToggle },
            { cNorm.pauseBtnDip,       ui::CaptionControlHit::LivePauseToggle   },
            { cNorm.clearBtnDip,       ui::CaptionControlHit::ClearTranscript   },
            { cNorm.sourceSystemDip,   ui::CaptionControlHit::SourceSystemToggle},
            { cNorm.sourceMicDip,      ui::CaptionControlHit::SourceMicToggle   },
            { cNorm.modeOrigDip,       ui::CaptionControlHit::ModeOrig          },
            { cNorm.modeTransDip,      ui::CaptionControlHit::ModeTrans         },
            { cNorm.modeBilingualDip,  ui::CaptionControlHit::ModeBilingual     },
            { cNorm.minimizeBtnDip,    ui::CaptionControlHit::MinimizeButton    },
            { cNorm.closeBtnDip,       ui::CaptionControlHit::CloseButton       }
        };
        for (const auto& h : normHits) {
            const float cx = (h.r.left + h.r.right) * 0.5f, cy = (h.r.top + h.r.bottom) * 0.5f;
            EXPECT_TRUE(ui::hitTestCaptionControls(cNorm, cx, cy, false, true) == h.want);
            EXPECT_TRUE(ui::hitTestCaptionControls(cNorm, cx, cy, false, false) == ui::CaptionControlHit::None);
        }
        EXPECT_TRUE(ui::hitTestCaptionControls(cTrans, (cTrans.lockBtnDip.left + cTrans.lockBtnDip.right) * 0.5f,
                                               (cTrans.lockBtnDip.top + cTrans.lockBtnDip.bottom) * 0.5f, false, true) ==
                    ui::CaptionControlHit::LockToggle);
        EXPECT_TRUE(ui::hitTestCaptionControls(cLock, (cLock.unlockPillDip.left + cLock.unlockPillDip.right) * 0.5f,
                                               (cLock.unlockPillDip.top + cLock.unlockPillDip.bottom) * 0.5f, true, false) ==
                    ui::CaptionControlHit::LockToggle);

        // Single-row (680 DIP), two-row (360 DIP), & locked error banner
        for (float wDip : { ui::kCaptionDefaultWidthDip, ui::kCaptionMinWidthDip }) {
            const auto chErr = ui::computeCaptionChromeLayout(wDip, ui::kCaptionDefaultHeightDip, 17, false, false, meas, true, true, true);
            if (wDip == ui::kCaptionMinWidthDip) EXPECT_TRUE(chErr.compactSourceIcons);
            EXPECT_TRUE(!chErr.errorBannerDip.empty() && chErr.feedViewportDip.top > chErr.errorBannerDip.bottom);
            EXPECT_TRUE(ui::hitTestCaptionControls(chErr, (chErr.errorRetryBtnDip.left + chErr.errorRetryBtnDip.right) * 0.5f,
                                                   (chErr.errorRetryBtnDip.top + chErr.errorRetryBtnDip.bottom) * 0.5f, false, false) ==
                        ui::CaptionControlHit::ErrorRetry);
            EXPECT_TRUE(ui::hitTestCaptionControls(chErr, (chErr.errorSwitchModelBtnDip.left + chErr.errorSwitchModelBtnDip.right) * 0.5f,
                                                   (chErr.errorSwitchModelBtnDip.top + chErr.errorSwitchModelBtnDip.bottom) * 0.5f, false, false) ==
                        ui::CaptionControlHit::ErrorSwitchModel);
            EXPECT_TRUE(ui::hitTestCaptionControls(chErr, (chErr.errorDismissBtnDip.left + chErr.errorDismissBtnDip.right) * 0.5f,
                                                   (chErr.errorDismissBtnDip.top + chErr.errorDismissBtnDip.bottom) * 0.5f, false, false) ==
                        ui::CaptionControlHit::ErrorDismiss);
            const auto chErrLock = ui::computeCaptionChromeLayout(wDip, ui::kCaptionDefaultHeightDip, 17, true, false, meas, true, true, true);
            EXPECT_TRUE(!chErrLock.errorBannerDip.empty() && chErrLock.errorRetryBtnDip.empty());
        }

        // 8-way resize grips, 200% DPI drag clamp, & toggleCaptionAudioSource
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(2.0f, 2.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeTL);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(678.0f, 2.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeTR);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(2.0f, 154.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeBL);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(678.0f, 154.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeBR);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(2.0f, 80.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeL);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(678.0f, 80.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeR);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(340.0f, 2.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeT);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(340.0f, 154.0f, 680.0f, 156.0f, false) == ui::CaptionDragKind::ResizeB);
        EXPECT_TRUE(ui::hitTestCaptionResizeGripDip(2.0f, 2.0f, 680.0f, 156.0f, true) == ui::CaptionDragKind::None);
        const RectI start200{ 200, 200, 1560, 512 };
        EXPECT_EQ(ui::computeCaptionDraggedRect(ui::CaptionDragKind::ResizeR, start200, -2000, 0, 2.0f).width(),
                  static_cast<int>(ui::kCaptionMinWidthDip * 2.0f));
        EXPECT_TRUE(ui::toggleCaptionAudioSource(AudioCaptureSource::System, true) == AudioCaptureSource::Both);
        EXPECT_TRUE(ui::toggleCaptionAudioSource(AudioCaptureSource::Both, false) == AudioCaptureSource::Microphone);
        EXPECT_TRUE(ui::toggleCaptionAudioSource(AudioCaptureSource::Microphone, true) == AudioCaptureSource::System);
        EXPECT_TRUE(ui::toggleCaptionAudioSource(AudioCaptureSource::System, false) == AudioCaptureSource::Microphone);
    }

    // 2) UTF-16 word extraction (contractions, CJK longest compound, & astral-plane emoji surrogate pair offsets!)
    {
        const std::string sentEn = "We don't waste real-time tokens.";
        std::vector<size_t> mapEn;
        const std::u16string u16En = ui::utf8ToUtf16WithOffsets(sentEn, &mapEn);
        EXPECT_EQ(ui::extractCaptionWordAtUtf16(sentEn, u16En.data(), u16En.size(), mapEn, 5).word, std::string("don't"));
        EXPECT_EQ(ui::extractCaptionWordAtUtf16(sentEn, u16En.data(), u16En.size(), mapEn, 18).word, std::string("real-time"));

        const std::string sentZh = "\xE7\x8E\xB0\xE4\xBB\xA3\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD\xE6\x8A\x80\xE6\x9C\xAF";
        const std::unordered_set<std::string> dict{ "\xE4\xBA\xBA\xE5\xB7\xA5", "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD" };
        std::vector<size_t> mapZh;
        const std::u16string u16Zh = ui::utf8ToUtf16WithOffsets(sentZh, &mapZh);
        const auto wAi = ui::extractCaptionWordAtUtf16(
            sentZh, u16Zh.data(), u16Zh.size(), mapZh, 4,
            [&](const std::string& w) { return dict.count(w) > 0; });
        EXPECT_TRUE(wAi.found && !wAi.isProvisionalCjkChar && wAi.word == "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD");

        // Two 4-byte astral-plane emojis (U+1F680 🚀, U+1F525 🔥 -> 2 UTF-16 surrogate units each) before "fast"
        const std::string sentEmoji = "\xF0\x9F\x9A\x80 Rocket \xF0\x9F\x94\xA5 fast!";
        std::vector<size_t> mapEm;
        const std::u16string u16Em = ui::utf8ToUtf16WithOffsets(sentEmoji, &mapEm);
        EXPECT_EQ(mapEm.size(), u16Em.size() + 1u);
        // UTF-16 layout: [0..1]=🚀, [2]=' ', [3..8]="Rocket", [9]=' ', [10..11]=🔥, [12]=' ', [13..16]="fast"
        const auto wFast = ui::extractCaptionWordAtUtf16(sentEmoji, u16Em.data(), u16Em.size(), mapEm, 14);
        EXPECT_TRUE(wFast.found && wFast.word == "fast" && wFast.utf16Start == 13u && wFast.utf16Length == 4u);
        EXPECT_EQ(sentEmoji.substr(wFast.utf8Offset, wFast.utf8Length), std::string("fast"));
        const OcrHit direct = ui::buildCaptionDirectOcrHit(wFast, sentEmoji, { 200, 800, 260, 824 }, { 100, 800, 500, 824 });
        EXPECT_TRUE(direct.found && direct.hasSentenceContext && direct.wordOffsetInSentence == wFast.utf8Offset);
    }
}

void testCaptionFeedScrollInvariants() {
    // 1) Unwrap/shrink damping, subpixel while moving vs pixel-snapped at rest
    {
        ui::CaptionPresentationState st;
        CaptionViewSnapshot snap;
        snap.active = true;
        snap.segments.push_back(CaptionSegment{ 1, "Wrapped segment", "", true, false, 100 });
        st.resetForShow(snap, false, 1000, 2400);

        const std::vector<ui::CaptionFeedBlockMetric> wrapped{ { 1, 2.0f, 62.0f } };
        st.reconcileFeedScroll(wrapped, 68.0f, 210.0f, st.captureScrollAnchor({}), true);
        EXPECT_NEAR(st.scrollY, -142.0f, 0.01f);

        const auto preShrink = st.captureScrollAnchor(wrapped);
        const std::vector<ui::CaptionFeedBlockMetric> unwrapped{ { 1, 2.0f, 40.0f } };
        st.reconcileFeedScroll(unwrapped, 46.0f, 210.0f, preShrink, false);
        EXPECT_NEAR(st.scrollY, -142.0f, 0.01f);
        EXPECT_NEAR(st.targetScrollY, -164.0f, 0.01f);

        bool sawSubpixel = false;
        float prevY = st.scrollY;
        for (int f = 0; f < 120 && st.isScrollMoving(); ++f) {
            st.stepScroll(1.0f / 120.0f);
            EXPECT_TRUE(st.scrollY <= prevY + 0.001f);
            prevY = st.scrollY;
            if (st.isScrollMoving()) {
                const float eff = st.effectiveScrollY(1.0f);
                if (std::fabs(eff - std::round(eff)) > 0.02f) sawSubpixel = true;
            }
        }
        EXPECT_TRUE(sawSubpixel && !st.isScrollMoving());
        st.scrollY = st.targetScrollY = -164.37f;
        EXPECT_NEAR(st.effectiveScrollY(2.0f), -164.5f, 0.001f);
    }

    // 2) 80-segment ring eviction 2-anchor preservation, bottom-edge wrap, +300 DIP burst clamp, merge_prev anchor, & 60/240/500 Hz
    {
        ui::CaptionPresentationState st;
        std::vector<ui::CaptionFeedBlockMetric> b1To80, b2To81;
        float y = 2.0f;
        for (uint64_t id = 1; id <= 80; ++id) { b1To80.push_back({ id, y, 41.0f }); y += 50.0f; }
        const float total80 = y - 5.0f;
        y = 2.0f;
        for (uint64_t id = 2; id <= 81; ++id) { b2To81.push_back({ id, y, 41.0f }); y += 50.0f; }

        st.reconcileFeedScroll(b1To80, total80, 200.0f, st.captureScrollAnchor({}), true);
        st.pinnedToLive = false;
        st.scrollY = st.targetScrollY = 466.0f;
        const float offBefore = b1To80[9].feedTopDip - st.scrollY;
        st.reconcileFeedScroll(b2To81, y - 5.0f, 200.0f, st.captureScrollAnchor(b1To80), false);
        EXPECT_NEAR(b2To81[8].feedTopDip - st.scrollY, offBefore, 0.01f);

        st.reconcileFeedScroll(b1To80, total80, 200.0f, st.captureScrollAnchor({}), true);
        st.pinnedToLive = false;
        st.scrollY = st.targetScrollY = 24.0f;
        const auto topAnc = st.captureScrollAnchor(b1To80);
        EXPECT_TRUE(topAnc.primarySegId == 1ULL && topAnc.fallbackSegId == 2ULL);
        st.reconcileFeedScroll(b2To81, y - 5.0f, 200.0f, topAnc, false);
        EXPECT_NEAR(st.scrollY, 0.0f, 0.01f);

        // Bottom-edge wrap Frame-0 continuity + +300 DIP burst lag clamp
        ui::CaptionPresentationState growSt;
        const std::vector<ui::CaptionFeedBlockMetric> g1{ { 1, 2.0f, 180.0f } }, g2{ { 1, 2.0f, 210.0f } }, gBurst{ { 1, 2.0f, 510.0f } };
        growSt.reconcileFeedScroll(g1, 186.0f, 180.0f, growSt.captureScrollAnchor({}), true);
        growSt.reconcileFeedScroll(g2, 216.0f, 180.0f, growSt.captureScrollAnchor(g1), false);
        EXPECT_NEAR(growSt.scrollY, 6.0f, 0.01f);
        EXPECT_NEAR(growSt.targetScrollY, 36.0f, 0.01f);
        for (int f = 0; f < 60 && growSt.isScrollMoving(); ++f) growSt.stepScroll(1.0f / 60.0f);
        EXPECT_NEAR(growSt.scrollY, 36.0f, 0.01f);
        growSt.reconcileFeedScroll(gBurst, 516.0f, 180.0f, growSt.captureScrollAnchor(g2), false);
        EXPECT_TRUE(growSt.targetScrollY - growSt.scrollY <= 130.0f && growSt.isScrollMoving());

        // merge_prev idx-1 scroll anchor fallback + 60/240/500 Hz framerate convergence
        ui::CaptionPresentationState mpSt;
        mpSt.pinnedToLive = false;
        mpSt.scrollY = 180.0f;
        const auto mpAnc = mpSt.captureScrollAnchor({ { 10, 0.0f, 80.0f }, { 11, 88.0f, 80.0f }, { 12, 176.0f, 70.0f } });
        EXPECT_TRUE(mpAnc.hadBlocks && mpAnc.primarySegId == 12ULL && mpAnc.fallbackSegId == 11ULL);

        auto sim250Ms = [](int hz) {
            ui::CaptionPresentationState s;
            s.scrollY = 0.0f; s.targetScrollY = 120.0f;
            for (int f = 0; f < hz / 4; ++f) s.stepScroll(1.0f / static_cast<float>(hz));
            return s.scrollY;
        };
        EXPECT_NEAR(sim250Ms(60), sim250Ms(240), 0.05f);
        EXPECT_NEAR(sim250Ms(240), sim250Ms(500), 0.05f);
    }
}

void testCaptionLineRevealAndSplitMergeContinuity() {
    // 1) Combining/ZWJ grapheme reveal, word-atomic spaced reveal, & calm 1-frame mid-sentence edits
    {
        const std::string richTarget = "Cafe\xCC\x81 \xE3\x81\x8B\xE3\x82\x99 \xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB ok";
        ui::CaptionTextAnimator::LineState ls;
        ls.target = richTarget;
        for (int f = 0; f < 240 && ls.shown != ls.target; ++f) {
            ui::CaptionTextAnimator::advanceLine(ls, 1.0f / 240.0f, false);
            EXPECT_FALSE(hasDanglingCombiningOrZwjTail(ls.shown, richTarget));
        }
        EXPECT_EQ(ls.shown, richTarget);

        ui::CaptionTextAnimator::LineState acc{ "Cafe\xCC\x81", "Cafe\xCC\x80", 0.0, false };
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(acc, 1.0f / 120.0f, false) && acc.shown == "Cafe\xCC\x80");

        ui::CaptionTextAnimator::LineState wordLine{ "", "Streaming smoothly today", 0.0, false };
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(wordLine, 0.0f, false) && wordLine.shown == "Streaming");
        wordLine.budget = 1.0;
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(wordLine, 1.0f / 120.0f, false) && wordLine.shown == "Streaming smoothly");

        ui::CaptionTextAnimator::LineState zhMid{
            "\xE4\xBB\x96\xE9\x97\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xBC\x80\xE4\xBC\x9A",
            "\xE4\xBB\x96\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xBC\x80\xE4\xBC\x9A", 0.0, false
        };
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(zhMid, 1.0f / 60.0f, false) && zhMid.shown == zhMid.target);

        ui::CaptionTextAnimator::LineState enEdit{ "Welcome to the Live", "Welcome to the live streaming", 0.0, false };
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(enEdit, 1.0f / 120.0f, false) && enEdit.shown == "Welcome to the live");
    }

    // 2) 9b carry-over, 1->2 & 1->3 split continuity, SplitCarryTransfer 2D glide, carriage-return sweep, merge_prev & SOV carry
    {
        ui::CaptionTextAnimator anim;
        std::vector<CaptionSegment> pre{
            CaptionSegment{ 1, "First complete thought. Second clause gliding",
                            "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE5\xB9\xB3\xE6\xBB\x91", true, false, 100 }
        };
        anim.syncFromSegments(pre, true);
        anim.setCursorTarget(false, 540.0f, 6.0f, 14.0f, true);
        anim.setCursorTarget(true, 490.0f, 30.0f, 15.0f, true);

        std::vector<CaptionSegment> post{
            CaptionSegment{ 1, "First complete thought.", "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE3\x80\x82", false, false, 200 },
            CaptionSegment{ 2, "Second clause gliding fast", "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE5\xB9\xB3\xE6\xBB\x91\xE8\xBE\x93\xE5\x87\xBA", true, false, 200 }
        };
        anim.syncFromSegments(post, false);
        EXPECT_EQ(anim.displayedOriginal(post[1]), std::string("Second clause gliding"));
        EXPECT_EQ(anim.displayedTranslation(post[1]), std::string("\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE5\xB9\xB3\xE6\xBB\x91"));
        EXPECT_EQ(anim.activeTransfers().size(), static_cast<size_t>(2));
        for (auto& tr : anim.activeTransfers()) {
            tr.fromX = tr.isTranslation ? 290.0f : 320.0f;
            tr.fromFeedY = tr.isTranslation ? 30.0f : 6.0f;
            tr.carriedWidthDip = 210.0f;
            tr.originCaptured = true;
        }
        float gx = 18.0f, gy = 98.0f;
        EXPECT_TRUE(anim.findTransferForTarget(2, false)->resolveGlideOrigin(18.0f, 98.0f, 660.0f, 0.0f, 34.0f, gx, gy));
        EXPECT_NEAR(gx, 320.0f, 0.01f);
        EXPECT_NEAR(gy, 40.0f, 0.01f);
        for (int f = 0; f < 20; ++f) anim.tick(1.0f / 60.0f, true);
        EXPECT_TRUE(anim.activeTransfers().empty());

        // Carriage-return cursor wrap (zero 536-DIP single-frame teleport) & amber correctPulse decay to 0 Hz
        anim.setCursorTarget(false, 610.0f, 64.0f, 14.0f, true);
        anim.setCursorTarget(false, 74.0f, 87.0f, 14.0f, false);
        float prevX = anim.sourceCursor().visualX, maxStep = 0.0f;
        int wrapFrames = 0;
        for (int f = 0; f < 30 && std::fabs(anim.sourceCursor().visualX - 74.0f) > 0.25f; ++f) {
            anim.tick(1.0f / 60.0f, true, nullptr, false);
            maxStep = std::max(maxStep, std::fabs(anim.sourceCursor().visualX - prevX));
            prevX = anim.sourceCursor().visualX;
            ++wrapFrames;
        }
        EXPECT_TRUE(wrapFrames >= 6 && maxStep < 220.0f);

        for (int f = 0; f < 60; ++f) anim.tick(1.0f / 60.0f, true, nullptr, false);
        post[1].translation = "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE4\xB8\x9D\xE6\xBB\x91\xE8\xBF\x87\xE6\xB8\xA1";
        anim.syncFromSegments(post, false);
        anim.tick(1.0f / 60.0f, true, nullptr, false);
        EXPECT_TRUE(anim.translationCursor().correctPulse > 0.85f);
        for (int f = 0; f < 40 && anim.translationCursor().correctPulse > 0.0f; ++f) anim.tick(1.0f / 60.0f, true, nullptr, false);
        EXPECT_TRUE(anim.translationCursor().correctPulse == 0.0f && !anim.needsContinuousVSync(true, false));

        // 1->3 split + merge_prev & SOV-reordered carry
        ui::CaptionTextAnimator sp3;
        sp3.syncFromSegments({ CaptionSegment{ 1, "One. Two. Three live", "A\xE3\x80\x82""B\xE3\x80\x82""C", true, false, 100 } }, true);
        std::vector<CaptionSegment> post3{
            CaptionSegment{ 1, "One.", "A\xE3\x80\x82", false, false, 200 },
            CaptionSegment{ 2, "Two.", "B\xE3\x80\x82", false, false, 200 },
            CaptionSegment{ 3, "Three live tail", "CD", true, false, 200 }
        };
        sp3.syncFromSegments(post3, false);
        EXPECT_TRUE(sp3.displayedOriginal(post3[2]) == "Three live" && sp3.segmentFocusFactor(2, false, false) >= 0.95f);

        ui::CaptionTextAnimator sovAnim;
        std::vector<CaptionSegment> preSov{
            CaptionSegment{ 20, "Because the cache.", "\xE3\x82\xAD\xE3\x83\xA3\xE3\x83\x83\xE3\x82\xB7\xE3\x83\xA5\xE3\x81\x8C\xE3\x80\x82", false, false, 100 },
            CaptionSegment{ 21, "was cold today", "\xE5\x86\xB7\xE3\x81\x9F\xE3\x81\x8B\xE3\x81\xA3\xE3\x81\x9F\xE3\x81\xAE\xE3\x81\xA7", true, false, 200 }
        };
        sovAnim.syncFromSegments(preSov, true);
        std::vector<CaptionSegment> postSov{
            CaptionSegment{ 20, "Because the cache was cold today now",
                            "\xE4\xBB\x8A\xE6\x97\xA5\xE3\x81\xAF\xE3\x82\xAD\xE3\x83\xA3\xE3\x83\x83\xE3\x82\xB7\xE3\x83\xA5\xE3\x81\x8C\xE5\x86\xB7\xE3\x81\x9F\xE3\x81\x8B\xE3\x81\xA3\xE3\x81\x9F\xE3\x81\xAE\xE3\x81\xA7\xE9\x81\x85\xE5\xBB\xB6", true, false, 300 }
        };
        sovAnim.syncFromSegments(postSov, false);
        EXPECT_EQ(sovAnim.displayedOriginal(postSov[0]), std::string("Because the cache was cold today"));
        EXPECT_TRUE(sovAnim.displayedTranslation(postSov[0]).size() >= preSov[0].translation.size());
    }

    // 3) Display-mode hidden-track snap & cursor lifecycle without stuck transCursor_
    {
        ui::CaptionTextAnimator modeAnim;
        std::vector<CaptionSegment> fSeg{ CaptionSegment{ 1, "Hello streaming fast", "", true, false, 100 } };
        modeAnim.syncFromSegments(fSeg, false, CaptionDisplayMode::TranslationOnly);
        EXPECT_TRUE(!modeAnim.hasActiveTyping() && modeAnim.sourceCursor().segId == 0ULL);

        CaptionSegment sameSeg{ 2, "Hello streaming fast", "", true, false, 200, true };
        modeAnim.syncFromSegments({ sameSeg }, false, CaptionDisplayMode::TranslationOnly);
        EXPECT_TRUE(modeAnim.isLineAnimating(2, true) && modeAnim.sourceCursor().segId == 2ULL);

        ui::CaptionTextAnimator curAnim;
        std::vector<CaptionSegment> s1{ CaptionSegment{ 1, "First.", "\xE7\xAC\xAC\xE4\xB8\x80", true, false, 100 } };
        curAnim.syncFromSegments(s1, true);
        s1[0].translation = "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE3\x80\x82"; s1[0].streaming = false;
        curAnim.syncFromSegments(s1, false);
        for (int f = 0; f < 10; ++f) curAnim.tick(1.0f / 60.0f, true);
        s1.push_back(CaptionSegment{ 2, "Second live tail", "", true, false, 300 });
        curAnim.syncFromSegments(s1, false);
        curAnim.tick(1.0f / 60.0f, true);
        EXPECT_TRUE(curAnim.translationCursor().alpha < 0.99f && curAnim.sourceCursor().segId == 2ULL);
    }
}

void testCaptionPresentationVSyncAndErrorState() {
    // 1) 0 Hz caret rest -> hold expiry -> fade-out, metadata filtering, idle meter, focusDim, hover-freeze, glass morph, & topmost/lock
    {
        ui::CaptionTextAnimator anim240;
        std::vector<CaptionSegment> segs{ CaptionSegment{ 1, "Hi", "", true, false, 100 } };
        anim240.syncFromSegments(segs, false);
        for (int f = 0; f < 160 && anim240.needsContinuousVSync(true); ++f) anim240.tick(1.0f / 240.0f, true);
        EXPECT_TRUE(anim240.sourceCursor().alpha >= 0.99f && !anim240.needsContinuousVSync(true));
        int restDirty = 0;
        for (int f = 0; f < 30; ++f) { bool vd = false; anim240.tick(1.0f / 240.0f, true, &vd); if (vd) ++restDirty; }
        EXPECT_EQ(restDirty, 0);
        segs[0].streaming = false;
        anim240.syncFromSegments(segs, false);
        EXPECT_TRUE(anim240.hasPendingCursorHold(true));
        anim240.expireCursorHolds();
        for (int f = 0; f < 300 && anim240.needsContinuousVSync(true); ++f) anim240.tick(1.0f / 240.0f, true);
        EXPECT_TRUE(anim240.sourceCursor().alpha <= 0.001f && !anim240.hasActiveMotion(true));

        ui::CaptionPresentationState ps;
        CaptionViewSnapshot base;
        base.active = true;
        base.segments.push_back(CaptionSegment{ 1, "Hello ", "", true, false, 100 });
        ps.resetForShow(base, true, 1000, 0);
        ps.snapAllAnimations();

        CaptionViewSnapshot metaOnly = base;
        metaOnly.hearingSpeech = true; metaOnly.meterLevel = 0.85f;
        bool imm = true;
        EXPECT_TRUE(!ps.receiveSnapshot(metaOnly, &imm) && !imm);
        EXPECT_TRUE(!ps.isMeterVisible() && !ps.stepIdleMeter(0.07f, 0.9f));

        ps.setTransparent(false);
        ps.snapAllAnimations();
        EXPECT_TRUE(ps.isMeterVisible() && ps.stepIdleMeter(0.07f, 0.8f));
        for (int i = 0; i < 60; ++i) ps.stepIdleMeter(0.07f, 0.0f);
        EXPECT_FALSE(ps.stepIdleMeter(0.07f, 0.0f));

        // focusDimEnabled=false suppression + hover-freeze queue & thaw + dip-free Solid->Glass morph + AlwaysOnTop/Lock/resetForHide
        CaptionViewSnapshot s2 = base;
        s2.segments[0].streaming = false;
        s2.segments.push_back(CaptionSegment{ 2, "Second", "", true, false, 200 });
        ps.receiveSnapshot(s2);
        EXPECT_TRUE(ps.textAnim.segmentFocusFactor(1, false, false) > 0.95f);
        EXPECT_TRUE(ps.textAnim.hasActiveVisualTransition(true) && !ps.textAnim.hasActiveVisualTransition(false));

        bool dummyThaw = false;
        ps.setHoverFreeze(true, dummyThaw);
        CaptionViewSnapshot s3 = s2;
        s3.segments.push_back(CaptionSegment{ 3, "Held while frozen", "", true, false, 300 });
        EXPECT_FALSE(ps.receiveSnapshot(s3));
        bool thawed = false;
        EXPECT_TRUE(ps.setHoverFreeze(false, thawed) && thawed && ps.displayedSnapshot.segments.size() == 3u);

        ps.mouseInside = true;
        EXPECT_TRUE(ps.setTransparent(true));
        for (int i = 0; i < 30; ++i) {
            bool ch = false, vd = false;
            ps.stepChromeAndMeter(1.0f / 60.0f, 2000 + static_cast<uint64_t>(i * 16), false, 0.0f, ch, vd);
            EXPECT_TRUE(std::max(ps.backdropMix, ps.glassMix) >= 0.99f);
        }
        EXPECT_TRUE(ps.shouldKeepTopmost());
        ps.locked = true;
        EXPECT_TRUE(ps.setTransparent(false) && !ps.locked && !ps.shouldKeepTopmost());
        EXPECT_TRUE(ps.setAlwaysOnTop(true) && ps.shouldKeepTopmost());
        ps.locked = true;
        ps.resetForHide();
        EXPECT_FALSE(ps.locked);
    }

    // 2) classifyCaptionError table, CaptionErrorState ASR/translation isolation & TTFB streak filter, & immediate dirty
    {
        EXPECT_TRUE(classifyCaptionError("HTTP 503: Model temporarily overloaded") == CaptionErrorKind::Overloaded);
        EXPECT_TRUE(classifyCaptionError("This model is experiencing high demand") == CaptionErrorKind::Overloaded);
        EXPECT_TRUE(classifyCaptionError("HTTP 504: Gateway timeout") == CaptionErrorKind::Overloaded);
        EXPECT_TRUE(classifyCaptionError("HTTP 429: Rate limit exceeded") == CaptionErrorKind::RateLimited);
        EXPECT_TRUE(classifyCaptionError("HTTP 401: Invalid API key") == CaptionErrorKind::AuthOrBilling);
        EXPECT_TRUE(classifyCaptionError("HTTP 402: Insufficient credits") == CaptionErrorKind::AuthOrBilling);
        EXPECT_TRUE(classifyCaptionError("HTTP 404: model_not_found") == CaptionErrorKind::ModelNotFound);
        EXPECT_TRUE(classifyCaptionError("Receive timed out") == CaptionErrorKind::NetworkTimeout);
        EXPECT_TRUE(classifyCaptionError("Receive failed (error 12032) [phase=server_ttfb]") == CaptionErrorKind::NetworkTimeout);
        EXPECT_TRUE(classifyCaptionError("Receive failed (connection reset (resend required)) [phase=server_ttfb]") == CaptionErrorKind::NetworkTimeout);
        EXPECT_TRUE(classifyCaptionError("Anything", true) == CaptionErrorKind::Unconfigured);
        EXPECT_TRUE(classifyCaptionError("Unexpected audio driver error") == CaptionErrorKind::General);

        CaptionErrorState es;
        EXPECT_TRUE(es.recordTranslation("HTTP 503: Model temporarily overloaded"));
        es.clearAsr();
        CaptionViewSnapshot s503;
        s503.active = true; s503.displayMode = CaptionDisplayMode::Bilingual;
        es.applyToSnapshot(s503, "Listening...");
        EXPECT_TRUE(s503.isErrorStatus && s503.errorIsTranslation && s503.errorKind == CaptionErrorKind::Overloaded);

        CaptionViewSnapshot sOrig;
        sOrig.displayMode = CaptionDisplayMode::OriginalOnly;
        es.applyToSnapshot(sOrig, "Listening...");
        EXPECT_TRUE(!sOrig.isErrorStatus && sOrig.errorMessage.empty());

        EXPECT_TRUE(es.dismissActive(CaptionDisplayMode::Bilingual));
        EXPECT_FALSE(es.recordTranslation("HTTP 503: Model temporarily overloaded"));
        EXPECT_TRUE(es.recordTranslation("HTTP 429: Rate limit exceeded"));
        EXPECT_TRUE(es.clearTranslation());
        EXPECT_FALSE(es.recordTranslation("Receive timed out [phase=server_ttfb]", /*isFinalJob=*/false));
        EXPECT_TRUE(es.recordTranslation("Receive timed out [phase=server_ttfb]", /*isFinalJob=*/false));
        EXPECT_TRUE(es.clearTranslation());
        EXPECT_TRUE(es.recordTranslation("Receive timed out [phase=server_ttfb]", /*isFinalJob=*/true));

        const auto bEn = ui::buildCaptionErrorBannerContent(UiLang::En, s503);
        const auto bZh = ui::buildCaptionErrorBannerContent(UiLang::ZhHans, s503);
        EXPECT_TRUE(bEn.visible && bEn.showRetry && bEn.showSwitchModel && bZh.visible);
        CaptionViewSnapshot sUncfg;
        sUncfg.errorMessage = "Need model"; sUncfg.errorKind = CaptionErrorKind::Unconfigured;
        const auto bUncfg = ui::buildCaptionErrorBannerContent(UiLang::En, sUncfg);
        EXPECT_TRUE(bUncfg.visible && !bUncfg.showRetry && bUncfg.showSwitchModel);

        ui::CaptionPresentationState errPs;
        CaptionViewSnapshot clean;
        clean.active = true;
        clean.segments.push_back(CaptionSegment{ 1, "Live line.", "", false, false, 100 });
        errPs.resetForShow(clean, false, 1000, 0);
        CaptionViewSnapshot withErr = clean;
        withErr.isErrorStatus = true; withErr.errorMessage = "HTTP 503: Busy";
        withErr.errorKind = CaptionErrorKind::Overloaded; withErr.errorIsTranslation = true;
        bool immErr = false, immDup = true, immClr = false;
        EXPECT_TRUE(errPs.receiveSnapshot(withErr, &immErr) && immErr);
        EXPECT_TRUE(!errPs.receiveSnapshot(withErr, &immDup) && !immDup);
        EXPECT_TRUE(errPs.receiveSnapshot(clean, &immClr) && immClr);
    }

    // 3) Declarative React-style CaptionCenter -> CaptionViewSnapshot -> CaptionPresentationState reconciliation:
    //    1-by-1 vs coalesced batch vs hover-freeze thaw, prevShown-clipped 2D glide, & mergedFromIds carry-over
    {
        CaptionCenter center("Simplified Chinese", CaptionDisplayMode::Bilingual, true);
        auto makeSnap = [&]() {
            CaptionViewSnapshot s;
            s.active = true;
            s.displayMode = CaptionDisplayMode::Bilingual;
            center.populateViewSnapshot(s);
            return s;
        };

        ui::CaptionPresentationState psStep, psBatch, psFrozen;
        const CaptionViewSnapshot initSnap = makeSnap();
        psStep.resetForShow(initSnap, false, 1000, 0);
        psBatch.resetForShow(initSnap, false, 1000, 0);
        psFrozen.resetForShow(initSnap, false, 1000, 0);

        bool dummyThaw = false;
        psFrozen.setHoverFreeze(true, dummyThaw);

        CaptionTurnUpdate u1;
        u1.turnId = 1;
        u1.atomicTurnRow = true;
        u1.fullText = "First sentence settled. Second tail grows";
        center.applyTurnUpdate(u1, 1100);
        psStep.receiveSnapshot(makeSnap());
        for (int f = 0; f < 30; ++f) psStep.textAnim.tick(1.0f / 60.0f, true);

        u1.fullText = "First sentence settled. Second tail grows right now";
        center.applyTurnUpdate(u1, 1250);
        psStep.receiveSnapshot(makeSnap());
        psFrozen.receiveSnapshot(makeSnap());

        const uint64_t p1 = center.segments().back().id;
        CaptionPieceSnapshot p1Snap;
        EXPECT_TRUE(center.findPiece(p1, p1Snap));
        center.onLlmStreamDelta(CaptionLlmStreamDelta{
            center.epoch(), 1, p1,
            "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xB7\xB2\xE5\xAE\x9A\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5",
            false, 1300
        });
        psStep.receiveSnapshot(makeSnap());
        for (int f = 0; f < 20; ++f) psStep.textAnim.tick(1.0f / 60.0f, true);

        CaptionLlmProposalCompleted splitProp;
        splitProp.epoch = center.epoch();
        splitProp.jobId = 2;
        splitProp.pieceId = p1;
        splitProp.basedOnSourceRev = p1Snap.source.rev;
        splitProp.sentSource = u1.fullText;
        splitProp.ok = true;
        splitProp.isFinalJob = false;
        splitProp.segments = {
            CaptionTranslatedSegment{
                "First sentence settled.",
                "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xB7\xB2\xE5\xAE\x9A\xE3\x80\x82",
                false
            }
        };
        splitProp.tailTranslation = "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE7\xBB\xA7\xE7\xBB\xAD";
        splitProp.targetLanguage = "Simplified Chinese";
        splitProp.model = "qwen4-35b-a3b";
        splitProp.nowMs = 1400;
        center.onLlmProposalCompleted(splitProp);

        const CaptionViewSnapshot postCutSnap = makeSnap();
        psStep.receiveSnapshot(postCutSnap);
        psBatch.receiveSnapshot(postCutSnap);
        psFrozen.receiveSnapshot(postCutSnap);

        EXPECT_EQ(postCutSnap.segments.size(), static_cast<size_t>(2));
        const uint64_t childId = postCutSnap.segments.back().id;
        EXPECT_TRUE(!psStep.textAnim.activeTransfers().empty() &&
                    psStep.textAnim.activeTransfers()[0].fromSegId == p1 &&
                    psStep.textAnim.activeTransfers()[0].toSegId == childId);
        EXPECT_TRUE(psBatch.textAnim.activeTransfers().empty());

        bool thawed = false;
        EXPECT_TRUE(psFrozen.setHoverFreeze(false, thawed) && thawed);
        for (int f = 0; f < 120; ++f) {
            psStep.textAnim.tick(1.0f / 60.0f, true);
            psBatch.textAnim.tick(1.0f / 60.0f, true);
            psFrozen.textAnim.tick(1.0f / 60.0f, true);
        }
        for (const auto& sg : postCutSnap.segments) {
            EXPECT_EQ(psStep.textAnim.displayedOriginal(sg), sg.original);
            EXPECT_EQ(psBatch.textAnim.displayedOriginal(sg), sg.original);
            EXPECT_EQ(psFrozen.textAnim.displayedOriginal(sg), sg.original);
            EXPECT_EQ(psStep.textAnim.displayedTranslation(sg), sg.translation);
            EXPECT_EQ(psBatch.textAnim.displayedTranslation(sg), sg.translation);
            EXPECT_EQ(psFrozen.textAnim.displayedTranslation(sg), sg.translation);
        }

        // Non-monotonic IDs `[10, 15, 12]` where piece `12` merges into `15` (`mergedFromIds = {12}`):
        // declarative `syncFromSegments` resolves exact merge parent via `mergedFromIds` without re-typing!
        ui::CaptionTextAnimator postHocAnim;
        std::vector<CaptionSegment> preMerge{
            CaptionSegment{ 10, "Earlier line.", "ZH_10", false, false, 100 },
            CaptionSegment{ 15, "Because the cache", "\xE5\x9B\xA0\xE4\xB8\xBA\xE7\xBC\x93\xE5\xAD\x98", false, false, 200 },
            CaptionSegment{ 12, "was cold today.", "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x98\xAF\xE5\x86\xB7\xE7\x9A\x84\xE3\x80\x82", true, false, 250 }
        };
        postHocAnim.syncFromSegments(preMerge, /*snapImmediate=*/true);
        CaptionSegment merged15{ 15, "Because the cache was cold today.",
                                 "\xE5\x9B\xA0\xE4\xB8\xBA\xE7\xBC\x93\xE5\xAD\x98\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x98\xAF\xE5\x86\xB7\xE7\x9A\x84\xE3\x80\x82",
                                 false, false, 300 };
        merged15.mergedFromPrev = true;
        merged15.mergedFromIds = { 12 };
        std::vector<CaptionSegment> postMerge{ preMerge[0], merged15 };
        postHocAnim.syncFromSegments(postMerge, /*snapImmediate=*/false, CaptionDisplayMode::Bilingual);
        EXPECT_EQ(postHocAnim.displayedOriginal(merged15), merged15.original);
        EXPECT_EQ(postHocAnim.displayedTranslation(merged15), merged15.translation);
        verifyMultiJobToonSseAntiBlink();
    }
}
