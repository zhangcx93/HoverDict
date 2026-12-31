#include "test_harness.h"
#include "test_net_mocks.h"

#include "audio/audio_codec.h"
#include "audio/tts_cloud.h"
#include "caption/caption_center.h"
#include "caption/realtime_caption_session.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "platform/platform.h"
#include "platform/websocket.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <string>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_mock;

namespace {

bool acceptGeminiSetup(const LoopbackMockWsServer::ClientConn& cc, std::string* outSetup = nullptr) {
    uint8_t op = 0; std::string tmp;
    if (!cc.recvMsg(op, outSetup ? *outSetup : tmp)) return false;
    return cc.sendText("{\"setupComplete\":{}}");
}

void sendTextBatch(const LoopbackMockWsServer::ClientConn& cc, std::initializer_list<const char*> frames) {
    for (const char* f : frames) cc.sendText(f);
}

struct RealtimeSessionHarness {
    LoopbackMockWsServer srv;
    RealtimeCaptionSession session;
    mutable std::mutex mu;
    std::condition_variable cv;
    CaptionCenter rec;
    LlmTranslationWatcher watcher{ rec };
    std::vector<CaptionTurnUpdate> turns;
    std::vector<std::string> interims, finals, txSetups, txPokes, promotes;
    size_t externalTransActions = 0;
    int boundaries = 0, closedConns = 0;
    bool expectTranslation = false, stopping = false;

    ~RealtimeSessionHarness() { shutdown(); }

    RealtimeCaptionCallbacks makeCallbacks() {
        rec.configure("Simplified Chinese",
                      expectTranslation ? CaptionDisplayMode::Bilingual : CaptionDisplayMode::OriginalOnly,
                      expectTranslation);
        RealtimeCaptionCallbacks cbs;
        cbs.onTurnUpdate = [this](const CaptionTurnUpdate& u) {
            std::lock_guard<std::mutex> lk(mu);
            rec.setRouteCapability(expectTranslation);
            rec.applyTurnUpdate(u, platform::monotonicMs());
            for (const auto& ef : watcher.drainEffects()) if (ef.kind != CaptionLlmEffectKind::Cancel) ++externalTransActions;
            turns.push_back(u); cv.notify_all();
        };
        cbs.onInterimTranscript = [this](const std::string& t) { std::lock_guard<std::mutex> lk(mu); interims.push_back(t); cv.notify_all(); };
        cbs.onFinalTranscript = [this](const std::string& t) { std::lock_guard<std::mutex> lk(mu); finals.push_back(t); cv.notify_all(); };
        cbs.onSessionBoundary = [this]() {
            std::lock_guard<std::mutex> lk(mu);
            ++boundaries; rec.setRouteCapability(expectTranslation); rec.sealOpenTurns(platform::monotonicMs()); cv.notify_all();
        };
        cbs.onWireTrace = [this](const std::string& tag, const std::string& payload) {
            std::lock_guard<std::mutex> lk(mu);
            if (tag == "TX_SETUP") txSetups.push_back(payload);
            else if (tag == "TX_POKE") txPokes.push_back(payload);
            else if (tag == "PROMOTE") promotes.push_back(payload);
            cv.notify_all();
        };
        return cbs;
    }

    void startGemini(RealtimeStreamKind kind = RealtimeStreamKind::GeminiLiveTranscribe, uint64_t softTok = 0,
                     uint64_t hardTok = 0, uint64_t stallMs = 0, uint64_t vocabAgeMs = 0,
                     const std::string& prompt = {}, const std::string& targetLang = "zh-Hans") {
        RealtimeSessionConfig cfg; cfg.kind = kind; cfg.endpoint = srv.httpBaseUrl() + "/v1beta"; cfg.apiKey = "test-key";
        cfg.initialPromptHint = prompt; cfg.targetLanguageCode = targetLang;
        cfg.freshRolloverSoftTokens = softTok; cfg.freshRolloverHardTokens = hardTok;
        cfg.stallWatchdogMs = stallMs; cfg.vocabRefreshMinAgeMs = vocabAgeMs;
        session.start(cfg, makeCallbacks());
    }

    void startOpenAi(const std::string& prompt = {}) {
        RealtimeSessionConfig cfg;
        cfg.kind = RealtimeStreamKind::OpenAiRealtimeTranscribe;
        cfg.endpoint = srv.httpBaseUrl(); cfg.apiKey = "sk-mock"; cfg.initialPromptHint = prompt;
        session.start(cfg, makeCallbacks());
    }

    void pushVoiced(int ms, float amp = 0.28f) { const auto p = makeVoicedSpeechPcm16(ms, amp); session.pushPcm16(p.data(), p.size()); }
    void pushSilence(int ms) { const std::vector<int16_t> s(static_cast<size_t>((kCaptionSampleRate * ms) / 1000), 0); session.pushPcm16(s.data(), s.size()); }
    void pushBgm(int ms, int peak = 1800) { const auto b = makeLowFreqBgmPcm16(ms, peak); session.pushPcm16(b.data(), b.size()); }
    void noteConnClosed() { std::lock_guard<std::mutex> lk(mu); ++closedConns; cv.notify_all(); }

    template <typename Pred>
    bool waitUntil(Pred&& pred, int timeoutMs = 3500) {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), std::forward<Pred>(pred));
    }
    bool waitForSetups(size_t n) { return waitUntil([&]() { return txSetups.size() >= n; }); }
    bool waitForPromotes(size_t n) { return waitUntil([&]() { return promotes.size() >= n; }); }
    bool waitForFinals(size_t n) { return waitUntil([&]() { return finals.size() >= n; }); }

    void shutdown() {
        { std::lock_guard<std::mutex> lk(mu); stopping = true; }
        cv.notify_all(); session.stop(); srv.stop();
    }
};

} // namespace

void testWebSocketTransportAndSessionLifecycle() {
    // 1) Native platform::WebSocketClient full-duplex text, binary, and close 1000 handshake
    {
        LoopbackMockWsServer srv;
        EXPECT_TRUE(srv.start([](const LoopbackMockWsServer::ClientConn& cc) {
            uint8_t op = 0; std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            cc.sendText("echo:" + msg);
            cc.sendBinary("bin:" + msg);
            cc.sendClose(1000, "done");
        }));

        std::mutex mu; std::condition_variable cv;
        std::string gotText, gotBin, gotReason, err;
        uint16_t gotCloseCode = 0; bool closed = false;
        platform::WebSocketClient ws;
        platform::WebSocketConnectOptions opts; opts.url = srv.wsBaseUrl() + "/test";
        platform::WebSocketCallbacks cbs;
        cbs.onTextMessage = [&](const std::string& t) { std::lock_guard<std::mutex> lk(mu); gotText = t; cv.notify_all(); };
        cbs.onBinaryMessage = [&](const uint8_t* d, size_t n) {
            std::lock_guard<std::mutex> lk(mu); gotBin.assign(reinterpret_cast<const char*>(d), n); cv.notify_all();
        };
        cbs.onClosed = [&](uint16_t code, const std::string& reason) {
            std::lock_guard<std::mutex> lk(mu); gotCloseCode = code; gotReason = reason; closed = true; cv.notify_all();
        };
        EXPECT_TRUE(ws.connect(opts, std::move(cbs), nullptr, err) && ws.sendText("hello-ws", err));
        { std::unique_lock<std::mutex> lk(mu); EXPECT_TRUE(cv.wait_for(lk, std::chrono::seconds(3), [&]() { return closed; })); }
        ws.close(); srv.stop();
        EXPECT_EQ(gotText, std::string("echo:hello-ws"));
        EXPECT_EQ(gotBin, std::string("bin:hello-ws"));
        EXPECT_TRUE(gotCloseCode == 1000u && gotReason == "done");
    }

    // 2) Binary JSON frames + setPaused(true/false) dropping paused audio & clearing stale resumptionHandle
    {
        RealtimeSessionHarness h;
        std::atomic<bool> conn2SawStaleHandle{ false };
        EXPECT_TRUE(h.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            struct CloseNote { RealtimeSessionHarness* p; ~CloseNote() { p->noteConnClosed(); } } cn{ &h }; (void)cn;
            std::string setupMsg;
            if (!acceptGeminiSetup(cc, &setupMsg)) return;
            if (cc.connId == 2 && setupMsg.find("stale_handle_123") != std::string::npos) conn2SawStaleHandle.store(true);
            cc.sendText("{\"sessionResumptionUpdate\":{\"newHandle\":\"stale_handle_123\",\"resumable\":true}}");
            uint8_t op = 0; std::string msg; int n = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (!JsonValue::parse(msg, j) || !j.get("realtimeInput").get("audio").isObject()) continue;
                h.srv.recordClientAudio(cc.connId);
                if (++n == 1 && cc.connId == 1) {
                    cc.sendBinary("{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Binary interim\"}}}");
                    cc.sendBinary("{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Binary interim growing\"}}}");
                }
                else if (n == 2 && cc.connId == 1) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"First active turn.\"}}}");
                else if (cc.connId == 2 && n == 2) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Resumed cleanly.\"}}}");
            }
        }));
        h.startGemini();
        h.pushVoiced(300);
        EXPECT_TRUE(h.waitForFinals(1) && h.session.isConnected());

        h.session.setPaused(true);
        EXPECT_TRUE(h.waitUntil([&]() { return h.closedConns >= 1; }));
        EXPECT_FALSE(h.session.isConnected());
        h.pushVoiced(300);
        EXPECT_EQ(h.srv.connCount(), 1);

        h.session.setPaused(false);
        h.pushVoiced(300);
        EXPECT_TRUE(h.srv.waitForClientAudio(2, 1) && h.session.isConnected() && h.waitForFinals(2));
        h.shutdown();
        EXPECT_EQ(h.srv.connCount(), 2);
        EXPECT_FALSE(conn2SawStaleHandle.load());
        EXPECT_EQ(h.interims.front(), std::string("Binary interim"));
        EXPECT_EQ(h.finals[1], std::string("Resumed cleanly."));
    }

    // 3) GeminiLiveTranslate expired 1007 handle retry staying Tier 0
    {
        RealtimeSessionHarness hRes;
        std::atomic<bool> conn2SawExpired{ false }, conn3KeptTier0{ false }, conn3HadHandle{ true };
        EXPECT_TRUE(hRes.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            uint8_t op = 0; std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            JsonValue root;
            const bool ok = JsonValue::parse(msg, root) && root.get("setup").isObject();
            if (cc.connId == 1) {
                sendTextBatch(cc, {
                    "{\"setupComplete\":{}}",
                    "{\"sessionResumptionUpdate\":{\"newHandle\":\"expired_tok_99\",\"resumable\":true}}",
                    "{\"goAway\":{\"timeLeft\":\"3s\"}}"
                });
                while (cc.recvMsg(op, msg) && op != 0x8) {}
            } else if (cc.connId == 2) {
                if (ok && root.get("setup").get("sessionResumption").get("handle").asString() == "expired_tok_99") conn2SawExpired.store(true);
                cc.sendClose(1007, "invalid session resumption handle");
            } else if (cc.connId == 3) {
                if (ok) {
                    conn3KeptTier0.store(root.get("setup").has("contextWindowCompression"));
                    conn3HadHandle.store(root.get("setup").get("sessionResumption").has("handle"));
                }
                cc.sendText("{\"setupComplete\":{}}");
                while (cc.recvMsg(op, msg) && op != 0x8) {
                    if (msg.find("\"audio\"") != std::string::npos) {
                        cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Tier zero preserved.\"},"
                                    "\"outputTranscription\":{\"text\":\"\xE4\xBF\x9D\xE7\x95\x99\xE9\x9B\xB6\xE5\xB1\x82\xE3\x80\x82\"},\"generationComplete\":true}}");
                    }
                }
            }
        }));
        hRes.startGemini(RealtimeStreamKind::GeminiLiveTranslate);
        EXPECT_TRUE(hRes.waitForPromotes(1));
        hRes.pushVoiced(250);
        EXPECT_TRUE(hRes.waitForFinals(1));
        hRes.shutdown();
        EXPECT_EQ(hRes.srv.connCount(), 3);
        EXPECT_TRUE(conn2SawExpired.load() && conn3KeptTier0.load() && !conn3HadHandle.load());
        EXPECT_EQ(hRes.finals[0], std::string("Tier zero preserved."));
    }

    // 4) GeminiLiveTranslate [catch-up>/inputFinished/[MUSIC]/active-turn context-refresh deferral + slow-RTT drain
    {
        RealtimeSessionHarness hLt; hLt.expectTranslation = true;
        RequestGate holdOpenTurnGate;
        EXPECT_TRUE(hLt.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; bool ran = false;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                if (cc.connId != 1 || ran || msg.find("realtimeInput") == std::string::npos) continue;
                ran = true;
                sendTextBatch(cc, {
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"[MUSIC]\"}}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Welcome to the lecture. [catch-up>\",\"languageCode\":\"en\",\"finished\":true}}}",
                    "{\"serverContent\":{\"outputTranscription\":{\"text\":\"\xE6\xAC\xA2\xE8\xBF\x8E\xE6\x9D\xA5\xE5\x88\xB0\xE8\xAE\xB2\xE5\xBA\xA7\xE3\x80\x82\",\"finished\":true}}}",
                    "{\"serverContent\":{\"outputTranscription\":{\"text\":\"ORPHAN_LEAK\",\"languageCode\":\"zh-Hans\"}}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Are these the facts? Yes, here are the facts.\",\"languageCode\":\"en\"}}}",
                    "{\"serverContent\":{\"outputTranscription\":{\"text\":\"\xE8\xBF\x99\xE4\xBA\x9B\xE6\x98\xAF\xE4\xBA\x8B\xE5\xAE\x9E\xE5\x90\x97\xEF\xBC\x9F\",\"languageCode\":\"zh-Hans\"}}}",
                    "{\"serverContent\":{\"outputTranscription\":{\"text\":\"\xE6\x98\xAF\xE7\x9A\x84\xEF\xBC\x8C\xE4\xBA\x8B\xE5\xAE\x9E\xE5\xA6\x82\xE6\xAD\xA4\xE3\x80\x82\",\"languageCode\":\"zh-Hans\"},\"generationComplete\":true}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE4\xB8\x8D\xE9\x94\x99\xE3\x80\x82\",\"languageCode\":\"zh-Hans\"},\"generationComplete\":true}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Now, my take\",\"languageCode\":\"en\"}}}",
                    "{\"serverContent\":{\"outputTranscription\":{\"text\":\"\xE7\x8E\xB0\xE5\x9C\xA8\xEF\xBC\x8C\",\"languageCode\":\"zh-Hans\"}}}"
                });
                holdOpenTurnGate.enter();
                sendTextBatch(cc, {
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\" of the book is optimistic.\",\"languageCode\":\"en\"}}}",
                    "{\"serverContent\":{\"outputTranscription\":{\"text\":\"\xE6\x88\x91\xE5\xAF\xB9\xE8\xBF\x99\xE6\x9C\xAC\xE4\xB9\xA6\xE7\x9A\x84\xE7\x9C\x8B\xE6\xB3\x95\xE6\x98\xAF\xE4\xB9\x90\xE8\xA7\x82\xE7\x9A\x84\xE3\x80\x82\",\"languageCode\":\"zh-Hans\"},\"generationComplete\":true}}"
                });
            }
        }));
        hLt.startGemini(RealtimeStreamKind::GeminiLiveTranslate, 0, 0, 0, 1);
        hLt.pushVoiced(200);
        EXPECT_TRUE(holdOpenTurnGate.waitEntered(1));
        EXPECT_TRUE(hLt.waitUntil([&]() { return hLt.finals.size() == 3u && !hLt.turns.empty() && !hLt.turns.back().isFinal; }));
        hLt.session.updateSessionContext("The Selfish Gene, Dawkins", {}, "Context: Dawkins.");
        hLt.pushSilence(500);
        EXPECT_TRUE(hLt.waitForSetups(2));
        { std::lock_guard<std::mutex> lk(hLt.mu); EXPECT_EQ(hLt.promotes.size(), static_cast<size_t>(0)); }
        holdOpenTurnGate.release();
        EXPECT_TRUE(hLt.waitForFinals(4));
        hLt.pushSilence(100);
        EXPECT_TRUE(hLt.waitForPromotes(1));
        hLt.shutdown();
        EXPECT_EQ(hLt.externalTransActions, static_cast<size_t>(0));
        EXPECT_EQ(hLt.rec.segments().size(), static_cast<size_t>(4));
        if (hLt.rec.segments().size() == 4u) {
            EXPECT_EQ(hLt.rec.segments()[0].original, std::string("Welcome to the lecture."));
            EXPECT_EQ(hLt.rec.segments()[1].original, std::string("Are these the facts? Yes, here are the facts."));
            EXPECT_TRUE(hLt.rec.segments()[2].sameLanguage && hLt.rec.segments()[2].translation.empty());
            EXPECT_EQ(hLt.rec.segments()[3].original, std::string("Now, my take of the book is optimistic."));
        }

        RealtimeSessionHarness hSlow;
        EXPECT_TRUE(hSlow.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; bool drained = false;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (!JsonValue::parse(msg, j)) continue;
                if (cc.connId == 1 && j.get("realtimeInput").get("audioStreamEnd").asBool(false) && !drained) {
                    drained = true; hSlow.waitUntil([&]() { return hSlow.stopping; }, 60);
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Slow RTT final survived.\"}}}");
                } else if (cc.connId >= 2 && j.get("realtimeInput").get("audio").isObject()) {
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Conn ok.\"}}}");
                }
            }
        }));
        hSlow.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 35, 80, 0, 1);
        hSlow.pushVoiced(1500);
        EXPECT_TRUE(hSlow.waitForSetups(2));
        hSlow.pushSilence(500);
        EXPECT_TRUE(hSlow.waitForPromotes(1) && hSlow.waitForFinals(1));
        EXPECT_EQ(hSlow.finals[0], std::string("Slow RTT final survived."));

        hSlow.session.updatePromptHint("Day of the Dead, Tren Maya, panteon, ofrenda, difunto, velar");
        hSlow.pushSilence(500);
        EXPECT_TRUE(hSlow.waitForPromotes(2));
        hSlow.session.updatePromptHint("Day of the Dead, Tren Maya, panteon, ofrenda, difunto, velar, Arturo");
        hSlow.pushSilence(500); hSlow.pushVoiced(200);
        EXPECT_TRUE(hSlow.waitForFinals(2));
        hSlow.shutdown();
        EXPECT_EQ(hSlow.srv.connCount(), 3);
    }
}

void testGeminiLiveTurnFinalityAndFailoverInvariants() {
    // 1) Gemini ACTIVITY_END & Turn-Finality state-machine table (AE->FINAL, [Music]/"" retracts, repaired leading word
    //    AGENTS.md #4, AE->AS continuation, AE->Turn1->disjoint Turn2, CoT interim->Korean FINAL, GoAway monotonic turnId)
    {
        RealtimeSessionHarness h;
        EXPECT_TRUE(h.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; bool sentBatch = false;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                if (msg.find("\"audio\"") == std::string::npos || sentBatch) continue;
                sentBatch = true;
                if (cc.connId != 1) {
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Fresh turn after GoAway.\",\"languageCode\":\"en\"}}}");
                    continue;
                }
                sendTextBatch(cc, {
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\"}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Normal turn\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Normal turn now\"}}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\"}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Normal turn completed.\",\"languageCode\":\"en\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Speculative music\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Speculative music playing\"}}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"[Music]\",\"finished\":true}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Speculative sigh\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Speculative sigh now\"}}}",
                    "{\"serverContent\":{\"turnComplete\":true}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Real speech draft\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Real speech draft continuing\"}}}",
                    "{\"serverContent\":{\"turnComplete\":true}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Real speech finalized cleanly.\",\"languageCode\":\"en\"}}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\"}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Flora. I wanted to become an explorer and I\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Flora. I wanted to become an explorer and I started\"}}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\"}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"explorer first? I wanted to become an explorer and I started sailing.\",\"languageCode\":\"en\"},\"turnComplete\":true}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\"}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"\xE5\xB9\xB6\xE6\xB2\xA1\xE6\x9C\x89\xEF\xBC\x8C\xE9\x83\xBD\xE6\x98\xAF\xE4\xBC\xA4\xE5\xBF\x83\xE6\xB3\xAA\"}}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\"}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\"}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"\xE5\xB9\xB6\xE6\xB2\xA1\xE6\x9C\x89\xEF\xBC\x8C\xE9\x83\xBD\xE6\x98\xAF\xE4\xBC\xA4\xE5\xBF\x83\xE6\xB3\xAA\xEF\xBC\x8C\xE5\x90\x8E\xE6\x9D\xA5\xE5\xB0\xB1\xE5\xA5\xBD\xE4\xBA\x86\xE3\x80\x82\"}}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"\xE5\xB9\xB6\xE6\xB2\xA1\xE6\x9C\x89\xEF\xBC\x8C\xE9\x83\xBD\xE6\x98\xAF\xE4\xBC\xA4\xE5\xBF\x83\xE6\xB3\xAA\xEF\xBC\x8C\xE5\x90\x8E\xE6\x9D\xA5\xE5\xB0\xB1\xE5\xA5\xBD\xE4\xBA\x86\xE3\x80\x82\",\"languageCode\":\"zh\"}}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\"}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\"}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Hello from turn one\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Hello from turn one now\"}}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\"}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Hello from turn one.\",\"languageCode\":\"en\"}}}",
                    "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\"}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Brand new second utterance\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Brand new second utterance here\"}}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Brand new second utterance.\",\"languageCode\":\"en\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"*   **Step 1: Find the number of digits in $N$.**\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"*   **Step 1: Calculate the number of digits in $N$.**\"}}}",
                    "{\"serverContent\":{\"inputTranscription\":{\"text\":\"\xEC\x95\x84 \xEC\x9A\xB0\xEB\xA6\xAC \xEB\x98\x90 \xEB\xB6\x80\xEC\xA0\x95\xEC\xA0\x81\xEC\x9D\xB8 \xEC\x98\xA4\xEC\x84\xB8\xEC\xA7\x84 \xEC\x99\x94\xEB\x84\xA4.\",\"languageCode\":\"ko\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Open turn before GoAway\"}}}",
                    "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Open turn before GoAway arrives\"}}}",
                    "{\"goAway\":{\"timeLeft\":\"2s\"}}"
                });
            }
        }));
        h.startGemini();
        h.pushVoiced(250);
        EXPECT_TRUE(h.waitUntil([&]() { return !h.turns.empty() && h.turns.back().fullText == "Open turn before GoAway"; }));
        h.pushSilence(500);
        EXPECT_TRUE(h.waitForPromotes(1));
        h.pushVoiced(250);
        EXPECT_TRUE(h.waitForFinals(8));
        h.shutdown();

        EXPECT_TRUE(h.boundaries >= 1);
        bool sawPaused = false; int retracts = 0; uint64_t prevTurnId = 0;
        for (const auto& u : h.turns) {
            EXPECT_TRUE(u.turnId >= prevTurnId);
            prevTurnId = u.turnId;
            EXPECT_TRUE(u.fullText.find("Step 1:") == std::string::npos); // CoT hallucination burst never emitted!
            if (!u.isFinal && u.speakerPaused) sawPaused = true;
            if (u.retractOpenTurn) ++retracts;
        }
        if (h.turns.size() >= 2u) EXPECT_TRUE(h.turns.back().turnId > h.turns[h.turns.size() - 2u].turnId);
        EXPECT_TRUE(sawPaused);
        EXPECT_EQ(retracts, 2);
        EXPECT_EQ(h.rec.segments().size(), static_cast<size_t>(9));
        if (h.rec.segments().size() == 9u) {
            EXPECT_EQ(h.rec.segments()[0].original, std::string("Normal turn completed."));
            EXPECT_EQ(h.rec.segments()[1].original, std::string("Real speech finalized cleanly."));
            EXPECT_EQ(h.rec.segments()[2].original, std::string("explorer first? I wanted to become an explorer and I started sailing."));
            EXPECT_EQ(h.rec.segments()[4].original, std::string("Hello from turn one."));
            EXPECT_EQ(h.rec.segments()[5].original, std::string("Brand new second utterance."));
            EXPECT_TRUE(h.rec.segments()[6].original.find("Step 1:") == std::string::npos);
            EXPECT_EQ(h.rec.segments()[7].original, std::string("Open turn before GoAway"));
            EXPECT_EQ(h.rec.segments()[8].original, std::string("Fresh turn after GoAway."));
        }
    }

    // 2) AdaptiveSpeechLeveler16k quiet -45 dBFS Auto-VAD staying Conn 1 + single TX_POKE suppressed on ACTIVITY_START
    {
        RealtimeSessionHarness hQuiet;
        std::atomic<int> maxWirePeak{ 0 }; std::atomic<bool> sawManualCtrl{ false };
        EXPECT_TRUE(hQuiet.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; int audioN = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j; std::vector<int16_t> samples; int pk = 0;
                if (!JsonValue::parse(msg, j)) continue;
                const auto& ri = j.get("realtimeInput");
                if (ri.has("activityStart") || ri.has("activityEnd")) sawManualCtrl.store(true);
                if (decodeGeminiWireAudioChunk(j, samples, pk)) {
                    int prev = maxWirePeak.load(std::memory_order_relaxed);
                    while (pk > prev && !maxWirePeak.compare_exchange_weak(prev, pk)) {}
                    if (++audioN == 2) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Quiet speech ok.\"}},\"voiceActivity\":{\"type\":\"ACTIVITY_END\"}}");
                    else if (audioN == 16) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Resumed after BGM.\"}}}");
                }
            }
        }));
        hQuiet.startGemini();
        hQuiet.pushVoiced(1900, 230.0f / 32767.0f);
        EXPECT_TRUE(hQuiet.waitForFinals(2));
        hQuiet.shutdown();
        EXPECT_EQ(hQuiet.srv.connCount(), 1);
        EXPECT_FALSE(sawManualCtrl.load());
        EXPECT_EQ(hQuiet.txPokes.size(), static_cast<size_t>(0));
        EXPECT_TRUE(maxWirePeak.load() >= 1500 && maxWirePeak.load() <= 4600);

        RealtimeSessionHarness hPoke;
        EXPECT_TRUE(hPoke.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; bool poked = false;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (JsonValue::parse(msg, j) && j.get("realtimeInput").get("audioStreamEnd").asBool(false) && !poked) {
                    poked = true;
                    sendTextBatch(cc, {
                        "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\",\"audioOffset\":\"0.600s\"}}",
                        "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Intact after start.\"}}}",
                        "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\",\"audioOffset\":\"0.900s\"}}"
                    });
                }
            }
        }));
        hPoke.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 0, 0, 600);
        hPoke.pushVoiced(500);
        EXPECT_TRUE(hPoke.waitForFinals(1));
        hPoke.shutdown();
        EXPECT_EQ(hPoke.txPokes.size(), static_cast<size_t>(1));
    }

    // 3) Deaf Auto-VAD <-> [manual-vad] failover, 0 premature pureBgm activityEnd, & BOTH 2x "" AND ACTIVITY_END-only reverts
    for (int mode = 0; mode < 2; ++mode) {
        RealtimeSessionHarness h;
        std::atomic<int> prematureEnds{ 0 }, manEnds{ 0 };
        std::atomic<bool> allowFlushEnd{ false };
        std::vector<bool> manualConns;
        EXPECT_TRUE(h.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            std::string setupMsg;
            if (!acceptGeminiSetup(cc, &setupMsg)) return;
            const bool isMan = (setupMsg.find("\"disabled\":true") != std::string::npos);
            { std::lock_guard<std::mutex> lk(h.mu); manualConns.push_back(isMan); h.cv.notify_all(); }
            uint8_t op = 0; std::string msg; bool sentAuto = false;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (!JsonValue::parse(msg, j)) continue;
                const auto& ri = j.get("realtimeInput");
                if (ri.get("audio").isObject()) {
                    h.srv.recordClientAudio(cc.connId);
                    if (!isMan && cc.connId >= 3 && !sentAuto) {
                        sentAuto = true;
                        cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Back on Auto-VAD.\"},\"turnComplete\":true}}");
                    }
                } else if (isMan && ri.has("activityEnd")) {
                    if (!allowFlushEnd.load(std::memory_order_acquire)) ++prematureEnds;
                    else if (mode == 0 && ++manEnds == 1) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Rescued BGM narration.\"},\"turnComplete\":true}}");
                    else if (mode == 0) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"\"},\"turnComplete\":true}}");
                    else cc.sendText("{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\"}}");
                }
            }
        }));
        h.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 0, 0, 600);
        if (mode == 0) {
            for (int b = 0; b < 3; ++b) { h.pushVoiced(250); h.pushSilence(650); }
            EXPECT_TRUE(h.srv.waitForClientAudio(1, 20));
            EXPECT_EQ(h.srv.connCount(), 1);
        }
        h.pushVoiced(mode == 0 ? 6800 : 800);
        EXPECT_TRUE(h.waitForPromotes(1) && h.srv.waitForClientAudio(2, 1));

        const int baseChunks = h.srv.clientAudioChunks(2);
        h.pushVoiced(500);
        EXPECT_TRUE(h.srv.waitForClientAudio(2, baseChunks + 5));
        EXPECT_EQ(prematureEnds.load(), 0);

        allowFlushEnd.store(true, std::memory_order_release);
        h.session.flushActiveSpeech();
        if (mode == 0) {
            EXPECT_TRUE(h.waitForFinals(1));
            for (int e = 0; e < 2; ++e) {
                const int prev = h.srv.clientAudioChunks(2);
                h.pushVoiced(250);
                EXPECT_TRUE(h.srv.waitForClientAudio(2, prev + 1));
                h.session.flushActiveSpeech();
            }
        }
        EXPECT_TRUE(h.waitForPromotes(2));
        h.pushVoiced(250);
        EXPECT_TRUE(h.waitForFinals(mode == 0 ? 2u : 1u));
        h.shutdown();
        EXPECT_EQ(manualConns.size(), static_cast<size_t>(3));
        if (manualConns.size() == 3u) EXPECT_TRUE(!manualConns[0] && manualConns[1] && !manualConns[2]);
        EXPECT_EQ(h.finals.back(), std::string("Back on Auto-VAD."));
    }
}

void testGeminiLiveRolloverAndTokenInvariants() {
    // 1) Tier 0 -> Tier 1 customVocabulary fallback + concurrent standby + Chinese context-refresh + per-turn += tokens
    {
        RealtimeSessionHarness hTier;
        std::atomic<int> liveConns{ 0 }, minSetups{ 0 };
        std::atomic<bool> sawConcurrent{ false }, drainedAudioEnd{ false };
        EXPECT_TRUE(hTier.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            uint8_t op = 0; std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            JsonValue setup;
            if (!JsonValue::parse(msg, setup) || !setup.get("setup").isObject()) return;
            const auto& st = setup.get("setup");
            if (st.get("inputAudioTranscription").has("customVocabulary")) { cc.sendClose(1007, "unsupported customVocabulary"); return; }
            if (!st.has("realtimeInputConfig")) ++minSetups;
            if (++liveConns >= 2) sawConcurrent.store(true);
            struct Dec { std::atomic<int>* c; ~Dec() { --(*c); } } dec{ &liveConns }; (void)dec;
            cc.sendText("{\"setupComplete\":{}}");
            int audioN = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (!JsonValue::parse(msg, j)) continue;
                if (j.get("realtimeInput").get("audio").isObject() && ++audioN == 1) {
                    if (cc.connId == 2) cc.sendText("{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Before rollover\"}}}");
                    else if (cc.connId >= 3) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"After fresh rollover.\"}}}");
                } else if (cc.connId == 2 && j.get("realtimeInput").get("audioStreamEnd").asBool(false)) {
                    drainedAudioEnd.store(true);
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Before rollover.\"}}}");
                }
            }
        }));
        hTier.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 8, 18, 0, 0, "Wolfram, Ruliad");
        hTier.pushVoiced(400);
        EXPECT_TRUE(hTier.waitForSetups(3));
        hTier.pushSilence(400);
        EXPECT_TRUE(hTier.waitForPromotes(1));
        hTier.pushVoiced(400);
        EXPECT_TRUE(hTier.waitForFinals(2));
        hTier.shutdown();
        EXPECT_TRUE(sawConcurrent.load() && drainedAudioEnd.load() && minSetups.load() >= 2);
        EXPECT_EQ(hTier.finals[0], std::string("Before rollover."));
        EXPECT_EQ(hTier.finals[1], std::string("After fresh rollover."));

        // Client audioStreamEnd followed by a mid-sentence repaired cumulative interim replaces in-place without doubling
        RealtimeSessionHarness hFlush;
        EXPECT_TRUE(hFlush.srv.start([](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg;
            int audioN = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (!JsonValue::parse(msg, j)) continue;
                if (j.get("realtimeInput").get("audio").isObject() && ++audioN == 1) {
                    cc.sendText("{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Audi made improvements to the cache size of 512K\"}}}");
                    cc.sendText("{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Audi made improvements to the cache size of 512K here\"}}}");
                } else if (j.get("realtimeInput").get("audioStreamEnd").asBool(false)) {
                    cc.sendText("{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Audi made improvements to the L2 cache size of 512K today\"}}}");
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Audi made improvements to the L2 cache size of 512K today.\"},\"generationComplete\":true}}");
                }
            }
        }));
        hFlush.startGemini();
        hFlush.pushVoiced(250);
        EXPECT_TRUE(hFlush.waitUntil([&]() { return hFlush.interims.size() >= 1u; }));
        hFlush.session.flushActiveSpeech();
        EXPECT_TRUE(hFlush.waitForFinals(1));
        hFlush.shutdown();
        for (const auto& u : hFlush.turns) {
            if (!u.isFinal) {
                EXPECT_TRUE(u.fullText.find("512K Audi") == std::string::npos);
            }
        }
        EXPECT_EQ(hFlush.finals[0], std::string("Audi made improvements to the L2 cache size of 512K today."));

        RealtimeSessionHarness hCtx;
        size_t conn2Vocab = 0, conn2Langs = 0;
        EXPECT_TRUE(hCtx.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            std::string setupMsg;
            if (!acceptGeminiSetup(cc, &setupMsg)) return;
            JsonValue setup;
            if (cc.connId == 2 && JsonValue::parse(setupMsg, setup)) {
                const auto& iat = setup.get("setup").get("inputAudioTranscription");
                std::lock_guard<std::mutex> lk(hCtx.mu);
                if (iat.get("languageCodes").isArray()) conn2Langs = iat.get("languageCodes").asArray().size();
                if (iat.get("customVocabulary").isArray()) conn2Vocab = iat.get("customVocabulary").asArray().size();
            }
            uint8_t op = 0; std::string msg;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (!JsonValue::parse(msg, j)) continue;
                if (j.get("realtimeInput").get("audio").isObject()) {
                    hCtx.srv.recordClientAudio(cc.connId);
                    if (cc.connId == 2) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Post context swap.\"}}}");
                } else if (cc.connId == 1 && j.get("realtimeInput").get("audioStreamEnd").asBool(false)) {
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Drained before context swap.\"}}}");
                }
            }
        }));
        hCtx.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 0, 0, 0, 1);
        hCtx.pushVoiced(300); hCtx.pushSilence(500);
        EXPECT_TRUE(hCtx.srv.waitForClientAudio(1, 5));
        hCtx.session.updateSessionContext(
            "HoverDict, DeepSeek, \xE6\x99\xBA\xE8\xB0\xB1, \xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B, \xE9\x80\x9A\xE4\xB9\x89\xE5\x8D\x83\xE9\x97\xAE, "
            "\xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB, \xE4\xB8\x8A\xE4\xB8\x8B\xE6\x96\x87\xE7\xAA\x97\xE5\x8F\xA3, "
            "\xE9\x9F\xB3\xE7\xB4\xA0\xE5\xAF\xB9\xE9\xBD\x90, \xE5\x90\x8C\xE9\x9F\xB3\xE8\xAF\x8D\xE7\xBA\xA0\xE9\x94\x99, \xE5\x90\x91\xE9\x87\x8F\xE6\x95\xB0\xE6\x8D\xAE\xE5\xBA\x93",
            { "cmn-Hans-CN", "en-US" });
        EXPECT_TRUE(hCtx.waitForPromotes(1) && hCtx.waitForFinals(1));
        hCtx.pushVoiced(250);
        EXPECT_TRUE(hCtx.waitForFinals(2));
        hCtx.shutdown();
        EXPECT_EQ(conn2Langs, static_cast<size_t>(2));
        EXPECT_EQ(conn2Vocab, static_cast<size_t>(10));

        RealtimeSessionHarness hCum;
        EXPECT_TRUE(hCum.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; int audioN = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                if (msg.find("\"audio\"") == std::string::npos || ++audioN != 2) continue;
                if (cc.connId != 1) { cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Rolled over cleanly.\"}}}"); continue; }
                for (int t = 1; t <= 3; ++t) {
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Turn " + std::to_string(t) +
                                ".\"}},\"usageMetadata\":{\"promptTokenCount\":70,\"responseTokenCount\":20,\"totalTokenCount\":90}}");
                }
            }
        }));
        hCum.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 200, 300);
        hCum.pushVoiced(400);
        EXPECT_TRUE(hCum.waitForFinals(3) && hCum.waitForSetups(2));
        hCum.pushSilence(400);
        EXPECT_TRUE(hCum.waitForPromotes(1));
        hCum.pushVoiced(400);
        EXPECT_TRUE(hCum.waitForFinals(4));
        hCum.shutdown();
        EXPECT_EQ(hCum.finals[3], std::string("Rolled over cleanly."));
    }

    // 2) (h1) Unfinalized ACTIVITY_END pause over 50 Hz BGM & (h2) Additive in-turn computeSessionTokens()
    for (int mode = 0; mode < 2; ++mode) {
        RealtimeSessionHarness h;
        std::atomic<int> streamEnds{ 0 }, badReplays{ 0 };
        EXPECT_TRUE(h.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; int audioN = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (!JsonValue::parse(msg, j)) continue;
                if (cc.connId == 1 && j.get("realtimeInput").get("audioStreamEnd").asBool(false)) {
                    ++streamEnds;
                    cc.sendText(mode == 0 ? "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Turn two over BGM.\"}}}"
                                          : "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Continuous second turn finalized cleanly.\"}}}");
                    continue;
                }
                std::vector<int16_t> pcm; int pk = 0;
                if (!decodeGeminiWireAudioChunk(j, pcm, pk)) continue;
                if (cc.connId == 1 && ++audioN == 3) {
                    cc.sendText(mode == 0
                        ? "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Turn one.\"}},\"usageMetadata\":{\"promptTokenCount\":200,\"responseTokenCount\":20,\"totalTokenCount\":220}}"
                        : "{\"serverContent\":{\"inputTranscription\":{\"text\":\"First turn.\"}},\"usageMetadata\":{\"promptTokenCount\":265,\"responseTokenCount\":20,\"totalTokenCount\":285}}");
                    if (mode == 1) cc.sendText("{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\",\"audioOffset\":\"0.300s\"}}");
                    cc.sendText("{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\",\"audioOffset\":\"0.300s\"}}");
                    cc.sendText(mode == 0
                        ? "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Turn two over BGM\"}}}"
                        : "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Continuous second turn without any pause crossing additive hard ceiling cleanly now\"}}}");
                } else if (mode == 0 && cc.connId == 1 && audioN == 6) {
                    cc.sendText("{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\",\"audioOffset\":\"0.600s\"}}");
                } else if (cc.connId == 2 && pk > 500) {
                    if (pk < 6000) ++badReplays;
                    else cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Turn three on fresh socket.\"}}}");
                }
            }
        }));
        h.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 200, 300);
        if (mode == 0) { h.pushVoiced(300, 0.12f); EXPECT_TRUE(h.waitForSetups(2)); h.pushBgm(300, 1800); }
        else h.pushVoiced(500, 0.12f);
        EXPECT_TRUE(h.waitForPromotes(1));
        h.pushVoiced(200, 0.75f);
        EXPECT_TRUE(h.waitForFinals(3));
        h.shutdown();
        EXPECT_EQ(streamEnds.load(), 1);
        EXPECT_EQ(badReplays.load(), 0);
        if (h.finals.size() >= 2u) EXPECT_EQ(h.finals[1], std::string(mode == 0 ? "Turn two over BGM." : "Continuous second turn finalized cleanly."));
    }

    // 3) Voiced-chunk partition across audioOffset (0-byte zero primer, 0.500s partition, 0.600s onset rescue, >1.5s stale 0-replay)
    for (int sub = 0; sub < 2; ++sub) {
        RealtimeSessionHarness hOff;
        std::atomic<size_t> zeroPrimerSamples{ 0 };
        std::atomic<int> t1Overlap{ 0 }, t2Chunks{ 0 };
        EXPECT_TRUE(hOff.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; int audioN = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j; std::vector<int16_t> pcm; int pk = 0;
                if (!JsonValue::parse(msg, j) || !decodeGeminiWireAudioChunk(j, pcm, pk)) continue;
                if (cc.connId == 1 && ++audioN == 9) {
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Turn one.\"}},\"usageMetadata\":{\"promptTokenCount\":220,\"responseTokenCount\":20,\"totalTokenCount\":240}}");
                    cc.sendText(std::string("{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\",\"audioOffset\":\"") + (sub == 0 ? "0.500s" : "0.600s") + "\"}}");
                } else if (cc.connId == 2) {
                    if (pk == 0 && t2Chunks.load() == 0) zeroPrimerSamples.fetch_add(pcm.size());
                    else if (pk > 1000 && pk < 6000) ++t1Overlap;
                    else if (pk >= 9000 && ++t2Chunks == 4) cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Replayed opening ok.\"}}}");
                }
            }
        }));
        hOff.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 200, 300);
        hOff.pushVoiced(sub == 0 ? 500 : 300, 0.12f);
        if (sub == 1) hOff.pushBgm(200, 700);
        hOff.pushVoiced(400, 0.75f);
        EXPECT_TRUE(hOff.waitForFinals(2));
        hOff.shutdown();
        EXPECT_EQ(zeroPrimerSamples.load(), static_cast<size_t>(0)); // No wasted digital zero primer
        EXPECT_EQ(t1Overlap.load(), 0);
        EXPECT_EQ(t2Chunks.load(), 4);
    }

    // 3b) Finalizer-dead Gemini socket recovery: repeated spoken ACTIVITY_END without inputTranscription
    {
        RealtimeSessionHarness hZombie;
        EXPECT_TRUE(hZombie.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; int audioN = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                if (msg.find("\"audio\"") == std::string::npos) continue;
                hZombie.srv.recordClientAudio(cc.connId);
                if (cc.connId == 1 && ++audioN == 1) {
                    sendTextBatch(cc, {
                        "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\",\"audioOffset\":\"0.100s\"}}",
                        "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"First zombie turn\"}}}",
                        "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"First zombie turn spoken\"}}}",
                        "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\",\"audioOffset\":\"0.200s\"}}",
                        "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_START\",\"audioOffset\":\"0.250s\"}}",
                        "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Completely unrelated second\"}}}",
                        "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Completely unrelated second turn\"}}}",
                        "{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\",\"audioOffset\":\"0.350s\"}}"
                    });
                } else if (cc.connId == 2 && ++audioN == 1) {
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Healthy fresh socket final.\"}}}");
                }
            }
        }));
        hZombie.startGemini();
        hZombie.pushVoiced(400);
        EXPECT_TRUE(hZombie.waitForPromotes(1));
        hZombie.pushVoiced(300);
        EXPECT_TRUE(hZombie.waitForFinals(3));
        hZombie.shutdown();
        if (hZombie.finals.size() >= 3u) {
            EXPECT_EQ(hZombie.finals[0], std::string("First zombie turn"));
            EXPECT_EQ(hZombie.finals[1], std::string("Completely unrelated second"));
            EXPECT_EQ(hZombie.finals[2], std::string("Healthy fresh socket final."));
        }
    }

    {
        RealtimeSessionHarness hStale;
        EXPECT_TRUE(hStale.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (!acceptGeminiSetup(cc)) return;
            uint8_t op = 0; std::string msg; int audioN = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j; std::vector<int16_t> pcm; int pk = 0;
                if (!JsonValue::parse(msg, j) || !decodeGeminiWireAudioChunk(j, pcm, pk)) continue;
                if (cc.connId == 1 && ++audioN == 3) {
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Old.\"}},\"usageMetadata\":{\"promptTokenCount\":50,\"responseTokenCount\":10,\"totalTokenCount\":60}}");
                    cc.sendText("{\"serverContent\":{},\"voiceActivity\":{\"type\":\"ACTIVITY_END\",\"audioOffset\":\"0.200s\"}}");
                } else if (cc.connId == 1 && audioN == 22) {
                    cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Second.\"}},\"usageMetadata\":{\"promptTokenCount\":220,\"responseTokenCount\":20,\"totalTokenCount\":240}}");
                } else if (cc.connId == 2) hStale.srv.recordClientAudio(2, pk);
            }
        }));
        hStale.startGemini(RealtimeStreamKind::GeminiLiveTranscribe, 200, 300);
        hStale.pushVoiced(2200, 0.25f);
        EXPECT_TRUE(hStale.waitForPromotes(1));
        hStale.shutdown();
        EXPECT_EQ(hStale.srv.clientAudioChunks(2), 0);
    }
}

void testOpenAiRealtimeSessionInvariants() {
    // 1) Handshake omits OpenAI-Beta + in-band updatePromptHint session.update (0 reconnects) + oaiManual commit rules
    {
        RealtimeSessionHarness h;
        std::atomic<bool> sawBetaHeader{ false };
        std::vector<std::string> seenPrompts;
        int commits = 0;
        EXPECT_TRUE(h.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (toLowerAscii(cc.rawHeaders).find("openai-beta:") != std::string::npos) sawBetaHeader.store(true);
            uint8_t op = 0; std::string msg;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                JsonValue j;
                if (!JsonValue::parse(msg, j)) continue;
                const std::string t = j.get("type").asString();
                if (t == "session.update") {
                    { std::lock_guard<std::mutex> lk(h.mu); seenPrompts.push_back(j.get("session").get("audio").get("input").get("transcription").get("prompt").asString()); h.cv.notify_all(); }
                    cc.sendText("{\"type\":\"session.updated\"}");
                } else if (t == "input_audio_buffer.append") {
                    h.srv.recordClientAudio(cc.connId);
                } else if (t == "input_audio_buffer.commit") {
                    int n = 0;
                    { std::lock_guard<std::mutex> lk(h.mu); n = ++commits; h.cv.notify_all(); }
                    cc.sendText("{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"c" +
                                std::to_string(n) + "\",\"transcript\":\"Commit " + std::to_string(n) + ".\"}");
                }
            }
        }));
        h.startOpenAi("Overwatch, MAX");
        h.pushVoiced(200); h.pushSilence(2600);
        EXPECT_TRUE(h.waitForFinals(1) && h.session.isConnected());

        h.session.updatePromptHint("Overwatch, Roadhog, Ban, Coach");
        EXPECT_TRUE(h.waitUntil([&]() { return seenPrompts.size() >= 2u; }));
        {
            std::lock_guard<std::mutex> lk(h.mu);
            EXPECT_EQ(commits, 1);
            EXPECT_EQ(seenPrompts[0], std::string("Overwatch, MAX"));
            EXPECT_EQ(seenPrompts[1], std::string("Overwatch, Roadhog, Ban, Coach"));
        }

        h.pushVoiced(5800); h.pushSilence(100); h.pushVoiced(5400);
        h.session.updatePromptHint("after-11s-active-speech");
        EXPECT_TRUE(h.waitUntil([&]() { return seenPrompts.size() >= 3u; }));
        { std::lock_guard<std::mutex> lk(h.mu); EXPECT_EQ(commits, 1); }

        h.pushSilence(300);
        EXPECT_TRUE(h.waitForFinals(2));
        h.shutdown();
        EXPECT_FALSE(sawBetaHeader.load());
        EXPECT_EQ(h.srv.connCount(), 1);
        EXPECT_EQ(commits, 2);
    }

    // 2) Multi-item stream: interleaved item_1/item_2 deltas + out-of-order .completed FIFO + .failed item recovery
    {
        RealtimeSessionHarness h;
        EXPECT_TRUE(h.srv.start([](const LoopbackMockWsServer::ClientConn& cc) {
            uint8_t op = 0; std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            cc.sendText("{\"type\":\"session.updated\"}");
            bool sent = false;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                if (sent || msg.find("input_audio_buffer.append") == std::string::npos) continue;
                sent = true;
                sendTextBatch(cc, {
                    "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"item_1\",\"delta\":\"First speaker \"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"item_2\",\"delta\":\"Second speaker \"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"item_1\",\"delta\":\"finishes cleanly\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"item_2\",\"delta\":\"starts overlapping\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"item_1\",\"transcript\":\"First speaker finishes cleanly.\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"item_2\",\"delta\":\" smoothly\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"item_2\",\"transcript\":\"Second speaker starts overlapping smoothly.\"}",
                    "{\"type\":\"input_audio_buffer.committed\",\"item_id\":\"item_3\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"item_3\",\"delta\":\"Third longer \"}",
                    "{\"type\":\"input_audio_buffer.committed\",\"item_id\":\"item_4\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"item_4\",\"transcript\":\"Fourth short.\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"item_3\",\"delta\":\"item.\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"item_3\",\"transcript\":\"Third longer item.\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"item_bad\",\"delta\":\"Bad\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.failed\",\"item_id\":\"item_bad\",\"error\":{\"code\":\"audio_too_short\",\"message\":\"short\"}}",
                    "{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"item_5\",\"transcript\":\"Clean recovery.\"}"
                });
            }
        }));
        h.startOpenAi();
        h.pushVoiced(200);
        EXPECT_TRUE(h.waitForFinals(5));
        h.shutdown();

        uint64_t lastFinalTid = 0;
        std::vector<std::string> finalTexts;
        for (const auto& u : h.turns) {
            if (!u.isFinal) continue;
            EXPECT_TRUE(u.turnId > lastFinalTid);
            lastFinalTid = u.turnId;
            finalTexts.push_back(u.fullText);
        }
        EXPECT_EQ(finalTexts.size(), static_cast<size_t>(5));
        if (finalTexts.size() == 5u) {
            EXPECT_EQ(finalTexts[0], std::string("First speaker finishes cleanly."));
            EXPECT_EQ(finalTexts[1], std::string("Second speaker starts overlapping smoothly."));
            EXPECT_EQ(finalTexts[2], std::string("Third longer item."));
            EXPECT_EQ(finalTexts[3], std::string("Fourth short."));
            EXPECT_EQ(finalTexts[4], std::string("Clean recovery."));
        }
    }

    // 3) Bailian qwen-audio-3.1-asr-flash-streaming: /api-ws/v1/inference duplex run-task, raw binary 16kHz PCM (3200B),
    //    words[].fixed stablePrefix, atomicTurnRow interim stability, empty retraction, stash handoff, & live continue-task on conn 1
    {
        RealtimeSessionHarness h;
        std::atomic<size_t> firstBinaryBytes{ 0 };
        std::atomic<int> binaryFrames{ 0 }, connSeq{ 0 };
        std::atomic<bool> sawFinishTask{ false }, sawContinueTask{ false };
        std::string runTaskModel, runTaskId, contTaskCtx;
        int runTaskHoverWeight = 0;
        EXPECT_TRUE(h.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            const int cid = ++connSeq;
            uint8_t op = 0; std::string msg; int audioChunks = 0;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                if (op == 0x1) {
                    JsonValue j;
                    if (!JsonValue::parse(msg, j)) continue;
                    const std::string action = j.get("header").get("action").asString();
                    if (action == "run-task") {
                        { std::lock_guard<std::mutex> lk(h.mu);
                          if (cid == 1) { runTaskId = j.get("header").get("task_id").asString(); runTaskModel = j.get("payload").get("model").asString(); runTaskHoverWeight = j.get("payload").get("parameters").get("vocabulary").get("HoverDict").asInt(); }
                          h.cv.notify_all(); }
                        cc.sendText("{\"header\":{\"task_id\":\"" + j.get("header").get("task_id").asString() + "\",\"event\":\"task-started\"},\"payload\":{}}");
                    } else if (action == "continue-task") {
                        { std::lock_guard<std::mutex> lk(h.mu);
                          contTaskCtx = j.get("payload").get("input").get("context").asArray()[0].get("content").asArray()[0].get("text").asString();
                          sawContinueTask.store(true); h.cv.notify_all(); }
                        cc.sendText("{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":4,\"text\":\"태종아 연막 깔아.\",\"sentence_end\":true}}}}");
                    } else if (action == "finish-task") {
                        sawFinishTask.store(true);
                        cc.sendText("{\"header\":{\"task_id\":\"" + j.get("header").get("task_id").asString() + "\",\"event\":\"task-finished\"},\"payload\":{\"output\":{},\"usage\":{\"total_tokens\":115}}}");
                    }
                } else if (op == 0x2) {
                    if (firstBinaryBytes.load() == 0) firstBinaryBytes.store(msg.size());
                    { std::lock_guard<std::mutex> lk(h.mu); binaryFrames.fetch_add(1); h.cv.notify_all(); }
                    ++audioChunks;
                    if (cid == 1 && audioChunks == 2) {
                        sendTextBatch(cc, {
                            "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":1,\"text\":\"\xE5\x95\x8A\",\"sentence_end\":false,\"words\":[{\"text\":\"\xE5\x95\x8A\",\"punctuation\":\"\",\"fixed\":false}]}}}}",
                            "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":1,\"text\":\"hmm\",\"sentence_end\":false,\"words\":[{\"text\":\"hmm\",\"punctuation\":\"\",\"fixed\":false}]}}}}",
                            "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":1,\"text\":\"\",\"sentence_end\":true}},\"usage\":{\"total_tokens\":32}}}"
                        });
                    } else if (cid == 1 && audioChunks == 4) {
                        sendTextBatch(cc, {
                            "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":2,\"text\":\"\xE5\x95\x8A\",\"sentence_end\":false,\"words\":[{\"text\":\"\xE5\x95\x8A\",\"punctuation\":\"\",\"fixed\":false}]}}}}",
                            "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":2,\"text\":\"Hello. Welcome\",\"sentence_end\":false,\"words\":[{\"text\":\"Hello\",\"punctuation\":\".\",\"fixed\":true},{\"text\":\"Welcome\",\"punctuation\":\"\",\"fixed\":false}]}}}}",
                            "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":2,\"text\":\"Hello, welcome\",\"sentence_end\":false,\"words\":[{\"text\":\"Hello\",\"punctuation\":\",\",\"fixed\":true},{\"text\":\" welcome\",\"punctuation\":\"\",\"fixed\":false}]}}}}",
                            "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":2,\"text\":\"Hello world, HoverDict.\",\"sentence_end\":true,\"stash\":{\"sentence_id\":3,\"text\":\"Next \"}}},\"usage\":{\"total_tokens\":74}}}",
                            "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"sentence_id\":3,\"text\":\"Next sentence cleanly.\",\"sentence_end\":true}},\"usage\":{\"total_tokens\":115}}}"
                        });
                    }
                }
            }
        }));
        RealtimeSessionConfig cfg;
        cfg.kind = RealtimeStreamKind::BailianRealtimeTranscribe;
        cfg.endpoint = h.srv.httpBaseUrl() + "/compatible-mode/v1/chat/completions";
        cfg.apiKey = "sk-ws-mock"; cfg.initialPromptHint = "Topic: Demo. Terms: HoverDict, Qwen4";
        cfg.initialLanguageCodes = { "en", "zh-Hans" }; cfg.vocabRefreshMinAgeMs = 40;
        h.session.start(cfg, h.makeCallbacks());
        h.pushVoiced(400); EXPECT_TRUE(h.waitForFinals(2));
        const int preVoicedFrames = binaryFrames.load(); h.pushVoiced(200);
        EXPECT_TRUE(h.waitUntil([&]() { return binaryFrames.load() >= preVoicedFrames + 1; }));
        const int preFlushFrames = binaryFrames.load(); h.session.flushActiveSpeech();
        EXPECT_TRUE(h.waitUntil([&]() { return binaryFrames.load() >= preFlushFrames + 4; }));
        h.session.updateSessionContext("Topic: PUBG comms. Terms: 태종, 가즈마, 연막, 기절", { "en", "zh-Hans" });
        EXPECT_TRUE(h.waitUntil([&]() { return sawContinueTask.load(); }) && h.waitForFinals(3));
        h.shutdown();
        EXPECT_TRUE(connSeq.load() == 1 && runTaskModel == "qwen-audio-3.1-asr-flash-streaming" && runTaskId.size() == 32u && runTaskHoverWeight == 4);
        EXPECT_TRUE(contTaskCtx.find("태종") != std::string::npos && firstBinaryBytes.load() == 1280u && sawFinishTask.load());
        bool sawFixedPrefix = false;
        for (const auto& u : h.turns) {
            EXPECT_TRUE(u.atomicTurnRow && u.fullText.find("\xE5\x95\x8A") == std::string::npos);
            if (u.stablePrefix == "Hello.") sawFixedPrefix = true;
        }
        EXPECT_TRUE(sawFixedPrefix && h.rec.segments().size() == 3u);
        if (h.rec.segments().size() == 3u) {
            EXPECT_EQ(h.rec.segments()[0].original, std::string("Hello world, HoverDict."));
            EXPECT_EQ(h.rec.segments()[1].original, std::string("Next sentence cleanly."));
            EXPECT_EQ(h.rec.segments()[2].original, std::string("태종아 연막 깔아."));
        }
    }

    // 4) Bailian qwen3.8-livetranslate-flash-realtime: simultaneous ASR + translation & same-language echo deduplication
    {
        RealtimeSessionHarness h; h.expectTranslation = true;
        std::atomic<bool> sawTextOnlyModality{ false };
        EXPECT_TRUE(h.srv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            uint8_t op = 0; std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            JsonValue setup;
            if (JsonValue::parse(msg, setup) && setup.get("session").get("output_modalities").asArray().size() == 1u &&
                setup.get("session").get("output_modalities").asArray()[0].asString() == "text") sawTextOnlyModality.store(true);
            cc.sendText("{\"type\":\"session.updated\"}");
            bool sent = false;
            while (cc.recvMsg(op, msg) && op != 0x8) {
                if (sent || msg.find("input_audio_buffer.append") == std::string::npos) continue;
                sent = true;
                sendTextBatch(cc, {
                    "{\"type\":\"input_audio_buffer.committed\",\"item_id\":\"it_1\"}",
                    "{\"type\":\"response.created\",\"response\":{\"id\":\"resp_1\"}}",
                    "{\"type\":\"conversation.item.input_audio_transcription.text\",\"item_id\":\"it_1\",\"language\":\"en\",\"text\":\"Real-time speech\",\"stash\":\"\xEF\xBC\x8C\xE6\x88\x91\xE3\x80\x82\"}",
                    "{\"type\":\"response.text.delta\",\"response_id\":\"resp_1\",\"delta\":\"\xE5\xAE\x9E\xE6\x97\xB6\"}",
                    "{\"type\":\"response.text.done\",\"response_id\":\"resp_1\",\"text\":\"\xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE3\x80\x82\"}",
                    "{\"type\":\"response.done\",\"response\":{\"id\":\"resp_1\",\"usage\":{\"total_tokens\":180}}}",
                    "{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"it_1\",\"language\":\"en\",\"transcript\":\"Real-time speech.\"}",
                    "{\"type\":\"response.done\",\"response\":{\"id\":\"resp_1\",\"usage\":{\"total_tokens\":180}}}",
                    "{\"type\":\"input_audio_buffer.committed\",\"item_id\":\"it_2\"}",
                    "{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"it_2\",\"language\":\"zh\",\"transcript\":\"\xE8\xBF\x99\xE4\xB8\xAA\xE7\x89\x9B\xE8\x82\x89\xE5\x90\x83\xE5\x87\xBA\xE6\x9D\xA5\xE5\xBE\x88\xE6\x9A\x96\"}",
                    "{\"type\":\"response.text.done\",\"response_id\":\"resp_2\",\"text\":\"\xE8\xBF\x99\xE4\xB8\xAA\xE7\x89\x9B\xE8\x82\x89\xE5\x90\x83\xE5\x87\xBA\xE5\xBE\x88\xE6\x9A\x96\xE5\x92\x8C\"}",
                    "{\"type\":\"response.done\",\"response\":{\"id\":\"resp_2\",\"usage\":{\"total_tokens\":260}}}"
                });
            }
        }));
        RealtimeSessionConfig cfg;
        cfg.kind = RealtimeStreamKind::BailianLiveTranslate; cfg.endpoint = h.srv.httpBaseUrl() + "/compatible-mode/v1/chat/completions";
        cfg.apiKey = "sk-ws-mock"; cfg.targetLanguageCode = "zh";
        cfg.initialGlossaryHint = "Glossary (use these exact translations when heard): HoverDict -> \xE6\x82\xAC\xE8\xAF\x8D";
        h.session.start(cfg, h.makeCallbacks());
        h.pushVoiced(300); EXPECT_TRUE(h.waitForFinals(2)); h.shutdown();
        const auto ltSegs = h.rec.segments();
        EXPECT_TRUE(sawTextOnlyModality.load() && h.externalTransActions == 0u && ltSegs.size() == 2u);
        if (ltSegs.size() == 2u) {
            EXPECT_EQ(ltSegs[0].original, std::string("Real-time speech."));
            EXPECT_EQ(ltSegs[0].translation, std::string("\xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE3\x80\x82"));
            EXPECT_TRUE(ltSegs[1].original == "\xE8\xBF\x99\xE4\xB8\xAA\xE7\x89\x9B\xE8\x82\x89\xE5\x90\x83\xE5\x87\xBA\xE6\x9D\xA5\xE5\xBE\x88\xE6\x9A\x96" && ltSegs[1].sameLanguage && ltSegs[1].translation.empty());
        }
    }
}
