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
            s.sourceFinalized = true;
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
        const bool transSettled = !seg.streaming || (seg.sourceFinalized && !isOpenTurnUnfinalizedSegment(seg.id));
        if (includeTranslations && transSettled && !seg.translation.empty() && !seg.sameLanguage) {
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
        const bool transSettled = !seg.streaming || (seg.sourceFinalized && !isOpenTurnUnfinalizedSegment(seg.id));
        if (!transSettled || seg.sameLanguage || seg.original.empty() || seg.translation.empty()) continue;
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
    if (outPrependedLead) outPrependedLead->clear();
    if (outPrependedAnchorSegId) *outPrependedAnchorSegId = 0;
    if (outMatchedSpanIdx) *outMatchedSpanIdx = 0;
    if (openTurnCommittedSpans_.empty()) return sliceOpenTurnUncommitted(fullWithMerged);
    auto advanceOverClosingPunct = [&](size_t pos) -> size_t {
        if (pos > 0 && pos + 1u < fullWithMerged.size() &&
            fullWithMerged[pos - 1] >= '0' && fullWithMerged[pos - 1] <= '9' &&
            fullWithMerged[pos] == '.' &&
            fullWithMerged[pos + 1u] >= '0' && fullWithMerged[pos + 1u] <= '9') {
            return pos;
        }
        while (pos < fullWithMerged.size()) {
            size_t next = pos;
            const uint32_t cp = decodeUtf8Codepoint(fullWithMerged, next);
            if (cp == '.' || cp == ',' || cp == '?' || cp == '!' || cp == ';' || cp == ':' ||
                cp == 0x3002u || cp == 0xFF0Cu || cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x3001u || cp == 0xFF1Bu) {
                pos = next;
            } else {
                break;
            }
        }
        return pos;
    };
    auto absorbClosingPunctIntoSpan = [&](size_t spanIdx, size_t pos) -> size_t {
        const size_t endPos = advanceOverClosingPunct(pos);
        if (endPos > pos && spanIdx < openTurnCommittedSpans_.size()) {
            const std::string extra = fullWithMerged.substr(pos, endPos - pos);
            auto& sp = openTurnCommittedSpans_[spanIdx];
            sp.asrSlice += extra;
            if (CaptionSegment* cSeg = findById(sp.segId)) {
                if (cSeg->original.size() < extra.size() ||
                    cSeg->original.compare(cSeg->original.size() - extra.size(), extra.size(), extra) != 0) {
                    cSeg->original += extra;
                    cSeg->updatedAtMs = nowMs;
                    inoutChanged = true;
                }
            }
        }
        return endPos;
    };
    size_t cut = openTurnCommittedPrefix_.size();
    if (cut > 0 && fullWithMerged.size() >= cut &&
        fullWithMerged.compare(0, cut, openTurnCommittedPrefix_) == 0 &&
        isCleanCommittedPrefixCutBoundary(fullWithMerged, cut)) {
        const size_t extCut = absorbClosingPunctIntoSpan(openTurnCommittedSpans_.size() - 1u, cut);
        if (extCut > cut) {
            commitOpenTurnPrefixBytes(fullWithMerged, extCut);
            cut = extCut;
        }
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
        if (spanStartCps == static_cast<size_t>(-1) && !spk.tailAnchor.empty()) {
            const size_t ancCps = countUtf8Codepoints(spk.tailAnchor);
            if (ancCps >= 6u) {
                size_t tHit = fullNorm.find(spk.tailAnchor);
                size_t matchedLen = spk.tailAnchor.size();
                if (tHit == std::string::npos && ancCps > 6u) {
                    size_t skipB = 0, skipC = 0;
                    while (skipB < spk.tailAnchor.size() && skipC + 6u < ancCps) {
                        decodeUtf8Codepoint(spk.tailAnchor, skipB);
                        ++skipC;
                    }
                    const std::string shortAnc = spk.tailAnchor.substr(skipB);
                    tHit = fullNorm.find(shortAnc);
                    matchedLen = shortAnc.size();
                }
                if (tHit != std::string::npos) {
                    const size_t endCps = countUtf8Codepoints(fullNorm.substr(0, tHit + matchedLen));
                    spanStartCps = (endCps > spk.normCps + 3u) ? (endCps - spk.normCps) : 0u;
                }
            }
        }
        if (spanStartCps != static_cast<size_t>(-1)) {
            startSpanIdx = k;
            if (outMatchedSpanIdx) *outMatchedSpanIdx = k;
            if (spanStartCps >= 6u) {
                curByte = findUncommittedTurnTailByteOffset(fullWithMerged, spanStartCps);
                if (outPrependedLead && curByte > 0) *outPrependedLead = trimAscii(fullWithMerged.substr(0, curByte));
                if (outPrependedAnchorSegId) *outPrependedAnchorSegId = spk.segId;
            } else if (startSpanIdx > 0 && spanStartCps > 0) {
                curByte = findUncommittedTurnTailByteOffset(fullWithMerged, spanStartCps);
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
            curByte = absorbClosingPunctIntoSpan(j, curByte + sp.asrSlice.size());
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
            const bool textMutated = (cSeg && cSeg->original != newSlice);
            if (textMutated) {
                cSeg->original = newSlice;
                cSeg->sourceUpdatedAtMs = nowMs;
                cSeg->updatedAtMs = nowMs;
                inoutChanged = true;
            }
            sp.asrSlice = newSlice;
            sp.asrNormKey = newNorm;
            sp.normCps = newNormCps;
            sp.tailAnchor = buildCommittedTurnAnchor({ { newSlice, {} } });
            if (textMutated && !cSeg->sameLanguage && cSeg->translation.empty()) {
                cSeg->streaming = true;
                outActions.push_back(RealtimeSegmentAction{
                    sp.segId, newSlice, {}, {}, /*isFinal=*/true, false, false, /*suppressMergePrev=*/true
                });
            }
        }
        if (!unrelated || (!wouldSwallowLiveTail && j + 1u < openTurnCommittedSpans_.size() && relCut > 0)) {
            curByte = std::min(fullWithMerged.size(), curByte + relCut);
        }
    }

    commitOpenTurnPrefixBytes(fullWithMerged, curByte);
    std::string tail = (curByte < fullWithMerged.size()) ? trimAscii(fullWithMerged.substr(curByte)) : std::string{};
    if (!tail.empty() && !openTurnCommittedSpans_.empty()) openTurnCommittedSpans_.back().nextHeadHint = tail;
    return tail;
}

namespace {

std::string joinTransCaptionParts(const std::string& a, const std::string& b) {
    const std::string ta = trimAscii(a), tb = trimAscii(b);
    if (ta.empty()) return tb;
    if (tb.empty()) return ta;
    const bool splitDecimal = (ta.back() >= '0' && ta.back() <= '9') &&
                              tb.size() >= 2u && tb[0] == '.' && tb[1] >= '0' && tb[1] <= '9';
    size_t ia = 0;
    uint32_t lastA = 0;
    while (ia < ta.size()) lastA = decodeUtf8Codepoint(ta, ia);
    size_t ib = 0;
    const uint32_t firstB = decodeUtf8Codepoint(tb, ib);
    auto isCjkOrFw = [](uint32_t cp) {
        return isUnspacedScriptCp(cp) || cp == 0x30FCu ||
               (cp >= 0x3000u && cp <= 0x303Fu) || (cp >= 0xFF01u && cp <= 0xFF65u);
    };
    const bool cjkBoundary = isUnspacedCjkUtf8(tb) || (isCjkOrFw(lastA) && isCjkOrFw(firstB));
    return (splitDecimal || cjkBoundary) ? (ta + tb) : (ta + " " + tb);
}

std::string smoothPrefixForMergeJoin(std::string prefix) {
    prefix = trimAscii(prefix);
    if (!prefix.empty() && prefix.back() == '.' && (prefix.size() < 2 || prefix[prefix.size() - 2] != '.')) {
        prefix.pop_back();
        return trimAscii(prefix);
    }
    if (prefix.size() >= 3 && prefix.compare(prefix.size() - 3, 3, "\xE3\x80\x82") == 0) {
        prefix.erase(prefix.size() - 3);
        return trimAscii(prefix);
    }
    return prefix;
}

std::string joinTransHeldLines(const std::vector<CaptionCommittedLine>& lines, const std::string& tailT) {
    std::string acc;
    for (const auto& ln : lines) acc = joinTransCaptionParts(acc, ln.trans);
    return joinTransCaptionParts(acc, tailT);
}

CaptionSegment makeMergedSplitRow(uint64_t id, const std::string& orig, const std::string& trans,
                                  bool sameLang, bool streaming, bool splitTail, uint64_t nowMs,
                                  uint64_t transRev) {
    CaptionSegment s;
    s.id = id;
    s.original = orig;
    s.translation = trans;
    s.sameLanguage = sameLang;
    s.streaming = streaming;
    s.sourceFinalized = !streaming;
    s.splitTail = splitTail;
    s.transRevision = transRev;
    s.createdAtMs = s.sourceUpdatedAtMs = s.updatedAtMs = nowMs;
    return s;
}

} // namespace

bool CaptionReconciler::applyModelMergePrevAndLive(
    uint64_t segId, uint64_t prevSegId, const std::string& expectedPrevOrig, const std::string& sentSpeechOrig,
    const std::vector<CaptionCommittedLine>& mergedAndCommitted, const std::string& liveTrans,
    bool liveSameLang, bool isFinalJob, uint64_t nowMs, uint64_t& outNewLiveSegId,
    std::string& outNewLiveOrig, bool& outFoldedIntoPrev, std::string* outRejectReason,
    uint64_t splitRevision) {
    auto reject = [&](const char* why) -> bool { if (outRejectReason) *outRejectReason = why; return false; };
    outNewLiveSegId = 0;
    outNewLiveOrig.clear();
    outFoldedIntoPrev = false;
    if (segId == 0 || prevSegId == 0 || mergedAndCommitted.empty()) return reject("empty");

    auto segIt = std::find_if(segments_.begin(), segments_.end(),
                              [segId](const CaptionSegment& s) { return s.id == segId; });
    if (segIt == segments_.end() || segIt == segments_.begin()) return reject("seg_missing");
    if (splitRevision != 0 && segIt->transRevision != 0 && splitRevision < segIt->transRevision) {
        return reject("stale_revision");
    }
    auto prevIt = std::prev(segIt);
    if (prevIt->id != prevSegId) return reject("prev_id_changed");
    if (splitRevision != 0 && prevIt->transRevision != 0 && splitRevision < prevIt->transRevision) {
        return reject("stale_prev_revision");
    }

    const bool isAtomicLiveOpenSlot =
        openTurnAtomic_ && openTurnSegIds_.size() == 1u && openTurnSegIds_[0] == segId &&
        (openTurnSegFinalized_.empty() || !openTurnSegFinalized_[0]);
    if (!isFinalJob && !isAtomicLiveOpenSlot) return reject("not_open_slot");

    const std::string normPrev = normalizeCaptionCompareKey(prevIt->original);
    if (normPrev.empty() || normPrev != normalizeCaptionCompareKey(expectedPrevOrig)) return reject("prev_orig_changed");

    const std::string normL0 = normalizeCaptionCompareKey(mergedAndCommitted[0].orig);
    if (!doesLineCoverPrevPrefix(prevIt->original, mergedAndCommitted[0].orig) ||
        !((normL0.size() > normPrev.size()) || (mergedAndCommitted.size() >= 2u))) {
        return reject("l0_missing_prev");
    }

    const size_t prevTransCps = countUtf8Codepoints(normalizeCaptionCompareKey(prevIt->translation));
    const size_t newTransCps = countUtf8Codepoints(normalizeCaptionCompareKey(mergedAndCommitted[0].trans));
    if (prevTransCps >= 16u && newTransCps > 0 && newTransCps * 2u < prevTransCps) return reject("tail_only_trans");

    const std::string curSpeechRaw = isAtomicLiveOpenSlot ? openTurnRawText_ : segIt->original;
    const std::string smoothPrev = smoothPrefixForMergeJoin(expectedPrevOrig);
    const std::string combinedRaw = joinTransCaptionParts(smoothPrev, curSpeechRaw);
    const std::string sentCombined = joinTransCaptionParts(smoothPrev, sentSpeechOrig);
    if (!areCommittedLinesGroundedInSource(sentCombined, mergedAndCommitted)) return reject("ungrounded");

    openTurnHeldSplit_.clear();
    openTurnHeldLiveTrans_.clear();
    openTurnHeldLiveSameLang_ = false;
    if (!isFinalJob && isAtomicLiveOpenSlot && !openTurnMergedFromPrev_) {
        openTurnMergedPrevId_ = prevIt->id;
        openTurnMergedOrig_ = prevIt->original;
        openTurnMergedPrevTrans_ = prevIt->translation;
    }
    auto eraseOpenSlotId = [&](uint64_t id) {
        for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
            if (openTurnSegIds_[i] == id) {
                openTurnSegIds_.erase(openTurnSegIds_.begin() + static_cast<std::ptrdiff_t>(i));
                if (i < openTurnSegFinalized_.size()) {
                    openTurnSegFinalized_.erase(openTurnSegFinalized_.begin() + static_cast<std::ptrdiff_t>(i));
                }
                break;
            }
        }
    };

    const std::vector<CaptionCommittedLine> onlyL0{ mergedAndCommitted[0] };
    const std::string l0Anchor = buildCommittedTurnAnchor(onlyL0);
    const std::string sentAfterL0 = sliceUncommittedTurnTail(
        sentCombined, advanceCommittedTurnCursor(sentCombined, 0, onlyL0), l0Anchor);
    if (mergedAndCommitted.size() == 1u && liveTrans.empty() && !liveSameLang && !hasCaptionSpokenToken(sentAfterL0)) {
        const std::string liveAfterL0 = sliceUncommittedTurnTail(
            combinedRaw, advanceCommittedTurnCursor(combinedRaw, 0, onlyL0), l0Anchor);
        prevIt->original = (!isFinalJob && isAtomicLiveOpenSlot && hasCaptionSpokenToken(liveAfterL0))
            ? joinTransCaptionParts(smoothPrefixForMergeJoin(mergedAndCommitted[0].orig), liveAfterL0)
            : mergedAndCommitted[0].orig;
        prevIt->translation = mergedAndCommitted[0].trans;
        prevIt->sameLanguage = mergedAndCommitted[0].trans.empty();
        prevIt->streaming = (!isFinalJob && isAtomicLiveOpenSlot);
        prevIt->sourceFinalized = !prevIt->streaming;
        prevIt->mergedFromPrev = true;
        if (splitRevision > prevIt->transRevision) prevIt->transRevision = splitRevision;
        prevIt->sourceUpdatedAtMs = nowMs;
        prevIt->updatedAtMs = nowMs;
        segments_.erase(segIt);
        outFoldedIntoPrev = true;
        if (isAtomicLiveOpenSlot) {
            if (isFinalJob) {
                resetOpenTurnState();
            } else {
                openTurnMergedPrefix_ = smoothPrev;
                openTurnMergedFromPrev_ = true;
                openTurnSegIds_[0] = prevIt->id;
                outNewLiveSegId = prevIt->id;
                outNewLiveOrig = prevIt->original;
            }
        } else {
            eraseOpenSlotId(segId);
        }
        trimToLimit();
        lastActivityMs_ = nowMs;
        return true;
    }

    std::vector<CaptionCommittedLine> effCommitted = mergedAndCommitted;
    std::string effLiveTrans = liveTrans;
    bool effLiveSameLang = liveSameLang;
    if (!isFinalJob && isAtomicLiveOpenSlot && effCommitted.size() >= 2u) {
        const std::string fullProbeTail = sliceUncommittedTurnTail(
            combinedRaw, advanceCommittedTurnCursor(combinedRaw, 0, effCommitted), buildCommittedTurnAnchor(effCommitted));
        const std::vector<CaptionCommittedLine> afterL0(effCommitted.begin() + 1, effCommitted.end());
        const size_t confAfter = countConfirmedLeadingLines(openTurnPrevRawText_, afterL0, fullProbeTail);
        if (1u + confAfter < effCommitted.size()) {
            const std::vector<CaptionCommittedLine> unconf(effCommitted.begin() + static_cast<std::ptrdiff_t>(1u + confAfter),
                                                           effCommitted.end());
            effLiveTrans = joinTransHeldLines(unconf, effLiveSameLang ? std::string{} : effLiveTrans);
            effLiveSameLang = effLiveTrans.empty() && effLiveSameLang;
            effCommitted.resize(1u + confAfter);
        }
        while (effCommitted.size() >= 2u) {
            const std::string pTail = sliceUncommittedTurnTail(
                combinedRaw, advanceCommittedTurnCursor(combinedRaw, 0, effCommitted), buildCommittedTurnAnchor(effCommitted));
            if (hasCaptionSpokenToken(pTail)) break;
            effLiveTrans = joinTransCaptionParts(effCommitted.back().trans, effLiveSameLang ? std::string{} : effLiveTrans);
            effLiveSameLang = effLiveTrans.empty();
            effCommitted.pop_back();
        }
    }

    prevIt->original = effCommitted[0].orig;
    prevIt->translation = effCommitted[0].trans;
    prevIt->sameLanguage = effCommitted[0].trans.empty();
    prevIt->streaming = false;
    prevIt->sourceFinalized = true;
    prevIt->mergedFromPrev = true;
    if (splitRevision > prevIt->transRevision) prevIt->transRevision = splitRevision;
    prevIt->sourceUpdatedAtMs = nowMs;
    prevIt->updatedAtMs = nowMs;

    const size_t cutByte = findUncommittedTurnTailByteOffset(
        combinedRaw, advanceCommittedTurnCursor(combinedRaw, 0, effCommitted), buildCommittedTurnAnchor(effCommitted));
    const std::string remTail = (cutByte < combinedRaw.size()) ? trimAscii(combinedRaw.substr(cutByte)) : std::string{};

    if (effCommitted.size() == 1u) {
        if (hasCaptionSpokenToken(remTail)) {
            segIt->original = remTail;
            segIt->translation = effLiveSameLang ? std::string{} : effLiveTrans;
            segIt->sameLanguage = effLiveSameLang;
            segIt->streaming = (!isFinalJob && isAtomicLiveOpenSlot);
            segIt->sourceFinalized = !segIt->streaming;
            segIt->splitTail = true;
            if (splitRevision > segIt->transRevision) segIt->transRevision = splitRevision;
            segIt->sourceUpdatedAtMs = nowMs;
            segIt->updatedAtMs = nowMs;
            if (isFinalJob && effLiveTrans.empty() && !effLiveSameLang) { outNewLiveSegId = segIt->id; outNewLiveOrig = remTail; }
            if (isAtomicLiveOpenSlot && isFinalJob) {
                resetOpenTurnState();
            } else if (isAtomicLiveOpenSlot) {
                openTurnMergedPrefix_ = smoothPrev;
                openTurnMergedFromPrev_ = true;
                openTurnCommittedSegIds_.push_back(prevIt->id);
                commitOpenTurnPrefixBytes(combinedRaw, appendCommittedRowSpans(combinedRaw, 0, { prevIt->id }, effCommitted));
                outNewLiveSegId = segIt->id;
                outNewLiveOrig = remTail;
            }
        } else {
            segments_.erase(segIt);
            outFoldedIntoPrev = true;
            if (isAtomicLiveOpenSlot && isFinalJob) {
                resetOpenTurnState();
            } else if (isAtomicLiveOpenSlot) {
                prevIt->streaming = openTurnMergedFromPrev_ = true;
                prevIt->sourceFinalized = false;
                openTurnMergedPrefix_ = smoothPrev;
                openTurnSegIds_[0] = outNewLiveSegId = prevIt->id;
                outNewLiveOrig = prevIt->original;
            } else {
                eraseOpenSlotId(segId);
            }
        }
    } else {
        markSegmentAsSplit(segId);
        const uint64_t frozenSeg1Id = segIt->id;
        segIt->original = effCommitted[1].orig;
        segIt->translation = effCommitted[1].trans;
        segIt->sameLanguage = effCommitted[1].trans.empty();
        segIt->streaming = false;
        segIt->sourceFinalized = true;
        if (splitRevision > segIt->transRevision) segIt->transRevision = splitRevision;
        segIt->sourceUpdatedAtMs = nowMs;
        segIt->updatedAtMs = nowMs;
        std::vector<uint64_t> committedIds{ prevIt->id, frozenSeg1Id };
        std::vector<CaptionCommittedLine> committedRows{ effCommitted[0], effCommitted[1] };
        if (!isFinalJob && isAtomicLiveOpenSlot) {
            openTurnCommittedSegIds_.push_back(prevIt->id);
            openTurnCommittedSegIds_.push_back(frozenSeg1Id);
        }
        auto insertPos = std::next(segIt);
        for (size_t k = 2; k < effCommitted.size(); ++k) {
            if (!hasCaptionSpokenToken(effCommitted[k].orig)) continue;
            CaptionSegment frozen = makeMergedSplitRow(
                nextId_++, effCommitted[k].orig, effCommitted[k].trans, effCommitted[k].trans.empty(), false, true, nowMs, splitRevision);
            recordSplitChildOrigin(frozen.id, segId);
            committedIds.push_back(frozen.id);
            committedRows.push_back(effCommitted[k]);
            if (!isFinalJob && isAtomicLiveOpenSlot) openTurnCommittedSegIds_.push_back(frozen.id);
            insertPos = std::next(segments_.insert(insertPos, std::move(frozen)));
        }
        const std::string tailTrans = effLiveSameLang ? std::string{} : effLiveTrans;
        if (isAtomicLiveOpenSlot && !isFinalJob) {
            openTurnMergedPrefix_ = smoothPrev;
            openTurnMergedFromPrev_ = true;
            const size_t spanCut = appendCommittedRowSpans(combinedRaw, 0, committedIds, committedRows);
            commitOpenTurnPrefixBytes(combinedRaw, spanCut);
            openTurnSegIds_.clear();
            openTurnSegFinalized_.clear();
            const std::string spanTail = (spanCut < combinedRaw.size()) ? trimAscii(combinedRaw.substr(spanCut)) : std::string{};
            if (hasCaptionSpokenToken(spanTail)) {
                CaptionSegment liveSeg = makeMergedSplitRow(nextId_++, spanTail, tailTrans, effLiveSameLang, true, true, nowMs, splitRevision);
                recordSplitChildOrigin(liveSeg.id, segId);
                outNewLiveSegId = liveSeg.id;
                outNewLiveOrig = spanTail;
                segments_.insert(insertPos, std::move(liveSeg));
                openTurnSegIds_.push_back(outNewLiveSegId);
                openTurnSegFinalized_.push_back(false);
            }
        } else if (isFinalJob) {
            if (hasCaptionSpokenToken(remTail)) {
                CaptionSegment tailSeg = makeMergedSplitRow(nextId_++, remTail, tailTrans, effLiveSameLang, false, true, nowMs, splitRevision);
                recordSplitChildOrigin(tailSeg.id, segId);
                if (effLiveTrans.empty() && !effLiveSameLang) { outNewLiveSegId = tailSeg.id; outNewLiveOrig = remTail; }
                segments_.insert(insertPos, std::move(tailSeg));
            }
            if (isAtomicLiveOpenSlot) resetOpenTurnState();
        }
    }

    trimToLimit();
    lastActivityMs_ = nowMs;
    return true;
}

} // namespace hoverdict
