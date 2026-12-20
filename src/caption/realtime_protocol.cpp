#include "caption/realtime_caption_session.h"
#include "ai/ai_chat_transport.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <algorithm>
#include <unordered_set>

namespace hoverdict {

namespace {

std::string urlEncodeQueryValue(const std::string& raw) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(raw.size() + 16);
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0Fu]);
            out.push_back(kHex[c & 0x0Fu]);
        }
    }
    return out;
}

std::string httpOriginToWsOrigin(const std::string& endpoint, const char* defaultOrigin) {
    const std::string norm = ai_detail::normalizeEndpointUrl(endpoint);
    std::string origin = ai_detail::parseEndpointUrl(norm).origin;
    if (origin.empty()) origin = defaultOrigin;
    if (origin.rfind("https://", 0) == 0) {
        origin.replace(0, 8, "wss://");
    } else if (origin.rfind("http://", 0) == 0) {
        origin.replace(0, 7, "ws://");
    }
    return origin;
}

std::string normalizeGeminiModelPath(const std::string& modelName) {
    std::string m = trimAscii(modelName);
    if (m.rfind("models/", 0) == 0) return m;
    return "models/" + m;
}

// Parses comma/semicolon-separated domain terms for Gemini Live `inputAudioTranscription.customVocabulary`
// (officially documented up to 1,000 terms; capped conservatively here to keep setup payload compact).
std::vector<std::string> parseGeminiCustomVocabulary(const std::string& promptHint) {
    std::vector<std::string> terms;
    if (promptHint.empty()) return terms;

    std::string norm;
    norm.reserve(promptHint.size());
    for (size_t i = 0; i < promptHint.size(); ) {
        if (promptHint[i] == ';' || promptHint[i] == '\n' || promptHint[i] == '\r') {
            norm.push_back(',');
            ++i;
        } else if (i + 3 <= promptHint.size() &&
                   (promptHint.compare(i, 3, "\xEF\xBC\x8C") == 0 ||
                    promptHint.compare(i, 3, "\xE3\x80\x81") == 0 ||
                    promptHint.compare(i, 3, "\xEF\xBC\x9B") == 0)) {
            norm.push_back(',');
            i += 3;
        } else {
            norm.push_back(promptHint[i++]);
        }
    }

    std::unordered_set<std::string> seen;
    for (size_t pos = 0; pos < norm.size() && terms.size() < 80u; ) {
        size_t sep = norm.find(',', pos);
        if (sep == std::string::npos) sep = norm.size();
        std::string term = trimAscii(norm.substr(pos, sep - pos));
        pos = sep + 1;
        if (term.empty() || term.size() > 64u) continue;
        const std::string key = toLowerAscii(term);
        if (seen.insert(key).second) {
            terms.push_back(std::move(term));
        }
    }
    return terms;
}

std::vector<std::string> sanitizeGeminiLanguageCodes(const std::vector<std::string>& rawCodes) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const auto& raw : rawCodes) {
        if (out.size() >= 3u) break;
        std::string code = trimAscii(raw);
        if (code.size() < 2u || code.size() > 16u) continue;
        bool valid = true;
        for (unsigned char c : code) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-')) {
                valid = false;
                break;
            }
        }
        if (!valid) continue;
        if (seen.insert(toLowerAscii(code)).second) {
            out.push_back(std::move(code));
        }
    }
    return out;
}

} // namespace

std::string buildGeminiLiveWsUrl(const std::string& endpoint, const std::string& apiKey) {
    const std::string wsOrigin = httpOriginToWsOrigin(endpoint, "https://generativelanguage.googleapis.com");
    std::string url = wsOrigin + "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent";
    const std::string key = trimAscii(apiKey);
    if (!key.empty()) {
        url += "?key=" + urlEncodeQueryValue(key);
    }
    return url;
}

std::string buildOpenAiRealtimeWsUrl(const std::string& endpoint) {
    const std::string wsOrigin = httpOriginToWsOrigin(endpoint, "https://api.openai.com");
    return wsOrigin + "/v1/realtime?intent=transcription";
}

std::string buildGeminiLiveSetupJson(const std::string& modelName,
                                     bool isDedicatedTranscribe,
                                     bool minimalSetup,
                                     const std::string& resumptionHandle,
                                     const std::string& promptHint,
                                     const std::vector<std::string>& languageCodes) {
    JsonValue setup = JsonValue::object();
    setup["model"] = normalizeGeminiModelPath(modelName);

    JsonValue genCfg = JsonValue::object();
    JsonValue modalities = JsonValue::array();
    modalities.push_back(isDedicatedTranscribe ? "TEXT" : "AUDIO");
    genCfg["responseModalities"] = std::move(modalities);
    setup["generationConfig"] = std::move(genCfg);

    if (isDedicatedTranscribe) {
        // Follow Google's official `live-transcribe` WebSocket setup verbatim:
        // BCP-47 `languageCodes` hints when confirmed by scene/speech context (or `[]` for 88-language
        // auto-LID / Tier 1 minimal fallback), optional `customVocabulary`, and Google's default
        // Automatic VAD without unsupported Live Agent fields (`sessionResumption` / `contextWindowCompression`).
        JsonValue iat = JsonValue::object();
        JsonValue langArr = JsonValue::array();
        if (!minimalSetup) {
            for (const auto& code : sanitizeGeminiLanguageCodes(languageCodes)) {
                langArr.push_back(code);
            }
            const auto vocab = parseGeminiCustomVocabulary(promptHint);
            if (!vocab.empty()) {
                JsonValue arr = JsonValue::array();
                for (const auto& t : vocab) arr.push_back(t);
                iat["customVocabulary"] = std::move(arr);
            }
        }
        iat["languageCodes"] = std::move(langArr);
        setup["inputAudioTranscription"] = std::move(iat);
    } else {
        setup["inputAudioTranscription"] = JsonValue::object();

        std::string sysTxt = "You are a silent passive speech transcriber. Listen silently and never speak or reply.";
        const auto cleanLangs = sanitizeGeminiLanguageCodes(languageCodes);
        if (!cleanLangs.empty()) {
            sysTxt += " Primary spoken language hints: ";
            for (size_t i = 0; i < cleanLangs.size(); ++i) {
                if (i > 0) sysTxt += ", ";
                sysTxt += cleanLangs[i];
            }
            sysTxt += ".";
        }
        const std::string cleanHint = trimAscii(truncateUtf8Bytes(trimAscii(promptHint), 480));
        if (!cleanHint.empty()) {
            sysTxt += " Domain vocabulary (use only when actually heard in audio): " + cleanHint;
        }
        JsonValue sysPart = JsonValue::object();
        sysPart["text"] = std::move(sysTxt);
        JsonValue sysParts = JsonValue::array();
        sysParts.push_back(std::move(sysPart));
        JsonValue sysInst = JsonValue::object();
        sysInst["parts"] = std::move(sysParts);
        setup["systemInstruction"] = std::move(sysInst);

        if (!minimalSetup) {
            // Native-audio Live Agent models support official sliding-window compression,
            // sessionResumption, and Google's recommended 500-800ms VAD silenceDurationMs.
            JsonValue aad = JsonValue::object();
            aad["disabled"] = false;
            aad["prefixPaddingMs"] = 200;
            aad["silenceDurationMs"] = 600;

            JsonValue rtCfg = JsonValue::object();
            rtCfg["automaticActivityDetection"] = std::move(aad);
            setup["realtimeInputConfig"] = std::move(rtCfg);

            JsonValue resump = JsonValue::object();
            if (!resumptionHandle.empty()) {
                resump["handle"] = resumptionHandle;
            }
            setup["sessionResumption"] = std::move(resump);

            JsonValue comp = JsonValue::object();
            comp["slidingWindow"] = JsonValue::object();
            setup["contextWindowCompression"] = std::move(comp);
        } else if (!resumptionHandle.empty()) {
            JsonValue resump = JsonValue::object();
            resump["handle"] = resumptionHandle;
            setup["sessionResumption"] = std::move(resump);
        }
    }

    JsonValue root = JsonValue::object();
    root["setup"] = std::move(setup);
    return root.dump();
}

std::string buildGeminiLiveAudioChunkJson(const int16_t* pcm16Mono16k, size_t sampleCount) {
    const uint8_t* raw = reinterpret_cast<const uint8_t*>(pcm16Mono16k);
    const size_t rawBytes = sampleCount * sizeof(int16_t);
    const std::string b64 = base64Encode(raw, rawBytes);
    // Direct framing avoids 3 JsonValue map allocations and redundant escaping of RFC 4648 base64
    // (10Hz hot path; byte-for-byte identical to JsonValue::dump() insertion order).
    static constexpr const char kPrefix[] = "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
    static constexpr const char kSuffix[] = "\"}}}";
    std::string out;
    out.reserve(sizeof(kPrefix) - 1 + b64.size() + sizeof(kSuffix) - 1);
    out.append(kPrefix, sizeof(kPrefix) - 1);
    out.append(b64);
    out.append(kSuffix, sizeof(kSuffix) - 1);
    return out;
}

std::string buildGeminiLiveAudioStreamEndJson() {
    return "{\"realtimeInput\":{\"audioStreamEnd\":true}}";
}

bool parseGeminiLiveServerMessage(const std::string& jsonText, GeminiLiveServerEvent& out) {
    out = GeminiLiveServerEvent{};
    JsonValue root;
    if (!JsonValue::parse(jsonText, root) || !root.isObject()) return false;

    if (root.has("setupComplete")) {
        out.isSetupComplete = true;
    }
    if (root.has("goAway") && root.get("goAway").isObject()) {
        out.isGoAway = true;
        out.goAwayTimeLeft = root.get("goAway").get("timeLeft").asString();
    }
    if (root.has("sessionResumptionUpdate") && root.get("sessionResumptionUpdate").isObject()) {
        const auto& sru = root.get("sessionResumptionUpdate");
        out.resumptionHandle = sru.get("newHandle").asString();
        out.resumptionValid = sru.get("resumable").asBool(!out.resumptionHandle.empty());
    }
    if (root.has("serverContent") && root.get("serverContent").isObject()) {
        const auto& sc = root.get("serverContent");
        out.turnComplete = sc.get("turnComplete").asBool(false);
        out.interrupted = sc.get("interrupted").asBool(false);
        if (sc.has("modelTurn") && sc.get("modelTurn").isObject()) {
            out.hasModelOutput = true;
        }
        if (sc.has("interimInputTranscription") && sc.get("interimInputTranscription").isObject()) {
            out.interimText = sc.get("interimInputTranscription").get("text").asString();
        }
        if (sc.has("inputTranscription") && sc.get("inputTranscription").isObject()) {
            const auto& it = sc.get("inputTranscription");
            out.finalText = it.get("text").asString();
            out.inputFinished = it.get("finished").asBool(false);
        }
    }
    return true;
}

std::string buildOpenAiRealtimeSetupJson(const std::string& modelName,
                                         bool useServerVad,
                                         const std::string& promptHint) {
    JsonValue fmt = JsonValue::object();
    fmt["type"] = "audio/pcm";
    fmt["rate"] = 24000;

    JsonValue trans = JsonValue::object();
    trans["model"] = modelName.empty() ? "gpt-live-transcribe" : modelName;
    const std::string cleanHint = trimAscii(truncateUtf8Bytes(trimAscii(promptHint), 220));
    if (!cleanHint.empty()) {
        trans["prompt"] = cleanHint;
    }

    JsonValue input = JsonValue::object();
    input["format"] = std::move(fmt);
    input["transcription"] = std::move(trans);
    if (useServerVad) {
        JsonValue vad = JsonValue::object();
        vad["type"] = "server_vad";
        vad["threshold"] = 0.5;
        vad["prefix_padding_ms"] = 250;
        vad["silence_duration_ms"] = 360;
        input["turn_detection"] = std::move(vad);
    } else {
        input["turn_detection"] = JsonValue(nullptr);
    }

    JsonValue audio = JsonValue::object();
    audio["input"] = std::move(input);

    JsonValue sess = JsonValue::object();
    sess["type"] = "transcription";
    sess["audio"] = std::move(audio);

    JsonValue root = JsonValue::object();
    root["type"] = "session.update";
    root["session"] = std::move(sess);
    return root.dump();
}

std::string buildOpenAiRealtimeAudioAppendJson(const int16_t* pcm16Mono24k, size_t sampleCount) {
    const uint8_t* raw = reinterpret_cast<const uint8_t*>(pcm16Mono24k);
    const size_t rawBytes = sampleCount * sizeof(int16_t);
    const std::string b64 = base64Encode(raw, rawBytes);
    static constexpr const char kPrefix[] = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"";
    static constexpr const char kSuffix[] = "\"}";
    std::string out;
    out.reserve(sizeof(kPrefix) - 1 + b64.size() + sizeof(kSuffix) - 1);
    out.append(kPrefix, sizeof(kPrefix) - 1);
    out.append(b64);
    out.append(kSuffix, sizeof(kSuffix) - 1);
    return out;
}

std::string buildOpenAiRealtimeAudioCommitJson() {
    return "{\"type\":\"input_audio_buffer.commit\"}";
}

bool parseOpenAiRealtimeServerMessage(const std::string& jsonText, OpenAiRealtimeServerEvent& out) {
    out = OpenAiRealtimeServerEvent{};
    JsonValue root;
    if (!JsonValue::parse(jsonText, root) || !root.isObject()) return false;

    out.type = root.get("type").asString();
    out.itemId = root.get("item_id").asString();
    if (out.type == "conversation.item.input_audio_transcription.delta") {
        out.delta = root.get("delta").asString();
    } else if (out.type == "conversation.item.input_audio_transcription.completed") {
        out.transcript = root.get("transcript").asString();
    } else if (out.type == "error" && root.get("error").isObject()) {
        const auto& e = root.get("error");
        out.errorMessage = e.get("message").asString();
        out.errorCode = e.get("code").asString();
    }
    return !out.type.empty();
}

void Upsampler16kTo24k::process(const int16_t* in16k, size_t count, std::vector<int16_t>& out24k) {
    out24k.clear();
    if (!in16k || count == 0) return;

    auto emitPair = [&](int16_t s0, int16_t s1) {
        if (!hasPrev) {
            prevSample = s0;
            hasPrev = true;
        }
        // Exact uniform 2/3-sample spacing at t = -1/3, +1/3, +1.0 (zero phase drift, 100% causal!)
        const int32_t y0 = (static_cast<int32_t>(prevSample) + 2 * static_cast<int32_t>(s0) + 1) / 3;
        const int32_t y1 = (2 * static_cast<int32_t>(s0) + static_cast<int32_t>(s1) + 1) / 3;
        out24k.push_back(static_cast<int16_t>(std::clamp<int32_t>(y0, -32768, 32767)));
        out24k.push_back(static_cast<int16_t>(std::clamp<int32_t>(y1, -32768, 32767)));
        out24k.push_back(s1);
        prevSample = s1;
    };

    out24k.reserve(((count + (hasPendingOdd ? 1u : 0u)) / 2u) * 3u);
    size_t idx = 0;
    if (hasPendingOdd) {
        emitPair(pendingOdd, in16k[0]);
        hasPendingOdd = false;
        idx = 1;
    }
    while (idx + 1 < count) {
        emitPair(in16k[idx], in16k[idx + 1]);
        idx += 2;
    }
    if (idx < count) {
        pendingOdd = in16k[idx];
        hasPendingOdd = true;
    }
}

void Upsampler16kTo24k::flushTail(std::vector<int16_t>& out24k) {
    out24k.clear();
    if (hasPendingOdd) {
        const int16_t pair[2] = { pendingOdd, pendingOdd };
        hasPendingOdd = false;
        process(pair, 2, out24k);
    }
    reset();
}

} // namespace hoverdict
