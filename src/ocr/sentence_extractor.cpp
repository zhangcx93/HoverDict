#include "ocr/ocr_internal.h"

#include <cmath>
#include <limits>

namespace hoverdict {

OcrHit extractHoveredWordAndSentence(const std::vector<OcrLineBox>& lines,
                                     int cursorX, int cursorY, uint32_t dpi,
                                     const WordExistsFn& isKnownWord,
                                     const OcrPickupOptions& opts) {
    using namespace ocr_detail;
    OcrHit hit;
    if (lines.empty()) return hit;

    const ScriptPrefs prefs = ScriptPrefs::fromOptions(opts);
    const float scale = static_cast<float>(dpi) / 96.0f;
    const int padX = std::max(3, static_cast<int>(std::round(5.0f * scale)));
    const int maxPadY = std::max(3, static_cast<int>(std::round(4.0f * scale)));
    const int minPadY = std::max(2, static_cast<int>(std::round(2.5f * scale)));

    int bestLine = -1, bestWord = -1, bestExactArea = std::numeric_limits<int>::max();
    BoxPickResult bestPick;
    double bestDistSq = std::numeric_limits<double>::max();
    bool exactHit = false, insideNonLookupBox = false;

    // Pass 1: exact bounding-box hit & substantive non-prioritized occupancy check
    for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
        const auto& line = lines[li];
        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            const auto& w = line.words[wi];
            if (!w.screenRect.contains(cursorX, cursorY, 0, 0)) continue;
            BoxPickResult pick = pickTokenInWordBox(w, cursorX, prefs, isKnownWord);
            if (pick.found) {
                int area = std::max(1, pick.wordRect.width()) * std::max(1, pick.wordRect.height());
                if (!exactHit || area < bestExactArea) {
                    bestLine = li; bestWord = wi; bestPick = std::move(pick);
                    bestDistSq = 0.0; exactHit = true; bestExactArea = area;
                }
            } else if (pick.substantiveNonPrioritized || isSubstantiveNonLookupToken(w.text)) {
                insideNonLookupBox = true;
            }
        }
    }
    if (!exactHit && insideNonLookupBox) return hit;

    // Pass 2: tight hover-margin fallback (never jumping vertically across a line gap)
    if (!exactHit) {
        std::vector<int> cursorRowLines;
        for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
            const auto& r = lines[li].screenRect;
            if (!r.empty() && cursorY >= r.top && cursorY <= r.bottom) cursorRowLines.push_back(li);
        }
        auto blockedByDifferentRow = [&](int candLi) {
            const auto& candR = lines[candLi].screenRect;
            if (cursorY >= candR.top && cursorY <= candR.bottom) return false;
            for (int rowLi : cursorRowLines) {
                const auto& rowR = lines[rowLi].screenRect;
                if (rowR.bottom < candR.top || rowR.top > candR.bottom) return true;
            }
            return false;
        };
        for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
            const auto& line = lines[li];
            if (blockedByDifferentRow(li)) continue;
            if (!line.screenRect.empty() &&
                (cursorY < line.screenRect.top - maxPadY || cursorY > line.screenRect.bottom + maxPadY)) continue;
            for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
                BoxPickResult pick = pickTokenInWordBox(line.words[wi], cursorX, prefs, isKnownWord);
                if (!pick.found) continue;
                const int wordH = std::max(8, pick.wordRect.height());
                const int padBottom = std::min(maxPadY, std::max(minPadY, static_cast<int>(std::round(wordH * 0.35))));
                const int topBound = std::min(pick.wordRect.top - padBottom,
                                              line.screenRect.empty() ? (pick.wordRect.top - padBottom)
                                                                      : (line.screenRect.top - minPadY));
                if (cursorX >= pick.wordRect.left - padX && cursorX <= pick.wordRect.right + padX &&
                    cursorY >= topBound && cursorY <= pick.wordRect.bottom + padBottom) {
                    double d = pointToRectDistSq(cursorX, cursorY, pick.wordRect);
                    if (d < bestDistSq) {
                        bestLine = li; bestWord = wi; bestPick = std::move(pick); bestDistSq = d;
                    }
                }
            }
        }
    }

    if (bestLine < 0 || bestWord < 0 || !bestPick.found || isGarbledOcrLine(lines[bestLine])) return hit;
    if (bestPick.script == TokenScript::Latin &&
        isSuspectLatinHallucination(bestPick.word, lines[bestLine], isKnownWord)) {
        return hit;
    }

    // CJK multi-character compound grouping
    int cjkSpanStart = bestWord, cjkSpanEnd = bestWord;
    bool groupedCjk = false;
    const auto& matchedWord = lines[bestLine].words[bestWord];
    if (bestPick.script == TokenScript::Cjk && isPureCjkToken(matchedWord.text)) {
        const auto& bw = lines[bestLine].words;
        const int lineH = std::max(10, lines[bestLine].screenRect.height());
        const int maxCjkGap = std::max(4, static_cast<int>(std::round(lineH * 0.45)));

        int runL = bestWord, runR = bestWord;
        while (runL > 0 && isPureCjkToken(bw[runL - 1].text)) {
            int gap = bw[runL].screenRect.left - bw[runL - 1].screenRect.right;
            if (gap > maxCjkGap || gap < -lineH) break;
            --runL;
        }
        while (runR + 1 < static_cast<int>(bw.size()) && isPureCjkToken(bw[runR + 1].text)) {
            int gap = bw[runR + 1].screenRect.left - bw[runR].screenRect.right;
            if (gap > maxCjkGap || gap < -lineH) break;
            ++runR;
        }
        auto concatSpan = [&](int a, int b) {
            std::string s;
            for (int k = a; k <= b; ++k) s += bw[k].text;
            return s;
        };

        bool foundDictCompound = false;
        if (isKnownWord) {
            for (int len = 4; len >= 2 && !foundDictCompound; --len) {
                for (int s = std::max(runL, bestWord - len + 1); s <= std::min(bestWord, runR - len + 1); ++s) {
                    std::string cand = concatSpan(s, s + len - 1);
                    if (isKnownWord(cand)) {
                        cjkSpanStart = s; cjkSpanEnd = s + len - 1;
                        bestPick.word = std::move(cand);
                        foundDictCompound = groupedCjk = true;
                        break;
                    }
                }
            }
        }
        if (!foundDictCompound) {
            int runLen = runR - runL + 1;
            if (runLen >= 2 && runLen <= 3 && countUtf8Codepoints(concatSpan(runL, runR)) <= 3) {
                cjkSpanStart = runL; cjkSpanEnd = runR;
                bestPick.word = concatSpan(runL, runR);
                groupedCjk = true;
            } else if (countUtf8Codepoints(bestPick.word) == 1) {
                hit.isProvisionalCjkChar = true;
            }
        }
        if (groupedCjk) {
            RectI u = bw[cjkSpanStart].screenRect;
            for (int k = cjkSpanStart + 1; k <= cjkSpanEnd; ++k) {
                u.left = std::min(u.left, bw[k].screenRect.left);
                u.top = std::min(u.top, bw[k].screenRect.top);
                u.right = std::max(u.right, bw[k].screenRect.right);
                u.bottom = std::max(u.bottom, bw[k].screenRect.bottom);
            }
            bestPick.wordRect = u;
        }
    }

    hit.found = true;
    hit.rawToken = groupedCjk ? bestPick.word : matchedWord.text;
    hit.word = bestPick.word;
    hit.wordRect = bestPick.wordRect;
    hit.lineWords = lines[bestLine].words;
    extractParagraphAndSentence(lines, bestLine, bestWord, cjkSpanStart, cjkSpanEnd,
                                groupedCjk, cursorX, cursorY, isKnownWord, hit);
    return hit;
}

} // namespace hoverdict
