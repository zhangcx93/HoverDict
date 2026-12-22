#include "ai/runtime_internal.h"
#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "ai/model_manager.h"
#include "common/json_lite.h"
#include "platform/net.h"
#include "platform/platform.h"
#include "platform/process.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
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

bool hasAnyPrefix(const std::string& s, std::initializer_list<const char*> prefixes) {
    for (const char* p : prefixes) if (s.rfind(p, 0) == 0) return true;
    return false;
}

bool hasAnySubstr(const std::string& s, std::initializer_list<const char*> subs) {
    for (const char* sub : subs) if (s.find(sub) != std::string::npos) return true;
    return false;
}

bool tryExtractLoopbackPort(const std::string& baseUrl, int& outPort) {
    outPort = 0;
    ParsedEndpointUrl p = parseEndpointUrl(baseUrl);
    if (p.origin.empty()) return false;
    if (p.hostLower != "127.0.0.1" && p.hostLower != "localhost" && p.hostLower != "[::1]") return false;
    outPort = (p.port > 0) ? p.port : (p.isHttps ? 443 : 80);
    return true;
}

bool ollamaShowModelHasVision(const std::string& baseUrl, const std::string& model,
                              const std::string& apiKey, const std::atomic<bool>* cancelFlag) {
    auto r = queryOllamaShow(baseUrl, model, apiKey, 800, cancelFlag);
    if (!r.ok) return false;
    return r.hasCapabilities ? r.hasVision : r.hasProjector;
}

void classifyDetectedModels(const std::vector<std::string>& models,
                            bool isOllama,
                            const std::string& baseUrl,
                            const std::string& apiKey,
                            const std::atomic<bool>* cancelFlag,
                            DetectedLocalRuntime& out) {
    out.suggestedVlmModel.clear();
    out.suggestedAsrModel.clear();
    out.suggestedTtsModel.clear();
    std::string firstChat;
    std::vector<std::string> chatCandidates;
    for (const auto& id : models) {
        if (id.empty() || isLikelyEmbeddingModelName(id)) continue;
        const bool isAsr = isSpeechModelName(id);
        const bool isTts = isTtsModelName(id);
        if (isAsr && out.suggestedAsrModel.empty()) out.suggestedAsrModel = id;
        if (isTts && out.suggestedTtsModel.empty()) out.suggestedTtsModel = id;
        if (isAsr || isTts) continue;
        if (out.suggestedVlmModel.empty() && isLikelyVisionModelName(id)) {
            out.suggestedVlmModel = id;
        }
        if (firstChat.empty()) firstChat = id;
        chatCandidates.push_back(id);
    }
    if (!out.suggestedVlmModel.empty()) return;
    if (isOllama && !chatCandidates.empty()) {
        const size_t limit = std::min<size_t>(chatCandidates.size(), 6);
        for (size_t i = 0; i < limit; ++i) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) break;
            if (ollamaShowModelHasVision(baseUrl, chatCandidates[i], apiKey, cancelFlag)) {
                out.suggestedVlmModel = chatCandidates[i];
                return;
            }
        }
    }
    out.suggestedVlmModel = firstChat;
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
    classifyDetectedModels(out.models, true, baseUrl, apiKey, cancelFlag, out);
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
    classifyDetectedModels(out.models, out.isOllama, baseUrl, apiKey, cancelFlag, out);
    return true;
}

int parseVramMiB(const std::string& desc) {
    std::string low = toLowerAscii(desc);
    size_t pos = low.find("mib");
    if (pos == std::string::npos) pos = low.find("mb");
    if (pos == std::string::npos || pos == 0) return 0;
    size_t end = pos;
    while (end > 0 && low[end - 1] == ' ') --end;
    size_t start = end;
    while (start > 0 && low[start - 1] >= '0' && low[start - 1] <= '9') --start;
    if (start == end) return 0;
    return std::atoi(low.substr(start, end - start).c_str());
}

int scoreGpuDevice(const ComputeDeviceInfo& d) {
    std::string idLow = toLowerAscii(d.id);
    std::string descLow = toLowerAscii(d.description);
    int score = 10000;
    struct BackendRank { const char* pref; int bonus; };
    static constexpr BackendRank kRanks[] = {
        { "metal", 50000 }, { "mtl", 50000 }, { "cuda", 45000 },
        { "rocm", 40000 }, { "hip", 40000 }, { "vulkan", 30000 }, { "sycl", 20000 }
    };
    for (const auto& r : kRanks) {
        if (idLow.rfind(r.pref, 0) == 0) { score = r.bonus; break; }
    }

    // Penalize software renderers so hardware GPUs always win
    if (hasAnySubstr(descLow, { "microsoft basic", "llvmpipe", "swiftshader", "software", "lavapipe" })) {
        score -= 200000;
    } else if (hasAnySubstr(descLow, { "nvidia", "geforce", "rtx", "gtx", "quadro", "tesla", "radeon rx", "radeon pro", "arc ", "apple m" })) {
        // Prefer discrete / unified Apple Silicon GPUs over basic integrated graphics
        score += 200000;
    }

    int vram = parseVramMiB(d.description);
    score += std::min(vram, 131072) * 4;
    return score;
}

} // namespace

int HardwareAccelInventory::bestGpuIndex() const {
    int bestIdx = -1;
    int bestScore = -1000000000;
    for (size_t i = 0; i < runtimeDevices.size(); ++i) {
        if (!runtimeDevices[i].isGpu) continue;
        int sc = scoreGpuDevice(runtimeDevices[i]);
        if (bestIdx < 0 || sc > bestScore) {
            bestIdx = static_cast<int>(i);
            bestScore = sc;
        }
    }
    return bestIdx;
}

void applyIdealManagedLlamaDefaults(ManagedLlamaConfig& m) {
    m.serverExe = platform::defaultLlamaServerRelPath();
    m.port = 18080;
    m.translatePort = 18081;
    m.gpuLayers = 99;
    m.translateGpuLayers = 99;
    m.ctxSize = 4096;
    m.translateCtxSize = 2048;
    m.accelMode = "auto";
    m.accelDevice.clear();
    m.flashAttn = "auto";
    m.cpuThreads = 0;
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
            "vulkan", "cuda", "rocm", "hip", "sycl", "opencl", "htp", "npu", "qnn", "openvino", "dml", "kompute", "metal", "mtl"
        });
        if (!looksDeviceId) continue;

        ComputeDeviceInfo dev{ id, desc, false, false };
        if (hasAnySubstr(combined, { "npu", "htp", "hexagon", "qnn", "neural", "ai boost", "ryzen ai", "ipu" })) {
            dev.isNpu = true;
        } else if (idLow != "cpu" &&
                   (hasAnyPrefix(idLow, { "vulkan", "cuda", "rocm", "hip", "sycl", "opencl", "dml", "kompute", "metal", "mtl" }) ||
                    hasAnySubstr(combined, { "nvidia", "geforce", "radeon", "intel", "apple", "gpu" }))) {
            dev.isGpu = true;
        }
        devices.push_back(std::move(dev));
    }
    return devices;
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
    if (!overrideDev.empty()) return setDev("Custom Device", overrideDev, offloadLayers, faPref);
    if (inv.hasRuntimeGpu())  return setDev("GPU", inv.primaryGpuId(), offloadLayers, gpuFa);
    if (inv.hasRuntimeNpu())  return setDev("NPU", inv.primaryNpuId(), offloadLayers, faPref);
    if (inv.probed) return setCpu("CPU");
    return setDev("Auto", "", offloadLayers, faPref);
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
    std::string base = extractEndpointBaseForApi(chatCompletionsEndpoint);
    if (base.empty()) return res;
    std::string label = inferExternalServerLabel(chatCompletionsEndpoint);
    if (label == "LM Studio") {
        if (probeOpenAiModels(base, label, apiKey, cancelFlag, res)) return res;
        probeOllamaTags(base, apiKey, cancelFlag, res);
    } else {
        if (probeOllamaTags(base, apiKey, cancelFlag, res)) return res;
        probeOpenAiModels(base, label, apiKey, cancelFlag, res);
    }
    return res;
}

bool LocalRuntimeManager::tryGetCachedHardwareAccel(const std::string& serverExe, HardwareAccelInventory& out) {
    std::string exeUtf8 = resolvePathUtf8(serverExe.empty() ? platform::defaultLlamaServerRelPath() : serverExe);
    auto& cache = hwProbeCache();
    std::lock_guard<std::mutex> lock(cache.mu);
    if (cache.cachedInv.probed && cache.cachedExeUtf8 == exeUtf8) { out = cache.cachedInv; return true; }
    return false;
}

void LocalRuntimeManager::invalidateHardwareAccelCache() {
    auto& cache = hwProbeCache();
    std::lock_guard<std::mutex> lock(cache.mu);
    cache.cachedInv = {};
    cache.cachedExeUtf8.clear();
}

bool LocalRuntimeManager::isLocalPortListeningV4(int port) {
    return platform::isLocalPortListeningV4(port);
}

bool LocalRuntimeManager::isLocalPortListeningV6(int port) {
    return platform::isLocalPortListeningV6(port);
}

bool LocalRuntimeManager::isLocalPortListening(int port) {
    return platform::isLocalPortListening(port);
}

HardwareAccelInventory LocalRuntimeManager::probeHardwareAccel(const std::string& serverExe,
                                                               const std::atomic<bool>* cancelFlag) {
    std::string exeUtf8 = resolvePathUtf8(serverExe.empty() ? platform::defaultLlamaServerRelPath() : serverExe);
    auto& cache = hwProbeCache();
    {
        uint64_t waitDeadline = platform::monotonicMs() + 10000ULL;
        std::unique_lock<std::mutex> lock(cache.mu);
        while (true) {
            if (cache.cachedInv.probed && cache.cachedExeUtf8 == exeUtf8) return cache.cachedInv;
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return {};
            const bool modelLoading = (cache.activeModelLoads > 0 && platform::monotonicMs() < waitDeadline);
            if (!cache.probing && !modelLoading) { cache.probing = true; break; }
            cache.cv.wait_for(lock, std::chrono::milliseconds(30));
        }
    }

    HardwareAccelInventory inv;
    inv.systemNpuNames = platform::detectSystemNpuDevices();
    std::string out;
    // Allow up to 8s so cold-start Metal / Vulkan shader compilation never falsely reports GPU: None.
    if (platform::runProcessCaptureOutput(exeUtf8, { "--list-devices" }, 8000, cancelFlag, out, /*applyLlamaEnv=*/true)) {
        inv.runtimeDevices = parseLlamaListDevicesOutput(out);
    }
    const bool cancelled = (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    if (!cancelled) inv.probed = true;

    {
        std::lock_guard<std::mutex> lock(cache.mu);
        if (!cancelled) { cache.cachedExeUtf8 = exeUtf8; cache.cachedInv = inv; }
        cache.probing = false;
    }
    cache.cv.notify_all();
    return inv;
}

} // namespace hoverdict
