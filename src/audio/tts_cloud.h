#pragma once

#include "common/types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

struct TtsCloudConfig {
    bool enabled = false;       // True when CloudApi (ttsProvider=="cloud") or ExternalLocal (externalTtsMode=="external")
    bool allowEmptyApiKey = false; // True for ExternalLocal / self-hosted TTS servers without bearer auth
    std::string endpoint;       // Resolved endpoint
    std::string model;          // Resolved model (e.g. "gemini-3.8-flash-lite-tts", "gpt-4o-mini-tts", "kokoro", "tts-1")
    std::string apiKey;         // Resolved API key
    std::string voice;          // Resolved voice name (e.g. "Kore", "coral", "af_heart", "alloy")
    std::string accent = "us";  // "us" or "uk"
    double speed = 1.0;         // Speaking speed multiplier (0.5..2.0)
    double pitch = 1.0;         // Voice pitch multiplier (0.5..2.0; Bailian SpeechSynthesizer)
    std::string style;          // Delivery style key ("", "clear", "warm", "calm", "cheerful"; Gemini & OpenAI)

    bool isUsable() const {
        return enabled && !endpoint.empty() && !model.empty() && (allowEmptyApiKey || !apiKey.empty());
    }

    static TtsCloudConfig fromAppConfig(const AppConfig& cfg);
};

struct TtsStreamResult {
    bool ok = false;
    bool fromCache = false;
    bool cancelled = false;
    bool unsupportedLanguage = false;
    uint32_t sampleRate = 24000;
    std::vector<uint8_t> fullPcm;
    std::string error;
    double ttfaMs = 0.0;
    double totalMs = 0.0;
};

// Return false from callback to abort streaming early (e.g. playback cancelled or audio device error).
using TtsPcmChunkCallback = std::function<bool(const uint8_t* pcmData, size_t pcmBytes, uint32_t sampleRate)>;

// Pure codec, cache & protocol helpers (unit-testable without network access).
bool base64Decode(const std::string& b64, std::vector<uint8_t>& outBytes);
std::vector<uint8_t> buildWavFromPcm16Mono(const uint8_t* pcm, size_t pcmBytes, uint32_t sampleRate);
bool parseWavPcm16Mono(const std::vector<uint8_t>& wav,
                       uint32_t& outSampleRate,
                       size_t& outDataOffset,
                       size_t& outDataSize);

std::string computeTtsCacheKeyFromSignature(const std::string& signature);
std::string computeTtsCacheKey(const TtsCloudConfig& cfg,
                               const std::string& text,
                               const std::string& langHint = {});
std::string defaultTtsCacheDirUtf8();
bool tryReadCachedTtsWav(const std::string& cacheDirUtf8,
                         const std::string& cacheKey,
                         std::vector<uint8_t>& outWav);
bool writeCachedTtsWav(const std::string& cacheDirUtf8,
                       const std::string& cacheKey,
                       const std::vector<uint8_t>& wav);

std::string buildGeminiInteractionsTtsUrl(const std::string& endpoint);
std::string buildGeminiInteractionsTtsPayloadJson(const TtsCloudConfig& cfg,
                                                  const std::string& text,
                                                  bool stream,
                                                  const std::string& langHint = {});
std::string buildBailianTtsUrl(const std::string& endpoint, const std::string& model = {});
std::string buildBailianTtsPayloadJson(const TtsCloudConfig& cfg,
                                       const std::string& text,
                                       const std::string& langHint = {});
std::string buildOpenAiTtsUrl(const std::string& endpoint);
bool extractGeminiTtsAudioFromSseLine(const std::string& rawLine,
                                      std::vector<uint8_t>& outAudioBytes,
                                      uint32_t& ioSampleRate,
                                      bool& outIsWavContainer);
bool extractBailianTtsAudioFromSseLine(const std::string& rawLine,
                                       std::vector<uint8_t>& outAudioBytes,
                                       uint32_t& ioSampleRate);

// Streams Cloud Neural TTS audio as 16-bit mono PCM chunks (with automatic disk LRU WAV caching
// and Gemini Interactions -> streamGenerateContent fallback). Thread-safe and cooperatively cancellable.
TtsStreamResult synthesizeCloudTtsStream(const TtsCloudConfig& cfg,
                                         const std::string& text,
                                         TtsPcmChunkCallback onPcmChunk,
                                         const std::atomic<bool>* cancelFlag = nullptr,
                                         const std::string& cacheDirOverrideUtf8 = "",
                                         const std::string& langHint = "");
void resetCloudTtsCapCacheForTests();

} // namespace hoverdict
