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
    const bool rightFullwidthPunct =
        (firstRightCp >= 0x3001u && firstRightCp <= 0x301Fu) ||
        (firstRightCp >= 0xFF01u && firstRightCp <= 0xFF0Fu) ||
        (firstRightCp >= 0xFF1Au && firstRightCp <= 0xFF20u);
    if (rightFullwidthPunct) return true;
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

size_t countCommonLeadingCodepoints(const std::string& a, const std::string& b, size_t maxCheck) {
    size_t ia = 0, ib = 0, count = 0;
    while (count < maxCheck && ia < a.size() && ib < b.size()) {
        if (decodeUtf8Codepoint(a, ia) != decodeUtf8Codepoint(b, ib)) break;
        ++count;
    }
    return count;
}

bool interimUtteranceSharesContext(const std::string& oldNorm, const std::string& newNorm) {
    if (oldNorm.empty() || newNorm.empty()) return false;
    const bool cjk = isCjkDominantUtf8(oldNorm) || isCjkDominantUtf8(newNorm);
    const size_t oldCps = countUtf8Codepoints(oldNorm);
    const size_t newCps = countUtf8Codepoints(newNorm);
    const size_t prefNeed = std::min<size_t>({ cjk ? 2u : 4u, oldCps, newCps });
    if (prefNeed >= 2u && countCommonLeadingCodepoints(oldNorm, newNorm, prefNeed) >= prefNeed) {
        return true;
    }
    const size_t minSubCps = cjk ? 3u : 5u;
    if (newCps >= minSubCps && oldNorm.find(newNorm) != std::string::npos) return true;
    if (oldCps >= minSubCps && newNorm.find(oldNorm) != std::string::npos) return true;
    return false;
}

bool startsWithCleanActiveTailOpening(const std::string& incoming,
                                      const std::string& activeTailOrig,
                                      const std::vector<std::string>& firstAnchorToks) {
    const std::string curNorm = normalizeCaptionCompareKey(activeTailOrig);
    const std::string incNorm = normalizeCaptionCompareKey(incoming);
    const bool cjk = isCjkDominantUtf8(activeTailOrig);
    const size_t curCps = countUtf8Codepoints(curNorm);
    const size_t incCps = countUtf8Codepoints(incNorm);
    const size_t needCps = std::min<size_t>({ curCps, incCps, cjk ? 5u : 10u });
    if (needCps < (cjk ? 4u : 7u)) return false;
    if (countCommonLeadingCodepoints(curNorm, incNorm, needCps) < needCps) return false;
    // Only treat as a clean valley slide when `incoming` does NOT also begin with the first anchor
    // (avoiding confusion when both S1 and S2 start with the same opening phrase).
    if (!firstAnchorToks.empty()) {
        std::string ancNorm;
        for (const auto& t : firstAnchorToks) ancNorm += t;
        const size_t ancNeed = std::min<size_t>({ countUtf8Codepoints(ancNorm), incCps, cjk ? 4u : 8u });
        if (ancNeed >= (cjk ? 3u : 6u) && countCommonLeadingCodepoints(ancNorm, incNorm, ancNeed) >= ancNeed) {
            return false;
        }
    }
    return true;
}

bool isRecentDuplicateSegment(const std::deque<CaptionSegment>& segments,
                              const std::string& sentence,
                              const std::string& nCur,
                              uint64_t nowMs) {
    if (segments.empty() || nCur.empty()) return false;
    const bool cjk = isCjkDominantUtf8(sentence);
    const size_t cps = countUtf8Codepoints(nCur);
    const bool longReplay = cjk ? (cps >= 6u) : (cps >= 14u);
    if (longReplay) {
        size_t checked = 0;
        for (auto it = segments.rbegin(); it != segments.rend() && checked < 6u; ++it, ++checked) {
            if (normalizeCaptionCompareKey(it->original) == nCur) return true;
        }
        return false;
    }
    // Short conversational utterances (e.g. "真的吗？", "对。", "Sí.", "Okay.") naturally recur across
    // dialogue turns; suppress ONLY an immediate back-to-back double-fire within 3 seconds.
    const auto& last = segments.back();
    if (normalizeCaptionCompareKey(last.original) != nCur) return false;
    return nowMs > 0 && last.updatedAtMs > 0 && nowMs >= last.updatedAtMs && (nowMs - last.updatedAtMs) <= 3000ULL;
}

bool hasSentencePunctAt(const std::string& text, size_t bytePos) {
    if (bytePos >= text.size()) return false;
    size_t next = bytePos;
    const uint32_t cp = decodeUtf8Codepoint(text, next);
    return cp == '.' || cp == '?' || cp == '!' || cp == ',' || cp == ';' ||
           cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u || cp == 0xFF0Cu || cp == 0xFF1Bu;
}

// Handles both clean slides (0 leaked tokens) and 1..6 leaked trailing shard tokens from the last
// committed anchor right before the open active tail (e.g. "Cases. So, so the claim...").
bool tryAlignSlideOntoActiveTail(const std::string& incoming,
                                 const std::string& activeTailOrig,
                                 const std::vector<std::string>* lastAnchorToks,
                                 std::string& outAligned) {
    outAligned.clear();
    const std::string curNorm = normalizeCaptionCompareKey(activeTailOrig);
    const std::string incNorm = normalizeCaptionCompareKey(incoming);
    if (curNorm.size() < 6u || incNorm.size() < 6u) return false;

    const size_t checkLen = std::min<size_t>({ curNorm.size(), incNorm.size(), 12u });
    if (checkLen >= 6u && curNorm.compare(0, checkLen, incNorm, 0, checkLen) == 0) {
        outAligned = incoming;
        return true;
    }

    const auto tailToks = extractCaptionMatchTokens(activeTailOrig);
    const auto incToks = extractCaptionMatchTokens(incoming);
    if (tailToks.size() < 2u || incToks.size() < 3u) return false;

    const bool cjk = isCjkDominantUtf8(activeTailOrig);
    const size_t needToks = std::min<size_t>(tailToks.size(), cjk ? 4u : 3u);
    const size_t maxLeadShard = std::min<size_t>(6u, incToks.size() - needToks);

    for (size_t startTi = 1; startTi <= maxLeadShard; ++startTi) {
        bool shardPlausible = false;
        if (lastAnchorToks && !lastAnchorToks->empty()) {
            const std::string& ancLast = lastAnchorToks->back();
            const std::string& shardLast = incToks[startTi - 1].norm;
            if (shardLast == ancLast || areCaptionWordsFuzzyEchoEqual(shardLast, ancLast)) {
                shardPlausible = true;
            }
        }
        if (!shardPlausible && startTi <= 3u && hasSentencePunctAt(incoming, incToks[startTi - 1].endByte)) {
            shardPlausible = true;
        }
        if (!shardPlausible) continue;

        size_t matchedToks = 0;
        size_t matchedBytes = 0;
        while (matchedToks < tailToks.size() && startTi + matchedToks < incToks.size()) {
            const std::string& a = tailToks[matchedToks].norm;
            const std::string& b = incToks[startTi + matchedToks].norm;
            if (a == b || areCaptionWordsFuzzyEchoEqual(a, b)) {
                matchedBytes += a.size();
                ++matchedToks;
            } else {
                break;
            }
        }
        const size_t minBytes = (tailToks.size() == 2u) ? 7u : 8u;
        if (matchedToks >= needToks && matchedBytes >= minBytes) {
            outAligned = trimAscii(incoming.substr(incToks[startTi].startByte));
            return !outAligned.empty();
        }
    }
    return false;
}

enum class ClippedTailRelation : uint8_t {
    None = 0,
    ContainedSuffix,
    ExtendedContinuation
};

// Detects when an audio rolling window slid past the start of `activeOrig`, producing either a pure
// trailing substring of `activeOrig` (must be suppressed, never re-emitted!) or a trailing suffix
// followed by new continuation words (seamlessly stitched onto `activeOrig`).
ClippedTailRelation detectClippedActiveTailRelation(const std::string& activeOrig,
                                                    const std::string& incoming,
                                                    std::string& outStitched) {
    outStitched.clear();
    const std::string actNorm = normalizeCaptionCompareKey(activeOrig);
    const std::string incNorm = normalizeCaptionCompareKey(incoming);
    const bool cjk = isCjkDominantUtf8(activeOrig);
    const size_t actCps = countUtf8Codepoints(actNorm);
    const size_t incCps = countUtf8Codepoints(incNorm);
    if (actCps < (cjk ? 8u : 10u) || incCps < (cjk ? 5u : 6u)) return ClippedTailRelation::None;

    if (incCps + 2u < actCps) {
        const size_t pos = actNorm.find(incNorm);
        if (pos != std::string::npos && pos > 0) {
            const size_t tailGapCps = countUtf8Codepoints(actNorm.substr(pos + incNorm.size()));
            if (incCps >= (cjk ? 7u : 10u) || tailGapCps <= (cjk ? 2u : 8u)) {
                return ClippedTailRelation::ContainedSuffix;
            }
        }
    }

    const auto actToks = extractCaptionMatchTokens(activeOrig);
    const auto incToks = extractCaptionMatchTokens(incoming);
    const size_t minOvToks = cjk ? 4u : 2u;
    if (actToks.size() < minOvToks + 2u || incToks.size() <= minOvToks) return ClippedTailRelation::None;

    for (size_t startA = 1; startA + minOvToks <= actToks.size(); ++startA) {
        size_t ai = startA;
        size_t ti = 0;
        size_t matchedBytes = 0;
        while (ai < actToks.size() && ti < incToks.size()) {
            if (actToks[ai].norm == incToks[ti].norm ||
                areCaptionWordsFuzzyEchoEqual(actToks[ai].norm, incToks[ti].norm)) {
                matchedBytes += actToks[ai].norm.size();
                ++ai;
                ++ti;
            } else {
                break;
            }
        }
        if (ai == actToks.size() && ti >= minOvToks && ti < incToks.size() && matchedBytes >= 8u) {
            outStitched = joinOverlapDedupedTranscript(activeOrig, incoming);
            if (!outStitched.empty()) return ClippedTailRelation::ExtendedContinuation;
        }
    }
    return ClippedTailRelation::None;
}

bool isTrailingSuffixOfText(const std::string& candidate, const std::string& reference) {
    const std::string candNorm = normalizeCaptionCompareKey(candidate);
    const std::string refNorm = normalizeCaptionCompareKey(reference);
    const bool cjk = isCjkDominantUtf8(candidate) || isCjkDominantUtf8(reference);
    const size_t candCps = countUtf8Codepoints(candNorm);
    const size_t refCps = countUtf8Codepoints(refNorm);
    if (candCps < (cjk ? 6u : 8u) || candCps >= refCps) return false;
    const size_t pos = refNorm.find(candNorm);
    if (pos == std::string::npos || pos == 0) return false;
    const size_t tailGapCps = countUtf8Codepoints(refNorm.substr(pos + candNorm.size()));
    return tailGapCps <= (cjk ? 2u : 6u);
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
                                                         size_t maxBytes,
                                                         uint64_t nowMs,
                                                         uint64_t maxAgeMs,
                                                         bool includeTranslations) const {
    if (segments_.empty() || maxTurns == 0 || maxBytes == 0) return {};
    bool passedExcluded = (excludeSegId == 0);
    std::vector<std::string> lines;
    size_t usedBytes = 0;
    uint64_t prevTurnTs = nowMs;

    for (auto it = segments_.rbegin(); it != segments_.rend() && lines.size() < maxTurns; ++it) {
        if (!passedExcluded) {
            if (it->id == excludeSegId) passedExcluded = true;
            continue;
        }
        if (it->id == activeTailSegId_ || it->original.empty()) continue;

        if (nowMs > 0 && maxAgeMs > 0 && it->updatedAtMs > 0) {
            if (nowMs >= it->updatedAtMs && (nowMs - it->updatedAtMs) > maxAgeMs) break;
            if (prevTurnTs >= it->updatedAtMs && (prevTurnTs - it->updatedAtMs) > maxAgeMs) break;
            prevTurnTs = it->updatedAtMs;
        }

        std::string line = "- " + it->original;
        if (includeTranslations && !it->translation.empty() && !it->sameLanguage) {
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
        const CaptionSegment* curTailPre = (activeTailSegId_ != 0) ? findById(activeTailSegId_) : nullptr;
        if (curTailPre && startsWithCleanActiveTailOpening(
                echoStripped, curTailPre->original, committedTurnAnchors_.front().tokens)) {
            committedTurnAnchors_.clear();
            remaining = echoStripped;
        } else {
            std::vector<const std::vector<std::string>*> anchorPtrs;
            anchorPtrs.reserve(committedTurnAnchors_.size());
            for (const auto& a : committedTurnAnchors_) anchorPtrs.push_back(&a.tokens);

            if (!stripCommittedTurnAnchors(echoStripped, anchorPtrs, remaining)) {
                // Check whether a sliding window dropped earlier committed anchors right before our open
                // `activeTailSegId_` (possibly leaving a 1..6 token leaked shard like "Cases."), or even
                // slid past the front of `activeTailSegId_` itself.
                bool handledSlide = false;
                if (curTailPre) {
                    std::string aligned;
                    const std::vector<std::string>* lastAnc =
                        committedTurnAnchors_.empty() ? nullptr : &committedTurnAnchors_.back().tokens;
                    if (tryAlignSlideOntoActiveTail(echoStripped, curTailPre->original, lastAnc, aligned)) {
                        committedTurnAnchors_.clear();
                        remaining = std::move(aligned);
                        handledSlide = true;
                    } else {
                        std::string stitched;
                        const auto rel = detectClippedActiveTailRelation(curTailPre->original, echoStripped, stitched);
                        if (rel == ClippedTailRelation::ContainedSuffix) {
                            return changed;
                        }
                        if (rel == ClippedTailRelation::ExtendedContinuation) {
                            committedTurnAnchors_.clear();
                            remaining = std::move(stitched);
                            handledSlide = true;
                        }
                    }
                }
                if (!handledSlide) {
                    // Server silently reset its cumulative turn buffer without emitting FINAL:
                    // seal the prior turn cleanly so earlier rows are never overwritten or duplicated.
                    auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
                    for (auto& act : sealed) outActions.push_back(std::move(act));
                    if (!sealed.empty()) changed = true;
                    turnPrevFinal_ = findPriorSentenceContext(0);
                    echoStripped = stripPreviousTurnTailEcho(cleanFull, turnPrevFinal_);
                    if (echoStripped.empty()) return changed;
                    remaining = echoStripped;
                }
            } else if (remaining.empty()) {
                return false;
            }
        }
    } else if (activeTailSegId_ != 0) {
        // Even with 0 committed anchors (single long sentence), guard against a rolling slide clipping
        // the front of `activeTailSegId_` (returning only its trailing suffix or suffix+continuation).
        if (const CaptionSegment* curTail = findById(activeTailSegId_)) {
            std::string stitched;
            const auto rel = detectClippedActiveTailRelation(curTail->original, remaining, stitched);
            if (rel == ClippedTailRelation::ContainedSuffix) {
                return changed;
            }
            if (rel == ClippedTailRelation::ExtendedContinuation) {
                remaining = std::move(stitched);
            }
        }
    }

    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0 && !segments_.empty() &&
        isTrailingSuffixOfText(remaining, segments_.back().original)) {
        return changed;
    }

    auto sentences = splitCaptionSentences(remaining);
    if (sentences.empty()) return changed;

    // 2) Cross-turn duplicate prefix guard (protects against sessionResumption reconnect replays)
    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0 && !segments_.empty()) {
        while (!sentences.empty()) {
            const std::string nCur = normalizeCaptionCompareKey(sentences.front());
            if (nCur.empty()) { sentences.erase(sentences.begin()); continue; }
            if (!isRecentDuplicateSegment(segments_, sentences.front(), nCur, nowMs)) break;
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
        const bool cjkTail = isCjkDominantUtf8(active->original);
        const size_t oldCps = countUtf8Codepoints(oldNorm);
        const size_t newCps = countUtf8Codepoints(newNorm);
        const bool sharesOldUtterance = (newCps == 0) || interimUtteranceSharesContext(oldNorm, newNorm);
        const bool oldTailConfirmedStable =
            (activeTailStableHits_ >= 2u) ||
            (nowMs >= activeTailCreatedMs_ && (nowMs - activeTailCreatedMs_) >= 700ULL);

        const size_t minOldCps = cjkTail ? 10u : 16u;
        const size_t minNewCps = cjkTail ? 5u : 8u;
        const size_t shrinkMargin = cjkTail ? 2u : 4u;
        if (oldCps >= minOldCps && newCps >= minNewCps && newCps + shrinkMargin < oldCps &&
            oldNorm.find(newNorm) != std::string::npos) {
            return changed;
        }
        if (oldCps >= minOldCps && newCps * 2u < oldCps) {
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
            // Disjoint replacement utterance: drop stale translation immediately so a prior draft
            // from an unrelated wording/language cannot remain visible or anchor `<draft>`.
            active->translation.clear();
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
    bool keepActiveTailIntactOnFinal = false;
    if (!committedTurnAnchors_.empty()) {
        const CaptionSegment* curTailPre = (activeTailSegId_ != 0) ? findById(activeTailSegId_) : nullptr;
        if (curTailPre && startsWithCleanActiveTailOpening(
                cleanFull, curTailPre->original, committedTurnAnchors_.front().tokens)) {
            committedTurnAnchors_.clear();
            remaining = cleanFull;
        } else {
            std::vector<const std::vector<std::string>*> anchorPtrs;
            anchorPtrs.reserve(committedTurnAnchors_.size());
            for (const auto& a : committedTurnAnchors_) anchorPtrs.push_back(&a.tokens);

            if (!stripCommittedTurnAnchors(cleanFull, anchorPtrs, remaining)) {
                bool handledSlide = false;
                if (curTailPre) {
                    std::string aligned;
                    const std::vector<std::string>* lastAnc = &committedTurnAnchors_.back().tokens;
                    if (tryAlignSlideOntoActiveTail(cleanFull, curTailPre->original, lastAnc, aligned)) {
                        committedTurnAnchors_.clear();
                        remaining = std::move(aligned);
                        handledSlide = true;
                    } else {
                        std::string stitched;
                        const auto rel = detectClippedActiveTailRelation(curTailPre->original, cleanFull, stitched);
                        if (rel == ClippedTailRelation::ContainedSuffix) {
                            keepActiveTailIntactOnFinal = true;
                            remaining.clear();
                            handledSlide = true;
                        } else if (rel == ClippedTailRelation::ExtendedContinuation) {
                            committedTurnAnchors_.clear();
                            remaining = std::move(stitched);
                            handledSlide = true;
                        }
                    }
                }
                if (!handledSlide) {
                    auto sealed = sealOpenRealtimeTurn(nowMs, expectTranslation);
                    for (auto& act : sealed) actions.push_back(std::move(act));
                    remaining = cleanFull;
                }
            }
        }
    } else if (activeTailSegId_ != 0 && !remaining.empty()) {
        if (const CaptionSegment* curTail = findById(activeTailSegId_)) {
            std::string stitched;
            const auto rel = detectClippedActiveTailRelation(curTail->original, remaining, stitched);
            if (rel == ClippedTailRelation::ContainedSuffix) {
                keepActiveTailIntactOnFinal = true;
                remaining.clear();
            } else if (rel == ClippedTailRelation::ExtendedContinuation) {
                remaining = std::move(stitched);
            }
        }
    }

    if (!keepActiveTailIntactOnFinal && committedTurnAnchors_.empty() && activeTailSegId_ == 0 &&
        !segments_.empty() && isTrailingSuffixOfText(remaining, segments_.back().original)) {
        remaining.clear();
    }

    auto sentences = keepActiveTailIntactOnFinal ? std::vector<std::string>{} : splitCaptionSentences(remaining);
    peelRunOnCaptionClauses(sentences, /*hardMaxOnly=*/true, /*maxPeels=*/4);

    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0 && !segments_.empty()) {
        while (!sentences.empty()) {
            const std::string nCur = normalizeCaptionCompareKey(sentences.front());
            if (nCur.empty()) { sentences.erase(sentences.begin()); continue; }
            if (!isRecentDuplicateSegment(segments_, sentences.front(), nCur, nowMs)) break;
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
                const std::string prevNorm = normalizeCaptionCompareKey(cur->original);
                const std::string nextNorm = normalizeCaptionCompareKey(s);
                const bool keepsOpening = interimUtteranceSharesContext(prevNorm, nextNorm);
                const bool peeledShorter = (sentences.size() > 1u) || (nextNorm.size() + 4u < prevNorm.size());
                cur->original = s;
                cur->streaming = expectTranslation;
                cur->updatedAtMs = nowMs;
                segId = cur->id;
                if (keepsOpening && !peeledShorter) {
                    prevTrans = cur->translation;
                } else if (!keepsOpening) {
                    cur->translation.clear();
                }
                if (expectTranslation && cur->translation.empty()) cur->sameLanguage = false;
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

    // Never allow a late speculative (!isFinalTranslation) job to reopen an already-finalized
    // segment or overwrite a segment already resolved as `sameLanguage`.
    if (!isFinalTranslation && (seg->sameLanguage || (segId != activeTailSegId_ && !seg->streaming))) {
        return false;
    }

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
                it->id, it->original, buildPriorDialogueContext(it->id), {}, (it->id != activeTailSegId_)
            });
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

double CaptionReconciler::computeTurnCommittedRatio(const std::string& rawInterim) const {
    if (committedTurnAnchors_.empty()) return 0.0;
    const std::string cleanFull = sanitizeCaptionTranscript(rawInterim, /*streamingPartial=*/true);
    const std::string echoStripped = stripPreviousTurnTailEcho(cleanFull, turnPrevFinal_);
    const size_t fullNorm = normalizeCaptionCompareKey(echoStripped).size();
    if (fullNorm < 8u) return 0.0;

    size_t tailNorm = 0;
    if (activeTailSegId_ != 0) {
        for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
            if (it->id == activeTailSegId_) {
                tailNorm = normalizeCaptionCompareKey(it->original).size();
                break;
            }
        }
    }
    if (fullNorm <= tailNorm) return 0.0;
    return std::clamp(static_cast<double>(fullNorm - tailNorm) / static_cast<double>(fullNorm), 0.0, 0.90);
}

} // namespace hoverdict
