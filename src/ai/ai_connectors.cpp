#include "ai/ai_internal.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

using namespace ai_detail;

double defaultTemperatureForSchema(AiJsonSchemaKind schema, bool hasAudio = false) {
    if (hasAudio) return 0.0;
    return (schema == AiJsonSchemaKind::None ||
            schema == AiJsonSchemaKind::CaptionLiveDelta ||
            schema == AiJsonSchemaKind::CaptionLocalLines) ? 0.1 : 0.0;
}

enum class SchemaFieldType {
    String = 0, Boolean = 1, AlignmentArray = 2, CaptionOpEnum = 3,
    CaptionLinesArray = 4, CaptionLocalLinesArray = 5
};
struct SchemaFieldSpec { const char* name; SchemaFieldType type; };
struct SchemaSpec { const char* name; const SchemaFieldSpec* fields; size_t count; };

const SchemaSpec* getSchemaSpec(AiJsonSchemaKind kind) {
    static constexpr SchemaFieldSpec kHoverFields[] = {
        { "word", SchemaFieldType::String }, { "lang", SchemaFieldType::String },
        { "typo_of", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String }, { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String }, { "context_meaning", SchemaFieldType::String },
        { "in_sentence", SchemaFieldType::Boolean }, { "sentence", SchemaFieldType::String },
        { "translation", SchemaFieldType::String }, { "highlight_in_translation", SchemaFieldType::String },
        { "alignments", SchemaFieldType::AlignmentArray }
    };
    static constexpr SchemaFieldSpec kHoverNoTypoFields[] = {
        { "word", SchemaFieldType::String }, { "lang", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String }, { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String }, { "context_meaning", SchemaFieldType::String },
        { "in_sentence", SchemaFieldType::Boolean }, { "sentence", SchemaFieldType::String },
        { "translation", SchemaFieldType::String }, { "highlight_in_translation", SchemaFieldType::String }
    };
    static constexpr SchemaFieldSpec kHoverLocalTypoFields[] = {
        { "context_meaning", SchemaFieldType::String },
        { "typo_of", SchemaFieldType::String }, { "word", SchemaFieldType::String },
        { "lang", SchemaFieldType::String },
        { "phonetic", SchemaFieldType::String }, { "lemma", SchemaFieldType::String },
        { "dict_def", SchemaFieldType::String },
        { "in_sentence", SchemaFieldType::Boolean }, { "sentence", SchemaFieldType::String },
        { "translation", SchemaFieldType::String }, { "highlight_in_translation", SchemaFieldType::String }
    };
    static constexpr SchemaFieldSpec kWordFields[] = {
        { "word", SchemaFieldType::String }, { "lang", SchemaFieldType::String },
        { "typo_of", SchemaFieldType::String },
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
    static constexpr SchemaFieldSpec kCaptionDeltaFields[] = {
        { "merge_prev", SchemaFieldType::Boolean },
        { "completed", SchemaFieldType::CaptionLinesArray },
        { "live_op", SchemaFieldType::CaptionOpEnum },
        { "live_t", SchemaFieldType::String }
    };
    static constexpr SchemaFieldSpec kCaptionLocalLinesFields[] = {
        { "same_lang", SchemaFieldType::Boolean },
        { "merge_prev", SchemaFieldType::Boolean },
        { "lines", SchemaFieldType::CaptionLocalLinesArray }
    };

    static constexpr SchemaSpec kHover{ "hover_explain", kHoverFields, 12 };
    static constexpr SchemaSpec kHoverFast{ "hover_explain_fast", kHoverFields, 11 };
    static constexpr SchemaSpec kHoverFastNoTypo{ "hover_explain_fast_notypo", kHoverNoTypoFields, std::size(kHoverNoTypoFields) };
    static constexpr SchemaSpec kHoverLocalTypo{ "hover_explain_local_typo", kHoverLocalTypoFields, std::size(kHoverLocalTypoFields) };
    static constexpr SchemaSpec kFastHoverTrans{ "fast_hover_translate", kFastHoverTransFields, std::size(kFastHoverTransFields) };
    static constexpr SchemaSpec kStage1{ "vision_stage1", kHoverFields, 9 };
    static constexpr SchemaSpec kWord{ "word_explain", kWordFields, std::size(kWordFields) };
    static constexpr SchemaSpec kSent{ "sentence_translate", kSentFields, std::size(kSentFields) };
    static constexpr SchemaSpec kAlign{ "word_align", kAlignFields, std::size(kAlignFields) };
    static constexpr SchemaSpec kPing{ "ping_reply", kPingFields, std::size(kPingFields) };
    static constexpr SchemaSpec kCaptionDelta{ "caption_live_delta", kCaptionDeltaFields, std::size(kCaptionDeltaFields) };
    static constexpr SchemaSpec kCaptionLocalLines{ "caption_local_lines", kCaptionLocalLinesFields, std::size(kCaptionLocalLinesFields) };

    switch (kind) {
        case AiJsonSchemaKind::HoverExplain:           return &kHover;
        case AiJsonSchemaKind::HoverExplainFast:       return &kHoverFast;
        case AiJsonSchemaKind::HoverExplainFastNoTypo: return &kHoverFastNoTypo;
        case AiJsonSchemaKind::HoverExplainLocalTypo:  return &kHoverLocalTypo;
        case AiJsonSchemaKind::FastHoverTranslate:     return &kFastHoverTrans;
        case AiJsonSchemaKind::VisionStage1:       return &kStage1;
        case AiJsonSchemaKind::WordExplain:        return &kWord;
        case AiJsonSchemaKind::SentenceTranslate:  return &kSent;
        case AiJsonSchemaKind::WordAlign:          return &kAlign;
        case AiJsonSchemaKind::Ping:               return &kPing;
        case AiJsonSchemaKind::CaptionLiveDelta:   return &kCaptionDelta;
        case AiJsonSchemaKind::CaptionLocalLines:  return &kCaptionLocalLines;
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
        } else if (spec->fields[i].type == SchemaFieldType::CaptionOpEnum) {
            f["type"] = kStr;
            JsonValue en = JsonValue::array();
            en.push_back("append");
            en.push_back("replace");
            en.push_back("keep");
            en.push_back("already_target_lang");
            f["enum"] = std::move(en);
        } else if (spec->fields[i].type == SchemaFieldType::CaptionLinesArray ||
                   spec->fields[i].type == SchemaFieldType::CaptionLocalLinesArray) {
            const bool requireNonEmptyOrig =
                (spec->fields[i].type == SchemaFieldType::CaptionLocalLinesArray) && !geminiDialect;
            JsonValue itemProps = JsonValue::object();
            JsonValue oProp = JsonValue::object(); oProp["type"] = kStr;
            if (requireNonEmptyOrig) oProp["minLength"] = 1;
            JsonValue tProp = JsonValue::object(); tProp["type"] = kStr;
            itemProps["o"] = std::move(oProp);
            itemProps["t"] = std::move(tProp);
            JsonValue itemReq = JsonValue::array();
            itemReq.push_back("o"); itemReq.push_back("t");
            JsonValue itemSchema = JsonValue::object();
            itemSchema["type"] = kObj;
            if (!geminiDialect) itemSchema["additionalProperties"] = false;
            itemSchema["properties"] = std::move(itemProps);
            itemSchema["required"] = itemReq;
            if (geminiDialect) itemSchema["propertyOrdering"] = std::move(itemReq);
            f["type"] = kArr;
            f["items"] = std::move(itemSchema);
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

namespace ai_detail {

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
    JsonValue contents = JsonValue::array();
    for (const auto& turn : req.historyTurns) {
        if (!turn.first.empty() && !turn.second.empty()) {
            JsonValue uPart = JsonValue::object(); uPart["text"] = turn.first;
            JsonValue uParts = JsonValue::array(); uParts.push_back(std::move(uPart));
            JsonValue uMsg = JsonValue::object(); uMsg["role"] = "user"; uMsg["parts"] = std::move(uParts);
            contents.push_back(std::move(uMsg));

            JsonValue mPart = JsonValue::object(); mPart["text"] = turn.second;
            JsonValue mParts = JsonValue::array(); mParts.push_back(std::move(mPart));
            JsonValue mMsg = JsonValue::object(); mMsg["role"] = "model"; mMsg["parts"] = std::move(mParts);
            contents.push_back(std::move(mMsg));
        }
    }
    contents.push_back(std::move(userContent));
    payload["contents"] = std::move(contents);

    std::string lowMd = toLowerAscii(trimAscii(req.model));
    if (lowMd.rfind("models/", 0) == 0) lowMd = lowMd.substr(7);
    const bool isHelium = isGeminiHeliumModel(lowMd);
    const bool isElementalNonMinimal =
        lowMd.find("gemini-hydrogen") != std::string::npos ||
        lowMd.find("gemini-neon") != std::string::npos ||
        lowMd.find("gemini-carbon") != std::string::npos;
    const bool isGemini4Family = isHelium || isElementalNonMinimal || (lowMd.find("gemini-4") != std::string::npos);

    JsonValue genCfg = JsonValue::object();
    // Gemini 4 / Helium deprecate custom sampling parameters (silently ignored on generateContent).
    if (!isGemini4Family) {
        genCfg["temperature"] = defaultTemperatureForSchema(req.schema, hasAud);
    }

    if (req.schema != AiJsonSchemaKind::None) {
        if (isHelium) {
            // Gemini Helium injects +310..405 billable input tokens for `responseSchema` (plus pretty-printed
            // whitespace output bloat) and +67 tokens for `responseMimeType`. On text calls, Helium obeys
            // prompt-only minified JSON cleanly with th=0; on Vision/Audio calls, keeping `application/json`
            // (without `responseSchema`) suppresses 140..500 hidden vision thinking tokens (13x ROI).
            if (hasImg || hasAud) {
                genCfg["responseMimeType"] = "application/json";
            }
        } else {
            genCfg["responseMimeType"] = "application/json";
            if (!omitSchema && req.schema != AiJsonSchemaKind::GenericJson) {
                JsonValue schemaObj = buildStructuredSchema(req.schema, true);
                if (schemaObj.isObject()) genCfg["responseSchema"] = std::move(schemaObj);
            }
        }
    }

    bool thinkingActive = false;
    bool minimalThinking = false;
    if (!omitThinking) {
        if (lowMd.find("gemini-2.5-pro") != std::string::npos) {
            JsonValue tc = JsonValue::object(); tc["thinkingBudget"] = 128;
            genCfg["thinkingConfig"] = std::move(tc);
            thinkingActive = true;
        } else if (lowMd.find("gemini-2.5-") != std::string::npos) {
            JsonValue tc = JsonValue::object(); tc["thinkingBudget"] = 0;
            genCfg["thinkingConfig"] = std::move(tc);
        } else if (lowMd.find("gemini-3") != std::string::npos ||
                   lowMd.find("gemini-flash") != std::string::npos ||
                   lowMd.find("gemini-omni") != std::string::npos ||
                   isGemini4Family) {
            const bool isBudgetZeroFlash = !preferLowThinking && lowMd.find("-pro") == std::string::npos &&
                (lowMd.find("gemini-3.7") != std::string::npos || lowMd.find("gemini-3.8") != std::string::npos ||
                 lowMd.find("gemini-flash-latest") != std::string::npos);
            const bool needsLow = preferLowThinking ||
                                  (!isHelium && isGemini4Family) ||
                                  lowMd.find("-pro") != std::string::npos;
            JsonValue tc = JsonValue::object();
            if (isBudgetZeroFlash) {
                // Gemini 3.7/3.8 Flash reject MINIMAL (HTTP 400); thinkingBudget=0 disables thinking cleanly.
                tc["thinkingBudget"] = 0;
            } else {
                tc["thinkingLevel"] = needsLow ? "LOW" : "MINIMAL";
                if (needsLow) thinkingActive = true;
                else minimalThinking = true;
            }
            genCfg["thinkingConfig"] = std::move(tc);
        }
    }

    int effMaxTok = std::max(req.maxTokens, minMaxTokens);
    // Gemini's maxOutputTokens counts thoughtsTokenCount + candidatesTokenCount; never starve LOW/Pro thinking,
    // while capping MINIMAL thinking headroom to <= 1024 instead of inflating 512-token Stage-2 calls to 2048.
    if (thinkingActive) {
        effMaxTok = std::max(effMaxTok, (req.schema == AiJsonSchemaKind::Ping) ? 512 : 2048);
    } else if (minimalThinking) {
        effMaxTok = std::max(effMaxTok, std::min(1024, std::max(req.maxTokens, req.maxTokens + 256)));
    }
    genCfg["maxOutputTokens"] = effMaxTok;

    if (!omitMediaRes && hasImg) {
        const bool isLow  = (req.imageDetail && std::strcmp(req.imageDetail, "low") == 0);
        const bool isHigh = (req.imageDetail && std::strcmp(req.imageDetail, "high") == 0);
        // HoverDict's 3-panel screenshot already magnifies the hovered glyph 4x; Helium reads it
        // cleanly at MEDIA_RESOLUTION_LOW (252 img tokens vs 540 at MEDIUM / 1075 if omitted).
        genCfg["mediaResolution"] = isHigh ? "MEDIA_RESOLUTION_HIGH"
                                           : ((isLow || isHelium) ? "MEDIA_RESOLUTION_LOW" : "MEDIA_RESOLUTION_MEDIUM");
    }

    payload["generationConfig"] = std::move(genCfg);
    if (req.serviceTier && req.serviceTier[0] != '\0') {
        payload["serviceTier"] = req.serviceTier;
    }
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
        if (kind == CloudConnectorKind::Bailian) {
            // Hybrid Qwen3.5+ / Qwen4 / DeepSeek-V4.1 models on Bailian default to thinking ON
            // (burning 200+ hidden CoT tokens and rejecting response_format unless disabled).
            payload["enable_thinking"] = req.preferLowThinking;
            if (req.preferLowThinking) payload["thinking_budget"] = 256;
        } else {
            std::string effort = (forceReasoningEffort && forceReasoningEffort[0] != '\0')
                ? std::string(forceReasoningEffort)
                : chooseDefaultReasoningEffort(req.endpoint, req.model);
            if (!effort.empty()) payload["reasoning_effort"] = effort;
        }
    }

    if (req.schema != AiJsonSchemaKind::None && !omitResponseFormat) {
        const bool supportsStrictJsonSchema =
            (kind == CloudConnectorKind::OpenAiNative) ||
            (kind == CloudConnectorKind::Bailian &&
             req.schema != AiJsonSchemaKind::CaptionLiveDelta &&
             req.schema != AiJsonSchemaKind::CaptionLocalLines) ||
            (kind == CloudConnectorKind::GenericOpenAi &&
             (isLocalEndpointUrl(req.endpoint) || req.schema == AiJsonSchemaKind::CaptionLocalLines));
        if (supportsStrictJsonSchema && !omitJsonSchema && req.schema != AiJsonSchemaKind::GenericJson) {
            JsonValue fmt = buildOpenAiJsonSchemaResponseFormat(req.schema);
            if (fmt.isObject()) payload["response_format"] = std::move(fmt);
        } else if (!isDeepSeekReasoner) {
            JsonValue respFmt = JsonValue::object();
            respFmt["type"] = "json_object";
            payload["response_format"] = std::move(respFmt);
        }
    }

    if (isLocalEndpointUrl(req.endpoint)) {
        payload["cache_prompt"] = true;
    }

    JsonValue messages = JsonValue::array();
    if (!req.systemPrompt.empty() || req.includeEmptySystemPrompt) {
        messages.push_back(makeChatMessage("system", JsonValue(req.systemPrompt)));
    }
    for (const auto& turn : req.historyTurns) {
        if (!turn.first.empty() && !turn.second.empty()) {
            messages.push_back(makeChatMessage("user", JsonValue(turn.first)));
            messages.push_back(makeChatMessage("assistant", JsonValue(turn.second)));
        }
    }

    // DeepSeek chat/reasoner endpoints and legacy Bailian text aliases (e.g. qwen-flash) do not accept images.
    const bool bailianTextOnly = (kind == CloudConnectorKind::Bailian) && isBailianTextOnlyModelName(lowMd);
    const bool attachImg = (!isDeepSeek && !bailianTextOnly && req.jpegImage && !req.jpegImage->empty());
    if (attachImg || attachAud) {
        JsonValue parts = JsonValue::array();
        if (attachAud) {
            JsonValue audObj = JsonValue::object();
            const std::string b64Aud = base64Encode(req.audioBytes->data(), req.audioBytes->size());
            if (kind == CloudConnectorKind::Bailian) {
                const char* mime = (req.audioMimeType && req.audioMimeType[0] != '\0') ? req.audioMimeType : "audio/wav";
                audObj["data"] = std::string("data:") + mime + ";base64," + b64Aud;
            } else {
                audObj["data"] = b64Aud;
            }
            audObj["format"] = (req.audioFormatTag && req.audioFormatTag[0] != '\0') ? req.audioFormatTag : "wav";
            JsonValue audPart = JsonValue::object(); audPart["type"] = "input_audio"; audPart["input_audio"] = std::move(audObj);
            parts.push_back(std::move(audPart));
        }
        auto pushImagePart = [&]() {
            JsonValue imgUrl = JsonValue::object();
            imgUrl["url"] = "data:image/jpeg;base64," + base64Encode(req.jpegImage->data(), req.jpegImage->size());
            if (req.imageDetail && (std::strcmp(req.imageDetail, "low") == 0 ||
                                    std::strcmp(req.imageDetail, "high") == 0 ||
                                    std::strcmp(req.imageDetail, "auto") == 0)) {
                imgUrl["detail"] = req.imageDetail;
            }
            JsonValue imgPart = JsonValue::object(); imgPart["type"] = "image_url"; imgPart["image_url"] = std::move(imgUrl);
            parts.push_back(std::move(imgPart));
        };
        // Alibaba Qwen-VL / Qwen4 specification places `image_url` before `text` so visual patches attend first.
        if (attachImg && kind == CloudConnectorKind::Bailian) pushImagePart();
        if (!req.userText.empty() || !attachAud) {
            JsonValue textPart = JsonValue::object(); textPart["type"] = "text"; textPart["text"] = req.userText;
            parts.push_back(std::move(textPart));
        }
        if (attachImg && kind != CloudConnectorKind::Bailian) pushImagePart();
        messages.push_back(makeChatMessage("user", std::move(parts)));
    } else {
        messages.push_back(makeChatMessage("user", JsonValue(req.userText)));
    }
    if (!req.assistantPrefix.empty()) {
        messages.push_back(makeChatMessage("assistant", JsonValue(req.assistantPrefix)));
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
    const bool allowStreamingSchema =
        req.schema == AiJsonSchemaKind::CaptionLocalLines ||
        req.schema == AiJsonSchemaKind::CaptionLiveDelta;
    if ((!stream || allowStreamingSchema) && req.schema != AiJsonSchemaKind::None && !omitResponseFormat) {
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
    if (!req.systemPrompt.empty() || req.includeEmptySystemPrompt) {
        messages.push_back(makeChatMessage("system", JsonValue(req.systemPrompt)));
    }
    for (const auto& turn : req.historyTurns) {
        if (!turn.first.empty() && !turn.second.empty()) {
            messages.push_back(makeChatMessage("user", JsonValue(turn.first)));
            messages.push_back(makeChatMessage("assistant", JsonValue(turn.second)));
        }
    }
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
