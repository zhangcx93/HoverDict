#include "ai/ai_internal.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hoverdict::ai_detail {

namespace {

bool hasLetterOrDigitUtf8(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isUnicodeLetterCp(cp) || isCjkIdeographCp(cp) || isKanaCp(cp) ||
            isHangulCp(cp) || isUnspacedBrahmicCp(cp) || (cp >= '0' && cp <= '9')) {
            return true;
        }
    }
    return false;
}

} // namespace

std::string cleanAlignmentPiece(const std::string& raw) {
    if (raw.empty()) return {};
    std::string s = trimHighlightText(parseHighlightMarkers(raw).text);
    if (s.empty() || countMeaningfulCps(s) == 0 || !hasLetterOrDigitUtf8(s)) return {};
    return s;
}

bool isWholeSentenceBloated(const std::string& fullText, const TextSpan& sp) {
    if (fullText.empty() || sp.length == 0 || sp.start >= fullText.size()) return true;
    const size_t clampedLen = std::min(sp.length, fullText.size() - sp.start);
    const std::string sub = fullText.substr(sp.start, clampedLen);
    const size_t fullCps = countMeaningfulCps(fullText);
    const size_t subCps = countMeaningfulCps(sub);
    if (subCps == 0 || !hasLetterOrDigitUtf8(sub)) return true;
    if (tokenHasUnspacedScript(fullText)) {
        if (subCps <= 3) return false;
        if (fullCps >= 8 && subCps * 100 >= fullCps * 85) return true;
        if (fullCps >= 5 && subCps >= fullCps) return true;
    } else {
        const size_t subWords = countWordTokens(sub);
        if (subWords <= 1) return false;
        const size_t fullWords = countWordTokens(fullText);
        if (fullWords >= 4 && subCps * 100 >= fullCps * 85) return true;
        if (fullWords >= 3 && subCps >= fullCps) return true;
    }
    return false;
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

bool gapIsOnlySpace(const std::string& text, size_t aEnd, size_t bStart) {
    if (bStart <= aEnd) return true;
    if (bStart > text.size()) return false;
    size_t pos = aEnd;
    while (pos < bStart) {
        uint32_t cp = decodeUtf8Codepoint(text, pos);
        if (cp != ' ' && cp != '\t' && cp != 0x00A0 && cp != 0x3000) return false;
    }
    return true;
}

void sortAlignmentsBySourceStart(std::vector<WordAlignment>& alignments) {
    std::sort(alignments.begin(), alignments.end(), [](const WordAlignment& a, const WordAlignment& b) {
        size_t sa = a.sourceSpans.empty() ? 0 : a.sourceSpans[0].start;
        size_t sb = b.sourceSpans.empty() ? 0 : b.sourceSpans[0].start;
        return sa < sb;
    });
}

std::vector<WordAlignment> mergeAlignmentLists(const std::string& sentenceText,
                                               const std::string& translationText,
                                               std::vector<WordAlignment> primary,
                                               const std::vector<WordAlignment>& secondary) {
    std::vector<uint8_t> srcUsed(sentenceText.size(), 0);
    std::vector<uint8_t> tgtUsed(translationText.size(), 0);
    auto markAll = [](std::vector<uint8_t>& mask, const std::vector<TextSpan>& spans) {
        for (const auto& sp : spans) markSpanClaimed(mask, sp);
    };
    auto anyUsed = [](const std::vector<uint8_t>& mask, const std::vector<TextSpan>& spans) {
        for (const auto& sp : spans) if (isSpanClaimed(mask, sp)) return true;
        return false;
    };
    for (const auto& a : primary) {
        markAll(srcUsed, a.sourceSpans);
        markAll(tgtUsed, a.translationSpans);
    }
    for (const auto& a : secondary) {
        if (!anyUsed(srcUsed, a.sourceSpans) && !anyUsed(tgtUsed, a.translationSpans)) {
            markAll(srcUsed, a.sourceSpans);
            markAll(tgtUsed, a.translationSpans);
            primary.push_back(a);
        }
    }
    sortAlignmentsBySourceStart(primary);
    return primary;
}

namespace {

// Splits discontinuous ellipsis pieces such as "both ... and", "ne ... pas", "在...中", "not~at all".
std::vector<std::string> splitEllipsisParts(const std::string& piece) {
    std::vector<std::string> parts;
    if (piece.empty()) return parts;
    size_t segStart = 0;
    auto pushSeg = [&](size_t s, size_t e) {
        if (e <= s) return;
        std::string cleaned = cleanAlignmentPiece(piece.substr(s, e - s));
        if (!cleaned.empty()) parts.push_back(std::move(cleaned));
    };

    for (size_t pos = 0; pos < piece.size(); ) {
        const size_t b0 = pos;
        if (b0 + 2 < piece.size() && piece[b0] == '.' && piece[b0 + 1] == '.' && piece[b0 + 2] == '.') {
            pos = b0 + 3;
            while (pos < piece.size() && piece[pos] == '.') ++pos;
            pushSeg(segStart, b0);
            segStart = pos;
            continue;
        }
        const uint32_t cp = decodeUtf8Codepoint(piece, pos);
        if (cp == 0x2026) {
            while (pos < piece.size()) {
                size_t probe = pos;
                if (decodeUtf8Codepoint(piece, probe) != 0x2026) break;
                pos = probe;
            }
            pushSeg(segStart, b0);
            segStart = pos;
        } else if ((cp == '~' || cp == 0xFF5E) && b0 > 0 && pos < piece.size()) {
            pushSeg(segStart, b0);
            segStart = pos;
        }
    }
    pushSeg(segStart, piece.size());
    return parts;
}

// Unicode-script equivalence fallback for Traditional/Simplified Han variants.
std::vector<TextSpan> findHanVariantNormalizedSpans(const std::string& haystack,
                                                    const std::string& needle) {
    std::vector<TextSpan> out;
    if (haystack.empty() || needle.empty()) return out;

    auto mapCp = [](uint32_t cp) -> char32_t {
        if (cp >= 0x3400 && cp <= 0x9FFF) {
            return static_cast<char32_t>(platform::toSimplifiedChineseCodepoint(cp));
        }
        return static_cast<char32_t>(toLowerCodepoint(cp, false));
    };

    std::u32string normNeedle;
    for (size_t pos = 0; pos < needle.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(needle, pos);
        if (!isFlexibleSeparatorCp(cp)) normNeedle.push_back(mapCp(cp));
    }
    if (normNeedle.empty()) return out;

    std::u32string normHay;
    std::vector<size_t> origStarts, origEnds;
    normHay.reserve(haystack.size());
    origStarts.reserve(haystack.size());
    origEnds.reserve(haystack.size());
    for (size_t pos = 0; pos < haystack.size(); ) {
        const size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(haystack, pos);
        if (isFlexibleSeparatorCp(cp)) continue;
        normHay.push_back(mapCp(cp));
        origStarts.push_back(b0);
        origEnds.push_back(pos);
    }

    size_t searchPos = 0;
    while ((searchPos = normHay.find(normNeedle, searchPos)) != std::u32string::npos) {
        const size_t s = origStarts[searchPos];
        const size_t e = origEnds[searchPos + normNeedle.size() - 1];
        if (e > s) out.push_back({ s, e - s });
        searchPos += std::max<size_t>(1, normNeedle.size());
    }
    return out;
}

// Universal script-agnostic candidate finder: exact/flexible Unicode match first, then Han variant
// normalization when Han characters are present, and minimal 1-char boundary trim on unspaced spans.
std::vector<TextSpan> findTargetCandidatesUniversal(const std::string& transText,
                                                    const std::string& cleanT) {
    auto cands = findAllFlexibleSpans(transText, cleanT);
    if (!cands.empty()) return cands;

    if (tokenHasCjkOrKana(cleanT)) {
        cands = findHanVariantNormalizedSpans(transText, cleanT);
        if (!cands.empty()) return cands;

        // If LLM included 1 extra trailing/leading unspaced character not matching verbatim, try trimming 1 cp
        const size_t nCps = countUtf8Codepoints(cleanT);
        if (nCps >= 2) {
            size_t lastStart = cleanT.size() - 1;
            while (lastStart > 0 && (static_cast<unsigned char>(cleanT[lastStart]) & 0xC0) == 0x80) --lastStart;
            if (lastStart > 0) {
                cands = findAllFlexibleSpans(transText, cleanT.substr(0, lastStart));
                if (!cands.empty()) return cands;
            }
        }
        if (nCps >= 3) {
            size_t firstEnd = 0;
            (void)decodeUtf8Codepoint(cleanT, firstEnd);
            if (firstEnd < cleanT.size()) {
                cands = findAllFlexibleSpans(transText, cleanT.substr(firstEnd));
                if (!cands.empty()) return cands;
            }
        }
    }
    return cands;
}

std::vector<TextSpan> subtractClaimedBytesUtf8(const std::string& text,
                                               const std::vector<uint8_t>& claimed,
                                               const TextSpan& cand) {
    std::vector<TextSpan> out;
    if (cand.start >= text.size() || cand.length == 0) return out;
    const size_t candEnd = std::min(text.size(), cand.start + cand.length);
    size_t pos = cand.start;
    size_t runStart = std::string::npos;

    auto flushRun = [&](size_t runEnd) {
        if (runStart == std::string::npos || runEnd <= runStart) return;
        size_t ts = runStart, te = runEnd;
        trimHighlightSpanBounds(text, ts, te);
        if (te > ts) {
            const std::string sub = text.substr(ts, te - ts);
            if (countMeaningfulCps(sub) >= 1 && hasLetterOrDigitUtf8(sub)) {
                out.push_back({ ts, te - ts });
            }
        }
        runStart = std::string::npos;
    };

    while (pos < candEnd) {
        const size_t b0 = pos;
        (void)decodeUtf8Codepoint(text, pos);
        const size_t b1 = std::min(pos, candEnd);
        bool cpClaimed = false;
        for (size_t k = b0; k < b1 && k < claimed.size(); ++k) {
            if (claimed[k] != 0) { cpClaimed = true; break; }
        }
        if (!cpClaimed) {
            if (runStart == std::string::npos) runStart = b0;
        } else {
            flushRun(b0);
        }
    }
    flushRun(candEnd);
    return out;
}

bool trySplitDiscontinuousInText(const std::string& haystack,
                                 const std::string& piece,
                                 std::vector<std::string>& outParts) {
    outParts.clear();
    if (haystack.empty() || piece.empty()) return false;

    auto findOrderedPairGap = [&](const std::string& left, const std::string& right,
                                  size_t maxGapBytes, size_t& outBestGap) -> bool {
        auto lSpans = findTargetCandidatesUniversal(haystack, left);
        if (lSpans.empty()) return false;
        auto rSpans = findTargetCandidatesUniversal(haystack, right);
        if (rSpans.empty()) return false;
        bool found = false;
        size_t bestGap = static_cast<size_t>(-1);
        for (const auto& ls : lSpans) {
            const size_t lEnd = ls.start + ls.length;
            for (const auto& rs : rSpans) {
                if (rs.start <= lEnd) continue;
                const size_t gap = rs.start - lEnd;
                if (gap <= maxGapBytes && gap < bestGap) { bestGap = gap; found = true; }
            }
        }
        if (found) outBestGap = bestGap;
        return found;
    };

    if (tokenHasUnspacedScript(piece)) {
        std::vector<size_t> cpBounds{ 0 };
        for (size_t pos = 0; pos < piece.size(); ) {
            (void)decodeUtf8Codepoint(piece, pos);
            cpBounds.push_back(pos);
        }
        const size_t nCps = cpBounds.size() - 1;
        if (nCps < 3 || nCps > 8) return false;

        size_t bestSplit = 0, bestScore = static_cast<size_t>(-1);
        for (size_t k = 1; k < nCps; ++k) {
            const size_t leftCps = k, rightCps = nCps - k;
            if (nCps >= 4 && (leftCps < 2 || rightCps < 2)) continue;
            const size_t maxGap = (leftCps >= 2 && rightCps >= 2) ? 36 : 18;
            size_t gap = 0;
            if (findOrderedPairGap(piece.substr(0, cpBounds[k]), piece.substr(cpBounds[k]), maxGap, gap)) {
                size_t balPen = (leftCps > rightCps ? (leftCps - rightCps) : (rightCps - leftCps)) * 4;
                if (gap + balPen < bestScore) { bestScore = gap + balPen; bestSplit = k; }
            }
        }
        if (bestSplit > 0) {
            outParts.push_back(piece.substr(0, cpBounds[bestSplit]));
            outParts.push_back(piece.substr(cpBounds[bestSplit]));
            return true;
        }
        return false;
    }

    size_t sp = piece.find(' ');
    if (sp != std::string::npos && piece.find(' ', sp + 1) == std::string::npos) {
        std::string lp = trimAscii(piece.substr(0, sp));
        std::string rp = trimAscii(piece.substr(sp + 1));
        size_t gap = 0;
        if (lp.size() >= 2 && rp.size() >= 2 && findOrderedPairGap(lp, rp, 24, gap)) {
            outParts.push_back(std::move(lp));
            outParts.push_back(std::move(rp));
            return true;
        }
    }
    return false;
}

bool isVerbatimAutoAlignCandidate(const std::string& tok, size_t tokStart, bool mixedScripts) {
    if (tok.size() < 2) return false;
    bool hasDigit = false, hasUpper = false, hasNonInitialUpper = false, hasSep = false;
    size_t letters = 0, digits = 0;
    for (size_t i = 0; i < tok.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(tok[i]);
        if (c >= '0' && c <= '9') { hasDigit = true; ++digits; }
        else if (c >= 'A' && c <= 'Z') {
            hasUpper = true;
            if (i > 0) hasNonInitialUpper = true;
            ++letters;
        } else if (c >= 'a' && c <= 'z') ++letters;
        else if (c == '_' || c == '-') hasSep = true;
    }
    if (letters == 0 && digits == 0) return false;
    return (hasDigit && (digits + letters) >= 2) || (hasNonInitialUpper && letters >= 2) ||
           (hasSep && letters >= 3) || (mixedScripts && letters >= 2) || (hasUpper && tokStart > 0 && letters >= 3);
}

size_t spanOverlapBytes(const TextSpan& a, const TextSpan& b) {
    const size_t s = std::max(a.start, b.start);
    const size_t e = std::min(a.start + a.length, b.start + b.length);
    return (e > s) ? (e - s) : 0;
}

bool spansEqual(const TextSpan& a, const TextSpan& b) {
    return a.start == b.start && a.length == b.length;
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

// Language-agnostic ratio guard: rejects mapping a single word to a whole clause or bundling an entire
// multi-word clause onto a tiny fragment, without hardcoding any language's articles or particles.
bool isAlignmentPairOutlier(const std::string& cleanS,
                            const std::string& cleanT,
                            size_t sentLen,
                            size_t trLen) {
    if (!hasLetterOrDigitUtf8(cleanS) || !hasLetterOrDigitUtf8(cleanT)) return true;

    const size_t sWords = countWordTokens(cleanS);
    const size_t tWords = countWordTokens(cleanT);
    const size_t sCps = countMeaningfulCps(cleanS);
    const size_t tCps = countMeaningfulCps(cleanT);
    const bool sUnspaced = tokenHasUnspacedScript(cleanS);
    const bool tUnspaced = tokenHasUnspacedScript(cleanT);

    if (sWords == 1 && !sUnspaced) {
        if (tUnspaced && tCps >= 9 && trLen >= 28 && cleanT.size() * 10 >= trLen * 35 / 10) return true;
        if (!tUnspaced && tWords >= 6 && trLen >= 28 && cleanT.size() * 10 >= trLen * 35 / 10) return true;
    }
    // Reject giant multi-word clause chunks regardless of whether the target script uses spaces.
    if (!sUnspaced && sWords >= 4 && sentLen >= 24) return true;
    if (sUnspaced && sCps >= 10 && sentLen >= 48 && cleanS.size() * 10 >= sentLen * 4) return true;
    if (!tUnspaced && tWords >= 5 && trLen >= 36 && cleanT.size() * 10 >= trLen * 4) return true;
    return false;
}

} // namespace
} // namespace hoverdict::ai_detail

namespace hoverdict {

bool backfillTranslationHighlightFromAlignments(
    const HighlightedText& sentence,
    HighlightedText& translation,
    const std::vector<WordAlignment>& alignments,
    std::string* ioContextMeaning) {
    bool filledHl = false;
    if (!sentence.text.empty() && !translation.text.empty() &&
        !sentence.highlights.empty() && translation.highlights.empty() && !alignments.empty()) {
        const TextSpan& selSrc = sentence.highlights[0];
        if (selSrc.length > 0) {
            int bestIdx = -1;
            size_t bestOv = 0;
            size_t bestSpanLen = static_cast<size_t>(-1);
            for (size_t i = 0; i < alignments.size(); ++i) {
                if (alignments[i].translationSpans.empty()) continue;
                for (const auto& sp : alignments[i].sourceSpans) {
                    const size_t ov = ai_detail::spanOverlapBytes(sp, selSrc);
                    if (ov > 0 && (ov > bestOv || (ov == bestOv && sp.length < bestSpanLen))) {
                        bestOv = ov;
                        bestSpanLen = sp.length;
                        bestIdx = static_cast<int>(i);
                    }
                }
            }
            if (bestIdx >= 0) {
                translation.highlights = alignments[static_cast<size_t>(bestIdx)].translationSpans;
                filledHl = !translation.highlights.empty();
            }
        }
    }
    if (ioContextMeaning && ioContextMeaning->empty() && !translation.highlights.empty()) {
        const auto& sp = translation.highlights[0];
        if (sp.start + sp.length <= translation.text.size()) {
            *ioContextMeaning = trimAscii(translation.text.substr(sp.start, sp.length));
        }
    }
    return filledHl;
}

std::vector<WordAlignment> resolveWordAlignments(
    const HighlightedText& sentence,
    const HighlightedText& translation,
    const std::vector<std::pair<std::string, std::string>>& rawPairs,
    bool preferPhase1Highlight) {
    using namespace ai_detail;
    std::vector<WordAlignment> out;
    if (sentence.text.empty() || translation.text.empty()) return out;

    // 0) Expand discontinuous ellipsis tokens ("both...and", "在...中", etc.) into separate sub-pairs
    struct ExpandedPair {
        std::string s;
        std::string t;
        int originGroup = -1;
    };
    std::vector<ExpandedPair> expandedPairs;
    expandedPairs.reserve(rawPairs.size() + 4);
    int nextOriginGroup = 0;
    for (const auto& kv : rawPairs) {
        auto sParts = splitEllipsisParts(kv.first);
        auto tParts = splitEllipsisParts(kv.second);
        if (sParts.empty() || tParts.empty()) continue;

        if (tParts.size() == 1 && findTargetCandidatesUniversal(translation.text, tParts[0]).empty()) {
            std::vector<std::string> splitT;
            if (trySplitDiscontinuousInText(translation.text, tParts[0], splitT)) tParts = std::move(splitT);
        }
        if (sParts.size() == 1 && findAllFlexibleSpans(sentence.text, sParts[0]).empty()) {
            std::vector<std::string> splitS;
            if (trySplitDiscontinuousInText(sentence.text, sParts[0], splitS)) sParts = std::move(splitS);
        }

        const int grp = nextOriginGroup++;
        if (sParts.size() == 1 && tParts.size() == 1) {
            expandedPairs.push_back({ std::move(sParts[0]), std::move(tParts[0]), grp });
        } else if (sParts.size() == tParts.size()) {
            for (size_t k = 0; k < sParts.size(); ++k) expandedPairs.push_back({ sParts[k], tParts[k], grp });
        } else if (sParts.size() == 1) {
            for (const auto& tp : tParts) expandedPairs.push_back({ sParts[0], tp, grp });
        } else if (tParts.size() == 1) {
            for (const auto& sp : sParts) expandedPairs.push_back({ sp, tParts[0], grp });
        } else {
            for (const auto& tp : tParts) expandedPairs.push_back({ sParts[0], tp, grp });
            for (size_t k = 1; k < sParts.size(); ++k) expandedPairs.push_back({ sParts[k], tParts[0], grp });
        }
    }

    struct ProvisionalItem {
        TextSpan srcSpan{};
        std::string cleanT;
        std::vector<TextSpan> tgtCands;
        bool hasTgt = false;
        std::vector<TextSpan> tgtSpans;
        int originGroup = -1;
    };

    // 1) Resolve source spans monotonically left-to-right
    std::vector<uint8_t> srcClaimed(sentence.text.size(), 0);
    std::vector<TextSpan> usedSrcSpans;
    std::vector<ProvisionalItem> items;
    items.reserve(expandedPairs.size());
    size_t srcCursor = 0;

    for (const auto& kv : expandedPairs) {
        const std::string& cleanS = kv.s;
        const std::string& cleanT = kv.t;
        if (isAlignmentPairOutlier(cleanS, cleanT, sentence.text.size(), translation.text.size())) continue;

        auto allSrc = findAllFlexibleSpans(sentence.text, cleanS);
        std::vector<TextSpan> unclaimed, exactReused, nestedSmaller;
        for (const auto& sp : allSrc) {
            if (isWholeSentenceBloated(sentence.text, sp)) continue;
            if (!isSpanClaimed(srcClaimed, sp)) {
                unclaimed.push_back(sp);
            } else {
                bool isExact = false, isStrictlySmallerOverlap = false;
                for (const auto& u : usedSrcSpans) {
                    if (spansEqual(u, sp)) { isExact = true; break; }
                    if (spanOverlapBytes(u, sp) > 0 && sp.length < u.length) isStrictlySmallerOverlap = true;
                }
                if (isExact) exactReused.push_back(sp);
                else if (isStrictlySmallerOverlap) nestedSmaller.push_back(sp);
            }
        }

        TextSpan chosenSrc{};
        bool foundSrc = false;
        if (!unclaimed.empty()) {
            bool foundAfter = false;
            size_t bestIdx = 0, bestDist = static_cast<size_t>(-1);
            for (size_t i = 0; i < unclaimed.size(); ++i) {
                if (unclaimed[i].start >= srcCursor) {
                    size_t d = unclaimed[i].start - srcCursor;
                    if (!foundAfter || d < bestDist) { foundAfter = true; bestDist = d; bestIdx = i; }
                } else if (!foundAfter) {
                    size_t d = srcCursor - unclaimed[i].start;
                    if (d < bestDist) { bestDist = d; bestIdx = i; }
                }
            }
            chosenSrc = unclaimed[bestIdx];
            foundSrc = true;
            markSpanClaimed(srcClaimed, chosenSrc);
            usedSrcSpans.push_back(chosenSrc);
            if (chosenSrc.start >= srcCursor || items.empty()) srcCursor = chosenSrc.start + chosenSrc.length;
        } else if (!exactReused.empty() || !nestedSmaller.empty()) {
            const auto& reusePool = !exactReused.empty() ? exactReused : nestedSmaller;
            size_t bestIdx = 0, bestDist = static_cast<size_t>(-1);
            for (size_t i = 0; i < reusePool.size(); ++i) {
                size_t d = (reusePool[i].start >= srcCursor)
                    ? (reusePool[i].start - srcCursor) : (srcCursor - reusePool[i].start);
                if (d < bestDist) { bestDist = d; bestIdx = i; }
            }
            chosenSrc = reusePool[bestIdx];
            foundSrc = true;
            if (exactReused.empty()) usedSrcSpans.push_back(chosenSrc);
        }
        if (!foundSrc) continue;

        auto tgtCands = findTargetCandidatesUniversal(translation.text, cleanT);
        std::vector<TextSpan> validTgt;
        validTgt.reserve(tgtCands.size());
        for (const auto& sp : tgtCands) {
            if (!isWholeSentenceBloated(translation.text, sp)) validTgt.push_back(sp);
        }
        if (validTgt.empty()) continue;

        items.push_back({ chosenSrc, cleanT, std::move(validTgt), false, {}, kv.originGroup });
    }

    std::stable_sort(items.begin(), items.end(), [](const ProvisionalItem& a, const ProvisionalItem& b) {
        return a.srcSpan.start < b.srcSpan.start;
    });

    // 2) Two-pass target resolution (selected anchor -> shortest unique -> neighbor-guided disambiguation)
    std::vector<uint8_t> tgtClaimed(translation.text.size(), 0);
    std::vector<TextSpan> usedTgtSpans;

    const bool hasSelectedPair = !sentence.highlights.empty() && !translation.highlights.empty();
    const TextSpan selSrc = hasSelectedPair ? sentence.highlights[0] : TextSpan{};
    const TextSpan selTgt = hasSelectedPair ? translation.highlights[0] : TextSpan{};

    auto lockTargets = [&](size_t idx, const std::vector<TextSpan>& spans, bool markClaimed) {
        if (spans.empty()) return;
        items[idx].hasTgt = true;
        items[idx].tgtSpans = spans;
        if (markClaimed) {
            for (const auto& sp : spans) {
                markSpanClaimed(tgtClaimed, sp);
                usedTgtSpans.push_back(sp);
            }
        }
    };
    auto lockTarget = [&](size_t idx, const TextSpan& sp) { lockTargets(idx, { sp }, true); };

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
            if (!locked && preferPhase1Highlight && ov * 2 >= selSrc.length &&
                std::abs(static_cast<int>(items[i].srcSpan.length) - static_cast<int>(selSrc.length)) <= 3 &&
                !isSpanClaimed(tgtClaimed, selTgt)) {
                lockTarget(i, selTgt);
            }
        }
    }

    std::vector<size_t> uniqueOrder;
    uniqueOrder.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        if (!items[i].hasTgt && items[i].tgtCands.size() == 1) uniqueOrder.push_back(i);
    }
    std::stable_sort(uniqueOrder.begin(), uniqueOrder.end(), [&](size_t a, size_t b) {
        return items[a].tgtCands[0].length < items[b].tgtCands[0].length;
    });
    for (size_t i : uniqueOrder) {
        const auto& cand = items[i].tgtCands[0];
        if (!isSpanClaimed(tgtClaimed, cand)) lockTarget(i, cand);
    }

    auto itemTgtCenter = [&](size_t j) -> double {
        const auto& sp = items[j].tgtSpans[0];
        return static_cast<double>(sp.start) + sp.length * 0.5;
    };

    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].hasTgt) continue;

        std::vector<TextSpan> unclaimed, exactReused, partialOverlap;
        for (const auto& cand : items[i].tgtCands) {
            if (!isSpanClaimed(tgtClaimed, cand)) {
                unclaimed.push_back(cand);
            } else {
                bool isExact = false;
                for (const auto& u : usedTgtSpans) if (spansEqual(u, cand)) { isExact = true; break; }
                (isExact ? exactReused : partialOverlap).push_back(cand);
            }
        }

        const bool usingPartial = unclaimed.empty() && exactReused.empty();
        const auto& pool = !unclaimed.empty() ? unclaimed : (!exactReused.empty() ? exactReused : partialOverlap);
        if (pool.empty()) continue;

        std::vector<double> neighborCenters;
        const size_t myStart = items[i].srcSpan.start;
        const size_t myEnd = items[i].srcSpan.start + items[i].srcSpan.length;
        for (size_t j = i; j-- > 0; ) {
            const size_t jEnd = items[j].srcSpan.start + items[j].srcSpan.length;
            if (myStart > jEnd && myStart - jEnd > 14) break;
            if (items[j].hasTgt) { neighborCenters.push_back(itemTgtCenter(j)); break; }
        }
        for (size_t j = i + 1; j < items.size(); ++j) {
            if (items[j].srcSpan.start > myEnd && items[j].srcSpan.start - myEnd > 14) break;
            if (items[j].hasTgt) { neighborCenters.push_back(itemTgtCenter(j)); break; }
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

        if (!usingPartial) {
            lockTarget(i, pool[bestIdx]);
        } else {
            auto remainder = subtractClaimedBytesUtf8(translation.text, tgtClaimed, pool[bestIdx]);
            if (!remainder.empty()) lockTargets(i, remainder, true);
            else lockTargets(i, { pool[bestIdx] }, false);
        }
    }

    // 3) Build output alignments:
    //    - Always merge pairs sharing the identical source span (e.g. 1-to-2 split target frames like "amidst" -> "在"..."中").
    //    - Merge pairs sharing the identical target span ONLY when they came from the same expanded discontinuous source pair
    //      (e.g. "was|discovered" -> "被发现了") OR when their source spans are immediately adjacent and stay concise
    //      (e.g. "She" + "remained" -> "kaldı"), never gluing distant unrelated words across the sentence.
    auto addUniqueSpan = [](std::vector<TextSpan>& vec, const TextSpan& sp) {
        for (const auto& existing : vec) if (spansEqual(existing, sp)) return;
        vec.push_back(sp);
    };
    auto canMergeAdjacentSrc = [&](const std::vector<TextSpan>& existing, const TextSpan& cand) -> bool {
        bool touches = false;
        size_t minS = cand.start, maxE = cand.start + cand.length;
        for (const auto& sp : existing) {
            minS = std::min(minS, sp.start);
            maxE = std::max(maxE, sp.start + sp.length);
            const size_t spEnd = sp.start + sp.length;
            const size_t cEnd = cand.start + cand.length;
            if ((cand.start >= spEnd && gapIsOnlySpace(sentence.text, spEnd, cand.start)) ||
                (sp.start >= cEnd && gapIsOnlySpace(sentence.text, cEnd, sp.start)) ||
                spanOverlapBytes(sp, cand) > 0) {
                touches = true;
            }
        }
        if (!touches || maxE <= minS || maxE > sentence.text.size()) return false;
        const std::string combined = sentence.text.substr(minS, maxE - minS);
        return tokenHasUnspacedScript(combined)
            ? (countMeaningfulCps(combined) <= 6)
            : (countWordTokens(combined) <= 3);
    };
    std::vector<int> outOriginGroup;
    outOriginGroup.reserve(items.size());
    for (const auto& it : items) {
        if (!it.hasTgt || it.tgtSpans.empty()) continue;
        int mergeIdx = -1;
        for (size_t k = 0; k < out.size(); ++k) {
            bool sharesSrc = false, sharesTgt = false;
            for (const auto& sp : out[k].sourceSpans) if (spansEqual(sp, it.srcSpan)) { sharesSrc = true; break; }
            if (it.tgtSpans.size() == 1) {
                for (const auto& sp : out[k].translationSpans) {
                    if (spansEqual(sp, it.tgtSpans[0])) { sharesTgt = true; break; }
                }
            }
            const bool allowedTgtMerge = sharesTgt &&
                ((it.originGroup >= 0 && outOriginGroup[k] == it.originGroup) ||
                 canMergeAdjacentSrc(out[k].sourceSpans, it.srcSpan));
            if (sharesSrc || allowedTgtMerge) { mergeIdx = static_cast<int>(k); break; }
        }
        if (mergeIdx >= 0) {
            addUniqueSpan(out[mergeIdx].sourceSpans, it.srcSpan);
            for (const auto& tsp : it.tgtSpans) addUniqueSpan(out[mergeIdx].translationSpans, tsp);
        } else {
            out.push_back(WordAlignment{ { it.srcSpan }, it.tgtSpans });
            outOriginGroup.push_back(it.originGroup);
        }
    }

    for (auto& a : out) {
        normalizeAndCoalesceSpans(sentence.text, a.sourceSpans);
        normalizeAndCoalesceSpans(translation.text, a.translationSpans);
    }

    // 3.5) Deterministic recovery for preserved verbatim tokens (numbers, acronyms, code IDs, @handles, #tags)
    {
        std::vector<uint8_t> finalSrcClaimed(sentence.text.size(), 0);
        std::vector<uint8_t> finalTgtClaimed(translation.text.size(), 0);
        for (const auto& a : out) {
            for (const auto& sp : a.sourceSpans) markSpanClaimed(finalSrcClaimed, sp);
            for (const auto& sp : a.translationSpans) markSpanClaimed(finalTgtClaimed, sp);
        }
        if (hasSelectedPair) {
            markSpanClaimed(finalSrcClaimed, selSrc);
            markSpanClaimed(finalTgtClaimed, selTgt);
        }

        const bool mixedScripts = (tokenHasCjkOrKana(sentence.text) != tokenHasCjkOrKana(translation.text));
        auto isTokBody = [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '-';
        };
        for (size_t i = 0; i < sentence.text.size(); ) {
            unsigned char c = static_cast<unsigned char>(sentence.text[i]);
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) { ++i; continue; }
            size_t s = i;
            while (i < sentence.text.size() && isTokBody(static_cast<unsigned char>(sentence.text[i]))) ++i;
            size_t e = i;
            while (e > s && (sentence.text[e - 1] == '-' || sentence.text[e - 1] == '_')) --e;
            if (e <= s) continue;
            TextSpan srcSp{ s, e - s };
            if (isSpanClaimed(finalSrcClaimed, srcSp) || isWholeSentenceBloated(sentence.text, srcSp)) continue;

            std::string tok = sentence.text.substr(s, e - s);
            if (!isVerbatimAutoAlignCandidate(tok, s, mixedScripts)) continue;

            auto cands = findAllFlexibleSpans(translation.text, tok);
            std::string lowTok = toLowerAscii(tok);
            std::vector<TextSpan> validUnclaimed;
            for (const auto& cand : cands) {
                if (isSpanClaimed(finalTgtClaimed, cand) || isWholeSentenceBloated(translation.text, cand)) continue;
                if (toLowerAscii(translation.text.substr(cand.start, cand.length)) == lowTok) validUnclaimed.push_back(cand);
            }
            if (validUnclaimed.empty()) continue;

            const double srcRel = (static_cast<double>(s) + (e - s) * 0.5) / static_cast<double>(sentence.text.size());
            const double trLen = static_cast<double>(translation.text.size());
            size_t bestIdx = 0;
            double bestDist = 1e18;
            for (size_t k = 0; k < validUnclaimed.size(); ++k) {
                double mid = (static_cast<double>(validUnclaimed[k].start) + validUnclaimed[k].length * 0.5) / trLen;
                double d = std::fabs(mid - srcRel);
                if (d < bestDist) { bestDist = d; bestIdx = k; }
            }
            markSpanClaimed(finalSrcClaimed, srcSp);
            markSpanClaimed(finalTgtClaimed, validUnclaimed[bestIdx]);
            out.push_back(WordAlignment{ { srcSp }, { validUnclaimed[bestIdx] } });
        }
    }

    // 4) Ensure default selected word has an alignment entry
    if (hasSelectedPair) {
        int coveredIdx = -1;
        size_t bestOv = 0;
        for (size_t k = 0; k < out.size(); ++k) {
            for (const auto& sp : out[k].sourceSpans) {
                size_t ov = spanOverlapBytes(sp, selSrc);
                if (ov * 2 >= selSrc.length && ov > bestOv) { bestOv = ov; coveredIdx = static_cast<int>(k); }
            }
        }
        if (coveredIdx < 0) {
            out.push_back(WordAlignment{ sentence.highlights, translation.highlights });
        } else if (preferPhase1Highlight) {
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

    sortAlignmentsBySourceStart(out);
    return out;
}

} // namespace hoverdict
