#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "ai/ai_chat_transport.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace hoverdict {

namespace {

bool isParenthesizedStageNoise(const std::string& low) {
    static constexpr const char* kStagePrefixes[] = {
        "(silence", "(music", "(applause", "(inaudible", "(noise", "(blank",
        "(laughter", "(laughing", "(cough", "(sigh", "(cheer", "(speaking ", "(singing"
    };
    for (const char* p : kStagePrefixes) {
        if (asciiStartsWithIgnoreCase(low, p)) return true;
    }
    return false;
}

bool isKnownSilenceHallucination(const std::string& trimmed, bool isTranslation) {
    if (trimmed.empty()) return true;
    const std::string low = toLowerAscii(trimmed);
    static constexpr const char* kCommonHallucinations[] = {
        "[silence]", "(silence)", "[music]", "(music)", "[applause]", "(applause)",
        "[blank_audio]", "[inaudible]", "(inaudible)", "[noise]", "(noise)",
        "...", "\xE2\x80\xA6", ".", "-",
        "thank you for watching.", "thank you for watching!", "thank you for watching",
        "thanks for watching.", "thanks for watching!", "thanks for watching",
        "please subscribe.", "like and subscribe.", "subtitles by the amara.org community",
        ("\xE5\xAD\x97\xE5\xB9\x95\xE7\x94\xB1" "amara.org\xE7\xA4\xBE\xE5\x8C\xBA\xE6\x8F\x90\xE4\xBE\x9B"),
        "\xE8\xAF\xB7\xE4\xB8\x8D\xE5\x90\x9D\xE7\x82\xB9\xE8\xB5\x9E \xE8\xAE\xA2\xE9\x98\x85 \xE8\xBD\xAC\xE5\x8F\x91 \xE6\x89\x93\xE8\xB5\x8F\xE6\x94\xAF\xE6\x8C\x81\xE6\x98\x8E\xE9\x95\x9C\xE4\xB8\x8E\xE7\x82\xB9\xE7\x82\xB9\xE6\xA0\x8F\xE7\x9B\xAE",
        "\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xA7\x82\xE7\x9C\x8B", "\xE8\xB0\xA2\xE8\xB0\xA2\xE8\xA7\x82\xE7\x9C\x8B\xE3\x80\x82",
        "\xE6\x84\x9F\xE8\xB0\xA2\xE6\x94\xB6\xE7\x9C\x8B", "\xE6\x84\x9F\xE8\xB0\xA2\xE6\x94\xB6\xE7\x9C\x8B\xE3\x80\x82",
        "\xE3\x81\x94\xE8\xA6\x96\xE8\x81\xB4\xE3\x81\x82\xE3\x82\x8A\xE3\x81\x8C\xE3\x81\xA8\xE3\x81\x86\xE3\x81\x94\xE3\x81\x96\xE3\x81\x84\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F",
        "\xE3\x81\x94\xE8\xA6\x96\xE8\x81\xB4\xE3\x81\x82\xE3\x82\x8A\xE3\x81\x8C\xE3\x81\xA8\xE3\x81\x86\xE3\x81\x94\xE3\x81\x96\xE3\x81\x84\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F\xE3\x80\x82",
        "\xE3\x83\x81\xE3\x83\xA3\xE3\x83\xB3\xE3\x83\x8D\xE3\x83\xAB\xE7\x99\xBB\xE9\x8C\xB2\xE3\x81\x8A\xE9\xA1\x98\xE3\x81\x84\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x99"
    };
    for (const char* k : kCommonHallucinations) {
        if (low == k) return true;
    }
    if (!isTranslation && (low == "none" || low == "null")) {
        return true;
    }
    if (low.find("amara.org") != std::string::npos ||
        low.find("\xE6\x98\x8E\xE9\x95\x9C\xE4\xB8\x8E\xE7\x82\xB9\xE7\x82\xB9") != std::string::npos) {
        return true;
    }
    if (!isTranslation && trimmed.size() <= 30) {
        if (trimmed.front() == '[' && trimmed.back() == ']') return true;
        if (trimmed.front() == '(' && trimmed.back() == ')' && isParenthesizedStageNoise(low)) return true;
    }
    bool hasAlnumOrCjk = false;
    size_t i = 0;
    while (i < trimmed.size()) {
        uint32_t cp = decodeUtf8Codepoint(trimmed, i);
        if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9') ||
            (cp >= 0x0080u && isUnicodeLetterCp(cp))) {
            hasAlnumOrCjk = true;
            break;
        }
    }
    return !hasAlnumOrCjk;
}

bool endsWithSentenceTerminalPunct(const std::string& s) {
    std::string t = trimAscii(s);
    while (!t.empty()) {
        if (t.back() == '"' || t.back() == '\'' || t.back() == ')' || t.back() == ']') {
            t.pop_back();
            continue;
        }
        bool poppedUtf8Closer = false;
        for (const char* q : { "\xE2\x80\x9D", "\xE2\x80\x99", "\xE3\x80\x8D", "\xE3\x80\x8F", "\xEF\xBC\x89", "\xE3\x80\x91", "\xE3\x80\x8B" }) {
            const size_t n = std::strlen(q);
            if (t.size() >= n && t.compare(t.size() - n, n, q) == 0) {
                t.erase(t.size() - n);
                poppedUtf8Closer = true;
                break;
            }
        }
        if (!poppedUtf8Closer) break;
    }
    if (t.empty()) return false;
    const char last = t.back();
    if (last == '.' || last == '?' || last == '!') return true;
    static constexpr const char* kCjkTerms[] = {
        "\xE3\x80\x82", // 。
        "\xEF\xBC\x9F", // ？
        "\xEF\xBC\x81", // ！
        "\xE2\x80\xA6"  // …
    };
    for (const char* p : kCjkTerms) {
        const size_t n = std::strlen(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

std::vector<std::string> splitSpaceWords(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && s[i] == ' ') ++i;
        size_t j = i;
        while (j < s.size() && s[j] != ' ') ++j;
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

bool isCjkUnspacedScriptCp(uint32_t cp) {
    return isCjkIdeographCp(cp) || isKanaCp(cp) || cp == 0x30FCu;
}

bool isCjkFullwidthPunctCp(uint32_t cp) {
    return (cp >= 0x3001u && cp <= 0x301Fu) ||
           (cp >= 0xFF01u && cp <= 0xFF0Fu) ||
           (cp >= 0xFF1Au && cp <= 0xFF20u) ||
           (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
           (cp >= 0xFF5Bu && cp <= 0xFF65u);
}

// Removes spurious BPE/ASR spaces inside Chinese/Japanese text (e.g. "在 亡灵节", "来看 一看",
// "墨西哥 的墓园", "墓园 。") while preserving spaces in Latin/Korean scripts and around embedded
// Latin words/numbers (e.g. "管理员 Adrian", "这个 API 在 GitHub 上很火。").
std::string stripSpuriousCjkSpaces(const std::string& s) {
    if (s.find(' ') == std::string::npos && s.find("\xE3\x80\x80") == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    uint32_t prevCp = 0;
    size_t i = 0;
    while (i < s.size()) {
        size_t next = i;
        const uint32_t cp = decodeUtf8Codepoint(s, next);
        if (cp == ' ' || cp == 0x3000u) {
            size_t j = next;
            uint32_t afterCp = 0;
            while (j < s.size()) {
                size_t probe = j;
                const uint32_t c = decodeUtf8Codepoint(s, probe);
                if (c != ' ' && c != 0x3000u) { afterCp = c; break; }
                j = probe;
            }
            const bool dropSpace =
                (prevCp == 0 || afterCp == 0) ||
                (isCjkUnspacedScriptCp(prevCp) && isCjkUnspacedScriptCp(afterCp)) ||
                isCjkFullwidthPunctCp(prevCp) ||
                isCjkFullwidthPunctCp(afterCp);
            if (!dropSpace) out.push_back(' ');
            i = j;
            continue;
        }
        out.append(s, i, next - i);
        prevCp = cp;
        i = next;
    }
    return out;
}

} // namespace

std::string sanitizeCaptionTranscript(std::string raw, bool streamingPartial, bool isTranslation, bool preserveNewlines) {
    if (raw.empty()) return {};
    raw = ai_detail::stripThinkBlocks(std::move(raw));

    const size_t openThink = raw.find("<think>");
    if (openThink != std::string::npos) {
        raw.erase(openThink);
    }
    raw = trimAscii(raw);

    // Qwen3-ASR native `<asr_text>` separator (in case llama.cpp chat template emits it verbatim)
    if (!isTranslation) {
        const size_t asrTag = raw.find("<asr_text>");
        if (asrTag != std::string::npos) {
            raw = trimAscii(raw.substr(asrTag + 10));
        }
    }

    if (!isTranslation && asciiStartsWithIgnoreCase(raw, "language ") && raw.size() > 9 &&
        raw[9] >= 'A' && raw[9] <= 'Z') {
        size_t j = 10;
        while (j < raw.size() &&
               ((raw[j] >= 'a' && raw[j] <= 'z') || (raw[j] >= 'A' && raw[j] <= 'Z') || raw[j] == '-')) {
            ++j;
        }
        const size_t langLen = j - 9;
        if (langLen >= 2 && langLen <= 20) {
            if (j >= raw.size()) return {};
            const unsigned char nextByte = static_cast<unsigned char>(raw[j]);
            if (raw[j] == '\n' || raw[j] == '\r' || raw[j] == ' ' || raw[j] == '\t' ||
                raw[j] == ':' || nextByte >= 0x80u) {
                if (raw[j] == ':') ++j;
                raw = trimAscii(raw.substr(j));
            }
        }
    }

    auto sanitizeSingleLine = [&](const std::string& lineRaw) -> std::string {
        std::string clean;
        clean.reserve(lineRaw.size());
        bool prevSpace = false;
        for (char c : lineRaw) {
            if (c == '\r' || c == '\n' || c == '\t') {
                if (!clean.empty() && !prevSpace) {
                    clean.push_back(' ');
                    prevSpace = true;
                }
            } else {
                clean.push_back(c);
                prevSpace = (c == ' ');
            }
        }
        clean = normalizeCaptionRichText(trimAscii(clean), streamingPartial);
        return stripSpuriousCjkSpaces(clean);
    };

    if (!preserveNewlines || (raw.find('\n') == std::string::npos && raw.find('\r') == std::string::npos)) {
        std::string clean = sanitizeSingleLine(raw);
        if (isKnownSilenceHallucination(clean, isTranslation)) return {};
        return clean;
    }

    std::string multi;
    multi.reserve(raw.size());
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t eol = raw.find('\n', pos);
        if (eol == std::string::npos) eol = raw.size();
        std::string line = sanitizeSingleLine(raw.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || isKnownSilenceHallucination(line, isTranslation)) continue;
        if (!multi.empty()) multi.push_back('\n');
        multi += line;
    }
    if (isKnownSilenceHallucination(multi, isTranslation)) return {};
    return multi;
}

std::string joinOverlapDedupedTranscript(const std::string& existingPrefix, const std::string& newSlice) {
    const std::string a = trimAscii(existingPrefix);
    const std::string b = trimAscii(newSlice);
    if (a.empty()) return b;
    if (b.empty()) return a;

    const std::string normA = normalizeCaptionCompareKey(a);
    const std::string normB = normalizeCaptionCompareKey(b);
    if (normB.empty()) return a;
    if (normA == normB) return (b.size() >= a.size()) ? b : a;
    const bool cjkMode = isCjkDominantUtf8(a) || isCjkDominantUtf8(b);
    // If `b` already starts with `a` (model returned full combined sentence), use `b` directly.
    // For spaced scripts, require word-boundary alignment so "In a" ("ina") never matches "in all cases" ("inall...").
    if (cjkMode && normB.size() > normA.size() && normB.compare(0, normA.size(), normA) == 0) {
        return b;
    }

    if (!cjkMode) {
        auto wa = splitSpaceWords(a);
        auto wb = splitSpaceWords(b);
        if (!wa.empty() && wb.size() >= wa.size()) {
            bool prefixOk = true;
            for (size_t k = 0; k + 1u < wa.size(); ++k) {
                if (normalizeCaptionCompareKey(wa[k]) != normalizeCaptionCompareKey(wb[k])) {
                    prefixOk = false;
                    break;
                }
            }
            if (prefixOk) {
                const std::string nLastA = normalizeCaptionCompareKey(wa.back());
                const std::string nLastB = normalizeCaptionCompareKey(wb[wa.size() - 1u]);
                const bool exactLead = (nLastA == nLastB && wb.size() > wa.size());
                const bool stemCompletion =
                    (wa.size() >= 2u && countUtf8Codepoints(nLastA) >= 3u &&
                     nLastB.size() > nLastA.size() && nLastB.compare(0, nLastA.size(), nLastA) == 0);
                if (exactLead || stemCompletion) return b;
            }
        }
        const size_t maxK = std::min<size_t>({ 5, wa.size(), wb.size() });
        size_t overlapWords = 0;
        for (size_t k = maxK; k >= 1; --k) {
            bool match = true;
            for (size_t j = 0; j < k; ++j) {
                if (normalizeCaptionCompareKey(wa[wa.size() - k + j]) != normalizeCaptionCompareKey(wb[j])) {
                    match = false;
                    break;
                }
            }
            if (match) { overlapWords = k; break; }
        }
        std::string joined = a;
        // Strip trailing ellipsis or premature mid-sentence period when seamlessly continuing mid-sentence
        while (joined.size() >= 3 && joined.compare(joined.size() - 3, 3, "...") == 0) {
            joined.erase(joined.size() - 3);
        }
        joined = trimAscii(joined);
        if (!joined.empty() && joined.back() == '.' &&
            (joined.size() < 2 || joined[joined.size() - 2] != '.') &&
            overlapWords < wb.size() && !wb[overlapWords].empty() &&
            wb[overlapWords][0] >= 'a' && wb[overlapWords][0] <= 'z') {
            joined.pop_back();
            joined = trimAscii(joined);
        }
        for (size_t j = overlapWords; j < wb.size(); ++j) {
            if (!joined.empty()) joined.push_back(' ');
            joined += wb[j];
        }
        return joined;
    }

    // Unspaced CJK suffix-prefix codepoint overlap (1..6 codepoints)
    std::vector<size_t> bOffsets;
    {
        size_t pos = 0;
        while (pos < b.size()) {
            bOffsets.push_back(pos);
            decodeUtf8Codepoint(b, pos);
        }
        bOffsets.push_back(b.size());
    }
    const size_t maxChars = std::min<size_t>(6, bOffsets.size() > 0 ? bOffsets.size() - 1 : 0);
    size_t skipBytesInB = 0;
    for (size_t k = maxChars; k >= 1; --k) {
        const std::string bHeadNorm = normalizeCaptionCompareKey(b.substr(0, bOffsets[k]));
        if (!bHeadNorm.empty() && normA.size() >= bHeadNorm.size() &&
            normA.compare(normA.size() - bHeadNorm.size(), bHeadNorm.size(), bHeadNorm) == 0) {
            skipBytesInB = bOffsets[k];
            break;
        }
    }
    return a + b.substr(skipBytesInB);
}

ParsedCaptionTurn reconcileExtendedSentenceTurn(const std::string& prevOrig,
                                                const std::string& prevTrans,
                                                const ParsedCaptionTurn& incoming,
                                                bool isFinal) {
    if (incoming.explicitlyEmpty) return incoming;
    if (prevOrig.empty()) return incoming;

    ParsedCaptionTurn out = incoming;
    const std::string normPrev = normalizeCaptionCompareKey(prevOrig);
    const std::string normInc  = normalizeCaptionCompareKey(incoming.original);

    if (incoming.original.empty()) {
        out.original = prevOrig;
    } else if (!normPrev.empty() && !normInc.empty()) {
        auto countCommonLeadCps = [](const std::string& a, const std::string& b, size_t limit) -> size_t {
            size_t ia = 0, ib = 0, count = 0;
            while (count < limit && ia < a.size() && ib < b.size()) {
                if (decodeUtf8Codepoint(a, ia) != decodeUtf8Codepoint(b, ib)) break;
                ++count;
            }
            return count;
        };
        const bool cjk = isCjkDominantUtf8(prevOrig) || isCjkDominantUtf8(incoming.original);
        const size_t prevCps = countUtf8Codepoints(normPrev);
        const size_t incCps = countUtf8Codepoints(normInc);
        const size_t commonLeadCps = countCommonLeadCps(normPrev, normInc, prevCps);
        const size_t seamSlackCps = (prevCps >= (cjk ? 6u : 12u))
            ? (cjk ? 1u : std::min<size_t>(4u, prevCps / 5u))
            : 0u;

        auto representsCombinedSentence = [&]() -> bool {
            if (prevCps >= (cjk ? 5u : 10u) &&
                commonLeadCps + seamSlackCps >= prevCps && incCps + seamSlackCps >= prevCps) {
                return true;
            }
            const auto prevToks = extractCaptionMatchTokens(prevOrig);
            const auto incToks = extractCaptionMatchTokens(incoming.original);
            if (prevToks.empty() || incToks.empty() || incToks.size() + 1u < prevToks.size()) return false;

            if (prevToks.size() == 1u) {
                const auto& p0 = prevToks[0].norm;
                const auto& i0 = incToks[0].norm;
                return p0 == i0 ||
                       (!cjk && countUtf8Codepoints(p0) >= 4u && i0.size() > p0.size() &&
                        i0.compare(0, p0.size(), p0) == 0);
            }
            if (prevToks.size() == 2u) {
                if (incToks.size() < 2u) return false;
                const bool m0 = (prevToks[0].norm == incToks[0].norm ||
                                 areCaptionWordsFuzzyEchoEqual(prevToks[0].norm, incToks[0].norm));
                const auto& p1 = prevToks[1].norm;
                const auto& i1 = incToks[1].norm;
                const bool stem1 = !cjk && countUtf8Codepoints(p1) >= 3u &&
                                   i1.size() >= p1.size() && i1.compare(0, p1.size(), p1) == 0;
                return m0 && (p1 == i1 || areCaptionWordsFuzzyEchoEqual(p1, i1) || stem1);
            }

            const size_t probeSpan = (prevToks.size() == 3u) ? (cjk ? 1u : 2u) : 3u;
            const size_t scanLim = std::min(incToks.size(), prevToks.size() + probeSpan);
            size_t matchedPrev = 0;
            bool matchedLast = false;
            bool matchedRecentTail = false;
            size_t curIi = 0;
            for (size_t pi = 0; pi < prevToks.size() && curIi < scanLim; ++pi) {
                const std::string& pt = prevToks[pi].norm;
                const bool isLastPrev = (pi + 1u == prevToks.size());
                const size_t maxProbe = std::min(scanLim, curIi + probeSpan);
                for (size_t ii = curIi; ii < maxProbe; ++ii) {
                    const std::string& it = incToks[ii].norm;
                    const bool stemMatch = isLastPrev && !cjk && countUtf8Codepoints(pt) >= 3u &&
                                           it.size() >= pt.size() && it.compare(0, pt.size(), pt) == 0;
                    if (pt == it || areCaptionWordsFuzzyEchoEqual(pt, it) || stemMatch) {
                        ++matchedPrev;
                        if (isLastPrev) matchedLast = true;
                        if (pi + 2u >= prevToks.size()) matchedRecentTail = true;
                        curIi = ii + 1u;
                        break;
                    }
                }
            }
            if (!matchedRecentTail) return false;
            if (prevToks.size() == 3u) {
                const bool leadOk = (prevToks[0].norm == incToks[0].norm ||
                                     areCaptionWordsFuzzyEchoEqual(prevToks[0].norm, incToks[0].norm));
                return leadOk && matchedLast && (cjk ? (matchedPrev == 3u) : (matchedPrev >= 2u));
            }
            return matchedPrev * 4u >= prevToks.size() * 3u;
        };

        if (!isFinal && incCps <= prevCps && commonLeadCps == incCps) {
            // Streaming tokens are traversing the exact opening prefix of prevOrig -> hold steady
            out.original = prevOrig;
        } else if (!isFinal && incCps < prevCps &&
                   commonLeadCps >= (cjk ? 3u : 6u) && commonLeadCps * 4u >= incCps * 3u) {
            // Streaming through a slightly auto-corrected prefix of the combined sentence -> hold steady
            out.original = prevOrig;
        } else if (representsCombinedSentence()) {
            out.original = (!isFinal && incCps < prevCps) ? prevOrig : incoming.original;
        } else if (!isFinal && incCps < (cjk ? 2u : 3u)) {
            out.original = prevOrig;
        } else {
            // Delta-only continuation slice (including slices sharing 1-4 opening words/chars with prevOrig)
            out.original = joinOverlapDedupedTranscript(prevOrig, incoming.original);
        }
    }

    // Keep previous translation visible while `O:` is streaming or while a divergent `T:` partial ramps up
    if (incoming.translation.empty()) {
        out.translation = prevTrans;
    } else if (!isFinal && !prevTrans.empty()) {
        const std::string normPrevT = normalizeCaptionCompareKey(prevTrans);
        const std::string normIncT  = normalizeCaptionCompareKey(incoming.translation);
        const bool extendsPrevT = !normPrevT.empty() && normIncT.size() > normPrevT.size() &&
                                  normIncT.compare(0, normPrevT.size(), normPrevT) == 0;
        if (!extendsPrevT) {
            out.translation = prevTrans;
        }
    }
    return out;
}

bool isPlausibleSpeechForAudioDuration(const std::string& candidateOrig,
                                       const std::string& priorPrefixOrig,
                                       double clipDurationSec) {
    if (candidateOrig.empty()) return false;
    const std::string normCand  = normalizeCaptionCompareKey(candidateOrig);
    const std::string normPrior = normalizeCaptionCompareKey(priorPrefixOrig);
    if (normCand.empty()) return false;

    const size_t addedNormBytes = (normCand.size() > normPrior.size())
        ? (normCand.size() - normPrior.size())
        : 0;
    if (addedNormBytes == 0 && !priorPrefixOrig.empty()) return true;

    const double sec = std::max(0.25, clipDurationSec);
    const bool cjk = isCjkDominantUtf8(candidateOrig);
    if (cjk) {
        const size_t candCps = countUtf8Codepoints(normCand);
        const size_t priorCps = countUtf8Codepoints(normPrior);
        const size_t addedCps = (candCps > priorCps) ? (candCps - priorCps) : 0;
        const size_t maxAllowedCps = static_cast<size_t>(sec * 15.0 + 7.0);
        if (addedCps > maxAllowedCps) return false;

        // Detect unspaced CJK single-char ("啊啊啊啊啊啊啊啊") and 2-char ("谢谢谢谢谢谢谢谢") ASR stutter loops
        if (candCps >= 8) {
            std::vector<uint32_t> cps;
            cps.reserve(candCps);
            for (size_t pos = 0; pos < normCand.size(); ) {
                cps.push_back(decodeUtf8Codepoint(normCand, pos));
            }
            size_t sameAdj = 0;
            size_t sameStep2 = 0;
            for (size_t i = 1; i < cps.size(); ++i) {
                if (cps[i] == cps[i - 1]) ++sameAdj;
                if (i >= 2 && cps[i] == cps[i - 2]) ++sameStep2;
            }
            if (sameAdj * 3 >= cps.size() * 2) return false;
            if (cps.size() >= 10 && sameStep2 * 3 >= (cps.size() - 2) * 2) return false;
        }
    } else {
        // Fast human speech max ~6.5 words/sec (~34 normalized letters/sec) + margin
        const size_t maxAllowedLetters = static_cast<size_t>(sec * 35.0 + 18.0);
        if (addedNormBytes > maxAllowedLetters) return false;
    }

    // Detect degenerate single-word/phrase stutter loops ("la la la la la la")
    auto words = splitSpaceWords(toLowerUtf8(candidateOrig));
    if (words.size() >= 6) {
        size_t samePrev = 0;
        for (size_t i = 1; i < words.size(); ++i) {
            if (words[i] == words[i - 1]) ++samePrev;
        }
        if (samePrev * 2 >= words.size()) return false;
    }
    return true;
}

ParsedCaptionTurn parseCaptionProtocolText(const std::string& rawAcc,
                                           CaptionDisplayMode mode,
                                           bool streamingPartial) {
    ParsedCaptionTurn out;
    std::string cleaned = ai_detail::stripThinkBlocks(rawAcc);
    if (size_t openThink = cleaned.find("<think>"); openThink != std::string::npos) {
        cleaned.erase(openThink);
    }
    if (trimAscii(cleaned).empty()) return out;

    enum class Field { None, Revise, Orig, Trans };
    Field curField = Field::None;
    bool sawOrigTag = false;
    bool sawTransTag = false;
    bool rawOrigNonEmpty = false;
    std::string plainFallback;

    size_t pos = 0;
    while (pos < cleaned.size()) {
        size_t eol = cleaned.find('\n', pos);
        if (eol == std::string::npos) eol = cleaned.size();
        std::string line = trimAscii(cleaned.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty()) continue;

        if (asciiStartsWithIgnoreCase(line, "R:")) {
            out.sawStructuredTag = true;
            curField = Field::Revise;
            out.revisePrevOrig = trimAscii(line.substr(2));
        } else if (asciiStartsWithIgnoreCase(line, "O:")) {
            out.sawStructuredTag = true;
            sawOrigTag = true;
            curField = Field::Orig;
            std::string val = trimAscii(line.substr(2));
            if (!val.empty()) rawOrigNonEmpty = true;
            if (toLowerAscii(val) == "[silence]" || toLowerAscii(val) == "none") {
                out.explicitlyEmpty = true;
                out.original.clear();
            } else {
                out.original = std::move(val);
            }
        } else if (asciiStartsWithIgnoreCase(line, "T:")) {
            out.sawStructuredTag = true;
            sawTransTag = true;
            curField = Field::Trans;
            std::string val = trimAscii(line.substr(2));
            if (toLowerAscii(val) != "[silence]" && toLowerAscii(val) != "none") {
                out.translation = std::move(val);
            }
        } else if (toLowerAscii(line) == "[silence]") {
            out.explicitlyEmpty = true;
        } else if (out.sawStructuredTag) {
            if (curField == Field::Orig) {
                if (!out.original.empty()) out.original.push_back('\n');
                out.original += line;
            } else if (curField == Field::Trans) {
                if (!out.translation.empty()) out.translation.push_back('\n');
                out.translation += line;
            } else if (curField == Field::Revise) {
                if (!out.revisePrevOrig.empty()) out.revisePrevOrig.push_back(' ');
                out.revisePrevOrig += line;
            }
        } else {
            if (!plainFallback.empty()) plainFallback.push_back('\n');
            plainFallback += line;
        }
    }

    if (!out.sawStructuredTag && !plainFallback.empty()) {
        if (plainFallback == "O" || plainFallback == "T" || plainFallback == "R") {
            return out;
        }
        if (mode == CaptionDisplayMode::OriginalOnly) {
            out.original = std::move(plainFallback);
        } else {
            out.translation = std::move(plainFallback);
        }
    }

    out.revisePrevOrig = sanitizeCaptionTranscript(std::move(out.revisePrevOrig), streamingPartial, /*isTranslation=*/false);
    out.original = sanitizeCaptionTranscript(std::move(out.original), streamingPartial, /*isTranslation=*/false, /*preserveNewlines=*/true);
    out.translation = sanitizeCaptionTranscript(std::move(out.translation), streamingPartial, /*isTranslation=*/true, /*preserveNewlines=*/true);
    if (out.original.empty() && out.translation.empty()) {
        if ((sawOrigTag && sawTransTag) || (sawOrigTag && rawOrigNonEmpty)) {
            out.explicitlyEmpty = true;
        }
    }
    return out;
}

std::vector<CaptionSegment> splitModelNewlineSegments(const CaptionSegment& seg) {
    auto splitLines = [](const std::string& s) {
        std::vector<std::string> lines;
        size_t pos = 0;
        while (pos < s.size()) {
            size_t eol = s.find('\n', pos);
            if (eol == std::string::npos) eol = s.size();
            std::string piece = trimAscii(s.substr(pos, eol - pos));
            pos = eol + 1;
            if (!piece.empty()) lines.push_back(std::move(piece));
        }
        return lines;
    };

    const auto origLines = splitLines(seg.original);
    const auto transLines = splitLines(seg.translation);
    if (origLines.size() <= 1u && transLines.size() <= 1u) {
        return { seg };
    }

    // Pair O: and T: lines 1-to-1 when both match, or split single-track lines directly.
    std::vector<CaptionSegment> parts;
    if (!origLines.empty() && origLines.size() == transLines.size()) {
        parts.reserve(origLines.size());
        for (size_t k = 0; k < origLines.size(); ++k) {
            CaptionSegment p = seg;
            p.original = origLines[k];
            p.translation = transLines[k];
            p.streaming = false;
            p.isContinuation = (k > 0) ? true : seg.isContinuation;
            parts.push_back(std::move(p));
        }
        return parts;
    }
    if (transLines.empty() && origLines.size() >= 2u) {
        parts.reserve(origLines.size());
        for (size_t k = 0; k < origLines.size(); ++k) {
            CaptionSegment p = seg;
            p.original = origLines[k];
            p.streaming = false;
            p.isContinuation = (k > 0) ? true : seg.isContinuation;
            parts.push_back(std::move(p));
        }
        return parts;
    }
    if (origLines.empty() && transLines.size() >= 2u) {
        parts.reserve(transLines.size());
        for (size_t k = 0; k < transLines.size(); ++k) {
            CaptionSegment p = seg;
            p.translation = transLines[k];
            p.streaming = false;
            p.isContinuation = (k > 0) ? true : seg.isContinuation;
            parts.push_back(std::move(p));
        }
        return parts;
    }
    return { seg };
}

void CaptionReconciler::clear() {
    segments_.clear();
    nextId_ = 1;
    lastActivityMs_ = 0;
    openTurnId_ = 0;
    syntheticTurnSeq_ = 0;
    openTurnHasNativeTranslation_ = false;
    openTurnSegIds_.clear();
    openTurnSegFinalized_.clear();
}

CaptionSegment* CaptionReconciler::findById(uint64_t segId) {
    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (it->id == segId) return &(*it);
    }
    return nullptr;
}

CaptionSegment* CaptionReconciler::insertSegmentOrdered(CaptionSegment&& seg) {
    const uint64_t id = seg.id;
    auto pos = segments_.end();
    while (pos != segments_.begin()) {
        auto prev = std::prev(pos);
        if (prev->id <= id) break;
        pos = prev;
    }
    segments_.insert(pos, std::move(seg));
    trimToLimit();
    return findById(id);
}

void CaptionReconciler::trimToLimit() {
    while (segments_.size() > kMaxSegments) {
        segments_.pop_front();
    }
}

uint64_t CaptionReconciler::beginSegment(bool isContinuation, uint64_t nowMs) {
    CaptionSegment seg;
    seg.id = nextId_++;
    seg.streaming = true;
    seg.isContinuation = isContinuation;
    seg.updatedAtMs = nowMs;
    const uint64_t id = seg.id;
    insertSegmentOrdered(std::move(seg));
    lastActivityMs_ = nowMs;
    return id;
}

PreparedCaptionTurn CaptionReconciler::prepareTurnContext(bool chunkIsContinuation,
                                                          uint64_t nowMs,
                                                          bool allowExtendTail,
                                                          bool allowExtendStreamingTail) {
    PreparedCaptionTurn prep;

    // Clear rolling prompt memory if silent >= 8s so switching videos/topics never bleeds stale context
    const bool contextFresh = (lastActivityMs_ != 0 && nowMs >= lastActivityMs_ && (nowMs - lastActivityMs_) <= 8000ULL);

    if (allowExtendTail && !segments_.empty() && contextFresh) {
        const CaptionSegment& tail = segments_.back();
        // Never attach to `tail` if another ASR worker is actively writing to `tail` or already allocated a newer segId.
        const bool noNewerAllocated = (tail.id + 1 == nextId_);
        if (noNewerAllocated && (!tail.streaming || allowExtendStreamingTail)) {
            const uint64_t gapMs = (nowMs >= tail.updatedAtMs) ? (nowMs - tail.updatedAtMs) : 0;
            const bool cjk = isCjkDominantUtf8(tail.original);
            const size_t curUnits = cjk ? countUtf8Codepoints(tail.original) : tail.original.size();
            const size_t maxGrowUnits = cjk ? 46 : 124;
            const bool sentenceOpen = !tail.original.empty() && !endsWithSentenceTerminalPunct(tail.original);

            if (gapMs <= 4200ULL && curUnits < maxGrowUnits && (sentenceOpen || chunkIsContinuation)) {
                prep.targetSegmentId = tail.id;
                prep.extendingExistingSegment = true;
                prep.activeOriginalPrefix = tail.original;
                prep.activeTranslationPrefix = tail.translation;
                prep.rollingContextBlock = buildRollingContextBlock(2, 180, tail.id);
                prep.asrContinuationPrompt = buildAsrContinuationPrompt(180, 0, nowMs);
                return prep;
            }
        }
    }

    prep.targetSegmentId = allocatePendingSegmentId();
    prep.extendingExistingSegment = false;
    if (contextFresh) {
        prep.rollingContextBlock = buildRollingContextBlock(2, 180, 0);
        prep.asrContinuationPrompt = buildAsrContinuationPrompt(180, 0, nowMs);
    }
    return prep;
}

bool CaptionReconciler::upsertStreamingSegment(uint64_t segId,
                                               bool isContinuation,
                                               const ParsedCaptionTurn& parsed,
                                               uint64_t nowMs) {
    if (parsed.explicitlyEmpty) return false;
    CaptionSegment* seg = findById(segId);
    if (!seg) {
        if (parsed.original.empty() && parsed.translation.empty()) return false;
        CaptionSegment created;
        created.id = segId;
        created.streaming = true;
        created.isContinuation = isContinuation;
        created.updatedAtMs = nowMs;
        insertSegmentOrdered(std::move(created));
    } else {
        seg->streaming = true;
    }
    updateStreamingSegment(segId, parsed, nowMs);
    return true;
}

void CaptionReconciler::updateStreamingSegment(uint64_t segId,
                                               const ParsedCaptionTurn& parsed,
                                               uint64_t nowMs) {
    if (!parsed.revisePrevOrig.empty() && segments_.size() >= 2) {
        for (size_t i = segments_.size(); i > 0; --i) {
            if (segments_[i - 1].id == segId && i >= 2) {
                segments_[i - 2].original = parsed.revisePrevOrig;
                segments_[i - 2].updatedAtMs = nowMs;
                break;
            }
        }
    }
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    if (!parsed.original.empty()) seg->original = parsed.original;
    if (!parsed.translation.empty()) seg->translation = parsed.translation;
    seg->updatedAtMs = nowMs;
    if (!seg->empty()) lastActivityMs_ = nowMs;
}

bool CaptionReconciler::upsertSegmentOriginalDraft(uint64_t segId,
                                                   bool isContinuation,
                                                   const std::string& origDraft,
                                                   bool stillStreaming,
                                                   uint64_t nowMs) {
    const std::string clean = sanitizeCaptionTranscript(origDraft);
    if (clean.empty()) return false;
    CaptionSegment* seg = findById(segId);
    if (!seg) {
        CaptionSegment created;
        created.id = segId;
        created.streaming = stillStreaming;
        created.isContinuation = isContinuation;
        created.original = clean;
        created.updatedAtMs = nowMs;
        insertSegmentOrdered(std::move(created));
        lastActivityMs_ = nowMs;
        return true;
    }
    seg->original = clean;
    seg->streaming = stillStreaming;
    seg->updatedAtMs = nowMs;
    lastActivityMs_ = nowMs;
    return true;
}

void CaptionReconciler::setSegmentOriginalDraft(uint64_t segId,
                                                const std::string& origDraft,
                                                bool stillStreaming,
                                                uint64_t nowMs) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    seg->original = sanitizeCaptionTranscript(origDraft);
    seg->streaming = stillStreaming;
    seg->updatedAtMs = nowMs;
    if (!seg->empty()) lastActivityMs_ = nowMs;
}

void CaptionReconciler::finalizeSegment(uint64_t segId,
                                        const ParsedCaptionTurn& finalParsed,
                                        uint64_t nowMs,
                                        bool isContinuation,
                                        bool allowPostHocSplit,
                                        bool preserveExistingOnSilence) {
    if (finalParsed.explicitlyEmpty && preserveExistingOnSilence) {
        if (CaptionSegment* existing = findById(segId)) {
            existing->streaming = false;
        }
        return;
    }

    // Reject exact verbatim echo of the immediately preceding finalized segment
    if (!preserveExistingOnSilence && !finalParsed.explicitlyEmpty &&
        !finalParsed.original.empty() && !segments_.empty()) {
        const CaptionSegment* prev = nullptr;
        for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
            if (it->id != segId && !it->original.empty()) { prev = &(*it); break; }
        }
        if (prev) {
            const std::string nPrev = normalizeCaptionCompareKey(prev->original);
            const std::string nCur  = normalizeCaptionCompareKey(finalParsed.original);
            if (!nCur.empty() && nCur == nPrev) {
                discardSegment(segId);
                return;
            }
        }
    }

    if (!finalParsed.explicitlyEmpty && (!finalParsed.original.empty() || !finalParsed.translation.empty())) {
        upsertStreamingSegment(segId, isContinuation, finalParsed, nowMs);
    } else {
        updateStreamingSegment(segId, finalParsed, nowMs);
    }

    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id != segId) continue;
        it->streaming = false;
        if (!it->original.empty() && it->translation.empty() && finalParsed.sawStructuredTag) {
            it->sameLanguage = true;
        }
        it->updatedAtMs = nowMs;
        if (finalParsed.explicitlyEmpty || it->empty()) {
            if (!preserveExistingOnSilence || it->empty()) {
                segments_.erase(it);
            }
            return;
        }

        lastActivityMs_ = nowMs;
        if (!allowPostHocSplit) return;

        auto parts = splitModelNewlineSegments(*it);
        if (parts.size() >= 2) {
            parts[0].id = segId;
            parts[0].streaming = false;
            parts[0].updatedAtMs = nowMs;
            *it = std::move(parts[0]);

            auto insertPos = std::next(it);
            for (size_t k = 1; k < parts.size(); ++k) {
                parts[k].id = nextId_++;
                parts[k].streaming = false;
                parts[k].updatedAtMs = nowMs;
                insertPos = std::next(segments_.insert(insertPos, std::move(parts[k])));
            }
            trimToLimit();
        }
        return;
    }
}

void CaptionReconciler::discardSegment(uint64_t segId) {
    for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
        if (openTurnSegIds_[i] == segId) {
            openTurnSegIds_.erase(openTurnSegIds_.begin() + static_cast<std::ptrdiff_t>(i));
            if (i < openTurnSegFinalized_.size()) {
                openTurnSegFinalized_.erase(openTurnSegFinalized_.begin() + static_cast<std::ptrdiff_t>(i));
            }
            break;
        }
    }
    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id == segId) {
            segments_.erase(it);
            return;
        }
    }
}

} // namespace hoverdict
