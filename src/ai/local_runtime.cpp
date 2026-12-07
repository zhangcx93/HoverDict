#include "ai/local_runtime.h"
#include "ai/http_client.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"

#include <iphlpapi.h>
#include <setupapi.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <sstream>

namespace hoverdict {

namespace {

// Windows GUID_DEVCLASS_COMPUTEACCELERATOR {F01A9D53-3FF6-48D2-9F97-C8A7004BE10C}
// Standard Windows 11 Device Manager class for Intel AI Boost, AMD Ryzen AI IPU, and Qualcomm Hexagon NPU.
static const GUID kGuidComputeAccelerator = {
    0xF01A9D53, 0x3FF6, 0x48D2, { 0x9F, 0x97, 0xC8, 0xA7, 0x00, 0x4B, 0xE1, 0x0C }
};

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
                       const std::string& apiKey,
                       const std::atomic<bool>* cancelFlag,
                       DetectedLocalRuntime& out) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;

    // Fast-fail loopback ports that have no TCP listener (~0.05ms vs 1200ms connect timeout)
    const std::string prefix = "http://127.0.0.1:";
    if (baseUrl.rfind(prefix, 0) == 0) {
        size_t pos = prefix.size();
        int port = 0;
        while (pos < baseUrl.size() && baseUrl[pos] >= '0' && baseUrl[pos] <= '9') {
            port = port * 10 + (baseUrl[pos] - '0');
            ++pos;
        }
        if (port > 0 && port <= 65535 && !LocalRuntimeManager::isLocalPortListening(port)) {
            return false;
        }
    }

    HttpResponse r = httpGet(baseUrl + "/v1/models", apiKey, 1200, cancelFlag);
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

std::string sanitizeDeviceArg(const std::string& raw) {
    std::string out;
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ',' || c == ':' || c == '.') {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string shortDeviceName(const std::string& desc) {
    size_t paren = desc.find('(');
    std::string s = (paren == std::string::npos) ? desc : desc.substr(0, paren);
    return trimAscii(s);
}

std::vector<wchar_t> buildCurrentManagedLlamaEnvBlock() {
    std::vector<std::wstring> entries;
    LPWCH raw = GetEnvironmentStringsW();
    if (raw) {
        const wchar_t* p = raw;
        while (*p != L'\0') {
            std::wstring item(p);
            p += item.size() + 1;
            if (!item.empty()) {
                entries.push_back(std::move(item));
            }
        }
        FreeEnvironmentStringsW(raw);
    }
    return buildManagedLlamaEnvBlock(entries);
}

bool captureProcessOutput(const std::wstring& exeW,
                          const std::wstring& argsW,
                          int timeoutMs,
                          const std::atomic<bool>* cancelFlag,
                          std::string& outText) {
    outText.clear();
    if (exeW.empty() || GetFileAttributesW(exeW.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return false;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    si.hStdInput = nullptr;

    std::wstring cmd = L"\"" + exeW + L"\" " + argsW;
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    std::wstring workDir = exeW;
    size_t slash = workDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) workDir.resize(slash);

    std::vector<wchar_t> envBlock = buildCurrentManagedLlamaEnvBlock();
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | LocalRuntimeManager::managedSubprocessPriorityClass(),
                             envBlock.data(), workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
    CloseHandle(writePipe);
    if (!ok) {
        CloseHandle(readPipe);
        return false;
    }

    uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(std::max(300, timeoutMs));
    char buf[1024];
    bool exited = false;

    while (GetTickCount64() < deadline) {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            TerminateProcess(pi.hProcess, 0);
            break;
        }
        DWORD avail = 0;
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD rd = 0;
            if (ReadFile(readPipe, buf, std::min<DWORD>(avail, sizeof(buf)), &rd, nullptr) && rd > 0) {
                outText.append(buf, rd);
                if (outText.size() > 32768) break;
            }
        } else {
            DWORD waitRes = WaitForSingleObject(pi.hProcess, 25);
            if (waitRes == WAIT_OBJECT_0) {
                exited = true;
                // Drain remaining bytes
                while (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                    DWORD rd = 0;
                    if (!ReadFile(readPipe, buf, std::min<DWORD>(avail, sizeof(buf)), &rd, nullptr) || rd == 0) break;
                    outText.append(buf, rd);
                    if (outText.size() > 32768) break;
                }
                break;
            }
        }
    }

    if (!exited) {
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 300);
    }

    CloseHandle(readPipe);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return !outText.empty();
}

} // namespace

std::string HardwareAccelInventory::summaryLine() const {
    if (!probed) return "Probing compute hardware...";
    std::string gpuPart = hasRuntimeGpu()
        ? ("GPU: " + shortDeviceName(primaryGpuDesc()) + " (" + primaryGpuId() + ")")
        : "GPU: None";

    std::string npuPart;
    if (hasRuntimeNpu()) {
        npuPart = "NPU: " + shortDeviceName(primaryNpuDesc()) + " (" + primaryNpuId() + ")";
    } else if (hasSystemNpu()) {
        npuPart = "NPU: " + systemNpuNames[0] + " (needs NPU runtime)";
    } else {
        npuPart = "NPU: Not detected";
    }
    return gpuPart + "  ·  " + npuPart;
}

std::vector<ComputeDeviceInfo> parseLlamaListDevicesOutput(const std::string& output) {
    std::vector<ComputeDeviceInfo> devices;
    std::istringstream iss(output);
    std::string line;
    bool sawHeader = false;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string trimmed = trimAscii(line);
        if (trimmed.empty()) continue;

        std::string low = toLowerAscii(trimmed);
        if (low.find("available devices") != std::string::npos) {
            sawHeader = true;
            continue;
        }
        // Parse lines of form "Vulkan0: NVIDIA GeForce RTX 4090 (24138 MiB, 23370 MiB free)"
        size_t colon = trimmed.find(':');
        if (colon == std::string::npos || colon == 0) continue;

        std::string id = trimAscii(trimmed.substr(0, colon));
        std::string desc = trimAscii(trimmed.substr(colon + 1));
        if (id.empty() || id.find(' ') != std::string::npos) continue;

        // Ignore log lines if output had logging before "Available devices:"
        std::string idLow = toLowerAscii(id);
        std::string descLow = toLowerAscii(desc);
        bool looksDeviceId = sawHeader ||
            idLow.rfind("vulkan", 0) == 0 || idLow.rfind("cuda", 0) == 0 ||
            idLow.rfind("rocm", 0) == 0 || idLow.rfind("hip", 0) == 0 ||
            idLow.rfind("sycl", 0) == 0 || idLow.rfind("opencl", 0) == 0 ||
            idLow.rfind("htp", 0) == 0 || idLow.rfind("npu", 0) == 0 ||
            idLow.rfind("qnn", 0) == 0 || idLow.rfind("openvino", 0) == 0 ||
            idLow.rfind("dml", 0) == 0 || idLow.rfind("kompute", 0) == 0 ||
            idLow.rfind("metal", 0) == 0;
        if (!looksDeviceId) continue;

        ComputeDeviceInfo dev;
        dev.id = id;
        dev.description = desc;

        std::string combined = idLow + " " + descLow;
        if (combined.find("npu") != std::string::npos ||
            combined.find("htp") != std::string::npos ||
            combined.find("hexagon") != std::string::npos ||
            combined.find("qnn") != std::string::npos ||
            combined.find("neural") != std::string::npos ||
            combined.find("ai boost") != std::string::npos ||
            combined.find("ryzen ai") != std::string::npos ||
            combined.find("ipu") != std::string::npos) {
            dev.isNpu = true;
        } else if (idLow != "cpu" &&
                   (idLow.rfind("vulkan", 0) == 0 || idLow.rfind("cuda", 0) == 0 ||
                    idLow.rfind("rocm", 0) == 0 || idLow.rfind("hip", 0) == 0 ||
                    idLow.rfind("sycl", 0) == 0 || idLow.rfind("opencl", 0) == 0 ||
                    idLow.rfind("dml", 0) == 0 || idLow.rfind("kompute", 0) == 0 ||
                    idLow.rfind("metal", 0) == 0 ||
                    combined.find("nvidia") != std::string::npos ||
                    combined.find("geforce") != std::string::npos ||
                    combined.find("radeon") != std::string::npos ||
                    combined.find("intel") != std::string::npos ||
                    combined.find("gpu") != std::string::npos)) {
            dev.isGpu = true;
        }

        devices.push_back(std::move(dev));
    }
    return devices;
}

std::vector<std::string> detectSystemNpuDevices() {
    std::vector<std::string> names;
    HDEVINFO hDevInfo = SetupDiGetClassDevsW(&kGuidComputeAccelerator, nullptr, nullptr, DIGCF_PRESENT);
    if (hDevInfo == INVALID_HANDLE_VALUE) return names;

    SP_DEVINFO_DATA devData{};
    devData.cbSize = sizeof(devData);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(hDevInfo, i, &devData); ++i) {
        wchar_t buf[256]{};
        DWORD regType = 0;
        bool got = SetupDiGetDeviceRegistryPropertyW(
            hDevInfo, &devData, SPDRP_FRIENDLYNAME, &regType,
            reinterpret_cast<PBYTE>(buf), sizeof(buf), nullptr) != FALSE;
        if (!got || !buf[0]) {
            got = SetupDiGetDeviceRegistryPropertyW(
                hDevInfo, &devData, SPDRP_DEVICEDESC, &regType,
                reinterpret_cast<PBYTE>(buf), sizeof(buf), nullptr) != FALSE;
        }
        if (got && buf[0]) {
            std::string utf8 = trimAscii(wideToUtf8(buf));
            if (!utf8.empty()) names.push_back(std::move(utf8));
        }
    }
    SetupDiDestroyDeviceInfoList(hDevInfo);
    return names;
}

bool shouldProbeHardwareBeforeLaunch(const ManagedLlamaConfig& cfg, bool hasCachedInventory) {
    if (hasCachedInventory) return false;
    std::string modeLow = toLowerAscii(trimAscii(cfg.accelMode));
    if (modeLow != "npu") return false;
    return sanitizeDeviceArg(cfg.accelDevice).empty();
}

ResolvedAccelLaunch resolveAccelLaunch(const ManagedLlamaConfig& cfg,
                                       bool isTranslateSlot,
                                       const HardwareAccelInventory& inv) {
    ResolvedAccelLaunch res;
    std::string mode = toLowerAscii(trimAscii(cfg.accelMode));
    if (mode != "gpu" && mode != "npu" && mode != "cpu") mode = "auto";

    std::string overrideDev = sanitizeDeviceArg(cfg.accelDevice);
    int rawLayers = isTranslateSlot ? cfg.translateGpuLayers : cfg.gpuLayers;
    int offloadLayers = (rawLayers > 0) ? rawLayers : 99;

    std::string faPref = toLowerAscii(trimAscii(cfg.flashAttn));
    if (faPref != "on" && faPref != "off") faPref = "auto";

    auto setCpu = [&](const std::string& label, const std::string& warn = "") {
        res.effectiveBackend = label;
        res.deviceArg = "none";
        res.effectiveGpuLayers = 0;
        res.disableMmprojOffload = true;
        res.disableOpOffload = true;
        res.flashAttnArg = (faPref == "on" || faPref == "off") ? faPref : "auto";
        res.warning = warn;
    };

    if (mode == "cpu") {
        setCpu("CPU");
        return res;
    }

    if (mode == "npu") {
        if (!overrideDev.empty()) {
            res.effectiveBackend = "NPU";
            res.deviceArg = overrideDev;
            res.effectiveGpuLayers = offloadLayers;
            res.flashAttnArg = faPref;
            return res;
        }
        if (inv.hasRuntimeNpu()) {
            res.effectiveBackend = "NPU";
            res.deviceArg = inv.primaryNpuId();
            res.effectiveGpuLayers = offloadLayers;
            res.flashAttnArg = faPref;
            return res;
        }
        setCpu("CPU (NPU fallback)",
               "No NPU backend found in current llama-server build; running on CPU");
        return res;
    }

    if (mode == "gpu") {
        if (!overrideDev.empty()) {
            res.effectiveBackend = "GPU";
            res.deviceArg = overrideDev;
            res.effectiveGpuLayers = offloadLayers;
            res.flashAttnArg = (faPref == "off") ? "off" : "on";
            return res;
        }
        if (inv.hasRuntimeGpu()) {
            res.effectiveBackend = "GPU";
            res.deviceArg = inv.primaryGpuId();
            res.effectiveGpuLayers = offloadLayers;
            res.flashAttnArg = (faPref == "off") ? "off" : "on";
            return res;
        }
        if (inv.probed) {
            setCpu("CPU (GPU fallback)",
                   "No GPU compute device reported by llama-server; running on CPU");
            return res;
        }
        res.effectiveBackend = "GPU";
        res.deviceArg.clear();
        res.effectiveGpuLayers = offloadLayers;
        res.flashAttnArg = (faPref == "off") ? "off" : "on";
        return res;
    }

    // mode == "auto"
    if (!overrideDev.empty()) {
        res.effectiveBackend = "Custom Device";
        res.deviceArg = overrideDev;
        res.effectiveGpuLayers = rawLayers;
        res.flashAttnArg = faPref;
        return res;
    }
    if (inv.hasRuntimeGpu()) {
        res.effectiveBackend = "GPU";
        res.deviceArg = inv.primaryGpuId();
        res.effectiveGpuLayers = rawLayers;
        res.flashAttnArg = (faPref == "off") ? "off" : "on";
        return res;
    }
    if (inv.hasRuntimeNpu()) {
        res.effectiveBackend = "NPU";
        res.deviceArg = inv.primaryNpuId();
        res.effectiveGpuLayers = rawLayers;
        res.flashAttnArg = faPref;
        return res;
    }
    if (inv.probed) {
        setCpu("CPU");
        return res;
    }
    res.effectiveBackend = "Auto";
    res.deviceArg.clear();
    res.effectiveGpuLayers = rawLayers;
    res.flashAttnArg = faPref;
    return res;
}

std::string inferExternalServerLabel(const std::string& endpoint) {
    std::string low = toLowerAscii(endpoint);
    if (low.find(":11434") != std::string::npos || low.find("ollama") != std::string::npos) {
        return "Ollama";
    }
    if (low.find(":1234") != std::string::npos || low.find("lmstudio") != std::string::npos) {
        return "LM Studio";
    }
    return "External Local";
}

LocalRuntimeManager::~LocalRuntimeManager() {
    stopManagedLlama();
}

DetectedLocalRuntime LocalRuntimeManager::probeExternalServers(const std::atomic<bool>* cancelFlag) {
    DetectedLocalRuntime res;
    if (probeOpenAiModels("http://127.0.0.1:11434", "Ollama", "", cancelFlag, res)) {
        return res;
    }
    if (probeOpenAiModels("http://127.0.0.1:1234", "LM Studio", "", cancelFlag, res)) {
        return res;
    }
    if (probeOpenAiModels("http://127.0.0.1:8080", "External llama-server", "", cancelFlag, res)) {
        return res;
    }
    return res;
}

DetectedLocalRuntime LocalRuntimeManager::probeLocalServers(int managedPort,
                                                            const std::atomic<bool>* cancelFlag) {
    DetectedLocalRuntime res;
    if (probeOpenAiModels("http://127.0.0.1:11434", "Ollama", "", cancelFlag, res)) {
        return res;
    }
    if (probeOpenAiModels("http://127.0.0.1:1234", "LM Studio", "", cancelFlag, res)) {
        return res;
    }
    if (managedPort > 0 &&
        probeOpenAiModels("http://127.0.0.1:" + std::to_string(managedPort), "llama-server", "", cancelFlag, res)) {
        return res;
    }
    return res;
}

DetectedLocalRuntime LocalRuntimeManager::probeEndpointModels(const std::string& chatCompletionsEndpoint,
                                                              const std::string& apiKey,
                                                              const std::atomic<bool>* cancelFlag) {
    DetectedLocalRuntime res;
    std::string ep = trimAscii(chatCompletionsEndpoint);
    if (ep.empty()) return res;

    std::string base = ep;
    size_t v1Pos = base.find("/v1/");
    if (v1Pos != std::string::npos) {
        base.resize(v1Pos);
    } else {
        while (!base.empty() && base.back() == '/') base.pop_back();
    }
    probeOpenAiModels(base, inferExternalServerLabel(ep), apiKey, cancelFlag, res);
    return res;
}

namespace {

struct HwProbeCacheState {
    std::mutex mu;
    std::condition_variable cv;
    bool probing = false;
    int activeModelLoads = 0;
    std::wstring probingExeW;
    std::wstring cachedExeW;
    HardwareAccelInventory cachedInv;
};

HwProbeCacheState& hwProbeCache() {
    static HwProbeCacheState s;
    return s;
}

struct ScopedModelLoadGuard {
    ScopedModelLoadGuard() {
        auto& c = hwProbeCache();
        std::lock_guard<std::mutex> lock(c.mu);
        ++c.activeModelLoads;
    }
    ~ScopedModelLoadGuard() {
        auto& c = hwProbeCache();
        {
            std::lock_guard<std::mutex> lock(c.mu);
            if (c.activeModelLoads > 0) --c.activeModelLoads;
        }
        c.cv.notify_all();
    }
};

} // namespace

bool LocalRuntimeManager::tryGetCachedHardwareAccel(const std::string& serverExe,
                                                    HardwareAccelInventory& out) {
    std::string exe = serverExe.empty() ? "runtime/llama-server.exe" : serverExe;
    std::wstring exeW = resolvePathW(exe);
    auto& cache = hwProbeCache();
    std::lock_guard<std::mutex> lock(cache.mu);
    if (cache.cachedInv.probed && cache.cachedExeW == exeW) {
        out = cache.cachedInv;
        return true;
    }
    return false;
}

bool LocalRuntimeManager::isLocalPortListening(int port) {
    if (port <= 0 || port > 65535) return false;

    DWORD size = 0;
    DWORD rc = GetTcpTable(nullptr, &size, FALSE);
    if (rc != ERROR_INSUFFICIENT_BUFFER && rc != NO_ERROR) {
        return true; // Conservative fallback: let HTTP probe decide
    }
    if (size < sizeof(MIB_TCPTABLE)) return false;

    std::vector<uint8_t> buf(size + 4096);
    auto* table = reinterpret_cast<PMIB_TCPTABLE>(buf.data());
    DWORD bufSize = static_cast<DWORD>(buf.size());
    rc = GetTcpTable(table, &bufSize, FALSE);
    if (rc == ERROR_INSUFFICIENT_BUFFER && bufSize > buf.size()) {
        buf.resize(bufSize + 4096);
        table = reinterpret_cast<PMIB_TCPTABLE>(buf.data());
        bufSize = static_cast<DWORD>(buf.size());
        rc = GetTcpTable(table, &bufSize, FALSE);
    }
    if (rc != NO_ERROR) {
        return true; // Conservative fallback
    }

    constexpr DWORD kLoopbackAddr = 0x0100007Fu; // 127.0.0.1 in network byte order (little-endian host)
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCPROW& row = table->table[i];
        if (row.dwState != MIB_TCP_STATE_LISTEN) continue;
        if (row.dwLocalAddr != 0 && row.dwLocalAddr != kLoopbackAddr) continue;
        int rowPort = static_cast<int>(((row.dwLocalPort & 0xFFu) << 8) | ((row.dwLocalPort >> 8) & 0xFFu));
        if (rowPort == port) return true;
    }
    return false;
}

HardwareAccelInventory LocalRuntimeManager::probeHardwareAccel(const std::string& serverExe,
                                                               const std::atomic<bool>* cancelFlag) {
    std::string exe = serverExe.empty() ? "runtime/llama-server.exe" : serverExe;
    std::wstring exeW = resolvePathW(exe);

    auto& cache = hwProbeCache();
    {
        uint64_t waitDeadline = GetTickCount64() + 10000ULL;
        std::unique_lock<std::mutex> lock(cache.mu);
        while (true) {
            if (cache.cachedInv.probed && cache.cachedExeW == exeW) {
                return cache.cachedInv;
            }
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
                return HardwareAccelInventory{};
            }
            // Do not spawn a second Vulkan-initializing `llama-server --list-devices` process
            // while managed llama-server is actively uploading VRAM / compiling shaders (causes DWM spikes).
            const bool modelLoading = (cache.activeModelLoads > 0 && GetTickCount64() < waitDeadline);
            if (!cache.probing && !modelLoading) {
                cache.probing = true;
                cache.probingExeW = exeW;
                break;
            }
            cache.cv.wait_for(lock, std::chrono::milliseconds(30));
        }
    }

    HardwareAccelInventory inv;
    inv.systemNpuNames = detectSystemNpuDevices();

    std::string out;
    if (captureProcessOutput(exeW, L"--list-devices", 3500, cancelFlag, out)) {
        inv.runtimeDevices = parseLlamaListDevicesOutput(out);
    }
    const bool cancelled = (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    if (!cancelled) {
        inv.probed = true;
    }

    {
        std::lock_guard<std::mutex> lock(cache.mu);
        if (!cancelled) {
            cache.cachedExeW = exeW;
            cache.cachedInv = inv;
        }
        cache.probing = false;
        cache.probingExeW.clear();
    }
    cache.cv.notify_all();
    return inv;
}

std::vector<wchar_t> buildManagedLlamaEnvBlock(const std::vector<std::wstring>& baseEntries) {
    constexpr wchar_t kDisableHostVidmemKey[] = L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM";
    constexpr size_t kDisableHostVidmemKeyLen = 35;

    std::vector<std::wstring> entries;
    entries.reserve(baseEntries.size() + 1);
    bool hasHostVidmemSetting = false;
    for (const auto& item : baseEntries) {
        if (item.empty()) continue;
        if (item.size() > kDisableHostVidmemKeyLen &&
            item[kDisableHostVidmemKeyLen] == L'=' &&
            _wcsnicmp(item.c_str(), kDisableHostVidmemKey, kDisableHostVidmemKeyLen) == 0) {
            hasHostVidmemSetting = true;
        }
        entries.push_back(item);
    }
    if (!hasHostVidmemSetting) {
        entries.emplace_back(L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1");
    }

    auto envKey = [](const std::wstring& s) -> std::wstring {
        // Drive-current-directory entries like "=C:=C:\..." have '=' at index 0.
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
    if (!fn) return false;
    // D3DKMT_SCHEDULINGPRIORITYCLASS_BELOW_NORMAL (1): strictly below DWM (REALTIME) and
    // interactive UI (NORMAL) so GPU work never stalls desktop compositing, while preserving full throughput.
    return fn(hProcess, 1) == 0;
}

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
            gpuPrioLowered = true; // Stop retrying if driver/OS does not expose DXG process priority
        }
    };

    while (GetTickCount64() < deadline) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
        maybeLowerGpuPrio();
        if (!isLocalPortListening(port)) {
            Sleep(gpuPrioLowered ? 40 : 15);
            continue;
        }
        HttpResponse r = httpGet(url, "", 800, cancelFlag);
        if (r.statusCode == 200) {
            maybeLowerGpuPrio();
            return true;
        }
        // Cooperative short sleep chunks so shutdown aborts in < 50ms
        for (int i = 0; i < 4; ++i) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
            if (GetTickCount64() >= deadline) return false;
            maybeLowerGpuPrio();
            Sleep(gpuPrioLowered ? 40 : 15);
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
                                               const ResolvedAccelLaunch& accel,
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
    if (!accel.deviceArg.empty()) {
        cmd += L" --device " + utf8ToWide(accel.deviceArg);
    }
    cmd += L" -ngl " + std::to_wstring(accel.effectiveGpuLayers);
    if (accel.disableMmprojOffload && !spec.mmprojPath.empty()) {
        cmd += L" --no-mmproj-offload";
    }
    if (accel.disableOpOffload) {
        cmd += L" --no-op-offload";
    }
    if (spec.cpuThreads > 0) {
        cmd += L" -t " + std::to_wstring(spec.cpuThreads);
    }
    cmd += L" -c " + std::to_wstring(spec.ctxSize > 0 ? spec.ctxSize : 4096);
    cmd += L" --alias " + utf8ToWide(alias);
    cmd += L" --no-ui --parallel 1 --flash-attn " + utf8ToWide(accel.flashAttnArg) + L" --reasoning off";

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

    std::vector<wchar_t> envBlock = buildCurrentManagedLlamaEnvBlock();
    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | managedSubprocessPriorityClass(),
                             envBlock.data(), workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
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

    outStatus = "Started local llama-server (" + alias + ", " + accel.effectiveBackend +
                ") on port " + std::to_string(spec.port);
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
    // Cancel any in-flight startup thread first (serialized by lifecycleMu_ for thread safety)
    stopRequested_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lcLock(lifecycleMu_);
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
        wantPrimary.accelMode = cfg.accelMode;
        wantPrimary.accelDevice = cfg.accelDevice;
        wantPrimary.flashAttn = cfg.flashAttn;
        wantPrimary.cpuThreads = cfg.cpuThreads;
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
        wantTranslate.accelMode = cfg.accelMode;
        wantTranslate.accelDevice = cfg.accelDevice;
        wantTranslate.flashAttn = cfg.flashAttn;
        wantTranslate.cpuThreads = cfg.cpuThreads;
    }

    if (!wantPrimary.valid() && !wantTranslate.valid()) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            terminateAllLocked();
        }
        if (onStatus) onStatus(false, "Local AI model not configured");
        return;
    }

    ManagedLlamaConfig cfgCopy = cfg;
    stopRequested_.store(false, std::memory_order_release);
    startupThread_ = std::thread([this, cfgCopy, wantPrimary, wantTranslate, onStatus = std::move(onStatus)]() {
        // Avoid spawning an extra Vulkan-initializing `llama-server --list-devices` subprocess on boot
        // when Auto/GPU mode is active (llama-server natively picks the primary GPU!). Reuse cached
        // inventory if already probed, and only probe pre-launch when policy requires it (NPU auto-discovery).
        HardwareAccelInventory inv;
        std::string probeExe = wantPrimary.valid() ? wantPrimary.serverExe : wantTranslate.serverExe;
        bool hasCached = tryGetCachedHardwareAccel(probeExe, inv);
        if (shouldProbeHardwareBeforeLaunch(cfgCopy, hasCached)) {
            inv = probeHardwareAccel(probeExe, &stopRequested_);
        }
        if (stopRequested_.load(std::memory_order_acquire)) return;

        ResolvedAccelLaunch primaryAccel = resolveAccelLaunch(cfgCopy, false, inv);
        ResolvedAccelLaunch transAccel = resolveAccelLaunch(cfgCopy, true, inv);
        if (!primaryAccel.warning.empty()) {
            logWarn(primaryAccel.warning);
        }

        auto ensureSlot = [&](bool isTranslate, const InstanceSpec& want, const ResolvedAccelLaunch& accel,
                              std::string& outErr) -> bool {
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

            // Check if an external server is already serving on this port (fast-skip closed ports in <0.1ms!)
            if (isLocalPortListening(want.port)) {
                std::string healthUrl = "http://127.0.0.1:" + std::to_string(want.port) + "/health";
                if (httpGet(healthUrl, "", 350, &stopRequested_).statusCode == 200) {
                    logInfo("Reusing healthy server already listening on port " + std::to_string(want.port));
                    return true;
                }
            }
            if (stopRequested_.load(std::memory_order_acquire)) return false;

            ScopedModelLoadGuard loadGuard;

            std::string launchMsg;
            bool launched = false;
            HANDLE dupProcForGpuPrio = nullptr;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (stopRequested_.load(std::memory_order_acquire)) return false;
                HANDLE& hProc = isTranslate ? translateProc_ : primaryProc_;
                InstanceSpec& curSpec = isTranslate ? runningTranslate_ : runningPrimary_;
                launched = launchInstanceLocked(want, accel, hProc, launchMsg);
                if (launched) {
                    curSpec = want;
                    DuplicateHandle(GetCurrentProcess(), hProc, GetCurrentProcess(), &dupProcForGpuPrio,
                                    PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                    FALSE, 0);
                }
            }
            struct HandleCloser {
                HANDLE h = nullptr;
                ~HandleCloser() { if (h) CloseHandle(h); }
            } dupGuard{ dupProcForGpuPrio };

            if (!launched) {
                logWarn(launchMsg);
                outErr = launchMsg;
                return false;
            }
            logInfo(launchMsg);

            if (!waitUntilHealthy(want.port, 45000, &stopRequested_, dupProcForGpuPrio)) {
                outErr = "Timed out waiting for " + want.alias;
                return false;
            }
            if (stopRequested_.load(std::memory_order_acquire)) return false;

            // Warmup tiny 1-token request so GPU/NPU/CPU shaders & KV cache initialize before first user hover
            std::string chatUrl = "http://127.0.0.1:" + std::to_string(want.port) + "/v1/chat/completions";
            bool hasVision = !want.mmprojPath.empty();
            std::string body = hasVision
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

        // Stop translator slot first if not wanted (frees VRAM before launching a bigger primary model!)
        if (!wantTranslate.valid()) {
            std::lock_guard<std::mutex> lock(mu_);
            terminateHandleLocked(translateProc_);
            runningTranslate_ = {};
        }

        std::string errPrimary;
        bool okPrimary = ensureSlot(false, wantPrimary, primaryAccel, errPrimary);
        if (stopRequested_.load(std::memory_order_acquire)) return;

        if (!okPrimary) {
            if (onStatus) onStatus(false, "Local AI Offline (" + (errPrimary.empty() ? "Check Settings" : errPrimary) + ")");
            return;
        }

        const std::string accelTag = primaryAccel.effectiveBackend;
        if (wantTranslate.valid()) {
            if (onStatus) onStatus(false, "Loading translator " + wantTranslate.alias + " (" + accelTag + ")...");
            std::string errTrans;
            bool okTrans = ensureSlot(true, wantTranslate, transAccel, errTrans);
            if (stopRequested_.load(std::memory_order_acquire)) return;
            if (!okTrans) {
                if (onStatus) onStatus(false, "Translator Offline (" + (errTrans.empty() ? "Check VRAM" : errTrans) + ")");
                return;
            }
            if (onStatus) {
                onStatus(true, wantPrimary.alias + " + " + wantTranslate.alias + " (Built-in · " + accelTag + ")");
            }
        } else {
            if (onStatus) {
                onStatus(true, wantPrimary.alias + " (Built-in · " + accelTag + ")");
            }
        }
    });
}

void LocalRuntimeManager::requestStop() {
    stopRequested_.store(true, std::memory_order_release);
}

void LocalRuntimeManager::stopManagedLlama() {
    stopRequested_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lcLock(lifecycleMu_);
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

DWORD LocalRuntimeManager::primaryProcessId() const {
    std::lock_guard<std::mutex> lock(mu_);
    return isProcAliveLocked(primaryProc_) ? GetProcessId(primaryProc_) : 0;
}

} // namespace hoverdict
