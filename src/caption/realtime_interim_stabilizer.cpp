#include "caption/realtime_interim_stabilizer.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/utf8.h"

#include <algorithm>

namespace hoverdict {

namespace {

bool isAsciiWordChar(uint32_t cp) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
           (cp >= '0' && cp <= '9');
}

bool isApostropheCp(uint32_t cp) {
    return cp == '\'' || cp == 0x2019u;
}

bool isWhitespaceCp(uint32_t cp) {
    return cp <= 0x20u || cp == 0x3000u || cp == 0x00A0u || cp == 0xFEFFu;
}

bool isPunctOrSymbolCp(uint32_t cp) {
    if (isWhitespaceCp(cp)) return false;
    if (cp < 0x80u) return !isAsciiWordChar(cp);
    if (isUnspacedScriptCp(cp)) return false;
    if ((cp >= 0x00A1u && cp <= 0x00BFu) ||
        (cp >= 0x2000u && cp <= 0x206Fu) ||
        (cp >= 0x2190u && cp <= 0x2BFFu) ||
        (cp >= 0x3000u && cp <= 0x303Fu) ||
        (cp >= 0xFE30u && cp <= 0xFE6Fu) ||
        (cp >= 0xFF01u && cp <= 0xFF0Fu) ||
        (cp >= 0xFF1Au && cp <= 0xFF20u) ||
        (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
        (cp >= 0xFF5Bu && cp <= 0xFF65u)) {
        return true;
    }
    return false;
}

// Punctuation that logically attaches to the end of the preceding spoken token when slicing prefixes
// (never crossing whitespace, opening quotes/brackets, or connector hyphens/slashes).
bool isAttachableTrailingPunctCp(uint32_t cp) {
    switch (cp) {
        case '.': case ',': case ';': case ':': case '!': case '?': case ')': case ']': case '}': case '%':
        case 0x3001u: case 0x3002u: case 0xFF0Cu: case 0xFF0Eu: case 0xFF1Au: case 0xFF1Bu:
        case 0xFF01u: case 0xFF1Fu: case 0xFF09u: case 0x300Du: case 0x300Fu: case 0x3011u:
        case 0x300Bu: case 0x201Du: case 0x2019u: case 0x2026u:
            return true;
        default:
            return false;
    }
}

bool isSpacedNonAsciiWordCp(uint32_t cp) {
    return cp >= 0x80u && !isWhitespaceCp(cp) && !isUnspacedScriptCp(cp) && !isPunctOrSymbolCp(cp);
}

std::string lowerAsciiSpan(const std::string& s, size_t start, size_t end) {
    std::string out;
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c));
    }
    return out;
}

std::string makeTokenKey(const std::string& s, size_t start, size_t end) {
    std::string key = normalizeCaptionCompareKey(s.substr(start, end - start));
    if (key.empty()) key = lowerAsciiSpan(s, start, end);
    return key;
}

size_t skipSeparatorsAfterByte(const std::string& s, size_t pos) {
    while (pos < s.size()) {
        size_t next = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, next);
        if (isWhitespaceCp(cp) || isPunctOrSymbolCp(cp)) {
            pos = next;
        } else {
            break;
        }
    }
    return pos;
}

bool unitsMatchAt(const std::vector<RealtimeInterimStabilizer::TokenUnit>& a, size_t aOff,
                  const std::vector<RealtimeInterimStabilizer::TokenUnit>& b, size_t bOff,
                  size_t len) {
    if (aOff + len > a.size() || bOff + len > b.size()) return false;
    for (size_t i = 0; i < len; ++i) {
        if (a[aOff + i].key != b[bOff + i].key) return false;
    }
    return true;
}

struct MappedBailianWordByteSpan {
    size_t startByte = 0;
    size_t endByte = 0;
    bool fixed = false;
};

std::vector<MappedBailianWordByteSpan> mapBailianWordByteSpans(
    const std::string& rawText,
    const std::vector<BailianWordSpan>& words) {
    std::vector<MappedBailianWordByteSpan> spans;
    spans.reserve(words.size());
    size_t matchPos = 0;
    for (const auto& w : words) {
        if (w.text.empty()) continue;
        if (matchPos < rawText.size() && rawText[matchPos] == ' ' && w.text[0] != ' ') {
            ++matchPos;
        }
        if (matchPos + w.text.size() <= rawText.size() &&
            rawText.compare(matchPos, w.text.size(), w.text) == 0) {
            const size_t s = matchPos + (w.text[0] == ' ' ? 1u : 0u);
            const size_t e = matchPos + w.text.size();
            spans.push_back(MappedBailianWordByteSpan{ s, e, w.fixed });
            matchPos = e;
        } else {
            break;
        }
    }
    return spans;
}

size_t countUnfixedWordSpansInUnit(const RealtimeInterimStabilizer::TokenUnit& unit,
                                   const std::vector<MappedBailianWordByteSpan>& wordSpans) {
    size_t cnt = 0;
    for (const auto& ws : wordSpans) {
        if (!ws.fixed && ws.endByte > unit.startByte && ws.startByte < unit.endByte) {
            ++cnt;
        }
    }
    return cnt;
}

bool isWarmupDwellOnsetSafe(const std::vector<RealtimeInterimStabilizer::TokenUnit>& units,
                            const std::string& normKey) {
    if (units.empty() || normKey.empty()) return false;
    if (units.size() >= 2u) return true;
    const size_t cps = countUtf8Codepoints(normKey);
    return cps >= 4u || (units[0].isUnspaced && cps >= 2u);
}

} // namespace

void RealtimeInterimStabilizer::reset() {
    textHist_.clear();
    firstRawText_.clear();
    emitted_.clear();
    emittedNorm_.clear();
    emittedUnits_.clear();
    firstSameKeyMs_ = 0;
    lastFrameMs_ = 0;
}

std::vector<RealtimeInterimStabilizer::TokenUnit>
RealtimeInterimStabilizer::tokenizeSpokenUnits(const std::string& s) {
    std::vector<TokenUnit> out;
    size_t i = 0;
    while (i < s.size()) {
        size_t next = i;
        const uint32_t cp = decodeUtf8Codepoint(s, next);
        if (isWhitespaceCp(cp) || isPunctOrSymbolCp(cp)) {
            i = next;
            continue;
        }
        const size_t start = i;
        bool unspaced = false;
        if (isAsciiWordChar(cp)) {
            i = next;
            while (i < s.size()) {
                size_t probe = i;
                const uint32_t c2 = decodeUtf8Codepoint(s, probe);
                if (isAsciiWordChar(c2)) {
                    i = probe;
                } else if (isApostropheCp(c2) && probe < s.size()) {
                    size_t after = probe;
                    const uint32_t c3 = decodeUtf8Codepoint(s, after);
                    if (isAsciiWordChar(c3)) i = after;
                    else break;
                } else {
                    break;
                }
            }
        } else if (isUnspacedScriptCp(cp)) {
            unspaced = true;
            i = next;
        } else if (isSpacedNonAsciiWordCp(cp)) {
            i = next;
            while (i < s.size()) {
                size_t probe = i;
                const uint32_t c2 = decodeUtf8Codepoint(s, probe);
                if (isSpacedNonAsciiWordCp(c2)) {
                    i = probe;
                } else if (isApostropheCp(c2) && probe < s.size()) {
                    size_t after = probe;
                    const uint32_t c3 = decodeUtf8Codepoint(s, after);
                    if (isSpacedNonAsciiWordCp(c3)) i = after;
                    else break;
                } else {
                    break;
                }
            }
        } else {
            i = next;
        }

        const size_t endByte = i;
        size_t endWithPunct = endByte;
        bool followedByPunct = false;
        size_t p = endByte;
        while (p < s.size()) {
            size_t pNext = p;
            const uint32_t pCp = decodeUtf8Codepoint(s, pNext);
            if (isAttachableTrailingPunctCp(pCp)) {
                followedByPunct = true;
                endWithPunct = pNext;
                p = pNext;
            } else {
                if (isPunctOrSymbolCp(pCp)) followedByPunct = true;
                break;
            }
        }
        std::string key = makeTokenKey(s, start, endByte);
        if (!key.empty()) {
            out.push_back(TokenUnit{ std::move(key), start, endByte, endWithPunct, followedByPunct, unspaced });
        }
    }
    return out;
}

size_t RealtimeInterimStabilizer::lcpTokenUnits(const std::vector<TokenUnit>& a,
                                                const std::vector<TokenUnit>& b) {
    const size_t n = std::min(a.size(), b.size());
    size_t k = 0;
    while (k < n && a[k].key == b[k].key) {
        ++k;
    }
    return k;
}

std::string RealtimeInterimStabilizer::extractPrefixMatchingWords(
    const std::string& rawText,
    const std::vector<BailianWordSpan>& words,
    size_t count) {
    const size_t limit = std::min(count, words.size());
    if (limit == 0) return {};

    size_t matchPos = 0;
    std::string fallbackJoined;
    bool aligned = true;
    for (size_t i = 0; i < limit; ++i) {
        const std::string& piece = words[i].text;
        if (piece.empty()) continue;
        fallbackJoined += piece;
        if (!aligned) continue;
        if (matchPos < rawText.size() && rawText[matchPos] == ' ' && piece[0] != ' ') {
            ++matchPos;
        }
        if (matchPos + piece.size() <= rawText.size() &&
            rawText.compare(matchPos, piece.size(), piece) == 0) {
            matchPos += piece.size();
        } else {
            aligned = false;
        }
    }
    return trimAscii(aligned && matchPos > 0 ? rawText.substr(0, matchPos) : fallbackJoined);
}

InterimStabilizerResult RealtimeInterimStabilizer::feedText(const std::string& rawText,
                                                            size_t nAgree,
                                                            size_t maxTailRev,
                                                            uint64_t nowMs,
                                                            uint64_t warmupDwellMs) {
    InterimStabilizerResult res;
    res.emittedText = emitted_;
    const std::string trimmed = trimAscii(rawText);
    if (trimmed.empty()) return res;

    auto units = tokenizeSpokenUnits(trimmed);
    if (units.empty()) return res;
    const std::string normKey = normalizeCaptionCompareKey(trimmed);
    if (normKey.empty()) return res;

    // Identical server heartbeat repeat: normally ignored, except warmup-only dwell confirmation
    // when `!hasEmitted() && textHist_.size() == 1 && (nowMs - firstSameKeyMs_) >= warmupDwellMs`.
    if (!textHist_.empty() && textHist_.back().normKey == normKey) {
        if (emitted_.empty() && textHist_.size() == 1u &&
            nowMs > 0 && warmupDwellMs > 0 && firstSameKeyMs_ > 0 &&
            nowMs >= firstSameKeyMs_ + warmupDwellMs) {
            emitted_ = trimmed;
            emittedNorm_ = normKey;
            emittedUnits_ = std::move(units);
            res.changed = true;
            res.emittedText = emitted_;
        }
        return res;
    }

    const size_t req = std::max<size_t>(2u, nAgree);
    textHist_.push_back(TextHistEntry{ normKey, std::move(units) });
    while (textHist_.size() > req + 1u) textHist_.pop_front();
    firstSameKeyMs_ = nowMs;
    lastFrameMs_ = nowMs;
    if (textHist_.size() < req) return res;

    const size_t startIdx = textHist_.size() - req;
    size_t agreedCount = textHist_[startIdx].units.size();
    for (size_t i = startIdx + 1u; i < textHist_.size(); ++i) {
        const auto& prevU = textHist_[i - 1u].units;
        const auto& curU = textHist_[i].units;
        const size_t stepLcp = lcpTokenUnits(prevU, curU);
        if (prevU.size() > stepLcp + maxTailRev) {
            return res; // Unconditioned hypothesis reset or deep speculative backtrack
        }
        agreedCount = std::min(agreedCount, stepLcp);
    }
    if (agreedCount == 0) return res;

    const auto& curUnits = textHist_.back().units;
    const size_t endByte = std::min(trimmed.size(), curUnits[agreedCount - 1u].endWithPunct);
    const std::string cand = trimAscii(trimmed.substr(0, endByte));
    if (cand.empty()) return res;
    const std::string candNorm = normalizeCaptionCompareKey(cand);
    if (candNorm.empty()) return res;
    auto candUnits = tokenizeSpokenUnits(cand);

    if (!emitted_.empty()) {
        const size_t cp = lcpTokenUnits(emittedUnits_, candUnits);
        const bool strictExtend = (cp == emittedUnits_.size() && candUnits.size() > emittedUnits_.size());
        const bool confirmedAdvance = (cp < emittedUnits_.size() && candUnits.size() > emittedUnits_.size() + 1u);
        if (!strictExtend && !confirmedAdvance) {
            return res;
        }
    }

    emitted_ = cand;
    emittedNorm_ = candNorm;
    emittedUnits_ = std::move(candUnits);
    res.changed = true;
    res.emittedText = emitted_;
    return res;
}

InterimStabilizerResult RealtimeInterimStabilizer::feedTextWithStablePrefix(
    const std::string& rawFullText,
    const std::string& serverStablePrefix,
    size_t nAgree,
    size_t maxTailRev,
    uint64_t nowMs,
    uint64_t cycleCoalesceMs) {
    InterimStabilizerResult res;
    res.emittedText = emitted_;

    const std::string trimmed = trimAscii(rawFullText);
    const std::string cleanStable = trimAscii(serverStablePrefix);
    const std::string stableNorm = cleanStable.empty() ? std::string{} : normalizeCaptionCompareKey(cleanStable);
    if (!cleanStable.empty()) res.stablePrefix = cleanStable;

    if (!trimmed.empty()) {
        auto units = tokenizeSpokenUnits(trimmed);
        const std::string normKey = normalizeCaptionCompareKey(trimmed);
        if (!units.empty() && !normKey.empty()) {
            const bool withinBurst = (nowMs > 0 && cycleCoalesceMs > 0 && lastFrameMs_ > 0 &&
                                      nowMs < lastFrameMs_ + cycleCoalesceMs && !textHist_.empty());
            if (withinBurst) {
                textHist_.back() = TextHistEntry{ normKey, std::move(units) };
            } else if (textHist_.empty() || textHist_.back().normKey != normKey) {
                const size_t req = std::max<size_t>(2u, nAgree);
                textHist_.push_back(TextHistEntry{ normKey, std::move(units) });
                while (textHist_.size() > req + 1u) textHist_.pop_front();
                lastFrameMs_ = nowMs;
            }
            const size_t req = std::max<size_t>(2u, nAgree);
            if (textHist_.size() >= req) {
                const size_t startIdx = textHist_.size() - req;
                size_t agreed = textHist_[startIdx].units.size();
                bool revOk = true;
                for (size_t i = startIdx + 1u; i < textHist_.size(); ++i) {
                    const auto& prevU = textHist_[i - 1u].units;
                    const auto& curU = textHist_[i].units;
                    const size_t stepLcp = lcpTokenUnits(prevU, curU);
                    if (prevU.size() > stepLcp + maxTailRev) { revOk = false; break; }
                    agreed = std::min(agreed, stepLcp);
                }
                if (revOk && agreed > 0) {
                    const auto& curUnits = textHist_.back().units;
                    const size_t endByte = std::min(trimmed.size(), curUnits[agreed - 1u].endWithPunct);
                    const std::string cand = trimAscii(trimmed.substr(0, endByte));
                    const std::string candNorm = normalizeCaptionCompareKey(cand);
                    const bool onsetOk = !emitted_.empty() || agreed >= 2u || countUtf8Codepoints(candNorm) >= 4u;
                    if (onsetOk && !cand.empty() && !candNorm.empty()) {
                        auto candUnits = tokenizeSpokenUnits(cand);
                        bool accept = emitted_.empty();
                        if (!accept) {
                            const size_t cp = lcpTokenUnits(emittedUnits_, candUnits);
                            accept = (cp == emittedUnits_.size() && candUnits.size() > emittedUnits_.size()) ||
                                     (cp < emittedUnits_.size() && candUnits.size() > emittedUnits_.size() + 1u);
                        }
                        if (accept) {
                            emitted_ = cand;
                            emittedNorm_ = candNorm;
                            emittedUnits_ = std::move(candUnits);
                            res.changed = true;
                            res.emittedText = emitted_;
                        }
                    }
                }
            }
        }
    }

    // Authoritative server `text` floor: never lag behind or shrink below already-emitted text.
    if (!stableNorm.empty() && (emitted_.empty() || stableNorm.size() >= emittedNorm_.size())) {
        if (stableNorm != emittedNorm_) {
            emitted_ = cleanStable;
            emittedNorm_ = stableNorm;
            emittedUnits_ = tokenizeSpokenUnits(cleanStable);
            res.changed = true;
            res.emittedText = emitted_;
        }
    }
    return res;
}

InterimStabilizerResult RealtimeInterimStabilizer::onBailianHeartbeat(uint64_t nowMs,
                                                                      uint64_t warmupDwellMs) {
    InterimStabilizerResult res;
    res.emittedText = emitted_;
    if (!emitted_.empty() || textHist_.size() != 1u || firstRawText_.empty() ||
        nowMs == 0 || warmupDwellMs == 0 || firstSameKeyMs_ == 0 ||
        nowMs < firstSameKeyMs_ + warmupDwellMs) {
        return res;
    }
    if (!isWarmupDwellOnsetSafe(textHist_.front().units, textHist_.front().normKey)) {
        return res;
    }
    emitted_ = firstRawText_;
    emittedNorm_ = textHist_.front().normKey;
    emittedUnits_ = textHist_.front().units;
    res.changed = true;
    res.emittedText = emitted_;
    return res;
}

InterimStabilizerResult RealtimeInterimStabilizer::feedBailianWords(
    const std::string& rawText,
    const std::vector<BailianWordSpan>& words,
    uint64_t nowMs,
    uint64_t warmupDwellMs) {
    InterimStabilizerResult res;
    res.emittedText = emitted_;
    const std::string trimmed = trimAscii(rawText);
    if (trimmed.empty()) return res;

    // 1. Authoritative server `words[].fixed == true` prefix (used strictly as a non-shrinking floor).
    size_t fixedCount = 0;
    while (fixedCount < words.size() && words[fixedCount].fixed) ++fixedCount;
    const std::string fixedPrefix = extractPrefixMatchingWords(trimmed, words, fixedCount);
    const std::string fixedNorm = normalizeCaptionCompareKey(fixedPrefix);
    res.stablePrefix = fixedPrefix;

    // 2. Unified punctuation-insensitive token-unit history (immune to BPE subword re-segmentation).
    auto units = tokenizeSpokenUnits(trimmed);
    const std::string normKey = normalizeCaptionCompareKey(trimmed);
    if (!units.empty() && !normKey.empty()) {
        if (!textHist_.empty() && textHist_.back().normKey == normKey) {
            if (emitted_.empty() && textHist_.size() == 1u && fixedNorm.empty()) {
                InterimStabilizerResult dw = onBailianHeartbeat(nowMs, warmupDwellMs);
                dw.stablePrefix = fixedPrefix;
                return dw;
            }
        } else {
            if (textHist_.empty()) {
                firstRawText_ = trimmed;
                firstSameKeyMs_ = nowMs;
            } else {
                firstRawText_.clear();
                firstSameKeyMs_ = nowMs;
            }
            textHist_.push_back(TextHistEntry{ normKey, std::move(units) });
            while (textHist_.size() > 4u) textHist_.pop_front();
            lastFrameMs_ = nowMs;
        }
    }

    // Compute uniform token-unit LA-2 (`ag2`) and LA-3 (`ag3`) over distinct frames.
    size_t ag2 = 0, ag3 = 0;
    if (textHist_.size() >= 2u) {
        const size_t n = textHist_.size();
        ag2 = lcpTokenUnits(textHist_[n - 2u].units, textHist_[n - 1u].units);
        if (n >= 3u) {
            ag3 = std::min(lcpTokenUnits(textHist_[n - 3u].units, textHist_[n - 2u].units), ag2);
        }
    }

    // Pure-protocol `words[]` BPE span-multiplicity guard: when a single unfixed `TokenUnit`
    // concatenates `>= 6` separate `words[]` subword spans without a word boundary, require LA-3.
    size_t effAg = ag2;
    if (!textHist_.empty() && effAg > ag3 && !words.empty()) {
        const auto wordSpans = mapBailianWordByteSpans(trimmed, words);
        const auto& cu = textHist_.back().units;
        for (size_t m = ag3; m < std::min(effAg, cu.size()); ++m) {
            if (countUnfixedWordSpansInUnit(cu[m], wordSpans) >= 6u) {
                effAg = m;
                break;
            }
        }
    }

    auto sliceCurUnits = [&](size_t cnt) -> std::string {
        if (cnt == 0 || textHist_.empty()) return {};
        const auto& cu = textHist_.back().units;
        const size_t idx = std::min(cnt, cu.size()) - 1u;
        return trimAscii(trimmed.substr(0, std::min(trimmed.size(), cu[idx].endWithPunct)));
    };

    const std::string cand2 = sliceCurUnits(effAg);
    const std::string cand2Norm = normalizeCaptionCompareKey(cand2);
    const std::string cand3 = sliceCurUnits(ag3);
    const std::string cand3Norm = normalizeCaptionCompareKey(cand3);

    // 3. Pure-protocol low-latency selection:
    //    - Onset: LA-2 if `>= 2` units OR `>= 4` UTF-8 codepoints agree, else LA-3.
    //    - Post-onset: uniform LA-2 (`effAg`) across the entire sentence.
    std::string laCand, laNorm;
    if (emitted_.empty()) {
        if (effAg >= 2u || (effAg >= 1u && countUtf8Codepoints(cand2Norm) >= 4u)) {
            laCand = cand2;
            laNorm = cand2Norm;
        } else if (ag3 >= 1u) {
            laCand = cand3;
            laNorm = cand3Norm;
        }
    } else {
        laCand = cand2;
        laNorm = cand2Norm;
    }

    // 4. Non-shrinking `words[].fixed` floor (never overwrites a longer emitted caption backwards).
    const bool useFixed = !fixedNorm.empty() &&
                          fixedNorm.size() >= laNorm.size() &&
                          (emitted_.empty() || fixedNorm.size() >= emittedNorm_.size());
    const std::string& cand = useFixed ? fixedPrefix : laCand;
    const std::string& candNorm = useFixed ? fixedNorm : laNorm;
    if (cand.empty() || candNorm.empty()) return res;

    auto candUnits = tokenizeSpokenUnits(cand);
    if (!emitted_.empty()) {
        if (useFixed) {
            if (candNorm == emittedNorm_ && cand == emitted_) return res;
        } else {
            const size_t cp = lcpTokenUnits(emittedUnits_, candUnits);
            const bool strictExtend = (cp == emittedUnits_.size() && candUnits.size() > emittedUnits_.size());
            const bool confirmedReplace = !strictExtend &&
                                          ((effAg > emittedUnits_.size() + 1u && candUnits.size() > emittedUnits_.size() + 1u) ||
                                           (ag3 > emittedUnits_.size() && candUnits.size() > emittedUnits_.size()));
            if (!strictExtend && !confirmedReplace) return res;
        }
    }

    emitted_ = cand;
    emittedNorm_ = candNorm;
    emittedUnits_ = std::move(candUnits);
    res.changed = true;
    res.emittedText = emitted_;
    return res;
}

// --- RealtimeTailBleedFilter (`B6` per-socket finalized-tail carryover suppressor) ---

void RealtimeTailBleedFilter::reset() {
    finals_.clear();
}

void RealtimeTailBleedFilter::recordFinalTurn(const std::string& cleanFinal) {
    const std::string trimmed = trimAscii(cleanFinal);
    if (trimmed.empty()) return;
    auto units = RealtimeInterimStabilizer::tokenizeSpokenUnits(trimmed);
    if (units.empty()) return;
    FinalEntry entry;
    entry.units = std::move(units);
    entry.isUnspacedCjk = isUnspacedCjkUtf8(trimmed);
    entry.endsClosed = endsWithSentenceTerminalPunct(trimmed);
    finals_.push_back(std::move(entry));
    while (finals_.size() > kMaxFinals) finals_.pop_front();
}

std::string RealtimeTailBleedFilter::stripInterimBleed(const std::string& rawInterim) const {
    const std::string trimmed = trimAscii(rawInterim);
    if (trimmed.empty() || finals_.empty()) return trimmed;

    const auto cur = RealtimeInterimStabilizer::tokenizeSpokenUnits(trimmed);
    if (cur.empty()) return trimmed;

    size_t bestStripUnits = 0;

    // 1. Strict trailing suffix across lag = 1..kMaxFinals (most recent first).
    for (size_t offset = 0; offset < finals_.size(); ++offset) {
        const size_t lag = offset + 1u;
        const auto& prev = finals_[finals_.size() - 1u - offset];
        const size_t maxK = std::min(prev.units.size(), cur.size());
        for (size_t k = maxK; k >= 1u; --k) {
            if (!unitsMatchAt(prev.units, prev.units.size() - k, cur, 0, k)) continue;
            bool allow = false;
            if (k >= 2u) {
                allow = true;
            } else {
                const bool curUnspaced = cur[0].isUnspaced || prev.isUnspacedCjk;
                if (curUnspaced) {
                    allow = (cur.size() == 1u) || !prev.endsClosed || cur[0].followedByPunct;
                } else {
                    allow = (lag == 1u) && (cur.size() == 1u || countUtf8Codepoints(cur[0].key) >= 3u);
                }
            }
            if (allow) {
                bestStripUnits = std::max(bestStripUnits, k);
                break;
            }
        }
    }

    // 2. Near-tail contiguous span on lag = 1 (last 12 spaced words / 10 CJK chars, `nt_no_ps0_far`),
    //    plus lag = 2..kMaxFinals CJK `dist_end == 1` (`k >= 2`, e.g., `'世界'` from stuck `'世界上'`).
    if (bestStripUnits == 0) {
        const auto& p1 = finals_.back();
        const size_t tailWin = p1.isUnspacedCjk ? 10u : 12u;
        const size_t winStart = (p1.units.size() > tailWin) ? (p1.units.size() - tailWin) : 0u;
        const size_t maxK = std::min(p1.units.size(), cur.size());
        for (size_t k = maxK; k >= 2u; --k) {
            if (p1.units.size() < k) continue;
            const size_t maxPs = p1.units.size() - k;
            if (maxPs < winStart) continue;
            for (size_t ps = maxPs + 1u; ps > winStart; ) {
                --ps;
                const size_t distEnd = p1.units.size() - (ps + k);
                if (ps == 0 && distEnd > 2u) continue; // `nt_no_ps0_far`: avoid unrelated sentence-opening overlap
                if (unitsMatchAt(p1.units, ps, cur, 0, k)) {
                    bestStripUnits = k;
                    break;
                }
            }
            if (bestStripUnits > 0) break;
        }
    }
    if (bestStripUnits == 0 && finals_.size() >= 2u) {
        for (size_t offset = 1; offset < finals_.size(); ++offset) {
            const auto& prev = finals_[finals_.size() - 1u - offset];
            if (!prev.isUnspacedCjk || prev.units.size() < 3u) continue;
            const size_t maxK = std::min(prev.units.size() - 1u, cur.size());
            for (size_t k = maxK; k >= 2u; --k) {
                const size_t ps = prev.units.size() - 1u - k; // dist_end == 1
                if (unitsMatchAt(prev.units, ps, cur, 0, k)) {
                    bestStripUnits = k;
                    break;
                }
            }
            if (bestStripUnits > 0) break;
        }
    }

    // 3. Mid-prevFin clause replay on lag = 1 (`>= 3` spaced words or `>= 4` CJK chars anywhere in prevFin).
    if (bestStripUnits == 0) {
        const auto& p1 = finals_.back();
        const size_t minReplay = p1.isUnspacedCjk ? 4u : 3u;
        const size_t maxK = std::min(p1.units.size(), cur.size());
        for (size_t k = maxK; k >= minReplay; --k) {
            for (size_t ps = 0; ps + k <= p1.units.size(); ++ps) {
                if (unitsMatchAt(p1.units, ps, cur, 0, k)) {
                    bestStripUnits = k;
                    break;
                }
            }
            if (bestStripUnits > 0) break;
        }
    }

    if (bestStripUnits == 0) return trimmed;
    if (bestStripUnits >= cur.size()) return {};
    const size_t cutPos = skipSeparatorsAfterByte(trimmed, cur[bestStripUnits - 1u].endByte);
    if (cutPos >= trimmed.size()) return {};
    return trimAscii(trimmed.substr(cutPos));
}

} // namespace hoverdict
