#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "ai/ai_chat_transport.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

void CaptionReconciler::finishNonActiveStreamingSegments() {
    for (auto& s : segments_) {
        if (!isOpenTurnUnfinalizedSegment(s.id)) {
            s.streaming = false;
        }
    }
}

bool CaptionReconciler::updateSegmentTranslation(uint64_t segId,
                                                 const std::string& translationText,
                                                 bool isFinalTranslation,
                                                 uint64_t nowMs,
                                                 bool allowShorterReplacement,
                                                 bool isStreamingPartial) {
    CaptionSegment* seg = findById(segId);
    if (!seg || translationText.empty()) return false;

    const bool openUnfinalized = isOpenTurnUnfinalizedSegment(segId);

    // Never allow a late speculative (!isFinalTranslation) job to reopen an already-finalized
    // segment or overwrite a segment already resolved as `sameLanguage`.
    if (!isFinalTranslation && (seg->sameLanguage || (!openUnfinalized && !seg->streaming))) {
        return false;
    }

    // Hold old non-empty translation steady during divergent mid-stream SSE partial token ramp-up
    // so an incomplete mid-word fragment never overwrites a readable draft; prefix extensions stream
    // immediately, and completed responses apply atomically on `onFinished`.
    const bool holdDivergentPartial = isStreamingPartial || (!isFinalTranslation && !allowShorterReplacement);
    if (holdDivergentPartial && !seg->translation.empty()) {
        const std::string nOld = normalizeCaptionCompareKey(seg->translation);
        const std::string nNew = normalizeCaptionCompareKey(translationText);
        const bool extendsPrefix = !nOld.empty() && nNew.size() > nOld.size() &&
                                   nNew.compare(0, nOld.size(), nOld) == 0;
        if (!extendsPrefix) {
            return false;
        }
    }

    const bool textChanged = (seg->translation != translationText);
    const bool nextStreaming = (isFinalTranslation && !isStreamingPartial) ? openUnfinalized : true;
    const bool streamChanged = (seg->streaming != nextStreaming);
    seg->translation = translationText;
    seg->sameLanguage = false;
    seg->streaming = nextStreaming;
    seg->updatedAtMs = nowMs;
    lastActivityMs_ = nowMs;
    return textChanged || streamChanged;
}

std::string buildCommittedTurnAnchor(const std::vector<CaptionCommittedLine>& newlyCommitted) {
    if (newlyCommitted.empty()) return {};
    const std::string lastNorm = normalizeCaptionCompareKey(newlyCommitted.back().orig);
    if (lastNorm.empty()) return {};
    std::vector<size_t> cpBytes;
    cpBytes.reserve(lastNorm.size());
    for (size_t bi = 0; bi < lastNorm.size(); ) {
        cpBytes.push_back(bi);
        decodeUtf8Codepoint(lastNorm, bi);
    }
    const size_t anchorCps = std::min<size_t>(16u, cpBytes.size());
    return lastNorm.substr(cpBytes[cpBytes.size() - anchorCps]);
}

std::string sliceUncommittedTurnTail(const std::string& fullText,
                                     size_t committedNormCps,
                                     const std::string& committedAnchor) {
    if (committedNormCps == 0) return trimAscii(fullText);

    size_t targetCps = committedNormCps;
    bool matchedAnchor = false;
    if (!committedAnchor.empty()) {
        const std::string fullNorm = normalizeCaptionCompareKey(fullText);
        const size_t anchorCps = countUtf8Codepoints(committedAnchor);
        if (!fullNorm.empty() && anchorCps > 0) {
            std::vector<size_t> cpBytes;
            cpBytes.reserve(fullNorm.size());
            for (size_t bi = 0; bi < fullNorm.size(); ) {
                cpBytes.push_back(bi);
                decodeUtf8Codepoint(fullNorm, bi);
            }
            const size_t maxDrift = 24u;
            const size_t minStartCp = (committedNormCps > anchorCps + maxDrift)
                ? (committedNormCps - anchorCps - maxDrift) : 0u;
            size_t searchByte = (minStartCp < cpBytes.size()) ? cpBytes[minStartCp] : fullNorm.size();
            size_t bestEndCps = 0;
            size_t bestDist = static_cast<size_t>(-1);
            while (searchByte < fullNorm.size()) {
                const size_t found = fullNorm.find(committedAnchor, searchByte);
                if (found == std::string::npos) break;
                const size_t endByte = found + committedAnchor.size();
                size_t endCps = 0;
                for (size_t bi = 0; bi < endByte && bi < fullNorm.size(); ) {
                    decodeUtf8Codepoint(fullNorm, bi);
                    ++endCps;
                }
                if (endCps > committedNormCps + maxDrift) break;
                const size_t dist = (endCps >= committedNormCps)
                    ? (endCps - committedNormCps) : (committedNormCps - endCps);
                if (dist < bestDist) {
                    bestDist = dist;
                    bestEndCps = endCps;
                }
                size_t nextB = found;
                decodeUtf8Codepoint(fullNorm, nextB);
                searchByte = nextB;
            }
            if (bestDist <= maxDrift && bestEndCps > 0) {
                targetCps = bestEndCps;
                matchedAnchor = true;
            }
        }
    }

    size_t i = 0;
    size_t seen = 0;
    while (i < fullText.size() && seen < targetCps) {
        const uint32_t cp = decodeUtf8Codepoint(fullText, i);
        if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
            (cp >= '0' && cp <= '9') || (cp >= 0x0080u && isUnicodeLetterCp(cp))) {
            ++seen;
        }
    }
    if (seen < targetCps || i >= fullText.size()) return {};
    // On raw-count fallback (anchor absent/unmatched), never slice mid-word inside an ASCII token.
    if (!matchedAnchor && i > 0 && i < fullText.size()) {
        auto isAsciiAlpha = [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        };
        if (isAsciiAlpha(static_cast<unsigned char>(fullText[i - 1])) &&
            isAsciiAlpha(static_cast<unsigned char>(fullText[i]))) {
            while (i < fullText.size() && isAsciiAlpha(static_cast<unsigned char>(fullText[i]))) ++i;
        }
    }
    // Advance past trailing punctuation/closing quotes glued to the committed line, then whitespace.
    bool sawSpace = false;
    while (i < fullText.size()) {
        size_t probe = i;
        const uint32_t cp = decodeUtf8Codepoint(fullText, probe);
        const bool isSpace = (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x3000u);
        if (isSpace) {
            sawSpace = true;
            i = probe;
            continue;
        }
        if (sawSpace) break;
        const bool isWordOrUnambiguousOpen =
            (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9') ||
            (cp >= 0x0080u && isUnicodeLetterCp(cp)) ||
            cp == '(' || cp == '[' ||
            cp == 0x201Cu || cp == 0x2018u || cp == 0x300Au || cp == 0x300Cu || cp == 0x300Eu || cp == 0xFF08u;
        if (isWordOrUnambiguousOpen) break;
        i = probe;
    }
    return trimAscii(fullText.substr(i));
}

size_t advanceCommittedTurnCursor(const std::string& fullText,
                                  size_t prevCommittedNormCps,
                                  const std::vector<CaptionCommittedLine>& newlyCommitted) {
    if (newlyCommitted.empty()) return prevCommittedNormCps;
    size_t added = 0;
    for (const auto& line : newlyCommitted) {
        added += countUtf8Codepoints(normalizeCaptionCompareKey(line.orig));
    }
    const size_t expectedEndCps = prevCommittedNormCps + added;
    const std::string fullNorm = normalizeCaptionCompareKey(fullText);
    const size_t fullTotalCps = countUtf8Codepoints(fullNorm);
    const std::string anchor = buildCommittedTurnAnchor(newlyCommitted);
    if (!anchor.empty() && !fullNorm.empty()) {
        std::vector<size_t> fullCpBytes;
        fullCpBytes.reserve(fullNorm.size());
        for (size_t bi = 0; bi < fullNorm.size(); ) {
            fullCpBytes.push_back(bi);
            decodeUtf8Codepoint(fullNorm, bi);
        }
        const size_t anchorCps = countUtf8Codepoints(anchor);
        const size_t maxDrift = 24u;
        const size_t minStartCp = (expectedEndCps > anchorCps + maxDrift)
            ? (expectedEndCps - anchorCps - maxDrift) : 0u;
        size_t searchByte = (minStartCp < fullCpBytes.size()) ? fullCpBytes[minStartCp] : fullNorm.size();
        size_t bestEndCps = 0;
        size_t bestDist = static_cast<size_t>(-1);
        while (searchByte < fullNorm.size()) {
            const size_t foundByte = fullNorm.find(anchor, searchByte);
            if (foundByte == std::string::npos) break;
            const size_t endByte = foundByte + anchor.size();
            size_t endCps = 0;
            for (size_t bi = 0; bi < endByte && bi < fullNorm.size(); ) {
                decodeUtf8Codepoint(fullNorm, bi);
                ++endCps;
            }
            if (endCps > expectedEndCps + maxDrift) break;
            if (endCps > prevCommittedNormCps) {
                const size_t dist = (endCps >= expectedEndCps)
                    ? (endCps - expectedEndCps) : (expectedEndCps - endCps);
                if (dist < bestDist) {
                    bestDist = dist;
                    bestEndCps = endCps;
                }
            }
            size_t nextB = foundByte;
            decodeUtf8Codepoint(fullNorm, nextB);
            searchByte = nextB;
        }
        if (bestDist <= maxDrift && bestEndCps > prevCommittedNormCps) {
            return std::min(bestEndCps, fullTotalCps);
        }
    }
    return std::min(expectedEndCps, fullTotalCps);
}

bool areCommittedLinesGroundedInSource(const std::string& sourceText,
                                       const std::vector<CaptionCommittedLine>& lines) {
    if (lines.empty()) return false;
    const std::string srcNorm = normalizeCaptionCompareKey(sourceText);
    const size_t srcCps = countUtf8Codepoints(srcNorm);
    if (srcCps == 0) return false;

    size_t totalLineCps = 0;
    size_t searchFromByte = 0;
    bool checkedFirst = false;
    for (const auto& line : lines) {
        const std::string ln = normalizeCaptionCompareKey(line.orig);
        if (ln.empty()) continue;
        std::vector<size_t> cpBytes;
        cpBytes.reserve(ln.size());
        for (size_t bi = 0; bi < ln.size(); ) {
            cpBytes.push_back(bi);
            decodeUtf8Codepoint(ln, bi);
        }
        const size_t lnCps = cpBytes.size();
        totalLineCps += lnCps;
        if (totalLineCps > srcCps + 12u) return false;

        const size_t headCps = std::min<size_t>(10u, lnCps);
        const std::string headAnchor = (headCps < lnCps) ? ln.substr(0, cpBytes[headCps]) : ln;
        const size_t tailCps = std::min<size_t>(10u, lnCps);
        const std::string tailAnchor = ln.substr(cpBytes[lnCps - tailCps]);

        size_t headPos = srcNorm.find(headAnchor, searchFromByte);
        size_t headOffsetCps = 0;
        if (headPos == std::string::npos && lnCps >= 20u) {
            // Allow a small 1-word ASR repair at the very start of the line via secondary head anchor.
            const size_t altEnd = (lnCps > 20u) ? cpBytes[20u] : ln.size();
            const std::string headAnchor2 = ln.substr(cpBytes[10u], altEnd - cpBytes[10u]);
            headPos = srcNorm.find(headAnchor2, searchFromByte);
            if (headPos != std::string::npos) headOffsetCps = 10u;
        }

        size_t tailPos = (headPos != std::string::npos) ? srcNorm.find(tailAnchor, headPos) : std::string::npos;
        size_t tailEndByte = (tailPos != std::string::npos) ? (tailPos + tailAnchor.size()) : std::string::npos;
        size_t tailExtraCps = 0;
        if (tailPos == std::string::npos && headPos != std::string::npos && lnCps >= 20u) {
            // Allow a small 1-word ASR repair at the very end of the line via secondary tail anchor.
            const std::string tailAnchor2 = ln.substr(cpBytes[lnCps - 20u], cpBytes[lnCps - 10u] - cpBytes[lnCps - 20u]);
            const size_t t2 = srcNorm.find(tailAnchor2, headPos);
            if (t2 != std::string::npos) {
                tailPos = t2;
                tailEndByte = t2 + tailAnchor2.size();
                tailExtraCps = 10u;
            }
        }

        if (lnCps <= 16u) {
            // Short lines: accept either head or tail match monotonically from `searchFromByte`.
            if (headPos == std::string::npos) {
                tailPos = srcNorm.find(tailAnchor, searchFromByte);
                if (tailPos == std::string::npos) return false;
                headPos = tailPos;
                tailEndByte = tailPos + tailAnchor.size();
            } else if (tailPos == std::string::npos) {
                tailEndByte = headPos + headAnchor.size();
            }
        } else {
            // Normal/long lines MUST ground BOTH start and end in `srcNorm` with `head <= tail`,
            // blocking fabricated prefixes (e.g. `<ctx>` bleed) AND middle-clause deletions!
            if (headPos == std::string::npos || tailPos == std::string::npos || tailEndByte < headPos) {
                return false;
            }
            const size_t matchedSpanCps = countUtf8Codepoints(srcNorm.substr(headPos, tailEndByte - headPos)) +
                                          headOffsetCps + tailExtraCps;
            if (matchedSpanCps > lnCps + 24u || lnCps > matchedSpanCps + 24u) {
                return false;
            }
        }

        if (!checkedFirst) {
            const size_t startOffsetCps = countUtf8Codepoints(srcNorm.substr(0, headPos));
            const size_t estLineStartCps = (startOffsetCps > headOffsetCps) ? (startOffsetCps - headOffsetCps) : 0u;
            if (estLineStartCps > 24u) return false;
            checkedFirst = true;
        }
        searchFromByte = std::min(tailEndByte, srcNorm.size());
    }
    return totalLineCps > 0 && totalLineCps <= srcCps + 12u;
}

void CaptionReconciler::markSegmentTranslationDone(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    if (!isOpenTurnUnfinalizedSegment(segId)) {
        seg->streaming = false;
    }
}

void CaptionReconciler::clearSegmentTranslationAndFinish(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    seg->translation.clear();
    seg->sameLanguage = true;
    if (!isOpenTurnUnfinalizedSegment(segId)) {
        seg->streaming = false;
    }
}

std::string CaptionReconciler::segmentOriginal(uint64_t segId) const {
    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (it->id == segId) return it->original;
    }
    return {};
}

std::vector<RealtimeSegmentAction> CaptionReconciler::collectUntranslatedRecent(size_t maxCount) const {
    std::vector<RealtimeSegmentAction> out;
    for (auto it = segments_.rbegin(); it != segments_.rend() && out.size() < maxCount; ++it) {
        if (!it->original.empty() && it->translation.empty() && !it->sameLanguage) {
            out.push_back(RealtimeSegmentAction{
                it->id, it->original, buildPriorDialogueContext(it->id), {}, !isOpenTurnUnfinalizedSegment(it->id)
            });
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::vector<RealtimeSegmentAction> CaptionReconciler::prepareTargetLanguageRetranslate(size_t maxCount,
                                                                                       bool markStreaming) {
    for (auto& s : segments_) {
        s.translation.clear();
        s.sameLanguage = false;
        if (!isOpenTurnUnfinalizedSegment(s.id)) {
            s.streaming = false;
        }
    }
    std::vector<RealtimeSegmentAction> out;
    for (auto it = segments_.rbegin(); it != segments_.rend() && out.size() < maxCount; ++it) {
        if (it->original.empty()) continue;
        if (markStreaming) it->streaming = true;
        out.push_back(RealtimeSegmentAction{
            it->id, it->original, buildPriorDialogueContext(it->id), {}, !isOpenTurnUnfinalizedSegment(it->id)
        });
    }
    std::reverse(out.begin(), out.end());
    return out;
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

std::string CaptionReconciler::buildAsrContinuationPrompt(size_t maxBytes,
                                                          uint64_t excludeSegId,
                                                          uint64_t nowMs,
                                                          uint64_t maxAgeMs) const {
    if (segments_.empty() || maxBytes == 0) return {};
    std::string joined;
    uint64_t refTs = nowMs;

    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (it->original.empty()) continue;
        // Never feed the currently open utterance's own rows back into the ASR system prompt.
        if (it->id == excludeSegId || isOpenTurnSegment(it->id)) continue;
        if (maxAgeMs > 0 && it->updatedAtMs > 0) {
            if (refTs > 0 && refTs > it->updatedAtMs + maxAgeMs) break;
            refTs = it->updatedAtMs;
        }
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

std::string CaptionReconciler::buildPriorDialogueContext(uint64_t excludeSegId,
                                                         size_t maxTurns,
                                                         size_t maxBytes,
                                                         uint64_t nowMs,
                                                         uint64_t maxAgeMs,
                                                         bool includeTranslations) const {
    if (segments_.empty() || maxTurns == 0 || maxBytes == 0) return {};
    std::vector<std::string> lines;
    size_t usedBytes = 0;
    uint64_t prevTurnTs = nowMs;

    for (auto it = segments_.rbegin(); it != segments_.rend() && lines.size() < maxTurns; ++it) {
        if (excludeSegId != 0 && it->id >= excludeSegId) continue;
        if (excludeSegId == 0 && isOpenTurnUnfinalizedSegment(it->id)) continue;
        if (it->original.empty()) continue;

        if (nowMs > 0 && maxAgeMs > 0 && it->updatedAtMs > 0) {
            if (nowMs >= it->updatedAtMs && (nowMs - it->updatedAtMs) > maxAgeMs) break;
            if (prevTurnTs >= it->updatedAtMs && (prevTurnTs - it->updatedAtMs) > maxAgeMs) break;
            prevTurnTs = it->updatedAtMs;
        }

        std::string line = "- " + it->original;
        if (includeTranslations && !it->streaming && !it->translation.empty() && !it->sameLanguage) {
            line += " => " + it->translation;
        }
        if (usedBytes + line.size() + 1 > maxBytes) {
            if (!lines.empty()) break;
            // Never chop off the right end mid-sentence (which creates a dangling fragment tempting LLMs
            // to complete `<ctx>`!): keep the clean UTF-8 tail ending naturally at the sentence end instead.
            const std::string body = line.size() > 2u ? line.substr(2u) : line;
            const size_t budget = (maxBytes > 2u) ? (maxBytes - 2u) : maxBytes;
            if (body.size() > budget) {
                size_t start = body.size() - budget;
                while (start < body.size() && (static_cast<unsigned char>(body[start]) & 0xC0u) == 0x80u) ++start;
                if (start > 0 && start < body.size() && static_cast<unsigned char>(body[start]) < 0x80u && body[start] != ' ') {
                    const size_t sp = body.find(' ', start);
                    if (sp != std::string::npos && sp + 1u < body.size() && (body.size() - (sp + 1u)) >= 16u) {
                        start = sp + 1u;
                    }
                }
                line = "- " + trimAscii(body.substr(start));
            } else {
                line = truncateUtf8Bytes(line, maxBytes);
            }
        }
        usedBytes += line.size() + 1;
        lines.push_back(std::move(line));
    }
    if (lines.empty()) return {};
    std::reverse(lines.begin(), lines.end());

    std::string out;
    out.reserve(usedBytes);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out += lines[i];
    }
    return out;
}

std::vector<CaptionCommittedLine> CaptionReconciler::collectRecentFinalizedPairs(uint64_t excludeSegId,
                                                                                 size_t maxTurns,
                                                                                 uint64_t nowMs,
                                                                                 uint64_t maxAgeMs) const {
    std::vector<CaptionCommittedLine> out;
    if (maxTurns == 0) return out;
    for (auto it = segments_.rbegin(); it != segments_.rend() && out.size() < maxTurns; ++it) {
        if (excludeSegId != 0 && it->id >= excludeSegId) continue;
        if (it->streaming || it->sameLanguage) continue;
        if (it->original.empty() || it->translation.empty()) continue;
        if (nowMs > 0 && maxAgeMs > 0 && it->updatedAtMs > 0 &&
            nowMs > it->updatedAtMs && (nowMs - it->updatedAtMs) > maxAgeMs) {
            break;
        }
        out.push_back(CaptionCommittedLine{ trimAscii(it->original), trimAscii(it->translation) });
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string CaptionReconciler::buildContextReasonerTranscript(size_t maxTurns,
                                                              size_t maxBytes) const {
    if (segments_.empty() || maxTurns == 0 || maxBytes == 0) return {};
    std::vector<std::string> lines;
    size_t usedBytes = 0;

    for (auto it = segments_.rbegin(); it != segments_.rend() && lines.size() < maxTurns; ++it) {
        if (isOpenTurnUnfinalizedSegment(it->id) || it->original.empty()) continue;
        std::string line = "- " + it->original;
        if (usedBytes + line.size() + 1 > maxBytes) {
            if (!lines.empty()) break;
            // Never chop off the right end mid-sentence (which creates a dangling fragment tempting LLMs
            // to complete `<ctx>`!): keep the clean UTF-8 tail ending naturally at the sentence end instead.
            const std::string body = line.size() > 2u ? line.substr(2u) : line;
            const size_t budget = (maxBytes > 2u) ? (maxBytes - 2u) : maxBytes;
            if (body.size() > budget) {
                size_t start = body.size() - budget;
                while (start < body.size() && (static_cast<unsigned char>(body[start]) & 0xC0u) == 0x80u) ++start;
                if (start > 0 && start < body.size() && static_cast<unsigned char>(body[start]) < 0x80u && body[start] != ' ') {
                    const size_t sp = body.find(' ', start);
                    if (sp != std::string::npos && sp + 1u < body.size() && (body.size() - (sp + 1u)) >= 16u) {
                        start = sp + 1u;
                    }
                }
                line = "- " + trimAscii(body.substr(start));
            } else {
                line = truncateUtf8Bytes(line, maxBytes);
            }
        }
        usedBytes += line.size() + 1;
        lines.push_back(std::move(line));
    }
    if (lines.empty()) return {};
    std::reverse(lines.begin(), lines.end());

    std::string out;
    out.reserve(usedBytes);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out += lines[i];
    }
    return out;
}

namespace {

bool decodePartialJsonStringValue(const std::string& s, size_t openQuote, std::string& out, bool& outClosed) {
    out.clear();
    outClosed = false;
    if (openQuote >= s.size() || s[openQuote] != '"') return false;
    size_t i = openQuote + 1;
    while (i < s.size()) {
        const char c = s[i++];
        if (c == '"') { outClosed = true; return true; }
        if (c != '\\') { out.push_back(c); continue; }
        if (i >= s.size()) return true;
        const char e = s[i++];
        if (e == '"' || e == '\\' || e == '/') out.push_back(e);
        else if (e == 'n') out.push_back('\n');
        else if (e == 't') out.push_back(' ');
        else if (e == 'r') {}
        else if (e == 'u') {
            if (i + 4 > s.size()) return true;
            uint32_t cp = 0;
            bool ok = true;
            for (int k = 0; k < 4; ++k) {
                const char h = s[i + k];
                cp <<= 4;
                if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
                else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
                else { ok = false; break; }
            }
            if (ok) { encodeUtf8Codepoint(cp, out); i += 4; }
        }
    }
    return true;
}

} // namespace

bool parseCaptionLiveDeltaJson(const std::string& raw, CaptionLiveDeltaParsed& out) {
    out = CaptionLiveDeltaParsed{};
    std::string s = trimAscii(ai_detail::stripThinkBlocks(raw));
    const size_t lb = s.find('{');
    const size_t rb = s.rfind('}');
    if (lb == std::string::npos || rb == std::string::npos || rb <= lb) return false;
    JsonValue obj;
    if (!JsonValue::parse(s.substr(lb, rb - lb + 1), obj) || !obj.isObject()) return false;

    out.mergePrev = obj.get("merge_prev").asBool(false);
    if (obj.has("completed") && obj.get("completed").isArray()) {
        for (const auto& item : obj.get("completed").asArray()) {
            if (!item.isObject()) continue;
            const std::string o = sanitizeCaptionTranscript(item.get("o").asString(), /*streamingPartial=*/false);
            const std::string t = sanitizeCaptionTranscript(item.get("t").asString(), /*streamingPartial=*/false, /*isTranslation=*/true);
            if (!o.empty()) {
                out.completed.push_back(CaptionCommittedLine{ o, t });
            }
        }
    }
    const std::string opStr = obj.has("live_op") ? obj.get("live_op").asString() : obj.get("op").asString();
    const std::string txtStr = obj.has("live_t") ? obj.get("live_t").asString() : obj.get("text").asString();
    out.liveOp = toLowerAscii(trimAscii(opStr));
    if (out.liveOp != "append" && out.liveOp != "replace" && out.liveOp != "keep" && out.liveOp != "already_target_lang") {
        if (out.completed.empty()) return false;
        out.liveOp = "keep";
    }
    out.liveText = sanitizeCaptionTranscript(txtStr, /*streamingPartial=*/false, /*isTranslation=*/true);
    return true;
}

bool tryExtractCaptionLiveDeltaPartial(const std::string& raw, std::string& outOp, std::string& outText) {
    outOp.clear();
    outText.clear();
    // Hold SSE partials whenever `merge_prev` is not explicitly `false` or `completed` is non-empty.
    const size_t mpPos = raw.find("\"merge_prev\"");
    if (mpPos != std::string::npos) {
        size_t p = raw.find(':', mpPos + 12);
        if (p == std::string::npos) return false;
        ++p;
        while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t' || raw[p] == '\r' || raw[p] == '\n')) ++p;
        if (raw.compare(p, 5, "false") != 0) return false;
    }
    const size_t compPos = raw.find("\"completed\"");
    if (compPos != std::string::npos) {
        const size_t lb = raw.find('[', compPos + 11);
        if (lb == std::string::npos) return false;
        size_t p = lb + 1;
        while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t' || raw[p] == '\r' || raw[p] == '\n')) ++p;
        if (p >= raw.size() || raw[p] != ']') return false;
    }
    auto findFieldQuote = [&](const char* key) -> size_t {
        const size_t kp = raw.find(key);
        if (kp == std::string::npos) return std::string::npos;
        size_t p = raw.find(':', kp + std::strlen(key));
        if (p == std::string::npos) return std::string::npos;
        ++p;
        while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t' || raw[p] == '\r' || raw[p] == '\n')) ++p;
        return (p < raw.size() && raw[p] == '"') ? p : std::string::npos;
    };
    size_t opQ = findFieldQuote("\"live_op\"");
    if (opQ == std::string::npos) opQ = findFieldQuote("\"op\"");
    if (opQ == std::string::npos) return false;
    bool opClosed = false;
    if (!decodePartialJsonStringValue(raw, opQ, outOp, opClosed) || !opClosed) return false;
    outOp = toLowerAscii(trimAscii(outOp));
    if (outOp != "append" && outOp != "replace") return false;
    size_t txtQ = findFieldQuote("\"live_t\"");
    if (txtQ == std::string::npos) txtQ = findFieldQuote("\"text\"");
    if (txtQ == std::string::npos) return false;
    bool txtClosed = false;
    decodePartialJsonStringValue(raw, txtQ, outText, txtClosed);
    outText = normalizeCaptionRichText(outText, /*streamingPartial=*/!txtClosed);
    return !outText.empty();
}

bool parseCaptionLocalLinesJson(const std::string& raw, CaptionLocalLinesParsed& out) {
    out = CaptionLocalLinesParsed{};
    std::string s = trimAscii(ai_detail::stripThinkBlocks(raw));
    const size_t lb = s.find('{');
    const size_t rb = s.rfind('}');
    if (lb == std::string::npos || rb == std::string::npos || rb <= lb) return false;
    JsonValue obj;
    if (!JsonValue::parse(s.substr(lb, rb - lb + 1), obj) || !obj.isObject()) return false;
    if (!obj.has("lines") && !obj.has("same_lang")) return false;

    out.sameLang = obj.get("same_lang").asBool(false);
    out.mergePrev = obj.get("merge_prev").asBool(false);
    if (obj.has("lines") && obj.get("lines").isArray()) {
        for (const auto& item : obj.get("lines").asArray()) {
            if (!item.isObject()) continue;
            const std::string o = sanitizeCaptionTranscript(item.get("o").asString(), /*streamingPartial=*/false);
            const std::string t = sanitizeCaptionTranscript(item.get("t").asString(), /*streamingPartial=*/false, /*isTranslation=*/true);
            if (!o.empty() && !t.empty()) {
                out.lines.push_back(CaptionCommittedLine{ o, t });
            }
        }
    }
    return out.sameLang || !out.lines.empty();
}

bool tryExtractCaptionLocalLinesPartial(const std::string& raw,
                                        const std::string& fullInputOrig,
                                        std::string& outPartialTrans) {
    outPartialTrans.clear();
    // Hold if `same_lang` or `merge_prev` is not explicitly `false` yet
    auto requireJsonFieldFalse = [&](const char* key) -> bool {
        const size_t pos = raw.find(key);
        if (pos == std::string::npos) return true;
        size_t p = raw.find(':', pos + std::strlen(key));
        if (p == std::string::npos) return false;
        ++p;
        while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t' || raw[p] == '\r' || raw[p] == '\n')) ++p;
        return raw.compare(p, 5, "false") == 0;
    };
    if (!requireJsonFieldFalse("\"same_lang\"") || !requireJsonFieldFalse("\"merge_prev\"")) return false;
    const size_t linesPos = raw.find("\"lines\"");
    if (linesPos == std::string::npos) return false;
    const size_t arrOpen = raw.find('[', linesPos + 7);
    if (arrOpen == std::string::npos) return false;
    const size_t obj1 = raw.find('{', arrOpen + 1);
    if (obj1 == std::string::npos) return false;

    auto findKeyQuoteFrom = [&](size_t start, const char* key) -> size_t {
        const size_t kp = raw.find(key, start);
        if (kp == std::string::npos) return std::string::npos;
        size_t p = raw.find(':', kp + std::strlen(key));
        if (p == std::string::npos) return std::string::npos;
        ++p;
        while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t' || raw[p] == '\r' || raw[p] == '\n')) ++p;
        return (p < raw.size() && raw[p] == '"') ? p : std::string::npos;
    };

    const size_t oQ = findKeyQuoteFrom(obj1 + 1, "\"o\"");
    if (oQ == std::string::npos) return false;
    std::string oVal;
    bool oClosed = false;
    if (!decodePartialJsonStringValue(raw, oQ, oVal, oClosed) || !oClosed) return false;

    // If `lines[0].o` is shorter than `fullInputOrig`, the model is splitting into >= 2 lines -> hold cleanly!
    const std::string normO = normalizeCaptionCompareKey(oVal);
    const std::string normFull = normalizeCaptionCompareKey(fullInputOrig);
    if (!normFull.empty() && normO.size() + 4u < normFull.size()) return false;

    const size_t tQ = findKeyQuoteFrom(oQ + 1, "\"t\"");
    if (tQ == std::string::npos) return false;
    std::string tVal;
    bool tClosed = false;
    decodePartialJsonStringValue(raw, tQ, tVal, tClosed);
    // If a second object has already started after closing the first, hold for atomic multi-line commit.
    if (tClosed) {
        const size_t obj1End = raw.find('}', tQ);
        if (obj1End != std::string::npos && raw.find('{', obj1End + 1) != std::string::npos) {
            return false;
        }
    }
    outPartialTrans = normalizeCaptionRichText(tVal, /*streamingPartial=*/!tClosed);
    return !outPartialTrans.empty();
}

std::string buildLocalCaptionLinesSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    const std::string lo = toLowerAscii(destLang);
    const bool isZhHant = (lo.find("chinese") != std::string::npos && lo.find("traditional") != std::string::npos);
    const bool isZhHans = (!isZhHant && lo.find("chinese") != std::string::npos);
    const bool isJa = (lo.find("japanese") != std::string::npos);
    const bool isEn = (lo.find("english") != std::string::npos);

    std::string prompt = "Live subtitle segmenter and translator into " + destLang + ".\n"
        "Input: optional <prev> (the immediately preceding subtitle line, which may have been cut mid-sentence by an audio pause) and <speech> (newly heard speech).\n"
        "Output JSON: {\"same_lang\": boolean, \"merge_prev\": boolean, \"lines\": [{\"o\": string, \"t\": string}, ...]}.\n"
        "Rules:\n"
        "1. If <speech> ITSELF is already completely written in " + destLang + ": set \"same_lang\": true, \"merge_prev\": false, \"lines\": [].\n"
        "2. Auto-correct mid-sentence pause breaks via \"merge_prev\":\n"
        "   - Set \"merge_prev\": true ONLY when <prev> is provided, <prev> ends mid-sentence or mid-phrase (missing its object, verb, or modifier — NOT ending with a finished sentence), AND the opening of <speech> grammatically continues THAT EXACT SAME sentence without starting a new sentence.\n"
        "     * When \"merge_prev\": true: \"lines\"[0].\"o\" MUST combine <prev> + ONLY the completing clause of <speech> into ONE grammatical sentence (smoothing seam period/capitalization), and \"lines\"[0].\"t\" MUST translate that combined sentence. Put any subsequent sentences of <speech> into \"lines\"[1], \"lines\"[2], ...\n"
        "   - Set \"merge_prev\": false whenever <prev> is omitted, <prev> ALREADY ends a complete sentence/clause, or <speech> begins a new sentence/thought (e.g. \"Well, ...\", \"Yeah, ...\", \"So, ...\"). NEVER merge two separate sentences and NEVER repeat <prev> when \"merge_prev\": false.\n"
        "3. Split long speech, multiple sentences, and dialogue turn changes (e.g. question -> answer) into concise, readable subtitle lines (1-2 sentences or 1 complete thought per line; never split mid-clause before a comma). Keep \"o\" in the original spoken language. Write each \"t\" in pure, natural " + destLang + " translating EVERY word and concept of its own \"o\" (translate all ordinary foreign words and descriptive terms into " + destLang + " without parenthetical glosses; keep only proper names, brands, or standard acronyms like AI/DNA). Repair obvious ASR mishearings using <scene> when highly confident. Plain text only (no Markdown/LaTeX).";

    if (isZhHans) {
        prompt += "\nExample A (incomplete <prev>):\n<prev>\nWe decided to postpone the\n</prev>\n<speech>\nproduct launch until Friday. Did the team agree?\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":true,\"lines\":["
            "{\"o\":\"We decided to postpone the product launch until Friday.\",\"t\":\"\xE6\x88\x91\xE4\xBB\xAC\xE5\x86\xB3\xE5\xAE\x9A\xE6\x8A\x8A\xE4\xBA\xA7\xE5\x93\x81\xE5\x8F\x91\xE5\xB8\x83\xE6\x8E\xA8\xE8\xBF\x9F\xE5\x88\xB0\xE5\x91\xA8\xE4\xBA\x94\xE3\x80\x82\"},"
            "{\"o\":\"Did the team agree?\",\"t\":\"\xE5\x9B\xA2\xE9\x98\x9F\xE5\x90\x8C\xE6\x84\x8F\xE4\xBA\x86\xE5\x90\x97\xEF\xBC\x9F\"}]}"
            "\nExample B (incomplete <prev> with ASR period):\n<prev>\nHe spent years studying.\n</prev>\n<speech>\nInsects.\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":true,\"lines\":[{\"o\":\"He spent years studying insects.\",\"t\":\"\xE4\xBB\x96\xE8\x8A\xB1\xE4\xBA\x86\xE5\xA5\xBD\xE5\x87\xA0\xE5\xB9\xB4\xE7\xA0\x94\xE7\xA9\xB6\xE6\x98\x86\xE8\x99\xAB\xE3\x80\x82\"}]}"
            "\nExample C (complete <prev> -> NO merge):\n<prev>\nThe interesting part was that the senior engineer fixed the bug.\n</prev>\n<speech>\nWell, you would think the junior developer fixed it. Did the manager notice? Yes, immediately.\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":false,\"lines\":["
            "{\"o\":\"Well, you would think the junior developer fixed it.\",\"t\":\"\xE5\x97\xAF\xEF\xBC\x8C\xE4\xBD\xA0\xE4\xBC\x9A\xE4\xBB\xA5\xE4\xB8\xBA\xE6\x98\xAF\xE5\x88\x9D\xE7\xBA\xA7\xE5\xBC\x80\xE5\x8F\x91\xE8\x80\x85\xE4\xBF\xAE\xE5\xA5\xBD\xE7\x9A\x84\xE3\x80\x82\"},"
            "{\"o\":\"Did the manager notice?\",\"t\":\"\xE7\xBB\x8F\xE7\x90\x86\xE6\xB3\xA8\xE6\x84\x8F\xE5\x88\xB0\xE4\xBA\x86\xE5\x90\x97\xEF\xBC\x9F\"},"
            "{\"o\":\"Yes, immediately.\",\"t\":\"\xE6\x98\xAF\xE7\x9A\x84\xEF\xBC\x8C\xE7\xAB\x8B\xE5\x88\xBB\xE5\xB0\xB1\xE6\xB3\xA8\xE6\x84\x8F\xE5\x88\xB0\xE4\xBA\x86\xE3\x80\x82\"}]}";
    } else if (isZhHant) {
        prompt += "\nExample A (incomplete <prev>):\n<prev>\nWe decided to postpone the\n</prev>\n<speech>\nproduct launch until Friday. Did the team agree?\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":true,\"lines\":["
            "{\"o\":\"We decided to postpone the product launch until Friday.\",\"t\":\"\xE6\x88\x91\xE5\x80\x91\xE6\xB1\xBA\xE5\xAE\x9A\xE6\x8A\x8A\xE7\x94\xA2\xE5\x93\x81\xE7\x99\xBC\xE5\xB8\x83\xE6\x8E\xA8\xE9\x81\xB2\xE5\x88\xB0\xE9\x80\xB1\xE4\xBA\x94\xE3\x80\x82\"},"
            "{\"o\":\"Did the team agree?\",\"t\":\"\xE5\x9C\x98\xE9\x9A\x8A\xE5\x90\x8C\xE6\x84\x8F\xE4\xBA\x86\xE5\x97\x8E\xEF\xBC\x9F\"}]}"
            "\nExample B (complete <prev>):\n<prev>\nThe weather cleared up quickly.\n</prev>\n<speech>\nShould we walk to the park? Yes, let's go now.\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":false,\"lines\":["
            "{\"o\":\"Should we walk to the park?\",\"t\":\"\xE6\x88\x91\xE5\x80\x91\xE8\xA6\x81\xE6\xAD\xA5\xE8\xA1\x8C\xE5\x8E\xBB\xE5\x85\xAC\xE5\x9C\x92\xE5\x97\x8E\xEF\xBC\x9F\"},"
            "{\"o\":\"Yes, let's go now.\",\"t\":\"\xE5\xA5\xBD\xE7\x9A\x84\xEF\xBC\x8C\xE6\x88\x91\xE5\x80\x91\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x87\xBA\xE7\x99\xBC\xE5\x90\xA7\xE3\x80\x82\"}]}";
    } else if (isJa) {
        prompt += "\nExample A (incomplete <prev>):\n<prev>\nWe decided to postpone the\n</prev>\n<speech>\nproduct launch until Friday. Did the team agree?\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":true,\"lines\":["
            "{\"o\":\"We decided to postpone the product launch until Friday.\",\"t\":\"\xE8\xA3\xBD\xE5\x93\x81\xE3\x81\xAE\xE7\x99\xBA\xE5\xA3\xB2\xE3\x82\x92\xE9\x87\x91\xE6\x9B\x9C\xE6\x97\xA5\xE3\x81\xBE\xE3\x81\xA7\xE5\xBB\xB6\xE6\x9C\x9F\xE3\x81\x99\xE3\x82\x8B\xE3\x81\x93\xE3\x81\xA8\xE3\x81\xAB\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F\xE3\x80\x82\"},"
            "{\"o\":\"Did the team agree?\",\"t\":\"\xE3\x83\x81\xE3\x83\xBC\xE3\x83\xA0\xE3\x81\xAF\xE8\xB3\x9B\xE6\x88\x90\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F\xE3\x81\x8B\xEF\xBC\x9F\"}]}"
            "\nExample B (complete <prev>):\n<prev>\nThe weather cleared up quickly.\n</prev>\n<speech>\nShould we walk to the park? Yes, let's go now.\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":false,\"lines\":["
            "{\"o\":\"Should we walk to the park?\",\"t\":\"\xE5\x85\xAC\xE5\x9C\x92\xE3\x81\xBE\xE3\x81\xA7\xE6\xAD\xA9\xE3\x81\x84\xE3\x81\xA6\xE8\xA1\x8C\xE3\x81\x8D\xE3\x81\xBE\xE3\x81\x97\xE3\x82\x87\xE3\x81\x86\xE3\x81\x8B\xEF\xBC\x9F\"},"
            "{\"o\":\"Yes, let's go now.\",\"t\":\"\xE3\x81\xAF\xE3\x81\x84\xE3\x80\x81\xE4\xBB\x8A\xE3\x81\x99\xE3\x81\x90\xE8\xA1\x8C\xE3\x81\x8D\xE3\x81\xBE\xE3\x81\x97\xE3\x82\x87\xE3\x81\x86\xE3\x80\x82\"}]}";
    } else if (isEn) {
        prompt += "\nExample A (incomplete <prev>):\n<prev>\nDecidimos posponer el\n</prev>\n<speech>\nlanzamiento hasta el viernes. \xC2\xBF""Estuvo de acuerdo el equipo?\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":true,\"lines\":["
            "{\"o\":\"Decidimos posponer el lanzamiento hasta el viernes.\",\"t\":\"We decided to postpone the launch until Friday.\"},"
            "{\"o\":\"\xC2\xBF""Estuvo de acuerdo el equipo?\",\"t\":\"Did the team agree?\"}]}"
            "\nExample B (complete <prev>):\n<prev>\nEl cielo se despej\xC3\xB3 r\xC3\xA1pido.\n</prev>\n<speech>\n\xC2\xBF""Caminamos al parque? S\xC3\xAD, vamos ahora.\n</speech>\n-> "
            "{\"same_lang\":false,\"merge_prev\":false,\"lines\":["
            "{\"o\":\"\xC2\xBF""Caminamos al parque?\",\"t\":\"Should we walk to the park?\"},"
            "{\"o\":\"S\xC3\xAD, vamos ahora.\",\"t\":\"Yes, let's go now.\"}]}";
    }
    if (!sceneContextBlock.empty()) {
        prompt += "\n" + sceneContextBlock;
    }
    return prompt;
}

bool isSameLanguageCaptionSentinel(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    return lo == "[same]" || lo == "[same_lang]" || lo == "[no_translation]" || lo == "same";
}

namespace {

void stripXmlBlock(std::string& s, const char* openTag, const char* closeTag) {
    if (s.find('<') == std::string::npos) return;
    const size_t openLen = std::strlen(openTag);
    const size_t closeLen = std::strlen(closeTag);
    while (true) {
        const std::string lo = toLowerAscii(s);
        const size_t p = lo.find(openTag);
        if (p == std::string::npos) break;
        const size_t q = lo.find(closeTag, p + openLen);
        if (q != std::string::npos) {
            s.erase(p, (q + closeLen) - p);
        } else {
            s.erase(p, openLen);
        }
    }
}

} // namespace

std::string cleanTranslatedCaptionOutput(std::string raw, bool streamingPartial) {
    raw = ai_detail::stripThinkBlocks(std::move(raw));
    if (isSameLanguageCaptionSentinel(raw)) return {};
    stripXmlBlock(raw, "<scene>", "</scene>");
    stripXmlBlock(raw, "<ctx>", "</ctx>");
    stripXmlBlock(raw, "<draft>", "</draft>");
    raw = trimAscii(raw);
    if (isSameLanguageCaptionSentinel(raw)) return {};
    if (asciiStartsWithIgnoreCase(raw, "<text")) {
        const size_t gt = raw.find('>');
        if (gt != std::string::npos && gt <= 32 && (gt == 5 || raw[5] == ' ')) {
            raw = trimAscii(raw.substr(gt + 1));
        } else if (streamingPartial && raw.size() <= 32 && (raw.size() == 5 || raw[5] == ' ')) {
            return {};
        }
    } else if (streamingPartial && !raw.empty() && raw.front() == '<' && raw.size() < 7) {
        const std::string lowHead = toLowerAscii(raw);
        for (const char* tag : { "<text", "<ctx>", "<scene>", "<draft>" }) {
            if (std::strncmp(tag, lowHead.c_str(), lowHead.size()) == 0) return {};
        }
    }
    if (raw.size() >= 7 && asciiStartsWithIgnoreCase(raw.substr(raw.size() - 7), "</text>")) {
        raw = trimAscii(raw.substr(0, raw.size() - 7));
    } else if (streamingPartial && !raw.empty()) {
        static constexpr const char* kCloseTag = "</text>";
        for (size_t k = std::min<size_t>(6, raw.size()); k >= 1; --k) {
            const std::string tailLow = toLowerAscii(raw.substr(raw.size() - k));
            if (std::strncmp(kCloseTag, tailLow.c_str(), k) == 0) {
                raw = trimAscii(raw.substr(0, raw.size() - k));
                break;
            }
        }
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    raw = normalizeCaptionRichText(raw, streamingPartial);
    raw = sanitizeCaptionTranscript(std::move(raw), streamingPartial, /*isTranslation=*/true);
    if (asciiStartsWithIgnoreCase(raw, "t:")) {
        raw = trimAscii(raw.substr(2));
    } else if (asciiStartsWithIgnoreCase(raw, "translation:")) {
        raw = trimAscii(raw.substr(12));
    }
    if (raw.size() >= 2 &&
        ((raw.front() == '"' && raw.back() == '"') ||
         (raw.front() == '\'' && raw.back() == '\''))) {
        raw = trimAscii(raw.substr(1, raw.size() - 2));
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    return raw;
}

std::string buildGeminiLiveDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live simultaneous subtitle segmenter and translator to " + destLang + ".\n"
        "You receive optional older lines (<ctx>), optional <prev> (the immediately preceding subtitle line, which may have been cut mid-sentence by an audio pause), and the current uncommitted speech tail (status: live or final).\n"
        "1) Mid-sentence pause auto-correction (\"merge_prev\"):\n"
        "   - Set \"merge_prev\": true ONLY when <prev> is provided, <prev> is grammatically incomplete/dangling (cut mid-clause, missing object/verb/modifier), AND the opening of Current speech directly completes that exact clause (NOT when Current speech starts a new sentence or different speaker speaks).\n"
        "   - When \"merge_prev\": true: put the FULL merged line (<prev> + completing part of Current speech, smoothing seam period/capitalization) as \"completed\"[0] with its FULL " + destLang + " translation (and any subsequent completed lines in \"completed\"[1], ...).\n"
        "   - Otherwise set \"merge_prev\": false and NEVER repeat <prev>.\n"
        "2) Break long continuous speech and dialogue turns (e.g. question -> answer) into natural, concise subtitle lines semantically (1-2 sentences or one complete spoken thought per line):\n"
        "   - While status=\"live\": move a leading portion into \"completed\" ONLY when it is a complete thought/sentence or finished dialogue turn and more speech already follows (NEVER commit an incomplete clause or fragment ending with a comma).\n"
        "   - When status=\"final\": move ALL remaining speech into \"completed\" as clean subtitle lines and set live_op=\"keep\", live_t=\"\".\n"
        "3) Translate faithfully into pure, natural, grammatical " + destLang + " (translate all ordinary foreign words and descriptive terms into " + destLang + "; keep only proper names, brands, or standard acronyms like AI/DNA):\n"
        "   - Every item in \"completed\" has {o, t} where \"t\" is its FULL " + destLang + " translation (NEVER leave \"t\" empty unless \"o\" ITSELF is already written in " + destLang + ", in which case set t=\"\").\n"
        "   - For the remaining unfinished tail AFTER \"completed\" (when status=\"live\"), set live_op & live_t:\n"
        "     * \"append\": ONLY the NEW " + destLang + " text to append right after \"Already on screen\" (prefer \"append\" when natural; only use \"append\" when \"completed\" is empty and \"merge_prev\" is false).\n"
        "     * \"keep\": keep \"Already on screen\" unchanged (live_t=\"\") if nothing new needs appending or on status=\"final\".\n"
        "     * \"replace\": full natural " + destLang + " translation of ONLY the remaining tail.\n"
        "     * \"already_target_lang\": ONLY if the remaining tail ITSELF is already written in " + destLang + "; set live_t=\"\".\n"
        "- NEVER repeat text from <ctx> or <scene>. Repair obvious ASR mishearings using <scene> when highly confident. Plain text only (no Markdown/LaTeX).";
    if (!sceneContextBlock.empty()) {
        prompt += "\n" + sceneContextBlock;
    }
    return prompt;
}

std::string buildFastCaptionTranslateSystemPrompt(const std::string& destLang,
                                                  bool allowSameSentinel,
                                                  const std::string& sceneContextBlock,
                                                  bool /*hasDraft*/) {
    std::string prompt = "Live subtitle translator to " + destLang + ".\n"
        "- Translate ONLY <text> faithfully; never repeat or extrapolate from <ctx>/<scene>.\n"
        "- status=\"live\": incomplete fragment, omit trailing period unless present. status=\"final\": natural punctuation.\n"
        "- If <draft> is given (already on screen): keep its opening verbatim and smoothly append new words; revise earlier words only if the source meaning or <scene>/<ctx> clearly changed.\n"
        "- Fix obvious ASR phonetic mishearings with their official/idiomatic " + destLang + " name ONLY when HIGHLY CONFIDENT; keep <scene>/<ctx> terms consistent.\n"
        "- Plain text only (no Markdown/LaTeX; use Unicode \xCF\x80, \xC3\x97, \xC2\xB2).";
    if (!allowSameSentinel) {
        prompt += "\n- Always translate into " + destLang + " (never echo source). Output ONLY the translation.";
    } else {
        prompt += "\n- Output ONLY [SAME] if <text> itself is already completely " + destLang +
                  " (never because <draft> matches); for mixed speech translate all foreign parts to " + destLang +
                  " and keep " + destLang + " natural. Output ONLY the translation or [SAME].";
    }
    if (!sceneContextBlock.empty()) {
        prompt += "\n" + sceneContextBlock;
    }
    return prompt;
}

} // namespace hoverdict
