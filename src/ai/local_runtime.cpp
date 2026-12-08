#include "ai/runtime_internal.h"
#include "ai/http_client.h"
#include "common/log.h"

#include <algorithm>

namespace hoverdict {

namespace ai_detail {

std::vector<wchar_t> buildCurrentManagedLlamaEnvBlock() {
    std::vector<std::wstring> entries;
    if (LPWCH raw = GetEnvironmentStringsW()) {
        for (const wchar_t* p = raw; *p != L'\0'; ) {
            std::wstring item(p);
            p += item.size() + 1;
            if (!item.empty()) entries.push_back(std::move(item));
        }
        FreeEnvironmentStringsW(raw);
    }
    return buildManagedLlamaEnvBlock(entries);
}

} // namespace ai_detail

std::vector<wchar_t> buildManagedLlamaEnvBlock(const std::vector<std::wstring>& baseEntries) {
    constexpr wchar_t kKey[] = L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM";
    constexpr size_t kKeyLen = 35;

    std::vector<std::wstring> entries;
    entries.reserve(baseEntries.size() + 1);
    bool hasSetting = false;
    for (const auto& item : baseEntries) {
        if (item.empty()) continue;
        if (item.size() > kKeyLen && item[kKeyLen] == L'=' && _wcsnicmp(item.c_str(), kKey, kKeyLen) == 0) {
            hasSetting = true;
        }
        entries.push_back(item);
    }
    if (!hasSetting) entries.emplace_back(L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1");

    auto envKey = [](const std::wstring& s) {
        size_t pos = s.find(L'=', s.size() > 1 && s[0] == L'=' ? 1 : 0);
        return (pos == std::wstring::npos) ? s : s.substr(0, pos);
    };
    std::stable_sort(entries.begin(), entries.end(), [&](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(envKey(a).c_str(), envKey(b).c_str()) < 0;
    });

    std::vector<wchar_t> block;
    size_t totalChars = 1;
    for (const auto& e : entries) totalChars += e.size() + 1;
    block.reserve(std::max<size_t>(2, totalChars));
    for (const auto& e : entries) {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(L'\0');
    }
    if (block.empty()) block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

bool tryLowerProcessGpuPriority(HANDLE hProcess) {
    if (!hProcess) return false;
    using FnSetGpuPrio = LONG(WINAPI*)(HANDLE, int);
    static FnSetGpuPrio fn = []() -> FnSetGpuPrio {
        HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
        return gdi ? reinterpret_cast<FnSetGpuPrio>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"))
                   : nullptr;
    }();
    return fn && fn(hProcess, 1) == 0;
}

LocalRuntimeManager::~LocalRuntimeManager() { stopManagedLlama(); }

bool LocalRuntimeManager::waitUntilHealthy(int port, int timeoutMs,
                                           const std::atomic<bool>* cancelFlag,
                                           HANDLE managedProcForGpuPrio) {
    uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(std::max(100, timeoutMs));
    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/health";
    bool gpuPrioLowered = (managedProcForGpuPrio == nullptr);
    int gpuPrioAttempts = 0;

    auto maybeLowerGpuPrio = [&]() {
        if (gpuPrioLowered || !managedProcForGpuPrio) return;
        if (tryLowerProcessGpuPriority(managedProcForGpuPrio)) {
            gpuPrioLowered = true;
            logInfo("Lowered managed llama-server WDDM GPU scheduling priority to BELOW_NORMAL");
        } else if (++gpuPrioAttempts >= 40) {
            gpuPrioLowered = true;
        }
    };

    while (GetTickCount64() < deadline) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
        maybeLowerGpuPrio();
        if (!isLocalPortListening(port)) { Sleep(gpuPrioLowered ? 40 : 15); continue; }
        if (httpGet(url, "", 800, cancelFlag).statusCode == 200) { maybeLowerGpuPrio(); return true; }
        for (int i = 0; i < 4; ++i) {
            if ((cancelFlag && cancelFlag->load(std::memory_order_relaxed)) || GetTickCount64() >= deadline) return false;
            maybeLowerGpuPrio();
            Sleep(gpuPrioLowered ? 40 : 15);
        }
    }
    return false;
}

void LocalRuntimeManager::ensureJobLocked() {
    if (jobHandle_) return;
    jobHandle_ = CreateJobObjectW(nullptr, nullptr);
    if (jobHandle_) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(jobHandle_, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }
}

bool LocalRuntimeManager::isProcAliveLocked(HANDLE h) const {
    DWORD code = 0;
    return h && GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
}

bool LocalRuntimeManager::launchInstanceLocked(const InstanceSpec& spec, const ResolvedAccelLaunch& accel,
                                               HANDLE& outProc, std::string& outStatus) {
    std::wstring exeW = resolvePathW(spec.serverExe);
    std::string alias = ai_detail::sanitizeCliToken(spec.alias, false, "local-model");

    std::wstring cmd = L"\"" + exeW + L"\" -m \"" + resolvePathW(spec.modelPath) + L"\"";
    if (!spec.mmprojPath.empty()) cmd += L" --mmproj \"" + resolvePathW(spec.mmprojPath) + L"\"";
    cmd += L" --host 127.0.0.1 --port " + std::to_wstring(spec.port);
    if (!accel.deviceArg.empty()) cmd += L" --device " + utf8ToWide(accel.deviceArg);
    cmd += L" -ngl " + std::to_wstring(accel.effectiveGpuLayers);
    if (accel.disableMmprojOffload && !spec.mmprojPath.empty()) cmd += L" --no-mmproj-offload";
    if (accel.disableOpOffload) cmd += L" --no-op-offload";
    if (spec.cpuThreads > 0) cmd += L" -t " + std::to_wstring(spec.cpuThreads);
    cmd += L" -c " + std::to_wstring(spec.ctxSize > 0 ? spec.ctxSize : 4096);
    cmd += L" --alias " + utf8ToWide(alias);
    cmd += L" --no-ui --parallel 1 --flash-attn " + utf8ToWide(accel.flashAttnArg) + L" --reasoning off";

    ensureJobLocked();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    std::wstring workDir = exeW;
    size_t slash = workDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) workDir.resize(slash);

    std::vector<wchar_t> envBlock = ai_detail::buildCurrentManagedLlamaEnvBlock();
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | managedSubprocessPriorityClass(),
                        envBlock.data(), workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
        outStatus = "Failed to launch llama-server (" + std::to_string(GetLastError()) + ")";
        return false;
    }

    if (jobHandle_) AssignProcessToJobObject(jobHandle_, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    outProc = pi.hProcess;
    outStatus = "Started local llama-server (" + alias + ", " + accel.effectiveBackend +
                ") on port " + std::to_string(spec.port);
    return true;
}

void LocalRuntimeManager::terminateHandleLocked(HANDLE& h) {
    if (!h) return;
    TerminateProcess(h, 0);
    WaitForSingleObject(h, 1500);
    CloseHandle(h);
    h = nullptr;
}

void LocalRuntimeManager::terminateAllLocked() {
    terminateHandleLocked(translateProc_);
    terminateHandleLocked(primaryProc_);
    runningPrimary_ = {};
    runningTranslate_ = {};
    if (jobHandle_) { CloseHandle(jobHandle_); jobHandle_ = nullptr; }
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
    startupThread_ = std::thread([this, cfgCopy, wantPrimary, wantTranslate, onStatus = std::move(onStatus)]() {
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
                HANDLE& hProc = isTranslate ? translateProc_ : primaryProc_;
                InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;
                if (!want.valid()) { terminateHandleLocked(hProc); curSpec = {}; return true; }
                if (isProcAliveLocked(hProc) && curSpec == want) return true;
                terminateHandleLocked(hProc);
                curSpec = {};
            }

            if (isLocalPortListening(want.port) &&
                httpGet("http://127.0.0.1:" + std::to_string(want.port) + "/health", "", 350, &stopRequested_).statusCode == 200) {
                logInfo("Reusing healthy server already listening on port " + std::to_string(want.port));
                return true;
            }
            if (stopRequested_.load(std::memory_order_acquire)) return false;

            ai_detail::ScopedModelLoadGuard loadGuard;
            std::string launchMsg;
            bool launched = false;
            HANDLE dupProc = nullptr;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (stopRequested_.load(std::memory_order_acquire)) return false;
                HANDLE& hProc = isTranslate ? translateProc_ : primaryProc_;
                InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;
                launched = launchInstanceLocked(want, accel, hProc, launchMsg);
                if (launched) {
                    curSpec = want;
                    DuplicateHandle(GetCurrentProcess(), hProc, GetCurrentProcess(), &dupProc,
                                    PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0);
                }
            }
            struct HandleCloser { HANDLE h; ~HandleCloser() { if (h) CloseHandle(h); } } dupGuard{ dupProc };
            if (!launched) { logWarn(launchMsg); outErr = launchMsg; return false; }
            logInfo(launchMsg);

            if (!waitUntilHealthy(want.port, 45000, &stopRequested_, dupProc)) {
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
            terminateHandleLocked(translateProc_);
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

DWORD LocalRuntimeManager::primaryProcessId() const {
    std::lock_guard<std::mutex> lock(mu_);
    return isProcAliveLocked(primaryProc_) ? GetProcessId(primaryProc_) : 0;
}

} // namespace hoverdict
