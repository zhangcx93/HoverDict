#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/utf8.h"

#include <algorithm>
#include <unordered_set>

namespace hoverdict {

namespace {

// Exact immediate back-to-back reconnect replay guard (no content length thresholds).
bool isExactRecentReconnectReplay(const std::deque<CaptionSegment>& segments,
                                  const std::string& candidate,
                                  uint64_t nowMs) {
    const std::string nCur = normalizeCaptionCompareKey(candidate);
    if (segments.empty() || nCur.empty()) return false;
    const auto& last = segments.back();
    if (normalizeCaptionCompareKey(last.original) != nCur) return false;
    return nowMs > 0 && last.updatedAtMs > 0 && nowMs >= last.updatedAtMs && (nowMs - last.updatedAtMs) <= 2500ULL;
}

} // namespace

bool CaptionReconciler::isOpenTurnSegment(uint64_t segId) const {
    for (uint64_t id : openTurnSegIds_) {
        if (id == segId) return true;
    }
    return false;
}

bool CaptionReconciler::isOpenTurnUnfinalizedSegment(uint64_t segId) const {
    for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
        if (openTurnSegIds_[i] == segId) {
            return (i >= openTurnSegFinalized_.size()) || !openTurnSegFinalized_[i];
        }
    }
    return false;
}

bool CaptionReconciler::applyTurnUpdate(const CaptionTurnUpdate& update,
                                        uint64_t nowMs,
                                        bool expectTranslation,
                                        std::vector<RealtimeSegmentAction>& outActions,
                                        const std::string& glossary) {
    outActions.clear();
    bool changed = false;

    // 1. Explicit adapter-driven turn transitions: if a new `turnId` arrives while an older turn
    //    is still open, seal the older turn cleanly first so rows never collide across turns.
    if (update.turnId != 0 && openTurnId_ != 0 && update.turnId != openTurnId_) {
        auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
        for (auto& act : sealed) outActions.push_back(std::move(act));
        if (!sealed.empty()) changed = true;
    }

    const std::string cleanFull = sanitizeCaptionTranscript(
        update.fullText, /*streamingPartial=*/!update.isFinal, /*isTranslation=*/false, /*preserveNewlines=*/true);
    const std::string cleanStable = sanitizeCaptionTranscript(
        update.stablePrefix, /*streamingPartial=*/false, /*isTranslation=*/false, /*preserveNewlines=*/true);

    // Handle empty final (e.g., Gemini `turnComplete` without text, or silent flush) by sealing open turn cleanly.
    if (cleanFull.empty()) {
        if (update.isFinal) {
            auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
            for (auto& act : sealed) outActions.push_back(std::move(act));
            if (!sealed.empty()) changed = true;
        }
        return changed;
    }

    if (openTurnId_ == 0) {
        openTurnId_ = (update.turnId != 0) ? update.turnId : ++syntheticTurnSeq_;
    }
    openTurnHasNativeTranslation_ = update.hasNativeTranslation;

    auto applyGlossary = [&](const std::string& s) -> std::string {
        return glossary.empty() ? s : applyGlossaryAsrTrapRepairs(s, glossary);
    };
    const std::string effectiveText = applyGlossary(cleanFull);

    // 2. Keep atomic server-VAD turns (`atomicTurnRow`, e.g. `gemini-transcribe-live-1`) and native
    //    simultaneous-translation turns (`hasNativeTranslation`) strictly 1 live tail slot per turn:
    //    Stage-2 Gemini itself decides semantic line breaks and freezes completed rows above the tail,
    //    advancing `openTurnCommittedNormCps_` so speculative `.` <-> `,` revisions never desync rows!
    std::vector<std::string> wantRows;
    if (update.hasNativeTranslation) {
        wantRows.push_back(effectiveText);
    } else if (update.atomicTurnRow) {
        // Defense-in-depth: if an ASR server silently resets `fullText` to a brand-new shorter utterance
        // that does NOT contain our committed anchor, seal the stale open turn instead of black-holing new speech!
        if (openTurnCommittedNormCps_ > 0) {
            const std::string probeNorm = normalizeCaptionCompareKey(
                openTurnMergedPrefix_.empty() ? effectiveText : (openTurnMergedPrefix_ + " " + effectiveText));
            const bool anchorMissing = openTurnCommittedAnchor_.empty() ||
                                       (probeNorm.find(openTurnCommittedAnchor_) == std::string::npos);
            if (anchorMissing && countUtf8Codepoints(probeNorm) + 8u < openTurnCommittedNormCps_) {
                auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
                for (auto& act : sealed) outActions.push_back(std::move(act));
                if (!sealed.empty()) changed = true;
                openTurnId_ = (update.turnId != 0) ? update.turnId : ++syntheticTurnSeq_;
            }
        }
        openTurnRawText_ = effectiveText;
        const std::string fullWithMerged = openTurnMergedPrefix_.empty()
            ? openTurnRawText_
            : (openTurnMergedPrefix_ + " " + openTurnRawText_);
        std::string tailText = (openTurnCommittedNormCps_ > 0)
            ? sliceUncommittedTurnTail(fullWithMerged, openTurnCommittedNormCps_, openTurnCommittedAnchor_)
            : fullWithMerged;
        if (hasCaptionSpokenToken(tailText)) {
            wantRows.push_back(std::move(tailText));
        }
    } else {
        wantRows = splitCaptionSentences(effectiveText);
    }

    // Exact whole-row reconnect replay guard on brand-new turn open.
    if (openTurnSegIds_.empty() && openTurnCommittedNormCps_ == 0 && !segments_.empty()) {
        while (!wantRows.empty()) {
            if (!hasCaptionSpokenToken(wantRows.front()) ||
                isExactRecentReconnectReplay(segments_, wantRows.front(), nowMs)) {
                wantRows.erase(wantRows.begin());
            } else {
                break;
            }
        }
    }

    if (wantRows.empty()) {
        if (update.isFinal) {
            auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
            for (auto& act : sealed) outActions.push_back(std::move(act));
            if (!sealed.empty()) changed = true;
        } else if (openTurnSegIds_.empty() && openTurnCommittedNormCps_ == 0) {
            openTurnId_ = 0;
            openTurnHasNativeTranslation_ = false;
            openTurnRawText_.clear();
            openTurnMergedPrefix_.clear();
            openTurnMergedFromPrev_ = false;
            openTurnCommittedAnchor_.clear();
        }
        return changed;
    }

    // Determine how many normalized codepoints are natively locked by the adapter's `stablePrefix`
    // (e.g. Qwen3-ASR assistant-prefilled tokens, or full text on `isFinal`).
    size_t stableNormCps = 0;
    if (!cleanStable.empty()) {
        stableNormCps = countUtf8Codepoints(normalizeCaptionCompareKey(applyGlossary(cleanStable)));
    }

    // Native simultaneous-translation path (e.g. `gemini-4-live-translate`): translation arrives
    // directly alongside the source stream with zero external REST translation calls.
    std::vector<std::string> wantNativeTransRows;
    if (update.hasNativeTranslation) {
        const std::string cleanTrans = sanitizeCaptionTranscript(
            update.nativeTranslation, /*streamingPartial=*/!update.isFinal, /*isTranslation=*/true, /*preserveNewlines=*/true);
        if (!cleanTrans.empty()) {
            wantNativeTransRows.push_back(cleanTrans);
        }
    }

    // 4. Least-focus-reset 1-to-1 in-place reconciliation of `openTurnSegIds_` <-> `wantRows`.
    //    - Unchanged rows produce ZERO text edits, ZERO focus resets, and ZERO duplicate translation jobs.
    //    - Revised rows mutate in-place (so `CaptionTextAnimator::findMinimalEditHunk` edits only changed words).
    //    - Consolidated rows cleanly drop surplus tail slots — NEVER freezing drafts to spawn duplicates.
    const size_t oldK = openTurnSegIds_.size();
    const size_t newM = wantRows.size();
    if (openTurnSegFinalized_.size() < oldK) {
        openTurnSegFinalized_.resize(oldK, false);
    }

    size_t cumCps = 0;
    const size_t sharedCount = std::min(oldK, newM);
    for (size_t i = 0; i < sharedCount; ++i) {
        const std::string& targetText = wantRows[i];
        cumCps += countUtf8Codepoints(normalizeCaptionCompareKey(targetText));
        const bool rowLocked = update.isFinal ||
                               (i + 1u < newM && stableNormCps > 0 && cumCps <= stableNormCps);

        CaptionSegment* seg = findById(openTurnSegIds_[i]);
        if (!seg) continue;

        if (update.hasNativeTranslation) {
            const std::string targetTrans = (i < wantNativeTransRows.size()) ? wantNativeTransRows[i] : std::string{};
            const bool nextSame = update.isFinal && targetTrans.empty();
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

        if (seg->original == targetText) {
            if (expectTranslation && seg->sameLanguage && seg->translation.empty()) {
                seg->sameLanguage = false;
                seg->streaming = true;
                seg->updatedAtMs = nowMs;
                outActions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, buildPriorDialogueContext(seg->id), {},
                    rowLocked || openTurnSegFinalized_[i], false, !rowLocked
                });
                changed = true;
                if (rowLocked) openTurnSegFinalized_[i] = true;
                continue;
            }
            if (rowLocked && !openTurnSegFinalized_[i]) {
                openTurnSegFinalized_[i] = true;
                seg->streaming = expectTranslation;
                seg->updatedAtMs = nowMs;
                outActions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, buildPriorDialogueContext(seg->id), seg->translation, /*isFinal=*/true
                });
                changed = true;
            } else if (!rowLocked && !openTurnSegFinalized_[i] &&
                       (((i + 1u == oldK) && (newM > oldK)) || update.speakerPaused) && expectTranslation) {
                // Either former tail got closed by a following sentence, or speaker paused acoustically
                // after this settled tail: translate immediately without waiting for the long acoustic turn timeout.
                outActions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, buildPriorDialogueContext(seg->id), seg->translation,
                    /*isFinal=*/false, /*cancelOnly=*/false, /*forceSpeculative=*/true
                });
            }
            continue;
        }

        // Keep `seg->translation` steady in-place across updates — let the translator model itself
        // decide whether to append or replace rather than blanking the reader's screen on a heuristic.
        seg->original = targetText;
        if (expectTranslation && seg->translation.empty()) seg->sameLanguage = false;
        seg->streaming = rowLocked ? expectTranslation : true;
        seg->updatedAtMs = nowMs;

        // If this slot was previously locked (e.g., glossary updated mid-turn), re-dispatch as final
        // so `CaptionTranslationPool` supersedes `latestFinalRevBySeg_` cleanly.
        // Omit `<draft>` ONLY when the previously-last row just split into multiple rows (`newM > oldK`),
        // since its existing translation may span both halves of the split!
        const bool splitFromTail = (newM > oldK && i + 1u == oldK);
        const bool dispatchFinal = rowLocked || openTurnSegFinalized_[i];
        openTurnSegFinalized_[i] = dispatchFinal;
        const bool forceSpec = !dispatchFinal && ((i + 1u < newM) || update.speakerPaused);
        outActions.push_back(RealtimeSegmentAction{
            seg->id, targetText, buildPriorDialogueContext(seg->id),
            splitFromTail ? std::string{} : seg->translation,
            dispatchFinal, false, forceSpec
        });
        changed = true;
    }

    if (newM > oldK) {
        for (size_t i = oldK; i < newM; ++i) {
            const std::string& targetText = wantRows[i];
            if (!hasCaptionSpokenToken(targetText)) continue;
            cumCps += countUtf8Codepoints(normalizeCaptionCompareKey(targetText));
            const bool rowLocked = update.isFinal ||
                                   (i + 1u < newM && stableNormCps > 0 && cumCps <= stableNormCps);

            CaptionSegment created;
            created.id = nextId_++;
            created.original = targetText;
            if (update.hasNativeTranslation) {
                if (i < wantNativeTransRows.size()) created.translation = wantNativeTransRows[i];
                created.sameLanguage = update.isFinal && created.translation.empty();
                created.streaming = !rowLocked;
            } else {
                created.streaming = rowLocked ? expectTranslation : true;
            }
            created.createdAtMs = nowMs;
            created.updatedAtMs = nowMs;
            const uint64_t newSegId = created.id;
            segments_.push_back(std::move(created));
            trimToLimit();

            openTurnSegIds_.push_back(newSegId);
            openTurnSegFinalized_.push_back(rowLocked);
            if (!update.hasNativeTranslation) {
                const bool forceSpec = !rowLocked && ((i + 1u < newM) || update.speakerPaused);
                outActions.push_back(RealtimeSegmentAction{
                    newSegId, targetText, buildPriorDialogueContext(newSegId), {}, rowLocked, false, forceSpec
                });
            }
            changed = true;
        }
    } else if (newM < oldK) {
        std::vector<uint64_t> dropIds(
            openTurnSegIds_.begin() + static_cast<std::ptrdiff_t>(newM),
            openTurnSegIds_.end());
        openTurnSegIds_.resize(newM);
        openTurnSegFinalized_.resize(newM);
        for (uint64_t dropId : dropIds) {
            discardSegment(dropId);
            if (!update.hasNativeTranslation) {
                outActions.push_back(RealtimeSegmentAction{
                    dropId, {}, {}, {}, /*isFinal=*/true, /*cancelOnly=*/true
                });
            }
            changed = true;
        }
    }

    if (update.isFinal) {
        openTurnId_ = 0;
        openTurnHasNativeTranslation_ = false;
        openTurnRawText_.clear();
        openTurnMergedPrefix_.clear();
        openTurnMergedFromPrev_ = false;
        openTurnCommittedNormCps_ = 0;
        openTurnCommittedAnchor_.clear();
        openTurnSegIds_.clear();
        openTurnSegFinalized_.clear();
    }
    if (changed) lastActivityMs_ = nowMs;
    return changed;
}

bool CaptionReconciler::applyRealtimeInterim(const std::string& rawInterim,
                                             uint64_t nowMs,
                                             bool expectTranslation,
                                             std::vector<RealtimeSegmentAction>& outActions,
                                             const std::string& glossary) {
    CaptionTurnUpdate ev;
    ev.turnId = openTurnId_;
    ev.fullText = rawInterim;
    ev.isFinal = false;
    return applyTurnUpdate(ev, nowMs, expectTranslation, outActions, glossary);
}

std::vector<RealtimeSegmentAction> CaptionReconciler::commitRealtimeFinal(const std::string& rawFinal,
                                                                          uint64_t nowMs,
                                                                          bool expectTranslation,
                                                                          const std::string& glossary) {
    CaptionTurnUpdate ev;
    ev.turnId = openTurnId_;
    ev.stablePrefix = rawFinal;
    ev.fullText = rawFinal;
    ev.isFinal = true;
    std::vector<RealtimeSegmentAction> actions;
    applyTurnUpdate(ev, nowMs, expectTranslation, actions, glossary);
    return actions;
}

std::vector<RealtimeSegmentAction> CaptionReconciler::sealOpenRealtimeTurn(uint64_t nowMs,
                                                                           bool expectTranslation) {
    std::vector<RealtimeSegmentAction> actions;
    for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
        const uint64_t sid = openTurnSegIds_[i];
        const bool alreadyFinal = (i < openTurnSegFinalized_.size()) && openTurnSegFinalized_[i];
        CaptionSegment* seg = findById(sid);
        if (!seg || !hasCaptionSpokenToken(seg->original)) {
            if (seg) {
                for (auto it = segments_.begin(); it != segments_.end(); ++it) {
                    if (it->id == sid) { segments_.erase(it); break; }
                }
            }
            actions.push_back(RealtimeSegmentAction{ sid, {}, {}, {}, true, /*cancelOnly=*/true });
            continue;
        }
        if (!alreadyFinal) {
            if (openTurnHasNativeTranslation_) {
                seg->streaming = false;
                if (seg->translation.empty()) seg->sameLanguage = true;
                seg->updatedAtMs = nowMs;
            } else {
                seg->streaming = expectTranslation;
                seg->updatedAtMs = nowMs;
                actions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, buildPriorDialogueContext(seg->id), seg->translation, /*isFinal=*/true
                });
            }
        }
    }
    openTurnId_ = 0;
    openTurnHasNativeTranslation_ = false;
    openTurnRawText_.clear();
    openTurnMergedPrefix_.clear();
    openTurnMergedFromPrev_ = false;
    openTurnCommittedNormCps_ = 0;
    openTurnCommittedAnchor_.clear();
    openTurnSegIds_.clear();
    openTurnSegFinalized_.clear();
    return actions;
}

void CaptionReconciler::sealSessionForStop(uint64_t nowMs) {
    for (uint64_t sid : openTurnSegIds_) {
        CaptionSegment* seg = findById(sid);
        if (!seg || !hasCaptionSpokenToken(seg->original)) {
            if (seg) {
                for (auto it = segments_.begin(); it != segments_.end(); ++it) {
                    if (it->id == sid) { segments_.erase(it); break; }
                }
            }
        } else {
            seg->streaming = false;
            seg->updatedAtMs = nowMs;
        }
    }
    openTurnId_ = 0;
    openTurnHasNativeTranslation_ = false;
    openTurnRawText_.clear();
    openTurnMergedPrefix_.clear();
    openTurnMergedFromPrev_ = false;
    openTurnCommittedNormCps_ = 0;
    openTurnCommittedAnchor_.clear();
    openTurnSegIds_.clear();
    openTurnSegFinalized_.clear();
    for (auto& s : segments_) {
        s.streaming = false;
    }
}

bool CaptionReconciler::queryMergePrevCandidate(uint64_t segId,
                                                uint64_t nowMs,
                                                uint64_t maxAgeMs,
                                                uint64_t& outPrevSegId,
                                                std::string& outPrevOriginal) const {
    outPrevSegId = 0;
    outPrevOriginal.clear();
    if (segId == 0 || segments_.size() < 2u || segId == lastLlmSplitTailSegId_) return false;
    if (isOpenTurnSegment(segId) && (openTurnCommittedNormCps_ > 0 || openTurnMergedFromPrev_)) return false;
    for (size_t i = 1; i < segments_.size(); ++i) {
        if (segments_[i].id != segId) continue;
        const auto& cur = segments_[i];
        const auto& prev = segments_[i - 1];
        if (prev.streaming || prev.sameLanguage || prev.original.empty() || prev.id == lastMergedIntoSegId_) {
            return false;
        }
        if (maxAgeMs > 0) {
            // Measure inter-turn silence gap (when `cur` started vs when `prev` ended) so long
            // 15-30s continuation sentences still merge onto a cut `<prev>`, while rejecting both
            // genuine long pauses between turns and stale late backfills on an idle `cur`.
            const uint64_t curStartMs = (cur.createdAtMs > 0) ? cur.createdAtMs : nowMs;
            if (curStartMs > 0 && prev.updatedAtMs > 0 &&
                curStartMs > prev.updatedAtMs && (curStartMs - prev.updatedAtMs) > maxAgeMs) {
                return false;
            }
            if (nowMs > 0 && cur.updatedAtMs > 0 &&
                nowMs > cur.updatedAtMs && (nowMs - cur.updatedAtMs) > maxAgeMs) {
                return false;
            }
        }
        outPrevSegId = prev.id;
        outPrevOriginal = prev.original;
        return true;
    }
    return false;
}

bool CaptionReconciler::applyModelMergePrevAndLive(uint64_t segId,
                                                   uint64_t prevSegId,
                                                   const std::string& expectedPrevOrig,
                                                   const std::string& sentSpeechOrig,
                                                   const std::vector<CaptionCommittedLine>& mergedAndCommitted,
                                                   const std::string& liveTrans,
                                                   bool liveSameLang,
                                                   bool isFinalJob,
                                                   uint64_t nowMs,
                                                   uint64_t& outNewLiveSegId,
                                                   std::string& outNewLiveOrig,
                                                   bool& outFoldedIntoPrev) {
    outNewLiveSegId = 0;
    outNewLiveOrig.clear();
    outFoldedIntoPrev = false;
    if (segId == 0 || prevSegId == 0 || mergedAndCommitted.empty()) return false;

    auto segIt = segments_.end();
    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id == segId) { segIt = it; break; }
    }
    if (segIt == segments_.end() || segIt == segments_.begin()) return false;
    auto prevIt = std::prev(segIt);
    if (prevIt->id != prevSegId) return false;

    const std::string normPrev = normalizeCaptionCompareKey(prevIt->original);
    if (normPrev.empty() || normPrev != normalizeCaptionCompareKey(expectedPrevOrig)) return false;

    // Structural grounding guard: line 0 must begin with `<prev>` (allowing a 1-word filler trim when
    // grounded in `sentCombined`) and extend beyond it, AND every committed line must ground inside
    // `expectedPrevOrig + sentSpeechOrig` (blocking `<ctx>` echo), AND a tail-only translation must
    // never overwrite a much longer existing `<prev>` translation!
    const std::string normL0 = normalizeCaptionCompareKey(mergedAndCommitted[0].orig);
    const size_t checkLen = std::min<size_t>(normPrev.size(), 16u);
    size_t headCut = std::min<size_t>(normL0.size(), 12u);
    while (headCut > 0 && headCut < normL0.size() && (static_cast<unsigned char>(normL0[headCut]) & 0xC0u) == 0x80u) {
        --headCut;
    }
    const bool startsAtPrev = normL0.size() >= checkLen && (
        normL0.compare(0, checkLen, normPrev, 0, checkLen) == 0 ||
        (normPrev.size() >= 20u && headCut >= 6u && normPrev.find(normL0.substr(0, headCut)) <= 12u));
    if (normL0.size() <= normPrev.size() || !startsAtPrev) {
        return false;
    }
    const size_t prevTransCps = countUtf8Codepoints(normalizeCaptionCompareKey(prevIt->translation));
    const size_t newTransCps = countUtf8Codepoints(normalizeCaptionCompareKey(mergedAndCommitted[0].trans));
    if (prevTransCps >= 16u && newTransCps > 0 && newTransCps * 2u < prevTransCps) {
        return false;
    }

    const bool wasActiveOpenSlot = !openTurnSegIds_.empty() && openTurnSegIds_[0] == segId;
    if (!isFinalJob && !wasActiveOpenSlot && !segIt->streaming) return false;

    const std::string curSpeechRaw = wasActiveOpenSlot ? openTurnRawText_ : segIt->original;
    const std::string combinedRaw = expectedPrevOrig + " " + curSpeechRaw;
    const std::string sentCombined = expectedPrevOrig + " " + sentSpeechOrig;
    if (!areCommittedLinesGroundedInSource(sentCombined, mergedAndCommitted)) {
        return false;
    }

    auto clearOpenTurn = [&]() {
        openTurnId_ = 0;
        openTurnHasNativeTranslation_ = false;
        openTurnRawText_.clear();
        openTurnMergedPrefix_.clear();
        openTurnMergedFromPrev_ = false;
        openTurnCommittedNormCps_ = 0;
        openTurnCommittedAnchor_.clear();
        openTurnSegIds_.clear();
        openTurnSegFinalized_.clear();
    };

    const size_t prevNormCps = countUtf8Codepoints(normPrev);
    const std::vector<CaptionCommittedLine> onlyL0{ mergedAndCommitted[0] };
    const std::string l0Anchor = buildCommittedTurnAnchor(onlyL0);
    const size_t sentL0Cps = advanceCommittedTurnCursor(sentCombined, 0, onlyL0);
    const std::string sentAfterL0 = sliceUncommittedTurnTail(sentCombined, sentL0Cps, l0Anchor);
    const bool pureSingleMerge = (mergedAndCommitted.size() == 1u && liveTrans.empty() && !liveSameLang &&
                                  !hasCaptionSpokenToken(sentAfterL0));

    if (pureSingleMerge) {
        const size_t liveL0Cps = advanceCommittedTurnCursor(combinedRaw, 0, onlyL0);
        const std::string liveAfterL0 = sliceUncommittedTurnTail(combinedRaw, liveL0Cps, l0Anchor);
        prevIt->original = (!isFinalJob && wasActiveOpenSlot && hasCaptionSpokenToken(liveAfterL0))
            ? (mergedAndCommitted[0].orig + " " + liveAfterL0)
            : mergedAndCommitted[0].orig;
        prevIt->translation = mergedAndCommitted[0].trans;
        prevIt->sameLanguage = mergedAndCommitted[0].trans.empty();
        prevIt->streaming = (!isFinalJob && wasActiveOpenSlot);
        prevIt->updatedAtMs = nowMs;
        lastMergedIntoSegId_ = prevIt->id;
        segments_.erase(segIt);
        outFoldedIntoPrev = true;
        if (wasActiveOpenSlot) {
            if (isFinalJob) {
                clearOpenTurn();
            } else {
                openTurnMergedPrefix_ = expectedPrevOrig;
                openTurnMergedFromPrev_ = true;
                openTurnSegIds_[0] = prevIt->id;
                outNewLiveSegId = prevIt->id;
                outNewLiveOrig = prevIt->original;
            }
        }
        trimToLimit();
        lastActivityMs_ = nowMs;
        return true;
    }

    // Split-boundary reflow: freeze `mergedAndCommitted[0]` onto `prevIt` in-place, then reflow remaining lines on `segIt`.
    prevIt->original = mergedAndCommitted[0].orig;
    prevIt->translation = mergedAndCommitted[0].trans;
    prevIt->sameLanguage = mergedAndCommitted[0].trans.empty();
    prevIt->streaming = false;
    prevIt->updatedAtMs = nowMs;
    lastMergedIntoSegId_ = prevIt->id;

    const size_t totalConsumedCps = advanceCommittedTurnCursor(combinedRaw, 0, mergedAndCommitted);
    const size_t consumedSpeechCps = (totalConsumedCps > prevNormCps) ? (totalConsumedCps - prevNormCps) : 0u;
    const std::string finalAnchor = buildCommittedTurnAnchor(mergedAndCommitted);
    const std::string remTail = sliceUncommittedTurnTail(combinedRaw, totalConsumedCps, finalAnchor);

    if (mergedAndCommitted.size() == 1u) {
        if (hasCaptionSpokenToken(remTail)) {
            segIt->original = remTail;
            segIt->translation = liveSameLang ? std::string{} : liveTrans;
            segIt->sameLanguage = liveSameLang || (isFinalJob && liveTrans.empty());
            segIt->streaming = (!isFinalJob && wasActiveOpenSlot);
            segIt->updatedAtMs = nowMs;
            if (wasActiveOpenSlot) {
                if (isFinalJob) {
                    clearOpenTurn();
                } else {
                    openTurnCommittedNormCps_ = consumedSpeechCps;
                    openTurnCommittedAnchor_ = finalAnchor;
                    openTurnMergedFromPrev_ = true;
                    outNewLiveSegId = segIt->id;
                    outNewLiveOrig = remTail;
                }
            }
        } else {
            segments_.erase(segIt);
            outFoldedIntoPrev = true;
            if (wasActiveOpenSlot) clearOpenTurn();
        }
    } else {
        segIt->original = mergedAndCommitted[1].orig;
        segIt->translation = mergedAndCommitted[1].trans;
        segIt->sameLanguage = mergedAndCommitted[1].trans.empty();
        segIt->streaming = false;
        segIt->updatedAtMs = nowMs;
        auto insertPos = std::next(segIt);
        for (size_t k = 2; k < mergedAndCommitted.size(); ++k) {
            if (!hasCaptionSpokenToken(mergedAndCommitted[k].orig)) continue;
            CaptionSegment frozen;
            frozen.id = nextId_++;
            frozen.original = mergedAndCommitted[k].orig;
            frozen.translation = mergedAndCommitted[k].trans;
            frozen.sameLanguage = mergedAndCommitted[k].trans.empty();
            frozen.streaming = false;
            frozen.createdAtMs = nowMs;
            frozen.updatedAtMs = nowMs;
            insertPos = std::next(segments_.insert(insertPos, std::move(frozen)));
        }
        if (wasActiveOpenSlot) {
            if (isFinalJob) {
                if (hasCaptionSpokenToken(remTail)) {
                    CaptionSegment tailSeg;
                    tailSeg.id = nextId_++;
                    tailSeg.original = remTail;
                    tailSeg.translation = liveSameLang ? std::string{} : liveTrans;
                    tailSeg.sameLanguage = liveSameLang || liveTrans.empty();
                    tailSeg.streaming = false;
                    tailSeg.createdAtMs = nowMs;
                    tailSeg.updatedAtMs = nowMs;
                    segments_.insert(insertPos, std::move(tailSeg));
                }
                clearOpenTurn();
            } else {
                openTurnCommittedNormCps_ = consumedSpeechCps;
                openTurnCommittedAnchor_ = finalAnchor;
                openTurnMergedFromPrev_ = true;
                openTurnSegIds_.clear();
                openTurnSegFinalized_.clear();
                if (hasCaptionSpokenToken(remTail)) {
                    CaptionSegment liveSeg;
                    liveSeg.id = nextId_++;
                    liveSeg.original = remTail;
                    liveSeg.translation = liveSameLang ? std::string{} : liveTrans;
                    liveSeg.sameLanguage = liveSameLang;
                    liveSeg.streaming = true;
                    liveSeg.createdAtMs = nowMs;
                    liveSeg.updatedAtMs = nowMs;
                    outNewLiveSegId = liveSeg.id;
                    outNewLiveOrig = remTail;
                    lastLlmSplitTailSegId_ = outNewLiveSegId;
                    segments_.insert(insertPos, std::move(liveSeg));
                    openTurnSegIds_.push_back(outNewLiveSegId);
                    openTurnSegFinalized_.push_back(false);
                }
            }
        } else if (isFinalJob && hasCaptionSpokenToken(remTail)) {
            CaptionSegment tailSeg;
            tailSeg.id = nextId_++;
            tailSeg.original = remTail;
            tailSeg.translation = liveSameLang ? std::string{} : liveTrans;
            tailSeg.sameLanguage = liveSameLang || liveTrans.empty();
            tailSeg.streaming = false;
            tailSeg.createdAtMs = nowMs;
            tailSeg.updatedAtMs = nowMs;
            segments_.insert(insertPos, std::move(tailSeg));
        }
    }

    trimToLimit();
    lastActivityMs_ = nowMs;
    return true;
}

bool CaptionReconciler::applyModelCommittedSplitAndLive(uint64_t segId,
                                                        const std::vector<CaptionCommittedLine>& completed,
                                                        const std::string& liveTrans,
                                                        bool liveSameLang,
                                                        bool isFinalJob,
                                                        uint64_t nowMs,
                                                        uint64_t& outNewLiveSegId,
                                                        std::string& outNewLiveOrig) {
    outNewLiveSegId = 0;
    outNewLiveOrig.clear();
    if (completed.empty()) return false;

    auto segIt = segments_.end();
    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id == segId) { segIt = it; break; }
    }
    if (segIt == segments_.end()) return false;

    const bool wasActiveOpenSlot = !openTurnSegIds_.empty() && openTurnSegIds_[0] == segId;
    if (!isFinalJob && !wasActiveOpenSlot && !segIt->streaming) {
        return false;
    }
    const std::string prevSegOrig = segIt->original;
    const std::string fullWithMergedForCheck = wasActiveOpenSlot
        ? (openTurnMergedPrefix_.empty() ? openTurnRawText_ : (openTurnMergedPrefix_ + " " + openTurnRawText_))
        : prevSegOrig;
    const std::string uncommittedCheckSrc = (wasActiveOpenSlot && openTurnCommittedNormCps_ > 0)
        ? sliceUncommittedTurnTail(fullWithMergedForCheck, openTurnCommittedNormCps_, openTurnCommittedAnchor_)
        : fullWithMergedForCheck;
    if (!areCommittedLinesGroundedInSource(uncommittedCheckSrc, completed)) {
        return false;
    }
    const std::string commitAnchor = buildCommittedTurnAnchor(completed);

    // 1. Freeze `completed[0]` in-place on `segId` (same ID -> zero visual jump on screen!)
    segIt->original = completed[0].orig;
    segIt->translation = completed[0].trans;
    segIt->sameLanguage = completed[0].trans.empty();
    segIt->streaming = false;
    segIt->updatedAtMs = nowMs;

    // 2. Insert `completed[1..M-1]` cleanly right after `segId` as frozen finalized rows
    auto insertPos = std::next(segIt);
    for (size_t k = 1; k < completed.size(); ++k) {
        if (!hasCaptionSpokenToken(completed[k].orig)) continue;
        CaptionSegment frozen;
        frozen.id = nextId_++;
        frozen.original = completed[k].orig;
        frozen.translation = completed[k].trans;
        frozen.sameLanguage = completed[k].trans.empty();
        frozen.streaming = false;
        frozen.createdAtMs = nowMs;
        frozen.updatedAtMs = nowMs;
        insertPos = std::next(segments_.insert(insertPos, std::move(frozen)));
    }

    // 3. Handle remaining tail after `completed`:
    //    - Active open turn (live): advance turn cursor + anchor and open fresh live tail slot.
    //    - Finalized job: if model left a final tail outside `completed`, preserve it cleanly as a finalized row!
    if (wasActiveOpenSlot) {
        const std::string fullWithMerged = openTurnMergedPrefix_.empty()
            ? openTurnRawText_
            : (openTurnMergedPrefix_ + " " + openTurnRawText_);
        openTurnCommittedNormCps_ = advanceCommittedTurnCursor(
            fullWithMerged, openTurnCommittedNormCps_, completed);
        openTurnCommittedAnchor_ = commitAnchor;
        if (isFinalJob) {
            const std::string leftover = sliceUncommittedTurnTail(
                fullWithMerged, openTurnCommittedNormCps_, openTurnCommittedAnchor_);
            if (hasCaptionSpokenToken(leftover)) {
                CaptionSegment tailSeg;
                tailSeg.id = nextId_++;
                tailSeg.original = leftover;
                tailSeg.translation = liveSameLang ? std::string{} : liveTrans;
                tailSeg.sameLanguage = liveSameLang || liveTrans.empty();
                tailSeg.streaming = false;
                tailSeg.createdAtMs = nowMs;
                tailSeg.updatedAtMs = nowMs;
                segments_.insert(insertPos, std::move(tailSeg));
            }
            openTurnId_ = 0;
            openTurnHasNativeTranslation_ = false;
            openTurnRawText_.clear();
            openTurnMergedPrefix_.clear();
            openTurnMergedFromPrev_ = false;
            openTurnCommittedNormCps_ = 0;
            openTurnCommittedAnchor_.clear();
            openTurnSegIds_.clear();
            openTurnSegFinalized_.clear();
        } else {
            const std::string remTail = sliceUncommittedTurnTail(
                fullWithMerged, openTurnCommittedNormCps_, openTurnCommittedAnchor_);
            openTurnSegIds_.clear();
            openTurnSegFinalized_.clear();
            if (hasCaptionSpokenToken(remTail)) {
                CaptionSegment liveSeg;
                liveSeg.id = nextId_++;
                liveSeg.original = remTail;
                liveSeg.translation = liveSameLang ? std::string{} : liveTrans;
                liveSeg.sameLanguage = liveSameLang;
                liveSeg.streaming = true;
                liveSeg.createdAtMs = nowMs;
                liveSeg.updatedAtMs = nowMs;
                outNewLiveSegId = liveSeg.id;
                outNewLiveOrig = remTail;
                lastLlmSplitTailSegId_ = outNewLiveSegId;
                segments_.insert(insertPos, std::move(liveSeg));
                openTurnSegIds_.push_back(outNewLiveSegId);
                openTurnSegFinalized_.push_back(false);
            }
        }
    } else if (isFinalJob) {
        const size_t consumed = advanceCommittedTurnCursor(prevSegOrig, 0, completed);
        const std::string leftover = sliceUncommittedTurnTail(prevSegOrig, consumed, commitAnchor);
        if (hasCaptionSpokenToken(leftover)) {
            CaptionSegment tailSeg;
            tailSeg.id = nextId_++;
            tailSeg.original = leftover;
            tailSeg.translation = liveSameLang ? std::string{} : liveTrans;
            tailSeg.sameLanguage = liveSameLang || liveTrans.empty();
            tailSeg.streaming = false;
            tailSeg.createdAtMs = nowMs;
            tailSeg.updatedAtMs = nowMs;
            segments_.insert(insertPos, std::move(tailSeg));
        }
    }

    trimToLimit();
    lastActivityMs_ = nowMs;
    return true;
}

} // namespace hoverdict
