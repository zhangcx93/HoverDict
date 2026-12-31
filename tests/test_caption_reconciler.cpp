#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/ai_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "app/app_services.h"
#include "caption/caption_client.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_orchestrator.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/key_codes.h"
#include "input/hotkey_state.h"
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
    uint64_t turnId, std::string fullText, bool isFinal, bool atomic = false,
    std::string stablePrefix = {}, std::string lang = {}, bool paused = false) {
    CaptionTurnUpdate u;
    u.turnId = turnId;
    u.stablePrefix = isFinal && stablePrefix.empty() ? fullText : std::move(stablePrefix);
    u.fullText = std::move(fullText);
    u.isFinal = isFinal;
    u.atomicTurnRow = atomic;
    u.detectedLanguageCode = std::move(lang);
    u.speakerPaused = paused;
    return u;
}

bool hasActionFor(const std::vector<RealtimeSegmentAction>& acts,
                  uint64_t segId,
                  bool wantFinal,
                  bool wantCancel = false) {
    for (const auto& a : acts) {
        if (a.segId == segId && a.isFinal == wantFinal && a.cancelOnly == wantCancel) return true;
    }
    return false;
}

} // namespace

void testCaptionReconcilerTurnLifecycleInvariants() {
    // 1) REST/fallback O:/T: protocol, monotonic IDs across clear(), lazy [SILENCE], & newline post-hoc split
    {
        auto p1 = parseCaptionProtocolText(
            "O: We need to optimize the latency.\nT: \xE6\x88\x91\xE4\xBB\xAC\xE9\x9C\x80\xE8\xA6\x81\xE4\xBC\x98\xE5\x8C\x96\xE5\xBB\xB6\xE8\xBF\x9F\xE3\x80\x82",
            CaptionDisplayMode::Bilingual);
        EXPECT_TRUE(p1.sawStructuredTag && !p1.explicitlyEmpty && !p1.explicitSameLanguage);
        EXPECT_EQ(p1.original, std::string("We need to optimize the latency."));
        EXPECT_EQ(p1.translation, std::string("\xE6\x88\x91\xE4\xBB\xAC\xE9\x9C\x80\xE8\xA6\x81\xE4\xBC\x98\xE5\x8C\x96\xE5\xBB\xB6\xE8\xBF\x9F\xE3\x80\x82"));
        EXPECT_TRUE(parseCaptionProtocolText("O:\nT:", CaptionDisplayMode::Bilingual).explicitlyEmpty);

        CaptionSegment longComma;
        longComma.id = 99;
        longComma.original = "When official subtitles are missing on a fast keynote, captions stay whole without comma chopping.";
        longComma.translation = "\xE5\xBD\x93\xE7\x9B\xB4\xE6\x92\xAD\xE7\xBC\xBA\xE5\xB0\x91\xE5\xAD\x97\xE5\xB9\x95\xE6\x97\xB6\xEF\xBC\x8C\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xE4\xB8\x8D\xE4\xBC\x9A\xE5\x9C\xA8\xE9\x80\x97\xE5\x8F\xB7\xE5\xA4\x84\xE8\xA2\xAB\xE5\x88\x87\xE6\x96\xAD\xE3\x80\x82";
        EXPECT_EQ(splitModelNewlineSegments(longComma).size(), static_cast<size_t>(1));

        CaptionReconciler rec;
        const uint64_t s1 = rec.beginSegment(false, 1000);
        rec.finalizeSegment(s1, p1, 1200);
        const uint64_t s2 = rec.beginSegment(true, 1500);
        auto p2 = parseCaptionProtocolText("O: Line A\nLine B\nT: \xE8\xA1\x8C\xE4\xB8\x80\n\xE8\xA1\x8C\xE4\xBA\x8C", CaptionDisplayMode::Bilingual);
        rec.updateStreamingSegment(s2, p2, 1600);
        rec.finalizeSegment(s2, p2, 1700, true, /*allowPostHocSplit=*/true);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(3));
        EXPECT_EQ(rec.segments()[1].original, std::string("Line A"));
        EXPECT_EQ(rec.segments()[2].original, std::string("Line B"));
        EXPECT_TRUE(rec.buildRollingContextBlock(3).find("optimize the latency") != std::string::npos);
        EXPECT_TRUE(rec.buildRollingContextBlock(3).find("\xE6\x88\x91\xE4\xBB\xAC") == std::string::npos);

        const uint64_t sSilent = rec.allocatePendingSegmentId();
        rec.finalizeSegment(sSilent, parseCaptionProtocolText("O: [SILENCE]", CaptionDisplayMode::Bilingual), 2000, false, false);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(3));

        const uint64_t sLazy = rec.allocatePendingSegmentId();
        auto pLazy = parseCaptionProtocolText("O: Crisp live audio.\nT: \xE6\xB8\x85\xE6\x99\xB0\xE9\x9F\xB3\xE9\xA2\x91\xE3\x80\x82", CaptionDisplayMode::Bilingual);
        EXPECT_TRUE(rec.upsertStreamingSegment(sLazy, false, pLazy, 2200));
        rec.finalizeSegment(sLazy, pLazy, 2300, false, false);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(4));

        const uint64_t maxBeforeClear = rec.segments().back().id;
        rec.clear();
        EXPECT_TRUE(rec.beginSegment(false, 3000) > maxBeforeClear);
    }

    // 2) Out-of-order concurrent REST chunks preserve ascending segId across all 6 arrival permutations
    {
        std::vector<int> perm{ 0, 1, 2 };
        do {
            CaptionReconciler ooo;
            const uint64_t ids[3] = {
                ooo.prepareTurnContext(false, 1000, true).targetSegmentId,
                ooo.prepareTurnContext(true, 1200, true).targetSegmentId,
                ooo.prepareTurnContext(true, 1400, true).targetSegmentId
            };
            for (int idx : perm) {
                EXPECT_TRUE(ooo.upsertSegmentOriginalDraft(ids[idx], idx > 0, "Chunk " + std::to_string(idx), false, 1600));
            }
            EXPECT_EQ(ooo.segments().size(), static_cast<size_t>(3));
            EXPECT_TRUE(ooo.segments()[0].id == ids[0] && ooo.segments()[1].id == ids[1] && ooo.segments()[2].id == ids[2]);
        } while (std::next_permutation(perm.begin(), perm.end()));
    }

    // 3) reconcileCompletedFallbackChunk, allowExtendStreamingTail, sealSessionForStop, & OriginalOnly O: backfill
    {
        CaptionReconciler fbRec;
        const uint64_t fbSeg = fbRec.allocatePendingSegmentId();
        ResolvedCaptionRoute twoStage;
        twoStage.kind = CaptionRouteKind::TwoStageLocalSpeech;
        twoStage.translateEndpoint = "http://127.0.0.1:18080/v1/chat/completions";
        twoStage.translateModel = "local-llm";
        CaptionTurnOutcome okOut{ true, ParsedCaptionTurn{ "Fast local speech stage one", "", true, false, false }, {} };
        std::vector<RealtimeSegmentAction> fbActs;
        bool notifyCtx = false;
        reconcileCompletedFallbackChunk(fbRec, fbSeg, false, false, CaptionDisplayMode::Bilingual,
                                        twoStage, okOut, 2000, fbActs, notifyCtx);
        EXPECT_EQ(fbActs.size(), static_cast<size_t>(1));
        EXPECT_TRUE(!notifyCtx && fbRec.segments().size() == 1u && fbRec.segments()[0].streaming);
        EXPECT_TRUE(fbRec.prepareTurnContext(true, 2500, true, /*allowExtendStreamingTail=*/true).extendingExistingSegment);
        EXPECT_FALSE(fbRec.prepareTurnContext(true, 2500, true, /*allowExtendStreamingTail=*/false).extendingExistingSegment);

        fbRec.sealSessionForStop(2700);
        EXPECT_FALSE(fbRec.segments()[0].streaming);
        const uint64_t zhId = fbRec.beginSegment(false, 2800);
        fbRec.finalizeSegment(zhId, parseCaptionProtocolText("O: \xE7\xBA\xAF\xE4\xB8\xAD\xE6\x96\x87\nT: [SAME]", CaptionDisplayMode::Bilingual), 2900);
        const uint64_t origOnlyId = fbRec.beginSegment(false, 3000);
        auto pOrigOnly = parseCaptionProtocolText("O: Foreign speech in OriginalOnly.", CaptionDisplayMode::OriginalOnly);
        EXPECT_TRUE(pOrigOnly.sawStructuredTag && !pOrigOnly.explicitSameLanguage);
        fbRec.finalizeSegment(origOnlyId, pOrigOnly, 3100);
        EXPECT_FALSE(fbRec.segments().back().sameLanguage);
        const auto backfill = fbRec.collectUntranslatedRecent(4);
        EXPECT_EQ(backfill.size(), static_cast<size_t>(2));
        if (backfill.size() == 2u) {
            EXPECT_EQ(backfill[0].segId, fbSeg);
            EXPECT_EQ(backfill[1].segId, origOnlyId);
        }
    }

    // 4) Context & prompt builders: 60s topic gap, post-hoc [id1, id3, id2], no-`=>` reasoner, 12s ASR expiry & open-turn exclusion
    {
        CaptionReconciler ctxRec;
        std::vector<RealtimeSegmentAction> ctxActs;
        auto addDone = [&](uint64_t tid, const std::string& orig, const std::string& tr, uint64_t ts, bool finishTrans = true) {
            ctxRec.applyTurnUpdate(CaptionTurnUpdate{ tid, orig, orig, true, false, "", true }, ts, true, ctxActs);
            const uint64_t sid = ctxRec.segments().back().id;
            if (finishTrans) ctxRec.updateSegmentTranslation(sid, tr, true, ts);
            return sid;
        };
        addDone(1, "Old topic before pause.", "OLD_TR", 10000);
        const uint64_t id1 = addDone(2, "Alpha one. Beta two.", "", 75000, /*finishTrans=*/false);
        const uint64_t id2 = addDone(3, "Gamma three.", "G_TR", 78000);
        uint64_t dId = 0; std::string dOrig;
        EXPECT_TRUE(ctxRec.applyModelCommittedSplitAndLive(
            id1, { { "Alpha one.", "A_ZH" }, { "Beta two.", "B_ZH" } }, "", false, true, 78500, dId, dOrig));
        EXPECT_EQ(ctxRec.segments().size(), static_cast<size_t>(4));
        EXPECT_TRUE(ctxRec.segments()[2].id > id2);

        const std::string leanCtx = ctxRec.buildPriorDialogueContext(id2, 3, 220, 80000, 30000, /*includeTranslations=*/false);
        EXPECT_TRUE(leanCtx.find("Beta two.") != std::string::npos && leanCtx.find("=>") == std::string::npos);
        EXPECT_TRUE(leanCtx.find("Old topic") == std::string::npos);

        const std::string biCtx = ctxRec.buildPriorDialogueContext(id2, 5, 420, 80000, 45000, /*includeTranslations=*/true);
        EXPECT_TRUE(biCtx.find("Alpha one. => A_ZH") != std::string::npos);
        EXPECT_TRUE(biCtx.find("Beta two. => B_ZH") != std::string::npos);
        EXPECT_TRUE(biCtx.find("Old topic") == std::string::npos);
        const auto pairs = ctxRec.collectRecentFinalizedPairs(id2, 3, 80000, 45000);
        EXPECT_EQ(pairs.size(), static_cast<size_t>(2));
        if (pairs.size() == 2u) EXPECT_EQ(pairs[1].orig, std::string("Beta two."));

        const std::string reasonerTx = ctxRec.buildContextReasonerTranscript(10, 1000);
        EXPECT_TRUE(reasonerTx.find("- Gamma three.") != std::string::npos && reasonerTx.find("=>") == std::string::npos);

        EXPECT_TRUE(ctxRec.buildAsrContinuationPrompt(180, 0, 95000).empty()); // >12s expired
        std::vector<RealtimeSegmentAction> openActs;
        ctxRec.applyTurnUpdate(makeTurnUpd(9, "Open first. Open second tail", false), 82000, false, openActs);
        const std::string cont = ctxRec.buildAsrContinuationPrompt(180, 0, 82500);
        EXPECT_TRUE(cont.find("Gamma three.") != std::string::npos && cont.find("Open") == std::string::npos);
    }

    // 5) Realtime turn lifecycle: heavy rewrite, period<->comma healing & cancelOnly, stablePrefix, 1-frame glitch,
    //    retracted breath tail, silent ASR reset, atomicTurnRow=false split, allowShorter hold, & target-lang retranslate
    {
        CaptionReconciler rec;
        std::vector<RealtimeSegmentAction> acts;
        EXPECT_TRUE(rec.applyTurnUpdate(makeTurnUpd(1, "Tell her. First draft sentence. Third tail", false), 1000, true, acts));
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(3));
        const uint64_t id0 = rec.segments()[0].id, id1 = rec.segments()[1].id, id2 = rec.segments()[2].id;
        rec.updateSegmentTranslation(id0, "ZH_0", true, 1050);
        rec.updateSegmentTranslation(id1, "ZH_1", false, 1060, true);

        // Period->comma merge + heavy rewrite consolidates 3->2 slots in-place & emits cancelOnly on id2
        EXPECT_TRUE(rec.applyTurnUpdate(makeTurnUpd(1, "Tell her, completely rewritten middle clause. Third tail grows", false), 1200, true, acts));
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
        EXPECT_TRUE(rec.segments()[0].id == id0 && rec.segments()[1].id == id1);
        EXPECT_EQ(rec.segments()[0].translation, std::string("ZH_0"));
        EXPECT_TRUE(hasActionFor(acts, id2, true, /*wantCancel=*/true));

        // stablePrefix locks slot 0 once; next frame touches ONLY slot 1; oversized <draft> omitted when splitting open row
        EXPECT_TRUE(rec.applyTurnUpdate(makeTurnUpd(1, "Tell her, completely rewritten middle clause. Third tail grows.", false, false,
                                                    "Tell her, completely rewritten middle clause."), 1400, true, acts));
        EXPECT_TRUE(hasActionFor(acts, id0, /*wantFinal=*/true, false));
        EXPECT_TRUE(rec.applyTurnUpdate(makeTurnUpd(1, "Tell her, completely rewritten middle clause. Third tail grows now.", true), 1600, true, acts));
        EXPECT_TRUE(!hasActionFor(acts, id0, true, false) && hasActionFor(acts, id1, true, false));

        // 1-frame multi-sentence glitch collapses & self-corrects; retracted 1-word breath tail discarded on FINAL
        EXPECT_TRUE(rec.applyRealtimeInterim("10^6. * N <= 10^5. * N log N. care what?", 2000, true, acts));
        const uint64_t gSlot = rec.segments()[2].id;
        EXPECT_TRUE(rec.applyRealtimeInterim("I think consciousness. Um", 2300, true, acts));
        auto gFin = rec.commitRealtimeFinal("I think consciousness matters.", 2600, true);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(3));
        EXPECT_EQ(rec.segments()[2].id, gSlot);
        EXPECT_EQ(rec.segments()[2].original, std::string("I think consciousness matters."));
        EXPECT_TRUE(hasActionFor(gFin, gSlot, /*wantFinal=*/true, /*wantCancel=*/false));

        // Silent ASR reset under same turnId after committed split seals old turn instead of eating speech
        CaptionReconciler rst;
        rst.applyTurnUpdate(makeTurnUpd(7, "Hey guys, interviewing people in Tokyo today. Okay", false, true), 1000, true, acts);
        rst.applyTurnUpdate(makeTurnUpd(7, "Hey guys, interviewing people in Tokyo today. Okay let's start.", false, true), 1100, true, acts);
        uint64_t liveId = 0; std::string liveOrig;
        EXPECT_TRUE(rst.applyModelCommittedSplitAndLive(
            rst.segments()[0].id, { { "Hey guys, interviewing people in Tokyo today.", "ZH" } }, "TAIL", false, false, 1200, liveId, liveOrig));
        rst.applyTurnUpdate(makeTurnUpd(7, "Overwatch 2 FPS", false, true), 1400, true, acts);
        EXPECT_TRUE(rst.segments().size() >= 3u && rst.segments().back().original == "Overwatch 2 FPS");

        // atomicTurnRow=false live + final split
        CaptionReconciler naRec;
        naRec.applyTurnUpdate(makeTurnUpd(8, "Because cache warmed, latency dropped", false, false), 1000, true, acts);
        const uint64_t naId = naRec.segments()[0].id;
        EXPECT_TRUE(naRec.applyModelCommittedSplitAndLive(
            naId, { { "Because cache warmed,", "ZH_A" } }, "ZH_B", false, false, 1100, liveId, liveOrig));
        naRec.applyTurnUpdate(makeTurnUpd(8, "Because cache warmed, latency dropped. Next", false, false,
                                          "Because cache warmed, latency dropped."), 1200, true, acts);
        EXPECT_TRUE(naRec.applyModelCommittedSplitAndLive(
            naId, { { "Because cache warmed, latency dropped.", "ZH_AB" } }, "", false, true, 1300, liveId, liveOrig));

        // updateSegmentTranslation allowShorter hold/apply, late speculative rejection on sameLanguage, & target-lang retranslate
        CaptionReconciler trRec;
        trRec.applyRealtimeInterim("The bank was closed", 1000, true, acts);
        const uint64_t tid = trRec.segments()[0].id;
        const std::string draftLong = "\xE8\xBF\x99\xE5\xAE\xB6\xE9\x93\xB6\xE8\xA1\x8C\xE5\xBD\x93\xE6\x97\xB6\xE5\xB7\xB2\xE7\xBB\x8F\xE5\x85\xB3\xE9\x97\xA8\xE4\xBA\x86";
        EXPECT_TRUE(trRec.updateSegmentTranslation(tid, draftLong, false, 1100, true));
        EXPECT_FALSE(trRec.updateSegmentTranslation(tid, "\xE6\xB2\xB3\xE5\xB2\xB8", false, 1200, /*allowShorter=*/false));
        EXPECT_FALSE(trRec.updateSegmentTranslation(tid, "\xE4\xB8\xBA\xE4\xBA\x86\xE5\xAE\x89\xE5\x85\xA8\xE8\xB5\xB7\xE8\xA7\x81\xE6\xB2\xB3\xE5\xB2\xB8\xE7\x8E\xB0\xE5\x9C\xA8\xE5\xB7\xB2\xE7\xBB\x8F", false, 1250, false));
        EXPECT_EQ(trRec.segments()[0].translation, draftLong);
        EXPECT_TRUE(trRec.updateSegmentTranslation(tid, "\xE6\xB2\xB3\xE5\xB2\xB8\xE5\xB7\xB2\xE5\x85\xB3\xE9\x97\xAD", false, 1300, /*allowShorter=*/true));
        trRec.commitRealtimeFinal("The bank was closed.", 1400, true);
        EXPECT_TRUE(trRec.updateSegmentTranslation(tid, "\xE6\xB2\xB3\xE5\xB2\xB8\xE5\xB7\xB2\xE5\x85\xB3\xE9\x97\xAD\xE3\x80\x82", true, 1500, true));

        auto sSame = trRec.commitRealtimeFinal("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE5\xA5\xBD\xE3\x80\x82", 1600, true);
        trRec.clearSegmentTranslationAndFinish(sSame[0].segId);
        EXPECT_FALSE(trRec.updateSegmentTranslation(sSame[0].segId, "STALE_DRAFT", false, 1700));
        EXPECT_TRUE(trRec.segments().back().sameLanguage && trRec.segments().back().translation.empty());

        const auto reActs = trRec.prepareTargetLanguageRetranslate(6, true);
        EXPECT_EQ(reActs.size(), static_cast<size_t>(2));
        if (reActs.size() == 2u) EXPECT_TRUE(reActs[1].priorContext.find("=>") == std::string::npos);
        EXPECT_TRUE(!trRec.segments()[1].sameLanguage && trRec.segments()[0].streaming);
    }
}

void testCaptionReconcilerModelSplitAndMergePrev() {
    // 1) Stage-2 semantic split, LA-2 progressive confirmation, 1-frame hallucination hold, & 0ms speakerPaused release
    {
        CaptionReconciler laRec;
        std::vector<RealtimeSegmentAction> acts;
        const std::string hall = "* Draft 1: \"I'm not sure\" *";
        laRec.applyTurnUpdate(makeTurnUpd(1, hall + " \xEC\x95\x84 \xEC\x9A\xB0\xEB\xA6\xAC", false, true), 1000, true, acts);
        const uint64_t hId = laRec.segments()[0].id;
        uint64_t outId = 0; std::string outOrig;
        // 1-frame speculative split holds mutable in-place; real Korean FINAL overwrites with 0 leaked rows
        EXPECT_TRUE(laRec.applyModelCommittedSplitAndLive(hId, { { hall, "FAKE_ZH" } }, "KO_ZH", false, false, 1100, outId, outOrig));
        EXPECT_TRUE(laRec.segments().size() == 1u && outId == hId && laRec.segments()[0].streaming);
        laRec.applyTurnUpdate(makeTurnUpd(1, "\xEC\x95\x84 \xEC\x9A\xB0\xEB\xA6\xAC \xEB\x98\x90 \xEC\x99\x94\xEB\x84\xA4.", true, true), 1300, true, acts);
        EXPECT_TRUE(laRec.segments().size() == 1u && laRec.segments()[0].original.find("Draft 1") == std::string::npos);

        // Stale live (!isFinalJob) 1-line non-splitting job or incomplete-tail split on closed segment is rejected
        std::string rejReason;
        EXPECT_FALSE(laRec.applyModelCommittedSplitAndLive(
            hId, { { "\xEC\x95\x84 \xEC\x9A\xB0\xEB\xA6\xAC \xEB\x98\x90 \xEC\x99\x94\xEB\x84\xA4.", "ZH" } }, "", false, false, 1400, outId, outOrig, &rejReason));
        EXPECT_EQ(rejReason, std::string("not_open_slot"));
        EXPECT_FALSE(laRec.applyModelCommittedSplitAndLive(
            hId, { { "\xEC\x95\x84 \xEC\x9A\xB0\xEB\xA6\xAC", "ZH" } }, "", false, false, 1410, outId, outOrig, &rejReason));
        EXPECT_EQ(rejReason, std::string("incomplete_closed_tail"));

        // LA-2 progressive [S1, S2] with homophone repair ("Weasel"->"Wiesel") commits S1 while holding brand-new S2
        CaptionReconciler progRec;
        progRec.applyTurnUpdate(makeTurnUpd(2, "We met Weasel yesterday. Today", false, true), 1000, true, acts);
        progRec.applyTurnUpdate(makeTurnUpd(2, "We met Weasel yesterday. Today we ship it. Next", false, true), 1300, true, acts);
        EXPECT_TRUE(progRec.applyModelCommittedSplitAndLive(
            progRec.segments()[0].id,
            { { "We met Wiesel yesterday.", "ZH_1" }, { "Today we ship it.", "ZH_2" } },
            "ZH_3", false, false, 1400, outId, outOrig));
        EXPECT_EQ(progRec.segments().size(), static_cast<size_t>(2));
        EXPECT_TRUE(!progRec.segments()[0].streaming && progRec.segments()[0].original == "We met Wiesel yesterday.");
        EXPECT_TRUE(progRec.segments()[1].streaming && progRec.segments()[1].splitTail);
        // LLM-committed splitTail row MUST NEVER offer <prev> merge!
        uint64_t candId = 0; std::string candOrig;
        EXPECT_FALSE(progRec.queryMergePrevCandidate(progRec.segments()[1].id, 1500, 6000, candId, candOrig));

        // 0ms speakerPaused release of held frame-1 split + clean discard of retracted trailing words on FINAL
        CaptionReconciler pauseRel;
        pauseRel.applyTurnUpdate(makeTurnUpd(3, "First clause settled. Trailing words", false, true), 2000, true, acts);
        const uint64_t pId = pauseRel.segments()[0].id;
        EXPECT_TRUE(pauseRel.applyModelCommittedSplitAndLive(pId, { { "First clause settled.", "ZH_1" } }, "ZH_T", false, false, 2100, outId, outOrig));
        EXPECT_EQ(pauseRel.segments().size(), static_cast<size_t>(1));
        pauseRel.applyTurnUpdate(makeTurnUpd(3, "First clause settled. Trailing words", false, true, {}, {}, /*paused=*/true), 2200, true, acts);
        EXPECT_EQ(pauseRel.segments().size(), static_cast<size_t>(2));
        pauseRel.applyTurnUpdate(makeTurnUpd(3, "First clause settled.", true, true), 2400, true, acts);
        EXPECT_EQ(pauseRel.segments().size(), static_cast<size_t>(1));
    }

    // 2) merge_prev: "26"->"twenty-six" byte decoupling, prev.streaming candidate, 18s turn vs 15s pause gap,
    //    stutter/filler merge, [S1, S1] & <ctx>-bleed grounding guards, and tail-only translation rejection
    {
        CaptionReconciler expRec;
        std::vector<RealtimeSegmentAction> acts;
        expRec.applyTurnUpdate(makeTurnUpd(1, "We lived in Spain for 26 years. Now", false, true), 1000, true, acts);
        expRec.applyTurnUpdate(makeTurnUpd(1, "We lived in Spain for 26 years. Now I", false, true), 1200, true, acts);
        uint64_t tailId = 0; std::string tailOrig;
        EXPECT_TRUE(expRec.applyModelCommittedSplitAndLive(
            expRec.segments()[0].id, { { "We lived in Spain for twenty-six years.", "ZH_26" } }, "ZH_NOW", false, false, 1300, tailId, tailOrig));
        expRec.applyTurnUpdate(makeTurnUpd(1, "We lived in Spain for 26 years. Now I am back", false, true), 1450, true, acts);
        EXPECT_EQ(expRec.segments()[1].original, std::string("Now I am back"));

        // prev.streaming == true candidate + inter-turn pause gap (0.5s pause + 18s turn qualifies; 15s pause rejected)
        CaptionReconciler ageRec;
        ageRec.applyTurnUpdate(makeTurnUpd(10, "He also received", true, true), 1000, true, acts);
        const uint64_t prevId = ageRec.segments()[0].id;
        EXPECT_TRUE(ageRec.segments()[0].streaming);
        ageRec.applyTurnUpdate(makeTurnUpd(11, "an engineering diploma", false, true), 1500, true, acts);
        const uint64_t curId = ageRec.segments()[1].id;
        uint64_t qPrev = 0; std::string qOrig;
        EXPECT_TRUE(ageRec.queryMergePrevCandidate(curId, 1600, 12000, qPrev, qOrig) && qPrev == prevId);
        ageRec.updateSegmentTranslation(prevId, "PREV_ZH", true, 1650);
        ageRec.applyTurnUpdate(makeTurnUpd(11, "an engineering diploma in Paris in 1983 and joined Bell Labs.", true, true), 19500, true, acts);
        EXPECT_TRUE(ageRec.queryMergePrevCandidate(curId, 19500, 12000, qPrev, qOrig));

        CaptionReconciler gapRec;
        gapRec.applyTurnUpdate(makeTurnUpd(1, "He also received", true, true), 1000, true, acts);
        gapRec.applyTurnUpdate(makeTurnUpd(2, "New topic after silence.", true, true), 16500, true, acts);
        EXPECT_FALSE(gapRec.queryMergePrevCandidate(gapRec.segments()[1].id, 16500, 12000, qPrev, qOrig));

        // Grounding guards: [S1, S1] duplicate & <ctx> prefix/suffix bleed rejected; stutter/filler merge & tail-only guard
        EXPECT_FALSE(areCommittedLinesGroundedInSource(
            "Yes, I completely agree with that. Let's move on.",
            { { "Yes, I completely agree with that.", "A" }, { "Yes, I completely agree with that.", "A" } }));
        EXPECT_TRUE(areCommittedLinesGroundedInSource(
            "Yes, I agree. Yes, I agree.", { { "Yes, I agree.", "A" }, { "Yes, I agree.", "A" } }));
        EXPECT_FALSE(areCommittedLinesGroundedInSource(
            "Yeah, if the dominant pig presses the lever, he rushes across.",
            { { "Earlier subordinate pig sentence from ctx that Yeah, if the dominant pig presses the lever, he rushes across.", "BAD" } }));
        EXPECT_TRUE(areCommittedLinesGroundedInSource(
            "Road hug is surprisingly strong on this map.", { { "Roadhog is surprisingly strong on this map.", "OK" } }));

        const std::string prev66 =
            "Um it's been sort of a constant inspiration for me, going back to convolutional nets, "
            "which obviously are inspired by in 62.";
        const std::string prevTransFull =
            "\xE5\x97\xAF\xEF\xBC\x8C\xE8\xBF\x99\xE5\xAF\xB9\xE6\x88\x91\xE6\x9D\xA5\xE8\xAF\xB4\xE4\xB8\x80\xE7\x9B\xB4\xE6\x98\xAF\xE4\xB8\x80\xE7\xA7\x8D\xE6\x8C\x81\xE7\xBB\xAD\xE7\x9A\x84\xE7\x81\xB5\xE6\x84\x9F\xEF\xBC\x8C\xE5\x8F\xAF\xE4\xBB\xA5\xE8\xBF\xBD\xE6\xBA\xAF\xE5\x88\xB0\xE5\x8D\xB7\xE7\xA7\xAF\xE7\xBD\x91\xE7\xBB\x9C\xEF\xBC\x8C\xE5\xAE\x83\xE6\x98\xBE\xE7\x84\xB6\xE5\x8F\x97\xE5\x88\xB0\xE4\xBA\x86""1962\xE5\xB9\xB4\xE2\x80\xA6\xE2\x80\xA6\xE7\x9A\x84\xE5\x90\xAF\xE5\x8F\x91\xE3\x80\x82";
        CaptionReconciler mpRec;
        mpRec.applyTurnUpdate(makeTurnUpd(1, prev66, true, true), 1000, true, acts);
        const uint64_t lpId = mpRec.segments()[0].id;
        mpRec.updateSegmentTranslation(lpId, prevTransFull, true, 1100);
        mpRec.applyTurnUpdate(makeTurnUpd(2, "and Wiesel in '62. Um so, you know", false, true), 1800, true, acts);
        mpRec.applyTurnUpdate(makeTurnUpd(2, "and Wiesel in '62. Um so, you know more", false, true), 1900, true, acts);
        const uint64_t lcId = mpRec.segments()[1].id;
        bool folded = false;
        // Rejects tail-only translation that drops <prev>'s meaning
        EXPECT_FALSE(mpRec.applyModelMergePrevAndLive(
            lcId, lpId, prev66, "and Wiesel in '62. Um so, you know more",
            { { prev66.substr(0, prev66.size() - 1) + " and Wiesel in '62.",
                "\xE4\xBB\xA5\xE5\x8F\x8A""1962\xE5\xB9\xB4\xE7\x9A\x84\xE5\xA8\x81\xE5\xA1\x9E\xE5\xB0\x94\xE3\x80\x82" } },
            "\xE5\x97\xAF\xEF\xBC\x8C\xE6\x89\x80\xE4\xBB\xA5", false, false, 2000, tailId, tailOrig, folded));
        const std::string trimmedMergedOrig =
            "It's been sort of a constant inspiration for me, going back to convolutional nets, "
            "which obviously are inspired by in 62 and Wiesel in '62.";
        const std::string fullMergedTrans =
            "\xE5\x91\x83\xEF\xBC\x8C\xE8\xBF\x99\xE5\xAF\xB9\xE6\x88\x91\xE6\x9D\xA5\xE8\xAF\xB4\xE4\xB8\x80\xE7\x9B\xB4\xE6\x98\xAF\xE4\xB8\x80\xE7\xA7\x8D\xE6\x8C\x81\xE7\xBB\xAD\xE7\x9A\x84\xE7\x81\xB5\xE6\x84\x9F\xEF\xBC\x8C\xE5\x8F\xAF\xE4\xBB\xA5\xE8\xBF\xBD\xE6\xBA\xAF\xE5\x88\xB0\xE5\x8D\xB7\xE7\xA7\xAF\xE7\xBD\x91\xE7\xBB\x9C\xEF\xBC\x8C\xE5\xAE\x83\xE6\x98\xBE\xE7\x84\xB6\xE5\x8F\x97\xE5\x88\xB0\xE4\xBA\x86""1962\xE5\xB9\xB4\xE4\xBC\x91\xE4\xBC\xAF\xE5\xB0\x94\xE5\x92\x8C\xE5\xA8\x81\xE5\xA1\x9E\xE5\xB0\x94\xE7\x9A\x84\xE5\x90\xAF\xE5\x8F\x91\xE3\x80\x82";
        EXPECT_TRUE(mpRec.applyModelMergePrevAndLive(
            lcId, lpId, prev66, "and Wiesel in '62. Um so, you know more",
            { { trimmedMergedOrig, fullMergedTrans } },
            "\xE5\x97\xAF\xEF\xBC\x8C\xE6\x89\x80\xE4\xBB\xA5", false, false, 2200, tailId, tailOrig, folded));
        EXPECT_EQ(mpRec.segments().size(), static_cast<size_t>(2));
    }

    // 3) Multi-split turn survives video-pause FINAL ("by"/"6"/"Saley") vs rollbackOpenTurn & retractOpenTurn
    {
        CaptionReconciler pauseRec;
        std::vector<RealtimeSegmentAction> pActs;
        const std::string prevFrag = "That said, both gentlemen miss the obvious point, which is that humans are";
        pauseRec.applyTurnUpdate(makeTurnUpd(40, prevFrag, true, true), 1000, true, pActs);
        const uint64_t prevId = pauseRec.segments().back().id;
        pauseRec.updateSegmentTranslation(prevId, "PREV_ZH", true, 1100);

        pauseRec.applyTurnUpdate(makeTurnUpd(41, "by default lazy.", false, true), 2000, true, pActs);
        uint64_t liveId = 0; std::string liveOrig; bool folded = false;
        EXPECT_TRUE(pauseRec.applyModelMergePrevAndLive(
            pauseRec.segments().back().id, prevId, prevFrag, "by default lazy.",
            { { prevFrag + " by default lazy.", "MERGED_ZH" } }, "", false, false, 2200, liveId, liveOrig, folded));

        const std::string s1 = "Most philosophy papers are already collections of useless words that no one reads.";
        const std::string s2 = "I give the book a six out of ten on the meter.";
        const std::string s3 = "If you have a trip coming up, try the electronic SIM card or eSIM from Saily.";
        const std::string tail = "What's it good for? Avoid roaming";
        pauseRec.applyTurnUpdate(makeTurnUpd(41, "by default lazy. " + s1 + " " + s2, false, true), 3000, true, pActs);
        pauseRec.applyTurnUpdate(makeTurnUpd(41, "by default lazy. " + s1 + " " + s2 + " " + s3 + " " + tail, false, true), 4000, true, pActs);
        EXPECT_TRUE(pauseRec.applyModelCommittedSplitAndLive(
            liveId, { { prevFrag + " by default lazy.", "MERGED_ZH" }, { s1, "ZH1" }, { s2, "ZH2" } }, "ZHT", false, false, 4100, liveId, liveOrig));
        pauseRec.applyTurnUpdate(makeTurnUpd(41, "by default lazy. " + s1 + " " + s2 + " " + s3 + " " + tail + " fees", false, true), 4500, true, pActs);
        EXPECT_TRUE(pauseRec.applyModelCommittedSplitAndLive(
            liveId, { { s3, "ZH3" } }, "ZHT2", false, false, 4600, liveId, liveOrig));
        EXPECT_EQ(pauseRec.segments().size(), static_cast<size_t>(5));
        const uint64_t tailSegId = liveId;

        const std::string fullFinal =
            "default lazy. " + s1 + " I give the book a 6 out of 10 on the meter. "
            "If you have a trip coming up, try the electronic SIM card or eSIM from Saley. " + tail + " fees.";
        pauseRec.applyTurnUpdate(makeTurnUpd(41, fullFinal, true, true), 5000, true, pActs);
        EXPECT_EQ(pauseRec.segments().size(), static_cast<size_t>(5));
        EXPECT_EQ(pauseRec.segments()[0].id, prevId);
        EXPECT_EQ(pauseRec.segments()[4].id, tailSegId);
        EXPECT_TRUE(pActs.size() == 1u && pActs[0].segId == tailSegId && pActs[0].isFinal);

        // retractOpenTurn rolls back BOTH speculative merge_prev (restoring prev original/translation/flag) & multi-row splits
        CaptionReconciler rbRec;
        rbRec.applyTurnUpdate(makeTurnUpd(50, "Because the cache", true, true), 1000, true, pActs);
        const uint64_t rbmPrev = rbRec.segments()[0].id;
        rbRec.updateSegmentTranslation(rbmPrev, "CACHE_ZH", true, 1100);
        rbRec.applyTurnUpdate(makeTurnUpd(51, "hallucinated noise one. hallucinated noise two", false, true), 1400, true, pActs);
        rbRec.applyTurnUpdate(makeTurnUpd(51, "hallucinated noise one. hallucinated noise two more", false, true), 1600, true, pActs);
        EXPECT_TRUE(rbRec.applyModelMergePrevAndLive(
            rbRec.segments()[1].id, rbmPrev, "Because the cache", "hallucinated noise one. hallucinated noise two more",
            { { "Because the cache hallucinated noise one.", "BAD_M" } }, "BAD_T", false, false, 1700, liveId, liveOrig, folded));
        EXPECT_TRUE(rbRec.segments()[0].mergedFromPrev && rbRec.segments().size() == 2u);
        CaptionTurnUpdate retract51 = makeTurnUpd(51, "", true, true);
        retract51.retractOpenTurn = true;
        rbRec.applyTurnUpdate(retract51, 2000, true, pActs);
        EXPECT_TRUE(rbRec.segments().size() == 1u && !rbRec.segments()[0].mergedFromPrev);
        EXPECT_TRUE(rbRec.segments()[0].original == "Because the cache" && rbRec.segments()[0].translation == "CACHE_ZH");
        EXPECT_TRUE(hasActionFor(pActs, liveId, true, /*wantCancel=*/true));

        rbRec.applyTurnUpdate(makeTurnUpd(52, "Noise A. Noise B", false, true), 2300, true, pActs);
        rbRec.applyTurnUpdate(makeTurnUpd(52, "Noise A. Noise B grows", false, true), 2500, true, pActs);
        EXPECT_TRUE(rbRec.applyModelCommittedSplitAndLive(
            rbRec.segments().back().id, { { "Noise A.", "N1" } }, "N2", false, false, 2600, liveId, liveOrig));
        EXPECT_EQ(rbRec.segments().size(), static_cast<size_t>(3));
        CaptionTurnUpdate retract52 = makeTurnUpd(52, "", true, true);
        retract52.retractOpenTurn = true;
        rbRec.applyTurnUpdate(retract52, 2800, true, pActs);
        EXPECT_EQ(rbRec.segments().size(), static_cast<size_t>(1));

        // Prepended multi-VAD FINAL uncovering >= 6-cp earlier speech splices pre-anchor row & preserves 1:1 O:/T:
        CaptionReconciler prepRec;
        prepRec.applyTurnUpdate(makeTurnUpd(60, "Second sentence settled. Third tail", false, true), 3000, true, pActs);
        prepRec.applyTurnUpdate(makeTurnUpd(60, "Second sentence settled. Third tail grows", false, true), 3200, true, pActs);
        EXPECT_TRUE(prepRec.applyModelCommittedSplitAndLive(
            prepRec.segments()[0].id, { { "Second sentence settled.", "ZH_SECOND" } }, "ZH_THIRD",
            false, false, 3300, liveId, liveOrig));
        EXPECT_EQ(prepRec.segments().size(), static_cast<size_t>(2));
        // Non-final interim empty-tail dip holds live tail row steady without shrinking
        prepRec.applyTurnUpdate(makeTurnUpd(60, "Second sentence settled.", false, true), 3400, true, pActs);
        EXPECT_EQ(prepRec.segments().size(), static_cast<size_t>(2));
        prepRec.applyTurnUpdate(makeTurnUpd(
            60, "Uncovered earlier speech first. Second sentence settled. Third tail grows.", true, true), 3600, true, pActs);
        EXPECT_EQ(prepRec.segments().size(), static_cast<size_t>(3));
        if (prepRec.segments().size() == 3u) {
            EXPECT_EQ(prepRec.segments()[0].original, std::string("Uncovered earlier speech first."));
            EXPECT_TRUE(hasActionFor(pActs, prepRec.segments()[0].id, /*wantFinal=*/true, false));
            EXPECT_EQ(prepRec.segments()[1].original, std::string("Second sentence settled."));
            EXPECT_EQ(prepRec.segments()[1].translation, std::string("ZH_SECOND"));
            EXPECT_EQ(prepRec.segments()[2].original, std::string("Third tail grows."));
            EXPECT_TRUE(hasActionFor(pActs, prepRec.segments()[2].id, /*wantFinal=*/true, false));
        }

        // Short committed span ("나이스.") dropped by multi-VAD FINAL ("메카 메카...") never corrupts O:/T: or swallows speech
        CaptionReconciler koRec;
        koRec.applyTurnUpdate(makeTurnUpd(61, "\xEB\x82\x98\xEC\x9D\xB4\xEC\x8A\xA4. \xEC\xA0\x80\xEB\xA0\x87\xEA\xB2\x8C", false, true), 4000, true, pActs);
        koRec.applyTurnUpdate(makeTurnUpd(61, "\xEB\x82\x98\xEC\x9D\xB4\xEC\x8A\xA4. \xEC\xA0\x80\xEB\xA0\x87\xEA\xB2\x8C \xEC\xA3\xBD\xEC\x97\x88\xEB\x84\xA4", false, true), 4200, true, pActs);
        EXPECT_TRUE(koRec.applyModelCommittedSplitAndLive(
            koRec.segments()[0].id, { { "\xEB\x82\x98\xEC\x9D\xB4\xEC\x8A\xA4.", "Nice." } }, "ZH_TAIL",
            false, false, 4300, liveId, liveOrig));
        koRec.applyTurnUpdate(makeTurnUpd(
            61, "\xEB\xA9\x94\xEC\xB9\xB4 \xEB\xA9\x94\xEC\xB9\xB4 \xEB\x92\xA4\xEC\x97\x90 \xED\x8A\xB8\xEB\xA0\x88.", true, true), 4500, true, pActs);
        EXPECT_EQ(koRec.segments().size(), static_cast<size_t>(2));
        if (koRec.segments().size() == 2u) {
            EXPECT_EQ(koRec.segments()[0].original, std::string("\xEB\x82\x98\xEC\x9D\xB4\xEC\x8A\xA4."));
            EXPECT_EQ(koRec.segments()[0].translation, std::string("Nice."));
            EXPECT_EQ(koRec.segments()[1].original, std::string("\xEB\xA9\x94\xEC\xB9\xB4 \xEB\xA9\x94\xEC\xB9\xB4 \xEB\x92\xA4\xEC\x97\x90 \xED\x8A\xB8\xEB\xA0\x88."));
        }

        // Mid-turn closing punctuation absorption ("없어" -> "없어. 너네 2층 없어?") + non-final empty interim retraction safety
        CaptionReconciler koPct;
        koPct.applyTurnUpdate(makeTurnUpd(62, "없어 너네 2층", false, true), 5000, true, pActs);
        EXPECT_TRUE(koPct.applyModelCommittedSplitAndLive(
            koPct.segments()[0].id, { { "없어", "没有" } }, "你们二楼", false, false, 5100, liveId, liveOrig));
        koPct.applyTurnUpdate(makeTurnUpd(62, "없어. 너네 2층 없어?", false, true), 5200, true, pActs);
        EXPECT_EQ(koPct.segments().size(), static_cast<size_t>(2));
        if (koPct.segments().size() == 2u) {
            EXPECT_EQ(koPct.segments()[0].original, std::string("없어."));
            EXPECT_EQ(koPct.segments()[1].original, std::string("너네 2층 없어?"));
        }
        CaptionTurnUpdate nonFinRet = makeTurnUpd(62, "", /*fin=*/false, true);
        nonFinRet.retractOpenTurn = true;
        koPct.applyTurnUpdate(nonFinRet, 5300, true, pActs);
        EXPECT_TRUE(koPct.segments().size() == 1u && koPct.segments()[0].original == "없어.");
    }
}

void testCaptionReconcilerSameLanguageAndPauseMerge() {
    // 1) Bilingual sameLanguage font stability (origIsPrimary stays true across streaming->pause->final),
    //    0ms foreign switch, mid-sentence code-switch, & expectTranslation toggle recovery
    {
        CaptionReconciler biRec;
        bool streamSame = false;
        std::vector<RealtimeSegmentAction> acts;
        auto step = [&](uint64_t tid, const std::string& txt, const std::string& lang, bool fin, bool paused, uint64_t ts) {
            const bool same = evaluateCaptionTurnSameLanguage(lang, "Simplified Chinese", txt, fin, streamSame);
            biRec.applyTurnUpdate(makeTurnUpd(tid, txt, fin, true, {}, lang, paused), ts, !same, acts, {}, same);
            return same;
        };

        EXPECT_TRUE(step(1, "\xE4\xBB\x8A\xE5\xA4\xA9", "", false, false, 1000));
        EXPECT_TRUE(acts.empty() && biRec.segments().back().sameLanguage);
        EXPECT_TRUE(ui::resolveCaptionSegmentDisplayLines(CaptionDisplayMode::Bilingual, biRec.segments().back(), biRec.segments().back().original, "").origIsPrimary);
        EXPECT_TRUE(step(1, "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xB5\x8B\xE8\xAF\x95", "", false, true, 1200));
        EXPECT_TRUE(step(1, "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xB5\x8B\xE8\xAF\x95\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xE3\x80\x82", "zh", true, false, 1500));
        EXPECT_TRUE(acts.empty() && biRec.segments().back().sameLanguage && !biRec.segments().back().streaming);

        EXPECT_FALSE(step(2, "Now let's switch", "", false, false, 1900));
        EXPECT_TRUE(acts.size() == 1u && !biRec.segments().back().sameLanguage);
        EXPECT_FALSE(ui::resolveCaptionSegmentDisplayLines(CaptionDisplayMode::Bilingual, biRec.segments().back(), biRec.segments().back().original, "").origIsPrimary);
        EXPECT_FALSE(step(2, "Now let's switch to English.", "en", true, false, 2200));

        // Mid-sentence code-switch flips sameLanguage=false & sets forceSpeculative immediately
        EXPECT_TRUE(step(3, "\xE8\xBF\x99\xE4\xB8\xAA", "", false, false, 2600));
        EXPECT_FALSE(step(3, "\xE8\xBF\x99\xE4\xB8\xAA feature in Python is awesome", "", false, false, 2900));
        EXPECT_TRUE(acts.size() == 1u && acts[0].forceSpeculative && !biRec.segments().back().sameLanguage);

        // Extending a Stage-2-confirmed sameLanguage turn with unconfirmed code-switched text clears sameLanguage so Stage-2 re-evaluates
        CaptionReconciler noBlink;
        noBlink.applyTurnUpdate(makeTurnUpd(50, "\xE8\xBF\x99\xE4\xB8\xAA small window \xE5\xBE\x88\xE5\xA5\x87\xE6\x80\xAA", false, true), 1000, true, acts);
        const uint64_t nbId = noBlink.segments()[0].id;
        noBlink.clearSegmentTranslationAndFinish(nbId);
        EXPECT_TRUE(noBlink.segments()[0].sameLanguage);
        noBlink.applyTurnUpdate(makeTurnUpd(50, "\xE8\xBF\x99\xE4\xB8\xAA small window \xE5\xBE\x88\xE5\xA5\x87\xE6\x80\xAA\xE5\xAF\xB9\xE5\x90\xA7", false, true), 1200, true, acts);
        EXPECT_TRUE(!noBlink.segments()[0].sameLanguage && !acts.empty());
        noBlink.updateSegmentTranslation(nbId, "\xE8\xBF\x99\xE4\xB8\xAA\xE5\xB0\x8F\xE7\xAA\x97\xE5\x8F\xA3\xE5\xBE\x88\xE5\xA5\x87\xE6\x80\xAA\xE5\xAF\xB9\xE5\x90\xA7", false, 1400);
        EXPECT_FALSE(noBlink.segments()[0].sameLanguage);

        CaptionReconciler togRec;
        togRec.applyTurnUpdate(makeTurnUpd(88, "Other genes.", false, true), 1000, /*expectTranslation=*/false, acts);
        togRec.clearSegmentTranslationAndFinish(togRec.segments()[0].id);
        EXPECT_TRUE(togRec.segments()[0].sameLanguage);
        togRec.applyTurnUpdate(makeTurnUpd(88, "Other genes.", false, true), 1200, /*expectTranslation=*/true, acts);
        EXPECT_TRUE(!togRec.segments()[0].sameLanguage && acts.size() == 1u);
    }

    // 2) <= 4.0s delayed server FINAL prefix dedup vs > 4.0s legitimate repeat, verbatim pause-split merge, & tentative `。`+3-char tail
    {
        CaptionReconciler echoRec;
        std::vector<RealtimeSegmentAction> acts;
        EXPECT_TRUE(echoRec.applyTurnUpdate(makeTurnUpd(1, "We optimized the pipeline for real-time audio.", true, true), 1000, false, acts));
        EXPECT_TRUE(echoRec.applyTurnUpdate(
            makeTurnUpd(2, "We optimized the pipeline for real-time audio. And latency stays low.", true, true), 2200, false, acts));
        EXPECT_EQ(echoRec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(echoRec.segments()[1].original, std::string("And latency stays low."));
        EXPECT_TRUE(echoRec.applyTurnUpdate(
            makeTurnUpd(3, "And latency stays low. Even on mobile hardware.", true, true), 7000, false, acts));
        EXPECT_TRUE(echoRec.segments().size() == 3u && echoRec.segments()[2].original == "And latency stays low. Even on mobile hardware.");

        // Pause-split verbatim merge (preserves repeated boundary chars "一下"+"下面", breaks across >2.0s silence) & tentative `。`+3-char tail
        CaptionReconciler pRec;
        pRec.applyTurnUpdate(makeTurnUpd(10, "\xE6\x88\x91\xE4\xBB\xAC\xE5\x85\x88\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B", true, true, {}, "zh"), 1000, false, acts, {}, true);
        const uint64_t mId = pRec.segments()[0].id;
        // Interim extension + empty retraction restores prior prefix intact
        pRec.applyTurnUpdate(makeTurnUpd(12, "\xE4\xB8\x8B\xE9\x9D\xA2\xE8\xBF\x99\xE4\xB8\xAA", false, true, {}, "zh"), 1700, false, acts, {}, true);
        pRec.applyTurnUpdate(makeTurnUpd(12, "", true, true, {}, "zh"), 1800, false, acts, {}, true);
        EXPECT_EQ(pRec.segments()[0].original, std::string("\xE6\x88\x91\xE4\xBB\xAC\xE5\x85\x88\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B"));
        // Completing clause + second sentence splits cleanly while preserving "一下下面" verbatim on mId
        pRec.applyTurnUpdate(makeTurnUpd(
            13, "\xE4\xB8\x8B\xE9\x9D\xA2\xE8\xBF\x99\xE4\xB8\xAA\xE4\xBE\x8B\xE5\xAD\x90\xE3\x80\x82\xE6\x95\x88\xE6\x9E\x9C\xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82",
            true, true, {}, "zh"), 2200, false, acts, {}, true);
        EXPECT_EQ(pRec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(pRec.segments()[0].id, mId);
        EXPECT_EQ(pRec.segments()[0].original,
                  std::string("\xE6\x88\x91\xE4\xBB\xAC\xE5\x85\x88\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B\xE4\xB8\x8B\xE9\x9D\xA2\xE8\xBF\x99\xE4\xB8\xAA\xE4\xBE\x8B\xE5\xAD\x90\xE3\x80\x82"));

        // > 2.0s silence starts a fresh segment rather than gluing across missing speech
        pRec.applyTurnUpdate(makeTurnUpd(14, "\xE5\x9C\xA8\xE8\xBF\x99\xE4\xB8\xAA\xE4\xB8\x96\xE7\x95\x8C\xE4\xB8\x8A", true, true, {}, "zh"), 3000, false, acts, {}, true);
        pRec.applyTurnUpdate(makeTurnUpd(15, "\xE4\xBD\xA0\xE4\xB8\x80\xE5\xAE\x9A\xE8\x83\xBD\xE6\x89\xBE\xE5\x88\xB0\xE3\x80\x82", true, true, {}, "zh"), 5600, false, acts, {}, true);
        EXPECT_EQ(pRec.segments().size(), static_cast<size_t>(4));

        // Tentative `。` + 3-char tail ("轮到了") stays 1 row; >= 6-char tail splits cleanly into 2 rows
        pRec.applyTurnUpdate(makeTurnUpd(
            16, "\xE9\xA1\xBA\xE7\x9D\x80\xE6\x97\xB6\xE9\x97\xB4\xE7\xBA\xBF\xE5\xBE\x80\xE5\x90\x8E\xE6\x8E\xA8\xE3\x80\x82\xE8\xBD\xAE\xE5\x88\xB0\xE4\xBA\x86",
            false, true), 6200, false, acts, {}, true);
        EXPECT_EQ(pRec.segments().size(), static_cast<size_t>(5));
        pRec.applyTurnUpdate(makeTurnUpd(
            16, "\xE9\xA1\xBA\xE7\x9D\x80\xE6\x97\xB6\xE9\x97\xB4\xE7\xBA\xBF\xE5\xBE\x80\xE5\x90\x8E\xE6\x8E\xA8\xE3\x80\x82\xE8\xBD\xAE\xE5\x88\xB0\xE4\xBA\x86\xE4\xB8\x8B\xE4\xB8\x80\xE4\xB8\xAA\xE7\xB3\xBB\xE7\xBB\x9F",
            false, true), 6500, false, acts, {}, true);
        EXPECT_EQ(pRec.segments().size(), static_cast<size_t>(6));

        // Unfinalized opposite-polarity unrelated rewrite allocates fresh segId + cancelOnly (0 origIsPrimary flips)
        CaptionReconciler polRec;
        polRec.applyTurnUpdate(makeTurnUpd(70, "* The Shattered State: draft", false, true), 1000, true, acts, {}, false);
        const uint64_t draftId = polRec.segments()[0].id;
        EXPECT_FALSE(ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::Bilingual, polRec.segments()[0], polRec.segments()[0].original, "").origIsPrimary);
        polRec.applyTurnUpdate(makeTurnUpd(
            70, "\xE4\xBD\x9C\xE4\xB8\xBA\xE4\xB8\x80\xE6\xAC\xBE\xE7\xBB\x8F\xE5\x85\xB8\xE7\xB3\xBB\xE7\xBB\x9F",
            false, true), 1200, false, acts, {}, true);
        EXPECT_TRUE(polRec.segments().size() == 1u && polRec.segments()[0].id > draftId);
        EXPECT_TRUE(hasActionFor(acts, draftId, true, /*wantCancel=*/true));
        EXPECT_TRUE(ui::resolveCaptionSegmentDisplayLines(
            CaptionDisplayMode::Bilingual, polRec.segments()[0], polRec.segments()[0].original, "").origIsPrimary);

        // Speculatively reopened openTurnMergedFromPrev_ detaches & restores prior same-lang row if turn flips foreign
        CaptionReconciler detRec;
        detRec.applyTurnUpdate(makeTurnUpd(71, "\xE6\x88\x91\xE4\xBB\xAC\xE7\x9C\x8B\xE5\x88\xB0", true, true, {}, "zh"),
                               2000, false, acts, {}, true);
        const uint64_t prevZhId = detRec.segments()[0].id;
        detRec.applyTurnUpdate(makeTurnUpd(72, "\xE8\xBF\x99", false, true), 2500, false, acts, {}, true);
        EXPECT_TRUE(detRec.segments().size() == 1u && detRec.segments()[0].id == prevZhId);
        detRec.applyTurnUpdate(makeTurnUpd(72, "Actually let us test English.", false, true), 2700, true, acts, {}, false);
        EXPECT_EQ(detRec.segments().size(), static_cast<size_t>(2));
        if (detRec.segments().size() == 2u) {
            EXPECT_TRUE(detRec.segments()[0].id == prevZhId && detRec.segments()[0].sameLanguage && !detRec.segments()[0].streaming);
            EXPECT_EQ(detRec.segments()[0].original, std::string("\xE6\x88\x91\xE4\xBB\xAC\xE7\x9C\x8B\xE5\x88\xB0"));
            EXPECT_TRUE(!detRec.segments()[1].sameLanguage && detRec.segments()[1].original == "Actually let us test English.");
        }

        // Split-decimal pause-merge ("单核威平 5" + ".7G" -> "单核威平 5.7G" without space)
        CaptionReconciler decRec;
        decRec.applyTurnUpdate(makeTurnUpd(80, "\xE5\x8D\x95\xE6\xA0\xB8\xE5\xA8\x81\xE5\xB9\xB3 5", true, true, {}, "zh"),
                               8000, false, acts, {}, true);
        decRec.applyTurnUpdate(makeTurnUpd(81, ".7G", true, true, {}, "zh"), 8600, false, acts, {}, true);
        EXPECT_EQ(decRec.segments().size(), static_cast<size_t>(1));
        EXPECT_EQ(decRec.segments()[0].original, std::string("\xE5\x8D\x95\xE6\xA0\xB8\xE5\xA8\x81\xE5\xB9\xB3 5.7G"));

        // Adjacent-turn acoustic boundary echoes ("呢。", "你也有妹。", "作为", delayed "拍到他", "Set the"+"The tone")
        CaptionReconciler bndRec;
        bndRec.applyTurnUpdate(makeTurnUpd(90, "\xE8\xAF\xB4\xE8\xB5\xB7\xE6\x9D\xA5\xE6\x9C\x89\xE7\x82\xB9\xE5\x83\x8F\xE5\x91\xA2\xE3\x80\x82",
                                           true, true, {}, "zh"), 1000, false, acts, {}, true);
        bndRec.applyTurnUpdate(makeTurnUpd(91, "\xE5\x91\xA2\xE3\x80\x82\xE6\x88\x91\xE6\x9C\x89\xE5\x85\x84\xE9\x95\xBF, \xE4\xBD\xA0\xE4\xB9\x9F\xE6\x9C\x89\xE5\xA6\xB9\xE5\xA6\xB9\xE3\x80\x82",
                                           false, true), 1300, false, acts, {}, true);
        bndRec.applyTurnUpdate(makeTurnUpd(91, "\xE6\x88\x91\xE6\x9C\x89\xE5\x85\x84\xE9\x95\xBF, \xE4\xBD\xA0\xE4\xB9\x9F\xE6\x9C\x89\xE5\xA6\xB9\xE5\xA6\xB9\xE3\x80\x82",
                                           true, true, {}, "zh"), 1800, false, acts, {}, true);
        bndRec.applyTurnUpdate(makeTurnUpd(92, "\xE4\xBD\xA0\xE4\xB9\x9F\xE6\x9C\x89\xE5\xA6\xB9\xE3\x80\x82\xE6\x9C\x89\xE6\x97\xB6\xE6\x88\x91\xE4\xBC\x9A\xE8\xA7\x89\xE5\xBE\x97\xE7\x90\x86\xE8\xA7\xA3\xE4\xBD\xA0\xE3\x80\x82",
                                           false, true), 2500, false, acts, {}, true);
        bndRec.applyTurnUpdate(makeTurnUpd(92, "\xE6\x9C\x89\xE6\x97\xB6\xE6\x88\x91\xE4\xBC\x9A\xE8\xA7\x89\xE5\xBE\x97\xE7\x90\x86\xE8\xA7\xA3\xE4\xBD\xA0\xE3\x80\x82",
                                           true, true, {}, "zh"), 3000, false, acts, {}, true);
        EXPECT_EQ(bndRec.segments().size(), static_cast<size_t>(3));
        if (bndRec.segments().size() == 3u) {
            EXPECT_EQ(bndRec.segments()[1].original, std::string("\xE6\x88\x91\xE6\x9C\x89\xE5\x85\x84\xE9\x95\xBF, \xE4\xBD\xA0\xE4\xB9\x9F\xE6\x9C\x89\xE5\xA6\xB9\xE5\xA6\xB9\xE3\x80\x82"));
            EXPECT_EQ(bndRec.segments()[2].original, std::string("\xE6\x9C\x89\xE6\x97\xB6\xE6\x88\x91\xE4\xBC\x9A\xE8\xA7\x89\xE5\xBE\x97\xE7\x90\x86\xE8\xA7\xA3\xE4\xBD\xA0\xE3\x80\x82"));
        }
        bndRec.applyTurnUpdate(makeTurnUpd(93, "\xE4\xB8\x8D\xE6\x98\xAF, \xE6\x88\x91\xE4\xB9\x9F\xE6\xB2\xA1\xE6\x8B\x8D\xE5\x88\xB0\xE4\xBB\x96\xE3\x80\x82",
                                           true, true, {}, "zh"), 5000, false, acts, {}, true);
        bndRec.applyTurnUpdate(makeTurnUpd(94, "\xE6\x8B\x8D", false, true), 5600, false, acts, {}, true);
        bndRec.applyTurnUpdate(makeTurnUpd(94, "\xE6\x8B\x8D\xE5\x88\xB0\xE4\xBB\x96", true, true, {}, "zh"), 33000, false, acts, {}, true);
        EXPECT_EQ(bndRec.segments().size(), static_cast<size_t>(4));
        EXPECT_EQ(stripAdjacentTurnBoundaryEcho("In English, we can say set the tone. Set the", false,
                                                "The tone means you choose the feeling."),
                  std::string("tone means you choose the feeling."));
        // Standalone verbatim tail echoes ('gone.', 'you.') suppress even after closed sentences,
        // while genuine closed-sentence speaker repetitions ('Tolerance means...', '黄油融化以后') stay intact!
        EXPECT_EQ(stripAdjacentTurnBoundaryEcho("in good hands when I'm gone.", true, "gone."), std::string(""));
        EXPECT_EQ(stripAdjacentTurnBoundaryEcho("alive today because of you.", true, "you."), std::string(""));
        EXPECT_EQ(stripAdjacentTurnBoundaryEcho("get some ability of tolerance.", true, "Tolerance means persistence."),
                  std::string("Tolerance means persistence."));
        EXPECT_EQ(stripAdjacentTurnBoundaryEcho("\xE6\x94\xBE\xE4\xB8\x80\xE7\x82\xB9\xE9\xBB\x84\xE6\xB2\xB9\xE3\x80\x82", true,
                                                "\xE9\xBB\x84\xE6\xB2\xB9\xE8\x9E\x8D\xE5\x8C\x96\xE4\xBB\xA5\xE5\x90\x8E\xE3\x80\x82"),
                  std::string("\xE9\xBB\x84\xE6\xB2\xB9\xE8\x9E\x8D\xE5\x8C\x96\xE4\xBB\xA5\xE5\x90\x8E\xE3\x80\x82"));

        // Wire metadata tags ({}, spk:<digits>), prefix 0->1 polarity fresh-segId ("Hello" -> "Hello, 大"),
        // & truncated FINAL tail seal + cross-turn FINAL spillover deduplication
        EXPECT_EQ(sanitizeCaptionTranscript("spk:0 \xEB\xA9\x94\xEC\x9D\xB8 \xED\x9E\x90. {} {} \xEB\x82\x98\xEC\x9D\xB4\xEC\x8A\xA4. {}\xEB\x82\x98\xEC\x9D\xB4\xEC\x8A\xA4. spk:1 {}", false, false, true),
                  std::string("\xEB\xA9\x94\xEC\x9D\xB8 \xED\x9E\x90. \xEB\x82\x98\xEC\x9D\xB4\xEC\x8A\xA4. \xEB\x82\x98\xEC\x9D\xB4\xEC\x8A\xA4."));
        EXPECT_EQ(sanitizeCaptionTranscript("spk:0spk:0spk:1", true, false, true), std::string(""));
        EXPECT_EQ(sanitizeCaptionTranscript("spk:0spk:1 \xEB\x82\x98 \xEC\x8B\xAC\xED\x95\xB4 \xEC\x95\x88 \xEB\x8F\xBC? spk:2spk:0", true, false, true),
                  std::string("\xEB\x82\x98 \xEC\x8B\xAC\xED\x95\xB4 \xEC\x95\x88 \xEB\x8F\xBC?"));
        EXPECT_EQ(sanitizeCaptionTranscript("    *   **The \"Why\":** The \"Why\" is the most important part.", true, false, true),
                  std::string(""));
        EXPECT_EQ(sanitizeCaptionTranscript(" {} {} {} ", true, false, true), std::string(""));
        EXPECT_EQ(sanitizeCaptionTranscript("my_spk:0 stays", false, false, true), std::string("my_spk:0 stays"));

        // Leading-word ASR repair in span[0] ("and help me" -> "and it helped me") repairs span[0] in-place without duplicate leadSeg
        CaptionReconciler leadRepRec;
        uint64_t lrLiveId = 0; std::string lrLiveOrig;
        leadRepRec.applyTurnUpdate(makeTurnUpd(96, "and help me in learning creative writing as well as science. And for me it was a difficult balance.", false, true), 1000, true, acts);
        leadRepRec.applyTurnUpdate(makeTurnUpd(96, "and help me in learning creative writing as well as science. And for me it was a difficult balance. And I took risks.", false, true), 1300, true, acts);
        EXPECT_TRUE(leadRepRec.applyModelCommittedSplitAndLive(
            leadRepRec.segments()[0].id,
            { { "and help me in learning creative writing as well as science.", "ZH_1" },
              { "And for me it was a difficult balance.", "ZH_2" } },
            "ZH_3", false, false, 1400, lrLiveId, lrLiveOrig));
        EXPECT_EQ(leadRepRec.segments().size(), static_cast<size_t>(3));
        leadRepRec.applyTurnUpdate(makeTurnUpd(
            96, "and it helped me in learning creative writing as well as science. And for me, it was a difficult balance. And I took risks.",
            true, true), 1700, true, acts);
        EXPECT_EQ(leadRepRec.segments().size(), static_cast<size_t>(3));
        EXPECT_EQ(leadRepRec.segments()[0].original,
                  std::string("and it helped me in learning creative writing as well as science."));

        // Decimal dot in prevOrig ("单核睿频 5.7G。") must never strip next turn's 31-cp sentence ("全核 PBO 下... 5.1G...")
        EXPECT_EQ(stripAdjacentTurnBoundaryEcho(
                      "\xE5\xAE\x83\xE7\x9A\x84\xE9\xA2\x91\xE7\x8E\x87\xE9\xAB\x98\xE4\xBA\x86\xE5\xBE\x88\xE5\xA4\x9A\xE5\x95\x8A, \xE5\x8D\x95\xE6\xA0\xB8\xE7\x9D\xBF\xE9\xA2\x91 5.7G\xE3\x80\x82",
                      true,
                      "\xE5\x85\xA8\xE6\xA0\xB8 PBO \xE4\xB8\x8B, \xE6\x88\x91\xE4\xBB\xAC\xE5\xAE\x9E\xE6\xB5\x8B\xE4\xB9\x9F\xE5\x8F\xAF\xE4\xBB\xA5\xE8\xBE\xBE\xE5\x88\xB0 5.1G \xE4\xBA\x86\xE3\x80\x82\xE9\x99\xA4\xE4\xBA\x86\xE5\xA4\xA7\xE5\xB9\x85\xE8\xB6\x85\xE9\xA2\x91\xE4\xB9\x8B\xE5\xA4\x96\xE8\xBF\x98\xE6\x9C\x89 Zen 4\xE3\x80\x82"),
                  std::string("\xE5\x85\xA8\xE6\xA0\xB8 PBO \xE4\xB8\x8B, \xE6\x88\x91\xE4\xBB\xAC\xE5\xAE\x9E\xE6\xB5\x8B\xE4\xB9\x9F\xE5\x8F\xAF\xE4\xBB\xA5\xE8\xBE\xBE\xE5\x88\xB0 5.1G \xE4\xBA\x86\xE3\x80\x82\xE9\x99\xA4\xE4\xBA\x86\xE5\xA4\xA7\xE5\xB9\x85\xE8\xB6\x85\xE9\xA2\x91\xE4\xB9\x8B\xE5\xA4\x96\xE8\xBF\x98\xE6\x9C\x89 Zen 4\xE3\x80\x82"));

        // 2-syllable Korean homophone repair ("야 이 버튼 내만 들어 봐." -> "야 이번 턴 내 말 들어봐.") repairs span[0] in-place
        CaptionReconciler homRepRec;
        homRepRec.applyTurnUpdate(makeTurnUpd(97, "\xEC\x95\xBC \xEC\x9D\xB4 \xEB\xB2\x84\xED\x8A\xBC \xEB\x82\xB4\xEB\xA7\x8C \xEB\x93\xA4\xEC\x96\xB4 \xEB\xB4\x90. \xEC\x9D\xB4\xEB\xB2\x88 \xED\x84\xB4", false, true), 1000, true, acts);
        homRepRec.applyTurnUpdate(makeTurnUpd(97, "\xEC\x95\xBC \xEC\x9D\xB4 \xEB\xB2\x84\xED\x8A\xBC \xEB\x82\xB4\xEB\xA7\x8C \xEB\x93\xA4\xEC\x96\xB4 \xEB\xB4\x90. \xEC\x9D\xB4\xEB\xB2\x88 \xED\x84\xB4 \xEC\x9A\xA9\xEA\xB2\x80\xEC\x9C\xBC\xEB\xA1\x9C \xEA\xB0\x80\xEC\x9E\x90.", false, true), 1300, true, acts);
        EXPECT_TRUE(homRepRec.applyModelCommittedSplitAndLive(
            homRepRec.segments()[0].id,
            { { "\xEC\x95\xBC \xEC\x9D\xB4 \xEB\xB2\x84\xED\x8A\xBC \xEB\x82\xB4\xEB\xA7\x8C \xEB\x93\xA4\xEC\x96\xB4 \xEB\xB4\x90.", "ZH_1" } },
            "ZH_2", false, false, 1400, lrLiveId, lrLiveOrig));
        homRepRec.applyTurnUpdate(makeTurnUpd(
            97, "\xEC\x95\xBC \xEC\x9D\xB4\xEB\xB2\x88 \xED\x84\xB4 \xEB\x82\xB4 \xEB\xA7\x90 \xEB\x93\xA4\xEC\x96\xB4\xEB\xB4\x90. \xEC\x9D\xB4\xEB\xB2\x88 \xED\x84\xB4 \xEC\x9A\xA9\xEA\xB2\x80\xEC\x9C\xBC\xEB\xA1\x9C \xEA\xB0\x80\xEC\x9E\x90.",
            true, true), 1700, true, acts);
        EXPECT_EQ(homRepRec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(homRepRec.segments()[0].original,
                  std::string("\xEC\x95\xBC \xEC\x9D\xB4\xEB\xB2\x88 \xED\x84\xB4 \xEB\x82\xB4 \xEB\xA7\x90 \xEB\x93\xA4\xEC\x96\xB4\xEB\xB4\x90."));

        CaptionReconciler pfxPolRec;
        pfxPolRec.applyTurnUpdate(makeTurnUpd(95, "Hello", false, true), 1000, true, acts, {}, false);
        const uint64_t helloId = pfxPolRec.segments()[0].id;
        EXPECT_TRUE(!pfxPolRec.segments()[0].sameLanguage && acts.size() == 1u && !acts[0].cancelOnly);
        pfxPolRec.applyTurnUpdate(makeTurnUpd(95, "Hello, \xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD", false, true), 1220, false, acts, {}, true);
        EXPECT_TRUE(pfxPolRec.segments().size() == 1u && pfxPolRec.segments()[0].id != helloId &&
                    pfxPolRec.segments()[0].sameLanguage && acts.size() == 1u &&
                    acts[0].segId == helloId && acts[0].cancelOnly);

        CaptionReconciler spillRec;
        uint64_t spLiveId = 0;
        std::string spLiveOrig;
        spillRec.applyTurnUpdate(makeTurnUpd(7, "First short line. Second spilled clause stays on screen.", false, true), 2000, true, acts);
        spillRec.applyTurnUpdate(makeTurnUpd(7, "First short line. Second spilled clause stays on screen. Third tail survives.", false, true), 2300, true, acts);
        EXPECT_TRUE(spillRec.applyModelCommittedSplitAndLive(
            spillRec.segments()[0].id,
            { { "First short line.", "ZH_1" }, { "Second spilled clause stays on screen.", "ZH_2" } },
            "ZH_3_DRAFT", false, false, 2400, spLiveId, spLiveOrig));
        EXPECT_EQ(spillRec.segments().size(), static_cast<size_t>(3));
        spillRec.applyTurnUpdate(makeTurnUpd(7, "First short line.", true, true), 2600, true, acts);
        EXPECT_EQ(spillRec.segments().size(), static_cast<size_t>(3));
        spillRec.applyTurnUpdate(makeTurnUpd(8, "Fourth turn starts here. Fifth turn continues.", false, true), 3000, true, acts);
        spillRec.applyTurnUpdate(makeTurnUpd(8, "Fourth turn starts here. Fifth turn continues cleanly.", false, true), 3300, true, acts);
        EXPECT_TRUE(spillRec.applyModelCommittedSplitAndLive(
            spillRec.segments().back().id,
            { { "Fourth turn starts here.", "ZH_4" } }, "ZH_5", false, false, 3400, spLiveId, spLiveOrig));
        EXPECT_EQ(spillRec.segments().size(), static_cast<size_t>(5));
        spillRec.applyTurnUpdate(makeTurnUpd(
            8, "Second spilled clause stays on screen. Third tail survives. Fourth turn starts here. Fifth turn continues cleanly.",
            true, true), 3700, true, acts);
        EXPECT_EQ(spillRec.segments().size(), static_cast<size_t>(5));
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

    // 2) CaptionSpeculativeGate synthetic-timestamp table (cloud firstDelay=0ms, local=450ms, cadence & dwell)
    {
        struct GateStep { uint64_t segId; const char* text; CaptionDisplayMode mode; uint64_t ts; bool local; bool force; bool want; };
        const GateStep steps[] = {
            { 1, "But I",                     CaptionDisplayMode::Bilingual,       1000, false, false, true  },
            { 1, "But I still",               CaptionDisplayMode::Bilingual,       1199, false, false, false },
            { 1, "But I still wanted",        CaptionDisplayMode::Bilingual,       1899, false, false, false },
            { 1, "But I still wanted to",     CaptionDisplayMode::Bilingual,       1900, false, false, true  },
            { 1, "But I still wanted to",     CaptionDisplayMode::Bilingual,       5000, false, false, false },
            { 1, "But I still wanted to go",  CaptionDisplayMode::Bilingual,       2800, false, false, true  },
            { 2, "First completed sentence.", CaptionDisplayMode::Bilingual,       2200, false, true,  true  },
            { 2, "First completed sentence.", CaptionDisplayMode::Bilingual,       2500, false, true,  false },
            { 7, "First words",               CaptionDisplayMode::TranslationOnly, 1000, false, false, true  },
            { 7, "First words growing",       CaptionDisplayMode::TranslationOnly, 1899, false, false, false },
            { 7, "First words retracted",     CaptionDisplayMode::TranslationOnly, 1950, false, false, true  },
            { 9, "Local step one",            CaptionDisplayMode::Bilingual,       1000, true,  false, false },
            { 9, "Local step two early",      CaptionDisplayMode::Bilingual,       1449, true,  false, false },
            { 9, "Local step two ready",      CaptionDisplayMode::Bilingual,       1450, true,  false, true  },
            { 9, "Local step three cadence",  CaptionDisplayMode::Bilingual,       3049, true,  false, false },
            { 9, "Local step three fire",     CaptionDisplayMode::Bilingual,       3050, true,  false, true  }
        };
        CaptionSpeculativeGate gate;
        for (const auto& s : steps) {
            EXPECT_EQ(gate.shouldSubmit(s.segId, s.text, s.mode, s.ts, s.local, s.force), s.want);
        }
        // Punct-only skip, in-flight 0-Hz latch (`markPending`), & self-adapting 400ms post-completion dwell
        CaptionSpeculativeGate dGate;
        EXPECT_TRUE(dGate.shouldSubmit(10, "Morning, school.", CaptionDisplayMode::Bilingual, 1200, false, false));
        EXPECT_FALSE(dGate.shouldSubmit(10, "Morning, school,", CaptionDisplayMode::Bilingual, 2500, false, false));
        EXPECT_EQ(dGate.nextPendingDueMs(), 0ULL);
        dGate.markPending(10, "Morning, school, work.", 1600, false);
        EXPECT_EQ(dGate.nextPendingDueMs(), 0ULL); // In-flight latch: 0.0 Hz wake until completion
        dGate.noteLiveCompleted(10, 1650, true);   // Fast provider (450ms): max(1200+900, 1650+400) = 2100ms
        EXPECT_EQ(dGate.nextPendingDueMs(), 2100ULL);
        EXPECT_TRUE(dGate.shouldSubmit(10, "Morning, school, work.", CaptionDisplayMode::Bilingual, 2100, false, false));
        dGate.markPending(10, "Morning, school, work, family.", 3000, false);
        EXPECT_EQ(dGate.nextPendingDueMs(), 0ULL);
        dGate.noteLiveCompleted(10, 4250, true);   // Slower provider (2150ms): max(2100+900, 4250+400) = 4650ms
        EXPECT_EQ(dGate.nextPendingDueMs(), 4650ULL);
        EXPECT_FALSE(dGate.shouldSubmit(10, "Morning, school, work, family.", CaptionDisplayMode::Bilingual, 4649, false, false));
        EXPECT_TRUE(dGate.shouldSubmit(10, "Morning, school, work, family.", CaptionDisplayMode::Bilingual, 4650, false, false));
        dGate.markPending(10, "Morning, school, work, family, home.", 5000, false);
        dGate.noteLiveCompleted(10, 6200, false);  // Failed live call: no extra 400ms dwell -> ready at 4650+900=5550 <= 6200
        EXPECT_EQ(dGate.nextPendingDueMs(), 5550ULL);
    }

    // 3) CaptionOrchestrator config/displayMode sync, AppConfig round-trip, & HotkeyStateMachine Ctrl+Shift+F7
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

        // Independent `sourceUpdatedAtMs` acoustic gap vs slow Stage-2 `updatedAtMs` + stale `splitRevision` guard
        CaptionReconciler rec;
        std::vector<RealtimeSegmentAction> acts;
        rec.applyTurnUpdate(CaptionTurnUpdate{ 1, "We built a modular", "We built a modular", true, false, {}, true }, 1000, true, acts);
        const uint64_t seg1 = rec.segments()[0].id;
        EXPECT_TRUE(rec.updateSegmentTranslation(seg1, "\xE6\x88\x91\xE4\xBB\xAC\xE6\x9E\x84\xE5\xBB\xBA\xE4\xBA\x86\xE6\xA8\xA1\xE5\x9D\x97\xE5\x8C\x96",
                                                 /*isFinalTranslation=*/true, 5000, true, false, /*revision=*/10));
        EXPECT_EQ(rec.segments()[0].sourceUpdatedAtMs, 1000ULL);
        uint64_t newLiveId = 0;
        std::string newLiveOrig, reason;
        EXPECT_FALSE(rec.applyModelCommittedSplitAndLive(
            seg1, { { "We built", "\xE6\x88\x91\xE4\xBB\xAC\xE6\x9E\x84\xE5\xBB\xBA" } }, "\xE6\xA8\xA1\xE5\x9D\x97\xE5\x8C\x96",
            false, false, 5100, newLiveId, newLiveOrig, &reason, /*splitRevision=*/9));
        EXPECT_EQ(reason, std::string("stale_revision"));

        rec.applyTurnUpdate(CaptionTurnUpdate{ 2, "", "pipeline architecture", false, false, {}, true }, 5200, true, acts);
        const uint64_t seg2 = rec.segments().back().id;
        uint64_t mergePrevId = 0;
        std::string mergePrevOrig;
        EXPECT_FALSE(rec.queryMergePrevCandidate(seg2, 5200, 6000, mergePrevId, mergePrevOrig));
        rec.updateSegmentTranslation(seg2, "\xE6\xB5\x81\xE6\xB0\xB4\xE7\xBA\xBF", false, 5400, false, true, 11);
        rec.applyTurnUpdate(CaptionTurnUpdate{ 2, "pipeline architecture.", "pipeline architecture.", true, false, {}, true }, 5600, true, acts);
        rec.finishNonActiveStreamingSegments();
        EXPECT_EQ(rec.segments().back().translation, std::string("\xE6\xB5\x81\xE6\xB0\xB4\xE7\xBA\xBF"));
        EXPECT_FALSE(rec.segments().back().streaming);
    }
}
