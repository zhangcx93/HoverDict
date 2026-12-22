#include "ai/ai_internal.h"
#include "audio/tts_lang.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

#include <unordered_set>

namespace hoverdict {

namespace {

bool tryParseSingleBracketHighlight(const std::string& raw, HighlightedText& outHl, std::string* outInner = nullptr) {
    if (raw.find("[[") != std::string::npos || raw.find("<<") != std::string::npos ||
        raw.find("**") != std::string::npos) {
        return false;
    }
    const size_t lb = raw.find('[');
    if (lb == std::string::npos || raw.find('[', lb + 1) != std::string::npos) return false;
    const size_t rb = raw.find(']', lb + 1);
    if (rb == std::string::npos || raw.find(']', rb + 1) != std::string::npos) return false;

    std::string inner = trimAscii(raw.substr(lb + 1, rb - lb - 1));
    if (inner.empty() || inner.size() > 36) return false;
    bool hasLetter = false, allDigits = true;
    for (size_t p = 0; p < inner.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(inner, p);
        if (isUnicodeLetterCp(cp) || isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) hasLetter = true;
        if (!(cp >= '0' && cp <= '9')) allDigits = false;
    }
    if (!hasLetter || allDigits) return false;

    std::string prefix = raw.substr(0, lb);
    std::string suffix = raw.substr(rb + 1);
    // Collapse artificial single ASCII space injected around `[word]` between two unspaced characters
    if (!prefix.empty() && prefix.back() == ' ' && !inner.empty()) {
        size_t pPrev = prefix.size() - 1;
        if (pPrev > 0) {
            size_t t = pPrev - 1;
            while (t > 0 && (static_cast<unsigned char>(prefix[t]) & 0xC0) == 0x80) --t;
            uint32_t pCp = decodeUtf8Codepoint(prefix, t);
            size_t ti = 0;
            uint32_t iCp = decodeUtf8Codepoint(inner, ti);
            if (isUnspacedScriptCp(pCp) && isUnspacedScriptCp(iCp)) {
                prefix.pop_back();
            }
        }
    }
    if (!suffix.empty() && suffix.front() == ' ' && suffix.size() > 1 && !inner.empty()) {
        size_t ti = inner.size() - 1;
        while (ti > 0 && (static_cast<unsigned char>(inner[ti]) & 0xC0) == 0x80) --ti;
        uint32_t iCp = decodeUtf8Codepoint(inner, ti);
        size_t ts = 1;
        uint32_t sCp = decodeUtf8Codepoint(suffix, ts);
        if (isUnspacedScriptCp(iCp) && isUnspacedScriptCp(sCp)) {
            suffix.erase(0, 1);
        }
    }

    outHl.text = prefix + inner + suffix;
    outHl.highlights = { { prefix.size(), inner.size() } };
    if (outInner) *outInner = std::move(inner);
    return true;
}

bool hasNonAsciiLatinDiacritic(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if ((cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x1E00 && cp <= 0x1EFF)) return true;
    }
    return false;
}

bool containsEnoughEnglishFunctionWords(const std::string& s) {
    static const std::unordered_set<std::string> kEnStop = {
        "the", "and", "of", "to", "in", "is", "are", "was", "were", "that", "with", "for", "from", "have",
        "has", "had", "this", "not", "they", "which", "their", "would", "about", "been", "into", "there",
        "after", "also", "being", "through", "between", "while", "should", "could", "without", "where",
        "when", "because", "before", "under", "across"
    };
    std::string low = toLowerAscii(s), tok;
    std::unordered_set<std::string> seen;
    for (size_t i = 0; i <= low.size(); ++i) {
        char c = (i < low.size()) ? low[i] : ' ';
        if (c >= 'a' && c <= 'z') tok.push_back(c);
        else if (!tok.empty()) { if (kEnStop.find(tok) != kEnStop.end()) seen.insert(tok); tok.clear(); }
    }
    return seen.size() >= 2;
}

bool isSameScriptNearEcho(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    const std::string la = toLowerUtf8(trimAscii(a), hasTurkishSpecificChars(a));
    const std::string lb = toLowerUtf8(trimAscii(b), hasTurkishSpecificChars(b));
    if (la == lb) return true;

    auto extractTokens = [](const std::string& s) {
        std::unordered_set<std::string> toks;
        std::string cur;
        for (size_t pos = 0; pos < s.size(); ) {
            const size_t b0 = pos;
            const uint32_t cp = decodeUtf8Codepoint(s, pos);
            if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
                if (!cur.empty()) { toks.insert(cur); cur.clear(); }
                toks.insert(s.substr(b0, pos - b0));
            } else if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
                cur.append(s, b0, pos - b0);
            } else if (!cur.empty()) {
                toks.insert(cur);
                cur.clear();
            }
        }
        if (!cur.empty()) toks.insert(cur);
        return toks;
    };
    auto ta = extractTokens(la);
    auto tb = extractTokens(lb);
    if (ta.empty() || tb.empty()) return false;
    size_t inter = 0;
    for (const auto& t : ta) if (tb.find(t) != tb.end()) ++inter;
    const size_t uni = ta.size() + tb.size() - inter;
    return uni > 0 && (inter * 100 >= uni * 72);
}

enum class TargetScript : uint8_t { Other, Zh, Ja, Ko, Cyr, Ar, He, Hi, Th, El };

TargetScript resolveTargetScript(const std::string& targetLang) {
    if (isChineseTargetLanguage(targetLang)) return TargetScript::Zh;
    const std::string low = toLowerAscii(targetLang);
    if (low.find("japanese") != std::string::npos || low == "ja" || low.rfind("ja-", 0) == 0) return TargetScript::Ja;
    if (low.find("korean") != std::string::npos || low == "ko" || low.rfind("ko-", 0) == 0) return TargetScript::Ko;
    if (low.find("russian") != std::string::npos || low.find("ukrainian") != std::string::npos ||
        low.find("bulgarian") != std::string::npos || low.find("serbian") != std::string::npos ||
        low == "ru" || low == "uk") return TargetScript::Cyr;
    if (low.find("arabic") != std::string::npos || low.find("persian") != std::string::npos ||
        low.find("urdu") != std::string::npos || low == "ar") return TargetScript::Ar;
    if (low.find("hebrew") != std::string::npos || low == "he") return TargetScript::He;
    if (low.find("hindi") != std::string::npos || low == "hi") return TargetScript::Hi;
    if (low.find("thai") != std::string::npos || low == "th") return TargetScript::Th;
    if (low.find("greek") != std::string::npos || low == "el") return TargetScript::El;
    return TargetScript::Other;
}

int countTargetScriptChars(const ScriptCounts& sc, TargetScript ts) {
    switch (ts) {
        case TargetScript::Zh:  return sc.cjk;
        case TargetScript::Ja:  return sc.cjk + sc.kana;
        case TargetScript::Ko:  return sc.hangul;
        case TargetScript::Cyr: return sc.cyrillic;
        case TargetScript::Ar:  return sc.arabic;
        case TargetScript::He:  return sc.hebrew;
        case TargetScript::Hi:  return sc.indic;
        case TargetScript::Th:  return sc.unspacedBrahmic;
        case TargetScript::El:  return sc.greek;
        case TargetScript::Other: return 0;
    }
    return 0;
}

bool matchInlineEnclosureCloseCp(uint32_t openCp, uint32_t& outCloseCp) {
    switch (openCp) {
        case '(':    outCloseCp = ')';    return true;
        case '[':    outCloseCp = ']';    return true;
        case '`':    outCloseCp = '`';    return true;
        case '"':    outCloseCp = '"';    return true;
        case 0xFF08: outCloseCp = 0xFF09; return true; // （ ）
        case 0x3010: outCloseCp = 0x3011; return true; // 【 】
        case 0x201C: outCloseCp = 0x201D; return true; // “ ”
        case 0x300C: outCloseCp = 0x300D; return true; // 「 」
        case 0x300E: outCloseCp = 0x300F; return true; // 『 』
        case 0x00AB: outCloseCp = 0x00BB; return true; // « »
        default: return false;
    }
}

// Strips interior parenthetical, quoted, or backticked verbatim spans (e.g. `(xióng māo mèi, ...)`,
// `"la vie en rose"`, `` `npm install` ``) while keeping whole-sentence outer quotes intact.
std::string stripInteriorVerbatimSpans(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t pos = 0; pos < s.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        uint32_t closeCp = 0;
        if (matchInlineEnclosureCloseCp(cp, closeCp)) {
            int depth = 1;
            size_t scan = pos;
            size_t closeEnd = std::string::npos;
            while (scan < s.size()) {
                const uint32_t c = decodeUtf8Codepoint(s, scan);
                if (closeCp != cp && c == cp) {
                    ++depth;
                } else if (c == closeCp && --depth == 0) {
                    closeEnd = scan;
                    break;
                }
            }
            const bool wrapsWholeSentence = (b0 == 0 && closeEnd != std::string::npos && closeEnd + 4 >= s.size());
            if (closeEnd != std::string::npos && !wrapsWholeSentence) {
                out.push_back(' ');
                pos = closeEnd;
                continue;
            }
        }
        out.append(s, b0, pos - b0);
    }
    return out;
}

} // namespace

bool sentenceMatchesTargetLanguage(const std::string& sentence,
                                   const std::string& targetLang,
                                   const std::string& translation) {
    if (sentence.empty() || targetLang.empty()) return false;
    const std::string low = toLowerAscii(targetLang);
    const ScriptCounts sc = countScriptsUtf8(sentence);
    const int total = sc.total();
    if (total <= 0) return false;

    const TargetScript ts = resolveTargetScript(targetLang);
    switch (ts) {
        case TargetScript::Zh:  return (sc.cjk >= 3 && sc.kana == 0 && sc.hangul == 0 && sc.cjk * 3 >= (total - sc.cjk));
        case TargetScript::Ja:  return (sc.kana >= 2 && (sc.kana + sc.cjk) * 3 >= (total - (sc.kana + sc.cjk)));
        case TargetScript::Ko:  return (sc.hangul >= 2 && (sc.hangul + sc.cjk) * 3 >= (total - (sc.hangul + sc.cjk)));
        case TargetScript::Cyr: return (sc.cyrillic >= 3 && sc.cyrillic * 2 >= total);
        case TargetScript::Ar:  return (sc.arabic >= 3 && sc.arabic * 2 >= total);
        case TargetScript::He:  return (sc.hebrew >= 3 && sc.hebrew * 2 >= total);
        case TargetScript::Hi:  return (sc.indic >= 3 && sc.indic * 2 >= total);
        case TargetScript::Th:  return (sc.unspacedBrahmic >= 4 && sc.unspacedBrahmic * 2 >= total);
        case TargetScript::El:  return (sc.greek >= 3 && sc.greek * 2 >= total);
        case TargetScript::Other: break;
    }

    if (low.find("turkish") != std::string::npos) {
        return (sc.latin * 2 >= total && hasTurkishSpecificChars(sentence));
    }
    if (low.find("english") != std::string::npos) {
        if (sc.latin * 5 >= total * 4 && !hasTurkishSpecificChars(sentence) &&
            !hasNonAsciiLatinDiacritic(sentence) && containsEnoughEnglishFunctionWords(sentence)) {
            return true;
        }
        return (!translation.empty() && sc.latin * 5 >= total * 4 &&
                !hasNonAsciiLatinDiacritic(sentence) && isSameScriptNearEcho(sentence, translation));
    }
    return (!translation.empty() && sc.latin * 2 >= total && isSameScriptNearEcho(sentence, translation));
}

bool translationHasUntranslatedSourceLeak(const std::string& sourcePlain,
                                          const std::string& translationPlain,
                                          const std::string& targetLang) {
    const std::string src = trimAscii(sourcePlain);
    const std::string tr = trimAscii(translationPlain);
    if (src.empty() || tr.empty() || targetLang.empty()) return false;
    if (sentenceMatchesTargetLanguage(src, targetLang)) return false;
    if (tr == src || isSameScriptNearEcho(src, tr)) return true;

    const std::string low = toLowerAscii(targetLang);
    const TargetScript ts = resolveTargetScript(targetLang);
    const ScriptCounts srcSc = countScriptsUtf8(src);
    const ScriptCounts trSc = countScriptsUtf8(tr);
    int trHiragana = 0;
    for (size_t pos = 0; pos < tr.size(); ) {
        if (isHiraganaCp(decodeUtf8Codepoint(tr, pos))) ++trHiragana;
    }

    // 1) Leaked non-target scripts from source (including half-translated code-switched outputs)
    if (ts != TargetScript::Ja && (srcSc.kana + srcSc.cjk) > 0 && (trHiragana >= 1 || trSc.kana >= 2)) return true;
    if (ts != TargetScript::Ko && ((srcSc.hangul > 0 && trSc.hangul >= 1) || trSc.hangul >= 2)) return true;
    if (ts != TargetScript::Cyr && srcSc.cyrillic > 0 && trSc.cyrillic >= 2) return true;
    if (ts != TargetScript::Ar && srcSc.arabic > 0 && trSc.arabic >= 2) return true;
    if (ts != TargetScript::He && srcSc.hebrew > 0 && trSc.hebrew >= 2) return true;
    if (ts != TargetScript::Hi && srcSc.indic > 0 && trSc.indic >= 2) return true;
    if (ts != TargetScript::Th && srcSc.unspacedBrahmic > 0 && trSc.unspacedBrahmic >= 2) return true;
    if (ts != TargetScript::El && srcSc.greek >= 3 && trSc.greek >= 3) return true;
    if (ts != TargetScript::Zh && ts != TargetScript::Ja && (srcSc.cjk + srcSc.kana) > 0 && trSc.cjk >= 2) return true;

    // 2) Zero target-script characters on non-Latin target languages
    const int tgtChars = countTargetScriptChars(trSc, ts);
    if (ts != TargetScript::Other && tgtChars == 0 && trSc.total() >= 3) return true;

    // 3) Code-switched Latin prose leaked into non-Latin or cross-language translations
    //    (evaluated after stripping interior parenthetical/quoted/code spans that translations preserve verbatim)
    auto collectPureLowerSeq = [](const std::string& s) {
        std::vector<std::string> seq;
        for (size_t i = 0; i < s.size(); ) {
            size_t b0 = i;
            uint32_t cp = decodeUtf8Codepoint(s, i);
            if (!isLatinLetterCp(cp)) continue;
            bool pureLower = !isUnicodeUpperCp(cp);
            size_t count = 1;
            while (i < s.size()) {
                size_t next = i;
                uint32_t ncp = decodeUtf8Codepoint(s, next);
                if (isLatinLetterCp(ncp)) {
                    if (isUnicodeUpperCp(ncp)) pureLower = false;
                    ++count;
                    i = next;
                } else if ((ncp >= '0' && ncp <= '9') || ncp == '_' || ncp == '-' || ncp == '.') {
                    pureLower = false;
                    i = next;
                } else {
                    break;
                }
            }
            if (pureLower && count >= 2) seq.push_back(s.substr(b0, i - b0));
        }
        return seq;
    };

    const std::string srcUnq = stripInteriorVerbatimSpans(src);
    const std::string trUnq = stripInteriorVerbatimSpans(tr);
    const ScriptCounts srcUnqSc = countScriptsUtf8(srcUnq);
    const ScriptCounts trUnqSc = countScriptsUtf8(trUnq);

    if (ts != TargetScript::Other && ts != TargetScript::El && srcUnqSc.latin >= 4 && trUnqSc.latin >= 4) {
        if (trUnqSc.latin >= 8 && containsEnoughEnglishFunctionWords(trUnq) && trUnqSc.latin > tgtChars * 2) {
            return true;
        }

        // Script-neutral prose dominance across ALL writing systems (Cyrillic, Arabic, Thai, Indic, CJK, Kana, Hangul, etc.)
        const bool srcIsLatinProse = (srcUnqSc.latin >= 6 && srcUnqSc.latin * 4 >= srcUnqSc.total() * 3);
        const auto srcSeq = collectPureLowerSeq(srcUnq);
        const auto trSeq = collectPureLowerSeq(trUnq);
        std::unordered_set<std::string> srcLower3;
        for (const auto& w : srcSeq) {
            if (countUtf8Codepoints(w) >= 3) srcLower3.insert(w);
        }
        size_t leakedLower = 0;
        for (const auto& w : trSeq) {
            if (srcLower3.find(w) != srcLower3.end()) ++leakedLower;
        }
        if (leakedLower >= 3 && trUnqSc.latin > tgtChars * 2) return true;

        auto hasSharedTokenRun = [&](size_t runLen) -> bool {
            if (trSeq.size() < runLen || srcSeq.size() < runLen) return false;
            for (size_t ti = 0; ti + runLen <= trSeq.size(); ++ti) {
                bool anySubstantive = false;
                for (size_t k = 0; k < runLen; ++k) {
                    if (countUtf8Codepoints(trSeq[ti + k]) >= 3) { anySubstantive = true; break; }
                }
                if (!anySubstantive) continue;
                for (size_t si = 0; si + runLen <= srcSeq.size(); ++si) {
                    bool match = true;
                    for (size_t k = 0; k < runLen; ++k) {
                        if (trSeq[ti + k] != srcSeq[si + k]) { match = false; break; }
                    }
                    if (match) return true;
                }
            }
            return false;
        };
        if (srcIsLatinProse) {
            if (hasSharedTokenRun(3) || (trUnqSc.latin > tgtChars * 2 && hasSharedTokenRun(2))) return true;
        } else if (trUnqSc.latin > tgtChars * 2 && hasSharedTokenRun(4)) {
            return true;
        }
    }

    const bool tgtIsEn = (low.find("english") != std::string::npos || low == "en" || low.rfind("en-", 0) == 0);
    if (tgtIsEn && srcUnqSc.latin >= 6 && trUnqSc.latin >= 6) {
        const auto srcSeq = collectPureLowerSeq(srcUnq);
        const auto trSeq = collectPureLowerSeq(trUnq);
        std::unordered_set<std::string> srcSet(srcSeq.begin(), srcSeq.end());
        size_t leakedDiacriticWords = 0;
        size_t leakedLongWords = 0;
        for (const auto& w : trSeq) {
            if (srcSet.find(w) == srcSet.end()) continue;
            if (hasNonAsciiLatinDiacritic(w)) ++leakedDiacriticWords;
            if (countUtf8Codepoints(w) >= 4) ++leakedLongWords;
        }
        if (leakedDiacriticWords >= 2 || (leakedDiacriticWords >= 1 && leakedLongWords >= 2)) return true;
        if (!containsEnoughEnglishFunctionWords(srcUnq) && trSeq.size() >= 4 &&
            leakedLongWords >= 3 && leakedLongWords * 100 >= trSeq.size() * 45) {
            return true;
        }
    }
    return false;
}

namespace ai_detail {

bool isTranslationRawSourceEcho(const std::string& sourcePlain,
                                const std::string& translationPlain,
                                const std::string& targetLang) {
    const std::string src = trimAscii(sourcePlain);
    const std::string tr = trimAscii(translationPlain);
    if (tr.empty()) return true;
    if (!src.empty() && (tr == src || isSameScriptNearEcho(src, tr))) return true;
    const TargetScript ts = resolveTargetScript(targetLang);
    if (ts != TargetScript::Other && countTargetScriptChars(countScriptsUtf8(tr), ts) == 0) return true;
    return false;
}

bool textLeaksSourceScriptInsteadOfTarget(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    const TargetScript ts = resolveTargetScript(targetLang);
    if (trimmed.empty() || ts == TargetScript::Other) return false;
    // Skip leading ASCII POS prefixes (e.g. "n. ", "adj. ", "v./n. ") before checking script purity.
    size_t bodyStart = 0;
    while (bodyStart < trimmed.size()) {
        size_t dot = trimmed.find('.', bodyStart);
        if (dot == std::string::npos || dot > bodyStart + 6) break;
        bool posLike = (dot > bodyStart);
        for (size_t k = bodyStart; k < dot; ++k) {
            unsigned char c = static_cast<unsigned char>(trimmed[k]);
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '/')) { posLike = false; break; }
        }
        if (!posLike) break;
        bodyStart = dot + 1;
        while (bodyStart < trimmed.size() && (trimmed[bodyStart] == ' ' || trimmed[bodyStart] == '/')) ++bodyStart;
    }
    const ScriptCounts sc = countScriptsUtf8(trimmed.substr(bodyStart));
    if (sc.total() < 2 || countTargetScriptChars(sc, ts) > 0) return false;
    return (ts == TargetScript::Zh) ? ((sc.total() - sc.latin) >= 2 || sc.latin >= 4) : (sc.total() >= 3);
}

std::string stripThinkBlocks(std::string s) {
    while (true) {
        size_t t0 = s.find("<think>");
        if (t0 == std::string::npos) break;
        size_t t1 = s.find("</think>", t0);
        if (t1 == std::string::npos) { s.erase(t0); break; }
        s.erase(t0, (t1 + 8) - t0);
    }
    return trimAscii(s);
}

double computeOcrWordRelPos(const OcrHit& hit) {
    if (hit.sentence.empty() || hit.wordOffsetInSentence == std::string::npos ||
        hit.wordOffsetInSentence >= hit.sentence.size()) {
        return -1.0;
    }
    return (static_cast<double>(hit.wordOffsetInSentence) + hit.wordLenInSentence * 0.5) /
           static_cast<double>(hit.sentence.size());
}

double computeHighlightRelPos(const HighlightedText& sent, double fallbackRelPos) {
    if (sent.text.empty() || sent.highlights.empty()) return fallbackRelPos;
    const auto& sp = sent.highlights[0];
    return (static_cast<double>(sp.start) + sp.length * 0.5) / static_cast<double>(sent.text.size());
}

std::vector<std::pair<std::string, std::string>> parseRawAlignmentPairs(const JsonValue& arrVal) {
    std::vector<std::pair<std::string, std::string>> pairs;
    if (!arrVal.isArray()) return pairs;
    const auto& arr = arrVal.asArray();
    pairs.reserve(arr.size());
    for (const auto& item : arr) {
        std::string sVal, tVal;
        if (item.isObject()) {
            if (item.get("s").isString()) sVal = item.get("s").asString();
            else if (item.get("src").isString()) sVal = item.get("src").asString();
            else if (item.get("source").isString()) sVal = item.get("source").asString();
            if (item.get("t").isString()) tVal = item.get("t").asString();
            else if (item.get("tgt").isString()) tVal = item.get("tgt").asString();
            else if (item.get("target").isString()) tVal = item.get("target").asString();
        } else if (item.isArray() && item.asArray().size() >= 2 &&
                   item.asArray()[0].isString() && item.asArray()[1].isString()) {
            sVal = item.asArray()[0].asString();
            tVal = item.asArray()[1].asString();
        }
        if (!sVal.empty() && !tVal.empty()) pairs.emplace_back(std::move(sVal), std::move(tVal));
    }
    return pairs;
}

std::string sanitizeAiDictDef(const std::string& rawDef) {
    if (rawDef.empty()) return {};
    std::string s;
    s.reserve(rawDef.size());
    for (size_t i = 0; i < rawDef.size(); ++i) {
        if (rawDef[i] == '\\' && i + 1 < rawDef.size() && rawDef[i + 1] == 'n') {
            s.push_back('\n');
            ++i;
        } else if (rawDef[i] == '\r') {
            if (i + 1 < rawDef.size() && rawDef[i + 1] == '\n') ++i;
            s.push_back('\n');
        } else {
            s.push_back(rawDef[i]);
        }
    }
    s = trimAscii(s);
    std::string low = toLowerAscii(s);
    if (s.empty() || low == "n/a" || low == "none" || low == "null" || low == "-") return {};

    // Keep at most 3 concise non-empty lines and cap total length to keep card clean
    std::string out;
    int lines = 0;
    size_t start = 0;
    while (start < s.size() && lines < 3) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) nl = s.size();
        std::string line = trimAscii(s.substr(start, nl - start));
        start = nl + 1;
        if (line.empty()) continue;
        line = convertInlineBracketedPinyin(line);
        // Normalize uppercase ASCII POS prefix (e.g. "N. 医生" -> "n. 医生", "Adj. ..." -> "adj. ...")
        {
            size_t dot = line.find('.');
            if (dot != std::string::npos && dot >= 1 && dot <= 5 && dot + 1 < line.size() &&
                (line[dot + 1] == ' ' || static_cast<unsigned char>(line[dot + 1]) >= 0x80)) {
                bool allAsciiAlpha = true;
                for (size_t k = 0; k < dot; ++k) {
                    unsigned char c = static_cast<unsigned char>(line[k]);
                    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) { allAsciiAlpha = false; break; }
                }
                if (allAsciiAlpha) {
                    for (size_t k = 0; k < dot; ++k) {
                        if (line[k] >= 'A' && line[k] <= 'Z') line[k] = static_cast<char>(line[k] - 'A' + 'a');
                    }
                }
            }
        }
        if (line.size() > 140) line = truncateUtf8Bytes(line, 140);
        if (!out.empty()) out.push_back('\n');
        out += line;
        ++lines;
    }
    return out;
}

bool inputLooksLikeSentence(const std::string& trimmed) {
    if (trimmed.empty()) return false;
    for (unsigned char c : trimmed) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
            c == '.' || c == '?' || c == '!' || c == ',' || c == ';' || c == ':') {
            return true;
        }
    }
    static constexpr const char* kWidePunct[] = {
        "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x9F", "\xEF\xBC\x81", "\xEF\xBC\x9B",
        "\xD8\x9F", "\xD8\x8C", "\xE0\xA5\xA4"
    };
    for (const char* p : kWidePunct) if (trimmed.find(p) != std::string::npos) return true;
    return isUnspacedDominantUtf8(trimmed) && countUtf8Codepoints(trimmed) > 4;
}

std::string pickAlternateTargetForSameLangInput(const AppConfig& cfg, const std::string& targetLang) {
    std::string lowTarget = toLowerAscii(targetLang);
    for (const auto& code : cfg.sourceLanguages) {
        std::string name = sourceLanguageEnglishName(code);
        std::string lowName = toLowerAscii(name);
        if (lowTarget.find(lowName) == std::string::npos &&
            !(lowName == "chinese" && isChineseTargetLanguage(targetLang))) {
            return (lowName == "chinese") ? "Simplified Chinese" : name;
        }
    }
    return (lowTarget.find("english") != std::string::npos) ? "Simplified Chinese" : "English";
}

bool inputProbablyMatchesTargetLang(const std::string& text, const std::string& targetLang) {
    std::string low = toLowerAscii(targetLang);
    if (isChineseTargetLanguage(targetLang)) return isHanDominantUtf8(text);
    if (low.find("turkish") != std::string::npos) return hasTurkishSpecificChars(text);
    ScriptCounts sc = countScriptsUtf8(text);
    const int total = sc.total();
    if (total <= 0) return false;
    if (low.find("arabic") != std::string::npos) return sc.arabic * 2 >= total;
    if (low.find("russian") != std::string::npos) return sc.cyrillic * 2 >= total;
    if (low.find("hebrew") != std::string::npos) return sc.hebrew * 2 >= total;
    if (low.find("hindi") != std::string::npos) return sc.indic * 2 >= total;
    if (low.find("thai") != std::string::npos) return sc.unspacedBrahmic * 2 >= total;
    if (low.find("japanese") != std::string::npos) return sc.kana > 0 && sc.hangul == 0;
    if (low.find("korean") != std::string::npos) return sc.hangul > 0 && sc.kana == 0 && sc.hangul * 2 >= (total - sc.hangul);
    return false;
}

std::string collapseSentenceLineBreaks(const std::string& raw) {
    if (raw.find('\n') == std::string::npos && raw.find('\r') == std::string::npos) return raw;
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
        if (raw[i] == '\r' || raw[i] == '\n') {
            while (i < raw.size() && (raw[i] == '\r' || raw[i] == '\n' || raw[i] == ' ' || raw[i] == '\t')) ++i;
            if (!out.empty() && i < raw.size() && out.back() != ' ') {
                // Only insert a space across line breaks when not joining two CJK ideographs/kana directly.
                size_t pPrev = out.size() - 1;
                while (pPrev > 0 && (static_cast<unsigned char>(out[pPrev]) & 0xC0) == 0x80) --pPrev;
                size_t tmpPrev = pPrev;
                uint32_t prevCp = decodeUtf8Codepoint(out, tmpPrev);
                size_t tmpNext = i;
                uint32_t nextCp = decodeUtf8Codepoint(raw, tmpNext);
                bool prevCjk = isCjkIdeographCp(prevCp) || isKanaCp(prevCp) || isUnspacedBrahmicCp(prevCp);
                bool nextCjk = isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isUnspacedBrahmicCp(nextCp);
                if (!(prevCjk && nextCjk)) out.push_back(' ');
            }
        } else {
            out.push_back(raw[i++]);
        }
    }
    return trimAscii(out);
}

namespace {

double rebaseRelPosForCleanedSentence(const OcrHit& ocrHit, const std::string& cleanPlainSent) {
    const double baseRel = computeOcrWordRelPos(ocrHit);
    if (cleanPlainSent.empty() || ocrHit.sentence.empty() ||
        ocrHit.wordOffsetInSentence == std::string::npos ||
        ocrHit.wordOffsetInSentence >= ocrHit.sentence.size()) {
        return baseRel;
    }
    if (cleanPlainSent.size() < ocrHit.sentence.size()) {
        size_t subOff = ocrHit.sentence.find(cleanPlainSent);
        if (subOff == std::string::npos) {
            std::string lowFull = toLowerUtf8(ocrHit.sentence);
            std::string lowSub = toLowerUtf8(cleanPlainSent);
            if (lowFull.size() == ocrHit.sentence.size() && lowSub.size() == cleanPlainSent.size()) {
                subOff = lowFull.find(lowSub);
            }
        }
        if (subOff != std::string::npos &&
            ocrHit.wordOffsetInSentence >= subOff &&
            ocrHit.wordOffsetInSentence < subOff + cleanPlainSent.size()) {
            double relOffset = static_cast<double>(ocrHit.wordOffsetInSentence - subOff) + ocrHit.wordLenInSentence * 0.5;
            return std::clamp(relOffset / static_cast<double>(cleanPlainSent.size()), 0.0, 1.0);
        }
    } else if (cleanPlainSent.size() > ocrHit.sentence.size()) {
        // LLM recovered additional wrapped sentence lines from `spatialLinesContext` beyond `ocrHit.sentence`.
        size_t supOff = cleanPlainSent.find(ocrHit.sentence);
        if (supOff == std::string::npos) {
            std::string lowFull = toLowerUtf8(cleanPlainSent);
            std::string lowSub = toLowerUtf8(ocrHit.sentence);
            if (lowFull.size() == cleanPlainSent.size() && lowSub.size() == ocrHit.sentence.size()) {
                supOff = lowFull.find(lowSub);
            }
        }
        if (supOff != std::string::npos) {
            double relOffset = static_cast<double>(supOff + ocrHit.wordOffsetInSentence) + ocrHit.wordLenInSentence * 0.5;
            return std::clamp(relOffset / static_cast<double>(cleanPlainSent.size()), 0.0, 1.0);
        }
    }
    return baseRel;
}

} // namespace

bool isBareSingleWordEcho(const std::string& plainSent, const std::string& targetWord) {
    const std::string rawTrimmed = trimAscii(plainSent);
    if (rawTrimmed.empty()) return true;
    size_t p = rawTrimmed.size() - 1;
    while (p > 0 && (static_cast<unsigned char>(rawTrimmed[p]) & 0xC0) == 0x80) --p;
    const uint32_t lastCp = decodeUtf8Codepoint(rawTrimmed, p);
    if (lastCp == '!' || lastCp == '?' || lastCp == 0xFF01 || lastCp == 0xFF1F || lastCp == 0x3002) {
        return false;
    }
    const std::string cs = trimHighlightText(rawTrimmed);
    if (cs.empty()) return true;
    if (countWordTokens(cs) >= 2) return false;
    const std::string cw = trimHighlightText(trimAscii(targetWord));
    if (cw.empty()) return false;
    const bool trMode = hasTurkishSpecificChars(cs) || hasTurkishSpecificChars(cw);
    if (toLowerUtf8(cs, trMode) == toLowerUtf8(cw, trMode)) return true;
    const std::string ks = buildCompactNormalizedKey(cs, false);
    const std::string kw = buildCompactNormalizedKey(cw, false);
    return !ks.empty() && ks == kw;
}

LlmJsonParseStatus parseAiExplainJsonDetailed(const std::string& rawLlm,
                                              const OcrHit& ocrHit,
                                              AiExplainResult& out,
                                              std::string* outDiagError,
                                              size_t* outRawAlignCount) {
    if (outRawAlignCount) *outRawAlignCount = 0;
    JsonValue obj;
    bool wasSalvaged = false;
    std::string diag;
    if (!parseLlmJsonObject(rawLlm, obj, &diag, &wasSalvaged) || !obj.isObject()) {
        if (outDiagError) *outDiagError = diag.empty() ? "Invalid JSON object" : diag;
        return LlmJsonParseStatus::InvalidJson;
    }

    const bool isCompact = !obj.has("word") && !obj.has("context_meaning") && (obj.has("w") || obj.has("m"));
    auto strField = [&](const char* fullK, const char* shortK) -> const JsonValue& {
        return (isCompact && !obj.has(fullK)) ? obj.get(shortK) : obj.get(fullK);
    };
    const bool hasWordField = isCompact
        ? (obj.has("w") && obj.get("w").isString())
        : (obj.has("word") && obj.get("word").isString());
    std::string rawWord = hasWordField ? strField("word", "w").asString() : ocrHit.word;
    std::string word = sanitizeAiWord(rawWord);
    std::string rawLang = strField("lang", "l").isString() ? trimAscii(strField("lang", "l").asString()) : "";
    std::string rawTypoOf = strField("typo_of", "y").isString() ? strField("typo_of", "y").asString() : "";
    std::string typoOf = sanitizeAiWord(rawTypoOf);
    std::string rawPhonetic = strField("phonetic", "p").isString() ? trimAscii(strField("phonetic", "p").asString()) : "";
    std::string rawLemma = strField("lemma", "b").isString() ? trimAscii(strField("lemma", "b").asString()) : "";
    std::string rawDictDef = strField("dict_def", "d").isString() ? strField("dict_def", "d").asString() : "";

    const bool hasSentField = isCompact ? obj.has("s") : obj.has("sentence");
    std::string sent = hasSentField
        ? (strField("sentence", "s").isString() ? collapseSentenceLineBreaks(trimAscii(strField("sentence", "s").asString())) : "")
        : (isCompact ? std::string{} : collapseSentenceLineBreaks(trimAscii(ocrHit.sentence)));
    bool hasInSentenceField = obj.has("in_sentence") && obj.get("in_sentence").isBool();
    bool inSentence = hasInSentenceField ? obj.get("in_sentence").asBool(true) : (isCompact ? !sent.empty() : true);
    if (isCompact && !hasInSentenceField) hasInSentenceField = true;
    std::string trans = collapseSentenceLineBreaks(trimAscii(strField("translation", "t").asString()));
    std::string hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
    std::string ctx = trimAscii(strField("context_meaning", "m").asString());

    std::string cleanDictDef = sanitizeAiDictDef(rawDictDef);

    // Completeness guard for salvaged (truncated / tail-corrupted) JSON:
    // accept lossless recovery (e.g. cut off inside `alignments` or `highlight_in_translation`),
    // but reject if core fields (`sentence` / `translation` or `context_meaning`) were cut off mid-generation.
    if (wasSalvaged) {
        const bool expectedSentence = (hasInSentenceField && inSentence) ||
                                      (!hasInSentenceField && !sent.empty());
        if (expectedSentence && (trans.empty() || (hasInSentenceField && !obj.has("sentence")))) {
            if (outDiagError) *outDiagError = "Truncated before sentence/translation completed";
            return LlmJsonParseStatus::InvalidJson;
        }
        if (!expectedSentence && ctx.empty() && cleanDictDef.empty() && trans.empty()) {
            if (outDiagError) *outDiagError = "Truncated before context_meaning completed";
            return LlmJsonParseStatus::InvalidJson;
        }
    }

    if (!word.empty()) out.word = word;
    else if (hasWordField && trimAscii(rawWord).empty() && ocrHit.word.empty()) out.word.clear();
    else out.word = ocrHit.word;

    if (!typoOf.empty() && !out.word.empty()) {
        const bool trMode = hasTurkishSpecificChars(typoOf) || hasTurkishSpecificChars(out.word);
        const ScriptCounts wSc = countScriptsUtf8(out.word);
        const ScriptCounts tSc = countScriptsUtf8(typoOf);
        const bool sameScript =
            (wSc.latin > 0 && tSc.latin > 0 && wSc.total() == wSc.latin && tSc.total() == tSc.latin) ||
            (wSc.cyrillic > 0 && tSc.cyrillic > 0) ||
            (wSc.arabic > 0 && tSc.arabic > 0) ||
            (wSc.hangul > 0 && tSc.hangul > 0) ||
            ((wSc.cjk + wSc.kana) > 0 && (tSc.cjk + tSc.kana) > 0);
        if (!sameScript || toLowerUtf8(typoOf, trMode) == toLowerUtf8(out.word, trMode)) {
            typoOf.clear();
        }
    }
    out.typoOf = std::move(typoOf);

    const std::string plainSentPreview = trimAscii(parseHighlightMarkers(sent).text);
    // For hover typo fixes, the screen's verbatim sentence contains `typoOf` (e.g. "大家大喊 [[Juestic]]！");
    // for Main UI word searches, the AI-generated example sentence uses the corrected `word` (e.g. "maintains [[homeostasis]]").
    const std::string sentenceTargetWord =
        (!out.typoOf.empty() && !plainSentPreview.empty() &&
         !containsWholeWordUnicode(plainSentPreview, out.word) &&
         containsWholeWordUnicode(plainSentPreview, out.typoOf))
            ? out.typoOf : out.word;
    // Respect the LLM's explicit `in_sentence` decision across all scripts/languages; only guard against
    // degenerate single-word echo (or non-sentence OCR hover fallback when a non-schema model omitted both fields).
    const bool usedFallbackOcrSent =
        ocrHit.found && !ocrHit.word.empty() && !ocrHit.hasSentenceContext && !obj.has("sentence") && !hasInSentenceField;
    bool suppressSentence = (hasInSentenceField && !inSentence) || sent.empty() || usedFallbackOcrSent ||
        (!sentenceTargetWord.empty() && isBareSingleWordEcho(plainSentPreview, sentenceTargetWord));
    if (suppressSentence) {
        if (ctx.empty() && !trans.empty()) ctx = trimAscii(parseHighlightMarkers(trans).text);
        sent.clear();
        trans.clear();
        hlTrans.clear();
    }
    if (sent.empty() && trans.empty() && ctx.empty() && cleanDictDef.empty() && rawPhonetic.empty()) {
        if (outDiagError) *outDiagError = "Valid JSON with empty fields (no readable word)";
        return LlmJsonParseStatus::EmptyResponse;
    }

    out.sentence = HighlightedText{};
    out.translation = HighlightedText{};
    out.alignments.clear();
    const std::string plainSentForRebase = trimAscii(parseHighlightMarkers(sent).text);
    const double ocrRelPos = rebaseRelPosForCleanedSentence(ocrHit, plainSentForRebase);

    std::vector<std::pair<std::string, std::string>> rawAlignPairs;
    if (!suppressSentence && obj.has("alignments") && obj.get("alignments").isArray()) {
        rawAlignPairs = parseRawAlignmentPairs(obj.get("alignments"));
    }
    if (outRawAlignCount) *outRawAlignCount = rawAlignPairs.size();

    bool sentUsedSingleBracket = false;
    if (!sent.empty()) {
        HighlightedText singleBrSent;
        std::string sbInner;
        if (sent.find("[[") == std::string::npos &&
            tryParseSingleBracketHighlight(sent, singleBrSent, &sbInner)) {
            const std::string rawBracketed = "[" + sbInner + "]";
            const bool existedInOcr = (ocrHit.sentence.find(rawBracketed) != std::string::npos) ||
                                      (ocrHit.paragraphContext.find(rawBracketed) != std::string::npos);
            const std::string kIn = buildCompactNormalizedKey(sbInner, false);
            const std::string kW = buildCompactNormalizedKey(sentenceTargetWord, false);
            if (!existedInOcr && (kW.empty() || kIn == kW || kIn.find(kW) != std::string::npos || kW.find(kIn) != std::string::npos)) {
                out.sentence = std::move(singleBrSent);
                sentUsedSingleBracket = true;
            }
        }
        if (sentUsedSingleBracket) {
            // Already parsed clean single-bracket highlight span
        } else if (sent.find("[[") != std::string::npos) {
            out.sentence = parseHighlightMarkers(sent);
            if (out.sentence.highlights.size() == 1 && !sentenceTargetWord.empty() && out.typoOf.empty()) {
                size_t dummyS = 0, dummyL = 0;
                if (!findWordSpanUnicode(out.sentence.text, out.word, false, dummyS, dummyL)) {
                    const auto& sp = out.sentence.highlights[0];
                    if (sp.start + sp.length <= out.sentence.text.size()) {
                        std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                        if (!hlWord.empty()) out.word = hlWord;
                    }
                }
            }
            const std::string& activeSentWord = sentenceTargetWord;
            if (!activeSentWord.empty() && !out.sentence.highlights.empty()) {
                const auto& sp = out.sentence.highlights[0];
                std::string hlTok = (sp.start + sp.length <= out.sentence.text.size())
                    ? out.sentence.text.substr(sp.start, sp.length) : "";
                std::string kHl = buildCompactNormalizedKey(hlTok, false);
                std::string kW = buildCompactNormalizedKey(activeSentWord, false);
                const size_t kWCps = countUtf8Codepoints(kW);
                const size_t hlCps = countUtf8Codepoints(hlTok);
                const bool conciseLexicalExpansion =
                    (hlCps <= 14 && countWordTokens(hlTok) <= 2 &&
                     ((tokenHasUnspacedScript(hlTok) && kHl.find(kW) != std::string::npos) ||
                      (kWCps >= 2 && kHl.size() > kW.size() && kHl.compare(0, kW.size(), kW) == 0)));
                bool matchesWord = (!kHl.empty() && !kW.empty()) &&
                    (kHl == kW || isLemmaOfToken(kW, kHl) || isLemmaOfToken(kHl, kW) || conciseLexicalExpansion);
                if (!matchesWord || out.sentence.highlights.size() > 1) {
                    auto reHl = highlightWordInSentence(out.sentence.text, activeSentWord, ocrRelPos);
                    if (!reHl.highlights.empty()) out.sentence = std::move(reHl);
                }
            }
            if (out.sentence.highlights.empty() && !activeSentWord.empty()) {
                out.sentence = highlightWordInSentence(out.sentence.text, activeSentWord, ocrRelPos);
            }
        } else {
            out.sentence = highlightWordInSentence(sent, sentenceTargetWord, ocrRelPos);
        }

        // Preserve verbatim source sentence integrity around the highlighted span:
        // (1) If DirectText captured an inflected/clitic-attached surface word (e.g. `작업파일을`, `L'intelligence`)
        //     and the LLM detached its affix for `word` while accidentally deleting that affix from `sentence`,
        //     restore the missing prefix/suffix immediately outside the highlight span.
        // (2) Collapse any artificial ASCII space injected right outside `[[...]]` inside an originally
        //     unspaced or agglutinated word (both via captured source evidence and Vision-fallback fallback).
        if (out.sentence.highlights.size() == 1) {
            auto& sp = out.sentence.highlights[0];
            std::string& st = out.sentence.text;
            if (ocrHit.fromDirectText && out.typoOf.empty() && !ocrHit.word.empty() &&
                sp.start + sp.length <= st.size() && sp.length > 0 && sp.length < ocrHit.word.size()) {
                const std::string hl = st.substr(sp.start, sp.length);
                const size_t subPos = ocrHit.word.find(hl);
                if (subPos != std::string::npos) {
                    const std::string missPre = ocrHit.word.substr(0, subPos);
                    const std::string missSuf = ocrHit.word.substr(subPos + hl.size());
                    if (!missSuf.empty()) {
                        const size_t hlEnd = sp.start + sp.length;
                        const bool alreadyHasSuf = (hlEnd + missSuf.size() <= st.size() &&
                                                    st.compare(hlEnd, missSuf.size(), missSuf) == 0);
                        if (!alreadyHasSuf) {
                            st.insert(hlEnd, missSuf);
                        }
                    }
                    if (!missPre.empty()) {
                        const bool alreadyHasPre = (sp.start >= missPre.size() &&
                                                    st.compare(sp.start - missPre.size(), missPre.size(), missPre) == 0);
                        if (!alreadyHasPre) {
                            st.insert(sp.start, missPre);
                            sp.start += missPre.size();
                        }
                    }
                }
            }

            const std::string refEvidence = !ocrHit.spatialLinesContext.empty()
                ? parseHighlightMarkers(ocrHit.spatialLinesContext).text
                : (!ocrHit.paragraphContext.empty() ? ocrHit.paragraphContext : ocrHit.sentence);
            const bool refMatchesSentence = !refEvidence.empty() && sp.start + sp.length <= st.size() &&
                (refEvidence.find(st.substr(sp.start, sp.length)) != std::string::npos);

            const size_t hlEnd = sp.start + sp.length;
            if (hlEnd + 1 < st.size() && st[hlEnd] == ' ' && st[hlEnd + 1] != ' ') {
                size_t rEnd = hlEnd + 1;
                while (rEnd < st.size()) {
                    size_t nxt = rEnd;
                    uint32_t cp = decodeUtf8Codepoint(st, nxt);
                    if (!isUnicodeLetterCp(cp)) break;
                    rEnd = nxt;
                }
                if (rEnd > hlEnd + 1) {
                    const std::string rightTok = st.substr(hlEnd + 1, rEnd - (hlEnd + 1));
                    const std::string hlTxt = st.substr(sp.start, sp.length);
                    const std::string glued = hlTxt + rightTok;
                    if (refMatchesSentence && refEvidence.find(glued) != std::string::npos) {
                        st.erase(hlEnd, 1);
                    }
                }
            }
            if (sp.start >= 2 && st[sp.start - 1] == ' ' && st[sp.start - 2] != ' ') {
                size_t lStart = sp.start - 1;
                while (lStart > 0) {
                    size_t prv = lStart - 1;
                    while (prv > 0 && (static_cast<unsigned char>(st[prv]) & 0xC0) == 0x80) --prv;
                    size_t tmp = prv;
                    if (!isUnicodeLetterCp(decodeUtf8Codepoint(st, tmp))) break;
                    lStart = prv;
                }
                if (lStart < sp.start - 1) {
                    const std::string leftTok = st.substr(lStart, (sp.start - 1) - lStart);
                    const std::string hlTxt = st.substr(sp.start, sp.length);
                    const std::string glued = leftTok + hlTxt;
                    bool shouldCollapse = (refMatchesSentence && refEvidence.find(glued) != std::string::npos);
                    if (!shouldCollapse && !ocrHit.fromDirectText && !refMatchesSentence &&
                        sent.find(" [[") != std::string::npos &&
                        countScriptsUtf8(leftTok).unspaced() > 0 && countScriptsUtf8(hlTxt).unspaced() > 0) {
                        shouldCollapse = true;
                    }
                    if (shouldCollapse) {
                        st.erase(sp.start - 1, 1);
                        --sp.start;
                    }
                }
            }
        }

        const bool isSyntheticMainWord = (!ocrHit.word.empty() && ocrHit.sentence == ocrHit.word &&
                                          ocrHit.spatialLinesContext.empty() &&
                                          toLowerUtf8(out.word) == toLowerUtf8(ocrHit.word));
        if (out.typoOf.empty() && !isSyntheticMainWord && !out.word.empty() && out.sentence.highlights.size() == 1) {
            const auto& sp = out.sentence.highlights[0];
            if (sp.start + sp.length <= out.sentence.text.size()) {
                std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                if (!hlWord.empty() && toLowerUtf8(hlWord) != toLowerUtf8(out.word)) {
                    if (tokenHasUnspacedScript(hlWord) && hlWord.find(' ') == std::string::npos &&
                        countUtf8Codepoints(hlWord) <= 10 && hlWord.size() > out.word.size() &&
                        hlWord.find(out.word) != std::string::npos) {
                        out.word = hlWord;
                    } else if (countScriptsUtf8(hlWord).hangul == 0 &&
                               !containsWholeWordUnicode(out.sentence.text, out.word)) {
                        std::string lowW = toLowerUtf8(out.word), lowHl = toLowerUtf8(hlWord);
                        bool isInflection = isLemmaOfToken(lowW, hlWord);
                        bool isOverStemmed = (countUtf8Codepoints(lowW) >= 3 && lowHl.size() > lowW.size() &&
                                              lowHl.compare(0, lowW.size(), lowW) == 0);
                        if (isInflection || isOverStemmed) out.word = hlWord;
                    }
                }
            }
        }

        if (!out.sentence.text.empty() &&
            !isSentenceGroundedToHoveredLine(ocrHit, out.sentence, sentenceTargetWord)) {
            logInfo("LLM sentence drifted off hovered line for '" + ocrHit.word + "'; " +
                    (ocrHit.hasSentenceContext ? "reverting to local sentence" : "suppressing stray sentence"));
            if (ocrHit.hasSentenceContext && !ocrHit.sentence.empty() &&
                (ocrHit.fromDirectText || !looksLikeGarbledOcrText(ocrHit.sentence))) {
                const double rawRel = computeOcrWordRelPos(ocrHit);
                out.sentence = !sentenceTargetWord.empty()
                    ? highlightWordInSentence(ocrHit.sentence, sentenceTargetWord, rawRel)
                    : HighlightedText{};
                if (out.sentence.highlights.empty()) {
                    out.sentence = highlightWordInSentence(ocrHit.sentence, ocrHit.word, rawRel);
                }
            } else {
                out.sentence = HighlightedText{};
            }
            trans.clear();
            hlTrans.clear();
            rawAlignPairs.clear();
        }
    }

    if (!trans.empty()) {
        HighlightedText singleBrTr;
        std::string sbTrInner;
        if (trans.find("[[") == std::string::npos &&
            out.sentence.text.find('[') == std::string::npos &&
            tryParseSingleBracketHighlight(trans, singleBrTr, &sbTrInner) &&
            (sentUsedSingleBracket ||
             (!hlTrans.empty() && buildCompactNormalizedKey(sbTrInner, true) == buildCompactNormalizedKey(hlTrans, true)))) {
            out.translation = std::move(singleBrTr);
        } else {
            out.translation = parseHighlightMarkers(trans);
        }
        const double srcRelPos = computeHighlightRelPos(out.sentence, ocrRelPos);
        const std::string& alignLookupWord = sentenceTargetWord;
        if (hlTrans.empty() && !rawAlignPairs.empty() && !alignLookupWord.empty()) {
            hlTrans = findAlignedTargetHintForWord(out.sentence, alignLookupWord, rawAlignPairs);
        }
        reconcileTranslationHighlight(out.translation, hlTrans, ctx, out.word, srcRelPos);
    }
    if (!out.sentence.text.empty() && !out.translation.text.empty()) {
        out.alignments = resolveWordAlignments(out.sentence, out.translation, rawAlignPairs);
        out.hasLlmAlignments = !rawAlignPairs.empty();
    }
    out.phonetic = normalizePhoneticForWord(out.word, rawPhonetic);
    out.lemma = sanitizeAiWord(rawLemma);
    if (!out.lemma.empty() && !out.word.empty()) {
        const bool trMode = hasTurkishSpecificChars(out.word) || hasTurkishSpecificChars(out.lemma);
        const bool crossScriptDef = isCrossScriptInvalidLemma(out.word, out.lemma) ||
                                    (!cleanDictDef.empty() && out.lemma == cleanDictDef);
        if (crossScriptDef || toLowerUtf8(out.lemma, trMode) == toLowerUtf8(out.word, trMode)) {
            out.lemma.clear();
        }
    }
    out.dictDef = std::move(cleanDictDef);
    out.contextMeaning = ctx;
    out.sourceLang = normalizeLanguageHintTag(rawLang);
    const std::string& langCtxSent = !out.sentence.text.empty() ? out.sentence.text : ocrHit.sentence;
    {
        // Output quality validation: a pure-Kanji/Hanja word inside a Kana-bearing Japanese sentence
        // or Hangul-bearing Korean sentence is Japanese/Korean in context, never Mandarin Chinese.
        const ScriptCounts wSc = countScriptsUtf8(out.word);
        const ScriptCounts sSc = countScriptsUtf8(langCtxSent);
        if (wSc.cjk > 0 && wSc.spaced() == 0 &&
            (out.sourceLang.empty() || out.sourceLang == "zh" || out.sourceLang.rfind("zh-", 0) == 0)) {
            if (sSc.kana >= 2 && sSc.hangul == 0) out.sourceLang = "ja";
            else if (sSc.hangul >= 2 && sSc.kana == 0) out.sourceLang = "ko";
        }
    }
    if (out.sourceLang.empty()) {
        out.sourceLang = inferContextualSourceLanguage(out.word, langCtxSent, out.phonetic);
    }
    if (out.sourceLang == "ja" || out.sourceLang == "ko") {
        if (!out.phonetic.empty() && looksLikeChinesePinyinForNonChineseWord(out.word, out.phonetic)) {
            out.phonetic.clear();
        }
        const size_t emPos = out.dictDef.find(" \xE2\x80\x94 ");
        if (emPos != std::string::npos && emPos <= 24 &&
            looksLikeChinesePinyinForNonChineseWord(out.word, out.dictDef.substr(0, emPos))) {
            out.dictDef = trimAscii(out.dictDef.substr(emPos + 5));
        }
    }
    out.ok = true;
    return wasSalvaged ? LlmJsonParseStatus::OkSalvaged : LlmJsonParseStatus::Ok;
}

} // namespace ai_detail

bool parseAiExplainJson(const std::string& rawLlm,
                        const OcrHit& ocrHit,
                        AiExplainResult& out) {
    auto st = ai_detail::parseAiExplainJsonDetailed(rawLlm, ocrHit, out);
    return st == ai_detail::LlmJsonParseStatus::Ok ||
           st == ai_detail::LlmJsonParseStatus::OkSalvaged;
}

} // namespace hoverdict
