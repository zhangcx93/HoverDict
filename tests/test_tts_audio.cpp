#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/model_manager.h"
#include "audio/audio_codec.h"
#include "audio/tts_cloud.h"
#include "audio/tts_lang.h"
#include "audio/tts_local.h"
#include "audio/tts_voices.h"
#include "common/cancel_signal.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_mock;

void testTtsConfigRoutingAndPayloads() {
    // 1. resolveTtsLanguage: zh-TW vs zh-CN, shared-script Kanji langHint, cross-script ASCII guard, US vs UK accent
    EXPECT_EQ(resolveTtsLanguage("人工智慧與神經網路").bcp47, std::string("zh-TW"));
    EXPECT_EQ(resolveTtsLanguage("人工智能与神经网络").bcp47, std::string("zh-CN"));
    EXPECT_EQ(resolveTtsLanguage("警戒", "ja").bcp47, std::string("ja-JP"));
    EXPECT_EQ(resolveTtsLanguage("警戒", "zh-CN").bcp47, std::string("zh-CN"));
    EXPECT_EQ(resolveTtsLanguage("Python", "ja", "us").bcp47, std::string("en-US"));
    EXPECT_EQ(resolveTtsLanguage("schedule", "en", "uk").bcp47, std::string("en-GB"));

    // 2. TtsCloudConfig inheritance, official OpenAI voice override, & strict non-cloud provider isolation
    {
        AppConfig c;
        c.ai.enabled = true;
        c.ai.provider = "cloud_api";
        c.ai.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
        c.ai.cloudModel = "gemini-3.5-flash-lite";
        c.ai.cloudApiKey = "gem-key";
        c.ttsProvider = "cloud";
        c.ttsAccent = "uk";
        c.ttsCloudVoice = "Puck";

        const TtsCloudConfig tcGem = TtsCloudConfig::fromAppConfig(c);
        EXPECT_TRUE(tcGem.isUsable());
        EXPECT_EQ(tcGem.endpoint, c.ai.cloudEndpoint);
        EXPECT_EQ(tcGem.apiKey, c.ai.cloudApiKey);
        EXPECT_EQ(tcGem.model, std::string("gemini-3.8-flash-lite-tts"));
        EXPECT_EQ(tcGem.voice, std::string("Puck"));

        applyOfficialCloudApiMode(c.ai, CloudApiMode::OpenAiOfficial);
        c.ai.cloudApiKey = "sk-test";
        c.ttsCloudModel = "stale-custom-model";
        c.ttsCloudVoice = "Kore";
        const TtsCloudConfig tcOai = TtsCloudConfig::fromAppConfig(c);
        EXPECT_EQ(tcOai.model, std::string("gpt-4o-mini-tts"));
        EXPECT_EQ(tcOai.voice, std::string("coral"));

        applyOfficialCloudApiMode(c.ai, CloudApiMode::BailianOfficial);
        c.ai.cloudApiKey = "sk-ws-bailian";
        c.ttsCloudVoice = "coral";
        const TtsCloudConfig tcBl = TtsCloudConfig::fromAppConfig(c);
        EXPECT_EQ(tcBl.model, std::string("qwen-audio-3.1-tts-flash"));
        EXPECT_EQ(tcBl.voice, std::string("longanlingxin_v3.1"));
        c.ttsCloudVoice = "Cherry"; // Legacy Qwen3 voice auto-upgrades cleanly to v3.1 default
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(c).voice, std::string("longanlingxin_v3.1"));
        c.ttsCloudVoice = "xunanchuan_v3.1";
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(c).voice, std::string("xunanchuan_v3.1"));

        // Switching across cloud profiles preserves each platform's own voice & API key with zero leakage
        AppConfig profCfg;
        profCfg.ai.enabled = true;
        profCfg.ai.provider = "cloud_api";
        profCfg.ttsProvider = "cloud";
        profCfg.ai.geminiApiKey = "AIzaSyTestGemKey";
        profCfg.ai.bailianApiKey = "sk-ws-TestBailianKey";
        profCfg.ai.openaiApiKey = "sk-proj-TestOpenAiKey";
        activateCloudProfile(profCfg, CloudApiMode::BailianOfficial);
        profCfg.ttsCloudVoice = "xunanchuan_v3.1";
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).apiKey, std::string("sk-ws-TestBailianKey"));
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).voice, std::string("xunanchuan_v3.1"));

        switchCloudProfile(profCfg, CloudApiMode::BailianOfficial, CloudApiMode::GeminiOfficial);
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).apiKey, std::string("AIzaSyTestGemKey"));
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).voice, std::string("Kore"));
        profCfg.ttsCloudVoice = "Puck";
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).voice, std::string("Puck"));

        switchCloudProfile(profCfg, CloudApiMode::GeminiOfficial, CloudApiMode::BailianOfficial);
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).apiKey, std::string("sk-ws-TestBailianKey"));
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).voice, std::string("xunanchuan_v3.1"));

        switchCloudProfile(profCfg, CloudApiMode::BailianOfficial, CloudApiMode::OpenAiOfficial);
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).apiKey, std::string("sk-proj-TestOpenAiKey"));
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).voice, std::string("coral"));
        profCfg.ttsCloudVoice = "marin";
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).voice, std::string("marin"));

        switchCloudProfile(profCfg, CloudApiMode::OpenAiOfficial, CloudApiMode::GeminiOfficial);
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).voice, std::string("Puck"));
        switchCloudProfile(profCfg, CloudApiMode::GeminiOfficial, CloudApiMode::OpenAiOfficial);
        EXPECT_EQ(TtsCloudConfig::fromAppConfig(profCfg).voice, std::string("marin"));

        c.ttsCloudEndpoint = "https://custom.tts.example/v1";
        c.ttsCloudApiKey = "tts-secret-override";
        for (const char* nonCloud : { "builtin_local", "external_local", "off" }) {
            AppConfig iso = c;
            iso.ai.provider = nonCloud;
            iso.ai.enabled = (std::string(nonCloud) != "off");
            const TtsCloudConfig blocked = TtsCloudConfig::fromAppConfig(iso);
            EXPECT_FALSE(blocked.enabled || blocked.isUsable());
            EXPECT_TRUE(blocked.endpoint.empty() && blocked.apiKey.empty() && blocked.model.empty());
        }
    }

    // 3. TtsLocalConfig provider gating + Kokoro / Tiny-Voca / LFM3-Audio language routing & JSON payloads
    {
        const std::wstring fakeGguf = tempTestDirW() + L"hoverdict_tts_audio_fake_kokoro.gguf";
        {
            std::ofstream f(fsPathFromWide(fakeGguf), std::ios::binary | std::ios::trunc);
            f << "GGUF";
        }
        InstalledModel kokoro;
        kokoro.id = "kokoro-82m";
        kokoro.displayName = "Kokoro 82M";
        kokoro.role = ModelRole::TextToSpeech;
        kokoro.modelPath = wideToUtf8(fakeGguf);

        AppConfig locCfg;
        locCfg.ai.provider = "builtin_local";
        locCfg.ai.enabled = true;
        locCfg.ai.activeTtsModelId = "kokoro-82m";
        const TtsLocalConfig lOk = TtsLocalConfig::fromAppConfig(locCfg, { kokoro });
        EXPECT_TRUE(lOk.isUsable());
        EXPECT_EQ(detectLocalTtsFamily(lOk.modelId), LocalTtsFamily::Kokoro);

        AppConfig cloudMode = locCfg; cloudMode.ai.provider = "cloud_api";
        EXPECT_FALSE(TtsLocalConfig::fromAppConfig(cloudMode, { kokoro }).isUsable());
        AppConfig extSysMode = locCfg; extSysMode.ai.provider = "external_local";
        EXPECT_FALSE(TtsLocalConfig::fromAppConfig(extSysMode, { kokoro }).isUsable());
        AppConfig extBuiltin = extSysMode; extBuiltin.ai.externalTtsMode = "builtin";
        EXPECT_TRUE(TtsLocalConfig::fromAppConfig(extBuiltin, { kokoro }).isUsable());
        AppConfig offMode = locCfg; offMode.ai.provider = "off"; offMode.ai.enabled = false;
        EXPECT_FALSE(TtsLocalConfig::fromAppConfig(offMode, { kokoro }).isUsable());
        AppConfig emptyId = locCfg; emptyId.ai.activeTtsModelId.clear();
        EXPECT_FALSE(TtsLocalConfig::fromAppConfig(emptyId, { kokoro }).isUsable());

        TtsLocalConfig kokUs = lOk; kokUs.accent = "us";
        TtsLocalConfig kokUk = lOk; kokUk.accent = "uk";
        TtsLocalConfig tinyCfg = lOk;
        tinyCfg.modelId = "tiny-voca-4.5m"; tinyCfg.displayName = "Tiny-Voca 4.5M";
        tinyCfg.modelPath = "models/tiny-voca-Q8_0.gguf"; tinyCfg.accent = "uk";
        TtsLocalConfig lfmUs = lOk;
        lfmUs.modelId = "lfm3-audio-2b-q4_k_m"; lfmUs.displayName = "LFM3 Audio 2B";
        lfmUs.modelPath = "models/LFM3-Audio-2B-Q4_K_M.gguf"; lfmUs.accent = "us";
        TtsLocalConfig lfmUk = lfmUs; lfmUk.accent = "uk";

        struct PlanRow {
            const TtsLocalConfig* cfg;
            const char* text;
            bool wantSup;
            LocalTtsFamily wantFam;
            bool wantCpuOnly;
            const char* wantVoice;
            const char* wantLang;
        };
        const PlanRow kPlanRows[] = {
            { &kokUs,   "homeostasis",    true,  LocalTtsFamily::Kokoro,   false, "af_heart", "en-us" },
            { &kokUk,   "schedule",       true,  LocalTtsFamily::Kokoro,   false, "bf_emma",  "en-gb" },
            { &kokUs,   "你好",            false, LocalTtsFamily::Kokoro,   false, "af_heart", "en-us" },
            { &tinyCfg, "algorithm",      true,  LocalTtsFamily::TinyVoca, true,  "F2",       "en-us" },
            { &tinyCfg, "你好",            false, LocalTtsFamily::TinyVoca, true,  "F2",       "en-us" },
            { &lfmUs,   "ephemeral",      true,  LocalTtsFamily::LfmAudio, false, "female",   "en"    },
            { &lfmUk,   "ephemeral",      true,  LocalTtsFamily::LfmAudio, false, "female",   "en-gb" },
            { &lfmUs,   "人工智能",         true,  LocalTtsFamily::LfmAudio, false, "female",   "zh"    },
            { &lfmUs,   "こんにちは",       true,  LocalTtsFamily::LfmAudio, false, "female",   "ja"    },
            { &lfmUs,   "안녕하세요",       true,  LocalTtsFamily::LfmAudio, false, "female",   "ko"    },
            { &lfmUs,   "İstanbul güzel", true,  LocalTtsFamily::LfmAudio, false, "female",   "tr"    },
            { &lfmUs,   "Привет",         false, LocalTtsFamily::LfmAudio, false, "female",   ""      }
        };
        for (const auto& r : kPlanRows) {
            const auto p = planLocalTtsRequest(*r.cfg, r.text);
            EXPECT_EQ(p.supported, r.wantSup);
            EXPECT_EQ(p.family, r.wantFam);
            EXPECT_EQ(p.forceCpuOnly, r.wantCpuOnly);
            if (r.wantSup) {
                EXPECT_EQ(p.voice, std::string(r.wantVoice));
                EXPECT_EQ(p.lang, std::string(r.wantLang));
            }
        }

        JsonValue pj;
        EXPECT_TRUE(JsonValue::parse(buildLocalTtsPayloadJson(planLocalTtsRequest(kokUs, "hello"), "hello"), pj));
        EXPECT_EQ(pj.get("input").asString(), std::string("hello"));
        EXPECT_EQ(pj.get("response_format").asString(), std::string("pcm16"));
        EXPECT_TRUE(pj.get("stream").asBool(false));
        EXPECT_EQ(pj.get("voice").asString(), std::string("af_heart"));
        EXPECT_EQ(pj.get("lang").asString(), std::string("en-us"));
        removeFileIfExistsW(fakeGguf);
    }

    // 4. WAV PCM16 container, base64, extractGeminiTtsAudioFromSseLine, UK accent rule, & OpenAI TTS URLs
    {
        std::vector<uint8_t> pcm(960, 0);
        for (size_t i = 0; i < pcm.size(); i += 2) {
            const int16_t s = static_cast<int16_t>((i * 17) & 0x0FFF);
            pcm[i] = static_cast<uint8_t>(s & 0xFF);
            pcm[i + 1] = static_cast<uint8_t>((s >> 8) & 0xFF);
        }
        const auto wav = buildWavFromPcm16Mono(pcm.data(), pcm.size(), 24000);
        uint32_t sr = 0; size_t off = 0, sz = 0;
        EXPECT_TRUE(parseWavPcm16Mono(wav, sr, off, sz) && sr == 24000u && sz == pcm.size());

        const std::string b64 = base64Encode(pcm.data(), pcm.size());
        std::vector<uint8_t> dec;
        EXPECT_TRUE(base64Decode(b64, dec) && dec == pcm);
        EXPECT_FALSE(base64Decode("!!!not_base64!!!", dec));

        const std::string sseLine =
            "data: {\"delta\":{\"type\":\"audio\",\"mime_type\":\"audio/l16;rate=24000\",\"data\":\"" + b64 + "\"}}";
        std::vector<uint8_t> chunkOut;
        uint32_t chunkSr = 16000;
        bool isWav = true;
        EXPECT_TRUE(extractGeminiTtsAudioFromSseLine(sseLine, chunkOut, chunkSr, isWav));
        EXPECT_TRUE(chunkSr == 24000u && !isWav && chunkOut.size() == pcm.size());

        TtsCloudConfig tcfg;
        tcfg.enabled = true;
        tcfg.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        tcfg.model = "gemini-3.8-flash-lite-tts";
        tcfg.apiKey = "test-key";
        tcfg.voice = "Kore";
        tcfg.accent = "uk";
        EXPECT_TRUE(buildGeminiInteractionsTtsPayloadJson(tcfg, "resilient", true).find("British English") != std::string::npos);
        EXPECT_TRUE(buildGeminiInteractionsTtsPayloadJson(tcfg, "茶然疲役", true).find("British English") == std::string::npos);
        EXPECT_EQ(buildOpenAiTtsUrl("http://127.0.0.1:8000/openai/v1/chat/completions"),
                  std::string("http://127.0.0.1:8000/openai/v1/audio/speech"));
        EXPECT_EQ(buildOpenAiTtsUrl("http://127.0.0.1:8085/tts"), std::string("http://127.0.0.1:8085/tts"));

        // Bailian qwen-audio-3.1-tts-flash / qwen-audio-3.1-tts-plus SpeechSynthesizer URL, US/UK voice auto-selection,
        // legacy qwen3-tts-flash compatibility, & optional 44-byte streaming RIFF header stripping
        EXPECT_EQ(buildBailianTtsUrl("https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions"),
                  std::string("https://dashscope.aliyuncs.com/api/v1/services/audio/tts/SpeechSynthesizer"));
        EXPECT_EQ(buildBailianTtsUrl("https://ws-demo.cn-beijing.maas.aliyuncs.com/compatible-mode/v1/chat/completions", "qwen-audio-3.1-tts-plus"),
                  std::string("https://ws-demo.cn-beijing.maas.aliyuncs.com/api/v1/services/audio/tts/SpeechSynthesizer"));
        EXPECT_EQ(buildBailianTtsUrl("https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions", "qwen3-tts-flash"),
                  std::string("https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation"));

        TtsCloudConfig blTts;
        blTts.enabled = true;
        blTts.endpoint = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
        blTts.model = "qwen-audio-3.1-tts-flash";
        blTts.apiKey = "sk-ws-test";
        blTts.voice = "longanlingxin_v3.1";
        JsonValue blZhBody, blEnUsBody, blEnUkBody, blPlusBody, blLegBody;
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(blTts, "人工智能", "zh-CN"), blZhBody));
        EXPECT_EQ(blZhBody.get("model").asString(), std::string("qwen-audio-3.1-tts-flash"));
        EXPECT_EQ(blZhBody.get("input").get("voice").asString(), std::string("longanlingxin_v3.1"));
        EXPECT_EQ(blZhBody.get("input").get("format").asString(), std::string("pcm"));
        EXPECT_EQ(blZhBody.get("input").get("sample_rate").asInt(), 24000);
        EXPECT_EQ(blZhBody.get("input").get("language_hints").asArray()[0].asString(), std::string("zh"));

        blTts.accent = "us";
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(blTts, "ephemeral", "en-US"), blEnUsBody));
        EXPECT_EQ(blEnUsBody.get("input").get("voice").asString(), std::string("Abby_v3.1"));
        EXPECT_EQ(blEnUsBody.get("input").get("language_hints").asArray()[0].asString(), std::string("en"));

        blTts.accent = "uk";
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(blTts, "ephemeral", "en-GB"), blEnUkBody));
        EXPECT_EQ(blEnUkBody.get("input").get("voice").asString(), std::string("Emily_v3.1"));

        blTts.model = "qwen-audio-3.1-tts-plus";
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(blTts, "ephemeral", "en-GB"), blPlusBody));
        EXPECT_EQ(blPlusBody.get("input").get("voice").asString(), std::string("longanlingxin_v3.1"));

        blTts.model = "qwen3-tts-flash";
        blTts.voice = "Cherry";
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(blTts, "人工智能", "zh-CN"), blLegBody));
        EXPECT_EQ(blLegBody.get("input").get("language_type").asString(), std::string("Chinese"));

        const std::string b64WavChunk1 = base64Encode(wav.data(), wav.size()); // 44B RIFF + 960B PCM
        std::vector<uint8_t> blDec1, blDec2;
        uint32_t blSr = 16000;
        EXPECT_TRUE(extractBailianTtsAudioFromSseLine(
            "data:{\"output\":{\"audio\":{\"data\":\"" + b64WavChunk1 + "\"},\"finish_reason\":\"null\"}}",
            blDec1, blSr));
        EXPECT_TRUE(blSr == 24000u && blDec1 == pcm);
        EXPECT_TRUE(extractBailianTtsAudioFromSseLine(
            "data:{\"output\":{\"audio\":{\"data\":\"" + b64 + "\"},\"finish_reason\":\"null\"}}",
            blDec2, blSr));
        EXPECT_TRUE(blSr == 24000u && blDec2 == pcm);
        EXPECT_FALSE(extractBailianTtsAudioFromSseLine(
            "data:{\"output\":{\"audio\":{\"data\":\"\",\"url\":\"https://tmp.wav\"},\"finish_reason\":\"stop\"}}",
            blDec2, blSr));
    }
}

void testCloudAndLocalTtsStreamingContracts() {
    resetCloudTtsCapCacheForTests();
    std::error_code ec;

    TestHttpMockServer srv;

    // 1. Cloud TTS: /v1beta/interactions -> :streamGenerateContent fallback cache, 400 auth guard, & 0ms disk cache hit
    {
        std::atomic<int> interHits{ 0 }, genHits{ 0 };
        std::atomic<bool> failAuth{ true };
        const std::vector<uint8_t> pcm(640, 1);
        const std::string b64Audio = base64Encode(pcm.data(), pcm.size());

        EXPECT_TRUE(srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path == "/v1beta/interactions") {
                ++interHits;
                if (failAuth.load()) {
                    return MockHttpReply::json(400,
                        R"({"error":{"code":400,"message":"API key not valid","status":"INVALID_ARGUMENT"}})");
                }
                return MockHttpReply::json(404, R"({"error":{"message":"Interactions unsupported for model"}})");
            }
            if (req.path.find(":streamGenerateContent") != std::string::npos) {
                ++genHits;
                return MockHttpReply::sse({
                    "{\"candidates\":[{\"content\":{\"parts\":[{\"inlineData\":{\"mimeType\":\"audio/l16;rate=24000\",\"data\":\"" + b64Audio + "\"}}]}}]}"
                }, false);
            }
            return MockHttpReply::text(404, "not found");
        }));

        const std::string cacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_cloud_tts_contract_cache");
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);

        TtsCloudConfig tcfg;
        tcfg.enabled = true;
        tcfg.endpoint = srv.baseUrl() + "/v1beta";
        tcfg.model = "gemini-2.5-flash-preview-tts";
        tcfg.apiKey = "bad-key";
        tcfg.voice = "Kore";

        // Pre-populated WAV cache hit avoids network completely
        const auto preWav = buildWavFromPcm16Mono(pcm.data(), pcm.size(), 24000);
        EXPECT_TRUE(writeCachedTtsWav(cacheDir, computeTtsCacheKey(tcfg, "cached_word"), preWav));
        size_t cachedBytes = 0;
        const auto hitRes = synthesizeCloudTtsStream(tcfg, "cached_word", [&](const uint8_t*, size_t n, uint32_t rate) {
            cachedBytes += n;
            return rate == 24000u;
        }, nullptr, cacheDir);
        EXPECT_TRUE(hitRes.ok && hitRes.fromCache && cachedBytes == pcm.size() && interHits.load() == 0);

        // 400 auth error fails fast without falling back to :streamGenerateContent
        EXPECT_FALSE(synthesizeCloudTtsStream(tcfg, "alpha", nullptr, nullptr, cacheDir).ok);
        EXPECT_TRUE(interHits.load() == 1 && genHits.load() == 0);

        // 404 on /v1beta/interactions falls back once and caches for subsequent words
        failAuth.store(false);
        tcfg.apiKey = "good-key";
        const auto r1 = synthesizeCloudTtsStream(tcfg, "alpha", nullptr, nullptr, cacheDir);
        EXPECT_TRUE(r1.ok && !r1.fromCache && interHits.load() == 2 && genHits.load() == 1);

        const auto r2 = synthesizeCloudTtsStream(tcfg, "bravo", nullptr, nullptr, cacheDir);
        EXPECT_TRUE(r2.ok && !r2.fromCache && interHits.load() == 2 && genHits.load() == 2);
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
    }

    // 2. Builtin Local TTS /tts: odd-byte PCM16 alignment, WAV header strip, 0ms disk cache, & pre-cancel
    {
        std::atomic<int> ttsHits{ 0 };
        std::string pcmA(2400, '\0'), pcmB(1200, '\0');
        for (size_t i = 0; i < pcmA.size(); ++i) pcmA[i] = static_cast<char>((i * 37) & 0xFF);
        for (size_t i = 0; i < pcmB.size(); ++i) pcmB[i] = static_cast<char>((i * 19 + 5) & 0xFF);
        const auto wavVec = buildWavFromPcm16Mono(reinterpret_cast<const uint8_t*>(pcmB.data()), pcmB.size(), 24000);
        const std::string wavB(reinterpret_cast<const char*>(wavVec.data()), wavVec.size());

        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path != "/tts") return MockHttpReply::text(404, "not found");
            ++ttsHits;
            if (req.body.find("\"wavwrap\"") != std::string::npos) {
                return MockHttpReply::rawChunks("audio/wav",
                    { wavB.substr(0, 17), wavB.substr(17, 40), wavB.substr(57) });
            }
            return MockHttpReply::rawChunks("audio/pcm;rate=24000;encoding=signed-int;bits=16",
                { pcmA.substr(0, 513), pcmA.substr(513, 700), pcmA.substr(1213) });
        });

        const std::string cacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_local_tts_contract_cache");
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);

        TtsLocalConfig lcfg;
        lcfg.enabled = true;
        lcfg.modelId = "kokoro-82m";
        lcfg.displayName = "Kokoro 82M";
        lcfg.modelPath = "dummy_kokoro.gguf";
        lcfg.accent = "us";
        lcfg.serverExe = "nonexistent/llama-server";
        const std::string ttsUrl = srv.baseUrl() + "/tts";
        const LocalTtsRequestPlan planA = planLocalTtsRequest(lcfg, "homeostasis");

        std::string gotA;
        bool allEven = true;
        uint32_t gotSr = 0;
        const auto ra1 = streamLocalTtsFromEndpoint(ttsUrl, lcfg, planA, "homeostasis",
            [&](const uint8_t* d, size_t n, uint32_t sr) {
                if ((n & 1u) != 0) allEven = false;
                gotSr = sr;
                gotA.append(reinterpret_cast<const char*>(d), n);
                return true;
            }, nullptr, cacheDir);
        EXPECT_TRUE(ra1.ok && !ra1.fromCache && allEven && gotSr == 24000u && ttsHits.load() == 1 && gotA == pcmA);

        std::string gotA2;
        const auto ra2 = streamLocalTtsFromEndpoint(ttsUrl, lcfg, planA, "homeostasis",
            [&](const uint8_t* d, size_t n, uint32_t) { gotA2.append(reinterpret_cast<const char*>(d), n); return true; },
            nullptr, cacheDir);
        EXPECT_TRUE(ra2.ok && ra2.fromCache && ttsHits.load() == 1 && gotA2 == pcmA);

        LocalTtsRuntime rt;
        std::string gotA3;
        const auto ra3 = rt.synthesizeStream(lcfg, "homeostasis",
            [&](const uint8_t* d, size_t n, uint32_t) { gotA3.append(reinterpret_cast<const char*>(d), n); return true; },
            nullptr, cacheDir);
        EXPECT_TRUE(ra3.ok && ra3.fromCache && !rt.isRunning() && gotA3 == pcmA);

        const auto rZh = rt.synthesizeStream(lcfg, "你好", nullptr, nullptr, cacheDir);
        EXPECT_TRUE(!rZh.ok && rZh.unsupportedLanguage && !rt.isRunning());

        std::string gotB;
        const auto rb1 = streamLocalTtsFromEndpoint(ttsUrl, lcfg, planLocalTtsRequest(lcfg, "wavwrap"), "wavwrap",
            [&](const uint8_t* d, size_t n, uint32_t) { gotB.append(reinterpret_cast<const char*>(d), n); return true; },
            nullptr, cacheDir);
        EXPECT_TRUE(rb1.ok && !rb1.fromCache && ttsHits.load() == 2 && gotB == pcmB);

        std::atomic<bool> preCancel{ true };
        const auto rCan = streamLocalTtsFromEndpoint(ttsUrl, lcfg, planLocalTtsRequest(lcfg, "uncached"), "uncached",
                                                     nullptr, &preCancel, cacheDir);
        EXPECT_TRUE(!rCan.ok && rCan.cancelled && ttsHits.load() == 2);
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
    }

    // 3. External Local TTS: config round-trip, pcm->wav 422 downgrade, 0xFFFFFFFF stereo WAV downmix, & /tts fallback
    {
        resetCloudTtsCapCacheForTests();
        const std::wstring cfgPath = tempTestDirW() + L"hoverdict_ext_tts_contract_cfg.json";
        AppConfig c1;
        c1.ai.enabled = true;
        c1.ai.provider = "external_local";
        c1.ai.externalEndpoint = srv.baseUrl() + "/v1/chat/completions";
        c1.ai.externalModel = "qwen3.5:4b";
        c1.ai.externalTtsMode = "external";
        c1.ai.externalTtsModel = "kokoro";
        c1.ttsAccent = "uk";
        EXPECT_TRUE(saveConfig(cfgPath, c1));
        AppConfig c2;
        EXPECT_TRUE(loadConfig(cfgPath, c2));
        removeFileIfExistsW(cfgPath);

        const TtsCloudConfig extTts = TtsCloudConfig::fromAppConfig(c2);
        EXPECT_TRUE(extTts.isUsable() && extTts.allowEmptyApiKey && extTts.apiKey.empty());
        EXPECT_EQ(extTts.voice, std::string("bf_emma"));

        std::atomic<int> pcmHits{ 0 }, wavHits{ 0 }, llamaTtsHits{ 0 };
        constexpr size_t kFrames = 600;
        std::string stereoWav(44 + kFrames * 4, '\0');
        std::memcpy(stereoWav.data(), "RIFF", 4);
        const uint32_t unknownSize = 0xFFFFFFFFu, fmtSz = 16, sr = 22050, byteRate = 22050 * 4;
        const uint16_t fmtTag = 1, ch = 2, align = 4, bps = 16;
        std::memcpy(stereoWav.data() + 4, &unknownSize, 4);
        std::memcpy(stereoWav.data() + 8, "WAVEfmt ", 8);
        std::memcpy(stereoWav.data() + 16, &fmtSz, 4);
        std::memcpy(stereoWav.data() + 20, &fmtTag, 2);
        std::memcpy(stereoWav.data() + 22, &ch, 2);
        std::memcpy(stereoWav.data() + 24, &sr, 4);
        std::memcpy(stereoWav.data() + 28, &byteRate, 4);
        std::memcpy(stereoWav.data() + 32, &align, 2);
        std::memcpy(stereoWav.data() + 34, &bps, 2);
        std::memcpy(stereoWav.data() + 36, "data", 4);
        std::memcpy(stereoWav.data() + 40, &unknownSize, 4);
        for (size_t i = 0; i < kFrames; ++i) {
            const int16_t left = 2000, right = 4000;
            std::memcpy(stereoWav.data() + 44 + i * 4, &left, 2);
            std::memcpy(stereoWav.data() + 44 + i * 4 + 2, &right, 2);
        }

        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path == "/v1/audio/speech") {
                if (req.body.find("\"llama-only\"") != std::string::npos) {
                    return MockHttpReply::json(404, R"({"error":"not found"})");
                }
                if (req.body.find("\"response_format\":\"pcm\"") != std::string::npos) {
                    ++pcmHits;
                    return MockHttpReply::json(422, R"({"detail":"Input should be 'mp3', 'wav', or 'opus'"})");
                }
                ++wavHits;
                return MockHttpReply::rawChunks("audio/wav",
                    { stereoWav.substr(0, 19), stereoWav.substr(19, 30), stereoWav.substr(49) });
            }
            if (req.path == "/tts") {
                ++llamaTtsHits;
                return MockHttpReply::binary(200, "audio/pcm", std::string(1600, '\x12'));
            }
            return MockHttpReply::text(404, "not found");
        });

        const std::string cacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_ext_tts_contract_cache");
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);

        uint32_t gotSr = 0;
        const auto tr1 = synthesizeCloudTtsStream(extTts, "word_one",
            [&](const uint8_t*, size_t, uint32_t s) { gotSr = s; return true; }, nullptr, cacheDir);
        EXPECT_TRUE(tr1.ok && gotSr == 22050u && tr1.sampleRate == 22050u && tr1.fullPcm.size() == kFrames * 2);
        int16_t firstSample = 0;
        std::memcpy(&firstSample, tr1.fullPcm.data(), 2);
        EXPECT_EQ(firstSample, static_cast<int16_t>(3000));
        EXPECT_TRUE(pcmHits.load() == 1 && wavHits.load() == 1);

        const auto tr2 = synthesizeCloudTtsStream(extTts, "word_two", nullptr, nullptr, cacheDir);
        EXPECT_TRUE(tr2.ok && pcmHits.load() == 1 && wavHits.load() == 2);

        c2.ai.externalTtsModel = "llama-only";
        const auto tr3 = synthesizeCloudTtsStream(TtsCloudConfig::fromAppConfig(c2), "hello", nullptr, nullptr, "-");
        EXPECT_TRUE(tr3.ok && llamaTtsHits.load() == 1);
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
    }

    // 4. Bailian qwen-audio-3.1-tts-flash SSE streaming (SpeechSynthesizer, X-DashScope-SSE: enable, raw 24kHz PCM + cache hit)
    {
        std::atomic<int> blHits{ 0 };
        std::atomic<bool> sawDashScopeSseHdr{ false };
        const std::vector<uint8_t> pcm1(320, 0x22), pcm2(320, 0x33);
        const std::string b64C1 = base64Encode(pcm1.data(), pcm1.size());
        const std::string b64C2 = base64Encode(pcm2.data(), pcm2.size());

        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path == "/api/v1/services/audio/tts/SpeechSynthesizer") {
                ++blHits;
                if (toLowerAscii(req.rawHeaders).find("x-dashscope-sse: enable") != std::string::npos) {
                    sawDashScopeSseHdr.store(true);
                }
                return MockHttpReply::sse({
                    "{\"output\":{\"audio\":{\"data\":\"" + b64C1 + "\"},\"finish_reason\":\"null\"}}",
                    "{\"output\":{\"audio\":{\"data\":\"" + b64C2 + "\"},\"finish_reason\":\"null\"}}",
                    "{\"output\":{\"audio\":{\"data\":\"\",\"url\":\"https://dashscope.oss/out.pcm\"},\"finish_reason\":\"stop\"}}"
                }, false);
            }
            return MockHttpReply::text(404, "not found");
        });

        const std::string cacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_bailian_tts_cache");
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);

        TtsCloudConfig blCfg;
        blCfg.enabled = true;
        blCfg.endpoint = srv.baseUrl() + "/compatible-mode/v1/chat/completions";
        blCfg.model = "qwen-audio-3.1-tts-flash";
        blCfg.apiKey = "sk-ws-mock";
        blCfg.voice = "longanlingxin_v3.1";

        std::vector<uint8_t> streamed;
        uint32_t streamedSr = 0;
        const auto r1 = synthesizeCloudTtsStream(blCfg, "转瞬即逝",
            [&](const uint8_t* d, size_t n, uint32_t sr) {
                streamedSr = sr;
                streamed.insert(streamed.end(), d, d + n);
                return true;
            }, nullptr, cacheDir, "zh-CN");
        EXPECT_TRUE(r1.ok && !r1.fromCache && sawDashScopeSseHdr.load() && blHits.load() == 1);
        EXPECT_TRUE(streamedSr == 24000u && streamed.size() == 640u && r1.fullPcm.size() == 640u);
        EXPECT_TRUE(streamed[0] == 0x22 && streamed[320] == 0x33);

        const auto r2 = synthesizeCloudTtsStream(blCfg, "转瞬即逝", nullptr, nullptr, cacheDir, "zh-CN");
        EXPECT_TRUE(r2.ok && r2.fromCache && blHits.load() == 1 && r2.fullPcm.size() == 640u);
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
    }

    srv.stop();
    resetCloudTtsCapCacheForTests();
}

void testTtsVoiceCatalogAndDemos() {
    // 1. Gemini GET /v1beta/voices JSON parsing, deduplicated catalog merge, & live HTTP fetch
    {
        const size_t baseGemCount = officialGeminiTtsVoices().size();
        EXPECT_TRUE(baseGemCount > 0 && findTtsVoiceOption(officialGeminiTtsVoices(), "Kore") != nullptr);
        const std::string body = R"({
            "voices": [
                {"name": "voices/Kore", "id": "Kore", "type": "prebuilt", "display_name": "Kore", "gender": "female"},
                {"name": "voices/voice_custom1", "id": "voice_custom1", "type": "prompted", "display_name": "Warm Narrator", "gender": "female"},
                {"name": "voices/voice_clone2", "type": "replicated", "displayName": "My Voice", "gender": "male"}
            ]
        })";
        const auto parsed = parseGeminiVoicesListJson(body);
        EXPECT_EQ(parsed.size(), size_t(3));
        const auto merged = mergeGeminiVoiceCatalog(parsed);
        EXPECT_EQ(merged.size(), baseGemCount + 2u); // Kore deduplicated + 2 custom voices appended
        const auto* custom = findTtsVoiceOption(merged, "voice_custom1");
        EXPECT_TRUE(custom != nullptr && custom->isCustomDiscovered && custom->displayName == "Warm Narrator");

        TestHttpMockServer srv;
        EXPECT_TRUE(srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path.rfind("/v1beta/voices", 0) == 0) {
                return MockHttpReply::json(200, body);
            }
            return MockHttpReply::text(404, "not found");
        }));
        const auto live = fetchGeminiVoicesFromApi(srv.baseUrl() + "/v1beta", "AIzaTestKey");
        EXPECT_EQ(live.size(), baseGemCount + 2u);
        srv.stop();
    }

    // 2. Bailian English-only voice safe non-English fallback + Kokoro explicit UK voice routing
    {
        TtsCloudConfig blEn;
        blEn.enabled = true;
        blEn.endpoint = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
        blEn.model = "qwen-audio-3.1-tts-flash";
        blEn.apiKey = "sk-test";
        blEn.voice = "Emily_v3.1";
        JsonValue jEn, jZh;
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(blEn, "schedule", "en-GB"), jEn));
        EXPECT_EQ(jEn.get("input").get("voice").asString(), std::string("Emily_v3.1"));
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(blEn, "人工智能", "zh-CN"), jZh));
        EXPECT_EQ(jZh.get("input").get("voice").asString(), std::string("longanlingxin_v3.1"));

        TtsLocalConfig kok;
        kok.enabled = true;
        kok.modelId = "kokoro-82m";
        kok.accent = "us";
        kok.voiceHint = "bm_george";
        const auto kp = planLocalTtsRequest(kok, "schedule");
        EXPECT_TRUE(kp.supported);
        EXPECT_EQ(kp.voice, std::string("bm_george"));
        EXPECT_EQ(kp.lang, std::string("en-gb"));
    }

    // 3. Full decoupled per-platform voice, speed, pitch, & style persistence + cache-key separation
    {
        const std::wstring cfgPath = tempTestDirW() + L"hoverdict_decoupled_voices_cfg.json";
        AppConfig c1;
        c1.ai.enabled = true;
        c1.ai.provider = "cloud_api";
        c1.ttsProvider = "cloud";
        c1.ttsSystemVoiceWin = "Microsoft Aria Online";
        c1.ttsSystemVoiceMac = "com.apple.voice.premium.en-US.Zoe";
        setConfiguredTtsVoice(c1, TtsVoicePlatform::GeminiOfficial, "Sulafat");
        setConfiguredTtsVoice(c1, TtsVoicePlatform::BailianOfficial, "xunanchuan_v3.1");
        setConfiguredTtsVoice(c1, TtsVoicePlatform::OpenAiOfficial, "cedar");
        setConfiguredTtsVoice(c1, TtsVoicePlatform::CloudCustom, "custom_narrator");
        setConfiguredTtsVoice(c1, TtsVoicePlatform::LocalKokoro, "bm_george");
        setConfiguredTtsVoice(c1, TtsVoicePlatform::LocalLfmAudio, "male");
        setConfiguredTtsVoice(c1, TtsVoicePlatform::LocalTinyVoca, "M2");
        setConfiguredTtsVoice(c1, TtsVoicePlatform::ExternalApi, "af_bella");
        setConfiguredTtsSpeed(c1, TtsVoicePlatform::SystemOs, 1.15);
        setConfiguredTtsPitch(c1, TtsVoicePlatform::SystemOs, 0.85);
        setConfiguredTtsSpeed(c1, TtsVoicePlatform::GeminiOfficial, 0.75);
        setConfiguredTtsStyle(c1, TtsVoicePlatform::GeminiOfficial, "clear");
        setConfiguredTtsSpeed(c1, TtsVoicePlatform::BailianOfficial, 1.30);
        setConfiguredTtsPitch(c1, TtsVoicePlatform::BailianOfficial, 1.15);
        setConfiguredTtsSpeed(c1, TtsVoicePlatform::OpenAiOfficial, 0.90);
        setConfiguredTtsStyle(c1, TtsVoicePlatform::OpenAiOfficial, "warm");
        setConfiguredTtsSpeed(c1, TtsVoicePlatform::LocalKokoro, 1.15);
        activateCloudProfile(c1, CloudApiMode::GeminiOfficial);

        EXPECT_TRUE(saveConfig(cfgPath, c1));
        AppConfig c2;
        EXPECT_TRUE(loadConfig(cfgPath, c2));
        removeFileIfExistsW(cfgPath);

        EXPECT_EQ(c2.ttsSystemVoiceWin, std::string("Microsoft Aria Online"));
        EXPECT_EQ(c2.ttsSystemVoiceMac, std::string("com.apple.voice.premium.en-US.Zoe"));
        EXPECT_EQ(getConfiguredTtsVoice(c2, TtsVoicePlatform::GeminiOfficial), std::string("Sulafat"));
        EXPECT_EQ(getConfiguredTtsVoice(c2, TtsVoicePlatform::BailianOfficial), std::string("xunanchuan_v3.1"));
        EXPECT_EQ(getConfiguredTtsVoice(c2, TtsVoicePlatform::OpenAiOfficial), std::string("cedar"));
        EXPECT_EQ(getConfiguredTtsVoice(c2, TtsVoicePlatform::CloudCustom), std::string("custom_narrator"));
        EXPECT_EQ(getConfiguredTtsVoice(c2, TtsVoicePlatform::LocalKokoro), std::string("bm_george"));
        EXPECT_EQ(getConfiguredTtsVoice(c2, TtsVoicePlatform::LocalLfmAudio), std::string("male"));
        EXPECT_EQ(getConfiguredTtsVoice(c2, TtsVoicePlatform::LocalTinyVoca), std::string("M2"));
        EXPECT_EQ(getConfiguredTtsVoice(c2, TtsVoicePlatform::ExternalApi), std::string("af_bella"));
        EXPECT_EQ(getConfiguredTtsSpeed(c2, TtsVoicePlatform::GeminiOfficial), 0.75);
        EXPECT_EQ(getConfiguredTtsStyle(c2, TtsVoicePlatform::GeminiOfficial), std::string("clear"));
        EXPECT_EQ(getConfiguredTtsSpeed(c2, TtsVoicePlatform::BailianOfficial), 1.30);
        EXPECT_EQ(getConfiguredTtsPitch(c2, TtsVoicePlatform::BailianOfficial), 1.15);

        auto makeTtsModel = [](const char* id, const char* name, const char* path) {
            InstalledModel m;
            m.id = id;
            m.displayName = name;
            m.alias = id;
            m.role = ModelRole::TextToSpeech;
            m.modelPath = path;
            return m;
        };
        const InstalledModel mKok = makeTtsModel("kokoro-82m", "Kokoro 82M", "kok.gguf");
        const InstalledModel mLfm = makeTtsModel("lfm3-audio-2b-q4_k_m", "LFM3-Audio 2B", "lfm.gguf");
        const InstalledModel mTiny = makeTtsModel("tiny-voca-4.5m", "Tiny-Voca 4.5M", "tiny.gguf");
        c2.ai.provider = "builtin_local";
        c2.ai.activeTtsModelId = mKok.id;
        EXPECT_EQ(TtsLocalConfig::fromAppConfig(c2, { mKok, mLfm, mTiny }).voiceHint, std::string("bm_george"));
        c2.ai.activeTtsModelId = mLfm.id;
        EXPECT_EQ(TtsLocalConfig::fromAppConfig(c2, { mKok, mLfm, mTiny }).voiceHint, std::string("male"));
        c2.ai.activeTtsModelId = mTiny.id;
        EXPECT_EQ(TtsLocalConfig::fromAppConfig(c2, { mKok, mLfm, mTiny }).voiceHint, std::string("M2"));

        // Gemini Interactions wire payload composes speed & style cleanly into speech_metadata.style
        TtsCloudConfig gCfg;
        gCfg.enabled = true;
        gCfg.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        gCfg.model = "gemini-3.8-flash-lite-tts";
        gCfg.apiKey = "k";
        gCfg.voice = "Kore";
        const std::string gBaseKey = computeTtsCacheKey(gCfg, "hello");
        gCfg.speed = 0.75;
        gCfg.style = "clear";
        const std::string gPayload = buildGeminiInteractionsTtsPayloadJson(gCfg, "hello", true);
        EXPECT_TRUE(gPayload.find("speaking slowly") != std::string::npos);
        EXPECT_TRUE(gPayload.find("carefully enunciated") != std::string::npos);
        EXPECT_TRUE(computeTtsCacheKey(gCfg, "hello") != gBaseKey);

        // Bailian SpeechSynthesizer emits input.rate & input.pitch only when non-default
        TtsCloudConfig bCfg;
        bCfg.enabled = true;
        bCfg.endpoint = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
        bCfg.model = "qwen-audio-3.1-tts-flash";
        bCfg.apiKey = "k";
        bCfg.voice = "longanlingxin_v3.1";
        JsonValue bjDef, bjMod;
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(bCfg, "你好", "zh-CN"), bjDef));
        EXPECT_FALSE(bjDef.get("input").has("rate"));
        EXPECT_FALSE(bjDef.get("input").has("pitch"));
        const std::string bBaseKey = computeTtsCacheKey(bCfg, "你好", "zh-CN");
        bCfg.speed = 1.30;
        bCfg.pitch = 1.15;
        EXPECT_TRUE(JsonValue::parse(buildBailianTtsPayloadJson(bCfg, "你好", "zh-CN"), bjMod));
        EXPECT_EQ(bjMod.get("input").get("rate").asDouble(), 1.30);
        EXPECT_EQ(bjMod.get("input").get("pitch").asDouble(), 1.15);
        EXPECT_TRUE(computeTtsCacheKey(bCfg, "你好", "zh-CN") != bBaseKey);

        // Built-in Local TTS emits "speed" when non-default and separates cache keys
        TtsLocalConfig lCfg;
        lCfg.enabled = true;
        lCfg.modelId = "kokoro-82m";
        lCfg.voiceHint = "af_heart";
        const auto lpDef = planLocalTtsRequest(lCfg, "hello");
        JsonValue ljDef, ljFast;
        EXPECT_TRUE(JsonValue::parse(buildLocalTtsPayloadJson(lpDef, "hello"), ljDef));
        EXPECT_FALSE(ljDef.has("speed"));
        lCfg.speed = 1.30;
        const auto lpFast = planLocalTtsRequest(lCfg, "hello");
        EXPECT_TRUE(JsonValue::parse(buildLocalTtsPayloadJson(lpFast, "hello"), ljFast));
        EXPECT_EQ(ljFast.get("speed").asDouble(), 1.30);
        EXPECT_TRUE(computeLocalTtsCacheKey(lCfg, lpFast, "hello") != computeLocalTtsCacheKey(lCfg, lpDef, "hello"));
    }
}

void testCloudTtsTransientRetryAndCancel() {
    resetCloudTtsCapCacheForTests();
    TestHttpMockServer srv;

    const std::vector<uint8_t> pcm(960, 0x1A);
    const std::string b64Audio = base64Encode(pcm.data(), pcm.size());
    const std::string okSseLine =
        "{\"delta\":{\"type\":\"audio\",\"mime_type\":\"audio/l16;rate=24000\",\"data\":\"" + b64Audio + "\"}}";

    std::atomic<int> mode{ 0 };
    std::atomic<int> hits{ 0 };
    std::mutex cancelMu;
    std::condition_variable cancelCv;
    bool sawFirstCancelTarget = false;

    EXPECT_TRUE(srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
        if (req.path != "/v1beta/interactions") return MockHttpReply::text(404, "not found");
        const int n = ++hits;
        const int m = mode.load(std::memory_order_acquire);
        if (m == 1) {
            // Two transient 429s followed by success on attempt #3
            if (n <= 2) {
                return MockHttpReply::json(429,
                    R"({"error":{"message":"Rate limit exceeded (limit: 10 requests per minute on Tier 1).","code":"too_many_requests"}})");
            }
            return MockHttpReply::sse({ okSseLine }, false);
        }
        if (m == 2) {
            // Persistent hard 429 across all 3 attempts
            return MockHttpReply::json(429,
                R"({"error":{"message":"Rate limit exceeded (limit: 10 requests per minute on Tier 1).","code":"too_many_requests"}})");
        }
        if (m == 3) {
            // 503 then success on attempt #2
            if (n == 1) return MockHttpReply::json(503, R"({"error":{"message":"Service temporarily overloaded"}})");
            return MockHttpReply::sse({ okSseLine }, false);
        }
        if (m == 4) {
            // Empty 200 SSE stream then success on attempt #2
            if (n == 1) return MockHttpReply::sse({ "{\"event_type\":\"interaction.complete\"}" }, false);
            return MockHttpReply::sse({ okSseLine }, false);
        }
        if (m == 5) {
            // Instant cancel during retry backoff after first 429
            {
                std::lock_guard<std::mutex> lk(cancelMu);
                sawFirstCancelTarget = true;
            }
            cancelCv.notify_all();
            return MockHttpReply::json(429, R"({"error":{"message":"Rate limit exceeded"}})");
        }
        if (m == 6) {
            // Non-retryable 401 auth error must fail fast on attempt #1
            return MockHttpReply::json(401, R"({"error":{"message":"Invalid API key"}})");
        }
        // Mode 7: multi-chunk SSE stream for rapid mid-stream cancellation stress
        return MockHttpReply::sse({ okSseLine, okSseLine, okSseLine, okSseLine }, false);
    }));

    TtsCloudConfig cfg;
    cfg.enabled = true;
    cfg.endpoint = srv.baseUrl() + "/v1beta";
    cfg.model = "gemini-3.8-flash-lite-tts";
    cfg.apiKey = "AIzaSyTestRetryKey";
    cfg.voice = "Kore";

    // 1. Two transient HTTP 429 responses recover automatically on attempt #3
    mode.store(1);
    hits.store(0);
    {
        const auto r = synthesizeCloudTtsStream(cfg, "transient_429", nullptr, nullptr, "-");
        EXPECT_TRUE(r.ok && !r.cancelled && r.fullPcm.size() == pcm.size());
        EXPECT_EQ(hits.load(), 3);
    }

    // 2. Hard HTTP 429 stops after 3 attempts and preserves the parsed API error message
    mode.store(2);
    hits.store(0);
    {
        const auto r = synthesizeCloudTtsStream(cfg, "hard_429", nullptr, nullptr, "-");
        EXPECT_TRUE(!r.ok && !r.cancelled);
        EXPECT_EQ(hits.load(), 3);
        EXPECT_TRUE(r.error.find("429") != std::string::npos);
        EXPECT_TRUE(r.error.find("10 requests per minute") != std::string::npos);
    }

    // 3. Transient HTTP 503 recovers on attempt #2
    mode.store(3);
    hits.store(0);
    {
        const auto r = synthesizeCloudTtsStream(cfg, "transient_503", nullptr, nullptr, "-");
        EXPECT_TRUE(r.ok && hits.load() == 2 && r.fullPcm.size() == pcm.size());
    }

    // 4. Empty 200 SSE stream recovers on attempt #2
    mode.store(4);
    hits.store(0);
    {
        const auto r = synthesizeCloudTtsStream(cfg, "empty_200", nullptr, nullptr, "-");
        EXPECT_TRUE(r.ok && hits.load() == 2 && r.fullPcm.size() == pcm.size());
    }

    // 5. signalCancel during 429 retry backoff wakes immediately without firing attempt #2
    mode.store(5);
    hits.store(0);
    {
        std::lock_guard<std::mutex> lk(cancelMu);
        sawFirstCancelTarget = false;
    }
    {
        std::atomic<bool> cancel{ false };
        std::thread canceler([&]() {
            {
                std::unique_lock<std::mutex> lk(cancelMu);
                cancelCv.wait_for(lk, std::chrono::seconds(2), [&]() { return sawFirstCancelTarget; });
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            signalCancel(cancel);
        });
        const uint64_t t0 = platform::monotonicMs();
        const auto r = synthesizeCloudTtsStream(cfg, "cancel_backoff", nullptr, &cancel, "-");
        const uint64_t elapsed = platform::monotonicMs() - t0;
        canceler.join();
        EXPECT_TRUE(!r.ok && r.cancelled);
        EXPECT_EQ(hits.load(), 1);
        EXPECT_TRUE(elapsed < 400);
    }

    // 6. Non-retryable 401 fails fast without retrying
    mode.store(6);
    hits.store(0);
    {
        const auto r = synthesizeCloudTtsStream(cfg, "bad_auth", nullptr, nullptr, "-");
        EXPECT_TRUE(!r.ok && !r.cancelled && hits.load() == 1);
        EXPECT_TRUE(r.error.find("401") != std::string::npos);
    }

    // 7. Rapid mid-stream cancellations (10 rounds) never poison pooled HTTP or cache partial WAVs
    mode.store(7);
    hits.store(0);
    {
        std::error_code ec;
        const std::string cacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_rapid_cancel_tts_cache");
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
        for (int round = 0; round < 10; ++round) {
            std::atomic<bool> cancel{ false };
            const std::string word = "rapid_word_" + std::to_string(round);
            const auto r = synthesizeCloudTtsStream(
                cfg, word,
                [&](const uint8_t*, size_t, uint32_t) {
                    signalCancel(cancel);
                    return false; // Abort right after first chunk
                },
                &cancel, cacheDir);
            EXPECT_TRUE(!r.ok && r.cancelled);
            std::vector<uint8_t> shouldBeEmpty;
            EXPECT_FALSE(tryReadCachedTtsWav(cacheDir, computeTtsCacheKey(cfg, word), shouldBeEmpty));
        }
        // Final uncancelled request succeeds cleanly and caches complete 4-chunk PCM
        const auto finalRes = synthesizeCloudTtsStream(cfg, "final_clean", nullptr, nullptr, cacheDir);
        EXPECT_TRUE(finalRes.ok && !finalRes.cancelled && finalRes.fullPcm.size() == pcm.size() * 4);
        std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
    }

    srv.stop();
    resetCloudTtsCapCacheForTests();
}
