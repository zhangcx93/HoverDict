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

std::string stripGeminiControlTokens(const std::string& raw) {
    if (raw.find('[') == std::string::npos) return raw;
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
        if (raw[i] == '[') {
            size_t j = i + 1;
            while (j < raw.size() && j - (i + 1) < 28 &&
                   ((raw[j] >= 'a' && raw[j] <= 'z') || (raw[j] >= 'A' && raw[j] <= 'Z') ||
                    (raw[j] >= '0' && raw[j] <= '9') || raw[j] == '-' || raw[j] == '_')) {
                ++j;
            }
            if (j > i + 2 && j < raw.size() && raw[j] == '>') {
                i = j + 1;
                continue;
            }
        }
        out.push_back(raw[i++]);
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

std::string mapTargetLanguageToBcp47(const std::string& targetLang) {
    const std::string raw = trimAscii(targetLang);
    if (raw.empty()) return "zh-Hans";
    const std::string lo = toLowerAscii(raw);

    if (lo.find("traditional chinese") != std::string::npos || lo == "zh-hant" || lo == "zh-tw" || lo == "zh-hk" ||
        raw.find("\xE7\xB9\x81\xE4\xBD\x93") != std::string::npos || raw.find("\xE7\xB9\x81\xE9\xAB\x94") != std::string::npos) {
        return "zh-Hant";
    }
    if (lo.find("simplified chinese") != std::string::npos || lo.find("chinese") != std::string::npos ||
        lo == "zh" || lo == "zh-hans" || lo == "zh-cn" ||
        raw.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos) {
        return "zh-Hans";
    }
    struct LangMap { const char* key; const char* bcp47; };
    static constexpr LangMap kMap[] = {
        { "english", "en" }, { "japanese", "ja" }, { "korean", "ko" }, { "spanish", "es" },
        { "french", "fr" }, { "german", "de" }, { "russian", "ru" }, { "arabic", "ar" },
        { "portuguese", "pt" }, { "italian", "it" }, { "turkish", "tr" }, { "vietnamese", "vi" },
        { "thai", "th" }, { "hindi", "hi" }, { "indonesian", "id" }, { "malay", "ms" },
        { "dutch", "nl" }, { "polish", "pl" }, { "ukrainian", "uk" }, { "hebrew", "he" },
        { "swedish", "sv" }, { "greek", "el" }, { "czech", "cs" }, { "romanian", "ro" },
        { "hungarian", "hu" }, { "finnish", "fi" }, { "danish", "da" }, { "norwegian", "nb" },
        { "filipino", "fil" }, { "tagalog", "fil" }, { "bengali", "bn" }, { "urdu", "ur" }
    };
    for (const auto& m : kMap) {
        if (lo.find(m.key) != std::string::npos) return m.bcp47;
    }
    static constexpr LangMap kEndonyms[] = {
        { "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "ja" },                 // 日本語
        { "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4", "ko" },                 // 한국어
        { "espa\xC3\xB1ol", "es" }, { "fran\xC3\xA7" "ais", "fr" },       // español / français
        { "deutsch", "de" }, { "\xD1\x80\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9", "ru" },
        { "\xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A\xD8\xA9", "ar" }, // العربية
        { "portugu\xC3\xAAs", "pt" }, { "italiano", "it" }, { "t\xC3\xBCrk\xC3\xA7" "e", "tr" },
        { "ti\xE1\xBA\xBFng vi\xE1\xBB\x87t", "vi" }, { "\xE0\xB9\x84\xE0\xB8\x97\xE0\xB8\xA2", "th" },
        { "\xE0\xA4\xB9\xE0\xA4\xBF\xE0\xA4\xA8\xE0\xA5\x8D\xE0\xA4\xA6\xE0\xA5\x80", "hi" }
    };
    for (const auto& m : kEndonyms) {
        if (lo.find(m.key) != std::string::npos || raw.find(m.key) != std::string::npos) return m.bcp47;
    }
    // Accept direct clean BCP-47 tags like "en", "ja", "pt-BR", "fr-CA"
    if (raw.size() >= 2u && raw.size() <= 10u) {
        bool ok = true;
        for (char c : raw) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-')) { ok = false; break; }
        }
        if (ok && (raw.size() == 2u || raw.size() == 3u || raw.find('-') != std::string::npos)) {
            return raw;
        }
    }
    return {};
}

std::string buildGeminiLiveSetupJson(const std::string& modelName,
                                     bool isDedicatedTranscribe,
                                     bool minimalSetup,
                                     const std::string& resumptionHandle,
                                     const std::string& promptHint,
                                     const std::vector<std::string>& languageCodes,
                                     bool manualActivityDetection) {
    JsonValue setup = JsonValue::object();
    setup["model"] = normalizeGeminiModelPath(modelName);

    JsonValue genCfg = JsonValue::object();
    JsonValue modalities = JsonValue::array();
    modalities.push_back(isDedicatedTranscribe ? "TEXT" : "AUDIO");
    genCfg["responseModalities"] = std::move(modalities);
    setup["generationConfig"] = std::move(genCfg);

    if (isDedicatedTranscribe) {
        // Follow Google's official `live-transcribe` WebSocket setup:
        // BCP-47 `languageCodes`, optional `customVocabulary`, and either server-side
        // `automaticActivityDetection` (`silenceDurationMs: 1000`, `prefixPaddingMs: 150`, `END_SENSITIVITY_HIGH`)
        // or manual activity signaling (`disabled: true` + `activityStart`/`activityEnd`) when noisy/BGM
        // audio causes server auto-VAD to stay deaf while the ASR decoder itself still hears speech cleanly.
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
        if (manualActivityDetection) {
            JsonValue aad = JsonValue::object();
            aad["disabled"] = true;
            JsonValue rtCfg = JsonValue::object();
            rtCfg["automaticActivityDetection"] = std::move(aad);
            setup["realtimeInputConfig"] = std::move(rtCfg);
        } else if (!minimalSetup) {
            JsonValue aad = JsonValue::object();
            aad["disabled"] = false;
            aad["startOfSpeechSensitivity"] = "START_SENSITIVITY_HIGH";
            aad["endOfSpeechSensitivity"] = "END_SENSITIVITY_HIGH";
            aad["prefixPaddingMs"] = 150;
            aad["silenceDurationMs"] = 1000;

            JsonValue rtCfg = JsonValue::object();
            rtCfg["automaticActivityDetection"] = std::move(aad);
            setup["realtimeInputConfig"] = std::move(rtCfg);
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

std::string buildGeminiLiveTranslateSetupJson(const std::string& modelName,
                                              const std::string& targetLanguageCode,
                                              bool minimalSetup,
                                              const std::string& resumptionHandle,
                                              const std::string& promptHint,
                                              const std::string& glossaryHint) {
    JsonValue setup = JsonValue::object();
    setup["model"] = normalizeGeminiModelPath(modelName.empty() ? "gemini-4-live-translate" : modelName);

    JsonValue genCfg = JsonValue::object();
    JsonValue modalities = JsonValue::array();
    modalities.push_back("AUDIO");
    genCfg["responseModalities"] = std::move(modalities);

    JsonValue transCfg = JsonValue::object();
    transCfg["targetLanguageCode"] = targetLanguageCode.empty() ? "zh-Hans" : targetLanguageCode;
    transCfg["echoTargetLanguage"] = false;
    genCfg["translationConfig"] = std::move(transCfg);
    setup["generationConfig"] = std::move(genCfg);

    JsonValue iat = JsonValue::object();
    if (!minimalSetup) {
        const auto vocab = parseGeminiCustomVocabulary(promptHint);
        if (!vocab.empty()) {
            JsonValue arr = JsonValue::array();
            for (const auto& t : vocab) arr.push_back(t);
            iat["customVocabulary"] = std::move(arr);
        }
    }
    setup["inputAudioTranscription"] = std::move(iat);
    setup["outputAudioTranscription"] = JsonValue::object();

    if (!minimalSetup) {
        const std::string cleanGloss = trimAscii(truncateUtf8Bytes(trimAscii(glossaryHint), 960));
        if (!cleanGloss.empty()) {
            const bool alreadyStructured =
                cleanGloss.rfind("Context:", 0) == 0 || cleanGloss.rfind("Glossary", 0) == 0;
            JsonValue sysPart = JsonValue::object();
            sysPart["text"] = alreadyStructured
                ? cleanGloss
                : ("Domain glossary (use matching official translations when heard): " + cleanGloss);
            JsonValue sysParts = JsonValue::array();
            sysParts.push_back(std::move(sysPart));
            JsonValue sysInst = JsonValue::object();
            sysInst["parts"] = std::move(sysParts);
            setup["systemInstruction"] = std::move(sysInst);
        }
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

std::string buildGeminiLiveActivityStartJson() {
    return "{\"realtimeInput\":{\"activityStart\":{}}}";
}

std::string buildGeminiLiveActivityEndJson() {
    return "{\"realtimeInput\":{\"activityEnd\":{}}}";
}

bool parseGeminiLiveServerMessage(const std::string& jsonText, GeminiLiveServerEvent& out) {
    out = GeminiLiveServerEvent{};
    // Zero-allocation fast path for 24kHz PCM audio-only `modelTurn` frames from `gemini-4-live-translate`
    // (~99% of wire bytes, ~16KB base64 JSON per frame, empirically never mixed with transcripts).
    if (jsonText.find("\"modelTurn\"") != std::string::npos &&
        jsonText.find("Transcription\"") == std::string::npos &&
        jsonText.find("\"setupComplete\"") == std::string::npos &&
        jsonText.find("\"goAway\"") == std::string::npos &&
        jsonText.find("\"sessionResumptionUpdate\"") == std::string::npos &&
        jsonText.find("\"turnComplete\"") == std::string::npos &&
        jsonText.find("\"generationComplete\"") == std::string::npos &&
        jsonText.find("\"voiceActivity\"") == std::string::npos &&
        jsonText.find("\"interrupted\"") == std::string::npos) {
        out.hasModelOutput = true;
        return true;
    }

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
    if (root.has("voiceActivity") && root.get("voiceActivity").isObject()) {
        const auto& va = root.get("voiceActivity");
        const std::string vaType = !va.get("voiceActivityType").asString().empty()
            ? va.get("voiceActivityType").asString()
            : va.get("type").asString();
        if (vaType == "ACTIVITY_START") out.voiceActivityStart = true;
        else if (vaType == "ACTIVITY_END") out.voiceActivityEnd = true;
    }
    if (root.has("serverContent") && root.get("serverContent").isObject()) {
        const auto& sc = root.get("serverContent");
        out.turnComplete = sc.get("turnComplete").asBool(false);
        out.generationComplete = sc.get("generationComplete").asBool(false);
        out.interrupted = sc.get("interrupted").asBool(false);
        if (sc.has("modelTurn") && sc.get("modelTurn").isObject()) {
            out.hasModelOutput = true;
        }
        if (sc.has("interimInputTranscription") && sc.get("interimInputTranscription").isObject()) {
            const auto& iit = sc.get("interimInputTranscription");
            out.interimText = iit.get("text").asString();
            const std::string ilc = iit.get("languageCode").asString();
            if (!ilc.empty()) out.inputLanguageCode = ilc;
        }
        if (sc.has("inputTranscription") && sc.get("inputTranscription").isObject()) {
            const auto& it = sc.get("inputTranscription");
            out.hasInputTransObj = true;
            out.finalText = stripGeminiControlTokens(it.get("text").asString());
            out.inputLanguageCode = it.get("languageCode").asString();
            out.inputFinished = it.get("finished").asBool(false);
        }
        if (sc.has("outputTranscription") && sc.get("outputTranscription").isObject()) {
            const auto& ot = sc.get("outputTranscription");
            out.hasOutputTransObj = true;
            out.outputTransText = stripGeminiControlTokens(ot.get("text").asString());
            out.outputLanguageCode = ot.get("languageCode").asString();
            out.outputFinished = ot.get("finished").asBool(false);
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
