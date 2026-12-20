#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"

#include <algorithm>
#include <unordered_set>

namespace hoverdict {

namespace {

bool segmentsShareWordingContext(const std::string& oldText, const std::string& newText) {
    if (oldText.empty() || newText.empty()) return false;
    const std::string oldNorm = normalizeCaptionCompareKey(oldText);
    const std::string newNorm = normalizeCaptionCompareKey(newText);
    if (oldNorm.empty() || newNorm.empty()) return false;

    const bool cjk = isCjkDominantUtf8(oldText) || isCjkDominantUtf8(newText);
    const size_t minSub = cjk ? 2u : 4u;
    if (oldNorm.size() >= minSub && newNorm.find(oldNorm) != std::string::npos) return true;
    if (newNorm.size() >= minSub && oldNorm.find(newNorm) != std::string::npos) return true;

    const auto oldToks = extractCaptionMatchTokens(oldText);
    const auto newToks = extractCaptionMatchTokens(newText);
    if (oldToks.empty() || newToks.empty()) return false;

    std::unordered_set<std::string> oldSet;
    oldSet.reserve(oldToks.size());
    for (const auto& t : oldToks) {
        if (!t.norm.empty()) oldSet.insert(t.norm);
    }
    size_t shared = 0;
    for (const auto& t : newToks) {
        if (oldSet.find(t.norm) != oldSet.end()) ++shared;
    }
    const bool sameOpening = !oldToks.empty() && !newToks.empty() &&
                             (oldToks[0].norm == newToks[0].norm ||
                              areCaptionWordsFuzzyEchoEqual(oldToks[0].norm, newToks[0].norm));
    if (sameOpening && shared >= 1u) return true;
    return (shared >= 2u && shared * 2u >= oldToks.size());
}

// Language-agnostic exact duplicate guard for WebSocket reconnect replays on brand-new turns.
bool isExactRecentReconnectReplay(const std::deque<CaptionSegment>& segments,
                                  const std::string& candidate,
                                  uint64_t nowMs) {
    const std::string nCur = normalizeCaptionCompareKey(candidate);
    if (segments.empty() || nCur.empty()) return false;
    const size_t cps = countUtf8Codepoints(nCur);
    const bool longReplay = (cps >= 12u);
    if (longReplay) {
        size_t checked = 0;
        for (auto it = segments.rbegin(); it != segments.rend() && checked < 6u; ++it, ++checked) {
            if (normalizeCaptionCompareKey(it->original) == nCur) return true;
        }
        return false;
    }
    // Short replies ("Yes.", "Okay.", "真的吗？") naturally recur in conversation; suppress ONLY
    // an immediate back-to-back verbatim replay within 2.5 seconds (e.g. reconnect boundary).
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

    // 2. Guard against 1-frame transient prefix truncation flicker on live interims:
    //    if `!isFinal` and the entire new hypothesis is a strict prefix of what is already displayed
    //    in this open turn (dropping >= 4 normalized codepoints without editing earlier words), hold steady.
    if (!update.isFinal && !openTurnSegIds_.empty()) {
        std::string curTurnNorm;
        for (uint64_t sid : openTurnSegIds_) {
            if (const CaptionSegment* s = findById(sid)) {
                curTurnNorm += normalizeCaptionCompareKey(s->original);
            }
        }
        const std::string nextTurnNorm = normalizeCaptionCompareKey(effectiveText);
        const size_t curCps = countUtf8Codepoints(curTurnNorm);
        const size_t nextCps = countUtf8Codepoints(nextTurnNorm);
        if (curCps >= 8u && nextCps + 4u <= curCps &&
            !nextTurnNorm.empty() && curTurnNorm.compare(0, nextTurnNorm.size(), nextTurnNorm) == 0) {
            return changed;
        }
    }

    // 3. Split turn strictly on explicit model signals (`\n` line breaks + sentence-ending punctuation).
    //    For native simultaneous-translation updates (`hasNativeTranslation`), the adapter already
    //    emits 1 synchronized `(original, nativeTranslation)` unit per turnId, so keep it unified 1-to-1.
    std::vector<std::string> wantRows = update.hasNativeTranslation
        ? std::vector<std::string>{ effectiveText }
        : splitCaptionSentences(effectiveText);

    // Exact whole-row reconnect replay guard on brand-new turn open.
    if (openTurnSegIds_.empty() && !segments_.empty()) {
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
        } else if (openTurnSegIds_.empty()) {
            openTurnId_ = 0;
            openTurnHasNativeTranslation_ = false;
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
            if (rowLocked && !openTurnSegFinalized_[i]) {
                openTurnSegFinalized_[i] = true;
                seg->streaming = expectTranslation;
                seg->updatedAtMs = nowMs;
                outActions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, buildPriorDialogueContext(seg->id), seg->translation, /*isFinal=*/true
                });
                changed = true;
            }
            continue;
        }

        // In-place update with least focus reset: drop old translation only if wording is disjoint.
        if (!segmentsShareWordingContext(seg->original, targetText)) {
            seg->translation.clear();
        }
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
        const bool forceSpec = !dispatchFinal && (i + 1u < newM);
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
            created.updatedAtMs = nowMs;
            const uint64_t newSegId = created.id;
            segments_.push_back(std::move(created));
            trimToLimit();

            openTurnSegIds_.push_back(newSegId);
            openTurnSegFinalized_.push_back(rowLocked);
            if (!update.hasNativeTranslation) {
                const bool forceSpec = !rowLocked && (i + 1u < newM);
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
    openTurnSegIds_.clear();
    openTurnSegFinalized_.clear();
    for (auto& s : segments_) {
        s.streaming = false;
    }
}

} // namespace hoverdict
