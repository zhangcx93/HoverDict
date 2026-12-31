#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace hoverdict {

namespace {

using namespace ai_detail;

class EndpointCapCache {
public:
    static EndpointCapCache& instance() { static EndpointCapCache s; return s; }
    EndpointCapFlags get(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = map_.find(key);
        return (it != map_.end()) ? it->second : EndpointCapFlags{};
    }
    template <typename Fn>
    void mutate(const std::string& key, Fn&& fn) {
        std::lock_guard<std::mutex> lock(mu_);
        if (map_.size() >= 64) map_.clear();
        fn(map_[key]);
    }
    void markConfirmedOllama(const std::string& base) {
        std::lock_guard<std::mutex> lock(mu_);
        if (confirmedOllamaBases_.size() >= 32) confirmedOllamaBases_.clear();
        confirmedOllamaBases_.insert(base);
    }
    bool isConfirmedOllama(const std::string& base) {
        std::lock_guard<std::mutex> lock(mu_);
        return confirmedOllamaBases_.find(base) != confirmedOllamaBases_.end();
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mu_);
        map_.clear();
        confirmedOllamaBases_.clear();
    }
private:
    std::mutex mu_;
    std::unordered_map<std::string, EndpointCapFlags> map_;
    std::unordered_set<std::string> confirmedOllamaBases_;
};

bool containsAnySubstr(const std::string& s, const char* const* keys, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (s.find(keys[i]) != std::string::npos) return true;
    }
    return false;
}

} // namespace

bool endpointSupportsVision(const std::string& endpoint) {
    return detectCloudConnector(endpoint) != CloudConnectorKind::DeepSeek;
}

bool endpointModelSupportsVision(const std::string& endpoint, const std::string& model) {
    if (!endpointSupportsVision(endpoint)) return false;
    if (model.empty()) return true;
    if (detectCloudConnector(endpoint) == CloudConnectorKind::Bailian &&
        isBailianTextOnlyModelName(model)) {
        return false;
    }
    return !getEndpointCapFlags(makeEndpointCapKey(endpoint, model)).omitVision;
}

bool endpointModelSupportsOllamaAudio(const std::string& endpoint, const std::string& model) {
    if (endpoint.empty() || model.empty()) return false;
    return getEndpointCapFlags(makeEndpointCapKey(endpoint, model)).ollamaSupportsAudio;
}

void probeOllamaModelCapabilities(const std::string& endpoint,
                                  const std::string& model,
                                  const std::string& apiKey,
                                  const std::atomic<bool>* cancelFlag) {
    std::string normEp = normalizeEndpointUrl(endpoint);
    std::string cleanModel = trimAscii(model);
    if (normEp.empty() || cleanModel.empty()) return;
    if (detectCloudConnector(normEp) != CloudConnectorKind::OllamaNative) return;
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return;

    const std::string capKey = makeEndpointCapKey(normEp, cleanModel);
    const uint64_t nowMs = platform::monotonicMs();
    EndpointCapFlags existing = getEndpointCapFlags(capKey);
    if (existing.ollamaShowProbed || existing.fallbackToOpenAi ||
        (existing.ollamaShowRetryAfterMs > 0 && nowMs < existing.ollamaShowRetryAfterMs)) {
        return;
    }

    const std::string base = extractEndpointBaseForApi(normEp);
    if (base.empty()) return;

    OllamaShowResult show = queryOllamaShow(base, cleanModel, apiKey, 1500, cancelFlag);
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return;

    if (show.ok) {
        updateEndpointCapFlags(capKey, [&](EndpointCapFlags& f) {
            f.ollamaShowProbed = true;
            f.ollamaShowRetryAfterMs = 0;
            if (show.hasCapabilities) {
                f.ollamaSupportsThinking = show.hasThinking;
                f.ollamaSupportsAudio = show.hasAudio;
                if (!show.hasVision) f.omitVision = true;
            } else {
                f.ollamaSupportsThinking = isLikelyThinkingModelName(cleanModel);
            }
        });
        return;
    }

    // If /api/show returns 404/405 without mentioning a missing model, this server is an OpenAI-only
    // proxy running on port 11434 (not native Ollama) — fall back to /v1/chat/completions cleanly.
    if (show.statusCode == 404 || show.statusCode == 405) {
        std::string lowBody = toLowerAscii(show.rawBody);
        std::string lowPath = parseEndpointUrl(normEp).pathLower;
        bool explicitNative = (lowPath.find("/api/chat") != std::string::npos ||
                               lowPath.find("/api/generate") != std::string::npos);
        if (!explicitNative && lowBody.find("model") == std::string::npos) {
            updateEndpointCapFlags(capKey, [](EndpointCapFlags& f) { f.fallbackToOpenAi = true; });
            return;
        }
    }
    const uint64_t cooldownUntil = platform::monotonicMs() + 15000ULL;
    updateEndpointCapFlags(capKey, [cooldownUntil](EndpointCapFlags& f) {
        f.ollamaShowRetryAfterMs = cooldownUntil;
    });
}

namespace ai_detail {

bool isOpenAiReasoningModel(const std::string& lowMd) {
    if (lowMd.rfind("gpt-5", 0) == 0 || lowMd.find("/gpt-5") != std::string::npos) return true;
    auto isOSeries = [&](const char* pref) {
        size_t len = std::strlen(pref);
        if (lowMd.rfind(pref, 0) == 0 && (lowMd.size() == len || lowMd[len] == '-')) return true;
        std::string slash = std::string("/") + pref;
        size_t p = lowMd.find(slash);
        return p != std::string::npos && (p + slash.size() == lowMd.size() || lowMd[p + slash.size()] == '-');
    };
    return isOSeries("o1") || isOSeries("o3") || isOSeries("o4");
}

ParsedEndpointUrl parseEndpointUrl(const std::string& endpoint) {
    ParsedEndpointUrl p;
    std::string trimmed = trimAscii(endpoint);
    std::string s = toLowerAscii(trimmed);
    size_t schemePos = s.find("://");
    p.isHttps = (schemePos != std::string::npos && s.rfind("https://", 0) == 0);
    size_t hostStart = (schemePos == std::string::npos) ? 0 : (schemePos + 3);
    size_t pathPos = s.find('/', hostStart);

    if (schemePos != std::string::npos) {
        p.origin = (pathPos == std::string::npos) ? trimmed : trimmed.substr(0, pathPos);
    }

    std::string auth = (pathPos == std::string::npos) ? s.substr(hostStart) : s.substr(hostStart, pathPos - hostStart);
    size_t atPos = auth.rfind('@');
    if (atPos != std::string::npos) auth = auth.substr(atPos + 1);

    std::string portStr;
    if (!auth.empty() && auth.front() == '[') {
        size_t rb = auth.find(']');
        if (rb != std::string::npos) {
            p.hostLower = auth.substr(0, rb + 1);
            if (rb + 1 < auth.size() && auth[rb + 1] == ':') portStr = auth.substr(rb + 2);
        } else {
            p.hostLower = auth;
        }
    } else {
        size_t colon = auth.find(':');
        p.hostLower = (colon != std::string::npos) ? auth.substr(0, colon) : auth;
        if (colon != std::string::npos) portStr = auth.substr(colon + 1);
    }

    if (!portStr.empty()) {
        int port = 0;
        bool ok = true;
        for (char c : portStr) {
            if (c < '0' || c > '9') { ok = false; break; }
            port = port * 10 + (c - '0');
            if (port > 65535) { ok = false; break; }
        }
        if (ok) p.port = port;
    }

    if (pathPos != std::string::npos) {
        size_t qPos = s.find_first_of("?#", pathPos);
        p.pathLower = (qPos == std::string::npos) ? s.substr(pathPos) : s.substr(pathPos, qPos - pathPos);
    }
    return p;
}

std::string normalizeEndpointUrl(const std::string& endpoint) {
    std::string s = trimAscii(endpoint);
    if (s.empty()) return {};
    if (s.find("://") == std::string::npos) s = "http://" + s;
    size_t schemePos = s.find("://");
    if (schemePos != std::string::npos) {
        size_t hostStart = schemePos + 3;
        if (s.compare(hostStart, 7, "0.0.0.0") == 0 &&
            (hostStart + 7 == s.size() || s[hostStart + 7] == ':' || s[hostStart + 7] == '/')) {
            s.replace(hostStart, 7, "127.0.0.1");
        }
    }
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

std::string extractEndpointBaseForApi(const std::string& endpoint) {
    std::string s = normalizeEndpointUrl(endpoint);
    if (s.empty()) return {};
    size_t qPos = s.find_first_of("?#");
    if (qPos != std::string::npos) s.resize(qPos);
    while (!s.empty() && s.back() == '/') s.pop_back();

    static constexpr const char* kSuffixes[] = {
        "/v1/chat/completions", "/v1/completions", "/v1/audio/transcriptions", "/v1/audio/speech",
        "/v1/models", "/v1", "/audio/transcriptions", "/audio/speech", "/inference", "/tts",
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

bool isLocalEndpointUrl(const std::string& endpoint) {
    const std::string host = parseEndpointUrl(endpoint).hostLower;
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]" || host == "::1" || host == "0.0.0.0";
}

std::string makeEndpointCapKey(const std::string& endpoint, const std::string& model) {
    std::string norm = normalizeEndpointUrl(endpoint);
    std::string epKey = (detectCloudConnector(norm) == CloudConnectorKind::OllamaNative)
        ? extractEndpointBaseForApi(norm) : norm;
    return epKey + "|" + trimAscii(model);
}

EndpointCapFlags getEndpointCapFlags(const std::string& key) {
    return EndpointCapCache::instance().get(key);
}

void updateEndpointCapFlags(const std::string& key, const std::function<void(EndpointCapFlags&)>& mutator) {
    EndpointCapCache::instance().mutate(key, mutator);
}

OllamaShowResult queryOllamaShow(const std::string& baseUrl,
                                 const std::string& model,
                                 const std::string& apiKey,
                                 int timeoutMs,
                                 const std::atomic<bool>* cancelFlag) {
    OllamaShowResult res;
    if (baseUrl.empty() || model.empty() || (cancelFlag && cancelFlag->load(std::memory_order_relaxed))) {
        return res;
    }
    JsonValue body = JsonValue::object();
    body["model"] = model;
    HttpResponse r = httpPostJson(baseUrl + "/api/show", body.dump(), apiKey, timeoutMs, cancelFlag);
    res.statusCode = r.statusCode;
    res.rawBody = r.body;
    if (!r.ok()) return res;

    JsonValue root;
    if (!JsonValue::parse(r.body, root) || !root.isObject()) return res;
    res.ok = true;
    if (root.has("capabilities") && root.get("capabilities").isArray()) {
        res.hasCapabilities = true;
        for (const auto& c : root.get("capabilities").asArray()) {
            std::string cap = toLowerAscii(trimAscii(c.asString()));
            if (cap == "vision") res.hasVision = true;
            else if (cap == "thinking") res.hasThinking = true;
            else if (cap == "audio") res.hasAudio = true;
        }
    } else {
        res.hasProjector = root.has("projector_info") && root.get("projector_info").isObject();
    }
    return res;
}

bool isLikelyThinkingModelName(const std::string& model) {
    std::string low = toLowerAscii(trimAscii(model));
    if (low.empty()) return false;
    static constexpr const char* kKeys[] = {
        "qwen3", "deepseek-r1", "qwq", "gemma4", "gemma-4",
        "gpt-oss", "thinking", "reasoner", "magistral", "cogito", "phi4-reasoning"
    };
    return containsAnySubstr(low, kKeys, std::size(kKeys));
}

bool isOllamaMandatoryLowThinkModel(const std::string& model) {
    return toLowerAscii(trimAscii(model)).find("gpt-oss") != std::string::npos;
}

bool isGeminiHeliumModel(const std::string& model) {
    return toLowerAscii(trimAscii(model)).find("helium") != std::string::npos;
}

bool isBailianTextOnlyModelName(const std::string& model) {
    std::string low = toLowerAscii(trimAscii(model));
    if (low.empty()) return false;
    // Multimodal Qwen3.5+ / Qwen4 / Qwen-VL / Qwen-Omni / DeepSeek-V4.1-Flash support image_url natively,
    // whereas legacy Bailian text aliases (e.g. qwen-flash, qwen-plus, qwen-turbo, qwen-mt-*) silently
    // ignore image_url with HTTP 200 and image_tokens=0 instead of returning HTTP 400.
    static constexpr const char* kVisionKeys[] = {
        "vl", "omni", "vision", "qwen3.5", "qwen3.6", "qwen3.7", "qwen3.8", "qwen4",
        "deepseek-v4", "glm-4.6v", "glm-5", "kimi-k3", "minimax-m3", "minimax-m4", "step-3.7", "step-5"
    };
    if (containsAnySubstr(low, kVisionKeys, std::size(kVisionKeys))) return false;
    static constexpr const char* kTextOnlyPrefixes[] = {
        "qwen-flash", "qwen-turbo", "qwen-plus", "qwen-max", "qwen-long", "qwen-doc",
        "qwen-mt", "qwen-coder", "qwen3-coder", "deepseek-r1", "deepseek-v3"
    };
    for (const char* pref : kTextOnlyPrefixes) {
        if (low.rfind(pref, 0) == 0) return true;
    }
    return false;
}

bool isSlowerCloudReasoningModel(const std::string& model) {
    std::string low = toLowerAscii(trimAscii(model));
    if (low.empty()) return false;
    if (isGeminiHeliumModel(low)) return false;
    return low.find("gemini-3.7") != std::string::npos ||
           low.find("gemini-3.8") != std::string::npos ||
           low.find("gemini-4") != std::string::npos ||
           low.find("gemini-hydrogen") != std::string::npos ||
           low.find("gemini-neon") != std::string::npos ||
           low.find("gemini-carbon") != std::string::npos ||
           low.find("-pro") != std::string::npos ||
           isOpenAiReasoningModel(low) ||
           low.find("reasoner") != std::string::npos;
}

bool isVisionRejectionError(int statusCode, const std::string& responseBody) {
    if (statusCode != 400 && statusCode != 422 && statusCode != 500) return false;
    std::string low = toLowerAscii(responseBody);
    if (low.empty()) return false;
    static constexpr const char* kDirect[] = {
        "missing data required for image", "does not support image", "does not support vision",
        "not a vision", "not multimodal", "vision is not", "image input",
        "cannot unmarshal array", "no mmproj", "mmproj"
    };
    if (containsAnySubstr(low, kDirect, std::size(kDirect))) return true;
    static constexpr const char* kTopics[] = { "image_url", "image", "vision", "multimodal" };
    static constexpr const char* kVerbs[]  = { "unsupported", "not support", "invalid", "cannot", "failed" };
    return containsAnySubstr(low, kTopics, std::size(kTopics)) &&
           containsAnySubstr(low, kVerbs, std::size(kVerbs));
}

std::string sanitizeErrorSnippet(std::string s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c < 0x20) continue;
        if (c == ' ') {
            if (!out.empty() && !prevSpace) out.push_back(' ');
            prevSpace = true;
        } else {
            out.push_back(static_cast<char>(c));
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (size_t pos = out.find(" Please go to "); pos != std::string::npos && pos >= 16) out.resize(pos);
    if (size_t pos = out.find(" Learn more"); pos != std::string::npos && pos >= 16) out.resize(pos);
    if (out.size() > 110) out = truncateUtf8Bytes(out, 107) + "...";
    return out;
}

std::string formatTokenUsage(int inTok, int outTok, int imgTok, int thoughtTok, int cachedTok) {
    if (inTok <= 0 && outTok <= 0 && thoughtTok <= 0) return {};
    std::string s = "in=" + std::to_string(inTok);
    if (imgTok > 0) s += "(img=" + std::to_string(imgTok) + ")";
    s += " out=" + std::to_string(outTok);
    if (thoughtTok > 0) s += " think=" + std::to_string(thoughtTok);
    if (cachedTok > 0) s += " cached=" + std::to_string(cachedTok);
    return s;
}

void registerConfirmedOllamaEndpoint(const std::string& endpoint) {
    std::string base = extractEndpointBaseForApi(endpoint);
    if (!base.empty()) EndpointCapCache::instance().markConfirmedOllama(base);
}

void resetEndpointCapCacheForTests() {
    EndpointCapCache::instance().clear();
}

std::string normalizeOpenAiChatUrl(const std::string& endpoint) {
    std::string ep = normalizeEndpointUrl(endpoint);
    if (ep.empty()) return {};
    size_t schemePos = ep.find("://");
    if (schemePos == std::string::npos) return ep;
    size_t pathPos = ep.find('/', schemePos + 3);
    if (pathPos == std::string::npos) return ep + "/v1/chat/completions";
    std::string lowPath = toLowerAscii(ep.substr(pathPos));
    if (lowPath == "/" || lowPath.empty()) return ep.substr(0, pathPos) + "/v1/chat/completions";
    if (lowPath.size() >= 3 && lowPath.compare(lowPath.size() - 3, 3, "/v1") == 0) return ep + "/chat/completions";
    if (lowPath.size() >= 9 && lowPath.compare(lowPath.size() - 9, 9, "/api/chat") == 0) {
        return ep.substr(0, ep.size() - 9) + "/v1/chat/completions";
    }
    if (lowPath.size() >= 13 && lowPath.compare(lowPath.size() - 13, 13, "/api/generate") == 0) {
        return ep.substr(0, ep.size() - 13) + "/v1/chat/completions";
    }
    return ep;
}

std::string buildOllamaNativeUrl(const std::string& endpoint) {
    std::string base = extractEndpointBaseForApi(endpoint);
    return base.empty() ? std::string{} : (base + "/api/chat");
}

bool isNonCapability4xxErrorBody(const std::string& lowBody) {
    if (lowBody.empty()) return false;
    static constexpr const char* kNonCapKeys[] = {
        "api key", "api_key", "apikey", "invalid_api_key", "authentication", "unauthorized",
        "permission_denied", "permission denied", "forbidden", "access denied",
        "location is not supported", "user location", "region",
        "quota", "resource_exhausted", "billing", "insufficient_quota", "balance", "credit",
        "arrearage", "overdue-payment",
        "context_length", "maximum context", "too many tokens", "too large", "payload size",
        "model_not_found", "model not found", "does not exist", "safety", "blocked"
    };
    return containsAnySubstr(lowBody, kNonCapKeys, std::size(kNonCapKeys));
}

bool isFatalSameEndpointError(const std::string& errText) {
    if (errText.empty() || errText == "Cancelled") return false;
    std::string low = toLowerAscii(errText);
    static constexpr const char* kFatal[] = {
        "http 401", "http 402", "http 403", "api key", "api_key", "unauthorized",
        "access denied", "permission", "location is not supported", "billing",
        "arrearage", "overdue-payment",
        "insufficient credits", "quota", "dns lookup failed", "cannot connect", "tls/ssl error"
    };
    return containsAnySubstr(low, kFatal, std::size(kFatal));
}

CloudConnectorKind detectCloudConnector(const std::string& endpoint) {
    const std::string norm = normalizeEndpointUrl(endpoint);
    const ParsedEndpointUrl p = parseEndpointUrl(norm);
    if (p.hostLower == "generativelanguage.googleapis.com" ||
        (p.pathLower.find("/v1beta") != std::string::npos &&
         p.pathLower.find("/openai") == std::string::npos)) {
        return CloudConnectorKind::GeminiNative;
    }
    if (p.hostLower == "api.openai.com") return CloudConnectorKind::OpenAiNative;
    if (p.hostLower == "api.deepseek.com") return CloudConnectorKind::DeepSeek;
    auto hasHostSuffix = [&](const char* suf) {
        const size_t n = std::strlen(suf);
        return p.hostLower.size() >= n &&
               p.hostLower.compare(p.hostLower.size() - n, n, suf) == 0;
    };
    if (p.hostLower == "dashscope.aliyuncs.com" ||
        p.hostLower == "dashscope-intl.aliyuncs.com" ||
        p.hostLower == "dashscope-us.aliyuncs.com" ||
        hasHostSuffix(".dashscope.aliyuncs.com") ||
        hasHostSuffix(".maas.aliyuncs.com") ||
        p.pathLower.find("/compatible-mode/") != std::string::npos ||
        p.pathLower.find("/api-ws/v1/") != std::string::npos) {
        return CloudConnectorKind::Bailian;
    }
    if (p.port == 11434 || p.hostLower.find("ollama") != std::string::npos ||
        p.pathLower.find("/api/chat") != std::string::npos ||
        p.pathLower.find("/api/generate") != std::string::npos) {
        return CloudConnectorKind::OllamaNative;
    }
    std::string base = extractEndpointBaseForApi(norm);
    if (!base.empty() && EndpointCapCache::instance().isConfirmedOllama(base)) {
        return CloudConnectorKind::OllamaNative;
    }
    return CloudConnectorKind::GenericOpenAi;
}

const char* cloudConnectorDisplayTag(CloudConnectorKind kind) {
    switch (kind) {
        case CloudConnectorKind::GeminiNative: return "Gemini";
        case CloudConnectorKind::OpenAiNative: return "OpenAI";
        case CloudConnectorKind::DeepSeek:     return "DeepSeek";
        case CloudConnectorKind::OllamaNative: return "Ollama";
        case CloudConnectorKind::Bailian:      return "Bailian";
        case CloudConnectorKind::GenericOpenAi: return "API";
    }
    return "API";
}

std::string buildGeminiNativeUrl(const std::string& endpoint, const std::string& model) {
    std::string ep = trimAscii(endpoint);
    if (ep.find(":generateContent") != std::string::npos) return ep;

    std::string cleanModel = trimAscii(model);
    if (cleanModel.rfind("models/", 0) == 0) cleanModel = cleanModel.substr(7);
    if (cleanModel.empty()) return ep;

    std::string origin = parseEndpointUrl(ep).origin;
    if (origin.empty()) origin = "https://generativelanguage.googleapis.com";
    return origin + "/v1beta/models/" + cleanModel + ":generateContent";
}

std::string buildGeminiNativeStreamUrl(const std::string& endpoint, const std::string& model) {
    std::string base = buildGeminiNativeUrl(endpoint, model);
    if (size_t pos = base.find(":generateContent"); pos != std::string::npos) {
        base.replace(pos, 16, ":streamGenerateContent");
    }
    if (base.find("alt=sse") == std::string::npos) {
        base += (base.find('?') == std::string::npos) ? "?alt=sse" : "&alt=sse";
    }
    return base;
}

std::string chooseDefaultReasoningEffort(const std::string& endpoint, const std::string& model) {
    if (isLocalEndpointUrl(endpoint)) return {};
    if (detectCloudConnector(endpoint) == CloudConnectorKind::DeepSeek) return {};

    const std::string lowEp = toLowerAscii(trimAscii(endpoint));
    const std::string lowMd = toLowerAscii(trimAscii(model));
    if (lowMd.empty()) return {};

    if (lowEp.find("generativelanguage.googleapis.com") != std::string::npos ||
        lowMd.find("gemini-") != std::string::npos) {
        if (lowMd.find("gemini-2.5-pro") != std::string::npos) return "low";
        if (lowMd.find("gemini-2.5-") != std::string::npos) return "none";
        if (lowMd.find("helium") != std::string::npos) return "minimal";
        if (lowMd.find("gemini-3.7") != std::string::npos ||
            lowMd.find("gemini-3.8") != std::string::npos ||
            lowMd.find("gemini-4") != std::string::npos ||
            lowMd.find("gemini-hydrogen") != std::string::npos ||
            lowMd.find("gemini-neon") != std::string::npos ||
            lowMd.find("gemini-carbon") != std::string::npos ||
            lowMd.find("gemini-flash-latest") != std::string::npos ||
            lowMd.find("-pro") != std::string::npos) {
            return "low";
        }
        return "minimal";
    }
    if (isOpenAiReasoningModel(lowMd)) {
        return (lowMd.rfind("gpt-5", 0) == 0 || lowMd.find("/gpt-5") != std::string::npos) ? "minimal" : "low";
    }
    return {};
}

std::string extractApiErrorMessage(int statusCode, const std::string& responseBody) {
    std::string detail;
    if (!responseBody.empty()) {
        JsonValue root;
        if (JsonValue::parse(responseBody, root)) {
            const JsonValue* obj = root.isObject() ? &root
                : ((root.isArray() && !root.asArray().empty() && root.asArray()[0].isObject()) ? &root.asArray()[0] : nullptr);
            if (obj) {
                if (obj->has("error")) {
                    const auto& errV = obj->get("error");
                    if (errV.isObject()) detail = errV.get("message").asString();
                    else if (errV.isString()) detail = errV.asString();
                }
                if (detail.empty() && obj->get("message").isString()) detail = obj->get("message").asString();
                if (detail.empty() && obj->get("detail").isString()) detail = obj->get("detail").asString();
            }
        }
    }

    detail = sanitizeErrorSnippet(detail);
    if (!detail.empty()) return "HTTP " + std::to_string(statusCode) + ": " + detail;
    switch (statusCode) {
        case 401: return "HTTP 401: Invalid API key";
        case 402: return "HTTP 402: Insufficient credits / billing required";
        case 403: return "HTTP 403: Access denied";
        case 404: return "HTTP 404: Model or endpoint not found";
        case 429: return "HTTP 429: Rate limit exceeded";
        case 502: return "HTTP 502: Bad gateway";
        case 503: return "HTTP 503: Model temporarily overloaded";
        case 504: return "HTTP 504: Gateway timeout";
        default:  return "HTTP " + std::to_string(statusCode);
    }
}

} // namespace ai_detail
} // namespace hoverdict
