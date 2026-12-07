#pragma once

#include "common/types.h"
#include <windows.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

struct DetectedLocalRuntime {
    bool found = false;
    std::string runtimeName; // "Ollama", "LM Studio", "llama-server"
    std::string endpoint;    // OpenAI-compatible /v1/chat/completions URL
    std::string suggestedVlmModel;
    std::vector<std::string> models;
};

struct ComputeDeviceInfo {
    std::string id;          // e.g. "Vulkan0", "CUDA0", "HTP0", "OpenVINO_NPU"
    std::string description; // e.g. "NVIDIA GeForce RTX 4090 (24138 MiB, 23370 MiB free)"
    bool isGpu = false;
    bool isNpu = false;
};

struct HardwareAccelInventory {
    bool probed = false;
    std::vector<ComputeDeviceInfo> runtimeDevices; // Reported by `llama-server --list-devices`
    std::vector<std::string> systemNpuNames;       // Reported by Windows ComputeAccelerator class

    bool hasRuntimeGpu() const {
        for (const auto& d : runtimeDevices) if (d.isGpu) return true;
        return false;
    }
    bool hasRuntimeNpu() const {
        for (const auto& d : runtimeDevices) if (d.isNpu) return true;
        return false;
    }
    bool hasSystemNpu() const { return !systemNpuNames.empty(); }

    std::string primaryGpuId() const {
        for (const auto& d : runtimeDevices) if (d.isGpu) return d.id;
        return {};
    }
    std::string primaryGpuDesc() const {
        for (const auto& d : runtimeDevices) if (d.isGpu) return d.description;
        return {};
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
std::vector<ComputeDeviceInfo> parseLlamaListDevicesOutput(const std::string& output);
std::vector<std::string> detectSystemNpuDevices();
ResolvedAccelLaunch resolveAccelLaunch(const ManagedLlamaConfig& cfg,
                                       bool isTranslateSlot,
                                       const HardwareAccelInventory& inv);
std::string inferExternalServerLabel(const std::string& endpoint);

// Manages up to two optional local llama-server processes (Primary/Vision + Split Translator),
// auto-killed on exit via a Windows Job Object, and auto-discovers running Ollama / LM Studio /
// external local servers. 100% non-blocking with fast (<50ms) cooperative cancellation.
class LocalRuntimeManager {
public:
    using StatusCallback = std::function<void(bool ready, const std::string& statusText)>;

    LocalRuntimeManager() = default;
    ~LocalRuntimeManager();

    LocalRuntimeManager(const LocalRuntimeManager&) = delete;
    LocalRuntimeManager& operator=(const LocalRuntimeManager&) = delete;

    // Probes external user-run local servers (Ollama 11434, LM Studio 1234, custom OpenAI port 8080).
    // Deliberately avoids HoverDict's own managed llama-server port so Auto-Detect never latches onto itself!
    static DetectedLocalRuntime probeExternalServers(const std::atomic<bool>* cancelFlag = nullptr);

    // Probes all local servers including optional managedPort (legacy helper).
    static DetectedLocalRuntime probeLocalServers(int managedPort = 18080,
                                                  const std::atomic<bool>* cancelFlag = nullptr);

    // Probes a specific OpenAI-compatible endpoint (derives /v1/models from /v1/chat/completions).
    static DetectedLocalRuntime probeEndpointModels(const std::string& chatCompletionsEndpoint,
                                                    const std::string& apiKey = "",
                                                    const std::atomic<bool>* cancelFlag = nullptr);

    // Probes runtime compute devices (`llama-server --list-devices`) + Windows ComputeAccelerator NPUs.
    static HardwareAccelInventory probeHardwareAccel(const std::string& serverExe = "runtime/llama-server.exe",
                                                     const std::atomic<bool>* cancelFlag = nullptr);

    static bool waitUntilHealthy(int port, int timeoutMs = 25000,
                                 const std::atomic<bool>* cancelFlag = nullptr);

    // Non-blocking launch + health wait + warmup on managed background thread.
    // Launches primary llama-server when cfg.autoStart is true, and optional second translator
    // llama-server when cfg.translateAutoStart is true and cfg.translateModelPath is set.
    void startManagedLlamaAsync(const ManagedLlamaConfig& cfg, StatusCallback onStatus = nullptr);
    void stopManagedLlama();
    bool isManagedRunning() const;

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

    void ensureJobLocked();
    bool isProcAliveLocked(HANDLE h) const;
    bool launchInstanceLocked(const InstanceSpec& spec,
                              const ResolvedAccelLaunch& accel,
                              HANDLE& outProc,
                              std::string& outStatus);
    void terminateHandleLocked(HANDLE& h);
    void terminateAllLocked();

    mutable std::mutex mu_;
    HANDLE jobHandle_ = nullptr;
    HANDLE primaryProc_ = nullptr;
    HANDLE translateProc_ = nullptr;
    InstanceSpec runningPrimary_;
    InstanceSpec runningTranslate_;
    std::atomic<bool> stopRequested_{ false };
    std::thread startupThread_;
};

} // namespace hoverdict
