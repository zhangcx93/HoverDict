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

// Manages up to two optional local llama-server processes (Primary/Vision + Split Translator),
// auto-killed on exit via a Windows Job Object, and auto-discovers running Ollama / LM Studio /
// llama-server instances. 100% non-blocking with fast (<50ms) cooperative cancellation.
class LocalRuntimeManager {
public:
    using StatusCallback = std::function<void(bool ready, const std::string& statusText)>;

    LocalRuntimeManager() = default;
    ~LocalRuntimeManager();

    LocalRuntimeManager(const LocalRuntimeManager&) = delete;
    LocalRuntimeManager& operator=(const LocalRuntimeManager&) = delete;

    static DetectedLocalRuntime probeLocalServers(int managedPort = 18080,
                                                  const std::atomic<bool>* cancelFlag = nullptr);
    static bool waitUntilHealthy(int port, int timeoutMs = 25000,
                                 const std::atomic<bool>* cancelFlag = nullptr);

    // Non-blocking launch + health wait + GPU shader warmup on managed background thread.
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

        bool valid() const { return !serverExe.empty() && !modelPath.empty(); }
        bool operator==(const InstanceSpec& o) const {
            return serverExe == o.serverExe &&
                   modelPath == o.modelPath &&
                   mmprojPath == o.mmprojPath &&
                   alias == o.alias &&
                   port == o.port &&
                   gpuLayers == o.gpuLayers &&
                   ctxSize == o.ctxSize;
        }
    };

    void ensureJobLocked();
    bool isProcAliveLocked(HANDLE h) const;
    bool launchInstanceLocked(const InstanceSpec& spec, HANDLE& outProc, std::string& outStatus);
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
