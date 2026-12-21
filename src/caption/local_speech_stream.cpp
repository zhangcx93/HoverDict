#include "caption/local_speech_stream.h"
#include "ai/ai_chat_transport.h"
#include "ai/http_client.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>

namespace hoverdict {

namespace {

bool executeLocalSpeechMultipartFallback(const std::string& chatOrBaseEndpoint,
                                         const std::string& modelAlias,
                                         const EncodedAudioChunk& wav,
                                         const std::string& promptHint,
                                         int timeoutMs,
                                         const std::atomic<bool>* cancelFlag,
                                         std::string& outTranscript,
                                         std::string& outError) {
    outTranscript.clear();
    outError.clear();
    const std::string base = ai_detail::extractEndpointBaseForApi(ai_detail::normalizeEndpointUrl(chatOrBaseEndpoint));
    if (base.empty()) {
        outError = "Invalid local speech endpoint URL";
        return false;
    }
    const std::string url = base + "/v1/audio/transcriptions";
    const std::string boundary = "----HoverDictLocalSpeechBoundary8d3f1c7a";

    std::string body;
    body.reserve(wav.bytes.size() + 1024);
    auto addField = [&](const char* name, const std::string& val) {
        body += "--" + boundary + "\r\n";
        body += std::string("Content-Disposition: form-data; name=\"") + name + "\"\r\n\r\n";
        body += val + "\r\n";
    };
    addField("model", modelAlias);
    addField("response_format", "json");
    addField("temperature", "0");
    if (!promptHint.empty()) addField("prompt", promptHint);

    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n";
    body += "Content-Type: audio/wav\r\n\r\n";
    body.append(reinterpret_cast<const char*>(wav.bytes.data()), wav.bytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    const std::string hdrs = "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
    HttpResponse resp = httpPostJson(url, body, "", timeoutMs, cancelFlag, hdrs);
    if (!resp.ok()) {
        outError = resp.error.empty() ? ai_detail::extractApiErrorMessage(resp.statusCode, resp.body) : resp.error;
        return false;
    }
    JsonValue j;
    if (JsonValue::parse(resp.body, j) && j.isObject() && j.get("text").isString()) {
        outTranscript = sanitizeCaptionTranscript(j.get("text").asString());
        return true;
    }
    const std::string trimmed = trimAscii(resp.body);
    const std::string headLow = toLowerAscii(trimmed.substr(0, std::min<size_t>(32, trimmed.size())));
    if (headLow.rfind("<!doctype", 0) == 0 || headLow.rfind("<html", 0) == 0 ||
        (!trimmed.empty() && trimmed.front() == '{')) {
        outError = "Unexpected local transcription response";
        return false;
    }
    outTranscript = sanitizeCaptionTranscript(trimmed);
    return true;
}

// Reconstructs the full utterance transcript when native assistant prefill (`lockedPrefix`) was sent:
// - `llama-server` SSE streams ONLY continuation tokens (`deltaAcc`), e.g. `" we have never..."`
// - Non-streaming JSON responses (or mock servers) may return `lockedPrefix + continuation` already combined.
std::string combinePrefilledAsrOutput(const std::string& lockedPrefix, const std::string& rawOutput) {
    if (lockedPrefix.empty()) return rawOutput;
    std::string body = rawOutput;
    const size_t asrTag = body.find("<asr_text>");
    if (asrTag != std::string::npos) {
        body = body.substr(asrTag + 10);
    }
    const std::string trimmedBody = trimAscii(body);
    if (trimmedBody.empty()) return lockedPrefix;

    const std::string normPref = normalizeCaptionCompareKey(lockedPrefix);
    const std::string normBody = normalizeCaptionCompareKey(trimmedBody);
    if (!normPref.empty() && normBody.size() >= normPref.size() &&
        normBody.compare(0, normPref.size(), normPref) == 0) {
        return trimmedBody;
    }
    return lockedPrefix + body;
}

} // namespace

LocalSpeechStream::LocalSpeechStream() = default;

LocalSpeechStream::~LocalSpeechStream() {
    shutdownBlocking();
    shutdownWorker();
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
    if (workerExit_ || worker_.joinable()) return;
    worker_ = std::thread([this]() { workerLoop(); });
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
                                         bool requestWarmup) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (workerExit_) return;
        const bool newGen = (activeGen_ != gen);
        const bool modelChanged = (speechModel_.modelPath != speechModel.modelPath ||
                                   speechModel_.mmprojPath != speechModel.mmprojPath);
        activeGen_ = gen;
        cfgSnap_ = cfg;
        speechModel_ = speechModel;
        cancelFlag_ = cancelFlag;
        sessionReady_ = true;
        unloadRequested_ = false;
        if (newGen) {
            paused_ = false;
            window_.reset();
        }
        if ((requestWarmup || modelChanged) && testEndpointOverride_.empty()) {
            warmupPending_ = true;
            warmupReqGen_ = gen;
        }
        ensureWorkerStartedLocked();
    }
    cv_.notify_one();
}

bool LocalSpeechStream::pushPcm16(const int16_t* samples, size_t count, bool acceptAudio) {
    bool hearing = false;
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!acceptAudio || paused_ || !sessionReady_ || workerExit_) {
            return false;
        }
        window_.feedPcm16(samples, count);
        hearing = window_.isHearingSpeech();
        notify = window_.hasPendingWork();
    }
    if (notify) cv_.notify_one();
    return hearing;
}

void LocalSpeechStream::updatePromptHint(const std::string& hint) {
    std::lock_guard<std::mutex> lk(mu_);
    cachedPromptHint_ = trimAscii(truncateUtf8Bytes(trimAscii(hint), 200));
}

void LocalSpeechStream::setPaused(bool paused) {
    std::lock_guard<std::mutex> lk(mu_);
    if (paused_ == paused) return;
    paused_ = paused;
    window_.reset();
}

void LocalSpeechStream::flushActiveSpeech() {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        window_.flush();
        notify = window_.hasPendingWork();
    }
    if (notify) cv_.notify_one();
}

void LocalSpeechStream::resetWindow() {
    std::lock_guard<std::mutex> lk(mu_);
    window_.reset();
}

void LocalSpeechStream::requestStopAndUnload(uint64_t newGen) {
    speechRuntime_.requestAbort();
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeGen_ = newGen;
        unloadReqGen_ = newGen;
        sessionReady_ = false;
        paused_ = false;
        warmupPending_ = false;
        window_.reset();
        if (worker_.joinable() || speechRuntime_.isRunning()) {
            unloadRequested_ = true;
        }
    }
    cv_.notify_all();
}

void LocalSpeechStream::shutdownBlocking() {
    speechRuntime_.requestAbort();
    {
        std::unique_lock<std::mutex> lk(mu_);
        sessionReady_ = false;
        paused_ = false;
        warmupPending_ = false;
        unloadRequested_ = false;
        window_.reset();
        cv_.notify_all();
        idleCv_.wait(lk, [&]() {
            return !workerBusy_ && !warmupPending_ && !unloadRequested_;
        });
    }
    speechRuntime_.stopImmediate();
}

void LocalSpeechStream::shutdownWorker() {
    speechRuntime_.requestAbort();
    {
        std::lock_guard<std::mutex> lk(mu_);
        workerExit_ = true;
        sessionReady_ = false;
        warmupPending_ = false;
        unloadRequested_ = false;
        window_.reset();
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    setCallbacks({});
}

bool LocalSpeechStream::hasActiveWork() const {
    if (decoding_.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lk(mu_);
    return window_.hasPendingWork();
}

void LocalSpeechStream::workerLoop() {
    // Native Qwen3-ASR per-utterance streaming state (worker-thread owned):
    // - `unfixed_chunk_num = 2`: first 2 decodes run cold-start without assistant prefix
    //   so Qwen3-ASR detects `language <Lang>` cleanly and establishes initial acoustic context.
    // - Decode >= 3: passes `language <Lang><asr_text><lockedPrefix>` as native assistant prefill
    //   (rolling back 5 words / 8 CJK chars), locking earlier words via model conditioning itself!
    // - `frozenSysCtx` stays immutable across all decodes of the same utterance for KV-cache reuse.
    uint64_t streamGen = 0;
    uint64_t streamUttId = 0;
    uint32_t uttDecodeCount = 0;
    std::string uttLangHeader;
    std::string uttConfirmedLangHeader;
    uint32_t uttLangStreak = 0;
    std::string uttLockedPrefix;
    uint64_t uttLockedAtFrames = 0;
    size_t uttLockedAtSamples = 0;
    uint64_t uttPrevTotalFrames = 0;
    size_t uttPrevSamples = 0;
    std::vector<std::string> uttPrevTailBpeTokens; // Exact SSE BPE tokens AFTER `uttLockedPrefix` (never bisects CJK!)
    bool uttHadSseTokenChunks = false;
    std::string uttPrevRawText;
    std::string uttFrozenSysCtx;
    std::string uttFrozenAsrHint;

    auto resetUttStreamState = [&]() {
        streamUttId = 0;
        uttDecodeCount = 0;
        uttLangHeader.clear();
        uttConfirmedLangHeader.clear();
        uttLangStreak = 0;
        uttLockedPrefix.clear();
        uttLockedAtFrames = 0;
        uttLockedAtSamples = 0;
        uttPrevTotalFrames = 0;
        uttPrevSamples = 0;
        uttPrevTailBpeTokens.clear();
        uttHadSseTokenChunks = false;
        uttPrevRawText.clear();
        uttFrozenSysCtx.clear();
        uttFrozenAsrHint.clear();
    };

    while (true) {
        bool doUnload = false;
        bool doWarmup = false;
        bool hasTask = false;
        uint64_t gen = 0;
        uint64_t unloadGen = 0;
        uint64_t warmupGen = 0;
        AppConfig cfg;
        InstalledModel speechModel;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::string promptHintSnap;
        std::string testEp, testMd;
        LocalAsrDecodeTask task;

        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&]() {
                if (workerExit_) return true;
                if (unloadRequested_ || warmupPending_) return true;
                if (sessionReady_ && window_.hasPendingWork()) return true;
                return false;
            });
            if (workerExit_) break;

            if (unloadRequested_) {
                unloadRequested_ = false;
                unloadGen = unloadReqGen_;
                doUnload = true;
            } else if (warmupPending_) {
                warmupPending_ = false;
                warmupGen = warmupReqGen_;
                gen = activeGen_;
                cfg = cfgSnap_;
                speechModel = speechModel_;
                cancel = cancelFlag_;
                doWarmup = true;
            } else if (sessionReady_ && window_.tryPopNextTask(task)) {
                gen = activeGen_;
                cfg = cfgSnap_;
                speechModel = speechModel_;
                cancel = cancelFlag_;
                promptHintSnap = cachedPromptHint_;
                testEp = testEndpointOverride_;
                testMd = testModelOverride_;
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
            {
                std::lock_guard<std::mutex> lk(mu_);
                stillUnload = (activeGen_ == unloadGen);
            }
            if (stillUnload) {
                speechRuntime_.stopImmediate();
            }
            continue;
        }

        const Callbacks cbs = copyCallbacks();
        if (!cancel || cancel->load(std::memory_order_acquire)) continue;

        auto emitTurn = [&](const CaptionTurnUpdate& upd) {
            if (cbs.onTurnUpdate) {
                cbs.onTurnUpdate(gen, upd);
            } else if (upd.isFinal) {
                if (cbs.onFinalTranscript) cbs.onFinalTranscript(gen, upd.fullText);
            } else {
                if (cbs.onInterimTranscript) cbs.onInterimTranscript(gen, upd.fullText);
            }
        };

        if (doWarmup) {
            if (warmupGen == gen) {
                std::string ep, alias, err;
                const bool ok = speechRuntime_.ensureReady(
                    cfg, speechModel, cancel.get(),
                    [&](const std::string& st) {
                        if (cbs.onStatus) cbs.onStatus(gen, /*warming=*/true, /*isErr=*/false, st, false);
                    },
                    ep, alias, err);
                if (cbs.onStatus) {
                    if (ok) cbs.onStatus(gen, /*warming=*/false, /*isErr=*/false, {}, /*resetListening=*/true);
                    else if (err != "Cancelled") cbs.onStatus(gen, /*warming=*/false, /*isErr=*/true, err, false);
                    else cbs.onStatus(gen, /*warming=*/false, /*isErr=*/false, {}, false);
                }
            }
            continue;
        }

        if (!hasTask) continue;

        if (gen != streamGen || task.utteranceId != streamUttId) {
            streamGen = gen;
            resetUttStreamState();
            streamUttId = task.utteranceId;

            std::string asrHint = promptHintSnap;
            std::string priorTail;
            if (cbs.queryContext) {
                std::string queriedHint;
                cbs.queryContext(gen, queriedHint, priorTail);
                if (!queriedHint.empty()) asrHint = std::move(queriedHint);
            }
            uttFrozenAsrHint = std::move(asrHint);
            uttFrozenSysCtx = buildLocalAsrSystemContext(uttFrozenAsrHint, priorTail, 280);
        }

        // Zero-cost finalization fast path: interim pass already decoded all voiced frames with clean tail silence!
        if (task.reuseCachedTranscript && !task.cachedFinalTranscript.empty()) {
            CaptionTurnUpdate upd;
            upd.turnId = task.utteranceId;
            upd.stablePrefix = task.cachedFinalTranscript;
            upd.fullText = task.cachedFinalTranscript;
            upd.isFinal = true;
            upd.atomicTurnRow = true;
            upd.detectedLanguageCode = mapQwenAsrLanguageHeaderToBcp47(
                !task.cachedFinalLangHeader.empty() ? task.cachedFinalLangHeader : uttConfirmedLangHeader);
            emitTurn(upd);
            resetUttStreamState();
            continue;
        }
        if (task.pcm16Mono.empty()) {
            if (task.isFinal) resetUttStreamState();
            continue;
        }

        decoding_.store(true, std::memory_order_release);
        struct DecodeGuard {
            std::atomic<bool>* flag;
            ~DecodeGuard() { flag->store(false, std::memory_order_release); }
        } decodeGuard{ &decoding_ };

        std::string speechEp, speechAlias, speechErr;
        if (!testEp.empty()) {
            speechEp = testEp;
            speechAlias = testMd.empty() ? "qwen3-asr" : testMd;
        } else if (!speechRuntime_.ensureReady(
                       cfg, speechModel, cancel.get(),
                       [&](const std::string& st) {
                           if (cbs.onStatus) cbs.onStatus(gen, /*warming=*/true, /*isErr=*/false, st, false);
                       },
                       speechEp, speechAlias, speechErr)) {
            if (cbs.onStatus && speechErr != "Cancelled") {
                cbs.onStatus(gen, /*warming=*/false, /*isErr=*/true, speechErr, false);
            }
            continue;
        }
        if (cancel->load(std::memory_order_acquire)) continue;

        // Advance native assistant prefill prefix monotonically after cold-start `unfixed_chunk_num = 2`.
        // Prefer exact SSE BPE token rollback (`unfixed_token_num = 5` matching official Qwen3-ASR) so
        // multi-character CJK BPE tokens (e.g. "实时") are NEVER bisected mid-token (prevents stutters & 2x speedup).
        const bool isQwenAsrModel = toLowerAscii(speechAlias).find("qwen3-asr") != std::string::npos;
        if (isQwenAsrModel && uttDecodeCount >= 2u && !uttConfirmedLangHeader.empty() && !uttPrevRawText.empty()) {
            constexpr size_t kUnfixedBpeTokens = 5u;
            std::string cand;
            if (uttHadSseTokenChunks) {
                if (uttPrevTailBpeTokens.size() > kUnfixedBpeTokens) {
                    size_t safeKeep = uttPrevTailBpeTokens.size() - kUnfixedBpeTokens;
                    auto isAsciiWord = [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '\'';
                    };
                    // Avoid slicing inside an English/ASCII subword pair across BPE chunks.
                    while (safeKeep > 0 && safeKeep < uttPrevTailBpeTokens.size()) {
                        const std::string& leftTok = uttPrevTailBpeTokens[safeKeep - 1u];
                        const std::string& rightTok = uttPrevTailBpeTokens[safeKeep];
                        if (!leftTok.empty() && !rightTok.empty() &&
                            isAsciiWord(leftTok.back()) && isAsciiWord(rightTok.front())) {
                            --safeKeep;
                        } else {
                            break;
                        }
                    }
                    if (safeKeep > 0) {
                        std::string addition;
                        for (size_t k = 0; k < safeKeep; ++k) addition += uttPrevTailBpeTokens[k];
                        cand = trimAscii(uttLockedPrefix + addition);
                    }
                }
            } else {
                cand = computeQwenAsrStablePrefix(uttPrevRawText, /*unfixedWords=*/5, /*unfixedCjkChars=*/8);
            }
            if (!cand.empty()) {
                if (uttLockedPrefix.empty()) {
                    uttLockedPrefix = cand;
                    uttLockedAtFrames = uttPrevTotalFrames;
                    uttLockedAtSamples = uttPrevSamples;
                } else if (cand.size() > uttLockedPrefix.size() &&
                           cand.compare(0, uttLockedPrefix.size(), uttLockedPrefix) == 0) {
                    uttLockedPrefix = cand;
                    uttLockedAtFrames = uttPrevTotalFrames;
                    uttLockedAtSamples = uttPrevSamples;
                }
            }
        }

        // If a monologue valley-cut `FINAL` rewound to an earlier breath pause shorter than the
        // live snapshot that produced `uttLockedPrefix`, never force post-cut words onto the shorter clip.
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
        wav.mimeType = "audio/wav";
        wav.formatTag = "wav";
        wav.fileExt = "wav";

        const double clipSec = static_cast<double>(task.pcm16Mono.size()) / static_cast<double>(kCaptionSampleRate);
        const int timeoutMs = std::clamp(cfg.ai.timeoutMs, 6000, 15000);

        ai_detail::ChatCallRequest asrReq;
        asrReq.endpoint = speechEp;
        asrReq.model = speechAlias;
        if (!uttFrozenSysCtx.empty()) asrReq.systemPrompt = uttFrozenSysCtx;
        // Qwen3-ASR's chat template expects `<|im_start|>system\n<|im_end|>` even when context is empty;
        // omitting the system turn puts silence out-of-distribution and disables native `language None` detection!
        asrReq.includeEmptySystemPrompt = isQwenAsrModel;
        if (isQwenAsrModel && !uttConfirmedLangHeader.empty() && !uttLockedPrefix.empty()) {
            asrReq.assistantPrefix = uttConfirmedLangHeader + "<asr_text>" + uttLockedPrefix;
        }
        asrReq.audioBytes = &wav.bytes;
        asrReq.audioMimeType = "audio/wav";
        asrReq.audioFormatTag = "wav";
        asrReq.maxTokens = 320;
        asrReq.timeoutMs = timeoutMs;
        asrReq.cancelFlag = cancel.get();
        asrReq.schema = ai_detail::AiJsonSchemaKind::None;
        asrReq.allowLocalTransientRetry = true;
        asrReq.allowHedge = false;

        const uint64_t t0 = platform::monotonicMs();
        std::string acc;
        std::vector<std::string> streamedDeltas;
        ai_detail::ChatCallResponse resp = ai_detail::executeChatCompletionStream(
            asrReq, [&](const std::string& delta) {
                acc += delta;
                if (!delta.empty()) streamedDeltas.push_back(delta);
            });

        std::string transcript;
        std::string decodeErr;
        bool nativeSilence = false;
        if (!resp.ok) {
            if (!executeLocalSpeechMultipartFallback(speechEp, speechAlias, wav, uttFrozenSysCtx, timeoutMs,
                                                     cancel.get(), transcript, decodeErr)) {
                if (decodeErr.empty()) decodeErr = resp.error;
            }
        } else {
            const std::string rawBody = acc.empty() ? resp.assistantText : acc;
            std::string parsedLang;
            if (parseQwenAsrLanguageHeader(resp.reasoningText, rawBody, parsedLang, nativeSilence)) {
                // Always re-evaluate detected language on unprefilled cold-start decodes and require
                // 2 consecutive identical detections before confirming, so a noisy 0.56s onset frame
                // can never permanently lock a wrong language onto a 20s utterance.
                if (asrReq.assistantPrefix.empty() && !parsedLang.empty()) {
                    if (parsedLang == uttLangHeader) {
                        ++uttLangStreak;
                    } else {
                        uttLangHeader = parsedLang;
                        uttLangStreak = 1u;
                    }
                    if (uttLangStreak >= 2u) {
                        uttConfirmedLangHeader = uttLangHeader;
                    }
                }
            }
            if (!(nativeSilence && uttLockedPrefix.empty())) {
                const std::string combined = !asrReq.assistantPrefix.empty()
                    ? combinePrefilledAsrOutput(uttLockedPrefix, rawBody)
                    : rawBody;
                transcript = sanitizeCaptionTranscript(combined, /*streamingPartial=*/!task.isFinal);
            }
        }

        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        if (cancel->load(std::memory_order_acquire)) continue;

        {
            std::lock_guard<std::mutex> lk(mu_);
            if (activeGen_ != gen) continue;
            window_.adaptToDecodeLatencyMs(elapsedMs);
        }

        if (!decodeErr.empty()) {
            if (decodeErr != "Cancelled" && cbs.onStatus) {
                cbs.onStatus(gen, /*warming=*/false, /*isErr=*/true, decodeErr, false);
            }
            if (task.isFinal) resetUttStreamState();
            continue;
        }

        const std::string effLangForFinal = !uttConfirmedLangHeader.empty()
            ? uttConfirmedLangHeader
            : ((clipSec >= 1.2) ? uttLangHeader : std::string{});

        if (transcript.empty() ||
            isLocalAsrSystemPromptEcho(transcript, uttFrozenAsrHint, uttFrozenSysCtx) ||
            !isPlausibleSpeechForAudioDuration(transcript, {}, clipSec)) {
            if (task.isFinal) {
                if (!uttPrevRawText.empty()) {
                    CaptionTurnUpdate upd;
                    upd.turnId = task.utteranceId;
                    upd.stablePrefix = uttPrevRawText;
                    upd.fullText = uttPrevRawText;
                    upd.isFinal = true;
                    upd.atomicTurnRow = true;
                    upd.detectedLanguageCode = mapQwenAsrLanguageHeaderToBcp47(effLangForFinal);
                    emitTurn(upd);
                }
                resetUttStreamState();
            }
            continue;
        }

        ++uttDecodeCount;
        uttPrevRawText = transcript;
        uttPrevTotalFrames = task.totalFramesAtSnap;
        uttPrevSamples = task.pcm16Mono.size();
        // Record exact newly streamed BPE token chunks after `uttLockedPrefix` when the server
        // streamed individual BPE tokens (no coalesced multi-word chunks), so CJK multi-char BPE
        // tokens (e.g. "实时") are never bisected on rollback.
        auto isPerTokenBpeStream = [](const std::vector<std::string>& chunks) -> bool {
            if (chunks.size() < 2u) return false;
            for (const auto& ch : chunks) {
                if (ch.size() > 16u) return false;
                // A single BPE token may start with a leading space (" world"), never contain an internal word space.
                size_t firstNonWs = 0;
                while (firstNonWs < ch.size() && (ch[firstNonWs] == ' ' || ch[firstNonWs] == '\t')) ++firstNonWs;
                if (firstNonWs < ch.size() && ch.find(' ', firstNonWs) != std::string::npos) return false;
            }
            return true;
        };
        uttPrevTailBpeTokens.clear();
        uttHadSseTokenChunks = isPerTokenBpeStream(streamedDeltas);
        if (uttHadSseTokenChunks) {
            uttPrevTailBpeTokens = std::move(streamedDeltas);
        }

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
            upd.detectedLanguageCode = mapQwenAsrLanguageHeaderToBcp47(effLangForFinal);
            emitTurn(upd);
            resetUttStreamState();
        } else {
            bool deliverInterim = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (activeGen_ == gen &&
                    window_.recordInterimResult(task.utteranceId, task.totalVoicedAtSnap,
                                                task.trailingSilenceFrames, transcript,
                                                task.totalFramesAtSnap, uttConfirmedLangHeader)) {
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
                upd.detectedLanguageCode = mapQwenAsrLanguageHeaderToBcp47(uttConfirmedLangHeader);
                upd.speakerPaused = (task.trailingSilenceFrames >= 6u);
                emitTurn(upd);
            }
        }
    }
}

} // namespace hoverdict
