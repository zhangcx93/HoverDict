#include "test_harness.h"

#include "ai/ai_internal.h"
#include "ai/model_manager.h"
#include "app/app_services.h"
#include "audio/audio_capture.h"
#include "audio/audio_codec.h"
#include "caption/caption_client.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_orchestrator.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_types.h"
#include "caption/local_speech_stream.h"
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
        EXPECT_EQ(asrJson.get("temperature").asDouble(-1.0), 0.0);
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
        EXPECT_EQ(sanitizeCaptionTranscript("<think> analyzing audio </think>\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD"),
                  std::string("\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD"));
        EXPECT_TRUE(sanitizeCaptionTranscript("[Music]").empty());
        EXPECT_TRUE(sanitizeCaptionTranscript("[silence]").empty());
        EXPECT_TRUE(sanitizeCaptionTranscript("(applause)").empty());
        // Genuine human speech MUST NOT be censored by phrase blacklists or ASR wire prefixes!
        EXPECT_EQ(sanitizeCaptionTranscript("Thank you for watching!"), std::string("Thank you for watching!"));
        EXPECT_EQ(sanitizeCaptionTranscript("None"), std::string("None"));
        EXPECT_EQ(sanitizeCaptionTranscript("Language Python is super fast."),
                  std::string("Language Python is super fast."));

        auto p1 = parseCaptionProtocolText("O: We need to optimize the latency.\nT: \xE6\x88\x91\xE4\xBB\xAC\xE9\x9C\x80\xE8\xA6\x81\xE4\xBC\x98\xE5\x8C\x96\xE5\xBB\xB6\xE8\xBF\x9F\xE3\x80\x82",
                                           CaptionDisplayMode::Bilingual);
        EXPECT_TRUE(p1.sawStructuredTag && !p1.explicitlyEmpty);
        EXPECT_EQ(p1.original, std::string("We need to optimize the latency."));
        EXPECT_EQ(p1.translation, std::string("\xE6\x88\x91\xE4\xBB\xAC\xE9\x9C\x80\xE8\xA6\x81\xE4\xBC\x98\xE5\x8C\x96\xE5\xBB\xB6\xE8\xBF\x9F\xE3\x80\x82"));

        auto pEmpty = parseCaptionProtocolText("O:\nT:", CaptionDisplayMode::Bilingual);
        EXPECT_TRUE(pEmpty.explicitlyEmpty);

        CaptionReconciler rec;
        uint64_t s1 = rec.beginSegment(false, 1000);
        rec.finalizeSegment(s1, parseCaptionProtocolText("O: Let's deploy to the neural network.\nT: \xE9\x83\xA8\xE7\xBD\xB2\xE5\x88\xB0\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE3\x80\x82", CaptionDisplayMode::Bilingual), 1200);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(1));

        uint64_t s2 = rec.beginSegment(true, 2000);
        auto p2 = parseCaptionProtocolText(
            "O: And measure real-time throughput.\n"
            "T: \xE5\xB9\xB6\xE6\xB5\x8B\xE9\x87\x8F\xE5\xAE\x9E\xE6\x97\xB6\xE5\x90\x9E\xE5\x90\x90\xE9\x87\x8F\xE3\x80\x82",
            CaptionDisplayMode::Bilingual);
        rec.updateStreamingSegment(s2, p2, 2100);
        rec.finalizeSegment(s2, p2, 2200);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(rec.segments()[0].original, std::string("Let's deploy to the neural network."));
        EXPECT_EQ(rec.segments()[1].original, std::string("And measure real-time throughput."));
        EXPECT_TRUE(rec.buildRollingContextBlock().find("neural network") != std::string::npos);

        // Monotonic ID across clear(): IDs never reset to 1 so stale callbacks cannot overwrite new rows!
        {
            CaptionReconciler monoIdRec;
            const uint64_t beforeId = monoIdRec.beginSegment(false, 1000);
            monoIdRec.clear();
            const uint64_t afterId = monoIdRec.beginSegment(false, 2000);
            EXPECT_TRUE(afterId > beforeId);
        }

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
        ParsedCaptionTurn earlyPrefix{ "In modern", "", true, false };
        auto held = reconcileExtendedSentenceTurn("In modern cloud comp", "\xE5\x9C\xA8\xE7\x8E\xB0\xE4\xBB\xA3\xE4\xBA\x91", earlyPrefix, false);
        EXPECT_EQ(held.original, std::string("In modern cloud comp")); // Holds steady during prefix traversal!
        ParsedCaptionTurn correctedExt{ "In modern cloud computing, high-speed fiber networks.",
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

        // Speech-rate plausibility guard uses codepoints (not UTF-8 bytes), preserving normal
        // Cyrillic/Arabic/Thai speech while rejecting 25-word hallucinations on a 0.9s clip!
        EXPECT_TRUE(isPlausibleSpeechForAudioDuration("Hello everyone, welcome back.", "", 1.6));
        EXPECT_TRUE(isPlausibleSpeechForAudioDuration(
            "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 \xD0\xB2\xD1\x81\xD0\xB5\xD0\xBC, \xD1\x81\xD0\xB5\xD0\xB3\xD0\xBE\xD0\xB4\xD0\xBD\xD1\x8F \xD0\xBE\xD1\x82\xD0\xBB\xD0\xB8\xD1\x87\xD0\xBD\xD1\x8B\xD0\xB9 \xD0\xB4\xD0\xB5\xD0\xBD\xD1\x8C!",
            "", 1.0));
        EXPECT_TRUE(!isPlausibleSpeechForAudioDuration(
            "This is a massive twenty five word hallucinated paragraph generated from less than one second of quiet background audio noise.",
            "", 0.90));

        // Pure model-driven line breaks: explicit `\n` splits paired O:/T: lines cleanly;
        // long single-line clauses are NEVER chopped heuristically on commas or character counts!
        CaptionSegment runOn;
        runOn.id = 99;
        runOn.original = "When official subtitles are completely missing on a fast live stream or technical keynote, "
                         "real-time captions stay whole without midpoint comma chopping.";
        runOn.translation = "\xE5\xBD\x93\xE7\x9B\xB4\xE6\x92\xAD\xE6\x88\x96\xE6\x8A\x80\xE6\x9C\xAF\xE6\xBC\x94\xE8\xAE\xB2\xE5\xAE\x8C\xE5\x85\xA8\xE7\xBC\xBA\xE5\xB0\x91\xE5\xAE\x98\xE6\x96\xB9\xE5\xAD\x97\xE5\xB9\x95\xE6\x97\xB6\xEF\xBC\x8C"
                            "\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xE4\xBF\x9D\xE6\x8C\x81\xE5\xAE\x8C\xE6\x95\xB4\xE4\xB8\x8D\xE4\xBC\x9A\xE5\x9C\xA8\xE9\x80\x97\xE5\x8F\xB7\xE5\xA4\x84\xE8\xA2\xAB\xE5\xBC\xBA\xE5\x88\xB6\xE5\x88\x87\xE6\x96\xAD\xE3\x80\x82";
        auto wholeParts = splitModelNewlineSegments(runOn);
        EXPECT_EQ(wholeParts.size(), static_cast<size_t>(1));

        auto pMulti = parseCaptionProtocolText(
            "O: First subtitle line from Omni\nSecond subtitle line from Omni\n"
            "T: \xE7\xAC\xAC\xE4\xB8\x80\xE8\xA1\x8C\xE5\xAD\x97\xE5\xB9\x95\n\xE7\xAC\xAC\xE4\xBA\x8C\xE8\xA1\x8C\xE5\xAD\x97\xE5\xB9\x95",
            CaptionDisplayMode::Bilingual);
        CaptionReconciler multiRec;
        uint64_t msId = multiRec.beginSegment(false, 5000);
        multiRec.finalizeSegment(msId, pMulti, 5100, false, /*allowPostHocSplit=*/true);
        EXPECT_EQ(multiRec.segments().size(), static_cast<size_t>(2));
        if (multiRec.segments().size() == 2) {
            EXPECT_EQ(multiRec.segments()[0].original, std::string("First subtitle line from Omni"));
            EXPECT_EQ(multiRec.segments()[0].translation, std::string("\xE7\xAC\xAC\xE4\xB8\x80\xE8\xA1\x8C\xE5\xAD\x97\xE5\xB9\x95"));
            EXPECT_EQ(multiRec.segments()[1].original, std::string("Second subtitle line from Omni"));
            EXPECT_EQ(multiRec.segments()[1].translation, std::string("\xE7\xAC\xAC\xE4\xBA\x8C\xE8\xA1\x8C\xE5\xAD\x97\xE5\xB9\x95"));
        }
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

        // Route A: Gemini Cloud API -> RealtimeGeminiLive (WebSocket gemini-transcribe-live-1 + unified Flash SSE translate)
        AppConfig geminiCfg;
        geminiCfg.ai.enabled = true;
        geminiCfg.ai.provider = "cloud_api";
        geminiCfg.ai.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta/models";
        geminiCfg.ai.cloudModel = "gemini-3.6-flash";
        geminiCfg.ai.cloudApiKey = "test-key";
        auto rGemini = resolveCaptionRoute(geminiCfg, mmReload);
        EXPECT_TRUE(rGemini.kind == CaptionRouteKind::RealtimeGeminiLive);
        EXPECT_EQ(rGemini.translateModel, std::string("gemini-3.6-flash"));
        EXPECT_EQ(rGemini.translateFallbackModel, std::string("gemini-3.5-flash-lite"));

        // Slow Pro reasoning model still auto-routes live captions to gemini-3.5-flash-lite for snappy latency
        AppConfig geminiProCfg = geminiCfg;
        geminiProCfg.ai.cloudModel = "gemini-4-pro";
        auto rGeminiPro = resolveCaptionRoute(geminiProCfg, mmReload);
        EXPECT_EQ(rGeminiPro.translateModel, std::string("gemini-3.5-flash-lite"));
        EXPECT_EQ(rGeminiPro.translateFallbackModel, std::string("gemini-4-pro"));

        // Explicit user override for cloudTranslateModel is respected with fallback to primary model
        geminiCfg.ai.cloudTranslateModel = "gemini-3.5-flash-lite";
        auto rGeminiCustom = resolveCaptionRoute(geminiCfg, mmReload);
        EXPECT_EQ(rGeminiCustom.translateModel, std::string("gemini-3.5-flash-lite"));
        EXPECT_EQ(rGeminiCustom.translateFallbackModel, std::string("gemini-3.6-flash"));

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
        auto cUnlocked      = ui::computeCaptionChromeLayout(680.0f, 136.0f, 17, false, false, meas, false, false, false, false);
        auto cTransUnlocked = ui::computeCaptionChromeLayout(680.0f, 136.0f, 17, false, false, meas, false, false, false, true);
        auto cLocked        = ui::computeCaptionChromeLayout(680.0f, 136.0f, 17, true, false, meas, false, false, false, true);
        // Zero vertical glyph jump invariant across locked/hovered/transparent states
        EXPECT_EQ(cUnlocked.bodyViewportDip.top, cLocked.bodyViewportDip.top);
        EXPECT_EQ(cUnlocked.bodyViewportDip.left, cLocked.bodyViewportDip.left);
        EXPECT_EQ(cUnlocked.bodyViewportDip.top, cTransUnlocked.bodyViewportDip.top);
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
        // Normal mode left cluster: [Pin (Always on Top)] [Transparent] [Pause] [Meter] (no click-through Lock)
        EXPECT_TRUE(!cUnlocked.alwaysOnTopBtnDip.empty() && cUnlocked.lockBtnDip.empty());
        EXPECT_TRUE(ui::hitTestCaptionControls(cUnlocked,
                                               cUnlocked.alwaysOnTopBtnDip.left + 6.0f,
                                               cUnlocked.alwaysOnTopBtnDip.top + 6.0f,
                                               false, true) == ui::CaptionControlHit::AlwaysOnTopToggle);
        EXPECT_TRUE(cUnlocked.alwaysOnTopBtnDip.right < cUnlocked.transparentBtnDip.left);
        EXPECT_TRUE(cUnlocked.transparentBtnDip.right < cUnlocked.pauseBtnDip.left);
        EXPECT_TRUE(cUnlocked.pauseBtnDip.right < cUnlocked.meterSlotDip.left);
        EXPECT_TRUE(cUnlocked.meterSlotDip.right < cUnlocked.sourceSystemDip.left);
        EXPECT_TRUE(cUnlocked.sourceSystemDip.right < cUnlocked.sourceMicDip.left);
        EXPECT_TRUE(cUnlocked.sourceMicDip.right < cUnlocked.modeTrackDip.left);
        EXPECT_TRUE(cUnlocked.modeTrackDip.right < cUnlocked.closeBtnDip.left);
        // Transparent mode left cluster: [Lock (Click-Through)] [Transparent] (always on top by default, no Pin)
        EXPECT_TRUE(!cTransUnlocked.lockBtnDip.empty() && cTransUnlocked.alwaysOnTopBtnDip.empty());
        EXPECT_TRUE(ui::hitTestCaptionControls(cTransUnlocked,
                                               cTransUnlocked.lockBtnDip.left + 6.0f,
                                               cTransUnlocked.lockBtnDip.top + 6.0f,
                                               false, true) == ui::CaptionControlHit::LockToggle);
        EXPECT_TRUE(cTransUnlocked.lockBtnDip.right < cTransUnlocked.transparentBtnDip.left);
        // Locked Unlock pill anchors directly at top-left right where Lock sits above the text start
        EXPECT_EQ(cLocked.unlockPillDip.left, cTransUnlocked.lockBtnDip.left);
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
        c1.captionAlwaysOnTop = true;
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
        EXPECT_EQ(c2.captionAlwaysOnTop, true);
        EXPECT_EQ(c2.captionTransFontColor, std::string("yellow"));
        EXPECT_EQ(c2.captionTransBgStyle, std::string("pill"));
        EXPECT_EQ(c2.ai.activeSpeechModelId, std::string("qwen3-asr-1.7b-q8_0"));
        EXPECT_TRUE(c1 == c2);
        removeFileIfExistsW(cfgPath);
    }

    // 6) Stream Alignment, Multilingual Case-Folding, Smart Quotes & In-Place Rewrite Safety
    {
        // A) Accented Latin / Cyrillic / Greek case-folding
        EXPECT_EQ(normalizeCaptionCompareKey("\xC3\x8D""bamos \xC3\x89""tait \xC3\x9C""ber \xD0\xAD\xD1\x82\xD0\xBE"),
                  normalizeCaptionCompareKey("\xC3\xAD""bamos \xC3\xA9""tait \xC3\xBC""ber \xD1\x8D\xD1\x82\xD0\xBE"));

        // B) Smart closing quotes, decimals (3.14), ellipses (...), and universal terminal punctuation
        auto smartSents = splitCaptionSentences(
            "He said, \xE2\x80\x9CHello world.\xE2\x80\x9D Pi is 3.14 today! "
            "\xE3\x80\x8C\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82\xE3\x80\x8F\xE7\xBB\xA7\xE7\xBB\xAD\xE6\xB5\x8B\xE8\xAF\x95");
        EXPECT_EQ(smartSents.size(), static_cast<size_t>(4));
        if (smartSents.size() == 4) {
            EXPECT_EQ(smartSents[0], std::string("He said, \xE2\x80\x9CHello world.\xE2\x80\x9D"));
            EXPECT_EQ(smartSents[1], std::string("Pi is 3.14 today!"));
            EXPECT_EQ(smartSents[2], std::string("\xE3\x80\x8C\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82\xE3\x80\x8F"));
            EXPECT_EQ(smartSents[3], std::string("\xE7\xBB\xA7\xE7\xBB\xAD\xE6\xB5\x8B\xE8\xAF\x95"));
        }

        // C) Heavy ASR rewrite of an open-turn sentence reconciles 1-to-1 in-place with ZERO duplicate rows
        CaptionReconciler rewriteRec;
        std::vector<RealtimeSegmentAction> rwActs;
        EXPECT_TRUE(rewriteRec.applyRealtimeInterim(
            "The architecture handles ten thousand requests per second. "
            "And we built it for the team. Now latency", 1000, true, rwActs));
        EXPECT_EQ(rewriteRec.segments().size(), static_cast<size_t>(3));
        const uint64_t rId0 = rewriteRec.segments()[0].id;
        const uint64_t rId1 = rewriteRec.segments()[1].id;
        const uint64_t rId2 = rewriteRec.segments()[2].id;
        rewriteRec.updateSegmentTranslation(rId0, "ZH_S1", false, 1180, true);
        rewriteRec.updateSegmentTranslation(rId1, "ZH_S2", false, 1190, true);

        // Sentence 2 is heavily rewritten (>60% words changed) while Sentence 3 extends:
        // 0 duplicate rows, S1 untouched (0 actions), S2 mutates in-place & drops stale disjoint translation!
        EXPECT_TRUE(rewriteRec.applyRealtimeInterim(
            "The architecture handles ten thousand requests per second. "
            "But they designed those modules around users. Now latency stays ultra low", 1300, true, rwActs));
        EXPECT_EQ(rewriteRec.segments().size(), static_cast<size_t>(3));
        EXPECT_EQ(rewriteRec.segments()[0].id, rId0);
        EXPECT_EQ(rewriteRec.segments()[1].id, rId1);
        EXPECT_EQ(rewriteRec.segments()[2].id, rId2);
        EXPECT_EQ(rewriteRec.segments()[0].translation, std::string("ZH_S1"));
        EXPECT_EQ(rewriteRec.segments()[1].original, std::string("But they designed those modules around users."));
        // Translation stays steady in-place (zero heuristic blanking; model decides append/replace on next call)
        EXPECT_EQ(rewriteRec.segments()[1].translation, std::string("ZH_S2"));
        EXPECT_EQ(rewriteRec.segments()[2].original, std::string("Now latency stays ultra low"));
        bool touchedS1 = false;
        for (const auto& a : rwActs) {
            if (a.segId == rId0) touchedS1 = true;
        }
        EXPECT_TRUE(!touchedS1);

        // Expanding to a 4th sentence appends cleanly with zero duplication
        EXPECT_TRUE(rewriteRec.applyRealtimeInterim(
            "The architecture handles ten thousand requests per second. "
            "Completely rewritten middle clause words here. Now latency stays ultra low. Fourth begins",
            1600, true, rwActs));
        EXPECT_EQ(rewriteRec.segments().size(), static_cast<size_t>(4));
        EXPECT_EQ(rewriteRec.segments()[0].id, rId0);
        EXPECT_EQ(rewriteRec.segments()[2].id, rId2);
        EXPECT_EQ(rewriteRec.segments()[2].original, std::string("Now latency stays ultra low."));
        EXPECT_EQ(rewriteRec.segments()[3].original, std::string("Fourth begins"));

        // D) splitCaptionSentences splits strictly on explicit model `\n` line breaks & terminal punctuation
        //    (never chops unpunctuated run-on sentences mid-clause on commas or word counts!)
        {
            auto nlSents = splitCaptionSentences("First line without period\nSecond line without period\nThird.");
            EXPECT_EQ(nlSents.size(), static_cast<size_t>(3));
            if (nlSents.size() == 3) {
                EXPECT_EQ(nlSents[0], std::string("First line without period"));
                EXPECT_EQ(nlSents[1], std::string("Second line without period"));
                EXPECT_EQ(nlSents[2], std::string("Third."));
            }

            const std::string longCommaClause =
                "When a fast speaker explains complex distributed systems across multiple data centers "
                "without pausing for a single terminal period, the subtitle overlay wraps naturally "
                "instead of heuristically chopping mid-sentence at commas";
            auto keptWhole = splitCaptionSentences(longCommaClause);
            EXPECT_EQ(keptWhole.size(), static_cast<size_t>(1));
            if (keptWhole.size() == 1) EXPECT_EQ(keptWhole[0], longCommaClause);
        }

        // E) Turn updates honor model-emitted `\n` line breaks directly while keeping single-sentence turns whole
        CaptionReconciler nlTurnRec;
        std::vector<RealtimeSegmentAction> nlActs;
        nlTurnRec.applyTurnUpdate(CaptionTurnUpdate{ 1, "", "Clause one\nClause two", true }, 2000, true, nlActs);
        EXPECT_EQ(nlTurnRec.segments().size(), static_cast<size_t>(2));
        if (nlTurnRec.segments().size() == 2) {
            EXPECT_EQ(nlTurnRec.segments()[0].original, std::string("Clause one"));
            EXPECT_EQ(nlTurnRec.segments()[1].original, std::string("Clause two"));
        }

        // F) Session stop sealing prevents next session from matching old anchors or overwriting last row,
        //    and collectUntranslatedRecent skips confirmed sameLanguage rows
        CaptionReconciler stopRec;
        stopRec.applyRealtimeInterim("Unfinished sentence before closing overlay", 1000, true, rwActs);
        EXPECT_EQ(stopRec.segments().size(), static_cast<size_t>(1));
        EXPECT_TRUE(stopRec.segments()[0].streaming);
        stopRec.sealSessionForStop(1200);
        EXPECT_TRUE(!stopRec.segments()[0].streaming);
        // Pure target-language row marked sameLanguage does not consume backfill slot
        stopRec.applyRealtimeInterim("\xE4\xBA\xAF\xE4\xB8\xAD\xE6\x96\x87\xE8\xA1\x8C", 1500, true, rwActs);
        const uint64_t zhId = stopRec.segments().back().id;
        stopRec.sealSessionForStop(1600);
        stopRec.clearSegmentTranslationAndFinish(zhId);
        EXPECT_EQ(stopRec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(stopRec.segments()[0].original, std::string("Unfinished sentence before closing overlay"));
        auto backfill = stopRec.collectUntranslatedRecent(1);
        EXPECT_EQ(backfill.size(), static_cast<size_t>(1));
        if (!backfill.empty()) {
            EXPECT_EQ(backfill[0].segId, stopRec.segments()[0].id);
        }
    }

    // 7) Safe Inline Markdown Stripper (preserves currency, pointers, snake_case) & CJK Stutter Guard
    {
        EXPECT_EQ(normalizeCaptionRichText("Tickets are $5-$10 or $10/$20 today."),
                  std::string("Tickets are $5-$10 or $10/$20 today."));
        EXPECT_EQ(normalizeCaptionRichText("Compute *ptr1 + deref*ptr2 and foo__bar"),
                  std::string("Compute *ptr1 + deref*ptr2 and foo__bar"));
        EXPECT_EQ(normalizeCaptionRichText("**Bold**, `code`, ~~old~~, [docs](https://example.com)"),
                  std::string("Bold, code, old, docs"));

        // Streaming protocol parser strips incomplete bold markers while preserving parenthesized translations
        auto partPt = parseCaptionProtocolText("O: Area value\nT: (optional) **bol",
                                               CaptionDisplayMode::Bilingual,
                                               /*streamingPartial=*/true);
        EXPECT_EQ(partPt.original, std::string("Area value"));
        EXPECT_EQ(partPt.translation, std::string("(optional) bol"));

        auto parenDone = parseCaptionProtocolText("O: Optional parameter.\nT: (optional)",
                                                  CaptionDisplayMode::Bilingual,
                                                  /*streamingPartial=*/false);
        EXPECT_EQ(parenDone.translation, std::string("(optional)"));

        // Unspaced CJK single-char & 2-char repetition hallucinations rejected
        EXPECT_TRUE(!isPlausibleSpeechForAudioDuration(
            "\xE5\x95\x8A\xE5\x95\x8A\xE5\x95\x8A\xE5\x95\x8A\xE5\x95\x8A\xE5\x95\x8A\xE5\x95\x8A\xE5\x95\x8A\xE5\x95\x8A\xE5\x95\x8A",
            "", 2.0));
        EXPECT_TRUE(!isPlausibleSpeechForAudioDuration(
            "\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xB0\xA2",
            "", 2.0));
        EXPECT_TRUE(isPlausibleSpeechForAudioDuration(
            "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE4\xB8\x80\xE8\xB5\xB7\xE6\xB5\x8B\xE8\xAF\x95\xE5\xAD\x97\xE5\xB9\x95",
            "", 2.0));
    }

    // 8) VAD Exact Overlap Tracking, Coalescing, Out-of-Order Ascending segId & Orchestrator Config Sync
    {
        // A) Breath-pause continuation carries 0 leadingOverlapSamples; mid-speech valley cut carries exact overlap
        VadClauseChunker vad;
        std::vector<SpeechAudioChunk> chunks;
        auto sink = [&](SpeechAudioChunk&& c) { chunks.push_back(std::move(c)); };

        auto leadSpeech = makeSineSpeechPcm16(820, 0.28f);
        std::vector<int16_t> microPause((kCaptionSampleRate * 200) / 1000, 0);
        auto contSpeech = makeSineSpeechPcm16(400, 0.28f);
        std::vector<int16_t> fullStop((kCaptionSampleRate * 520) / 1000, 0);
        vad.feedPcm16(leadSpeech.data(), leadSpeech.size(), sink);
        vad.feedPcm16(microPause.data(), microPause.size(), sink);
        vad.feedPcm16(contSpeech.data(), contSpeech.size(), sink);
        vad.feedPcm16(fullStop.data(), fullStop.size(), sink);
        EXPECT_EQ(chunks.size(), static_cast<size_t>(2));
        if (chunks.size() == 2) {
            EXPECT_EQ(chunks[0].leadingOverlapSamples, static_cast<size_t>(0));
            EXPECT_TRUE(chunks[1].isContinuation);
            EXPECT_EQ(chunks[1].leadingOverlapSamples, static_cast<size_t>(0));
            EXPECT_TRUE(chunks[1].endedWithFullPause);

            // Coalescing a pause-continuation chunk strips 0 onset samples and propagates endedWithFullPause!
            const size_t expectedTotal = chunks[0].pcm16Mono.size() + chunks[1].pcm16Mono.size();
            SpeechAudioChunk merged = chunks[0];
            merged.endedWithFullPause = false;
            EXPECT_TRUE(CaptionFallbackPipeline::coalesceQueuedAudioChunk(
                merged, SpeechAudioChunk(chunks[1]), expectedTotal + 64));
            EXPECT_EQ(merged.pcm16Mono.size(), expectedTotal);
            EXPECT_TRUE(merged.endedWithFullPause);
        }

        // Mid-speech hardMax valley cut populates exact leadingOverlapSamples and strips it cleanly on coalesce
        chunks.clear();
        vad.reset();
        auto nonStopSpeech = makeSineSpeechPcm16(2300, 0.30f);
        vad.feedPcm16(nonStopSpeech.data(), nonStopSpeech.size(), sink);
        vad.flush(sink);
        EXPECT_EQ(chunks.size(), static_cast<size_t>(2));
        if (chunks.size() == 2) {
            EXPECT_TRUE(chunks[1].isContinuation && chunks[1].leadingOverlapSamples > 0);
            const size_t expectedDeduped =
                chunks[0].pcm16Mono.size() + chunks[1].pcm16Mono.size() - chunks[1].leadingOverlapSamples;
            SpeechAudioChunk merged = chunks[0];
            EXPECT_TRUE(CaptionFallbackPipeline::coalesceQueuedAudioChunk(
                merged, SpeechAudioChunk(chunks[1]), expectedDeduped + 64));
            EXPECT_EQ(merged.pcm16Mono.size(), expectedDeduped);
        }

        // Small custom VadChunkConfig never underflows unsigned search indices
        VadChunkConfig tinyCfg;
        tinyCfg.onsetSpeechFrames = 2;
        tinyCfg.minActiveVoiceFrames = 3;
        tinyCfg.softMaxFrames = 5;
        tinyCfg.hardMaxFrames = 7;
        tinyCfg.overlapFrames = 2;
        VadClauseChunker tinyVad(tinyCfg);
        chunks.clear();
        auto shortBurst = makeSineSpeechPcm16(300, 0.30f);
        tinyVad.feedPcm16(shortBurst.data(), shortBurst.size(), sink);
        EXPECT_TRUE(!chunks.empty());

        // B) Out-of-order concurrent cloud REST chunks maintain ascending chronological segId order
        CaptionReconciler oooRec;
        auto turnA = oooRec.prepareTurnContext(false, 1000, /*allowExtendTail=*/true);
        auto turnB = oooRec.prepareTurnContext(true, 1500, /*allowExtendTail=*/true);
        EXPECT_TRUE(!turnB.extendingExistingSegment && turnB.targetSegmentId > turnA.targetSegmentId);
        // Chunk B arrives from HTTP first, then Chunk A arrives second -> A is inserted ABOVE B!
        EXPECT_TRUE(oooRec.upsertSegmentOriginalDraft(turnB.targetSegmentId, true, "Second clause arrived early.", true, 1700));
        EXPECT_TRUE(oooRec.upsertSegmentOriginalDraft(turnA.targetSegmentId, false, "First clause arrived later.", false, 1800));
        EXPECT_EQ(oooRec.segments().size(), static_cast<size_t>(2));
        if (oooRec.segments().size() == 2) {
            EXPECT_EQ(oooRec.segments()[0].id, turnA.targetSegmentId);
            EXPECT_EQ(oooRec.segments()[1].id, turnB.targetSegmentId);
        }

        // C) Pure wall-clock CaptionSpeculativeGate (200ms cloud first delay) & CaptionOrchestrator config sync
        CaptionSpeculativeGate gate;
        // First appearance starts the 200ms cloud warm window (does not fire on 1-word frame 0)
        EXPECT_TRUE(!gate.shouldSubmit(1, "But I", CaptionDisplayMode::Bilingual, 1000));
        EXPECT_TRUE(!gate.shouldSubmit(1, "But I still", CaptionDisplayMode::Bilingual, 1150));
        // At +250ms, Bilingual mode DOES translate live while the speaker is still talking!
        EXPECT_TRUE(gate.shouldSubmit(1, "But I still wanted to start off", CaptionDisplayMode::Bilingual, 1250));
        // Within 1050ms cadence -> holds calm; after 1050ms -> dispatches next live append!
        EXPECT_TRUE(!gate.shouldSubmit(1, "But I still wanted to start off in the", CaptionDisplayMode::Bilingual, 2100));
        EXPECT_TRUE(gate.shouldSubmit(1, "But I still wanted to start off in the 30th edition", CaptionDisplayMode::Bilingual, 2350));
        // Model-closed sentence peel (`forceImmediate`) submits immediately even on a brand-new segId!
        EXPECT_TRUE(gate.shouldSubmit(2, "First completed sentence.", CaptionDisplayMode::Bilingual, 3250, false, true));
        EXPECT_TRUE(!gate.shouldSubmit(2, "First completed sentence.", CaptionDisplayMode::Bilingual, 3350, false, true));

        CaptionOrchestrator orch;
        AppConfig oCfg;
        oCfg.captionSource = "mic";
        oCfg.captionDisplayMode = "trans";
        orch.updateConfig(oCfg);
        auto snap = orch.snapshot();
        EXPECT_TRUE(snap.source == AudioCaptureSource::Microphone);
        EXPECT_TRUE(snap.displayMode == CaptionDisplayMode::TranslationOnly);
        // Mode switch round-trip (OriginalOnly -> Bilingual) must stay responsive and clean
        orch.setDisplayMode(CaptionDisplayMode::OriginalOnly, oCfg);
        EXPECT_TRUE(orch.snapshot().displayMode == CaptionDisplayMode::OriginalOnly);
        orch.setDisplayMode(CaptionDisplayMode::Bilingual, oCfg);
        EXPECT_TRUE(orch.snapshot().displayMode == CaptionDisplayMode::Bilingual);
        orch.shutdownBlocking();

        // D) reconcileCompletedFallbackChunk: decoupled Stage-2 async translation handoff vs single-pass finalize
        CaptionReconciler fbRec;
        const uint64_t fbSeg = fbRec.allocatePendingSegmentId();
        ResolvedCaptionRoute twoStageRoute;
        twoStageRoute.kind = CaptionRouteKind::TwoStageLocalSpeech;
        twoStageRoute.translateEndpoint = "http://127.0.0.1:18080/v1/chat/completions";
        twoStageRoute.translateModel = "local-llm";
        CaptionTurnOutcome okOut;
        okOut.ok = true;
        okOut.finalTurn.original = "Fast local speech stage one.";
        okOut.finalTurn.sawStructuredTag = true;
        std::vector<RealtimeSegmentAction> fbTransActs;
        bool fbNotifyCtx = false;
        reconcileCompletedFallbackChunk(fbRec, fbSeg, false, false, CaptionDisplayMode::Bilingual,
                                        twoStageRoute, okOut, 2000, fbTransActs, fbNotifyCtx);
        EXPECT_EQ(fbTransActs.size(), static_cast<size_t>(1));
        EXPECT_TRUE(!fbNotifyCtx && fbRec.segments().size() == 1 && fbRec.segments()[0].streaming);

        // E) Extending a tail whose `streaming` is true only due to async Stage-2 translation (no forced line break!)
        auto extStreamPrep = fbRec.prepareTurnContext(/*chunkIsContinuation=*/true, 2600,
                                                      /*allowExtendTail=*/true,
                                                      /*allowExtendStreamingTail=*/true);
        EXPECT_TRUE(extStreamPrep.extendingExistingSegment && extStreamPrep.targetSegmentId == fbSeg);
        auto blockedStreamPrep = fbRec.prepareTurnContext(/*chunkIsContinuation=*/true, 2600,
                                                          /*allowExtendTail=*/true,
                                                          /*allowExtendStreamingTail=*/false);
        EXPECT_TRUE(!blockedStreamPrep.extendingExistingSegment);
    }

    // 9) Local growing-window ASR (LocalSpeechAudioWindow 20s/26s monologue window & valley cut),
    //    Qwen3-ASR native prefix-rollback & language-header parsing, glossary repairs, and cross-turn echo hygiene
    {
        // A) Local ASR system context builder + echo rejection
        const std::string sysCtx = buildLocalAsrSystemContext("HoverDict, Qwen3-ASR", "We are testing live captions.");
        EXPECT_TRUE(sysCtx.find("HoverDict, Qwen3-ASR") != std::string::npos);
        EXPECT_TRUE(sysCtx.find("We are testing live captions.") != std::string::npos);
        EXPECT_TRUE(isLocalAsrSystemPromptEcho(sysCtx, "HoverDict, Qwen3-ASR", sysCtx));
        EXPECT_TRUE(isLocalAsrSystemPromptEcho("HoverDict, Qwen3-ASR", "HoverDict, Qwen3-ASR", sysCtx));
        EXPECT_TRUE(!isLocalAsrSystemPromptEcho("HoverDict works great today.", "HoverDict, Qwen3-ASR", sysCtx));

        // B) Unspaced CJK vs spaced Korean Hangul join hygiene (Korean MUST keep inter-word space!)
        EXPECT_TRUE(isUnspacedCjkUtf8("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE5\xBE\x88\xE5\xA5\xBD"));
        EXPECT_TRUE(!isUnspacedCjkUtf8("\xEC\x98\xA4\xEB\x8A\x98 \xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80 \xEC\xA2\x8B\xEC\x95\x84\xEC\x9A\x94"));
        EXPECT_EQ(joinOverlapDedupedTranscript("\xEC\x98\xA4\xEB\x8A\x98", "\xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80 \xEC\xA2\x8B\xEC\x95\x84\xEC\x9A\x94"),
                  std::string("\xEC\x98\xA4\xEB\x8A\x98 \xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80 \xEC\xA2\x8B\xEC\x95\x84\xEC\x9A\x94"));

        // C) Mixed Latin punctuation before CJK/Hangul & premature mid-sentence period strip
        auto mixSents = splitCaptionSentences("OK!\xEB\x8B\xA4\xEC\x9D\x8C\xEC\x9C\xBC\xEB\xA1\x9C \xEA\xB0\x91\xEC\x8B\x9C\xEB\x8B\xA4.");
        EXPECT_EQ(mixSents.size(), static_cast<size_t>(2));
        EXPECT_EQ(joinOverlapDedupedTranscript("I think that.", "we should deploy now"),
                  std::string("I think that we should deploy now"));

        // D) computeQwenAsrStablePrefix & parseQwenAsrLanguageHeader:
        //    English 5-word rollback (<=6 words returns empty), CJK 8-char rollback without splitting
        //    embedded ASCII tokens like `GPT-4o`, and native language/silence/<asr_text> header parsing
        {
            // English: <= 6 words returns empty (no premature prefix lock)
            EXPECT_TRUE(computeQwenAsrStablePrefix("Hello world").empty());
            EXPECT_TRUE(computeQwenAsrStablePrefix("We have never stopped trying now").empty());
            // 7+ words rolls back trailing 5 words cleanly while keeping settled earlier punctuation intact
            EXPECT_EQ(computeQwenAsrStablePrefix("We have never stopped considering this right"),
                      std::string("We have"));
            EXPECT_EQ(computeQwenAsrStablePrefix("First sentence done. Now we are testing five trailing words"),
                      std::string("First sentence done. Now we"));

            // CJK: <= 10 non-space codepoints returns empty; 16 chars rolls back 8 trailing chars
            EXPECT_TRUE(computeQwenAsrStablePrefix(
                "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE6\xB5\x8B\xE8\xAF\x95\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95").empty());
            EXPECT_EQ(computeQwenAsrStablePrefix(
                          "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE4\xB8\x80\xE8\xB5\xB7\xE6\xB5\x8B\xE8\xAF\x95"
                          "\xE6\x9C\xAC\xE5\x9C\xB0\xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE5\xAD\x97\xE5\xB9\x95"),
                      std::string("\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE4\xB8\x80\xE8\xB5\xB7\xE6\xB5\x8B\xE8\xAF\x95"));
            // CJK rollback landing mid-token inside `GPT-4o` backs off cleanly before `GPT-4o` (never slices it!)
            EXPECT_EQ(computeQwenAsrStablePrefix(
                          "\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xB5\x8B\xE8\xAF\x95 GPT-4o "
                          "\xE5\x9C\xA8\xE6\x9C\xAC\xE5\x9C\xB0\xE8\xBF\x90\xE8\xA1\x8C"),
                      std::string("\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xB5\x8B\xE8\xAF\x95"));
            // Once `GPT-4o` is safely past the 8-char rollback margin, it stays intact inside the stable prefix
            EXPECT_EQ(computeQwenAsrStablePrefix(
                          "\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xB5\x8B\xE8\xAF\x95 GPT-4o "
                          "\xE5\x9C\xA8\xE6\x9C\xAC\xE5\x9C\xB0\xE8\xBF\x90\xE8\xA1\x8C\xE7\x9A\x84\xE6\x95\x88\xE6\x9E\x9C\xE9\x9D\x9E\xE5\xB8\xB8\xE5\x87\xBA\xE8\x89\xB2"),
                      std::string("\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xB5\x8B\xE8\xAF\x95 GPT-4o "
                                  "\xE5\x9C\xA8\xE6\x9C\xAC\xE5\x9C\xB0\xE8\xBF\x90"));

            // parseQwenAsrLanguageHeader: reasoning_content, `language None` silence, and raw `<asr_text>` fallback
            std::string langHdr;
            bool isSil = false;
            EXPECT_TRUE(parseQwenAsrLanguageHeader("language English", "Hello world.", langHdr, isSil));
            EXPECT_EQ(langHdr, std::string("language English"));
            EXPECT_TRUE(!isSil);

            EXPECT_TRUE(parseQwenAsrLanguageHeader("language Chinese\n", "\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD", langHdr, isSil));
            EXPECT_EQ(langHdr, std::string("language Chinese"));
            EXPECT_TRUE(!isSil);

            EXPECT_TRUE(parseQwenAsrLanguageHeader("language None", "", langHdr, isSil));
            EXPECT_TRUE(langHdr.empty() && isSil);

            EXPECT_TRUE(parseQwenAsrLanguageHeader("", "language Japanese<asr_text>\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF", langHdr, isSil));
            EXPECT_EQ(langHdr, std::string("language Japanese"));
            EXPECT_TRUE(!isSil);

            EXPECT_TRUE(parseQwenAsrLanguageHeader("", "language None<asr_text>", langHdr, isSil));
            EXPECT_TRUE(langHdr.empty() && isSil);

            EXPECT_TRUE(!parseQwenAsrLanguageHeader("", "Plain transcript without language header.", langHdr, isSil));
            EXPECT_TRUE(langHdr.empty() && !isSil);
        }

        // E) LocalSpeechAudioWindow: growing re-decode snapshots, 450ms breath stays in SAME utterance,
        //    800ms pause triggers zero-cost final reuse, 12s intact utterance (zero blind mid-cut!),
        //    20s/26s monologue low-energy valley cut with ~80ms guard (zero 5s overlap), and latency adaptation!
        {
            LocalSpeechAudioWindow win;
            LocalAsrDecodeTask task;

            // 1.5s silence produces 0 tasks
            std::vector<int16_t> sil1500((kCaptionSampleRate * 1500) / 1000, 0);
            win.feedPcm16(sil1500.data(), sil1500.size());
            EXPECT_TRUE(!win.tryPopNextTask(task));

            // 700ms speech -> first growing interim snapshot!
            auto sp700 = makeSineSpeechPcm16(700, 0.30f);
            win.feedPcm16(sp700.data(), sp700.size());
            EXPECT_TRUE(win.tryPopNextTask(task));
            EXPECT_TRUE(!task.isFinal && !task.pcm16Mono.empty());
            const size_t snap1Samples = task.pcm16Mono.size();
            const uint64_t utt1 = task.utteranceId;

            // 850ms mid-sentence thinking pause + 700ms continuation stays in the SAME utterance and GROWS the buffer!
            std::vector<int16_t> pause850((kCaptionSampleRate * 850) / 1000, 0);
            win.feedPcm16(pause850.data(), pause850.size());
            EXPECT_TRUE(win.isInUtterance());
            win.feedPcm16(sp700.data(), sp700.size());
            EXPECT_TRUE(win.tryPopNextTask(task));
            EXPECT_TRUE(!task.isFinal && task.utteranceId == utt1);
            EXPECT_TRUE(task.pcm16Mono.size() > snap1Samples + (kCaptionSampleRate * 500) / 1000);

            // 140ms trailing silence triggers tail-settle interim; recording its result unlocks 0ms zero-cost finalization!
            std::vector<int16_t> sil140((kCaptionSampleRate * 140) / 1000, 0);
            win.feedPcm16(sil140.data(), sil140.size());
            EXPECT_TRUE(win.tryPopNextTask(task));
            EXPECT_TRUE(!task.isFinal && task.trailingSilenceFrames >= 6);
            win.recordInterimResult(task.utteranceId, task.totalVoicedAtSnap, task.trailingSilenceFrames,
                                    "Complete auto-corrected sentence.");

            // Remaining 1100ms silence reaches 1100ms+ end-of-utterance pause -> zero-cost reuse FINAL!
            std::vector<int16_t> sil1100((kCaptionSampleRate * 1100) / 1000, 0);
            win.feedPcm16(sil1100.data(), sil1100.size());
            EXPECT_TRUE(!win.isInUtterance());
            EXPECT_TRUE(win.tryPopNextTask(task));
            EXPECT_TRUE(task.isFinal && task.reuseCachedTranscript);
            EXPECT_EQ(task.cachedFinalTranscript, std::string("Complete auto-corrected sentence."));

            // Low-RMS boundary [0.0030, 0.0032): `hasPendingWork()` and `tryPopNextTask()` MUST agree (no 100% CPU spin!)
            {
                LocalSpeechAudioWindow lowWin;
                std::vector<int16_t> borderPcm((kCaptionSampleRate * 700) / 1000);
                for (size_t i = 0; i < borderPcm.size(); ++i) {
                    const float t = static_cast<float>(i) / static_cast<float>(kCaptionSampleRate);
                    borderPcm[i] = static_cast<int16_t>(0.0044f * std::sin(2.0f * 3.14159265f * 300.0f * t) * 32767.0f);
                }
                lowWin.feedPcm16(borderPcm.data(), borderPcm.size());
                for (int iter = 0; iter < 5 && lowWin.hasPendingWork(); ++iter) {
                    LocalAsrDecodeTask bt;
                    if (!lowWin.tryPopNextTask(bt)) {
                        // After a rejected low-RMS pop, hasPendingWork() MUST become false (zero spin loop!)
                        EXPECT_TRUE(!lowWin.hasPendingWork());
                        break;
                    }
                }
            }

            // 12s continuous utterance stays intact as ONE utteranceId (zero blind mid-utterance cut!)
            LocalSpeechAudioWindow win12;
            LocalAsrDecodeTask t12;
            auto sp1000 = makeSineSpeechPcm16(1000, 0.30f);
            uint64_t utt12 = 0;
            bool sawMidFinal12 = false;
            for (int sec = 0; sec < 12; ++sec) {
                win12.feedPcm16(sp1000.data(), sp1000.size());
                while (win12.tryPopNextTask(t12)) {
                    if (t12.isFinal) sawMidFinal12 = true;
                    if (utt12 == 0) utt12 = t12.utteranceId;
                    else EXPECT_EQ(t12.utteranceId, utt12);
                }
            }
            EXPECT_TRUE(!sawMidFinal12 && utt12 > 0);
            EXPECT_TRUE(win12.isInUtterance());
            EXPECT_EQ(win12.activeFrameCount(), static_cast<size_t>(600));
            std::vector<int16_t> endSil1900((kCaptionSampleRate * 1900) / 1000, 0);
            win12.feedPcm16(endSil1900.data(), endSil1900.size());
            EXPECT_TRUE(!win12.isInUtterance());
            EXPECT_TRUE(win12.tryPopNextTask(t12));
            EXPECT_TRUE(t12.isFinal && t12.utteranceId == utt12);
            EXPECT_TRUE(t12.pcm16Mono.size() >= (kCaptionSampleRate * 11500) / 1000);

            // 20s soft breath-pause cut: cuts cleanly at 20.2s pause, emits isFinal for utt=1,
            // opens utt=2 with ~80ms guard (zero 5s overlap!)
            LocalSpeechAudioWindow win20;
            LocalAsrDecodeTask t20;
            auto sp20200 = makeSineSpeechPcm16(20200, 0.30f);
            std::vector<int16_t> breath200((kCaptionSampleRate * 200) / 1000, 0);
            auto cont600 = makeSineSpeechPcm16(600, 0.30f);
            win20.feedPcm16(sp20200.data(), sp20200.size());
            while (win20.tryPopNextTask(t20)) {
                EXPECT_TRUE(!t20.isFinal && t20.utteranceId == 1);
            }
            win20.feedPcm16(breath200.data(), breath200.size());
            win20.feedPcm16(cont600.data(), cont600.size());
            bool saw20Final = false, saw20NextUtt = false;
            while (win20.tryPopNextTask(t20)) {
                if (t20.isFinal && t20.utteranceId == 1) saw20Final = true;
                if (!t20.isFinal && t20.utteranceId == 2) saw20NextUtt = true;
            }
            EXPECT_TRUE(saw20Final && saw20NextUtt);
            EXPECT_TRUE(win20.isInUtterance() && win20.activeFrameCount() <= 55u);

            // 27s non-stop monologue with a 120ms low-energy valley (< 180ms soft pause) crosses 26s hard ceiling:
            // cuts cleanly at the valley, emits isFinal=true for utt=1, opens utt=2 with only ~80ms guard!
            LocalSpeechAudioWindow win27;
            LocalAsrDecodeTask t27;
            auto sp25600 = makeSineSpeechPcm16(25600, 0.30f);
            win27.feedPcm16(sp25600.data(), sp25600.size());
            uint64_t utt27 = 0;
            bool sawEarlyFinal27 = false;
            while (win27.tryPopNextTask(t27)) {
                if (t27.isFinal) sawEarlyFinal27 = true;
                if (utt27 == 0) utt27 = t27.utteranceId;
            }
            EXPECT_TRUE(!sawEarlyFinal27 && utt27 == 1 && win27.activeFrameCount() == 1280u);

            std::vector<int16_t> valley120((kCaptionSampleRate * 120) / 1000, 0);
            auto sp1280 = makeSineSpeechPcm16(1280, 0.30f);
            win27.feedPcm16(valley120.data(), valley120.size());
            win27.feedPcm16(sp1280.data(), sp1280.size());

            bool sawUtt1Final = false;
            size_t utt1FinalSamples = 0;
            bool sawUtt2Interim = false;
            uint64_t utt2Id = 0;
            while (win27.tryPopNextTask(t27)) {
                if (t27.isFinal && t27.utteranceId == utt27) {
                    sawUtt1Final = true;
                    utt1FinalSamples = t27.pcm16Mono.size();
                } else if (!t27.isFinal && t27.utteranceId > utt27) {
                    sawUtt2Interim = true;
                    utt2Id = t27.utteranceId;
                }
            }
            EXPECT_TRUE(sawUtt1Final);
            EXPECT_TRUE(utt1FinalSamples >= (kCaptionSampleRate * 25000) / 1000);
            EXPECT_TRUE(sawUtt2Interim && utt2Id == utt27 + 1);
            // Only ~80ms guard + 1.28s post-valley continuation (zero 5s overlap!)
            EXPECT_TRUE(win27.isInUtterance() && win27.activeFrameCount() <= 80u);

            // Latency adaptation slows cadence & trims ceiling on slow CPUs, restores 20s ceiling on fast GPUs
            win.reset();
            win.adaptToDecodeLatencyMs(1800);
            win.adaptToDecodeLatencyMs(1800);
            EXPECT_TRUE(win.effectiveStepFrames() >= 60u && win.effectiveSoftSlideFrames() <= 500u);
            for (int k = 0; k < 10; ++k) win.adaptToDecodeLatencyMs(150);
            EXPECT_EQ(win.effectiveStepFrames(), static_cast<size_t>(28));
            EXPECT_EQ(win.effectiveSoftSlideFrames(), static_cast<size_t>(1000));
        }

        // F) Freshness-gated rolling translation context: expires stale pre-pause turns, stops across topic gaps,
        //    and supports lean original-only cloud interim mode vs richer bilingual offline local final mode!
        {
            CaptionReconciler ctxRec;
            auto addDone = [&](const std::string& orig, const std::string& tr, uint64_t ts) {
                auto acts = ctxRec.commitRealtimeFinal(orig, ts, true);
                EXPECT_EQ(acts.size(), static_cast<size_t>(1));
                ctxRec.updateSegmentTranslation(acts[0].segId, tr, true, ts);
            };
            addDone("Old video sentence one.", "OLD_TR_1", 10000);
            addDone("Old video sentence two.", "OLD_TR_2", 12000);
            // 60-second gap (user paused / switched video!)
            addDone("New topic sentence A.", "NEW_TR_A", 75000);
            addDone("New topic sentence B.", "NEW_TR_B", 78000);
            addDone("New topic sentence C.", "NEW_TR_C", 81000);
            addDone("New topic sentence D.", "NEW_TR_D", 84000);

            // Online interim: lean 2 turns, original-only (saves input tokens & latency)
            const std::string cloudInterimCtx =
                ctxRec.buildPriorDialogueContext(0, 2, 160, 86000, 25000, /*includeTranslations=*/false);
            EXPECT_TRUE(cloudInterimCtx.find("New topic sentence C.") != std::string::npos);
            EXPECT_TRUE(cloudInterimCtx.find("New topic sentence D.") != std::string::npos);
            EXPECT_TRUE(cloudInterimCtx.find("NEW_TR_") == std::string::npos);
            EXPECT_TRUE(cloudInterimCtx.find("Old video") == std::string::npos);

            // Offline local final: richer 5-turn bilingual rolling window, STILL stops cleanly at the 60s gap!
            const std::string localFinalCtx =
                ctxRec.buildPriorDialogueContext(0, 5, 580, 86000, 45000, /*includeTranslations=*/true);
            EXPECT_TRUE(localFinalCtx.find("New topic sentence A. => NEW_TR_A") != std::string::npos);
            EXPECT_TRUE(localFinalCtx.find("New topic sentence D. => NEW_TR_D") != std::string::npos);
            EXPECT_TRUE(localFinalCtx.find("Old video") == std::string::npos);
        }

        // G) Language-agnostic exact whole-row reconnect replay guard (zero heuristic suffix chewing)
        {
            CaptionReconciler echoRec;
            std::vector<RealtimeSegmentAction> acts;
            EXPECT_TRUE(echoRec.applyTurnUpdate(
                CaptionTurnUpdate{ 1, "We optimized the pipeline for real-time audio.",
                                   "We optimized the pipeline for real-time audio.", true },
                1000, false, acts));
            EXPECT_EQ(echoRec.segments().size(), static_cast<size_t>(1));

            // Turn 2 replaying Turn 1 verbatim on a reconnect is suppressed cleanly
            EXPECT_TRUE(!echoRec.applyTurnUpdate(
                CaptionTurnUpdate{ 2, "", "We optimized the pipeline for real-time audio.", true },
                1400, false, acts));
            EXPECT_EQ(echoRec.segments().size(), static_cast<size_t>(1));

            // Turn 3 containing replayed Turn 1 + new sentence keeps only the new sentence
            EXPECT_TRUE(echoRec.applyTurnUpdate(
                CaptionTurnUpdate{ 3, "", "We optimized the pipeline for real-time audio. And now latency stays low.", true },
                1800, false, acts));
            EXPECT_EQ(echoRec.segments().size(), static_cast<size_t>(2));
            EXPECT_EQ(echoRec.segments()[1].original, std::string("And now latency stays low."));
        }

        // H) Quiet baritone startup detection
        {
            LocalSpeechAudioWindow quietWin;
            // Quiet calm baritone voice (~110 Hz fundamental + 220/330 Hz harmonics at low amplitude 0.012)
            std::vector<int16_t> quietBaritone((kCaptionSampleRate * 800) / 1000);
            for (size_t i = 0; i < quietBaritone.size(); ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(kCaptionSampleRate);
                const float s = 0.55f * std::sin(2.0f * 3.14159265f * 110.0f * t) +
                                0.30f * std::sin(2.0f * 3.14159265f * 220.0f * t) +
                                0.15f * std::sin(2.0f * 3.14159265f * 330.0f * t);
                quietBaritone[i] = static_cast<int16_t>(s * 0.012f * 32767.0f);
            }
            quietWin.feedPcm16(quietBaritone.data(), quietBaritone.size());
            LocalAsrDecodeTask qTask;
            EXPECT_TRUE(quietWin.isInUtterance());
            EXPECT_TRUE(quietWin.tryPopNextTask(qTask));
            EXPECT_TRUE(!qTask.isFinal && !qTask.pcm16Mono.empty());
        }
    }

    // 10) Unified Turn Reconciliation (`CaptionReconciler::applyTurnUpdate`), Exact Screenshot Regression,
    //     Native `stablePrefix` Locking, Speculative Gate, Self-Echo-Free Local ASR Prompt,
    //     Lossless Valley Cut, and Unicode Glossary Word Boundaries
    {
        // A) Exact screenshot regression (`CaptionReconciler::applyTurnUpdate`):
        //    heavy mid-turn ASR rewrite + slot consolidation preserves segment ID in-place with least focus reset,
        //    discards surplus draft slot with `cancelOnly=true`, and produces ZERO duplicate segments!
        {
            CaptionReconciler rec;
            std::vector<RealtimeSegmentAction> acts;
            constexpr uint64_t kTurnId = 42;
            const std::string finalRevised =
                "As you think, from the moment Sergniaz raised the banner of rebellion, "
                "we have never stopped considering how to protect the world that comes after from the abyss.";

            // Frame 1: early mishearing opens slot 0
            EXPECT_TRUE(rec.applyTurnUpdate(
                CaptionTurnUpdate{ kTurnId, "", "You think?", false }, 1000, true, acts));
            EXPECT_EQ(rec.segments().size(), static_cast<size_t>(1));
            const uint64_t id0 = rec.segments()[0].id;
            rec.updateSegmentTranslation(id0, "DRAFT_YOU_THINK", false, 1100, true);

            // Frame 2: speculative 2-sentence hypothesis mutates slot 0 in-place & opens slot 1
            EXPECT_TRUE(rec.applyTurnUpdate(
                CaptionTurnUpdate{
                    kTurnId, "",
                    "Tell her. It the we have never stopped considering how to protect the world that.",
                    false },
                1500, true, acts));
            EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
            EXPECT_EQ(rec.segments()[0].id, id0);
            EXPECT_EQ(rec.segments()[0].original, std::string("Tell her."));
            // Translation stays steady in-place (zero heuristic blanking; model replaces cleanly on next call)
            EXPECT_EQ(rec.segments()[0].translation, std::string("DRAFT_YOU_THINK"));
            const uint64_t id1 = rec.segments()[1].id;
            rec.updateSegmentTranslation(id0, "DRAFT_TELL_HER", false, 1600, true);
            rec.updateSegmentTranslation(id1, "DRAFT_PROTECT_WORLD", false, 1620, true);

            // Frame 3: slot 0 unchanged (0 actions!), slot 1 extends in-place preserving its draft translation
            EXPECT_TRUE(rec.applyTurnUpdate(
                CaptionTurnUpdate{
                    kTurnId, "",
                    "Tell her. It the we have never stopped considering how to protect the world that comes after.",
                    false },
                2000, true, acts));
            EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
            EXPECT_EQ(acts.size(), static_cast<size_t>(1));
            if (acts.size() == 1) {
                EXPECT_EQ(acts[0].segId, id1);
                EXPECT_TRUE(!acts[0].isFinal && !acts[0].cancelOnly);
            }
            EXPECT_EQ(rec.segments()[0].translation, std::string("DRAFT_TELL_HER"));
            EXPECT_EQ(rec.segments()[1].translation, std::string("DRAFT_PROTECT_WORLD"));

            // Frame 4: full self-correction consolidates 2 slots -> 1 in-place on `id0`, drops `id1` with `cancelOnly=true`!
            EXPECT_TRUE(rec.applyTurnUpdate(
                CaptionTurnUpdate{ kTurnId, "", finalRevised, false }, 2600, true, acts));
            EXPECT_EQ(rec.segments().size(), static_cast<size_t>(1));
            EXPECT_EQ(rec.segments()[0].id, id0);
            EXPECT_EQ(rec.segments()[0].original, finalRevised);
            EXPECT_EQ(rec.segments()[0].translation, std::string("DRAFT_TELL_HER"));
            bool updatedId0 = false, cancelledId1 = false;
            for (const auto& a : acts) {
                if (a.segId == id0 && !a.isFinal && !a.cancelOnly) updatedId0 = true;
                if (a.segId == id1 && a.cancelOnly) cancelledId1 = true;
            }
            EXPECT_TRUE(updatedId0 && cancelledId1);

            // Frame 5: authoritative `isFinal=true` locks `id0` cleanly with ZERO duplicate rows
            EXPECT_TRUE(rec.applyTurnUpdate(
                CaptionTurnUpdate{ kTurnId, finalRevised, finalRevised, true }, 3100, true, acts));
            EXPECT_EQ(rec.segments().size(), static_cast<size_t>(1));
            EXPECT_EQ(rec.segments()[0].id, id0);
            EXPECT_EQ(rec.segments()[0].original, finalRevised);
            EXPECT_EQ(acts.size(), static_cast<size_t>(1));
            if (acts.size() == 1) {
                EXPECT_EQ(acts[0].segId, id0);
                EXPECT_TRUE(acts[0].isFinal && !acts[0].cancelOnly);
            }

            // Subsequent new turn opens cleanly below `id0` without disturbing it
            EXPECT_TRUE(rec.applyTurnUpdate(
                CaptionTurnUpdate{ kTurnId + 1, "", "Next turn begins cleanly.", true }, 3600, true, acts));
            EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
            EXPECT_EQ(rec.segments()[0].id, id0);
            EXPECT_EQ(rec.segments()[0].original, finalRevised);
        }

        // B) Multi-sentence turn + `stablePrefix` native locking, 0-action idempotency,
        //    speculative period retraction (`M < K`), and automatic turn-ID rollover sealing
        {
            CaptionReconciler lockRec;
            std::vector<RealtimeSegmentAction> acts;

            // Frame 1: no stablePrefix yet -> both sentences remain open mutable drafts
            EXPECT_TRUE(lockRec.applyTurnUpdate(
                CaptionTurnUpdate{ 10, "", "The local model starts quickly. Then it streams tokens", false },
                1000, true, acts));
            EXPECT_EQ(lockRec.segments().size(), static_cast<size_t>(2));
            const uint64_t s0 = lockRec.segments()[0].id;
            const uint64_t s1 = lockRec.segments()[1].id;
            EXPECT_EQ(acts.size(), static_cast<size_t>(2));
            if (acts.size() == 2) {
                EXPECT_TRUE(!acts[0].isFinal && acts[0].forceSpeculative);
                EXPECT_TRUE(!acts[1].isFinal && !acts[1].forceSpeculative);
            }

            // Frame 2: `stablePrefix` covers sentence 0 -> `s0` emits `isFinal=true` ONCE while `s1` updates in-place
            EXPECT_TRUE(lockRec.applyTurnUpdate(
                CaptionTurnUpdate{
                    10,
                    "The local model starts quickly. Then it",
                    "The local model starts quickly. Then it streams tokens smoothly without",
                    false },
                1500, true, acts));
            EXPECT_EQ(acts.size(), static_cast<size_t>(2));
            if (acts.size() == 2) {
                EXPECT_TRUE(acts[0].segId == s0 && acts[0].isFinal && !acts[0].cancelOnly);
                EXPECT_TRUE(acts[1].segId == s1 && !acts[1].isFinal && !acts[1].cancelOnly);
            }
            EXPECT_TRUE(lockRec.updateSegmentTranslation(s0, "ZH_S0", true, 1600));
            EXPECT_TRUE(!lockRec.segments()[0].streaming);

            // Frame 3: `s0` already locked -> emits 0 actions; ONLY `s1` updates in-place!
            const CaptionTurnUpdate frame3{
                10,
                "The local model starts quickly. Then it streams",
                "The local model starts quickly. Then it streams tokens smoothly without stalling.",
                false
            };
            EXPECT_TRUE(lockRec.applyTurnUpdate(frame3, 2000, true, acts));
            EXPECT_EQ(acts.size(), static_cast<size_t>(1));
            if (acts.size() == 1) {
                EXPECT_TRUE(acts[0].segId == s1 && !acts[0].isFinal);
            }
            EXPECT_EQ(lockRec.segments()[0].translation, std::string("ZH_S0"));
            EXPECT_TRUE(!lockRec.segments()[0].streaming);

            // Frame 4: identical update emits 0 actions (no-op)
            EXPECT_TRUE(!lockRec.applyTurnUpdate(frame3, 2200, true, acts));
            EXPECT_TRUE(acts.empty());

            // Frame 5a/5b: speculative period creates 3rd slot `s2`, then retracts consolidating `M=2 < K=3` cleanly!
            EXPECT_TRUE(lockRec.applyTurnUpdate(
                CaptionTurnUpdate{
                    10,
                    "The local model starts quickly. Then it streams",
                    "The local model starts quickly. Then it streams tokens smoothly. Without stalling now",
                    false },
                2500, true, acts));
            EXPECT_EQ(lockRec.segments().size(), static_cast<size_t>(3));
            const uint64_t s2 = lockRec.segments()[2].id;

            EXPECT_TRUE(lockRec.applyTurnUpdate(
                CaptionTurnUpdate{
                    10,
                    "The local model starts quickly. Then it streams",
                    "The local model starts quickly. Then it streams tokens smoothly without stalling now.",
                    false },
                2900, true, acts));
            EXPECT_EQ(lockRec.segments().size(), static_cast<size_t>(2));
            EXPECT_EQ(lockRec.segments()[0].id, s0);
            EXPECT_EQ(lockRec.segments()[0].translation, std::string("ZH_S0"));
            EXPECT_EQ(lockRec.segments()[1].id, s1);
            EXPECT_EQ(lockRec.segments()[1].original,
                      std::string("Then it streams tokens smoothly without stalling now."));
            bool s0Reemitted = false, s1Updated = false, s2Cancelled = false;
            for (const auto& a : acts) {
                if (a.segId == s0) s0Reemitted = true;
                if (a.segId == s1 && !a.isFinal && !a.cancelOnly) s1Updated = true;
                if (a.segId == s2 && a.cancelOnly) s2Cancelled = true;
            }
            EXPECT_TRUE(!s0Reemitted && s1Updated && s2Cancelled);

            // Frame 6: `isFinal=true` finalizes ONLY unfinalized `s1` (`s0` NEVER double-finalizes!)
            const std::string turn10Done =
                "The local model starts quickly. Then it streams tokens smoothly without stalling now.";
            EXPECT_TRUE(lockRec.applyTurnUpdate(
                CaptionTurnUpdate{ 10, turn10Done, turn10Done, true }, 3300, true, acts));
            EXPECT_EQ(acts.size(), static_cast<size_t>(1));
            if (acts.size() == 1) {
                EXPECT_TRUE(acts[0].segId == s1 && acts[0].isFinal && !acts[0].cancelOnly);
            }

            // Explicit turn rollover: arriving `turnId=12` while `turnId=11` is still open seals `11` first!
            EXPECT_TRUE(lockRec.applyTurnUpdate(
                CaptionTurnUpdate{ 11, "", "Open turn eleven", false }, 4000, true, acts));
            const uint64_t s11 = lockRec.segments().back().id;
            EXPECT_TRUE(lockRec.applyTurnUpdate(
                CaptionTurnUpdate{ 12, "", "Brand new turn twelve", false }, 4500, true, acts));
            bool sealed11 = false, opened12 = false;
            for (const auto& a : acts) {
                if (a.segId == s11 && a.isFinal && !a.cancelOnly) sealed11 = true;
                if (a.segId != s11 && !a.isFinal && !a.cancelOnly) opened12 = true;
            }
            EXPECT_TRUE(sealed11 && opened12);

            // CJK 1-frame speculative period retraction consolidates immediately with `cancelOnly` on dropped slot
            CaptionReconciler cjkRetract;
            cjkRetract.applyRealtimeInterim("\xE5\xA5\xBD\xE7\x9A\x84\xE3\x80\x82\xE5\x9B\xA0\xE4\xB8\xBA", 1000, true, acts);
            EXPECT_EQ(cjkRetract.segments().size(), static_cast<size_t>(2));
            const uint64_t cjkDropId = cjkRetract.segments()[1].id;
            cjkRetract.applyRealtimeInterim("\xE5\xA5\xBD\xE7\x9A\x84\xE5\x9B\xA0\xE4\xB8\xBA\xE8\xBF\x99", 1300, true, acts);
            EXPECT_EQ(cjkRetract.segments().size(), static_cast<size_t>(1));
            bool sawCjkCancel = false;
            for (const auto& a : acts) {
                if (a.segId == cjkDropId && a.cancelOnly) sawCjkCancel = true;
            }
            EXPECT_TRUE(sawCjkCancel);
        }

        // C) Normal sentences with "that"/"and", mixed CJK+English spaces, or <=10 Korean words NEVER false-peel
        {
            CaptionReconciler noPeelEn;
            std::vector<RealtimeSegmentAction> acts;
            const std::string en17 =
                "I think that the first trial of dictation and translation should stay on one clean line";
            noPeelEn.applyRealtimeInterim(en17, 1000, false, acts);
            noPeelEn.applyRealtimeInterim(en17 + " always", 1300, false, acts);
            EXPECT_EQ(noPeelEn.segments().size(), static_cast<size_t>(1));

            CaptionReconciler noPeelZhEn;
            const std::string zhEn =
                "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8 GitHub \xE4\xB8\x8A"
                "\xE6\xB5\x8B\xE8\xAF\x95\xE5\x85\xA8\xE6\x96\xB0\xE7\x9A\x84\xE5\xAE\x9E\xE6\x97\xB6"
                "\xE5\xAD\x97\xE5\xB9\x95\xE5\x92\x8C\xE7\xBF\xBB\xE8\xAF\x91\xE7\xB3\xBB\xE7\xBB\x9F";
            noPeelZhEn.applyRealtimeInterim(zhEn, 1000, false, acts);
            noPeelZhEn.applyRealtimeInterim(zhEn + "\xE5\x90\xA7", 1300, false, acts);
            EXPECT_EQ(noPeelZhEn.segments().size(), static_cast<size_t>(1));

            CaptionReconciler noPeelKoShort;
            const std::string ko9 =
                "\xEC\x98\xA4\xEB\x8A\x98 \xEC\x9A\xB0\xEB\xA6\xAC\xEB\x8A\x94 \xEC\x83\x88\xEB\xA1\x9C\xEC\x9A\xB4 "
                "\xEC\x9E\x90\xEB\xA7\x89 \xEB\xB2\x88\xEC\x97\xAD \xEC\x8B\x9C\xEC\x8A\xA4\xED\x85\x9C\xEC\x9D\x84 "
                "\xED\x95\xA8\xEA\xBB\x98 \xED\x85\x8C\xEC\x8A\xA4\xED\x8A\xB8\xED\x95\x98\xEA\xB3\xA0 \xEC\x9E\x88\xEC\x8A\xB5\xEB\x8B\x88\xEB\x8B\xA4";
            noPeelKoShort.applyRealtimeInterim(ko9, 1000, false, acts);
            noPeelKoShort.applyRealtimeInterim(ko9, 1300, false, acts);
            EXPECT_EQ(noPeelKoShort.segments().size(), static_cast<size_t>(1));
        }

        // D) Pure wall-clock cadence in TranslationOnly mode (200ms cloud first delay, zero content heuristics!)
        {
            CaptionSpeculativeGate transGate;
            // First seen at t=1000 -> waits 200ms warm window before first live submission
            EXPECT_TRUE(!transGate.shouldSubmit(7, "First words", CaptionDisplayMode::TranslationOnly, 1000));
            EXPECT_TRUE(!transGate.shouldSubmit(7, "First words growing", CaptionDisplayMode::TranslationOnly, 1150));
            // At t=1250 (>= 200ms elapsed) -> submits live immediately
            EXPECT_TRUE(transGate.shouldSubmit(7, "First words growing more", CaptionDisplayMode::TranslationOnly, 1250));
            // Identical text or < 1050ms cadence -> suppressed
            EXPECT_TRUE(!transGate.shouldSubmit(7, "First words growing more", CaptionDisplayMode::TranslationOnly, 5000));
            EXPECT_TRUE(!transGate.shouldSubmit(7, "First words growing even more", CaptionDisplayMode::TranslationOnly, 2100));
            // >= 1050ms later with updated text -> submits next pure time-paced update
            EXPECT_TRUE(transGate.shouldSubmit(7, "First words growing even more", CaptionDisplayMode::TranslationOnly, 2350));
        }

        // E) buildAsrContinuationPrompt excludes ALL rows of the currently open turn (zero self-echo!)
        {
            CaptionReconciler promptRec;
            promptRec.commitRealtimeFinal("Prior finalized utterance.", 1000, false);
            std::vector<RealtimeSegmentAction> pActs;
            promptRec.applyRealtimeInterim("Current window first sentence. Current window tail", 2000, false, pActs);
            promptRec.applyRealtimeInterim("Current window first sentence. Current window tail grows", 2400, false, pActs);
            EXPECT_EQ(promptRec.segments().size(), static_cast<size_t>(3));
            const std::string contPrompt = promptRec.buildAsrContinuationPrompt(180);
            EXPECT_EQ(contPrompt, std::string("Prior finalized utterance."));
            EXPECT_TRUE(contPrompt.find("Current window") == std::string::npos);
        }

        // F) LocalSpeechAudioWindow hard-cap valley cut ALWAYS emits a finalized task for `[0 .. bestCut]`
        //    and advances `utteranceId` cleanly with ~80ms guard (zero silent audio loss!)
        {
            LocalSpeechWindowConfig hcfg;
            hcfg.softSlideFrames = 140;
            hcfg.hardSlideFrames = 180;
            hcfg.keepAfterSlideFrames = 4;
            LocalSpeechAudioWindow hwin(hcfg);
            LocalAsrDecodeTask htask;

            // Feed 1.2s -> pop interim snapshot (sets lastSnapUttId_ == utteranceId_!)
            auto sp1200 = makeSineSpeechPcm16(1200, 0.30f);
            hwin.feedPcm16(sp1200.data(), sp1200.size());
            EXPECT_TRUE(hwin.tryPopNextTask(htask));
            EXPECT_TRUE(!htask.isFinal);
            const uint64_t initialUttId = htask.utteranceId;

            // Continue non-stop past hardSlideFrames (180 frames = 3.6s):
            // emits `isFinal == true` slice for `initialUttId` and opens `initialUttId + 1`!
            auto sp3200 = makeSineSpeechPcm16(3200, 0.30f);
            hwin.feedPcm16(sp3200.data(), sp3200.size());
            bool sawHardCapFinal = false;
            uint64_t postSlideInterimUttId = initialUttId;
            while (hwin.tryPopNextTask(htask)) {
                if (htask.isFinal && htask.utteranceId == initialUttId && !htask.pcm16Mono.empty()) {
                    sawHardCapFinal = true;
                } else if (!htask.isFinal) {
                    postSlideInterimUttId = htask.utteranceId;
                }
            }
            EXPECT_TRUE(sawHardCapFinal);
            EXPECT_TRUE(postSlideInterimUttId > initialUttId);
        }

        // G) Brand / proper-noun short tokens are NOT falsely flagged as untranslated echoes,
        //    while bare `"Same"` English translation is NOT eaten as a `[SAME]` sentinel!
        {
            EXPECT_TRUE(!isUntranslatedCaptionEcho("YouTube", "YouTube", "Simplified Chinese"));
            EXPECT_TRUE(!isUntranslatedCaptionEcho("ChatGPT", "ChatGPT", "Simplified Chinese"));
            EXPECT_TRUE(!isUntranslatedCaptionEcho("Python 3.12", "Python 3.12", "Simplified Chinese"));
            EXPECT_TRUE(!isSameLanguageCaptionSentinel("Same"));
            EXPECT_TRUE(isSameLanguageCaptionSentinel("[SAME]"));
        }

        // H) Adversarial Regressions:
        //    - Short Trial 1 self-correction in-place replacement (never double-stitches)
        //    - commitRealtimeFinal pre-roll echo stripping & retracted 1-word speculative breath tail cleanup
        //    - LocalSpeechAudioWindow 26s tail-valley hard cut & stale pre-cut interim suppression + in-flight upgrade
        //    - Unspaced Brahmic (Thai) grapheme tokenization + shrinking-retraction speculative gate
        {
            // H1) Short Trial 1 mishearing ("The roof is the truth") auto-corrected on Trial 2 replaces cleanly in-place
            CaptionReconciler selfCorrRec;
            std::vector<RealtimeSegmentAction> scActs;
            selfCorrRec.applyRealtimeInterim("The roof is the truth", 1000, true, scActs);
            selfCorrRec.applyRealtimeInterim("The truth is that rolling windows need exact alignment", 1300, true, scActs);
            EXPECT_EQ(selfCorrRec.segments().size(), static_cast<size_t>(1));
            EXPECT_EQ(selfCorrRec.segments()[0].original,
                      std::string("The truth is that rolling windows need exact alignment"));

            // H2) Exact whole-row WebSocket reconnect replay dedup + retracted tail cleanup
            CaptionReconciler echoFinRec;
            echoFinRec.commitRealtimeFinal("We optimized the pipeline for real-time audio.", 1000, true);
            EXPECT_EQ(echoFinRec.segments().size(), static_cast<size_t>(1));
            std::vector<RealtimeSegmentAction> efActs;
            echoFinRec.applyRealtimeInterim(
                "We optimized the pipeline for real-time audio. And now translation latency is super low",
                1500, true, efActs);
            EXPECT_EQ(echoFinRec.segments().size(), static_cast<size_t>(2));
            const uint64_t turn2SegId = echoFinRec.segments()[1].id;
            EXPECT_EQ(echoFinRec.segments()[1].original, std::string("And now translation latency is super low"));
            auto efFin = echoFinRec.commitRealtimeFinal("And now translation latency is super low.", 1900, true);
            EXPECT_EQ(echoFinRec.segments().size(), static_cast<size_t>(2));
            EXPECT_EQ(efFin.size(), static_cast<size_t>(1));
            EXPECT_EQ(echoFinRec.segments()[1].id, turn2SegId);
            EXPECT_EQ(echoFinRec.segments()[1].original, std::string("And now translation latency is super low."));

            // Retracted 1-word speculative breath tail ("Uh") is discarded on FINAL
            CaptionReconciler retractRec;
            retractRec.applyRealtimeInterim("Hello everyone. Um", 1000, true, efActs);
            retractRec.applyRealtimeInterim("Hello everyone. Uh", 1300, true, efActs);
            EXPECT_EQ(retractRec.segments().size(), static_cast<size_t>(2));
            retractRec.commitRealtimeFinal("Hello everyone.", 1600, true);
            EXPECT_EQ(retractRec.segments().size(), static_cast<size_t>(1));
            EXPECT_EQ(retractRec.segments()[0].original, std::string("Hello everyone."));

            // H3) LocalSpeechAudioWindow 26s hard-cap cuts near the recent tail (within trailing 3s!),
            //     suppresses superseded pre-cut interims, and upgrades natural-pause finals from in-flight interims!
            LocalSpeechAudioWindow tailWin;
            auto sp26500 = makeSineSpeechPcm16(26500, 0.30f);
            tailWin.feedPcm16(sp26500.data(), sp26500.size());
            // While utt=1's hard-cap final is still pending, stale pre-cut interims extending past the cut
            // must be rejected (both with and without totalFramesAtSnap) and must NOT overwrite the pending final!
            EXPECT_TRUE(!tailWin.recordInterimResult(1, 1310, 0, "Stale post-cut interim", 1320));
            EXPECT_TRUE(!tailWin.recordInterimResult(1, 1310, 0, "Stale no-total-frames", 0));
            LocalAsrDecodeTask hardTask;
            EXPECT_TRUE(tailWin.tryPopNextTask(hardTask));
            EXPECT_TRUE(hardTask.isFinal && !hardTask.reuseCachedTranscript);
            // Must commit >= 23.0s of the 26.0s window (never rewind 5s+!)
            EXPECT_TRUE(hardTask.pcm16Mono.size() >= (kCaptionSampleRate * 23000) / 1000);

            // Natural-pause in-flight interim upgrade: pause finalizes while interim with full voiced frames finishes
            LocalSpeechAudioWindow upgWin;
            auto sp900 = makeSineSpeechPcm16(900, 0.30f);
            std::vector<int16_t> sil160((kCaptionSampleRate * 160) / 1000, 0);
            upgWin.feedPcm16(sp900.data(), sp900.size());
            upgWin.feedPcm16(sil160.data(), sil160.size());
            LocalAsrDecodeTask inFlightInterim;
            EXPECT_TRUE(upgWin.tryPopNextTask(inFlightInterim) && !inFlightInterim.isFinal);
            // Pause completes BEFORE `recordInterimResult` arrives from worker thread!
            std::vector<int16_t> sil1900((kCaptionSampleRate * 1900) / 1000, 0);
            upgWin.feedPcm16(sil1900.data(), sil1900.size());
            EXPECT_TRUE(!upgWin.isInUtterance());
            EXPECT_TRUE(upgWin.recordInterimResult(inFlightInterim.utteranceId, inFlightInterim.totalVoicedAtSnap,
                                                   inFlightInterim.trailingSilenceFrames, "Zero-cost upgraded final."));
            LocalAsrDecodeTask upgradedFinal;
            EXPECT_TRUE(upgWin.tryPopNextTask(upgradedFinal));
            EXPECT_TRUE(upgradedFinal.isFinal && upgradedFinal.reuseCachedTranscript);
            EXPECT_EQ(upgradedFinal.cachedFinalTranscript, std::string("Zero-cost upgraded final."));

            // H4) Pure wall-clock cadence updates revised text cleanly after cadence elapses (zero content heuristics)
            CaptionSpeculativeGate retractGate;
            EXPECT_TRUE(!retractGate.shouldSubmit(99, "We need to fix that bug", CaptionDisplayMode::TranslationOnly, 1000));
            EXPECT_TRUE(retractGate.shouldSubmit(99, "We need to fix that bug", CaptionDisplayMode::TranslationOnly, 1350));
            EXPECT_TRUE(!retractGate.shouldSubmit(99, "We need to fix", CaptionDisplayMode::TranslationOnly, 2200));
            EXPECT_TRUE(retractGate.shouldSubmit(99, "We need to fix", CaptionDisplayMode::TranslationOnly, 2450));
        }
    }

    // 11) Round 2 Deep Regressions:
    //     - UTF-8 codepoint-safe `reconcileExtendedSentenceTurn` (no CJK/English shared-opening delta overwrites)
    //     - Normal 24-word unpunctuated sentences never prematurely peel on interim or final commit
    //     - `LocalSpeechAudioWindow` 0ms cached-interim reuse on soft-slide monologue valley cut
    //     - `buildAsrContinuationPrompt` 12s freshness gate + open-turn exclusion (zero self-echo)
    //     - `updateSegmentTranslation` backfill `onPartial` streaming + `prepareTargetLanguageRetranslate`
    //     - Short 1-3 token `prevOrig` delta-continuation safety & cross-utterance chunk coalescing guard
    {
        // A) reconcileExtendedSentenceTurn: CJK & English shared-opening delta chunks MUST overlap-append
        //    instead of colliding on a <= 10-byte UTF-8 prefix and erasing `prevOrig`!
        {
            const std::string zhPrev =
                "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE6\x9D\xA5\xE7\x9C\x8B\xE7\x9C\x8B"
                "\xE5\xA2\xA8\xE8\xA5\xBF\xE5\x93\xA5\xE7\x9A\x84\xE5\xA2\x93\xE5\x9B\xAD";
            const std::string zhDelta =
                "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE8\xBF\x98\xE5\x8E\xBB\xE4\xBA\x86"
                "\xE5\xB8\x82\xE4\xB8\xAD\xE5\xBF\x83\xE7\x9A\x84\xE5\xB9\xBF\xE5\x9C\xBA\xE3\x80\x82";
            ParsedCaptionTurn zhInc{ zhDelta, "\xE8\xAF\x91\xE6\x96\x87", true, false };
            auto zhMerged = reconcileExtendedSentenceTurn(zhPrev, "\xE6\x97\xA7\xE8\xAF\x91\xE6\x96\x87", zhInc, true);
            EXPECT_EQ(zhMerged.original, zhPrev + zhDelta);

            // Single-CJK-char (3-byte) lead match ("我们..." vs "我也...") must also append, never erase!
            const std::string zhPrev1 = "\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x9C\xA8\xE6\xB5\x8B\xE8\xAF\x95\xE5\xAD\x97\xE5\xB9\x95";
            const std::string zhDelta1 = "\xE6\x88\x91\xE4\xB9\x9F\xE8\xA7\x89\xE5\xBE\x97\xE6\x95\x88\xE6\x9E\x9C\xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82";
            auto zhMerged1 = reconcileExtendedSentenceTurn(zhPrev1, "", ParsedCaptionTurn{ zhDelta1, "", true, false }, true);
            EXPECT_EQ(zhMerged1.original, zhPrev1 + zhDelta1);

            // English long delta sharing 4-word opening ("I think that the...", > 10 bytes!) must append, never erase!
            const std::string enPrev = "I think that the first trial of dictation";
            const std::string enDelta = "I think that the second part works even better.";
            auto enMerged = reconcileExtendedSentenceTurn(enPrev, "DRAFT_1", ParsedCaptionTurn{ enDelta, "FINAL_T", true, false }, true);
            EXPECT_EQ(enMerged.original, enPrev + " " + enDelta);

            // Exact prefix continuation ("In modern cloud" -> "In modern cloud computing, high-speed fiber networks.") replaces cleanly!
            auto enExactPref = reconcileExtendedSentenceTurn(
                "In modern cloud", "DRAFT_1",
                ParsedCaptionTurn{ "In modern cloud computing, high-speed fiber networks.", "FINAL_T", true, false }, true);
            EXPECT_EQ(enExactPref.original, std::string("In modern cloud computing, high-speed fiber networks."));
        }

        // B) Normal 20-25 word unpunctuated sentences NEVER split mid-phrase on interim or final commit
        {
            CaptionReconciler normal24;
            std::vector<RealtimeSegmentAction> acts;
            const std::string sent24 =
                "We noticed that the first trial of live dictation and translation is often much better "
                "when rolling windows keep the full sentence together today";
            normal24.applyRealtimeInterim(sent24, 1000, true, acts);
            normal24.applyRealtimeInterim(sent24, 1300, true, acts);
            EXPECT_EQ(normal24.segments().size(), static_cast<size_t>(1));
            auto finActs = normal24.commitRealtimeFinal(sent24 + ".", 1700, true);
            EXPECT_EQ(finActs.size(), static_cast<size_t>(1));
            EXPECT_EQ(normal24.segments().size(), static_cast<size_t>(1));
        }

        // C) LocalSpeechAudioWindow: zero-cost 0ms valley-cut cached-interim reuse when `hasCachedInterim_`
        //    already decoded all voiced frames before the 20s soft-slide breath pause!
        {
            LocalSpeechAudioWindow zeroValleyWin;
            auto sp20200 = makeSineSpeechPcm16(20200, 0.28f);
            std::vector<int16_t> pause200((kCaptionSampleRate * 200) / 1000, 0);
            zeroValleyWin.feedPcm16(sp20200.data(), sp20200.size());
            zeroValleyWin.feedPcm16(pause200.data(), pause200.size());
            LocalAsrDecodeTask preCutInterim;
            EXPECT_TRUE(zeroValleyWin.tryPopNextTask(preCutInterim) && !preCutInterim.isFinal);
            EXPECT_TRUE(zeroValleyWin.recordInterimResult(
                preCutInterim.utteranceId, preCutInterim.totalVoicedAtSnap, preCutInterim.trailingSilenceFrames,
                "Twenty point two seconds already decoded cleanly.", preCutInterim.totalFramesAtSnap));

            // Speaker resumes after the 200ms breath pause (>= 20s softSlideFrames) -> `[0 .. bestCut]`
            // has ZERO new voiced frames, so valley cut reuses `cachedInterimText_` with 0 WAV bytes!
            auto sp400 = makeSineSpeechPcm16(400, 0.28f);
            zeroValleyWin.feedPcm16(sp400.data(), sp400.size());
            LocalAsrDecodeTask zeroValleyFinal;
            EXPECT_TRUE(zeroValleyWin.tryPopNextTask(zeroValleyFinal));
            EXPECT_TRUE(zeroValleyFinal.isFinal && zeroValleyFinal.reuseCachedTranscript);
            EXPECT_TRUE(zeroValleyFinal.pcm16Mono.empty());
            EXPECT_EQ(zeroValleyFinal.cachedFinalTranscript,
                      std::string("Twenty point two seconds already decoded cleanly."));
        }

        // D) buildAsrContinuationPrompt: 12s freshness expiry + open-turn self-echo exclusion
        {
            CaptionReconciler asrPromptRec;
            asrPromptRec.commitRealtimeFinal("Stale sentence from twenty seconds ago.", 1000, false);
            // At nowMs = 21000 (20s later > 12s maxAgeMs), stale sentence MUST be expired!
            EXPECT_TRUE(asrPromptRec.buildAsrContinuationPrompt(180, 0, 21000).empty());

            // Fresh pre-turn finalized utterance at t = 22000, followed by open multi-sentence turn at t = 24000
            asrPromptRec.commitRealtimeFinal("Fresh pre-turn intro.", 22000, false);
            std::vector<RealtimeSegmentAction> pActs;
            asrPromptRec.applyTurnUpdate(
                CaptionTurnUpdate{
                    7,
                    "Turn sentence one.",
                    "Turn sentence one. Turn sentence two. Active tail words",
                    false },
                24000, false, pActs);
            // Must return ONLY prior finalized turn and exclude ALL rows belonging to open turn 7!
            EXPECT_EQ(asrPromptRec.buildAsrContinuationPrompt(180, 0, 24500),
                      std::string("Fresh pre-turn intro."));
            // Tight custom maxAgeMs = 1000ms expires t = 22000 at nowMs = 24500
            EXPECT_TRUE(asrPromptRec.buildAsrContinuationPrompt(180, 0, 24500, 1000ULL).empty());
        }

        // E) updateSegmentTranslation backfill partial streaming + final-job draft hold + target-language switch backfill
        {
            CaptionReconciler bfRec;
            auto s1 = bfRec.commitRealtimeFinal("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82", 1000, true);
            bfRec.clearSegmentTranslationAndFinish(s1[0].segId); // sameLanguage == true under Chinese!
            auto s2 = bfRec.commitRealtimeFinal("Hello world.", 2000, false); // finalized in OriginalOnly (!streaming, empty trans)

            // Finalized backfill segment (`!streaming && translation.empty()`) MUST display streaming partials live
            // AND remain `streaming == true` until `onFinished` (`isStreamingPartial = false`)!
            EXPECT_TRUE(!bfRec.segments()[1].streaming);
            EXPECT_TRUE(bfRec.updateSegmentTranslation(
                s2[0].segId, "\xE4\xBD\xA0\xE5\xA5\xBD", /*isFinalTranslation=*/true, 2100,
                /*allowShorterReplacement=*/false, /*isStreamingPartial=*/true));
            EXPECT_EQ(bfRec.segments()[1].translation, std::string("\xE4\xBD\xA0\xE5\xA5\xBD"));
            EXPECT_TRUE(bfRec.segments()[1].streaming);

            // While `s2` already has non-empty translation ("你好"), a divergent final-job partial ("世界")
            // MUST hold "你好" steady and keep `streaming == true` until `onFinished` applies atomically!
            EXPECT_TRUE(!bfRec.updateSegmentTranslation(
                s2[0].segId, "\xE4\xB8\x96\xE7\x95\x8C", /*isFinalTranslation=*/true, 2150,
                /*allowShorterReplacement=*/false, /*isStreamingPartial=*/true));
            EXPECT_EQ(bfRec.segments()[1].translation, std::string("\xE4\xBD\xA0\xE5\xA5\xBD"));
            EXPECT_TRUE(bfRec.segments()[1].streaming);

            EXPECT_TRUE(bfRec.updateSegmentTranslation(
                s2[0].segId, "\xE4\xB8\x96\xE7\x95\x8C\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82", /*isFinalTranslation=*/true, 2200,
                /*allowShorterReplacement=*/true, /*isStreamingPartial=*/false));
            EXPECT_EQ(bfRec.segments()[1].translation, std::string("\xE4\xB8\x96\xE7\x95\x8C\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82"));
            EXPECT_TRUE(!bfRec.segments()[1].streaming);

            // Switching targetLanguage (e.g. Chinese -> Japanese) MUST re-queue BOTH old `sameLanguage == true`
            // rows (`s1`) AND already-translated rows (`s2`), while purging old Chinese `=> 世界你好。` from `<ctx>`!
            auto reActs = bfRec.prepareTargetLanguageRetranslate(6, /*markStreaming=*/true);
            EXPECT_EQ(reActs.size(), static_cast<size_t>(2));
            if (reActs.size() == 2) {
                EXPECT_EQ(reActs[0].segId, s1[0].segId);
                EXPECT_EQ(reActs[1].segId, s2[0].segId);
                EXPECT_TRUE(reActs[1].priorContext.find("=>") == std::string::npos);
            }
            EXPECT_TRUE(!bfRec.segments()[0].sameLanguage && bfRec.segments()[0].translation.empty());
            EXPECT_TRUE(bfRec.segments()[1].translation.empty() && bfRec.segments()[1].streaming);
        }

        // F) Short 1-3 token `prevOrig` delta-continuation safety (1-char CJK, 2-char CJK character skip,
        //    and short spaced-word space-stripped prefix collisions like "In a" + "in all cases")
        {
            // 1-char CJK active prefix ("在") + disjoint delta ("亡灵节的时候") must NEVER erase "在"!
            const auto cjk1 = reconcileExtendedSentenceTurn(
                "\xE5\x9C\xA8", "", ParsedCaptionTurn{ "\xE4\xBA\xA1\xE7\x81\xB5\xE8\x8A\x82\xE7\x9A\x84\xE6\x97\xB6\xE5\x80\x99", "", true, false }, true);
            EXPECT_EQ(cjk1.original, std::string("\xE5\x9C\xA8\xE4\xBA\xA1\xE7\x81\xB5\xE8\x8A\x82\xE7\x9A\x84\xE6\x97\xB6\xE5\x80\x99"));

            // 2-char CJK active prefix ("我们") + delta starting with same 1st char ("我觉得效果很好。") must append!
            const auto cjk2a = reconcileExtendedSentenceTurn(
                "\xE6\x88\x91\xE4\xBB\xAC", "",
                ParsedCaptionTurn{ "\xE6\x88\x91\xE8\xA7\x89\xE5\xBE\x97\xE6\x95\x88\xE6\x9E\x9C\xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82", "", true, false }, true);
            EXPECT_EQ(cjk2a.original, std::string("\xE6\x88\x91\xE4\xBB\xAC\xE6\x88\x91\xE8\xA7\x89\xE5\xBE\x97\xE6\x95\x88\xE6\x9E\x9C\xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82"));

            // 2-char CJK ("今天") + delta ("今年冬天很冷。") where 2nd char "天" appears later in "冬天" must append!
            const auto cjk2b = reconcileExtendedSentenceTurn(
                "\xE4\xBB\x8A\xE5\xA4\xA9", "",
                ParsedCaptionTurn{ "\xE4\xBB\x8A\xE5\xB9\xB4\xE5\x86\xAC\xE5\xA4\xA9\xE5\xBE\x88\xE5\x86\xB7\xE3\x80\x82", "", true, false }, true);
            EXPECT_EQ(cjk2b.original, std::string("\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xBB\x8A\xE5\xB9\xB4\xE5\x86\xAC\xE5\xA4\xA9\xE5\xBE\x88\xE5\x86\xB7\xE3\x80\x82"));

            // 3-char CJK ("今天在") + delta ("今天看在眼里。") must append, never skip "看"!
            const auto cjk3 = reconcileExtendedSentenceTurn(
                "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x9C\xA8", "",
                ParsedCaptionTurn{ "\xE4\xBB\x8A\xE5\xA4\xA9\xE7\x9C\x8B\xE5\x9C\xA8\xE7\x9C\xBC\xE9\x87\x8C\xE3\x80\x82", "", true, false }, true);
            EXPECT_EQ(cjk3.original, std::string("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x9C\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE7\x9C\x8B\xE5\x9C\xA8\xE7\x9C\xBC\xE9\x87\x8C\xE3\x80\x82"));

            // Short English space-stripped prefix collisions ("In a" vs "in all cases", "In the" vs "in this part")
            EXPECT_EQ(joinOverlapDedupedTranscript("In a", "in all cases"), std::string("In a in all cases"));
            const auto enShort1 = reconcileExtendedSentenceTurn(
                "In a", "", ParsedCaptionTurn{ "in all cases", "", true, false }, true);
            EXPECT_EQ(enShort1.original, std::string("In a in all cases"));
            const auto enShort2 = reconcileExtendedSentenceTurn(
                "In the", "", ParsedCaptionTurn{ "in this second part", "", true, false }, true);
            EXPECT_EQ(enShort2.original, std::string("In the in this second part"));
        }

        // G) Cross-utterance chunk coalescing guard: never merge a brand-new utterance onto a pause-ended one
        {
            SpeechAudioChunk u1Done;
            u1Done.pcm16Mono = makeSineSpeechPcm16(900, 0.25f);
            u1Done.isContinuation = true;
            u1Done.endedWithFullPause = true;
            SpeechAudioChunk u2New;
            u2New.pcm16Mono = makeSineSpeechPcm16(900, 0.25f);
            u2New.isContinuation = false;
            u2New.endedWithFullPause = false;
            EXPECT_TRUE(!CaptionFallbackPipeline::coalesceQueuedAudioChunk(u1Done, std::move(u2New)));
        }

        // H) Pure model-driven line breaks (`\n`) + LocalSpeechAudioWindow micro-pause non-double-fire
        {
            // Model-emitted `\n` breaks create separate rows without language-specific text heuristics
            CaptionReconciler rec;
            std::vector<RealtimeSegmentAction> acts;
            const std::string line1 =
                "\xE6\x88\x91\xE8\xAF\xB4\xE4\xBD\xA0\xE5\x91\x8A\xE8\xAF\x89\xE6\x88\x91\xE8\xBF\x99\xE6\x98\xAF\xE4\xBB\x80\xE4\xB9\x88\xE5\x9C\xB0\xE6\x96\xB9\xEF\xBC\x9F";
            const std::string line2 =
                "\xE4\xBB\x96\xE5\xBD\x93\xE7\x84\xB6\xE4\xBB\x96\xE4\xBC\x9A\xE9\x97\xAE\xE6\x88\x91\xEF\xBC\x8C"
                "\xE5\xBE\x88\xE6\x98\x8E\xE6\x98\xBE\xE8\xBF\x99\xE6\x98\xAF\xE5\x9C\xA8\xE9\xA3\x9E\xE6\x9C\xBA\xE7\xAB\x99\xE6\x8B\x8D\xE7\x9A\x84\xE7\x85\xA7\xE7\x89\x87\xEF\xBC\x8C";
            rec.applyTurnUpdate(CaptionTurnUpdate{ 6, line1 + "\n" + line2, line1 + "\n" + line2, true }, 1000, false, acts);
            EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
            EXPECT_EQ(rec.segments()[0].original, line1);
            EXPECT_EQ(rec.segments()[1].original, line2);
            // Exact whole-row reconnect replay is cleanly suppressed
            rec.applyTurnUpdate(CaptionTurnUpdate{ 7, line2, line2, true }, 1500, false, acts);
            EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));

            // LocalSpeechAudioWindow micro-pause must NOT double-fire 80 ms after a snapshot,
            // and must fire at most ONCE per trailing-silence settle pause!
            LocalSpeechAudioWindow mpWin;
            auto sp700 = makeSineSpeechPcm16(700, 0.30f);
            mpWin.feedPcm16(sp700.data(), sp700.size());
            LocalAsrDecodeTask t1;
            EXPECT_TRUE(mpWin.tryPopNextTask(t1) && !t1.isFinal);
            // 80 ms silence (< 120 ms tail settle) must NOT double-fire!
            std::vector<int16_t> sil80((kCaptionSampleRate * 80) / 1000, 0);
            mpWin.feedPcm16(sil80.data(), sil80.size());
            EXPECT_TRUE(!mpWin.hasPendingWork());
            // Another 60 ms silence (total 140 ms >= 120 ms) triggers exactly ONE tail-settle snap!
            std::vector<int16_t> sil60((kCaptionSampleRate * 60) / 1000, 0);
            mpWin.feedPcm16(sil60.data(), sil60.size());
            LocalAsrDecodeTask t2;
            EXPECT_TRUE(mpWin.tryPopNextTask(t2) && !t2.isFinal);
            // Staying silent another 40 ms (or 20 ms voice blip + 40 ms silence) must NOT re-fire immediately!
            std::vector<int16_t> sil40((kCaptionSampleRate * 40) / 1000, 0);
            mpWin.feedPcm16(sil40.data(), sil40.size());
            EXPECT_TRUE(!mpWin.hasPendingWork());
        }

        // I) Dual-language (`Bilingual`) same-language stability (zero thin/thick blinking, zero translation actions)
        //    and 0ms instant resumption on language switch or mid-sentence code-switch across all target languages
        {
            // 1. Target-language script & lexical detection across Chinese (Hans/Hant), English, and Latin languages
            EXPECT_TRUE(captionTextAlreadyPureTargetLang("Hello everyone, let's check how this works.", "English"));
            EXPECT_TRUE(captionTextAlreadyPureTargetLang("Thank you!", "English"));
            EXPECT_TRUE(!captionTextAlreadyPureTargetLang("Hola amigos, vamos a ver esto.", "English"));
            EXPECT_TRUE(!captionTextAlreadyPureTargetLang("Bonjour tout le monde, comment allez-vous?", "English"));
            EXPECT_TRUE(!captionTextAlreadyPureTargetLang("Hallo zusammen, wir schauen uns das heute an.", "English"));
            EXPECT_TRUE(!captionTextAlreadyPureTargetLang("Hello amigos, vamos a ver this.", "English"));
            EXPECT_TRUE(captionTextAlreadyPureTargetLang("\xC2\xBF""C\xC3\xB3mo est\xC3\xA1n todos hoy?", "Spanish"));
            EXPECT_TRUE(captionTextAlreadyPureTargetLang("Bonjour \xC3\xA0 tous, c'est tr\xC3\xA8s bien.", "French"));
            EXPECT_TRUE(captionTextAlreadyPureTargetLang("Wir m\xC3\xBCssen das heute f\xC3\xBCr alle pr\xC3\xBC" "fen.", "German"));
            EXPECT_TRUE(captionTextAlreadyPureTargetLang("Merhaba arkada\xC5\x9Flar, bug\xC3\xBCn \xC3\xA7ok g\xC3\xBCzel.", "Turkish"));
            // Traditional Chinese target skips Traditional text, but translates Simplified text ("这/们/个")
            EXPECT_TRUE(captionTextAlreadyPureTargetLang("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\xA3\xE7\x9C\x9F\xE4\xB8\x8D\xE9\x8C\xAF\xE3\x80\x82", "Traditional Chinese"));
            EXPECT_TRUE(!captionTextAlreadyPureTargetLang("\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE7\x94\xA8\xE8\xBF\x99\xE4\xB8\xAA\xE6\xB5\x8B\xE8\xAF\x95\xE3\x80\x82", "Traditional Chinese"));

            // 2. Bilingual same-language turn streaming (Chinese & English): `origIsPrimary` stays TRUE (thick font)
            //    on EVERY interim, pause, and final frame with ZERO translation actions, then resumes INSTANTLY
            //    when the speaker switches to a foreign language or code-switches mid-sentence!
            {
                CaptionReconciler biRec;
                bool streamSame = false;
                std::vector<RealtimeSegmentAction> acts;

                auto stepFrame = [&](uint64_t turnId, const std::string& text, const std::string& langCode,
                                     bool isFinal, bool paused, uint64_t tsMs, const std::string& targetLang) {
                    const bool isSame = evaluateCaptionTurnSameLanguage(langCode, targetLang, text, isFinal, streamSame);
                    CaptionTurnUpdate u;
                    u.turnId = turnId;
                    if (isFinal) u.stablePrefix = text;
                    u.fullText = text;
                    u.isFinal = isFinal;
                    u.atomicTurnRow = true;
                    u.detectedLanguageCode = langCode;
                    u.speakerPaused = paused;
                    biRec.applyTurnUpdate(u, tsMs, /*expectTranslation=*/!isSame, acts, {}, /*confirmedSameLanguage=*/isSame);
                    return isSame;
                };

                // Turn 1: Chinese speech while target is Simplified Chinese (even with empty interim languageCode!)
                EXPECT_TRUE(stepFrame(1, "\xE4\xBB\x8A\xE5\xA4\xA9", "", false, false, 1000, "Simplified Chinese"));
                EXPECT_TRUE(acts.empty());
                EXPECT_TRUE(biRec.segments().back().sameLanguage);
                EXPECT_TRUE(ui::resolveCaptionSegmentDisplayLines(
                    CaptionDisplayMode::Bilingual, biRec.segments().back(), biRec.segments().back().original, "").origIsPrimary);

                EXPECT_TRUE(stepFrame(1, "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE6\xB5\x8B\xE8\xAF\x95", "", false, true, 1300, "Simplified Chinese"));
                EXPECT_TRUE(acts.empty());
                EXPECT_TRUE(biRec.segments().back().sameLanguage);
                EXPECT_TRUE(ui::resolveCaptionSegmentDisplayLines(
                    CaptionDisplayMode::Bilingual, biRec.segments().back(), biRec.segments().back().original, "").origIsPrimary);

                EXPECT_TRUE(stepFrame(1, "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE6\xB5\x8B\xE8\xAF\x95\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xE3\x80\x82", "zh", true, false, 1600, "Simplified Chinese"));
                EXPECT_TRUE(acts.empty());
                EXPECT_TRUE(biRec.segments().back().sameLanguage && !biRec.segments().back().streaming);
                EXPECT_TRUE(ui::resolveCaptionSegmentDisplayLines(
                    CaptionDisplayMode::Bilingual, biRec.segments().back(), biRec.segments().back().original, "").origIsPrimary);

                // Turn 2: Speaker switches to English -> MUST resume translation INSTANTLY on Frame 1!
                EXPECT_TRUE(!stepFrame(2, "Now let's switch", "", false, false, 2000, "Simplified Chinese"));
                EXPECT_EQ(acts.size(), static_cast<size_t>(1));
                EXPECT_TRUE(!acts[0].cancelOnly && !biRec.segments().back().sameLanguage);
                EXPECT_TRUE(!ui::resolveCaptionSegmentDisplayLines(
                    CaptionDisplayMode::Bilingual, biRec.segments().back(), biRec.segments().back().original, "").origIsPrimary);
                EXPECT_TRUE(!stepFrame(2, "Now let's switch to English.", "en", true, false, 2500, "Simplified Chinese"));
                EXPECT_EQ(acts.size(), static_cast<size_t>(1));
                EXPECT_TRUE(acts[0].isFinal && !acts[0].cancelOnly);

                // Turn 3: Mid-sentence code-switch ("这个" -> "这个 feature in Python is awesome")
                //         Frame 1 is same-language (0 actions); Frame 2 immediately clears sameLanguage & sets forceSpeculative!
                EXPECT_TRUE(stepFrame(3, "\xE8\xBF\x99\xE4\xB8\xAA", "", false, false, 3000, "Simplified Chinese"));
                EXPECT_TRUE(acts.empty() && biRec.segments().back().sameLanguage);
                EXPECT_TRUE(!stepFrame(3, "\xE8\xBF\x99\xE4\xB8\xAA feature in Python is awesome", "", false, false, 3300, "Simplified Chinese"));
                EXPECT_EQ(acts.size(), static_cast<size_t>(1));
                EXPECT_TRUE(!acts[0].cancelOnly && acts[0].forceSpeculative && !biRec.segments().back().sameLanguage);

                // English target continuity across a short 2-word noun turn ("Neural architecture.") + instant Spanish switch ("Hola")
                bool enStreamSame = false;
                EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "English", "Welcome back to the live session.", true, enStreamSame));
                EXPECT_TRUE(enStreamSame);
                EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "English", "Neural", false, enStreamSame));
                EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "English", "Neural architecture.", true, enStreamSame));
                EXPECT_TRUE(enStreamSame);
                // Instant break on Spanish / Chinese / API-tagged Japanese!
                EXPECT_TRUE(!evaluateCaptionTurnSameLanguage("", "English", "Hola", false, enStreamSame));
                EXPECT_TRUE(!enStreamSame);
                enStreamSame = true;
                EXPECT_TRUE(!evaluateCaptionTurnSameLanguage("ja", "Simplified Chinese", "\xE5\x85\x88\xE7\x94\x9F", false, enStreamSame));
                EXPECT_TRUE(!enStreamSame);

                // 3. Same-language pause-split fragment continuation & multi-sentence splitting without Stage-2 LLM:
                //    ("您将对我下达" -> "确保这一议题" -> "得到通过。我要黑幕，我要举报。可是我跟谁举报？")
                CaptionReconciler pauseRec;
                bool zhSame = false;
                auto feedZhTurn = [&](uint64_t tid, const std::string& txt, bool fin, uint64_t ts, const std::string& lang = "zh") {
                    const bool s = evaluateCaptionTurnSameLanguage(lang, "Simplified Chinese", txt, fin, zhSame);
                    CaptionTurnUpdate u;
                    u.turnId = tid;
                    if (fin) u.stablePrefix = txt;
                    u.fullText = txt;
                    u.isFinal = fin;
                    u.atomicTurnRow = true;
                    u.detectedLanguageCode = lang;
                    pauseRec.applyTurnUpdate(u, ts, !s, acts, {}, s);
                    return s;
                };

                // Turn 1: Unpunctuated mid-sentence fragment
                EXPECT_TRUE(feedZhTurn(10, "\xE6\x82\xA8\xE5\xB0\x86\xE5\xAF\xB9\xE6\x88\x91\xE4\xB8\x8B\xE8\xBE\xBE", true, 1000));
                EXPECT_TRUE(acts.empty() && pauseRec.segments().size() == 1u);
                const uint64_t mergedRowId = pauseRec.segments()[0].id;

                // Exact reconnect replay within 2.5s must dedup (NOT double onto `mergedRowId`!)
                EXPECT_TRUE(feedZhTurn(11, "\xE6\x82\xA8\xE5\xB0\x86\xE5\xAF\xB9\xE6\x88\x91\xE4\xB8\x8B\xE8\xBE\xBE", true, 1300));
                EXPECT_EQ(pauseRec.segments().size(), static_cast<size_t>(1));
                EXPECT_EQ(pauseRec.segments()[0].original, std::string("\xE6\x82\xA8\xE5\xB0\x86\xE5\xAF\xB9\xE6\x88\x91\xE4\xB8\x8B\xE8\xBE\xBE"));

                // Turn 2: Second unpunctuated fragment 800ms later extends `mergedRowId` in-place!
                EXPECT_TRUE(feedZhTurn(12, "\xE7\xA1\xAE\xE4\xBF\x9D\xE8\xBF\x99\xE4\xB8\x80\xE8\xAE\xAE\xE9\xA2\x98", false, 1800));
                EXPECT_TRUE(acts.empty() && pauseRec.segments().size() == 1u);
                EXPECT_EQ(pauseRec.segments()[0].id, mergedRowId);
                // Empty retraction restores prior finalized prefix intact without losing `mergedRowId`
                CaptionTurnUpdate emptyFin{ 12, "", "", true, false, "", true, "zh" };
                pauseRec.applyTurnUpdate(emptyFin, 1900, false, acts, {}, true);
                EXPECT_EQ(pauseRec.segments()[0].original, std::string("\xE6\x82\xA8\xE5\xB0\x86\xE5\xAF\xB9\xE6\x88\x91\xE4\xB8\x8B\xE8\xBE\xBE"));
                EXPECT_TRUE(!pauseRec.segments()[0].streaming);

                EXPECT_TRUE(feedZhTurn(13, "\xE7\xA1\xAE\xE4\xBF\x9D\xE8\xBF\x99\xE4\xB8\x80\xE8\xAE\xAE\xE9\xA2\x98", true, 2100));
                EXPECT_EQ(pauseRec.segments().size(), static_cast<size_t>(1));
                EXPECT_EQ(pauseRec.segments()[0].id, mergedRowId);
                EXPECT_EQ(pauseRec.segments()[0].original,
                          std::string("\xE6\x82\xA8\xE5\xB0\x86\xE5\xAF\xB9\xE6\x88\x91\xE4\xB8\x8B\xE8\xBE\xBE\xE7\xA1\xAE\xE4\xBF\x9D\xE8\xBF\x99\xE4\xB8\x80\xE8\xAE\xAE\xE9\xA2\x98"));

                // Turn 3: Completing clause + two more complete sentences splits cleanly into 3 rows!
                EXPECT_TRUE(feedZhTurn(14,
                    "\xE5\xBE\x97\xE5\x88\xB0\xE9\x80\x9A\xE8\xBF\x87\xE3\x80\x82"
                    "\xE6\x88\x91\xE8\xA6\x81\xE4\xB8\xBE\xE6\x8A\xA5\xE5\xA5\xB3\xE7\x9A\x87\xE9\x99\x9B\xE4\xB8\x8B\xE3\x80\x82"
                    "\xE5\x8F\xAF\xE6\x98\xAF\xE6\x88\x91\xE8\xB7\x9F\xE8\xB0\x81\xE4\xB8\xBE\xE6\x8A\xA5\xEF\xBC\x9F",
                    true, 2800));
                EXPECT_TRUE(acts.empty());
                EXPECT_EQ(pauseRec.segments().size(), static_cast<size_t>(3));
                EXPECT_EQ(pauseRec.segments()[0].id, mergedRowId);
                EXPECT_EQ(pauseRec.segments()[0].original,
                          std::string("\xE6\x82\xA8\xE5\xB0\x86\xE5\xAF\xB9\xE6\x88\x91\xE4\xB8\x8B\xE8\xBE\xBE\xE7\xA1\xAE\xE4\xBF\x9D\xE8\xBF\x99\xE4\xB8\x80\xE8\xAE\xAE\xE9\xA2\x98\xE5\xBE\x97\xE5\x88\xB0\xE9\x80\x9A\xE8\xBF\x87\xE3\x80\x82"));
                EXPECT_EQ(pauseRec.segments()[1].original,
                          std::string("\xE6\x88\x91\xE8\xA6\x81\xE4\xB8\xBE\xE6\x8A\xA5\xE5\xA5\xB3\xE7\x9A\x87\xE9\x99\x9B\xE4\xB8\x8B\xE3\x80\x82"));
                EXPECT_EQ(pauseRec.segments()[2].original,
                          std::string("\xE5\x8F\xAF\xE6\x98\xAF\xE6\x88\x91\xE8\xB7\x9F\xE8\xB0\x81\xE4\xB8\xBE\xE6\x8A\xA5\xEF\xBC\x9F"));

                // Turn 4: Unpunctuated Chinese row followed by English turn MUST NOT merge; English translates immediately!
                EXPECT_TRUE(feedZhTurn(15, "\xE6\x8E\xA5\xE4\xB8\x8B\xE6\x9D\xA5\xE7\x9C\x8B", true, 3200));
                EXPECT_EQ(pauseRec.segments().size(), static_cast<size_t>(4));
                EXPECT_TRUE(!feedZhTurn(16, "Switching to English immediately.", true, 3600, "en"));
                EXPECT_EQ(pauseRec.segments().size(), static_cast<size_t>(5));
                EXPECT_EQ(acts.size(), static_cast<size_t>(1));
                EXPECT_TRUE(acts[0].isFinal && !acts[0].cancelOnly);

                // 4. Unaccented short conversational Español ("Vale", "Bueno") breaks English/Chinese streamSameLang at 0ms
                bool mixSame = true;
                EXPECT_TRUE(!evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "Vale", false, mixSame));
                EXPECT_TRUE(!mixSame);
                mixSame = true;
                EXPECT_TRUE(!evaluateCaptionTurnSameLanguage("", "English", "Vale", false, mixSame));
                EXPECT_TRUE(!mixSame);
                mixSame = true;
                EXPECT_TRUE(!evaluateCaptionTurnSameLanguage("", "English", "Bueno", false, mixSame));
                EXPECT_TRUE(!mixSame);

                // 4b. Chinese with multiple embedded Title-Case product/brand proper nouns ("Windows 98",
                //     "Windows XP", "Windows Vista", "Microsoft IME") & isolated loanword ("bug") stays
                //     pureTargetLang = true (ZERO BOLD<->UNBOLD blinking), while real English prose code-switching
                //     still returns false and translates!
                EXPECT_TRUE(captionTextAlreadyPureTargetLang(
                    "\xE6\x88\x91\xE4\xBB\xAC\xE9\xA6\x96\xE5\x85\x88\xE5\xB0\x86\xE7\x9B\xAE\xE5\x85\x89\xE6\x94\xBE\xE5\x9C\xA8\xE4\xBA\x86 Windows 98 \xE4\xB8\x8A, \xE7\x8E\xB0\xE6\x9C\x89\xE8\xB5\x84\xE6\x96\x99\xE6\x98\xBE\xE7\xA4\xBA, Windows 98 \xE4\xB8\xAD\xE6\x96\x87\xE7\x89\x88\xE9\xA6\x96\xE6\xAC\xA1\xE5\x86\x85\xE7\xBD\xAE\xE4\xBA\x86\xE5\xBE\xAE\xE8\xBD\xAF\xE6\x8B\xBC\xE9\x9F\xB3\xE3\x80\x82",
                    "Simplified Chinese"));
                EXPECT_TRUE(captionTextAlreadyPureTargetLang(
                    "\xE7\xBB\x8F\xE8\xBF\x87\xE8\xAF\x95\xE9\xAA\x8C, \xE5\x9C\xA8 Win 98 \xE5\x86\x85\xE5\xB9\xB6\xE6\xB2\xA1\xE6\x9C\x89\xE5\x8F\x91\xE7\x8E\xB0\xE8\xBF\x99\xE4\xB8\xAA\xE5\x9B\xBE\xE6\xA0\x87\xE7\x9A\x84\xE8\xB8\xAA\xE8\xBF\xB9, \xE4\xBA\x8E\xE6\x98\xAF\xE6\x88\x91\xE4\xBB\xAC\xE7\xBB\xA7\xE7\xBB\xAD\xE5\xB0\x9D\xE8\xAF\x95\xE4\xBA\x86\xE5\xAE\x83\xE7\x9A\x84\xE4\xB8\x8B\xE4\xB8\x80\xE4\xBB\xA3 Windows XP\xE3\x80\x82",
                    "Simplified Chinese"));
                EXPECT_TRUE(captionTextAlreadyPureTargetLang(
                    "\xE9\xA1\xBA\xE7\x9D\x80\xE6\x97\xB6\xE9\x97\xB4\xE7\xBA\xBF\xE5\x86\x8D\xE5\xBE\x80\xE5\x90\x8E\xE6\x8E\xA8, \xE8\xBD\xAE\xE5\x88\xB0\xE4\xBA\x86 Windows Vista\xE3\x80\x82Vista \xE7\x95\x8C\xE9\x9D\xA2\xE9\x83\xBD\xE5\xBC\x80\xE5\xA7\x8B\xE8\xB5\xB0\xE7\x8E\xBB\xE7\x92\x83\xE9\xA3\x8E\xE6\xA0\xBC\xE4\xBA\x86\xE3\x80\x82",
                    "Simplified Chinese"));
                EXPECT_TRUE(captionTextAlreadyPureTargetLang(
                    "\xE5\x9C\xA8\xE7\xB3\xBB\xE7\xBB\x9F\xE4\xB8\x80\xE4\xB8\xAA\xE5\x90\x8D\xE5\x8F\xAB Microsoft IME \xE7\x9A\x84\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95\xE7\xBB\x84\xE4\xBB\xB6\xE9\x87\x8C\xE3\x80\x82",
                    "Simplified Chinese"));
                EXPECT_TRUE(captionTextAlreadyPureTargetLang(
                    "\xE8\x87\xB3\xE5\xB0\x91\xE4\xB8\x8D\xE7\x94\xA8\xE6\x80\x80\xE7\x96\x91\xE8\x87\xAA\xE5\xB7\xB1\xE6\x98\xAF\xE4\xB8\x8D\xE6\x98\xAF\xE9\x81\x87\xE5\x88\xB0\xE4\xBB\x80\xE4\xB9\x88 bug \xE4\xBA\x86\xE3\x80\x82",
                    "Simplified Chinese"));
                EXPECT_TRUE(!captionTextAlreadyPureTargetLang("Hello World \xE4\xBD\xA0\xE5\xA5\xBD", "Simplified Chinese"));
                EXPECT_TRUE(!captionTextAlreadyPureTargetLang("Good Morning Everyone \xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD", "Simplified Chinese"));
                EXPECT_TRUE(!captionTextAlreadyPureTargetLang("\xE8\xBF\x99\xE4\xB8\xAA feature in Python is awesome", "Simplified Chinese"));
                // Short CJK+acronym clauses ("CCD 和", "CCD 和 IOD") and in-stream alphanumeric model codes
                // ("5950X" interim) stay bold/sameLanguage, while regular English words ("Hello", "Yes") break immediately!
                {
                    bool stZh = true;
                    EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "CCD \xE5\x92\x8C", false, stZh));
                    EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "CCD \xE5\x92\x8C IOD", false, stZh));
                    EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "imageres.dll \xE7\x9A\x84\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95\xE7\xBB\x84", false, stZh));
                    EXPECT_TRUE(!evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "\xE8\xBF\x99\xE4\xB8\xAA small window \xE5\xBE\x88\xE5\xA5\x87\xE6\x80\xAA", false, stZh));
                    stZh = true;
                    EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "5950X", false, stZh));
                    EXPECT_TRUE(!evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "Hello", false, stZh));
                    EXPECT_TRUE(!stZh);
                    stZh = true;
                    EXPECT_TRUE(!evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "Yes", false, stZh));
                    EXPECT_TRUE(!stZh);
                }

                // 4c. Stage-2-confirmed sameLanguage segment MUST NOT blink BOLD -> UNBOLD on subsequent interims!
                {
                    CaptionReconciler noBlinkRec;
                    std::vector<RealtimeSegmentAction> nbActs;
                    CaptionTurnUpdate u1{ 50, "", "\xE8\xBF\x99\xE4\xB8\xAA small window \xE5\xBE\x88\xE5\xA5\x87\xE6\x80\xAA", false, false, "", true, "" };
                    noBlinkRec.applyTurnUpdate(u1, 1000, /*expectTranslation=*/true, nbActs, {}, /*confirmedSameLanguage=*/false);
                    EXPECT_EQ(noBlinkRec.segments().size(), static_cast<size_t>(1));
                    const uint64_t sid = noBlinkRec.segments()[0].id;
                    // Stage-2 confirms sameLanguage -> BOLD
                    noBlinkRec.clearSegmentTranslationAndFinish(sid);
                    EXPECT_TRUE(noBlinkRec.segments()[0].sameLanguage);
                    // Subsequent interim extends text while still uncertain (`expectTranslation=true`):
                    // MUST stay `sameLanguage=true` (BOLD) instead of blinking UNBOLD until Stage-2 replies!
                    CaptionTurnUpdate u2{ 50, "", "\xE8\xBF\x99\xE4\xB8\xAA small window \xE5\xBE\x88\xE5\xA5\x87\xE6\x80\xAA\xE5\xAF\xB9\xE5\x90\xA7", false, false, "", true, "" };
                    noBlinkRec.applyTurnUpdate(u2, 1300, /*expectTranslation=*/true, nbActs, {}, /*confirmedSameLanguage=*/false);
                    EXPECT_TRUE(noBlinkRec.segments()[0].sameLanguage);
                    // If Stage-2 returns a real translation, `updateSegmentTranslation` atomically flips sameLanguage=false!
                    noBlinkRec.updateSegmentTranslation(sid, "\xE8\xBF\x99\xE4\xB8\xAA\xE5\xB0\x8F\xE7\xAA\x97\xE5\x8F\xA3\xE5\xBE\x88\xE5\xA5\x87\xE6\x80\xAA\xE5\xAF\xB9\xE5\x90\xA7", false, 1500);
                    EXPECT_TRUE(!noBlinkRec.segments()[0].sameLanguage);
                }

                // 4d. Same-language pause-split merge joins non-overlapping turns verbatim (zero content-based
                //     character deletion) and speculative interims do NOT spawn phantom rows on tentative "。"+tiny tail!
                {
                    CaptionReconciler mRec;
                    std::vector<RealtimeSegmentAction> mActs;
                    CaptionTurnUpdate t1{ 60, "\xE4\xB8\x8D\xE8\xBF\x87\xE9\x9C\x80\xE8\xA6\x81\xE6\xB3\xA8\xE6\x84\x8F, \xE5\xAE\x83\xE5\xB9\xB6\xE4\xB8\x8D\xE6\x98\xAF\xE4\xB8\x80\xE4\xB8\xAA\xE5\xAE\x8C\xE6\x95\xB4\xE7\x9A\x84\xE6\x90\x9C\xE7\xB4\xA2\xE5\x8A\x9F\xE8\x83\xBD, \xE5\x8F\xAA\xE8\x83\xBD",
                                          "\xE4\xB8\x8D\xE8\xBF\x87\xE9\x9C\x80\xE8\xA6\x81\xE6\xB3\xA8\xE6\x84\x8F, \xE5\xAE\x83\xE5\xB9\xB6\xE4\xB8\x8D\xE6\x98\xAF\xE4\xB8\x80\xE4\xB8\xAA\xE5\xAE\x8C\xE6\x95\xB4\xE7\x9A\x84\xE6\x90\x9C\xE7\xB4\xA2\xE5\x8A\x9F\xE8\x83\xBD, \xE5\x8F\xAA\xE8\x83\xBD",
                                          true, false, "", true, "zh" };
                    mRec.applyTurnUpdate(t1, 1000, false, mActs, {}, true);
                    EXPECT_EQ(mRec.segments().size(), static_cast<size_t>(1));
                    // Authoritative Gemini FINAL for Turn 2 is strictly non-overlapping ("帮我们定位项目。"):
                    // joins verbatim with zero content-based character deletion!
                    CaptionTurnUpdate t2{ 61, "\xE5\xB8\xAE\xE6\x88\x91\xE4\xBB\xAC\xE5\xAE\x9A\xE4\xBD\x8D\xE9\xA1\xB9\xE7\x9B\xAE\xE3\x80\x82",
                                          "\xE5\xB8\xAE\xE6\x88\x91\xE4\xBB\xAC\xE5\xAE\x9A\xE4\xBD\x8D\xE9\xA1\xB9\xE7\x9B\xAE\xE3\x80\x82",
                                          true, false, "", true, "zh" };
                    mRec.applyTurnUpdate(t2, 1600, false, mActs, {}, true);
                    EXPECT_EQ(mRec.segments().size(), static_cast<size_t>(1));
                    EXPECT_EQ(mRec.segments()[0].original,
                              std::string("\xE4\xB8\x8D\xE8\xBF\x87\xE9\x9C\x80\xE8\xA6\x81\xE6\xB3\xA8\xE6\x84\x8F, \xE5\xAE\x83\xE5\xB9\xB6\xE4\xB8\x8D\xE6\x98\xAF\xE4\xB8\x80\xE4\xB8\xAA\xE5\xAE\x8C\xE6\x95\xB4\xE7\x9A\x84\xE6\x90\x9C\xE7\xB4\xA2\xE5\x8A\x9F\xE8\x83\xBD, \xE5\x8F\xAA\xE8\x83\xBD\xE5\xB8\xAE\xE6\x88\x91\xE4\xBB\xAC\xE5\xAE\x9A\xE4\xBD\x8D\xE9\xA1\xB9\xE7\x9B\xAE\xE3\x80\x82"));

                    // Legitimate adjacent boundary characters ("看一下" + "下面...", "我们不能" + "不能放弃。")
                    // MUST be preserved 100% verbatim without content-based overlap stripping!
                    CaptionReconciler vRec;
                    std::vector<RealtimeSegmentAction> vActs;
                    vRec.applyTurnUpdate(CaptionTurnUpdate{ 70, "\xE6\x88\x91\xE4\xBB\xAC\xE5\x85\x88\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B",
                                                            "\xE6\x88\x91\xE4\xBB\xAC\xE5\x85\x88\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B",
                                                            true, false, "", true, "zh" }, 1000, false, vActs, {}, true);
                    vRec.applyTurnUpdate(CaptionTurnUpdate{ 71, "\xE4\xB8\x8B\xE9\x9D\xA2\xE8\xBF\x99\xE4\xB8\xAA\xE4\xBE\x8B\xE5\xAD\x90\xE3\x80\x82",
                                                            "\xE4\xB8\x8B\xE9\x9D\xA2\xE8\xBF\x99\xE4\xB8\xAA\xE4\xBE\x8B\xE5\xAD\x90\xE3\x80\x82",
                                                            true, false, "", true, "zh" }, 1500, false, vActs, {}, true);
                    EXPECT_EQ(vRec.segments().size(), static_cast<size_t>(1));
                    EXPECT_EQ(vRec.segments()[0].original,
                              std::string("\xE6\x88\x91\xE4\xBB\xAC\xE5\x85\x88\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B\xE4\xB8\x8B\xE9\x9D\xA2\xE8\xBF\x99\xE4\xB8\xAA\xE4\xBE\x8B\xE5\xAD\x90\xE3\x80\x82"));
                    vRec.applyTurnUpdate(CaptionTurnUpdate{ 72, "\xE6\x88\x91\xE4\xBB\xAC\xE4\xB8\x8D\xE8\x83\xBD",
                                                            "\xE6\x88\x91\xE4\xBB\xAC\xE4\xB8\x8D\xE8\x83\xBD",
                                                            true, false, "", true, "zh" }, 2000, false, vActs, {}, true);
                    vRec.applyTurnUpdate(CaptionTurnUpdate{ 73, "\xE4\xB8\x8D\xE8\x83\xBD\xE6\x94\xBE\xE5\xBC\x83\xE3\x80\x82",
                                                            "\xE4\xB8\x8D\xE8\x83\xBD\xE6\x94\xBE\xE5\xBC\x83\xE3\x80\x82",
                                                            true, false, "", true, "zh" }, 2500, false, vActs, {}, true);
                    EXPECT_EQ(vRec.segments().size(), static_cast<size_t>(2));
                    EXPECT_EQ(vRec.segments()[1].original,
                              std::string("\xE6\x88\x91\xE4\xBB\xAC\xE4\xB8\x8D\xE8\x83\xBD\xE4\xB8\x8D\xE8\x83\xBD\xE6\x94\xBE\xE5\xBC\x83\xE3\x80\x82"));

                    // Multi-second silence (> 2.0s) starts a fresh segment rather than gluing across missing speech!
                    vRec.applyTurnUpdate(CaptionTurnUpdate{ 74, "\xE6\x98\xAF\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE8\xBF\x99\xE4\xB8\xAA\xE4\xB8\x96\xE7\x95\x8C\xE4\xB8\x8A",
                                                            "\xE6\x98\xAF\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE8\xBF\x99\xE4\xB8\xAA\xE4\xB8\x96\xE7\x95\x8C\xE4\xB8\x8A",
                                                            true, false, "", true, "zh" }, 4000, false, vActs, {}, true);
                    vRec.applyTurnUpdate(CaptionTurnUpdate{ 75, "\xE4\xBD\xA0\xE4\xB8\x80\xE5\xAE\x9A\xE8\x83\xBD\xE6\x89\xBE\xE5\x88\xB0\xE5\xA5\xB9\xE7\x9A\x84\xE3\x80\x82",
                                                            "\xE4\xBD\xA0\xE4\xB8\x80\xE5\xAE\x9A\xE8\x83\xBD\xE6\x89\xBE\xE5\x88\xB0\xE5\xA5\xB9\xE7\x9A\x84\xE3\x80\x82",
                                                            true, false, "", true, "zh" }, 6900, false, vActs, {}, true);
                    EXPECT_EQ(vRec.segments().size(), static_cast<size_t>(4));
                    EXPECT_EQ(vRec.segments()[2].original, std::string("\xE6\x98\xAF\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE8\xBF\x99\xE4\xB8\xAA\xE4\xB8\x96\xE7\x95\x8C\xE4\xB8\x8A"));
                    EXPECT_EQ(vRec.segments()[3].original, std::string("\xE4\xBD\xA0\xE4\xB8\x80\xE5\xAE\x9A\xE8\x83\xBD\xE6\x89\xBE\xE5\x88\xB0\xE5\xA5\xB9\xE7\x9A\x84\xE3\x80\x82"));

                    // Speculative tentative `。` + 3-char tail ("轮到了") stays 1 row (no phantom row / SHRANK flash!)
                    CaptionTurnUpdate t3a{ 62, "", "\xE9\xA1\xBA\xE7\x9D\x80\xE6\x97\xB6\xE9\x97\xB4\xE7\xBA\xBF\xE5\x86\x8D\xE5\xBE\x80\xE5\x90\x8E\xE6\x8E\xA8\xE3\x80\x82\xE8\xBD\xAE\xE5\x88\xB0\xE4\xBA\x86", false, false, "", true, "" };
                    mRec.applyTurnUpdate(t3a, 2200, false, mActs, {}, true);
                    EXPECT_EQ(mRec.segments().size(), static_cast<size_t>(2));
                    // Once tail grows to >= 6 CJK chars, it splits cleanly into its own row!
                    CaptionTurnUpdate t3b{ 62, "", "\xE9\xA1\xBA\xE7\x9D\x80\xE6\x97\xB6\xE9\x97\xB4\xE7\xBA\xBF\xE5\x86\x8D\xE5\xBE\x80\xE5\x90\x8E\xE6\x8E\xA8\xE3\x80\x82\xE8\xBD\xAE\xE5\x88\xB0\xE4\xBA\x86\xE4\xB8\x8B\xE4\xB8\x80\xE4\xB8\xAA\xE7\xB3\xBB\xE7\xBB\x9F", false, false, "", true, "" };
                    mRec.applyTurnUpdate(t3b, 2600, false, mActs, {}, true);
                    EXPECT_EQ(mRec.segments().size(), static_cast<size_t>(3));
                }
            }

            // 5. Transparent boost-only `AdaptiveSpeechLeveler16k`:
            //    - Normal & loud audio (>= -35 dBFS) passes at 100% bit-exact 1.0x raw PCM (zero ducking/pumping),
            //    - Sustained ultra-quiet speech (-50 dBFS distant speaker / 10% in-app slider) lifts > 10x,
            //    - Sudden loud bursts drop back to 1.0x in < 20ms with ZERO digital clipping,
            //    - Never pumps digital silence, 50 Hz mains hum, or brief 60ms ambient clinks during pauses!
            {
                AdaptiveSpeechLeveler16k agc;

                // a) Digital silence & 50 Hz mains hum MUST NOT pump gain above 1.0x
                std::vector<int16_t> sil500((kCaptionSampleRate * 500) / 1000, 0);
                const auto stSil = agc.processInPlace(sil500.data(), sil500.size());
                EXPECT_EQ(stSil.leveledPeak, 0);
                EXPECT_EQ(stSil.voiceRatio, 0.0f);

                std::vector<int16_t> hum500((kCaptionSampleRate * 500) / 1000);
                for (size_t i = 0; i < hum500.size(); ++i) {
                    const float t = static_cast<float>(i) / static_cast<float>(kCaptionSampleRate);
                    hum500[i] = static_cast<int16_t>(std::sin(2.0f * 3.14159265f * 50.0f * t) * 700.0f);
                }
                const auto stHum = agc.processInPlace(hum500.data(), hum500.size());
                EXPECT_EQ(stHum.voiceRatio, 0.0f);
                EXPECT_TRUE(stHum.appliedGain <= 1.05f);

                // b) Normal & loud close-mic narrator (-14 dBFS) stays 100% bit-exact 1.0x raw PCM (zero ducking!)
                auto loudNarrator = makeSineSpeechPcm16(800, 0.50f);
                const auto loudOrig = loudNarrator;
                const auto stLoud1 = agc.processInPlace(loudNarrator.data(), loudNarrator.size());
                EXPECT_TRUE(stLoud1.voiceRatio >= 0.8f);
                EXPECT_EQ(stLoud1.appliedGain, 1.0f);
                EXPECT_TRUE(loudNarrator == loudOrig);
                EXPECT_TRUE(stLoud1.leveledPeak < 30500);

                // c) Hard cut / 40ms micro-gap into sustained quiet -50 dBFS distant speaker (amp 0.008 -> raw RMS ~0.0031)
                std::vector<int16_t> microGap((kCaptionSampleRate * 40) / 1000, 12);
                agc.processInPlace(microGap.data(), microGap.size());

                auto quietEs1 = makeSineSpeechPcm16(200, 0.008f);
                agc.processInPlace(quietEs1.data(), quietEs1.size()); // 140ms sustained quiet speech lock
                auto quietEs2 = makeSineSpeechPcm16(500, 0.008f);
                const auto stEs = agc.processInPlace(quietEs2.data(), quietEs2.size());
                EXPECT_TRUE(stEs.voiceRatio >= 0.8f);
                EXPECT_TRUE(stEs.leveledRms > stEs.rawRms * 10.0f);
                EXPECT_TRUE(stEs.leveledRms >= 0.032f && stEs.leveledRms <= 0.14f);

                // c2) High-crest speech plosive / -20 dBFS transient click (rawPeak=3200 < 6000) during
                //     sustained -50 dBFS quiet speech MUST be peak-limited cleanly without wiping boost state!
                auto quietWithPlosive = makeSineSpeechPcm16(100, 0.008f);
                quietWithPlosive[100] = 3200;
                const auto stPlosive = agc.processInPlace(quietWithPlosive.data(), quietWithPlosive.size());
                EXPECT_TRUE(stPlosive.leveledPeak < 32700);
                auto quietAfterPlosive = makeSineSpeechPcm16(100, 0.008f);
                const auto stAfterPlosive = agc.processInPlace(quietAfterPlosive.data(), quietAfterPlosive.size());
                EXPECT_TRUE(stAfterPlosive.leveledRms > stAfterPlosive.rawRms * 8.0f);

                // d) Loud close-mic narrator suddenly bursts back in at amp 0.42 while gain was ~12x:
                //    lookahead peak ducking + soft-knee tanh limiter MUST prevent clipping on sample 0!
                auto suddenLoud = makeSineSpeechPcm16(300, 0.42f);
                const auto stBurst = agc.processInPlace(suddenLoud.data(), suddenLoud.size());
                EXPECT_TRUE(stBurst.leveledPeak < 32700);
                EXPECT_TRUE(stBurst.appliedGain <= 1.05f);

                // e) Pause transparency: 4s quiet pause with brief 60ms ambient clinks stays strictly 1.0x
                //    bit-exact raw PCM (zero gain pumping and zero post-pause onset attenuation)!
                for (int p = 0; p < 8; ++p) {
                    std::vector<int16_t> gap((kCaptionSampleRate * 440) / 1000, 0);
                    auto clink = makeSineSpeechPcm16(60, 0.018f);
                    const auto clinkOrig = clink;
                    agc.processInPlace(gap.data(), gap.size());
                    const auto stClink = agc.processInPlace(clink.data(), clink.size());
                    EXPECT_EQ(stClink.appliedGain, 1.0f);
                    EXPECT_TRUE(clink == clinkOrig);
                }
                auto nextSp = makeSineSpeechPcm16(200, 0.14f);
                const auto nextOrig = nextSp;
                const auto stNext = agc.processInPlace(nextSp.data(), nextSp.size());
                EXPECT_EQ(stNext.appliedGain, 1.0f);
                EXPECT_TRUE(nextSp == nextOrig);

                // f) Converged-interim FINAL stabilization:
                //    - Restores collapsed interior CJK syllables ("西班牙" -> "西卖") across space variations,
                //    - Blocks cross-script FINAL translation hallucinations ("在巴塞罗那..." -> "Venga, en Barcelona..."),
                //    - Preserves legitimate equal-length & expanding FINAL idiom fixes ("而如蓦然间" -> "耳濡目染间").
                EXPECT_EQ(stabilizeFinalAgainstConvergedInterim(
                              "\xE6\x88\x91\xE6\x9D\xA5\xE8\xA5\xBF\xE7\x8F\xAD\xE7\x89\x99 26 \xE5\xB9\xB4\xE4\xBA\x86, \xE6\x88\x91\xE5\xB1\x9E\xE4\xB8\x80\xE7\x82\xB9\xE4\xBA\x94\xE4\xBB\xA3\xE5\x8D\x8E\xE4\xBE\xA8\xE3\x80\x82",
                              "\xE6\x88\x91\xE6\x9D\xA5\xE8\xA5\xBF\xE5\x8D\x96" "26\xE5\xB9\xB4\xE4\xBA\x86, \xE6\x88\x91\xE7\xAE\x97\xE4\xB8\x80\xE7\x82\xB9\xE4\xBA\x94\xE4\xBB\xA3\xE5\x8D\x8E\xE4\xBE\xA8\xE3\x80\x82",
                              18u),
                          std::string("\xE6\x88\x91\xE6\x9D\xA5\xE8\xA5\xBF\xE7\x8F\xAD\xE7\x89\x99" "26\xE5\xB9\xB4\xE4\xBA\x86, \xE6\x88\x91\xE7\xAE\x97\xE4\xB8\x80\xE7\x82\xB9\xE4\xBA\x94\xE4\xBB\xA3\xE5\x8D\x8E\xE4\xBE\xA8\xE3\x80\x82"));
                EXPECT_EQ(stabilizeFinalAgainstConvergedInterim(
                              "\xE5\x9C\xA8\xE5\xB7\xB4\xE5\xA1\x9E\xE7\xBD\x97\xE9\x82\xA3\xE8\xA1\x97\xE5\xA4\xB4\xE7\x9A\x84\xE8\xBF\x99\xE9\x97\xB4\xE8\x8F\x9C\xE5\xB8\x82\xE5\x9C\xBA\xE9\x87\x8C\xE3\x80\x82",
                              "Venga, en Barcelona calle de esta en el mercado.",
                              10u),
                          std::string("\xE5\x9C\xA8\xE5\xB7\xB4\xE5\xA1\x9E\xE7\xBD\x97\xE9\x82\xA3\xE8\xA1\x97\xE5\xA4\xB4\xE7\x9A\x84\xE8\xBF\x99\xE9\x97\xB4\xE8\x8F\x9C\xE5\xB8\x82\xE5\x9C\xBA\xE9\x87\x8C\xE3\x80\x82"));
                EXPECT_EQ(stabilizeFinalAgainstConvergedInterim(
                              "\xE8\x80\x8C\xE5\xA6\x82\xE8\x93\xA6\xE7\x84\xB6\xE9\x97\xB4, \xE8\x87\xAA\xE5\xB7\xB1\xE4\xB9\x9F\xE6\xB8\x90\xE6\xB8\x90\xE6\x8B\xBF\xE8\xB5\xB7\xE4\xBA\x86\xE9\x94\x85\xE9\x93\xB2\xE3\x80\x82",
                              "\xE8\x80\xB3\xE6\xBF\xA1\xE7\x9B\xAE\xE6\x9F\x93\xE9\x97\xB4, \xE8\x87\xAA\xE5\xB7\xB1\xE4\xB9\x9F\xE6\xB8\x90\xE6\xB8\x90\xE6\x8B\xBF\xE8\xB5\xB7\xE4\xBA\x86\xE9\x94\x85\xE9\x93\xB2\xE3\x80\x82",
                              12u),
                          std::string("\xE8\x80\xB3\xE6\xBF\xA1\xE7\x9B\xAE\xE6\x9F\x93\xE9\x97\xB4, \xE8\x87\xAA\xE5\xB7\xB1\xE4\xB9\x9F\xE6\xB8\x90\xE6\xB8\x90\xE6\x8B\xBF\xE8\xB5\xB7\xE4\xBA\x86\xE9\x94\x85\xE9\x93\xB2\xE3\x80\x82"));
            }
        }
    }
}
