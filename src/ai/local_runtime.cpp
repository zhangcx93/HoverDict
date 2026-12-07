#include "ai/local_runtime.h"
#include "ai/http_client.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"

#include <algorithm>

namespace hoverdict {

namespace {

bool isLikelyVisionModel(const std::string& id) {
    std::string low = toLowerAscii(id);
    return low.find("vl") != std::string::npos ||
           low.find("vision") != std::string::npos ||
           low.find("qwen3.5") != std::string::npos ||
           low.find("qwen3.8") != std::string::npos ||
           low.find("minicpm-v") != std::string::npos ||
           low.find("llava") != std::string::npos ||
           low.find("gemma3") != std::string::npos ||
           low.find("gemma-3") != std::string::npos ||
           low.find("gemma4") != std::string::npos ||
           low.find("gemma-4") != std::string::npos ||
           low.find("pixtral") != std::string::npos;
}

bool probeOpenAiModels(const std::string& baseUrl,
                       const std::string& runtimeName,
                       const std::atomic<bool>* cancelFlag,
                       DetectedLocalRuntime& out) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
    HttpResponse r = httpGet(baseUrl + "/v1/models", "", 1200, cancelFlag);
    if (!r.ok()) return false;

    JsonValue root;
    if (!JsonValue::parse(r.body, root) || !root.isObject()) return false;
    const auto& data = root.get("data");
    if (!data.isArray()) return false;

    out.found = true;
    out.runtimeName = runtimeName;
    out.endpoint = baseUrl + "/v1/chat/completions";
    out.models.clear();
    out.suggestedVlmModel.clear();

    for (const auto& item : data.asArray()) {
        std::string id = item.get("id").asString();
        if (!id.empty()) {
            out.models.push_back(id);
            if (out.suggestedVlmModel.empty() && isLikelyVisionModel(id)) {
                out.suggestedVlmModel = id;
            }
        }
    }
    if (out.suggestedVlmModel.empty() && !out.models.empty()) {
        out.suggestedVlmModel = out.models[0];
    }
    return true;
}

std::string sanitizeAliasArg(const std::string& raw, const char* fallback) {
    std::string out;
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':') {
            out.push_back(static_cast<char>(c));
        }
    }
    return out.empty() ? std::string(fallback) : out;
}

} // namespace

LocalRuntimeManager::~LocalRuntimeManager() {
    stopManagedLlama();
}

DetectedLocalRuntime LocalRuntimeManager::probeLocalServers(int managedPort,
                                                            const std::atomic<bool>* cancelFlag) {
    DetectedLocalRuntime res;
    if (managedPort > 0 &&
        probeOpenAiModels("http://127.0.0.1:" + std::to_string(managedPort), "llama-server", cancelFlag, res)) {
        return res;
    }
    if (probeOpenAiModels("http://127.0.0.1:11434", "Ollama", cancelFlag, res)) {
        return res;
    }
    if (probeOpenAiModels("http://127.0.0.1:1234", "LM Studio", cancelFlag, res)) {
        return res;
    }
    return res;
}

bool LocalRuntimeManager::waitUntilHealthy(int port, int timeoutMs,
                                           const std::atomic<bool>* cancelFlag) {
    uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(std::max(100, timeoutMs));
    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/health";
    while (GetTickCount64() < deadline) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
        HttpResponse r = httpGet(url, "", 800, cancelFlag);
        if (r.statusCode == 200) return true;
        // Cooperative short sleep chunks so shutdown aborts in < 50ms
        for (int i = 0; i < 5; ++i) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
            if (GetTickCount64() >= deadline) return false;
            Sleep(50);
        }
    }
    return false;
}

void LocalRuntimeManager::ensureJobLocked() {
    if (!jobHandle_) {
        jobHandle_ = CreateJobObjectW(nullptr, nullptr);
        if (jobHandle_) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(jobHandle_, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        }
    }
}

bool LocalRuntimeManager::isProcAliveLocked(HANDLE h) const {
    if (!h) return false;
    DWORD code = 0;
    return GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
}

bool LocalRuntimeManager::launchInstanceLocked(const InstanceSpec& spec,
                                               HANDLE& outProc,
                                               std::string& outStatus) {
    std::wstring exeW = resolvePathW(spec.serverExe);
    std::wstring modelW = resolvePathW(spec.modelPath);
    std::string alias = sanitizeAliasArg(spec.alias, "local-model");

    std::wstring cmd = L"\"" + exeW + L"\" -m \"" + modelW + L"\"";
    if (!spec.mmprojPath.empty()) {
        cmd += L" --mmproj \"" + resolvePathW(spec.mmprojPath) + L"\"";
    }
    cmd += L" --host 127.0.0.1 --port " + std::to_wstring(spec.port);
    cmd += L" -ngl " + std::to_wstring(spec.gpuLayers);
    cmd += L" -c " + std::to_wstring(spec.ctxSize > 0 ? spec.ctxSize : 4096);
    cmd += L" --alias " + utf8ToWide(alias);
    cmd += L" --no-ui --parallel 1 --flash-attn on --reasoning off";

    ensureJobLocked();

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    std::wstring workDir = exeW;
    size_t slash = workDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) workDir.resize(slash);

    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED,
                             nullptr, workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
    if (!ok) {
        outStatus = "Failed to launch llama-server (" + std::to_string(GetLastError()) + ")";
        return false;
    }

    if (jobHandle_) {
        AssignProcessToJobObject(jobHandle_, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    outProc = pi.hProcess;

    outStatus = "Started local llama-server (" + alias + ") on port " + std::to_string(spec.port);
    return true;
}

void LocalRuntimeManager::terminateHandleLocked(HANDLE& h) {
    if (h) {
        TerminateProcess(h, 0);
        WaitForSingleObject(h, 1500);
        CloseHandle(h);
        h = nullptr;
    }
}

void LocalRuntimeManager::terminateAllLocked() {
    terminateHandleLocked(translateProc_);
    terminateHandleLocked(primaryProc_);
    runningPrimary_ = {};
    runningTranslate_ = {};
    if (jobHandle_) {
        CloseHandle(jobHandle_);
        jobHandle_ = nullptr;
    }
}

void LocalRuntimeManager::startManagedLlamaAsync(const ManagedLlamaConfig& cfg, StatusCallback onStatus) {
    // Cancel any in-flight startup thread first
    stopRequested_.store(true, std::memory_order_release);
    if (startupThread_.joinable()) {
        startupThread_.join();
    }

    InstanceSpec wantPrimary;
    if (cfg.autoStart && !cfg.serverExe.empty() && !cfg.modelPath.empty()) {
        wantPrimary.serverExe = cfg.serverExe;
        wantPrimary.modelPath = cfg.modelPath;
        wantPrimary.mmprojPath = cfg.mmprojPath;
        wantPrimary.alias = sanitizeAliasArg(cfg.modelAlias, "local-vlm");
        wantPrimary.port = cfg.port > 0 ? cfg.port : 18080;
        wantPrimary.gpuLayers = cfg.gpuLayers;
        wantPrimary.ctxSize = cfg.ctxSize > 0 ? cfg.ctxSize : 4096;
    }

    InstanceSpec wantTranslate;
    if (cfg.translateAutoStart && !cfg.serverExe.empty() && !cfg.translateModelPath.empty()) {
        wantTranslate.serverExe = cfg.serverExe;
        wantTranslate.modelPath = cfg.translateModelPath;
        wantTranslate.mmprojPath.clear();
        wantTranslate.alias = sanitizeAliasArg(cfg.translateModelAlias, "local-mt");
        int tp = cfg.translatePort > 0 ? cfg.translatePort : 18081;
        if (wantPrimary.valid() && tp == wantPrimary.port) tp = wantPrimary.port + 1;
        wantTranslate.port = tp;
        wantTranslate.gpuLayers = cfg.translateGpuLayers;
        wantTranslate.ctxSize = cfg.translateCtxSize > 0 ? cfg.translateCtxSize : 2048;
    }

    if (!wantPrimary.valid() && !wantTranslate.valid()) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            terminateAllLocked();
        }
        if (onStatus) onStatus(false, "Local AI model not configured");
        return;
    }

    stopRequested_.store(false, std::memory_order_release);
    startupThread_ = std::thread([this, wantPrimary, wantTranslate, onStatus = std::move(onStatus)]() {
        auto ensureSlot = [&](bool isTranslate, const InstanceSpec& want, std::string& outErr) -> bool {
            if (stopRequested_.load(std::memory_order_acquire)) return false;

            bool needLaunch = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                HANDLE& hProc = isTranslate ? translateProc_ : primaryProc_;
                InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;

                if (!want.valid()) {
                    terminateHandleLocked(hProc);
                    curSpec = {};
                    return true;
                }
                if (isProcAliveLocked(hProc) && curSpec == want) {
                    return true; // Unchanged & still alive -> reuse immediately!
                }
                terminateHandleLocked(hProc);
                curSpec = {};
                needLaunch = true;
            }

            if (!needLaunch || !want.valid()) return true;

            // Check if an external server is already serving on this port (only if we didn't just kill ours)
            std::string healthUrl = "http://127.0.0.1:" + std::to_string(want.port) + "/health";
            if (httpGet(healthUrl, "", 350, &stopRequested_).statusCode == 200) {
                logInfo("Reusing healthy server already listening on port " + std::to_string(want.port));
                return true;
            }
            if (stopRequested_.load(std::memory_order_acquire)) return false;

            std::string launchMsg;
            bool launched = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (stopRequested_.load(std::memory_order_acquire)) return false;
                HANDLE& hProc = isTranslate ? translateProc_ : primaryProc_;
                InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;
                launched = launchInstanceLocked(want, hProc, launchMsg);
                if (launched) curSpec = want;
            }
            if (!launched) {
                logWarn(launchMsg);
                outErr = launchMsg;
                return false;
            }
            logInfo(launchMsg);

            if (!waitUntilHealthy(want.port, 45000, &stopRequested_)) {
                outErr = "Timed out waiting for " + want.alias;
                return false;
            }
            if (stopRequested_.load(std::memory_order_acquire)) return false;

            // Warmup tiny 1-token request so GPU shaders/KV cache initialize before first user hover
            std::string chatUrl = "http://127.0.0.1:" + std::to_string(want.port) + "/v1/chat/completions";
            bool hasVision = !want.mmprojPath.empty();
            std::string body = hasVision
                ? (std::string(R"({"model":")") + want.alias +
                   R"(","max_tokens":1,"messages":[{"role":"user","content":[{"type":"text","text":"ok"},{"type":"image_url","image_url":{"url":"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAACAAAAAgCAIAAAD8GO2jAAAAJklEQVR4nO3NMQ0AAAwDoEqv9KrYsQQMkB6LQCAQCAQCgUAg+BIMLd4AW+JNPdoAAAAASUVORK5CYII="}}]}]})")
                : (std::string(R"({"model":")") + want.alias +
                   R"(","max_tokens":1,"messages":[{"role":"user","content":"hi"}]})");
            httpPostJson(chatUrl, body, "", 30000, &stopRequested_);
            if (!stopRequested_.load(std::memory_order_acquire)) {
                logInfo("Local llama-server (" + want.alias + ") warmup complete on port " + std::to_string(want.port));
            }
            return true;
        };

        // Stop translator slot first if not wanted (frees VRAM before launching a bigger primary model!)
        if (!wantTranslate.valid()) {
            std::lock_guard<std::mutex> lock(mu_);
            terminateHandleLocked(translateProc_);
            runningTranslate_ = {};
        }

        std::string errPrimary;
        bool okPrimary = ensureSlot(false, wantPrimary, errPrimary);
        if (stopRequested_.load(std::memory_order_acquire)) return;

        if (!okPrimary) {
            if (onStatus) onStatus(false, "Local AI Offline (" + (errPrimary.empty() ? "Check Settings" : errPrimary) + ")");
            return;
        }

        if (wantTranslate.valid()) {
            if (onStatus) onStatus(false, "Loading translator " + wantTranslate.alias + "...");
            std::string errTrans;
            bool okTrans = ensureSlot(true, wantTranslate, errTrans);
            if (stopRequested_.load(std::memory_order_acquire)) return;
            if (!okTrans) {
                if (onStatus) onStatus(false, "Translator Offline (" + (errTrans.empty() ? "Check VRAM" : errTrans) + ")");
                return;
            }
            if (onStatus) {
                onStatus(true, wantPrimary.alias + " + " + wantTranslate.alias + " (Local Ready)");
            }
        } else {
            if (onStatus) {
                onStatus(true, wantPrimary.alias + " (Local Ready)");
            }
        }
    });
}

void LocalRuntimeManager::stopManagedLlama() {
    stopRequested_.store(true, std::memory_order_release);
    if (startupThread_.joinable()) {
        startupThread_.join();
    }
    std::lock_guard<std::mutex> lock(mu_);
    terminateAllLocked();
}

bool LocalRuntimeManager::isManagedRunning() const {
    std::lock_guard<std::mutex> lock(mu_);
    return isProcAliveLocked(primaryProc_) || isProcAliveLocked(translateProc_);
}

} // namespace hoverdict
