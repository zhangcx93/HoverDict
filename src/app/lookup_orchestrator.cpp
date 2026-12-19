#include "app/lookup_orchestrator.h"
#include "ai/ai_client.h"
#include "ai/ai_pipeline.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/selectable_text_picker.h"
#include "platform/display.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace hoverdict {

namespace {

bool isUniformNearCursor(const CapturedImage& img) {
    if (!img.valid()) return true;
    const float pxScale = std::max(1.0f, img.pixelScale);
    const float sc = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f) * pxScale;
    const int cx = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
    const int cy = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));
    const int halfW = static_cast<int>(std::round(48.0f * sc));
    const int halfH = static_cast<int>(std::round(28.0f * sc));
    const int x0 = std::max(0, cx - halfW);
    const int y0 = std::max(0, cy - halfH);
    const int x1 = std::min(img.width - 1, cx + halfW);
    const int y1 = std::min(img.height - 1, cy + halfH);
    if (x0 > x1 || y0 > y1) return true;

    const size_t idx0 = (static_cast<size_t>(y0) * img.width + x0) * 4;
    const int b0 = img.bgra[idx0], g0 = img.bgra[idx0 + 1], r0 = img.bgra[idx0 + 2];
    for (int y = y0; y <= y1; y += 2) {
        for (int x = x0; x <= x1; x += 2) {
            const size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
            if (std::abs(static_cast<int>(img.bgra[idx]) - b0) > 6 ||
                std::abs(static_cast<int>(img.bgra[idx + 1]) - g0) > 6 ||
                std::abs(static_cast<int>(img.bgra[idx + 2]) - r0) > 6) {
                return false;
            }
        }
    }
    return true;
}

DictEntry lookupOrPlaceholder(DictManager& mgr, const std::string& word) {
    DictEntry e = mgr.lookup(word);
    if (!e.found) {
        e.headword = word;
        e.queriedWord = word;
    }
    return e;
}

void populateAiWordHighlightUpdate(AiPayload& aip,
                                   const CapturedImage& img,
                                   const RectI& wordRect) {
    if (wordRect.empty()) return;
    aip.hasWordHighlightUpdate = true;
    aip.wordRect = wordRect;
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
    }, /*comMta=*/true);
}

void LookupOrchestrator::stop() {
    setCaptionHoverFrozen(false);
    cancelActive();
    worker_.stop();
}

void LookupOrchestrator::cancelActive() {
    std::lock_guard<std::mutex> lock(cancelMu_);
    if (activeCancel_) activeCancel_->store(true, std::memory_order_release);
    if (activeAiGate_) activeAiGate_->cancel();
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
    {
        std::lock_guard<std::mutex> lock(cancelMu_);
        if (activeCancel_) activeCancel_->store(true, std::memory_order_release);
        if (activeAiGate_) activeAiGate_->cancel();
        activeCancel_ = cancelFlag;
        activeAiGate_ = aiGate;
    }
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

bool LookupOrchestrator::probeVisionCapability(const AppConfig& cfgSnap, bool aiEnabled,
                                               const std::atomic<bool>* cancelFlag) {
    if (aiEnabled && cfgSnap.ai.effectiveProvider() == AiProvider::ExternalLocal &&
        cfgSnap.ai.effectiveVisionEnabled()) {
        probeOllamaModelCapabilities(cfgSnap.ai.effectivePrimaryEndpoint(),
                                     cfgSnap.ai.effectivePrimaryModel(),
                                     cfgSnap.ai.effectivePrimaryApiKey(),
                                     cancelFlag);
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
    }
    return aiEnabled && cfgSnap.ai.effectiveVisionEnabled() &&
        endpointModelSupportsVision(cfgSnap.ai.effectivePrimaryEndpoint(), cfgSnap.ai.effectivePrimaryModel());
}

void LookupOrchestrator::publishAiAndAlignments(
    uint64_t reqId, const AppConfig& cfgSnap, bool runPhase2Align,
    std::unique_ptr<AiPayload> aip, AiExplainResult&& aiRes,
    const std::function<DictEntry(const std::string&)>& /*dictLookupFn*/,
    const std::atomic<bool>* cancelFlag) {
    const bool hasTrans = !aiRes.sentence.text.empty() && !aiRes.translation.text.empty();
    const bool shouldAlign = runPhase2Align && hasTrans;
    HighlightedText sentSnap = shouldAlign ? aiRes.sentence : HighlightedText{};
    HighlightedText transSnap = shouldAlign ? aiRes.translation : HighlightedText{};
    aip->result = std::move(aiRes);
    UiEvent ev;
    ev.kind = UiEvent::Kind::AiResult;
    ev.ai = std::move(aip);
    deps_.postUiEvent(std::move(ev));

    if (shouldAlign && !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
        std::vector<WordAlignment> refined;
        if (AiClient::alignSentencePair(cfgSnap, sentSnap, transSnap, refined, cancelFlag) &&
            !(cancelFlag && cancelFlag->load(std::memory_order_acquire)) && !refined.empty()) {
            UiEvent aev;
            aev.kind = UiEvent::Kind::AiAlignments;
            aev.requestId = reqId;
            aev.alignments = std::move(refined);
            deps_.postUiEvent(std::move(aev));
        }
    }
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
            computeHighlightFadeInMs(deps_.cfg->holdMs, elapsedMs, true), false);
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
                computeHighlightFadeInMs(cfg.holdMs, 0.0f, false), true);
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
                computeHighlightFadeInMs(deps_.cfg->holdMs, 0.0f, false), true);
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
    } else if (!deps_.capture->captureAroundCursor(job.cursorX, job.cursorY, img)) {
        logWarn("ScreenCapture failed at (" + std::to_string(job.cursorX) + ", " + std::to_string(job.cursorY) + ")");
        postMissed(true);
        return;
    }
    if (cancelFlag->load(std::memory_order_acquire)) return;
    const auto tCapDone = std::chrono::steady_clock::now();

    OcrHit hit;
    if (job.hasDirectHit) {
        hit = job.directHit;
    } else {
        OcrPickupOptions ocrOpts{ cfgSnap.sourceLanguages, cancelFlag.get() };
        hit = deps_.ocr->recognizeAtCursor(img, [this](const std::string& w) {
            return deps_.dictMgr->containsWord(w);
        }, ocrOpts);
    }
    if (cancelFlag->load(std::memory_order_acquire)) return;
    const auto tOcrDone = std::chrono::steady_clock::now();

    const AiProvider prov = cfgSnap.ai.effectiveProvider();
    const bool aiEnabled = isAiEffectivelyConfigured(cfgSnap);
    const bool isCloudProvider = (prov == AiProvider::CloudApi);

    if (!hit.found) {
        bool uniform = isUniformNearCursor(img);
        bool useVision = (aiEnabled && !uniform)
            ? probeVisionCapability(cfgSnap, aiEnabled, cancelFlag.get())
            : false;
        if (cancelFlag->load(std::memory_order_acquire)) return;
        logInfo("Local OCR found no word under cursor; trying Vision fallback=" +
                std::string((aiEnabled && useVision && !uniform) ? "yes" : "no") +
                (uniform ? " (uniform cursor patch)" : ""));
        if (!aiEnabled || !useVision || uniform) {
            postMissed(false);
            return;
        }

        {
            auto off = std::make_unique<OfflinePayload>();
            off->requestId = reqId;
            off->capInfo = img.cloneMetadata();
            off->aiPending = true;
            off->isVisionFallbackPending = true;
            UiEvent ev;
            ev.kind = UiEvent::Kind::OfflineReady;
            ev.offline = std::move(off);
            deps_.postUiEvent(std::move(ev));
        }

        const bool isCloud = (cfgSnap.ai.effectiveProvider() == AiProvider::CloudApi);
        const int cropMaxW = 960;
        const int cropMaxH = isCloud ? 600 : 580;
        const int cropJpegQ = 85;

        // Prepare CJK stroke hint and 3-panel JPEG locally BEFORE waiting on the 200ms hold gate
        // (zero network cost if cancelled early; eliminates 40-80ms of post-hold encoding delay).
        auto dictLookupFn = [this](const std::string& w) { return deps_.dictMgr->lookup(w); };
        CjkGlyphMatch cjkMatch;
        attachCjkPixelGlyphHint(deps_.cjkGlyphMatcher, dictLookupFn, cfgSnap, img, hit, cjkMatch);
        if (cancelFlag->load(std::memory_order_acquire)) return;

        std::vector<uint8_t> jpeg;
        const int glyphH = cjkMatch.valid ? cjkMatch.glyphScreenRect.height() : 0;
        bool encoded = IScreenCapture::encodeRoiWithCursorMarkerJpeg(
            img, jpeg, cropMaxW, cropJpegQ, nullptr, VlmCropMode::VisionFallback, cropMaxH, glyphH);
        if (!encoded || cancelFlag->load(std::memory_order_acquire)) {
            postAiDone(false);
            return;
        }

        if (job.aiGate && !job.aiGate->waitUntilReleasedOrCancelled(*cancelFlag)) {
            return;
        }

        std::shared_ptr<void> localAiGuard;
        std::string wakeErr;
        if (deps_.prepareLocalAi &&
            !deps_.prepareLocalAi(cfgSnap, cancelFlag.get(), localAiGuard, wakeErr)) {
            if (!cancelFlag->load(std::memory_order_acquire)) {
                postAiDone(false, wakeErr);
            }
            return;
        }

        // Defer inline alignments on Cloud hover into background Phase-2 alignSentencePair and stream
        // early word+meaning fields progressively so the popup updates ~500ms before full translation completes.
        auto onVisionPartial = [this, reqId, cfgSnap, dictLookupFn, &cjkMatch, cancelFlag](AiExplainResult partial) {
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return;
            std::string cleanW = sanitizeAiWord(partial.word);
            if (cleanW.empty()) return;
            if (countScriptsUtf8(cleanW).cjk > 0 && cjkMatch.valid && cjkMatch.isStrong &&
                cleanW.find(cjkMatch.topCharUtf8) == std::string::npos) return;
            partial.word = cleanW;
            auto aip = std::make_unique<AiPayload>();
            aip->requestId = reqId;
            aip->hasCorrectedDict = true;
            aip->headwordReplaced = true;
            aip->correctedDict = lookupOrPlaceholder(*deps_.dictMgr, cleanW);
            stripMismatchedChineseDictForContext(aip->correctedDict, partial.sentence.text, partial.phonetic, partial.sourceLang);
            applyAiDictionaryGaps(aip->correctedDict, partial, cfgSnap.targetLanguage, dictLookupFn);
            aip->result = std::move(partial);
            UiEvent ev;
            ev.kind = UiEvent::Kind::AiResult;
            ev.ai = std::move(aip);
            deps_.postUiEvent(std::move(ev));
        };
        AiExplainResult aiRes = AiClient::explainAndTranslate(
            cfgSnap, hit, jpeg, cancelFlag.get(), &img.context, nullptr, /*deferAlignments=*/isCloud,
            isCloud ? onVisionPartial : std::function<void(AiExplainResult)>{});
        if (cancelFlag->load(std::memory_order_acquire)) return;
        refineVlmLookAlikeWithGlyphMatcher(deps_.cjkGlyphMatcher, dictLookupFn, cfgSnap, img, hit, cjkMatch,
                                           cancelFlag.get(), aiRes);
        if (cancelFlag->load(std::memory_order_acquire)) return;

        std::string cleanWord = sanitizeAiWord(aiRes.word);
        if (aiRes.ok && !cleanWord.empty()) {
            aiRes.word = cleanWord;
            auto aip = std::make_unique<AiPayload>();
            aip->requestId = reqId;
            aip->hasCorrectedDict = true;
            aip->headwordReplaced = true;
            TypoResolutionResult typoRes = resolveSpellingTypoCorrection(
                "", nullptr, aiRes, cfgSnap.targetLanguage, dictLookupFn, false);
            if (typoRes.applied) {
                cleanWord = typoRes.correctedWord;
                aip->correctedDict = std::move(typoRes.correctedDict);
                logInfo("AI vision spelling typo fix '" + typoRes.originalTypo + "' -> '" + cleanWord + "'");
            } else {
                aip->correctedDict = lookupOrPlaceholder(*deps_.dictMgr, cleanWord);
                stripMismatchedChineseDictForContext(aip->correctedDict, aiRes.sentence.text, aiRes.phonetic, aiRes.sourceLang);
                applyAiDictionaryGaps(aip->correctedDict, aiRes, cfgSnap.targetLanguage, dictLookupFn);
            }
            const std::string& locateWord = !aiRes.typoOf.empty() ? aiRes.typoOf : cleanWord;
            const bool locateWordHasCjk = countScriptsUtf8(locateWord).cjk > 0;
            WordLocateHint locHint;
            if (locateWordHasCjk && cjkMatch.valid && !cjkMatch.glyphScreenRect.empty()) {
                locHint.knownCharRect = cjkMatch.glyphScreenRect;
                if (cjkMatch.isStrong && locateWord.find(cjkMatch.topCharUtf8) != std::string::npos) {
                    locHint.anchoredSubChar = cjkMatch.topCharUtf8;
                    locHint.knownText = cjkMatch.topCharUtf8;
                }
            }
            attachSentenceContextToLocateHint(aiRes.sentence, locateWord, locHint);
            locHint.allowSyntheticFallback = true;
            populateAiWordHighlightUpdate(*aip, img, locateWordRectAtCursor(img, locateWord, locHint));
            publishAiAndAlignments(reqId, cfgSnap, /*runPhase2Align=*/true, std::move(aip), std::move(aiRes),
                                   dictLookupFn, cancelFlag.get());
        } else {
            postAiDone(aiRes.ok, aiRes.ok ? "" : aiRes.errorMessage);
        }
        return;
    }

    {
        std::string sn = (hit.hasSentenceContext && !hit.sentence.empty()) ? truncateUtf8Bytes(hit.sentence, 160) : std::string{};
        for (char& ch : sn) if (ch == '\r' || ch == '\n') ch = ' ';
        logInfo("OCR hit '" + hit.word + "' in " + std::to_string(static_cast<int>(hit.elapsedMs)) + "ms" +
                (hit.fromDirectText ? " [direct-text]" : "") +
                (hit.hasSentenceContext ? (hasSuspiciousOcrSentenceBoundary(hit) ? " [sentence:vision-repair]" : " [sentence]") : " [ui/standalone]") +
                (!img.context.windowTitle.empty() ? (" | win=\"" + img.context.windowTitle + "\"") : "") +
                (!img.context.processName.empty() ? (" (" + img.context.processName + ")") : "") +
                (!sn.empty() ? (" | sent=\"" + sn + "\"") : ""));
    }

    DictEntry entry = lookupOrPlaceholder(*deps_.dictMgr, hit.word);
    stripMismatchedChineseDictForContext(entry, !hit.paragraphContext.empty() ? hit.paragraphContext : hit.sentence);
    DictEntry initialDict = entry;
    const auto tDictDone = std::chrono::steady_clock::now();
    logInfo("Offline ready '" + hit.word + "' [phases: cap=" +
            std::to_string(static_cast<int>(std::chrono::duration<double, std::milli>(tCapDone - tJob0).count())) + "ms ocr=" +
            std::to_string(static_cast<int>(std::chrono::duration<double, std::milli>(tOcrDone - tCapDone).count())) + "ms dict=" +
            std::to_string(static_cast<int>(std::chrono::duration<double, std::milli>(tDictDone - tOcrDone).count())) + "ms]");

    if (!job.hasDirectHit && !hit.fromDirectText && !hit.wordRect.empty()) {
        hit.wordRect = refineOcrWordRectToInk(img, hit);
    }

    {
        auto off = std::make_unique<OfflinePayload>();
        off->requestId = reqId;
        off->entry = std::move(entry);
        off->ocrHit = hit;
        off->ocrHit.lineWords.clear();
        off->ocrHit.spatialLinesContext.clear();
        if (!hit.wordRect.empty()) {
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
                off->wordBackdrop = analyzeWordBackdrop(img, hit.wordRect);
                off->wordSignature = extractWordContentSignature(img, hit.wordRect);
                off->wordAnchor = platform::captureWordHighlightAnchor(img, hit.wordRect);
            }
        }
        off->capInfo = img.cloneMetadata();
        off->aiPending = aiEnabled;
        UiEvent ev;
        ev.kind = UiEvent::Kind::OfflineReady;
        ev.offline = std::move(off);
        deps_.postUiEvent(std::move(ev));
    }

    if (!aiEnabled || cancelFlag->load(std::memory_order_acquire)) return;

    const bool isCloud = isCloudProvider;
    const bool needVisionCheck = !job.hasDirectHit &&
        shouldAttachVisionForCloudLookup(hit, initialDict.found, img.context);
    const bool attachVision = needVisionCheck &&
        probeVisionCapability(cfgSnap, aiEnabled, cancelFlag.get());
    if (cancelFlag->load(std::memory_order_acquire)) return;

    // Prepare CJK stroke hint and 3-panel JPEG locally BEFORE waiting on the 200ms hold gate.
    auto dictLookupFn = [this](const std::string& w) { return deps_.dictMgr->lookup(w); };
    std::vector<uint8_t> jpeg;
    CjkGlyphMatch cjkMatch;
    bool usedVision = attachVision;
    auto encodeHoverVisionJpeg = [&]() -> std::vector<uint8_t> {
        if (!cjkMatch.valid) {
            attachCjkPixelGlyphHint(deps_.cjkGlyphMatcher, dictLookupFn, cfgSnap, img, hit, cjkMatch);
            if (cancelFlag->load(std::memory_order_acquire)) return {};
        }
        const VlmCropMode cropMode = hit.hasSentenceContext ? VlmCropMode::ProseParagraph : VlmCropMode::VisualScene;
        const RectI* focusRect = (cropMode == VlmCropMode::ProseParagraph && !hit.paragraphRect.empty())
            ? &hit.paragraphRect : nullptr;
        const int cropMaxW = 960;
        const int cropMaxH = isCloud ? 600 : 580;
        const int cropJpegQ = 85;
        const int glyphH = !hit.wordRect.empty() ? hit.wordRect.height()
                                                 : (cjkMatch.valid ? cjkMatch.glyphScreenRect.height() : 0);
        std::vector<uint8_t> outJpeg;
        IScreenCapture::encodeRoiWithCursorMarkerJpeg(img, outJpeg, cropMaxW, cropJpegQ, focusRect, cropMode, cropMaxH, glyphH);
        return outJpeg;
    };
    if (attachVision) {
        jpeg = encodeHoverVisionJpeg();
        if (cancelFlag->load(std::memory_order_acquire)) return;
    }

    if (job.aiGate && !job.aiGate->waitUntilReleasedOrCancelled(*cancelFlag)) {
        return;
    }

    std::shared_ptr<void> localAiGuard;
    std::string wakeErr;
    if (deps_.prepareLocalAi &&
        !deps_.prepareLocalAi(cfgSnap, cancelFlag.get(), localAiGuard, wakeErr)) {
        if (!cancelFlag->load(std::memory_order_acquire)) {
            postAiDone(false, wakeErr);
        }
        return;
    }

    AiExplainResult aiRes;
    bool runPhase2Align = true;
    if (isCloud && shouldUseSmartCloudHoverPipeline(cfgSnap, hit, &initialDict, !jpeg.empty())) {
        auto onPartial = [this, reqId, cancelFlag](AiExplainResult partialRes) {
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return;
            auto partPayload = std::make_unique<AiPayload>();
            partPayload->requestId = reqId;
            partPayload->result = std::move(partialRes);
            UiEvent ev;
            ev.kind = UiEvent::Kind::AiResult;
            ev.ai = std::move(partPayload);
            deps_.postUiEvent(std::move(ev));
        };
        SmartPipelineOps smartOps;
        smartOps.encodeFallbackVisionJpeg = [&]() -> std::vector<uint8_t> {
            if (job.hasDirectHit || cancelFlag->load(std::memory_order_acquire)) return {};
            if (!probeVisionCapability(cfgSnap, aiEnabled, cancelFlag.get())) return {};
            std::vector<uint8_t> fbJpeg = encodeHoverVisionJpeg();
            if (!fbJpeg.empty()) usedVision = true;
            return fbJpeg;
        };
        SmartHoverOutcome smart = runSmartCloudHoverPipeline(
            cfgSnap, hit, jpeg, &img.context, &initialDict, cancelFlag.get(), onPartial, &smartOps);
        aiRes = std::move(smart.result);
        runPhase2Align = smart.needsPhase2Align;
    } else {
        auto onHoverPartial = [this, reqId, cfgSnap, initialDict, dictLookupFn, cancelFlag](AiExplainResult partialRes) {
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return;
            auto partPayload = std::make_unique<AiPayload>();
            partPayload->requestId = reqId;
            if (!partialRes.phonetic.empty() || !partialRes.dictDef.empty()) {
                DictEntry partialDict = initialDict;
                const bool stripped = stripMismatchedChineseDictForContext(
                    partialDict, partialRes.sentence.text, partialRes.phonetic, partialRes.sourceLang);
                if (applyAiDictionaryGaps(partialDict, partialRes, cfgSnap.targetLanguage, dictLookupFn) || stripped) {
                    partPayload->hasCorrectedDict = true;
                    partPayload->correctedDict = std::move(partialDict);
                }
            }
            partPayload->result = std::move(partialRes);
            UiEvent ev;
            ev.kind = UiEvent::Kind::AiResult;
            ev.ai = std::move(partPayload);
            deps_.postUiEvent(std::move(ev));
        };
        aiRes = AiClient::explainAndTranslate(
            cfgSnap, hit, jpeg, cancelFlag.get(), &img.context, &initialDict, /*deferAlignments=*/isCloud,
            isCloud ? onHoverPartial : std::function<void(AiExplainResult)>{});
        // Run Phase-2 LLM alignment whenever Stage 1 deferred inline alignments (`!aiRes.hasLlmAlignments`).
        runPhase2Align = !aiRes.hasLlmAlignments;
    }
    if (cancelFlag->load(std::memory_order_acquire)) return;
    if (usedVision) {
        refineVlmLookAlikeWithGlyphMatcher(deps_.cjkGlyphMatcher, dictLookupFn, cfgSnap, img, hit, cjkMatch,
                                           cancelFlag.get(), aiRes);
        if (cancelFlag->load(std::memory_order_acquire)) return;
    }

    if (!aiRes.ok) {
        postAiDone(false, aiRes.errorMessage);
        return;
    }

    auto aip = std::make_unique<AiPayload>();
    aip->requestId = reqId;

    auto tryRefineHighlightRect = [&](const std::string& screenWord) {
        if (screenWord.empty() ||
            !shouldRefineHighlightRectForCorrection(hit.word, screenWord, hit.wordRect, hit.isProvisionalCjkChar)) {
            return;
        }
        RectI refinedRect = hit.fromDirectText
            ? resolveDirectTextWordRect(hit.lineWords, screenWord, img.cursorX)
            : RectI{};
        if (refinedRect.empty()) {
            WordLocateHint locHint;
            if (!hit.wordRect.empty()) {
                locHint.knownCharRect = hit.wordRect;
                locHint.knownText = (hit.ocrContradictedByGlyphMatch && cjkMatch.valid && cjkMatch.isStrong)
                    ? cjkMatch.topCharUtf8 : hit.word;
            } else if (cjkMatch.valid && !cjkMatch.glyphScreenRect.empty()) {
                locHint.knownCharRect = cjkMatch.glyphScreenRect;
                if (cjkMatch.isStrong) locHint.knownText = cjkMatch.topCharUtf8;
            }
            if (!locHint.knownText.empty() && countUtf8Codepoints(locHint.knownText) == 1) {
                locHint.anchoredSubChar = locHint.knownText;
            } else if (cjkMatch.valid && cjkMatch.isStrong) {
                locHint.anchoredSubChar = cjkMatch.topCharUtf8;
            }
            locHint.lineWords = hit.lineWords;
            attachSentenceContextToLocateHint(aiRes.sentence, screenWord, locHint);
            locHint.allowSyntheticFallback = hit.wordRect.empty();
            refinedRect = locateWordRectAtCursor(img, screenWord, locHint);
        }
        if (!refinedRect.empty() &&
            (hit.wordRect.empty() || std::abs(refinedRect.left - hit.wordRect.left) >= 3 ||
             std::abs(refinedRect.right - hit.wordRect.right) >= 3 ||
             std::abs(refinedRect.top - hit.wordRect.top) >= 3 ||
             std::abs(refinedRect.bottom - hit.wordRect.bottom) >= 3)) {
            populateAiWordHighlightUpdate(*aip, img, refinedRect);
        }
    };

    TypoResolutionResult typoRes = resolveSpellingTypoCorrection(
        hit.word, &initialDict, aiRes, cfgSnap.targetLanguage, dictLookupFn, false);
    if (typoRes.applied) {
        logInfo("AI spelling typo fix '" + typoRes.originalTypo + "' -> '" + typoRes.correctedWord + "'" +
                (typoRes.correctedDict.found ? " (dict hit)" : ""));
        aip->hasCorrectedDict = true;
        aip->headwordReplaced = true;
        aip->correctedDict = std::move(typoRes.correctedDict);
        tryRefineHighlightRect(typoRes.originalTypo);
    } else if (!typoRes.rejectedForInput &&
               shouldReplaceOcrWordWithAiWord(hit.word, initialDict, aiRes.word, aiRes.sentence.text, hit.fromDirectText)) {
        std::string corrected = sanitizeAiWord(aiRes.word);
        aiRes.word = corrected;
        DictEntry correctedEntry = lookupOrPlaceholder(*deps_.dictMgr, corrected);
        stripMismatchedChineseDictForContext(correctedEntry, aiRes.sentence.text, aiRes.phonetic, aiRes.sourceLang);
        bool gapsFilled = applyAiDictionaryGaps(correctedEntry, aiRes, cfgSnap.targetLanguage, dictLookupFn);
        logInfo("AI corrected word '" + hit.word + "' -> '" + corrected + "'" +
                (correctedEntry.found ? " (dict hit" +
                    (!correctedEntry.lemma.empty() ? (", lemma=" + correctedEntry.lemma) : "") + ")"
                    : " (no dict entry)") +
                (gapsFilled ? " + filled dict gaps" : ""));
        aip->hasCorrectedDict = true;
        aip->headwordReplaced = true;
        aip->correctedDict = std::move(correctedEntry);
        tryRefineHighlightRect(corrected);
    } else {
        const bool trMode = hasTurkishSpecificChars(hit.word) || hasTurkishSpecificChars(aiRes.word);
        const std::string lowHit = toLowerUtf8(hit.word, trMode);
        const std::string lowAi = toLowerUtf8(aiRes.word, trMode);
        const bool aiWordMatchesHit = aiRes.word.empty() || (lowAi == lowHit);
        if (!aiWordMatchesHit) {
            // AI returned a different word (either a lemma or an unrelated neighbor hijack) that we rejected;
            // keep the hovered OCR headword and discard any fields belonging to the rejected word.
            const bool sameWordFamily =
                (!initialDict.lemma.empty() && toLowerUtf8(initialDict.lemma, trMode) == lowAi) ||
                lowAi.find(lowHit) != std::string::npos || lowHit.find(lowAi) != std::string::npos;
            aiRes.word = hit.word;
            aiRes.phonetic.clear();
            aiRes.dictDef.clear();
            if (!sameWordFamily) {
                aiRes.contextMeaning.clear();
                aiRes.translation.highlights.clear();
                aiRes.alignments.clear();
                aiRes.hasLlmAlignments = false;
                runPhase2Align = true;
            }
            if (!aiRes.sentence.text.empty()) {
                auto reHl = highlightWordInSentence(aiRes.sentence.text, hit.word);
                if (!reHl.highlights.empty()) aiRes.sentence = std::move(reHl);
            }
        } else {
            const bool strippedZhMismatch =
                stripMismatchedChineseDictForContext(initialDict, aiRes.sentence.text, aiRes.phonetic, aiRes.sourceLang);
            const bool filledGaps =
                applyAiDictionaryGaps(initialDict, aiRes, cfgSnap.targetLanguage, dictLookupFn);
            if (strippedZhMismatch || filledGaps) {
                logInfo("AI filled dictionary gap(s) for '" + hit.word + "'" +
                        (strippedZhMismatch ? " [replaced mismatched ZH dict]" : "") +
                        (initialDict.aiFilledPhonetic ? (" phonetic='" + initialDict.phonetic + "'") : "") +
                        (initialDict.aiFilledSenses ? " +senses" : ""));
                aip->hasCorrectedDict = true;
                aip->headwordReplaced = false;
                aip->correctedDict = std::move(initialDict);
            }
        }
    }
    publishAiAndAlignments(reqId, cfgSnap, runPhase2Align, std::move(aip), std::move(aiRes),
                           dictLookupFn, cancelFlag.get());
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

    const bool visionCapable = probeVisionCapability(cfgSnap, aiConfigured, cancelFlag.get());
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
