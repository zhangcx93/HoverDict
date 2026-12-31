#include "test_harness.h"

#include "caption/caption_client.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stage2_adapter.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "caption/local_speech_stream.h"
#include "caption/realtime_caption_session.h"
#include "common/config.h"
#include "common/json_lite.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

using namespace hoverdict;

void testRealtimeWireProtocolsAndUpsampler() {
    // 1) WebSocket URL builders (cloud defaults, query escaping, and loopback http -> ws origin)
    {
        EXPECT_EQ(buildGeminiLiveWsUrl("https://generativelanguage.googleapis.com/v1beta", "AIza-test_1"),
                  std::string("wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=AIza-test_1"));
        EXPECT_EQ(buildGeminiLiveWsUrl("http://127.0.0.1:19080/v1beta", "k+1"),
                  std::string("ws://127.0.0.1:19080/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=k%2B1"));
        EXPECT_EQ(buildOpenAiRealtimeWsUrl("https://api.openai.com/v1/chat/completions"),
                  std::string("wss://api.openai.com/v1/realtime?intent=transcription"));
        EXPECT_EQ(buildOpenAiRealtimeWsUrl("http://127.0.0.1:19081/v1"),
                  std::string("ws://127.0.0.1:19081/v1/realtime?intent=transcription"));
        EXPECT_EQ(buildBailianRealtimeWsUrl("https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions", "qwen-audio-3.1-asr-flash-streaming"),
                  std::string("wss://dashscope.aliyuncs.com/api-ws/v1/inference"));
        EXPECT_EQ(buildBailianRealtimeWsUrl("https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions", ""),
                  std::string("wss://dashscope.aliyuncs.com/api-ws/v1/inference"));
        EXPECT_EQ(buildBailianRealtimeWsUrl("http://127.0.0.1:19082/compatible-mode/v1", "qwen3.8-livetranslate-flash-realtime"),
                  std::string("ws://127.0.0.1:19082/api-ws/v1/realtime?model=qwen3.8-livetranslate-flash-realtime"));
        EXPECT_EQ(mapTargetLanguageToBailianLiveTranslateCode("Simplified Chinese"), std::string("zh"));
        EXPECT_EQ(mapTargetLanguageToBailianLiveTranslateCode("Traditional Chinese"), std::string(""));
        EXPECT_EQ(mapTargetLanguageToBailianLiveTranslateCode("Japanese"), std::string("ja"));
    }

    // 2) Gemini Tier 0 / Tier 1 / Manual-VAD / LiveTranslate & OpenAI setup JSONs (consolidated, 0 duplicates)
    {
        const auto cleanLangs = sanitizeGeminiLanguageCodes({ " cmn-Hans-CN ", "en-US", "CMN-hans-cn", "bad/code", "ja-JP", "ko-KR" });
        EXPECT_EQ(cleanLangs.size(), static_cast<size_t>(3));
        if (cleanLangs.size() == 3u) {
            EXPECT_EQ(cleanLangs[0], std::string("cmn-Hans-CN"));
            EXPECT_EQ(cleanLangs[1], std::string("en-US"));
            EXPECT_EQ(cleanLangs[2], std::string("ja-JP"));
        }

        // Default Tier 0 setup: empty languageCodes[], case-insensitive customVocabulary dedup, START_SENSITIVITY_HIGH only
        JsonValue gTier0;
        EXPECT_TRUE(JsonValue::parse(
            buildGeminiLiveSetupJson("gemini-transcribe-live-1", true, false, "ignored_handle",
                                     "Wolfram, Ruliad; wolfram\xEF\xBC\x8C""Cellular Automata"), gTier0));
        const auto& s0 = gTier0.get("setup");
        EXPECT_EQ(s0.get("model").asString(), std::string("models/gemini-transcribe-live-1"));
        EXPECT_EQ(s0.get("generationConfig").get("responseModalities").asArray()[0].asString(), std::string("TEXT"));
        EXPECT_FALSE(s0.get("inputAudioTranscription").has("mode"));
        EXPECT_TRUE(s0.get("inputAudioTranscription").get("languageCodes").isArray());
        EXPECT_EQ(s0.get("inputAudioTranscription").get("languageCodes").asArray().size(), static_cast<size_t>(0));
        const auto& vocab0 = s0.get("inputAudioTranscription").get("customVocabulary").asArray();
        EXPECT_EQ(vocab0.size(), static_cast<size_t>(3));
        if (vocab0.size() == 3u) {
            EXPECT_EQ(vocab0[0].asString(), std::string("Wolfram"));
            EXPECT_EQ(vocab0[1].asString(), std::string("Ruliad"));
            EXPECT_EQ(vocab0[2].asString(), std::string("Cellular Automata"));
        }
        const auto& aad0 = s0.get("realtimeInputConfig").get("automaticActivityDetection");
        EXPECT_EQ(aad0.get("startOfSpeechSensitivity").asString(), std::string("START_SENSITIVITY_HIGH"));
        EXPECT_EQ(aad0.get("endOfSpeechSensitivity").asString(), std::string("END_SENSITIVITY_LOW"));
        EXPECT_EQ(aad0.get("silenceDurationMs").asInt(), 1000);
        EXPECT_FALSE(aad0.has("prefixPaddingMs"));
        EXPECT_FALSE(s0.has("sessionResumption"));
        EXPECT_FALSE(s0.has("contextWindowCompression"));
        EXPECT_FALSE(s0.has("systemInstruction"));

        // Chinese languageCodes + >260-byte 20-term UTF-8 customVocabulary on Tier 0 vs Tier 1 minimal fallback
        const std::string richZhVocab =
            "HoverDict, DeepSeek, \xE6\x99\xBA\xE8\xB0\xB1, \xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B, "
            "\xE9\x80\x9A\xE4\xB9\x89\xE5\x8D\x83\xE9\x97\xAE, \xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB, "
            "\xE4\xB8\x8A\xE4\xB8\x8B\xE6\x96\x87\xE7\xAA\x97\xE5\x8F\xA3, \xE9\x9F\xB3\xE7\xB4\xA0\xE5\xAF\xB9\xE9\xBD\x90, "
            "\xE5\x90\x8C\xE9\x9F\xB3\xE8\xAF\x8D\xE7\xBA\xA0\xE9\x94\x99, \xE5\xA4\x9A\xE6\xA8\xA1\xE6\x80\x81\xE7\x90\x86\xE8\xA7\xA3, "
            "\xE5\x90\x91\xE9\x87\x8F\xE6\x95\xB0\xE6\x8D\xAE\xE5\xBA\x93, \xE6\xA3\x80\xE7\xB4\xA2\xE5\xA2\x9E\xE5\xBC\xBA\xE7\x94\x9F\xE6\x88\x90, "
            "\xE6\xB3\xA8\xE6\x84\x8F\xE5\x8A\x9B\xE6\x9C\xBA\xE5\x88\xB6, \xE9\x87\x8F\xE5\x8C\x96\xE5\x8E\x8B\xE7\xBC\xA9, "
            "\xE5\xBE\xAE\xE8\xB0\x83\xE6\x8E\xA8\xE7\x90\x86, \xE6\x9C\xAC\xE5\x9C\xB0\xE9\x83\xA8\xE7\xBD\xB2, "
            "\xE4\xBD\x8E\xE5\xBB\xB6\xE8\xBF\x9F\xE6\xB5\x81\xE5\xBC\x8F, \xE7\xAB\xAF\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86, "
            "\xE6\x96\x87\xE6\x9C\xAC\xE5\x88\x86\xE8\xAF\x8D, \xE7\x9F\xA5\xE8\xAF\x86\xE5\x9B\xBE\xE8\xB0\xB1";
        EXPECT_TRUE(richZhVocab.size() > 260u);

        JsonValue zhTier0, zhTier1, gManual;
        EXPECT_TRUE(JsonValue::parse(
            buildGeminiLiveSetupJson("gemini-transcribe-live-1", true, false, "", richZhVocab, { "cmn-Hans-CN", "en-US" }), zhTier0));
        const auto& iatZh = zhTier0.get("setup").get("inputAudioTranscription");
        EXPECT_EQ(iatZh.get("languageCodes").asArray().size(), static_cast<size_t>(2));
        EXPECT_EQ(iatZh.get("customVocabulary").asArray().size(), static_cast<size_t>(20));
        EXPECT_EQ(iatZh.get("customVocabulary").asArray().back().asString(), std::string("\xE7\x9F\xA5\xE8\xAF\x86\xE5\x9B\xBE\xE8\xB0\xB1"));

        EXPECT_TRUE(JsonValue::parse(
            buildGeminiLiveSetupJson("gemini-transcribe-live-1", true, true, "", richZhVocab, { "cmn-Hans-CN", "en-US" }), zhTier1));
        EXPECT_EQ(zhTier1.get("setup").get("inputAudioTranscription").get("languageCodes").asArray().size(), static_cast<size_t>(0));
        EXPECT_FALSE(zhTier1.get("setup").get("inputAudioTranscription").has("customVocabulary"));
        EXPECT_FALSE(zhTier1.get("setup").has("realtimeInputConfig"));

        EXPECT_TRUE(JsonValue::parse(
            buildGeminiLiveSetupJson("gemini-transcribe-live-1", true, false, "", "", {}, true), gManual));
        EXPECT_TRUE(gManual.get("setup").get("realtimeInputConfig").get("automaticActivityDetection").get("disabled").asBool(false));
        EXPECT_EQ(buildGeminiLiveAudioStreamEndJson(), std::string("{\"realtimeInput\":{\"audioStreamEnd\":true}}"));
        EXPECT_EQ(buildGeminiLiveActivityStartJson(), std::string("{\"realtimeInput\":{\"activityStart\":{}}}"));
        EXPECT_EQ(buildGeminiLiveActivityEndJson(), std::string("{\"realtimeInput\":{\"activityEnd\":{}}}"));

        // GeminiLiveTranslate Tier 0 & Tier 1 minimal setup
        JsonValue ltFull, ltMin;
        EXPECT_TRUE(JsonValue::parse(
            buildGeminiLiveTranslateSetupJson(
                "gemini-4-live-translate", "zh-Hans", false, "resump-handle-9", "Sergniaz, Abyss",
                "Context: Genshin cutscene. Glossary: Sergniaz=\xE7\x91\x9F\xE6\xA0\xBC\xE5\xB0\xBC\xE4\xBA\x9A\xE5\x85\xB9"),
            ltFull));
        const auto& slt = ltFull.get("setup");
        EXPECT_EQ(slt.get("model").asString(), std::string("models/gemini-4-live-translate"));
        EXPECT_EQ(slt.get("generationConfig").get("responseModalities").asArray()[0].asString(), std::string("AUDIO"));
        EXPECT_EQ(slt.get("generationConfig").get("translationConfig").get("targetLanguageCode").asString(), std::string("zh-Hans"));
        EXPECT_FALSE(slt.get("generationConfig").get("translationConfig").get("echoTargetLanguage").asBool(true));
        EXPECT_TRUE(slt.get("outputAudioTranscription").isObject());
        EXPECT_EQ(slt.get("inputAudioTranscription").get("customVocabulary").asArray().size(), static_cast<size_t>(2));
        EXPECT_TRUE(slt.get("systemInstruction").get("parts").asArray()[0].get("text").asString().find("Context: Genshin cutscene.") != std::string::npos);
        EXPECT_EQ(slt.get("sessionResumption").get("handle").asString(), std::string("resump-handle-9"));
        EXPECT_TRUE(slt.get("contextWindowCompression").get("slidingWindow").isObject());

        EXPECT_TRUE(JsonValue::parse(
            buildGeminiLiveTranslateSetupJson("gemini-4-live-translate", "ja", true, "h2", "Vocab", "Gloss"), ltMin));
        EXPECT_FALSE(ltMin.get("setup").get("inputAudioTranscription").has("customVocabulary"));
        EXPECT_FALSE(ltMin.get("setup").has("contextWindowCompression"));
        EXPECT_EQ(ltMin.get("setup").get("sessionResumption").get("handle").asString(), std::string("h2"));

        // OpenAI Realtime setup (manual commit vs server_vad) & audio control frames
        JsonValue oMan, oVad;
        EXPECT_TRUE(JsonValue::parse(buildOpenAiRealtimeSetupJson("gpt-live-transcribe", false, "Overwatch, MAX"), oMan));
        EXPECT_EQ(oMan.get("type").asString(), std::string("session.update"));
        EXPECT_EQ(oMan.get("session").get("type").asString(), std::string("transcription"));
        const auto& oIn = oMan.get("session").get("audio").get("input");
        EXPECT_EQ(oIn.get("format").get("rate").asInt(), 24000);
        EXPECT_EQ(oIn.get("transcription").get("model").asString(), std::string("gpt-live-transcribe"));
        EXPECT_EQ(oIn.get("transcription").get("prompt").asString(), std::string("Overwatch, MAX"));
        EXPECT_TRUE(oIn.get("turn_detection").isNull());

        EXPECT_TRUE(JsonValue::parse(buildOpenAiRealtimeSetupJson("gpt-4o-mini-transcribe", true), oVad));
        EXPECT_EQ(oVad.get("session").get("audio").get("input").get("turn_detection").get("type").asString(), std::string("server_vad"));
        EXPECT_EQ(buildOpenAiRealtimeAudioCommitJson(), std::string("{\"type\":\"input_audio_buffer.commit\"}"));

        // Bailian Streaming ASR (`qwen-audio-3.1-asr-flash-streaming` run-task/continue-task/finish-task) & LiveTranslate setup JSONs
        JsonValue blRunTask, blContTask, blRunSingleLang, blFinTask, blAsr1, blLt;
        const std::string tid = makeBailianInferenceTaskId();
        EXPECT_EQ(tid.size(), static_cast<size_t>(32));
        const std::string blCtxText = "Topic: Korean PUBG stream. Terms: HoverDict, 通义千问; 태종, this phrase has far too many words for hotword.";
        EXPECT_TRUE(JsonValue::parse(
            buildBailianInferenceRunTaskJson("qwen-audio-3.1-asr-flash-streaming", tid, false,
                                             blCtxText,
                                             { "cmn-Hans-CN", "en-US", "ja-JP" }), blRunTask));
        EXPECT_EQ(blRunTask.get("header").get("action").asString(), std::string("run-task"));
        EXPECT_EQ(blRunTask.get("header").get("task_id").asString(), tid);
        EXPECT_EQ(blRunTask.get("header").get("streaming").asString(), std::string("duplex"));
        const auto& blPl = blRunTask.get("payload");
        EXPECT_EQ(blPl.get("model").asString(), std::string("qwen-audio-3.1-asr-flash-streaming"));
        EXPECT_EQ(blPl.get("parameters").get("format").asString(), std::string("pcm"));
        EXPECT_EQ(blPl.get("parameters").get("sample_rate").asInt(), 16000);
        EXPECT_TRUE(blPl.get("parameters").get("heartbeat").asBool(false));
        EXPECT_FALSE(blPl.get("parameters").get("semantic_punctuation_enabled").asBool(true));
        EXPECT_EQ(blPl.get("parameters").get("max_sentence_silence").asInt(), 380);
        EXPECT_FALSE(blPl.get("parameters").has("vad_model"));
        EXPECT_FALSE(blPl.get("parameters").has("speech_noise_threshold"));
        EXPECT_FALSE(blPl.get("parameters").has("context"));
        EXPECT_TRUE(blPl.get("parameters").get("multi_threshold_mode_enabled").asBool(false));
        EXPECT_FALSE(blPl.get("parameters").has("language_hints")); // >=2 OCR langs omits hint so Korean/multilingual auto-detects
        EXPECT_EQ(blPl.get("parameters").get("vocabulary").get("HoverDict").asInt(), 4);
        EXPECT_EQ(blPl.get("parameters").get("vocabulary").get("通义千问").asInt(), 4);
        EXPECT_EQ(blPl.get("parameters").get("vocabulary").get("태종").asInt(), 4);
        EXPECT_FALSE(blPl.get("parameters").get("vocabulary").has("this phrase has far too many words for hotword"));
        const auto& blInCtx = blPl.get("input").get("context");
        EXPECT_TRUE(blInCtx.isArray() && blInCtx.asArray().size() == 1u);
        EXPECT_EQ(blInCtx.asArray()[0].get("role").asString(), std::string("user"));
        EXPECT_EQ(blInCtx.asArray()[0].get("content").asArray()[0].get("type").asString(), std::string("input_text"));
        EXPECT_EQ(blInCtx.asArray()[0].get("content").asArray()[0].get("text").asString(), blCtxText);

        EXPECT_TRUE(JsonValue::parse(
            buildBailianInferenceContinueTaskJson(tid, "Topic: PUBG rotation. Terms: 2층, 연막"), blContTask));
        EXPECT_EQ(blContTask.get("header").get("action").asString(), std::string("continue-task"));
        EXPECT_EQ(blContTask.get("header").get("task_id").asString(), tid);
        EXPECT_EQ(blContTask.get("payload").get("input").get("context").asArray()[0]
                      .get("content").asArray()[0].get("text").asString(),
                  std::string("Topic: PUBG rotation. Terms: 2층, 연막"));

        EXPECT_TRUE(JsonValue::parse(
            buildBailianInferenceRunTaskJson("qwen-audio-3.1-asr-flash-streaming", tid, false, "", { "ko-KR" }), blRunSingleLang));
        EXPECT_EQ(blRunSingleLang.get("payload").get("parameters").get("language_hints").asArray().size(), static_cast<size_t>(1));
        EXPECT_EQ(blRunSingleLang.get("payload").get("parameters").get("language_hints").asArray()[0].asString(), std::string("ko"));
        EXPECT_TRUE(JsonValue::parse(buildBailianInferenceFinishTaskJson(tid), blFinTask));
        EXPECT_EQ(blFinTask.get("header").get("action").asString(), std::string("finish-task"));
        EXPECT_EQ(blFinTask.get("header").get("task_id").asString(), tid);

        EXPECT_TRUE(JsonValue::parse(
            buildBailianAsrRealtimeSetupJson("qwen3-asr-flash-realtime", true, false, "HoverDict, Qwen4", { "ja-JP" }), blAsr1));
        EXPECT_EQ(blAsr1.get("session").get("sample_rate").asInt(), 16000);
        EXPECT_EQ(blAsr1.get("session").get("input_audio_transcription").get("language").asString(), std::string("ja"));

        EXPECT_TRUE(JsonValue::parse(
            buildBailianLiveTranslateSetupJson(
                "qwen3.8-livetranslate-flash-realtime", "zh", false,
                "Context: AI demo. Glossary (use these exact translations when heard): HoverDict -> \xE6\x82\xAC\xE8\xAF\x8D; Bailian=\xE7\x99\xBE\xE7\x82\xBC"),
            blLt));
        EXPECT_EQ(blLt.get("session").get("output_modalities").asArray()[0].asString(), std::string("text"));
        EXPECT_EQ(blLt.get("session").get("audio").get("input").get("format").get("sample_rate").asInt(), 16000);
        EXPECT_FALSE(blLt.get("session").get("audio").get("input").has("turn_detection"));
        const auto& phrases = blLt.get("session").get("translation").get("corpus").get("phrases");
        EXPECT_TRUE(phrases.isObject());
        EXPECT_EQ(phrases.get("HoverDict").asString(), std::string("\xE6\x82\xAC\xE8\xAF\x8D"));
        EXPECT_EQ(phrases.get("Bailian").asString(), std::string("\xE7\x99\xBE\xE7\x82\xBC"));
    }

    // 3) Parameterized parseGeminiLiveServerMessage & parseOpenAiRealtimeServerMessage tables
    {
        struct GemCase {
            std::string json;
            bool setup = false;
            bool goAway = false;
            bool turnComp = false;
            bool genComp = false;
            bool inFin = false;
            bool outFin = false;
            bool vaStart = false;
            bool vaEnd = false;
            bool hasOff = false;
            uint64_t offMs = 0;
            const char* interim = "";
            const char* finalTxt = "";
            const char* inLang = "";
            const char* outTxt = "";
            const char* handle = "";
            uint32_t promptTok = 0;
            uint32_t totalTok = 0;
        };
        const std::vector<GemCase> gemCases = {
            { "{\"setupComplete\":{}}", true },
            { "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Hello world\",\"languageCode\":\"en\"}},"
              "\"sessionResumptionUpdate\":{\"newHandle\":\"h99\",\"resumable\":true},\"goAway\":{\"timeLeft\":\"45s\"}}",
              false, true, false, false, false, false, false, false, false, 0, "Hello world", "", "en", "", "h99", 0, 0 },
            { "{\"serverContent\":{\"inputTranscription\":{\"text\":\" never stopped [catch-up>\",\"languageCode\":\"en\",\"finished\":true},"
              "\"turnComplete\":true}}",
              false, false, true, false, true, false, false, false, false, 0, "", " never stopped ", "en", "", "", 0, 0 },
            { "{\"serverContent\":{\"generationComplete\":true,\"outputTranscription\":{\"text\":\"done. [pace>\",\"finished\":true}}}",
              false, false, false, true, false, true, false, false, false, 0, "", "", "", "done. ", "", 0, 0 },
            { "{\"voiceActivity\":{\"type\":\"ACTIVITY_START\",\"audioOffset\":\"12s\"}}",
              false, false, false, false, false, false, true, false, true, 12000ULL },
            { "{\"voiceActivity\":{\"voiceActivityType\":\"ACTIVITY_END\",\"audioOffset\":\"95.080s\"}}",
              false, false, false, false, false, false, false, true, true, 95080ULL },
            { "{\"voiceActivity\":{\"type\":\"ACTIVITY_END\",\"audioOffset\":\"-1.0s\"}}",
              false, false, false, false, false, false, false, true, false, 0ULL },
            { "{\"serverContent\":{\"inputTranscription\":{\"text\":\"Hi.\",\"languageCode\":\"zh\"}},"
              "\"usageMetadata\":{\"promptTokenCount\":165,\"responseTokenCount\":14,\"totalTokenCount\":179}}",
              false, false, false, false, false, false, false, false, false, 0, "", "Hi.", "zh", "", "", 165u, 179u },
            { "{\"usageMetadata\":{\"promptTokenCount\":40,\"candidatesTokenCount\":15}}",
              false, false, false, false, false, false, false, false, false, 0, "", "", "", "", "", 40u, 55u },
        };
        for (const auto& tc : gemCases) {
            GeminiLiveServerEvent ev;
            EXPECT_TRUE(parseGeminiLiveServerMessage(tc.json, ev));
            EXPECT_EQ(ev.isSetupComplete, tc.setup);
            EXPECT_EQ(ev.isGoAway, tc.goAway);
            EXPECT_EQ(ev.turnComplete, tc.turnComp);
            EXPECT_EQ(ev.generationComplete, tc.genComp);
            EXPECT_EQ(ev.inputFinished, tc.inFin);
            EXPECT_EQ(ev.outputFinished, tc.outFin);
            EXPECT_EQ(ev.voiceActivityStart, tc.vaStart);
            EXPECT_EQ(ev.voiceActivityEnd, tc.vaEnd);
            EXPECT_EQ(ev.hasVoiceActivityOffset, tc.hasOff);
            EXPECT_EQ(ev.voiceActivityOffsetMs, tc.offMs);
            EXPECT_EQ(ev.interimText, std::string(tc.interim));
            EXPECT_EQ(ev.finalText, std::string(tc.finalTxt));
            EXPECT_EQ(ev.inputLanguageCode, std::string(tc.inLang));
            EXPECT_EQ(ev.outputTransText, std::string(tc.outTxt));
            EXPECT_EQ(ev.resumptionHandle, std::string(tc.handle));
            EXPECT_EQ(ev.usagePromptTokens, tc.promptTok);
            EXPECT_EQ(ev.usageTotalTokens, tc.totalTok);
        }

        // Fast-path >1KB 24kHz audio-only modelTurn skip + UTF-8 token estimator
        GeminiLiveServerEvent audioEv;
        const std::string bigAudio =
            "{\"serverContent\":{\"modelTurn\":{\"parts\":[{\"inlineData\":{\"mimeType\":\"audio/pcm;rate=24000\",\"data\":\"" +
            std::string(4096, 'A') + "\"}}]}}}";
        EXPECT_TRUE(parseGeminiLiveServerMessage(bigAudio, audioEv));
        EXPECT_TRUE(audioEv.hasModelOutput && !audioEv.hasInputTransObj && !audioEv.hasOutputTransObj);
        EXPECT_TRUE(estimateCaptionUtf8Tokens("\xEC\x95\x84 \xEC\x9A\xB0\xEB\xA6\xAC \xEB\x98\x90 \xEB\xB6\x80\xEC\xA0\x95\xEC\xA0\x81\xEC\x9D\xB8 \xEC\x98\xA4\xEC\x84\xB8\xEC\xA7\x84 \xEC\x99\x94\xEB\x84\xA4.") >= 15u);

        struct OaiCase {
            const char* json;
            const char* type;
            const char* itemId;
            const char* delta;
            const char* transcript;
            const char* errCode;
        };
        const OaiCase oaiCases[] = {
            { "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"it1\",\"delta\":\"fast \"}",
              "conversation.item.input_audio_transcription.delta", "it1", "fast ", "", "" },
            { "{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"it1\",\"transcript\":\"fast speech.\"}",
              "conversation.item.input_audio_transcription.completed", "it1", "", "fast speech.", "" },
            { "{\"type\":\"conversation.item.input_audio_transcription.failed\",\"item_id\":\"it_bad\","
              "\"error\":{\"code\":\"audio_too_short\",\"message\":\"Audio too short\"}}",
              "conversation.item.input_audio_transcription.failed", "it_bad", "", "", "audio_too_short" },
        };
        for (const auto& oc : oaiCases) {
            OpenAiRealtimeServerEvent oev;
            EXPECT_TRUE(parseOpenAiRealtimeServerMessage(oc.json, oev));
            EXPECT_EQ(oev.type, std::string(oc.type));
            EXPECT_EQ(oev.itemId, std::string(oc.itemId));
            EXPECT_EQ(oev.delta, std::string(oc.delta));
            EXPECT_EQ(oev.transcript, std::string(oc.transcript));
            EXPECT_EQ(oev.errorCode, std::string(oc.errCode));
        }

        // Bailian `.text` (`text + stash` full-interim replace) & `response.done` cumulative `usage.total_tokens`
        OpenAiRealtimeServerEvent blTxtEv, blUsageEv;
        EXPECT_TRUE(parseOpenAiRealtimeServerMessage(
            R"({"type":"conversation.item.input_audio_transcription.text","item_id":"it_bl","language":"en","text":"Hello ","stash":"HoverDict"})",
            blTxtEv));
        EXPECT_TRUE(blTxtEv.isFullInterimReplace);
        EXPECT_EQ(blTxtEv.stablePrefix, std::string("Hello "));
        EXPECT_EQ(blTxtEv.delta, std::string("Hello HoverDict"));
        EXPECT_EQ(blTxtEv.languageCode, std::string("en"));

        EXPECT_TRUE(parseOpenAiRealtimeServerMessage(
            R"({"type":"response.done","response":{"usage":{"total_tokens":345}}})", blUsageEv));
        EXPECT_EQ(blUsageEv.usageTotalTokens, 345u);
    }

    // 4) Causal Upsampler16kTo24k + odd-sample flushTail
    {
        Upsampler16kTo24k up;
        std::vector<int16_t> in1600(1600, 900), out24k;
        up.process(in1600.data(), in1600.size(), out24k);
        EXPECT_EQ(out24k.size(), static_cast<size_t>(2400));
        EXPECT_FALSE(up.hasPendingOdd);

        up.reset();
        std::vector<int16_t> in161(161, 1200);
        up.process(in161.data(), in161.size(), out24k);
        EXPECT_EQ(out24k.size(), static_cast<size_t>(240));
        EXPECT_TRUE(up.hasPendingOdd);
        up.flushTail(out24k);
        EXPECT_EQ(out24k.size(), static_cast<size_t>(3));
        EXPECT_TRUE(!up.hasPendingOdd && !up.hasPrev);
    }
}

void testRealtimeInterimStabilizerInvariants() {
    // 1) Gemini punctuation-insensitive LA-2-Distinct + warmup-only 400ms heartbeat dwell
    {
        RealtimeInterimStabilizer gemStab;
        // Heartbeat duplicate of CoT burst (<400ms or after reset) must NEVER emit
        EXPECT_FALSE(gemStab.feedText("*   **Step 1: Find the first occurrence of 'a'.**", 2u, 2u, 1000ULL).changed);
        EXPECT_FALSE(gemStab.feedText("*   **Step 1: Find the first occurrence of 'a'.**", 2u, 2u, 1200ULL).changed);
        // Distinct CoT resampling >2 tokens back must NEVER emit (even if repeated at len(hist) > 1!)
        EXPECT_FALSE(gemStab.feedText("*   **Step 1: Find the number of digits in $N$.**", 2u, 2u, 1400ULL).changed);
        EXPECT_FALSE(gemStab.feedText("*   **Step 1: Calculate the number of digits in $N$.**", 2u, 2u, 1600ULL).changed);
        EXPECT_FALSE(gemStab.feedText("*   **Step 1: Calculate the number of digits in $N$.**", 2u, 2u, 2200ULL).changed);
        // Real speech confirms on 2nd distinct hypothesis and NEVER stalls on interior comma drop/insert!
        EXPECT_FALSE(gemStab.feedText("in Sweden, and also", 2u, 2u, 2500ULL).changed);
        const auto g1 = gemStab.feedText("in Sweden and also Sweden's Crown", 2u, 2u, 2800ULL);
        EXPECT_TRUE(g1.changed && g1.emittedText == "in Sweden and also");
        const auto g2 = gemStab.feedText("in Sweden and also Sweden's Crown Princess", 2u, 2u, 3100ULL);
        EXPECT_TRUE(g2.changed && g2.emittedText == "in Sweden and also Sweden's Crown");
        EXPECT_FALSE(gemStab.feedText("in Sweden", 2u, 2u, 3400ULL).changed);

        // Warmup-only 400ms dwell rescues steady 1-key short turns without letting <400ms duplicates leak
        RealtimeInterimStabilizer dwellStab;
        EXPECT_FALSE(dwellStab.feedText("\xE4\xBD\x9C\xE4\xB8\xBA", 2u, 2u, 1000ULL, 400ULL).changed);
        EXPECT_FALSE(dwellStab.feedText("\xE4\xBD\x9C\xE4\xB8\xBA", 2u, 2u, 1350ULL, 400ULL).changed);
        const auto d1 = dwellStab.feedText("\xE4\xBD\x9C\xE4\xB8\xBA", 2u, 2u, 1450ULL, 400ULL);
        EXPECT_TRUE(d1.changed && d1.emittedText == "\xE4\xBD\x9C\xE4\xB8\xBA");
    }

    // 2) Per-socket B6 tail-bleed suppressor (lag=1..5 suffix, near-tail, clause replay, socket reset)
    {
        RealtimeTailBleedFilter bf;
        bf.recordFinalTurn("I wanted to become an explorer.");
        EXPECT_EQ(bf.stripInterimBleed(" explorer"), std::string(""));
        EXPECT_EQ(bf.stripInterimBleed(" explorer and I started sailing"), std::string("and I started sailing"));
        bf.recordFinalTurn("And I started sailing and then you realize to discover new island is pretty unlikely.");
        EXPECT_EQ(bf.stripInterimBleed(" discover new island so. I switched"), std::string("so. I switched"));

        // 5-turn stuck CJK suffix ('世界上') + lag-2..5 dist_end==1 ('世界')
        bf.reset();
        bf.recordFinalTurn("\xE6\x98\xAF\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE8\xBF\x99\xE4\xB8\xAA\xE4\xB8\x96\xE7\x95\x8C\xE4\xB8\x8A");
        bf.recordFinalTurn("\xE6\x9C\x80\xE9\x87\x8D\xE8\xA6\x81\xE7\x9A\x84\xE6\xA0\xB9\xE3\x80\x82");
        bf.recordFinalTurn("\xE4\xBD\xA0\xE4\xB8\x80\xE5\xAE\x9A\xE8\x83\xBD\xE6\x89\xBE\xE5\x88\xB0\xE4\xBB\x96\xE7\x9A\x84\xE3\x80\x82");
        EXPECT_EQ(bf.stripInterimBleed("\xE4\xB8\x96\xE7\x95\x8C\xE4\xB8\x8A\xE5\x8D\x83\xE4\xB8\x87\xE4\xB8\x8D\xE8\xA6\x81\xE6\x94\xBE\xE5\xBC\x83"),
                  std::string("\xE5\x8D\x83\xE4\xB8\x87\xE4\xB8\x8D\xE8\xA6\x81\xE6\x94\xBE\xE5\xBC\x83"));
        EXPECT_EQ(bf.stripInterimBleed("\xE4\xB8\x96\xE7\x95\x8C\xE4\xBD\xA0\xE4\xB8\x80\xE5\xAE\x9A"),
                  std::string("\xE4\xBD\xA0\xE4\xB8\x80\xE5\xAE\x9A"));
        bf.reset();
        EXPECT_EQ(bf.stripInterimBleed("\xE4\xB8\x96\xE7\x95\x8C\xE4\xB8\x8A\xE5\xA5\xBD"), std::string("\xE4\xB8\x96\xE7\x95\x8C\xE4\xB8\x8A\xE5\xA5\xBD"));
    }

    // 3) Bailian E_c20 token-unit stabilizer: BPE-immune streaming, 'Это' blocked, >=20cp LA-3 splice block, non-shrinking fixed floor
    {
        // BPE subword re-merge ('U'|'nder'|'standing' -> 'Understanding') must stream smoothly on Frame 2!
        RealtimeInterimStabilizer blBpe;
        EXPECT_FALSE(blBpe.feedBailianWords("I'm", { { "I'm", false } }).changed);
        EXPECT_FALSE(blBpe.feedBailianWords("Understanding", { { "U", false }, { "nder", false }, { "standing", false } }).changed);
        const auto b0 = blBpe.feedBailianWords("Understanding how the brain", { { "U", false }, { "nder", false }, { "standing", false }, { " how", false }, { " the", false }, { " brain", false } });
        EXPECT_TRUE(b0.changed && b0.emittedText == "Understanding");
        const auto b1 = blBpe.feedBailianWords("Understanding how the brain works", { { "Understanding", false }, { " how", false }, { " the", false }, { " brain", false }, { " works", false } });
        EXPECT_TRUE(b1.changed && b1.emittedText == "Understanding how the brain");

        // 3-char Cyrillic wrong-script 'Это' (6 UTF-8 bytes, 3 codepoints < 4!) must NOT emit!
        RealtimeInterimStabilizer blCyr;
        EXPECT_FALSE(blCyr.feedBailianWords("\xD0\xAD\xD1\x82\xD0\xBE", { { "\xD0\xAD\xD1\x82\xD0\xBE", false } }).changed);
        EXPECT_FALSE(blCyr.feedBailianWords("\xD0\xAD\xD1\x82\xD0\xBE \xEA\xB7\xB8 1", { { "\xD0\xAD\xD1\x82\xD0\xBE", false }, { " \xEA\xB7\xB8", false }, { " 1", false } }).changed);

        // Non-shrinking `fixed: true` floor: Frame 0 fixed confirms immediately, smooth LA-2 extends on Frame 1,
        // and a shorter lagging `fixed` prefix NEVER shrinks a longer emitted caption backwards!
        RealtimeInterimStabilizer blFixed;
        const auto bf0 = blFixed.feedBailianWords("Hello. Welcome", { { "Hello.", true }, { " Welcome", false } });
        EXPECT_TRUE(bf0.changed && bf0.emittedText == "Hello." && bf0.stablePrefix == "Hello.");
        const auto bf1 = blFixed.feedBailianWords("Hello. Welcome to Nobel Minds in Stockholm", { { "Hello.", true }, { " Welcome", false } });
        EXPECT_TRUE(bf1.changed && bf1.emittedText == "Hello. Welcome");
        const auto bf2 = blFixed.feedBailianWords("Hello. Welcome to Nobel Minds in Stockholm today", { { "Hello.", true }, { " Welcome", false } });
        EXPECT_TRUE(bf2.changed && bf2.emittedText == "Hello. Welcome to Nobel Minds in Stockholm");
        // Mid-sentence edit dropping LA below 6-char fixedPrefix must NOT shrink 42-char emitted back to "Hello."!
        EXPECT_FALSE(blFixed.feedBailianWords("Hello. Totally different edit", { { "Hello.", true }, { " Totally", false } }).changed);
        EXPECT_EQ(blFixed.emitted(), std::string("Hello. Welcome to Nobel Minds in Stockholm"));

        // `qwen3-asr-flash-realtime` <150ms micro-burst coalescing blocks rapid wrong-script bursts
        RealtimeInterimStabilizer rtBurst;
        EXPECT_FALSE(rtBurst.feedTextWithStablePrefix("\xE5\xA4\x9A\xE5\xA4\x9A", "", 2u, 2u, 1000ULL, 150ULL).changed);
        EXPECT_FALSE(rtBurst.feedTextWithStablePrefix("\xE5\xA4\x9A\xE5\xA4\x9A\xE6\x89\x93", "", 2u, 2u, 1015ULL, 150ULL).changed);
        EXPECT_FALSE(rtBurst.feedTextWithStablePrefix("\xE5\xA4\x9A\xE5\xA4\x9A\xE6\x89\x93\xE4\xB8\xAA\xE5\xB9\xB3", "", 2u, 2u, 1030ULL, 150ULL).changed);

        // Runaway >=6 unfixed BPE subwords in 1 token held back on LA-2 until repaired, plus warmup 400ms heartbeat dwell
        RealtimeInterimStabilizer blSplice;
        const std::vector<BailianWordSpan> spA = {
            { "Korean", false }, { " ag", false }, { "gl", false }, { "ut", false },
            { "inated", false }, { "igh", false }, { "light", false }, { "ing", false }
        };
        std::vector<BailianWordSpan> spB = spA;
        spB.push_back({ " across", false });
        EXPECT_FALSE(blSplice.feedBailianWords("Korean agglutinatedighlighting", spA, 2000).changed);
        const auto spHeld = blSplice.feedBailianWords("Korean agglutinatedighlighting across", spB, 2520);
        EXPECT_TRUE(spHeld.changed && spHeld.emittedText == "Korean");

        blSplice.reset();
        EXPECT_FALSE(blSplice.feedBailianWords("\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB5\x8B\xE8\xAF\x95",
            { { "\xE5\xBC\x80\xE5\xA7\x8B", false }, { "\xE6\xB5\x8B\xE8\xAF\x95", false } }, 5000, 400).changed);
        EXPECT_FALSE(blSplice.onBailianHeartbeat(5250, 400).changed);
        const auto hbOk = blSplice.onBailianHeartbeat(5420, 400);
        EXPECT_TRUE(hbOk.changed && hbOk.emittedText == "\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB5\x8B\xE8\xAF\x95");
        EXPECT_FALSE(blSplice.onBailianHeartbeat(5900, 400).changed);
    }
}

void testCaptionDeltaParsersAndLanguageRouting() {
    // 1) Consolidated CaptionLiveDelta (JSON + Helium tagged lines) full & partial parser tables
    {
        struct LiveDeltaCase {
            const char* raw;
            const char* fallbackOrig;
            const char* fallbackPrev;
            bool isFinal;
            bool expectOk;
            bool mergePrev;
            size_t completedCount;
            const char* firstOrigSubstr;
            const char* liveOp;
            const char* liveText;
        };
        const LiveDeltaCase deltaCases[] = {
            { R"({"op":"a","t":" world"})", "Hello world", "", false, true, false, 0u, "", "append", " world" },
            { R"({"op":"s"})", "\xE5\xA5\xBD\xE7\x9A\x84", "", true, true, false, 0u, "", "already_target_lang", "" },
            { "{}", "um", "", false, true, false, 0u, "", "keep", "" },
            { R"({"completed":[],"live_op":"keep","live_t":""})", "um", "", false, true, false, 0u, "", "keep", "" },
            { R"({"c":["\u521d\u7a3f"]})", "Draft line", "", false, true, false, 0u, "", "replace", "\xE5\x88\x9D\xE7\xA8\xBF" },
            { R"({"c":["\u5b8c\u6574\u8bd1\u6587\u3002"]})", "Complete line.", "", true, true, false, 1u, "Complete line.", "keep", "" },
            { R"({"p":1,"c":["\u5408\u5e76\u8bd1\u6587\u3002"]})", "until Friday.", "We postponed", true, true, true, 1u, "We postponed until Friday.", "keep", "" },
            { R"({"p":1,"op":"r","t":"\u5b9e\u65f6\u5408\u5e76"})", "an engineering diploma", "He received", false, true, true, 1u, "He received an engineering diploma", "keep", "" },
            { R"({"p":1,"c":[["Insects.","\u6606\u866b\u3002"],["Did anyone help?","\u6709\u4eba\u5e2e\u5fd9\u5417\uff1f"]]})",
              "Insects. Did anyone help?", "He spent years studying.", true, true, true, 2u, "He spent years studying Insects.", "keep", "" },
            { R"({"c":[["Wait, did they ship it?","\u7b49\u7b49\uff1f"]],"op":"r","t":"\u5bf9\uff0c\u4e0a\u7ebf\u4e86"})",
              "Wait, did they ship it? Yeah, live", "", false, true, false, 1u, "Wait, did they ship it?", "replace", "\xE5\xAF\xB9\xEF\xBC\x8C\xE4\xB8\x8A\xE7\xBA\xBF\xE4\xBA\x86" },
            { "A: world today", "Hello world today", "", false, true, false, 0u, "", "append", " world today" },
            { "A: \xEF\xBC\x8C\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95", "test", "", false, true, false, 0u, "", "append", "\xEF\xBC\x8C\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95" },
            { "T:\xE7\xA1\xAE\xE5\xAE\x9E\xE5\xA6\x82\xE6\xAD\xA4\xE3\x80\x82", "That's true.", "", true, true, false, 1u, "That's true.", "keep", "" },
            { "O:Wait, did they ship it?\nT:\xE7\xAD\x89\xE7\xAD\x89\xEF\xBC\x9F\nR:\xE5\xAF\xB9", "Wait, did they ship it? Yeah", "", false, true, false, 1u, "Wait, did they ship it?", "replace", "\xE5\xAF\xB9" },
            { "P\nO:Hubel and Wiesel in '62.\nT:FULL_ZH\nR:TAIL_ZH", "and Wiesel in '62. Next", "Inspired by in 62.", false, true, true, 1u, "Inspired by", "replace", "TAIL_ZH" },
            { "P\nT: Merged first.\nO: \xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE5\xBC\x80\xE5\xA7\x8B\xE3\x80\x82\nT: Second starts.\n",
              "\xE5\x89\x8D\xE5\x8D\x8A\xE5\x8F\xA5\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE5\xBC\x80\xE5\xA7\x8B\xE3\x80\x82",
              "\xE4\xB8\x8A\xE4\xB8\x80\xE8\xA1\x8C", true, true, true, 2u, "\xE4\xB8\x8A\xE4\xB8\x80\xE8\xA1\x8C", "keep", "" },
            { "```text\n- **O:** Hello there.\n- T\xEF\xBC\x9A\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82\nR: S\n```",
              "Hello there. \xE5\xA5\xBD\xE7\x9A\x84", "", false, true, false, 1u, "Hello there.", "already_target_lang", "" },
            { "K", "um", "", false, true, false, 0u, "", "keep", "" },
            { "S", "\xE5\xA5\xBD\xE7\x9A\x84", "", true, true, false, 0u, "", "already_target_lang", "" },
            { "O: Truncated foreign sentence without T tag", "Truncated foreign sentence without T tag", "", true, false, false, 0u, "", "", "" },
        };
        for (const auto& dc : deltaCases) {
            CaptionLiveDeltaParsed d;
            EXPECT_EQ(parseCaptionLiveDeltaJson(dc.raw, d, dc.fallbackOrig, dc.fallbackPrev, dc.isFinal), dc.expectOk);
            if (!dc.expectOk) continue;
            EXPECT_EQ(d.mergePrev, dc.mergePrev);
            EXPECT_EQ(d.completed.size(), dc.completedCount);
            if (dc.completedCount > 0u && !d.completed.empty()) {
                EXPECT_TRUE(d.completed[0].orig.find(dc.firstOrigSubstr) != std::string::npos);
            }
            EXPECT_EQ(d.liveOp, std::string(dc.liveOp));
            EXPECT_EQ(d.liveText, std::string(dc.liveText));
        }
        // Unspaced CJK P + bare T: + O:/T: slice must NOT eat first char ("第") of line 1
        CaptionLiveDeltaParsed cjkMix;
        EXPECT_TRUE(parseCaptionLiveDeltaJson(
            "P\nT: Merged.\nO: \xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE3\x80\x82\nT: Second.\n",
            cjkMix, "\xE5\x89\x8D\xE5\x8D\x8A\xE5\x8F\xA5\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE3\x80\x82", "\xE4\xB8\x8A\xE8\xA1\x8C", true));
        if (cjkMix.completed.size() == 2u) EXPECT_TRUE(cjkMix.completed[0].orig.find("\xE7\xAC\xAC") == std::string::npos);

        struct LivePartialCase { const char* raw; bool expectOk; const char* op; const char* txt; };
        const LivePartialCase partialCases[] = {
            { R"({"op":"a","t":"ARM\u5904\u7406)", true, "append", "ARM\xE5\xA4\x84\xE7\x90\x86" },
            { R"({"merge_prev":false,"completed":[],"live_op":"append","live_t":"\u6d4b\u8bd5)", true, "append", "\xE6\xB5\x8B\xE8\xAF\x95" },
            { "T:\xE7\xA1\xAE\xE5\xAE\x9E\xE5\xA6\x82", true, "replace", "\xE7\xA1\xAE\xE5\xAE\x9E\xE5\xA6\x82" },
            { "T: Same to you", true, "replace", "Same to you" },
            { R"({"p":1,"c":["\u5408\u5e76)", false, "", "" },
            { R"({"merge_prev":true,"completed":[],"live_op":"append","live_t":"\u6d4b\u8bd5)", false, "", "" },
            { R"({"completed":[{"o":"Hi.","t":"\u55e8\u3002"}],"live_op":"replace","live_t":"\u6211)", false, "", "" },
            { R"({"completed":[],"live_op":"keep","live_t":""})", false, "", "" },
            { "P\nT:\xE5\x90\x88\xE5\xB9\xB6", false, "", "" },
            { "O:First.\nT:\xE7\xAC\xAC\xE4\xB8\x80", false, "", "" },
            { "T: S", false, "", "" },
            { "R: [SA", false, "", "" },
        };
        for (const auto& pc : partialCases) {
            std::string op, txt;
            EXPECT_EQ(tryExtractCaptionLiveDeltaPartial(pc.raw, op, txt), pc.expectOk);
            if (pc.expectOk) {
                EXPECT_EQ(op, std::string(pc.op));
                EXPECT_EQ(txt, std::string(pc.txt));
            }
        }
    }

    // 2) CaptionLocalLines JSON full & partial parser tables
    {
        CaptionLocalLinesParsed lpSame, lpMerge, lpMix;
        EXPECT_TRUE(parseCaptionLocalLinesJson(R"({"same_lang":true,"lines":[]})", lpSame));
        EXPECT_TRUE(lpSame.sameLang && lpSame.lines.empty());

        EXPECT_TRUE(parseCaptionLocalLinesJson(
            R"({"same_lang":false,"merge_prev":true,"lines":[{"o":"He spent years studying insects.","t":"ZH_1"}]})", lpMerge));
        EXPECT_TRUE(!lpMerge.sameLang && lpMerge.mergePrev && lpMerge.lines.size() == 1u);

        EXPECT_TRUE(parseCaptionLocalLinesJson(
            R"({"same_lang":false,"merge_prev":false,"lines":[{"o":"\u597d\u7684\uff0c\u6211\u4eec\u5f00\u59cb\u3002","t":"[SAME]"},{"o":"Let's check latency.","t":"\u6211\u4eec\u770b\u770b\u5ef6\u8fdf\u3002"}]})",
            lpMix));
        EXPECT_TRUE(!lpMix.sameLang && lpMix.lines.size() == 2u);
        if (lpMix.lines.size() == 2u) {
            EXPECT_TRUE(lpMix.lines[0].trans.empty());
            EXPECT_EQ(lpMix.lines[1].orig, std::string("Let's check latency."));
        }

        std::string pT;
        EXPECT_TRUE(tryExtractCaptionLocalLinesPartial(
            R"({"same_lang":false,"merge_prev":false,"lines":[{"o":"Hello world","t":"\u4f60\u597d)", "Hello world", pT));
        EXPECT_EQ(pT, std::string("\xE4\xBD\xA0\xE5\xA5\xBD"));
        EXPECT_FALSE(tryExtractCaptionLocalLinesPartial(
            R"({"same_lang":false,"merge_prev":true,"lines":[{"o":"He studied insects.","t":"\u4ed6)", "Insects.", pT));
        EXPECT_FALSE(tryExtractCaptionLocalLinesPartial(
            R"({"same_lang":false,"lines":[{"o":"First thought.","t":"\u7b2c\u4e00)", "First thought. Second thought right after.", pT));
        EXPECT_FALSE(tryExtractCaptionLocalLinesPartial(R"({"same_lang":true,"lines":[]})", "Hi", pT));
    }

    // 3) Language mappers, vocab significance, script purity, echo/sentinel detection, & Official Gemini options
    {
        EXPECT_EQ(mapTargetLanguageToBcp47("Simplified Chinese"), std::string("zh-Hans"));
        EXPECT_EQ(mapTargetLanguageToBcp47("Traditional Chinese"), std::string("zh-Hant"));
        EXPECT_EQ(mapTargetLanguageToBcp47("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"), std::string("ja"));
        EXPECT_EQ(mapTargetLanguageToBcp47("\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4"), std::string("ko"));
        EXPECT_EQ(mapTargetLanguageToBcp47("Espa\xC3\xB1ol"), std::string("es"));
        EXPECT_EQ(mapTargetLanguageToBcp47("T\xC3\xBCrk\xC3\xA7" "e"), std::string("tr"));
        EXPECT_EQ(mapTargetLanguageToBcp47("English"), std::string("en"));
        EXPECT_EQ(mapTargetLanguageToBcp47("pt-BR"), std::string("pt-BR"));
        EXPECT_TRUE(mapTargetLanguageToBcp47("Elvish Klingon Dialect").empty());

        EXPECT_TRUE(bcp47MatchesTargetLanguage("zh", "zh-Hans"));
        EXPECT_TRUE(bcp47MatchesTargetLanguage("cmn-Hans-CN", "zh-Hans"));
        EXPECT_FALSE(bcp47MatchesTargetLanguage("zh-TW", "zh-Hans"));
        EXPECT_EQ(mapQwenAsrLanguageHeaderToBcp47("language Chinese"), std::string("zh"));
        EXPECT_EQ(mapQwenAsrLanguageHeaderToBcp47("language Cantonese"), std::string("yue"));
        EXPECT_EQ(mapQwenAsrLanguageHeaderToBcp47("language English"), std::string("en"));
        EXPECT_TRUE(mapQwenAsrLanguageHeaderToBcp47("language None").empty());
        EXPECT_FALSE(bcp47MatchesTargetLanguage(mapQwenAsrLanguageHeaderToBcp47("language Cantonese"), "zh-Hans"));

        EXPECT_TRUE(isSignificantRealtimeVocabUpdate("", "Roadhog"));
        EXPECT_FALSE(isSignificantRealtimeVocabUpdate(
            "Day of the Dead, Tren Maya, panteon, ofrenda, difunto, velar",
            "Day of the Dead, Tren Maya, panteon, ofrenda, difunto, velar, Arturo"));
        EXPECT_TRUE(isSignificantRealtimeVocabUpdate("A, B, C, D, E", "A, B, X, Y, Z, W"));

        const std::string thai = "\xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5\xE0\xB8\x84\xE0\xB8\xA3\xE0\xB8\xB1\xE0\xB8\x9A \xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\x99\xE0\xB8\x99\xE0\xB8\xB5\xE0\xB9\x89";
        const std::string hindi = "\xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87 \xE0\xA4\xA6\xE0\xA5\x8B\xE0\xA4\xB8\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x8B\xE0\xA4\x82";
        const std::string hebrew = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D \xD7\x97\xD7\x91\xD7\xA8\xD7\x99\xD7\x9D";
        EXPECT_TRUE(captionTextAlreadyPureTargetLang("\xE8\xBF\x99\xE9\x87\x8C\xE5\x8C\x85\xE6\x8B\xAC""IPv4\xE5\x92\x8C""IPv6\xE3\x80\x82", "Simplified Chinese"));
        EXPECT_TRUE(captionTextAlreadyPureTargetLang("\xE5\x9C\xA8""Win32\xE5\x92\x8C""macOS\xE4\xB8\x8A\xE6\xB5\x8B\xE8\xAF\x95""DDR5\xE5\x86\x85\xE5\xAD\x98\xE3\x80\x82", "Simplified Chinese"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("\xE8\xBF\x99\xE9\x87\x8C\xE7\x9A\x84 network protocol \xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82", "Simplified Chinese"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("Hola amigos, \xE4\xBB\x8A\xE5\xA4\xA9 el proyecto.", "Simplified Chinese"));
        for (const std::string& s : { thai, hindi, hebrew }) {
            EXPECT_FALSE(captionTextAlreadyPureTargetLang(s, "Simplified Chinese"));
            EXPECT_FALSE(captionTextAlreadyPureTargetLang(s, "English"));
            EXPECT_TRUE(isUntranslatedCaptionEcho(s, s, "Simplified Chinese"));
        }

        EXPECT_TRUE(captionVerifiedApiSameLanguage("zh", "Simplified Chinese", "\xE4\xBB\x8A\xE5\xA4\xA9\xE7\x94\xA8 AI \xE5\x92\x8C GPU \xE5\x8A\xA0\xE9\x80\x9F\xE3\x80\x82"));
        EXPECT_FALSE(captionVerifiedApiSameLanguage("zh", "Simplified Chinese", "\xE8\xBF\x99\xE4\xB8\xAA feature in Python is awesome"));
        EXPECT_FALSE(captionVerifiedApiSameLanguage("en", "English", "Okay \xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE8\xAE\xB2 transformers"));

        EXPECT_TRUE(isUntranslatedCaptionEcho(
            "\xED\x95\x98 \xEC\xA0\x9C\xEA\xB0\x80 \xEB\x98\x90 \xEC\x95\x88 \xEC\xBC\x9C\xEB\x8B\xA4",
            "\xEC\x95\x84 \xEC\xA0\x9C\xEA\xB0\x80 \xEB\x98\x90 \xEC\xBC\x9C\xEB\x8B\xA4", "Simplified Chinese"));
        // Even 1-2 leaked Hangul/Kana characters embedded inside Chinese must be flagged as untranslated echo
        EXPECT_TRUE(isUntranslatedCaptionEcho("완강 구덩이 들어왔어", "我进完강坑了", "Simplified Chinese"));
        EXPECT_TRUE(isUntranslatedCaptionEcho("こんにちは世界", "你好にち世界", "Simplified Chinese"));
        EXPECT_TRUE(isUntranslatedCaptionEcho("Hello world", "Hello world", "Simplified Chinese"));
        EXPECT_FALSE(isUntranslatedCaptionEcho("0.907", "0.907", "Simplified Chinese"));
        EXPECT_FALSE(isUntranslatedCaptionEcho("\xEC\x95\x88\xEB\x85\x95\xED\x95\x98\xEC\x84\xB8\xEC\x9A\x94.", "\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD\xE3\x80\x82", "Simplified Chinese"));
        EXPECT_TRUE(isSameLanguageCaptionSentinel("[SAME]"));
        EXPECT_FALSE(isSameLanguageCaptionSentinel("\xE4\xBD\xA0\xE5\xA5\xBD"));

        const auto& opts = officialGeminiTranslateOptions();
        EXPECT_EQ(opts.size(), static_cast<size_t>(3));
        ModelManager emptyMm;
        for (int idx = 0; idx < static_cast<int>(opts.size()); ++idx) {
            AppConfig cfg;
            cfg.ai.enabled = true;
            cfg.ai.provider = "cloud_api";
            cfg.ai.cloudApiKey = "AIza-test";
            applyOfficialCloudApiMode(cfg.ai, CloudApiMode::GeminiOfficial);
            applyOfficialGeminiTranslateOption(cfg, idx);
            EXPECT_EQ(findOfficialGeminiTranslateOptionIdx(cfg), idx);
            EXPECT_TRUE(inferCloudApiMode(cfg.ai) == CloudApiMode::GeminiOfficial);

            applyOfficialCloudApiMode(cfg.ai, CloudApiMode::GeminiOfficial);
            EXPECT_EQ(cfg.ai.cloudTranslateModel, std::string(opts[static_cast<size_t>(idx)].textModel));
            EXPECT_EQ(cfg.captionUseLiveTranslate, opts[static_cast<size_t>(idx)].useLiveTranslate);

            const auto route = resolveCaptionRoute(cfg, emptyMm);
            EXPECT_TRUE(route.kind == CaptionRouteKind::RealtimeGeminiLive);
            EXPECT_EQ(route.translateModel, std::string(opts[static_cast<size_t>(idx)].textModel));

            const std::wstring tmpPathW = tempTestDirW() + L"hoverdict_test_gem_opt_" + std::to_wstring(idx) + L".json";
            EXPECT_TRUE(saveConfig(tmpPathW, cfg));
            AppConfig loaded;
            EXPECT_TRUE(loadConfig(tmpPathW, loaded));
            EXPECT_EQ(findOfficialGeminiTranslateOptionIdx(loaded), idx);
            EXPECT_EQ(loaded.captionUseLiveTranslate, cfg.captionUseLiveTranslate);
            std::error_code ec;
            std::filesystem::remove(std::filesystem::path(tmpPathW), ec);
        }
    }
}

void testCaptionStage2AdapterAndPostParseParity() {
    // 1) Multi-sentence history expansion, foreign Hangul same_lang rejection, & ExternalLocal target flags
    {
        {
            CaptionStage2RequestInput blReqIn;
            blReqIn.destLang = "Simplified Chinese";
            blReqIn.activeModel = "qwen3.8-flash";
            blReqIn.originalText = "너네 2층 없어?";
            blReqIn.priorDialoguePairs = {
                { "연막길 다 쳐봐. 내가 칠게.", "把烟雾弹通道全打一遍。我来封。" }
            };
            ai_detail::ChatCallRequest blChatReq;
            bool sentDraft = false;
            buildCaptionStage2AdapterRequest(
                CaptionStage2AdapterKind::LocalStructuredLines, blReqIn, false, false, blChatReq, sentDraft);
            EXPECT_EQ(blChatReq.historyTurns.size(), static_cast<size_t>(1));
            if (!blChatReq.historyTurns.empty()) {
                JsonValue histAsst;
                EXPECT_TRUE(JsonValue::parse(blChatReq.historyTurns[0].second, histAsst));
                EXPECT_EQ(histAsst.get("lines").asArray().size(), static_cast<size_t>(2));
            }
            CaptionStage2WireParsed spSameWire;
            parseCaptionStage2WireOutput(
                CaptionStage2AdapterKind::LocalStructuredLines,
                R"({"same_lang":true,"merge_prev":false,"lines":[]})",
                blReqIn, true, spSameWire);
            const CaptionStage2Decision spSameDec = resolveCaptionStage2Decision(
                spSameWire, blReqIn, false, false, true, false, true, false);
            EXPECT_EQ(spSameDec.action, CaptionStage2Decision::Action::RetryStrictTargetLanguage);
        }

        CaptionLiveDeltaParsed inlineTagParsed;
        EXPECT_TRUE(parseCaptionLiveDeltaJson(
            "O:나이스! 왼쪽 이층에 두 명 있어! T:漂亮！左边二楼有两个人\nR:泰宗，扔烟雾弹直接冲",
            inlineTagParsed, "나이스! 왼쪽 이층에 두 명 있어! 태종아 연막 깔고 바로 푸시해", "", false));
        EXPECT_EQ(inlineTagParsed.completed.size(), static_cast<size_t>(1));
        if (!inlineTagParsed.completed.empty()) {
            EXPECT_EQ(inlineTagParsed.completed[0].orig, std::string("나이스! 왼쪽 이층에 두 명 있어!"));
            EXPECT_EQ(inlineTagParsed.completed[0].trans, std::string("漂亮！左边二楼有两个人"));
        }
        EXPECT_EQ(inlineTagParsed.liveOp, std::string("replace"));
        EXPECT_EQ(inlineTagParsed.liveText, std::string("泰宗，扔烟雾弹直接冲"));

        AppConfig extCfg;
        extCfg.ai.enabled = true;
        extCfg.ai.provider = "external_local";
        extCfg.targetLanguage = "Simplified Chinese";
        ResolvedCaptionRoute extRoute;
        extRoute.kind = CaptionRouteKind::TwoStageLocalSpeech;
        extRoute.translateEndpoint = "http://localhost:11434/api/chat";
        extRoute.translateModel = "qwen3.5:4b";
        const CaptionTranslateTarget ollamaTgt = buildCaptionTranslateTarget(extCfg, extRoute);
        EXPECT_TRUE(ollamaTgt.isLocalServer && ollamaTgt.useLocalLinesSchema);

        extRoute.translateEndpoint = "http://192.168.1.50:8080/v1/chat/completions";
        extRoute.translateModel = "qwen3.5-4b";
        const CaptionTranslateTarget lanTgt = buildCaptionTranslateTarget(extCfg, extRoute);
        EXPECT_TRUE(lanTgt.isLocalServer && lanTgt.useLocalLinesSchema);

        extRoute.translateIsDedicatedMt = true;
        extRoute.translateModel = "hy-mt3";
        const CaptionTranslateTarget mtTgt = buildCaptionTranslateTarget(extCfg, extRoute);
        EXPECT_FALSE(mtTgt.useLocalLinesSchema);
    }

    // 2) LocalStructuredLines request builder: real multi-line history pairing (zero synthetic content or word-count gates)
    {
        CaptionStage2RequestInput in;
        in.destLang = "Simplified Chinese";
        in.activeModel = "qwen3.5-4b";
        in.originalText = "First clause grows naturally";
        ai_detail::ChatCallRequest req;
        bool sentDraft = false;
        buildCaptionStage2AdapterRequest(CaptionStage2AdapterKind::LocalStructuredLines, in, true, false, req, sentDraft);
        EXPECT_FALSE(sentDraft);
        EXPECT_TRUE(req.historyTurns.empty());
        EXPECT_EQ(req.userText, std::string("<speech>\nFirst clause grows naturally\n</speech>"));

        in.priorDialoguePairs = {
            { "First completed thought,", "\xE7\xAC\xAC\xE4\xB8\x80\xE4\xB8\xAA\xE5\xAE\x8C\xE6\x95\xB4\xE6\x83\xB3\xE6\xB3\x95\xEF\xBC\x8C" },
            { "and second completed thought.", "\xE4\xBB\xA5\xE5\x8F\x8A\xE7\xAC\xAC\xE4\xBA\x8C\xE4\xB8\xAA\xE5\xAE\x8C\xE6\x95\xB4\xE6\x83\xB3\xE6\xB3\x95\xE3\x80\x82" }
        };
        buildCaptionStage2AdapterRequest(CaptionStage2AdapterKind::LocalStructuredLines, in, true, false, req, sentDraft);
        EXPECT_EQ(req.historyTurns.size(), static_cast<size_t>(1));
        JsonValue h0;
        EXPECT_TRUE(JsonValue::parse(req.historyTurns[0].second, h0));
        EXPECT_EQ(h0.get("lines").asArray().size(), static_cast<size_t>(2));
    }

    // 3) Unified post-parse parity across Gemini & Local (`merge_prev` auto-prepend, `<prev>` repeat strip, omitted tail, echo safety)
    {
        CaptionStage2RequestInput in;
        in.destLang = "Simplified Chinese";
        in.prevMergeSegId = 42;
        in.prevMergeOriginal = "Because the cache";
        in.originalText = "was cold, latency spiked, and users noticed.";

        // Local `merge_prev: true` where `lines[0].o` omitted `<prev>` -> auto-prepends `<prev>` instead of failing!
        CaptionStage2WireParsed wpLocMerge;
        parseCaptionStage2WireOutput(
            CaptionStage2AdapterKind::LocalStructuredLines,
            R"({"same_lang":false,"merge_prev":true,"lines":[{"o":"was cold, latency spiked,","t":"\u56e0\u4e3a\u7f13\u5b58\u662f\u51b7\u7684\uff0c\u5ef6\u8fdf\u98d9\u5347\uff0c"},{"o":"and users noticed.","t":"\u7528\u6237\u4e5f\u6ce8\u610f\u5230\u4e86\u3002"}]})",
            in, /*isFinalJob=*/true, wpLocMerge);
        const auto decMerge = resolveCaptionStage2Decision(
            wpLocMerge, in, false, false, true, false, false, false);
        EXPECT_EQ(decMerge.action, CaptionStage2Decision::Action::EmitCommittedSplit);
        EXPECT_TRUE(decMerge.didMergePrev);
        EXPECT_EQ(decMerge.committedSplit.size(), static_cast<size_t>(2));
        if (decMerge.committedSplit.size() == 2u) {
            EXPECT_EQ(decMerge.committedSplit[0].orig, std::string("Because the cache was cold, latency spiked,"));
        }

        // Accidental `<prev>` repetition when `merge_prev == false` stripped identically on CloudJsonDelta & Local
        in.prevMergeOriginal = "Earlier finished sentence.";
        in.originalText = "Brand new thought starts here.";
        CaptionStage2WireParsed wpGemDup;
        parseCaptionStage2WireOutput(
            CaptionStage2AdapterKind::CloudJsonDelta,
            R"({"merge_prev":false,"completed":[{"o":"Earlier finished sentence.","t":"OLD"},{"o":"Brand new thought starts here.","t":"\u5168\u65b0\u60f3\u6cd5\u3002"}],"live_op":"keep","live_t":""})",
            in, /*isFinalJob=*/true, wpGemDup);
        const auto decGemDup = resolveCaptionStage2Decision(
            wpGemDup, in, false, false, true, false, false, false);
        EXPECT_EQ(decGemDup.committedSplit.size(), static_cast<size_t>(1));
        if (!decGemDup.committedSplit.empty()) {
            EXPECT_EQ(decGemDup.committedSplit[0].orig, std::string("Brand new thought starts here."));
        }

        // Local omitting unfinished trailing speech (`lines.size() == 1` + leftover tail) -> `EmitCommittedSplit`
        CaptionStage2RequestInput tailIn;
        tailIn.destLang = "Simplified Chinese";
        tailIn.originalText = "People write millions of papers every year, and nobody can";
        CaptionStage2WireParsed wpOmitTail;
        parseCaptionStage2WireOutput(
            CaptionStage2AdapterKind::LocalStructuredLines,
            R"({"same_lang":false,"merge_prev":false,"lines":[{"o":"People write millions of papers every year,","t":"\u4eba\u4eec\u6bcf\u5e74\u5199\u6570\u767e\u4e07\u7bc7\u8bba\u6587\uff0c"}]})",
            tailIn, /*isFinalJob=*/false, wpOmitTail);
        const auto decOmitTail = resolveCaptionStage2Decision(
            wpOmitTail, tailIn, false, false, false, false, false, false);
        EXPECT_EQ(decOmitTail.action, CaptionStage2Decision::Action::EmitCommittedSplit);
        EXPECT_EQ(decOmitTail.committedSplit.size(), static_cast<size_t>(1));
        EXPECT_TRUE(decOmitTail.finalTrans.empty());

        // Live vs Final partition peeling on 3-clause Local output
        tailIn.originalText = "People write millions of papers, and nobody reads them all, so we built tools";
        const char* kThreeLinesJson =
            R"({"same_lang":false,"merge_prev":false,"lines":[{"o":"People write millions of papers,","t":"\u4eba\u4eec\u5199\u4e86\u6570\u767e\u4e07\u7bc7\u8bba\u6587\uff0c"},{"o":"and nobody reads them all,","t":"\u6ca1\u4eba\u80fd\u5168\u8bfb\u5b8c\uff0c"},{"o":"so we built tools","t":"\u6240\u4ee5\u6211\u4eec\u9020\u4e86\u5de5\u5177"}]})";
        CaptionStage2WireParsed wpThree;
        parseCaptionStage2WireOutput(CaptionStage2AdapterKind::LocalStructuredLines, kThreeLinesJson, tailIn, false, wpThree);
        const auto decLive3 = resolveCaptionStage2Decision(
            wpThree, tailIn, false, false, /*isFinalJob=*/false, false, false, false);
        EXPECT_EQ(decLive3.action, CaptionStage2Decision::Action::EmitCommittedSplit);
        EXPECT_EQ(decLive3.committedSplit.size(), static_cast<size_t>(2));
        EXPECT_EQ(decLive3.finalTrans, std::string("\xE6\x89\x80\xE4\xBB\xA5\xE6\x88\x91\xE4\xBB\xAC\xE9\x80\xA0\xE4\xBA\x86\xE5\xB7\xA5\xE5\x85\xB7"));
        const auto decFinal3 = resolveCaptionStage2Decision(
            wpThree, tailIn, false, false, /*isFinalJob=*/true, false, false, false);
        EXPECT_EQ(decFinal3.committedSplit.size(), static_cast<size_t>(3));
        EXPECT_TRUE(decFinal3.finalTrans.empty());

        // Multi-line verbatim foreign echo must suppress (`suppressedEcho=true`), NEVER emit empty-trans `sameLanguage` rows!
        CaptionStage2WireParsed wpForeignEcho;
        parseCaptionStage2WireOutput(
            CaptionStage2AdapterKind::LocalStructuredLines,
            R"({"same_lang":false,"merge_prev":false,"lines":[{"o":"People write millions of papers,","t":"People write millions of papers,"},{"o":"and nobody reads them all.","t":"and nobody reads them all."}]})",
            tailIn, /*isFinalJob=*/true, wpForeignEcho);
        const auto decForeignEcho = resolveCaptionStage2Decision(
            wpForeignEcho, tailIn, false, false, true, false, false, false);
        EXPECT_TRUE(decForeignEcho.suppressedEcho && !decForeignEcho.isSameLang && decForeignEcho.committedSplit.empty());
    }

    // 4) SinglePassLocalOmni multi-pair O:/T: splitting & Bailian route/session config contracts
    {
        // Repeated O:/T: pairs in Omni output preserve all lines instead of overwriting line 1
        const ParsedCaptionTurn omniPairs = parseCaptionProtocolText(
            "O: First sentence is done.\nT: \xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xAE\x8C\xE6\x88\x90\xE3\x80\x82\n"
            "O: Second sentence follows.\nT: \xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE7\xB4\xA7\xE9\x9A\x8F\xE5\x85\xB6\xE5\x90\x8E\xE3\x80\x82",
            CaptionDisplayMode::Bilingual, /*streamingPartial=*/false);
        CaptionSegment omniSeg;
        omniSeg.id = 1;
        omniSeg.original = omniPairs.original;
        omniSeg.translation = omniPairs.translation;
        const auto splitPairs = splitModelNewlineSegments(omniSeg);
        EXPECT_EQ(splitPairs.size(), static_cast<size_t>(2));
        if (splitPairs.size() == 2u) {
            EXPECT_EQ(splitPairs[0].original, std::string("First sentence is done."));
            EXPECT_EQ(splitPairs[1].original, std::string("Second sentence follows."));
        }

        AppConfig blCapCfg;
        blCapCfg.targetLanguage = "Simplified Chinese";
        blCapCfg.ai.enabled = true;
        blCapCfg.ai.provider = "cloud_api";
        applyOfficialCloudApiMode(blCapCfg.ai, CloudApiMode::BailianOfficial);
        blCapCfg.ai.cloudApiKey = "sk-ws-test";
        ModelManager dummyMgr(tempTestDirW() + L"hoverdict_empty_models_test");
        ResolvedCaptionRoute blRoute = resolveCaptionRoute(blCapCfg, dummyMgr);
        EXPECT_EQ(blRoute.kind, CaptionRouteKind::RealtimeBailian);
        EXPECT_EQ(blRoute.providerBadge, std::string("Bailian Live"));
        EXPECT_EQ(blRoute.primaryModel, std::string("qwen4-35b-a3b"));
        EXPECT_EQ(blRoute.translateModel, std::string("qwen3.8-flash"));
        EXPECT_EQ(blRoute.translateFallbackModel, std::string("qwen4-35b-a3b"));

        RealtimeSessionConfig rcfg1, rcfg2, rcfg3, rcfgUngrounded, rcfgGem;
        CaptionSessionContext ctx;
        ctx.speechGrounded = true;
        ctx.topic = "Korean PUBG stream on Bilibili";
        ctx.asrHints = "HoverDict, MAX";
        ctx.glossary = "\xED\x83\x9C\xEC\xA2\x85=\xE6\xB3\xB0\xE5\xAE\x97";
        blCapCfg.sourceLanguages = { "en", "ja", "zh" };
        EXPECT_FALSE(buildRealtimeRouteSessionConfig(blCapCfg, blRoute, CaptionDisplayMode::Bilingual, ctx, rcfg1).empty());
        EXPECT_EQ(rcfg1.kind, RealtimeStreamKind::BailianRealtimeTranscribe);
        EXPECT_TRUE(rcfg1.initialLanguageCodes.empty());
        EXPECT_TRUE(rcfg1.initialPromptHint.find("Topic: Korean PUBG stream on Bilibili") != std::string::npos);
        EXPECT_TRUE(rcfg1.initialPromptHint.find("HoverDict") != std::string::npos);
        EXPECT_TRUE(rcfg1.initialPromptHint.find("\xED\x83\x9C\xEC\xA2\x85") != std::string::npos);
        // Ungrounded visual warmup must NOT bias Bailian ASR
        CaptionSessionContext ungroundedCtx = ctx;
        ungroundedCtx.speechGrounded = false;
        EXPECT_FALSE(buildRealtimeRouteSessionConfig(blCapCfg, blRoute, CaptionDisplayMode::Bilingual, ungroundedCtx, rcfgUngrounded).empty());
        EXPECT_TRUE(rcfgUngrounded.initialPromptHint.empty());
        // Gemini route must keep initialLanguageCodes empty even when OCR sourceLanguages has 3 entries
        AppConfig gemCapCfg = blCapCfg;
        applyOfficialCloudApiMode(gemCapCfg.ai, CloudApiMode::GeminiOfficial);
        gemCapCfg.ai.cloudApiKey = "AIza-test";
        const ResolvedCaptionRoute gemRoute = resolveCaptionRoute(gemCapCfg, dummyMgr);
        EXPECT_FALSE(buildRealtimeRouteSessionConfig(gemCapCfg, gemRoute, CaptionDisplayMode::Bilingual, ctx, rcfgGem).empty());
        EXPECT_TRUE(rcfgGem.initialLanguageCodes.empty());
        // Comma-separated Hangul=Hangul identity pairs are rejected cleanly while valid terms survive
        JsonValue ltIdTest;
        EXPECT_TRUE(JsonValue::parse(
            buildBailianLiveTranslateSetupJson("qwen3.8-livetranslate-flash-realtime", "zh", false,
                                               "Glossary: 재현=재현, Salute=Salute, 2층=二楼"), ltIdTest));
        const auto& cleanPhrases = ltIdTest.get("session").get("translation").get("corpus").get("phrases");
        EXPECT_FALSE(cleanPhrases.has("재현"));
        EXPECT_EQ(cleanPhrases.get("Salute").asString(), std::string("Salute"));
        EXPECT_EQ(cleanPhrases.get("2층").asString(), std::string("二楼"));

        blCapCfg.captionUseLiveTranslate = true;
        EXPECT_FALSE(buildRealtimeRouteSessionConfig(blCapCfg, blRoute, CaptionDisplayMode::Bilingual, ctx, rcfg2).empty());
        EXPECT_EQ(rcfg2.kind, RealtimeStreamKind::BailianLiveTranslate);
        EXPECT_EQ(rcfg2.targetLanguageCode, std::string("zh"));

        // Traditional Chinese disables BailianLiveTranslate so 2-stage qwen3-asr + qwen4-35b-a3b preserves Traditional script
        blCapCfg.targetLanguage = "Traditional Chinese";
        EXPECT_FALSE(buildRealtimeRouteSessionConfig(blCapCfg, blRoute, CaptionDisplayMode::Bilingual, ctx, rcfg3).empty());
        EXPECT_EQ(rcfg3.kind, RealtimeStreamKind::BailianRealtimeTranscribe);

        applyForcedRestCaptionFallback(blRoute);
        EXPECT_EQ(blRoute.kind, CaptionRouteKind::TwoStageOpenAiCloud);
        EXPECT_EQ(blRoute.providerBadge, std::string("Bailian ASR"));
    }
}
