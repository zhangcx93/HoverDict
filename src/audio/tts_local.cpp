#include "audio/tts_local.h"
#include "audio/tts_lang.h"

#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/runtime_downloader.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

namespace hoverdict {

namespace {

constexpr size_t kMaxLocalTtsAudioBytes = 16ULL * 1024ULL * 1024ULL;
constexpr int kMaxLocalTtsWaitMs = 20000;

bool containsUtf8Substr(const std::string& s, std::initializer_list<const char*> needles) {
    for (const char* n : needles) {
        if (s.find(n) != std::string::npos) return true;
    }
    return false;
}

bool hasHebrewCodepoint(const std::string& text) {
    for (size_t pos = 0; pos < text.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(text, pos);
        if (cp >= 0x0590u && cp <= 0x05FFu) return true;
    }
    return false;
}

bool isEnglishOnlyTextForLocalTts(const std::string& text) {
    const ScriptCounts sc = countScriptsUtf8(text);
    if (sc.cjk > 0 || sc.kana > 0 || sc.hangul > 0 || sc.cyrillic > 0 || sc.arabic > 0 ||
        sc.greek > 0 || sc.unspacedBrahmic > 0 || sc.otherAlpha > 0) {
        return false;
    }
    if (hasHebrewCodepoint(text) || hasTurkishSpecificChars(text)) return false;
    // Reject obvious German/Spanish/Polish/Nordic-only characters so OS TTS reads them properly
    if (containsUtf8Substr(text, { "\xC3\x9F", "\xC2\xBF", "\xC2\xA1", "\xC5\x82", "\xC5\x81", "\xC3\xB8", "\xC3\x98" })) {
        return false;
    }
    return sc.latin > 0 || !trimAscii(text).empty();
}

// Detects language tag for LFM3-Audio's 19 supported languages:
// ar, da, de, el, en, en-gb, es, fi, fr, he, it, ja, ko, nl, pl, pt, sv, tr, zh
bool detectLfmAudioLang(const std::string& text, const std::string& accent, std::string& outLang) {
    const ScriptCounts sc = countScriptsUtf8(text);
    if (sc.kana > 0) { outLang = "ja"; return true; }
    if (sc.hangul > 0 && sc.hangul >= sc.latin) { outLang = "ko"; return true; }
    if (sc.cjk > 0 && sc.cjk * 2 >= sc.latin) { outLang = "zh"; return true; }
    if (sc.arabic > 0 && sc.arabic >= sc.latin) { outLang = "ar"; return true; }
    if (hasHebrewCodepoint(text)) { outLang = "he"; return true; }
    if (sc.greek > 0 && sc.greek >= sc.latin) { outLang = "el"; return true; }
    // Cyrillic (Russian/Ukrainian) and Brahmic (Thai/Hindi) are not in LFM3's 19 languages -> OS fallback
    if (sc.cyrillic > 0 && sc.cyrillic >= sc.latin) return false;
    if (sc.unspacedBrahmic > 0) return false;

    if (hasTurkishSpecificChars(text)) { outLang = "tr"; return true; }
    if (containsUtf8Substr(text, { "\xC3\x9F", "\xC3\xA4", "\xC3\xB6", "\xC3\xBC", "\xC3\x84", "\xC3\x96", "\xC3\x9C" })) {
        outLang = "de";
        return true;
    }
    if (containsUtf8Substr(text, { "\xC3\xB1", "\xC3\x91", "\xC2\xBF", "\xC2\xA1" })) {
        outLang = "es";
        return true;
    }
    if (containsUtf8Substr(text, { "\xC3\xA3", "\xC3\xB5", "\xC3\x83", "\xC3\x95" })) {
        outLang = "pt";
        return true;
    }
    if (containsUtf8Substr(text, { "\xC5\x82", "\xC5\x81", "\xC4\x85", "\xC4\x99", "\xC5\x9B", "\xC5\xBA", "\xC5\xBC" })) {
        outLang = "pl";
        return true;
    }
    if (containsUtf8Substr(text, { "\xC3\xB8", "\xC3\x98", "\xC3\xA6", "\xC3\x86" })) {
        outLang = "da";
        return true;
    }
    if (containsUtf8Substr(text, { "\xC3\xA5", "\xC3\x85" })) {
        outLang = "sv";
        return true;
    }
    if (containsUtf8Substr(text, { "\xC5\x93", "\xC5\x92", "\xC3\xA7", "\xC3\x87", "\xC3\xA8", "\xC3\xAA", "\xC3\xA0", "\xC3\xB9" })) {
        outLang = "fr";
        return true;
    }
    outLang = (toLowerAscii(trimAscii(accent)) == "uk") ? "en-gb" : "en";
    return true;
}

ResolvedAccelLaunch makeCpuOnlyAccelLaunch(const std::string& backendLabel) {
    ResolvedAccelLaunch a;
    a.effectiveBackend = backendLabel;
    a.deviceArg = "none";
    a.effectiveGpuLayers = 0;
    a.disableMmprojOffload = true;
    a.disableOpOffload = true;
    a.flashAttnArg = "auto";
    return a;
}

int pickEfficientCpuThreads(int configuredThreads) {
    if (configuredThreads > 0) return configuredThreads;
#ifdef __APPLE__
    return 0; // buildManagedLlamaArgs handles macOS libomp single-thread safety
#else
    unsigned int hc = std::thread::hardware_concurrency();
    if (hc == 0) return 4;
    return std::clamp<int>(static_cast<int>(hc / 2u), 2, 6);
#endif
}

bool isSafeLocalVoiceName(const std::string& v) {
    if (v.empty() || v.size() > 48) return false;
    for (unsigned char c : v) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

struct ActiveTtsGuard {
    std::atomic<int>& active;
    std::atomic<uint64_t>& lastMs;
    bool clearOnExit = false;
    ActiveTtsGuard(std::atomic<int>& a, std::atomic<uint64_t>& m) : active(a), lastMs(m) {
        active.fetch_add(1, std::memory_order_acq_rel);
        lastMs.store(platform::monotonicMs(), std::memory_order_release);
    }
    ~ActiveTtsGuard() {
        lastMs.store(clearOnExit ? 0ULL : platform::monotonicMs(), std::memory_order_release);
        active.fetch_sub(1, std::memory_order_acq_rel);
    }
};

} // namespace

LocalTtsFamily detectLocalTtsFamily(const std::string& idOrNameOrPath) {
    const std::string low = toLowerAscii(trimAscii(idOrNameOrPath));
    if (low.empty()) return LocalTtsFamily::Unknown;
    if (low.find("kokoro") != std::string::npos) return LocalTtsFamily::Kokoro;
    if (low.find("lfm3-audio") != std::string::npos ||
        low.find("lfm2-audio") != std::string::npos ||
        low.find("lfm-audio") != std::string::npos) {
        return LocalTtsFamily::LfmAudio;
    }
    if (low.find("tiny-voca") != std::string::npos || low.find("tinyvoca") != std::string::npos) {
        return LocalTtsFamily::TinyVoca;
    }
    if (isTtsModelName(low)) return LocalTtsFamily::GenericLlamaTts;
    return LocalTtsFamily::GenericLlamaTts;
}

TtsLocalConfig TtsLocalConfig::fromAppConfig(const AppConfig& cfg,
                                             const std::vector<InstalledModel>& installed) {
    TtsLocalConfig out;
    out.accent = (toLowerAscii(trimAscii(cfg.ttsAccent)) == "uk") ? "uk" : "us";
    const AiProvider prov = cfg.ai.effectiveProvider();
    const bool allowLocal = (prov == AiProvider::BuiltinLocal) ||
                            (prov == AiProvider::ExternalLocal &&
                             toLowerAscii(trimAscii(cfg.ai.externalTtsMode)) == "builtin");
    if (!allowLocal) return out;
    const std::string wantId = trimAscii(cfg.ai.activeTtsModelId);
    if (wantId.empty()) return out;

    for (const auto& m : installed) {
        if (m.id == wantId && m.role == ModelRole::TextToSpeech && !m.modelPath.empty()) {
            out.enabled = true;
            out.modelId = m.id;
            out.displayName = m.displayName;
            out.alias = m.alias.empty() ? m.id : m.alias;
            out.modelPath = m.modelPath;
            out.mmprojPath = m.mmprojPath;
            out.serverExe = cfg.ai.managedLlama.serverExe.empty()
                ? platform::defaultLlamaServerRelPath()
                : cfg.ai.managedLlama.serverExe;
            out.llamaCfg = cfg.ai.managedLlama;
            LocalTtsFamily fam = detectLocalTtsFamily(m.id);
            if (fam == LocalTtsFamily::Unknown || fam == LocalTtsFamily::GenericLlamaTts) {
                const LocalTtsFamily f2 = detectLocalTtsFamily(m.displayName);
                fam = (f2 != LocalTtsFamily::Unknown && f2 != LocalTtsFamily::GenericLlamaTts)
                    ? f2 : detectLocalTtsFamily(m.modelPath);
            }
            if (fam == LocalTtsFamily::Kokoro) {
                out.voiceHint = trimAscii(cfg.ai.localTtsVoiceKokoro);
                out.speed = std::clamp(cfg.ai.localTtsSpeedKokoro, 0.5, 2.0);
            } else if (fam == LocalTtsFamily::LfmAudio) {
                out.voiceHint = trimAscii(cfg.ai.localTtsVoiceLfm);
                out.speed = std::clamp(cfg.ai.localTtsSpeedLfm, 0.5, 2.0);
            } else if (fam == LocalTtsFamily::TinyVoca) {
                out.voiceHint = trimAscii(cfg.ai.localTtsVoiceTinyVoca);
                out.speed = std::clamp(cfg.ai.localTtsSpeedTinyVoca, 0.5, 2.0);
            } else {
                out.voiceHint = trimAscii(cfg.ai.localTtsVoiceCustom);
                out.speed = std::clamp(cfg.ai.localTtsSpeedCustom, 0.5, 2.0);
            }
            return out;
        }
    }
    return out;
}

TtsLocalConfig TtsLocalConfig::fromAppConfig(const AppConfig& cfg, const ModelManager& modelMgr) {
    const AiProvider prov = cfg.ai.effectiveProvider();
    const bool allowLocal = (prov == AiProvider::BuiltinLocal) ||
                            (prov == AiProvider::ExternalLocal &&
                             toLowerAscii(trimAscii(cfg.ai.externalTtsMode)) == "builtin");
    if (!allowLocal || trimAscii(cfg.ai.activeTtsModelId).empty()) {
        TtsLocalConfig empty;
        empty.accent = (toLowerAscii(trimAscii(cfg.ttsAccent)) == "uk") ? "uk" : "us";
        return empty;
    }
    return fromAppConfig(cfg, modelMgr.scanInstalledModels());
}

LocalTtsRequestPlan planLocalTtsRequest(const TtsLocalConfig& cfg,
                                        const std::string& text,
                                        const std::string& langHint) {
    LocalTtsRequestPlan plan;
    auto detectSpecific = [](const std::string& s) {
        LocalTtsFamily f = detectLocalTtsFamily(s);
        return (f == LocalTtsFamily::Kokoro || f == LocalTtsFamily::LfmAudio || f == LocalTtsFamily::TinyVoca)
            ? f : LocalTtsFamily::Unknown;
    };
    plan.family = detectSpecific(cfg.modelId);
    if (plan.family == LocalTtsFamily::Unknown) plan.family = detectSpecific(cfg.displayName);
    if (plan.family == LocalTtsFamily::Unknown) {
        const size_t slash = cfg.modelPath.find_last_of("/\\");
        const std::string base = (slash == std::string::npos) ? cfg.modelPath : cfg.modelPath.substr(slash + 1);
        plan.family = detectLocalTtsFamily(base);
    }
    plan.expectedSampleRate = 24000;
    plan.speed = std::round(std::clamp(cfg.speed, 0.5, 2.0) * 100.0) / 100.0;

    const bool isUk = (toLowerAscii(trimAscii(cfg.accent)) == "uk");
    const std::string hint = trimAscii(cfg.voiceHint);
    const TtsLanguageInfo resolved = resolveTtsLanguage(text, langHint, cfg.accent);
    const bool hasExplicitHint = !normalizeLanguageHintTag(langHint).empty();

    switch (plan.family) {
        case LocalTtsFamily::Kokoro:
            plan.ctxSize = 512;
            plan.forceCpuOnly = false;
            plan.supported = (resolved.shortLang == "en") && isEnglishOnlyTextForLocalTts(text);
            if (isSafeLocalVoiceName(hint)) {
                plan.voice = hint;
                const std::string lowV = toLowerAscii(hint);
                if (lowV.rfind("bf_", 0) == 0 || lowV.rfind("bm_", 0) == 0) {
                    plan.lang = "en-gb";
                } else if (lowV.rfind("af_", 0) == 0 || lowV.rfind("am_", 0) == 0) {
                    plan.lang = "en-us";
                } else {
                    plan.lang = isUk ? "en-gb" : "en-us";
                }
            } else {
                plan.lang = isUk ? "en-gb" : "en-us";
                plan.voice = isUk ? "bf_emma" : "af_heart";
            }
            break;

        case LocalTtsFamily::TinyVoca:
            plan.ctxSize = 512;
            plan.forceCpuOnly = true; // 25 MB / 31 ms on pure CPU -> 0 MB VRAM!
            plan.supported = (resolved.shortLang == "en") && isEnglishOnlyTextForLocalTts(text);
            plan.lang = "en-us";
            plan.voice = isSafeLocalVoiceName(hint) ? hint : "F2";
            break;

        case LocalTtsFamily::LfmAudio:
            plan.ctxSize = 1024;
            plan.forceCpuOnly = false;
            if (hasExplicitHint) {
                plan.supported = !resolved.lfmLang.empty();
                plan.lang = resolved.lfmLang;
            } else {
                plan.supported = detectLfmAudioLang(text, cfg.accent, plan.lang);
            }
            plan.voice = isSafeLocalVoiceName(hint) ? hint : "female";
            break;

        case LocalTtsFamily::GenericLlamaTts:
        case LocalTtsFamily::Unknown:
        default:
            plan.ctxSize = 1024;
            plan.forceCpuOnly = false;
            plan.supported = true;
            if (hasExplicitHint && !resolved.lfmLang.empty()) {
                plan.lang = resolved.lfmLang;
            } else if (!detectLfmAudioLang(text, cfg.accent, plan.lang)) {
                plan.lang = isUk ? "en-gb" : "en-us";
            }
            if (isSafeLocalVoiceName(hint)) plan.voice = hint;
            break;
    }
    return plan;
}

std::string buildLocalTtsPayloadJson(const LocalTtsRequestPlan& plan, const std::string& text, bool stream) {
    JsonValue payload = JsonValue::object();
    payload["input"] = text;
    if (!plan.lang.empty()) payload["lang"] = plan.lang;
    if (!plan.voice.empty()) payload["voice"] = plan.voice;
    if (std::fabs(plan.speed - 1.0) > 0.01) {
        payload["speed"] = std::round(std::clamp(plan.speed, 0.5, 2.0) * 100.0) / 100.0;
    }
    payload["response_format"] = "pcm16";
    if (stream) payload["stream"] = true;
    return payload.dump();
}

std::string computeLocalTtsCacheKey(const TtsLocalConfig& cfg,
                                    const LocalTtsRequestPlan& plan,
                                    const std::string& text) {
    std::string sig = "local_tts|" +
                      toLowerAscii(trimAscii(cfg.modelId)) + "|" +
                      toLowerAscii(trimAscii(plan.lang)) + "|" +
                      toLowerAscii(trimAscii(plan.voice)) + "|";
    if (std::fabs(plan.speed - 1.0) > 0.01) {
        char sb[24]{};
        std::snprintf(sb, sizeof(sb), "spd=%.2f|", std::clamp(plan.speed, 0.5, 2.0));
        sig += sb;
    }
    sig += text;
    return computeTtsCacheKeyFromSignature(sig);
}

TtsStreamResult streamLocalTtsFromEndpoint(const std::string& ttsUrl,
                                           const TtsLocalConfig& cfg,
                                           const LocalTtsRequestPlan& plan,
                                           const std::string& text,
                                           TtsPcmChunkCallback onPcmChunk,
                                           const std::atomic<bool>* cancelFlag,
                                           const std::string& cacheDirOverrideUtf8,
                                           int timeoutMs) {
    TtsStreamResult res;
    if (ttsUrl.empty() || trimAscii(text).empty()) {
        res.error = "Local TTS endpoint or text empty";
        return res;
    }
    if (!plan.supported) {
        res.unsupportedLanguage = true;
        res.error = "Language not supported by selected local TTS model";
        return res;
    }
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    const uint64_t t0 = platform::monotonicMs();
    const std::string cacheDir = cacheDirOverrideUtf8.empty() ? defaultTtsCacheDirUtf8() : cacheDirOverrideUtf8;
    const std::string cacheKey = computeLocalTtsCacheKey(cfg, plan, text);

    // 1. Instant 0ms disk LRU WAV cache hit
    std::vector<uint8_t> cachedWav;
    if (tryReadCachedTtsWav(cacheDir, cacheKey, cachedWav)) {
        uint32_t sr = plan.expectedSampleRate;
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

    const std::string body = buildLocalTtsPayloadJson(plan, text, true);
    uint32_t sampleRate = plan.expectedSampleRate > 0 ? plan.expectedSampleRate : 24000u;
    bool callbackAborted = false;
    bool checkedContainer = false;
    bool strippingWavHeader = false;
    std::vector<uint8_t> wavHeaderBuf;
    std::vector<uint8_t> oddCarry;

    auto emitAlignedPcm = [&](const uint8_t* ptr, size_t len) -> bool {
        if (!ptr || len == 0) return true;
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            res.cancelled = true;
            return false;
        }
        std::vector<uint8_t> buf;
        const uint8_t* sendPtr = ptr;
        size_t sendLen = len;
        if (!oddCarry.empty() || (len & 1u) != 0) {
            buf.reserve(oddCarry.size() + len);
            if (!oddCarry.empty()) {
                buf.insert(buf.end(), oddCarry.begin(), oddCarry.end());
                oddCarry.clear();
            }
            buf.insert(buf.end(), ptr, ptr + len);
            if ((buf.size() & 1u) != 0) {
                oddCarry.push_back(buf.back());
                buf.pop_back();
            }
            sendPtr = buf.data();
            sendLen = buf.size();
        }
        if (sendLen == 0) return true;
        if (res.fullPcm.size() + sendLen > kMaxLocalTtsAudioBytes) return false;
        if (res.ttfaMs <= 0.0) {
            res.ttfaMs = static_cast<double>(platform::monotonicMs() - t0);
        }
        res.sampleRate = sampleRate;
        res.fullPcm.insert(res.fullPcm.end(), sendPtr, sendPtr + sendLen);
        if (onPcmChunk && !onPcmChunk(sendPtr, sendLen, sampleRate)) {
            callbackAborted = true;
            return false;
        }
        return true;
    };

    HttpResponse resp = httpPostJsonStream(
        ttsUrl, body, "", std::max(2000, timeoutMs),
        [&](const char* data, size_t len) -> bool {
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
            if (!data || len == 0) return true;
            const auto* bytes = reinterpret_cast<const uint8_t*>(data);

            // Detect if server unexpectedly returned a RIFF/WAVE container instead of raw PCM16
            if (!checkedContainer) {
                wavHeaderBuf.insert(wavHeaderBuf.end(), bytes, bytes + len);
                if (wavHeaderBuf.size() < 12) return true;
                checkedContainer = true;
                if (std::memcmp(wavHeaderBuf.data(), "RIFF", 4) == 0 &&
                    std::memcmp(wavHeaderBuf.data() + 8, "WAVE", 4) == 0) {
                    strippingWavHeader = true;
                } else {
                    std::vector<uint8_t> first = std::move(wavHeaderBuf);
                    wavHeaderBuf.clear();
                    return emitAlignedPcm(first.data(), first.size());
                }
            } else if (strippingWavHeader) {
                wavHeaderBuf.insert(wavHeaderBuf.end(), bytes, bytes + len);
            }

            if (strippingWavHeader) {
                if (wavHeaderBuf.size() < 44) return true;
                uint32_t wavSr = sampleRate;
                size_t dataOff = 0, dataSz = 0;
                if (parseWavPcm16Mono(wavHeaderBuf, wavSr, dataOff, dataSz)) {
                    sampleRate = wavSr;
                    strippingWavHeader = false;
                    size_t avail = wavHeaderBuf.size() - dataOff;
                    std::vector<uint8_t> tail;
                    if (avail > 0) {
                        tail.assign(wavHeaderBuf.begin() + static_cast<std::ptrdiff_t>(dataOff), wavHeaderBuf.end());
                    }
                    wavHeaderBuf.clear();
                    return tail.empty() ? true : emitAlignedPcm(tail.data(), tail.size());
                }
                // Wait up to 256 bytes for extended fmt/LIST chunks; otherwise abort WAV strip
                if (wavHeaderBuf.size() > 256) {
                    strippingWavHeader = false;
                    std::vector<uint8_t> raw = std::move(wavHeaderBuf);
                    wavHeaderBuf.clear();
                    return emitAlignedPcm(raw.data(), raw.size());
                }
                return true;
            }

            return emitAlignedPcm(bytes, len);
        },
        cancelFlag);

    if (resp.ok() && !callbackAborted && !wavHeaderBuf.empty() && !strippingWavHeader) {
        emitAlignedPcm(wavHeaderBuf.data(), wavHeaderBuf.size());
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
        res.error = !resp.error.empty() ? resp.error : ("HTTP " + std::to_string(resp.statusCode));
        return res;
    }
    if (res.fullPcm.size() < 32) {
        res.error = "Local TTS returned empty audio";
        return res;
    }

    writeCachedTtsWav(cacheDir, cacheKey,
                      buildWavFromPcm16Mono(res.fullPcm.data(), res.fullPcm.size(), res.sampleRate));
    res.ok = true;
    return res;
}

LocalTtsRuntime::~LocalTtsRuntime() {
    stopImmediate();
}

bool LocalTtsRuntime::launchAndWaitLocked(const std::string& resolvedExe,
                                          const std::string& resolvedModel,
                                          const std::string& resolvedMmproj,
                                          const std::string& alias,
                                          const ManagedLlamaConfig& mlCfg,
                                          const LocalTtsRequestPlan& plan,
                                          const ResolvedAccelLaunch& accel,
                                          const std::atomic<bool>* cancelFlag,
                                          uint64_t startEpoch,
                                          int& outPort,
                                          std::string& outError) {
    auto isCancelled = [&]() {
        return abortEpoch_.load(std::memory_order_acquire) != startEpoch ||
               (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    };

    if (proc_.isAlive()) proc_.terminate(600);

    int chosenPort = kDefaultTtsPort;
    for (int candidate = kDefaultTtsPort; candidate <= kDefaultTtsPort + 10; ++candidate) {
        if (candidate == mlCfg.port || candidate == mlCfg.translatePort || candidate == 18082) continue;
        if (!LocalRuntimeManager::isLocalPortListening(candidate)) {
            chosenPort = candidate;
            break;
        }
    }

    ManagedLlamaLaunchParams launchParams;
    launchParams.modelPath = resolvedModel;
    launchParams.mmprojPath = resolvedMmproj;
    launchParams.alias = alias;
    launchParams.port = chosenPort;
    launchParams.ctxSize = plan.ctxSize;
    launchParams.cpuThreads = (accel.effectiveGpuLayers == 0)
        ? pickEfficientCpuThreads(mlCfg.cpuThreads)
        : mlCfg.cpuThreads;

    platform::ProcessLaunchOptions opts;
    opts.exePathUtf8 = resolvedExe;
    opts.args = buildManagedLlamaArgs(launchParams, accel);
    opts.workingDirUtf8 = pathToUtf8(fsPathFromUtf8(resolvedExe).parent_path());
    opts.lowPriority = true;
    opts.killOnParentExit = true;
    opts.applyLlamaEnv = true;

    if (isCancelled()) { outError = "Cancelled"; return false; }

    std::string startErr;
    if (!proc_.start(opts, startErr)) {
        outError = "Failed to start local TTS runtime: " + startErr;
        return false;
    }

    logInfo("LocalTtsRuntime: launched " + alias + " on port " + std::to_string(chosenPort) +
            " [" + accel.effectiveBackend + ", -c " + std::to_string(plan.ctxSize) + ", -np 1]");

    const uint64_t deadline = platform::monotonicMs() + static_cast<uint64_t>(kMaxLocalTtsWaitMs);
    bool healthy = false;
    while (platform::monotonicMs() < deadline) {
        if (isCancelled()) {
            proc_.terminate(500);
            outError = "Cancelled";
            return false;
        }
        if (!proc_.isAlive()) {
            outError = "Local TTS runtime exited during model load";
            return false;
        }
        if (LocalRuntimeManager::waitUntilHealthy(chosenPort, 300, cancelFlag, &proc_)) {
            healthy = true;
            break;
        }
    }

    if (!healthy) {
        proc_.terminate(600);
        outError = "Timed out waiting for local TTS model to load";
        return false;
    }

    outPort = chosenPort;
    return true;
}

bool LocalTtsRuntime::ensureReady(const TtsLocalConfig& cfg,
                                  const LocalTtsRequestPlan& plan,
                                  const std::atomic<bool>* cancelFlag,
                                  std::string& outTtsUrl,
                                  std::string& outError) {
    outError.clear();
    const uint64_t startEpoch = abortEpoch_.load(std::memory_order_acquire);
    auto isCancelled = [&]() {
        return abortEpoch_.load(std::memory_order_acquire) != startEpoch ||
               (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    };

    const std::string resolvedModel = resolvePathUtf8(cfg.modelPath);
    const std::string resolvedMmproj = cfg.mmprojPath.empty() ? std::string{} : resolvePathUtf8(cfg.mmprojPath);
    const std::string alias = cfg.alias.empty() ? cfg.modelId : cfg.alias;

    if (resolvedModel.empty() || !fileExistsUtf8(resolvedModel)) {
        outError = "Local TTS model file missing on disk: " + cfg.displayName;
        return false;
    }

    // Fast path: already warm and healthy for the exact same model
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (proc_.isAlive() &&
            activeModelPath_ == resolvedModel &&
            activeMmprojPath_ == resolvedMmproj &&
            activeCpuOnly_ == plan.forceCpuOnly &&
            LocalRuntimeManager::isLocalPortListening(port_)) {
            outTtsUrl = "http://127.0.0.1:" + std::to_string(port_) + "/tts";
            return true;
        }
    }

    struct StartingReset {
        std::atomic<bool>& flag;
        explicit StartingReset(std::atomic<bool>& f) : flag(f) { flag.store(true, std::memory_order_release); }
        ~StartingReset() { flag.store(false, std::memory_order_release); }
    } startingGuard(starting_);

    std::string serverExeCfg = cfg.serverExe.empty() ? platform::defaultLlamaServerRelPath() : cfg.serverExe;
    std::string dlErr;
    if (!ensureLlamaRuntimeInstalled(serverExeCfg, cancelFlag, nullptr, dlErr)) {
        outError = dlErr.empty() ? "Built-in llama-server runtime unavailable" : dlErr;
        return false;
    }
    if (isCancelled()) { outError = "Cancelled"; return false; }

    std::string resolvedExe = resolvePathUtf8(serverExeCfg);
#ifdef __APPLE__
    if (!fileExistsUtf8(resolvedExe)) {
        if (fileExistsUtf8("/opt/homebrew/bin/llama-server")) resolvedExe = "/opt/homebrew/bin/llama-server";
        else if (fileExistsUtf8("/usr/local/bin/llama-server")) resolvedExe = "/usr/local/bin/llama-server";
    }
#endif

    ManagedLlamaConfig mlCfg = cfg.llamaCfg;
    applyIdealManagedLlamaDefaults(mlCfg);

    ResolvedAccelLaunch accel;
    if (plan.forceCpuOnly) {
        accel = makeCpuOnlyAccelLaunch("CPU");
    } else {
        HardwareAccelInventory inv;
        if (!LocalRuntimeManager::tryGetCachedHardwareAccel(serverExeCfg, inv)) {
            inv = LocalRuntimeManager::probeHardwareAccel(serverExeCfg, cancelFlag);
        }
        if (isCancelled()) { outError = "Cancelled"; return false; }
        accel = resolveAccelLaunch(mlCfg, /*isTranslateSlot=*/false, inv);
    }

    std::lock_guard<std::mutex> lk(mu_);
    if (isCancelled()) { outError = "Cancelled"; return false; }

    if (proc_.isAlive() &&
        activeModelPath_ == resolvedModel &&
        activeMmprojPath_ == resolvedMmproj &&
        activeCpuOnly_ == plan.forceCpuOnly &&
        LocalRuntimeManager::isLocalPortListening(port_)) {
        outTtsUrl = "http://127.0.0.1:" + std::to_string(port_) + "/tts";
        return true;
    }

    int chosenPort = kDefaultTtsPort;
    bool ok = launchAndWaitLocked(resolvedExe, resolvedModel, resolvedMmproj, alias,
                                  mlCfg, plan, accel, cancelFlag, startEpoch, chosenPort, outError);

    // Safe automatic CPU fallback if GPU launch fails (e.g. VRAM exhausted by large primary VLM)
    if (!ok && !isCancelled() && !plan.forceCpuOnly && accel.effectiveGpuLayers > 0) {
        logWarn("LocalTtsRuntime: GPU launch failed (" + outError + "); retrying on CPU (0 MB VRAM)");
        ResolvedAccelLaunch cpuFallback = makeCpuOnlyAccelLaunch("CPU (VRAM fallback)");
        outError.clear();
        ok = launchAndWaitLocked(resolvedExe, resolvedModel, resolvedMmproj, alias,
                                 mlCfg, plan, cpuFallback, cancelFlag, startEpoch, chosenPort, outError);
    }
    if (!ok) return false;

    port_ = chosenPort;
    activeModelPath_ = resolvedModel;
    activeMmprojPath_ = resolvedMmproj;
    activeAlias_ = alias;
    activeCpuOnly_ = plan.forceCpuOnly;
    lastActivityMs_.store(platform::monotonicMs(), std::memory_order_release);
    outTtsUrl = "http://127.0.0.1:" + std::to_string(port_) + "/tts";
    return true;
}

TtsStreamResult LocalTtsRuntime::synthesizeStream(const TtsLocalConfig& cfg,
                                                  const std::string& text,
                                                  TtsPcmChunkCallback onPcmChunk,
                                                  const std::atomic<bool>* cancelFlag,
                                                  const std::string& cacheDirOverrideUtf8,
                                                  const std::string& langHint) {
    TtsStreamResult res;
    if (!cfg.isUsable() || trimAscii(text).empty()) {
        res.error = "Local TTS not configured";
        return res;
    }
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    const LocalTtsRequestPlan plan = planLocalTtsRequest(cfg, text, langHint);
    if (!plan.supported) {
        res.unsupportedLanguage = true;
        res.error = "Language not supported by " + cfg.displayName;
        return res;
    }

    // Check 0ms disk LRU WAV cache BEFORE waking llama-server so repeat clicks consume 0 MB RAM/VRAM!
    const uint64_t t0 = platform::monotonicMs();
    const std::string cacheDir = cacheDirOverrideUtf8.empty() ? defaultTtsCacheDirUtf8() : cacheDirOverrideUtf8;
    const std::string cacheKey = computeLocalTtsCacheKey(cfg, plan, text);
    std::vector<uint8_t> cachedWav;
    if (tryReadCachedTtsWav(cacheDir, cacheKey, cachedWav)) {
        uint32_t sr = plan.expectedSampleRate;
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

    ActiveTtsGuard actGuard(activeRequests_, lastActivityMs_);
    std::string ttsUrl, readyErr;
    if (!ensureReady(cfg, plan, cancelFlag, ttsUrl, readyErr)) {
        if (!isRunning()) actGuard.clearOnExit = true;
        res.cancelled = (readyErr == "Cancelled") ||
                        (cancelFlag && cancelFlag->load(std::memory_order_acquire));
        res.error = readyErr;
        res.totalMs = static_cast<double>(platform::monotonicMs() - t0);
        return res;
    }

    res = streamLocalTtsFromEndpoint(ttsUrl, cfg, plan, text, onPcmChunk, cancelFlag, cacheDir, 15000);

    // One clean recovery retry if the warm TTS server unexpectedly died between idle requests
    if (!res.ok && !res.cancelled && res.fullPcm.empty() && !isRunning() &&
        !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
        logWarn("LocalTtsRuntime: server exited unexpectedly (" + res.error + "); restarting once");
        if (ensureReady(cfg, plan, cancelFlag, ttsUrl, readyErr)) {
            res = streamLocalTtsFromEndpoint(ttsUrl, cfg, plan, text, onPcmChunk, cancelFlag, cacheDir, 15000);
        }
    }
    return res;
}

void LocalTtsRuntime::requestAbort() {
    abortEpoch_.fetch_add(1, std::memory_order_acq_rel);
}

void LocalTtsRuntime::stopImmediate() {
    abortEpoch_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lk(mu_);
    if (proc_.isAlive()) {
        logInfo("LocalTtsRuntime: unloading on-demand TTS model (freeing RAM/VRAM)");
        proc_.terminate(800);
    }
    activeModelPath_.clear();
    activeMmprojPath_.clear();
    activeAlias_.clear();
    activeCpuOnly_ = false;
    lastActivityMs_.store(0, std::memory_order_release);
}

bool LocalTtsRuntime::shouldUnloadForIdle(uint64_t nowMs, uint64_t idleTimeoutMs) const {
    const uint64_t lastMs = lastActivityMs_.load(std::memory_order_acquire);
    return shouldUnloadManagedLlamaForIdle(
        lastMs != 0, false, starting_.load(std::memory_order_acquire),
        activeRequests_.load(std::memory_order_acquire), lastMs, nowMs, idleTimeoutMs);
}

uint64_t LocalTtsRuntime::nextIdleUnloadDeadlineMs(uint64_t nowMs, uint64_t idleTimeoutMs) const {
    const bool starting = starting_.load(std::memory_order_acquire);
    const bool running = isRunning();
    return nextManagedLlamaIdleDeadlineMs(
        running, false, starting, activeRequests_.load(std::memory_order_acquire),
        lastActivityMs_.load(std::memory_order_acquire),
        nowMs > 0 ? nowMs : platform::monotonicMs(), idleTimeoutMs);
}

bool LocalTtsRuntime::unloadIfIdle(uint64_t nowMs, uint64_t idleTimeoutMs) {
    if (!shouldUnloadForIdle(nowMs, idleTimeoutMs) || !isRunning()) {
        return false;
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (!proc_.isAlive() || activeRequests_.load(std::memory_order_acquire) > 0) return false;
    const uint64_t lastMs = lastActivityMs_.load(std::memory_order_acquire);
    if (lastMs == 0 || nowMs < lastMs || (nowMs - lastMs) < idleTimeoutMs) return false;
    logInfo("LocalTtsRuntime: idle for " +
            std::to_string(std::max<uint64_t>(1ULL, idleTimeoutMs / 60000ULL)) +
            " min — unloading TTS model to 0 MB RAM/VRAM");
    proc_.terminate(800);
    activeModelPath_.clear();
    activeMmprojPath_.clear();
    activeAlias_.clear();
    activeCpuOnly_ = false;
    lastActivityMs_.store(0, std::memory_order_release);
    return true;
}

bool LocalTtsRuntime::isRunning() const {
    std::lock_guard<std::mutex> lk(mu_);
    return proc_.isAlive();
}

int LocalTtsRuntime::activePort() const {
    std::lock_guard<std::mutex> lk(mu_);
    return port_;
}

uint32_t LocalTtsRuntime::processId() const {
    std::lock_guard<std::mutex> lk(mu_);
    return proc_.processId();
}

} // namespace hoverdict
