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

bool isExactRecentReconnectReplay(const std::deque<CaptionSegment>& segments,
                                  const std::string& candidate,
                                  uint64_t nowMs) {
    const std::string nCur = normalizeCaptionCompareKey(candidate);
    if (segments.empty() || nCur.empty()) return false;
    const auto& last = segments.back();
    if (normalizeCaptionCompareKey(last.original) != nCur) return false;
    return nowMs > 0 && last.updatedAtMs > 0 && nowMs >= last.updatedAtMs && (nowMs - last.updatedAtMs) <= 2500ULL;
}

std::string joinCaptionParts(const std::string& a, const std::string& b) {
    const std::string ta = trimAscii(a);
    const std::string tb = trimAscii(b);
    if (ta.empty()) return tb;
    if (tb.empty()) return ta;
    if (isUnspacedCjkUtf8(tb)) return ta + tb;
    return ta + " " + tb;
}

std::string smoothPrefixForMergeJoin(std::string prefix) {
    prefix = trimAscii(prefix);
    if (!prefix.empty() && prefix.back() == '.' && (prefix.size() < 2 || prefix[prefix.size() - 2] != '.')) {
        prefix.pop_back();
        prefix = trimAscii(prefix);
    } else if (prefix.size() >= 3 && prefix.compare(prefix.size() - 3, 3, "\xE3\x80\x82") == 0) {
        prefix.erase(prefix.size() - 3);
        prefix = trimAscii(prefix);
    }
    return prefix;
}

std::string joinHeldTranslations(const std::vector<CaptionCommittedLine>& lines, const std::string& tailT) {
    std::string acc;
    for (const auto& ln : lines) acc = joinCaptionParts(acc, ln.trans);
    return joinCaptionParts(acc, tailT);
}

} // namespace

std::string CaptionReconciler::withActiveMergedTurnPrefix(uint64_t turnId, const std::string& probe) const {
    return (openTurnId_ != 0 && (turnId == 0 || turnId == openTurnId_) &&
            openTurnMergedFromPrev_ && !openTurnMergedPrefix_.empty())
        ? joinCaptionParts(openTurnMergedPrefix_, probe)
        : probe;
}

std::string CaptionReconciler::sliceOpenTurnUncommitted(const std::string& fullWithMerged) const {
    if (openTurnCommittedNormCps_ == 0 && openTurnCommittedPrefix_.empty()) return fullWithMerged;
    const size_t cut = openTurnCommittedPrefix_.size();
    if (cut > 0 && fullWithMerged.size() >= cut &&
        fullWithMerged.compare(0, cut, openTurnCommittedPrefix_) == 0) {
        if (cut == fullWithMerged.size()) return {};
        const unsigned char prevCh = static_cast<unsigned char>(openTurnCommittedPrefix_.back());
        const bool prevBoundary = (prevCh <= 0x20u || prevCh == '.' || prevCh == ',' || prevCh == '?' ||
                                   prevCh == '!' || prevCh == ';' || prevCh == ':' || prevCh == '"' || prevCh == ')');
        size_t probe = cut;
        const uint32_t nextCp = decodeUtf8Codepoint(fullWithMerged, probe);
        if (prevBoundary || nextCp <= 0x20u || isUnspacedScriptCp(nextCp) || !isUnicodeLetterCp(nextCp)) {
            return trimAscii(fullWithMerged.substr(cut));
        }
    }
    std::string liveTailHint;
    if (openTurnSegIds_.size() == 1u) liveTailHint = segmentOriginal(openTurnSegIds_[0]);
    return sliceUncommittedTurnTail(fullWithMerged, openTurnCommittedNormCps_, openTurnCommittedAnchor_, liveTailHint);
}

void CaptionReconciler::commitOpenTurnPrefixBytes(const std::string& fullWithMerged, size_t cutByte) {
    const size_t clamped = std::min(cutByte, fullWithMerged.size());
    openTurnCommittedPrefix_ = fullWithMerged.substr(0, clamped);
    openTurnCommittedNormCps_ = countUtf8Codepoints(normalizeCaptionCompareKey(openTurnCommittedPrefix_));
    openTurnCommittedAnchor_ = buildCommittedTurnAnchor({ { openTurnCommittedPrefix_, {} } });
}

bool CaptionReconciler::applyTurnUpdate(const CaptionTurnUpdate& update,
                                        uint64_t nowMs,
                                        bool expectTranslation,
                                        std::vector<RealtimeSegmentAction>& outActions,
                                        const std::string& glossary,
                                        bool confirmedSameLanguage) {
    outActions.clear();
    bool changed = false;

    if (update.turnId != 0 && openTurnId_ != 0 && update.turnId != openTurnId_) {
        auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
        for (auto& act : sealed) outActions.push_back(std::move(act));
        if (!sealed.empty()) changed = true;
    }

    if (update.retractOpenTurn) {
        if (openTurnId_ != 0 && rollbackOpenTurn(false, nowMs, !update.hasNativeTranslation, outActions)) {
            changed = true;
        } else if (openTurnId_ != 0) {
            resetOpenTurnState();
        }
        if (changed) lastActivityMs_ = nowMs;
        return changed;
    }

    const std::string& activeGlossary = (openTurnId_ != 0) ? openTurnGlossary_ : glossary;
    std::string cleanFull = sanitizeCaptionTranscript(
        update.fullText, /*streamingPartial=*/!update.isFinal, /*isTranslation=*/false, /*preserveNewlines=*/true);
    std::string cleanStable = sanitizeCaptionTranscript(
        update.stablePrefix, /*streamingPartial=*/false, /*isTranslation=*/false, /*preserveNewlines=*/true);
    if (!activeGlossary.empty()) {
        cleanFull = applyGlossaryAsrTrapRepairs(cleanFull, activeGlossary);
        if (!cleanStable.empty()) cleanStable = applyGlossaryAsrTrapRepairs(cleanStable, activeGlossary);
    }

    // If a delayed server FINAL concatenates the immediately preceding finalized turn (including 1-3 split rows)
    // verbatim at the front of this turn (`prev + cur`), strip that exact prior-turn prefix cleanly!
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
            std::string accNorm;
            size_t bestPrefixBytes = 0;
            uint64_t refTs = nowMs;
            for (size_t k = 0; k < 3u && prevEndIdx > k; ++k) {
                const CaptionSegment& candSeg = segments_[prevEndIdx - 1u - k];
                if (isOpenTurnSegment(candSeg.id) || candSeg.original.empty()) break;
                if (refTs > 0 && candSeg.updatedAtMs > 0 &&
                    (refTs < candSeg.updatedAtMs || (refTs - candSeg.updatedAtMs) > 4000ULL)) break;
                if (candSeg.updatedAtMs > 0) refTs = candSeg.updatedAtMs;
                const std::string nSeg = normalizeCaptionCompareKey(candSeg.original);
                if (nSeg.empty()) break;
                accNorm = nSeg + accNorm;
                if (accNorm.size() >= 12u && nCur.size() > accNorm.size() &&
                    nCur.compare(0, accNorm.size(), accNorm) == 0) {
                    bestPrefixBytes = accNorm.size();
                }
            }
            if (bestPrefixBytes > 0) {
                const std::string stripped = sliceUncommittedTurnTail(
                    cleanFull, countUtf8Codepoints(nCur.substr(0, bestPrefixBytes)),
                    buildCommittedTurnAnchor({ { lastPrev.original, {} } }));
                if (!stripped.empty()) cleanFull = stripped;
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
        if (update.isFinal) {
            auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
            for (auto& act : sealed) outActions.push_back(std::move(act));
            if (!sealed.empty()) changed = true;
        }
        return changed;
    }

    if (openTurnId_ == 0) {
        openTurnId_ = (update.turnId != 0) ? update.turnId : ++syntheticTurnSeq_;
        openTurnGlossary_ = glossary;
        // Same-language pause-split continuation: when Stage-2 LLM is bypassed, seamlessly extend a short
        // recent unpunctuated `sameLanguage` fragment in-place (preserving its segment ID -> zero jump/blink).
        if (confirmedSameLanguage && !update.hasNativeTranslation && update.atomicTurnRow &&
            openTurnSegIds_.empty() && openTurnCommittedNormCps_ == 0 && !segments_.empty() &&
            !isExactRecentReconnectReplay(segments_, cleanFull, nowMs)) {
            const CaptionSegment& prev = segments_.back();
            if (!prev.streaming && prev.sameLanguage && prev.translation.empty() &&
                hasCaptionSpokenToken(prev.original) && !hasTerminalSentenceCloser(prev.original) &&
                nowMs > 0 && prev.updatedAtMs > 0 && nowMs >= prev.updatedAtMs && (nowMs - prev.updatedAtMs) <= 2000ULL) {
                const bool cjk = isUnspacedCjkUtf8(prev.original) || isUnspacedCjkUtf8(cleanFull);
                const size_t prevCps = countUtf8Codepoints(normalizeCaptionCompareKey(prev.original));
                if (prevCps <= (cjk ? 32u : 90u)) {
                    const auto preview = splitCaptionSentences(joinCaptionParts(prev.original, cleanFull));
                    if (!preview.empty() &&
                        countUtf8Codepoints(normalizeCaptionCompareKey(preview.front())) <= (cjk ? 56u : 160u)) {
                        openTurnMergedPrevId_ = prev.id;
                        openTurnMergedOrig_ = prev.original;
                        openTurnMergedPrevTrans_ = prev.translation;
                        openTurnMergedPrefix_ = prev.original;
                        openTurnMergedFromPrev_ = true;
                        openTurnSegIds_.push_back(prev.id);
                        openTurnSegFinalized_.push_back(false);
                    }
                }
            }
        }
    }
    openTurnHasNativeTranslation_ = update.hasNativeTranslation;
    openTurnAtomic_ = update.atomicTurnRow && !update.hasNativeTranslation;

    bool autoReleasedHeldSplit = false;
    std::vector<std::string> wantRows;
    if (update.hasNativeTranslation) {
        wantRows.push_back(cleanFull);
    } else if (update.atomicTurnRow) {
        // Defense-in-depth: if an ASR server silently resets `fullText` to a brand-new utterance
        // (sharing neither our committed anchor nor our prior turn opening), seal the stale open turn
        // instead of black-holing the new speech — regardless of relative length!
        if (openTurnCommittedNormCps_ > 0) {
            const std::string fullProbe = openTurnMergedPrefix_.empty()
                ? cleanFull : joinCaptionParts(openTurnMergedPrefix_, cleanFull);
            const std::string probeNorm = normalizeCaptionCompareKey(fullProbe);
            const bool anchorMissing = openTurnCommittedAnchor_.empty() ||
                                       (probeNorm.find(openTurnCommittedAnchor_) == std::string::npos);
            if (anchorMissing) {
                const bool unrelatedNewUtterance = isUnrelatedTurnRewrite(openTurnRawText_, cleanFull);
                const size_t shortSlack = std::max<size_t>(12u, openTurnCommittedNormCps_ / 5u);
                const bool muchShorter = (countUtf8Codepoints(probeNorm) + shortSlack < openTurnCommittedNormCps_);
                if (unrelatedNewUtterance || muchShorter) {
                    if (update.isFinal && update.turnId != 0 && update.turnId == openTurnId_) {
                        if (rollbackOpenTurn(true, nowMs, true, outActions)) changed = true;
                    } else {
                        auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
                        for (auto& act : sealed) outActions.push_back(std::move(act));
                        if (!sealed.empty()) changed = true;
                        openTurnId_ = (update.turnId != 0) ? update.turnId : ++syntheticTurnSeq_;
                        openTurnAtomic_ = true;
                        openTurnGlossary_ = glossary;
                        if (!openTurnGlossary_.empty()) {
                            cleanFull = applyGlossaryAsrTrapRepairs(
                                sanitizeCaptionTranscript(update.fullText, !update.isFinal, false, true), openTurnGlossary_);
                        }
                    }
                }
            }
        }
        if (!update.isFinal) {
            if (!openTurnRawText_.empty() && openTurnRawText_ != cleanFull) {
                openTurnPrevRawText_ = openTurnRawText_;
            } else if (update.speakerPaused && openTurnRawText_ == cleanFull && !cleanFull.empty()) {
                // Settled pause on unchanged text counts as confirmed for LA-2 split readiness.
                openTurnPrevRawText_ = openTurnRawText_;
            }
        }
        openTurnRawText_ = cleanFull;

        // 0ms auto-release of any LA-2 held split once `openTurnPrevRawText_` confirms it (e.g. next frame or speakerPaused)!
        if (!update.isFinal && !openTurnHeldSplit_.empty() && openTurnSegIds_.size() == 1u) {
            auto heldLines = std::move(openTurnHeldSplit_);
            std::string heldTrans = std::move(openTurnHeldLiveTrans_);
            const bool heldSame = openTurnHeldLiveSameLang_;
            openTurnHeldSplit_.clear();
            openTurnHeldLiveTrans_.clear();
            openTurnHeldLiveSameLang_ = false;
            const uint64_t oldSegId = openTurnSegIds_[0];
            uint64_t newLiveId = 0;
            std::string newLiveOrig;
            if (applyModelCommittedSplitAndLive(oldSegId, heldLines, heldTrans, heldSame,
                                                /*isFinalJob=*/false, nowMs, newLiveId, newLiveOrig) &&
                newLiveId != oldSegId) {
                outActions.push_back(RealtimeSegmentAction{ oldSegId, {}, {}, {}, /*isFinal=*/true, /*cancelOnly=*/true });
                autoReleasedHeldSplit = true;
                changed = true;
            }
        }

        const std::string fullWithMerged = openTurnMergedPrefix_.empty()
            ? openTurnRawText_ : joinCaptionParts(openTurnMergedPrefix_, openTurnRawText_);
        std::string tailText = sliceOpenTurnUncommitted(fullWithMerged);
        if (hasCaptionSpokenToken(tailText)) {
            if (confirmedSameLanguage || openTurnSegIds_.size() > 1u) {
                wantRows = splitCaptionSentences(tailText);
                // On speculative same-language interims, avoid spawning a phantom new row from a
                // tentative trailing `。` followed by a tiny fragment (which Gemini frequently revises
                // to `,` 300ms later, causing a visible row pop-in/pop-out flash).
                if (!update.isFinal && confirmedSameLanguage && wantRows.size() > 1u) {
                    const size_t minStableRows = std::max<size_t>(1u, openTurnSegIds_.size());
                    while (wantRows.size() > minStableRows) {
                        const std::string& tailRow = wantRows.back();
                        const bool cjkTail = isUnspacedCjkUtf8(tailRow);
                        const size_t tailCps = countUtf8Codepoints(normalizeCaptionCompareKey(tailRow));
                        const bool tailDone = hasTerminalSentenceCloser(tailRow);
                        const size_t reqCps = (tailDone || update.speakerPaused)
                            ? (cjkTail ? 4u : 10u) : (cjkTail ? 6u : 18u);
                        if (tailCps >= reqCps) break;
                        const std::string last = std::move(wantRows.back());
                        wantRows.pop_back();
                        wantRows.back() = joinCaptionParts(wantRows.back(), last);
                    }
                }
            } else {
                wantRows.push_back(std::move(tailText));
            }
        }
    } else {
        wantRows = splitCaptionSentences(cleanFull);
    }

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
        // Retracted empty tail (e.g. ASR retracted a filler after a live split): discard dangling unfinalized slots!
        std::vector<uint64_t> staleUnfinalized;
        for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
            if (i >= openTurnSegFinalized_.size() || !openTurnSegFinalized_[i]) {
                staleUnfinalized.push_back(openTurnSegIds_[i]);
            }
        }
        for (uint64_t dropId : staleUnfinalized) {
            discardSegment(dropId);
            if (!update.hasNativeTranslation) {
                outActions.push_back(RealtimeSegmentAction{ dropId, {}, {}, {}, /*isFinal=*/true, /*cancelOnly=*/true });
            }
            changed = true;
        }
        if (update.isFinal || (openTurnSegIds_.empty() && openTurnCommittedNormCps_ == 0)) {
            resetOpenTurnState();
        }
        if (changed) lastActivityMs_ = nowMs;
        return changed;
    }

    size_t stableNormCps = 0;
    if (!cleanStable.empty()) {
        stableNormCps = countUtf8Codepoints(normalizeCaptionCompareKey(cleanStable));
    }

    std::vector<std::string> wantNativeTransRows;
    if (update.hasNativeTranslation) {
        const std::string cleanTrans = sanitizeCaptionTranscript(
            update.nativeTranslation, /*streamingPartial=*/!update.isFinal, /*isTranslation=*/true, /*preserveNewlines=*/true);
        if (!cleanTrans.empty()) wantNativeTransRows.push_back(cleanTrans);
    }

    const size_t oldK = openTurnSegIds_.size();
    const size_t newM = wantRows.size();
    if (openTurnSegFinalized_.size() < oldK) openTurnSegFinalized_.resize(oldK, false);

    // If a non-atomic turn collapsed rows back down (e.g. "Wait. What?" -> "Wait, what?"),
    // unlock the tail slot so subsequent interims stay speculative instead of firing FINAL on every frame.
    if (!update.isFinal && newM < oldK && newM > 0) {
        openTurnSegFinalized_[newM - 1u] = false;
    }

    const bool sameLangInvalidated =
        expectTranslation && !confirmedSameLanguage && openTurnHadNonExpectOrConfirmedSame_;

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

        const bool rowInvalidated = sameLangInvalidated &&
                                    (i + 1u == newM || !update.detectedLanguageCode.empty());
        if (openTurnSegFinalized_[i] && rowLocked) {
            if (rowInvalidated && seg->sameLanguage && seg->translation.empty()) {
                seg->sameLanguage = false; seg->streaming = true; seg->updatedAtMs = nowMs;
                outActions.push_back(RealtimeSegmentAction{ seg->id, seg->original, buildPriorDialogueContext(seg->id), {}, true });
                changed = true;
            }
            continue;
        }

        if (seg->original == targetText) {
            if (rowInvalidated && seg->sameLanguage && seg->translation.empty()) {
                seg->sameLanguage = false; seg->streaming = true; seg->updatedAtMs = nowMs;
                outActions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, buildPriorDialogueContext(seg->id), {}, rowLocked || openTurnSegFinalized_[i], false, !rowLocked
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
                outActions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, buildPriorDialogueContext(seg->id), seg->translation, /*isFinal=*/true
                });
                changed = true;
            } else if (!rowLocked && !openTurnSegFinalized_[i] && expectTranslation &&
                       (((i + 1u == oldK) && (newM > oldK)) || update.speakerPaused ||
                        (autoReleasedHeldSplit && (seg->translation.empty() || openTurnPrevRawText_ != openTurnRawText_) && !seg->sameLanguage))) {
                const bool forceNow = ((i + 1u == oldK) && (newM > oldK)) || update.speakerPaused || seg->translation.empty();
                outActions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, buildPriorDialogueContext(seg->id), seg->translation,
                    /*isFinal=*/false, /*cancelOnly=*/false, /*forceSpeculative=*/forceNow
                });
                changed = true;
            }
            continue;
        }

        const bool wasSameLang = seg->sameLanguage;
        seg->original = targetText;
        // Preserve Stage-2-confirmed `sameLanguage = true` (bold primary style) across subsequent interims
        // while Stage-2 re-checks the extended text — prevents BOLD <-> UNBOLD blinking on borderline
        // mixed-language sentences (`updateSegmentTranslation` atomically clears `sameLanguage` if a
        // real translation actually arrives, while `sameLangInvalidated` still flips immediately on a
        // newly detected code-switch!).
        if (expectTranslation && seg->translation.empty() &&
            (sameLangInvalidated || !update.detectedLanguageCode.empty())) {
            seg->sameLanguage = false;
        }
        seg->streaming = rowLocked ? expectTranslation : true;
        seg->updatedAtMs = nowMs;

        const bool splitFromTail = (newM > oldK && i + 1u == oldK);
        const bool dispatchFinal = rowLocked || openTurnSegFinalized_[i];
        openTurnSegFinalized_[i] = dispatchFinal;
        const bool forceSpec = !dispatchFinal && ((i + 1u < newM) || update.speakerPaused || wasSameLang);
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
                created.sameLanguage = (update.isFinal || confirmedSameLanguage) && created.translation.empty();
                created.streaming = !rowLocked;
            } else if (confirmedSameLanguage) {
                created.sameLanguage = true;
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
            if (!update.hasNativeTranslation && !confirmedSameLanguage) {
                const bool forceSpec = !rowLocked && ((i + 1u < newM) || update.speakerPaused);
                outActions.push_back(RealtimeSegmentAction{
                    newSegId, targetText, buildPriorDialogueContext(newSegId), {}, rowLocked, false, forceSpec
                });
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

    if (update.isFinal) resetOpenTurnState();
    else openTurnHadNonExpectOrConfirmedSame_ = !expectTranslation || confirmedSameLanguage;
    if (changed) lastActivityMs_ = nowMs;
    return changed;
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
                                                   bool& outFoldedIntoPrev,
                                                   std::string* outRejectReason) {
    auto reject = [&](const char* why) -> bool {
        if (outRejectReason) *outRejectReason = why;
        return false;
    };
    outNewLiveSegId = 0;
    outNewLiveOrig.clear();
    outFoldedIntoPrev = false;
    if (segId == 0 || prevSegId == 0 || mergedAndCommitted.empty()) return reject("empty");

    auto segIt = segments_.end();
    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id == segId) { segIt = it; break; }
    }
    if (segIt == segments_.end() || segIt == segments_.begin()) return reject("seg_missing");
    auto prevIt = std::prev(segIt);
    if (prevIt->id != prevSegId) return reject("prev_id_changed");

    // CRITICAL invariant: a speculative (!isFinalJob) merge can ONLY apply while `segId` is STILL
    // the single unfinalized atomic open-turn slot.
    const bool isAtomicLiveOpenSlot =
        openTurnAtomic_ && openTurnSegIds_.size() == 1u && openTurnSegIds_[0] == segId &&
        (openTurnSegFinalized_.empty() || !openTurnSegFinalized_[0]);
    if (!isFinalJob && !isAtomicLiveOpenSlot) return reject("not_open_slot");

    const std::string normPrev = normalizeCaptionCompareKey(prevIt->original);
    if (normPrev.empty() || normPrev != normalizeCaptionCompareKey(expectedPrevOrig)) return reject("prev_orig_changed");

    const std::string normL0 = normalizeCaptionCompareKey(mergedAndCommitted[0].orig);
    const bool coversPrev = doesLineCoverPrevPrefix(prevIt->original, mergedAndCommitted[0].orig);
    const bool extendsPastPrev = (normL0.size() > normPrev.size()) || (mergedAndCommitted.size() >= 2u);
    if (!coversPrev || !extendsPastPrev) return reject("l0_missing_prev");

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

    // For live multi-line merges, progressively confirm leading lines after L0 + keep a non-empty live tail!
    std::vector<CaptionCommittedLine> effCommitted = mergedAndCommitted;
    std::string effLiveTrans = liveTrans;
    bool effLiveSameLang = liveSameLang;
    if (!isFinalJob && isAtomicLiveOpenSlot && effCommitted.size() >= 2u) {
        const size_t totalProbeCps = advanceCommittedTurnCursor(combinedRaw, 0, effCommitted);
        const std::string fullProbeTail = sliceUncommittedTurnTail(
            combinedRaw, totalProbeCps, buildCommittedTurnAnchor(effCommitted));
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
            const size_t pCps = advanceCommittedTurnCursor(combinedRaw, 0, effCommitted);
            const std::string pTail = sliceUncommittedTurnTail(combinedRaw, pCps, buildCommittedTurnAnchor(effCommitted));
            if (hasCaptionSpokenToken(pTail)) break;
            effLiveTrans = joinCaptionParts(effCommitted.back().trans, effLiveSameLang ? std::string{} : effLiveTrans);
            effLiveSameLang = effLiveTrans.empty();
            effCommitted.pop_back();
        }
    }

    // Freeze `effCommitted[0]` onto `prevIt` in-place, then reflow remaining lines on `segIt`.
    prevIt->original = effCommitted[0].orig;
    prevIt->translation = effCommitted[0].trans;
    prevIt->sameLanguage = effCommitted[0].trans.empty();
    prevIt->streaming = false;
    prevIt->mergedFromPrev = true;
    prevIt->updatedAtMs = nowMs;

    const size_t totalConsumedCps = advanceCommittedTurnCursor(combinedRaw, 0, effCommitted);
    const size_t cutByte = findUncommittedTurnTailByteOffset(
        combinedRaw, totalConsumedCps, buildCommittedTurnAnchor(effCommitted));
    const std::string remTail = (cutByte < combinedRaw.size()) ? trimAscii(combinedRaw.substr(cutByte)) : std::string{};

    if (effCommitted.size() == 1u) {
        if (hasCaptionSpokenToken(remTail)) {
            segIt->original = remTail;
            segIt->translation = effLiveSameLang ? std::string{} : effLiveTrans;
            segIt->sameLanguage = effLiveSameLang;
            segIt->streaming = (!isFinalJob && isAtomicLiveOpenSlot);
            segIt->splitTail = true;
            segIt->updatedAtMs = nowMs;
            if (isFinalJob && effLiveTrans.empty() && !effLiveSameLang) {
                outNewLiveSegId = segIt->id;
                outNewLiveOrig = remTail;
            }
            if (isAtomicLiveOpenSlot) {
                if (isFinalJob) {
                    resetOpenTurnState();
                } else {
                    openTurnMergedPrefix_ = smoothPrev;
                    openTurnMergedFromPrev_ = true;
                    commitOpenTurnPrefixBytes(combinedRaw, cutByte);
                    outNewLiveSegId = segIt->id;
                    outNewLiveOrig = remTail;
                }
            }
        } else {
            segments_.erase(segIt);
            outFoldedIntoPrev = true;
            if (isAtomicLiveOpenSlot) {
                if (isFinalJob) {
                    resetOpenTurnState();
                } else {
                    // Turn is still live! Keep it open on `prevIt` so the next ASR frame extends smoothly.
                    prevIt->streaming = true;
                    openTurnMergedPrefix_ = smoothPrev;
                    openTurnMergedFromPrev_ = true;
                    openTurnSegIds_[0] = prevIt->id;
                    outNewLiveSegId = prevIt->id;
                    outNewLiveOrig = prevIt->original;
                }
            } else {
                eraseOpenSlotId(segId);
            }
        }
    } else {
        const uint64_t frozenSeg1Id = segIt->id;
        segIt->original = effCommitted[1].orig;
        segIt->translation = effCommitted[1].trans;
        segIt->sameLanguage = effCommitted[1].trans.empty();
        segIt->streaming = false;
        segIt->updatedAtMs = nowMs;
        if (!isFinalJob && isAtomicLiveOpenSlot) openTurnCommittedSegIds_.push_back(frozenSeg1Id);
        auto insertPos = std::next(segIt);
        for (size_t k = 2; k < effCommitted.size(); ++k) {
            if (!hasCaptionSpokenToken(effCommitted[k].orig)) continue;
            CaptionSegment frozen;
            frozen.id = nextId_++;
            frozen.original = effCommitted[k].orig;
            frozen.translation = effCommitted[k].trans;
            frozen.sameLanguage = effCommitted[k].trans.empty();
            frozen.streaming = false;
            frozen.createdAtMs = frozen.updatedAtMs = nowMs;
            if (!isFinalJob && isAtomicLiveOpenSlot) openTurnCommittedSegIds_.push_back(frozen.id);
            insertPos = std::next(segments_.insert(insertPos, std::move(frozen)));
        }
        if (isAtomicLiveOpenSlot) {
            if (isFinalJob) {
                if (hasCaptionSpokenToken(remTail)) {
                    CaptionSegment tailSeg;
                    tailSeg.id = nextId_++;
                    tailSeg.original = remTail;
                    tailSeg.translation = effLiveSameLang ? std::string{} : effLiveTrans;
                    tailSeg.sameLanguage = effLiveSameLang;
                    tailSeg.streaming = false;
                    tailSeg.createdAtMs = tailSeg.updatedAtMs = nowMs;
                    if (effLiveTrans.empty() && !effLiveSameLang) { outNewLiveSegId = tailSeg.id; outNewLiveOrig = remTail; }
                    segments_.insert(insertPos, std::move(tailSeg));
                }
                resetOpenTurnState();
            } else {
                openTurnMergedPrefix_ = smoothPrev;
                openTurnMergedFromPrev_ = true;
                commitOpenTurnPrefixBytes(combinedRaw, cutByte);
                openTurnSegIds_.clear();
                openTurnSegFinalized_.clear();
                if (hasCaptionSpokenToken(remTail)) {
                    CaptionSegment liveSeg;
                    liveSeg.id = nextId_++;
                    liveSeg.original = remTail;
                    liveSeg.translation = effLiveSameLang ? std::string{} : effLiveTrans;
                    liveSeg.sameLanguage = effLiveSameLang;
                    liveSeg.streaming = liveSeg.splitTail = true;
                    liveSeg.createdAtMs = liveSeg.updatedAtMs = nowMs;
                    outNewLiveSegId = liveSeg.id;
                    outNewLiveOrig = remTail;
                    segments_.insert(insertPos, std::move(liveSeg));
                    openTurnSegIds_.push_back(outNewLiveSegId);
                    openTurnSegFinalized_.push_back(false);
                }
            }
        } else if (isFinalJob && hasCaptionSpokenToken(remTail)) {
            CaptionSegment tailSeg;
            tailSeg.id = nextId_++;
            tailSeg.original = remTail;
            tailSeg.translation = effLiveSameLang ? std::string{} : effLiveTrans;
            tailSeg.sameLanguage = effLiveSameLang;
            tailSeg.streaming = false;
            tailSeg.createdAtMs = tailSeg.updatedAtMs = nowMs;
            if (effLiveTrans.empty() && !effLiveSameLang) { outNewLiveSegId = tailSeg.id; outNewLiveOrig = remTail; }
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
                                                        std::string& outNewLiveOrig,
                                                        std::string* outRejectReason) {
    auto reject = [&](const char* why) -> bool {
        if (outRejectReason) *outRejectReason = why;
        return false;
    };
    outNewLiveSegId = 0;
    outNewLiveOrig.clear();
    if (completed.empty()) return reject("empty");

    auto segIt = segments_.end();
    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id == segId) { segIt = it; break; }
    }
    if (segIt == segments_.end()) return reject("seg_missing");

    // Distinguish atomic single-row live slot vs non-atomic live segment vs finalized post-hoc split!
    const bool isAtomicLiveOpenSlot =
        openTurnAtomic_ && openTurnSegIds_.size() == 1u && openTurnSegIds_[0] == segId &&
        (openTurnSegFinalized_.empty() || !openTurnSegFinalized_[0]);
    const bool isNonAtomicLiveSeg = !isAtomicLiveOpenSlot && !openTurnAtomic_ && isOpenTurnUnfinalizedSegment(segId);
    if (!isFinalJob && !isAtomicLiveOpenSlot && !isNonAtomicLiveSeg) return reject("not_open_slot");

    const std::string prevSegOrig = segIt->original;
    const std::string fullWithMerged = isAtomicLiveOpenSlot
        ? (openTurnMergedPrefix_.empty() ? openTurnRawText_ : joinCaptionParts(openTurnMergedPrefix_, openTurnRawText_))
        : prevSegOrig;
    const std::string uncommittedCheckSrc = isAtomicLiveOpenSlot
        ? sliceOpenTurnUncommitted(fullWithMerged)
        : fullWithMerged;
    if (!areCommittedLinesGroundedInSource(uncommittedCheckSrc, completed)) return reject("ungrounded");

    if (!isFinalJob && isNonAtomicLiveSeg) {
        // Non-atomic live turn (e.g. OpenAI Realtime): preview joined translation in-place and split cleanly on FINAL!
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
    }

    std::vector<CaptionCommittedLine> effCompleted = completed;
    std::string effLiveTrans = liveTrans;
    bool effLiveSameLang = liveSameLang;

    if (!isFinalJob && isAtomicLiveOpenSlot) {
        const std::string prevFull = openTurnMergedPrefix_.empty()
            ? openTurnPrevRawText_ : joinCaptionParts(openTurnMergedPrefix_, openTurnPrevRawText_);
        const std::string prevUncommitted = sliceOpenTurnUncommitted(prevFull);
        const size_t fullAfterAllCps = advanceCommittedTurnCursor(
            fullWithMerged, openTurnCommittedNormCps_, effCompleted);
        const std::string fullTailAfterAll = sliceUncommittedTurnTail(
            fullWithMerged, fullAfterAllCps, buildCommittedTurnAnchor(effCompleted));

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
            const size_t probeNextCps = advanceCommittedTurnCursor(
                fullWithMerged, openTurnCommittedNormCps_, effCompleted);
            const std::string probeTail = sliceUncommittedTurnTail(
                fullWithMerged, probeNextCps, buildCommittedTurnAnchor(effCompleted));
            if (hasCaptionSpokenToken(probeTail)) break;
            if (effCompleted.size() == 1u) {
                holdInPlace = true;
                break;
            }
            effLiveTrans = joinCaptionParts(effCompleted.back().trans, effLiveSameLang ? std::string{} : effLiveTrans);
            effLiveSameLang = effLiveTrans.empty();
            effCompleted.pop_back();
        }
        if (holdInPlace) {
            openTurnHeldSplit_ = completed;
            openTurnHeldLiveTrans_ = liveTrans;
            openTurnHeldLiveSameLang_ = liveSameLang;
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
        }
        openTurnHeldSplit_.clear();
        openTurnHeldLiveTrans_.clear();
        openTurnHeldLiveSameLang_ = false;
    }

    const std::string commitAnchor = buildCommittedTurnAnchor(effCompleted);

    // 1. Freeze `effCompleted[0]` in-place on `segId` (same ID -> zero visual jump on screen)
    segIt->original = effCompleted[0].orig;
    segIt->translation = effCompleted[0].trans;
    segIt->sameLanguage = effCompleted[0].trans.empty();
    segIt->streaming = false;
    segIt->updatedAtMs = nowMs;
    if (!isFinalJob && isAtomicLiveOpenSlot) openTurnCommittedSegIds_.push_back(segId);

    // 2. Insert `effCompleted[1..M-1]` cleanly right after `segId` as frozen finalized rows
    auto insertPos = std::next(segIt);
    for (size_t k = 1; k < effCompleted.size(); ++k) {
        if (!hasCaptionSpokenToken(effCompleted[k].orig)) continue;
        CaptionSegment frozen;
        frozen.id = nextId_++;
        frozen.original = effCompleted[k].orig;
        frozen.translation = effCompleted[k].trans;
        frozen.sameLanguage = effCompleted[k].trans.empty();
        frozen.streaming = false;
        frozen.createdAtMs = frozen.updatedAtMs = nowMs;
        if (!isFinalJob && isAtomicLiveOpenSlot) openTurnCommittedSegIds_.push_back(frozen.id);
        insertPos = std::next(segments_.insert(insertPos, std::move(frozen)));
    }

    // 3. Handle remaining tail after `effCompleted` via concrete byte cut inside Stage-1's buffer
    if (isAtomicLiveOpenSlot) {
        const size_t targetCps = advanceCommittedTurnCursor(
            fullWithMerged, openTurnCommittedNormCps_, effCompleted);
        const size_t cutByte = findUncommittedTurnTailByteOffset(
            fullWithMerged, targetCps, commitAnchor);
        const std::string remTail = (cutByte < fullWithMerged.size())
            ? trimAscii(fullWithMerged.substr(cutByte)) : std::string{};
        if (isFinalJob) {
            if (hasCaptionSpokenToken(remTail)) {
                CaptionSegment tailSeg;
                tailSeg.id = nextId_++;
                tailSeg.original = remTail;
                tailSeg.translation = effLiveSameLang ? std::string{} : effLiveTrans;
                tailSeg.sameLanguage = effLiveSameLang;
                tailSeg.streaming = false;
                tailSeg.createdAtMs = tailSeg.updatedAtMs = nowMs;
                if (effLiveTrans.empty() && !effLiveSameLang) { outNewLiveSegId = tailSeg.id; outNewLiveOrig = remTail; }
                segments_.insert(insertPos, std::move(tailSeg));
            }
            resetOpenTurnState();
        } else {
            commitOpenTurnPrefixBytes(fullWithMerged, cutByte);
            openTurnSegIds_.clear();
            openTurnSegFinalized_.clear();
            if (hasCaptionSpokenToken(remTail)) {
                CaptionSegment liveSeg;
                liveSeg.id = nextId_++;
                liveSeg.original = remTail;
                liveSeg.translation = effLiveSameLang ? std::string{} : effLiveTrans;
                liveSeg.sameLanguage = effLiveSameLang;
                liveSeg.streaming = liveSeg.splitTail = true;
                liveSeg.createdAtMs = liveSeg.updatedAtMs = nowMs;
                outNewLiveSegId = liveSeg.id;
                outNewLiveOrig = remTail;
                segments_.insert(insertPos, std::move(liveSeg));
                openTurnSegIds_.push_back(outNewLiveSegId);
                openTurnSegFinalized_.push_back(false);
            }
        }
    } else if (isFinalJob) {
        const size_t consumed = advanceCommittedTurnCursor(prevSegOrig, 0, effCompleted);
        const std::string leftover = sliceUncommittedTurnTail(prevSegOrig, consumed, commitAnchor);
        if (hasCaptionSpokenToken(leftover)) {
            CaptionSegment tailSeg;
            tailSeg.id = nextId_++;
            tailSeg.original = leftover;
            tailSeg.translation = effLiveSameLang ? std::string{} : effLiveTrans;
            tailSeg.sameLanguage = effLiveSameLang;
            tailSeg.streaming = false;
            tailSeg.createdAtMs = tailSeg.updatedAtMs = nowMs;
            if (effLiveTrans.empty() && !effLiveSameLang) { outNewLiveSegId = tailSeg.id; outNewLiveOrig = leftover; }
            segments_.insert(insertPos, std::move(tailSeg));
        }
    }

    trimToLimit();
    lastActivityMs_ = nowMs;
    return true;
}

} // namespace hoverdict
