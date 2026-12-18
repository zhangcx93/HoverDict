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

double defaultTemperatureForSchema(AiJsonSchemaKind schema, bool hasAudio = false) {
    if (hasAudio) return 0.05;
    if (schema == AiJsonSchemaKind::None) return 0.3;
    return (schema == AiJsonSchemaKind::WordAlign) ? 0.0 : 0.1;
}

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

enum class SchemaFieldType { String = 0, Boolean = 1, AlignmentArray = 2 };
struct SchemaFieldSpec { const char* name; SchemaFieldType type; };
struct SchemaSpec { const char* name; const SchemaFieldSpec* fields; size_t count; };

const SchemaSpec* getSchemaSpec(AiJsonSchemaKind kind) {
    static constexpr SchemaFieldSpec kHoverFields[] = {
        { "word", SchemaFieldType::String }, { "typo_of", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String }, { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String }, { "context_meaning", SchemaFieldType::String },
        { "in_sentence", SchemaFieldType::Boolean }, { "sentence", SchemaFieldType::String },
        { "translation", SchemaFieldType::String }, { "highlight_in_translation", SchemaFieldType::String },
        { "alignments", SchemaFieldType::AlignmentArray }
    };
    static constexpr SchemaFieldSpec kWordFields[] = {
        { "word", SchemaFieldType::String }, { "typo_of", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String }, { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String }, { "context_meaning", SchemaFieldType::String },
        { "sentence", SchemaFieldType::String }, { "translation", SchemaFieldType::String },
        { "highlight_in_translation", SchemaFieldType::String }, { "alignments", SchemaFieldType::AlignmentArray }
    };
    static constexpr SchemaFieldSpec kSentFields[] = {
        { "translation", SchemaFieldType::String }, { "context_meaning", SchemaFieldType::String },
        { "alignments", SchemaFieldType::AlignmentArray }
    };
    static constexpr SchemaFieldSpec kFastHoverTransFields[] = {
        { "context_meaning", SchemaFieldType::String },
        { "in_sentence", SchemaFieldType::Boolean },
        { "sentence", SchemaFieldType::String },
        { "translation", SchemaFieldType::String },
        { "highlight_in_translation", SchemaFieldType::String }
    };
    static constexpr SchemaFieldSpec kAlignFields[] = { { "a", SchemaFieldType::AlignmentArray } };
    static constexpr SchemaFieldSpec kPingFields[]  = { { "ok", SchemaFieldType::Boolean } };

    static constexpr SchemaSpec kHover{ "hover_explain", kHoverFields, 11 };
    static constexpr SchemaSpec kHoverFast{ "hover_explain_fast", kHoverFields, 10 };
    static constexpr SchemaSpec kFastHoverTrans{ "fast_hover_translate", kFastHoverTransFields, std::size(kFastHoverTransFields) };
    static constexpr SchemaSpec kStage1{ "vision_stage1", kHoverFields, 8 };
    static constexpr SchemaSpec kWord{ "word_explain", kWordFields, std::size(kWordFields) };
    static constexpr SchemaSpec kSent{ "sentence_translate", kSentFields, std::size(kSentFields) };
    static constexpr SchemaSpec kAlign{ "word_align", kAlignFields, std::size(kAlignFields) };
    static constexpr SchemaSpec kPing{ "ping_reply", kPingFields, std::size(kPingFields) };

    switch (kind) {
        case AiJsonSchemaKind::HoverExplain:       return &kHover;
        case AiJsonSchemaKind::HoverExplainFast:   return &kHoverFast;
        case AiJsonSchemaKind::FastHoverTranslate: return &kFastHoverTrans;
        case AiJsonSchemaKind::VisionStage1:       return &kStage1;
        case AiJsonSchemaKind::WordExplain:        return &kWord;
        case AiJsonSchemaKind::SentenceTranslate:  return &kSent;
        case AiJsonSchemaKind::WordAlign:          return &kAlign;
        case AiJsonSchemaKind::Ping:               return &kPing;
        default: return nullptr;
    }
}

JsonValue buildStructuredSchema(AiJsonSchemaKind kind, bool geminiDialect) {
    const SchemaSpec* spec = getSchemaSpec(kind);
    if (!spec) return JsonValue();

    const char* kObj = geminiDialect ? "OBJECT" : "object";
    const char* kStr = geminiDialect ? "STRING" : "string";
    const char* kBool = geminiDialect ? "BOOLEAN" : "boolean";
    const char* kArr = geminiDialect ? "ARRAY" : "array";

    JsonValue schema = JsonValue::object();
    schema["type"] = kObj;
    if (!geminiDialect) schema["additionalProperties"] = false;

    JsonValue props = JsonValue::object();
    JsonValue req = JsonValue::array();
    JsonValue order = JsonValue::array();
    for (size_t i = 0; i < spec->count; ++i) {
        JsonValue f = JsonValue::object();
        if (spec->fields[i].type == SchemaFieldType::Boolean) {
            f["type"] = kBool;
        } else if (spec->fields[i].type == SchemaFieldType::AlignmentArray) {
            JsonValue itemProps = JsonValue::object();
            JsonValue sProp = JsonValue::object(); sProp["type"] = kStr; itemProps["s"] = std::move(sProp);
            JsonValue tProp = JsonValue::object(); tProp["type"] = kStr; itemProps["t"] = std::move(tProp);
            JsonValue itemReq = JsonValue::array(); itemReq.push_back("s"); itemReq.push_back("t");
            JsonValue itemSchema = JsonValue::object();
            itemSchema["type"] = kObj;
            if (!geminiDialect) itemSchema["additionalProperties"] = false;
            itemSchema["properties"] = std::move(itemProps);
            itemSchema["required"] = itemReq;
            if (geminiDialect) itemSchema["propertyOrdering"] = std::move(itemReq);
            f["type"] = kArr;
            if (geminiDialect) f["maxItems"] = 64;
            f["items"] = std::move(itemSchema);
        } else {
            f["type"] = kStr;
        }
        props[spec->fields[i].name] = std::move(f);
        req.push_back(spec->fields[i].name);
        if (geminiDialect) order.push_back(spec->fields[i].name);
    }
    schema["properties"] = std::move(props);
    schema["required"] = std::move(req);
    if (geminiDialect) schema["propertyOrdering"] = std::move(order);
    return schema;
}

JsonValue buildOpenAiJsonSchemaResponseFormat(AiJsonSchemaKind kind) {
    const SchemaSpec* spec = getSchemaSpec(kind);
    if (!spec) return JsonValue();
    JsonValue js = JsonValue::object();
    js["name"] = spec->name; js["strict"] = true; js["schema"] = buildStructuredSchema(kind, false);
    JsonValue fmt = JsonValue::object();
    fmt["type"] = "json_schema"; fmt["json_schema"] = std::move(js);
    return fmt;
}

JsonValue makeChatMessage(const char* role, JsonValue content) {
    JsonValue msg = JsonValue::object();
    msg["role"] = role; msg["content"] = std::move(content);
    return msg;
}

} // namespace

bool endpointSupportsVision(const std::string& endpoint) {
    return detectCloudConnector(endpoint) != CloudConnectorKind::DeepSeek;
}

bool endpointModelSupportsVision(const std::string& endpoint, const std::string& model) {
    if (!endpointSupportsVision(endpoint)) return false;
    if (model.empty()) return true;
    return !getEndpointCapFlags(makeEndpointCapKey(endpoint, model)).omitVision;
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

bool isSlowerCloudReasoningModel(const std::string& model) {
    std::string low = toLowerAscii(trimAscii(model));
    if (low.empty()) return false;
    return low.find("gemini-3.7") != std::string::npos ||
           low.find("gemini-3.8") != std::string::npos ||
           low.find("gemini-4") != std::string::npos ||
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
        if (lowMd.find("gemini-3.7") != std::string::npos ||
            lowMd.find("gemini-3.8") != std::string::npos ||
            lowMd.find("gemini-4") != std::string::npos ||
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

JsonValue buildGeminiNativePayload(const ChatCallRequest& req,
                                   bool omitThinking,
                                   bool omitMediaRes,
                                   bool omitSchema,
                                   int minMaxTokens,
                                   bool preferLowThinking) {
    JsonValue payload = JsonValue::object();

    if (!req.systemPrompt.empty()) {
        JsonValue sysPart = JsonValue::object(); sysPart["text"] = req.systemPrompt;
        JsonValue sysParts = JsonValue::array(); sysParts.push_back(std::move(sysPart));
        JsonValue sysInst = JsonValue::object(); sysInst["parts"] = std::move(sysParts);
        payload["systemInstruction"] = std::move(sysInst);
    }

    JsonValue userParts = JsonValue::array();
    const bool hasAud = (req.audioBytes && !req.audioBytes->empty());
    if (hasAud) {
        JsonValue id = JsonValue::object();
        id["mimeType"] = (req.audioMimeType && req.audioMimeType[0] != '\0') ? req.audioMimeType : "audio/wav";
        id["data"] = base64Encode(req.audioBytes->data(), req.audioBytes->size());
        JsonValue ap = JsonValue::object(); ap["inlineData"] = std::move(id);
        userParts.push_back(std::move(ap));
    }
    if (!req.userText.empty() || !hasAud) {
        JsonValue tp = JsonValue::object(); tp["text"] = req.userText; userParts.push_back(std::move(tp));
    }
    const bool hasImg = (req.jpegImage && !req.jpegImage->empty());
    if (hasImg) {
        JsonValue id = JsonValue::object();
        id["mimeType"] = "image/jpeg";
        id["data"] = base64Encode(req.jpegImage->data(), req.jpegImage->size());
        JsonValue ip = JsonValue::object(); ip["inlineData"] = std::move(id);
        userParts.push_back(std::move(ip));
    }
    JsonValue userContent = JsonValue::object();
    userContent["role"] = "user";
    userContent["parts"] = std::move(userParts);
    JsonValue contents = JsonValue::array(); contents.push_back(std::move(userContent));
    payload["contents"] = std::move(contents);

    JsonValue genCfg = JsonValue::object();
    genCfg["temperature"] = defaultTemperatureForSchema(req.schema, hasAud);

    if (req.schema != AiJsonSchemaKind::None) {
        genCfg["responseMimeType"] = "application/json";
        if (!omitSchema && req.schema != AiJsonSchemaKind::GenericJson) {
            JsonValue schemaObj = buildStructuredSchema(req.schema, true);
            if (schemaObj.isObject()) genCfg["responseSchema"] = std::move(schemaObj);
        }
    }

    bool thinkingActive = false;
    if (!omitThinking) {
        std::string lowMd = toLowerAscii(trimAscii(req.model));
        if (lowMd.rfind("models/", 0) == 0) lowMd = lowMd.substr(7);
        if (lowMd.find("gemini-2.5-pro") != std::string::npos) {
            JsonValue tc = JsonValue::object(); tc["thinkingBudget"] = 128;
            genCfg["thinkingConfig"] = std::move(tc);
            thinkingActive = true;
        } else if (lowMd.find("gemini-2.5-") != std::string::npos) {
            JsonValue tc = JsonValue::object(); tc["thinkingBudget"] = 0;
            genCfg["thinkingConfig"] = std::move(tc);
        } else if (lowMd.find("gemini-3") != std::string::npos ||
                   lowMd.find("gemini-4") != std::string::npos ||
                   lowMd.find("gemini-flash") != std::string::npos ||
                   lowMd.find("gemini-omni") != std::string::npos) {
            const bool isBudgetZeroFlash = !preferLowThinking && lowMd.find("-pro") == std::string::npos &&
                (lowMd.find("gemini-3.7") != std::string::npos || lowMd.find("gemini-3.8") != std::string::npos ||
                 lowMd.find("gemini-flash-latest") != std::string::npos);
            const bool needsLow = preferLowThinking || lowMd.find("gemini-4") != std::string::npos ||
                                  lowMd.find("-pro") != std::string::npos;
            JsonValue tc = JsonValue::object();
            if (isBudgetZeroFlash) {
                // Gemini 3.7/3.8 Flash reject MINIMAL (HTTP 400); thinkingBudget=0 disables thinking cleanly.
                tc["thinkingBudget"] = 0;
            } else {
                tc["thinkingLevel"] = needsLow ? "LOW" : "MINIMAL";
                thinkingActive = needsLow;
            }
            genCfg["thinkingConfig"] = std::move(tc);
        }
    }

    int effMaxTok = std::max(req.maxTokens, minMaxTokens);
    // Gemini's maxOutputTokens counts thoughtsTokenCount + candidatesTokenCount; never starve thinking models.
    if (thinkingActive) {
        effMaxTok = std::max(effMaxTok, (req.schema == AiJsonSchemaKind::Ping) ? 512 : 2048);
    }
    genCfg["maxOutputTokens"] = effMaxTok;

    if (!omitMediaRes && hasImg) {
        const bool isLow  = (req.imageDetail && std::strcmp(req.imageDetail, "low") == 0);
        const bool isHigh = (req.imageDetail && std::strcmp(req.imageDetail, "high") == 0);
        genCfg["mediaResolution"] = isLow ? "MEDIA_RESOLUTION_LOW"
                                          : (isHigh ? "MEDIA_RESOLUTION_HIGH" : "MEDIA_RESOLUTION_MEDIUM");
    }

    payload["generationConfig"] = std::move(genCfg);
    return payload;
}

JsonValue buildOpenAiCompatiblePayload(const ChatCallRequest& req,
                                       CloudConnectorKind kind,
                                       bool omitReasoning,
                                       bool omitJsonSchema,
                                       bool omitResponseFormat,
                                       const char* forceReasoningEffort,
                                       int minMaxTokens) {
    const std::string lowMd = toLowerAscii(trimAscii(req.model));
    const bool isDeepSeek = (kind == CloudConnectorKind::DeepSeek);
    const bool isDeepSeekReasoner = isDeepSeek && (lowMd.find("reasoner") != std::string::npos || lowMd.find("r1") != std::string::npos);
    const bool isOaiReasoning = (kind == CloudConnectorKind::OpenAiNative) && isOpenAiReasoningModel(lowMd);
    const int effMaxTok = std::max(req.maxTokens, minMaxTokens);

    JsonValue payload = JsonValue::object();
    payload["model"] = req.model;

    const bool isOaiNonMinimalReasoning = isOaiReasoning &&
        !(lowMd.rfind("gpt-5", 0) == 0 || lowMd.find("/gpt-5") != std::string::npos);
    const bool attachAud = (!isDeepSeek && req.audioBytes && !req.audioBytes->empty());
    if (isOaiReasoning) {
        // OpenAI GPT-5 / o-series expect max_completion_tokens (includes hidden reasoning tokens) and default temperature.
        payload["max_completion_tokens"] = isOaiNonMinimalReasoning
            ? std::max(effMaxTok, (req.schema == AiJsonSchemaKind::Ping) ? 512 : 2048) : effMaxTok;
    } else if (isDeepSeekReasoner) {
        payload["max_tokens"] = std::max(effMaxTok, 1024);
    } else {
        payload["temperature"] = defaultTemperatureForSchema(req.schema, attachAud);
        payload["max_tokens"] = effMaxTok;
    }

    if (!omitReasoning) {
        std::string effort = (forceReasoningEffort && forceReasoningEffort[0] != '\0')
            ? std::string(forceReasoningEffort)
            : chooseDefaultReasoningEffort(req.endpoint, req.model);
        if (!effort.empty()) payload["reasoning_effort"] = effort;
    }

    if (req.schema != AiJsonSchemaKind::None && !omitResponseFormat) {
        const bool supportsStrictJsonSchema =
            (kind == CloudConnectorKind::OpenAiNative) ||
            (kind == CloudConnectorKind::GenericOpenAi && isLocalEndpointUrl(req.endpoint));
        if (supportsStrictJsonSchema && !omitJsonSchema && req.schema != AiJsonSchemaKind::GenericJson) {
            JsonValue fmt = buildOpenAiJsonSchemaResponseFormat(req.schema);
            if (fmt.isObject()) payload["response_format"] = std::move(fmt);
        } else if (!isDeepSeekReasoner) {
            JsonValue respFmt = JsonValue::object();
            respFmt["type"] = "json_object";
            payload["response_format"] = std::move(respFmt);
        }
    }

    JsonValue messages = JsonValue::array();
    if (!req.systemPrompt.empty()) messages.push_back(makeChatMessage("system", JsonValue(req.systemPrompt)));

    // DeepSeek chat/reasoner endpoints are text-only and reject image_url / input_audio parts with HTTP 400.
    const bool attachImg = (!isDeepSeek && req.jpegImage && !req.jpegImage->empty());
    if (attachImg || attachAud) {
        JsonValue parts = JsonValue::array();
        if (attachAud) {
            JsonValue audObj = JsonValue::object();
            audObj["data"] = base64Encode(req.audioBytes->data(), req.audioBytes->size());
            audObj["format"] = (req.audioFormatTag && req.audioFormatTag[0] != '\0') ? req.audioFormatTag : "wav";
            JsonValue audPart = JsonValue::object(); audPart["type"] = "input_audio"; audPart["input_audio"] = std::move(audObj);
            parts.push_back(std::move(audPart));
        }
        if (!req.userText.empty() || !attachAud) {
            JsonValue textPart = JsonValue::object(); textPart["type"] = "text"; textPart["text"] = req.userText;
            parts.push_back(std::move(textPart));
        }
        if (attachImg) {
            JsonValue imgUrl = JsonValue::object();
            imgUrl["url"] = "data:image/jpeg;base64," + base64Encode(req.jpegImage->data(), req.jpegImage->size());
            if (req.imageDetail && req.imageDetail[0] != '\0') imgUrl["detail"] = req.imageDetail;
            JsonValue imgPart = JsonValue::object(); imgPart["type"] = "image_url"; imgPart["image_url"] = std::move(imgUrl);
            parts.push_back(std::move(imgPart));
        }
        messages.push_back(makeChatMessage("user", std::move(parts)));
    } else {
        messages.push_back(makeChatMessage("user", JsonValue(req.userText)));
    }
    payload["messages"] = std::move(messages);
    return payload;
}

JsonValue buildOllamaNativePayload(const ChatCallRequest& req, bool stream, bool includeThink, const char* thinkLevel,
                                   bool omitJsonSchema, bool omitResponseFormat, int minNumPredict) {
    JsonValue payload = JsonValue::object();
    payload["model"] = req.model;
    payload["stream"] = stream;
    if (includeThink) payload["think"] = (thinkLevel && thinkLevel[0] != '\0') ? JsonValue(thinkLevel) : JsonValue(false);
    if (!stream && req.schema != AiJsonSchemaKind::None && !omitResponseFormat) {
        if (!omitJsonSchema && req.schema != AiJsonSchemaKind::GenericJson) {
            JsonValue schemaObj = buildStructuredSchema(req.schema, false);
            if (schemaObj.isObject()) payload["format"] = std::move(schemaObj);
        } else {
            payload["format"] = "json";
        }
    }
    JsonValue opts = JsonValue::object();
    opts["temperature"] = defaultTemperatureForSchema(req.schema);
    opts["num_predict"] = std::max(req.maxTokens, minNumPredict);
    payload["options"] = std::move(opts);

    JsonValue messages = JsonValue::array();
    if (!req.systemPrompt.empty()) messages.push_back(makeChatMessage("system", JsonValue(req.systemPrompt)));
    JsonValue userMsg = makeChatMessage("user", JsonValue(req.userText));
    if (req.jpegImage && !req.jpegImage->empty()) {
        JsonValue imgs = JsonValue::array(); imgs.push_back(base64Encode(req.jpegImage->data(), req.jpegImage->size()));
        userMsg["images"] = std::move(imgs);
    }
    messages.push_back(std::move(userMsg));
    payload["messages"] = std::move(messages);
    return payload;
}

bool parseGeminiNativeResponse(const std::string& body,
                               std::string& outText,
                               std::string& outUsage,
                               std::string& outErr,
                               bool* outThinkingConsumed,
                               bool* outTruncated,
                               std::string* outFinishReason) {
    outText.clear(); outUsage.clear();
    if (outThinkingConsumed) *outThinkingConsumed = false;
    if (outTruncated) *outTruncated = false;
    if (outFinishReason) outFinishReason->clear();

    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) {
        outErr = "Invalid JSON response from Gemini API";
        return false;
    }

    int thoughtTok = 0;
    if (root.get("usageMetadata").isObject()) {
        const auto& um = root.get("usageMetadata");
        int imgTok = 0;
        if (um.get("promptTokensDetails").isArray()) {
            for (const auto& d : um.get("promptTokensDetails").asArray()) {
                if (d.isObject() && d.get("modality").asString() == "IMAGE") {
                    imgTok += d.get("tokenCount").asInt(0);
                }
            }
        }
        thoughtTok = um.get("thoughtsTokenCount").asInt(0);
        outUsage = formatTokenUsage(um.get("promptTokenCount").asInt(0),
                                    um.get("candidatesTokenCount").asInt(0),
                                    imgTok, thoughtTok,
                                    um.get("cachedContentTokenCount").asInt(0));
    }

    const auto& cands = root.get("candidates");
    if (!cands.isArray() || cands.asArray().empty()) {
        std::string blockReason = root.get("promptFeedback").isObject()
            ? root.get("promptFeedback").get("blockReason").asString() : std::string{};
        outErr = blockReason.empty() ? "Gemini response missing candidates"
                                     : ("Blocked by safety filter (" + blockReason + ")");
        return false;
    }

    const auto& cand0 = cands.asArray()[0];
    std::string finish = cand0.get("finishReason").asString();
    if (outFinishReason) *outFinishReason = finish;
    if (outTruncated) *outTruncated = (finish == "MAX_TOKENS");

    bool sawThoughtPart = false;
    const auto& parts = cand0.get("content").get("parts");
    if (parts.isArray()) {
        for (const auto& p : parts.asArray()) {
            if (!p.isObject()) continue;
            if (p.get("thought").asBool(false)) { sawThoughtPart = true; continue; }
            const std::string& t = p.get("text").asString();
            if (!t.empty()) outText += t;
        }
    }
    if (outText.empty()) {
        if ((sawThoughtPart || thoughtTok > 0 || finish == "MAX_TOKENS") && outThinkingConsumed) {
            *outThinkingConsumed = true;
        }
        outErr = finish.empty() ? "Empty content from Gemini" : ("Empty content from Gemini (" + finish + ")");
        return false;
    }
    return true;
}

bool parseOpenAiChatResponse(const std::string& body,
                             std::string& outText,
                             std::string& outUsage,
                             std::string& outErr,
                             bool* outThinkingConsumed,
                             bool* outTruncated,
                             std::string* outFinishReason) {
    outText.clear(); outUsage.clear();
    if (outThinkingConsumed) *outThinkingConsumed = false;
    if (outTruncated) *outTruncated = false;
    if (outFinishReason) outFinishReason->clear();

    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) {
        outErr = "Invalid JSON response from model endpoint";
        return false;
    }

    if (root.get("usage").isObject()) {
        const auto& u = root.get("usage");
        int cachedTok = u.get("prompt_cache_hit_tokens").asInt(0);
        if (cachedTok == 0 && u.get("prompt_tokens_details").isObject()) {
            cachedTok = u.get("prompt_tokens_details").get("cached_tokens").asInt(0);
        }
        outUsage = formatTokenUsage(u.get("prompt_tokens").asInt(0),
                                    u.get("completion_tokens").asInt(0), 0, 0, cachedTok);
    }

    const auto& choices = root.get("choices");
    if (!choices.isArray() || choices.asArray().empty()) {
        outErr = "Model response missing choices";
        return false;
    }
    const auto& ch0 = choices.asArray()[0];
    std::string finish = ch0.get("finish_reason").asString();
    if (outFinishReason) *outFinishReason = finish;
    if (outTruncated) *outTruncated = (finish == "length");

    const auto& msg = ch0.get("message");
    outText = msg.get("content").asString();
    if (outText.empty()) {
        const bool hasReasoning = !msg.get("reasoning").asString().empty() ||
                                  !msg.get("reasoning_content").asString().empty();
        if (hasReasoning) {
            if (outThinkingConsumed) *outThinkingConsumed = true;
            outErr = "Model spent token budget on reasoning before answering";
        } else {
            outErr = "Empty content from model";
        }
        return false;
    }
    return true;
}

bool parseOllamaNativeResponse(const std::string& body,
                               std::string& outText,
                               std::string& outUsage,
                               std::string& outErr,
                               bool* outThinkingConsumed,
                               bool* outTruncated,
                               std::string* outFinishReason) {
    outText.clear(); outUsage.clear();
    if (outThinkingConsumed) *outThinkingConsumed = false;
    if (outTruncated) *outTruncated = false;
    if (outFinishReason) outFinishReason->clear();

    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) {
        outErr = "Invalid JSON response from Ollama";
        return false;
    }
    if (root.get("error").isString() && !root.get("error").asString().empty()) {
        outErr = sanitizeErrorSnippet(root.get("error").asString());
        return false;
    }
    outUsage = formatTokenUsage(root.get("prompt_eval_count").asInt(0), root.get("eval_count").asInt(0));
    std::string doneReason = root.get("done_reason").asString();
    if (outFinishReason) *outFinishReason = doneReason;
    if (outTruncated) *outTruncated = (doneReason == "length");

    if (!root.get("message").isObject()) {
        outErr = "Ollama response missing message";
        return false;
    }
    const auto& msg = root.get("message");
    outText = msg.get("content").asString();
    if (outText.empty()) {
        if (!msg.get("thinking").asString().empty()) {
            if (outThinkingConsumed) *outThinkingConsumed = true;
            outErr = "Model spent token budget on thinking before answering";
        } else {
            outErr = "Empty content from Ollama";
        }
        return false;
    }
    return true;
}

} // namespace ai_detail
} // namespace hoverdict
