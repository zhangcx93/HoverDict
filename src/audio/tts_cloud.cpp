#include "audio/tts_cloud.h"
#include "audio/tts_lang.h"
#include "audio/tts_voices.h"
#include "ai/ai_chat_transport.h"
#include "ai/http_client.h"
#include "ai/model_manager.h"
#include "common/cancel_signal.h"
#include "common/config.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <unordered_set>

namespace hoverdict {

namespace {

using namespace ai_detail;

constexpr size_t kMaxSingleAudioBytes = 16ULL * 1024ULL * 1024ULL;

uint16_t readU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(p[1] << 8);
}

uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t parseSampleRateFromMime(const std::string& mime, uint32_t fallback = 24000) {
    std::string low = toLowerAscii(mime);
    size_t p = low.find("rate=");
    if (p == std::string::npos) return fallback;
    p += 5;
    uint32_t rate = 0;
    while (p < low.size() && low[p] >= '0' && low[p] <= '9') {
        rate = rate * 10u + static_cast<uint32_t>(low[p] - '0');
        ++p;
    }
    return (rate >= 8000u && rate <= 96000u) ? rate : fallback;
}

bool isEnglishAccentApplicable(const std::string& text) {
    const ScriptCounts sc = countScriptsUtf8(text);
    if (sc.cjk > 0 || sc.kana > 0 || sc.hangul > 0 || sc.cyrillic > 0 || sc.arabic > 0 ||
        sc.greek > 0 || sc.unspacedBrahmic > 0 || sc.otherAlpha > 0) {
        return false;
    }
    if (hasTurkishSpecificChars(text)) return false;
    return sc.latin > 0;
}

bool looksLikeRiffWav(const std::vector<uint8_t>& data) {
    return data.size() >= 44 &&
           std::memcmp(data.data(), "RIFF", 4) == 0 &&
           std::memcmp(data.data() + 8, "WAVE", 4) == 0;
}

bool waitCancellableMs(int delayMs, const std::atomic<bool>* cancelFlag) {
    if (delayMs <= 0 || (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
        return !(cancelFlag && cancelFlag->load(std::memory_order_acquire));
    }
    std::mutex mu;
    std::condition_variable cv;
    bool cancelled = false;
    ScopedCancelWatch watch(cancelFlag, [&]() {
        { std::lock_guard<std::mutex> lk(mu); cancelled = true; }
        cv.notify_all();
    });
    std::unique_lock<std::mutex> lk(mu);
    cv.wait_for(lk, std::chrono::milliseconds(delayMs), [&]() {
        return cancelled || (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    });
    return !(cancelled || (cancelFlag && cancelFlag->load(std::memory_order_acquire)));
}

bool isRetryableCloudTtsResponse(const HttpResponse& resp) {
    if (resp.statusCode == 429 || (resp.statusCode >= 500 && resp.statusCode <= 504)) return true;
    if (resp.statusCode == 0 && !resp.error.empty()) {
        const std::string low = toLowerAscii(resp.error);
        return low.find("cancelled") == std::string::npos &&
               (low.find("connection reset") != std::string::npos ||
                low.find("timed out") != std::string::npos ||
                low.find("eof") != std::string::npos);
    }
    return false;
}

std::string buildGeminiGenerateContentTtsPayloadJson(const TtsCloudConfig& cfg, const std::string& text) {
    JsonValue part = JsonValue::object();
    part["text"] = text;
    JsonValue parts = JsonValue::array();
    parts.push_back(std::move(part));

    JsonValue content = JsonValue::object();
    content["role"] = "user";
    content["parts"] = std::move(parts);
    JsonValue contents = JsonValue::array();
    contents.push_back(std::move(content));

    JsonValue prebuilt = JsonValue::object();
    prebuilt["voiceName"] = cfg.voice.empty() ? "Kore" : cfg.voice;
    JsonValue voiceCfg = JsonValue::object();
    voiceCfg["prebuiltVoiceConfig"] = std::move(prebuilt);
    JsonValue speechCfg = JsonValue::object();
    speechCfg["voiceConfig"] = std::move(voiceCfg);

    JsonValue mods = JsonValue::array();
    mods.push_back("AUDIO");
    JsonValue genCfg = JsonValue::object();
    genCfg["responseModalities"] = std::move(mods);
    genCfg["speechConfig"] = std::move(speechCfg);

    JsonValue payload = JsonValue::object();
    payload["contents"] = std::move(contents);
    payload["generationConfig"] = std::move(genCfg);
    return payload.dump();
}

class GeminiTtsFallbackCache {
public:
    static GeminiTtsFallbackCache& instance() {
        static GeminiTtsFallbackCache s;
        return s;
    }

    bool prefersGenerateContent(const std::string& k) { return has(set_, k); }
    void rememberGenerateContent(const std::string& k) { add(set_, k); }
    bool prefersWavFormat(const std::string& k) { return has(wavSet_, k); }
    void rememberWavFormat(const std::string& k) { add(wavSet_, k); }
    bool prefersLlamaTtsPath(const std::string& k) { return has(llamaTtsSet_, k); }
    void rememberLlamaTtsPath(const std::string& k) { add(llamaTtsSet_, k); }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        set_.clear(); wavSet_.clear(); llamaTtsSet_.clear();
    }

private:
    bool has(const std::unordered_set<std::string>& s, const std::string& k) {
        std::lock_guard<std::mutex> lk(mu_);
        return s.find(k) != s.end();
    }
    void add(std::unordered_set<std::string>& s, const std::string& k) {
        std::lock_guard<std::mutex> lk(mu_);
        if (s.size() >= 64) s.clear();
        s.insert(k);
    }
    std::mutex mu_;
    std::unordered_set<std::string> set_, wavSet_, llamaTtsSet_;
};

std::string makeGeminiTtsCapKey(const TtsCloudConfig& cfg) {
    return normalizeEndpointUrl(cfg.endpoint) + "|" + toLowerAscii(trimAscii(cfg.model));
}

bool isExplicitLlamaTtsUrl(const std::string& endpoint) {
    const std::string lowPath = parseEndpointUrl(normalizeEndpointUrl(endpoint)).pathLower;
    return lowPath.size() >= 4 && lowPath.compare(lowPath.size() - 4, 4, "/tts") == 0;
}

// Parses a streaming RIFF/WAVE header as soon as `fmt ` and the `data` chunk tag arrive
// (supports HTTP chunked WAV streams with data size 0xFFFFFFFF/0, 8..96 kHz, mono/stereo, int16/int32/float32).
// Returns >0 byte offset of PCM data start, 0 if more header bytes are needed, or -1 on invalid/unsupported WAV.
int tryParseStreamingWavHeader(const std::vector<uint8_t>& buf,
                               uint16_t& outFmt,
                               uint16_t& outChannels,
                               uint32_t& outSampleRate,
                               uint16_t& outBitsPerSample) {
    if (buf.size() < 12) return 0;
    if (std::memcmp(buf.data(), "RIFF", 4) != 0 || std::memcmp(buf.data() + 8, "WAVE", 4) != 0) return -1;
    bool foundFmt = false;
    size_t pos = 12;
    while (pos + 8 <= buf.size()) {
        const uint32_t csz = readU32LE(buf.data() + pos + 4);
        if (std::memcmp(buf.data() + pos, "fmt ", 4) == 0) {
            if (csz < 16 || csz > 1024) return -1;
            if (pos + 8 + csz > buf.size()) return (buf.size() <= 4096) ? 0 : -1;
            const uint16_t fmt = readU16LE(buf.data() + pos + 8);
            const uint16_t ch = readU16LE(buf.data() + pos + 10);
            const uint32_t sr = readU32LE(buf.data() + pos + 12);
            const uint16_t bps = readU16LE(buf.data() + pos + 22);
            const bool validFmt = (fmt == 1 && (bps == 16 || bps == 32)) || (fmt == 3 && bps == 32);
            if (!validFmt || ch < 1 || ch > 2 || sr < 8000 || sr > 96000) return -1;
            outFmt = fmt;
            outChannels = ch;
            outSampleRate = sr;
            outBitsPerSample = bps;
            foundFmt = true;
            pos += 8 + csz + (csz & 1u);
        } else if (std::memcmp(buf.data() + pos, "data", 4) == 0) {
            return foundFmt ? static_cast<int>(pos + 8) : -1;
        } else {
            if (csz > 65536) return -1;
            if (pos + 8 + csz > buf.size()) return (buf.size() <= 8192) ? 0 : -1;
            pos += 8 + csz + (csz & 1u);
        }
    }
    return (buf.size() <= 8192) ? 0 : -1;
}

void convertWavFramesToMonoPcm16(const uint8_t* src,
                                 size_t numFrames,
                                 uint16_t audioFmt,
                                 uint16_t channels,
                                 uint16_t bitsPerSample,
                                 std::vector<uint8_t>& outMono16) {
    outMono16.resize(numFrames * 2);
    const size_t sampleBytes = bitsPerSample / 8u;
    const uint8_t* p = src;
    for (size_t i = 0; i < numFrames; ++i) {
        float acc = 0.0f;
        for (uint16_t c = 0; c < channels; ++c, p += sampleBytes) {
            float s = 0.0f;
            if (audioFmt == 3 && bitsPerSample == 32) {
                float fv = 0.0f;
                std::memcpy(&fv, p, sizeof(float));
                if (!(fv == fv)) fv = 0.0f;
                fv = std::clamp(fv, -1.0f, 1.0f);
                s = fv * 32767.0f;
            } else if (audioFmt == 1 && bitsPerSample == 32) {
                int32_t iv = 0;
                std::memcpy(&iv, p, sizeof(int32_t));
                s = static_cast<float>(iv >> 16);
            } else {
                const int16_t sv = static_cast<int16_t>(readU16LE(p));
                s = static_cast<float>(sv);
            }
            acc += s;
        }
        const int32_t v = std::clamp(static_cast<int32_t>(acc / static_cast<float>(channels)), -32768, 32767);
        const uint16_t u = static_cast<uint16_t>(static_cast<int16_t>(v));
        outMono16[i * 2] = static_cast<uint8_t>(u & 0xFFu);
        outMono16[i * 2 + 1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
    }
}

} // namespace

void resetCloudTtsCapCacheForTests() {
    GeminiTtsFallbackCache::instance().clear();
}

TtsCloudConfig TtsCloudConfig::fromAppConfig(const AppConfig& cfg) {
    TtsCloudConfig out;
    out.accent = (toLowerAscii(trimAscii(cfg.ttsAccent)) == "uk") ? "uk" : "us";
    const AiProvider prov = cfg.ai.effectiveProvider();

    if (prov == AiProvider::ExternalLocal) {
        if (toLowerAscii(trimAscii(cfg.ai.externalTtsMode)) != "external") {
            return out;
        }
        out.endpoint = trimAscii(cfg.ai.effectiveExternalTtsEndpoint());
        if (out.endpoint.empty()) {
            out.endpoint = "http://127.0.0.1:11434/v1/chat/completions";
        }
        out.apiKey = trimAscii(cfg.ai.effectiveExternalTtsApiKey());
        out.allowEmptyApiKey = true;
        out.enabled = true;

        const CloudConnectorKind kind = detectCloudConnector(out.endpoint);
        out.model = trimAscii(cfg.ai.externalTtsModel);
        if (out.model.empty()) {
            const std::string extPrim = trimAscii(cfg.ai.externalModel);
            if (!extPrim.empty() && isTtsModelName(extPrim)) {
                out.model = extPrim;
            } else if (kind == CloudConnectorKind::GeminiNative) {
                out.model = "gemini-3.8-flash-lite-tts";
            } else if (kind == CloudConnectorKind::Bailian) {
                out.model = "qwen-audio-3.1-tts-flash";
            } else if (kind == CloudConnectorKind::OpenAiNative) {
                out.model = "gpt-4o-mini-tts";
            } else {
                out.model = "tts-1";
            }
        }

        out.voice = trimAscii(cfg.ai.externalTtsVoice);
        out.speed = std::clamp(cfg.ai.externalTtsSpeed, 0.5, 2.0);
        if (out.voice.empty()) {
            if (toLowerAscii(out.model).find("kokoro") != std::string::npos) {
                out.voice = (out.accent == "uk") ? "bf_emma" : "af_heart";
            } else if (kind == CloudConnectorKind::GeminiNative) {
                out.voice = "Kore";
            } else if (kind == CloudConnectorKind::Bailian) {
                out.voice = isLegacyQwen3TtsModelName(out.model) ? "Cherry" : "longanlingxin_v3.1";
            } else if (kind == CloudConnectorKind::OpenAiNative) {
                out.voice = "coral";
            } else {
                out.voice = "alloy";
            }
        }
        return out;
    }

    // Strict provider isolation: Cloud Neural TTS is ONLY allowed when Cloud API is the active
    // AI provider. When Built-in Local, External Local (non-external TTS), or Offline Only is selected,
    // never read cloud endpoints/keys or make any cloud API requests.
    if (prov != AiProvider::CloudApi) {
        return out;
    }

    out.enabled = (toLowerAscii(trimAscii(cfg.ttsProvider)) == "cloud");
    if (!out.enabled) {
        return out;
    }

    out.endpoint = trimAscii(cfg.ttsCloudEndpoint);
    if (out.endpoint.empty()) out.endpoint = trimAscii(cfg.ai.cloudEndpoint);

    out.apiKey = trimAscii(cfg.ttsCloudApiKey);
    if (out.apiKey.empty()) out.apiKey = trimAscii(cfg.ai.cloudApiKey);
    if (out.apiKey.empty()) out.apiKey = trimAscii(cloudApiKeyForMode(cfg.ai, inferCloudApiMode(cfg.ai)));

    const CloudConnectorKind kind = detectCloudConnector(out.endpoint);
    const bool officialCloud = (cfg.ai.isExplicitOfficialCloudMode() &&
                                trimAscii(cfg.ttsCloudEndpoint).empty());
    out.model = officialCloud ? std::string{} : trimAscii(cfg.ttsCloudModel);
    if (out.model.empty()) {
        out.model = (kind == CloudConnectorKind::GeminiNative)
            ? "gemini-3.8-flash-lite-tts"
            : ((kind == CloudConnectorKind::Bailian) ? "qwen-audio-3.1-tts-flash" : "gpt-4o-mini-tts");
    }

    auto sanitizeVoiceForKind = [&](std::string v) {
        v = trimAscii(v);
        if (kind == CloudConnectorKind::GeminiNative) {
            if (isKnownOpenAiTtsVoice(v) || isKnownBailianTtsVoice(v)) v.clear();
        } else if (kind == CloudConnectorKind::Bailian) {
            if (isKnownGeminiTtsVoice(v) || isKnownOpenAiTtsVoice(v) ||
                (!isLegacyQwen3TtsModelName(out.model) && isLegacyQwen3TtsVoiceName(v))) {
                v.clear();
            }
        } else if (isKnownGeminiTtsVoice(v) || isKnownBailianTtsVoice(v)) {
            v.clear();
        }
        return v;
    };

    const CloudApiMode cm = inferCloudApiMode(cfg.ai);
    if (cm == CloudApiMode::GeminiOfficial) {
        out.speed = std::clamp(cfg.ai.geminiTtsSpeed, 0.5, 2.0);
        out.style = normalizeTtsStyleKey(cfg.ai.geminiTtsStyle);
    } else if (cm == CloudApiMode::BailianOfficial) {
        out.speed = std::clamp(cfg.ai.bailianTtsSpeed, 0.5, 2.0);
        out.pitch = std::clamp(cfg.ai.bailianTtsPitch, 0.5, 2.0);
    } else if (cm == CloudApiMode::OpenAiOfficial) {
        out.speed = std::clamp(cfg.ai.openaiTtsSpeed, 0.5, 2.0);
        out.style = normalizeTtsStyleKey(cfg.ai.openaiTtsStyle);
    } else {
        out.speed = std::clamp(cfg.ai.customCloudTtsSpeed, 0.5, 2.0);
    }

    out.voice = sanitizeVoiceForKind(cfg.ttsCloudVoice);
    if (out.voice.empty()) {
        if (cm == CloudApiMode::GeminiOfficial) out.voice = sanitizeVoiceForKind(cfg.ai.geminiTtsVoice);
        else if (cm == CloudApiMode::BailianOfficial) out.voice = sanitizeVoiceForKind(cfg.ai.bailianTtsVoice);
        else if (cm == CloudApiMode::OpenAiOfficial) out.voice = sanitizeVoiceForKind(cfg.ai.openaiTtsVoice);
        else out.voice = sanitizeVoiceForKind(cfg.ai.customCloudTtsVoice);
    }
    if (out.voice.empty()) {
        out.voice = (kind == CloudConnectorKind::GeminiNative)
            ? "Kore"
            : ((kind == CloudConnectorKind::Bailian)
                ? (isLegacyQwen3TtsModelName(out.model) ? "Cherry" : "longanlingxin_v3.1")
                : "coral");
    }
    return out;
}

std::string buildGeminiInteractionsTtsUrl(const std::string& endpoint) {
    std::string ep = normalizeEndpointUrl(endpoint);
    if (ep.find("/v1beta/interactions") != std::string::npos) return ep;
    std::string origin = parseEndpointUrl(ep).origin;
    if (origin.empty()) origin = "https://generativelanguage.googleapis.com";
    return origin + "/v1beta/interactions";
}

std::string buildGeminiInteractionsTtsPayloadJson(const TtsCloudConfig& cfg,
                                                  const std::string& text,
                                                  bool stream,
                                                  const std::string& langHint) {
    std::string cleanModel = trimAscii(cfg.model);
    if (cleanModel.rfind("models/", 0) == 0) cleanModel = cleanModel.substr(7);

    const TtsLanguageInfo resolved = resolveTtsLanguage(text, langHint, cfg.accent);
    const bool hasExplicitNonEnHint = !normalizeLanguageHintTag(langHint).empty() && resolved.shortLang != "en";

    JsonValue textPart = JsonValue::object();
    textPart["type"] = "text";
    textPart["text"] = text;
    std::string styleStr;
    auto appendStyle = [&](const std::string& part) {
        if (part.empty()) return;
        if (!styleStr.empty()) styleStr += ", ";
        styleStr += part;
    };
    if (resolved.shortLang == "en" && isEnglishAccentApplicable(text)) {
        appendStyle((toLowerAscii(cfg.accent) == "uk")
            ? "clear British English pronunciation"
            : "clear American English pronunciation");
    } else if (hasExplicitNonEnHint) {
        appendStyle("clear natural " + resolved.englishName + " (" + resolved.bcp47 + ") pronunciation");
    }
    appendStyle(ttsSpeedDirectiveEnglish(cfg.speed));
    appendStyle(ttsStyleDirectiveEnglish(cfg.style));
    if (!styleStr.empty()) {
        JsonValue ann = JsonValue::object();
        ann["type"] = "speech_metadata";
        ann["style"] = std::move(styleStr);
        JsonValue anns = JsonValue::array();
        anns.push_back(std::move(ann));
        textPart["annotations"] = std::move(anns);
    }

    JsonValue contentArr = JsonValue::array();
    contentArr.push_back(std::move(textPart));
    JsonValue inputItem = JsonValue::object();
    inputItem["type"] = "user_input";
    inputItem["content"] = std::move(contentArr);
    JsonValue inputArr = JsonValue::array();
    inputArr.push_back(std::move(inputItem));

    JsonValue respFmt = JsonValue::object();
    respFmt["type"] = "audio";

    JsonValue voiceObj = JsonValue::object();
    voiceObj["voice"] = cfg.voice.empty() ? "Kore" : cfg.voice;
    JsonValue speechArr = JsonValue::array();
    speechArr.push_back(std::move(voiceObj));
    JsonValue genCfg = JsonValue::object();
    genCfg["speech_config"] = std::move(speechArr);

    JsonValue payload = JsonValue::object();
    payload["model"] = std::move(cleanModel);
    payload["input"] = std::move(inputArr);
    payload["response_format"] = std::move(respFmt);
    payload["generation_config"] = std::move(genCfg);
    payload["store"] = false;
    if (stream) payload["stream"] = true;
    return payload.dump();
}

std::string buildBailianTtsUrl(const std::string& endpoint, const std::string& model) {
    std::string ep = normalizeEndpointUrl(endpoint);
    if (ep.find("/api/v1/services/") != std::string::npos) return ep;
    std::string origin = parseEndpointUrl(ep).origin;
    if (origin.empty()) origin = "https://dashscope.aliyuncs.com";
    return origin + (isLegacyQwen3TtsModelName(model)
        ? "/api/v1/services/aigc/multimodal-generation/generation"
        : "/api/v1/services/audio/tts/SpeechSynthesizer");
}

std::string buildBailianTtsPayloadJson(const TtsCloudConfig& cfg,
                                       const std::string& text,
                                       const std::string& langHint) {
    const std::string model = trimAscii(cfg.model).empty() ? "qwen-audio-3.1-tts-flash" : trimAscii(cfg.model);
    const ScriptCounts sc = countScriptsUtf8(text);
    const bool hasMixedCjkLatin = (sc.latin > 0) && (sc.cjk > 0 || sc.kana > 0 || sc.hangul > 0);
    const std::string langPrefix = resolveTtsLanguage(text, langHint, cfg.accent).langPrefix;

    if (isLegacyQwen3TtsModelName(model)) {
        const char* langType = "Auto";
        if (!hasMixedCjkLatin) {
            if (langPrefix == "zh") langType = "Chinese";
            else if (langPrefix == "en") langType = "English";
            else if (langPrefix == "ja") langType = "Japanese";
            else if (langPrefix == "ko") langType = "Korean";
            else if (langPrefix == "de") langType = "German";
            else if (langPrefix == "fr") langType = "French";
            else if (langPrefix == "ru") langType = "Russian";
            else if (langPrefix == "pt") langType = "Portuguese";
            else if (langPrefix == "es") langType = "Spanish";
            else if (langPrefix == "it") langType = "Italian";
        }
        JsonValue input = JsonValue::object();
        input["text"] = text;
        input["voice"] = trimAscii(cfg.voice).empty() ? "Cherry" : trimAscii(cfg.voice);
        input["language_type"] = langType;

        JsonValue payload = JsonValue::object();
        payload["model"] = model;
        payload["input"] = std::move(input);
        return payload.dump();
    }

    std::string voice = trimAscii(cfg.voice);
    if (voice.empty() || asciiCaseInsensitiveEquals(voice, "cherry")) {
        voice = "longanlingxin_v3.1";
    }
    // English-only Bailian v3.1 voices (Abby_v3.1, Emily_v3.1, etc.) cannot speak non-English
    // text; route non-English lookups cleanly to the flagship multilingual voice.
    if (isBailianEnglishOnlyVoice(voice) && (langPrefix != "en" || !isEnglishAccentApplicable(text))) {
        voice = "longanlingxin_v3.1";
    }
    // `qwen-audio-3.1-tts-flash` provides dedicated native British (`Emily_v3.1`) and American (`Abby_v3.1`)
    // English voices; auto-select them when the user keeps the default voice and speaks pure English text.
    if (asciiCaseInsensitiveEquals(model, "qwen-audio-3.1-tts-flash") &&
        asciiCaseInsensitiveEquals(voice, "longanlingxin_v3.1") &&
        langPrefix == "en" && isEnglishAccentApplicable(text)) {
        voice = (toLowerAscii(cfg.accent) == "uk") ? "Emily_v3.1" : "Abby_v3.1";
    }

    JsonValue input = JsonValue::object();
    input["text"] = text;
    input["voice"] = std::move(voice);
    input["format"] = "pcm";
    input["sample_rate"] = 24000;
    if (std::fabs(cfg.speed - 1.0) > 0.01) {
        input["rate"] = std::round(std::clamp(cfg.speed, 0.5, 2.0) * 100.0) / 100.0;
    }
    if (std::fabs(cfg.pitch - 1.0) > 0.01) {
        input["pitch"] = std::round(std::clamp(cfg.pitch, 0.5, 2.0) * 100.0) / 100.0;
    }
    if (!hasMixedCjkLatin) {
        static constexpr const char* kSupportedHints[] = {
            "zh", "en", "ja", "ko", "de", "fr", "ru", "pt", "es", "it"
        };
        for (const char* code : kSupportedHints) {
            if (langPrefix == code) {
                JsonValue hints = JsonValue::array();
                hints.push_back(langPrefix);
                input["language_hints"] = std::move(hints);
                break;
            }
        }
    }

    JsonValue payload = JsonValue::object();
    payload["model"] = model;
    payload["input"] = std::move(input);
    return payload.dump();
}

std::string buildOpenAiTtsUrl(const std::string& endpoint) {
    std::string ep = normalizeEndpointUrl(endpoint);
    if (ep.empty()) return {};
    const std::string lowPath = parseEndpointUrl(ep).pathLower;
    if (lowPath.find("/audio/speech") != std::string::npos || isExplicitLlamaTtsUrl(ep)) return ep;
    std::string base = extractEndpointBaseForApi(ep);
    if (base.empty()) base = parseEndpointUrl(ep).origin;
    return base.empty() ? ep : (base + "/v1/audio/speech");
}

bool extractGeminiTtsAudioFromSseLine(const std::string& rawLine,
                                      std::vector<uint8_t>& outAudioBytes,
                                      uint32_t& ioSampleRate,
                                      bool& outIsWavContainer) {
    outAudioBytes.clear();
    outIsWavContainer = false;
    std::string line = rawLine;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("data:", 0) != 0) return false;

    size_t pos = 5;
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
    std::string payload = line.substr(pos);
    if (payload.empty() || payload == "[DONE]") return false;

    JsonValue obj;
    if (!JsonValue::parse(payload, obj) || !obj.isObject()) return false;

    std::string b64;
    std::string mime;

    // 1) /v1beta/interactions streaming delta: {"delta":{"type":"audio","data":"...","mime_type":"audio/l16;rate=24000"}}
    if (obj.get("delta").isObject()) {
        const auto& d = obj.get("delta");
        if (d.get("type").asString() == "audio" && d.get("data").isString()) {
            b64 = d.get("data").asString();
            mime = d.get("mime_type").asString();
        }
    }
    // 2) :streamGenerateContent?alt=sse: {"candidates":[{"content":{"parts":[{"inlineData":{"mimeType":"...","data":"..."}}]}}]}
    if (b64.empty() && obj.get("candidates").isArray() && !obj.get("candidates").asArray().empty()) {
        const auto& parts = obj.get("candidates").asArray()[0].get("content").get("parts");
        if (parts.isArray()) {
            for (const auto& p : parts.asArray()) {
                if (p.isObject() && p.get("inlineData").isObject()) {
                    const auto& id = p.get("inlineData");
                    if (id.get("data").isString() && !id.get("data").asString().empty()) {
                        b64 = id.get("data").asString();
                        mime = id.get("mimeType").asString();
                        break;
                    }
                }
            }
        }
    }

    if (b64.empty()) return false;
    if (!base64Decode(b64, outAudioBytes) || outAudioBytes.empty()) return false;

    ioSampleRate = parseSampleRateFromMime(mime, ioSampleRate);
    outIsWavContainer = looksLikeRiffWav(outAudioBytes);
    if (outIsWavContainer) {
        uint32_t wavSr = ioSampleRate;
        size_t off = 0, sz = 0;
        if (parseWavPcm16Mono(outAudioBytes, wavSr, off, sz)) {
            ioSampleRate = wavSr;
        }
    }
    return true;
}

bool extractBailianTtsAudioFromSseLine(const std::string& rawLine,
                                       std::vector<uint8_t>& outAudioBytes,
                                       uint32_t& ioSampleRate) {
    outAudioBytes.clear();
    std::string line = rawLine;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("data:", 0) != 0) return false;

    size_t pos = 5;
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
    std::string payload = line.substr(pos);
    if (payload.empty() || payload == "[DONE]") return false;

    JsonValue obj;
    if (!JsonValue::parse(payload, obj) || !obj.isObject()) return false;
    const std::string b64 = obj.get("output").get("audio").get("data").asString();
    if (b64.empty() || !base64Decode(b64, outAudioBytes) || outAudioBytes.empty()) return false;

    // DashScope `qwen3-tts-flash` prefixes ONLY SSE chunk #1 with a 44-byte streaming RIFF/WAVE header
    // (placeholder data size 0x7fffff9b) followed by raw 24kHz PCM16LE mono frames on chunks #1..N.
    if (looksLikeRiffWav(outAudioBytes)) {
        uint16_t wavFmt = 1, wavCh = 1, wavBps = 16;
        uint32_t wavSr = ioSampleRate;
        const int dataOff = tryParseStreamingWavHeader(outAudioBytes, wavFmt, wavCh, wavSr, wavBps);
        if (dataOff > 0 && static_cast<size_t>(dataOff) <= outAudioBytes.size()) {
            ioSampleRate = wavSr;
            outAudioBytes.erase(outAudioBytes.begin(), outAudioBytes.begin() + dataOff);
        }
    }
    return !outAudioBytes.empty();
}

TtsStreamResult synthesizeCloudTtsStream(const TtsCloudConfig& cfg,
                                         const std::string& text,
                                         TtsPcmChunkCallback onPcmChunk,
                                         const std::atomic<bool>* cancelFlag,
                                         const std::string& cacheDirOverrideUtf8,
                                         const std::string& langHint) {
    TtsStreamResult res;
    if (!cfg.isUsable() || trimAscii(text).empty()) {
        res.error = "Cloud TTS not configured";
        return res;
    }
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    const uint64_t t0 = platform::monotonicMs();
    const bool skipCache = (cacheDirOverrideUtf8 == "-");
    const std::string cacheDir = skipCache ? std::string{}
        : (cacheDirOverrideUtf8.empty() ? defaultTtsCacheDirUtf8() : cacheDirOverrideUtf8);
    const std::string cacheKey = skipCache ? std::string{} : computeTtsCacheKey(cfg, text, langHint);

    // 1. Instant 0ms disk cache hit!
    std::vector<uint8_t> cachedWav;
    if (tryReadCachedTtsWav(cacheDir, cacheKey, cachedWav)) {
        uint32_t sr = 24000;
        size_t off = 0, sz = 0;
        if (parseWavPcm16Mono(cachedWav, sr, off, sz)) {
            res.ok = true;
            res.fromCache = true;
            res.sampleRate = sr;
            res.fullPcm.assign(cachedWav.begin() + static_cast<std::ptrdiff_t>(off),
                               cachedWav.begin() + static_cast<std::ptrdiff_t>(off + sz));
            res.ttfaMs = static_cast<double>(platform::monotonicMs() - t0);
            if (onPcmChunk && !onPcmChunk(res.fullPcm.data(), res.fullPcm.size(), sr)) {
                res.cancelled = true;
                res.ok = false;
            }
            res.totalMs = static_cast<double>(platform::monotonicMs() - t0);
            return res;
        }
    }

    const CloudConnectorKind kind = detectCloudConnector(cfg.endpoint);
    const bool isLocalOrExternalEp = cfg.allowEmptyApiKey || isLocalEndpointUrl(cfg.endpoint);
    const int kTtsBudgetMs = isLocalOrExternalEp ? 15000 : 8000;
    const uint64_t deadlineMs = t0 + static_cast<uint64_t>(kTtsBudgetMs);
    auto remainingBudgetMs = [&]() -> int {
        uint64_t now = platform::monotonicMs();
        return (now < deadlineMs) ? static_cast<int>(deadlineMs - now) : 0;
    };
    bool callbackAborted = false;

    auto emitPcmBytes = [&](const uint8_t* ptr, size_t len, uint32_t sr) -> bool {
        if (!ptr || len == 0) return true;
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            res.cancelled = true;
            return false;
        }
        if (res.fullPcm.size() + len > kMaxSingleAudioBytes) return false;
        if (res.ttfaMs <= 0.0) {
            res.ttfaMs = static_cast<double>(platform::monotonicMs() - t0);
        }
        res.sampleRate = sr;
        res.fullPcm.insert(res.fullPcm.end(), ptr, ptr + len);
        if (onPcmChunk && !onPcmChunk(ptr, len, sr)) {
            callbackAborted = true;
            return false;
        }
        return true;
    };

    auto runWithTransientRetry = [&](const std::function<HttpResponse(int, bool)>& attemptFn) -> HttpResponse {
        const bool fastLocal = isLocalEndpointUrl(cfg.endpoint);
        HttpResponse last;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) break;
            const int rem = remainingBudgetMs();
            if (rem < (attempt == 0 ? 1000 : 1400)) break;
            last = attemptFn(rem, attempt > 0);
            if (!res.fullPcm.empty() || callbackAborted ||
                (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                break;
            }
            const bool empty200 = last.ok() && res.fullPcm.empty();
            if (attempt >= 2 || (!empty200 && !isRetryableCloudTtsResponse(last))) break;
            const int stepMs = fastLocal ? (attempt == 0 ? 50 : 90) : (attempt == 0 ? 450 : 950);
            const int waitMs = std::min(stepMs, std::max(0, remainingBudgetMs() - 1400));
            if (waitMs <= 0 || !waitCancellableMs(waitMs, cancelFlag)) break;
        }
        return last;
    };

    auto runLineSseStream = [&](const std::string& url,
                                const std::string& body,
                                const std::string& bearerTok,
                                const std::string& extraHdrs,
                                int callTimeoutMs,
                                bool isolatedConn,
                                const std::function<bool(const std::string&)>& processLine) -> HttpResponse {
        std::string lineBuf;
        HttpResponse r = httpPostJsonStream(
            url, body, bearerTok, std::max(1000, callTimeoutMs),
            [&](const char* data, size_t len) -> bool {
                if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
                lineBuf.append(data, len);
                size_t start = 0;
                while (true) {
                    size_t nl = lineBuf.find('\n', start);
                    if (nl == std::string::npos) break;
                    if (!processLine(lineBuf.substr(start, nl - start))) return false;
                    start = nl + 1;
                }
                if (start > 0) lineBuf.erase(0, start);
                return true;
            },
            cancelFlag, extraHdrs, isolatedConn);
        if (r.ok() && !lineBuf.empty() && !callbackAborted) {
            processLine(lineBuf);
        }
        return r;
    };

    HttpResponse resp;
    if (kind == CloudConnectorKind::Bailian) {
        const std::string blUrl = buildBailianTtsUrl(cfg.endpoint, cfg.model);
        const std::string blBody = buildBailianTtsPayloadJson(cfg, text, langHint);
        resp = runWithTransientRetry([&](int budgetMs, bool isolatedConn) {
            std::vector<uint8_t> decoded;
            uint32_t sr = 24000;
            return runLineSseStream(
                blUrl, blBody, cfg.apiKey, "X-DashScope-SSE: enable\r\n", budgetMs, isolatedConn,
                [&](const std::string& ln) -> bool {
                    if (!extractBailianTtsAudioFromSseLine(ln, decoded, sr)) return true;
                    const size_t aligned = decoded.size() & ~size_t(1);
                    return aligned > 0 ? emitPcmBytes(decoded.data(), aligned, sr) : true;
                });
        });
    } else if (kind == CloudConnectorKind::GeminiNative) {
        const std::string extraHdrs = "x-goog-api-key: " + cfg.apiKey + "\r\n";

        auto runGeminiSse = [&](const std::string& url, const std::string& body) -> HttpResponse {
            return runWithTransientRetry([&](int budgetMs, bool isolatedConn) {
                std::vector<uint8_t> decoded;
                uint32_t sr = 24000;
                bool isWav = false;
                return runLineSseStream(url, body, "", extraHdrs, budgetMs, isolatedConn, [&](const std::string& ln) -> bool {
                    if (!extractGeminiTtsAudioFromSseLine(ln, decoded, sr, isWav)) return true;
                    if (isWav) {
                        uint32_t wavSr = sr;
                        size_t off = 0, sz = 0;
                        if (parseWavPcm16Mono(decoded, wavSr, off, sz)) {
                            return emitPcmBytes(decoded.data() + off, sz, wavSr);
                        }
                        return true;
                    }
                    const size_t aligned = decoded.size() & ~size_t(1);
                    return aligned > 0 ? emitPcmBytes(decoded.data(), aligned, sr) : true;
                });
            });
        };

        const std::string capKey = makeGeminiTtsCapKey(cfg);
        const bool skipInteractions = GeminiTtsFallbackCache::instance().prefersGenerateContent(capKey);

        if (skipInteractions) {
            resp = runGeminiSse(buildGeminiNativeStreamUrl(cfg.endpoint, cfg.model),
                                buildGeminiGenerateContentTtsPayloadJson(cfg, text));
        } else {
            // Primary: Gemini /v1beta/interactions streaming (supports speech_metadata accent/language control + ~600ms TTFA)
            resp = runGeminiSse(buildGeminiInteractionsTtsUrl(cfg.endpoint),
                                buildGeminiInteractionsTtsPayloadJson(cfg, text, true, langHint));

            // Clean fallback for older Gemini TTS models if /v1beta/interactions returns a non-auth 400/404.
            // Cache per endpoint|model once confirmed so subsequent clicks pay zero extra round-trip.
            const std::string lowErrBody = toLowerAscii(resp.body);
            if (!resp.ok() && res.fullPcm.empty() && !callbackAborted &&
                (resp.statusCode == 400 || resp.statusCode == 404) &&
                !isNonCapability4xxErrorBody(lowErrBody) &&
                !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                const bool interactionsMissing = (resp.statusCode == 404);
                if (remainingBudgetMs() >= 1200) {
                    resp = runGeminiSse(buildGeminiNativeStreamUrl(cfg.endpoint, cfg.model),
                                        buildGeminiGenerateContentTtsPayloadJson(cfg, text));
                    if (interactionsMissing || (resp.ok() && !res.fullPcm.empty())) {
                        GeminiTtsFallbackCache::instance().rememberGenerateContent(capKey);
                    }
                }
            }
        }
    } else {
        // OpenAI-compatible POST /v1/audio/speech or llama-server POST /tts
        // Auto-detects raw 24kHz PCM16 vs RIFF/WAVE streams (any sample rate, mono/stereo, int16/float32),
        // auto-downgrades pcm -> wav on HTTP 400/422, and falls back to /tts on local 404 when applicable.
        const TtsLanguageInfo resolved = resolveTtsLanguage(text, langHint, cfg.accent);
        const std::string lowMd = toLowerAscii(trimAscii(cfg.model));
        const std::string capKey = makeGeminiTtsCapKey(cfg);
        auto& capCache = GeminiTtsFallbackCache::instance();

        auto buildOaiBody = [&](const char* respFmt) {
            JsonValue payload = JsonValue::object();
            payload["model"] = cfg.model;
            payload["input"] = text;
            payload["voice"] = cfg.voice.empty() ? "coral" : cfg.voice;
            payload["response_format"] = respFmt;
            if (std::fabs(cfg.speed - 1.0) > 0.01) {
                payload["speed"] = std::round(std::clamp(cfg.speed, 0.25, 4.0) * 100.0) / 100.0;
            }
            if (lowMd.find("gpt-4o") != std::string::npos || lowMd.find("mini-tts") != std::string::npos) {
                std::string instr;
                if (!normalizeLanguageHintTag(langHint).empty()) {
                    instr = "Pronounce clearly and naturally in " + resolved.englishName +
                            " (" + resolved.bcp47 + ").";
                }
                const std::string stDir = ttsStyleDirectiveEnglish(cfg.style);
                if (!stDir.empty()) {
                    if (!instr.empty()) instr += " ";
                    instr += "Use a " + stDir + ".";
                }
                if (!instr.empty()) payload["instructions"] = std::move(instr);
            }
            return payload.dump();
        };

        auto buildLlamaTtsBody = [&]() {
            JsonValue payload = JsonValue::object();
            payload["input"] = text;
            if (!cfg.voice.empty()) payload["voice"] = cfg.voice;
            payload["lang"] = (resolved.shortLang == "en")
                ? ((toLowerAscii(cfg.accent) == "uk") ? "en-gb" : "en-us")
                : (!resolved.lfmLang.empty() ? resolved.lfmLang : resolved.shortLang);
            if (std::fabs(cfg.speed - 1.0) > 0.01) {
                payload["speed"] = std::round(std::clamp(cfg.speed, 0.5, 2.0) * 100.0) / 100.0;
            }
            payload["response_format"] = "pcm16";
            payload["stream"] = true;
            return payload.dump();
        };

    auto runAudioPost = [&](const std::string& targetUrl, const std::string& reqBody) -> HttpResponse {
            return runWithTransientRetry([&](int budgetMs, bool isolatedConn) -> HttpResponse {
                bool checkedHeader = false, isWavStream = false, wavHeaderParsed = false;
                uint16_t wavFmt = 1, wavCh = 1, wavBps = 16;
                uint32_t wavSr = 24000;
                std::vector<uint8_t> hdrBuf, frameCarry, monoScratch;

                auto emitDecodedFrames = [&](const uint8_t* ptr, size_t len) -> bool {
                    if (!ptr || len == 0) return true;
                    const size_t frameBytes = isWavStream
                        ? (static_cast<size_t>(wavCh) * static_cast<size_t>(wavBps / 8u)) : 2u;
                    std::vector<uint8_t> combined;
                    const uint8_t* srcPtr = ptr;
                    size_t srcLen = len;
                    if (!frameCarry.empty() || (len % frameBytes) != 0) {
                        combined.reserve(frameCarry.size() + len);
                        if (!frameCarry.empty()) {
                            combined.insert(combined.end(), frameCarry.begin(), frameCarry.end());
                            frameCarry.clear();
                        }
                        combined.insert(combined.end(), ptr, ptr + len);
                        const size_t rem = combined.size() % frameBytes;
                        if (rem != 0) {
                            frameCarry.assign(combined.end() - static_cast<std::ptrdiff_t>(rem), combined.end());
                            combined.resize(combined.size() - rem);
                        }
                        srcPtr = combined.data();
                        srcLen = combined.size();
                    }
                    if (srcLen == 0) return true;
                    if (!isWavStream) return emitPcmBytes(srcPtr, srcLen, 24000);
                    if (wavFmt == 1 && wavCh == 1 && wavBps == 16) return emitPcmBytes(srcPtr, srcLen, wavSr);
                    convertWavFramesToMonoPcm16(srcPtr, srcLen / frameBytes, wavFmt, wavCh, wavBps, monoScratch);
                    return emitPcmBytes(monoScratch.data(), monoScratch.size(), wavSr);
                };

                HttpResponse r = httpPostJsonStream(
                    targetUrl, reqBody, cfg.apiKey, std::max(1000, budgetMs),
                    [&](const char* data, size_t len) -> bool {
                        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
                        if (!data || len == 0) return true;
                        const auto* bytes = reinterpret_cast<const uint8_t*>(data);

                        if (!checkedHeader) {
                            hdrBuf.insert(hdrBuf.end(), bytes, bytes + len);
                            if (hdrBuf.size() < 12) return true;
                            checkedHeader = true;
                            if (std::memcmp(hdrBuf.data(), "RIFF", 4) == 0 &&
                                std::memcmp(hdrBuf.data() + 8, "WAVE", 4) == 0) {
                                isWavStream = true;
                            } else {
                                std::vector<uint8_t> first = std::move(hdrBuf);
                                hdrBuf.clear();
                                return emitDecodedFrames(first.data(), first.size());
                            }
                        } else if (isWavStream && !wavHeaderParsed) {
                            hdrBuf.insert(hdrBuf.end(), bytes, bytes + len);
                        }

                        if (isWavStream && !wavHeaderParsed) {
                            const int dataOff = tryParseStreamingWavHeader(hdrBuf, wavFmt, wavCh, wavSr, wavBps);
                            if (dataOff == 0) return true;
                            if (dataOff < 0) {
                                isWavStream = false;
                                std::vector<uint8_t> raw = std::move(hdrBuf);
                                hdrBuf.clear();
                                return emitDecodedFrames(raw.data(), raw.size());
                            }
                            wavHeaderParsed = true;
                            std::vector<uint8_t> tail;
                            if (static_cast<size_t>(dataOff) < hdrBuf.size()) {
                                tail.assign(hdrBuf.begin() + dataOff, hdrBuf.end());
                            }
                            hdrBuf.clear();
                            return tail.empty() ? true : emitDecodedFrames(tail.data(), tail.size());
                        }
                        return emitDecodedFrames(bytes, len);
                    },
                    cancelFlag, "", isolatedConn);

                if (r.ok() && !callbackAborted && !hdrBuf.empty() && !isWavStream) {
                    emitDecodedFrames(hdrBuf.data(), hdrBuf.size());
                }
                return r;
            });
        };

        const bool explicitLlamaTts = isExplicitLlamaTtsUrl(cfg.endpoint);
        const std::string primaryUrl = buildOpenAiTtsUrl(cfg.endpoint);
        const std::string lowEpPath = parseEndpointUrl(normalizeEndpointUrl(cfg.endpoint)).pathLower;
        const bool explicitAudioSpeech = (lowEpPath.find("/audio/speech") != std::string::npos);

        if (explicitLlamaTts || (!explicitAudioSpeech && capCache.prefersLlamaTtsPath(capKey))) {
            const std::string llamaUrl = explicitLlamaTts
                ? primaryUrl
                : (extractEndpointBaseForApi(cfg.endpoint) + "/tts");
            resp = runAudioPost(llamaUrl, buildLlamaTtsBody());
        } else {
            const bool useWav = capCache.prefersWavFormat(capKey);
            resp = runAudioPost(primaryUrl, buildOaiBody(useWav ? "wav" : "pcm"));

            if (!resp.ok() && res.fullPcm.empty() && !callbackAborted && !useWav &&
                (resp.statusCode == 400 || resp.statusCode == 422) &&
                !isNonCapability4xxErrorBody(toLowerAscii(resp.body)) &&
                !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                if (remainingBudgetMs() >= 1200) {
                    resp = runAudioPost(primaryUrl, buildOaiBody("wav"));
                    if (resp.ok() && !res.fullPcm.empty()) {
                        capCache.rememberWavFormat(capKey);
                    }
                }
            }

            if (!resp.ok() && res.fullPcm.empty() && !callbackAborted && isLocalOrExternalEp &&
                !explicitAudioSpeech && (resp.statusCode == 404 || resp.statusCode == 405) &&
                !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                const std::string base = extractEndpointBaseForApi(cfg.endpoint);
                if (!base.empty() && remainingBudgetMs() >= 1200) {
                    HttpResponse fb = runAudioPost(base + "/tts", buildLlamaTtsBody());
                    if (fb.ok() && !res.fullPcm.empty()) {
                        resp = std::move(fb);
                        capCache.rememberLlamaTtsPath(capKey);
                    }
                }
            }
        }
    }

    res.totalMs = static_cast<double>(platform::monotonicMs() - t0);
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }
    if (callbackAborted) {
        res.cancelled = true;
        return res;
    }
    if (!resp.ok() && res.fullPcm.empty()) {
        res.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
        return res;
    }

    if (res.fullPcm.size() < 32) {
        res.error = "Cloud TTS returned empty audio";
        return res;
    }

    // Persist complete WAV to disk LRU cache so repeated clicks play in 0ms
    writeCachedTtsWav(cacheDir, cacheKey,
                      buildWavFromPcm16Mono(res.fullPcm.data(), res.fullPcm.size(), res.sampleRate));
    res.ok = true;
    return res;
}

} // namespace hoverdict
