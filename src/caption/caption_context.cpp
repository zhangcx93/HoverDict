#include "caption/caption_context.h"
#include "ai/ai_chat_transport.h"
#include "ai/model_manager.h"
#include "caption/caption_translator.h"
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
        active_ = paused_ = false;
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
    }
    cv_.notify_all();
    shutdownBlocking();
    if (worker_.joinable()) worker_.join();
}

void CaptionContextAccumulator::ensureWorkerStartedLocked() {
    if (exit_ || workerRunning_ || !active_ || paused_) return;
    std::string ep, model, key;
    if (!isUsableContextReasonerConfig(cfgSnap_, ep, model, key)) return;
    if (worker_.joinable()) retiredWorkers_.push_back(std::move(worker_));
    workerRunning_ = true;
    worker_ = std::thread([this]() { workerLoop(); });
}

void CaptionContextAccumulator::reapRetiredThreads() {
    reapRetiredCaptionThreads(mu_, retiredWorkers_);
}

bool CaptionContextAccumulator::hasLiveWorkers() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workerRunning_;
}

bool CaptionContextAccumulator::hasUnreapedWorkers() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !retiredWorkers_.empty();
}

void CaptionContextAccumulator::setOnWorkerRetired(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(mu_);
    onWorkerRetired_ = std::move(fn);
}

void CaptionContextAccumulator::shutdownBlocking() {
    {
        std::unique_lock<std::mutex> lk(mu_);
        active_ = paused_ = false;
        if (cancelFlag_) cancelFlag_->store(true, std::memory_order_release);
        cv_.notify_all();
        retiredCv_.wait(lk, [&]() { return !workerRunning_; });
    }
    reapRetiredThreads();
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
    visualWarmupAttempted_ = speechWarmupCompleted_ = false;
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
        ensureWorkerStartedLocked();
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
            ensureWorkerStartedLocked();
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
                ensureWorkerStartedLocked();
                shouldWake = true;
            }
        } else if (visionToggledOn && active_) {
            visualWarmupAttempted_ = false;
            lastSentFrameSig_ = CaptionFrameLumaSig{};
            retryNotBeforeMs_ = 0;
            ensureWorkerStartedLocked();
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
    bool notifyCleared = false;
    ContextUpdatedFn onUpdated;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!active_ || paused_ || sessionGen != sessionGen_) return;
        if (lastSpeechMs_ != 0 && now >= lastSpeechMs_ && (now - lastSpeechMs_) >= policy_.idleResetGapMs) {
            const bool hadCtx = !ctx_.empty();
            resetWarmupTrackingLocked(now, true, true, false);
            segmentsAtLastRefresh_ = totalFinalizedSegments_;
            if (hadCtx) { notifyCleared = true; onUpdated = onContextUpdated_; }
        }
        lastSpeechMs_ = now;
        ++totalFinalizedSegments_;
        shouldWake = true;
    }
    if (notifyCleared && onUpdated) onUpdated(sessionGen, CaptionSessionContext{});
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
                if (exit_ || !active_ || !isUsableContextReasonerConfig(cfgSnap_, ep, model, apiKey)) {
                    workerRunning_ = false;
                    if (worker_.joinable()) retiredWorkers_.push_back(std::move(worker_));
                    retiredCv_.notify_all();
                    auto onRetire = onWorkerRetired_;
                    lk.unlock();
                    if (onRetire) onRetire();
                    return;
                }
                if (paused_) {
                    debugWaitingUnbounded_.store(true, std::memory_order_release);
                    cv_.wait(lk);
                    debugWaitingUnbounded_.store(false, std::memory_order_release);
                    debugWakeCount_.fetch_add(1, std::memory_order_acq_rel);
                    continue;
                }

                const uint64_t now = platform::monotonicMs();
                const AiProvider snapProv = cfgSnap_.ai.effectiveProvider();
                const bool isLocal = ai_detail::isLocalEndpointUrl(ep) ||
                                     snapProv == AiProvider::BuiltinLocal ||
                                     snapProv == AiProvider::ExternalLocal;
                const bool hasCapture = (source_ != AudioCaptureSource::Microphone) && (capture_ != nullptr);
                const bool canVision = hasCapture && cfgSnap_.ai.effectiveVisionEnabled() &&
                                       endpointModelSupportsVision(ep, model);

                uint64_t waitMs = 60000ULL;
                bool hasDeadline = false;
                if (retryNotBeforeMs_ > now) {
                    waitMs = retryNotBeforeMs_ - now;
                    hasDeadline = true;
                } else {
                    const uint64_t newSegs = (totalFinalizedSegments_ >= segmentsAtLastRefresh_)
                        ? (totalFinalizedSegments_ - segmentsAtLastRefresh_) : 0;

                    if (!visualWarmupAttempted_ && canVision) {
                        const uint64_t due = sessionStartedMs_ + policy_.startupWarmupDelayMs;
                        if (now >= due) reason = RefreshReason::VisualWarmup;
                        else { waitMs = std::min(waitMs, due - now); hasDeadline = true; }
                    }
                    if (reason == RefreshReason::None && !speechWarmupCompleted_ &&
                        totalFinalizedSegments_ >= policy_.speechWarmupMinSegments) {
                        const uint64_t due = (lastRefreshMs_ > 0)
                            ? (lastRefreshMs_ + policy_.speechWarmupMinGapMs) : sessionStartedMs_;
                        if (now >= due) reason = RefreshReason::SpeechWarmup;
                        else { waitMs = std::min(waitMs, due - now); hasDeadline = true; }
                    }
                    if (reason == RefreshReason::None && speechWarmupCompleted_ &&
                        newSegs >= policy_.steadyMinNewSegments) {
                        const uint64_t due = lastRefreshMs_ +
                            (isLocal ? policy_.steadyIntervalLocalMs : policy_.steadyIntervalCloudMs);
                        if (now >= due) reason = RefreshReason::PeriodicRefresh;
                        else { waitMs = std::min(waitMs, due - now); hasDeadline = true; }
                    }
                    if (reason == RefreshReason::None && hasCapture && speechWarmupCompleted_ &&
                        newSegs >= 1 && policy_.windowSwitchProbeMs > 0) {
                        const uint64_t due = std::max(lastRefreshMs_, lastWindowProbeMs_) + policy_.windowSwitchProbeMs;
                        if (now >= due) reason = RefreshReason::WindowSwitchProbe;
                        else { waitMs = std::min(waitMs, due - now); hasDeadline = true; }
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
                if (hasDeadline) {
                    cv_.wait_for(lk, std::chrono::milliseconds(waitMs));
                } else {
                    debugWaitingUnbounded_.store(true, std::memory_order_release);
                    cv_.wait(lk);
                    debugWaitingUnbounded_.store(false, std::memory_order_release);
                }
                debugWakeCount_.fetch_add(1, std::memory_order_acq_rel);
            }
        }

        if (!cancel || cancel->load(std::memory_order_acquire)) continue;
        const AiProvider effProv = cfg.ai.effectiveProvider();
        const bool isLocal = ai_detail::isLocalEndpointUrl(ep) ||
                             effProv == AiProvider::BuiltinLocal ||
                             effProv == AiProvider::ExternalLocal;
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
                // Capture into a separate temp `capWinCtx` so a failed screenshot capture never wipes `curWinCtx` back to `prevWinCtx`!
                ScreenContext capWinCtx;
                hasScreenshot = captureSceneAndSignature(
                    cfg, isLocal, /*encodeJpeg=*/true, pol, candidateSig, jpeg, capWinCtx, frameMad);
                if (!isCaptionIgnoredWindowContext(capWinCtx)) curWinCtx = std::move(capWinCtx);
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
        // On Gemini Helium Vision calls, `AiJsonSchemaKind::GenericJson` emits `responseMimeType: "application/json"`
        // (without `responseSchema`), suppressing 140-500 hidden vision thinking tokens!
        const bool useHeliumJson = isHeliumCtx && hasScreenshot;
        ai_detail::ChatCallRequest req;
        req.endpoint = ep; req.model = model; req.apiKey = apiKey;
        req.maxTokens = isLocal ? 260 : 640; req.timeoutMs = 12000;
        req.cancelFlag = cancel.get();
        req.schema = useHeliumJson ? ai_detail::AiJsonSchemaKind::GenericJson : ai_detail::AiJsonSchemaKind::None;
        req.allowLocalTransientRetry = false;
        req.preferLowThinking = false;
        req.allowHedge = false;
        if (hasScreenshot) { req.jpegImage = &jpeg; req.imageDetail = (isLocal || isHeliumCtx) ? "low" : "medium"; }
        buildCaptionContextReasonerPrompts(cfg.targetLanguage, hardWipePrior ? CaptionSessionContext{} : prevCtx,
                                           recentDialogue, hasScreenshot, req.systemPrompt, req.userText,
                                           windowContextLine, useHeliumJson);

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

            lastWindowProbeMs_ = nowDone;
            if (parsedOk) {
                if (reason == RefreshReason::VisualWarmup || hasScreenshot) visualWarmupAttempted_ = true;
                parsed.speechGrounded = !recentDialogue.empty();
                CaptionSessionContext merged = mergeCaptionContextTurn(ctx_, parsed, hasScreenshot, hardWipePrior, recentDialogue);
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
                const char* tag = (reason == RefreshReason::VisualWarmup)      ? "visual-warmup"
                                : (reason == RefreshReason::SpeechWarmup)      ? "speech-warmup"
                                : (reason == RefreshReason::WindowSwitchProbe) ? "window-switch" : "periodic";
                logInfo(std::string("LiveCaption [Context ") + tag + (hasScreenshot ? " +img" : " text") +
                        " rev=" + std::to_string(merged.revision) + "] " + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")) +
                        " topic=\"" + merged.topic + "\"" +
                        (merged.glossary.empty() ? "" : (" glossary=\"" + merged.glossary + "\"")));
            } else {
                ++consecutiveFailures_;
                // Only permanently skip startup visual warmup after repeated failures (retry transient 503/timeout!).
                if (reason == RefreshReason::VisualWarmup && consecutiveFailures_ >= 3) {
                    visualWarmupAttempted_ = true;
                }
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
