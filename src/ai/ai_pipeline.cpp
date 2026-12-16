#include "ai/ai_pipeline.h"
#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace hoverdict {

namespace {

using namespace ai_detail;

constexpr double kMinStandaloneSenseConf = 0.65;
constexpr double kMinPartialSenseConf    = 0.58;
constexpr double kMinDisplaySenseConf    = 0.42;
constexpr double kStandaloneSentenceProb = 0.25;
constexpr double kAlreadyTargetLangProb  = 0.85;

bool isCancelled(const std::atomic<bool>* flag) {
    return flag && flag->load(std::memory_order_acquire);
}

std::string shortProviderTag(const std::string& endpoint, const std::string& model) {
    std::string tag = cloudConnectorDisplayTag(detectCloudConnector(endpoint));
    std::string full = model.empty() ? tag : (tag + " \xC2\xB7 " + model);
    return (full.size() > 28) ? tag : full;
}

// Conservative check: reject obviously noisy multi-line social/chrome excerpts so those
// still use the full sentence-cleanup prompt rather than translating attached UI chrome.
bool hasCleanFastPathSentence(const OcrHit& hit) {
    if (!hit.hasSentenceContext || hit.sentence.empty()) return false;
    if (looksLikeGarbledOcrText(hit.sentence)) return false;
    if (hit.sentence.size() > 340) return false;
    if (hit.sentence.find('\n') != std::string::npos) return false;
    return true;
}

// RAII wrapper guaranteeing child worker threads are ALWAYS cancelled and joined on scope exit,
// preventing any dangling references or leaked threads on early return or exceptions.
class ScopedWorker {
public:
    ScopedWorker() = default;
    ScopedWorker(std::thread t, std::shared_ptr<std::atomic<bool>> cancel)
        : t_(std::move(t)), cancel_(std::move(cancel)) {}
    ScopedWorker(const ScopedWorker&) = delete;
    ScopedWorker& operator=(const ScopedWorker&) = delete;
    ScopedWorker(ScopedWorker&&) noexcept = default;
    ScopedWorker& operator=(ScopedWorker&&) noexcept = default;

    ~ScopedWorker() { stopAndJoin(); }

    void cancel() {
        if (cancel_) cancel_->store(true, std::memory_order_release);
    }

    void stopAndJoin() {
        cancel();
        if (t_.joinable()) t_.join();
    }

private:
    std::thread t_;
    std::shared_ptr<std::atomic<bool>> cancel_;
};

std::string buildCompactContextMeaningFromTrans(const HighlightedText& trans,
                                                const std::vector<SenseCandidate>& senses,
                                                const HoverDecisionResult& dec) {
    if (dec.ok && dec.chosenSenseIndex >= 0 &&
        static_cast<size_t>(dec.chosenSenseIndex) < senses.size() &&
        dec.senseConfidence >= kMinDisplaySenseConf) {
        return formatChosenSenseMeaning(senses[static_cast<size_t>(dec.chosenSenseIndex)]);
    }
    if (!trans.highlights.empty()) {
        const auto& sp = trans.highlights.front();
        if (sp.start + sp.length <= trans.text.size()) {
            std::string hl = trimAscii(trans.text.substr(sp.start, sp.length));
            if (!hl.empty()) return hl;
        }
    }
    return {};
}

SmartPipelineOps makeDefaultOps() {
    SmartPipelineOps ops;
    ops.runDecision = runHoverDecision;
    ops.runLeanTranslate = runLeanHoverSentenceTranslate;
    ops.runFullExplain = [](const AppConfig& c, const OcrHit& h, const std::vector<uint8_t>& jpg,
                            const std::atomic<bool>* cancel, const ScreenContext* sctx, const DictEntry* dict) {
        return AiClient::explainAndTranslate(c, h, jpg, cancel, sctx, dict, /*deferAlignments=*/true);
    };
    return ops;
}

} // namespace

bool shouldUseSmartCloudHoverPipeline(const AppConfig& cfg,
                                      const OcrHit& ocrHit,
                                      const DictEntry* initialDict,
                                      bool hasVisionImage) {
    if (cfg.ai.effectiveProvider() != AiProvider::CloudApi) return false;
    if (!cfg.ai.cloudFastPipeline) return false;
    if (hasVisionImage) return false;
    if (!ocrHit.found || ocrHit.word.empty()) return false;
    if (ocrHit.isProvisionalCjkChar || ocrHit.ocrContradictedByGlyphMatch) return false;
    if (looksLikeMojibakeToken(ocrHit.word)) return false;
    if (!hasCleanFastPathSentence(ocrHit)) return false;
    if (!initialDict || !initialDict->found || isPureInflectionStubEntry(*initialDict)) return false;
    if (isMissingOrStubPhonetic(initialDict->phonetic, initialDict->headword)) return false;
    if (initialDict->senses.empty() && initialDict->enSenses.empty() && initialDict->dictBlocks.empty()) {
        return false;
    }

    return !trimAscii(cfg.ai.cloudDecisionModel).empty() || !trimAscii(cfg.ai.effectiveTranslateModel()).empty();
}

LeanTranslateResult runLeanHoverSentenceTranslate(const std::string& endpoint,
                                                  const std::string& model,
                                                  const std::string& apiKey,
                                                  const std::string& targetLanguage,
                                                  const std::string& word,
                                                  const std::string& markedSentence,
                                                  const ScreenContext* screenCtx,
                                                  int timeoutMs,
                                                  const std::atomic<bool>* cancelFlag) {
    LeanTranslateResult out;
    if (trimAscii(endpoint).empty() || trimAscii(model).empty() || trimAscii(markedSentence).empty()) {
        out.error = "Lean translate request missing required fields";
        return out;
    }
    if (isCancelled(cancelFlag)) {
        out.error = "Cancelled";
        return out;
    }

    const std::string tgt = targetLanguage.empty() ? "Simplified Chinese" : targetLanguage;
    std::string sys =
        "Translate the sentence naturally and idiomatically into " + tgt +
        " with ZERO untranslated common words (preserve proper nouns, math symbols, and code identifiers). "
        "Keep [[...]] around ONLY the exact translated counterpart of the [[...]] word "
        "(never highlight an adjacent modifier or noun even when word order changes). "
        "Output ONLY the translated sentence, nothing else.";
    if (screenCtx && !screenCtx->windowTitle.empty()) {
        sys += " App context: " + truncateUtf8Bytes(screenCtx->windowTitle, 80) + ".";
    }

    ChatCallRequest req;
    req.endpoint = endpoint;
    req.model = model;
    req.apiKey = apiKey;
    req.systemPrompt = std::move(sys);
    req.userText = markedSentence;
    req.maxTokens = 320;
    req.timeoutMs = std::max(3000, timeoutMs);
    req.cancelFlag = cancelFlag;
    req.schema = AiJsonSchemaKind::None;

    const uint64_t t0 = platform::monotonicMs();
    ChatCallResponse cr = executeChatCompletionStream(req, nullptr);
    out.elapsedMs = static_cast<double>(platform::monotonicMs() - t0);
    out.usageSummary = std::move(cr.usageSummary);
    if (!cr.ok) {
        out.error = std::move(cr.error);
        return out;
    }

    std::string cleaned = trimAscii(stripThinkBlocks(cr.assistantText));
    // Strip stray surrounding quotes or newlines emitted by occasional models
    if (cleaned.size() >= 2 && cleaned.front() == '"' && cleaned.back() == '"') {
        cleaned = trimAscii(cleaned.substr(1, cleaned.size() - 2));
    }
    if (size_t nl = cleaned.find('\n'); nl != std::string::npos) {
        std::string firstLine = trimAscii(cleaned.substr(0, nl));
        if (!firstLine.empty()) cleaned = std::move(firstLine);
    }
    if (cleaned.empty()) {
        out.error = "Empty translation from lean translator";
        return out;
    }
    (void)word;
    out.ok = true;
    out.translationMarked = std::move(cleaned);
    return out;
}

SmartHoverOutcome runSmartCloudHoverPipeline(
    const AppConfig& cfg,
    const OcrHit& ocrHit,
    const std::vector<uint8_t>& markedRoiJpeg,
    const ScreenContext* screenCtx,
    const DictEntry* initialDict,
    const std::atomic<bool>* cancelFlag,
    const std::function<void(AiExplainResult)>& onPartialResult,
    const SmartPipelineOps* opsOverride) {

    const SmartPipelineOps ops = opsOverride ? *opsOverride : makeDefaultOps();
    SmartHoverOutcome outcome;
    const uint64_t tStart = platform::monotonicMs();

    auto runFullFallback = [&](const char* reason, const AiExplainResult* partialBackup) -> SmartHoverOutcome {
        if (isCancelled(cancelFlag)) {
            outcome.result.errorMessage = "Cancelled";
            return outcome;
        }
        logInfo(std::string("Smart cloud pipeline -> full single-pass fallback (") + reason + ")");
        outcome.usedFallbackFullPass = true;
        outcome.usedFastPipeline = false;
        outcome.needsPhase2Align = false;
        AiExplainResult fullRes = ops.runFullExplain(cfg, ocrHit, markedRoiJpeg, cancelFlag, screenCtx, initialDict);
        if (fullRes.ok) {
            outcome.result = std::move(fullRes);
            outcome.needsPhase2Align = outcome.result.alignments.empty() &&
                                       !outcome.result.sentence.text.empty() &&
                                       !outcome.result.translation.text.empty();
        } else if (partialBackup && partialBackup->ok) {
            // Preserve valid sense result if full fallback failed transiently
            logWarn("Full fallback failed (" + fullRes.errorMessage + "); keeping fast-track sense result");
            outcome.result = *partialBackup;
            outcome.result.isPartial = false;
            outcome.usedFastPipeline = true;
        } else {
            outcome.result = std::move(fullRes);
        }
        return outcome;
    };

    if (!shouldUseSmartCloudHoverPipeline(cfg, ocrHit, initialDict, !markedRoiJpeg.empty())) {
        outcome.result = ops.runFullExplain(cfg, ocrHit, markedRoiJpeg, cancelFlag, screenCtx, initialDict);
        outcome.usedFallbackFullPass = true;
        outcome.needsPhase2Align = outcome.result.ok && outcome.result.alignments.empty() &&
                                   !outcome.result.sentence.text.empty() &&
                                   !outcome.result.translation.text.empty();
        return outcome;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string endpoint = cfg.ai.cloudEndpoint;
    const std::string apiKey = cfg.ai.cloudApiKey;
    const std::string decisionModel = trimAscii(cfg.ai.cloudDecisionModel);
    const std::string translateModel = cfg.ai.effectiveTranslateModel();

    std::vector<SenseCandidate> senses = extractSenseCandidatesFromDict(*initialDict, targetLang, 10);
    if (senses.empty()) {
        return runFullFallback("no extractable offline senses", nullptr);
    }

    const bool alreadySameLangLocal = sentenceMatchesTargetLanguage(ocrHit.sentence, targetLang);
    const bool launchTrackA = !decisionModel.empty();
    const bool launchTrackB = !alreadySameLangLocal && !translateModel.empty();

    if (!launchTrackA && !launchTrackB) {
        return runFullFallback("no eligible fast tracks", nullptr);
    }

    const double ocrRelPos = computeOcrWordRelPos(ocrHit);
    const std::string markedSrc = wrapWordWithBrackets(ocrHit.sentence, ocrHit.word, ocrRelPos);

    // Shared synchronization block owned via shared_ptr so threads remain memory-safe across scope exit.
    struct SharedSync {
        std::mutex mu;
        std::condition_variable cv;
        bool trackADone = false;
        bool trackBDone = false;
        HoverDecisionResult decRes;
        LeanTranslateResult transRes;
    };
    auto sync = std::make_shared<SharedSync>();
    auto cancelA = std::make_shared<std::atomic<bool>>(false);
    auto cancelB = std::make_shared<std::atomic<bool>>(false);

    if (!launchTrackA) sync->trackADone = true;
    if (!launchTrackB) sync->trackBDone = true;

    ScopedWorker workerA;
    if (launchTrackA) {
        HoverDecisionInput din;
        din.word = ocrHit.word;
        din.sentence = ocrHit.sentence;
        din.targetLanguage = targetLang;
        din.hasSentenceContext = true;
        din.nearbyUiTexts = ocrHit.nearbyUiTexts;
        din.senses = senses;

        auto screenCopy = screenCtx ? std::make_shared<ScreenContext>(*screenCtx) : nullptr;
        auto fnDecision = ops.runDecision;
        int timeoutMs = cfg.ai.timeoutMs;

        std::thread tA([sync, cancelA, fnDecision, endpoint, decisionModel, apiKey,
                        din = std::move(din), screenCopy, timeoutMs]() mutable {
            din.screenCtx = screenCopy.get();
            HoverDecisionResult r = fnDecision(endpoint, decisionModel, apiKey, din, timeoutMs, cancelA.get());
            {
                std::lock_guard<std::mutex> lk(sync->mu);
                sync->decRes = std::move(r);
                sync->trackADone = true;
            }
            sync->cv.notify_one();
        });
        workerA = ScopedWorker(std::move(tA), cancelA);
    }

    ScopedWorker workerB;
    if (launchTrackB) {
        auto screenCopy = screenCtx ? std::make_shared<ScreenContext>(*screenCtx) : nullptr;
        auto fnTranslate = ops.runLeanTranslate;
        int timeoutMs = cfg.ai.timeoutMs;
        std::string wordCopy = ocrHit.word;

        std::thread tB([sync, cancelB, fnTranslate, endpoint, translateModel, apiKey,
                        targetLang, wordCopy, markedSrc, screenCopy, timeoutMs]() {
            LeanTranslateResult r = fnTranslate(endpoint, translateModel, apiKey, targetLang,
                                                wordCopy, markedSrc, screenCopy.get(),
                                                timeoutMs, cancelB.get());
            {
                std::lock_guard<std::mutex> lk(sync->mu);
                sync->transRes = std::move(r);
                sync->trackBDone = true;
            }
            sync->cv.notify_one();
        });
        workerB = ScopedWorker(std::move(tB), cancelB);
    }

    // Single-owner coordinator loop: processes Track A & Track B completions strictly sequentially
    // on this worker thread, guaranteeing monotonic UI transitions and zero callback races.
    bool handledA = !launchTrackA;
    bool handledB = !launchTrackB;
    bool needFallback = false;
    std::string fallbackReason;
    bool finishedEarly = false;
    AiExplainResult partialSaved;

    HoverDecisionResult decSnap;
    LeanTranslateResult transSnap;

    while (!finishedEarly && !needFallback && (!handledA || !handledB)) {
        if (isCancelled(cancelFlag)) {
            workerA.cancel();
            workerB.cancel();
            outcome.result.errorMessage = "Cancelled";
            return outcome;
        }

        bool aReadyNow = false;
        bool bReadyNow = false;
        {
            std::unique_lock<std::mutex> lk(sync->mu);
            sync->cv.wait_for(lk, std::chrono::milliseconds(25), [&]() {
                return (sync->trackADone && !handledA) ||
                       (sync->trackBDone && !handledB) ||
                       isCancelled(cancelFlag);
            });
            if (isCancelled(cancelFlag)) {
                workerA.cancel();
                workerB.cancel();
                outcome.result.errorMessage = "Cancelled";
                return outcome;
            }
            if (sync->trackADone && !handledA) {
                decSnap = sync->decRes;
                handledA = true;
                aReadyNow = true;
            }
            if (sync->trackBDone && !handledB) {
                transSnap = sync->transRes;
                handledB = true;
                bReadyNow = true;
            }
        }

        // ---- Process Track A (Decision API) ----
        if (aReadyNow) {
            if (!decSnap.ok) {
                if (decSnap.error != "Cancelled") {
                    logWarn("Smart pipeline Track A (decision) failed in " +
                            std::to_string(static_cast<int>(decSnap.elapsedMs)) + "ms (" + decSnap.error + ")");
                }
                if (!launchTrackB) {
                    needFallback = true;
                    fallbackReason = "decision track failed with no translate track";
                }
            } else {
                const bool validSense = (decSnap.chosenSenseIndex >= 0 &&
                                         static_cast<size_t>(decSnap.chosenSenseIndex) < senses.size());
                logInfo("Smart pipeline Track A OK in " + std::to_string(static_cast<int>(decSnap.elapsedMs)) +
                        "ms (sense=" + (validSense ? std::to_string(decSnap.chosenSenseIndex) : "none") +
                        " conf=" + std::to_string(static_cast<int>(decSnap.senseConfidence * 100.0)) + "%" +
                        (decSnap.hasInSentence ? (" inSent=" + std::to_string(static_cast<int>(decSnap.inSentenceProb * 100.0)) + "%") : "") +
                        (decSnap.inputTokens > 0 ? (" in=" + std::to_string(decSnap.inputTokens)) : "") + ")");

                // Case 1: Decision detected OCR glued non-sentence UI fragments into a fake sentence
                if (decSnap.hasInSentence && decSnap.inSentenceProb < kStandaloneSentenceProb) {
                    workerB.cancel();
                    if (validSense && decSnap.senseConfidence >= kMinStandaloneSenseConf) {
                        outcome.usedFastPipeline = true;
                        outcome.needsPhase2Align = false;
                        outcome.result.ok = true;
                        outcome.result.word = ocrHit.word;
                        outcome.result.contextMeaning =
                            formatChosenSenseMeaning(senses[static_cast<size_t>(decSnap.chosenSenseIndex)]);
                        outcome.result.providerLabel = shortProviderTag(endpoint, decisionModel);
                        outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
                        finishedEarly = true;
                    } else {
                        needFallback = true;
                        fallbackReason = "standalone UI sense low confidence";
                    }
                }
                // Case 2: Sentence already in target language -> no translation needed!
                else if (alreadySameLangLocal ||
                         (decSnap.hasAlreadyTargetLang && decSnap.alreadyTargetProb >= kAlreadyTargetLangProb)) {
                    workerB.cancel();
                    if (validSense && decSnap.senseConfidence >= kMinPartialSenseConf) {
                        outcome.usedFastPipeline = true;
                        outcome.needsPhase2Align = false;
                        outcome.result.ok = true;
                        outcome.result.word = ocrHit.word;
                        outcome.result.contextMeaning =
                            formatChosenSenseMeaning(senses[static_cast<size_t>(decSnap.chosenSenseIndex)]);
                        outcome.result.sentence = highlightWordInSentence(ocrHit.sentence, ocrHit.word, ocrRelPos);
                        outcome.result.providerLabel = shortProviderTag(endpoint, decisionModel);
                        outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
                        finishedEarly = true;
                    } else {
                        needFallback = true;
                        fallbackReason = "same-language sentence low sense confidence";
                    }
                }
                // Case 3: Word IS in a foreign sentence and Track B is still streaming -> emit instant partial sense!
                else if (launchTrackB && !handledB && validSense && decSnap.senseConfidence >= kMinPartialSenseConf) {
                    partialSaved.ok = true;
                    partialSaved.isPartial = true;
                    partialSaved.word = ocrHit.word;
                    partialSaved.contextMeaning =
                        formatChosenSenseMeaning(senses[static_cast<size_t>(decSnap.chosenSenseIndex)]);
                    partialSaved.providerLabel = shortProviderTag(endpoint, decisionModel);
                    partialSaved.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
                    if (onPartialResult && !isCancelled(cancelFlag)) {
                        onPartialResult(partialSaved);
                    }
                }
                // Case 4: Same-language sentence with no Track B and low confidence -> escalate cleanly
                else if (!launchTrackB) {
                    needFallback = true;
                    fallbackReason = "no translate track and decision confidence insufficient";
                }
            }
        }

        // ---- Process Track B (Lean Streaming Sentence Translation) ----
        if (bReadyNow && !finishedEarly && !needFallback) {
            if (!transSnap.ok) {
                if (transSnap.error != "Cancelled") {
                    logWarn("Smart pipeline Track B (lean translate) failed in " +
                            std::to_string(static_cast<int>(transSnap.elapsedMs)) + "ms (" + transSnap.error + ")");
                }
                // Wait for Track A if it's still running? No — cancel Track A cleanly and escalate once!
                workerA.cancel();
                needFallback = true;
                fallbackReason = "lean translate failed: " + transSnap.error;
            }
            // If Track B succeeded and Track A hasn't finished yet, give Track A a tiny grace window
            // (if Track A is almost done) or just wait for the loop — Track A is typically 2x faster than Track B.
            // If Track A is still running >250ms AFTER Track B finished, don't block on Track A!
            if (transSnap.ok && !handledA) {
                std::unique_lock<std::mutex> lk(sync->mu);
                sync->cv.wait_for(lk, std::chrono::milliseconds(200), [&]() {
                    return sync->trackADone || isCancelled(cancelFlag);
                });
                if (sync->trackADone && !handledA) {
                    decSnap = sync->decRes;
                    handledA = true;
                } else {
                    workerA.cancel();
                    handledA = true; // Do not stall finished translation waiting on a slow decision call
                }
            }
        }
    }

    // Ensure all child threads are stopped and joined before fallback or returning.
    workerA.stopAndJoin();
    workerB.stopAndJoin();

    if (isCancelled(cancelFlag)) {
        outcome.result.errorMessage = "Cancelled";
        return outcome;
    }
    if (finishedEarly) {
        return outcome;
    }
    if (needFallback) {
        return runFullFallback(fallbackReason.c_str(), partialSaved.ok ? &partialSaved : nullptr);
    }

    // Assemble final result from Track B (+ Track A sense if available)
    if (launchTrackB && transSnap.ok) {
        HighlightedText srcHl = highlightWordInSentence(ocrHit.sentence, ocrHit.word, ocrRelPos);
        HighlightedText trHl = parseHighlightMarkers(transSnap.translationMarked);
        std::string ctxMean = buildCompactContextMeaningFromTrans(trHl, senses, decSnap);
        const double srcRelPos = computeHighlightRelPos(srcHl, ocrRelPos);
        reconcileTranslationHighlight(trHl, "", ctxMean, ocrHit.word, srcRelPos);

        outcome.usedFastPipeline = true;
        outcome.needsPhase2Align = !srcHl.text.empty() && !trHl.text.empty();
        outcome.result.ok = true;
        outcome.result.isPartial = false;
        outcome.result.word = ocrHit.word;
        outcome.result.contextMeaning = std::move(ctxMean);
        outcome.result.sentence = std::move(srcHl);
        outcome.result.translation = std::move(trHl);
        outcome.result.providerLabel = shortProviderTag(endpoint, translateModel);
        outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);

        logInfo("Smart pipeline OK in " + std::to_string(static_cast<int>(outcome.result.elapsedMs)) +
                "ms (" + outcome.result.providerLabel +
                (transSnap.usageSummary.empty() ? "" : (", " + transSnap.usageSummary)) + ")");
        return outcome;
    }

    return runFullFallback("no fast result produced", partialSaved.ok ? &partialSaved : nullptr);
}

} // namespace hoverdict
