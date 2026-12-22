#include "audio/tts_cloud.h"
#include "audio/tts_lang.h"
#include "ai/ai_chat_transport.h"
#include "ai/http_client.h"
#include "ai/model_manager.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_set>

namespace hoverdict {

namespace {

using namespace ai_detail;

constexpr size_t kMaxCachedFiles = 400;
constexpr uint64_t kMaxCachedBytes = 48ULL * 1024ULL * 1024ULL; // 48 MB
constexpr size_t kMaxSingleAudioBytes = 16ULL * 1024ULL * 1024ULL;

void writeU16LE(std::vector<uint8_t>& dst, uint16_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void writeU32LE(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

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

void evictTtsCacheIfNeeded(const std::filesystem::path& dir) {
    std::error_code ec;
    struct EntryInfo {
        std::filesystem::path path;
        uint64_t size = 0;
        std::filesystem::file_time_type mtime{};
    };
    std::vector<EntryInfo> files;
    uint64_t totalBytes = 0;
    for (const auto& de : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        std::error_code fEc;
        if (!de.is_regular_file(fEc)) continue;
        if (!asciiCaseInsensitiveEquals(pathToUtf8(de.path().extension()), ".wav")) continue;
        uint64_t sz = de.file_size(fEc);
        if (fEc) continue;
        auto mt = de.last_write_time(fEc);
        files.push_back({ de.path(), sz, mt });
        totalBytes += sz;
    }
    if (files.size() <= kMaxCachedFiles && totalBytes <= kMaxCachedBytes) return;

    std::sort(files.begin(), files.end(), [](const EntryInfo& a, const EntryInfo& b) {
        return a.mtime < b.mtime; // Oldest first
    });
    size_t remaining = files.size();
    for (const auto& fi : files) {
        if (remaining <= (kMaxCachedFiles * 4) / 5 && totalBytes <= (kMaxCachedBytes * 4) / 5) break;
        std::error_code rEc;
        std::filesystem::remove(fi.path, rEc);
        if (!rEc) {
            if (totalBytes >= fi.size) totalBytes -= fi.size;
            --remaining;
        }
    }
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
            } else if (kind == CloudConnectorKind::OpenAiNative) {
                out.model = "gpt-4o-mini-tts";
            } else {
                out.model = "tts-1";
            }
        }

        out.voice = trimAscii(cfg.ai.externalTtsVoice);
        if (out.voice.empty()) {
            if (toLowerAscii(out.model).find("kokoro") != std::string::npos) {
                out.voice = (out.accent == "uk") ? "bf_emma" : "af_heart";
            } else if (kind == CloudConnectorKind::GeminiNative) {
                out.voice = "Kore";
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

    const CloudConnectorKind kind = detectCloudConnector(out.endpoint);
    const bool officialCloud = (cfg.ai.isExplicitOfficialCloudMode() &&
                                trimAscii(cfg.ttsCloudEndpoint).empty());
    out.model = officialCloud ? std::string{} : trimAscii(cfg.ttsCloudModel);
    if (out.model.empty()) {
        out.model = (kind == CloudConnectorKind::GeminiNative)
            ? "gemini-3.8-flash-lite-tts"
            : "gpt-4o-mini-tts";
    }

    out.voice = trimAscii(cfg.ttsCloudVoice);
    if (kind == CloudConnectorKind::OpenAiNative && asciiCaseInsensitiveEquals(out.voice, "kore")) {
        out.voice.clear();
    }
    if (out.voice.empty()) {
        out.voice = (kind == CloudConnectorKind::GeminiNative) ? "Kore" : "coral";
    }
    return out;
}

bool base64Decode(const std::string& b64, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    if (b64.empty()) return true;

    static const int8_t kDec[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,62,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,63,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };

    outBytes.reserve((b64.size() * 3) / 4);
    uint32_t val = 0;
    int valb = -8;
    for (unsigned char c : b64) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') break;
        int8_t d = kDec[c];
        if (d < 0) { outBytes.clear(); return false; }
        val = (val << 6) | static_cast<uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            outBytes.push_back(static_cast<uint8_t>((val >> valb) & 0xFFu));
            valb -= 8;
        }
    }
    return true;
}

std::vector<uint8_t> buildWavFromPcm16Mono(const uint8_t* pcm, size_t pcmBytes, uint32_t sampleRate) {
    if (sampleRate == 0) sampleRate = 24000;
    const uint32_t dataSize = static_cast<uint32_t>(pcmBytes & ~size_t(1));
    std::vector<uint8_t> wav;
    wav.reserve(44 + dataSize);
    wav.insert(wav.end(), { 'R', 'I', 'F', 'F' });
    writeU32LE(wav, 36u + dataSize);
    wav.insert(wav.end(), { 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ' });
    writeU32LE(wav, 16u);                  // PCM fmt chunk size
    writeU16LE(wav, 1u);                   // Format = PCM
    writeU16LE(wav, 1u);                   // Mono
    writeU32LE(wav, sampleRate);
    writeU32LE(wav, sampleRate * 2u);      // Byte rate
    writeU16LE(wav, 2u);                   // Block align
    writeU16LE(wav, 16u);                  // Bits per sample
    wav.insert(wav.end(), { 'd', 'a', 't', 'a' });
    writeU32LE(wav, dataSize);
    if (pcm && dataSize > 0) {
        wav.insert(wav.end(), pcm, pcm + dataSize);
    }
    return wav;
}

bool parseWavPcm16Mono(const std::vector<uint8_t>& wav,
                       uint32_t& outSampleRate,
                       size_t& outDataOffset,
                       size_t& outDataSize) {
    outSampleRate = 24000;
    outDataOffset = 0;
    outDataSize = 0;
    if (!looksLikeRiffWav(wav)) return false;

    bool foundFmt = false, foundData = false;
    size_t pos = 12;
    while (pos + 8 <= wav.size()) {
        uint32_t chunkSize = readU32LE(wav.data() + pos + 4);
        if (pos + 8 + chunkSize > wav.size()) break;
        if (std::memcmp(wav.data() + pos, "fmt ", 4) == 0 && chunkSize >= 16) {
            uint16_t audioFmt = readU16LE(wav.data() + pos + 8);
            uint16_t channels = readU16LE(wav.data() + pos + 10);
            uint32_t sr = readU32LE(wav.data() + pos + 12);
            uint16_t bps = readU16LE(wav.data() + pos + 22);
            if (audioFmt == 1 && channels == 1 && bps == 16 && sr >= 8000 && sr <= 96000) {
                outSampleRate = sr;
                foundFmt = true;
            }
        } else if (std::memcmp(wav.data() + pos, "data", 4) == 0) {
            outDataOffset = pos + 8;
            outDataSize = static_cast<size_t>(chunkSize) & ~size_t(1);
            foundData = true;
        }
        pos += 8 + chunkSize + (chunkSize & 1u);
    }
    return foundFmt && foundData && outDataSize > 0;
}

std::string computeTtsCacheKeyFromSignature(const std::string& sig) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL;
    for (unsigned char c : sig) {
        h1 ^= c;
        h1 *= 1099511628211ULL;
        h2 ^= static_cast<uint64_t>(c) + 0x9E3779B97F4A7C15ULL + (h2 << 6) + (h2 >> 2);
    }
    char buf[33]{};
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return std::string(buf);
}

std::string computeTtsCacheKey(const TtsCloudConfig& cfg,
                               const std::string& text,
                               const std::string& langHint) {
    std::string sig = toLowerAscii(trimAscii(cfg.endpoint)) + "|" +
                      toLowerAscii(trimAscii(cfg.model)) + "|" +
                      toLowerAscii(trimAscii(cfg.voice)) + "|" +
                      toLowerAscii(trimAscii(cfg.accent)) + "|" +
                      text;
    const TtsLanguageInfo resolved = resolveTtsLanguage(text, langHint, cfg.accent);
    if (resolved.shortLang != "en") {
        sig += "|lang=" + toLowerAscii(resolved.bcp47);
    }
    return computeTtsCacheKeyFromSignature(sig);
}

std::string defaultTtsCacheDirUtf8() {
    std::string base = platform::getAppCacheDirUtf8();
    if (base.empty()) return {};
    return pathToUtf8((fsPathFromUtf8(base) / "tts_cache").make_preferred());
}

bool tryReadCachedTtsWav(const std::string& cacheDirUtf8,
                         const std::string& cacheKey,
                         std::vector<uint8_t>& outWav) {
    outWav.clear();
    if (cacheDirUtf8.empty() || cacheKey.empty()) return false;
    auto path = fsPathFromUtf8(cacheDirUtf8) / (cacheKey + ".wav");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    uint64_t sz = std::filesystem::file_size(path, ec);
    if (ec || sz < 48 || sz > kMaxSingleAudioBytes) return false;

    std::ifstream in(path, std::ios::binary);
    if (!in.good()) return false;
    outWav.resize(static_cast<size_t>(sz));
    in.read(reinterpret_cast<char*>(outWav.data()), static_cast<std::streamsize>(sz));
    if (!in.good() || !looksLikeRiffWav(outWav)) {
        outWav.clear();
        return false;
    }
    // Touch mtime for LRU freshness (best-effort)
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
    return true;
}

bool writeCachedTtsWav(const std::string& cacheDirUtf8,
                       const std::string& cacheKey,
                       const std::vector<uint8_t>& wav) {
    if (cacheDirUtf8.empty() || cacheKey.empty() || wav.size() < 48 || wav.size() > kMaxSingleAudioBytes) {
        return false;
    }
    ensureDirRecursiveUtf8(cacheDirUtf8);
    auto dir = fsPathFromUtf8(cacheDirUtf8);
    auto finalPath = dir / (cacheKey + ".wav");
    auto tmpPath = dir / (cacheKey + ".wav.tmp");
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.good()) return false;
        out.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
        out.flush();
        if (!out.good()) {
            std::error_code rEc;
            std::filesystem::remove(tmpPath, rEc);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, finalPath, ec);
    if (ec) {
        std::filesystem::remove(finalPath, ec);
        ec.clear();
        std::filesystem::rename(tmpPath, finalPath, ec);
        if (ec) {
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }
    static std::atomic<uint32_t> sWritesSinceEvict{ 0 };
    const uint32_t n = sWritesSinceEvict.fetch_add(1, std::memory_order_relaxed);
    if ((n & 15u) == 0u) {
        evictTtsCacheIfNeeded(dir);
    }
    return true;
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
    if (resolved.shortLang == "en" && isEnglishAccentApplicable(text)) {
        JsonValue ann = JsonValue::object();
        ann["type"] = "speech_metadata";
        ann["style"] = (toLowerAscii(cfg.accent) == "uk")
            ? "clear British English pronunciation"
            : "clear American English pronunciation";
        JsonValue anns = JsonValue::array();
        anns.push_back(std::move(ann));
        textPart["annotations"] = std::move(anns);
    } else if (hasExplicitNonEnHint) {
        JsonValue ann = JsonValue::object();
        ann["type"] = "speech_metadata";
        ann["style"] = "clear natural " + resolved.englishName + " (" + resolved.bcp47 + ") pronunciation";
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

    HttpResponse resp;
    if (kind == CloudConnectorKind::GeminiNative) {
        const std::string extraHdrs = "x-goog-api-key: " + cfg.apiKey + "\r\n";

        auto runGeminiSse = [&](const std::string& url, const std::string& body, int callTimeoutMs) -> HttpResponse {
            std::string lineBuf;
            std::vector<uint8_t> decoded;
            uint32_t sr = 24000;
            bool isWav = false;

            auto processLine = [&](const std::string& ln) -> bool {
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
            };

            HttpResponse resp = httpPostJsonStream(
                url, body, "", std::max(1000, callTimeoutMs),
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
                cancelFlag, extraHdrs);

            if (resp.ok() && !lineBuf.empty() && !callbackAborted) {
                processLine(lineBuf);
            }
            return resp;
        };

        const std::string capKey = makeGeminiTtsCapKey(cfg);
        const bool skipInteractions = GeminiTtsFallbackCache::instance().prefersGenerateContent(capKey);

        if (skipInteractions) {
            resp = runGeminiSse(buildGeminiNativeStreamUrl(cfg.endpoint, cfg.model),
                                buildGeminiGenerateContentTtsPayloadJson(cfg, text),
                                remainingBudgetMs());
        } else {
            // Primary: Gemini /v1beta/interactions streaming (supports speech_metadata accent/language control + ~600ms TTFA)
            resp = runGeminiSse(buildGeminiInteractionsTtsUrl(cfg.endpoint),
                                buildGeminiInteractionsTtsPayloadJson(cfg, text, true, langHint),
                                remainingBudgetMs());

            // Clean fallback for older Gemini TTS models if /v1beta/interactions returns a non-auth 400/404.
            // Cache per endpoint|model once confirmed so subsequent clicks pay zero extra round-trip.
            const std::string lowErrBody = toLowerAscii(resp.body);
            if (!resp.ok() && res.fullPcm.empty() && !callbackAborted &&
                (resp.statusCode == 400 || resp.statusCode == 404) &&
                !isNonCapability4xxErrorBody(lowErrBody) &&
                !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                const bool interactionsMissing = (resp.statusCode == 404);
                if (int rem = remainingBudgetMs(); rem >= 1200) {
                    resp = runGeminiSse(buildGeminiNativeStreamUrl(cfg.endpoint, cfg.model),
                                        buildGeminiGenerateContentTtsPayloadJson(cfg, text),
                                        rem);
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
            if (!normalizeLanguageHintTag(langHint).empty() &&
                (lowMd.find("gpt-4o") != std::string::npos || lowMd.find("mini-tts") != std::string::npos)) {
                payload["instructions"] = "Pronounce clearly and naturally in " + resolved.englishName +
                                          " (" + resolved.bcp47 + ").";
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
            payload["response_format"] = "pcm16";
            payload["stream"] = true;
            return payload.dump();
        };

        auto runAudioPost = [&](const std::string& targetUrl, const std::string& reqBody, int budgetMs) -> HttpResponse {
            bool checkedHeader = false;
            bool isWavStream = false;
            bool wavHeaderParsed = false;
            uint16_t wavFmt = 1, wavCh = 1, wavBps = 16;
            uint32_t wavSr = 24000;
            std::vector<uint8_t> hdrBuf;
            std::vector<uint8_t> frameCarry;
            std::vector<uint8_t> monoScratch;

            auto emitDecodedFrames = [&](const uint8_t* ptr, size_t len) -> bool {
                if (!ptr || len == 0) return true;
                const size_t frameBytes = isWavStream
                    ? (static_cast<size_t>(wavCh) * static_cast<size_t>(wavBps / 8u))
                    : 2u;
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
                if (wavFmt == 1 && wavCh == 1 && wavBps == 16) {
                    return emitPcmBytes(srcPtr, srcLen, wavSr);
                }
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
                cancelFlag);

            if (r.ok() && !callbackAborted && !hdrBuf.empty() && !isWavStream) {
                emitDecodedFrames(hdrBuf.data(), hdrBuf.size());
            }
            return r;
        };

        const bool explicitLlamaTts = isExplicitLlamaTtsUrl(cfg.endpoint);
        const std::string primaryUrl = buildOpenAiTtsUrl(cfg.endpoint);
        const std::string lowEpPath = parseEndpointUrl(normalizeEndpointUrl(cfg.endpoint)).pathLower;
        const bool explicitAudioSpeech = (lowEpPath.find("/audio/speech") != std::string::npos);

        if (explicitLlamaTts || (!explicitAudioSpeech && capCache.prefersLlamaTtsPath(capKey))) {
            const std::string llamaUrl = explicitLlamaTts
                ? primaryUrl
                : (extractEndpointBaseForApi(cfg.endpoint) + "/tts");
            resp = runAudioPost(llamaUrl, buildLlamaTtsBody(), remainingBudgetMs());
        } else {
            const bool useWav = capCache.prefersWavFormat(capKey);
            resp = runAudioPost(primaryUrl, buildOaiBody(useWav ? "wav" : "pcm"), remainingBudgetMs());

            if (!resp.ok() && res.fullPcm.empty() && !callbackAborted && !useWav &&
                (resp.statusCode == 400 || resp.statusCode == 422) &&
                !isNonCapability4xxErrorBody(toLowerAscii(resp.body)) &&
                !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                if (int rem = remainingBudgetMs(); rem >= 1200) {
                    resp = runAudioPost(primaryUrl, buildOaiBody("wav"), rem);
                    if (resp.ok() && !res.fullPcm.empty()) {
                        capCache.rememberWavFormat(capKey);
                    }
                }
            }

            if (!resp.ok() && res.fullPcm.empty() && !callbackAborted && isLocalOrExternalEp &&
                !explicitAudioSpeech && (resp.statusCode == 404 || resp.statusCode == 405) &&
                !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                const std::string base = extractEndpointBaseForApi(cfg.endpoint);
                if (int rem = remainingBudgetMs(); !base.empty() && rem >= 1200) {
                    HttpResponse fb = runAudioPost(base + "/tts", buildLlamaTtsBody(), rem);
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
