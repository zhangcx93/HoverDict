#include "caption/realtime_caption_session.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_reconciler.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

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
    if (origin.rfind("https://", 0) == 0) origin.replace(0, 8, "wss://");
    else if (origin.rfind("http://", 0) == 0) origin.replace(0, 7, "ws://");
    return origin;
}

std::string normalizeGeminiModelPath(const std::string& modelName) {
    std::string m = trimAscii(modelName);
    if (m.rfind("models/", 0) == 0) return m;
    return "models/" + m;
}

std::string normalizeRealtimeVocabDelimiters(const std::string& promptHint) {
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
    return norm;
}

std::vector<std::string> parseGeminiCustomVocabulary(const std::string& promptHint) {
    std::vector<std::string> terms;
    if (promptHint.empty()) return terms;

    const std::string norm = normalizeRealtimeVocabDelimiters(promptHint);
    std::unordered_set<std::string> seen;
    for (size_t pos = 0; pos < norm.size() && terms.size() < 80u; ) {
        size_t sep = norm.find(',', pos);
        if (sep == std::string::npos) sep = norm.size();
        std::string term = trimAscii(norm.substr(pos, sep - pos));
        pos = sep + 1;
        if (term.empty() || term.size() > 64u) continue;
        if (seen.insert(toLowerAscii(term)).second) terms.push_back(std::move(term));
    }
    return terms;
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

JsonValue makeGeminiRealtimeActivityCfg(bool manualActivityDetection) {
    JsonValue aad = JsonValue::object();
    if (manualActivityDetection) aad["disabled"] = true;
    else aad["startOfSpeechSensitivity"] = "START_SENSITIVITY_HIGH";
    JsonValue rtCfg = JsonValue::object();
    rtCfg["automaticActivityDetection"] = std::move(aad);
    return rtCfg;
}

} // namespace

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
        if (valid && seen.insert(toLowerAscii(code)).second) out.push_back(std::move(code));
    }
    return out;
}

std::string buildGeminiLiveWsUrl(const std::string& endpoint, const std::string& apiKey) {
    const std::string wsOrigin = httpOriginToWsOrigin(endpoint, "https://generativelanguage.googleapis.com");
    std::string url = wsOrigin + "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent";
    const std::string key = trimAscii(apiKey);
    if (!key.empty()) url += "?key=" + urlEncodeQueryValue(key);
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

    // Check Traditional Chinese variants (Taiwan / Hong Kong / Hant) BEFORE generic "chinese"!
    if (lo.find("traditional") != std::string::npos || lo.find("taiwan") != std::string::npos ||
        lo.find("hong kong") != std::string::npos || lo == "zh-hant" || lo == "zh-tw" || lo == "zh-hk" ||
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
        { "malayalam", "ml" }, // Must precede "malay"!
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
        { "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "ja" },
        { "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4", "ko" },
        { "espa\xC3\xB1ol", "es" }, { "fran\xC3\xA7" "ais", "fr" },
        { "deutsch", "de" }, { "\xD1\x80\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9", "ru" },
        { "\xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A\xD8\xA9", "ar" },
        { "portugu\xC3\xAAs", "pt" }, { "italiano", "it" }, { "t\xC3\xBCrk\xC3\xA7" "e", "tr" },
        { "ti\xE1\xBA\xBFng vi\xE1\xBB\x87t", "vi" }, { "\xE0\xB9\x84\xE0\xB8\x97\xE0\xB8\xA2", "th" },
        { "\xE0\xA4\xB9\xE0\xA4\xBF\xE0\xA4\xA8\xE0\xA5\x8D\xE0\xA4\xA6\xE0\xA5\x80", "hi" }
    };
    for (const auto& m : kEndonyms) {
        if (lo.find(m.key) != std::string::npos || raw.find(m.key) != std::string::npos) return m.bcp47;
    }
    if (raw.size() >= 2u && raw.size() <= 10u) {
        bool ok = true;
        for (char c : raw) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-')) { ok = false; break; }
        }
        if (ok && (raw.size() == 2u || raw.size() == 3u || raw.find('-') != std::string::npos)) return raw;
    }
    return {};
}

bool bcp47MatchesTargetLanguage(const std::string& inLang, const std::string& targetCode) {
    const std::string a = toLowerAscii(trimAscii(inLang));
    const std::string b = toLowerAscii(trimAscii(targetCode));
    if (a.empty() || b.empty()) return false;
    auto primarySubtag = [](const std::string& s) {
        const size_t dash = s.find('-');
        std::string p = (dash == std::string::npos) ? s : s.substr(0, dash);
        if (p == "cmn") p = "zh";
        return p;
    };
    const std::string pa = primarySubtag(a);
    const std::string pb = primarySubtag(b);
    if (pa != pb) return false;
    if (pa == "zh") {
        auto isTrad = [](const std::string& s) {
            return s.find("hant") != std::string::npos || s.find("-tw") != std::string::npos ||
                   s.find("-hk") != std::string::npos || s.find("-mo") != std::string::npos;
        };
        auto isSimp = [](const std::string& s) {
            return s.find("hans") != std::string::npos || s.find("-cn") != std::string::npos ||
                   s.find("-sg") != std::string::npos;
        };
        // If `inLang` is script-unspecified bare `"zh"` / `"cmn"`, match only when target isn't explicitly Opposite.
        if (!isTrad(a) && !isSimp(a)) return !isTrad(b);
        return isTrad(a) == isTrad(b);
    }
    return true;
}

std::string buildGeminiLiveSetupJson(const std::string& modelName,
                                     bool /*isDedicatedTranscribe*/,
                                     bool minimalSetup,
                                     const std::string& /*resumptionHandle*/,
                                     const std::string& promptHint,
                                     const std::vector<std::string>& languageCodes,
                                     bool manualActivityDetection) {
    JsonValue setup = JsonValue::object();
    setup["model"] = normalizeGeminiModelPath(modelName.empty() ? "gemini-transcribe-live-1" : modelName);

    JsonValue genCfg = JsonValue::object();
    JsonValue modalities = JsonValue::array();
    modalities.push_back("TEXT");
    genCfg["responseModalities"] = std::move(modalities);
    setup["generationConfig"] = std::move(genCfg);

    JsonValue iat = JsonValue::object();
    JsonValue langArr = JsonValue::array();
    if (!minimalSetup) {
        for (const auto& code : sanitizeGeminiLanguageCodes(languageCodes)) langArr.push_back(code);
        const auto vocab = parseGeminiCustomVocabulary(promptHint);
        if (!vocab.empty()) {
            JsonValue arr = JsonValue::array();
            for (const auto& t : vocab) arr.push_back(t);
            iat["customVocabulary"] = std::move(arr);
        }
    }
    if (manualActivityDetection || !minimalSetup) {
        setup["realtimeInputConfig"] = makeGeminiRealtimeActivityCfg(manualActivityDetection);
    }
    iat["languageCodes"] = std::move(langArr);
    setup["inputAudioTranscription"] = std::move(iat);

    JsonValue root = JsonValue::object();
    root["setup"] = std::move(setup);
    return root.dump();
}

std::string sanitizeRealtimeGlossaryHint(const std::string& raw, size_t maxBytes) {
    std::string clean = trimAscii(raw);
    if (clean.size() <= maxBytes) return clean;
    clean = trimAscii(truncateUtf8Bytes(clean, maxBytes));
    size_t cut = std::string::npos;
    for (const char* delim : { ";", "\n", "\xEF\xBC\x9B" }) {
        const size_t p = clean.rfind(delim);
        if (p != std::string::npos && (cut == std::string::npos || p > cut)) cut = p;
    }
    if (cut != std::string::npos && cut >= 4u) clean = trimAscii(clean.substr(0, cut));
    return clean;
}

std::string buildGeminiLiveTranslateSetupJson(const std::string& modelName,
                                              const std::string& targetLanguageCode,
                                              bool minimalSetup,
                                              const std::string& resumptionHandle,
                                              const std::string& promptHint,
                                              const std::string& glossaryHint,
                                              const std::vector<std::string>& languageCodes) {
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
        const auto cleanLangs = sanitizeGeminiLanguageCodes(languageCodes);
        if (!cleanLangs.empty()) {
            JsonValue langArr = JsonValue::array();
            for (const auto& code : cleanLangs) langArr.push_back(code);
            iat["languageCodes"] = std::move(langArr);
        }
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
        setup["realtimeInputConfig"] = makeGeminiRealtimeActivityCfg(false);
        const std::string cleanGloss = sanitizeRealtimeGlossaryHint(glossaryHint, 960);
        if (!cleanGloss.empty()) {
            JsonValue sysPart = JsonValue::object();
            sysPart["text"] = cleanGloss;
            JsonValue sysParts = JsonValue::array();
            sysParts.push_back(std::move(sysPart));
            JsonValue sysInst = JsonValue::object();
            sysInst["parts"] = std::move(sysParts);
            setup["systemInstruction"] = std::move(sysInst);
        }
        JsonValue resump = JsonValue::object();
        if (!resumptionHandle.empty()) resump["handle"] = resumptionHandle;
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
    const std::string b64 = base64Encode(raw, sampleCount * sizeof(int16_t));
    static constexpr const char kPrefix[] = "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
    static constexpr const char kSuffix[] = "\"}}}";
    std::string out;
    out.reserve(sizeof(kPrefix) - 1 + b64.size() + sizeof(kSuffix) - 1);
    out.append(kPrefix, sizeof(kPrefix) - 1);
    out.append(b64);
    out.append(kSuffix, sizeof(kSuffix) - 1);
    return out;
}

std::string buildGeminiLiveAudioStreamEndJson() { return "{\"realtimeInput\":{\"audioStreamEnd\":true}}"; }
std::string buildGeminiLiveActivityStartJson()  { return "{\"realtimeInput\":{\"activityStart\":{}}}"; }
std::string buildGeminiLiveActivityEndJson()    { return "{\"realtimeInput\":{\"activityEnd\":{}}}"; }

uint64_t estimateCaptionUtf8Tokens(const std::string& utf8) {
    if (utf8.empty()) return 0;
    uint64_t asciiBytes = 0, nonAsciiCps = 0;
    for (size_t i = 0; i < utf8.size(); ) {
        if (static_cast<unsigned char>(utf8[i]) < 0x80u) { ++asciiBytes; ++i; }
        else { decodeUtf8Codepoint(utf8, i); ++nonAsciiCps; }
    }
    return ((asciiBytes + 3ULL) / 4ULL) + nonAsciiCps;
}

bool parseGeminiLiveServerMessage(const std::string& jsonText, GeminiLiveServerEvent& out) {
    out = GeminiLiveServerEvent{};
    // Fast path for 24kHz PCM audio-only `modelTurn` frames from `gemini-4-live-translate` (~16KB each).
    if (jsonText.size() > 1024u && jsonText.find("\"modelTurn\"") != std::string::npos &&
        jsonText.find("Transcription\"") == std::string::npos &&
        jsonText.find("\"turnComplete\"") == std::string::npos &&
        jsonText.find("\"generationComplete\"") == std::string::npos &&
        jsonText.find("\"interrupted\"") == std::string::npos &&
        jsonText.find("\"goAway\"") == std::string::npos &&
        jsonText.find("\"sessionResumptionUpdate\"") == std::string::npos &&
        jsonText.find("\"voiceActivity\"") == std::string::npos &&
        jsonText.find("\"usageMetadata\"") == std::string::npos) {
        out.hasModelOutput = true;
        return true;
    }

    JsonValue root;
    if (!JsonValue::parse(jsonText, root) || !root.isObject()) return false;

    if (root.has("setupComplete")) out.isSetupComplete = true;
    if (root.has("goAway") && root.get("goAway").isObject()) {
        out.isGoAway = true;
        out.goAwayTimeLeft = root.get("goAway").get("timeLeft").asString();
    }
    if (root.has("sessionResumptionUpdate") && root.get("sessionResumptionUpdate").isObject()) {
        const auto& sru = root.get("sessionResumptionUpdate");
        out.hasResumptionUpdate = true;
        out.resumptionHandle = sru.get("newHandle").asString();
        out.resumptionValid = sru.get("resumable").asBool(!out.resumptionHandle.empty());
    }
    if (root.has("voiceActivity") && root.get("voiceActivity").isObject()) {
        const auto& va = root.get("voiceActivity");
        const std::string vaType = !va.get("voiceActivityType").asString().empty()
            ? va.get("voiceActivityType").asString() : va.get("type").asString();
        if (vaType == "ACTIVITY_START") out.voiceActivityStart = true;
        else if (vaType == "ACTIVITY_END") out.voiceActivityEnd = true;
        const std::string offStr = trimAscii(va.get("audioOffset").asString());
        if (offStr.size() >= 2u && offStr.back() == 's' && offStr.front() >= '0' && offStr.front() <= '9') {
            uint64_t sec = 0, ms = 0;
            size_t p = 0;
            bool ok = true;
            while (p + 1u < offStr.size() && offStr[p] >= '0' && offStr[p] <= '9') {
                sec = sec * 10ULL + static_cast<uint64_t>(offStr[p++] - '0');
                if (sec > 864000ULL) { ok = false; break; }
            }
            if (ok && p + 1u < offStr.size() && offStr[p] == '.') {
                ++p;
                uint64_t scale = 100ULL;
                while (p + 1u < offStr.size() && offStr[p] >= '0' && offStr[p] <= '9') {
                    if (scale > 0ULL) { ms += static_cast<uint64_t>(offStr[p] - '0') * scale; scale /= 10ULL; }
                    ++p;
                }
            }
            if (ok && p + 1u == offStr.size()) {
                out.hasVoiceActivityOffset = true;
                out.voiceActivityOffsetMs = sec * 1000ULL + ms;
            }
        }
    }
    if (root.has("usageMetadata") && root.get("usageMetadata").isObject()) {
        const auto& um = root.get("usageMetadata");
        const int64_t pTok = um.get("promptTokenCount").asInt(0);
        const int64_t rTok = um.has("responseTokenCount")
            ? um.get("responseTokenCount").asInt(0) : um.get("candidatesTokenCount").asInt(0);
        const int64_t tTok = um.get("totalTokenCount").asInt(0);
        out.usagePromptTokens = static_cast<uint32_t>(std::max<int64_t>(0, pTok));
        out.usageTotalTokens = (tTok > 0)
            ? static_cast<uint32_t>(tTok)
            : (out.usagePromptTokens + static_cast<uint32_t>(std::max<int64_t>(0, rTok)));
    }
    if (root.has("serverContent") && root.get("serverContent").isObject()) {
        const auto& sc = root.get("serverContent");
        out.turnComplete = sc.get("turnComplete").asBool(false);
        out.generationComplete = sc.get("generationComplete").asBool(false);
        out.interrupted = sc.get("interrupted").asBool(false);
        if (sc.has("modelTurn") && sc.get("modelTurn").isObject()) out.hasModelOutput = true;
        if (sc.has("interimInputTranscription") && sc.get("interimInputTranscription").isObject()) {
            const auto& iit = sc.get("interimInputTranscription");
            out.interimText = stripGeminiControlTokens(iit.get("text").asString());
            const std::string ilc = iit.get("languageCode").asString();
            if (!ilc.empty()) out.inputLanguageCode = ilc;
        }
        if (sc.has("inputTranscription") && sc.get("inputTranscription").isObject()) {
            const auto& it = sc.get("inputTranscription");
            out.hasInputTransObj = true;
            out.finalText = stripGeminiControlTokens(it.get("text").asString());
            const std::string flc = it.get("languageCode").asString();
            if (!flc.empty()) out.inputLanguageCode = flc;
            out.inputFinished = it.get("finished").asBool(false);
        }
        if (sc.has("outputTranscription") && sc.get("outputTranscription").isObject()) {
            const auto& ot = sc.get("outputTranscription");
            out.hasOutputTransObj = true;
            out.outputTransText = stripGeminiControlTokens(ot.get("text").asString());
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
    const std::string cleanHint = trimAscii(truncateUtf8Bytes(trimAscii(promptHint), 600));
    if (!cleanHint.empty()) trans["prompt"] = cleanHint;

    JsonValue input = JsonValue::object();
    input["format"] = std::move(fmt);
    input["transcription"] = std::move(trans);
    if (useServerVad) {
        JsonValue vad = JsonValue::object();
        vad["type"] = "server_vad";
        vad["threshold"] = 0.5;
        vad["prefix_padding_ms"] = 250;
        vad["silence_duration_ms"] = 500;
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
    const std::string b64 = base64Encode(raw, sampleCount * sizeof(int16_t));
    static constexpr const char kPrefix[] = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"";
    static constexpr const char kSuffix[] = "\"}";
    std::string out;
    out.reserve(sizeof(kPrefix) - 1 + b64.size() + sizeof(kSuffix) - 1);
    out.append(kPrefix, sizeof(kPrefix) - 1);
    out.append(b64);
    out.append(kSuffix, sizeof(kSuffix) - 1);
    return out;
}

std::string buildOpenAiRealtimeAudioCommitJson() { return "{\"type\":\"input_audio_buffer.commit\"}"; }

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
    } else if ((out.type == "error" || out.type == "conversation.item.input_audio_transcription.failed") &&
               root.get("error").isObject()) {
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
        if (!hasPrev) { prevSample = s0; hasPrev = true; }
        const int32_t y0 = (static_cast<int32_t>(prevSample) + 2 * static_cast<int32_t>(s0) + 1) / 3;
        const int32_t y1 = (2 * static_cast<int32_t>(s0) + static_cast<int32_t>(s1) + 1) / 3;
        out24k.push_back(static_cast<int16_t>(std::clamp<int32_t>(y0, -32768, 32767)));
        out24k.push_back(static_cast<int16_t>(std::clamp<int32_t>(y1, -32768, 32767)));
        out24k.push_back(s1);
        prevSample = s1;
    };

    out24k.reserve(((count + (hasPendingOdd ? 1u : 0u)) / 2u) * 3u);
    size_t idx = 0;
    if (hasPendingOdd) { emitPair(pendingOdd, in16k[0]); hasPendingOdd = false; idx = 1; }
    while (idx + 1 < count) { emitPair(in16k[idx], in16k[idx + 1]); idx += 2; }
    if (idx < count) { pendingOdd = in16k[idx]; hasPendingOdd = true; }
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

void RealtimeCaptionSession::flushOpenAiPendingItems(bool force) {
    std::lock_guard<std::mutex> elk(emitMu_);
    std::vector<CaptionTurnUpdate> toEmit;
    uint32_t finalsCount = 0;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (openaiCompleted_.empty() && (!force || !oaiHadOpenInterim_)) return;
        const uint64_t now = platform::monotonicMs();
        if (!force && (activeOpenAiItemRxMs_ == 0 || now < activeOpenAiItemRxMs_ + 2500ULL)) return;

        auto takeTurnId = [&](const std::string& id) {
            auto tit = openaiItemTurnIds_.find(id);
            const uint64_t tid = (tit != openaiItemTurnIds_.end()) ? tit->second : ++nextTurnId_;
            if (tit != openaiItemTurnIds_.end()) openaiItemTurnIds_.erase(tit);
            return tid;
        };
        while (!openaiItemOrder_.empty()) {
            const std::string headId = openaiItemOrder_.front();
            auto cit = openaiCompleted_.find(headId);
            if (cit != openaiCompleted_.end()) {
                const uint64_t tid = takeTurnId(headId);
                const std::string text = std::move(cit->second);
                openaiCompleted_.erase(cit);
                openaiItemDeltas_.erase(headId);
                openaiItemOrder_.pop_front();
                if (activeOpenAiItemId_ == headId) { lastEmittedInterim_.clear(); oaiHadOpenInterim_ = false; }
                if (!text.empty()) { toEmit.push_back(CaptionTurnUpdate{ tid, text, text, true }); ++finalsCount; }
            } else if (force || !openaiCompleted_.empty()) {
                auto dit = openaiItemDeltas_.find(headId);
                const std::string text = (dit != openaiItemDeltas_.end())
                    ? sanitizeCaptionTranscript(dit->second, false) : std::string{};
                const uint64_t tid = takeTurnId(headId);
                if (dit != openaiItemDeltas_.end()) openaiItemDeltas_.erase(dit);
                openaiItemOrder_.pop_front();
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = false;
                if (!text.empty()) { toEmit.push_back(CaptionTurnUpdate{ tid, text, text, true }); ++finalsCount; }
            } else {
                break;
            }
        }
        activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
        activeOpenAiItemRxMs_ = activeOpenAiItemId_.empty() ? 0 : now;
        if (!force && !activeOpenAiItemId_.empty()) {
            auto nit = openaiItemDeltas_.find(activeOpenAiItemId_);
            if (nit != openaiItemDeltas_.end()) {
                const std::string nextInt = sanitizeCaptionTranscript(nit->second, true);
                if (!nextInt.empty()) {
                    auto ntit = openaiItemTurnIds_.find(activeOpenAiItemId_);
                    const uint64_t ntid = (ntit != openaiItemTurnIds_.end())
                        ? ntit->second : (openaiItemTurnIds_[activeOpenAiItemId_] = ++nextTurnId_);
                    lastEmittedInterim_ = nextInt;
                    oaiHadOpenInterim_ = true;
                    toEmit.push_back(CaptionTurnUpdate{ ntid, {}, nextInt, false });
                }
            }
        }
    }
    if (finalsCount > 0) serverFinalSeq_.fetch_add(finalsCount, std::memory_order_acq_rel);
    for (const auto& u : toEmit) emitTurnUpdateLocked(u);
}

void RealtimeCaptionSession::handleOpenAiIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                      const std::string& jsonText) {
    OpenAiRealtimeServerEvent ev;
    if (!parseOpenAiRealtimeServerMessage(jsonText, ev)) return;

    if (ev.type == "session.updated" || ev.type == "transcription_session.updated") {
        { std::lock_guard<std::mutex> wlk(connState->mu); connState->setupComplete = true; }
        connState->cv.notify_all();
        return;
    }
    if (ev.type == "error") {
        const std::string detail = ev.errorMessage.empty() ? ev.errorCode : ev.errorMessage;
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            if (!connState->setupComplete) {
                connState->peerError = detail;
                connState->peerClosed = true;
                connState->wakeLoop.store(true, std::memory_order_release);
                connState->cv.notify_all();
                return;
            }
        }
        logWarn("RealtimeCaption [OpenAI]: server error: " + detail);
        return;
    }
    if (!connState->routingActive.load(std::memory_order_acquire)) return;

    const uint64_t nowMs = platform::monotonicMs();
    auto registerItemLocked = [&](const std::string& id, bool checkCompleted) -> uint64_t {
        if (!id.empty() && std::find(openaiItemOrder_.begin(), openaiItemOrder_.end(), id) == openaiItemOrder_.end() &&
            (!checkCompleted || openaiCompleted_.find(id) == openaiCompleted_.end())) {
            openaiItemOrder_.push_back(id);
            if (openaiItemOrder_.size() > 32u) {
                const std::string dropId = openaiItemOrder_.front();
                openaiItemOrder_.pop_front();
                openaiItemDeltas_.erase(dropId);
                openaiItemTurnIds_.erase(dropId);
                openaiCompleted_.erase(dropId);
                if (activeOpenAiItemId_ == dropId) {
                    activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                    activeOpenAiItemRxMs_ = activeOpenAiItemId_.empty() ? 0 : nowMs;
                }
            }
        }
        auto tit = openaiItemTurnIds_.find(id);
        const uint64_t tid = (tit != openaiItemTurnIds_.end()) ? tit->second : (openaiItemTurnIds_[id] = ++nextTurnId_);
        if (activeOpenAiItemId_.empty() && !id.empty()) {
            activeOpenAiItemId_ = id;
            activeOpenAiItemRxMs_ = nowMs;
        }
        return tid;
    };
    auto takeTurnIdLocked = [&](const std::string& id) {
        auto tit = openaiItemTurnIds_.find(id);
        const uint64_t tid = (tit != openaiItemTurnIds_.end()) ? tit->second : ++nextTurnId_;
        if (tit != openaiItemTurnIds_.end()) openaiItemTurnIds_.erase(tit);
        return tid;
    };

    if (ev.type == "input_audio_buffer.speech_started") {
        oaiServerInSpeech_.store(true, std::memory_order_release);
        noteServerRx(nowMs);
        return;
    }
    if (ev.type == "input_audio_buffer.speech_stopped" || ev.type == "input_audio_buffer.committed") {
        if (ev.type == "input_audio_buffer.committed") {
            oaiServerInSpeech_.store(false, std::memory_order_release);
            if (!ev.itemId.empty()) {
                std::lock_guard<std::mutex> plk(parseMu_);
                registerItemLocked(ev.itemId, true);
            }
        }
        noteServerRx(nowMs);
        return;
    }

    std::lock_guard<std::mutex> elk(emitMu_);

    auto drainReadyOpenAiLocked = [&](std::vector<CaptionTurnUpdate>& outVec, uint32_t& outFinals) {
        while (!activeOpenAiItemId_.empty()) {
            auto cit = openaiCompleted_.find(activeOpenAiItemId_);
            if (cit == openaiCompleted_.end()) break;
            const std::string doneId = activeOpenAiItemId_;
            const uint64_t tid = takeTurnIdLocked(doneId);
            const std::string txt = std::move(cit->second);
            openaiCompleted_.erase(cit);
            openaiItemDeltas_.erase(doneId);
            openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), doneId),
                                   openaiItemOrder_.end());
            activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
            lastEmittedInterim_.clear();
            oaiHadOpenInterim_ = false;
            if (!txt.empty()) { outVec.push_back(CaptionTurnUpdate{ tid, txt, txt, true }); ++outFinals; }
        }
        activeOpenAiItemRxMs_ = activeOpenAiItemId_.empty() ? 0 : nowMs;
        if (!activeOpenAiItemId_.empty()) {
            auto nit = openaiItemDeltas_.find(activeOpenAiItemId_);
            if (nit != openaiItemDeltas_.end()) {
                const std::string nextBuffered = sanitizeCaptionTranscript(nit->second, true);
                if (!nextBuffered.empty()) {
                    const uint64_t nextTid = registerItemLocked(activeOpenAiItemId_, false);
                    lastEmittedInterim_ = nextBuffered;
                    oaiHadOpenInterim_ = true;
                    outVec.push_back(CaptionTurnUpdate{ nextTid, {}, nextBuffered, false });
                }
            }
        }
    };

    if (ev.type == "conversation.item.input_audio_transcription.failed") {
        logWarn("RealtimeCaption [OpenAI]: item transcription failed (" + ev.itemId + "): " +
                (ev.errorMessage.empty() ? ev.errorCode : ev.errorMessage));
        std::vector<CaptionTurnUpdate> toEmit;
        uint32_t finalsCount = 0;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            openaiItemDeltas_.erase(ev.itemId);
            openaiItemTurnIds_.erase(ev.itemId);
            openaiCompleted_.erase(ev.itemId);
            if (!ev.itemId.empty()) {
                openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), ev.itemId),
                                       openaiItemOrder_.end());
            }
            if (activeOpenAiItemId_ == ev.itemId) {
                activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = false;
                drainReadyOpenAiLocked(toEmit, finalsCount);
            }
        }
        if (finalsCount > 0) serverFinalSeq_.fetch_add(finalsCount, std::memory_order_acq_rel);
        for (const auto& u : toEmit) emitTurnUpdateLocked(u);
        return;
    }

    if (ev.type == "conversation.item.input_audio_transcription.delta") {
        if (ev.delta.empty()) return;
        std::string interim;
        uint64_t itemTurnId = 0;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            itemTurnId = registerItemLocked(ev.itemId, false);
            std::string& buf = openaiItemDeltas_[ev.itemId];
            buf += ev.delta;
            if (ev.itemId.empty() || ev.itemId == activeOpenAiItemId_) {
                activeOpenAiItemRxMs_ = nowMs;
                const std::string clean = sanitizeCaptionTranscript(buf, true);
                if (!clean.empty() && clean != lastEmittedInterim_) {
                    lastEmittedInterim_ = clean;
                    oaiHadOpenInterim_ = true;
                    interim = clean;
                }
            }
        }
        noteServerRx(nowMs);
        if (!interim.empty()) emitTurnUpdateLocked(CaptionTurnUpdate{ itemTurnId, {}, interim, false });
        return;
    }

    if (ev.type == "conversation.item.input_audio_transcription.completed") {
        std::vector<CaptionTurnUpdate> toEmit;
        uint32_t finalsCount = 0;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            auto it = openaiItemDeltas_.find(ev.itemId);
            const std::string rawFinal = !ev.transcript.empty()
                ? ev.transcript : (it != openaiItemDeltas_.end() ? it->second : std::string{});
            const std::string finalStr = sanitizeCaptionTranscript(rawFinal, false);

            if (!ev.itemId.empty() && !activeOpenAiItemId_.empty() && ev.itemId != activeOpenAiItemId_ &&
                (activeOpenAiItemRxMs_ == 0 || nowMs < activeOpenAiItemRxMs_ + 2500ULL)) {
                registerItemLocked(ev.itemId, false);
                openaiCompleted_[ev.itemId] = finalStr;
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
            } else if (!ev.itemId.empty() && !activeOpenAiItemId_.empty() && ev.itemId != activeOpenAiItemId_) {
                const std::string staleId = activeOpenAiItemId_;
                auto sdit = openaiItemDeltas_.find(staleId);
                const std::string staleTxt = (sdit != openaiItemDeltas_.end())
                    ? sanitizeCaptionTranscript(sdit->second, false) : std::string{};
                const uint64_t stid = takeTurnIdLocked(staleId);
                if (sdit != openaiItemDeltas_.end()) openaiItemDeltas_.erase(sdit);
                openaiCompleted_.erase(staleId);
                openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), staleId),
                                       openaiItemOrder_.end());
                if (!staleTxt.empty() || oaiHadOpenInterim_) {
                    toEmit.push_back(CaptionTurnUpdate{ stid, staleTxt, staleTxt, true });
                    ++finalsCount;
                }
                registerItemLocked(ev.itemId, false);
                openaiCompleted_[ev.itemId] = finalStr;
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
                activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                activeOpenAiItemRxMs_ = nowMs;
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = false;
                drainReadyOpenAiLocked(toEmit, finalsCount);
            } else {
                const uint64_t doneTurnId = takeTurnIdLocked(ev.itemId);
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
                if (!ev.itemId.empty()) {
                    openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), ev.itemId),
                                           openaiItemOrder_.end());
                }
                if (openaiItemDeltas_.size() > 32u) {
                    openaiItemDeltas_.clear(); openaiItemTurnIds_.clear();
                    openaiCompleted_.clear(); openaiItemOrder_.clear();
                }
                const bool sealOpenInterim = (ev.itemId.empty() || activeOpenAiItemId_ == ev.itemId) && oaiHadOpenInterim_;
                activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = false;
                if (!finalStr.empty() || sealOpenInterim) {
                    CaptionTurnUpdate doneUpd{ doneTurnId, finalStr, finalStr, true };
                    doneUpd.retractOpenTurn = finalStr.empty();
                    toEmit.push_back(std::move(doneUpd));
                    ++finalsCount;
                }
                drainReadyOpenAiLocked(toEmit, finalsCount);
            }
        }
        noteServerRx(nowMs);
        if (finalsCount > 0) serverFinalSeq_.fetch_add(finalsCount, std::memory_order_acq_rel);
        for (const auto& u : toEmit) emitTurnUpdateLocked(u);
    }
}

void RealtimeCaptionSession::discardOpenTurn() {
    openInterimEstTokens_.store(0, std::memory_order_release);
    openTurnLastTextChangeMs_.store(0, std::memory_order_release);
    turnDiscardedSeq_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> elk(emitMu_);
    std::lock_guard<std::mutex> plk(parseMu_);
    geminiTurnId_ = 0;
    uncommittedVadSpans_.clear();
    vadSpanClosed_ = false;
    lastEmittedInterim_.clear();
    lastInterimLangCode_.clear();
    manualTurnAccounted_ = false;
    oaiHadOpenInterim_ = false;
    openaiItemDeltas_.clear();
    openaiItemTurnIds_.clear();
    openaiCompleted_.clear();
    openaiItemOrder_.clear();
    activeOpenAiItemId_.clear();
    activeOpenAiItemRxMs_ = 0;
    liveTransInAccum_.clear();
    liveTransOutAccum_.clear();
    liveTransLastInLang_.clear();
    liveTransTurnId_ = 0;
    liveTransLastUpdateMs_ = 0;
    liveTransLastInMs_ = 0;
    liveTransInputFinished_ = false;
}

std::vector<int16_t> RealtimeCaptionSession::drainPendingPcm16() {
    std::vector<int16_t> out;
    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        for (auto& item : sendQueue_) {
            if (item.kind == OutboundItem::Kind::AudioPcm16k && !item.pcm.empty()) {
                out.insert(out.end(), item.pcm.begin(), item.pcm.end());
            }
        }
        sendQueue_.clear();
    }
    {
        std::lock_guard<std::mutex> alk(audioMu_);
        for (auto& pr : preRoll_) out.insert(out.end(), pr.begin(), pr.end());
        preRoll_.clear();
        if (!chunkAccum_.empty()) {
            out.insert(out.end(), chunkAccum_.begin(), chunkAccum_.end());
            chunkAccum_.clear();
        }
        streamAwake_ = false;
        silentChunksSinceVoice_ = activeChunksSinceCommit_ = bgmDipChunks_ = 0;
        speechLeveler_.reset();
    }
    return out;
}

bool RealtimeCaptionSession::hasActiveUnfinalizedTurn(GeminiLiveWireMode wireMode) {
    std::lock_guard<std::mutex> plk(parseMu_);
    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) return oaiHadOpenInterim_;
    if (wireMode == GeminiLiveWireMode::LiveTranslate) return !liveTransInAccum_.empty();
    return geminiTurnId_ != 0 || !uncommittedVadSpans_.empty();
}

bool isRealtimeAuthOrBillingFatalError(const std::string& msg) {
    const std::string low = toLowerAscii(msg);
    for (const char* transient : { "429", "rate limit", "rate_limit", "too many requests",
                                   "quota", "resource_exhausted", "resource exhausted",
                                   "502", "503", "504", "overload" }) {
        if (low.find(transient) != std::string::npos) return false;
    }
    for (const char* fatal : { "http 401", "http 402", "invalid api key", "invalid_api_key",
                               "api key not valid", "api_key_invalid", "unauthorized", "billing" }) {
        if (low.find(fatal) != std::string::npos) return true;
    }
    return low.find("api key") != std::string::npos &&
           (low.find("invalid") != std::string::npos || low.find("missing") != std::string::npos ||
            low.find("expired") != std::string::npos || low.find("revoked") != std::string::npos ||
            low.find("incorrect") != std::string::npos || low.find("http 400") != std::string::npos ||
            low.find("http 403") != std::string::npos || low.find("1008") != std::string::npos);
}

bool isSignificantRealtimeVocabUpdate(const std::string& prev, const std::string& next) {
    if (prev.empty()) return !next.empty();
    if (next.empty()) return false;
    auto splitItems = [](const std::string& s) {
        std::unordered_set<std::string> out;
        const std::string norm = normalizeRealtimeVocabDelimiters(s);
        for (size_t start = 0; start <= norm.size(); ) {
            size_t sep = norm.find(',', start);
            if (sep == std::string::npos) sep = norm.size();
            const std::string tok = toLowerAscii(trimAscii(norm.substr(start, sep - start)));
            if (!tok.empty()) out.insert(tok);
            if (sep == norm.size()) break;
            start = sep + 1;
        }
        return out;
    };
    const auto oldSet = splitItems(prev), newSet = splitItems(next);
    size_t added = 0, removed = 0;
    for (const auto& t : newSet) if (oldSet.find(t) == oldSet.end()) ++added;
    for (const auto& t : oldSet) if (newSet.find(t) == newSet.end()) ++removed;
    const size_t diff = added + removed;
    return diff >= 4u || (diff * 5u >= std::max<size_t>(1u, oldSet.size()) * 2u);
}

} // namespace hoverdict
