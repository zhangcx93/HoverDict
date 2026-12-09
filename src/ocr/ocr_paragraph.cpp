#include "ocr/ocr_internal.h"

#include <cmath>
#include <set>

namespace hoverdict {

namespace {

using namespace ocr_detail;

std::string stripOuterForCompare(const std::string& s) {
    std::vector<std::pair<size_t, size_t>> spans;
    std::vector<uint32_t> cps;
    for (size_t pos = 0; pos < s.size(); ) {
        size_t b0 = pos;
        cps.push_back(decodeUtf8Codepoint(s, pos));
        spans.push_back({ b0, pos });
    }
    size_t l = 0, r = cps.size();
    while (l < r && isOuterWrapperCodepoint(cps[l])) ++l;
    while (r > l && isOuterWrapperCodepoint(cps[r - 1])) --r;
    return (l >= r) ? std::string{} : s.substr(spans[l].first, spans[r - 1].second - spans[l].first);
}

bool isStandaloneHyphenToken(const std::string& tok) {
    size_t hlen = trailingLineBreakHyphenLen(tok);
    return hlen > 0 && hlen == tok.size();
}

bool stripTrailingLineBreakHyphen(const std::string& tok, std::string& outStem) {
    size_t hlen = trailingLineBreakHyphenLen(tok);
    if (hlen == 0 || tok.size() <= hlen) return false;
    std::string stem = tok.substr(0, tok.size() - hlen);
    if (!isLatinLetterCp(lastCodepoint(stem))) return false;
    outStem = std::move(stem);
    return true;
}

bool isAbbreviationEndingAt(const std::string& s, size_t dotPos) {
    if (dotPos == 0 || dotPos >= s.size() || s[dotPos] != '.') return false;
    if (dotPos + 1 < s.size() && isAsciiDigit(s[dotPos - 1]) && isAsciiDigit(s[dotPos + 1])) return true;
    if ((dotPos + 1 < s.size() && s[dotPos + 1] == '.') || s[dotPos - 1] == '.') return true;

    size_t start = dotPos;
    while (start > 0 && (isAsciiAlpha(s[start - 1]) || s[start - 1] == '.')) --start;
    std::string tok = toLowerAscii(s.substr(start, dotPos - start));
    if (tok.empty()) return false;
    if ((tok.size() == 1 && isAsciiAlpha(tok[0])) || tok.find('.') != std::string::npos) return true;

    static const std::set<std::string> kAbbrevs = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc",
        "fig", "no", "vol", "pp", "al", "inc", "ltd", "corp", "co",
        "jan", "feb", "mar", "apr", "jun", "jul", "aug", "sep", "sept", "oct", "nov", "dec",
        "approx", "est", "dept", "govt", "min", "max", "sec", "tel", "ext", "eg", "ie",
        "vb", "vd", "bkz", "yy"
    };
    return kAbbrevs.count(tok) > 0;
}

size_t sentenceTerminatorLen(const std::string& s, size_t idx) {
    if (idx >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[idx]);
    if (b0 == 0xE3 && idx + 2 < s.size() &&
        static_cast<unsigned char>(s[idx + 1]) == 0x80 &&
        static_cast<unsigned char>(s[idx + 2]) == 0x82) return 3;
    if (b0 == 0xEF && idx + 2 < s.size() && static_cast<unsigned char>(s[idx + 1]) == 0xBC) {
        unsigned char b2 = static_cast<unsigned char>(s[idx + 2]);
        if (b2 == 0x81 || b2 == 0x9F) return 3;
    }
    if (b0 == 0xD8 && idx + 1 < s.size() && static_cast<unsigned char>(s[idx + 1]) == 0x9F) return 2;

    char c = s[idx];
    if (c == '!' || c == '?') {
        if (idx + 1 >= s.size()) return 1;
        unsigned char next = static_cast<unsigned char>(s[idx + 1]);
        return (next == ' ' || next == '"' || next == '\'' || next == ')' || next == ']' || next >= 0x80) ? 1 : 0;
    }
    if (c == '.') {
        if (isAbbreviationEndingAt(s, idx)) return 0;
        if (idx + 1 < s.size()) {
            unsigned char next = static_cast<unsigned char>(s[idx + 1]);
            if (next != ' ' && next != '"' && next != '\'' && next != ')' &&
                next != ']' && next != '\n' && next < 0x80) return 0;
        }
        return 1;
    }
    return 0;
}

bool linesHorizontallyCompatible(const RectI& a, const RectI& b, int avgLineH) {
    int overlapL = std::max(a.left, b.left), overlapR = std::min(a.right, b.right);
    if (overlapR > overlapL) {
        int minW = std::max(1, std::min(a.width(), b.width()));
        if ((overlapR - overlapL) >= minW * 0.25 || std::abs(a.left - b.left) <= avgLineH * 3) return true;
    }
    int cA = (a.left + a.right) / 2, cB = (b.left + b.right) / 2;
    return std::abs(cA - cB) <= std::max(a.width(), b.width()) / 2 + avgLineH;
}

bool shouldInsertSpaceBetween(const std::string& prevText, const std::string& nextText,
                              bool sameLine, const RectI* prevRect, const RectI* nextRect, int lineH) {
    if (prevText.empty() || nextText.empty()) return false;
    uint32_t prevCp = lastCodepoint(prevText), nextCp = firstCodepoint(nextText);
    bool prevCjk = isCjkIdeographCp(prevCp) || isKanaCp(prevCp) || isHangulCp(prevCp);
    bool nextCjk = isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isHangulCp(nextCp);
    if (isCjkOrFullwidthPunct(prevCp) || isCjkOrFullwidthPunct(nextCp)) return false;
    if (prevCjk && nextCjk) return false;
    if (prevCjk != nextCjk) {
        return sameLine && prevRect && nextRect &&
               (nextRect->left - prevRect->right) >= std::max(4, static_cast<int>(std::round(lineH * 0.26)));
    }
    return true;
}

bool lineHasMathGlyphs(const OcrLineBox& lb) {
    for (const auto& w : lb.words) {
        for (size_t pos = 0; pos < w.text.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(w.text, pos);
            if (cp == '=' || cp == '+' || cp == '<' || cp == '>' || cp == '^' ||
                (cp >= 0x2200 && cp <= 0x22FF) || isGreekCp(cp)) return true;
        }
    }
    return false;
}

bool lineLooksLikeShortUiMenuItem(const OcrLineBox& lb) {
    if (lb.words.empty() || lb.words.size() > 3) return false;
    std::string joined;
    for (size_t wi = 0; wi < lb.words.size(); ++wi) {
        if (wi > 0) joined.push_back(' ');
        joined += lb.words[wi].text;
    }
    if (joined.empty()) return false;
    if (isCjkDominantUtf8(joined)) {
        if (countUtf8Codepoints(joined) > 5) return false;
        for (size_t k = 0; k < joined.size(); ++k) if (sentenceTerminatorLen(joined, k) > 0) return false;
        return true;
    }
    if (joined.size() > 28 || trailingLineBreakHyphenLen(lb.words.back().text) > 0) return false;
    char lastCh = joined.back();
    if (lastCh == ',' || lastCh == ';' || lastCh == '.' || lastCh == '!' || lastCh == '?') return false;
    if (!isUnicodeUpperCp(firstCodepoint(lb.words.front().text))) return false;
    static const std::set<std::string> kProseTrail = {
        "the", "a", "an", "of", "to", "in", "on", "at", "by", "for", "with", "from",
        "and", "or", "but", "that", "which", "who", "as", "is", "are", "was", "were", "be"
    };
    return kProseTrail.count(toLowerAscii(cleanLookupToken(lb.words.back().text))) == 0;
}

} // namespace

bool textLooksLikeSentenceContext(const std::string& sentence, const std::string& word, bool checkOcrGarbled) {
    std::string trimmed = trimAscii(sentence);
    if (trimmed.empty() || (checkOcrGarbled && looksLikeGarbledOcrText(trimmed))) return false;

    std::string cleanSent = stripOuterForCompare(trimmed);
    std::string cleanWord = stripOuterForCompare(trimAscii(word));
    if (cleanSent.empty()) return false;
    if (!cleanWord.empty()) {
        const bool trMode = hasTurkishSpecificChars(cleanSent) || hasTurkishSpecificChars(cleanWord);
        if (toLowerUtf8(cleanSent, trMode) == toLowerUtf8(cleanWord, trMode)) return false;
    }

    bool hasCodeMathOp = false;
    bool hasParenPair = (trimmed.find('(') != std::string::npos && trimmed.find(')') != std::string::npos);
    for (size_t pos = 0; pos < trimmed.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
        if (cp == '=' || cp == ';' || isMathOperatorOrNotationCp(cp)) { hasCodeMathOp = true; break; }
    }
    if (hasCodeMathOp && (trimmed.size() >= 8 || hasParenPair)) return true;

    if (isCjkDominantUtf8(cleanSent)) {
        size_t nonWsCps = 0;
        bool hasCjkPunct = false;
        for (size_t pos = 0; pos < trimmed.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
            if (cp > 0x20 && cp != 0x3000) ++nonWsCps;
            if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF0C || cp == 0xFF1B ||
                cp == '.' || cp == '!' || cp == '?' || cp == ',') hasCjkPunct = true;
        }
        if (hasCjkPunct && nonWsCps >= 5) return true;
        const size_t sentCps = countUtf8Codepoints(cleanSent);
        const size_t wordCps = countUtf8Codepoints(cleanWord);
        return nonWsCps >= 6 && sentCps >= wordCps + 3;
    }

    std::vector<std::string> toks;
    for (size_t i = 0; i < trimmed.size(); ) {
        while (i < trimmed.size() && static_cast<unsigned char>(trimmed[i]) <= 0x20) ++i;
        if (i >= trimmed.size()) break;
        size_t s = i;
        while (i < trimmed.size() && static_cast<unsigned char>(trimmed[i]) > 0x20) ++i;
        toks.push_back(trimmed.substr(s, i - s));
    }
    if (toks.size() <= 1) return false;

    bool hasEndPunct = false;
    size_t endIdx = trimmed.size();
    while (endIdx > 0 && (trimmed[endIdx - 1] == '"' || trimmed[endIdx - 1] == '\'' ||
                          trimmed[endIdx - 1] == ')' || trimmed[endIdx - 1] == ']')) --endIdx;
    if (endIdx > 0) {
        if (endIdx >= 2 && static_cast<unsigned char>(trimmed[endIdx - 2]) == 0xD8 &&
            static_cast<unsigned char>(trimmed[endIdx - 1]) == 0x9F) {
            hasEndPunct = true;
        } else if (trimmed[endIdx - 1] == '!' || trimmed[endIdx - 1] == '?') {
            hasEndPunct = true;
        } else if (trimmed[endIdx - 1] == '.' && !(endIdx >= 2 && trimmed[endIdx - 2] == '.') &&
                   !isAbbreviationEndingAt(trimmed, endIdx - 1)) {
            hasEndPunct = true;
        }
    }

    bool hasClausePunct = false;
    for (size_t i = 0; i < trimmed.size(); ++i) {
        if (trimmed[i] == ',' || trimmed[i] == ';' ||
            (trimmed[i] == ':' && i + 1 < trimmed.size() && trimmed[i + 1] == ' ')) {
            hasClausePunct = true;
            break;
        }
    }
    if (toks.size() == 2) return hasEndPunct;
    if (toks.size() == 3) return hasEndPunct || hasClausePunct;

    if (!hasEndPunct && !hasClausePunct) {
        int casedAlphaWords = 0, upperStartWords = 0;
        bool hasProseGrammarWord = false;
        static const std::set<std::string> kProseWords = {
            "the", "is", "are", "was", "were", "have", "has", "had", "will", "would", "can", "could",
            "should", "must", "not", "don't", "doesn't", "didn't", "cannot", "you", "your", "we",
            "they", "their", "he", "she", "it", "this", "that", "these", "those", "with", "from",
            "into", "over", "under", "through", "between", "because", "when", "where", "while",
            "to", "of", "for", "by", "on", "in", "at"
        };
        for (const auto& t : toks) {
            std::string cl = stripOuterForCompare(t);
            if (cl.empty()) continue;
            uint32_t fcp = firstCodepoint(cl);
            if (isLatinLetterCp(fcp) || isCyrillicCp(fcp) || isGreekCp(fcp)) {
                ++casedAlphaWords;
                if (isUnicodeUpperCp(fcp)) ++upperStartWords;
            }
            if (kProseWords.count(toLowerAscii(cl)) > 0) hasProseGrammarWord = true;
        }
        if (casedAlphaWords >= 4 && upperStartWords == casedAlphaWords && !hasProseGrammarWord) return false;
    }
    return true;
}

namespace ocr_detail {

void extractParagraphAndSentence(const std::vector<OcrLineBox>& lines,
                                 int bestLine, int bestWord, int cjkSpanStart, int cjkSpanEnd,
                                 bool groupedCjk, int cursorX, int cursorY,
                                 const WordExistsFn& isKnownWord, OcrHit& hit) {
    std::vector<int> order(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        int cyA = (lines[a].screenRect.top + lines[a].screenRect.bottom) / 2;
        int cyB = (lines[b].screenRect.top + lines[b].screenRect.bottom) / 2;
        int minH = std::max(8, std::min(lines[a].screenRect.height(), lines[b].screenRect.height()));
        return (std::abs(cyA - cyB) > minH / 2) ? (cyA < cyB) : (lines[a].screenRect.left < lines[b].screenRect.left);
    });

    int bestPos = 0;
    for (int i = 0; i < static_cast<int>(order.size()); ++i) if (order[i] == bestLine) { bestPos = i; break; }

    const int baseH = std::max(10, lines[bestLine].screenRect.height());
    RectI paraBounds = lines[bestLine].screenRect;
    std::vector<int> cluster{ bestLine };
    const bool baseIsMath = lineHasMathGlyphs(lines[bestLine]);
    const bool baseIsShortMenu = lineLooksLikeShortUiMenuItem(lines[bestLine]);

    auto expandDir = [&](int step, size_t maxCluster) {
        RectI anchor = lines[bestLine].screenRect;
        for (int i = bestPos + step; i >= 0 && i < static_cast<int>(order.size()); i += step) {
            int idx = order[i];
            const RectI& r = lines[idx].screenRect;
            double ratio = static_cast<double>(std::max(8, r.height())) / baseH;
            bool mathPair = baseIsMath || lineHasMathGlyphs(lines[idx]);
            if (ratio < (mathPair ? 0.52 : 0.62) || ratio > (mathPair ? 1.90 : 1.60)) continue;

            int vgap = (step < 0) ? (anchor.top - r.bottom) : (r.top - anchor.bottom);
            if (vgap > static_cast<int>(baseH * 1.35)) break;
            if (vgap < -static_cast<int>(baseH * 0.6)) continue;
            if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;
            if (isGarbledOcrLine(lines[idx])) break;
            if (baseIsShortMenu && vgap >= static_cast<int>(baseH * 0.35) && lineLooksLikeShortUiMenuItem(lines[idx])) break;

            if (step < 0) { cluster.insert(cluster.begin(), idx); paraBounds.top = std::min(paraBounds.top, r.top); }
            else          { cluster.push_back(idx);               paraBounds.bottom = std::max(paraBounds.bottom, r.bottom); }
            paraBounds.left = std::min(paraBounds.left, r.left);
            paraBounds.right = std::max(paraBounds.right, r.right);
            anchor = r;
            if (cluster.size() >= maxCluster) break;
        }
    };
    expandDir(-1, 10);
    expandDir(+1, 14);
    hit.paragraphRect = paraBounds;

    struct LineJoin {
        bool active = false, keepHyphen = false, isMultiPartCompound = false;
        int prevWordIdx = -1, standaloneHyphenIdx = -1;
        std::string prevStem;
    };
    std::vector<LineJoin> joins(cluster.size());
    for (size_t ci = 1; ci < cluster.size(); ++ci) {
        const auto& prevLine = lines[cluster[ci - 1]];
        const auto& curLine = lines[cluster[ci]];
        if (prevLine.words.empty() || curLine.words.empty()) continue;
        const std::string& nextFirst = curLine.words.front().text;
        if (nextFirst.empty() || !isLatinLetterCp(firstCodepoint(nextFirst))) continue;

        LineJoin j;
        const int lastIdx = static_cast<int>(prevLine.words.size()) - 1;
        std::string stem;
        if (stripTrailingLineBreakHyphen(prevLine.words[lastIdx].text, stem)) {
            j.prevWordIdx = lastIdx;
            j.prevStem = std::move(stem);
        } else if (lastIdx >= 1 && isStandaloneHyphenToken(prevLine.words[lastIdx].text)) {
            const auto& pw = prevLine.words[lastIdx - 1];
            const auto& hw = prevLine.words[lastIdx];
            if (!pw.text.empty() && isLatinLetterCp(lastCodepoint(pw.text)) &&
                (hw.screenRect.left - pw.screenRect.right) <= baseH) {
                j.prevWordIdx = lastIdx - 1;
                j.standaloneHyphenIdx = lastIdx;
                j.prevStem = pw.text;
            }
        }
        if (j.prevWordIdx < 0) continue;

        std::string leftClean = cleanLookupToken(j.prevStem), rightClean = cleanLookupToken(nextFirst);
        if (leftClean.empty() || rightClean.empty()) continue;

        const char lastStemCh = j.prevStem.empty() ? '\0' : j.prevStem.back();
        const bool isMultiPart = (j.prevStem.find('-') != std::string::npos) ||
                                 (nextFirst.find('-') != std::string::npos) ||
                                 isAsciiUpper(lastStemCh) || isAsciiDigit(lastStemCh);
        bool keepHyphen = isMultiPart;
        if (!keepHyphen && isKnownWord) {
            if (isKnownWord(leftClean + rightClean)) keepHyphen = false;
            else if (isKnownWord(leftClean + "-" + rightClean) ||
                     (leftClean.size() >= 2 && rightClean.size() >= 2 && isKnownWord(leftClean) && isKnownWord(rightClean))) {
                keepHyphen = true;
            }
        }
        j.active = true; j.keepHyphen = keepHyphen; j.isMultiPartCompound = isMultiPart;
        joins[ci] = std::move(j);
    }

    std::string paragraph, lastEmittedText;
    size_t targetStart = std::string::npos, targetLen = 0, joinedTokStart = std::string::npos;
    bool joinedContainsTarget = false, lastWasDecimalDot = false;
    RectI lastEmittedRect{};
    int lastEmittedLine = -1;

    auto setTargetSpan = [&](size_t baseOff, const std::string& container) {
        size_t sub = container.find(hit.word);
        if (sub != std::string::npos) { targetStart = baseOff + sub; targetLen = hit.word.size(); }
        else { targetStart = baseOff; targetLen = container.size(); }
    };

    for (size_t ci = 0; ci < cluster.size(); ++ci) {
        int li = cluster[ci];
        const auto& line = lines[li];
        if (line.words.empty()) continue;
        const int lineH = std::max(8, line.screenRect.height());
        const bool curJoinsFromPrev = joins[ci].active;
        const bool nextJoins = (ci + 1 < cluster.size() && joins[ci + 1].active);

        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            if (nextJoins && wi == joins[ci + 1].standaloneHyphenIdx) continue;
            if (curJoinsFromPrev && wi == 0) {
                if (joins[ci].keepHyphen) paragraph.push_back('-');
                paragraph += line.words[0].text;
                lastEmittedText = line.words[0].text; lastEmittedRect = line.words[0].screenRect;
                lastEmittedLine = li; lastWasDecimalDot = false;
                if (li == bestLine && wi == bestWord) joinedContainsTarget = true;
                if (joinedContainsTarget && joinedTokStart != std::string::npos) {
                    std::string combinedRaw = paragraph.substr(joinedTokStart);
                    if (joins[ci].isMultiPartCompound && !hit.word.empty()) {
                        setTargetSpan(joinedTokStart, combinedRaw);
                    } else {
                        std::string combinedClean = cleanLookupToken(combinedRaw);
                        if (!combinedClean.empty()) {
                            hit.rawToken = combinedRaw;
                            hit.word = combinedClean;
                            setTargetSpan(joinedTokStart, combinedRaw);
                        }
                    }
                    joinedContainsTarget = false;
                }
                joinedTokStart = std::string::npos;
                continue;
            }

            const std::string* nextPtr = (wi + 1 < static_cast<int>(line.words.size())) ? &line.words[wi + 1].text : nullptr;
            std::string emitTok = (nextJoins && wi == joins[ci + 1].prevWordIdx) ? joins[ci + 1].prevStem : line.words[wi].text;
            const bool isDecimalDot = (emitTok == "\xEF\xBC\x8E" && !lastEmittedText.empty() && nextPtr && !nextPtr->empty() &&
                                       isAsciiDigit(lastEmittedText.back()) && isAsciiDigit(nextPtr->front()));
            if (isDecimalDot) emitTok = ".";

            if (!paragraph.empty() && !isDecimalDot && !lastWasDecimalDot &&
                shouldInsertSpaceBetween(lastEmittedText, emitTok, lastEmittedLine == li,
                                         &lastEmittedRect, &line.words[wi].screenRect, lineH)) {
                paragraph.push_back(' ');
            }
            size_t tokStart = paragraph.size();
            paragraph += emitTok;
            lastEmittedText = emitTok; lastEmittedRect = line.words[wi].screenRect;
            lastEmittedLine = li; lastWasDecimalDot = isDecimalDot;

            if (nextJoins && wi == joins[ci + 1].prevWordIdx) {
                joinedTokStart = tokStart;
                joinedContainsTarget = (li == bestLine && (wi == bestWord || bestWord == joins[ci + 1].standaloneHyphenIdx));
                continue;
            }
            if (li == bestLine) {
                if (groupedCjk) {
                    if (wi == cjkSpanStart) targetStart = tokStart;
                    if (wi == cjkSpanEnd && targetStart != std::string::npos) targetLen = paragraph.size() - targetStart;
                } else if (wi == bestWord) {
                    setTargetSpan(tokStart, emitTok);
                }
            }
        }
    }

    if (paragraph.empty() || targetStart == std::string::npos) {
        hit.sentence = hit.rawToken; hit.wordOffsetInSentence = 0; hit.wordLenInSentence = hit.word.size();
        return;
    }

    size_t sentStart = 0;
    for (size_t i = targetStart; i > 0; --i) {
        size_t idx = i - 1, tlen = sentenceTerminatorLen(paragraph, idx);
        if (tlen > 0 && idx + tlen <= targetStart) {
            size_t cand = idx + tlen;
            while (cand < targetStart && (paragraph[cand] == ' ' || paragraph[cand] == '"' ||
                   paragraph[cand] == '\'' || paragraph[cand] == ')' || paragraph[cand] == ']')) ++cand;
            sentStart = cand;
            break;
        }
    }
    size_t sentEnd = paragraph.size();
    for (size_t i = targetStart + targetLen; i < paragraph.size(); ++i) {
        size_t tlen = sentenceTerminatorLen(paragraph, i);
        if (tlen > 0) {
            sentEnd = i + tlen;
            if (sentEnd < paragraph.size() && (paragraph[sentEnd] == '"' || paragraph[sentEnd] == '\'')) ++sentEnd;
            break;
        }
    }

    constexpr size_t kMaxSentenceChars = 340;
    if (sentEnd - sentStart > kMaxSentenceChars) {
        size_t newStart = (targetStart > 140) ? std::max(sentStart, targetStart - 140) : sentStart;
        while (newStart < targetStart && (static_cast<unsigned char>(paragraph[newStart]) & 0xC0) == 0x80) ++newStart;
        if (newStart > sentStart) {
            size_t sp = paragraph.find(' ', newStart);
            if (sp != std::string::npos && sp < targetStart) newStart = sp + 1;
        }
        size_t newEnd = std::min(sentEnd, newStart + kMaxSentenceChars);
        while (newEnd > targetStart + targetLen && newEnd < paragraph.size() &&
               (static_cast<unsigned char>(paragraph[newEnd]) & 0xC0) == 0x80) --newEnd;
        if (newEnd < sentEnd) {
            size_t sp = paragraph.rfind(' ', newEnd);
            if (sp != std::string::npos && sp > targetStart + targetLen) newEnd = sp;
        }
        sentStart = newStart; sentEnd = newEnd;
    }

    hit.sentence = paragraph.substr(sentStart, sentEnd - sentStart);
    hit.wordOffsetInSentence = targetStart - sentStart;
    hit.wordLenInSentence = targetLen;
    hit.hasSentenceContext = textLooksLikeSentenceContext(hit.sentence, hit.word);

    // Collect concise nearby UI/scene text clues outside the clustered paragraph
    std::set<int> clusterSet(cluster.begin(), cluster.end());
    std::set<std::string> seenLow{ toLowerUtf8(trimAscii(hit.word)) };
    size_t totalBytes = 0;
    auto pushSnippet = [&](const std::string& raw) {
        if (hit.nearbyUiTexts.size() >= 10 || totalBytes >= 260) return;
        std::string s = trimAscii(raw);
        if (s.empty() || looksLikeGarbledOcrText(s)) return;
        if (!seenLow.insert(toLowerUtf8(s)).second) return;
        totalBytes += s.size();
        hit.nearbyUiTexts.push_back(std::move(s));
    };
    if (!hit.hasSentenceContext && !hit.sentence.empty()) pushSnippet(hit.sentence);

    std::vector<std::pair<double, int>> cands;
    for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
        if (clusterSet.count(li) > 0 || lines[li].words.empty() || isGarbledOcrLine(lines[li])) continue;
        cands.push_back({ pointToRectDistSq(cursorX, cursorY, lines[li].screenRect), li });
    }
    std::sort(cands.begin(), cands.end());
    for (const auto& [_, li] : cands) {
        const auto& lb = lines[li];
        std::string s;
        const int lh = std::max(8, lb.screenRect.height());
        for (size_t wi = 0; wi < lb.words.size(); ++wi) {
            if (wi > 0 && shouldInsertSpaceBetween(lb.words[wi - 1].text, lb.words[wi].text, true,
                                                   &lb.words[wi - 1].screenRect, &lb.words[wi].screenRect, lh)) {
                s.push_back(' ');
            }
            s += lb.words[wi].text;
        }
        pushSnippet(trimAscii(truncateUtf8Bytes(trimAscii(s), 64)));
        if (hit.nearbyUiTexts.size() >= 10 || totalBytes >= 260) break;
    }
}

} // namespace ocr_detail

} // namespace hoverdict
