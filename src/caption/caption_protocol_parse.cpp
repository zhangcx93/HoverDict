#include "caption/caption_text_format.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_translator.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <vector>

namespace hoverdict {

namespace {

bool isPureAcousticNoiseOrEmpty(const std::string& trimmed, bool isTranslation) {
    if (trimmed.empty()) return true;
    if (!isTranslation && isExplicitAcousticNoiseTag(trimmed)) return true;
    return !hasCaptionSpokenToken(trimmed);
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
                (isCjkUnspacedScriptCp(prevCp) && isCjkFullwidthPunctCp(afterCp)) ||
                (isCjkFullwidthPunctCp(prevCp) && isCjkUnspacedScriptCp(afterCp)) ||
                (isCjkFullwidthPunctCp(prevCp) && isCjkFullwidthPunctCp(afterCp));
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

bool isExplicitAcousticNoiseTag(const std::string& raw) {
    const std::string low = toLowerAscii(trimAscii(raw));
    if (low.empty()) return false;
    static constexpr const char* kAcousticTags[] = {
        "[silence]", "(silence)", "[music]", "(music)", "[applause]", "(applause)",
        "[blank_audio]", "[inaudible]", "(inaudible)", "[noise]", "(noise)",
        "(laughter)", "[laughter]", "(laughing)", "[laughing]"
    };
    for (const char* tag : kAcousticTags) {
        if (low == tag) return true;
    }
    return false;
}

std::string sanitizeCaptionTranscript(std::string raw, bool streamingPartial, bool isTranslation, bool preserveNewlines) {
    if (raw.empty()) return {};
    raw = ai_detail::stripThinkBlocks(std::move(raw));

    const size_t openThink = raw.find("<think>");
    if (openThink != std::string::npos) {
        raw.erase(openThink);
    }

    auto sanitizeSingleLine = [&](const std::string& lineRaw) -> std::string {
        if (!isTranslation && stripWireProtocolArtifacts(lineRaw).empty() &&
            lineRaw.find("**") != std::string::npos) {
            return {};
        }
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
        if (!isTranslation) clean = stripWireProtocolArtifacts(clean);
        clean = normalizeCaptionRichText(trimAscii(clean), streamingPartial);
        return stripSpuriousCjkSpaces(clean);
    };

    if (!preserveNewlines || (raw.find('\n') == std::string::npos && raw.find('\r') == std::string::npos)) {
        std::string clean = sanitizeSingleLine(raw);
        if (isPureAcousticNoiseOrEmpty(clean, isTranslation)) return {};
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
        if (line.empty() || isPureAcousticNoiseOrEmpty(line, isTranslation)) continue;
        if (!multi.empty()) multi.push_back('\n');
        multi += line;
    }
    if (isPureAcousticNoiseOrEmpty(multi, isTranslation)) return {};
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
    const bool cjkMode = isUnspacedCjkUtf8(a) || isUnspacedCjkUtf8(b);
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

    std::vector<size_t> bOffsets;
    for (size_t pos = 0; pos < b.size(); ) {
        bOffsets.push_back(pos);
        decodeUtf8Codepoint(b, pos);
    }
    bOffsets.push_back(b.size());
    const size_t maxChars = std::min<size_t>(6, bOffsets.size() > 0 ? bOffsets.size() - 1 : 0);
    const size_t minChars = (countUtf8Codepoints(normA) >= 2u && countUtf8Codepoints(normB) >= 2u) ? 2u : 1u;
    size_t skipBytesInB = 0;
    for (size_t k = maxChars; k >= minChars; --k) {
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
    if (incoming.explicitlyEmpty || prevOrig.empty()) return incoming;

    ParsedCaptionTurn out = incoming;
    const std::string normPrev = normalizeCaptionCompareKey(prevOrig);
    const std::string normInc  = normalizeCaptionCompareKey(incoming.original);

    if (incoming.original.empty()) {
        out.original = prevOrig;
    } else if (!normPrev.empty() && !normInc.empty()) {
        size_t ia = 0, ib = 0, commonLeadCps = 0;
        const size_t prevCps = countUtf8Codepoints(normPrev);
        const size_t incCps = countUtf8Codepoints(normInc);
        while (commonLeadCps < prevCps && ia < normPrev.size() && ib < normInc.size()) {
            if (decodeUtf8Codepoint(normPrev, ia) != decodeUtf8Codepoint(normInc, ib)) break;
            ++commonLeadCps;
        }
        if (!isFinal && incCps <= prevCps && commonLeadCps == incCps) {
            out.original = prevOrig;
        } else {
            out.original = joinOverlapDedupedTranscript(prevOrig, incoming.original);
        }
    }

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
    const std::string normCand = normalizeCaptionCompareKey(candidateOrig);
    if (normCand.empty()) return false;

    const size_t candCps = countUtf8Codepoints(normCand);
    const size_t priorCps = countUtf8Codepoints(normalizeCaptionCompareKey(priorPrefixOrig));
    const size_t addedCps = (candCps > priorCps) ? (candCps - priorCps) : 0;
    if (addedCps == 0 && !priorPrefixOrig.empty()) return true;

    const double sec = std::max(0.25, clipDurationSec);
    const size_t maxAllowedCps = static_cast<size_t>(sec * 65.0 + 24.0);
    return addedCps <= maxAllowedCps;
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

    enum class Field { None, Orig, Trans };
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

        if (asciiStartsWithIgnoreCase(line, "O:")) {
            out.sawStructuredTag = true;
            sawOrigTag = true;
            curField = Field::Orig;
            std::string val = trimAscii(line.substr(2));
            if (!val.empty()) rawOrigNonEmpty = true;
            if (toLowerAscii(val) == "[silence]" || toLowerAscii(val) == "none") {
                out.explicitlyEmpty = true;
                out.original.clear();
            } else if (!val.empty()) {
                if (!out.original.empty()) out.original.push_back('\n');
                out.original += val;
            }
        } else if (asciiStartsWithIgnoreCase(line, "T:")) {
            out.sawStructuredTag = true;
            sawTransTag = true;
            curField = Field::Trans;
            std::string val = trimAscii(line.substr(2));
            if (val == "S" || val == "s" || isSameLanguageCaptionSentinel(val)) {
                if (out.translation.empty()) out.explicitSameLanguage = true;
            } else if (!val.empty() && toLowerAscii(val) != "[silence]" && toLowerAscii(val) != "none") {
                out.explicitSameLanguage = false;
                if (!out.translation.empty()) out.translation.push_back('\n');
                out.translation += val;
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
            }
        } else {
            if (!plainFallback.empty()) plainFallback.push_back('\n');
            plainFallback += line;
        }
    }

    if (!out.sawStructuredTag && !plainFallback.empty()) {
        if (plainFallback == "O" || plainFallback == "T") return out;
        if (mode == CaptionDisplayMode::OriginalOnly) out.original = std::move(plainFallback);
        else out.translation = std::move(plainFallback);
    }

    out.original = sanitizeCaptionTranscript(std::move(out.original), streamingPartial, /*isTranslation=*/false, /*preserveNewlines=*/true);
    out.translation = sanitizeCaptionTranscript(std::move(out.translation), streamingPartial, /*isTranslation=*/true, /*preserveNewlines=*/true);
    if (!streamingPartial && mode != CaptionDisplayMode::OriginalOnly &&
        sawTransTag && !out.original.empty() && out.translation.empty()) {
        out.explicitSameLanguage = true;
    }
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
    if (origLines.size() <= 1u && transLines.size() <= 1u) return { seg };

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

} // namespace hoverdict
