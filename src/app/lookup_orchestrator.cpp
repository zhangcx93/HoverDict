#include "app/lookup_orchestrator.h"
#include "ai/ai_client.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "platform/display.h"
#include "platform/platform.h"
#include "ui/theme_tokens.h"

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
    const bool useCloudGate = !isParagraphRegion && deferCloudAi &&
        (deps_.cfg->ai.effectiveProvider() == AiProvider::CloudApi);
    auto aiGate = useCloudGate ? std::make_shared<AiGate>() : nullptr;
    {
        std::lock_guard<std::mutex> lock(cancelMu_);
        if (activeCancel_) activeCancel_->store(true, std::memory_order_release);
        if (activeAiGate_) activeAiGate_->cancel();
        activeCancel_ = cancelFlag;
        activeAiGate_ = aiGate;
    }
    worker_.submit(LookupJob{ reqId, isParagraphRegion, cursorX, cursorY, regionRect,
                              *deps_.cfg, std::move(cancelFlag), std::move(aiGate) });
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
    uint64_t reqId, const AppConfig& cfgSnap, bool isCloud,
    std::unique_ptr<AiPayload> aip, AiExplainResult&& aiRes,
    const std::function<DictEntry(const std::string&)>& dictLookupFn,
    const std::atomic<bool>* cancelFlag) {
    if (aiRes.hasSentence()) {
        augmentWordAlignmentsWithDict(aiRes.sentence, aiRes.translation, dictLookupFn, aiRes.alignments);
    }
    const bool runPhase2Align = !isCloud && aiRes.hasSentence();
    HighlightedText sentSnap = runPhase2Align ? aiRes.sentence : HighlightedText{};
    HighlightedText transSnap = runPhase2Align ? aiRes.translation : HighlightedText{};
    aip->result = std::move(aiRes);
    UiEvent ev;
    ev.kind = UiEvent::Kind::AiResult;
    ev.ai = std::move(aip);
    deps_.postUiEvent(std::move(ev));

    if (runPhase2Align && !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
        std::vector<WordAlignment> refined;
        if (AiClient::alignSentencePair(cfgSnap, sentSnap, transSnap, dictLookupFn, refined, cancelFlag) &&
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
                    off->aiPending = false;
                    ai->hasCorrectedDict = false;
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
                    else if (bufferedAiDone_) deps_.popup->finishAiPending(reqId, bufferedAiDoneHideIfBlank_, bufferedAiDoneError_);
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
    deps_.popup->hide();
    deps_.wordHighlight->onPopupDismissed(isEscape);
    if (uiArmed_ || prefetchReqId_ == 0) {
        ++currentReqId_;
        cancelActive();
        resetPrefetchState(uiArmed_);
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
        if (reqId != previewReqId_ && deps_.onHistoryAlignments) {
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
    if (p.requestId != previewReqId_) {
        activePickReqId_ = p.requestId;
        activePickCtx_ = p.capInfo.context;
    }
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
    if (p.requestId != previewReqId_ && deps_.onHistoryOffline) {
        deps_.onHistoryOffline(p.requestId, p.ocrHit, p.entry, p.capInfo.context);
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
    if (p.requestId != previewReqId_ && deps_.onHistoryAi) {
        const ScreenContext emptyCtx{};
        const ScreenContext& ctx = (p.requestId == activePickReqId_) ? activePickCtx_ : emptyCtx;
        deps_.onHistoryAi(p.requestId, p.result, p.hasCorrectedDict ? &p.correctedDict : nullptr, ctx);
    }
    if (p.headwordReplaced && deps_.cfg->autoReadOnHover) deps_.popup->speakWord();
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

    CapturedImage img;
    if (!deps_.capture->captureAroundCursor(job.cursorX, job.cursorY, img)) {
        logWarn("ScreenCapture failed at (" + std::to_string(job.cursorX) + ", " + std::to_string(job.cursorY) + ")");
        postMissed(true);
        return;
    }
    if (cancelFlag->load(std::memory_order_acquire)) return;

    OcrPickupOptions ocrOpts;
    ocrOpts.sourceLanguages = cfgSnap.sourceLanguages;
    OcrHit hit = deps_.ocr->recognizeAtCursor(img, [this](const std::string& w) {
        return deps_.dictMgr->lookup(w).found;
    }, ocrOpts);
    if (cancelFlag->load(std::memory_order_acquire)) return;

    const AiProvider prov = cfgSnap.ai.effectiveProvider();
    const bool aiEnabled = isAiEffectivelyConfigured(cfgSnap);
    const bool isCloudProvider = (prov == AiProvider::CloudApi);
    const bool visionCapable = probeVisionCapability(cfgSnap, aiEnabled, cancelFlag.get());
    if (cancelFlag->load(std::memory_order_acquire)) return;

    if (!hit.found) {
        bool uniform = isUniformNearCursor(img);
        bool useVision = visionCapable;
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
            off->capInfo = img;
            off->capInfo.bgra.clear();
            off->aiPending = true;
            off->isVisionFallbackPending = true;
            UiEvent ev;
            ev.kind = UiEvent::Kind::OfflineReady;
            ev.offline = std::move(off);
            deps_.postUiEvent(std::move(ev));
        }

        if (job.aiGate && !job.aiGate->waitUntilReleasedOrCancelled(*cancelFlag)) {
            return;
        }

        const bool isCloud = (cfgSnap.ai.effectiveProvider() == AiProvider::CloudApi);
        const int cropMaxW = isCloud ? 800 : 720;
        const int cropMaxH = isCloud ? 560 : 480;
        const int cropJpegQ = 85;

        auto dictLookupFn = [this](const std::string& w) { return deps_.dictMgr->lookup(w); };
        CjkGlyphMatch cjkMatch;
        attachCjkPixelGlyphHint(deps_.cjkGlyphMatcher, dictLookupFn, cfgSnap, img, hit, cjkMatch);

        std::vector<uint8_t> jpeg;
        const int glyphH = cjkMatch.valid ? cjkMatch.glyphScreenRect.height() : 0;
        bool encoded = IScreenCapture::encodeRoiWithCursorMarkerJpeg(
            img, jpeg, cropMaxW, cropJpegQ, nullptr, VlmCropMode::VisionFallback, cropMaxH, glyphH);
        if (!encoded || cancelFlag->load(std::memory_order_acquire)) {
            postAiDone(false);
            return;
        }

        AiExplainResult aiRes = AiClient::explainAndTranslate(cfgSnap, hit, jpeg, cancelFlag.get(), &img.context, nullptr);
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
            aip->correctedDict = lookupOrPlaceholder(*deps_.dictMgr, cleanWord);
            applyAiDictionaryGaps(aip->correctedDict, aiRes, cfgSnap.targetLanguage, dictLookupFn);
            WordLocateHint locHint;
            if (cjkMatch.valid && !cjkMatch.glyphScreenRect.empty()) {
                locHint.knownCharRect = cjkMatch.glyphScreenRect;
                if (cjkMatch.isStrong) {
                    locHint.anchoredSubChar = cjkMatch.topCharUtf8;
                    locHint.knownText = cjkMatch.topCharUtf8;
                }
            }
            attachSentenceContextToLocateHint(aiRes.sentence, cleanWord, locHint);
            locHint.allowSyntheticFallback = true;
            populateAiWordHighlightUpdate(*aip, img, locateWordRectAtCursor(img, cleanWord, locHint));
            publishAiAndAlignments(reqId, cfgSnap, isCloud, std::move(aip), std::move(aiRes),
                                   dictLookupFn, cancelFlag.get());
        } else {
            postAiDone(aiRes.ok, aiRes.ok ? "" : aiRes.errorMessage);
        }
        return;
    }

    {
        std::string ocrSentSnippet;
        if (hit.hasSentenceContext && !hit.sentence.empty()) {
            ocrSentSnippet = truncateUtf8Bytes(hit.sentence, 160);
            for (char& ch : ocrSentSnippet) if (ch == '\r' || ch == '\n') ch = ' ';
        }
        logInfo("OCR hit '" + hit.word + "' in " + std::to_string(static_cast<int>(hit.elapsedMs)) + "ms" +
                (hit.hasSentenceContext ? " [sentence]" : " [ui/standalone]") +
                (!img.context.windowTitle.empty() ? (" | win=\"" + img.context.windowTitle + "\"") : "") +
                (!img.context.processName.empty() ? (" (" + img.context.processName + ")") : "") +
                (!ocrSentSnippet.empty() ? (" | sent=\"" + ocrSentSnippet + "\"") : ""));
    }

    DictEntry entry = lookupOrPlaceholder(*deps_.dictMgr, hit.word);
    DictEntry initialDict = entry;

    {
        auto off = std::make_unique<OfflinePayload>();
        off->requestId = reqId;
        off->entry = std::move(entry);
        off->ocrHit = hit;
        off->ocrHit.lineWords.clear();
        if (!hit.wordRect.empty()) {
            off->wordBackdrop = analyzeWordBackdrop(img, hit.wordRect);
            off->wordSignature = extractWordContentSignature(img, hit.wordRect);
            off->wordAnchor = platform::captureWordHighlightAnchor(img, hit.wordRect);
        }
        off->capInfo = img;
        off->capInfo.bgra.clear();
        off->aiPending = aiEnabled;
        UiEvent ev;
        ev.kind = UiEvent::Kind::OfflineReady;
        ev.offline = std::move(off);
        deps_.postUiEvent(std::move(ev));
    }

    if (!aiEnabled || cancelFlag->load(std::memory_order_acquire)) return;

    if (job.aiGate && !job.aiGate->waitUntilReleasedOrCancelled(*cancelFlag)) {
        return;
    }

    const bool isCloud = isCloudProvider;
    // Skip heavy screenshot encoding when OCR already extracted a confirmed offline-dictionary word
    // inside a clean prose sentence in a normal window — keeps both Cloud and Local VLM 4-5x faster
    // while still engaging Vision automatically for UI buttons, unknown words, CJK chars, games, & OCR misses.
    const bool attachVision = visionCapable &&
        shouldAttachVisionForCloudLookup(hit, initialDict.found, img.context);

    auto dictLookupFn = [this](const std::string& w) { return deps_.dictMgr->lookup(w); };
    std::vector<uint8_t> jpeg;
    CjkGlyphMatch cjkMatch;
    if (attachVision) {
        attachCjkPixelGlyphHint(deps_.cjkGlyphMatcher, dictLookupFn, cfgSnap, img, hit, cjkMatch);
        const VlmCropMode cropMode = hit.hasSentenceContext ? VlmCropMode::ProseParagraph : VlmCropMode::VisualScene;
        const RectI* focusRect = (cropMode == VlmCropMode::ProseParagraph && !hit.paragraphRect.empty())
            ? &hit.paragraphRect : nullptr;
        const int cropMaxW = isCloud ? 800 : 720;
        const int cropMaxH = isCloud ? 560 : 480;
        const int cropJpegQ = 85;
        const int glyphH = !hit.wordRect.empty() ? hit.wordRect.height()
                                                 : (cjkMatch.valid ? cjkMatch.glyphScreenRect.height() : 0);
        IScreenCapture::encodeRoiWithCursorMarkerJpeg(img, jpeg, cropMaxW, cropJpegQ, focusRect, cropMode, cropMaxH, glyphH);
    }

    AiExplainResult aiRes = AiClient::explainAndTranslate(cfgSnap, hit, jpeg, cancelFlag.get(), &img.context, &initialDict);
    if (cancelFlag->load(std::memory_order_acquire)) return;
    if (attachVision) {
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
    if (shouldReplaceOcrWordWithAiWord(hit.word, initialDict, aiRes.word, aiRes.sentence.text)) {
        std::string corrected = sanitizeAiWord(aiRes.word);
        aiRes.word = corrected;
        DictEntry correctedEntry = lookupOrPlaceholder(*deps_.dictMgr, corrected);
        bool gapsFilled = applyAiDictionaryGaps(correctedEntry, aiRes, cfgSnap.targetLanguage, dictLookupFn);
        logInfo("AI corrected word '" + hit.word + "' -> '" + corrected + "'" +
                (correctedEntry.found ? " (dict hit" +
                    (!correctedEntry.lemma.empty() ? (", lemma=" + correctedEntry.lemma) : "") + ")"
                    : " (no dict entry)") +
                (gapsFilled ? " + filled dict gaps" : ""));
        aip->hasCorrectedDict = true;
        aip->headwordReplaced = true;
        aip->correctedDict = std::move(correctedEntry);
        if (shouldRefineHighlightRectForCorrection(hit.word, corrected, hit.wordRect, hit.isProvisionalCjkChar)) {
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
            attachSentenceContextToLocateHint(aiRes.sentence, corrected, locHint);
            locHint.allowSyntheticFallback = hit.wordRect.empty();
            RectI refinedRect = locateWordRectAtCursor(img, corrected, locHint);
            if (!refinedRect.empty() &&
                (hit.wordRect.empty() ||
                 std::abs(refinedRect.left - hit.wordRect.left) >= 3 ||
                 std::abs(refinedRect.right - hit.wordRect.right) >= 3)) {
                logInfo("Refined word highlight rect for '" + corrected + "': (" +
                        std::to_string(hit.wordRect.left) + "," + std::to_string(hit.wordRect.top) + ")-(" +
                        std::to_string(hit.wordRect.right) + "," + std::to_string(hit.wordRect.bottom) + ") -> (" +
                        std::to_string(refinedRect.left) + "," + std::to_string(refinedRect.top) + ")-(" +
                        std::to_string(refinedRect.right) + "," + std::to_string(refinedRect.bottom) + ")");
                populateAiWordHighlightUpdate(*aip, img, refinedRect);
            }
        }
    } else {
        const bool trMode = hasTurkishSpecificChars(hit.word) || hasTurkishSpecificChars(aiRes.word);
        const bool aiWordMatchesHit = aiRes.word.empty() ||
            (toLowerUtf8(aiRes.word, trMode) == toLowerUtf8(hit.word, trMode));
        if (!aiWordMatchesHit) {
            // AI returned a different word (e.g. a lemma) that we intentionally rejected; keep OCR headword
            // and do not apply the rejected word's phonetic/dict_def onto the kept surface word.
            aiRes.word = hit.word;
            aiRes.phonetic.clear();
            aiRes.dictDef.clear();
            if (!aiRes.sentence.text.empty()) {
                auto reHl = highlightWordInSentence(aiRes.sentence.text, hit.word);
                if (!reHl.highlights.empty()) aiRes.sentence = std::move(reHl);
            }
        } else if (applyAiDictionaryGaps(initialDict, aiRes, cfgSnap.targetLanguage, dictLookupFn)) {
            logInfo("AI filled dictionary gap(s) for '" + hit.word + "'" +
                    (initialDict.aiFilledPhonetic ? (" phonetic='" + initialDict.phonetic + "'") : "") +
                    (initialDict.aiFilledSenses ? " +senses" : ""));
            aip->hasCorrectedDict = true;
            aip->headwordReplaced = false;
            aip->correctedDict = std::move(initialDict);
        }
    }
    publishAiAndAlignments(reqId, cfgSnap, isCloud, std::move(aip), std::move(aiRes),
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
    const bool visionCapable = probeVisionCapability(cfgSnap, aiConfigured, cancelFlag.get());
    if (cancelFlag->load(std::memory_order_acquire)) return;

    const std::string initialProviderLabel = aiConfigured
        ? AiClient::describeParagraphProvider(cfgSnap, isSplit)
        : std::string(trUtf8(uiLang, StrId::PopupParagraphOcrLabel));

    // Pop up the side-by-side translation / OCR card immediately after capturing the clean region!
    {
        auto startPayload = std::make_unique<ParagraphStartPayload>();
        startPayload->requestId = reqId;
        startPayload->regionRect = job.regionRect;
        startPayload->capInfo = img;
        startPayload->capInfo.bgra.clear();
        startPayload->providerLabel = initialProviderLabel;
        UiEvent ev;
        ev.kind = UiEvent::Kind::ParagraphStarted;
        ev.requestId = reqId;
        ev.paragraph = std::move(startPayload);
        deps_.postUiEvent(std::move(ev));
    }

    if (!aiConfigured) {
        // Offline / pre-AI experience: extract clean local OCR text immediately with one-click Copy
        // instead of stalling or popping up a connection error!
        OcrPickupOptions ocrOpts;
        ocrOpts.sourceLanguages = cfgSnap.sourceLanguages;
        std::string ocrText = deps_.ocr->recognizeRegionText(img, ocrOpts);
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

    // Run fast local OCR only when Vision is unavailable or Split Mode can route to a fast text/MT model.
    std::string ocrText;
    if (!visionCapable || isSplit) {
        OcrPickupOptions ocrOpts;
        ocrOpts.sourceLanguages = cfgSnap.sourceLanguages;
        ocrText = deps_.ocr->recognizeRegionText(img, ocrOpts);
        if (cancelFlag->load(std::memory_order_acquire)) return;
    }

    // Encode clean box crop JPEG (no cursor ring!) when using direct Vision or when Split OCR missed/garbled.
    std::vector<uint8_t> jpeg;
    const bool needJpeg = visionCapable && (!isSplit || ocrText.empty() || looksLikeGarbledOcrText(ocrText));
    if (needJpeg) {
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

    auto res = AiClient::translateParagraphStream(
        cfgSnap, jpeg, ocrText, &img.context, deltaCb, cancelFlag.get(), highDetail);

    // If a local/Ollama model rejected the vision image and we hadn't run local OCR yet,
    // immediately run local OCR and stream the text-only translation instead of failing.
    if (!res.ok && res.visionRejected && ocrText.empty() && !cancelFlag->load(std::memory_order_acquire)) {
        OcrPickupOptions ocrOpts;
        ocrOpts.sourceLanguages = cfgSnap.sourceLanguages;
        ocrText = deps_.ocr->recognizeRegionText(img, ocrOpts);
        if (!cancelFlag->load(std::memory_order_acquire) && !ocrText.empty()) {
            logInfo("Paragraph vision rejected by text-only model; retrying with local OCR text");
            res = AiClient::translateParagraphStream(
                cfgSnap, {}, ocrText, &img.context, deltaCb, cancelFlag.get(), false);
        }
    }

    if (cancelFlag->load(std::memory_order_acquire)) return;
    postDone(res.ok, res.providerLabel, res.ok ? "" : res.errorMessage);
}

void LookupOrchestrator::triggerPreviewCard(std::function<void(BoundedTaskWorker::Task)> enqueueBg) {
    const AppConfig& cfg = *deps_.cfg;
    const auto disp = platform::getCursorDisplayInfo();

    CapturedImage cap;
    cap.cursorX = disp.cursor.x;
    cap.cursorY = disp.cursor.y;
    cap.dpi = disp.dpi;
    cap.monitorRect = disp.monitorRect;
    cap.workRect = disp.workRect;

    OcrHit hit;
    hit.found = true;
    hit.word = hit.rawToken = "ephemeral";
    hit.wordRect = { disp.cursor.x - 40, disp.cursor.y - 12, disp.cursor.x + 40, disp.cursor.y + 12 };
    hit.sentence = "The ephemeral beauty of the cherry blossoms fades within days.";

    DictEntry entry = deps_.dictMgr->lookup("ephemeral");
    if (!entry.found) {
        entry.found = true;
        entry.headword = "ephemeral";
        entry.phonetic = "\xC9\xAA\xCB\x88""fem\xC9\x99r\xC9\x99l";
        entry.tags = "GRE \xC2\xB7 TOEFL";
        entry.source = "ECDICT";
        entry.senses.push_back({ "adj.", "\xE7\x9F\xAD\xE6\x9A\x82\xE7\x9A\x84\xEF\xBC\x9B\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84\xEF\xBC\x9B\xE6\x9C\x9D\xE7\x94\x9F\xE6\x9A\xAE\xE6\xAD\xBB\xE7\x9A\x84", "" });
    }

    uint64_t reqId = ++currentReqId_;
    previewReqId_ = reqId;
    cancelActive();
    resetPrefetchState(true);
    if (cfg.highlightPickedWord) {
        WordBackdropStyle previewBg;
        previewBg.isDarkBackdrop = ui::resolveDarkTheme(cfg.theme);
        previewBg.luminance = previewBg.isDarkBackdrop ? 0.14f : 0.94f;
        WordHighlightAnchor previewAnchor;
        previewAnchor.enableContentWatch = false;
        deps_.wordHighlight->showWord(reqId, hit.wordRect, cap.dpi, cap.monitorRect,
                                      previewBg, WordContentSignature{}, previewAnchor,
                                      computeHighlightFadeInMs(cfg.holdMs, 0.0f, false), true);
    }
    deps_.popup->showOffline(reqId, entry, hit, cap, cfg, true);
    if (cfg.autoReadOnHover) deps_.popup->speakWord();

    enqueueBg([this, reqId](const std::atomic<bool>& stop) {
        for (int i = 0; i < 9; ++i) {
            if (stop.load(std::memory_order_acquire) || currentReqId_.load() != reqId) return;
            platform::sleepMs(50);
        }
        if (stop.load(std::memory_order_acquire) || currentReqId_.load() != reqId) return;
        auto payload = std::make_unique<AiPayload>();
        payload->requestId = reqId;
        payload->result.ok = true;
        payload->result.word = "ephemeral";
        payload->result.providerLabel = "Local VLM \xC2\xB7 Qwen3-VL";
        payload->result.contextMeaning = "\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84\xEF\xBC\x88\xE6\xAD\xA4\xE5\xA4\x84\xE5\xBD\xA2\xE5\xAE\xB9\xE6\xA8\xB1\xE8\x8A\xB1\xE8\x8A\xB1\xE6\x9C\x9F\xE6\x9E\x81\xE7\x9F\xAD\xE3\x80\x81\xE7\xA8\x8D\xE7\xBA\xB5\xE5\x8D\xB3\xE9\x80\x9D\xEF\xBC\x89";
        payload->result.sentence = highlightWordInSentence(
            "The ephemeral beauty of the cherry blossoms fades within days.", "ephemeral");
        payload->result.translation = parseHighlightMarkers(
            "\xE6\xA8\xB1\xE8\x8A\xB1[[\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D]]\xE7\x9A\x84\xE7\xBE\x8E\xE5\x9C\xA8\xE5\x87\xA0\xE5\xA4\xA9\xE5\x86\x85\xE4\xBE\xBF\xE4\xBC\x9A\xE6\xB6\x88\xE9\x80\x9D\xE3\x80\x82");
        payload->result.alignments = resolveWordAlignments(
            payload->result.sentence,
            payload->result.translation,
            {
                { "ephemeral", "\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D" },
                { "beauty", "\xE7\xBE\x8E" },
                { "cherry blossoms", "\xE6\xA8\xB1\xE8\x8A\xB1" },
                { "fades", "\xE6\xB6\x88\xE9\x80\x9D" },
                { "within days", "\xE5\x9C\xA8\xE5\x87\xA0\xE5\xA4\xA9\xE5\x86\x85" }
            });
        UiEvent ev;
        ev.kind = UiEvent::Kind::AiResult;
        ev.ai = std::move(payload);
        deps_.postUiEvent(std::move(ev));
    });
}

} // namespace hoverdict
