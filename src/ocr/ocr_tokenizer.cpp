#include "ocr/ocr_internal.h"
#include "common/i18n.h"

#include <cmath>
#include <limits>

namespace hoverdict {

namespace ocr_detail {

namespace {

double visualWeightOfCp(uint32_t cp) {
    return static_cast<double>(visualEmWidthOfCp(cp));
}

} // namespace

ScriptPrefs ScriptPrefs::fromOptions(const OcrPickupOptions& opts) {
    ScriptPrefs p;
    if (opts.sourceLanguages.empty()) { p.any = true; return p; }
    for (const auto& raw : opts.sourceLanguages) {
        std::string code = normalizeSourceLanguageCode(raw);
        if (code.empty()) {
            std::string low = toLowerAscii(trimAscii(raw));
            size_t dash = low.find_first_of("-_");
            code = (dash != std::string::npos) ? low.substr(0, dash) : low;
        }
        if (code.empty()) continue;
        if (isLatinLanguageCode(code)) p.latin = true;
        else if (code == "zh") p.cjk = true;
        else if (code == "ja") { p.cjk = true; p.kana = true; }
        else if (code == "ko") p.hangul = true;
        else if (code == "ru" || code == "uk" || code == "bg" || code == "sr" || code == "be" || code == "kk") p.cyrillic = true;
        else if (code == "ar" || code == "fa" || code == "ur") p.arabic = true;
        else if (code == "el" || code == "greek") p.greek = true;
        else if (code == "he" || code == "iw" || code == "hebrew") p.hebrew = true;
        else if (code == "hi" || code == "bn" || code == "ta" || code == "te" ||
                 code == "mr" || code == "gu" || code == "kn" || code == "ml" ||
                 code == "pa" || code == "si" || code == "ne" || code == "hindi") p.indic = true;
        else if (code == "th" || code == "lo" || code == "km" || code == "my" || code == "bo" || code == "thai") p.unspacedBrahmic = true;
        else p.otherLetter = true;
    }
    if (!p.latin && !p.cjk && !p.kana && !p.hangul && !p.cyrillic && !p.arabic &&
        !p.greek && !p.hebrew && !p.indic && !p.unspacedBrahmic && !p.otherLetter) {
        p.latin = true;
    }
    return p;
}

bool ScriptPrefs::accepts(TokenScript sc) const {
    if (sc == TokenScript::None) return false;
    if (any) return true;
    switch (sc) {
        case TokenScript::Latin:           return latin;
        case TokenScript::Cjk:             return cjk;
        case TokenScript::Kana:            return kana;
        case TokenScript::Hangul:          return hangul;
        case TokenScript::Cyrillic:        return cyrillic;
        case TokenScript::Arabic:          return arabic;
        case TokenScript::Greek:           return greek;
        case TokenScript::Hebrew:          return hebrew;
        case TokenScript::Indic:           return indic;
        case TokenScript::UnspacedBrahmic: return unspacedBrahmic;
        case TokenScript::OtherLetter:     return otherLetter;
        default:                           return false;
    }
}

std::vector<SubTokenSpan> splitBoxSubTokens(const std::string& rawText,
                                            const RectI& boxRect,
                                            const WordExistsFn& isKnownWord) {
    std::vector<SubTokenSpan> result;
    if (rawText.empty() || looksLikeMojibakeToken(rawText)) return result;

    std::string norm = normalizeQuotesAndHyphens(rawText);
    if (norm.empty()) return result;

    struct CpEntry { uint32_t cp; size_t byteStart, byteEnd; double wStart, wEnd; };
    std::vector<CpEntry> cps;
    cps.reserve(norm.size());
    double totalW = 0.0;
    for (size_t pos = 0; pos < norm.size(); ) {
        size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(norm, pos);
        double w = visualWeightOfCp(cp);
        cps.push_back({ cp, b0, pos, totalW, totalW + w });
        totalW += w;
    }
    if (cps.empty() || totalW <= 0.0) return result;

    bool boxHasDigitOrWeird = false;
    for (const auto& e : cps) {
        if ((e.cp < 0x80 && isAsciiDigit(static_cast<char>(e.cp))) ||
            isWeirdAsciiSymbol(e.cp) || e.cp == '/') {
            boxHasDigitOrWeird = true;
            break;
        }
    }

    auto makeRect = [&](double w0, double w1) -> RectI {
        if (boxRect.empty()) return boxRect;
        int bw = boxRect.width();
        int l = boxRect.left + static_cast<int>(std::floor((w0 / totalW) * bw));
        int r = boxRect.left + static_cast<int>(std::ceil((w1 / totalW) * bw));
        r = std::max(l + 1, std::min(boxRect.right, r));
        l = std::max(boxRect.left, std::min(r - 1, l));
        return { l, boxRect.top, r, boxRect.bottom };
    };

    auto pushSpan = [&](size_t sIdx, size_t eIdx, TokenScript sc) {
        SubTokenSpan st;
        st.text = norm.substr(cps[sIdx].byteStart, cps[eIdx - 1].byteEnd - cps[sIdx].byteStart);
        st.byteStart = cps[sIdx].byteStart;
        st.byteEnd = cps[eIdx - 1].byteEnd;
        st.weightStart = cps[sIdx].wStart;
        st.weightEnd = cps[eIdx - 1].wEnd;
        st.script = sc;
        st.estRect = makeRect(st.weightStart, st.weightEnd);
        result.push_back(std::move(st));
    };

    auto emitLatinRun = [&](size_t sIdx, size_t eIdx, bool precededByDigit) {
        while (sIdx < eIdx && (cps[sIdx].cp == '-' || cps[sIdx].cp == '\'')) ++sIdx;
        while (eIdx > sIdx && (cps[eIdx - 1].cp == '-' || cps[eIdx - 1].cp == '\'')) --eIdx;
        if (sIdx >= eIdx) return;

        if (eIdx - sIdx > 2 && cps[eIdx - 2].cp == '\'' &&
            (cps[eIdx - 1].cp == 's' || cps[eIdx - 1].cp == 'S')) {
            eIdx -= 2;
        }
        if (sIdx >= eIdx) return;

        std::string seg = norm.substr(cps[sIdx].byteStart, cps[eIdx - 1].byteEnd - cps[sIdx].byteStart);
        if (eIdx - sIdx == 1) {
            uint32_t c0 = cps[sIdx].cp;
            const bool adjacentHyphen = (sIdx > 0 && cps[sIdx - 1].cp == '-') ||
                                        (eIdx < cps.size() && cps[eIdx].cp == '-');
            if (adjacentHyphen) return;
            if (boxHasDigitOrWeird || cps.size() > 2) {
                if (!(cps.size() == 1 && (c0 == 'a' || c0 == 'A' || c0 == 'I'))) return;
            }
        }

        int hyphenCount = 0;
        bool runHasUpper = false;
        for (size_t k = sIdx; k < eIdx; ++k) {
            if (cps[k].cp == '-') ++hyphenCount;
            else if (cps[k].cp < 0x80 && isAsciiUpper(static_cast<char>(cps[k].cp))) runHasUpper = true;
        }
        if (hyphenCount >= 2 && runHasUpper && (!isKnownWord || !isKnownWord(seg))) {
            size_t partStart = sIdx;
            for (size_t k = sIdx; k <= eIdx; ++k) {
                if (k == eIdx || cps[k].cp == '-') {
                    size_t pS = partStart, pE = k;
                    while (pS < pE && cps[pS].cp == '\'') ++pS;
                    while (pE > pS && cps[pE - 1].cp == '\'') --pE;
                    if (pE - pS >= 2) pushSpan(pS, pE, TokenScript::Latin);
                    partStart = k + 1;
                }
            }
            return;
        }

        bool startsLower = (cps[sIdx].cp < 0x80 && isAsciiLower(static_cast<char>(cps[sIdx].cp)));
        bool hasCamelSplit = false;
        if (!precededByDigit && startsLower && (eIdx - sIdx) >= 5 && (!isKnownWord || !isKnownWord(seg))) {
            size_t firstLowerLen = 0;
            while (sIdx + firstLowerLen < eIdx && cps[sIdx + firstLowerLen].cp < 0x80 &&
                   isAsciiLower(static_cast<char>(cps[sIdx + firstLowerLen].cp))) {
                ++firstLowerLen;
            }
            if (firstLowerLen >= 2) {
                for (size_t k = sIdx + firstLowerLen; k < eIdx; ++k) {
                    if (cps[k].cp < 0x80 && isAsciiUpper(static_cast<char>(cps[k].cp)) &&
                        cps[k - 1].cp < 0x80 && isAsciiLower(static_cast<char>(cps[k - 1].cp))) {
                        hasCamelSplit = true;
                        break;
                    }
                }
            }
        }
        if (hasCamelSplit) {
            size_t partStart = sIdx;
            for (size_t k = sIdx + 1; k <= eIdx; ++k) {
                bool splitHere = (k == eIdx) ||
                    (cps[k].cp < 0x80 && isAsciiUpper(static_cast<char>(cps[k].cp)) &&
                     cps[k - 1].cp < 0x80 && isAsciiLower(static_cast<char>(cps[k - 1].cp)));
                if (splitHere) {
                    if (k - partStart >= 2) pushSpan(partStart, k, TokenScript::Latin);
                    partStart = k;
                }
            }
            return;
        }
        pushSpan(sIdx, eIdx, TokenScript::Latin);
    };

    for (size_t i = 0; i < cps.size(); ) {
        TokenScript sc = scriptOfCodepoint(cps[i].cp);
        if (sc == TokenScript::None) { ++i; continue; }
        if (sc == TokenScript::Latin) {
            size_t start = i++;
            while (i < cps.size() && (isLatinLetterCp(cps[i].cp) || isUnicodeCombiningMarkCp(cps[i].cp) ||
                                      cps[i].cp == '\'' || cps[i].cp == '-')) ++i;
            if (i < cps.size() && cps[i].cp < 0x80 && isAsciiDigit(static_cast<char>(cps[i].cp))) {
                const bool endsWithSep = (cps[i - 1].cp == '-' || cps[i - 1].cp == '\'');
                size_t dEnd = i;
                while (dEnd < cps.size() && cps[dEnd].cp < 0x80 && isAsciiDigit(static_cast<char>(cps[dEnd].cp))) ++dEnd;
                size_t vEnd = dEnd;
                while (vEnd < cps.size() &&
                       ((isLatinLetterCp(cps[vEnd].cp) && !isUnicodeUpperCp(cps[vEnd].cp)) ||
                        isUnicodeCombiningMarkCp(cps[vEnd].cp))) {
                    ++vEnd;
                }
                const bool endsCleanly = (vEnd == cps.size()) ||
                    (!isLatinLetterCp(cps[vEnd].cp) && !(cps[vEnd].cp < 0x80 && isAsciiDigit(static_cast<char>(cps[vEnd].cp))));

                if (!endsWithSep && (dEnd - i) >= 1 && (dEnd - i) <= 2 && vEnd > dEnd && endsCleanly) {
                    // Preserve contiguous word with interior digit + lowercase tail (e.g. "promoci6n", "v1beta", "jRGECO1a", "GCaMP6s")
                    i = vEnd;
                } else if (i - start < 3) {
                    i = dEnd;
                    continue;
                } else if (!endsWithSep && (dEnd - i) >= 1 && (dEnd - i) <= 2 && vEnd == dEnd && endsCleanly) {
                    int upperCount = 0;
                    bool hasNonInitialUpper = false;
                    for (size_t k = start; k < i; ++k) {
                        if (cps[k].cp < 0x80 && isAsciiUpper(static_cast<char>(cps[k].cp))) {
                            ++upperCount;
                            if (k > start) hasNonInitialUpper = true;
                        }
                    }
                    bool keepVersionSuffix = false;
                    if (upperCount >= 1) {
                        if (upperCount >= 2 || hasNonInitialUpper) {
                            keepVersionSuffix = true;
                        } else {
                            std::string baseRun = norm.substr(cps[start].byteStart, cps[i - 1].byteEnd - cps[start].byteStart);
                            if (!isKnownWord || !isKnownWord(baseRun)) keepVersionSuffix = true;
                        }
                    }
                    if (keepVersionSuffix) i = dEnd;
                }
            }
            const bool precededByDigit = (start > 0 && cps[start - 1].cp < 0x80 &&
                                          isAsciiDigit(static_cast<char>(cps[start - 1].cp)));
            emitLatinRun(start, i, precededByDigit);
        } else {
            size_t start = i++;
            size_t baseCount = 1;
            const bool startIsKatakana = (sc == TokenScript::Kana) && isKatakanaCp(cps[start].cp);
            while (i < cps.size()) {
                if (isUnicodeCombiningMarkCp(cps[i].cp)) { ++i; continue; }
                const uint32_t nextCp = cps[i].cp;
                // Katakana/Hiragana prolonged sound mark 'ー' attaches to whichever Kana run it is inside
                if (sc == TokenScript::Kana && nextCp == 0x30FC) {
                    ++baseCount;
                    ++i;
                    continue;
                }
                TokenScript nsc = scriptOfCodepoint(nextCp);
                if (nsc != sc) break;
                if (sc == TokenScript::Kana && (isKatakanaCp(nextCp) != startIsKatakana)) break;
                ++baseCount;
                ++i;
            }
            // Single Greek letters (e.g. θ, α, Σ in math equations) are notation, not lexical Greek words.
            if (sc == TokenScript::Greek && baseCount < 2) continue;
            pushSpan(start, i, sc);
        }
    }
    return result;
}

BoxPickResult pickTokenInWordBox(const OcrWordBox& w, int cursorX,
                                 const ScriptPrefs& prefs, const WordExistsFn& isKnownWord) {
    BoxPickResult out;
    auto subs = splitBoxSubTokens(w.text, w.screenRect, isKnownWord);
    if (subs.empty()) {
        if (isSubstantiveNonLookupToken(w.text)) out.substantiveNonPrioritized = true;
        return out;
    }
    if (subs.size() == 1) {
        const auto& s = subs[0];
        if (prefs.accepts(s.script)) {
            out.found = true;
            out.word = s.text;
            out.wordRect = (!s.estRect.empty() && s.estRect.width() < w.screenRect.width())
                ? s.estRect : w.screenRect;
            out.script = s.script;
            out.byteStart = s.byteStart;
            out.byteEnd = s.byteEnd;
        } else {
            out.substantiveNonPrioritized = true;
        }
        return out;
    }

    int bestIdx = -1, bestDx = std::numeric_limits<int>::max();
    for (int i = 0; i < static_cast<int>(subs.size()); ++i) {
        const RectI& r = subs[i].estRect;
        int dx = (cursorX < r.left) ? (r.left - cursorX) : (cursorX > r.right ? (cursorX - r.right) : 0);
        if (dx < bestDx) { bestDx = dx; bestIdx = i; }
    }
    if (bestIdx < 0) return out;
    const auto& chosen = subs[bestIdx];
    if (prefs.accepts(chosen.script)) {
        out.found = true;
        out.word = chosen.text;
        out.wordRect = chosen.estRect;
        out.script = chosen.script;
        out.byteStart = chosen.byteStart;
        out.byteEnd = chosen.byteEnd;
    } else {
        out.substantiveNonPrioritized = true;
    }
    return out;
}

} // namespace ocr_detail

void mergeTightSplitAsciiWords(std::vector<OcrLineBox>& lines, const WordExistsFn& isKnownWord) {
    using namespace ocr_detail;
    auto isAllUpperAscii = [](const std::string& s) {
        bool any = false;
        for (char c : s) { if (isAsciiLower(c)) return false; if (isAsciiUpper(c)) any = true; }
        return any;
    };
    auto isLikelySplitSingle = [](const std::string& s) {
        return s.size() == 1 && s[0] != 'a' && s[0] != 'A' && s[0] != 'I';
    };

    for (auto& line : lines) {
        if (line.words.size() < 2) continue;
        const int lineH = std::max(8, line.screenRect.height());
        const int maxTightGap = std::max(2, static_cast<int>(std::round(lineH * 0.24)));
        const int strictTightGap = std::max(2, static_cast<int>(std::round(lineH * 0.20)));

        std::vector<OcrWordBox> merged;
        merged.reserve(line.words.size());
        for (auto& cur : line.words) {
            if (!merged.empty()) {
                auto& prev = merged.back();
                const int gap = cur.screenRect.left - prev.screenRect.right;
                const int ovTop = std::max(prev.screenRect.top, cur.screenRect.top);
                const int ovBot = std::min(prev.screenRect.bottom, cur.screenRect.bottom);
                const int minH = std::max(1, std::min(prev.screenRect.height(), cur.screenRect.height()));

                if (gap >= -2 && gap <= maxTightGap && ovBot > ovTop && (ovBot - ovTop) * 2 >= minH &&
                    !prev.text.empty() && !cur.text.empty() &&
                    isLatinLetterCp(lastCodepoint(prev.text)) && isLatinLetterCp(firstCodepoint(cur.text)) &&
                    isPureLatinWordToken(prev.text)) {
                    std::string curClean = cleanLookupToken(cur.text);
                    std::string prevClean = cleanLookupToken(prev.text);
                    if (!curClean.empty() && !prevClean.empty() &&
                        cur.text.compare(0, curClean.size(), curClean) == 0) {
                        bool shouldMerge = false;
                        if (isKnownWord) {
                            bool combKnown = isKnownWord(prevClean + curClean);
                            bool prevKnown = isKnownWord(prevClean) && !isLikelySplitSingle(prevClean);
                            bool curKnown  = isKnownWord(curClean) && !isLikelySplitSingle(curClean);
                            if (combKnown && (!prevKnown || !curKnown)) shouldMerge = true;
                            else if (!prevKnown && !curKnown && gap <= strictTightGap) shouldMerge = true;
                            else if (gap <= strictTightGap && isAllUpperAscii(prevClean) &&
                                     isAllUpperAscii(curClean) && (prevClean.size() == 1 || curClean.size() == 1)) {
                                shouldMerge = true;
                            }
                        } else if (gap <= strictTightGap) {
                            shouldMerge = true;
                        }
                        if (shouldMerge) {
                            prev.text += cur.text;
                            prev.screenRect.left   = std::min(prev.screenRect.left,   cur.screenRect.left);
                            prev.screenRect.top    = std::min(prev.screenRect.top,    cur.screenRect.top);
                            prev.screenRect.right  = std::max(prev.screenRect.right,  cur.screenRect.right);
                            prev.screenRect.bottom = std::max(prev.screenRect.bottom, cur.screenRect.bottom);
                            continue;
                        }
                    }
                }
            }
            merged.push_back(std::move(cur));
        }
        line.words = std::move(merged);
    }
}

std::string cleanLookupToken(const std::string& rawToken) {
    using namespace ocr_detail;
    if (rawToken.empty() || looksLikeMojibakeToken(rawToken)) return {};
    for (const auto& s : splitBoxSubTokens(rawToken, RectI{}, nullptr)) {
        if (s.script != TokenScript::None && !s.text.empty()) {
            return s.text;
        }
    }
    return {};
}

} // namespace hoverdict
