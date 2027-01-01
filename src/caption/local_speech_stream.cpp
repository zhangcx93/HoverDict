#include "caption/local_speech_stream.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_client.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "caption/caption_stream_align.h"
#include "caption/realtime_caption_session.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>
#include <unordered_set>

namespace hoverdict {

namespace {

thread_local const LocalSpeechStream* g_activeLocalCbStream = nullptr;
thread_local uint64_t g_activeLocalCbEpoch = 0;

bool isExplicitMultipartAsrEndpoint(const std::string& endpoint) {
    const std::string lowPath = ai_detail::parseEndpointUrl(ai_detail::normalizeEndpointUrl(endpoint)).pathLower;
    return lowPath.find("/audio/transcriptions") != std::string::npos ||
           (lowPath.size() >= 10 && lowPath.compare(lowPath.size() - 10, 10, "/inference") == 0);
}

bool isMultipartAsrModelName(const std::string& model) {
    const std::string low = toLowerAscii(trimAscii(model));
    static constexpr const char* kKeys[] = {
        "whisper", "sensevoice", "parakeet", "canary", "funasr", "moonshine", "transcribe"
    };
    for (const char* k : kKeys) {
        if (low.find(k) != std::string::npos) return true;
    }
    return false;
}

class ExternalAsrMultipartCache {
public:
    static ExternalAsrMultipartCache& instance() {
        static ExternalAsrMultipartCache s;
        return s;
    }
    bool prefersMultipart(const std::string& key) {
        std::lock_guard<std::mutex> lk(mu_);
        return set_.find(key) != set_.end();
    }
    void rememberMultipart(const std::string& key) {
        std::lock_guard<std::mutex> lk(mu_);
        if (set_.size() >= 64) set_.clear();
        set_.insert(key);
    }
private:
    std::mutex mu_;
    std::unordered_set<std::string> set_;
};

// Strips Qwen3-ASR's native wire header (`language <Name><asr_text>`) strictly in the local Qwen3-ASR
// adapter — NEVER globally on Gemini/OpenAI where English speech like "Language Python is..." is valid!
std::string stripQwenAsrWireHeader(std::string raw) {
    raw = trimAscii(ai_detail::stripThinkBlocks(std::move(raw)));
    const size_t asrTag = raw.find("<asr_text>");
    if (asrTag != std::string::npos) {
        return trimAscii(raw.substr(asrTag + 10));
    }
    if (asciiStartsWithIgnoreCase(raw, "language ") && raw.size() > 9 &&
        raw[9] >= 'A' && raw[9] <= 'Z') {
        size_t j = 10;
        while (j < raw.size() &&
               ((raw[j] >= 'a' && raw[j] <= 'z') || (raw[j] >= 'A' && raw[j] <= 'Z') || raw[j] == '-')) {
            ++j;
        }
        const size_t langLen = j - 9;
        if (langLen >= 2 && langLen <= 20) {
            if (j >= raw.size()) return {};
            const unsigned char nextByte = static_cast<unsigned char>(raw[j]);
            if (raw[j] == '\n' || raw[j] == '\r' || raw[j] == ' ' || raw[j] == '\t' ||
                raw[j] == ':' || nextByte >= 0x80u) {
                if (raw[j] == ':') ++j;
                return trimAscii(raw.substr(j));
            }
        }
    }
    return raw;
}

bool isSpacedWordEdgeAscii(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// Reconstructs the full utterance transcript when native assistant prefill (`lockedPrefix`) was sent.
std::string combinePrefilledAsrOutput(const std::string& lockedPrefix, const std::string& rawOutput) {
    if (lockedPrefix.empty()) return stripQwenAsrWireHeader(rawOutput);
    std::string body = rawOutput;
    const size_t asrTag = body.find("<asr_text>");
    if (asrTag != std::string::npos) body = body.substr(asrTag + 10);
    const std::string trimmedBody = trimAscii(body);
    if (trimmedBody.empty()) return lockedPrefix;

    const std::string normPref = normalizeCaptionCompareKey(lockedPrefix);
    const std::string normBody = normalizeCaptionCompareKey(trimmedBody);
    if (!normPref.empty() && normBody.size() >= normPref.size() &&
        normBody.compare(0, normPref.size(), normPref) == 0) {
        return trimmedBody;
    }
    // Guard against word gluing ("we havenever") when `lockedPrefix` was trimmed and continuation lacks leading space.
    if (!body.empty() && isSpacedWordEdgeAscii(lockedPrefix.back()) && isSpacedWordEdgeAscii(body.front())) {
        return lockedPrefix + " " + body;
    }
    return lockedPrefix + body;
}

// Strips any `<asr_text>` / `<think>` / `language <Name>` header tokens from streamed SSE chunks so BPE rollback
// NEVER accidentally captures header framing into `uttLockedPrefix`!
std::vector<std::string> stripWireHeadersFromBpeChunks(const std::vector<std::string>& chunks) {
    std::string joined;
    for (const auto& c : chunks) joined += c;
    size_t skipBytes = 0;
    const size_t thinkEnd = joined.find("</think>");
    if (thinkEnd != std::string::npos) skipBytes = std::max(skipBytes, thinkEnd + 8);
    const size_t asrTag = joined.find("<asr_text>", skipBytes);
    if (asrTag != std::string::npos) {
        skipBytes = asrTag + 10;
    } else {
        size_t p = skipBytes;
        while (p < joined.size() && (joined[p] == ' ' || joined[p] == '\t' || joined[p] == '\r' || joined[p] == '\n')) ++p;
        if (joined.size() > p + 9 && asciiStartsWithIgnoreCase(joined.substr(p), "language ") &&
            joined[p + 9] >= 'A' && joined[p + 9] <= 'Z') {
            size_t j = p + 10;
            while (j < joined.size() &&
                   ((joined[j] >= 'a' && joined[j] <= 'z') || (joined[j] >= 'A' && joined[j] <= 'Z') || joined[j] == '-')) ++j;
            if (j - (p + 9) >= 2 && j - (p + 9) <= 20 && j < joined.size()) {
                const unsigned char nb = static_cast<unsigned char>(joined[j]);
                if (joined[j] == '\n' || joined[j] == '\r' || joined[j] == ' ' || joined[j] == '\t' ||
                    joined[j] == ':' || nb >= 0x80u) {
                    if (joined[j] == ':') ++j;
                    while (j < joined.size() && (joined[j] == ' ' || joined[j] == '\t' || joined[j] == '\r' || joined[j] == '\n')) ++j;
                    skipBytes = j;
                }
            }
        }
    }
    if (skipBytes == 0) return chunks;

    std::vector<std::string> clean;
    size_t offset = 0;
    for (const auto& c : chunks) {
        const size_t nextOff = offset + c.size();
        if (nextOff > skipBytes) {
            if (offset >= skipBytes) clean.push_back(c);
            else clean.push_back(c.substr(skipBytes - offset));
        }
        offset = nextOff;
    }
    return clean;
}

std::string filterLocalAsrDetectedLang(const std::string& langHeader, const std::string& /*text*/) {
    return mapQwenAsrLanguageHeaderToBcp47(langHeader);
}

} // namespace

LocalSpeechStream::LocalSpeechStream() = default;

LocalSpeechStream::~LocalSpeechStream() {
    shutdownBlocking();
    shutdownWorker();
}

uint64_t LocalSpeechStream::activeCallbackEpoch() const {
    return (g_activeLocalCbStream == this) ? g_activeLocalCbEpoch : 0ULL;
}

void LocalSpeechStream::setCallbacks(Callbacks cbs) {
    std::lock_guard<std::mutex> lk(cbMu_);
    cbs_ = std::move(cbs);
}

LocalSpeechStream::Callbacks LocalSpeechStream::copyCallbacks() const {
    std::lock_guard<std::mutex> lk(cbMu_);
    return cbs_;
}

void LocalSpeechStream::ensureWorkerStartedLocked() {
    if (workerExit_ || workerRunning_) return;
    if (worker_.joinable()) retiredWorkers_.push_back(std::move(worker_));
    workerRunning_ = true;
    worker_ = std::thread([this]() { workerLoop(); });
}

void LocalSpeechStream::reapRetiredThreads() {
    reapRetiredCaptionThreads(mu_, retiredWorkers_);
}

bool LocalSpeechStream::hasLiveWorkers() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workerRunning_;
}

bool LocalSpeechStream::hasUnreapedWorkers() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !retiredWorkers_.empty();
}

void LocalSpeechStream::setOnWorkerRetired(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(mu_);
    onWorkerRetired_ = std::move(fn);
}

void LocalSpeechStream::setEndpointOverrideForTests(const std::string& endpoint,
                                                    const std::string& modelAlias,
                                                    LocalSpeechWindowConfig winCfg) {
    std::lock_guard<std::mutex> lk(mu_);
    testEndpointOverride_ = endpoint;
    testModelOverride_ = modelAlias;
    window_ = LocalSpeechAudioWindow(winCfg);
}

void LocalSpeechStream::configureSession(uint64_t gen,
                                         const AppConfig& cfg,
                                         const InstalledModel& speechModel,
                                         const std::shared_ptr<std::atomic<bool>>& cancelFlag,
                                         bool requestWarmup,
                                         const std::string& externalEndpoint,
                                         const std::string& externalModel,
                                         const std::string& externalApiKey) {
    reapRetiredThreads();
    const bool useExternal = !trimAscii(externalEndpoint).empty();
    if (useExternal && speechRuntime_.isRunning()) {
        speechRuntime_.requestAbort();
    }
    bool restartDecode = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (workerExit_) return;
        const bool newGen = (activeGen_ != gen);
        const bool modelChanged = !useExternal &&
                                  (speechModel_.modelPath != speechModel.modelPath ||
                                   speechModel_.mmprojPath != speechModel.mmprojPath);
        activeGen_ = gen;
        cfgSnap_ = cfg;
        speechModel_ = speechModel;
        externalEndpoint_ = trimAscii(externalEndpoint);
        externalModel_ = trimAscii(externalModel);
        externalApiKey_ = trimAscii(externalApiKey);
        cancelFlag_ = cancelFlag;
        sessionReady_ = true;
        unloadRequested_ = false;
        lastActivityMs_ = platform::monotonicMs();
        if (newGen) {
            paused_ = false;
            windowEpoch_.fetch_add(1, std::memory_order_acq_rel);
            restartDecode = true;
            window_.reset();
            speechLeveler_.reset();
        }
        if (!useExternal && (requestWarmup || modelChanged) && testEndpointOverride_.empty()) {
            warmupPending_ = true;
            warmupReqGen_ = gen;
        }
        ensureWorkerStartedLocked();
    }
    if (restartDecode) decodeCancel_.restart();
    cv_.notify_one();
}

bool LocalSpeechStream::pushPcm16(const int16_t* samples, size_t count, bool acceptAudio) {
    if (!samples || count == 0) return false;
    bool hearing = false, notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!acceptAudio || paused_ || !sessionReady_ || workerExit_) return false;
        levelScratch_.assign(samples, samples + count);
        speechLeveler_.processInPlace(levelScratch_.data(), levelScratch_.size());
        window_.feedPcm16(levelScratch_.data(), levelScratch_.size());
        hearing = window_.isHearingSpeech();
        notify = window_.hasPendingWork();
        if (hearing || notify || window_.isInUtterance()) lastActivityMs_ = platform::monotonicMs();
        if (notify) ensureWorkerStartedLocked();
    }
    if (notify) cv_.notify_one();
    return hearing;
}

void LocalSpeechStream::setPaused(bool paused) {
    bool didPause = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (paused_ == paused) return;
        paused_ = paused;
        if (paused) { windowEpoch_.fetch_add(1, std::memory_order_acq_rel); didPause = true; }
        else lastActivityMs_ = platform::monotonicMs();
        window_.reset();
        speechLeveler_.reset();
    }
    if (didPause) decodeCancel_.restart();
}

void LocalSpeechStream::flushActiveSpeech() {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        window_.flush();
        notify = window_.hasPendingWork();
        if (notify && sessionReady_) ensureWorkerStartedLocked();
    }
    if (notify) cv_.notify_one();
}

void LocalSpeechStream::resetWindow() {
    decodeCancel_.restart();
    std::lock_guard<std::mutex> lk(mu_);
    windowEpoch_.fetch_add(1, std::memory_order_acq_rel);
    window_.reset();
    speechLeveler_.reset();
}

void LocalSpeechStream::requestStopAndUnload(uint64_t newGen) {
    speechRuntime_.requestAbort();
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeGen_ = newGen;
        unloadReqGen_ = newGen;
        windowEpoch_.fetch_add(1, std::memory_order_acq_rel);
        sessionReady_ = false;
        paused_ = false;
        warmupPending_ = false;
        window_.reset();
        if (!workerExit_ && (workerRunning_ || speechRuntime_.isRunning())) {
            unloadRequested_ = true;
            ensureWorkerStartedLocked();
        }
    }
    decodeCancel_.cancel();
    cv_.notify_all();
}

bool LocalSpeechStream::unloadIfIdle(uint64_t idleTimeoutMs) {
    if (!speechRuntime_.isRunning()) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (workerExit_ || workerBusy_ || warmupPending_ || unloadRequested_ ||
            decoding_.load(std::memory_order_acquire) ||
            window_.isInUtterance() || window_.hasPendingWork()) {
            return false;
        }
        if (idleTimeoutMs > 0 && sessionReady_ && !paused_) {
            const uint64_t now = platform::monotonicMs();
            if (lastActivityMs_ != 0 && now < lastActivityMs_ + idleTimeoutMs) return false;
        }
        unloadReqGen_ = activeGen_;
        unloadRequested_ = true;
        ensureWorkerStartedLocked();
    }
    cv_.notify_one();
    return true;
}

uint64_t LocalSpeechStream::nextIdleUnloadDeadlineMs(uint64_t nowMs, uint64_t idleTimeoutMs) const {
    if (!speechRuntime_.isRunning()) return 0;
    const uint64_t now = nowMs > 0 ? nowMs : platform::monotonicMs();
    std::lock_guard<std::mutex> lk(mu_);
    if (workerExit_ || unloadRequested_) return 0;
    if (workerBusy_ || warmupPending_ || decoding_.load(std::memory_order_acquire) ||
        window_.isInUtterance() || window_.hasPendingWork()) {
        return std::max<uint64_t>(1ULL, now + std::max<uint64_t>(1000ULL, idleTimeoutMs));
    }
    if (idleTimeoutMs == 0 || !sessionReady_ || paused_) {
        return std::max<uint64_t>(1ULL, now);
    }
    return std::max<uint64_t>(1ULL, (lastActivityMs_ > 0) ? (lastActivityMs_ + idleTimeoutMs) : (now + idleTimeoutMs));
}

void LocalSpeechStream::shutdownBlocking() {
    speechRuntime_.requestAbort();
    {
        std::lock_guard<std::mutex> lk(mu_);
        windowEpoch_.fetch_add(1, std::memory_order_acq_rel);
        sessionReady_ = paused_ = warmupPending_ = unloadRequested_ = false;
        window_.reset();
    }
    decodeCancel_.cancel();
    {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.notify_all();
        idleCv_.wait(lk, [&]() { return !workerRunning_ && !workerBusy_ && !warmupPending_ && !unloadRequested_; });
    }
    reapRetiredThreads();
    speechRuntime_.stopImmediate();
}

void LocalSpeechStream::shutdownWorker() {
    speechRuntime_.requestAbort();
    {
        std::lock_guard<std::mutex> lk(mu_);
        workerExit_ = true;
        windowEpoch_.fetch_add(1, std::memory_order_acq_rel);
        sessionReady_ = warmupPending_ = unloadRequested_ = false;
        window_.reset();
    }
    decodeCancel_.cancel();
    {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.notify_all();
        idleCv_.wait(lk, [&]() { return !workerRunning_; });
    }
    reapRetiredThreads();
    if (worker_.joinable()) worker_.join();
    setCallbacks({});
}

bool LocalSpeechStream::hasActiveWork() const {
    if (decoding_.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lk(mu_);
    return window_.hasPendingWork();
}

void LocalSpeechStream::workerLoop() {
    uint64_t streamGen = 0, streamEpoch = 0, streamUttId = 0;
    uint32_t uttDecodeCount = 0, uttLangStreak = 0;
    std::string uttLangHeader, uttConfirmedLangHeader, uttLockedPrefix;
    uint64_t uttLockedAtFrames = 0, uttPrevTotalFrames = 0;
    size_t uttLockedAtSamples = 0, uttPrevSamples = 0;
    std::vector<std::string> uttPrevTailBpeTokens;
    bool uttHadSseTokenChunks = false;
    std::string uttPrevRawText, uttPrev2RawText;
    std::string uttFrozenSysCtx, uttFrozenWhisperPrompt, uttFrozenAsrHint;

    auto resetUttStreamState = [&]() {
        streamUttId = 0; uttDecodeCount = 0; uttLangStreak = 0;
        uttLangHeader.clear(); uttConfirmedLangHeader.clear(); uttLockedPrefix.clear();
        uttLockedAtFrames = uttPrevTotalFrames = 0; uttLockedAtSamples = uttPrevSamples = 0;
        uttPrevTailBpeTokens.clear(); uttHadSseTokenChunks = false;
        uttPrevRawText.clear(); uttPrev2RawText.clear();
        uttFrozenSysCtx.clear(); uttFrozenWhisperPrompt.clear(); uttFrozenAsrHint.clear();
    };

    while (true) {
        bool doUnload = false, doWarmup = false, hasTask = false;
        uint64_t gen = 0, taskEpoch = 0, unloadGen = 0, warmupGen = 0;
        AppConfig cfg;
        InstalledModel speechModel;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::shared_ptr<std::atomic<bool>> taskDecodeCancel;
        std::string testEp, testMd, extEp, extMd, extKey;
        LocalAsrDecodeTask task;

        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&]() {
                if (workerExit_) return true;
                if (unloadRequested_ || warmupPending_) return true;
                if (!sessionReady_) return true;
                return window_.hasPendingWork();
            });
            if (workerExit_ || (!sessionReady_ && !warmupPending_ && !unloadRequested_)) {
                workerRunning_ = false;
                if (worker_.joinable()) retiredWorkers_.push_back(std::move(worker_));
                idleCv_.notify_all();
                auto onRetire = onWorkerRetired_;
                lk.unlock();
                if (onRetire) onRetire();
                return;
            }

            if (unloadRequested_) {
                unloadRequested_ = false; unloadGen = unloadReqGen_; doUnload = true;
            } else if (warmupPending_) {
                warmupPending_ = false; warmupGen = warmupReqGen_;
                gen = activeGen_; cfg = cfgSnap_; speechModel = speechModel_; cancel = cancelFlag_;
                doWarmup = true;
            } else if (sessionReady_ && window_.tryPopNextTask(task)) {
                gen = activeGen_; taskEpoch = windowEpoch_.load(std::memory_order_acquire);
                cfg = cfgSnap_; speechModel = speechModel_;
                cancel = cancelFlag_; taskDecodeCancel = decodeCancel_.currentFlag();
                testEp = testEndpointOverride_; testMd = testModelOverride_;
                extEp = externalEndpoint_; extMd = externalModel_; extKey = externalApiKey_;
                hasTask = true;
            } else {
                continue;
            }
            workerBusy_ = true;
        }

        struct BusyGuard {
            LocalSpeechStream* self = nullptr;
            ~BusyGuard() {
                bool idle = false;
                {
                    std::lock_guard<std::mutex> lk(self->mu_);
                    self->workerBusy_ = false;
                    idle = (!self->warmupPending_ && !self->unloadRequested_);
                }
                if (idle) self->idleCv_.notify_all();
            }
        } busyGuard{ this };

        if (doUnload) {
            resetUttStreamState();
            bool stillUnload = false;
            { std::lock_guard<std::mutex> lk(mu_); stillUnload = (activeGen_ == unloadGen); }
            if (stillUnload) speechRuntime_.stopImmediate();
            continue;
        }

        const Callbacks cbs = copyCallbacks();
        if (!cancel || cancel->load(std::memory_order_acquire)) continue;

        auto emitTurn = [&](const CaptionTurnUpdate& upd) {
            const LocalSpeechStream* prevS = g_activeLocalCbStream;
            const uint64_t prevEp = g_activeLocalCbEpoch;
            g_activeLocalCbStream = this; g_activeLocalCbEpoch = taskEpoch;
            if (cbs.onTurnUpdate) cbs.onTurnUpdate(gen, upd);
            else if (upd.isFinal) { if (cbs.onFinalTranscript) cbs.onFinalTranscript(gen, upd.fullText); }
            else { if (cbs.onInterimTranscript) cbs.onInterimTranscript(gen, upd.fullText); }
            g_activeLocalCbStream = prevS; g_activeLocalCbEpoch = prevEp;
        };

        if (doWarmup) {
            if (warmupGen == gen) {
                std::string ep, alias, err;
                const bool ok = speechRuntime_.ensureReady(
                    cfg, speechModel, cancel.get(),
                    [&](const std::string& st) { if (cbs.onStatus) cbs.onStatus(gen, true, false, st, false); },
                    ep, alias, err);
                if (cbs.onStatus) {
                    if (ok) cbs.onStatus(gen, false, false, {}, true);
                    else if (err != "Cancelled") cbs.onStatus(gen, false, true, err, false);
                    else cbs.onStatus(gen, false, false, {}, false);
                }
            }
            continue;
        }
        if (!hasTask) continue;
        if (taskDecodeCancel && taskDecodeCancel->load(std::memory_order_acquire)) {
            resetUttStreamState();
            continue;
        }

        if (gen != streamGen || taskEpoch != streamEpoch || task.utteranceId != streamUttId) {
            streamGen = gen;
            streamEpoch = taskEpoch;
            resetUttStreamState();
            streamUttId = task.utteranceId;
            std::string asrHint, priorTail;
            if (cbs.queryContext) cbs.queryContext(gen, asrHint, priorTail);
            uttFrozenAsrHint = std::move(asrHint);
            uttFrozenSysCtx = buildLocalAsrSystemContext(uttFrozenAsrHint, priorTail, 280);
            uttFrozenWhisperPrompt = buildWhisperNaturalPrompt(uttFrozenAsrHint, priorTail, 240);
        }

        if (task.reuseCachedTranscript && !task.cachedFinalTranscript.empty()) {
            bool epochValid = false;
            { std::lock_guard<std::mutex> lk(mu_); epochValid = (activeGen_ == gen && windowEpoch_.load(std::memory_order_acquire) == taskEpoch); }
            if (!epochValid) { resetUttStreamState(); continue; }
            CaptionTurnUpdate upd;
            upd.turnId = task.utteranceId;
            upd.stablePrefix = task.cachedFinalTranscript;
            upd.fullText = task.cachedFinalTranscript;
            upd.isFinal = true;
            upd.atomicTurnRow = true;
            upd.detectedLanguageCode = filterLocalAsrDetectedLang(
                !task.cachedFinalLangHeader.empty() ? task.cachedFinalLangHeader : uttConfirmedLangHeader,
                task.cachedFinalTranscript);
            emitTurn(upd);
            resetUttStreamState();
            continue;
        }
        if (task.pcm16Mono.empty()) {
            if (task.isFinal) resetUttStreamState();
            continue;
        }

        decoding_.store(true, std::memory_order_release);
        struct DecodeGuard { std::atomic<bool>* flag; ~DecodeGuard() { flag->store(false, std::memory_order_release); } } decodeGuard{ &decoding_ };

        std::string speechEp, speechAlias, speechKey, speechErr;
        if (!testEp.empty()) {
            speechEp = testEp;
            speechAlias = testMd.empty() ? "qwen3-asr" : testMd;
        } else if (!extEp.empty()) {
            if (speechRuntime_.isRunning()) speechRuntime_.stopImmediate();
            speechEp = extEp;
            speechAlias = extMd.empty() ? "whisper-1" : extMd;
            speechKey = extKey;
        } else {
            bool emittedWarmupStatus = false;
            if (!speechRuntime_.ensureReady(
                    cfg, speechModel, cancel.get(),
                    [&](const std::string& st) { emittedWarmupStatus = true; if (cbs.onStatus) cbs.onStatus(gen, true, false, st, false); },
                    speechEp, speechAlias, speechErr)) {
                if (cbs.onStatus && speechErr != "Cancelled") cbs.onStatus(gen, false, true, speechErr, false);
                continue;
            }
            if (emittedWarmupStatus && cbs.onStatus) cbs.onStatus(gen, false, false, {}, true);
        }
        if (cancel->load(std::memory_order_acquire) ||
            (taskDecodeCancel && taskDecodeCancel->load(std::memory_order_acquire))) {
            resetUttStreamState();
            continue;
        }

        const bool isQwenAsrModel = toLowerAscii(speechAlias).find("qwen3-asr") != std::string::npos;
        const bool isSlightlyTrimmedFinal =
            task.isFinal &&
            ((uttPrevTotalFrames > 0 && task.totalFramesAtSnap > 0 && task.totalFramesAtSnap < uttPrevTotalFrames) ||
             (uttPrevSamples > 0 && task.pcm16Mono.size() < uttPrevSamples));
        if (isQwenAsrModel && uttDecodeCount >= 2u && !uttConfirmedLangHeader.empty() &&
            !uttPrevRawText.empty() && !uttPrev2RawText.empty() && !isSlightlyTrimmedFinal) {
            constexpr size_t kUnfixedBpeTokens = 5u;
            std::string rollbackCand;
            if (uttHadSseTokenChunks) {
                if (uttPrevTailBpeTokens.size() > kUnfixedBpeTokens) {
                    size_t safeKeep = uttPrevTailBpeTokens.size() - kUnfixedBpeTokens;
                    auto isWordByte = [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '\'';
                    };
                    while (safeKeep > 0 && safeKeep < uttPrevTailBpeTokens.size()) {
                        const std::string& leftTok = uttPrevTailBpeTokens[safeKeep - 1u];
                        const std::string& rightTok = uttPrevTailBpeTokens[safeKeep];
                        if (!leftTok.empty() && !rightTok.empty() &&
                            isWordByte(leftTok.back()) && isWordByte(rightTok.front())) {
                            --safeKeep;
                        } else break;
                    }
                    if (safeKeep > 0) {
                        std::string addition;
                        for (size_t k = 0; k < safeKeep; ++k) addition += uttPrevTailBpeTokens[k];
                        rollbackCand = trimAscii(uttLockedPrefix + addition);
                    }
                }
            } else {
                rollbackCand = computeQwenAsrStablePrefix(uttPrevRawText, 5, 8);
            }
            const std::string la2Cand = computeLocalAgreementPrefix(uttPrev2RawText, uttPrevRawText);
            std::string cand;
            if (!rollbackCand.empty() && !la2Cand.empty()) {
                cand = (rollbackCand.size() <= la2Cand.size()) ? rollbackCand : la2Cand;
            }
            if (!cand.empty() &&
                (uttLockedPrefix.empty() ||
                 (cand.size() > uttLockedPrefix.size() && cand.compare(0, uttLockedPrefix.size(), uttLockedPrefix) == 0))) {
                uttLockedPrefix = cand;
                // Account for the 5-token (~400ms / 20-frame) rollback margin so a 1-4 frame valley cut never nukes prefill!
                uttLockedAtFrames = (uttPrevTotalFrames > 20u) ? (uttPrevTotalFrames - 20u) : uttPrevTotalFrames;
                const size_t marginSamples = (kCaptionSampleRate * 400) / 1000;
                uttLockedAtSamples = (uttPrevSamples > marginSamples) ? (uttPrevSamples - marginSamples) : uttPrevSamples;
            }
        }

        const bool shorterValleyFinal =
            task.isFinal &&
            ((uttLockedAtFrames > 0 && task.totalFramesAtSnap > 0 && task.totalFramesAtSnap < uttLockedAtFrames) ||
             (uttLockedAtSamples > 0 && task.pcm16Mono.size() < uttLockedAtSamples));
        if (shorterValleyFinal) {
            uttLockedPrefix.clear();
            uttLockedAtFrames = 0;
            uttLockedAtSamples = 0;
        }

        EncodedAudioChunk wav;
        encodePcm16MonoToWav(task.pcm16Mono.data(), task.pcm16Mono.size(), kCaptionSampleRate, wav.bytes);
        wav.mimeType = "audio/wav"; wav.formatTag = "wav"; wav.fileExt = "wav";

        const double clipSec = static_cast<double>(task.pcm16Mono.size()) / static_cast<double>(kCaptionSampleRate);
        const int timeoutMs = std::clamp(cfg.ai.timeoutMs, 6000, 15000);

        ai_detail::ChatCallRequest asrReq;
        asrReq.endpoint = speechEp;
        asrReq.model = speechAlias;
        asrReq.apiKey = speechKey;
        if (isQwenAsrModel) {
            if (!uttFrozenSysCtx.empty()) asrReq.systemPrompt = uttFrozenSysCtx;
        } else {
            asrReq.systemPrompt =
                "Transcribe ONLY the spoken words in the attached audio verbatim in their original language "
                "with natural punctuation. Output nothing if there is no intelligible human speech.";
            if (!uttFrozenSysCtx.empty()) asrReq.systemPrompt += "\n" + uttFrozenSysCtx;
        }
        asrReq.includeEmptySystemPrompt = isQwenAsrModel;
        if (isQwenAsrModel && !uttConfirmedLangHeader.empty() && !uttLockedPrefix.empty()) {
            asrReq.assistantPrefix = uttConfirmedLangHeader + "<asr_text>" + uttLockedPrefix;
        }
        asrReq.audioBytes = &wav.bytes;
        asrReq.audioMimeType = "audio/wav";
        asrReq.audioFormatTag = "wav";
        const std::atomic<bool>* httpCancel = taskDecodeCancel ? taskDecodeCancel.get() : cancel.get();
        asrReq.maxTokens = 320;
        asrReq.timeoutMs = timeoutMs;
        asrReq.cancelFlag = httpCancel;
        asrReq.schema = ai_detail::AiJsonSchemaKind::None;
        asrReq.allowLocalTransientRetry = true;
        asrReq.allowHedge = false;

        const uint64_t t0 = platform::monotonicMs();
        const std::string asrCapKey = ai_detail::normalizeEndpointUrl(speechEp) + "|" + toLowerAscii(trimAscii(speechAlias));
        const bool explicitMultipartUrl = isExplicitMultipartAsrEndpoint(speechEp);
        const bool preferMultipart = explicitMultipartUrl ||
                                     (!extEp.empty() && isMultipartAsrModelName(speechAlias)) ||
                                     ExternalAsrMultipartCache::instance().prefersMultipart(asrCapKey);

        std::string acc;
        std::vector<std::string> streamedDeltas;
        std::string transcript, decodeErr;
        bool nativeSilence = false;
        auto onStreamDelta = [&](const std::string& delta) {
            if (cancel && cancel->load(std::memory_order_relaxed) && taskDecodeCancel) {
                signalCancel(*taskDecodeCancel);
                return;
            }
            acc += delta;
            if (!delta.empty()) streamedDeltas.push_back(delta);
        };

        if (preferMultipart) {
            if (executeAudioTranscriptionsMultipart(speechEp, speechAlias, speechKey, wav, uttFrozenWhisperPrompt, timeoutMs,
                                                    httpCancel, transcript, decodeErr, /*sendTemperatureZero=*/true)) {
                transcript = sanitizeCaptionTranscript(stripQwenAsrWireHeader(std::move(transcript)), !task.isFinal);
            } else if (!explicitMultipartUrl && !cancel->load(std::memory_order_acquire) &&
                       !(taskDecodeCancel && taskDecodeCancel->load(std::memory_order_acquire))) {
                ai_detail::ChatCallResponse fbResp = ai_detail::executeChatCompletionStream(asrReq, onStreamDelta);
                if (fbResp.ok) {
                    decodeErr.clear();
                    const std::string rawBody = acc.empty() ? fbResp.assistantText : acc;
                    transcript = sanitizeCaptionTranscript(stripQwenAsrWireHeader(rawBody), !task.isFinal);
                }
            }
        } else {
            ai_detail::ChatCallResponse resp = ai_detail::executeChatCompletionStream(asrReq, onStreamDelta);

            if (!resp.ok) {
                // Clear failed stream deltas so partial tokens never corrupt BPE rollback state!
                streamedDeltas.clear();
                if (!executeAudioTranscriptionsMultipart(speechEp, speechAlias, speechKey, wav, uttFrozenWhisperPrompt, timeoutMs,
                                                         httpCancel, transcript, decodeErr, /*sendTemperatureZero=*/true)) {
                    if (decodeErr.empty()) decodeErr = resp.error;
                } else {
                    ExternalAsrMultipartCache::instance().rememberMultipart(asrCapKey);
                    transcript = sanitizeCaptionTranscript(stripQwenAsrWireHeader(std::move(transcript)), !task.isFinal);
                }
            } else {
                const std::string rawBody = acc.empty() ? resp.assistantText : acc;
                std::string parsedLang;
                if (parseQwenAsrLanguageHeader(resp.reasoningText, rawBody, parsedLang, nativeSilence)) {
                    if (asrReq.assistantPrefix.empty() && !parsedLang.empty()) {
                        if (parsedLang == uttLangHeader) ++uttLangStreak;
                        else { uttLangHeader = parsedLang; uttLangStreak = 1u; }
                        if (uttLangStreak >= 2u) uttConfirmedLangHeader = uttLangHeader;
                    }
                }
                if (!(nativeSilence && uttLockedPrefix.empty())) {
                    const std::string combined = !asrReq.assistantPrefix.empty()
                        ? combinePrefilledAsrOutput(uttLockedPrefix, rawBody)
                        : stripQwenAsrWireHeader(rawBody);
                    transcript = sanitizeCaptionTranscript(combined, /*streamingPartial=*/!task.isFinal);
                }
            }
        }

        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        if (cancel->load(std::memory_order_acquire) ||
            (taskDecodeCancel && taskDecodeCancel->load(std::memory_order_acquire))) {
            resetUttStreamState();
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            if (activeGen_ != gen || windowEpoch_.load(std::memory_order_acquire) != taskEpoch) {
                resetUttStreamState();
                continue;
            }
            lastActivityMs_ = platform::monotonicMs();
            window_.adaptToDecodeLatencyMs(elapsedMs);
        }

        const std::string effLangForFinal = !uttConfirmedLangHeader.empty()
            ? uttConfirmedLangHeader
            : ((clipSec >= 1.2 || task.trailingSilenceFrames >= 6u) ? uttLangHeader : std::string{});

        if (!decodeErr.empty()) {
            if (decodeErr != "Cancelled" && cbs.onStatus) cbs.onStatus(gen, false, true, decodeErr, false);
            if (task.isFinal) {
                if (!shorterValleyFinal && !uttPrevRawText.empty()) {
                    CaptionTurnUpdate upd;
                    upd.turnId = task.utteranceId;
                    upd.stablePrefix = uttPrevRawText;
                    upd.fullText = uttPrevRawText;
                    upd.isFinal = true;
                    upd.atomicTurnRow = true;
                    upd.detectedLanguageCode = filterLocalAsrDetectedLang(effLangForFinal, uttPrevRawText);
                    emitTurn(upd);
                } else if (uttDecodeCount > 0) {
                    CaptionTurnUpdate sealUpd;
                    sealUpd.turnId = task.utteranceId;
                    sealUpd.isFinal = true;
                    sealUpd.atomicTurnRow = true;
                    emitTurn(sealUpd);
                }
                resetUttStreamState();
            }
            continue;
        }

        if (transcript.empty() ||
            isLocalAsrSystemPromptEcho(transcript, uttFrozenAsrHint, uttFrozenSysCtx) ||
            !isPlausibleSpeechForAudioDuration(transcript, {}, clipSec)) {
            if (task.isFinal) {
                // Never emit post-cut `uttPrevRawText` if this was a rewound `shorterValleyFinal`!
                if (!shorterValleyFinal && !uttPrevRawText.empty()) {
                    CaptionTurnUpdate upd;
                    upd.turnId = task.utteranceId;
                    upd.stablePrefix = uttPrevRawText;
                    upd.fullText = uttPrevRawText;
                    upd.isFinal = true;
                    upd.atomicTurnRow = true;
                    upd.detectedLanguageCode = filterLocalAsrDetectedLang(effLangForFinal, uttPrevRawText);
                    emitTurn(upd);
                } else if (uttDecodeCount > 0) {
                    CaptionTurnUpdate sealUpd;
                    sealUpd.turnId = task.utteranceId;
                    sealUpd.isFinal = true;
                    sealUpd.atomicTurnRow = true;
                    emitTurn(sealUpd);
                }
                resetUttStreamState();
            }
            continue;
        }

        ++uttDecodeCount;
        uttPrev2RawText = std::move(uttPrevRawText);
        uttPrevRawText = transcript;
        uttPrevTotalFrames = task.totalFramesAtSnap;
        uttPrevSamples = task.pcm16Mono.size();
        const auto cleanDeltas = stripWireHeadersFromBpeChunks(streamedDeltas);
        auto isPerTokenBpeStream = [](const std::vector<std::string>& chunks) -> bool {
            if (chunks.size() < 2u) return false;
            for (const auto& ch : chunks) {
                if (ch.size() > 16u) return false;
                size_t firstNonWs = 0;
                while (firstNonWs < ch.size() && (ch[firstNonWs] == ' ' || ch[firstNonWs] == '\t')) ++firstNonWs;
                // Allow trailing space after punctuation tokens (e.g. ", " or ". ") while rejecting multi-word chunks!
                const size_t sp = (firstNonWs < ch.size()) ? ch.find(' ', firstNonWs) : std::string::npos;
                if (sp != std::string::npos && ch.find_first_not_of(" \t", sp) != std::string::npos) return false;
            }
            return true;
        };
        bool echoedLockedPrefix = false;
        if (!asrReq.assistantPrefix.empty() && !uttLockedPrefix.empty()) {
            std::string joinedDeltas;
            for (const auto& cd : cleanDeltas) joinedDeltas += cd;
            const std::string nPref = normalizeCaptionCompareKey(uttLockedPrefix);
            const std::string nDel = normalizeCaptionCompareKey(joinedDeltas);
            if (!nPref.empty() && nDel.size() >= nPref.size() && nDel.compare(0, nPref.size(), nPref) == 0) {
                echoedLockedPrefix = true;
            }
        }
        uttPrevTailBpeTokens.clear();
        uttHadSseTokenChunks = !echoedLockedPrefix && isPerTokenBpeStream(cleanDeltas);
        if (uttHadSseTokenChunks) uttPrevTailBpeTokens = cleanDeltas;

        char durBuf[24];
        std::snprintf(durBuf, sizeof(durBuf), "%.2fs", clipSec);
        const std::string logLangCode = mapQwenAsrLanguageHeaderToBcp47(
            !uttConfirmedLangHeader.empty() ? uttConfirmedLangHeader : uttLangHeader);
        logInfo("LiveCaption [LocalSpeech " + speechAlias + "] " +
                (task.isFinal ? "FINAL " : "live ") + "utt=" + std::to_string(task.utteranceId) +
                " win=" + std::string(durBuf) +
                (logLangCode.empty() ? "" : (" lang=" + logLangCode + (uttConfirmedLangHeader.empty() ? "?" : ""))) +
                (uttLockedPrefix.empty() ? "" : (" prefill=" + std::to_string(uttLockedPrefix.size()) + "B")) +
                " latency=" + std::to_string(elapsedMs) + "ms");

        if (task.isFinal) {
            CaptionTurnUpdate upd;
            upd.turnId = task.utteranceId;
            upd.stablePrefix = transcript;
            upd.fullText = transcript;
            upd.isFinal = true;
            upd.atomicTurnRow = true;
            upd.detectedLanguageCode = filterLocalAsrDetectedLang(effLangForFinal, transcript);
            emitTurn(upd);
            resetUttStreamState();
        } else {
            const std::string cacheLangHeader = !uttConfirmedLangHeader.empty()
                ? uttConfirmedLangHeader : ((task.trailingSilenceFrames >= 6u) ? uttLangHeader : std::string{});
            bool deliverInterim = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (activeGen_ == gen && windowEpoch_.load(std::memory_order_acquire) == taskEpoch &&
                    window_.recordInterimResult(task.utteranceId, task.totalVoicedAtSnap,
                                                task.trailingSilenceFrames, transcript,
                                                task.totalFramesAtSnap, cacheLangHeader)) {
                    deliverInterim = true;
                }
            }
            if (deliverInterim) {
                CaptionTurnUpdate upd;
                upd.turnId = task.utteranceId;
                upd.stablePrefix = uttLockedPrefix;
                upd.fullText = transcript;
                upd.isFinal = false;
                upd.atomicTurnRow = true;
                upd.detectedLanguageCode = filterLocalAsrDetectedLang(cacheLangHeader, transcript);
                upd.speakerPaused = (task.trailingSilenceFrames >= 6u || task.maxSilenceFramesSinceSnap >= 9u);
                emitTurn(upd);
            }
        }
    }
}

} // namespace hoverdict
