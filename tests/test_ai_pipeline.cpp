#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/ai_client.h"
#include "ai/ai_decision.h"
#include "ai/ai_internal.h"
#include "ai/ai_pipeline.h"
#include "common/json_lite.h"
#include "dict/phonetic_utils.h"
#include "platform/platform.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::ai_detail;
using namespace hoverdict::test_mock;

namespace {

DictEntry makePolysemousDictEntry(const std::string& word) {
    DictEntry d;
    d.found = true;
    d.headword = word;
    d.queriedWord = word;
    d.phonetic = "ple\xC9\xAA";
    d.senses.push_back({ "v.", "玩耍；开始游戏；播放（音乐/视频）", "engage in activity; launch game; reproduce media" });
    d.senses.push_back({ "n.", "戏剧；比赛；发挥空间", "dramatic work; match; freedom of movement" });
    return d;
}

AppConfig makeSmartGeminiConfig() {
    AppConfig cfg;
    cfg.targetLanguage = "Simplified Chinese";
    cfg.ai.enabled = true;
    cfg.ai.provider = "cloud_api";
    cfg.ai.mode = "openai_api";
    cfg.ai.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
    cfg.ai.cloudModel = "gemini-3.5-flash-lite";
    cfg.ai.cloudApiKey = "test-key";
    cfg.ai.cloudVisionEnabled = true;
    cfg.ai.cloudFastPipeline = true;
    cfg.ai.cloudTranslateModel = "gemini-3.6-flash";
    cfg.ai.cloudDecisionModel = "gemini-decision-2";
    return cfg;
}

OcrHit makeCjkHit(const std::string& w, const std::string& sent, bool direct = false) {
    OcrHit h;
    h.found = true;
    h.fromDirectText = direct;
    h.word = w;
    h.rawToken = w;
    h.hasSentenceContext = true;
    h.sentence = sent;
    return h;
}

} // namespace

void testSmartCloudRoutingAndDecisions() {
    // 1. Gemini Decisions & Bailian /systemone URLs + 4-token logprobs sense classifier parser
    EXPECT_TRUE(isGeminiDecisionsTarget("https://generativelanguage.googleapis.com/v1beta", "gemini-decision-2"));
    EXPECT_FALSE(isGeminiDecisionsTarget("https://generativelanguage.googleapis.com/v1beta", "gemini-3.5-flash-lite"));
    EXPECT_FALSE(isGeminiDecisionsTarget("https://api.openai.com/v1/chat/completions", "gemini-decision-2"));
    EXPECT_EQ(buildGeminiDecisionsUrl("https://generativelanguage.googleapis.com/v1beta/models/foo:generateContent"),
              std::string("https://generativelanguage.googleapis.com/v1beta/decisions"));

    EXPECT_TRUE(isBailianDecisionsTarget("https://ws-demo.cn-beijing.maas.aliyuncs.com/compatible-mode/v1/chat/completions", "decision-model"));
    EXPECT_FALSE(isBailianDecisionsTarget("https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions", "decision-model"));
    EXPECT_EQ(buildBailianDecisionsUrl("https://ws-demo.cn-beijing.maas.aliyuncs.com/compatible-mode/v1/chat/completions"),
              std::string("https://ws-demo.cn-beijing.maas.aliyuncs.com/compatible-mode/v1/systemone"));

    HoverDecisionResult blLp;
    EXPECT_TRUE(parseBailianLogprobsDecisionResponse(
        R"({"choices":[{"message":{"content":"1 Y N Y"},"logprobs":{"content":[
            {"token":"1","logprob":-0.04},
            {"token":" ","logprob":-0.001},
            {"token":"Y","logprob":-0.02},
            {"token":" ","logprob":-0.001},
            {"token":"N","logprob":-0.01},
            {"token":" ","logprob":-0.001},
            {"token":"Y","logprob":-0.03}
        ]}}],"usage":{"prompt_tokens":142,"completion_tokens":4}})",
        3, /*expectOcrToken=*/true, blLp));
    EXPECT_TRUE(blLp.ok && blLp.chosenSenseIndex == 1 && blLp.senseConfidence > 0.95);
    EXPECT_TRUE(blLp.hasInSentence && blLp.inSentence && blLp.inSentenceProb > 0.97);
    EXPECT_TRUE(blLp.hasAlreadyTargetLang && !blLp.alreadyTargetLang && blLp.alreadyTargetProb < 0.05);
    EXPECT_TRUE(blLp.hasOcrMatchesPixels && blLp.ocrMatchesPixels && blLp.inputTokens == 142);

    // 2. Sense extraction, target-language isolation, & Decisions API wire payload/response parser
    const DictEntry playDict = makePolysemousDictEntry("Play");
    const auto playSenses = extractSenseCandidatesFromDict(playDict, "Simplified Chinese", 10);
    EXPECT_TRUE(playSenses.size() >= 4 && playSenses[0].id == "s0");
    EXPECT_EQ(formatChosenSenseMeaning(SenseCandidate{ "s0", "a.", "破碎的" }), std::string("adj. 破碎的"));

    DictEntry scrDict;
    scrDict.found = true;
    scrDict.headword = "screenshots";
    scrDict.phonetic = "'skri\xCB\x90n\xCA\x83\xC9\x92ts";
    scrDict.senses.push_back({ "n.", "屏幕截图", "plural of screenshot" });
    scrDict.enSenses.push_back({ "n.", "", "plural of screenshot" });
    const auto zhSenses = extractSenseCandidatesFromDict(scrDict, "Simplified Chinese", 8);
    EXPECT_TRUE(zhSenses.size() == 1u && zhSenses[0].gloss == "屏幕截图");

    HoverDecisionInput din;
    din.word = "Play";
    din.targetLanguage = "Simplified Chinese";
    din.senses = playSenses;
    const std::vector<uint8_t> fakeJpeg{ 0xFF, 0xD8, 0xFF, 0xE0 };
    din.jpegImage = &fakeJpeg;
    JsonValue pj;
    EXPECT_TRUE(JsonValue::parse(buildGeminiHoverDecisionPayloadJson("gemini-decision-2", din), pj));
    EXPECT_EQ(pj.get("model").asString(), std::string("gemini-decision-2"));
    EXPECT_TRUE(pj.get("input").isArray() && pj.get("input").asArray().size() == 2);
    EXPECT_TRUE(pj.get("questions").get("sense").isObject() &&
                pj.get("questions").get("in_sentence").isObject() &&
                pj.get("questions").get("ocr_matches_pixels").isObject());

    HoverDecisionResult dr, badDr;
    EXPECT_TRUE(parseGeminiHoverDecisionResponse(
        R"({"answers":{"sense":{"type":"choice","choice":"s1","confidence":0.96},"in_sentence":{"type":"noul","noul":0.03,"confidence":0.97},"ocr_matches_pixels":{"type":"noul","noul":0.99,"confidence":0.99}},"usage":{"total_input_tokens":1350,"total_output_tokens":0}})",
        playSenses.size(), dr));
    EXPECT_TRUE(dr.ok && dr.chosenSenseIndex == 1 && dr.senseConfidence > 0.95 && dr.hasInSentence && !dr.inSentence);
    EXPECT_FALSE(parseGeminiHoverDecisionResponse("not-json", playSenses.size(), badDr));

    // 3. Structural deferAlignments=true schema invariant (HoverExplainFast omits alignments; HoverExplain includes it)
    ChatCallRequest sReq;
    sReq.endpoint = "https://generativelanguage.googleapis.com/v1beta";
    sReq.model = "gemini-2.5-flash";
    sReq.userText = "usr";
    sReq.schema = AiJsonSchemaKind::HoverExplainFast;
    EXPECT_FALSE(buildGeminiNativePayload(sReq).get("generationConfig").get("responseSchema").get("properties").has("alignments"));
    sReq.schema = AiJsonSchemaKind::HoverExplain;
    EXPECT_TRUE(buildGeminiNativePayload(sReq).get("generationConfig").get("responseSchema").get("properties").has("alignments"));
}

void testSmartCloudConcurrentPipelineInvariants() {
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();

    DictEntry dict = makePolysemousDictEntry("resilient");
    dict.senses = {
        { "adj.", "有弹性的；能复原的", "elastic" },
        { "adj.", "坚韧的；能承受挫折的", "tough, enduring" }
    };

    OcrHit proseHit;
    proseHit.found = true;
    proseHit.word = "resilient";
    proseHit.rawToken = "resilient";
    proseHit.hasSentenceContext = true;
    proseHit.sentence = "Translated from Russian Show original She remained resilient despite the setback.";
    proseHit.paragraphContext =
        "Alenky @AlenkyNew \xC2\xB7 17h\nTranslated from Russian Show original\n"
        "She remained resilient despite the setback.\nNext unrelated comment below.";

    OcrHit ambigUiHit = proseHit;
    ambigUiHit.paragraphContext.clear();
    ambigUiHit.sentence = "Resilient Mode   Settings   Profiles";

    OcrHit lowConfHit = makeCjkHit("初级", "日本大学初级学生的课程");
    DictEntry zhDict;
    zhDict.found = true; zhDict.headword = "初级"; zhDict.phonetic = "chu1 ji2";
    zhDict.source = "CC-CEDICT"; zhDict.senses = { { "", "junior; primary", "" } };

    std::atomic<int> decisionHits{ 0 }, translateHits{ 0 }, fullVlmHits{ 0 };
    std::atomic<bool> sawVisionFallbackImg{ false }, fail401{ false }, holdForCancel{ false };
    std::atomic<int> decMode{ 0 }; // 0 = UI standalone (in_sentence:false), 1 = low confidence (0.35)

    TestHttpMockServer srv;
    const bool started = srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
        if (req.path != "/v1/chat/completions") return MockHttpReply::text(404, "not found");
        if (fail401.load(std::memory_order_acquire)) {
            return MockHttpReply::json(401, R"json({"error":{"message":"Invalid API key"}})json");
        }
        if (holdForCancel.load(std::memory_order_acquire)) {
            return MockHttpReply::holdUntilCancel();
        }
        const JsonValue body = req.json();
        const std::string model = body.get("model").asString();
        if (model == "classifier-fast") {
            ++decisionHits;
            if (decMode.load(std::memory_order_acquire) == 1) {
                return MockHttpReply::json(200,
                    R"json({"choices":[{"message":{"content":"{\"sense_idx\":0,\"sense_conf\":0.35,\"in_sentence\":true,\"already_target_lang\":false}"}}]})json");
            }
            return MockHttpReply::json(200,
                R"json({"choices":[{"message":{"content":"{\"sense_idx\":1,\"sense_conf\":0.96,\"in_sentence\":false,\"already_target_lang\":false}"}}]})json");
        }
        if (model == "gemini-helium") {
            ++translateHits;
            if (req.body.find("Resilient Mode") != std::string::npos) {
                return MockHttpReply::holdUntilCancel();
            }
            return MockHttpReply::sse({
                R"json({"choices":[{"delta":{"content":"{\"m\":\"\u575a\u97e7\u7684\uff08\u6297\u632b\uff09\","}}]})json",
                R"json({"choices":[{"delta":{"content":"\"s\":\"She remained [[resilient]] despite the setback.\","}}]})json",
                R"json({"choices":[{"delta":{"content":"\"t\":\"\u5c3d\u7ba1\u906d\u9047\u632b\u6298\uff0c\u5979\u4f9d\u7136\u4fdd\u6301[[\u575a\u97e7]]\u3002\"}"}}]})json"
            });
        }
        ++fullVlmHits;
        if (req.body.find("image_url") != std::string::npos) sawVisionFallbackImg.store(true);
        return MockHttpReply::json(200,
            R"json({"choices":[{"message":{"content":"{\"word\":\"\u521d\u7d1a\",\"phonetic\":\"\u3057\u3087\u304d\u3085\u3046\",\"dict_def\":\"n. \u521d\u5b66\u8005\",\"context_meaning\":\"\u521d\u7ea7\u5b66\u751f\",\"in_sentence\":true,\"sentence\":\"\u65e5\u672c\u5927\u5b66[[\u521d\u7d1a]]\u5b66\u751f\u306e\u8ab2\u7a0b\",\"translation\":\"\u65e5\u672c\u5927\u5b66[[\u521d\u7ea7]]\u5b66\u751f\u7684\u8bfe\u7a0b\",\"highlight_in_translation\":\"\u521d\u7ea7\"}"}}]})json");
    });
    EXPECT_TRUE(started);

    AppConfig cfg = makeSmartGeminiConfig();
    cfg.ai.cloudEndpoint = srv.baseUrl() + "/v1/chat/completions";
    cfg.ai.cloudModel = "vlm-fallback";
    cfg.ai.cloudTranslateModel = "gemini-helium";
    cfg.ai.cloudDecisionModel = "classifier-fast";

    // 1. Unambiguous prose streams over real HTTP SSE without calling classifier-fast (0 decision HTTP calls)
    std::vector<AiExplainResult> partials;
    const auto outProse = runSmartCloudHoverPipeline(
        cfg, proseHit, {}, nullptr, &dict, nullptr,
        [&](AiExplainResult p) { partials.push_back(std::move(p)); });
    EXPECT_TRUE(outProse.usedFastPipeline && outProse.gatedOutDecision && outProse.result.ok && !outProse.result.isPartial);
    EXPECT_EQ(decisionHits.load(), 0);
    EXPECT_EQ(translateHits.load(), 1);
    EXPECT_EQ(fullVlmHits.load(), 0);
    EXPECT_FALSE(partials.empty());
    EXPECT_EQ(outProse.result.sentence.text, std::string("She remained resilient despite the setback."));
    EXPECT_FALSE(outProse.result.translation.highlights.empty());

    // 2. Ambiguous UI row runs classifier-fast + translator concurrently; in_sentence=false cancels in-flight translator & suppresses translation
    decisionHits.store(0); translateHits.store(0);
    decMode.store(0, std::memory_order_release);
    const auto outUi = runSmartCloudHoverPipeline(cfg, ambigUiHit, {}, nullptr, &dict, nullptr, nullptr);
    EXPECT_TRUE(outUi.usedFastPipeline && !outUi.gatedOutDecision && outUi.result.ok);
    EXPECT_EQ(decisionHits.load(), 1);
    EXPECT_TRUE(outUi.result.translation.text.empty() && !outUi.result.contextMeaning.empty());

    // 3. Low classifier confidence escalates lazily to full VLM pass with encoded fallback Vision JPEG over HTTP
    decMode.store(1, std::memory_order_release);
    SmartPipelineOps lazyVisOps;
    lazyVisOps.runDecision = runHoverDecision;
    lazyVisOps.runLeanTranslate = [](const std::string& ep, const std::string& md, const std::string& key,
                                     const std::string& tgt, const std::string& w, const std::string& sent,
                                     const ScreenContext* sctx, int timeoutMs, const std::atomic<bool>* cancel) {
        return runLeanHoverSentenceTranslate(ep, md, key, tgt, w, sent, sctx, timeoutMs, cancel, nullptr);
    };
    lazyVisOps.runFullExplain = [](const AppConfig& c, const OcrHit& h, const std::vector<uint8_t>& jpg,
                                   const std::atomic<bool>* cancel, const ScreenContext* sctx, const DictEntry* d) {
        return AiClient::explainAndTranslate(c, h, jpg, cancel, sctx, d, true);
    };
    lazyVisOps.encodeFallbackVisionJpeg = []() -> std::vector<uint8_t> { return { 0xFF, 0xD8, 0xFF, 0xD9 }; };
    const auto outEsc = runSmartCloudHoverPipeline(cfg, lowConfHit, {}, nullptr, &zhDict, nullptr, nullptr, &lazyVisOps);
    EXPECT_TRUE(outEsc.usedFallbackFullPass && outEsc.result.ok && sawVisionFallbackImg.load());
    EXPECT_EQ(fullVlmHits.load(), 1);

    // 4. Fatal HTTP 401 fails fast with zero fallback retries, and mid-flight cancel aborts HTTP sockets cleanly
    srv.clearHistory();
    fullVlmHits.store(0); translateHits.store(0);
    fail401.store(true, std::memory_order_release);
    const auto out401 = runSmartCloudHoverPipeline(cfg, proseHit, {}, nullptr, &dict, nullptr, nullptr);
    EXPECT_TRUE(!out401.result.ok && fullVlmHits.load() == 0);
    EXPECT_EQ(srv.requestCount(), static_cast<size_t>(1));
    fail401.store(false, std::memory_order_release);

    srv.clearHistory();
    holdForCancel.store(true, std::memory_order_release);
    std::atomic<bool> cancelFlag{ false };
    std::thread cancelThread([&]() {
        if (srv.waitForRequests(1, 2500)) {
            cancelFlag.store(true, std::memory_order_release);
        }
    });
    const auto outCan = runSmartCloudHoverPipeline(cfg, proseHit, {}, nullptr, &dict, &cancelFlag, nullptr);
    cancelThread.join();
    EXPECT_FALSE(outCan.result.ok);

    srv.stop();
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();
}

void testAiClientSingleSplitAndMtContracts() {
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();

    const std::vector<uint8_t> dummyJpeg{ 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0xFF, 0xD9 };
    OcrHit sampleHit;
    sampleHit.found = true;
    sampleHit.word = "resilient";
    sampleHit.rawToken = "resilient";
    sampleHit.hasSentenceContext = true;
    sampleHit.sentence = "She remained resilient despite the setback.";

    TestHttpMockServer srv;

    // 1. Ollama NDJSON translateParagraphStream (ok + mid-stream error + vision-rejected fallback),
    //    explainOrTranslateText (word, sentence, dedicated MT hy-mt3:7b), and Ollama Split Mode (Stage 1 + Stage 2 & 404)
    {
        std::atomic<bool> streamMidErr{ false };
        std::mutex mdMu;
        std::vector<std::string> requestedModels;

        const bool started1 = srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.method == "POST" && req.path == "/api/show") {
                const std::string md = req.json().get("model").asString();
                if (md == "missing:1b") return MockHttpReply::json(404, R"({"error":"model 'missing:1b' not found"})");
                if (md == "no-vis-stream:7b") return MockHttpReply::json(200, R"({"details":{"family":"qwen"}})");
                if (md == "qwen2.5vl:3b" || md == "qwen3.5:4b") {
                    return MockHttpReply::json(200, R"({"capabilities":["completion","vision","thinking"]})");
                }
                return MockHttpReply::json(200, R"({"capabilities":["completion","thinking"]})");
            }
            if (req.method == "POST" && req.path == "/api/chat") {
                const JsonValue b = req.json();
                const std::string md = b.get("model").asString();
                {
                    std::lock_guard<std::mutex> lk(mdMu);
                    requestedModels.push_back(md);
                }
                if (md == "missing:1b") return MockHttpReply::json(404, R"({"error":"model 'missing:1b' not found"})");

                bool hasImages = false;
                for (const auto& m : b.get("messages").asArray()) {
                    if (m.get("images").isArray() && !m.get("images").asArray().empty()) hasImages = true;
                }
                if (hasImages && (md == "no-vis-stream:7b" || md == "qwen2.5:7b")) {
                    return MockHttpReply::json(500, R"({"error":"missing data required for image input"})");
                }
                if (b.get("stream").asBool(true)) {
                    if (streamMidErr.load()) {
                        return MockHttpReply::ndjson({ R"({"error":"runner process has terminated"})" });
                    }
                    return MockHttpReply::ndjson({
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"","thinking":"hmm"},"done":false})",
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"\u8fd9\u662f"},"done":false})",
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"\u6d4b\u8bd5\u7ffb\u8bd1\u3002"},"done":true,"prompt_eval_count":42,"eval_count":9})"
                    });
                }
                if (md == "hy-mt3:7b" && !b.has("format")) {
                    return MockHttpReply::json(200,
                        R"({"model":"hy-mt3:7b","message":{"role":"assistant","content":"\u8fd9\u662f\u4e13\u7528\u7ffb\u8bd1\u6a21\u578b\u8f93\u51fa\u3002"},"done":true})");
                }
                const auto& props = b.get("format").get("properties");
                if (props.has("translation") && !props.has("word")) {
                    return MockHttpReply::json(200,
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"translation\":\"\u6574\u53e5\u7ffb\u8bd1\u6210\u529f\u3002\",\"context_meaning\":\"\u8bed\u5883\u8bf4\u660e\"}"},"done":true})");
                }
                if (props.has("sentence") && !props.has("translation")) {
                    return MockHttpReply::json(200,
                        R"({"model":"qwen2.5vl:3b","message":{"role":"assistant","content":"{\"word\":\"resilient\",\"phonetic\":\"r\u026a\u02c8z\u026ali\u0259nt\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u6709\u97e7\u6027\u7684\",\"in_sentence\":true,\"sentence\":\"She remained [[resilient]] despite the setback.\"}"},"done":true})");
                }
                return MockHttpReply::json(200,
                    R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"word\":\"resilient\",\"phonetic\":\"r\u026a\u02c8z\u026ali\u0259nt\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u6709\u97e7\u6027\u7684\",\"in_sentence\":true,\"sentence\":\"She remained [[resilient]] despite the setback.\",\"translation\":\"\u5c3d\u7ba1\u906d\u9047\u632b\u6298\uff0c\u5979\u4f9d\u7136\u4fdd\u6301[[\u575a\u97e7]]\u3002\",\"highlight_in_translation\":\"\u575a\u97e7\"}"},"done":true})");
            }
            return MockHttpReply::text(404, "not found");
        });
        EXPECT_TRUE(started1);

        const std::string base = srv.baseUrl();
        registerConfirmedOllamaEndpoint(base);

        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/v1/chat/completions";
        cfg.ai.externalModel = "qwen3.5:4b";
        cfg.ai.externalVisionEnabled = true;

        std::string streamed;
        const auto pr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr,
                                                           [&](const std::string& d) { streamed += d; });
        EXPECT_TRUE(pr.ok);
        EXPECT_EQ(streamed, std::string("这是测试翻译。"));
        EXPECT_EQ(pr.translation, streamed);

        streamMidErr.store(true);
        const auto prErr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr, [](const std::string&) {});
        EXPECT_FALSE(prErr.ok);
        EXPECT_TRUE(prErr.errorMessage.find("runner") != std::string::npos);
        streamMidErr.store(false);

        cfg.ai.externalModel = "no-vis-stream:7b";
        resetEndpointCapCacheForTests();
        registerConfirmedOllamaEndpoint(base);
        std::string fbStreamed;
        const auto prFb = AiClient::translateParagraphStream(cfg, dummyJpeg, "Fallback paragraph OCR text.", nullptr,
                                                             [&](const std::string& d) { fbStreamed += d; });
        EXPECT_TRUE(prFb.ok && !fbStreamed.empty());
        EXPECT_FALSE(endpointModelSupportsVision(cfg.ai.externalEndpoint, "no-vis-stream:7b"));

        resetEndpointCapCacheForTests();
        registerConfirmedOllamaEndpoint(base);
        const auto prNoOcr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr, [](const std::string&) {});
        EXPECT_TRUE(!prNoOcr.ok && prNoOcr.visionRejected);

        cfg.ai.externalModel = "qwen3.5:4b";
        const auto mainWord = AiClient::explainOrTranslateText(cfg, "resilient");
        EXPECT_TRUE(mainWord.ok && mainWord.word == "resilient");
        const auto mainSent = AiClient::explainOrTranslateText(cfg, "This is a full sentence to translate.");
        EXPECT_TRUE(mainSent.ok && mainSent.translation.text == "整句翻译成功。");

        AppConfig mtCfg = cfg;
        mtCfg.ai.externalTranslateModel = "hy-mt3:7b";
        const auto mainMt = AiClient::explainOrTranslateText(mtCfg, "Translate this sentence via dedicated MT.");
        EXPECT_TRUE(mainMt.ok && mainMt.translation.text == "这是专用翻译模型输出。");

        {
            std::lock_guard<std::mutex> lk(mdMu);
            requestedModels.clear();
        }
        AppConfig splitCfg = cfg;
        splitCfg.ai.externalModel = "qwen2.5vl:3b";
        splitCfg.ai.externalTranslateModel = "qwen2.5:7b";
        EXPECT_TRUE(AiClient::explainAndTranslate(splitCfg, sampleHit, dummyJpeg).ok);
        {
            std::lock_guard<std::mutex> lk(mdMu);
            EXPECT_EQ(requestedModels.size(), static_cast<size_t>(2));
            if (requestedModels.size() == 2) {
                EXPECT_EQ(requestedModels[0], std::string("qwen2.5vl:3b"));
                EXPECT_EQ(requestedModels[1], std::string("qwen2.5:7b"));
            }
        }

        splitCfg.ai.externalModel = "missing:1b";
        OcrHit missHit; missHit.found = false;
        const auto rMiss = AiClient::explainAndTranslate(splitCfg, missHit, dummyJpeg);
        EXPECT_TRUE(!rMiss.ok && rMiss.errorMessage.find("404") != std::string::npos);
    }

    // 2. Local OpenAI: json_schema 400 -> json_object + finish_reason:"length" retry (max_tokens >= 3072) + empty Vision dismissal
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        std::atomic<bool> returnEmptyVision{ false };
        std::atomic<int> lastMaxTokens{ 0 };
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.method != "POST" || req.path != "/v1/chat/completions") return MockHttpReply::text(404, "not found");
            const JsonValue b = req.json();
            const int mt = b.get("max_tokens").asInt(0);
            lastMaxTokens.store(mt);
            if (b.get("response_format").get("type").asString() == "json_schema") {
                return MockHttpReply::json(400, R"({"error":{"message":"json_schema unsupported"}})");
            }
            if (returnEmptyVision.load()) {
                return MockHttpReply::json(200,
                    R"({"choices":[{"message":{"content":"{\"word\":\"\",\"phonetic\":\"\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\",\"alignments\":[]}"},"finish_reason":"stop"}]})");
            }
            if (mt <= 2048) {
                return MockHttpReply::json(200,
                    R"({"choices":[{"message":{"content":"{\"word\":\"glyph\",\"context_meaning\":\"\u5b57\u5f62\",\"in_sentence\":true,\"sentence\":\"Add [[glyph]]"},"finish_reason":"length"}]})");
            }
            return MockHttpReply::json(200,
                R"({"choices":[{"message":{"content":"{\"word\":\"glyph\",\"phonetic\":\"\u0261l\u026af\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u5b57\u5f62\",\"in_sentence\":true,\"sentence\":\"Add [[glyph]] matcher.\",\"translation\":\"\u6dfb\u52a0[[\u5b57\u5f62]]\u5339\u914d\u5668\u3002\",\"highlight_in_translation\":\"\u5b57\u5f62\",\"alignments\":[{\"s\":\"glyph\",\"t\":\"\u5b57\u5f62\"}]}"},"finish_reason":"stop"}]})");
        });

        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = srv.baseUrl() + "/v1/chat/completions";
        cfg.ai.externalModel = "mock-llama";
        cfg.ai.externalVisionEnabled = false;

        OcrHit hit;
        hit.found = true; hit.word = "glyph"; hit.sentence = "Add glyph matcher."; hit.hasSentenceContext = true;
        const AiExplainResult r = AiClient::explainAndTranslate(cfg, hit, {});
        EXPECT_TRUE(r.ok && r.word == "glyph");
        EXPECT_TRUE(lastMaxTokens.load() >= 3072);
        EXPECT_EQ(srv.requestCountForPath("/v1/chat/completions"), static_cast<size_t>(3));

        returnEmptyVision.store(true);
        const AiExplainResult rEmpty = AiClient::explainAndTranslate(cfg, OcrHit{}, {});
        EXPECT_TRUE(rEmpty.ok && rEmpty.word.empty() && rEmpty.errorMessage.empty());
    }

    // 3. Bailian logprobs decision + Arrearage fatal 400 fast-fail (zero capability-downgrade retries)
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        std::atomic<bool> failArrearage{ false };
        std::atomic<bool> sawLogprobs{ false };
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (failArrearage.load()) {
                return MockHttpReply::json(400,
                    R"json({"error":{"code":"Arrearage","type":"Arrearage","message":"Access denied, please make sure your account is in good standing (#overdue-payment)"}})json");
            }
            const JsonValue b = req.json();
            if (b.get("logprobs").asBool(false) && !b.get("enable_thinking").asBool(true)) {
                sawLogprobs.store(true);
                return MockHttpReply::json(200,
                    R"({"choices":[{"message":{"content":"1 Y N"},"logprobs":{"content":[{"token":"1","logprob":-0.05},{"token":"Y","logprob":-0.02},{"token":"N","logprob":-0.01}]}}],"usage":{"prompt_tokens":95}})");
            }
            return MockHttpReply::text(400, "unexpected");
        });

        HoverDecisionInput din;
        din.word = "Play";
        din.sentence = "They will play the finals tonight.";
        din.hasSentenceContext = true;
        din.targetLanguage = "Simplified Chinese";
        din.senses = { { "s0", "n.", "戏剧" }, { "s1", "v.", "参加比赛" } };
        const std::string blUrl = srv.baseUrl() + "/compatible-mode/v1/chat/completions";
        const HoverDecisionResult dOk = runHoverDecision(blUrl, "qwen4-35b-a3b", "sk-ws-test", din, 5000);
        EXPECT_TRUE(dOk.ok && sawLogprobs.load() && dOk.chosenSenseIndex == 1 && dOk.inSentence);

        srv.clearHistory();
        failArrearage.store(true);
        AppConfig blCfg;
        blCfg.ai.enabled = true;
        blCfg.ai.provider = "cloud_api";
        blCfg.ai.cloudEndpoint = blUrl;
        blCfg.ai.cloudModel = "qwen4-35b-a3b";
        blCfg.ai.cloudApiKey = "sk-ws-overdue";
        blCfg.ai.cloudFastPipeline = false;
        OcrHit h; h.found = true; h.word = "glyph"; h.sentence = "Add glyph."; h.hasSentenceContext = true;
        const AiExplainResult rArr = AiClient::explainAndTranslate(blCfg, h, {});
        EXPECT_TRUE(!rArr.ok && rArr.errorMessage.find("good standing") != std::string::npos);
        EXPECT_EQ(srv.requestCountForPath("/compatible-mode/v1/chat/completions"), static_cast<size_t>(1));
    }

    srv.stop();
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();
}
