#include "caption/speech_runtime.h"
#include "ai/local_runtime.h"
#include "ai/runtime_downloader.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <filesystem>

namespace hoverdict {

bool isAudioCapableOmniModelName(const std::string& modelNameOrId) {
    const std::string low = toLowerAscii(trimAscii(modelNameOrId));
    if (low.empty()) return false;
    // Gemma 4 E2B, E4B, and 12B include native Conformer audio encoders (26B/31B are vision+text only).
    if (low.find("gemma-4-e2b") != std::string::npos || low.find("gemma4-e2b") != std::string::npos ||
        low.find("gemma-4-e4b") != std::string::npos || low.find("gemma4-e4b") != std::string::npos ||
        low.find("gemma-4-12b") != std::string::npos || low.find("gemma4-12b") != std::string::npos ||
        low.find("gemma-3n") != std::string::npos || low.find("gemma3n") != std::string::npos) {
        return true;
    }
    static constexpr const char* kAudioOmniKeys[] = {
        "voxtral", "qwen2.5-omni", "qwen3-omni", "qwen-omni", "ultravox", "-audio", "audio-preview"
    };
    for (const char* k : kAudioOmniKeys) {
        if (low.find(k) != std::string::npos) return true;
    }
    return false;
}

SpeechRuntimeRunner::~SpeechRuntimeRunner() {
    stopImmediate();
}

bool SpeechRuntimeRunner::resolveInstalledSpeechModel(const AppConfig& cfg,
                                                      const ModelManager& modelMgr,
                                                      InstalledModel& outModel) {
    const auto installed = modelMgr.scanInstalledModels();
    if (!cfg.ai.activeSpeechModelId.empty()) {
        for (const auto& m : installed) {
            if (m.id == cfg.ai.activeSpeechModelId && m.role == ModelRole::SpeechRecognition) {
                outModel = m;
                return true;
            }
        }
    }
    // Auto-select best installed SpeechRecognition model (prefer 1.7B over 0.6B when present)
    const InstalledModel* fallback = nullptr;
    for (const auto& m : installed) {
        if (m.role != ModelRole::SpeechRecognition) continue;
        if (!fallback || m.totalBytes > fallback->totalBytes) {
            fallback = &m;
        }
    }
    if (fallback) {
        outModel = *fallback;
        return true;
    }
    return false;
}

bool SpeechRuntimeRunner::ensureReady(const AppConfig& cfg,
                                      const InstalledModel& speechModel,
                                      const std::atomic<bool>* cancelFlag,
                                      const StatusFn& onStatus,
                                      std::string& outEndpointUrl,
                                      std::string& outModelAlias,
                                      std::string& outError) {
    outError.clear();
    const uint64_t startEpoch = abortEpoch_.load(std::memory_order_acquire);

    auto isCancelled = [&]() {
        return abortEpoch_.load(std::memory_order_acquire) != startEpoch ||
               (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    };

    const std::string resolvedModel = resolvePathUtf8(speechModel.modelPath);
    const std::string resolvedMmproj = speechModel.mmprojPath.empty() ? std::string{} : resolvePathUtf8(speechModel.mmprojPath);
    const std::string alias = speechModel.alias.empty() ? speechModel.id : speechModel.alias;

    if (resolvedModel.empty() || !fileExistsUtf8(resolvedModel)) {
        outError = "Speech model file missing on disk: " + speechModel.displayName;
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (proc_.isAlive() &&
            activeModelPath_ == resolvedModel &&
            activeMmprojPath_ == resolvedMmproj &&
            LocalRuntimeManager::isLocalPortListening(port_)) {
            outEndpointUrl = "http://127.0.0.1:" + std::to_string(port_) + "/v1/chat/completions";
            outModelAlias = activeAlias_;
            return true;
        }
    }

    const UiLang uiLang = resolveUiLanguage(cfg.uiLanguage);
    if (onStatus) {
        onStatus(trFmtUtf8(uiLang, StrId::CapStatusWarmingModelFmt, speechModel.displayName));
    }

    std::string serverExeCfg = cfg.ai.managedLlama.serverExe.empty()
        ? platform::defaultLlamaServerRelPath()
        : cfg.ai.managedLlama.serverExe;

    std::string dlErr;
    if (!ensureLlamaRuntimeInstalled(
            serverExeCfg,
            cancelFlag,
            [&](const std::string& stage, uint64_t done, uint64_t total, double) {
                if (onStatus && total > 0) {
                    int pct = static_cast<int>((done * 100ULL) / total);
                    onStatus(stage + " (" + std::to_string(pct) + "%)");
                }
            },
            dlErr)) {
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

    HardwareAccelInventory inv;
    if (!LocalRuntimeManager::tryGetCachedHardwareAccel(serverExeCfg, inv)) {
        inv = LocalRuntimeManager::probeHardwareAccel(serverExeCfg, cancelFlag);
    }
    if (isCancelled()) { outError = "Cancelled"; return false; }

    ManagedLlamaConfig mlCfg = cfg.ai.managedLlama;
    applyIdealManagedLlamaDefaults(mlCfg);
    const ResolvedAccelLaunch accel = resolveAccelLaunch(mlCfg, /*isTranslateSlot=*/false, inv);

    std::lock_guard<std::mutex> lk(mu_);
    if (isCancelled()) {
        outError = "Cancelled";
        return false;
    }
    if (proc_.isAlive() &&
        activeModelPath_ == resolvedModel &&
        activeMmprojPath_ == resolvedMmproj &&
        LocalRuntimeManager::isLocalPortListening(port_)) {
        outEndpointUrl = "http://127.0.0.1:" + std::to_string(port_) + "/v1/chat/completions";
        outModelAlias = activeAlias_;
        return true;
    }
    if (proc_.isAlive()) {
        proc_.terminate(800);
    }

    // Pick a clean free port starting at 18082 (avoiding primary 18080 and translate 18081)
    int chosenPort = kDefaultSpeechPort;
    for (int candidate = kDefaultSpeechPort; candidate <= kDefaultSpeechPort + 8; ++candidate) {
        if (candidate == cfg.ai.managedLlama.port || candidate == cfg.ai.managedLlama.translatePort) continue;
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
    launchParams.ctxSize = 3072;       // Generous headroom for 26s rolling audio + native assistant prefill
    launchParams.cacheRamMiB = 0;      // Never archive unique rolling WAV decodes into host RAM
    launchParams.ctxCheckpoints = 0;   // Pure Transformer ASR needs zero recurrent checkpoints
    // When full GPU offload is active (all LLM layers + audio mmproj on GPU), llama-server's default
    // all-core CPU threadpool (e.g. 20 threads) thrashes barrier syncs on every rolling audio decode,
    // burning 6-9 CPU cores while actually slowing down Vulkan/GPU latency. Running `-t 1 -tb 1`
    // eliminates CPU thread contention (~34x lower CPU usage and ~18% faster ASR latency) while CPU-only
    // fallback preserves full multi-core auto threading.
    const bool fullGpuOffload = accel.effectiveGpuLayers > 0 && accel.deviceArg != "none" &&
                                !accel.disableMmprojOffload && !accel.disableOpOffload;
    if (mlCfg.cpuThreads > 0) {
        launchParams.cpuThreads = mlCfg.cpuThreads;
    } else if (fullGpuOffload) {
        launchParams.cpuThreads = 1;
        launchParams.cpuBatchThreads = 1;
    } else {
        launchParams.cpuThreads = 0;
    }

    platform::ProcessLaunchOptions opts;
    opts.exePathUtf8 = resolvedExe;
    opts.args = buildManagedLlamaArgs(launchParams, accel);
    opts.workingDirUtf8 = pathToUtf8(fsPathFromUtf8(resolvedExe).parent_path());
    opts.lowPriority = true;
    opts.killOnParentExit = true;
    opts.applyLlamaEnv = true;

    if (isCancelled()) {
        outError = "Cancelled";
        return false;
    }
    std::string startErr;
    if (!proc_.start(opts, startErr)) {
        outError = "Failed to start speech runtime: " + startErr;
        return false;
    }

    logInfo("SpeechRuntime: launched " + speechModel.displayName + " on port " +
            std::to_string(chosenPort) + " [" + accel.effectiveBackend + "]");

    // Wait cooperatively for /health readiness
    const uint64_t deadline = platform::monotonicMs() + 25000ULL;
    bool healthy = false;
    while (platform::monotonicMs() < deadline) {
        if (isCancelled()) {
            proc_.terminate(500);
            outError = "Cancelled";
            return false;
        }
        if (!proc_.isAlive()) {
            outError = "Speech runtime exited unexpectedly during model load";
            return false;
        }
        if (LocalRuntimeManager::waitUntilHealthy(chosenPort, 350, cancelFlag, &proc_)) {
            healthy = true;
            break;
        }
    }

    if (!healthy) {
        proc_.terminate(600);
        outError = "Timed out waiting for speech model to load";
        return false;
    }

    port_ = chosenPort;
    activeModelPath_ = resolvedModel;
    activeMmprojPath_ = resolvedMmproj;
    activeAlias_ = alias;
    outEndpointUrl = "http://127.0.0.1:" + std::to_string(port_) + "/v1/chat/completions";
    outModelAlias = alias;
    return true;
}

void SpeechRuntimeRunner::requestAbort() {
    abortEpoch_.fetch_add(1, std::memory_order_acq_rel);
}

void SpeechRuntimeRunner::stopImmediate() {
    abortEpoch_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lk(mu_);
    if (proc_.isAlive()) {
        logInfo("SpeechRuntime: unloading on-demand speech model (freeing RAM/VRAM)");
        proc_.terminate(900);
    }
    activeModelPath_.clear();
    activeMmprojPath_.clear();
    activeAlias_.clear();
}

bool SpeechRuntimeRunner::isRunning() const {
    std::lock_guard<std::mutex> lk(mu_);
    return proc_.isAlive();
}

int SpeechRuntimeRunner::activePort() const {
    std::lock_guard<std::mutex> lk(mu_);
    return port_;
}

} // namespace hoverdict
