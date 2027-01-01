#include "test_harness.h"
#include "test_net_mocks.h"

#include "audio/audio_codec.h"
#include "caption/caption_center.h"
#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_orchestrator.h"
#include "caption/caption_stage2_coordinator.h"
#include "caption/caption_translator.h"
#include "caption/local_speech_stream.h"
#include "common/config.h"
#include "common/json_lite.h"
#include "platform/net.h"
#include "platform/platform.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_mock;

namespace {

std::string makeOaiDeltaPayload(const std::string& content, const std::string& reasoning = {}) {
    JsonValue delta = JsonValue::object(), choice = JsonValue::object(), root = JsonValue::object();
    if (!reasoning.empty()) delta["reasoning_content"] = reasoning;
    if (!content.empty()) delta["content"] = content;
    choice["index"] = 0; choice["delta"] = std::move(delta);
    root["choices"] = JsonValue::Array{ std::move(choice) };
    return root.dump();
}

MockHttpReply makeOaiSseReply(const std::vector<std::string>& textChunks) {
    std::vector<std::string> payloads;
    for (const auto& t : textChunks) payloads.push_back(makeOaiDeltaPayload(t));
    return MockHttpReply::sse(payloads, true);
}

MockHttpReply makeGeminiSseReply(const std::string& text) {
    JsonValue part = JsonValue::object(), content = JsonValue::object(), cand = JsonValue::object(), ev = JsonValue::object();
    part["text"] = text; content["parts"] = JsonValue::Array{ std::move(part) };
    cand["content"] = std::move(content); ev["candidates"] = JsonValue::Array{ std::move(cand) };
    return MockHttpReply::sse({ ev.dump() }, false);
}

CaptionTranslateJob makeJob(uint64_t segId, uint64_t gen, const std::string& orig,
                            bool isFinal, const CaptionTranslateTarget& tgt,
                            uint64_t jobId = 0, uint64_t sourceRev = 1) {
    return CaptionTranslateJob::fromSinglePiece(gen, segId, orig, isFinal, tgt, 1, jobId, sourceRev);
}

std::vector<int16_t> makeSilencePcm16(int durationMs) {
    return std::vector<int16_t>(static_cast<size_t>((kCaptionSampleRate * durationMs) / 1000), 0);
}

struct PoolHarness {
    TestHttpMockServer srv;
    CaptionTranslationPool pool;
    std::mutex mu; std::condition_variable cv;
    std::unordered_map<uint64_t, std::string> finTrans;
    std::unordered_map<uint64_t, bool> finalNotifiedOk;
    std::unordered_map<uint64_t, int> draftsBySeg;
    int finCalls = 0, finalFlagCalls = 0, cancelledSegCbs = 0, streamPartials = 0;
    bool leakedPartial = false, lastOk = false, lastSameLang = false;
    std::string lastTrans;

    ~PoolHarness() { shutdown(); }

    void configure(const AppConfig& cfg, uint64_t gen = 1) {
        CaptionTranslateCallbacks cbs;
        cbs.onStreamDelta = [this](uint64_t, const CaptionLlmStreamDelta& d) {
            std::lock_guard<std::mutex> lk(mu);
            if (d.pieceId == 100) ++cancelledSegCbs;
            if (d.deltaPreview.find("OLD_ZH_LEAK") != std::string::npos ||
                d.deltaPreview.find("merge:") != std::string::npos) leakedPartial = true;
            ++streamPartials;
        };
        cbs.onProposalCompleted = [this](uint64_t, const CaptionLlmProposalCompleted& prop, const std::string&) {
            std::lock_guard<std::mutex> lk(mu);
            if (prop.pieceId == 100) ++cancelledSegCbs;
            if (prop.translation.find("OLD_ZH_LEAK") != std::string::npos) leakedPartial = true;
            ++finCalls;
            if (prop.isFinalJob) { ++finalFlagCalls; finalNotifiedOk[prop.pieceId] = prop.ok; }
            if (prop.ok) { finTrans[prop.pieceId] = prop.translation; ++draftsBySeg[prop.pieceId]; }
            lastOk = prop.ok;
            lastSameLang = prop.sameLanguage;
            lastTrans = prop.translation;
            cv.notify_all();
        };
        pool.configure(cfg, std::move(cbs));
        if (gen != 0) pool.resetSession(gen);
    }
    template <typename Pred>
    bool waitUntil(Pred&& pred, int timeoutMs = 3500) {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), std::forward<Pred>(pred));
    }
    void submitAndWait(const CaptionTranslateJob& job) {
        int target = 0; { std::lock_guard<std::mutex> lk(mu); target = finCalls + 1; }
        pool.submit(job); EXPECT_TRUE(waitUntil([&]() { return finCalls >= target; }));
    }
    void shutdown() { pool.resetSession(99); srv.stop(); }
};

struct SplitReconcilerHarness {
    TestHttpMockServer srv;
    std::mutex mu; std::condition_variable cv;
    AppConfig cfg; ResolvedCaptionRoute route;
    CaptionCenter center;
    LlmTranslationWatcher watcher{ center };
    CaptionContextAccumulator ctx; CaptionTranslationPool pool;
    std::unordered_map<uint64_t, int> partialsBySeg;
    std::string gotLive, gotFinal;
    size_t doneJobs = 0, failedCbs = 0, mergeCommitCount = 0;

    ~SplitReconcilerHarness() { shutdown(); }

    void configure() {
        const CaptionTranslateTarget tgt = buildCaptionTranslateTarget(cfg, route);
        watcher.setPolicy(tgt.isLocalServer ? CaptionPacingPolicy::localDefault() : CaptionPacingPolicy::cloudDefault());
        watcher.setIsStructuredBackend(isStructuredCaptionTranslateTarget(tgt));
        center.configure(cfg.targetLanguage, CaptionDisplayMode::Bilingual, true);
        (void)watcher.drainEffects();

        CaptionTranslateCallbacks cbs;
        cbs.onStreamDelta = [this](uint64_t g, const CaptionLlmStreamDelta& d) {
            if (g != 1) return;
            std::lock_guard<std::mutex> lk(mu);
            ++partialsBySeg[d.pieceId];
            center.onLlmStreamDelta(d);
        };
        cbs.onProposalCompleted = [this](uint64_t g, const CaptionLlmProposalCompleted& prop, const std::string&) {
            if (g != 1) return;
            std::vector<CaptionLlmEffect> effects;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (prop.ok) {
                    if (prop.isFinalJob) gotFinal = prop.translation;
                    else gotLive = prop.translation;
                    if (prop.mergePrev && prop.prevPieceId != 0) ++mergeCommitCount;
                } else {
                    ++failedCbs;
                }
                center.onLlmProposalCompleted(prop);
                effects = watcher.drainEffects();
                ++doneJobs;
            }
            if (!effects.empty()) {
                executeCaptionLlmEffects(1, cfg, route, CaptionDisplayMode::Bilingual, effects, pool, ctx);
            }
            cv.notify_all();
        };
        pool.configure(cfg, std::move(cbs));
        pool.resetSession(1);
    }
    bool waitJobs(size_t target) {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, std::chrono::seconds(3), [&]() { return doneJobs >= target; });
    }
    void pushTurn(uint64_t tid, const std::string& txt, bool fin, bool forceSpec, bool waitJob, uint64_t nowMs = 0) {
        size_t prev = 0;
        std::vector<CaptionLlmEffect> effects;
        const uint64_t ts = nowMs ? nowMs : platform::monotonicMs();
        {
            std::lock_guard<std::mutex> lk(mu);
            prev = doneJobs;
            CaptionTurnUpdate u{ tid, fin ? txt : std::string(), txt, fin, false, {}, true, "en" };
            u.speakerPaused = (!fin && forceSpec);
            center.applyTurnUpdate(u, ts);
            effects = watcher.drainEffects();
        }
        if (!effects.empty()) {
            executeCaptionLlmEffects(1, cfg, route, CaptionDisplayMode::Bilingual, effects, pool, ctx);
        }
        if (waitJob) EXPECT_TRUE(waitJobs(prev + 1));
    }
    void shutdown() { pool.resetSession(2); srv.stop(); }
};

struct FallbackPipeHarness {
    TestHttpMockServer srv;
    ModelManager dummyMgr;
    CaptionCenter center;
    CaptionFallbackPipeline pipe;
    std::mutex mu; std::condition_variable cv;
    std::shared_ptr<std::atomic<bool>> cancelFlag = std::make_shared<std::atomic<bool>>(false);
    AppConfig cfg; ResolvedCaptionRoute route;
    CaptionDisplayMode displayMode = CaptionDisplayMode::Bilingual;
    int done = 0, u1Order = 0, u2Order = 0;

    ~FallbackPipeHarness() { shutdown(); }

    bool start(TestHttpMockServer::Handler fn, CaptionDisplayMode dm) {
        if (!srv.start(std::move(fn))) return false;
        displayMode = dm; cfg.targetLanguage = "Simplified Chinese";
        center.configure(cfg.targetLanguage, dm, dm != CaptionDisplayMode::OriginalOnly);
        route.kind = CaptionRouteKind::SinglePassCloudAudio;
        route.primaryEndpoint = srv.baseUrl() + "/v1/chat/completions";
        route.primaryModel = "gpt-4o-audio-preview";
        pipe.setLocalOnly(false);
        CaptionFallbackPipeline::Callbacks cbs;
        cbs.querySession = [this](CaptionFallbackPipeline::SessionContextSnapshot& out) {
            out.gen = 1; out.active = true; out.displayMode = displayMode;
            out.cfg = cfg; out.modelMgr = &dummyMgr; out.cancelFlag = cancelFlag;
            out.route = route; out.routeResolved = true;
            return true;
        };
        cbs.withCenter = [this](uint64_t, bool, const std::function<void(CaptionCenter&)>& cb) {
            std::lock_guard<std::mutex> lk(mu); cb(center); return true;
        };
        cbs.onChunkFinished = [this](
            uint64_t, const CaptionTurnReservation& resv, bool isCont, CaptionDisplayMode m,
            const AppConfig&, const ResolvedCaptionRoute& rt, const CaptionTurnOutcome& res) {
            std::lock_guard<std::mutex> lk(mu);
            reconcileCompletedFallbackChunk(center, resv, isCont, m, rt, res, platform::monotonicMs());
            ++done;
            if (resv.pieceId == 1 && !isCont) u1Order = done;
            else if (isCont && resv.extendedExisting) u2Order = done;
            cv.notify_all();
        };
        pipe.setCallbacks(std::move(cbs));
        pipe.resetSession(1);
        return true;
    }
    void pushChunk(int ms, bool isCont, bool fullPause, size_t overlapSamples = 0) {
        SpeechAudioChunk ch; ch.pcm16Mono = makeVoicedSpeechPcm16(ms);
        ch.isContinuation = isCont; ch.endedWithFullPause = fullPause; ch.leadingOverlapSamples = overlapSamples;
        pipe.enqueueChunk(std::move(ch));
    }
    bool waitDone(int target) { std::unique_lock<std::mutex> lk(mu); return cv.wait_for(lk, std::chrono::seconds(3), [&]() { return done >= target; }); }
    void shutdown() { pipe.shutdownBlocking(); pipe.shutdownWorkers(); srv.stop(); }
};

} // namespace

void testCaptionTranslationPoolConcurrencyAndInvariants() {
    // 1) Concurrent TOON pool, 0-HTTP structured ASR target-language skip + resumption, PromoteToFinal,
    //    backlog >=10 final eviction, cancelJob, anti-starvation, SSE partial TOON preview, 404 fallback, & Dedicated-MT
    {
        RequestGate promoGate, backlogGate, cancelGate, disfGate, rewGate1, rewGate2, oldLangGate;
        std::atomic<int> errPhase{ -1 };
        PoolHarness h;
        EXPECT_TRUE(h.srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            const int ph = errPhase.load(std::memory_order_acquire);
            if (ph == 0) return MockHttpReply::json(400, "{\"error\":{\"message\":\"Gateway timed out after 4000ms\"}}");
            if (ph == 1 && req.json().get("model").asString() == "primary-model") {
                return MockHttpReply::json(404, "{\"error\":{\"message\":\"The model 'primary-model' does not exist\"}}");
            }
            if (req.body.find("Sentence 2 live promo") != std::string::npos) promoGate.enter();
            if (req.body.find("Sentence 301 burst") != std::string::npos) backlogGate.enter();
            if (req.body.find("CANCEL_TARGET") != std::string::npos) cancelGate.enter();
            if (req.body.find("DISF_FIRST") != std::string::npos) disfGate.enter();
            if (req.body.find("alpha one two") != std::string::npos) rewGate1.enter();
            if (req.body.find("bravo three four") != std::string::npos) rewGate2.enter();
            if (req.body.find("SWITCH_LANG_TARGET") != std::string::npos && req.body.find("to: Simplified Chinese") != std::string::npos) {
                oldLangGate.enter();
                return makeOaiSseReply({ "merge: false\ntranslate: true\nt: OLD_ZH_LEAK" });
            }
            if (req.body.find("SWITCH_LANG_TARGET") != std::string::npos) {
                return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xE6\x88\x90\xE5\x8A\x9F" });
            }
            if (req.body.find("STREAM_TOON_CHUNKS") != std::string::npos) {
                return makeOaiSseReply({ "merge: false\n", "translate: true\nt: \xE6\xAD\xA3\xE5\x9C\xA8", "\xE6\xB5\x8B\xE8\xAF\x95" });
            }
            if (req.body.find("ALREADY_SAME_TOON") != std::string::npos) {
                return makeOaiSseReply({ "merge: false\ntranslate: false\nt: null" });
            }
            if (req.body.find("MT_SAME_SENTINEL") != std::string::npos) {
                return makeOaiSseReply({ "[SAME]" });
            }
            return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE5\xB7\xB2\xE7\xBF\xBB\xE8\xAF\x91" });
        }));

        AppConfig cfg; cfg.ai.cloudModel = "primary-model"; cfg.targetLanguage = "Simplified Chinese";
        h.configure(cfg, 1);
        CaptionTranslateTarget tgt;
        tgt.endpoint = h.srv.baseUrl() + "/v1/chat/completions";
        tgt.model = "primary-model"; tgt.fallbackModel = "fallback-model"; tgt.targetLanguage = "Simplified Chinese";

        for (uint64_t i = 1; i <= 5; ++i) h.pool.submit(makeJob(i, 1, "Sentence " + std::to_string(i) + " spoken rapidly.", true, tgt));
        EXPECT_TRUE(h.waitUntil([&]() { return h.finTrans.size() == 5u; }));
        EXPECT_EQ(h.srv.requestCount(), static_cast<size_t>(5));

        // 0-HTTP structured ASR target-language skip + instant foreign resumption
        CaptionCenter zCenter("Simplified Chinese", CaptionDisplayMode::Bilingual, true);
        LlmTranslationWatcher zWatcher(zCenter);
        CaptionContextAccumulator zCtx;
        ResolvedCaptionRoute zRoute;
        zRoute.kind = CaptionRouteKind::RealtimeGeminiLive; zRoute.translateEndpoint = tgt.endpoint; zRoute.translateModel = "primary-model";
        zCenter.applyTurnUpdate(CaptionTurnUpdate{
            1, "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE7\x9C\x9F\xE4\xB8\x8D\xE9\x94\x99\xE3\x80\x82",
            "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE7\x9C\x9F\xE4\xB8\x8D\xE9\x94\x99\xE3\x80\x82",
            true, false, "", true, "zh"
        }, 1000);
        executeCaptionLlmEffects(1, cfg, zRoute, CaptionDisplayMode::Bilingual, zWatcher.drainEffects(), h.pool, zCtx);
        EXPECT_EQ(h.srv.requestCount(), static_cast<size_t>(5));
        EXPECT_TRUE(zCenter.segments()[0].sameLanguage && !zCenter.segments()[0].streaming);

        const int prevFin = h.finCalls;
        zCenter.applyTurnUpdate(CaptionTurnUpdate{ 2, "Resume foreign speech.", "Resume foreign speech.", true, false, "", true, "en" }, 1200);
        executeCaptionLlmEffects(1, cfg, zRoute, CaptionDisplayMode::Bilingual, zWatcher.drainEffects(), h.pool, zCtx);
        EXPECT_TRUE(h.waitUntil([&]() { return h.finCalls > prevFin; }));
        EXPECT_EQ(h.srv.requestCount(), static_cast<size_t>(6));

        // 0-HTTP PromoteToFinal on in-flight live TOON call
        const size_t baseReqs = h.srv.requestCount();
        const int baseFinalFlags = h.finalFlagCalls;
        h.pool.submit(makeJob(11, 1, "Sentence 2 live promo", false, tgt, /*jobId=*/77, /*sourceRev=*/1));
        EXPECT_TRUE(promoGate.waitEntered(1));
        h.pool.promoteToFinal(1, 11, 77, /*newSourceRev=*/2);
        promoGate.release();
        EXPECT_TRUE(h.waitUntil([&]() { return h.finalFlagCalls >= baseFinalFlags + 1; }));
        EXPECT_EQ(h.srv.requestCount(), baseReqs + 1u);

        // Backlog >= 10 eviction still fires onProposalCompleted(ok=false, isFinalJob=true) on every evicted piece
        { std::lock_guard<std::mutex> lk(h.mu); h.finalNotifiedOk.clear(); }
        h.pool.submit(makeJob(301, 1, "Sentence 301 burst backlog.", true, tgt));
        EXPECT_TRUE(backlogGate.waitEntered(1));
        for (uint64_t s = 302; s <= 316; ++s) h.pool.submit(makeJob(s, 1, "Sentence " + std::to_string(s) + " burst backlog.", true, tgt));
        backlogGate.release();
        EXPECT_TRUE(h.waitUntil([&]() { return h.finalNotifiedOk.size() == 16u; }));
        int okFinals = 0, evictedFinals = 0;
        for (const auto& kv : h.finalNotifiedOk) { if (kv.second) ++okFinals; else ++evictedFinals; }
        EXPECT_EQ(okFinals, 11);
        EXPECT_EQ(evictedFinals, 5);

        // cancelSegment (0 leaked callbacks) + live anti-starvation coalescing
        h.pool.submit(makeJob(100, 1, "CANCEL_TARGET", false, tgt));
        EXPECT_TRUE(cancelGate.waitEntered(1));
        h.pool.cancelSegment(1, 100);
        cancelGate.release();
        h.submitAndWait(makeJob(101, 1, "Sentinel after cancel.", true, tgt));
        EXPECT_EQ(h.cancelledSegCbs, 0);

        h.pool.submit(makeJob(88, 1, "DISF_FIRST so I think the the really", false, tgt));
        EXPECT_TRUE(disfGate.waitEntered(1));
        h.pool.submit(makeJob(88, 1, "DISF_FIRST so I think the really if I leave", false, tgt));
        disfGate.release();
        EXPECT_TRUE(h.waitUntil([&]() { return h.draftsBySeg[88] >= 2; }));

        h.pool.submit(makeJob(89, 1, "alpha one two", false, tgt));
        EXPECT_TRUE(rewGate1.waitEntered(1));
        h.pool.submit(makeJob(89, 1, "bravo three four", false, tgt));
        rewGate1.release();
        EXPECT_TRUE(rewGate2.waitEntered(1));
        h.pool.submit(makeJob(89, 1, "charlie five six", false, tgt));
        h.pool.submit(makeJob(89, 1, "delta seven eight", false, tgt));
        rewGate2.release();
        EXPECT_TRUE(h.waitUntil([&]() { return h.draftsBySeg[89] >= 3 && !h.pool.hasActiveWork(); }));

        // TOON `translate: false` & Dedicated-MT `[SAME]` sentinel
        h.submitAndWait(makeJob(72, 1, "ALREADY_SAME_TOON", true, tgt));
        EXPECT_TRUE(h.lastOk && h.lastSameLang && h.lastTrans.empty());
        CaptionTranslateTarget mtTgt = tgt; mtTgt.isDedicatedMt = true;
        h.submitAndWait(makeJob(73, 1, "MT_SAME_SENTINEL", true, mtTgt));
        EXPECT_TRUE(h.lastOk && h.lastSameLang && h.lastTrans.empty());

        // HTTP 400 non-downgrade vs HTTP 404 sticky fallback + configure() reset
        h.srv.clearHistory();
        errPhase.store(0, std::memory_order_release);
        h.submitAndWait(makeJob(401, 1, "Hello 400 test", true, tgt));
        EXPECT_FALSE(h.lastOk);
        EXPECT_EQ(h.srv.requestCount(), static_cast<size_t>(1));

        errPhase.store(1, std::memory_order_release);
        h.submitAndWait(makeJob(402, 1, "Retry primary then 404 fallback.", true, tgt));
        EXPECT_TRUE(h.lastOk);
        const auto reqs404 = h.srv.requests();
        EXPECT_EQ(reqs404.size(), static_cast<size_t>(3));
        if (reqs404.size() == 3u) {
            EXPECT_EQ(reqs404[1].json().get("model").asString(), std::string("primary-model"));
            EXPECT_EQ(reqs404[2].json().get("model").asString(), std::string("fallback-model"));
        }

        errPhase.store(-1, std::memory_order_release);
        cfg.ai.cloudModel = "primary-reconfigured";
        h.configure(cfg, 1);
        h.submitAndWait(makeJob(403, 1, "After configure reset.", true, tgt));
        EXPECT_EQ(h.srv.lastRequest().json().get("model").asString(), std::string("primary-model"));

        // Multi-chunk SSE TOON preview + mid-flight targetLanguage switch isolation
        h.submitAndWait(makeJob(91, 1, "STREAM_TOON_CHUNKS", false, tgt));
        EXPECT_EQ(h.lastTrans, std::string("\xE6\xAD\xA3\xE5\x9C\xA8\xE6\xB5\x8B\xE8\xAF\x95"));

        h.pool.submit(makeJob(92, 1, "SWITCH_LANG_TARGET", true, tgt));
        EXPECT_TRUE(oldLangGate.waitEntered(1));
        AppConfig cfgJa = cfg; cfgJa.targetLanguage = "Japanese";
        h.configure(cfgJa, 0);
        CaptionTranslateTarget tgtJa = tgt; tgtJa.targetLanguage = "Japanese";
        const int jaTarget = h.finCalls + 1;
        h.pool.submit(makeJob(92, 1, "SWITCH_LANG_TARGET", true, tgtJa));
        oldLangGate.release();
        EXPECT_TRUE(h.waitUntil([&]() { return h.finCalls >= jaTarget; }));
        EXPECT_FALSE(h.leakedPartial);
        EXPECT_EQ(h.lastTrans, std::string("\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xE6\x88\x90\xE5\x8A\x9F"));
        h.shutdown();
    }

    // 2) End-to-end TOON `CaptionCenter + LlmTranslationWatcher + CaptionTranslationPool` (context window, merge, & multi-split)
    {
        std::vector<std::string> userBodies;
        std::mutex capMu;
        SplitReconcilerHarness sim;
        EXPECT_TRUE(sim.srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            const JsonValue pj = req.json();
            std::string body;
            if (pj.get("messages").isArray() && !pj.get("messages").asArray().empty()) {
                body = pj.get("messages").asArray().back().get("content").asString();
                std::lock_guard<std::mutex> lk(capMu);
                userBodies.push_back(body);
            }
            if (body.find("First point is clear. Now check the data.") != std::string::npos) {
                return makeOaiSseReply({
                    "merge: false\n"
                    "splits[2]:\n"
                    "  - s: First point is clear.\n"
                    "    translate: true\n"
                    "    t: \xE7\xAC\xAC\xE4\xB8\x80\xE7\x82\xB9\xE5\xBE\x88\xE6\xB8\x85\xE6\xA5\x9A\xE3\x80\x82\n"
                    "  - s: Now check the data.\n"
                    "    translate: true\n"
                    "    t: \xE7\x8E\xB0\xE5\x9C\xA8\xE7\x9C\x8B\xE6\x95\xB0\xE6\x8D\xAE\xE3\x80\x82"
                });
            }
            if (body.find("launch until Friday.") != std::string::npos) {
                return makeOaiSseReply({ "merge: true\ntranslate: true\nt: \xE6\x88\x91\xE4\xBB\xAC\xE5\x86\xB3\xE5\xAE\x9A\xE6\x8A\x8A\xE5\x8F\x91\xE5\xB8\x83\xE6\x8E\xA8\xE8\xBF\x9F\xE5\x88\xB0\xE5\x91\xA8\xE4\xBA\x94\xE3\x80\x82" });
            }
            if (body.find("We decided to postpone the") != std::string::npos) {
                return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE6\x88\x91\xE4\xBB\xAC\xE5\x86\xB3\xE5\xAE\x9A\xE6\x8E\xA8\xE8\xBF\x9F" });
            }
            if (body.find("Yeah, if the pig presses the lever.") != std::string::npos) {
                return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE6\x98\xAF\xE7\x9A\x84\xEF\xBC\x8C\xE5\xA6\x82\xE6\x9E\x9C\xE7\x8C\xAA\xE6\x8C\x89\xE4\xB8\x8B\xE6\x8B\x89\xE6\x9D\x86\xE3\x80\x82" });
            }
            if (body.find("Yeah, if the pig presses") != std::string::npos) {
                return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE6\x98\xAF\xE7\x9A\x84\xEF\xBC\x8C\xE5\xA6\x82\xE6\x9E\x9C\xE7\x8C\xAA\xE6\x8C\x89\xE4\xB8\x8B" });
            }
            return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE5\xB7\xB2\xE5\xAE\x8C\xE6\x88\x90\xE3\x80\x82" });
        }));
        sim.cfg.ai.provider = "cloud_api"; sim.cfg.targetLanguage = "Simplified Chinese";
        sim.route.kind = CaptionRouteKind::TwoStageOpenAiCloud;
        sim.route.translateEndpoint = sim.srv.baseUrl() + "/v1/chat/completions";
        sim.route.translateModel = "qwen4-35b-a3b";
        sim.configure();

        const uint64_t nowMs = platform::monotonicMs();
        sim.pushTurn(1, "First finished sentence.", true, false, true, nowMs - 7000ULL);
        sim.pushTurn(2, "Yeah, if the pig presses", false, true, true, nowMs);
        EXPECT_EQ(sim.gotLive, std::string("\xE6\x98\xAF\xE7\x9A\x84\xEF\xBC\x8C\xE5\xA6\x82\xE6\x9E\x9C\xE7\x8C\xAA\xE6\x8C\x89\xE4\xB8\x8B"));
        sim.pushTurn(2, "Yeah, if the pig presses the lever.", true, false, true, nowMs + 100ULL);
        EXPECT_EQ(sim.gotFinal, std::string("\xE6\x98\xAF\xE7\x9A\x84\xEF\xBC\x8C\xE5\xA6\x82\xE6\x9E\x9C\xE7\x8C\xAA\xE6\x8C\x89\xE4\xB8\x8B\xE6\x8B\x89\xE6\x9D\x86\xE3\x80\x82"));

        sim.pushTurn(3, "We decided to postpone the", true, false, true, nowMs + 400ULL);
        sim.pushTurn(4, "launch until Friday.", true, false, true, nowMs + 900ULL);
        EXPECT_EQ(sim.mergeCommitCount, static_cast<size_t>(1));

        sim.pushTurn(5, "First point is clear. Now check the data.", true, false, true, nowMs + 8000ULL);
        {
            std::lock_guard<std::mutex> lk(sim.mu);
            EXPECT_EQ(sim.center.segments().size(), static_cast<size_t>(5));
            EXPECT_TRUE(sim.center.segments().back().splitTail);
        }
        {
            std::lock_guard<std::mutex> lk(capMu);
            EXPECT_TRUE(userBodies.size() >= 4u);
            if (userBodies.size() >= 4u) {
                EXPECT_TRUE(userBodies[1].find("prev_id: null") != std::string::npos); // >6s gap -> prev_id: null
                EXPECT_TRUE(userBodies[1].find("pieces[") != std::string::npos);
            }
        }
        sim.shutdown();
    }
}

void testLocalSpeechStreamAndFallbackPipeline() {
    // 1) LocalSpeechAudioWindow soft-slide breath-pause non-rewind invariant
    {
        LocalSpeechAudioWindow win;
        const auto sp17500 = makeVoicedSpeechPcm16(17500), sil200 = makeSilencePcm16(200);
        const auto sp2500 = makeVoicedSpeechPcm16(2500), sp100 = makeVoicedSpeechPcm16(100);
        win.feedPcm16(sp17500.data(), sp17500.size());
        win.feedPcm16(sil200.data(), sil200.size());
        win.feedPcm16(sp2500.data(), sp2500.size());
        LocalAsrDecodeTask liveSnap;
        EXPECT_TRUE(win.tryPopNextTask(liveSnap) && !liveSnap.isFinal);
        const uint64_t displayedFrames = liveSnap.totalFramesAtSnap;
        EXPECT_TRUE(win.recordInterimResult(
            liveSnap.utteranceId, liveSnap.totalVoicedAtSnap, liveSnap.trailingSilenceFrames,
            "Right next to an event they were having", liveSnap.totalFramesAtSnap, "language English"));
        win.feedPcm16(sil200.data(), sil200.size());
        win.feedPcm16(sp100.data(), sp100.size());
        LocalAsrDecodeTask cutTask;
        EXPECT_TRUE(win.tryPopNextTask(cutTask) && cutTask.isFinal);
        EXPECT_TRUE(cutTask.totalFramesAtSnap >= displayedFrames);
    }

    // 2) LocalSpeechStream Qwen3-ASR native <asr_text> assistant prefill, temperature==0.0, userParts==1,
    //    reasoning_content language capture, frozen mid-turn system prompt, & "language None" silence suppression
    {
        struct CapturedAsrReq {
            std::string systemContent, assistantContent;
            double temperature = -1.0;
            size_t userParts = 0;
            bool hasAssistant = false;
        };
        std::mutex reqMu;
        std::vector<CapturedAsrReq> capturedReqs;
        std::atomic<int> callNum{ 0 };

        TestHttpMockServer asrSrv;
        EXPECT_TRUE(asrSrv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            const JsonValue j = req.json();
            CapturedAsrReq cap; cap.temperature = j.get("temperature").asDouble(-1.0);
            if (j.get("messages").isArray()) {
                for (const auto& m : j.get("messages").asArray()) {
                    const std::string role = m.get("role").asString();
                    if (role == "system") cap.systemContent = m.get("content").asString();
                    else if (role == "user" && m.get("content").isArray()) cap.userParts = m.get("content").asArray().size();
                    else if (role == "assistant") { cap.hasAssistant = true; cap.assistantContent = m.get("content").asString(); }
                }
            }
            { std::lock_guard<std::mutex> lk(reqMu); capturedReqs.push_back(std::move(cap)); }

            const int n = ++callNum;
            if (n == 1) return MockHttpReply::sse({ makeOaiDeltaPayload("", "language English"), makeOaiDeltaPayload("We can hear voices") });
            if (n == 2) return MockHttpReply::sse({ makeOaiDeltaPayload("", "language English"), makeOaiDeltaPayload("We can hear old voices call out now") });
            if (n == 3) return MockHttpReply::sse({ makeOaiDeltaPayload(" old voices calling"), makeOaiDeltaPayload(" from the abyss.") });
            if (n == 4) return MockHttpReply::sse({ makeOaiDeltaPayload(" voices calling"), makeOaiDeltaPayload(" from the abyss.") });
            if (n == 5) return MockHttpReply::sse({ makeOaiDeltaPayload("", "language None"), makeOaiDeltaPayload("spurious background noise") });
            return MockHttpReply::sse({ makeOaiDeltaPayload("", "language English"), makeOaiDeltaPayload("Post silence turn.") });
        }));

        std::mutex updMu, hintMu; std::condition_variable updCv;
        std::vector<CaptionTurnUpdate> updates;
        CaptionCenter center("Simplified Chinese", CaptionDisplayMode::OriginalOnly, false);
        std::string dynamicHint = "InitialDomain, Abyss";

        LocalSpeechStream stream;
        LocalSpeechWindowConfig wcfg; wcfg.leadInMinFrames = 24; wcfg.redecodeStepFrames = 24; wcfg.endPauseSilenceFrames = 30;
        stream.setEndpointOverrideForTests(asrSrv.baseUrl() + "/v1/chat/completions", "qwen3-asr-1.7b", wcfg);

        LocalSpeechStream::Callbacks scbs;
        scbs.onTurnUpdate = [&](uint64_t, const CaptionTurnUpdate& upd) {
            std::lock_guard<std::mutex> lk(updMu);
            center.applyTurnUpdate(upd, platform::monotonicMs());
            updates.push_back(upd); updCv.notify_all();
        };
        scbs.queryContext = [&](uint64_t, std::string& outHint, std::string& outPrior) {
            std::lock_guard<std::mutex> lk(hintMu); outHint = dynamicHint; outPrior = "Earlier sentence.";
        };
        stream.setCallbacks(std::move(scbs));

        AppConfig lcfg; InstalledModel lm; lm.id = "qwen3-asr-1.7b";
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        stream.configureSession(1, lcfg, lm, cancel, false);

        const auto sp600 = makeVoicedSpeechPcm16(600), sil700 = makeSilencePcm16(700);
        auto waitUpdates = [&](size_t n) {
            std::unique_lock<std::mutex> lk(updMu);
            return updCv.wait_for(lk, std::chrono::seconds(4), [&]() { return updates.size() >= n; });
        };

        stream.pushPcm16(sp600.data(), sp600.size(), true); EXPECT_TRUE(waitUpdates(1));
        stream.pushPcm16(sp600.data(), sp600.size(), true); EXPECT_TRUE(waitUpdates(2));
        { std::lock_guard<std::mutex> lk(hintMu); dynamicHint = "CHANGED_MID_TURN"; }
        stream.pushPcm16(sp600.data(), sp600.size(), true); EXPECT_TRUE(waitUpdates(3));
        stream.pushPcm16(sil700.data(), sil700.size(), true); EXPECT_TRUE(waitUpdates(4));

        std::vector<int16_t> uttWithPause = sp600;
        uttWithPause.insert(uttWithPause.end(), sil700.begin(), sil700.end());
        stream.pushPcm16(uttWithPause.data(), uttWithPause.size(), true);
        EXPECT_TRUE(asrSrv.waitForRequests(5));
        stream.pushPcm16(uttWithPause.data(), uttWithPause.size(), true);
        EXPECT_TRUE(waitUpdates(5));
        stream.shutdownBlocking(); stream.shutdownWorker(); asrSrv.stop();

        {
            std::lock_guard<std::mutex> lk(reqMu);
            EXPECT_EQ(capturedReqs.size(), static_cast<size_t>(6));
            if (capturedReqs.size() == 6u) {
                EXPECT_NEAR(capturedReqs[0].temperature, 0.0, 1e-9);
                EXPECT_EQ(capturedReqs[0].userParts, static_cast<size_t>(1));
                EXPECT_TRUE(!capturedReqs[0].hasAssistant && !capturedReqs[1].hasAssistant);
                EXPECT_TRUE(capturedReqs[0].systemContent.find("InitialDomain, Abyss") != std::string::npos);
                EXPECT_TRUE(capturedReqs[0].systemContent.find("Earlier sentence.") != std::string::npos);
                EXPECT_TRUE(capturedReqs[2].hasAssistant && capturedReqs[3].hasAssistant && !capturedReqs[4].hasAssistant);
                EXPECT_EQ(capturedReqs[2].assistantContent, std::string("language English<asr_text>We can hear"));
                EXPECT_EQ(capturedReqs[2].systemContent, capturedReqs[0].systemContent);
                EXPECT_EQ(capturedReqs[3].assistantContent, std::string("language English<asr_text>We can hear old"));
                EXPECT_EQ(capturedReqs[3].systemContent, capturedReqs[0].systemContent);
                EXPECT_TRUE(capturedReqs[4].systemContent.find("CHANGED_MID_TURN") != std::string::npos);
            }
        }
        EXPECT_EQ(updates.size(), static_cast<size_t>(5));
        if (updates.size() == 5u) {
            const uint64_t tid1 = updates[0].turnId;
            EXPECT_TRUE(updates[1].turnId == tid1 && updates[2].turnId == tid1 && updates[3].turnId == tid1);
            EXPECT_EQ(updates[1].detectedLanguageCode, std::string("en"));
            EXPECT_EQ(updates[2].stablePrefix, std::string("We can hear"));
            EXPECT_EQ(updates[3].fullText, std::string("We can hear old voices calling from the abyss."));
            EXPECT_TRUE(updates[3].isFinal && updates[4].isFinal);
            EXPECT_EQ(updates[4].fullText, std::string("Post silence turn."));
        }
        EXPECT_EQ(center.segments().size(), static_cast<size_t>(2));
    }

    // 3) Dual-worker CaptionFallbackPipeline: same-turn continuation serialization vs stalled peer-utterance completion
    {
        RequestGate ch1Gate;
        std::atomic<int> seqA{ 0 }; std::atomic<bool> secondSawPrefix{ false };
        FallbackPipeHarness hA;
        EXPECT_TRUE(hA.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (++seqA == 1) {
                ch1Gate.enter();
                return makeOaiSseReply({ "O: We built a concurrent audio pipeline\nT: \xE7\xAC\xAC\xE4\xB8\x80\xE9\x83\xA8\xE5\x88\x86" });
            }
            if (req.body.find("[Active incomplete sentence]") != std::string::npos &&
                req.body.find("We built a concurrent audio pipeline") != std::string::npos) secondSawPrefix.store(true);
            return makeOaiSseReply({ "O: We built a concurrent audio pipeline that keeps sentences on one line.\nT: \xE5\xAE\x8C\xE6\x95\xB4\xE8\xAF\x91\xE6\x96\x87\xE3\x80\x82" });
        }, CaptionDisplayMode::Bilingual));

        hA.pushChunk(1200, false, false);
        EXPECT_TRUE(ch1Gate.waitEntered(1));
        hA.pushChunk(1200, true, true, (kCaptionSampleRate * 160) / 1000);
        EXPECT_EQ(hA.srv.requestCount(), static_cast<size_t>(1));
        ch1Gate.release();
        EXPECT_TRUE(hA.waitDone(2));
        hA.shutdown();
        EXPECT_TRUE(secondSawPrefix.load());
        EXPECT_EQ(hA.center.segments().size(), static_cast<size_t>(1));

        RequestGate u1Gate;
        std::atomic<int> seqB{ 0 }; std::atomic<bool> u2Extended{ false };
        FallbackPipeHarness hB;
        EXPECT_TRUE(hB.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            const int idx = ++seqB;
            if (idx == 1) { u1Gate.enter(); return makeOaiSseReply({ "O: Slow first utterance completed.\nT: [SAME]" }); }
            if (idx == 2) return makeOaiSseReply({ "O: Fast second utterance starts\nT: [SAME]" });
            if (req.body.find("[Active incomplete sentence]") != std::string::npos &&
                req.body.find("Fast second utterance starts") != std::string::npos) u2Extended.store(true);
            return makeOaiSseReply({ "O: Fast second utterance starts and finishes immediately.\nT: [SAME]" });
        }, CaptionDisplayMode::OriginalOnly));

        hB.pushChunk(1000, false, true);
        EXPECT_TRUE(u1Gate.waitEntered(1));
        hB.pushChunk(1000, false, false);
        EXPECT_TRUE(hB.waitDone(1));
        hB.pushChunk(1000, true, true);
        EXPECT_TRUE(hB.waitDone(2));
        u1Gate.release();
        EXPECT_TRUE(hB.waitDone(3));
        hB.shutdown();
        EXPECT_TRUE(u2Extended.load());
        EXPECT_TRUE(hB.u2Order > 0 && hB.u1Order > 0 && hB.u2Order < hB.u1Order);
        EXPECT_EQ(hB.center.segments().size(), static_cast<size_t>(2));
    }
}

void testCaptionWorkerLifecycleAndZeroIdleThreads() {
    // 1) Dynamic CaptionTranslationPool (0 -> 1 local -> 5 cloud -> 0 idle timeout & 0ms stopSession) + sub-engine guards
    {
        LocalSpeechStream idleLs;
        EXPECT_FALSE(idleLs.hasLiveWorkers() || idleLs.hasUnreapedWorkers());
        idleLs.requestStopAndUnload(1);
        EXPECT_FALSE(idleLs.hasLiveWorkers() || idleLs.hasUnreapedWorkers());

        RequestGate localGate, cloudGate;
        TestHttpMockServer trSrv;
        EXPECT_TRUE(trSrv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.body.find("LOCAL_HOLD_1") != std::string::npos) localGate.enter();
            if (req.body.find("CLOUD_SCALE_") != std::string::npos) cloudGate.enter();
            return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE5\xB7\xB2\xE7\xBF\xBB\xE8\xAF\x91" });
        }));

        CaptionTranslationPool pool;
        EXPECT_EQ(pool.liveWorkerCount(), static_cast<size_t>(0));
        std::mutex mu;
        std::condition_variable doneCv, retCv;
        int doneCount = 0;
        pool.setOnWorkerRetired([&]() { std::lock_guard<std::mutex> lk(mu); retCv.notify_all(); });

        CaptionTranslateCallbacks cbs;
        cbs.onProposalCompleted = [&](uint64_t, const CaptionLlmProposalCompleted&, const std::string&) {
            std::lock_guard<std::mutex> lk(mu);
            ++doneCount;
            doneCv.notify_all();
        };
        pool.configure(AppConfig{}, std::move(cbs));
        pool.resetSession(1);
        EXPECT_EQ(pool.liveWorkerCount(), static_cast<size_t>(0));

        auto waitDoneCount = [&](int want) {
            std::unique_lock<std::mutex> lk(mu);
            return doneCv.wait_for(lk, std::chrono::seconds(3), [&]() { return doneCount >= want; });
        };
        auto waitZeroWorkers = [&](int timeoutMs = 3000) {
            std::unique_lock<std::mutex> lk(mu);
            return retCv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                  [&]() { return pool.liveWorkerCount() == 0u; });
        };

        CaptionTranslateTarget locTgt;
        locTgt.endpoint = trSrv.baseUrl() + "/v1/chat/completions";
        locTgt.model = "qwen-local";
        locTgt.isLocalServer = true;
        locTgt.targetLanguage = "Simplified Chinese";
        pool.submit(makeJob(1, 1, "LOCAL_HOLD_1 first local sentence.", true, locTgt));
        pool.submit(makeJob(2, 1, "Second queued local sentence.", true, locTgt));
        pool.submit(makeJob(3, 1, "Third queued local sentence.", true, locTgt));
        EXPECT_TRUE(localGate.waitEntered(1));
        EXPECT_EQ(pool.liveWorkerCount(), static_cast<size_t>(1));
        localGate.release();
        EXPECT_TRUE(waitDoneCount(3));
        EXPECT_EQ(pool.liveWorkerCount(), static_cast<size_t>(1));

        pool.setForceCloudConcurrencyForTests(true);
        CaptionTranslateTarget cldTgt = locTgt;
        cldTgt.model = "cloud-fast";
        cldTgt.isLocalServer = false;
        for (uint64_t s = 11; s <= 15; ++s) {
            pool.submit(makeJob(s, 1, "CLOUD_SCALE_" + std::to_string(s) + " concurrent clause.", true, cldTgt));
        }
        EXPECT_TRUE(cloudGate.waitEntered(5));
        EXPECT_EQ(pool.liveWorkerCount(), static_cast<size_t>(5));
        cloudGate.release();
        EXPECT_TRUE(waitDoneCount(8));

        pool.setIdleTimeoutMsForTests(35);
        EXPECT_TRUE(waitZeroWorkers(3000));
        pool.reapRetiredThreads();
        EXPECT_FALSE(pool.hasUnreapedWorkers());

        pool.setIdleTimeoutMsForTests(12000);
        pool.resetSession(2);
        pool.submit(makeJob(21, 2, "Warm sentence alpha.", true, cldTgt));
        pool.submit(makeJob(22, 2, "Warm sentence beta.", true, cldTgt));
        EXPECT_TRUE(waitDoneCount(10));
        EXPECT_TRUE(pool.liveWorkerCount() >= 1u && pool.liveWorkerCount() <= 2u);
        const uint64_t tStop0 = platform::monotonicMs();
        pool.stopSession(3);
        EXPECT_TRUE(waitZeroWorkers(1500));
        EXPECT_TRUE(platform::monotonicMs() - tStop0 < 1200ULL);
        pool.reapRetiredThreads();
        EXPECT_FALSE(pool.hasUnreapedWorkers());
        trSrv.stop();
    }

    // 2) CaptionOrchestrator start() -> active ASR/TOON translation/context -> non-blocking stopAsync() -> 0 threads
    //    + 20-iteration rapid stopAsync() -> immediate start() back-to-back stress loop
    {
        RequestGate holdTransGate;
        std::atomic<bool> holdNextTrans{ false };
        std::atomic<int> asrTurnSeq{ 0 };
        TestHttpMockServer orchSrv;
        EXPECT_TRUE(orchSrv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path.find("/audio/transcriptions") != std::string::npos) {
                const int seq = ++asrTurnSeq;
                return MockHttpReply::json(
                    200,
                    std::string(R"({"text":"Zero idle thread caption architecture clause )") +
                        std::to_string(seq) + R"( works cleanly."})");
            }
            if (req.body.find("TOPIC:") != std::string::npos) {
                return MockHttpReply::json(
                    200,
                    R"({"choices":[{"index":0,"message":{"role":"assistant","content":"TOPIC: Systems Architecture\nGLOSSARY: caption=\u5b57\u5e55\nASR: caption"}}]})");
            }
            if (holdNextTrans.exchange(false, std::memory_order_acq_rel)) holdTransGate.enter();
            return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE9\x9B\xB6\xE7\xA9\xBA\xE9\x97\xB2\xE7\xBA\xBF\xE7\xA8\x8B\xE6\x9E\xB6\xE6\x9E\x84\xE3\x80\x82" });
        }));

        ModelManager emptyMm(L"__hoverdict_nonexistent_zero_idle_orch_mm__");
        CaptionOrchestrator orch;
        orch.setDisableHardwareAudioCaptureForTests(true);
        EXPECT_EQ(orch.debugTotalLiveThreadsForTests(), static_cast<size_t>(0));
        orch.stopAsync();
        EXPECT_EQ(orch.debugTotalLiveThreadsForTests(), static_cast<size_t>(0));

        std::mutex snapMu;
        std::condition_variable snapCv;
        orch.attach(&emptyMm, nullptr, [&]() {
            std::lock_guard<std::mutex> lk(snapMu);
            snapCv.notify_all();
        });

        AppConfig cfg;
        cfg.ai.enabled = true;
        cfg.ai.provider = "cloud_api";
        cfg.ai.cloudEndpoint = orchSrv.baseUrl() + "/v1/chat/completions";
        cfg.ai.cloudModel = "gpt-4o-mini";
        cfg.ai.cloudApiKey = "test-key";
        cfg.captionSource = "mic";
        cfg.captionDisplayMode = "bilingual";
        cfg.targetLanguage = "Simplified Chinese";

        std::vector<int16_t> uttPcm = makeVoicedSpeechPcm16(900);
        const auto silPcm = makeSilencePcm16(750);
        uttPcm.insert(uttPcm.end(), silPcm.begin(), silPcm.end());

        auto waitOrchestratorZeroThreads = [&](int timeoutMs = 4000) {
            const uint64_t deadline = platform::monotonicMs() + static_cast<uint64_t>(timeoutMs);
            while (platform::monotonicMs() < deadline) {
                if (orch.debugTotalLiveThreadsForTests() == 0u) return true;
                platform::sleepMs(5);
            }
            return orch.debugTotalLiveThreadsForTests() == 0u;
        };

        orch.start(cfg);
        bool sawTranslatedSeg = false;
        const uint64_t tStartDeadline = platform::monotonicMs() + 4000ULL;
        while (platform::monotonicMs() < tStartDeadline) {
            if (orchSrv.requestCountForPath("/audio/transcriptions") == 0u) {
                orch.debugInjectAudioForTests(uttPcm.data(), uttPcm.size());
            }
            const auto snap = orch.snapshot();
            if (!snap.segments.empty() && !snap.segments[0].translation.empty() && !snap.segments[0].streaming) {
                sawTranslatedSeg = true;
                break;
            }
            std::unique_lock<std::mutex> lk(snapMu);
            snapCv.wait_for(lk, std::chrono::milliseconds(25));
        }
        EXPECT_TRUE(sawTranslatedSeg);
        EXPECT_TRUE(orch.debugTotalLiveThreadsForTests() >= 3u);

        holdNextTrans.store(true, std::memory_order_release);
        orch.debugInjectAudioForTests(uttPcm.data(), uttPcm.size());
        EXPECT_TRUE(holdTransGate.waitEntered(1));

        const uint64_t tUiStop0 = platform::monotonicMs();
        orch.stopAsync();
        const uint64_t uiStopElapsedMs = platform::monotonicMs() - tUiStop0;
        EXPECT_TRUE(uiStopElapsedMs < 250ULL);
        holdTransGate.release();

        EXPECT_TRUE(waitOrchestratorZeroThreads(4000));
        EXPECT_EQ(orch.debugTotalLiveThreadsForTests(), static_cast<size_t>(0));

        for (int iter = 0; iter < 20; ++iter) {
            orch.start(cfg);
            orch.debugInjectAudioForTests(uttPcm.data(), uttPcm.size());
            if ((iter & 3) == 1) orch.setDisplayMode(CaptionDisplayMode::OriginalOnly, cfg);
            else if ((iter & 3) == 2) orch.setDisplayMode(CaptionDisplayMode::Bilingual, cfg);
            orch.stopAsync();
        }
        EXPECT_TRUE(waitOrchestratorZeroThreads(4000));
        EXPECT_EQ(orch.debugTotalLiveThreadsForTests(), static_cast<size_t>(0));

        orch.shutdownBlocking();
        EXPECT_EQ(orch.debugTotalLiveThreadsForTests(), static_cast<size_t>(0));
        orchSrv.stop();
    }
}

void testEventDrivenPrimitivesAndScaleDown() {
    // 1) CaptionTranslationPool scales 5 -> 1 even while steady 1-clause completions keep calling releaseAndEmit
    {
        RequestGate burstGate;
        TestHttpMockServer srv;
        EXPECT_TRUE(srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.body.find("BURST_HOLD_") != std::string::npos) burstGate.enter();
            return makeOaiSseReply({ "merge: false\ntranslate: true\nt: \xE5\xB7\xB2\xE7\xBF\xBB\xE8\xAF\x91" });
        }));
        CaptionTranslationPool pool;
        pool.setForceCloudConcurrencyForTests(true);
        pool.setIdleTimeoutMsForTests(80);
        std::mutex mu; std::condition_variable cv; int finished = 0;
        CaptionTranslateCallbacks cbs;
        cbs.onProposalCompleted = [&](uint64_t, const CaptionLlmProposalCompleted&, const std::string&) {
            std::lock_guard<std::mutex> lk(mu); ++finished; cv.notify_all();
        };
        pool.configure(AppConfig{}, std::move(cbs));
        pool.resetSession(1);
        CaptionTranslateTarget tgt;
        tgt.endpoint = srv.baseUrl() + "/v1/chat/completions";
        tgt.model = "cloud-fast"; tgt.targetLanguage = "Simplified Chinese";
        for (uint64_t s = 1; s <= 5; ++s) {
            pool.submit(makeJob(s, 1, "BURST_HOLD_" + std::to_string(s) + " clause.", true, tgt));
        }
        EXPECT_TRUE(burstGate.waitEntered(5));
        EXPECT_EQ(pool.liveWorkerCount(), static_cast<size_t>(5));
        burstGate.release();
        { std::unique_lock<std::mutex> lk(mu); EXPECT_TRUE(cv.wait_for(lk, std::chrono::seconds(3), [&]() { return finished >= 5; })); }

        uint64_t nextSeg = 10; bool scaledDown = false;
        const uint64_t deadline = platform::monotonicMs() + 2500ULL;
        while (platform::monotonicMs() < deadline) {
            const int prev = finished;
            pool.submit(makeJob(nextSeg++, 1, "Steady single sentence traffic.", true, tgt));
            { std::unique_lock<std::mutex> lk(mu); cv.wait_for(lk, std::chrono::milliseconds(500), [&]() { return finished > prev; }); }
            if (pool.liveWorkerCount() <= 1u) { scaledDown = true; break; }
            platform::sleepMs(20);
        }
        EXPECT_TRUE(scaledDown);
        pool.stopSession(2); pool.reapRetiredThreads(); srv.stop();
    }

    // 2) CaptionFallbackPipeline::setLocalOnly(true) never strands a queued chunk when Slot 0 retired first
    {
        RequestGate slot0Gate, slot1Gate; std::atomic<int> reqIdx{ 0 };
        FallbackPipeHarness fb;
        EXPECT_TRUE(fb.start([&](const RecordedHttpRequest&) -> MockHttpReply {
            const int n = ++reqIdx;
            if (n == 1) slot0Gate.enter();
            if (n == 2) slot1Gate.enter();
            return makeOaiSseReply({ "O: Fallback chunk survived localOnly toggle.\nT: [SAME]" });
        }, CaptionDisplayMode::OriginalOnly));
        fb.pipe.setIdleTimeoutMsForTests(60);
        fb.pushChunk(800, false, true); EXPECT_TRUE(slot0Gate.waitEntered(1));
        fb.pushChunk(800, false, true); EXPECT_TRUE(slot1Gate.waitEntered(1));
        EXPECT_EQ(fb.pipe.liveWorkerCount(), static_cast<size_t>(2));
        slot0Gate.release(); EXPECT_TRUE(fb.waitDone(1));
        const uint64_t waitRetire = platform::monotonicMs() + 1500ULL;
        while (platform::monotonicMs() < waitRetire && fb.pipe.liveWorkerCount() > 1u) platform::sleepMs(10);
        EXPECT_EQ(fb.pipe.liveWorkerCount(), static_cast<size_t>(1));
        fb.pipe.setIdleTimeoutMsForTests(5000);
        slot1Gate.release(); EXPECT_TRUE(fb.waitDone(2));
        fb.pushChunk(800, false, true);
        fb.pipe.setLocalOnly(true);
        EXPECT_TRUE(fb.waitDone(3));
        fb.shutdown();
    }

    // 3) WebSocketClient duplex close FSM: server-side close/drop immediately fails subsequent/concurrent sends
    {
        LoopbackMockWsServer srv;
        std::atomic<bool> allowDrop{ false };
        EXPECT_TRUE(srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            uint8_t op = 0; std::string msg;
            if (cc.recvMsg(op, msg)) {
                cc.sendClose(1011, "server-drop");
            }
            const uint64_t dl = platform::monotonicMs() + 1500ULL;
            while (!allowDrop.load(std::memory_order_acquire) && platform::monotonicMs() < dl) {
                platform::sleepMs(10);
            }
        }));
        std::mutex mu; std::condition_variable cv; bool closedOrErr = false;
        platform::WebSocketClient ws;
        platform::WebSocketConnectOptions opts; opts.url = srv.wsBaseUrl() + "/duplex";
        platform::WebSocketCallbacks cbs;
        cbs.onClosed = [&](uint16_t, const std::string&) {
            std::lock_guard<std::mutex> lk(mu); closedOrErr = true; cv.notify_all();
        };
        cbs.onError = [&](const std::string&) {
            std::lock_guard<std::mutex> lk(mu); closedOrErr = true; cv.notify_all();
        };
        std::string err;
        EXPECT_TRUE(ws.connect(opts, std::move(cbs), nullptr, err));
        EXPECT_TRUE(ws.sendText("trigger-drop", err));
        {
            std::unique_lock<std::mutex> lk(mu);
            EXPECT_TRUE(cv.wait_for(lk, std::chrono::seconds(2), [&]() { return closedOrErr; }));
        }
        const auto tSend0 = std::chrono::steady_clock::now();
        std::string sendErr;
        const bool sendOk = ws.sendText("after-drop", sendErr);
        const double sendMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tSend0).count();
        EXPECT_FALSE(sendOk);
        EXPECT_TRUE(sendMs < 500.0);
        allowDrop.store(true, std::memory_order_release);
        ws.close();
        srv.stop();
    }
}
