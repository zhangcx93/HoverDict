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

size_t findBestClauseSplitByte(const std::string& text) {
    if (text.size() < 24) return std::string::npos;
    const size_t minB = (text.size() * 32) / 100;
    const size_t maxB = (text.size() * 70) / 100;
    const size_t midB = text.size() / 2;

    static constexpr const char* kPuncts[] = {
        "，", "；", "。", "！", "？", "、", ", ", "; ", ": ", " — ", " - "
    };
    size_t bestPunct = std::string::npos;
    size_t bestPunctDist = text.size();
    for (const char* p : kPuncts) {
        const size_t plen = std::strlen(p);
        size_t pos = minB;
        while ((pos = text.find(p, pos)) != std::string::npos && pos <= maxB) {
            const size_t cutAfter = pos + plen;
            const size_t dist = (cutAfter > midB) ? (cutAfter - midB) : (midB - cutAfter);
            if (dist < bestPunctDist) {
                bestPunctDist = dist;
                bestPunct = cutAfter;
            }
            pos += plen;
        }
    }
    if (bestPunct != std::string::npos && bestPunct < text.size()) return bestPunct;

    static constexpr const char* kConjs[] = {
        " because ", " although ", " however ", " where ", " which ", " while ", " and ", " but ", " that ", " so "
    };
    for (const char* cj : kConjs) {
        size_t pos = text.find(cj, minB);
        if (pos != std::string::npos && pos <= maxB) {
            return pos + 1;
        }
    }

    size_t bestSpace = std::string::npos;
    size_t bestSpaceDist = text.size();
    for (size_t i = minB; i <= maxB && i < text.size(); ++i) {
        if (text[i] == ' ') {
            const size_t dist = (i > midB) ? (i - midB) : (midB - i);
            if (dist < bestSpaceDist) {
                bestSpaceDist = dist;
                bestSpace = i + 1;
            }
        }
    }
    if (bestSpace != std::string::npos && bestSpace < text.size()) return bestSpace;

    size_t i = minB;
    while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0u) == 0x80u) ++i;
    while (i < midB && i < text.size()) {
        decodeUtf8Codepoint(text, i);
    }
    // Avoid slicing inside an embedded ASCII word/number inside CJK text (e.g. "GPT-4o")
    auto isEmbeddedAsciiTokenChar = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == '_';
    };
    while (i > 0 && i < text.size() && isEmbeddedAsciiTokenChar(text[i - 1]) && isEmbeddedAsciiTokenChar(text[i])) {
        ++i;
    }
    return (i > 0 && i < text.size()) ? i : std::string::npos;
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

std::string sanitizeCaptionTranscript(std::string raw, bool streamingPartial, bool isTranslation) {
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

    std::string clean;
    clean.reserve(raw.size());
    bool prevSpace = false;
    for (char c : raw) {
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
    clean = stripSpuriousCjkSpaces(clean);
    if (isKnownSilenceHallucination(clean, isTranslation)) return {};
    return clean;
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
    // If `b` already starts with `a` (model returned full combined sentence), use `b` directly
    if (normB.size() > normA.size() && normB.compare(0, normA.size(), normA) == 0) {
        return b;
    }

    const bool cjkMode = isCjkDominantUtf8(a) || isCjkDominantUtf8(b);
    if (!cjkMode) {
        auto wa = splitSpaceWords(a);
        auto wb = splitSpaceWords(b);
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
        // Check if incoming starts with the opening of prevOrig (model is outputting the full combined sentence)
        const size_t anchorLen = std::min<size_t>({ normPrev.size(), normInc.size(), 10 });
        const bool sameOpening = (anchorLen >= 3 && normPrev.compare(0, anchorLen, normInc, 0, anchorLen) == 0);

        if (sameOpening) {
            if (!isFinal && normInc.size() < normPrev.size() &&
                normPrev.compare(0, normInc.size(), normInc) == 0) {
                // Model is still streaming through the already-displayed prefix -> hold prevOrig steady (zero flicker!)
                out.original = prevOrig;
            } else {
                // Model either auto-corrected a word inside prevOrig OR extended past prevOrig!
                out.original = incoming.original;
            }
        } else {
            // Model output only the newly spoken continuation slice -> deduplicate overlap and append!
            if (!isFinal && normInc.size() < 4 && normPrev.compare(0, normInc.size(), normInc) == 0) {
                out.original = prevOrig;
            } else {
                out.original = joinOverlapDedupedTranscript(prevOrig, incoming.original);
            }
        }
    }

    // Keep previous translation visible while `O:` is streaming before `\nT:` tokens begin arriving
    if (incoming.translation.empty()) {
        out.translation = prevTrans;
    } else if (!isFinal && !prevTrans.empty()) {
        const std::string normPrevT = normalizeCaptionCompareKey(prevTrans);
        const std::string normIncT  = normalizeCaptionCompareKey(incoming.translation);
        if (!normIncT.empty() && normIncT.size() < normPrevT.size() &&
            normPrevT.compare(0, normIncT.size(), normIncT) == 0) {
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
                if (!out.original.empty()) out.original.push_back(' ');
                out.original += line;
            } else if (curField == Field::Trans) {
                if (!out.translation.empty()) out.translation.push_back(' ');
                out.translation += line;
            } else if (curField == Field::Revise) {
                if (!out.revisePrevOrig.empty()) out.revisePrevOrig.push_back(' ');
                out.revisePrevOrig += line;
            }
        } else {
            if (!plainFallback.empty()) plainFallback.push_back(' ');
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
    out.original = sanitizeCaptionTranscript(std::move(out.original), streamingPartial, /*isTranslation=*/false);
    out.translation = sanitizeCaptionTranscript(std::move(out.translation), streamingPartial, /*isTranslation=*/true);
    if (out.original.empty() && out.translation.empty()) {
        if ((sawOrigTag && sawTransTag) || (sawOrigTag && rawOrigNonEmpty)) {
            out.explicitlyEmpty = true;
        }
    }
    return out;
}

std::vector<CaptionSegment> splitLongCaptionClauseIfNeeded(const CaptionSegment& seg,
                                                           size_t maxLatinChars,
                                                           size_t maxCjkCodepoints) {
    auto exceedsBudget = [&](const std::string& s) -> bool {
        if (s.empty()) return false;
        const ScriptCounts sc = countScriptsUtf8(s);
        const bool cjkHeavy = static_cast<size_t>(sc.cjk + sc.kana + sc.hangul) * 2 >= std::max<size_t>(1, static_cast<size_t>(sc.latin));
        return cjkHeavy ? (countUtf8Codepoints(s) > maxCjkCodepoints) : (s.size() > maxLatinChars);
    };

    if (!exceedsBudget(seg.original) && !exceedsBudget(seg.translation)) {
        return { seg };
    }

    const size_t splitOrig = seg.original.empty() ? std::string::npos : findBestClauseSplitByte(seg.original);
    const size_t splitTrans = seg.translation.empty() ? std::string::npos : findBestClauseSplitByte(seg.translation);
    if (splitOrig == std::string::npos && splitTrans == std::string::npos) {
        return { seg };
    }

    CaptionSegment first = seg;
    CaptionSegment second = seg;
    first.streaming = false;
    second.isContinuation = true;

    if (!seg.original.empty()) {
        if (splitOrig != std::string::npos) {
            first.original = trimAscii(seg.original.substr(0, splitOrig));
            second.original = trimAscii(seg.original.substr(splitOrig));
        } else {
            first.original = seg.original;
            second.original.clear();
        }
    }
    if (!seg.translation.empty()) {
        if (splitTrans != std::string::npos) {
            first.translation = trimAscii(seg.translation.substr(0, splitTrans));
            second.translation = trimAscii(seg.translation.substr(splitTrans));
        } else {
            first.translation = seg.translation;
            second.translation.clear();
        }
    }

    if (first.empty() || second.empty()) return { seg };
    return { std::move(first), std::move(second) };
}

void CaptionReconciler::clear() {
    segments_.clear();
    nextId_ = 1;
    lastActivityMs_ = 0;
    committedTurnAnchors_.clear();
    pendingInterimLeads_.clear();
    activeTailSegId_ = 0;
    activeTailCreatedMs_ = 0;
    activeTailStableHits_ = 0;
    turnPrevFinal_.clear();
    lastRawInterim_.clear();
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
                prep.asrContinuationPrompt = buildAsrContinuationPrompt(180);
                return prep;
            }
        }
    }

    prep.targetSegmentId = allocatePendingSegmentId();
    prep.extendingExistingSegment = false;
    if (contextFresh) {
        prep.rollingContextBlock = buildRollingContextBlock(2, 180, 0);
        prep.asrContinuationPrompt = buildAsrContinuationPrompt(180);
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

        auto parts = splitLongCaptionClauseIfNeeded(*it);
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
    if (segId == activeTailSegId_) {
        activeTailSegId_ = 0;
        activeTailCreatedMs_ = 0;
        activeTailStableHits_ = 0;
        pendingInterimLeads_.clear();
    }
    committedTurnAnchors_.erase(
        std::remove_if(committedTurnAnchors_.begin(), committedTurnAnchors_.end(),
                       [segId](const CommittedTurnAnchor& a) { return a.segId == segId; }),
        committedTurnAnchors_.end());
    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id == segId) {
            segments_.erase(it);
            return;
        }
    }
}

std::string CaptionReconciler::buildRollingContextBlock(size_t maxTurns,
                                                        size_t maxBytes,
                                                        uint64_t excludeSegId) const {
    if (segments_.empty() || maxTurns == 0 || maxBytes == 0) return {};

    std::vector<const CaptionSegment*> chosen;
    for (auto it = segments_.rbegin(); it != segments_.rend() && chosen.size() < maxTurns; ++it) {
        if (it->id == excludeSegId) continue;
        if (it->streaming || it->original.empty()) continue;
        chosen.push_back(&(*it));
    }
    if (chosen.empty()) return {};
    std::reverse(chosen.begin(), chosen.end());

    std::string lines;
    for (const CaptionSegment* s : chosen) {
        if (lines.size() + s->original.size() + 4 > maxBytes && !lines.empty()) break;
        lines += "- " + s->original + "\n";
    }
    if (lines.empty()) return {};
    return "[Prior completed sentence (read-only terminology reference — NEVER repeat or continue)]\n" + lines;
}

std::string CaptionReconciler::buildAsrContinuationPrompt(size_t maxBytes) const {
    if (segments_.empty() || maxBytes == 0) return {};
    std::string joined;
    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (it->original.empty()) continue;
        std::string cand = joined.empty() ? it->original : (it->original + " " + joined);
        if (cand.size() > maxBytes) {
            if (joined.empty()) {
                size_t start = cand.size() - maxBytes;
                while (start < cand.size() && (static_cast<unsigned char>(cand[start]) & 0xC0u) == 0x80u) ++start;
                joined = cand.substr(start);
            }
            break;
        }
        joined = std::move(cand);
    }
    return joined;
}

} // namespace hoverdict
