#pragma once

#include "common/types.h"
#include "platform/process.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

struct DetectedLocalRuntime {
    bool found = false;
    bool isOllama = false;
    std::string runtimeName; // "Ollama", "LM Studio", "llama-server"
    std::string endpoint;    // OpenAI-compatible /v1/chat/completions URL
    std::string suggestedVlmModel;
    std::string suggestedAsrModel;
    std::string suggestedTtsModel;
    std::vector<std::string> models;
};

struct ComputeDeviceInfo {
    std::string id;          // e.g. "Vulkan0", "CUDA0", "Metal0", "HTP0", "OpenVINO_NPU"
    std::string description; // e.g. "NVIDIA GeForce RTX 4090 (24138 MiB, 23370 MiB free)"
    bool isGpu = false;
    bool isNpu = false;
};

struct HardwareAccelInventory {
    bool probed = false;
    std::vector<ComputeDeviceInfo> runtimeDevices; // Reported by `llama-server --list-devices`
    std::vector<std::string> systemNpuNames;       // Reported by host OS NPU probe

    bool hasRuntimeGpu() const {
        for (const auto& d : runtimeDevices) if (d.isGpu) return true;
        return false;
    }
    bool hasRuntimeNpu() const {
        for (const auto& d : runtimeDevices) if (d.isNpu) return true;
        return false;
    }
    bool hasSystemNpu() const { return !systemNpuNames.empty(); }

    int bestGpuIndex() const;

    std::string primaryGpuId() const {
        int idx = bestGpuIndex();
        return (idx >= 0 && static_cast<size_t>(idx) < runtimeDevices.size()) ? runtimeDevices[static_cast<size_t>(idx)].id : std::string{};
    }
    std::string primaryGpuDesc() const {
        int idx = bestGpuIndex();
        return (idx >= 0 && static_cast<size_t>(idx) < runtimeDevices.size()) ? runtimeDevices[static_cast<size_t>(idx)].description : std::string{};
    }
    std::string primaryNpuId() const {
        for (const auto& d : runtimeDevices) if (d.isNpu) return d.id;
        return {};
    }
    std::string primaryNpuDesc() const {
        for (const auto& d : runtimeDevices) if (d.isNpu) return d.description;
        if (!systemNpuNames.empty()) return systemNpuNames[0];
        return {};
    }
};

struct ResolvedAccelLaunch {
    std::string effectiveBackend;   // "GPU", "NPU", "CPU", "CPU (GPU fallback)", "CPU (NPU fallback)", "Auto"
    std::string deviceArg;          // Value for --device (empty = omit --device, "none" = pure CPU)
    int effectiveGpuLayers = 99;
    bool disableMmprojOffload = false;
    bool disableOpOffload = false;
    std::string flashAttnArg = "auto";
    std::string warning;
};

// Pure helpers exposed for unit testing
void applyIdealManagedLlamaDefaults(ManagedLlamaConfig& m);
std::vector<ComputeDeviceInfo> parseLlamaListDevicesOutput(const std::string& output);
bool shouldProbeHardwareBeforeLaunch(const ManagedLlamaConfig& cfg, bool hasCachedInventory);
ResolvedAccelLaunch resolveAccelLaunch(const ManagedLlamaConfig& cfg,
                                       bool isTranslateSlot,
                                       const HardwareAccelInventory& inv);
std::string inferExternalServerLabel(const std::string& endpoint);
bool ollamaModelNameMatches(const std::string& installedName, const std::string& configuredName);
uint64_t nextManagedLlamaIdleDeadlineMs(bool hasRunningProcess,
                                        bool inStandby,
                                        bool startupInProgress,
                                        int activeRequests,
                                        uint64_t lastActivityMs,
                                        uint64_t nowMs,
                                        uint64_t idleTimeoutMs);
inline bool shouldUnloadManagedLlamaForIdle(bool hasRunningProcess,
                                            bool inStandby,
                                            bool startupInProgress,
                                            int activeRequests,
                                            uint64_t lastActivityMs,
                                            uint64_t nowMs,
                                            uint64_t idleTimeoutMs) {
    if (!hasRunningProcess || lastActivityMs == 0 || nowMs < lastActivityMs) return false;
    const uint64_t dl = nextManagedLlamaIdleDeadlineMs(
        hasRunningProcess, inStandby, startupInProgress, activeRequests, lastActivityMs, nowMs, idleTimeoutMs);
    return dl != 0 && dl <= nowMs;
}

struct ManagedLlamaLaunchParams {
    std::string modelPath;
    std::string mmprojPath;
    std::string alias;
    int port = 18080;
    int ctxSize = 4096;
    int cpuThreads = 0;
    // Disable llama-server's default 8 GiB host-RAM evicted-slot prompt archive (single-slot `--parallel 1`
    // retains full in-slot VRAM KV prefix reuse via `--cache-prompt` with zero host RAM growth).
    int cacheRamMiB = 0;
    // Bound per-slot recurrent/SWA checkpoints (llama-server defaults to 32): 4 preserves instant
    // system-prompt prefix reuse on hybrid models (Qwen3.5) with 8x lower memory; 0 for pure ASR.
    int ctxCheckpoints = 4;
    // Optional explicit batch thread cap (`-tb`). When 0, `-tb` is omitted (unless `forceSingleCpuThread` is true).
    int cpuBatchThreads = 0;
};

// Cross-platform CLI argument builder for managed llama-server (includes --poll 0 and
// --threads-http 2 on all platforms for minimal standby wakeups and thread footprint).
std::vector<std::string> buildManagedLlamaArgs(const ManagedLlamaLaunchParams& params,
                                               const ResolvedAccelLaunch& accel,
                                               bool forceSingleCpuThread =
#ifdef __APPLE__
                                                   true
#else
                                                   false
#endif
);

#ifdef _WIN32
// Builds a sorted Unicode environment block (CreateProcessW CREATE_UNICODE_ENVIRONMENT)
// injecting GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1 unless explicitly configured by the user,
// preventing Windows WDDM host-visible BAR aperture contention and DWM freezes during VRAM upload.
std::vector<wchar_t> buildManagedLlamaEnvBlock(const std::vector<std::wstring>& baseEntries);
#elif defined(__APPLE__)
// Builds macOS child environment entries for managed llama-server, injecting
// GGML_METAL_NO_RESIDENCY=1 (prevents libggml-metal's 200Hz background residency-set
// polling thread from waking the CPU/GPU continuously on standby), GGML_BACKEND_PATH when
// bundled plugins sit next to llama-server, and OpenMP single-thread safety.
std::vector<std::string> buildMacManagedLlamaEnvEntries(const std::vector<std::string>& baseEntries,
                                                        const std::vector<std::string>& args,
                                                        const std::string& resolvedExePathUtf8 = "");
#endif

// Manages up to two optional local llama-server processes (Primary/Vision + Split Translator),
// auto-killed on exit, and auto-discovers running Ollama / LM Studio / external local servers.
// 100% non-blocking with fast (<50ms) cooperative cancellation.
class LocalRuntimeManager {
public:
    using StatusCallback = std::function<void(bool ready, const std::string& statusText)>;
    static constexpr uint64_t kDefaultIdleUnloadMs = 10ULL * 60ULL * 1000ULL;

    // RAII guard marking an in-flight local AI request so idle unload never interrupts inference
    // and resets the idle timer both when the request starts and when it completes.
    class ScopedActivityGuard {
    public:
        explicit ScopedActivityGuard(LocalRuntimeManager* mgr) : mgr_(mgr) {
            if (mgr_) mgr_->beginActivity();
        }
        ~ScopedActivityGuard() {
            if (mgr_) mgr_->endActivity();
        }
        ScopedActivityGuard(const ScopedActivityGuard&) = delete;
        ScopedActivityGuard& operator=(const ScopedActivityGuard&) = delete;
    private:
        LocalRuntimeManager* mgr_ = nullptr;
    };

    LocalRuntimeManager() = default;
    ~LocalRuntimeManager();

    LocalRuntimeManager(const LocalRuntimeManager&) = delete;
    LocalRuntimeManager& operator=(const LocalRuntimeManager&) = delete;

    // Probes external user-run local servers (Ollama 11434, LM Studio 1234, custom OpenAI port 8080).
    static DetectedLocalRuntime probeExternalServers(const std::atomic<bool>* cancelFlag = nullptr);

    // Probes a specific OpenAI-compatible endpoint (derives /v1/models from /v1/chat/completions).
    static DetectedLocalRuntime probeEndpointModels(const std::string& chatCompletionsEndpoint,
                                                    const std::string& apiKey = "",
                                                    const std::atomic<bool>* cancelFlag = nullptr);

    // Probes runtime compute devices (`llama-server --list-devices`) + host OS NPUs.
    // Deduplicates concurrent in-flight probes for the same executable and caches results.
    static HardwareAccelInventory probeHardwareAccel(const std::string& serverExe = "",
                                                     const std::atomic<bool>* cancelFlag = nullptr);

    // Non-blocking O(1) lookup of a previously cached hardware probe (never spawns a subprocess).
    static bool tryGetCachedHardwareAccel(const std::string& serverExe,
                                          HardwareAccelInventory& out);
    // Clears the cached hardware probe (e.g. after on-demand llama-server runtime installation).
    static void invalidateHardwareAccelCache();

    // Fast (<0.2ms) check whether any IPv4 or IPv6 TCP socket is listening on loopback/wildcard `port`.
    static bool isLocalPortListening(int port);
    static bool isLocalPortListeningV4(int port);
    static bool isLocalPortListeningV6(int port);

    static bool waitUntilHealthy(int port, int timeoutMs = 25000,
                                 const std::atomic<bool>* cancelFlag = nullptr,
                                 const platform::ManagedProcess* managedProcForGpuPrio = nullptr);

    // Non-blocking launch + health wait + warmup on managed background thread.
    void startManagedLlamaAsync(const ManagedLlamaConfig& cfg, StatusCallback onStatus = nullptr,
                                bool skipWarmup = false);
    // Ensures managed llama-server is running and healthy for `cfg`. O(1) fast path when already
    // running; wakes from standby or waits for an in-flight startup cooperatively.
    bool ensureManagedLlamaReady(const ManagedLlamaConfig& cfg,
                                 StatusCallback onStatus = nullptr,
                                 const std::atomic<bool>* cancelFlag = nullptr,
                                 std::string* outError = nullptr);
    // Signals any in-flight startup/probe/warmup to abort cooperatively without blocking the caller.
    void requestStop();
    void stopManagedLlama();

    // Standby lifecycle (system sleep & idle auto-unload): non-blocking request on UI thread,
    // actual process teardown via stopManagedLlamaForStandby(gen) on a worker thread.
    uint64_t requestStandbyForSuspend();
    uint64_t requestStandbyIfIdle(uint64_t nowMs, uint64_t idleTimeoutMs = kDefaultIdleUnloadMs);
    void stopManagedLlamaForStandby(uint64_t standbyGen);

    void beginActivity();
    void endActivity();
    void touchActivity(uint64_t nowMs = 0);
    int activeRequestCount() const { return activeRequests_.load(std::memory_order_acquire); }
    bool isInStandby() const { return inStandby_.load(std::memory_order_acquire); }
    bool isRunningOrStarting() const;
    bool shouldUnloadForIdle(uint64_t nowMs, uint64_t idleTimeoutMs = kDefaultIdleUnloadMs) const;
    uint64_t nextIdleUnloadDeadlineMs(uint64_t nowMs = 0,
                                      uint64_t idleTimeoutMs = kDefaultIdleUnloadMs) const;

    uint32_t primaryProcessId() const;
    uint32_t translateProcessId() const;
    // Returns true if a managed llama-server was started and exited unexpectedly while idle/running.
    bool isManagedLlamaUnexpectedlyDead() const;

private:
    struct InstanceSpec {
        std::string serverExe;
        std::string modelPath;
        std::string mmprojPath;
        std::string alias;
        int port = 18080;
        int gpuLayers = 99;
        int ctxSize = 4096;
        std::string accelMode = "auto";
        std::string accelDevice;
        std::string flashAttn = "auto";
        int cpuThreads = 0;

        bool valid() const { return !serverExe.empty() && !modelPath.empty(); }
        bool operator==(const InstanceSpec& o) const {
            auto tie = [](const InstanceSpec& s) {
                return std::tie(s.serverExe, s.modelPath, s.mmprojPath, s.alias, s.port,
                                s.gpuLayers, s.ctxSize, s.accelMode, s.accelDevice, s.flashAttn, s.cpuThreads);
            };
            return tie(*this) == tie(o);
        }
    };

    static void buildInstanceSpecs(const ManagedLlamaConfig& cfg,
                                   InstanceSpec& outPrimary,
                                   InstanceSpec& outTranslate);
    bool isSpecReadyLocked(bool isTranslate, const InstanceSpec& want) const;
    void startManagedLlamaLocked(const ManagedLlamaConfig& cfg,
                                 const InstanceSpec& wantPrimary,
                                 const InstanceSpec& wantTranslate,
                                 StatusCallback onStatus,
                                 bool skipWarmup);
    bool launchInstanceLocked(const InstanceSpec& spec,
                              const ResolvedAccelLaunch& accel,
                              platform::ManagedProcess& proc,
                              std::string& outStatus);
    void terminateAllLocked();
    void reapFinishedStartupThread() const;

    mutable std::mutex mu_;
    std::condition_variable startupCv_;
    std::mutex lifecycleMu_;
    platform::ManagedProcess primaryProc_;
    platform::ManagedProcess translateProc_;
    InstanceSpec runningPrimary_;
    InstanceSpec runningTranslate_;
    InstanceSpec pendingPrimary_;
    InstanceSpec pendingTranslate_;
    bool primaryReusedPort_ = false;
    bool translateReusedPort_ = false;
    std::string lastStartupError_;
    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> startupInProgress_{ false };
    std::atomic<bool> inStandby_{ false };
    std::atomic<uint64_t> standbyGen_{ 0 };
    std::atomic<uint64_t> lastActivityMs_{ 0 };
    std::atomic<int> activeRequests_{ 0 };
    mutable std::thread startupThread_;
};

} // namespace hoverdict
