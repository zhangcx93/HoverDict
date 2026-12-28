#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

bool hasTerminalSentenceCloser(std::string s) {
    s = trimAscii(s);
    while (!s.empty()) {
        if (s.back() == '"' || s.back() == '\'' || s.back() == ')' || s.back() == ']') { s.pop_back(); continue; }
        bool popped = false;
        for (const char* q : { "\xE2\x80\x9D", "\xE2\x80\x99", "\xE3\x80\x8D", "\xE3\x80\x8F", "\xEF\xBC\x89", "\xE3\x80\x91", "\xE3\x80\x8B" }) {
            const size_t n = std::strlen(q);
            if (s.size() >= n && s.compare(s.size() - n, n, q) == 0) { s.erase(s.size() - n); popped = true; break; }
        }
        if (!popped) break;
    }
    if (s.empty()) return false;
    if (s.back() == '.' || s.back() == '?' || s.back() == '!') return true;
    for (const char* p : { "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81", "\xE2\x80\xA6", "\xD8\x9F", "\xDB\x94", "\xE0\xA5\xA4" }) {
        const size_t n = std::strlen(p);
        if (s.size() >= n && s.compare(s.size() - n, n, p) == 0) return true;
    }
    return false;
}

std::string joinCaptionParts(const std::string& a, const std::string& b) {
    const std::string ta = trimAscii(a), tb = trimAscii(b);
    if (ta.empty()) return tb;
    if (tb.empty()) return ta;
    const bool splitDecimal = (ta.back() >= '0' && ta.back() <= '9') &&
                              tb.size() >= 2u && tb[0] == '.' && tb[1] >= '0' && tb[1] <= '9';
    return (splitDecimal || isUnspacedCjkUtf8(tb)) ? (ta + tb) : (ta + " " + tb);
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

std::string joinHeldTranslations(const std::vector<CaptionCommittedLine>& lines, const std::string& tailT) {
    std::string acc;
    for (const auto& ln : lines) acc = joinCaptionParts(acc, ln.trans);
    return joinCaptionParts(acc, tailT);
}

CaptionSegment makeSplitRow(uint64_t id, const std::string& orig, const std::string& trans,
                            bool sameLang, bool streaming, bool splitTail, uint64_t nowMs) {
    CaptionSegment s;
    s.id = id;
    s.original = orig;
    s.translation = trans;
    s.sameLanguage = sameLang;
    s.streaming = streaming;
    s.splitTail = splitTail;
    s.createdAtMs = s.updatedAtMs = nowMs;
    return s;
}

} // namespace

bool CaptionReconciler::applyTurnUpdate(const CaptionTurnUpdate& update, uint64_t nowMs, bool expectTranslation,
                                        std::vector<RealtimeSegmentAction>& outActions, const std::string& /*glossary*/,
                                        bool confirmedSameLanguage) {
    outActions.clear();
    bool changed = false;
    if (update.turnId != 0 && openTurnId_ != 0 && update.turnId != openTurnId_) {
        auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
        for (auto& act : sealed) outActions.push_back(std::move(act));
        if (!sealed.empty()) changed = true;
    }
    if (update.retractOpenTurn) {
        if (openTurnId_ != 0 && rollbackOpenTurn(false, nowMs, !update.hasNativeTranslation, outActions)) changed = true;
        else if (openTurnId_ != 0) resetOpenTurnState();
        if (changed) lastActivityMs_ = nowMs;
        return changed;
    }

    if (update.turnId != 0 && update.turnId != lastObservedTurnId_) {
        lastObservedTurnId_ = update.turnId;
        lastObservedTurnStartMs_ = nowMs;
    }
    std::string cleanFull = sanitizeCaptionTranscript(update.fullText, !update.isFinal, false, true);
    std::string cleanStable = sanitizeCaptionTranscript(update.stablePrefix, false, false, true);
    const bool hadNonEmptyInput = !cleanFull.empty();

    // Strip delayed server prefix or adjacent-turn acoustic boundary tail echo.
    if (update.atomicTurnRow && !cleanFull.empty() && openTurnCommittedNormCps_ == 0 && !segments_.empty()) {
        size_t prevEndIdx = segments_.size();
        if (!openTurnSegIds_.empty()) {
            for (size_t i = segments_.size(); i > 0; --i) {
                if (segments_[i - 1].id == openTurnSegIds_.front()) { prevEndIdx = i - 1; break; }
            }
        }
        if (prevEndIdx > 0) {
            const CaptionSegment& lastPrev = segments_[prevEndIdx - 1];
            const std::string nCur = normalizeCaptionCompareKey(cleanFull);
            const uint64_t turnStartTs = (update.turnId != 0 && update.turnId == lastObservedTurnId_ && lastObservedTurnStartMs_ > 0)
                ? lastObservedTurnStartMs_ : nowMs;
            std::string accNorm;
            size_t bestPrefixBytes = 0;
            uint64_t refTs = turnStartTs;
            for (size_t k = 0; k < 3u && prevEndIdx > k; ++k) {
                const CaptionSegment& candSeg = segments_[prevEndIdx - 1u - k];
                if (isOpenTurnSegment(candSeg.id) || candSeg.original.empty()) break;
                if (refTs > 0 && candSeg.updatedAtMs > 0 &&
                    (refTs < candSeg.updatedAtMs || (refTs - candSeg.updatedAtMs) > 4000ULL)) break;
                if (candSeg.updatedAtMs > 0) refTs = candSeg.updatedAtMs;
                const std::string nSeg = normalizeCaptionCompareKey(candSeg.original);
                if (nSeg.empty()) break;
                accNorm = nSeg + accNorm;
                if (accNorm.size() >= 12u && nCur.size() > accNorm.size() && nCur.compare(0, accNorm.size(), accNorm) == 0) {
                    bestPrefixBytes = accNorm.size();
                }
            }
            if (bestPrefixBytes > 0) {
                const std::string stripped = sliceUncommittedTurnTail(
                    cleanFull, countUtf8Codepoints(nCur.substr(0, bestPrefixBytes)),
                    buildCommittedTurnAnchor({ { lastPrev.original, {} } }));
                if (!stripped.empty()) cleanFull = stripped;
            } else if (!isOpenTurnSegment(lastPrev.id) &&
                       (turnStartTs == 0 || lastPrev.updatedAtMs == 0 ||
                        (turnStartTs >= lastPrev.updatedAtMs && (turnStartTs - lastPrev.updatedAtMs) <= 2500ULL))) {
                cleanFull = stripAdjacentTurnBoundaryEcho(
                    lastPrev.original, hasTerminalSentenceCloser(lastPrev.original), cleanFull);
            }
        }
    }

    if (cleanFull.empty()) {
        if (openTurnMergedFromPrev_ && !openTurnMergedPrefix_.empty() && !openTurnSegIds_.empty()) {
            while (openTurnSegIds_.size() > 1u) { discardSegment(openTurnSegIds_.back()); changed = true; }
            if (CaptionSegment* s0 = findById(openTurnSegIds_[0])) {
                if (s0->original != openTurnMergedPrefix_ || (update.isFinal && s0->streaming)) {
                    s0->original = openTurnMergedPrefix_;
                    if (update.isFinal) s0->streaming = false;
                    s0->updatedAtMs = nowMs;
                    changed = true;
                }
            }
            if (update.isFinal) resetOpenTurnState();
            return changed;
        }
        if (hadNonEmptyInput && openTurnId_ != 0) {
            if (update.isFinal) {
                if (rollbackOpenTurn(false, nowMs, !update.hasNativeTranslation, outActions)) changed = true;
                else resetOpenTurnState();
                if (changed) lastActivityMs_ = nowMs;
            }
            return changed;
        }
        if (update.isFinal) {
            auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
            for (auto& act : sealed) outActions.push_back(std::move(act));
            if (!sealed.empty()) changed = true;
        }
        return changed;
    }

    if (openTurnId_ == 0) {
        openTurnId_ = (update.turnId != 0) ? update.turnId : ++syntheticTurnSeq_;
        if (confirmedSameLanguage && !update.hasNativeTranslation && update.atomicTurnRow &&
            openTurnSegIds_.empty() && openTurnCommittedNormCps_ == 0 && !segments_.empty()) {
            const CaptionSegment& prev = segments_.back();
            if (!prev.streaming && prev.sameLanguage && prev.translation.empty() &&
                hasCaptionSpokenToken(prev.original) && !hasTerminalSentenceCloser(prev.original) &&
                normalizeCaptionCompareKey(prev.original) != normalizeCaptionCompareKey(cleanFull) &&
                nowMs > 0 && prev.updatedAtMs > 0 && nowMs >= prev.updatedAtMs && (nowMs - prev.updatedAtMs) <= 2000ULL) {
                const bool cjk = isUnspacedCjkUtf8(prev.original) || isUnspacedCjkUtf8(cleanFull);
                const bool splitNumber = !prev.original.empty() && prev.original.back() >= '0' && prev.original.back() <= '9' &&
                                         cleanFull.size() >= 2u && cleanFull[0] == '.' && cleanFull[1] >= '0' && cleanFull[1] <= '9';
                if (splitNumber || countUtf8Codepoints(normalizeCaptionCompareKey(prev.original)) <= (cjk ? 56u : 120u)) {
                    const auto preview = splitCaptionSentences(joinCaptionParts(prev.original, cleanFull));
                    if (!preview.empty() &&
                        countUtf8Codepoints(normalizeCaptionCompareKey(preview.front())) <= (cjk ? 80u : 180u)) {
                        openTurnMergedPrevId_ = prev.id;
                        openTurnMergedOrig_ = openTurnMergedPrefix_ = prev.original;
                        openTurnMergedPrevTrans_ = prev.translation;
                        openTurnMergedFromPrev_ = true;
                        openTurnSegIds_.push_back(prev.id);
                        openTurnSegFinalized_.push_back(false);
                    }
                }
            }
        }
    } else if (openTurnMergedFromPrev_ && !confirmedSameLanguage && expectTranslation &&
               openTurnCommittedNormCps_ == 0 && openTurnMergedPrevTrans_.empty() &&
               openTurnSegIds_.size() == 1u && openTurnSegIds_[0] == openTurnMergedPrevId_) {
        if (CaptionSegment* prevSeg = findById(openTurnMergedPrevId_)) {
            prevSeg->original = openTurnMergedOrig_;
            prevSeg->translation.clear();
            prevSeg->sameLanguage = true;
            prevSeg->streaming = false;
            prevSeg->updatedAtMs = nowMs;
            changed = true;
        }
        openTurnMergedFromPrev_ = false;
        openTurnMergedPrevId_ = 0;
        openTurnMergedOrig_.clear();
        openTurnMergedPrefix_.clear();
        openTurnSegIds_.clear();
        openTurnSegFinalized_.clear();
    }
    openTurnHasNativeTranslation_ = update.hasNativeTranslation;
    openTurnAtomic_ = update.atomicTurnRow && !update.hasNativeTranslation;

    bool autoReleasedHeldSplit = false;
    std::vector<std::string> wantRows;
    if (update.hasNativeTranslation) {
        wantRows.push_back(cleanFull);
    } else if (update.atomicTurnRow) {
        // Never collapse already-committed split rows on revised interims or FINAL: only seal & open a new
        // synthetic turn when a non-final server frame silently resets to a much-shorter unrelated utterance.
        if (!update.isFinal && openTurnCommittedNormCps_ > 0) {
            const std::string fullProbe = openTurnMergedPrefix_.empty()
                ? cleanFull : joinCaptionParts(openTurnMergedPrefix_, cleanFull);
            const std::string probeNorm = normalizeCaptionCompareKey(fullProbe);
            const bool anchorMissing = openTurnCommittedAnchor_.empty() ||
                                       (probeNorm.find(openTurnCommittedAnchor_) == std::string::npos);
            const size_t shortSlack = std::max<size_t>(12u, openTurnCommittedNormCps_ / 5u);
            if (anchorMissing && isUnrelatedTurnRewrite(openTurnRawText_, cleanFull) &&
                countUtf8Codepoints(probeNorm) + shortSlack < openTurnCommittedNormCps_) {
                auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
                for (auto& act : sealed) outActions.push_back(std::move(act));
                if (!sealed.empty()) changed = true;
                openTurnId_ = ++syntheticTurnSeq_;
                openTurnAtomic_ = true;
            }
        }

        auto withMerged = [&](const std::string& raw) -> std::string {
            if (openTurnMergedPrefix_.empty()) return raw;
            const std::string nPre = normalizeCaptionCompareKey(openTurnMergedPrefix_);
            const std::string nRaw = normalizeCaptionCompareKey(raw);
            if (!nPre.empty() && nRaw.size() >= nPre.size() && nRaw.compare(0, nPre.size(), nPre) == 0) return raw;
            return joinCaptionParts(openTurnMergedPrefix_, raw);
        };
        if (update.isFinal && openTurnCommittedNormCps_ > 0 &&
            countUtf8Codepoints(normalizeCaptionCompareKey(withMerged(cleanFull))) + 6u < openTurnCommittedNormCps_) {
            std::string ignLead;
            reconcileCommittedTurnRows(withMerged(cleanFull), true, nowMs, changed, outActions, &ignLead);
            auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
            for (auto& act : sealed) outActions.push_back(std::move(act));
            if (!sealed.empty()) changed = true;
            if (changed) lastActivityMs_ = nowMs;
            return changed;
        }

        if (update.isFinal) openTurnPrevRawText_ = cleanFull;
        else if (!openTurnRawText_.empty() && openTurnRawText_ != cleanFull) openTurnPrevRawText_ = openTurnRawText_;
        else if (update.speakerPaused && openTurnRawText_ == cleanFull && !cleanFull.empty()) openTurnPrevRawText_ = openTurnRawText_;
        openTurnRawText_ = cleanFull;

        if (releasePendingHeldSplit(nowMs, outActions)) {
            autoReleasedHeldSplit = changed = true;
        }

        const std::string fullWithMerged = withMerged(openTurnRawText_);
        std::string prependedLead;
        uint64_t prependedAnchorSegId = 0;
        size_t matchedSpanIdx = 0;
        std::string tailText = reconcileCommittedTurnRows(
            fullWithMerged, update.isFinal, nowMs, changed, outActions,
            update.isFinal ? &prependedLead : nullptr,
            update.isFinal ? &prependedAnchorSegId : nullptr,
            update.isFinal ? &matchedSpanIdx : nullptr);
        if (update.isFinal && hasCaptionSpokenToken(prependedLead) && !openTurnCommittedSpans_.empty()) {
            std::vector<uint64_t> supersededSpanIds;
            for (size_t m = 0; m < matchedSpanIdx && m < openTurnCommittedSpans_.size(); ++m) {
                if (!isUnrelatedTurnRewrite(openTurnCommittedSpans_[m].asrSlice, prependedLead)) {
                    supersededSpanIds.push_back(openTurnCommittedSpans_[m].segId);
                }
            }
            const uint64_t anchorId = (prependedAnchorSegId != 0)
                ? prependedAnchorSegId : openTurnCommittedSpans_.front().segId;
            auto anchorIt = std::find_if(segments_.begin(), segments_.end(),
                                         [anchorId](const CaptionSegment& s) { return s.id == anchorId; });
            if (anchorIt != segments_.end()) {
                bool coveredByPrevRows = false;
                std::string prevAcc;
                auto pIt = anchorIt;
                for (size_t k = 0; k < 8u && pIt != segments_.begin(); ++k) {
                    --pIt;
                    if (std::find(supersededSpanIds.begin(), supersededSpanIds.end(), pIt->id) != supersededSpanIds.end()) {
                        continue;
                    }
                    if (pIt->original.empty()) break;
                    if (anchorIt->createdAtMs > 0 && pIt->updatedAtMs > 0 &&
                        anchorIt->createdAtMs > pIt->updatedAtMs + 25000ULL) break;
                    if (!isUnrelatedTurnRewrite(pIt->original, prependedLead) &&
                        !isUnrelatedTurnRewrite(prependedLead, pIt->original)) {
                        coveredByPrevRows = true;
                        break;
                    }
                    prevAcc = prevAcc.empty() ? pIt->original : joinCaptionParts(pIt->original, prevAcc);
                    if (!isUnrelatedTurnRewrite(prevAcc, prependedLead) &&
                        !isUnrelatedTurnRewrite(prependedLead, prevAcc)) {
                        coveredByPrevRows = true;
                        break;
                    }
                }
                if (!coveredByPrevRows) {
                    for (uint64_t supId : supersededSpanIds) {
                        discardSegment(supId);
                        outActions.push_back(RealtimeSegmentAction{ supId, {}, {}, {}, true, true });
                    }
                    anchorIt = std::find_if(segments_.begin(), segments_.end(),
                                            [anchorId](const CaptionSegment& s) { return s.id == anchorId; });
                    if (anchorIt != segments_.end()) {
                        const bool leadSame = confirmedSameLanguage || !expectTranslation;
                        CaptionSegment leadSeg = makeSplitRow(
                            nextId_++, prependedLead, {}, leadSame, !leadSame, false, nowMs);
                        const uint64_t leadId = leadSeg.id;
                        segments_.insert(anchorIt, std::move(leadSeg));
                        if (!leadSame) outActions.push_back(RealtimeSegmentAction{ leadId, prependedLead, {}, {}, true });
                        changed = true;
                    }
                }
            }
        }
        if (hasCaptionSpokenToken(tailText)) {
            if (confirmedSameLanguage) {
                auto parts = splitCaptionSentences(tailText);
                if (parts.size() > 1u && update.isFinal) {
                    wantRows = std::move(parts);
                } else if (parts.size() > 1u) {
                    const std::string prevFull = openTurnMergedPrefix_.empty()
                        ? openTurnPrevRawText_ : joinCaptionParts(openTurnMergedPrefix_, openTurnPrevRawText_);
                    const auto prevParts = splitCaptionSentences(sliceOpenTurnUncommitted(prevFull));
                    size_t freezeCount = 0;
                    while (freezeCount + 1u < parts.size()) {
                        size_t afterCps = 0;
                        for (size_t r = freezeCount + 1u; r < parts.size(); ++r) {
                            afterCps += countUtf8Codepoints(normalizeCaptionCompareKey(parts[r]));
                        }
                        if (afterCps < 4u) break;
                        const bool confPrev = update.speakerPaused ||
                            (freezeCount + 1u < prevParts.size() &&
                             !isUnrelatedTurnRewrite(prevParts[freezeCount], parts[freezeCount]));
                        if (!confPrev) break;
                        ++freezeCount;
                    }
                    if (freezeCount > 0) {
                        std::vector<CaptionCommittedLine> toFreeze;
                        std::vector<uint64_t> frozenIds;
                        for (size_t f = 0; f < freezeCount; ++f) toFreeze.push_back({ parts[f], {} });
                        if (!openTurnSegIds_.empty()) {
                            const uint64_t s0Id = openTurnSegIds_[0];
                            auto segIt = std::find_if(segments_.begin(), segments_.end(),
                                                      [s0Id](const CaptionSegment& s) { return s.id == s0Id; });
                            if (segIt != segments_.end()) {
                                markSegmentAsSplit(s0Id);
                                if (!segIt->sameLanguage || !segIt->translation.empty()) {
                                    outActions.push_back(RealtimeSegmentAction{ s0Id, {}, {}, {}, true, true });
                                }
                                segIt->original = parts[0];
                                segIt->translation.clear();
                                segIt->sameLanguage = true;
                                segIt->streaming = false;
                                segIt->updatedAtMs = nowMs;
                                frozenIds.push_back(s0Id);
                                openTurnCommittedSegIds_.push_back(s0Id);
                                auto insertPos = std::next(segIt);
                                for (size_t f = 1; f < freezeCount; ++f) {
                                    CaptionSegment fr = makeSplitRow(nextId_++, parts[f], {}, true, false, true, nowMs);
                                    recordSplitChildOrigin(fr.id, s0Id);
                                    frozenIds.push_back(fr.id);
                                    openTurnCommittedSegIds_.push_back(fr.id);
                                    insertPos = std::next(segments_.insert(insertPos, std::move(fr)));
                                }
                                changed = true;
                            }
                            openTurnSegIds_.clear();
                            openTurnSegFinalized_.clear();
                        } else {
                            for (size_t f = 0; f < freezeCount; ++f) {
                                const bool isTail = (!openTurnCommittedSegIds_.empty() || f > 0);
                                CaptionSegment fr = makeSplitRow(nextId_++, parts[f], {}, true, false, isTail, nowMs);
                                frozenIds.push_back(fr.id);
                                openTurnCommittedSegIds_.push_back(fr.id);
                                segments_.push_back(std::move(fr));
                                changed = true;
                            }
                        }
                        trimToLimit();
                        const size_t newCut = appendCommittedRowSpans(
                            fullWithMerged, openTurnCommittedPrefix_.size(), frozenIds, toFreeze);
                        commitOpenTurnPrefixBytes(fullWithMerged, newCut);
                        tailText = (newCut < fullWithMerged.size()) ? trimAscii(fullWithMerged.substr(newCut)) : std::string{};
                    }
                    if (hasCaptionSpokenToken(tailText)) wantRows.push_back(std::move(tailText));
                } else {
                    wantRows.push_back(std::move(tailText));
                }
            } else {
                wantRows.push_back(std::move(tailText));
            }
        }
    } else {
        wantRows = splitCaptionSentences(cleanFull);
    }

    while (!wantRows.empty() && !hasCaptionSpokenToken(wantRows.front())) wantRows.erase(wantRows.begin());

    if (wantRows.empty()) {
        if (!update.isFinal && openTurnCommittedNormCps_ > 0 && !openTurnSegIds_.empty()) {
            if (changed) lastActivityMs_ = nowMs;
            return changed;
        }
        std::vector<uint64_t> staleUnfinalized;
        for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
            if (i >= openTurnSegFinalized_.size() || !openTurnSegFinalized_[i]) staleUnfinalized.push_back(openTurnSegIds_[i]);
        }
        for (uint64_t dropId : staleUnfinalized) {
            discardSegment(dropId);
            if (!update.hasNativeTranslation) outActions.push_back(RealtimeSegmentAction{ dropId, {}, {}, {}, true, true });
            changed = true;
        }
        if (update.isFinal || (openTurnSegIds_.empty() && openTurnCommittedNormCps_ == 0)) resetOpenTurnState();
        if (changed) lastActivityMs_ = nowMs;
        return changed;
    }

    const size_t stableNormCps = cleanStable.empty()
        ? 0u : countUtf8Codepoints(normalizeCaptionCompareKey(cleanStable));
    std::vector<std::string> wantNativeTransRows;
    if (update.hasNativeTranslation) {
        const std::string cleanTrans = sanitizeCaptionTranscript(update.nativeTranslation, !update.isFinal, true, true);
        if (!cleanTrans.empty()) wantNativeTransRows.push_back(cleanTrans);
    }

    const size_t oldK = openTurnSegIds_.size(), newM = wantRows.size();
    if (openTurnSegFinalized_.size() < oldK) openTurnSegFinalized_.resize(oldK, false);
    if (!update.isFinal && newM < oldK && newM > 0) openTurnSegFinalized_[newM - 1u] = false;

    const bool sameLangInvalidated =
        expectTranslation && !confirmedSameLanguage && openTurnHadNonExpectOrConfirmedSame_;

    size_t cumCps = 0;
    const size_t sharedCount = std::min(oldK, newM);
    for (size_t i = 0; i < sharedCount; ++i) {
        const std::string& targetText = wantRows[i];
        const size_t rowCps = countUtf8Codepoints(normalizeCaptionCompareKey(targetText));
        cumCps += rowCps;
        const bool rowLocked = update.isFinal || (i + 1u < newM && stableNormCps > 0 && cumCps <= stableNormCps);

        CaptionSegment* seg = findById(openTurnSegIds_[i]);
        if (!seg) continue;

        bool hadSamePolarityBeforeReset = false;
        const bool wantSame = confirmedSameLanguage || !expectTranslation;
        const bool stage1PolarityFlip =
            (!seg->sameLanguage && confirmedSameLanguage) ||
            (seg->sameLanguage && !wantSame &&
             (openTurnHadConfirmedSame_ || isUnrelatedTurnRewrite(seg->original, targetText)));
        if (!update.hasNativeTranslation && !openTurnSegFinalized_[i] &&
            (!openTurnMergedFromPrev_ || seg->id != openTurnMergedPrevId_) &&
            !seg->original.empty() && stage1PolarityFlip) {
            hadSamePolarityBeforeReset = seg->sameLanguage;
            const bool needCancelOld = !seg->sameLanguage || !seg->translation.empty();
            const uint64_t oldId = seg->id;
            const uint64_t freshId = nextId_++;
            recordSplitChildOrigin(freshId, effectiveOrderId(oldId));
            if (needCancelOld) outActions.push_back(RealtimeSegmentAction{ oldId, {}, {}, {}, true, true });
            seg->id = freshId;
            seg->original.clear();
            seg->translation.clear();
            seg->sameLanguage = wantSame;
            seg->streaming = true;
            seg->createdAtMs = seg->updatedAtMs = nowMs;
            openTurnSegIds_[i] = freshId;
            changed = true;
        }

        if (update.hasNativeTranslation) {
            const std::string targetTrans = (i < wantNativeTransRows.size()) ? wantNativeTransRows[i] : std::string{};
            const bool nextSame = (update.isFinal || confirmedSameLanguage) && targetTrans.empty();
            const bool nextStreaming = !rowLocked;
            if (seg->original != targetText || seg->translation != targetTrans ||
                seg->streaming != nextStreaming || seg->sameLanguage != nextSame) {
                seg->original = targetText;
                if (!targetTrans.empty() || nextSame) seg->translation = targetTrans;
                seg->sameLanguage = nextSame;
                seg->streaming = nextStreaming;
                seg->updatedAtMs = nowMs;
                changed = true;
            }
            if (rowLocked) openTurnSegFinalized_[i] = true;
            continue;
        }

        if (confirmedSameLanguage) {
            const bool nextStreaming = !rowLocked;
            const bool hadPendingTrans = !seg->sameLanguage || !seg->translation.empty();
            if (seg->original != targetText || !seg->sameLanguage ||
                !seg->translation.empty() || seg->streaming != nextStreaming) {
                seg->original = targetText;
                seg->translation.clear();
                seg->sameLanguage = true;
                seg->streaming = nextStreaming;
                seg->updatedAtMs = nowMs;
                changed = true;
            }
            if (rowLocked) openTurnSegFinalized_[i] = true;
            if (hadPendingTrans) outActions.push_back(RealtimeSegmentAction{ seg->id, {}, {}, {}, rowLocked, true });
            continue;
        }

        if (openTurnSegFinalized_[i] && rowLocked) {
            if (expectTranslation && seg->sameLanguage && seg->translation.empty()) {
                seg->sameLanguage = false; seg->streaming = true; seg->updatedAtMs = nowMs;
                outActions.push_back(RealtimeSegmentAction{ seg->id, seg->original, {}, {}, true });
                changed = true;
            }
            continue;
        }

        if (seg->original == targetText) {
            if (expectTranslation && seg->sameLanguage && seg->translation.empty()) {
                seg->sameLanguage = false; seg->streaming = true; seg->updatedAtMs = nowMs;
                const bool dispFin = rowLocked || openTurnSegFinalized_[i];
                outActions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, {}, {}, dispFin, false, !dispFin && sameLangInvalidated && rowCps >= 4u
                });
                changed = true;
                if (rowLocked) openTurnSegFinalized_[i] = true;
                continue;
            }
            if (seg->sameLanguage && seg->translation.empty()) {
                if (rowLocked && !openTurnSegFinalized_[i]) {
                    openTurnSegFinalized_[i] = true;
                    if (seg->streaming) { seg->streaming = false; seg->updatedAtMs = nowMs; changed = true; }
                }
                continue;
            }
            if (rowLocked && !openTurnSegFinalized_[i]) {
                openTurnSegFinalized_[i] = true;
                seg->streaming = expectTranslation;
                seg->updatedAtMs = nowMs;
                outActions.push_back(RealtimeSegmentAction{ seg->id, seg->original, {}, seg->translation, true });
                changed = true;
            } else if (!rowLocked && !openTurnSegFinalized_[i] && expectTranslation &&
                       (((i + 1u == oldK) && (newM > oldK)) || update.speakerPaused ||
                        (autoReleasedHeldSplit && (seg->translation.empty() || openTurnPrevRawText_ != openTurnRawText_) && !seg->sameLanguage))) {
                const bool forceNow = ((i + 1u == oldK) && (newM > oldK)) || update.speakerPaused || seg->translation.empty();
                outActions.push_back(RealtimeSegmentAction{ seg->id, seg->original, {}, seg->translation, false, false, forceNow });
                changed = true;
            }
            continue;
        }

        const bool wasSameLang = seg->sameLanguage || hadSamePolarityBeforeReset;
        seg->original = targetText;
        if (expectTranslation) seg->sameLanguage = false;
        seg->streaming = rowLocked ? expectTranslation : true;
        seg->updatedAtMs = nowMs;

        const bool splitFromTail = (newM > oldK && i + 1u == oldK);
        const bool dispatchFinal = rowLocked || openTurnSegFinalized_[i];
        openTurnSegFinalized_[i] = dispatchFinal;
        const bool forceSpec = !dispatchFinal &&
                               ((i + 1u < newM) || update.speakerPaused ||
                                (wasSameLang && sameLangInvalidated && rowCps >= 4u));
        outActions.push_back(RealtimeSegmentAction{
            seg->id, targetText, {}, splitFromTail ? std::string{} : seg->translation, dispatchFinal, false, forceSpec
        });
        changed = true;
    }

    const bool postSplitTurn = !openTurnCommittedSegIds_.empty() || openTurnCommittedNormCps_ > 0;
    if (newM > oldK) {
        for (size_t i = oldK; i < newM; ++i) {
            const std::string& targetText = wantRows[i];
            if (!hasCaptionSpokenToken(targetText)) continue;
            cumCps += countUtf8Codepoints(normalizeCaptionCompareKey(targetText));
            const bool rowLocked = update.isFinal || (i + 1u < newM && stableNormCps > 0 && cumCps <= stableNormCps);

            std::string initTrans = (update.hasNativeTranslation && i < wantNativeTransRows.size())
                ? wantNativeTransRows[i] : std::string{};
            const bool initSame = update.hasNativeTranslation
                ? ((update.isFinal || confirmedSameLanguage) && initTrans.empty())
                : confirmedSameLanguage;
            const bool initStream = (update.hasNativeTranslation || confirmedSameLanguage)
                ? !rowLocked : (rowLocked ? expectTranslation : true);
            CaptionSegment created = makeSplitRow(
                nextId_++, targetText, initTrans, initSame, initStream, postSplitTurn || (i > 0), nowMs);
            const uint64_t newSegId = created.id;
            segments_.push_back(std::move(created));
            trimToLimit();

            openTurnSegIds_.push_back(newSegId);
            openTurnSegFinalized_.push_back(rowLocked);
            if (!update.hasNativeTranslation && !confirmedSameLanguage) {
                const bool forceSpec = !rowLocked && ((i + 1u < newM) || update.speakerPaused);
                outActions.push_back(RealtimeSegmentAction{ newSegId, targetText, {}, {}, rowLocked, false, forceSpec });
            }
            changed = true;
        }
    } else if (newM < oldK) {
        std::vector<uint64_t> dropIds(openTurnSegIds_.begin() + static_cast<std::ptrdiff_t>(newM), openTurnSegIds_.end());
        openTurnSegIds_.resize(newM);
        openTurnSegFinalized_.resize(newM);
        for (uint64_t dropId : dropIds) {
            discardSegment(dropId);
            if (!update.hasNativeTranslation) outActions.push_back(RealtimeSegmentAction{ dropId, {}, {}, {}, true, true });
            changed = true;
        }
    }

    if (update.isFinal) {
        resetOpenTurnState();
    } else {
        openTurnHadConfirmedSame_ = confirmedSameLanguage;
        openTurnHadNonExpectOrConfirmedSame_ = !expectTranslation || confirmedSameLanguage;
    }
    if (changed) lastActivityMs_ = nowMs;
    return changed;
}

bool CaptionReconciler::applyModelMergePrevAndLive(
    uint64_t segId, uint64_t prevSegId, const std::string& expectedPrevOrig, const std::string& sentSpeechOrig,
    const std::vector<CaptionCommittedLine>& mergedAndCommitted, const std::string& liveTrans,
    bool liveSameLang, bool isFinalJob, uint64_t nowMs, uint64_t& outNewLiveSegId,
    std::string& outNewLiveOrig, bool& outFoldedIntoPrev, std::string* outRejectReason) {
    auto reject = [&](const char* why) -> bool { if (outRejectReason) *outRejectReason = why; return false; };
    outNewLiveSegId = 0;
    outNewLiveOrig.clear();
    outFoldedIntoPrev = false;
    if (segId == 0 || prevSegId == 0 || mergedAndCommitted.empty()) return reject("empty");

    auto segIt = std::find_if(segments_.begin(), segments_.end(),
                              [segId](const CaptionSegment& s) { return s.id == segId; });
    if (segIt == segments_.end() || segIt == segments_.begin()) return reject("seg_missing");
    auto prevIt = std::prev(segIt);
    if (prevIt->id != prevSegId) return reject("prev_id_changed");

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
    const std::string combinedRaw = joinCaptionParts(smoothPrev, curSpeechRaw);
    const std::string sentCombined = joinCaptionParts(smoothPrev, sentSpeechOrig);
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
            ? joinCaptionParts(smoothPrefixForMergeJoin(mergedAndCommitted[0].orig), liveAfterL0)
            : mergedAndCommitted[0].orig;
        prevIt->translation = mergedAndCommitted[0].trans;
        prevIt->sameLanguage = mergedAndCommitted[0].trans.empty();
        prevIt->streaming = (!isFinalJob && isAtomicLiveOpenSlot);
        prevIt->mergedFromPrev = true;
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
            effLiveTrans = joinHeldTranslations(unconf, effLiveSameLang ? std::string{} : effLiveTrans);
            effLiveSameLang = effLiveTrans.empty() && effLiveSameLang;
            effCommitted.resize(1u + confAfter);
        }
        while (effCommitted.size() >= 2u) {
            const std::string pTail = sliceUncommittedTurnTail(
                combinedRaw, advanceCommittedTurnCursor(combinedRaw, 0, effCommitted), buildCommittedTurnAnchor(effCommitted));
            if (hasCaptionSpokenToken(pTail)) break;
            effLiveTrans = joinCaptionParts(effCommitted.back().trans, effLiveSameLang ? std::string{} : effLiveTrans);
            effLiveSameLang = effLiveTrans.empty();
            effCommitted.pop_back();
        }
    }

    prevIt->original = effCommitted[0].orig;
    prevIt->translation = effCommitted[0].trans;
    prevIt->sameLanguage = effCommitted[0].trans.empty();
    prevIt->streaming = false;
    prevIt->mergedFromPrev = true;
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
                segIt->splitTail = true;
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
            CaptionSegment frozen = makeSplitRow(
                nextId_++, effCommitted[k].orig, effCommitted[k].trans, effCommitted[k].trans.empty(), false, true, nowMs);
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
                CaptionSegment liveSeg = makeSplitRow(nextId_++, spanTail, tailTrans, effLiveSameLang, true, true, nowMs);
                recordSplitChildOrigin(liveSeg.id, segId);
                outNewLiveSegId = liveSeg.id;
                outNewLiveOrig = spanTail;
                segments_.insert(insertPos, std::move(liveSeg));
                openTurnSegIds_.push_back(outNewLiveSegId);
                openTurnSegFinalized_.push_back(false);
            }
        } else if (isFinalJob) {
            if (hasCaptionSpokenToken(remTail)) {
                CaptionSegment tailSeg = makeSplitRow(nextId_++, remTail, tailTrans, effLiveSameLang, false, true, nowMs);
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

bool CaptionReconciler::applyModelCommittedSplitAndLive(
    uint64_t segId, const std::vector<CaptionCommittedLine>& completed, const std::string& liveTrans,
    bool liveSameLang, bool isFinalJob, uint64_t nowMs, uint64_t& outNewLiveSegId,
    std::string& outNewLiveOrig, std::string* outRejectReason) {
    auto reject = [&](const char* why) -> bool { if (outRejectReason) *outRejectReason = why; return false; };
    outNewLiveSegId = 0;
    outNewLiveOrig.clear();
    if (completed.empty()) return reject("empty");

    auto segIt = std::find_if(segments_.begin(), segments_.end(),
                              [segId](const CaptionSegment& s) { return s.id == segId; });
    if (segIt == segments_.end()) return reject("seg_missing");

    const bool isAtomicLiveOpenSlot =
        openTurnAtomic_ && openTurnSegIds_.size() == 1u && openTurnSegIds_[0] == segId &&
        (openTurnSegFinalized_.empty() || !openTurnSegFinalized_[0]);
    const bool isNonAtomicLiveSeg = !isAtomicLiveOpenSlot && !openTurnAtomic_ && isOpenTurnUnfinalizedSegment(segId);
    const bool isOpenSlot = isAtomicLiveOpenSlot || isNonAtomicLiveSeg;

    if (!isOpenSlot &&
        (hasAlreadySplitSegment(segId) ||
         std::find(openTurnCommittedSegIds_.begin(), openTurnCommittedSegIds_.end(), segId) != openTurnCommittedSegIds_.end())) {
        return reject("already_split");
    }

    const std::string prevSegOrig = segIt->original;
    const std::string fullWithMerged = isAtomicLiveOpenSlot
        ? (openTurnMergedPrefix_.empty() ? openTurnRawText_ : joinCaptionParts(openTurnMergedPrefix_, openTurnRawText_))
        : prevSegOrig;
    const std::string uncommittedCheckSrc = isAtomicLiveOpenSlot
        ? sliceOpenTurnUncommitted(fullWithMerged)
        : fullWithMerged;
    if (!areCommittedLinesGroundedInSource(uncommittedCheckSrc, completed)) return reject("ungrounded");

    auto holdOnCurrentSeg = [&]() -> bool {
        const std::string heldTrans = joinHeldTranslations(completed, liveSameLang ? std::string{} : liveTrans);
        if (!heldTrans.empty()) {
            segIt->translation = heldTrans;
            segIt->sameLanguage = false;
        } else if (liveSameLang) {
            segIt->translation.clear();
            segIt->sameLanguage = true;
        }
        segIt->streaming = true;
        segIt->updatedAtMs = nowMs;
        outNewLiveSegId = segId;
        outNewLiveOrig = segIt->original;
        lastActivityMs_ = nowMs;
        return true;
    };

    if (!isFinalJob && isNonAtomicLiveSeg) return holdOnCurrentSeg();

    std::vector<CaptionCommittedLine> effCompleted = completed;
    std::string effLiveTrans = liveTrans;
    bool effLiveSameLang = liveSameLang;

    if (!isOpenSlot) {
        const std::string closedLeftover = sliceUncommittedTurnTail(
            prevSegOrig, advanceCommittedTurnCursor(prevSegOrig, 0, effCompleted), buildCommittedTurnAnchor(effCompleted));
        const bool hasLeftover = hasCaptionSpokenToken(closedLeftover);
        if (!isFinalJob) {
            if (effCompleted.size() < 2u && !hasLeftover) return reject("not_open_slot");
            if (hasLeftover && effLiveTrans.empty() && !effLiveSameLang) return reject("incomplete_closed_tail");
        }
        if (effCompleted.size() >= 2u || hasLeftover) markSegmentAsSplit(segId);
    } else if (!isFinalJob && isAtomicLiveOpenSlot) {
        const std::string prevFull = openTurnMergedPrefix_.empty()
            ? openTurnPrevRawText_ : joinCaptionParts(openTurnMergedPrefix_, openTurnPrevRawText_);
        const std::string prevUncommitted = sliceOpenTurnUncommitted(prevFull);
        const std::string fullTailAfterAll = sliceUncommittedTurnTail(
            fullWithMerged, advanceCommittedTurnCursor(fullWithMerged, openTurnCommittedNormCps_, effCompleted),
            buildCommittedTurnAnchor(effCompleted));

        const size_t confN = countConfirmedLeadingLines(prevUncommitted, effCompleted, fullTailAfterAll);
        bool holdInPlace = (confN == 0);
        if (!holdInPlace && confN < effCompleted.size()) {
            const std::vector<CaptionCommittedLine> unconf(effCompleted.begin() + static_cast<std::ptrdiff_t>(confN),
                                                           effCompleted.end());
            effLiveTrans = joinHeldTranslations(unconf, effLiveSameLang ? std::string{} : effLiveTrans);
            effLiveSameLang = effLiveTrans.empty() && effLiveSameLang;
            effCompleted.resize(confN);
        }
        while (!holdInPlace && !effCompleted.empty()) {
            const std::string probeTail = sliceUncommittedTurnTail(
                fullWithMerged, advanceCommittedTurnCursor(fullWithMerged, openTurnCommittedNormCps_, effCompleted),
                buildCommittedTurnAnchor(effCompleted));
            if (hasCaptionSpokenToken(probeTail)) break;
            if (effCompleted.size() == 1u) { holdInPlace = true; break; }
            effLiveTrans = joinCaptionParts(effCompleted.back().trans, effLiveSameLang ? std::string{} : effLiveTrans);
            effLiveSameLang = effLiveTrans.empty();
            effCompleted.pop_back();
        }
        if (holdInPlace) {
            openTurnHeldSplit_ = completed;
            openTurnHeldLiveTrans_ = liveTrans;
            openTurnHeldLiveSameLang_ = liveSameLang;
            return holdOnCurrentSeg();
        }
        openTurnHeldSplit_.clear();
        openTurnHeldLiveTrans_.clear();
        openTurnHeldLiveSameLang_ = false;
        markSegmentAsSplit(segId);
    }

    const std::string commitAnchor = buildCommittedTurnAnchor(effCompleted);

    // 1. Freeze `effCompleted[0]` in-place on `segId`
    segIt->original = effCompleted[0].orig;
    segIt->translation = effCompleted[0].trans;
    segIt->sameLanguage = effCompleted[0].trans.empty();
    segIt->streaming = false;
    segIt->updatedAtMs = nowMs;
    std::vector<uint64_t> committedIds{ segId };
    std::vector<CaptionCommittedLine> committedRows{ effCompleted[0] };
    if (!isFinalJob && isAtomicLiveOpenSlot) openTurnCommittedSegIds_.push_back(segId);

    // 2. Insert `effCompleted[1..M-1]` chronologically right after `segId`
    auto insertPos = std::next(segIt);
    for (size_t k = 1; k < effCompleted.size(); ++k) {
        if (!hasCaptionSpokenToken(effCompleted[k].orig)) continue;
        CaptionSegment frozen = makeSplitRow(
            nextId_++, effCompleted[k].orig, effCompleted[k].trans, effCompleted[k].trans.empty(), false, true, nowMs);
        recordSplitChildOrigin(frozen.id, segId);
        committedIds.push_back(frozen.id);
        committedRows.push_back(effCompleted[k]);
        if (!isFinalJob && isAtomicLiveOpenSlot) openTurnCommittedSegIds_.push_back(frozen.id);
        insertPos = std::next(segments_.insert(insertPos, std::move(frozen)));
    }

    // 3. Handle remaining tail after `effCompleted`
    const std::string tailTrans = effLiveSameLang ? std::string{} : effLiveTrans;
    if (isAtomicLiveOpenSlot) {
        const size_t cutByte = appendCommittedRowSpans(
            fullWithMerged, openTurnCommittedPrefix_.size(), committedIds, committedRows);
        const std::string remTail = (cutByte < fullWithMerged.size())
            ? trimAscii(fullWithMerged.substr(cutByte)) : std::string{};
        if (isFinalJob) {
            if (hasCaptionSpokenToken(remTail)) {
                markSegmentAsSplit(segId);
                CaptionSegment tailSeg = makeSplitRow(nextId_++, remTail, tailTrans, effLiveSameLang, false, true, nowMs);
                recordSplitChildOrigin(tailSeg.id, segId);
                if (effLiveTrans.empty() && !effLiveSameLang) { outNewLiveSegId = tailSeg.id; outNewLiveOrig = remTail; }
                segments_.insert(insertPos, std::move(tailSeg));
            } else if (effCompleted.size() >= 2u) {
                markSegmentAsSplit(segId);
            }
            resetOpenTurnState();
        } else {
            commitOpenTurnPrefixBytes(fullWithMerged, cutByte);
            openTurnSegIds_.clear();
            openTurnSegFinalized_.clear();
            if (hasCaptionSpokenToken(remTail)) {
                CaptionSegment liveSeg = makeSplitRow(nextId_++, remTail, tailTrans, effLiveSameLang, true, true, nowMs);
                recordSplitChildOrigin(liveSeg.id, segId);
                outNewLiveSegId = liveSeg.id;
                outNewLiveOrig = remTail;
                segments_.insert(insertPos, std::move(liveSeg));
                openTurnSegIds_.push_back(outNewLiveSegId);
                openTurnSegFinalized_.push_back(false);
            }
        }
    } else {
        const std::string leftover = sliceUncommittedTurnTail(
            prevSegOrig, advanceCommittedTurnCursor(prevSegOrig, 0, effCompleted), commitAnchor);
        if (hasCaptionSpokenToken(leftover)) {
            markSegmentAsSplit(segId);
            CaptionSegment tailSeg = makeSplitRow(nextId_++, leftover, tailTrans, effLiveSameLang, false, true, nowMs);
            recordSplitChildOrigin(tailSeg.id, segId);
            if (isFinalJob && effLiveTrans.empty() && !effLiveSameLang) { outNewLiveSegId = tailSeg.id; outNewLiveOrig = leftover; }
            segments_.insert(insertPos, std::move(tailSeg));
        } else if (effCompleted.size() >= 2u) {
            markSegmentAsSplit(segId);
        }
    }

    trimToLimit();
    lastActivityMs_ = nowMs;
    return true;
}

} // namespace hoverdict
