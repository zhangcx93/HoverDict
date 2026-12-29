#include "dict/dict_html_dom.h"
#include "dict/dict_html_parser.h"

#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace hoverdict {

std::string decodeHtmlEntitiesUtf8(const std::string& s) {
    if (s.find('&') == std::string::npos) return s;

    static constexpr struct { const char* name; const char* utf8; } kNamed[] = {
        { "lt",     "<" },
        { "gt",     ">" },
        { "amp",    "&" },
        { "quot",   "\"" },
        { "apos",   "'" },
        { "nbsp",   " " },
        { "ndash",  "\xE2\x80\x93" },
        { "mdash",  "\xE2\x80\x94" },
        { "lsquo",  "\xE2\x80\x98" },
        { "rsquo",  "\xE2\x80\x99" },
        { "ldquo",  "\xE2\x80\x9C" },
        { "rdquo",  "\xE2\x80\x9D" },
        { "bull",   "\xE2\x80\xA2" },
        { "middot", "\xC2\xB7" },
        { "hellip", "\xE2\x80\xA6" },
        { "rarr",   "\xE2\x86\x92" },
        { "larr",   "\xE2\x86\x90" },
        { "times",  "\xC3\x97" },
        { "divide", "\xC3\xB7" },
        { "deg",    "\xC2\xB0" },
        { "prime",  "\xE2\x80\xB2" },
        { "Prime",  "\xE2\x80\xB3" },
        { "lsaquo", "\xE2\x80\xB9" },
        { "rsaquo", "\xE2\x80\xBA" },
        { "laquo",  "\xC2\xAB" },
        { "raquo",  "\xC2\xBB" },
    };

    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out.push_back(s[i]);
            continue;
        }
        size_t semi = std::string::npos;
        for (size_t k = i + 1; k < s.size() && k <= i + 12; ++k) {
            char ch = s[k];
            if (ch == ';') { semi = k; break; }
            if (ch == '&' || ch == '<' || ch == ' ' || ch == '\n' || ch == '\t') break;
        }
        if (semi == std::string::npos || semi == i + 1) {
            out.push_back('&');
            continue;
        }

        const std::string ent = s.substr(i + 1, semi - (i + 1));
        bool decoded = false;
        if (ent[0] == '#' && ent.size() >= 2) {
            uint32_t cp = 0;
            char* endPtr = nullptr;
            if ((ent[1] == 'x' || ent[1] == 'X') && ent.size() >= 3) {
                cp = static_cast<uint32_t>(std::strtoul(ent.c_str() + 2, &endPtr, 16));
            } else {
                cp = static_cast<uint32_t>(std::strtoul(ent.c_str() + 1, &endPtr, 10));
            }
            if (endPtr && *endPtr == '\0' && cp > 0 && cp <= 0x10FFFFu && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                if (cp == 0xA0u) out.push_back(' ');
                else encodeUtf8Codepoint(cp, out);
                decoded = true;
            }
        } else {
            for (const auto& ne : kNamed) {
                if (ent == ne.name) {
                    out += ne.utf8;
                    decoded = true;
                    break;
                }
            }
        }

        if (decoded) {
            i = semi;
        } else {
            out.push_back('&');
        }
    }
    return out;
}

namespace dict_html {

namespace {

bool isIdentCssChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) != 0 || u == '-' || u == '_';
}

void collectHiddenClassesFromStyleBlock(const std::string& css, std::unordered_set<std::string>& outHidden) {
    size_t pos = 0;
    while (pos < css.size()) {
        if (pos + 1 < css.size() && css[pos] == '/' && css[pos + 1] == '*') {
            size_t endC = css.find("*/", pos + 2);
            if (endC == std::string::npos) break;
            pos = endC + 2;
            continue;
        }
        size_t lbrace = css.find('{', pos);
        if (lbrace == std::string::npos) break;
        size_t rbrace = css.find('}', lbrace + 1);
        if (rbrace == std::string::npos) break;

        std::string selectors = trimAscii(css.substr(pos, lbrace - pos));
        std::string declsRaw = toLowerAscii(css.substr(lbrace + 1, rbrace - lbrace - 1));
        pos = rbrace + 1;

        if (selectors.empty() || selectors.find('@') != std::string::npos) continue;

        std::string declCompact;
        declCompact.reserve(declsRaw.size());
        for (char c : declsRaw) {
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') declCompact.push_back(c);
        }
        if (declCompact.find("display:none") == std::string::npos) continue;

        size_t s0 = 0;
        while (s0 < selectors.size()) {
            size_t comma = selectors.find(',', s0);
            if (comma == std::string::npos) comma = selectors.size();
            std::string sel = trimAscii(selectors.substr(s0, comma - s0));
            s0 = comma + 1;
            if (sel.empty() || sel.find(':') != std::string::npos || sel.find('[') != std::string::npos) continue;

            size_t lastSep = sel.find_last_of(" \t>+~");
            std::string tail = (lastSep == std::string::npos) ? sel : trimAscii(sel.substr(lastSep + 1));
            size_t dot = tail.rfind('.');
            if (dot != std::string::npos && dot + 1 < tail.size()) {
                std::string cls = toLowerAscii(tail.substr(dot + 1));
                bool valid = !cls.empty();
                for (char c : cls) if (!isIdentCssChar(c)) { valid = false; break; }
                if (valid) outHidden.insert(std::move(cls));
            }
        }
    }
}

bool isVoidHtmlTag(const std::string& t) {
    return t == "br" || t == "hr" || t == "img" || t == "input" || t == "link" ||
           t == "meta" || t == "source" || t == "area" || t == "base" ||
           t == "col" || t == "embed" || t == "param" || t == "track" || t == "wbr";
}

bool isSkippedSubtreeTag(const std::string& t) {
    return t == "style" || t == "script" || t == "head" || t == "svg" ||
           t == "audio" || t == "video" || t == "noscript" || t == "template";
}

struct ParsedTag {
    std::string name;
    bool isClosing = false;
    bool selfClosing = false;
    bool hasHiddenAttr = false;
    std::string clsPadded;
    std::string styleLow;
    std::string href;
    std::string dataLayer;
};

ParsedTag parseHtmlTagContent(const std::string& rawTag) {
    ParsedTag pt;
    size_t i = 0, n = rawTag.size();
    while (i < n && static_cast<unsigned char>(rawTag[i]) <= 0x20) ++i;
    if (i < n && rawTag[i] == '/') {
        pt.isClosing = true;
        ++i;
        while (i < n && static_cast<unsigned char>(rawTag[i]) <= 0x20) ++i;
    }
    size_t ns = i;
    while (i < n && static_cast<unsigned char>(rawTag[i]) > 0x20 && rawTag[i] != '/' && rawTag[i] != '>') ++i;
    pt.name = toLowerAscii(rawTag.substr(ns, i - ns));
    if (pt.isClosing || pt.name.empty()) return pt;

    while (i < n) {
        while (i < n && static_cast<unsigned char>(rawTag[i]) <= 0x20) ++i;
        if (i >= n) break;
        if (rawTag[i] == '/') { pt.selfClosing = true; ++i; continue; }

        size_t as = i;
        while (i < n && static_cast<unsigned char>(rawTag[i]) > 0x20 && rawTag[i] != '=' && rawTag[i] != '/') ++i;
        std::string attr = toLowerAscii(rawTag.substr(as, i - as));
        while (i < n && static_cast<unsigned char>(rawTag[i]) <= 0x20) ++i;

        std::string val;
        if (i < n && rawTag[i] == '=') {
            ++i;
            while (i < n && static_cast<unsigned char>(rawTag[i]) <= 0x20) ++i;
            if (i < n && (rawTag[i] == '"' || rawTag[i] == '\'')) {
                char q = rawTag[i++];
                size_t vs = i;
                while (i < n && rawTag[i] != q) ++i;
                val = rawTag.substr(vs, i - vs);
                if (i < n && rawTag[i] == q) ++i;
            } else {
                size_t vs = i;
                while (i < n && static_cast<unsigned char>(rawTag[i]) > 0x20 && rawTag[i] != '/') ++i;
                val = rawTag.substr(vs, i - vs);
            }
        }

        if (attr == "hidden") {
            pt.hasHiddenAttr = true;
        } else if (attr == "class" && !val.empty()) {
            std::string low = toLowerAscii(val);
            pt.clsPadded = " ";
            bool inSp = true;
            for (char c : low) {
                if (static_cast<unsigned char>(c) <= 0x20) {
                    if (!inSp) { pt.clsPadded.push_back(' '); inSp = true; }
                } else {
                    pt.clsPadded.push_back(c);
                    inSp = false;
                }
            }
            if (!inSp) pt.clsPadded.push_back(' ');
        } else if (attr == "style" && !val.empty()) {
            for (char c : val) {
                if (static_cast<unsigned char>(c) > 0x20) {
                    pt.styleLow.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                }
            }
        } else if (attr == "href" && !val.empty()) {
            pt.href = decodeHtmlEntitiesUtf8(trimAscii(val));
        } else if (attr == "data-layer" && !val.empty()) {
            pt.dataLayer = toLowerAscii(trimAscii(val));
        }
    }
    return pt;
}

bool shouldSkipNode(const ParsedTag& pt, const std::unordered_set<std::string>& hiddenClasses) {
    if (pt.hasHiddenAttr) return true;
    if (pt.styleLow.find("display:none") != std::string::npos) return true;
    if (!pt.href.empty()) {
        std::string hLow = toLowerAscii(pt.href);
        if (hLow.rfind("sound://", 0) == 0 || hLow.rfind("snd://", 0) == 0) return true;
    }
    if (!pt.clsPadded.empty()) {
        for (const char* uiCls : { "od-tbtns", "od-tbtn", "od-ebtn", "od-spk", "od-dots", "od-pline" }) {
            if (pt.clsPadded.find(std::string(" ") + uiCls + " ") != std::string::npos) return true;
        }
        if (!hiddenClasses.empty()) {
            size_t p = 1;
            while (p < pt.clsPadded.size()) {
                size_t sp = pt.clsPadded.find(' ', p);
                if (sp == std::string::npos) break;
                if (sp > p && hiddenClasses.find(pt.clsPadded.substr(p, sp - p)) != hiddenClasses.end()) {
                    return true;
                }
                p = sp + 1;
            }
        }
    }
    return false;
}

std::string stripOuterSlashesOrBrackets(std::string s) {
    s = trimAscii(s);
    while (s.size() >= 2) {
        if ((s.front() == '/' && s.back() == '/' && s.find('/', 1) == s.size() - 1) ||
            (s.front() == '[' && s.back() == ']' && s.find(']', 1) == s.size() - 1)) {
            s = trimAscii(s.substr(1, s.size() - 2));
        } else {
            break;
        }
    }
    return s;
}

} // namespace

std::unordered_set<std::string> scanInlineHiddenClasses(const std::string& html) {
    std::unordered_set<std::string> hidden;
    std::string low = toLowerAscii(html);
    size_t pos = 0;
    while ((pos = low.find("<style", pos)) != std::string::npos) {
        size_t gt = low.find('>', pos + 6);
        if (gt == std::string::npos) break;
        size_t close = low.find("</style>", gt + 1);
        if (close == std::string::npos) break;
        collectHiddenClassesFromStyleBlock(html.substr(gt + 1, close - (gt + 1)), hidden);
        pos = close + 8;
    }
    return hidden;
}

bool isBlockHtmlTag(const std::string& t) {
    return t == "div" || t == "p" || t == "li" || t == "ul" || t == "ol" ||
           t == "section" || t == "article" || t == "aside" || t == "blockquote" ||
           t == "details" || t == "summary" || t == "header" || t == "footer" ||
           t == "h1" || t == "h2" || t == "h3" || t == "h4" || t == "h5" || t == "h6" ||
           t == "table" || t == "tr" || t == "dl" || t == "dt" || t == "dd" ||
           t == "ar" || t == "def" || t == "ex";
}

std::vector<HtmlNode> buildHtmlArena(const std::string& html,
                                     const std::unordered_set<std::string>& hiddenClasses) {
    std::vector<HtmlNode> arena;
    arena.reserve(std::min<size_t>(512, html.size() / 16 + 16));
    arena.push_back(HtmlNode{ "root", {}, {}, {}, {}, {} });

    std::vector<int> stack = { 0 };
    std::string skipUntilCloseTag;
    int skipDepth = 0;

    auto pushText = [&](const std::string& rawSlice) {
        if (rawSlice.empty() || skipDepth > 0) return;
        std::string decoded = decodeHtmlEntitiesUtf8(rawSlice);
        if (decoded.empty()) return;
        int idx = static_cast<int>(arena.size());
        arena.push_back(HtmlNode{ {}, {}, {}, {}, std::move(decoded), {} });
        arena[static_cast<size_t>(stack.back())].children.push_back(idx);
    };

    size_t i = 0, n = html.size();
    while (i < n) {
        size_t lt = html.find('<', i);
        if (lt == std::string::npos) {
            pushText(html.substr(i));
            break;
        }
        if (lt > i) pushText(html.substr(i, lt - i));

        if (lt + 3 < n && html[lt + 1] == '!' && html[lt + 2] == '-' && html[lt + 3] == '-') {
            size_t endC = html.find("-->", lt + 4);
            i = (endC == std::string::npos) ? n : (endC + 3);
            continue;
        }
        if (lt + 1 < n && (html[lt + 1] == '!' || html[lt + 1] == '?')) {
            size_t gt = html.find('>', lt + 2);
            i = (gt == std::string::npos) ? n : (gt + 1);
            continue;
        }

        size_t gt = html.find('>', lt + 1);
        if (gt == std::string::npos) {
            pushText(html.substr(lt));
            break;
        }
        ParsedTag pt = parseHtmlTagContent(html.substr(lt + 1, gt - (lt + 1)));
        i = gt + 1;
        if (pt.name.empty()) continue;

        if (skipDepth > 0) {
            if (pt.name == skipUntilCloseTag) {
                if (pt.isClosing) --skipDepth;
                else if (!pt.selfClosing && !isVoidHtmlTag(pt.name)) ++skipDepth;
                if (skipDepth <= 0) { skipDepth = 0; skipUntilCloseTag.clear(); }
            }
            continue;
        }

        if (pt.isClosing) {
            for (size_t s = stack.size(); s > 1; --s) {
                if (arena[static_cast<size_t>(stack[s - 1])].tag == pt.name) {
                    stack.resize(s - 1);
                    break;
                }
            }
            continue;
        }

        const bool isVoid = pt.selfClosing || isVoidHtmlTag(pt.name);
        if (isSkippedSubtreeTag(pt.name) || shouldSkipNode(pt, hiddenClasses)) {
            if (!isVoid) {
                skipUntilCloseTag = pt.name;
                skipDepth = 1;
            }
            continue;
        }

        if (pt.name == "br" || pt.name == "hr") {
            pushText("\n");
            continue;
        }

        int idx = static_cast<int>(arena.size());
        arena.push_back(HtmlNode{ pt.name, std::move(pt.clsPadded), std::move(pt.href),
                                  std::move(pt.dataLayer), {}, {} });
        arena[static_cast<size_t>(stack.back())].children.push_back(idx);
        if (!isVoid && stack.size() < 64) {
            stack.push_back(idx);
        }
    }
    return arena;
}

bool needsSiblingElementSpace(const std::string& left, const std::string& right) {
    if (left.empty() || right.empty()) return false;
    const unsigned char lc = static_cast<unsigned char>(left.back());
    const unsigned char rc = static_cast<unsigned char>(right.front());
    if (lc <= 0x20 || rc <= 0x20) return false;
    if (lc == '(' || lc == '[' || lc == '/' || lc == '-') return false;
    if (rc == ',' || rc == '.' || rc == ';' || rc == ':' || rc == '!' || rc == '?' ||
        rc == ')' || rc == ']' || rc == '/') {
        return false;
    }
    return true;
}

std::string collectCleanInlineText(const std::vector<HtmlNode>& arena, int idx) {
    const auto& node = arena[static_cast<size_t>(idx)];
    if (node.isText()) return node.text;

    std::string acc;
    bool prevWasElem = false;
    for (int chIdx : node.children) {
        const auto& ch = arena[static_cast<size_t>(chIdx)];
        std::string piece = collectCleanInlineText(arena, chIdx);
        if (piece.empty()) continue;
        const bool curIsElem = !ch.isText();
        if (prevWasElem && curIsElem && needsSiblingElementSpace(acc, piece)) {
            acc.push_back(' ');
        } else if (!acc.empty() && !curIsElem && prevWasElem &&
                   (ch.isText() && !piece.empty() && piece.front() != ',' && piece.front() != '.' &&
                    piece.front() != ';' && piece.front() != ':' && piece.front() != ')' && piece.front() != ']')) {
            if (acc.size() >= 2 && acc.compare(acc.size() - 2, 2, "\xC2\xB7") == 0 && piece.front() != ' ') {
                acc.push_back(' ');
            }
        } else if (!acc.empty() && curIsElem && !prevWasElem &&
                   piece.rfind("\xC2\xB7", 0) == 0 && acc.back() != ' ') {
            acc.push_back(' ');
        }
        acc += piece;
        prevWasElem = curIsElem;
    }
    return collapseSpacesUtf8(acc, false);
}

std::string extractAccentIpaFromNode(const std::vector<HtmlNode>& arena, int idx, const std::string& accent) {
    std::string usIpa, ukIpa, anyIpa;
    const bool wantUk = (toLowerAscii(accent) == "uk");

    auto scan = [&](auto& self, int nIdx, std::string curLabel) -> void {
        const auto& nd = arena[static_cast<size_t>(nIdx)];
        if (nd.isText()) return;
        for (int cIdx : nd.children) {
            const auto& ch = arena[static_cast<size_t>(cIdx)];
            if (ch.hasClass("od-ac") || ch.hasClass("dialect") || ch.hasClass("region")) {
                std::string lbl = toLowerAscii(trimAscii(collectCleanInlineText(arena, cIdx)));
                if (lbl.find("uk") != std::string::npos || lbl.find("br") != std::string::npos || lbl == "\xE8\x8B\xB1") {
                    curLabel = "uk";
                } else if (lbl.find("us") != std::string::npos || lbl.find("am") != std::string::npos || lbl == "\xE7\xBE\x8E") {
                    curLabel = "us";
                }
            } else if (ch.hasClass("od-ph") || ch.hasClass("phon") || ch.hasClass("ipa")) {
                std::string ph = stripOuterSlashesOrBrackets(collectCleanInlineText(arena, cIdx));
                if (!ph.empty()) {
                    if (curLabel == "us" && usIpa.empty()) usIpa = ph;
                    else if (curLabel == "uk" && ukIpa.empty()) ukIpa = ph;
                    if (anyIpa.empty()) anyIpa = ph;
                }
            } else {
                self(self, cIdx, curLabel);
            }
        }
    };
    scan(scan, idx, "");

    if (wantUk && !ukIpa.empty()) return ukIpa;
    if (!wantUk && !usIpa.empty()) return usIpa;
    if (!usIpa.empty()) return usIpa;
    if (!ukIpa.empty()) return ukIpa;
    if (!anyIpa.empty()) return anyIpa;

    std::string raw = collectCleanInlineText(arena, idx);
    auto extractSlashAfter = [&](const char* tag) -> std::string {
        size_t p = raw.find(tag);
        if (p == std::string::npos) return {};
        size_t s1 = raw.find('/', p);
        size_t s2 = (s1 != std::string::npos) ? raw.find('/', s1 + 1) : std::string::npos;
        return (s2 != std::string::npos && s2 > s1 + 1) ? trimAscii(raw.substr(s1 + 1, s2 - s1 - 1)) : std::string{};
    };
    std::string fUs = extractSlashAfter("US");
    if (fUs.empty()) fUs = extractSlashAfter("AmE");
    std::string fUk = extractSlashAfter("UK");
    if (fUk.empty()) fUk = extractSlashAfter("BrE");
    if (wantUk && !fUk.empty()) return fUk;
    if (!wantUk && !fUs.empty()) return fUs;
    if (!fUs.empty()) return fUs;
    if (!fUk.empty()) return fUk;
    return stripOuterSlashesOrBrackets(raw);
}

std::string normalizeStandardPosBadge(const std::string& rawPos) {
    std::string p = trimAscii(rawPos);
    std::string low = toLowerAscii(p);
    static constexpr struct { const char* k; const char* v; } kMap[] = {
        { "noun", "n." }, { "n", "n." }, { "n.", "n." },
        { "verb", "v." }, { "v", "v." }, { "v.", "v." },
        { "transitive verb", "vt." }, { "vt", "vt." }, { "vt.", "vt." },
        { "intransitive verb", "vi." }, { "vi", "vi." }, { "vi.", "vi." },
        { "adjective", "adj." }, { "adj", "adj." }, { "adj.", "adj." }, { "a.", "adj." },
        { "adverb", "adv." }, { "adv", "adv." }, { "adv.", "adv." }, { "ad.", "adv." },
        { "preposition", "prep." }, { "prep", "prep." }, { "prep.", "prep." },
        { "conjunction", "conj." }, { "conj", "conj." }, { "conj.", "conj." },
        { "pronoun", "pron." }, { "pron", "pron." }, { "pron.", "pron." },
        { "determiner", "det." }, { "det", "det." }, { "det.", "det." },
        { "interjection", "int." }, { "exclamation", "int." }, { "int", "int." }, { "int.", "int." }, { "interj.", "int." },
        { "numeral", "num." }, { "number", "num." }, { "num", "num." }, { "num.", "num." },
        { "auxiliary verb", "aux." }, { "auxiliary", "aux." }, { "aux", "aux." }, { "aux.", "aux." },
        { "abbreviation", "abbr." }, { "abbr", "abbr." }, { "abbr.", "abbr." },
        { "particle", "part." }, { "part", "part." }, { "part.", "part." },
        { "article", "art." }, { "art", "art." }, { "art.", "art." },
        { "phrasal verb", "phr. v." }, { "phrase", "phr." }, { "phr.", "phr." },
        { "prefix", "pref." }, { "suffix", "suf." },
    };
    for (const auto& kv : kMap) {
        if (low == kv.k) return kv.v;
    }
    return (p.size() <= 10) ? p : std::string{};
}

std::string extractEntryLinkTarget(const std::string& href) {
    if (href.rfind("entry://", 0) != 0) return {};
    std::string raw = href.substr(8);
    size_t hash = raw.find('#');
    if (hash != std::string::npos) raw.resize(hash);
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            auto hexVal = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            int hi = hexVal(raw[i + 1]), lo = hexVal(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return trimAscii(out);
}

} // namespace dict_html
} // namespace hoverdict
