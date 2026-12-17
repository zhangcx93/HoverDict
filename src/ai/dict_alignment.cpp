#include "ai/ai_internal.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_set>

namespace hoverdict {

namespace {

using namespace ai_detail;

struct DictGlossCandidate {
    std::string text;
    size_t cps = 0;
    bool isExactDictEntry = true;
};

void collectCjkGlossPieces(const std::string& rawDef,
                           std::unordered_set<std::string>& seen,
                           std::vector<DictGlossCandidate>& out) {
    if (rawDef.empty()) return;

    // Strip parenthetical explanations like "(尤指...)" / "（用于...）" / "【...】"
    std::string cleaned;
    cleaned.reserve(rawDef.size());
    int parenDepth = 0;
    for (size_t pos = 0; pos < rawDef.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(rawDef, pos);
        if (cp == '(' || cp == '[' || cp == '<' || cp == 0xFF08 || cp == 0x3010) { ++parenDepth; continue; }
        if (cp == ')' || cp == ']' || cp == '>' || cp == 0xFF09 || cp == 0x3011) { if (parenDepth > 0) --parenDepth; continue; }
        if (parenDepth == 0) cleaned.append(rawDef, b0, pos - b0);
    }

    auto pushPiece = [&](std::string piece) {
        piece = stripLeadingPosPrefix(piece, /*knownPosOnly=*/false);
        while (!piece.empty() && (static_cast<unsigned char>(piece.front()) <= 0x20 ||
                                  piece.front() == '~' || piece.front() == '-' ||
                                  piece.front() == ':' || piece.front() == ';')) {
            piece.erase(piece.begin());
        }
        while (!piece.empty() && (static_cast<unsigned char>(piece.back()) <= 0x20 ||
                                  piece.back() == '.' || piece.back() == ',' || piece.back() == ';' ||
                                  piece.back() == ':' || piece.back() == '!')) {
            piece.pop_back();
        }
        if (piece.empty()) return;

        size_t pos = 0, cjkCount = 0;
        while (pos < piece.size()) {
            uint32_t cp = decodeUtf8Codepoint(piece, pos);
            if (isCjkIdeographCp(cp) || isKanaCp(cp)) ++cjkCount;
            else return;
        }
        if (cjkCount == 0 || cjkCount > 6) return;
        if (cjkCount == 1 && isCjkSingleParticle(piece)) return;
        if (seen.insert(piece).second) out.push_back({ piece, cjkCount, true });
        if (cjkCount >= 3) {
            std::string stem = stripTrailingCjkModifier(piece);
            if (stem != piece && !stem.empty() && seen.insert(stem).second) {
                out.push_back({ stem, cjkCount - 1, false });
            }
        }
    };

    size_t segStart = 0;
    for (size_t pos = 0; pos < cleaned.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(cleaned, pos);
        if (cp == ';' || cp == ',' || cp == '/' || cp == '\n' || cp == '\r' || cp == '|' ||
            cp == 0xFF1B || cp == 0xFF0C || cp == 0xFF1A || cp == 0x3001 || cp == 0x3002) {
            if (b0 > segStart) pushPiece(cleaned.substr(segStart, b0 - segStart));
            segStart = pos;
        }
    }
    if (cleaned.size() > segStart) pushPiece(cleaned.substr(segStart));
}

std::vector<DictGlossCandidate> extractCjkGlossesFromDict(const DictEntry& entry) {
    std::vector<DictGlossCandidate> out;
    if (!entry.found) return out;
    std::unordered_set<std::string> seen;

    auto ingestSenses = [&](const std::vector<DictSense>& senses) {
        size_t limit = std::min<size_t>(senses.size(), 10);
        for (size_t i = 0; i < limit; ++i) {
            collectCjkGlossPieces(!senses[i].zh.empty() ? senses[i].zh : senses[i].en, seen, out);
        }
    };
    ingestSenses(entry.senses);
    for (const auto& blk : entry.dictBlocks) {
        ingestSenses(blk.senses);
        if (out.size() >= 48) break;
    }
    return out;
}

} // namespace

void augmentWordAlignmentsWithDict(
    const HighlightedText& sentence,
    const HighlightedText& translation,
    const std::function<DictEntry(const std::string&)>& dictLookup,
    std::vector<WordAlignment>& alignments) {
    using namespace ai_detail;
    if (!dictLookup || sentence.text.empty() || translation.text.empty()) return;

    const bool srcIsCjk = isUnspacedDominantUtf8(sentence.text);
    const bool tgtHasCjk = tokenHasCjkOrKana(translation.text);
    // Focus dictionary alignment on cross-script Latin -> CJK pairs where lexical gloss lookup
    // has high precision and near-zero false positives.
    if (srcIsCjk || !tgtHasCjk) return;

    std::vector<uint8_t> srcClaimed(sentence.text.size(), 0);
    std::vector<uint8_t> tgtClaimed(translation.text.size(), 0);
    for (const auto& a : alignments) {
        for (const auto& sp : a.sourceSpans) markSpanClaimed(srcClaimed, sp);
        for (const auto& sp : a.translationSpans) markSpanClaimed(tgtClaimed, sp);
    }
    for (const auto& sp : sentence.highlights) markSpanClaimed(srcClaimed, sp);
    for (const auto& sp : translation.highlights) markSpanClaimed(tgtClaimed, sp);

    auto expectedTgtRel = [&](const TextSpan& srcSp) -> double {
        const double srcMid = static_cast<double>(srcSp.start) + srcSp.length * 0.5;
        const double srcRel = srcMid / static_cast<double>(sentence.text.size());
        double leftDist = 1e18, rightDist = 1e18;
        double leftTgtRel = -1.0, rightTgtRel = -1.0;
        const double trLen = static_cast<double>(translation.text.size());
        for (const auto& a : alignments) {
            if (a.sourceSpans.empty() || a.translationSpans.empty()) continue;
            const auto& as = a.sourceSpans[0];
            const auto& at = a.translationSpans[0];
            double aMid = static_cast<double>(as.start) + as.length * 0.5;
            double tRel = (static_cast<double>(at.start) + at.length * 0.5) / trLen;
            if (aMid <= srcMid && (srcMid - aMid) < leftDist) { leftDist = srcMid - aMid; leftTgtRel = tRel; }
            if (aMid >= srcMid && (aMid - srcMid) < rightDist) { rightDist = aMid - srcMid; rightTgtRel = tRel; }
        }
        if (leftTgtRel >= 0.0 && rightTgtRel >= 0.0) return 0.5 * (leftTgtRel + rightTgtRel);
        if (leftTgtRel >= 0.0) return leftTgtRel;
        if (rightTgtRel >= 0.0) return rightTgtRel;
        return srcRel;
    };

    struct SrcWord {
        TextSpan span;
        std::string text;
        std::string lower;
        bool stopword = false;
    };
    std::vector<SrcWord> words;
    auto isWordChar = [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '\'' || c == '-' || c >= 0x80;
    };
    for (size_t i = 0; i < sentence.text.size(); ) {
        unsigned char c = static_cast<unsigned char>(sentence.text[i]);
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80)) { ++i; continue; }
        size_t s = i;
        while (i < sentence.text.size() && isWordChar(static_cast<unsigned char>(sentence.text[i]))) ++i;
        size_t e = i;
        while (e > s && (sentence.text[e - 1] == '-' || sentence.text[e - 1] == '\'')) --e;
        if (e <= s) continue;
        std::string tok = sentence.text.substr(s, e - s);
        std::string low = toLowerAscii(tok);
        words.push_back({ { s, e - s }, std::move(tok), low, isEnglishDictSkipStopword(low) });
    }
    if (words.empty()) return;

    struct DictMatchCand {
        TextSpan srcSpan;
        TextSpan tgtSpan;
        double score = 0.0;
    };

    auto findBestDictMatchForQuery = [&](const TextSpan& srcSpan,
                                         const std::string& query,
                                         size_t minCjkCps,
                                         double bonus,
                                         std::vector<DictMatchCand>& outCands) {
        DictEntry de = dictLookup(query);
        if (!de.found) return;
        auto glosses = extractCjkGlossesFromDict(de);
        if (glosses.empty()) return;

        const double expRel = expectedTgtRel(srcSpan);
        const double trLen = static_cast<double>(translation.text.size());

        for (const auto& g : glosses) {
            if (g.cps < minCjkCps) continue;
            size_t pos = 0;
            while ((pos = translation.text.find(g.text, pos)) != std::string::npos) {
                TextSpan cand{ pos, g.text.size() };
                pos += g.text.size();
                if (isSpanClaimed(tgtClaimed, cand) || isWholeSentenceBloated(translation.text, cand)) continue;

                // Optionally include immediately adjacent unclaimed trailing modifier (的/地) if g.cps >= 2
                if (g.cps >= 2 && cand.start + cand.length + 3 <= translation.text.size()) {
                    const char* tail = translation.text.c_str() + cand.start + cand.length;
                    if (std::memcmp(tail, "\xE7\x9A\x84", 3) == 0 || std::memcmp(tail, "\xE5\x9C\xB0", 3) == 0) {
                        TextSpan ext{ cand.start, cand.length + 3 };
                        if (!isSpanClaimed(tgtClaimed, ext) && !isWholeSentenceBloated(translation.text, ext)) cand = ext;
                    }
                }

                double tRel = (static_cast<double>(cand.start) + cand.length * 0.5) / trLen;
                double score = bonus + (g.isExactDictEntry ? 100.0 : 92.0) +
                               static_cast<double>(g.cps) * 28.0 - std::fabs(tRel - expRel) * 18.0;
                if (g.cps == 1) score -= 35.0;
                outCands.push_back({ srcSpan, cand, score });
            }
        }
    };

    auto commitMatches = [&](std::vector<DictMatchCand>& cands) {
        std::stable_sort(cands.begin(), cands.end(), [](const DictMatchCand& a, const DictMatchCand& b) {
            return a.score > b.score;
        });
        for (const auto& c : cands) {
            if (isSpanClaimed(srcClaimed, c.srcSpan) || isSpanClaimed(tgtClaimed, c.tgtSpan)) continue;
            markSpanClaimed(srcClaimed, c.srcSpan);
            markSpanClaimed(tgtClaimed, c.tgtSpan);
            alignments.push_back(WordAlignment{ { c.srcSpan }, { c.tgtSpan } });
        }
    };

    // Pass 1: Adjacent 2-word compounds (e.g. "cherry blossoms" -> "樱花")
    std::vector<DictMatchCand> compoundCands;
    for (size_t i = 0; i + 1 < words.size(); ++i) {
        if (words[i].stopword || words[i + 1].stopword) continue;
        const size_t gapStart = words[i].span.start + words[i].span.length;
        const size_t gapEnd = words[i + 1].span.start;
        if (gapEnd <= gapStart || gapEnd - gapStart > 2 || !gapIsOnlySpace(sentence.text, gapStart, gapEnd)) continue;
        TextSpan pairSpan{ words[i].span.start, (words[i + 1].span.start + words[i + 1].span.length) - words[i].span.start };
        if (isSpanClaimed(srcClaimed, pairSpan)) continue;

        size_t before = compoundCands.size();
        findBestDictMatchForQuery(pairSpan, words[i].text + " " + words[i + 1].text, 2, 45.0, compoundCands);
        if (compoundCands.size() == before && words[i + 1].lower.size() > 3 && words[i + 1].lower.back() == 's') {
            findBestDictMatchForQuery(pairSpan, words[i].text + " " + words[i + 1].text.substr(0, words[i + 1].text.size() - 1),
                                      2, 45.0, compoundCands);
        }
    }
    commitMatches(compoundCands);

    // Pass 2: Unclaimed single content words (longest exact gloss matches win first)
    std::vector<DictMatchCand> singleCands;
    for (const auto& w : words) {
        if (w.stopword || w.text.size() < 2 || isSpanClaimed(srcClaimed, w.span)) continue;
        findBestDictMatchForQuery(w.span, w.text, 1, 0.0, singleCands);
    }
    commitMatches(singleCands);

    sortAlignmentsBySourceStart(alignments);
}

} // namespace hoverdict
