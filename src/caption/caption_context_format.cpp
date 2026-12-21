#include "caption/caption_context.h"
#include "ai/ai_chat_transport.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_set>
#include <vector>

namespace hoverdict {

namespace {

constexpr size_t kMaxTopicBytes     = 180;
constexpr size_t kMaxGlossaryBytes  = 760;
constexpr size_t kMaxAsrHintBytes   = 1280;
constexpr size_t kMaxGlossaryItems  = 20;
constexpr size_t kMaxAsrHintItems   = 48;
constexpr size_t kMaxLanguageCodes  = 3;

bool isPlaceholderContextValue(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    return lo.empty() || lo == "none" || lo == "n/a" || lo == "na" || lo == "null" ||
           lo == "unknown" || lo == "-" || lo == "[]" || lo == "(none)" || lo == "none.";
}

std::string normalizeSingleSpeechLangCode(const std::string& rawTok) {
    std::string lo = toLowerAscii(trimAscii(rawTok));
    for (char& c : lo) {
        if (c == '_') c = '-';
    }
    if (lo.empty() || lo == "auto" || lo == "mixed" || lo == "multilingual" || isPlaceholderContextValue(lo)) {
        return {};
    }
    if (lo == "zh" || lo == "zh-cn" || lo == "zh-hans" || lo == "zh-hans-cn" || lo == "zh-sg" ||
        lo == "cmn" || lo == "cmn-hans" || lo == "cmn-hans-cn" || lo == "mandarin" ||
        lo == "chinese" || lo == "simplified chinese" || lo == "zh-hans-sg" ||
        rawTok == "\xE4\xB8\xAD\xE6\x96\x87" || rawTok == "\xE6\x99\xAE\xE9\x80\x9A\xE8\xAF\x9D" ||
        rawTok == "\xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87") {
        return "cmn-Hans-CN";
    }
    if (lo == "zh-tw" || lo == "zh-hant" || lo == "zh-hant-tw" || lo == "cmn-hant" ||
        lo == "cmn-hant-tw" || lo == "traditional chinese" ||
        rawTok == "\xE7\xB9\x81\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87" ||
        rawTok == "\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87") {
        return "cmn-Hant-TW";
    }
    if (lo == "zh-hk" || lo == "yue" || lo == "yue-hk" || lo == "yue-hant-hk" || lo == "cantonese" ||
        rawTok == "\xE7\xB2\xA4\xE8\xAF\xAD" || rawTok == "\xE7\xB2\xB5\xE8\xAA\x9E") {
        return "yue-Hant-HK";
    }
    if (lo == "en" || lo == "en-us" || lo == "english") return "en-US";
    if (lo == "en-gb") return "en-GB";
    if (lo == "ja" || lo == "ja-jp" || lo == "japanese") return "ja-JP";
    if (lo == "ko" || lo == "ko-kr" || lo == "korean") return "ko-KR";
    if (lo == "es" || lo == "es-es" || lo == "spanish") return "es-ES";
    if (lo == "fr" || lo == "fr-fr" || lo == "french") return "fr-FR";
    if (lo == "de" || lo == "de-de" || lo == "german") return "de-DE";
    if (lo == "ru" || lo == "ru-ru" || lo == "russian") return "ru-RU";
    if (lo == "ar" || lo == "ar-xa" || lo == "arabic") return "ar-XA";
    if (lo == "pt" || lo == "pt-br" || lo == "portuguese") return "pt-BR";
    if (lo == "it" || lo == "it-it" || lo == "italian") return "it-IT";
    if (lo == "tr" || lo == "tr-tr" || lo == "turkish") return "tr-TR";
    if (lo == "vi" || lo == "vi-vn" || lo == "vietnamese") return "vi-VN";
    if (lo == "th" || lo == "th-th" || lo == "thai") return "th-TH";
    if (lo == "id" || lo == "id-id" || lo == "indonesian") return "id-ID";
    if (lo == "hi" || lo == "hi-in" || lo == "hindi") return "hi-IN";

    // Accept well-formed BCP-47 tags like `en-AU`, `es-MX`, `pt-PT`, `fr-CA`
    const size_t dash = lo.find('-');
    if (dash >= 2 && dash <= 3 && lo.size() <= 16) {
        std::vector<std::string> parts;
        for (size_t p = 0; p < lo.size(); ) {
            size_t d = lo.find('-', p);
            if (d == std::string::npos) d = lo.size();
            parts.push_back(lo.substr(p, d - p));
            p = d + 1;
        }
        if (parts.size() >= 2 && parts.size() <= 3) {
            bool valid = true;
            for (const auto& pt : parts) {
                if (pt.size() < 2 || pt.size() > 8) { valid = false; break; }
                for (unsigned char c : pt) {
                    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) { valid = false; break; }
                }
            }
            if (valid) {
                if (parts.size() == 2) {
                    std::string reg = parts[1];
                    for (char& c : reg) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                    return parts[0] + "-" + reg;
                }
                std::string script = parts[1];
                if (!script.empty() && script[0] >= 'a' && script[0] <= 'z') {
                    script[0] = static_cast<char>(script[0] - 'a' + 'A');
                }
                std::string reg = parts[2];
                for (char& c : reg) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                return parts[0] + "-" + script + "-" + reg;
            }
        }
    }
    return {};
}

std::string normalizeTermDedupKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) out.push_back(static_cast<char>(cp));
        else if (cp >= 'A' && cp <= 'Z') out.push_back(static_cast<char>(cp + 32));
        else if (cp > 0x7Fu && isUnicodeLetterCp(cp)) encodeUtf8Codepoint(toLowerCodepoint(cp), out);
    }
    return out;
}

std::string cleanSingleLineFragment(std::string s) {
    s = ai_detail::stripThinkBlocks(std::move(s));
    if (size_t openThink = s.find("<think>"); openThink != std::string::npos) s.erase(openThink);
    s = neutralizeCaptionPromptTags(std::move(s));
    for (char& c : s) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (char c : s) {
        if (c == '*' || c == '`') continue;
        if (c == ' ') {
            if (!out.empty() && !prevSpace) { out.push_back(' '); prevSpace = true; }
        } else {
            out.push_back(c);
            prevSpace = false;
        }
    }
    out = trimAscii(out);
    while (!out.empty() && (out.front() == '-' || out.front() == ':' || out.front() == ' ')) {
        out.erase(out.begin());
    }
    if (out.size() >= 3 && out[0] >= '0' && out[0] <= '9') {
        size_t d = 1;
        while (d < out.size() && d < 3 && out[d] >= '0' && out[d] <= '9') ++d;
        if (d + 1 < out.size() && (out[d] == '.' || out[d] == ')') && out[d + 1] == ' ') {
            out = trimAscii(out.substr(d + 2));
        }
    }
    if (out.size() >= 2 &&
        ((out.front() == '"' && out.back() == '"') || (out.front() == '\'' && out.back() == '\''))) {
        out = trimAscii(out.substr(1, out.size() - 2));
    }
    return isPlaceholderContextValue(out) ? std::string{} : out;
}

std::string sanitizeTopicLine(std::string s, size_t maxBytes) {
    std::string out = cleanSingleLineFragment(std::move(s));
    if (out.size() > maxBytes) {
        out = trimAscii(truncateUtf8Bytes(out, maxBytes));
        while (!out.empty() && (out.back() == ';' || out.back() == ',' || out.back() == '=' || out.back() == '(')) {
            out.pop_back();
            out = trimAscii(out);
        }
    }
    return out;
}

struct GlossaryEntry {
    std::string canonical;
    std::string dedupKey;
    std::string formatted;
    bool hasAsrTrap = false;
};

std::string extractCanonicalLhsTerm(const std::string& lhs, bool* outHasParen = nullptr) {
    if (outHasParen) *outHasParen = false;
    size_t parenPos = lhs.find('(');
    const size_t fullWidthParen = lhs.find("\xEF\xBC\x88"); // （
    if (fullWidthParen != std::string::npos && (parenPos == std::string::npos || fullWidthParen < parenPos)) {
        parenPos = fullWidthParen;
    }
    if (parenPos == std::string::npos) return trimAscii(lhs);
    if (outHasParen) *outHasParen = true;
    return trimAscii(lhs.substr(0, parenPos));
}

bool hasNonLatinTargetScriptConflict(const std::string& canonical,
                                     const std::string& rhs,
                                     const std::string& variant) {
    const ScriptCounts rSc = countScriptsUtf8(rhs);
    const ScriptCounts cSc = countScriptsUtf8(canonical);
    const ScriptCounts vSc = countScriptsUtf8(variant);
    if (rSc.cjk > 0 && cSc.cjk == 0 && vSc.cjk > 0) return true;
    if (rSc.kana > 0 && cSc.kana == 0 && vSc.kana > 0) return true;
    if (rSc.hangul > 0 && cSc.hangul == 0 && vSc.hangul > 0) return true;
    if (rSc.cyrillic > 0 && cSc.cyrillic == 0 && vSc.cyrillic > 0) return true;
    if (rSc.arabic > 0 && cSc.arabic == 0 && vSc.arabic > 0) return true;
    return false;
}

// Validates and cleans any parenthetical on the LHS of a glossary entry:
// - Keeps ONLY genuine `canonical(ASR:different_misheard)` traps (stripping identity `ASR:same` traps
//   and bogus target-language translation traps like `Nüwa(ASR:女娲)=女娲` or `azteca(ASR:阿兹特克)=阿兹特克`).
// - Strips bogus non-ASR phonetic/translation parens emitted by small local VLMs (e.g. `selection(赛隆)`).
bool sanitizeGlossaryLhs(const std::string& rawLhs,
                         const std::string& rhs,
                         const std::string& rhsKey,
                         std::string& outCanonical,
                         std::string& outKey,
                         std::string& outCleanLhs,
                         bool& outHasValidAsrTrap) {
    outCanonical.clear();
    outKey.clear();
    outCleanLhs.clear();
    outHasValidAsrTrap = false;

    size_t openPos = rawLhs.find('(');
    size_t openLen = 1;
    const size_t fwOpen = rawLhs.find("\xEF\xBC\x88"); // （
    if (fwOpen != std::string::npos && (openPos == std::string::npos || fwOpen < openPos)) {
        openPos = fwOpen;
        openLen = 3;
    }

    if (openPos == std::string::npos) {
        outCanonical = trimAscii(rawLhs);
        outKey = normalizeTermDedupKey(outCanonical);
        outCleanLhs = outCanonical;
        return !outCanonical.empty() && !outKey.empty();
    }

    size_t closePos = std::string::npos;
    if (openLen == 1) {
        closePos = rawLhs.find(')', openPos + openLen);
    } else {
        closePos = rawLhs.find("\xEF\xBC\x89", openPos + openLen); // ）
        if (closePos == std::string::npos) closePos = rawLhs.find(')', openPos + openLen);
    }
    if (closePos == std::string::npos) return false; // Drop truncated/unclosed parenthetical entry

    outCanonical = trimAscii(rawLhs.substr(0, openPos));
    outKey = normalizeTermDedupKey(outCanonical);
    if (outCanonical.empty() || outKey.empty()) return false;

    const std::string inside = trimAscii(rawLhs.substr(openPos + openLen, closePos - (openPos + openLen)));
    size_t asrPrefixLen = 0;
    if (inside.size() >= 4 && asciiStartsWithIgnoreCase(inside, "asr:")) {
        asrPrefixLen = 4;
    } else if (inside.size() >= 6 && asciiStartsWithIgnoreCase(inside, "asr") &&
               inside.compare(3, 3, "\xEF\xBC\x9A") == 0) {
        asrPrefixLen = 6;
    }

    if (asrPrefixLen == 0) {
        // Non-ASR parenthetical (e.g. `selection(赛隆)` or `properties(属性)`) -> keep clean canonical term only
        outCleanLhs = outCanonical;
        return true;
    }

    std::string variantsRaw = trimAscii(inside.substr(asrPrefixLen));
    std::string normVars;
    normVars.reserve(variantsRaw.size());
    for (size_t i = 0; i < variantsRaw.size(); ) {
        if (variantsRaw[i] == ',' || variantsRaw[i] == '|') {
            normVars.push_back('/');
            ++i;
        } else if (i + 3 <= variantsRaw.size() &&
                   (variantsRaw.compare(i, 3, "\xEF\xBC\x8C") == 0 ||
                    variantsRaw.compare(i, 3, "\xE3\x80\x81") == 0)) {
            normVars.push_back('/');
            i += 3;
        } else {
            normVars.push_back(variantsRaw[i++]);
        }
    }

    std::vector<std::string> cleanVariants;
    std::unordered_set<std::string> seenVars;
    for (size_t vp = 0; vp < normVars.size(); ) {
        size_t vs = normVars.find('/', vp);
        if (vs == std::string::npos) vs = normVars.size();
        const std::string v = trimAscii(normVars.substr(vp, vs - vp));
        vp = vs + 1;
        if (v.empty() || isPlaceholderContextValue(v)) continue;
        const std::string vKey = normalizeTermDedupKey(v);
        if (vKey.empty() || vKey == outKey) continue; // Strip useless identity traps like `natural(ASR:natural)`
        if (!rhsKey.empty() && vKey == rhsKey) continue; // NEVER treat the target translation as an ASR trap (`Nüwa(ASR:女娲)=女娲`)
        if (!rhs.empty() && hasNonLatinTargetScriptConflict(outCanonical, rhs, v)) continue;
        if (seenVars.insert(vKey).second) cleanVariants.push_back(v);
    }

    if (cleanVariants.empty()) {
        outCleanLhs = outCanonical;
        return true;
    }

    outHasValidAsrTrap = true;
    outCleanLhs = outCanonical + "(ASR:";
    for (size_t i = 0; i < cleanVariants.size(); ++i) {
        if (i > 0) outCleanLhs.push_back('/');
        outCleanLhs += cleanVariants[i];
    }
    outCleanLhs.push_back(')');
    return true;
}

std::vector<GlossaryEntry> parseGlossaryEntries(const std::string& raw) {
    std::vector<GlossaryEntry> entries;
    std::unordered_set<std::string> seen;
    for (size_t pos = 0; pos < raw.size(); ) {
        size_t sep = raw.find(';', pos);
        if (sep == std::string::npos) sep = raw.size();
        std::string item = cleanSingleLineFragment(raw.substr(pos, sep - pos));
        pos = sep + 1;
        if (item.empty()) continue;

        const size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= item.size()) continue;
        const std::string lhs = trimAscii(item.substr(0, eq));
        const std::string rhs = trimAscii(item.substr(eq + 1));
        if (lhs.empty() || rhs.empty() || isPlaceholderContextValue(lhs) || isPlaceholderContextValue(rhs)) continue;

        const std::string rhsKey = normalizeTermDedupKey(rhs);
        if (rhsKey.empty()) continue;

        std::string canonical, key, cleanLhs;
        bool hasValidAsrTrap = false;
        if (!sanitizeGlossaryLhs(lhs, rhs, rhsKey, canonical, key, cleanLhs, hasValidAsrTrap)) continue;
        // Drop trivial X=X identity mappings unless LHS records a genuine `(ASR:different_misheard)` trap
        if (!hasValidAsrTrap && key == rhsKey) continue;
        if (!seen.insert(key).second) continue;

        std::string formatted = cleanLhs + "=" + rhs;
        if (formatted.size() <= 96) {
            entries.push_back(GlossaryEntry{ std::move(canonical), std::move(key), std::move(formatted), hasValidAsrTrap });
        }
    }
    return entries;
}

template <typename T, typename Fn>
std::string packDelimitedItems(const std::vector<T>& items, size_t maxItems, size_t maxBytes,
                               const char* sep, Fn&& getText) {
    std::string out;
    const size_t sepLen = std::strlen(sep);
    size_t count = 0;
    for (const auto& item : items) {
        if (count >= maxItems) break;
        const std::string& s = getText(item);
        const size_t addLen = (out.empty() ? 0 : sepLen) + s.size();
        if (out.size() + addLen > maxBytes) { if (!out.empty()) continue; else break; }
        if (!out.empty()) out += sep;
        out += s;
        ++count;
    }
    return out;
}

std::string packGlossaryEntries(const std::vector<GlossaryEntry>& entries,
                                size_t maxItems = kMaxGlossaryItems, size_t maxBytes = kMaxGlossaryBytes) {
    return packDelimitedItems(entries, maxItems, maxBytes, "; ",
                              [](const GlossaryEntry& e) -> const std::string& { return e.formatted; });
}

std::vector<std::string> parseAsrHintItems(const std::string& raw) {
    std::vector<std::string> items;
    std::unordered_set<std::string> seen;
    std::string norm;
    norm.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ) {
        if (raw[i] == ';') { norm.push_back(','); ++i; }
        else if (i + 3 <= raw.size() && (raw.compare(i, 3, "\xEF\xBC\x8C") == 0 ||
                 raw.compare(i, 3, "\xE3\x80\x81") == 0 || raw.compare(i, 3, "\xEF\xBC\x9B") == 0)) {
            norm.push_back(','); i += 3;
        } else { norm.push_back(raw[i++]); }
    }
    for (size_t pos = 0; pos < norm.size(); ) {
        size_t sep = norm.find(',', pos);
        if (sep == std::string::npos) sep = norm.size();
        std::string tok = cleanSingleLineFragment(norm.substr(pos, sep - pos));
        pos = sep + 1;
        if (tok.empty()) continue;
        if (size_t eq = tok.find('='); eq != std::string::npos) tok = trimAscii(tok.substr(0, eq));
        tok = extractCanonicalLhsTerm(tok);
        if (tok.empty() || tok.size() > 48 || isPlaceholderContextValue(tok)) continue;
        if (countScriptsUtf8(tok).total() == 0) continue;
        if (tok.size() == 1 && static_cast<unsigned char>(tok[0]) < 0x80u) continue;
        const std::string key = normalizeTermDedupKey(tok);
        if (!key.empty() && seen.insert(key).second) items.push_back(std::move(tok));
    }
    return items;
}

std::string packAsrHintItems(const std::vector<std::string>& items, size_t maxItems, size_t maxBytes) {
    return packDelimitedItems(items, maxItems, maxBytes, ", ",
                              [](const std::string& s) -> const std::string& { return s; });
}

bool isGenericTopicStopword(const std::string& tok) {
    static const std::unordered_set<std::string> kStop = {
        "stream", "live", "livestream", "video", "watch", "watching", "episode", "show",
        "game", "gaming", "gameplay", "match", "pro", "player", "speaker", "host", "chat",
        "lecture", "tutorial", "course", "talk", "podcast", "meeting", "discussion", "clip",
        "korean", "english", "japanese", "chinese", "mandarin", "spanish", "french", "german",
        "russian", "arabic", "turkish", "with", "about", "from", "using", "into", "the", "and"
    };
    return kStop.find(tok) != kStop.end();
}

std::unordered_set<std::string> extractTopicDomainTokens(const std::string& topic) {
    std::unordered_set<std::string> toks;
    std::string cur;
    auto flush = [&]() {
        if (cur.size() >= 3 && !isGenericTopicStopword(cur)) toks.insert(cur);
        cur.clear();
    };
    for (size_t i = 0; i < topic.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(topic, i);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
            flush();
            std::string cjk;
            encodeUtf8Codepoint(cp, cjk);
            toks.insert(std::move(cjk));
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            cur.push_back(static_cast<char>(cp));
        } else if (cp >= 'A' && cp <= 'Z') {
            cur.push_back(static_cast<char>(cp + 32));
        } else if (cp > 0x7Fu && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), cur);
        } else {
            flush();
        }
    }
    flush();
    return toks;
}

bool didTopicSwitchDomain(const std::string& prevTopic, const std::string& nextTopic) {
    if (prevTopic.empty() || nextTopic.empty()) return false;
    const auto a = extractTopicDomainTokens(prevTopic);
    const auto b = extractTopicDomainTokens(nextTopic);
    if (a.empty() || b.empty()) return false;
    for (const auto& t : a) {
        if (b.find(t) != b.end()) return false;
        if (t.size() >= 6u && static_cast<unsigned char>(t[0]) < 0x80u) {
            for (const auto& u : b) {
                if (u.size() >= 6u && static_cast<unsigned char>(u[0]) < 0x80u &&
                    t.compare(0, 6u, u, 0, 6u) == 0) {
                    return false;
                }
            }
        }
    }
    return true;
}

std::string stripBrowserChromeFromTitle(std::string title) {
    title = cleanSingleLineFragment(std::move(title));
    if (!title.empty() && title.front() == '(') {
        size_t rp = title.find(')');
        if (rp != std::string::npos && rp <= 6) {
            bool allDigits = (rp > 1);
            for (size_t k = 1; k < rp; ++k) {
                if (title[k] < '0' || title[k] > '9') { allDigits = false; break; }
            }
            if (allDigits) title = trimAscii(title.substr(rp + 1));
        }
    }
    static constexpr const char* kBrowserSuffixes[] = {
        " - google chrome", " - chrome", " - microsoft edge", " - edge",
        " - mozilla firefox", " - firefox", " - brave", " - arc", " - opera", " - safari",
        " \xE2\x80\x94 mozilla firefox", " - personal - microsoft\xE2\x80\x8B edge"
    };
    const std::string low = toLowerAscii(title);
    for (const char* suf : kBrowserSuffixes) {
        const size_t n = std::strlen(suf);
        if (low.size() > n && low.compare(low.size() - n, n, suf) == 0) {
            title = trimAscii(title.substr(0, title.size() - n));
            break;
        }
    }
    return title;
}

} // namespace

std::string neutralizeCaptionPromptTags(std::string s) {
    if (s.find('<') == std::string::npos) return s;
    static constexpr const char* kReservedTags[] = {
        "scene", "ctx", "draft", "text", "prior_context", "recent_speech", "window_context", "system"
    };
    for (size_t pos = 0; (pos = s.find('<', pos)) != std::string::npos; ) {
        const size_t gt = s.find('>', pos + 1);
        if (gt == std::string::npos || gt - pos > 24) { ++pos; continue; }
        size_t ns = pos + 1, ne = gt;
        while (ns < gt && (s[ns] == '/' || s[ns] == ' ')) ++ns;
        while (ne > ns && (s[ne - 1] == '/' || s[ne - 1] == ' ')) --ne;
        const std::string tagLow = toLowerAscii(s.substr(ns, ne - ns));
        bool reserved = false;
        for (const char* rt : kReservedTags) {
            if (tagLow == rt) { reserved = true; break; }
        }
        if (reserved) { s[pos] = '['; s[gt] = ']'; pos = gt + 1; }
        else { ++pos; }
    }
    return s;
}

std::string CaptionSessionContext::formatForTranslationSystemPrompt() const {
    if (topic.empty() && glossary.empty()) return {};
    const std::string cleanTopic = neutralizeCaptionPromptTags(topic);
    const std::string cleanGlossary = neutralizeCaptionPromptTags(glossary);
    std::string out = "<scene>\n";
    if (!cleanTopic.empty()) out += "Topic: " + cleanTopic + "\n";
    if (!cleanGlossary.empty()) out += "Glossary: " + cleanGlossary + "\n";
    out += "</scene>";
    return out;
}

std::vector<std::string> parseSpeechLanguageCodes(const std::string& raw) {
    std::vector<std::string> out;
    if (raw.empty()) return out;
    std::string norm;
    norm.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ) {
        if (raw[i] == ';' || raw[i] == '/' || raw[i] == '|' || raw[i] == '+') {
            norm.push_back(',');
            ++i;
        } else if (i + 3 <= raw.size() &&
                   (raw.compare(i, 3, "\xEF\xBC\x8C") == 0 ||
                    raw.compare(i, 3, "\xE3\x80\x81") == 0 ||
                    raw.compare(i, 3, "\xEF\xBC\x9B") == 0)) {
            norm.push_back(',');
            i += 3;
        } else {
            norm.push_back(raw[i++]);
        }
    }
    std::unordered_set<std::string> seen;
    for (size_t pos = 0; pos < norm.size() && out.size() < kMaxLanguageCodes; ) {
        size_t sep = norm.find(',', pos);
        if (sep == std::string::npos) sep = norm.size();
        const std::string tok = cleanSingleLineFragment(norm.substr(pos, sep - pos));
        pos = sep + 1;
        const std::string code = normalizeSingleSpeechLangCode(tok);
        if (!code.empty() && seen.insert(toLowerAscii(code)).second) {
            out.push_back(code);
        }
    }
    return out;
}

std::string CaptionSessionContext::formatForAsrPrompt(size_t maxItems, size_t maxBytes) const {
    std::vector<std::string> merged;
    std::unordered_set<std::string> seen;
    auto pushUnique = [&](const std::string& term) {
        const std::string key = normalizeTermDedupKey(term);
        if (!key.empty() && seen.insert(key).second) {
            merged.push_back(term);
        }
    };
    if (!asrHints.empty()) {
        for (const auto& t : parseAsrHintItems(asrHints)) pushUnique(t);
    }
    if (!glossary.empty()) {
        for (const auto& ge : parseGlossaryEntries(glossary)) {
            if (!ge.canonical.empty() && ge.canonical.size() <= 48 &&
                countScriptsUtf8(ge.canonical).total() > 0 &&
                !(ge.canonical.size() == 1 && static_cast<unsigned char>(ge.canonical[0]) < 0x80u)) {
                pushUnique(ge.canonical);
            }
        }
    }
    if (merged.empty()) return {}; // Never emit meta-language `topic` prose into ASR decoder prompts
    return packAsrHintItems(merged, maxItems, maxBytes);
}

CaptionFrameLumaSig computeFrameLumaSignature(const CapturedImage& img) {
    CaptionFrameLumaSig sig;
    if (!img.valid()) return sig;

    const int w = img.width, h = img.height;
    constexpr int kSubSamples = 8; // 8x8 = 64 samples/cell (9,216 reads total, <0.12ms on 4K)
    size_t blankDarkCells = 0, activeContentCells = 0;

    for (int gy = 0; gy < CaptionFrameLumaSig::kGridH; ++gy) {
        const int y0 = (gy * h) / CaptionFrameLumaSig::kGridH;
        const int cellH = std::max(1, ((gy + 1) * h) / CaptionFrameLumaSig::kGridH - y0);
        for (int gx = 0; gx < CaptionFrameLumaSig::kGridW; ++gx) {
            const int x0 = (gx * w) / CaptionFrameLumaSig::kGridW;
            const int cellW = std::max(1, ((gx + 1) * w) / CaptionFrameLumaSig::kGridW - x0);
            int sumLuma = 0, minLuma = 255, maxLuma = 0, brightSamples = 0;
            for (int iy = 0; iy < kSubSamples; ++iy) {
                const int sy = std::clamp(y0 + ((2 * iy + 1) * cellH) / (2 * kSubSamples), 0, h - 1);
                const uint8_t* row = img.bgra.data() + static_cast<size_t>(sy) * static_cast<size_t>(w) * 4u;
                for (int ix = 0; ix < kSubSamples; ++ix) {
                    const int sx = std::clamp(x0 + ((2 * ix + 1) * cellW) / (2 * kSubSamples), 0, w - 1);
                    const uint8_t* p = row + static_cast<size_t>(sx) * 4u;
                    const int luma = (114 * static_cast<int>(p[0]) + 587 * static_cast<int>(p[1]) +
                                      299 * static_cast<int>(p[2]) + 500) / 1000;
                    sumLuma += luma;
                    minLuma = std::min(minLuma, luma);
                    maxLuma = std::max(maxLuma, luma);
                    if (luma >= 28) ++brightSamples;
                }
            }
            const int avg = std::clamp(sumLuma / (kSubSamples * kSubSamples), 0, 255);
            sig.cells[static_cast<size_t>(gy * CaptionFrameLumaSig::kGridW + gx)] =
                static_cast<uint8_t>(std::clamp((avg * 3 + maxLuma + 2) / 4, 0, 255));
            if (avg <= 6 && maxLuma <= 24 && brightSamples == 0) ++blankDarkCells;
            if (maxLuma >= 38 && (maxLuma - minLuma >= 26 || avg >= 28)) ++activeContentCells;
        }
    }

    sig.valid = true;
    sig.mostlyBlack = (blankDarkCells * 100u >= CaptionFrameLumaSig::kCellCount * 94u) &&
                      (activeContentCells < 2);
    return sig;
}

float computeFrameLumaMad(const CaptionFrameLumaSig& a, const CaptionFrameLumaSig& b) {
    if (!a.valid || !b.valid) return 255.0f;
    int totalDiff = 0;
    for (size_t i = 0; i < CaptionFrameLumaSig::kCellCount; ++i) {
        totalDiff += std::abs(static_cast<int>(a.cells[i]) - static_cast<int>(b.cells[i]));
    }
    return static_cast<float>(totalDiff) / static_cast<float>(CaptionFrameLumaSig::kCellCount);
}

bool parseCaptionContextReply(const std::string& rawReply, CaptionSessionContext& outCtx) {
    outCtx = CaptionSessionContext{};
    std::string cleaned = ai_detail::stripThinkBlocks(rawReply);
    if (size_t openThink = cleaned.find("<think>"); openThink != std::string::npos) cleaned.erase(openThink);
    cleaned = trimAscii(cleaned);
    if (cleaned.empty()) return false;

    enum class Field { None, Lang, Topic, Glossary, Asr };
    Field cur = Field::None;
    std::string rawLang, rawTopic, rawGlossary, rawAsr;

    for (size_t pos = 0; pos < cleaned.size(); ) {
        size_t eol = cleaned.find('\n', pos);
        if (eol == std::string::npos) eol = cleaned.size();
        std::string line = trimAscii(cleaned.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty()) continue;

        while (!line.empty() && (line.front() == '-' || line.front() == '*' || line.front() == ' ')) {
            line.erase(line.begin());
        }
        std::string tagCheck;
        tagCheck.reserve(line.size());
        for (char c : line) {
            if (c != '*' && c != '`') tagCheck.push_back(c);
        }
        tagCheck = trimAscii(tagCheck);

        if (asciiStartsWithIgnoreCase(tagCheck, "LANG:"))          { cur = Field::Lang;     rawLang = trimAscii(tagCheck.substr(5)); }
        else if (asciiStartsWithIgnoreCase(tagCheck, "TOPIC:"))    { cur = Field::Topic;    rawTopic = trimAscii(tagCheck.substr(6)); }
        else if (asciiStartsWithIgnoreCase(tagCheck, "GLOSSARY:")) { cur = Field::Glossary; rawGlossary = trimAscii(tagCheck.substr(9)); }
        else if (asciiStartsWithIgnoreCase(tagCheck, "ASR:"))      { cur = Field::Asr;      rawAsr = trimAscii(tagCheck.substr(4)); }
        else if (cur == Field::Lang)     { if (!rawLang.empty()) rawLang += ", "; rawLang += tagCheck; }
        else if (cur == Field::Topic)    { if (!rawTopic.empty()) rawTopic.push_back(' '); rawTopic += tagCheck; }
        else if (cur == Field::Glossary) { if (!rawGlossary.empty()) rawGlossary += "; "; rawGlossary += tagCheck; }
        else if (cur == Field::Asr)      { if (!rawAsr.empty()) rawAsr += ", "; rawAsr += tagCheck; }
    }

    outCtx.languageCodes = parseSpeechLanguageCodes(rawLang);
    outCtx.topic = sanitizeTopicLine(std::move(rawTopic), kMaxTopicBytes);
    outCtx.glossary = packGlossaryEntries(parseGlossaryEntries(rawGlossary), kMaxGlossaryItems, kMaxGlossaryBytes);
    outCtx.asrHints = packAsrHintItems(parseAsrHintItems(rawAsr), kMaxAsrHintItems, kMaxAsrHintBytes);
    return !outCtx.topic.empty() || !outCtx.glossary.empty() || !outCtx.asrHints.empty() || !outCtx.languageCodes.empty();
}

CaptionSessionContext mergeCaptionContextTurn(const CaptionSessionContext& prevCtx,
                                              const CaptionSessionContext& incoming,
                                              bool /*hasScreenshot*/,
                                              bool windowSwitched) {
    if (prevCtx.empty() || windowSwitched || didTopicSwitchDomain(prevCtx.topic, incoming.topic)) {
        return incoming;
    }

    CaptionSessionContext merged;
    merged.topic = !incoming.topic.empty() ? incoming.topic : prevCtx.topic;
    merged.languageCodes = !incoming.languageCodes.empty() ? incoming.languageCodes : prevCtx.languageCodes;

    auto curG = parseGlossaryEntries(incoming.glossary);
    const auto oldG = parseGlossaryEntries(prevCtx.glossary);
    std::unordered_set<std::string> seenG;
    for (const auto& e : curG) seenG.insert(e.dedupKey);
    for (const auto& e : oldG) {
        if (seenG.insert(e.dedupKey).second) curG.push_back(e);
    }
    merged.glossary = packGlossaryEntries(curG, kMaxGlossaryItems, kMaxGlossaryBytes);

    auto curA = parseAsrHintItems(incoming.asrHints);
    const auto oldA = parseAsrHintItems(prevCtx.asrHints);
    std::unordered_set<std::string> seenA;
    for (const auto& t : curA) seenA.insert(normalizeTermDedupKey(t));
    for (const auto& t : oldA) {
        if (seenA.insert(normalizeTermDedupKey(t)).second) curA.push_back(t);
    }
    merged.asrHints = packAsrHintItems(curA, kMaxAsrHintItems, kMaxAsrHintBytes);
    return merged;
}

bool isCaptionIgnoredWindowContext(const ScreenContext& sc) {
    if (sc.empty() || sc.surfaceKind == "desktop" || sc.surfaceKind == "taskbar") return true;
    const std::string lowProc = toLowerAscii(trimAscii(sc.processName));
    const std::string lowTitle = toLowerAscii(trimAscii(sc.windowTitle));
    if (lowProc.find("hoverdict") != std::string::npos || lowTitle == "hoverdict") return true;
    if (lowProc == "explorer.exe" && (lowTitle.empty() || lowTitle == "windows desktop" || lowTitle == "program manager")) {
        return true;
    }
    // Transient OS monitoring, shell, and screenshot utilities are never the source of media audio.
    static constexpr const char* kIgnoredUtilityProcs[] = {
        "taskmgr.exe", "perfmon.exe", "resmon.exe", "procexp.exe", "procexp64.exe",
        "snippingtool.exe", "screenclippinghost.exe", "searchhost.exe", "searchapp.exe",
        "shellexperiencehost.exe", "startmenuexperiencehost.exe", "lockapp.exe", "textinputhost.exe",
        "activity monitor", "screenshot", "screencaptureui", "spotlight",
        "controlcenter", "control center", "notificationcenter",
        "dock", "windowmanager", "wallpaper", "systemuiserver", "window server"
    };
    for (const char* u : kIgnoredUtilityProcs) {
        if (lowProc == u) return true;
    }
    return lowProc.empty() && lowTitle.empty();
}

std::string formatCaptionWindowContextLine(const ScreenContext& screenCtx) {
    if (isCaptionIgnoredWindowContext(screenCtx)) return {};
    const std::string proc = sanitizeTopicLine(screenCtx.processName, 48);
    const std::string title = sanitizeTopicLine(stripBrowserChromeFromTitle(screenCtx.windowTitle), 140);
    if (proc.empty() && title.empty()) return {};
    if (!proc.empty() && !title.empty()) return "App: " + proc + " | Window Title: " + title;
    return !title.empty() ? ("Window Title: " + title) : ("App: " + proc);
}

bool hasCaptionWindowTopicSwitched(const ScreenContext& prevCtx, const ScreenContext& curCtx) {
    if (isCaptionIgnoredWindowContext(prevCtx) || isCaptionIgnoredWindowContext(curCtx)) return false;
    const std::string prevProc = toLowerAscii(trimAscii(prevCtx.processName));
    const std::string curProc = toLowerAscii(trimAscii(curCtx.processName));
    if (!prevProc.empty() && !curProc.empty() && prevProc != curProc) return true;

    const std::string prevClean = stripBrowserChromeFromTitle(prevCtx.windowTitle);
    const std::string curClean = stripBrowserChromeFromTitle(curCtx.windowTitle);
    const std::string prevKey = normalizeTermDedupKey(prevClean);
    const std::string curKey = normalizeTermDedupKey(curClean);
    if (prevKey.size() < 4 || curKey.size() < 4 || prevKey == curKey) return false;
    const size_t prefixCheck = std::min<size_t>({ 12, prevKey.size(), curKey.size() });
    if (prefixCheck >= 6 && prevKey.compare(0, prefixCheck, curKey, 0, prefixCheck) == 0) return false;
    return didTopicSwitchDomain(prevClean, curClean);
}

void buildCaptionContextReasonerPrompts(const std::string& targetLang,
                                        const CaptionSessionContext& existingCtx,
                                        const std::string& recentDialogueBlock,
                                        bool hasScreenshot,
                                        std::string& outSystemPrompt,
                                        std::string& outUserText,
                                        const std::string& windowContextLine) {
    const std::string dest = targetLang.empty() ? "Simplified Chinese" : targetLang;
    outSystemPrompt =
        "You maintain a compact live-caption context & glossary card that improves FUTURE real-time speech "
        "recognition (ASR) and translation into " + dest + ".\n"
        "Rules:\n"
        "- Focus STRICTLY on the primary video/game/stream/lecture/media being heard: identify the exact game/show/subject, "
        "speaker/character/player names, slides, code, chyrons, media title, and small on-screen chat/sidebar text. Ignore "
        "browser suffixes (\"- YouTube\", \"- Chrome\"), HoverDict overlays, and OS utilities. If <recent_speech> clearly "
        "continues <prior_context> while the foreground window is an unrelated app (notes, editor, chat, monitor), KEEP "
        "<prior_context>'s topic & glossary instead of replacing it with the unrelated foreground app.\n"
        "- Use the SPOKEN / ON-SCREEN LANGUAGE for glossary keys (e.g. Chinese or Korean terms when UI/chat/speech is in that language). "
        "Prioritize recurring proper nouns, character/speaker/brand/place names, acronyms, and true domain-specific jargon "
        "actually spoken in <recent_speech>, mapped to natural " + dest + " as `term=natural_" + dest + "`. "
        "Replace stale visual-only filler terms that do not appear in <recent_speech>, and STRICTLY SKIP ordinary everyday vocabulary "
        "(e.g. chance, humanity, happiness, sorrow, fate, live, natural, result, action, assumption, properties) — "
        "prefer returning `none` or 2-6 high-value terms over padding with generic dictionary words. Skip bare identity mappings (X=X) WITHOUT an ASR trap, and NEVER invent phonetic/translation parentheses like "
        "`word(音译)` or `word(ASR:word)`.\n"
        "- Audit <recent_speech> for genuine ASR phonetic homophone errors: add `(ASR:wrong_word)` ONLY when a DIFFERENT "
        "misheard word actually appeared in <recent_speech> and clearly matches a REAL verified term from this subject/screen "
        "(e.g. `Roadhog(ASR:road hug)=路霸`, or for same-language Chinese dictation: `大模型(ASR:大磨型)=大模型`). "
        "NEVER put the " + dest + " translation inside `(ASR:...)` (e.g. NEVER write `azteca(ASR:阿兹特克)=阿兹特克` or "
        "`Nüwa(ASR:女娲)=女娲`), and never invent fake names for garbled syllables — omit uncertain words.\n"
        "- Populate ASR ONLY with proper nouns, character/speaker/brand names, acronyms, and specialized domain terms "
        "in the EXACT language/script actually being SPOKEN in <recent_speech> (never dump translated target-language everyday words into ASR when audio is in another language).\n"
        "- Accumulate useful context across turns. If the media/speech clearly switched to a completely different video or "
        "topic, REPLACE the stale topic, glossary, and ASR hints cleanly.\n"
        "- Output STRICTLY these 3 compact plain-text lines (no Markdown, no commentary):\n"
        "TOPIC: <1 concise specific line with language(s), exact game/show/subject, and visible speaker/player>\n"
        "GLOSSARY: <up to 16 semicolon-separated domain/name mappings like term=natural_" + dest +
        " or term(ASR:different_misheard)=natural_" + dest + " (same-language homophone traps like correct(ASR:wrong)=correct allowed); or none>\n"
        "ASR: <up to 32 comma-separated proper nouns, names, domain jargon, phrases, or mixed-language terms in their spoken spelling/script; or none>";

    outUserText.clear();
    if (!windowContextLine.empty()) {
        outUserText += "<window_context>\n" + neutralizeCaptionPromptTags(windowContextLine) + "\n</window_context>\n";
    }
    if (!existingCtx.empty()) {
        outUserText += "<prior_context>\n";
        if (!existingCtx.topic.empty()) outUserText += "TOPIC: " + neutralizeCaptionPromptTags(existingCtx.topic) + "\n";
        if (!existingCtx.glossary.empty()) outUserText += "GLOSSARY: " + neutralizeCaptionPromptTags(existingCtx.glossary) + "\n";
        if (!existingCtx.asrHints.empty()) outUserText += "ASR: " + neutralizeCaptionPromptTags(existingCtx.asrHints) + "\n";
        outUserText += "</prior_context>\n";
    }
    if (!recentDialogueBlock.empty()) {
        outUserText += "<recent_speech>\n" + neutralizeCaptionPromptTags(recentDialogueBlock) + "\n</recent_speech>\n";
    }
    if (hasScreenshot && recentDialogueBlock.empty()) {
        outUserText += "Analyze the attached screenshot and <window_context> (title, speaker/player names, chat/HUD/slides) to initialize TOPIC, GLOSSARY, and ASR hints right away for upcoming live captions.";
    } else if (hasScreenshot) {
        outUserText += "Update the accumulated context, glossary, and ASR hints using the attached screenshot and raw ASR speech.";
    } else {
        outUserText += "Audit the raw ASR speech for domain jargon and phonetic homophone errors, and update TOPIC, GLOSSARY, and ASR hints.";
    }
}

} // namespace hoverdict
