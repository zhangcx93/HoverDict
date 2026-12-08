#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"

#include <windows.h>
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

private:
    std::mutex mu_;
    std::unordered_map<std::string, EndpointCapFlags> map_;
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

std::string extractUrlOrigin(const std::string& endpoint) {
    std::string s = trimAscii(endpoint);
    size_t schemePos = s.find("://");
    if (schemePos == std::string::npos) return {};
    size_t pathPos = s.find('/', schemePos + 3);
    return (pathPos == std::string::npos) ? s : s.substr(0, pathPos);
}

bool isLocalEndpointUrl(const std::string& endpoint) {
    std::string host = extractUrlHostLower(endpoint);
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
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
    const uint64_t endTick = GetTickCount64() + static_cast<uint64_t>(std::max(0, ms));
    while (GetTickCount64() < endTick) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
        uint64_t rem = endTick - GetTickCount64();
        Sleep(static_cast<DWORD>(std::min<uint64_t>(20, rem)));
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

struct SchemaFieldSpec {
    const char* name;
    bool isBool; // false = string, true = boolean
};

struct SchemaSpec {
    const char* name;
    const SchemaFieldSpec* fields;
    size_t count;
};

const SchemaSpec* getSchemaSpec(ai_detail::AiJsonSchemaKind kind) {
    static constexpr SchemaFieldSpec kHoverFields[] = {
        { "word", false },
        { "phonetic", false },
        { "lemma", false },
        { "dict_def", false },
        { "context_meaning", false },
        { "in_sentence", true },
        { "sentence", false },
        { "translation", false },
        { "highlight_in_translation", false }
    };
    static constexpr SchemaFieldSpec kStage1Fields[] = {
        { "word", false },
        { "phonetic", false },
        { "lemma", false },
        { "dict_def", false },
        { "context_meaning", false },
        { "in_sentence", true },
        { "sentence", false }
    };
    static constexpr SchemaFieldSpec kWordFields[] = {
        { "word", false },
        { "phonetic", false },
        { "lemma", false },
        { "dict_def", false },
        { "context_meaning", false },
        { "sentence", false },
        { "translation", false },
        { "highlight_in_translation", false }
    };
    static constexpr SchemaFieldSpec kSentFields[] = {
        { "translation", false },
        { "context_meaning", false }
    };
    static constexpr SchemaFieldSpec kPingFields[] = {
        { "ok", true }
    };
    static constexpr SchemaSpec kHover{ "hover_explain", kHoverFields, std::size(kHoverFields) };
    static constexpr SchemaSpec kStage1{ "vision_stage1", kStage1Fields, std::size(kStage1Fields) };
    static constexpr SchemaSpec kWord{ "word_explain", kWordFields, std::size(kWordFields) };
    static constexpr SchemaSpec kSent{ "sentence_translate", kSentFields, std::size(kSentFields) };
    static constexpr SchemaSpec kPing{ "ping_reply", kPingFields, std::size(kPingFields) };

    switch (kind) {
        case ai_detail::AiJsonSchemaKind::HoverExplain:      return &kHover;
        case ai_detail::AiJsonSchemaKind::VisionStage1:      return &kStage1;
        case ai_detail::AiJsonSchemaKind::WordExplain:       return &kWord;
        case ai_detail::AiJsonSchemaKind::SentenceTranslate: return &kSent;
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
        f["type"] = spec->fields[i].isBool ? "BOOLEAN" : "STRING";
        props[spec->fields[i].name] = std::move(f);
        req.push_back(spec->fields[i].name);
        order.push_back(spec->fields[i].name);
    }
    schema["properties"] = std::move(props);
    schema["required"] = std::move(req);
    schema["propertyOrdering"] = std::move(order);
    return schema;
}

JsonValue buildOpenAiJsonSchemaResponseFormat(ai_detail::AiJsonSchemaKind kind) {
    const SchemaSpec* spec = getSchemaSpec(kind);
    if (!spec) return JsonValue();

    JsonValue schema = JsonValue::object();
    schema["type"] = "object";
    schema["additionalProperties"] = false;
    JsonValue props = JsonValue::object();
    JsonValue req = JsonValue::array();
    for (size_t i = 0; i < spec->count; ++i) {
        JsonValue f = JsonValue::object();
        f["type"] = spec->fields[i].isBool ? "boolean" : "string";
        props[spec->fields[i].name] = std::move(f);
        req.push_back(spec->fields[i].name);
    }
    schema["properties"] = std::move(props);
    schema["required"] = std::move(req);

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

namespace ai_detail {

CloudConnectorKind detectCloudConnector(const std::string& endpoint) {
    const std::string host = extractUrlHostLower(endpoint);
    if (host == "generativelanguage.googleapis.com") return CloudConnectorKind::GeminiNative;
    if (host == "api.openai.com") return CloudConnectorKind::OpenAiNative;
    if (host == "api.deepseek.com") return CloudConnectorKind::DeepSeek;
    return CloudConnectorKind::GenericOpenAi;
}

const char* cloudConnectorDisplayTag(CloudConnectorKind kind) {
    switch (kind) {
        case CloudConnectorKind::GeminiNative: return "Gemini";
        case CloudConnectorKind::OpenAiNative: return "OpenAI";
        case CloudConnectorKind::DeepSeek:     return "DeepSeek";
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
                                   bool omitSchema) {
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
    genCfg["temperature"] = (req.schema == AiJsonSchemaKind::None) ? 0.3 : 0.1;
    genCfg["maxOutputTokens"] = req.maxTokens;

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
                                       bool omitResponseFormat) {
    const std::string lowMd = toLowerAscii(trimAscii(req.model));
    const bool isDeepSeek = (kind == CloudConnectorKind::DeepSeek);
    const bool isDeepSeekReasoner = isDeepSeek && (lowMd.find("reasoner") != std::string::npos || lowMd.find("r1") != std::string::npos);
    const bool isOaiReasoning = (kind == CloudConnectorKind::OpenAiNative) && isOpenAiReasoningModel(lowMd);

    JsonValue payload = JsonValue::object();
    payload["model"] = req.model;

    if (isOaiReasoning) {
        // OpenAI GPT-5 / o-series expect max_completion_tokens and default temperature.
        payload["max_completion_tokens"] = req.maxTokens;
    } else if (isDeepSeekReasoner) {
        payload["max_tokens"] = std::max(req.maxTokens, 1024);
    } else {
        payload["temperature"] = (req.schema == AiJsonSchemaKind::None) ? 0.3 : 0.1;
        payload["max_tokens"] = req.maxTokens;
    }

    if (!omitReasoning) {
        std::string effort = chooseDefaultReasoningEffort(req.endpoint, req.model);
        if (!effort.empty()) payload["reasoning_effort"] = effort;
    }

    if (req.schema != AiJsonSchemaKind::None && !omitResponseFormat) {
        if (kind == CloudConnectorKind::OpenAiNative && !omitJsonSchema &&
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

bool parseGeminiNativeResponse(const std::string& body,
                               std::string& outText,
                               std::string& outUsage,
                               std::string& outErr) {
    outText.clear();
    outUsage.clear();
    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) {
        outErr = "Invalid JSON response from Gemini API";
        return false;
    }

    if (root.has("usageMetadata") && root.get("usageMetadata").isObject()) {
        const auto& um = root.get("usageMetadata");
        int inTok = um.get("promptTokenCount").asInt(0);
        int outTok = um.get("candidatesTokenCount").asInt(0);
        int cachedTok = um.get("cachedContentTokenCount").asInt(0);
        int imgTok = 0;
        if (um.has("promptTokensDetails") && um.get("promptTokensDetails").isArray()) {
            for (const auto& d : um.get("promptTokensDetails").asArray()) {
                if (d.isObject() && d.get("modality").asString() == "IMAGE") {
                    imgTok += d.get("tokenCount").asInt(0);
                }
            }
        }
        if (inTok > 0 || outTok > 0) {
            outUsage = "in=" + std::to_string(inTok);
            if (imgTok > 0) outUsage += "(img=" + std::to_string(imgTok) + ")";
            outUsage += " out=" + std::to_string(outTok);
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

    const auto& parts = cands.asArray()[0].get("content").get("parts");
    if (parts.isArray()) {
        for (const auto& p : parts.asArray()) {
            if (!p.isObject()) continue;
            if (p.get("thought").asBool(false)) continue; // Skip internal thinking traces if emitted
            const std::string& t = p.get("text").asString();
            if (!t.empty()) outText += t;
        }
    }
    if (outText.empty()) {
        std::string finish = cands.asArray()[0].get("finishReason").asString();
        outErr = finish.empty() ? "Empty content from Gemini" : ("Empty content from Gemini (" + finish + ")");
        return false;
    }
    return true;
}

bool parseOpenAiChatResponse(const std::string& body,
                             std::string& outText,
                             std::string& outUsage,
                             std::string& outErr) {
    outText.clear();
    outUsage.clear();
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
    outText = choices.asArray()[0].get("message").get("content").asString();
    if (outText.empty()) {
        outErr = "Empty content from model";
        return false;
    }
    return true;
}

ChatCallResponse executeChatCompletion(const ChatCallRequest& req) {
    ChatCallResponse out;
    const CloudConnectorKind kind = detectCloudConnector(req.endpoint);
    const bool isLocal = isLocalEndpointUrl(req.endpoint);
    const std::string capKey = req.endpoint + "|" + req.model;
    EndpointCapFlags caps = EndpointCapCache::instance().get(capKey);

    const std::string targetUrl = (kind == CloudConnectorKind::GeminiNative)
        ? buildGeminiNativeUrl(req.endpoint, req.model)
        : req.endpoint;
    const std::string bearerTok = (kind == CloudConnectorKind::GeminiNative) ? std::string{} : req.apiKey;
    const std::string extraHdrs = (kind == CloudConnectorKind::GeminiNative && !req.apiKey.empty())
        ? ("x-goog-api-key: " + req.apiKey + "\r\n") : std::string{};

    auto buildBody = [&]() -> std::string {
        if (kind == CloudConnectorKind::GeminiNative) {
            return buildGeminiNativePayload(req, caps.omitReasoningEffort, caps.omitMediaResolution, caps.omitJsonSchema).dump();
        }
        return buildOpenAiCompatiblePayload(req, kind, caps.omitReasoningEffort, caps.omitJsonSchema, caps.omitResponseFormat).dump();
    };

    const int totalBudgetMs = std::max(1000, req.timeoutMs);
    const uint64_t overallDeadline = GetTickCount64() + static_cast<uint64_t>(totalBudgetMs);
    const int maxAttempts = (!isLocal && totalBudgetMs >= 3500) ? 2 : 1;

    std::string bodyStr = buildBody();
    HttpResponse resp;

    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        uint64_t now = GetTickCount64();
        if (now >= overallDeadline) { resp.error = "Timed out"; resp.statusCode = 0; break; }
        int remMs = static_cast<int>(overallDeadline - now);
        int attemptTimeoutMs = (attempt + 1 < maxAttempts)
            ? std::min(remMs, std::max(5500, (totalBudgetMs * 55) / 100))
            : remMs;

        resp = httpPostJson(targetUrl, bodyStr, bearerTok, attemptTimeoutMs, req.cancelFlag, extraHdrs);

        // Automatic 400/422 capability downgrade (surgical first, then stepwise), cached per (endpoint|model).
        for (int dg = 0; dg < 3 && (resp.statusCode == 400 || resp.statusCode == 422); ++dg) {
            std::string lowBody = toLowerAscii(resp.body);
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
                } else if (!caps.omitMediaResolution && req.jpegImage && !req.jpegImage->empty()) {
                    caps.omitMediaResolution = true;
                    EndpointCapCache::instance().markOmitMediaResolution(capKey);
                    modified = true;
                } else if (!caps.omitJsonSchema && req.schema != AiJsonSchemaKind::None && req.schema != AiJsonSchemaKind::GenericJson) {
                    caps.omitJsonSchema = true;
                    EndpointCapCache::instance().markOmitJsonSchema(capKey);
                    modified = true;
                }
            } else {
                if (!caps.omitReasoningEffort && !chooseDefaultReasoningEffort(req.endpoint, req.model).empty()) {
                    caps.omitReasoningEffort = true;
                    EndpointCapCache::instance().markOmitReasoning(capKey);
                    modified = true;
                } else if (kind == CloudConnectorKind::OpenAiNative && !caps.omitJsonSchema &&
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
            uint64_t nowDg = GetTickCount64();
            if (nowDg >= overallDeadline) break;
            bodyStr = buildBody();
            resp = httpPostJson(targetUrl, bodyStr, bearerTok, static_cast<int>(overallDeadline - nowDg), req.cancelFlag, extraHdrs);
        }

        if (resp.ok()) break;
        if (attempt + 1 < maxAttempts && isTransientFailure(resp, req.cancelFlag)) {
            uint64_t nowAfter = GetTickCount64();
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
        out.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
        return out;
    }

    bool parsed = (kind == CloudConnectorKind::GeminiNative)
        ? parseGeminiNativeResponse(resp.body, out.assistantText, out.usageSummary, out.error)
        : parseOpenAiChatResponse(resp.body, out.assistantText, out.usageSummary, out.error);
    out.ok = parsed;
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
        bool ok = (kind_ == CloudConnectorKind::GeminiNative)
            ? parseGeminiNativeResponse(rawFallback_, fullText, usage, err)
            : parseOpenAiChatResponse(rawFallback_, fullText, usage, err);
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
    const CloudConnectorKind kind = detectCloudConnector(req.endpoint);
    const std::string capKey = req.endpoint + "|" + req.model;
    EndpointCapFlags caps = EndpointCapCache::instance().get(capKey);

    const std::string targetUrl = (kind == CloudConnectorKind::GeminiNative)
        ? buildGeminiNativeStreamUrl(req.endpoint, req.model)
        : req.endpoint;
    const std::string bearerTok = (kind == CloudConnectorKind::GeminiNative) ? std::string{} : req.apiKey;
    const std::string extraHdrs = (kind == CloudConnectorKind::GeminiNative && !req.apiKey.empty())
        ? ("x-goog-api-key: " + req.apiKey + "\r\n") : std::string{};

    auto buildBody = [&]() -> std::string {
        if (kind == CloudConnectorKind::GeminiNative) {
            return buildGeminiNativePayload(req, caps.omitReasoningEffort, caps.omitMediaResolution, true).dump();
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
    HttpResponse resp;

    auto runOnce = [&]() {
        accumulated.clear();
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
        }
    };

    runOnce();

    // Automatic 400/422 capability downgrade before any streamed bytes have been emitted
    for (int dg = 0; dg < 3 && !emittedAny && (resp.statusCode == 400 || resp.statusCode == 422); ++dg) {
        std::string lowBody = toLowerAscii(resp.body);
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
            } else if (!caps.omitMediaResolution && req.jpegImage && !req.jpegImage->empty()) {
                caps.omitMediaResolution = true;
                EndpointCapCache::instance().markOmitMediaResolution(capKey);
                modified = true;
            }
        } else {
            if (!caps.omitReasoningEffort && !chooseDefaultReasoningEffort(req.endpoint, req.model).empty()) {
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
        out.assistantText = std::move(accumulated);
        out.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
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
                        std::string* outUsageSummary) {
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
    if (!res.ok) {
        outError = std::move(res.error);
        return false;
    }
    outAssistantText = std::move(res.assistantText);
    return true;
}

} // namespace ai_detail
} // namespace hoverdict
