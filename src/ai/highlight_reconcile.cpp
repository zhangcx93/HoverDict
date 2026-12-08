#include "ai/ai_internal.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hoverdict::ai_detail {

namespace {

struct PrimaryGloss {
    std::string text;
    bool isStem = false;
};

// Strips trailing CJK modifier particle (的/地/得) when >= 3 CJK chars.
std::string stripTrailingCjkModifier(const std::string& s) {
    if (s.size() < 9) return s;
    static constexpr const char* kSuffixes[] = { "\xE7\x9A\x84", "\xE5\x9C\xB0", "\xE5\xBE\x97" };
    for (const char* suf : kSuffixes) {
        if (s.compare(s.size() - 3, 3, suf) == 0) {
            std::string stem = s.substr(0, s.size() - 3);
            size_t pos = 0, cjk = 0;
            while (pos < stem.size()) {
                uint32_t cp = decodeUtf8Codepoint(stem, pos);
                if (isCjkIdeographCp(cp) || isKanaCp(cp) || isUnicodeLetterCp(cp)) ++cjk;
            }
            if (cjk >= 2) return stem;
        }
    }
    return s;
}

std::vector<PrimaryGloss> extractPrimaryGlosses(const std::string& contextMeaning) {
    std::vector<PrimaryGloss> exacts, stems;
    if (contextMeaning.empty()) return exacts;

    // Truncate before explanatory parenthetical notes '(' / '（' / '—'
    size_t headEnd = contextMeaning.size();
    for (size_t i = 0; i < contextMeaning.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(contextMeaning[i]);
        if (c == '(' ||
            (c == 0xEF && i + 2 < contextMeaning.size() &&
             static_cast<unsigned char>(contextMeaning[i + 1]) == 0xBC &&
             static_cast<unsigned char>(contextMeaning[i + 2]) == 0x88) ||
            (c == 0xE2 && i + 2 < contextMeaning.size() &&
             static_cast<unsigned char>(contextMeaning[i + 1]) == 0x80 &&
             static_cast<unsigned char>(contextMeaning[i + 2]) == 0x94)) {
            headEnd = i;
            break;
        }
    }
    std::string head = trimAscii(contextMeaning.substr(0, headEnd));
    if (head.empty()) return exacts;

    auto stripPosPrefix = [](std::string s) -> std::string {
        s = trimAscii(s);
        static constexpr const char* kPos[] = {
            "n.", "v.", "vt.", "vi.", "adj.", "adv.", "prep.", "conj.", "pron.", "a.", "num.", "int."
        };
        std::string low = toLowerAscii(s);
        for (const char* p : kPos) {
            size_t plen = std::strlen(p);
            if (low.size() > plen && low.compare(0, plen, p) == 0 &&
                (s[plen] == ' ' || static_cast<unsigned char>(s[plen]) >= 0x80)) {
                return trimAscii(s.substr(plen));
            }
        }
        return s;
    };

    auto isCommonStopWord = [](const std::string& low) -> bool {
        static constexpr const char* kStop[] = {
            "the", "and", "for", "with", "from", "that", "this", "are", "was", "were",
            "has", "have", "had", "not", "into", "onto", "over", "under", "can", "will"
        };
        for (const char* sw : kStop) if (low == sw) return true;
        return false;
    };

    std::vector<std::string> seenKeys;
    auto addGloss = [&](std::string tok, bool isStem) {
        tok = stripPosPrefix(tok);
        if (tok.empty()) return;
        size_t hs = 0, he = tok.size();
        trimHighlightSpanBounds(tok, hs, he);
        tok = tok.substr(hs, he - hs);
        if (tok.empty()) return;

        if (tokenHasCjkOrKana(tok)) {
            size_t cps = countMeaningfulCps(tok);
            if (cps < 2 || cps > 12) return;
        } else {
            size_t wcnt = countWordTokens(tok);
            if (wcnt == 0 || wcnt > 4) return;
            size_t letters = 0, p = 0;
            while (p < tok.size()) if (isUnicodeLetterCp(decodeUtf8Codepoint(tok, p))) ++letters;
            if (letters < 3 || (wcnt == 1 && isCommonStopWord(toLowerAscii(tok)))) return;
        }

        std::string key = buildCompactNormalizedKey(tok, false);
        if (key.empty() || std::find(seenKeys.begin(), seenKeys.end(), key) != seenKeys.end()) return;
        seenKeys.push_back(std::move(key));
        (isStem ? stems : exacts).push_back({ std::move(tok), isStem });
    };

    std::string cur;
    auto flushCur = [&]() {
        if (cur.empty()) return;
        std::string piece = trimAscii(cur);
        cur.clear();
        if (piece.empty()) return;
        addGloss(piece, false);
        if (tokenHasCjkOrKana(piece)) {
            std::string base = stripPosPrefix(piece);
            std::string stripped = stripTrailingCjkModifier(base);
            if (stripped != base) addGloss(stripped, true);
        }
    };

    for (size_t i = 0; i < head.size(); ) {
        unsigned char c = static_cast<unsigned char>(head[i]);
        if (c == ';' || c == ',' || c == '/' || c == '|') {
            flushCur(); ++i;
        } else if ((c == 0xEF && i + 2 < head.size() && static_cast<unsigned char>(head[i + 1]) == 0xBC &&
                    (static_cast<unsigned char>(head[i + 2]) == 0x9B || static_cast<unsigned char>(head[i + 2]) == 0x8C)) ||
                   (c == 0xE3 && i + 2 < head.size() && static_cast<unsigned char>(head[i + 1]) == 0x80 &&
                    static_cast<unsigned char>(head[i + 2]) == 0x81)) {
            flushCur(); i += 3;
        } else {
            cur.push_back(head[i++]);
        }
    }
    flushCur();

    exacts.insert(exacts.end(), stems.begin(), stems.end());
    return exacts;
}

bool isHighlightSupportedByGlosses(const std::string& hlText,
                                   const std::vector<PrimaryGloss>& primaryGlosses,
                                   const std::string& sourceWord) {
    std::string hlKey = buildCompactNormalizedKey(hlText, true);
    if (hlKey.empty()) return false;

    if (!sourceWord.empty()) {
        std::string swKey = buildCompactNormalizedKey(sourceWord, true);
        if (!swKey.empty() && (hlKey == swKey || isLemmaOfToken(swKey, hlKey) || isLemmaOfToken(hlKey, swKey))) {
            return true;
        }
    }

    const bool hlIsCjk = tokenHasCjkOrKana(hlKey);
    const size_t hlCps = countMeaningfulCps(hlKey);

    for (const auto& g : primaryGlosses) {
        std::string gKey = buildCompactNormalizedKey(g.text, true);
        if (gKey.empty()) continue;
        if (hlKey == gKey) return true;

        if (hlIsCjk && tokenHasCjkOrKana(gKey)) {
            if (hlCps >= 2 && (gKey.find(hlKey) != std::string::npos || hlKey.find(gKey) != std::string::npos)) {
                return true;
            }
            std::vector<uint32_t> hlChars, counted;
            for (size_t p = 0; p < hlKey.size(); ) {
                uint32_t cp = decodeUtf8Codepoint(hlKey, p);
                if (isCjkIdeographCp(cp)) hlChars.push_back(cp);
            }
            for (size_t p = 0; p < gKey.size(); ) {
                uint32_t cp = decodeUtf8Codepoint(gKey, p);
                if (!isCjkIdeographCp(cp)) continue;
                if (std::find(hlChars.begin(), hlChars.end(), cp) != hlChars.end() &&
                    std::find(counted.begin(), counted.end(), cp) == counted.end()) {
                    counted.push_back(cp);
                    if (counted.size() >= 2) return true;
                }
            }
        } else if (!hlIsCjk && !tokenHasCjkOrKana(gKey)) {
            if (hlCps >= 3 && (gKey.find(hlKey) != std::string::npos || hlKey.find(gKey) != std::string::npos)) {
                return true;
            }
            if (isLemmaOfToken(gKey, hlKey) || isLemmaOfToken(hlKey, gKey)) return true;
        }
    }
    return false;
}

} // namespace

std::string buildCompactNormalizedKey(const std::string& s, bool stripCjkMod) {
    std::string trimmed = trimAscii(s);
    if (trimmed.empty()) return {};
    size_t hs = 0, he = trimmed.size();
    trimHighlightSpanBounds(trimmed, hs, he);
    trimmed = trimmed.substr(hs, he - hs);
    if (trimmed.empty()) return {};

    const bool trMode = hasTurkishSpecificChars(trimmed);
    const bool isCjk = tokenHasCjkOrKana(trimmed);
    std::string out;
    out.reserve(trimmed.size());
    size_t pos = 0;
    while (pos < trimmed.size()) {
        uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
        if (isFlexibleSeparatorCp(cp)) {
            if (!isCjk && !out.empty() && out.back() != ' ') out.push_back(' ');
            continue;
        }
        encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), out);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (stripCjkMod && isCjk) out = stripTrailingCjkModifier(out);
    return out;
}

void reconcileTranslationHighlight(HighlightedText& trans,
                                   const std::string& hlField,
                                   const std::string& contextMeaning,
                                   const std::string& sourceWord,
                                   double srcRelPos) {
    if (trans.text.empty()) return;

    auto primaryGlosses = extractPrimaryGlosses(contextMeaning);

    bool hasGlossSpan = false;
    TextSpan glossSpan{};
    for (const auto& g : primaryGlosses) {
        if (findFlexibleSpanInText(trans.text, g.text, srcRelPos, glossSpan)) {
            hasGlossSpan = true;
            break;
        }
    }

    bool hasHlFieldSpan = false;
    TextSpan hlFieldSpan{};
    if (!hlField.empty()) {
        std::string clean = parseHighlightMarkers(hlField).text;
        size_t hs = 0, he = clean.size();
        trimHighlightSpanBounds(clean, hs, he);
        clean = clean.substr(hs, he - hs);
        if (!clean.empty()) hasHlFieldSpan = findFlexibleSpanInText(trans.text, clean, srcRelPos, hlFieldSpan);
    }

    bool hasSrcWordSpan = false;
    TextSpan srcWordSpan{};
    if (!sourceWord.empty()) {
        const size_t minCps = tokenHasCjkOrKana(sourceWord) ? 2 : 3;
        if (countMeaningfulCps(sourceWord) >= minCps) {
            hasSrcWordSpan = findFlexibleSpanInText(trans.text, sourceWord, srcRelPos, srcWordSpan);
        }
    }

    auto spanText = [&](const TextSpan& sp) -> std::string {
        if (sp.start >= trans.text.size()) return {};
        return trans.text.substr(sp.start, std::min(sp.length, trans.text.size() - sp.start));
    };

    auto isBloatedWrapper = [&](const TextSpan& outer, const TextSpan& inner) -> bool {
        if (inner.start < outer.start || inner.start + inner.length > outer.start + outer.length) return false;
        if (inner.start == outer.start && inner.length == outer.length) return false;
        std::string oTxt = spanText(outer), iTxt = spanText(inner);
        return tokenHasCjkOrKana(oTxt)
            ? (countMeaningfulCps(oTxt) >= countMeaningfulCps(iTxt) + 2)
            : (countWordTokens(oTxt) >= countWordTokens(iTxt) + 2);
    };

    if (trans.highlights.size() > 1) {
        if (hasGlossSpan) { trans.highlights = { glossSpan }; return; }
        std::vector<TextSpan> supported;
        for (const auto& sp : trans.highlights) {
            if (isHighlightSupportedByGlosses(spanText(sp), primaryGlosses, sourceWord)) supported.push_back(sp);
        }
        if (!supported.empty()) trans.highlights = std::move(supported);
        return;
    }

    if (trans.highlights.size() == 1) {
        const TextSpan inlineSpan = trans.highlights[0];
        const bool inlineSup = isHighlightSupportedByGlosses(spanText(inlineSpan), primaryGlosses, sourceWord);
        const bool hlFieldSup = hasHlFieldSpan &&
            isHighlightSupportedByGlosses(spanText(hlFieldSpan), primaryGlosses, sourceWord);

        if (!inlineSup) {
            if (hlFieldSup) trans.highlights = { hlFieldSpan };
            else if (hasGlossSpan) trans.highlights = { glossSpan };
            else if (hasSrcWordSpan) trans.highlights = { srcWordSpan };
            return;
        }
        if (hasGlossSpan && isBloatedWrapper(inlineSpan, glossSpan)) trans.highlights = { glossSpan };
        else if (hlFieldSup && isBloatedWrapper(inlineSpan, hlFieldSpan)) trans.highlights = { hlFieldSpan };
        return;
    }

    if (hasHlFieldSpan) {
        trans.highlights = {
            (isHighlightSupportedByGlosses(spanText(hlFieldSpan), primaryGlosses, sourceWord) || !hasGlossSpan)
                ? hlFieldSpan : glossSpan
        };
    } else if (hasGlossSpan) {
        trans.highlights = { glossSpan };
    } else if (hasSrcWordSpan) {
        trans.highlights = { srcWordSpan };
    }
}

namespace {

std::string cleanAlignmentPiece(const std::string& raw) {
    if (raw.empty()) return {};
    std::string s = parseHighlightMarkers(raw).text;
    size_t hs = 0, he = s.size();
    trimHighlightSpanBounds(s, hs, he);
    s = s.substr(hs, he - hs);
    if (s.empty() || countMeaningfulCps(s) == 0) return {};
    return s;
}

bool isWholeSentenceBloated(const std::string& fullText, const TextSpan& sp) {
    if (fullText.empty() || sp.length == 0 || sp.start >= fullText.size()) return true;
    const size_t clampedLen = std::min(sp.length, fullText.size() - sp.start);
    const std::string sub = fullText.substr(sp.start, clampedLen);
    const size_t fullCps = countMeaningfulCps(fullText);
    const size_t subCps = countMeaningfulCps(sub);
    if (subCps == 0) return true;
    if (tokenHasCjkOrKana(fullText)) {
        if (fullCps >= 8 && subCps * 100 >= fullCps * 85) return true;
        if (fullCps >= 4 && subCps >= fullCps) return true;
    } else {
        const size_t fullWords = countWordTokens(fullText);
        if (fullWords >= 4 && subCps * 100 >= fullCps * 85) return true;
        if (fullWords >= 2 && subCps >= fullCps) return true;
    }
    return false;
}

size_t spanOverlapBytes(const TextSpan& a, const TextSpan& b) {
    const size_t s = std::max(a.start, b.start);
    const size_t e = std::min(a.start + a.length, b.start + b.length);
    return (e > s) ? (e - s) : 0;
}

bool isSpanClaimed(const std::vector<uint8_t>& claimed, const TextSpan& sp) {
    const size_t end = std::min(claimed.size(), sp.start + sp.length);
    for (size_t i = sp.start; i < end; ++i) {
        if (claimed[i] != 0) return true;
    }
    return false;
}

void markSpanClaimed(std::vector<uint8_t>& claimed, const TextSpan& sp) {
    const size_t end = std::min(claimed.size(), sp.start + sp.length);
    for (size_t i = sp.start; i < end; ++i) claimed[i] = 1;
}

bool spansEqual(const TextSpan& a, const TextSpan& b) {
    return a.start == b.start && a.length == b.length;
}

bool gapIsOnlySpace(const std::string& text, size_t aEnd, size_t bStart) {
    if (bStart <= aEnd) return true;
    if (bStart > text.size()) return false;
    size_t i = aEnd;
    while (i < bStart) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == ' ' || c == '\t') { ++i; continue; }
        if (c == 0xC2 && i + 1 < bStart && static_cast<unsigned char>(text[i + 1]) == 0xA0) { i += 2; continue; }
        if (c == 0xE3 && i + 2 < bStart && static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            static_cast<unsigned char>(text[i + 2]) == 0x80) { i += 3; continue; }
        return false;
    }
    return true;
}

void normalizeAndCoalesceSpans(const std::string& text, std::vector<TextSpan>& spans) {
    if (spans.size() <= 1) return;
    std::sort(spans.begin(), spans.end(), [](const TextSpan& a, const TextSpan& b) {
        return (a.start != b.start) ? (a.start < b.start) : (a.length < b.length);
    });
    std::vector<TextSpan> merged;
    merged.reserve(spans.size());
    for (const auto& sp : spans) {
        if (sp.length == 0) continue;
        if (!merged.empty()) {
            auto& back = merged.back();
            const size_t backEnd = back.start + back.length;
            const size_t curEnd = sp.start + sp.length;
            if (sp.start <= backEnd || gapIsOnlySpace(text, backEnd, sp.start)) {
                back.length = std::max(backEnd, curEnd) - back.start;
                continue;
            }
        }
        merged.push_back(sp);
    }
    spans = std::move(merged);
}

} // namespace

std::string findAlignedTargetHintForWord(
    const HighlightedText& sentence,
    const std::string& targetWord,
    const std::vector<std::pair<std::string, std::string>>& rawPairs) {
    if (rawPairs.empty()) return {};

    std::string hlWord;
    if (!sentence.text.empty() && !sentence.highlights.empty()) {
        const auto& sp = sentence.highlights[0];
        if (sp.start + sp.length <= sentence.text.size()) {
            hlWord = sentence.text.substr(sp.start, sp.length);
        }
    }
    std::string kHl = buildCompactNormalizedKey(hlWord, false);
    std::string kW = buildCompactNormalizedKey(targetWord, false);
    if (kHl.empty() && kW.empty()) return {};

    for (const auto& kv : rawPairs) {
        std::string cleanS = cleanAlignmentPiece(kv.first);
        std::string cleanT = cleanAlignmentPiece(kv.second);
        if (cleanS.empty() || cleanT.empty()) continue;
        std::string kS = buildCompactNormalizedKey(cleanS, false);
        if (kS.empty()) continue;
        if ((!kHl.empty() && kS == kHl) || (!kW.empty() && kS == kW)) {
            return cleanT;
        }
    }
    return {};
}

} // namespace hoverdict::ai_detail

namespace hoverdict {

std::vector<WordAlignment> resolveWordAlignments(
    const HighlightedText& sentence,
    const HighlightedText& translation,
    const std::vector<std::pair<std::string, std::string>>& rawPairs) {
    using namespace ai_detail;
    std::vector<WordAlignment> out;
    if (sentence.text.empty() || translation.text.empty()) return out;

    struct ProvisionalItem {
        TextSpan srcSpan{};
        std::string cleanT;
        std::vector<TextSpan> tgtCands;
        bool hasTgt = false;
        TextSpan tgtSpan{};
    };

    // 1) Resolve source spans monotonically left-to-right (unclaimed first, exact-reuse fallback for 1-to-many)
    std::vector<uint8_t> srcClaimed(sentence.text.size(), 0);
    std::vector<TextSpan> usedSrcSpans;
    std::vector<ProvisionalItem> items;
    items.reserve(rawPairs.size());
    size_t srcCursor = 0;

    for (const auto& kv : rawPairs) {
        std::string cleanS = cleanAlignmentPiece(kv.first);
        std::string cleanT = cleanAlignmentPiece(kv.second);
        if (cleanS.empty() || cleanT.empty()) continue;

        auto allSrc = findAllFlexibleSpans(sentence.text, cleanS);
        std::vector<TextSpan> unclaimed, exactReused;
        for (const auto& sp : allSrc) {
            if (isWholeSentenceBloated(sentence.text, sp)) continue;
            if (!isSpanClaimed(srcClaimed, sp)) {
                unclaimed.push_back(sp);
            } else {
                for (const auto& u : usedSrcSpans) {
                    if (spansEqual(u, sp)) { exactReused.push_back(sp); break; }
                }
            }
        }

        TextSpan chosenSrc{};
        bool foundSrc = false;
        if (!unclaimed.empty()) {
            // Prefer first unclaimed occurrence at or after srcCursor; otherwise closest to srcCursor.
            bool foundAfter = false;
            size_t bestIdx = 0;
            size_t bestDist = static_cast<size_t>(-1);
            for (size_t i = 0; i < unclaimed.size(); ++i) {
                if (unclaimed[i].start >= srcCursor) {
                    size_t d = unclaimed[i].start - srcCursor;
                    if (!foundAfter || d < bestDist) {
                        foundAfter = true;
                        bestDist = d;
                        bestIdx = i;
                    }
                } else if (!foundAfter) {
                    size_t d = srcCursor - unclaimed[i].start;
                    if (d < bestDist) {
                        bestDist = d;
                        bestIdx = i;
                    }
                }
            }
            chosenSrc = unclaimed[bestIdx];
            foundSrc = true;
            markSpanClaimed(srcClaimed, chosenSrc);
            usedSrcSpans.push_back(chosenSrc);
            if (chosenSrc.start >= srcCursor || items.empty()) {
                srcCursor = chosenSrc.start + chosenSrc.length;
            }
        } else if (!exactReused.empty()) {
            size_t bestIdx = 0;
            size_t bestDist = static_cast<size_t>(-1);
            for (size_t i = 0; i < exactReused.size(); ++i) {
                size_t d = (exactReused[i].start >= srcCursor)
                    ? (exactReused[i].start - srcCursor) : (srcCursor - exactReused[i].start);
                if (d < bestDist) { bestDist = d; bestIdx = i; }
            }
            chosenSrc = exactReused[bestIdx];
            foundSrc = true;
        }
        if (!foundSrc) continue;

        auto tgtCands = findAllFlexibleSpans(translation.text, cleanT);
        if (tgtCands.empty() && tokenHasCjkOrKana(cleanT)) {
            std::string stripped = stripTrailingCjkModifier(cleanT);
            if (stripped != cleanT) tgtCands = findAllFlexibleSpans(translation.text, stripped);
        }
        std::vector<TextSpan> validTgt;
        validTgt.reserve(tgtCands.size());
        for (const auto& sp : tgtCands) {
            if (!isWholeSentenceBloated(translation.text, sp)) validTgt.push_back(sp);
        }
        if (validTgt.empty()) continue;

        items.push_back({ chosenSrc, std::move(cleanT), std::move(validTgt), false, {} });
    }

    // Sort provisional items by source position for clean neighbor-anchor disambiguation.
    std::stable_sort(items.begin(), items.end(), [](const ProvisionalItem& a, const ProvisionalItem& b) {
        return a.srcSpan.start < b.srcSpan.start;
    });

    // 2) Two-pass target resolution:
    //    Pass A: Lock selected-word anchor and unique-match targets first.
    //    Pass B: Disambiguate repeated targets using adjacent locked neighbor anchors + relative position.
    std::vector<uint8_t> tgtClaimed(translation.text.size(), 0);
    std::vector<TextSpan> usedTgtSpans;

    const bool hasSelectedPair = !sentence.highlights.empty() && !translation.highlights.empty();
    const TextSpan selSrc = hasSelectedPair ? sentence.highlights[0] : TextSpan{};
    const TextSpan selTgt = hasSelectedPair ? translation.highlights[0] : TextSpan{};

    auto lockTarget = [&](size_t idx, const TextSpan& sp) {
        items[idx].hasTgt = true;
        items[idx].tgtSpan = sp;
        markSpanClaimed(tgtClaimed, sp);
        usedTgtSpans.push_back(sp);
    };

    // Pass A1: Selected-word anchor (keeps selected word consistent with reconciled translation highlight
    // and prevents a misplaced alignment target from merging into another word's legitimate target).
    if (hasSelectedPair) {
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].hasTgt) continue;
            const size_t ov = spanOverlapBytes(items[i].srcSpan, selSrc);
            if (ov == 0) continue;
            bool locked = false;
            for (const auto& cand : items[i].tgtCands) {
                if (!isSpanClaimed(tgtClaimed, cand) && spanOverlapBytes(cand, selTgt) > 0) {
                    lockTarget(i, cand);
                    locked = true;
                    break;
                }
            }
            if (!locked && ov * 2 >= selSrc.length &&
                std::abs(static_cast<int>(items[i].srcSpan.length) - static_cast<int>(selSrc.length)) <= 3 &&
                !isSpanClaimed(tgtClaimed, selTgt)) {
                lockTarget(i, selTgt);
            }
        }
    }

    // Pass A2: Unique-candidate targets
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].hasTgt || items[i].tgtCands.size() != 1) continue;
        const auto& cand = items[i].tgtCands[0];
        if (!isSpanClaimed(tgtClaimed, cand)) {
            lockTarget(i, cand);
        }
    }

    // Pass B: Disambiguate remaining items
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].hasTgt) continue;

        std::vector<TextSpan> unclaimed, exactReused;
        for (const auto& cand : items[i].tgtCands) {
            if (!isSpanClaimed(tgtClaimed, cand)) {
                unclaimed.push_back(cand);
            } else {
                for (const auto& u : usedTgtSpans) {
                    if (spansEqual(u, cand)) { exactReused.push_back(cand); break; }
                }
            }
        }

        const auto& pool = !unclaimed.empty() ? unclaimed : exactReused;
        if (pool.empty()) continue;

        // Collect nearby locked source-neighbor target centers (handles local phrase reordering cleanly).
        std::vector<double> neighborCenters;
        const size_t myStart = items[i].srcSpan.start;
        const size_t myEnd = items[i].srcSpan.start + items[i].srcSpan.length;
        for (size_t j = i; j-- > 0; ) {
            const size_t jEnd = items[j].srcSpan.start + items[j].srcSpan.length;
            if (myStart > jEnd && myStart - jEnd > 14) break;
            if (items[j].hasTgt) {
                neighborCenters.push_back(static_cast<double>(items[j].tgtSpan.start) + items[j].tgtSpan.length * 0.5);
                break;
            }
        }
        for (size_t j = i + 1; j < items.size(); ++j) {
            if (items[j].srcSpan.start > myEnd && items[j].srcSpan.start - myEnd > 14) break;
            if (items[j].hasTgt) {
                neighborCenters.push_back(static_cast<double>(items[j].tgtSpan.start) + items[j].tgtSpan.length * 0.5);
                break;
            }
        }

        const double srcRel = (static_cast<double>(items[i].srcSpan.start) + items[i].srcSpan.length * 0.5) /
                              static_cast<double>(sentence.text.size());
        const double trLen = static_cast<double>(translation.text.size());

        size_t bestIdx = 0;
        double bestScore = 1e18;
        for (size_t c = 0; c < pool.size(); ++c) {
            const double cMid = static_cast<double>(pool[c].start) + pool[c].length * 0.5;
            double score = 0.0;
            if (!neighborCenters.empty()) {
                double minD = 1e18;
                for (double nc : neighborCenters) minD = std::min(minD, std::fabs(cMid - nc) / trLen);
                score = minD + 0.12 * std::fabs(cMid / trLen - srcRel);
            } else {
                score = std::fabs(cMid / trLen - srcRel);
            }
            if (score < bestScore) { bestScore = score; bestIdx = c; }
        }
        lockTarget(i, pool[bestIdx]);
    }

    // 3) Build output alignments, merging pairs that share an identical source or target span (1-to-many / many-to-1)
    auto addUniqueSpan = [](std::vector<TextSpan>& vec, const TextSpan& sp) {
        for (const auto& existing : vec) {
            if (spansEqual(existing, sp)) return;
        }
        vec.push_back(sp);
    };

    for (const auto& it : items) {
        if (!it.hasTgt) continue;
        int mergeIdx = -1;
        for (size_t k = 0; k < out.size(); ++k) {
            bool sharesSrc = false, sharesTgt = false;
            for (const auto& sp : out[k].sourceSpans) if (spansEqual(sp, it.srcSpan)) { sharesSrc = true; break; }
            for (const auto& sp : out[k].translationSpans) if (spansEqual(sp, it.tgtSpan)) { sharesTgt = true; break; }
            if (sharesSrc || sharesTgt) { mergeIdx = static_cast<int>(k); break; }
        }
        if (mergeIdx >= 0) {
            addUniqueSpan(out[mergeIdx].sourceSpans, it.srcSpan);
            addUniqueSpan(out[mergeIdx].translationSpans, it.tgtSpan);
        } else {
            out.push_back(WordAlignment{ { it.srcSpan }, { it.tgtSpan } });
        }
    }

    for (auto& a : out) {
        normalizeAndCoalesceSpans(sentence.text, a.sourceSpans);
        normalizeAndCoalesceSpans(translation.text, a.translationSpans);
    }

    // 4) Guarantee default selected word is present and consistent with reconciled highlights
    if (hasSelectedPair) {
        int coveredIdx = -1;
        size_t bestOv = 0;
        for (size_t k = 0; k < out.size(); ++k) {
            for (const auto& sp : out[k].sourceSpans) {
                size_t ov = spanOverlapBytes(sp, selSrc);
                if (ov * 2 >= selSrc.length && ov > bestOv) {
                    bestOv = ov;
                    coveredIdx = static_cast<int>(k);
                }
            }
        }
        if (coveredIdx < 0) {
            out.push_back(WordAlignment{ sentence.highlights, translation.highlights });
        } else {
            auto& entry = out[coveredIdx];
            bool tgtOverlaps = false;
            for (const auto& sp : entry.translationSpans) {
                if (spanOverlapBytes(sp, selTgt) > 0) { tgtOverlaps = true; break; }
            }
            if (!tgtOverlaps && entry.sourceSpans.size() == 1 &&
                std::abs(static_cast<int>(entry.sourceSpans[0].length) - static_cast<int>(selSrc.length)) <= 3) {
                entry.translationSpans = translation.highlights;
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const WordAlignment& a, const WordAlignment& b) {
        size_t sa = a.sourceSpans.empty() ? 0 : a.sourceSpans[0].start;
        size_t sb = b.sourceSpans.empty() ? 0 : b.sourceSpans[0].start;
        return sa < sb;
    });

    return out;
}

} // namespace hoverdict
