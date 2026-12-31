#include "ui/win/popup_window.h"
#include "ui/win/tray_icon.h"
#include "ai/ai_client.h"
#include "audio/tts_lang.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"

#include <algorithm>
#include <cmath>
#include <windowsx.h>

namespace hoverdict {

namespace {

constexpr wchar_t kPopupClassName[] = L"HoverDict_PopupCardWnd";
constexpr UINT_PTR kAnimTimerId = 1001;
constexpr UINT WM_APP_POPUP_VSYNC = WM_APP + 42;

constexpr ui::DictFontSizes kPopupFontSizes{
    21.0f, 12.5f, 10.5f, 11.0f, 11.0f, 11.5f,
    13.5f, 21.0f, 11.5f, 12.0f,
    13.5f, 20.5f, 13.5f, 21.5f
};

size_t countUtf8CodepointsRange(const std::string& s, size_t start) {
    size_t n = 0;
    for (size_t i = start; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

size_t advanceUtf8ByCodepoints(const std::string& s, size_t start, size_t maxCps) {
    size_t i = start;
    size_t cps = 0;
    while (i < s.size() && cps < maxCps) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = 1;
        if ((c & 0x80u) == 0x00u) len = 1;
        else if ((c & 0xE0u) == 0xC0u) len = 2;
        else if ((c & 0xF0u) == 0xE0u) len = 3;
        else if ((c & 0xF8u) == 0xF0u) len = 4;
        if (i + len > s.size()) { i = s.size(); break; }
        i += len;
        ++cps;
    }
    return i;
}

} // namespace

PopupWindow::PopupWindow() = default;
PopupWindow::~PopupWindow() { destroy(); }

bool PopupWindow::create(HINSTANCE hInst) {
    if (!initFactoriesAndFormats()) {
        logErr("PopupWindow: failed to initialize Direct2D/DirectWrite factories");
        return false;
    }

    WNDCLASSEXW wc{ sizeof(wc), 0,
                    ui::windowThunk<PopupWindow, &PopupWindow::hwnd_, &PopupWindow::handleMessage>,
                    0, 0, hInst, nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kPopupClassName, nullptr };
    applyAppIconToWndClass(wc, hInst);
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kPopupClassName, L"HoverDictPopup", WS_POPUP | WS_CLIPSIBLINGS,
        0, 0, 1, 1, nullptr, nullptr, hInst, this);
    if (!hwnd_) return false;
    vsyncReady_ = vsyncPacer_.start(hwnd_, WM_APP_POPUP_VSYNC);
    return true;
}

void PopupWindow::destroy() {
    stopAnimTimer();
    vsyncPacer_.shutdown();
    vsyncReady_ = false;
    releaseCachedLayoutsAndSurface();
    surf_.release();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
}

void PopupWindow::notifyStateChanged(bool isNewShow) {
    if (onStateChanged_) {
        onStateChanged_(visible_,
                        visible_ ? visibleCardScreenRect() : RectI{},
                        wordRect_,
                        isNewShow,
                        visible_ && pinned_,
                        visible_ && paragraphMode_,
                        visible_ && speaker_.isSentenceActive());
    }
}

bool PopupWindow::initFactoriesAndFormats() {
    if (!surf_.initMinimal(true)) return false;
    if (!textRenderParams_) {
        surf_.dwrite()->CreateCustomRenderingParams(
            1.8f, 0.45f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
            DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, &textRenderParams_);
    }
    if (!dictFmt_.built) rebuildTextFormats(uiLang_);
    return true;
}

void PopupWindow::rebuildTextFormats(UiLang uiLang) {
    dictFmt_.rebuild(surf_.dwrite(), uiLang, kPopupFontSizes);
}

void PopupWindow::beginPresent(uint64_t requestId, const AppConfig& cfg, bool paragraphMode) {
    activeRequestId_ = requestId;
    pinned_ = false;
    hoverPin_ = false;
    pinBtn_ = {};
    paragraphMode_ = paragraphMode;
    paraStreamDone_ = false;
    paraError_ = false;
    streamingHeightLerp_ = false;
    hoverParaCopy_ = false;
    paraReceivedUtf8_.clear();
    paraDisplayedUtf8_.clear();
    paraProviderLabel_.clear();
    paraStatusText_.clear();
    paraRevealBudget_ = 0.0;
    paraCopyBtn_ = {};
    layParaTitle_.Reset(); layParaProvider_.Reset(); layParaCopy_.Reset(); layParaBody_.Reset(); layParaStatus_.Reset();

    const UiLang nextLang = resolveUiLanguage(cfg.uiLanguage);
    if (!dictFmt_.built || nextLang != uiLang_) {
        uiLang_ = nextLang;
        rebuildTextFormats(uiLang_);
    }
    targetLang_ = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    sourceLangs_ = cfg.sourceLanguages;
    dict_ = DictEntry{};
    preLemmaDict_ = DictEntry{};
    viewingLemma_ = false;
    expandedBlocks_.clear();
    hoveredToggleBlock_ = -1;
    ocrHit_ = OcrHit{};
    ai_ = AiExplainResult{};
    aiErrorText_.clear();
    layAiError_.Reset();
    hasOfflineContent_ = false;
    hasAi_ = false;
    aiPending_ = false;
    visionFallbackPending_ = false;
    replacingEmptyHint_ = false;
    aiRevealProgress_ = 1.0f;
    lastSentenceAlignmentCount_ = 0;
    speaker_.reset();
    dark_ = ui::resolveDarkTheme(cfg.theme);
    HIGHCONTRASTW hc{ sizeof(hc) };
    highContrast_ = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
                    ((hc.dwFlags & HCF_HIGHCONTRASTON) != 0);
}

void PopupWindow::commitPresent(float initialContentH, bool forceZeroScroll) {
    currentCardH_ = animStartH_ = animTargetH_ = placement_.initialHeightDip;
    animatingHeight_ = false;
    scrollY_ = targetScrollY_ = 0.0f;
    scrollSmoothRate_ = 22.0f;
    maxScrollY_ = forceZeroScroll ? 0.0f : std::max(0.0f, initialContentH - currentCardH_);
    scrollCueAlpha_ = (maxScrollY_ > 1.0f) ? 1.0f : 0.0f;
    fadeAlpha_ = shimmerPhase_ = 0.0f;
    hoverWordSpeaker_ = hoverSentenceSpeaker_ = hoverHeadword_ = hoverLemma_ = copiedToastActive_ = false;
    hasCursorClientPt_ = false;
    sentenceHover_ = {};
    showTime_ = lastTick_ = std::chrono::steady_clock::now();

    if (!surf_.ensureRenderTarget() || !surf_.ensureBackBuffer(placement_.surfaceWidthPx, placement_.surfaceHeightPx, true)) {
        return;
    }
    vsyncPacer_.updateTargetMonitorAt({ placement_.cardLeftPx, placement_.cardTopPx });

    // Upload the fresh layered bitmap and geometry via UpdateLayeredWindow BEFORE revealing
    // the HWND so DWM never flashes stale pixels from a previous lookup.
    visible_ = true;
    renderFrame();
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    notifyStateChanged(true);
    startAnimTimer();
}

void PopupWindow::presentPopup(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                               const CapturedImage& capInfo, const AppConfig& cfg,
                               bool aiPending, bool visionFallback) {
    if (!hwnd_) return;

    beginPresent(requestId, cfg, false);
    dict_ = entry;
    ocrHit_ = ocrHit;
    aiPending_ = aiPending;
    visionFallbackPending_ = visionFallback;

    if (visionFallback) {
        wordRect_ = { capInfo.cursorX - 6, capInfo.cursorY - 10, capInfo.cursorX + 6, capInfo.cursorY + 10 };
    } else {
        wordRect_ = ocrHit.wordRect;
        if (wordRect_.empty()) {
            wordRect_ = { capInfo.cursorX - 2, capInfo.cursorY - 10, capInfo.cursorX + 2, capInfo.cursorY + 10 };
        }
    }

    capMonitorRect_ = capInfo.monitorRect;
    capWorkRect_ = capInfo.workRect;
    capIsFullscreen_ = capInfo.isFullscreenApp;
    capDpi_ = capInfo.dpi;
    minHeightDip_ = static_cast<float>(cfg.popupMinHeight);
    maxHeightDip_ = static_cast<float>(cfg.popupMaxHeight);
    placement_.cardWidthDip = static_cast<float>(cfg.popupWidth);
    placement_.dpiScale = std::max(1.0f, static_cast<float>(capInfo.dpi) / 96.0f);
    buildOfflineLayouts();
    if (hasOfflineContent_ && aiPending_) buildAiErrorLayout();

    const float initialDesiredH = (hasOfflineContent_ && aiPending_) ? totalContentH_ : offlineContentH_;
    placement_ = computePopupPlacement(
        wordRect_, capInfo.monitorRect, capInfo.workRect, capInfo.isFullscreenApp, capInfo.dpi,
        static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
        static_cast<float>(cfg.popupMaxHeight), initialDesiredH);
    commitPresent(initialDesiredH, visionFallback);
}

void PopupWindow::showOffline(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                              const CapturedImage& capInfo, const AppConfig& cfg, bool aiPending) {
    presentPopup(requestId, entry, ocrHit, capInfo, cfg, aiPending, false);
}

void PopupWindow::showVisionFallbackPending(uint64_t requestId, const CapturedImage& capInfo, const AppConfig& cfg) {
    presentPopup(requestId, DictEntry{}, OcrHit{}, capInfo, cfg, true, true);
}

void PopupWindow::showParagraphPending(uint64_t requestId, const RectI& regionRect, const CapturedImage& capInfo,
                                       const AppConfig& cfg, const std::string& providerLabel) {
    if (!hwnd_) return;

    beginPresent(requestId, cfg, true);
    paraProviderLabel_ = providerLabel;
    aiPending_ = true;

    wordRect_ = regionRect.empty()
        ? RectI{ capInfo.cursorX - 6, capInfo.cursorY - 10, capInfo.cursorX + 6, capInfo.cursorY + 10 }
        : regionRect;

    capMonitorRect_ = capInfo.monitorRect;
    capWorkRect_ = capInfo.workRect;
    capIsFullscreen_ = capInfo.isFullscreenApp;
    capDpi_ = capInfo.dpi;
    minHeightDip_ = static_cast<float>(cfg.popupMinHeight);
    maxHeightDip_ = static_cast<float>(cfg.popupMaxHeight);
    placement_.cardWidthDip = static_cast<float>(cfg.popupWidth);
    placement_.dpiScale = std::max(1.0f, static_cast<float>(capInfo.dpi) / 96.0f);
    buildParagraphLayouts();

    placement_ = computeSidePopupPlacement(
        wordRect_, capInfo.monitorRect, capInfo.workRect, capInfo.isFullscreenApp, capInfo.dpi,
        static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
        static_cast<float>(cfg.popupMaxHeight), totalContentH_);
    if (std::fabs(placement_.cardWidthDip - static_cast<float>(cfg.popupWidth)) > 1.0f) {
        buildParagraphLayouts();
        placement_ = computeSidePopupPlacement(
            wordRect_, capInfo.monitorRect, capInfo.workRect, capInfo.isFullscreenApp, capInfo.dpi,
            placement_.cardWidthDip, static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), totalContentH_);
    }
    commitPresent(totalContentH_);
}

void PopupWindow::updateParagraphHeightTarget() {
    float desiredH = std::min(placement_.maxExpandHeightDip, std::max(minHeightDip_, totalContentH_));
    animTargetH_ = desiredH;
    maxScrollY_ = std::max(0.0f, totalContentH_ - desiredH);
    scrollY_ = std::min(scrollY_, maxScrollY_);
    targetScrollY_ = std::min(targetScrollY_, maxScrollY_);
    if (std::fabs(animTargetH_ - currentCardH_) > 0.35f) {
        streamingHeightLerp_ = true;
    }
}

bool PopupWindow::advanceParagraphReveal(float dt) {
    if (!paragraphMode_ || paraDisplayedUtf8_.size() >= paraReceivedUtf8_.size()) return false;
    const size_t remCps = countUtf8CodepointsRange(paraReceivedUtf8_, paraDisplayedUtf8_.size());
    if (remCps == 0) {
        paraDisplayedUtf8_ = paraReceivedUtf8_;
        updateParagraphBodyLayout();
        updateParagraphHeightTarget();
        return true;
    }

    const double cpsPerSec = paraStreamDone_
        ? std::max(220.0, static_cast<double>(remCps) * 16.0)
        : std::max(95.0, static_cast<double>(remCps) * 10.5);
    paraRevealBudget_ += cpsPerSec * static_cast<double>(dt);
    size_t stepCps = static_cast<size_t>(std::floor(paraRevealBudget_));
    if (stepCps == 0) return false;
    paraRevealBudget_ -= static_cast<double>(stepCps);
    stepCps = std::min(stepCps, remCps);

    size_t nextEnd = advanceUtf8ByCodepoints(paraReceivedUtf8_, paraDisplayedUtf8_.size(), stepCps);
    if (nextEnd > paraDisplayedUtf8_.size()) {
        paraDisplayedUtf8_.assign(paraReceivedUtf8_, 0, nextEnd);
        updateParagraphBodyLayout();
        updateParagraphHeightTarget();
        return true;
    }
    return false;
}

void PopupWindow::appendParagraphStreamChunk(uint64_t requestId, const std::string& deltaUtf8) {
    if (!visible_ || !paragraphMode_ || requestId != activeRequestId_ || deltaUtf8.empty()) return;
    const bool wasEmpty = paraDisplayedUtf8_.empty();
    paraReceivedUtf8_ += deltaUtf8;
    if (wasEmpty) {
        // Reveal initial token immediately for zero perceived TTFT while smoothing large bursts.
        size_t firstEnd = advanceUtf8ByCodepoints(paraReceivedUtf8_, 0, 3);
        paraDisplayedUtf8_.assign(paraReceivedUtf8_, 0, firstEnd);
        paraRevealBudget_ = 0.0;
        buildParagraphLayouts();
        updateParagraphHeightTarget();
        renderFrame();
    }
    startAnimTimer();
}

void PopupWindow::finishParagraphStream(uint64_t requestId, bool ok,
                                        const std::string& finalProviderLabel,
                                        const std::string& errorMessage) {
    if (!visible_ || !paragraphMode_ || requestId != activeRequestId_) return;
    aiPending_ = false;
    paraStreamDone_ = true;
    if (!finalProviderLabel.empty()) paraProviderLabel_ = finalProviderLabel;

    if (!ok && !errorMessage.empty() && errorMessage != "Cancelled") {
        paraError_ = true;
        paraStatusText_ = errorMessage;
    } else if (ok && trimAscii(paraReceivedUtf8_).empty()) {
        paraError_ = false;
        paraStatusText_ = trUtf8(uiLang_, StrId::PopupParagraphEmpty);
    }

    buildParagraphLayouts();
    updateParagraphHeightTarget();
    startAnimTimer();
    renderFrame();
}

void PopupWindow::applyAiResult(uint64_t requestId, const AiExplainResult& ai, const DictEntry* correctedDict) {
    if (!visible_ || requestId != activeRequestId_) return;
    const bool wasShowingEmptyHint = (!hasOfflineContent_ && layEmptyHint_ != nullptr);
    const bool wasVisionFallback = visionFallbackPending_;
    const bool upgradingFromPartial = (hasAi_ && ai_.ok && ai_.isPartial);

    ai_ = ai;
    aiErrorText_.clear();
    layAiError_.Reset();
    hasAi_ = ai.ok;
    aiPending_ = ai.ok && ai.isPartial;
    if (hasAi_) visionFallbackPending_ = false;
    if (!hasAi_) {
        if (!hasOfflineContent_) rebuildEmptyHintLayout();
        renderFrame();
        return;
    }

    const std::string prevHw = displayedHeadword();
    bool wordReplaced = wasVisionFallback;
    auto resetHoverForWordReplace = [&]() {
        preLemmaDict_ = DictEntry{};
        viewingLemma_ = false;
        expandedBlocks_.clear();
        buildOfflineLayouts();
        wordReplaced = true;
        hoverHeadword_ = hoverLemma_ = hoverWordSpeaker_ = copiedToastActive_ = false;
        hoveredToggleBlock_ = -1;
        sentenceHover_ = {};
    };

    if (correctedDict != nullptr) {
        dict_ = *correctedDict;
        applyAiDictionaryGaps(dict_, ai, targetLang_, onLookup_);
        const bool hwChanged = !prevHw.empty() && toLowerUtf8(displayedHeadword()) != toLowerUtf8(prevHw);
        if (!ai.word.empty() && (hwChanged || wasVisionFallback)) ocrHit_.word = ai.word;
        resetHoverForWordReplace();
        if (hwChanged || wasVisionFallback) scrollY_ = targetScrollY_ = 0.0f;
    } else {
        bool dictChanged = false;
        if (!ai.word.empty() && !hasOfflineContent_) {
            std::string curHw = displayedHeadword();
            if (curHw != ai.word) {
                if (onLookup_) {
                    DictEntry resolved = onLookup_(ai.word);
                    if (!resolved.found) { resolved.headword = resolved.queriedWord = ai.word; }
                    dict_ = std::move(resolved);
                } else {
                    dict_.headword = dict_.queriedWord = ai.word;
                }
                ocrHit_.word = ai.word;
                dictChanged = true;
            }
        }
        if (applyAiDictionaryGaps(dict_, ai, targetLang_, onLookup_)) {
            dictChanged = true;
        }
        if (dictChanged) {
            resetHoverForWordReplace();
        }
    }

    replacingEmptyHint_ = (!hasOfflineContent_ && wasShowingEmptyHint && !wasVisionFallback);
    if (!replacingEmptyHint_) layEmptyHint_.Reset();

    if (!upgradingFromPartial) {
        aiRevealProgress_ = 0.0f;
        aiRevealStart_ = std::chrono::steady_clock::now();
    }
    sentenceHover_ = {};
    syncOfflineSenseMatches(/*snapImmediate=*/false);
    buildOnlineLayouts();

    auto decision = decideOnlineTransition(placement_, currentCardH_, totalContentH_);
    if ((wordReplaced || replacingEmptyHint_) && !decision.shouldAnimateExpand) {
        float desiredH = std::min(placement_.maxExpandHeightDip, std::max(minHeightDip_, totalContentH_));
        if (std::fabs(desiredH - currentCardH_) > 0.5f) {
            decision.shouldAnimateExpand = true;
            decision.targetHeightDip = desiredH;
            decision.maxScrollDip = std::max(0.0f, totalContentH_ - desiredH);
        }
    }
    maxScrollY_ = decision.maxScrollDip;
    scrollY_ = std::min(scrollY_, maxScrollY_);
    targetScrollY_ = std::min(targetScrollY_, maxScrollY_);

    if (upgradingFromPartial) {
        if (decision.shouldAnimateExpand || streamingHeightLerp_) {
            animTargetH_ = decision.targetHeightDip;
            animatingHeight_ = false;
            streamingHeightLerp_ = (std::fabs(animTargetH_ - currentCardH_) > 0.35f);
        }
    } else {
        streamingHeightLerp_ = false;
        animatingHeight_ = decision.shouldAnimateExpand;
        if (animatingHeight_) {
            animStartH_ = currentCardH_;
            animTargetH_ = decision.targetHeightDip;
            heightAnimStart_ = std::chrono::steady_clock::now();
        }
    }
    startAnimTimer();
    if (upgradingFromPartial && ai.isPartial && vsyncReady_) {
        requestVsyncRepaint();
    } else {
        renderFrame();
    }
}

void PopupWindow::reconcileHeightToContent(bool rebuildAll) {
    if (rebuildAll) {
        buildOfflineLayouts();
        if (hasAi_ && ai_.ok) {
            if (!hasOfflineContent_) layEmptyHint_.Reset();
            buildOnlineLayouts();
        } else if (hasOfflineContent_ && (aiPending_ || !aiErrorText_.empty())) {
            buildAiErrorLayout();
        }
    }
    float desiredH = std::min(placement_.maxExpandHeightDip, std::max(minHeightDip_, totalContentH_));
    maxScrollY_ = std::max(0.0f, totalContentH_ - desiredH);
    scrollY_ = std::min(scrollY_, maxScrollY_);
    targetScrollY_ = std::min(targetScrollY_, maxScrollY_);
    if (std::fabs(desiredH - currentCardH_) > 0.5f) {
        animStartH_ = currentCardH_;
        animTargetH_ = desiredH;
        animatingHeight_ = true;
        heightAnimStart_ = std::chrono::steady_clock::now();
        startAnimTimer();
    }
}

void PopupWindow::triggerCopiedToast() {
    copiedToastActive_ = true;
    copiedToastStart_ = std::chrono::steady_clock::now();
    startAnimTimer();
    renderFrame();
}

bool PopupWindow::anyHoverActive() const {
    return hoverHeadword_ || hoverLemma_ || hoverWordSpeaker_ || hoverSentenceSpeaker_ ||
           hoverParaCopy_ || hoverPin_ || hoveredToggleBlock_ >= 0 || sentenceHover_.active();
}

void PopupWindow::toggleLemmaView() {
    if (!visible_) return;
    if (viewingLemma_) {
        dict_ = preLemmaDict_;
        preLemmaDict_ = DictEntry{};
        viewingLemma_ = false;
    } else {
        if (dict_.lemma.empty() || !onLookup_) return;
        DictEntry base = onLookup_(dict_.lemma);
        if (!base.found) return;
        preLemmaDict_ = dict_;
        dict_ = std::move(base);
        viewingLemma_ = true;
    }
    hoverHeadword_ = hoverLemma_ = hoverWordSpeaker_ = copiedToastActive_ = false;
    hoveredToggleBlock_ = -1;
    expandedBlocks_.clear();
    sentenceHover_ = {};

    reconcileHeightToContent(true);
    renderFrame();
}

void PopupWindow::toggleDictBlockExpand(size_t blockIndex) {
    if (!visible_ || paragraphMode_) return;
    if (blockIndex >= expandedBlocks_.size()) expandedBlocks_.resize(blockIndex + 1, false);
    expandedBlocks_[blockIndex] = !expandedBlocks_[blockIndex];
    hoveredToggleBlock_ = -1;

    reconcileHeightToContent(true);
    renderFrame();
}

void PopupWindow::updateAiAlignments(uint64_t requestId, const std::vector<WordAlignment>& alignments) {
    if (!visible_ || paragraphMode_ || requestId != activeRequestId_ || !hasAi_ || !ai_.ok) return;
    ai_.alignments = alignments;
    backfillTranslationHighlightFromAlignments(ai_.sentence, ai_.translation, ai_.alignments, &ai_.contextMeaning);
    sentenceHover_ = {};
    syncOfflineSenseMatches(/*snapImmediate=*/false);
    if (senseBlock_.isReelAnimating(scrollConvergenceEpsDip())) startAnimTimer();
    buildOnlineLayouts();
    if (hwnd_) {
        POINT pt{};
        if (GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt)) {
            updateHoverStateAtClientPt(pt.x, pt.y, /*scheduleRepaint=*/false);
        }
    }
    renderFrame();
}

void PopupWindow::updateAnchorWordRect(uint64_t requestId, const RectI& wordRect) {
    if (!visible_ || paragraphMode_ || requestId != activeRequestId_ || wordRect.empty()) return;
    wordRect_ = wordRect;
    ocrHit_.wordRect = wordRect;
    if (!pinned_ && !capMonitorRect_.empty()) {
        const RectI cardR = visibleCardScreenRect();
        const bool overlaps = !cardR.empty() &&
            wordRect.right > cardR.left - 2 && wordRect.left < cardR.right + 2 &&
            wordRect.bottom > cardR.top - 2 && wordRect.top < cardR.bottom + 2;
        if (overlaps) {
            PopupPlacement nextPl = computePopupPlacement(
                wordRect_, capMonitorRect_, capWorkRect_, capIsFullscreen_, capDpi_,
                placement_.cardWidthDip, minHeightDip_, maxHeightDip_, currentCardH_);
            if (nextPl.surfaceWidthPx > 0 && nextPl.surfaceHeightPx > 0) {
                placement_ = nextPl;
                currentCardH_ = std::min(currentCardH_, placement_.maxExpandHeightDip);
                animTargetH_ = std::min(animTargetH_, placement_.maxExpandHeightDip);
                maxScrollY_ = std::max(0.0f, totalContentH_ - currentCardH_);
                scrollY_ = std::min(scrollY_, maxScrollY_);
                targetScrollY_ = std::min(targetScrollY_, maxScrollY_);
                if (surf_.ensureBackBuffer(placement_.surfaceWidthPx, placement_.surfaceHeightPx, true)) {
                    vsyncPacer_.updateTargetMonitorAt({ placement_.cardLeftPx, placement_.cardTopPx });
                    renderFrame();
                }
            }
        }
    }
    notifyStateChanged(false);
}

void PopupWindow::finishAiPending(uint64_t requestId, bool hideIfBlank, const std::string& errorMessage) {
    if (!visible_ || requestId != activeRequestId_) return;
    if (visionFallbackPending_ && hideIfBlank && !hasAi_ && !pinned_) { hide(); return; }
    aiPending_ = false;
    aiErrorText_ = (!hasAi_ && !errorMessage.empty() && errorMessage != "Cancelled") ? errorMessage : "";
    layAiError_.Reset();

    if (!hasOfflineContent_ && !hasAi_) {
        rebuildEmptyHintLayout();
    } else if (hasOfflineContent_ && !hasAi_) {
        buildAiErrorLayout();
    }

    if (!hasAi_) reconcileHeightToContent(false);
    renderFrame();
}

void PopupWindow::setSpeaking(uint64_t gen, bool speaking) {
    const bool wasSentenceActive = speaker_.isSentenceActive();
    if (!speaker_.onTtsState(gen, speaking) || !visible_) return;
    if (wasSentenceActive != speaker_.isSentenceActive()) notifyStateChanged(false);
    if (speaker_.speaking) startAnimTimer();
    renderFrame();
}

std::string PopupWindow::activeSourceLang() const {
    if (hasAi_ && !ai_.sourceLang.empty()) return ai_.sourceLang;
    const std::string hw = displayedHeadword();
    const std::string& word = !hw.empty() ? hw : ocrHit_.word;
    const std::string& sent = !ai_.sentence.text.empty() ? ai_.sentence.text : ocrHit_.sentence;
    return inferContextualSourceLanguage(word, sent, dict_.phonetic, sourceLangs_);
}

uint64_t PopupWindow::dispatchSpeak(const std::string& text, const std::string& langHint) {
    lastSpokenTextForQa_ = text;
    lastSpokenLangForQa_ = langHint;
    return onSpeak_ ? onSpeak_(text, langHint) : 0ULL;
}

void PopupWindow::speakWord() {
    if (!visible_ || !onSpeak_) return;
    const bool wasSentenceActive = speaker_.isSentenceActive();
    std::string word = !dict_.headword.empty() ? dict_.headword
                     : (!dict_.queriedWord.empty() ? dict_.queriedWord : ocrHit_.word);
    const std::string lang = activeSourceLang();
    speaker_.clickWord(word, [this](const std::string& t, const std::string& l) { return dispatchSpeak(t, l); }, lang);
    if (wasSentenceActive != speaker_.isSentenceActive()) notifyStateChanged(false);
    renderFrame();
}

void PopupWindow::toggleSentenceSpeak() {
    if (!visible_ || ai_.sentence.text.empty()) return;
    const bool wasSentenceActive = speaker_.isSentenceActive();
    const std::string lang = activeSourceLang();
    speaker_.clickSentence(ai_.sentence.text,
        [this](const std::string& t, const std::string& l) { return dispatchSpeak(t, l); },
        [this]() { if (onStopSpeak_) onStopSpeak_(); },
        lang);
    if (wasSentenceActive != speaker_.isSentenceActive()) notifyStateChanged(false);
    renderFrame();
}

void PopupWindow::hide() {
    if (!visible_) return;
    lastSentenceAlignmentCount_ = sentenceBlock_.alignRanges.size();
    visible_ = false;
    pinned_ = false;
    hoverPin_ = false;
    aiPending_ = false;
    visionFallbackPending_ = false;
    paragraphMode_ = false;
    streamingHeightLerp_ = false;
    trackingMouseLeave_ = false;
    hasCursorClientPt_ = false;
    sentenceHover_ = {};
    speaker_.reset();
    stopAnimTimer();
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    releaseCachedLayoutsAndSurface();
    notifyStateChanged();
}

void PopupWindow::setPinned(bool pinned) {
    if (!visible_ || pinned_ == pinned) return;
    pinned_ = pinned;
    notifyStateChanged(false);
    renderFrame();
}

void PopupWindow::togglePin() {
    setPinned(!pinned_);
}

void PopupWindow::handleDisplayOrDpiChange() {
    hide();
    releaseCachedLayoutsAndSurface();
    surf_.releaseTargetOnly();
}

RectI PopupWindow::visibleCardScreenRect() const {
    if (!visible_) return {};
    int wPx = static_cast<int>(std::round(placement_.cardWidthDip * placement_.dpiScale));
    int hPx = static_cast<int>(std::round(currentCardH_ * placement_.dpiScale));
    int topPx = placement_.placedBelow ? placement_.cardTopPx : (placement_.anchorBottomPx - hPx);
    return { placement_.cardLeftPx, topPx, placement_.cardLeftPx + wPx, topPx + hPx };
}

float PopupWindow::cardTopLocalDip() const {
    return placement_.placedBelow
        ? placement_.shadowPadDip
        : (placement_.shadowPadDip + std::max(0.0f, placement_.maxExpandHeightDip - currentCardH_));
}

float PopupWindow::scrollConvergenceEpsDip() const {
    return 0.20f / std::max(1.0f, placement_.dpiScale);
}

bool PopupWindow::isActivelyScrolling() const {
    return std::fabs(targetScrollY_ - scrollY_) > scrollConvergenceEpsDip();
}

void PopupWindow::handleWheelDelta(int wheelDelta) {
    if (!visible_ || maxScrollY_ <= 0.5f || wheelDelta == 0) return;
    const float bodyViewH = std::max(21.0f, currentCardH_ - stickyHeaderH_);
    const float stepDip = platform::win32::querySystemWheelScrollDip(wheelDelta, 21.0f, bodyViewH);
    if (std::fabs(stepDip) < 0.01f) return;

    sentenceHover_ = {};
    hoveredToggleBlock_ = -1;
    hoverSentenceSpeaker_ = false;

    // Fine sub-detent streams (Precision Touchpad / high-res free-spin wheels) already carry OS finger
    // tracking & inertia, so track tightly; discrete notched wheel detents glide smoothly across VBlanks.
    scrollSmoothRate_ = (std::abs(wheelDelta) < (WHEEL_DELTA / 2)) ? 55.0f : 22.0f;
    targetScrollY_ = std::clamp(targetScrollY_ - stepDip, 0.0f, maxScrollY_);
    startAnimTimer();
}

std::string PopupWindow::displayedPhonetic() const {
    return formatPhoneticForDisplay(displayedHeadword(), dict_.phonetic);
}

void PopupWindow::finishAnimationsNow() {
    fadeAlpha_ = 1.0f;
    if (paragraphMode_ && paraDisplayedUtf8_.size() < paraReceivedUtf8_.size()) {
        paraDisplayedUtf8_ = paraReceivedUtf8_;
        updateParagraphBodyLayout();
        updateParagraphHeightTarget();
    }
    if (animatingHeight_ || streamingHeightLerp_) {
        currentCardH_ = animTargetH_;
        animatingHeight_ = false;
        streamingHeightLerp_ = false;
        notifyStateChanged();
    }
    aiRevealProgress_ = 1.0f;
    senseBlock_.snapReelScrollToTarget();
    scrollY_ = targetScrollY_;
    scrollCueAlpha_ = (maxScrollY_ > 1.0f && scrollY_ < maxScrollY_ - 4.0f) ? 1.0f : 0.0f;
    stopAnimTimer();
    renderFrame();
}

bool PopupWindow::saveCardSnapshotPng(const std::wstring& path, uint32_t backdropRgb) const {
    if (!visible_ || !surf_.backBuffer().valid()) return false;
    int cropTop = std::max(0, static_cast<int>(std::floor((cardTopLocalDip() - placement_.shadowPadDip) * placement_.dpiScale)));
    int cropH = static_cast<int>(std::ceil((currentCardH_ + placement_.shadowPadDip * 2.0f) * placement_.dpiScale));
    return ui::savePremulDibSnapshotPng(surf_.backBuffer(), path, backdropRgb, 1.0f, cropTop, cropH);
}

bool PopupWindow::setSentenceHoverAlignmentForQa(size_t alignIdx, ui::SentenceSide side) {
    if (!visible_ || !hasAi_ || !ai_.ok || sentenceBlock_.boxH <= 4.0f) return false;
    float rx = 0.0f, ry = 0.0f;
    if (!sentenceBlock_.getAlignmentCenterRel(alignIdx, side, rx, ry)) return false;
    auto hit = sentenceBlock_.hitTest(rx, ry);
    if (!hit.active() || hit.alignIdx != static_cast<int>(alignIdx)) return false;
    sentenceHover_ = hit;
    renderFrame();
    return true;
}

void PopupWindow::clearSentenceHoverForQa() {
    if (!sentenceHover_.active()) return;
    sentenceHover_ = {};
    if (visible_) renderFrame();
}

std::string PopupWindow::clickSentenceWordForQa(size_t alignIdx, ui::SentenceSide side) {
    if (!visible_ || !hasAi_ || !ai_.ok || sentenceBlock_.boxH <= 4.0f) return {};
    float rx = 0.0f, ry = 0.0f;
    if (!sentenceBlock_.getAlignmentCenterRel(alignIdx, side, rx, ry)) return {};
    auto hit = sentenceBlock_.hitTest(rx, ry);
    if (!hit.hasSpeakText()) return {};
    sentenceHover_ = hit;
    const std::string lang = (hit.side == ui::SentenceSide::Translation)
        ? normalizeLanguageHintTag(targetLang_)
        : activeSourceLang();
    if (onSpeak_) {
        speaker_.clickInlineWord(hit.speakText,
            [this](const std::string& t, const std::string& l) { return dispatchSpeak(t, l); }, lang);
    } else {
        lastSpokenTextForQa_ = hit.speakText;
        lastSpokenLangForQa_ = lang;
    }
    renderFrame();
    return hit.speakText;
}

void PopupWindow::startAnimTimer() {
    if (!animTimerRunning_ && hwnd_) {
        lastTick_ = std::chrono::steady_clock::now();
        if (vsyncReady_) {
            vsyncPacer_.setActive(true);
        } else {
            const UINT fbMs = static_cast<UINT>(std::max(1, 1000 / std::max(30, vsyncPacer_.refreshHz())));
            SetTimer(hwnd_, kAnimTimerId, fbMs, nullptr);
        }
        animTimerRunning_ = true;
    }
}

void PopupWindow::stopAnimTimer() {
    if (animTimerRunning_ && hwnd_) {
        if (vsyncReady_) {
            vsyncPacer_.setActive(false);
        } else {
            KillTimer(hwnd_, kAnimTimerId);
        }
        animTimerRunning_ = false;
    }
}

void PopupWindow::requestVsyncRepaint() {
    if (!visible_ || !hwnd_) return;
    if (animTimerRunning_) return;
    if (vsyncReady_) {
        vsyncPacer_.requestSingleFrame();
    } else {
        renderFrame();
    }
}

void PopupWindow::updateHoverStateAtClientPt(int clientX, int clientY, bool scheduleRepaint) {
    const float lx = static_cast<float>(clientX) / placement_.dpiScale - placement_.shadowPadDip;
    const float vy = static_cast<float>(clientY) / placement_.dpiScale - cardTopLocalDip();
    const bool inCard = (lx >= 0.0f && lx <= placement_.cardWidthDip && vy >= 0.0f && vy <= currentCardH_);
    const bool inHeader = inCard && (vy <= stickyHeaderH_);
    const bool inBody = inCard && (vy > stickyHeaderH_) && !isActivelyScrolling();
    const float ly = vy + scrollY_;
    const bool pn = inHeader && !pinBtn_.empty() && pinBtn_.contains(lx, vy);

    if (paragraphMode_) {
        const bool pc = inHeader && !pn && !paraCopyBtn_.empty() && paraCopyBtn_.contains(lx, vy);
        if (pc != hoverParaCopy_ || pn != hoverPin_) {
            hoverParaCopy_ = pc;
            hoverPin_ = pn;
            SetCursor(LoadCursorW(nullptr, (pc || pn) ? IDC_HAND : IDC_ARROW));
            if (scheduleRepaint) requestVsyncRepaint();
        }
        return;
    }

    const bool hw = inHeader && !pn && headwordRect_.contains(lx, vy);
    const bool lm = inHeader && !pn && !lemmaChipRect_.empty() && lemmaChipRect_.contains(lx, vy) && lemmaChipClickable_;
    const bool ws = inHeader && !pn && wordSpeakerBtn_.contains(lx, vy);
    const int nextTog = (inBody && hasOfflineContent_) ? senseBlock_.hitTestToggle(lx - 18.0f, ly) : -1;
    const bool ss = inBody && nextTog < 0 && !sentenceSpeakerBtn_.empty() && sentenceSpeakerBtn_.contains(lx, ly);
    ui::SentenceWordHover nextSentHover{};
    if (inBody && nextTog < 0 && !ss && hasAi_ && ai_.ok && sentenceBlock_.boxH > 4.0f) {
        nextSentHover = sentenceBlock_.hitTest(lx - 18.0f, ly - sentenceBoxY_);
    }
    if (pn != hoverPin_ || hw != hoverHeadword_ || lm != hoverLemma_ || ws != hoverWordSpeaker_ ||
        ss != hoverSentenceSpeaker_ || nextTog != hoveredToggleBlock_ || nextSentHover != sentenceHover_) {
        hoverPin_ = pn; hoverHeadword_ = hw; hoverLemma_ = lm; hoverWordSpeaker_ = ws; hoverSentenceSpeaker_ = ss;
        hoveredToggleBlock_ = nextTog;
        sentenceHover_ = std::move(nextSentHover);
        SetCursor(LoadCursorW(nullptr, (pn || hw || lm || ws || ss || nextTog >= 0 || sentenceHover_.active()) ? IDC_HAND : IDC_ARROW));
        if (scheduleRepaint) requestVsyncRepaint();
    }
}

void PopupWindow::tickAnimation() {
    auto now = std::chrono::steady_clock::now();
    float dt = std::max(0.0005f, std::min(0.05f, std::chrono::duration<float>(now - lastTick_).count()));
    lastTick_ = now;
    bool keepRunning = false;

    if (fadeAlpha_ < 1.0f) {
        fadeAlpha_ = std::min(1.0f, easeOutCubic(std::chrono::duration<float, std::milli>(now - showTime_).count() / 95.0f));
        if (fadeAlpha_ < 1.0f) keepRunning = true;
    }
    if (paragraphMode_ && paraDisplayedUtf8_.size() < paraReceivedUtf8_.size()) {
        advanceParagraphReveal(dt);
        if (paraDisplayedUtf8_.size() < paraReceivedUtf8_.size()) keepRunning = true;
    }
    if (streamingHeightLerp_) {
        if (std::fabs(animTargetH_ - currentCardH_) > 0.35f) {
            currentCardH_ += (animTargetH_ - currentCardH_) * (1.0f - std::exp(-16.0f * dt));
            keepRunning = true;
        } else {
            currentCardH_ = animTargetH_;
            streamingHeightLerp_ = false;
        }
        notifyStateChanged();
    } else if (animatingHeight_) {
        float t = std::min(1.0f, std::chrono::duration<float, std::milli>(now - heightAnimStart_).count() / kExpandDurationMs);
        currentCardH_ = (t >= 1.0f) ? animTargetH_ : (animStartH_ + (animTargetH_ - animStartH_) * easeOutCubic(t));
        if (t >= 1.0f) animatingHeight_ = false;
        else keepRunning = true;
        notifyStateChanged();
    }
    if (hasAi_ && aiRevealProgress_ < 1.0f) {
        aiRevealProgress_ = std::min(1.0f, std::chrono::duration<float, std::milli>(now - aiRevealStart_).count() / kAiRevealDurationMs);
        if (aiRevealProgress_ < 1.0f) keepRunning = true;
    }
    const float scrollEps = scrollConvergenceEpsDip();
    if (senseBlock_.advanceReelScroll(dt, scrollEps)) {
        keepRunning = true;
    }
    if (std::fabs(targetScrollY_ - scrollY_) > scrollEps) {
        scrollY_ += (targetScrollY_ - scrollY_) * (1.0f - std::exp(-scrollSmoothRate_ * dt));
        if (std::fabs(targetScrollY_ - scrollY_) > scrollEps) {
            keepRunning = true;
        } else {
            scrollY_ = targetScrollY_;
            if (trackingMouseLeave_ && hasCursorClientPt_) {
                updateHoverStateAtClientPt(lastCursorClientPt_.x, lastCursorClientPt_.y, false);
            }
        }
    } else {
        scrollY_ = targetScrollY_;
    }

    float desiredCue = (maxScrollY_ > 1.0f && scrollY_ < maxScrollY_ - 4.0f) ? 1.0f : 0.0f;
    if (std::fabs(desiredCue - scrollCueAlpha_) > 0.02f) {
        scrollCueAlpha_ += (desiredCue - scrollCueAlpha_) * std::min(1.0f, dt * 10.0f);
        keepRunning = true;
    } else {
        scrollCueAlpha_ = desiredCue;
    }

    if (aiPending_) { shimmerPhase_ = std::fmod(shimmerPhase_ + dt * 1.35f, 1.0f); keepRunning = true; }
    if (speaker_.speaking) { speakPulse_ = std::fmod(speakPulse_ + dt * 2.5f, 1.0f); keepRunning = true; }
    if (copiedToastActive_) {
        if (std::chrono::duration<float, std::milli>(now - copiedToastStart_).count() > 900.0f) copiedToastActive_ = false;
        else keepRunning = true;
    }

    renderFrame();
    if (!keepRunning) stopAnimTimer();
}

LRESULT PopupWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_WINDOWPOSCHANGED: {
            const LRESULT res = DefWindowProcW(hwnd_, msg, wParam, lParam);
            if (visible_ && vsyncReady_ && lParam) {
                const auto* wp = reinterpret_cast<const WINDOWPOS*>(lParam);
                if ((wp->flags & SWP_NOMOVE) == 0) vsyncPacer_.updateTargetMonitor(hwnd_);
            }
            return res;
        }
        case WM_SETTINGCHANGE:
            if (wParam == SPI_SETHIGHCONTRAST) {
                HIGHCONTRASTW hc{ sizeof(hc) };
                highContrast_ = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
                                ((hc.dwFlags & HCF_HIGHCONTRASTON) != 0);
                if (visible_) requestVsyncRepaint();
            }
            break;
        case WM_APP_POPUP_VSYNC: {
            platform::win32::VsyncFramePacer::ScopedTickAck ack(vsyncPacer_);
            if (visible_) {
                if (animTimerRunning_) tickAnimation();
                else renderFrame();
            }
            return 0;
        }
        case WM_TIMER:
            if (wParam == kAnimTimerId) { tickAnimation(); return 0; }
            break;
        case WM_MOUSEWHEEL:
            handleWheelDelta(GET_WHEEL_DELTA_WPARAM(wParam));
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, anyHoverActive() ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE: {
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            lastCursorClientPt_ = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            hasCursorClientPt_ = true;
            updateHoverStateAtClientPt(lastCursorClientPt_.x, lastCursorClientPt_.y, true);
            return 0;
        }
        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            hasCursorClientPt_ = false;
            if (anyHoverActive()) {
                hoverHeadword_ = hoverLemma_ = hoverWordSpeaker_ = hoverSentenceSpeaker_ = hoverParaCopy_ = hoverPin_ = false;
                hoveredToggleBlock_ = -1;
                sentenceHover_ = {};
                requestVsyncRepaint();
            }
            return 0;
        case WM_LBUTTONUP: {
            float lx = static_cast<float>(GET_X_LPARAM(lParam)) / placement_.dpiScale - placement_.shadowPadDip;
            float vy = static_cast<float>(GET_Y_LPARAM(lParam)) / placement_.dpiScale - cardTopLocalDip();
            if (lx < 0.0f || lx > placement_.cardWidthDip || vy < 0.0f || vy > currentCardH_) return 0;
            bool inHeader = (vy <= stickyHeaderH_);
            float ly = vy + scrollY_;
            if (inHeader && !pinBtn_.empty() && pinBtn_.contains(lx, vy)) {
                togglePin();
                return 0;
            }
            if (paragraphMode_) {
                if (inHeader && !paraCopyBtn_.empty() && paraCopyBtn_.contains(lx, vy) && !paraReceivedUtf8_.empty()) {
                    ui::copyUtf8ToClipboard(hwnd_, trimAscii(paraReceivedUtf8_));
                    triggerCopiedToast();
                }
                return 0;
            }
            if (inHeader) {
                if (wordSpeakerBtn_.contains(lx, vy) && onSpeak_) speakWord();
                else if (!lemmaChipRect_.empty() && lemmaChipRect_.contains(lx, vy) && lemmaChipClickable_) toggleLemmaView();
                else if (headwordRect_.contains(lx, vy)) {
                    ui::copyUtf8ToClipboard(hwnd_, displayedHeadword());
                    triggerCopiedToast();
                }
                return 0;
            }
            if (hasOfflineContent_) {
                int togIdx = senseBlock_.hitTestToggle(lx - 18.0f, ly);
                if (togIdx >= 0) {
                    toggleDictBlockExpand(static_cast<size_t>(togIdx));
                    return 0;
                }
            }
            if (!sentenceSpeakerBtn_.empty() && sentenceSpeakerBtn_.contains(lx, ly) && (onSpeak_ || onStopSpeak_)) toggleSentenceSpeak();
            else if (hasAi_ && ai_.ok && sentenceBlock_.boxH > 4.0f && onSpeak_) {
                auto hit = sentenceBlock_.hitTest(lx - 18.0f, ly - sentenceBoxY_);
                if (hit.hasSpeakText()) {
                    const bool wasSentenceActive = speaker_.isSentenceActive();
                    const std::string lang = (hit.side == ui::SentenceSide::Translation)
                        ? normalizeLanguageHintTag(targetLang_)
                        : activeSourceLang();
                    speaker_.clickInlineWord(hit.speakText,
                        [this](const std::string& t, const std::string& l) { return dispatchSpeak(t, l); }, lang);
                    if (wasSentenceActive != speaker_.isSentenceActive()) notifyStateChanged(false);
                    renderFrame();
                }
            }
            return 0;
        }
        default: break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
