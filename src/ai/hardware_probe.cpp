#include "ai/runtime_internal.h"
#include "ai/http_client.h"
#include "common/json_lite.h"

#include <iphlpapi.h>
#include <setupapi.h>
#include <algorithm>
#include <chrono>
#include <sstream>

namespace hoverdict {

namespace ai_detail {

HwProbeCacheState& hwProbeCache() {
    static HwProbeCacheState s;
    return s;
}

} // namespace ai_detail

namespace {

using namespace ai_detail;

constexpr GUID kGuidComputeAccelerator = {
    0xF01A9D53, 0x3FF6, 0x48D2, { 0x9F, 0x97, 0xC8, 0xA7, 0x00, 0x4B, 0xE1, 0x0C }
};

std::string shortDeviceName(const std::string& desc) {
    size_t paren = desc.find('(');
    return trimAscii((paren == std::string::npos) ? desc : desc.substr(0, paren));
}

bool hasAnyPrefix(const std::string& s, std::initializer_list<const char*> prefixes) {
    for (const char* p : prefixes) if (s.rfind(p, 0) == 0) return true;
    return false;
}

bool hasAnySubstr(const std::string& s, std::initializer_list<const char*> subs) {
    for (const char* sub : subs) if (s.find(sub) != std::string::npos) return true;
    return false;
}

bool probeOpenAiModels(const std::string& baseUrl, const std::string& runtimeName,
                       const std::string& apiKey, const std::atomic<bool>* cancelFlag,
                       DetectedLocalRuntime& out) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;

    const std::string prefix = "http://127.0.0.1:";
    if (baseUrl.rfind(prefix, 0) == 0) {
        size_t pos = prefix.size();
        int port = 0;
        while (pos < baseUrl.size() && baseUrl[pos] >= '0' && baseUrl[pos] <= '9') {
            port = port * 10 + (baseUrl[pos++] - '0');
        }
        if (port > 0 && port <= 65535 && !LocalRuntimeManager::isLocalPortListening(port)) return false;
    }

    HttpResponse r = httpGet(baseUrl + "/v1/models", apiKey, 1200, cancelFlag);
    JsonValue root;
    if (!r.ok() || !JsonValue::parse(r.body, root) || !root.isObject() || !root.get("data").isArray()) {
        return false;
    }

    out.found = true;
    out.runtimeName = runtimeName;
    out.endpoint = baseUrl + "/v1/chat/completions";
    out.models.clear();
    out.suggestedVlmModel.clear();
    for (const auto& item : root.get("data").asArray()) {
        std::string id = item.get("id").asString();
        if (!id.empty()) {
            out.models.push_back(id);
            if (out.suggestedVlmModel.empty() && isLikelyVisionModelName(id)) out.suggestedVlmModel = id;
        }
    }
    if (out.suggestedVlmModel.empty() && !out.models.empty()) out.suggestedVlmModel = out.models[0];
    return true;
}

bool captureProcessOutput(const std::wstring& exeW, const std::wstring& argsW, int timeoutMs,
                          const std::atomic<bool>* cancelFlag, std::string& outText) {
    outText.clear();
    if (exeW.empty() || GetFileAttributesW(exeW.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return false;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = si.hStdError = writePipe;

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
    if (!ok) { CloseHandle(readPipe); return false; }

    auto drainPipe = [&]() {
        char buf[1024];
        DWORD avail = 0;
        while (outText.size() <= 32768 && PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD rd = 0;
            if (!ReadFile(readPipe, buf, std::min<DWORD>(avail, sizeof(buf)), &rd, nullptr) || rd == 0) break;
            outText.append(buf, rd);
        }
    };

    uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(std::max(300, timeoutMs));
    bool exited = false;
    while (GetTickCount64() < deadline && outText.size() <= 32768) {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) { TerminateProcess(pi.hProcess, 0); break; }
        DWORD avail = 0;
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            drainPipe();
        } else if (WaitForSingleObject(pi.hProcess, 25) == WAIT_OBJECT_0) {
            exited = true;
            drainPipe();
            break;
        }
    }
    if (!exited) { TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, 300); }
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
    std::string npuPart = hasRuntimeNpu()
        ? ("NPU: " + shortDeviceName(primaryNpuDesc()) + " (" + primaryNpuId() + ")")
        : (hasSystemNpu() ? ("NPU: " + systemNpuNames[0] + " (needs NPU runtime)") : "NPU: Not detected");
    return gpuPart + "  ·  " + npuPart;
}

std::vector<ComputeDeviceInfo> parseLlamaListDevicesOutput(const std::string& output) {
    std::vector<ComputeDeviceInfo> devices;
    std::istringstream iss(output);
    std::string line;
    bool sawHeader = false;
    while (std::getline(iss, line)) {
        std::string trimmed = trimAscii(line);
        if (trimmed.empty()) continue;
        if (toLowerAscii(trimmed).find("available devices") != std::string::npos) { sawHeader = true; continue; }

        size_t colon = trimmed.find(':');
        if (colon == std::string::npos || colon == 0) continue;
        std::string id = trimAscii(trimmed.substr(0, colon));
        std::string desc = trimAscii(trimmed.substr(colon + 1));
        if (id.empty() || id.find(' ') != std::string::npos) continue;

        std::string idLow = toLowerAscii(id);
        std::string combined = idLow + " " + toLowerAscii(desc);
        bool looksDeviceId = sawHeader || hasAnyPrefix(idLow, {
            "vulkan", "cuda", "rocm", "hip", "sycl", "opencl", "htp", "npu", "qnn", "openvino", "dml", "kompute", "metal"
        });
        if (!looksDeviceId) continue;

        ComputeDeviceInfo dev{ id, desc, false, false };
        if (hasAnySubstr(combined, { "npu", "htp", "hexagon", "qnn", "neural", "ai boost", "ryzen ai", "ipu" })) {
            dev.isNpu = true;
        } else if (idLow != "cpu" &&
                   (hasAnyPrefix(idLow, { "vulkan", "cuda", "rocm", "hip", "sycl", "opencl", "dml", "kompute", "metal" }) ||
                    hasAnySubstr(combined, { "nvidia", "geforce", "radeon", "intel", "gpu" }))) {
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
        auto readProp = [&](DWORD prop) {
            return SetupDiGetDeviceRegistryPropertyW(hDevInfo, &devData, prop, &regType,
                reinterpret_cast<PBYTE>(buf), sizeof(buf), nullptr) != FALSE && buf[0] != 0;
        };
        if (readProp(SPDRP_FRIENDLYNAME) || readProp(SPDRP_DEVICEDESC)) {
            std::string utf8 = trimAscii(wideToUtf8(buf));
            if (!utf8.empty()) names.push_back(std::move(utf8));
        }
    }
    SetupDiDestroyDeviceInfoList(hDevInfo);
    return names;
}

bool shouldProbeHardwareBeforeLaunch(const ManagedLlamaConfig& cfg, bool hasCachedInventory) {
    return !hasCachedInventory &&
           toLowerAscii(trimAscii(cfg.accelMode)) == "npu" &&
           sanitizeCliToken(cfg.accelDevice, true).empty();
}

ResolvedAccelLaunch resolveAccelLaunch(const ManagedLlamaConfig& cfg, bool isTranslateSlot,
                                       const HardwareAccelInventory& inv) {
    ResolvedAccelLaunch res;
    std::string mode = toLowerAscii(trimAscii(cfg.accelMode));
    if (mode != "gpu" && mode != "npu" && mode != "cpu") mode = "auto";
    std::string overrideDev = sanitizeCliToken(cfg.accelDevice, true);
    int rawLayers = isTranslateSlot ? cfg.translateGpuLayers : cfg.gpuLayers;
    int offloadLayers = (rawLayers > 0) ? rawLayers : 99;
    std::string faPref = toLowerAscii(trimAscii(cfg.flashAttn));
    if (faPref != "on" && faPref != "off") faPref = "auto";
    std::string gpuFa = (faPref == "off") ? "off" : "on";

    auto setCpu = [&](const std::string& label, const std::string& warn = "") {
        res = { label, "none", 0, true, true, faPref, warn };
        return res;
    };
    auto setDev = [&](const std::string& label, const std::string& dev, int layers, const std::string& fa) {
        res = { label, dev, layers, false, false, fa, "" };
        return res;
    };

    if (mode == "cpu") return setCpu("CPU");
    if (mode == "npu") {
        if (!overrideDev.empty()) return setDev("NPU", overrideDev, offloadLayers, faPref);
        if (inv.hasRuntimeNpu())  return setDev("NPU", inv.primaryNpuId(), offloadLayers, faPref);
        return setCpu("CPU (NPU fallback)", "No NPU backend found in current llama-server build; running on CPU");
    }
    if (mode == "gpu") {
        if (!overrideDev.empty()) return setDev("GPU", overrideDev, offloadLayers, gpuFa);
        if (inv.hasRuntimeGpu())  return setDev("GPU", inv.primaryGpuId(), offloadLayers, gpuFa);
        if (inv.probed) return setCpu("CPU (GPU fallback)", "No GPU compute device reported by llama-server; running on CPU");
        return setDev("GPU", "", offloadLayers, gpuFa);
    }
    if (!overrideDev.empty()) return setDev("Custom Device", overrideDev, rawLayers, faPref);
    if (inv.hasRuntimeGpu())  return setDev("GPU", inv.primaryGpuId(), rawLayers, gpuFa);
    if (inv.hasRuntimeNpu())  return setDev("NPU", inv.primaryNpuId(), rawLayers, faPref);
    if (inv.probed) return setCpu("CPU");
    return setDev("Auto", "", rawLayers, faPref);
}

std::string inferExternalServerLabel(const std::string& endpoint) {
    std::string low = toLowerAscii(endpoint);
    if (low.find(":11434") != std::string::npos || low.find("ollama") != std::string::npos) return "Ollama";
    if (low.find(":1234") != std::string::npos || low.find("lmstudio") != std::string::npos) return "LM Studio";
    return "External Local";
}

DetectedLocalRuntime LocalRuntimeManager::probeExternalServers(const std::atomic<bool>* cancelFlag) {
    static constexpr std::pair<const char*, const char*> kPorts[] = {
        { "http://127.0.0.1:11434", "Ollama" },
        { "http://127.0.0.1:1234",  "LM Studio" },
        { "http://127.0.0.1:8080",  "External llama-server" }
    };
    DetectedLocalRuntime res;
    for (const auto& [url, name] : kPorts) {
        if (probeOpenAiModels(url, name, "", cancelFlag, res)) return res;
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
    if (v1Pos != std::string::npos) base.resize(v1Pos);
    else while (!base.empty() && base.back() == '/') base.pop_back();
    probeOpenAiModels(base, inferExternalServerLabel(ep), apiKey, cancelFlag, res);
    return res;
}

bool LocalRuntimeManager::tryGetCachedHardwareAccel(const std::string& serverExe, HardwareAccelInventory& out) {
    std::wstring exeW = resolvePathW(serverExe.empty() ? "runtime/llama-server.exe" : serverExe);
    auto& cache = hwProbeCache();
    std::lock_guard<std::mutex> lock(cache.mu);
    if (cache.cachedInv.probed && cache.cachedExeW == exeW) { out = cache.cachedInv; return true; }
    return false;
}

bool LocalRuntimeManager::isLocalPortListening(int port) {
    if (port <= 0 || port > 65535) return false;
    DWORD size = 0;
    DWORD rc = GetTcpTable(nullptr, &size, FALSE);
    if (rc != ERROR_INSUFFICIENT_BUFFER && rc != NO_ERROR) return true;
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
    if (rc != NO_ERROR) return true;

    constexpr DWORD kLoopbackAddr = 0x0100007Fu;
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
    std::wstring exeW = resolvePathW(serverExe.empty() ? "runtime/llama-server.exe" : serverExe);
    auto& cache = hwProbeCache();
    {
        uint64_t waitDeadline = GetTickCount64() + 10000ULL;
        std::unique_lock<std::mutex> lock(cache.mu);
        while (true) {
            if (cache.cachedInv.probed && cache.cachedExeW == exeW) return cache.cachedInv;
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return {};
            const bool modelLoading = (cache.activeModelLoads > 0 && GetTickCount64() < waitDeadline);
            if (!cache.probing && !modelLoading) { cache.probing = true; cache.probingExeW = exeW; break; }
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
    if (!cancelled) inv.probed = true;

    {
        std::lock_guard<std::mutex> lock(cache.mu);
        if (!cancelled) { cache.cachedExeW = exeW; cache.cachedInv = inv; }
        cache.probing = false;
        cache.probingExeW.clear();
    }
    cache.cv.notify_all();
    return inv;
}

} // namespace hoverdict
