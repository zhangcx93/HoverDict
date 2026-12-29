#include "dict/system_dict.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

namespace {

bool isCjkCodepoint(uint32_t cp) {
    return isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp);
}

bool hasCjkChar(const std::string& s) {
    return countScriptsUtf8(s).cjkAll() > 0;
}

bool startsWithAt(const std::string& s, size_t pos, const char* lit, size_t len) {
    return pos + len <= s.size() && s.compare(pos, len, lit, len) == 0;
}

bool isPinyinChar(uint32_t cp) {
    if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '\'' || cp == '-' || cp == ' ') return true;
    // Tone-marked Pinyin vowels: āáǎà ēéěè īíǐì ōóǒò ūúǔù ǖǘǚǜ ü ê ńňǹ
    switch (cp) {
        case 0x0101: case 0x00E1: case 0x01CE: case 0x00E0: case 0x0113: case 0x00E9: case 0x011B: case 0x00E8:
        case 0x012B: case 0x00ED: case 0x01D0: case 0x00EC: case 0x014D: case 0x00F3: case 0x01D2: case 0x00F2:
        case 0x016B: case 0x00FA: case 0x01D4: case 0x00F9: case 0x01D6: case 0x01D8: case 0x01DA: case 0x01DC:
        case 0x00FC: case 0x00EA: case 0x0144: case 0x0148: case 0x01F9: case 0x0100: case 0x00C1: case 0x01CD:
        case 0x00C0: case 0x0112: case 0x00C9: case 0x011A: case 0x00C8: case 0x014C: case 0x00D3: case 0x01D1:
        case 0x00D2:
            return true;
        default:
            return false;
    }
}

bool hasPinyinToneMark(const std::string& s) {
    for (size_t i = 0; i < s.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(s, i);
        if (cp > 0x7F && isPinyinChar(cp)) return true;
    }
    return false;
}

std::string collapseSpaces(const std::string& s) { return collapseSpacesUtf8(s, true); }
std::string collapseLineSpaces(const std::string& s) { return collapseSpacesUtf8(s, false); }

std::string stripPairedTag(const std::string& s, const std::string& openTok, const std::string& closeTok) {
    std::string out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        size_t o = s.find(openTok, pos);
        if (o == std::string::npos) {
            out.append(s, pos, s.size() - pos);
            break;
        }
        out.append(s, pos, o - pos);
        size_t c = s.find(closeTok, o + openTok.size());
        if (c == std::string::npos) break;
        pos = c + closeTok.size();
    }
    return out;
}

// Strips trailing Pinyin glosses attached right after Chinese definitions in Oxford EN-ZH,
// e.g. "(short-lived) 短暂的 duǎnzàn de" -> "(short-lived) 短暂的".
std::string stripOxfordTrailingPinyin(const std::string& s) {
    if (!hasCjkChar(s)) return s;
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    bool afterCjk = false;
    while (i < s.size()) {
        size_t prev = i;
        uint32_t cp = decodeUtf8Codepoint(s, i);
        if (isCjkCodepoint(cp)) {
            out.append(s, prev, i - prev);
            afterCjk = true;
            continue;
        }
        if (afterCjk && (cp == ' ' || isPinyinChar(cp))) {
            size_t scan = prev, endRun = prev;
            bool sawTone = false, sawLower = false;
            while (scan < s.size()) {
                size_t cur = scan;
                uint32_t c2 = decodeUtf8Codepoint(s, scan);
                if (isPinyinChar(c2)) {
                    if (c2 > 0x7F) sawTone = true;
                    if (c2 >= 'a' && c2 <= 'z') sawLower = true;
                    endRun = scan;
                } else {
                    scan = cur;
                    break;
                }
            }
            std::string run = trimAscii(s.substr(prev, endRun - prev));
            bool looksLikePinyin = sawTone || (sawLower && !run.empty() && run.size() <= 12 &&
                                               (run == "de" || run == "le" || run == "zhe" || run == "ma"));
            if (looksLikePinyin) {
                i = endRun;
                afterCjk = false;
                continue;
            }
        }
        afterCjk = false;
        out.append(s, prev, i - prev);
    }
    return out;
}

std::string truncateUtf8Clean(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    size_t sep = s.rfind("；", cut);
    if (sep != std::string::npos && sep >= maxBytes / 2) cut = sep;
    else if ((sep = s.rfind("; ", cut)) != std::string::npos && sep >= maxBytes / 2) cut = sep;
    else if ((sep = s.rfind(' ', cut)) != std::string::npos && sep >= maxBytes * 2 / 3) cut = sep;
    std::string res = trimAscii(s.substr(0, cut));
    while (!res.empty() && (res.back() == ';' || res.back() == ',' || res.back() == ':')) res.pop_back();
    return trimAscii(res);
}

std::string stripSyllableDots(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (i + 1 < s.size() && b0 == 0xC2 &&
            (static_cast<unsigned char>(s[i + 1]) == 0xB7 || static_cast<unsigned char>(s[i + 1]) == 0xA6)) {
            i += 2; continue;
        }
        if (i + 2 < s.size() && b0 == 0xE2 &&
            static_cast<unsigned char>(s[i + 1]) == 0x80 && static_cast<unsigned char>(s[i + 2]) == 0xA7) {
            i += 3; continue;
        }
        if (i + 2 < s.size() && b0 == 0xEF &&
            static_cast<unsigned char>(s[i + 1]) == 0xBD && static_cast<unsigned char>(s[i + 2]) == 0xA5) {
            i += 3; continue;
        }
        out.push_back(s[i++]);
    }
    return out;
}

std::string stripHomographDigits(std::string hw, const std::string& queriedWord = {}) {
    hw = trimAscii(hw);
    const bool queryEndsDigit = !queriedWord.empty() && std::isdigit(static_cast<unsigned char>(queriedWord.back())) != 0;
    while (hw.size() >= 2) {
        const unsigned char prev = static_cast<unsigned char>(hw[hw.size() - 2]);
        const unsigned char last = static_cast<unsigned char>(hw.back());
        if (prev == 0xC2 && (last == 0xB9 || last == 0xB2 || last == 0xB3)) { hw.resize(hw.size() - 2); continue; }
        if (hw.size() >= 3 && static_cast<unsigned char>(hw[hw.size() - 3]) == 0xE2 &&
            prev == 0x81 && last >= 0xB0 && last <= 0xB9) { hw.resize(hw.size() - 3); continue; }
        if (prev == ' ' && std::isdigit(last)) { hw.resize(hw.size() - 2); continue; }
        if (!queryEndsDigit && std::isdigit(last) && std::isalpha(prev)) { hw.pop_back(); continue; }
        break;
    }
    return trimAscii(hw);
}

std::string pickAccentPhonetic(const std::string& raw, const std::string& accent) {
    std::string s = collapseSpaces(raw);
    if (s.empty()) return {};

    size_t brPos = s.find("BrE "), amPos = s.find("AmE ");
    if (brPos != std::string::npos || amPos != std::string::npos) {
        size_t chosen = (accent == "uk" && brPos != std::string::npos) ? brPos
                      : (amPos != std::string::npos ? amPos : brPos);
        size_t start = chosen + 4, end = s.find_first_of(",;|", start);
        std::string p = trimAscii(end == std::string::npos ? s.substr(start) : s.substr(start, end - start));
        if (!p.empty()) return p;
    }

    size_t sep = s.find_first_of(",;|");
    std::string p = trimAscii(sep == std::string::npos ? s : s.substr(0, sep));
    if (p.size() >= 2 && p.front() == '/' && p.back() == '/') {
        p = trimAscii(p.substr(1, p.size() - 2));
    }
    return p;
}

struct PosRule { const char* keyword; const char* abbr; };

constexpr PosRule kPosRules[] = {
    { "intransitive verb", "vi." },   { "transitive verb",   "vt." },   { "auxiliary verb",    "aux." },
    { "modal verb",        "modal v." }, { "phrasal verb",   "phr. v." }, { "linking verb",    "v." },
    { "combining form",    "comb." }, { "measure word",      "mw." },   { "exclamation",       "int." },
    { "interjection",      "int." },  { "preposition",       "prep." }, { "conjunction",       "conj." },
    { "abbreviation",      "abbr." }, { "determiner",        "det." },  { "adjective",         "adj." },
    { "pronoun",           "pron." }, { "adverb",            "adv." },  { "article",           "art." },
    { "numeral",           "num." },  { "prefix",            "pref." }, { "suffix",            "suf." },
    { "noun",              "n." },    { "verb",              "v." },
    { "\xE8\x87\xAA\xE5\x8B\x95\xE8\xA9\x9E", "vi." },   // 自動詞
    { "\xE4\xBB\x96\xE5\x8B\x95\xE8\xA9\x9E", "vt." },   // 他動詞
    { "\xE5\xBD\xA2\xE5\xAE\xB9\xE8\xA9\x9E", "adj." },  // 形容詞
    { "\xE5\x89\x8D\xE7\xBD\xAE\xE8\xA9\x9E", "prep." }, // 前置詞
    { "\xE6\x8E\xA5\xE7\xB6\x9A\xE8\xA9\x9E", "conj." }, // 接続詞
    { "\xE4\xBB\xA3\xE5\x90\x8D\xE8\xA9\x9E", "pron." }, // 代名詞
    { "\xE6\x84\x9F\xE5\x98\x86\xE8\xA9\x9E", "int." },  // 感嘆詞
    { "\xE5\x90\x8D\xE8\xA9\x9E",             "n." },    // 名詞
    { "\xE5\x8B\x95\xE8\xA9\x9E",             "v." },    // 動詞
    { "\xE5\x89\xAF\xE8\xA9\x9E",             "adv." },  // 副詞
};

bool isAsciiWordChar(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || uc == '_';
}

bool matchPosAt(const std::string& s, size_t pos, size_t& outAfter, std::string& outAbbr) {
    if (pos >= s.size()) return false;
    const bool asciiLead = static_cast<unsigned char>(s[pos]) < 0x80;
    if (asciiLead && pos > 0 && isAsciiWordChar(s[pos - 1])) return false;
    for (const auto& r : kPosRules) {
        size_t len = std::char_traits<char>::length(r.keyword);
        if (pos + len > s.size() || s.compare(pos, len, r.keyword) != 0) continue;
        if (static_cast<unsigned char>(r.keyword[0]) < 0x80 &&
            pos + len < s.size() && isAsciiWordChar(s[pos + len])) continue;
        outAfter = pos + len;
        outAbbr = r.abbr;
        return true;
    }
    return false;
}

bool matchLetterSectionAt(const std::string& s, size_t pos, size_t& outAfter) {
    if (pos + 3 > s.size()) return false;
    if (pos > 0 && isAsciiWordChar(s[pos - 1])) return false;
    if (s[pos] >= 'A' && s[pos] <= 'F' && s[pos + 1] == '.' && s[pos + 2] == ' ') {
        outAfter = pos + 3;
        return true;
    }
    return false;
}

bool isCircledNumAt(const std::string& s, size_t pos, size_t& outLen) {
    if (pos + 3 <= s.size() &&
        static_cast<unsigned char>(s[pos]) == 0xE2 &&
        static_cast<unsigned char>(s[pos + 1]) == 0x91 &&
        static_cast<unsigned char>(s[pos + 2]) >= 0xA0 &&
        static_cast<unsigned char>(s[pos + 2]) <= 0xB3) {
        outLen = 3;
        return true;
    }
    return false;
}

std::string stripLeadingGrammarMeta(std::string s) {
    s = trimAscii(s);
    while (!s.empty() && s[0] == '[') {
        size_t close = s.find(']');
        if (close == std::string::npos || close > 48) break;
        s = trimAscii(s.substr(close + 1));
    }
    size_t firstCircle = s.find("\xE2\x91\xA0");
    if (firstCircle != std::string::npos && firstCircle < 120) {
        if (!hasCjkChar(trimAscii(s.substr(0, firstCircle)))) s = s.substr(firstCircle);
    }
    static constexpr const char* kLeadMods[] = {
        "countable and uncountable ", "uncountable and countable ",
        "attributive ", "predicative ", "uncountable ", "countable ",
        "invariable ", "formal ", "informal ", "singular ", "plural "
    };
    for (bool stripped = true; stripped; ) {
        stripped = false;
        for (const char* m : kLeadMods) {
            size_t len = std::char_traits<char>::length(m);
            if (s.size() > len && s.compare(0, len, m) == 0) {
                s = trimAscii(s.substr(len));
                stripped = true;
                break;
            }
        }
    }
    return s;
}

std::string cleanSenseGloss(std::string raw) {
    size_t exPos = raw.find("\xE2\x96\xB8");
    if (exPos != std::string::npos) raw.resize(exPos);
    size_t bulPos = raw.find("\xE2\x80\xA2");
    if (bulPos != std::string::npos) raw.resize(bulPos);

    raw = stripPairedTag(raw, "\xE2\x80\xB9", "\xE2\x80\xBA");
    raw = stripPairedTag(raw, "\xC2\xAB", "\xC2\xBB");

    static constexpr const char* kSenseLead[] = {
        "countable and uncountable ", "uncountable ", "countable ",
        "attributive ", "predicative ", "figurative ", "literal "
    };
    raw = trimAscii(raw);
    for (const char* m : kSenseLead) {
        size_t len = std::char_traits<char>::length(m);
        if (raw.size() > len && raw.compare(0, len, m) == 0) raw = trimAscii(raw.substr(len));
    }

    if (!hasCjkChar(raw)) {
        size_t colon = raw.find(": ");
        if (colon != std::string::npos && colon >= 6) raw.resize(colon);
    } else {
        raw = stripOxfordTrailingPinyin(raw);
    }

    raw = collapseSpaces(raw);
    while (!raw.empty() && (raw.back() == ';' || raw.back() == ',' || raw.back() == ':' || raw.back() == '|')) {
        raw.pop_back();
        raw = trimAscii(raw);
    }
    return raw;
}

std::string extractConciseSensesFromBlock(const std::string& blockRaw) {
    std::string block = stripLeadingGrammarMeta(blockRaw);
    if (block.empty()) return {};

    std::vector<std::string> items;
    size_t pos = 0, lastStart = 0;
    bool foundCircled = false;
    while (pos < block.size()) {
        size_t cLen = 0;
        if (isCircledNumAt(block, pos, cLen)) {
            if (foundCircled && pos > lastStart) items.push_back(block.substr(lastStart, pos - lastStart));
            else if (!foundCircled && pos > 0) {
                std::string lead = trimAscii(block.substr(0, pos));
                if (hasCjkChar(lead)) items.push_back(lead);
            }
            foundCircled = true;
            pos += cLen;
            lastStart = pos;
            continue;
        }
        ++pos;
    }
    if (lastStart < block.size()) items.push_back(block.substr(lastStart));

    std::vector<std::string> cleaned;
    const bool anyCjk = hasCjkChar(block);
    for (const auto& item : items) {
        std::string g = cleanSenseGloss(item);
        if (g.empty() || std::find(cleaned.begin(), cleaned.end(), g) != cleaned.end()) continue;
        cleaned.push_back(std::move(g));
        if (cleaned.size() >= 4) break;
    }
    if (cleaned.empty()) return {};
    const char* sep = anyCjk ? "；" : "; ";
    std::string joined;
    for (size_t i = 0; i < cleaned.size(); ++i) {
        if (i > 0) joined += sep;
        joined += cleaned[i];
    }
    return truncateUtf8Clean(joined, 150);
}

bool isAbbrevBeforeDot(const std::string& s, size_t dotPos) {
    if (dotPos == 0) return false;
    size_t start = dotPos;
    while (start > 0 && ((s[start - 1] >= 'a' && s[start - 1] <= 'z') || s[start - 1] == '.')) --start;
    std::string tok = s.substr(start, dotPos - start + 1);
    static constexpr const char* kAbbrevs[] = {
        "e.g.", "i.e.", "etc.", "cf.", "fig.", "lit.", "esp.", "usu.", "orig.",
        "approx.", "sb.", "sth.", "pl.", "sing.", "v.", "n.", "adj.", "adv.",
        "prep.", "conj.", "pron.", "int.", "dr.", "mr.", "mrs.", "ms.", "st."
    };
    for (const char* a : kAbbrevs) if (tok == a) return true;
    return (dotPos - start == 1);
}

bool isLowerAscii(char c) { return c >= 'a' && c <= 'z'; }

struct AppendixBlock { std::string heading; std::string content; };

void splitAppendixSections(const std::string& body,
                           std::string& outMainBody,
                           std::vector<AppendixBlock>& outAppendices) {
    outAppendices.clear();
    static constexpr const char* kHeadings[] = {
        "PHRASAL VERBS", "WORD LINKS", "DERIVATIVES", "PHRASES", "ORIGIN", "USAGE"
    };
    struct Marker { std::string heading; size_t start = 0; size_t contentStart = 0; };
    std::vector<Marker> markers;

    int parenDepth = 0, bracketDepth = 0;
    for (size_t i = 0; i < body.size(); ++i) {
        char c = body[i];
        if (c == '(') { ++parenDepth; continue; }
        if (c == ')') { if (parenDepth > 0) --parenDepth; continue; }
        if (c == '[') { ++bracketDepth; continue; }
        if (c == ']') { if (bracketDepth > 0) --bracketDepth; continue; }
        if (parenDepth != 0 || bracketDepth != 0) continue;

        bool validPrev = (i == 0);
        if (!validPrev) {
            unsigned char prev = static_cast<unsigned char>(body[i - 1]);
            validPrev = (prev == ' ' || prev == '\n' || prev == '\t' || prev == '.' ||
                         prev == ']' || prev == ')' || prev == ';' || prev == '!' || prev == '?') ||
                        (i >= 3 && startsWithAt(body, i - 3, "\xE2\x80\xBA", 3));
        }
        if (!validPrev) continue;

        for (const char* h : kHeadings) {
            size_t hlen = std::char_traits<char>::length(h);
            if (i + hlen > body.size() || body.compare(i, hlen, h) != 0) continue;
            if (i + hlen < body.size()) {
                char next = body[i + hlen];
                if (next != ' ' && next != '\n' && next != '\r' && next != '\t' && next != ':') continue;
            }
            size_t cs = i + hlen;
            while (cs < body.size() && (body[cs] == ' ' || body[cs] == '\t' || body[cs] == ':' || body[cs] == '\r' || body[cs] == '\n')) ++cs;
            markers.push_back({ h, i, cs });
            i = cs > 0 ? cs - 1 : i;
            break;
        }
    }

    if (markers.empty()) { outMainBody = body; return; }
    outMainBody = trimAscii(body.substr(0, markers[0].start));
    for (size_t idx = 0; idx < markers.size(); ++idx) {
        size_t end = (idx + 1 < markers.size()) ? markers[idx + 1].start : body.size();
        if (end <= markers[idx].contentStart) continue;
        std::string content = trimAscii(body.substr(markers[idx].contentStart, end - markers[idx].contentStart));
        if (!content.empty()) outAppendices.push_back({ markers[idx].heading, std::move(content) });
    }
}

std::vector<std::string> formatFullLinesFromBlock(const std::string& rawBlock, bool isPhrases) {
    std::string s = trimAscii(rawBlock);
    if (s.empty()) return {};
    if (hasCjkChar(s)) s = stripOxfordTrailingPinyin(s);

    std::string expanded;
    expanded.reserve(s.size() + 64);
    int parenDepth = 0, bracketDepth = 0, nextOxfordNum = 1;
    bool lineEmpty = true;

    auto emitNewline = [&]() {
        while (!expanded.empty() && expanded.back() == ' ') expanded.pop_back();
        if (!expanded.empty() && expanded.back() != '\n') expanded.push_back('\n');
        lineEmpty = true;
    };

    for (size_t i = 0; i < s.size();) {
        char c = s[i];
        if (c == '\r') { ++i; continue; }
        if (c == '\n') { emitNewline(); ++i; continue; }

        if (c == '(') ++parenDepth;
        else if (c == ')' && parenDepth > 0) --parenDepth;
        else if (c == '[') ++bracketDepth;
        else if (c == ']' && bracketDepth > 0) --bracketDepth;

        size_t circLen = 0;
        if (isCircledNumAt(s, i, circLen)) {
            if (!lineEmpty) emitNewline();
            expanded.append(s, i, circLen);
            i += circLen;
            if (i < s.size() && s[i] != ' ') expanded.push_back(' ');
            lineEmpty = false;
            continue;
        }

        if (startsWithAt(s, i, "\xE2\x96\xB8", 3) || startsWithAt(s, i, "\xE2\x80\xA2", 3)) {
            if (!lineEmpty) emitNewline();
            expanded.append(s, i, 3);
            expanded.push_back(' ');
            i += 3;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
            lineEmpty = false;
            continue;
        }

        if (isPhrases && parenDepth == 0 && bracketDepth == 0) {
            if (c == ']' && i + 1 < s.size() && isLowerAscii(s[i + 1])) {
                expanded.push_back(']');
                emitNewline();
                expanded.append("\xE2\x80\xA2 ");
                lineEmpty = false;
                ++i;
                continue;
            }
            if (c == '.' && !isAbbrevBeforeDot(s, i) && i + 2 < s.size() &&
                s[i + 1] == ' ' && isLowerAscii(s[i + 2])) {
                expanded.push_back('.');
                emitNewline();
                expanded.append("\xE2\x80\xA2 ");
                lineEmpty = false;
                i += 2;
                continue;
            }
        }

        if (!isPhrases && parenDepth == 0 && bracketDepth == 0 && c >= '1' && c <= '9') {
            bool validBoundary = (i == 0);
            if (!validBoundary) {
                char prev = s[i - 1];
                if (prev == '\n') {
                    validBoundary = true;
                } else if (prev == ' ' && i >= 2) {
                    char pp = s[i - 2];
                    if (nextOxfordNum == 1) {
                        validBoundary = (pp == ']' || pp == ')' || pp == '.' || pp == '|');
                    } else {
                        validBoundary = (pp == '.' || pp == '?' || pp == '!' || pp == ']' || pp == ')' || pp == '"' ||
                                         static_cast<unsigned char>(pp) == 0x99 ||
                                         (nextOxfordNum >= 3 && i > 120 && i + 2 < s.size() && s[i + 1] == ' ' &&
                                          (s[i + 2] == '(' || s[i + 2] == '[')));
                    }
                }
            }
            if (validBoundary) {
                size_t numEnd = i;
                int val = 0;
                while (numEnd < s.size() && s[numEnd] >= '0' && s[numEnd] <= '9' && (numEnd - i) < 2) {
                    val = val * 10 + (s[numEnd] - '0');
                    ++numEnd;
                }
                if (val == nextOxfordNum && numEnd < s.size() && s[numEnd] == ' ' &&
                    numEnd + 1 < s.size() && !(s[numEnd + 1] >= '0' && s[numEnd + 1] <= '9')) {
                    std::string leadTrim = (nextOxfordNum == 1 && expanded.find('\n') == std::string::npos)
                        ? trimAscii(expanded) : std::string{};
                    if (!leadTrim.empty() && leadTrim.size() < 64 &&
                        (leadTrim.front() == '[' || leadTrim.front() == '(') &&
                        (leadTrim.back() == ']' || leadTrim.back() == ')')) {
                        // Fold leading section grammar tag ("[with object]") into sense 1 instead of a bogus line 0
                        expanded = s.substr(i, numEnd - i) + ". " + leadTrim + " ";
                    } else {
                        if (!lineEmpty) emitNewline();
                        expanded.append(s, i, numEnd - i);
                        expanded.append(". ");
                    }
                    i = numEnd + 1;
                    ++nextOxfordNum;
                    lineEmpty = false;
                    continue;
                }
            }
        }

        if (startsWithAt(s, i, "\xE2\x80\xBA", 3)) {
            expanded.append(s, i, 3);
            i += 3;
            if (i < s.size() && s[i] != ' ' && s[i] != '\n') expanded.push_back(' ');
            lineEmpty = false;
            continue;
        }

        expanded.push_back(c);
        if (c != ' ' && c != '\t') lineEmpty = false;
        ++i;
    }

    std::vector<std::string> lines;
    for (size_t start = 0; start <= expanded.size(); ) {
        size_t nl = expanded.find('\n', start);
        std::string chunk = collapseLineSpaces(nl == std::string::npos ? expanded.substr(start) : expanded.substr(start, nl - start));
        if (!chunk.empty()) lines.push_back(std::move(chunk));
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    if (isPhrases && lines.size() > 1 && lines[0].rfind("\xE2\x80\xA2 ", 0) != 0 &&
        lines[0].rfind("\xE2\x96\xB8 ", 0) != 0) {
        lines[0] = "\xE2\x80\xA2 " + lines[0];
    }
    return lines;
}

struct PosSection { std::string pos; size_t contentStart = 0; size_t sectionStart = 0; };

std::vector<PosSection> findPosSections(const std::string& body) {
    std::vector<PosSection> secs;
    int parenDepth = 0, bracketDepth = 0;
    for (size_t i = 0; i < body.size(); ) {
        char c = body[i];
        if (c == '(') { ++parenDepth; ++i; continue; }
        if (c == ')') { if (parenDepth > 0) --parenDepth; ++i; continue; }
        if (c == '[') { ++bracketDepth; ++i; continue; }
        if (c == ']') { if (bracketDepth > 0) --bracketDepth; ++i; continue; }

        if (parenDepth == 0 && bracketDepth == 0) {
            size_t afterLet = 0, afterPos = 0;
            std::string abbr;
            if (matchLetterSectionAt(body, i, afterLet) && matchPosAt(body, afterLet, afterPos, abbr)) {
                secs.push_back({ abbr, afterPos, i });
                i = afterPos;
                continue;
            }
            if (secs.empty() && i < 80 && matchPosAt(body, i, afterPos, abbr)) {
                std::string before = trimAscii(body.substr(0, i));
                if (before.empty() || (before.front() == '(' && before.back() == ')')) {
                    secs.push_back({ abbr, afterPos, i });
                    i = afterPos;
                    continue;
                }
            }
            if (!secs.empty() && i >= 2 && matchPosAt(body, i, afterPos, abbr) &&
                afterPos < body.size() && (body[afterPos] == ' ' || static_cast<unsigned char>(abbr[0]) >= 0x80)) {
                bool afterSentenceBreak = false;
                size_t secStart = i;
                auto isBreakBefore = [&](size_t idx) {
                    if (idx == 0) return false;
                    if (body[idx - 1] == '\n') return true;
                    if (idx >= 2 && body[idx - 1] == ' ') {
                        char pp = body[idx - 2];
                        return pp == '!' || pp == '?' || (pp == '.' && !isAbbrevBeforeDot(body, idx - 2));
                    }
                    return false;
                };
                if (isBreakBefore(i)) {
                    afterSentenceBreak = true;
                } else if (body[i - 1] == ' ' && body[i - 2] == ')') {
                    size_t closeP = i - 2, openP = body.rfind('(', closeP);
                    if (openP != std::string::npos && (closeP - openP) <= 48 && isBreakBefore(openP)) {
                        afterSentenceBreak = true;
                        secStart = openP;
                    }
                }
                if (afterSentenceBreak) {
                    secs.push_back({ abbr, afterPos, secStart });
                    i = afterPos;
                    continue;
                }
            }
        }
        ++i;
    }
    return secs;
}

void splitPrePipeHeadAndPos(const std::string& rawHead, const std::string& queriedWord,
                            std::string& outHw, std::string& outPrePos) {
    outPrePos.clear();
    std::string h = trimAscii(rawHead);
    for (size_t i = 1; i < h.size(); ++i) {
        if (h[i - 1] != ' ') continue;
        size_t afterLet = 0, afterPos = 0;
        std::string abbr;
        if (matchLetterSectionAt(h, i, afterLet) && matchPosAt(h, afterLet, afterPos, abbr) &&
            trimAscii(h.substr(afterPos)).empty()) {
            outPrePos = trimAscii(h.substr(i)) + " ";
            h = trimAscii(h.substr(0, i));
            break;
        }
        if (matchPosAt(h, i, afterPos, abbr) && trimAscii(h.substr(afterPos)).empty()) {
            outPrePos = trimAscii(h.substr(i)) + " ";
            h = trimAscii(h.substr(0, i));
            break;
        }
    }
    size_t lastSp = h.rfind(' ');
    if (lastSp != std::string::npos) {
        std::string leftHw = stripSyllableDots(stripHomographDigits(h.substr(0, lastSp), queriedWord));
        std::string rightClean = stripSyllableDots(trimAscii(h.substr(lastSp + 1)));
        std::string lowL = toLowerUtf8(leftHw, false), lowR = toLowerUtf8(rightClean, false);
        if (!lowL.empty() && lowR == lowL) { outHw = std::move(leftHw); return; }
        if (!lowL.empty() && lowR.size() > lowL.size() && lowR.compare(0, lowL.size(), lowL) == 0 && outPrePos.empty()) {
            std::string tail = rightClean.substr(leftHw.size());
            size_t afterPos = 0;
            std::string abbr;
            if (matchPosAt(tail, 0, afterPos, abbr) && afterPos == tail.size()) {
                outHw = std::move(leftHw);
                outPrePos = tail + " ";
                return;
            }
        }
    }
    outHw = stripSyllableDots(stripHomographDigits(h, queriedWord));
}

std::string stripLeadingSectionPipePhonetic(const std::string& rawSlice, const std::string& accent, std::string& outSecPhon) {
    outSecPhon.clear();
    size_t p1 = rawSlice.find('|');
    if (p1 == std::string::npos || p1 > 56) return rawSlice;
    for (size_t k = 0; k < p1; ++k) {
        size_t cLen = 0;
        if (isCircledNumAt(rawSlice, k, cLen)) return rawSlice;
        if (rawSlice[k] == '1' && k + 1 < p1 && rawSlice[k + 1] == ' ') return rawSlice;
    }
    size_t p2 = rawSlice.find(" | ", p1 + 1);
    size_t p2End = (p2 != std::string::npos) ? (p2 + 3) : 0;
    if (p2 == std::string::npos || (p2 - p1) > 120) {
        p2 = rawSlice.find('|', p1 + 1);
        if (p2 == std::string::npos || (p2 - p1) > 120) return rawSlice;
        p2End = p2 + 1;
    }
    outSecPhon = pickAccentPhonetic(rawSlice.substr(p1 + 1, p2 - p1 - 1), accent);
    return trimAscii(rawSlice.substr(0, p1)) + " " + trimAscii(rawSlice.substr(p2End));
}

bool isAppendixSecHeading(const std::string& h) {
    return h == "PHRASES" || h == "PHRASAL VERBS" || h == "DERIVATIVES" ||
           h == "ORIGIN" || h == "USAGE" || h == "WORD LINKS";
}

bool isCrossRefStubEntry(const DictEntry& e) {
    if (e.dictBlocks.empty() || e.dictBlocks[0].fullSections.size() != 1) return false;
    const auto& sec = e.dictBlocks[0].fullSections[0];
    if (!sec.heading.empty() || sec.lines.size() != 1) return false;
    const std::string& ln = sec.lines[0];
    return ln.size() < 72 && (ln.find("\xE2\x86\x92") != std::string::npos || ln.find("= ") != std::string::npos);
}

void injectHeteronymPhoneticOnFirstLine(std::string& line, const std::string& phon) {
    if (phon.empty() || line.find('/' + phon + '/') != std::string::npos) return;
    const std::string tag = "/" + phon + "/ ";
    size_t cLen = 0;
    if (isCircledNumAt(line, 0, cLen)) {
        size_t ins = cLen;
        while (ins < line.size() && line[ins] == ' ') ++ins;
        line.insert(ins, tag);
        return;
    }
    size_t d = 0;
    while (d < line.size() && d < 2 && line[d] >= '0' && line[d] <= '9') ++d;
    if (d > 0 && d + 1 < line.size() && line[d] == '.' && line[d + 1] == ' ') {
        line.insert(d + 2, tag);
        return;
    }
    line.insert(0, tag);
}

} // namespace

bool parseMacSystemDictDefinition(const std::string& queriedWord,
                                  const std::string& rawText,
                                  const std::string& accent,
                                  DictEntry& out,
                                  const std::string& sourceName) {
    std::string text = trimAscii(rawText);
    if (text.empty()) return false;

    out = DictEntry{};
    out.queriedWord = queriedWord;
    out.source = sourceName.empty() ? "macOS Dictionary" : sourceName;

    std::string hw, phon, body;

    size_t p1 = text.find(" | "), p1Len = 3;
    if (p1 == std::string::npos || p1 >= 84) { p1 = text.find('|'); p1Len = 1; }
    size_t p2 = std::string::npos, p2Len = 1;
    if (p1 != std::string::npos && p1 < 84) {
        p2 = text.find(" | ", p1 + p1Len);
        if (p2 != std::string::npos && (p2 - p1) < 200) p2Len = 3;
        else { p2 = text.find('|', p1 + p1Len); p2Len = 1; }
    }
    const bool preHasNumberedSense = (p1 != std::string::npos && p1 < 84) &&
        (text.substr(0, p1).find(" 1 ") != std::string::npos || text.substr(0, p1).find("\xE2\x91\xA0") != std::string::npos);
    if (p1 != std::string::npos && p2 != std::string::npos && p1 < 84 && (p2 - p1) < 200 && !preHasNumberedSense) {
        std::string prePos;
        splitPrePipeHeadAndPos(text.substr(0, p1), queriedWord, hw, prePos);
        phon = pickAccentPhonetic(text.substr(p1 + p1Len, p2 - (p1 + p1Len)), accent);
        body = prePos + trimAscii(text.substr(p2 + p2Len));
    } else {
        size_t nl = text.find('\n');
        if (nl != std::string::npos && nl < 64) {
            std::string line1 = stripHomographDigits(text.substr(0, nl), queriedWord);
            std::string rest = trimAscii(text.substr(nl + 1));
            if (!line1.empty() && !rest.empty()) { hw = line1; body = rest; }
        }
        if (body.empty()) {
            size_t sp = text.find(' ');
            if (sp != std::string::npos && sp < 64) {
                hw = stripSyllableDots(stripHomographDigits(text.substr(0, sp), queriedWord));
                body = trimAscii(text.substr(sp + 1));

                if (hasCjkChar(hw)) {
                    size_t scan = 0, phonEnd = 0;
                    while (scan < body.size()) {
                        size_t dummy = 0;
                        std::string dummyAbbr;
                        if (matchLetterSectionAt(body, scan, dummy) || matchPosAt(body, scan, dummy, dummyAbbr)) break;
                        size_t nextSp = body.find(' ', scan);
                        std::string tok = (nextSp == std::string::npos) ? body.substr(scan) : body.substr(scan, nextSp - scan);
                        bool allPinyin = !tok.empty();
                        for (size_t ti = 0; ti < tok.size(); ) {
                            if (!isPinyinChar(decodeUtf8Codepoint(tok, ti))) { allPinyin = false; break; }
                        }
                        if (!allPinyin) break;
                        phonEnd = (nextSp == std::string::npos) ? body.size() : nextSp;
                        if (nextSp == std::string::npos) break;
                        scan = nextSp + 1;
                    }
                    if (phonEnd > 0) {
                        std::string cand = trimAscii(body.substr(0, phonEnd));
                        if (hasPinyinToneMark(cand) || phonEnd < body.size()) {
                            phon = cand;
                            body = trimAscii(body.substr(phonEnd));
                        }
                    }
                }
            } else {
                hw = queriedWord;
                body = text;
            }
        }
    }

    if (body.empty()) return false;

    if (!hw.empty() && toLowerUtf8(hw, false) != toLowerUtf8(queriedWord, false)) {
        out.headword = queriedWord;
        out.lemma = hw;
    } else {
        out.headword = hw.empty() ? queriedWord : hw;
    }
    out.phonetic = phon;

    std::string mainBody;
    std::vector<AppendixBlock> appendices;
    splitAppendixSections(body, mainBody, appendices);

    DictSourceBlock blk;
    blk.source = out.source;
    blk.headword = hw.empty() ? out.headword : hw;
    blk.phonetic = phon;

    auto sections = findPosSections(mainBody);
    if (!sections.empty()) {
        if (sections[0].sectionStart > 0) {
            std::string leadNote = trimAscii(mainBody.substr(0, sections[0].sectionStart));
            if (!leadNote.empty()) {
                DictRichSection noteSec;
                noteSec.lines.push_back(std::move(leadNote));
                blk.fullSections.push_back(std::move(noteSec));
            }
        }
        for (size_t idx = 0; idx < sections.size(); ++idx) {
            size_t start = sections[idx].contentStart;
            size_t end = (idx + 1 < sections.size()) ? sections[idx + 1].sectionStart : mainBody.size();
            if (end <= start) continue;
            std::string secPhon, dummyPhon;
            std::string rawSlice = stripLeadingSectionPipePhonetic(mainBody.substr(start, end - start), accent, secPhon);
            rawSlice = stripLeadingSectionPipePhonetic(rawSlice, accent, dummyPhon);

            auto fullLines = formatFullLinesFromBlock(rawSlice, false);
            if (!fullLines.empty()) {
                if (!secPhon.empty() && secPhon != phon) injectHeteronymPhoneticOnFirstLine(fullLines[0], secPhon);
                DictRichSection sec;
                sec.heading = sections[idx].pos;
                sec.lines = std::move(fullLines);
                blk.fullSections.push_back(std::move(sec));
            }

            if (out.senses.size() < 6) {
                std::string def = extractConciseSensesFromBlock(rawSlice);
                if (!def.empty()) {
                    DictSense sense;
                    sense.pos = sections[idx].pos;
                    sense.zh = def;
                    if (!hasCjkChar(def)) {
                        sense.en = def;
                        out.enSenses.push_back(sense);
                    }
                    out.senses.push_back(std::move(sense));
                }
            }
        }
    } else if (!mainBody.empty()) {
        auto fullLines = formatFullLinesFromBlock(mainBody, false);
        if (!fullLines.empty()) {
            DictRichSection sec;
            sec.lines = std::move(fullLines);
            blk.fullSections.push_back(std::move(sec));
        }
    }

    for (const auto& ap : appendices) {
        const bool isPhrases = (ap.heading == "PHRASES" || ap.heading == "PHRASAL VERBS");
        auto apLines = formatFullLinesFromBlock(ap.content, isPhrases);
        if (!apLines.empty()) {
            DictRichSection sec;
            sec.heading = ap.heading;
            sec.lines = std::move(apLines);
            blk.fullSections.push_back(std::move(sec));
        }
    }

    if (out.senses.empty() && !mainBody.empty()) {
        std::string cleaned = extractConciseSensesFromBlock(mainBody);
        if (cleaned.empty()) cleaned = truncateUtf8Clean(collapseSpaces(mainBody), 180);
        if (!cleaned.empty()) {
            DictSense sense;
            sense.zh = cleaned;
            if (!hasCjkChar(cleaned)) {
                sense.en = cleaned;
                out.enSenses.push_back(sense);
            }
            out.senses.push_back(std::move(sense));
        }
    }

    blk.senses = out.senses;
    blk.enSenses = out.enSenses;
    if (!blk.fullSections.empty() || !blk.senses.empty()) out.dictBlocks.push_back(std::move(blk));
    out.found = !out.senses.empty() || !out.dictBlocks.empty();
    return out.found;
}

void mergeMacSystemDictHomograph(DictEntry& dst, DictEntry&& extra, bool extraMatchesExactQuery) {
    if (!extra.found || extra.dictBlocks.empty()) return;
    if (!dst.found || dst.dictBlocks.empty()) { dst = std::move(extra); return; }

    const bool dstStub = isCrossRefStubEntry(dst);
    const bool extStub = isCrossRefStubEntry(extra);
    if (extStub && !dstStub) {
        if (extraMatchesExactQuery && !extra.phonetic.empty()) {
            dst.phonetic = extra.phonetic;
            dst.dictBlocks[0].phonetic = extra.phonetic;
        }
        return;
    }
    if (dstStub && !extStub) {
        std::string exactPhon = dst.phonetic;
        dst = std::move(extra);
        if (!exactPhon.empty()) {
            dst.phonetic = exactPhon;
            dst.dictBlocks[0].phonetic = std::move(exactPhon);
        }
        return;
    }

    if (dst.lemma.empty() && !extra.lemma.empty()) dst.lemma = extra.lemma;
    if (dst.phonetic.empty() && !extra.phonetic.empty()) {
        dst.phonetic = extra.phonetic;
        dst.dictBlocks[0].phonetic = extra.phonetic;
    }

    auto& dstSecs = dst.dictBlocks[0].fullSections;
    auto& extSecs = extra.dictBlocks[0].fullSections;
    const bool diffPhon = !extra.phonetic.empty() && !dst.phonetic.empty() && extra.phonetic != dst.phonetic;
    bool annotatedPhon = false;

    auto firstAppendixIt = [&]() {
        return std::find_if(dstSecs.begin(), dstSecs.end(),
                            [](const DictRichSection& s) { return s.isAppendix || isAppendixSecHeading(s.heading); });
    };
    for (auto& s : extSecs) {
        const bool isApp = s.isAppendix || isAppendixSecHeading(s.heading);
        if (!isApp) {
            if (diffPhon && !annotatedPhon && !s.lines.empty()) {
                injectHeteronymPhoneticOnFirstLine(s.lines[0], extra.phonetic);
                annotatedPhon = true;
            }
            dstSecs.insert(firstAppendixIt(), std::move(s));
        } else {
            dstSecs.push_back(std::move(s));
        }
    }
    for (auto& s : extra.senses) if (dst.senses.size() < 8) dst.senses.push_back(s);
    for (auto& s : extra.enSenses) if (dst.enSenses.size() < 8) dst.enSenses.push_back(s);
    dst.dictBlocks[0].senses = dst.senses;
    dst.dictBlocks[0].enSenses = dst.enSenses;
}

#ifndef __APPLE__
std::unique_ptr<IDictReader> createSystemDictReader(const std::string&, const std::string&) { return nullptr; }
bool isSystemDictAvailable() { return false; }
std::vector<SystemDictInfo> listInstalledSystemDictionaries() { return {}; }
std::vector<SystemDictInfo> listActiveSystemDictionaries() { return {}; }
std::vector<std::string> listActiveSystemDictionaryNames() { return {}; }
void normalizeSystemDictionariesInConfig(AppConfig&) {}
#endif

} // namespace hoverdict
