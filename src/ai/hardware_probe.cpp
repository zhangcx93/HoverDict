#include "ai/runtime_internal.h"
#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "common/json_lite.h"

#include <winsock2.h>
#include <ws2tcpip.h>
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

std::string normalizeServerBaseUrl(const std::string& rawUrl) {
    std::string s = trimAscii(rawUrl);
    if (s.empty()) return {};
    if (s.find("://") == std::string::npos) s = "http://" + s;

    // Strip query string / fragment
    size_t qPos = s.find_first_of("?#");
    if (qPos != std::string::npos) s.resize(qPos);

    // Replace 0.0.0.0 host with 127.0.0.1 (Windows sockets cannot connect to 0.0.0.0)
    size_t schemePos = s.find("://");
    if (schemePos != std::string::npos) {
        size_t hostStart = schemePos + 3;
        if (s.compare(hostStart, 7, "0.0.0.0") == 0 &&
            (hostStart + 7 == s.size() || s[hostStart + 7] == ':' || s[hostStart + 7] == '/')) {
            s.replace(hostStart, 7, "127.0.0.1");
        }
    }

    while (!s.empty() && s.back() == '/') s.pop_back();

    // Strip well-known OpenAI / Ollama endpoint suffixes (case-insensitive)
    static constexpr const char* kSuffixes[] = {
        "/v1/chat/completions", "/v1/completions", "/v1/models", "/v1",
        "/api/chat", "/api/generate", "/api/tags", "/api/show", "/api"
    };
    std::string low = toLowerAscii(s);
    for (const char* suf : kSuffixes) {
        size_t len = std::char_traits<char>::length(suf);
        if (low.size() >= len && low.compare(low.size() - len, len, suf) == 0) {
            s.resize(s.size() - len);
            break;
        }
    }
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

bool tryExtractLoopbackPort(const std::string& baseUrl, int& outPort) {
    outPort = 0;
    std::string low = toLowerAscii(baseUrl);
    size_t schemePos = low.find("://");
    if (schemePos == std::string::npos) return false;
    size_t hostStart = schemePos + 3;
    size_t pathPos = low.find('/', hostStart);
    std::string auth = (pathPos == std::string::npos) ? low.substr(hostStart) : low.substr(hostStart, pathPos - hostStart);
    std::string host;
    std::string portStr;
    if (!auth.empty() && auth.front() == '[') {
        size_t rb = auth.find(']');
        if (rb == std::string::npos) return false;
        host = auth.substr(0, rb + 1);
        if (rb + 1 < auth.size() && auth[rb + 1] == ':') portStr = auth.substr(rb + 2);
    } else {
        size_t colon = auth.find(':');
        host = (colon == std::string::npos) ? auth : auth.substr(0, colon);
        if (colon != std::string::npos) portStr = auth.substr(colon + 1);
    }
    if (host != "127.0.0.1" && host != "localhost" && host != "[::1]") return false;
    if (portStr.empty()) {
        outPort = (low.rfind("https://", 0) == 0) ? 443 : 80;
        return true;
    }
    int port = 0;
    for (char c : portStr) {
        if (c < '0' || c > '9') return false;
        port = port * 10 + (c - '0');
        if (port > 65535) return false;
    }
    if (port <= 0) return false;
    outPort = port;
    return true;
}

bool ollamaShowModelHasVision(const std::string& baseUrl, const std::string& model,
                              const std::string& apiKey, const std::atomic<bool>* cancelFlag) {
    if (model.empty() || (cancelFlag && cancelFlag->load(std::memory_order_relaxed))) return false;
    JsonValue body = JsonValue::object();
    body["model"] = model;
    HttpResponse r = httpPostJson(baseUrl + "/api/show", body.dump(), apiKey, 800, cancelFlag);
    JsonValue root;
    if (!r.ok() || !JsonValue::parse(r.body, root) || !root.isObject()) return false;
    if (root.has("capabilities") && root.get("capabilities").isArray()) {
        for (const auto& c : root.get("capabilities").asArray()) {
            if (toLowerAscii(c.asString()) == "vision") return true;
        }
        return false;
    }
    return root.has("projector_info") && root.get("projector_info").isObject();
}

std::string pickBestSuggestedModel(const std::vector<std::string>& models,
                                   bool isOllama,
                                   const std::string& baseUrl,
                                   const std::string& apiKey,
                                   const std::atomic<bool>* cancelFlag) {
    std::string firstChat;
    std::vector<std::string> chatCandidates;
    for (const auto& id : models) {
        if (id.empty() || isLikelyEmbeddingModelName(id)) continue;
        if (isLikelyVisionModelName(id)) return id;
        if (firstChat.empty()) firstChat = id;
        chatCandidates.push_back(id);
    }
    if (isOllama && !chatCandidates.empty()) {
        const size_t limit = std::min<size_t>(chatCandidates.size(), 6);
        for (size_t i = 0; i < limit; ++i) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) break;
            if (ollamaShowModelHasVision(baseUrl, chatCandidates[i], apiKey, cancelFlag)) {
                return chatCandidates[i];
            }
        }
    }
    return firstChat;
}

bool probeOllamaTags(const std::string& baseUrl, const std::string& apiKey,
                     const std::atomic<bool>* cancelFlag, DetectedLocalRuntime& out) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;

    int localPort = 0;
    if (tryExtractLoopbackPort(baseUrl, localPort) && !LocalRuntimeManager::isLocalPortListening(localPort)) {
        return false;
    }

    HttpResponse r = httpGet(baseUrl + "/api/tags", apiKey, 1800, cancelFlag);
    JsonValue root;
    if (!r.ok() || !JsonValue::parse(r.body, root) || !root.isObject()) return false;
    if (!root.has("models") || (!root.get("models").isArray() && !root.get("models").isNull())) return false;

    out.found = true;
    out.isOllama = true;
    out.runtimeName = "Ollama";
    out.endpoint = baseUrl + "/v1/chat/completions";
    ai_detail::registerConfirmedOllamaEndpoint(baseUrl);
    out.models.clear();
    out.suggestedVlmModel.clear();
    if (root.get("models").isArray()) {
        for (const auto& item : root.get("models").asArray()) {
            if (!item.isObject()) continue;
            std::string id = trimAscii(item.get("name").asString());
            if (id.empty()) id = trimAscii(item.get("model").asString());
            if (!id.empty()) out.models.push_back(std::move(id));
        }
    }
    out.suggestedVlmModel = pickBestSuggestedModel(out.models, true, baseUrl, apiKey, cancelFlag);
    return true;
}

bool probeOpenAiModels(const std::string& baseUrl, const std::string& runtimeName,
                       const std::string& apiKey, const std::atomic<bool>* cancelFlag,
                       DetectedLocalRuntime& out) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;

    int localPort = 0;
    if (tryExtractLoopbackPort(baseUrl, localPort) && !LocalRuntimeManager::isLocalPortListening(localPort)) {
        return false;
    }

    HttpResponse r = httpGet(baseUrl + "/v1/models", apiKey, 1800, cancelFlag);
    JsonValue root;
    if (!r.ok() || !JsonValue::parse(r.body, root) || !root.isObject()) return false;
    const bool validDataArr = root.get("data").isArray();
    const bool validNullList = (root.get("data").isNull() && root.get("object").asString() == "list");
    if (!validDataArr && !validNullList) return false;

    out.found = true;
    out.isOllama = (runtimeName == "Ollama");
    out.runtimeName = runtimeName;
    out.endpoint = baseUrl + "/v1/chat/completions";
    out.models.clear();
    out.suggestedVlmModel.clear();
    if (validDataArr) {
        for (const auto& item : root.get("data").asArray()) {
            std::string id = trimAscii(item.get("id").asString());
            if (!id.empty()) out.models.push_back(std::move(id));
        }
    }
    out.suggestedVlmModel = pickBestSuggestedModel(out.models, out.isOllama, baseUrl, apiKey, cancelFlag);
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
    if (low.find(":11434") != std::string::npos || low.find("ollama") != std::string::npos ||
        low.find("/api/chat") != std::string::npos || low.find("/api/generate") != std::string::npos) {
        return "Ollama";
    }
    if (low.find(":1234") != std::string::npos || low.find("lmstudio") != std::string::npos) return "LM Studio";
    return "External Local";
}

bool ollamaModelNameMatches(const std::string& installedName, const std::string& configuredName) {
    auto norm = [](const std::string& raw) {
        std::string s = toLowerAscii(trimAscii(raw));
        if (s.rfind("library/", 0) == 0) s = s.substr(8);
        if (!s.empty() && s.find(':') == std::string::npos) s += ":latest";
        return s;
    };
    std::string a = norm(installedName);
    std::string b = norm(configuredName);
    return !a.empty() && a == b;
}

DetectedLocalRuntime LocalRuntimeManager::probeExternalServers(const std::atomic<bool>* cancelFlag) {
    struct PortSpec { int port; const char* name; bool preferOllama; };
    static constexpr PortSpec kPorts[] = {
        { 11434, "Ollama", true },
        { 1234,  "LM Studio", false },
        { 8080,  "External llama-server", false }
    };
    DetectedLocalRuntime res;
    for (const auto& spec : kPorts) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) break;
        const bool v4 = isLocalPortListeningV4(spec.port);
        const bool v6 = isLocalPortListeningV6(spec.port);
        if (!v4 && !v6) continue;
        std::string base = (v4 ? "http://127.0.0.1:" : "http://[::1]:") + std::to_string(spec.port);
        if (spec.preferOllama) {
            if (probeOllamaTags(base, "", cancelFlag, res)) return res;
            if (probeOpenAiModels(base, spec.name, "", cancelFlag, res)) return res;
        } else {
            if (probeOpenAiModels(base, spec.name, "", cancelFlag, res)) return res;
            if (probeOllamaTags(base, "", cancelFlag, res)) return res;
        }
    }
    return res;
}

DetectedLocalRuntime LocalRuntimeManager::probeEndpointModels(const std::string& chatCompletionsEndpoint,
                                                              const std::string& apiKey,
                                                              const std::atomic<bool>* cancelFlag) {
    DetectedLocalRuntime res;
    std::string base = normalizeServerBaseUrl(chatCompletionsEndpoint);
    if (base.empty()) return res;
    std::string label = inferExternalServerLabel(chatCompletionsEndpoint);
    if (label == "Ollama") {
        if (probeOllamaTags(base, apiKey, cancelFlag, res)) return res;
        probeOpenAiModels(base, label, apiKey, cancelFlag, res);
    } else if (label == "LM Studio") {
        if (probeOpenAiModels(base, label, apiKey, cancelFlag, res)) return res;
        probeOllamaTags(base, apiKey, cancelFlag, res);
    } else {
        // Custom port (e.g. OLLAMA_HOST=127.0.0.1:11435): check /api/tags first so native Ollama is detected.
        if (probeOllamaTags(base, apiKey, cancelFlag, res)) return res;
        probeOpenAiModels(base, label, apiKey, cancelFlag, res);
    }
    return res;
}

bool LocalRuntimeManager::tryGetCachedHardwareAccel(const std::string& serverExe, HardwareAccelInventory& out) {
    std::wstring exeW = resolvePathW(serverExe.empty() ? "runtime/llama-server.exe" : serverExe);
    auto& cache = hwProbeCache();
    std::lock_guard<std::mutex> lock(cache.mu);
    if (cache.cachedInv.probed && cache.cachedExeW == exeW) { out = cache.cachedInv; return true; }
    return false;
}

bool LocalRuntimeManager::isLocalPortListeningV4(int port) {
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

bool LocalRuntimeManager::isLocalPortListeningV6(int port) {
    if (port <= 0 || port > 65535) return false;
    DWORD size = 0;
    DWORD rc = GetTcp6Table(nullptr, &size, FALSE);
    if (rc != ERROR_INSUFFICIENT_BUFFER && rc != NO_ERROR) return false;
    if (size < sizeof(MIB_TCP6TABLE)) return false;

    std::vector<uint8_t> buf(size + 4096);
    auto* table = reinterpret_cast<PMIB_TCP6TABLE>(buf.data());
    DWORD bufSize = static_cast<DWORD>(buf.size());
    rc = GetTcp6Table(table, &bufSize, FALSE);
    if (rc == ERROR_INSUFFICIENT_BUFFER && bufSize > buf.size()) {
        buf.resize(bufSize + 4096);
        table = reinterpret_cast<PMIB_TCP6TABLE>(buf.data());
        bufSize = static_cast<DWORD>(buf.size());
        rc = GetTcp6Table(table, &bufSize, FALSE);
    }
    if (rc != NO_ERROR) return false;

    auto isLoopbackOrAny6 = [](const IN6_ADDR& addr) {
        const unsigned char* b = addr.u.Byte;
        bool allZero15 = true;
        for (int i = 0; i < 15; ++i) {
            if (b[i] != 0) { allZero15 = false; break; }
        }
        if (allZero15 && (b[15] == 0 || b[15] == 1)) return true; // :: or ::1
        // IPv4-mapped loopback ::ffff:127.0.0.1
        bool mapped = true;
        for (int i = 0; i < 10; ++i) if (b[i] != 0) { mapped = false; break; }
        return mapped && b[10] == 0xFF && b[11] == 0xFF &&
               b[12] == 127 && b[13] == 0 && b[14] == 0 && b[15] == 1;
    };

    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCP6ROW& row = table->table[i];
        if (row.State != MIB_TCP_STATE_LISTEN) continue;
        if (!isLoopbackOrAny6(row.LocalAddr)) continue;
        int rowPort = static_cast<int>(((row.dwLocalPort & 0xFFu) << 8) | ((row.dwLocalPort >> 8) & 0xFFu));
        if (rowPort == port) return true;
    }
    return false;
}

bool LocalRuntimeManager::isLocalPortListening(int port) {
    return isLocalPortListeningV4(port) || isLocalPortListeningV6(port);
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
