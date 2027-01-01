#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/ai_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "app/app_services.h"
#include "caption/caption_center.h"
#include "caption/caption_client.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_orchestrator.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "ui/caption_layout.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_mock;

namespace {

CaptionTurnUpdate makeTurnUpd(
    uint64_t turnId, std::string fullText, bool isFinal,
    std::string stablePrefix = {}, std::string lang = {}, bool paused = false) {
    CaptionTurnUpdate u;
    u.turnId = turnId;
    u.stablePrefix = isFinal && stablePrefix.empty() ? fullText : std::move(stablePrefix);
    u.fullText = std::move(fullText);
    u.isFinal = isFinal;
    u.atomicTurnRow = true;
    u.detectedLanguageCode = std::move(lang);
    u.speakerPaused = paused;
    return u;
}

size_t countEffectKind(const std::vector<CaptionLlmEffect>& effs, CaptionLlmEffectKind kind) {
    size_t n = 0;
    for (const auto& e : effs) if (e.kind == kind) ++n;
    return n;
}

void settleSimple(CaptionCenter& center,
                  uint64_t jobId,
                  uint64_t pieceId,
                  const std::string& tr,
                  bool sameLang,
                  bool isFinalJob,
                  uint64_t nowMs,
                  uint64_t basedOnRev = 0,
                  const std::string& sentSrc = {}) {
    CaptionPieceSnapshot snap;
    if (!center.findPiece(pieceId, snap)) return;
    CaptionLlmProposalCompleted ev;
    ev.epoch = center.epoch();
    ev.jobId = jobId;
    ev.pieceId = pieceId;
    ev.basedOnSourceRev = (basedOnRev != 0) ? basedOnRev : snap.source.rev;
    ev.sentSource = sentSrc.empty() ? ((basedOnRev != 0) ? std::string{} : snap.source.text) : sentSrc;
    ev.ok = true;
    ev.isFinalJob = isFinalJob;
    ev.translation = tr;
    ev.sameLanguage = sameLang;
    ev.targetLanguage = center.targetLanguage();
    ev.model = "test-toon-llm";
    ev.nowMs = nowMs;
    center.onLlmProposalCompleted(ev);
}

} // namespace

void testCaptionReconcilerTurnLifecycleInvariants() {
    // 1) REST/fallback O:/T: protocol, monotonic IDs across clear(), [SILENCE], & explicit newline multi-segment
    {
        auto p1 = parseCaptionProtocolText(
            "O: We need to optimize the latency.\nT: \xE6\x88\x91\xE4\xBB\xAC\xE9\x9C\x80\xE8\xA6\x81\xE4\xBC\x98\xE5\x8C\x96\xE5\xBB\xB6\xE8\xBF\x9F\xE3\x80\x82",
            CaptionDisplayMode::Bilingual);
        EXPECT_TRUE(p1.sawStructuredTag && !p1.explicitlyEmpty && !p1.explicitSameLanguage);
        EXPECT_TRUE(parseCaptionProtocolText("O:\nT:", CaptionDisplayMode::Bilingual).explicitlyEmpty);

        CaptionSegment longComma;
        longComma.id = 99;
        longComma.original = "When official subtitles are missing on a fast keynote, captions stay whole without comma chopping.";
        longComma.translation = "\xE5\xBD\x93\xE7\x9B\xB4\xE6\x92\xAD\xE7\xBC\xBA\xE5\xB0\x91\xE5\xAD\x97\xE5\xB9\x95\xE6\x97\xB6\xEF\xBC\x8C\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xE4\xB8\x8D\xE4\xBC\x9A\xE5\x9C\xA8\xE9\x80\x97\xE5\x8F\xB7\xE5\xA4\x84\xE8\xA2\xAB\xE5\x88\x87\xE6\x96\xAD\xE3\x80\x82";
        EXPECT_EQ(splitModelNewlineSegments(longComma).size(), static_cast<size_t>(1));

        CaptionCenter ct;
        ResolvedCaptionRoute omniRoute;
        omniRoute.kind = CaptionRouteKind::SinglePassCloudAudio;
        const auto r1 = ct.reserveTurn(false, 1000);
        reconcileCompletedFallbackChunk(ct, r1, false, CaptionDisplayMode::Bilingual, omniRoute,
                                        CaptionTurnOutcome{ true, p1, {} }, 1200);

        const auto r2 = ct.reserveTurn(false, 1500);
        auto p2 = parseCaptionProtocolText("O: Line A\nLine B\nT: \xE8\xA1\x8C\xE4\xB8\x80\n\xE8\xA1\x8C\xE4\xBA\x8C", CaptionDisplayMode::Bilingual);
        reconcileCompletedFallbackChunk(ct, r2, false, CaptionDisplayMode::Bilingual, omniRoute,
                                        CaptionTurnOutcome{ true, p2, {} }, 1700);
        EXPECT_EQ(ct.segments().size(), static_cast<size_t>(3));
        EXPECT_EQ(ct.segments()[1].original, std::string("Line A"));
        EXPECT_EQ(ct.segments()[2].original, std::string("Line B"));

        const auto rSil = ct.reserveTurn(false, 2000);
        reconcileCompletedFallbackChunk(
            ct, rSil, false, CaptionDisplayMode::Bilingual, omniRoute,
            CaptionTurnOutcome{ true, parseCaptionProtocolText("O: [SILENCE]", CaptionDisplayMode::Bilingual), {} }, 2100);
        EXPECT_EQ(ct.segments().size(), static_cast<size_t>(3));

        const uint64_t maxBeforeClear = ct.segments().back().id;
        ct.clear();
        EXPECT_TRUE(ct.reserveTurn(false, 3000).pieceId > maxBeforeClear);
    }

    // 2) Out-of-order concurrent reserved turns preserve ascending timeline order across all 6 arrival permutations
    {
        std::vector<int> perm{ 0, 1, 2 };
        do {
            CaptionCenter ooo;
            const CaptionTurnReservation resv[3] = {
                ooo.reserveTurn(false, 1000, false),
                ooo.reserveTurn(true, 1200, false),
                ooo.reserveTurn(true, 1400, false)
            };
            for (int idx : perm) {
                CaptionAsrTurnUpdated ev;
                ev.turnId = resv[idx].turnId;
                ev.text = "Chunk " + std::to_string(idx);
                ev.isFinal = true;
                ev.nowMs = 1600;
                ooo.onAsrUpdated(ev);
            }
            const auto segs = ooo.segments();
            EXPECT_EQ(segs.size(), static_cast<size_t>(3));
            if (segs.size() == 3u) {
                EXPECT_TRUE(segs[0].id == resv[0].pieceId && segs[1].id == resv[1].pieceId && segs[2].id == resv[2].pieceId);
            }
        } while (std::next_permutation(perm.begin(), perm.end()));
    }

    // 3) Two-stage fallback -> LlmTranslationWatcher, sealForStop, OriginalOnly backfill cap (6), & targetLanguage retranslate
    {
        CaptionCenter fb("Simplified Chinese", CaptionDisplayMode::OriginalOnly, true);
        LlmTranslationWatcher watcher(fb);
        for (uint64_t i = 1; i <= 8; ++i) {
            fb.applyTurnUpdate(makeTurnUpd(i, "Sentence number " + std::to_string(i) + ".", true), 1000 + i * 100);
        }
        EXPECT_TRUE(watcher.drainEffects().empty());

        // Switching OriginalOnly -> Bilingual marks pieces older than last 6 as Skipped, dispatches
        // up to cloud maxConcurrency (5), and pulls the 6th piece automatically as slots complete
        fb.setDisplayMode(CaptionDisplayMode::Bilingual, 2500, /*maxBackfill=*/6);
        auto pending = watcher.drainEffects();
        EXPECT_EQ(countEffectKind(pending, CaptionLlmEffectKind::Submit), static_cast<size_t>(5));
        size_t totalSubmitted = 0;
        while (!pending.empty()) {
            for (const auto& eff : pending) {
                if (eff.kind != CaptionLlmEffectKind::Submit) continue;
                ++totalSubmitted;
                settleSimple(fb, eff.jobId, eff.pieceId, "ZH_" + std::to_string(eff.pieceId), false, true, 2600);
            }
            pending = watcher.drainEffects();
        }
        EXPECT_EQ(totalSubmitted, static_cast<size_t>(6));
        for (const auto& sg : fb.segments()) EXPECT_FALSE(sg.streaming);

        // Switching targetLanguage bumps epoch, cancels in-flight jobs, and retranslates up to maxRetranslate (4)
        fb.setTargetLanguage("Japanese", 3000, /*maxRetranslate=*/4);
        const auto jaEffects = watcher.drainEffects();
        EXPECT_EQ(countEffectKind(jaEffects, CaptionLlmEffectKind::Submit), static_cast<size_t>(4));
        fb.sealForStop(3100);
        watcher.resetInFlight();
        (void)watcher.drainEffects();
        watcher.reconcileNow(3200);
        EXPECT_TRUE(watcher.drainEffects().empty());
    }

    // 4) Context & TOON window builders, concurrent overlapping multi-turn ASR, & reopenFailedTranslations
    {
        CaptionCenter ct;
        LlmTranslationWatcher watcher(ct);
        ct.applyTurnUpdate(makeTurnUpd(101, "Speaker one is still talking", false), 1000);
        ct.applyTurnUpdate(makeTurnUpd(102, "Speaker two overlaps cleanly", false), 1100);
        ct.applyTurnUpdate(makeTurnUpd(101, "Speaker one is still talking now.", true), 1200);
        ct.applyTurnUpdate(makeTurnUpd(102, "Speaker two overlaps cleanly too.", true), 1300);
        EXPECT_EQ(ct.segments().size(), static_cast<size_t>(2));
        if (ct.segments().size() == 2u) {
            EXPECT_EQ(ct.segments()[0].original, std::string("Speaker one is still talking now."));
            EXPECT_EQ(ct.segments()[1].original, std::string("Speaker two overlaps cleanly too."));
        }
        (void)watcher.drainEffects();

        const uint64_t p0 = ct.segments()[0].id;
        const uint64_t p1 = ct.segments()[1].id;
        settleSimple(ct, 10, p0, "\xE8\xAE\xB2\xE8\x80\x85\xE4\xB8\x80\xE3\x80\x82", false, true, 1400);

        // Failed final job seals streaming -> reopenFailedTranslations re-arms watcher cleanly
        CaptionLlmProposalCompleted failEv;
        failEv.epoch = ct.epoch();
        failEv.jobId = 11;
        failEv.pieceId = p1;
        failEv.basedOnSourceRev = 2;
        failEv.ok = false;
        failEv.isFinalJob = true;
        failEv.nowMs = 1500;
        ct.onLlmProposalCompleted(failEv);
        (void)watcher.drainEffects();
        EXPECT_FALSE(ct.segments()[1].streaming);

        ct.reopenFailedTranslations(6, 1600);
        const auto retryEffs = watcher.drainEffects();
        EXPECT_EQ(countEffectKind(retryEffs, CaptionLlmEffectKind::Submit), static_cast<size_t>(1));

        EXPECT_TRUE(ct.buildRecentFinalizedSourcePrompt(2, 180, 0, 20000, 12000).empty()); // >12s expired
        const std::string reasoner = ct.buildContextReasonerTranscript(10, 1000);
        EXPECT_TRUE(reasoner.find("Speaker one is still talking now. -> \xE8\xAE\xB2\xE8\x80\x85\xE4\xB8\x80\xE3\x80\x82") != std::string::npos);
    }
}

void testCaptionReconcilerModelSplitAndMergePrev() {
    // 1) Multi-sentence TOON split (`splits[N]:`), open-tail remainder guard, LCS projection ("26"/"Saley"/Korean), & collapse unmount
    {
        CaptionCenter ct;
        LlmTranslationWatcher watcher(ct);
        ct.applyTurnUpdate(makeTurnUpd(1, "We lived in Spain for 26 years. Now I", false), 1000);
        const auto e0 = watcher.drainEffects();
        EXPECT_EQ(e0.size(), static_cast<size_t>(1));
        const uint64_t p0 = ct.segments()[0].id;

        // Open streaming turn with a 1-segment proposal leaving empty remainder updates in-place instead of prematurely splitting
        CaptionLlmProposalCompleted noRem;
        noRem.epoch = ct.epoch();
        noRem.jobId = e0[0].jobId;
        noRem.pieceId = p0;
        noRem.basedOnSourceRev = e0[0].basedOnSourceRev;
        noRem.sentSource = "We lived in Spain for 26 years. Now I";
        noRem.ok = true;
        noRem.isFinalJob = false;
        noRem.segments = { { "We lived in Spain for 26 years. Now I", "ZH_FULL", false } };
        noRem.nowMs = 1100;
        ct.onLlmProposalCompleted(noRem);
        EXPECT_EQ(ct.segments().size(), static_cast<size_t>(1));
        EXPECT_TRUE(ct.segments()[0].streaming);

        // Verified 2-sentence TOON split commits sentence 1 and immediately triggers a Submit effect on the spawned tail!
        CaptionLlmEffect splitEff = e0[0];
        splitEff.jobId = 2;
        CaptionLlmProposalCompleted splitProp;
        EXPECT_TRUE(parseCaptionToonWindowResponse(
            "merge: false\n"
            "splits[2]:\n"
            "  - s: We lived in Spain for 26 years.\n"
            "    translate: true\n"
            "    t: \xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE8\xA5\xBF\xE7\x8F\xAD\xE7\x89\x99\xE4\xBD\x8F\xE4\xBA\x86""26\xE5\xB9\xB4\xE3\x80\x82\n"
            "  - s: Now I\n"
            "    translate: true\n"
            "    t: \xE7\x8E\xB0\xE5\x9C\xA8\xE6\x88\x91",
            splitEff, false, true, "qwen4-35b-a3b", 1200, splitProp));
        ct.onLlmProposalCompleted(splitProp);
        EXPECT_EQ(ct.segments().size(), static_cast<size_t>(2));
        EXPECT_TRUE(!ct.segments()[0].streaming && ct.segments()[1].splitTail && ct.segments()[1].splitFromId == p0);
        CaptionPieceSnapshot dummyPrev;
        EXPECT_FALSE(ct.mergeCandidateFor(ct.segments()[1].id, dummyPrev, 1250, 6000));

        // Late ASR language metadata on an already-committed foreign split must not dirty or resubmit it,
        // while a polarity flip from ASR SameLanguage -> Foreign cleanly reopens and submits once without cancel loops
        ct.applyTurnUpdate(makeTurnUpd(1, "We lived in Spain for 26 years. Now I am back.", false, {}, "en"), 1300);
        auto langMetaEffs = watcher.drainEffects();
        for (const auto& eff : langMetaEffs) EXPECT_NE(eff.pieceId, p0);

        // ASR edits digits/spelling ("26"->"twenty-six", extends tail) -> `projectCaptionOffsets` preserves partition cleanly
        // and submits a single final re-translation on `p0` without zombie cancel-resubmits on subsequent notifies!
        ct.applyTurnUpdate(makeTurnUpd(1, "We lived in Spain for twenty-six years. Now I am back.", true, {}, "en"), 1400);
        EXPECT_EQ(ct.segments().size(), static_cast<size_t>(2));
        if (ct.segments().size() == 2u) {
            EXPECT_EQ(ct.segments()[0].original, std::string("We lived in Spain for twenty-six years."));
            EXPECT_EQ(ct.segments()[0].translation, std::string("\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE8\xA5\xBF\xE7\x8F\xAD\xE7\x89\x99\xE4\xBD\x8F\xE4\xBA\x86""26\xE5\xB9\xB4\xE3\x80\x82"));
            EXPECT_EQ(ct.segments()[1].original, std::string("Now I am back."));
        }
        const auto editedEffs = watcher.drainEffects();
        EXPECT_EQ(countEffectKind(editedEffs, CaptionLlmEffectKind::Submit), static_cast<size_t>(2));
        ct.applyTurnUpdate(makeTurnUpd(2, "Next turn arrives.", false, {}, "en"), 1500);
        const auto nextTurnEffs = watcher.drainEffects();
        for (const auto& eff : nextTurnEffs) EXPECT_NE(eff.pieceId, p0);

        // Collapsed non-tail partition unmount when ASR completely drops prefix + non-final vs final retraction
        CaptionCenter koCt;
        koCt.applyTurnUpdate(makeTurnUpd(62, "\xEC\x97\x86\xEC\x96\xB4 \xEB\x84\x88\xEB\x84\xA4 2\xEC\xB8\xB5 \xEC\x97\x86\xEC\x96\xB4", false), 5000);
        CaptionPieceSnapshot kp;
        EXPECT_TRUE(koCt.findPiece(koCt.segments()[0].id, kp));
        CaptionLlmProposalCompleted koSplit;
        koSplit.epoch = koCt.epoch(); koSplit.jobId = 1; koSplit.pieceId = kp.id;
        koSplit.basedOnSourceRev = kp.source.rev; koSplit.sentSource = kp.source.text;
        koSplit.ok = true; koSplit.isFinalJob = false;
        koSplit.segments = { { "\xEC\x97\x86\xEC\x96\xB4", "\xE6\xB2\xA1\xE6\x9C\x89", false } };
        koSplit.tailTranslation = "\xE4\xBD\xA0\xE4\xBB\xAC\xE4\xBA\x8C\xE6\xA5\xBC";
        koSplit.nowMs = 5100;
        koCt.onLlmProposalCompleted(koSplit);
        koCt.applyTurnUpdate(makeTurnUpd(62, "\xEC\x97\x86\xEC\x96\xB4. \xEB\x84\x88\xEB\x84\xA4 2\xEC\xB8\xB5 \xEC\x97\x86\xEC\x96\xB4?", false), 5200);
        EXPECT_EQ(koCt.segments().size(), static_cast<size_t>(2));
        if (koCt.segments().size() == 2u) {
            EXPECT_EQ(koCt.segments()[0].original, std::string("\xEC\x97\x86\xEC\x96\xB4."));
            EXPECT_EQ(koCt.segments()[1].original, std::string("\xEB\x84\x88\xEB\x84\xA4 2\xEC\xB8\xB5 \xEC\x97\x86\xEC\x96\xB4?"));
        }
        CaptionTurnUpdate nonFinRet = makeTurnUpd(62, "", /*isFinal=*/false);
        nonFinRet.retractOpenTurn = true;
        koCt.applyTurnUpdate(nonFinRet, 5300);
        EXPECT_TRUE(koCt.segments().size() == 1u && koCt.segments()[0].original == "\xEC\x97\x86\xEC\x96\xB4.");

        CaptionCenter dropCt;
        dropCt.applyTurnUpdate(makeTurnUpd(77, "Hallucinated prefix. Real spoken clause", false), 1000);
        CaptionPieceSnapshot dp;
        EXPECT_TRUE(dropCt.findPiece(dropCt.segments()[0].id, dp));
        CaptionLlmProposalCompleted dpSplit;
        dpSplit.epoch = dropCt.epoch(); dpSplit.jobId = 1; dpSplit.pieceId = dp.id;
        dpSplit.basedOnSourceRev = dp.source.rev; dpSplit.sentSource = dp.source.text;
        dpSplit.ok = true; dpSplit.isFinalJob = false;
        dpSplit.segments = { { "Hallucinated prefix.", "FAKE_TR", false } };
        dpSplit.tailTranslation = "REAL_TR"; dpSplit.nowMs = 1100;
        dropCt.onLlmProposalCompleted(dpSplit);
        EXPECT_EQ(dropCt.segments().size(), static_cast<size_t>(2));
        dropCt.applyTurnUpdate(makeTurnUpd(77, "Real spoken clause.", true), 1300);
        EXPECT_EQ(dropCt.segments().size(), static_cast<size_t>(1));
        EXPECT_EQ(dropCt.segments()[0].original, std::string("Real spoken clause."));
    }

    // 2) TOON `merge: true` (`glue: true`, pause gap, hallucinated `merge: true` on `prev_id == 0`, & `MergeCheckpoint` rollback)
    {
        CaptionCenter mp;
        LlmTranslationWatcher watcher(mp);
        mp.applyTurnUpdate(makeTurnUpd(10, "Because the cache", true), 1000);
        const uint64_t prevId = mp.segments()[0].id;
        (void)watcher.drainEffects();
        settleSimple(mp, 1, prevId, "CACHE_ZH", false, true, 4500);
        // Async translation at t=4500 must NOT mutate acoustic `sourceUpdatedAtMs == 1000`
        EXPECT_EQ(mp.segments()[0].sourceUpdatedAtMs, 1000ULL);

        // Onset at t=8000 is 7000ms > 6000ms after `sourceUpdatedAtMs=1000` -> NOT mergeable!
        CaptionCenter gapTest;
        gapTest.applyTurnUpdate(makeTurnUpd(1, "Because the cache", true), 1000);
        settleSimple(gapTest, 1, gapTest.segments()[0].id, "CACHE_ZH", false, true, 4500);
        gapTest.applyTurnUpdate(makeTurnUpd(2, "New sentence after silence.", true), 8000);
        CaptionPieceSnapshot prevSnap;
        EXPECT_FALSE(gapTest.mergeCandidateFor(gapTest.segments()[1].id, prevSnap, 8000, 6000));

        // Streaming turn within 6s folds into `prev`, then `retractOpenTurn` (`isFinal=true`) restores `MergeCheckpoint`
        // including original `source.updatedAtMs == 1000`!
        mp.applyTurnUpdate(makeTurnUpd(11, "hallucinated noise one", false), 1600);
        const auto mEffs = watcher.drainEffects();
        EXPECT_TRUE(!mEffs.empty() && mEffs.back().mergeablePieceId() == prevId);
        CaptionLlmProposalCompleted mProp;
        EXPECT_TRUE(parseCaptionToonWindowResponse(
            "merge: true\ntranslate: true\nt: BAD_MERGED_ZH",
            mEffs.back(), false, true, "qwen4-35b-a3b", 1700, mProp));
        mp.onLlmProposalCompleted(mProp);
        EXPECT_TRUE(mp.segments().size() == 1u && mp.segments()[0].mergedFromPrev);

        CaptionTurnUpdate retract11 = makeTurnUpd(11, "", true);
        retract11.retractOpenTurn = true;
        mp.applyTurnUpdate(retract11, 2000);
        EXPECT_TRUE(mp.segments().size() == 1u && !mp.segments()[0].mergedFromPrev);
        EXPECT_EQ(mp.segments()[0].original, std::string("Because the cache"));
        EXPECT_EQ(mp.segments()[0].translation, std::string("CACHE_ZH"));
        EXPECT_EQ(mp.segments()[0].sourceUpdatedAtMs, 1000ULL);

        // `glue: true` mid-token merge (`"5" + ".7G" -> "5.7G"`) + hallucinated `merge: true` on `prev_id == 0` rejection
        CaptionCenter glueCt;
        LlmTranslationWatcher glueW(glueCt);
        glueCt.applyTurnUpdate(makeTurnUpd(1, "Boost clock reaches 5", true), 1000);
        const auto gE1 = glueW.drainEffects();
        // Hallucinated `merge: true, translate: false` on first piece (`prev_id == 0`) rejects merge without marking foreign sameLanguage!
        CaptionLlmProposalCompleted badHalluc;
        EXPECT_TRUE(parseCaptionToonWindowResponse(
            "merge: true\ntranslate: false\nt: null", gE1[0], true, true, "qwen4-35b-a3b", 1100, badHalluc));
        glueCt.onLlmProposalCompleted(badHalluc);
        EXPECT_FALSE(glueCt.segments()[0].sameLanguage);
        const auto gRetry = glueW.drainEffects();
        EXPECT_EQ(countEffectKind(gRetry, CaptionLlmEffectKind::Submit), static_cast<size_t>(1));
        settleSimple(glueCt, gRetry[0].jobId, glueCt.segments()[0].id, "\xE5\x8A\xA0\xE9\x80\x9F\xE9\xA2\x91\xE7\x8E\x87\xE8\xBE\xBE\xE5\x88\xB0""5", false, true, 1150);
        (void)glueW.drainEffects();

        glueCt.applyTurnUpdate(makeTurnUpd(2, ".7G", true), 1400);
        const auto gE2 = glueW.drainEffects();
        CaptionLlmProposalCompleted glueProp;
        EXPECT_TRUE(parseCaptionToonWindowResponse(
            "merge: true\nglue: true\ntranslate: true\nt: \xE5\x8A\xA0\xE9\x80\x9F\xE9\xA2\x91\xE7\x8E\x87\xE8\xBE\xBE\xE5\x88\xB0""5.7G",
            gE2[0], true, true, "qwen4-35b-a3b", 1500, glueProp));
        glueCt.onLlmProposalCompleted(glueProp);
        EXPECT_EQ(glueCt.segments().size(), static_cast<size_t>(1));
        EXPECT_EQ(glueCt.segments()[0].original, std::string("Boost clock reaches 5.7G"));
    }
}

void testCaptionReconcilerSameLanguageAndPauseMerge() {
    // 1) Pure structured ASR metadata vs LLM TOON `translate: false` causality (zero content inspection!)
    {
        CaptionCenter bi("Simplified Chinese", CaptionDisplayMode::Bilingual, true);
        LlmTranslationWatcher watcher(bi);

        // Structured ASR `language="zh"` marks `sameLanguage` immediately with 0 LLM requests & `asrProvenSame == true`
        bi.applyTurnUpdate(makeTurnUpd(1, "\xE4\xBB\x8A\xE5\xA4\xA9\xE7\x94\xA8 Zen 4 \xE6\xB5\x8B\xE8\xAF\x95", false, {}, "zh"), 1000);
        EXPECT_TRUE(watcher.drainEffects().empty());
        EXPECT_TRUE(bi.segments().back().sameLanguage && bi.segments().back().asrProvenSame);
        EXPECT_TRUE(ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::Bilingual, bi.segments().back(), bi.segments().back().original, "").origIsPrimary);
        bi.applyTurnUpdate(makeTurnUpd(1, "\xE4\xBB\x8A\xE5\xA4\xA9\xE7\x94\xA8 Zen 4 \xE6\xB5\x8B\xE8\xAF\x95\xE3\x80\x82", true, {}, "zh"), 1300);
        EXPECT_TRUE(watcher.drainEffects().empty() && !bi.segments().back().streaming);

        // Structured ASR `language="yue"` (Cantonese) does NOT match `zh-Hans` -> submits to TOON LLM!
        bi.applyTurnUpdate(makeTurnUpd(2, "\xE9\x9D\x93\xE4\xBB\x94\xEF\xBC\x8C\xE9\x81\x8E\xE5\x9A\x9F\xE9\xA3\x9F\xE9\xA3\xAF\xE3\x80\x82", true, {}, "yue"), 1600);
        const auto yueEffs = watcher.drainEffects();
        EXPECT_EQ(countEffectKind(yueEffs, CaptionLlmEffectKind::Submit), static_cast<size_t>(1));
        settleSimple(bi, yueEffs[0].jobId, yueEffs[0].pieceId, "\xE5\xB8\x85\xE5\x93\xA5\xEF\xBC\x8C\xE8\xBF\x87\xE6\x9D\xA5\xE5\x90\x83\xE9\xA5\xAD\xE3\x80\x82", false, true, 1700);
        (void)watcher.drainEffects();

        // Tagless streaming speech: outdated pre-growth `translate: false` cannot mark newer code-switched speech `sameLanguage`;
        // extending an LLM-confirmed `sameLanguage` piece triggers a fresh TOON submit
        CaptionCenter cs;
        LlmTranslationWatcher csW(cs);
        cs.applyTurnUpdate(makeTurnUpd(10, "\xE8\xBF\x99\xE4\xB8\xAA", false), 2000);
        const auto e1 = csW.drainEffects();
        EXPECT_EQ(e1.size(), static_cast<size_t>(1));
        // Before job 1 returns, ASR appends English words (`rev` advances `1 -> 2`)
        cs.applyTurnUpdate(makeTurnUpd(10, "\xE8\xBF\x99\xE4\xB8\xAA feature in Python is awesome", false), 2200);
        CaptionLlmProposalCompleted staleSame;
        staleSame.epoch = cs.epoch(); staleSame.jobId = e1[0].jobId; staleSame.pieceId = e1[0].pieceId;
        staleSame.basedOnSourceRev = e1[0].basedOnSourceRev; staleSame.sentSource = "\xE8\xBF\x99\xE4\xB8\xAA";
        staleSame.ok = true; staleSame.sameLanguage = true; staleSame.nowMs = 2300;
        cs.onLlmProposalCompleted(staleSame);
        EXPECT_FALSE(cs.segments()[0].sameLanguage);
        const auto due2 = csW.tick(3100);
        EXPECT_EQ(countEffectKind(due2, CaptionLlmEffectKind::Submit), static_cast<size_t>(1));

        // 4-sentence mixed ZH+EN turn split cleanly via TOON `splits[4]:`
        CaptionCenter jk;
        LlmTranslationWatcher jkW(jk);
        const std::string mixed4 =
            "\xE8\xBF\x99\xE4\xB8\xAA\xE7\x89\x9B\xE8\x82\x89\xE5\x90\x83\xE5\x87\xBA\xE6\x9D\xA5\xE5\xBE\x88\xE6\x9A\x96\xE3\x80\x82"
            "Everything is coming together so well. "
            "\xE4\xB9\x9F\xE4\xB8\x8D\xE6\x98\xAF\xE7\x89\xB9\xE5\x88\xAB\xE8\xBE\xA3\xE3\x80\x82"
            "And the broth is rich.";
        jk.applyTurnUpdate(makeTurnUpd(43, mixed4, true), 3000);
        const auto jkEff = jkW.drainEffects();
        EXPECT_EQ(jkEff.size(), static_cast<size_t>(1));
        CaptionLlmProposalCompleted jkProp;
        EXPECT_TRUE(parseCaptionToonWindowResponse(
            "merge: false\n"
            "splits[4]:\n"
            "  - s: \xE8\xBF\x99\xE4\xB8\xAA\xE7\x89\x9B\xE8\x82\x89\xE5\x90\x83\xE5\x87\xBA\xE6\x9D\xA5\xE5\xBE\x88\xE6\x9A\x96\xE3\x80\x82\n"
            "    translate: false\n"
            "    t: null\n"
            "  - s: Everything is coming together so well.\n"
            "    translate: true\n"
            "    t: \xE4\xB8\x80\xE5\x88\x87\xE9\x83\xBD\xE8\x9E\x8D\xE5\x90\x88\xE5\xBE\x97\xE6\x81\xB0\xE5\x88\xB0\xE5\xA5\xBD\xE5\xA4\x84\xE3\x80\x82\n"
            "  - s: \xE4\xB9\x9F\xE4\xB8\x8D\xE6\x98\xAF\xE7\x89\xB9\xE5\x88\xAB\xE8\xBE\xA3\xE3\x80\x82\n"
            "    translate: false\n"
            "    t: null\n"
            "  - s: And the broth is rich.\n"
            "    translate: true\n"
            "    t: \xE8\x80\x8C\xE4\xB8\x94\xE6\xB1\xA4\xE5\xBA\x95\xE5\xBE\x88\xE6\xB5\x93\xE9\x83\x81\xE3\x80\x82",
            jkEff[0], true, true, "qwen4-35b-a3b", 3200, jkProp));
        jk.onLlmProposalCompleted(jkProp);
        EXPECT_EQ(jk.segments().size(), static_cast<size_t>(4));
        if (jk.segments().size() == 4u) {
            EXPECT_TRUE(jk.segments()[0].sameLanguage && jk.segments()[0].translation.empty());
            EXPECT_TRUE(!jk.segments()[1].sameLanguage && jk.segments()[1].translation == "\xE4\xB8\x80\xE5\x88\x87\xE9\x83\xBD\xE8\x9E\x8D\xE5\x90\x88\xE5\xBE\x97\xE6\x81\xB0\xE5\x88\xB0\xE5\xA5\xBD\xE5\xA4\x84\xE3\x80\x82");
            EXPECT_TRUE(jk.segments()[2].sameLanguage && jk.segments()[2].translation.empty());
            EXPECT_TRUE(!jk.segments()[3].sameLanguage && jk.segments()[3].translation == "\xE8\x80\x8C\xE4\xB8\x94\xE6\xB1\xA4\xE5\xBA\x95\xE5\xBE\x88\xE6\xB5\x93\xE9\x83\x81\xE3\x80\x82");
        }
    }

    // 2) LiveTranslate dual-track finality (`hasNativeTranslation`) never triggers Stage-2 LLM watcher
    {
        CaptionCenter lt("Simplified Chinese", CaptionDisplayMode::Bilingual, true);
        LlmTranslationWatcher ltW(lt);
        CaptionTurnUpdate u;
        u.turnId = 1;
        u.fullText = "Simultaneous speech stream";
        u.hasNativeTranslation = true;
        u.nativeTranslation = "\xE5\x90\x8C\xE4\xBC\xA0\xE8\xAF\xAD\xE9\x9F\xB3\xE6\xB5\x81";
        u.hasDualTrackFinality = true;
        u.inputFinalized = true;
        u.outputFinalized = false;
        lt.applyTurnUpdate(u, 1000);
        EXPECT_TRUE(ltW.drainEffects().empty());
        EXPECT_TRUE(lt.segments().size() == 1u && lt.segments()[0].streaming);
        u.outputFinalized = true;
        u.isFinal = true;
        lt.applyTurnUpdate(u, 1200);
        EXPECT_TRUE(ltW.drainEffects().empty() && !lt.segments()[0].streaming);
    }
}

void testCaptionRoutingAndSpeculativeGate() {
    // 1) 9-row resolveCaptionRoute table + SpeechRecognition catalog/auto-bind protection + testExternalAsrConnection
    {
        const auto& cat = getOfficialModelCatalog();
        bool foundAsr17 = false, foundAsr06 = false;
        for (const auto& e : cat) {
            if (e.id == "qwen3-asr-1.7b-q8_0" && e.role == ModelRole::SpeechRecognition) foundAsr17 = true;
            if (e.id == "qwen3-asr-0.6b-q8_0" && e.role == ModelRole::SpeechRecognition) foundAsr06 = true;
        }
        EXPECT_TRUE(foundAsr17 && foundAsr06 && isSpeechModelName("Qwen3-ASR-1.7B-Q8_0.gguf"));

        const std::wstring sandboxW = tempTestDirW() + L"hoverdict_caption_route_models_test";
        const std::string sandbox = wideToUtf8(sandboxW);
        std::error_code ec;
        std::filesystem::remove_all(fsPathFromUtf8(sandbox), ec);
        ensureDirRecursiveUtf8(sandbox);
        const std::string gguf = sandbox + "/qwen3-asr-0.6b-q8_0.gguf";
        const std::string mmproj = sandbox + "/mmproj-qwen3-asr-0.6b-f16.gguf";
        { std::ofstream(fsPathFromUtf8(gguf), std::ios::binary) << "GGUF"; }
        { std::ofstream(fsPathFromUtf8(mmproj), std::ios::binary) << "GGUF"; }

        ModelManager speechMm(sandboxW);
        std::string addedId, addErr;
        EXPECT_TRUE(speechMm.addManualModel("Qwen3-ASR 0.6B", gguf, mmproj, ModelRole::SpeechRecognition, false, addedId, addErr));
        auto scanned = speechMm.scanInstalledModels();
        EXPECT_TRUE(scanned.size() == 1u && !scanned[0].hasVision());

        AppConfig bindCfg;
        bindCfg.ai.provider = "builtin_local";
        EXPECT_TRUE(!autoBindInstalledLocalModelIfNeeded(bindCfg, speechMm) && bindCfg.ai.managedLlama.modelPath.empty());

        const std::wstring emptyDirW = tempTestDirW() + L"hoverdict_caption_empty_models_test";
        std::filesystem::remove_all(fsPathFromWide(emptyDirW), ec);
        ModelManager emptyMm(emptyDirW);

        std::atomic<int> transcribeHits{ 0 }, chatHits{ 0 };
        TestHttpMockServer extSrv;
        EXPECT_TRUE(extSrv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path == "/api/tags") {
                return MockHttpReply::json(200, R"({"models":[{"name":"whisper:large-v3"},{"name":"kokoro-tts:latest"},{"name":"custom-omni:4b"}]})");
            }
            if (req.path == "/api/show") {
                return MockHttpReply::json(200, R"({"capabilities":["completion","vision","audio"]})");
            }
            if (req.path == "/v1/audio/transcriptions") {
                ++transcribeHits;
                return MockHttpReply::json(200, R"({"text":"Hello from external Whisper"})");
            }
            if (req.path == "/v1/chat/completions") {
                ++chatHits;
                return MockHttpReply::json(404, R"({"error":"not supported"})");
            }
            return MockHttpReply::text(404, "not found");
        }));

        const auto det = LocalRuntimeManager::probeEndpointModels(extSrv.baseUrl());
        EXPECT_TRUE(det.found && det.isOllama);
        EXPECT_EQ(det.suggestedVlmModel, std::string("custom-omni:4b"));
        EXPECT_EQ(det.suggestedAsrModel, std::string("whisper:large-v3"));
        EXPECT_EQ(det.suggestedTtsModel, std::string("kokoro-tts:latest"));
        probeOllamaModelCapabilities(extSrv.baseUrl() + "/v1/chat/completions", "custom-omni:4b");
        EXPECT_TRUE(endpointModelSupportsOllamaAudio(extSrv.baseUrl() + "/v1/chat/completions", "custom-omni:4b"));

        struct RouteCase {
            const char* provider;
            std::string endpoint;
            const char* model;
            const char* transOverride;
            const char* extAsrMode;
            std::string extAsrEp;
            const char* extAsrModel;
            bool withInstalledSpeech;
            CaptionRouteKind wantKind;
            const char* wantTransModel;
            const char* wantFallbackModel;
        };
        const RouteCase routeTable[9] = {
            { "cloud_api", "https://generativelanguage.googleapis.com/v1beta/models", "gemini-3.6-flash", "", "", "", "", false,
              CaptionRouteKind::RealtimeGeminiLive, "gemini-3.6-flash", "gemini-3.5-flash-lite" },
            { "cloud_api", "https://generativelanguage.googleapis.com/v1beta/models", "gemini-4-pro", "", "", "", "", false,
              CaptionRouteKind::RealtimeGeminiLive, "gemini-3.5-flash-lite", "gemini-4-pro" },
            { "cloud_api", "https://generativelanguage.googleapis.com/v1beta/models", "gemini-3.6-flash", "gemini-3.5-flash-lite", "", "", "", false,
              CaptionRouteKind::RealtimeGeminiLive, "gemini-3.5-flash-lite", "gemini-3.6-flash" },
            { "cloud_api", "https://api.openai.com/v1/chat/completions", "gpt-4.1-mini", "", "", "", "", false,
              CaptionRouteKind::RealtimeOpenAi, "gpt-4.1-mini", "" },
            { "cloud_api", "https://openrouter.ai/api/v1/chat/completions", "google/gemini-3.5-flash-lite", "", "", "", "", false,
              CaptionRouteKind::SinglePassCloudAudio, "google/gemini-3.5-flash-lite", "" },
            { "cloud_api", "https://api.deepseek.com/chat/completions", "deepseek-chat", "", "", "", "", true,
              CaptionRouteKind::TwoStageLocalSpeech, "deepseek-chat", "" },
            { "external_local", extSrv.baseUrl() + "/v1/chat/completions", "custom-omni:4b", "", "", "", "", false,
              CaptionRouteKind::SinglePassLocalOmni, "", "" },
            { "external_local", extSrv.baseUrl() + "/v1/chat/completions", "custom-omni:4b", "", "external",
              extSrv.baseUrl() + "/v1/audio/transcriptions", "whisper-large-v3", false,
              CaptionRouteKind::TwoStageLocalSpeech, "custom-omni:4b", "" },
            { "builtin_local", "", "", "", "", "", "", false,
              CaptionRouteKind::Unconfigured, "", "" }
        };
        for (const auto& tc : routeTable) {
            AppConfig cfg;
            cfg.ai.enabled = true;
            cfg.ai.provider = tc.provider;
            if (std::string(tc.provider) == "cloud_api") {
                cfg.ai.cloudEndpoint = tc.endpoint;
                cfg.ai.cloudModel = tc.model;
                cfg.ai.cloudTranslateModel = tc.transOverride;
                cfg.ai.cloudApiKey = "sk-test";
            } else if (std::string(tc.provider) == "external_local") {
                cfg.ai.externalEndpoint = tc.endpoint;
                cfg.ai.externalModel = tc.model;
                cfg.ai.externalAsrMode = tc.extAsrMode;
                cfg.ai.externalAsrEndpoint = tc.extAsrEp;
                cfg.ai.externalAsrModel = tc.extAsrModel;
            }
            const auto r = resolveCaptionRoute(cfg, tc.withInstalledSpeech ? speechMm : emptyMm);
            EXPECT_EQ(static_cast<int>(r.kind), static_cast<int>(tc.wantKind));
            EXPECT_EQ(r.translateModel, std::string(tc.wantTransModel));
            EXPECT_EQ(r.translateFallbackModel, std::string(tc.wantFallbackModel));
        }

        AppConfig probeCfg;
        probeCfg.ai.enabled = true;
        probeCfg.ai.provider = "external_local";
        probeCfg.ai.externalEndpoint = extSrv.baseUrl() + "/v1/chat/completions";
        probeCfg.ai.externalModel = "custom-omni:4b";
        probeCfg.ai.externalAsrMode = "external";
        probeCfg.ai.externalAsrEndpoint = extSrv.baseUrl() + "/v1/audio/transcriptions";
        probeCfg.ai.externalAsrModel = "whisper-large-v3";
        std::string probeErr;
        EXPECT_TRUE(testExternalAsrConnection(probeCfg, probeErr) && probeErr.empty());
        EXPECT_TRUE(transcribeHits.load() == 1 && chatHits.load() == 0);

        extSrv.stop();
        std::filesystem::remove_all(fsPathFromUtf8(sandbox), ec);
        std::filesystem::remove_all(fsPathFromWide(emptyDirW), ec);
    }

    // 2) Reactive `LlmTranslationWatcher` pacing (cloud 0ms/900ms/400ms dwell, local 450ms/1600ms, speakerPaused, & PromoteToFinal)
    {
        CaptionCenter cloudCt;
        LlmTranslationWatcher cloudW(cloudCt, CaptionPacingPolicy::cloudDefault(), true);
        cloudCt.applyTurnUpdate(makeTurnUpd(1, "But I", false), 1000);
        auto e1 = cloudW.drainEffects();
        EXPECT_EQ(e1.size(), static_cast<size_t>(1));
        const uint64_t pid = e1[0].pieceId;

        cloudCt.applyTurnUpdate(makeTurnUpd(1, "But I still wanted", false), 1300);
        EXPECT_TRUE(cloudW.drainEffects().empty()); // In-flight job 1 active
        settleSimple(cloudCt, e1[0].jobId, pid, "\xE4\xBD\x86\xE6\x88\x91", false, false, 1650, e1[0].basedOnSourceRev, "But I");
        EXPECT_TRUE(cloudW.drainEffects().empty()); // Cadence (1900) & dwell (1650+400=2050) hold
        EXPECT_EQ(cloudW.nextDueMs(), 2050ULL);
        EXPECT_TRUE(cloudW.tick(2049).empty());
        auto e2 = cloudW.tick(2050);
        EXPECT_EQ(e2.size(), static_cast<size_t>(1));

        // Unchanged text on FINAL promotes in-flight job in-place (`PromoteToFinal`, 0 extra HTTP submits!)
        cloudCt.applyTurnUpdate(makeTurnUpd(1, "But I still wanted", true), 2100);
        auto promo = cloudW.drainEffects();
        EXPECT_TRUE(promo.size() == 1u && promo[0].kind == CaptionLlmEffectKind::PromoteToFinal);

        // Streaming LLM preview deltas on another turn past Piece 1's pacing deadline must NOT
        // strand Piece 1's Submit effect in outbox_ or clear nextDueMs()!
        CaptionCenter deltaCt;
        LlmTranslationWatcher deltaW(deltaCt, CaptionPacingPolicy::cloudDefault(), true);
        deltaCt.applyTurnUpdate(makeTurnUpd(1, "First speaker starts", false), 1000);
        auto de1 = deltaW.drainEffects();
        EXPECT_EQ(de1.size(), static_cast<size_t>(1));
        deltaCt.applyTurnUpdate(makeTurnUpd(1, "First speaker starts talking", false), 1200);
        settleSimple(deltaCt, de1[0].jobId, de1[0].pieceId, "\xE7\xAC\xAC\xE4\xB8\x80", false, false, 1300, de1[0].basedOnSourceRev, "First speaker starts");
        EXPECT_TRUE(deltaW.drainEffects().empty());
        EXPECT_EQ(deltaW.nextDueMs(), 1900ULL);
        deltaCt.applyTurnUpdate(makeTurnUpd(2, "Second turn overlaps", false), 1400);
        auto de2 = deltaW.drainEffects();
        EXPECT_EQ(de2.size(), static_cast<size_t>(1));
        deltaCt.onLlmStreamDelta(CaptionLlmStreamDelta{ deltaCt.epoch(), de2[0].jobId, de2[0].pieceId, "\xE7\xAC\xAC\xE4\xBA\x8C", false, 2000 });
        EXPECT_EQ(deltaW.nextDueMs(), 1900ULL);
        EXPECT_TRUE(deltaW.drainEffects().empty());
        auto deDue = deltaW.tick(2000);
        EXPECT_TRUE(deDue.size() == 1u && deDue[0].pieceId == de1[0].pieceId);

        // Local policy (firstDelay=450ms, cadence=1600ms, maxConcurrency=1) + immediate release on `speakerPaused`
        CaptionCenter locCt;
        LlmTranslationWatcher locW(locCt, CaptionPacingPolicy::localDefault(), true);
        locCt.applyTurnUpdate(makeTurnUpd(1, "Local step one", false), 1000);
        EXPECT_TRUE(locW.drainEffects().empty() && locW.nextDueMs() == 1450ULL);
        EXPECT_TRUE(locW.tick(1449).empty());
        const auto locE1 = locW.tick(1450);
        EXPECT_EQ(locE1.size(), static_cast<size_t>(1));

        // While the single local slot is busy, turn 2 waits (nextDueMs == 0 prevents busy spin) and launches once slot frees
        locCt.applyTurnUpdate(makeTurnUpd(2, "Paused turn fires immediately", false, {}, {}, /*paused=*/true), 2000);
        EXPECT_TRUE(locW.drainEffects().empty());
        EXPECT_EQ(locW.nextDueMs(), 0ULL);
        settleSimple(locCt, locE1[0].jobId, locE1[0].pieceId, "\xE6\x9C\xAC\xE5\x9C\xB0", false, false, 2100, locE1[0].basedOnSourceRev, "Local step one");
        const auto locE2 = locW.drainEffects();
        EXPECT_TRUE(locE2.size() == 1u && locE2[0].pieceId != locE1[0].pieceId);

        // ASR language flip ("zh" SameLanguage -> "en" Foreign) on an open turn cleanly submits once without cancel-looping
        CaptionCenter flipCt;
        LlmTranslationWatcher flipW(flipCt, CaptionPacingPolicy::cloudDefault(), true);
        flipCt.applyTurnUpdate(makeTurnUpd(1, "Hello world", false, {}, "zh"), 1000);
        EXPECT_TRUE(flipW.drainEffects().empty());
        flipCt.applyTurnUpdate(makeTurnUpd(1, "Hello world.", true, {}, "en"), 1100);
        const auto flipE1 = flipW.drainEffects();
        EXPECT_TRUE(flipE1.size() == 1u && flipE1[0].kind == CaptionLlmEffectKind::Submit);
        flipCt.applyTurnUpdate(makeTurnUpd(2, "Another line.", false, {}, "en"), 1200);
        const auto flipE2 = flipW.drainEffects();
        for (const auto& eff : flipE2) EXPECT_NE(eff.pieceId, flipE1[0].pieceId);
    }

    // 3) CaptionOrchestrator config/displayMode sync & stale jobId causality rejection
    {
        CaptionOrchestrator orch;
        AppConfig oCfg;
        oCfg.captionSource = "mic";
        oCfg.captionDisplayMode = "trans";
        orch.updateConfig(oCfg);
        EXPECT_TRUE(orch.snapshot().source == AudioCaptureSource::Microphone);
        EXPECT_TRUE(orch.snapshot().displayMode == CaptionDisplayMode::TranslationOnly);
        orch.setDisplayMode(CaptionDisplayMode::OriginalOnly, oCfg);
        EXPECT_TRUE(orch.snapshot().displayMode == CaptionDisplayMode::OriginalOnly);
        orch.setDisplayMode(CaptionDisplayMode::Bilingual, oCfg);
        EXPECT_TRUE(orch.snapshot().displayMode == CaptionDisplayMode::Bilingual);
        orch.shutdownBlocking();

        CaptionCenter ct;
        ct.applyTurnUpdate(makeTurnUpd(1, "We built a modular", true), 1000);
        const uint64_t seg1 = ct.segments()[0].id;
        settleSimple(ct, /*jobId=*/10, seg1, "\xE6\x88\x91\xE4\xBB\xAC\xE6\x9E\x84\xE5\xBB\xBA\xE4\xBA\x86\xE6\xA8\xA1\xE5\x9D\x97\xE5\x8C\x96", false, true, 5000);
        // Stale out-of-order jobId=9 (< appliedJobId=10) is rejected cleanly
        settleSimple(ct, /*jobId=*/9, seg1, "STALE_OVERWRITE", false, true, 5100);
        EXPECT_EQ(ct.segments()[0].translation, std::string("\xE6\x88\x91\xE4\xBB\xAC\xE6\x9E\x84\xE5\xBB\xBA\xE4\xBA\x86\xE6\xA8\xA1\xE5\x9D\x97\xE5\x8C\x96"));
    }
}
