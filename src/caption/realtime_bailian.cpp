#include "caption/realtime_caption_session.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace hoverdict {

namespace {

JsonValue parseBailianGlossaryPhrasesMap(const std::string& rawGlossary) {
    JsonValue phrases = JsonValue::object();
    if (rawGlossary.empty()) return phrases;

    std::string work = rawGlossary;
    const size_t colonPos = work.find("Glossary (use these exact translations when heard):");
    if (colonPos != std::string::npos) {
        work = work.substr(colonPos + std::strlen("Glossary (use these exact translations when heard):"));
    }

    size_t count = 0;
    for (size_t pos = 0; pos < work.size() && count < 40u; ) {
        size_t sep = std::string::npos;
        size_t sepLen = 1;
        for (const char* d : { ";", "\n", "\r", ",", "\xEF\xBC\x9B", "\xEF\xBC\x8C" }) {
            const size_t p = work.find(d, pos);
            if (p != std::string::npos && (sep == std::string::npos || p < sep)) {
                sep = p;
                sepLen = std::strlen(d);
            }
        }
        const std::string entry = trimAscii(sep == std::string::npos ? work.substr(pos) : work.substr(pos, sep - pos));
        pos = (sep == std::string::npos) ? work.size() : (sep + sepLen);
        if (entry.empty()) continue;

        size_t arrowPos = std::string::npos;
        size_t arrowLen = 0;
        for (const char* a : { "->", "=", "\xE2\x86\x92", ":" }) {
            const size_t p = entry.find(a);
            if (p != std::string::npos) {
                arrowPos = p;
                arrowLen = std::strlen(a);
                break;
            }
        }
        if (arrowPos == std::string::npos) continue;
        std::string src = trimAscii(entry.substr(0, arrowPos));
        std::string dst = trimAscii(entry.substr(arrowPos + arrowLen));
        if (!src.empty() && !dst.empty() && src.size() <= 64u && dst.size() <= 96u) {
            phrases[src] = std::move(dst);
            ++count;
        }
    }
    return phrases;
}

bool isValidBailianHotwordTerm(const std::string& term) {
    if (term.empty() || term.size() > 48u ||
        term.find(':') != std::string::npos || term.find('=') != std::string::npos) {
        return false;
    }
    bool hasNonAscii = false;
    size_t cps = 0, asciiWords = 0;
    bool inWord = false;
    for (size_t i = 0; i < term.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(term, i);
        if (cp == 0xFFFDu) return false;
        ++cps;
        if (cp >= 0x80u) {
            hasNonAscii = true;
            inWord = false;
        } else if (cp <= 0x20u) {
            inWord = false;
        } else if (!inWord) {
            inWord = true;
            ++asciiWords;
        }
    }
    // Official DashScope `parameters.vocabulary` limits: <= 15 chars for CJK/non-ASCII, <= 7 words for pure English/ASCII.
    return hasNonAscii ? (cps <= 15u) : (asciiWords >= 1u && asciiWords <= 7u && term.size() <= 36u);
}

JsonValue makeBailianContextMessagesJson(const std::string& rawPromptHint) {
    const std::string cleanCtx = trimAscii(truncateUtf8Bytes(trimAscii(rawPromptHint), 380));
    if (cleanCtx.empty()) return JsonValue::array();

    JsonValue part = JsonValue::object();
    part["type"] = "input_text";
    part["text"] = cleanCtx;

    JsonValue content = JsonValue::array();
    content.push_back(std::move(part));

    JsonValue msg = JsonValue::object();
    msg["role"] = "user";
    msg["content"] = std::move(content);

    JsonValue arr = JsonValue::array();
    arr.push_back(std::move(msg));
    return arr;
}

} // namespace

std::string buildBailianInferenceRunTaskJson(const std::string& modelName,
                                             const std::string& taskId,
                                             bool minimalSetup,
                                             const std::string& promptHint,
                                             const std::vector<std::string>& languageCodes) {
    const std::string md = trimAscii(modelName).empty() ? "qwen-audio-3.1-asr-flash-streaming" : trimAscii(modelName);
    const std::string tid = trimAscii(taskId).empty() ? makeBailianInferenceTaskId() : trimAscii(taskId);

    JsonValue params = JsonValue::object();
    params["format"] = "pcm";
    params["sample_rate"] = 16000;
    params["heartbeat"] = true;

    JsonValue input = JsonValue::object();
    if (!minimalSetup) {
        const bool isFunAsr = (toLowerAscii(md).find("fun-asr") != std::string::npos);
        if (!isFunAsr) {
            // Keep `sentence_id` bounded (<5s pauses) so DashScope never throttles partial emission to 2-3s/frame.
            params["max_sentence_silence"] = 380;
            params["multi_threshold_mode_enabled"] = true;
            params["semantic_punctuation_enabled"] = false;
        }

        JsonValue langHints = JsonValue::array();
        std::unordered_set<std::string> seenLangs;
        for (const auto& code : sanitizeGeminiLanguageCodes(languageCodes)) {
            const std::string low = toLowerAscii(code);
            const size_t dash = low.find('-');
            std::string sub = (dash == std::string::npos) ? low : low.substr(0, dash);
            if (sub == "cmn") sub = "zh";
            if (!sub.empty() && seenLangs.insert(sub).second) {
                langHints.push_back(std::move(sub));
            }
        }
        // Only lock `language_hints` when the user configured a single explicit source language;
        // when >= 2 OCR languages are enabled, omit it so Qwen-Audio 3.1 auto-detects KO/JA/EN/ZH freely.
        if (langHints.asArray().size() == 1u) {
            params["language_hints"] = std::move(langHints);
        }

        const std::string rawHint = trimAscii(promptHint);
        if (!isFunAsr && !rawHint.empty()) {
            JsonValue ctxArr = makeBailianContextMessagesJson(rawHint);
            if (ctxArr.isArray() && !ctxArr.asArray().empty()) {
                input["context"] = std::move(ctxArr);
            }

            std::string termSource;
            const size_t termsTag = rawHint.find("Terms:");
            if (termsTag != std::string::npos) {
                termSource = trimAscii(rawHint.substr(termsTag + std::strlen("Terms:")));
            } else if (rawHint.find("Topic:") == std::string::npos) {
                termSource = rawHint;
            }

            if (!termSource.empty()) {
                JsonValue vocab = JsonValue::object();
                std::unordered_set<std::string> seenTerms;
                size_t termCount = 0;
                for (size_t pos = 0; pos < termSource.size() && termCount < 24u; ) {
                    size_t sep = std::string::npos;
                    size_t sepLen = 1;
                    for (const char* d : { ",", ";", "\n", "\r", "\xEF\xBC\x8C", "\xE3\x80\x81", "\xEF\xBC\x9B" }) {
                        const size_t p = termSource.find(d, pos);
                        if (p != std::string::npos && (sep == std::string::npos || p < sep)) {
                            sep = p;
                            sepLen = std::strlen(d);
                        }
                    }
                    std::string term = trimAscii(sep == std::string::npos
                        ? termSource.substr(pos) : termSource.substr(pos, sep - pos));
                    pos = (sep == std::string::npos) ? termSource.size() : (sep + sepLen);
                    if (!term.empty() && term.back() == '.') term = trimAscii(term.substr(0, term.size() - 1));
                    if (!isValidBailianHotwordTerm(term)) continue;
                    if (seenTerms.insert(toLowerAscii(term)).second) {
                        vocab[term] = 4;
                        ++termCount;
                    }
                }
                if (!vocab.asObject().empty()) params["vocabulary"] = std::move(vocab);
            }
        }
    }

    JsonValue header = JsonValue::object();
    header["action"] = "run-task";
    header["task_id"] = tid;
    header["streaming"] = "duplex";

    JsonValue payload = JsonValue::object();
    payload["task_group"] = "audio";
    payload["task"] = "asr";
    payload["function"] = "recognition";
    payload["model"] = md;
    payload["parameters"] = std::move(params);
    payload["input"] = std::move(input);

    JsonValue root = JsonValue::object();
    root["header"] = std::move(header);
    root["payload"] = std::move(payload);
    return root.dump();
}

std::string buildBailianInferenceContinueTaskJson(const std::string& taskId,
                                                  const std::string& promptHint) {
    JsonValue header = JsonValue::object();
    header["action"] = "continue-task";
    header["task_id"] = trimAscii(taskId);
    header["streaming"] = "duplex";

    JsonValue input = JsonValue::object();
    JsonValue ctxArr = makeBailianContextMessagesJson(promptHint);
    if (ctxArr.isArray() && !ctxArr.asArray().empty()) {
        input["context"] = std::move(ctxArr);
    }

    JsonValue payload = JsonValue::object();
    payload["input"] = std::move(input);

    JsonValue root = JsonValue::object();
    root["header"] = std::move(header);
    root["payload"] = std::move(payload);
    return root.dump();
}

std::string buildBailianInferenceFinishTaskJson(const std::string& taskId) {
    JsonValue header = JsonValue::object();
    header["action"] = "finish-task";
    header["task_id"] = trimAscii(taskId);
    header["streaming"] = "duplex";

    JsonValue payload = JsonValue::object();
    payload["input"] = JsonValue::object();

    JsonValue root = JsonValue::object();
    root["header"] = std::move(header);
    root["payload"] = std::move(payload);
    return root.dump();
}

std::string buildBailianAsrRealtimeSetupJson(const std::string& modelName,
                                             bool useServerVad,
                                             bool minimalSetup,
                                             const std::string& promptHint,
                                             const std::vector<std::string>& languageCodes) {
    const std::string md = trimAscii(modelName).empty() ? "qwen3-asr-flash-realtime" : trimAscii(modelName);

    JsonValue iat = JsonValue::object();
    iat["model"] = md;
    if (!minimalSetup) {
        const auto cleanLangs = sanitizeGeminiLanguageCodes(languageCodes);
        // When a single explicit source language is configured, hint it; when >= 2 languages are active,
        // omit `"language"` so Qwen3-ASR auto-detects and code-switches across EN/ZH/JA/KO/EU seamlessly.
        if (cleanLangs.size() == 1u) {
            const std::string l0 = toLowerAscii(cleanLangs[0]);
            const size_t dash = l0.find('-');
            iat["language"] = (dash == std::string::npos) ? l0 : l0.substr(0, dash);
        }
        const std::string cleanHint = trimAscii(truncateUtf8Bytes(trimAscii(promptHint), 600));
        if (!cleanHint.empty()) {
            JsonValue corpus = JsonValue::object();
            corpus["text"] = cleanHint;
            iat["corpus"] = std::move(corpus);
        }
    }

    JsonValue modalities = JsonValue::array();
    modalities.push_back("text");

    JsonValue sess = JsonValue::object();
    sess["modalities"] = std::move(modalities);
    sess["input_audio_format"] = "pcm";
    sess["sample_rate"] = 16000;
    sess["input_audio_transcription"] = std::move(iat);

    if (useServerVad) {
        JsonValue vad = JsonValue::object();
        vad["type"] = "server_vad";
        vad["threshold"] = 0.4;
        vad["silence_duration_ms"] = 600;
        sess["turn_detection"] = std::move(vad);
    } else {
        sess["turn_detection"] = JsonValue(nullptr);
    }

    JsonValue root = JsonValue::object();
    root["event_id"] = "evt_hoverdict_asr_setup";
    root["type"] = "session.update";
    root["session"] = std::move(sess);
    return root.dump();
}

std::string buildBailianLiveTranslateSetupJson(const std::string& modelName,
                                               const std::string& targetLanguageCode,
                                               bool minimalSetup,
                                               const std::string& glossaryHint) {
    (void)modelName;
    JsonValue outMods = JsonValue::array();
    outMods.push_back("text"); // Critical: `output_modalities: ["text"]` disables 24kHz TTS audio synthesis

    JsonValue fmt = JsonValue::object();
    fmt["type"] = "pcm";
    fmt["sample_rate"] = 16000;

    // Omit `turn_detection` override so `qwen3.8-livetranslate-flash-realtime` uses its official
    // server `speaker_detection` defaults (official docs forbid `silence_duration_ms <= 2900` under `speaker_detection`).
    JsonValue audioIn = JsonValue::object();
    audioIn["format"] = std::move(fmt);

    JsonValue audio = JsonValue::object();
    audio["input"] = std::move(audioIn);

    JsonValue trans = JsonValue::object();
    trans["language"] = trimAscii(targetLanguageCode).empty() ? "zh" : trimAscii(targetLanguageCode);
    if (!minimalSetup && !glossaryHint.empty()) {
        JsonValue phrases = parseBailianGlossaryPhrasesMap(glossaryHint);
        if (phrases.isObject() && !phrases.asObject().empty()) {
            JsonValue corpus = JsonValue::object();
            corpus["phrases"] = std::move(phrases);
            trans["corpus"] = std::move(corpus);
        }
    }

    JsonValue sess = JsonValue::object();
    sess["output_modalities"] = std::move(outMods);
    sess["audio"] = std::move(audio);
    sess["translation"] = std::move(trans);

    JsonValue root = JsonValue::object();
    root["event_id"] = "evt_hoverdict_lt_setup";
    root["type"] = "session.update";
    root["session"] = std::move(sess);
    return root.dump();
}

void RealtimeCaptionSession::handleBailianLiveTranslateIncomingJson(
    const std::shared_ptr<WsConnState>& connState,
    const std::string& jsonText) {
    JsonValue root;
    if (!JsonValue::parse(jsonText, root) || !root.isObject()) return;

    const std::string type = root.get("type").asString();
    if (type.empty()) return;

    if (type == "session.updated") {
        { std::lock_guard<std::mutex> wlk(connState->mu); connState->setupComplete = true; }
        connState->cv.notify_all();
        return;
    }
    if (type == "error") {
        std::string detail;
        if (root.get("error").isObject()) {
            const auto& e = root.get("error");
            detail = e.get("message").asString();
            if (detail.empty()) detail = e.get("code").asString();
        }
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
        logWarn("RealtimeCaption [Bailian LiveTranslate]: server error: " + detail);
        return;
    }

    if (!connState->routingActive.load(std::memory_order_acquire)) return;

    const uint64_t nowMs = platform::monotonicMs();
    if (type == "input_audio_buffer.speech_started") {
        oaiServerInSpeech_.store(true, std::memory_order_release);
        noteServerRx(nowMs);
        return;
    }
    if (type == "input_audio_buffer.speech_stopped") {
        oaiServerInSpeech_.store(false, std::memory_order_release);
        noteServerRx(nowMs);
        return;
    }

    if (type == "response.done" && root.get("response").isObject()) {
        const auto& u = root.get("response").get("usage");
        if (u.isObject()) {
            const int tot = u.get("total_tokens").asInt(0);
            if (tot > 0) {
                // Bailian Realtime usage is session-cumulative (`=`, not `+=`).
                sessionCumTokens_.store(static_cast<uint64_t>(tot), std::memory_order_release);
            }
        }
    }

    const bool isCommitted = (type == "input_audio_buffer.committed");
    const bool isRespCreated = (type == "response.created");
    const bool isInDelta  = (type == "conversation.item.input_audio_transcription.delta");
    const bool isInText   = (type == "conversation.item.input_audio_transcription.text");
    const bool isInDone   = (type == "conversation.item.input_audio_transcription.completed");
    const bool isOutDelta = (type == "response.text.delta" || type == "response.audio_transcript.delta");
    const bool isOutDone  = (type == "response.text.done" || type == "response.audio_transcript.done");
    const bool isRespDone = (type == "response.done");

    if (isCommitted) oaiServerInSpeech_.store(false, std::memory_order_release);
    if (!isCommitted && !isRespCreated && !isInDelta && !isInText && !isInDone &&
        !isOutDelta && !isOutDone && !isRespDone) {
        return;
    }

    noteServerRx(nowMs);
    std::lock_guard<std::mutex> elk(emitMu_);
    CaptionTurnUpdate upd;
    bool emit = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        auto pushRetired = [](std::deque<std::string>& q, const std::string& id) {
            if (id.empty()) return;
            if (std::find(q.begin(), q.end(), id) == q.end()) q.push_back(id);
            while (q.size() > 24u) q.pop_front();
        };
        auto retireSlotIdx = [&](size_t idx) {
            if (idx >= bailianLtSlots_.size()) return;
            pushRetired(retiredLtItemIds_, bailianLtSlots_[idx].userItemId);
            pushRetired(retiredLtRespIds_, bailianLtSlots_[idx].responseId);
            bailianLtSlots_.erase(bailianLtSlots_.begin() + static_cast<std::ptrdiff_t>(idx));
            hasLiveTransAccum_.store(!bailianLtSlots_.empty() || !liveTransInAccum_.empty(),
                                     std::memory_order_release);
        };
        auto getOrCreateInputSlot = [&](const std::string& itemId) -> int {
            if (!itemId.empty() &&
                std::find(retiredLtItemIds_.begin(), retiredLtItemIds_.end(), itemId) != retiredLtItemIds_.end()) {
                return -1;
            }
            if (!itemId.empty()) {
                for (size_t i = 0; i < bailianLtSlots_.size(); ++i) {
                    if (bailianLtSlots_[i].userItemId == itemId) return static_cast<int>(i);
                }
                for (size_t i = 0; i < bailianLtSlots_.size(); ++i) {
                    if (bailianLtSlots_[i].userItemId.empty() && !bailianLtSlots_[i].inputFinished) {
                        bailianLtSlots_[i].userItemId = itemId;
                        return static_cast<int>(i);
                    }
                }
            } else {
                for (size_t i = 0; i < bailianLtSlots_.size(); ++i) {
                    if (!bailianLtSlots_[i].inputFinished) return static_cast<int>(i);
                }
            }
            while (bailianLtSlots_.size() >= 8u) retireSlotIdx(0);
            LiveTransTurnSlot s;
            s.turnId = ++nextTurnId_;
            s.userItemId = itemId;
            s.lastUpdateMs = nowMs;
            bailianLtSlots_.push_back(std::move(s));
            hasLiveTransAccum_.store(true, std::memory_order_release);
            return static_cast<int>(bailianLtSlots_.size() - 1u);
        };
        auto getOrCreateOutputSlot = [&](const std::string& respId, bool allowCreate) -> int {
            if (!respId.empty() &&
                std::find(retiredLtRespIds_.begin(), retiredLtRespIds_.end(), respId) != retiredLtRespIds_.end()) {
                return -1;
            }
            if (!respId.empty()) {
                for (size_t i = 0; i < bailianLtSlots_.size(); ++i) {
                    if (bailianLtSlots_[i].responseId == respId) return static_cast<int>(i);
                }
                for (size_t i = 0; i < bailianLtSlots_.size(); ++i) {
                    if (bailianLtSlots_[i].responseId.empty() && !bailianLtSlots_[i].outputFinished) {
                        bailianLtSlots_[i].responseId = respId;
                        return static_cast<int>(i);
                    }
                }
            } else {
                for (size_t i = 0; i < bailianLtSlots_.size(); ++i) {
                    if (!bailianLtSlots_[i].outputFinished) return static_cast<int>(i);
                }
            }
            if (!allowCreate) return -1;
            while (bailianLtSlots_.size() >= 8u) retireSlotIdx(0);
            LiveTransTurnSlot s;
            s.turnId = ++nextTurnId_;
            s.responseId = respId;
            s.lastUpdateMs = nowMs;
            bailianLtSlots_.push_back(std::move(s));
            hasLiveTransAccum_.store(true, std::memory_order_release);
            return static_cast<int>(bailianLtSlots_.size() - 1u);
        };

        auto extractRespId = [&]() -> std::string {
            std::string rid = root.get("response_id").asString();
            if (rid.empty() && root.get("response").isObject()) {
                rid = root.get("response").get("id").asString();
            }
            return rid;
        };

        if (isCommitted) {
            const std::string iid = root.get("item_id").asString();
            if (!iid.empty()) getOrCreateInputSlot(iid);
            return;
        }
        if (isRespCreated) {
            const std::string rid = extractRespId();
            if (!rid.empty()) getOrCreateOutputSlot(rid, /*allowCreate=*/true);
            return;
        }

        int slotIdx = -1;
        bool changed = false;
        if (isInDelta || isInText || isInDone) {
            slotIdx = getOrCreateInputSlot(root.get("item_id").asString());
            if (slotIdx < 0) return;
            auto& slot = bailianLtSlots_[static_cast<size_t>(slotIdx)];
            const std::string lang = root.get("language").asString();
            if (!lang.empty()) slot.detectedLang = lang;
            if (isInDelta) {
                const std::string d = root.get("delta").asString();
                if (!d.empty()) {
                    slot.inConfirmed += d;
                    slot.lastUpdateMs = nowMs;
                    changed = true;
                }
            } else if (isInText) {
                const std::string txt = root.get("text").asString();
                const std::string st = root.get("stash").asString();
                if ((!txt.empty() || !st.empty()) && (txt != slot.inConfirmed || st != slot.inStash)) {
                    slot.inConfirmed = txt;
                    slot.inStash = st;
                    slot.lastUpdateMs = nowMs;
                    changed = true;
                }
            } else if (isInDone) {
                if (root.get("transcript").isString()) {
                    slot.inConfirmed = root.get("transcript").asString();
                }
                slot.inStash.clear(); // Discard unconfirmed trailing VAD stash on `.completed`
                slot.inputFinished = true;
                slot.lastUpdateMs = nowMs;
                changed = true;
            }
        } else {
            slotIdx = getOrCreateOutputSlot(extractRespId(), /*allowCreate=*/!isRespDone);
            if (slotIdx < 0) return;
            auto& slot = bailianLtSlots_[static_cast<size_t>(slotIdx)];
            if (isOutDelta) {
                const std::string d = root.get("delta").asString();
                if (!d.empty()) {
                    slot.outAccum += d;
                    slot.lastUpdateMs = nowMs;
                    changed = true;
                }
            } else if (isOutDone) {
                const std::string t = root.get("text").asString().empty()
                    ? root.get("transcript").asString() : root.get("text").asString();
                if (!t.empty()) slot.outAccum = t;
                slot.outputFinished = true;
                slot.lastUpdateMs = nowMs;
                changed = true;
            } else if (isRespDone) {
                if (!slot.outputFinished) changed = true;
                slot.outputFinished = true;
                slot.lastUpdateMs = nowMs;
            }
        }

        auto& slot = bailianLtSlots_[static_cast<size_t>(slotIdx)];
        const std::string rawIn = slot.inputFinished ? slot.inConfirmed : (slot.inConfirmed + slot.inStash);
        const std::string cleanIn = sanitizeCaptionTranscript(rawIn, /*streamingPartial=*/!slot.inputFinished);

        if (slot.inputFinished && cleanIn.empty()) {
            const uint64_t tid = slot.turnId;
            const bool hadOpenTurn = slot.hadEmitted;
            retireSlotIdx(static_cast<size_t>(slotIdx));
            if (hadOpenTurn) {
                upd.turnId = tid;
                upd.isFinal = true;
                upd.hasNativeTranslation = true;
                upd.atomicTurnRow = true;
                upd.retractOpenTurn = true;
                upd.hasDualTrackFinality = true;
                upd.inputFinalized = true;
                upd.outputFinalized = true;
                emit = true;
            }
        } else if (slot.inputFinished && slot.outputFinished) {
            std::string cleanOut = sanitizeCaptionTranscript(
                slot.outAccum, /*streamingPartial=*/false, /*isTranslation=*/true);
            if (!slot.detectedLang.empty() &&
                bcp47MatchesTargetLanguage(slot.detectedLang, cfg_.targetLanguageCode)) {
                cleanOut.clear();
            }
            upd.turnId = slot.turnId;
            upd.stablePrefix = cleanIn;
            upd.fullText = cleanIn;
            upd.isFinal = true;
            upd.hasNativeTranslation = true;
            upd.nativeTranslation = std::move(cleanOut);
            upd.atomicTurnRow = true;
            upd.detectedLanguageCode = slot.detectedLang;
            upd.hasDualTrackFinality = true;
            upd.inputFinalized = true;
            upd.outputFinalized = true;
            retireSlotIdx(static_cast<size_t>(slotIdx));
            emit = true;
        } else if (changed && !cleanIn.empty()) {
            const std::string cleanStable = sanitizeCaptionTranscript(slot.inConfirmed, /*streamingPartial=*/false);
            std::string liveOut = sanitizeCaptionTranscript(
                slot.outAccum, /*streamingPartial=*/!slot.outputFinished, /*isTranslation=*/true);
            if (!slot.detectedLang.empty() &&
                bcp47MatchesTargetLanguage(slot.detectedLang, cfg_.targetLanguageCode)) {
                liveOut.clear();
            }
            slot.hadEmitted = true;
            upd.turnId = slot.turnId;
            upd.stablePrefix = cleanStable;
            upd.fullText = cleanIn;
            upd.isFinal = false;
            upd.hasNativeTranslation = true;
            upd.nativeTranslation = std::move(liveOut);
            upd.atomicTurnRow = true;
            upd.detectedLanguageCode = slot.detectedLang;
            upd.hasDualTrackFinality = true;
            upd.inputFinalized = slot.inputFinished;
            upd.outputFinalized = slot.outputFinished;
            emit = true;
        }
    }

    if (emit) {
        serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
        if (upd.isFinal) {
            serverTrueFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
            serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        }
        emitTurnUpdateLocked(upd);
    }
    notifyLoopWake();
}

void RealtimeCaptionSession::handleBailianInferenceIncomingJson(
    const std::shared_ptr<WsConnState>& connState,
    const std::string& jsonText) {
    JsonValue root;
    if (!JsonValue::parse(jsonText, root) || !root.isObject()) return;

    const auto& hdr = root.get("header");
    const std::string event = hdr.get("event").asString();
    if (event.empty()) return;

    if (event == "task-started") {
        { std::lock_guard<std::mutex> wlk(connState->mu); connState->setupComplete = true; }
        connState->cv.notify_all();
        return;
    }
    if (event == "task-failed") {
        std::string detail = hdr.get("error_message").asString();
        const std::string code = hdr.get("error_code").asString();
        if (!code.empty()) {
            detail = detail.empty() ? code : (code + ": " + detail);
        }
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            connState->peerError = detail;
            connState->peerClosed = true;
            connState->wakeLoop.store(true, std::memory_order_release);
        }
        connState->cv.notify_all();
        notifyLoopWake();
        return;
    }
    if (event == "task-finished") {
        const auto& u = root.get("payload").get("usage");
        if (u.isObject()) {
            const int tot = u.get("total_tokens").asInt(0);
            if (tot > 0) sessionCumTokens_.store(static_cast<uint64_t>(tot), std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            connState->peerClosed = true;
            connState->wakeLoop.store(true, std::memory_order_release);
        }
        connState->cv.notify_all();
        notifyLoopWake();
        return;
    }

    if (event != "result-generated" || !connState->routingActive.load(std::memory_order_acquire)) {
        return;
    }

    const uint64_t nowMs = platform::monotonicMs();
    noteServerRx(nowMs);

    const auto& payload = root.get("payload");
    if (payload.get("usage").isObject()) {
        const int tot = payload.get("usage").get("total_tokens").asInt(0);
        if (tot > 0) {
            // Verified empirically on multi-sentence streams: Bailian inference `usage.total_tokens` is cumulative.
            sessionCumTokens_.store(static_cast<uint64_t>(tot), std::memory_order_release);
        }
    }

    const JsonValue& outObj = payload.get("output");
    const JsonValue& sent = outObj.get("sentence").isObject() ? outObj.get("sentence") : payload.get("sentence");
    if (!sent.isObject()) return;

    auto extractWordSpans = [](const JsonValue& obj) -> std::vector<BailianWordSpan> {
        std::vector<BailianWordSpan> out;
        if (!obj.get("words").isArray()) return out;
        const auto& wArr = obj.get("words").asArray();
        out.reserve(wArr.size());
        for (const auto& w : wArr) {
            if (!w.isObject()) continue;
            const std::string piece = w.get("text").asString() + w.get("punctuation").asString();
            if (!piece.empty()) out.push_back(BailianWordSpan{ piece, w.get("fixed").asBool(false) });
        }
        return out;
    };

    if (sent.get("heartbeat").asBool(false)) {
        std::lock_guard<std::mutex> elk(emitMu_);
        std::vector<CaptionTurnUpdate> hbEmit;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            for (const auto& key : openaiItemOrder_) {
                auto sit = itemStabilizers_.find(key);
                if (sit == itemStabilizers_.end() || sit->second.hasEmitted()) continue;
                const auto sr = sit->second.onBailianHeartbeat(nowMs, 400ULL);
                const std::string cleanEmit = sr.changed
                    ? sanitizeCaptionTranscript(sr.emittedText, /*streamingPartial=*/true) : std::string{};
                if (!cleanEmit.empty() && openaiItemDeltas_[key] != cleanEmit) {
                    auto tit = openaiItemTurnIds_.find(key);
                    const uint64_t tid = (tit != openaiItemTurnIds_.end())
                        ? tit->second : (openaiItemTurnIds_[key] = ++nextTurnId_);
                    openaiItemDeltas_[key] = cleanEmit;
                    lastEmittedInterim_ = cleanEmit;
                    oaiHadOpenInterim_ = true;
                    CaptionTurnUpdate upd{ tid, {}, cleanEmit, /*isFinal=*/false };
                    upd.atomicTurnRow = true;
                    hbEmit.push_back(std::move(upd));
                }
            }
        }
        for (const auto& u : hbEmit) emitTurnUpdateLocked(u);
        return;
    }

    const int64_t sid = sent.get("sentence_id").asInt(0);
    const std::string itemKey = "s_" + std::to_string(sid);
    const bool isEnd = sent.get("sentence_end").asBool(false);
    const std::string rawText = sent.get("text").asString();

    std::lock_guard<std::mutex> elk(emitMu_);
    std::vector<CaptionTurnUpdate> toEmit;
    bool gotTranscript = false;
    bool gotTrueFinal = false;
    uint32_t finalsCount = 0;

    {
        std::lock_guard<std::mutex> plk(parseMu_);
        auto ensureTurnId = [&](const std::string& key) -> uint64_t {
            if (std::find(openaiItemOrder_.begin(), openaiItemOrder_.end(), key) == openaiItemOrder_.end()) {
                openaiItemOrder_.push_back(key);
            }
            auto it = openaiItemTurnIds_.find(key);
            if (it != openaiItemTurnIds_.end()) return it->second;
            const uint64_t tid = ++nextTurnId_;
            openaiItemTurnIds_[key] = tid;
            return tid;
        };

        if (!isEnd) {
            const std::string clean = sanitizeCaptionTranscript(rawText, /*streamingPartial=*/true);
            const std::vector<BailianWordSpan> words = extractWordSpans(sent);
            auto dit = openaiItemDeltas_.find(itemKey);
            if (!clean.empty()) {
                gotTranscript = true;
                if (std::find(openaiItemOrder_.begin(), openaiItemOrder_.end(), itemKey) == openaiItemOrder_.end()) {
                    openaiItemOrder_.push_back(itemKey);
                }
                auto& stab = itemStabilizers_[itemKey];
                const InterimStabilizerResult sr = stab.feedBailianWords(rawText, words, nowMs);
                const std::string cleanEmit = sr.changed
                    ? sanitizeCaptionTranscript(sr.emittedText, /*streamingPartial=*/true) : std::string{};
                const std::string cleanFixed = sr.stablePrefix.empty()
                    ? std::string{} : sanitizeCaptionTranscript(sr.stablePrefix, /*streamingPartial=*/true);
                if (!cleanEmit.empty() && (dit == openaiItemDeltas_.end() || dit->second != cleanEmit)) {
                    const uint64_t tid = ensureTurnId(itemKey);
                    openaiItemDeltas_[itemKey] = cleanEmit;
                    lastEmittedInterim_ = cleanEmit;
                    oaiHadOpenInterim_ = true;
                    CaptionTurnUpdate upd{ tid, {}, cleanEmit, /*isFinal=*/false };
                    if (!cleanFixed.empty() && cleanEmit.size() >= cleanFixed.size() &&
                        cleanEmit.compare(0, cleanFixed.size(), cleanFixed) == 0) {
                        upd.stablePrefix = cleanFixed;
                    }
                    upd.atomicTurnRow = true;
                    toEmit.push_back(std::move(upd));
                }
            } else if (dit != openaiItemDeltas_.end()) {
                uint64_t tid = 0;
                auto tit = openaiItemTurnIds_.find(itemKey);
                if (tit != openaiItemTurnIds_.end()) {
                    tid = tit->second;
                    openaiItemTurnIds_.erase(tit);
                }
                openaiItemDeltas_.erase(dit);
                itemStabilizers_.erase(itemKey);
                openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), itemKey),
                                       openaiItemOrder_.end());
                lastEmittedInterim_.clear();
                oaiHadOpenInterim_ = !openaiItemDeltas_.empty();
                if (tid != 0) {
                    CaptionTurnUpdate ret{ tid, {}, {}, /*isFinal=*/false };
                    ret.atomicTurnRow = true;
                    ret.retractOpenTurn = true;
                    toEmit.push_back(std::move(ret));
                }
            }
        } else {
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                connState->bailianUnflushedAudibleSamples16k = 0;
            }
            const std::string cleanFinal = sanitizeCaptionTranscript(rawText, /*streamingPartial=*/false);
            const auto dit = openaiItemDeltas_.find(itemKey);
            const bool hadInterim = (dit != openaiItemDeltas_.end());
            uint64_t tid = 0;
            auto tit = openaiItemTurnIds_.find(itemKey);
            if (tit != openaiItemTurnIds_.end()) {
                tid = tit->second;
                openaiItemTurnIds_.erase(tit);
            } else if (!cleanFinal.empty() || hadInterim) {
                tid = ++nextTurnId_;
            }
            if (hadInterim) openaiItemDeltas_.erase(dit);
            itemStabilizers_.erase(itemKey);
            openaiItemOrder_.erase(std::remove(openaiItemOrder_.begin(), openaiItemOrder_.end(), itemKey),
                                   openaiItemOrder_.end());
            lastEmittedInterim_.clear();
            oaiHadOpenInterim_ = !openaiItemDeltas_.empty();

            if (!cleanFinal.empty()) {
                gotTranscript = true;
                gotTrueFinal = true;
                ++finalsCount;
                CaptionTurnUpdate upd{ tid, cleanFinal, cleanFinal, /*isFinal=*/true };
                upd.atomicTurnRow = true;
                toEmit.push_back(std::move(upd));
            } else if (hadInterim) {
                CaptionTurnUpdate ret{ tid, {}, {}, /*isFinal=*/true };
                ret.atomicTurnRow = true;
                ret.retractOpenTurn = true;
                ++finalsCount;
                toEmit.push_back(std::move(ret));
            }

            if (sent.get("stash").isObject()) {
                const auto& st = sent.get("stash");
                const int64_t stSid = st.get("sentence_id").asInt(0);
                const std::string rawStash = st.get("text").asString();
                const std::string cleanStash = sanitizeCaptionTranscript(rawStash, /*streamingPartial=*/true);
                if (stSid > sid && !cleanStash.empty()) {
                    const std::string stKey = "s_" + std::to_string(stSid);
                    if (std::find(openaiItemOrder_.begin(), openaiItemOrder_.end(), stKey) == openaiItemOrder_.end()) {
                        openaiItemOrder_.push_back(stKey);
                    }
                    const auto stWords = extractWordSpans(st);
                    const auto sr = itemStabilizers_[stKey].feedBailianWords(rawStash, stWords, nowMs);
                    const std::string cleanEmit = sr.changed
                        ? sanitizeCaptionTranscript(sr.emittedText, /*streamingPartial=*/true) : std::string{};
                    if (!cleanEmit.empty()) {
                        const uint64_t stTid = ensureTurnId(stKey);
                        openaiItemDeltas_[stKey] = cleanEmit;
                        lastEmittedInterim_ = cleanEmit;
                        oaiHadOpenInterim_ = true;
                        CaptionTurnUpdate stUpd{ stTid, {}, cleanEmit, /*isFinal=*/false };
                        const std::string cleanFixed = sr.stablePrefix.empty()
                            ? std::string{} : sanitizeCaptionTranscript(sr.stablePrefix, /*streamingPartial=*/true);
                        if (!cleanFixed.empty() && cleanEmit.size() >= cleanFixed.size() &&
                            cleanEmit.compare(0, cleanFixed.size(), cleanFixed) == 0) {
                            stUpd.stablePrefix = cleanFixed;
                        }
                        stUpd.atomicTurnRow = true;
                        toEmit.push_back(std::move(stUpd));
                    }
                    gotTranscript = true;
                }
            }
        }
    }

    if (gotTranscript) serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
    if (gotTrueFinal) serverTrueFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
    if (finalsCount > 0) serverFinalSeq_.fetch_add(finalsCount, std::memory_order_acq_rel);
    for (const auto& u : toEmit) emitTurnUpdateLocked(u);
    if (finalsCount > 0) notifyLoopWake();
}

bool RealtimeCaptionSession::sendBailianOutboundItem(
    platform::WebSocketClient& ws,
    const std::shared_ptr<WsConnState>& connState,
    const OutboundItem& item,
    GeminiLiveWireMode wireMode,
    const std::string& modelName,
    bool useManualCommit,
    size_t& ioUncommittedSamples16k) {
    std::string sendErr;
    if (connState && connState->bailianInferenceTask) {
        if (item.kind == OutboundItem::Kind::AudioPcm16k) {
            if (item.pcm.empty()) return true;
            if (!ws.sendBinary(reinterpret_cast<const uint8_t*>(item.pcm.data()),
                               item.pcm.size() * sizeof(int16_t), sendErr)) {
                logWarn("RealtimeCaption [Bailian ASR]: binary send failed (" + sendErr + "); reconnecting");
                return false;
            }
            std::lock_guard<std::mutex> wlk(connState->mu);
            if (item.isAudible) {
                connState->bailianTrailingQuietSamples16k = 0;
                connState->bailianUnflushedAudibleSamples16k += item.pcm.size();
            } else {
                connState->bailianTrailingQuietSamples16k += item.pcm.size();
            }
            return true;
        }
        if (item.kind == OutboundItem::Kind::FlushEnd) {
            size_t needSilentSamples = 0;
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                const size_t kMinFlushSilenceSamples = 22u * kChunkSamples40Ms; // 880 ms exceeds both 380 ms & tier-1 800 ms defaults
                if ((connState->bailianUnflushedAudibleSamples16k > 0 || hasActiveUnfinalizedTurn(wireMode)) &&
                    connState->bailianTrailingQuietSamples16k < kMinFlushSilenceSamples) {
                    needSilentSamples = kMinFlushSilenceSamples - connState->bailianTrailingQuietSamples16k;
                }
                connState->bailianTrailingQuietSamples16k = kMinFlushSilenceSamples;
                connState->bailianUnflushedAudibleSamples16k = 0;
            }
            if (needSilentSamples > 0) {
                const std::vector<int16_t> zeroChunk(kChunkSamples40Ms, 0);
                size_t sent = 0;
                while (sent < needSilentSamples) {
                    const size_t n = std::min(kChunkSamples40Ms, needSilentSamples - sent);
                    if (!ws.sendBinary(reinterpret_cast<const uint8_t*>(zeroChunk.data()),
                                       n * sizeof(int16_t), sendErr)) {
                        logWarn("RealtimeCaption [Bailian ASR]: silence flush failed (" + sendErr + "); reconnecting");
                        return false;
                    }
                    sent += n;
                }
                if (cbs_.onWireTrace) cbs_.onWireTrace("TX_CTRL", "bailian_silence_flush");
            }
            return true;
        }
        if (item.kind == OutboundItem::Kind::UpdatePrompt) {
            if (toLowerAscii(modelName).find("fun-asr") != std::string::npos ||
                trimAscii(item.promptHint).empty()) {
                return true;
            }
            std::string taskId;
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                if (connState->peerClosed || connState->bailianTaskId.empty()) return true;
                taskId = connState->bailianTaskId;
            }
            const std::string contJson = buildBailianInferenceContinueTaskJson(taskId, item.promptHint);
            if (!ws.sendText(contJson, sendErr)) {
                logWarn("RealtimeCaption [Bailian ASR]: continue-task failed (" + sendErr + "); reconnecting");
                return false;
            }
            if (cbs_.onWireTrace) cbs_.onWireTrace("TX_CTRL", contJson);
            return true;
        }
        return true;
    }

    // `/api-ws/v1/realtime` (`qwen3.8-livetranslate-flash-realtime` or explicit `*-realtime` override)
    std::string frameJson;
    if (item.kind == OutboundItem::Kind::AudioPcm16k) {
        if (item.pcm.empty()) return true;
        ioUncommittedSamples16k += item.pcm.size();
        frameJson = buildOpenAiRealtimeAudioAppendJson(item.pcm.data(), item.pcm.size());
    } else if (item.kind == OutboundItem::Kind::UpdatePrompt) {
        if (cfg_.kind != RealtimeStreamKind::BailianRealtimeTranscribe ||
            wireMode != GeminiLiveWireMode::DedicatedTranscribe) {
            return true;
        }
        std::vector<std::string> langs;
        { std::lock_guard<std::mutex> mlk(metaMu_); langs = languageCodes_; }
        frameJson = buildBailianAsrRealtimeSetupJson(modelName, !useManualCommit, false, item.promptHint, langs);
    } else {
        if (wireMode == GeminiLiveWireMode::LiveTranslate) {
            ioUncommittedSamples16k = 0;
            return true;
        }
        const bool needCommit = (useManualCommit && ioUncommittedSamples16k > 0) ||
                                (!useManualCommit && oaiServerInSpeech_.load(std::memory_order_acquire) &&
                                 ioUncommittedSamples16k > 0);
        if (!needCommit) {
            ioUncommittedSamples16k = 0;
            return true;
        }
        if (ioUncommittedSamples16k < kChunkSamples100Ms) {
            const std::vector<int16_t> pad(kChunkSamples100Ms - ioUncommittedSamples16k, 0);
            if (!ws.sendText(buildOpenAiRealtimeAudioAppendJson(pad.data(), pad.size()), sendErr)) {
                logWarn("RealtimeCaption: send failed (" + sendErr + "); reconnecting");
                return false;
            }
        }
        ioUncommittedSamples16k = 0;
        oaiServerInSpeech_.store(false, std::memory_order_release);
        frameJson = buildOpenAiRealtimeAudioCommitJson();
    }

    if (!ws.sendText(frameJson, sendErr)) {
        logWarn("RealtimeCaption: send failed (" + sendErr + "); reconnecting");
        return false;
    }
    if (cbs_.onWireTrace && item.kind != OutboundItem::Kind::AudioPcm16k) {
        cbs_.onWireTrace("TX_CTRL", frameJson);
    }
    return true;
}

} // namespace hoverdict
