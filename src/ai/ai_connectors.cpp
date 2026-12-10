#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace hoverdict {

namespace {

struct EndpointCapFlags {
    bool omitReasoningEffort = false;
    bool omitJsonSchema = false;
    bool omitResponseFormat = false;
    bool omitMediaResolution = false;
    bool omitVision = false;
    bool fallbackToOpenAi = false;
    bool ollamaShowProbed = false;
    bool ollamaSupportsThinking = false;
    bool ollamaSupportsVision = true;
};

class EndpointCapCache {
public:
    static EndpointCapCache& instance() {
        static EndpointCapCache s;
        return s;
    }

    EndpointCapFlags get(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = map_.find(key);
        return (it != map_.end()) ? it->second : EndpointCapFlags{};
    }

    void markOmitReasoning(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu_);
        if (map_.size() >= 64) map_.clear();
        map_[key].omitReasoningEffort = true;
    }

    void markOmitJsonSchema(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu_);
        if (map_.size() >= 64) map_.clear();
        map_[key].omitJsonSchema = true;
    }

    void markOmitResponseFormat(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu_);
        if (map_.size() >= 64) map_.clear();
        map_[key].omitResponseFormat = true;
    }

    void markOmitMediaResolution(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu_);
        if (map_.size() >= 64) map_.clear();
        map_[key].omitMediaResolution = true;
    }

    void markOmitVision(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu_);
        if (map_.size() >= 64) map_.clear();
        auto& f = map_[key];
        f.omitVision = true;
        f.ollamaSupportsVision = false;
    }

    void markFallbackToOpenAi(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu_);
        if (map_.size() >= 64) map_.clear();
        map_[key].fallbackToOpenAi = true;
    }

    void setOllamaCapabilities(const std::string& key, bool hasVisionKnown, bool supportsVision, bool supportsThinking) {
        std::lock_guard<std::mutex> lock(mu_);
        if (map_.size() >= 64) map_.clear();
        auto& f = map_[key];
        f.ollamaShowProbed = true;
        f.ollamaSupportsThinking = supportsThinking;
        if (hasVisionKnown) {
            f.ollamaSupportsVision = supportsVision;
            if (!supportsVision) f.omitVision = true;
        }
    }

    void markConfirmedOllama(const std::string& base) {
        std::lock_guard<std::mutex> lock(mu_);
        if (confirmedOllamaBases_.size() >= 32) confirmedOllamaBases_.clear();
        confirmedOllamaBases_[base] = true;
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
    std::unordered_map<std::string, bool> confirmedOllamaBases_;
};

std::string extractUrlHostLower(const std::string& endpoint) {
    std::string s = toLowerAscii(trimAscii(endpoint));
    size_t schemePos = s.find("://");
    size_t hostStart = (schemePos == std::string::npos) ? 0 : (schemePos + 3);
    size_t pathPos = s.find('/', hostStart);
    std::string auth = (pathPos == std::string::npos) ? s.substr(hostStart) : s.substr(hostStart, pathPos - hostStart);
    size_t atPos = auth.rfind('@');
    if (atPos != std::string::npos) auth = auth.substr(atPos + 1);
    if (!auth.empty() && auth.front() == '[') {
        size_t rb = auth.find(']');
        return (rb != std::string::npos) ? auth.substr(0, rb + 1) : auth;
    }
    size_t colon = auth.find(':');
    return (colon != std::string::npos) ? auth.substr(0, colon) : auth;
}

int extractUrlPort(const std::string& endpoint) {
    std::string s = toLowerAscii(trimAscii(endpoint));
    size_t schemePos = s.find("://");
    size_t hostStart = (schemePos == std::string::npos) ? 0 : (schemePos + 3);
    size_t pathPos = s.find('/', hostStart);
    std::string auth = (pathPos == std::string::npos) ? s.substr(hostStart) : s.substr(hostStart, pathPos - hostStart);
    size_t atPos = auth.rfind('@');
    if (atPos != std::string::npos) auth = auth.substr(atPos + 1);
    std::string portStr;
    if (!auth.empty() && auth.front() == '[') {
        size_t rb = auth.find(']');
        if (rb != std::string::npos && rb + 1 < auth.size() && auth[rb + 1] == ':') portStr = auth.substr(rb + 2);
    } else {
        size_t colon = auth.find(':');
        if (colon != std::string::npos) portStr = auth.substr(colon + 1);
    }
    if (portStr.empty()) return 0;
    int port = 0;
    for (char c : portStr) {
        if (c < '0' || c > '9') return 0;
        port = port * 10 + (c - '0');
        if (port > 65535) return 0;
    }
    return port;
}

std::string extractUrlPathLower(const std::string& endpoint) {
    std::string s = toLowerAscii(trimAscii(endpoint));
    size_t schemePos = s.find("://");
    size_t hostStart = (schemePos == std::string::npos) ? 0 : (schemePos + 3);
    size_t pathPos = s.find('/', hostStart);
    if (pathPos == std::string::npos) return {};
    size_t qPos = s.find_first_of("?#", pathPos);
    return (qPos == std::string::npos) ? s.substr(pathPos) : s.substr(pathPos, qPos - pathPos);
}

std::string extractUrlOrigin(const std::string& endpoint) {
    std::string s = trimAscii(endpoint);
    size_t schemePos = s.find("://");
    if (schemePos == std::string::npos) return {};
    size_t pathPos = s.find('/', schemePos + 3);
    return (pathPos == std::string::npos) ? s : s.substr(0, pathPos);
}

std::string extractEndpointBaseForApi(const std::string& endpoint) {
    std::string s = ai_detail::normalizeEndpointUrl(endpoint);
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
    std::string host = extractUrlHostLower(endpoint);
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]" || host == "::1" || host == "0.0.0.0";
}

bool isLikelyThinkingModelName(const std::string& model) {
    std::string low = toLowerAscii(trimAscii(model));
    if (low.empty()) return false;
    static constexpr const char* kKeys[] = {
        "qwen3", "deepseek-r1", "qwq", "gemma4", "gemma-4",
        "gpt-oss", "thinking", "reasoner", "magistral", "cogito", "phi4-reasoning"
    };
    for (const char* k : kKeys) {
        if (low.find(k) != std::string::npos) return true;
    }
    return false;
}

bool isOllamaMandatoryLowThinkModel(const std::string& model) {
    std::string low = toLowerAscii(trimAscii(model));
    return low.find("gpt-oss") != std::string::npos;
}

bool isVisionRejectionError(int statusCode, const std::string& responseBody) {
    if (statusCode != 400 && statusCode != 422 && statusCode != 500) return false;
    std::string low = toLowerAscii(responseBody);
    if (low.empty()) return false;
    if (low.find("missing data required for image") != std::string::npos ||
        low.find("does not support image") != std::string::npos ||
        low.find("does not support vision") != std::string::npos ||
        low.find("not a vision") != std::string::npos ||
        low.find("not multimodal") != std::string::npos ||
        low.find("vision is not") != std::string::npos ||
        low.find("image input") != std::string::npos ||
        low.find("cannot unmarshal array") != std::string::npos ||
        low.find("no mmproj") != std::string::npos ||
        low.find("mmproj") != std::string::npos) {
        return true;
    }
    if ((low.find("image_url") != std::string::npos || low.find("image") != std::string::npos ||
         low.find("vision") != std::string::npos || low.find("multimodal") != std::string::npos) &&
        (low.find("unsupported") != std::string::npos || low.find("not support") != std::string::npos ||
         low.find("invalid") != std::string::npos || low.find("cannot") != std::string::npos ||
         low.find("failed") != std::string::npos)) {
        return true;
    }
    return false;
}

std::string makeCapKey(const std::string& endpoint, const std::string& model) {
    std::string norm = ai_detail::normalizeEndpointUrl(endpoint);
    std::string epKey = (ai_detail::detectCloudConnector(norm) == ai_detail::CloudConnectorKind::OllamaNative)
        ? extractEndpointBaseForApi(norm) : norm;
    return epKey + "|" + trimAscii(model);
}

bool isLocalConnectionReset(bool isLocal, const HttpResponse& resp) {
    return isLocal && resp.statusCode == 0 && resp.error.find("connection reset") != std::string::npos;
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

bool isTransientFailure(const HttpResponse& resp, const std::atomic<bool>* cancelFlag) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
    if (resp.error == "Cancelled") return false;
    if (resp.statusCode == 0) return true;
    return resp.statusCode == 429 || resp.statusCode == 500 ||
           resp.statusCode == 502 || resp.statusCode == 503 || resp.statusCode == 504;
}

bool sleepInterruptibleMs(int ms, const std::atomic<bool>* cancelFlag) {
    const uint64_t endTick = platform::monotonicMs() + static_cast<uint64_t>(std::max(0, ms));
    while (platform::monotonicMs() < endTick) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
        uint64_t rem = endTick - platform::monotonicMs();
        platform::sleepMs(static_cast<uint32_t>(std::min<uint64_t>(20, rem)));
    }
    return !(cancelFlag && cancelFlag->load(std::memory_order_relaxed));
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
    size_t pleasePos = out.find(" Please go to ");
    if (pleasePos != std::string::npos && pleasePos >= 16) out.resize(pleasePos);
    size_t learnPos = out.find(" Learn more");
    if (learnPos != std::string::npos && learnPos >= 16) out.resize(learnPos);
    if (out.size() > 110) {
        size_t cut = 107;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
        out += "...";
    }
    return out;
}

enum class SchemaFieldType {
    String = 0,
    Boolean = 1,
    AlignmentArray = 2 // array of { "s": string, "t": string }
};

struct SchemaFieldSpec {
    const char* name;
    SchemaFieldType type;
};

struct SchemaSpec {
    const char* name;
    const SchemaFieldSpec* fields;
    size_t count;
};

const SchemaSpec* getSchemaSpec(ai_detail::AiJsonSchemaKind kind) {
    static constexpr SchemaFieldSpec kHoverFields[] = {
        { "word", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String },
        { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String },
        { "context_meaning", SchemaFieldType::String },
        { "in_sentence", SchemaFieldType::Boolean },
        { "sentence", SchemaFieldType::String },
        { "translation", SchemaFieldType::String },
        { "highlight_in_translation", SchemaFieldType::String },
        { "alignments", SchemaFieldType::AlignmentArray }
    };
    static constexpr SchemaFieldSpec kHoverFastFields[] = {
        { "word", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String },
        { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String },
        { "context_meaning", SchemaFieldType::String },
        { "in_sentence", SchemaFieldType::Boolean },
        { "sentence", SchemaFieldType::String },
        { "translation", SchemaFieldType::String },
        { "highlight_in_translation", SchemaFieldType::String }
    };
    static constexpr SchemaFieldSpec kStage1Fields[] = {
        { "word", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String },
        { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String },
        { "context_meaning", SchemaFieldType::String },
        { "in_sentence", SchemaFieldType::Boolean },
        { "sentence", SchemaFieldType::String }
    };
    static constexpr SchemaFieldSpec kWordFields[] = {
        { "word", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String },
        { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String },
        { "context_meaning", SchemaFieldType::String },
        { "sentence", SchemaFieldType::String },
        { "translation", SchemaFieldType::String },
        { "highlight_in_translation", SchemaFieldType::String },
        { "alignments", SchemaFieldType::AlignmentArray }
    };
    static constexpr SchemaFieldSpec kSentFields[] = {
        { "translation", SchemaFieldType::String },
        { "context_meaning", SchemaFieldType::String },
        { "alignments", SchemaFieldType::AlignmentArray }
    };
    static constexpr SchemaFieldSpec kAlignFields[] = {
        { "a", SchemaFieldType::AlignmentArray }
    };
    static constexpr SchemaFieldSpec kPingFields[] = {
        { "ok", SchemaFieldType::Boolean }
    };
    static constexpr SchemaSpec kHover{ "hover_explain", kHoverFields, std::size(kHoverFields) };
    static constexpr SchemaSpec kHoverFast{ "hover_explain_fast", kHoverFastFields, std::size(kHoverFastFields) };
    static constexpr SchemaSpec kStage1{ "vision_stage1", kStage1Fields, std::size(kStage1Fields) };
    static constexpr SchemaSpec kWord{ "word_explain", kWordFields, std::size(kWordFields) };
    static constexpr SchemaSpec kSent{ "sentence_translate", kSentFields, std::size(kSentFields) };
    static constexpr SchemaSpec kAlign{ "word_align", kAlignFields, std::size(kAlignFields) };
    static constexpr SchemaSpec kPing{ "ping_reply", kPingFields, std::size(kPingFields) };

    switch (kind) {
        case ai_detail::AiJsonSchemaKind::HoverExplain:      return &kHover;
        case ai_detail::AiJsonSchemaKind::HoverExplainFast:  return &kHoverFast;
        case ai_detail::AiJsonSchemaKind::VisionStage1:      return &kStage1;
        case ai_detail::AiJsonSchemaKind::WordExplain:       return &kWord;
        case ai_detail::AiJsonSchemaKind::SentenceTranslate: return &kSent;
        case ai_detail::AiJsonSchemaKind::WordAlign:         return &kAlign;
        case ai_detail::AiJsonSchemaKind::Ping:              return &kPing;
        default: return nullptr;
    }
}

JsonValue buildGeminiResponseSchema(ai_detail::AiJsonSchemaKind kind) {
    const SchemaSpec* spec = getSchemaSpec(kind);
    if (!spec) return JsonValue();

    JsonValue schema = JsonValue::object();
    schema["type"] = "OBJECT";
    JsonValue props = JsonValue::object();
    JsonValue req = JsonValue::array();
    JsonValue order = JsonValue::array();
    for (size_t i = 0; i < spec->count; ++i) {
        JsonValue f = JsonValue::object();
        if (spec->fields[i].type == SchemaFieldType::Boolean) {
            f["type"] = "BOOLEAN";
        } else if (spec->fields[i].type == SchemaFieldType::AlignmentArray) {
            JsonValue itemProps = JsonValue::object();
            JsonValue sProp = JsonValue::object(); sProp["type"] = "STRING";
            JsonValue tProp = JsonValue::object(); tProp["type"] = "STRING";
            itemProps["s"] = std::move(sProp);
            itemProps["t"] = std::move(tProp);
            JsonValue itemReq = JsonValue::array();
            itemReq.push_back("s");
            itemReq.push_back("t");
            JsonValue itemOrder = JsonValue::array();
            itemOrder.push_back("s");
            itemOrder.push_back("t");
            JsonValue itemSchema = JsonValue::object();
            itemSchema["type"] = "OBJECT";
            itemSchema["properties"] = std::move(itemProps);
            itemSchema["required"] = std::move(itemReq);
            itemSchema["propertyOrdering"] = std::move(itemOrder);
            f["type"] = "ARRAY";
            f["maxItems"] = 64;
            f["items"] = std::move(itemSchema);
        } else {
            f["type"] = "STRING";
        }
        props[spec->fields[i].name] = std::move(f);
        req.push_back(spec->fields[i].name);
        order.push_back(spec->fields[i].name);
    }
    schema["properties"] = std::move(props);
    schema["required"] = std::move(req);
    schema["propertyOrdering"] = std::move(order);
    return schema;
}

JsonValue buildOllamaJsonSchema(ai_detail::AiJsonSchemaKind kind, int maxAlignItems = 0) {
    const SchemaSpec* spec = getSchemaSpec(kind);
    if (!spec) return JsonValue();

    JsonValue schema = JsonValue::object();
    schema["type"] = "object";
    schema["additionalProperties"] = false;
    JsonValue props = JsonValue::object();
    JsonValue req = JsonValue::array();
    for (size_t i = 0; i < spec->count; ++i) {
        JsonValue f = JsonValue::object();
        if (spec->fields[i].type == SchemaFieldType::Boolean) {
            f["type"] = "boolean";
        } else if (spec->fields[i].type == SchemaFieldType::AlignmentArray) {
            JsonValue itemProps = JsonValue::object();
            JsonValue sProp = JsonValue::object(); sProp["type"] = "string";
            JsonValue tProp = JsonValue::object(); tProp["type"] = "string";
            itemProps["s"] = std::move(sProp);
            itemProps["t"] = std::move(tProp);
            JsonValue itemReq = JsonValue::array();
            itemReq.push_back("s");
            itemReq.push_back("t");
            JsonValue itemSchema = JsonValue::object();
            itemSchema["type"] = "object";
            itemSchema["additionalProperties"] = false;
            itemSchema["properties"] = std::move(itemProps);
            itemSchema["required"] = std::move(itemReq);
            f["type"] = "array";
            if (maxAlignItems > 0) f["maxItems"] = maxAlignItems;
            f["items"] = std::move(itemSchema);
        } else {
            f["type"] = "string";
        }
        props[spec->fields[i].name] = std::move(f);
        req.push_back(spec->fields[i].name);
    }
    schema["properties"] = std::move(props);
    schema["required"] = std::move(req);
    return schema;
}

JsonValue buildOpenAiJsonSchemaResponseFormat(ai_detail::AiJsonSchemaKind kind, int maxAlignItems = 0) {
    const SchemaSpec* spec = getSchemaSpec(kind);
    if (!spec) return JsonValue();

    JsonValue schema = buildOllamaJsonSchema(kind, maxAlignItems);
    JsonValue js = JsonValue::object();
    js["name"] = spec->name;
    js["strict"] = true;
    js["schema"] = std::move(schema);

    JsonValue fmt = JsonValue::object();
    fmt["type"] = "json_schema";
    fmt["json_schema"] = std::move(js);
    return fmt;
}

JsonValue makeChatMessage(const char* role, JsonValue content) {
    JsonValue msg = JsonValue::object();
    msg["role"] = role;
    msg["content"] = std::move(content);
    return msg;
}

} // namespace

bool endpointSupportsVision(const std::string& endpoint) {
    return ai_detail::detectCloudConnector(endpoint) != ai_detail::CloudConnectorKind::DeepSeek;
}

bool endpointModelSupportsVision(const std::string& endpoint, const std::string& model) {
    if (!endpointSupportsVision(endpoint)) return false;
    if (model.empty()) return true;
    EndpointCapFlags caps = EndpointCapCache::instance().get(makeCapKey(endpoint, model));
    return !caps.omitVision && caps.ollamaSupportsVision;
}

void probeOllamaModelCapabilities(const std::string& endpoint,
                                  const std::string& model,
                                  const std::string& apiKey,
                                  const std::atomic<bool>* cancelFlag) {
    std::string normEp = ai_detail::normalizeEndpointUrl(endpoint);
    std::string cleanModel = trimAscii(model);
    if (normEp.empty() || cleanModel.empty()) return;
    if (ai_detail::detectCloudConnector(normEp) != ai_detail::CloudConnectorKind::OllamaNative) return;
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return;

    const std::string capKey = makeCapKey(normEp, cleanModel);
    EndpointCapFlags existing = EndpointCapCache::instance().get(capKey);
    if (existing.ollamaShowProbed || existing.fallbackToOpenAi) return;

    const std::string showUrl = ai_detail::buildOllamaApiUrl(normEp, "/api/show");
    if (showUrl.empty()) return;

    JsonValue reqBody = JsonValue::object();
    reqBody["model"] = cleanModel;
    HttpResponse resp = httpPostJson(showUrl, reqBody.dump(), apiKey, 1500, cancelFlag);
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return;

    if (resp.ok()) {
        JsonValue root;
        if (JsonValue::parse(resp.body, root) && root.isObject()) {
            if (root.has("capabilities") && root.get("capabilities").isArray()) {
                bool hasVision = false;
                bool hasThinking = false;
                for (const auto& c : root.get("capabilities").asArray()) {
                    std::string cap = toLowerAscii(trimAscii(c.asString()));
                    if (cap == "vision") hasVision = true;
                    else if (cap == "thinking") hasThinking = true;
                }
                EndpointCapCache::instance().setOllamaCapabilities(capKey, true, hasVision, hasThinking);
            } else {
                // Older Ollama builds without the `capabilities` array: preserve vision unless rejected,
                // and infer thinking from model family name.
                bool hasProj = root.has("projector_info") && root.get("projector_info").isObject();
                EndpointCapCache::instance().setOllamaCapabilities(
                    capKey, hasProj, true, isLikelyThinkingModelName(cleanModel));
            }
        }
        return;
    }

    // If /api/show returns 404/405 without mentioning a missing model, this server is an OpenAI-only
    // proxy running on port 11434 (not native Ollama) — fall back to /v1/chat/completions cleanly.
    if (resp.statusCode == 404 || resp.statusCode == 405) {
        std::string lowBody = toLowerAscii(resp.body);
        std::string lowPath = extractUrlPathLower(normEp);
        bool explicitNative = (lowPath.find("/api/chat") != std::string::npos ||
                               lowPath.find("/api/generate") != std::string::npos);
        if (!explicitNative && lowBody.find("model") == std::string::npos) {
            EndpointCapCache::instance().markFallbackToOpenAi(capKey);
        }
    }
}

namespace ai_detail {

void registerConfirmedOllamaEndpoint(const std::string& endpoint) {
    std::string base = extractEndpointBaseForApi(endpoint);
    if (!base.empty()) EndpointCapCache::instance().markConfirmedOllama(base);
}

void resetEndpointCapCacheForTests() {
    EndpointCapCache::instance().clear();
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

std::string normalizeOpenAiChatUrl(const std::string& endpoint) {
    std::string ep = normalizeEndpointUrl(endpoint);
    if (ep.empty()) return {};
    size_t schemePos = ep.find("://");
    if (schemePos == std::string::npos) return ep;
    size_t pathPos = ep.find('/', schemePos + 3);
    if (pathPos == std::string::npos) return ep + "/v1/chat/completions";
    std::string path = ep.substr(pathPos);
    std::string lowPath = toLowerAscii(path);
    if (lowPath == "/" || lowPath.empty()) return ep.substr(0, pathPos) + "/v1/chat/completions";
    if (lowPath.size() >= 3 && lowPath.compare(lowPath.size() - 3, 3, "/v1") == 0) {
        return ep + "/chat/completions";
    }
    if (lowPath.size() >= 9 && lowPath.compare(lowPath.size() - 9, 9, "/api/chat") == 0) {
        return ep.substr(0, ep.size() - 9) + "/v1/chat/completions";
    }
    if (lowPath.size() >= 13 && lowPath.compare(lowPath.size() - 13, 13, "/api/generate") == 0) {
        return ep.substr(0, ep.size() - 13) + "/v1/chat/completions";
    }
    return ep;
}

std::string buildOllamaApiUrl(const std::string& endpoint, const char* apiPath) {
    std::string base = extractEndpointBaseForApi(endpoint);
    if (base.empty() || !apiPath) return {};
    return base + apiPath;
}

std::string buildOllamaNativeUrl(const std::string& endpoint) {
    return buildOllamaApiUrl(endpoint, "/api/chat");
}

CloudConnectorKind detectCloudConnector(const std::string& endpoint) {
    const std::string norm = normalizeEndpointUrl(endpoint);
    const std::string host = extractUrlHostLower(norm);
    if (host == "generativelanguage.googleapis.com") return CloudConnectorKind::GeminiNative;
    if (host == "api.openai.com") return CloudConnectorKind::OpenAiNative;
    if (host == "api.deepseek.com") return CloudConnectorKind::DeepSeek;
    const int port = extractUrlPort(norm);
    const std::string lowPath = extractUrlPathLower(norm);
    if (port == 11434 || host.find("ollama") != std::string::npos ||
        lowPath.find("/api/chat") != std::string::npos ||
        lowPath.find("/api/generate") != std::string::npos) {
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

    std::string origin = extractUrlOrigin(ep);
    if (origin.empty()) origin = "https://generativelanguage.googleapis.com";
    return origin + "/v1beta/models/" + cleanModel + ":generateContent";
}

std::string buildGeminiNativeStreamUrl(const std::string& endpoint, const std::string& model) {
    std::string base = buildGeminiNativeUrl(endpoint, model);
    size_t pos = base.find(":generateContent");
    if (pos != std::string::npos) {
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
        return "minimal";
    }
    if (isOpenAiReasoningModel(lowMd)) {
        if (lowMd.rfind("gpt-5", 0) == 0 || lowMd.find("/gpt-5") != std::string::npos) return "minimal";
        return "low";
    }
    return {};
}

std::string extractApiErrorMessage(int statusCode, const std::string& responseBody) {
    std::string detail;
    if (!responseBody.empty()) {
        JsonValue root;
        if (JsonValue::parse(responseBody, root)) {
            const JsonValue* obj = nullptr;
            if (root.isObject()) {
                obj = &root;
            } else if (root.isArray() && !root.asArray().empty() && root.asArray()[0].isObject()) {
                obj = &root.asArray()[0];
            }
            if (obj) {
                if (obj->has("error")) {
                    const auto& errV = obj->get("error");
                    if (errV.isObject()) detail = errV.get("message").asString();
                    else if (errV.isString()) detail = errV.asString();
                }
                if (detail.empty() && obj->has("message") && obj->get("message").isString()) {
                    detail = obj->get("message").asString();
                }
                if (detail.empty() && obj->has("detail") && obj->get("detail").isString()) {
                    detail = obj->get("detail").asString();
                }
            }
        }
    }

    detail = sanitizeErrorSnippet(detail);
    if (!detail.empty()) {
        return "HTTP " + std::to_string(statusCode) + ": " + detail;
    }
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
                                   int minMaxTokens) {
    JsonValue payload = JsonValue::object();

    if (!req.systemPrompt.empty()) {
        JsonValue sysPart = JsonValue::object();
        sysPart["text"] = req.systemPrompt;
        JsonValue sysParts = JsonValue::array();
        sysParts.push_back(std::move(sysPart));
        JsonValue sysInst = JsonValue::object();
        sysInst["parts"] = std::move(sysParts);
        payload["systemInstruction"] = std::move(sysInst);
    }

    JsonValue userParts = JsonValue::array();
    {
        JsonValue tp = JsonValue::object();
        tp["text"] = req.userText;
        userParts.push_back(std::move(tp));
    }
    const bool hasImg = (req.jpegImage && !req.jpegImage->empty());
    if (hasImg) {
        JsonValue inlineData = JsonValue::object();
        inlineData["mimeType"] = "image/jpeg";
        inlineData["data"] = base64Encode(req.jpegImage->data(), req.jpegImage->size());
        JsonValue ip = JsonValue::object();
        ip["inlineData"] = std::move(inlineData);
        userParts.push_back(std::move(ip));
    }
    JsonValue userContent = JsonValue::object();
    userContent["role"] = "user";
    userContent["parts"] = std::move(userParts);
    JsonValue contents = JsonValue::array();
    contents.push_back(std::move(userContent));
    payload["contents"] = std::move(contents);

    JsonValue genCfg = JsonValue::object();
    genCfg["temperature"] = (req.schema == AiJsonSchemaKind::None)
        ? 0.3 : (req.schema == AiJsonSchemaKind::WordAlign ? 0.0 : 0.1);
    genCfg["maxOutputTokens"] = std::max(req.maxTokens, minMaxTokens);

    if (req.schema != AiJsonSchemaKind::None) {
        genCfg["responseMimeType"] = "application/json";
        if (!omitSchema && req.schema != AiJsonSchemaKind::GenericJson) {
            JsonValue schemaObj = buildGeminiResponseSchema(req.schema);
            if (schemaObj.isObject()) genCfg["responseSchema"] = std::move(schemaObj);
        }
    }

    if (!omitThinking) {
        std::string lowMd = toLowerAscii(trimAscii(req.model));
        if (lowMd.rfind("models/", 0) == 0) lowMd = lowMd.substr(7);
        if (lowMd.find("gemini-2.5-pro") != std::string::npos) {
            JsonValue tc = JsonValue::object();
            tc["thinkingBudget"] = 128;
            genCfg["thinkingConfig"] = std::move(tc);
        } else if (lowMd.find("gemini-2.5-") != std::string::npos) {
            JsonValue tc = JsonValue::object();
            tc["thinkingBudget"] = 0;
            genCfg["thinkingConfig"] = std::move(tc);
        } else if (lowMd.find("gemini-3") != std::string::npos ||
                   lowMd.find("gemini-4") != std::string::npos ||
                   lowMd.find("gemini-flash") != std::string::npos ||
                   lowMd.find("gemini-omni") != std::string::npos) {
            JsonValue tc = JsonValue::object();
            tc["thinkingLevel"] = "MINIMAL";
            genCfg["thinkingConfig"] = std::move(tc);
        }
    }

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

    if (isOaiReasoning) {
        // OpenAI GPT-5 / o-series expect max_completion_tokens and default temperature.
        payload["max_completion_tokens"] = effMaxTok;
    } else if (isDeepSeekReasoner) {
        payload["max_tokens"] = std::max(effMaxTok, 1024);
    } else {
        payload["temperature"] = (req.schema == AiJsonSchemaKind::None)
            ? 0.3 : (req.schema == AiJsonSchemaKind::WordAlign ? 0.0 : 0.1);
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
        if (supportsStrictJsonSchema && !omitJsonSchema &&
            req.schema != AiJsonSchemaKind::GenericJson) {
            JsonValue fmt = buildOpenAiJsonSchemaResponseFormat(req.schema);
            if (fmt.isObject()) payload["response_format"] = std::move(fmt);
        } else if (!isDeepSeekReasoner) {
            JsonValue respFmt = JsonValue::object();
            respFmt["type"] = "json_object";
            payload["response_format"] = std::move(respFmt);
        }
    }

    JsonValue messages = JsonValue::array();
    if (!req.systemPrompt.empty()) {
        messages.push_back(makeChatMessage("system", JsonValue(req.systemPrompt)));
    }

    // DeepSeek chat/reasoner endpoints are text-only and reject image_url parts with HTTP 400.
    const bool attachImg = (!isDeepSeek && req.jpegImage && !req.jpegImage->empty());
    if (attachImg) {
        JsonValue parts = JsonValue::array();
        JsonValue textPart = JsonValue::object();
        textPart["type"] = "text";
        textPart["text"] = req.userText;
        parts.push_back(std::move(textPart));

        JsonValue imgPart = JsonValue::object();
        imgPart["type"] = "image_url";
        JsonValue imgUrl = JsonValue::object();
        imgUrl["url"] = "data:image/jpeg;base64," + base64Encode(req.jpegImage->data(), req.jpegImage->size());
        if (req.imageDetail && req.imageDetail[0] != '\0') {
            imgUrl["detail"] = req.imageDetail;
        }
        imgPart["image_url"] = std::move(imgUrl);
        parts.push_back(std::move(imgPart));
        messages.push_back(makeChatMessage("user", std::move(parts)));
    } else {
        messages.push_back(makeChatMessage("user", JsonValue(req.userText)));
    }
    payload["messages"] = std::move(messages);
    return payload;
}

JsonValue buildOllamaNativePayload(const ChatCallRequest& req,
                                   bool stream,
                                   bool includeThink,
                                   const char* thinkLevel,
                                   bool omitJsonSchema,
                                   bool omitResponseFormat,
                                   int minNumPredict) {
    JsonValue payload = JsonValue::object();
    payload["model"] = req.model;
    payload["stream"] = stream;

    if (includeThink) {
        if (thinkLevel && thinkLevel[0] != '\0') payload["think"] = thinkLevel;
        else payload["think"] = false;
    }

    if (!stream && req.schema != AiJsonSchemaKind::None && !omitResponseFormat) {
        if (!omitJsonSchema && req.schema != AiJsonSchemaKind::GenericJson) {
            JsonValue schemaObj = buildOllamaJsonSchema(req.schema);
            if (schemaObj.isObject()) payload["format"] = std::move(schemaObj);
        } else {
            payload["format"] = "json";
        }
    }

    JsonValue opts = JsonValue::object();
    opts["temperature"] = (req.schema == AiJsonSchemaKind::None)
        ? 0.3 : (req.schema == AiJsonSchemaKind::WordAlign ? 0.0 : 0.1);
    opts["num_predict"] = std::max(req.maxTokens, minNumPredict);
    payload["options"] = std::move(opts);

    JsonValue messages = JsonValue::array();
    if (!req.systemPrompt.empty()) {
        messages.push_back(makeChatMessage("system", JsonValue(req.systemPrompt)));
    }
    JsonValue userMsg = makeChatMessage("user", JsonValue(req.userText));
    if (req.jpegImage && !req.jpegImage->empty()) {
        JsonValue imgs = JsonValue::array();
        imgs.push_back(base64Encode(req.jpegImage->data(), req.jpegImage->size()));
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
    outText.clear();
    outUsage.clear();
    if (outThinkingConsumed) *outThinkingConsumed = false;
    if (outTruncated) *outTruncated = false;
    if (outFinishReason) outFinishReason->clear();
    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) {
        outErr = "Invalid JSON response from Gemini API";
        return false;
    }

    int thoughtTok = 0;
    if (root.has("usageMetadata") && root.get("usageMetadata").isObject()) {
        const auto& um = root.get("usageMetadata");
        int inTok = um.get("promptTokenCount").asInt(0);
        int outTok = um.get("candidatesTokenCount").asInt(0);
        int cachedTok = um.get("cachedContentTokenCount").asInt(0);
        thoughtTok = um.get("thoughtsTokenCount").asInt(0);
        int imgTok = 0;
        if (um.has("promptTokensDetails") && um.get("promptTokensDetails").isArray()) {
            for (const auto& d : um.get("promptTokensDetails").asArray()) {
                if (d.isObject() && d.get("modality").asString() == "IMAGE") {
                    imgTok += d.get("tokenCount").asInt(0);
                }
            }
        }
        if (inTok > 0 || outTok > 0 || thoughtTok > 0) {
            outUsage = "in=" + std::to_string(inTok);
            if (imgTok > 0) outUsage += "(img=" + std::to_string(imgTok) + ")";
            outUsage += " out=" + std::to_string(outTok);
            if (thoughtTok > 0) outUsage += " think=" + std::to_string(thoughtTok);
            if (cachedTok > 0) outUsage += " cached=" + std::to_string(cachedTok);
        }
    }

    const auto& cands = root.get("candidates");
    if (!cands.isArray() || cands.asArray().empty()) {
        std::string blockReason;
        if (root.has("promptFeedback") && root.get("promptFeedback").isObject()) {
            blockReason = root.get("promptFeedback").get("blockReason").asString();
        }
        outErr = blockReason.empty() ? "Gemini response missing candidates" : ("Blocked by safety filter (" + blockReason + ")");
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
            if (p.get("thought").asBool(false)) {
                sawThoughtPart = true;
                continue; // Skip internal thinking traces if emitted
            }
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
    outText.clear();
    outUsage.clear();
    if (outThinkingConsumed) *outThinkingConsumed = false;
    if (outTruncated) *outTruncated = false;
    if (outFinishReason) outFinishReason->clear();
    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) {
        outErr = "Invalid JSON response from model endpoint";
        return false;
    }

    if (root.has("usage") && root.get("usage").isObject()) {
        const auto& u = root.get("usage");
        int inTok = u.get("prompt_tokens").asInt(0);
        int outTok = u.get("completion_tokens").asInt(0);
        int cachedTok = u.get("prompt_cache_hit_tokens").asInt(0);
        if (cachedTok == 0 && u.has("prompt_tokens_details") && u.get("prompt_tokens_details").isObject()) {
            cachedTok = u.get("prompt_tokens_details").get("cached_tokens").asInt(0);
        }
        if (inTok > 0 || outTok > 0) {
            outUsage = "in=" + std::to_string(inTok) + " out=" + std::to_string(outTok);
            if (cachedTok > 0) outUsage += " cached=" + std::to_string(cachedTok);
        }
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
    outText.clear();
    outUsage.clear();
    if (outThinkingConsumed) *outThinkingConsumed = false;
    if (outTruncated) *outTruncated = false;
    if (outFinishReason) outFinishReason->clear();
    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) {
        outErr = "Invalid JSON response from Ollama";
        return false;
    }
    if (root.has("error") && root.get("error").isString() && !root.get("error").asString().empty()) {
        outErr = sanitizeErrorSnippet(root.get("error").asString());
        return false;
    }
    int inTok = root.get("prompt_eval_count").asInt(0);
    int outTok = root.get("eval_count").asInt(0);
    if (inTok > 0 || outTok > 0) {
        outUsage = "in=" + std::to_string(inTok) + " out=" + std::to_string(outTok);
    }
    std::string doneReason = root.get("done_reason").asString();
    if (outFinishReason) *outFinishReason = doneReason;
    if (outTruncated) *outTruncated = (doneReason == "length");

    if (!root.has("message") || !root.get("message").isObject()) {
        outErr = "Ollama response missing message";
        return false;
    }
    const auto& msg = root.get("message");
    outText = msg.get("content").asString();
    if (outText.empty()) {
        const bool hasThinking = !msg.get("thinking").asString().empty();
        if (hasThinking) {
            if (outThinkingConsumed) *outThinkingConsumed = true;
            outErr = "Model spent token budget on thinking before answering";
        } else {
            outErr = "Empty content from Ollama";
        }
        return false;
    }
    return true;
}

ChatCallResponse executeChatCompletion(const ChatCallRequest& req) {
    ChatCallResponse out;
    const std::string normEp = normalizeEndpointUrl(req.endpoint);
    if (normEp.empty()) {
        out.error = "Endpoint URL is empty";
        return out;
    }

    CloudConnectorKind kind = detectCloudConnector(normEp);
    const bool isLocal = isLocalEndpointUrl(normEp);
    const std::string capKey = makeCapKey(normEp, req.model);
    EndpointCapFlags caps = EndpointCapCache::instance().get(capKey);

    if (kind == CloudConnectorKind::OllamaNative && !caps.fallbackToOpenAi && !caps.ollamaShowProbed) {
        probeOllamaModelCapabilities(normEp, req.model, req.apiKey, req.cancelFlag);
        caps = EndpointCapCache::instance().get(capKey);
    }
    if (kind == CloudConnectorKind::OllamaNative && caps.fallbackToOpenAi) {
        kind = CloudConnectorKind::GenericOpenAi;
    }

    const std::string lowOrigPath = extractUrlPathLower(normEp);
    const bool explicitOllamaNativeUrl = (lowOrigPath.find("/api/chat") != std::string::npos ||
                                          lowOrigPath.find("/api/generate") != std::string::npos);
    const bool hasImg = (req.jpegImage && !req.jpegImage->empty());

    auto computeTargetUrl = [&]() -> std::string {
        if (kind == CloudConnectorKind::GeminiNative) return buildGeminiNativeUrl(normEp, req.model);
        if (kind == CloudConnectorKind::OllamaNative) return buildOllamaNativeUrl(normEp);
        return normalizeOpenAiChatUrl(normEp);
    };
    std::string targetUrl = computeTargetUrl();
    const std::string bearerTok = (kind == CloudConnectorKind::GeminiNative) ? std::string{} : req.apiKey;
    const std::string extraHdrs = (kind == CloudConnectorKind::GeminiNative && !req.apiKey.empty())
        ? ("x-goog-api-key: " + req.apiKey + "\r\n") : std::string{};

    bool forceOllamaThinkOff = false;
    const char* forceOaiReasoning = nullptr;
    int minOutputTokens = (kind == CloudConnectorKind::OllamaNative && isOllamaMandatoryLowThinkModel(req.model))
        ? std::max(req.maxTokens, 1536) : 0;

    auto shouldSendOllamaThink = [&]() -> bool {
        if (caps.omitReasoningEffort) return false;
        if (forceOllamaThinkOff) return true;
        if (caps.ollamaShowProbed) return caps.ollamaSupportsThinking;
        return isLikelyThinkingModelName(req.model);
    };

    auto buildBody = [&]() -> std::string {
        if (kind == CloudConnectorKind::GeminiNative) {
            return buildGeminiNativePayload(req, caps.omitReasoningEffort, caps.omitMediaResolution,
                                            caps.omitJsonSchema, minOutputTokens).dump();
        }
        if (kind == CloudConnectorKind::OllamaNative) {
            const bool sendThink = shouldSendOllamaThink();
            const char* thinkLvl = (sendThink && isOllamaMandatoryLowThinkModel(req.model)) ? "low" : nullptr;
            return buildOllamaNativePayload(req, false, sendThink, thinkLvl,
                                            caps.omitJsonSchema, caps.omitResponseFormat, minOutputTokens).dump();
        }
        return buildOpenAiCompatiblePayload(req, kind, caps.omitReasoningEffort, caps.omitJsonSchema,
                                            caps.omitResponseFormat, forceOaiReasoning, minOutputTokens).dump();
    };

    const int totalBudgetMs = std::max(1000, req.timeoutMs);
    const uint64_t overallDeadline = platform::monotonicMs() + static_cast<uint64_t>(totalBudgetMs);
    const int maxAttempts = (!isLocal && totalBudgetMs >= 3500) ? 2 : 1;

    std::string bodyStr = buildBody();
    HttpResponse resp;
    bool retriedLocalReset = false;
    bool retriedThinkingBudget = false;

    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        uint64_t now = platform::monotonicMs();
        if (now >= overallDeadline) { resp.error = "Timed out"; resp.statusCode = 0; break; }
        int remMs = static_cast<int>(overallDeadline - now);
        int attemptTimeoutMs = (attempt + 1 < maxAttempts)
            ? std::min(remMs, std::max(5500, (totalBudgetMs * 55) / 100))
            : remMs;

        resp = httpPostJson(targetUrl, bodyStr, bearerTok, attemptTimeoutMs, req.cancelFlag, extraHdrs);

        // Retry once immediately when a pooled loopback keep-alive socket was closed by Ollama/local server.
        if (!retriedLocalReset && isLocalConnectionReset(isLocal, resp) &&
            !(req.cancelFlag && req.cancelFlag->load(std::memory_order_relaxed))) {
            uint64_t nowR = platform::monotonicMs();
            if (nowR + 800 < overallDeadline) {
                retriedLocalReset = true;
                resp = httpPostJson(targetUrl, bodyStr, bearerTok, static_cast<int>(overallDeadline - nowR), req.cancelFlag, extraHdrs);
            }
        }

        // If a non-Ollama OpenAI-only proxy runs on port 11434 and returns 404/405 for /api/chat,
        // fall back cleanly to /v1/chat/completions and cache per endpoint|model.
        if (kind == CloudConnectorKind::OllamaNative && !explicitOllamaNativeUrl &&
            (resp.statusCode == 404 || resp.statusCode == 405) &&
            toLowerAscii(resp.body).find("model") == std::string::npos) {
            uint64_t nowFb = platform::monotonicMs();
            if (nowFb + 500 < overallDeadline) {
                caps.fallbackToOpenAi = true;
                EndpointCapCache::instance().markFallbackToOpenAi(capKey);
                kind = CloudConnectorKind::GenericOpenAi;
                targetUrl = computeTargetUrl();
                bodyStr = buildBody();
                resp = httpPostJson(targetUrl, bodyStr, bearerTok, static_cast<int>(overallDeadline - nowFb), req.cancelFlag, extraHdrs);
            }
        }

        // Detect image rejection by text-only models (400/422/500) so caller can retry with a text-only prompt.
        if (hasImg && isVisionRejectionError(resp.statusCode, resp.body)) {
            EndpointCapCache::instance().markOmitVision(capKey);
            out.visionRejected = true;
            out.error = extractApiErrorMessage(resp.statusCode, resp.body);
            return out;
        }

        // Automatic 400/422 capability downgrade (surgical first, then stepwise), cached per (endpoint|model).
        for (int dg = 0; dg < 3 && (resp.statusCode == 400 || resp.statusCode == 422); ++dg) {
            std::string lowBody = toLowerAscii(resp.body);
            if (hasImg && isVisionRejectionError(resp.statusCode, resp.body)) {
                EndpointCapCache::instance().markOmitVision(capKey);
                out.visionRejected = true;
                out.error = extractApiErrorMessage(resp.statusCode, resp.body);
                return out;
            }
            bool modified = false;
            if (kind == CloudConnectorKind::GeminiNative) {
                if (!caps.omitReasoningEffort && lowBody.find("thinking") != std::string::npos) {
                    caps.omitReasoningEffort = true;
                    EndpointCapCache::instance().markOmitReasoning(capKey);
                    modified = true;
                } else if (!caps.omitMediaResolution &&
                           (lowBody.find("mediaresolution") != std::string::npos || lowBody.find("media_resolution") != std::string::npos)) {
                    caps.omitMediaResolution = true;
                    EndpointCapCache::instance().markOmitMediaResolution(capKey);
                    modified = true;
                } else if (!caps.omitJsonSchema && req.schema != AiJsonSchemaKind::None &&
                           (lowBody.find("schema") != std::string::npos || lowBody.find("propertyordering") != std::string::npos)) {
                    caps.omitJsonSchema = true;
                    EndpointCapCache::instance().markOmitJsonSchema(capKey);
                    modified = true;
                } else if (!caps.omitReasoningEffort) {
                    caps.omitReasoningEffort = true;
                    EndpointCapCache::instance().markOmitReasoning(capKey);
                    modified = true;
                } else if (!caps.omitMediaResolution && hasImg) {
                    caps.omitMediaResolution = true;
                    EndpointCapCache::instance().markOmitMediaResolution(capKey);
                    modified = true;
                } else if (!caps.omitJsonSchema && req.schema != AiJsonSchemaKind::None && req.schema != AiJsonSchemaKind::GenericJson) {
                    caps.omitJsonSchema = true;
                    EndpointCapCache::instance().markOmitJsonSchema(capKey);
                    modified = true;
                }
            } else if (kind == CloudConnectorKind::OllamaNative) {
                if (shouldSendOllamaThink() && lowBody.find("think") != std::string::npos) {
                    caps.omitReasoningEffort = true;
                    EndpointCapCache::instance().markOmitReasoning(capKey);
                    modified = true;
                } else if (!caps.omitJsonSchema && req.schema != AiJsonSchemaKind::None &&
                           req.schema != AiJsonSchemaKind::GenericJson) {
                    caps.omitJsonSchema = true;
                    EndpointCapCache::instance().markOmitJsonSchema(capKey);
                    modified = true;
                } else if (!caps.omitResponseFormat && req.schema != AiJsonSchemaKind::None) {
                    caps.omitResponseFormat = true;
                    EndpointCapCache::instance().markOmitResponseFormat(capKey);
                    modified = true;
                } else if (shouldSendOllamaThink()) {
                    caps.omitReasoningEffort = true;
                    EndpointCapCache::instance().markOmitReasoning(capKey);
                    modified = true;
                }
            } else {
                const bool sentReasoning = !caps.omitReasoningEffort &&
                    ((forceOaiReasoning && forceOaiReasoning[0] != '\0') || !chooseDefaultReasoningEffort(normEp, req.model).empty());
                if (sentReasoning) {
                    caps.omitReasoningEffort = true;
                    forceOaiReasoning = nullptr;
                    EndpointCapCache::instance().markOmitReasoning(capKey);
                    modified = true;
                } else if ((kind == CloudConnectorKind::OpenAiNative ||
                            (kind == CloudConnectorKind::GenericOpenAi && isLocal)) &&
                           !caps.omitJsonSchema &&
                           req.schema != AiJsonSchemaKind::None && req.schema != AiJsonSchemaKind::GenericJson) {
                    caps.omitJsonSchema = true;
                    EndpointCapCache::instance().markOmitJsonSchema(capKey);
                    modified = true;
                } else if (!caps.omitResponseFormat && req.schema != AiJsonSchemaKind::None) {
                    caps.omitResponseFormat = true;
                    EndpointCapCache::instance().markOmitResponseFormat(capKey);
                    modified = true;
                }
            }
            if (!modified) break;
            uint64_t nowDg = platform::monotonicMs();
            if (nowDg >= overallDeadline) break;
            bodyStr = buildBody();
            resp = httpPostJson(targetUrl, bodyStr, bearerTok, static_cast<int>(overallDeadline - nowDg), req.cancelFlag, extraHdrs);
        }

        if (resp.ok()) {
            bool thinkingConsumed = false;
            bool truncated = false;
            std::string finishReason;
            bool parsed = false;
            if (kind == CloudConnectorKind::GeminiNative) {
                parsed = parseGeminiNativeResponse(resp.body, out.assistantText, out.usageSummary, out.error,
                                                   &thinkingConsumed, &truncated, &finishReason);
            } else if (kind == CloudConnectorKind::OllamaNative) {
                parsed = parseOllamaNativeResponse(resp.body, out.assistantText, out.usageSummary, out.error,
                                                   &thinkingConsumed, &truncated, &finishReason);
            } else {
                parsed = parseOpenAiChatResponse(resp.body, out.assistantText, out.usageSummary, out.error,
                                                 &thinkingConsumed, &truncated, &finishReason);
            }
            // If a thinking model exhausted max_tokens/num_predict on hidden reasoning and returned empty content,
            // retry once with thinking disabled (or larger output budget if thinking cannot be turned off).
            if (!parsed && thinkingConsumed && !retriedThinkingBudget &&
                !(req.cancelFlag && req.cancelFlag->load(std::memory_order_relaxed))) {
                uint64_t nowTk = platform::monotonicMs();
                if (nowTk + 1500 < overallDeadline) {
                    retriedThinkingBudget = true;
                    if (kind == CloudConnectorKind::GeminiNative) {
                        minOutputTokens = std::max(req.maxTokens * 2, 4096);
                    } else if (kind == CloudConnectorKind::OllamaNative) {
                        if (!shouldSendOllamaThink() && !caps.omitReasoningEffort) {
                            forceOllamaThinkOff = true;
                        } else {
                            minOutputTokens = std::max(req.maxTokens * 2, 3072);
                        }
                    } else {
                        if (!caps.omitReasoningEffort && (!forceOaiReasoning || forceOaiReasoning[0] == '\0')) {
                            forceOaiReasoning = "none";
                        } else {
                            minOutputTokens = std::max(req.maxTokens * 2, 4096);
                        }
                    }
                    bodyStr = buildBody();
                    --attempt; // Re-run attempt with updated thinking settings
                    continue;
                }
            }
            out.ok = parsed;
            out.truncated = truncated;
            out.finishReason = std::move(finishReason);
            return out;
        }

        if (attempt + 1 < maxAttempts && isTransientFailure(resp, req.cancelFlag)) {
            uint64_t nowAfter = platform::monotonicMs();
            if (nowAfter + 2500 < overallDeadline) {
                logInfo("AI transient failure (" +
                        (resp.statusCode > 0 ? ("HTTP " + std::to_string(resp.statusCode)) : resp.error) +
                        "); retrying once...");
                if (!sleepInterruptibleMs(280, req.cancelFlag)) {
                    resp.error = "Cancelled";
                    resp.statusCode = 0;
                    break;
                }
                continue;
            }
        }
        break;
    }

    if (!resp.ok()) {
        if (hasImg && isVisionRejectionError(resp.statusCode, resp.body)) {
            EndpointCapCache::instance().markOmitVision(capKey);
            out.visionRejected = true;
        }
        out.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
        return out;
    }

    return out;
}

void ThinkTagStreamFilter::feed(const std::string& in, const std::function<void(const std::string&)>& emit) {
    if (in.empty()) return;
    static constexpr const char kOpenTag[] = "<think>";
    static constexpr size_t kOpenLen = 7;
    static constexpr const char kCloseTag[] = "</think>";
    static constexpr size_t kCloseLen = 8;

    std::string buf = pending_ + in;
    pending_.clear();

    std::string out;
    out.reserve(buf.size());
    size_t i = 0;
    while (i < buf.size()) {
        if (inThink_) {
            size_t closePos = buf.find(kCloseTag, i);
            if (closePos != std::string::npos) {
                i = closePos + kCloseLen;
                inThink_ = false;
                skipLeadingWs_ = true;
                continue;
            }
            // Keep at most the longest suffix matching a prefix of "</think>"
            const size_t maxKeep = std::min(kCloseLen - 1, buf.size() - i);
            for (size_t k = maxKeep; k > 0; --k) {
                if (std::memcmp(buf.data() + buf.size() - k, kCloseTag, k) == 0) {
                    pending_.assign(buf.data() + buf.size() - k, k);
                    break;
                }
            }
            break;
        }

        size_t ltPos = buf.find('<', i);
        if (ltPos == std::string::npos) {
            out.append(buf, i, buf.size() - i);
            break;
        }
        if (ltPos > i) out.append(buf, i, ltPos - i);
        const size_t rem = buf.size() - ltPos;
        if (rem >= kOpenLen) {
            if (std::memcmp(buf.data() + ltPos, kOpenTag, kOpenLen) == 0) {
                inThink_ = true;
                i = ltPos + kOpenLen;
            } else {
                out.push_back('<');
                i = ltPos + 1;
            }
        } else {
            if (std::memcmp(buf.data() + ltPos, kOpenTag, rem) == 0) {
                pending_.assign(buf.data() + ltPos, rem);
                break;
            }
            out.push_back('<');
            i = ltPos + 1;
        }
    }

    if (skipLeadingWs_ && !out.empty()) {
        size_t firstNonWs = 0;
        while (firstNonWs < out.size() &&
               (out[firstNonWs] == ' ' || out[firstNonWs] == '\t' ||
                out[firstNonWs] == '\r' || out[firstNonWs] == '\n')) {
            ++firstNonWs;
        }
        if (firstNonWs > 0) out.erase(0, firstNonWs);
        if (!out.empty()) skipLeadingWs_ = false;
    }

    if (!out.empty() && emit) emit(out);
}

void ThinkTagStreamFilter::flush(const std::function<void(const std::string&)>& emit) {
    if (!inThink_ && !pending_.empty()) {
        skipLeadingWs_ = false;
        std::string tail = std::move(pending_);
        pending_.clear();
        if (emit) emit(tail);
    } else {
        pending_.clear();
    }
}

SseDeltaExtractor::SseDeltaExtractor(CloudConnectorKind kind) : kind_(kind) {}

void SseDeltaExtractor::processLine(const std::string& rawLine,
                                    const std::function<void(const std::string&)>& onText) {
    if (done_) return;
    std::string line = rawLine;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == ':') return;

    // Native Ollama /api/chat streams NDJSON (one JSON object per line, no "data:" prefix).
    if (kind_ == CloudConnectorKind::OllamaNative && line.rfind("data:", 0) != 0) {
        std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed.front() != '{') return;
        JsonValue chunk;
        if (!JsonValue::parse(trimmed, chunk) || !chunk.isObject()) return;
        sawSseData_ = true;
        rawFallback_.clear();
        if (chunk.has("error") && chunk.get("error").isString() && !chunk.get("error").asString().empty()) {
            streamError_ = sanitizeErrorSnippet(chunk.get("error").asString());
            done_ = true;
            return;
        }
        int inTok = chunk.get("prompt_eval_count").asInt(0);
        int outTok = chunk.get("eval_count").asInt(0);
        if (inTok > 0 || outTok > 0) {
            usageSummary_ = "in=" + std::to_string(inTok) + " out=" + std::to_string(outTok);
        }
        if (chunk.has("message") && chunk.get("message").isObject()) {
            const std::string& delta = chunk.get("message").get("content").asString();
            if (!delta.empty()) thinkFilter_.feed(delta, onText);
        }
        if (chunk.get("done").asBool(false)) done_ = true;
        return;
    }

    if (line.rfind("data:", 0) != 0) return;

    sawSseData_ = true;
    rawFallback_.clear();
    size_t pos = 5;
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
    std::string payload = line.substr(pos);
    if (payload.empty()) return;
    if (payload == "[DONE]") { done_ = true; return; }

    JsonValue chunk;
    if (!JsonValue::parse(payload, chunk) || !chunk.isObject()) return;

    if (kind_ == CloudConnectorKind::GeminiNative) {
        if (chunk.has("usageMetadata") && chunk.get("usageMetadata").isObject()) {
            const auto& um = chunk.get("usageMetadata");
            int inTok = um.get("promptTokenCount").asInt(0);
            int outTok = um.get("candidatesTokenCount").asInt(0);
            if (inTok > 0 || outTok > 0) {
                usageSummary_ = "in=" + std::to_string(inTok) + " out=" + std::to_string(outTok);
            }
        }
        const auto& cands = chunk.get("candidates");
        if (cands.isArray() && !cands.asArray().empty()) {
            const auto& parts = cands.asArray()[0].get("content").get("parts");
            if (parts.isArray()) {
                std::string delta;
                for (const auto& p : parts.asArray()) {
                    if (!p.isObject() || p.get("thought").asBool(false)) continue;
                    const std::string& t = p.get("text").asString();
                    if (!t.empty()) delta += t;
                }
                if (!delta.empty()) thinkFilter_.feed(delta, onText);
            }
        }
        return;
    }

    if (chunk.has("usage") && chunk.get("usage").isObject()) {
        const auto& u = chunk.get("usage");
        int inTok = u.get("prompt_tokens").asInt(0);
        int outTok = u.get("completion_tokens").asInt(0);
        if (inTok > 0 || outTok > 0) {
            usageSummary_ = "in=" + std::to_string(inTok) + " out=" + std::to_string(outTok);
        }
    }
    const auto& choices = chunk.get("choices");
    if (!choices.isArray() || choices.asArray().empty()) return;
    const auto& ch0 = choices.asArray()[0];
    std::string delta;
    if (ch0.has("delta") && ch0.get("delta").isObject()) {
        delta = ch0.get("delta").get("content").asString();
    } else if (ch0.has("message") && ch0.get("message").isObject()) {
        delta = ch0.get("message").get("content").asString();
    }
    if (!delta.empty()) thinkFilter_.feed(delta, onText);
}

void SseDeltaExtractor::feed(const char* data, size_t len,
                             const std::function<void(const std::string&)>& onText) {
    if (!data || len == 0 || done_) return;
    if (!sawSseData_ && rawFallback_.size() < 262144) {
        rawFallback_.append(data, std::min<size_t>(len, 262144 - rawFallback_.size()));
    }
    lineBuf_.append(data, len);
    size_t start = 0;
    while (true) {
        size_t nl = lineBuf_.find('\n', start);
        if (nl == std::string::npos) break;
        processLine(lineBuf_.substr(start, nl - start), onText);
        start = nl + 1;
        if (done_) break;
    }
    if (start > 0) lineBuf_.erase(0, start);
}

void SseDeltaExtractor::finish(const std::function<void(const std::string&)>& onText) {
    if (!lineBuf_.empty() && !done_) {
        processLine(lineBuf_, onText);
        lineBuf_.clear();
    }
    if (!sawSseData_ && !rawFallback_.empty()) {
        std::string fullText, usage, err;
        bool ok = false;
        if (kind_ == CloudConnectorKind::GeminiNative) {
            ok = parseGeminiNativeResponse(rawFallback_, fullText, usage, err);
        } else if (kind_ == CloudConnectorKind::OllamaNative) {
            ok = parseOllamaNativeResponse(rawFallback_, fullText, usage, err);
        } else {
            ok = parseOpenAiChatResponse(rawFallback_, fullText, usage, err);
        }
        if (ok) {
            if (!usage.empty()) usageSummary_ = usage;
            thinkFilter_.feed(fullText, onText);
        }
    }
    thinkFilter_.flush(onText);
}

ChatCallResponse executeChatCompletionStream(const ChatCallRequest& req,
                                             const std::function<void(const std::string&)>& onDelta) {
    ChatCallResponse out;
    const std::string normEp = normalizeEndpointUrl(req.endpoint);
    if (normEp.empty()) {
        out.error = "Endpoint URL is empty";
        return out;
    }

    CloudConnectorKind kind = detectCloudConnector(normEp);
    const bool isLocal = isLocalEndpointUrl(normEp);
    const std::string capKey = makeCapKey(normEp, req.model);
    EndpointCapFlags caps = EndpointCapCache::instance().get(capKey);

    if (kind == CloudConnectorKind::OllamaNative && !caps.fallbackToOpenAi && !caps.ollamaShowProbed) {
        probeOllamaModelCapabilities(normEp, req.model, req.apiKey, req.cancelFlag);
        caps = EndpointCapCache::instance().get(capKey);
    }
    if (kind == CloudConnectorKind::OllamaNative && caps.fallbackToOpenAi) {
        kind = CloudConnectorKind::GenericOpenAi;
    }

    const std::string lowOrigPath = extractUrlPathLower(normEp);
    const bool explicitOllamaNativeUrl = (lowOrigPath.find("/api/chat") != std::string::npos ||
                                          lowOrigPath.find("/api/generate") != std::string::npos);
    const bool hasImg = (req.jpegImage && !req.jpegImage->empty());

    auto computeTargetUrl = [&]() -> std::string {
        if (kind == CloudConnectorKind::GeminiNative) return buildGeminiNativeStreamUrl(normEp, req.model);
        if (kind == CloudConnectorKind::OllamaNative) return buildOllamaNativeUrl(normEp);
        return normalizeOpenAiChatUrl(normEp);
    };
    std::string targetUrl = computeTargetUrl();
    const std::string bearerTok = (kind == CloudConnectorKind::GeminiNative) ? std::string{} : req.apiKey;
    const std::string extraHdrs = (kind == CloudConnectorKind::GeminiNative && !req.apiKey.empty())
        ? ("x-goog-api-key: " + req.apiKey + "\r\n") : std::string{};

    auto shouldSendOllamaThink = [&]() -> bool {
        if (caps.omitReasoningEffort) return false;
        if (caps.ollamaShowProbed) return caps.ollamaSupportsThinking;
        return isLikelyThinkingModelName(req.model);
    };

    auto buildBody = [&]() -> std::string {
        if (kind == CloudConnectorKind::GeminiNative) {
            return buildGeminiNativePayload(req, caps.omitReasoningEffort, caps.omitMediaResolution, true).dump();
        }
        if (kind == CloudConnectorKind::OllamaNative) {
            const bool sendThink = shouldSendOllamaThink();
            const char* thinkLvl = (sendThink && isOllamaMandatoryLowThinkModel(req.model)) ? "low" : nullptr;
            const int minTok = (sendThink && thinkLvl) ? std::max(req.maxTokens, 2048) : 0;
            return buildOllamaNativePayload(req, true, sendThink, thinkLvl, true, true, minTok).dump();
        }
        JsonValue payload = buildOpenAiCompatiblePayload(req, kind, caps.omitReasoningEffort, true, true);
        payload["stream"] = true;
        return payload.dump();
    };

    const int budgetMs = std::max(2000, req.timeoutMs);
    std::string bodyStr = buildBody();
    bool emittedAny = false;
    std::string accumulated;
    std::string usageSummary;
    std::string streamErr;
    HttpResponse resp;

    auto runOnce = [&]() {
        accumulated.clear();
        streamErr.clear();
        emittedAny = false;
        SseDeltaExtractor extractor(kind);
        auto emitChunk = [&](const std::string& delta) {
            if (delta.empty()) return;
            emittedAny = true;
            accumulated += delta;
            if (onDelta) onDelta(delta);
        };
        resp = httpPostJsonStream(targetUrl, bodyStr, bearerTok, budgetMs,
                                  [&](const char* data, size_t len) -> bool {
                                      if (req.cancelFlag && req.cancelFlag->load(std::memory_order_relaxed)) return false;
                                      extractor.feed(data, len, emitChunk);
                                      return true;
                                  },
                                  req.cancelFlag, extraHdrs);
        if (resp.ok()) {
            extractor.finish(emitChunk);
            usageSummary = extractor.usageSummary();
            streamErr = extractor.streamError();
        }
    };

    runOnce();

    // Retry once immediately on stale local keep-alive socket reset before any chunks emitted.
    if (!emittedAny && isLocalConnectionReset(isLocal, resp) &&
        !(req.cancelFlag && req.cancelFlag->load(std::memory_order_relaxed))) {
        runOnce();
    }

    // Non-Ollama OpenAI-only proxy on port 11434 -> fall back cleanly to /v1/chat/completions.
    if (!emittedAny && kind == CloudConnectorKind::OllamaNative && !explicitOllamaNativeUrl &&
        (resp.statusCode == 404 || resp.statusCode == 405) &&
        toLowerAscii(resp.body).find("model") == std::string::npos) {
        caps.fallbackToOpenAi = true;
        EndpointCapCache::instance().markFallbackToOpenAi(capKey);
        kind = CloudConnectorKind::GenericOpenAi;
        targetUrl = computeTargetUrl();
        bodyStr = buildBody();
        runOnce();
    }

    // Detect image rejection by text-only models (400/422/500 or mid-stream Ollama NDJSON error).
    if (!emittedAny && hasImg &&
        (isVisionRejectionError(resp.statusCode, resp.body) ||
         (!streamErr.empty() && isVisionRejectionError(500, streamErr)))) {
        EndpointCapCache::instance().markOmitVision(capKey);
        out.visionRejected = true;
        out.error = !streamErr.empty() ? streamErr : extractApiErrorMessage(resp.statusCode, resp.body);
        return out;
    }

    // Automatic 400/422 capability downgrade before any streamed bytes have been emitted
    for (int dg = 0; dg < 3 && !emittedAny && (resp.statusCode == 400 || resp.statusCode == 422); ++dg) {
        std::string lowBody = toLowerAscii(resp.body);
        if (hasImg && isVisionRejectionError(resp.statusCode, resp.body)) {
            EndpointCapCache::instance().markOmitVision(capKey);
            out.visionRejected = true;
            out.error = extractApiErrorMessage(resp.statusCode, resp.body);
            return out;
        }
        bool modified = false;
        if (kind == CloudConnectorKind::GeminiNative) {
            if (!caps.omitReasoningEffort && lowBody.find("thinking") != std::string::npos) {
                caps.omitReasoningEffort = true;
                EndpointCapCache::instance().markOmitReasoning(capKey);
                modified = true;
            } else if (!caps.omitMediaResolution &&
                       (lowBody.find("mediaresolution") != std::string::npos || lowBody.find("media_resolution") != std::string::npos)) {
                caps.omitMediaResolution = true;
                EndpointCapCache::instance().markOmitMediaResolution(capKey);
                modified = true;
            } else if (!caps.omitReasoningEffort) {
                caps.omitReasoningEffort = true;
                EndpointCapCache::instance().markOmitReasoning(capKey);
                modified = true;
            } else if (!caps.omitMediaResolution && hasImg) {
                caps.omitMediaResolution = true;
                EndpointCapCache::instance().markOmitMediaResolution(capKey);
                modified = true;
            }
        } else if (kind == CloudConnectorKind::OllamaNative) {
            if (shouldSendOllamaThink()) {
                caps.omitReasoningEffort = true;
                EndpointCapCache::instance().markOmitReasoning(capKey);
                modified = true;
            }
        } else {
            if (!caps.omitReasoningEffort && !chooseDefaultReasoningEffort(normEp, req.model).empty()) {
                caps.omitReasoningEffort = true;
                EndpointCapCache::instance().markOmitReasoning(capKey);
                modified = true;
            } else if (lowBody.find("stream") != std::string::npos) {
                // Server explicitly rejected streaming -> fall back cleanly to non-streaming call
                ChatCallResponse fb = executeChatCompletion(req);
                if (fb.ok) {
                    std::string clean = stripThinkBlocks(fb.assistantText);
                    if (!clean.empty() && onDelta) onDelta(clean);
                    fb.assistantText = std::move(clean);
                }
                return fb;
            }
        }
        if (!modified) break;
        bodyStr = buildBody();
        runOnce();
    }

    if (!resp.ok()) {
        if (emittedAny && resp.error.empty()) {
            out.ok = true;
            out.assistantText = std::move(accumulated);
            out.usageSummary = std::move(usageSummary);
            return out;
        }
        if (!emittedAny && hasImg && isVisionRejectionError(resp.statusCode, resp.body)) {
            EndpointCapCache::instance().markOmitVision(capKey);
            out.visionRejected = true;
        }
        out.assistantText = std::move(accumulated);
        out.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
        return out;
    }

    if (!streamErr.empty() && !emittedAny) {
        out.error = std::move(streamErr);
        return out;
    }

    out.ok = true;
    out.assistantText = std::move(accumulated);
    out.usageSummary = std::move(usageSummary);
    return out;
}

bool callChatCompletion(const std::string& endpoint,
                        const std::string& model,
                        const std::string& apiKey,
                        const std::string& systemPrompt,
                        const std::string& userText,
                        const std::vector<uint8_t>* jpegImage,
                        int maxTokens,
                        int timeoutMs,
                        const std::atomic<bool>* cancelFlag,
                        std::string& outAssistantText,
                        std::string& outError,
                        bool requireJson,
                        const char* imageDetail,
                        AiJsonSchemaKind schema,
                        std::string* outUsageSummary,
                        bool* outVisionRejected,
                        bool* outTruncated,
                        std::string* outFinishReason) {
    if (outVisionRejected) *outVisionRejected = false;
    if (outTruncated) *outTruncated = false;
    if (outFinishReason) outFinishReason->clear();
    ChatCallRequest req;
    req.endpoint = endpoint;
    req.model = model;
    req.apiKey = apiKey;
    req.systemPrompt = systemPrompt;
    req.userText = userText;
    req.jpegImage = jpegImage;
    req.maxTokens = maxTokens;
    req.timeoutMs = timeoutMs;
    req.cancelFlag = cancelFlag;
    req.schema = requireJson ? schema : AiJsonSchemaKind::None;
    req.imageDetail = imageDetail;

    ChatCallResponse res = executeChatCompletion(req);
    if (outUsageSummary) *outUsageSummary = std::move(res.usageSummary);
    if (outVisionRejected) *outVisionRejected = res.visionRejected;
    if (outTruncated) *outTruncated = res.truncated;
    if (outFinishReason) *outFinishReason = std::move(res.finishReason);
    if (!res.ok) {
        outError = std::move(res.error);
        return false;
    }
    outAssistantText = std::move(res.assistantText);
    return true;
}

} // namespace ai_detail
} // namespace hoverdict
