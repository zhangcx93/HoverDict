#include "ocr/ocr_box_align.h"
#include "ocr/ocr_internal.h"
#include "ui/word_highlight_core.h"
#include "common/i18n.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace hoverdict {

namespace {

uint32_t normalizeSuperscriptDigitCp(uint32_t cp) {
    switch (cp) {
        case 0x2070: return '0';
        case 0x00B9: return '1';
        case 0x00B2: return '2';
        case 0x00B3: return '3';
        case 0x2074: return '4';
        case 0x2075: return '5';
        case 0x2076: return '6';
        case 0x2077: return '7';
        case 0x2078: return '8';
        case 0x2079: return '9';
        default: return cp;
    }
}

bool hasRtlScript(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isArabicCp(cp) || isHebrewCp(cp)) return true;
    }
    return false;
}

std::vector<uint32_t> decodeCps(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t pos = 0; pos < s.size(); ) out.push_back(decodeUtf8Codepoint(s, pos));
    return out;
}

size_t editDistanceBounded(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    const size_t n = a.size(), m = b.size();
    if (n == 0) return m;
    if (m == 0) return n;
    std::vector<size_t> dp(m + 1);
    for (size_t j = 0; j <= m; ++j) dp[j] = j;
    for (size_t i = 1; i <= n; ++i) {
        size_t prev = dp[0];
        dp[0] = i;
        for (size_t j = 1; j <= m; ++j) {
            const size_t cur = dp[j];
            const size_t cost = (a[i - 1] == b[j - 1]) ? 0u : 1u;
            dp[j] = std::min({ dp[j] + 1, dp[j - 1] + 1, prev + cost });
            prev = cur;
        }
    }
    return dp[m];
}

// Slices a matched substring (or unwrapped core token) inside a single OCR box using
// `refineOcrWordRectToInk` (calibrated em-width projection + ink-valley snap + 2D component trim).
// Handles both LTR/CJK and RTL (Arabic/Hebrew) visual orientation cleanly.
RectI sliceSubTokenFromOcrBox(const CapturedImage& img,
                              const OcrWordBox& wb,
                              const std::string& targetWord,
                              int anchorX) {
    if (!img.valid() || wb.screenRect.empty()) return wb.screenRect;
    const std::string cleanTarget = trimAscii(targetWord);
    const std::string cleanRaw = trimAscii(wb.text);
    if (cleanTarget.empty() || cleanRaw.empty()) return wb.screenRect;

    const bool trMode = hasTurkishSpecificChars(cleanRaw) || hasTurkishSpecificChars(cleanTarget);
    const std::string lowRaw = toLowerUtf8(cleanRaw, trMode);
    const std::string lowTgt = toLowerUtf8(cleanTarget, trMode);

    // Try direct case-folded substring match on the raw box text first (exact em-width anchor)
    size_t bestPos = std::string::npos;
    size_t matchLen = cleanTarget.size();
    const bool rtl = hasRtlScript(cleanRaw) || hasRtlScript(cleanTarget);
    const float fullEm = std::max(0.4f, estimateWordVisualEmWidth(cleanRaw));

    auto findBestIn = [&](const std::string& hay, const std::string& needle) {
        if (needle.empty() || hay.size() != cleanRaw.size()) return;
        double bestDist = std::numeric_limits<double>::max();
        size_t pos = 0;
        while ((pos = hay.find(needle, pos)) != std::string::npos) {
            const float preEm = estimateWordVisualEmWidth(cleanRaw.substr(0, pos));
            const float subEm = estimateWordVisualEmWidth(cleanRaw.substr(pos, needle.size()));
            const double midFrac = (preEm + subEm * 0.5f) / fullEm;
            const double visX = rtl
                ? (wb.screenRect.right - midFrac * wb.screenRect.width())
                : (wb.screenRect.left  + midFrac * wb.screenRect.width());
            const double d = std::fabs(visX - static_cast<double>(anchorX));
            if (d < bestDist) {
                bestDist = d;
                bestPos = pos;
                matchLen = needle.size();
            }
            ++pos;
        }
    };
    findBestIn(cleanRaw, cleanTarget);
    if (bestPos == std::string::npos) findBestIn(lowRaw, lowTgt);

    // Fallback: match through folded key (e.g. hyphen or superscript notation difference)
    if (bestPos == std::string::npos) {
        const std::string wantKey = foldOcrAlignKey(cleanTarget);
        std::string folded;
        std::vector<size_t> fStart, fEnd;
        for (size_t p = 0; p < cleanRaw.size(); ) {
            const size_t b0 = p;
            const uint32_t cp = normalizeSuperscriptDigitCp(decodeUtf8Codepoint(cleanRaw, p));
            if (isUnicodeLetterCp(cp) && !isUnicodeCombiningMarkCp(cp)) {
                std::string piece;
                encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), piece);
                for (size_t k = 0; k < piece.size(); ++k) {
                    folded.push_back(piece[k]);
                    fStart.push_back(b0);
                    fEnd.push_back(p);
                }
            } else if (cp >= '0' && cp <= '9') {
                folded.push_back(static_cast<char>(cp));
                fStart.push_back(b0);
                fEnd.push_back(p);
            }
        }
        if (!wantKey.empty() && !folded.empty()) {
            const size_t fPos = folded.find(wantKey);
            if (fPos != std::string::npos && fPos + wantKey.size() <= fEnd.size()) {
                bestPos = fStart[fPos];
                size_t rawEnd = fEnd[fPos + wantKey.size() - 1];
                // Preserve trailing hyphen if targetWord explicitly ends with '-' (e.g. "branch-")
                if (!cleanTarget.empty() && cleanTarget.back() == '-' && rawEnd < cleanRaw.size() &&
                    cleanRaw[rawEnd] == '-') {
                    ++rawEnd;
                }
                matchLen = rawEnd - bestPos;
            }
        }
    }

    if (bestPos == std::string::npos || matchLen == 0) {
        return ocr_detail::tightenWordRectToInk(img, wb.screenRect, anchorX,
                                                (wb.screenRect.top + wb.screenRect.bottom) / 2);
    }

    const std::string matchedSub = cleanRaw.substr(bestPos, matchLen);
    const float preEm = estimateWordVisualEmWidth(cleanRaw.substr(0, bestPos));
    const float subEm = std::max(0.25f, estimateWordVisualEmWidth(matchedSub));
    RectI est = wb.screenRect;
    if (rtl) {
        const int rOff = static_cast<int>(std::lround((preEm / fullEm) * wb.screenRect.width()));
        const int wPx  = std::max(4, static_cast<int>(std::lround((subEm / fullEm) * wb.screenRect.width())));
        est.right = std::max(wb.screenRect.left + 4, wb.screenRect.right - rOff);
        est.left  = std::max(wb.screenRect.left, est.right - wPx);
        return ocr_detail::tightenWordRectToInk(img, est, (est.left + est.right) / 2,
                                                (est.top + est.bottom) / 2);
    }

    const int lOff = static_cast<int>(std::lround((preEm / fullEm) * wb.screenRect.width()));
    const int wPx  = std::max(4, static_cast<int>(std::lround((subEm / fullEm) * wb.screenRect.width())));
    est.left  = std::min(wb.screenRect.right - 4, wb.screenRect.left + lOff);
    est.right = std::min(wb.screenRect.right, est.left + wPx);

    OcrHit subHit;
    subHit.found = true;
    subHit.word = matchedSub;
    subHit.rawToken = cleanRaw;
    subHit.wordRect = est;
    subHit.lineWords = { wb };
    return refineOcrWordRectToInk(img, subHit);
}

RectI unionRects(const RectI& a, const RectI& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return {
        std::min(a.left, b.left),
        std::min(a.top, b.top),
        std::max(a.right, b.right),
        std::max(a.bottom, b.bottom)
    };
}

} // namespace

std::string foldOcrAlignKey(const std::string& s) {
    const bool trMode = hasTurkishSpecificChars(s);
    std::string out;
    out.reserve(s.size());
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = normalizeSuperscriptDigitCp(decodeUtf8Codepoint(s, pos));
        if (isUnicodeLetterCp(cp) && !isUnicodeCombiningMarkCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), out);
        } else if (cp >= '0' && cp <= '9') {
            out.push_back(static_cast<char>(cp));
        }
    }
    return out;
}

OcrPickupOptions prioritizeOcrOptionsForTextScript(const OcrPickupOptions& opts,
                                                   const std::string& text) {
    OcrPickupOptions out = opts;
    if (text.empty()) return out;

    bool hasCjk = false, hasKana = false, hasHangul = false;
    bool hasCyr = false, hasArab = false, hasGreek = false, hasHeb = false;
    for (size_t pos = 0; pos < text.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(text, pos);
        if (isKanaCp(cp)) hasKana = true;
        else if (isCjkIdeographCp(cp)) hasCjk = true;
        else if (isHangulCp(cp)) hasHangul = true;
        else if (isCyrillicCp(cp)) hasCyr = true;
        else if (isArabicCp(cp)) hasArab = true;
        else if (isGreekCp(cp)) hasGreek = true;
        else if (isHebrewCp(cp)) hasHeb = true;
    }

    std::string pref;
    if (hasKana) pref = "ja";
    else if (hasHangul) pref = "ko";
    else if (hasCjk) {
        const bool jaFirst = !opts.sourceLanguages.empty() &&
            normalizeSourceLanguageCode(opts.sourceLanguages.front()) == "ja";
        pref = jaFirst ? "ja" : "zh";
    } else if (hasCyr) pref = "ru";
    else if (hasArab) pref = "ar";
    else if (hasGreek) pref = "el";
    else if (hasHeb) pref = "he";

    if (!pref.empty()) {
        std::vector<std::string> reordered;
        reordered.push_back(pref);
        for (const auto& l : opts.sourceLanguages) {
            if (normalizeSourceLanguageCode(l) != pref) reordered.push_back(l);
        }
        out.sourceLanguages = std::move(reordered);
    }
    return out;
}

RectI computeSingleLineOcrStripPx(const CapturedImage& img,
                                  const RectI& hintRect,
                                  int anchorX,
                                  int anchorY) {
    if (!img.valid()) return {};
    const double pxScale = std::max(1.0, static_cast<double>(img.pixelScale));
    const double dpiScale = std::max(1.0, static_cast<double>(img.dpi > 0 ? img.dpi : 96u) / 96.0);

    const int refL = hintRect.empty() ? anchorX : std::min(hintRect.left, anchorX);
    const int refR = hintRect.empty() ? anchorX : std::max(hintRect.right, anchorX);
    const int refT = hintRect.empty() ? (anchorY - static_cast<int>(std::lround(14.0 * dpiScale))) : hintRect.top;
    const int refB = hintRect.empty() ? (anchorY + static_cast<int>(std::lround(14.0 * dpiScale))) : hintRect.bottom;
    const int refW = std::max(1, refR - refL);
    const int refH = std::max(12, refB - refT);

    const int padX = std::clamp(std::max(refW, static_cast<int>(std::lround(180.0 * dpiScale))),
                                static_cast<int>(std::lround(160.0 * dpiScale)),
                                static_cast<int>(std::lround(340.0 * dpiScale)));
    const int padY = std::max(static_cast<int>(std::lround(10.0 * dpiScale)), refH / 3);

    const int pxL = std::clamp(static_cast<int>(std::floor((refL - padX - img.screenX) * pxScale)), 0, img.width - 1);
    const int pxT = std::clamp(static_cast<int>(std::floor((refT - padY - img.screenY) * pxScale)), 0, img.height - 1);
    const int pxR = std::clamp(static_cast<int>(std::ceil((refR + padX - img.screenX) * pxScale)), pxL + 1, img.width);
    const int pxB = std::clamp(static_cast<int>(std::ceil((refB + padY - img.screenY) * pxScale)), pxT + 1, img.height);
    return { pxL, pxT, pxR, pxB };
}

RectI alignWordToOcrLines(const CapturedImage& img,
                          const std::vector<OcrLineBox>& lines,
                          const std::string& targetWord,
                          int anchorX,
                          int anchorY,
                          const RectI& hintRect,
                          bool cursorIsExact) {
    const std::string wantKey = foldOcrAlignKey(targetWord);
    if (wantKey.empty() || lines.empty()) return {};

    const int rowT = hintRect.empty() ? (anchorY - 18) : hintRect.top;
    const int rowB = hintRect.empty() ? (anchorY + 18) : hintRect.bottom;
    const int rowH = std::max(14, rowB - rowT);
    const int rowTolY = std::max(12, rowH / 2);

    // Collect all OCR lines vertically overlapping the target row, preserving each line's
    // internal logical word order (LTR or RTL) while ordering separate same-row fragments
    // (such as superscripts like `2+` next to `Ca`) in reading order.
    std::vector<const OcrLineBox*> rowLines;
    bool rowIsRtl = hasRtlScript(targetWord);
    for (const auto& ln : lines) {
        if (ln.words.empty() || ln.screenRect.empty()) continue;
        if (ln.screenRect.bottom < rowT - rowTolY || ln.screenRect.top > rowB + rowTolY) continue;
        if (!rowIsRtl && ln.words.size() >= 2 &&
            ln.words.front().screenRect.left > ln.words.back().screenRect.left + 8) {
            rowIsRtl = true;
        }
        rowLines.push_back(&ln);
    }
    if (rowLines.empty()) return {};

    std::sort(rowLines.begin(), rowLines.end(), [rowIsRtl](const OcrLineBox* a, const OcrLineBox* b) {
        return rowIsRtl ? (a->screenRect.right > b->screenRect.right)
                        : (a->screenRect.left < b->screenRect.left);
    });

    std::vector<OcrWordBox> words;
    std::vector<std::string> keys;
    for (const OcrLineBox* ln : rowLines) {
        for (const auto& wb : ln->words) {
            if (wb.screenRect.empty()) continue;
            words.push_back(wb);
            keys.push_back(foldOcrAlignKey(wb.text));
        }
    }
    if (words.empty()) return {};

    const int n = static_cast<int>(words.size());
    const int maxIntraGap = std::max(28, static_cast<int>(std::lround(rowH * 1.8)));
    const int maxAnchorDist = cursorIsExact
        ? std::max(36, static_cast<int>(std::lround(rowH * 1.8)))
        : std::max(180, (hintRect.empty() ? 0 : hintRect.width()) + 140);

    struct MatchCand {
        int tier = 99;
        bool containsAnchor = false;
        double dist = 1e18;
        RectI rect{};
    };
    MatchCand best;

    auto consider = [&](int tier, const RectI& r) {
        if (r.empty()) return;
        const bool containsCur = r.contains(anchorX, anchorY, 8, std::max(10, rowH / 2));
        const int edgeDx = (anchorX < r.left) ? (r.left - anchorX) : (anchorX > r.right ? (anchorX - r.right) : 0);
        if (cursorIsExact && edgeDx > maxAnchorDist) return;
        if (!cursorIsExact && !hintRect.empty()) {
            const int hDx = (r.right < hintRect.left) ? (hintRect.left - r.right)
                          : (r.left > hintRect.right ? (r.left - hintRect.right) : 0);
            if (hDx > maxAnchorDist) return;
        }
        const double midX = (r.left + r.right) * 0.5;
        const double dist = std::fabs(midX - static_cast<double>(anchorX));
        const bool better = (tier < best.tier) ||
            (tier == best.tier && cursorIsExact && containsCur != best.containsAnchor && containsCur) ||
            (tier == best.tier && (!cursorIsExact || containsCur == best.containsAnchor) && dist < best.dist);
        if (better) {
            best = { tier, containsCur, dist, r };
        }
    };

    // Tier 1: Exact single-box or contiguous multi-box union (handles CJK per-char boxes,
    // RTL logical order, hyphenated splits, superscripted `Ca` + `2+`, and wrapped `(SNR)` / `Methods).`).
    for (int a = 0; a < n; ++a) {
        if (keys[static_cast<size_t>(a)].empty()) continue;
        std::string acc;
        RectI u{};
        for (int b = a; b < n && (b - a) < 12; ++b) {
            if (b > a) {
                const RectI& prevR = words[static_cast<size_t>(b - 1)].screenRect;
                const RectI& curR  = words[static_cast<size_t>(b)].screenRect;
                const int gap = rowIsRtl ? (prevR.left - curR.right) : (curR.left - prevR.right);
                if (gap > maxIntraGap || gap < -rowH) break;
            }
            const std::string& bk = keys[static_cast<size_t>(b)];
            if (bk.empty()) continue;
            acc += bk;
            u = unionRects(u, words[static_cast<size_t>(b)].screenRect);
            if (acc.size() > wantKey.size()) break;
            if (acc == wantKey) {
                RectI resolved;
                if (a == b) {
                    const auto& wb = words[static_cast<size_t>(a)];
                    resolved = (trimAscii(wb.text) == trimAscii(targetWord))
                        ? ocr_detail::tightenWordRectToInk(img, wb.screenRect, anchorX, anchorY)
                        : sliceSubTokenFromOcrBox(img, wb, targetWord, anchorX);
                } else {
                    resolved = ocr_detail::tightenWordRectToInk(img, u, anchorX, anchorY);
                }
                consider(1, resolved);
                break;
            }
            if (wantKey.compare(0, acc.size(), acc) != 0) break;
        }
    }
    if (best.tier == 1) return best.rect;

    // Tier 2: Substring inside a single OCR box (e.g. `reticulum14.` -> `reticulum`,
    // `5.9-fold` -> `fold`, `ofbranch-` -> `branch-`, `신경세포에서` -> `신경세포`, `的神经网络` -> `神经网络`).
    const size_t wantCps = countUtf8Codepoints(wantKey);
    const bool allowSubMatch = (wantCps >= 2) ||
        (wantCps == 1 && isUnspacedScriptCp(ocr_detail::firstCodepoint(wantKey)));
    if (allowSubMatch) {
        for (int i = 0; i < n; ++i) {
            const std::string& bk = keys[static_cast<size_t>(i)];
            if (bk.size() <= wantKey.size()) continue;
            if (bk.find(wantKey) != std::string::npos) {
                RectI sliced = sliceSubTokenFromOcrBox(img, words[static_cast<size_t>(i)], targetWord, anchorX);
                consider(2, sliced);
            }
        }
    }
    if (best.tier == 2) return best.rect;

    // Tier 3: Cursor-anchored 1-char OCR misread or dropped-superscript tolerance
    // (e.g. DirectText `CA1` vs OCR `CAI`, `1h-j` vs `lh-j`, or `Ca2` when OCR read only `Ca`).
    const auto wantVec = decodeCps(wantKey);
    for (int i = 0; i < n; ++i) {
        const auto& wb = words[static_cast<size_t>(i)];
        const std::string& bk = keys[static_cast<size_t>(i)];
        if (bk.empty()) continue;
        if (!wb.screenRect.contains(anchorX, anchorY, 8, std::max(10, rowH / 2))) continue;
        const auto boxVec = decodeCps(bk);
        const bool isPrefix = (wantKey.size() > bk.size() && bk.size() >= 2 &&
                               wantKey.compare(0, bk.size(), bk) == 0);
        const bool isNearEdit = (wantVec.size() >= 2 && boxVec.size() == wantVec.size() &&
                                 editDistanceBounded(wantVec, boxVec) <= 1);
        if (isPrefix || isNearEdit) {
            RectI tight = ocr_detail::tightenWordRectToInk(img, wb.screenRect, anchorX, anchorY);
            consider(3, tight);
        }
    }
    return best.rect;
}

void refineDirectTextHitWithOcr(IOcrEngine& ocr,
                                const CapturedImage& img,
                                OcrHit& hit,
                                const OcrPickupOptions& opts) {
    if (!hit.found || !img.valid()) return;

    auto refineBox = [&](RectI box, const std::string& tok, int ax, int ay, bool exactCur) -> RectI {
        if (box.empty()) return box;
        bool edgeClipped = false;
        RectI tight = ocr_detail::tightenWordRectToInk(img, box, ax, ay, &edgeClipped);
        const bool curOutside = exactCur && !tight.contains(ax, ay, 4, 4);
        if ((edgeClipped || curOutside) && !tok.empty() &&
            !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
            const RectI stripPx = computeSingleLineOcrStripPx(img, box, ax, ay);
            const OcrPickupOptions scriptOpts = prioritizeOcrOptionsForTextScript(opts, tok);
            const auto lines = ocr.recognizeLinesInRegion(img, stripPx, /*upscale2x=*/true, scriptOpts);
            const RectI aligned = alignWordToOcrLines(img, lines, tok, ax, ay, box, exactCur);
            if (!aligned.empty()) return aligned;
        }
        return tight;
    };

    const std::string& primTok = !hit.hoveredWordPart.empty() ? hit.hoveredWordPart : hit.word;
    hit.wordRect = refineBox(hit.wordRect, primTok, img.cursorX, img.cursorY, true);

    const std::string extraTok = !hit.nextLineWords.empty()
        ? hit.nextLineWords.front().text
        : (!hit.prevLineWords.empty() ? hit.prevLineWords.front().text : std::string{});
    for (auto& er : hit.extraWordRects) {
        if (!er.empty()) {
            er = refineBox(er, extraTok, (er.left + er.right) / 2, (er.top + er.bottom) / 2, false);
        }
    }
}

bool refineMergedOcrLineBoxAt2x(IOcrEngine& ocr,
                                const CapturedImage& img,
                                const RectI& targetRect,
                                const OcrPickupOptions& opts,
                                std::vector<OcrLineBox>& lines) {
    if (!img.valid() || targetRect.empty() || lines.empty()) return false;
    if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) return false;

    const int midX = (targetRect.left + targetRect.right) / 2;
    const int midY = (targetRect.top + targetRect.bottom) / 2;

    // Locate the line and word box overlapping `targetRect`
    int lineIdx = -1, wordIdx = -1;
    for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
        const auto& ln = lines[static_cast<size_t>(li)];
        if (ln.screenRect.empty() || midY < ln.screenRect.top - 8 || midY > ln.screenRect.bottom + 8) continue;
        for (int wi = 0; wi < static_cast<int>(ln.words.size()); ++wi) {
            const auto& r = ln.words[static_cast<size_t>(wi)].screenRect;
            if (r.right >= targetRect.left + 2 && r.left <= targetRect.right - 2 &&
                r.bottom >= targetRect.top && r.top <= targetRect.bottom) {
                lineIdx = li;
                wordIdx = wi;
                break;
            }
        }
        if (lineIdx >= 0) break;
    }
    if (lineIdx < 0 || wordIdx < 0) return false;

    const OcrWordBox origBox = lines[static_cast<size_t>(lineIdx)].words[static_cast<size_t>(wordIdx)];
    const RectI stripPx = computeSingleLineOcrStripPx(img, origBox.screenRect, midX, midY);
    const auto sharpLines = ocr.recognizeLinesInRegion(img, stripPx, /*upscale2x=*/true, opts);
    if (sharpLines.empty()) return false;

    // Collect 2x word boxes that sit inside the vertical band and horizontal footprint of `origBox`
    const int rowTolY = std::max(10, origBox.screenRect.height() / 2);
    std::vector<OcrWordBox> replacements;
    for (const auto& sl : sharpLines) {
        if (sl.screenRect.bottom < origBox.screenRect.top - rowTolY ||
            sl.screenRect.top > origBox.screenRect.bottom + rowTolY) continue;
        for (const auto& sw : sl.words) {
            const int wMidX = (sw.screenRect.left + sw.screenRect.right) / 2;
            if (wMidX >= origBox.screenRect.left - 4 && wMidX <= origBox.screenRect.right + 4) {
                replacements.push_back(sw);
            }
        }
    }
    if (replacements.empty()) return false;
    if (replacements.size() == 1 && replacements[0].text == origBox.text) return false;

    // Keep replacements in logical order (LTR vs RTL matching original line)
    auto& dstLine = lines[static_cast<size_t>(lineIdx)];
    const bool rtl = dstLine.words.size() >= 2 &&
        dstLine.words.front().screenRect.left > dstLine.words.back().screenRect.left + 8;
    std::sort(replacements.begin(), replacements.end(), [rtl](const OcrWordBox& a, const OcrWordBox& b) {
        return rtl ? (a.screenRect.right > b.screenRect.right) : (a.screenRect.left < b.screenRect.left);
    });

    dstLine.words.erase(dstLine.words.begin() + wordIdx);
    dstLine.words.insert(dstLine.words.begin() + wordIdx, replacements.begin(), replacements.end());
    dstLine.text.clear();
    for (size_t i = 0; i < dstLine.words.size(); ++i) {
        if (i > 0) dstLine.text.push_back(' ');
        dstLine.text += dstLine.words[i].text;
    }
    return true;
}

} // namespace hoverdict
