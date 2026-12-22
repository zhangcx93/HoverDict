#include "ocr/selectable_text_picker.h"
#include "ocr/ocr_internal.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

namespace hoverdict {

namespace {

using namespace ocr_detail;

bool isSelectableWordJoiner(uint32_t cp) {
    return cp == '\'' || cp == 0x2019 || cp == '-';
}

bool isMathNeighborSyntaxCp(uint32_t cp) {
    return cp == '=' || cp == '+' || cp == '<' || cp == '>' || cp == '^' || cp == '_' ||
           cp == '(' || cp == ')' || isMathOperatorOrNotationCp(cp);
}

} // namespace

OcrHit resolveSelectableTextHit(const std::vector<uint32_t>& cps,
                                size_t targetCpIdx,
                                int cursorX,
                                int cursorY,
                                uint32_t dpi,
                                const WordExistsFn& isKnownWord,
                                const OcrPickupOptions& opts,
                                const QueryCpSpanBoundsFn& queryBounds) {
    OcrHit hit;
    auto isCancelled = [&]() -> bool {
        return opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire);
    };
    if (cps.empty() || !queryBounds || isCancelled()) return hit;

    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const int padX = std::max(4, static_cast<int>(std::lround(6.0f * scale)));
    const int padY = std::max(4, static_cast<int>(std::lround(5.0f * scale)));

    size_t idx = std::min(targetCpIdx, cps.size() - 1);
    while (idx > 0 && isUnicodeCombiningMarkCp(cps[idx])) --idx;

    auto charScript = [&](size_t i) -> TokenScript {
        if (i >= cps.size()) return TokenScript::None;
        if (cps[i] == 0x30FC) return TokenScript::Kana;
        return scriptOfCodepoint(cps[i]);
    };

    // Disambiguate degenerate caret insertion indices: when the cursor is over the right half of
    // character `idx - 1`, RangeFromPoint / RangeForPosition often returns caret offset `idx`.
    if (charScript(idx) == TokenScript::None) {
        if (idx > 0 && charScript(idx - 1) != TokenScript::None) {
            idx = idx - 1;
            while (idx > 0 && isUnicodeCombiningMarkCp(cps[idx])) --idx;
        }
    } else if (idx > 0 && charScript(idx - 1) != TokenScript::None &&
               cps[idx - 1] != '\n' && cps[idx - 1] != '\r') {
        size_t curEnd = idx + 1;
        while (curEnd < cps.size() && isUnicodeCombiningMarkCp(cps[curEnd])) ++curEnd;
        RectI rCur{};
        const bool okCur = queryBounds(idx, curEnd, rCur);
        if (!okCur || !rCur.contains(cursorX, cursorY, 0, 0)) {
            size_t prevStart = idx - 1;
            while (prevStart > 0 && isUnicodeCombiningMarkCp(cps[prevStart])) --prevStart;
            RectI rPrev{};
            if (queryBounds(prevStart, idx, rPrev)) {
                const double dPrev = pointToRectDistSq(cursorX, cursorY, rPrev);
                const double dCur = okCur ? pointToRectDistSq(cursorX, cursorY, rCur)
                                          : std::numeric_limits<double>::max();
                if (dPrev < dCur) idx = prevStart;
            }
        }
    }

    const TokenScript sc = charScript(idx);
    if (sc == TokenScript::None) return hit;

    // Build full UTF-8 representation and exact cpIndex <-> UTF-8 byte mapping
    std::string fullUtf8;
    fullUtf8.reserve(cps.size() * 3);
    std::vector<size_t> cpToByte(cps.size() + 1, 0);
    for (size_t i = 0; i < cps.size(); ++i) {
        cpToByte[i] = fullUtf8.size();
        if (cps[i] == '\r') {
            if (i + 1 < cps.size() && cps[i + 1] == '\n') {
                // Skip '\r' of CRLF so line breaks normalize cleanly to '\n'
                continue;
            }
            fullUtf8.push_back('\n');
        } else if (cps[i] == 0xFFFC) {
            fullUtf8.push_back(' ');
        } else {
            encodeUtf8Codepoint(cps[i], fullUtf8);
        }
    }
    cpToByte[cps.size()] = fullUtf8.size();

    size_t wStart = idx;
    size_t wEnd = idx + 1;
    while (wEnd < cps.size() && isUnicodeCombiningMarkCp(cps[wEnd])) ++wEnd;
    bool provisionalCjk = false;

    if (sc == TokenScript::Cjk || sc == TokenScript::Kana) {
        const bool windowHasKana = (countScriptsUtf8(fullUtf8).kana > 0);
        UnspacedCursorSpan uSpan;
        if (cpToByte[idx] < fullUtf8.size() &&
            resolveUnspacedCursorSpan(fullUtf8, cpToByte[idx], windowHasKana, isKnownWord, uSpan) &&
            uSpan.endByte > uSpan.startByte) {
            auto itS = std::lower_bound(cpToByte.begin(), cpToByte.end(), uSpan.startByte);
            auto itE = std::lower_bound(cpToByte.begin(), cpToByte.end(), uSpan.endByte);
            if (itS != cpToByte.end() && itE != cpToByte.end() && itE > itS) {
                wStart = static_cast<size_t>(itS - cpToByte.begin());
                wEnd = static_cast<size_t>(itE - cpToByte.begin());
                provisionalCjk = uSpan.isProvisionalSingleChar;
            }
        } else {
            provisionalCjk = (sc == TokenScript::Cjk || isHiraganaCp(cps[idx]));
        }
    } else if (sc == TokenScript::Latin) {
        auto isLatinBody = [&](size_t pos) -> bool {
            if (pos >= cps.size()) return false;
            const uint32_t c = cps[pos];
            if (isLatinLetterCp(c) || isUnicodeCombiningMarkCp(c)) return true;
            if (c < 0x80 && isAsciiDigit(static_cast<char>(c))) return true;
            if (isSelectableWordJoiner(c)) {
                return pos > 0 && pos + 1 < cps.size() &&
                       (isLatinLetterCp(cps[pos - 1]) || isUnicodeCombiningMarkCp(cps[pos - 1])) &&
                       isLatinLetterCp(cps[pos + 1]);
            }
            return false;
        };
        while (wStart > 0 && isLatinBody(wStart - 1)) --wStart;
        while (wEnd < cps.size() && isLatinBody(wEnd)) ++wEnd;
        while (wStart < wEnd && (isSelectableWordJoiner(cps[wStart]) ||
                                 (cps[wStart] < 0x80 && isAsciiDigit(static_cast<char>(cps[wStart]))))) {
            ++wStart;
        }
        while (wEnd > wStart && isSelectableWordJoiner(cps[wEnd - 1])) --wEnd;
        if (wEnd > wStart + 2 &&
            (cps[wEnd - 1] == 's' || cps[wEnd - 1] == 'S') &&
            (cps[wEnd - 2] == '\'' || cps[wEnd - 2] == 0x2019)) {
            wEnd -= 2;
        }
        // Strip trailing footnote digit on pure-lowercase prose words (e.g. "analyses2" -> "analyses")
        if (wEnd > wStart && cps[wEnd - 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[wEnd - 1]))) {
            size_t dStart = wEnd;
            while (dStart > wStart && cps[dStart - 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[dStart - 1]))) {
                --dStart;
            }
            bool anyUpper = false;
            for (size_t k = wStart; k < dStart; ++k) {
                if (isUnicodeUpperCp(cps[k])) { anyUpper = true; break; }
            }
            if (!anyUpper && dStart > wStart) wEnd = dStart;
        }
    } else {
        auto sameScriptChar = [&](size_t pos) -> bool {
            if (pos >= cps.size()) return false;
            if (isUnicodeCombiningMarkCp(cps[pos])) return true;
            return charScript(pos) == sc;
        };
        while (wStart > 0 && sameScriptChar(wStart - 1)) --wStart;
        while (wEnd < cps.size() && sameScriptChar(wEnd)) ++wEnd;
        if (sc == TokenScript::Greek && (wEnd - wStart) < 2) {
            const bool mathLeft = (wStart > 0 && isMathNeighborSyntaxCp(cps[wStart - 1]));
            const bool mathRight = (wEnd < cps.size() && isMathNeighborSyntaxCp(cps[wEnd]));
            if (mathLeft || mathRight) return hit;
        }
        if (sc == TokenScript::UnspacedBrahmic && (wEnd - wStart) > 12) {
            // Bound unspaced Thai/Lao/Khmer run cleanly on grapheme boundaries; LLM refines exact lexical word
            wStart = (idx > 3) ? std::max(wStart, idx - 3) : wStart;
            while (wStart > 0 && isUnicodeCombiningMarkCp(cps[wStart])) --wStart;
            wEnd = std::min(wEnd, idx + 4);
            while (wEnd < cps.size() && isUnicodeCombiningMarkCp(cps[wEnd])) ++wEnd;
            provisionalCjk = true;
        }
    }
    while (wStart > 0 && isUnicodeCombiningMarkCp(cps[wStart])) --wStart;
    while (wEnd < cps.size() && isUnicodeCombiningMarkCp(cps[wEnd])) ++wEnd;

    if (wStart >= wEnd || cpToByte[wEnd] <= cpToByte[wStart]) return hit;
    const size_t wordByteStart = cpToByte[wStart];
    const size_t wordByteEnd = cpToByte[wEnd];
    const std::string word = trimAscii(fullUtf8.substr(wordByteStart, wordByteEnd - wordByteStart));
    if (word.empty() || word.size() > 96) return hit;

    RectI wordRect{};
    if (!queryBounds(wStart, wEnd, wordRect) || wordRect.empty()) return hit;
    const int maxW = static_cast<int>(std::lround(720.0f * scale));
    const int maxH = static_cast<int>(std::lround(160.0f * scale));
    if (wordRect.width() < 2 || wordRect.width() > maxW ||
        wordRect.height() < 5 || wordRect.height() > maxH) {
        return hit;
    }
    if (!wordRect.contains(cursorX, cursorY, padX, padY)) {
        return hit;
    }

    // Populate exact per-grapheme `lineWords` boxes in a local neighborhood around `[wStart, wEnd)`
    // on the hovered visual row so LLM compound expansion (`医` -> `お医者`, Thai compounds) or
    // affix/clitic stripping (`한국말을` -> `한국말`, `L'intelligence` -> `intelligence`) snaps to
    // 100% exact OS bounds across every script.
    const bool populateCharBoxes =
        (sc == TokenScript::Cjk || sc == TokenScript::Kana ||
         sc == TokenScript::Hangul || sc == TokenScript::UnspacedBrahmic);
    if (populateCharBoxes) {
        const int maxNeighbors = (sc == TokenScript::UnspacedBrahmic) ? 16 : 10;
        const int rowTolY = std::max(6, wordRect.height() * 3 / 4);
        const int wordMidY = (wordRect.top + wordRect.bottom) / 2;

        // Collect graphemes inside `[wStart, wEnd)` first (reusing `wordRect` when single-grapheme).
        std::vector<OcrWordBox> midBoxes;
        {
            size_t firstNext = wStart + 1;
            while (firstNext < wEnd && isUnicodeCombiningMarkCp(cps[firstNext])) ++firstNext;
            if (firstNext == wEnd) {
                midBoxes.push_back({ word, wordRect });
            } else {
                for (size_t c = wStart; c < wEnd && !isCancelled(); ) {
                    size_t cNext = c + 1;
                    while (cNext < wEnd && isUnicodeCombiningMarkCp(cps[cNext])) ++cNext;
                    if (cpToByte[cNext] > cpToByte[c]) {
                        std::string chUtf8 = fullUtf8.substr(cpToByte[c], cpToByte[cNext] - cpToByte[c]);
                        if (!trimAscii(chUtf8).empty()) {
                            RectI chRect{};
                            if (queryBounds(c, cNext, chRect) && !chRect.empty()) {
                                const int chMidY = (chRect.top + chRect.bottom) / 2;
                                if (std::abs(chMidY - wordMidY) <= rowTolY) {
                                    midBoxes.push_back({ std::move(chUtf8), chRect });
                                }
                            }
                        }
                    }
                    c = cNext;
                }
            }
        }

        // Walk outward from `[wStart, wEnd)` and stop on the first wrapped row transition so we
        // never burn synchronous OS AX/UIA IPC calls on characters from adjacent wrapped lines.
        std::vector<OcrWordBox> leftBoxes;
        size_t posL = wStart;
        for (int back = 0; back < maxNeighbors && posL > 0 && !isCancelled(); ++back) {
            if (cps[posL - 1] == '\n' || cps[posL - 1] == '\r') break;
            const size_t cEnd = posL;
            size_t cStart = posL - 1;
            while (cStart > 0 && isUnicodeCombiningMarkCp(cps[cStart])) --cStart;
            posL = cStart;
            if (cpToByte[cEnd] <= cpToByte[cStart]) continue;
            std::string chUtf8 = fullUtf8.substr(cpToByte[cStart], cpToByte[cEnd] - cpToByte[cStart]);
            if (trimAscii(chUtf8).empty()) continue;
            RectI chRect{};
            if (!queryBounds(cStart, cEnd, chRect) || chRect.empty()) break;
            const int chMidY = (chRect.top + chRect.bottom) / 2;
            if (std::abs(chMidY - wordMidY) > rowTolY) break;
            leftBoxes.push_back({ std::move(chUtf8), chRect });
        }

        std::vector<OcrWordBox> rightBoxes;
        size_t posR = wEnd;
        for (int fwd = 0; fwd < maxNeighbors && posR < cps.size() && !isCancelled(); ++fwd) {
            if (cps[posR] == '\n' || cps[posR] == '\r') break;
            const size_t cStart = posR;
            size_t cEnd = posR + 1;
            while (cEnd < cps.size() && isUnicodeCombiningMarkCp(cps[cEnd])) ++cEnd;
            posR = cEnd;
            if (cpToByte[cEnd] <= cpToByte[cStart]) continue;
            std::string chUtf8 = fullUtf8.substr(cpToByte[cStart], cpToByte[cEnd] - cpToByte[cStart]);
            if (trimAscii(chUtf8).empty()) continue;
            RectI chRect{};
            if (!queryBounds(cStart, cEnd, chRect) || chRect.empty()) break;
            const int chMidY = (chRect.top + chRect.bottom) / 2;
            if (std::abs(chMidY - wordMidY) > rowTolY) break;
            rightBoxes.push_back({ std::move(chUtf8), chRect });
        }

        hit.lineWords.reserve(leftBoxes.size() + midBoxes.size() + rightBoxes.size());
        for (size_t i = leftBoxes.size(); i > 0; --i) {
            hit.lineWords.push_back(std::move(leftBoxes[i - 1]));
        }
        for (auto& b : midBoxes) hit.lineWords.push_back(std::move(b));
        for (auto& b : rightBoxes) hit.lineWords.push_back(std::move(b));
    } else {
        // Populate up to 2 neighboring spaced words on each side on the same visual row, AND split
        // elided/hyphenated tokens (e.g. `L'intelligence`, `non-interactive`) into exact sub-parts so
        // both sub-token stripping and multi-word LLM expansions get exact OS bounds.
        auto isWordMember = [&](size_t pos, TokenScript targetSc) -> bool {
            if (pos >= cps.size()) return false;
            const uint32_t c = cps[pos];
            if (isUnicodeCombiningMarkCp(c)) return true;
            if (charScript(pos) == targetSc) return true;
            if (targetSc == TokenScript::Latin && isSelectableWordJoiner(c) &&
                pos > 0 && pos + 1 < cps.size() &&
                charScript(pos - 1) == TokenScript::Latin && charScript(pos + 1) == TokenScript::Latin) {
                return true;
            }
            return false;
        };
        struct WordSpanIdx { size_t s, e; };
        std::vector<WordSpanIdx> leftSpans;
        size_t curL = wStart;
        for (int cnt = 0; cnt < 2 && curL > 0; ++cnt) {
            while (curL > 0 && cps[curL - 1] != '\n' && cps[curL - 1] != '\r' &&
                   charScript(curL - 1) == TokenScript::None && !isUnicodeCombiningMarkCp(cps[curL - 1])) {
                --curL;
            }
            if (curL == 0 || cps[curL - 1] == '\n' || cps[curL - 1] == '\r') break;
            const size_t e = curL;
            size_t basePos = e - 1;
            while (basePos > 0 && isUnicodeCombiningMarkCp(cps[basePos])) --basePos;
            const TokenScript lSc = charScript(basePos);
            if (lSc == TokenScript::None) break;
            size_t s = basePos;
            while (s > 0 && isWordMember(s - 1, lSc)) --s;
            leftSpans.push_back({ s, e });
            curL = s;
        }
        std::vector<WordSpanIdx> rightSpans;
        size_t curR = wEnd;
        for (int cnt = 0; cnt < 2 && curR < cps.size(); ++cnt) {
            while (curR < cps.size() && cps[curR] != '\n' && cps[curR] != '\r' &&
                   charScript(curR) == TokenScript::None) {
                ++curR;
            }
            if (curR >= cps.size() || cps[curR] == '\n' || cps[curR] == '\r') break;
            const size_t s = curR;
            const TokenScript rSc = charScript(s);
            size_t e = s + 1;
            while (e < cps.size() && isWordMember(e, rSc)) ++e;
            rightSpans.push_back({ s, e });
            curR = e;
        }

        const int rowTolY = std::max(6, wordRect.height() * 3 / 4);
        const int wordMidY = (wordRect.top + wordRect.bottom) / 2;
        auto pushSpanBoxInto = [&](std::vector<OcrWordBox>& dst, size_t s, size_t e) -> bool {
            if (isCancelled() || s >= e || cpToByte[e] <= cpToByte[s]) return false;
            std::string wTxt = trimAscii(fullUtf8.substr(cpToByte[s], cpToByte[e] - cpToByte[s]));
            if (wTxt.empty()) return false;
            RectI r{};
            if (queryBounds(s, e, r) && !r.empty()) {
                if (std::abs(((r.top + r.bottom) / 2) - wordMidY) <= rowTolY) {
                    dst.push_back({ std::move(wTxt), r });
                    return true;
                }
            }
            return false;
        };
        std::vector<OcrWordBox> leftWordBoxes;
        for (size_t i = 0; i < leftSpans.size() && !isCancelled(); ++i) {
            if (!pushSpanBoxInto(leftWordBoxes, leftSpans[i].s, leftSpans[i].e)) break;
        }
        for (size_t i = leftWordBoxes.size(); i > 0; --i) {
            hit.lineWords.push_back(std::move(leftWordBoxes[i - 1]));
        }
        bool hasJoiner = false;
        for (size_t k = wStart; k < wEnd; ++k) {
            if (isSelectableWordJoiner(cps[k])) { hasJoiner = true; break; }
        }
        if (hasJoiner) {
            size_t segStart = wStart;
            size_t pushedParts = 0;
            for (size_t k = wStart; k <= wEnd && !isCancelled(); ++k) {
                if (k == wEnd || isSelectableWordJoiner(cps[k])) {
                    if (k > segStart && pushSpanBoxInto(hit.lineWords, segStart, k)) ++pushedParts;
                    if (k < wEnd && pushSpanBoxInto(hit.lineWords, k, k + 1)) ++pushedParts;
                    segStart = k + 1;
                }
            }
            if (pushedParts == 0) hit.lineWords.push_back({ word, wordRect });
        } else {
            hit.lineWords.push_back({ word, wordRect });
        }
        for (const auto& sp : rightSpans) {
            if (isCancelled() || !pushSpanBoxInto(hit.lineWords, sp.s, sp.e)) break;
        }
    }

    RectI paraRect = wordRect;
    for (const auto& lw : hit.lineWords) {
        paraRect.left = std::min(paraRect.left, lw.screenRect.left);
        paraRect.top = std::min(paraRect.top, lw.screenRect.top);
        paraRect.right = std::max(paraRect.right, lw.screenRect.right);
        paraRect.bottom = std::max(paraRect.bottom, lw.screenRect.bottom);
    }

    std::string sentence;
    size_t wordOffsetInSentence = 0;
    bool sentTruncated = false;
    extractSentenceAroundSpan(fullUtf8, wordByteStart, word.size(),
                              sentence, wordOffsetInSentence, &sentTruncated);

    // Build bounded multi-line paragraphContext, structured hoveredLine offsets, and spatialLinesContext
    size_t pStart = 0, pEnd = fullUtf8.size();
    clampParagraphSpanByVisualUnits(fullUtf8, wordByteStart, word.size(), pStart, pEnd, 720, 300);
    auto isTrimWs = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (pStart < wordByteStart && isTrimWs(fullUtf8[pStart])) ++pStart;
    while (pEnd > wordByteEnd && isTrimWs(fullUtf8[pEnd - 1])) --pEnd;
    std::string paraCtx = (pEnd > pStart) ? fullUtf8.substr(pStart, pEnd - pStart) : std::string{};
    const size_t wordOffsetInParagraph =
        (wordByteStart >= pStart && wordByteEnd <= pEnd) ? (wordByteStart - pStart) : std::string::npos;
    const size_t wordLenInParagraph =
        (wordOffsetInParagraph != std::string::npos) ? (wordByteEnd - wordByteStart) : 0;

    std::string hoveredLine;
    size_t wordOffsetInLine = std::string::npos;
    size_t wordLenInLine = 0;
    std::string spatial;
    {
        struct LineSpan { size_t b0, b1; bool blank; };
        std::vector<LineSpan> rawLines;
        int curLineIdx = -1;
        size_t lStart = pStart;
        for (size_t pos = pStart; pos <= pEnd; ++pos) {
            if (pos == pEnd || fullUtf8[pos] == '\n') {
                const std::string trimmedLine = trimAscii(fullUtf8.substr(lStart, pos - lStart));
                const bool isCur = (curLineIdx < 0 && wordByteStart >= lStart && wordByteStart <= pos);
                if (isCur) curLineIdx = static_cast<int>(rawLines.size());
                rawLines.push_back({ lStart, pos, trimmedLine.empty() && !isCur });
                lStart = pos + 1;
            }
        }
        if (curLineIdx >= 0) {
            const auto& curLs = rawLines[static_cast<size_t>(curLineIdx)];
            size_t lb0 = curLs.b0, lb1 = curLs.b1;
            while (lb0 < wordByteStart && isTrimWs(fullUtf8[lb0])) ++lb0;
            while (lb1 > wordByteEnd && isTrimWs(fullUtf8[lb1 - 1])) --lb1;
            if (lb1 > lb0 && wordByteStart >= lb0 && wordByteEnd <= lb1) {
                hoveredLine = fullUtf8.substr(lb0, lb1 - lb0);
                wordOffsetInLine = wordByteStart - lb0;
                wordLenInLine = wordByteEnd - wordByteStart;
            }

            int w0 = curLineIdx;
            while (w0 > 0 && (curLineIdx - w0) < 4 && !rawLines[static_cast<size_t>(w0 - 1)].blank) {
                --w0;
            }
            int w1 = curLineIdx;
            while (w1 + 1 < static_cast<int>(rawLines.size()) && (w1 - curLineIdx) < 4 &&
                   !rawLines[static_cast<size_t>(w1 + 1)].blank) {
                ++w1;
            }
            for (int li = w0; li <= w1; ++li) {
                const auto& ls = rawLines[static_cast<size_t>(li)];
                if (ls.blank) continue;
                std::string lineTxt = fullUtf8.substr(ls.b0, ls.b1 - ls.b0);
                if (li == curLineIdx && wordByteStart >= ls.b0 && wordByteEnd <= ls.b1) {
                    const size_t rel0 = wordByteStart - ls.b0;
                    const size_t rel1 = wordByteEnd - ls.b0;
                    lineTxt.insert(rel1, "]]");
                    lineTxt.insert(rel0, "[[");
                }
                lineTxt = trimAscii(lineTxt);
                if (lineTxt.empty()) continue;
                if (!spatial.empty()) spatial.push_back('\n');
                spatial += lineTxt;
            }
        }
    }

    hit.found = true;
    hit.fromDirectText = true;
    hit.word = word;
    hit.rawToken = word;
    hit.wordRect = wordRect;
    hit.paragraphRect = paraRect;
    hit.sentence = std::move(sentence);
    hit.paragraphContext = std::move(paraCtx);
    hit.hoveredLine = std::move(hoveredLine);
    hit.spatialLinesContext = std::move(spatial);
    hit.wordOffsetInSentence = wordOffsetInSentence;
    hit.wordLenInSentence = word.size();
    hit.wordOffsetInParagraph = wordOffsetInParagraph;
    hit.wordLenInParagraph = wordLenInParagraph;
    hit.wordOffsetInLine = wordOffsetInLine;
    hit.wordLenInLine = wordLenInLine;
    hit.isProvisionalCjkChar = provisionalCjk;
    hit.hasSentenceContext = textLooksLikeSentenceContext(
        !hit.paragraphContext.empty() ? hit.paragraphContext : hit.sentence,
        hit.word,
        /*checkOcrGarbled=*/false);
    hit.sentenceTruncated = sentTruncated;
    return hit;
}

RectI resolveDirectTextWordRect(const std::vector<OcrWordBox>& lineWords,
                                const std::string& targetWord,
                                int cursorX) {
    const std::string want = trimAscii(targetWord);
    if (want.empty() || lineWords.empty()) return {};
    const bool trMode = hasTurkishSpecificChars(want);
    const std::string wantLow = toLowerUtf8(want, trMode);

    RectI bestRect{};
    int bestDist = 1000000;
    for (size_t i = 0; i < lineWords.size(); ++i) {
        if (lineWords[i].screenRect.empty() || lineWords[i].text.empty()) continue;
        std::string accNoSpace;
        std::string accVisual;
        std::string accSpaced;
        RectI u = lineWords[i].screenRect;
        for (size_t j = i; j < lineWords.size(); ++j) {
            const auto& wb = lineWords[j];
            if (wb.screenRect.empty() || wb.text.empty()) break;
            if (j > i) {
                const auto& prev = lineWords[j - 1];
                if (std::abs(wb.screenRect.top - prev.screenRect.top) >
                    std::max(12, prev.screenRect.height())) {
                    break;
                }
                const int gapX = std::max(wb.screenRect.left - prev.screenRect.right,
                                          prev.screenRect.left - wb.screenRect.right);
                if (gapX >= std::max(2, prev.screenRect.height() / 5)) {
                    accVisual.push_back(' ');
                }
                accSpaced.push_back(' ');
            }
            accNoSpace += wb.text;
            accVisual += wb.text;
            accSpaced += wb.text;
            u.left = std::min(u.left, wb.screenRect.left);
            u.top = std::min(u.top, wb.screenRect.top);
            u.right = std::max(u.right, wb.screenRect.right);
            u.bottom = std::max(u.bottom, wb.screenRect.bottom);

            const std::string lowNoSpace = toLowerUtf8(accNoSpace, trMode);
            const std::string lowVisual = toLowerUtf8(accVisual, trMode);
            const std::string lowSpaced = toLowerUtf8(accSpaced, trMode);
            if (lowNoSpace == wantLow || lowVisual == wantLow || lowSpaced == wantLow) {
                const int d = (cursorX < u.left) ? (u.left - cursorX)
                            : ((cursorX > u.right) ? (cursorX - u.right) : 0);
                if (bestRect.empty() || d < bestDist) {
                    bestDist = d;
                    bestRect = u;
                }
                break;
            }
            if (lowNoSpace.size() > wantLow.size() && lowVisual.size() > wantLow.size() &&
                lowSpaced.size() > wantLow.size()) {
                break;
            }
        }
    }
    return bestRect;
}

} // namespace hoverdict
