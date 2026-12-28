#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/model_manager.h"
#include "audio/audio_codec.h"
#include "audio/tts_cloud.h"
#include "audio/tts_lang.h"
#include "audio/tts_local.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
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

    srv.stop();
    resetCloudTtsCapCacheForTests();
}
