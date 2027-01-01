#include "app/lookup_orchestrator.h"
#include "app/hover_lookup_pipeline.h"
#include "ai/ai_client.h"
#include "common/cancel_signal.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/display.h"
#include "platform/platform.h"

#include <algorithm>
#include <vector>

namespace hoverdict {

namespace {

void populateAiWordHighlightUpdate(AiPayload& aip,
                                   const CapturedImage& img,
                                   const RectI& wordRect,
                                   const std::vector<RectI>& extraWordRects) {
    if (wordRect.empty()) return;
    aip.hasWordHighlightUpdate = true;
    aip.wordRect = wordRect;
    aip.extraWordRects = extraWordRects;
    aip.dpi = img.dpi;
    aip.monitorRect = img.monitorRect;
    aip.wordBackdrop = analyzeWordBackdrop(img, wordRect);
    aip.wordSignature = extractWordContentSignature(img, wordRect);
    aip.wordAnchor = platform::captureWordHighlightAnchor(img, wordRect);
}

} // namespace

void LookupOrchestrator::start() {
    worker_.start([this](LookupJob& job, const std::atomic<bool>&) {
        if (job.cancelFlag && job.cancelFlag->load(std::memory_order_acquire)) return;
        if (job.isParagraphRegion) executeParagraphJob(job);
        else executeLookupJob(job);
    }, /*comMta=*/true, /*lazy=*/true, /*idleTimeoutMs=*/30000);
}

void LookupOrchestrator::stop() {
    setCaptionHoverFrozen(false);
    cancelActive();
    worker_.stop();
}

void LookupOrchestrator::cancelActive() {
    std::shared_ptr<std::atomic<bool>> flag;
    std::shared_ptr<AiGate> gate;
    {
        std::lock_guard<std::mutex> lock(cancelMu_);
        flag = activeCancel_;
        gate = activeAiGate_;
    }
    if (flag) signalCancel(*flag);
    if (gate) gate->cancel();
}

void LookupOrchestrator::releaseActiveAiGate() {
    std::shared_ptr<AiGate> gate;
    {
        std::lock_guard<std::mutex> lock(cancelMu_);
        gate = activeAiGate_;
    }
    if (gate) gate->release();
}

void LookupOrchestrator::setCaptionHoverFrozen(bool frozen) {
    if (captionHoverFrozen_ == frozen) return;
    captionHoverFrozen_ = frozen;
    if (deps_.onCaptionHoverFreeze) deps_.onCaptionHoverFreeze(frozen);
}

void LookupOrchestrator::resetPrefetchState(bool armed) {
    prefetchReqId_ = 0;
    prefetchMissed_ = false;
    prefetchCaptureFailed_ = false;
    uiArmed_ = armed;
    bufferedOffline_.reset();
    bufferedAi_.reset();
    bufferedAiDone_ = false;
    bufferedAiDoneHideIfBlank_ = false;
    bufferedAiDoneError_.clear();
}

uint64_t LookupOrchestrator::submitJob(bool isParagraphRegion, int cursorX, int cursorY,
                                       const RectI& regionRect, bool deferCloudAi) {
    uint64_t reqId = ++currentReqId_;
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    const AiProvider prov = deps_.cfg->ai.effectiveProvider();
    // Gate all LLM/VLM inference behind the hold threshold during speculative key-press prefetch so
    // short modifier taps (< holdMs, e.g. Ctrl+Shift IME switch) still prefetch capture+OCR+dict+JPEG
    // for 0ms popup latency without burning GPU/CPU/API calls before hold confirmation.
    const bool useAiGate = !isParagraphRegion && deferCloudAi && (prov != AiProvider::Off);
    auto aiGate = useAiGate ? std::make_shared<AiGate>() : nullptr;
    std::shared_ptr<std::atomic<bool>> prevCancel;
    std::shared_ptr<AiGate> prevGate;
    {
        std::lock_guard<std::mutex> lock(cancelMu_);
        prevCancel = std::move(activeCancel_);
        prevGate = std::move(activeAiGate_);
        activeCancel_ = cancelFlag;
        activeAiGate_ = aiGate;
    }
    if (prevCancel) signalCancel(*prevCancel);
    if (prevGate) prevGate->cancel();
    bool hasDirectHit = false;
    OcrHit directHit;
    if (!isParagraphRegion && deps_.resolveDirectHit) {
        hasDirectHit = deps_.resolveDirectHit(cursorX, cursorY, directHit) && directHit.found;
    }
    setCaptionHoverFrozen(hasDirectHit);

    worker_.submit(LookupJob{ reqId, isParagraphRegion, cursorX, cursorY, regionRect,
                              *deps_.cfg, std::move(cancelFlag), std::move(aiGate),
                              hasDirectHit, std::move(directHit) });
    return reqId;
}

void LookupOrchestrator::startParagraphTranslate(const RectI& regionRect) {
    if (regionRect.empty()) return;
    logInfo("Paragraph region translate triggered: (" + std::to_string(regionRect.left) + "," +
            std::to_string(regionRect.top) + ")-(" + std::to_string(regionRect.right) + "," +
            std::to_string(regionRect.bottom) + ")");
    deps_.wordHighlight->hideImmediate();
    deps_.popup->hide();
    resetPrefetchState(true);
    submitJob(true, 0, 0, regionRect, false);
}

void LookupOrchestrator::beginPrefetchAt(int cursorX, int cursorY) {
    logInfo("Background prefetch started on key press at (" + std::to_string(cursorX) + ", " + std::to_string(cursorY) + ")");
    resetPrefetchState(false);
    prefetchStartTime_ = std::chrono::steady_clock::now();
    prefetchCursorX_ = cursorX;
    prefetchCursorY_ = cursorY;
    prefetchReqId_ = submitJob(false, cursorX, cursorY, RectI{}, /*deferCloudAi=*/true);
}

void LookupOrchestrator::cancelPrefetch() {
    if (prefetchReqId_ == 0 && uiArmed_) return;
    logInfo("Prefetch cancelled before hold threshold");
    uint64_t cancelledReq = prefetchReqId_;
    ++currentReqId_;
    cancelActive();
    deps_.wordHighlight->cancelUnarmed(cancelledReq);
    setCaptionHoverFrozen(false);
    resetPrefetchState(false);
}

void LookupOrchestrator::onHoldTriggeredAt(int cursorX, int cursorY) {
    if (prefetchReqId_ != 0 && prefetchReqId_ == currentReqId_.load()) {
        const int dx = cursorX - prefetchCursorX_;
        const int dy = cursorY - prefetchCursorY_;
        const int distSq = dx * dx + dy * dy;

        bool valid = !prefetchCaptureFailed_;
        if (valid && prefetchMissed_ && distSq >= 9) valid = false;
        else if (valid && bufferedOffline_) {
            if (distSq > 16 * 16 && !bufferedOffline_->ocrHit.wordRect.contains(cursorX, cursorY, 10, 10)) {
                valid = false;
            }
        } else if (valid && !prefetchMissed_ && distSq > 16 * 16) {
            valid = false;
        }

        if (valid) {
            uint64_t reqId = prefetchReqId_;
            prefetchReqId_ = 0;
            uiArmed_ = true;
            // Release hold-gated Cloud API call now that user confirmed the lookup hold.
            releaseActiveAiGate();
            if (bufferedOffline_) {
                logInfo("Hold threshold reached -> instant popup from prefetched result (0ms UI delay)");
                auto off = std::move(bufferedOffline_);
                auto ai = (bufferedAi_ && bufferedAi_->requestId == reqId) ? std::move(bufferedAi_) : nullptr;
                if (ai && ai->hasCorrectedDict) {
                    off->entry = ai->correctedDict;
                    if (!ai->result.word.empty()) off->ocrHit.word = ai->result.word;
                    off->isVisionFallbackPending = false;
                    ai->hasCorrectedDict = false;
                    // presentOfflinePayload(*off) will already speak the folded corrected headword once
                    // when autoReadOnHover is enabled; clear headwordReplaced to prevent duplicate TTS.
                    ai->headwordReplaced = false;
                }
                if (ai && !ai->result.isPartial) {
                    off->aiPending = false;
                }
                if (ai && ai->hasWordHighlightUpdate && !ai->wordRect.empty()) {
                    off->ocrHit.wordRect = ai->wordRect;
                    off->ocrHit.extraWordRects = ai->extraWordRects;
                    off->wordBackdrop = ai->wordBackdrop;
                    off->wordSignature = ai->wordSignature;
                    off->wordAnchor = ai->wordAnchor;
                    ai->hasWordHighlightUpdate = false;
                }
                if (!(off->isVisionFallbackPending && !ai && bufferedAiDone_ && bufferedAiDoneHideIfBlank_)) {
                    presentOfflinePayload(*off);
                    if (ai) applyAiPayload(*ai);
                    if (bufferedAiDone_ && (!ai || ai->result.isPartial)) {
                        deps_.popup->finishAiPending(reqId, bufferedAiDoneHideIfBlank_, bufferedAiDoneError_);
                    }
                }
                bufferedAiDone_ = false;
                bufferedAiDoneHideIfBlank_ = false;
                bufferedAiDoneError_.clear();
            } else if (!prefetchMissed_) {
                logInfo("Hold threshold reached -> awaiting in-flight prefetch result");
            }
            return;
        }
        logInfo("Hold threshold reached -> prefetch stale/missed after cursor move; restarting lookup at (" +
                std::to_string(cursorX) + ", " + std::to_string(cursorY) + ")");
    }

    logInfo("Hover trigger at (" + std::to_string(cursorX) + ", " + std::to_string(cursorY) + ")");
    deps_.wordHighlight->cancelUnarmed(0);
    resetPrefetchState(true);
    submitJob(false, cursorX, cursorY, RectI{}, /*deferCloudAi=*/false);
}

void LookupOrchestrator::onPopupDismissed(bool isEscape) {
    if (deps_.popup->isPinned()) return;
    // If a brand-new unarmed key-press prefetch is already in flight, do not tear down its
    // unarmed highlight or cancel its worker when the previous popup auto-hides on mouse-leave.
    const bool hasInFlightUnarmedPrefetch = (!uiArmed_ && prefetchReqId_ != 0);
    if (!hasInFlightUnarmedPrefetch) {
        deps_.wordHighlight->onPopupDismissed(isEscape);
        ++currentReqId_;
        cancelActive();
        setCaptionHoverFrozen(false);
        resetPrefetchState(false);
    }
    deps_.popup->hide();
}

void LookupOrchestrator::notifyPopupHidden() {
    const bool hasInFlightUnarmedPrefetch = (!uiArmed_ && prefetchReqId_ != 0);
    if (hasInFlightUnarmedPrefetch) return;
    setCaptionHoverFrozen(false);
    if (uiArmed_) {
        deps_.wordHighlight->onPopupDismissed(false);
        ++currentReqId_;
        cancelActive();
        resetPrefetchState(false);
    }
}

void LookupOrchestrator::handleOfflineReady(std::unique_ptr<OfflinePayload> off) {
    if (!off || off->requestId != currentReqId_.load()) return;
    if (uiArmed_) {
        presentOfflinePayload(*off);
        return;
    }
    if (deps_.cfg->highlightPickedWord && !off->isVisionFallbackPending && !off->ocrHit.wordRect.empty()) {
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - prefetchStartTime_).count();
        deps_.wordHighlight->showWord(
            off->requestId, off->ocrHit.wordRect, off->capInfo.dpi, off->capInfo.monitorRect,
            off->wordBackdrop, off->wordSignature, off->wordAnchor,
            computeHighlightFadeInMs(deps_.cfg->holdMs, elapsedMs, true), false,
            off->ocrHit.extraWordRects);
    }
    bufferedOffline_ = std::move(off);
}

void LookupOrchestrator::handleLookupMissed(uint64_t reqId, bool captureFailed) {
    if (reqId == currentReqId_.load() && !uiArmed_) {
        prefetchMissed_ = true;
        prefetchCaptureFailed_ = captureFailed;
    }
}

void LookupOrchestrator::handleAiResult(std::unique_ptr<AiPayload> ai) {
    if (!ai || ai->requestId != currentReqId_.load()) return;
    if (uiArmed_) applyAiPayload(*ai);
    else bufferedAi_ = std::move(ai);
}

void LookupOrchestrator::handleAiAlignments(uint64_t reqId, std::vector<WordAlignment> alignments) {
    if (reqId != currentReqId_.load() || alignments.empty()) return;
    if (uiArmed_) {
        deps_.popup->updateAiAlignments(reqId, alignments);
        if (deps_.onHistoryAlignments) {
            deps_.onHistoryAlignments(reqId, alignments);
        }
    } else if (bufferedAi_ && bufferedAi_->requestId == reqId) {
        bufferedAi_->result.alignments = std::move(alignments);
    }
}

void LookupOrchestrator::handleAiDone(uint64_t reqId, bool hideIfBlank, const std::string& errorMessage) {
    if (reqId != currentReqId_.load()) return;
    if (uiArmed_) {
        deps_.popup->finishAiPending(reqId, hideIfBlank, errorMessage);
    } else {
        bufferedAiDone_ = true;
        bufferedAiDoneHideIfBlank_ = hideIfBlank;
        bufferedAiDoneError_ = errorMessage;
    }
}

void LookupOrchestrator::handleParagraphStarted(std::unique_ptr<ParagraphStartPayload> payload) {
    if (!payload || payload->requestId != currentReqId_.load()) return;
    deps_.wordHighlight->hideImmediate();
    deps_.popup->showParagraphPending(payload->requestId, payload->regionRect, payload->capInfo,
                                      *deps_.cfg, payload->providerLabel);
}

void LookupOrchestrator::handleParagraphChunk(uint64_t reqId, const std::string& deltaUtf8) {
    if (reqId != currentReqId_.load() || deltaUtf8.empty()) return;
    deps_.popup->appendParagraphStreamChunk(reqId, deltaUtf8);
}

void LookupOrchestrator::handleParagraphDone(uint64_t reqId, bool ok,
                                             const std::string& providerLabel,
                                             const std::string& errorMessage) {
    if (reqId != currentReqId_.load()) return;
    deps_.popup->finishParagraphStream(reqId, ok, providerLabel, errorMessage);
}

void LookupOrchestrator::presentOfflinePayload(const OfflinePayload& p) {
    const AppConfig& cfg = *deps_.cfg;
    if (p.isVisionFallbackPending) {
        deps_.wordHighlight->hideImmediate();
        deps_.popup->showVisionFallbackPending(p.requestId, p.capInfo, cfg);
        return;
    }
    if (cfg.highlightPickedWord && !p.ocrHit.wordRect.empty()) {
        if (!deps_.wordHighlight->promoteOrAcknowledgeArmed(p.requestId)) {
            deps_.wordHighlight->showWord(
                p.requestId, p.ocrHit.wordRect, p.capInfo.dpi, p.capInfo.monitorRect,
                p.wordBackdrop, p.wordSignature, p.wordAnchor,
                computeHighlightFadeInMs(cfg.holdMs, 0.0f, false), true,
                p.ocrHit.extraWordRects);
        }
    } else if (!cfg.highlightPickedWord) {
        deps_.wordHighlight->hideImmediate();
    }
    deps_.popup->showOffline(p.requestId, p.entry, p.ocrHit, p.capInfo, cfg, p.aiPending);
    if (deps_.onHistoryOffline) {
        deps_.onHistoryOffline(p.requestId, p.ocrHit, p.entry);
    }
    if (cfg.autoReadOnHover) deps_.popup->speakWord();
}

void LookupOrchestrator::applyAiPayload(const AiPayload& p) {
    if (p.hasWordHighlightUpdate && !p.wordRect.empty()) {
        deps_.popup->updateAnchorWordRect(p.requestId, p.wordRect);
        if (deps_.cfg->highlightPickedWord) {
            deps_.wordHighlight->showWord(
                p.requestId, p.wordRect, p.dpi, p.monitorRect,
                p.wordBackdrop, p.wordSignature, p.wordAnchor,
                computeHighlightFadeInMs(deps_.cfg->holdMs, 0.0f, false), true,
                p.extraWordRects);
        }
    }
    deps_.popup->applyAiResult(p.requestId, p.result, p.hasCorrectedDict ? &p.correctedDict : nullptr);
    if (!p.result.isPartial && deps_.onHistoryAi) {
        deps_.onHistoryAi(p.requestId, p.result, p.hasCorrectedDict ? &p.correctedDict : nullptr);
    }
    if (!p.result.isPartial && p.headwordReplaced && deps_.cfg->autoReadOnHover) deps_.popup->speakWord();
}

void LookupOrchestrator::executeLookupJob(const LookupJob& job) {
    const auto& cancelFlag = job.cancelFlag;
    const auto& cfgSnap = job.cfgSnap;
    const uint64_t reqId = job.reqId;

    auto postMissed = [&](bool capFailed) {
        if (!cancelFlag->load(std::memory_order_acquire)) {
            UiEvent ev;
            ev.kind = UiEvent::Kind::LookupMissed;
            ev.requestId = reqId;
            ev.flag = capFailed;
            deps_.postUiEvent(std::move(ev));
        }
    };
    auto postAiDone = [&](bool hideIfBlank, const std::string& errorMessage = "") {
        if (!cancelFlag->load(std::memory_order_acquire)) {
            UiEvent ev;
            ev.kind = UiEvent::Kind::AiDone;
            ev.requestId = reqId;
            ev.flag = hideIfBlank;
            ev.text = errorMessage;
            deps_.postUiEvent(std::move(ev));
        }
    };

    const auto tJob0 = std::chrono::steady_clock::now();
    OcrPickupOptions ocrOpts{ cfgSnap.sourceLanguages, cancelFlag.get() };
    auto isKnownWord = [this](const std::string& w) {
        return deps_.dictMgr->containsWord(w);
    };
    CapturedImage img;
    if (job.hasDirectHit) {
        // Direct in-memory hit on HoverDict's Live Caption overlay: zero DXGI/BitBlt screen capture,
        // zero ScreenCapture::mu_ contention with background context sensing, and works without Screen Recording permission.
        auto disp = platform::getDisplayInfoAtPoint({ job.cursorX, job.cursorY });
        img.cursorX = job.cursorX;
        img.cursorY = job.cursorY;
        img.dpi = disp.dpi > 0 ? disp.dpi : 96u;
        img.monitorRect = disp.monitorRect;
        img.workRect = disp.workRect;
        img.context.surfaceKind = "caption_overlay";
    } else {
        deps_.ocr->beginDirectPickupAtCursor(job.cursorX, job.cursorY, isKnownWord, ocrOpts);
        if (!deps_.capture->captureAroundCursor(job.cursorX, job.cursorY, img)) {
            logWarn("ScreenCapture failed at (" + std::to_string(job.cursorX) + ", " + std::to_string(job.cursorY) + ")");
            postMissed(true);
            return;
        }
    }
    if (cancelFlag->load(std::memory_order_acquire)) return;
    const auto tCapDone = std::chrono::steady_clock::now();

    OcrHit hit;
    if (job.hasDirectHit) {
        hit = job.directHit;
    } else {
        hit = deps_.ocr->recognizeAtCursor(img, isKnownWord, ocrOpts);
    }
    if (cancelFlag->load(std::memory_order_acquire)) return;
    const auto tOcrDone = std::chrono::steady_clock::now();

    const bool aiEnabled = isAiEffectivelyConfigured(cfgSnap);
    if (hit.found) {
        std::string sn = (hit.hasSentenceContext && !hit.sentence.empty()) ? truncateUtf8Bytes(hit.sentence, 160) : std::string{};
        for (char& ch : sn) if (ch == '\r' || ch == '\n') ch = ' ';
        logInfo("OCR hit '" + hit.word + "' in " + std::to_string(static_cast<int>(hit.elapsedMs)) + "ms" +
                (hit.fromDirectText ? " [direct-text]" : "") +
                (hit.hasSentenceContext ? (hasSuspiciousOcrSentenceBoundary(hit) ? " [sentence:vision-repair]" : " [sentence]") : " [ui/standalone]") +
                (!img.context.windowTitle.empty() ? (" | win=\"" + img.context.windowTitle + "\"") : "") +
                (!img.context.processName.empty() ? (" (" + img.context.processName + ")") : "") +
                (!sn.empty() ? (" | sent=\"" + sn + "\"") : ""));
    }

    std::shared_ptr<void> localAiGuard;
    bool stage1Published = false;
    const bool hadOcrHit = hit.found;

    HoverLookupEnv env{ deps_.dictMgr, deps_.cjkGlyphMatcher, deps_.ocr };
    HoverLookupHooks hooks;
    hooks.onOfflineReady = [&](const DictEntry& offlineEntry, const OcrHit& refinedHit, bool isVisionFallbackPending) {
        if (cancelFlag->load(std::memory_order_acquire)) return;
        auto off = std::make_unique<OfflinePayload>();
        off->requestId = reqId;
        off->capInfo = img.cloneMetadata();
        off->aiPending = aiEnabled;
        off->isVisionFallbackPending = isVisionFallbackPending;
        if (!isVisionFallbackPending) {
            const auto tDictDone = std::chrono::steady_clock::now();
            logInfo("Offline ready '" + refinedHit.word + "' [phases: cap=" +
                    std::to_string(static_cast<int>(std::chrono::duration<double, std::milli>(tCapDone - tJob0).count())) + "ms ocr=" +
                    std::to_string(static_cast<int>(std::chrono::duration<double, std::milli>(tOcrDone - tCapDone).count())) + "ms dict=" +
                    std::to_string(static_cast<int>(std::chrono::duration<double, std::milli>(tDictDone - tOcrDone).count())) + "ms]");
            off->entry = offlineEntry;
            off->ocrHit = refinedHit;
            off->ocrHit.lineWords.clear();
            off->ocrHit.prevLineWords.clear();
            off->ocrHit.nextLineWords.clear();
            off->ocrHit.hoveredLine.clear();
            off->ocrHit.spatialLinesContext.clear();
            if (!refinedHit.wordRect.empty()) {
                if (job.hasDirectHit) {
                    const bool lightCard = !cfgSnap.captionTransparent &&
                        (cfgSnap.theme == "light" || (cfgSnap.theme != "dark" && !platform::isSystemDarkMode()));
                    off->wordBackdrop.isDarkBackdrop = !lightCard;
                    off->wordBackdrop.luminance = lightCard ? 0.94f : (28.0f / 255.0f);
                    off->wordBackdrop.bgR = lightCard ? 242 : 24;
                    off->wordBackdrop.bgG = lightCard ? 244 : 28;
                    off->wordBackdrop.bgB = lightCard ? 248 : 38;
                    off->wordAnchor.enableContentWatch = false;
                } else {
                    off->wordBackdrop = analyzeWordBackdrop(img, refinedHit.wordRect);
                    off->wordSignature = extractWordContentSignature(img, refinedHit.wordRect);
                    off->wordAnchor = platform::captureWordHighlightAnchor(img, refinedHit.wordRect);
                }
            }
        }
        UiEvent ev;
        ev.kind = UiEvent::Kind::OfflineReady;
        ev.offline = std::move(off);
        deps_.postUiEvent(std::move(ev));
    };
    hooks.onBeforeAi = [&](std::string& outError) -> bool {
        if (job.aiGate && !job.aiGate->waitUntilReleasedOrCancelled(*cancelFlag)) {
            return false;
        }
        if (deps_.prepareLocalAi &&
            !deps_.prepareLocalAi(cfgSnap, cancelFlag.get(), localAiGuard, outError)) {
            return false;
        }
        return true;
    };
    hooks.onPartialAi = [&](AiExplainResult partial, const DictEntry* partialCorrectedDict, bool headwordReplaced) {
        if (cancelFlag->load(std::memory_order_acquire)) return;
        auto aip = std::make_unique<AiPayload>();
        aip->requestId = reqId;
        if (partialCorrectedDict) {
            aip->hasCorrectedDict = true;
            aip->headwordReplaced = headwordReplaced;
            aip->correctedDict = *partialCorrectedDict;
        }
        aip->result = std::move(partial);
        UiEvent ev;
        ev.kind = UiEvent::Kind::AiResult;
        ev.ai = std::move(aip);
        deps_.postUiEvent(std::move(ev));
    };
    hooks.onStage1Ready = [&](const AiExplainResult& ai, const DictEntry* correctedDict,
                              bool headwordReplaced, const RectI& refinedWordRect,
                              const std::vector<RectI>& refinedExtraWordRects) {
        if (cancelFlag->load(std::memory_order_acquire)) return;
        stage1Published = true;
        auto aip = std::make_unique<AiPayload>();
        aip->requestId = reqId;
        aip->result = ai;
        if (correctedDict) {
            aip->hasCorrectedDict = true;
            aip->headwordReplaced = headwordReplaced;
            aip->correctedDict = *correctedDict;
        }
        if (!refinedWordRect.empty()) {
            populateAiWordHighlightUpdate(*aip, img, refinedWordRect, refinedExtraWordRects);
        }
        UiEvent ev;
        ev.kind = UiEvent::Kind::AiResult;
        ev.ai = std::move(aip);
        deps_.postUiEvent(std::move(ev));
    };
    hooks.onAlignmentsReady = [&](const std::vector<WordAlignment>& alignments) {
        if (cancelFlag->load(std::memory_order_acquire) || alignments.empty()) return;
        UiEvent aev;
        aev.kind = UiEvent::Kind::AiAlignments;
        aev.requestId = reqId;
        aev.alignments = alignments;
        deps_.postUiEvent(std::move(aev));
    };

    HoverLookupOutcome outcome = runHoverLookupPipeline(
        env, cfgSnap, img, std::move(hit), job.hasDirectHit, aiEnabled, cancelFlag.get(), &hooks);

    if (cancelFlag->load(std::memory_order_acquire)) return;
    if (outcome.visionFallbackMissed) {
        postMissed(false);
        return;
    }
    if (outcome.aiAborted) {
        if (!outcome.aiAbortError.empty()) postAiDone(false, outcome.aiAbortError);
        return;
    }
    if (outcome.aiAttempted && !stage1Published) {
        if (!hadOcrHit) {
            postAiDone(outcome.ai.ok, outcome.ai.ok ? "" : outcome.ai.errorMessage);
        } else {
            postAiDone(false, outcome.ai.errorMessage);
        }
    }
}

void LookupOrchestrator::executeParagraphJob(const LookupJob& job) {
    const auto& cancelFlag = job.cancelFlag;
    const auto& cfgSnap = job.cfgSnap;
    const uint64_t reqId = job.reqId;

    auto postDone = [&](bool ok, const std::string& providerLabel, const std::string& errMsg = "") {
        if (!cancelFlag->load(std::memory_order_acquire)) {
            UiEvent ev;
            ev.kind = UiEvent::Kind::ParagraphDone;
            ev.requestId = reqId;
            ev.flag = ok;
            ev.text = errMsg;
            ev.extraText = providerLabel;
            deps_.postUiEvent(std::move(ev));
        }
    };

    CapturedImage img;
    if (!deps_.capture->captureRegion(job.regionRect, img)) {
        logWarn("ScreenCapture::captureRegion failed");
        return;
    }
    if (cancelFlag->load(std::memory_order_acquire)) return;

    const UiLang uiLang = resolveUiLanguage(cfgSnap.uiLanguage);
    const AiProvider prov = cfgSnap.ai.effectiveProvider();
    const bool aiConfigured = isAiEffectivelyConfigured(cfgSnap);
    const bool isCloud = (prov == AiProvider::CloudApi);
    const bool isSplit = cfgSnap.ai.effectiveIsSplit();

    const std::string initialProviderLabel = aiConfigured
        ? AiClient::describeParagraphProvider(cfgSnap, isSplit)
        : std::string(trUtf8(uiLang, StrId::PopupParagraphOcrLabel));

    // Pop up the side-by-side translation / OCR card immediately after capturing the clean region
    // BEFORE running any Vision capability HTTP probe or OCR pass!
    {
        auto startPayload = std::make_unique<ParagraphStartPayload>();
        startPayload->requestId = reqId;
        startPayload->regionRect = job.regionRect;
        startPayload->capInfo = img.cloneMetadata();
        startPayload->providerLabel = initialProviderLabel;
        UiEvent ev;
        ev.kind = UiEvent::Kind::ParagraphStarted;
        ev.requestId = reqId;
        ev.paragraph = std::move(startPayload);
        deps_.postUiEvent(std::move(ev));
    }

    if (!aiConfigured) {
        // Offline / pre-AI experience: extract clean local OCR text immediately with one-click Copy.
        std::string ocrText = deps_.ocr->recognizeRegionText(img, OcrPickupOptions{ cfgSnap.sourceLanguages, cancelFlag.get() });
        if (cancelFlag->load(std::memory_order_acquire)) return;
        if (!ocrText.empty()) {
            UiEvent chunkEv;
            chunkEv.kind = UiEvent::Kind::ParagraphChunk;
            chunkEv.requestId = reqId;
            chunkEv.text = ocrText;
            deps_.postUiEvent(std::move(chunkEv));
            postDone(true, initialProviderLabel, trUtf8(uiLang, StrId::PopupParagraphOcrOnlyHint));
        } else {
            postDone(false, initialProviderLabel, trUtf8(uiLang, StrId::PopupParagraphEmpty));
        }
        return;
    }

    const bool visionCapable = probeHoverVisionCapability(cfgSnap, aiConfigured, cancelFlag.get());
    if (cancelFlag->load(std::memory_order_acquire)) return;

    // Run fast local OCR only when Vision is unavailable or Split Mode can route to a fast text/MT model.
    std::string ocrText;
    if (!visionCapable || isSplit) {
        ocrText = deps_.ocr->recognizeRegionText(img, OcrPickupOptions{ cfgSnap.sourceLanguages, cancelFlag.get() });
        if (cancelFlag->load(std::memory_order_acquire)) return;
    }

    // Encode clean box crop JPEG (no cursor ring!) when using direct Vision or when Split OCR missed/garbled.
    std::vector<uint8_t> jpeg;
    const bool needJpeg = visionCapable && (!isSplit || ocrText.empty() || looksLikeGarbledOcrText(ocrText));
    if (needJpeg && !cancelFlag->load(std::memory_order_acquire)) {
        const int maxDim = isCloud ? 1280 : 1400;
        const int jpegQ  = isCloud ? 84 : 88;
        if (!IScreenCapture::encodeRegionJpeg(img, jpeg, maxDim, maxDim, jpegQ)) {
            if (ocrText.empty()) {
                postDone(false, "", "Failed to encode selected region");
                return;
            }
        }
    }
    if (cancelFlag->load(std::memory_order_acquire)) return;

    const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f);
    const float wDip = static_cast<float>(job.regionRect.width()) / dpiScale;
    const float hDip = static_cast<float>(job.regionRect.height()) / dpiScale;
    const bool highDetail = (wDip > 480.0f || hDip > 220.0f);

    auto deltaCb = [this, reqId, cancelFlag](const std::string& delta) {
        if (delta.empty() || cancelFlag->load(std::memory_order_acquire)) return;
        UiEvent ev;
        ev.kind = UiEvent::Kind::ParagraphChunk;
        ev.requestId = reqId;
        ev.text = delta;
        deps_.postUiEvent(std::move(ev));
    };

    std::shared_ptr<void> localAiGuard;
    std::string wakeErr;
    if (deps_.prepareLocalAi &&
        !deps_.prepareLocalAi(cfgSnap, cancelFlag.get(), localAiGuard, wakeErr)) {
        if (!cancelFlag->load(std::memory_order_acquire)) {
            postDone(false, initialProviderLabel, wakeErr);
        }
        return;
    }

    auto res = AiClient::translateParagraphStream(
        cfgSnap, jpeg, ocrText, &img.context, deltaCb, cancelFlag.get(), highDetail);

    if (!res.ok && res.visionRejected && ocrText.empty() && !cancelFlag->load(std::memory_order_acquire)) {
        ocrText = deps_.ocr->recognizeRegionText(img, OcrPickupOptions{ cfgSnap.sourceLanguages, cancelFlag.get() });
        if (!cancelFlag->load(std::memory_order_acquire) && !ocrText.empty()) {
            logInfo("Paragraph vision rejected by text-only model; retrying with local OCR text");
            res = AiClient::translateParagraphStream(
                cfgSnap, {}, ocrText, &img.context, deltaCb, cancelFlag.get(), false);
        }
    }

    if (cancelFlag->load(std::memory_order_acquire)) return;
    postDone(res.ok, res.providerLabel, res.ok ? "" : res.errorMessage);
}

} // namespace hoverdict
