#pragma once

#include "common/types.h"
#include "platform/process.h"

#include <atomic>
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

    std::string summaryLine() const;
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
std::vector<std::string> detectSystemNpuDevices();
bool shouldProbeHardwareBeforeLaunch(const ManagedLlamaConfig& cfg, bool hasCachedInventory);
ResolvedAccelLaunch resolveAccelLaunch(const ManagedLlamaConfig& cfg,
                                       bool isTranslateSlot,
                                       const HardwareAccelInventory& inv);
std::string inferExternalServerLabel(const std::string& endpoint);
bool ollamaModelNameMatches(const std::string& installedName, const std::string& configuredName);

struct ManagedLlamaLaunchParams {
    std::string modelPath;
    std::string mmprojPath;
    std::string alias;
    int port = 18080;
    int ctxSize = 4096;
    int cpuThreads = 0;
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

    // Fast (<0.2ms) check whether any IPv4 or IPv6 TCP socket is listening on loopback/wildcard `port`.
    static bool isLocalPortListening(int port);
    static bool isLocalPortListeningV4(int port);
    static bool isLocalPortListeningV6(int port);

    static bool waitUntilHealthy(int port, int timeoutMs = 25000,
                                 const std::atomic<bool>* cancelFlag = nullptr,
                                 const platform::ManagedProcess* managedProcForGpuPrio = nullptr);

    // Non-blocking launch + health wait + warmup on managed background thread.
    void startManagedLlamaAsync(const ManagedLlamaConfig& cfg, StatusCallback onStatus = nullptr);
    // Signals any in-flight startup/probe/warmup to abort cooperatively without blocking the caller.
    void requestStop();
    void stopManagedLlama();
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
            return serverExe == o.serverExe &&
                   modelPath == o.modelPath &&
                   mmprojPath == o.mmprojPath &&
                   alias == o.alias &&
                   port == o.port &&
                   gpuLayers == o.gpuLayers &&
                   ctxSize == o.ctxSize &&
                   accelMode == o.accelMode &&
                   accelDevice == o.accelDevice &&
                   flashAttn == o.flashAttn &&
                   cpuThreads == o.cpuThreads;
        }
    };

    bool launchInstanceLocked(const InstanceSpec& spec,
                              const ResolvedAccelLaunch& accel,
                              platform::ManagedProcess& proc,
                              std::string& outStatus);
    void terminateAllLocked();

    mutable std::mutex mu_;
    std::mutex lifecycleMu_;
    platform::ManagedProcess primaryProc_;
    platform::ManagedProcess translateProc_;
    InstanceSpec runningPrimary_;
    InstanceSpec runningTranslate_;
    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> startupInProgress_{ false };
    std::thread startupThread_;
};

} // namespace hoverdict
