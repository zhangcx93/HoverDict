#include "ai/runtime_internal.h"
#include "ai/http_client.h"
#include "common/log.h"
#include "platform/platform.h"

#include <algorithm>
#include <vector>

namespace hoverdict {

LocalRuntimeManager::~LocalRuntimeManager() { stopManagedLlama(); }

bool LocalRuntimeManager::waitUntilHealthy(int port, int timeoutMs,
                                           const std::atomic<bool>* cancelFlag,
                                           const platform::ManagedProcess* managedProcForGpuPrio) {
    uint64_t deadline = platform::monotonicMs() + static_cast<uint64_t>(std::max(100, timeoutMs));
    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/health";
    bool gpuPrioLowered = (managedProcForGpuPrio == nullptr);
    int gpuPrioAttempts = 0;

    auto maybeLowerGpuPrio = [&]() {
        if (gpuPrioLowered || !managedProcForGpuPrio) return;
        if (managedProcForGpuPrio->tryLowerGpuPriority()) {
            gpuPrioLowered = true;
            logInfo("Lowered managed llama-server GPU scheduling priority to BELOW_NORMAL");
        } else if (++gpuPrioAttempts >= 40) {
            gpuPrioLowered = true;
        }
    };

    while (platform::monotonicMs() < deadline) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
        maybeLowerGpuPrio();
        if (!isLocalPortListening(port)) { platform::sleepMs(gpuPrioLowered ? 40 : 15); continue; }
        if (httpGet(url, "", 800, cancelFlag).statusCode == 200) { maybeLowerGpuPrio(); return true; }
        for (int i = 0; i < 4; ++i) {
            if ((cancelFlag && cancelFlag->load(std::memory_order_relaxed)) || platform::monotonicMs() >= deadline) return false;
            maybeLowerGpuPrio();
            platform::sleepMs(gpuPrioLowered ? 40 : 15);
        }
    }
    return false;
}

std::vector<std::string> buildManagedLlamaArgs(const ManagedLlamaLaunchParams& params,
                                               const ResolvedAccelLaunch& accel,
                                               bool forceSingleCpuThread) {
    std::vector<std::string> args = { "-m", params.modelPath };
    if (!params.mmprojPath.empty()) {
        args.push_back("--mmproj");
        args.push_back(params.mmprojPath);
    }
    args.push_back("--host");
    args.push_back("127.0.0.1");
    args.push_back("--port");
    args.push_back(std::to_string(params.port));
    if (!accel.deviceArg.empty()) {
        args.push_back("--device");
        args.push_back(accel.deviceArg);
    }
    args.push_back("-ngl");
    args.push_back(std::to_string(accel.effectiveGpuLayers));
    if (accel.disableMmprojOffload && !params.mmprojPath.empty()) args.push_back("--no-mmproj-offload");
    if (accel.disableOpOffload) args.push_back("--no-op-offload");

    if (forceSingleCpuThread) {
        // Work around LLVM libomp 23.x barrier-suspend SIGSEGV (__kmp_suspend_64) on macOS
        // when ggml-cpu forks multi-threaded OpenMP workers during Metal inference.
        // All LLM + vision layers offload to Metal GPU (MTL0), so single-threaded CPU
        // orchestration preserves full GPU throughput with ~0% idle CPU and zero crashes.
        const int effectiveCpuThreads = params.cpuThreads > 0 ? params.cpuThreads : 1;
        args.push_back("-t");
        args.push_back(std::to_string(effectiveCpuThreads));
        args.push_back("-tb");
        args.push_back(std::to_string(effectiveCpuThreads));
    } else if (params.cpuThreads > 0) {
        args.push_back("-t");
        args.push_back(std::to_string(params.cpuThreads));
    }

    // Cross-platform standby efficiency: disable worker busy spin-polling (--poll 0) and cap
    // HTTP listener threads (--threads-http 2) so idle llama-server holds ~0% CPU and minimal
    // thread footprint while remaining warm and instantly ready (no unload/reload penalty).
    args.push_back("--poll");
    args.push_back("0");
    args.push_back("--threads-http");
    args.push_back("2");

    args.push_back("-c");
    args.push_back(std::to_string(params.ctxSize > 0 ? params.ctxSize : 4096));
    args.push_back("--alias");
    args.push_back(params.alias);
    args.push_back("--no-ui");
    args.push_back("--parallel");
    args.push_back("1");
    args.push_back("--flash-attn");
    args.push_back(accel.flashAttnArg);
    args.push_back("--reasoning");
    args.push_back("off");
    return args;
}

bool LocalRuntimeManager::launchInstanceLocked(const InstanceSpec& spec, const ResolvedAccelLaunch& accel,
                                               platform::ManagedProcess& proc, std::string& outStatus) {
    std::string exeUtf8 = resolvePathUtf8(spec.serverExe);
    std::string alias = ai_detail::sanitizeCliToken(spec.alias, false, "local-model");

    platform::ProcessLaunchOptions opts;
    opts.exePathUtf8 = exeUtf8;
    opts.lowPriority = true;
    opts.killOnParentExit = true;
    opts.applyLlamaEnv = true;

    ManagedLlamaLaunchParams launchParams;
    launchParams.modelPath = resolvePathUtf8(spec.modelPath);
    if (!spec.mmprojPath.empty()) launchParams.mmprojPath = resolvePathUtf8(spec.mmprojPath);
    launchParams.alias = alias;
    launchParams.port = spec.port;
    launchParams.ctxSize = spec.ctxSize;
    launchParams.cpuThreads = spec.cpuThreads;
    opts.args = buildManagedLlamaArgs(launchParams, accel);

    std::string err;
    if (!proc.start(opts, err)) {
        outStatus = "Failed to launch llama-server (" + err + ")";
        return false;
    }

    outStatus = "Started local llama-server (" + alias + ", " + accel.effectiveBackend +
                ") on port " + std::to_string(spec.port);
    return true;
}

void LocalRuntimeManager::terminateAllLocked() {
    translateProc_.terminate();
    primaryProc_.terminate();
    runningPrimary_ = {};
    runningTranslate_ = {};
}

void LocalRuntimeManager::startManagedLlamaAsync(const ManagedLlamaConfig& cfg, StatusCallback onStatus) {
    stopRequested_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lcLock(lifecycleMu_);
    if (startupThread_.joinable()) startupThread_.join();

    auto makeSpec = [&](bool active, const std::string& modelPath, const std::string& mmprojPath,
                        const std::string& rawAlias, const char* fallbackAlias,
                        int port, int defPort, int gpuLayers, int ctxSize, int defCtx) {
        InstanceSpec s;
        if (!active || cfg.serverExe.empty() || modelPath.empty()) return s;
        s.serverExe = cfg.serverExe;
        s.modelPath = modelPath;
        s.mmprojPath = mmprojPath;
        s.alias = ai_detail::sanitizeCliToken(rawAlias, false, fallbackAlias);
        s.port = port > 0 ? port : defPort;
        s.gpuLayers = gpuLayers;
        s.ctxSize = ctxSize > 0 ? ctxSize : defCtx;
        s.accelMode = cfg.accelMode;
        s.accelDevice = cfg.accelDevice;
        s.flashAttn = cfg.flashAttn;
        s.cpuThreads = cfg.cpuThreads;
        return s;
    };

    InstanceSpec wantPrimary = makeSpec(cfg.autoStart, cfg.modelPath, cfg.mmprojPath,
        cfg.modelAlias, "local-vlm", cfg.port, 18080, cfg.gpuLayers, cfg.ctxSize, 4096);
    InstanceSpec wantTranslate = makeSpec(cfg.translateAutoStart, cfg.translateModelPath, "",
        cfg.translateModelAlias, "local-mt", cfg.translatePort, 18081,
        cfg.translateGpuLayers, cfg.translateCtxSize, 2048);
    if (wantTranslate.valid() && wantPrimary.valid() && wantTranslate.port == wantPrimary.port) {
        wantTranslate.port = wantPrimary.port + 1;
    }

    if (!wantPrimary.valid() && !wantTranslate.valid()) {
        { std::lock_guard<std::mutex> lock(mu_); terminateAllLocked(); }
        if (onStatus) onStatus(false, "Local AI model not configured");
        return;
    }

    ManagedLlamaConfig cfgCopy = cfg;
    stopRequested_.store(false, std::memory_order_release);
    startupInProgress_.store(true, std::memory_order_release);
    startupThread_ = std::thread([this, cfgCopy, wantPrimary, wantTranslate, onStatus = std::move(onStatus)]() {
        struct StartupGuard {
            std::atomic<bool>& flag;
            ~StartupGuard() { flag.store(false, std::memory_order_release); }
        } startupGuard{ startupInProgress_ };
        HardwareAccelInventory inv;
        std::string probeExe = wantPrimary.valid() ? wantPrimary.serverExe : wantTranslate.serverExe;
        if (shouldProbeHardwareBeforeLaunch(cfgCopy, tryGetCachedHardwareAccel(probeExe, inv))) {
            inv = probeHardwareAccel(probeExe, &stopRequested_);
        }
        if (stopRequested_.load(std::memory_order_acquire)) return;

        ResolvedAccelLaunch primaryAccel = resolveAccelLaunch(cfgCopy, false, inv);
        ResolvedAccelLaunch transAccel = resolveAccelLaunch(cfgCopy, true, inv);
        if (!primaryAccel.warning.empty()) logWarn(primaryAccel.warning);

        auto ensureSlot = [&](bool isTranslate, const InstanceSpec& want, const ResolvedAccelLaunch& accel,
                              std::string& outErr) -> bool {
            if (stopRequested_.load(std::memory_order_acquire)) return false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                platform::ManagedProcess& proc = isTranslate ? translateProc_ : primaryProc_;
                InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;
                if (!want.valid()) { proc.terminate(); curSpec = {}; return true; }
                if (proc.isAlive() && curSpec == want) return true;
                proc.terminate();
                curSpec = {};
            }

            // Reap any orphaned HoverDict-owned llama-server left by a prior crash/SIGKILL
            // before probing port reuse, so we always own and cleanly shut down our runtime.
            platform::cleanupOrphanedManagedProcesses(resolvePathUtf8(want.serverExe));

            if (isLocalPortListening(want.port) &&
                httpGet("http://127.0.0.1:" + std::to_string(want.port) + "/health", "", 350, &stopRequested_).statusCode == 200) {
                logInfo("Reusing healthy server already listening on port " + std::to_string(want.port));
                return true;
            }
            if (stopRequested_.load(std::memory_order_acquire)) return false;

            ai_detail::ScopedModelLoadGuard loadGuard;
            std::string launchMsg;
            bool launched = false;
            const platform::ManagedProcess* launchedProcPtr = nullptr;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (stopRequested_.load(std::memory_order_acquire)) return false;
                platform::ManagedProcess& proc = isTranslate ? translateProc_ : primaryProc_;
                InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;
                launched = launchInstanceLocked(want, accel, proc, launchMsg);
                if (launched) {
                    curSpec = want;
                    launchedProcPtr = &proc;
                }
            }
            if (!launched) { logWarn(launchMsg); outErr = launchMsg; return false; }
            logInfo(launchMsg);

            if (!waitUntilHealthy(want.port, 45000, &stopRequested_, launchedProcPtr)) {
                outErr = "Timed out waiting for " + want.alias;
                return false;
            }
            if (stopRequested_.load(std::memory_order_acquire)) return false;

            std::string chatUrl = "http://127.0.0.1:" + std::to_string(want.port) + "/v1/chat/completions";
            std::string body = !want.mmprojPath.empty()
                ? (std::string(R"({"model":")") + want.alias +
                   R"(","max_tokens":1,"messages":[{"role":"user","content":[{"type":"text","text":"ok"},{"type":"image_url","image_url":{"url":"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAACAAAAAgCAIAAAD8GO2jAAAAJklEQVR4nO3NMQ0AAAwDoEqv9KrYsQQMkB6LQCAQCAQCgUAg+BIMLd4AW+JNPdoAAAAASUVORK5CYII="}}]}]})")
                : (std::string(R"({"model":")") + want.alias +
                   R"(","max_tokens":1,"messages":[{"role":"user","content":"hi"}]})");
            httpPostJson(chatUrl, body, "", 30000, &stopRequested_);
            if (!stopRequested_.load(std::memory_order_acquire)) {
                logInfo("Local llama-server (" + want.alias + ", " + accel.effectiveBackend +
                        ") warmup complete on port " + std::to_string(want.port));
            }
            return true;
        };

        if (!wantTranslate.valid()) {
            std::lock_guard<std::mutex> lock(mu_);
            translateProc_.terminate();
            runningTranslate_ = {};
        }

        std::string errPrimary;
        if (!ensureSlot(false, wantPrimary, primaryAccel, errPrimary)) {
            if (!stopRequested_.load(std::memory_order_acquire) && onStatus) {
                onStatus(false, "Local AI Offline (" + (errPrimary.empty() ? "Check Settings" : errPrimary) + ")");
            }
            return;
        }
        if (stopRequested_.load(std::memory_order_acquire)) return;

        const std::string accelTag = primaryAccel.effectiveBackend;
        if (wantTranslate.valid()) {
            if (onStatus) onStatus(false, "Loading translator " + wantTranslate.alias + " (" + accelTag + ")...");
            std::string errTrans;
            if (!ensureSlot(true, wantTranslate, transAccel, errTrans)) {
                if (!stopRequested_.load(std::memory_order_acquire) && onStatus) {
                    onStatus(false, "Translator Offline (" + (errTrans.empty() ? "Check VRAM" : errTrans) + ")");
                }
                return;
            }
            if (!stopRequested_.load(std::memory_order_acquire) && onStatus) {
                onStatus(true, wantPrimary.alias + " + " + wantTranslate.alias + " (Built-in · " + accelTag + ")");
            }
        } else if (onStatus) {
            onStatus(true, wantPrimary.alias + " (Built-in · " + accelTag + ")");
        }
    });
}

void LocalRuntimeManager::requestStop() { stopRequested_.store(true, std::memory_order_release); }

void LocalRuntimeManager::stopManagedLlama() {
    stopRequested_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lcLock(lifecycleMu_);
    if (startupThread_.joinable()) startupThread_.join();
    std::lock_guard<std::mutex> lock(mu_);
    terminateAllLocked();
}

uint32_t LocalRuntimeManager::primaryProcessId() const {
    std::lock_guard<std::mutex> lock(mu_);
    return primaryProc_.processId();
}

uint32_t LocalRuntimeManager::translateProcessId() const {
    std::lock_guard<std::mutex> lock(mu_);
    return translateProc_.processId();
}

bool LocalRuntimeManager::isManagedLlamaUnexpectedlyDead() const {
    if (stopRequested_.load(std::memory_order_acquire) ||
        startupInProgress_.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (runningPrimary_.valid() && !primaryProc_.isAlive()) return true;
    if (runningTranslate_.valid() && !translateProc_.isAlive()) return true;
    return false;
}

} // namespace hoverdict
