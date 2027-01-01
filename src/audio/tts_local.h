#pragma once

#include "ai/model_manager.h"
#include "audio/tts_cloud.h"
#include "common/types.h"
#include "platform/process.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

struct ResolvedAccelLaunch;

enum class LocalTtsFamily {
    Unknown = 0,
    Kokoro = 1,
    LfmAudio = 2,
    TinyVoca = 3,
    GenericLlamaTts = 4
};

struct TtsLocalConfig {
    bool enabled = false;        // True when BuiltinLocal (or ExternalLocal w/ externalTtsMode=="builtin") has an installed TTS model selected
    std::string modelId;
    std::string displayName;
    std::string alias;
    std::string modelPath;
    std::string mmprojPath;
    std::string serverExe;
    std::string accent = "us";   // "us" or "uk"
    std::string voiceHint;       // Optional explicit voice override
    double speed = 1.0;          // Speaking speed multiplier (0.5..2.0)
    ManagedLlamaConfig llamaCfg;

    bool isUsable() const {
        return enabled && !modelId.empty() && !modelPath.empty();
    }

    bool sameRuntimeTarget(const TtsLocalConfig& o) const {
        return enabled == o.enabled &&
               modelId == o.modelId &&
               modelPath == o.modelPath &&
               mmprojPath == o.mmprojPath &&
               serverExe == o.serverExe &&
               llamaCfg.accelMode == o.llamaCfg.accelMode &&
               llamaCfg.accelDevice == o.llamaCfg.accelDevice &&
               llamaCfg.cpuThreads == o.llamaCfg.cpuThreads;
    }

    static TtsLocalConfig fromAppConfig(const AppConfig& cfg,
                                        const std::vector<InstalledModel>& installed);
    static TtsLocalConfig fromAppConfig(const AppConfig& cfg,
                                        const ModelManager& modelMgr);
};

struct LocalTtsRequestPlan {
    LocalTtsFamily family = LocalTtsFamily::GenericLlamaTts;
    bool supported = true;       // False when script/language isn't supported by this model -> clean fallback to OS TTS
    std::string lang;            // BCP-47 / llama-server TTS lang tag (e.g. "en-us", "en-gb", "zh", "ja", "ko")
    std::string voice;           // Voice name (e.g. "af_heart", "bf_emma", "female", "F2", or empty for model default)
    double speed = 1.0;          // Speaking speed multiplier (0.5..2.0)
    uint32_t expectedSampleRate = 24000;
    bool forceCpuOnly = false;
    int ctxSize = 512;
};

// Pure helpers exposed for deterministic unit testing.
LocalTtsFamily detectLocalTtsFamily(const std::string& idOrNameOrPath);
LocalTtsRequestPlan planLocalTtsRequest(const TtsLocalConfig& cfg,
                                        const std::string& text,
                                        const std::string& langHint = {});
std::string buildLocalTtsPayloadJson(const LocalTtsRequestPlan& plan, const std::string& text, bool stream = true);
std::string computeLocalTtsCacheKey(const TtsLocalConfig& cfg,
                                    const LocalTtsRequestPlan& plan,
                                    const std::string& text);

// Streams PCM16 mono audio from an already-running llama-server `/tts` endpoint (with disk LRU WAV cache).
TtsStreamResult streamLocalTtsFromEndpoint(const std::string& ttsUrl,
                                           const TtsLocalConfig& cfg,
                                           const LocalTtsRequestPlan& plan,
                                           const std::string& text,
                                           TtsPcmChunkCallback onPcmChunk,
                                           const std::atomic<bool>* cancelFlag = nullptr,
                                           const std::string& cacheDirOverrideUtf8 = "",
                                           int timeoutMs = 15000);

// Lazy on-demand local neural TTS runtime powered by HoverDict's existing llama-server (`POST /tts`).
// - Consumes 0 MB RAM/VRAM at startup and when idle.
// - Checks disk LRU WAV cache BEFORE waking llama-server (0ms repeat clicks with 0 MB load).
// - Uses `-np 1` + compact `-c 512`/`1024` + `--poll 0` + `--threads-http 2` + BELOW_NORMAL priority.
// - Automatically unloads to 0 MB RAM/VRAM after 3 minutes of inactivity, system sleep, provider switch, or deletion.
class LocalTtsRuntime {
public:
    static constexpr int kDefaultTtsPort = 18083;
    static constexpr uint64_t kDefaultIdleUnloadMs = 3ULL * 60ULL * 1000ULL;

    LocalTtsRuntime() = default;
    ~LocalTtsRuntime();

    LocalTtsRuntime(const LocalTtsRuntime&) = delete;
    LocalTtsRuntime& operator=(const LocalTtsRuntime&) = delete;

    // Synthesizes & streams 16-bit mono PCM chunks via local llama-server `/tts` (with 0ms disk cache).
    // Must be called from a background worker thread (never the UI thread).
    TtsStreamResult synthesizeStream(const TtsLocalConfig& cfg,
                                     const std::string& text,
                                     TtsPcmChunkCallback onPcmChunk,
                                     const std::atomic<bool>* cancelFlag = nullptr,
                                     const std::string& cacheDirOverrideUtf8 = "",
                                     const std::string& langHint = "");

    // Signals any in-flight model startup to abort cooperatively without blocking.
    void requestAbort();

    // Immediately terminates the managed TTS llama-server process, freeing 100% of RAM/VRAM.
    void stopImmediate();

    // Unloads the managed TTS llama-server if idle for at least `idleTimeoutMs` and no request is in flight.
    // Returns true if a running process was terminated.
    bool unloadIfIdle(uint64_t nowMs, uint64_t idleTimeoutMs = kDefaultIdleUnloadMs);

    // Lock-free idle-unload eligibility check reading atomic activity/startup state (never locks mu_).
    bool shouldUnloadForIdle(uint64_t nowMs, uint64_t idleTimeoutMs = kDefaultIdleUnloadMs) const;
    uint64_t nextIdleUnloadDeadlineMs(uint64_t nowMs = 0,
                                      uint64_t idleTimeoutMs = kDefaultIdleUnloadMs) const;

    bool isRunning() const;
    int activePort() const;
    uint32_t processId() const;

private:
    bool ensureReady(const TtsLocalConfig& cfg,
                     const LocalTtsRequestPlan& plan,
                     const std::atomic<bool>* cancelFlag,
                     std::string& outTtsUrl,
                     std::string& outError);

    bool launchAndWaitLocked(const std::string& resolvedExe,
                             const std::string& resolvedModel,
                             const std::string& resolvedMmproj,
                             const std::string& alias,
                             const ManagedLlamaConfig& mlCfg,
                             const LocalTtsRequestPlan& plan,
                             const ResolvedAccelLaunch& accel,
                             const std::atomic<bool>* cancelFlag,
                             uint64_t startEpoch,
                             int& outPort,
                             std::string& outError);

    mutable std::mutex mu_;
    platform::ManagedProcess proc_;
    std::string activeModelPath_;
    std::string activeMmprojPath_;
    std::string activeAlias_;
    bool activeCpuOnly_ = false;
    int port_ = kDefaultTtsPort;
    std::atomic<uint64_t> abortEpoch_{ 0 };
    std::atomic<uint64_t> lastActivityMs_{ 0 };
    std::atomic<int> activeRequests_{ 0 };
    std::atomic<bool> starting_{ false };
};

} // namespace hoverdict
