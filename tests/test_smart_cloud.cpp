#include "test_harness.h"

#include "ai/ai_decision.h"
#include "ai/ai_internal.h"
#include "ai/ai_pipeline.h"
#include "audio/tts_cloud.h"
#include "common/config.h"
#include "common/json_lite.h"
#include "dict/phonetic_utils.h"
#include "platform/platform.h"
#include "ui/settings_presets.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;

namespace {

DictEntry makePolysemousDictEntry(const std::string& word) {
    DictEntry d;
    d.found = true;
    d.headword = word;
    d.queriedWord = word;
    d.phonetic = "pleɪ";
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

} // namespace

void testSmartCloudPipelineAndTts() {
    // 1. Config round-trip & TtsCloudConfig inheritance/auto-defaults
    {
        std::wstring cfgPath = tempTestDirW() + L"hoverdict_smart_cloud_cfg_test.json";
        AppConfig c1 = makeSmartGeminiConfig();
        c1.ttsProvider = "cloud";
        c1.ttsAccent = "uk";
        c1.ttsCloudModel = "gemini-3.8-flash-lite-tts";
        c1.ttsCloudVoice = "Puck";
        EXPECT_TRUE(saveConfig(cfgPath, c1));

        AppConfig c2;
        EXPECT_TRUE(loadConfig(cfgPath, c2));
        EXPECT_TRUE(c2.ai.cloudFastPipeline);
        EXPECT_EQ(c2.ai.cloudTranslateModel, std::string("gemini-3.6-flash"));
        EXPECT_EQ(c2.ai.cloudDecisionModel, std::string("gemini-decision-2"));
        EXPECT_EQ(c2.ai.effectiveTranslateModel(), std::string("gemini-3.6-flash"));
        EXPECT_EQ(c2.ttsProvider, std::string("cloud"));
        EXPECT_EQ(c2.ttsAccent, std::string("uk"));
        EXPECT_EQ(c2.ttsCloudModel, std::string("gemini-3.8-flash-lite-tts"));
        EXPECT_EQ(c2.ttsCloudVoice, std::string("Puck"));

        // Inherit endpoint & apiKey automatically when TTS overrides are blank
        c2.ttsCloudEndpoint.clear();
        c2.ttsCloudApiKey.clear();
        c2.ttsCloudModel.clear();
        TtsCloudConfig tc = TtsCloudConfig::fromAppConfig(c2);
        EXPECT_TRUE(tc.isUsable());
        EXPECT_EQ(tc.endpoint, c2.ai.cloudEndpoint);
        EXPECT_EQ(tc.apiKey, c2.ai.cloudApiKey);
        EXPECT_EQ(tc.model, std::string("gemini-3.8-flash-lite-tts"));
        EXPECT_EQ(tc.voice, std::string("Puck"));

        // OpenAI auto-defaults
        c2.ai.cloudEndpoint = "https://api.openai.com/v1/chat/completions";
        c2.ttsCloudVoice.clear();
        TtsCloudConfig tcOai = TtsCloudConfig::fromAppConfig(c2);
        EXPECT_EQ(tcOai.model, std::string("gpt-4o-mini-tts"));
        EXPECT_EQ(tcOai.voice, std::string("coral"));

        removeFileIfExistsW(cfgPath);
    }

    // 2. Gemini thinking-level negotiation (MINIMAL vs thinkingBudget=0 for 3.7/3.8/flash-latest vs LOW for 4/pro)
    {
        ai_detail::ChatCallRequest req;
        req.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        req.userText = "hello";
        req.maxTokens = 320;
        req.schema = ai_detail::AiJsonSchemaKind::None;

        req.model = "gemini-3.5-flash-lite";
        JsonValue p35 = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, false);
        EXPECT_EQ(p35.get("generationConfig").get("thinkingConfig").get("thinkingLevel").asString(), std::string("MINIMAL"));

        req.model = "gemini-3.6-flash";
        JsonValue p36 = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, false);
        EXPECT_EQ(p36.get("generationConfig").get("thinkingConfig").get("thinkingLevel").asString(), std::string("MINIMAL"));

        // Explicit downgrade preferLowThinking=true switches to LOW and protects maxOutputTokens >= 2048
        JsonValue p36Low = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, true);
        EXPECT_EQ(p36Low.get("generationConfig").get("thinkingConfig").get("thinkingLevel").asString(), std::string("LOW"));
        EXPECT_TRUE(p36Low.get("generationConfig").get("maxOutputTokens").asInt(0) >= 2048);

        // Gemini 3.7/3.8 Flash & flash-latest use thinkingBudget=0 by default (zero hidden thoughts / zero spikes),
        // and gracefully downgrade to thinkingLevel=LOW when preferLowThinking=true.
        for (const char* b0Model : { "gemini-3.7-flash", "gemini-3.8-flash", "gemini-flash-latest" }) {
            req.model = b0Model;
            JsonValue pb0 = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, false);
            EXPECT_EQ(pb0.get("generationConfig").get("thinkingConfig").get("thinkingBudget").asInt(-1), 0);
            JsonValue pLow = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, true);
            EXPECT_EQ(pLow.get("generationConfig").get("thinkingConfig").get("thinkingLevel").asString(), std::string("LOW"));
            EXPECT_TRUE(pLow.get("generationConfig").get("maxOutputTokens").asInt(0) >= 2048);
        }

        for (const char* lowModel : { "gemini-4-hydrogen", "gemini-3.8-pro" }) {
            req.model = lowModel;
            JsonValue pm = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, false);
            EXPECT_EQ(pm.get("generationConfig").get("thinkingConfig").get("thinkingLevel").asString(), std::string("LOW"));
            EXPECT_TRUE(pm.get("generationConfig").get("maxOutputTokens").asInt(0) >= 2048);
        }

        // Ping schema on mandatory-thinking models gets >= 512 tokens so hidden thoughts never starve {"ok":true}
        {
            ai_detail::ChatCallRequest pingReq = req;
            pingReq.maxTokens = 128;
            pingReq.schema = ai_detail::AiJsonSchemaKind::Ping;
            pingReq.model = "gemini-2.5-pro";
            JsonValue pGemPing = ai_detail::buildGeminiNativePayload(pingReq, false, false, false, 0, false);
            EXPECT_TRUE(pGemPing.get("generationConfig").get("maxOutputTokens").asInt(0) >= 512);

            pingReq.endpoint = "https://api.openai.com/v1/chat/completions";
            pingReq.model = "o3-mini";
            JsonValue pOaiPing = ai_detail::buildOpenAiCompatiblePayload(
                pingReq, ai_detail::CloudConnectorKind::OpenAiNative, false, false, false, nullptr, 0);
            EXPECT_TRUE(pOaiPing.get("max_completion_tokens").asInt(0) >= 512);
        }

        // FastHoverTranslate schema payload builds cleanly with propertyOrdering
        req.model = "gemini-3.6-flash";
        req.schema = ai_detail::AiJsonSchemaKind::FastHoverTranslate;
        JsonValue pFast = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, false);
        const auto& rs = pFast.get("generationConfig").get("responseSchema");
        EXPECT_TRUE(rs.isObject() && rs.get("properties").has("context_meaning") &&
                    rs.get("properties").has("translation") &&
                    rs.get("properties").has("highlight_in_translation"));

        // Slower cloud reasoning model classification for Phase-2 alignment routing
        EXPECT_TRUE(ai_detail::isSlowerCloudReasoningModel("gemini-3.8-flash"));
        EXPECT_TRUE(ai_detail::isSlowerCloudReasoningModel("gemini-4-hydrogen"));
        EXPECT_TRUE(ai_detail::isSlowerCloudReasoningModel("o3-mini"));
        EXPECT_TRUE(!ai_detail::isSlowerCloudReasoningModel("gemini-3.6-flash"));
        EXPECT_TRUE(!ai_detail::isSlowerCloudReasoningModel("gemini-3.5-flash-lite"));
        EXPECT_TRUE(!ai_detail::isSlowerCloudReasoningModel("gpt-4o-mini"));
    }

    // 3. Decisions API target detection, sense extraction, payload build & response parse
    {
        EXPECT_TRUE(isGeminiDecisionsTarget("https://generativelanguage.googleapis.com/v1beta", "gemini-decision-2"));
        EXPECT_TRUE(!isGeminiDecisionsTarget("https://generativelanguage.googleapis.com/v1beta", "gemini-3.5-flash-lite"));
        EXPECT_TRUE(!isGeminiDecisionsTarget("https://api.openai.com/v1/chat/completions", "gemini-decision-2"));
        EXPECT_EQ(buildGeminiDecisionsUrl("https://generativelanguage.googleapis.com/v1beta/models/foo:generateContent"),
                  std::string("https://generativelanguage.googleapis.com/v1beta/decisions"));

        DictEntry de = makePolysemousDictEntry("Play");
        auto senses = extractSenseCandidatesFromDict(de, "Simplified Chinese", 10);
        EXPECT_TRUE(senses.size() >= 4);
        EXPECT_EQ(senses[0].id, std::string("s0"));

        HoverDecisionInput din;
        din.word = "Play";
        din.targetLanguage = "Simplified Chinese";
        din.senses = senses;
        std::vector<uint8_t> fakeJpeg = { 0xFF, 0xD8, 0xFF, 0xE0 };
        din.jpegImage = &fakeJpeg;
        std::string payloadStr = buildGeminiHoverDecisionPayloadJson("gemini-decision-2", din);
        JsonValue pj;
        EXPECT_TRUE(JsonValue::parse(payloadStr, pj));
        EXPECT_EQ(pj.get("model").asString(), std::string("gemini-decision-2"));
        EXPECT_TRUE(pj.get("input").isArray() && pj.get("input").asArray().size() == 2);
        EXPECT_TRUE(pj.get("questions").get("sense").isObject());
        EXPECT_TRUE(pj.get("questions").get("in_sentence").isObject());
        EXPECT_TRUE(pj.get("questions").get("ocr_matches_pixels").isObject());

        const std::string fakeResp =
            R"({"answers":{"sense":{"type":"choice","choice":"s1","confidence":0.96},"in_sentence":{"type":"noul","noul":0.03,"confidence":0.97},"ocr_matches_pixels":{"type":"noul","noul":0.99,"confidence":0.99}},"usage":{"total_input_tokens":1350,"total_output_tokens":0}})";
        HoverDecisionResult dr;
        EXPECT_TRUE(parseGeminiHoverDecisionResponse(fakeResp, senses.size(), dr));
        EXPECT_TRUE(dr.ok);
        EXPECT_EQ(dr.chosenSenseIndex, 1);
        EXPECT_TRUE(dr.senseConfidence > 0.95);
        EXPECT_TRUE(dr.hasInSentence && !dr.inSentence);
        EXPECT_TRUE(dr.hasOcrMatchesPixels && dr.ocrMatchesPixels);
        EXPECT_EQ(dr.inputTokens, 1350);

        HoverDecisionResult badDr;
        EXPECT_TRUE(!parseGeminiHoverDecisionResponse("not-json", senses.size(), badDr));
    }

    // 4. Parallel Smart Cloud Pipeline state machine (deterministic concurrency, error & cancel tests)
    {
        AppConfig cfg = makeSmartGeminiConfig();
        DictEntry dict = makePolysemousDictEntry("resilient");
        dict.senses.clear();
        dict.senses.push_back({ "adj.", "有弹性的；能复原的", "elastic" });
        dict.senses.push_back({ "adj.", "坚韧的；能承受挫折的", "tough, enduring" });

        OcrHit sentHit;
        sentHit.found = true;
        sentHit.word = "resilient";
        sentHit.hasSentenceContext = true;
        sentHit.sentence = "She remained resilient despite the setback.";

        // Eligibility checks
        EXPECT_TRUE(shouldUseSmartCloudHoverPipeline(cfg, sentHit, &dict));
        AppConfig offCfg = cfg; offCfg.ai.cloudFastPipeline = false;
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(offCfg, sentHit, &dict));
        DictEntry missDict; missDict.found = false;
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, sentHit, &missDict));

        // 4a) Progressive Track A -> Partial UI -> Track B completes cleanly (0 fallback calls)
        {
            std::atomic<int> fallbackCalls{ 0 };
            std::vector<AiExplainResult> partials;
            SmartPipelineOps ops;
            ops.runDecision = [](const std::string&, const std::string&, const std::string&,
                                 const HoverDecisionInput&, int, const std::atomic<bool>*) {
                HoverDecisionResult r;
                r.ok = true; r.chosenSenseIndex = 1; r.senseConfidence = 0.94;
                r.hasInSentence = true; r.inSentence = true; r.inSentenceProb = 0.98;
                return r;
            };
            ops.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                      const std::string&, const std::string&, const std::string&,
                                      const ScreenContext*, int, const std::atomic<bool>*) {
                platform::sleepMs(40);
                LeanTranslateResult r;
                r.ok = true;
                r.translationMarked = "\xE5\xB0\xBD\xE7\xAE\xA1\xE9\x81\xAD\xE9\x81\x87\xE6\x8C\xAB\xE6\x8A\x98\xEF\xBC\x8C\xE5\xA5\xB9\xE4\xBE\x9D\xE7\x84\xB6\xE4\xBF\x9D\xE6\x8C\x81[[\xE5\x9D\x9A\xE9\x9F\xA7]]\xE3\x80\x82";
                return r;
            };
            ops.runFullExplain = [&](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                     const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                ++fallbackCalls;
                return AiExplainResult{};
            };

            auto out = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, nullptr,
                [&](AiExplainResult p) { partials.push_back(std::move(p)); }, &ops);
            EXPECT_TRUE(out.usedFastPipeline && !out.usedFallbackFullPass);
            EXPECT_TRUE(out.needsPhase2Align);
            EXPECT_TRUE(out.result.ok && !out.result.isPartial);
            EXPECT_EQ(fallbackCalls.load(), 0);
            EXPECT_EQ(partials.size(), static_cast<size_t>(1));
            EXPECT_TRUE(partials[0].isPartial && !partials[0].contextMeaning.empty());
            EXPECT_TRUE(!out.result.translation.text.empty() && !out.result.translation.highlights.empty());
        }

        // 4b) Standalone UI early exit: Track A says in_sentence=false -> cancels Track B immediately!
        {
            std::atomic<bool> trackBSawCancel{ false };
            SmartPipelineOps ops;
            ops.runDecision = [](const std::string&, const std::string&, const std::string&,
                                 const HoverDecisionInput&, int, const std::atomic<bool>*) {
                HoverDecisionResult r;
                r.ok = true; r.chosenSenseIndex = 0; r.senseConfidence = 0.95;
                r.hasInSentence = true; r.inSentence = false; r.inSentenceProb = 0.02;
                return r;
            };
            ops.runLeanTranslate = [&](const std::string&, const std::string&, const std::string&,
                                       const std::string&, const std::string&, const std::string&,
                                       const ScreenContext*, int, const std::atomic<bool>* c) {
                for (int i = 0; i < 40; ++i) {
                    if (c && c->load(std::memory_order_acquire)) { trackBSawCancel.store(true); break; }
                    platform::sleepMs(10);
                }
                return LeanTranslateResult{};
            };
            ops.runFullExplain = [](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                    const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                return AiExplainResult{};
            };

            auto out = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
            EXPECT_TRUE(out.usedFastPipeline && !out.usedFallbackFullPass && !out.needsPhase2Align);
            EXPECT_TRUE(out.result.ok && out.result.translation.text.empty());
            EXPECT_TRUE(trackBSawCancel.load());
        }

        // 4c) Track A fails (HTTP 500) -> Track B still delivers cleanly with zero error!
        {
            SmartPipelineOps ops;
            ops.runDecision = [](const std::string&, const std::string&, const std::string&,
                                 const HoverDecisionInput&, int, const std::atomic<bool>*) {
                HoverDecisionResult r; r.ok = false; r.error = "HTTP 500"; return r;
            };
            ops.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                      const std::string&, const std::string&, const std::string&,
                                      const ScreenContext*, int, const std::atomic<bool>*) {
                LeanTranslateResult r;
                r.ok = true;
                r.translationMarked = "\xE5\xA5\xB9\xE4\xBE\x9D\xE7\x84\xB6[[\xE5\x9D\x9A\xE9\x9F\xA7]]\xE3\x80\x82";
                return r;
            };
            ops.runFullExplain = [](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                    const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                return AiExplainResult{};
            };

            auto out = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
            EXPECT_TRUE(out.usedFastPipeline && !out.usedFallbackFullPass);
            EXPECT_TRUE(out.result.ok && !out.result.translation.text.empty());
            EXPECT_EQ(out.result.contextMeaning, std::string("\xE5\x9D\x9A\xE9\x9F\xA7"));
        }

        // 4d) Vision-attached lookup (markedRoiJpeg non-empty) bypasses Decision/Track B directly to single-pass VLM!
        {
            std::atomic<int> decCalls{ 0 }, transCalls{ 0 }, fallbackCalls{ 0 };
            SmartPipelineOps ops;
            ops.runDecision = [&](const std::string&, const std::string&, const std::string&,
                                  const HoverDecisionInput&, int, const std::atomic<bool>*) {
                ++decCalls;
                return HoverDecisionResult{};
            };
            ops.runLeanTranslate = [&](const std::string&, const std::string&, const std::string&,
                                       const std::string&, const std::string&, const std::string&,
                                       const ScreenContext*, int, const std::atomic<bool>*) {
                ++transCalls;
                return LeanTranslateResult{};
            };
            ops.runFullExplain = [&](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                     const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                ++fallbackCalls;
                AiExplainResult r; r.ok = true; r.word = "corrected"; r.contextMeaning = "fixed";
                return r;
            };

            auto out = runSmartCloudHoverPipeline(cfg, sentHit, { 0xFF, 0xD8 }, nullptr, &dict, nullptr, nullptr, &ops);
            EXPECT_TRUE(out.usedFallbackFullPass && out.result.ok);
            EXPECT_EQ(decCalls.load(), 0);
            EXPECT_EQ(transCalls.load(), 0);
            EXPECT_EQ(fallbackCalls.load(), 1);
            EXPECT_EQ(out.result.word, std::string("corrected"));
        }

        // 4e) Track B fails AND full fallback also fails -> preserves valid Track A partial sense cleanly!
        {
            SmartPipelineOps ops;
            ops.runDecision = [](const std::string&, const std::string&, const std::string&,
                                 const HoverDecisionInput&, int, const std::atomic<bool>*) {
                HoverDecisionResult r;
                r.ok = true; r.chosenSenseIndex = 1; r.senseConfidence = 0.91;
                r.hasInSentence = true; r.inSentence = true; r.inSentenceProb = 0.96;
                return r;
            };
            ops.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                      const std::string&, const std::string&, const std::string&,
                                      const ScreenContext*, int, const std::atomic<bool>*) {
                platform::sleepMs(30);
                LeanTranslateResult r; r.ok = false; r.error = "HTTP 429"; return r;
            };
            ops.runFullExplain = [](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                    const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                AiExplainResult r; r.ok = false; r.errorMessage = "HTTP 429"; return r;
            };

            auto out = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
            EXPECT_TRUE(out.result.ok && !out.result.isPartial);
            EXPECT_TRUE(!out.result.contextMeaning.empty());
        }

        // 4f) Cooperative parent cancellation stops both workers cleanly and returns Cancelled
        {
            std::atomic<bool> parentCancel{ false };
            SmartPipelineOps ops;
            ops.runDecision = [](const std::string&, const std::string&, const std::string&,
                                 const HoverDecisionInput&, int, const std::atomic<bool>* c) {
                for (int i = 0; i < 60 && !(c && c->load()); ++i) platform::sleepMs(10);
                HoverDecisionResult r; r.error = "Cancelled"; return r;
            };
            ops.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                      const std::string&, const std::string&, const std::string&,
                                      const ScreenContext*, int, const std::atomic<bool>* c) {
                for (int i = 0; i < 60 && !(c && c->load()); ++i) platform::sleepMs(10);
                LeanTranslateResult r; r.error = "Cancelled"; return r;
            };
            ops.runFullExplain = [](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                    const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                return AiExplainResult{};
            };

            std::thread killer([&]() { platform::sleepMs(35); parentCancel.store(true, std::memory_order_release); });
            auto out = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, &parentCancel, nullptr, &ops);
            killer.join();
            EXPECT_TRUE(!out.result.ok);
            EXPECT_EQ(out.result.errorMessage, std::string("Cancelled"));
        }

        // 4g) Fatal auth/connectivity errors or exhausted budget skip doomed runFullFallback,
        //     while recoverable Track B failures pass strictly remaining budget into runFullFallback.
        {
            std::atomic<int> fbCalls{ 0 };
            SmartPipelineOps fatalOps;
            fatalOps.runDecision = [](const std::string&, const std::string&, const std::string&,
                                      const HoverDecisionInput&, int, const std::atomic<bool>*) {
                HoverDecisionResult r; r.ok = false; r.error = "HTTP 401: Invalid API key"; return r;
            };
            fatalOps.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                           const std::string&, const std::string&, const std::string&,
                                           const ScreenContext*, int, const std::atomic<bool>*) {
                LeanTranslateResult r; r.ok = false; r.error = "HTTP 401: Invalid API key"; return r;
            };
            fatalOps.runFullExplain = [&](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                          const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                ++fbCalls;
                return AiExplainResult{};
            };
            auto fatalOut = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &fatalOps);
            EXPECT_TRUE(!fatalOut.result.ok);
            EXPECT_EQ(fbCalls.load(), 0);
            EXPECT_TRUE(fatalOut.result.errorMessage.find("401") != std::string::npos);

            int capturedFbTimeout = 0;
            AppConfig timedCfg = cfg;
            timedCfg.ai.timeoutMs = 8000;
            SmartPipelineOps remOps = fatalOps;
            remOps.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                         const std::string&, const std::string&, const std::string&,
                                         const ScreenContext*, int, const std::atomic<bool>*) {
                platform::sleepMs(60);
                LeanTranslateResult r; r.ok = false; r.error = "Empty translation from lean translator"; return r;
            };
            remOps.runFullExplain = [&](const AppConfig& fbC, const OcrHit&, const std::vector<uint8_t>&,
                                        const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                ++fbCalls;
                capturedFbTimeout = fbC.ai.timeoutMs;
                AiExplainResult r; r.ok = true; r.word = "resilient"; r.contextMeaning = "tough";
                return r;
            };
            auto remOut = runSmartCloudHoverPipeline(timedCfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &remOps);
            EXPECT_TRUE(remOut.result.ok && remOut.usedFallbackFullPass);
            EXPECT_EQ(fbCalls.load(), 1);
            EXPECT_TRUE(capturedFbTimeout > 0 && capturedFbTimeout < timedCfg.ai.timeoutMs);
        }
    }

    // 5. Cloud TTS base64, WAV container, Interactions payload, SSE extraction & disk cache hit
    {
        std::vector<uint8_t> pcm(960, 0); // 20ms @ 24kHz 16-bit mono
        for (size_t i = 0; i < pcm.size(); i += 2) {
            int16_t s = static_cast<int16_t>((i * 17) & 0x0FFF);
            pcm[i] = static_cast<uint8_t>(s & 0xFF);
            pcm[i + 1] = static_cast<uint8_t>((s >> 8) & 0xFF);
        }
        auto wav = buildWavFromPcm16Mono(pcm.data(), pcm.size(), 24000);
        uint32_t sr = 0; size_t off = 0, sz = 0;
        EXPECT_TRUE(parseWavPcm16Mono(wav, sr, off, sz));
        EXPECT_EQ(sr, 24000u);
        EXPECT_EQ(sz, pcm.size());

        std::string b64 = base64Encode(pcm.data(), pcm.size());
        std::vector<uint8_t> dec;
        EXPECT_TRUE(base64Decode(b64, dec));
        EXPECT_EQ(dec.size(), pcm.size());
        EXPECT_TRUE(dec == pcm);
        EXPECT_TRUE(!base64Decode("!!!not_base64!!!", dec));

        // Interactions SSE audio chunk extraction
        std::string sseLine = "data: {\"delta\":{\"type\":\"audio\",\"mime_type\":\"audio/l16;rate=24000\",\"data\":\"" + b64 + "\"}}";
        std::vector<uint8_t> chunkOut;
        uint32_t chunkSr = 16000;
        bool isWav = true;
        EXPECT_TRUE(extractGeminiTtsAudioFromSseLine(sseLine, chunkOut, chunkSr, isWav));
        EXPECT_EQ(chunkSr, 24000u);
        EXPECT_TRUE(!isWav);
        EXPECT_EQ(chunkOut.size(), pcm.size());

        // Accent style annotation included for English, omitted for Chinese/Turkish
        TtsCloudConfig tcfg;
        tcfg.enabled = true;
        tcfg.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        tcfg.model = "gemini-3.8-flash-lite-tts";
        tcfg.apiKey = "test-key";
        tcfg.voice = "Kore";
        tcfg.accent = "uk";
        std::string enPayload = buildGeminiInteractionsTtsPayloadJson(tcfg, "resilient", true);
        EXPECT_TRUE(enPayload.find("British English") != std::string::npos);
        std::string zhPayload = buildGeminiInteractionsTtsPayloadJson(tcfg, "\xE8\x8B\xB6\xE7\x84\xB6\xE7\x96\xB2\xE5\xBD\xB9", true);
        EXPECT_TRUE(zhPayload.find("British English") == std::string::npos);

        // Disk cache hit avoids network completely
        std::string testCacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_tts_cache_test");
        std::error_code ec;
        std::filesystem::remove_all(fsPathFromUtf8(testCacheDir), ec);
        std::string key = computeTtsCacheKey(tcfg, "resilient");
        EXPECT_TRUE(writeCachedTtsWav(testCacheDir, key, wav));

        size_t streamedBytes = 0;
        TtsStreamResult hitRes = synthesizeCloudTtsStream(
            tcfg, "resilient",
            [&](const uint8_t*, size_t len, uint32_t rate) {
                streamedBytes += len;
                return rate == 24000u;
            },
            nullptr, testCacheDir);
        EXPECT_TRUE(hitRes.ok && hitRes.fromCache);
        EXPECT_EQ(streamedBytes, pcm.size());
        std::filesystem::remove_all(fsPathFromUtf8(testCacheDir), ec);
    }

    // 5b. General invariants: dict stub detection, target-language isolation, fast-pipeline boundary, preposition recovery, chat-speaker rules
    {
        // (a) Target-language isolation: Chinese target must not mix English enSenses when Chinese sense exists
        DictEntry scrDict;
        scrDict.found = true;
        scrDict.headword = "screenshots";
        scrDict.phonetic = "'skriːnʃɒts";
        scrDict.senses.push_back({ "n.", "\xE5\xB1\x8F\xE5\xB9\x95\xE6\x88\xAA\xE5\x9B\xBE", "plural of screenshot" });
        scrDict.enSenses.push_back({ "n.", "", "plural of screenshot" });
        auto zhSenses = extractSenseCandidatesFromDict(scrDict, "Simplified Chinese", 8);
        EXPECT_EQ(zhSenses.size(), 1u);
        EXPECT_EQ(zhSenses[0].gloss, std::string("\xE5\xB1\x8F\xE5\xB9\x95\xE6\x88\xAA\xE5\x9B\xBE"));

        // Dictionary layer detects both Chinese & English pure inflection stubs cleanly (while preserving real glosses)
        DictEntry zhStub;
        zhStub.found = true; zhStub.headword = "screenshots";
        zhStub.senses.push_back({ "n.", "screenshot\xE7\x9A\x84\xE5\xA4\x8D\xE6\x95\xB0", "" });
        EXPECT_TRUE(isPureInflectionStubEntry(zhStub));

        DictEntry enStub;
        enStub.found = true; enStub.headword = "screenshots";
        enStub.senses.push_back({ "n.", "", "plural of screenshot" });
        EXPECT_TRUE(isPureInflectionStubEntry(enStub));

        DictEntry richEntry;
        richEntry.found = true; richEntry.headword = "screenshots";
        richEntry.senses.push_back({ "n.", "\xE5\xB1\x8F\xE5\xB9\x95\xE6\x88\xAA\xE5\x9B\xBE(screenshot\xE7\x9A\x84\xE5\x90\x8D\xE8\xAF\x8D\xE5\xA4\x8D\xE6\x95\xB0)", "" });
        EXPECT_TRUE(!isPureInflectionStubEntry(richEntry));

        // (b) Clean general boundary for Smart Multi-API Pipeline:
        //     ONLY clean text-only prose with complete offline dict (no vision image, no missing sentence, no dict gaps)
        AppConfig cfg;
        cfg.targetLanguage = "Simplified Chinese";
        cfg.ai.provider = "cloud_api";
        cfg.ai.enabled = true;
        cfg.ai.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
        cfg.ai.cloudModel = "gemini-3.6-flash";
        cfg.ai.cloudFastPipeline = true;
        cfg.ai.cloudTranslateModel = "gemini-3.6-flash";
        cfg.ai.cloudDecisionModel = "gemini-decision-2";

        OcrHit cleanHit;
        cleanHit.found = true;
        cleanHit.word = "screenshots";
        cleanHit.sentence = "Inspect the Settings screenshots carefully.";
        cleanHit.hasSentenceContext = true;

        OcrHit noSentHit = cleanHit;
        noSentHit.sentence.clear();
        noSentHit.hasSentenceContext = false;

        DictEntry missingPhon = scrDict;
        missingPhon.phonetic.clear();

        EXPECT_TRUE(shouldUseSmartCloudHoverPipeline(cfg, cleanHit, &scrDict, /*hasVisionImage=*/false));
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, cleanHit, &scrDict, /*hasVisionImage=*/true));
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, noSentHit, &scrDict, /*hasVisionImage=*/false));
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, cleanHit, &zhStub, /*hasVisionImage=*/false));
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, cleanHit, &enStub, /*hasVisionImage=*/false));
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, cleanHit, &missingPhon, /*hasVisionImage=*/false));

        // Broken/unbalanced OCR sentence automatically bypasses Smart text-only fast path & escalates to Vision
        OcrHit brokenSentHit = cleanHit;
        brokenSentHit.sentence = "Slightly relaxed lower line-height clustering ratio ( o.";
        ScreenContext normalWinCtx;
        normalWinCtx.surfaceKind = "window";
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, brokenSentHit, &scrDict, /*hasVisionImage=*/false));
        EXPECT_TRUE(shouldAttachVisionForCloudLookup(brokenSentHit, true, normalWinCtx));
        EXPECT_TRUE(!shouldAttachVisionForCloudLookup(cleanHit, true, normalWinCtx));

        // (c) Deterministic spatial/temporal preposition recovery ("during" -> "在")
        HighlightedText sent;
        sent.text = "Confucianism deeply shaped Japanese political institutions across major cities during the Edo period.";
        HighlightedText tr;
        tr.text = "\xE5\x84\x92\xE5\xAE\xB6\xE6\x80\x9D\xE6\x83\xB3\xE5\x9C\xA8\xE6\xB1\x9F\xE6\x88\xB7\xE6\x97\xB6\xE6\x9C\x9F\xE6\xB7\xB1\xE5\x88\xBB\xE5\xA1\x91\xE9\x80\xA0\xE4\xBA\x86\xE5\x90\x84\xE5\xA4\xA7\xE5\x9F\x8E\xE5\xB8\x82\xE7\x9A\x84\xE6\x97\xA5\xE6\x9C\xAC\xE6\x94\xBF\xE6\xB2\xBB\xE4\xBD\x93\xE5\x88\xB6\xE3\x80\x82";
        std::vector<std::pair<std::string, std::string>> llmNoPrep = {
            { "Confucianism", "\xE5\x84\x92\xE5\xAE\xB6\xE6\x80\x9D\xE6\x83\xB3" },
            { "deeply", "\xE6\xB7\xB1\xE5\x88\xBB" },
            { "shaped", "\xE5\xA1\x91\xE9\x80\xA0\xE4\xBA\x86" },
            { "Japanese", "\xE6\x97\xA5\xE6\x9C\xAC" },
            { "political", "\xE6\x94\xBF\xE6\xB2\xBB" },
            { "institutions", "\xE4\xBD\x93\xE5\x88\xB6" },
            { "major", "\xE5\x90\x84\xE5\xA4\xA7" },
            { "cities", "\xE5\x9F\x8E\xE5\xB8\x82" },
            { "the", "\xE7\x9A\x84" },
            { "Edo", "\xE6\xB1\x9F\xE6\x88\xB7" },
            { "period", "\xE6\x97\xB6\xE6\x9C\x9F" }
        };
        auto resolved = resolveWordAlignments(sent, tr, llmNoPrep);
        bool recoveredDuring = false;
        for (const auto& a : resolved) {
            if (a.sourceSpans.size() == 1 && a.translationSpans.size() == 1) {
                std::string s = sent.text.substr(a.sourceSpans[0].start, a.sourceSpans[0].length);
                std::string t = tr.text.substr(a.translationSpans[0].start, a.translationSpans[0].length);
                if (s == "during" && t == "\xE5\x9C\xA8") recoveredDuring = true;
            }
        }
        EXPECT_TRUE(recoveredDuring);

        // (d) Live-chat speaker nickname stripping rule included in both Vision and Text prompts,
        //     and deferred-alignment fast prompt omits inline alignments cleanly.
        EXPECT_TRUE(ai_detail::buildSentenceCleanupPromptRule(true).find("CHAT / LIVE-STREAM SPEAKER STRIPPING") != std::string::npos);
        EXPECT_TRUE(ai_detail::buildSentenceCleanupPromptRule(false).find("CHAT / LIVE-STREAM SPEAKER STRIPPING") != std::string::npos);
        std::string fastEx = ai_detail::buildPromptExamplesForHover("Simplified Chinese", false);
        std::string fastVisSys = ai_detail::buildCloudHoverSystemPrompt(
            "Simplified Chinese", true, "hint", "dictRule", fastEx, false);
        std::string fullVisSys = ai_detail::buildCloudHoverSystemPrompt(
            "Simplified Chinese", true, "hint", "dictRule", ai_detail::buildPromptExamplesForHover("Simplified Chinese", true), true);
        EXPECT_TRUE(fastVisSys.find("alignments") == std::string::npos);
        EXPECT_TRUE(fullVisSys.find("alignments") != std::string::npos);
        EXPECT_TRUE(fastVisSys.size() + 600 < fullVisSys.size());

        // (e) Cloud/External presets fill model fields ONLY when blank (never overwrite user-configured models)
        const auto& cPre = settings_ui::cloudPresets();
        AiConfig existing;
        existing.cloudModel = "gemini-3.6-flash";
        existing.cloudTranslateModel = "gemini-3.8-flash";
        existing.cloudDecisionModel.clear();
        settings_ui::applyCloudPreset(existing, cPre[1]); // Gemini preset
        EXPECT_EQ(existing.cloudEndpoint, std::string("https://generativelanguage.googleapis.com/v1beta"));
        EXPECT_EQ(existing.cloudModel, std::string("gemini-3.6-flash"));
        EXPECT_EQ(existing.cloudTranslateModel, std::string("gemini-3.8-flash"));
        EXPECT_EQ(existing.cloudDecisionModel, std::string("gemini-decision-2"));
        EXPECT_TRUE(existing.cloudFastPipeline);

        AiConfig blank;
        blank.cloudModel.clear();
        settings_ui::applyCloudPreset(blank, cPre[1]);
        EXPECT_EQ(blank.cloudModel, std::string("gemini-3.5-flash-lite"));
        EXPECT_EQ(blank.cloudTranslateModel, std::string("gemini-3.6-flash"));
        EXPECT_EQ(blank.cloudDecisionModel, std::string("gemini-decision-2"));

        // (f) Progressive streaming hover JSON partial extraction (word + meaning ready before sentence completes)
        {
            AiExplainResult p;
            // Incomplete prefix before "in_sentence" -> false
            EXPECT_TRUE(!ai_detail::tryExtractPartialStreamingHoverJson(
                "{\"word\":\"\xEC\x82\xAC\xEC\x8B\xA0\",\"typo_of\":\"\",\"phonetic\":\"sasin\",\"lemma\":\"\",\"dict_def\":\"n. \xE6\xAD\xBB\xE7\xA5\x9E\",\"context_meaning\":\"\xE6\xAD\xBB",
                "", p));

            // "in_sentence" inside string value must NOT trigger premature cut
            EXPECT_TRUE(!ai_detail::tryExtractPartialStreamingHoverJson(
                "{\"word\":\"flag\",\"typo_of\":\"\",\"phonetic\":\"fl\xC3\xA6g\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"field \\\"in_sentence\\\" flag",
                "flag", p));

            // Non-empty typo_of suppresses partial emission so typo resolution runs on final pass
            EXPECT_TRUE(!ai_detail::tryExtractPartialStreamingHoverJson(
                "{\"word\":\"Justice\",\"typo_of\":\"Juestic\",\"phonetic\":\"d\xCA\x92\xCA\x8Cst\xC9\xAAs\",\"lemma\":\"\",\"dict_def\":\"n. \xE6\xAD\xA3\xE4\xB9\x89\",\"context_meaning\":\"\xE6\xAD\xA3\xE4\xB9\x89\",\"in_sentence\":tr",
                "Juestic", p));

            // Valid early prefix as top-level "in_sentence" starts streaming -> extracts clean partial result!
            AiExplainResult okPart;
            EXPECT_TRUE(ai_detail::tryExtractPartialStreamingHoverJson(
                "{\"word\":\"\xEC\x82\xAC\xEC\x8B\xA0\",\"typo_of\":\"\",\"phonetic\":\"sasin\",\"lemma\":\"\",\"dict_def\":\"n. \xE6\xAD\xBB\xE7\xA5\x9E\",\"context_meaning\":\"\xE6\xAD\xBB\xE7\xA5\x9E\xEF\xBC\x88\xE6\xB8\xB8\xE6\x88\x8F\xE8\xA7\x92\xE8\x89\xB2\xEF\xBC\x89\",\"in_sentence\":true,\"sentence\":\"\xEA\xB7\xBC\xEB\x8D\xB0",
                "", okPart));
            EXPECT_TRUE(okPart.ok && okPart.isPartial);
            EXPECT_EQ(okPart.word, std::string("\xEC\x82\xAC\xEC\x8B\xA0"));
            EXPECT_EQ(okPart.phonetic, std::string("sasin"));
            EXPECT_TRUE(okPart.dictDef.find("\xE6\xAD\xBB\xE7\xA5\x9E") != std::string::npos);
            EXPECT_TRUE(okPart.contextMeaning.find("\xE6\xB8\xB8\xE6\x88\x8F\xE8\xA7\x92\xE8\x89\xB2") != std::string::npos);
            EXPECT_TRUE(okPart.sentence.text.empty() && okPart.translation.text.empty());
        }

        // (g) SseDeltaExtractor captures GeminiNative usageMetadata (incl. IMAGE tokens) and finishReason/truncated
        {
            ai_detail::SseDeltaExtractor ext(ai_detail::CloudConnectorKind::GeminiNative);
            std::string streamed;
            const std::string sse =
                "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"{\\\"word\\\":\\\"hi\\\"\"}]}}]}\n"
                "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"}\"}]},\"finishReason\":\"MAX_TOKENS\"}],\"usageMetadata\":{\"promptTokenCount\":1320,\"candidatesTokenCount\":85,\"promptTokensDetails\":[{\"modality\":\"TEXT\",\"tokenCount\":780},{\"modality\":\"IMAGE\",\"tokenCount\":540}]}}\n";
            ext.feed(sse.data(), sse.size(), [&](const std::string& d) { streamed += d; });
            ext.finish([&](const std::string& d) { streamed += d; });
            EXPECT_EQ(streamed, std::string("{\"word\":\"hi\"}"));
            EXPECT_EQ(ext.finishReason(), std::string("MAX_TOKENS"));
            EXPECT_TRUE(ext.truncated());
            EXPECT_TRUE(ext.usageSummary().find("in=1320") != std::string::npos);
            EXPECT_TRUE(ext.usageSummary().find("img=540") != std::string::npos);
            EXPECT_TRUE(ext.usageSummary().find("out=85") != std::string::npos);
        }

        // (h) Truncation / incomplete-translation guard (exact 'shattered' regression) & FastHoverTranslate partial streaming
        {
            const std::string shatteredSrc =
                "Readers who live in academic PDFs know the frustration: traditional text-layer and accessibility pickers constantly pull mojibake, broken ligatures, shattered characters, or mangled math tokens out of LaTeX papers and two-column layouts.";
            // Half-cut 10-token translation must be rejected
            EXPECT_TRUE(looksLikeIncompleteSentenceTranslation(
                shatteredSrc, "\xE5\xB8\xB8\xE5\xB9\xB4\xE9\x98\x85\xE8\xAF\xBB\xE5\xAD\xA6\xE6\x9C\xAF PDF \xE7\x9A\x84\xE8\xAF\xBB\xE8\x80\x85\xE9\x83\xBD\xE6\xB7\xB1\xE7\x9F\xA5", false));
            // Complete Chinese translation must pass
            EXPECT_TRUE(!looksLikeIncompleteSentenceTranslation(
                shatteredSrc,
                "\xE5\xB8\xB8\xE5\xB9\xB4\xE6\xB3\xA1\xE5\x9C\xA8\xE5\xAD\xA6\xE6\x9C\xAF PDF \xE9\x87\x8C\xE7\x9A\x84\xE8\xAF\xBB\xE8\x80\x85\xE9\x83\xBD\xE7\x9F\xA5\xE9\x81\x93\xE8\xBF\x99\xE7\xA7\x8D\xE6\x97\xA0\xE5\xA5\x88\xEF\xBC\x9A\xE4\xBC\xA0\xE7\xBB\x9F\xE7\x9A\x84\xE6\x96\x87\xE6\x9C\xAC\xE5\xB1\x82\xE4\xB8\x8E\xE6\x97\xA0\xE9\x9A\x9C\xE7\xA2\x8D\xE9\x80\x89\xE5\x8F\x96\xE5\xB7\xA5\xE5\x85\xB7\xE6\x80\xBB\xE6\x98\xAF\xE4\xBC\x9A\xE4\xBB\x8E LaTeX \xE8\xAE\xBA\xE6\x96\x87\xE5\x92\x8C\xE5\x8F\x8C\xE6\xA0\x8F\xE6\x8E\x92\xE7\x89\x88\xE4\xB8\xAD\xE6\x8A\x93\xE5\x8F\x96\xE5\x88\xB0\xE4\xB9\xB1\xE7\xA0\x81\xE3\x80\x81\xE6\x96\xAD\xE8\xA3\x82\xE7\x9A\x84\xE8\xBF\x9E\xE5\xAD\x97\xE3\x80\x81\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84\xE5\xAD\x97\xE7\xAC\xA6\xE6\x88\x96\xE6\x8D\x9F\xE5\x9D\x8F\xE7\x9A\x84\xE6\x95\xB0\xE5\xAD\xA6\xE7\xAC\xA6\xE5\x8F\xB7\xE3\x80\x82",
                true));
            // Short sentence never false-positives
            EXPECT_TRUE(!looksLikeIncompleteSentenceTranslation("She remained resilient.", "\xE5\xA5\xB9\xE4\xBE\x9D\xE7\x84\xB6\xE5\x9D\x9A\xE9\x9F\xA7\xE3\x80\x82", true));

            // Streaming partial context_meaning extraction from FastHoverTranslate JSON
            std::string earlyCtx;
            EXPECT_TRUE(!ai_detail::tryExtractPartialFastTranslateJson("{\"context_meaning\":\"\xE7\xA0\xB4\xE7\xA2\x8E", earlyCtx));
            EXPECT_TRUE(!ai_detail::tryExtractPartialFastTranslateJson("{\"context_meaning\":\"field \\\"translation\\\" note", earlyCtx));
            EXPECT_TRUE(ai_detail::tryExtractPartialFastTranslateJson(
                "{\"context_meaning\":\"\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84\xEF\xBC\x88\xE6\x8C\x87\xE6\x96\xAD\xE8\xA3\x82\xE7\x9A\x84\xE5\xAD\x97\xE7\xAC\xA6\xEF\xBC\x89\",\"translation\":\"\xE5\xB8\xB8\xE5\xB9\xB4", earlyCtx));
            EXPECT_EQ(earlyCtx, std::string("\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84\xEF\xBC\x88\xE6\x8C\x87\xE6\x96\xAD\xE8\xA3\x82\xE7\x9A\x84\xE5\xAD\x97\xE7\xAC\xA6\xEF\xBC\x89"));

            // Decision POS normalization (raw ECDICT "a." -> "adj.") & Track B rich context_meaning priority
            SenseCandidate rawAdj{ "s0", "a.", "\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84" };
            EXPECT_EQ(formatChosenSenseMeaning(rawAdj), std::string("adj. \xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84"));

            AppConfig pCfg = makeSmartGeminiConfig();
            DictEntry shatDict;
            shatDict.found = true; shatDict.headword = "shattered"; shatDict.phonetic = "\xCB\x88\xCA\x83\xC3\xA6t\xC9\x99" "d";
            shatDict.senses.push_back({ "a.", "\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84", "broken into pieces" });
            OcrHit shatHit;
            shatHit.found = true; shatHit.word = "shattered"; shatHit.hasSentenceContext = true; shatHit.sentence = shatteredSrc;

            SmartPipelineOps richOps;
            richOps.runDecision = [](const std::string&, const std::string&, const std::string&,
                                     const HoverDecisionInput&, int, const std::atomic<bool>*) {
                HoverDecisionResult r;
                r.ok = true; r.chosenSenseIndex = 0; r.senseConfidence = 0.95;
                r.hasInSentence = true; r.inSentence = true; r.inSentenceProb = 0.34; // Low noisy score on long prose must NOT kill Track B
                return r;
            };
            richOps.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                          const std::string&, const std::string&, const std::string&,
                                          const ScreenContext*, int, const std::atomic<bool>*) {
                LeanTranslateResult r;
                r.ok = true;
                r.contextMeaning = "\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84\xEF\xBC\x88\xE6\x8C\x87\xE6\x96\xAD\xE8\xA3\x82\xE7\x9A\x84\xE5\xAD\x97\xE7\xAC\xA6\xEF\xBC\x89";
                r.translationMarked = "\xE4\xBC\xA0\xE7\xBB\x9F\xE5\xB7\xA5\xE5\x85\xB7\xE6\x80\xBB\xE6\x98\xAF\xE6\x8A\x93\xE5\x8F\x96\xE5\x88\xB0[[\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84]]\xE5\xAD\x97\xE7\xAC\xA6\xE3\x80\x82";
                r.highlightInTranslation = "\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84";
                return r;
            };
            richOps.runFullExplain = [](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                        const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                return AiExplainResult{};
            };
            auto richOut = runSmartCloudHoverPipeline(pCfg, shatHit, {}, nullptr, &shatDict, nullptr, nullptr, &richOps);
            EXPECT_TRUE(richOut.usedFastPipeline && richOut.result.ok);
            EXPECT_EQ(richOut.result.contextMeaning, std::string("\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84\xEF\xBC\x88\xE6\x8C\x87\xE6\x96\xAD\xE8\xA3\x82\xE7\x9A\x84\xE5\xAD\x97\xE7\xAC\xA6\xEF\xBC\x89"));
            EXPECT_TRUE(!richOut.result.translation.highlights.empty());
        }
    }

    // 6. Optional opt-in live Gemini end-to-end smoke test (disabled by default in CI/ctest).
    auto readEnvFlag = [](const char* name) -> std::string {
#ifdef _WIN32
        char* buf = nullptr;
        size_t len = 0;
        if (_dupenv_s(&buf, &len, name) == 0 && buf) {
            std::string v(buf);
            free(buf);
            return v;
        }
        return {};
#else
        const char* v = std::getenv(name);
        return v ? std::string(v) : std::string{};
#endif
    };
    if (readEnvFlag("HOVERDICT_LIVE_GEMINI_SMOKE") == "1") {
        std::filesystem::path cfgPath = std::filesystem::current_path() / "release" / "config.json";
        if (!std::filesystem::exists(cfgPath)) {
            cfgPath = std::filesystem::current_path().parent_path() / "release" / "config.json";
        }
        AppConfig liveCfg;
        EXPECT_TRUE(loadConfigUtf8(pathToUtf8(cfgPath), liveCfg));
        EXPECT_TRUE(!liveCfg.ai.cloudApiKey.empty());
        liveCfg.ai.provider = "cloud_api";
        liveCfg.ai.enabled = true;
        liveCfg.ai.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
        liveCfg.ai.cloudModel = "gemini-3.6-flash";
        liveCfg.ai.cloudFastPipeline = true;
        liveCfg.ai.cloudTranslateModel = "gemini-3.6-flash";
        liveCfg.ai.cloudDecisionModel = "gemini-decision-2";
        liveCfg.targetLanguage = "Simplified Chinese";

        // 6a) Decision connection probe
        {
            std::string msg;
            bool ok = testDecisionConnection(liveCfg.ai.cloudEndpoint, liveCfg.ai.cloudDecisionModel,
                                             liveCfg.ai.cloudApiKey, msg, nullptr, 10000);
            std::cout << "[LIVE] Decision probe (" << liveCfg.ai.cloudDecisionModel << "): ok=" << ok
                      << " msg=" << msg << "\n";
            EXPECT_TRUE(ok);
        }

        // 6b) Gemini 3.8 thinkingBudget=0 probe + real 'shattered' Smart Pipeline end-to-end regression test
        {
            std::string msg;
            bool ok = AiClient::testConnection(liveCfg.ai.cloudEndpoint, "gemini-3.8-flash",
                                               liveCfg.ai.cloudApiKey, msg, nullptr, 15000);
            std::cout << "[LIVE] Gemini 3.8 probe (budget=0): ok=" << ok << " msg=" << msg << "\n";
            EXPECT_TRUE(ok);

            AppConfig cfg38 = liveCfg;
            cfg38.ai.cloudTranslateModel = "gemini-3.8-flash";
            DictEntry shatDict;
            shatDict.found = true; shatDict.headword = "shattered"; shatDict.phonetic = "\xCB\x88\xCA\x83\xC3\xA6t\xC9\x99" "d";
            shatDict.senses.push_back({ "a.", "\xE6\x9E\x81\xE5\xBA\xA6\xE7\x96\xB2\xE5\x8A\xB3\xE7\x9A\x84", "exhausted" });
            shatDict.senses.push_back({ "a.", "\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84", "broken into pieces" });
            OcrHit shatHit;
            shatHit.found = true; shatHit.word = "shattered"; shatHit.hasSentenceContext = true;
            shatHit.sentence = "Readers who live in academic PDFs know the frustration: traditional text-layer and accessibility pickers constantly pull mojibake, broken ligatures, shattered characters, or mangled math tokens out of LaTeX papers and two-column layouts.";
            ScreenContext sctx;
            sctx.windowTitle = "zhangcx93/HoverDict - Google Chrome";
            auto shatOut = runSmartCloudHoverPipeline(cfg38, shatHit, {}, &sctx, &shatDict, nullptr, nullptr);
            std::cout << "[LIVE] Smart Multi-API ('shattered' on 3.8-flash): ok=" << shatOut.result.ok
                      << " ms=" << static_cast<int>(shatOut.result.elapsedMs)
                      << " meaning='" << shatOut.result.contextMeaning
                      << "' tr='" << shatOut.result.translation.text
                      << "' hl=" << shatOut.result.translation.highlights.size() << "\n";
            EXPECT_TRUE(shatOut.result.ok);
            EXPECT_TRUE(!shatOut.result.contextMeaning.empty());
            EXPECT_TRUE(!looksLikeIncompleteSentenceTranslation(shatHit.sentence, shatOut.result.translation.text,
                                                                !shatOut.result.translation.highlights.empty()));
            EXPECT_TRUE(!shatOut.result.translation.highlights.empty());
        }

        // 6c) Parallel Multi-API hover lookup on polysemous word in context
        {
            DictEntry bankDict;
            bankDict.found = true;
            bankDict.headword = "bank";
            bankDict.queriedWord = "bank";
            bankDict.phonetic = "b\xC3\xA6\xC5\x8Bk";
            bankDict.senses.push_back({ "n.", "银行；金融机构", "financial institution" });
            bankDict.senses.push_back({ "n.", "河岸；堤岸", "sloping land beside a river" });
            bankDict.senses.push_back({ "v.", "倾斜转弯；存款", "tilt an aircraft; deposit money" });

            OcrHit hit;
            hit.found = true;
            hit.word = "bank";
            hit.sentence = "The river burst its bank after heavy rain.";
            hit.hasSentenceContext = true;
            ScreenContext vctx;
            vctx.windowTitle = "BBC News - Chrome";

            auto t0 = std::chrono::steady_clock::now();
            double partialMs = -1.0;
            std::string partialMeaning;
            auto out = runSmartCloudHoverPipeline(
                liveCfg, hit, {}, &vctx, &bankDict, nullptr,
                [&](const AiExplainResult& partial) {
                    if (partialMs < 0.0) {
                        partialMs = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
                        partialMeaning = partial.contextMeaning;
                    }
                });
            double totalMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
            std::cout << "[LIVE] Smart Multi-API ('bank'): ok=" << out.result.ok
                      << " partialMs=" << static_cast<int>(partialMs)
                      << " totalMs=" << static_cast<int>(totalMs)
                      << " meaning='" << out.result.contextMeaning
                      << "' tr='" << out.result.translation.text
                      << "' hl=" << out.result.translation.highlights.size()
                      << " needsPhase2Align=" << out.needsPhase2Align << "\n";
            EXPECT_TRUE(out.result.ok);
            EXPECT_TRUE(out.usedFastPipeline);
            EXPECT_TRUE(!out.usedFallbackFullPass);
            EXPECT_TRUE(!out.result.isPartial);
            EXPECT_TRUE(!out.result.contextMeaning.empty());
            EXPECT_TRUE(!out.result.translation.text.empty());
            EXPECT_TRUE(out.needsPhase2Align);
            EXPECT_TRUE(partialMs > 0.0 && partialMs < totalMs);
        }

        // 6d) Streaming Cloud Neural TTS + LRU disk cache verification
        {
            TtsCloudConfig tcfg;
            tcfg.enabled = true;
            tcfg.endpoint = liveCfg.ai.cloudEndpoint;
            tcfg.model = "gemini-3.8-flash-lite-tts";
            tcfg.apiKey = liveCfg.ai.cloudApiKey;
            tcfg.voice = "Kore";
            tcfg.accent = "uk";

            std::string cacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_live_tts_smoke");
            std::error_code ec;
            std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);

            auto t0 = std::chrono::steady_clock::now();
            double ttfaMs = -1.0;
            size_t chunkCount = 0;
            size_t totalBytes = 0;
            uint32_t sampleRate = 0;
            TtsStreamResult r1 = synthesizeCloudTtsStream(
                tcfg, "resilient",
                [&](const uint8_t*, size_t len, uint32_t sr) {
                    if (ttfaMs < 0.0) {
                        ttfaMs = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
                    }
                    ++chunkCount;
                    totalBytes += len;
                    sampleRate = sr;
                    return true;
                },
                nullptr, cacheDir);
            double tot1Ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();

            auto t1 = std::chrono::steady_clock::now();
            size_t cachedBytes = 0;
            TtsStreamResult r2 = synthesizeCloudTtsStream(
                tcfg, "resilient",
                [&](const uint8_t*, size_t len, uint32_t) { cachedBytes += len; return true; },
                nullptr, cacheDir);
            double tot2Ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t1).count();

            std::cout << "[LIVE] Cloud TTS ('resilient' UK): ok=" << r1.ok
                      << " ttfaMs=" << static_cast<int>(ttfaMs)
                      << " totalMs=" << static_cast<int>(tot1Ms)
                      << " chunks=" << chunkCount
                      << " bytes=" << totalBytes
                      << " sr=" << sampleRate
                      << " | cacheHit=" << r2.fromCache
                      << " cacheMs=" << static_cast<int>(tot2Ms)
                      << " cacheBytes=" << cachedBytes
                      << (r1.ok ? "" : (" err=" + r1.error)) << "\n";
            EXPECT_TRUE(r1.ok);
            EXPECT_TRUE(!r1.fromCache);
            EXPECT_TRUE(totalBytes > 4000);
            EXPECT_EQ(sampleRate, 24000u);
            EXPECT_TRUE(r2.ok && r2.fromCache);
            EXPECT_EQ(cachedBytes, totalBytes);
            std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
        }

        // 6e) Streaming Cloud Vision hover (deferAlignments=true + onPartialResult progressive callback)
        if (std::string jpegPath = readEnvFlag("HOVERDICT_LIVE_VISION_JPEG"); !jpegPath.empty()) {
            std::ifstream jf(fsPathFromUtf8(jpegPath), std::ios::binary);
            std::vector<uint8_t> jpg((std::istreambuf_iterator<char>(jf)), std::istreambuf_iterator<char>());
            EXPECT_TRUE(!jpg.empty());
            OcrHit vHit;
            vHit.found = false;
            ScreenContext vctx;
            vctx.windowTitle = "CHZZK Live Stream - Chrome";

            auto t0 = std::chrono::steady_clock::now();
            double partialMs = -1.0;
            std::string partialWord, partialMeaning;
            AiExplainResult vRes = AiClient::explainAndTranslate(
                liveCfg, vHit, jpg, nullptr, &vctx, nullptr, /*deferAlignments=*/true,
                [&](AiExplainResult partial) {
                    if (partialMs < 0.0) {
                        partialMs = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
                        partialWord = partial.word;
                        partialMeaning = partial.contextMeaning;
                    }
                });
            double totalMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
            std::cout << "[LIVE] Streaming Vision: ok=" << vRes.ok
                      << " partialMs=" << static_cast<int>(partialMs)
                      << " totalMs=" << static_cast<int>(totalMs)
                      << " word='" << vRes.word
                      << "' partialWord='" << partialWord
                      << "' meaning='" << vRes.contextMeaning
                      << "' sent='" << vRes.sentence.text
                      << "' tr='" << vRes.translation.text
                      << (vRes.ok ? "" : (" err=" + vRes.errorMessage)) << "\n";
            EXPECT_TRUE(vRes.ok);
            EXPECT_TRUE(!vRes.word.empty());
            EXPECT_TRUE(!vRes.contextMeaning.empty());
            EXPECT_TRUE(partialMs > 0.0 && partialMs < totalMs);
        }
    }
}
