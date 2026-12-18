#include "ui/caption_animator.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace hoverdict {
namespace ui {

namespace {

bool isGraphemeExtensionCp(uint32_t cp) {
    if (cp < 0x0300u) return false;
    return (cp >= 0x0300u && cp <= 0x036Fu) ||
           (cp >= 0x0483u && cp <= 0x0489u) ||
           (cp >= 0x0591u && cp <= 0x05C7u) ||
           (cp >= 0x064Bu && cp <= 0x065Fu) || cp == 0x0670u ||
           cp == 0x0E31u || (cp >= 0x0E34u && cp <= 0x0E3Au) || (cp >= 0x0E47u && cp <= 0x0E4Eu) ||
           (cp >= 0x1AB0u && cp <= 0x1AFFu) || (cp >= 0x1DC0u && cp <= 0x1DFFu) ||
           cp == 0x200Du || (cp >= 0x20D0u && cp <= 0x20FFu) ||
           (cp >= 0x302Au && cp <= 0x302Fu) || cp == 0x3099u || cp == 0x309Au ||
           (cp >= 0xFE00u && cp <= 0xFE0Fu) || (cp >= 0xFE20u && cp <= 0xFE2Fu) ||
           (cp >= 0x1F3FBu && cp <= 0x1F3FFu) || (cp >= 0xE0100u && cp <= 0xE01EFu);
}

size_t advanceOneGraphemeCluster(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    uint32_t prevCp = decodeUtf8Codepoint(s, pos);
    while (pos < s.size()) {
        size_t probe = pos;
        const uint32_t nextCp = decodeUtf8Codepoint(s, probe);
        if (prevCp == 0x200Du || isGraphemeExtensionCp(nextCp)) {
            pos = probe;
            prevCp = nextCp;
        } else {
            break;
        }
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

size_t retreatUtf8BytesByClusters(const std::string& s, size_t minByte, size_t maxClusters) {
    size_t pos = s.size(), count = 0;
    while (pos > minByte && count < maxClusters) {
        const size_t prev = retreatOneGraphemeCluster(s, pos, minByte);
        if (prev >= pos) break;
        pos = prev;
        ++count;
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

size_t matchCarriedPrefixBytes(const std::string& carried, const std::string& nextOrig) {
    auto nextNormCp = [](const std::string& s, size_t& pos, size_t& endAfter) -> uint32_t {
        while (pos < s.size()) {
            const uint32_t cp = decodeUtf8Codepoint(s, pos);
            if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) { endAfter = pos; return cp; }
            if (cp >= 'A' && cp <= 'Z') { endAfter = pos; return cp + 32u; }
            if (cp > 0x7Fu && isUnicodeLetterCp(cp)) { endAfter = pos; return toLowerCodepoint(cp); }
        }
        return 0;
    };

    size_t ci = 0, ni = 0, cEnd = 0, nEnd = 0, matchedCps = 0;
    while (true) {
        const uint32_t ccp = nextNormCp(carried, ci, cEnd);
        if (ccp == 0) break;
        const uint32_t ncp = nextNormCp(nextOrig, ni, nEnd);
        if (ncp == 0 || ncp != ccp) return 0;
        ++matchedCps;
    }
    if (matchedCps == 0 || nEnd == 0) return 0;
    size_t out = nEnd;
    while (out < nextOrig.size()) {
        size_t probe = out;
        const uint32_t cp = decodeUtf8Codepoint(nextOrig, probe);
        if (isGraphemeExtensionCp(cp) || cp == ',' || cp == '.' || cp == '?' || cp == '!' ||
            cp == ';' || cp == ':' || cp == 0xFF0Cu || cp == 0x3002u || cp == 0x3001u) {
            out = probe;
        } else {
            break;
        }
    }
    return out;
}

} // namespace

void CaptionTextAnimator::SplitCarryTransfer::resolveGlideOrigin(
    float targetLeftX, float targetViewportY, float viewportRightX,
    float currentScrollY, float fallbackContentWidthDip,
    float& outDrawX, float& outDrawY) const {
    if (!originCaptured) {
        outDrawX = targetLeftX;
        outDrawY = targetViewportY;
        return;
    }
    const float u = std::clamp(progress, 0.0f, 1.0f);
    const float inv = 1.0f - u;
    const float ease = 1.0f - inv * inv * inv;
    const float effWidth = (carriedWidthDip > 0.5f) ? carriedWidthDip : fallbackContentWidthDip;
    const float safeFromX = std::min(fromX, std::max(targetLeftX, viewportRightX - effWidth - 8.0f));
    const float originVpY = hasFeedAnchor ? (fromFeedY - currentScrollY) : fromViewportY;
    outDrawX = safeFromX + (targetLeftX - safeFromX) * ease;
    outDrawY = originVpY + (targetViewportY - originVpY) * ease;
}

void CaptionTextAnimator::clear() {
    anims_.clear();
    transfers_.clear();
    latestTailSegId_ = latestOrigSegId_ = latestTransSegId_ = 0;
    latestTailStreaming_ = false;
    origCursor_ = FocusCursorState{};
    transCursor_ = FocusCursorState{};
    transCursor_.pulse = 0.35f;
}

void CaptionTextAnimator::refreshCursorAnchors() {
    uint64_t bestOrigCorr = 0, bestOrigAnim = 0, bestTransCorr = 0, bestTransAnim = 0;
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
        const bool hadShown = !st.shown.empty();
        st.shown.clear();
        st.budget = 0.0;
        st.pauseTimerSec = 0.0f;
        st.erasing = st.retyping = false;
        return hadShown;
    }
    if (st.shown == st.target) {
        st.erasing = st.retyping = false;
        st.pauseTimerSec = 0.0f;
        return false;
    }

    const size_t common = longestCommonCpPrefixBytes(st.shown, st.target);
    if (common < st.shown.size()) {
        const size_t shownCps = countGraphemeClustersInRange(st.shown, 0, st.shown.size());
        const size_t eraseCps = countGraphemeClustersInRange(st.shown, common, st.shown.size());
        if (shownCps >= 18 && eraseCps > 24 && common * 4 < st.shown.size()) {
            st.shown = st.target;
            st.budget = 0.0;
            st.pauseTimerSec = 0.0f;
            st.erasing = st.retyping = false;
            return true;
        }

        st.erasing = true;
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

        const size_t newEnd = retreatUtf8BytesByClusters(st.shown, common, step);
        if (newEnd < st.shown.size()) {
            st.shown.erase(newEnd);
            st.retyping = true;
            if (st.shown.size() <= common) {
                st.erasing = false;
                st.budget = 0.0;
                st.pauseTimerSec = (st.shown.size() < st.target.size()) ? 0.032f : 0.0f;
                if (st.shown == st.target) st.retyping = false;
            }
            return true;
        }
        return false;
    }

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
        const size_t firstEnd = advanceUtf8BytesByClusters(st.target, 0, cjk ? 1u : 2u);
        st.shown.assign(st.target, 0, firstEnd);
        st.budget = 0.0;
        if (st.shown == st.target) st.retyping = false;
        return true;
    }
    if (dtSec <= 0.0f) return false;

    const size_t remClusters = countGraphemeClustersInRange(st.target, st.shown.size(), st.target.size());
    if (remClusters == 0) {
        st.shown = st.target;
        st.retyping = false;
        return true;
    }

    double baseCps = 0.0, slope = 0.0, maxCps = 360.0;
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

    const double cpsPerSec = std::clamp(baseCps + static_cast<double>(remClusters) * slope, baseCps, maxCps);
    st.budget += cpsPerSec * static_cast<double>(dtSec);
    size_t step = static_cast<size_t>(std::floor(st.budget));
    if (step == 0) return false;
    st.budget -= static_cast<double>(step);
    step = std::min(step, remClusters);

    const size_t nextEnd = advanceUtf8BytesByClusters(st.target, st.shown.size(), step);
    if (nextEnd > st.shown.size()) {
        st.shown.assign(st.target, 0, nextEnd);
        if (st.shown == st.target) st.retyping = false;
        return true;
    }
    return false;
}

bool CaptionTextAnimator::syncFromSegments(const std::vector<CaptionSegment>& segments, bool snapImmediate) {
    if (segments.empty()) {
        const bool hadAny = !anims_.empty() || !transfers_.empty() ||
                            origCursor_.alpha > 0.01f || transCursor_.alpha > 0.01f;
        clear();
        return hadAny;
    }

    const FocusCursorState prevOrigCur = origCursor_;
    const FocusCursorState prevTransCur = transCursor_;
    bool immediateVisualChanged = false;

    latestTailSegId_ = segments.back().id;
    latestTailStreaming_ = segments.back().streaming;
    latestOrigSegId_ = latestTransSegId_ = 0;
    for (const auto& s : segments) {
        if (!s.original.empty()) latestOrigSegId_ = s.id;
        if (!s.translation.empty()) latestTransSegId_ = s.id;
    }

    const size_t firstIdx = (segments.size() > kMaxTrackedSegments) ? (segments.size() - kMaxTrackedSegments) : 0;
    std::unordered_set<uint64_t> keepIds;
    keepIds.reserve(segments.size() - firstIdx);
    bool anyOrigChanged = false, anyTransChanged = false;

    if (snapImmediate) {
        if (!transfers_.empty()) immediateVisualChanged = true;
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

            const size_t matchedBytes = matchCarriedPrefixBytes(trimAscii(prevShown.substr(splitStart)), nextSeg.original);
            if (matchedBytes == 0) continue;

            prevIt->second.orig.shown = prevSeg.original;
            prevIt->second.orig.target = prevSeg.original;
            prevIt->second.orig.erasing = prevIt->second.orig.retyping = false;
            prevIt->second.orig.pauseTimerSec = 0.0f;
            prevIt->second.orig.budget = 0.0;

            SegmentAnim nextSa;
            nextSa.isTail = (i + 2 == segments.size());
            nextSa.focus = nextSa.isTail ? 1.0f : 0.0f;
            nextSa.orig.target = nextSeg.original;
            nextSa.orig.shown.assign(nextSeg.original, 0, matchedBytes);
            nextSa.orig.targetDone = !nextSeg.streaming;
            nextSa.trans.target = nextSeg.translation;
            nextSa.trans.targetDone = !nextSeg.streaming;
            if (!nextSa.trans.target.empty()) advanceLine(nextSa.trans, 0.0f, true);
            anims_.emplace(nextSeg.id, std::move(nextSa));

            transfers_.erase(std::remove_if(transfers_.begin(), transfers_.end(), [&](const SplitCarryTransfer& t) {
                return t.toSegId == nextSeg.id;
            }), transfers_.end());
            SplitCarryTransfer tr;
            tr.fromSegId = prevSeg.id;
            tr.toSegId = nextSeg.id;
            tr.fromSplitUtf8Byte = splitStart;
            tr.carriedUtf8Bytes = matchedBytes;
            transfers_.push_back(tr);
            anyOrigChanged = true;
            immediateVisualChanged = true;
        }
    }

    auto updateTarget = [&](LineState& line, const std::string& nextText, bool& changedFlag) {
        if (line.target == nextText) return;
        const bool wasCaughtUp = !line.shown.empty() && line.shown == line.target;
        line.target = nextText;
        changedFlag = true;
        if (nextText.empty() && !line.shown.empty()) {
            line.shown.clear();
            line.budget = 0.0;
            line.pauseTimerSec = 0.0f;
            line.erasing = line.retyping = false;
            immediateVisualChanged = true;
        } else if (wasCaughtUp && nextText.size() > line.shown.size() &&
                   nextText.compare(0, line.shown.size(), line.shown) == 0) {
            // Prime 1 grapheme so waking from idle reveals the first newly arrived character on the very next VBlank.
            line.budget = std::max(line.budget, 1.0);
        }
    };

    for (size_t i = firstIdx; i < segments.size(); ++i) {
        const CaptionSegment& seg = segments[i];
        keepIds.insert(seg.id);
        const bool isTail = (i + 1 == segments.size());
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
                if (!sa.orig.shown.empty() || !sa.trans.shown.empty()) immediateVisualChanged = true;
            } else {
                if (!sa.orig.target.empty() && advanceLine(sa.orig, 0.0f, false)) {
                    anyOrigChanged = true;
                    immediateVisualChanged = true;
                }
                if (!sa.trans.target.empty() && advanceLine(sa.trans, 0.0f, true)) {
                    anyTransChanged = true;
                    immediateVisualChanged = true;
                }
            }
            anims_.emplace(seg.id, std::move(sa));
        } else {
            auto& sa = it->second;
            sa.isTail = isTail;
            updateTarget(sa.orig, seg.original, anyOrigChanged);
            sa.orig.targetDone = !seg.streaming;
            updateTarget(sa.trans, seg.translation, anyTransChanged);
            sa.trans.targetDone = !seg.streaming;
            if (snapImmediate) {
                if (sa.orig.shown != sa.orig.target || sa.trans.shown != sa.trans.target ||
                    sa.focus != (isTail ? 1.0f : 0.0f)) {
                    immediateVisualChanged = true;
                }
                sa.focus = isTail ? 1.0f : 0.0f;
                sa.orig.shown = sa.orig.target;
                sa.orig.erasing = sa.orig.retyping = false;
                sa.orig.pauseTimerSec = 0.0f;
                sa.orig.budget = 0.0;
                sa.trans.shown = sa.trans.target;
                sa.trans.erasing = sa.trans.retyping = false;
                sa.trans.pauseTimerSec = 0.0f;
                sa.trans.budget = 0.0;
            } else {
                if (isTail && sa.focus != 1.0f) { sa.focus = 1.0f; immediateVisualChanged = true; }
                if (sa.orig.shown.empty() && !sa.orig.target.empty() && advanceLine(sa.orig, 0.0f, false)) {
                    immediateVisualChanged = true;
                }
                if (sa.trans.shown.empty() && !sa.trans.target.empty() && advanceLine(sa.trans, 0.0f, true)) {
                    immediateVisualChanged = true;
                }
            }
        }
    }

    for (auto it = anims_.begin(); it != anims_.end(); ) {
        if (keepIds.find(it->first) == keepIds.end()) {
            it = anims_.erase(it);
            immediateVisualChanged = true;
        } else {
            ++it;
        }
    }
    transfers_.erase(std::remove_if(transfers_.begin(), transfers_.end(), [&](const SplitCarryTransfer& t) {
        return keepIds.find(t.toSegId) == keepIds.end();
    }), transfers_.end());

    refreshCursorAnchors();
    if (snapImmediate) {
        origCursor_.holdTimerSec = transCursor_.holdTimerSec = 0.0f;
        origCursor_.alpha = (latestTailStreaming_ && origCursor_.segId != 0) ? 1.0f : 0.0f;
        transCursor_.alpha = (latestTailStreaming_ && transCursor_.segId != 0) ? 1.0f : 0.0f;
        origCursor_.lastDirtyAlpha = transCursor_.lastDirtyAlpha = -1.0f;
        if (origCursor_.alpha != prevOrigCur.alpha || transCursor_.alpha != prevTransCur.alpha) {
            immediateVisualChanged = true;
        }
    } else {
        if (anyOrigChanged) origCursor_.holdTimerSec = 1.85f;
        if (anyTransChanged) transCursor_.holdTimerSec = 1.85f;
        if ((origCursor_.alpha > 0.01f && origCursor_.segId != prevOrigCur.segId) ||
            (transCursor_.alpha > 0.01f && transCursor_.segId != prevTransCur.segId)) {
            immediateVisualChanged = true;
        }
    }
    return immediateVisualChanged;
}

bool CaptionTextAnimator::tick(float dtSec, bool sessionLiveUnpaused, bool* outVisualDirty) {
    bool anyTextChanged = false;
    bool visualChanged = false;
    for (auto& kv : anims_) {
        auto& sa = kv.second;
        if (advanceLine(sa.orig, dtSec, false)) anyTextChanged = true;
        if (advanceLine(sa.trans, dtSec, true)) anyTextChanged = true;
        const float prevFocus = sa.focus;
        const float targetFocus = sa.isTail ? 1.0f : 0.0f;
        if (std::fabs(targetFocus - sa.focus) > 0.008f) {
            sa.focus += (targetFocus - sa.focus) * (1.0f - std::exp(-12.0f * dtSec));
            if (std::fabs(targetFocus - sa.focus) <= 0.008f) sa.focus = targetFocus;
        } else {
            sa.focus = targetFocus;
        }
        if (sa.focus != prevFocus) visualChanged = true;
    }
    if (anyTextChanged) visualChanged = true;

    for (auto it = transfers_.begin(); it != transfers_.end(); ) {
        visualChanged = true;
        it->progress = std::min(1.0f, it->progress + dtSec / std::max(0.05f, it->durationSec));
        if (it->progress >= 1.0f) it = transfers_.erase(it);
        else ++it;
    }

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

        if (cur.lastDirtyAlpha < 0.0f) {
            cur.lastDirtyAlpha = prev.alpha;
        }
        const bool stateSwitched =
            (cur.alpha > 0.01f || prev.alpha > 0.01f) &&
            (cur.segId != prev.segId || cur.correcting != prev.correcting);
        const bool endpointSettled =
            (cur.lastDirtyAlpha > 0.001f && cur.alpha <= 0.001f) ||
            (cur.lastDirtyAlpha < 0.999f && cur.alpha >= 0.999f);
        if (std::fabs(cur.alpha - cur.lastDirtyAlpha) >= (0.45f / 255.0f) ||
            stateSwitched || endpointSettled) {
            cur.lastDirtyAlpha = cur.alpha;
            visualChanged = true;
        }
    };
    stepCursor(origCursor_, prevOrigCur, latestTailStreaming_);
    stepCursor(transCursor_, prevTransCur, latestTailStreaming_ && latestTransSegId_ != 0);
    if (outVisualDirty && visualChanged) *outVisualDirty = true;
    return anyTextChanged;
}

bool CaptionTextAnimator::hasActiveVisualTransition() const {
    if (!transfers_.empty()) return true;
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

bool CaptionTextAnimator::needsContinuousVSync(bool sessionLiveUnpaused) const {
    if (hasActiveVisualTransition() || hasActiveTyping()) return true;
    auto cursorFading = [&](const FocusCursorState& cur, bool trackLive) {
        const float targetAlpha = (sessionLiveUnpaused && cur.segId != 0 &&
                                   (cur.activelyStreaming || trackLive || cur.holdTimerSec > 0.0f)) ? 1.0f : 0.0f;
        return std::fabs(targetAlpha - cur.alpha) > 0.008f;
    };
    return cursorFading(origCursor_, latestTailStreaming_) ||
           cursorFading(transCursor_, latestTailStreaming_ && latestTransSegId_ != 0);
}

bool CaptionTextAnimator::hasPendingCursorHold(bool sessionLiveUnpaused) const {
    auto cursorHolding = [&](const FocusCursorState& cur, bool trackLive) {
        return !cur.activelyStreaming && !trackLive && cur.alpha > 0.015f &&
               sessionLiveUnpaused && cur.holdTimerSec > 0.0f;
    };
    return cursorHolding(origCursor_, latestTailStreaming_) ||
           cursorHolding(transCursor_, latestTailStreaming_ && latestTransSegId_ != 0);
}

void CaptionTextAnimator::expireCursorHolds() {
    if (!origCursor_.activelyStreaming && !latestTailStreaming_) origCursor_.holdTimerSec = 0.0f;
    if (!transCursor_.activelyStreaming && !(latestTailStreaming_ && latestTransSegId_ != 0)) {
        transCursor_.holdTimerSec = 0.0f;
    }
}

bool CaptionTextAnimator::hasActiveMotion(bool sessionLiveUnpaused) const {
    if (needsContinuousVSync(sessionLiveUnpaused)) return true;
    return hasPendingCursorHold(sessionLiveUnpaused);
}

const CaptionTextAnimator::SplitCarryTransfer* CaptionTextAnimator::findTransferForTarget(uint64_t toSegId) const {
    for (const auto& tr : transfers_) if (tr.toSegId == toSegId) return &tr;
    return nullptr;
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

// =============================================================================
// CaptionPresentationState
// =============================================================================

void CaptionPresentationState::resetForShow(const CaptionViewSnapshot& initialSnap,
                                            bool initialTransparent,
                                            uint64_t nowMs,
                                            uint64_t holdDurationMs) {
    liveSnapshot = displayedSnapshot = initialSnap;
    hoverFrozen = hasPendingFrozenSnapshot = false;
    transparentMode = initialTransparent;
    backdropMix = transparentMode ? 0.0f : 1.0f;
    pinnedToLive = true;
    scrollY = targetScrollY = minScrollY = maxScrollY = totalFeedHeightDip = 0.0f;
    unlockZoneHovered = unlockPillHovered = false;
    unlockReveal = fadeAlpha = 0.0f;
    toolbarHoldUntilMs = locked ? 0 : (nowMs + holdDurationMs);
    toolbarReveal = locked ? 0.0f : 1.0f;
    glassMix = (transparentMode && !locked) ? 1.0f : 0.0f;
    lastRenderedMeter = -1.0f;
    textAnim.syncFromSegments(displayedSnapshot.segments, /*snapImmediate=*/true);
}

void CaptionPresentationState::resetForHide() {
    locked = false;
    hoverFrozen = hasPendingFrozenSnapshot = mouseInside = false;
    unlockZoneHovered = unlockPillHovered = false;
    toolbarHoldUntilMs = 0;
    toolbarReveal = unlockReveal = glassMix = 0.0f;
    lastRenderedMeter = -1.0f;
}

bool CaptionPresentationState::receiveSnapshot(const CaptionViewSnapshot& snap,
                                               bool* outImmediateVisualChange) {
    if (outImmediateVisualChange) *outImmediateVisualChange = false;
    liveSnapshot = snap;
    if (hoverFrozen) { hasPendingFrozenSnapshot = true; return false; }

    // Ignore non-visual metadata-only snapshot notifications (e.g. hearingSpeech / meterLevel ticks)
    // so the UI never rebuilds text layouts or wakes the VSync loop when nothing visible changed.
    bool chromeOrStructDiff = false;
    bool segContentOrFlagDiff = false;
    if (displayedSnapshot.active != snap.active ||
        displayedSnapshot.paused != snap.paused ||
        displayedSnapshot.source != snap.source ||
        displayedSnapshot.displayMode != snap.displayMode ||
        displayedSnapshot.isErrorStatus != snap.isErrorStatus ||
        displayedSnapshot.statusText != snap.statusText ||
        displayedSnapshot.segments.size() != snap.segments.size()) {
        chromeOrStructDiff = true;
    } else {
        for (size_t i = 0; i < displayedSnapshot.segments.size(); ++i) {
            const auto& x = displayedSnapshot.segments[i];
            const auto& y = snap.segments[i];
            if (x.id != y.id || x.sameLanguage != y.sameLanguage) {
                chromeOrStructDiff = true;
                break;
            }
            if (x.streaming != y.streaming || x.original != y.original || x.translation != y.translation) {
                segContentOrFlagDiff = true;
            }
        }
    }
    displayedSnapshot = snap;
    if (!chromeOrStructDiff && !segContentOrFlagDiff) return false;
    const bool animImmediate = textAnim.syncFromSegments(displayedSnapshot.segments, /*snapImmediate=*/false);
    if (outImmediateVisualChange) *outImmediateVisualChange = chromeOrStructDiff || animImmediate;
    return true;
}

bool CaptionPresentationState::setHoverFreeze(bool frozen, bool& outThawedSnapshot) {
    outThawedSnapshot = false;
    if (hoverFrozen == frozen) return false;
    hoverFrozen = frozen;
    if (!frozen && hasPendingFrozenSnapshot) {
        hasPendingFrozenSnapshot = false;
        displayedSnapshot = liveSnapshot;
        textAnim.syncFromSegments(displayedSnapshot.segments, /*snapImmediate=*/false);
        outThawedSnapshot = true;
    }
    return true;
}

bool CaptionPresentationState::setTransparent(bool transparent) {
    if (transparentMode == transparent) return false;
    transparentMode = transparent;
    if (transparentMode && !locked && mouseInside) glassMix = 1.0f;
    return true;
}

bool CaptionPresentationState::stepChromeAndMeter(
    float dtSec, uint64_t nowMs, bool sampleMeter, float rawMeter,
    bool& outChromeMoving, bool& outVisualDirty) {
    bool keepRunning = false;
    outChromeMoving = false;
    auto approach = [&](float& val, float target, float rate, float eps, bool markChrome) {
        if (std::fabs(target - val) > eps) {
            val += (target - val) * (1.0f - std::exp(-rate * dtSec));
            outVisualDirty = true;
            if (markChrome) outChromeMoving = true;
            if (std::fabs(target - val) > eps) keepRunning = true;
            else val = target;
        } else {
            val = target;
        }
    };

    const bool holdToolbar = (toolbarHoldUntilMs != 0 && nowMs < toolbarHoldUntilMs);
    const bool keepGlassUnderCard = (!transparentMode && backdropMix < 0.99f && glassMix > 0.01f);
    const bool wantGlass = !locked && ((transparentMode && (mouseInside || holdToolbar)) || keepGlassUnderCard);
    const float targetToolbar = locked ? 0.0f : ((!transparentMode || mouseInside || holdToolbar) ? 1.0f : 0.0f);

    approach(toolbarReveal, targetToolbar, 18.0f, 0.006f, true);
    approach(unlockReveal, (locked && (unlockZoneHovered || unlockPillHovered)) ? 1.0f : 0.0f, 18.0f, 0.006f, true);
    approach(backdropMix, transparentMode ? 0.0f : 1.0f, 16.0f, 0.006f, true);
    if (!transparentMode && backdropMix >= 0.99f) glassMix = 0.0f;
    else approach(glassMix, wantGlass ? 1.0f : 0.0f, wantGlass ? 22.0f : 16.0f, 0.006f, true);

    if (sampleMeter && isMeterVisible()) {
        const float targetMeter = isSessionLiveUnpaused() ? std::clamp(rawMeter, 0.0f, 1.0f) : 0.0f;
        if (std::fabs(targetMeter - liveMeterSmoothed) > 0.004f) {
            const float rate = (targetMeter > liveMeterSmoothed) ? 22.0f : 10.0f;
            liveMeterSmoothed += (targetMeter - liveMeterSmoothed) * (1.0f - std::exp(-rate * dtSec));
            if (std::fabs(targetMeter - liveMeterSmoothed) <= 0.004f) liveMeterSmoothed = targetMeter;
        } else {
            liveMeterSmoothed = targetMeter;
        }
        const bool meterSettledZero = (lastRenderedMeter > 0.004f && liveMeterSmoothed <= 0.004f);
        if (lastRenderedMeter < 0.0f) {
            lastRenderedMeter = liveMeterSmoothed;
            if (liveMeterSmoothed > 0.004f) outVisualDirty = true;
        } else if (std::fabs(liveMeterSmoothed - lastRenderedMeter) >= 0.020f || meterSettledZero) {
            lastRenderedMeter = liveMeterSmoothed;
            outVisualDirty = true;
        }
    } else if (!isSessionLiveUnpaused() && liveMeterSmoothed > 0.004f) {
        liveMeterSmoothed = 0.0f;
        lastRenderedMeter = 0.0f;
        outVisualDirty = true;
    }
    return keepRunning;
}

bool CaptionPresentationState::stepIdleMeter(float dtSec, float rawMeter) {
    if (!isMeterVisible()) return false;
    const float targetMeter = isSessionLiveUnpaused() ? std::clamp(rawMeter, 0.0f, 1.0f) : 0.0f;
    if (std::fabs(targetMeter - liveMeterSmoothed) > 0.006f) {
        const float rate = (targetMeter > liveMeterSmoothed) ? 18.0f : 9.0f;
        liveMeterSmoothed += (targetMeter - liveMeterSmoothed) * (1.0f - std::exp(-rate * dtSec));
        if (std::fabs(targetMeter - liveMeterSmoothed) <= 0.006f) liveMeterSmoothed = targetMeter;
    } else {
        liveMeterSmoothed = targetMeter;
    }
    const bool settledZero = (lastRenderedMeter > 0.006f && liveMeterSmoothed <= 0.006f);
    if (lastRenderedMeter < 0.0f || std::fabs(liveMeterSmoothed - lastRenderedMeter) >= 0.025f || settledZero) {
        lastRenderedMeter = liveMeterSmoothed;
        return true;
    }
    return false;
}

CaptionScrollAnchor CaptionPresentationState::captureScrollAnchor(
    const std::vector<CaptionFeedBlockMetric>& prevBlocks) const {
    CaptionScrollAnchor anchor;
    if (prevBlocks.empty()) return anchor;
    anchor.hadBlocks = true;
    size_t idx = prevBlocks.size();
    for (size_t i = 0; i < prevBlocks.size(); ++i) {
        if (prevBlocks[i].feedTopDip + prevBlocks[i].heightDip >= scrollY) { idx = i; break; }
    }
    if (idx == prevBlocks.size()) idx = prevBlocks.size() - 1;
    anchor.primarySegId = prevBlocks[idx].segmentId;
    anchor.primaryRelY = scrollY - prevBlocks[idx].feedTopDip;
    if (idx + 1 < prevBlocks.size()) {
        anchor.fallbackSegId = prevBlocks[idx + 1].segmentId;
        anchor.fallbackRelY = scrollY - prevBlocks[idx + 1].feedTopDip;
    }
    return anchor;
}

void CaptionPresentationState::reconcileFeedScroll(
    const std::vector<CaptionFeedBlockMetric>& newBlocks,
    float newTotalFeedHeightDip, float bodyHeightDip,
    const CaptionScrollAnchor& anchor, bool snapImmediate) {
    totalFeedHeightDip = newTotalFeedHeightDip;
    if (newBlocks.empty()) {
        totalFeedHeightDip = minScrollY = maxScrollY = scrollY = targetScrollY = 0.0f;
        pinnedToLive = true;
        return;
    }

    const float bodyH = std::max(32.0f, bodyHeightDip);
    const float bottomScrollY = totalFeedHeightDip - bodyH;
    minScrollY = std::min(0.0f, bottomScrollY);
    maxScrollY = bottomScrollY;
    const float liveMinClamp = std::min(minScrollY, -bodyH);
    const float hi = maxScrollY + (snapImmediate ? 0.0f : kLiveShrinkOverscrollDip);

    if ((snapImmediate || !anchor.hadBlocks) && pinnedToLive) {
        scrollY = targetScrollY = maxScrollY;
        return;
    }

    auto findBlockTop = [&](uint64_t segId, float& outTop) -> bool {
        if (segId == 0) return false;
        for (const auto& blk : newBlocks) {
            if (blk.segmentId == segId) { outTop = blk.feedTopDip; return true; }
        }
        return false;
    };

    float matchedTop = 0.0f, matchedRelY = 0.0f;
    bool hasMatch = false;
    if (findBlockTop(anchor.primarySegId, matchedTop)) { matchedRelY = anchor.primaryRelY; hasMatch = true; }
    else if (findBlockTop(anchor.fallbackSegId, matchedTop)) { matchedRelY = anchor.fallbackRelY; hasMatch = true; }

    const float lo = pinnedToLive ? liveMinClamp : minScrollY;
    if (hasMatch) {
        const float rawAnchored = matchedTop + matchedRelY;
        scrollY = std::clamp(rawAnchored, lo, hi);
        if (!pinnedToLive) {
            targetScrollY = std::clamp(rawAnchored, minScrollY, maxScrollY);
            if (snapImmediate) scrollY = targetScrollY;
        }
    }

    if (pinnedToLive) {
        scrollY = std::clamp(scrollY, lo, hi);
        targetScrollY = maxScrollY;
    } else {
        targetScrollY = std::clamp(targetScrollY, minScrollY, maxScrollY);
        scrollY = snapImmediate ? targetScrollY : std::clamp(scrollY, minScrollY, hi);
    }
}

bool CaptionPresentationState::stepScroll(float dtSec) {
    if (std::fabs(targetScrollY - scrollY) > kScrollSettleEpsDip) {
        scrollY += (targetScrollY - scrollY) * (1.0f - std::exp(-14.5f * dtSec));
        if (std::fabs(targetScrollY - scrollY) <= kScrollSettleEpsDip) scrollY = targetScrollY;
        return true;
    }
    if (scrollY != targetScrollY) { scrollY = targetScrollY; return true; }
    return false;
}

float CaptionPresentationState::effectiveScrollY(float dpiScale) const {
    if (isScrollMoving()) return scrollY;
    const float sc = std::max(1.0f, dpiScale);
    return std::round(scrollY * sc) / sc;
}

bool CaptionPresentationState::applyWheelDeltaDip(float deltaDip) {
    if (scrollRangeDip() <= 1.0f) return false;
    targetScrollY = std::clamp(targetScrollY - deltaDip, minScrollY, maxScrollY);
    const bool wasPinned = pinnedToLive;
    pinnedToLive = (targetScrollY >= maxScrollY - 8.0f);
    if (pinnedToLive) targetScrollY = maxScrollY;
    return wasPinned != pinnedToLive;
}

void CaptionPresentationState::snapAllAnimations() {
    fadeAlpha = 1.0f;
    toolbarHoldUntilMs = 0;
    toolbarReveal = locked ? 0.0f : ((!transparentMode || mouseInside) ? 1.0f : 0.0f);
    unlockReveal = (locked && (unlockZoneHovered || unlockPillHovered)) ? 1.0f : 0.0f;
    backdropMix = transparentMode ? 0.0f : 1.0f;
    glassMix = (transparentMode && !locked && mouseInside) ? 1.0f : 0.0f;
    textAnim.syncFromSegments(displayedSnapshot.segments, /*snapImmediate=*/true);
    if (pinnedToLive) targetScrollY = maxScrollY;
    scrollY = targetScrollY;
}

} // namespace ui
} // namespace hoverdict
