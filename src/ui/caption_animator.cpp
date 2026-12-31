#include "ui/caption_animator.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace hoverdict {
namespace ui {

namespace {

bool isGraphemeExtensionCp(uint32_t cp) {
    return cp >= 0x0300u && (isUnicodeCombiningMarkCp(cp) || cp == 0x200Du ||
                             (cp >= 0x302Au && cp <= 0x302Fu) || (cp >= 0x1F3FBu && cp <= 0x1F3FFu));
}

size_t advanceOneGraphemeCluster(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    uint32_t prevCp = decodeUtf8Codepoint(s, pos);
    while (pos < s.size()) {
        size_t probe = pos;
        const uint32_t nextCp = decodeUtf8Codepoint(s, probe);
        if (prevCp == 0x200Du || isGraphemeExtensionCp(nextCp)) { pos = probe; prevCp = nextCp; }
        else break;
    }
    return pos;
}

size_t retreatOneCodepointStart(const std::string& s, size_t pos, size_t minByte) {
    if (pos <= minByte) return minByte;
    --pos;
    while (pos > minByte && (static_cast<unsigned char>(s[pos]) & 0xC0u) == 0x80u) --pos;
    return pos;
}

size_t retreatOneGraphemeCluster(const std::string& s, size_t pos, size_t minByte) {
    if (pos <= minByte) return minByte;
    size_t cur = retreatOneCodepointStart(s, pos, minByte);
    while (cur > minByte) {
        size_t probe = cur;
        if (isGraphemeExtensionCp(decodeUtf8Codepoint(s, probe))) {
            cur = retreatOneCodepointStart(s, cur, minByte);
            continue;
        }
        const size_t prevStart = retreatOneCodepointStart(s, cur, minByte);
        size_t prevProbe = prevStart;
        if (decodeUtf8Codepoint(s, prevProbe) == 0x200Du) {
            cur = retreatOneCodepointStart(s, prevStart, minByte);
            continue;
        }
        break;
    }
    return std::max(minByte, cur);
}

size_t longestCommonCpPrefixBytes(const std::string& a, const std::string& b) {
    const size_t lim = std::min(a.size(), b.size());
    size_t i = 0, safeEnd = 0;
    while (i < lim && a[i] == b[i]) {
        ++i;
        if (i == lim || (static_cast<unsigned char>(a[i]) & 0xC0u) != 0x80u) safeEnd = i;
    }
    while (safeEnd > 0 && safeEnd < a.size() && (static_cast<unsigned char>(a[safeEnd]) & 0xC0u) == 0x80u) {
        --safeEnd;
    }
    if (safeEnd > 0 && safeEnd < a.size()) {
        size_t probeA = safeEnd;
        bool splitCluster = isGraphemeExtensionCp(decodeUtf8Codepoint(a, probeA));
        if (!splitCluster && safeEnd < b.size()) {
            size_t probeB = safeEnd;
            if (isGraphemeExtensionCp(decodeUtf8Codepoint(b, probeB))) splitCluster = true;
        }
        if (!splitCluster) {
            size_t prevProbe = retreatOneCodepointStart(a, safeEnd, 0);
            if (decodeUtf8Codepoint(a, prevProbe) == 0x200Du) splitCluster = true;
        }
        if (splitCluster) safeEnd = retreatOneGraphemeCluster(a, safeEnd, 0);
    }
    return safeEnd;
}

size_t countGraphemeClustersInRange(const std::string& s, size_t startByte, size_t endByte) {
    endByte = std::min(endByte, s.size());
    size_t n = 0, pos = startByte;
    while (pos < endByte) {
        const size_t next = advanceOneGraphemeCluster(s, pos);
        if (next <= pos) break;
        pos = std::min(endByte, next);
        ++n;
    }
    return n;
}

size_t advanceUtf8BytesByClusters(const std::string& s, size_t startByte, size_t maxClusters) {
    size_t pos = startByte, count = 0;
    while (pos < s.size() && count < maxClusters) {
        const size_t next = advanceOneGraphemeCluster(s, pos);
        if (next <= pos) break;
        pos = next;
        ++count;
    }
    return pos;
}

bool isCaptionSpaceCp(uint32_t cp) {
    return cp <= 0x20u || cp == 0x00A0u || cp == 0x3000u;
}

// Advances by one atomic reveal unit: one grapheme cluster on unspaced scripts, or one complete
// word token on spaced scripts so a word at the right margin never wraps mid-word and bounces.
size_t advanceOneRevealUnit(const std::string& s, size_t startByte, size_t& outClusters) {
    outClusters = 0;
    if (startByte >= s.size()) return s.size();
    size_t pos = startByte;
    while (pos < s.size()) {
        size_t probe = pos;
        if (!isCaptionSpaceCp(decodeUtf8Codepoint(s, probe))) break;
        pos = advanceOneGraphemeCluster(s, pos);
        ++outClusters;
    }
    if (pos >= s.size()) return pos;
    size_t firstProbe = pos;
    if (isUnspacedScriptCp(decodeUtf8Codepoint(s, firstProbe))) {
        ++outClusters;
        return advanceOneGraphemeCluster(s, pos);
    }
    for (size_t wordClusters = 0; pos < s.size() && wordClusters < 24u; ++wordClusters, ++outClusters) {
        size_t probe = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, probe);
        if (isCaptionSpaceCp(cp) || isUnspacedScriptCp(cp)) break;
        pos = advanceOneGraphemeCluster(s, pos);
    }
    return pos;
}

size_t skipSplitSeparatorsUtf8(const std::string& s, size_t pos) {
    while (pos < s.size()) {
        size_t next = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, next);
        if (isCaptionSpaceCp(cp) || cp == ',' || cp == ';' || cp == ':' || cp == '.' || cp == '?' || cp == '!' ||
            cp == 0xFF0Cu || cp == 0x3001u || cp == 0x3002u || cp == 0xFF1Bu || cp == 0xFF1Au ||
            cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x2014u || cp == 0x2013u) {
            pos = next;
        } else {
            break;
        }
    }
    return pos;
}

struct PrefixMatchResult {
    size_t carriedConsumedBytes = 0;
    size_t candidateMatchedBytes = 0;
    size_t matchedCps = 0;
    size_t totalCarriedCps = 0;
};

PrefixMatchResult matchNormalizedPrefix(const std::string& carried, const std::string& candidate) {
    auto nextNormCp = [](const std::string& s, size_t& pos, size_t& endAfter) -> uint32_t {
        while (pos < s.size()) {
            const uint32_t cp = decodeUtf8Codepoint(s, pos);
            if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) { endAfter = pos; return cp; }
            if (cp >= 'A' && cp <= 'Z') { endAfter = pos; return cp + 32u; }
            if (cp >= 0xFF10u && cp <= 0xFF19u) { endAfter = pos; return cp - 0xFF10u + '0'; }
            if (cp > 0x7Fu && isUnicodeLetterCp(cp)) { endAfter = pos; return toLowerCodepoint(cp); }
        }
        return 0;
    };
    auto extendTrailingPunct = [](const std::string& s, size_t out) -> size_t {
        while (out < s.size()) {
            size_t probe = out;
            const uint32_t cp = decodeUtf8Codepoint(s, probe);
            if (isGraphemeExtensionCp(cp) || cp == ',' || cp == '.' || cp == '?' || cp == '!' ||
                cp == ';' || cp == ':' || cp == '"' || cp == '\'' || cp == ')' ||
                cp == 0xFF0Cu || cp == 0x3002u || cp == 0x3001u || cp == 0xFF1Fu ||
                cp == 0xFF01u || cp == 0xFF1Bu || cp == 0xFF1Au || cp == 0x2026u ||
                cp == 0x201Du || cp == 0x2019u || cp == 0x300Du || cp == 0x300Fu || cp == 0xFF09u) {
                out = probe;
            } else {
                break;
            }
        }
        return out;
    };

    PrefixMatchResult res{};
    size_t ci = 0, ni = 0, cEnd = 0, nEnd = 0;
    bool diverged = false;
    while (true) {
        const uint32_t ccp = nextNormCp(carried, ci, cEnd);
        if (ccp == 0) break;
        ++res.totalCarriedCps;
        if (!diverged) {
            const uint32_t ncp = nextNormCp(candidate, ni, nEnd);
            if (ncp != 0 && ncp == ccp) {
                ++res.matchedCps;
                res.carriedConsumedBytes = extendTrailingPunct(carried, cEnd);
                res.candidateMatchedBytes = extendTrailingPunct(candidate, nEnd);
            } else {
                diverged = true;
            }
        }
    }
    return res;
}

size_t snapToSpacedWordEnd(const std::string& s, size_t pos) {
    if (pos > 0 && pos < s.size() && !isUnspacedDominantUtf8(s)) {
        while (pos < s.size()) {
            size_t probe = pos;
            const uint32_t cp = decodeUtf8Codepoint(s, probe);
            if (isCaptionSpaceCp(cp) || isUnspacedScriptCp(cp)) break;
            pos = advanceOneGraphemeCluster(s, pos);
        }
    }
    return std::min(pos, s.size());
}

size_t matchSubstantialCarriedBytes(const std::string& carried, const std::string& candidate) {
    const auto m = matchNormalizedPrefix(carried, candidate);
    if (m.matchedCps > 0 && m.matchedCps == m.totalCarriedCps) return m.candidateMatchedBytes;
    if (m.matchedCps >= 4u && m.matchedCps * 3u >= m.totalCarriedCps * 2u) {
        return snapToSpacedWordEnd(candidate, m.candidateMatchedBytes);
    }
    return 0;
}

size_t extractPeeledSplitStart(const std::string& prevShown, const std::string& newParentText) {
    const auto pm = matchNormalizedPrefix(newParentText, prevShown);
    const size_t cut = (pm.matchedCps > 0 && pm.matchedCps == pm.totalCarriedCps)
        ? pm.candidateMatchedBytes : longestCommonCpPrefixBytes(prevShown, newParentText);
    return skipSplitSeparatorsUtf8(prevShown, cut);
}

size_t consumePeeledForChild(std::string& peeled, const std::string& childText) {
    if (peeled.empty() || childText.empty()) return 0;
    if (peeled.size() >= childText.size() &&
        peeled.compare(peeled.size() - childText.size(), childText.size(), childText) == 0) {
        peeled.clear();
        return childText.size();
    }
    const auto rev = matchNormalizedPrefix(childText, peeled);
    if (rev.matchedCps > 0 && rev.matchedCps == rev.totalCarriedCps) {
        const size_t nextStart = skipSplitSeparatorsUtf8(peeled, rev.candidateMatchedBytes);
        peeled = (nextStart < peeled.size()) ? trimAscii(peeled.substr(nextStart)) : std::string{};
        return childText.size();
    }
    if (const size_t direct = matchSubstantialCarriedBytes(peeled, childText)) {
        peeled.clear();
        return direct;
    }
    size_t scan = 0;
    for (size_t step = 0; step < 24u && scan < peeled.size(); ++step) {
        size_t uClusters = 0;
        scan = skipSplitSeparatorsUtf8(peeled, advanceOneRevealUnit(peeled, scan, uClusters));
        if (scan >= peeled.size()) break;
        const std::string sub = peeled.substr(scan);
        const auto revSub = matchNormalizedPrefix(childText, sub);
        if (revSub.matchedCps > 0 && revSub.matchedCps == revSub.totalCarriedCps) {
            const size_t nextStart = skipSplitSeparatorsUtf8(sub, revSub.candidateMatchedBytes);
            peeled = (nextStart < sub.size()) ? trimAscii(sub.substr(nextStart)) : std::string{};
            return childText.size();
        }
        if (const size_t subMatch = matchSubstantialCarriedBytes(sub, childText)) {
            peeled.clear();
            return subMatch;
        }
    }
    return 0;
}

void snapLineState(CaptionTextAnimator::LineState& line, const std::string& text) {
    line.shown = line.target = text;
    line.budget = 0.0;
}

} // namespace

void CaptionTextAnimator::clear() {
    anims_.clear();
    transfers_.clear();
    latestTailSegId_ = latestOrigSegId_ = latestTransSegId_ = 0;
    latestTailStreaming_ = false;
    origCursor_ = FocusCursorState{};
    transCursor_ = FocusCursorState{};
}

void CaptionTextAnimator::recordTransfer(uint64_t fromSegId, uint64_t toSegId, bool isTranslation,
                                         size_t fromSplitUtf8Byte, size_t carriedUtf8Bytes) {
    if (fromSegId == 0 || toSegId == 0 || fromSegId == toSegId || carriedUtf8Bytes == 0) return;
    SplitCarryTransfer fresh{};
    fresh.fromSegId = fromSegId;
    fresh.toSegId = toSegId;
    fresh.isTranslation = isTranslation;
    fresh.fromSplitUtf8Byte = fromSplitUtf8Byte;
    fresh.carriedUtf8Bytes = carriedUtf8Bytes;
    for (auto& tr : transfers_) {
        if (tr.toSegId == toSegId && tr.isTranslation == isTranslation) { tr = fresh; return; }
    }
    if (transfers_.size() >= 8u) transfers_.erase(transfers_.begin());
    transfers_.push_back(fresh);
}

const CaptionTextAnimator::SplitCarryTransfer* CaptionTextAnimator::findTransferForTarget(
    uint64_t toSegId, bool isTranslation) const {
    for (const auto& tr : transfers_) {
        if (tr.toSegId == toSegId && tr.isTranslation == isTranslation &&
            tr.originCaptured && tr.elapsedSec < tr.durationSec) return &tr;
    }
    return nullptr;
}

void CaptionTextAnimator::setCursorTarget(bool isTranslation, float xDip, float feedYDip, float heightDip,
                                          bool snapImmediate, bool lockToActiveGlide) {
    FocusCursorState& cur = isTranslation ? transCursor_ : origCursor_;
    cur.targetX = xDip;
    cur.targetFeedY = feedYDip;
    cur.targetH = std::max(10.0f, heightDip);
    cur.hasTargetPos = true;
    const float dx = cur.targetX - cur.visualX, dy = cur.targetFeedY - cur.visualFeedY;
    if (snapImmediate || !cur.hasVisualPos || cur.alpha <= 0.015f ||
        (lockToActiveGlide && (dx * dx + dy * dy <= 135.0f * 135.0f))) {
        cur.visualX = cur.targetX;
        cur.visualFeedY = cur.targetFeedY;
        cur.visualH = cur.targetH;
        cur.hasVisualPos = true;
    }
}

void CaptionTextAnimator::refreshCursorAnchors() {
    uint64_t bestOrigAnim = 0, bestTransAnim = 0;
    for (const auto& kv : anims_) {
        const uint64_t id = kv.first;
        const auto& sa = kv.second;
        if (sa.orig.isAnimating()) bestOrigAnim = std::max(bestOrigAnim, id);
        if (sa.trans.isAnimating()) bestTransAnim = std::max(bestTransAnim, id);
    }
    origCursor_.segId = bestOrigAnim ? bestOrigAnim : latestOrigSegId_;
    origCursor_.activelyStreaming = (bestOrigAnim != 0);

    transCursor_.segId = bestTransAnim ? bestTransAnim : latestTransSegId_;
    transCursor_.activelyStreaming = (bestTransAnim != 0);
}

bool CaptionTextAnimator::advanceLine(LineState& st, float dtSec, bool isTranslation, bool* outRevisedInPlace) {
    if (outRevisedInPlace) *outRevisedInPlace = false;
    if (st.target.empty()) {
        const bool hadShown = !st.shown.empty();
        st.shown.clear();
        st.budget = 0.0;
        return hadShown;
    }
    if (st.shown == st.target) return false;

    const size_t common = longestCommonCpPrefixBytes(st.shown, st.target);

    // Calm single-frame in-place update whenever earlier text was revised or shortened:
    // never play mid-line backspace/pause sweeps that jitter horizontal layout and wrap lines.
    if (common < st.shown.size()) {
        if (outRevisedInPlace && !st.shown.empty()) *outRevisedInPlace = true;
        const size_t shownClusters = countGraphemeClustersInRange(st.shown, 0, st.shown.size());
        const size_t targetClusters = countGraphemeClustersInRange(st.target, 0, st.target.size());
        if (targetClusters <= shownClusters + 2u) {
            st.shown = st.target;
            st.budget = 0.0;
            return true;
        }
        // Simultaneous early edit + new tail appended: replace the already-shown span cleanly
        // in one calm frame (snapped to a word boundary for spaced scripts), then reveal the new tail.
        const size_t snapEnd = snapToSpacedWordEnd(
            st.target, std::max(common, advanceUtf8BytesByClusters(st.target, 0, shownClusters)));
        st.shown.assign(st.target, 0, snapEnd);
        st.budget = 0.0;
        return true;
    }

    // Pure append: reveal smoothly with word-atomic steps on spaced scripts and cluster steps on unspaced scripts.
    if (st.shown.empty()) {
        size_t consumed = 0;
        const size_t firstEnd = advanceOneRevealUnit(st.target, 0, consumed);
        st.shown.assign(st.target, 0, firstEnd);
        st.budget = 0.0;
        return true;
    }
    if (dtSec <= 0.0f && st.budget < 1.0) return false;

    const size_t remClusters = countGraphemeClustersInRange(st.target, st.shown.size(), st.target.size());
    if (remClusters == 0) {
        st.shown = st.target;
        st.budget = 0.0;
        return true;
    }

    const bool unspaced = isUnspacedDominantUtf8(st.target);
    const double baseCps = unspaced
        ? (isTranslation ? (st.targetDone ? 78.0 : 62.0) : (st.targetDone ? 96.0 : 78.0))
        : (isTranslation ? (st.targetDone ? 140.0 : 110.0) : (st.targetDone ? 180.0 : 140.0));
    const double slope = unspaced ? 12.0 : 18.0;
    const double maxCps = unspaced ? 360.0 : 600.0;

    const double cpsPerSec = std::clamp(baseCps + static_cast<double>(remClusters) * slope, baseCps, maxCps);
    st.budget += cpsPerSec * static_cast<double>(dtSec);
    const size_t step = static_cast<size_t>(std::floor(st.budget));
    if (step == 0) return false;

    size_t pos = st.shown.size();
    size_t consumedTotal = 0;
    while (pos < st.target.size()) {
        size_t unitClusters = 0;
        const size_t next = advanceOneRevealUnit(st.target, pos, unitClusters);
        if (next <= pos) break;
        if (consumedTotal > 0 && consumedTotal + unitClusters > step) break;
        pos = next;
        consumedTotal += std::max<size_t>(1u, unitClusters);
        if (consumedTotal >= step) break;
    }
    // Never leave a tiny 1-char trailing punctuation stub waiting an extra frame.
    if (pos < st.target.size() && countGraphemeClustersInRange(st.target, pos, st.target.size()) <= 1u) {
        pos = st.target.size();
    }

    st.budget = std::max(0.0, st.budget - static_cast<double>(consumedTotal));
    if (pos > st.shown.size()) {
        st.shown.append(st.target, st.shown.size(), pos - st.shown.size());
        if (st.shown == st.target) st.budget = 0.0;
        return true;
    }
    return false;
}

bool CaptionTextAnimator::syncFromSegments(const std::vector<CaptionSegment>& segments,
                                           bool snapImmediate,
                                           CaptionDisplayMode displayMode) {
    displayMode_ = displayMode;
    if (segments.empty()) {
        const bool hadAny = !anims_.empty() || origCursor_.alpha > 0.01f || transCursor_.alpha > 0.01f;
        clear();
        return hadAny;
    }

    const FocusCursorState prevOrigCur = origCursor_;
    const FocusCursorState prevTransCur = transCursor_;
    const uint64_t prevLatestTailSegId = latestTailSegId_;
    const uint64_t prevLatestOrigSegId = latestOrigSegId_;
    bool immediateVisualChanged = false;

    auto isOrigVisibleInMode = [&](const CaptionSegment& s) {
        return (displayMode != CaptionDisplayMode::TranslationOnly) ||
               ((s.sameLanguage || !s.streaming) && s.translation.empty());
    };

    latestTailSegId_ = segments.back().id;
    latestTailStreaming_ = segments.back().streaming;
    latestOrigSegId_ = latestTransSegId_ = 0;
    for (const auto& s : segments) {
        const bool origVisible = isOrigVisibleInMode(s);
        const bool transVisible = (displayMode != CaptionDisplayMode::OriginalOnly);
        if (origVisible && !s.original.empty()) latestOrigSegId_ = s.id;
        if (transVisible && !s.translation.empty()) latestTransSegId_ = s.id;
    }

    const size_t firstIdx = (segments.size() > kMaxTrackedSegments) ? (segments.size() - kMaxTrackedSegments) : 0;
    std::unordered_set<uint64_t> keepIds;
    keepIds.reserve(segments.size() - firstIdx);
    for (size_t i = firstIdx; i < segments.size(); ++i) keepIds.insert(segments[i].id);

    // Collect removed segments' shown text so `merge_prev` folds carry visible words without re-typing.
    struct EvictedTrack { uint64_t mergeParentId = 0; std::string shown; };
    std::vector<EvictedTrack> evictedOrigShown, evictedTransShown;
    if (!snapImmediate) {
        std::unordered_set<uint64_t> allSegIds;
        allSegIds.reserve(segments.size());
        for (const auto& s : segments) allSegIds.insert(s.id);
        auto findMergeParent = [&](uint64_t deadId) -> uint64_t {
            for (const auto& s : segments) {
                if (std::find(s.mergedFromIds.begin(), s.mergedFromIds.end(), deadId) != s.mergedFromIds.end()) {
                    return s.id;
                }
            }
            uint64_t best = 0;
            for (const auto& s : segments) if (s.id < deadId && s.id > best) best = s.id;
            return best;
        };
        for (const auto& kv : anims_) {
            if (allSegIds.find(kv.first) == allSegIds.end()) {
                const uint64_t pId = findMergeParent(kv.first);
                if (!kv.second.orig.shown.empty()) evictedOrigShown.push_back({ pId, kv.second.orig.shown });
                if (!kv.second.trans.shown.empty()) evictedTransShown.push_back({ pId, kv.second.trans.shown });
            }
        }
    }

    bool anyOrigChanged = false, anyTransChanged = false;

    // Split continuity (handles 1->2 and 1->N splits across BOTH original and translation tracks):
    // when an existing row shrinks and child row(s) follow it, snap the parent cleanly and peel
    // already-shown text sequentially across all child rows (including frozen middle rows & reflows).
    if (!snapImmediate && segments.size() >= firstIdx + 2) {
        for (size_t i = firstIdx; i + 1 < segments.size(); ++i) {
            const CaptionSegment& prevSeg = segments[i];
            auto prevIt = anims_.find(prevSeg.id);
            if (prevIt == anims_.end()) continue;

            const std::string prevOrigShown = prevIt->second.orig.shown;
            const std::string prevTransShown = prevIt->second.trans.shown;
            const bool origShrank = prevOrigShown.size() > prevSeg.original.size() + 1;
            const bool transShrank = prevTransShown.size() > prevSeg.translation.size() + 1;
            if (!origShrank && !transShrank) continue;

            std::string peeledOrig;
            size_t curSplitByteO = 0, remOrigClusters = 0;
            if (origShrank) {
                const size_t prevC = countGraphemeClustersInRange(prevOrigShown, 0, prevOrigShown.size());
                const size_t stayC = countGraphemeClustersInRange(prevSeg.original, 0, prevSeg.original.size());
                if (prevC > stayC) remOrigClusters = prevC - stayC;
                curSplitByteO = extractPeeledSplitStart(prevOrigShown, prevSeg.original);
                if (curSplitByteO < prevOrigShown.size()) peeledOrig = trimAscii(prevOrigShown.substr(curSplitByteO));
                snapLineState(prevIt->second.orig, prevSeg.original);
                immediateVisualChanged = true;
            }
            std::string peeledTrans;
            size_t curSplitByteT = 0, remTransClusters = 0;
            if (transShrank) {
                const size_t prevC = countGraphemeClustersInRange(prevTransShown, 0, prevTransShown.size());
                const size_t stayC = countGraphemeClustersInRange(prevSeg.translation, 0, prevSeg.translation.size());
                if (prevC > stayC) remTransClusters = prevC - stayC;
                curSplitByteT = extractPeeledSplitStart(prevTransShown, prevSeg.translation);
                if (curSplitByteT < prevTransShown.size()) peeledTrans = trimAscii(prevTransShown.substr(curSplitByteT));
                snapLineState(prevIt->second.trans, prevSeg.translation);
                immediateVisualChanged = true;
            }

            const float inheritedFocus = prevIt->second.focus;
            for (size_t j = i + 1; j < segments.size() &&
                 (!peeledOrig.empty() || !peeledTrans.empty() || remOrigClusters > 0 || remTransClusters > 0); ++j) {
                const CaptionSegment& childSeg = segments[j];
                const bool childIsTail = (j + 1 == segments.size());
                const size_t childSplitByteO = curSplitByteO;
                const size_t childSplitByteT = curSplitByteT;
                const size_t exactOrigBytes = consumePeeledForChild(peeledOrig, childSeg.original);
                const size_t exactTransBytes = consumePeeledForChild(peeledTrans, childSeg.translation);
                if (!peeledOrig.empty()) {
                    const size_t nextO = prevOrigShown.find(peeledOrig, curSplitByteO);
                    if (nextO != std::string::npos) curSplitByteO = nextO;
                }
                if (!peeledTrans.empty()) {
                    const size_t nextT = prevTransShown.find(peeledTrans, curSplitByteT);
                    if (nextT != std::string::npos) curSplitByteT = nextT;
                }
                auto resolveSplitCarry = [&](size_t exactBytes, const std::string& childTxt, size_t& remC) -> size_t {
                    if (exactBytes > 0) {
                        const size_t usedC = countGraphemeClustersInRange(childTxt, 0, exactBytes);
                        remC = (remC > usedC) ? (remC - usedC) : 0;
                        return exactBytes;
                    }
                    if (childSeg.splitFromId == prevSeg.id && remC > 0 && !childTxt.empty()) {
                        const size_t keep = snapToSpacedWordEnd(childTxt, advanceUtf8BytesByClusters(childTxt, 0, remC));
                        const size_t usedC = countGraphemeClustersInRange(childTxt, 0, keep);
                        remC = (remC > usedC) ? (remC - usedC) : 0;
                        return keep;
                    }
                    return 0;
                };
                const size_t carriedOrigBytes = resolveSplitCarry(exactOrigBytes, childSeg.original, remOrigClusters);
                const size_t carriedTransBytes = resolveSplitCarry(exactTransBytes, childSeg.translation, remTransClusters);
                if (carriedOrigBytes == 0 && carriedTransBytes == 0) continue;

                const bool animOrig = isOrigVisibleInMode(childSeg);
                const bool animTrans = (displayMode != CaptionDisplayMode::OriginalOnly);

                auto existingChild = anims_.find(childSeg.id);
                if (existingChild != anims_.end()) {
                    // Reflow onto an already-existing sibling segment (`merge_prev` split-boundary reflow)
                    auto extendReflow = [&](LineState& ln, const std::string& fullTxt, size_t prependBytes, bool vis, bool& chg) {
                        if (!vis || prependBytes == 0) return;
                        size_t endBytes = prependBytes;
                        if (!ln.shown.empty() && prependBytes < fullTxt.size()) {
                            const size_t afterPrep = skipSplitSeparatorsUtf8(fullTxt, prependBytes);
                            if (afterPrep < fullTxt.size()) {
                                const size_t m = matchSubstantialCarriedBytes(ln.shown, fullTxt.substr(afterPrep));
                                if (m > 0) endBytes = std::min(fullTxt.size(), afterPrep + m);
                            }
                        }
                        ln.target = fullTxt;
                        ln.shown.assign(fullTxt, 0, std::min(fullTxt.size(), endBytes));
                        ln.budget = 0.0;
                        chg = true;
                    };
                    extendReflow(existingChild->second.orig, childSeg.original, carriedOrigBytes, animOrig, anyOrigChanged);
                    extendReflow(existingChild->second.trans, childSeg.translation, carriedTransBytes, animTrans, anyTransChanged);
                    if (animOrig && exactOrigBytes > 0) {
                        recordTransfer(prevSeg.id, childSeg.id, false, childSplitByteO, exactOrigBytes);
                    }
                    if (animTrans && exactTransBytes > 0) {
                        recordTransfer(prevSeg.id, childSeg.id, true, childSplitByteT, exactTransBytes);
                    }
                    immediateVisualChanged = true;
                    continue;
                }

                SegmentAnim childSa;
                childSa.isTail = childIsTail;
                childSa.focus = childIsTail ? 1.0f : inheritedFocus;
                childSa.orig.target = childSeg.original;
                childSa.orig.targetDone = !childSeg.streaming;
                childSa.trans.target = childSeg.translation;
                childSa.trans.targetDone = !childSeg.streaming;

                if (!animOrig || (!childIsTail && !childSeg.streaming)) {
                    childSa.orig.shown = childSeg.original;
                } else if (carriedOrigBytes > 0) {
                    childSa.orig.shown.assign(childSeg.original, 0, carriedOrigBytes);
                    anyOrigChanged = true;
                } else if (!childSa.orig.target.empty()) {
                    advanceLine(childSa.orig, 0.0f, false);
                    anyOrigChanged = true;
                }
                if (animOrig && exactOrigBytes > 0) {
                    recordTransfer(prevSeg.id, childSeg.id, false, childSplitByteO, exactOrigBytes);
                }

                if (!animTrans || (!childIsTail && !childSeg.streaming)) {
                    childSa.trans.shown = childSeg.translation;
                } else if (carriedTransBytes > 0) {
                    childSa.trans.shown.assign(childSeg.translation, 0, carriedTransBytes);
                    anyTransChanged = true;
                } else if (!childSa.trans.target.empty()) {
                    advanceLine(childSa.trans, 0.0f, true);
                    anyTransChanged = true;
                }
                if (animTrans && exactTransBytes > 0) {
                    recordTransfer(prevSeg.id, childSeg.id, true, childSplitByteT, exactTransBytes);
                }

                anims_.emplace(childSeg.id, std::move(childSa));
                immediateVisualChanged = true;
            }
        }
    }

    auto carryMergedShown = [&](uint64_t segId, LineState& line, const std::string& nextText,
                                const std::vector<EvictedTrack>& evictedList) {
        if (evictedList.empty() || line.shown.empty() || nextText.empty()) return;
        size_t parentEnd = matchSubstantialCarriedBytes(line.shown, nextText);
        if (parentEnd == 0) {
            const size_t common = longestCommonCpPrefixBytes(line.shown, nextText);
            if (common == line.shown.size()) parentEnd = common;
        }
        if (parentEnd > 0) {
            const size_t tailStart = skipSplitSeparatorsUtf8(nextText, parentEnd);
            if (tailStart < nextText.size()) {
                const std::string tail = nextText.substr(tailStart);
                for (const auto& ev : evictedList) {
                    const size_t matched = matchSubstantialCarriedBytes(ev.shown, tail);
                    if (matched > 0) {
                        line.shown.assign(nextText, 0, std::min(nextText.size(), tailStart + matched));
                        line.budget = 0.0;
                        immediateVisualChanged = true;
                        return;
                    }
                }
            }
        }
        // Fallback for clause-reordered SOV translations on `merge_prev`: preserve combined visible cluster count
        // when evicted child(ren) folded into this parent so displayed text never shrinks on Frame 0.
        size_t absorbedClusters = 0;
        for (const auto& ev : evictedList) {
            if (ev.mergeParentId == segId && !ev.shown.empty()) {
                absorbedClusters += countGraphemeClustersInRange(ev.shown, 0, ev.shown.size());
            }
        }
        if (absorbedClusters > 0) {
            const size_t keepClusters = countGraphemeClustersInRange(line.shown, 0, line.shown.size()) + absorbedClusters;
            const size_t snapBytes = snapToSpacedWordEnd(nextText, advanceUtf8BytesByClusters(nextText, 0, keepClusters));
            if (snapBytes > 0 && (snapBytes > line.shown.size() || nextText.compare(0, line.shown.size(), line.shown) != 0)) {
                line.shown.assign(nextText, 0, snapBytes);
                line.budget = 0.0;
                immediateVisualChanged = true;
            }
        }
    };

    auto updateTarget = [&](uint64_t segId, LineState& line, const std::string& nextText, bool animateTrack,
                            bool isTrans, bool& changedFlag, const std::vector<EvictedTrack>& evictedList) {
        if (!animateTrack) {
            if (line.shown != nextText || line.target != nextText) {
                snapLineState(line, nextText);
            }
            return;
        }
        if (line.target == nextText) return;
        const bool wasCaughtUp = !line.shown.empty() && line.shown == line.target;
        line.target = nextText;
        changedFlag = true;
        if (nextText.empty() && !line.shown.empty()) {
            line.shown.clear();
            line.budget = 0.0;
            immediateVisualChanged = true;
        } else {
            const size_t prevShownBytes = line.shown.size();
            carryMergedShown(segId, line, nextText, evictedList);
            if (wasCaughtUp && line.shown.size() == prevShownBytes &&
                nextText.size() > line.shown.size() &&
                nextText.compare(0, line.shown.size(), line.shown) == 0) {
                // Reveal the first newly arrived unit on Frame 0 so waking from idle has zero extra VBlank lag.
                line.budget = std::max(line.budget, 1.0);
                if (advanceLine(line, 0.0f, isTrans)) {
                    immediateVisualChanged = true;
                }
            }
        }
    };

    for (size_t i = firstIdx; i < segments.size(); ++i) {
        const CaptionSegment& seg = segments[i];
        const bool isTail = (i + 1 == segments.size());
        const bool animOrig = isOrigVisibleInMode(seg);
        const bool animTrans = (displayMode != CaptionDisplayMode::OriginalOnly);

        auto it = anims_.find(seg.id);
        if (it == anims_.end()) {
            SegmentAnim sa;
            sa.isTail = isTail;
            sa.focus = isTail ? 1.0f : 0.0f;
            sa.orig.target = seg.original;
            sa.orig.targetDone = !seg.streaming;
            sa.trans.target = seg.translation;
            sa.trans.targetDone = !seg.streaming;
            if (snapImmediate || (!isTail && !seg.streaming)) {
                sa.orig.shown = seg.original;
                sa.trans.shown = seg.translation;
                if ((animOrig && !sa.orig.shown.empty()) || (animTrans && !sa.trans.shown.empty())) {
                    immediateVisualChanged = true;
                }
            } else {
                if (!animOrig) sa.orig.shown = seg.original;
                else if (!sa.orig.target.empty() && advanceLine(sa.orig, 0.0f, false)) {
                    anyOrigChanged = immediateVisualChanged = true;
                }
                if (!animTrans) sa.trans.shown = seg.translation;
                else if (!sa.trans.target.empty() && advanceLine(sa.trans, 0.0f, true)) {
                    anyTransChanged = immediateVisualChanged = true;
                }
            }
            anims_.emplace(seg.id, std::move(sa));
        } else {
            auto& sa = it->second;
            sa.isTail = isTail;
            const std::string heldMidTurnTrans =
                (!snapImmediate && displayMode != CaptionDisplayMode::OriginalOnly &&
                 seg.streaming && !seg.sameLanguage && seg.translation.empty())
                    ? (!sa.trans.shown.empty()
                           ? sa.trans.shown
                           : ((displayMode == CaptionDisplayMode::TranslationOnly && prevLatestOrigSegId == seg.id)
                                  ? sa.orig.shown : std::string{}))
                    : std::string{};
            updateTarget(seg.id, sa.orig, seg.original, animOrig, false, anyOrigChanged, evictedOrigShown);
            sa.orig.targetDone = !seg.streaming;
            if (!heldMidTurnTrans.empty()) {
                if (sa.trans.shown != heldMidTurnTrans || sa.trans.target != heldMidTurnTrans) {
                    snapLineState(sa.trans, heldMidTurnTrans);
                    immediateVisualChanged = true;
                }
            } else {
                updateTarget(seg.id, sa.trans, seg.translation, animTrans, true, anyTransChanged, evictedTransShown);
            }
            sa.trans.targetDone = !seg.streaming;
            if (snapImmediate) {
                if ((animOrig && sa.orig.shown != sa.orig.target) ||
                    (animTrans && sa.trans.shown != sa.trans.target) ||
                    sa.focus != (isTail ? 1.0f : 0.0f)) {
                    immediateVisualChanged = true;
                }
                sa.focus = isTail ? 1.0f : 0.0f;
                snapLineState(sa.orig, sa.orig.target);
                snapLineState(sa.trans, sa.trans.target);
            } else {
                if (isTail && sa.focus != 1.0f) { sa.focus = 1.0f; immediateVisualChanged = true; }
                // Settled rows above the live tail snap immediately on any late update.
                auto snapSettled = [&](LineState& line, bool vis) {
                    if (isTail || seg.streaming || line.shown == line.target) return;
                    snapLineState(line, line.target);
                    if (vis) immediateVisualChanged = true;
                };
                snapSettled(sa.orig, animOrig);
                snapSettled(sa.trans, animTrans);
                if (animOrig && sa.orig.shown.empty() && !sa.orig.target.empty() &&
                    advanceLine(sa.orig, 0.0f, false)) {
                    immediateVisualChanged = true;
                }
                if (animTrans && sa.trans.shown.empty() && !sa.trans.target.empty() &&
                    advanceLine(sa.trans, 0.0f, true)) {
                    immediateVisualChanged = true;
                }
            }
        }
    }

    for (auto it = anims_.begin(); it != anims_.end(); ) {
        if (keepIds.find(it->first) == keepIds.end()) { it = anims_.erase(it); immediateVisualChanged = true; }
        else ++it;
    }
    for (auto it = transfers_.begin(); it != transfers_.end(); ) {
        if (snapImmediate || keepIds.find(it->toSegId) == keepIds.end()) it = transfers_.erase(it);
        else ++it;
    }

    refreshCursorAnchors();
    if (snapImmediate) {
        auto snapCur = [](FocusCursorState& c, bool live) {
            c.holdTimerSec = c.correctPulse = 0.0f;
            c.alpha = live ? 1.0f : 0.0f;
            c.lastDirtyAlpha = -1.0f;
            if (c.hasTargetPos) { c.visualX = c.targetX; c.visualFeedY = c.targetFeedY; c.visualH = c.targetH; c.hasVisualPos = true; }
        };
        snapCur(origCursor_, origTrackLive());
        snapCur(transCursor_, transTrackLive());
        if (origCursor_.alpha != prevOrigCur.alpha || transCursor_.alpha != prevTransCur.alpha) immediateVisualChanged = true;
    } else {
        if (anyOrigChanged) origCursor_.holdTimerSec = 1.85f;
        if (anyTransChanged) transCursor_.holdTimerSec = 1.85f;
        if (prevLatestTailSegId != 0 && latestTailSegId_ > prevLatestTailSegId) {
            if (origCursor_.segId != 0 && origCursor_.segId < latestTailSegId_ && !origCursor_.activelyStreaming) origCursor_.holdTimerSec = 0.0f;
            if (transCursor_.segId != 0 && transCursor_.segId < latestTailSegId_ && !transCursor_.activelyStreaming) transCursor_.holdTimerSec = 0.0f;
        }
        if ((origCursor_.alpha > 0.01f && origCursor_.segId != prevOrigCur.segId) ||
            (transCursor_.alpha > 0.01f && transCursor_.segId != prevTransCur.segId)) {
            immediateVisualChanged = true;
        }
    }
    return immediateVisualChanged;
}

bool CaptionTextAnimator::tick(float dtSec, bool sessionLiveUnpaused, bool* outVisualDirty, bool focusDimEnabled) {
    bool anyTextChanged = false, visualChanged = false, origRevised = false, transRevised = false;
    for (auto& kv : anims_) {
        auto& sa = kv.second;
        bool lineOrigRev = false, lineTransRev = false;
        if (advanceLine(sa.orig, dtSec, false, &lineOrigRev)) anyTextChanged = true;
        if (advanceLine(sa.trans, dtSec, true, &lineTransRev)) anyTextChanged = true;
        if (lineOrigRev && (sa.isTail || kv.first == latestOrigSegId_)) origRevised = true;
        if (lineTransRev && (sa.isTail || kv.first == latestTransSegId_)) transRevised = true;
        const float targetFocus = sa.isTail ? 1.0f : 0.0f;
        if (!focusDimEnabled) {
            sa.focus = targetFocus;
        } else {
            const float prevFocus = sa.focus;
            if (std::fabs(targetFocus - sa.focus) > 0.008f) {
                sa.focus += (targetFocus - sa.focus) * (1.0f - std::exp(-12.0f * dtSec));
                if (std::fabs(targetFocus - sa.focus) <= 0.008f) sa.focus = targetFocus;
            } else {
                sa.focus = targetFocus;
            }
            if (sa.focus != prevFocus) visualChanged = true;
        }
    }
    if (anyTextChanged) visualChanged = true;
    if (!transfers_.empty()) {
        visualChanged = true;
        for (auto it = transfers_.begin(); it != transfers_.end(); ) {
            it->elapsedSec += dtSec;
            if (it->elapsedSec >= it->durationSec) it = transfers_.erase(it);
            else ++it;
        }
    }
    if (origRevised) origCursor_.correctPulse = 1.0f;
    if (transRevised) transCursor_.correctPulse = 1.0f;

    const FocusCursorState prevOrigCur = origCursor_;
    const FocusCursorState prevTransCur = transCursor_;
    refreshCursorAnchors();
    auto stepCursor = [&](FocusCursorState& cur, const FocusCursorState& prev, bool trackLive) {
        if (cur.activelyStreaming || (sessionLiveUnpaused && trackLive && cur.segId != 0)) {
            cur.holdTimerSec = std::max(cur.holdTimerSec, 1.55f);
        } else if (cur.holdTimerSec > 0.0f) {
            cur.holdTimerSec = std::max(0.0f, cur.holdTimerSec - dtSec);
        }
        const float targetAlpha = (sessionLiveUnpaused && cur.segId != 0 &&
                                   (cur.activelyStreaming || trackLive || cur.holdTimerSec > 0.0f)) ? 1.0f : 0.0f;
        const float fadeRate = (targetAlpha > cur.alpha) ? 18.0f : 6.5f;
        if (std::fabs(targetAlpha - cur.alpha) > 0.008f) {
            cur.alpha += (targetAlpha - cur.alpha) * (1.0f - std::exp(-fadeRate * dtSec));
            if (std::fabs(targetAlpha - cur.alpha) <= 0.008f) cur.alpha = targetAlpha;
        } else {
            cur.alpha = targetAlpha;
        }

        if (cur.correctPulse > 0.0f) {
            const float prevPulse = cur.correctPulse;
            cur.correctPulse = std::max(0.0f, cur.correctPulse - dtSec * 3.6f);
            if (cur.correctPulse <= 0.01f) cur.correctPulse = 0.0f;
            if (cur.alpha > 0.01f && (std::fabs(cur.correctPulse - prevPulse) >= 0.01f ||
                                      (prevPulse > 0.0f && cur.correctPulse == 0.0f))) {
                visualChanged = true;
            }
        }

        if (cur.alpha <= 0.001f && targetAlpha <= 0.001f) {
            cur.hasVisualPos = cur.hasTargetPos = false;
            cur.correctPulse = 0.0f;
        } else if (cur.hasTargetPos) {
            if (!cur.hasVisualPos || cur.alpha <= 0.015f) {
                cur.visualX = cur.targetX; cur.visualFeedY = cur.targetFeedY; cur.visualH = cur.targetH;
                cur.hasVisualPos = true;
            } else {
                const float prevX = cur.visualX, prevY = cur.visualFeedY;
                const float effDt = std::min(dtSec, 0.024f);
                const float k = 1.0f - std::exp(-20.0f * effDt);
                float stepX = (cur.targetX - cur.visualX) * k, stepY = (cur.targetFeedY - cur.visualFeedY) * k;
                const float stepLen = std::hypot(stepX, stepY), maxStep = std::max(18.0f, 4200.0f * effDt);
                if (stepLen > maxStep && stepLen > 1e-4f) { stepX *= maxStep / stepLen; stepY *= maxStep / stepLen; }
                cur.visualX += stepX; cur.visualFeedY += stepY; cur.visualH += (cur.targetH - cur.visualH) * k;
                if (std::fabs(cur.targetX - cur.visualX) <= 0.25f) cur.visualX = cur.targetX;
                if (std::fabs(cur.targetFeedY - cur.visualFeedY) <= 0.25f) cur.visualFeedY = cur.targetFeedY;
                if (std::fabs(cur.targetH - cur.visualH) <= 0.12f) cur.visualH = cur.targetH;
                if (std::fabs(cur.visualX - prevX) >= 0.05f || std::fabs(cur.visualFeedY - prevY) >= 0.05f) visualChanged = true;
            }
        }

        if (cur.lastDirtyAlpha < 0.0f) cur.lastDirtyAlpha = prev.alpha;
        const bool stateSwitched =
            (cur.alpha > 0.01f || prev.alpha > 0.01f) && (cur.segId != prev.segId);
        const bool endpointSettled =
            (cur.lastDirtyAlpha > 0.001f && cur.alpha <= 0.001f) ||
            (cur.lastDirtyAlpha < 0.999f && cur.alpha >= 0.999f);
        if (std::fabs(cur.alpha - cur.lastDirtyAlpha) >= (0.45f / 255.0f) ||
            stateSwitched || endpointSettled) {
            cur.lastDirtyAlpha = cur.alpha;
            visualChanged = true;
        }
    };
    stepCursor(origCursor_, prevOrigCur, origTrackLive());
    stepCursor(transCursor_, prevTransCur, transTrackLive());
    if (outVisualDirty && visualChanged) *outVisualDirty = true;
    return anyTextChanged;
}

bool CaptionTextAnimator::hasActiveVisualTransition(bool focusDimEnabled) const {
    if (!transfers_.empty()) return true;
    if (!focusDimEnabled) return false;
    for (const auto& kv : anims_) {
        if (std::fabs((kv.second.isTail ? 1.0f : 0.0f) - kv.second.focus) > 0.01f) return true;
    }
    return false;
}

bool CaptionTextAnimator::hasActiveTyping() const {
    for (const auto& kv : anims_) {
        if (kv.second.orig.isAnimating() || kv.second.trans.isAnimating()) return true;
    }
    return false;
}

bool CaptionTextAnimator::needsContinuousVSync(bool sessionLiveUnpaused, bool focusDimEnabled) const {
    if (hasActiveVisualTransition(focusDimEnabled) || hasActiveTyping()) return true;
    auto cursorActive = [&](const FocusCursorState& cur, bool trackLive) {
        const float targetAlpha = (sessionLiveUnpaused && cur.segId != 0 &&
                                   (cur.activelyStreaming || trackLive || cur.holdTimerSec > 0.0f)) ? 1.0f : 0.0f;
        if (std::fabs(targetAlpha - cur.alpha) > 0.008f) return true;
        if (cur.alpha > 0.015f) {
            if (cur.correctPulse > 0.01f) return true;
            if (cur.hasVisualPos && cur.hasTargetPos &&
                (std::fabs(cur.targetX - cur.visualX) > 0.25f ||
                 std::fabs(cur.targetFeedY - cur.visualFeedY) > 0.25f)) {
                return true;
            }
        }
        return false;
    };
    return cursorActive(origCursor_, origTrackLive()) ||
           cursorActive(transCursor_, transTrackLive());
}

bool CaptionTextAnimator::hasPendingCursorHold(bool sessionLiveUnpaused) const {
    auto cursorHolding = [&](const FocusCursorState& cur, bool trackLive) {
        return !cur.activelyStreaming && !trackLive && cur.alpha > 0.015f &&
               sessionLiveUnpaused && cur.holdTimerSec > 0.0f;
    };
    return cursorHolding(origCursor_, origTrackLive()) ||
           cursorHolding(transCursor_, transTrackLive());
}

void CaptionTextAnimator::expireCursorHolds() {
    if (!origCursor_.activelyStreaming && !origTrackLive()) origCursor_.holdTimerSec = 0.0f;
    if (!transCursor_.activelyStreaming && !transTrackLive()) transCursor_.holdTimerSec = 0.0f;
}

bool CaptionTextAnimator::hasActiveMotion(bool sessionLiveUnpaused, bool focusDimEnabled) const {
    return needsContinuousVSync(sessionLiveUnpaused, focusDimEnabled) || hasPendingCursorHold(sessionLiveUnpaused);
}

const std::string& CaptionTextAnimator::displayedOriginal(const CaptionSegment& seg) const {
    auto it = anims_.find(seg.id);
    return (it != anims_.end()) ? it->second.orig.shown : seg.original;
}

const std::string& CaptionTextAnimator::displayedTranslation(const CaptionSegment& seg) const {
    auto it = anims_.find(seg.id);
    return (it != anims_.end()) ? it->second.trans.shown : seg.translation;
}

float CaptionTextAnimator::segmentFocusFactor(uint64_t segId, bool isTail, bool tallFeedMode) const {
    if (tallFeedMode || isTail) return 1.0f;
    auto it = anims_.find(segId);
    return (it != anims_.end()) ? std::clamp(it->second.focus, 0.0f, 1.0f) : 0.0f;
}

bool CaptionTextAnimator::isLineAnimating(uint64_t segId, bool isTranslation) const {
    auto it = anims_.find(segId);
    if (it == anims_.end()) return false;
    if (isTranslation) {
        return it->second.trans.isAnimating() ||
               (displayMode_ == CaptionDisplayMode::TranslationOnly &&
                it->second.trans.target.empty() && it->second.orig.isAnimating());
    }
    return it->second.orig.isAnimating();
}

size_t CaptionTextAnimator::longestCommonPrefixBytes(const std::string& a, const std::string& b) {
    return longestCommonCpPrefixBytes(a, b);
}
size_t CaptionTextAnimator::countClustersInRange(const std::string& s, size_t startByte, size_t endByte) {
    return countGraphemeClustersInRange(s, startByte, endByte);
}
size_t CaptionTextAnimator::advanceBytesByClusters(const std::string& s, size_t startByte, size_t maxClusters) {
    return advanceUtf8BytesByClusters(s, startByte, maxClusters);
}
size_t CaptionTextAnimator::snapWordEnd(const std::string& s, size_t pos) {
    return snapToSpacedWordEnd(s, pos);
}
size_t CaptionTextAnimator::skipSplitSeparators(const std::string& s, size_t pos) {
    return skipSplitSeparatorsUtf8(s, pos);
}
size_t CaptionTextAnimator::matchCarriedBytes(const std::string& carried, const std::string& candidate) {
    return matchSubstantialCarriedBytes(carried, candidate);
}
size_t CaptionTextAnimator::extractPeeledStart(const std::string& prevShown, const std::string& newParentText) {
    return extractPeeledSplitStart(prevShown, newParentText);
}
size_t CaptionTextAnimator::consumePeeledChild(std::string& peeled, const std::string& childText) {
    return consumePeeledForChild(peeled, childText);
}

} // namespace ui
} // namespace hoverdict
