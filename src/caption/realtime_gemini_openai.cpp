#include "caption/realtime_caption_session.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

bool isExplicitAcousticTagOnly(const std::string& raw) {
    return isExplicitAcousticNoiseTag(raw);
}

bool isUnspacedCjkOrFullwidthPunctCp(uint32_t cp) {
    return isUnspacedScriptCp(cp) || cp == 0x30FCu ||
           (cp >= 0x3000u && cp <= 0x303Fu) ||
           (cp >= 0xFF01u && cp <= 0xFF65u);
}

std::string joinVadSpans(const std::vector<std::string>& spans) {
    std::string out;
    for (const auto& s : spans) {
        if (s.empty()) continue;
        if (!out.empty() && out.back() != ' ' && s.front() != ' ') {
            size_t i = 0;
            uint32_t lastCp = 0;
            while (i < out.size()) lastCp = decodeUtf8Codepoint(out, i);
            size_t j = 0;
            const uint32_t firstCp = decodeUtf8Codepoint(s, j);
            if (!(isUnspacedCjkOrFullwidthPunctCp(lastCp) && isUnspacedCjkOrFullwidthPunctCp(firstCp))) {
                out.push_back(' ');
            }
        }
        out += s;
    }
    return out;
}

bool isCumulativeMultiSpanInterim(const std::string& firstSpan, const std::string& incoming) {
    if (firstSpan.empty() || incoming.empty()) return false;
    if (incoming.size() >= firstSpan.size() && incoming.compare(0, firstSpan.size(), firstSpan) == 0) {
        return true;
    }
    std::string stem = trimAscii(firstSpan);
    while (!stem.empty()) {
        const char b = stem.back();
        if (b == '.' || b == ',' || b == '!' || b == '?' || b == ';' || b == ':') {
            stem.pop_back();
            continue;
        }
        bool poppedUtf8 = false;
        for (const char* p : { "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x81", "\xEF\xBC\x9F",
                               "\xEF\xBC\x9B", "\xEF\xBC\x9A", "\xE3\x80\x81" }) {
            const size_t n = std::strlen(p);
            if (stem.size() >= n && stem.compare(stem.size() - n, n, p) == 0) {
                stem.erase(stem.size() - n);
                poppedUtf8 = true;
                break;
            }
        }
        if (!poppedUtf8) break;
    }
    return countUtf8Codepoints(stem) >= 3u &&
           incoming.size() >= stem.size() &&
           incoming.compare(0, stem.size(), stem) == 0;
}

} // namespace

void RealtimeCaptionSession::flushLiveTranslateAccumIfNeeded(bool force) {
    if (!force && !hasLiveTransAccum_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> elk(emitMu_);
    std::vector<CaptionTurnUpdate> flushUpds;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (!force && hearingSpeech_.load(std::memory_order_acquire)) return;
        const uint64_t now = platform::monotonicMs();
        const uint64_t lastRxMs = lastServerRxMs_.load(std::memory_order_acquire);

        if (!liveTransInAccum_.empty()) {
            const bool sameLang = !liveTransLastInLang_.empty() &&
                                  bcp47MatchesTargetLanguage(liveTransLastInLang_, cfg_.targetLanguageCode);
            const uint64_t idleLimitMs = (liveTransInputFinished_ && (!liveTransOutAccum_.empty() || sameLang))
                ? 1200ULL : 2500ULL;
            const bool idleElapsed = force ||
                ((liveTransLastUpdateMs_ > 0 && now >= liveTransLastUpdateMs_ + idleLimitMs) &&
                 (lastRxMs == 0 || now >= lastRxMs + idleLimitMs));
            if (idleElapsed) {
                const std::string cleanIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/false);
                std::string cleanOut = sanitizeCaptionTranscript(
                    liveTransOutAccum_, /*streamingPartial=*/false, /*isTranslation=*/true);
                if (sameLang) {
                    cleanOut.clear();
                }
                const std::string cleanLang = liveTransLastInLang_;
                const uint64_t tid = (liveTransTurnId_ != 0) ? liveTransTurnId_ : ++nextTurnId_;
                liveTransTurnId_ = liveTransLastUpdateMs_ = liveTransLastInMs_ = 0;
                liveTransInAccum_.clear(); liveTransOutAccum_.clear(); liveTransLastInLang_.clear();
                liveTransInputFinished_ = liveTransOutputFinished_ = false;
                if (!cleanIn.empty()) {
                    CaptionTurnUpdate u{ tid, cleanIn, cleanIn, /*isFinal=*/true, true, cleanOut, /*atomicTurnRow=*/true, cleanLang };
                    u.hasDualTrackFinality = true;
                    u.inputFinalized = true;
                    u.outputFinalized = true;
                    flushUpds.push_back(std::move(u));
                }
            }
        }

        for (size_t i = 0; i < bailianLtSlots_.size(); ) {
            auto& slot = bailianLtSlots_[i];
            const bool sameLang = !slot.detectedLang.empty() &&
                                  bcp47MatchesTargetLanguage(slot.detectedLang, cfg_.targetLanguageCode);
            const uint64_t idleLimitMs = (slot.inputFinished && (!slot.outAccum.empty() || sameLang))
                ? 1200ULL : 2500ULL;
            const bool idleElapsed = force ||
                ((slot.lastUpdateMs > 0 && now >= slot.lastUpdateMs + idleLimitMs) &&
                 (lastRxMs == 0 || now >= lastRxMs + idleLimitMs));
            if (!idleElapsed) {
                ++i;
                continue;
            }
            const std::string rawIn = slot.inputFinished ? slot.inConfirmed : (slot.inConfirmed + slot.inStash);
            const std::string cleanIn = sanitizeCaptionTranscript(rawIn, /*streamingPartial=*/false);
            std::string cleanOut = sanitizeCaptionTranscript(
                slot.outAccum, /*streamingPartial=*/false, /*isTranslation=*/true);
            if (sameLang) {
                cleanOut.clear();
            }
            if (!slot.userItemId.empty()) {
                retiredLtItemIds_.push_back(slot.userItemId);
                while (retiredLtItemIds_.size() > 24u) retiredLtItemIds_.pop_front();
            }
            if (!slot.responseId.empty()) {
                retiredLtRespIds_.push_back(slot.responseId);
                while (retiredLtRespIds_.size() > 24u) retiredLtRespIds_.pop_front();
            }
            if (!cleanIn.empty()) {
                CaptionTurnUpdate u{ slot.turnId, cleanIn, cleanIn, /*isFinal=*/true, true, cleanOut, true, slot.detectedLang };
                u.hasDualTrackFinality = true;
                u.inputFinalized = true;
                u.outputFinalized = true;
                flushUpds.push_back(std::move(u));
            } else if (slot.hadEmitted) {
                CaptionTurnUpdate u{ slot.turnId, {}, {}, /*isFinal=*/true, true, {}, true, {} };
                u.retractOpenTurn = true;
                u.hasDualTrackFinality = true;
                u.inputFinalized = true;
                u.outputFinalized = true;
                flushUpds.push_back(std::move(u));
            }
            bailianLtSlots_.erase(bailianLtSlots_.begin() + static_cast<std::ptrdiff_t>(i));
        }

        hasLiveTransAccum_.store(!liveTransInAccum_.empty() || !bailianLtSlots_.empty(),
                                 std::memory_order_release);
    }
    if (!flushUpds.empty() && !stopRequested_.load(std::memory_order_acquire)) {
        serverFinalSeq_.fetch_add(static_cast<uint64_t>(flushUpds.size()), std::memory_order_acq_rel);
        for (const auto& u : flushUpds) emitTurnUpdateLocked(u);
    }
}

void RealtimeCaptionSession::flushPendingActivityEndLocked(bool force) {
    if (!force) return;
    CaptionTurnUpdate sealUpd;
    bool hasSeal = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        const bool sealZombieTurn = !everGotTrueFinalOnSocket_.load(std::memory_order_acquire) &&
                                    !uncommittedVadSpans_.empty();
        if ((uncommittedVadSpans_.empty() || (!vadSpanClosed_ && uncommittedVadSpans_.size() <= 1u)) && !sealZombieTurn) {
            return;
        }
        const uint64_t tid = (geminiTurnId_ != 0) ? geminiTurnId_ : ++nextTurnId_;
        const std::string text = sanitizeCaptionTranscript(joinVadSpans(uncommittedVadSpans_), /*streamingPartial=*/false);
        const std::string lang = std::move(lastInterimLangCode_);
        geminiTurnId_ = 0;
        uncommittedVadSpans_.clear();
        vadSpanClosed_ = false;
        lastEmittedInterim_.clear();
        lastInterimLangCode_.clear();
        lastRawGeminiInterim_.clear();
        geminiPendingAeWithoutFinal_ = false;
        geminiStabilizer_.reset();
        if (!text.empty()) {
            sealUpd = CaptionTurnUpdate{ tid, text, text, /*isFinal=*/true, false, {}, /*atomicTurnRow=*/true, lang };
            hasSeal = true;
        }
    }
    if (hasSeal && !stopRequested_.load(std::memory_order_acquire)) {
        openInterimEstTokens_.store(0, std::memory_order_release);
        openTurnLastTextChangeMs_.store(0, std::memory_order_release);
        serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        emitTurnUpdateLocked(sealUpd);
    }
}

void RealtimeCaptionSession::flushPendingActivityEndIfNeeded(bool force) {
    if (!force) return;
    std::lock_guard<std::mutex> elk(emitMu_);
    flushPendingActivityEndLocked(true);
}

void RealtimeCaptionSession::noteClientActivityBoundary(bool isStart) {
    std::lock_guard<std::mutex> elk(emitMu_);
    if (isStart) {
        std::lock_guard<std::mutex> plk(parseMu_);
        manualTurnAccounted_ = false;
        if (geminiTurnId_ != 0 && vadSpanClosed_ && !uncommittedVadSpans_.empty()) {
            if (!uncommittedVadSpans_.back().empty()) uncommittedVadSpans_.emplace_back();
            vadSpanClosed_ = false;
            geminiStabilizer_.reset();
        }
        return;
    }
    CaptionTurnUpdate pauseUpd;
    bool emitPauseHint = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (geminiTurnId_ != 0 && !lastEmittedInterim_.empty() && !vadSpanClosed_) {
            vadSpanClosed_ = true;
            pauseUpd = CaptionTurnUpdate{
                geminiTurnId_, {}, lastEmittedInterim_, /*isFinal=*/false, false, {},
                /*atomicTurnRow=*/true, lastInterimLangCode_, /*speakerPaused=*/true
            };
            emitPauseHint = true;
        }
    }
    if (emitPauseHint && !stopRequested_.load(std::memory_order_acquire)) {
        emitTurnUpdateLocked(pauseUpd);
    }
}

void RealtimeCaptionSession::handleGeminiIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                      const std::string& jsonText,
                                                      GeminiLiveWireMode wireMode) {
    GeminiLiveServerEvent ev;
    if (!parseGeminiLiveServerMessage(jsonText, ev)) return;

    if (ev.isSetupComplete || ev.isGoAway || ev.hasResumptionUpdate) {
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            if (ev.isSetupComplete) connState->setupComplete = true;
            if (ev.isGoAway) {
                connState->goAwayReceived = true;
                connState->wakeLoop.store(true, std::memory_order_release);
            }
            if (ev.hasResumptionUpdate) {
                if (ev.resumptionValid && !ev.resumptionHandle.empty()) {
                    connState->resumptionHandle = ev.resumptionHandle;
                    connState->resumptionCleared = false;
                } else if (!ev.resumptionValid) {
                    connState->resumptionHandle.clear();
                    connState->resumptionCleared = true;
                }
            }
        }
        if (ev.isSetupComplete) connState->cv.notify_all();
        if (ev.isGoAway) {
            notifyLoopWake();
            logInfo("RealtimeCaption: Gemini GoAway received (timeLeft=" + ev.goAwayTimeLeft + "); scheduling rollover");
        }
    }

    if (!connState->routingActive.load(std::memory_order_acquire)) return;

    if (wireMode == GeminiLiveWireMode::LiveTranslate) {
        if (ev.hasModelOutput || ev.voiceActivityStart || ev.voiceActivityEnd) {
            noteServerRx(platform::monotonicMs());
        }
        if (ev.hasInputTransObj || ev.hasOutputTransObj || ev.turnComplete ||
            ev.generationComplete || ev.interrupted || ev.outputFinished || ev.inputFinished) {
            const uint64_t nowMs = platform::monotonicMs();
            noteServerRx(nowMs);
            std::lock_guard<std::mutex> elk(emitMu_);
            CaptionTurnUpdate upd;
            bool emit = false;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (!ev.inputLanguageCode.empty()) liveTransLastInLang_ = ev.inputLanguageCode;
                bool addedInput = false;
                if (ev.hasInputTransObj) {
                    if (!ev.finalText.empty() && !isExplicitAcousticTagOnly(ev.finalText) &&
                        (!liveTransInAccum_.empty() || hasCaptionSpokenToken(ev.finalText))) {
                        liveTransInAccum_ += ev.finalText;
                        liveTransLastInMs_ = nowMs;
                        addedInput = true;
                        hasLiveTransAccum_.store(true, std::memory_order_release);
                    }
                    if (!liveTransInAccum_.empty()) liveTransInputFinished_ = ev.inputFinished;
                }
                bool addedOutput = false;
                if (!ev.outputTransText.empty() && !liveTransInAccum_.empty() &&
                    !isExplicitAcousticTagOnly(ev.outputTransText)) {
                    liveTransOutAccum_ += ev.outputTransText;
                    addedOutput = true;
                }
                if (!liveTransInAccum_.empty() && (addedInput || addedOutput)) {
                    liveTransLastUpdateMs_ = nowMs;
                }

                const bool sameLang = !liveTransLastInLang_.empty() &&
                                      bcp47MatchesTargetLanguage(liveTransLastInLang_, cfg_.targetLanguageCode);
                const bool outputDone = ev.turnComplete || ev.interrupted || ev.outputFinished ||
                                        (ev.generationComplete && (!liveTransOutAccum_.empty() || sameLang));
                const bool sameLangDone = ev.inputFinished && sameLang && liveTransOutAccum_.empty();

                if ((outputDone || sameLangDone) && !liveTransInAccum_.empty()) {
                    const std::string cleanIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/false);
                    std::string cleanOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/false, /*isTranslation=*/true);
                    if (sameLang) {
                        cleanOut.clear();
                    }
                    const std::string cleanLang = liveTransLastInLang_;
                    const uint64_t tid = (liveTransTurnId_ != 0) ? liveTransTurnId_ : ++nextTurnId_;
                    liveTransTurnId_ = 0;
                    liveTransInAccum_.clear();
                    liveTransOutAccum_.clear();
                    liveTransLastInLang_.clear();
                    liveTransLastUpdateMs_ = liveTransLastInMs_ = 0;
                    liveTransInputFinished_ = liveTransOutputFinished_ = false;
                    hasLiveTransAccum_.store(!bailianLtSlots_.empty(), std::memory_order_release);
                    if (!cleanIn.empty()) {
                        upd.turnId = tid;
                        upd.stablePrefix = cleanIn;
                        upd.fullText = cleanIn;
                        upd.isFinal = true;
                        upd.hasNativeTranslation = true;
                        upd.nativeTranslation = cleanOut;
                        upd.atomicTurnRow = true;
                        upd.detectedLanguageCode = cleanLang;
                        upd.hasDualTrackFinality = true;
                        upd.inputFinalized = true;
                        upd.outputFinalized = true;
                        emit = true;
                    }
                } else if (!liveTransInAccum_.empty() && (addedInput || addedOutput)) {
                    const std::string liveIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/true);
                    const std::string liveOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/true, /*isTranslation=*/true);
                    if (!liveIn.empty()) {
                        if (liveTransTurnId_ == 0) liveTransTurnId_ = ++nextTurnId_;
                        upd.turnId = liveTransTurnId_;
                        upd.fullText = liveIn;
                        upd.isFinal = false;
                        upd.hasNativeTranslation = true;
                        upd.nativeTranslation = liveOut;
                        upd.atomicTurnRow = true;
                        upd.detectedLanguageCode = liveTransLastInLang_;
                        upd.hasDualTrackFinality = true;
                        upd.inputFinalized = liveTransInputFinished_;
                        upd.outputFinalized = false;
                        emit = true;
                    }
                }
            }
            if (emit) {
                serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
                if (upd.isFinal) { serverTrueFinalSeq_.fetch_add(1, std::memory_order_acq_rel); serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel); }
                emitTurnUpdateLocked(upd);
            }
            notifyLoopWake();
        }
        return;
    }

    // Dedicated live transcription mode (`models/gemini-transcribe-live-1`):
    // `usageTotalTokens` is reported per-turn (`+=`); advance `audioSentAtLastUsageMs_` monotonically.
    if (ev.usageTotalTokens > 0) {
        const uint64_t sentNow = totalAudioSentMs_.load(std::memory_order_acquire);
        const uint64_t prevAnchor = audioSentAtLastUsageMs_.load(std::memory_order_acquire);
        const uint64_t promptAudioMs = static_cast<uint64_t>(ev.usagePromptTokens) * kGeminiLiveAudioMsPerToken;
        uint64_t candAnchor = sentNow;
        if (ev.hasVoiceActivityOffset) {
            candAnchor = std::min(ev.voiceActivityOffsetMs, sentNow);
            awaitingCommitVadEndOffset_.store(false, std::memory_order_release);
        } else {
            preUsageAudioAnchorMs_.store(prevAnchor, std::memory_order_release);
            if (promptAudioMs > 0) candAnchor = std::min(prevAnchor + promptAudioMs, sentNow);
            awaitingCommitVadEndOffset_.store(true, std::memory_order_release);
        }
        audioSentAtLastUsageMs_.store(std::max(prevAnchor, candAnchor), std::memory_order_release);
        sessionCumTokens_.fetch_add(static_cast<uint64_t>(ev.usageTotalTokens), std::memory_order_acq_rel);
    }
    if (ev.voiceActivityStart || ev.voiceActivityEnd) {
        sawServerVadEvent_.store(true, std::memory_order_release);
        serverInActivity_.store(ev.voiceActivityStart && !ev.voiceActivityEnd, std::memory_order_release);
        if (ev.voiceActivityStart) {
            hasVadEndAudioOffset_.store(false, std::memory_order_release);
            awaitingCommitVadEndOffset_.store(false, std::memory_order_release);
            std::lock_guard<std::mutex> plk(parseMu_);
            manualTurnAccounted_ = false;
            if (geminiTurnId_ != 0 && vadSpanClosed_ && !uncommittedVadSpans_.empty()) {
                if (!uncommittedVadSpans_.back().empty()) uncommittedVadSpans_.emplace_back();
                vadSpanClosed_ = false;
                geminiStabilizer_.reset();
            }
        }
        if (ev.voiceActivityEnd) {
            if (ev.hasVoiceActivityOffset) {
                lastVadEndAudioOffsetMs_.store(ev.voiceActivityOffsetMs, std::memory_order_release);
                hasVadEndAudioOffset_.store(true, std::memory_order_release);
                lastVadEndSnapshotMs_.store(ev.voiceActivityOffsetMs, std::memory_order_release);
                hasVadEndSnapshot_.store(true, std::memory_order_release);
                if (awaitingCommitVadEndOffset_.exchange(false, std::memory_order_acq_rel)) {
                    const uint64_t sentNow = totalAudioSentMs_.load(std::memory_order_acquire);
                    const uint64_t floorAnchor = preUsageAudioAnchorMs_.load(std::memory_order_acquire);
                    audioSentAtLastUsageMs_.store(
                        std::max(floorAnchor, std::min(ev.voiceActivityOffsetMs, sentNow)),
                        std::memory_order_release);
                }
            } else {
                awaitingCommitVadEndOffset_.store(false, std::memory_order_release);
            }
            serverVadEndSeq_.fetch_add(1, std::memory_order_acq_rel);
            notifyLoopWake();
        }
        noteServerRx(platform::monotonicMs());
    }

    std::lock_guard<std::mutex> elk(emitMu_);

    if (!ev.interimText.empty() && !ev.hasInputTransObj) {
        hasVadEndSnapshot_.store(false, std::memory_order_release);
        const uint64_t nowMs = platform::monotonicMs();
        noteServerRx(nowMs);
        const std::string clean = sanitizeCaptionTranscript(ev.interimText, /*streamingPartial=*/true);
        CaptionTurnUpdate sealZombieUpd;
        bool emitSealZombie = false;
        CaptionTurnUpdate upd;
        bool emit = false;
        std::string joined;
        bool sawCleanInterim = !clean.empty();
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            const std::string prevLang = lastInterimLangCode_;
            if (!ev.inputLanguageCode.empty()) lastInterimLangCode_ = ev.inputLanguageCode;
            if (!clean.empty()) {
                const uint32_t aeNoFin = spokenAeWithoutFinalStreak_.load(std::memory_order_acquire);
                const bool zombieSocket = !everGotTrueFinalOnSocket_.load(std::memory_order_acquire) || aeNoFin >= 3u;
                if (geminiPendingAeWithoutFinal_ && zombieSocket && !lastRawGeminiInterim_.empty() &&
                    isDisjointPostActivityUtterance(lastRawGeminiInterim_, clean)) {
                    const std::string endedTxt = !uncommittedVadSpans_.empty()
                        ? sanitizeCaptionTranscript(joinVadSpans(uncommittedVadSpans_), false) : std::string{};
                    if (!endedTxt.empty()) {
                        const uint64_t sealTid = (geminiTurnId_ != 0) ? geminiTurnId_ : ++nextTurnId_;
                        sealZombieUpd = CaptionTurnUpdate{
                            sealTid, endedTxt, endedTxt, /*isFinal=*/true, false, {}, /*atomicTurnRow=*/true, prevLang
                        };
                        emitSealZombie = true;
                    }
                    geminiTurnId_ = 0; uncommittedVadSpans_.clear(); vadSpanClosed_ = false;
                    lastEmittedInterim_.clear(); geminiStabilizer_.reset(); geminiPendingAeWithoutFinal_ = false;
                } else if (vadSpanClosed_ && !uncommittedVadSpans_.empty() && !uncommittedVadSpans_.back().empty() &&
                           !isCumulativeMultiSpanInterim(uncommittedVadSpans_.back(), clean) &&
                           isDisjointPostActivityUtterance(uncommittedVadSpans_.back(), clean)) {
                    uncommittedVadSpans_.emplace_back();
                    vadSpanClosed_ = false;
                    geminiStabilizer_.reset();
                }

                lastRawGeminiInterim_ = clean;
                manualTurnAccounted_ = true;
                const std::string stripped = geminiBleedFilter_.stripInterimBleed(clean);
                const InterimStabilizerResult sr = stripped.empty()
                    ? InterimStabilizerResult{}
                    : geminiStabilizer_.feedText(stripped, /*nAgree=*/2u, /*maxTailRev=*/2u, nowMs, /*warmupDwellMs=*/400ULL);
                if (sr.changed) {
                    const std::string stabClean = sanitizeCaptionTranscript(sr.emittedText, /*streamingPartial=*/true);
                    if (!stabClean.empty()) {
                        if (uncommittedVadSpans_.empty()) {
                            uncommittedVadSpans_.push_back(stabClean);
                            vadSpanClosed_ = false;
                        } else if (uncommittedVadSpans_.size() > 1u &&
                                   (isCumulativeMultiSpanInterim(uncommittedVadSpans_.front(), stabClean) ||
                                    (!isDisjointPostActivityUtterance(uncommittedVadSpans_.front(), stabClean) &&
                                     countUtf8Codepoints(stabClean) >= countUtf8Codepoints(uncommittedVadSpans_.front())))) {
                            uncommittedVadSpans_.assign(1u, stabClean);
                            vadSpanClosed_ = false;
                        } else {
                            uncommittedVadSpans_.back() = stabClean;
                        }
                        joined = joinVadSpans(uncommittedVadSpans_);
                    }
                } else if (!uncommittedVadSpans_.empty()) {
                    joined = joinVadSpans(uncommittedVadSpans_);
                }
                const std::string effLang = !ev.inputLanguageCode.empty() ? ev.inputLanguageCode : lastInterimLangCode_;
                const bool newlyLearnedLang = (geminiTurnId_ != 0) && prevLang.empty() && !effLang.empty();
                const bool textChanged = !joined.empty() && (joined != lastEmittedInterim_);
                if (textChanged || (newlyLearnedLang && !lastEmittedInterim_.empty())) {
                    if (geminiTurnId_ == 0) geminiTurnId_ = ++nextTurnId_;
                    if (textChanged) {
                        lastEmittedInterim_ = joined;
                        openTurnLastTextChangeMs_.store(nowMs, std::memory_order_release);
                    }
                    upd = CaptionTurnUpdate{
                        geminiTurnId_, {}, lastEmittedInterim_, /*isFinal=*/false, false, {}, /*atomicTurnRow=*/true, effLang
                    };
                    emit = true;
                }
            }
        }
        if (sawCleanInterim) {
            serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
            openInterimEstTokens_.store(estimateCaptionUtf8Tokens(!joined.empty() ? joined : clean), std::memory_order_release);
        }
        if (emitSealZombie) {
            serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
            emitTurnUpdateLocked(sealZombieUpd);
            notifyLoopWake();
        }
        if (emit) emitTurnUpdateLocked(upd);
    }

    if (ev.hasInputTransObj) {
        const std::string clean = sanitizeCaptionTranscript(ev.finalText, /*streamingPartial=*/false);
        const uint64_t nowMs = platform::monotonicMs();
        bool hadOpenInterim = false;
        uint64_t turnId = 0;
        std::string lang = ev.inputLanguageCode;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            hadOpenInterim = (geminiTurnId_ != 0);
            if (!clean.empty() || hadOpenInterim) {
                turnId = hadOpenInterim ? geminiTurnId_ : ++nextTurnId_;
            }
            if (lang.empty()) lang = lastInterimLangCode_;
            geminiTurnId_ = 0;
            uncommittedVadSpans_.clear();
            vadSpanClosed_ = false;
            lastEmittedInterim_.clear();
            lastInterimLangCode_.clear();
            lastRawGeminiInterim_.clear();
            geminiPendingAeWithoutFinal_ = false;
            geminiStabilizer_.reset();
            if (!clean.empty()) geminiBleedFilter_.recordFinalTurn(clean);
            manualTurnAccounted_ = true;
        }
        spokenAeWithoutFinalStreak_.store(0, std::memory_order_release);
        everGotTrueFinalOnSocket_.store(true, std::memory_order_release);
        openInterimEstTokens_.store(0, std::memory_order_release);
        openTurnLastTextChangeMs_.store(0, std::memory_order_release);
        if (!clean.empty()) {
            serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
            manualEmptyTurnStreak_.store(0, std::memory_order_release);
        } else if (manualVadActive_.load(std::memory_order_acquire)) {
            manualEmptyTurnStreak_.fetch_add(1, std::memory_order_acq_rel);
        }
        noteServerRx(nowMs);
        serverTrueFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        notifyLoopWake();
        if (!clean.empty()) {
            emitTurnUpdateLocked(CaptionTurnUpdate{
                turnId, clean, clean, /*isFinal=*/true, false, {}, /*atomicTurnRow=*/true, lang
            });
        } else if (hadOpenInterim) {
            emitTurnUpdateLocked(CaptionTurnUpdate{
                turnId, {}, {}, /*isFinal=*/true, false, {}, /*atomicTurnRow=*/true, {},
                /*speakerPaused=*/false, /*retractOpenTurn=*/true
            });
        }
    } else if (ev.turnComplete || ev.generationComplete || ev.voiceActivityEnd) {
        noteServerRx(platform::monotonicMs());
        CaptionTurnUpdate pauseUpd;
        bool emitPauseHint = false, emptyManualTurn = false, spokenAeNoFinal = false;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            if (ev.voiceActivityEnd && !lastRawGeminiInterim_.empty()) {
                geminiPendingAeWithoutFinal_ = true;
                spokenAeNoFinal = true;
            }
            if (geminiTurnId_ != 0 && !lastEmittedInterim_.empty()) {
                if (!vadSpanClosed_) {
                    vadSpanClosed_ = true;
                    const std::string lang = !ev.inputLanguageCode.empty() ? ev.inputLanguageCode : lastInterimLangCode_;
                    pauseUpd = CaptionTurnUpdate{
                        geminiTurnId_, {}, lastEmittedInterim_, /*isFinal=*/false, false, {},
                        /*atomicTurnRow=*/true, lang, /*speakerPaused=*/true
                    };
                    emitPauseHint = true;
                }
            } else if (ev.voiceActivityEnd && manualVadActive_.load(std::memory_order_acquire) &&
                       !manualTurnAccounted_) {
                manualTurnAccounted_ = true;
                emptyManualTurn = true;
            }
        }
        if (spokenAeNoFinal) {
            spokenAeWithoutFinalStreak_.fetch_add(1, std::memory_order_acq_rel);
            notifyLoopWake();
        }
        if (emptyManualTurn) {
            manualEmptyTurnStreak_.fetch_add(1, std::memory_order_acq_rel);
            notifyLoopWake();
        }
        if (emitPauseHint) emitTurnUpdateLocked(pauseUpd);
    }
}

void RealtimeCaptionSession::flushOpenAiPendingItems(bool force) {
    if (!force && !hasOpenAiPendingFlush_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> elk(emitMu_);
    std::vector<CaptionTurnUpdate> toEmit;
    uint32_t finalsCount = 0;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (openaiCompleted_.empty() && (!force || !oaiHadOpenInterim_)) {
            hasOpenAiPendingFlush_.store(!openaiCompleted_.empty(), std::memory_order_release);
            return;
        }
        const uint64_t now = platform::monotonicMs();
        if (!force && (activeOpenAiItemRxMs_ == 0 || now < activeOpenAiItemRxMs_ + 2500ULL)) return;

        auto takeTurnId = [&](const std::string& id) {
            auto tit = openaiItemTurnIds_.find(id);
            const uint64_t tid = (tit != openaiItemTurnIds_.end()) ? tit->second : ++nextTurnId_;
            if (tit != openaiItemTurnIds_.end()) openaiItemTurnIds_.erase(tit);
            return tid;
        };
        while (!openaiItemOrder_.empty()) {
            const std::string headId = openaiItemOrder_.front();
            auto cit = openaiCompleted_.find(headId);
            if (cit != openaiCompleted_.end()) {
                const uint64_t tid = takeTurnId(headId);
                const std::string text = std::move(cit->second);
                openaiCompleted_.erase(cit);
                openaiItemDeltas_.erase(headId);
                openaiItemOrder_.pop_front();
                if (activeOpenAiItemId_ == headId) { lastEmittedInterim_.clear(); oaiHadOpenInterim_ = false; }
                if (!text.empty()) { toEmit.push_back(CaptionTurnUpdate{ tid, text, text, true }); ++finalsCount; }
            } else if (force || !openaiCompleted_.empty()) {
                auto dit = openaiItemDeltas_.find(headId);
                const std::string text = (dit != openaiItemDeltas_.end())
                    ? sanitizeCaptionTranscript(dit->second, false) : std::string{};
                const uint64_t tid = takeTurnId(headId);
                if (dit != openaiItemDeltas_.end()) openaiItemDeltas_.erase(dit);
                openaiItemOrder_.pop_front();
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = false;
                if (!text.empty()) { toEmit.push_back(CaptionTurnUpdate{ tid, text, text, true }); ++finalsCount; }
            } else {
                break;
            }
        }
        hasOpenAiPendingFlush_.store(!openaiCompleted_.empty(), std::memory_order_release);
        activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
        activeOpenAiItemRxMs_ = activeOpenAiItemId_.empty() ? 0 : now;
        if (!force && !activeOpenAiItemId_.empty()) {
            auto nit = openaiItemDeltas_.find(activeOpenAiItemId_);
            if (nit != openaiItemDeltas_.end()) {
                const std::string nextInt = sanitizeCaptionTranscript(nit->second, true);
                if (!nextInt.empty()) {
                    auto ntit = openaiItemTurnIds_.find(activeOpenAiItemId_);
                    const uint64_t ntid = (ntit != openaiItemTurnIds_.end())
                        ? ntit->second : (openaiItemTurnIds_[activeOpenAiItemId_] = ++nextTurnId_);
                    lastEmittedInterim_ = nextInt;
                    oaiHadOpenInterim_ = true;
                    toEmit.push_back(CaptionTurnUpdate{ ntid, {}, nextInt, false });
                }
            }
        }
    }
    if (finalsCount > 0) serverFinalSeq_.fetch_add(finalsCount, std::memory_order_acq_rel);
    for (const auto& u : toEmit) emitTurnUpdateLocked(u);
}

void RealtimeCaptionSession::handleOpenAiIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                      const std::string& jsonText) {
    OpenAiRealtimeServerEvent ev;
    if (!parseOpenAiRealtimeServerMessage(jsonText, ev)) return;

    if (ev.type == "session.updated" || ev.type == "transcription_session.updated") {
        { std::lock_guard<std::mutex> wlk(connState->mu); connState->setupComplete = true; }
        connState->cv.notify_all();
        return;
    }
    if (ev.type == "error") {
        const std::string detail = ev.errorMessage.empty() ? ev.errorCode : ev.errorMessage;
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            if (!connState->setupComplete) {
                connState->peerError = detail;
                connState->peerClosed = true;
                connState->wakeLoop.store(true, std::memory_order_release);
                connState->cv.notify_all();
                return;
            }
        }
        logWarn("RealtimeCaption [OpenAI]: server error: " + detail);
        return;
    }
    if (!connState->routingActive.load(std::memory_order_acquire)) return;

    if (ev.itemId.empty() &&
        (ev.type == "conversation.item.input_audio_transcription.delta" ||
         ev.type == "conversation.item.input_audio_transcription.text" ||
         ev.type == "conversation.item.input_audio_transcription.completed" ||
         ev.type == "conversation.item.input_audio_transcription.failed")) {
        ev.itemId = "manual_turn";
    }
    if (ev.usageTotalTokens > 0 && isBailianRealtimeKind(cfg_.kind)) {
        sessionCumTokens_.store(static_cast<uint64_t>(ev.usageTotalTokens), std::memory_order_release);
    }

    const uint64_t nowMs = platform::monotonicMs();
    auto registerItemLocked = [&](const std::string& id, bool checkCompleted) -> uint64_t {
        if (!id.empty() && std::find(openaiItemOrder_.begin(), openaiItemOrder_.end(), id) == openaiItemOrder_.end() &&
            (!checkCompleted || openaiCompleted_.find(id) == openaiCompleted_.end())) {
            openaiItemOrder_.push_back(id);
            if (openaiItemOrder_.size() > 32u) {
                const std::string dropId = openaiItemOrder_.front();
                openaiItemOrder_.pop_front();
                openaiItemDeltas_.erase(dropId);
                openaiItemTurnIds_.erase(dropId);
                openaiCompleted_.erase(dropId);
                hasOpenAiPendingFlush_.store(!openaiCompleted_.empty(), std::memory_order_release);
                if (activeOpenAiItemId_ == dropId) {
                    activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                    activeOpenAiItemRxMs_ = activeOpenAiItemId_.empty() ? 0 : nowMs;
                }
            }
        }
        auto tit = openaiItemTurnIds_.find(id);
        const uint64_t tid = (tit != openaiItemTurnIds_.end()) ? tit->second : (openaiItemTurnIds_[id] = ++nextTurnId_);
        if (activeOpenAiItemId_.empty() && !id.empty()) {
            activeOpenAiItemId_ = id;
            activeOpenAiItemRxMs_ = nowMs;
        }
        return tid;
    };
    auto takeTurnIdLocked = [&](const std::string& id) {
        auto tit = openaiItemTurnIds_.find(id);
        const uint64_t tid = (tit != openaiItemTurnIds_.end()) ? tit->second : ++nextTurnId_;
        if (tit != openaiItemTurnIds_.end()) openaiItemTurnIds_.erase(tit);
        return tid;
    };

    if (ev.type == "input_audio_buffer.speech_started") {
        oaiServerInSpeech_.store(true, std::memory_order_release);
        noteServerRx(nowMs);
        return;
    }
    if (ev.type == "input_audio_buffer.speech_stopped" || ev.type == "input_audio_buffer.committed") {
        if (ev.type == "input_audio_buffer.committed") {
            oaiServerInSpeech_.store(false, std::memory_order_release);
            if (!ev.itemId.empty()) {
                std::lock_guard<std::mutex> plk(parseMu_);
                registerItemLocked(ev.itemId, true);
            }
        }
        noteServerRx(nowMs);
        return;
    }

    std::lock_guard<std::mutex> elk(emitMu_);

    auto drainReadyOpenAiLocked = [&](std::vector<CaptionTurnUpdate>& outVec, uint32_t& outFinals) {
        while (!activeOpenAiItemId_.empty()) {
            auto cit = openaiCompleted_.find(activeOpenAiItemId_);
            if (cit == openaiCompleted_.end()) break;
            const std::string doneId = activeOpenAiItemId_;
            const uint64_t tid = takeTurnIdLocked(doneId);
            const std::string txt = std::move(cit->second);
            openaiCompleted_.erase(cit);
            openaiItemDeltas_.erase(doneId);
            openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), doneId),
                                   openaiItemOrder_.end());
            activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
            lastEmittedInterim_.clear();
            oaiHadOpenInterim_ = false;
            if (!txt.empty()) { outVec.push_back(CaptionTurnUpdate{ tid, txt, txt, true }); ++outFinals; }
        }
        hasOpenAiPendingFlush_.store(!openaiCompleted_.empty(), std::memory_order_release);
        activeOpenAiItemRxMs_ = activeOpenAiItemId_.empty() ? 0 : nowMs;
        if (!activeOpenAiItemId_.empty()) {
            auto nit = openaiItemDeltas_.find(activeOpenAiItemId_);
            if (nit != openaiItemDeltas_.end()) {
                const std::string nextBuffered = sanitizeCaptionTranscript(nit->second, true);
                if (!nextBuffered.empty()) {
                    const uint64_t nextTid = registerItemLocked(activeOpenAiItemId_, false);
                    lastEmittedInterim_ = nextBuffered;
                    oaiHadOpenInterim_ = true;
                    outVec.push_back(CaptionTurnUpdate{ nextTid, {}, nextBuffered, false });
                }
            }
        }
    };

    if (ev.type == "conversation.item.input_audio_transcription.failed") {
        logWarn("RealtimeCaption [OpenAI]: item transcription failed (" + ev.itemId + "): " +
                (ev.errorMessage.empty() ? ev.errorCode : ev.errorMessage));
        std::vector<CaptionTurnUpdate> toEmit;
        uint32_t finalsCount = 0;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            openaiItemDeltas_.erase(ev.itemId);
            itemStabilizers_.erase(ev.itemId);
            openaiItemTurnIds_.erase(ev.itemId);
            openaiCompleted_.erase(ev.itemId);
            hasOpenAiPendingFlush_.store(!openaiCompleted_.empty(), std::memory_order_release);
            if (!ev.itemId.empty()) {
                openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), ev.itemId),
                                       openaiItemOrder_.end());
            }
            if (activeOpenAiItemId_ == ev.itemId) {
                activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = false;
                drainReadyOpenAiLocked(toEmit, finalsCount);
            }
        }
        if (finalsCount > 0) serverFinalSeq_.fetch_add(finalsCount, std::memory_order_acq_rel);
        for (const auto& u : toEmit) emitTurnUpdateLocked(u);
        return;
    }

    if (ev.type == "conversation.item.input_audio_transcription.delta" ||
        ev.type == "conversation.item.input_audio_transcription.text") {
        if (ev.delta.empty() && !ev.isFullInterimReplace) return;
        std::string interim;
        std::string stablePref;
        std::string langCode;
        uint64_t itemTurnId = 0;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            if (!ev.languageCode.empty()) lastInterimLangCode_ = ev.languageCode;
            langCode = lastInterimLangCode_;
            itemTurnId = registerItemLocked(ev.itemId, false);
            std::string& buf = openaiItemDeltas_[ev.itemId];
            if (ev.isFullInterimReplace) buf = ev.delta;
            else buf += ev.delta;
            if (ev.itemId.empty() || ev.itemId == activeOpenAiItemId_) {
                activeOpenAiItemRxMs_ = nowMs;
                const std::string clean = sanitizeCaptionTranscript(buf, true);
                if (!clean.empty()) {
                    if (ev.isFullInterimReplace && isBailianRealtimeKind(cfg_.kind)) {
                        const std::string cleanStab = sanitizeCaptionTranscript(ev.stablePrefix, true);
                        const auto sr = itemStabilizers_[ev.itemId].feedTextWithStablePrefix(
                            clean, cleanStab, 2u, 2u, nowMs, /*cycleCoalesceMs=*/45ULL);
                        if (sr.changed && sr.emittedText != lastEmittedInterim_) {
                            lastEmittedInterim_ = sr.emittedText;
                            oaiHadOpenInterim_ = true;
                            interim = sr.emittedText;
                            stablePref = sr.stablePrefix;
                        }
                    } else if (clean != lastEmittedInterim_) {
                        lastEmittedInterim_ = clean;
                        oaiHadOpenInterim_ = true;
                        interim = clean;
                    }
                }
            }
        }
        noteServerRx(nowMs);
        if (!interim.empty()) {
            CaptionTurnUpdate upd{ itemTurnId, stablePref, interim, false };
            upd.detectedLanguageCode = std::move(langCode);
            emitTurnUpdateLocked(upd);
        }
        return;
    }

    if (ev.type == "conversation.item.input_audio_transcription.completed") {
        std::vector<CaptionTurnUpdate> toEmit;
        uint32_t finalsCount = 0;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            auto it = openaiItemDeltas_.find(ev.itemId);
            const bool authoritativeEmpty = ev.hasTranscriptField && ev.transcript.empty() && isBailianRealtimeKind(cfg_.kind);
            const std::string rawFinal = !ev.transcript.empty()
                ? ev.transcript
                : (authoritativeEmpty ? std::string{} : (it != openaiItemDeltas_.end() ? it->second : std::string{}));
            const std::string finalStr = sanitizeCaptionTranscript(rawFinal, false);

            if (!ev.itemId.empty() && !activeOpenAiItemId_.empty() && ev.itemId != activeOpenAiItemId_ &&
                (activeOpenAiItemRxMs_ == 0 || nowMs < activeOpenAiItemRxMs_ + 2500ULL)) {
                registerItemLocked(ev.itemId, false);
                openaiCompleted_[ev.itemId] = finalStr;
                hasOpenAiPendingFlush_.store(true, std::memory_order_release);
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
            } else if (!ev.itemId.empty() && !activeOpenAiItemId_.empty() && ev.itemId != activeOpenAiItemId_) {
                const std::string staleId = activeOpenAiItemId_;
                auto sdit = openaiItemDeltas_.find(staleId);
                const std::string staleTxt = (sdit != openaiItemDeltas_.end())
                    ? sanitizeCaptionTranscript(sdit->second, false) : std::string{};
                const uint64_t stid = takeTurnIdLocked(staleId);
                if (sdit != openaiItemDeltas_.end()) openaiItemDeltas_.erase(sdit);
                openaiCompleted_.erase(staleId);
                openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), staleId),
                                       openaiItemOrder_.end());
                if (!staleTxt.empty() || oaiHadOpenInterim_) {
                    toEmit.push_back(CaptionTurnUpdate{ stid, staleTxt, staleTxt, true });
                    ++finalsCount;
                }
                registerItemLocked(ev.itemId, false);
                openaiCompleted_[ev.itemId] = finalStr;
                hasOpenAiPendingFlush_.store(true, std::memory_order_release);
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
                activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                activeOpenAiItemRxMs_ = nowMs;
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = false;
                drainReadyOpenAiLocked(toEmit, finalsCount);
            } else {
                const uint64_t doneTurnId = takeTurnIdLocked(ev.itemId);
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
                itemStabilizers_.erase(ev.itemId);
                if (!ev.itemId.empty()) {
                    openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), ev.itemId),
                                           openaiItemOrder_.end());
                }
                if (openaiItemDeltas_.size() > 32u) {
                    openaiItemDeltas_.clear(); itemStabilizers_.clear(); openaiItemTurnIds_.clear();
                    openaiCompleted_.clear(); openaiItemOrder_.clear();
                }
                hasOpenAiPendingFlush_.store(!openaiCompleted_.empty(), std::memory_order_release);
                const bool sealOpenInterim = (ev.itemId.empty() || activeOpenAiItemId_ == ev.itemId) && oaiHadOpenInterim_;
                activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = false;
                if (!finalStr.empty() || sealOpenInterim) {
                    CaptionTurnUpdate doneUpd{ doneTurnId, finalStr, finalStr, true };
                    doneUpd.detectedLanguageCode = !ev.languageCode.empty() ? ev.languageCode : lastInterimLangCode_;
                    doneUpd.retractOpenTurn = finalStr.empty();
                    toEmit.push_back(std::move(doneUpd));
                    ++finalsCount;
                }
                drainReadyOpenAiLocked(toEmit, finalsCount);
            }
        }
        noteServerRx(nowMs);
        if (finalsCount > 0) serverFinalSeq_.fetch_add(finalsCount, std::memory_order_acq_rel);
        for (const auto& u : toEmit) emitTurnUpdateLocked(u);
    }
}

} // namespace hoverdict
