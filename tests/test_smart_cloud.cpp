#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/ai_decision.h"
#include "ai/ai_internal.h"
#include "ai/ai_pipeline.h"
#include "audio/tts_cloud.h"
#include "audio/tts_local.h"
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

        // Strict Local/Off isolation: Cloud TTS MUST be completely disabled whenever active AI provider != CloudApi,
        // even if ttsProvider=="cloud" and explicit Cloud/TTS endpoints & API keys remain saved in config.
        c2.ttsProvider = "cloud";
        c2.ttsCloudEndpoint = "https://custom.tts.example/v1";
        c2.ttsCloudApiKey = "tts-secret-override";
        for (const char* nonCloudProv : { "builtin_local", "external_local", "off" }) {
            AppConfig iso = c2;
            iso.ai.provider = nonCloudProv;
            iso.ai.enabled = (std::string(nonCloudProv) != "off");
            TtsCloudConfig blocked = TtsCloudConfig::fromAppConfig(iso);
            EXPECT_TRUE(!blocked.enabled);
            EXPECT_TRUE(!blocked.isUsable());
            EXPECT_TRUE(blocked.endpoint.empty());
            EXPECT_TRUE(blocked.apiKey.empty());
            EXPECT_TRUE(blocked.model.empty());
        }

        // Local TTS config gating + family detection + multilingual routing plan
        {
            std::wstring fakeGguf = tempTestDirW() + L"hoverdict_fake_kokoro.gguf";
            {
                std::ofstream f(fsPathFromWide(fakeGguf), std::ios::binary | std::ios::trunc);
                f << "GGUF";
            }
            InstalledModel kokoro;
            kokoro.id = "kokoro-82m";
            kokoro.displayName = "Kokoro 82M";
            kokoro.role = ModelRole::TextToSpeech;
            kokoro.modelPath = wideToUtf8(fakeGguf);

            AppConfig locCfg = c2;
            locCfg.ai.provider = "builtin_local";
            locCfg.ai.enabled = true;
            locCfg.ai.activeTtsModelId = "kokoro-82m";

            TtsLocalConfig lOk = TtsLocalConfig::fromAppConfig(locCfg, { kokoro });
            EXPECT_TRUE(lOk.isUsable());
            EXPECT_EQ(detectLocalTtsFamily(lOk.modelId), LocalTtsFamily::Kokoro);

            // Disabled in non-BuiltinLocal modes or when activeTtsModelId is empty/missing
            AppConfig cloudMode = locCfg; cloudMode.ai.provider = "cloud_api";
            EXPECT_TRUE(!TtsLocalConfig::fromAppConfig(cloudMode, { kokoro }).isUsable());
            AppConfig extMode = locCfg; extMode.ai.provider = "external_local";
            EXPECT_TRUE(!TtsLocalConfig::fromAppConfig(extMode, { kokoro }).isUsable());
            AppConfig offMode = locCfg; offMode.ai.provider = "off"; offMode.ai.enabled = false;
            EXPECT_TRUE(!TtsLocalConfig::fromAppConfig(offMode, { kokoro }).isUsable());
            AppConfig sysTtsMode = locCfg; sysTtsMode.ai.activeTtsModelId.clear();
            EXPECT_TRUE(!TtsLocalConfig::fromAppConfig(sysTtsMode, { kokoro }).isUsable());

            // Kokoro routing: US -> af_heart/en-us, UK -> bf_emma/en-gb, Chinese -> unsupported (OS fallback)
            TtsLocalConfig kokUs = lOk; kokUs.accent = "us";
            TtsLocalConfig kokUk = lOk; kokUk.accent = "uk";
            auto pKokUs = planLocalTtsRequest(kokUs, "homeostasis");
            EXPECT_TRUE(pKokUs.supported && pKokUs.family == LocalTtsFamily::Kokoro && !pKokUs.forceCpuOnly &&
                        pKokUs.voice == "af_heart" && pKokUs.lang == "en-us");
            auto pKokUk = planLocalTtsRequest(kokUk, "schedule");
            EXPECT_TRUE(pKokUk.supported && pKokUk.voice == "bf_emma" && pKokUk.lang == "en-gb");
            auto pKokZh = planLocalTtsRequest(kokUs, "\xE4\xBD\xA0\xE5\xA5\xBD");
            EXPECT_TRUE(!pKokZh.supported);

            // Tiny-Voca routing: pure CPU (0 VRAM), EN-US F2, non-EN -> unsupported
            InstalledModel tinyM = kokoro;
            tinyM.id = "tiny-voca-4.5m";
            tinyM.displayName = "Tiny-Voca 4.5M";
            tinyM.modelPath = "models/tiny-voca-Q8_0.gguf";
            locCfg.ai.activeTtsModelId = "tiny-voca-4.5m";
            TtsLocalConfig lTiny = TtsLocalConfig::fromAppConfig(locCfg, { tinyM });
            EXPECT_TRUE(lTiny.isUsable());
            lTiny.accent = "uk";
            auto pTinyEn = planLocalTtsRequest(lTiny, "algorithm");
            EXPECT_TRUE(pTinyEn.supported && pTinyEn.family == LocalTtsFamily::TinyVoca && pTinyEn.forceCpuOnly &&
                        pTinyEn.voice == "F2" && pTinyEn.lang == "en-us");
            EXPECT_TRUE(!planLocalTtsRequest(lTiny, "\xE4\xBD\xA0\xE5\xA5\xBD").supported);

            // LFM3-Audio routing: 19 languages supported, Cyrillic -> OS fallback
            EXPECT_EQ(detectLocalTtsFamily("lfm3-audio-2b-q4_k_m"), LocalTtsFamily::LfmAudio);
            TtsLocalConfig lfmUs = lOk;
            lfmUs.modelId = "lfm3-audio-2b-q4_k_m";
            lfmUs.displayName = "LFM3 Audio 2B";
            lfmUs.modelPath = "models/LFM3-Audio-2B-Q4_K_M.gguf";
            lfmUs.accent = "us";
            TtsLocalConfig lfmUk = lfmUs; lfmUk.accent = "uk";
            auto pLfmUs = planLocalTtsRequest(lfmUs, "ephemeral");
            EXPECT_TRUE(pLfmUs.supported && pLfmUs.family == LocalTtsFamily::LfmAudio &&
                        pLfmUs.voice == "female" && pLfmUs.lang == "en");
            auto pLfmUk = planLocalTtsRequest(lfmUk, "ephemeral");
            EXPECT_TRUE(pLfmUk.supported && pLfmUk.lang == "en-gb");
            auto pLfmZh = planLocalTtsRequest(lfmUs, "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD");
            EXPECT_TRUE(pLfmZh.supported && pLfmZh.lang == "zh");
            auto pLfmJa = planLocalTtsRequest(lfmUs, "\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF");
            EXPECT_TRUE(pLfmJa.supported && pLfmJa.lang == "ja");
            auto pLfmKo = planLocalTtsRequest(lfmUs, "\xEC\x95\x88\xEB\x85\x95\xED\x95\x98\xEC\x84\xB8\xEC\x9A\x94");
            EXPECT_TRUE(pLfmKo.supported && pLfmKo.lang == "ko");
            auto pLfmTr = planLocalTtsRequest(lfmUs, "\xC4\xB0stanbul g\xC3\xBCzel");
            EXPECT_TRUE(pLfmTr.supported && pLfmTr.lang == "tr");
            auto pLfmRu = planLocalTtsRequest(lfmUs, "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82");
            EXPECT_TRUE(!pLfmRu.supported);

            // Payload builder JSON validity
            std::string body = buildLocalTtsPayloadJson(pKokUs, "hello");
            JsonValue pj;
            EXPECT_TRUE(JsonValue::parse(body, pj));
            EXPECT_EQ(pj.get("input").asString(), std::string("hello"));
            EXPECT_EQ(pj.get("response_format").asString(), std::string("pcm16"));
            EXPECT_TRUE(pj.get("stream").asBool(false));
            EXPECT_EQ(pj.get("voice").asString(), std::string("af_heart"));
            EXPECT_EQ(pj.get("lang").asString(), std::string("en-us"));

            removeFileIfExistsW(fakeGguf);
        }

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

        for (const char* helModel : { "gemini-helium", "gemini-4-helium" }) {
            req.model = helModel;
            req.schema = ai_detail::AiJsonSchemaKind::FastHoverTranslate;
            req.serviceTier = "flex";
            JsonValue pHel = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, false);
            const auto& gHel = pHel.get("generationConfig");
            EXPECT_EQ(gHel.get("thinkingConfig").get("thinkingLevel").asString(), std::string("MINIMAL"));
            EXPECT_TRUE(!gHel.has("temperature"));       // Deprecated on Gemini 4 / Helium
            EXPECT_TRUE(!gHel.has("responseSchema"));    // Avoids +310..405 server-injected input token tax
            EXPECT_TRUE(!gHel.has("responseMimeType"));  // Avoids +67 mime token tax on text-only Helium calls
            EXPECT_EQ(pHel.get("serviceTier").asString(), std::string("flex"));

            // Vision on Helium: keeps application/json (no schema) to suppress hidden vision thinking tokens + LOW media res
            std::vector<uint8_t> dummyImg{ 0xFF, 0xD8, 0xFF, 0xD9 };
            req.jpegImage = &dummyImg;
            req.schema = ai_detail::AiJsonSchemaKind::HoverExplainFast;
            req.serviceTier = nullptr;
            JsonValue pHelVis = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, false);
            const auto& gVis = pHelVis.get("generationConfig");
            EXPECT_EQ(gVis.get("responseMimeType").asString(), std::string("application/json"));
            EXPECT_TRUE(!gVis.has("responseSchema"));
            EXPECT_EQ(gVis.get("mediaResolution").asString(), std::string("MEDIA_RESOLUTION_LOW"));
            req.jpegImage = nullptr;
            req.schema = ai_detail::AiJsonSchemaKind::None;

            JsonValue pHelLow = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, true);
            EXPECT_EQ(pHelLow.get("generationConfig").get("thinkingConfig").get("thinkingLevel").asString(), std::string("LOW"));
            EXPECT_TRUE(pHelLow.get("generationConfig").get("maxOutputTokens").asInt(0) >= 2048);
        }

        // Compact Helium Hover streaming & Vision JSON parsing
        {
            ai_detail::FastTranslateStreamState fst;
            EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(
                R"({"m":"做空","t":"在债券收益率隔夜飙升后，对冲基金开始[[做空)", "short", fst));
            EXPECT_EQ(fst.contextMeaning, std::string("做空"));
            EXPECT_TRUE(!fst.partialTranslation.text.empty());
            EXPECT_TRUE(!fst.partialTranslation.highlights.empty());

            OcrHit visHit; visHit.found = true; visHit.word = "戌";
            AiExplainResult visOut;
            auto vst = ai_detail::parseAiExplainJsonDetailed(
                R"({"w":"戍","l":"zh","p":"shù","d":"动 保卫","m":"防守","s":"边防士兵坚守[[戍]]楼。"})",
                visHit, visOut);
            EXPECT_TRUE(vst == ai_detail::LlmJsonParseStatus::Ok);
            EXPECT_EQ(visOut.word, std::string("戍"));
            EXPECT_EQ(visOut.sourceLang, std::string("zh-CN"));
            EXPECT_EQ(visOut.phonetic, std::string("shù"));
            EXPECT_EQ(visOut.contextMeaning, std::string("防守"));
            EXPECT_TRUE(!visOut.sentence.text.empty() && visOut.translation.text.empty());

            OcrHit uiHit; uiHit.found = true; uiHit.word = "Stash";
            AiExplainResult uiOut;
            auto ust = ai_detail::parseAiExplainJsonDetailed(
                R"({"w":"Stash","l":"en","m":"暂存（Git 储藏更改）"})",
                uiHit, uiOut);
            EXPECT_TRUE(ust == ai_detail::LlmJsonParseStatus::Ok);
            EXPECT_EQ(uiOut.word, std::string("Stash"));
            EXPECT_EQ(uiOut.contextMeaning, std::string("暂存（Git 储藏更改）"));
            EXPECT_TRUE(uiOut.sentence.text.empty() && uiOut.translation.text.empty());
        }

        for (const char* lowModel : { "gemini-4-hydrogen", "gemini-hydrogen", "gemini-4-neon", "gemini-3.8-pro" }) {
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

        // FastHoverTranslate schema payload builds cleanly with 5-key LLM sentence cleanup & propertyOrdering
        req.model = "gemini-3.6-flash";
        req.schema = ai_detail::AiJsonSchemaKind::FastHoverTranslate;
        JsonValue pFast = ai_detail::buildGeminiNativePayload(req, false, false, false, 0, false);
        const auto& rs = pFast.get("generationConfig").get("responseSchema");
        EXPECT_TRUE(rs.isObject() && rs.get("properties").has("context_meaning") &&
                    rs.get("properties").has("in_sentence") &&
                    rs.get("properties").has("sentence") &&
                    rs.get("properties").has("translation") &&
                    rs.get("properties").has("highlight_in_translation"));

        // Slower cloud reasoning model classification for Phase-2 alignment routing
        EXPECT_TRUE(ai_detail::isSlowerCloudReasoningModel("gemini-3.8-flash"));
        EXPECT_TRUE(ai_detail::isSlowerCloudReasoningModel("gemini-4-hydrogen"));
        EXPECT_TRUE(ai_detail::isSlowerCloudReasoningModel("gemini-4-neon"));
        EXPECT_TRUE(ai_detail::isSlowerCloudReasoningModel("o3-mini"));
        EXPECT_TRUE(!ai_detail::isSlowerCloudReasoningModel("gemini-helium"));
        EXPECT_TRUE(!ai_detail::isSlowerCloudReasoningModel("gemini-4-helium"));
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

        OcrHit ambigUiHit = sentHit;
        ambigUiHit.sentence = "Resilient Mode   Settings   Profiles";

        OcrHit shortFragHit = sentHit;
        shortFragHit.sentence = "resilient despite the setback";

        // Eligibility & Track A smart-gating checks
        EXPECT_TRUE(shouldUseSmartCloudHoverPipeline(cfg, sentHit, &dict));
        EXPECT_TRUE(shouldUseSmartCloudHoverPipeline(cfg, ambigUiHit, &dict));
        AppConfig offCfg = cfg; offCfg.ai.cloudFastPipeline = false;
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(offCfg, sentHit, &dict));
        DictEntry missDict; missDict.found = false;
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, sentHit, &missDict));

        // Unambiguous prose smart-gates Track A out across scripts; UI strips, short unpunctuated fragments,
        // and locally confirmed same-language sentences keep Track A active.
        EXPECT_TRUE(shouldGateOutDecisionTrack(sentHit, "Simplified Chinese", false));
        EXPECT_TRUE(!shouldGateOutDecisionTrack(sentHit, "Simplified Chinese", true));
        EXPECT_TRUE(!shouldGateOutDecisionTrack(ambigUiHit, "Simplified Chinese", false));
        EXPECT_TRUE(!shouldGateOutDecisionTrack(shortFragHit, "Simplified Chinese", false));
        OcrHit menuDotHit = sentHit;
        menuDotHit.sentence = "File Edit View History Bookmarks.";
        EXPECT_TRUE(!shouldGateOutDecisionTrack(menuDotHit, "Simplified Chinese", false));
        OcrHit pipeHit = sentHit;
        pipeHit.sentence = "She remained resilient | Settings | General.";
        EXPECT_TRUE(!shouldGateOutDecisionTrack(pipeHit, "Simplified Chinese", false));
        EXPECT_TRUE(shouldGateOutDecisionTrack(sentHit, "Spanish", false));

        // 4a) Unambiguous prose smart-gates Track A (0 Decision calls!), passes multi-line paragraphContext to Track B,
        //     withholds uncleaned OCR sentence on TTFT partial, and streams LLM-cleaned sentence + translation
        {
            OcrHit noisyFeedHit = sentHit;
            noisyFeedHit.sentence = "Translated from Russian Show original She remained resilient despite the setback.";
            noisyFeedHit.paragraphContext =
                "Alenky @AlenkyNew \xC2\xB7 17h\n"
                "Translated from Russian Show original\n"
                "She remained resilient despite the setback.\n"
                "Next unrelated comment below.";

            std::atomic<int> decCalls{ 0 }, fallbackCalls{ 0 };
            std::string capturedMarkedBlock;
            std::vector<AiExplainResult> partials;
            SmartPipelineOps ops;
            ops.runDecision = [&](const std::string&, const std::string&, const std::string&,
                                  const HoverDecisionInput&, int, const std::atomic<bool>*) {
                ++decCalls;
                return HoverDecisionResult{};
            };
            ops.runLeanTranslateStream = [&](const std::string&, const std::string&, const std::string&,
                                             const std::string&, const std::string&, const std::string& markedSrc,
                                             const ScreenContext*, int, const std::atomic<bool>*,
                                             const LeanStreamProgressFn& onProg) {
                capturedMarkedBlock = markedSrc;
                if (onProg) {
                    LeanStreamProgress p1;
                    p1.contextMeaning = "\xE5\x9D\x9A\xE9\x9F\xA7\xE7\x9A\x84\xEF\xBC\x88\xE6\x8A\x97\xE6\x8C\xAB\xEF\xBC\x89";
                    onProg(p1);
                    platform::sleepMs(15);
                    LeanStreamProgress p2;
                    p2.contextMeaning = p1.contextMeaning;
                    p2.hasInSentence = true;
                    p2.inSentence = true;
                    p2.cleanedSentence = parseHighlightMarkers("She remained [[resilient]] despite the setback.");
                    p2.partialTranslation = parseHighlightMarkers(
                        "\xE5\xB0\xBD\xE7\xAE\xA1\xE9\x81\xAD\xE9\x81\x87\xE6\x8C\xAB\xE6\x8A\x98\xEF\xBC\x8C\xE5\xA5\xB9\xE4\xBE\x9D\xE7\x84\xB6[[\xE5\x9D\x9A\xE9\x9F\xA7]]");
                    onProg(p2);
                }
                platform::sleepMs(20);
                LeanTranslateResult r;
                r.ok = true;
                r.hasInSentence = true;
                r.inSentence = true;
                r.contextMeaning = "\xE5\x9D\x9A\xE9\x9F\xA7\xE7\x9A\x84\xEF\xBC\x88\xE6\x8A\x97\xE6\x8C\xAB\xEF\xBC\x89";
                r.sentenceMarked = "She remained [[resilient]] despite the setback.";
                r.translationMarked = "\xE5\xB0\xBD\xE7\xAE\xA1\xE9\x81\xAD\xE9\x81\x87\xE6\x8C\xAB\xE6\x8A\x98\xEF\xBC\x8C\xE5\xA5\xB9\xE4\xBE\x9D\xE7\x84\xB6\xE4\xBF\x9D\xE6\x8C\x81[[\xE5\x9D\x9A\xE9\x9F\xA7]]\xE3\x80\x82";
                r.highlightInTranslation = "\xE5\x9D\x9A\xE9\x9F\xA7";
                return r;
            };
            ops.runFullExplain = [&](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                     const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                ++fallbackCalls;
                return AiExplainResult{};
            };

            auto out = runSmartCloudHoverPipeline(cfg, noisyFeedHit, {}, nullptr, &dict, nullptr,
                [&](AiExplainResult p) { partials.push_back(std::move(p)); }, &ops);
            EXPECT_TRUE(out.usedFastPipeline && !out.usedFallbackFullPass && out.gatedOutDecision);
            EXPECT_TRUE(out.needsPhase2Align);
            EXPECT_TRUE(out.result.ok && !out.result.isPartial);
            EXPECT_EQ(decCalls.load(), 0);
            EXPECT_EQ(fallbackCalls.load(), 0);
            EXPECT_TRUE(capturedMarkedBlock.find('\n') != std::string::npos);
            EXPECT_TRUE(capturedMarkedBlock.find("[[resilient]]") != std::string::npos);
            EXPECT_EQ(partials.size(), 2u);
            EXPECT_TRUE(partials[0].sentence.text.empty()); // Never flashes dirty OCR UI banner before LLM cleans sentence!
            EXPECT_EQ(partials[1].sentence.text, std::string("She remained resilient despite the setback."));
            for (const auto& p : partials) {
                EXPECT_TRUE(p.isPartial && p.contextMeaning == out.result.contextMeaning);
                EXPECT_EQ(p.providerLabel, out.result.providerLabel);
            }
            EXPECT_EQ(out.result.sentence.text, std::string("She remained resilient despite the setback."));
            EXPECT_EQ(out.result.sentence.highlights.size(), 1u);
            EXPECT_TRUE(!partials.back().translation.text.empty() && !partials.back().translation.highlights.empty());
            EXPECT_TRUE(!out.result.translation.text.empty() && !out.result.translation.highlights.empty());
        }

        // 4a-1b) Track B LLM semantic judgement (`in_sentence: false`) suppresses UI chrome cleanly even when Track A is gated
        {
            SmartPipelineOps ops;
            ops.runDecision = [](const std::string&, const std::string&, const std::string&,
                                 const HoverDecisionInput&, int, const std::atomic<bool>*) {
                return HoverDecisionResult{};
            };
            ops.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                      const std::string&, const std::string&, const std::string&,
                                      const ScreenContext*, int, const std::atomic<bool>*) {
                LeanTranslateResult r;
                r.ok = true;
                r.hasInSentence = true;
                r.inSentence = false;
                r.contextMeaning = "\xE6\x9F\xA5\xE7\x9C\x8B\xE5\x8E\x9F\xE6\x96\x87\xEF\xBC\x88UI \xE6\x8C\x89\xE9\x92\xAE\xEF\xBC\x89";
                return r;
            };
            ops.runFullExplain = [](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                    const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                return AiExplainResult{};
            };
            auto out = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
            EXPECT_TRUE(out.usedFastPipeline && !out.needsPhase2Align && out.result.ok);
            EXPECT_TRUE(!out.result.contextMeaning.empty());
            EXPECT_TRUE(out.result.sentence.text.empty() && out.result.translation.text.empty());
        }

        // 4a-2) Ambiguous unpunctuated fragment runs Track A as UI-chrome guard, but Track A never emits
        //       redundant offline-dict partial text when in_sentence=true
        {
            std::atomic<int> decCalls{ 0 };
            std::vector<AiExplainResult> partials;
            SmartPipelineOps ops;
            ops.runDecision = [&](const std::string&, const std::string&, const std::string&,
                                  const HoverDecisionInput&, int, const std::atomic<bool>*) {
                ++decCalls;
                HoverDecisionResult r;
                r.ok = true; r.chosenSenseIndex = 1; r.senseConfidence = 0.94;
                r.hasInSentence = true; r.inSentence = true; r.inSentenceProb = 0.96;
                return r;
            };
            ops.runLeanTranslate = [](const std::string&, const std::string&, const std::string&,
                                      const std::string&, const std::string&, const std::string&,
                                      const ScreenContext*, int, const std::atomic<bool>*) {
                platform::sleepMs(35);
                LeanTranslateResult r;
                r.ok = true;
                r.contextMeaning = "\xE5\x9D\x9A\xE9\x9F\xA7\xE7\x9A\x84";
                r.translationMarked = "\xE9\x9D\xA2\xE5\xAF\xB9\xE6\x8C\xAB\xE6\x8A\x98\xE4\xBE\x9D\xE7\x84\xB6[[\xE5\x9D\x9A\xE9\x9F\xA7]]";
                return r;
            };
            ops.runFullExplain = [](const AppConfig&, const OcrHit&, const std::vector<uint8_t>&,
                                    const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                return AiExplainResult{};
            };
            auto out = runSmartCloudHoverPipeline(cfg, shortFragHit, {}, nullptr, &dict, nullptr,
                [&](AiExplainResult p) { partials.push_back(std::move(p)); }, &ops);
            EXPECT_TRUE(out.usedFastPipeline && !out.gatedOutDecision && out.result.ok);
            EXPECT_EQ(decCalls.load(), 1);
            EXPECT_TRUE(partials.empty()); // Zero redundant Decision dict-gloss partial emitted!
        }

        // 4b) Standalone UI early exit on ambiguous UI strip: Track A says in_sentence=false -> cancels Track B immediately!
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

            auto out = runSmartCloudHoverPipeline(cfg, ambigUiHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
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

            auto out = runSmartCloudHoverPipeline(cfg, shortFragHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
            EXPECT_TRUE(out.usedFastPipeline && !out.usedFallbackFullPass);
            EXPECT_TRUE(out.result.ok && !out.result.translation.text.empty());
            EXPECT_EQ(out.result.contextMeaning, std::string("\xE5\x9D\x9A\xE9\x9F\xA7"));
        }

        // 4c-2) Smart pipeline escalation to full single-pass fallback lazily attaches Vision JPEG from screen capture!
        {
            OcrHit sameLangSuspect;
            sameLangSuspect.found = true;
            sameLangSuspect.word = "\xE5\x88\x9D\xE7\xBA\xA7"; // 初级
            sameLangSuspect.hasSentenceContext = true;
            sameLangSuspect.sentence = "\xE6\x97\xA5\xE6\x9C\xAC\xE5\xA4\xA7\xE5\xAD\xA6\xE5\x88\x9D\xE7\xBA\xA7\xE5\xAD\xA6\xE7\x94\x9F\xE7\x9A\x84\xE8\xAF\xBE\xE7\xA8\x8B";

            DictEntry zhDict;
            zhDict.found = true;
            zhDict.headword = sameLangSuspect.word;
            zhDict.phonetic = "chu1 ji2";
            zhDict.source = "CC-CEDICT";
            zhDict.senses = { { "", "junior; primary" } };

            std::atomic<int> visionEncCalls{ 0 };
            size_t fallbackJpegSize = 0;
            SmartPipelineOps ops;
            ops.runDecision = [](const std::string&, const std::string&, const std::string&,
                                 const HoverDecisionInput&, int, const std::atomic<bool>*) {
                HoverDecisionResult r;
                r.ok = true;
                r.chosenSenseIndex = 0;
                r.senseConfidence = 0.42; // Low confidence -> triggers fallback!
                r.hasInSentence = true;
                r.inSentenceProb = 0.51;
                return r;
            };
            ops.encodeFallbackVisionJpeg = [&]() -> std::vector<uint8_t> {
                ++visionEncCalls;
                return { 0xFF, 0xD8, 0xFF, 0xE0 };
            };
            ops.runFullExplain = [&](const AppConfig&, const OcrHit&, const std::vector<uint8_t>& jpg,
                                     const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                fallbackJpegSize = jpg.size();
                AiExplainResult r;
                r.ok = true;
                r.word = "\xE5\x88\x9D\xE7\xB4\x9A";
                r.sentence.text = "\xE3\x81\x93\xE3\x82\x8C\xE3\x81\x8C\xE6\x95\xB0\xE5\xAD\xA6\xE3\x81\xAE\xE5\x88\x9D\xE7\xB4\x9A\xE8\x80\x85";
                r.translation.text = "\xE8\xBF\x99\xE6\x98\xAF\xE6\x95\xB0\xE5\xAD\xA6\xE7\x9A\x84\xE5\x88\x9D\xE5\xAD\xA6\xE8\x80\x85";
                return r;
            };

            auto out = runSmartCloudHoverPipeline(cfg, sameLangSuspect, {}, nullptr, &zhDict, nullptr, nullptr, &ops);
            EXPECT_TRUE(out.usedFallbackFullPass && !out.usedFastPipeline && out.result.ok);
            EXPECT_EQ(visionEncCalls.load(), 1);
            EXPECT_EQ(fallbackJpegSize, 4u);
            EXPECT_TRUE(!out.result.sentence.text.empty() && !out.result.translation.text.empty());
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

        // 4d-2) Deferred-alignment full fallback (`hasLlmAlignments == false`) MUST still set `needsPhase2Align = true`
        //       even when `resolveWordAlignments` auto-seeded target-word + verbatim quoted English spans ("You are here")!
        {
            SmartPipelineOps ops;
            ops.runFullExplain = [](const AppConfig&, const OcrHit& h, const std::vector<uint8_t>&,
                                    const std::atomic<bool>*, const ScreenContext*, const DictEntry*) {
                AiExplainResult r;
                parseAiExplainJson(
                    "{\"word\":\"\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0\",\"phonetic\":\"\xE3\x81\x92\xE3\x82\x93\xE3\x81\x96\xE3\x81\x84\xE3\x81\xA1\","
                    "\"dict_def\":\"n. \xE5\xBD\x93\xE5\x89\x8D\xE4\xBD\x8D\xE7\xBD\xAE\",\"context_meaning\":\"\xE5\xBD\x93\xE5\x89\x8D\xE4\xBD\x8D\xE7\xBD\xAE\","
                    "\"in_sentence\":true,"
                    "\"sentence\":\"\xE3\x80\x8C[[\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0]]\xE3\x80\x8D\xE3\x81\xAE\xE8\x8B\xB1\xE8\xA8\xB3\xE3\x81\x8C\xE3\x80\x8CYou are here\xE3\x80\x8D\xE3\x81\xA8\xE8\xA6\x8B\xE3\x81\x8B\xE3\x81\x91\xE3\x82\x8B\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0\xE3\x80\x8D\xE8\xA1\xA8\xE7\xA4\xBA\xE3\x80\x82\","
                    "\"translation\":\"\xE6\x8A\x8A\xE2\x80\x9C[[\xE5\xBD\x93\xE5\x89\x8D\xE4\xBD\x8D\xE7\xBD\xAE]]\xE2\x80\x9D\xE8\xAF\x91\xE6\x88\x90\xE2\x80\x9CYou are here\xE2\x80\x9D\xE7\x9A\x84\xE6\xA0\x87\xE8\xAF\x86\xE3\x80\x82\","
                    "\"highlight_in_translation\":\"\xE5\xBD\x93\xE5\x89\x8D\xE4\xBD\x8D\xE7\xBD\xAE\"}",
                    h, r);
                return r;
            };
            OcrHit jaHit; jaHit.found = true; jaHit.word = "\xE7\x8F\xBE\xE5\x9C\xA8"; jaHit.hasSentenceContext = true;
            jaHit.sentence = "\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0\xE3\x80\x8D\xE3\x81\xAE\xE8\x8B\xB1\xE8\xA8\xB3";
            DictEntry cedict; cedict.found = true; cedict.headword = "\xE7\x8F\xBE\xE5\x9C\xA8";
            cedict.phonetic = "xi\xC3\xA0n z\xC3\xA0i"; cedict.source = "CC-CEDICT";
            cedict.senses.push_back({ "", "", "now; at present" });

            EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, jaHit, &cedict));
            auto out = runSmartCloudHoverPipeline(cfg, jaHit, {}, nullptr, &cedict, nullptr, nullptr, &ops);
            EXPECT_TRUE(out.usedFallbackFullPass && out.result.ok);
            EXPECT_TRUE(out.result.alignments.size() >= 2); // Auto-seeded target + "You are here"
            EXPECT_TRUE(!out.result.hasLlmAlignments);
            EXPECT_TRUE(out.needsPhase2Align); // MUST still trigger Phase-2 word alignment!

            // Repeated-word Phase-2 alignment preserves BOTH occurrences of '現在地' even when merged with single-occurrence seed
            std::vector<std::pair<std::string, std::string>> phase2Pairs = {
                { "\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0", "\xE5\xBD\x93\xE5\x89\x8D\xE4\xBD\x8D\xE7\xBD\xAE" },
                { "\xE8\x8B\xB1\xE8\xA8\xB3", "\xE8\xAF\x91\xE6\x88\x90" },
                { "You are here", "You are here" },
                { "\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0", "\xE5\xBD\x93\xE5\x89\x8D\xE4\xBD\x8D\xE7\xBD\xAE" },
                { "\xE8\xA1\xA8\xE7\xA4\xBA", "\xE6\xA0\x87\xE8\xAF\x86" }
            };
            auto llmAligns = resolveWordAlignments(out.result.sentence, out.result.translation, phase2Pairs);
            auto merged = ai_detail::mergeAlignmentLists(
                out.result.sentence.text, out.result.translation.text, llmAligns, out.result.alignments);
            size_t secondGenzaiPos = out.result.sentence.text.rfind("\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0");
            bool secondGenzaiAligned = false;
            for (const auto& a : merged) {
                for (const auto& sp : a.sourceSpans) {
                    if (sp.start == secondGenzaiPos && !a.translationSpans.empty()) secondGenzaiAligned = true;
                }
            }
            EXPECT_TRUE(secondGenzaiAligned);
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

            auto out = runSmartCloudHoverPipeline(cfg, shortFragHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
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

        // Confident installed-script English prose still uses Smart Cloud Pipeline even when another
        // requested OCR pack (e.g. ja-JP) is not installed, matching shouldAttachVisionForCloudLookup.
        OcrHit uninstGrounded = cleanHit;
        uninstGrounded.hasUninstalledRequestedScript = true;
        uninstGrounded.lineWords = { { "The", {} }, { "scroll", {} }, { "bar", {} }, { "jumps", {} }, { "unexpectedly.", {} } };
        EXPECT_TRUE(!shouldAttachVisionForCloudLookup(uninstGrounded, true, normalWinCtx));
        EXPECT_TRUE(shouldUseSmartCloudHoverPipeline(cfg, uninstGrounded, &scrDict, /*hasVisionImage=*/false));

        OcrHit uninstUngrounded = cleanHit;
        uninstUngrounded.hasUninstalledRequestedScript = true;
        uninstUngrounded.lineWords.clear();
        EXPECT_TRUE(shouldAttachVisionForCloudLookup(uninstUngrounded, true, normalWinCtx));
        EXPECT_TRUE(!shouldUseSmartCloudHoverPipeline(cfg, uninstUngrounded, &scrDict, /*hasVisionImage=*/false));

        // (c) Universal discontinuous/split frame alignment resolution from LLM pairs (no language-specific tables)
        HighlightedText sent;
        sent.text = "Confucianism deeply shaped Japanese political institutions across major cities during the Edo period.";
        HighlightedText tr;
        tr.text = "\xE5\x84\x92\xE5\xAE\xB6\xE6\x80\x9D\xE6\x83\xB3\xE5\x9C\xA8\xE6\xB1\x9F\xE6\x88\xB7\xE6\x97\xB6\xE6\x9C\x9F\xE6\xB7\xB1\xE5\x88\xBB\xE5\xA1\x91\xE9\x80\xA0\xE4\xBA\x86\xE5\x90\x84\xE5\xA4\xA7\xE5\x9F\x8E\xE5\xB8\x82\xE7\x9A\x84\xE6\x97\xA5\xE6\x9C\xAC\xE6\x94\xBF\xE6\xB2\xBB\xE4\xBD\x93\xE5\x88\xB6\xE3\x80\x82";
        std::vector<std::pair<std::string, std::string>> llmWithPrep = {
            { "Confucianism", "\xE5\x84\x92\xE5\xAE\xB6\xE6\x80\x9D\xE6\x83\xB3" },
            { "deeply", "\xE6\xB7\xB1\xE5\x88\xBB" },
            { "shaped", "\xE5\xA1\x91\xE9\x80\xA0\xE4\xBA\x86" },
            { "Japanese", "\xE6\x97\xA5\xE6\x9C\xAC" },
            { "political", "\xE6\x94\xBF\xE6\xB2\xBB" },
            { "institutions", "\xE4\xBD\x93\xE5\x88\xB6" },
            { "major", "\xE5\x90\x84\xE5\xA4\xA7" },
            { "cities", "\xE5\x9F\x8E\xE5\xB8\x82" },
            { "during", "\xE5\x9C\xA8" },
            { "Edo", "\xE6\xB1\x9F\xE6\x88\xB7" },
            { "period", "\xE6\x97\xB6\xE6\x9C\x9F" }
        };
        auto resolved = resolveWordAlignments(sent, tr, llmWithPrep);
        bool alignedDuring = false;
        for (const auto& a : resolved) {
            if (a.sourceSpans.size() == 1 && a.translationSpans.size() == 1) {
                std::string s = sent.text.substr(a.sourceSpans[0].start, a.sourceSpans[0].length);
                std::string t = tr.text.substr(a.translationSpans[0].start, a.translationSpans[0].length);
                if (s == "during" && t == "\xE5\x9C\xA8") alignedDuring = true;
            }
        }
        EXPECT_TRUE(alignedDuring);

        // (d) Live-chat speaker nickname stripping rule included in both Vision and Text prompts,
        //     and deferred-alignment fast prompt omits inline alignments cleanly.
        EXPECT_TRUE(ai_detail::buildSentenceCleanupPromptRule(true).find("speaker handles") != std::string::npos);
        EXPECT_TRUE(ai_detail::buildSentenceCleanupPromptRule(false).find("speaker handles") != std::string::npos);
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
        EXPECT_EQ(blank.cloudTranslateModel, std::string("gemini-helium"));
        EXPECT_EQ(blank.cloudDecisionModel, std::string("gemini-decision-2"));

        // (e2) Official Gemini / OpenAI key-only modes: auto-managed endpoints & models, inference,
        //      config persistence, TTS auto-voice fallback, and Custom preservation.
        {
            AiConfig ai;
            // Default OpenAI config infers OpenAiOfficial
            EXPECT_TRUE(inferCloudApiMode(ai) == CloudApiMode::OpenAiOfficial);

            // Switching directly to GeminiOfficial replaces stale gpt-4o-mini cleanly
            applyOfficialCloudApiMode(ai, CloudApiMode::GeminiOfficial);
            EXPECT_EQ(ai.cloudApiMode, std::string("gemini"));
            EXPECT_EQ(ai.cloudEndpoint, std::string("https://generativelanguage.googleapis.com/v1beta"));
            EXPECT_EQ(ai.cloudModel, std::string("gemini-3.5-flash-lite"));
            EXPECT_TRUE(ai.cloudFastPipeline);
            EXPECT_EQ(ai.cloudTranslateModel, std::string("gemini-helium"));
            EXPECT_EQ(ai.cloudDecisionModel, std::string("gemini-decision-2"));
            EXPECT_TRUE(inferCloudApiMode(ai) == CloudApiMode::GeminiOfficial);

            // Legacy Official Gemini 3.6/3.8 configs still infer GeminiOfficial and auto-migrate to gemini-helium
            for (const char* legacyTr : { "gemini-3.6-flash", "gemini-3.8-flash" }) {
                AiConfig leg;
                leg.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
                leg.cloudModel = "gemini-3.5-flash-lite";
                leg.cloudTranslateModel = legacyTr;
                leg.cloudDecisionModel = "gemini-decision-2";
                EXPECT_TRUE(inferCloudApiMode(leg) == CloudApiMode::GeminiOfficial);
                applyOfficialCloudApiMode(leg, CloudApiMode::GeminiOfficial);
                EXPECT_EQ(leg.cloudTranslateModel, std::string("gemini-helium"));
            }

            // Switching directly to OpenAiOfficial resets cleanly to OpenAI official defaults
            applyOfficialCloudApiMode(ai, CloudApiMode::OpenAiOfficial);
            EXPECT_EQ(ai.cloudApiMode, std::string("openai"));
            EXPECT_EQ(ai.cloudEndpoint, std::string("https://api.openai.com/v1/chat/completions"));
            EXPECT_EQ(ai.cloudModel, std::string("gpt-4o-mini"));
            EXPECT_TRUE(!ai.cloudFastPipeline);
            EXPECT_TRUE(ai.cloudTranslateModel.empty());
            EXPECT_TRUE(ai.cloudDecisionModel.empty());
            EXPECT_TRUE(inferCloudApiMode(ai) == CloudApiMode::OpenAiOfficial);

            // Legacy configs with custom model names infer Custom so user choices are never overwritten
            AiConfig customGem;
            customGem.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
            customGem.cloudModel = "gemini-3.8-pro";
            EXPECT_TRUE(inferCloudApiMode(customGem) == CloudApiMode::Custom);

            AiConfig deepseek;
            deepseek.cloudEndpoint = "https://api.deepseek.com/v1/chat/completions";
            deepseek.cloudModel = "deepseek-chat";
            EXPECT_TRUE(inferCloudApiMode(deepseek) == CloudApiMode::Custom);

            // Explicit official mode requires an API key to be considered effectively configured
            AppConfig offGemCfg;
            offGemCfg.ai.enabled = true;
            offGemCfg.ai.provider = "cloud_api";
            offGemCfg.ai.mode = "openai_api";
            applyOfficialCloudApiMode(offGemCfg.ai, CloudApiMode::GeminiOfficial);
            offGemCfg.ai.cloudApiKey.clear();
            EXPECT_TRUE(!isAiEffectivelyConfigured(offGemCfg));
            offGemCfg.ai.cloudApiKey = "AIza-test-key";
            EXPECT_TRUE(isAiEffectivelyConfigured(offGemCfg));

            // Explicit official OpenAI TTS automatically picks gpt-4o-mini-tts + coral even if ttsCloudVoice is "Kore"
            AppConfig offOaiTts;
            offOaiTts.ai.enabled = true;
            offOaiTts.ai.provider = "cloud_api";
            applyOfficialCloudApiMode(offOaiTts.ai, CloudApiMode::OpenAiOfficial);
            offOaiTts.ai.cloudApiKey = "sk-test-key";
            offOaiTts.ttsProvider = "cloud";
            offOaiTts.ttsCloudModel = "stale-custom-model";
            offOaiTts.ttsCloudVoice = "Kore";
            TtsCloudConfig tcAuto = TtsCloudConfig::fromAppConfig(offOaiTts);
            EXPECT_EQ(tcAuto.model, std::string("gpt-4o-mini-tts"));
            EXPECT_EQ(tcAuto.voice, std::string("coral"));

            // Config round-trip persists cloud_api_mode and auto-syncs official Gemini models on load
            std::wstring modeCfgPath = tempTestDirW() + L"hoverdict_cloud_mode_test.json";
            EXPECT_TRUE(saveConfig(modeCfgPath, offGemCfg));
            AppConfig reloaded;
            EXPECT_TRUE(loadConfig(modeCfgPath, reloaded));
            EXPECT_EQ(reloaded.ai.cloudApiMode, std::string("gemini"));
            EXPECT_TRUE(inferCloudApiMode(reloaded.ai) == CloudApiMode::GeminiOfficial);
            EXPECT_EQ(reloaded.ai.cloudModel, std::string("gemini-3.5-flash-lite"));
            EXPECT_EQ(reloaded.ai.cloudTranslateModel, std::string("gemini-helium"));
            EXPECT_EQ(reloaded.ai.cloudDecisionModel, std::string("gemini-decision-2"));

            // Explicit official mode in JSON auto-heals stale model names on load
            {
                std::ofstream ofs(fsPathFromWide(modeCfgPath), std::ios::binary | std::ios::trunc);
                ofs << R"({"ai":{"enabled":true,"provider":"cloud_api","mode":"openai_api","cloud_api_mode":"gemini","cloud_endpoint":"https://old.example/v1","cloud_model":"old-model","cloud_api_key":"AIza-repaired"}})";
            }
            AppConfig healed;
            EXPECT_TRUE(loadConfig(modeCfgPath, healed));
            EXPECT_EQ(healed.ai.cloudApiMode, std::string("gemini"));
            EXPECT_EQ(healed.ai.cloudEndpoint, std::string("https://generativelanguage.googleapis.com/v1beta"));
            EXPECT_EQ(healed.ai.cloudModel, std::string("gemini-3.5-flash-lite"));
            EXPECT_EQ(healed.ai.cloudTranslateModel, std::string("gemini-helium"));
            EXPECT_EQ(healed.ai.cloudDecisionModel, std::string("gemini-decision-2"));
            EXPECT_TRUE(healed.ai.cloudFastPipeline);
            EXPECT_EQ(healed.ai.cloudApiKey, std::string("AIza-repaired"));
            removeFileIfExistsW(modeCfgPath);
        }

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

            // Streaming partial context_meaning + progressive translation extraction (zero raw [[ / ]] bracket flicker)
            std::string earlyCtx;
            EXPECT_TRUE(!ai_detail::tryExtractPartialFastTranslateJson("{\"context_meaning\":\"\xE7\xA0\xB4\xE7\xA2\x8E", earlyCtx));
            EXPECT_TRUE(!ai_detail::tryExtractPartialFastTranslateJson("{\"context_meaning\":\"field \\\"translation\\\" note", earlyCtx));
            EXPECT_TRUE(ai_detail::tryExtractPartialFastTranslateJson(
                "{\"context_meaning\":\"\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84\xEF\xBC\x88\xE6\x8C\x87\xE6\x96\xAD\xE8\xA3\x82\xE7\x9A\x84\xE5\xAD\x97\xE7\xAC\xA6\xEF\xBC\x89\",\"translation\":\"\xE5\xB8\xB8\xE5\xB9\xB4", earlyCtx));
            EXPECT_EQ(earlyCtx, std::string("\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84\xEF\xBC\x88\xE6\x8C\x87\xE6\x96\xAD\xE8\xA3\x82\xE7\x9A\x84\xE5\xAD\x97\xE7\xAC\xA6\xEF\xBC\x89"));

            {
                const std::string pfx = "{\"context_meaning\":\"\xE5\x9D\x9A\xE9\x9F\xA7\",\"translation\":\"";
                std::string sCtx;
                HighlightedText sTr;
                // 1) Trailing single '[' suppressed cleanly
                EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(pfx + "\xE5\xB0\xBD\xE7\xAE\xA1[", sCtx, sTr));
                EXPECT_EQ(sTr.text, std::string("\xE5\xB0\xBD\xE7\xAE\xA1"));
                EXPECT_TRUE(sTr.highlights.empty());

                // 2) Trailing empty '[[' suppressed cleanly (no raw "[[]]" fallback!)
                EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(pfx + "\xE5\xB0\xBD\xE7\xAE\xA1[[", sCtx, sTr));
                EXPECT_EQ(sTr.text, std::string("\xE5\xB0\xBD\xE7\xAE\xA1"));
                EXPECT_TRUE(sTr.highlights.empty());

                // 3) Mid-marker '[[坚' highlights '坚' live with zero visible brackets!
                EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(pfx + "\xE5\xB0\xBD\xE7\xAE\xA1[[\xE5\x9D\x9A", sCtx, sTr));
                EXPECT_EQ(sTr.text, std::string("\xE5\xB0\xBD\xE7\xAE\xA1\xE5\x9D\x9A"));
                EXPECT_EQ(sTr.highlights.size(), 1u);

                // 4) Half-closed '[[坚韧]' highlights '坚韧' live without trailing ']'!
                EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(pfx + "\xE5\xB0\xBD\xE7\xAE\xA1[[\xE5\x9D\x9A\xE9\x9F\xA7]", sCtx, sTr));
                EXPECT_EQ(sTr.text, std::string("\xE5\xB0\xBD\xE7\xAE\xA1\xE5\x9D\x9A\xE9\x9F\xA7"));
                EXPECT_EQ(sTr.highlights.size(), 1u);

                // 5) Closed '[[坚韧]]。' + incomplete trailing '\u4e' escape stops cleanly before incomplete escape
                EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(
                    pfx + "\xE5\xB0\xBD\xE7\xAE\xA1[[\xE5\x9D\x9A\xE9\x9F\xA7]]\xE3\x80\x82\\u4e", sCtx, sTr));
                EXPECT_EQ(sTr.text, std::string("\xE5\xB0\xBD\xE7\xAE\xA1\xE5\x9D\x9A\xE9\x9F\xA7\xE3\x80\x82"));
                EXPECT_EQ(sTr.highlights.size(), 1u);

                // 6) Full 5-key FastHoverTranslate progressive streaming (`context_meaning` -> `in_sentence` + `sentence` -> `translation`)
                ai_detail::FastTranslateStreamState st1, st2, st3;
                EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(
                    "{\"context_meaning\":\"\xE6\xB5\x81\xE6\xB3\xAA\",\"in_sentence\":tr", "teared", st1));
                EXPECT_EQ(st1.contextMeaning, std::string("\xE6\xB5\x81\xE6\xB3\xAA"));
                EXPECT_TRUE(st1.cleanedSentence.text.empty() && st1.partialTranslation.text.empty());

                EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(
                    "{\"context_meaning\":\"\xE6\xB5\x81\xE6\xB3\xAA\",\"in_sentence\":true,\"sentence\":\"I [[teared]] up...\",\"translation\":\"\xE6\x88\x91[[\xE6\xB5\x81\xE4\xB8\x8B\xE4\xBA\x86",
                    "teared", st2));
                EXPECT_TRUE(st2.hasInSentence && st2.inSentence);
                EXPECT_EQ(st2.cleanedSentence.text, std::string("I teared up..."));
                EXPECT_EQ(st2.cleanedSentence.highlights.size(), 1u);
                EXPECT_EQ(st2.partialTranslation.text, std::string("\xE6\x88\x91\xE6\xB5\x81\xE4\xB8\x8B\xE4\xBA\x86"));

                EXPECT_TRUE(ai_detail::tryExtractStreamingFastTranslateProgress(
                    "{\"context_meaning\":\"\xE6\x9F\xA5\xE7\x9C\x8B\xE5\x8E\x9F\xE6\x96\x87\",\"in_sentence\":false,\"sentence\":\"\"",
                    "original", st3));
                EXPECT_TRUE(st3.hasInSentence && !st3.inSentence);
            }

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
        liveCfg.ai.cloudModel = "gemini-3.5-flash-lite";
        liveCfg.ai.cloudFastPipeline = true;
        liveCfg.ai.cloudTranslateModel = "gemini-helium";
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

        // 6b) Gemini Helium compact protocol probe + real 'shattered' Smart Pipeline end-to-end regression test
        {
            std::string msg;
            bool ok = AiClient::testConnection(liveCfg.ai.cloudEndpoint, "gemini-helium",
                                               liveCfg.ai.cloudApiKey, msg, nullptr, 15000);
            std::cout << "[LIVE] Gemini Helium probe (MINIMAL, no schema): ok=" << ok << " msg=" << msg << "\n";
            EXPECT_TRUE(ok);

            AppConfig cfgHel = liveCfg;
            cfgHel.ai.cloudTranslateModel = "gemini-helium";
            DictEntry shatDict;
            shatDict.found = true; shatDict.headword = "shattered"; shatDict.phonetic = "\xCB\x88\xCA\x83\xC3\xA6t\xC9\x99" "d";
            shatDict.senses.push_back({ "a.", "\xE6\x9E\x81\xE5\xBA\xA6\xE7\x96\xB2\xE5\x8A\xB3\xE7\x9A\x84", "exhausted" });
            shatDict.senses.push_back({ "a.", "\xE7\xA0\xB4\xE7\xA2\x8E\xE7\x9A\x84", "broken into pieces" });
            OcrHit shatHit;
            shatHit.found = true; shatHit.word = "shattered"; shatHit.hasSentenceContext = true;
            shatHit.sentence = "Readers who live in academic PDFs know the frustration: traditional text-layer and accessibility pickers constantly pull mojibake, broken ligatures, shattered characters, or mangled math tokens out of LaTeX papers and two-column layouts.";
            ScreenContext sctx;
            sctx.windowTitle = "zhangcx93/HoverDict - Google Chrome";
            auto shatOut = runSmartCloudHoverPipeline(cfgHel, shatHit, {}, &sctx, &shatDict, nullptr, nullptr);
            std::cout << "[LIVE] Smart Multi-API ('shattered' on gemini-helium): ok=" << shatOut.result.ok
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

        // 6f) Real-world noisy social/UI multi-line excerpts & Thai unspaced sentence isolation
        {
            ScreenContext xCtx;
            xCtx.windowTitle = "Home / X - Google Chrome";

            // Case 1: 'teared' with author header, 'Translated from Russian Show original' banner, and next sentence
            DictEntry tearDict;
            tearDict.found = true; tearDict.headword = "teared"; tearDict.lemma = "tear"; tearDict.phonetic = "t\xC9\xAA\xC9\x99";
            tearDict.senses.push_back({ "n.", "\xE6\xB3\xAA\xE6\xBB\xB4\xEF\xBC\x8C\xE7\x9C\xBC\xE6\xB3\xAA", "teardrop" });
            tearDict.senses.push_back({ "vi.", "\xE6\xB5\x81\xE6\xB3\xAA\xEF\xBC\x8C\xE6\x92\x95\xE7\xA0\xB4", "shed tears; rip" });
            OcrHit tearHit;
            tearHit.found = true; tearHit.word = "teared"; tearHit.hasSentenceContext = true;
            tearHit.sentence = "Translated from Russian Show original I teared up...";
            tearHit.paragraphContext =
                "Alenky @AlenkyNew \xC2\xB7 17h\n"
                "Translated from Russian Show original\n"
                "I teared up...\n"
                "This is literally a test of how well-off you are";
            auto tearOut = runSmartCloudHoverPipeline(liveCfg, tearHit, {}, &xCtx, &tearDict, nullptr, nullptr);
            std::cout << "[LIVE] Noisy feed ('teared'): ok=" << tearOut.result.ok
                      << " sent='" << tearOut.result.sentence.text
                      << "' tr='" << tearOut.result.translation.text
                      << "' meaning='" << tearOut.result.contextMeaning << "'\n";
            EXPECT_TRUE(tearOut.result.ok && tearOut.usedFastPipeline);
            EXPECT_TRUE(tearOut.result.sentence.text.find("Translated from") == std::string::npos);
            EXPECT_TRUE(tearOut.result.sentence.text.find("Show original") == std::string::npos);
            EXPECT_TRUE(tearOut.result.sentence.text.find("Alenky") == std::string::npos);
            EXPECT_TRUE(tearOut.result.sentence.text.find("well-off") == std::string::npos);
            EXPECT_TRUE(tearOut.result.sentence.text.find("teared") != std::string::npos);
            EXPECT_TRUE(!tearOut.result.translation.text.empty());

            // Case 2: 'races' with Thai author line + 'Translated from Thai' banner
            DictEntry raceDict;
            raceDict.found = true; raceDict.headword = "races"; raceDict.lemma = "race"; raceDict.phonetic = "re\xC9\xAAs";
            raceDict.senses.push_back({ "n.", "\xE8\xB5\x9B\xE9\xA9\xAC\xE4\xBC\x9A\xEF\xBC\x9B\xE7\xA7\x8D\xE6\x97\x8F", "horse races; ethnic groups" });
            OcrHit raceHit;
            raceHit.found = true; raceHit.word = "races"; raceHit.hasSentenceContext = true;
            raceHit.sentence = "Translated from Thai The differences between races are wild.";
            raceHit.paragraphContext =
                "\xE0\xB8\x99\xE0\xB9\x89\xE0\xB8\xB2\xE0\xB9\x80\xE0\xB8\xA1\xE0\xB8\x86 @Im3k4 \xC2\xB7 Dec 16\n"
                "Translated from Thai\n"
                "The differences between races are wild.\n"
                "The person eating 6 (bones) in that clip I saw was Black too.";
            auto raceOut = runSmartCloudHoverPipeline(liveCfg, raceHit, {}, &xCtx, &raceDict, nullptr, nullptr);
            std::cout << "[LIVE] Noisy feed ('races'): ok=" << raceOut.result.ok
                      << " sent='" << raceOut.result.sentence.text
                      << "' tr='" << raceOut.result.translation.text
                      << "' meaning='" << raceOut.result.contextMeaning << "'\n";
            EXPECT_TRUE(raceOut.result.ok && raceOut.usedFastPipeline);
            EXPECT_TRUE(raceOut.result.sentence.text.find("Translated from") == std::string::npos);
            EXPECT_EQ(raceOut.result.sentence.text, std::string("The differences between races are wild."));
            EXPECT_TRUE(!raceOut.result.translation.text.empty());

            // Case 3: Thai unspaced sentence ('เชื้อชาติ' inside 'ความต่างของแต่ล่ะเชื้อชาติสุดๆ') with 'Show translation' banner
            const std::string thaiWord = "\xE0\xB9\x80\xE0\xB8\x8A\xE0\xB8\xB7\xE0\xB9\x89\xE0\xB8\xAD\xE0\xB8\x8A\xE0\xB8\xB2\xE0\xB8\x95\xE0\xB8\xB4";
            const std::string thaiLine =
                "\xE0\xB8\x84\xE0\xB8\xA7\xE0\xB8\xB2\xE0\xB8\xA1\xE0\xB8\x95\xE0\xB9\x88\xE0\xB8\xB2\xE0\xB8\x87"
                "\xE0\xB8\x82\xE0\xB8\xAD\xE0\xB8\x87\xE0\xB9\x81\xE0\xB8\x95\xE0\xB9\x88\xE0\xB8\xA5\xE0\xB9\x88\xE0\xB8\xB0"
                "\xE0\xB9\x80\xE0\xB8\x8A\xE0\xB8\xB7\xE0\xB9\x89\xE0\xB8\xAD\xE0\xB8\x8A\xE0\xB8\xB2\xE0\xB8\x95\xE0\xB8\xB4"
                "\xE0\xB8\xAA\xE0\xB8\xB8\xE0\xB8\x94\xE0\xB9\x86";
            OcrHit thaiHit;
            thaiHit.found = true; thaiHit.word = thaiWord; thaiHit.hasSentenceContext = true;
            thaiHit.sentence = thaiLine;
            thaiHit.paragraphContext = "Show translation\n" + thaiLine;
            AiExplainResult thaiRes = AiClient::explainAndTranslate(liveCfg, thaiHit, {}, nullptr, &xCtx, nullptr, /*deferAlignments=*/true);
            std::cout << "[LIVE] Thai hover ('" << thaiWord << "'): ok=" << thaiRes.ok
                      << " sent='" << thaiRes.sentence.text
                      << "' tr='" << thaiRes.translation.text
                      << "' meaning='" << thaiRes.contextMeaning << "'\n";
            EXPECT_TRUE(thaiRes.ok && thaiRes.hasSentence());
            EXPECT_TRUE(thaiRes.sentence.text.find("Show translation") == std::string::npos);
            EXPECT_TRUE(thaiRes.sentence.text.find(thaiWord) != std::string::npos);
            EXPECT_TRUE(!thaiRes.sentence.highlights.empty());
            EXPECT_TRUE(!thaiRes.translation.text.empty());

            // Case 4: Japanese '著作権' with Chinese CC-CEDICT '著作' false match + repeated '現在地' Phase-2 alignment
            DictEntry zhuzuoCedict;
            zhuzuoCedict.found = true; zhuzuoCedict.headword = "\xE8\x91\x97\xE4\xBD\x9C";
            zhuzuoCedict.phonetic = "zh\xC3\xB9 zu\xC3\xB2"; zhuzuoCedict.source = "CC-CEDICT";
            zhuzuoCedict.senses.push_back({ "", "", "writings; work" });
            OcrHit jaChosaku;
            jaChosaku.found = true; jaChosaku.word = "\xE8\x91\x97\xE4\xBD\x9C\xE6\xA8\xA9"; jaChosaku.hasSentenceContext = true;
            jaChosaku.sentence =
                "\xE3\x83\x9E\xE3\x82\xB8\xE3\x81\xA7\xE8\x91\x97\xE4\xBD\x9C\xE6\xA8\xA9\xE7\x9A\x84\xE3\x81\xAB\xE3\x82\xA2\xE3\x82\xA6\xE3\x83\x88\xE9\x81\x8E\xE3\x81\x8E\xE3\x81\xA6\xE7\xB5\xB6\xE5\xAF\xBE\xE3\x81\xAB\xE3\x83\x80\xE3\x83\xA1\xE3\x81\xAA\xE3\x81\xAE\xE3\x81\xAB\xE3\x80\x81"
                "\xE3\x81\x93\xE3\x81\xAE\xE7\xB5\x84\xE3\x81\xBF\xE5\x90\x88\xE3\x82\x8F\xE3\x81\x9B\xE3\x82\x92\xE3\x81\x93\xE3\x81\xAE\xE3\x82\xA2\xE3\x83\x8B\xE3\x83\xA1\xE3\x83\xBC\xE3\x82\xB7\xE3\x83\xA7\xE3\x83\xB3\xE3\x81\xA7\xE8\xA6\x8B\xE3\x82\x89\xE3\x82\x8C\xE3\x82\x8B\xE3\x81\x93\xE3\x81\xA8\xE3\x81\xAB\xE3\x83\x97\xE3\x83\x81\xE6\x84\x9F\xE5\x8B\x95\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x97\xE3\x81\xBE\xE3\x81\xA3\xE3\x81\xA6\xE3\x81\x84\xE3\x82\x8B\xE3\x81\xAE\xE3\x81\xA7\xE3\x82\x82\xE3\x81\x86\xE3\x81\x82\xE3\x81\x8B\xE3\x82\x93\xE3\x80\x82";
            jaChosaku.paragraphContext = "\xE4\xBD\x95 @ganma_cat \xC2\xB7 14h\nShow translation\n" + jaChosaku.sentence;
            AiExplainResult jaRes = AiClient::explainAndTranslate(
                liveCfg, jaChosaku, {}, nullptr, &xCtx, &zhuzuoCedict, /*deferAlignments=*/true);
            std::cout << "[LIVE] Japanese ('著作権'): ok=" << jaRes.ok
                      << " word='" << jaRes.word
                      << "' phon='" << jaRes.phonetic
                      << "' def='" << jaRes.dictDef
                      << "' hasLlmAlign=" << jaRes.hasLlmAlignments
                      << " tr='" << jaRes.translation.text << "'\n";
            EXPECT_TRUE(jaRes.ok && !jaRes.hasLlmAlignments);
            EXPECT_TRUE(!jaRes.phonetic.empty() && !jaRes.dictDef.empty());
            EXPECT_TRUE(jaRes.sentence.text.find("Show translation") == std::string::npos);
            EXPECT_TRUE(!jaRes.translation.text.empty());

            // Live Phase-2 word alignment on repeated Japanese '現在地' + quoted English 'You are here'
            HighlightedText genSent = parseHighlightMarkers(
                "\xE3\x80\x8C[[\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0]]\xE3\x80\x8D\xE3\x82\x92\xE8\x8B\xB1\xE8\xAA\x9E\xE3\x81\xAB\xE8\xA8\xB3\xE3\x81\x99\xE3\x81\xA8\xE3\x80\x8CYou are here\xE3\x80\x8D\xE3\x81\xA8\xE8\xA6\x8B\xE3\x81\x8B\xE3\x81\x91\xE3\x82\x8B\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0\xE3\x80\x8D\xE8\xA1\xA8\xE7\xA4\xBA\xE3\x81\xAF\xE8\x8B\xB1\xE5\x8D\x98\xE8\xAA\x9E\xE4\xB8\x80\xE3\x81\xA4\xE3\x81\xA7\xE3\x81\xAF\xE7\x84\xA1\xE3\x81\x8B\xE3\x81\xA3\xE3\x81\x9F\xE3\x81\xA8\xE6\x80\x9D\xE3\x81\x84\xE3\x81\xBE\xE3\x81\x99\xE3\x80\x82");
            HighlightedText genTr = parseHighlightMarkers(
                "\xE5\xB0\x86\xE2\x80\x9C[[\xE5\xBD\x93\xE5\x89\x8D\xE4\xBD\x8D\xE7\xBD\xAE]]\xE2\x80\x9D\xE7\xBF\xBB\xE8\xAF\x91\xE6\x88\x90\xE8\x8B\xB1\xE6\x96\x87\xE6\x97\xB6\xE5\xB8\xB8\xE7\x9C\x8B\xE5\x88\xB0\xE7\x9A\x84\xE2\x80\x9CYou are here\xE2\x80\x9D\xE6\xA0\x87\xE8\xAF\x86\xEF\xBC\x8C\xE6\x88\x91\xE6\x83\xB3\xE5\xB9\xB6\xE4\xB8\x8D\xE6\x98\xAF\xE5\x8D\x95\xE4\xB8\xAA\xE8\x8B\xB1\xE6\x96\x87\xE5\x8D\x95\xE8\xAF\x8D\xE3\x80\x82");
            std::vector<WordAlignment> refinedAlign;
            EXPECT_TRUE(AiClient::alignSentencePair(liveCfg, genSent, genTr, refinedAlign, nullptr));
            std::cout << "[LIVE] Japanese Phase-2 align ('現在地' x2): pairs=" << refinedAlign.size() << "\n";
            EXPECT_TRUE(refinedAlign.size() >= 6);
        }
    }
}
