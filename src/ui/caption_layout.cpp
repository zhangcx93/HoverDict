#include "ui/caption_layout.h"

#include "common/utf8.h"
#include "ocr/sentence_extractor.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {
namespace ui {

namespace {

float estimateUtf8TextWidthDip(const std::string& s, float latinAdv, float cjkAdv) {
    float w = 0.0f;
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, i);
        if (cp == 0) break;
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp) ||
            (cp >= 0x3000u && cp <= 0x303Fu) || (cp >= 0xFF00u && cp <= 0xFFEFu)) {
            w += cjkAdv;
        } else {
            w += latinAdv;
        }
    }
    return w;
}

uint32_t decodeU16At(const char16_t* data, size_t len, uint32_t& idx, uint32_t& outUnits) {
    outUnits = 1;
    if (!data || idx >= len) return 0;
    uint16_t c = static_cast<uint16_t>(data[idx]);
    if (c >= 0xD800 && c <= 0xDBFF && idx + 1 < len) {
        uint16_t lo = static_cast<uint16_t>(data[idx + 1]);
        if (lo >= 0xDC00 && lo <= 0xDFFF) {
            outUnits = 2;
            return 0x10000u + ((static_cast<uint32_t>(c - 0xD800) << 10) | static_cast<uint32_t>(lo - 0xDC00));
        }
    }
    if (c >= 0xDC00 && c <= 0xDFFF && idx > 0) {
        uint16_t hi = static_cast<uint16_t>(data[idx - 1]);
        if (hi >= 0xD800 && hi <= 0xDBFF) {
            --idx;
            outUnits = 2;
            return 0x10000u + ((static_cast<uint32_t>(hi - 0xD800) << 10) | static_cast<uint32_t>(c - 0xDC00));
        }
    }
    return static_cast<uint32_t>(c);
}

bool isWordCoreCodepoint(uint32_t cp) {
    return isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9');
}

bool isInternalWordJoiner(uint32_t cp) {
    return cp == '-' || cp == '\'' || cp == 0x2019 || cp == '_';
}

} // namespace

int clampCaptionFontSizePt(int fontSizePt) {
    if (fontSizePt <= 0) return kCaptionDefaultFontSizePt;
    return std::max(kCaptionMinFontSizePt, std::min(kCaptionMaxFontSizePt, fontSizePt));
}

AudioCaptureSource toggleCaptionAudioSource(AudioCaptureSource current, bool toggleMic) {
    bool sysOn = (current == AudioCaptureSource::System || current == AudioCaptureSource::Both);
    bool micOn = (current == AudioCaptureSource::Microphone || current == AudioCaptureSource::Both);
    if (toggleMic) {
        if (micOn && !sysOn) {
            // Clicking the sole active input switches cleanly to the other input instead of dead-muting
            return AudioCaptureSource::System;
        }
        micOn = !micOn;
    } else {
        if (sysOn && !micOn) {
            return AudioCaptureSource::Microphone;
        }
        sysOn = !sysOn;
    }
    if (sysOn && micOn) return AudioCaptureSource::Both;
    return micOn ? AudioCaptureSource::Microphone : AudioCaptureSource::System;
}

CaptionToolbarLabels buildCaptionToolbarLabels(UiLang lang,
                                               bool /*paused*/,
                                               AudioCaptureSource /*source*/) {
    CaptionToolbarLabels out;
    out.pausedBadge  = trUtf8(lang, StrId::CapBadgePaused);
    out.sourceSystem = trUtf8(lang, StrId::CapSrcSystem);
    out.sourceMic    = trUtf8(lang, StrId::CapSrcMic);
    out.modeOrig     = trUtf8(lang, StrId::CapModeOrig);
    out.modeTrans    = trUtf8(lang, StrId::CapModeTrans);
    out.modeBilingual = trUtf8(lang, StrId::CapModeBilingual);
    out.lockTip      = trUtf8(lang, StrId::CapTipLock);
    out.unlockTip    = trUtf8(lang, StrId::CapTipUnlock);
    out.jumpLive     = trUtf8(lang, StrId::CapBtnJumpLive);
    return out;
}

CaptionToolbarMeasure estimateCaptionToolbarMeasure(const CaptionToolbarLabels& labels) {
    CaptionToolbarMeasure m;
    m.pausedTextW    = std::max(34.0f, estimateUtf8TextWidthDip(labels.pausedBadge, 6.6f, 11.5f));
    m.sourceSystemW  = std::max(32.0f, estimateUtf8TextWidthDip(labels.sourceSystem, 6.4f, 11.5f));
    m.sourceMicW     = std::max(22.0f, estimateUtf8TextWidthDip(labels.sourceMic, 6.4f, 11.5f));
    m.modeOrigW      = std::max(38.0f, estimateUtf8TextWidthDip(labels.modeOrig, 6.5f, 11.5f));
    m.modeTransW     = std::max(36.0f, estimateUtf8TextWidthDip(labels.modeTrans, 6.5f, 11.5f));
    m.modeBilingualW = std::max(42.0f, estimateUtf8TextWidthDip(labels.modeBilingual, 6.5f, 11.5f));
    m.unlockTextW    = std::max(38.0f, estimateUtf8TextWidthDip(labels.unlockTip, 6.5f, 11.5f));
    m.jumpLiveTextW  = std::max(38.0f, estimateUtf8TextWidthDip(labels.jumpLive, 6.8f, 11.5f));
    return m;
}

RectI computeCaptionWindowPlacement(int savedX,
                                    int savedY,
                                    int savedWidthDip,
                                    int savedHeightDip,
                                    float dpiScale,
                                    const RectI& workArea,
                                    const RectI& monitorRect) {
    const float scale = std::max(1.0f, dpiScale);
    const RectI bounds = !workArea.empty() ? workArea : monitorRect;
    const RectI outer  = !monitorRect.empty() ? monitorRect : bounds;

    float wDip = (savedWidthDip > 0) ? static_cast<float>(savedWidthDip) : kCaptionDefaultWidthDip;
    float hDip = (savedHeightDip > 0) ? static_cast<float>(savedHeightDip) : kCaptionDefaultHeightDip;
    wDip = std::max(kCaptionMinWidthDip, std::min(kCaptionMaxWidthDip, wDip));
    hDip = std::max(kCaptionMinHeightDip, std::min(kCaptionMaxHeightDip, hDip));

    int wPx = static_cast<int>(std::lround(wDip * scale));
    int hPx = static_cast<int>(std::lround(hDip * scale));
    if (!outer.empty()) {
        const int marginPx = static_cast<int>(std::lround(16.0f * scale));
        wPx = std::min(wPx, std::max(240, outer.width() - marginPx * 2));
        hPx = std::min(hPx, std::max(72, outer.height() - marginPx * 2));
    }

    int xPx = savedX;
    int yPx = savedY;
    if (savedX <= -99999 || savedY <= -99999) {
        if (!bounds.empty()) {
            const int bottomOffsetPx = static_cast<int>(std::lround(72.0f * scale));
            xPx = bounds.left + (bounds.width() - wPx) / 2;
            yPx = bounds.bottom - hPx - bottomOffsetPx;
        } else {
            xPx = 120;
            yPx = 120;
        }
    }

    if (!outer.empty()) {
        const int minVisPx = static_cast<int>(std::lround(48.0f * scale));
        xPx = std::max(outer.left - wPx + minVisPx, std::min(outer.right - minVisPx, xPx));
        yPx = std::max(outer.top, std::min(outer.bottom - minVisPx, yPx));
    }
    return { xPx, yPx, xPx + wPx, yPx + hPx };
}

CaptionChromeLayout computeCaptionChromeLayout(float widthDip,
                                               float heightDip,
                                               int fontSizePt,
                                               bool locked,
                                               bool showJumpLivePill,
                                               const CaptionToolbarMeasure& measure) {
    CaptionChromeLayout L{};
    widthDip = std::max(kCaptionMinWidthDip, widthDip);
    heightDip = std::max(kCaptionMinHeightDip, heightDip);
    const int fontPt = clampCaptionFontSizePt(fontSizePt);

    L.windowRectDip = { 0.0f, 0.0f, widthDip, heightDip };
    L.headerBarDip  = { 10.0f, 5.0f, widthDip - 10.0f, 5.0f + 24.0f };

    const float pillTop = 6.0f;
    const float pillH   = 22.0f;
    const float pillBot = pillTop + pillH;

    // Left cluster (anchored right above the text content start):
    // [Lock]  [Transparent]  [❚❚ / ▶ Pause]  [3-bar meter]
    L.lockBtnDip        = { 12.0f, pillTop, 12.0f + 24.0f, pillBot };
    L.transparentBtnDip = { L.lockBtnDip.right + 4.0f, pillTop, L.lockBtnDip.right + 4.0f + 24.0f, pillBot };
    L.pauseBtnDip       = { L.transparentBtnDip.right + 6.0f, pillTop, L.transparentBtnDip.right + 6.0f + 26.0f, pillBot };
    L.meterSlotDip      = { L.pauseBtnDip.right + 5.0f, pillTop, L.pauseBtnDip.right + 5.0f + 16.0f, pillBot };

    // Right cluster (audio sources grouped with display mode + minimize + close):
    // [🔊 System]  [🎙 Mic]   [Subtitle | Trans | Bilingual]   [—] [×]
    const float closeRight = widthDip - 10.0f;
    L.closeBtnDip    = { closeRight - 22.0f, pillTop, closeRight, pillBot };
    L.minimizeBtnDip = { L.closeBtnDip.left - 2.0f - 22.0f, pillTop, L.closeBtnDip.left - 2.0f, pillBot };

    const float segPadX = 8.0f;
    const float segW0 = measure.modeOrigW + segPadX * 2.0f;
    const float segW1 = measure.modeTransW + segPadX * 2.0f;
    const float segW2 = measure.modeBilingualW + segPadX * 2.0f;
    const float fullTrackW = segW0 + segW1 + segW2 + 4.0f;
    const float trackRight = L.minimizeBtnDip.left - 6.0f;

    const float leftClusterEnd = L.meterSlotDip.right + 8.0f;
    const float fullSysW = 24.0f + measure.sourceSystemW;
    const float fullMicW = 24.0f + measure.sourceMicW;
    const bool useCompactSrc = (leftClusterEnd + fullSysW + 4.0f + fullMicW + 6.0f + fullTrackW > trackRight);
    L.compactSourceIcons = useCompactSrc;

    const float sysW = useCompactSrc ? 26.0f : fullSysW;
    const float micW = useCompactSrc ? 26.0f : fullMicW;
    const float srcPairW = sysW + 4.0f + micW + 6.0f;

    const float trackLeft = trackRight - fullTrackW;
    if (trackLeft - srcPairW >= leftClusterEnd) {
        L.modeTrackDip     = { trackLeft, pillTop, trackRight, pillBot };
        L.modeOrigDip      = { trackLeft + 2.0f, pillTop + 1.5f, trackLeft + 2.0f + segW0, pillBot - 1.5f };
        L.modeTransDip     = { L.modeOrigDip.right, pillTop + 1.5f, L.modeOrigDip.right + segW1, pillBot - 1.5f };
        L.modeBilingualDip = { L.modeTransDip.right, pillTop + 1.5f, L.modeTransDip.right + segW2, pillBot - 1.5f };
    } else {
        // Ultra-narrow window fallback (~360 DIP): keep compact mode pills evenly fitted beside icon sources
        const float avail = std::max(96.0f, trackRight - (leftClusterEnd + srcPairW));
        const float tl = trackRight - avail;
        const float third = (avail - 4.0f) / 3.0f;
        L.modeTrackDip     = { tl, pillTop, trackRight, pillBot };
        L.modeOrigDip      = { tl + 2.0f, pillTop + 1.5f, tl + 2.0f + third, pillBot - 1.5f };
        L.modeTransDip     = { L.modeOrigDip.right, pillTop + 1.5f, L.modeOrigDip.right + third, pillBot - 1.5f };
        L.modeBilingualDip = { L.modeTransDip.right, pillTop + 1.5f, L.modeTransDip.right + third, pillBot - 1.5f };
    }
    L.sourceMicDip    = { L.modeTrackDip.left - 6.0f - micW, pillTop, L.modeTrackDip.left - 6.0f, pillBot };
    L.sourceSystemDip = { L.sourceMicDip.left - 4.0f - sysW, pillTop, L.sourceMicDip.left - 4.0f, pillBot };

    // Unlock pill when Click-Through Lock is ON: anchored TOP-LEFT right above text start (same spot as Lock!)
    const float unlockW = std::min(156.0f, 28.0f + measure.unlockTextW);
    L.unlockPillDip = { 12.0f, pillTop, 12.0f + unlockW, pillBot };
    L.unlockRevealZoneDip = {
        0.0f,
        0.0f,
        std::min(widthDip, L.unlockPillDip.right + 28.0f),
        std::min(heightDip, L.unlockPillDip.bottom + 16.0f)
    };

    // Constant body viewport: never changes with hover state so words never jump under cursor!
    // When height is compact (< 108 DIP), tighten top inset slightly; otherwise keep full 31 DIP lane.
    const float bodyTop = (heightDip < 108.0f) ? 22.0f : (kCaptionHeaderLaneDip + 2.0f);
    const float bodyBot = std::max(bodyTop + 36.0f, heightDip - kCaptionPadBottomDip);
    L.bodyViewportDip = { kCaptionPadXDip, bodyTop, widthDip - kCaptionPadXDip, bodyBot };

    // Tall multi-row scrollable transcript activates once body height comfortably fits >= 3 rows.
    const float tallThreshold = std::max(152.0f, static_cast<float>(fontPt) * 9.2f);
    L.tallFeedMode = (L.bodyViewportDip.height() >= tallThreshold);

    if (showJumpLivePill && !locked) {
        const float jw = measure.jumpLiveTextW + 22.0f;
        const float jh = 22.0f;
        L.jumpLivePillDip = {
            widthDip - kCaptionPadXDip - jw,
            heightDip - 8.0f - jh,
            widthDip - kCaptionPadXDip,
            heightDip - 8.0f
        };
    }

    return L;
}

CaptionControlHit hitTestCaptionControls(const CaptionChromeLayout& chrome,
                                         float xDip,
                                         float yDip,
                                         bool locked,
                                         bool toolbarVisible) {
    if (locked) {
        if (chrome.unlockPillDip.contains(xDip, yDip)) {
            return CaptionControlHit::LockToggle;
        }
        return CaptionControlHit::None;
    }

    if (!chrome.jumpLivePillDip.empty() && chrome.jumpLivePillDip.contains(xDip, yDip)) {
        return CaptionControlHit::JumpLivePill;
    }

    if (!toolbarVisible) return CaptionControlHit::None;

    if (chrome.closeBtnDip.contains(xDip, yDip))         return CaptionControlHit::CloseButton;
    if (chrome.minimizeBtnDip.contains(xDip, yDip))      return CaptionControlHit::MinimizeButton;
    if (chrome.lockBtnDip.contains(xDip, yDip))          return CaptionControlHit::LockToggle;
    if (chrome.transparentBtnDip.contains(xDip, yDip))   return CaptionControlHit::TransparentToggle;
    if (chrome.modeOrigDip.contains(xDip, yDip))         return CaptionControlHit::ModeOrig;
    if (chrome.modeTransDip.contains(xDip, yDip))        return CaptionControlHit::ModeTrans;
    if (chrome.modeBilingualDip.contains(xDip, yDip))    return CaptionControlHit::ModeBilingual;
    if (chrome.sourceMicDip.contains(xDip, yDip))        return CaptionControlHit::SourceMicToggle;
    if (chrome.sourceSystemDip.contains(xDip, yDip))     return CaptionControlHit::SourceSystemToggle;
    if (chrome.pauseBtnDip.contains(xDip, yDip))         return CaptionControlHit::LivePauseToggle;
    return CaptionControlHit::None;
}

CaptionDragKind hitTestCaptionResizeGripDip(float xDip,
                                            float yDip,
                                            float widthDip,
                                            float heightDip,
                                            bool locked) {
    if (locked || widthDip <= 0.0f || heightDip <= 0.0f) return CaptionDragKind::None;
    const float g = kCaptionResizeGripDip;
    const float c = 13.0f;

    const bool l = (xDip >= 0.0f && xDip < g), r = (xDip <= widthDip && xDip > widthDip - g);
    const bool t = (yDip >= 0.0f && yDip < g), b = (yDip <= heightDip && yDip > heightDip - g);
    const bool cl = (xDip >= 0.0f && xDip < c), cr = (xDip <= widthDip && xDip > widthDip - c);
    const bool ct = (yDip >= 0.0f && yDip < c), cb = (yDip <= heightDip && yDip > heightDip - c);

    if ((l && ct) || (t && cl)) return CaptionDragKind::ResizeTL;
    if ((r && ct) || (t && cr)) return CaptionDragKind::ResizeTR;
    if ((l && cb) || (b && cl)) return CaptionDragKind::ResizeBL;
    if ((r && cb) || (b && cr)) return CaptionDragKind::ResizeBR;
    if (l) return CaptionDragKind::ResizeL;
    if (r) return CaptionDragKind::ResizeR;
    if (t) return CaptionDragKind::ResizeT;
    if (b) return CaptionDragKind::ResizeB;
    return CaptionDragKind::None;
}

RectI computeCaptionDraggedRect(CaptionDragKind kind,
                                const RectI& startRectPx,
                                int dxPx,
                                int dyPx,
                                float dpiScale) {
    RectI r = startRectPx;
    if (kind == CaptionDragKind::None) return r;
    if (kind == CaptionDragKind::MoveWindow) {
        r.left += dxPx; r.right += dxPx;
        r.top  += dyPx; r.bottom += dyPx;
        return r;
    }
    const float sc = std::max(1.0f, dpiScale);
    const int minW = static_cast<int>(std::lround(kCaptionMinWidthDip * sc));
    const int maxW = static_cast<int>(std::lround(kCaptionMaxWidthDip * sc));
    const int minH = static_cast<int>(std::lround(kCaptionMinHeightDip * sc));
    const int maxH = static_cast<int>(std::lround(kCaptionMaxHeightDip * sc));

    if (kind == CaptionDragKind::ResizeL || kind == CaptionDragKind::ResizeTL || kind == CaptionDragKind::ResizeBL) {
        r.left = std::clamp(r.left + dxPx, r.right - maxW, r.right - minW);
    }
    if (kind == CaptionDragKind::ResizeR || kind == CaptionDragKind::ResizeTR || kind == CaptionDragKind::ResizeBR) {
        r.right = std::clamp(r.right + dxPx, r.left + minW, r.left + maxW);
    }
    if (kind == CaptionDragKind::ResizeT || kind == CaptionDragKind::ResizeTL || kind == CaptionDragKind::ResizeTR) {
        r.top = std::clamp(r.top + dyPx, r.bottom - maxH, r.bottom - minH);
    }
    if (kind == CaptionDragKind::ResizeB || kind == CaptionDragKind::ResizeBL || kind == CaptionDragKind::ResizeBR) {
        r.bottom = std::clamp(r.bottom + dyPx, r.top + minH, r.top + maxH);
    }
    return r;
}

CaptionTransStyle resolveCaptionTransStyle(const std::string& fontColorKey,
                                           const std::string& bgStyleKey) {
    CaptionTransStyle st;
    const std::string fc = toLowerAscii(trimAscii(fontColorKey));
    if (fc == "yellow") {
        st.textColor = { 1.0f, 0.92f, 0.35f, 1.0f };
    } else if (fc == "cyan") {
        st.textColor = { 0.56f, 0.93f, 1.0f, 1.0f };
    } else if (fc == "green") {
        st.textColor = { 0.58f, 1.0f, 0.50f, 1.0f };
    } else {
        st.textColor = { 1.0f, 1.0f, 1.0f, 1.0f };
    }

    const std::string bg = toLowerAscii(trimAscii(bgStyleKey));
    if (bg == "pill") {
        st.drawOutline = false;
        st.drawShadow = true;
        st.lineStripAlpha = 0.68f;
    } else if (bg == "shadow") {
        st.drawOutline = false;
        st.drawShadow = true;
        st.lineStripAlpha = 0.0f;
    } else {
        st.drawOutline = true;
        st.drawShadow = true;
        st.lineStripAlpha = 0.0f;
    }
    return st;
}

CaptionSegmentDisplayLines resolveCaptionSegmentDisplayLines(
    CaptionDisplayMode mode,
    const CaptionSegment& seg,
    const std::string& animatedOriginal,
    const std::string& animatedTranslation) {
    CaptionSegmentDisplayLines out;
    const bool wantOrig = (mode == CaptionDisplayMode::OriginalOnly ||
                           mode == CaptionDisplayMode::Bilingual);
    const bool wantTrans = (mode == CaptionDisplayMode::TranslationOnly ||
                            mode == CaptionDisplayMode::Bilingual);

    if (wantOrig) {
        out.originalText = trimAscii(animatedOriginal);
    }
    if (wantTrans) {
        out.translationText = trimAscii(animatedTranslation);
        if (mode == CaptionDisplayMode::TranslationOnly &&
            out.translationText.empty() &&
            seg.sameLanguage &&
            !animatedOriginal.empty()) {
            out.translationText = trimAscii(animatedOriginal);
        }
    }

    out.origIsPrimary = (mode == CaptionDisplayMode::OriginalOnly) ||
                        (mode == CaptionDisplayMode::Bilingual &&
                         out.translationText.empty() &&
                         seg.sameLanguage);
    return out;
}

std::u16string utf8ToUtf16WithOffsets(const std::string& utf8,
                                      std::vector<size_t>* outUtf16ToUtf8Byte) {
    std::u16string u16;
    u16.reserve(utf8.size());
    if (outUtf16ToUtf8Byte) {
        outUtf16ToUtf8Byte->clear();
        outUtf16ToUtf8Byte->reserve(utf8.size() + 1);
    }

    size_t i = 0;
    while (i < utf8.size()) {
        const size_t cpByteStart = i;
        uint32_t cp = decodeUtf8Codepoint(utf8, i);
        if (cp == 0 && i >= utf8.size()) break;
        if (cp <= 0xFFFFu) {
            if (outUtf16ToUtf8Byte) outUtf16ToUtf8Byte->push_back(cpByteStart);
            u16.push_back(static_cast<char16_t>(cp));
        } else if (cp <= 0x10FFFFu) {
            const uint32_t v = cp - 0x10000u;
            if (outUtf16ToUtf8Byte) {
                outUtf16ToUtf8Byte->push_back(cpByteStart);
                outUtf16ToUtf8Byte->push_back(cpByteStart);
            }
            u16.push_back(static_cast<char16_t>(0xD800u + (v >> 10)));
            u16.push_back(static_cast<char16_t>(0xDC00u + (v & 0x3FFu)));
        }
    }
    if (outUtf16ToUtf8Byte) outUtf16ToUtf8Byte->push_back(utf8.size());
    return u16;
}

CaptionWordHitSpan extractCaptionWordAtUtf16(const std::string& sentenceUtf8,
                                             const char16_t* utf16,
                                             size_t utf16Len,
                                             const std::vector<size_t>& utf16ToUtf8Byte,
                                             uint32_t hitPos16,
                                             const std::function<bool(const std::string&)>& dictContains) {
    CaptionWordHitSpan out;
    if (sentenceUtf8.empty() || !utf16 || utf16Len == 0 || hitPos16 >= utf16Len) return out;
    if (utf16ToUtf8Byte.size() < utf16Len + 1) return out;

    uint32_t cur = hitPos16;
    uint32_t curUnits = 1;
    uint32_t cp = decodeU16At(utf16, utf16Len, cur, curUnits);
    // If cursor landed directly on a combining mark (e.g. Devanagari/Thai vowel/tone mark or NFD accent),
    // step back to its base codepoint so script classification sees the true base character.
    while (isUnicodeCombiningMarkCp(cp) && cur > 0) {
        uint32_t prev = cur - 1, u = 1;
        uint32_t pcp = decodeU16At(utf16, utf16Len, prev, u);
        if (!isWordCoreCodepoint(pcp)) break;
        cur = prev;
        curUnits = u;
        cp = pcp;
    }
    if (!isWordCoreCodepoint(cp) || isUnicodeCombiningMarkCp(cp)) return out;

    uint32_t start16 = cur;
    uint32_t end16   = cur + curUnits;
    while (end16 < utf16Len) {
        uint32_t nxt = end16, u = 1;
        if (!isUnicodeCombiningMarkCp(decodeU16At(utf16, utf16Len, nxt, u))) break;
        end16 = nxt + u;
    }
    bool singleCjk = false;

    auto scriptBucketOf = [](uint32_t c) -> int {
        if (isLatinLetterCp(c)) return 1;
        if (isCyrillicCp(c)) return 2;
        if (isArabicCp(c)) return 3;
        if (isGreekCp(c)) return 4;
        if (isHebrewCp(c)) return 5;
        if (isSpacedIndicCp(c)) return 6;
        if (isUnspacedBrahmicCp(c)) return 7;
        if (c >= '0' && c <= '9') return 8;
        if (isUnicodeLetterCp(c) && !isCjkIdeographCp(c) && !isKanaCp(c) && !isHangulCp(c)) return 9;
        return 0;
    };

    if (isCjkIdeographCp(cp) || isKanaCp(cp) || cp == 0x30FC) {
        const bool lineHasKana = (countScriptsUtf8(sentenceUtf8).kana > 0);
        const size_t targetByte = (start16 < utf16ToUtf8Byte.size()) ? utf16ToUtf8Byte[start16] : sentenceUtf8.size();
        UnspacedCursorSpan uSpan;
        if (targetByte < sentenceUtf8.size() &&
            resolveUnspacedCursorSpan(sentenceUtf8, targetByte, lineHasKana, dictContains, uSpan) &&
            uSpan.endByte > uSpan.startByte) {
            auto itS = std::lower_bound(utf16ToUtf8Byte.begin(), utf16ToUtf8Byte.end(), uSpan.startByte);
            auto itE = std::lower_bound(utf16ToUtf8Byte.begin(), utf16ToUtf8Byte.end(), uSpan.endByte);
            if (itS != utf16ToUtf8Byte.end() && itE != utf16ToUtf8Byte.end() && itE > itS) {
                start16 = static_cast<uint32_t>(itS - utf16ToUtf8Byte.begin());
                end16 = static_cast<uint32_t>(itE - utf16ToUtf8Byte.begin());
                singleCjk = uSpan.isProvisionalSingleChar;
            }
        } else {
            singleCjk = isCjkIdeographCp(cp);
        }
    } else if (isHangulCp(cp)) {
        while (start16 > 0) {
            uint32_t p = start16 - 1, u = 1;
            uint32_t pcp = decodeU16At(utf16, utf16Len, p, u);
            if (!isHangulCp(pcp) && !isUnicodeCombiningMarkCp(pcp)) break;
            start16 = p;
        }
        while (end16 < utf16Len) {
            uint32_t p = end16, u = 1;
            uint32_t ncp = decodeU16At(utf16, utf16Len, p, u);
            if (!isHangulCp(ncp) && !isUnicodeCombiningMarkCp(ncp)) break;
            end16 = p + u;
        }
    } else {
        const int baseBucket = scriptBucketOf(cp);
        if (baseBucket == 0) return out;
        auto isTokenBody = [baseBucket, &scriptBucketOf](uint32_t c) {
            if (isUnicodeCombiningMarkCp(c)) return true;
            if (baseBucket == 1 && (isInternalWordJoiner(c) || (c >= '0' && c <= '9'))) return c != '_';
            return scriptBucketOf(c) == baseBucket;
        };
        while (start16 > 0) {
            uint32_t p = start16 - 1, u = 1;
            if (!isTokenBody(decodeU16At(utf16, utf16Len, p, u))) break;
            start16 = p;
        }
        while (end16 < utf16Len) {
            uint32_t p = end16, u = 1;
            if (!isTokenBody(decodeU16At(utf16, utf16Len, p, u))) break;
            end16 = p + u;
        }
        while (start16 < end16) {
            uint32_t p = start16, u = 1;
            if (!isInternalWordJoiner(decodeU16At(utf16, utf16Len, p, u))) break;
            start16 = p + u;
        }
        while (end16 > start16) {
            uint32_t p = end16 - 1, u = 1;
            if (!isInternalWordJoiner(decodeU16At(utf16, utf16Len, p, u))) break;
            end16 = p;
        }
        // Strip trailing English possessive 's
        if (baseBucket == 1 && end16 > start16 + 2) {
            uint32_t pLast = end16 - 1, uL = 1;
            uint32_t lastC = decodeU16At(utf16, utf16Len, pLast, uL);
            if ((lastC == 's' || lastC == 'S') && pLast > start16) {
                uint32_t pAp = pLast - 1, uA = 1;
                uint32_t apC = decodeU16At(utf16, utf16Len, pAp, uA);
                if (apC == '\'' || apC == 0x2019) end16 = pAp;
            }
        }
    }

    if (end16 <= start16 || end16 >= utf16ToUtf8Byte.size()) return out;
    const size_t bStart = utf16ToUtf8Byte[start16];
    const size_t bEnd   = utf16ToUtf8Byte[end16];
    if (bEnd <= bStart || bEnd > sentenceUtf8.size()) return out;

    std::string word = trimAscii(sentenceUtf8.substr(bStart, bEnd - bStart));
    if (word.empty()) return out;

    out.found = true;
    out.word = std::move(word);
    out.utf16Start = start16;
    out.utf16Length = end16 - start16;
    out.utf8Offset = bStart;
    out.utf8Length = bEnd - bStart;
    out.isProvisionalCjkChar = singleCjk;
    return out;
}

OcrHit buildCaptionDirectOcrHit(const CaptionWordHitSpan& span,
                                const std::string& sentenceUtf8,
                                const RectI& wordScreenRect,
                                const RectI& paragraphScreenRect) {
    OcrHit hit;
    if (!span.found || span.word.empty()) return hit;
    hit.found = true;
    hit.word = span.word;
    hit.rawToken = span.word;
    hit.wordRect = wordScreenRect;
    hit.paragraphRect = paragraphScreenRect.empty() ? wordScreenRect : paragraphScreenRect;
    hit.sentence = sentenceUtf8;
    hit.paragraphContext = sentenceUtf8;
    hit.wordOffsetInSentence = span.utf8Offset;
    hit.wordLenInSentence = span.utf8Length;
    hit.isProvisionalCjkChar = span.isProvisionalCjkChar;
    hit.hasSentenceContext = !sentenceUtf8.empty();
    hit.sentenceTruncated = false;
    hit.lineWords.push_back(OcrWordBox{ span.word, wordScreenRect });
    hit.elapsedMs = 0.02;
    return hit;
}

} // namespace ui
} // namespace hoverdict
