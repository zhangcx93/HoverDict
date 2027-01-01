#include "ai/runtime_internal.h"
#include "ai/http_client.h"
#include "ai/runtime_downloader.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <vector>

namespace hoverdict {

uint64_t nextManagedLlamaIdleDeadlineMs(bool hasRunningProcess,
                                        bool inStandby,
                                        bool startupInProgress,
                                        int activeRequests,
                                        uint64_t lastActivityMs,
                                        uint64_t nowMs,
                                        uint64_t idleTimeoutMs) {
    if (inStandby || idleTimeoutMs == 0 || (!hasRunningProcess && !startupInProgress)) return 0;
    const uint64_t base = (startupInProgress || activeRequests > 0 || lastActivityMs == 0) ? nowMs : lastActivityMs;
    return std::max<uint64_t>(1ULL, base + idleTimeoutMs);
}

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
    auto add = [&](const char* flag, std::string val) { args.push_back(flag); args.push_back(std::move(val)); };

    if (!params.mmprojPath.empty()) add("--mmproj", params.mmprojPath);
    add("--host", "127.0.0.1");
    add("--port", std::to_string(params.port));
    if (!accel.deviceArg.empty()) add("--device", accel.deviceArg);
    add("-ngl", std::to_string(accel.effectiveGpuLayers));
    if (accel.disableMmprojOffload && !params.mmprojPath.empty()) args.push_back("--no-mmproj-offload");
    if (accel.disableOpOffload) args.push_back("--no-op-offload");

    if (forceSingleCpuThread) {
        // Work around LLVM libomp 23.x barrier-suspend SIGSEGV (__kmp_suspend_64) on macOS
        // when ggml-cpu forks multi-threaded OpenMP workers during Metal inference.
        const std::string tStr = std::to_string(params.cpuThreads > 0 ? params.cpuThreads : 1);
        add("-t", tStr);
        add("-tb", tStr);
    } else {
        if (params.cpuThreads > 0) add("-t", std::to_string(params.cpuThreads));
        if (params.cpuBatchThreads > 0) add("-tb", std::to_string(params.cpuBatchThreads));
    }

    // Cross-platform standby & batch efficiency: disable worker busy spin-polling (--poll 0, --poll-batch 0)
    // and cap HTTP listener threads (--threads-http 2) so llama-server holds ~0% idle CPU while staying warm.
    add("--poll", "0");
    add("--poll-batch", "0");
    add("--threads-http", "2");
    add("-c", std::to_string(params.ctxSize > 0 ? params.ctxSize : 4096));
    add("--alias", params.alias);
    args.push_back("--no-ui");
    add("--parallel", "1");
    add("--cache-ram", std::to_string(std::max(0, params.cacheRamMiB)));
    if (params.ctxCheckpoints >= 0) {
        add("--ctx-checkpoints", std::to_string(params.ctxCheckpoints));
    }
    add("--flash-attn", accel.flashAttnArg);
    add("--reasoning", "off");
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
    primaryReusedPort_ = false;
    translateReusedPort_ = false;
}

void LocalRuntimeManager::buildInstanceSpecs(const ManagedLlamaConfig& cfg,
                                             InstanceSpec& outPrimary,
                                             InstanceSpec& outTranslate) {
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

    outPrimary = makeSpec(cfg.autoStart, cfg.modelPath, cfg.mmprojPath,
        cfg.modelAlias, "local-vlm", cfg.port, 18080, cfg.gpuLayers, cfg.ctxSize, 4096);
    outTranslate = makeSpec(cfg.translateAutoStart, cfg.translateModelPath, "",
        cfg.translateModelAlias, "local-mt", cfg.translatePort, 18081,
        cfg.translateGpuLayers, cfg.translateCtxSize, 2048);
    if (outTranslate.valid() && outPrimary.valid() && outTranslate.port == outPrimary.port) {
        outTranslate.port = outPrimary.port + 1;
    }
}

bool LocalRuntimeManager::isSpecReadyLocked(bool isTranslate, const InstanceSpec& want) const {
    if (!want.valid()) return true;
    const platform::ManagedProcess& proc = isTranslate ? translateProc_ : primaryProc_;
    const InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;
    const bool reused = isTranslate ? translateReusedPort_ : primaryReusedPort_;
    if (!(curSpec == want)) return false;
    return proc.isAlive() || (reused && isLocalPortListening(want.port));
}

void LocalRuntimeManager::reapFinishedStartupThread() const {
    if (startupInProgress_.load(std::memory_order_acquire)) return;
    std::thread finished;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!startupInProgress_.load(std::memory_order_acquire) &&
            startupThread_.joinable() &&
            startupThread_.get_id() != std::this_thread::get_id()) {
            finished = std::move(startupThread_);
        }
    }
    if (finished.joinable()) finished.join();
}

void LocalRuntimeManager::startManagedLlamaLocked(const ManagedLlamaConfig& cfg,
                                                  const InstanceSpec& wantPrimary,
                                                  const InstanceSpec& wantTranslate,
                                                  StatusCallback onStatus,
                                                  bool skipWarmup) {
    signalCancel(stopRequested_);
    std::thread prevStartup;
    {
        std::lock_guard<std::mutex> lock(mu_);
        startupCv_.notify_all();
        if (startupThread_.joinable() && startupThread_.get_id() != std::this_thread::get_id()) {
            prevStartup = std::move(startupThread_);
        }
    }
    if (prevStartup.joinable()) prevStartup.join();

    standbyGen_.fetch_add(1, std::memory_order_acq_rel);
    inStandby_.store(false, std::memory_order_release);

    if (!wantPrimary.valid() && !wantTranslate.valid()) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            terminateAllLocked();
            pendingPrimary_ = {};
            pendingTranslate_ = {};
            lastStartupError_ = "Local AI model not configured";
        }
        if (onStatus) onStatus(false, "Local AI model not configured");
        return;
    }

    ManagedLlamaConfig cfgCopy = cfg;
    std::lock_guard<std::mutex> spawnLock(mu_);
    pendingPrimary_ = wantPrimary;
    pendingTranslate_ = wantTranslate;
    lastStartupError_.clear();
    stopRequested_.store(false, std::memory_order_release);
    startupInProgress_.store(true, std::memory_order_release);

    startupThread_ = std::thread([this, cfgCopy, wantPrimary, wantTranslate, skipWarmup,
                                  onStatus = std::move(onStatus)]() {
        struct StartupGuard {
            LocalRuntimeManager* self;
            ~StartupGuard() {
                std::lock_guard<std::mutex> lock(self->mu_);
                self->startupInProgress_.store(false, std::memory_order_release);
                self->startupCv_.notify_all();
            }
        } startupGuard{ this };

        auto recordError = [&](const std::string& msg) {
            std::lock_guard<std::mutex> lock(mu_);
            lastStartupError_ = msg;
        };

        HardwareAccelInventory inv;
        std::string probeExe = wantPrimary.valid() ? wantPrimary.serverExe : wantTranslate.serverExe;
        if (isDefaultManagedRuntimePath(probeExe) && !isLlamaRuntimeAvailable(probeExe)) {
            uint64_t lastStatusMs = 0;
            std::string rtErr;
            bool rtOk = ensureLlamaRuntimeInstalled(
                probeExe,
                &stopRequested_,
                [&](const std::string& stage, uint64_t done, uint64_t total, double) {
                    if (!onStatus) return;
                    uint64_t nowMs = platform::monotonicMs();
                    if (done > 0 && done < total && nowMs - lastStatusMs < 350) return;
                    lastStatusMs = nowMs;
                    if (total > 0 && done > 0 && done < total) {
                        int pct = static_cast<int>((done * 100ULL) / total);
                        onStatus(false, "Downloading local AI runtime (" + std::to_string(pct) + "%)...");
                    } else {
                        onStatus(false, stage);
                    }
                },
                rtErr);
            if (!rtOk) {
                std::string msg = "Local AI Offline (" + (rtErr.empty() ? "Runtime download failed" : rtErr) + ")";
                recordError(msg);
                if (!stopRequested_.load(std::memory_order_acquire) && onStatus) {
                    onStatus(false, msg);
                }
                return;
            }
            if (onStatus && !stopRequested_.load(std::memory_order_acquire)) {
                onStatus(false, "Starting local AI...");
            }
        }
        if (stopRequested_.load(std::memory_order_acquire)) return;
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
                bool& reusedFlag = isTranslate ? translateReusedPort_ : primaryReusedPort_;
                if (!want.valid()) { proc.terminate(); curSpec = {}; reusedFlag = false; return true; }
                if (proc.isAlive() && curSpec == want) return true;
                proc.terminate();
                curSpec = {};
                reusedFlag = false;
            }

            // Reap any orphaned HoverDict-owned llama-server left by a prior crash/SIGKILL
            // before probing port reuse, so we always own and cleanly shut down our runtime.
            platform::cleanupOrphanedManagedProcesses(resolvePathUtf8(want.serverExe));

            if (isLocalPortListening(want.port) &&
                httpGet("http://127.0.0.1:" + std::to_string(want.port) + "/health", "", 350, &stopRequested_).statusCode == 200) {
                logInfo("Reusing healthy server already listening on port " + std::to_string(want.port));
                std::lock_guard<std::mutex> lock(mu_);
                InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;
                bool& reusedFlag = isTranslate ? translateReusedPort_ : primaryReusedPort_;
                curSpec = want;
                reusedFlag = true;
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
                bool& reusedFlag = isTranslate ? translateReusedPort_ : primaryReusedPort_;
                launched = launchInstanceLocked(want, accel, proc, launchMsg);
                if (launched) {
                    curSpec = want;
                    reusedFlag = false;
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

            if (!skipWarmup && activeRequests_.load(std::memory_order_acquire) == 0) {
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
            } else {
                logInfo("Local llama-server (" + want.alias + ", " + accel.effectiveBackend +
                        ") woke from standby on port " + std::to_string(want.port));
            }
            return true;
        };

        if (!wantTranslate.valid()) {
            std::lock_guard<std::mutex> lock(mu_);
            translateProc_.terminate();
            runningTranslate_ = {};
            translateReusedPort_ = false;
        }

        std::string errPrimary;
        if (!ensureSlot(false, wantPrimary, primaryAccel, errPrimary)) {
            std::string msg = "Local AI Offline (" + (errPrimary.empty() ? "Check Settings" : errPrimary) + ")";
            recordError(msg);
            if (!stopRequested_.load(std::memory_order_acquire) && onStatus) {
                onStatus(false, msg);
            }
            return;
        }
        if (stopRequested_.load(std::memory_order_acquire)) return;

        const std::string accelTag = primaryAccel.effectiveBackend;
        if (wantTranslate.valid()) {
            if (onStatus) onStatus(false, "Loading translator " + wantTranslate.alias + " (" + accelTag + ")...");
            std::string errTrans;
            if (!ensureSlot(true, wantTranslate, transAccel, errTrans)) {
                std::string msg = "Translator Offline (" + (errTrans.empty() ? "Check VRAM" : errTrans) + ")";
                recordError(msg);
                if (!stopRequested_.load(std::memory_order_acquire) && onStatus) {
                    onStatus(false, msg);
                }
                return;
            }
            touchActivity();
            if (!stopRequested_.load(std::memory_order_acquire) && onStatus) {
                onStatus(true, wantPrimary.alias + " + " + wantTranslate.alias + " (Built-in · " + accelTag + ")");
            }
        } else {
            touchActivity();
            if (!stopRequested_.load(std::memory_order_acquire) && onStatus) {
                onStatus(true, wantPrimary.alias + " (Built-in · " + accelTag + ")");
            }
        }
    });
}

void LocalRuntimeManager::startManagedLlamaAsync(const ManagedLlamaConfig& cfg, StatusCallback onStatus,
                                                 bool skipWarmup) {
    signalCancel(stopRequested_);
    std::lock_guard<std::mutex> lcLock(lifecycleMu_);
    InstanceSpec wantPrimary, wantTranslate;
    buildInstanceSpecs(cfg, wantPrimary, wantTranslate);
    startManagedLlamaLocked(cfg, wantPrimary, wantTranslate, std::move(onStatus), skipWarmup);
}

bool LocalRuntimeManager::ensureManagedLlamaReady(const ManagedLlamaConfig& cfg,
                                                  StatusCallback onStatus,
                                                  const std::atomic<bool>* cancelFlag,
                                                  std::string* outError) {
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;

    InstanceSpec wantPrimary, wantTranslate;
    buildInstanceSpecs(cfg, wantPrimary, wantTranslate);
    if (!wantPrimary.valid() && !wantTranslate.valid()) {
        if (outError) *outError = "Local AI model not configured";
        return false;
    }

    // Fast path: server already running & healthy for matching specs.
    reapFinishedStartupThread();
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!inStandby_.load(std::memory_order_acquire) &&
            !startupInProgress_.load(std::memory_order_acquire) &&
            isSpecReadyLocked(false, wantPrimary) &&
            isSpecReadyLocked(true, wantTranslate)) {
            touchActivity();
            return true;
        }
    }

    // Slow path: wake from standby or attach to an already-running startup.
    {
        std::lock_guard<std::mutex> lcLock(lifecycleMu_);
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;

        bool alreadyReady = false;
        bool alreadyStartingSame = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!inStandby_.load(std::memory_order_acquire) &&
                !startupInProgress_.load(std::memory_order_acquire) &&
                isSpecReadyLocked(false, wantPrimary) &&
                isSpecReadyLocked(true, wantTranslate)) {
                alreadyReady = true;
            } else if (startupInProgress_.load(std::memory_order_acquire) &&
                       !stopRequested_.load(std::memory_order_acquire) &&
                       pendingPrimary_ == wantPrimary &&
                       pendingTranslate_ == wantTranslate) {
                alreadyStartingSame = true;
            }
        }
        if (alreadyReady) {
            touchActivity();
            return true;
        }
        if (!alreadyStartingSame) {
            const bool wakingFromStandby = inStandby_.load(std::memory_order_acquire);
            if (wakingFromStandby) {
                logInfo("Waking managed llama-server from standby for incoming AI request");
            }
            if (onStatus) onStatus(false, "Starting local AI...");
            startManagedLlamaLocked(cfg, wantPrimary, wantTranslate, std::move(onStatus),
                                    /*skipWarmup=*/wakingFromStandby);
        }
    }

    // Wait cooperatively without holding lifecycleMu_ so sleep/shutdown can preempt immediately.
    const uint64_t deadline = platform::monotonicMs() + 65000ULL;
    bool ready = false;
    {
        ScopedCancelWatch cancelWatch(cancelFlag, [this]() {
            std::lock_guard<std::mutex> lk(mu_);
            startupCv_.notify_all();
        });
        std::unique_lock<std::mutex> lock(mu_);
        while (startupInProgress_.load(std::memory_order_acquire)) {
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
            if (stopRequested_.load(std::memory_order_acquire)) return false;
            const uint64_t now = platform::monotonicMs();
            if (now >= deadline) {
                if (outError) *outError = "Timed out starting local AI";
                return false;
            }
            const uint64_t remMs = deadline - now;
            startupCv_.wait_for(lock, std::chrono::milliseconds(remMs), [this, cancelFlag]() {
                return !startupInProgress_.load(std::memory_order_acquire) ||
                       stopRequested_.load(std::memory_order_acquire) ||
                       (cancelFlag && cancelFlag->load(std::memory_order_acquire));
            });
        }

        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            ready = false;
        } else if (isSpecReadyLocked(false, wantPrimary) && isSpecReadyLocked(true, wantTranslate)) {
            touchActivity();
            ready = true;
        } else if (outError) {
            *outError = !lastStartupError_.empty() ? lastStartupError_ : "Local AI failed to start";
        }
    }
    reapFinishedStartupThread();
    return ready;
}

void LocalRuntimeManager::requestStop() {
    signalCancel(stopRequested_);
    std::lock_guard<std::mutex> lock(mu_);
    startupCv_.notify_all();
}

void LocalRuntimeManager::stopManagedLlama() {
    standbyGen_.fetch_add(1, std::memory_order_acq_rel);
    inStandby_.store(false, std::memory_order_release);
    requestStop();
    std::lock_guard<std::mutex> lcLock(lifecycleMu_);
    std::thread prevStartup;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (startupThread_.joinable() && startupThread_.get_id() != std::this_thread::get_id()) {
            prevStartup = std::move(startupThread_);
        }
    }
    if (prevStartup.joinable()) prevStartup.join();
    std::lock_guard<std::mutex> lock(mu_);
    terminateAllLocked();
    pendingPrimary_ = {};
    pendingTranslate_ = {};
}

uint64_t LocalRuntimeManager::requestStandbyForSuspend() {
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const bool activeOrStarting =
            primaryProc_.isAlive() || translateProc_.isAlive() ||
            runningPrimary_.valid() || runningTranslate_.valid() ||
            startupInProgress_.load(std::memory_order_acquire);
        if (!activeOrStarting || inStandby_.load(std::memory_order_acquire)) {
            return 0;
        }
        inStandby_.store(true, std::memory_order_release);
        stopRequested_.store(true, std::memory_order_release);
        gen = standbyGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
        startupCv_.notify_all();
    }
    signalCancel(stopRequested_);
    return gen;
}

uint64_t LocalRuntimeManager::requestStandbyIfIdle(uint64_t nowMs, uint64_t idleTimeoutMs) {
    reapFinishedStartupThread();
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const bool hasRunning = primaryProc_.isAlive() || translateProc_.isAlive();
        if (!shouldUnloadManagedLlamaForIdle(
                hasRunning,
                inStandby_.load(std::memory_order_acquire),
                startupInProgress_.load(std::memory_order_acquire),
                activeRequests_.load(std::memory_order_acquire),
                lastActivityMs_.load(std::memory_order_acquire),
                nowMs,
                idleTimeoutMs)) {
            return 0;
        }
        inStandby_.store(true, std::memory_order_release);
        stopRequested_.store(true, std::memory_order_release);
        gen = standbyGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
        startupCv_.notify_all();
    }
    signalCancel(stopRequested_);
    return gen;
}

void LocalRuntimeManager::stopManagedLlamaForStandby(uint64_t standbyGen) {
    if (standbyGen == 0) return;
    std::lock_guard<std::mutex> lcLock(lifecycleMu_);
    if (standbyGen_.load(std::memory_order_acquire) != standbyGen) return;
    signalCancel(stopRequested_);
    std::thread prevStartup;
    {
        std::lock_guard<std::mutex> lock(mu_);
        startupCv_.notify_all();
        if (startupThread_.joinable() && startupThread_.get_id() != std::this_thread::get_id()) {
            prevStartup = std::move(startupThread_);
        }
    }
    if (prevStartup.joinable()) prevStartup.join();
    if (standbyGen_.load(std::memory_order_acquire) != standbyGen) return;
    std::lock_guard<std::mutex> lock(mu_);
    terminateAllLocked();
}

void LocalRuntimeManager::beginActivity() {
    activeRequests_.fetch_add(1, std::memory_order_acq_rel);
    touchActivity();
}

void LocalRuntimeManager::endActivity() {
    touchActivity();
    const int prev = activeRequests_.fetch_sub(1, std::memory_order_acq_rel);
    if (prev <= 0) activeRequests_.store(0, std::memory_order_release);
}

void LocalRuntimeManager::touchActivity(uint64_t nowMs) {
    lastActivityMs_.store(nowMs > 0 ? nowMs : platform::monotonicMs(), std::memory_order_release);
}

bool LocalRuntimeManager::isRunningOrStarting() const {
    if (startupInProgress_.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(mu_);
    return primaryProc_.isAlive() || translateProc_.isAlive();
}

bool LocalRuntimeManager::shouldUnloadForIdle(uint64_t nowMs, uint64_t idleTimeoutMs) const {
    const uint64_t dl = nextIdleUnloadDeadlineMs(nowMs, idleTimeoutMs);
    return dl != 0 && dl <= nowMs && !startupInProgress_.load(std::memory_order_acquire) &&
           activeRequests_.load(std::memory_order_acquire) <= 0;
}

uint64_t LocalRuntimeManager::nextIdleUnloadDeadlineMs(uint64_t nowMs, uint64_t idleTimeoutMs) const {
    reapFinishedStartupThread();
    const uint64_t now = nowMs > 0 ? nowMs : platform::monotonicMs();
    std::lock_guard<std::mutex> lock(mu_);
    return nextManagedLlamaIdleDeadlineMs(
        primaryProc_.isAlive() || translateProc_.isAlive(),
        inStandby_.load(std::memory_order_acquire),
        startupInProgress_.load(std::memory_order_acquire),
        activeRequests_.load(std::memory_order_acquire),
        lastActivityMs_.load(std::memory_order_acquire),
        now, idleTimeoutMs);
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
    reapFinishedStartupThread();
    if (stopRequested_.load(std::memory_order_acquire) ||
        startupInProgress_.load(std::memory_order_acquire) ||
        inStandby_.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (runningPrimary_.valid() && !primaryReusedPort_ && !primaryProc_.isAlive()) return true;
    if (runningTranslate_.valid() && !translateReusedPort_ && !translateProc_.isAlive()) return true;
    return false;
}

} // namespace hoverdict
