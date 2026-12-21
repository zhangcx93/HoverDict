#include "caption/caption_context.h"
#include "ai/ai_chat_transport.h"
#include "ai/model_manager.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/display.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <vector>

namespace hoverdict {

namespace {

bool isUsableContextReasonerConfig(const AppConfig& cfg,
                                   std::string& outEp,
                                   std::string& outModel,
                                   std::string& outKey) {
    outEp.clear();
    outModel.clear();
    outKey.clear();
    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) return false;
    if (prov == AiProvider::BuiltinLocal && trimAscii(cfg.ai.managedLlama.modelPath).empty()) return false;
    outEp = trimAscii(cfg.ai.effectivePrimaryEndpoint());
    outModel = trimAscii(cfg.ai.effectivePrimaryModel());
    outKey = trimAscii(cfg.ai.effectivePrimaryApiKey());
    if (outEp.empty() || outModel.empty() || isDedicatedMtModelName(outModel)) return false;

    // In hybrid cloud configs (e.g. Official Gemini where primary is `gemini-3.5-flash-lite`
    // and translateModel is `gemini-helium`), run the low-frequency background context reasoner
    // on the smarter non-lite multimodal model for higher screen OCR, language detection, and
    // homophone-audit accuracy without losing vision support.
    if (prov != AiProvider::BuiltinLocal &&
        toLowerAscii(outModel).find("lite") != std::string::npos) {
        const std::string trModel = trimAscii(cfg.ai.effectiveTranslateModel());
        const std::string trEp = trimAscii(cfg.ai.effectiveTranslateEndpoint());
        const std::string trKey = trimAscii(cfg.ai.effectiveTranslateApiKey());
        const std::string effTrEp = trEp.empty() ? outEp : trEp;
        const bool visionPreserved = !endpointModelSupportsVision(outEp, outModel) ||
                                     endpointModelSupportsVision(effTrEp, trModel);
        if (!trModel.empty() && !isDedicatedMtModelName(trModel) &&
            toLowerAscii(trModel).find("lite") == std::string::npos &&
            effTrEp == outEp && visionPreserved) {
            outModel = trModel;
            if (!trKey.empty()) outKey = trKey;
        }
    }
    return true;
}

} // namespace

CaptionContextAccumulator::CaptionContextAccumulator() {
    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
}

CaptionContextAccumulator::~CaptionContextAccumulator() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        exit_ = true;
        active_ = false;
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void CaptionContextAccumulator::attach(IScreenCapture* capture, PrepareLocalLlmFn prepareLocalLlm,
                                       RecentDialogueFn getRecentDialogue, LocalBusyFn isLocalBusy,
                                       ContextUpdatedFn onContextUpdated) {
    std::lock_guard<std::mutex> lk(mu_);
    capture_ = capture;
    prepareLocalLlm_ = std::move(prepareLocalLlm);
    getRecentDialogue_ = std::move(getRecentDialogue);
    isLocalBusy_ = std::move(isLocalBusy);
    onContextUpdated_ = std::move(onContextUpdated);
}

void CaptionContextAccumulator::resetWarmupTrackingLocked(uint64_t now, bool clearCtx,
                                                          bool clearWinCtx, bool resetRetries) {
    sessionStartedMs_ = now;
    lastRefreshMs_ = lastWindowProbeMs_ = 0;
    visualWarmupAttempted_ = speechWarmupCompleted_ = deepWarmupCompleted_ = false;
    lastSentFrameSig_ = CaptionFrameLumaSig{};
    if (clearCtx) ctx_ = CaptionSessionContext{};
    if (clearWinCtx) lastWindowCtx_ = ScreenContext{};
    if (resetRetries) { retryNotBeforeMs_ = 0; consecutiveFailures_ = 0; }
}

void CaptionContextAccumulator::startSession(uint64_t sessionGen, const AppConfig& cfg, AudioCaptureSource source) {
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
        sessionGen_ = sessionGen;
        cfgSnap_ = cfg;
        source_ = source;
        active_ = true;
        paused_ = false;
        pausedAtMs_ = lastSpeechMs_ = totalFinalizedSegments_ = segmentsAtLastRefresh_ = 0;
        resetWarmupTrackingLocked(now, true, true, true);
        if (!exit_ && !worker_.joinable()) worker_ = std::thread([this]() { workerLoop(); });
    }
    cv_.notify_one();
}

void CaptionContextAccumulator::stopSession(uint64_t newSessionGen) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        active_ = paused_ = false;
        sessionGen_ = newSessionGen;
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        ctx_ = CaptionSessionContext{};
        lastSentFrameSig_ = CaptionFrameLumaSig{};
        lastWindowCtx_ = ScreenContext{};
    }
    cv_.notify_all();
}

void CaptionContextAccumulator::setPaused(bool paused) {
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!active_ || paused_ == paused) return;
        paused_ = paused;
        if (paused) {
            pausedAtMs_ = now;
            if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        } else {
            cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
            if (pausedAtMs_ != 0 && now >= pausedAtMs_ && (now - pausedAtMs_) >= policy_.resumeRefreshPauseMs) {
                resetWarmupTrackingLocked(now, false, false, true);
            }
            pausedAtMs_ = 0;
        }
    }
    cv_.notify_one();
}

void CaptionContextAccumulator::setSource(AudioCaptureSource source) {
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (source_ == source) return;
        source_ = source;
        if (active_) {
            if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
            cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
            resetWarmupTrackingLocked(now, true, true, true);
            segmentsAtLastRefresh_ = totalFinalizedSegments_;
        }
    }
    cv_.notify_one();
}

void CaptionContextAccumulator::updateConfig(const AppConfig& cfg) {
    const uint64_t now = platform::monotonicMs();
    bool shouldWake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const AppConfig& prev = cfgSnap_;
        const bool backendChanged =
            (prev.targetLanguage != cfg.targetLanguage) ||
            (prev.ai.effectiveProvider() != cfg.ai.effectiveProvider()) ||
            (trimAscii(prev.ai.effectivePrimaryEndpoint()) != trimAscii(cfg.ai.effectivePrimaryEndpoint())) ||
            (trimAscii(prev.ai.effectivePrimaryModel()) != trimAscii(cfg.ai.effectivePrimaryModel())) ||
            (trimAscii(prev.ai.effectiveTranslateModel()) != trimAscii(cfg.ai.effectiveTranslateModel())) ||
            (trimAscii(prev.ai.effectivePrimaryApiKey()) != trimAscii(cfg.ai.effectivePrimaryApiKey())) ||
            (prev.ai.managedLlama.modelPath != cfg.ai.managedLlama.modelPath);
        const bool visionToggledOn = (!prev.ai.effectiveVisionEnabled() && cfg.ai.effectiveVisionEnabled());
        const bool posChanged = (prev.captionPosX != cfg.captionPosX || prev.captionPosY != cfg.captionPosY);

        cfgSnap_ = cfg;
        if (backendChanged) {
            retryNotBeforeMs_ = 0;
            consecutiveFailures_ = 0;
            if (active_) {
                if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
                cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
                resetWarmupTrackingLocked(now, true, false, true);
                segmentsAtLastRefresh_ = totalFinalizedSegments_;
                shouldWake = true;
            }
        } else if (visionToggledOn && active_) {
            visualWarmupAttempted_ = false;
            lastSentFrameSig_ = CaptionFrameLumaSig{};
            retryNotBeforeMs_ = 0;
            shouldWake = true;
        } else if (posChanged) {
            lastSentFrameSig_ = CaptionFrameLumaSig{};
        }
    }
    if (shouldWake) cv_.notify_one();
}

void CaptionContextAccumulator::clearContext() {
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
        totalFinalizedSegments_ = segmentsAtLastRefresh_ = 0;
        resetWarmupTrackingLocked(now, true, true, true);
    }
    cv_.notify_one();
}

void CaptionContextAccumulator::notifyFinalizedSegment(uint64_t sessionGen) {
    const uint64_t now = platform::monotonicMs();
    bool shouldWake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!active_ || paused_ || sessionGen != sessionGen_) return;
        if (lastSpeechMs_ != 0 && now >= lastSpeechMs_ && (now - lastSpeechMs_) >= policy_.idleResetGapMs) {
            resetWarmupTrackingLocked(now, true, true, false);
            segmentsAtLastRefresh_ = totalFinalizedSegments_;
        }
        lastSpeechMs_ = now;
        ++totalFinalizedSegments_;
        shouldWake = true;
    }
    if (shouldWake) cv_.notify_one();
}

CaptionSessionContext CaptionContextAccumulator::currentContext() const {
    std::lock_guard<std::mutex> lk(mu_);
    return ctx_;
}

void CaptionContextAccumulator::setPolicyForTests(const CaptionContextPolicy& policy) {
    { std::lock_guard<std::mutex> lk(mu_); policy_ = policy; }
    cv_.notify_one();
}

void CaptionContextAccumulator::setCaptureRectProviderForTests(std::function<RectI()> fn) {
    std::lock_guard<std::mutex> lk(mu_);
    testRectProvider_ = std::move(fn);
}

RectI CaptionContextAccumulator::resolveTargetMonitorRect(const AppConfig& cfg) const {
    std::function<RectI()> testRectFn;
    { std::lock_guard<std::mutex> lk(mu_); testRectFn = testRectProvider_; }
    if (testRectFn) return testRectFn();
    if (cfg.captionPosX > -99999 && cfg.captionPosY > -99999) {
        const auto disp = platform::getDisplayInfoAtPoint({ cfg.captionPosX + 40, cfg.captionPosY + 40 });
        if (!disp.monitorRect.empty()) return disp.monitorRect;
    }
    return platform::getCursorDisplayInfo().monitorRect;
}

bool CaptionContextAccumulator::captureSceneAndSignature(const AppConfig& cfg, bool isLocal, bool encodeJpeg,
                                                         const CaptionContextPolicy& pol,
                                                         CaptionFrameLumaSig& inOutLastSig,
                                                         std::vector<uint8_t>& outJpeg,
                                                         ScreenContext& outScreenCtx, float& outMad) const {
    outJpeg.clear();
    outScreenCtx = ScreenContext{};
    outMad = 255.0f;
    IScreenCapture* cap = nullptr;
    { std::lock_guard<std::mutex> lk(mu_); cap = capture_; }
    if (!cap) return false;
    const RectI monRect = resolveTargetMonitorRect(cfg);
    if (monRect.empty()) return false;

    CapturedImage img;
    if (!cap->captureSceneExcludingOverlays(monRect, img, !cfg.captionTransparent) || !img.valid()) return false;
    if (!isCaptionIgnoredWindowContext(img.context)) outScreenCtx = img.context;
    if (!encodeJpeg) return false;

    const CaptionFrameLumaSig sig = computeFrameLumaSignature(img);
    if (!sig.valid || sig.mostlyBlack) return false;
    if (inOutLastSig.valid) {
        outMad = computeFrameLumaMad(sig, inOutLastSig);
        if (outMad < pol.staticFrameMadThreshold) return false;
    }
    const int maxW = isLocal ? pol.localMaxImgW : pol.cloudMaxImgW;
    const int maxH = isLocal ? pol.localMaxImgH : pol.cloudMaxImgH;
    const int jpegQ = isLocal ? pol.localJpegQuality : pol.cloudJpegQuality;
    if (!IScreenCapture::encodeRegionJpeg(img, outJpeg, maxW, maxH, jpegQ) || outJpeg.empty()) {
        outJpeg.clear();
        return false;
    }
    inOutLastSig = sig;
    return true;
}

void CaptionContextAccumulator::workerLoop() {
    platform::ScopedThreadInit comInit(/*comMta=*/true);
    platform::setCurrentThreadLowPriority();

    while (true) {
        RefreshReason reason = RefreshReason::None;
        uint64_t gen = 0, segsSnapshot = 0, lastRefreshSnap = 0;
        AppConfig cfg;
        AudioCaptureSource src = AudioCaptureSource::System;
        CaptionContextPolicy pol;
        CaptionSessionContext prevCtx;
        CaptionFrameLumaSig lastSig;
        ScreenContext prevWinCtx;
        std::shared_ptr<std::atomic<bool>> cancel;
        PrepareLocalLlmFn prepLocal;
        RecentDialogueFn getDialogue;
        LocalBusyFn isLocalBusy;
        ContextUpdatedFn onUpdated;
        std::string ep, model, apiKey;

        {
            std::unique_lock<std::mutex> lk(mu_);
            while (true) {
                if (exit_) return;
                if (!active_ || paused_ || !isUsableContextReasonerConfig(cfgSnap_, ep, model, apiKey)) {
                    cv_.wait(lk);
                    continue;
                }

                const uint64_t now = platform::monotonicMs();
                const bool isLocal = ai_detail::isLocalEndpointUrl(ep);
                const bool hasCapture = (source_ != AudioCaptureSource::Microphone) && (capture_ != nullptr);
                const bool canVision = hasCapture && cfgSnap_.ai.effectiveVisionEnabled() &&
                                       endpointModelSupportsVision(ep, model);

                uint64_t waitMs = 60000ULL;
                if (retryNotBeforeMs_ > now) {
                    waitMs = retryNotBeforeMs_ - now;
                } else {
                    const uint64_t newSegs = (totalFinalizedSegments_ >= segmentsAtLastRefresh_)
                        ? (totalFinalizedSegments_ - segmentsAtLastRefresh_) : 0;

                    if (!visualWarmupAttempted_ && canVision) {
                        const uint64_t due = sessionStartedMs_ + policy_.startupWarmupDelayMs;
                        if (now >= due) reason = RefreshReason::VisualWarmup;
                        else waitMs = std::min(waitMs, due - now);
                    }
                    if (reason == RefreshReason::None && !speechWarmupCompleted_ &&
                        totalFinalizedSegments_ >= policy_.speechWarmupMinSegments) {
                        const uint64_t due = (lastRefreshMs_ > 0)
                            ? (lastRefreshMs_ + policy_.speechWarmupMinGapMs) : sessionStartedMs_;
                        if (now >= due) reason = RefreshReason::SpeechWarmup;
                        else waitMs = std::min(waitMs, due - now);
                    }
                    if (reason == RefreshReason::None && speechWarmupCompleted_ && !deepWarmupCompleted_ &&
                        totalFinalizedSegments_ >= policy_.deepWarmupMinSegments && newSegs >= 2) {
                        const uint64_t due = lastRefreshMs_ + policy_.deepWarmupMinGapMs;
                        if (now >= due) reason = RefreshReason::DeepWarmup;
                        else waitMs = std::min(waitMs, due - now);
                    }
                    if (reason == RefreshReason::None && speechWarmupCompleted_ &&
                        newSegs >= policy_.steadyMinNewSegments) {
                        const uint64_t due = lastRefreshMs_ +
                            (isLocal ? policy_.steadyIntervalLocalMs : policy_.steadyIntervalCloudMs);
                        if (now >= due) reason = RefreshReason::PeriodicRefresh;
                        else waitMs = std::min(waitMs, due - now);
                    }
                    if (reason == RefreshReason::None && hasCapture && speechWarmupCompleted_ &&
                        newSegs >= 1 && policy_.windowSwitchProbeMs > 0) {
                        const uint64_t due = std::max(lastRefreshMs_, lastWindowProbeMs_) + policy_.windowSwitchProbeMs;
                        if (now >= due) reason = RefreshReason::WindowSwitchProbe;
                        else waitMs = std::min(waitMs, due - now);
                    }
                }

                if (reason != RefreshReason::None) {
                    gen = sessionGen_; segsSnapshot = totalFinalizedSegments_; lastRefreshSnap = lastRefreshMs_;
                    cfg = cfgSnap_; src = source_; pol = policy_;
                    prevCtx = ctx_; lastSig = lastSentFrameSig_; prevWinCtx = lastWindowCtx_;
                    cancel = cancelFlag_; prepLocal = prepareLocalLlm_;
                    getDialogue = getRecentDialogue_; isLocalBusy = isLocalBusy_; onUpdated = onContextUpdated_;
                    break;
                }
                cv_.wait_for(lk, std::chrono::milliseconds(std::min<uint64_t>(waitMs, 5000ULL)));
            }
        }

        if (!cancel || cancel->load(std::memory_order_acquire)) continue;
        const bool isLocal = ai_detail::isLocalEndpointUrl(ep);
        if (isLocal && isLocalBusy && isLocalBusy()) {
            std::lock_guard<std::mutex> lk(mu_);
            if (gen == sessionGen_) retryNotBeforeMs_ = platform::monotonicMs() + pol.localBusyDeferMs;
            continue;
        }

        std::shared_ptr<void> localGuard;
        if (cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal && prepLocal) {
            std::string wakeErr;
            if (!prepLocal(cfg, cancel.get(), localGuard, wakeErr)) {
                std::lock_guard<std::mutex> lk(mu_);
                if (gen == sessionGen_) retryNotBeforeMs_ = platform::monotonicMs() + 10000ULL;
                continue;
            }
        }
        if (cancel->load(std::memory_order_acquire)) continue;

        const bool canCaptureWindowOrScene = (src != AudioCaptureSource::Microphone);
        const bool allowScreenshot = canCaptureWindowOrScene && cfg.ai.effectiveVisionEnabled() &&
                                     endpointModelSupportsVision(ep, model);
        std::vector<uint8_t> jpeg;
        ScreenContext curWinCtx;
        float frameMad = 255.0f;
        CaptionFrameLumaSig candidateSig = lastSig;
        const bool deferProbeJpeg = (reason == RefreshReason::WindowSwitchProbe);
        bool hasScreenshot = false;
        if (deferProbeJpeg && canCaptureWindowOrScene) {
            bool probedMeta = false;
            IScreenCapture* capPtr = nullptr;
            { std::lock_guard<std::mutex> lk(mu_); capPtr = capture_; }
            if (capPtr) {
                const RectI monRect = resolveTargetMonitorRect(cfg);
                ScreenContext probed;
                if (!monRect.empty() && capPtr->querySceneWindowContextExcludingOverlays(monRect, probed)) {
                    probedMeta = true;
                    if (!isCaptionIgnoredWindowContext(probed)) curWinCtx = std::move(probed);
                }
            }
            if (!probedMeta) {
                captureSceneAndSignature(cfg, isLocal, /*encodeJpeg=*/false, pol, candidateSig, jpeg, curWinCtx, frameMad);
            }
        } else if (canCaptureWindowOrScene) {
            hasScreenshot = captureSceneAndSignature(
                cfg, isLocal, /*encodeJpeg=*/allowScreenshot, pol, candidateSig, jpeg, curWinCtx, frameMad);
        }

        const bool windowSwitched = hasCaptionWindowTopicSwitched(prevWinCtx, curWinCtx);
        const std::string prevProc = toLowerAscii(trimAscii(prevWinCtx.processName));
        const std::string curProc = toLowerAscii(trimAscii(curWinCtx.processName));
        // Same-app media/tab title change (e.g. Chrome YouTube Video A -> Video B) is a high-confidence
        // topic switch; cross-app Alt-Tab (e.g. Chrome -> IDE/chat while video keeps playing) must NOT
        // blindly wipe prior context or churn local GPU on rapid focus changes.
        const bool crossAppSwitch = windowSwitched && !prevProc.empty() && !curProc.empty() && (prevProc != curProc);
        const bool hardWipePrior = windowSwitched && !crossAppSwitch;

        if (deferProbeJpeg) {
            const uint64_t nowProbe = platform::monotonicMs();
            const bool crossAppCooldown =
                crossAppSwitch && pol.windowSwitchProbeMs >= 1000ULL &&
                lastRefreshSnap > 0 && nowProbe < lastRefreshSnap + 35000ULL;
            if (!windowSwitched || crossAppCooldown) {
                std::lock_guard<std::mutex> lk(mu_);
                if (gen == sessionGen_) {
                    lastWindowProbeMs_ = nowProbe;
                    if (!windowSwitched && !isCaptionIgnoredWindowContext(curWinCtx)) lastWindowCtx_ = curWinCtx;
                }
                continue;
            }
            if (allowScreenshot) {
                hasScreenshot = captureSceneAndSignature(
                    cfg, isLocal, /*encodeJpeg=*/true, pol, candidateSig, jpeg, curWinCtx, frameMad);
            }
        }

        const std::string windowContextLine = formatCaptionWindowContextLine(
            !isCaptionIgnoredWindowContext(curWinCtx) ? curWinCtx : prevWinCtx);
        const std::string recentDialogue = getDialogue ? trimAscii(getDialogue()) : std::string{};
        if (!hasScreenshot && recentDialogue.empty() && windowContextLine.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            if (gen == sessionGen_) {
                if (reason == RefreshReason::VisualWarmup) visualWarmupAttempted_ = true;
                retryNotBeforeMs_ = platform::monotonicMs() + 1500ULL;
            }
            continue;
        }
        if (cancel->load(std::memory_order_acquire)) continue;

        const bool isHeliumCtx = !isLocal && ai_detail::isGeminiHeliumModel(model);
        ai_detail::ChatCallRequest req;
        req.endpoint = ep; req.model = model; req.apiKey = apiKey;
        req.maxTokens = isLocal ? 260 : 640; req.timeoutMs = 12000;
        req.cancelFlag = cancel.get(); req.schema = ai_detail::AiJsonSchemaKind::None;
        req.allowLocalTransientRetry = false; req.preferLowThinking = !isLocal && !isHeliumCtx;
        req.allowHedge = false;
        if (hasScreenshot) { req.jpegImage = &jpeg; req.imageDetail = (isLocal || isHeliumCtx) ? "low" : "medium"; }
        buildCaptionContextReasonerPrompts(cfg.targetLanguage, hardWipePrior ? CaptionSessionContext{} : prevCtx,
                                           recentDialogue, hasScreenshot, req.systemPrompt, req.userText, windowContextLine);

        const uint64_t t0 = platform::monotonicMs();
        ai_detail::ChatCallResponse resp = ai_detail::executeChatCompletion(req);
        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        if (cancel->load(std::memory_order_acquire)) continue;

        CaptionSessionContext parsed;
        const bool parsedOk = resp.ok && parseCaptionContextReply(resp.assistantText, parsed);

        CaptionSessionContext published;
        bool shouldNotify = false;
        const uint64_t nowDone = platform::monotonicMs();
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!active_ || paused_ || gen != sessionGen_) continue;

            if (reason == RefreshReason::VisualWarmup || hasScreenshot) visualWarmupAttempted_ = true;
            lastWindowProbeMs_ = nowDone;

            if (parsedOk) {
                CaptionSessionContext merged = mergeCaptionContextTurn(ctx_, parsed, hasScreenshot, hardWipePrior);
                merged.revision = ctx_.revision + 1;
                merged.updatedAtMs = nowDone;
                ctx_ = merged;
                published = merged;
                shouldNotify = true;
                lastRefreshMs_ = nowDone;
                segmentsAtLastRefresh_ = segsSnapshot;
                consecutiveFailures_ = 0;
                retryNotBeforeMs_ = 0;
                if (hasScreenshot) lastSentFrameSig_ = candidateSig;
                if (!isCaptionIgnoredWindowContext(curWinCtx)) lastWindowCtx_ = curWinCtx;
                if (reason != RefreshReason::VisualWarmup) speechWarmupCompleted_ = true;
                if (reason == RefreshReason::DeepWarmup || reason == RefreshReason::PeriodicRefresh ||
                    reason == RefreshReason::WindowSwitchProbe) {
                    deepWarmupCompleted_ = true;
                }
                const char* tag = (reason == RefreshReason::VisualWarmup)      ? "visual-warmup"
                                : (reason == RefreshReason::SpeechWarmup)      ? "speech-warmup"
                                : (reason == RefreshReason::DeepWarmup)        ? "deep-warmup"
                                : (reason == RefreshReason::WindowSwitchProbe) ? "window-switch" : "periodic";
                std::string langLog;
                for (size_t li = 0; li < merged.languageCodes.size(); ++li) {
                    if (li > 0) langLog += ",";
                    langLog += merged.languageCodes[li];
                }
                logInfo(std::string("LiveCaption [Context ") + tag + (hasScreenshot ? " +img" : " text") +
                        " rev=" + std::to_string(merged.revision) + "] " + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")) +
                        (langLog.empty() ? "" : (" lang=[" + langLog + "]")) +
                        " topic=\"" + merged.topic + "\"" +
                        (merged.glossary.empty() ? "" : (" glossary=\"" + merged.glossary + "\"")));
            } else {
                ++consecutiveFailures_;
                const uint64_t backoffMs = std::min<uint64_t>(
                    180000ULL, 15000ULL << std::min(consecutiveFailures_ - 1, 4));
                retryNotBeforeMs_ = nowDone + backoffMs;
                if (!resp.error.empty() && resp.error != "Cancelled") {
                    logWarn("LiveCaption [Context] refresh failed in " + std::to_string(elapsedMs) +
                            "ms (retry in " + std::to_string(backoffMs / 1000ULL) + "s): " + resp.error);
                }
            }
        }

        if (shouldNotify && onUpdated) onUpdated(gen, published);
    }
}

} // namespace hoverdict
