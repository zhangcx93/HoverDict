#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"

#include <algorithm>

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
            line = truncateUtf8Bytes(line, maxBytes);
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
            line = truncateUtf8Bytes(line, maxBytes);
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

} // namespace hoverdict
