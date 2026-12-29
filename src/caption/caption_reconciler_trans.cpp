#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace hoverdict {

void CaptionReconciler::finishNonActiveStreamingSegments() {
    for (auto& s : segments_) {
        if (!isOpenTurnUnfinalizedSegment(s.id)) {
            if (s.streaming) s.translation.clear();
            s.streaming = false;
        }
    }
}

bool CaptionReconciler::updateSegmentTranslation(uint64_t segId,
                                                 const std::string& translationText,
                                                 bool isFinalTranslation,
                                                 uint64_t nowMs,
                                                 bool allowShorterReplacement,
                                                 bool isStreamingPartial,
                                                 uint64_t revision) {
    CaptionSegment* seg = findById(segId);
    if (!seg || translationText.empty()) return false;

    // Monotonic revision guard: an OS-preempted older callback can never overwrite a newer translation!
    if (revision != 0 && seg->transRevision != 0 && revision < seg->transRevision) {
        return false;
    }

    const bool openUnfinalized = isOpenTurnUnfinalizedSegment(segId);

    // A late speculative (!isFinalTranslation) update must never reopen a finalized turn or overwrite
    // a turn whose latest ASR frame was OriginalOnly / confirmed same-language. When a Stage-2-confirmed
    // `sameLanguage` interim is held visually bold while Stage-2 re-evaluates extended text,
    // `openTurnHadNonExpectOrConfirmedSame_` is false so a real translation can atomically land.
    if (!isFinalTranslation && (!openUnfinalized || (seg->sameLanguage && openTurnHadNonExpectOrConfirmedSame_))) {
        return false;
    }

    // Hold old translation steady during divergent SSE partials so text never flickers/replaces
    // mid-stream; allow strictly clean prefix extensions and punctuation refinements only.
    const bool holdShortPartial = isStreamingPartial || (!isFinalTranslation && !allowShorterReplacement);
    if (holdShortPartial && !seg->translation.empty()) {
        const std::string nOld = normalizeCaptionCompareKey(seg->translation);
        const std::string nNew = normalizeCaptionCompareKey(translationText);
        const bool sameNormPunctUpdate = (!nOld.empty() && nNew == nOld && translationText != seg->translation);
        const bool extendsPrefix = nOld.empty()
            ? !nNew.empty()
            : (nNew.size() > nOld.size() && nNew.compare(0, nOld.size(), nOld) == 0);
        if (!extendsPrefix && !sameNormPunctUpdate) {
            return false;
        }
    }

    const bool textChanged = (seg->translation != translationText);
    const bool nextStreaming = (isFinalTranslation && !isStreamingPartial) ? openUnfinalized : true;
    const bool streamChanged = (seg->streaming != nextStreaming);
    seg->translation = translationText;
    seg->sameLanguage = false;
    seg->streaming = nextStreaming;
    if (revision > seg->transRevision) seg->transRevision = revision;
    seg->updatedAtMs = nowMs;
    lastActivityMs_ = nowMs;
    return textChanged || streamChanged;
}

void CaptionReconciler::markSegmentTranslationDone(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (seg && !isOpenTurnUnfinalizedSegment(segId)) seg->streaming = false;
}

void CaptionReconciler::markSegmentStreaming(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (seg && !seg->sameLanguage) seg->streaming = true;
}

void CaptionReconciler::clearSegmentTranslationAndFinish(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    seg->translation.clear();
    seg->sameLanguage = true;
    if (!isOpenTurnUnfinalizedSegment(segId)) seg->streaming = false;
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
            const bool isFin = !isOpenTurnUnfinalizedSegment(it->id);
            out.push_back(RealtimeSegmentAction{
                it->id, it->original, {}, {}, isFin, false, /*forceSpeculative=*/!isFin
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
        s.transRevision = 0;
        if (!isOpenTurnUnfinalizedSegment(s.id)) s.streaming = false;
    }
    std::vector<RealtimeSegmentAction> out;
    for (auto it = segments_.rbegin(); it != segments_.rend() && out.size() < maxCount; ++it) {
        if (it->original.empty()) continue;
        if (markStreaming) it->streaming = true;
        const bool isFin = !isOpenTurnUnfinalizedSegment(it->id);
        out.push_back(RealtimeSegmentAction{
            it->id, it->original, {}, {}, isFin, false, /*forceSpeculative=*/!isFin
        });
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string CaptionReconciler::buildRollingContextBlock(size_t maxTurns,
                                                        size_t maxBytes,
                                                        uint64_t excludeSegId) const {
    const std::string body = buildPriorDialogueContext(excludeSegId, maxTurns, maxBytes, 0, 0, /*includeTranslations=*/false);
    if (body.empty()) return {};
    return "[Prior completed sentence (read-only terminology reference — NEVER repeat or continue)]\n" + body + "\n";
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

namespace {

std::string clipContextBulletTail(const std::string& line, size_t maxBytes) {
    const std::string body = line.size() > 2u ? line.substr(2u) : line;
    const size_t budget = (maxBytes > 2u) ? (maxBytes - 2u) : maxBytes;
    if (body.size() <= budget) return truncateUtf8Bytes(line, maxBytes);
    size_t start = body.size() - budget;
    while (start < body.size() && (static_cast<unsigned char>(body[start]) & 0xC0u) == 0x80u) ++start;
    if (start > 0 && start < body.size() && static_cast<unsigned char>(body[start]) < 0x80u && body[start] != ' ') {
        const size_t sp = body.find(' ', start);
        if (sp != std::string::npos && sp + 1u < body.size() && (body.size() - (sp + 1u)) >= 16u) start = sp + 1u;
    }
    return "- " + trimAscii(body.substr(start));
}

// Walks strictly backwards in chronological `segments_` order starting BEFORE `excludeSegId`
// (never comparing `it->id >= excludeSegId`, which silently drops post-hoc split rows with higher IDs!).
size_t findWalkStartIndex(const std::deque<CaptionSegment>& segments, uint64_t excludeSegId) {
    if (excludeSegId == 0) return segments.size();
    for (size_t i = segments.size(); i > 0; --i) {
        if (segments[i - 1].id == excludeSegId) return i - 1;
    }
    return segments.size();
}

bool isCleanCommittedPrefixCutBoundary(const std::string& fullText, size_t cut) {
    if (cut == 0 || cut >= fullText.size()) return true;
    const unsigned char p = static_cast<unsigned char>(fullText[cut - 1]);
    const bool prevBound = (p <= 0x20u || p == '.' || p == ',' || p == '?' || p == '!' || p == ';' || p == ':' || p == '"' || p == ')');
    size_t probe = cut;
    const uint32_t nextCp = decodeUtf8Codepoint(fullText, probe);
    return prevBound || nextCp <= 0x20u || isUnspacedScriptCp(nextCp) || !isUnicodeLetterCp(nextCp);
}

} // namespace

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

    const size_t startIdx = findWalkStartIndex(segments_, excludeSegId);
    for (size_t i = startIdx; i > 0 && lines.size() < maxTurns; --i) {
        const auto& seg = segments_[i - 1];
        if (excludeSegId == 0 && isOpenTurnUnfinalizedSegment(seg.id)) continue;
        if (seg.original.empty()) continue;

        if (nowMs > 0 && maxAgeMs > 0 && seg.updatedAtMs > 0) {
            if (nowMs >= seg.updatedAtMs && (nowMs - seg.updatedAtMs) > maxAgeMs) break;
            if (prevTurnTs >= seg.updatedAtMs && (prevTurnTs - seg.updatedAtMs) > maxAgeMs) break;
            prevTurnTs = seg.updatedAtMs;
        }

        std::string line = "- " + seg.original;
        if (includeTranslations && !seg.streaming && !seg.translation.empty() && !seg.sameLanguage) {
            line += " => " + seg.translation;
        }
        if (usedBytes + line.size() + 1 > maxBytes) {
            if (!lines.empty()) break;
            line = clipContextBulletTail(line, maxBytes);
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
    if (maxTurns == 0 || segments_.empty()) return out;
    const size_t startIdx = findWalkStartIndex(segments_, excludeSegId);
    for (size_t i = startIdx; i > 0 && out.size() < maxTurns; --i) {
        const auto& seg = segments_[i - 1];
        if (seg.streaming || seg.sameLanguage || seg.original.empty() || seg.translation.empty()) continue;
        if (nowMs > 0 && maxAgeMs > 0 && seg.updatedAtMs > 0 &&
            nowMs > seg.updatedAtMs && (nowMs - seg.updatedAtMs) > maxAgeMs) {
            break;
        }
        out.push_back(CaptionCommittedLine{ trimAscii(seg.original), trimAscii(seg.translation) });
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string CaptionReconciler::buildContextReasonerTranscript(size_t maxTurns,
                                                              size_t maxBytes) const {
    return buildPriorDialogueContext(/*excludeSegId=*/0, maxTurns, maxBytes, 0, 0, /*includeTranslations=*/false);
}

std::string CaptionReconciler::reconcileCommittedTurnRows(const std::string& fullWithMerged,
                                                          bool isFinal,
                                                          uint64_t nowMs,
                                                          bool& inoutChanged,
                                                          std::vector<RealtimeSegmentAction>& outActions,
                                                          std::string* outPrependedLead,
                                                          uint64_t* outPrependedAnchorSegId,
                                                          size_t* outMatchedSpanIdx) {
    (void)isFinal;
    (void)outActions;
    if (outPrependedLead) outPrependedLead->clear();
    if (outPrependedAnchorSegId) *outPrependedAnchorSegId = 0;
    if (outMatchedSpanIdx) *outMatchedSpanIdx = 0;
    if (openTurnCommittedSpans_.empty()) return sliceOpenTurnUncommitted(fullWithMerged);
    const size_t cut = openTurnCommittedPrefix_.size();
    if (cut > 0 && fullWithMerged.size() >= cut &&
        fullWithMerged.compare(0, cut, openTurnCommittedPrefix_) == 0 &&
        isCleanCommittedPrefixCutBoundary(fullWithMerged, cut)) {
        std::string tail = (cut < fullWithMerged.size()) ? trimAscii(fullWithMerged.substr(cut)) : std::string{};
        if (!tail.empty() && openTurnCommittedSpans_.back().nextHeadHint.empty()) {
            openTurnCommittedSpans_.back().nextHeadHint = tail;
        }
        return tail;
    }

    size_t curByte = 0, startSpanIdx = 0;
    const std::string fullNorm = normalizeCaptionCompareKey(fullWithMerged);
    for (size_t k = 0; k < openTurnCommittedSpans_.size(); ++k) {
        const auto& spk = openTurnCommittedSpans_[k];
        if (spk.normCps < 5u) continue;
        size_t spanStartCps = static_cast<size_t>(-1);
        for (size_t hc : { size_t{ 8u }, size_t{ 6u }, size_t{ 5u } }) {
            size_t headBytes = 0, headSeen = 0;
            while (headBytes < spk.asrNormKey.size() && headSeen < hc) { decodeUtf8Codepoint(spk.asrNormKey, headBytes); ++headSeen; }
            if (headSeen < std::min<size_t>(hc, spk.normCps)) continue;
            const std::string headNeedle = spk.asrNormKey.substr(0, headBytes);
            const size_t hit = !headNeedle.empty() ? fullNorm.find(headNeedle) : std::string::npos;
            if (hit != std::string::npos) {
                spanStartCps = (hit > 0) ? countUtf8Codepoints(fullNorm.substr(0, hit)) : 0u;
                break;
            }
        }
        if (spanStartCps == static_cast<size_t>(-1) && !spk.tailAnchor.empty() &&
            countUtf8Codepoints(spk.tailAnchor) >= 6u) {
            const size_t tHit = fullNorm.find(spk.tailAnchor);
            if (tHit != std::string::npos) {
                const size_t endCps = countUtf8Codepoints(fullNorm.substr(0, tHit + spk.tailAnchor.size()));
                spanStartCps = (endCps > spk.normCps + 3u) ? (endCps - spk.normCps) : 0u;
            }
        }
        if (spanStartCps != static_cast<size_t>(-1)) {
            startSpanIdx = k;
            if (outMatchedSpanIdx) *outMatchedSpanIdx = k;
            if (spanStartCps >= 6u) {
                curByte = findUncommittedTurnTailByteOffset(fullWithMerged, spanStartCps);
                if (outPrependedLead && curByte > 0) *outPrependedLead = trimAscii(fullWithMerged.substr(0, curByte));
                if (outPrependedAnchorSegId) *outPrependedAnchorSegId = spk.segId;
            }
            break;
        }
    }

    for (size_t j = startSpanIdx; j < openTurnCommittedSpans_.size(); ++j) {
        while (curByte < fullWithMerged.size() && static_cast<unsigned char>(fullWithMerged[curByte]) <= 0x20u) ++curByte;
        if (curByte >= fullWithMerged.size()) break;
        auto& sp = openTurnCommittedSpans_[j];
        if (!sp.asrSlice.empty() && fullWithMerged.size() >= curByte + sp.asrSlice.size() &&
            fullWithMerged.compare(curByte, sp.asrSlice.size(), sp.asrSlice) == 0 &&
            isCleanCommittedPrefixCutBoundary(fullWithMerged, curByte + sp.asrSlice.size())) {
            curByte += sp.asrSlice.size();
            while (curByte < fullWithMerged.size() && static_cast<unsigned char>(fullWithMerged[curByte]) <= 0x20u) ++curByte;
            continue;
        }
        const std::string rem = fullWithMerged.substr(curByte);
        std::string nextHint = (j + 1u < openTurnCommittedSpans_.size())
            ? (!openTurnCommittedSpans_[j + 1u].asrSlice.empty() ? openTurnCommittedSpans_[j + 1u].asrSlice : sp.nextHeadHint)
            : ((openTurnSegIds_.size() == 1u && !segmentOriginal(openTurnSegIds_[0]).empty())
                   ? segmentOriginal(openTurnSegIds_[0]) : sp.nextHeadHint);

        const size_t relCut = findUncommittedTurnTailByteOffset(rem, sp.normCps, sp.tailAnchor, nextHint);
        const std::string newSlice = trimAscii(rem.substr(0, relCut));
        const std::string newNorm = normalizeCaptionCompareKey(newSlice);
        const size_t newNormCps = countUtf8Codepoints(newNorm);
        const bool unrelated = isUnrelatedTurnRewrite(sp.asrSlice, newSlice);
        CaptionSegment* cSeg = findById(sp.segId);
        const bool wouldSwallowLiveTail = (j + 1u == openTurnCommittedSpans_.size() && !openTurnSegIds_.empty() &&
                                           relCut >= rem.size() && newNormCps <= sp.normCps);
        const bool validRepair = !newNorm.empty() && newNorm != sp.asrNormKey && !wouldSwallowLiveTail &&
                                 !unrelated && newNormCps <= sp.normCps + std::max<size_t>(10u, sp.normCps / 3u);
        if (validRepair) {
            if (cSeg && cSeg->original != newSlice) { cSeg->original = newSlice; cSeg->updatedAtMs = nowMs; inoutChanged = true; }
            sp.asrSlice = newSlice;
            sp.asrNormKey = newNorm;
            sp.normCps = newNormCps;
            sp.tailAnchor = buildCommittedTurnAnchor({ { newSlice, {} } });
        }
        if (!unrelated) curByte = std::min(fullWithMerged.size(), curByte + relCut);
    }

    commitOpenTurnPrefixBytes(fullWithMerged, curByte);
    std::string tail = (curByte < fullWithMerged.size()) ? trimAscii(fullWithMerged.substr(curByte)) : std::string{};
    if (!tail.empty() && !openTurnCommittedSpans_.empty()) openTurnCommittedSpans_.back().nextHeadHint = tail;
    return tail;
}

} // namespace hoverdict
