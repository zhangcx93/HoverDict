#include "audio/tts_cloud.h"
#include "audio/tts_lang.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace hoverdict {

namespace {

constexpr size_t kMaxCachedFiles = 400;
constexpr uint64_t kMaxCachedBytes = 48ULL * 1024ULL * 1024ULL; // 48 MB
constexpr size_t kMaxSingleCachedAudioBytes = 16ULL * 1024ULL * 1024ULL;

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

} // namespace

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
    if (std::fabs(cfg.speed - 1.0) > 0.01) {
        char sb[24]{};
        std::snprintf(sb, sizeof(sb), "|spd=%.2f", std::clamp(cfg.speed, 0.5, 2.0));
        sig += sb;
    }
    if (std::fabs(cfg.pitch - 1.0) > 0.01) {
        char pb[24]{};
        std::snprintf(pb, sizeof(pb), "|pit=%.2f", std::clamp(cfg.pitch, 0.5, 2.0));
        sig += pb;
    }
    if (!trimAscii(cfg.style).empty()) {
        sig += "|sty=" + toLowerAscii(trimAscii(cfg.style));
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
    if (ec || sz < 48 || sz > kMaxSingleCachedAudioBytes) return false;

    std::ifstream in(path, std::ios::binary);
    if (!in.good()) return false;
    outWav.resize(static_cast<size_t>(sz));
    in.read(reinterpret_cast<char*>(outWav.data()), static_cast<std::streamsize>(sz));
    if (!in.good() || !looksLikeRiffWav(outWav)) {
        outWav.clear();
        return false;
    }
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
    return true;
}

bool writeCachedTtsWav(const std::string& cacheDirUtf8,
                       const std::string& cacheKey,
                       const std::vector<uint8_t>& wav) {
    if (cacheDirUtf8.empty() || cacheKey.empty() || wav.size() < 48 || wav.size() > kMaxSingleCachedAudioBytes) {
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

} // namespace hoverdict
