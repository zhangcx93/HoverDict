#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/ai_client.h"
#include "ai/ai_decision.h"
#include "ai/ai_internal.h"
#include "ai/ai_pipeline.h"
#include "common/json_lite.h"
#include "dict/phonetic_utils.h"
#include "platform/platform.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::ai_detail;
using namespace hoverdict::test_mock;

namespace {

DictEntry makePolysemousDictEntry(const std::string& word) {
    DictEntry d;
    d.found = true;
    d.headword = word;
    d.queriedWord = word;
    d.phonetic = "ple\xC9\xAA";
    d.senses.push_back({ "v.", "玩耍；开始游戏；播放（音乐/视频）", "engage in activity; launch game; reproduce media" });
    d.senses.push_back({ "n.", "戏剧；比赛；发挥空间", "dramatic work; match; freedom of movement" });
    return d;
}

AppConfig makeSmartGeminiConfig() {
    AppConfig cfg;
    cfg.targetLanguage = "Simplified Chinese";
    cfg.ai.enabled = true;
    cfg.ai.provider = "cloud_api";
    cfg.ai.mode = "openai_api";
    cfg.ai.cloudEndpoint = "https://generativelanguage.googleapis.com/v1beta";
    cfg.ai.cloudModel = "gemini-3.5-flash-lite";
    cfg.ai.cloudApiKey = "test-key";
    cfg.ai.cloudVisionEnabled = true;
    cfg.ai.cloudFastPipeline = true;
    cfg.ai.cloudTranslateModel = "gemini-3.6-flash";
    cfg.ai.cloudDecisionModel = "gemini-decision-2";
    return cfg;
}

OcrHit makeCjkHit(const std::string& w, const std::string& sent, bool direct = false) {
    OcrHit h;
    h.found = true;
    h.fromDirectText = direct;
    h.word = w;
    h.rawToken = w;
    h.hasSentenceContext = true;
    h.sentence = sent;
    return h;
}

} // namespace

void testSmartCloudRoutingAndDecisions() {
    // 1. Gemini Decisions API target & URL builder
    EXPECT_TRUE(isGeminiDecisionsTarget("https://generativelanguage.googleapis.com/v1beta", "gemini-decision-2"));
    EXPECT_FALSE(isGeminiDecisionsTarget("https://generativelanguage.googleapis.com/v1beta", "gemini-3.5-flash-lite"));
    EXPECT_FALSE(isGeminiDecisionsTarget("https://api.openai.com/v1/chat/completions", "gemini-decision-2"));
    EXPECT_EQ(buildGeminiDecisionsUrl("https://generativelanguage.googleapis.com/v1beta/models/foo:generateContent"),
              std::string("https://generativelanguage.googleapis.com/v1beta/decisions"));

    // 2. Sense extraction, target-lang isolation, pure inflection stub detection & POS display formatting
    const DictEntry playDict = makePolysemousDictEntry("Play");
    const auto playSenses = extractSenseCandidatesFromDict(playDict, "Simplified Chinese", 10);
    EXPECT_TRUE(playSenses.size() >= 4);
    EXPECT_EQ(playSenses[0].id, std::string("s0"));
    EXPECT_EQ(formatChosenSenseMeaning(SenseCandidate{ "s0", "a.", "破碎的" }), std::string("adj. 破碎的"));

    DictEntry scrDict;
    scrDict.found = true;
    scrDict.headword = "screenshots";
    scrDict.phonetic = "'skri\xCB\x90n\xCA\x83\xC9\x92ts";
    scrDict.senses.push_back({ "n.", "屏幕截图", "plural of screenshot" });
    scrDict.enSenses.push_back({ "n.", "", "plural of screenshot" });
    const auto zhSenses = extractSenseCandidatesFromDict(scrDict, "Simplified Chinese", 8);
    EXPECT_EQ(zhSenses.size(), static_cast<size_t>(1));
    EXPECT_EQ(zhSenses[0].gloss, std::string("屏幕截图"));

    DictEntry zhStub; zhStub.found = true; zhStub.headword = "screenshots";
    zhStub.senses.push_back({ "n.", "screenshot的复数", "" });
    DictEntry enStub; enStub.found = true; enStub.headword = "screenshots";
    enStub.senses.push_back({ "n.", "", "plural of screenshot" });
    DictEntry richEntry; richEntry.found = true; richEntry.headword = "screenshots";
    richEntry.senses.push_back({ "n.", "屏幕截图(screenshot的名词复数)", "" });
    EXPECT_TRUE(isPureInflectionStubEntry(zhStub));
    EXPECT_TRUE(isPureInflectionStubEntry(enStub));
    EXPECT_FALSE(isPureInflectionStubEntry(richEntry));

    // 3. Decisions API payload builder & response parser
    HoverDecisionInput din;
    din.word = "Play";
    din.targetLanguage = "Simplified Chinese";
    din.senses = playSenses;
    const std::vector<uint8_t> fakeJpeg{ 0xFF, 0xD8, 0xFF, 0xE0 };
    din.jpegImage = &fakeJpeg;
    JsonValue pj;
    EXPECT_TRUE(JsonValue::parse(buildGeminiHoverDecisionPayloadJson("gemini-decision-2", din), pj));
    EXPECT_EQ(pj.get("model").asString(), std::string("gemini-decision-2"));
    EXPECT_TRUE(pj.get("input").isArray() && pj.get("input").asArray().size() == 2);
    EXPECT_TRUE(pj.get("questions").get("sense").isObject());
    EXPECT_TRUE(pj.get("questions").get("in_sentence").isObject());
    EXPECT_TRUE(pj.get("questions").get("ocr_matches_pixels").isObject());

    HoverDecisionResult dr;
    EXPECT_TRUE(parseGeminiHoverDecisionResponse(
        R"({"answers":{"sense":{"type":"choice","choice":"s1","confidence":0.96},"in_sentence":{"type":"noul","noul":0.03,"confidence":0.97},"ocr_matches_pixels":{"type":"noul","noul":0.99,"confidence":0.99}},"usage":{"total_input_tokens":1350,"total_output_tokens":0}})",
        playSenses.size(), dr));
    EXPECT_TRUE(dr.ok && dr.chosenSenseIndex == 1 && dr.senseConfidence > 0.95);
    EXPECT_TRUE(dr.hasInSentence && !dr.inSentence);
    EXPECT_TRUE(dr.hasOcrMatchesPixels && dr.ocrMatchesPixels);
    EXPECT_EQ(dr.inputTokens, 1350);
    HoverDecisionResult badDr;
    EXPECT_FALSE(parseGeminiHoverDecisionResponse("not-json", playSenses.size(), badDr));

    // 4. Unified shouldAttachVisionForCloudLookup <-> shouldUseSmartCloudHoverPipeline / shouldGateOutDecisionTrack table
    const AppConfig cfg = makeSmartGeminiConfig();
    AppConfig noFastCfg = cfg; noFastCfg.ai.cloudFastPipeline = false;
    DictEntry missDict; missDict.found = false;
    DictEntry missingPhon = scrDict; missingPhon.phonetic.clear();

    const ScreenContext winCtx{ "window", "HoverDict - CMakeLists.txt", "Antigravity IDE.exe", {} };
    const ScreenContext gameCtx{ "fullscreen", "Elden Ring", "eldenring.exe", {} };
    const ScreenContext deskCtx{ "desktop", "Windows Desktop", "explorer.exe", {} };

    OcrHit cleanHit;
    cleanHit.found = true;
    cleanHit.word = "screenshots";
    cleanHit.rawToken = "screenshots";
    cleanHit.hasSentenceContext = true;
    cleanHit.sentence = "Inspect the Settings screenshots carefully.";

    OcrHit uiBtn = cleanHit; uiBtn.hasSentenceContext = false; uiBtn.word = "Play"; uiBtn.sentence = "Play";
    OcrHit cjkProv = cleanHit; cjkProv.isProvisionalCjkChar = true;
    OcrHit ocrMiss; ocrMiss.found = false;
    OcrHit brokenSent = cleanHit; brokenSent.sentence = "Slightly relaxed lower line-height clustering ratio ( o.";
    OcrHit digitSlice1 = cleanHit; digitSlice1.word = "ene"; digitSlice1.rawToken = "3eneHcbKMii";
    digitSlice1.sentence = "Volodymyr Zelenskyy / BonoAhMVIP 3eneHcbKMii";
    OcrHit digitSlice2 = cleanHit; digitSlice2.word = "bar"; digitSlice2.rawToken = "3barFooBaz";
    digitSlice2.sentence = "Some clean English words here 3barFooBaz.";

    OcrHit uninstGrounded = cleanHit;
    uninstGrounded.hasUninstalledRequestedScript = true;
    uninstGrounded.lineWords = { { "The", {} }, { "scroll", {} }, { "bar", {} }, { "jumps", {} }, { "unexpectedly.", {} } };
    OcrHit uninstUngrounded = cleanHit;
    uninstUngrounded.hasUninstalledRequestedScript = true;

    struct RouteRow {
        const OcrHit* hit;
        const DictEntry* dict;
        const ScreenContext* ctx;
        bool hasVisImg;
        bool wantAttachVis;
        bool wantSmartPipe;
    };
    const RouteRow kRoutes[] = {
        { &cleanHit,         &scrDict,     &winCtx,  false, false, true  },
        { &cleanHit,         &scrDict,     &winCtx,  true,  false, false },
        { &cleanHit,         &missDict,    &winCtx,  false, true,  false },
        { &cleanHit,         &missingPhon, &winCtx,  false, false, false },
        { &cleanHit,         &zhStub,      &winCtx,  false, false, false },
        { &cleanHit,         &enStub,      &winCtx,  false, false, false },
        { &uiBtn,            &scrDict,     &winCtx,  false, true,  false },
        { &cjkProv,          &scrDict,     &winCtx,  false, true,  false },
        { &ocrMiss,          &missDict,    &winCtx,  false, true,  false },
        { &cleanHit,         &scrDict,     &gameCtx, false, true,  true  },
        { &cleanHit,         &scrDict,     &deskCtx, false, true,  true  },
        { &brokenSent,       &scrDict,     &winCtx,  false, true,  false },
        { &digitSlice1,      &scrDict,     &winCtx,  false, true,  false },
        { &digitSlice2,      &scrDict,     &winCtx,  false, true,  false },
        { &uninstGrounded,   &scrDict,     &winCtx,  false, false, true  },
        { &uninstUngrounded, &scrDict,     &winCtx,  false, true,  false }
    };
    for (const auto& r : kRoutes) {
        EXPECT_EQ(shouldAttachVisionForCloudLookup(*r.hit, r.dict->found, *r.ctx), r.wantAttachVis);
        EXPECT_EQ(shouldUseSmartCloudHoverPipeline(cfg, *r.hit, r.dict, r.hasVisImg), r.wantSmartPipe);
        if (r.wantAttachVis) {
            EXPECT_FALSE(shouldUseSmartCloudHoverPipeline(cfg, *r.hit, r.dict, true));
        }
    }
    EXPECT_FALSE(shouldUseSmartCloudHoverPipeline(noFastCfg, cleanHit, &scrDict, false));

    // Kana-less zh-OCR Japanese vs DirectText / valid Simplified / Traditional / Japanese-with-Kana
    const std::string jpByZhExact = "ShOW translation @尚題a + b + c = 10 時abc 最大求乙机数学初級者匕中級者分乇";
    const std::string jpNoRad = "乙机数学初級者中級者分";
    const std::string jpShinjitai = "日本経済成長議論";
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(makeCjkHit("初級", jpByZhExact), true, winCtx));
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(makeCjkHit("初級", jpNoRad), true, winCtx));
    EXPECT_TRUE(shouldAttachVisionForCloudLookup(makeCjkHit("日本", jpShinjitai), true, winCtx));
    EXPECT_FALSE(shouldAttachVisionForCloudLookup(makeCjkHit("初級", jpNoRad, true), true, winCtx));
    EXPECT_FALSE(shouldAttachVisionForCloudLookup(makeCjkHit("神经网络", "深度学习中的神经网络建模大幅提升了翻译质量。"), true, winCtx));
    EXPECT_FALSE(shouldAttachVisionForCloudLookup(makeCjkHit("神經網路", "深度學習中的神經網路建模大幅提升了翻譯品質。"), true, winCtx));
    EXPECT_FALSE(shouldAttachVisionForCloudLookup(makeCjkHit("初級", "これが数学の初級者と中級者を分けそう"), true, winCtx));

    // Decision Track A smart-gating table
    OcrHit ambigUi = cleanHit; ambigUi.sentence = "Resilient Mode   Settings   Profiles";
    OcrHit shortFrag = cleanHit; shortFrag.sentence = "resilient despite the setback";
    OcrHit menuDot = cleanHit; menuDot.sentence = "File Edit View History Bookmarks.";
    OcrHit pipeSep = cleanHit; pipeSep.sentence = "She remained resilient | Settings | General.";
    EXPECT_TRUE(shouldGateOutDecisionTrack(cleanHit, "Simplified Chinese", false));
    EXPECT_TRUE(shouldGateOutDecisionTrack(cleanHit, "Spanish", false));
    EXPECT_FALSE(shouldGateOutDecisionTrack(cleanHit, "Simplified Chinese", true));
    EXPECT_FALSE(shouldGateOutDecisionTrack(ambigUi, "Simplified Chinese", false));
    EXPECT_FALSE(shouldGateOutDecisionTrack(shortFrag, "Simplified Chinese", false));
    EXPECT_FALSE(shouldGateOutDecisionTrack(menuDot, "Simplified Chinese", false));
    EXPECT_FALSE(shouldGateOutDecisionTrack(pipeSep, "Simplified Chinese", false));

    // 5. Structural deferAlignments=true schema invariant (HoverExplainFast omits alignments; HoverExplain includes it)
    ChatCallRequest sReq;
    sReq.endpoint = "https://generativelanguage.googleapis.com/v1beta";
    sReq.model = "gemini-2.5-flash";
    sReq.userText = "usr";
    sReq.schema = AiJsonSchemaKind::HoverExplainFast;
    const JsonValue pFast = buildGeminiNativePayload(sReq);
    const auto& fastProps = pFast.get("generationConfig").get("responseSchema").get("properties");
    EXPECT_FALSE(fastProps.has("alignments"));
    sReq.schema = AiJsonSchemaKind::HoverExplain;
    const JsonValue pFull = buildGeminiNativePayload(sReq);
    const auto& fullProps = pFull.get("generationConfig").get("responseSchema").get("properties");
    EXPECT_TRUE(fullProps.has("alignments"));
}

void testSmartCloudConcurrentPipelineInvariants() {
    const AppConfig cfg = makeSmartGeminiConfig();
    DictEntry dict = makePolysemousDictEntry("resilient");
    dict.senses = {
        { "adj.", "有弹性的；能复原的", "elastic" },
        { "adj.", "坚韧的；能承受挫折的", "tough, enduring" }
    };

    OcrHit sentHit;
    sentHit.found = true; sentHit.word = "resilient"; sentHit.hasSentenceContext = true;
    sentHit.sentence = "She remained resilient despite the setback.";
    OcrHit ambigUiHit = sentHit; ambigUiHit.sentence = "Resilient Mode   Settings   Profiles";
    OcrHit shortFragHit = sentHit; shortFragHit.sentence = "resilient despite the setback";

    // 4a) Unambiguous prose smart-gates Track A (0 Decision calls), passes paragraphContext, streams cleaned partials
    {
        OcrHit noisyFeedHit = sentHit;
        noisyFeedHit.sentence = "Translated from Russian Show original She remained resilient despite the setback.";
        noisyFeedHit.paragraphContext =
            "Alenky @AlenkyNew \xC2\xB7 17h\nTranslated from Russian Show original\n"
            "She remained resilient despite the setback.\nNext unrelated comment below.";

        std::atomic<int> decCalls{ 0 }, fallbackCalls{ 0 };
        std::string capturedMarkedBlock;
        std::vector<AiExplainResult> partials;
        RequestGate p1ConsumedGate, p2ConsumedGate;
        SmartPipelineOps ops;
        ops.runDecision = [&](auto&&...) { ++decCalls; return HoverDecisionResult{}; };
        ops.runLeanTranslateStream = [&](const auto&, const auto&, const auto&, const auto&, const auto&,
            const std::string& markedSrc, const auto*, int, const auto*, const LeanStreamProgressFn& onProg) {
            capturedMarkedBlock = markedSrc;
            if (onProg) {
                LeanStreamProgress p1; p1.contextMeaning = "坚韧的（抗挫）"; onProg(p1);
                p1ConsumedGate.enter();
                LeanStreamProgress p2 = p1; p2.hasInSentence = true; p2.inSentence = true;
                p2.cleanedSentence = parseHighlightMarkers("She remained [[resilient]] despite the setback.");
                p2.partialTranslation = parseHighlightMarkers("尽管遭遇挫折，她依然[[坚韧]]");
                onProg(p2);
                p2ConsumedGate.enter();
            }
            LeanTranslateResult r;
            r.ok = true; r.hasInSentence = true; r.inSentence = true; r.contextMeaning = "坚韧的（抗挫）";
            r.sentenceMarked = "She remained [[resilient]] despite the setback.";
            r.translationMarked = "尽管遭遇挫折，她依然保持[[坚韧]]。";
            r.highlightInTranslation = "坚韧";
            return r;
        };
        ops.runFullExplain = [&](auto&&...) { ++fallbackCalls; return AiExplainResult{}; };

        const auto out = runSmartCloudHoverPipeline(cfg, noisyFeedHit, {}, nullptr, &dict, nullptr,
            [&](AiExplainResult p) {
                partials.push_back(std::move(p));
                if (partials.size() == 1u) p1ConsumedGate.release();
                else if (partials.size() >= 2u) p2ConsumedGate.release();
            }, &ops);
        EXPECT_TRUE(out.usedFastPipeline && !out.usedFallbackFullPass && out.gatedOutDecision && out.needsPhase2Align);
        EXPECT_TRUE(out.result.ok && !out.result.isPartial && decCalls.load() == 0 && fallbackCalls.load() == 0);
        EXPECT_TRUE(capturedMarkedBlock.find('\n') != std::string::npos);
        EXPECT_TRUE(capturedMarkedBlock.find("[[resilient]]") != std::string::npos);
        EXPECT_TRUE(partials.size() == 2u && partials[0].sentence.text.empty());
        EXPECT_EQ(out.result.sentence.text, std::string("She remained resilient despite the setback."));
        EXPECT_FALSE(out.result.translation.highlights.empty());
    }

    // 4a-1b) Track B in_sentence=false suppresses UI chrome even when Track A is gated
    {
        SmartPipelineOps ops;
        ops.runLeanTranslate = [](auto&&...) {
            LeanTranslateResult r; r.ok = true; r.hasInSentence = true; r.inSentence = false;
            r.contextMeaning = "查看原文（UI 按钮）"; return r;
        };
        const auto out = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
        EXPECT_TRUE(out.usedFastPipeline && !out.needsPhase2Align && out.result.ok);
        EXPECT_TRUE(out.result.sentence.text.empty() && out.result.translation.text.empty());
    }

    // 4a-2) Ambiguous fragment runs Track A concurrently (latch-synchronized) without emitting redundant dict partial
    {
        RequestGate trackBGate;
        std::atomic<int> decCalls{ 0 };
        std::vector<AiExplainResult> partials;
        SmartPipelineOps ops;
        ops.runDecision = [&](auto&&...) {
            ++decCalls;
            HoverDecisionResult r; r.ok = true; r.chosenSenseIndex = 1; r.senseConfidence = 0.94;
            r.hasInSentence = true; r.inSentence = true; r.inSentenceProb = 0.96;
            trackBGate.release();
            return r;
        };
        ops.runLeanTranslate = [&](auto&&...) {
            trackBGate.enter();
            LeanTranslateResult r; r.ok = true; r.contextMeaning = "坚韧的"; r.translationMarked = "面对挫折依然[[坚韧]]";
            return r;
        };
        const auto out = runSmartCloudHoverPipeline(cfg, shortFragHit, {}, nullptr, &dict, nullptr,
            [&](AiExplainResult p) { partials.push_back(std::move(p)); }, &ops);
        EXPECT_TRUE(out.usedFastPipeline && !out.gatedOutDecision && out.result.ok);
        EXPECT_TRUE(decCalls.load() == 1 && partials.empty());
    }

    // 4b) Standalone UI early exit: Track A in_sentence=false cancels in-flight Track B immediately
    {
        RequestGate trackBEntered;
        std::atomic<bool> trackBSawCancel{ false };
        SmartPipelineOps ops;
        ops.runDecision = [&](auto&&...) {
            trackBEntered.waitEntered(1, 3000);
            HoverDecisionResult r; r.ok = true; r.chosenSenseIndex = 0; r.senseConfidence = 0.95;
            r.hasInSentence = true; r.inSentence = false; r.inSentenceProb = 0.02;
            return r;
        };
        ops.runLeanTranslate = [&](const auto&, const auto&, const auto&, const auto&, const auto&, const auto&,
            const auto*, int, const std::atomic<bool>* c) {
            trackBEntered.release();
            trackBEntered.enter();
            const uint64_t dl = platform::monotonicMs() + 2000ULL;
            while (platform::monotonicMs() < dl) {
                if (c && c->load(std::memory_order_acquire)) { trackBSawCancel.store(true); break; }
                std::this_thread::yield();
            }
            return LeanTranslateResult{};
        };
        const auto out = runSmartCloudHoverPipeline(cfg, ambigUiHit, {}, nullptr, &dict, nullptr, nullptr, &ops);
        EXPECT_TRUE(out.usedFastPipeline && !out.usedFallbackFullPass && !out.needsPhase2Align);
        EXPECT_TRUE(out.result.ok && out.result.translation.text.empty() && trackBSawCancel.load());
    }

    // 4c & 4c-2) Track A 500 -> Track B delivers; low sense confidence -> lazy Vision JPEG fallback
    {
        SmartPipelineOps opsA500;
        opsA500.runDecision = [](auto&&...) { HoverDecisionResult r; r.ok = false; r.error = "HTTP 500"; return r; };
        opsA500.runLeanTranslate = [](auto&&...) {
            LeanTranslateResult r; r.ok = true; r.translationMarked = "她依然[[坚韧]]。"; return r;
        };
        const auto outA500 = runSmartCloudHoverPipeline(cfg, shortFragHit, {}, nullptr, &dict, nullptr, nullptr, &opsA500);
        EXPECT_TRUE(outA500.usedFastPipeline && !outA500.usedFallbackFullPass && outA500.result.ok);
        EXPECT_EQ(outA500.result.contextMeaning, std::string("坚韧"));

        OcrHit sameLangSuspect = makeCjkHit("初级", "日本大学初级学生的课程");
        DictEntry zhDict; zhDict.found = true; zhDict.headword = "初级"; zhDict.phonetic = "chu1 ji2";
        zhDict.source = "CC-CEDICT"; zhDict.senses = { { "", "junior; primary", "" } };
        std::atomic<int> visionEncCalls{ 0 };
        size_t fbJpegSize = 0;
        SmartPipelineOps lowConfOps;
        lowConfOps.runDecision = [](auto&&...) {
            HoverDecisionResult r; r.ok = true; r.chosenSenseIndex = 0; r.senseConfidence = 0.42;
            r.hasInSentence = true; r.inSentenceProb = 0.51; return r;
        };
        lowConfOps.encodeFallbackVisionJpeg = [&]() -> std::vector<uint8_t> {
            ++visionEncCalls; return { 0xFF, 0xD8, 0xFF, 0xE0 };
        };
        lowConfOps.runFullExplain = [&](const auto&, const auto&, const std::vector<uint8_t>& jpg,
            const auto*, const auto*, const auto*) {
            fbJpegSize = jpg.size();
            AiExplainResult r; r.ok = true; r.word = "初級";
            r.sentence.text = "これが数学の初級者"; r.translation.text = "这是数学的初学者";
            return r;
        };
        const auto outEsc = runSmartCloudHoverPipeline(cfg, sameLangSuspect, {}, nullptr, &zhDict, nullptr, nullptr, &lowConfOps);
        EXPECT_TRUE(outEsc.usedFallbackFullPass && !outEsc.usedFastPipeline && outEsc.result.ok);
        EXPECT_TRUE(visionEncCalls.load() == 1 && fbJpegSize == 4u);
    }

    // 4d, 4d-2 & 4e) Vision direct bypass, deferred-alignment needsPhase2Align=true, and Track A sense backup on 429
    {
        SmartPipelineOps visOps;
        visOps.runFullExplain = [](const auto&, const OcrHit& h, const auto&, const auto*, const auto*, const auto*) {
            AiExplainResult r;
            parseAiExplainJson(
                R"({"word":"現在地","phonetic":"げんざいち","dict_def":"n. 当前位置","context_meaning":"当前位置","in_sentence":true,"sentence":"「[[現在地]]」の英訳が「You are here」と見かける「現在地」表示。","translation":"把“[[当前位置]]”译成“You are here”的标识。","highlight_in_translation":"当前位置"})",
                h, r);
            return r;
        };
        OcrHit jaHit = makeCjkHit("現在", "「現在地」の英訳");
        DictEntry cedict; cedict.found = true; cedict.headword = "現在"; cedict.phonetic = "xi\xC3\xA0n z\xC3\xA0i";
        cedict.source = "CC-CEDICT"; cedict.senses.push_back({ "", "", "now; at present" });
        const auto outJa = runSmartCloudHoverPipeline(cfg, jaHit, { 0xFF, 0xD8 }, nullptr, &cedict, nullptr, nullptr, &visOps);
        EXPECT_TRUE(outJa.usedFallbackFullPass && outJa.result.ok && !outJa.result.hasLlmAlignments && outJa.needsPhase2Align);

        RequestGate gate429;
        SmartPipelineOps backupOps;
        backupOps.runDecision = [&](auto&&...) {
            HoverDecisionResult r; r.ok = true; r.chosenSenseIndex = 1; r.senseConfidence = 0.91;
            r.hasInSentence = true; r.inSentence = true; r.inSentenceProb = 0.96;
            gate429.release();
            return r;
        };
        backupOps.runLeanTranslate = [&](auto&&...) {
            gate429.enter();
            LeanTranslateResult r; r.ok = false; r.error = "HTTP 429"; return r;
        };
        backupOps.runFullExplain = [](auto&&...) { AiExplainResult r; r.ok = false; r.errorMessage = "HTTP 429"; return r; };
        const auto outBk = runSmartCloudHoverPipeline(cfg, shortFragHit, {}, nullptr, &dict, nullptr, nullptr, &backupOps);
        EXPECT_TRUE(outBk.result.ok && !outBk.result.isPartial && !outBk.result.contextMeaning.empty());
    }

    // 4f, 4g & richOps) Cooperative cancellation, fatal-401 fallback skip + remaining budget, and noisy long-prose prob
    {
        std::atomic<bool> parentCancel{ false };
        std::mutex cvMu;
        std::condition_variable cv;
        int entered = 0;
        SmartPipelineOps cancelOps;
        auto waitCancel = [&](const std::atomic<bool>* c) {
            { std::lock_guard<std::mutex> lk(cvMu); ++entered; cv.notify_all(); }
            std::unique_lock<std::mutex> lk(cvMu);
            cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return c && c->load(); });
        };
        cancelOps.runDecision = [&](const auto&, const auto&, const auto&, const auto&, int, const std::atomic<bool>* c) {
            waitCancel(c); HoverDecisionResult r; r.error = "Cancelled"; return r;
        };
        cancelOps.runLeanTranslate = [&](const auto&, const auto&, const auto&, const auto&, const auto&, const auto&,
            const auto*, int, const std::atomic<bool>* c) {
            waitCancel(c); LeanTranslateResult r; r.error = "Cancelled"; return r;
        };
        std::thread killer([&]() {
            {
                std::unique_lock<std::mutex> lk(cvMu);
                cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return entered >= 2; });
            }
            parentCancel.store(true, std::memory_order_release);
            cv.notify_all();
        });
        const auto canOut = runSmartCloudHoverPipeline(cfg, shortFragHit, {}, nullptr, &dict, &parentCancel, nullptr, &cancelOps);
        killer.join();
        EXPECT_TRUE(!canOut.result.ok && canOut.result.errorMessage == "Cancelled");

        std::atomic<int> fbCalls{ 0 };
        SmartPipelineOps fatalOps;
        fatalOps.runLeanTranslate = [](auto&&...) { LeanTranslateResult r; r.ok = false; r.error = "HTTP 401: Invalid API key"; return r; };
        fatalOps.runFullExplain = [&](auto&&...) { ++fbCalls; return AiExplainResult{}; };
        const auto fatalOut = runSmartCloudHoverPipeline(cfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &fatalOps);
        EXPECT_TRUE(!fatalOut.result.ok && fbCalls.load() == 0);

        int capturedFbTimeout = 0;
        AppConfig timedCfg = cfg;
        timedCfg.ai.timeoutMs = 8000;
        SmartPipelineOps remOps;
        remOps.runLeanTranslate = [](auto&&...) {
            const uint64_t t0 = platform::monotonicMs();
            while (platform::monotonicMs() - t0 < 5ULL) std::this_thread::yield();
            LeanTranslateResult r; r.ok = false; r.error = "Empty translation from lean translator"; return r;
        };
        remOps.runFullExplain = [&](const AppConfig& fbC, const auto&, const auto&, const auto*, const auto*, const auto*) {
            ++fbCalls; capturedFbTimeout = fbC.ai.timeoutMs;
            AiExplainResult r; r.ok = true; r.word = "resilient"; r.contextMeaning = "tough"; return r;
        };
        const auto remOut = runSmartCloudHoverPipeline(timedCfg, sentHit, {}, nullptr, &dict, nullptr, nullptr, &remOps);
        EXPECT_TRUE(remOut.result.ok && remOut.usedFallbackFullPass && fbCalls.load() == 1);
        EXPECT_TRUE(capturedFbTimeout > 0 && capturedFbTimeout < timedCfg.ai.timeoutMs);

        DictEntry shatDict; shatDict.found = true; shatDict.headword = "shattered"; shatDict.phonetic = "\xCB\x88\xCA\x83\xC3\xA6t\xC9\x99" "d";
        shatDict.senses.push_back({ "a.", "破碎的", "broken into pieces" });
        OcrHit shatHit = sentHit; shatHit.word = "shattered";
        shatHit.sentence = "Readers in academic PDFs constantly pull mojibake, broken ligatures, shattered characters, or mangled math tokens out of LaTeX papers";
        SmartPipelineOps richOps;
        richOps.runDecision = [](auto&&...) {
            HoverDecisionResult r; r.ok = true; r.chosenSenseIndex = 0; r.senseConfidence = 0.95;
            r.hasInSentence = true; r.inSentence = true; r.inSentenceProb = 0.34; return r;
        };
        richOps.runLeanTranslate = [](auto&&...) {
            LeanTranslateResult r; r.ok = true; r.contextMeaning = "破碎的（指断裂的字符）";
            r.translationMarked = "传统工具总是抓取到[[破碎的]]字符。";
            r.highlightInTranslation = "破碎的"; return r;
        };
        const auto richOut = runSmartCloudHoverPipeline(cfg, shatHit, {}, nullptr, &shatDict, nullptr, nullptr, &richOps);
        EXPECT_TRUE(richOut.usedFastPipeline && richOut.result.ok);
        EXPECT_EQ(richOut.result.contextMeaning, std::string("破碎的（指断裂的字符）"));
    }
}

void testAiClientSingleSplitAndMtContracts() {
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();

    const std::vector<uint8_t> dummyJpeg{ 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0xFF, 0xD9 };
    OcrHit sampleHit;
    sampleHit.found = true;
    sampleHit.word = "resilient";
    sampleHit.rawToken = "resilient";
    sampleHit.hasSentenceContext = true;
    sampleHit.sentence = "She remained resilient despite the setback.";

    TestHttpMockServer srv;

    // 1. Ollama NDJSON translateParagraphStream (ok + mid-stream error + vision-rejected fallback),
    //    explainOrTranslateText (word, sentence, dedicated MT hy-mt3:7b), and Ollama Split Mode (Stage 1 + Stage 2 & 404)
    {
        std::atomic<bool> streamMidErr{ false };
        std::mutex mdMu;
        std::vector<std::string> requestedModels;

        const bool started1 = srv.start([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.method == "POST" && req.path == "/api/show") {
                const std::string md = req.json().get("model").asString();
                if (md == "missing:1b") return MockHttpReply::json(404, R"({"error":"model 'missing:1b' not found"})");
                if (md == "no-vis-stream:7b") return MockHttpReply::json(200, R"({"details":{"family":"qwen"}})");
                if (md == "qwen2.5vl:3b" || md == "qwen3.5:4b") {
                    return MockHttpReply::json(200, R"({"capabilities":["completion","vision","thinking"]})");
                }
                return MockHttpReply::json(200, R"({"capabilities":["completion","thinking"]})");
            }
            if (req.method == "POST" && req.path == "/api/chat") {
                const JsonValue b = req.json();
                const std::string md = b.get("model").asString();
                {
                    std::lock_guard<std::mutex> lk(mdMu);
                    requestedModels.push_back(md);
                }
                if (md == "missing:1b") return MockHttpReply::json(404, R"({"error":"model 'missing:1b' not found"})");

                bool hasImages = false;
                for (const auto& m : b.get("messages").asArray()) {
                    if (m.get("images").isArray() && !m.get("images").asArray().empty()) hasImages = true;
                }
                if (hasImages && (md == "no-vis-stream:7b" || md == "qwen2.5:7b")) {
                    return MockHttpReply::json(500, R"({"error":"missing data required for image input"})");
                }
                if (b.get("stream").asBool(true)) {
                    if (streamMidErr.load()) {
                        return MockHttpReply::ndjson({ R"({"error":"runner process has terminated"})" });
                    }
                    return MockHttpReply::ndjson({
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"","thinking":"hmm"},"done":false})",
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"\u8fd9\u662f"},"done":false})",
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"\u6d4b\u8bd5\u7ffb\u8bd1\u3002"},"done":true,"prompt_eval_count":42,"eval_count":9})"
                    });
                }
                if (md == "hy-mt3:7b" && !b.has("format")) {
                    return MockHttpReply::json(200,
                        R"({"model":"hy-mt3:7b","message":{"role":"assistant","content":"\u8fd9\u662f\u4e13\u7528\u7ffb\u8bd1\u6a21\u578b\u8f93\u51fa\u3002"},"done":true})");
                }
                const auto& props = b.get("format").get("properties");
                if (props.has("translation") && !props.has("word")) {
                    return MockHttpReply::json(200,
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"translation\":\"\u6574\u53e5\u7ffb\u8bd1\u6210\u529f\u3002\",\"context_meaning\":\"\u8bed\u5883\u8bf4\u660e\"}"},"done":true})");
                }
                if (props.has("sentence") && !props.has("translation")) {
                    return MockHttpReply::json(200,
                        R"({"model":"qwen2.5vl:3b","message":{"role":"assistant","content":"{\"word\":\"resilient\",\"phonetic\":\"r\u026a\u02c8z\u026ali\u0259nt\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u6709\u97e7\u6027\u7684\",\"in_sentence\":true,\"sentence\":\"She remained [[resilient]] despite the setback.\"}"},"done":true})");
                }
                return MockHttpReply::json(200,
                    R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"word\":\"resilient\",\"phonetic\":\"r\u026a\u02c8z\u026ali\u0259nt\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u6709\u97e7\u6027\u7684\",\"in_sentence\":true,\"sentence\":\"She remained [[resilient]] despite the setback.\",\"translation\":\"\u5c3d\u7ba1\u906d\u9047\u632b\u6298\uff0c\u5979\u4f9d\u7136\u4fdd\u6301[[\u575a\u97e7]]\u3002\",\"highlight_in_translation\":\"\u575a\u97e7\"}"},"done":true})");
            }
            return MockHttpReply::text(404, "not found");
        });
        EXPECT_TRUE(started1);

        const std::string base = srv.baseUrl();
        registerConfirmedOllamaEndpoint(base);

        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/v1/chat/completions";
        cfg.ai.externalModel = "qwen3.5:4b";
        cfg.ai.externalVisionEnabled = true;

        std::string streamed;
        const auto pr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr,
                                                           [&](const std::string& d) { streamed += d; });
        EXPECT_TRUE(pr.ok);
        EXPECT_EQ(streamed, std::string("这是测试翻译。"));
        EXPECT_EQ(pr.translation, streamed);

        streamMidErr.store(true);
        const auto prErr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr, [](const std::string&) {});
        EXPECT_FALSE(prErr.ok);
        EXPECT_TRUE(prErr.errorMessage.find("runner") != std::string::npos);
        streamMidErr.store(false);

        cfg.ai.externalModel = "no-vis-stream:7b";
        resetEndpointCapCacheForTests();
        registerConfirmedOllamaEndpoint(base);
        std::string fbStreamed;
        const auto prFb = AiClient::translateParagraphStream(cfg, dummyJpeg, "Fallback paragraph OCR text.", nullptr,
                                                             [&](const std::string& d) { fbStreamed += d; });
        EXPECT_TRUE(prFb.ok && !fbStreamed.empty());
        EXPECT_FALSE(endpointModelSupportsVision(cfg.ai.externalEndpoint, "no-vis-stream:7b"));

        resetEndpointCapCacheForTests();
        registerConfirmedOllamaEndpoint(base);
        const auto prNoOcr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr, [](const std::string&) {});
        EXPECT_TRUE(!prNoOcr.ok && prNoOcr.visionRejected);

        cfg.ai.externalModel = "qwen3.5:4b";
        const auto mainWord = AiClient::explainOrTranslateText(cfg, "resilient");
        EXPECT_TRUE(mainWord.ok && mainWord.word == "resilient");
        const auto mainSent = AiClient::explainOrTranslateText(cfg, "This is a full sentence to translate.");
        EXPECT_TRUE(mainSent.ok && mainSent.translation.text == "整句翻译成功。");

        AppConfig mtCfg = cfg;
        mtCfg.ai.externalTranslateModel = "hy-mt3:7b";
        const auto mainMt = AiClient::explainOrTranslateText(mtCfg, "Translate this sentence via dedicated MT.");
        EXPECT_TRUE(mainMt.ok && mainMt.translation.text == "这是专用翻译模型输出。");

        {
            std::lock_guard<std::mutex> lk(mdMu);
            requestedModels.clear();
        }
        AppConfig splitCfg = cfg;
        splitCfg.ai.externalModel = "qwen2.5vl:3b";
        splitCfg.ai.externalTranslateModel = "qwen2.5:7b";
        EXPECT_TRUE(AiClient::explainAndTranslate(splitCfg, sampleHit, dummyJpeg).ok);
        {
            std::lock_guard<std::mutex> lk(mdMu);
            EXPECT_EQ(requestedModels.size(), static_cast<size_t>(2));
            if (requestedModels.size() == 2) {
                EXPECT_EQ(requestedModels[0], std::string("qwen2.5vl:3b"));
                EXPECT_EQ(requestedModels[1], std::string("qwen2.5:7b"));
            }
        }

        splitCfg.ai.externalModel = "missing:1b";
        OcrHit missHit; missHit.found = false;
        const auto rMiss = AiClient::explainAndTranslate(splitCfg, missHit, dummyJpeg);
        EXPECT_TRUE(!rMiss.ok && rMiss.errorMessage.find("404") != std::string::npos);
    }

    // 2. Local OpenAI: json_schema 400 -> json_object + finish_reason:"length" retry (max_tokens >= 3072) + empty Vision dismissal
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        std::atomic<bool> returnEmptyVision{ false };
        std::atomic<int> lastMaxTokens{ 0 };
        srv.clearHistory();
        srv.setHandler([&](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.method != "POST" || req.path != "/v1/chat/completions") return MockHttpReply::text(404, "not found");
            const JsonValue b = req.json();
            const int mt = b.get("max_tokens").asInt(0);
            lastMaxTokens.store(mt);
            if (b.get("response_format").get("type").asString() == "json_schema") {
                return MockHttpReply::json(400, R"({"error":{"message":"json_schema unsupported"}})");
            }
            if (returnEmptyVision.load()) {
                return MockHttpReply::json(200,
                    R"({"choices":[{"message":{"content":"{\"word\":\"\",\"phonetic\":\"\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\",\"alignments\":[]}"},"finish_reason":"stop"}]})");
            }
            if (mt <= 2048) {
                return MockHttpReply::json(200,
                    R"({"choices":[{"message":{"content":"{\"word\":\"glyph\",\"context_meaning\":\"\u5b57\u5f62\",\"in_sentence\":true,\"sentence\":\"Add [[glyph]]"},"finish_reason":"length"}]})");
            }
            return MockHttpReply::json(200,
                R"({"choices":[{"message":{"content":"{\"word\":\"glyph\",\"phonetic\":\"\u0261l\u026af\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u5b57\u5f62\",\"in_sentence\":true,\"sentence\":\"Add [[glyph]] matcher.\",\"translation\":\"\u6dfb\u52a0[[\u5b57\u5f62]]\u5339\u914d\u5668\u3002\",\"highlight_in_translation\":\"\u5b57\u5f62\",\"alignments\":[{\"s\":\"glyph\",\"t\":\"\u5b57\u5f62\"}]}"},"finish_reason":"stop"}]})");
        });

        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = srv.baseUrl() + "/v1/chat/completions";
        cfg.ai.externalModel = "mock-llama";
        cfg.ai.externalVisionEnabled = false;

        OcrHit hit;
        hit.found = true; hit.word = "glyph"; hit.sentence = "Add glyph matcher."; hit.hasSentenceContext = true;
        const AiExplainResult r = AiClient::explainAndTranslate(cfg, hit, {});
        EXPECT_TRUE(r.ok && r.word == "glyph");
        EXPECT_TRUE(lastMaxTokens.load() >= 3072);
        EXPECT_EQ(srv.requestCountForPath("/v1/chat/completions"), static_cast<size_t>(3));

        returnEmptyVision.store(true);
        const AiExplainResult rEmpty = AiClient::explainAndTranslate(cfg, OcrHit{}, {});
        EXPECT_TRUE(rEmpty.ok && rEmpty.word.empty() && rEmpty.errorMessage.empty());
    }

    srv.stop();
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();
}
