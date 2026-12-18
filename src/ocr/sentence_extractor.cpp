#include "ocr/ocr_internal.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace hoverdict {

namespace ocr_detail {

// Purely geometric row coalescing: rejoins horizontal `OcrLineBox` segments that OCR split across
// inline `code` spans, font changes, or formulas on the same visual baseline, without crossing
// multi-column gutters or sidebars.
void coalesceSameRowLineFragments(const std::vector<OcrLineBox>& rawLines,
                                  int& ioBestLine, int& ioBestWord,
                                  int& ioCjkSpanStart, int& ioCjkSpanEnd,
                                  std::vector<OcrLineBox>& outLines) {
    if (rawLines.size() <= 1) {
        outLines = rawLines;
        return;
    }

    const int n = static_cast<int>(rawLines.size());
    std::vector<bool> unmergeable(n, false);
    for (int i = 0; i < n; ++i) {
        unmergeable[i] = rawLines[i].words.empty() || isGarbledOcrLine(rawLines[i]);
    }

    std::vector<int> order = sortOcrLineIndicesByReadingOrder(rawLines);

    std::vector<std::vector<int>> groups;
    groups.reserve(n);

    for (int idx : order) {
        if (unmergeable[idx]) {
            groups.push_back({ idx });
            continue;
        }
        const RectI& R = rawLines[idx].screenRect;
        const int hR = std::max(8, R.height());
        int attachGroup = -1;

        for (int gi = static_cast<int>(groups.size()) - 1; gi >= 0; --gi) {
            const int lastIdx = groups[gi].back();
            if (unmergeable[lastIdx]) continue;
            const RectI& L = rawLines[lastIdx].screenRect;
            if (L.bottom < R.top - hR * 2) break;

            const int hL = std::max(8, L.height());
            const int minH = std::min(hL, hR);
            const int maxH = std::max(hL, hR);
            if (maxH > static_cast<int>(std::round(minH * 1.60))) continue;

            const int ovY = std::min(L.bottom, R.bottom) - std::max(L.top, R.top);
            const int cyDiff2 = std::abs((L.top + L.bottom) - (R.top + R.bottom));
            if (ovY * 2 < minH || cyDiff2 > minH) continue;

            const int hgap = R.left - L.right;
            if (L.left >= R.left || hgap < -std::max(3, minH / 3)) continue;

            const bool inlineClose = (hgap <= static_cast<int>(std::round(minH * 1.75)));
            bool bridgedSameCol = false;
            if (!inlineClose && hgap <= static_cast<int>(std::round(minH * 6.5))) {
                const int rowTop = std::min(L.top, R.top);
                const int rowBot = std::max(L.bottom, R.bottom);
                for (int k = 0; k < n; ++k) {
                    if (k == lastIdx || k == idx || unmergeable[k]) continue;
                    const RectI& C = rawLines[k].screenRect;
                    if (C.top > rowBot + maxH * 3 || C.bottom < rowTop - maxH * 3) continue;
                    const int hC = std::max(8, C.height());
                    if (hC < static_cast<int>(minH * 0.55) || hC > static_cast<int>(maxH * 1.60)) continue;
                    if (C.left <= L.right + minH / 2 && C.right >= R.left - minH / 2) {
                        bridgedSameCol = true;
                        break;
                    }
                }
            }
            if (!inlineClose && !bridgedSameCol) continue;

            attachGroup = gi;
            break;
        }

        if (attachGroup >= 0) groups[attachGroup].push_back(idx);
        else groups.push_back({ idx });
    }

    outLines.clear();
    outLines.reserve(groups.size());
    int newBestLine = ioBestLine;

    for (size_t gi = 0; gi < groups.size(); ++gi) {
        auto& g = groups[gi];
        if (g.size() == 1) {
            if (g[0] == ioBestLine) newBestLine = static_cast<int>(gi);
            outLines.push_back(rawLines[g[0]]);
            continue;
        }
        std::sort(g.begin(), g.end(), [&](int a, int b) {
            return rawLines[a].screenRect.left < rawLines[b].screenRect.left;
        });
        OcrLineBox comb;
        int wordOffset = 0;
        for (size_t k = 0; k < g.size(); ++k) {
            const auto& part = rawLines[g[k]];
            if (g[k] == ioBestLine) {
                newBestLine = static_cast<int>(gi);
                ioBestWord += wordOffset;
                ioCjkSpanStart += wordOffset;
                ioCjkSpanEnd += wordOffset;
            }
            if (k == 0) {
                comb.screenRect = part.screenRect;
                comb.text = part.text;
            } else {
                comb.screenRect.left = std::min(comb.screenRect.left, part.screenRect.left);
                comb.screenRect.top = std::min(comb.screenRect.top, part.screenRect.top);
                comb.screenRect.right = std::max(comb.screenRect.right, part.screenRect.right);
                comb.screenRect.bottom = std::max(comb.screenRect.bottom, part.screenRect.bottom);
                if (!comb.text.empty() && !part.text.empty()) comb.text.push_back(' ');
                comb.text += part.text;
            }
            comb.words.insert(comb.words.end(), part.words.begin(), part.words.end());
            wordOffset += static_cast<int>(part.words.size());
        }
        outLines.push_back(std::move(comb));
    }
    ioBestLine = newBestLine;
}

} // namespace ocr_detail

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

    // CJK multi-character compound grouping (supports pure CJK boxes and outer-punct-wrapped edge boxes like 「現 / 地」)
    struct CjkBoxSlice {
        bool valid = false;
        bool hasLeadingWrap = false;
        bool hasTrailingWrap = false;
        std::string cjkText;
        RectI cjkRect{};
    };
    auto parseCjkBoxSlice = [&](const OcrWordBox& wb) -> CjkBoxSlice {
        CjkBoxSlice out;
        if (wb.text.empty()) return out;
        size_t pos = 0, cjkStart = std::string::npos, cjkEnd = 0;
        int state = 0; // 0=leading wrappers, 1=cjk run, 2=trailing wrappers
        while (pos < wb.text.size()) {
            size_t b0 = pos;
            uint32_t cp = decodeUtf8Codepoint(wb.text, pos);
            if (isCjkIdeographCp(cp)) {
                if (state == 2) return CjkBoxSlice{};
                if (state == 0) { cjkStart = b0; state = 1; }
                cjkEnd = pos;
            } else if (isOuterWrapperCodepoint(cp)) {
                if (state == 0) out.hasLeadingWrap = true;
                else { out.hasTrailingWrap = true; state = 2; }
            } else {
                return CjkBoxSlice{};
            }
        }
        if (cjkStart == std::string::npos || cjkEnd <= cjkStart) return CjkBoxSlice{};
        out.valid = true;
        out.cjkText = wb.text.substr(cjkStart, cjkEnd - cjkStart);
        out.cjkRect = wb.screenRect;
        if (out.hasLeadingWrap || out.hasTrailingWrap) {
            auto subs = splitBoxSubTokens(wb.text, wb.screenRect, nullptr);
            if (subs.size() == 1 && subs[0].script == TokenScript::Cjk && !subs[0].estRect.empty()) {
                out.cjkRect = subs[0].estRect;
            }
        }
        return out;
    };

    int cjkSpanStart = bestWord, cjkSpanEnd = bestWord;
    bool groupedCjk = false;
    const auto& matchedWord = lines[bestLine].words[bestWord];
    const CjkBoxSlice centerSlice = (bestPick.script == TokenScript::Cjk)
        ? parseCjkBoxSlice(matchedWord) : CjkBoxSlice{};
    if (bestPick.script == TokenScript::Cjk && centerSlice.valid) {
        const auto& bw = lines[bestLine].words;
        std::vector<CjkBoxSlice> slices(bw.size());
        for (size_t k = 0; k < bw.size(); ++k) slices[k] = parseCjkBoxSlice(bw[k]);
        const int lineH = std::max(10, lines[bestLine].screenRect.height());
        const int maxCjkGap = std::max(4, static_cast<int>(std::round(lineH * 0.45)));

        int runL = bestWord, runR = bestWord;
        while (runL > 0 && !slices[runL].hasLeadingWrap &&
               slices[runL - 1].valid && !slices[runL - 1].hasTrailingWrap) {
            int gap = bw[runL].screenRect.left - bw[runL - 1].screenRect.right;
            if (gap > maxCjkGap || gap < -lineH) break;
            --runL;
        }
        while (runR + 1 < static_cast<int>(bw.size()) && !slices[runR].hasTrailingWrap &&
               slices[runR + 1].valid && !slices[runR + 1].hasLeadingWrap) {
            int gap = bw[runR + 1].screenRect.left - bw[runR].screenRect.right;
            if (gap > maxCjkGap || gap < -lineH) break;
            ++runR;
        }
        auto concatSpan = [&](int a, int b) {
            std::string s;
            for (int k = a; k <= b; ++k) s += slices[k].cjkText;
            return s;
        };

        bool lineHasKana = (countScriptsUtf8(lines[bestLine].text).kana > 0);
        if (!lineHasKana) {
            for (const auto& lw : bw) {
                if (countScriptsUtf8(lw.text).kana > 0) { lineHasKana = true; break; }
            }
        }

        const std::string fullRunText = concatSpan(runL, runR);
        const size_t fullRunCps = countUtf8Codepoints(fullRunText);
        bool foundDictCompound = false;
        if (lineHasKana) {
            // In Japanese lines, Kanji compounds are short islands naturally delimited by Kana/punctuation
            // (e.g. 「現在地」の, マジで著作権的に). Never let a Chinese dictionary chop a 3-Kanji Japanese
            // compound like 現在地 into 2-char 現在; keep the Kana-bounded Kanji island (2..4 chars) intact!
            if (fullRunCps >= 2 && fullRunCps <= 4) {
                cjkSpanStart = runL; cjkSpanEnd = runR;
                bestPick.word = fullRunText;
                groupedCjk = true;
                foundDictCompound = (isKnownWord && isKnownWord(fullRunText));
                if (!foundDictCompound && fullRunCps >= 4) hit.isProvisionalCjkChar = true;
            } else if (fullRunCps == 1) {
                hit.isProvisionalCjkChar = true;
            }
        } else if (isKnownWord) {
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
        if (!lineHasKana && !foundDictCompound) {
            int runLen = runR - runL + 1;
            if (runLen >= 2 && runLen <= 3 && fullRunCps <= 3) {
                cjkSpanStart = runL; cjkSpanEnd = runR;
                bestPick.word = fullRunText;
                groupedCjk = true;
            } else if (countUtf8Codepoints(bestPick.word) == 1) {
                hit.isProvisionalCjkChar = true;
            }
        }
        if (groupedCjk) {
            RectI u = slices[cjkSpanStart].cjkRect;
            for (int k = cjkSpanStart + 1; k <= cjkSpanEnd; ++k) {
                const RectI& rk = slices[k].cjkRect;
                u.left = std::min(u.left, rk.left);
                u.top = std::min(u.top, rk.top);
                u.right = std::max(u.right, rk.right);
                u.bottom = std::max(u.bottom, rk.bottom);
            }
            bestPick.wordRect = u;
        }
    }

    hit.found = true;
    hit.rawToken = groupedCjk ? bestPick.word : matchedWord.text;
    hit.word = bestPick.word;
    hit.wordRect = bestPick.wordRect;
    std::vector<OcrLineBox> mergedLines;
    coalesceSameRowLineFragments(lines, bestLine, bestWord, cjkSpanStart, cjkSpanEnd, mergedLines);
    hit.lineWords = mergedLines[bestLine].words;
    extractParagraphAndSentence(mergedLines, bestLine, bestWord, cjkSpanStart, cjkSpanEnd,
                                groupedCjk, cursorX, cursorY, isKnownWord, hit);
    return hit;
}

} // namespace hoverdict
