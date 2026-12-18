#include "ui/caption_animator.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace hoverdict {
namespace ui {

namespace {

size_t longestCommonCpPrefixBytes(const std::string& a, const std::string& b) {
    const size_t lim = std::min(a.size(), b.size());
    size_t i = 0;
    size_t safeEnd = 0;
    while (i < lim && a[i] == b[i]) {
        ++i;
        if (i == lim || (static_cast<unsigned char>(a[i]) & 0xC0u) != 0x80u) {
            safeEnd = i;
        }
    }
    while (safeEnd > 0 && safeEnd < a.size() &&
           (static_cast<unsigned char>(a[safeEnd]) & 0xC0u) == 0x80u) {
        --safeEnd;
    }
    return safeEnd;
}

size_t countUtf8CpsInRange(const std::string& s, size_t startByte, size_t endByte) {
    endByte = std::min(endByte, s.size());
    size_t n = 0;
    for (size_t i = startByte; i < endByte; ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

size_t advanceUtf8BytesByCps(const std::string& s, size_t startByte, size_t maxCps) {
    size_t i = startByte;
    size_t cps = 0;
    while (i < s.size() && cps < maxCps) {
        decodeUtf8Codepoint(s, i);
        ++cps;
    }
    return i;
}

size_t retreatUtf8BytesByCps(const std::string& s, size_t minByte, size_t maxCps) {
    size_t pos = s.size();
    size_t cps = 0;
    while (pos > minByte && cps < maxCps) {
        --pos;
        while (pos > minByte && (static_cast<unsigned char>(s[pos]) & 0xC0u) == 0x80u) {
            --pos;
        }
        ++cps;
    }
    return std::max(minByte, pos);
}

size_t skipSplitSeparatorsUtf8(const std::string& s, size_t pos) {
    while (pos < s.size()) {
        size_t next = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, next);
        if (cp <= 0x20u || cp == ',' || cp == ';' || cp == ':' || cp == '.' || cp == '?' || cp == '!' ||
            cp == 0xFF0Cu || cp == 0x3001u || cp == 0x3002u || cp == 0xFF1Bu || cp == 0xFF1Au ||
            cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x2014u || cp == 0x2013u) {
            pos = next;
        } else {
            break;
        }
    }
    return pos;
}

// Matches `carried` words against the leading prefix of `nextOrig` (case/punctuation tolerant)
// so words moved by a line-break peel transfer seamlessly without re-typing.
size_t matchCarriedPrefixBytes(const std::string& carried, const std::string& nextOrig) {
    auto nextNormCp = [](const std::string& s, size_t& pos, size_t& endAfter) -> uint32_t {
        while (pos < s.size()) {
            const uint32_t cp = decodeUtf8Codepoint(s, pos);
            if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
                endAfter = pos;
                return cp;
            }
            if (cp >= 'A' && cp <= 'Z') {
                endAfter = pos;
                return cp + 32u;
            }
            if (cp > 0x7Fu && isUnicodeLetterCp(cp)) {
                endAfter = pos;
                return toLowerCodepoint(cp);
            }
        }
        return 0;
    };

    size_t ci = 0, ni = 0;
    size_t cEnd = 0, nEnd = 0;
    size_t matchedCps = 0;
    while (true) {
        const uint32_t ccp = nextNormCp(carried, ci, cEnd);
        if (ccp == 0) break;
        const uint32_t ncp = nextNormCp(nextOrig, ni, nEnd);
        if (ncp == 0 || ncp != ccp) return 0;
        ++matchedCps;
    }
    if (matchedCps == 0 || nEnd == 0) return 0;
    // Include trailing punctuation directly attached to the last carried word if present
    size_t out = nEnd;
    while (out < nextOrig.size()) {
        size_t probe = out;
        const uint32_t cp = decodeUtf8Codepoint(nextOrig, probe);
        if (cp == ',' || cp == '.' || cp == '?' || cp == '!' || cp == ';' || cp == ':' ||
            cp == 0xFF0Cu || cp == 0x3002u || cp == 0x3001u) {
            out = probe;
        } else {
            break;
        }
    }
    return out;
}

} // namespace

void CaptionTextAnimator::clear() {
    anims_.clear();
    transfers_.clear();
    latestTailSegId_ = 0;
    latestOrigSegId_ = 0;
    latestTransSegId_ = 0;
    latestTailStreaming_ = false;
    origCursor_ = FocusCursorState{};
    transCursor_ = FocusCursorState{};
    transCursor_.pulse = 0.35f;
}

void CaptionTextAnimator::refreshCursorAnchors() {
    uint64_t bestOrigCorr = 0, bestOrigAnim = 0;
    uint64_t bestTransCorr = 0, bestTransAnim = 0;
    for (const auto& kv : anims_) {
        const uint64_t id = kv.first;
        const auto& sa = kv.second;
        if (sa.orig.isCorrecting()) bestOrigCorr = std::max(bestOrigCorr, id);
        else if (sa.orig.isAnimating()) bestOrigAnim = std::max(bestOrigAnim, id);

        if (sa.trans.isCorrecting()) bestTransCorr = std::max(bestTransCorr, id);
        else if (sa.trans.isAnimating()) bestTransAnim = std::max(bestTransAnim, id);
    }
    origCursor_.segId = bestOrigCorr ? bestOrigCorr : (bestOrigAnim ? bestOrigAnim : latestOrigSegId_);
    origCursor_.correcting = (bestOrigCorr != 0);
    origCursor_.activelyStreaming = (bestOrigCorr != 0 || bestOrigAnim != 0 || !transfers_.empty());

    transCursor_.segId = bestTransCorr ? bestTransCorr : (bestTransAnim ? bestTransAnim : latestTransSegId_);
    transCursor_.correcting = (bestTransCorr != 0);
    transCursor_.activelyStreaming = (bestTransCorr != 0 || bestTransAnim != 0);
}

bool CaptionTextAnimator::advanceLine(LineState& st, float dtSec, bool isTranslation) {
    if (st.target.empty()) {
        if (st.shown.empty()) {
            st.erasing = false;
            st.retyping = false;
            st.pauseTimerSec = 0.0f;
            return false;
        }
        st.shown.clear();
        st.budget = 0.0;
        st.pauseTimerSec = 0.0f;
        st.erasing = false;
        st.retyping = false;
        return true;
    }

    if (st.shown == st.target) {
        st.erasing = false;
        st.retyping = false;
        st.pauseTimerSec = 0.0f;
        return false;
    }

    const size_t common = longestCommonCpPrefixBytes(st.shown, st.target);

    // Phase 1: Target diverged from already-shown text (ASR auto-correction or translation refinement).
    if (common < st.shown.size()) {
        const size_t shownCps = countUtf8CpsInRange(st.shown, 0, st.shown.size());
        const size_t eraseCps = countUtf8CpsInRange(st.shown, common, st.shown.size());

        // Huge full-sentence rephrase on an already-long line: swap atomically to prevent height collapse.
        const bool isLargeFullRephrase =
            (shownCps >= 18 && eraseCps > 24 && common * 4 < st.shown.size());
        if (isLargeFullRephrase) {
            st.shown = st.target;
            st.budget = 0.0;
            st.pauseTimerSec = 0.0f;
            st.erasing = false;
            st.retyping = false;
            return true;
        }

        // Clearly visible, snappy backspace-and-retype auto-correction (~80-180ms sweep at VSync!)
        st.erasing = true;
        st.retyping = true;
        st.pauseTimerSec = 0.0f;
        if (dtSec <= 0.0f) return false;

        const bool cjk = isCjkDominantUtf8(st.shown);
        const double eraseCpsPerSec = cjk
            ? std::clamp(22.0 + static_cast<double>(eraseCps) * 3.2, 22.0, 56.0)
            : std::clamp(36.0 + static_cast<double>(eraseCps) * 4.5, 36.0, 92.0);
        st.budget += eraseCpsPerSec * static_cast<double>(dtSec);
        size_t step = static_cast<size_t>(std::floor(st.budget));
        if (step == 0) return false;
        st.budget -= static_cast<double>(step);
        step = std::min(step, eraseCps);

        const size_t newEnd = retreatUtf8BytesByCps(st.shown, common, step);
        if (newEnd < st.shown.size()) {
            st.shown.erase(newEnd);
            if (st.shown.size() <= common) {
                st.erasing = false;
                st.budget = 0.0;
                // Brief 32ms turnaround beat before retyping so the eye clearly registers the correction!
                st.pauseTimerSec = (st.shown.size() < st.target.size()) ? 0.032f : 0.0f;
                if (st.shown == st.target) st.retyping = false;
            }
            return true;
        }
        return false;
    }

    // Phase 2: Forward streaming reveal (or retyping corrected replacement characters)
    st.erasing = false;
    if (st.shown.size() >= st.target.size()) {
        st.retyping = false;
        st.pauseTimerSec = 0.0f;
        return false;
    }

    if (st.pauseTimerSec > 0.0f) {
        if (dtSec <= 0.0f) return false;
        st.pauseTimerSec = std::max(0.0f, st.pauseTimerSec - dtSec);
        if (st.pauseTimerSec > 0.0f) return false;
    }

    const bool cjk = isCjkDominantUtf8(st.target);
    if (st.shown.empty()) {
        // Show first 1-2 glyphs immediately so first-paint latency is zero while preserving smooth flow
        const size_t initCps = cjk ? 1u : 2u;
        const size_t firstEnd = advanceUtf8BytesByCps(st.target, 0, initCps);
        st.shown.assign(st.target, 0, firstEnd);
        st.budget = 0.0;
        if (st.shown == st.target) st.retyping = false;
        return true;
    }

    if (dtSec <= 0.0f) return false;

    const size_t remCps = countUtf8CpsInRange(st.target, st.shown.size(), st.target.size());
    if (remCps == 0) {
        st.shown = st.target;
        st.retyping = false;
        return true;
    }

    // Calibrated pacing:
    // - Retyping after backspace correction uses crisp readable typing speed so replacement is visible.
    // - Translations arrive in bursts (2 SSE chunks): smooth 42..140 cps CJK / 78..240 cps Latin pacing.
    // - Original ASR arrives word-by-word: brisk 58..280 cps CJK / 102..420 cps Latin pacing.
    double baseCps = 0.0;
    double slope = 0.0;
    double maxCps = 360.0;
    if (st.retyping) {
        baseCps = cjk ? 36.0 : 58.0;
        slope   = cjk ? 5.5  : 8.5;
        maxCps  = cjk ? 110.0 : 180.0;
    } else if (isTranslation) {
        baseCps = cjk ? (st.targetDone ? 54.0 : 42.0) : (st.targetDone ? 96.0 : 78.0);
        slope   = cjk ? (st.targetDone ? 7.5  : 6.0)  : (st.targetDone ? 10.5 : 8.5);
        maxCps  = cjk ? 240.0 : 380.0;
    } else {
        baseCps = cjk ? (st.targetDone ? 72.0 : 58.0) : (st.targetDone ? 128.0 : 102.0);
        slope   = cjk ? 10.0 : 13.5;
        maxCps  = cjk ? 280.0 : 420.0;
    }

    const double cpsPerSec = std::clamp(baseCps + static_cast<double>(remCps) * slope, baseCps, maxCps);
    st.budget += cpsPerSec * static_cast<double>(dtSec);
    size_t step = static_cast<size_t>(std::floor(st.budget));
    if (step == 0) return false;
    st.budget -= static_cast<double>(step);
    step = std::min(step, remCps);

    const size_t nextEnd = advanceUtf8BytesByCps(st.target, st.shown.size(), step);
    if (nextEnd > st.shown.size()) {
        st.shown.assign(st.target, 0, nextEnd);
        if (st.shown == st.target) st.retyping = false;
        return true;
    }
    return false;
}

void CaptionTextAnimator::syncFromSegments(const std::vector<CaptionSegment>& segments, bool snapImmediate) {
    if (segments.empty()) {
        clear();
        return;
    }

    latestTailSegId_ = segments.back().id;
    latestTailStreaming_ = segments.back().streaming;
    latestOrigSegId_ = 0;
    latestTransSegId_ = 0;
    for (const auto& s : segments) {
        if (!s.original.empty()) latestOrigSegId_ = s.id;
        if (!s.translation.empty()) latestTransSegId_ = s.id;
    }

    const size_t firstIdx = (segments.size() > kMaxTrackedSegments)
        ? (segments.size() - kMaxTrackedSegments)
        : 0;

    std::unordered_set<uint64_t> keepIds;
    keepIds.reserve(segments.size() - firstIdx);

    bool anyOrigChanged = false;
    bool anyTransChanged = false;

    // Detect continuous line-break carry-over transfers BEFORE updating targets:
    // If an already-displayed streaming segment `prevSeg` shrank because its trailing words were
    // peeled onto a brand-new `nextSeg` below, transfer those exact words directly onto `nextSeg`
    // (zero re-typing, zero spurious backspace) and schedule a smooth 240ms spatial glide!
    if (snapImmediate) {
        transfers_.clear();
    } else if (segments.size() >= firstIdx + 2) {
        for (size_t i = firstIdx; i + 1 < segments.size(); ++i) {
            const CaptionSegment& prevSeg = segments[i];
            const CaptionSegment& nextSeg = segments[i + 1];
            auto prevIt = anims_.find(prevSeg.id);
            if (prevIt == anims_.end() || anims_.find(nextSeg.id) != anims_.end()) continue;

            const std::string& prevShown = prevIt->second.orig.shown;
            if (prevShown.size() <= prevSeg.original.size() + 1) continue;

            const size_t common = longestCommonCpPrefixBytes(prevShown, prevSeg.original);
            if (prevSeg.original.empty() || common * 4 < prevSeg.original.size() * 3) continue;

            const size_t splitStart = skipSplitSeparatorsUtf8(prevShown, common);
            if (splitStart >= prevShown.size()) continue;

            const std::string carried = trimAscii(prevShown.substr(splitStart));
            const size_t matchedBytes = matchCarriedPrefixBytes(carried, nextSeg.original);
            if (matchedBytes == 0) continue;

            // 1) Trim source line cleanly right at the split point (no fake backspace of moved words)
            prevIt->second.orig.shown = prevSeg.original;
            prevIt->second.orig.target = prevSeg.original;
            prevIt->second.orig.erasing = false;
            prevIt->second.orig.retyping = false;
            prevIt->second.orig.pauseTimerSec = 0.0f;
            prevIt->second.orig.budget = 0.0;

            // 2) Pre-seed target line with the carried prefix already visible so streaming stays unbroken
            SegmentAnim nextSa;
            nextSa.orig.target = nextSeg.original;
            nextSa.orig.shown.assign(nextSeg.original, 0, matchedBytes);
            nextSa.orig.targetDone = !nextSeg.streaming;
            nextSa.trans.target = nextSeg.translation;
            nextSa.trans.targetDone = !nextSeg.streaming;
            if (!nextSa.trans.target.empty()) {
                advanceLine(nextSa.trans, 0.0f, true);
            }
            anims_.emplace(nextSeg.id, std::move(nextSa));

            // 3) Record spatial transfer descriptor for the renderer to glide smoothly from old -> new line
            transfers_.erase(std::remove_if(transfers_.begin(), transfers_.end(), [&](const SplitCarryTransfer& t) {
                return t.toSegId == nextSeg.id;
            }), transfers_.end());
            SplitCarryTransfer tr;
            tr.fromSegId = prevSeg.id;
            tr.toSegId = nextSeg.id;
            tr.fromSplitUtf8Byte = splitStart;
            tr.carriedUtf8Bytes = matchedBytes;
            tr.progress = 0.0f;
            tr.durationSec = 0.24f;
            transfers_.push_back(tr);
            anyOrigChanged = true;
        }
    }

    for (size_t i = firstIdx; i < segments.size(); ++i) {
        const CaptionSegment& seg = segments[i];
        keepIds.insert(seg.id);
        const bool isTail = (i + 1 == segments.size());

        auto it = anims_.find(seg.id);
        if (it == anims_.end()) {
            SegmentAnim sa;
            sa.orig.target = seg.original;
            sa.orig.targetDone = !seg.streaming;
            sa.trans.target = seg.translation;
            sa.trans.targetDone = !seg.streaming;

            if (snapImmediate || (!isTail && !seg.streaming)) {
                sa.orig.shown = seg.original;
                sa.trans.shown = seg.translation;
            } else {
                // Brand-new live segment: reveal smoothly from the first glyphs!
                if (!sa.orig.target.empty()) {
                    advanceLine(sa.orig, 0.0f, false);
                    anyOrigChanged = true;
                }
                if (!sa.trans.target.empty()) {
                    advanceLine(sa.trans, 0.0f, true);
                    anyTransChanged = true;
                }
            }
            anims_.emplace(seg.id, std::move(sa));
        } else {
            auto& sa = it->second;
            if (sa.orig.target != seg.original) {
                sa.orig.target = seg.original;
                anyOrigChanged = true;
            }
            sa.orig.targetDone = !seg.streaming;

            if (sa.trans.target != seg.translation) {
                sa.trans.target = seg.translation;
                anyTransChanged = true;
            }
            sa.trans.targetDone = !seg.streaming;

            if (snapImmediate) {
                sa.orig.shown = sa.orig.target;
                sa.orig.erasing = false;
                sa.orig.retyping = false;
                sa.orig.pauseTimerSec = 0.0f;
                sa.orig.budget = 0.0;
                sa.trans.shown = sa.trans.target;
                sa.trans.erasing = false;
                sa.trans.retyping = false;
                sa.trans.pauseTimerSec = 0.0f;
                sa.trans.budget = 0.0;
            } else {
                if (sa.orig.shown.empty() && !sa.orig.target.empty()) {
                    advanceLine(sa.orig, 0.0f, false);
                }
                if (sa.trans.shown.empty() && !sa.trans.target.empty()) {
                    advanceLine(sa.trans, 0.0f, true);
                }
            }
        }
    }

    // Prune older segments beyond recent tracking window
    for (auto it = anims_.begin(); it != anims_.end(); ) {
        if (keepIds.find(it->first) == keepIds.end()) it = anims_.erase(it);
        else ++it;
    }
    transfers_.erase(std::remove_if(transfers_.begin(), transfers_.end(), [&](const SplitCarryTransfer& t) {
        return keepIds.find(t.toSegId) == keepIds.end();
    }), transfers_.end());

    refreshCursorAnchors();
    if (snapImmediate) {
        origCursor_.holdTimerSec = 0.0f;
        origCursor_.alpha = (latestTailStreaming_ && origCursor_.segId != 0) ? 1.0f : 0.0f;
        transCursor_.holdTimerSec = 0.0f;
        transCursor_.alpha = (latestTailStreaming_ && transCursor_.segId != 0) ? 1.0f : 0.0f;
    } else {
        if (anyOrigChanged) origCursor_.holdTimerSec = 1.85f;
        if (anyTransChanged) transCursor_.holdTimerSec = 1.85f;
    }
}

bool CaptionTextAnimator::tick(float dtSec, bool sessionLiveUnpaused) {
    bool anyTextChanged = false;

    for (auto& kv : anims_) {
        auto& sa = kv.second;
        if (advanceLine(sa.orig, dtSec, false)) anyTextChanged = true;
        if (advanceLine(sa.trans, dtSec, true)) anyTextChanged = true;
    }

    // Advance active smooth line-break carry-over glides (pure visual transform, zero layout rebuild!)
    for (auto it = transfers_.begin(); it != transfers_.end(); ) {
        const float dur = std::max(0.05f, it->durationSec);
        it->progress = std::min(1.0f, it->progress + dtSec / dur);
        if (it->progress >= 1.0f) it = transfers_.erase(it);
        else ++it;
    }

    refreshCursorAnchors();

    auto stepCursor = [&](FocusCursorState& cur, bool trackLive, float pulseHz) {
        if (cur.activelyStreaming || (sessionLiveUnpaused && trackLive && cur.segId != 0)) {
            cur.holdTimerSec = std::max(cur.holdTimerSec, 1.55f);
        } else if (cur.holdTimerSec > 0.0f) {
            cur.holdTimerSec = std::max(0.0f, cur.holdTimerSec - dtSec);
        }
        const float targetAlpha =
            (sessionLiveUnpaused && cur.segId != 0 &&
             (cur.activelyStreaming || trackLive || cur.holdTimerSec > 0.0f))
            ? 1.0f : 0.0f;
        const float fadeRate = (targetAlpha > cur.alpha) ? 18.0f : 6.5f;
        if (std::fabs(targetAlpha - cur.alpha) > 0.008f) {
            cur.alpha += (targetAlpha - cur.alpha) * (1.0f - std::exp(-fadeRate * dtSec));
        } else {
            cur.alpha = targetAlpha;
        }
        if (cur.alpha > 0.01f || cur.activelyStreaming) {
            cur.pulse = std::fmod(cur.pulse + dtSec * pulseHz, 1.0f);
        }
    };

    stepCursor(origCursor_, latestTailStreaming_, 1.15f);
    stepCursor(transCursor_, latestTailStreaming_ && latestTransSegId_ != 0, 1.05f);

    return anyTextChanged;
}

bool CaptionTextAnimator::hasActiveMotion(bool sessionLiveUnpaused) const {
    if (!transfers_.empty()) return true;
    for (const auto& kv : anims_) {
        if (kv.second.orig.isAnimating() || kv.second.trans.isAnimating()) return true;
    }
    auto cursorBusy = [&](const FocusCursorState& cur, bool trackLive) {
        if (cur.alpha > 0.015f) return true;
        return sessionLiveUnpaused && cur.segId != 0 &&
               (cur.activelyStreaming || trackLive || cur.holdTimerSec > 0.0f);
    };
    return cursorBusy(origCursor_, latestTailStreaming_) ||
           cursorBusy(transCursor_, latestTailStreaming_ && latestTransSegId_ != 0);
}

const CaptionTextAnimator::SplitCarryTransfer* CaptionTextAnimator::findTransferForTarget(uint64_t toSegId) const {
    for (const auto& tr : transfers_) {
        if (tr.toSegId == toSegId) return &tr;
    }
    return nullptr;
}

const std::string& CaptionTextAnimator::displayedOriginal(const CaptionSegment& seg) const {
    auto it = anims_.find(seg.id);
    if (it != anims_.end()) return it->second.orig.shown;
    return seg.original;
}

const std::string& CaptionTextAnimator::displayedTranslation(const CaptionSegment& seg) const {
    auto it = anims_.find(seg.id);
    if (it != anims_.end()) return it->second.trans.shown;
    return seg.translation;
}

bool CaptionTextAnimator::isSegmentCorrecting(uint64_t segId, bool isTranslation) const {
    auto it = anims_.find(segId);
    if (it == anims_.end()) return false;
    return isTranslation ? it->second.trans.isCorrecting() : it->second.orig.isCorrecting();
}

bool CaptionTextAnimator::isLineAnimating(uint64_t segId, bool isTranslation) const {
    auto it = anims_.find(segId);
    if (it == anims_.end()) return false;
    return isTranslation ? it->second.trans.isAnimating() : it->second.orig.isAnimating();
}

} // namespace ui
} // namespace hoverdict
