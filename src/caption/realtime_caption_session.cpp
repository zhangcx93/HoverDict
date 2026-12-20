#include "caption/realtime_caption_session.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace hoverdict {

namespace {

bool endsWithTerminalSentencePunct(const std::string& s) {
    std::string t = trimAscii(s);
    while (!t.empty() && (t.back() == '"' || t.back() == '\'' || t.back() == ')')) {
        t.pop_back();
    }
    if (t.empty()) return false;
    const char c = t.back();
    if (c == '.' || c == '?' || c == '!') return true;
    static constexpr const char* kCjk[] = { "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81" };
    for (const char* p : kCjk) {
        const size_t n = std::char_traits<char>::length(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

std::string sanitizeSessionPromptHint(const std::string& raw, RealtimeStreamKind kind) {
    const size_t maxBytes = isGeminiRealtimeKind(kind) ? 1800u : 220u;
    std::string clean = trimAscii(raw);
    if (clean.size() <= maxBytes) return clean;
    clean = trimAscii(truncateUtf8Bytes(clean, maxBytes));
    // Snap back to the last complete delimiter so a Chinese/multi-byte term is never chopped mid-word.
    const size_t lastComma = clean.rfind(',');
    const size_t lastSemi = clean.rfind(';');
    size_t cut = std::string::npos;
    if (lastComma != std::string::npos) cut = lastComma;
    if (lastSemi != std::string::npos && (cut == std::string::npos || lastSemi > cut)) cut = lastSemi;
    if (cut != std::string::npos && cut >= 4u) {
        clean = trimAscii(clean.substr(0, cut));
    }
    return clean;
}

std::vector<std::string> normalizeSessionLanguageCodes(const std::vector<std::string>& raw) {
    std::vector<std::string> out;
    for (const auto& s : raw) {
        if (out.size() >= 3u) break;
        const std::string t = trimAscii(s);
        if (t.size() < 2u || t.size() > 16u) continue;
        bool dup = false;
        for (const auto& existing : out) {
            if (toLowerAscii(existing) == toLowerAscii(t)) { dup = true; break; }
        }
        if (!dup) out.push_back(t);
    }
    return out;
}

bool isLikelySilentServerTurnReset(const std::string& prevInterim, const std::string& nextInterim) {
    if (prevInterim.empty() || nextInterim.empty() || !endsWithTerminalSentencePunct(prevInterim)) {
        return false;
    }
    const std::string prevNorm = normalizeCaptionCompareKey(prevInterim);
    const std::string nextNorm = normalizeCaptionCompareKey(nextInterim);
    const bool cjk = isCjkDominantUtf8(prevInterim);
    const size_t prevCps = countUtf8Codepoints(prevNorm);
    const size_t nextCps = countUtf8Codepoints(nextNorm);
    if (prevCps < (cjk ? 8u : 18u) || nextCps == 0 || nextCps * 3u >= prevCps) {
        return false;
    }
    if (prevNorm.find(nextNorm) != std::string::npos) return false;

    const auto prevToks = extractCaptionMatchTokens(prevInterim);
    const auto nextToks = extractCaptionMatchTokens(nextInterim);
    std::unordered_set<std::string> prevSet;
    prevSet.reserve(prevToks.size());
    for (const auto& t : prevToks) prevSet.insert(t.norm);
    for (const auto& t : nextToks) {
        if (prevSet.find(t.norm) != prevSet.end()) return false;
    }
    return true;
}

bool bcp47MatchesTargetLanguage(const std::string& inLang, const std::string& targetCode) {
    const std::string a = toLowerAscii(trimAscii(inLang));
    const std::string b = toLowerAscii(trimAscii(targetCode));
    if (a.empty() || b.empty()) return false;
    auto primarySubtag = [](const std::string& s) {
        const size_t dash = s.find('-');
        std::string p = (dash == std::string::npos) ? s : s.substr(0, dash);
        if (p == "cmn") p = "zh";
        return p;
    };
    const std::string pa = primarySubtag(a);
    const std::string pb = primarySubtag(b);
    if (pa != pb) return false;
    if (pa == "zh") {
        auto isTrad = [](const std::string& s) {
            return s.find("hant") != std::string::npos || s.find("-tw") != std::string::npos ||
                   s.find("-hk") != std::string::npos || s.find("-mo") != std::string::npos;
        };
        return isTrad(a) == isTrad(b);
    }
    return true;
}

std::string joinRemainingSentences(const std::vector<std::string>& sents) {
    std::string out;
    for (const auto& s : sents) {
        if (s.empty()) continue;
        if (!out.empty() && !isCjkDominantUtf8(s)) out.push_back(' ');
        out += s;
    }
    return out;
}

} // namespace

RealtimeCaptionSession::RealtimeCaptionSession() = default;

RealtimeCaptionSession::~RealtimeCaptionSession() {
    stop();
}

std::string RealtimeCaptionSession::activeModelName() const {
    std::lock_guard<std::mutex> lk(metaMu_);
    return activeModelName_;
}

void RealtimeCaptionSession::resetPerConnectionParserState() {
    std::lock_guard<std::mutex> plk(parseMu_);
    geminiTurnId_ = 0;
    fallbackAccum_.clear();
    fallbackLastUpdateMs_ = 0;
    openaiItemDeltas_.clear();
    openaiItemTurnIds_.clear();
    openaiItemOrder_.clear();
    activeOpenAiItemId_.clear();
    lastEmittedInterim_.clear();
    hadInterimInOpenTurn_ = false;
    liveTransInAccum_.clear();
    liveTransOutAccum_.clear();
    liveTransLastInLang_.clear();
    liveTransTurnId_ = 0;
    liveTransLastUpdateMs_ = 0;
}

void RealtimeCaptionSession::emitTurnUpdate(const CaptionTurnUpdate& update) {
    if (stopRequested_.load(std::memory_order_acquire)) return;
    if (cbs_.onTurnUpdate) {
        cbs_.onTurnUpdate(update);
    }
    if (update.isFinal) {
        if (cbs_.onFinalTranscript) cbs_.onFinalTranscript(update.fullText);
    } else {
        if (cbs_.onInterimTranscript) cbs_.onInterimTranscript(update.fullText);
    }
}

void RealtimeCaptionSession::start(const RealtimeSessionConfig& cfg, RealtimeCaptionCallbacks cbs) {
    stop();
    cfg_ = cfg;
    cbs_ = std::move(cbs);
    stopRequested_.store(false, std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    silentAudioChunks_.store(99u, std::memory_order_release);
    serverFinalSeq_.store(0, std::memory_order_release);
    lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);

    const bool defaultManualCommit =
        (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) &&
        (trimAscii(cfg_.modelOverride).empty() ||
         toLowerAscii(cfg_.modelOverride).find("live-transcribe") != std::string::npos);
    useManualCommit_.store(defaultManualCommit, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        activeModelName_.clear();
        promptHint_ = sanitizeSessionPromptHint(cfg_.initialPromptHint, cfg_.kind);
        glossaryHint_ = trimAscii(truncateUtf8Bytes(trimAscii(cfg_.initialGlossaryHint), 960));
        languageCodes_ = normalizeSessionLanguageCodes(cfg_.initialLanguageCodes);
    }
    promptHintSeq_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.clear();
        chunkAccum_.reserve(kChunkSamples100Ms * 2);
        preRoll_.clear();
        streamAwake_ = false;
        silentChunksSinceVoice_ = 0;
        activeChunksSinceCommit_ = 0;
        noiseFloorRms_ = 0.0015f;
        prevAudibleRms_ = 0.0f;
    }
    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        sendQueue_.clear();
        wakeRequested_ = true;
        lastAudioEnqueueMs_ = platform::monotonicMs();
    }
    resetPerConnectionParserState();
    {
        std::lock_guard<std::mutex> clk(connMu_);
        activeConn_.reset();
        standbyConn_.reset();
        savedResumptionHandle_.clear();
    }

    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this]() { runLoop(); });
}

void RealtimeCaptionSession::stop() {
    stopRequested_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    silentAudioChunks_.store(99u, std::memory_order_release);

    std::shared_ptr<WsConnState> ac, sc;
    {
        std::lock_guard<std::mutex> clk(connMu_);
        ac = activeConn_;
        sc = standbyConn_;
    }
    if (ac) {
        ac->routingActive.store(false, std::memory_order_release);
        ac->wakeLoop.store(true, std::memory_order_release);
        ac->cv.notify_all();
    }
    if (sc) {
        sc->routingActive.store(false, std::memory_order_release);
        sc->wakeLoop.store(true, std::memory_order_release);
        sc->cv.notify_all();
    }
    queueCv_.notify_all();
    if (worker_.joinable()) {
        if (worker_.get_id() != std::this_thread::get_id()) {
            worker_.join();
        }
    }
}

void RealtimeCaptionSession::pushPcm16(const int16_t* samples, size_t count) {
    if (!running_.load(std::memory_order_acquire) ||
        stopRequested_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) return;
    if (!samples || count == 0) return;

    std::vector<OutboundItem> toPush;
    bool nowHearing = false;
    uint32_t curSilentChunks = 99u;
    const bool isGemini = isGeminiRealtimeKind(cfg_.kind);
    const bool oaiManual = (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) &&
                           useManualCommit_.load(std::memory_order_acquire);

    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.insert(chunkAccum_.end(), samples, samples + count);

        size_t consumed = 0;
        while (chunkAccum_.size() - consumed >= kChunkSamples100Ms) {
            std::vector<int16_t> chunk(
                chunkAccum_.begin() + static_cast<std::ptrdiff_t>(consumed),
                chunkAccum_.begin() + static_cast<std::ptrdiff_t>(consumed + kChunkSamples100Ms));
            consumed += kChunkSamples100Ms;

            int32_t peak = 0;
            double sumSq = 0.0;
            for (int16_t s : chunk) {
                const int32_t a = (s == -32768) ? 32767 : (s < 0 ? -s : s);
                if (a > peak) peak = a;
                const double f = static_cast<double>(s) / 32768.0;
                sumSq += f * f;
            }
            const float rms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(chunk.size())));
            const float thresh = std::clamp(noiseFloorRms_ * (streamAwake_ ? 1.65f : 2.0f), 0.0018f, 0.016f);
            const bool audible = (peak >= 90 && rms >= thresh);

            if (!audible && !streamAwake_) {
                noiseFloorRms_ = std::clamp(noiseFloorRms_ * 0.94f + rms * 0.06f, 0.0008f, 0.008f);
            } else if (streamAwake_ && rms < noiseFloorRms_ * 1.15f) {
                noiseFloorRms_ = std::clamp(noiseFloorRms_ * 0.96f + rms * 0.04f, 0.0008f, 0.008f);
            }

            if (audible) {
                silentChunksSinceVoice_ = 0;
                if (!streamAwake_) {
                    // Wake immediately on first audible 100ms frame (prepending 500ms pre-roll).
                    streamAwake_ = true;
                    activeChunksSinceCommit_ = 0;
                    for (auto& pr : preRoll_) {
                        OutboundItem it;
                        it.kind = OutboundItem::Kind::AudioPcm16k;
                        it.pcm = std::move(pr);
                        it.isAudible = true;
                        toPush.push_back(std::move(it));
                    }
                    preRoll_.clear();
                }
                OutboundItem it;
                it.kind = OutboundItem::Kind::AudioPcm16k;
                it.pcm = std::move(chunk);
                it.isAudible = true;
                toPush.push_back(std::move(it));
                ++activeChunksSinceCommit_;

                // Never chop mid-word at 10.5s during active speech (`gpt-live-transcribe` already streams
                // incremental `.delta` tokens live). Only apply an emergency active-audio safety ceiling at
                // >= 24-28s (e.g. continuous speech over loud music) on a sharp energy dip or 28s hard cap.
                const bool energyValleySafetyCut =
                    (activeChunksSinceCommit_ >= 240u && prevAudibleRms_ > 0.0f && rms < prevAudibleRms_ * 0.55f) ||
                    (activeChunksSinceCommit_ >= 280u);
                prevAudibleRms_ = rms;
                if (oaiManual && energyValleySafetyCut) {
                    OutboundItem fl;
                    fl.kind = OutboundItem::Kind::FlushEnd;
                    toPush.push_back(std::move(fl));
                    activeChunksSinceCommit_ = 0;
                }
            } else if (streamAwake_) {
                ++silentChunksSinceVoice_;
                prevAudibleRms_ = 0.0f;
                if (oaiManual) {
                    // OpenAI manual-commit (`turn_detection: null`):
                    // - Short replies (<= 1.2s): 400ms silence commits snappily.
                    // - Multi-word utterances: 600ms silence avoids chopping 300-400ms mid-sentence comma pauses.
                    // - Long monologues: require >= 300ms breath pause after 11s (>= 200ms after 17.5s, >= 100ms
                    //   after 22s) so 100ms stop-consonant closures (/p/, /t/, /k/) NEVER slice words in half.
                    const uint32_t fullPauseChunks = (activeChunksSinceCommit_ <= 12u) ? 4u : 6u;
                    const bool saveForPreRoll = (silentChunksSinceVoice_ >= fullPauseChunks);
                    OutboundItem it;
                    it.kind = OutboundItem::Kind::AudioPcm16k;
                    if (saveForPreRoll) {
                        it.pcm = chunk;
                    } else {
                        it.pcm = std::move(chunk);
                    }
                    it.isAudible = false;
                    toPush.push_back(std::move(it));
                    const bool monologueBreathCommit =
                        (activeChunksSinceCommit_ >= 110u && silentChunksSinceVoice_ >= 3u) ||
                        (activeChunksSinceCommit_ >= 175u && silentChunksSinceVoice_ >= 2u) ||
                        (activeChunksSinceCommit_ >= 220u && silentChunksSinceVoice_ >= 1u);
                    if (saveForPreRoll) {
                        if (activeChunksSinceCommit_ >= 1) {
                            OutboundItem fl;
                            fl.kind = OutboundItem::Kind::FlushEnd;
                            toPush.push_back(std::move(fl));
                            activeChunksSinceCommit_ = 0;
                        }
                        streamAwake_ = false;
                        preRoll_.clear();
                        preRoll_.push_back(std::move(chunk));
                    } else if (monologueBreathCommit) {
                        OutboundItem fl;
                        fl.kind = OutboundItem::Kind::FlushEnd;
                        toPush.push_back(std::move(fl));
                        activeChunksSinceCommit_ = 0;
                    }
                } else {
                    // Server-VAD streams: Gemini default VAD finalizes naturally at ~800ms silence; keeping
                    // 3.5s quiet room tone before sending `audioStreamEnd: true` preserves acoustic/VAD
                    // continuity across natural Chinese thinking pauses without premature stream resets.
                    const uint32_t maxTrailSilent = isGemini ? 35u : 24u;
                    if (silentChunksSinceVoice_ <= maxTrailSilent) {
                        OutboundItem it;
                        it.kind = OutboundItem::Kind::AudioPcm16k;
                        it.pcm = std::move(chunk);
                        it.isAudible = false;
                        toPush.push_back(std::move(it));
                    } else {
                        OutboundItem fl;
                        fl.kind = OutboundItem::Kind::FlushEnd;
                        toPush.push_back(std::move(fl));
                        streamAwake_ = false;
                        activeChunksSinceCommit_ = 0;
                        preRoll_.clear();
                        preRoll_.push_back(std::move(chunk));
                    }
                }
            } else {
                preRoll_.push_back(std::move(chunk));
                while (preRoll_.size() > kPreRollChunks) preRoll_.pop_front();
            }
        }
        if (consumed > 0) {
            if (consumed >= chunkAccum_.size()) {
                chunkAccum_.clear();
            } else {
                chunkAccum_.erase(chunkAccum_.begin(),
                                  chunkAccum_.begin() + static_cast<std::ptrdiff_t>(consumed));
            }
        }
        nowHearing = streamAwake_ && (silentChunksSinceVoice_ <= 3);
        curSilentChunks = streamAwake_ ? silentChunksSinceVoice_ : 99u;
    }

    hearingSpeech_.store(nowHearing, std::memory_order_release);
    silentAudioChunks_.store(curSilentChunks, std::memory_order_release);

    if (!toPush.empty()) {
        std::lock_guard<std::mutex> qlk(queueMu_);
        for (auto& item : toPush) {
            while (sendQueue_.size() >= kMaxQueuedChunks) {
                if (sendQueue_.front().kind == OutboundItem::Kind::FlushEnd && sendQueue_.size() > 1) {
                    sendQueue_.erase(sendQueue_.begin() + 1);
                } else {
                    sendQueue_.pop_front();
                }
            }
            sendQueue_.push_back(std::move(item));
        }
        lastAudioEnqueueMs_ = platform::monotonicMs();
        wakeRequested_ = true;
    }
    if (!toPush.empty()) {
        queueCv_.notify_one();
    }
}

void RealtimeCaptionSession::setPaused(bool paused) {
    const bool prev = paused_.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) return;
    if (paused) {
        hearingSpeech_.store(false, std::memory_order_release);
        silentAudioChunks_.store(99u, std::memory_order_release);
        {
            std::lock_guard<std::mutex> alk(audioMu_);
            chunkAccum_.clear();
            preRoll_.clear();
            streamAwake_ = false;
            silentChunksSinceVoice_ = 0;
            activeChunksSinceCommit_ = 0;
        }
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            sendQueue_.clear();
            wakeRequested_ = false;
        }
        resetPerConnectionParserState();
        std::shared_ptr<WsConnState> ac, sc;
        {
            std::lock_guard<std::mutex> clk(connMu_);
            savedResumptionHandle_.clear();
            ac = activeConn_;
            sc = standbyConn_;
        }
        if (ac) {
            ac->routingActive.store(false, std::memory_order_release);
            ac->wakeLoop.store(true, std::memory_order_release);
            ac->cv.notify_all();
        }
        if (sc) {
            sc->routingActive.store(false, std::memory_order_release);
            sc->wakeLoop.store(true, std::memory_order_release);
            sc->cv.notify_all();
        }
        queueCv_.notify_all();
    } else {
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            wakeRequested_ = true;
            lastAudioEnqueueMs_ = platform::monotonicMs();
        }
        queueCv_.notify_all();
    }
}

void RealtimeCaptionSession::flushActiveSpeech() {
    if (!running_.load(std::memory_order_acquire)) return;
    bool hadAwake = false;
    std::vector<int16_t> tail;
    {
        std::lock_guard<std::mutex> alk(audioMu_);
        hadAwake = streamAwake_;
        if (streamAwake_ && !chunkAccum_.empty()) {
            tail = std::move(chunkAccum_);
            chunkAccum_.clear();
        }
        streamAwake_ = false;
        silentChunksSinceVoice_ = 0;
        activeChunksSinceCommit_ = 0;
        preRoll_.clear();
    }
    hearingSpeech_.store(false, std::memory_order_release);
    silentAudioChunks_.store(99u, std::memory_order_release);
    if (!hadAwake) return;

    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        if (!tail.empty()) {
            OutboundItem it;
            it.kind = OutboundItem::Kind::AudioPcm16k;
            it.pcm = std::move(tail);
            it.isAudible = true;
            sendQueue_.push_back(std::move(it));
        }
        OutboundItem fl;
        fl.kind = OutboundItem::Kind::FlushEnd;
        sendQueue_.push_back(std::move(fl));
        lastAudioEnqueueMs_ = platform::monotonicMs();
    }
    queueCv_.notify_one();
}

void RealtimeCaptionSession::updatePromptHint(const std::string& promptHint) {
    std::vector<std::string> keepLangs;
    std::string keepGlossary;
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        keepLangs = languageCodes_;
        keepGlossary = glossaryHint_;
    }
    updateSessionContext(promptHint, keepLangs, keepGlossary);
}

void RealtimeCaptionSession::updateSessionContext(const std::string& promptHint,
                                                  const std::vector<std::string>& languageCodes,
                                                  const std::string& glossaryHint) {
    const std::string clean = sanitizeSessionPromptHint(promptHint, cfg_.kind);
    const std::string cleanGlossary = trimAscii(truncateUtf8Bytes(trimAscii(glossaryHint), 960));
    const std::vector<std::string> cleanLangs = normalizeSessionLanguageCodes(languageCodes);
    bool promptChanged = false;
    bool langChanged = false;
    bool glossaryChanged = false;
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        if (promptHint_ != clean) {
            promptHint_ = clean;
            promptChanged = true;
        }
        if (languageCodes_ != cleanLangs) {
            languageCodes_ = cleanLangs;
            langChanged = true;
        }
        if (glossaryHint_ != cleanGlossary) {
            glossaryHint_ = cleanGlossary;
            glossaryChanged = true;
        }
    }
    if (!promptChanged && !langChanged && !glossaryChanged) return;
    promptHintSeq_.fetch_add(1, std::memory_order_acq_rel);
    if (!running_.load(std::memory_order_acquire) ||
        stopRequested_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) {
        return;
    }
    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe &&
        promptChanged &&
        connected_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            sendQueue_.erase(std::remove_if(sendQueue_.begin(), sendQueue_.end(), [](const OutboundItem& it) {
                return it.kind == OutboundItem::Kind::UpdatePrompt;
            }), sendQueue_.end());
            OutboundItem up;
            up.kind = OutboundItem::Kind::UpdatePrompt;
            up.promptHint = clean;
            sendQueue_.push_back(std::move(up));
        }
        queueCv_.notify_one();
    } else if (isGeminiRealtimeKind(cfg_.kind) &&
               connected_.load(std::memory_order_acquire)) {
        // Wake the active Gemini Live loop so it can pre-warm a fresh socket with updated
        // `languageCodes` / `customVocabulary` / glossary and swap seamlessly at the next clean speech pause.
        queueCv_.notify_one();
    }
}

void RealtimeCaptionSession::flushLiveTranslateAccumIfNeeded(bool force) {
    CaptionTurnUpdate flushUpd;
    bool hasFlush = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (liveTransInAccum_.empty()) return;
        const uint64_t now = platform::monotonicMs();
        // Give mid-sentence output translation slightly more grace (2.5s) than completed/same-language
        // lines (1.5s) so a trailing translated clause never arrives orphaned after flush.
        const bool outPendingMidSentence =
            !liveTransOutAccum_.empty() && !endsWithTerminalSentencePunct(liveTransOutAccum_);
        const uint64_t idleThresholdMs = outPendingMidSentence ? 2500ULL : 1500ULL;
        const bool idleElapsed = (liveTransLastUpdateMs_ > 0 && now >= liveTransLastUpdateMs_ + idleThresholdMs);
        if (!force && !idleElapsed) return;
        const std::string cleanIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/false);
        const std::string cleanOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/false, /*isTranslation=*/true);
        const uint64_t tid = (liveTransTurnId_ != 0) ? liveTransTurnId_ : ++nextTurnId_;
        liveTransTurnId_ = 0;
        liveTransInAccum_.clear();
        liveTransOutAccum_.clear();
        liveTransLastUpdateMs_ = 0;
        if (!cleanIn.empty()) {
            flushUpd.turnId = tid;
            flushUpd.stablePrefix = cleanIn;
            flushUpd.fullText = cleanIn;
            flushUpd.isFinal = true;
            flushUpd.hasNativeTranslation = true;
            flushUpd.nativeTranslation = cleanOut;
            hasFlush = true;
        }
    }
    if (hasFlush && !stopRequested_.load(std::memory_order_acquire)) {
        serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        emitTurnUpdate(flushUpd);
    }
}

void RealtimeCaptionSession::flushFallbackAccumIfNeeded(bool force) {
    std::string toCommit;
    uint64_t turnId = 0;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (fallbackAccum_.empty()) return;
        const uint64_t now = platform::monotonicMs();
        const bool idleElapsed = (fallbackLastUpdateMs_ > 0 && now >= fallbackLastUpdateMs_ + 750ULL);
        const bool punctDone = endsWithTerminalSentencePunct(fallbackAccum_);
        if (!force && !idleElapsed && !punctDone) return;
        toCommit = sanitizeCaptionTranscript(std::move(fallbackAccum_));
        turnId = (geminiTurnId_ != 0) ? geminiTurnId_ : ++nextTurnId_;
        geminiTurnId_ = 0;
        fallbackAccum_.clear();
        fallbackLastUpdateMs_ = 0;
        lastEmittedInterim_.clear();
        hadInterimInOpenTurn_ = false;
    }
    if (!toCommit.empty() && !stopRequested_.load(std::memory_order_acquire)) {
        serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        emitTurnUpdate(CaptionTurnUpdate{ turnId, toCommit, toCommit, /*isFinal=*/true });
    }
}

void RealtimeCaptionSession::handleIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                const std::string& jsonText,
                                                GeminiLiveWireMode wireMode) {
    if (!connState || stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;

    if (isGeminiRealtimeKind(cfg_.kind)) {
        GeminiLiveServerEvent ev;
        if (!parseGeminiLiveServerMessage(jsonText, ev)) return;

        if (ev.isSetupComplete || ev.isGoAway || !ev.resumptionHandle.empty()) {
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                if (ev.isSetupComplete) connState->setupComplete = true;
                if (ev.isGoAway) {
                    connState->goAwayReceived = true;
                    connState->wakeLoop.store(true, std::memory_order_release);
                }
                if (ev.resumptionValid && !ev.resumptionHandle.empty()) {
                    connState->resumptionHandle = ev.resumptionHandle;
                }
            }
            if (ev.isSetupComplete) connState->cv.notify_all();
            if (ev.isGoAway) {
                queueCv_.notify_all();
                logInfo("RealtimeCaption: Gemini GoAway received (timeLeft=" + ev.goAwayTimeLeft + "); scheduling rollover");
            }
        }

        if (!connState->routingActive.load(std::memory_order_acquire)) return;

        // Native simultaneous interpreter mode (`models/gemini-4-live-translate`):
        // Both `inputTranscription` and `outputTranscription` stream append-only deltas directly
        // from audio with zero re-translation loops and native `echoTargetLanguage: false`.
        if (wireMode == GeminiLiveWireMode::LiveTranslate) {
            if (ev.hasInputTransObj || ev.hasOutputTransObj) {
                const uint64_t nowMs = platform::monotonicMs();
                lastServerRxMs_.store(nowMs, std::memory_order_release);
                if (ev.finalText.empty() && ev.outputTransText.empty()) {
                    // Heartbeat empty delta while server finishes translating — keep flush timer alive.
                    std::lock_guard<std::mutex> plk(parseMu_);
                    if (!ev.inputLanguageCode.empty()) liveTransLastInLang_ = ev.inputLanguageCode;
                    if (!liveTransInAccum_.empty()) liveTransLastUpdateMs_ = nowMs;
                    return;
                }
                std::vector<CaptionTurnUpdate> toEmit;
                {
                    std::lock_guard<std::mutex> plk(parseMu_);
                    if (!ev.inputLanguageCode.empty()) liveTransLastInLang_ = ev.inputLanguageCode;
                    if (!ev.finalText.empty()) liveTransInAccum_ += ev.finalText;
                    // Guard against orphan late `outputTranscription` fragments arriving after an idle
                    // flush when `liveTransInAccum_` is empty (by causality IN always precedes OUT by
                    // 180-550ms, so an OUT with empty IN belongs to an already-flushed turn).
                    if (!ev.outputTransText.empty() && !liveTransInAccum_.empty()) {
                        liveTransOutAccum_ += ev.outputTransText;
                    }
                    if (!liveTransInAccum_.empty()) liveTransLastUpdateMs_ = nowMs;

                    std::vector<std::string> inSents = splitCaptionSentences(liveTransInAccum_);
                    std::vector<std::string> outSents = splitCaptionSentences(liveTransOutAccum_);
                    const bool inAllComplete = !inSents.empty() && endsWithTerminalSentencePunct(inSents.back());
                    const bool outAllComplete = !outSents.empty() && endsWithTerminalSentencePunct(outSents.back());
                    bool poppedAny = false;
                    if (inAllComplete && outAllComplete && inSents.size() != outSents.size()) {
                        // Both streams hit terminal punctuation simultaneously with a 2-to-1 / 1-to-2
                        // sentence-count difference (e.g. "Wait. Look." -> "等等，看。"). Commit the
                        // synchronized block together and clear both accumulators to prevent off-by-1 drift.
                        const uint64_t tid = (liveTransTurnId_ != 0) ? liveTransTurnId_ : ++nextTurnId_;
                        liveTransTurnId_ = 0;
                        CaptionTurnUpdate done;
                        done.turnId = tid;
                        done.stablePrefix = joinRemainingSentences(inSents);
                        done.fullText = done.stablePrefix;
                        done.isFinal = true;
                        done.hasNativeTranslation = true;
                        done.nativeTranslation = joinRemainingSentences(outSents);
                        toEmit.push_back(std::move(done));
                        inSents.clear();
                        outSents.clear();
                        poppedAny = true;
                    } else {
                        while (!inSents.empty() && endsWithTerminalSentencePunct(inSents.front())) {
                            const bool alignedCounts = (inSents.size() == outSents.size()) ||
                                                       (inSents.size() >= 2u && outSents.size() >= 2u);
                            const bool pairReady = !outSents.empty() &&
                                                   endsWithTerminalSentencePunct(outSents.front()) &&
                                                   alignedCounts;
                            const bool sameLangReady = outSents.empty() &&
                                                       bcp47MatchesTargetLanguage(liveTransLastInLang_, cfg_.targetLanguageCode);
                            if (!pairReady && !sameLangReady) break;

                            const uint64_t tid = (liveTransTurnId_ != 0) ? liveTransTurnId_ : ++nextTurnId_;
                            liveTransTurnId_ = 0;
                            CaptionTurnUpdate done;
                            done.turnId = tid;
                            done.stablePrefix = inSents.front();
                            done.fullText = inSents.front();
                            done.isFinal = true;
                            done.hasNativeTranslation = true;
                            done.nativeTranslation = pairReady ? outSents.front() : std::string{};
                            toEmit.push_back(std::move(done));

                            inSents.erase(inSents.begin());
                            if (pairReady) outSents.erase(outSents.begin());
                            poppedAny = true;
                        }
                    }
                    if (poppedAny) {
                        liveTransInAccum_ = joinRemainingSentences(inSents);
                        liveTransOutAccum_ = joinRemainingSentences(outSents);
                    }
                    const std::string liveIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/true);
                    const std::string liveOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/true, /*isTranslation=*/true);
                    if (!liveIn.empty()) {
                        if (liveTransTurnId_ == 0) liveTransTurnId_ = ++nextTurnId_;
                        CaptionTurnUpdate cur;
                        cur.turnId = liveTransTurnId_;
                        cur.fullText = liveIn;
                        cur.isFinal = false;
                        cur.hasNativeTranslation = true;
                        cur.nativeTranslation = liveOut;
                        toEmit.push_back(std::move(cur));
                    }
                }
                for (const auto& u : toEmit) {
                    if (u.isFinal) serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
                    emitTurnUpdate(u);
                }
            }
            return;
        }

        const bool isDedicatedTranscribe = (wireMode == GeminiLiveWireMode::DedicatedTranscribe);

        if (!ev.interimText.empty()) {
            const std::string clean = sanitizeCaptionTranscript(ev.interimText, /*streamingPartial=*/true);
            bool emit = false;
            bool sealPrevTurn = false;
            uint64_t prevTurnId = 0;
            std::string prevTurnText;
            uint64_t curTurnId = 0;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (!clean.empty() && clean != lastEmittedInterim_) {
                    if (geminiTurnId_ != 0 && isLikelySilentServerTurnReset(lastEmittedInterim_, clean)) {
                        sealPrevTurn = true;
                        prevTurnId = geminiTurnId_;
                        prevTurnText = lastEmittedInterim_;
                        geminiTurnId_ = ++nextTurnId_;
                    } else if (geminiTurnId_ == 0) {
                        geminiTurnId_ = ++nextTurnId_;
                    }
                    curTurnId = geminiTurnId_;
                    lastEmittedInterim_ = clean;
                    hadInterimInOpenTurn_ = true;
                    emit = true;
                }
            }
            if (sealPrevTurn) {
                emitTurnUpdate(CaptionTurnUpdate{ prevTurnId, prevTurnText, prevTurnText, /*isFinal=*/true });
            }
            if (emit) {
                lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                emitTurnUpdate(CaptionTurnUpdate{ curTurnId, {}, clean, /*isFinal=*/false });
            }
        }

        if (!ev.finalText.empty()) {
            if (isDedicatedTranscribe) {
                const std::string clean = sanitizeCaptionTranscript(ev.finalText);
                bool sealOpenInterim = false;
                uint64_t turnId = 0;
                {
                    std::lock_guard<std::mutex> plk(parseMu_);
                    turnId = (geminiTurnId_ != 0) ? geminiTurnId_ : ++nextTurnId_;
                    geminiTurnId_ = 0;
                    lastEmittedInterim_.clear();
                    sealOpenInterim = hadInterimInOpenTurn_;
                    hadInterimInOpenTurn_ = false;
                }
                lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
                if (!clean.empty() || sealOpenInterim) {
                    emitTurnUpdate(CaptionTurnUpdate{ turnId, clean, clean, /*isFinal=*/true });
                }
            } else {
                std::string interimToEmit;
                std::string finalToEmit;
                uint64_t turnId = 0;
                {
                    std::lock_guard<std::mutex> plk(parseMu_);
                    if (geminiTurnId_ == 0) geminiTurnId_ = ++nextTurnId_;
                    turnId = geminiTurnId_;
                    if (fallbackAccum_.empty()) {
                        fallbackAccum_ = ev.finalText;
                    } else if (ev.finalText.size() > fallbackAccum_.size() &&
                               ev.finalText.compare(0, fallbackAccum_.size(), fallbackAccum_) == 0) {
                        fallbackAccum_ = ev.finalText;
                    } else {
                        fallbackAccum_ += ev.finalText;
                    }
                    fallbackLastUpdateMs_ = platform::monotonicMs();
                    const std::string clean = sanitizeCaptionTranscript(fallbackAccum_);
                    if (ev.inputFinished || ev.turnComplete || endsWithTerminalSentencePunct(clean)) {
                        finalToEmit = clean;
                        geminiTurnId_ = 0;
                        fallbackAccum_.clear();
                        fallbackLastUpdateMs_ = 0;
                        lastEmittedInterim_.clear();
                        hadInterimInOpenTurn_ = false;
                    } else if (!clean.empty() && clean != lastEmittedInterim_) {
                        lastEmittedInterim_ = clean;
                        hadInterimInOpenTurn_ = true;
                        interimToEmit = clean;
                    }
                }
                if (!finalToEmit.empty()) {
                    lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                    serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
                    emitTurnUpdate(CaptionTurnUpdate{ turnId, finalToEmit, finalToEmit, /*isFinal=*/true });
                } else if (!interimToEmit.empty()) {
                    lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                    emitTurnUpdate(CaptionTurnUpdate{ turnId, {}, interimToEmit, /*isFinal=*/false });
                }
            }
        } else if (isDedicatedTranscribe && (ev.turnComplete || ev.inputFinished)) {
            bool sealOpenInterim = false;
            uint64_t turnId = 0;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                turnId = geminiTurnId_;
                geminiTurnId_ = 0;
                lastEmittedInterim_.clear();
                sealOpenInterim = hadInterimInOpenTurn_;
                hadInterimInOpenTurn_ = false;
            }
            lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
            serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
            if (sealOpenInterim) {
                emitTurnUpdate(CaptionTurnUpdate{ turnId, {}, {}, /*isFinal=*/true });
            }
        } else if (!isDedicatedTranscribe && (ev.turnComplete || ev.hasModelOutput)) {
            flushFallbackAccumIfNeeded(/*force=*/true);
        }
        return;
    }

    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) {
        OpenAiRealtimeServerEvent ev;
        if (!parseOpenAiRealtimeServerMessage(jsonText, ev)) return;

        if (ev.type == "session.updated" || ev.type == "transcription_session.updated") {
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                connState->setupComplete = true;
            }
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

        if (ev.type == "conversation.item.input_audio_transcription.delta") {
            if (ev.delta.empty()) return;
            std::string rawAccum;
            bool isActiveItem = false;
            uint64_t itemTurnId = 0;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                const bool isNewItem = (openaiItemDeltas_.find(ev.itemId) == openaiItemDeltas_.end());
                if (isNewItem && !ev.itemId.empty()) {
                    openaiItemOrder_.push_back(ev.itemId);
                    if (openaiItemOrder_.size() > 32) {
                        const std::string dropId = openaiItemOrder_.front();
                        openaiItemOrder_.pop_front();
                        openaiItemDeltas_.erase(dropId);
                        openaiItemTurnIds_.erase(dropId);
                        if (activeOpenAiItemId_ == dropId) {
                            activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                        }
                    }
                }
                auto tit = openaiItemTurnIds_.find(ev.itemId);
                if (tit == openaiItemTurnIds_.end()) {
                    itemTurnId = ++nextTurnId_;
                    openaiItemTurnIds_[ev.itemId] = itemTurnId;
                } else {
                    itemTurnId = tit->second;
                }
                if (activeOpenAiItemId_.empty() && !ev.itemId.empty()) {
                    activeOpenAiItemId_ = ev.itemId;
                }
                std::string& buf = openaiItemDeltas_[ev.itemId];
                buf += ev.delta;
                isActiveItem = ev.itemId.empty() || (ev.itemId == activeOpenAiItemId_);
                if (isActiveItem) {
                    rawAccum = buf;
                }
            }
            if (!isActiveItem) {
                lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                return;
            }
            std::string interim = sanitizeCaptionTranscript(rawAccum, /*streamingPartial=*/true);
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (!ev.itemId.empty() && ev.itemId != activeOpenAiItemId_) {
                    interim.clear();
                } else if (interim == lastEmittedInterim_) {
                    interim.clear();
                } else if (!interim.empty()) {
                    lastEmittedInterim_ = interim;
                    hadInterimInOpenTurn_ = true;
                }
            }
            if (!interim.empty()) {
                lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                emitTurnUpdate(CaptionTurnUpdate{ itemTurnId, {}, interim, /*isFinal=*/false });
            }
            return;
        }
        if (ev.type == "conversation.item.input_audio_transcription.completed") {
            std::string raw;
            std::string nextBufferedRaw;
            uint64_t doneTurnId = 0;
            uint64_t nextTurnId = 0;
            bool sealOpenInterim = false;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                auto tit = openaiItemTurnIds_.find(ev.itemId);
                doneTurnId = (tit != openaiItemTurnIds_.end()) ? tit->second : ++nextTurnId_;
                if (tit != openaiItemTurnIds_.end()) openaiItemTurnIds_.erase(tit);

                auto it = openaiItemDeltas_.find(ev.itemId);
                raw = !ev.transcript.empty() ? ev.transcript : (it != openaiItemDeltas_.end() ? it->second : std::string{});
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
                if (!ev.itemId.empty()) {
                    openaiItemOrder_.erase(
                        std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), ev.itemId),
                        openaiItemOrder_.end());
                }
                if (openaiItemDeltas_.size() > 32) {
                    openaiItemDeltas_.clear();
                    openaiItemTurnIds_.clear();
                    openaiItemOrder_.clear();
                }
                if (ev.itemId.empty() || activeOpenAiItemId_ == ev.itemId || activeOpenAiItemId_.empty()) {
                    activeOpenAiItemId_ = openaiItemOrder_.empty() ? std::string{} : openaiItemOrder_.front();
                }
                lastEmittedInterim_.clear();
                sealOpenInterim = hadInterimInOpenTurn_;
                hadInterimInOpenTurn_ = false;
                if (!activeOpenAiItemId_.empty()) {
                    auto nit = openaiItemDeltas_.find(activeOpenAiItemId_);
                    if (nit != openaiItemDeltas_.end()) {
                        nextBufferedRaw = nit->second;
                        auto ntit = openaiItemTurnIds_.find(activeOpenAiItemId_);
                        nextTurnId = (ntit != openaiItemTurnIds_.end()) ? ntit->second : ++nextTurnId_;
                        openaiItemTurnIds_[activeOpenAiItemId_] = nextTurnId;
                    }
                }
            }
            const std::string finalStr = sanitizeCaptionTranscript(std::move(raw));
            lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
            serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
            if (!finalStr.empty() || sealOpenInterim) {
                emitTurnUpdate(CaptionTurnUpdate{ doneTurnId, finalStr, finalStr, /*isFinal=*/true });
            }
            if (!nextBufferedRaw.empty()) {
                std::string nextInterim = sanitizeCaptionTranscript(nextBufferedRaw, /*streamingPartial=*/true);
                if (!nextInterim.empty()) {
                    {
                        std::lock_guard<std::mutex> plk(parseMu_);
                        lastEmittedInterim_ = nextInterim;
                        hadInterimInOpenTurn_ = true;
                    }
                    emitTurnUpdate(CaptionTurnUpdate{ nextTurnId, {}, nextInterim, /*isFinal=*/false });
                }
            }
        }
    }
}

} // namespace hoverdict
