#include "caption/caption_client.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_translator.h"
#include "caption/local_speech_stream.h"
#include "ai/ai_chat_transport.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>

namespace hoverdict {

namespace {

using namespace ai_detail;

std::string buildSinglePassAudioSystemPrompt(const std::string& targetLang,
                                             CaptionDisplayMode mode,
                                             const std::string& sceneContextBlock,
                                             bool continuingIncompleteSentence) {
    const std::string silenceRule =
        "CRITICAL RULE 1: Check the attached audio clip first. If the attached audio clip does NOT contain clearly intelligible spoken human words (for example: silence, background music, instrumental audio, game/UI sound effects, breathing, coughing, or unintelligible noise), you MUST output ONLY `O: [SILENCE]` and NOTHING ELSE" +
        std::string(continuingIncompleteSentence ? " (do NOT repeat [Active incomplete sentence] on silent audio).\n" : ". NEVER invent, guess, or continue text.\n");
    const std::string origRule = continuingIncompleteSentence
        ? "2. When the attached audio clip DOES contain speech, it is the immediate continuation slice (~0.16s leading overlap) of [Active incomplete sentence]. Output `O:` as the updated combined sentence ([Active incomplete sentence] + the newly spoken words in the clip, omitting 1-2 duplicated overlap words at the seam and auto-correcting any boundary-split word or earlier homophone clarified by the new audio or <scene>). Do NOT force a trailing period if the sentence is still unfinished.\n"
        : "2. Transcribe ONLY the words actually spoken in the attached audio clip in their original language with natural punctuation, using <scene> only to disambiguate proper nouns/jargon heard in the audio. If the speaker trails off mid-clause without a natural sentence stop, do NOT force a trailing period.\n";

    std::string prompt;
    if (mode == CaptionDisplayMode::OriginalOnly) {
        prompt = "You are a strict real-time live speech transcription engine.\n" +
                 silenceRule +
                 origRule +
                 "3. If the clip contains multiple distinct sentences or natural subtitle breaks, place each subtitle line on its own line inside `O:`.\n"
                 "Output strictly in plain text (no Markdown or LaTeX; use Unicode symbols like \xCF\x80, \xC3\x97, \xC2\xB2):\n"
                 "O: <spoken words, or [SILENCE]>";
    } else {
        const std::string dest = targetLang.empty() ? "Simplified Chinese" : targetLang;
        const char* transSpan = continuingIncompleteSentence ? "that complete combined sentence `O:`" : "the spoken speech";
        prompt = "You are a strict real-time live speech transcription and simultaneous translation engine.\n" +
                 silenceRule +
                 origRule +
                 "3. Translate " + transSpan + " accurately and naturally into " + dest +
                 ", keeping domain terminology consistent with <scene>. If `O:` is ALREADY completely in " + dest +
                 ", output `T: [SAME]` (NEVER translate " + dest + " into English or another language). "
                 "If it mixes " + dest + " with another language, translate ONLY the foreign parts into " + dest +
                 " and keep the " + dest + " parts natural.\n"
                 "4. If the clip contains multiple distinct sentences or natural subtitle breaks, place each subtitle line on its own line inside `O:`, and put the corresponding translated lines in the exact same line count and order inside `T:`.\n"
                 "Output strictly in this compact tagged format (plain text only, no JSON, no Markdown, no LaTeX — use Unicode symbols like \xCF\x80, \xC3\x97, \xC2\xB2):\n"
                 "O: <spoken words>\n"
                 "T: <accurate, natural " + dest + " translation, or [SAME]>";
    }
    if (!sceneContextBlock.empty()) {
        prompt += "\n" + sceneContextBlock;
    }
    return prompt;
}

std::string buildStage2PolishTranslateSystemPrompt(const std::string& targetLang,
                                                   const std::string& sceneContextBlock) {
    const std::string dest = targetLang.empty() ? "Simplified Chinese" : targetLang;
    std::string prompt =
        "You refine a live ASR speech transcript and translate foreign speech into " + dest + ".\n"
        "1. Fix only obvious ASR homophones, casing, and punctuation in [Live Speech] using <scene> and prior context while staying strictly faithful to what was spoken (never invent unstated words).\n"
        "2. If the speech is ALREADY completely in " + dest + ", output `T: [SAME]` (NEVER translate " + dest +
        " into English or another language). If it mixes " + dest + " with another language, translate ONLY the foreign parts into " + dest + ".\n"
        "3. Output strictly compact line-tagged plain text (no Markdown, no LaTeX, no commentary — use Unicode symbols like \xCF\x80, \xC3\x97, \xC2\xB2):\n"
        "O: <cleaned original speech>\n"
        "T: <accurate, natural " + dest + " translation, or [SAME]>";
    if (!sceneContextBlock.empty()) {
        prompt += "\n" + sceneContextBlock;
    }
    return prompt;
}

std::string mergeAsrPromptHints(const std::string& asrContextHint,
                                const std::string& asrContinuationPrompt,
                                size_t maxBytes = 240) {
    const std::string hint = trimAscii(asrContextHint);
    const std::string cont = trimAscii(asrContinuationPrompt);
    if (hint.empty()) return truncateUtf8Bytes(cont, maxBytes);
    if (cont.empty()) return truncateUtf8Bytes(hint, maxBytes);
    const std::string joined = hint + ". " + cont;
    return truncateUtf8Bytes(joined, maxBytes);
}

bool executeOpenAiAudioTranscriptionsMultipart(const std::string& chatOrBaseEndpoint,
                                               const std::string& transcribeModel,
                                               const std::string& apiKey,
                                               const EncodedAudioChunk& enc,
                                               const std::string& promptHint,
                                               int timeoutMs,
                                               const std::atomic<bool>* cancelFlag,
                                               std::string& outTranscript,
                                               std::string& outError) {
    outTranscript.clear();
    outError.clear();
    std::string base = extractEndpointBaseForApi(normalizeEndpointUrl(chatOrBaseEndpoint));
    if (base.empty()) {
        outError = "Invalid transcription endpoint URL";
        return false;
    }
    const std::string url = base + "/v1/audio/transcriptions";
    const std::string boundary = "----HoverDictLiveCaptionBoundary9f4e2a1b";

    std::string body;
    body.reserve(enc.bytes.size() + 1024);
    auto addField = [&](const char* name, const std::string& val) {
        body += "--" + boundary + "\r\n";
        body += std::string("Content-Disposition: form-data; name=\"") + name + "\"\r\n\r\n";
        body += val + "\r\n";
    };

    addField("model", transcribeModel);
    addField("response_format", "json");
    if (!promptHint.empty()) addField("prompt", promptHint);

    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"speech." + enc.fileExt + "\"\r\n";
    body += "Content-Type: " + enc.mimeType + "\r\n\r\n";
    body.append(reinterpret_cast<const char*>(enc.bytes.data()), enc.bytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    const std::string hdrs = "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
    HttpResponse resp = httpPostJson(url, body, apiKey, timeoutMs, cancelFlag, hdrs);
    if (!resp.ok()) {
        outError = resp.error.empty() ? extractApiErrorMessage(resp.statusCode, resp.body) : resp.error;
        return false;
    }

    JsonValue j;
    if (JsonValue::parse(resp.body, j) && j.isObject()) {
        if (j.get("text").isString()) {
            outTranscript = sanitizeCaptionTranscript(j.get("text").asString());
            return true;
        }
        outError = extractApiErrorMessage(resp.statusCode, resp.body);
        return false;
    }
    const std::string trimmedBody = trimAscii(resp.body);
    const std::string lowHead = toLowerAscii(trimmedBody.substr(0, std::min<size_t>(32, trimmedBody.size())));
    if (lowHead.rfind("<!doctype", 0) == 0 || lowHead.rfind("<html", 0) == 0 ||
        (!trimmedBody.empty() && trimmedBody.front() == '{')) {
        outError = "Unexpected non-JSON transcription response";
        return false;
    }
    outTranscript = sanitizeCaptionTranscript(trimmedBody);
    return true;
}

std::string formatAudioDurSec(double sec) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2fs", sec);
    return buf;
}

} // namespace

ResolvedCaptionRoute resolveCaptionRoute(const AppConfig& cfg,
                                         const ModelManager& modelMgr) {
    ResolvedCaptionRoute r;
    const AiProvider prov = cfg.ai.effectiveProvider();

    InstalledModel speechModel;
    const bool hasLocalSpeech = SpeechRuntimeRunner::resolveInstalledSpeechModel(cfg, modelMgr, speechModel);

    if (prov == AiProvider::CloudApi && !trimAscii(cfg.ai.cloudEndpoint).empty() && !trimAscii(cfg.ai.cloudModel).empty()) {
        const std::string ep = trimAscii(cfg.ai.cloudEndpoint);
        const std::string md = trimAscii(cfg.ai.cloudModel);
        const std::string key = trimAscii(cfg.ai.cloudApiKey);
        const CloudConnectorKind kind = detectCloudConnector(ep);
        const std::string lowHost = parseEndpointUrl(normalizeEndpointUrl(ep)).hostLower;
        const std::string lowMd = toLowerAscii(md);

        r.primaryEndpoint = ep;
        r.primaryModel = md;
        r.primaryApiKey = key;
        r.translateEndpoint = ep;
        r.translateModel = cfg.ai.cloudTranslateModel.empty() ? md : trimAscii(cfg.ai.cloudTranslateModel);
        r.translateApiKey = key;

        if (kind == CloudConnectorKind::GeminiNative) {
            r.kind = CaptionRouteKind::RealtimeGeminiLive;
            r.providerBadge = "Gemini Live";
            // Two-tier Gemini Live translation when user hasn't pinned a custom translate model:
            // - Fast primary Flash models (e.g. gemini-3.6-flash): use gemini-3.5-flash-lite for ultra-fast
            //   speculative interim previews and the user's smarter primary Flash model for finalized lines
            //   so domain slang & unlisted ASR homophones resolve accurately on first mention!
            // - Slow Pro/reasoning models (e.g. gemini-4-pro): route to gemini-3.5-flash-lite for snappy latency.
            if (cfg.ai.cloudTranslateModel.empty() && lowMd.find("flash-lite") == std::string::npos) {
                if (isSlowerCloudReasoningModel(md)) {
                    r.translateModel = "gemini-3.5-flash-lite";
                    r.translateFallbackModel = md;
                } else {
                    r.translateModel = md;
                    r.translateInterimModel = "gemini-3.5-flash-lite";
                    r.translateFallbackModel = "gemini-3.5-flash-lite";
                }
            } else if (!cfg.ai.cloudTranslateModel.empty() && r.translateModel != md) {
                r.translateFallbackModel = md;
            }
            return r;
        }

        if (kind == CloudConnectorKind::OpenAiNative || lowHost.find("api.openai.com") != std::string::npos) {
            r.kind = CaptionRouteKind::RealtimeOpenAi;
            r.providerBadge = "OpenAI Live";
            return r;
        }

        if ((lowHost.find("openrouter.ai") != std::string::npos &&
             (lowMd.find("gemini") != std::string::npos || isAudioCapableOmniModelName(lowMd))) ||
            isAudioCapableOmniModelName(lowMd)) {
            r.kind = CaptionRouteKind::SinglePassCloudAudio;
            r.providerBadge = "Cloud Audio";
            return r;
        }

        if (hasLocalSpeech) {
            r.kind = CaptionRouteKind::TwoStageLocalSpeech;
            r.localSpeechModel = std::move(speechModel);
            r.providerBadge = r.localSpeechModel.displayName + " + Cloud";
            return r;
        }
    }

    if (prov == AiProvider::BuiltinLocal || prov == AiProvider::ExternalLocal) {
        const std::string primEp = trimAscii(cfg.ai.effectivePrimaryEndpoint());
        const std::string primMd = trimAscii(cfg.ai.effectivePrimaryModel());
        const std::string primKey = trimAscii(cfg.ai.effectivePrimaryApiKey());
        const bool isSplit = cfg.ai.effectiveIsSplit();
        const bool builtinPrimaryReady = (prov != AiProvider::BuiltinLocal) ||
                                         !trimAscii(cfg.ai.managedLlama.modelPath).empty();
        const bool builtinTransReady = (prov != AiProvider::BuiltinLocal) ||
                                       (isSplit ? !trimAscii(cfg.ai.managedLlama.translateModelPath).empty()
                                                : builtinPrimaryReady);

        if (hasLocalSpeech) {
            r.kind = CaptionRouteKind::TwoStageLocalSpeech;
            r.localSpeechModel = std::move(speechModel);
            if (builtinTransReady) {
                r.translateEndpoint = isSplit ? trimAscii(cfg.ai.effectiveTranslateEndpoint()) : primEp;
                r.translateModel = isSplit ? trimAscii(cfg.ai.effectiveTranslateModel()) : primMd;
                r.translateApiKey = isSplit ? trimAscii(cfg.ai.effectiveTranslateApiKey()) : primKey;
                r.translateIsDedicatedMt = (!cfg.ai.translateModel.empty() && cfg.ai.translateIsDedicatedMt) ||
                                           isDedicatedMtModelName(r.translateModel);
            }
            r.providerBadge = r.localSpeechModel.displayName;
            return r;
        }

        if (builtinPrimaryReady && !primEp.empty() && !primMd.empty() && isAudioCapableOmniModelName(primMd)) {
            r.kind = CaptionRouteKind::SinglePassLocalOmni;
            r.primaryEndpoint = primEp;
            r.primaryModel = primMd;
            r.primaryApiKey = primKey;
            r.providerBadge = primMd;
            return r;
        }
    }

    if (hasLocalSpeech) {
        r.kind = CaptionRouteKind::TwoStageLocalSpeech;
        r.localSpeechModel = std::move(speechModel);
        r.providerBadge = r.localSpeechModel.displayName;
        return r;
    }

    r.kind = CaptionRouteKind::Unconfigured;
    return r;
}

CaptionTurnOutcome executeCaptionChunk(
    const AppConfig& cfg,
    const ResolvedCaptionRoute& route,
    const SpeechAudioChunk& audioChunk,
    CaptionDisplayMode displayMode,
    const std::string& rollingContextBlock,
    const std::string& asrContinuationPrompt,
    SpeechRuntimeRunner* speechRuntime,
    const std::function<bool(const AppConfig&, const std::atomic<bool>*,
                             std::shared_ptr<void>&, std::string&)>& prepareLocalLlm,
    const CaptionTurnCallbacks& cbs,
    const std::atomic<bool>* cancelFlag,
    const std::string& activeSentenceDraft,
    const std::string& activeTranslationDraft,
    bool skipStage2Translation,
    const std::string& sceneContextBlock,
    const std::string& asrContextHint) {

    CaptionTurnOutcome outcome;
    if (audioChunk.pcm16Mono.empty() || route.kind == CaptionRouteKind::Unconfigured) {
        outcome.errorMessage = "Live Caption model not configured";
        return outcome;
    }
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return outcome;

    const uint64_t tStartMs = platform::monotonicMs();
    const bool isLocalRoute = (route.kind == CaptionRouteKind::SinglePassLocalOmni ||
                               route.kind == CaptionRouteKind::TwoStageLocalSpeech);
    // Keep cloud REST fallback timeout snappy (<= 8.5s) so a single slow server response never stalls captions!
    const int timeoutMs = isLocalRoute
        ? std::clamp(cfg.ai.timeoutMs, 6000, 15000)
        : std::clamp(cfg.ai.timeoutMs, 5000, 8500);
    const double clipSec = (audioChunk.sampleRate > 0)
        ? (static_cast<double>(audioChunk.pcm16Mono.size()) / static_cast<double>(audioChunk.sampleRate))
        : 0.0;
    const std::string clipDur = formatAudioDurSec(clipSec);
    const bool extendingActive = !activeSentenceDraft.empty();

    // -------------------------------------------------------------------------
    // Path 1: Single-Pass Multimodal Audio SSE (Cloud Gemini/OpenRouter or Local Gemma 4 E2B/E4B)
    // -------------------------------------------------------------------------
    if (route.kind == CaptionRouteKind::SinglePassCloudAudio ||
        route.kind == CaptionRouteKind::RealtimeGeminiLive ||
        route.kind == CaptionRouteKind::SinglePassLocalOmni) {

        std::shared_ptr<void> localGuard;
        if (route.kind == CaptionRouteKind::SinglePassLocalOmni &&
            cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal && prepareLocalLlm) {
            std::string wakeErr;
            if (!prepareLocalLlm(cfg, cancelFlag, localGuard, wakeErr)) {
                outcome.errorMessage = wakeErr;
                return outcome;
            }
        }

        const CloudConnectorKind kind = detectCloudConnector(normalizeEndpointUrl(route.primaryEndpoint));
        const bool isGeminiNative = (kind == CloudConnectorKind::GeminiNative);

        EncodedAudioChunk enc;
        if (route.kind == CaptionRouteKind::SinglePassLocalOmni) {
            encodePcm16MonoToWav(audioChunk.pcm16Mono.data(), audioChunk.pcm16Mono.size(),
                                 audioChunk.sampleRate, enc.bytes);
            enc.mimeType = "audio/wav";
            enc.formatTag = "wav";
            enc.fileExt = "wav";
        } else {
            encodeCaptionAudioForCloud(audioChunk.pcm16Mono.data(), audioChunk.pcm16Mono.size(),
                                       audioChunk.sampleRate, /*allowAac=*/isGeminiNative, enc);
        }

        const bool continuingIncomplete = extendingActive && !audioChunk.isFullUtteranceWindow;
        ChatCallRequest req;
        req.endpoint = route.primaryEndpoint;
        req.model = route.primaryModel;
        req.apiKey = route.primaryApiKey;
        req.systemPrompt = buildSinglePassAudioSystemPrompt(
            cfg.targetLanguage, displayMode, sceneContextBlock, continuingIncomplete);
        if (!rollingContextBlock.empty()) {
            req.userText += rollingContextBlock;
        }
        if (continuingIncomplete) {
            req.userText += "[Active incomplete sentence]\n" + activeSentenceDraft + "\n";
            req.userText += "[Attached audio: next speech slice (~0.16s leading overlap) — output O: [SILENCE] if no clear speech; otherwise output the updated combined sentence" +
                            std::string(displayMode == CaptionDisplayMode::OriginalOnly ? "]" : " + full translation]");
        } else {
            req.userText += "[Attached audio — output O: [SILENCE] if no clear speech; otherwise transcribe ONLY words spoken in this clip]";
        }
        req.audioBytes = &enc.bytes;
        req.audioMimeType = enc.mimeType.c_str();
        req.audioFormatTag = enc.formatTag.c_str();
        req.maxTokens = 320;
        req.timeoutMs = timeoutMs;
        req.cancelFlag = cancelFlag;
        req.schema = AiJsonSchemaKind::None;
        req.allowLocalTransientRetry = (route.kind == CaptionRouteKind::SinglePassLocalOmni);
        req.allowHedge = !isLocalEndpointUrl(req.endpoint);

        const std::string& durationPriorPrefix = audioChunk.isFullUtteranceWindow ? std::string{} : activeSentenceDraft;
        auto reconcileWindowPartial = [&](ParsedCaptionTurn pt, bool isDone) -> ParsedCaptionTurn {
            if (!extendingActive || pt.explicitlyEmpty) return pt;
            if (!audioChunk.isFullUtteranceWindow) {
                return reconcileExtendedSentenceTurn(activeSentenceDraft, activeTranslationDraft, pt, isDone);
            }
            if (!isDone) {
                if (countUtf8Codepoints(normalizeCaptionCompareKey(pt.original)) <
                    countUtf8Codepoints(normalizeCaptionCompareKey(activeSentenceDraft))) {
                    pt.original = activeSentenceDraft;
                }
                const std::string nPrevT = normalizeCaptionCompareKey(activeTranslationDraft);
                const std::string nIncT = normalizeCaptionCompareKey(pt.translation);
                const bool extendsT = !nPrevT.empty() && nIncT.size() > nPrevT.size() &&
                                      nIncT.compare(0, nPrevT.size(), nPrevT) == 0;
                if (!activeTranslationDraft.empty() && !extendsT) {
                    pt.translation = activeTranslationDraft;
                }
            }
            return pt;
        };
        std::string acc;
        ChatCallResponse resp = executeChatCompletionStream(req, [&](const std::string& delta) {
            acc += delta;
            if (cbs.onStreamingUpdate) {
                ParsedCaptionTurn pt = parseCaptionProtocolText(acc, displayMode, /*streamingPartial=*/true);
                if (!pt.explicitlyEmpty && !pt.original.empty() &&
                    !isPlausibleSpeechForAudioDuration(
                        reconcileWindowPartial(pt, false).original,
                        durationPriorPrefix, clipSec)) {
                    return; // Suppress runaway hallucination burst during streaming
                }
                auto isStreamingSamePrefix = [](const std::string& raw) -> bool {
                    const std::string t = trimAscii(raw);
                    if (t.empty() || t.front() != '[' || t.size() > 6u) return false;
                    const std::string lo = toLowerAscii(t);
                    return std::strncmp("[same]", lo.c_str(), lo.size()) == 0;
                };
                if (isSameLanguageCaptionSentinel(pt.translation) || isStreamingSamePrefix(pt.translation)) {
                    pt.translation.clear();
                }
                pt = reconcileWindowPartial(std::move(pt), false);
                cbs.onStreamingUpdate(pt);
            }
        });

        const uint64_t elapsedMs = platform::monotonicMs() - tStartMs;
        if (!resp.ok) {
            outcome.errorMessage = resp.error.empty() ? "Live Caption audio stream failed" : resp.error;
            if (!(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                logWarn("LiveCaption [" + route.providerBadge + " " + route.primaryModel + "] clip=" + clipDur +
                        " failed in " + std::to_string(elapsedMs) + "ms: " + outcome.errorMessage);
            }
            return outcome;
        }

        ParsedCaptionTurn finalPt = parseCaptionProtocolText(acc.empty() ? resp.assistantText : acc, displayMode);
        if (isSameLanguageCaptionSentinel(finalPt.translation)) finalPt.translation.clear();
        if (!finalPt.explicitlyEmpty && !finalPt.original.empty()) {
            const std::string checkOrig = reconcileWindowPartial(finalPt, true).original;
            if (!isPlausibleSpeechForAudioDuration(checkOrig, durationPriorPrefix, clipSec)) {
                logInfo("LiveCaption [" + route.providerBadge + "] suppressed implausible speech burst on " + clipDur + " clip");
                finalPt = ParsedCaptionTurn{};
                finalPt.explicitlyEmpty = true;
            }
        }
        if (extendingActive && !finalPt.explicitlyEmpty) {
            finalPt = reconcileWindowPartial(std::move(finalPt), true);
        }

        outcome.ok = true;
        outcome.finalTurn = std::move(finalPt);
        logInfo("LiveCaption [" + route.providerBadge + " " + route.primaryModel + "] clip=" + clipDur +
                (extendingActive ? " (extend)" : " (new)") +
                " latency=" + std::to_string(elapsedMs) + "ms" +
                (outcome.finalTurn.explicitlyEmpty ? " [SILENCE]" : "") +
                (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
        return outcome;
    }

    // -------------------------------------------------------------------------
    // Path 2: Two-Stage Pipeline (Stage 1 Fast Speech ASR -> Stage 2 Context Polish + Translate)
    // -------------------------------------------------------------------------
    std::string rawSlice;

    const std::string mergedAsrPrompt = mergeAsrPromptHints(asrContextHint, asrContinuationPrompt, 240);

    if (route.kind == CaptionRouteKind::TwoStageOpenAiCloud ||
        route.kind == CaptionRouteKind::RealtimeOpenAi) {
        EncodedAudioChunk enc;
        encodeCaptionAudioForCloud(audioChunk.pcm16Mono.data(), audioChunk.pcm16Mono.size(),
                                   audioChunk.sampleRate, /*allowAac=*/false, enc);
        if (!executeOpenAiAudioTranscriptionsMultipart(
                route.primaryEndpoint, "gpt-4o-mini-transcribe", route.primaryApiKey,
                enc, mergedAsrPrompt, timeoutMs, cancelFlag, rawSlice, outcome.errorMessage)) {
            return outcome;
        }
    } else if (route.kind == CaptionRouteKind::TwoStageLocalSpeech) {
        if (!speechRuntime) {
            outcome.errorMessage = "Local speech runtime unavailable";
            return outcome;
        }
        std::string speechEp, speechAlias, speechErr;
        if (!speechRuntime->ensureReady(cfg, route.localSpeechModel, cancelFlag,
                                        cbs.onStatus, speechEp, speechAlias, speechErr)) {
            outcome.errorMessage = speechErr;
            return outcome;
        }
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return outcome;

        EncodedAudioChunk wav;
        encodePcm16MonoToWav(audioChunk.pcm16Mono.data(), audioChunk.pcm16Mono.size(),
                             audioChunk.sampleRate, wav.bytes);
        wav.mimeType = "audio/wav";
        wav.formatTag = "wav";
        wav.fileExt = "wav";

        ChatCallRequest asrReq;
        asrReq.endpoint = speechEp;
        asrReq.model = speechAlias;
        const std::string cleanAsrSysCtx = buildLocalAsrSystemContext(asrContextHint, asrContinuationPrompt, 280);
        if (!cleanAsrSysCtx.empty()) {
            asrReq.systemPrompt = cleanAsrSysCtx;
        }
        asrReq.audioBytes = &wav.bytes;
        asrReq.audioMimeType = "audio/wav";
        asrReq.audioFormatTag = "wav";
        asrReq.maxTokens = 280;
        asrReq.timeoutMs = timeoutMs;
        asrReq.cancelFlag = cancelFlag;
        asrReq.schema = AiJsonSchemaKind::None;
        asrReq.allowLocalTransientRetry = true;
        asrReq.allowHedge = false;

        std::string asrAcc;
        ChatCallResponse asrResp = executeChatCompletionStream(asrReq, [&](const std::string& delta) {
            asrAcc += delta;
            if (cbs.onOriginalDraft) {
                const std::string cleanDraft = sanitizeCaptionTranscript(asrAcc, /*streamingPartial=*/true);
                if (!cleanDraft.empty() &&
                    !isLocalAsrSystemPromptEcho(cleanDraft, asrContextHint, cleanAsrSysCtx) &&
                    isPlausibleSpeechForAudioDuration(cleanDraft, {}, clipSec)) {
                    cbs.onOriginalDraft(extendingActive
                        ? joinOverlapDedupedTranscript(activeSentenceDraft, cleanDraft)
                        : cleanDraft);
                }
            }
        });

        if (!asrResp.ok) {
            if (!executeOpenAiAudioTranscriptionsMultipart(
                    speechEp, speechAlias, "", wav, mergedAsrPrompt,
                    timeoutMs, cancelFlag, rawSlice, outcome.errorMessage)) {
                if (outcome.errorMessage.empty()) outcome.errorMessage = asrResp.error;
                return outcome;
            }
        } else {
            rawSlice = sanitizeCaptionTranscript(asrAcc.empty() ? asrResp.assistantText : asrAcc);
            if (isLocalAsrSystemPromptEcho(rawSlice, asrContextHint, cleanAsrSysCtx)) {
                rawSlice.clear();
            }
        }
    }

    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return outcome;

    if (rawSlice.empty() || !isPlausibleSpeechForAudioDuration(rawSlice, {}, clipSec)) {
        outcome.ok = true;
        outcome.finalTurn.explicitlyEmpty = true;
        return outcome;
    }

    std::string combinedOriginal = extendingActive
        ? joinOverlapDedupedTranscript(activeSentenceDraft, rawSlice)
        : std::move(rawSlice);

    if (cbs.onOriginalDraft) {
        cbs.onOriginalDraft(combinedOriginal);
    }

    if (skipStage2Translation || displayMode == CaptionDisplayMode::OriginalOnly ||
        route.translateEndpoint.empty() || route.translateModel.empty()) {
        outcome.ok = true;
        outcome.finalTurn.original = std::move(combinedOriginal);
        outcome.finalTurn.sawStructuredTag = true;
        return outcome;
    }

    // Stage 2: Context Homophone Polish + Streaming Full-Sentence Translation
    std::shared_ptr<void> localLlmGuard;
    if (cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal && prepareLocalLlm) {
        std::string wakeErr;
        if (!prepareLocalLlm(cfg, cancelFlag, localLlmGuard, wakeErr)) {
            outcome.ok = true;
            outcome.finalTurn.original = std::move(combinedOriginal);
            outcome.finalTurn.translation = activeTranslationDraft;
            outcome.errorMessage = wakeErr;
            return outcome;
        }
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    if (captionTextAlreadyPureTargetLang(combinedOriginal, targetLang)) {
        outcome.ok = true;
        outcome.finalTurn.original = std::move(combinedOriginal);
        outcome.finalTurn.sawStructuredTag = true;
        return outcome;
    }

    ChatCallRequest chatReq;
    chatReq.endpoint = route.translateEndpoint;
    chatReq.model = route.translateModel;
    chatReq.apiKey = route.translateApiKey;
    chatReq.maxTokens = 260;
    chatReq.timeoutMs = timeoutMs;
    chatReq.cancelFlag = cancelFlag;
    chatReq.schema = AiJsonSchemaKind::None;
    chatReq.allowLocalTransientRetry = true;
    chatReq.allowHedge = !isLocalEndpointUrl(chatReq.endpoint);

    if (route.translateIsDedicatedMt) {
        chatReq.userText = "Translate the following spoken subtitle into natural " + targetLang +
                           " (if already completely in " + targetLang + ", output [SAME]):\n" + combinedOriginal;
    } else {
        chatReq.systemPrompt = buildStage2PolishTranslateSystemPrompt(targetLang, sceneContextBlock);
        if (!rollingContextBlock.empty()) {
            chatReq.userText += rollingContextBlock;
        }
        chatReq.userText += "[Live Speech] " + combinedOriginal;
    }

    std::string stage2Acc;
    ChatCallResponse cRes = executeChatCompletionStream(chatReq, [&](const std::string& delta) {
        stage2Acc += delta;
        if (cbs.onStreamingUpdate) {
            ParsedCaptionTurn pt = route.translateIsDedicatedMt
                ? ParsedCaptionTurn{ "", combinedOriginal,
                                     sanitizeCaptionTranscript(stage2Acc, /*streamingPartial=*/true, /*isTranslation=*/true),
                                     true, false }
                : parseCaptionProtocolText(stage2Acc, displayMode, /*streamingPartial=*/true);
            const std::string trTrim = trimAscii(pt.translation);
            const bool samePrefix = !trTrim.empty() && trTrim.front() == '[' && trTrim.size() <= 6u &&
                                    std::strncmp("[same]", toLowerAscii(trTrim).c_str(), trTrim.size()) == 0;
            if (isSameLanguageCaptionSentinel(pt.translation) || samePrefix) pt.translation.clear();
            if (pt.original.empty()) pt.original = combinedOriginal;
            if (extendingActive) {
                pt = reconcileExtendedSentenceTurn(combinedOriginal, activeTranslationDraft, pt, false);
            }
            cbs.onStreamingUpdate(pt);
        }
    });

    outcome.ok = true;
    if (cRes.ok && !trimAscii(stage2Acc).empty()) {
        outcome.finalTurn = route.translateIsDedicatedMt
            ? ParsedCaptionTurn{ "", combinedOriginal, sanitizeCaptionTranscript(stage2Acc), true, false }
            : parseCaptionProtocolText(stage2Acc, displayMode);
        if (isSameLanguageCaptionSentinel(outcome.finalTurn.translation)) {
            outcome.finalTurn.translation.clear();
        }
        if (outcome.finalTurn.original.empty()) {
            outcome.finalTurn.original = combinedOriginal;
        }
    } else {
        outcome.finalTurn.original = std::move(combinedOriginal);
        outcome.finalTurn.translation = activeTranslationDraft;
        outcome.errorMessage = cRes.error;
    }
    return outcome;
}

} // namespace hoverdict
