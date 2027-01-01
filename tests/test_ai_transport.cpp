#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "common/cancel_signal.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::ai_detail;
using namespace hoverdict::test_mock;

namespace {

std::string makeOllamaExplainReply(const char* model = "qwen3.5:4b") {
    return std::string(R"({"model":")") + model +
           R"(","message":{"role":"assistant","content":"word: resilient\nlang: en\nphonetic: r\u026a\u02c8z\u026ali\u0259nt\nlemma: null\ndict_def: null\ncontext_meaning: \u6709\u97e7\u6027\u7684\nin_sentence: true\nsentence: She remained [[resilient]] despite the setback.\ntranslation: \u5c3d\u7ba1\u906d\u9047\u632b\u6298\uff0c\u5979\u4f9d\u7136\u4fdd\u6301[[\u575a\u97e7]]\u3002\nhighlight_in_translation: \u575a\u97e7"},"done":true,"prompt_eval_count":210,"eval_count":52})";
}

OcrHit makeSampleResilientHit() {
    OcrHit h;
    h.found = true;
    h.word = "resilient";
    h.rawToken = "resilient";
    h.hasSentenceContext = true;
    h.sentence = "She remained resilient despite the setback.";
    return h;
}

} // namespace

void testAiTransportRetryDowngradeAndCaps() {
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();

    const std::vector<uint8_t> dummyJpeg{ 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0xFF, 0xD9 };
    const OcrHit sampleHit = makeSampleResilientHit();

    TestHttpMockServer srv;

    // 1. Ollama capability matrix: qwen3.5:4b (think:false + schema + raw base64), qwen2.5vl:3b (omit think),
    //    qwen3:8b (/api/show omits vision), gpt-oss:20b (think:"low")
    {
        std::atomic<bool> sawThinkFalse{ false }, sawSchema{ false }, sawRawB64{ false };
        const bool started1 = srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.method == "POST" && req.path == "/api/show") {
                const std::string md = req.json().get("model").asString();
                if (md == "qwen3.5:4b" || md == "gpt-oss:20b") {
                    return MockHttpReply::json(200, R"({"capabilities":["completion","vision","thinking"]})");
                }
                if (md == "qwen2.5vl:3b") {
                    return MockHttpReply::json(200, R"({"capabilities":["completion","vision"]})");
                }
                return MockHttpReply::json(200, R"({"capabilities":["completion","thinking"]})");
            }
            if (req.method == "POST" && req.path == "/api/chat") {
                const JsonValue body = req.json();
                const std::string md = body.get("model").asString();
                if (md == "gpt-oss:20b") {
                    if (!body.get("think").isString() || body.get("think").asString() != "low") {
                        return MockHttpReply::json(400, R"({"error":"invalid think value for gpt-oss"})");
                    }
                    return MockHttpReply::json(200, R"({"model":"gpt-oss:20b","message":{"role":"assistant","content":"{\"ok\":true}"},"done":true})");
                }
                if (md == "qwen2.5vl:3b" && body.has("think")) {
                    return MockHttpReply::json(400, R"({"error":"qwen2.5vl:3b does not support thinking"})");
                }
                bool hasImages = false;
                for (const auto& m : body.get("messages").asArray()) {
                    if (m.get("images").isArray() && !m.get("images").asArray().empty()) {
                        hasImages = true;
                        const std::string img0 = m.get("images").asArray()[0].asString();
                        if (!img0.empty() && img0.rfind("data:", 0) != 0) sawRawB64.store(true);
                    }
                }
                if (hasImages && md == "qwen3:8b") {
                    return MockHttpReply::json(500, R"({"error":"this model is missing data required for image input"})");
                }
                if (body.has("think") && body.get("think").isBool() && !body.get("think").asBool(true)) {
                    sawThinkFalse.store(true);
                }
                if (!body.has("format")) {
                    sawSchema.store(true);
                }
                if (body.get("format").isObject() && body.get("format").get("properties").has("ok")) {
                    return MockHttpReply::json(200, R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"ok\":true}"},"done":true})");
                }
                return MockHttpReply::json(200, makeOllamaExplainReply(md.c_str()));
            }
            return MockHttpReply::text(404, "not found");
        });
        EXPECT_TRUE(started1);

        const std::string base = srv.baseUrl();
        registerConfirmedOllamaEndpoint(base);

        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/v1/chat/completions";
        cfg.ai.externalVisionEnabled = true;

        cfg.ai.externalModel = "qwen3.5:4b";
        AiExplainResult r35 = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r35.ok && sawThinkFalse.load() && sawSchema.load() && sawRawB64.load());

        srv.clearHistory();
        cfg.ai.externalModel = "qwen2.5vl:3b";
        AiExplainResult r25 = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r25.ok);
        EXPECT_EQ(srv.requestCountForPath("/api/chat"), static_cast<size_t>(1));

        srv.clearHistory();
        cfg.ai.externalModel = "qwen3:8b";
        AiExplainResult r8b = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r8b.ok);
        EXPECT_EQ(srv.requestCountForPath("/api/chat"), static_cast<size_t>(1));
        EXPECT_FALSE(endpointModelSupportsVision(cfg.ai.externalEndpoint, "qwen3:8b"));

        std::string pingMsg;
        EXPECT_TRUE(AiClient::testConnection(cfg.ai.externalEndpoint, "gpt-oss:20b", "", pingMsg));
        EXPECT_TRUE(pingMsg.find("Connected") != std::string::npos);
        EXPECT_FALSE(AiClient::testConnection("", "qwen3.5:4b", "", pingMsg));
        EXPECT_FALSE(AiClient::testConnection(base, "", "", pingMsg));
    }

    // 2. HTTP 500 vision rejection cached, /api/show HTTP 500 negative-cache cooldown, schema 400 -> "json",
    //    thinking budget exhaustion retry, and stale keep-alive tcpReset() retry
    {
        const std::string base = srv.baseUrl();
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/api/chat";
        cfg.ai.externalVisionEnabled = true;

        // 2a) Legacy no-caps HTTP 500 image rejection cached across calls
        srv.clearHistory();
        srv.setHandler([](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path == "/api/show") return MockHttpReply::json(200, R"({"details":{"family":"qwen"}})");
            if (req.path == "/api/chat") {
                const JsonValue b = req.json();
                for (const auto& m : b.get("messages").asArray()) {
                    if (m.get("images").isArray() && !m.get("images").asArray().empty()) {
                        return MockHttpReply::json(500, R"({"error":"missing data required for image input"})");
                    }
                }
                return MockHttpReply::json(200, makeOllamaExplainReply("legacy-text:7b"));
            }
            return MockHttpReply::text(404, "not found");
        });
        cfg.ai.externalModel = "legacy-text:7b";
        EXPECT_TRUE(AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg).ok);
        EXPECT_FALSE(endpointModelSupportsVision(cfg.ai.externalEndpoint, "legacy-text:7b"));
        srv.clearHistory();
        EXPECT_TRUE(AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg).ok);
        EXPECT_EQ(srv.requestCountForPath("/api/chat"), static_cast<size_t>(1));

        // 2b) /api/show HTTP 500 negative-cache cooldown (4 probes -> 1 HTTP request)
        resetEndpointCapCacheForTests();
        registerConfirmedOllamaEndpoint(base);
        srv.clearHistory();
        srv.setHandler([](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path == "/api/show") return MockHttpReply::json(500, R"({"error":"ollama busy"})");
            return MockHttpReply::text(404, "not found");
        });
        for (int i = 0; i < 4; ++i) {
            probeOllamaModelCapabilities(base, "qwen3:4b", "", nullptr);
        }
        EXPECT_EQ(srv.requestCountForPath("/api/show"), static_cast<size_t>(1));

        // 2c) Schema 400 -> "json", thinking budget exhaustion, and tcpReset() keep-alive retry
        std::atomic<bool> dropOnce{ true };
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path == "/api/show") return MockHttpReply::json(200, R"({"details":{"family":"custom"}})");
            if (req.path == "/api/chat") {
                if (dropOnce.exchange(false)) return MockHttpReply::tcpReset();
                const JsonValue b = req.json();
                const std::string md = b.get("model").asString();
                if (md == "old-ollama:3b") {
                    if (b.get("format").isObject()) {
                        return MockHttpReply::json(400, R"({"error":"invalid format parameter"})");
                    }
                    return MockHttpReply::json(200, R"({"model":"old-ollama:3b","message":{"role":"assistant","content":"{\"ok\":true}"},"done":true})");
                }
                if (md == "custom-reasoner-nohint:8b" && !b.has("think") &&
                    b.get("options").get("num_predict").asInt(128) < 1800) {
                    return MockHttpReply::json(200,
                        R"({"model":"custom-reasoner-nohint:8b","message":{"role":"assistant","content":"","thinking":"reasoning..."},"done":true,"done_reason":"length"})");
                }
                return MockHttpReply::json(200, makeOllamaExplainReply(md.c_str()));
            }
            return MockHttpReply::text(404, "not found");
        });
        std::string oldPingMsg;
        EXPECT_TRUE(AiClient::testConnection(cfg.ai.externalEndpoint, "old-ollama:3b", "", oldPingMsg));
        cfg.ai.externalVisionEnabled = false;
        cfg.ai.externalModel = "custom-reasoner-nohint:8b";
        EXPECT_TRUE(AiClient::explainAndTranslate(cfg, sampleHit, {}).ok);
    }

    // 3. OpenAI-only proxy returning 404 on /api/show & /api/chat -> falls back cleanly to /v1/chat/completions
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        const std::string base = srv.baseUrl();
        registerConfirmedOllamaEndpoint(base);
        srv.clearHistory();
        srv.setHandler([](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.method == "POST" && req.path == "/v1/chat/completions") {
                if (req.json().get("stream").asBool(false)) {
                    return MockHttpReply::sse({ R"({"choices":[{"delta":{"content":"Proxy stream OK"}}]})" });
                }
                return MockHttpReply::json(200, R"({"choices":[{"message":{"content":"{\"ok\":true}"}}]})");
            }
            return MockHttpReply::text(404, "404 page not found");
        });
        std::string msg;
        EXPECT_TRUE(AiClient::testConnection(base + "/v1", "proxy-vlm", "", msg));
        EXPECT_TRUE(srv.requestCountForPath("/v1/chat/completions") >= 1);
    }

    // 4. Gemini HTTP 400 API_KEY_INVALID single-attempt fail-fast non-poisoning vs opaque 400 non-commit vs LOW commit
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        enum class GemMode { BadKey, Ok, Opaque400, RejectBudgetZero };
        std::atomic<GemMode> mode{ GemMode::BadKey };
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path.find(":generateContent") == std::string::npos) return MockHttpReply::text(404, "not found");
            const GemMode m = mode.load();
            if (m == GemMode::BadKey) {
                return MockHttpReply::json(400,
                    R"({"error":{"code":400,"message":"API key not valid. Please pass a valid API key.","status":"INVALID_ARGUMENT"}})");
            }
            if (m == GemMode::Opaque400) {
                return MockHttpReply::json(400, R"({"error":{"code":400,"message":"Malformed custom field"}})");
            }
            if (m == GemMode::RejectBudgetZero && req.body.find("\"thinkingBudget\":0") != std::string::npos) {
                return MockHttpReply::json(400, R"({"error":{"code":400,"message":"Opaque thinking rejection"}})");
            }
            return MockHttpReply::json(200,
                R"({"candidates":[{"content":{"parts":[{"text":"{\"ok\":true}"}]},"finishReason":"STOP"}]})");
        });

        const std::string gemEp = srv.baseUrl() + "/v1beta";
        const std::string capKey = makeEndpointCapKey(gemEp, "gemini-3.8-flash");
        ChatCallRequest req;
        req.endpoint = gemEp;
        req.model = "gemini-3.8-flash";
        req.apiKey = "typo-key";
        req.userText = "ping";
        req.maxTokens = 128;
        req.timeoutMs = 3000;
        req.schema = AiJsonSchemaKind::Ping;

        EXPECT_FALSE(executeChatCompletion(req).ok);
        EXPECT_EQ(srv.requestCount(), static_cast<size_t>(1));
        const EndpointCapFlags afterBadKey = getEndpointCapFlags(capKey);
        EXPECT_FALSE(afterBadKey.omitReasoningEffort || afterBadKey.geminiPreferLowThinking ||
                     afterBadKey.omitJsonSchema || afterBadKey.omitMediaResolution);

        mode.store(GemMode::Ok);
        req.apiKey = "valid-key";
        EXPECT_TRUE(executeChatCompletion(req).ok);
        const std::string fixedBody = srv.lastRequest().body;
        EXPECT_TRUE(fixedBody.find("\"thinkingBudget\":0") != std::string::npos);
        EXPECT_TRUE(fixedBody.find("\"responseSchema\"") != std::string::npos);

        mode.store(GemMode::Opaque400);
        EXPECT_FALSE(executeChatCompletion(req).ok);
        const EndpointCapFlags afterOpq = getEndpointCapFlags(capKey);
        EXPECT_FALSE(afterOpq.geminiPreferLowThinking || afterOpq.omitReasoningEffort || afterOpq.omitJsonSchema);

        mode.store(GemMode::RejectBudgetZero);
        EXPECT_TRUE(executeChatCompletion(req).ok);
        EXPECT_TRUE(getEndpointCapFlags(capKey).geminiPreferLowThinking);
    }
    srv.stop();

    // 5. IPv6 [::1] loopback probe & testConnection
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        MockServerOptions v6Opts;
        v6Opts.ipv6 = true;
        TestHttpMockServer v6Srv(v6Opts);
        if (v6Srv.start([](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.method == "GET" && req.path == "/api/tags") {
                return MockHttpReply::json(200, R"({"models":[{"name":"qwen2.5vl:3b"}]})");
            }
            if (req.method == "POST" && req.path == "/api/show") {
                return MockHttpReply::json(200, R"({"capabilities":["completion","vision"]})");
            }
            if (req.method == "POST" && req.path == "/api/chat") {
                return MockHttpReply::json(200,
                    R"({"model":"qwen2.5vl:3b","message":{"role":"assistant","content":"{\"ok\":true}"},"done":true})");
            }
            return MockHttpReply::text(404, "not found");
        })) {
            EXPECT_TRUE(LocalRuntimeManager::isLocalPortListeningV6(v6Srv.port()));
            EXPECT_TRUE(LocalRuntimeManager::isLocalPortListening(v6Srv.port()));
            const auto det = LocalRuntimeManager::probeEndpointModels(v6Srv.baseUrl());
            EXPECT_TRUE(det.found && det.isOllama);
            EXPECT_EQ(det.suggestedVlmModel, std::string("qwen2.5vl:3b"));
            std::string msg;
            EXPECT_TRUE(AiClient::testConnection(v6Srv.baseUrl() + "/v1/chat/completions", "qwen2.5vl:3b", "", msg));
            v6Srv.stop();
        }
    }
}

void testAiTransportHedgeCancelAndPhases() {
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();

    TestHttpMockServer srv;

    // 1. Real stalled-socket httpGet instant cancel (< 250ms after request accepted on socket)
    {
        EXPECT_TRUE(srv.start([](const RecordedHttpRequest&) -> MockHttpReply {
            return MockHttpReply::holdUntilCancel();
        }));
        std::atomic<bool> cancel{ false };
        double cancelLatencyMs = 9999.0;
        std::thread canceller([&]() {
            if (srv.waitForRequests(1, 3000)) {
                signalCancel(cancel);
            }
        });
        const auto t0 = std::chrono::steady_clock::now();
        const HttpResponse r = httpGet(srv.baseUrl() + "/stalled-health", "", 5000, &cancel);
        cancelLatencyMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        canceller.join();
        EXPECT_EQ(srv.requestCount(), static_cast<size_t>(1));
        EXPECT_FALSE(r.ok());
        EXPECT_EQ(r.error, std::string("Cancelled"));
        EXPECT_TRUE(cancelLatencyMs < 250.0);
    }

    // 2. >32KB POST body echo & explicit sub-100ms (90ms) TTFB timeout phase separation + pool recovery
    {
        srv.clearHistory();
        srv.setHandler([](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path == "/echo") return MockHttpReply::json(200, req.body);
            if (req.path == "/slow-stall") {
                MockHttpReply r = MockHttpReply::json(200, R"({"ok":true})");
                r.preHeaderDelayMs = 220;
                return r;
            }
            return MockHttpReply::json(200, R"({"ok":true})");
        });

        const std::string smallBody = R"({"q":"epistemology"})";
        const HttpResponse rSmall = httpPostJson(srv.baseUrl() + "/echo", smallBody, "", 3000);
        EXPECT_TRUE(rSmall.ok() && rSmall.body == smallBody && srv.lastRequest().body == smallBody);

        const std::string bigBody = std::string("{\"blob\":\"") + std::string(40000, 'A') + "\"}";
        const HttpResponse rBig = httpPostJson(srv.baseUrl() + "/echo", bigBody, "", 3000);
        EXPECT_TRUE(rBig.ok() && rBig.body == bigBody && srv.lastRequest().body == bigBody);

        // >256KB POST body exercises the chunked WinHttpWriteData upload path alongside inline lpOptional
        const std::string hugeBody = std::string("{\"blob\":\"") + std::string(300000, 'B') + "\"}";
        const HttpResponse rHuge = httpPostJson(srv.baseUrl() + "/echo", hugeBody, "", 3000);
        EXPECT_TRUE(rHuge.ok() && rHuge.body == hugeBody && srv.lastRequest().body == hugeBody);

        const auto tPost0 = std::chrono::steady_clock::now();
        const HttpResponse rPostTo = httpPostJson(srv.baseUrl() + "/slow-stall", smallBody, "", 90);
        const double postToMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tPost0).count();
        EXPECT_FALSE(rPostTo.ok());
        EXPECT_TRUE(rPostTo.error.find("timed out") != std::string::npos);
        EXPECT_TRUE(postToMs < 210.0);
#ifdef _WIN32
        EXPECT_TRUE(rPostTo.error.find("Receive") != std::string::npos);
        EXPECT_TRUE(rPostTo.error.find("server_ttfb") != std::string::npos);
#endif

        const HttpResponse rGetTo = httpGet(srv.baseUrl() + "/slow-stall", "", 90);
        EXPECT_FALSE(rGetTo.ok());
        EXPECT_TRUE(rGetTo.error.find("timed out") != std::string::npos);

        const HttpResponse rRecover = httpPostJson(srv.baseUrl() + "/echo", smallBody, "", 3000);
        EXPECT_TRUE(rRecover.ok() && rRecover.body == smallBody);
    }

    // 3. Fast adaptive TTFB hedging (4 instant warmups drop local hedge delay to 250ms floor; RequestGate eliminates races)
    {
        resetAdaptiveHedgeStateForTests();
        ChatCallRequest baseReq;
        baseReq.endpoint = srv.baseUrl() + "/v1/chat/completions";
        baseReq.model = "cloud-fast";
        baseReq.userText = "hello";
        baseReq.timeoutMs = 3500; // Minimum budgetMs >= 3500 required for canHedge
        baseReq.schema = AiJsonSchemaKind::None;
        baseReq.allowLocalTransientRetry = true;

        // Warm up both stream and non-stream adaptive buckets (4 instant samples -> 250ms hedgeDelayMs)
        srv.setHandler([](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.body.find("\"stream\":true") != std::string::npos) {
                return MockHttpReply::sse({ R"({"choices":[{"delta":{"content":"w"}}]})" });
            }
            return MockHttpReply::json(200, R"({"choices":[{"message":{"content":"w"}}]})");
        });
        for (int i = 0; i < 4; ++i) {
            EXPECT_TRUE(executeChatCompletionStream(baseReq, nullptr).ok);
            EXPECT_TRUE(executeChatCompletion(baseReq).ok);
        }

        // 3a) Streaming hedge beats stalled primary in ~260ms
        std::atomic<int> attempt{ 0 };
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest&) -> MockHttpReply {
            const int n = ++attempt;
            if (n == 1) return MockHttpReply::holdUntilCancel();
            return MockHttpReply::sse({ R"({"choices":[{"delta":{"content":"Recovered after TTFB stall"}}]})" });
        });
        std::string acc1;
        const uint64_t t1 = platform::monotonicMs();
        const ChatCallResponse sres1 = executeChatCompletionStream(baseReq, [&](const std::string& d) { acc1 += d; });
        EXPECT_TRUE(sres1.ok);
        EXPECT_EQ(attempt.load(), 2);
        EXPECT_EQ(acc1, std::string("Recovered after TTFB stall"));
        EXPECT_TRUE(platform::monotonicMs() - t1 < 1500ULL);

        // 3b) Slow-but-healthy primary finishes right after hedge launches -> primary wins, zero duplicate deltas
        RequestGate primaryGate;
        attempt.store(0);
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest&) -> MockHttpReply {
            const int n = ++attempt;
            if (n == 1) {
                primaryGate.enter();
                return MockHttpReply::sse({ R"({"choices":[{"delta":{"content":"Primary finished first"}}]})" });
            }
            primaryGate.release();
            return MockHttpReply::holdUntilCancel();
        });
        std::string acc2;
        const ChatCallResponse sres2 = executeChatCompletionStream(baseReq, [&](const std::string& d) { acc2 += d; });
        primaryGate.release();
        EXPECT_TRUE(sres2.ok);
        EXPECT_EQ(attempt.load(), 2);
        EXPECT_EQ(acc2, std::string("Primary finished first"));

        // 3c) Non-streaming POST hedge beats stalled primary
        attempt.store(0);
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest&) -> MockHttpReply {
            const int n = ++attempt;
            if (n == 1) return MockHttpReply::holdUntilCancel();
            return MockHttpReply::json(200, R"({"choices":[{"message":{"content":"hedge-fast"}}]})");
        });
        const ChatCallResponse pres = executeChatCompletion(baseReq);
        EXPECT_TRUE(pres.ok);
        EXPECT_EQ(attempt.load(), 2);
        EXPECT_EQ(pres.assistantText, std::string("hedge-fast"));

        // 3d) Immediate HTTP 400 auth error fails fast with zero hedge
        attempt.store(0);
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest&) -> MockHttpReply {
            ++attempt;
            return MockHttpReply::json(400, R"({"error":{"message":"API key not valid"}})");
        });
        EXPECT_FALSE(executeChatCompletion(baseReq).ok);
        EXPECT_EQ(attempt.load(), 1);

        // 3e) Non-hedged streaming pre-response connection reset retries once and succeeds cleanly
        ChatCallRequest nonHedgeReq = baseReq;
        nonHedgeReq.allowHedge = false;
        attempt.store(0);
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest&) -> MockHttpReply {
            if (++attempt == 1) return MockHttpReply::tcpReset();
            return MockHttpReply::sse({ R"({"choices":[{"delta":{"content":"Recovered non-hedged reset"}}]})" });
        });
        std::string accReset;
        const ChatCallResponse rReset = executeChatCompletionStream(nonHedgeReq, [&](const std::string& d) { accReset += d; });
        EXPECT_TRUE(rReset.ok);
        EXPECT_EQ(attempt.load(), 2);
        EXPECT_EQ(accReset, std::string("Recovered non-hedged reset"));
    }

    srv.stop();
    httpResetConnectionPool();
    httpResetConnectionPool();
}

void testStreamingSseAndThinkFilterInvariants() {
    // 1. ThinkTagStreamFilter split across chunk boundaries + math '<' preserved
    {
        ThinkTagStreamFilter f;
        std::string out;
        auto emit = [&](const std::string& s) { out += s; };
        for (const char* piece : { "<th", "ink>internal reasoning\nmore</th", "ink>\n\n  Hello ", "x < y ", "and <t", "est>" }) {
            f.feed(piece, emit);
        }
        f.flush(emit);
        EXPECT_EQ(out, std::string("Hello x < y and <test>"));
    }

    // 2. ThinkTagStreamFilter 1-byte chunked multi-byte UTF-8 holdback (3-byte CJK + 4-byte emoji)
    {
        const std::string rawStream = "<think>\xE6\x80\x9D\xE8\x80\x83</think>  \xE8\xB7\xAF\xE9\x9C\xB8 \xF0\x9F\x9A\x80!";
        ThinkTagStreamFilter filter;
        std::string joined;
        bool sawInvalidUtf8 = false;
        auto checkAndAppend = [&](const std::string& delta) {
            for (size_t i = 0; i < delta.size(); ) {
                if (decodeUtf8Codepoint(delta, i) == 0xFFFDu) sawInvalidUtf8 = true;
            }
            joined += delta;
        };
        for (char ch : rawStream) {
            filter.feed(std::string(1, ch), checkAndAppend);
        }
        filter.flush(checkAndAppend);
        EXPECT_FALSE(sawInvalidUtf8);
        EXPECT_EQ(joined, std::string("\xE8\xB7\xAF\xE9\x9C\xB8 \xF0\x9F\x9A\x80!"));
    }

    // 3. OpenAI-compatible SSE: mid-line split, reasoning_content isolated, <think> stripped, split UTF-8 across data: events
    {
        SseDeltaExtractor sse(CloudConnectorKind::GenericOpenAi);
        std::string out;
        bool sawInvalidUtf8 = false;
        auto onTxt = [&](const std::string& d) {
            for (size_t i = 0; i < d.size(); ) {
                if (decodeUtf8Codepoint(d, i) == 0xFFFDu) sawInvalidUtf8 = true;
            }
            out += d;
        };
        const std::string s1 =
            "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"secret\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"<thi\"}}]}\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"nk>hmm</think>\\n\\n\"}}]}\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\xE8\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\xB7\xAF";
        const std::string s2 =
            "\xE9\x9C\xB8\"}}]}\n"
            "data: [DONE]\n\n";
        sse.feed(s1.data(), s1.size(), onTxt);
        sse.feed(s2.data(), s2.size(), onTxt);
        sse.finish(onTxt);
        EXPECT_TRUE(sse.sawAnySseLine());
        EXPECT_FALSE(sawInvalidUtf8);
        EXPECT_EQ(out, std::string("\xE8\xB7\xAF\xE9\x9C\xB8"));
        EXPECT_EQ(sse.reasoningText(), std::string("secret"));
    }

    // 4. GeminiNative SSE: thought part skipped, MAX_TOKENS truncation, IMAGE modality token usage (img=540)
    {
        SseDeltaExtractor ext(CloudConnectorKind::GeminiNative);
        std::string streamed;
        const std::string sse =
            "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"thinking...\",\"thought\":true},{\"text\":\"{\\\"word\\\":\\\"hi\\\"\"}]}}]}\r\n"
            "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"}\"}]},\"finishReason\":\"MAX_TOKENS\"}],\"usageMetadata\":{\"promptTokenCount\":1320,\"candidatesTokenCount\":85,\"promptTokensDetails\":[{\"modality\":\"TEXT\",\"tokenCount\":780},{\"modality\":\"IMAGE\",\"tokenCount\":540}]}}\r\n";
        ext.feed(sse.data(), sse.size(), [&](const std::string& d) { streamed += d; });
        ext.finish([&](const std::string& d) { streamed += d; });
        EXPECT_EQ(streamed, std::string("{\"word\":\"hi\"}"));
        EXPECT_EQ(ext.finishReason(), std::string("MAX_TOKENS"));
        EXPECT_TRUE(ext.truncated());
        EXPECT_TRUE(ext.usageSummary().find("in=1320") != std::string::npos);
        EXPECT_TRUE(ext.usageSummary().find("img=540") != std::string::npos);
        EXPECT_TRUE(ext.usageSummary().find("out=85") != std::string::npos);
    }

    // 5. OllamaNative NDJSON: mid-line split, thinking field ignored, inline <think> stripped, usage & streamError
    {
        SseDeltaExtractor nd(CloudConnectorKind::OllamaNative);
        std::string out;
        auto onTxt = [&](const std::string& d) { out += d; };
        const std::string c1 =
            "{\"model\":\"qwen3.5:4b\",\"message\":{\"role\":\"assistant\",\"content\":\"\",\"thinking\":\"secret\"},\"done\":false}\n"
            "{\"model\":\"qwen3.5:4b\",\"message\":{\"role\":\"assistant\",\"content\":\"<think>hid\"},\"done\":false}\n"
            "{\"model\":\"qwen3.5:4b\",\"message\":{\"role\":\"assistant\",\"content\":\"den</think> \xE4\xBD\xA0";
        const std::string c2 =
            "\xE5\xA5\xBD\"},\"done\":false}\n"
            "{\"model\":\"qwen3.5:4b\",\"message\":{\"role\":\"assistant\",\"content\":\"\xE4\xB8\x96\xE7\x95\x8C\"},\"done\":true,\"prompt_eval_count\":91,\"eval_count\":12}\n";
        nd.feed(c1.data(), c1.size(), onTxt);
        nd.feed(c2.data(), c2.size(), onTxt);
        nd.finish(onTxt);
        EXPECT_EQ(out, std::string("\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C"));
        EXPECT_EQ(nd.usageSummary(), std::string("in=91 out=12"));
        EXPECT_TRUE(nd.streamError().empty());

        SseDeltaExtractor ndErr(CloudConnectorKind::OllamaNative);
        std::string errOut;
        const std::string errLine = "{\"error\":\"model runner crashed\"}\n";
        ndErr.feed(errLine.data(), errLine.size(), [&](const std::string& d) { errOut += d; });
        ndErr.finish([&](const std::string& d) { errOut += d; });
        EXPECT_TRUE(errOut.empty());
        EXPECT_EQ(ndErr.streamError(), std::string("model runner crashed"));
    }

    // 6. Plain non-SSE JSON fallback
    {
        SseDeltaExtractor plainExt(CloudConnectorKind::GenericOpenAi);
        std::string out;
        const std::string plain = R"({"choices":[{"message":{"content":"Fallback full translation."}}]})";
        plainExt.feed(plain.data(), plain.size(), [&](const std::string& d) { out += d; });
        plainExt.finish([&](const std::string& d) { out += d; });
        EXPECT_FALSE(plainExt.sawAnySseLine());
        EXPECT_EQ(out, std::string("Fallback full translation."));
    }
}
