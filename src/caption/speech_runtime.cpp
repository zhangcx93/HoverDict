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
    // Normalize ':' and '_' to '-' so Ollama tags like `gemma4:e2b`, `gemma4:e4b`, `gemma-4:12b`,
    // `gemma3n:e4b`, and `qwen2.5_omni` match identically to GGUF / HuggingFace names.
    std::string norm = low;
    for (char& c : norm) {
        if (c == ':' || c == '_') c = '-';
    }
    if (norm.find("gemma-4-e2b") != std::string::npos || norm.find("gemma4-e2b") != std::string::npos ||
        norm.find("gemma-4-e4b") != std::string::npos || norm.find("gemma4-e4b") != std::string::npos ||
        norm.find("gemma-4-12b") != std::string::npos || norm.find("gemma4-12b") != std::string::npos ||
        norm.find("gemma-3n") != std::string::npos || norm.find("gemma3n") != std::string::npos) {
        return true;
    }
    static constexpr const char* kAudioOmniKeys[] = {
        "voxtral", "qwen2.5-omni", "qwen3-omni", "qwen-omni", "qwen2-audio",
        "ultravox", "minicpm-o", "step-audio", "glm-4-voice", "glm4-voice",
        "baichuan-omni", "phi-4-multimodal", "phi4-multimodal", "diva-llama",
        "-audio", "audio-preview"
    };
    for (const char* k : kAudioOmniKeys) {
        if (norm.find(k) != std::string::npos) return true;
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

    int chosenPort = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (isCancelled()) { outError = "Cancelled"; return false; }
        if (proc_.isAlive() &&
            activeModelPath_ == resolvedModel &&
            activeMmprojPath_ == resolvedMmproj &&
            LocalRuntimeManager::isLocalPortListening(port_)) {
            outEndpointUrl = "http://127.0.0.1:" + std::to_string(port_) + "/v1/chat/completions";
            outModelAlias = activeAlias_;
            running_.store(true, std::memory_order_release);
            return true;
        }
        if (proc_.isAlive()) {
            proc_.terminate(800);
            running_.store(false, std::memory_order_release);
        }

        for (int candidate = kDefaultSpeechPort; candidate <= kDefaultSpeechPort + 8; ++candidate) {
            if (candidate == cfg.ai.managedLlama.port || candidate == cfg.ai.managedLlama.translatePort) continue;
            if (!LocalRuntimeManager::isLocalPortListening(candidate)) { chosenPort = candidate; break; }
        }
        if (chosenPort == 0) {
            outError = "No free local speech port available (18082-18090)";
            return false;
        }

        ManagedLlamaLaunchParams launchParams;
        launchParams.modelPath = resolvedModel;
        launchParams.mmprojPath = resolvedMmproj;
        launchParams.alias = alias;
        launchParams.port = chosenPort;
        launchParams.ctxSize = 3072;
        launchParams.cacheRamMiB = 0;
        launchParams.ctxCheckpoints = 0;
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

        if (isCancelled()) { outError = "Cancelled"; return false; }
        std::string startErr;
        if (!proc_.start(opts, startErr)) {
            outError = "Failed to start speech runtime: " + startErr;
            return false;
        }
        port_ = chosenPort;
        activeModelPath_ = resolvedModel;
        activeMmprojPath_ = resolvedMmproj;
        activeAlias_ = alias;
    }

    logInfo("SpeechRuntime: launched " + speechModel.displayName + " on port " +
            std::to_string(chosenPort) + " [" + accel.effectiveBackend + "]");

    // Wait cooperatively for /health readiness WITHOUT holding `mu_` (so `isRunning()` & `stopImmediate()` never stall 25s!).
    const uint64_t deadline = platform::monotonicMs() + 25000ULL;
    bool healthy = false;
    while (platform::monotonicMs() < deadline) {
        if (isCancelled()) {
            std::lock_guard<std::mutex> lk(mu_);
            if (proc_.isAlive()) proc_.terminate(500);
            running_.store(false, std::memory_order_release);
            outError = "Cancelled";
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!proc_.isAlive()) {
                running_.store(false, std::memory_order_release);
                outError = "Speech runtime exited unexpectedly during model load";
                return false;
            }
        }
        if (LocalRuntimeManager::waitUntilHealthy(chosenPort, 350, cancelFlag, nullptr)) {
            healthy = true;
            break;
        }
    }

    if (!healthy) {
        std::lock_guard<std::mutex> lk(mu_);
        if (proc_.isAlive()) proc_.terminate(600);
        running_.store(false, std::memory_order_release);
        outError = "Timed out waiting for speech model to load";
        return false;
    }

    running_.store(true, std::memory_order_release);
    outEndpointUrl = "http://127.0.0.1:" + std::to_string(chosenPort) + "/v1/chat/completions";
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
    running_.store(false, std::memory_order_release);
    activeModelPath_.clear();
    activeMmprojPath_.clear();
    activeAlias_.clear();
}

} // namespace hoverdict
