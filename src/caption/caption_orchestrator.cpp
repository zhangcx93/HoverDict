#include "caption/caption_orchestrator.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

bool isRealtimeRouteKind(CaptionRouteKind k) {
    return k == CaptionRouteKind::RealtimeGeminiLive || k == CaptionRouteKind::RealtimeOpenAi;
}

bool isLocalFallbackRouteKind(CaptionRouteKind k) {
    return k == CaptionRouteKind::SinglePassLocalOmni || k == CaptionRouteKind::TwoStageLocalSpeech;
}

size_t countSpeechUnits(const std::string& text) {
    if (text.empty()) return 0;
    if (isCjkDominantUtf8(text)) {
        size_t cps = 0, i = 0;
        while (i < text.size()) { if (decodeUtf8Codepoint(text, i) > 0x20u) ++cps; }
        return cps;
    }
    size_t words = 0;
    bool inWord = false;
    for (char c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') inWord = false;
        else if (!inWord) { inWord = true; ++words; }
    }
    return words;
}

bool endsWithClauseBoundaryPunct(const std::string& s) {
    const std::string t = trimAscii(s);
    if (t.empty()) return false;
    const char c = t.back();
    if (c == ',' || c == ';' || c == ':' || c == '.' || c == '?' || c == '!') return true;
    for (const char* p : { "\xEF\xBC\x8C", "\xE3\x80\x81", "\xEF\xBC\x9B", "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81" }) {
        const size_t n = std::strlen(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

} // namespace

CaptionOrchestrator::CaptionOrchestrator() {
    sessionCancel_ = std::make_shared<std::atomic<bool>>(false);
    ctrlWorker_ = std::thread([this]() { ctrlWorkerLoop(); });
    fallbackWorkers_[0] = std::thread([this]() { fallbackWorkerLoop(0); });
    fallbackWorkers_[1] = std::thread([this]() { fallbackWorkerLoop(1); });
}

CaptionOrchestrator::~CaptionOrchestrator() {
    shutdownBlocking();
    {
        std::lock_guard<std::mutex> clk(ctrlMu_);
        ctrlExit_ = true;
    }
    ctrlCv_.notify_all();
    if (ctrlWorker_.joinable()) ctrlWorker_.join();

    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        workerExit_ = true;
    }
    queueCv_.notify_all();
    for (auto& w : fallbackWorkers_) {
        if (w.joinable()) w.join();
    }
}

void CaptionOrchestrator::attach(ModelManager* modelMgr,
                                 PrepareLocalLlmFn prepareLocalLlm,
                                 SnapshotUpdatedFn onUpdated) {
    std::lock_guard<std::mutex> lk(stateMu_);
    modelMgr_ = modelMgr;
    prepareLocalLlm_ = std::move(prepareLocalLlm);
    onUpdated_ = std::move(onUpdated);
    configureTranslationPoolLocked();
}

void CaptionOrchestrator::configureTranslationPoolLocked() {
    CaptionTranslateCallbacks tcbs;
    tcbs.prepareLocalLlm = prepareLocalLlm_;
    tcbs.onPartial = [this](uint64_t sessGen, uint64_t segId, const std::string& partialTrans, bool /*isFinalJob*/) {
        if (sessGen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            warmingUp_ = false;
            changed = reconciler_.updateSegmentTranslation(segId, partialTrans, /*isFinalTranslation=*/false,
                                                           platform::monotonicMs());
        }
        if (changed) notifyUpdatedThrottled(16ULL);
    };
    tcbs.onFinished = [this](uint64_t sessGen, uint64_t segId, bool ok, const std::string& finalTrans,
                             bool isFinalJob, const std::string& err) {
        if (sessGen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            warmingUp_ = false;
            if (ok && !finalTrans.empty()) {
                changed = reconciler_.updateSegmentTranslation(segId, finalTrans, /*isFinalTranslation=*/isFinalJob,
                                                               platform::monotonicMs());
            } else if (ok) {
                reconciler_.clearSegmentTranslationAndFinish(segId);
                changed = true;
            } else if (isFinalJob) {
                reconciler_.markSegmentTranslationDone(segId);
                changed = true;
                if (!err.empty() && err != "Cancelled") {
                    isErrorStatus_ = true;
                    statusText_ = err;
                }
            }
        }
        transcribing_.store(translationPool_.hasActiveWork() || fallbackInFlight_.load(std::memory_order_acquire) > 0,
                            std::memory_order_release);
        if (changed) notifyUpdated();
    };
    translationPool_.configure(cfgSnap_, std::move(tcbs));
}

CaptionTranslateTarget CaptionOrchestrator::buildTranslateTarget(const AppConfig& cfg,
                                                                 const ResolvedCaptionRoute& route) const {
    CaptionTranslateTarget t;
    t.endpoint = route.translateEndpoint;
    t.model = route.translateModel;
    t.fallbackModel = route.translateFallbackModel;
    t.apiKey = route.translateApiKey;
    t.isDedicatedMt = route.translateIsDedicatedMt;
    t.isBuiltinLocal = (cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal);
    t.targetLanguage = cfg.targetLanguage;
    t.sourceLanguages = cfg.sourceLanguages;
    return t;
}

std::string CaptionOrchestrator::defaultListeningStatusText(const AppConfig& cfg,
                                                            AudioCaptureSource src,
                                                            bool isPaused) const {
    const UiLang lang = resolveUiLanguage(cfg.uiLanguage);
    if (isPaused) return std::string(trUtf8(lang, StrId::CapStatusPaused));
    switch (src) {
        case AudioCaptureSource::Microphone: return std::string(trUtf8(lang, StrId::CapStatusListeningMic));
        case AudioCaptureSource::Both:       return std::string(trUtf8(lang, StrId::CapStatusListeningBoth));
        case AudioCaptureSource::System:
        default:                             return std::string(trUtf8(lang, StrId::CapStatusListeningSys));
    }
}

uint64_t CaptionOrchestrator::signalCtrlWorker() {
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> clk(ctrlMu_);
        seq = ++ctrlReqSeq_;
    }
    ctrlCv_.notify_one();
    return seq;
}

void CaptionOrchestrator::notifyUpdated() {
    SnapshotUpdatedFn cb;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        lastUiNotifyMs_ = platform::monotonicMs();
        cb = onUpdated_;
    }
    if (cb) cb();
}

void CaptionOrchestrator::notifyUpdatedThrottled(uint64_t minIntervalMs) {
    SnapshotUpdatedFn cb;
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (lastUiNotifyMs_ != 0 && now >= lastUiNotifyMs_ && (now - lastUiNotifyMs_) < minIntervalMs) {
            return;
        }
        lastUiNotifyMs_ = now;
        cb = onUpdated_;
    }
    if (cb) cb();
}

bool CaptionOrchestrator::shouldSubmitSpeculativeLocked(uint64_t segId, const std::string& text, uint64_t nowMs) {
    const bool cjk = isCjkDominantUtf8(text);
    const bool transOnly = (static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire)) ==
                            CaptionDisplayMode::TranslationOnly);
    const size_t units = countSpeechUnits(text);
    const size_t minStart = cjk ? (transOnly ? 6u : 8u) : (transOnly ? 3u : 4u);
    const size_t minStep  = cjk ? 11u : 7u;
    if (units < minStart) return false;

    auto& st = specStateBySeg_[segId];
    if (st.lastText == text) return false;

    const bool firstForSeg = (st.lastSubmitMs == 0);
    const bool grewEnough = (units >= st.lastUnits + minStep);
    const bool hitClausePunct = endsWithClauseBoundaryPunct(text) && (units >= st.lastUnits + (cjk ? 5u : 4u));
    const uint64_t timerGapMs = transOnly ? 950ULL : 1350ULL;
    const bool timerElapsed = (nowMs >= st.lastSubmitMs + timerGapMs) && (units >= st.lastUnits + (cjk ? 5u : 4u));

    if (!firstForSeg && !grewEnough && !hitClausePunct && !timerElapsed) {
        return false;
    }

    st.lastUnits = units;
    st.lastSubmitMs = nowMs;
    st.lastText = text;
    if (specStateBySeg_.size() > 64) {
        uint64_t keepFrom = (segId > 32) ? (segId - 32) : 0;
        for (auto it = specStateBySeg_.begin(); it != specStateBySeg_.end(); ) {
            if (it->first < keepFrom) it = specStateBySeg_.erase(it);
            else ++it;
        }
    }
    return true;
}

void CaptionOrchestrator::submitTranslationActions(uint64_t gen,
                                                   const AppConfig& cfg,
                                                   const ResolvedCaptionRoute& route,
                                                   CaptionDisplayMode mode,
                                                   const std::vector<RealtimeSegmentAction>& actions) {
    if (mode == CaptionDisplayMode::OriginalOnly) return;
    if (route.translateEndpoint.empty() || route.translateModel.empty()) return;

    const CaptionTranslateTarget target = buildTranslateTarget(cfg, route);
    const std::string effTargetLang = target.targetLanguage.empty() ? "Simplified Chinese" : target.targetLanguage;
    const uint64_t nowMs = platform::monotonicMs();
    bool clearedPureTarget = false;

    for (const auto& act : actions) {
        if (act.segId == 0 || act.original.empty()) continue;
        if (captionTextAlreadyPureTargetLang(act.original, effTargetLang)) {
            std::lock_guard<std::mutex> lk(stateMu_);
            specStateBySeg_.erase(act.segId);
            reconciler_.clearSegmentTranslationAndFinish(act.segId);
            clearedPureTarget = true;
            continue;
        }
        if (!act.isFinal) {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (!shouldSubmitSpeculativeLocked(act.segId, act.original, nowMs)) continue;
        } else {
            std::lock_guard<std::mutex> lk(stateMu_);
            specStateBySeg_.erase(act.segId);
        }

        CaptionTranslateJob job;
        job.segId = act.segId;
        job.sessionGen = gen;
        job.originalText = act.original;
        job.priorContextSentence = act.priorContext;
        job.existingTranslationDraft = act.existingTranslation;
        job.isFinal = act.isFinal;
        job.target = target;
        translationPool_.submit(std::move(job));
        transcribing_.store(true, std::memory_order_release);
    }
    if (clearedPureTarget) notifyUpdated();
}

void CaptionOrchestrator::handleRealtimeInterim(uint64_t gen, const std::string& interimText) {
    if (gen != sessionGen_.load(std::memory_order_acquire) ||
        !active_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) return;
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    const bool expectTrans = (mode != CaptionDisplayMode::OriginalOnly);

    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> actions;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfg = cfgSnap_;
        route = cachedRoute_;
        warmingUp_ = false;
        isErrorStatus_ = false;
        changed = reconciler_.applyRealtimeInterim(interimText, platform::monotonicMs(), expectTrans, actions);
    }
    if (!changed) return;

    notifyUpdatedThrottled(16ULL);
    submitTranslationActions(gen, cfg, route, mode, actions);
}

void CaptionOrchestrator::handleRealtimeFinal(uint64_t gen, const std::string& finalText) {
    if (gen != sessionGen_.load(std::memory_order_acquire) ||
        !active_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) return;
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    const bool expectTrans = (mode != CaptionDisplayMode::OriginalOnly);

    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> actions;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfg = cfgSnap_;
        route = cachedRoute_;
        warmingUp_ = false;
        isErrorStatus_ = false;
        const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        statusText_ = defaultListeningStatusText(cfg, src, paused_.load(std::memory_order_acquire));
        actions = reconciler_.commitRealtimeFinal(finalText, platform::monotonicMs(), expectTrans);
    }
    if (actions.empty()) return;

    notifyUpdated();
    submitTranslationActions(gen, cfg, route, mode, actions);
}

void CaptionOrchestrator::handleRealtimeSessionBoundary(uint64_t gen) {
    if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> sealed;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfg = cfgSnap_;
        route = cachedRoute_;
        sealed = reconciler_.sealOpenRealtimeTurn(platform::monotonicMs(), mode != CaptionDisplayMode::OriginalOnly);
    }
    if (!sealed.empty()) {
        notifyUpdated();
        submitTranslationActions(gen, cfg, route, mode, sealed);
    }
}

void CaptionOrchestrator::handleRealtimeFallbackToRest(uint64_t gen, const std::string& reason) {
    if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
    useRealtimeWs_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> vlk(vadMu_);
        vad_.reset();
    }
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        wsFallbackForced_ = true;
        if (cachedRoute_.kind == CaptionRouteKind::RealtimeGeminiLive) {
            cachedRoute_.kind = CaptionRouteKind::SinglePassCloudAudio;
            cachedRoute_.providerBadge = "Gemini Audio";
        } else if (cachedRoute_.kind == CaptionRouteKind::RealtimeOpenAi) {
            cachedRoute_.kind = CaptionRouteKind::TwoStageOpenAiCloud;
            cachedRoute_.providerBadge = "OpenAI Transcribe";
        }
        providerBadge_ = cachedRoute_.providerBadge;
        fallbackLocalOnly_.store(isLocalFallbackRouteKind(cachedRoute_.kind), std::memory_order_release);
        logInfo("CaptionOrchestrator: switched to pipelined REST fallback [" + providerBadge_ + "] (" + reason + ")");
    }
    signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::enqueueAudioChunk(SpeechAudioChunk&& chunk) {
    if (!active_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;
    if (chunk.pcm16Mono.empty()) return;

    {
        std::lock_guard<std::mutex> lk(queueMu_);
        if (!chunkQueue_.empty()) {
            auto& tail = chunkQueue_.back();
            const VadChunkConfig defVad{};
            const size_t overlapSamples = defVad.overlapFrames * defVad.frameSamples;
            const size_t stripOverlap = (chunk.isContinuation && chunk.pcm16Mono.size() > overlapSamples)
                ? overlapSamples
                : 0;
            const size_t addCount = chunk.pcm16Mono.size() - stripOverlap;
            if (tail.pcm16Mono.size() + addCount <= kMaxCoalescedSamples) {
                tail.pcm16Mono.insert(tail.pcm16Mono.end(),
                                      chunk.pcm16Mono.begin() + static_cast<std::ptrdiff_t>(stripOverlap),
                                      chunk.pcm16Mono.end());
                queueCv_.notify_one();
                return;
            }
        }

        while (chunkQueue_.size() >= kMaxQueuedChunks) {
            chunkQueue_.pop_front();
        }
        chunkQueue_.push_back(std::move(chunk));
    }
    queueCv_.notify_one();
}

void CaptionOrchestrator::start(const AppConfig& cfg) {
    const AudioCaptureSource src = parseAudioCaptureSource(cfg.captionSource);
    const CaptionDisplayMode mode = parseCaptionDisplayMode(cfg.captionDisplayMode);
    const uint64_t newGen = sessionGen_.fetch_add(1, std::memory_order_acq_rel) + 1;

    auto newCancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (sessionCancel_) sessionCancel_->store(true, std::memory_order_release);
        sessionCancel_ = newCancel;
        cfgSnap_ = cfg;
        routeResolved_ = false;
        wsFallbackForced_ = false;
        specStateBySeg_.clear();
        isErrorStatus_ = false;
        warmingUp_ = false;
        statusText_ = defaultListeningStatusText(cfg, src, false);
        configureTranslationPoolLocked();
    }
    translationPool_.resetSession(newGen);

    {
        std::lock_guard<std::mutex> vlk(vadMu_);
        vad_.reset();
    }

    source_.store(static_cast<uint8_t>(src), std::memory_order_release);
    displayMode_.store(static_cast<uint8_t>(mode), std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    useRealtimeWs_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    transcribing_.store(false, std::memory_order_release);
    active_.store(true, std::memory_order_release);

    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        chunkQueue_.clear();
        unloadSpeechRequested_ = false;
        warmupPending_ = false;
    }
    signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::stopAsync() {
    const bool wasActive = active_.exchange(false, std::memory_order_acq_rel);
    paused_.store(false, std::memory_order_release);
    useRealtimeWs_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    transcribing_.store(false, std::memory_order_release);
    const uint64_t newGen = sessionGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    speechRuntime_.requestAbort();
    translationPool_.resetSession(newGen);

    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (sessionCancel_) sessionCancel_->store(true, std::memory_order_release);
        specStateBySeg_.clear();
        warmingUp_ = false;
    }
    {
        std::lock_guard<std::mutex> vlk(vadMu_);
        vad_.reset();
    }
    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        chunkQueue_.clear();
        warmupPending_ = false;
        unloadSpeechRequested_ = true;
    }
    queueCv_.notify_all();
    signalCtrlWorker();
    if (wasActive) notifyUpdated();
}

void CaptionOrchestrator::shutdownBlocking() {
    stopAsync();
    const uint64_t targetSeq = signalCtrlWorker();
    {
        std::unique_lock<std::mutex> clk(ctrlMu_);
        ctrlDoneCv_.wait(clk, [&]() { return ctrlAckSeq_ >= targetSeq; });
    }
    capture_.stop();
    realtimeSession_.stop();
    speechRuntime_.stopImmediate();
}

void CaptionOrchestrator::setPaused(bool paused, const AppConfig& cfg) {
    if (!active_.load(std::memory_order_acquire)) return;
    const bool prev = paused_.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) return;

    if (paused) {
        hearingSpeech_.store(false, std::memory_order_release);
        if (useRealtimeWs_.load(std::memory_order_acquire)) {
            realtimeSession_.setPaused(true);
            handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
        } else {
            std::vector<SpeechAudioChunk> flushed;
            { std::lock_guard<std::mutex> vlk(vadMu_); vad_.flush([&](SpeechAudioChunk&& ch) { flushed.push_back(std::move(ch)); }); }
            if (!flushed.empty()) {
                std::lock_guard<std::mutex> qlk(queueMu_);
                for (auto& ch : flushed) if (chunkQueue_.size() < kMaxQueuedChunks) chunkQueue_.push_back(std::move(ch));
                queueCv_.notify_one();
            }
        }
    } else if (useRealtimeWs_.load(std::memory_order_acquire)) {
        realtimeSession_.setPaused(false);
    } else {
        std::lock_guard<std::mutex> vlk(vadMu_);
        vad_.reset();
    }

    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg;
        isErrorStatus_ = false;
        statusText_ = defaultListeningStatusText(cfg, src, paused);
    }
    signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::setSource(AudioCaptureSource source, const AppConfig& cfg) {
    source_.store(static_cast<uint8_t>(source), std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    if (useRealtimeWs_.load(std::memory_order_acquire)) {
        realtimeSession_.flushActiveSpeech();
        handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
    }
    {
        std::lock_guard<std::mutex> vlk(vadMu_);
        vad_.reset();
    }
    const bool isP = paused_.load(std::memory_order_acquire);
    if (active_.load(std::memory_order_acquire)) {
        { std::lock_guard<std::mutex> lk(stateMu_); cfgSnap_ = cfg; if (!warmingUp_) { isErrorStatus_ = false; statusText_ = defaultListeningStatusText(cfg, source, isP); } }
        signalCtrlWorker();
        notifyUpdated();
    }
}

void CaptionOrchestrator::setDisplayMode(CaptionDisplayMode mode, const AppConfig& cfg) {
    const auto prev = static_cast<CaptionDisplayMode>(
        displayMode_.exchange(static_cast<uint8_t>(mode), std::memory_order_acq_rel));

    std::vector<RealtimeSegmentAction> backfill;
    AppConfig cfgSnap;
    ResolvedCaptionRoute routeSnap;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg;
        cfgSnap = cfgSnap_;
        routeSnap = cachedRoute_;
        if (prev == CaptionDisplayMode::OriginalOnly && mode != CaptionDisplayMode::OriginalOnly &&
            active_.load(std::memory_order_acquire)) {
            backfill = reconciler_.collectUntranslatedRecent(2);
        }
    }
    if (!backfill.empty()) {
        submitTranslationActions(sessionGen_.load(std::memory_order_acquire), cfgSnap, routeSnap, mode, backfill);
    }
    notifyUpdated();
}

void CaptionOrchestrator::updateConfig(const AppConfig& cfg) {
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg; routeResolved_ = false; wsFallbackForced_ = false;
        configureTranslationPoolLocked();
    }
    if (active_.load(std::memory_order_acquire)) signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::clearTranscript() {
    { std::lock_guard<std::mutex> lk(stateMu_); reconciler_.clear(); specStateBySeg_.clear(); }
    notifyUpdated();
}

CaptionViewSnapshot CaptionOrchestrator::snapshot() const {
    CaptionViewSnapshot snap;
    snap.active = active_.load(std::memory_order_acquire);
    snap.paused = paused_.load(std::memory_order_acquire);
    snap.hearingSpeech = snap.active && !snap.paused && hearingSpeech_.load(std::memory_order_acquire);
    snap.transcribing = snap.active && (transcribing_.load(std::memory_order_acquire) ||
                                        translationPool_.hasActiveWork() ||
                                        fallbackInFlight_.load(std::memory_order_acquire) > 0);
    snap.source = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    snap.displayMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    snap.meterLevel = (snap.active && !snap.paused) ? capture_.currentMeterLevel() : 0.0f;

    std::lock_guard<std::mutex> lk(stateMu_);
    snap.warmingUp = warmingUp_;
    snap.statusText = statusText_;
    snap.isErrorStatus = isErrorStatus_;
    snap.providerBadge = providerBadge_;
    snap.lastSpeechMs = reconciler_.lastActivityMs();
    snap.segments.assign(reconciler_.segments().begin(), reconciler_.segments().end());
    return snap;
}

void CaptionOrchestrator::ctrlWorkerLoop() {
    bool capRunning = false;
    AudioCaptureSource capSource = AudioCaptureSource::System;
    bool rtRunning = false;
    uint64_t rtGen = 0;
    std::string rtSig;

    while (true) {
        uint64_t targetSeq = 0;
        {
            std::unique_lock<std::mutex> clk(ctrlMu_);
            ctrlCv_.wait(clk, [&]() { return ctrlExit_ || ctrlAckSeq_ < ctrlReqSeq_; });
            if (ctrlExit_) break;
            targetSeq = ctrlReqSeq_;
        }

        const bool wantActive = active_.load(std::memory_order_acquire);
        const bool wantPaused = paused_.load(std::memory_order_acquire);
        const auto wantSource = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        const uint64_t gen = sessionGen_.load(std::memory_order_acquire);

        if (!wantActive) {
            if (capRunning) {
                capture_.stop();
                capRunning = false;
            }
            if (rtRunning) {
                useRealtimeWs_.store(false, std::memory_order_release);
                realtimeSession_.stop();
                rtRunning = false;
                rtSig.clear();
            }
        } else {
            AppConfig cfg;
            ModelManager* mgr = nullptr;
            bool needRoute = false;
            bool forcedFallback = false;
            ResolvedCaptionRoute route;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                cfg = cfgSnap_;
                mgr = modelMgr_;
                needRoute = !routeResolved_;
                forcedFallback = wsFallbackForced_;
                route = cachedRoute_;
            }

            if (needRoute && mgr) {
                route = resolveCaptionRoute(cfg, *mgr);
                if (forcedFallback) {
                    if (route.kind == CaptionRouteKind::RealtimeGeminiLive) {
                        route.kind = CaptionRouteKind::SinglePassCloudAudio;
                        route.providerBadge = "Gemini Audio";
                    } else if (route.kind == CaptionRouteKind::RealtimeOpenAi) {
                        route.kind = CaptionRouteKind::TwoStageOpenAiCloud;
                        route.providerBadge = "OpenAI Transcribe";
                    }
                }
                if (gen == sessionGen_.load(std::memory_order_acquire) &&
                    active_.load(std::memory_order_acquire)) {
                    const bool needWarmup = (route.kind == CaptionRouteKind::TwoStageLocalSpeech &&
                                             !speechRuntime_.isRunning());
                    {
                        std::lock_guard<std::mutex> lk(stateMu_);
                        cachedRoute_ = route;
                        routeResolved_ = true;
                        fallbackLocalOnly_.store(isLocalFallbackRouteKind(route.kind), std::memory_order_release);
                        providerBadge_ = route.providerBadge;
                        isErrorStatus_ = (route.kind == CaptionRouteKind::Unconfigured);
                        warmingUp_ = needWarmup;
                        if (isErrorStatus_) {
                            statusText_ = std::string(
                                trUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
                        } else if (needWarmup) {
                            statusText_ = trFmtUtf8(resolveUiLanguage(cfg.uiLanguage),
                                                    StrId::CapStatusWarmingModelFmt,
                                                    route.localSpeechModel.displayName);
                        } else {
                            statusText_ = defaultListeningStatusText(cfg, wantSource, wantPaused);
                        }
                    }
                    if (needWarmup) {
                        {
                            std::lock_guard<std::mutex> qlk(queueMu_);
                            warmupPending_ = true;
                        }
                        queueCv_.notify_one();
                    }
                    notifyUpdated();
                }
            }

            const bool wantRealtime = !forcedFallback && isRealtimeRouteKind(route.kind);
            const std::string wantRtSig = wantRealtime
                ? (std::to_string(static_cast<int>(route.kind)) + "|" + route.primaryEndpoint + "|" + route.primaryApiKey)
                : std::string{};

            if (wantRealtime && active_.load(std::memory_order_acquire) &&
                gen == sessionGen_.load(std::memory_order_acquire)) {
                if (!rtRunning || rtGen != gen || rtSig != wantRtSig) {
                    if (rtRunning) {
                        useRealtimeWs_.store(false, std::memory_order_release);
                        realtimeSession_.stop();
                        rtRunning = false;
                    }
                    RealtimeSessionConfig rcfg;
                    rcfg.kind = (route.kind == CaptionRouteKind::RealtimeGeminiLive)
                        ? RealtimeStreamKind::GeminiLiveTranscribe
                        : RealtimeStreamKind::OpenAiRealtimeTranscribe;
                    rcfg.endpoint = route.primaryEndpoint;
                    rcfg.apiKey = route.primaryApiKey;

                    RealtimeCaptionCallbacks rcbs;
                    rcbs.onInterimTranscript = [this, gen](const std::string& t) { handleRealtimeInterim(gen, t); };
                    rcbs.onFinalTranscript   = [this, gen](const std::string& t) { handleRealtimeFinal(gen, t); };
                    rcbs.onStatus = [this, gen](const std::string& st, bool isErr) {
                        if (gen != sessionGen_.load(std::memory_order_acquire)) return;
                        {
                            std::lock_guard<std::mutex> lk(stateMu_);
                            isErrorStatus_ = isErr;
                            if (!st.empty()) statusText_ = st;
                        }
                        notifyUpdated();
                    };
                    rcbs.onSessionBoundary = [this, gen]() { handleRealtimeSessionBoundary(gen); };
                    rcbs.onFatalFallbackToRest = [this, gen](const std::string& reason) {
                        handleRealtimeFallbackToRest(gen, reason);
                    };

                    realtimeSession_.start(rcfg, std::move(rcbs));
                    if (paused_.load(std::memory_order_acquire)) realtimeSession_.setPaused(true);
                    rtRunning = true;
                    rtGen = gen;
                    rtSig = wantRtSig;
                    useRealtimeWs_.store(true, std::memory_order_release);
                }
            } else if (rtRunning) {
                useRealtimeWs_.store(false, std::memory_order_release);
                realtimeSession_.stop();
                rtRunning = false;
                rtSig.clear();
            }

            if (active_.load(std::memory_order_acquire) &&
                gen == sessionGen_.load(std::memory_order_acquire)) {
                if (!capRunning) {
                    capRunning = capture_.start(
                        wantSource,
                        [this](const int16_t* pcm, size_t count, float /*meter*/) {
                            if (!active_.load(std::memory_order_acquire) ||
                                paused_.load(std::memory_order_acquire)) {
                                return;
                            }
                            if (useRealtimeWs_.load(std::memory_order_acquire)) {
                                realtimeSession_.pushPcm16(pcm, count);
                                const bool inSpeech = realtimeSession_.isHearingSpeech();
                                if (hearingSpeech_.exchange(inSpeech, std::memory_order_acq_rel) != inSpeech) {
                                    notifyUpdatedThrottled(30ULL);
                                }
                                return;
                            }
                            std::vector<SpeechAudioChunk> emitted;
                            bool inSpeech = false;
                            {
                                std::lock_guard<std::mutex> vlk(vadMu_);
                                vad_.feedPcm16(pcm, count, [&emitted](SpeechAudioChunk&& ch) {
                                    emitted.push_back(std::move(ch));
                                });
                                inSpeech = vad_.isInSpeech();
                            }
                            for (auto& ch : emitted) {
                                enqueueAudioChunk(std::move(ch));
                            }
                            if (hearingSpeech_.exchange(inSpeech, std::memory_order_acq_rel) != inSpeech) {
                                notifyUpdatedThrottled(30ULL);
                            }
                        },
                        [this](const std::string& errMsg) {
                            {
                                std::lock_guard<std::mutex> lk(stateMu_);
                                statusText_ = errMsg;
                                isErrorStatus_ = true;
                            }
                            notifyUpdated();
                        });
                    capSource = wantSource;
                    capture_.setPaused(wantPaused);
                } else {
                    if (capSource != wantSource) {
                        capture_.switchSource(wantSource);
                        capSource = wantSource;
                    }
                    capture_.setPaused(wantPaused);
                }
            }
        }

        {
            std::lock_guard<std::mutex> clk(ctrlMu_);
            ctrlAckSeq_ = std::max(ctrlAckSeq_, targetSeq);
        }
        ctrlDoneCv_.notify_all();
    }

    if (capRunning) capture_.stop();
    if (rtRunning) realtimeSession_.stop();
}

void CaptionOrchestrator::fallbackWorkerLoop(size_t workerIdx) {
    while (true) {
        SpeechAudioChunk chunk;
        bool hasChunk = false;
        bool doUnload = false;
        bool doWarmup = false;

        {
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait(qlk, [&]() {
                if (workerExit_) return true;
                if (workerIdx == 0 && (unloadSpeechRequested_ || warmupPending_)) return true;
                if (chunkQueue_.empty()) return false;
                if (workerIdx > 0 && fallbackLocalOnly_.load(std::memory_order_acquire)) return false;
                return true;
            });
            if (workerExit_) break;
            if (workerIdx == 0 && unloadSpeechRequested_) {
                unloadSpeechRequested_ = false;
                doUnload = true;
            } else if (workerIdx == 0 && warmupPending_) {
                warmupPending_ = false;
                doWarmup = true;
            } else if (!chunkQueue_.empty()) {
                chunk = std::move(chunkQueue_.front());
                chunkQueue_.pop_front();
                hasChunk = true;
            }
        }

        if (doUnload) {
            transcribing_.store(false, std::memory_order_release);
            speechRuntime_.stopImmediate();
            continue;
        }

        const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
        AppConfig cfg;
        ModelManager* mgr = nullptr;
        PrepareLocalLlmFn prepLlm;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
        ResolvedCaptionRoute route;
        bool hadCachedRoute = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            cfg = cfgSnap_;
            mgr = modelMgr_;
            prepLlm = prepareLocalLlm_;
            cancelFlag = sessionCancel_;
            if (routeResolved_) {
                route = cachedRoute_;
                hadCachedRoute = true;
            }
        }
        if (!active_.load(std::memory_order_acquire) || !mgr || !cancelFlag ||
            cancelFlag->load(std::memory_order_acquire)) {
            continue;
        }

        if (!hadCachedRoute) {
            route = resolveCaptionRoute(cfg, *mgr);
            std::lock_guard<std::mutex> lk(stateMu_);
            if (gen == sessionGen_.load(std::memory_order_acquire)) {
                cachedRoute_ = route;
                routeResolved_ = true;
                fallbackLocalOnly_.store(isLocalFallbackRouteKind(route.kind), std::memory_order_release);
                providerBadge_ = route.providerBadge;
            }
        }

        if (doWarmup) {
            if (route.kind == CaptionRouteKind::TwoStageLocalSpeech) {
                std::string ep, alias, err;
                const bool ok = speechRuntime_.ensureReady(
                    cfg, route.localSpeechModel, cancelFlag.get(),
                    [this, gen](const std::string& st) {
                        if (gen != sessionGen_.load(std::memory_order_acquire)) return;
                        { std::lock_guard<std::mutex> lk(stateMu_); warmingUp_ = true; isErrorStatus_ = false; statusText_ = st; }
                        notifyUpdated();
                    }, ep, alias, err);
                if (gen == sessionGen_.load(std::memory_order_acquire)) {
                    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
                    {
                        std::lock_guard<std::mutex> lk(stateMu_);
                        warmingUp_ = false;
                        if (ok) { isErrorStatus_ = false; statusText_ = defaultListeningStatusText(cfg, src, paused_.load(std::memory_order_acquire)); }
                        else if (err != "Cancelled") { isErrorStatus_ = true; statusText_ = err; }
                    }
                    notifyUpdated();
                }
            }
            continue;
        }

        if (!hasChunk) continue;
        if (route.kind == CaptionRouteKind::Unconfigured) {
            { std::lock_guard<std::mutex> lk(stateMu_); isErrorStatus_ = true; statusText_ = std::string(trUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusNeedAiOrModel)); }
            notifyUpdated();
            continue;
        }

        const auto dispMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
        const bool isTwoStageDecoupled = (route.kind == CaptionRouteKind::TwoStageLocalSpeech ||
                                          route.kind == CaptionRouteKind::TwoStageOpenAiCloud);
        PreparedCaptionTurn prep;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            prep = reconciler_.prepareTurnContext(chunk.isContinuation, platform::monotonicMs());
        }
        const uint64_t segId = prep.targetSegmentId;
        const bool extendingExisting = prep.extendingExistingSegment;

        fallbackInFlight_.fetch_add(1, std::memory_order_acq_rel);
        transcribing_.store(true, std::memory_order_release);

        uint64_t lastUiEmitMs = 0;
        bool emittedFirstVisible = false;
        const bool isCont = chunk.isContinuation;
        CaptionTurnCallbacks cbs;
        cbs.onStatus = [this, gen](const std::string& st) {
            if (gen != sessionGen_.load(std::memory_order_acquire)) return;
            { std::lock_guard<std::mutex> lk(stateMu_); warmingUp_ = true; isErrorStatus_ = false; statusText_ = st; }
            notifyUpdated();
        };
        cbs.onOriginalDraft = [this, gen, segId, dispMode, isCont, &emittedFirstVisible](const std::string& draft) {
            if (gen != sessionGen_.load(std::memory_order_acquire)) return;
            bool changed = false;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                warmingUp_ = false;
                changed = reconciler_.upsertSegmentOriginalDraft(
                    segId, isCont, draft,
                    /*stillStreaming=*/(dispMode != CaptionDisplayMode::OriginalOnly),
                    platform::monotonicMs());
            }
            if (changed) {
                emittedFirstVisible = true;
                notifyUpdated();
            }
        };
        cbs.onStreamingUpdate = [this, gen, segId, isCont, &lastUiEmitMs, &emittedFirstVisible](const ParsedCaptionTurn& partial) {
            if (gen != sessionGen_.load(std::memory_order_acquire)) return;
            const uint64_t now = platform::monotonicMs();
            bool changed = false;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                warmingUp_ = false;
                changed = reconciler_.upsertStreamingSegment(segId, isCont, partial, now);
            }
            if (!changed) return;
            if (!emittedFirstVisible || now - lastUiEmitMs >= 16ULL) {
                emittedFirstVisible = true;
                lastUiEmitMs = now;
                notifyUpdated();
            }
        };

        CaptionTurnOutcome res = executeCaptionChunk(
            cfg, route, chunk, dispMode, prep.rollingContextBlock, prep.asrContinuationPrompt,
            &speechRuntime_, prepLlm, cbs, cancelFlag.get(),
            prep.activeOriginalPrefix, prep.activeTranslationPrefix,
            /*skipStage2Translation=*/isTwoStageDecoupled);

        const int remInFlight = fallbackInFlight_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remInFlight <= 0 && !translationPool_.hasActiveWork()) {
            std::lock_guard<std::mutex> qlk(queueMu_);
            if (chunkQueue_.empty()) {
                transcribing_.store(false, std::memory_order_release);
            }
        }

        if (gen != sessionGen_.load(std::memory_order_acquire) ||
            cancelFlag->load(std::memory_order_acquire)) {
            transcribing_.store(false, std::memory_order_release);
            std::lock_guard<std::mutex> lk(stateMu_);
            if (!extendingExisting) reconciler_.discardSegment(segId);
            continue;
        }

        std::vector<RealtimeSegmentAction> asyncTransActions;
        const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            warmingUp_ = false;
            if (res.ok) {
                const bool needAsyncTrans = isTwoStageDecoupled &&
                                            dispMode != CaptionDisplayMode::OriginalOnly &&
                                            !res.finalTurn.explicitlyEmpty &&
                                            !res.finalTurn.original.empty() &&
                                            !route.translateEndpoint.empty() &&
                                            !route.translateModel.empty();
                if (needAsyncTrans) {
                    reconciler_.upsertSegmentOriginalDraft(segId, isCont, res.finalTurn.original,
                                                           /*stillStreaming=*/true, platform::monotonicMs());
                    std::string priorCtx;
                    for (auto it = reconciler_.segments().rbegin(); it != reconciler_.segments().rend(); ++it) {
                        if (it->id != segId && !it->original.empty()) { priorCtx = it->original; break; }
                    }
                    asyncTransActions.push_back(RealtimeSegmentAction{ segId, res.finalTurn.original, priorCtx, {}, true });
                } else {
                    reconciler_.finalizeSegment(segId, res.finalTurn, platform::monotonicMs(),
                                                isCont, /*allowPostHocSplit=*/false,
                                                /*preserveExistingOnSilence=*/extendingExisting);
                }
                if (res.errorMessage.empty()) {
                    isErrorStatus_ = false;
                    statusText_ = defaultListeningStatusText(cfg, src, paused_.load(std::memory_order_acquire));
                } else {
                    isErrorStatus_ = true;
                    statusText_ = res.errorMessage;
                }
            } else {
                if (!extendingExisting) reconciler_.discardSegment(segId);
                if (!res.errorMessage.empty() && res.errorMessage != "Cancelled") {
                    isErrorStatus_ = true;
                    statusText_ = res.errorMessage;
                }
            }
        }
        notifyUpdated();
        if (!asyncTransActions.empty()) {
            submitTranslationActions(gen, cfg, route, dispMode, asyncTransActions);
        }
    }
}

} // namespace hoverdict
