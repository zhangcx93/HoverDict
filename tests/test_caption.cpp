#include "test_harness.h"

#include "ai/ai_internal.h"
#include "ai/model_manager.h"
#include "app/app_services.h"
#include "audio/audio_capture.h"
#include "audio/audio_codec.h"
#include "caption/caption_client.h"
#include "caption/caption_reconciler.h"
#include "caption/vad_chunker.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/key_codes.h"
#include "input/hotkey_state.h"
#include "ui/caption_layout.h"

#include <cmath>
#include <cstring>
#include <fstream>
#include <unordered_set>
#include <vector>

using namespace hoverdict;

namespace {

std::vector<int16_t> makeSineSpeechPcm16(size_t durationMs, float amplitude, float f1Hz = 520.0f, float f2Hz = 1380.0f) {
    const size_t total = (kCaptionSampleRate * durationMs) / 1000;
    std::vector<int16_t> out(total, 0);
    for (size_t i = 0; i < total; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kCaptionSampleRate);
        // Modulated 2-formant synthetic voiced signal (passes ZCR & 260-3500Hz voice-band check)
        const float env = 0.72f + 0.28f * std::sin(2.0f * 3.14159265f * 6.5f * t);
        const float v = amplitude * env * (0.65f * std::sin(2.0f * 3.14159265f * f1Hz * t) +
                                           0.35f * std::sin(2.0f * 3.14159265f * f2Hz * t));
        const int s = static_cast<int>(std::lround(std::max(-1.0f, std::min(1.0f, v)) * 32767.0f));
        out[i] = static_cast<int16_t>(s);
    }
    return out;
}

} // namespace

void testLiveCaptionPipelineAndLayout() {
    // 1) AudioCodec: 48 kHz stereo float/int16 -> 16 kHz mono resample, soft-knee mixer, WAV, Base64 & cloud encode
    {
        const size_t frames48k = 4800; // 100 ms @ 48 kHz
        std::vector<float> stereo48k(frames48k * 2);
        for (size_t i = 0; i < frames48k; ++i) {
            const float t = static_cast<float>(i) / 48000.0f;
            const float s = 0.5f * std::sin(2.0f * 3.14159265f * 440.0f * t);
            stereo48k[i * 2 + 0] = s;
            stereo48k[i * 2 + 1] = s;
        }
        std::vector<int16_t> mono16k;
        downmixAndResampleFloatTo16kMono(stereo48k.data(), frames48k, 2, 48000, mono16k);
        EXPECT_EQ(mono16k.size(), static_cast<size_t>(1600)); // 100 ms @ 16 kHz
        const float rms = computePcm16Rms(mono16k.data(), mono16k.size());
        EXPECT_TRUE(rms > 0.30f && rms < 0.40f);
        const float meter = computePcm16MeterLevel(mono16k.data(), mono16k.size());
        EXPECT_TRUE(meter > 0.35f && meter <= 1.0f);

        // Soft-knee stream mixer never overflows int16 full scale
        std::vector<int16_t> loudA(320, 26000), loudB(320, 26000), mixed;
        mixPcm16MonoStreams(loudA.data(), loudA.size(), loudB.data(), loudB.size(), mixed);
        EXPECT_EQ(mixed.size(), static_cast<size_t>(320));
        EXPECT_TRUE(mixed[0] > 26000 && mixed[0] <= 32767);

        // RIFF WAVE container header verification
        std::vector<uint8_t> wav;
        encodePcm16MonoToWav(mono16k.data(), mono16k.size(), kCaptionSampleRate, wav);
        EXPECT_EQ(wav.size(), static_cast<size_t>(44 + mono16k.size() * 2));
        EXPECT_TRUE(std::memcmp(wav.data(), "RIFF", 4) == 0);
        EXPECT_TRUE(std::memcmp(wav.data() + 8, "WAVEfmt ", 8) == 0);

        // Base64 RFC 4648 test vectors
        const std::string hello = "HoverDict-CC";
        EXPECT_EQ(base64Encode(reinterpret_cast<const uint8_t*>(hello.data()), hello.size()),
                  std::string("SG92ZXJEaWN0LUND"));

        // 5.1 Surround (6-ch) ITU-R BS.775 downmix: preserves Channel 2 (Front Center dialogue) & rejects Channel 3 (LFE)
        std::vector<float> surroundCenterOnly(frames48k * 6, 0.0f);
        std::vector<float> surroundLfeOnly(frames48k * 6, 0.0f);
        for (size_t i = 0; i < frames48k; ++i) {
            const float t = static_cast<float>(i) / 48000.0f;
            surroundCenterOnly[i * 6 + 2] = 0.6f * std::sin(2.0f * 3.14159265f * 440.0f * t); // Ch 2 = FC
            surroundLfeOnly[i * 6 + 3]    = 0.8f * std::sin(2.0f * 3.14159265f * 60.0f * t);  // Ch 3 = LFE
        }
        std::vector<int16_t> centerOut, lfeOut;
        downmixAndResampleFloatTo16kMono(surroundCenterOnly.data(), frames48k, 6, 48000, centerOut);
        downmixAndResampleFloatTo16kMono(surroundLfeOnly.data(), frames48k, 6, 48000, lfeOut);
        EXPECT_TRUE(computePcm16Rms(centerOut.data(), centerOut.size()) > 0.25f);
        EXPECT_TRUE(computePcm16Rms(lfeOut.data(), lfeOut.size()) < 0.0001f);

        // Stateful StreamingResampler16k across 10 x 10ms WASAPI packets (zero packet-boundary phase drops)
        StreamingResampler16k streamRes;
        std::vector<int16_t> packetAccum;
        for (size_t p = 0; p < 10; ++p) {
            streamRes.processFloat(stereo48k.data() + p * 480 * 2, 480, 2, 48000, packetAccum);
        }
        EXPECT_EQ(packetAccum.size(), static_cast<size_t>(1600));

        // Peak-safe speech gain normalization gently lifts quiet audible speech (capped <= 3x; never blows up hiss)
        auto quietSpeech = makeSineSpeechPcm16(600, 0.05f);
        const float quietRmsBefore = computePcm16Rms(quietSpeech.data(), quietSpeech.size());
        normalizeSpeechPcm16Chunk(quietSpeech);
        const float quietRmsAfter = computePcm16Rms(quietSpeech.data(), quietSpeech.size());
        EXPECT_TRUE(quietRmsAfter > quietRmsBefore * 2.2f && quietRmsAfter < 0.25f);
        auto faintHiss = makeSineSpeechPcm16(600, 0.004f);
        const float hissBefore = computePcm16Rms(faintHiss.data(), faintHiss.size());
        normalizeSpeechPcm16Chunk(faintHiss);
        EXPECT_EQ(computePcm16Rms(faintHiss.data(), faintHiss.size()), hissBefore);

        // Lossless 16 kHz 16-bit WAV cloud encoder for <= 8s speech turns (preserves crisp consonants)
        auto speech1s = makeSineSpeechPcm16(1000, 0.35f);
        EncodedAudioChunk enc;
        EXPECT_TRUE(encodeCaptionAudioForCloud(speech1s.data(), speech1s.size(), kCaptionSampleRate, true, enc));
        EXPECT_EQ(enc.mimeType, std::string("audio/wav"));
        EXPECT_EQ(enc.bytes.size(), static_cast<size_t>(44 + speech1s.size() * 2));

        // Unified ChatCallRequest multimodal audio payload builders (Gemini 3.6 MINIMAL thinking + OpenAI input_audio)
        ai_detail::ChatCallRequest gemReq;
        gemReq.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        gemReq.model = "gemini-3.6-flash";
        gemReq.systemPrompt = "Transcribe";
        gemReq.userText = "[Current audio clip]";
        gemReq.audioBytes = &wav;
        gemReq.audioMimeType = "audio/wav";
        gemReq.schema = ai_detail::AiJsonSchemaKind::None;
        JsonValue gemJson = ai_detail::buildGeminiNativePayload(gemReq);
        EXPECT_EQ(gemJson.get("generationConfig").get("thinkingConfig").get("thinkingLevel").asString(),
                  std::string("MINIMAL"));
        const auto& gemParts = gemJson.get("contents").asArray()[0].get("parts").asArray();
        EXPECT_EQ(gemParts.size(), static_cast<size_t>(2));
        EXPECT_EQ(gemParts[0].get("inlineData").get("mimeType").asString(), std::string("audio/wav"));

        ai_detail::ChatCallRequest asrReq;
        asrReq.endpoint = "http://127.0.0.1:18082";
        asrReq.model = "qwen3-asr";
        asrReq.audioBytes = &wav;
        asrReq.audioFormatTag = "wav";
        asrReq.schema = ai_detail::AiJsonSchemaKind::None;
        JsonValue asrJson = ai_detail::buildOpenAiCompatiblePayload(asrReq, ai_detail::CloudConnectorKind::GenericOpenAi);
        const auto& asrParts = asrJson.get("messages").asArray()[0].get("content").asArray();
        EXPECT_EQ(asrParts.size(), static_cast<size_t>(1));
        EXPECT_EQ(asrParts[0].get("type").asString(), std::string("input_audio"));
    }

    // 2) VadClauseChunker: silence & 50 Hz hum emit 0 chunks; breath pause & fast-talk monologue cut cleanly
    {
        VadClauseChunker vad;
        std::vector<SpeechAudioChunk> emitted;
        auto sink = [&](SpeechAudioChunk&& c) { emitted.push_back(std::move(c)); };

        // A) 3 seconds of digital silence -> 0 chunks
        std::vector<int16_t> silence3s(kCaptionSampleRate * 3, 0);
        vad.feedPcm16(silence3s.data(), silence3s.size(), sink);
        EXPECT_EQ(emitted.size(), static_cast<size_t>(0));

        // B) 2 seconds of low-frequency 50 Hz mains hum -> 0 chunks (attenuated by voice-band high-pass + low ZCR)
        std::vector<int16_t> hum2s(kCaptionSampleRate * 2);
        for (size_t i = 0; i < hum2s.size(); ++i) {
            float t = static_cast<float>(i) / static_cast<float>(kCaptionSampleRate);
            hum2s[i] = static_cast<int16_t>(std::sin(2.0f * 3.14159265f * 50.0f * t) * 700.0f);
        }
        vad.feedPcm16(hum2s.data(), hum2s.size(), sink);
        EXPECT_EQ(emitted.size(), static_cast<size_t>(0));

        // C) 1.55s voiced clause followed by 320ms breath pause -> emits 1 non-continuation chunk
        auto clause1 = makeSineSpeechPcm16(1550, 0.28f);
        std::vector<int16_t> pause320ms((kCaptionSampleRate * 320) / 1000, 0);
        vad.feedPcm16(clause1.data(), clause1.size(), sink);
        vad.feedPcm16(pause320ms.data(), pause320ms.size(), sink);
        EXPECT_EQ(emitted.size(), static_cast<size_t>(1));
        if (!emitted.empty()) {
            EXPECT_TRUE(!emitted[0].isContinuation);
            EXPECT_TRUE(emitted[0].pcm16Mono.size() >= kCaptionSampleRate); // >= 1.0s
        }

        // D) 2.5s non-stop fast talker with a subtle syllable energy dip around 1.5s -> cuts cleanly + sets continuation
        emitted.clear();
        vad.reset();
        auto fastPartA = makeSineSpeechPcm16(1500, 0.30f);
        auto valleyDip = makeSineSpeechPcm16(80, 0.04f);
        auto fastPartB = makeSineSpeechPcm16(850, 0.30f);
        vad.feedPcm16(fastPartA.data(), fastPartA.size(), sink);
        vad.feedPcm16(valleyDip.data(), valleyDip.size(), sink);
        vad.feedPcm16(fastPartB.data(), fastPartB.size(), sink);
        EXPECT_EQ(emitted.size(), static_cast<size_t>(1));
        vad.flush(sink);
        EXPECT_EQ(emitted.size(), static_cast<size_t>(2));
        if (emitted.size() == 2) {
            EXPECT_TRUE(!emitted[0].isContinuation);
            EXPECT_TRUE(emitted[1].isContinuation);
        }
    }

    // 3) CaptionReconciler: R:/O:/T: streaming protocol, Qwen3-ASR & hallucination sanitization, revise_prev & long-clause split
    {
        EXPECT_EQ(sanitizeCaptionTranscript("language English\nHello everyone, welcome back!"),
                  std::string("Hello everyone, welcome back!"));
        EXPECT_EQ(sanitizeCaptionTranscript("<think> analyzing audio </think>language Chinese\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD"),
                  std::string("\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD"));
        EXPECT_TRUE(sanitizeCaptionTranscript("[Music]").empty());
        EXPECT_TRUE(sanitizeCaptionTranscript("Thank you for watching!").empty());

        auto p1 = parseCaptionProtocolText("O: We need to optimize the latency.\nT: \xE6\x88\x91\xE4\xBB\xAC\xE9\x9C\x80\xE8\xA6\x81\xE4\xBC\x98\xE5\x8C\x96\xE5\xBB\xB6\xE8\xBF\x9F\xE3\x80\x82",
                                           CaptionDisplayMode::Bilingual);
        EXPECT_TRUE(p1.sawStructuredTag && !p1.explicitlyEmpty);
        EXPECT_EQ(p1.original, std::string("We need to optimize the latency."));
        EXPECT_EQ(p1.translation, std::string("\xE6\x88\x91\xE4\xBB\xAC\xE9\x9C\x80\xE8\xA6\x81\xE4\xBC\x98\xE5\x8C\x96\xE5\xBB\xB6\xE8\xBF\x9F\xE3\x80\x82"));

        auto pEmpty = parseCaptionProtocolText("O:\nT:", CaptionDisplayMode::Bilingual);
        EXPECT_TRUE(pEmpty.explicitlyEmpty);

        CaptionReconciler rec;
        uint64_t s1 = rec.beginSegment(false, 1000);
        rec.finalizeSegment(s1, parseCaptionProtocolText("O: Let's deploy to neural net\nT: \xE9\x83\xA8\xE7\xBD\xB2\xE5\x88\xB0\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91", CaptionDisplayMode::Bilingual), 1200);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(1));

        // Next turn uses R: to revise boundary truncation on previous segment in-place!
        uint64_t s2 = rec.beginSegment(true, 2000);
        auto p2 = parseCaptionProtocolText(
            "R: Let's deploy to the neural network.\n"
            "O: And measure real-time throughput.\n"
            "T: \xE5\xB9\xB6\xE6\xB5\x8B\xE9\x87\x8F\xE5\xAE\x9E\xE6\x97\xB6\xE5\x90\x9E\xE5\x90\x90\xE9\x87\x8F\xE3\x80\x82",
            CaptionDisplayMode::Bilingual);
        rec.updateStreamingSegment(s2, p2, 2100);
        rec.finalizeSegment(s2, p2, 2200);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(rec.segments()[0].original, std::string("Let's deploy to the neural network."));
        EXPECT_EQ(rec.segments()[1].original, std::string("And measure real-time throughput."));
        EXPECT_TRUE(rec.buildRollingContextBlock().find("neural network") != std::string::npos);

        // Lazy pending segment allocation: [SILENCE] turn NEVER pushes or flickers an empty segment!
        const uint64_t sSilent = rec.allocatePendingSegmentId();
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
        rec.finalizeSegment(sSilent, parseCaptionProtocolText("O: [SILENCE]", CaptionDisplayMode::Bilingual),
                            2500, false, /*allowPostHocSplit=*/false);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));

        const uint64_t sLazy = rec.allocatePendingSegmentId();
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
        auto pLazy = parseCaptionProtocolText("O: Crisp live audio.\nT: \xE6\xB8\x85\xE6\x99\xB0\xE7\x9A\x84\xE5\xAE\x9E\xE6\x97\xB6\xE9\x9F\xB3\xE9\xA2\x91\xE3\x80\x82",
                                              CaptionDisplayMode::Bilingual);
        EXPECT_TRUE(rec.upsertStreamingSegment(sLazy, false, pLazy, 2600));
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(3));
        rec.finalizeSegment(sLazy, pLazy, 2700, false, /*allowPostHocSplit=*/false);
        EXPECT_EQ(rec.segments().back().original, std::string("Crisp live audio."));
        // Rolling context block contains prior originals only (never prior translations) to prevent hallucination
        EXPECT_TRUE(rec.buildRollingContextBlock().find("Crisp live audio.") != std::string::npos);
        EXPECT_TRUE(rec.buildRollingContextBlock().find("\xE6\xB8\x85\xE6\x99\xB0\xE7\x9A\x84") == std::string::npos);

        // In-place progressive sentence extension + auto-correction + physical speech-rate anti-hallucination
        EXPECT_EQ(joinOverlapDedupedTranscript("In modern cloud computing", "cloud computing high-speed fiber"),
                  std::string("In modern cloud computing high-speed fiber"));
        ParsedCaptionTurn earlyPrefix{ "", "In modern", "", true, false };
        auto held = reconcileExtendedSentenceTurn("In modern cloud comp", "\xE5\x9C\xA8\xE7\x8E\xB0\xE4\xBB\xA3\xE4\xBA\x91", earlyPrefix, false);
        EXPECT_EQ(held.original, std::string("In modern cloud comp")); // Holds steady during prefix traversal!
        ParsedCaptionTurn correctedExt{ "", "In modern cloud computing, high-speed fiber networks.",
                                        "\xE5\x9C\xA8\xE7\x8E\xB0\xE4\xBB\xA3\xE4\xBA\x91\xE8\xAE\xA1\xE7\xAE\x97\xE4\xB8\xAD\xEF\xBC\x8C\xE9\xAB\x98\xE9\x80\x9F\xE5\x85\x89\xE7\xBA\xA4\xE7\xBD\x91\xE7\xBB\x9C\xE3\x80\x82", true, false };
        auto extDone = reconcileExtendedSentenceTurn("In modern cloud comp", "\xE5\x9C\xA8\xE7\x8E\xB0\xE4\xBB\xA3\xE4\xBA\x91", correctedExt, true);
        EXPECT_EQ(extDone.original, std::string("In modern cloud computing, high-speed fiber networks."));

        CaptionReconciler flowRec;
        auto prep1 = flowRec.prepareTurnContext(false, 1000);
        EXPECT_TRUE(!prep1.extendingExistingSegment);
        flowRec.finalizeSegment(prep1.targetSegmentId,
                                parseCaptionProtocolText("O: In modern cloud comp\nT: \xE5\x9C\xA8\xE7\x8E\xB0\xE4\xBB\xA3\xE4\xBA\x91", CaptionDisplayMode::Bilingual),
                                1500, false, false);
        // Incomplete sentence without terminal period -> next slice extends the SAME segmentId in place!
        auto prep2 = flowRec.prepareTurnContext(true, 2800);
        EXPECT_TRUE(prep2.extendingExistingSegment && prep2.targetSegmentId == prep1.targetSegmentId);
        flowRec.finalizeSegment(prep2.targetSegmentId, extDone, 3100, true, false, /*preserveExistingOnSilence=*/true);
        EXPECT_EQ(flowRec.segments().size(), static_cast<size_t>(1));
        // Completed sentence ending in '.' -> next slice starts a NEW segment below it!
        auto prep3 = flowRec.prepareTurnContext(false, 4200);
        EXPECT_TRUE(!prep3.extendingExistingSegment && prep3.targetSegmentId != prep1.targetSegmentId);
        // >= 8s silence clears stale rolling context
        auto prepStale = flowRec.prepareTurnContext(false, 15000);
        EXPECT_TRUE(prepStale.rollingContextBlock.empty());

        // Speech-rate plausibility guard rejects 25-word hallucination on a 0.9s noise clip
        EXPECT_TRUE(isPlausibleSpeechForAudioDuration("Hello everyone, welcome back.", "", 1.6));
        EXPECT_TRUE(!isPlausibleSpeechForAudioDuration(
            "This is a massive twenty five word hallucinated paragraph generated from less than one second of quiet background audio noise.",
            "", 0.90));

        // Very long run-on clause splits cleanly into <= 2 balanced display couplets
        CaptionSegment runOn;
        runOn.id = 99;
        runOn.original = "When official subtitles are completely missing on a fast live stream or technical keynote, "
                         "real-time clause chunking keeps every passing line readable without flooding the screen.";
        runOn.translation = "\xE5\xBD\x93\xE7\x9B\xB4\xE6\x92\xAD\xE6\x88\x96\xE6\x8A\x80\xE6\x9C\xAF\xE6\xBC\x94\xE8\xAE\xB2\xE5\xAE\x8C\xE5\x85\xA8\xE7\xBC\xBA\xE5\xB0\x91\xE5\xAE\x98\xE6\x96\xB9\xE5\xAD\x97\xE5\xB9\x95\xE6\x97\xB6\xEF\xBC\x8C"
                            "\xE5\xAE\x9E\xE6\x97\xB6\xE6\x84\x8F\xE7\xBE\xA4\xE5\x88\x87\xE5\x88\x86\xE8\x83\xBD\xE8\xAE\xA9\xE6\xAF\x8F\xE4\xB8\x80\xE8\xA1\x8C\xE5\xAD\x97\xE5\xB9\x95\xE9\x83\xBD\xE6\xB8\x85\xE6\x99\xB0\xE6\x98\x93\xE8\xAF\xBB\xE3\x80\x82";
        auto couplets = splitLongCaptionClauseIfNeeded(runOn, 105, 42);
        EXPECT_EQ(couplets.size(), static_cast<size_t>(2));
        EXPECT_TRUE(!couplets[0].original.empty() && !couplets[1].original.empty());
        EXPECT_TRUE(!couplets[0].translation.empty() && !couplets[1].translation.empty());
    }

    // 4) CaptionClient Route Resolution & SpeechRecognition Model Catalog / Auto-Bind Protection
    {
        const auto& cat = getOfficialModelCatalog();
        bool foundQwenAsr17 = false, foundQwenAsr06 = false, foundGemmaOmni = false;
        for (const auto& entry : cat) {
            if (entry.id == "qwen3-asr-1.7b-q8_0" && entry.role == ModelRole::SpeechRecognition) foundQwenAsr17 = true;
            if (entry.id == "qwen3-asr-0.6b-q8_0" && entry.role == ModelRole::SpeechRecognition) foundQwenAsr06 = true;
            if (entry.id == "gemma-4-e2b-q4_0" && entry.role == ModelRole::VisionAndTranslate &&
                isAudioCapableOmniModelName(entry.id)) {
                foundGemmaOmni = true;
            }
        }
        EXPECT_TRUE(foundQwenAsr17 && foundQwenAsr06 && foundGemmaOmni);
        EXPECT_TRUE(isSpeechModelName("Qwen3-ASR-1.7B-Q8_0.gguf"));

        // Temporary sandbox models dir with an installed Qwen3-ASR speech model
        const std::wstring sandboxDirW = tempTestDirW() + L"hoverdict_caption_models_test";
        const std::string sandboxDir = wideToUtf8(sandboxDirW);
        std::error_code fsEc;
        std::filesystem::remove_all(fsPathFromUtf8(sandboxDir), fsEc);
        ensureDirRecursiveUtf8(sandboxDir);
        const std::string ggufPath = sandboxDir + "/qwen3-asr-0.6b-q8_0.gguf";
        const std::string mmprojPath = sandboxDir + "/mmproj-qwen3-asr-0.6b-f16.gguf";
        {
            std::ofstream g1(fsPathFromUtf8(ggufPath), std::ios::binary);
            g1 << "GGUF";
            std::ofstream g2(fsPathFromUtf8(mmprojPath), std::ios::binary);
            g2 << "GGUF";
        }
        ModelManager mm(sandboxDirW);
        std::string addedId, addErr;
        EXPECT_TRUE(mm.addManualModel(
            "Qwen3-ASR 0.6B (Fast Speech)",
            ggufPath,
            mmprojPath,
            ModelRole::SpeechRecognition,
            false,
            addedId,
            addErr));
        EXPECT_TRUE(!addedId.empty());

        ModelManager mmReload(sandboxDirW);
        auto loadedList = mmReload.scanInstalledModels();
        EXPECT_EQ(loadedList.size(), static_cast<size_t>(1));
        EXPECT_TRUE(loadedList[0].role == ModelRole::SpeechRecognition);
        EXPECT_TRUE(!loadedList[0].hasVision()); // Speech mmproj must never masquerade as Vision VLM!

        // Speech-only model must NEVER be auto-bound as primary hover Vision/Text LLM
        AppConfig bindCfg;
        bindCfg.ai.provider = "builtin_local";
        bindCfg.ai.managedLlama.modelPath.clear();
        EXPECT_TRUE(!autoBindInstalledLocalModelIfNeeded(bindCfg, mmReload));
        EXPECT_TRUE(bindCfg.ai.managedLlama.modelPath.empty());

        // Route A: Gemini Cloud API -> RealtimeGeminiLive (WebSocket gemini-transcribe-live-1 + async SSE translate)
        AppConfig geminiCfg;
        geminiCfg.ai.enabled = true;
        geminiCfg.ai.provider = "cloud_api";
        geminiCfg.ai.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta/models";
        geminiCfg.ai.cloudModel = "gemini-3.6-flash";
        geminiCfg.ai.cloudApiKey = "test-key";
        auto rGemini = resolveCaptionRoute(geminiCfg, mmReload);
        EXPECT_TRUE(rGemini.kind == CaptionRouteKind::RealtimeGeminiLive);
        EXPECT_EQ(rGemini.translateModel, std::string("gemini-3.5-flash-lite"));
        EXPECT_EQ(rGemini.translateFallbackModel, std::string("gemini-3.6-flash"));

        // Explicit user override for cloudTranslateModel is respected with fallback to primary model
        geminiCfg.ai.cloudTranslateModel = "gemini-3.6-flash";
        auto rGeminiCustom = resolveCaptionRoute(geminiCfg, mmReload);
        EXPECT_EQ(rGeminiCustom.translateModel, std::string("gemini-3.6-flash"));

        // Route B: OpenAI Cloud API -> RealtimeOpenAi (WebSocket gpt-live-transcribe + async SSE translate)
        AppConfig oaiCfg;
        oaiCfg.ai.enabled = true;
        oaiCfg.ai.provider = "cloud_api";
        oaiCfg.ai.cloudEndpoint = "https://api.openai.com/v1/chat/completions";
        oaiCfg.ai.cloudModel = "gpt-4.1-mini";
        oaiCfg.ai.cloudApiKey = "sk-test";
        auto rOai = resolveCaptionRoute(oaiCfg, mmReload);
        EXPECT_TRUE(rOai.kind == CaptionRouteKind::RealtimeOpenAi);

        // Route B2: OpenRouter Gemini -> SinglePassCloudAudio (concurrent pipelined REST)
        AppConfig orCfg;
        orCfg.ai.enabled = true;
        orCfg.ai.provider = "cloud_api";
        orCfg.ai.cloudEndpoint = "https://openrouter.ai/api/v1/chat/completions";
        orCfg.ai.cloudModel = "google/gemini-3.5-flash-lite";
        orCfg.ai.cloudApiKey = "sk-or";
        auto rOr = resolveCaptionRoute(orCfg, mmReload);
        EXPECT_TRUE(rOr.kind == CaptionRouteKind::SinglePassCloudAudio);

        // Route C: Text-only Cloud LLM (DeepSeek) + installed local Qwen3-ASR -> Hybrid TwoStageLocalSpeech!
        AppConfig dsCfg;
        dsCfg.ai.enabled = true;
        dsCfg.ai.provider = "cloud_api";
        dsCfg.ai.cloudEndpoint = "https://api.deepseek.com/chat/completions";
        dsCfg.ai.cloudModel = "deepseek-chat";
        dsCfg.ai.cloudApiKey = "sk-ds";
        auto rHybrid = resolveCaptionRoute(dsCfg, mmReload);
        EXPECT_TRUE(rHybrid.kind == CaptionRouteKind::TwoStageLocalSpeech);
        EXPECT_EQ(rHybrid.localSpeechModel.id, addedId);
        EXPECT_EQ(rHybrid.translateModel, std::string("deepseek-chat"));

        std::filesystem::remove_all(fsPathFromUtf8(sandboxDir), fsEc);
    }

    // 5) CaptionLayout, Direct Word Hit-Test (Latin contractions + CJK compounds), Hotkey & Config Round-Trip
    {
        RectI work{ 0, 0, 1920, 1040 }, mon{ 0, 0, 1920, 1080 };
        RectI initR = ui::computeCaptionWindowPlacement(-100000, -100000, 680, 136, 1.0f, work, mon);
        EXPECT_EQ(initR.width(), 680);
        EXPECT_EQ(initR.height(), 136);
        EXPECT_EQ(initR.left, (1920 - 680) / 2);
        EXPECT_EQ(initR.bottom, 1040 - 72);

        auto lbls = ui::buildCaptionToolbarLabels(UiLang::En, false, AudioCaptureSource::System);
        auto meas = ui::estimateCaptionToolbarMeasure(lbls);
        auto cUnlocked = ui::computeCaptionChromeLayout(680.0f, 136.0f, 17, false, false, meas);
        auto cLocked   = ui::computeCaptionChromeLayout(680.0f, 136.0f, 17, true, false, meas);
        // Zero vertical glyph jump invariant across locked/hovered states
        EXPECT_EQ(cUnlocked.bodyViewportDip.top, cLocked.bodyViewportDip.top);
        EXPECT_EQ(cUnlocked.bodyViewportDip.left, cLocked.bodyViewportDip.left);
        EXPECT_TRUE(!cUnlocked.tallFeedMode);

        auto cTall = ui::computeCaptionChromeLayout(680.0f, 260.0f, 17, false, true, meas);
        EXPECT_TRUE(cTall.tallFeedMode && !cTall.jumpLivePillDip.empty());
        EXPECT_TRUE(ui::hitTestCaptionControls(cUnlocked,
                                               cUnlocked.closeBtnDip.left + 4.0f,
                                               cUnlocked.closeBtnDip.top + 4.0f,
                                               false, true) == ui::CaptionControlHit::CloseButton);
        EXPECT_TRUE(ui::hitTestCaptionControls(cUnlocked,
                                               cUnlocked.pauseBtnDip.left + 6.0f,
                                               cUnlocked.pauseBtnDip.top + 6.0f,
                                               false, true) == ui::CaptionControlHit::LivePauseToggle);
        EXPECT_TRUE(ui::hitTestCaptionControls(cUnlocked,
                                               cUnlocked.sourceSystemDip.left + 6.0f,
                                               cUnlocked.sourceSystemDip.top + 6.0f,
                                               false, true) == ui::CaptionControlHit::SourceSystemToggle);
        EXPECT_TRUE(ui::hitTestCaptionControls(cUnlocked,
                                               cUnlocked.sourceMicDip.left + 6.0f,
                                               cUnlocked.sourceMicDip.top + 6.0f,
                                               false, true) == ui::CaptionControlHit::SourceMicToggle);
        EXPECT_TRUE(ui::hitTestCaptionControls(cUnlocked,
                                               cUnlocked.transparentBtnDip.left + 6.0f,
                                               cUnlocked.transparentBtnDip.top + 6.0f,
                                               false, true) == ui::CaptionControlHit::TransparentToggle);
        // Left cluster: [Lock] [Transparent] [Pause] [Meter]; Right cluster: [System] [Mic] [ModeTrack] [Close]
        EXPECT_TRUE(cUnlocked.lockBtnDip.right < cUnlocked.transparentBtnDip.left);
        EXPECT_TRUE(cUnlocked.transparentBtnDip.right < cUnlocked.pauseBtnDip.left);
        EXPECT_TRUE(cUnlocked.pauseBtnDip.right < cUnlocked.meterSlotDip.left);
        EXPECT_TRUE(cUnlocked.meterSlotDip.right < cUnlocked.sourceSystemDip.left);
        EXPECT_TRUE(cUnlocked.sourceSystemDip.right < cUnlocked.sourceMicDip.left);
        EXPECT_TRUE(cUnlocked.sourceMicDip.right < cUnlocked.modeTrackDip.left);
        EXPECT_TRUE(cUnlocked.modeTrackDip.right < cUnlocked.closeBtnDip.left);
        // Locked Unlock pill anchors directly at top-left right where Lock sits above the text start
        EXPECT_EQ(cLocked.unlockPillDip.left, cUnlocked.lockBtnDip.left);
        // Ultra-narrow 360 DIP collapses System/Mic cleanly to icons with zero overlap!
        auto cNarrow = ui::computeCaptionChromeLayout(360.0f, 120.0f, 17, false, false, meas);
        EXPECT_TRUE(cNarrow.compactSourceIcons);
        EXPECT_TRUE(cNarrow.meterSlotDip.right < cNarrow.sourceSystemDip.left);
        EXPECT_TRUE(cNarrow.sourceMicDip.right <= cNarrow.modeTrackDip.left);
        // Independent System / Mic toggle transitions
        EXPECT_TRUE(ui::toggleCaptionAudioSource(AudioCaptureSource::System, true) == AudioCaptureSource::Both);
        EXPECT_TRUE(ui::toggleCaptionAudioSource(AudioCaptureSource::Both, false) == AudioCaptureSource::Microphone);
        EXPECT_TRUE(ui::toggleCaptionAudioSource(AudioCaptureSource::Microphone, true) == AudioCaptureSource::System);
        EXPECT_TRUE(ui::toggleCaptionAudioSource(AudioCaptureSource::System, false) == AudioCaptureSource::Microphone);
        EXPECT_TRUE(ui::hitTestCaptionControls(cLocked,
                                               cLocked.unlockPillDip.left + 6.0f,
                                               cLocked.unlockPillDip.top + 6.0f,
                                               true, false) == ui::CaptionControlHit::LockToggle);

        // UTF-16 word span & CJK compound extraction
        const std::string sentEn = "We don't waste real-time tokens.";
        std::vector<size_t> mapEn;
        std::u16string u16En = ui::utf8ToUtf16WithOffsets(sentEn, &mapEn);
        auto wDont = ui::extractCaptionWordAtUtf16(sentEn, u16En.data(), u16En.size(), mapEn, 5); // 'n' in don't
        EXPECT_TRUE(wDont.found && wDont.word == "don't");
        auto wRt = ui::extractCaptionWordAtUtf16(sentEn, u16En.data(), u16En.size(), mapEn, 18); // 'l' in real-time
        EXPECT_TRUE(wRt.found && wRt.word == "real-time");

        // CJK dictionary longest-compound match ("人工智能" inside "现代人工智能技术")
        const std::string sentZh = "\xE7\x8E\xB0\xE4\xBB\xA3\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD\xE6\x8A\x80\xE6\x9C\xAF";
        std::unordered_set<std::string> knownWords{
            "\xE4\xBA\xBA\xE5\xB7\xA5",                         // 人工
            "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD"  // 人工智能
        };
        std::vector<size_t> mapZh;
        std::u16string u16Zh = ui::utf8ToUtf16WithOffsets(sentZh, &mapZh);
        auto wAi = ui::extractCaptionWordAtUtf16(
            sentZh, u16Zh.data(), u16Zh.size(), mapZh, 4, // index 4 = '智'
            [&](const std::string& w) { return knownWords.count(w) > 0; });
        EXPECT_TRUE(wAi.found && !wAi.isProvisionalCjkChar);
        EXPECT_EQ(wAi.word, std::string("\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD"));
        OcrHit direct = ui::buildCaptionDirectOcrHit(wAi, sentZh, { 200, 800, 272, 824 }, { 120, 800, 560, 824 });
        EXPECT_TRUE(direct.found && direct.hasSentenceContext && direct.sentence == sentZh);

        // HotkeyStateMachine: Ctrl+Shift+F7 fires CaptionToggle and swallows F7 cleanly!
        struct HkHarness {
            uint64_t tick = 100;
            std::vector<HookEvent> events;
        } hkHarness;
        HotkeyOps ops{};
        ops.ctx = &hkHarness;
        ops.nowTickMs = [](void* c) { return static_cast<HkHarness*>(c)->tick; };
        ops.isVkPhysicallyDown = [](void*, int) { return true; };
        ops.getCursorPos = [](void*) { return PointI{ 300, 300 }; };
        ops.postEvent = [](void* c, const HookEvent& ev) { static_cast<HkHarness*>(c)->events.push_back(ev); };
        ops.setHoldTimer = [](void*, uint32_t) {};
        ops.killHoldTimer = [](void*) {};
        ops.readPopupSnapshot = [](void*, PopupSnapshot& out) { out = PopupSnapshot{}; return false; };
        ops.getDpiAtPoint = [](void*, PointI) -> uint32_t { return 96u; };

        AppConfig hkAppCfg;
        hkAppCfg.enabled = true;
        hkAppCfg.shortcutVks = { KeyCode::Control, KeyCode::Shift, KeyCode::Alt };
        hkAppCfg.captionShortcutVks = { KeyCode::Control, KeyCode::Shift, KeyCode::F7 };
        HotkeyStateMachine sm;
        sm.reset(HotkeyStateMachine::buildHookConfig(hkAppCfg), true);
        EXPECT_TRUE(!sm.handleKey(KeyEvent{ KeyCode::LControl, true }, ops));
        hkHarness.tick = 120;
        EXPECT_TRUE(!sm.handleKey(KeyEvent{ KeyCode::LShift, true }, ops));
        hkHarness.tick = 140;
        EXPECT_TRUE(sm.handleKey(KeyEvent{ KeyCode::F7, true }, ops));
        bool sawCaptionToggle = false;
        for (const auto& ev : hkHarness.events) {
            if (ev.kind == HookEventKind::CaptionToggle) sawCaptionToggle = true;
        }
        EXPECT_TRUE(sawCaptionToggle);

        // Transparent subtitle style preset resolver (pure white default, zero gray, user font/bg options)
        const auto stDef = ui::resolveCaptionTransStyle("white", "outline");
        EXPECT_TRUE(stDef.textColor.r == 1.0f && stDef.textColor.g == 1.0f && stDef.textColor.b == 1.0f);
        EXPECT_TRUE(stDef.drawOutline && stDef.drawShadow && stDef.lineStripAlpha == 0.0f);
        const auto stPill = ui::resolveCaptionTransStyle("yellow", "pill");
        EXPECT_TRUE(stPill.textColor.r == 1.0f && stPill.textColor.g > 0.85f && stPill.textColor.b < 0.5f);
        EXPECT_TRUE(!stPill.drawOutline && stPill.drawShadow && stPill.lineStripAlpha > 0.5f);
        const auto stSh = ui::resolveCaptionTransStyle("cyan", "shadow");
        EXPECT_TRUE(!stSh.drawOutline && stSh.drawShadow && stSh.lineStripAlpha == 0.0f);

        // Config JSON round-trip for all Live Caption fields
        std::wstring cfgPath = tempTestDirW() + L"hoverdict_caption_cfg_test.json";
        AppConfig c1;
        EXPECT_EQ(formatShortcut(c1.captionShortcutVks), std::string("Ctrl+Shift+F7"));
        c1.captionShortcutVks = { KeyCode::Control, KeyCode::Shift, KeyCode::F9 };
        c1.captionSource = "both";
        c1.captionDisplayMode = "orig";
        c1.captionFontSize = 22;
        c1.captionPosX = 410;
        c1.captionPosY = 760;
        c1.captionWidth = 820;
        c1.captionHeight = 180;
        c1.captionTransparent = true;
        c1.captionTransFontColor = "yellow";
        c1.captionTransBgStyle = "pill";
        c1.ai.activeSpeechModelId = "qwen3-asr-1.7b-q8_0";
        EXPECT_TRUE(saveConfig(cfgPath, c1));

        AppConfig c2;
        EXPECT_TRUE(loadConfig(cfgPath, c2));
        EXPECT_EQ(formatShortcut(c2.captionShortcutVks), std::string("Ctrl+Shift+F9"));
        EXPECT_EQ(c2.captionSource, std::string("both"));
        EXPECT_EQ(c2.captionDisplayMode, std::string("orig"));
        EXPECT_EQ(c2.captionFontSize, 22);
        EXPECT_EQ(c2.captionPosX, 410);
        EXPECT_EQ(c2.captionPosY, 760);
        EXPECT_EQ(c2.captionWidth, 820);
        EXPECT_EQ(c2.captionHeight, 180);
        EXPECT_EQ(c2.captionTransparent, true);
        EXPECT_EQ(c2.captionTransFontColor, std::string("yellow"));
        EXPECT_EQ(c2.captionTransBgStyle, std::string("pill"));
        EXPECT_EQ(c2.ai.activeSpeechModelId, std::string("qwen3-asr-1.7b-q8_0"));
        EXPECT_TRUE(c1 == c2);
        removeFileIfExistsW(cfgPath);
    }
}
