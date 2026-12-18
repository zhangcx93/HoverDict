#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"

#include <algorithm>

namespace hoverdict {

namespace {

bool isUnspacedCjkJoinBoundary(const std::string& left, const std::string& right) {
    if (left.empty() || right.empty()) return false;
    uint32_t lastCp = 0;
    for (size_t i = 0; i < left.size(); ) {
        lastCp = decodeUtf8Codepoint(left, i);
    }
    size_t rPos = 0;
    const uint32_t firstRightCp = decodeUtf8Codepoint(right, rPos);
    const bool rightCjk = isCjkIdeographCp(firstRightCp) || isKanaCp(firstRightCp);
    const bool leftCjkOrFullwidthPunct =
        isCjkIdeographCp(lastCp) || isKanaCp(lastCp) ||
        (lastCp >= 0x3000u && lastCp <= 0x303Fu) ||
        (lastCp >= 0xFF01u && lastCp <= 0xFF60u);
    return rightCjk && leftCjkOrFullwidthPunct;
}

std::string joinCaptionClauses(const std::vector<std::string>& clauses, size_t startIdx) {
    if (startIdx >= clauses.size()) return {};
    if (startIdx + 1 == clauses.size()) return clauses[startIdx];
    std::string out = clauses[startIdx];
    for (size_t i = startIdx + 1; i < clauses.size(); ++i) {
        if (clauses[i].empty()) continue;
        if (!out.empty() && !isUnspacedCjkJoinBoundary(out, clauses[i])) {
            out.push_back(' ');
        }
        out += clauses[i];
    }
    return out;
}

bool interimUtteranceSharesContext(const std::string& oldNorm, const std::string& newNorm) {
    if (oldNorm.empty() || newNorm.empty()) return false;
    const size_t prefCheck = std::min<size_t>({ 4u, oldNorm.size(), newNorm.size() });
    if (prefCheck >= 2u && oldNorm.compare(0, prefCheck, newNorm, 0, prefCheck) == 0) return true;
    if (newNorm.size() >= 4u && oldNorm.find(newNorm) != std::string::npos) return true;
    if (oldNorm.size() >= 4u && newNorm.find(oldNorm) != std::string::npos) return true;
    return false;
}

} // namespace

std::string CaptionReconciler::findPriorSentenceContext(uint64_t excludeSegId) const {
    bool passedExcluded = (excludeSegId == 0);
    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (!passedExcluded) {
            if (it->id == excludeSegId) passedExcluded = true;
            continue;
        }
        if (it->id == activeTailSegId_) continue;
        if (!it->original.empty()) return it->original;
    }
    return {};
}

std::string CaptionReconciler::buildPriorDialogueContext(uint64_t excludeSegId,
                                                         size_t maxTurns,
                                                         size_t maxBytes) const {
    if (segments_.empty() || maxTurns == 0 || maxBytes == 0) return {};
    bool passedExcluded = (excludeSegId == 0);
    std::vector<std::string> lines;
    size_t usedBytes = 0;

    for (auto it = segments_.rbegin(); it != segments_.rend() && lines.size() < maxTurns; ++it) {
        if (!passedExcluded) {
            if (it->id == excludeSegId) passedExcluded = true;
            continue;
        }
        if (it->id == activeTailSegId_ || it->original.empty()) continue;

        std::string line = "- " + it->original;
        if (!it->translation.empty() && !it->sameLanguage) {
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
    // Emit RAW spoken ASR lines only (never attach potentially-wrong fast translations that could
    // anchor the background reasoner into confirming a literal homophone mistranslation).
    if (segments_.empty() || maxTurns == 0 || maxBytes == 0) return {};
    std::vector<std::string> lines;
    size_t usedBytes = 0;

    for (auto it = segments_.rbegin(); it != segments_.rend() && lines.size() < maxTurns; ++it) {
        if (it->id == activeTailSegId_ || it->original.empty()) continue;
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

bool CaptionReconciler::applyRealtimeInterim(const std::string& rawInterim,
                                             uint64_t nowMs,
                                             bool expectTranslation,
                                             std::vector<RealtimeSegmentAction>& outActions) {
    outActions.clear();
    const std::string cleanFull = sanitizeCaptionTranscript(rawInterim, /*streamingPartial=*/true);
    if (cleanFull.empty()) return false;

    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0) {
        turnPrevFinal_ = findPriorSentenceContext(0);
    }
    std::string echoStripped = stripPreviousTurnTailEcho(cleanFull, turnPrevFinal_);
    if (echoStripped.empty()) return false;

    bool changed = false;

    // 1) Advance word-stream cursor past all already-committed immutable sentences/clauses in this turn
    std::string remaining = echoStripped;
    if (!committedTurnAnchors_.empty()) {
        std::vector<const std::vector<std::string>*> anchorPtrs;
        anchorPtrs.reserve(committedTurnAnchors_.size());
        for (const auto& a : committedTurnAnchors_) anchorPtrs.push_back(&a.tokens);

        if (!stripCommittedTurnAnchors(echoStripped, anchorPtrs, remaining)) {
            // Server silently reset its cumulative turn buffer without emitting FINAL:
            // seal the prior turn cleanly so earlier rows are never overwritten or duplicated.
            auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
            for (auto& act : sealed) outActions.push_back(std::move(act));
            if (!sealed.empty()) changed = true;
            turnPrevFinal_ = findPriorSentenceContext(0);
            echoStripped = stripPreviousTurnTailEcho(cleanFull, turnPrevFinal_);
            if (echoStripped.empty()) return changed;
            remaining = echoStripped;
        } else if (remaining.empty()) {
            return false;
        }
    }

    auto sentences = splitCaptionSentences(remaining);
    if (sentences.empty()) return changed;

    // 2) Cross-turn duplicate prefix guard (protects against sessionResumption reconnect replays)
    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0 && !segments_.empty()) {
        while (!sentences.empty()) {
            const std::string nCur = normalizeCaptionCompareKey(sentences.front());
            if (nCur.empty()) { sentences.erase(sentences.begin()); continue; }
            bool dup = false;
            size_t checked = 0;
            for (auto it = segments_.rbegin(); it != segments_.rend() && checked < 6; ++it, ++checked) {
                if (normalizeCaptionCompareKey(it->original) == nCur) { dup = true; break; }
            }
            if (!dup) break;
            sentences.erase(sentences.begin());
        }
        if (sentences.empty()) return changed;
    }

    // 3) Auto-peel overly long unpunctuated run-on tail clauses regardless of sentences.size()
    peelRunOnCaptionClauses(sentences, /*hardMaxOnly=*/false, /*maxPeels=*/4);

    // Helper: lock a completed leading sentence/clause permanently (append-only, immutable)
    auto commitImmutableRow = [&](const std::string& text) {
        if (!hasCaptionSpokenToken(text)) return;
        uint64_t segId = 0;
        std::string prevTrans;
        if (activeTailSegId_ != 0) {
            if (CaptionSegment* cur = findById(activeTailSegId_)) {
                const size_t prevNormLen = normalizeCaptionCompareKey(cur->original).size();
                const size_t nextNormLen = normalizeCaptionCompareKey(text).size();
                const bool peeledShorter = (nextNormLen + 4 < prevNormLen);
                cur->original = text;
                cur->streaming = expectTranslation;
                cur->updatedAtMs = nowMs;
                segId = cur->id;
                if (!peeledShorter) {
                    prevTrans = cur->translation;
                }
            }
            activeTailSegId_ = 0;
            activeTailCreatedMs_ = 0;
            activeTailStableHits_ = 0;
        }
        if (segId == 0) {
            CaptionSegment created;
            created.id = nextId_++;
            created.original = text;
            created.streaming = expectTranslation;
            created.updatedAtMs = nowMs;
            segId = created.id;
            segments_.push_back(std::move(created));
            trimToLimit();
        }
        committedTurnAnchors_.push_back(CommittedTurnAnchor{ segId, extractCaptionAnchorTokenNorms(text) });
        outActions.push_back(RealtimeSegmentAction{
            segId, text, buildPriorDialogueContext(segId), std::move(prevTrans), true
        });
        changed = true;
    };

    // 4) Local-Agreement (LA-2) stability confirmation for speculative interim sentence peeling:
    //    `interimInputTranscription` is explicitly speculative and can be revised or completely replaced
    //    on the next frame (~300-450ms). Never permanently lock leading sentences from a single unconfirmed
    //    interim frame — require the normalized leading sentence to remain stable across >= 2 consecutive
    //    interim updates (authoritative `inputTranscription` still commits immediately via commitRealtimeFinal).
    size_t confirmedCount = 0;
    if (sentences.size() >= 2) {
        const size_t leadCount = sentences.size() - 1;
        std::vector<PendingInterimLead> nextLeads;
        nextLeads.reserve(leadCount);
        bool prefixStillMatching = true;
        for (size_t j = 0; j < leadCount; ++j) {
            const std::string key = normalizeCaptionCompareKey(sentences[j]);
            uint32_t hits = 1;
            if (prefixStillMatching && j < pendingInterimLeads_.size() &&
                !key.empty() && pendingInterimLeads_[j].normKey == key) {
                hits = pendingInterimLeads_[j].seenCount + 1;
            } else {
                prefixStillMatching = false;
            }
            nextLeads.push_back(PendingInterimLead{ key, hits });
        }
        while (confirmedCount < leadCount && nextLeads[confirmedCount].seenCount >= 2u) {
            ++confirmedCount;
        }
        for (size_t j = 0; j < confirmedCount; ++j) {
            commitImmutableRow(sentences[j]);
        }
        pendingInterimLeads_.assign(nextLeads.begin() + static_cast<std::ptrdiff_t>(confirmedCount),
                                    nextLeads.end());
    } else {
        pendingInterimLeads_.clear();
    }

    const std::string activeTail = joinCaptionClauses(sentences, confirmedCount);
    CaptionSegment* active = (activeTailSegId_ != 0) ? findById(activeTailSegId_) : nullptr;
    if (!active) {
        CaptionSegment created;
        created.id = nextId_++;
        created.original = activeTail;
        created.streaming = true;
        created.updatedAtMs = nowMs;
        activeTailSegId_ = created.id;
        activeTailCreatedMs_ = nowMs;
        activeTailStableHits_ = 1;
        segments_.push_back(std::move(created));
        trimToLimit();
        outActions.push_back(RealtimeSegmentAction{
            activeTailSegId_, activeTail, buildPriorDialogueContext(activeTailSegId_), {}, false
        });
        changed = true;
    } else if (active->original != activeTail) {
        // Distinguish transient ASR truncation flicker, retracted 1-frame speculative hypotheses,
        // and genuine brand-new disjoint utterances after a silent server turn rollover.
        const std::string oldNorm = normalizeCaptionCompareKey(active->original);
        const std::string newNorm = normalizeCaptionCompareKey(activeTail);
        const size_t oldNormLen = oldNorm.size();
        const size_t newNormLen = newNorm.size();
        const bool sharesOldUtterance = (newNormLen == 0) || interimUtteranceSharesContext(oldNorm, newNorm);
        const bool oldTailConfirmedStable =
            (activeTailStableHits_ >= 2u) ||
            (nowMs >= activeTailCreatedMs_ && (nowMs - activeTailCreatedMs_) >= 700ULL);

        if (oldNormLen >= 16 && newNormLen * 2 < oldNormLen) {
            if (sharesOldUtterance) {
                return changed;
            }
            if (oldTailConfirmedStable) {
                active->streaming = expectTranslation;
                active->updatedAtMs = nowMs;
                outActions.push_back(RealtimeSegmentAction{
                    active->id, active->original, buildPriorDialogueContext(active->id), active->translation, true
                });
                committedTurnAnchors_.clear();
                pendingInterimLeads_.clear();
                turnPrevFinal_ = active->original;

                CaptionSegment created;
                created.id = nextId_++;
                created.original = activeTail;
                created.streaming = true;
                created.updatedAtMs = nowMs;
                activeTailSegId_ = created.id;
                activeTailCreatedMs_ = nowMs;
                activeTailStableHits_ = 1;
                segments_.push_back(std::move(created));
                trimToLimit();
                outActions.push_back(RealtimeSegmentAction{
                    activeTailSegId_, activeTail, buildPriorDialogueContext(activeTailSegId_), {}, false
                });
                changed = true;
                lastRawInterim_ = cleanFull;
                lastActivityMs_ = nowMs;
                return true;
            }
        }
        if (sharesOldUtterance) {
            ++activeTailStableHits_;
        } else {
            if (!oldTailConfirmedStable) {
                active->translation.clear();
            }
            activeTailCreatedMs_ = nowMs;
            activeTailStableHits_ = 1;
        }
        active->original = activeTail;
        if (expectTranslation && active->translation.empty()) active->sameLanguage = false;
        active->streaming = true;
        active->updatedAtMs = nowMs;
        outActions.push_back(RealtimeSegmentAction{
            active->id, activeTail, buildPriorDialogueContext(active->id), active->translation, false
        });
        changed = true;
    }

    lastRawInterim_ = cleanFull;
    if (changed) lastActivityMs_ = nowMs;
    return changed;
}

std::vector<RealtimeSegmentAction> CaptionReconciler::commitRealtimeFinal(const std::string& rawFinal,
                                                                          uint64_t nowMs,
                                                                          bool expectTranslation) {
    std::vector<RealtimeSegmentAction> actions;
    const std::string cleanFull = sanitizeCaptionTranscript(rawFinal);

    std::string remaining = cleanFull;
    if (!committedTurnAnchors_.empty()) {
        std::vector<const std::vector<std::string>*> anchorPtrs;
        anchorPtrs.reserve(committedTurnAnchors_.size());
        for (const auto& a : committedTurnAnchors_) anchorPtrs.push_back(&a.tokens);

        if (!stripCommittedTurnAnchors(cleanFull, anchorPtrs, remaining)) {
            auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
            for (auto& act : sealed) actions.push_back(std::move(act));
            remaining = cleanFull;
        }
    }

    auto sentences = splitCaptionSentences(remaining);
    peelRunOnCaptionClauses(sentences, /*hardMaxOnly=*/true, /*maxPeels=*/4);

    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0 && !segments_.empty()) {
        while (!sentences.empty()) {
            const std::string nCur = normalizeCaptionCompareKey(sentences.front());
            if (nCur.empty()) { sentences.erase(sentences.begin()); continue; }
            bool dup = false;
            size_t checked = 0;
            for (auto it = segments_.rbegin(); it != segments_.rend() && checked < 6; ++it, ++checked) {
                if (normalizeCaptionCompareKey(it->original) == nCur) { dup = true; break; }
            }
            if (!dup) break;
            sentences.erase(sentences.begin());
        }
    }

    if (sentences.empty()) {
        if (activeTailSegId_ != 0) {
            if (CaptionSegment* cur = findById(activeTailSegId_)) {
                if (!hasCaptionSpokenToken(cur->original)) {
                    discardSegment(activeTailSegId_);
                } else {
                    cur->streaming = expectTranslation;
                    cur->updatedAtMs = nowMs;
                    actions.push_back(RealtimeSegmentAction{
                        cur->id, cur->original, buildPriorDialogueContext(cur->id), cur->translation, true
                    });
                }
            }
        }
        committedTurnAnchors_.clear();
        pendingInterimLeads_.clear();
        activeTailSegId_ = 0;
        activeTailCreatedMs_ = 0;
        activeTailStableHits_ = 0;
        turnPrevFinal_.clear();
        lastRawInterim_.clear();
        return actions;
    }

    for (size_t k = 0; k < sentences.size(); ++k) {
        const std::string& s = sentences[k];
        if (!hasCaptionSpokenToken(s)) continue;

        uint64_t segId = 0;
        std::string prevTrans;
        if (k == 0 && activeTailSegId_ != 0) {
            if (CaptionSegment* cur = findById(activeTailSegId_)) {
                cur->original = s;
                cur->streaming = expectTranslation;
                cur->updatedAtMs = nowMs;
                segId = cur->id;
                prevTrans = cur->translation;
            }
            activeTailSegId_ = 0;
        }
        if (segId == 0) {
            CaptionSegment seg;
            seg.id = nextId_++;
            seg.original = s;
            seg.streaming = expectTranslation;
            seg.updatedAtMs = nowMs;
            segId = seg.id;
            segments_.push_back(std::move(seg));
            trimToLimit();
        }
        actions.push_back(RealtimeSegmentAction{
            segId, s, buildPriorDialogueContext(segId), std::move(prevTrans), true
        });
    }

    committedTurnAnchors_.clear();
    pendingInterimLeads_.clear();
    activeTailSegId_ = 0;
    activeTailCreatedMs_ = 0;
    activeTailStableHits_ = 0;
    turnPrevFinal_.clear();
    lastRawInterim_.clear();
    lastActivityMs_ = nowMs;
    return actions;
}

std::vector<RealtimeSegmentAction> CaptionReconciler::sealOpenRealtimeTurn(uint64_t nowMs,
                                                                           bool expectTranslation) {
    std::vector<RealtimeSegmentAction> actions;
    if (activeTailSegId_ != 0) {
        CaptionSegment* seg = findById(activeTailSegId_);
        if (!seg || !hasCaptionSpokenToken(seg->original)) {
            discardSegment(activeTailSegId_);
        } else {
            seg->streaming = expectTranslation;
            seg->updatedAtMs = nowMs;
            actions.push_back(RealtimeSegmentAction{
                seg->id, seg->original, buildPriorDialogueContext(seg->id), seg->translation, true
            });
        }
    }
    committedTurnAnchors_.clear();
    pendingInterimLeads_.clear();
    activeTailSegId_ = 0;
    activeTailCreatedMs_ = 0;
    activeTailStableHits_ = 0;
    turnPrevFinal_.clear();
    lastRawInterim_.clear();
    return actions;
}

void CaptionReconciler::sealSessionForStop(uint64_t nowMs) {
    if (activeTailSegId_ != 0) {
        CaptionSegment* seg = findById(activeTailSegId_);
        if (!seg || !hasCaptionSpokenToken(seg->original)) {
            discardSegment(activeTailSegId_);
        } else {
            seg->streaming = false;
            seg->updatedAtMs = nowMs;
        }
    }
    committedTurnAnchors_.clear();
    pendingInterimLeads_.clear();
    activeTailSegId_ = 0;
    activeTailCreatedMs_ = 0;
    activeTailStableHits_ = 0;
    turnPrevFinal_.clear();
    lastRawInterim_.clear();
    for (auto& s : segments_) {
        s.streaming = false;
    }
}

void CaptionReconciler::finishNonActiveStreamingSegments() {
    for (auto& s : segments_) {
        if (s.id != activeTailSegId_) {
            s.streaming = false;
        }
    }
}

bool CaptionReconciler::updateSegmentTranslation(uint64_t segId,
                                                 const std::string& translationText,
                                                 bool isFinalTranslation,
                                                 uint64_t nowMs) {
    CaptionSegment* seg = findById(segId);
    if (!seg || translationText.empty()) return false;

    if (!isFinalTranslation && !seg->translation.empty()) {
        const std::string nOld = normalizeCaptionCompareKey(seg->translation);
        const std::string nNew = normalizeCaptionCompareKey(translationText);
        const bool extendsPrefix = !nOld.empty() && nNew.size() > nOld.size() &&
                                   nNew.compare(0, nOld.size(), nOld) == 0;
        if (!extendsPrefix && nNew.size() < nOld.size()) {
            return false;
        }
    }

    const bool textChanged = (seg->translation != translationText);
    const bool nextStreaming = isFinalTranslation ? (segId == activeTailSegId_) : true;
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
    if (segId != activeTailSegId_) {
        seg->streaming = false;
    }
}

void CaptionReconciler::clearSegmentTranslationAndFinish(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    seg->translation.clear();
    seg->sameLanguage = true;
    if (segId != activeTailSegId_) {
        seg->streaming = false;
    }
}

std::vector<RealtimeSegmentAction> CaptionReconciler::collectUntranslatedRecent(size_t maxCount) const {
    std::vector<RealtimeSegmentAction> out;
    for (auto it = segments_.rbegin(); it != segments_.rend() && out.size() < maxCount; ++it) {
        if (!it->original.empty() && it->translation.empty() && !it->sameLanguage) {
            out.push_back(RealtimeSegmentAction{
                it->id, it->original, buildPriorDialogueContext(it->id), {}, (it->id != activeTailSegId_)
            });
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

} // namespace hoverdict
