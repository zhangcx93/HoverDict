#include "ocr/ocr_internal.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace hoverdict {

namespace ocr_detail {

bool isFuriganaAnnotationLine(const std::vector<OcrLineBox>& lines, int idx) {
    if (idx < 0 || idx >= static_cast<int>(lines.size())) return false;
    const auto& cand = lines[idx];
    if (cand.words.empty() || cand.screenRect.empty()) return false;

    ScriptCounts sc{};
    for (const auto& w : cand.words) {
        for (size_t pos = 0; pos < w.text.size(); ) {
            const uint32_t cp = decodeUtf8Codepoint(w.text, pos);
            if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == '.' || cp == '!' || cp == '?') {
                return false;
            }
            if (cp < 0x80 && isAsciiDigit(static_cast<char>(cp))) return false;
        }
        const ScriptCounts ws = countScriptsUtf8(w.text);
        sc.latin += ws.latin;
        sc.cjk += ws.cjk;
        sc.kana += ws.kana;
        sc.hangul += ws.hangul;
        sc.cyrillic += ws.cyrillic;
        sc.arabic += ws.arabic;
        sc.greek += ws.greek;
        sc.hebrew += ws.hebrew;
        sc.indic += ws.indic;
        sc.unspacedBrahmic += ws.unspacedBrahmic;
        sc.otherAlpha += ws.otherAlpha;
    }
    if (sc.kana == 0 || sc.kana != sc.total()) return false;

    const int hRuby = std::max(1, cand.screenRect.height());
    for (int hi = 0; hi < static_cast<int>(lines.size()); ++hi) {
        if (hi == idx) continue;
        const auto& host = lines[hi];
        if (host.words.empty() || host.screenRect.empty()) continue;
        const int hHost = host.screenRect.height();
        if (hHost < 12 || hRuby > static_cast<int>(std::lround(hHost * 0.56))) continue;

        const int vgap = host.screenRect.top - cand.screenRect.bottom;
        if (vgap < -static_cast<int>(std::lround(hHost * 0.35)) ||
            vgap > static_cast<int>(std::lround(hHost * 0.52))) {
            continue;
        }
        if (cand.screenRect.left < host.screenRect.left - hHost ||
            cand.screenRect.right > host.screenRect.right + hHost) {
            continue;
        }
        bool hostHasKanji = (countScriptsUtf8(host.text).cjk > 0);
        if (!hostHasKanji) {
            for (const auto& hw : host.words) {
                if (countScriptsUtf8(hw.text).cjk > 0) { hostHasKanji = true; break; }
            }
        }
        if (hostHasKanji) return true;
    }
    return false;
}

// Purely geometric row coalescing: rejoins horizontal `OcrLineBox` segments that OCR split across
// inline `code` spans, fullwidth CJK punctuation/space gaps, font changes, or formulas on the same
// visual baseline, without crossing multi-column gutters or sidebars.
void coalesceSameRowLineFragments(const std::vector<OcrLineBox>& rawLines,
                                  int& ioBestLine,
                                  int& ioBestWord,
                                  std::vector<OcrLineBox>& outLines) {
    if (rawLines.size() <= 1) {
        outLines = rawLines;
        return;
    }

    const int n = static_cast<int>(rawLines.size());
    std::vector<bool> unmergeable(static_cast<size_t>(n), false);
    for (int i = 0; i < n; ++i) {
        unmergeable[static_cast<size_t>(i)] =
            rawLines[i].words.empty() ||
            isGarbledOcrLine(rawLines[i]) ||
            (i != ioBestLine && isFuriganaAnnotationLine(rawLines, i));
    }

    std::vector<int> order = sortOcrLineIndicesByReadingOrder(rawLines);
    std::vector<std::vector<int>> groups;
    groups.reserve(static_cast<size_t>(n));

    for (int idx : order) {
        if (unmergeable[static_cast<size_t>(idx)]) {
            groups.push_back({ idx });
            continue;
        }
        const RectI& R = rawLines[idx].screenRect;
        const int hR = std::max(8, R.height());
        int attachGroup = -1;

        for (int gi = static_cast<int>(groups.size()) - 1; gi >= 0; --gi) {
            const int lastIdx = groups[static_cast<size_t>(gi)].back();
            if (unmergeable[static_cast<size_t>(lastIdx)]) continue;
            const RectI& L = rawLines[lastIdx].screenRect;
            if (L.bottom < R.top - hR * 2) break;

            const int hL = std::max(8, L.height());
            const int minH = std::min(hL, hR);
            const int maxH = std::max(hL, hR);
            if (maxH > static_cast<int>(std::round(minH * 2.15))) continue;

            const int ovY = std::min(L.bottom, R.bottom) - std::max(L.top, R.top);
            const int cyDiff2 = std::abs((L.top + L.bottom) - (R.top + R.bottom));
            if (ovY * 2 < minH || cyDiff2 > static_cast<int>(std::round(maxH * 0.85))) continue;

            const int hgap = R.left - L.right;
            if (L.left >= R.left || hgap < -std::max(3, minH / 3)) continue;

            const bool inlineClose = (hgap <= static_cast<int>(std::round(minH * 1.75)));
            bool bridgedSameCol = false;
            bool hasVerticalGutter = false;
            if (!inlineClose && hgap <= static_cast<int>(std::round(minH * 6.5))) {
                const int rowTop = std::min(L.top, R.top);
                const int rowBot = std::max(L.bottom, R.bottom);
                const int rowCy = (rowTop + rowBot) / 2;
                for (int k = 0; k < n; ++k) {
                    if (k == lastIdx || k == idx || unmergeable[static_cast<size_t>(k)]) continue;
                    const RectI& C = rawLines[k].screenRect;
                    if (C.top > rowBot + maxH * 4 || C.bottom < rowTop - maxH * 4) continue;
                    const int hC = std::max(8, C.height());
                    if (hC < static_cast<int>(minH * 0.45) || hC > static_cast<int>(maxH * 2.15)) continue;
                    if (C.left <= L.right + minH / 2 && C.right >= R.left - minH / 2) {
                        bridgedSameCol = true;
                        break;
                    }
                    const int cCy = (C.top + C.bottom) / 2;
                    if (std::abs(cCy - rowCy) > static_cast<int>(minH * 0.7)) {
                        const bool inLeftCol = (C.right <= R.left - minH / 4 && C.right >= L.left + minH);
                        const bool inRightCol = (C.left >= L.right + minH / 4 && C.left <= R.right - minH);
                        if (inLeftCol || inRightCol) hasVerticalGutter = true;
                    }
                }
            }

            // Rejoin same-baseline prose fragments split across wider fullwidth CJK punctuation/spaces (up to 4.2em)
            // whenever no vertical multi-column gutter separates the left and right spans.
            bool proseWideSameRow = false;
            if (!inlineClose && !bridgedSameCol && !hasVerticalGutter &&
                hgap <= static_cast<int>(std::round(minH * 4.2))) {
                const uint32_t lc = !L.empty() && !rawLines[lastIdx].words.empty()
                    ? lastCodepoint(rawLines[lastIdx].words.back().text) : 0;
                const uint32_t fc = !R.empty() && !rawLines[idx].words.empty()
                    ? firstCodepoint(rawLines[idx].words.front().text) : 0;
                proseWideSameRow = isUnspacedScriptCp(lc) || isUnspacedScriptCp(fc) ||
                                   isCjkOrFullwidthPunct(lc) || isCjkOrFullwidthPunct(fc) ||
                                   lc == ',' || lc == ';' || lc == ':' ||
                                   (fc < 0x80 && isAsciiLower(static_cast<char>(fc)));
            }

            if (!inlineClose && !bridgedSameCol && !proseWideSameRow) continue;

            attachGroup = gi;
            break;
        }

        if (attachGroup >= 0) groups[static_cast<size_t>(attachGroup)].push_back(idx);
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
            }
            if (k == 0) {
                comb.screenRect = part.screenRect;
                comb.text = part.text;
            } else {
                comb.screenRect.left = std::min(comb.screenRect.left, part.screenRect.left);
                comb.screenRect.top = std::min(comb.screenRect.top, part.screenRect.top);
                comb.screenRect.right = std::max(comb.screenRect.right, part.screenRect.right);
                comb.screenRect.bottom = std::max(comb.screenRect.bottom, part.screenRect.bottom);
                if (!comb.text.empty() && !part.text.empty()) {
                    const uint32_t lc = lastCodepoint(comb.text);
                    const uint32_t fc = firstCodepoint(part.text);
                    const bool bothUnspaced = (isUnspacedScriptCp(lc) || isCjkOrFullwidthPunct(lc)) &&
                                              (isUnspacedScriptCp(fc) || isCjkOrFullwidthPunct(fc));
                    if (!bothUnspaced) comb.text.push_back(' ');
                }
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

bool resolveUnspacedCursorSpan(const std::string& utf8,
                               size_t cursorByte,
                               bool contextHasKana,
                               const WordExistsFn& isKnownWord,
                               UnspacedCursorSpan& outSpan) {
    outSpan = {};
    if (utf8.empty() || cursorByte >= utf8.size()) return false;

    struct DecodedCp {
        uint32_t cp = 0;
        size_t byteStart = 0;
        size_t byteEnd = 0;
    };
    std::vector<DecodedCp> cps;
    cps.reserve(utf8.size() / 2 + 1);
    size_t targetIdx = std::string::npos;
    for (size_t pos = 0; pos < utf8.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(utf8, pos);
        if (targetIdx == std::string::npos && cursorByte >= b0 && cursorByte < pos) {
            targetIdx = cps.size();
        }
        cps.push_back({ cp, b0, pos });
    }
    if (targetIdx == std::string::npos || targetIdx >= cps.size()) return false;

    // If cursor landed on a combining dakuten/handakuten mark, step back to its base glyph
    while (targetIdx > 0 && isUnicodeCombiningMarkCp(cps[targetIdx].cp)) {
        --targetIdx;
    }

    const uint32_t baseCp = cps[targetIdx].cp;
    auto isCjkOrKanaBase = [](uint32_t c) {
        return isCjkIdeographCp(c) || isKanaCp(c) || c == 0x30FC || isUnicodeCombiningMarkCp(c);
    };
    if (!isCjkOrKanaBase(baseCp)) return false;

    auto absorbCombiningRight = [&](size_t e) {
        while (e < cps.size() && isUnicodeCombiningMarkCp(cps[e].cp)) ++e;
        return e;
    };

    // 1) Katakana loanword / term run (contiguous Katakana + prolonged sound mark 'ー')
    const bool onKatakana = isKatakanaCp(baseCp) ||
        (baseCp == 0x30FC && ((targetIdx > 0 && isKatakanaCp(cps[targetIdx - 1].cp)) ||
                              (targetIdx + 1 < cps.size() && isKatakanaCp(cps[targetIdx + 1].cp))));
    if (onKatakana) {
        size_t s = targetIdx;
        while (s > 0 && (isKatakanaCp(cps[s - 1].cp) || cps[s - 1].cp == 0x30FC || isUnicodeCombiningMarkCp(cps[s - 1].cp))) {
            --s;
        }
        size_t e = targetIdx + 1;
        while (e < cps.size() && (isKatakanaCp(cps[e].cp) || cps[e].cp == 0x30FC || isUnicodeCombiningMarkCp(cps[e].cp))) {
            ++e;
        }
        outSpan = { cps[s].byteStart, cps[e - 1].byteEnd, s, e, (e - s <= 1) };
        return true;
    }

    // 2) Offline-dictionary longest-match (2..6 codepoints covering `targetIdx`).
    //    In Kana-bearing (Japanese) context, only accept dictionary headwords that themselves contain Kana
    //    so a Chinese-only dictionary never false-segments Japanese Kanji+okurigana compounds.
    if (isKnownWord) {
        constexpr size_t kMaxDictCps = 6;
        for (size_t len = std::min(kMaxDictCps, cps.size()); len >= 2; --len) {
            const size_t minS = (targetIdx + 1 > len) ? (targetIdx + 1 - len) : 0;
            const size_t maxS = std::min(targetIdx, cps.size() - len);
            size_t bestS = std::string::npos;
            size_t bestDist = std::numeric_limits<size_t>::max();
            for (size_t s = minS; s <= maxS; ++s) {
                if (isUnicodeCombiningMarkCp(cps[s].cp)) continue;
                const size_t e = absorbCombiningRight(s + len);
                bool allValid = true;
                bool candHasKana = false;
                for (size_t k = s; k < e; ++k) {
                    if (!isCjkOrKanaBase(cps[k].cp)) { allValid = false; break; }
                    if (isKanaCp(cps[k].cp)) candHasKana = true;
                }
                if (!allValid || (contextHasKana && !candHasKana)) continue;
                const std::string cand = utf8.substr(cps[s].byteStart, cps[e - 1].byteEnd - cps[s].byteStart);
                if (isKnownWord(cand)) {
                    const size_t dist = targetIdx - s;
                    if (dist < bestDist) {
                        bestDist = dist;
                        bestS = s;
                    }
                }
            }
            if (bestS != std::string::npos) {
                const size_t bestE = absorbCombiningRight(bestS + len);
                outSpan = { cps[bestS].byteStart, cps[bestE - 1].byteEnd, bestS, bestE, false };
                return true;
            }
        }
    }

    // 2.5) In Kana-bearing (Japanese) context, contiguous 2..4 Kanji runs naturally delimited by
    //      Kana/punctuation/whitespace form lexical Kanji compounds (e.g. "現在地", "警戒", "注射", "医者").
    if (contextHasKana && isCjkIdeographCp(baseCp)) {
        size_t s = targetIdx;
        while (s > 0 && isCjkIdeographCp(cps[s - 1].cp)) --s;
        size_t e = targetIdx + 1;
        while (e < cps.size() && isCjkIdeographCp(cps[e].cp)) ++e;
        if (e - s >= 2 && e - s <= 4) {
            const bool touchesHiragana =
                (s > 0 && isHiraganaCp(cps[s - 1].cp)) ||
                (e < cps.size() && isHiraganaCp(cps[e].cp));
            outSpan = { cps[s].byteStart, cps[e - 1].byteEnd, s, e, touchesHiragana };
            return true;
        }
    }

    // 3) Provisional single hovered character (LLM expands to the natural lexical word in context)
    const size_t endIdx = absorbCombiningRight(targetIdx + 1);
    outSpan = {
        cps[targetIdx].byteStart,
        cps[endIdx - 1].byteEnd,
        targetIdx,
        endIdx,
        isCjkIdeographCp(baseCp) || isHiraganaCp(baseCp)
    };
    return true;
}

OcrHit extractHoveredWordAndSentence(const std::vector<OcrLineBox>& lines,
                                     int cursorX, int cursorY, uint32_t dpi,
                                     const WordExistsFn& isKnownWord,
                                     const OcrPickupOptions& opts,
                                     const RectI& ocrBounds) {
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

    // Pass 2: tight hover-margin fallback (never jumping vertically across a line gap or preferring ruby over host)
    if (!exactHit) {
        std::vector<int> cursorRowLines;
        for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
            if (isFuriganaAnnotationLine(lines, li)) continue;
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
            if (isFuriganaAnnotationLine(lines, li)) continue;
            const auto& line = lines[li];
            if (blockedByDifferentRow(li)) continue;
            const int lineH = std::max(10, line.screenRect.height());
            const int linePadY = std::max(maxPadY, static_cast<int>(std::round(lineH * 0.22f)));
            const int linePadX = std::max(padX, static_cast<int>(std::round(lineH * 0.16f)));
            if (!line.screenRect.empty() &&
                (cursorY < line.screenRect.top - linePadY || cursorY > line.screenRect.bottom + linePadY)) continue;
            for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
                BoxPickResult pick = pickTokenInWordBox(line.words[wi], cursorX, prefs, isKnownWord);
                if (!pick.found) continue;
                const int wordH = std::max(8, pick.wordRect.height());
                const int padBottom = std::min(linePadY, std::max(minPadY, static_cast<int>(std::round(wordH * 0.35))));
                const int topBound = std::min(pick.wordRect.top - padBottom,
                                              line.screenRect.empty() ? (pick.wordRect.top - padBottom)
                                                                      : (line.screenRect.top - minPadY));
                const int botBound = std::max(pick.wordRect.bottom + padBottom,
                                              line.screenRect.empty() ? (pick.wordRect.bottom + padBottom)
                                                                      : (line.screenRect.bottom + minPadY));
                if (cursorX >= pick.wordRect.left - linePadX && cursorX <= pick.wordRect.right + linePadX &&
                    cursorY >= topBound && cursorY <= botBound) {
                    double d = pointToRectDistSq(cursorX, cursorY, pick.wordRect);
                    if (d < bestDistSq) {
                        bestLine = li; bestWord = wi; bestPick = std::move(pick); bestDistSq = d;
                    }
                }
            }
        }
    }

    if (bestLine < 0 || bestWord < 0 || !bestPick.found) return hit;
    if (bestPick.script == TokenScript::Latin &&
        isSuspectLatinHallucination(bestPick.word, lines[bestLine], isKnownWord)) {
        return hit;
    }
    if (isGarbledOcrLine(lines[bestLine])) {
        const auto& hoveredBox = lines[bestLine].words[bestWord];
        bool selfClean = !looksLikeMojibakeToken(hoveredBox.text) && !looksLikeGarbledOcrText(hoveredBox.text);
        if (selfClean) {
            if (bestPick.script == TokenScript::Latin) {
                const size_t nCps = countUtf8Codepoints(bestPick.word);
                const bool known = (isKnownWord && isKnownWord(bestPick.word));
                bool naturalCasing = isPureLatinWordToken(bestPick.word) && (nCps >= 4 || (known && nCps >= 3));
                bool hasVowel = false;
                bool sawLower = false;
                for (size_t pos = 0; pos < bestPick.word.size() && naturalCasing; ) {
                    uint32_t cp = decodeUtf8Codepoint(bestPick.word, pos);
                    if (isLatinExtendedLetterCp(cp)) hasVowel = true;
                    if (isUnicodeUpperCp(cp) && sawLower && !known) naturalCasing = false;
                    if (isLatinLetterCp(cp) && !isUnicodeUpperCp(cp)) sawLower = true;
                    uint32_t lo = toLowerCodepoint(cp);
                    if (lo == 'a' || lo == 'e' || lo == 'i' || lo == 'o' || lo == 'u' || lo == 'y') hasVowel = true;
                }
                selfClean = naturalCasing && hasVowel;
            } else if (bestPick.script == TokenScript::Cjk) {
                selfClean = false;
            } else {
                selfClean = countUtf8Codepoints(bestPick.word) >= 2;
            }
        }
        if (!selfClean) return hit;
    }

    // Coalesce same-row horizontal fragments BEFORE CJK/Japanese word segmentation so split rows
    // see their full horizontal line context and Kana presence consistently across all positions.
    std::vector<OcrLineBox> mergedLines;
    coalesceSameRowLineFragments(lines, bestLine, bestWord, mergedLines);

    int cjkSpanStart = bestWord;
    int cjkSpanEnd = bestWord;
    bool groupedCjk = false;
    size_t targetByteHintInStartBox = bestPick.byteStart;
    std::string rawToken = mergedLines[bestLine].words[bestWord].text;

    if (bestPick.script == TokenScript::Cjk || bestPick.script == TokenScript::Kana) {
        const auto& bw = mergedLines[bestLine].words;
        const int lineH = std::max(10, mergedLines[bestLine].screenRect.height());
        const int maxUnspacedGap = std::max(4, static_cast<int>(std::round(lineH * 0.45)));

        auto boxHasCjkOrKana = [](const OcrWordBox& wb) {
            for (size_t pos = 0; pos < wb.text.size(); ) {
                const uint32_t cp = decodeUtf8Codepoint(wb.text, pos);
                if (isCjkIdeographCp(cp) || isKanaCp(cp) || cp == 0x30FC) return true;
            }
            return false;
        };

        // Detect Kana anywhere on the coalesced line or nearby clean paragraph lines so pure-Kanji
        // wrapped lines in a Japanese paragraph still use Japanese morphological segmentation consistently.
        bool contextHasKana = (countScriptsUtf8(mergedLines[bestLine].text).kana > 0);
        if (!contextHasKana) {
            for (const auto& lw : bw) {
                if (countScriptsUtf8(lw.text).kana > 0) { contextHasKana = true; break; }
            }
        }
        if (!contextHasKana) {
            const RectI& baseR = mergedLines[bestLine].screenRect;
            for (int li = 0; li < static_cast<int>(mergedLines.size()); ++li) {
                if (li == bestLine || isGarbledOcrLine(mergedLines[li]) ||
                    isFuriganaAnnotationLine(mergedLines, li)) {
                    continue;
                }
                const RectI& r = mergedLines[li].screenRect;
                if (r.top > baseR.bottom + lineH * 3 || r.bottom < baseR.top - lineH * 3) continue;
                if (countScriptsUtf8(mergedLines[li].text).kana > 0) { contextHasKana = true; break; }
                for (const auto& lw : mergedLines[li].words) {
                    if (countScriptsUtf8(lw.text).kana > 0) { contextHasKana = true; break; }
                }
                if (contextHasKana) break;
            }
        }

        int boxL = bestWord;
        while (boxL > 0 && boxHasCjkOrKana(bw[boxL - 1])) {
            const int gap = bw[boxL].screenRect.left - bw[boxL - 1].screenRect.right;
            if (gap > maxUnspacedGap || gap < -lineH) break;
            --boxL;
        }
        int boxR = bestWord;
        while (boxR + 1 < static_cast<int>(bw.size()) && boxHasCjkOrKana(bw[boxR + 1])) {
            const int gap = bw[boxR + 1].screenRect.left - bw[boxR].screenRect.right;
            if (gap > maxUnspacedGap || gap < -lineH) break;
            ++boxR;
        }

        struct SpanCpMap {
            int wordIdx = 0;
            size_t byteInWordBox = 0;
            size_t spanByteStart = 0;
            uint32_t cp = 0;
            RectI estRect{};
        };
        std::string spanStr;
        std::vector<SpanCpMap> cpMap;
        size_t cursorByteInSpan = std::string::npos;
        int bestCursorDx = std::numeric_limits<int>::max();

        for (int wi = boxL; wi <= boxR; ++wi) {
            const auto& wb = bw[wi];
            struct LocalCp { uint32_t cp; size_t b0, b1; double w0, w1; };
            std::vector<LocalCp> lcps;
            double totW = 0.0;
            for (size_t pos = 0; pos < wb.text.size(); ) {
                const size_t b0 = pos;
                const uint32_t cp = decodeUtf8Codepoint(wb.text, pos);
                const double w = static_cast<double>(visualEmWidthOfCp(cp));
                lcps.push_back({ cp, b0, pos, totW, totW + w });
                totW += w;
            }
            for (const auto& lc : lcps) {
                RectI r = wb.screenRect;
                if (!wb.screenRect.empty() && totW > 0.0 && lcps.size() > 1) {
                    const int wPx = wb.screenRect.width();
                    int l = wb.screenRect.left + static_cast<int>(std::floor((lc.w0 / totW) * wPx));
                    int rr = wb.screenRect.left + static_cast<int>(std::ceil((lc.w1 / totW) * wPx));
                    rr = std::max(l + 1, std::min(wb.screenRect.right, rr));
                    l = std::max(wb.screenRect.left, std::min(rr - 1, l));
                    r = { l, wb.screenRect.top, rr, wb.screenRect.bottom };
                }
                const size_t sb = spanStr.size();
                spanStr.append(wb.text, lc.b0, lc.b1 - lc.b0);
                cpMap.push_back({ wi, lc.b0, sb, lc.cp, r });

                if (wi == bestWord && (isCjkIdeographCp(lc.cp) || isKanaCp(lc.cp) || lc.cp == 0x30FC)) {
                    const TokenScript sc = (lc.cp == 0x30FC) ? TokenScript::Kana : scriptOfCodepoint(lc.cp);
                    if (prefs.accepts(sc)) {
                        const int dx = (cursorX < r.left) ? (r.left - cursorX)
                                                          : (cursorX > r.right ? (cursorX - r.right) : 0);
                        if (dx < bestCursorDx) {
                            bestCursorDx = dx;
                            cursorByteInSpan = sb;
                        }
                    }
                }
            }
        }

        UnspacedCursorSpan uSpan;
        if (cursorByteInSpan != std::string::npos &&
            resolveUnspacedCursorSpan(spanStr, cursorByteInSpan, contextHasKana, isKnownWord, uSpan) &&
            uSpan.endCpIdx > uSpan.startCpIdx && uSpan.endCpIdx <= cpMap.size()) {
            bestPick.word = spanStr.substr(uSpan.startByte, uSpan.endByte - uSpan.startByte);
            cjkSpanStart = cpMap[uSpan.startCpIdx].wordIdx;
            cjkSpanEnd = cpMap[uSpan.endCpIdx - 1].wordIdx;
            targetByteHintInStartBox = cpMap[uSpan.startCpIdx].byteInWordBox;
            groupedCjk = (cjkSpanEnd > cjkSpanStart);
            hit.isProvisionalCjkChar = uSpan.isProvisionalSingleChar;

            RectI u = cpMap[uSpan.startCpIdx].estRect;
            for (size_t k = uSpan.startCpIdx + 1; k < uSpan.endCpIdx; ++k) {
                const RectI& rk = cpMap[k].estRect;
                u.left = std::min(u.left, rk.left);
                u.top = std::min(u.top, rk.top);
                u.right = std::max(u.right, rk.right);
                u.bottom = std::max(u.bottom, rk.bottom);
            }
            bestPick.wordRect = u;
            rawToken = groupedCjk ? bestPick.word : bw[cjkSpanStart].text;
            bestWord = cjkSpanStart;
        }
    }

    // Record language-agnostic offline-dictionary grounding across the hovered line so downstream
    // Vision/LLM routing knows statistically whether local image OCR understood this line's language.
    if (isKnownWord) {
        const auto& lineWords = mergedLines[bestLine].words;
        bool lineHasKana = false;
        for (const auto& lw : lineWords) {
            if (countScriptsUtf8(lw.text).kana > 0) { lineHasKana = true; break; }
        }
        std::vector<std::string> cjkChars;
        auto flushCjkRun = [&]() {
            size_t i = 0;
            while (i < cjkChars.size()) {
                bool matchedMulti = false;
                for (size_t len = std::min<size_t>(4, cjkChars.size() - i); len >= 2; --len) {
                    std::string cand;
                    bool hasKana = false;
                    for (size_t k = 0; k < len; ++k) {
                        cand += cjkChars[i + k];
                        if (countScriptsUtf8(cjkChars[i + k]).kana > 0) hasKana = true;
                    }
                    if ((!lineHasKana || hasKana) && isKnownWord(cand)) {
                        ++hit.lineSubstantiveWords;
                        ++hit.lineKnownWords;
                        i += len;
                        matchedMulti = true;
                        break;
                    }
                }
                if (!matchedMulti) {
                    ++hit.lineSubstantiveWords;
                    ++i;
                }
            }
            cjkChars.clear();
        };
        for (const auto& lw : lineWords) {
            const ScriptCounts wSc = countScriptsUtf8(lw.text);
            if ((wSc.cjk + wSc.kana) > 0 && wSc.spaced() == 0) {
                for (size_t pos = 0; pos < lw.text.size(); ) {
                    const size_t b0 = pos;
                    const uint32_t cp = decodeUtf8Codepoint(lw.text, pos);
                    if (isCjkIdeographCp(cp) || isKanaCp(cp) || cp == 0x30FC) {
                        cjkChars.push_back(lw.text.substr(b0, pos - b0));
                    } else if (!cjkChars.empty()) {
                        flushCjkRun();
                    }
                }
            } else {
                if (!cjkChars.empty()) flushCjkRun();
                const std::string cl = cleanLookupToken(lw.text);
                if (countUtf8Codepoints(cl) >= 3) {
                    ++hit.lineSubstantiveWords;
                    if (isKnownWord(cl)) ++hit.lineKnownWords;
                }
            }
        }
        if (!cjkChars.empty()) flushCjkRun();
    }

    hit.found = true;
    hit.rawToken = std::move(rawToken);
    hit.word = bestPick.word;
    hit.wordRect = bestPick.wordRect;
    hit.lineWords = mergedLines[bestLine].words;
    extractParagraphAndSentence(mergedLines, bestLine, bestWord, cjkSpanStart, cjkSpanEnd,
                                groupedCjk, targetByteHintInStartBox, cursorX, cursorY, isKnownWord, hit, ocrBounds);
    return hit;
}

} // namespace hoverdict
