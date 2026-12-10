#include "dict/system_dict.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

namespace {

bool hasCjkChar(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, i);
        if ((cp >= 0x4E00 && cp <= 0x9FFF) ||
            (cp >= 0x3400 && cp <= 0x4DBF) ||
            (cp >= 0x3040 && cp <= 0x30FF) ||
            (cp >= 0xAC00 && cp <= 0xD7AF)) {
            return true;
        }
    }
    return false;
}

bool isCjkCodepoint(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x3040 && cp <= 0x30FF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF);
}

bool isPinyinChar(uint32_t cp) {
    if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '\'' || cp == '-' || cp == ' ') return true;
    // Tone-marked Pinyin vowels: āáǎà ēéěè īíǐì ōóǒò ūúǔù ǖǘǚǜ ü ê ńňǹ
    switch (cp) {
        case 0x0101: case 0x00E1: case 0x01CE: case 0x00E0:
        case 0x0113: case 0x00E9: case 0x011B: case 0x00E8:
        case 0x012B: case 0x00ED: case 0x01D0: case 0x00EC:
        case 0x014D: case 0x00F3: case 0x01D2: case 0x00F2:
        case 0x016B: case 0x00FA: case 0x01D4: case 0x00F9:
        case 0x01D6: case 0x01D8: case 0x01DA: case 0x01DC: case 0x00FC:
        case 0x00EA: case 0x0144: case 0x0148: case 0x01F9:
        case 0x0100: case 0x00C1: case 0x01CD: case 0x00C0:
        case 0x0112: case 0x00C9: case 0x011A: case 0x00C8:
        case 0x014C: case 0x00D3: case 0x01D1: case 0x00D2:
            return true;
        default:
            return false;
    }
}

bool hasPinyinToneMark(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, i);
        if (cp > 0x7F && isPinyinChar(cp)) return true;
    }
    return false;
}

std::string collapseSpaces(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (unsigned char c : s) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!out.empty() && !prevSpace) out.push_back(' ');
            prevSpace = true;
        } else {
            out.push_back(static_cast<char>(c));
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Removes paired UTF-8 delimiters like ‹...› or «...»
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
            // Probe ahead to see if this Latin span is a Pinyin reading right after CJK.
            size_t scan = prev;
            size_t endRun = prev;
            bool sawTone = false;
            bool sawLower = false;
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
            // Strip if it contains a tone mark (unambiguous Pinyin) or short lowercase Pinyin syllables like "de"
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
    // Back up to UTF-8 lead byte
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    // Prefer cutting at a clean clause separator if reasonably close
    size_t sep = s.rfind("；", cut);
    if (sep != std::string::npos && sep >= maxBytes / 2) {
        cut = sep;
    } else {
        sep = s.rfind("; ", cut);
        if (sep != std::string::npos && sep >= maxBytes / 2) cut = sep;
        else {
            sep = s.rfind(' ', cut);
            if (sep != std::string::npos && sep >= maxBytes * 2 / 3) cut = sep;
        }
    }
    std::string res = trimAscii(s.substr(0, cut));
    while (!res.empty() && (res.back() == ';' || res.back() == ',' || res.back() == ':')) {
        res.pop_back();
    }
    return trimAscii(res);
}

std::string stripHomographDigits(std::string hw) {
    hw = trimAscii(hw);
    // Strip trailing superscript digits ¹²³⁴⁵ (UTF-8: C2 B9, C2 B2, C2 B3, E2 81 B4..B9) or space + digit
    while (hw.size() >= 2) {
        if (static_cast<unsigned char>(hw[hw.size() - 2]) == 0xC2 &&
            (static_cast<unsigned char>(hw.back()) == 0xB9 ||
             static_cast<unsigned char>(hw.back()) == 0xB2 ||
             static_cast<unsigned char>(hw.back()) == 0xB3)) {
            hw.resize(hw.size() - 2);
            continue;
        }
        if (hw.size() >= 3 &&
            static_cast<unsigned char>(hw[hw.size() - 3]) == 0xE2 &&
            static_cast<unsigned char>(hw[hw.size() - 2]) == 0x81 &&
            static_cast<unsigned char>(hw.back()) >= 0xB0 &&
            static_cast<unsigned char>(hw.back()) <= 0xB9) {
            hw.resize(hw.size() - 3);
            continue;
        }
        if (hw.size() >= 2 && hw[hw.size() - 2] == ' ' && std::isdigit(static_cast<unsigned char>(hw.back()))) {
            hw.resize(hw.size() - 2);
            continue;
        }
        break;
    }
    return trimAscii(hw);
}

std::string pickAccentPhonetic(const std::string& raw, const std::string& accent) {
    std::string s = collapseSpaces(raw);
    if (s.empty()) return {};

    size_t brPos = s.find("BrE ");
    size_t amPos = s.find("AmE ");
    if (brPos != std::string::npos || amPos != std::string::npos) {
        size_t chosen = (accent == "uk" && brPos != std::string::npos) ? brPos
                      : (amPos != std::string::npos ? amPos : brPos);
        size_t start = chosen + 4;
        size_t end = s.find_first_of(",;|", start);
        std::string p = trimAscii(end == std::string::npos ? s.substr(start) : s.substr(start, end - start));
        if (!p.empty()) return p;
    }

    // Standard Oxford EN: "ˈsɪnɪsʌɪz, ˈsʌɪnɪsʌɪz" -> first pronunciation
    size_t sep = s.find_first_of(",;");
    std::string p = trimAscii(sep == std::string::npos ? s : s.substr(0, sep));
    // Drop surrounding slashes if present (HoverDict UI adds /.../ itself)
    if (p.size() >= 2 && p.front() == '/' && p.back() == '/') {
        p = trimAscii(p.substr(1, p.size() - 2));
    }
    return p;
}

struct PosRule {
    const char* keyword;
    const char* abbr;
};

// Longest phrases first so "intransitive verb" matches before "verb".
constexpr PosRule kPosRules[] = {
    { "intransitive verb", "vi." },
    { "transitive verb",   "vt." },
    { "auxiliary verb",    "aux." },
    { "modal verb",        "modal v." },
    { "phrasal verb",      "phr. v." },
    { "linking verb",      "v." },
    { "combining form",    "comb." },
    { "exclamation",       "int." },
    { "interjection",      "int." },
    { "preposition",       "prep." },
    { "conjunction",       "conj." },
    { "abbreviation",      "abbr." },
    { "determiner",        "det." },
    { "adjective",         "adj." },
    { "pronoun",           "pron." },
    { "adverb",            "adv." },
    { "article",           "art." },
    { "numeral",           "num." },
    { "prefix",            "pref." },
    { "suffix",            "suf." },
    { "noun",              "n." },
    { "verb",              "v." },
};

bool isAsciiWordChar(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || uc == '_';
}

bool matchPosAt(const std::string& s, size_t pos, size_t& outAfter, std::string& outAbbr) {
    if (pos >= s.size()) return false;
    if (pos > 0 && isAsciiWordChar(s[pos - 1])) return false;
    for (const auto& r : kPosRules) {
        size_t len = std::char_traits<char>::length(r.keyword);
        if (pos + len > s.size()) continue;
        if (s.compare(pos, len, r.keyword) != 0) continue;
        if (pos + len < s.size() && isAsciiWordChar(s[pos + len])) continue;
        outAfter = pos + len;
        outAbbr = r.abbr;
        return true;
    }
    return false;
}

// Checks if `s` has an optional uppercase letter section label ("A. ", "B. ", ...) at `pos`.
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
    // UTF-8 for ① (U+2460) .. ⑳ (U+2473): E2 91 A0 .. E2 91 B3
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

// Strips leading Oxford grammar / inflection notes right after a POS keyword, e.g.:
// "[with object] ", "attributive ", "present participle running past tense ran past participle run "
std::string stripLeadingGrammarMeta(std::string s) {
    s = trimAscii(s);
    // Strip leading bracketed tags like [with object], [no object], [mass noun]
    while (!s.empty() && s[0] == '[') {
        size_t close = s.find(']');
        if (close == std::string::npos || close > 48) break;
        s = trimAscii(s.substr(close + 1));
    }

    // If a circled sense marker ① appears early (after morphology notes like "present participle ..."),
    // jump right to ①.
    size_t firstCircle = s.find("\xE2\x91\xA0"); // ①
    if (firstCircle != std::string::npos && firstCircle < 120) {
        std::string prefix = trimAscii(s.substr(0, firstCircle));
        if (!hasCjkChar(prefix)) {
            s = s.substr(firstCircle);
        }
    }

    // Strip leading single/multi-word grammar modifiers when not followed by nothing
    static constexpr const char* kLeadMods[] = {
        "countable and uncountable ", "uncountable and countable ",
        "attributive ", "predicative ", "uncountable ", "countable ",
        "invariable ", "formal ", "informal ", "singular ", "plural "
    };
    bool stripped = true;
    while (stripped) {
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
    // 1. Cut off examples at ▸ (U+25B8: E2 96 B8) or • (U+2022: E2 80 A2)
    size_t exPos = raw.find("\xE2\x96\xB8");
    if (exPos != std::string::npos) raw.resize(exPos);
    size_t bulPos = raw.find("\xE2\x80\xA2");
    if (bulPos != std::string::npos) raw.resize(bulPos);

    // 2. Strip Oxford collocation / subject brackets ‹...› and «...»
    raw = stripPairedTag(raw, "\xE2\x80\xB9", "\xE2\x80\xBA");
    raw = stripPairedTag(raw, "\xC2\xAB", "\xC2\xBB");

    // 3. Strip leading grammar labels inside each sense ("uncountable ", "countable ", "figurative ")
    static constexpr const char* kSenseLead[] = {
        "countable and uncountable ", "uncountable ", "countable ",
        "attributive ", "predicative ", "figurative ", "literal "
    };
    raw = trimAscii(raw);
    for (const char* m : kSenseLead) {
        size_t len = std::char_traits<char>::length(m);
        if (raw.size() > len && raw.compare(0, len, m) == 0) {
            raw = trimAscii(raw.substr(len));
        }
    }

    // 4. For Oxford EN-EN (no CJK), truncate example sentence after ": " when the gloss before it is meaningful
    if (!hasCjkChar(raw)) {
        size_t colon = raw.find(": ");
        if (colon != std::string::npos && colon >= 6) {
            raw.resize(colon);
        }
    } else {
        // 5. For Oxford EN-ZH, strip trailing Pinyin runs after Chinese text
        raw = stripOxfordTrailingPinyin(raw);
    }

    raw = collapseSpaces(raw);
    // Clean dangling semicolons / trailing pipes / colons
    while (!raw.empty() && (raw.back() == ';' || raw.back() == ',' || raw.back() == ':' || raw.back() == '|')) {
        raw.pop_back();
        raw = trimAscii(raw);
    }
    return raw;
}

std::string extractConciseSensesFromBlock(const std::string& blockRaw) {
    std::string block = stripLeadingGrammarMeta(blockRaw);
    if (block.empty()) return {};

    // Split by circled numbers ①..⑳
    std::vector<std::string> items;
    size_t pos = 0;
    size_t lastStart = 0;
    bool foundCircled = false;
    while (pos < block.size()) {
        size_t cLen = 0;
        if (isCircledNumAt(block, pos, cLen)) {
            if (foundCircled && pos > lastStart) {
                items.push_back(block.substr(lastStart, pos - lastStart));
            } else if (!foundCircled && pos > 0) {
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
    if (lastStart < block.size()) {
        items.push_back(block.substr(lastStart));
    }

    std::vector<std::string> cleaned;
    const bool anyCjk = hasCjkChar(block);
    for (const auto& item : items) {
        std::string g = cleanSenseGloss(item);
        if (g.empty()) continue;
        // Skip duplicate glosses
        if (std::find(cleaned.begin(), cleaned.end(), g) != cleaned.end()) continue;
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
    // Check common lowercase abbreviations like "e.g.", "i.e.", "etc.", "cf.", "fig.", "lit.", "esp.", "usu.", "sb.", "sth."
    if (dotPos == 0) return false;
    size_t start = dotPos;
    while (start > 0 && ((s[start - 1] >= 'a' && s[start - 1] <= 'z') || s[start - 1] == '.')) {
        --start;
    }
    std::string tok = s.substr(start, dotPos - start + 1);
    static constexpr const char* kAbbrevs[] = {
        "e.g.", "i.e.", "etc.", "cf.", "fig.", "lit.", "esp.", "usu.", "orig.",
        "approx.", "sb.", "sth.", "pl.", "sing.", "v.", "n.", "adj.", "adv.",
        "prep.", "conj.", "pron.", "int.", "dr.", "mr.", "mrs.", "ms.", "st."
    };
    for (const char* a : kAbbrevs) {
        if (tok == a) return true;
    }
    // Single lowercase letter followed by dot (e.g. "a.", "p.")
    if (dotPos - start == 1) return true;
    return false;
}

bool isLowerAscii(char c) {
    return c >= 'a' && c <= 'z';
}

struct AppendixBlock {
    std::string heading;
    std::string content;
};

// Splits trailing uppercase Oxford appendix blocks (PHRASAL VERBS, PHRASES, DERIVATIVES, USAGE, ORIGIN, WORD LINKS)
// instead of discarding them, returning the main body and ordered appendix sections.
void splitAppendixSections(const std::string& body,
                           std::string& outMainBody,
                           std::vector<AppendixBlock>& outAppendices) {
    outAppendices.clear();
    static constexpr const char* kHeadings[] = {
        "PHRASAL VERBS",
        "WORD LINKS",
        "DERIVATIVES",
        "PHRASES",
        "ORIGIN",
        "USAGE",
    };

    struct Marker {
        std::string heading;
        size_t start = 0;
        size_t contentStart = 0;
    };
    std::vector<Marker> markers;

    int parenDepth = 0;
    int bracketDepth = 0;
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
                         prev == ']' || prev == ')' || prev == ';' || prev == '!' || prev == '?');
            // Also allow right after UTF-8 › (E2 80 BA)
            if (!validPrev && i >= 3 &&
                static_cast<unsigned char>(body[i - 3]) == 0xE2 &&
                static_cast<unsigned char>(body[i - 2]) == 0x80 &&
                static_cast<unsigned char>(body[i - 1]) == 0xBA) {
                validPrev = true;
            }
        }
        if (!validPrev) continue;

        for (const char* h : kHeadings) {
            size_t hlen = std::char_traits<char>::length(h);
            if (i + hlen > body.size()) continue;
            if (body.compare(i, hlen, h) != 0) continue;
            if (i + hlen < body.size()) {
                char next = body[i + hlen];
                if (next != ' ' && next != '\n' && next != '\r' && next != '\t' && next != ':') continue;
            }
            size_t cs = i + hlen;
            while (cs < body.size() && (body[cs] == ' ' || body[cs] == '\t' || body[cs] == ':' || body[cs] == '\r' || body[cs] == '\n')) {
                ++cs;
            }
            markers.push_back({ h, i, cs });
            i = cs > 0 ? cs - 1 : i;
            break;
        }
    }

    if (markers.empty()) {
        outMainBody = body;
        return;
    }

    outMainBody = trimAscii(body.substr(0, markers[0].start));
    for (size_t idx = 0; idx < markers.size(); ++idx) {
        size_t end = (idx + 1 < markers.size()) ? markers[idx + 1].start : body.size();
        if (end <= markers[idx].contentStart) continue;
        std::string content = trimAscii(body.substr(markers[idx].contentStart, end - markers[idx].contentStart));
        if (!content.empty()) {
            outAppendices.push_back({ markers[idx].heading, std::move(content) });
        }
    }
}

std::string collapseLineSpaces(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (unsigned char c : s) {
        if (c == ' ' || c == '\t' || c == '\r') {
            if (!out.empty() && !prevSpace) out.push_back(' ');
            prevSpace = true;
        } else {
            out.push_back(static_cast<char>(c));
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Formats a full, untruncated dictionary block into clean structured lines:
// preserves every sense (①..⑳ and 1, 2, 3...), every collocation ‹...›, every ▸ example/idiom,
// and every • sub-sense, with zero length truncation.
std::vector<std::string> formatFullLinesFromBlock(const std::string& rawBlock, bool isPhrases) {
    std::string s = trimAscii(rawBlock);
    if (s.empty()) return {};

    // Clean redundant trailing tone-marked Pinyin after CJK in Oxford EN-ZH while preserving all text/examples
    if (hasCjkChar(s)) {
        s = stripOxfordTrailingPinyin(s);
    }

    // Normalize line breaks and split markers cleanly into logical lines
    std::string expanded;
    expanded.reserve(s.size() + 64);

    int parenDepth = 0;
    int bracketDepth = 0;
    int nextOxfordNum = 1;
    bool lineEmpty = true;

    auto emitNewline = [&]() {
        while (!expanded.empty() && expanded.back() == ' ') expanded.pop_back();
        if (!expanded.empty() && expanded.back() != '\n') expanded.push_back('\n');
        lineEmpty = true;
    };

    for (size_t i = 0; i < s.size();) {
        char c = s[i];
        if (c == '\r') { ++i; continue; }
        if (c == '\n') {
            emitNewline();
            ++i;
            continue;
        }

        if (c == '(') ++parenDepth;
        else if (c == ')' && parenDepth > 0) --parenDepth;
        else if (c == '[') ++bracketDepth;
        else if (c == ']' && bracketDepth > 0) --bracketDepth;

        // 1) Circled sense numbers ①..⑳ -> start new line
        size_t circLen = 0;
        if (isCircledNumAt(s, i, circLen)) {
            if (!lineEmpty) emitNewline();
            expanded.append(s, i, circLen);
            i += circLen;
            if (i < s.size() && s[i] != ' ') expanded.push_back(' ');
            lineEmpty = false;
            continue;
        }

        // 2) Example / idiom marker ▸ (E2 96 B8) -> own clean line
        if (i + 3 <= s.size() &&
            static_cast<unsigned char>(s[i]) == 0xE2 &&
            static_cast<unsigned char>(s[i + 1]) == 0x96 &&
            static_cast<unsigned char>(s[i + 2]) == 0xB8) {
            if (!lineEmpty) emitNewline();
            expanded.append("\xE2\x96\xB8 ");
            i += 3;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
            lineEmpty = false;
            continue;
        }

        // 3) Bullet sub-sense marker • (E2 80 A2) -> own clean line
        if (i + 3 <= s.size() &&
            static_cast<unsigned char>(s[i]) == 0xE2 &&
            static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            static_cast<unsigned char>(s[i + 2]) == 0xA2) {
            if (!lineEmpty) emitNewline();
            expanded.append("\xE2\x80\xA2 ");
            i += 3;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
            lineEmpty = false;
            continue;
        }

        // 4) PHRASES block boundaries in Oxford Dictionary of English:
        //    - "]next phrase" (no space after closing bracket)
        //    - ". lowercase phrase" after a completed phrase sentence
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

        // 5) Monotonic Oxford EN numbered senses ("1 ", "2 ", "3 ", ...)
        if (!isPhrases && parenDepth == 0 && bracketDepth == 0 && c >= '1' && c <= '9') {
            bool validBoundary = (i == 0);
            if (!validBoundary) {
                char prev = s[i - 1];
                if (prev == '\n') {
                    validBoundary = true;
                } else if (prev == ' ' && i >= 2) {
                    char pp = s[i - 2];
                    if (nextOxfordNum == 1) {
                        // Allow "1 " right after leading grammar notes like "[with object] " or "[mass noun] "
                        validBoundary = (pp == ']' || pp == ')' || pp == '.');
                    } else {
                        validBoundary = (pp == '.' || pp == '?' || pp == '!' || pp == ']' || pp == ')' || pp == '"' ||
                                         static_cast<unsigned char>(pp) == 0x99); // ’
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
                    if (!lineEmpty) emitNewline();
                    expanded.append(s, i, numEnd - i);
                    expanded.append(". ");
                    i = numEnd + 1;
                    ++nextOxfordNum;
                    lineEmpty = false;
                    continue;
                }
            }
        }

        // Insert clean space if › (E2 80 BA) is glued directly to next word/symbol
        if (i + 3 <= s.size() &&
            static_cast<unsigned char>(s[i]) == 0xE2 &&
            static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            static_cast<unsigned char>(s[i + 2]) == 0xBA) {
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
    size_t start = 0;
    while (start <= expanded.size()) {
        size_t nl = expanded.find('\n', start);
        std::string chunk = (nl == std::string::npos) ? expanded.substr(start) : expanded.substr(start, nl - start);
        chunk = collapseLineSpaces(chunk);
        if (!chunk.empty()) {
            // Prefix the very first phrase line with a bullet too when PHRASES split into multiple items
            lines.push_back(std::move(chunk));
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    if (isPhrases && lines.size() > 1 && lines[0].rfind("\xE2\x80\xA2 ", 0) != 0 &&
        lines[0].rfind("\xE2\x96\xB8 ", 0) != 0) {
        lines[0] = "\xE2\x80\xA2 " + lines[0];
    }
    return lines;
}

struct PosSection {
    std::string pos;
    size_t contentStart = 0;
    size_t sectionStart = 0;
};

std::vector<PosSection> findPosSections(const std::string& body) {
    std::vector<PosSection> secs;
    int parenDepth = 0;
    int bracketDepth = 0;
    size_t i = 0;
    while (i < body.size()) {
        char c = body[i];
        if (c == '(') { ++parenDepth; ++i; continue; }
        if (c == ')') { if (parenDepth > 0) --parenDepth; ++i; continue; }
        if (c == '[') { ++bracketDepth; ++i; continue; }
        if (c == ']') { if (bracketDepth > 0) --bracketDepth; ++i; continue; }

        if (parenDepth == 0 && bracketDepth == 0) {
            size_t afterLet = 0;
            size_t afterPos = 0;
            std::string abbr;
            if (matchLetterSectionAt(body, i, afterLet) && matchPosAt(body, afterLet, afterPos, abbr)) {
                secs.push_back({ abbr, afterPos, i });
                i = afterPos;
                continue;
            }
            // Match bare POS at start of body (after optional variant parens)
            if (secs.empty() && i < 80 && matchPosAt(body, i, afterPos, abbr)) {
                std::string before = trimAscii(body.substr(0, i));
                if (before.empty() || (before.front() == '(' && before.back() == ')')) {
                    secs.push_back({ abbr, afterPos, i });
                    i = afterPos;
                    continue;
                }
            }
            // Match mid-body bare POS transitions in Oxford Dictionary of English:
            // after sentence-ending punctuation (". ", "! ", "? ") or newline, a lowercase POS keyword
            // followed by space starts a new POS section (normal English sentences start capitalized).
            if (!secs.empty() && i >= 2 && matchPosAt(body, i, afterPos, abbr) &&
                afterPos < body.size() && body[afterPos] == ' ') {
                bool afterSentenceBreak = false;
                if (body[i - 1] == '\n') {
                    afterSentenceBreak = true;
                } else if (body[i - 1] == ' ') {
                    char pp = body[i - 2];
                    if (pp == '!' || pp == '?') {
                        afterSentenceBreak = true;
                    } else if (pp == '.' && !isAbbrevBeforeDot(body, i - 2)) {
                        afterSentenceBreak = true;
                    }
                }
                if (afterSentenceBreak) {
                    secs.push_back({ abbr, afterPos, i });
                    i = afterPos;
                    continue;
                }
            }
        }
        ++i;
    }
    return secs;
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

    std::string hw;
    std::string phon;
    std::string body;

    // Format 1: Pipe-delimited Oxford ("headword | phonetic | body")
    size_t p1 = text.find('|');
    size_t p2 = (p1 != std::string::npos) ? text.find('|', p1 + 1) : std::string::npos;
    if (p1 != std::string::npos && p2 != std::string::npos && p1 < 80 && (p2 - p1) < 200) {
        hw = stripHomographDigits(text.substr(0, p1));
        phon = pickAccentPhonetic(text.substr(p1 + 1, p2 - p1 - 1), accent);
        body = trimAscii(text.substr(p2 + 1));
    } else {
        // Format 2: Apple Dictionary multiline ("macOS\nThe operating system...")
        size_t nl = text.find('\n');
        if (nl != std::string::npos && nl < 64) {
            std::string line1 = stripHomographDigits(text.substr(0, nl));
            std::string rest = trimAscii(text.substr(nl + 1));
            if (!line1.empty() && !rest.empty()) {
                hw = line1;
                body = rest;
            }
        }
        if (body.empty()) {
            // Format 3: Oxford ZH-EN / space-separated ("电脑 diànnǎo noun computer▸ ...")
            size_t sp = text.find(' ');
            if (sp != std::string::npos && sp < 64) {
                hw = stripHomographDigits(text.substr(0, sp));
                body = trimAscii(text.substr(sp + 1));

                // Extract Pinyin phonetic token(s) before first POS / section marker when headword is CJK
                if (hasCjkChar(hw)) {
                    size_t scan = 0;
                    size_t phonEnd = 0;
                    while (scan < body.size()) {
                        size_t dummy = 0;
                        std::string dummyAbbr;
                        if (matchLetterSectionAt(body, scan, dummy) || matchPosAt(body, scan, dummy, dummyAbbr)) {
                            break;
                        }
                        size_t nextSp = body.find(' ', scan);
                        std::string tok = (nextSp == std::string::npos) ? body.substr(scan) : body.substr(scan, nextSp - scan);
                        bool allPinyin = !tok.empty();
                        size_t ti = 0;
                        while (ti < tok.size()) {
                            uint32_t cp = decodeUtf8Codepoint(tok, ti);
                            if (!isPinyinChar(cp)) { allPinyin = false; break; }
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

    // Resolve headword vs lemma (e.g. queried "sinicizing", dictionary returned "Sinicize")
    if (!hw.empty() && toLowerUtf8(hw, false) != toLowerUtf8(queriedWord, false)) {
        out.headword = queriedWord;
        out.lemma = hw;
    } else {
        out.headword = hw.empty() ? queriedWord : hw;
    }
    out.phonetic = phon;

    // Split main body and appendix blocks (PHRASES, DERIVATIVES, ORIGIN, USAGE, PHRASAL VERBS, WORD LINKS)
    // preserving 100% of the content in fullSections!
    std::string mainBody;
    std::vector<AppendixBlock> appendices;
    splitAppendixSections(body, mainBody, appendices);

    DictSourceBlock blk;
    blk.source = out.source;
    blk.headword = hw.empty() ? out.headword : hw;
    blk.phonetic = phon;

    // Parse POS sections across mainBody
    auto sections = findPosSections(mainBody);
    if (!sections.empty()) {
        // Preserve any leading variant note before sections[0] (e.g. "(British English also Sinicise)")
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
            std::string rawSlice = mainBody.substr(start, end - start);

            // 1) Full rich untruncated section (all senses, collocations, examples, sub-senses)
            auto fullLines = formatFullLinesFromBlock(rawSlice, false);
            if (!fullLines.empty()) {
                DictRichSection sec;
                sec.heading = sections[idx].pos;
                sec.lines = std::move(fullLines);
                blk.fullSections.push_back(std::move(sec));
            }

            // 2) Concise summary sense (for backward compatibility & compact AI prompt context)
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
        // Fallback when dictionary entry has no explicit English POS keyword (e.g. Apple Dictionary, CJK-CJK)
        auto fullLines = formatFullLinesFromBlock(mainBody, false);
        if (!fullLines.empty()) {
            DictRichSection sec;
            sec.lines = std::move(fullLines);
            blk.fullSections.push_back(std::move(sec));
        }
    }

    // Append all appendix blocks (PHRASES, DERIVATIVES, ORIGIN, USAGE, PHRASAL VERBS, WORD LINKS) untruncated!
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

    // Ensure concise fallback senses is always populated if mainBody had content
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
    if (!blk.fullSections.empty() || !blk.senses.empty()) {
        out.dictBlocks.push_back(std::move(blk));
    }

    out.found = !out.senses.empty() || !out.dictBlocks.empty();
    return out.found;
}

#ifndef __APPLE__
std::unique_ptr<IDictReader> createSystemDictReader(const std::string&) {
    return nullptr;
}

bool isSystemDictAvailable() {
    return false;
}

std::vector<std::string> listActiveSystemDictionaryNames() {
    return {};
}
#endif

} // namespace hoverdict
