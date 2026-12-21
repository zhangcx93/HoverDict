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

size_t retreatUtf8BytesByClusters(const std::string& s, size_t startByte, size_t minByte, size_t maxClusters) {
    size_t pos = std::min(startByte, s.size()), count = 0;
    while (pos > minByte && count < maxClusters) {
        const size_t prev = retreatOneGraphemeCluster(s, pos, minByte);
        if (prev >= pos) break;
        pos = prev;
        ++count;
    }
    return std::max(minByte, pos);
}

void trimCommonGraphemeSuffixInRange(const std::string& a, size_t aMin, size_t& aEnd,
                                     const std::string& b, size_t bMin, size_t& bEnd) {
    while (aEnd > aMin && bEnd > bMin) {
        const size_t prevA = retreatOneGraphemeCluster(a, aEnd, aMin);
        const size_t prevB = retreatOneGraphemeCluster(b, bEnd, bMin);
        const size_t lenA = aEnd - prevA;
        const size_t lenB = bEnd - prevB;
        if (lenA == 0 || lenA != lenB || a.compare(prevA, lenA, b, prevB, lenB) != 0) break;
        aEnd = prevA;
        bEnd = prevB;
    }
}

struct DiffUnit {
    size_t start = 0;
    size_t end = 0;
    bool isWord = false;
    bool isCjk = false;
};

std::vector<DiffUnit> tokenizeDiffUnits(const std::string& s, size_t baseByte) {
    std::vector<DiffUnit> units;
    size_t pos = baseByte;
    while (pos < s.size()) {
        size_t next = advanceOneGraphemeCluster(s, pos);
        if (next <= pos) break;
        size_t p = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, p);
        if (cp <= 0x20u || cp == 0x3000u) { pos = next; continue; }
        const bool cjk = isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp);
        const bool wordChar = !cjk && ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
                                       (cp >= '0' && cp <= '9') || cp == '\'' ||
                                       (cp > 0x7Fu && isUnicodeLetterCp(cp)));
        if (wordChar) {
            size_t end = next;
            while (end < s.size()) {
                size_t probe = end;
                const uint32_t ncp = decodeUtf8Codepoint(s, probe);
                const bool nw = !(isCjkIdeographCp(ncp) || isKanaCp(ncp) || isHangulCp(ncp)) &&
                                ((ncp >= 'a' && ncp <= 'z') || (ncp >= 'A' && ncp <= 'Z') ||
                                 (ncp >= '0' && ncp <= '9') || ncp == '\'' ||
                                 (ncp > 0x7Fu && isUnicodeLetterCp(ncp)));
                if (!nw) break;
                end = advanceOneGraphemeCluster(s, end);
            }
            units.push_back(DiffUnit{ pos, end, true, false });
            pos = end;
        } else {
            units.push_back(DiffUnit{ pos, next, cjk, cjk });
            pos = next;
        }
    }
    return units;
}

struct EditHunk {
    size_t editStart = 0;
    size_t oldEnd = 0;
    size_t newEnd = 0;
    size_t preservedAfterCps = 0;
};

// Finds the leftmost minimal-diff hunk between `shown` and `target` while preserving unchanged
// trailing anchors (even when ASR simultaneously corrects an early word AND appends new words).
EditHunk findMinimalEditHunk(const std::string& shown, const std::string& target, size_t common) {
    EditHunk h{ common, shown.size(), target.size(), 0 };
    if (common >= shown.size()) return h;

    const auto uA = tokenizeDiffUnits(shown, common);
    const auto uB = tokenizeDiffUnits(target, common);
    const size_t n = uA.size(), m = uB.size();
    if (n == 0 || m == 0 || n > 128u || m > 128u) {
        size_t oEnd = shown.size(), nEnd = target.size();
        trimCommonGraphemeSuffixInRange(shown, common, oEnd, target, common, nEnd);
        const size_t sufCps = countGraphemeClustersInRange(shown, oEnd, shown.size());
        if (sufCps >= 2u) {
            h.oldEnd = oEnd;
            h.newEnd = nEnd;
            h.preservedAfterCps = sufCps;
        }
        return h;
    }

    auto unitsEqual = [&](size_t i, size_t j) {
        const size_t lenA = uA[i].end - uA[i].start;
        return lenA == (uB[j].end - uB[j].start) &&
               shown.compare(uA[i].start, lenA, target, uB[j].start, lenA) == 0;
    };

    std::vector<uint16_t> dp((n + 1) * (m + 1), 0);
    for (size_t i = n; i-- > 0; ) {
        for (size_t j = m; j-- > 0; ) {
            const size_t idx = i * (m + 1) + j;
            if (unitsEqual(i, j)) dp[idx] = static_cast<uint16_t>(1u + dp[(i + 1) * (m + 1) + (j + 1)]);
            else dp[idx] = std::max(dp[(i + 1) * (m + 1) + j], dp[i * (m + 1) + (j + 1)]);
        }
    }

    bool foundFirst = false;
    size_t firstAi = 0, firstBj = 0, matchedWords = 0, matchedCjk = 0, matchedWordBytes = 0, matchedCps = 0;
    size_t i = 0, j = 0;
    while (i < n && j < m) {
        if (unitsEqual(i, j) && dp[i * (m + 1) + j] == 1u + dp[(i + 1) * (m + 1) + (j + 1)]) {
            if (!foundFirst) { firstAi = i; firstBj = j; foundFirst = true; }
            if (uA[i].isWord) {
                ++matchedWords;
                if (uA[i].isCjk) ++matchedCjk;
                matchedWordBytes += (uA[i].end - uA[i].start);
            }
            matchedCps += countGraphemeClustersInRange(shown, uA[i].start, uA[i].end);
            ++i; ++j;
        } else if (dp[(i + 1) * (m + 1) + j] >= dp[i * (m + 1) + (j + 1)]) {
            ++i;
        } else {
            ++j;
        }
    }

    if (foundFirst) {
        size_t oEnd = uA[firstAi].start;
        size_t nEnd = uB[firstBj].start;
        trimCommonGraphemeSuffixInRange(shown, common, oEnd, target, common, nEnd);
        const size_t hunkCps = std::max(countGraphemeClustersInRange(shown, common, oEnd),
                                        countGraphemeClustersInRange(target, common, nEnd));
        const bool strongAnchor = (matchedWords >= 2u) ||
                                  (matchedWordBytes >= 4u && matchedWords >= 1u) ||
                                  (matchedCjk >= 1u && hunkCps <= 4u);
        if (strongAnchor) {
            h.oldEnd = oEnd;
            h.newEnd = nEnd;
            h.preservedAfterCps = matchedCps;
            return h;
        }
    }
    return h;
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
    auto resolveCaretByte = [&](uint64_t id, bool isTrans) -> size_t {
        if (id == 0) return std::string::npos;
        auto it = anims_.find(id);
        if (it == anims_.end()) return std::string::npos;
        return isTrans ? it->second.trans.caretUtf8Byte : it->second.orig.caretUtf8Byte;
    };
    origCursor_.segId = bestOrigCorr ? bestOrigCorr : (bestOrigAnim ? bestOrigAnim : latestOrigSegId_);
    origCursor_.correcting = (bestOrigCorr != 0);
    origCursor_.activelyStreaming = (bestOrigCorr != 0 || bestOrigAnim != 0 || !transfers_.empty());
    origCursor_.caretUtf8Byte = resolveCaretByte(origCursor_.segId, false);

    transCursor_.segId = bestTransCorr ? bestTransCorr : (bestTransAnim ? bestTransAnim : latestTransSegId_);
    transCursor_.correcting = (bestTransCorr != 0);
    transCursor_.activelyStreaming = (bestTransCorr != 0 || bestTransAnim != 0);
    transCursor_.caretUtf8Byte = resolveCaretByte(transCursor_.segId, true);
}

bool CaptionTextAnimator::advanceLine(LineState& st, float dtSec, bool isTranslation) {
    if (st.target.empty()) {
        const bool hadShown = !st.shown.empty();
        st.shown.clear();
        st.budget = 0.0;
        st.pauseTimerSec = 0.0f;
        st.caretUtf8Byte = std::string::npos;
        st.erasing = st.retyping = false;
        return hadShown;
    }
    if (st.shown == st.target) {
        st.erasing = st.retyping = false;
        st.pauseTimerSec = 0.0f;
        st.caretUtf8Byte = std::string::npos;
        return false;
    }

    const size_t common = longestCommonCpPrefixBytes(st.shown, st.target);
    const EditHunk hunk = (common < st.shown.size())
        ? findMinimalEditHunk(st.shown, st.target, common)
        : EditHunk{ common, common, st.target.size(), 0 };
    const bool inPlaceEdit = (hunk.oldEnd < st.shown.size());

    if (hunk.oldEnd > hunk.editStart) {
        const bool cjk = isCjkDominantUtf8(st.shown);
        const size_t shownCps = countGraphemeClustersInRange(st.shown, 0, st.shown.size());
        const size_t eraseCps = countGraphemeClustersInRange(st.shown, hunk.editStart, hunk.oldEnd);
        const size_t preservedCps = countGraphemeClustersInRange(st.shown, 0, hunk.editStart) + hunk.preservedAfterCps;
        // Keep subtle tactile backspace+retype for small local word/typo fixes, but snap cleanly on
        // large multi-clause rewrites or split shrinkages instead of playing jarring deletion sweeps.
        const size_t maxCalmEraseCps = isTranslation ? (cjk ? 10u : 20u) : (cjk ? 14u : 28u);
        if (eraseCps > maxCalmEraseCps ||
            (shownCps >= 18 && eraseCps > 24 && preservedCps * 4 < shownCps)) {
            st.shown = st.target;
            st.budget = 0.0;
            st.pauseTimerSec = 0.0f;
            st.caretUtf8Byte = std::string::npos;
            st.erasing = st.retyping = false;
            return true;
        }

        st.erasing = true;
        st.pauseTimerSec = 0.0f;
        st.caretUtf8Byte = inPlaceEdit ? hunk.oldEnd : std::string::npos;
        if (dtSec <= 0.0f) return false;

        const double eraseCpsPerSec = cjk
            ? std::clamp(22.0 + static_cast<double>(eraseCps) * 3.2, 22.0, 56.0)
            : std::clamp(36.0 + static_cast<double>(eraseCps) * 4.5, 36.0, 92.0);
        st.budget += eraseCpsPerSec * static_cast<double>(dtSec);
        size_t step = static_cast<size_t>(std::floor(st.budget));
        if (step == 0) return false;
        st.budget -= static_cast<double>(step);
        step = std::min(step, eraseCps);

        const size_t newHunkEnd = retreatUtf8BytesByClusters(st.shown, hunk.oldEnd, hunk.editStart, step);
        if (newHunkEnd < hunk.oldEnd) {
            st.shown.erase(newHunkEnd, hunk.oldEnd - newHunkEnd);
            st.retyping = true;
            st.caretUtf8Byte = inPlaceEdit ? newHunkEnd : std::string::npos;
            if (newHunkEnd <= hunk.editStart) {
                st.erasing = false;
                st.budget = 0.0;
                st.pauseTimerSec = (hunk.newEnd > hunk.editStart) ? 0.032f : 0.0f;
                if (st.shown == st.target) {
                    st.retyping = false;
                    st.caretUtf8Byte = std::string::npos;
                }
            }
            return true;
        }
        return false;
    }

    st.erasing = false;
    if (hunk.newEnd <= hunk.editStart) {
        st.retyping = false;
        st.pauseTimerSec = 0.0f;
        st.caretUtf8Byte = std::string::npos;
        return false;
    }
    if (inPlaceEdit) {
        st.retyping = true;
        st.caretUtf8Byte = hunk.editStart;
    } else {
        st.caretUtf8Byte = std::string::npos;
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
        st.caretUtf8Byte = std::string::npos;
        if (st.shown == st.target) st.retyping = false;
        return true;
    }
    if (dtSec <= 0.0f) return false;

    const size_t remClusters = countGraphemeClustersInRange(st.target, hunk.editStart, hunk.newEnd);
    if (remClusters == 0) {
        st.shown.insert(hunk.editStart, st.target, hunk.editStart, hunk.newEnd - hunk.editStart);
        if (st.shown == st.target) {
            st.retyping = false;
            st.caretUtf8Byte = std::string::npos;
        }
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

    const size_t nextEnd = std::min(hunk.newEnd, advanceUtf8BytesByClusters(st.target, hunk.editStart, step));
    if (nextEnd > hunk.editStart) {
        const size_t insLen = nextEnd - hunk.editStart;
        st.shown.insert(hunk.editStart, st.target, hunk.editStart, insLen);
        if (st.shown == st.target) {
            st.retyping = false;
            st.caretUtf8Byte = std::string::npos;
        } else if (inPlaceEdit) {
            st.caretUtf8Byte = hunk.editStart + insLen;
            if (nextEnd >= hunk.newEnd) {
                st.retyping = false;
                st.caretUtf8Byte = std::string::npos;
            }
        }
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
            prevIt->second.orig.caretUtf8Byte = std::string::npos;
            // Snap the frozen parent row's translation cleanly on split-carry too so it never plays
            // a jarring backwards deletion animation erasing the carried-off second half!
            prevIt->second.trans.shown = prevSeg.translation;
            prevIt->second.trans.target = prevSeg.translation;
            prevIt->second.trans.erasing = prevIt->second.trans.retyping = false;
            prevIt->second.trans.pauseTimerSec = 0.0f;
            prevIt->second.trans.budget = 0.0;
            prevIt->second.trans.caretUtf8Byte = std::string::npos;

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
            line.caretUtf8Byte = std::string::npos;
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
                sa.orig.caretUtf8Byte = std::string::npos;
                sa.trans.shown = sa.trans.target;
                sa.trans.erasing = sa.trans.retyping = false;
                sa.trans.pauseTimerSec = 0.0f;
                sa.trans.budget = 0.0;
                sa.trans.caretUtf8Byte = std::string::npos;
            } else {
                if (isTail && sa.focus != 1.0f) { sa.focus = 1.0f; immediateVisualChanged = true; }
                // Already-finalized rows above the live tail (e.g. parent of a multi-line split or
                // final `merge_prev` reflow) must snap cleanly if they shrink instead of running a
                // distracting deletion animation behind the user's current reading line.
                auto snapSettledShrink = [&](LineState& line) {
                    if (isTail || seg.streaming || line.shown.size() <= line.target.size()) return;
                    const size_t cp = longestCommonCpPrefixBytes(line.shown, line.target);
                    if (cp < line.shown.size()) {
                        line.shown = line.target;
                        line.erasing = line.retyping = false;
                        line.pauseTimerSec = 0.0f;
                        line.budget = 0.0;
                        line.caretUtf8Byte = std::string::npos;
                        immediateVisualChanged = true;
                    }
                };
                snapSettledShrink(sa.orig);
                snapSettledShrink(sa.trans);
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
        if ((origCursor_.alpha > 0.01f &&
             (origCursor_.segId != prevOrigCur.segId || origCursor_.caretUtf8Byte != prevOrigCur.caretUtf8Byte)) ||
            (transCursor_.alpha > 0.01f &&
             (transCursor_.segId != prevTransCur.segId || transCursor_.caretUtf8Byte != prevTransCur.caretUtf8Byte))) {
            immediateVisualChanged = true;
        }
    }
    return immediateVisualChanged;
}

bool CaptionTextAnimator::tick(float dtSec, bool sessionLiveUnpaused, bool* outVisualDirty, bool focusDimEnabled) {
    bool anyTextChanged = false;
    bool visualChanged = false;
    for (auto& kv : anims_) {
        auto& sa = kv.second;
        if (advanceLine(sa.orig, dtSec, false)) anyTextChanged = true;
        if (advanceLine(sa.trans, dtSec, true)) anyTextChanged = true;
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
            (cur.segId != prev.segId || cur.correcting != prev.correcting ||
             cur.caretUtf8Byte != prev.caretUtf8Byte);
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

bool CaptionTextAnimator::hasActiveMotion(bool sessionLiveUnpaused, bool focusDimEnabled) const {
    if (needsContinuousVSync(sessionLiveUnpaused, focusDimEnabled)) return true;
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

} // namespace ui
} // namespace hoverdict
