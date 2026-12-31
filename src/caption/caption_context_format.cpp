#include "caption/caption_context.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_stream_align.h"
#include "common/json_lite.h"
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

bool isPlaceholderContextValue(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    return lo.empty() || lo == "none" || lo == "n/a" || lo == "na" || lo == "null" ||
           lo == "unknown" || lo == "-" || lo == "[]" || lo == "(none)" || lo == "none.";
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

std::string extractCanonicalLhsTerm(const std::string& lhs) {
    size_t parenPos = lhs.find('(');
    const size_t fullWidthParen = lhs.find("\xEF\xBC\x88"); // （
    if (fullWidthParen != std::string::npos && (parenPos == std::string::npos || fullWidthParen < parenPos)) {
        parenPos = fullWidthParen;
    }
    return (parenPos == std::string::npos) ? trimAscii(lhs) : trimAscii(lhs.substr(0, parenPos));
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
    const size_t fwOpen = rawLhs.find("\xEF\xBC\x88");
    if (fwOpen != std::string::npos && (openPos == std::string::npos || fwOpen < openPos)) {
        openPos = fwOpen;
        openLen = 3;
    }

    if (openPos == std::string::npos) {
        outCanonical = trimAscii(rawLhs);
        outKey = normalizeCaptionCompareKey(outCanonical);
        outCleanLhs = outCanonical;
        return !outCanonical.empty() && !outKey.empty();
    }

    size_t closePos = (openLen == 1)
        ? rawLhs.find(')', openPos + openLen)
        : rawLhs.find("\xEF\xBC\x89", openPos + openLen);
    if (closePos == std::string::npos && openLen != 1) closePos = rawLhs.find(')', openPos + openLen);
    if (closePos == std::string::npos) return false;

    outCanonical = trimAscii(rawLhs.substr(0, openPos));
    outKey = normalizeCaptionCompareKey(outCanonical);
    if (outCanonical.empty() || outKey.empty()) return false;

    const std::string inside = trimAscii(rawLhs.substr(openPos + openLen, closePos - (openPos + openLen)));
    size_t asrPrefixLen = 0;
    if (inside.size() >= 4 && asciiStartsWithIgnoreCase(inside, "asr:")) asrPrefixLen = 4;
    else if (inside.size() >= 6 && asciiStartsWithIgnoreCase(inside, "asr") &&
             inside.compare(3, 3, "\xEF\xBC\x9A") == 0) asrPrefixLen = 6;

    if (asrPrefixLen == 0) { outCleanLhs = outCanonical; return true; }

    std::string variantsRaw = trimAscii(inside.substr(asrPrefixLen));
    std::string normVars;
    normVars.reserve(variantsRaw.size());
    for (size_t i = 0; i < variantsRaw.size(); ) {
        if (variantsRaw[i] == ',' || variantsRaw[i] == '|') { normVars.push_back('/'); ++i; }
        else if (i + 3 <= variantsRaw.size() &&
                 (variantsRaw.compare(i, 3, "\xEF\xBC\x8C") == 0 || variantsRaw.compare(i, 3, "\xE3\x80\x81") == 0)) {
            normVars.push_back('/'); i += 3;
        } else { normVars.push_back(variantsRaw[i++]); }
    }

    const ScriptCounts cSc = countScriptsUtf8(outCanonical);
    const bool canonPureCjk = (cSc.cjk > 0 && cSc.cjk == cSc.total());
    std::vector<std::string> cleanVariants;
    std::unordered_set<std::string> seenVars;
    for (size_t vp = 0; vp < normVars.size(); ) {
        size_t vs = normVars.find('/', vp);
        if (vs == std::string::npos) vs = normVars.size();
        const std::string v = trimAscii(normVars.substr(vp, vs - vp));
        vp = vs + 1;
        if (v.empty() || isPlaceholderContextValue(v)) continue;
        const std::string vKey = normalizeCaptionCompareKey(v);
        if (vKey.empty() || vKey == outKey) continue;
        if (!rhsKey.empty() && vKey == rhsKey) continue;
        // Reject substring variants (`巴塞罗那(ASR:巴塞)`), which would duplicate already-correct text!
        if (outKey.find(vKey) != std::string::npos || (!rhsKey.empty() && rhsKey.find(vKey) != std::string::npos)) continue;
        if (!rhs.empty() && hasNonLatinTargetScriptConflict(outCanonical, rhs, v)) continue;
        const ScriptCounts vSc = countScriptsUtf8(v);
        if (canonPureCjk && vSc.cjk > 0 && vSc.cjk == vSc.total() && vSc.cjk != cSc.cjk) continue;
        if (seenVars.insert(vKey).second) cleanVariants.push_back(v);
    }

    if (cleanVariants.empty()) { outCleanLhs = outCanonical; return true; }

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
        size_t sep = raw.size();
        size_t sepLen = 0;
        int parenDepth = 0;
        for (size_t k = pos; k < raw.size(); ) {
            const char c = raw[k];
            if (c == '(' || c == '[') { ++parenDepth; ++k; continue; }
            if ((c == ')' || c == ']') && parenDepth > 0) { --parenDepth; ++k; continue; }
            if (parenDepth == 0) {
                if (c == ';' || c == ',' || c == '\n' || c == '\r') { sep = k; sepLen = 1; break; }
                if (k + 3 <= raw.size() && (raw.compare(k, 3, "\xEF\xBC\x9B") == 0 ||
                                            raw.compare(k, 3, "\xEF\xBC\x8C") == 0)) {
                    sep = k; sepLen = 3; break;
                }
            }
            ++k;
        }
        std::string item = cleanSingleLineFragment(raw.substr(pos, sep - pos));
        pos = (sep < raw.size()) ? (sep + sepLen) : raw.size();
        if (item.empty()) continue;

        const size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= item.size()) continue;
        const std::string lhs = trimAscii(item.substr(0, eq));
        const std::string rhs = trimAscii(item.substr(eq + 1));
        if (lhs.empty() || rhs.empty() || isPlaceholderContextValue(lhs) || isPlaceholderContextValue(rhs)) continue;

        const std::string rhsKey = normalizeCaptionCompareKey(rhs);
        if (rhsKey.empty()) continue;

        std::string canonical, key, cleanLhs;
        bool hasValidAsrTrap = false;
        if (!sanitizeGlossaryLhs(lhs, rhs, rhsKey, canonical, key, cleanLhs, hasValidAsrTrap)) continue;
        if (!hasValidAsrTrap && key == rhsKey) continue;
        const ScriptCounts lSc = countScriptsUtf8(canonical);
        const ScriptCounts rSc = countScriptsUtf8(rhs);
        if (!hasValidAsrTrap && ((lSc.hangul > 0 && rSc.hangul > 0 && rSc.cjk == 0 && rSc.latin == 0) ||
                                 (lSc.kana > 0 && rSc.kana > 0 && rSc.cjk == 0 && rSc.latin == 0))) {
            continue;
        }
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
        const std::string key = normalizeCaptionCompareKey(tok);
        if (!key.empty() && seen.insert(key).second) items.push_back(std::move(tok));
    }
    return items;
}

std::string packAsrHintItems(const std::vector<std::string>& items, size_t maxItems, size_t maxBytes) {
    return packDelimitedItems(items, maxItems, maxBytes, ", ",
                              [](const std::string& s) -> const std::string& { return s; });
}

// Extracts Latin/non-CJK words AND 2-char CJK/Kana/Hangul bigrams so single CJK particles
// never falsely suppress domain switches between unrelated CJK videos.
std::unordered_set<std::string> extractTopicDomainTokens(const std::string& topic) {
    std::unordered_set<std::string> toks;
    std::string curWord;
    std::vector<uint32_t> cjkRun;
    auto flushWord = [&]() {
        if (curWord.size() >= 3) toks.insert(curWord);
        curWord.clear();
    };
    auto flushCjk = [&]() {
        if (cjkRun.size() == 1u) {
            std::string s; encodeUtf8Codepoint(cjkRun[0], s); toks.insert(std::move(s));
        } else {
            for (size_t k = 0; k + 1u < cjkRun.size(); ++k) {
                std::string bg;
                encodeUtf8Codepoint(cjkRun[k], bg);
                encodeUtf8Codepoint(cjkRun[k + 1u], bg);
                toks.insert(std::move(bg));
            }
        }
        cjkRun.clear();
    };
    for (size_t i = 0; i < topic.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(topic, i);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
            flushWord();
            cjkRun.push_back(cp);
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            flushCjk();
            curWord.push_back(static_cast<char>(cp));
        } else if (cp >= 'A' && cp <= 'Z') {
            flushCjk();
            curWord.push_back(static_cast<char>(cp + 32));
        } else if (cp > 0x7Fu && isUnicodeLetterCp(cp)) {
            flushCjk();
            encodeUtf8Codepoint(toLowerCodepoint(cp), curWord);
        } else {
            flushWord();
            flushCjk();
        }
    }
    flushWord();
    flushCjk();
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

bool isTermReferencedInText(const std::string& canonicalTerm, const std::string& text) {
    if (canonicalTerm.empty() || text.empty()) return false;
    const ScriptCounts tSc = countScriptsUtf8(canonicalTerm);
    if (tSc.cjk > 0 || tSc.kana > 0) {
        const std::string nTerm = normalizeCaptionCompareKey(canonicalTerm);
        return !nTerm.empty() && normalizeCaptionCompareKey(text).find(nTerm) != std::string::npos;
    }
    auto tokenizeWords = [](const std::string& s) {
        std::vector<std::string> out;
        std::string cur;
        for (size_t i = 0; i < s.size(); ) {
            const uint32_t cp = decodeUtf8Codepoint(s, i);
            if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
                encodeUtf8Codepoint(toLowerCodepoint(cp), cur);
            } else if (!cur.empty()) {
                out.push_back(std::move(cur));
                cur.clear();
            }
        }
        if (!cur.empty()) out.push_back(std::move(cur));
        return out;
    };
    const auto needle = tokenizeWords(canonicalTerm);
    if (needle.empty()) return false;
    const auto hay = tokenizeWords(text);
    if (hay.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (size_t k = 0; k < needle.size(); ++k) {
            if (hay[i + k] != needle[k]) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

uint32_t classifyContextScriptFamily(const std::string& topic,
                                     const std::vector<std::string>& terms,
                                     const std::string& speechSample) {
    constexpr uint32_t kCjk = 1u << 0, kJa = 1u << 1, kKo = 1u << 2,
                       kCyr = 1u << 3, kAra = 1u << 4, kLat = 1u << 5;
    ScriptCounts sc = countScriptsUtf8(speechSample);
    if (speechSample.empty()) {
        for (const auto& t : terms) {
            const ScriptCounts ts = countScriptsUtf8(t);
            sc.latin += ts.latin; sc.cjk += ts.cjk; sc.kana += ts.kana;
            sc.hangul += ts.hangul; sc.cyrillic += ts.cyrillic; sc.arabic += ts.arabic;
        }
        if (sc.total() == 0) sc = countScriptsUtf8(topic);
    }
    uint32_t mask = 0;
    const int minNonLat = speechSample.empty() ? 1 : 6;
    if (sc.hangul >= minNonLat) mask |= kKo;
    if (sc.kana >= (speechSample.empty() ? 1 : 4)) mask |= kJa;
    if (sc.cyrillic >= minNonLat) mask |= kCyr;
    if (sc.arabic >= minNonLat) mask |= kAra;
    if (sc.cjk >= minNonLat && sc.kana == 0) mask |= kCjk;
    if (mask == 0 && sc.latin >= (speechSample.empty() ? 4 : 16)) mask |= kLat;
    return mask;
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
        "scene", "ctx", "draft", "text", "prev", "speech",
        "prior_context", "recent_speech", "window_context", "system"
    };
    for (size_t pos = 0; (pos = s.find('<', pos)) != std::string::npos; ) {
        const size_t gt = s.find('>', pos + 1);
        if (gt == std::string::npos || gt - pos > 40) { ++pos; continue; }
        size_t ns = pos + 1;
        while (ns < gt && (s[ns] == '/' || s[ns] == ' ')) ++ns;
        size_t ne = ns;
        while (ne < gt && s[ne] != ' ' && s[ne] != '/' && s[ne] != '\t') ++ne;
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

std::string CaptionSessionContext::formatForAsrPrompt(size_t maxItems, size_t maxBytes) const {
    std::vector<std::string> merged;
    std::unordered_set<std::string> seen;
    auto pushUnique = [&](const std::string& term) {
        const std::string key = normalizeCaptionCompareKey(term);
        if (!key.empty() && seen.insert(key).second) merged.push_back(term);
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
    if (merged.empty()) return {};
    return packAsrHintItems(merged, maxItems, maxBytes);
}

std::string CaptionSessionContext::formatForBailianAsrContext() const {
    const std::string cleanTopic = cleanSingleLineFragment(topic);
    const std::string terms = formatForAsrPrompt(24, 280);
    if (cleanTopic.empty() && terms.empty()) return {};
    std::string out;
    if (!cleanTopic.empty()) {
        out += "Topic: " + cleanTopic;
        if (out.back() != '.') out.push_back('.');
    }
    if (!terms.empty()) {
        if (!out.empty()) out.push_back(' ');
        out += "Terms: " + terms;
    }
    return trimAscii(truncateUtf8Bytes(out, 380));
}

CaptionFrameLumaSig computeFrameLumaSignature(const CapturedImage& img) {
    CaptionFrameLumaSig sig;
    if (!img.valid()) return sig;

    const int w = img.width, h = img.height;
    constexpr int kSubSamples = 8;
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
    sig.mostlyBlack = (blankDarkCells * 100u >= CaptionFrameLumaSig::kCellCount * 94u) && (activeContentCells < 2);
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

    std::string rawTopic, rawGlossary, rawAsr;
    // Support compact JSON (`{"topic","glossary","asr"}`) emitted by Helium Vision calls
    if (cleaned.front() == '{') {
        JsonValue obj;
        if (ai_detail::parseLlmJsonObject(cleaned, obj) && obj.isObject()) {
            rawTopic = obj.has("topic") ? obj.get("topic").asString() : obj.get("t").asString();
            rawGlossary = obj.has("glossary") ? obj.get("glossary").asString() : obj.get("g").asString();
            rawAsr = obj.has("asr") ? obj.get("asr").asString() : obj.get("a").asString();
            outCtx.topic = sanitizeTopicLine(std::move(rawTopic), kMaxTopicBytes);
            outCtx.glossary = packGlossaryEntries(parseGlossaryEntries(rawGlossary), kMaxGlossaryItems, kMaxGlossaryBytes);
            outCtx.asrHints = packAsrHintItems(parseAsrHintItems(rawAsr), kMaxAsrHintItems, kMaxAsrHintBytes);
            return !outCtx.topic.empty() || !outCtx.glossary.empty() || !outCtx.asrHints.empty();
        }
    }

    enum class Field { None, Topic, Glossary, Asr };
    Field cur = Field::None;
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
        for (char c : line) if (c != '*' && c != '`') tagCheck.push_back(c);
        tagCheck = trimAscii(tagCheck);

        if (asciiStartsWithIgnoreCase(tagCheck, "TOPIC:"))         { cur = Field::Topic;    rawTopic = trimAscii(tagCheck.substr(6)); }
        else if (asciiStartsWithIgnoreCase(tagCheck, "GLOSSARY:")) { cur = Field::Glossary; rawGlossary = trimAscii(tagCheck.substr(9)); }
        else if (asciiStartsWithIgnoreCase(tagCheck, "ASR:"))      { cur = Field::Asr;      rawAsr = trimAscii(tagCheck.substr(4)); }
        else if (cur == Field::Topic)    { if (!rawTopic.empty()) rawTopic.push_back(' '); rawTopic += tagCheck; }
        else if (cur == Field::Glossary) { if (!rawGlossary.empty()) rawGlossary += "; "; rawGlossary += tagCheck; }
        else if (cur == Field::Asr)      { if (!rawAsr.empty()) rawAsr += ", "; rawAsr += tagCheck; }
    }

    outCtx.topic = sanitizeTopicLine(std::move(rawTopic), kMaxTopicBytes);
    outCtx.glossary = packGlossaryEntries(parseGlossaryEntries(rawGlossary), kMaxGlossaryItems, kMaxGlossaryBytes);
    outCtx.asrHints = packAsrHintItems(parseAsrHintItems(rawAsr), kMaxAsrHintItems, kMaxAsrHintBytes);
    return !outCtx.topic.empty() || !outCtx.glossary.empty() || !outCtx.asrHints.empty();
}

CaptionSessionContext mergeCaptionContextTurn(const CaptionSessionContext& prevCtx,
                                              const CaptionSessionContext& incoming,
                                              bool /*hasScreenshot*/,
                                              bool windowSwitched,
                                              const std::string& recentDialogue) {
    if (prevCtx.empty()) return incoming;

    auto curG = parseGlossaryEntries(incoming.glossary);
    const auto oldG = parseGlossaryEntries(prevCtx.glossary);
    auto curA = parseAsrHintItems(incoming.asrHints);
    const auto oldA = parseAsrHintItems(prevCtx.asrHints);

    std::unordered_set<std::string> oldGKeys, oldAKeys;
    std::vector<std::string> oldTerms, newTerms;
    for (const auto& e : oldG) { oldGKeys.insert(e.dedupKey); oldTerms.push_back(e.canonical); }
    for (const auto& t : oldA) { oldAKeys.insert(normalizeCaptionCompareKey(t)); oldTerms.push_back(t); }
    for (const auto& e : curG) if (oldGKeys.find(e.dedupKey) == oldGKeys.end()) newTerms.push_back(e.canonical);
    for (const auto& t : curA) if (oldAKeys.find(normalizeCaptionCompareKey(t)) == oldAKeys.end()) newTerms.push_back(t);

    const bool domainSwitched = windowSwitched || didTopicSwitchDomain(prevCtx.topic, incoming.topic);
    bool scriptShifted = false;
    if (!domainSwitched) {
        const uint32_t prevMask = classifyContextScriptFamily(prevCtx.topic, oldTerms, {});
        const uint32_t speechMask = (!recentDialogue.empty() && countScriptsUtf8(recentDialogue).total() >= 12)
            ? classifyContextScriptFamily({}, {}, recentDialogue) : 0u;
        const uint32_t incMask = classifyContextScriptFamily(incoming.topic, newTerms, {});
        if (prevMask != 0 && speechMask != 0 && (prevMask & speechMask) == 0 &&
            (incMask == 0 || (prevMask & incMask) == 0)) {
            scriptShifted = true;
        }
    }

    if (domainSwitched || scriptShifted) {
        CaptionSessionContext reset = incoming;
        if (!recentDialogue.empty() || scriptShifted) {
            curG.erase(std::remove_if(curG.begin(), curG.end(), [&](const GlossaryEntry& e) {
                return oldGKeys.find(e.dedupKey) != oldGKeys.end() &&
                       !isTermReferencedInText(e.canonical, recentDialogue) &&
                       !isTermReferencedInText(e.canonical, incoming.topic);
            }), curG.end());
            curA.erase(std::remove_if(curA.begin(), curA.end(), [&](const std::string& t) {
                return oldAKeys.find(normalizeCaptionCompareKey(t)) != oldAKeys.end() &&
                       !isTermReferencedInText(t, recentDialogue) &&
                       !isTermReferencedInText(t, incoming.topic);
            }), curA.end());
            reset.glossary = packGlossaryEntries(curG, kMaxGlossaryItems, kMaxGlossaryBytes);
            reset.asrHints = packAsrHintItems(curA, kMaxAsrHintItems, kMaxAsrHintBytes);
        }
        return reset;
    }

    CaptionSessionContext merged;
    merged.topic = !incoming.topic.empty() ? incoming.topic : prevCtx.topic;
    merged.speechGrounded = incoming.speechGrounded || prevCtx.speechGrounded;

    std::unordered_set<std::string> seenG;
    for (const auto& e : curG) seenG.insert(e.dedupKey);
    for (const auto& e : oldG) {
        if (seenG.insert(e.dedupKey).second) curG.push_back(e);
    }
    merged.glossary = packGlossaryEntries(curG, kMaxGlossaryItems, kMaxGlossaryBytes);

    std::unordered_set<std::string> seenA;
    for (const auto& t : curA) seenA.insert(normalizeCaptionCompareKey(t));
    for (const auto& t : oldA) {
        if (seenA.insert(normalizeCaptionCompareKey(t)).second) curA.push_back(t);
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
    const std::string prevKey = normalizeCaptionCompareKey(prevClean);
    const std::string curKey = normalizeCaptionCompareKey(curClean);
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
                                        const std::string& windowContextLine,
                                        bool jsonOutput) {
    const std::string dest = targetLang.empty() ? "Simplified Chinese" : targetLang;
    outSystemPrompt =
        "Maintain a compact live-caption context & glossary card for FUTURE ASR and translation into " + dest + ".\n"
        "- Focus ONLY on the active media/video/game/lecture being heard (title, speaker/player/character names, slides, in-play roster/chat); ignore browser chrome, static UI menu/navigation buttons, social-feed/trending/recommended sidebars, ads, filenames, unspoken catalog/product codes (e.g. `ABC-123`), HoverDict, and unrelated foreground apps when <recent_speech> continues <prior_context>. Replace cleanly if the video/topic switched.\n"
        "- Glossary: SPOKEN proper nouns, character/hero/player/speaker/brand names, shortened domain/esports/technical nicknames & callouts, and acronyms written in the EXACT language & script spoken aloud in the media (e.g. native Hangul/Kana/Hanzi/Cyrillic when non-English is spoken — never normalize non-English spoken terms to English official/wiki names unless spoken in English) mapped strictly as `spoken_term=natural_" + dest + "` (never emit `(ASR:...)` parentheticals, static UI buttons, everyday words, unspoken codes, or X=X).\n"
        "- ASR: ONLY proper nouns, character/player/ability names, shortened nicknames, and domain callouts likely to be SPOKEN aloud in the media, written in their exact spoken language & script (never unspoken IDs, menu buttons, or sidebar UI labels).\n";
    if (jsonOutput) {
        outSystemPrompt +=
            "Output ONLY compact JSON: {\"topic\":\"<1 concise line with language(s), subject, speaker>\",\"glossary\":\"<up to 16 semicolon-separated mappings or empty>\",\"asr\":\"<up to 32 comma-separated spoken terms or empty>\"}";
    } else {
        outSystemPrompt +=
            "Output STRICTLY 3 plain-text lines (no Markdown):\n"
            "TOPIC: <1 concise line with language(s), subject, speaker>\n"
            "GLOSSARY: <up to 16 semicolon-separated mappings; or none>\n"
            "ASR: <up to 32 comma-separated spoken terms; or none>";
    }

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
        outUserText += "Initialize topic, glossary, and ASR hints from the screenshot and <window_context>.";
    } else if (hasScreenshot) {
        outUserText += "Update topic, glossary, and ASR hints from the screenshot and raw ASR speech.";
    } else {
        outUserText += "Update topic, glossary, and ASR hints from <recent_speech>.";
    }
}

} // namespace hoverdict
