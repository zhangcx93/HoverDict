#include "audio/tts_voices.h"
#include "audio/tts_lang.h"
#include "ai/ai_chat_transport.h"
#include "ai/http_client.h"
#include "common/config.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_set>

namespace hoverdict {

namespace {

using namespace ai_detail;

bool endsWithAscii(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() > n && s.compare(s.size() - n, n, suffix) == 0;
}

TtsVoiceGender parseGenderString(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    if (lo == "female" || lo == "f") return TtsVoiceGender::Female;
    if (lo == "male" || lo == "m") return TtsVoiceGender::Male;
    if (lo == "neutral") return TtsVoiceGender::Neutral;
    return TtsVoiceGender::Unspecified;
}

std::string normalizeDemoLangKey(const std::string& raw, const std::string& accent) {
    const std::string norm = normalizeLanguageHintTag(raw);
    const bool isUk = (toLowerAscii(trimAscii(accent)) == "uk");
    if (norm == "en-GB") return "en-GB";
    if (norm == "en") return isUk ? "en-GB" : "en-US";
    if (norm == "zh-CN" || norm == "zh-TW" || norm == "ja" || norm == "ko" ||
        norm == "es" || norm == "fr" || norm == "de" || norm == "ru" ||
        norm == "tr" || norm == "ar" || norm == "pt" || norm == "it") {
        return norm;
    }
    const std::string lo = toLowerAscii(trimAscii(raw));
    if (lo == "en-us") return "en-US";
    if (lo == "en-gb" || lo == "en-uk") return "en-GB";
    if (lo == "zh") return "zh-CN";
    return {};
}

bool isKokoroUkVoice(const std::string& voiceId) {
    const std::string lo = toLowerAscii(trimAscii(voiceId));
    return lo.rfind("bf_", 0) == 0 || lo.rfind("bm_", 0) == 0;
}

bool isKokoroUsVoice(const std::string& voiceId) {
    const std::string lo = toLowerAscii(trimAscii(voiceId));
    return lo.rfind("af_", 0) == 0 || lo.rfind("am_", 0) == 0;
}

bool isBailianUkVoice(const std::string& voiceId) {
    const std::string lo = toLowerAscii(trimAscii(voiceId));
    return lo == "emily_v3.1" || lo == "luna_v3.1" || lo == "eric_v3.1" || lo == "luca_v3.1";
}

bool isBailianUsVoice(const std::string& voiceId) {
    static constexpr const char* kUs[] = {
        "abby_v3.1", "annie_v3.1", "ava_v3.1", "beth_v3.1", "betty_v3.1",
        "cally_v3.1", "cindy_v3.1", "donna_v3.1", "andy_v3.1", "brian_v3.1", "david_v3.1"
    };
    const std::string lo = toLowerAscii(trimAscii(voiceId));
    for (const char* v : kUs) {
        if (lo == v) return true;
    }
    return false;
}

bool isLfmSupportedDemoLang(const std::string& demoLang) {
    return demoLang == "en-US" || demoLang == "en-GB" || demoLang == "zh-CN" ||
           demoLang == "zh-TW" || demoLang == "ja" || demoLang == "ko" ||
           demoLang == "es" || demoLang == "fr" || demoLang == "de" ||
           demoLang == "tr" || demoLang == "ar" || demoLang == "pt" || demoLang == "it";
}

bool isBailianMultilingualDemoLang(const std::string& demoLang) {
    return demoLang == "en-US" || demoLang == "en-GB" || demoLang == "zh-CN" ||
           demoLang == "zh-TW" || demoLang == "ja" || demoLang == "ko" ||
           demoLang == "es" || demoLang == "fr" || demoLang == "de" ||
           demoLang == "ru" || demoLang == "pt" || demoLang == "it";
}

} // namespace

bool isLegacyQwen3TtsModelName(const std::string& model) {
    return toLowerAscii(trimAscii(model)).rfind("qwen3-tts", 0) == 0;
}

bool isLegacyQwen3TtsVoiceName(const std::string& voice) {
    static constexpr const char* kVoices[] = {
        "cherry", "serena", "ethan", "chelsie", "momo", "vivian", "maia", "kai", "bella", "ryan"
    };
    const std::string lo = toLowerAscii(trimAscii(voice));
    for (const char* v : kVoices) {
        if (lo == v) return true;
    }
    return false;
}

bool isBailianEnglishOnlyVoice(const std::string& voice) {
    return isBailianUkVoice(voice) || isBailianUsVoice(voice);
}

bool isKnownBailianTtsVoice(const std::string& voice) {
    const std::string lo = toLowerAscii(trimAscii(voice));
    if (lo.empty()) return false;
    if (isLegacyQwen3TtsVoiceName(lo) || lo.rfind("long", 0) == 0 || lo == "xunanchuan_v3.1") return true;
    return endsWithAscii(lo, "_v3.1") || endsWithAscii(lo, "_v3") || endsWithAscii(lo, "_v2");
}

bool isKnownGeminiTtsVoice(const std::string& voice) {
    const std::string lo = toLowerAscii(trimAscii(voice));
    if (lo.empty()) return false;
    for (const auto& v : officialGeminiTtsVoices()) {
        if (toLowerAscii(v.id) == lo) return true;
    }
    return false;
}

bool isKnownOpenAiTtsVoice(const std::string& voice) {
    const std::string lo = toLowerAscii(trimAscii(voice));
    if (lo.empty()) return false;
    for (const auto& v : officialOpenAiTtsVoices()) {
        if (toLowerAscii(v.id) == lo) return true;
    }
    return false;
}

const std::vector<TtsVoiceOption>& officialGeminiTtsVoices() {
    using G = TtsVoiceGender;
    static const std::vector<TtsVoiceOption> kVoices = {
        { "Kore",          "Kore",          G::Female, "Firm",          "", true  },
        { "Zephyr",        "Zephyr",        G::Female, "Bright",        "", false },
        { "Puck",          "Puck",          G::Male,   "Upbeat",        "", false },
        { "Charon",        "Charon",        G::Male,   "Informative",   "", false },
        { "Fenrir",        "Fenrir",        G::Male,   "Excitable",     "", false },
        { "Leda",          "Leda",          G::Female, "Youthful",      "", false },
        { "Orus",          "Orus",          G::Male,   "Firm",          "", false },
        { "Aoede",         "Aoede",         G::Female, "Breezy",        "", false },
        { "Callirrhoe",    "Callirrhoe",    G::Female, "Easy-going",    "", false },
        { "Autonoe",       "Autonoe",       G::Female, "Bright",        "", false },
        { "Enceladus",     "Enceladus",     G::Male,   "Breathy",       "", false },
        { "Iapetus",       "Iapetus",       G::Male,   "Clear",         "", false },
        { "Umbriel",       "Umbriel",       G::Male,   "Easy-going",    "", false },
        { "Algieba",       "Algieba",       G::Male,   "Smooth",        "", false },
        { "Despina",       "Despina",       G::Female, "Smooth",        "", false },
        { "Erinome",       "Erinome",       G::Female, "Clear",         "", false },
        { "Algenib",       "Algenib",       G::Male,   "Gravelly",      "", false },
        { "Rasalgethi",    "Rasalgethi",    G::Male,   "Informative",   "", false },
        { "Laomedeia",     "Laomedeia",     G::Female, "Upbeat",        "", false },
        { "Achernar",      "Achernar",      G::Female, "Soft",          "", false },
        { "Alnilam",       "Alnilam",       G::Male,   "Firm",          "", false },
        { "Schedar",       "Schedar",       G::Male,   "Even",          "", false },
        { "Gacrux",        "Gacrux",        G::Female, "Mature",        "", false },
        { "Pulcherrima",   "Pulcherrima",   G::Female, "Forward",       "", false },
        { "Achird",        "Achird",        G::Male,   "Friendly",      "", false },
        { "Zubenelgenubi", "Zubenelgenubi", G::Male,   "Casual",        "", false },
        { "Vindemiatrix",  "Vindemiatrix",  G::Female, "Gentle",        "", false },
        { "Sadachbia",     "Sadachbia",     G::Male,   "Lively",        "", false },
        { "Sadaltager",    "Sadaltager",    G::Male,   "Knowledgeable", "", false },
        { "Sulafat",       "Sulafat",       G::Female, "Warm",          "", false }
    };
    return kVoices;
}

const std::vector<TtsVoiceOption>& officialOpenAiTtsVoices() {
    using G = TtsVoiceGender;
    static const std::vector<TtsVoiceOption> kVoices = {
        { "coral",   "Coral",   G::Female,  "Warm & friendly",      "", true  },
        { "marin",   "Marin",   G::Female,  "Natural & clear (HD)", "", false },
        { "cedar",   "Cedar",   G::Male,    "Warm & clear (HD)",    "", false },
        { "alloy",   "Alloy",   G::Neutral, "Balanced & clear",     "", false },
        { "ash",     "Ash",     G::Male,    "Crisp & conversational","", false },
        { "ballad",  "Ballad",  G::Male,    "Expressive & lyrical", "", false },
        { "echo",    "Echo",    G::Male,    "Smooth & resonant",    "", false },
        { "fable",   "Fable",   G::Neutral, "Expressive & British", "", false },
        { "nova",    "Nova",    G::Female,  "Bright & energetic",   "", false },
        { "onyx",    "Onyx",    G::Male,    "Deep & authoritative", "", false },
        { "sage",    "Sage",    G::Female,  "Calm & thoughtful",    "", false },
        { "shimmer", "Shimmer", G::Female,  "Soft & gentle",        "", false },
        { "verse",   "Verse",   G::Male,    "Versatile & rhythmic", "", false }
    };
    return kVoices;
}

const std::vector<TtsVoiceOption>& officialBailianTtsVoices(const std::string& model) {
    using G = TtsVoiceGender;
    if (isLegacyQwen3TtsModelName(model)) {
        static const std::vector<TtsVoiceOption> kLegacy = {
            { "Cherry",  "Cherry (芊悦)",  G::Female, "Warm & cheerful", "", true  },
            { "Serena",  "Serena (苏瑶)",  G::Female, "Gentle",          "", false },
            { "Ethan",   "Ethan (晨煦)",   G::Male,   "Sunny & clear",   "", false },
            { "Chelsie", "Chelsie (千雪)", G::Female, "Expressive",      "", false },
            { "Momo",    "Momo",          G::Female, "Playful",         "", false },
            { "Vivian",  "Vivian",        G::Female, "Crisp",           "", false },
            { "Maia",    "Maia",          G::Female, "Natural",         "", false },
            { "Kai",     "Kai",           G::Male,   "Steady",          "", false },
            { "Bella",   "Bella (萌宝)",   G::Female, "Bright",          "", false },
            { "Ryan",    "Ryan",          G::Male,   "Natural",         "", false }
        };
        return kLegacy;
    }

    static const std::vector<TtsVoiceOption> kV31 = {
        { "",                   "Auto (Smart Multilingual + US/UK)", G::Unspecified, "Abby/Emily for EN · Longan Lingxin for ZH/JA/KO+", "",      true,  true  },
        { "longanlingxin_v3.1", "Longan Lingxin (龙安灵心)",          G::Female,      "Flagship · Multilingual & Dialects",              "",      false, false },
        { "longanhuan_v3.1",    "Longan Huan (龙安欢)",              G::Female,      "Warm · Multilingual & Dialects",                  "",      false, false },
        { "longanfengyue_v3.1", "Longan Fengyue (龙安风悦)",         G::Female,      "Expressive · Multilingual & Dialects",            "",      false, false },
        { "xunanchuan_v3.1",    "Xu Nanchuan (许南川)",              G::Male,        "Flagship · Multilingual & Dialects",              "",      false, false },
        { "Abby_v3.1",          "Abby",                              G::Female,      "Native American English",                         "en-US", false, false },
        { "Emily_v3.1",         "Emily",                             G::Female,      "Native British English",                          "en-GB", false, false },
        { "Annie_v3.1",         "Annie",                             G::Female,      "American English",                                "en-US", false, false },
        { "Ava_v3.1",           "Ava",                               G::Female,      "American English",                                "en-US", false, false },
        { "Beth_v3.1",          "Beth",                              G::Female,      "American English",                                "en-US", false, false },
        { "Betty_v3.1",         "Betty",                             G::Female,      "American English",                                "en-US", false, false },
        { "Cally_v3.1",         "Cally",                             G::Female,      "American English",                                "en-US", false, false },
        { "Cindy_v3.1",         "Cindy",                             G::Female,      "American English",                                "en-US", false, false },
        { "Donna_v3.1",         "Donna",                             G::Female,      "American English",                                "en-US", false, false },
        { "Andy_v3.1",          "Andy",                              G::Male,        "American English",                                "en-US", false, false },
        { "Brian_v3.1",         "Brian",                             G::Male,        "American English",                                "en-US", false, false },
        { "David_v3.1",         "David",                             G::Male,        "American English",                                "en-US", false, false },
        { "Luna_v3.1",          "Luna",                              G::Female,      "British English",                                 "en-GB", false, false },
        { "Eric_v3.1",          "Eric",                              G::Male,        "British English",                                 "en-GB", false, false },
        { "Luca_v3.1",          "Luca",                              G::Male,        "British English",                                 "en-GB", false, false }
    };
    return kV31;
}

const std::vector<TtsVoiceOption>& localTtsVoicesForFamily(LocalTtsFamily family) {
    using G = TtsVoiceGender;
    if (family == LocalTtsFamily::Kokoro) {
        static const std::vector<TtsVoiceOption> kKokoro = {
            { "",            "Auto (US Heart / UK Emma)", G::Unspecified, "Follows English Accent setting", "",      true,  true  },
            { "af_heart",    "Heart (af_heart)",          G::Female,      "Warm flagship",                  "en-US", false, false },
            { "af_bella",    "Bella (af_bella)",          G::Female,      "Clear & natural",                "en-US", false, false },
            { "af_sarah",    "Sarah (af_sarah)",          G::Female,      "Calm narrator",                  "en-US", false, false },
            { "af_nicole",   "Nicole (af_nicole)",        G::Female,      "Soft & smooth",                  "en-US", false, false },
            { "af_sky",      "Sky (af_sky)",              G::Female,      "Bright",                         "en-US", false, false },
            { "af_nova",     "Nova (af_nova)",            G::Female,      "Crisp",                          "en-US", false, false },
            { "af_alloy",    "Alloy (af_alloy)",          G::Female,      "Balanced",                       "en-US", false, false },
            { "af_aoede",    "Aoede (af_aoede)",          G::Female,      "Expressive",                     "en-US", false, false },
            { "af_jessica",  "Jessica (af_jessica)",      G::Female,      "Conversational",                 "en-US", false, false },
            { "af_kore",     "Kore (af_kore)",            G::Female,      "Firm",                           "en-US", false, false },
            { "af_river",    "River (af_river)",          G::Female,      "Calm",                           "en-US", false, false },
            { "am_adam",     "Adam (am_adam)",            G::Male,        "Clear narrator",                 "en-US", false, false },
            { "am_michael",  "Michael (am_michael)",      G::Male,        "Warm & steady",                  "en-US", false, false },
            { "am_echo",     "Echo (am_echo)",            G::Male,        "Resonant",                       "en-US", false, false },
            { "am_eric",     "Eric (am_eric)",            G::Male,        "Conversational",                 "en-US", false, false },
            { "am_fenrir",   "Fenrir (am_fenrir)",        G::Male,        "Energetic",                      "en-US", false, false },
            { "am_liam",     "Liam (am_liam)",            G::Male,        "Natural",                        "en-US", false, false },
            { "am_onyx",     "Onyx (am_onyx)",            G::Male,        "Deep",                           "en-US", false, false },
            { "am_puck",     "Puck (am_puck)",            G::Male,        "Upbeat",                         "en-US", false, false },
            { "bf_emma",     "Emma (bf_emma)",            G::Female,      "British flagship",               "en-GB", false, false },
            { "bf_alice",    "Alice (bf_alice)",          G::Female,      "British clear",                  "en-GB", false, false },
            { "bf_isabella", "Isabella (bf_isabella)",    G::Female,      "British warm",                   "en-GB", false, false },
            { "bf_lily",     "Lily (bf_lily)",            G::Female,      "British bright",                 "en-GB", false, false },
            { "bm_george",   "George (bm_george)",        G::Male,        "British narrator",               "en-GB", false, false },
            { "bm_daniel",   "Daniel (bm_daniel)",        G::Male,        "British crisp",                  "en-GB", false, false },
            { "bm_fable",    "Fable (bm_fable)",          G::Male,        "British expressive",             "en-GB", false, false },
            { "bm_lewis",    "Lewis (bm_lewis)",          G::Male,        "British deep",                   "en-GB", false, false }
        };
        return kKokoro;
    }
    if (family == LocalTtsFamily::LfmAudio) {
        static const std::vector<TtsVoiceOption> kLfm = {
            { "female", "Female", G::Female, "19 Languages · Default", "", true,  false },
            { "male",   "Male",   G::Male,   "19 Languages",           "", false, false }
        };
        return kLfm;
    }
    if (family == LocalTtsFamily::TinyVoca) {
        static const std::vector<TtsVoiceOption> kTiny = {
            { "F2", "F2 (Female)", G::Female, "Ultra-light CPU English", "en-US", true,  false },
            { "M2", "M2 (Male)",   G::Male,   "Ultra-light CPU English", "en-US", false, false }
        };
        return kTiny;
    }
    static const std::vector<TtsVoiceOption> kGeneric = {
        { "", "Auto (Model Default)", G::Unspecified, "Uses the GGUF model's built-in voice", "", true, true }
    };
    return kGeneric;
}

std::vector<TtsVoiceOption> presetVoicesForEndpointAndModel(const std::string& endpoint,
                                                            const std::string& model) {
    const std::string lowMd = toLowerAscii(trimAscii(model));
    if (lowMd.find("kokoro") != std::string::npos) {
        return localTtsVoicesForFamily(LocalTtsFamily::Kokoro);
    }
    if (lowMd.find("lfm3-audio") != std::string::npos || lowMd.find("lfm2-audio") != std::string::npos) {
        return localTtsVoicesForFamily(LocalTtsFamily::LfmAudio);
    }
    if (lowMd.find("tiny-voca") != std::string::npos || lowMd.find("tinyvoca") != std::string::npos) {
        return localTtsVoicesForFamily(LocalTtsFamily::TinyVoca);
    }
    const CloudConnectorKind kind = detectCloudConnector(endpoint);
    if (kind == CloudConnectorKind::GeminiNative || lowMd.find("gemini") != std::string::npos) {
        return officialGeminiTtsVoices();
    }
    if (kind == CloudConnectorKind::Bailian || lowMd.find("qwen-audio") != std::string::npos ||
        isLegacyQwen3TtsModelName(lowMd)) {
        return officialBailianTtsVoices(model);
    }
    return officialOpenAiTtsVoices();
}

std::vector<TtsVoiceOption> buildSystemTtsVoiceOptions(const std::vector<SystemTtsVoiceInfo>& osVoices) {
    std::vector<TtsVoiceOption> out;
    out.reserve(osVoices.size() + 1);
    out.push_back({
        "",
        "Auto (Best installed voice per language)",
        TtsVoiceGender::Unspecified,
        "Automatically matches utterance language",
        "",
        true,
        true,
        false
    });
    for (const auto& v : osVoices) {
        if (v.id.empty() && v.displayName.empty()) continue;
        TtsVoiceOption opt;
        opt.id = !v.id.empty() ? v.id : v.displayName;
        opt.displayName = !v.displayName.empty() ? v.displayName : v.id;
        opt.gender = parseGenderString(v.gender);
        opt.styleTag = v.quality;
        opt.languageTag = v.language;
        out.push_back(std::move(opt));
    }
    return out;
}

std::string buildGeminiListVoicesUrl(const std::string& endpoint) {
    std::string ep = normalizeEndpointUrl(endpoint);
    std::string origin = parseEndpointUrl(ep).origin;
    if (origin.empty()) origin = "https://generativelanguage.googleapis.com";
    return origin + "/v1beta/voices?page_size=100";
}

std::vector<TtsVoiceOption> parseGeminiVoicesListJson(const std::string& jsonBody) {
    std::vector<TtsVoiceOption> out;
    JsonValue root;
    if (!JsonValue::parse(jsonBody, root) || !root.isObject()) return out;
    const auto& arr = root.get("voices");
    if (!arr.isArray()) return out;
    for (const auto& item : arr.asArray()) {
        if (!item.isObject()) continue;
        std::string id = trimAscii(item.get("id").asString());
        if (id.empty()) {
            std::string name = trimAscii(item.get("name").asString());
            if (name.rfind("voices/", 0) == 0) id = name.substr(7);
        }
        if (id.empty()) continue;
        TtsVoiceOption opt;
        opt.id = id;
        opt.displayName = trimAscii(item.get("display_name").asString());
        if (opt.displayName.empty()) opt.displayName = trimAscii(item.get("displayName").asString());
        if (opt.displayName.empty()) opt.displayName = id;
        opt.gender = parseGenderString(item.get("gender").asString());
        const std::string typeStr = toLowerAscii(trimAscii(item.get("type").asString()));
        std::string desc = trimAscii(item.get("description").asString());
        if (typeStr == "prompted" || typeStr == "replicated") {
            opt.isCustomDiscovered = true;
            opt.styleTag = (typeStr == "replicated") ? "Custom cloned" : "Custom designed";
        } else if (!desc.empty() && desc.size() <= 36) {
            opt.styleTag = desc;
        } else {
            opt.styleTag = "Gemini voice";
        }
        out.push_back(std::move(opt));
    }
    return out;
}

std::vector<TtsVoiceOption> mergeGeminiVoiceCatalog(const std::vector<TtsVoiceOption>& discovered) {
    std::vector<TtsVoiceOption> merged = officialGeminiTtsVoices();
    std::unordered_set<std::string> seen;
    seen.reserve(merged.size() * 2 + discovered.size());
    for (const auto& v : merged) seen.insert(toLowerAscii(v.id));

    for (const auto& d : discovered) {
        const std::string key = toLowerAscii(trimAscii(d.id));
        if (key.empty() || !seen.insert(key).second) continue;
        TtsVoiceOption copy = d;
        copy.isCustomDiscovered = true;
        merged.push_back(std::move(copy));
    }
    return merged;
}

std::vector<TtsVoiceOption> fetchGeminiVoicesFromApi(const std::string& endpoint,
                                                     const std::string& apiKey,
                                                     const std::atomic<bool>* cancelFlag,
                                                     int timeoutMs) {
    const std::string key = trimAscii(apiKey);
    if (key.empty()) return officialGeminiTtsVoices();
    const std::string url = buildGeminiListVoicesUrl(endpoint) + "&key=" + key;
    const HttpResponse r = httpGet(url, "", timeoutMs, cancelFlag);
    if (!r.ok()) return officialGeminiTtsVoices();
    return mergeGeminiVoiceCatalog(parseGeminiVoicesListJson(r.body));
}

TtsVoicePlatform localFamilyToVoicePlatform(LocalTtsFamily family) {
    switch (family) {
        case LocalTtsFamily::Kokoro:   return TtsVoicePlatform::LocalKokoro;
        case LocalTtsFamily::LfmAudio: return TtsVoicePlatform::LocalLfmAudio;
        case LocalTtsFamily::TinyVoca: return TtsVoicePlatform::LocalTinyVoca;
        default:                       return TtsVoicePlatform::LocalGeneric;
    }
}

TtsVoicePlatform resolveActiveTtsVoicePlatform(const AppConfig& cfg,
                                               const std::vector<InstalledModel>& installed) {
    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::CloudApi) {
        if (toLowerAscii(trimAscii(cfg.ttsProvider)) != "cloud") {
            return TtsVoicePlatform::SystemOs;
        }
        const CloudApiMode cm = inferCloudApiMode(cfg.ai);
        if (cm == CloudApiMode::GeminiOfficial)  return TtsVoicePlatform::GeminiOfficial;
        if (cm == CloudApiMode::BailianOfficial) return TtsVoicePlatform::BailianOfficial;
        if (cm == CloudApiMode::OpenAiOfficial)  return TtsVoicePlatform::OpenAiOfficial;
        return TtsVoicePlatform::CloudCustom;
    }

    if (prov == AiProvider::ExternalLocal) {
        const std::string extMode = toLowerAscii(trimAscii(cfg.ai.externalTtsMode));
        if (extMode == "external") return TtsVoicePlatform::ExternalApi;
        if (extMode != "builtin")  return TtsVoicePlatform::SystemOs;
    } else if (prov != AiProvider::BuiltinLocal) {
        return TtsVoicePlatform::SystemOs;
    }

    const std::string ttsId = trimAscii(cfg.ai.activeTtsModelId);
    if (ttsId.empty()) return TtsVoicePlatform::SystemOs;

    LocalTtsFamily fam = detectLocalTtsFamily(ttsId);
    if (fam == LocalTtsFamily::Unknown || fam == LocalTtsFamily::GenericLlamaTts) {
        for (const auto& m : installed) {
            if (m.id == ttsId && m.role == ModelRole::TextToSpeech) {
                LocalTtsFamily f2 = detectLocalTtsFamily(m.displayName);
                if (f2 == LocalTtsFamily::Kokoro || f2 == LocalTtsFamily::LfmAudio || f2 == LocalTtsFamily::TinyVoca) {
                    fam = f2;
                } else {
                    fam = detectLocalTtsFamily(m.modelPath);
                }
                break;
            }
        }
    }
    return localFamilyToVoicePlatform(fam);
}

std::string defaultTtsVoiceForPlatform(TtsVoicePlatform platform, const std::string& accent) {
    switch (platform) {
        case TtsVoicePlatform::SystemOs:        return "";
        case TtsVoicePlatform::GeminiOfficial:  return "Kore";
        case TtsVoicePlatform::BailianOfficial: return ""; // Smart Auto (Abby/Emily EN + longanlingxin_v3.1)
        case TtsVoicePlatform::OpenAiOfficial:  return "coral";
        case TtsVoicePlatform::CloudCustom:     return "";
        case TtsVoicePlatform::LocalKokoro:     return ""; // Auto (af_heart / bf_emma by accent)
        case TtsVoicePlatform::LocalLfmAudio:   return "female";
        case TtsVoicePlatform::LocalTinyVoca:   return "F2";
        case TtsVoicePlatform::LocalGeneric:    return "";
        case TtsVoicePlatform::ExternalApi:     return "";
    }
    (void)accent;
    return "";
}

std::string getConfiguredTtsVoice(const AppConfig& cfg, TtsVoicePlatform platform) {
    switch (platform) {
        case TtsVoicePlatform::SystemOs:        return cfg.effectiveSystemTtsVoice();
        case TtsVoicePlatform::GeminiOfficial:
            return trimAscii(cfg.ai.geminiTtsVoice).empty() ? "Kore" : trimAscii(cfg.ai.geminiTtsVoice);
        case TtsVoicePlatform::BailianOfficial:
            return trimAscii(cfg.ai.bailianTtsVoice);
        case TtsVoicePlatform::OpenAiOfficial:
            return trimAscii(cfg.ai.openaiTtsVoice).empty() ? "coral" : trimAscii(cfg.ai.openaiTtsVoice);
        case TtsVoicePlatform::CloudCustom:
            return trimAscii(cfg.ai.customCloudTtsVoice).empty()
                ? trimAscii(cfg.ttsCloudVoice) : trimAscii(cfg.ai.customCloudTtsVoice);
        case TtsVoicePlatform::LocalKokoro:
            return trimAscii(cfg.ai.localTtsVoiceKokoro);
        case TtsVoicePlatform::LocalLfmAudio:
            return trimAscii(cfg.ai.localTtsVoiceLfm).empty() ? "female" : trimAscii(cfg.ai.localTtsVoiceLfm);
        case TtsVoicePlatform::LocalTinyVoca:
            return trimAscii(cfg.ai.localTtsVoiceTinyVoca).empty() ? "F2" : trimAscii(cfg.ai.localTtsVoiceTinyVoca);
        case TtsVoicePlatform::LocalGeneric:
            return trimAscii(cfg.ai.localTtsVoiceCustom);
        case TtsVoicePlatform::ExternalApi:
            return trimAscii(cfg.ai.externalTtsVoice);
    }
    return {};
}

void setConfiguredTtsVoice(AppConfig& cfg, TtsVoicePlatform platform, const std::string& voiceId) {
    const std::string v = trimAscii(voiceId);
    switch (platform) {
        case TtsVoicePlatform::SystemOs:
            cfg.setEffectiveSystemTtsVoice(v);
            break;
        case TtsVoicePlatform::GeminiOfficial:
            cfg.ai.geminiTtsVoice = v.empty() ? "Kore" : v;
            if (inferCloudApiMode(cfg.ai) == CloudApiMode::GeminiOfficial) cfg.ttsCloudVoice = cfg.ai.geminiTtsVoice;
            break;
        case TtsVoicePlatform::BailianOfficial:
            cfg.ai.bailianTtsVoice = v;
            if (inferCloudApiMode(cfg.ai) == CloudApiMode::BailianOfficial) cfg.ttsCloudVoice = v;
            break;
        case TtsVoicePlatform::OpenAiOfficial:
            cfg.ai.openaiTtsVoice = v.empty() ? "coral" : v;
            if (inferCloudApiMode(cfg.ai) == CloudApiMode::OpenAiOfficial) cfg.ttsCloudVoice = cfg.ai.openaiTtsVoice;
            break;
        case TtsVoicePlatform::CloudCustom:
            cfg.ai.customCloudTtsVoice = v;
            if (inferCloudApiMode(cfg.ai) == CloudApiMode::Custom) cfg.ttsCloudVoice = v;
            break;
        case TtsVoicePlatform::LocalKokoro:
            cfg.ai.localTtsVoiceKokoro = v;
            break;
        case TtsVoicePlatform::LocalLfmAudio:
            cfg.ai.localTtsVoiceLfm = v.empty() ? "female" : v;
            break;
        case TtsVoicePlatform::LocalTinyVoca:
            cfg.ai.localTtsVoiceTinyVoca = v.empty() ? "F2" : v;
            break;
        case TtsVoicePlatform::LocalGeneric:
            cfg.ai.localTtsVoiceCustom = v;
            break;
        case TtsVoicePlatform::ExternalApi:
            cfg.ai.externalTtsVoice = v;
            break;
    }
}

bool ttsVoicePlatformAllowsCustomText(TtsVoicePlatform platform) {
    return platform == TtsVoicePlatform::CloudCustom ||
           platform == TtsVoicePlatform::ExternalApi ||
           platform == TtsVoicePlatform::LocalGeneric;
}

TtsPlatformExtraCaps ttsPlatformExtraCaps(TtsVoicePlatform platform) {
    switch (platform) {
        case TtsVoicePlatform::SystemOs:        return { true,  true,  false };
        case TtsVoicePlatform::GeminiOfficial:  return { true,  false, true  };
        case TtsVoicePlatform::BailianOfficial: return { true,  true,  false };
        case TtsVoicePlatform::OpenAiOfficial:  return { true,  false, true  };
        case TtsVoicePlatform::CloudCustom:     return { true,  false, false };
        case TtsVoicePlatform::LocalKokoro:     return { true,  false, false };
        case TtsVoicePlatform::LocalLfmAudio:   return { true,  false, false };
        case TtsVoicePlatform::LocalTinyVoca:   return { true,  false, false };
        case TtsVoicePlatform::LocalGeneric:    return { true,  false, false };
        case TtsVoicePlatform::ExternalApi:     return { true,  false, false };
    }
    return { true, false, false };
}

namespace {
double clampQuantizedFactor(double v) {
    return std::round(std::clamp(v, 0.5, 2.0) * 100.0) / 100.0;
}
} // namespace

std::string normalizeTtsStyleKey(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    if (lo == "clear" || lo == "warm" || lo == "calm" || lo == "cheerful") return lo;
    return {};
}

double getConfiguredTtsSpeed(const AppConfig& cfg, TtsVoicePlatform platform) {
    switch (platform) {
        case TtsVoicePlatform::SystemOs:        return clampQuantizedFactor(cfg.ttsSystemSpeed);
        case TtsVoicePlatform::GeminiOfficial:  return clampQuantizedFactor(cfg.ai.geminiTtsSpeed);
        case TtsVoicePlatform::BailianOfficial: return clampQuantizedFactor(cfg.ai.bailianTtsSpeed);
        case TtsVoicePlatform::OpenAiOfficial:  return clampQuantizedFactor(cfg.ai.openaiTtsSpeed);
        case TtsVoicePlatform::CloudCustom:     return clampQuantizedFactor(cfg.ai.customCloudTtsSpeed);
        case TtsVoicePlatform::LocalKokoro:     return clampQuantizedFactor(cfg.ai.localTtsSpeedKokoro);
        case TtsVoicePlatform::LocalLfmAudio:   return clampQuantizedFactor(cfg.ai.localTtsSpeedLfm);
        case TtsVoicePlatform::LocalTinyVoca:   return clampQuantizedFactor(cfg.ai.localTtsSpeedTinyVoca);
        case TtsVoicePlatform::LocalGeneric:    return clampQuantizedFactor(cfg.ai.localTtsSpeedCustom);
        case TtsVoicePlatform::ExternalApi:     return clampQuantizedFactor(cfg.ai.externalTtsSpeed);
    }
    return 1.0;
}

void setConfiguredTtsSpeed(AppConfig& cfg, TtsVoicePlatform platform, double speed) {
    const double q = clampQuantizedFactor(speed);
    switch (platform) {
        case TtsVoicePlatform::SystemOs:        cfg.ttsSystemSpeed = q; break;
        case TtsVoicePlatform::GeminiOfficial:  cfg.ai.geminiTtsSpeed = q; break;
        case TtsVoicePlatform::BailianOfficial: cfg.ai.bailianTtsSpeed = q; break;
        case TtsVoicePlatform::OpenAiOfficial:  cfg.ai.openaiTtsSpeed = q; break;
        case TtsVoicePlatform::CloudCustom:     cfg.ai.customCloudTtsSpeed = q; break;
        case TtsVoicePlatform::LocalKokoro:     cfg.ai.localTtsSpeedKokoro = q; break;
        case TtsVoicePlatform::LocalLfmAudio:   cfg.ai.localTtsSpeedLfm = q; break;
        case TtsVoicePlatform::LocalTinyVoca:   cfg.ai.localTtsSpeedTinyVoca = q; break;
        case TtsVoicePlatform::LocalGeneric:    cfg.ai.localTtsSpeedCustom = q; break;
        case TtsVoicePlatform::ExternalApi:     cfg.ai.externalTtsSpeed = q; break;
    }
}

double getConfiguredTtsPitch(const AppConfig& cfg, TtsVoicePlatform platform) {
    if (platform == TtsVoicePlatform::SystemOs)        return clampQuantizedFactor(cfg.ttsSystemPitch);
    if (platform == TtsVoicePlatform::BailianOfficial) return clampQuantizedFactor(cfg.ai.bailianTtsPitch);
    return 1.0;
}

void setConfiguredTtsPitch(AppConfig& cfg, TtsVoicePlatform platform, double pitch) {
    const double q = clampQuantizedFactor(pitch);
    if (platform == TtsVoicePlatform::SystemOs)        cfg.ttsSystemPitch = q;
    else if (platform == TtsVoicePlatform::BailianOfficial) cfg.ai.bailianTtsPitch = q;
}

std::string getConfiguredTtsStyle(const AppConfig& cfg, TtsVoicePlatform platform) {
    if (platform == TtsVoicePlatform::GeminiOfficial) return normalizeTtsStyleKey(cfg.ai.geminiTtsStyle);
    if (platform == TtsVoicePlatform::OpenAiOfficial) return normalizeTtsStyleKey(cfg.ai.openaiTtsStyle);
    return {};
}

void setConfiguredTtsStyle(AppConfig& cfg, TtsVoicePlatform platform, const std::string& styleKey) {
    const std::string k = normalizeTtsStyleKey(styleKey);
    if (platform == TtsVoicePlatform::GeminiOfficial) cfg.ai.geminiTtsStyle = k;
    else if (platform == TtsVoicePlatform::OpenAiOfficial) cfg.ai.openaiTtsStyle = k;
}

const std::vector<double>& ttsSpeedPresets() {
    static const std::vector<double> kPresets = { 0.75, 0.90, 1.00, 1.15, 1.30, 1.50 };
    return kPresets;
}

const std::vector<double>& ttsPitchPresets() {
    static const std::vector<double> kPresets = { 0.85, 1.00, 1.15 };
    return kPresets;
}

const std::vector<std::string>& ttsStylePresets() {
    static const std::vector<std::string> kPresets = { "", "clear", "warm", "calm", "cheerful" };
    return kPresets;
}

int findTtsSpeedPresetIdx(double speed) {
    const auto& p = ttsSpeedPresets();
    int best = 2;
    double bestDiff = 1e9;
    for (size_t i = 0; i < p.size(); ++i) {
        const double d = std::fabs(p[i] - speed);
        if (d < bestDiff) { bestDiff = d; best = static_cast<int>(i); }
    }
    return best;
}

int findTtsPitchPresetIdx(double pitch) {
    const auto& p = ttsPitchPresets();
    int best = 1;
    double bestDiff = 1e9;
    for (size_t i = 0; i < p.size(); ++i) {
        const double d = std::fabs(p[i] - pitch);
        if (d < bestDiff) { bestDiff = d; best = static_cast<int>(i); }
    }
    return best;
}

int findTtsStylePresetIdx(const std::string& styleKey) {
    const std::string k = normalizeTtsStyleKey(styleKey);
    const auto& p = ttsStylePresets();
    for (size_t i = 0; i < p.size(); ++i) {
        if (p[i] == k) return static_cast<int>(i);
    }
    return 0;
}

std::string formatTtsSpeedLabel(double speed) {
    const double q = clampQuantizedFactor(speed);
    char buf[24]{};
    const int hundredths = static_cast<int>(std::llround(q * 100.0));
    if (hundredths % 100 == 0) {
        std::snprintf(buf, sizeof(buf), "%.1fx", q);
    } else if (hundredths % 10 == 0) {
        std::snprintf(buf, sizeof(buf), "%.1fx", q);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2fx", q);
    }
    return buf;
}

std::string ttsSpeedDirectiveEnglish(double speed) {
    if (speed <= 0.80) return "speaking slowly and deliberately";
    if (speed <= 0.94) return "speaking at a slightly relaxed pace";
    if (speed >= 1.40) return "speaking quickly and crisply";
    if (speed >= 1.22) return "speaking at a brisk, lively pace";
    if (speed >= 1.08) return "speaking at a slightly brisk pace";
    return {};
}

std::string ttsStyleDirectiveEnglish(const std::string& styleKey) {
    const std::string k = normalizeTtsStyleKey(styleKey);
    if (k == "clear")    return "slow, clear, and carefully enunciated for language learners";
    if (k == "warm")     return "warm, friendly, and natural conversational tone";
    if (k == "calm")     return "calm, composed, and steady narrator tone";
    if (k == "cheerful") return "bright, upbeat, and cheerful tone";
    return {};
}

std::string formatTtsVoiceGender(TtsVoiceGender g) {
    switch (g) {
        case TtsVoiceGender::Female:  return "Female";
        case TtsVoiceGender::Male:    return "Male";
        case TtsVoiceGender::Neutral: return "Neutral";
        default:                      return {};
    }
}

std::string formatTtsVoiceSubtitle(const TtsVoiceOption& opt) {
    std::string out;
    auto appendPart = [&](const std::string& s) {
        if (s.empty()) return;
        if (!out.empty()) out += " \xC2\xB7 ";
        out += s;
    };
    appendPart(formatTtsVoiceGender(opt.gender));
    appendPart(opt.styleTag);
    if (!opt.languageTag.empty()) {
        appendPart(opt.languageTag);
    } else if (!opt.isAuto && opt.styleTag.find("Multilingual") == std::string::npos &&
               opt.styleTag.find("Languages") == std::string::npos &&
               opt.styleTag.find("English") == std::string::npos) {
        appendPart("Multilingual");
    }
    return out;
}

const TtsVoiceOption* findTtsVoiceOption(const std::vector<TtsVoiceOption>& list,
                                         const std::string& voiceId) {
    const std::string lo = toLowerAscii(trimAscii(voiceId));
    for (const auto& v : list) {
        if (toLowerAscii(trimAscii(v.id)) == lo) return &v;
    }
    return nullptr;
}

const std::vector<TtsDemoSample>& allTtsDemoSamples() {
    static const std::vector<TtsDemoSample> kSamples = {
        { "en-US", "EN-US",    "English (US)",   "Clear American English pronunciation makes every word effortless to understand." },
        { "en-GB", "EN-GB",    "English (UK)",   "Clear British English pronunciation makes every word effortless to understand." },
        { "zh-CN", "\xE4\xB8\xAD\xE6\x96\x87", "\xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87",
          "\xE6\xB8\x85\xE6\x99\xB0\xE8\x87\xAA\xE7\x84\xB6\xE7\x9A\x84\xE6\x99\xAE\xE9\x80\x9A\xE8\xAF\x9D\xE5\x8F\x91\xE9\x9F\xB3\xEF\xBC\x8C\xE8\xAE\xA9\xE6\xAF\x8F\xE4\xB8\xAA\xE8\xAF\x8D\xE8\xAF\xAD\xE9\x83\xBD\xE4\xB8\x80\xE7\x9B\xAE\xE4\xBA\x86\xE7\x84\xB6\xE3\x80\x82" },
        { "zh-TW", "\xE7\xB9\x81\xE9\xAB\x94", "\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87",
          "\xE6\xB8\x85\xE6\x99\xB0\xE8\x87\xAA\xE7\x84\xB6\xE7\x9A\x84\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87\xE7\x99\xBC\xE9\x9F\xB3\xEF\xBC\x8C\xE8\xAE\x93\xE6\xAF\x8F\xE5\x80\x8B\xE8\xA9\x9E\xE8\xAA\x9E\xE9\x83\xBD\xE4\xB8\x80\xE7\x9B\xAE\xE4\xBA\x86\xE7\x84\xB6\xE3\x80\x82" },
        { "ja",    "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E",
          "\xE8\x87\xAA\xE7\x84\xB6\xE3\x81\xA7\xE6\x98\x8E\xE7\x9E\xAD\xE3\x81\xAA\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE7\x99\xBA\xE9\x9F\xB3\xE3\x81\xA7\xE3\x80\x81\xE8\xA8\x80\xE8\x91\x89\xE3\x81\xAE\xE6\x84\x8F\xE5\x91\xB3\xE3\x81\x8C\xE3\x81\x99\xE3\x81\xA3\xE3\x81\xA8\xE4\xBC\x9D\xE3\x82\x8F\xE3\x82\x8A\xE3\x81\xBE\xE3\x81\x99\xE3\x80\x82" },
        { "ko",    "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4", "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4",
          "\xEC\x9E\x90\xEC\x97\xB0\xEC\x8A\xA4\xEB\x9F\xBD\xEA\xB3\xA0 \xEB\x98\x90\xEB\xA0\xB7\xED\x95\x9C \xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4 \xEB\xB0\x9C\xEC\x9D\x8C\xEC\x9C\xBC\xEB\xA1\x9C \xEB\x8B\xA8\xEC\x96\xB4\xEC\x9D\x98 \xEC\x9D\x98\xEB\xAF\xB8\xEB\xA5\xBC \xEC\x89\xBD\xEA\xB2\x8C \xEC\x9D\xB5\xED\x9E\x90 \xEC\x88\x98 \xEC\x9E\x88\xEC\x8A\xB5\xEB\x8B\x88\xEB\x8B\xA4." },
        { "es",    "ES",       "Espa\xC3\xB1ol", "Una pronunciaci\xC3\xB3n clara y natural facilita comprender cada palabra." },
        { "fr",    "FR",       "Fran\xC3\xA7""ais", "Une prononciation claire et naturelle rend chaque mot facile \xC3\xA0 comprendre." },
        { "de",    "DE",       "Deutsch",        "Eine klare und nat\xC3\xBCrliche Aussprache macht jedes Wort leicht verst\xC3\xA4ndlich." },
        { "ru",    "RU",       "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9",
          "\xD0\xA7\xD1\x91\xD1\x82\xD0\xBA\xD0\xBE\xD0\xB5 \xD0\xB8 \xD0\xB5\xD1\x81\xD1\x82\xD0\xB5\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5\xD0\xBD\xD0\xBD\xD0\xBE\xD0\xB5 \xD0\xBF\xD1\x80\xD0\xBE\xD0\xB8\xD0\xB7\xD0\xBD\xD0\xBE\xD1\x88\xD0\xB5\xD0\xBD\xD0\xB8\xD0\xB5 \xD0\xBF\xD0\xBE\xD0\xBC\xD0\xBE\xD0\xB3\xD0\xB0\xD0\xB5\xD1\x82 \xD0\xBB\xD0\xB5\xD0\xB3\xD0\xBA\xD0\xBE \xD0\xBF\xD0\xBE\xD0\xBD\xD1\x8F\xD1\x82\xD1\x8C \xD0\xBA\xD0\xB0\xD0\xB6\xD0\xB4\xD0\xBE\xD0\xB5 \xD1\x81\xD0\xBB\xD0\xBE\xD0\xB2\xD0\xBE." },
        { "tr",    "TR",       "T\xC3\xBCrk\xC3\xA7""e", "A\xC3\xA7\xC4\xB1k ve do\xC4\x9F""al bir telaffuz, her kelimeyi kolayca anlaman\xC4\xB1z\xC4\xB1 sa\xC4\x9Flar." },
        { "ar",    "AR",       "\xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A\xD8\xA9",
          "\xD8\xA7\xD9\x84\xD9\x86\xD8\xB7\xD9\x82 \xD8\xA7\xD9\x84\xD9\x88\xD8\xA7\xD8\xB6\xD8\xAD \xD9\x88\xD8\xA7\xD9\x84\xD8\xB7\xD8\xA8\xD9\x8A\xD8\xB9\xD9\x8A \xD9\x8A\xD8\xAC\xD8\xB9\xD9\x84 \xD9\x81\xD9\x87\xD9\x85 \xD9\x83\xD9\x84 \xD9\x83\xD9\x84\xD9\x85\xD8\xA9 \xD8\xA3\xD9\x85\xD8\xB1\xD8\xA7\xD9\x8B \xD9\x8A\xD8\xB3\xD9\x8A\xD8\xB1\xD8\xA7\xD9\x8B." },
        { "pt",    "PT",       "Portugu\xC3\xAAs", "Uma pron\xC3\xBAncia clara e natural torna cada palavra f\xC3\xA1""cil de entender." },
        { "it",    "IT",       "Italiano",       "Una pronuncia chiara e naturale rende ogni parola facile da comprendere." }
    };
    return kSamples;
}

std::string targetLanguageToDemoLangCode(const std::string& targetLanguage, const std::string& accent) {
    const std::string code = normalizeDemoLangKey(targetLanguage, accent);
    return code.empty() ? ((toLowerAscii(trimAscii(accent)) == "uk") ? "en-GB" : "en-US") : code;
}

std::string sourceLanguageToDemoLangCode(const std::string& sourceLang, const std::string& accent) {
    return normalizeDemoLangKey(sourceLang, accent);
}

bool isDemoLangSupportedByPlatformVoice(TtsVoicePlatform platform,
                                        const std::string& voiceId,
                                        const std::string& voiceLangTag,
                                        const std::string& demoLangCode) {
    if (demoLangCode.empty()) return false;
    if (platform == TtsVoicePlatform::LocalTinyVoca) {
        return demoLangCode == "en-US";
    }
    if (platform == TtsVoicePlatform::LocalKokoro) {
        if (isKokoroUkVoice(voiceId)) return demoLangCode == "en-GB";
        if (isKokoroUsVoice(voiceId)) return demoLangCode == "en-US";
        return demoLangCode == "en-US" || demoLangCode == "en-GB";
    }
    if (platform == TtsVoicePlatform::LocalLfmAudio) {
        return isLfmSupportedDemoLang(demoLangCode);
    }
    if (platform == TtsVoicePlatform::BailianOfficial) {
        if (isBailianUkVoice(voiceId)) return demoLangCode == "en-GB";
        if (isBailianUsVoice(voiceId)) return demoLangCode == "en-US";
        return isBailianMultilingualDemoLang(demoLangCode);
    }
    if (platform == TtsVoicePlatform::SystemOs && !trimAscii(voiceId).empty() && !trimAscii(voiceLangTag).empty()) {
        const std::string vDemo = normalizeDemoLangKey(voiceLangTag, "us");
        if (!vDemo.empty()) return demoLangCode == vDemo;
        const std::string vNorm = normalizeLanguageHintTag(voiceLangTag);
        const std::string dNorm = normalizeLanguageHintTag(demoLangCode);
        if (!vNorm.empty() && !dNorm.empty()) return vNorm == dNorm;
    }
    return true;
}

const TtsDemoSample& findDemoSampleByLangCode(const std::string& demoLangCode,
                                              const std::string& accent) {
    const auto& all = allTtsDemoSamples();
    const std::string lo = toLowerAscii(trimAscii(demoLangCode));
    for (const auto& s : all) {
        if (toLowerAscii(s.langCode) == lo) return s;
    }
    const std::string norm = normalizeDemoLangKey(demoLangCode, accent);
    for (const auto& s : all) {
        if (s.langCode == norm) return s;
    }
    return (toLowerAscii(trimAscii(accent)) == "uk") ? all[1] : all[0];
}

std::vector<TtsDemoSample> demoSamplesForContext(const AppConfig& cfg,
                                                 TtsVoicePlatform platform,
                                                 const std::string& voiceId,
                                                 const std::string& voiceLangTag) {
    std::vector<TtsDemoSample> out;
    std::unordered_set<std::string> seen;

    const std::string targetCode = targetLanguageToDemoLangCode(cfg.targetLanguage, cfg.ttsAccent);
    std::unordered_set<std::string> sourceSet;
    std::vector<std::string> orderedPrefs;

    // Prioritize configured lookup languages + target language at the front so users immediately
    // see trial demos for both their lookup languages and target language.
    auto pushPref = [&](const std::string& code) {
        if (code.empty()) return;
        if (std::find(orderedPrefs.begin(), orderedPrefs.end(), code) == orderedPrefs.end()) {
            orderedPrefs.push_back(code);
        }
    };

    if (!targetCode.empty()) pushPref(targetCode);
    for (const auto& src : cfg.sourceLanguages) {
        const std::string sc = sourceLanguageToDemoLangCode(src, cfg.ttsAccent);
        if (!sc.empty()) {
            sourceSet.insert(sc);
            pushPref(sc);
        }
    }
    // Ensure preferred English accent is near the front for quick A/B comparison
    pushPref((toLowerAscii(trimAscii(cfg.ttsAccent)) == "uk") ? "en-GB" : "en-US");
    pushPref((toLowerAscii(trimAscii(cfg.ttsAccent)) == "uk") ? "en-US" : "en-GB");

    auto tryAdd = [&](const TtsDemoSample& base) {
        if (!isDemoLangSupportedByPlatformVoice(platform, voiceId, voiceLangTag, base.langCode)) return;
        if (!seen.insert(base.langCode).second) return;
        TtsDemoSample item = base;
        item.isTargetLang = (item.langCode == targetCode);
        item.isSourceLang = (sourceSet.find(item.langCode) != sourceSet.end());
        out.push_back(std::move(item));
    };

    for (const auto& code : orderedPrefs) {
        for (const auto& s : allTtsDemoSamples()) {
            if (s.langCode == code) { tryAdd(s); break; }
        }
    }
    for (const auto& s : allTtsDemoSamples()) {
        tryAdd(s);
    }

    // Guarantee at least one playable sample even for an obscure OS voice locale
    if (out.empty()) {
        TtsDemoSample fb = findDemoSampleByLangCode(voiceLangTag.empty() ? targetCode : voiceLangTag, cfg.ttsAccent);
        out.push_back(std::move(fb));
    }
    return out;
}

} // namespace hoverdict
