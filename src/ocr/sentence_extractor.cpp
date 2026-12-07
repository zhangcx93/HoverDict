#include "ocr/sentence_extractor.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace hoverdict {

namespace {

bool isAsciiLetter(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

size_t trailingLineBreakHyphenLen(const std::string& s) {
    if (s.empty()) return 0;
    if (s.back() == '-') return 1;
    if (s.size() >= 2 &&
        static_cast<unsigned char>(s[s.size() - 2]) == 0xC2 &&
        static_cast<unsigned char>(s[s.size() - 1]) == 0xAD) {
        return 2; // U+00AD soft hyphen
    }
    if (s.size() >= 3 &&
        static_cast<unsigned char>(s[s.size() - 3]) == 0xE2 &&
        static_cast<unsigned char>(s[s.size() - 2]) == 0x80) {
        unsigned char b2 = static_cast<unsigned char>(s[s.size() - 1]);
        if (b2 == 0x90 || b2 == 0x91 || b2 == 0x93) {
            return 3; // U+2010 hyphen, U+2011 non-breaking hyphen, U+2013 en dash
        }
    }
    return 0;
}

bool isStandaloneHyphenToken(const std::string& tok) {
    size_t hlen = trailingLineBreakHyphenLen(tok);
    return hlen > 0 && hlen == tok.size();
}

bool stripTrailingLineBreakHyphen(const std::string& tok, std::string& outStem) {
    size_t hlen = trailingLineBreakHyphenLen(tok);
    if (hlen == 0 || tok.size() <= hlen) return false;
    if (!isAsciiLetter(tok[tok.size() - hlen - 1])) return false;
    outStem = tok.substr(0, tok.size() - hlen);
    return true;
}

bool isAbbreviationEndingAt(const std::string& s, size_t dotPos) {
    if (dotPos == 0 || dotPos >= s.size() || s[dotPos] != '.') return false;

    // Decimal number like 3.14
    if (dotPos + 1 < s.size() &&
        std::isdigit(static_cast<unsigned char>(s[dotPos - 1])) &&
        std::isdigit(static_cast<unsigned char>(s[dotPos + 1]))) {
        return true;
    }

    // Ellipsis "..."
    if ((dotPos + 1 < s.size() && s[dotPos + 1] == '.') ||
        (dotPos >= 1 && s[dotPos - 1] == '.')) {
        return true;
    }

    // Extract token immediately before dot
    size_t start = dotPos;
    while (start > 0 && (isAsciiLetter(s[start - 1]) || s[start - 1] == '.')) {
        --start;
    }
    std::string tok = toLowerAscii(s.substr(start, dotPos - start));
    if (tok.empty()) return false;

    // Single capital initial e.g. "J. K. Rowling" or "U.S."
    if (tok.size() == 1 && isAsciiLetter(tok[0])) return true;
    if (tok.find('.') != std::string::npos) return true; // e.g. "u.s", "e.g", "i.e", "ph.d"

    static const std::set<std::string> kAbbrevs = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc",
        "fig", "no", "vol", "pp", "al", "inc", "ltd", "corp", "co",
        "jan", "feb", "mar", "apr", "jun", "jul", "aug", "sep", "sept", "oct", "nov", "dec",
        "approx", "est", "dept", "govt", "min", "max", "sec", "tel", "ext", "eg", "ie"
    };
    return kAbbrevs.count(tok) > 0;
}

bool isSentenceTerminator(const std::string& s, size_t idx) {
    char c = s[idx];
    if (c == '!' || c == '?') {
        // Make sure it isn't mid-word
        return (idx + 1 >= s.size() || s[idx + 1] == ' ' || s[idx + 1] == '"' ||
                s[idx + 1] == '\'' || s[idx + 1] == ')' || s[idx + 1] == ']');
    }
    if (c == '.') {
        if (isAbbreviationEndingAt(s, idx)) return false;
        // Must be followed by end, whitespace, or closing quote/paren
        if (idx + 1 < s.size()) {
            char next = s[idx + 1];
            if (next != ' ' && next != '"' && next != '\'' && next != ')' && next != ']' && next != '\n') {
                return false; // e.g. "example.com" or "foo.bar"
            }
        }
        return true;
    }
    return false;
}

double pointToRectDistSq(int px, int py, const RectI& r) {
    int dx = 0;
    if (px < r.left) dx = r.left - px;
    else if (px > r.right) dx = px - r.right;
    int dy = 0;
    if (py < r.top) dy = r.top - py;
    else if (py > r.bottom) dy = py - r.bottom;
    return static_cast<double>(dx) * dx + static_cast<double>(dy) * dy;
}

bool linesHorizontallyCompatible(const RectI& a, const RectI& b, int avgLineH) {
    int overlapL = std::max(a.left, b.left);
    int overlapR = std::min(a.right, b.right);
    if (overlapR > overlapL) {
        int overlap = overlapR - overlapL;
        int minW = std::max(1, std::min(a.width(), b.width()));
        // Either substantial overlap, or left margins align closely (short last line of paragraph)
        if (overlap >= minW * 0.25) return true;
        if (std::abs(a.left - b.left) <= avgLineH * 3) return true;
    }
    // Also allow centered short lines (e.g. game subtitles!)
    int centerA = (a.left + a.right) / 2;
    int centerB = (b.left + b.right) / 2;
    if (std::abs(centerA - centerB) <= std::max(a.width(), b.width()) / 2 + avgLineH) {
        return true;
    }
    return false;
}

} // namespace

std::string cleanLookupToken(const std::string& rawToken) {
    if (rawToken.empty()) return {};

    // Normalize smart quotes / unicode apostrophes (U+2018, U+2019 -> ')
    std::string norm;
    norm.reserve(rawToken.size());
    for (size_t i = 0; i < rawToken.size(); ) {
        unsigned char c = static_cast<unsigned char>(rawToken[i]);
        if (c == 0xE2 && i + 2 < rawToken.size() &&
            static_cast<unsigned char>(rawToken[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(rawToken[i + 2]) == 0x98 ||
             static_cast<unsigned char>(rawToken[i + 2]) == 0x99)) {
            norm.push_back('\'');
            i += 3;
        } else if (c == 0xC2 && i + 1 < rawToken.size() &&
                   static_cast<unsigned char>(rawToken[i + 1]) == 0xAD) {
            // Strip U+00AD soft hyphen
            i += 2;
        } else if (c == 0xE2 && i + 2 < rawToken.size() &&
                   static_cast<unsigned char>(rawToken[i + 1]) == 0x80 &&
                   (static_cast<unsigned char>(rawToken[i + 2]) == 0x90 ||
                    static_cast<unsigned char>(rawToken[i + 2]) == 0x91 ||
                    static_cast<unsigned char>(rawToken[i + 2]) == 0x93 ||
                    static_cast<unsigned char>(rawToken[i + 2]) == 0x94)) {
            norm.push_back('-');
            i += 3;
        } else {
            norm.push_back(rawToken[i]);
            ++i;
        }
    }

    // Strip leading non-letter characters
    size_t a = 0;
    while (a < norm.size() && !isAsciiLetter(norm[a])) ++a;
    // Strip trailing non-letter characters
    size_t b = norm.size();
    while (b > a && !isAsciiLetter(norm[b - 1])) --b;
    if (a >= b) return {};

    std::string core = norm.substr(a, b - a);

    // Strip trailing possessive 's (keep contractions like don't / it's handled in lemmatizer too)
    if (core.size() > 2 && core.substr(core.size() - 2) == "'s") {
        core.resize(core.size() - 2);
    }

    // If token contains internal punctuation like "word/other" or "foo.bar", reject or keep valid word chars
    bool hasLetter = false;
    for (char c : core) {
        if (isAsciiLetter(c)) hasLetter = true;
        else if (c != '\'' && c != '-') {
            // Split on slash/dot/colon if OCR merged two tokens (e.g. "status:active")
            break;
        }
    }
    if (!hasLetter) return {};

    // Trim at first invalid internal separator if any (like ':' or '/')
    size_t cut = 0;
    while (cut < core.size() && (isAsciiLetter(core[cut]) || core[cut] == '\'' || core[cut] == '-')) {
        ++cut;
    }
    if (cut > 0 && cut < core.size()) {
        core.resize(cut);
        while (!core.empty() && !isAsciiLetter(core.back())) core.pop_back();
    }

    return core;
}

OcrHit extractHoveredWordAndSentence(const std::vector<OcrLineBox>& lines,
                                     int cursorX,
                                     int cursorY,
                                     uint32_t dpi,
                                     const WordExistsFn& isKnownWord) {
    OcrHit hit;
    if (lines.empty()) return hit;

    const float scale = static_cast<float>(dpi) / 96.0f;
    const int padX = std::max(3, static_cast<int>(std::round(4.0f * scale)));
    const int padY = std::max(4, static_cast<int>(std::round(6.0f * scale)));
    const double maxDistPx = 22.0 * scale;
    const double maxDistSq = maxDistPx * maxDistPx;

    int bestLine = -1;
    int bestWord = -1;
    double bestDistSq = std::numeric_limits<double>::max();
    bool exactHit = false;

    for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
        const auto& line = lines[li];
        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            const auto& w = line.words[wi];
            std::string cleaned = cleanLookupToken(w.text);
            if (cleaned.empty()) continue;

            if (w.screenRect.contains(cursorX, cursorY, 0, 0)) {
                bestLine = li;
                bestWord = wi;
                bestDistSq = 0.0;
                exactHit = true;
                break;
            }
            if (w.screenRect.contains(cursorX, cursorY, padX, padY)) {
                double d = pointToRectDistSq(cursorX, cursorY, w.screenRect);
                if (!exactHit && d < bestDistSq) {
                    bestLine = li;
                    bestWord = wi;
                    bestDistSq = d;
                }
            } else {
                double d = pointToRectDistSq(cursorX, cursorY, w.screenRect);
                if (!exactHit && d <= maxDistSq && d < bestDistSq) {
                    bestLine = li;
                    bestWord = wi;
                    bestDistSq = d;
                }
            }
        }
        if (exactHit) break;
    }

    if (bestLine < 0 || bestWord < 0) {
        return hit;
    }

    const auto& matchedWord = lines[bestLine].words[bestWord];
    hit.found = true;
    hit.rawToken = matchedWord.text;
    hit.word = cleanLookupToken(matchedWord.text);
    hit.wordRect = matchedWord.screenRect;

    // Sort candidate line indices top-to-bottom, left-to-right
    std::vector<int> order(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        int cyA = (lines[a].screenRect.top + lines[a].screenRect.bottom) / 2;
        int cyB = (lines[b].screenRect.top + lines[b].screenRect.bottom) / 2;
        int minH = std::max(8, std::min(lines[a].screenRect.height(), lines[b].screenRect.height()));
        if (std::abs(cyA - cyB) > minH / 2) return cyA < cyB;
        return lines[a].screenRect.left < lines[b].screenRect.left;
    });

    // Find bestLine's position in reading order
    int bestPos = 0;
    for (int i = 0; i < static_cast<int>(order.size()); ++i) {
        if (order[i] == bestLine) { bestPos = i; break; }
    }

    // Collect contiguous paragraph lines around bestLine
    const int baseH = std::max(10, lines[bestLine].screenRect.height());
    RectI paraBounds = lines[bestLine].screenRect;
    std::vector<int> cluster;
    cluster.push_back(bestLine);

    // Expand upward
    RectI prevRect = lines[bestLine].screenRect;
    for (int i = bestPos - 1; i >= 0; --i) {
        int idx = order[i];
        const RectI& r = lines[idx].screenRect;
        int h = std::max(8, r.height());
        double ratio = static_cast<double>(h) / static_cast<double>(baseH);
        if (ratio < 0.55 || ratio > 1.85) continue;

        int vgap = prevRect.top - r.bottom;
        if (vgap > static_cast<int>(baseH * 1.9)) break; // Paragraph break
        if (vgap < -static_cast<int>(baseH * 0.6)) continue; // Same visual row on another column
        if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;

        cluster.insert(cluster.begin(), idx);
        paraBounds.left = std::min(paraBounds.left, r.left);
        paraBounds.right = std::max(paraBounds.right, r.right);
        paraBounds.top = std::min(paraBounds.top, r.top);
        prevRect = r;
        if (cluster.size() >= 10) break;
    }

    // Expand downward
    RectI nextAnchor = lines[bestLine].screenRect;
    for (int i = bestPos + 1; i < static_cast<int>(order.size()); ++i) {
        int idx = order[i];
        const RectI& r = lines[idx].screenRect;
        int h = std::max(8, r.height());
        double ratio = static_cast<double>(h) / static_cast<double>(baseH);
        if (ratio < 0.55 || ratio > 1.85) continue;

        int vgap = r.top - nextAnchor.bottom;
        if (vgap > static_cast<int>(baseH * 1.9)) break;
        if (vgap < -static_cast<int>(baseH * 0.6)) continue;
        if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;

        cluster.push_back(idx);
        paraBounds.left = std::min(paraBounds.left, r.left);
        paraBounds.right = std::max(paraBounds.right, r.right);
        paraBounds.bottom = std::max(paraBounds.bottom, r.bottom);
        nextAnchor = r;
        if (cluster.size() >= 14) break;
    }

    hit.paragraphRect = paraBounds;

    // Detect line-break hyphenated words spanning adjacent lines (e.g. "repre-" + "sentations" ->
    // "representations", or true compounds like "compartment-" + "specific" -> "compartment-specific").
    struct LineJoin {
        bool active = false;
        bool keepHyphen = false;
        int prevWordIdx = -1;
        int standaloneHyphenIdx = -1;
        std::string prevStem;
    };
    std::vector<LineJoin> joins(cluster.size());
    for (size_t ci = 1; ci < cluster.size(); ++ci) {
        const auto& prevLine = lines[cluster[ci - 1]];
        const auto& curLine = lines[cluster[ci]];
        if (prevLine.words.empty() || curLine.words.empty()) continue;
        const std::string& nextFirst = curLine.words.front().text;
        if (nextFirst.empty() || !isAsciiLetter(nextFirst[0])) continue;

        LineJoin j;
        const int lastIdx = static_cast<int>(prevLine.words.size()) - 1;
        std::string stem;
        if (stripTrailingLineBreakHyphen(prevLine.words[lastIdx].text, stem)) {
            j.prevWordIdx = lastIdx;
            j.prevStem = std::move(stem);
        } else if (lastIdx >= 1 && isStandaloneHyphenToken(prevLine.words[lastIdx].text)) {
            const auto& prevWord = prevLine.words[lastIdx - 1];
            const auto& hyphWord = prevLine.words[lastIdx];
            int gap = hyphWord.screenRect.left - prevWord.screenRect.right;
            if (!prevWord.text.empty() && isAsciiLetter(prevWord.text.back()) && gap <= baseH) {
                j.prevWordIdx = lastIdx - 1;
                j.standaloneHyphenIdx = lastIdx;
                j.prevStem = prevWord.text;
            }
        }
        if (j.prevWordIdx < 0) continue;

        std::string leftClean = cleanLookupToken(j.prevStem);
        std::string rightClean = cleanLookupToken(nextFirst);
        if (leftClean.empty() || rightClean.empty()) continue;

        bool keepHyphen = false;
        if (isKnownWord) {
            std::string merged = leftClean + rightClean;
            std::string hyphened = leftClean + "-" + rightClean;
            if (isKnownWord(merged)) {
                keepHyphen = false;
            } else if (isKnownWord(hyphened)) {
                keepHyphen = true;
            } else if (leftClean.size() >= 2 && rightClean.size() >= 2 &&
                       isKnownWord(leftClean) && isKnownWord(rightClean)) {
                keepHyphen = true;
            }
        }
        j.active = true;
        j.keepHyphen = keepHyphen;
        joins[ci] = std::move(j);
    }

    // Join paragraph lines word-by-word while tracking exact offset & reassembled token of hovered word
    std::string paragraph;
    size_t targetStart = std::string::npos;
    size_t targetLen = 0;
    size_t joinedTokStart = std::string::npos;
    bool joinedContainsTarget = false;

    for (size_t ci = 0; ci < cluster.size(); ++ci) {
        int li = cluster[ci];
        const auto& line = lines[li];
        if (line.words.empty()) continue;

        const bool curJoinsFromPrev = joins[ci].active;
        const bool nextJoins = (ci + 1 < cluster.size() && joins[ci + 1].active);

        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            if (nextJoins && wi == joins[ci + 1].standaloneHyphenIdx) {
                continue;
            }

            if (curJoinsFromPrev && wi == 0) {
                if (joins[ci].keepHyphen) paragraph.push_back('-');
                paragraph += line.words[0].text;
                if (li == bestLine && wi == bestWord) {
                    joinedContainsTarget = true;
                }
                if (joinedContainsTarget && joinedTokStart != std::string::npos) {
                    std::string combinedRaw = paragraph.substr(joinedTokStart);
                    std::string combinedClean = cleanLookupToken(combinedRaw);
                    if (!combinedClean.empty()) {
                        hit.rawToken = combinedRaw;
                        hit.word = combinedClean;
                        size_t sub = combinedRaw.find(hit.word);
                        if (sub != std::string::npos) {
                            targetStart = joinedTokStart + sub;
                            targetLen = hit.word.size();
                        } else {
                            targetStart = joinedTokStart;
                            targetLen = combinedRaw.size();
                        }
                    }
                    joinedContainsTarget = false;
                }
                joinedTokStart = std::string::npos;
                continue;
            }

            if (!paragraph.empty()) paragraph.push_back(' ');
            size_t tokStart = paragraph.size();

            if (nextJoins && wi == joins[ci + 1].prevWordIdx) {
                paragraph += joins[ci + 1].prevStem;
                joinedTokStart = tokStart;
                joinedContainsTarget = (li == bestLine &&
                    (wi == bestWord || bestWord == joins[ci + 1].standaloneHyphenIdx));
                continue;
            }

            paragraph += line.words[wi].text;
            if (li == bestLine && wi == bestWord) {
                // Find the clean word inside the raw token
                size_t sub = line.words[wi].text.find(hit.word);
                if (sub != std::string::npos) {
                    targetStart = tokStart + sub;
                    targetLen = hit.word.size();
                } else {
                    targetStart = tokStart;
                    targetLen = line.words[wi].text.size();
                }
            }
        }
    }

    if (paragraph.empty() || targetStart == std::string::npos) {
        hit.sentence = hit.rawToken;
        hit.wordOffsetInSentence = 0;
        hit.wordLenInSentence = hit.word.size();
        return hit;
    }

    // Expand backward to sentence start
    size_t sentStart = 0;
    for (size_t i = targetStart; i > 0; --i) {
        size_t idx = i - 1;
        if (isSentenceTerminator(paragraph, idx)) {
            size_t cand = idx + 1;
            while (cand < targetStart &&
                   (paragraph[cand] == ' ' || paragraph[cand] == '"' ||
                    paragraph[cand] == '\'' || paragraph[cand] == ')' || paragraph[cand] == ']')) {
                ++cand;
            }
            sentStart = cand;
            break;
        }
    }

    // Expand forward to sentence end
    size_t sentEnd = paragraph.size();
    for (size_t i = targetStart + targetLen; i < paragraph.size(); ++i) {
        if (isSentenceTerminator(paragraph, i)) {
            sentEnd = i + 1;
            // Include closing quote if immediately attached
            if (sentEnd < paragraph.size() && (paragraph[sentEnd] == '"' || paragraph[sentEnd] == '\'')) {
                ++sentEnd;
            }
            break;
        }
    }

    // Cap overly long unpunctuated OCR runs cleanly on word boundaries around the target word
    constexpr size_t kMaxSentenceChars = 340;
    if (sentEnd - sentStart > kMaxSentenceChars) {
        size_t newStart = (targetStart > 140) ? std::max(sentStart, targetStart - 140) : sentStart;
        if (newStart > sentStart) {
            size_t sp = paragraph.find(' ', newStart);
            if (sp != std::string::npos && sp < targetStart) newStart = sp + 1;
        }
        size_t newEnd = std::min(sentEnd, newStart + kMaxSentenceChars);
        if (newEnd < sentEnd) {
            size_t sp = paragraph.rfind(' ', newEnd);
            if (sp != std::string::npos && sp > targetStart + targetLen) newEnd = sp;
        }
        sentStart = newStart;
        sentEnd = newEnd;
    }

    hit.sentence = paragraph.substr(sentStart, sentEnd - sentStart);
    hit.wordOffsetInSentence = targetStart - sentStart;
    hit.wordLenInSentence = targetLen;
    return hit;
}

} // namespace hoverdict
