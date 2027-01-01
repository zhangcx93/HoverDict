#include "app/hover_lookup_pipeline.h"
#include "ai/ai_client.h"
#include "ai/ai_pipeline.h"
#include "capture/screen_capture.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/ocr_box_align.h"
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

RectI tightenStandaloneBoxToInk(const CapturedImage& img, const RectI& box) {
    if (!img.valid() || box.empty()) return box;
    OcrHit tmp;
    tmp.found = true;
    tmp.word = "x";
    tmp.rawToken = "x";
    tmp.wordRect = box;
    return refineOcrWordRectToInk(img, tmp);
}

bool rectListsDiffer(const std::vector<RectI>& a, const std::vector<RectI>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::abs(a[i].left - b[i].left) >= 3 || std::abs(a[i].right - b[i].right) >= 3 ||
            std::abs(a[i].top - b[i].top) >= 3 || std::abs(a[i].bottom - b[i].bottom) >= 3) {
            return true;
        }
    }
    return false;
}

// Language-agnostic cross-line word resolver (handles hyphenated scripts, unspaced CJK/JP/KR
// compounds wrapped across lines, and 1x OCR merged boxes like "ofbranch-" + "specific").
// When a matched half came from a merged box or drifted DirectText, refines it via 2x OCR strip.
bool resolveCrossLineWordRects(const OcrHit& hit,
                               const std::string& screenWord,
                               const CapturedImage& img,
                               IOcrEngine* ocrEngine,
                               const OcrPickupOptions& ocrOpts,
                               RectI& outPrimary,
                               std::vector<RectI>& outExtra) {
    const std::string wantKey = foldOcrAlignKey(screenWord);
    if (wantKey.size() < 2 || hit.lineWords.empty()) return false;

    auto alignHalfWith2x = [&](const std::vector<OcrWordBox>& fallbackWords,
                               const RectI& hintR,
                               const std::string& halfTok,
                               bool exactCur,
                               bool forceOcr2x) -> RectI {
        const int ax = exactCur ? img.cursorX : (hintR.left + hintR.right) / 2;
        const int ay = exactCur ? img.cursorY : (hintR.top + hintR.bottom) / 2;
        if (forceOcr2x && ocrEngine && img.valid() && !hintR.empty()) {
            const RectI stripPx = computeSingleLineOcrStripPx(img, hintR, ax, ay);
            const auto sharp = ocrEngine->recognizeLinesInRegion(
                img, stripPx, /*upscale2x=*/true, prioritizeOcrOptionsForTextScript(ocrOpts, halfTok));
            const RectI aligned = alignWordToOcrLines(img, sharp, halfTok, ax, ay, hintR, exactCur);
            if (!aligned.empty()) return aligned;
        }
        OcrLineBox synthetic;
        synthetic.words = fallbackWords;
        for (const auto& wb : fallbackWords) {
            if (wb.screenRect.empty()) continue;
            if (synthetic.screenRect.empty()) synthetic.screenRect = wb.screenRect;
            else {
                synthetic.screenRect.left   = std::min(synthetic.screenRect.left,   wb.screenRect.left);
                synthetic.screenRect.top    = std::min(synthetic.screenRect.top,    wb.screenRect.top);
                synthetic.screenRect.right  = std::max(synthetic.screenRect.right,  wb.screenRect.right);
                synthetic.screenRect.bottom = std::max(synthetic.screenRect.bottom, wb.screenRect.bottom);
            }
        }
        const RectI aligned = alignWordToOcrLines(img, { synthetic }, halfTok, ax, ay, hintR, exactCur);
        return !aligned.empty() ? aligned : tightenStandaloneBoxToInk(img, hintR);
    };

    auto matchAcrossPair = [&](const std::vector<OcrWordBox>& leftWs,
                               const std::vector<OcrWordBox>& rightWs,
                               bool leftIsHoveredLine,
                               RectI& outL,
                               RectI& outR) -> bool {
        if (leftWs.empty() || rightWs.empty()) return false;

        // Build candidate tail spans from `leftWs` (1..4 boxes, folding standalone trailing hyphen)
        struct SpanCand { std::string key, raw; RectI rect; };
        std::vector<SpanCand> tails;
        {
            int endIdx = static_cast<int>(leftWs.size()) - 1;
            std::string trailHyphen;
            RectI trailHyphenR{};
            if (endIdx > 0 && foldOcrAlignKey(leftWs[static_cast<size_t>(endIdx)].text).empty() &&
                (leftWs[static_cast<size_t>(endIdx)].text == "-" ||
                 leftWs[static_cast<size_t>(endIdx)].text == "\xE2\x80\x90" ||
                 leftWs[static_cast<size_t>(endIdx)].text == "\xE2\x80\x91" ||
                 leftWs[static_cast<size_t>(endIdx)].text == "\xC2\xAD")) {
                trailHyphen = leftWs[static_cast<size_t>(endIdx)].text;
                trailHyphenR = leftWs[static_cast<size_t>(endIdx)].screenRect;
                --endIdx;
            }
            std::string accKey, accRaw;
            RectI u = trailHyphenR;
            for (int i = endIdx; i >= std::max(0, endIdx - 3); --i) {
                const auto& wb = leftWs[static_cast<size_t>(i)];
                if (wb.screenRect.empty()) break;
                const std::string k = foldOcrAlignKey(wb.text);
                if (k.empty()) break;
                accKey = k + accKey;
                accRaw = wb.text + accRaw;
                u = u.empty() ? wb.screenRect : RectI{
                    std::min(u.left, wb.screenRect.left), std::min(u.top, wb.screenRect.top),
                    std::max(u.right, wb.screenRect.right), std::max(u.bottom, wb.screenRect.bottom)
                };
                tails.push_back({ accKey, accRaw + trailHyphen, u });
            }
        }

        // Build candidate head spans from `rightWs` (skipping leading pure-digit margin line numbers)
        std::vector<SpanCand> heads;
        {
            size_t startIdx = 0;
            while (startIdx < rightWs.size()) {
                const std::string k = foldOcrAlignKey(rightWs[startIdx].text);
                bool hasLetter = false;
                for (size_t p = 0; p < k.size(); ) {
                    if (isUnicodeLetterCp(decodeUtf8Codepoint(k, p))) { hasLetter = true; break; }
                }
                if (!rightWs[startIdx].screenRect.empty() && hasLetter) break;
                ++startIdx;
            }
            std::string accKey, accRaw;
            RectI u{};
            for (size_t i = startIdx; i < std::min(rightWs.size(), startIdx + 4); ++i) {
                const auto& wb = rightWs[i];
                if (wb.screenRect.empty()) break;
                const std::string k = foldOcrAlignKey(wb.text);
                if (k.empty()) break;
                accKey += k;
                accRaw += wb.text;
                u = u.empty() ? wb.screenRect : RectI{
                    std::min(u.left, wb.screenRect.left), std::min(u.top, wb.screenRect.top),
                    std::max(u.right, wb.screenRect.right), std::max(u.bottom, wb.screenRect.bottom)
                };
                heads.push_back({ accKey, accRaw, u });
            }
        }
        if (tails.empty() || heads.empty()) return false;

        auto nearCursorOrHit = [&](const RectI& r) -> bool {
            const int h = std::max(12, r.height());
            if (r.contains(img.cursorX, img.cursorY, std::max(28, h * 2), std::max(16, h))) return true;
            if (!hit.wordRect.empty() &&
                r.right >= hit.wordRect.left - h && r.left <= hit.wordRect.right + h &&
                r.bottom >= hit.wordRect.top - h && r.top <= hit.wordRect.bottom + h) {
                return true;
            }
            return false;
        };
        if (!nearCursorOrHit(leftIsHoveredLine ? tails.front().rect : heads.front().rect)) return false;

        // 1) Exact cross-line span join (e.g. "branch-" + "specific", or CJK "神经" + "网络")
        for (const auto& t : tails) {
            for (const auto& h : heads) {
                if (t.key + h.key == wantKey) {
                    const bool lTrailingHy = !t.raw.empty() && (t.raw.back() == '-' || t.raw.back() == '\xAD');
                    const std::string lTok = lTrailingHy ? (t.key + "-") : t.key;
                    outL = hit.fromDirectText
                        ? alignHalfWith2x(leftWs, t.rect, lTok, leftIsHoveredLine, true)
                        : tightenStandaloneBoxToInk(img, t.rect);
                    outR = hit.fromDirectText
                        ? alignHalfWith2x(rightWs, h.rect, h.key, !leftIsHoveredLine, true)
                        : tightenStandaloneBoxToInk(img, h.rect);
                    return !outL.empty() && !outR.empty();
                }
            }
        }

        // 2) Merged-box cross-line join (e.g. 1x OCR merged "ofbranch-" + "specific" -> "branch-specific")
        const auto& t0 = tails.front();
        const auto& h0 = heads.front();
        if (wantKey.size() > h0.key.size() + 1 &&
            wantKey.compare(wantKey.size() - h0.key.size(), h0.key.size(), h0.key) == 0) {
            const std::string lWant = wantKey.substr(0, wantKey.size() - h0.key.size());
            if (t0.key.size() > lWant.size() &&
                t0.key.compare(t0.key.size() - lWant.size(), lWant.size(), lWant) == 0) {
                const bool lTrailingHy = !t0.raw.empty() && (t0.raw.back() == '-' || t0.raw.back() == '\xAD');
                const std::string lTok = lTrailingHy ? (lWant + "-") : lWant;
                outL = alignHalfWith2x(leftWs, t0.rect, lTok, leftIsHoveredLine, true);
                outR = alignHalfWith2x(rightWs, h0.rect, h0.key, !leftIsHoveredLine, hit.fromDirectText);
                return !outL.empty() && !outR.empty();
            }
        }
        if (wantKey.size() > t0.key.size() + 1 &&
            wantKey.compare(0, t0.key.size(), t0.key) == 0) {
            const std::string rWant = wantKey.substr(t0.key.size());
            if (h0.key.size() > rWant.size() &&
                h0.key.compare(0, rWant.size(), rWant) == 0) {
                const bool lTrailingHy = !t0.raw.empty() && (t0.raw.back() == '-' || t0.raw.back() == '\xAD');
                const std::string lTok = lTrailingHy ? (t0.key + "-") : t0.key;
                outL = alignHalfWith2x(leftWs, t0.rect, lTok, leftIsHoveredLine, hit.fromDirectText);
                outR = alignHalfWith2x(rightWs, h0.rect, rWant, !leftIsHoveredLine, true);
                return !outL.empty() && !outR.empty();
            }
        }
        return false;
    };

    if (!hit.nextLineWords.empty()) {
        RectI outL{}, outR{};
        if (matchAcrossPair(hit.lineWords, hit.nextLineWords, /*leftIsHoveredLine=*/true, outL, outR)) {
            outPrimary = outL;
            outExtra = { outR };
            return true;
        }
    }
    if (!hit.prevLineWords.empty()) {
        RectI outL{}, outR{};
        if (matchAcrossPair(hit.prevLineWords, hit.lineWords, /*leftIsHoveredLine=*/false, outL, outR)) {
            outPrimary = outR;
            outExtra = { outL };
            return true;
        }
    }
    return false;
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
            out.hasRefinedHighlight = !out.refinedWordRect.empty();

            if (hooks && hooks->onStage1Ready) {
                hooks->onStage1Ready(aiRes, &out.finalDict, /*headwordReplaced=*/true,
                                     out.refinedWordRect, out.refinedExtraWordRects);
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
        for (auto& er : hit.extraWordRects) {
            if (!er.empty()) er = tightenStandaloneBoxToInk(img, er);
        }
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
            !shouldRefineHighlightRectForCorrection(hit.word, screenWord, hit.wordRect,
                                                    hit.isProvisionalCjkChar, !hit.extraWordRects.empty())) {
            return;
        }
        OcrPickupOptions alignOpts;
        alignOpts.sourceLanguages = cfg.sourceLanguages;
        alignOpts.cancelFlag = cancelFlag;

        RectI refinedRect{};
        std::vector<RectI> refinedExtra;
        bool matchedCrossLine = resolveCrossLineWordRects(
            hit, screenWord, img, env.ocrEngine, alignOpts, refinedRect, refinedExtra);
        if (!matchedCrossLine && !hit.fromDirectText && !hit.lineWords.empty() && img.valid()) {
            OcrLineBox curLine;
            curLine.words = hit.lineWords;
            for (const auto& wb : hit.lineWords) {
                if (wb.screenRect.empty()) continue;
                if (curLine.screenRect.empty()) curLine.screenRect = wb.screenRect;
                else {
                    curLine.screenRect.left   = std::min(curLine.screenRect.left,   wb.screenRect.left);
                    curLine.screenRect.top    = std::min(curLine.screenRect.top,    wb.screenRect.top);
                    curLine.screenRect.right  = std::max(curLine.screenRect.right,  wb.screenRect.right);
                    curLine.screenRect.bottom = std::max(curLine.screenRect.bottom, wb.screenRect.bottom);
                }
            }
            refinedRect = alignWordToOcrLines(img, { curLine }, screenWord,
                                              img.cursorX, img.cursorY, hit.wordRect, true);
        }
        if (refinedRect.empty() && env.ocrEngine && img.valid()) {
            const RectI stripPx = computeSingleLineOcrStripPx(img, hit.wordRect, img.cursorX, img.cursorY);
            const auto sharpLines = env.ocrEngine->recognizeLinesInRegion(
                img, stripPx, /*upscale2x=*/true, prioritizeOcrOptionsForTextScript(alignOpts, screenWord));
            refinedRect = alignWordToOcrLines(img, sharpLines, screenWord,
                                              img.cursorX, img.cursorY, hit.wordRect, true);
        }
        if (refinedRect.empty() && !matchedCrossLine && hit.fromDirectText) {
            refinedRect = resolveDirectTextWordRect(hit.lineWords, screenWord, img.cursorX);
            if (!refinedRect.empty() && img.valid()) {
                refinedRect = tightenStandaloneBoxToInk(img, refinedRect);
            }
        }
        if (refinedRect.empty() && img.valid()) {
            WordLocateHint locHint;
            const std::string knownText = (hit.ocrContradictedByGlyphMatch && cjkMatch.valid && cjkMatch.isStrong)
                ? cjkMatch.topCharUtf8
                : (!hit.hoveredWordPart.empty() ? hit.hoveredWordPart : hit.word);
            if (!hit.wordRect.empty()) {
                const std::string kSc = foldOcrAlignKey(screenWord);
                const std::string kAnc = foldOcrAlignKey(knownText);
                const bool anchorCompatible = !kSc.empty() && !kAnc.empty() &&
                    (kSc == kAnc || kSc.find(kAnc) != std::string::npos || kAnc.find(kSc) != std::string::npos);
                if (hit.wordRect.contains(img.cursorX, img.cursorY, 8, 8) || anchorCompatible) {
                    locHint.knownCharRect = hit.wordRect;
                    locHint.knownText = knownText;
                }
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
        const bool primaryChanged = !refinedRect.empty() &&
            (hit.wordRect.empty() || std::abs(refinedRect.left - hit.wordRect.left) >= 3 ||
             std::abs(refinedRect.right - hit.wordRect.right) >= 3 ||
             std::abs(refinedRect.top - hit.wordRect.top) >= 3 ||
             std::abs(refinedRect.bottom - hit.wordRect.bottom) >= 3);
        const bool extraChanged = !refinedRect.empty() && rectListsDiffer(refinedExtra, hit.extraWordRects);
        if (primaryChanged || extraChanged) {
            out.hasRefinedHighlight = true;
            out.refinedWordRect = refinedRect;
            out.refinedExtraWordRects = std::move(refinedExtra);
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
                             out.headwordReplaced, out.refinedWordRect, out.refinedExtraWordRects);
    }
    runPhase2AlignIfNeeded(cfg, runPhase2Align, cancelFlag, hooks, aiRes);
    out.ai = std::move(aiRes);
    return out;
}

} // namespace hoverdict
