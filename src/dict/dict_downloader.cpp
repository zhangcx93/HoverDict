#include "dict/dict_downloader.h"
#include "ai/http_client.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/hdict_reader.h"

#include <windows.h>
#include <miniz.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace fs = std::filesystem;

namespace hoverdict {

namespace {

std::string replaceLiteralNewlines(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') {
            out.push_back('\n');
            ++i;
        } else if (s[i] == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
            out.push_back('\n');
        } else {
            out.push_back(s[i]);
        }
    }
    return trimAscii(out);
}

std::string formatEcdictTags(const std::string& tagStr, const std::string& oxford) {
    static const std::pair<const char*, const char*> kMap[] = {
        { "zk", "\xE4\xB8\xAD\xE8\x80\x83" },
        { "gk", "\xE9\xAB\x98\xE8\x80\x83" },
        { "cet4", "CET4" },
        { "cet6", "CET6" },
        { "ky", "\xE8\x80\x83\xE7\xA0\x94" },
        { "toefl", "TOEFL" },
        { "ielts", "IELTS" },
        { "gre", "GRE" }
    };
    std::vector<std::string> parts;
    std::istringstream iss(tagStr);
    std::string tok;
    while (iss >> tok) {
        std::string low = toLowerAscii(tok);
        for (const auto& kv : kMap) {
            if (low == kv.first) {
                if (std::find(parts.begin(), parts.end(), kv.second) == parts.end()) {
                    parts.push_back(kv.second);
                }
                break;
            }
        }
    }
    if (trimAscii(oxford) == "1" &&
        std::find(parts.begin(), parts.end(), "Oxford") == parts.end()) {
        parts.push_back("Oxford");
    }
    std::string out;
    for (size_t i = 0; i < parts.size() && i < 3; ++i) {
        if (!out.empty()) out += " \xC2\xB7 ";
        out += parts[i];
    }
    return out;
}

std::string parseEcdictLemma(const std::string& exchange) {
    if (exchange.empty()) return {};
    size_t start = 0;
    while (start < exchange.size()) {
        size_t slash = exchange.find('/', start);
        if (slash == std::string::npos) slash = exchange.size();
        if (slash - start > 2 && exchange[start] == '0' && exchange[start + 1] == ':') {
            return trimAscii(exchange.substr(start + 2, slash - start - 2));
        }
        start = slash + 1;
    }
    return {};
}

// Reads one RFC-4180 CSV record from stream (handles embedded quotes and newlines inside quotes).
bool readCsvRecord(std::istream& in, std::vector<std::string>& fields) {
    fields.clear();
    if (!in.good()) return false;
    std::string cur;
    bool inQuotes = false;
    bool anyChar = false;
    char ch = 0;
    while (in.get(ch)) {
        anyChar = true;
        if (inQuotes) {
            if (ch == '"') {
                if (in.peek() == '"') {
                    in.get();
                    cur.push_back('"');
                } else {
                    inQuotes = false;
                }
            } else {
                cur.push_back(ch);
            }
        } else {
            if (ch == '"') {
                inQuotes = true;
            } else if (ch == ',') {
                fields.push_back(std::move(cur));
                cur.clear();
            } else if (ch == '\r') {
                if (in.peek() == '\n') in.get();
                fields.push_back(std::move(cur));
                return true;
            } else if (ch == '\n') {
                fields.push_back(std::move(cur));
                return true;
            } else {
                cur.push_back(ch);
            }
        }
    }
    if (anyChar) {
        fields.push_back(std::move(cur));
        return true;
    }
    return false;
}

void appendPackStr(std::vector<uint8_t>& buf, const std::string& s) {
    uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    uint8_t hdr[2] = { static_cast<uint8_t>(len & 0xFF), static_cast<uint8_t>((len >> 8) & 0xFF) };
    buf.insert(buf.end(), hdr, hdr + 2);
    if (len > 0) {
        buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(s.data()),
                   reinterpret_cast<const uint8_t*>(s.data()) + len);
    }
}

bool runHiddenProcessWait(const std::wstring& cmdLine,
                          const std::wstring& workDir,
                          const std::atomic<bool>* cancelFlag,
                          std::string& outError) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    if (!CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr,
                        workDir.empty() ? nullptr : workDir.c_str(),
                        &si, &pi)) {
        outError = "Failed to launch tar.exe (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    while (true) {
        DWORD w = WaitForSingleObject(pi.hProcess, 100);
        if (w == WAIT_OBJECT_0) break;
        if (cancelFlag && cancelFlag->load()) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            outError = "Cancelled";
            return false;
        }
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitCode != 0) {
        outError = "Archive extraction failed (exit code " + std::to_string(exitCode) + ")";
        return false;
    }
    return true;
}

std::wstring findFirstIfoInDir(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec)) return {};
    for (auto it = fs::recursive_directory_iterator(root, ec);
         !ec && it != fs::recursive_directory_iterator(); ++it) {
        if (it->is_regular_file(ec)) {
            std::wstring ext = it->path().extension().wstring();
            std::string extLow = toLowerAscii(wideToUtf8(ext));
            if (extLow == ".ifo") {
                return it->path().wstring();
            }
        }
    }
    return {};
}

} // namespace

namespace {

std::string formatApproxWordsLabel(uint32_t hw) {
    if (hw >= 100000) {
        return "~" + std::to_string((hw + 500) / 1000) + "k words";
    }
    if (hw >= 1000) {
        uint32_t tenths = (hw + 50) / 100;
        if (tenths % 10 == 0) return "~" + std::to_string(tenths / 10) + "k words";
        return "~" + std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "k words";
    }
    return std::to_string(hw) + " words";
}

std::string upperShortCode(const std::string& c) {
    std::string u = c;
    for (char& ch : u) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return u;
}

OfficialDictSpec makeCuratedFreeDict(const char* pairName,
                                     const char* src,
                                     const char* tgt,
                                     uint32_t hw,
                                     uint64_t bytes,
                                     const char* url) {
    OfficialDictSpec s;
    s.id = std::string("freedict-") + pairName;
    s.sourceLang = src;
    s.targetLang = tgt;
    s.approxHeadwords = hw;
    s.approxEntriesLabel = formatApproxWordsLabel(hw);
    s.approxDownloadBytes = bytes;
    s.url = url;
    s.installedHintRelPath = std::string("dicts/freedict-") + pairName;
    s.kind = OfficialDictKind::FreeDictTarXz;
    s.displayName = "FreeDict (" + upperShortCode(src) + " \xE2\x86\x92 " + upperShortCode(tgt) + ")";
    s.summary = "Open-source FreeDict bilingual StarDict dictionary (" + s.approxEntriesLabel + ").";
    return s;
}

} // namespace

std::string iso639_3ToShortCode(const std::string& code3) {
    std::string c = toLowerAscii(trimAscii(code3));
    if (c.size() == 2) return c;
    static const std::pair<const char*, const char*> kMap[] = {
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
    for (const auto& kv : kMap) {
        if (c == kv.first) return kv.second;
    }
    return c;
}

std::string targetLanguageNameToShortCode(const std::string& targetLanguage) {
    std::string low = toLowerAscii(trimAscii(targetLanguage));
    if (low.empty()) return {};
    if (low.find("chinese") != std::string::npos || low.rfind("zh", 0) == 0) return "zh";
    if (low.find("english") != std::string::npos || low == "en") return "en";
    if (low.find("turkish") != std::string::npos || low == "tr") return "tr";
    if (low.find("japanese") != std::string::npos || low == "ja") return "ja";
    if (low.find("korean") != std::string::npos || low == "ko") return "ko";
    if (low.find("spanish") != std::string::npos || low == "es") return "es";
    if (low.find("french") != std::string::npos || low == "fr") return "fr";
    if (low.find("german") != std::string::npos || low == "de") return "de";
    if (low.find("russian") != std::string::npos || low == "ru") return "ru";
    if (low.find("arabic") != std::string::npos || low == "ar") return "ar";
    if (low.find("portuguese") != std::string::npos || low == "pt") return "pt";
    if (low.find("italian") != std::string::npos || low == "it") return "it";
    if (low.find("dutch") != std::string::npos || low == "nl") return "nl";
    if (low.find("polish") != std::string::npos || low == "pl") return "pl";
    if (low.find("swedish") != std::string::npos || low == "sv") return "sv";
    if (low.find("greek") != std::string::npos || low == "el") return "el";
    if (low.find("hindi") != std::string::npos || low == "hi") return "hi";
    return iso639_3ToShortCode(low);
}

const std::vector<OfficialDictSpec>& getOfficialDictCatalog() {
    static const std::vector<OfficialDictSpec> kCatalog = []() {
        std::vector<OfficialDictSpec> v = {
            {
                "ecdict-compact",
                "ECDICT Core (EN \xE2\x86\x92 ZH / EN)",
                "en",
                "zh",
                "en",
                "~100k words",
                100000,
                66000000ULL,
                "https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.csv",
                "dicts/ecdict.hdict",
                OfficialDictKind::EcdictCompact,
                "Fast English dictionary with Chinese & English definitions, IPA phonetics, exam tags, and lemmas."
            },
            {
                "ecdict-full",
                "ECDICT Full (EN \xE2\x86\x92 ZH / EN)",
                "en",
                "zh",
                "en",
                "~770k words",
                770000,
                66000000ULL,
                "https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.csv",
                "dicts/ecdict.hdict",
                OfficialDictKind::EcdictFull,
                "Complete 770k-entry English dictionary covering rare academic, technical, and domain vocabulary."
            },
            {
                "cc-cedict",
                "CC-CEDICT (ZH \xE2\x86\x92 EN)",
                "zh",
                "en",
                "",
                "~120k words",
                120000,
                4000000ULL,
                "https://www.mdbg.net/chinese/export/cedict/cedict_1_0_ts_utf-8_mdbg.txt.gz",
                "dicts/cedict.hdict",
                OfficialDictKind::CcCedictGzip,
                "Community Chinese-English dictionary with Simplified & Traditional headwords and Pinyin."
            }
        };

        // Verified curated FreeDict StarDict releases across major language pairs (works offline for browsing!)
        const OfficialDictSpec curatedFreeDicts[] = {
            makeCuratedFreeDict("eng-tur", "en", "tr",  36589,  2130360ULL, "https://download.freedict.org/dictionaries/eng-tur/0.3/freedict-eng-tur-0.3.stardict.tar.xz"),
            makeCuratedFreeDict("tur-eng", "tr", "en",   1026,    25524ULL, "https://download.freedict.org/dictionaries/tur-eng/0.3/freedict-tur-eng-0.3.stardict.tar.xz"),
            makeCuratedFreeDict("deu-tur", "de", "tr",  36219,   435388ULL, "https://download.freedict.org/dictionaries/deu-tur/0.2.2/freedict-deu-tur-0.2.2.stardict.tar.xz"),
            makeCuratedFreeDict("tur-deu", "tr", "de",    941,    25796ULL, "https://download.freedict.org/dictionaries/tur-deu/0.2.3/freedict-tur-deu-0.2.3.stardict.tar.xz"),
            makeCuratedFreeDict("eng-zho", "en", "zh",  27888,  1235920ULL, "https://download.freedict.org/dictionaries/eng-zho/2026.11.26/freedict-eng-zho-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("zho-rus", "zh", "ru", 154817,  6769528ULL, "https://download.freedict.org/dictionaries/zho-rus/2026.11.26/freedict-zho-rus-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("eng-deu", "en", "de", 460315, 26877184ULL, "https://download.freedict.org/dictionaries/eng-deu/1.9-fd1/freedict-eng-deu-1.9-fd1.stardict.tar.xz"),
            makeCuratedFreeDict("deu-eng", "de", "en", 517534, 36436044ULL, "https://download.freedict.org/dictionaries/deu-eng/1.9-fd1/freedict-deu-eng-1.9-fd1.stardict.tar.xz"),
            makeCuratedFreeDict("eng-spa", "en", "es",  68702,  3091948ULL, "https://download.freedict.org/dictionaries/eng-spa/2026.11.26/freedict-eng-spa-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("spa-eng", "es", "en",   4502,    94784ULL, "https://download.freedict.org/dictionaries/spa-eng/0.3.1/freedict-spa-eng-0.3.1.stardict.tar.xz"),
            makeCuratedFreeDict("eng-fra", "en", "fr",   8799,   218960ULL, "https://download.freedict.org/dictionaries/eng-fra/0.1.6/freedict-eng-fra-0.1.6.stardict.tar.xz"),
            makeCuratedFreeDict("fra-eng", "fr", "en",   8505,   226632ULL, "https://download.freedict.org/dictionaries/fra-eng/0.4.1/freedict-fra-eng-0.4.1.stardict.tar.xz"),
            makeCuratedFreeDict("eng-ita", "en", "it",  55756,  2429684ULL, "https://download.freedict.org/dictionaries/eng-ita/2026.11.26/freedict-eng-ita-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("ita-eng", "it", "en",  27354,   849808ULL, "https://download.freedict.org/dictionaries/ita-eng/2026.11.26/freedict-ita-eng-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("eng-por", "en", "pt",  15766,   383564ULL, "https://download.freedict.org/dictionaries/eng-por/0.3/freedict-eng-por-0.3.stardict.tar.xz"),
            makeCuratedFreeDict("por-eng", "pt", "en",  10661,   208716ULL, "https://download.freedict.org/dictionaries/por-eng/0.2/freedict-por-eng-0.2.stardict.tar.xz"),
            makeCuratedFreeDict("eng-rus", "en", "ru",  64622,  3167948ULL, "https://download.freedict.org/dictionaries/eng-rus/2026.11.26/freedict-eng-rus-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("rus-eng", "ru", "en",  42714,  1266340ULL, "https://download.freedict.org/dictionaries/rus-eng/2026.11.26/freedict-rus-eng-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("eng-ara", "en", "ar",  87424,  1160860ULL, "https://download.freedict.org/dictionaries/eng-ara/0.6.3/freedict-eng-ara-0.6.3.stardict.tar.xz"),
            makeCuratedFreeDict("ara-eng", "ar", "en",  52996,   951860ULL, "https://download.freedict.org/dictionaries/ara-eng/0.6.3/freedict-ara-eng-0.6.3.stardict.tar.xz"),
            makeCuratedFreeDict("eng-jpn", "en", "ja",  40241,  1856160ULL, "https://download.freedict.org/dictionaries/eng-jpn/2026.11.26/freedict-eng-jpn-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("jpn-eng", "ja", "en", 173747,  6113204ULL, "https://download.freedict.org/dictionaries/jpn-eng/0.1/freedict-jpn-eng-0.1.stardict.tar.xz"),
            makeCuratedFreeDict("fra-deu", "fr", "de",  50480,  1725324ULL, "https://download.freedict.org/dictionaries/fra-deu/2026.11.26/freedict-fra-deu-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("deu-fra", "de", "fr",  64317,  3360792ULL, "https://download.freedict.org/dictionaries/deu-fra/2026.11.26/freedict-deu-fra-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("fra-spa", "fr", "es",  55492,  1688224ULL, "https://download.freedict.org/dictionaries/fra-spa/2026.11.26/freedict-fra-spa-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("spa-fra", "es", "fr",  16035,   640768ULL, "https://download.freedict.org/dictionaries/spa-fra/2026.11.26/freedict-spa-fra-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("fra-ita", "fr", "it",  70533,  2002840ULL, "https://download.freedict.org/dictionaries/fra-ita/2026.11.26/freedict-fra-ita-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("deu-spa", "de", "es",  39480,  2143528ULL, "https://download.freedict.org/dictionaries/deu-spa/2026.11.26/freedict-deu-spa-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("eng-nld", "en", "nl",   7714,   248652ULL, "https://download.freedict.org/dictionaries/eng-nld/0.2/freedict-eng-nld-0.2.stardict.tar.xz"),
            makeCuratedFreeDict("nld-eng", "nl", "en",  22747,   552580ULL, "https://download.freedict.org/dictionaries/nld-eng/0.2/freedict-nld-eng-0.2.stardict.tar.xz"),
            makeCuratedFreeDict("eng-pol", "en", "pl",  16362,   300976ULL, "https://download.freedict.org/dictionaries/eng-pol/0.2.1/freedict-eng-pol-0.2.1.stardict.tar.xz"),
            makeCuratedFreeDict("pol-eng", "pl", "en",  44945,  2308388ULL, "https://download.freedict.org/dictionaries/pol-eng/2026.11.26/freedict-pol-eng-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("eng-ell", "en", "el",  20973,   387384ULL, "https://download.freedict.org/dictionaries/eng-ell/0.1.1/freedict-eng-ell-0.1.1.stardict.tar.xz"),
            makeCuratedFreeDict("ell-eng", "el", "en",  43248,  1087792ULL, "https://download.freedict.org/dictionaries/ell-eng/2026.11.26/freedict-ell-eng-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("eng-swe", "en", "sv",  45590,  2064612ULL, "https://download.freedict.org/dictionaries/eng-swe/2026.11.26/freedict-eng-swe-2026.11.26.stardict.tar.xz"),
            makeCuratedFreeDict("eng-hin", "en", "hi",  25642,  1391324ULL, "https://download.freedict.org/dictionaries/eng-hin/1.6/freedict-eng-hin-1.6.stardict.tar.xz"),
        };
        for (const auto& fd : curatedFreeDicts) v.push_back(fd);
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
    if (!JsonValue::parse(jsonText, root) || !root.isArray()) {
        return false;
    }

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
            if (!r.isObject()) continue;
            if (toLowerAscii(r.get("platform").asString()) != "stardict") continue;
            std::string u = trimAscii(r.get("URL").asString());
            if (u.empty()) u = trimAscii(r.get("url").asString());
            if (u.empty()) continue;
            sdUrl = u;
            const JsonValue& szV = r.get("size");
            if (szV.isString()) {
                sdSize = static_cast<uint64_t>(std::strtoull(szV.asString().c_str(), nullptr, 10));
            } else if (szV.isNumber()) {
                sdSize = static_cast<uint64_t>(std::max(0.0, szV.asDouble()));
            }
            break;
        }
        if (sdUrl.empty()) continue;

        uint32_t hw = 0;
        const JsonValue& hwV = item.get("headwords");
        if (hwV.isString()) {
            hw = static_cast<uint32_t>(std::strtoul(hwV.asString().c_str(), nullptr, 10));
        } else if (hwV.isNumber()) {
            hw = static_cast<uint32_t>(std::max(0.0, hwV.asDouble()));
        }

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
        spec.installedHintRelPath = "dicts/freedict-" + name;
        spec.kind = OfficialDictKind::FreeDictTarXz;
        spec.displayName = "FreeDict (" + upperShortCode(src) + " \xE2\x86\x92 " + upperShortCode(tgt) + ")";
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
    static bool cacheReady = false;
    static std::vector<OfficialDictSpec> cachedMerged;

    {
        std::lock_guard<std::mutex> lock(cacheMu);
        if (cacheReady && !cachedMerged.empty()) {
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

    // Merge: keep non-FreeDict flagship dicts (ECDICT, CC-CEDICT) at top, then update/append all live FreeDict pairs
    std::vector<OfficialDictSpec> merged;
    std::unordered_map<std::string, size_t> idToIdx;
    for (const auto& base : getOfficialDictCatalog()) {
        if (base.kind != OfficialDictKind::FreeDictTarXz) {
            idToIdx[base.id] = merged.size();
            merged.push_back(base);
        }
    }
    for (auto& fd : liveFreeDicts) {
        auto it = idToIdx.find(fd.id);
        if (it == idToIdx.end()) {
            idToIdx[fd.id] = merged.size();
            merged.push_back(std::move(fd));
        } else {
            merged[it->second] = std::move(fd);
        }
    }
    // Keep any curated FreeDict entry if not already in live JSON
    for (const auto& base : getOfficialDictCatalog()) {
        if (idToIdx.find(base.id) == idToIdx.end()) {
            idToIdx[base.id] = merged.size();
            merged.push_back(base);
        }
    }

    // Sort: flagship non-FreeDict first, then by headwords descending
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
        cacheReady = true;
    }
    outMergedCatalog = std::move(merged);
    return true;
}

std::vector<std::string> collectDictCatalogLanguages(const std::vector<OfficialDictSpec>& catalog,
                                                     bool isSource) {
    static const std::vector<std::string> kPriorityOrder = {
        "en", "zh", "tr", "ja", "ko", "es", "fr", "de", "ru", "ar", "pt", "it",
        "nl", "pl", "sv", "el", "hi", "cs", "fi", "hu", "da", "no", "ro", "uk"
    };

    std::vector<std::string> found;
    auto addUnique = [&](const std::string& code) {
        if (code.empty()) return;
        if (std::find(found.begin(), found.end(), code) == found.end()) {
            found.push_back(code);
        }
    };
    for (const auto& s : catalog) {
        if (isSource) {
            addUnique(s.sourceLang);
        } else {
            addUnique(s.targetLang);
            if (!s.altTargetLang.empty()) addUnique(s.altTargetLang);
        }
    }

    std::sort(found.begin(), found.end(), [&](const std::string& a, const std::string& b) {
        auto pa = std::find(kPriorityOrder.begin(), kPriorityOrder.end(), a);
        auto pb = std::find(kPriorityOrder.begin(), kPriorityOrder.end(), b);
        size_t ia = (pa == kPriorityOrder.end()) ? 9999 : static_cast<size_t>(pa - kPriorityOrder.begin());
        size_t ib = (pb == kPriorityOrder.end()) ? 9999 : static_cast<size_t>(pb - kPriorityOrder.begin());
        if (ia != ib) return ia < ib;
        return a < b;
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
        if (!norm.empty() && std::find(srcs.begin(), srcs.end(), norm) == srcs.end()) {
            srcs.push_back(norm);
        }
    }
    if (srcs.empty()) srcs.push_back("en");
    const std::string tgt = targetLanguageNameToShortCode(targetLanguage);

    std::vector<std::string> out;
    auto pushUnique = [&](const std::string& id) {
        if (std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    };

    const auto& cat = getOfficialDictCatalog();
    // 1) Exact (source -> target) matches first
    for (const auto& src : srcs) {
        for (const auto& spec : cat) {
            if (spec.sourceLang == src &&
                (!tgt.empty() && (spec.targetLang == tgt || spec.altTargetLang == tgt))) {
                pushUnique(spec.id);
            }
        }
    }
    // 2) Pivot matches (source -> en, or en -> target)
    for (const auto& src : srcs) {
        for (const auto& spec : cat) {
            if (spec.sourceLang == src && (spec.targetLang == "en" || spec.altTargetLang == "en")) {
                pushUnique(spec.id);
            }
        }
    }
    if (!tgt.empty()) {
        for (const auto& spec : cat) {
            if (spec.sourceLang == "en" && (spec.targetLang == tgt || spec.altTargetLang == tgt)) {
                pushUnique(spec.id);
            }
        }
    }
    // 3) Append remaining catalog items
    for (const auto& spec : cat) {
        pushUnique(spec.id);
    }
    return out;
}

bool writeHdictFile(const std::wstring& outPath,
                    const std::string& dictName,
                    std::vector<HdictRawEntry> entries,
                    std::string& outError) {
    if (entries.empty()) {
        outError = "No dictionary entries to pack";
        return false;
    }

    // Deduplicate by exact lowercase key (preferring richer definitions)
    std::unordered_map<std::string, size_t> seen;
    seen.reserve(entries.size());
    std::vector<HdictRawEntry> unique;
    unique.reserve(entries.size());
    for (auto& e : entries) {
        if (e.key.empty()) continue;
        auto it = seen.find(e.key);
        if (it == seen.end()) {
            seen[e.key] = unique.size();
            unique.push_back(std::move(e));
        } else {
            auto& prev = unique[it->second];
            if (prev.zh.empty() && !e.zh.empty()) {
                prev = std::move(e);
            } else if (prev.en.empty() && !e.en.empty()) {
                prev.en = std::move(e.en);
            }
        }
    }

    // Sort in exact byte-wise order matching HdictReader::lookupExact's std::memcmp
    std::sort(unique.begin(), unique.end(), [](const HdictRawEntry& a, const HdictRawEntry& b) {
        size_t n = std::min(a.key.size(), b.key.size());
        int cmp = std::memcmp(a.key.data(), b.key.data(), n);
        if (cmp != 0) return cmp < 0;
        return a.key.size() < b.key.size();
    });

    constexpr uint32_t kBlockSize = 8192;
    std::vector<std::vector<uint8_t>> compBlocks;
    std::vector<uint32_t> uncompSizes;
    std::vector<HdictIndexEntry> indexEntries;
    indexEntries.reserve(unique.size());
    std::string keyPool;
    keyPool.reserve(unique.size() * 12);

    std::vector<uint8_t> curBlock;
    curBlock.reserve(kBlockSize + 2048);

    auto flushBlock = [&]() -> bool {
        if (curBlock.empty()) return true;
        mz_ulong destLen = mz_compressBound(static_cast<mz_ulong>(curBlock.size()));
        std::vector<uint8_t> compressed(destLen);
        int st = mz_compress2(compressed.data(), &destLen,
                              curBlock.data(), static_cast<mz_ulong>(curBlock.size()),
                              MZ_DEFAULT_LEVEL);
        if (st != MZ_OK) {
            outError = "miniz compression failed";
            return false;
        }
        compressed.resize(destLen);
        uncompSizes.push_back(static_cast<uint32_t>(curBlock.size()));
        compBlocks.push_back(std::move(compressed));
        curBlock.clear();
        return true;
    };

    std::vector<uint8_t> recBuf;
    recBuf.reserve(512);
    for (const auto& e : unique) {
        recBuf.clear();
        appendPackStr(recBuf, e.headword);
        appendPackStr(recBuf, e.phonetic);
        appendPackStr(recBuf, e.tags);
        appendPackStr(recBuf, e.lemma);
        appendPackStr(recBuf, e.zh);
        appendPackStr(recBuf, e.en);

        if (!curBlock.empty() && curBlock.size() + recBuf.size() > kBlockSize) {
            if (!flushBlock()) return false;
        }

        HdictIndexEntry ie{};
        ie.keyOffset = static_cast<uint32_t>(keyPool.size());
        ie.keyLen = static_cast<uint32_t>(e.key.size());
        ie.blockIdx = static_cast<uint32_t>(compBlocks.size());
        ie.offsetInBlock = static_cast<uint32_t>(curBlock.size());
        indexEntries.push_back(ie);

        keyPool.append(e.key);
        curBlock.insert(curBlock.end(), recBuf.begin(), recBuf.end());
    }
    if (!flushBlock()) return false;

    std::error_code ec;
    fs::path targetPath(outPath);
    if (targetPath.has_parent_path()) {
        fs::create_directories(targetPath.parent_path(), ec);
    }

    std::wstring tmpPath = outPath + L".tmp";
    std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        outError = "Cannot create output dictionary file";
        return false;
    }

    HdictHeader hdr{};
    std::memcpy(hdr.magic, "HDICT001", 8);
    hdr.version = 1;
    hdr.numEntries = static_cast<uint32_t>(indexEntries.size());
    hdr.numBlocks = static_cast<uint32_t>(compBlocks.size());
    hdr.blockSize = kBlockSize;

    // Reserve header space
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));

    std::vector<HdictBlockMeta> metas;
    metas.reserve(compBlocks.size());
    uint64_t offset = sizeof(HdictHeader);
    for (size_t i = 0; i < compBlocks.size(); ++i) {
        HdictBlockMeta bm{};
        bm.fileOffset = offset;
        bm.compressedSize = static_cast<uint32_t>(compBlocks[i].size());
        bm.uncompressedSize = uncompSizes[i];
        metas.push_back(bm);
        ofs.write(reinterpret_cast<const char*>(compBlocks[i].data()),
                  static_cast<std::streamsize>(compBlocks[i].size()));
        offset += compBlocks[i].size();
    }

    hdr.indexOffset = offset;
    ofs.write(reinterpret_cast<const char*>(indexEntries.data()),
              static_cast<std::streamsize>(indexEntries.size() * sizeof(HdictIndexEntry)));
    offset += indexEntries.size() * sizeof(HdictIndexEntry);

    hdr.keyPoolOffset = offset;
    ofs.write(keyPool.data(), static_cast<std::streamsize>(keyPool.size()));
    offset += keyPool.size();

    hdr.blockTableOffset = offset;
    ofs.write(reinterpret_cast<const char*>(metas.data()),
              static_cast<std::streamsize>(metas.size() * sizeof(HdictBlockMeta)));
    offset += metas.size() * sizeof(HdictBlockMeta);

    hdr.nameOffset = offset;
    uint16_t nameLen = static_cast<uint16_t>(std::min<size_t>(dictName.size(), 255));
    ofs.write(reinterpret_cast<const char*>(&nameLen), 2);
    if (nameLen > 0) {
        ofs.write(dictName.data(), nameLen);
    }

    // Rewrite finalized header
    ofs.seekp(0);
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    ofs.flush();
    bool good = ofs.good();
    ofs.close();

    if (!good) {
        DeleteFileW(tmpPath.c_str());
        outError = "Failed while writing HDICT file";
        return false;
    }

    if (!MoveFileExW(tmpPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        outError = "Failed to finalize HDICT file";
        return false;
    }
    return true;
}

bool buildHdictFromEcdictCsv(const std::wstring& csvPath,
                             const std::wstring& outHdictPath,
                             bool compact,
                             const std::atomic<bool>* cancelFlag,
                             std::string& outError) {
    std::ifstream ifs(csvPath, std::ios::binary);
    if (!ifs.is_open()) {
        outError = "Cannot open downloaded ECDICT CSV";
        return false;
    }

    std::vector<std::string> header;
    if (!readCsvRecord(ifs, header) || header.empty()) {
        outError = "Invalid ECDICT CSV header";
        return false;
    }
    // Strip UTF-8 BOM on column 0 if present
    if (header[0].size() >= 3 &&
        static_cast<unsigned char>(header[0][0]) == 0xEF &&
        static_cast<unsigned char>(header[0][1]) == 0xBB &&
        static_cast<unsigned char>(header[0][2]) == 0xBF) {
        header[0].erase(0, 3);
    }

    auto findCol = [&](const char* name) -> int {
        for (size_t i = 0; i < header.size(); ++i) {
            if (toLowerAscii(trimAscii(header[i])) == name) return static_cast<int>(i);
        }
        return -1;
    };

    const int colWord = findCol("word");
    const int colPhon = findCol("phonetic");
    const int colDef  = findCol("definition");
    const int colTr   = findCol("translation");
    const int colColl = findCol("collins");
    const int colOx   = findCol("oxford");
    const int colTag  = findCol("tag");
    const int colBnc  = findCol("bnc");
    const int colFrq  = findCol("frq");
    const int colEx   = findCol("exchange");
    if (colWord < 0 || (colTr < 0 && colDef < 0)) {
        outError = "ECDICT CSV missing required columns";
        return false;
    }

    auto getField = [](const std::vector<std::string>& row, int idx) -> std::string {
        if (idx < 0 || static_cast<size_t>(idx) >= row.size()) return {};
        return row[static_cast<size_t>(idx)];
    };

    std::vector<HdictRawEntry> entries;
    entries.reserve(compact ? 120000 : 780000);
    std::vector<std::string> row;
    size_t rowNum = 0;
    while (readCsvRecord(ifs, row)) {
        if ((++rowNum & 0x3FF) == 0 && cancelFlag && cancelFlag->load()) {
            outError = "Cancelled";
            return false;
        }
        std::string word = trimAscii(getField(row, colWord));
        if (word.empty()) continue;
        std::string zh = replaceLiteralNewlines(getField(row, colTr));
        std::string en = replaceLiteralNewlines(getField(row, colDef));
        if (zh.empty() && en.empty()) continue;

        if (compact) {
            std::string tag = trimAscii(getField(row, colTag));
            std::string coll = trimAscii(getField(row, colColl));
            std::string ox = trimAscii(getField(row, colOx));
            std::string bnc = trimAscii(getField(row, colBnc));
            std::string frq = trimAscii(getField(row, colFrq));
            bool hasMeta = !tag.empty() ||
                           (!coll.empty() && coll != "0") ||
                           ox == "1" ||
                           (!bnc.empty() && bnc != "0") ||
                           (!frq.empty() && frq != "0");
            if (!hasMeta && (word.find(' ') != std::string::npos || zh.empty())) {
                continue;
            }
        }

        HdictRawEntry e;
        e.key = toLowerUtf8(word);
        e.headword = std::move(word);
        e.phonetic = trimAscii(getField(row, colPhon));
        e.tags = formatEcdictTags(getField(row, colTag), getField(row, colOx));
        e.lemma = parseEcdictLemma(getField(row, colEx));
        e.zh = std::move(zh);
        e.en = std::move(en);
        entries.push_back(std::move(e));
    }

    return writeHdictFile(outHdictPath, compact ? "ECDICT Core" : "ECDICT", std::move(entries), outError);
}

bool buildHdictFromCedictText(const std::string& utf8Text,
                              const std::wstring& outHdictPath,
                              const std::atomic<bool>* cancelFlag,
                              std::string& outError) {
    std::vector<HdictRawEntry> entries;
    entries.reserve(150000);

    size_t pos = 0;
    size_t lineCount = 0;
    while (pos < utf8Text.size()) {
        if ((++lineCount & 0x3FF) == 0 && cancelFlag && cancelFlag->load()) {
            outError = "Cancelled";
            return false;
        }
        size_t nl = utf8Text.find('\n', pos);
        if (nl == std::string::npos) nl = utf8Text.size();
        std::string line = trimAscii(utf8Text.substr(pos, nl - pos));
        pos = nl + 1;

        if (line.empty() || line[0] == '#') continue;
        // Format: Traditional Simplified [pinyin] /sense 1/sense 2/
        size_t sp1 = line.find(' ');
        if (sp1 == std::string::npos) continue;
        size_t sp2 = line.find(' ', sp1 + 1);
        if (sp2 == std::string::npos) continue;
        size_t lb = line.find('[', sp2);
        size_t rb = (lb != std::string::npos) ? line.find(']', lb + 1) : std::string::npos;
        size_t sl = (rb != std::string::npos) ? line.find('/', rb + 1) : std::string::npos;
        if (lb == std::string::npos || rb == std::string::npos || sl == std::string::npos) continue;

        std::string trad = line.substr(0, sp1);
        std::string simp = line.substr(sp1 + 1, sp2 - sp1 - 1);
        std::string pinyin = trimAscii(line.substr(lb + 1, rb - lb - 1));

        std::string defs;
        size_t dpos = sl + 1;
        int defCount = 0;
        while (dpos < line.size() && defCount < 6) {
            size_t nextSl = line.find('/', dpos);
            if (nextSl == std::string::npos) break;
            std::string seg = trimAscii(line.substr(dpos, nextSl - dpos));
            dpos = nextSl + 1;
            if (seg.empty()) continue;
            if (!defs.empty()) defs += "\n";
            defs += seg;
            ++defCount;
        }
        if (defs.empty()) continue;

        auto pushEntry = [&](const std::string& hw, const std::string& altTag) {
            if (hw.empty()) return;
            HdictRawEntry e;
            e.key = toLowerUtf8(hw);
            e.headword = hw;
            e.phonetic = pinyin;
            e.tags = altTag;
            e.zh = defs;
            e.en = defs;
            entries.push_back(std::move(e));
        };

        pushEntry(simp, (trad != simp) ? trad : "");
        if (trad != simp) {
            pushEntry(trad, simp);
        }
    }

    return writeHdictFile(outHdictPath, "CC-CEDICT", std::move(entries), outError);
}

bool decompressGzipBuffer(const std::vector<uint8_t>& gzData,
                          std::string& outText,
                          std::string& outError) {
    outText.clear();
    if (gzData.size() < 18 || gzData[0] != 0x1F || gzData[1] != 0x8B || gzData[2] != 8) {
        outError = "Not a valid gzip archive";
        return false;
    }

    const uint8_t flags = gzData[3];
    size_t pos = 10;
    if (flags & 0x04) { // FEXTRA
        if (pos + 2 > gzData.size()) { outError = "Truncated gzip FEXTRA"; return false; }
        uint16_t xlen = static_cast<uint16_t>(gzData[pos] | (gzData[pos + 1] << 8));
        pos += 2 + xlen;
    }
    if (flags & 0x08) { // FNAME
        while (pos < gzData.size() && gzData[pos] != 0) ++pos;
        if (pos < gzData.size()) ++pos;
    }
    if (flags & 0x10) { // FCOMMENT
        while (pos < gzData.size() && gzData[pos] != 0) ++pos;
        if (pos < gzData.size()) ++pos;
    }
    if (flags & 0x02) { // FHCRC
        pos += 2;
    }
    if (pos + 8 > gzData.size()) {
        outError = "Truncated gzip stream";
        return false;
    }

    size_t compLen = gzData.size() - pos - 8;
    size_t outLen = 0;
    void* raw = tinfl_decompress_mem_to_heap(gzData.data() + pos, compLen, &outLen, 0);
    if (!raw) {
        outError = "Gzip inflate failed";
        return false;
    }
    outText.assign(static_cast<const char*>(raw), outLen);
    mz_free(raw);
    return true;
}

DictDownloader::DictDownloader(std::wstring dictsDir)
    : dictsDirOverride_(std::move(dictsDir)) {}

DictDownloader::~DictDownloader() {
    cancelDownload();
    if (dlThread_.joinable()) dlThread_.join();
}

std::wstring DictDownloader::dictsDir() const {
    if (!dictsDirOverride_.empty()) return dictsDirOverride_;
    fs::path dir = fs::path(utf8ToWide(getExeDirUtf8())) / L"dicts";
    return dir.wstring();
}

std::string DictDownloader::toStoredPathUtf8(const std::wstring& absPath) const {
    std::error_code ec;
    fs::path base(utf8ToWide(getExeDirUtf8()));
    fs::path p(absPath);
    fs::path rel = fs::relative(p, base, ec);
    if (!ec && !rel.empty()) {
        std::string s = wideToUtf8(rel.wstring());
        if (s.rfind("..", 0) != 0) {
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        }
    }
    std::string s = wideToUtf8(absPath);
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

std::string DictDownloader::findInstalledPath(const OfficialDictSpec& spec) const {
    std::error_code ec;
    fs::path base = dictsDir();
    if (spec.kind == OfficialDictKind::EcdictCompact || spec.kind == OfficialDictKind::EcdictFull) {
        fs::path p = base / L"ecdict.hdict";
        if (fs::is_regular_file(p, ec) && fs::file_size(p, ec) > 1024) {
            return toStoredPathUtf8(p.wstring());
        }
        return {};
    }
    if (spec.kind == OfficialDictKind::CcCedictGzip) {
        fs::path p = base / L"cedict.hdict";
        if (fs::is_regular_file(p, ec) && fs::file_size(p, ec) > 1024) {
            return toStoredPathUtf8(p.wstring());
        }
        return {};
    }
    if (spec.kind == OfficialDictKind::FreeDictTarXz) {
        fs::path folder = base / utf8ToWide(spec.id);
        std::wstring ifo = findFirstIfoInDir(folder);
        if (!ifo.empty()) {
            return toStoredPathUtf8(ifo);
        }
        return {};
    }
    return {};
}

void DictDownloader::setProgressObserver(ProgressObserver onUpdate) {
    std::lock_guard<std::mutex> lock(dlMu_);
    observer_ = std::move(onUpdate);
}

void DictDownloader::cancelDownload() {
    dlCancel_.store(true);
}

DictDownloadSnapshot DictDownloader::downloadState() const {
    std::lock_guard<std::mutex> lock(dlMu_);
    return dlState_;
}

bool DictDownloader::isDownloading() const {
    std::lock_guard<std::mutex> lock(dlMu_);
    return dlState_.active;
}

void DictDownloader::notifyObserver(const DictDownloadSnapshot& snap) {
    ProgressObserver obs;
    {
        std::lock_guard<std::mutex> lock(dlMu_);
        obs = observer_;
    }
    if (obs) obs(snap);
}

bool DictDownloader::startDownload(const OfficialDictSpec& spec, ProgressObserver onUpdate) {
    {
        std::lock_guard<std::mutex> lock(dlMu_);
        if (dlState_.active) return false;
        if (onUpdate) observer_ = std::move(onUpdate);
        dlCancel_.store(false);
        dlState_ = DictDownloadSnapshot{};
        dlState_.active = true;
        dlState_.dictId = spec.id;
        dlState_.displayName = spec.displayName;
        dlState_.totalBytes = spec.approxDownloadBytes;
        dlState_.stageText = "Downloading " + spec.displayName + "...";
    }
    if (dlThread_.joinable()) dlThread_.join();

    dlThread_ = std::thread([this, spec]() {
        std::error_code ec;
        fs::path dir(dictsDir());
        fs::create_directories(dir, ec);

        auto updateSnap = [&](auto fn) {
            DictDownloadSnapshot copy;
            {
                std::lock_guard<std::mutex> lock(dlMu_);
                fn(dlState_);
                copy = dlState_;
            }
            notifyObserver(copy);
        };

        std::wstring tmpFile = (dir / (utf8ToWide(spec.id) + L".download.tmp")).wstring();
        auto dlRes = httpDownloadFile(
            spec.url, tmpFile, "",
            [&](uint64_t done, uint64_t total, double bps) {
                updateSnap([&](DictDownloadSnapshot& s) {
                    s.downloadedBytes = done;
                    if (total > 0) s.totalBytes = total;
                    s.bytesPerSec = bps;
                });
            },
            &dlCancel_, true);

        if (!dlRes.ok) {
            DeleteFileW(tmpFile.c_str());
            updateSnap([&](DictDownloadSnapshot& s) {
                s.active = false;
                s.finished = true;
                s.ok = false;
                s.cancelled = dlRes.cancelled || dlCancel_.load();
                s.error = s.cancelled ? "Cancelled" : dlRes.error;
                s.stageText = s.error;
            });
            return;
        }

        updateSnap([&](DictDownloadSnapshot& s) {
            s.stageText = "Indexing " + spec.displayName + "...";
            s.bytesPerSec = 0.0;
        });

        bool ok = false;
        std::string err;
        std::wstring finalAbsPath;

        if (spec.kind == OfficialDictKind::EcdictCompact || spec.kind == OfficialDictKind::EcdictFull) {
            finalAbsPath = (dir / L"ecdict.hdict").wstring();
            ok = buildHdictFromEcdictCsv(tmpFile, finalAbsPath,
                                         spec.kind == OfficialDictKind::EcdictCompact,
                                         &dlCancel_, err);
        } else if (spec.kind == OfficialDictKind::CcCedictGzip) {
            std::ifstream ifs(tmpFile, std::ios::binary | std::ios::ate);
            if (!ifs.is_open()) {
                err = "Cannot read downloaded CC-CEDICT archive";
            } else {
                std::streamsize sz = ifs.tellg();
                ifs.seekg(0);
                std::vector<uint8_t> gz(static_cast<size_t>(std::max<std::streamsize>(0, sz)));
                if (sz > 0) ifs.read(reinterpret_cast<char*>(gz.data()), sz);
                ifs.close();
                std::string text;
                if (decompressGzipBuffer(gz, text, err)) {
                    finalAbsPath = (dir / L"cedict.hdict").wstring();
                    ok = buildHdictFromCedictText(text, finalAbsPath, &dlCancel_, err);
                }
            }
        } else if (spec.kind == OfficialDictKind::FreeDictTarXz) {
            fs::path extractDir = dir / utf8ToWide(spec.id);
            fs::create_directories(extractDir, ec);
            std::wstring cmd = L"tar.exe -xf \"" + tmpFile + L"\" -C \"" + extractDir.wstring() + L"\"";
            if (runHiddenProcessWait(cmd, dir.wstring(), &dlCancel_, err)) {
                finalAbsPath = findFirstIfoInDir(extractDir);
                if (!finalAbsPath.empty()) {
                    ok = true;
                } else {
                    err = "No StarDict .ifo file found in extracted archive";
                }
            }
        }

        DeleteFileW(tmpFile.c_str());

        if (ok) {
            std::string stored = toStoredPathUtf8(finalAbsPath);
            logInfo("Dictionary installed: " + spec.displayName + " -> " + stored);
            updateSnap([&](DictDownloadSnapshot& s) {
                s.active = false;
                s.finished = true;
                s.ok = true;
                s.cancelled = false;
                s.installedPath = stored;
                s.stageText = "Installed: " + spec.displayName;
            });
        } else {
            updateSnap([&](DictDownloadSnapshot& s) {
                s.active = false;
                s.finished = true;
                s.ok = false;
                s.cancelled = dlCancel_.load();
                s.error = s.cancelled ? "Cancelled" : err;
                s.stageText = s.error;
            });
        }
    });

    return true;
}

} // namespace hoverdict
