#include "dict/dict_downloader.h"
#include "ai/http_client.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <unordered_map>

namespace hoverdict {

namespace {

std::string formatApproxWordsLabel(uint32_t hw) {
    if (hw >= 100000) return "~" + std::to_string((hw + 500) / 1000) + "k words";
    if (hw >= 1000) {
        uint32_t tenths = (hw + 50) / 100;
        if (tenths % 10 == 0) return "~" + std::to_string(tenths / 10) + "k words";
        return "~" + std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "k words";
    }
    return std::to_string(hw) + " words";
}

std::string upperShortCode(std::string u) {
    for (char& ch : u) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return u;
}

uint64_t parseJsonUint64(const JsonValue& v) {
    if (v.isString()) return static_cast<uint64_t>(std::strtoull(v.asString().c_str(), nullptr, 10));
    if (v.isNumber()) return static_cast<uint64_t>(std::max(0.0, v.asDouble()));
    return 0;
}

OfficialDictSpec makeCuratedFreeDict(const char* pairName, const char* src, const char* tgt,
                                     uint32_t hw, uint64_t bytes, const char* ver) {
    OfficialDictSpec s;
    s.id = std::string("freedict-") + pairName;
    s.sourceLang = src;
    s.targetLang = tgt;
    s.approxHeadwords = hw;
    s.approxEntriesLabel = formatApproxWordsLabel(hw);
    s.approxDownloadBytes = bytes;
    s.url = std::string("https://download.freedict.org/dictionaries/") + pairName + "/" + ver +
            "/freedict-" + pairName + "-" + ver + ".stardict.tar.xz";
    s.installedHintRelPath = "dicts/" + s.id;
    s.kind = OfficialDictKind::FreeDictTarXz;
    s.displayName = "FreeDict (" + upperShortCode(src) + " → " + upperShortCode(tgt) + ")";
    s.summary = "Open-source FreeDict bilingual StarDict dictionary (" + s.approxEntriesLabel + ").";
    return s;
}

} // namespace

std::string iso639_3ToShortCode(const std::string& code3) {
    std::string c = toLowerAscii(trimAscii(code3));
    if (c.size() == 2) return c;
    static constexpr std::pair<const char*, const char*> kMap[] = {
        { "eng", "en" }, { "zho", "zh" }, { "cmn", "zh" }, { "tur", "tr" },
        { "jpn", "ja" }, { "kor", "ko" }, { "spa", "es" }, { "fra", "fr" },
        { "deu", "de" }, { "rus", "ru" }, { "ara", "ar" }, { "por", "pt" },
        { "ita", "it" }, { "nld", "nl" }, { "pol", "pl" }, { "swe", "sv" },
        { "ell", "el" }, { "hin", "hi" }, { "ces", "cs" }, { "fin", "fi" },
        { "hun", "hu" }, { "dan", "da" }, { "nor", "no" }, { "nob", "no" },
        { "ron", "ro" }, { "ukr", "uk" }, { "bul", "bg" }, { "cat", "ca" },
        { "ind", "id" }, { "lat", "la" }, { "hrv", "hr" }, { "slk", "sk" },
        { "slv", "sl" }, { "srp", "sr" }, { "lit", "lt" }, { "vie", "vi" },
        { "kur", "ku" }, { "ckb", "ku" }, { "kmr", "ku" }, { "afr", "af" }, { "gle", "ga" },
        { "cym", "cy" }, { "isl", "is" }, { "epo", "eo" }, { "bre", "br" },
        { "gla", "gd" }, { "swh", "sw" }, { "swa", "sw" }, { "oci", "oc" },
        { "fas", "fa" }, { "heb", "he" }, { "tha", "th" }, { "msa", "ms" },
        { "est", "et" }, { "lav", "lv" }, { "mkd", "mk" }, { "sqi", "sq" },
        { "bos", "bs" }, { "eus", "eu" }, { "glg", "gl" }, { "mlg", "mg" },
        { "nno", "nn" }, { "san", "sa" }, { "wol", "wo" }
    };
    for (const auto& kv : kMap) if (c == kv.first) return kv.second;
    return c;
}

std::string targetLanguageNameToShortCode(const std::string& targetLanguage) {
    std::string low = toLowerAscii(trimAscii(targetLanguage));
    if (low.empty()) return {};
    if (low.find("chinese") != std::string::npos || low.rfind("zh", 0) == 0) return "zh";
    static constexpr std::pair<const char*, const char*> kNames[] = {
        { "english", "en" }, { "turkish", "tr" }, { "japanese", "ja" }, { "korean", "ko" },
        { "spanish", "es" }, { "french", "fr" },  { "german", "de" },   { "russian", "ru" },
        { "arabic", "ar" },  { "portuguese", "pt" }, { "italian", "it" }, { "dutch", "nl" },
        { "polish", "pl" },  { "swedish", "sv" }, { "greek", "el" },    { "hindi", "hi" }
    };
    for (const auto& kv : kNames) {
        if (low.find(kv.first) != std::string::npos || low == kv.second) return kv.second;
    }
    return iso639_3ToShortCode(low);
}

const std::vector<OfficialDictSpec>& getOfficialDictCatalog() {
    static const std::vector<OfficialDictSpec> kCatalog = []() {
        std::vector<OfficialDictSpec> v = {
            { "ecdict-compact", "ECDICT Core (EN → ZH / EN)", "en", "zh", "en", "~100k words",
              100000, 66000000ULL, "https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.csv",
              "dicts/ecdict.hdict", OfficialDictKind::EcdictCompact,
              "Fast English dictionary with Chinese & English definitions, IPA phonetics, exam tags, and lemmas." },
            { "open-learner-dict", "Open Learner Dict (EN → ZH / EN)", "en", "zh", "en", "~222k words",
              221677, 32321142ULL, "https://github.com/greypapl/open-learner-dict/releases/download/v1.1.0/open-learner-dict-1.1.0-mdx.zip",
              "dicts/open-learner-dict.mdx", OfficialDictKind::MdxZip,
              "Open-source learner dictionary (CC BY-SA 4.0) with bilingual examples, collocations, usage tips, and US/UK IPA." },
            { "ecdict-full", "ECDICT Full (EN → ZH / EN)", "en", "zh", "en", "~770k words",
              770000, 66000000ULL, "https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.csv",
              "dicts/ecdict.hdict", OfficialDictKind::EcdictFull,
              "Complete 770k-entry English dictionary covering rare academic, technical, and domain vocabulary." },
            { "cc-cedict", "CC-CEDICT (ZH → EN)", "zh", "en", "", "~120k words",
              120000, 4000000ULL, "https://www.mdbg.net/chinese/export/cedict/cedict_1_0_ts_utf-8_mdbg.txt.gz",
              "dicts/cedict.hdict", OfficialDictKind::CcCedictGzip,
              "Community Chinese-English dictionary with Simplified & Traditional headwords and Pinyin." }
        };

        struct FdRow { const char* pair; const char* src; const char* tgt; uint32_t hw; uint64_t bytes; const char* ver; };
        static constexpr FdRow kCurated[] = {
            { "eng-tur", "en", "tr",  36589,  2130360ULL, "0.3" },
            { "tur-eng", "tr", "en",   1026,    25524ULL, "0.3" },
            { "deu-tur", "de", "tr",  36219,   435388ULL, "0.2.2" },
            { "tur-deu", "tr", "de",    941,    25796ULL, "0.2.3" },
            { "eng-zho", "en", "zh",  27888,  1235920ULL, "2026.11.26" },
            { "zho-rus", "zh", "ru", 154817,  6769528ULL, "2026.11.26" },
            { "eng-deu", "en", "de", 460315, 26877184ULL, "1.9-fd1" },
            { "deu-eng", "de", "en", 517534, 36436044ULL, "1.9-fd1" },
            { "eng-spa", "en", "es",  68702,  3091948ULL, "2026.11.26" },
            { "spa-eng", "es", "en",   4502,    94784ULL, "0.3.1" },
            { "eng-fra", "en", "fr",   8799,   218960ULL, "0.1.6" },
            { "fra-eng", "fr", "en",   8505,   226632ULL, "0.4.1" },
            { "eng-ita", "en", "it",  55756,  2429684ULL, "2026.11.26" },
            { "ita-eng", "it", "en",  27354,   849808ULL, "2026.11.26" },
            { "eng-por", "en", "pt",  15766,   383564ULL, "0.3" },
            { "por-eng", "pt", "en",  10661,   208716ULL, "0.2" },
            { "eng-rus", "en", "ru",  64622,  3167948ULL, "2026.11.26" },
            { "rus-eng", "ru", "en",  42714,  1266340ULL, "2026.11.26" },
            { "eng-ara", "en", "ar",  87424,  1160860ULL, "0.6.3" },
            { "ara-eng", "ar", "en",  52996,   951860ULL, "0.6.3" },
            { "eng-jpn", "en", "ja",  40241,  1856160ULL, "2026.11.26" },
            { "jpn-eng", "ja", "en", 173747,  6113204ULL, "0.1" },
            { "fra-deu", "fr", "de",  50480,  1725324ULL, "2026.11.26" },
            { "deu-fra", "de", "fr",  64317,  3360792ULL, "2026.11.26" },
            { "fra-spa", "fr", "es",  55492,  1688224ULL, "2026.11.26" },
            { "spa-fra", "es", "fr",  16035,   640768ULL, "2026.11.26" },
            { "fra-ita", "fr", "it",  70533,  2002840ULL, "2026.11.26" },
            { "deu-spa", "de", "es",  39480,  2143528ULL, "2026.11.26" },
            { "eng-nld", "en", "nl",   7714,   248652ULL, "0.2" },
            { "nld-eng", "nl", "en",  22747,   552580ULL, "0.2" },
            { "eng-pol", "en", "pl",  16362,   300976ULL, "0.2.1" },
            { "pol-eng", "pl", "en",  44945,  2308388ULL, "2026.11.26" },
            { "eng-ell", "en", "el",  20973,   387384ULL, "0.1.1" },
            { "ell-eng", "el", "en",  43248,  1087792ULL, "2026.11.26" },
            { "eng-swe", "en", "sv",  45590,  2064612ULL, "2026.11.26" },
            { "eng-hin", "en", "hi",  25642,  1391324ULL, "1.6" },
        };
        v.reserve(3 + sizeof(kCurated) / sizeof(kCurated[0]));
        for (const auto& fd : kCurated) {
            v.push_back(makeCuratedFreeDict(fd.pair, fd.src, fd.tgt, fd.hw, fd.bytes, fd.ver));
        }
        return v;
    }();
    return kCatalog;
}

const OfficialDictSpec* findOfficialDictById(const std::string& id) {
    for (const auto& s : getOfficialDictCatalog()) {
        if (s.id == id) return &s;
    }
    return nullptr;
}

bool parseFreeDictDatabaseJson(const std::string& jsonText, std::vector<OfficialDictSpec>& outSpecs) {
    outSpecs.clear();
    JsonValue root;
    if (!JsonValue::parse(jsonText, root) || !root.isArray()) return false;

    for (const auto& item : root.asArray()) {
        if (!item.isObject()) continue;
        std::string name = trimAscii(item.get("name").asString());
        size_t dash = name.find('-');
        if (dash == std::string::npos || dash == 0 || dash + 1 >= name.size()) continue;
        std::string src3 = name.substr(0, dash);
        std::string tgt3 = name.substr(dash + 1);
        if (tgt3.find('-') != std::string::npos) continue;

        const JsonValue& rels = item.get("releases");
        if (!rels.isArray()) continue;

        std::string sdUrl;
        uint64_t sdSize = 0;
        for (const auto& r : rels.asArray()) {
            if (!r.isObject() || toLowerAscii(r.get("platform").asString()) != "stardict") continue;
            sdUrl = trimAscii(r.get("URL").asString());
            if (sdUrl.empty()) sdUrl = trimAscii(r.get("url").asString());
            if (sdUrl.empty()) continue;
            sdSize = parseJsonUint64(r.get("size"));
            break;
        }
        if (sdUrl.empty()) continue;

        uint32_t hw = static_cast<uint32_t>(parseJsonUint64(item.get("headwords")));
        std::string src = iso639_3ToShortCode(src3);
        std::string tgt = iso639_3ToShortCode(tgt3);
        std::string edition = trimAscii(item.get("edition").asString());

        OfficialDictSpec spec;
        spec.id = "freedict-" + name;
        spec.sourceLang = src;
        spec.targetLang = tgt;
        spec.approxHeadwords = hw;
        spec.approxEntriesLabel = formatApproxWordsLabel(hw);
        spec.approxDownloadBytes = sdSize;
        spec.url = sdUrl;
        spec.installedHintRelPath = "dicts/" + spec.id;
        spec.kind = OfficialDictKind::FreeDictTarXz;
        spec.displayName = "FreeDict (" + upperShortCode(src) + " → " + upperShortCode(tgt) + ")";
        spec.summary = "FreeDict open-source StarDict (" + spec.approxEntriesLabel +
                       (edition.empty() ? ")" : (", v" + edition + ")"));
        outSpecs.push_back(std::move(spec));
    }
    return !outSpecs.empty();
}

bool fetchLiveFreeDictCatalog(std::vector<OfficialDictSpec>& outMergedCatalog,
                              std::string& outError,
                              const std::atomic<bool>* cancelFlag) {
    static std::mutex cacheMu;
    static std::vector<OfficialDictSpec> cachedMerged;
    {
        std::lock_guard<std::mutex> lock(cacheMu);
        if (!cachedMerged.empty()) {
            outMergedCatalog = cachedMerged;
            return true;
        }
    }

    HttpResponse resp = httpGet("https://freedict.org/freedict-database.json", "", 15000, cancelFlag);
    if (!resp.ok()) {
        outError = resp.error.empty() ? ("HTTP " + std::to_string(resp.statusCode)) : resp.error;
        outMergedCatalog = getOfficialDictCatalog();
        return false;
    }

    std::vector<OfficialDictSpec> liveFreeDicts;
    if (!parseFreeDictDatabaseJson(resp.body, liveFreeDicts)) {
        outError = "Failed to parse FreeDict database JSON";
        outMergedCatalog = getOfficialDictCatalog();
        return false;
    }

    std::vector<OfficialDictSpec> merged;
    std::unordered_map<std::string, size_t> idToIdx;
    auto upsert = [&](OfficialDictSpec s) {
        auto it = idToIdx.find(s.id);
        if (it == idToIdx.end()) { idToIdx[s.id] = merged.size(); merged.push_back(std::move(s)); }
        else merged[it->second] = std::move(s);
    };
    for (const auto& base : getOfficialDictCatalog()) {
        if (base.kind != OfficialDictKind::FreeDictTarXz) upsert(base);
    }
    for (auto& fd : liveFreeDicts) upsert(std::move(fd));
    for (const auto& base : getOfficialDictCatalog()) {
        if (idToIdx.find(base.id) == idToIdx.end()) upsert(base);
    }

    std::stable_sort(merged.begin(), merged.end(), [](const OfficialDictSpec& a, const OfficialDictSpec& b) {
        bool aTop = (a.kind != OfficialDictKind::FreeDictTarXz);
        bool bTop = (b.kind != OfficialDictKind::FreeDictTarXz);
        if (aTop != bTop) return aTop > bTop;
        if (a.approxHeadwords != b.approxHeadwords) return a.approxHeadwords > b.approxHeadwords;
        return a.id < b.id;
    });

    {
        std::lock_guard<std::mutex> lock(cacheMu);
        cachedMerged = merged;
    }
    outMergedCatalog = std::move(merged);
    return true;
}

std::vector<std::string> collectDictCatalogLanguages(const std::vector<OfficialDictSpec>& catalog,
                                                     bool isSource) {
    static const std::vector<std::string> kPriority = {
        "en", "zh", "tr", "ja", "ko", "es", "fr", "de", "ru", "ar", "pt", "it",
        "nl", "pl", "sv", "el", "hi", "cs", "fi", "hu", "da", "no", "ro", "uk"
    };
    std::vector<std::string> found;
    auto addUnique = [&](const std::string& code) {
        if (!code.empty() && std::find(found.begin(), found.end(), code) == found.end()) found.push_back(code);
    };
    for (const auto& s : catalog) {
        if (isSource) addUnique(s.sourceLang);
        else { addUnique(s.targetLang); addUnique(s.altTargetLang); }
    }
    auto rank = [&](const std::string& c) -> size_t {
        auto it = std::find(kPriority.begin(), kPriority.end(), c);
        return (it == kPriority.end()) ? 9999 : static_cast<size_t>(it - kPriority.begin());
    };
    std::sort(found.begin(), found.end(), [&](const std::string& a, const std::string& b) {
        size_t ra = rank(a), rb = rank(b);
        return (ra != rb) ? (ra < rb) : (a < b);
    });
    return found;
}

std::vector<OfficialDictSpec> filterDictCatalog(const std::vector<OfficialDictSpec>& catalog,
                                                const std::string& sourceFilter,
                                                const std::string& targetFilter,
                                                const std::string& searchQuery) {
    std::string sf = toLowerAscii(trimAscii(sourceFilter));
    std::string tf = toLowerAscii(trimAscii(targetFilter));
    std::string q = toLowerAscii(trimAscii(searchQuery));
    if (sf == "all" || sf == "*") sf.clear();
    if (tf == "all" || tf == "*") tf.clear();

    std::vector<OfficialDictSpec> out;
    for (const auto& s : catalog) {
        if (!sf.empty() && s.sourceLang != sf) continue;
        if (!tf.empty() && s.targetLang != tf && s.altTargetLang != tf) continue;
        if (!q.empty()) {
            std::string hay = toLowerAscii(s.displayName + " " + s.id + " " + s.sourceLang + " " +
                                           s.targetLang + " " + s.altTargetLang + " " + s.summary);
            if (hay.find(q) == std::string::npos) continue;
        }
        out.push_back(s);
    }
    return out;
}

std::vector<std::string> recommendedDictIdsForConfig(const std::vector<std::string>& sourceLanguages,
                                                     const std::string& targetLanguage) {
    std::vector<std::string> srcs;
    for (const auto& s : sourceLanguages) {
        std::string norm = normalizeSourceLanguageCode(s);
        if (!norm.empty() && std::find(srcs.begin(), srcs.end(), norm) == srcs.end()) srcs.push_back(norm);
    }
    if (srcs.empty()) srcs.push_back("en");
    const std::string tgt = targetLanguageNameToShortCode(targetLanguage);

    std::vector<std::string> out;
    auto pushUnique = [&](const std::string& id) {
        if (std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    };
    const auto& cat = getOfficialDictCatalog();
    auto matchesTgt = [&](const OfficialDictSpec& s, const std::string& t) {
        return !t.empty() && (s.targetLang == t || s.altTargetLang == t);
    };
    for (const auto& src : srcs)
        for (const auto& spec : cat)
            if (spec.sourceLang == src && matchesTgt(spec, tgt)) pushUnique(spec.id);
    for (const auto& src : srcs)
        for (const auto& spec : cat)
            if (spec.sourceLang == src && matchesTgt(spec, "en")) pushUnique(spec.id);
    for (const auto& spec : cat)
        if (spec.sourceLang == "en" && matchesTgt(spec, tgt)) pushUnique(spec.id);
    for (const auto& spec : cat) pushUnique(spec.id);
    return out;
}

} // namespace hoverdict
