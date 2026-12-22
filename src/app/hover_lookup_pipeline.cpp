#include "app/hover_lookup_pipeline.h"
#include "ai/ai_client.h"
#include "ai/ai_pipeline.h"
#include "capture/screen_capture.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/selectable_text_picker.h"
#include "ui/word_highlight_core.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

namespace {

bool isCancelled(const std::atomic<bool>* flag) {
    return flag && flag->load(std::memory_order_acquire);
}

bool isUniformNearCursor(const CapturedImage& img) {
    if (!img.valid()) return true;
    const float pxScale = std::max(1.0f, img.pixelScale);
    const float sc = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f) * pxScale;
    const int cx = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
    const int cy = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));
    const int halfW = static_cast<int>(std::round(48.0f * sc));
    const int halfH = static_cast<int>(std::round(28.0f * sc));
    const int x0 = std::max(0, cx - halfW);
    const int y0 = std::max(0, cy - halfH);
    const int x1 = std::min(img.width - 1, cx + halfW);
    const int y1 = std::min(img.height - 1, cy + halfH);
    if (x0 > x1 || y0 > y1) return true;

    const size_t idx0 = (static_cast<size_t>(y0) * img.width + x0) * 4;
    const int b0 = img.bgra[idx0], g0 = img.bgra[idx0 + 1], r0 = img.bgra[idx0 + 2];
    for (int y = y0; y <= y1; y += 2) {
        for (int x = x0; x <= x1; x += 2) {
            const size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
            if (std::abs(static_cast<int>(img.bgra[idx]) - b0) > 6 ||
                std::abs(static_cast<int>(img.bgra[idx + 1]) - g0) > 6 ||
                std::abs(static_cast<int>(img.bgra[idx + 2]) - r0) > 6) {
                return false;
            }
        }
    }
    return true;
}

void runPhase2AlignIfNeeded(const AppConfig& cfg,
                            bool runPhase2Align,
                            const std::atomic<bool>* cancelFlag,
                            const HoverLookupHooks* hooks,
                            AiExplainResult& aiRes) {
    if (!runPhase2Align || aiRes.sentence.text.empty() || aiRes.translation.text.empty()) return;
    if (isCancelled(cancelFlag)) return;

    std::vector<WordAlignment> refined;
    if (AiClient::alignSentencePair(cfg, aiRes.sentence, aiRes.translation, refined, cancelFlag) &&
        !isCancelled(cancelFlag) && !refined.empty()) {
        aiRes.alignments = std::move(refined);
        backfillTranslationHighlightFromAlignments(aiRes.sentence, aiRes.translation, aiRes.alignments);
        if (hooks && hooks->onAlignmentsReady) {
            hooks->onAlignmentsReady(aiRes.alignments);
        }
    }
}

} // namespace

bool probeHoverVisionCapability(const AppConfig& cfgSnap,
                                bool aiEnabled,
                                const std::atomic<bool>* cancelFlag) {
    if (aiEnabled && cfgSnap.ai.effectiveProvider() == AiProvider::ExternalLocal &&
        cfgSnap.ai.effectiveVisionEnabled()) {
        probeOllamaModelCapabilities(cfgSnap.ai.effectivePrimaryEndpoint(),
                                     cfgSnap.ai.effectivePrimaryModel(),
                                     cfgSnap.ai.effectivePrimaryApiKey(),
                                     cancelFlag);
        if (isCancelled(cancelFlag)) return false;
    }
    return aiEnabled && cfgSnap.ai.effectiveVisionEnabled() &&
        endpointModelSupportsVision(cfgSnap.ai.effectivePrimaryEndpoint(), cfgSnap.ai.effectivePrimaryModel());
}

DictEntry lookupDictOrPlaceholder(DictManager& mgr, const std::string& word) {
    DictEntry e = mgr.lookup(word);
    if (!e.found) {
        e.headword = word;
        e.queriedWord = word;
    }
    return e;
}

HoverLookupOutcome runHoverLookupPipeline(
    const HoverLookupEnv& env,
    const AppConfig& cfg,
    const CapturedImage& img,
    OcrHit hit,
    bool fromDirectHit,
    bool runAi,
    const std::atomic<bool>* cancelFlag,
    const HoverLookupHooks* hooks) {

    HoverLookupOutcome out;
    out.hit = hit;

    const AiProvider prov = cfg.ai.effectiveProvider();
    const bool aiEnabled = runAi && isAiEffectivelyConfigured(cfg);
    const bool isCloud = (prov == AiProvider::CloudApi);
    auto dictLookupFn = [&env](const std::string& w) {
        return env.dictMgr ? env.dictMgr->lookup(w) : DictEntry{};
    };
    auto lookupOrPh = [&env](const std::string& w) {
        if (env.dictMgr) return lookupDictOrPlaceholder(*env.dictMgr, w);
        DictEntry e;
        e.headword = w;
        e.queriedWord = w;
        return e;
    };

    // =========================================================================
    // Branch 1: Local OCR found no word -> VisionFallback pipeline
    // =========================================================================
    if (!hit.found) {
        const bool uniform = isUniformNearCursor(img);
        const bool useVision = (aiEnabled && !uniform)
            ? probeHoverVisionCapability(cfg, aiEnabled, cancelFlag)
            : false;
        if (isCancelled(cancelFlag)) return out;
        logInfo("Local OCR found no word under cursor; trying Vision fallback=" +
                std::string((aiEnabled && useVision && !uniform) ? "yes" : "no") +
                (uniform ? " (uniform cursor patch)" : ""));
        if (!aiEnabled || !useVision || uniform) {
            out.visionFallbackMissed = true;
            return out;
        }

        if (hooks && hooks->onOfflineReady) {
            hooks->onOfflineReady(DictEntry{}, hit, /*isVisionFallbackPending=*/true);
        }

        const int cropMaxW = 960;
        const int cropMaxH = isCloud ? 600 : 580;
        const int cropJpegQ = 85;

        CjkGlyphMatch cjkMatch;
        attachCjkPixelGlyphHint(env.cjkGlyphMatcher, dictLookupFn, cfg, img, hit, cjkMatch);
        out.hit = hit;
        if (isCancelled(cancelFlag)) return out;

        std::vector<uint8_t> jpeg;
        const int glyphH = cjkMatch.valid ? cjkMatch.glyphScreenRect.height() : 0;
        const bool encoded = IScreenCapture::encodeRoiWithCursorMarkerJpeg(
            img, jpeg, cropMaxW, cropJpegQ, nullptr, VlmCropMode::VisionFallback, cropMaxH, glyphH);
        if (!encoded || isCancelled(cancelFlag)) {
            out.aiAttempted = true;
            return out;
        }

        if (hooks && hooks->onBeforeAi) {
            std::string abortErr;
            if (!hooks->onBeforeAi(abortErr)) {
                out.aiAborted = true;
                out.aiAbortError = std::move(abortErr);
                return out;
            }
        }
        if (isCancelled(cancelFlag)) return out;

        out.aiAttempted = true;
        out.usedVision = true;

        auto onVisionPartial = [&](AiExplainResult partial) {
            if (isCancelled(cancelFlag) || !(hooks && hooks->onPartialAi)) return;
            std::string cleanW = sanitizeAiWord(partial.word);
            if (cleanW.empty()) return;
            if (countScriptsUtf8(cleanW).cjk > 0 && cjkMatch.valid && cjkMatch.isStrong &&
                cleanW.find(cjkMatch.topCharUtf8) == std::string::npos) return;
            partial.word = cleanW;
            DictEntry partialDict = lookupOrPh(cleanW);
            stripMismatchedChineseDictForContext(partialDict, partial.sentence.text, partial.phonetic, partial.sourceLang);
            applyAiDictionaryGaps(partialDict, partial, cfg.targetLanguage, dictLookupFn);
            hooks->onPartialAi(std::move(partial), &partialDict, /*headwordReplaced=*/true);
        };

        AiExplainResult aiRes = AiClient::explainAndTranslate(
            cfg, hit, jpeg, cancelFlag, &img.context, nullptr, /*deferAlignments=*/isCloud,
            (isCloud && hooks && hooks->onPartialAi) ? onVisionPartial : std::function<void(AiExplainResult)>{});
        if (isCancelled(cancelFlag)) return out;
        refineVlmLookAlikeWithGlyphMatcher(env.cjkGlyphMatcher, dictLookupFn, cfg, img, hit, cjkMatch,
                                           cancelFlag, aiRes);
        if (isCancelled(cancelFlag)) return out;

        std::string cleanWord = sanitizeAiWord(aiRes.word);
        if (aiRes.ok && !cleanWord.empty()) {
            aiRes.word = cleanWord;
            out.hasCorrectedDict = true;
            out.headwordReplaced = true;
            TypoResolutionResult typoRes = resolveSpellingTypoCorrection(
                "", nullptr, aiRes, cfg.targetLanguage, dictLookupFn, false);
            if (typoRes.applied) {
                cleanWord = typoRes.correctedWord;
                out.typoApplied = true;
                out.typoOriginal = typoRes.originalTypo;
                out.finalDict = std::move(typoRes.correctedDict);
                logInfo("AI vision spelling typo fix '" + typoRes.originalTypo + "' -> '" + cleanWord + "'");
            } else {
                out.finalDict = lookupOrPh(cleanWord);
                stripMismatchedChineseDictForContext(out.finalDict, aiRes.sentence.text, aiRes.phonetic, aiRes.sourceLang);
                applyAiDictionaryGaps(out.finalDict, aiRes, cfg.targetLanguage, dictLookupFn);
            }

            const std::string& locateWord = !aiRes.typoOf.empty() ? aiRes.typoOf : cleanWord;
            const bool locateWordHasCjk = countScriptsUtf8(locateWord).cjk > 0;
            WordLocateHint locHint;
            if (locateWordHasCjk && cjkMatch.valid && !cjkMatch.glyphScreenRect.empty()) {
                locHint.knownCharRect = cjkMatch.glyphScreenRect;
                if (cjkMatch.isStrong && locateWord.find(cjkMatch.topCharUtf8) != std::string::npos) {
                    locHint.anchoredSubChar = cjkMatch.topCharUtf8;
                    locHint.knownText = cjkMatch.topCharUtf8;
                }
            }
            attachSentenceContextToLocateHint(aiRes.sentence, locateWord, locHint);
            locHint.allowSyntheticFallback = true;
            out.refinedWordRect = locateWordRectAtCursor(img, locateWord, locHint);

            if (hooks && hooks->onStage1Ready) {
                hooks->onStage1Ready(aiRes, &out.finalDict, /*headwordReplaced=*/true, out.refinedWordRect);
            }
            runPhase2AlignIfNeeded(cfg, /*runPhase2Align=*/true, cancelFlag, hooks, aiRes);
        }
        out.ai = std::move(aiRes);
        return out;
    }

    // =========================================================================
    // Branch 2: Local OCR / DirectText hit -> Offline dict -> Smart Cloud or Unified AI -> Phase-2 Align
    // =========================================================================
    DictEntry initialDict = lookupOrPh(hit.word);
    stripMismatchedChineseDictForContext(initialDict, !hit.paragraphContext.empty() ? hit.paragraphContext : hit.sentence);
    if (!fromDirectHit && !hit.fromDirectText && img.valid() && !hit.wordRect.empty()) {
        hit.wordRect = refineOcrWordRectToInk(img, hit);
    }
    out.hit = hit;
    out.initialDict = initialDict;
    out.finalDict = initialDict;

    if (hooks && hooks->onOfflineReady) {
        hooks->onOfflineReady(initialDict, hit, /*isVisionFallbackPending=*/false);
    }
    if (!aiEnabled || isCancelled(cancelFlag)) return out;

    const bool needVisionCheck = !fromDirectHit && img.valid() &&
        shouldAttachVisionForCloudLookup(hit, initialDict.found, img.context);
    const bool attachVision = needVisionCheck && probeHoverVisionCapability(cfg, aiEnabled, cancelFlag);
    if (isCancelled(cancelFlag)) return out;

    std::vector<uint8_t> jpeg;
    CjkGlyphMatch cjkMatch;
    bool usedVision = attachVision;
    auto encodeHoverVisionJpeg = [&]() -> std::vector<uint8_t> {
        if (!img.valid()) return {};
        if (!cjkMatch.valid) {
            attachCjkPixelGlyphHint(env.cjkGlyphMatcher, dictLookupFn, cfg, img, hit, cjkMatch);
            out.hit = hit;
            if (isCancelled(cancelFlag)) return {};
        }
        const VlmCropMode cropMode = hit.hasSentenceContext ? VlmCropMode::ProseParagraph : VlmCropMode::VisualScene;
        const RectI* focusRect = (cropMode == VlmCropMode::ProseParagraph && !hit.paragraphRect.empty())
            ? &hit.paragraphRect : nullptr;
        const int cropMaxW = 960;
        const int cropMaxH = isCloud ? 600 : 580;
        const int cropJpegQ = 85;
        const int glyphH = !hit.wordRect.empty() ? hit.wordRect.height()
                                                 : (cjkMatch.valid ? cjkMatch.glyphScreenRect.height() : 0);
        std::vector<uint8_t> outJpeg;
        IScreenCapture::encodeRoiWithCursorMarkerJpeg(img, outJpeg, cropMaxW, cropJpegQ, focusRect, cropMode, cropMaxH, glyphH);
        return outJpeg;
    };
    if (attachVision) {
        jpeg = encodeHoverVisionJpeg();
        if (isCancelled(cancelFlag)) return out;
    }

    if (hooks && hooks->onBeforeAi) {
        std::string abortErr;
        if (!hooks->onBeforeAi(abortErr)) {
            out.aiAborted = true;
            out.aiAbortError = std::move(abortErr);
            return out;
        }
    }
    if (isCancelled(cancelFlag)) return out;

    out.aiAttempted = true;
    AiExplainResult aiRes;
    bool runPhase2Align = true;

    if (isCloud && shouldUseSmartCloudHoverPipeline(cfg, hit, &initialDict, !jpeg.empty())) {
        auto onPartial = [&](AiExplainResult partialRes) {
            if (isCancelled(cancelFlag) || !(hooks && hooks->onPartialAi)) return;
            hooks->onPartialAi(std::move(partialRes), nullptr, /*headwordReplaced=*/false);
        };
        SmartPipelineOps smartOps;
        smartOps.encodeFallbackVisionJpeg = [&]() -> std::vector<uint8_t> {
            if (fromDirectHit || !img.valid() || isCancelled(cancelFlag)) return {};
            if (!probeHoverVisionCapability(cfg, aiEnabled, cancelFlag)) return {};
            std::vector<uint8_t> fbJpeg = encodeHoverVisionJpeg();
            if (!fbJpeg.empty()) usedVision = true;
            return fbJpeg;
        };
        SmartHoverOutcome smart = runSmartCloudHoverPipeline(
            cfg, hit, jpeg, &img.context, &initialDict, cancelFlag,
            (hooks && hooks->onPartialAi) ? onPartial : std::function<void(AiExplainResult)>{},
            &smartOps);
        out.usedSmartPipeline = smart.usedFastPipeline;
        aiRes = std::move(smart.result);
        runPhase2Align = smart.needsPhase2Align;
    } else {
        auto onHoverPartial = [&](AiExplainResult partialRes) {
            if (isCancelled(cancelFlag) || !(hooks && hooks->onPartialAi)) return;
            DictEntry partialDict;
            bool hasPartialDict = false;
            if (!partialRes.phonetic.empty() || !partialRes.dictDef.empty()) {
                partialDict = initialDict;
                const bool stripped = stripMismatchedChineseDictForContext(
                    partialDict, partialRes.sentence.text, partialRes.phonetic, partialRes.sourceLang);
                if (applyAiDictionaryGaps(partialDict, partialRes, cfg.targetLanguage, dictLookupFn) || stripped) {
                    hasPartialDict = true;
                }
            }
            hooks->onPartialAi(std::move(partialRes), hasPartialDict ? &partialDict : nullptr,
                               /*headwordReplaced=*/false);
        };
        aiRes = AiClient::explainAndTranslate(
            cfg, hit, jpeg, cancelFlag, &img.context, &initialDict, /*deferAlignments=*/isCloud,
            (isCloud && hooks && hooks->onPartialAi) ? onHoverPartial : std::function<void(AiExplainResult)>{});
        runPhase2Align = !aiRes.hasLlmAlignments;
    }

    out.usedVision = usedVision;
    if (isCancelled(cancelFlag)) return out;
    if (usedVision && img.valid()) {
        refineVlmLookAlikeWithGlyphMatcher(env.cjkGlyphMatcher, dictLookupFn, cfg, img, hit, cjkMatch,
                                           cancelFlag, aiRes);
        if (isCancelled(cancelFlag)) return out;
    }
    if (!aiRes.ok) {
        out.ai = std::move(aiRes);
        return out;
    }

    auto tryRefineHighlightRect = [&](const std::string& screenWord) {
        if (screenWord.empty() ||
            !shouldRefineHighlightRectForCorrection(hit.word, screenWord, hit.wordRect, hit.isProvisionalCjkChar)) {
            return;
        }
        RectI refinedRect = hit.fromDirectText
            ? resolveDirectTextWordRect(hit.lineWords, screenWord, img.cursorX)
            : RectI{};
        if (refinedRect.empty() && img.valid()) {
            WordLocateHint locHint;
            if (!hit.wordRect.empty()) {
                locHint.knownCharRect = hit.wordRect;
                locHint.knownText = (hit.ocrContradictedByGlyphMatch && cjkMatch.valid && cjkMatch.isStrong)
                    ? cjkMatch.topCharUtf8 : hit.word;
            } else if (cjkMatch.valid && !cjkMatch.glyphScreenRect.empty()) {
                locHint.knownCharRect = cjkMatch.glyphScreenRect;
                if (cjkMatch.isStrong) locHint.knownText = cjkMatch.topCharUtf8;
            }
            if (!locHint.knownText.empty() && countUtf8Codepoints(locHint.knownText) == 1) {
                locHint.anchoredSubChar = locHint.knownText;
            } else if (cjkMatch.valid && cjkMatch.isStrong) {
                locHint.anchoredSubChar = cjkMatch.topCharUtf8;
            }
            locHint.lineWords = hit.lineWords;
            attachSentenceContextToLocateHint(aiRes.sentence, screenWord, locHint);
            locHint.allowSyntheticFallback = hit.wordRect.empty();
            refinedRect = locateWordRectAtCursor(img, screenWord, locHint);
        }
        if (!refinedRect.empty() &&
            (hit.wordRect.empty() || std::abs(refinedRect.left - hit.wordRect.left) >= 3 ||
             std::abs(refinedRect.right - hit.wordRect.right) >= 3 ||
             std::abs(refinedRect.top - hit.wordRect.top) >= 3 ||
             std::abs(refinedRect.bottom - hit.wordRect.bottom) >= 3)) {
            out.refinedWordRect = refinedRect;
        }
    };

    TypoResolutionResult typoRes = resolveSpellingTypoCorrection(
        hit.word, &initialDict, aiRes, cfg.targetLanguage, dictLookupFn, false);
    if (typoRes.applied) {
        logInfo("AI spelling typo fix '" + typoRes.originalTypo + "' -> '" + typoRes.correctedWord + "'" +
                (typoRes.correctedDict.found ? " (dict hit)" : ""));
        out.typoApplied = true;
        out.typoOriginal = typoRes.originalTypo;
        out.hasCorrectedDict = true;
        out.headwordReplaced = true;
        out.finalDict = std::move(typoRes.correctedDict);
        tryRefineHighlightRect(typoRes.originalTypo);
    } else if (!typoRes.rejectedForInput &&
               shouldReplaceOcrWordWithAiWord(hit.word, initialDict, aiRes.word, aiRes.sentence.text, hit.fromDirectText)) {
        std::string corrected = sanitizeAiWord(aiRes.word);
        aiRes.word = corrected;
        DictEntry correctedEntry = lookupOrPh(corrected);
        stripMismatchedChineseDictForContext(correctedEntry, aiRes.sentence.text, aiRes.phonetic, aiRes.sourceLang);
        bool gapsFilled = applyAiDictionaryGaps(correctedEntry, aiRes, cfg.targetLanguage, dictLookupFn);
        logInfo("AI corrected word '" + hit.word + "' -> '" + corrected + "'" +
                (correctedEntry.found ? " (dict hit" +
                    (!correctedEntry.lemma.empty() ? (", lemma=" + correctedEntry.lemma) : "") + ")"
                    : " (no dict entry)") +
                (gapsFilled ? " + filled dict gaps" : ""));
        out.hasCorrectedDict = true;
        out.headwordReplaced = true;
        out.finalDict = std::move(correctedEntry);
        tryRefineHighlightRect(corrected);
    } else {
        const bool trMode = hasTurkishSpecificChars(hit.word) || hasTurkishSpecificChars(aiRes.word);
        const std::string lowHit = toLowerUtf8(hit.word, trMode);
        const std::string lowAi = toLowerUtf8(aiRes.word, trMode);
        const bool aiWordMatchesHit = aiRes.word.empty() || (lowAi == lowHit);
        if (!aiWordMatchesHit) {
            const bool sameWordFamily =
                (!initialDict.lemma.empty() && toLowerUtf8(initialDict.lemma, trMode) == lowAi) ||
                lowAi.find(lowHit) != std::string::npos || lowHit.find(lowAi) != std::string::npos;
            aiRes.word = hit.word;
            aiRes.phonetic.clear();
            aiRes.dictDef.clear();
            if (!sameWordFamily) {
                aiRes.contextMeaning.clear();
                aiRes.translation.highlights.clear();
                aiRes.alignments.clear();
                aiRes.hasLlmAlignments = false;
                runPhase2Align = true;
            }
            if (!aiRes.sentence.text.empty()) {
                auto reHl = highlightWordInSentence(aiRes.sentence.text, hit.word);
                if (!reHl.highlights.empty()) aiRes.sentence = std::move(reHl);
            }
        } else {
            const bool strippedZhMismatch =
                stripMismatchedChineseDictForContext(initialDict, aiRes.sentence.text, aiRes.phonetic, aiRes.sourceLang);
            const bool filledGaps =
                applyAiDictionaryGaps(initialDict, aiRes, cfg.targetLanguage, dictLookupFn);
            if (strippedZhMismatch || filledGaps) {
                logInfo("AI filled dictionary gap(s) for '" + hit.word + "'" +
                        (strippedZhMismatch ? " [replaced mismatched ZH dict]" : "") +
                        (initialDict.aiFilledPhonetic ? (" phonetic='" + initialDict.phonetic + "'") : "") +
                        (initialDict.aiFilledSenses ? " +senses" : ""));
                out.hasCorrectedDict = true;
                out.headwordReplaced = false;
                out.finalDict = initialDict;
            }
        }
    }

    if (hooks && hooks->onStage1Ready) {
        hooks->onStage1Ready(aiRes, out.hasCorrectedDict ? &out.finalDict : nullptr,
                             out.headwordReplaced, out.refinedWordRect);
    }
    runPhase2AlignIfNeeded(cfg, runPhase2Align, cancelFlag, hooks, aiRes);
    out.ai = std::move(aiRes);
    return out;
}

} // namespace hoverdict
