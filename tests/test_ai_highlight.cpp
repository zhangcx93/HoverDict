#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/ai_pipeline.h"
#include "common/toon.h"
#include "common/types.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"

#include <string>
#include <utility>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::ai_detail;

namespace {

std::string extractFirstHl(const HighlightedText& ht) {
    if (ht.highlights.empty()) return {};
    const auto& sp = ht.highlights[0];
    if (sp.start + sp.length > ht.text.size()) return {};
    return ht.text.substr(sp.start, sp.length);
}

std::string sliceSpans(const std::string& text, const std::vector<TextSpan>& spans) {
    std::string out;
    for (const auto& sp : spans) {
        if (!out.empty()) out += "|";
        if (sp.start + sp.length <= text.size()) out += text.substr(sp.start, sp.length);
    }
    return out;
}

bool isValidUtf8Boundary(const std::string& s, size_t idx) {
    if (idx > s.size()) return false;
    if (idx == s.size()) return true;
    return (static_cast<unsigned char>(s[idx]) & 0xC0u) != 0x80u;
}

void assertValidSpanList(const std::string& text, const std::vector<TextSpan>& spans) {
    for (size_t i = 0; i < spans.size(); ++i) {
        EXPECT_TRUE(spans[i].length > 0);
        EXPECT_TRUE(spans[i].start + spans[i].length <= text.size());
        EXPECT_TRUE(isValidUtf8Boundary(text, spans[i].start));
        EXPECT_TRUE(isValidUtf8Boundary(text, spans[i].start + spans[i].length));
        if (i > 0) {
            EXPECT_TRUE(spans[i - 1].start + spans[i - 1].length <= spans[i].start);
        }
    }
}

void assertValidHighlightAndAlignmentSpans(
    const HighlightedText& sent,
    const HighlightedText& trans,
    const std::vector<WordAlignment>& aligns,
    bool allowExactTargetReuse = false) {
    assertValidSpanList(sent.text, sent.highlights);
    assertValidSpanList(trans.text, trans.highlights);
    for (size_t i = 0; i < aligns.size(); ++i) {
        EXPECT_FALSE(aligns[i].sourceSpans.empty());
        EXPECT_FALSE(aligns[i].translationSpans.empty());
        assertValidSpanList(sent.text, aligns[i].sourceSpans);
        assertValidSpanList(trans.text, aligns[i].translationSpans);
        for (size_t j = i + 1; j < aligns.size(); ++j) {
            for (const auto& sa : aligns[i].sourceSpans) {
                for (const auto& sb : aligns[j].sourceSpans) {
                    EXPECT_TRUE(sa.start + sa.length <= sb.start || sb.start + sb.length <= sa.start);
                }
            }
            for (const auto& ta : aligns[i].translationSpans) {
                for (const auto& tb : aligns[j].translationSpans) {
                    const bool disjoint = (ta.start + ta.length <= tb.start) || (tb.start + tb.length <= ta.start);
                    const bool exactReuse = allowExactTargetReuse && (ta.start == tb.start && ta.length == tb.length);
                    EXPECT_TRUE(disjoint || exactReuse);
                }
            }
        }
    }
}

std::string findAlignedTarget(
    const std::vector<WordAlignment>& aligns,
    const std::string& srcText,
    const std::string& trText,
    const std::string& wantSrc) {
    for (const auto& a : aligns) {
        if (sliceSpans(srcText, a.sourceSpans) == wantSrc) {
            return sliceSpans(trText, a.translationSpans);
        }
    }
    return {};
}

void checkParseAndGroundingTable() {
    // 1. Cursor-line sentence grounding 9-row table + structural [CUR] / [[Silicon]] prompt markers
    OcrHit bannerHit;
    bannerHit.found = true;
    bannerHit.word = "Silicon";
    bannerHit.hasSentenceContext = false;
    bannerHit.sentence = "Gemini Silicon";
    bannerHit.hoveredLine = "Gemini Silicon";
    bannerHit.wordOffsetInLine = 7;
    bannerHit.wordLenInLine = 7;
    bannerHit.spatialLinesContext = "[CUR] Gemini [[Silicon]]";

    OcrHit bulletHit;
    bulletHit.found = true;
    bulletHit.word = "Silicon";
    bulletHit.hasSentenceContext = true;
    bulletHit.sentence = "Google literally just shipped Helium yesterday, but \"Silicon\" is already spotted in the upcoming element sequence.";
    bulletHit.wordOffsetInSentence = bulletHit.sentence.find("Silicon");
    bulletHit.wordLenInSentence = 7;
    bulletHit.hoveredLine = "Google literally just shipped Helium yesterday, but \"Silicon\" is already";
    bulletHit.wordOffsetInLine = bulletHit.hoveredLine.find("Silicon");
    bulletHit.wordLenInLine = 7;
    bulletHit.spatialLinesContext = "[CUR] Google literally just shipped Helium yesterday, but \"[[Silicon]]\" is already";

    const std::string visBanner = buildVisionUserPrompt("Lead", "", bannerHit, false, "dict", true);
    const std::string visProse = buildVisionUserPrompt("Lead", "", bulletHit, true, "dict", true);
    EXPECT_TRUE(visBanner.find("[CUR] Gemini [[Silicon]]") != std::string::npos);
    EXPECT_TRUE(visProse.find("[[Silicon]]") != std::string::npos);

    OcrHit cjkBanner;
    cjkBanner.found = true; cjkBanner.word = "硅"; cjkBanner.sentence = "谷歌硅";
    cjkBanner.wordOffsetInSentence = 6; cjkBanner.wordLenInSentence = 3; cjkBanner.hasSentenceContext = false;

    OcrHit chatJa;
    chatJa.found = true; chatJa.word = "医者"; chatJa.sentence = "User123 お医者さんが入ってきて";
    chatJa.wordOffsetInSentence = chatJa.sentence.find(chatJa.word);
    chatJa.wordLenInSentence = chatJa.word.size(); chatJa.hasSentenceContext = true;

    OcrHit multiJa;
    multiJa.found = true; multiJa.fromDirectText = true; multiJa.word = "も"; multiJa.hasSentenceContext = true;
    multiJa.sentence = "女の中国人：熊猫妹(xióng māo mèi,パンダの女の子) 男の中国人←これ見たことないもしかして熊猫太郎？";
    multiJa.wordOffsetInSentence = multiJa.sentence.rfind("も"); multiJa.wordLenInSentence = 3;
    multiJa.spatialLinesContext = "女の中国人：熊猫妹(xióng māo mèi,パンダの女の子)\n男の中国人←これ見たことない\n[[も]]しかして熊猫太郎？";

    OcrHit longMixed;
    longMixed.found = true; longMixed.word = "試して"; longMixed.hasSentenceContext = true;
    longMixed.sentence = "Protenix (open source) に基づく新しいタンパク質構造予測モデルが公開されたので早速試してみた。";
    longMixed.wordOffsetInSentence = longMixed.sentence.find("試して");
    longMixed.wordLenInSentence = std::string("試して").size();

    OcrHit shortChatLine;
    shortChatLine.found = true; shortChatLine.fromDirectText = true; shortChatLine.word = "なんで";
    shortChatLine.hasSentenceContext = true; shortChatLine.paragraphContext = "Alice: なんで？";
    shortChatLine.hoveredLine = "Alice: なんで？"; shortChatLine.sentence = "Alice: なんで？";
    shortChatLine.wordOffsetInParagraph = shortChatLine.paragraphContext.find("なんで");
    shortChatLine.wordLenInParagraph = std::string("なんで").size();
    shortChatLine.wordOffsetInLine = shortChatLine.wordOffsetInParagraph;
    shortChatLine.wordLenInLine = shortChatLine.wordLenInParagraph;

    struct GroundRow {
        const OcrHit* hit;
        const char* toon;
        bool wantHasSent;
        bool wantNonEmptyTrans;
        const char* wantSentEq;
    };
    const GroundRow kGroundRows[] = {
        { &bannerHit, "word: Silicon\nlang: en\ncontext_meaning: 硅\nin_sentence: true\nsentence: so yeah, Helium didn't even last a day before the [[Silicon]] hype started.\ntranslation: 所以氦在[[硅]]热潮开始前都没撑过一天。\nhighlight_in_translation: 硅", false, false, "" },
        { &bannerHit, "word: Silicon\nlang: en\ncontext_meaning: 硅\nin_sentence: true\nsentence: Gemini barely had 24 hours before the [[Silicon]] hype started.\ntranslation: Gemini 在[[硅]]热潮开始前只撑了24小时。\nhighlight_in_translation: 硅", false, false, "" },
        { &bannerHit, "word: Silicon\nlang: en\ncontext_meaning: 硅\nin_sentence: true\nsentence: The new Gemini [[Silicon]] model launched today.\ntranslation: 全新的 Gemini [[Silicon]] 模型今天发布了。\nhighlight_in_translation: Silicon", true, true, "The new Gemini Silicon model launched today." },
        { &bulletHit, "word: Silicon\nlang: en\ncontext_meaning: 硅\nin_sentence: true\nsentence: so yeah, Helium didn't even last a day before the [[Silicon]] hype started.\ntranslation: 所以氦在[[硅]]热潮开始前都没撑过一天。\nhighlight_in_translation: 硅", true, false, bulletHit.sentence.c_str() },
        { &cjkBanner, "word: 硅\nlang: zh\ncontext_meaning: silicon\nin_sentence: true\nsentence: 所以[[硅]]热潮开始前甚至都没撑过一天。\ntranslation: So before the [[silicon]] hype even started.\nhighlight_in_translation: silicon", false, false, "" },
        { &chatJa, "word: お医者\nlang: ja\nphonetic: おいしゃ\ncontext_meaning: 兽医\nin_sentence: true\nsentence: お[[医者]]さんが入ってきて注射だと察した猫\ntranslation: 察觉到[[兽医]]进来了要打针的猫\nhighlight_in_translation: 兽医", true, true, "お医者さんが入ってきて注射だと察した猫" },
        { &multiJa, "word: もしかして\nlang: ja\nphonetic: もしかして /moshikashite/\ndict_def: adv. 莫非\ncontext_meaning: 莫非\nin_sentence: true\nsentence: [[もしかして]]熊猫太郎？\ntranslation: [[莫非]]是熊猫太郎？\nhighlight_in_translation: 莫非", true, true, "もしかして熊猫太郎？" },
        { &multiJa, "word: もしかして\nlang: ja\nphonetic: moshikashite\ndict_def: adv. 莫非\ncontext_meaning: 莫非\nin_sentence: true\nsentence: [[もしかして]]今日は雨が降るのかな？\ntranslation: [[莫非]]今天要下雨吗？\nhighlight_in_translation: 莫非", true, false, multiJa.sentence.c_str() },
        { &longMixed, "word: 試して\nlang: ja\nphonetic: ためして\nlemma: 試す\ndict_def: v. 尝试\ncontext_meaning: 试用\nin_sentence: true\nsentence: Protenix (open source) に基づく新しいタンパク質構造予測モデルが公開されたので早速[[試して]]みた。\ntranslation: 基于 Protenix (open source) 的新蛋白质结构预测模型公开了，所以立刻[[试用]]了一下。\nhighlight_in_translation: 试用", true, true, "" },
        { &shortChatLine, "word: なんで\nlang: ja\nphonetic: なんで\ndict_def: adv. 为什么\ncontext_meaning: 为什么\nin_sentence: true\nsentence: [[なんで]]？\ntranslation: [[为什么]]？\nhighlight_in_translation: 为什么", true, true, "なんで？" }
    };
    for (const auto& r : kGroundRows) {
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainToon(r.toon, *r.hit, res));
        EXPECT_EQ(res.hasSentence(), r.wantHasSent);
        EXPECT_EQ(!res.translation.text.empty(), r.wantNonEmptyTrans);
        if (r.wantSentEq[0] != '\0') EXPECT_EQ(res.sentence.text, std::string(r.wantSentEq));
        assertValidHighlightAndAlignmentSpans(res.sentence, res.translation, res.alignments);
    }
}

} // namespace

void testAiJsonParsingTypoAndGroundingInvariants() {
    // 1. Fence/<think> TOON extraction & sanitizeAiWord table
    ToonDoc envDoc;
    EXPECT_TRUE(ToonDoc::parseLlm(
        "<think>reasoning</think>\n```toon\nword: ephemeral\ntranslation: [[短暂]]\n```", envDoc));
    EXPECT_EQ(envDoc.root().getStr("word"), std::string("ephemeral"));

    struct SanWordRow { const char* in; const char* out; };
    for (const auto& r : std::vector<SanWordRow>{
             { "  \"[[Protenix]].\" ", "Protenix" }, { "C++", "C++" }, { "non-interactive", "non-interactive" },
             { "machine learning", "machine learning" }, { "This is a full sentence hallucination.", "" },
             { "foo\nbar", "" }, { "...", "" } }) {
        EXPECT_EQ(sanitizeAiWord(r.in), std::string(r.out));
    }

    // 2. parseAiExplainToonDetailed: truncation salvage, mid-trans reject, leaked [CUR], Windows backslashes, compact Helium
    {
        OcrHit glyphHit; glyphHit.found = true; glyphHit.word = "glyph";
        glyphHit.sentence = "Add local CJK pixel-stroke glyph matcher."; glyphHit.hasSentenceContext = true;
        OcrHit backslashHit = glyphHit;
        backslashHit.sentence = "Check C:\\users\\dev\\src\\ocr\\glyph.cpp with \\alpha.";

        struct ParseRow { const OcrHit* hit; const char* toon; LlmToonParseStatus status; const char* wantHl; };
        const ParseRow kParseRows[] = {
            { &glyphHit,
              "word: glyph\ncontext_meaning: 字形\nin_sentence: true\nsentence: Add [[glyph]] matcher.\n"
              "translation: 添加[[字形]]匹配器。\nhighlight_in_translation: 字形\n"
              "alignments[3|]{i|s|t}:\n  1|Add|添加\n  2|glyph|字形\n  3|matcher",
              LlmToonParseStatus::OkSalvaged, "字形" },
            { &glyphHit,
              "word: glyph\ncontext_meaning: 字形\nin_sentence: true\nsentence: Add [[glyph]] matcher.\n"
              "translation: 添加[[字形]]匹配器。\nhighlight_in_translation: 字形\ntrailing_corrupt_line_no_colon",
              LlmToonParseStatus::OkSalvaged, "字形" },
            { &glyphHit,
              "word: glyph\ncontext_meaning: 字形\nin_sentence: true\nsentence: Add local [[glyph m",
              LlmToonParseStatus::InvalidToon, "" },
            { &glyphHit,
              "word: glyph\ncontext_meaning: 字形\nin_sentence: true\nsentence: Add [[glyph]] matcher.\n"
              "translation: 添加[[字",
              LlmToonParseStatus::InvalidToon, "" },
            { &glyphHit,
              "word: glyph\ncontext_meaning: 字形\nin_sentence: true\nsentence: [CUR] Add [[glyph]] matcher.\n"
              "translation: 添加[[字形]]匹配器。\nhighlight_in_translation: 字形",
              LlmToonParseStatus::Ok, "字形" },
            { &backslashHit,
              "Note:\n```toon\nword: glyph\ncontext_meaning: 字形\nin_sentence: true\n"
              "sentence: Check C:\\users\\dev\\src\\ocr\\[[glyph]].cpp with \\alpha.\n"
              "translation: 检查 C:\\users\\dev\\src\\ocr\\[[字形]].cpp 中的 \\alpha。\n"
              "highlight_in_translation: 字形\nalignments[1|]{i|s|t}:\n  1|glyph|字形\n```",
              LlmToonParseStatus::Ok, "字形" }
        };
        for (const auto& r : kParseRows) {
            AiExplainResult out;
            EXPECT_EQ(parseAiExplainToonDetailed(r.toon, *r.hit, out), r.status);
            if (r.wantHl[0] != '\0') {
                EXPECT_EQ(extractFirstHl(out.translation), std::string(r.wantHl));
                assertValidHighlightAndAlignmentSpans(out.sentence, out.translation, out.alignments);
            }
        }

        AiExplainResult emptyOut, noteOut, helVis, helUi;
        const std::string emptyVis = "word: null\nsentence: null\ntranslation: null\nhighlight_in_translation: null\ncontext_meaning: null";
        EXPECT_EQ(parseAiExplainToonDetailed(emptyVis, OcrHit{}, emptyOut), LlmToonParseStatus::EmptyResponse);
        EXPECT_FALSE(parseAiExplainToon(emptyVis, OcrHit{}, emptyOut));
        EXPECT_TRUE(parseAiExplainToon("word: null\nsentence: null\ntranslation: null\ncontext_meaning: 无可读单词", OcrHit{}, noteOut));

        OcrHit xuHit; xuHit.found = true; xuHit.word = "戌";
        EXPECT_EQ(parseAiExplainToonDetailed(
            "w: 戍\nl: zh\np: shù\nd: 动 保卫\nm: 防守\ns: 边防士兵坚守[[戍]]楼。", xuHit, helVis), LlmToonParseStatus::Ok);
        EXPECT_TRUE(helVis.word == "戍" && helVis.sourceLang == "zh-CN" && helVis.translation.text.empty());
        OcrHit stashHit; stashHit.found = true; stashHit.word = "Stash";
        EXPECT_EQ(parseAiExplainToonDetailed("w: Stash\nl: en\nm: 暂存（Git 储藏更改）", stashHit, helUi), LlmToonParseStatus::Ok);
        EXPECT_TRUE(helUi.word == "Stash" && helUi.sentence.text.empty() && helUi.translation.text.empty());
    }

    // 3. Progressive TOON streaming extractors & incomplete-translation guard
    {
        AiExplainResult p;
        EXPECT_FALSE(tryExtractPartialStreamingHoverToon(
            "word: 사신\ntypo_of: null\nphonetic: sasin\nlemma: null\ndict_def: n. 死神\ncontext_meaning: 死", "", p));
        EXPECT_FALSE(tryExtractPartialStreamingHoverToon(
            "word: Justice\ntypo_of: Juestic\nphonetic: dʒʌstɪs\nlemma: null\ndict_def: n. 正义\ncontext_meaning: 正义\nin_sentence: tr", "Juestic", p));
        EXPECT_TRUE(tryExtractPartialStreamingHoverToon(
            "word: 사신\ntypo_of: null\nphonetic: sasin\nlemma: null\ndict_def: n. 死神\ncontext_meaning: 死神（游戏角色）\nin_sentence: true\nsentence: 근데", "", p));
        EXPECT_TRUE(p.ok && p.isPartial && p.word == "사신" && p.sentence.text.empty());

        const std::string shatteredSrc =
            "Readers who live in academic PDFs know the frustration: traditional text-layer and accessibility pickers constantly pull mojibake, broken ligatures, shattered characters, or mangled math tokens out of LaTeX papers and two-column layouts.";
        EXPECT_TRUE(looksLikeIncompleteSentenceTranslation(shatteredSrc, "常年阅读学术 PDF 的读者都深知", false));
        EXPECT_FALSE(looksLikeIncompleteSentenceTranslation(shatteredSrc,
            "常年泡在学术 PDF 里的读者都知道这种无奈：传统的文本层与无障碍选取工具总是会从 LaTeX 论文和双栏排版中抓取到乱码、断裂的连字、破碎的字符或损坏的数学符号。", true));
        EXPECT_FALSE(looksLikeIncompleteSentenceTranslation("She remained resilient.", "她依然坚韧。", true));

        std::string earlyCtx, sCtx;
        HighlightedText sTr;
        EXPECT_FALSE(tryExtractPartialFastTranslateToon("context_meaning: 破碎的", earlyCtx));
        EXPECT_TRUE(tryExtractPartialFastTranslateToon("context_meaning: 破碎的\nin_sentence: true\ntranslation: 常年", earlyCtx));
        EXPECT_EQ(earlyCtx, std::string("破碎的"));

        const std::string pfx = "context_meaning: 坚韧\nin_sentence: true\ntranslation: ";
        struct ProgRow { const char* sfx; const char* wantTxt; size_t wantHls; };
        for (const auto& r : std::vector<ProgRow>{
                 { "尽管[", "尽管", 0 }, { "尽管[[", "尽管", 0 }, { "尽管[[坚", "尽管坚", 1 },
                 { "尽管[[坚韧]", "尽管坚韧", 1 }, { "尽管[[坚韧]]。", "尽管坚韧。", 1 } }) {
            EXPECT_TRUE(tryExtractStreamingFastTranslateProgress(pfx + r.sfx, sCtx, sTr));
            EXPECT_EQ(sTr.text, std::string(r.wantTxt));
            EXPECT_EQ(sTr.highlights.size(), r.wantHls);
            assertValidSpanList(sTr.text, sTr.highlights);
        }

        FastTranslateStreamState fstHel, fst5;
        EXPECT_TRUE(tryExtractStreamingFastTranslateProgress(
            "m: 做空\nt: 在债券收益率隔夜飙升后，对冲基金开始[[做空", "short", fstHel));
        EXPECT_TRUE(fstHel.contextMeaning == "做空" && !fstHel.partialTranslation.highlights.empty());
        EXPECT_TRUE(tryExtractStreamingFastTranslateProgress(
            "context_meaning: 流泪\nin_sentence: true\nsentence: I [[teared]] up...\ntranslation: 我[[流下了", "teared", fst5));
        EXPECT_TRUE(fst5.hasInSentence && fst5.inSentence && fst5.cleanedSentence.text == "I teared up...");
    }

    // 4. Dictionary gaps, headword replacement / neighbor-hijack, spelling-typo & diacritic recovery
    {
        OcrHit zhHit; zhHit.found = true; zhHit.word = "大模型";
        AiExplainResult zhAi;
        EXPECT_TRUE(parseAiExplainToon("word: 大模型\nphonetic: da4 mo2 xing2\ndict_def: n. large model\ncontext_meaning: LLM\nin_sentence: false", zhHit, zhAi));
        DictEntry missingZh; missingZh.headword = missingZh.queriedWord = "大模型";
        EXPECT_TRUE(applyAiDictionaryGaps(missingZh, zhAi, "English"));
        EXPECT_TRUE(missingZh.aiFilledPhonetic && missingZh.aiFilledSenses && missingZh.phonetic == "d\xC3\xA0 m\xC3\xB3 x\xC3\xADng");

        DictEntry noPh; noPh.found = true; noPh.headword = "neuroplasticity"; noPh.senses.push_back({ "n.", "神经可塑性", "" });
        AiExplainResult npAi; npAi.ok = true; npAi.word = "neuroplasticity"; npAi.phonetic = "/nj\xCA\x8A\xC9\x99r\xC9\x99\xCA\x8A/"; npAi.dictDef = "n. ignored";
        EXPECT_TRUE(applyAiDictionaryGaps(noPh, npAi, "Simplified Chinese"));
        EXPECT_TRUE(noPh.aiFilledPhonetic && !noPh.aiFilledSenses && noPh.senses[0].zh == "神经可塑性");
        EXPECT_FALSE(applyAiDictionaryGaps(noPh, npAi, "Simplified Chinese"));

        DictEntry trMiss; trMiss.headword = trMiss.queriedWord = "algoritmalar\xC4\xB1";
        AiExplainResult trAi; trAi.ok = true; trAi.word = trMiss.headword; trAi.phonetic = "al\xC9\xA1o\xC9\xBEitma"; trAi.lemma = "algoritma"; trAi.dictDef = "n. algorithms";
        EXPECT_TRUE(applyAiDictionaryGaps(trMiss, trAi, "English", [](const std::string& w) {
            DictEntry d; if (w == "algoritma") { d.found = true; d.headword = w; d.senses.push_back({ "n.", "algorithm", "" }); } return d;
        }));
        EXPECT_TRUE(trMiss.found && !trMiss.aiFilledSenses && trMiss.aiFilledPhonetic);

        DictEntry codeE; codeE.headword = "iGluSnFR3";
        AiExplainResult codeAi; codeAi.ok = true; codeAi.word = "iGluSnFR3"; codeAi.phonetic = "a\xC9\xAA glu\xCB\x90";
        EXPECT_FALSE(applyAiDictionaryGaps(codeE, codeAi, "Simplified Chinese"));

        OcrHit koDir; koDir.found = true; koDir.fromDirectText = true; koDir.word = "작업파일을"; koDir.sentence = "오늘 작업파일을 보냈어요.";
        AiExplainResult koRes;
        EXPECT_TRUE(parseAiExplainToon("word: 작업파일\nlang: ko\nphonetic: 작업파일\ndict_def: N. 工作文件\ncontext_meaning: 工作文件\nin_sentence: true\nsentence: 오늘 [[작업파일]] 보냈어요.\ntranslation: 今天发了[[工作文件]]。\nhighlight_in_translation: 工作文件", koDir, koRes));
        EXPECT_TRUE(koRes.sentence.text == "오늘 작업파일을 보냈어요." && koRes.phonetic.empty() && koRes.dictDef == "n. 工作文件");

        DictEntry missD, foundSimple, foundInfl, eneDict;
        foundSimple.found = true; foundSimple.headword = "reader";
        foundInfl.found = true; foundInfl.headword = "running"; foundInfl.lemma = "run";
        eneDict.found = true; eneDict.headword = "ene";
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("ififiPr", missD, "Protenix"));
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("reader", foundSimple, "render", "The GPU can render frames."));
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("ene", eneDict, "Зеленський", "Володимир Зеленський"));
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("작업파일을", missD, "작업파일", "오늘 작업파일을 보냈어요.", true));
        EXPECT_FALSE(shouldReplaceOcrWordWithAiWord("ene", eneDict, "eneHcbKMii", "Volodymyr eneHcbKMii"));
        EXPECT_FALSE(shouldReplaceOcrWordWithAiWord("running", foundInfl, "run"));
        EXPECT_FALSE(shouldReplaceOcrWordWithAiWord("Weihnachtsmarkt", missD, "weihnachtsmarkt", "Der Weihnachtsmarkt ist offen."));
        EXPECT_FALSE(shouldReplaceOcrWordWithAiWord("gguf", missD, "humming", "The speed gap between humming and gguf kernels is closed!", false));
        EXPECT_FALSE(shouldReplaceOcrWordWithAiWord("iGluSnFR3", missD, "injected", "Two mice were only injected with iGluSnFR3.", false));

        // Typo prompt gating & resolveSpellingTypoCorrection
        DictEntry justiceD; justiceD.found = true; justiceD.headword = "justice"; justiceD.senses.push_back({ "n.", "正义", "" });
        DictEntry homeoD; homeoD.found = true; homeoD.headword = "homeostasis"; homeoD.senses.push_back({ "n.", "稳态", "" });
        EXPECT_FALSE(shouldEnableTypoPrompt(nullptr, ""));
        EXPECT_FALSE(shouldEnableTypoPrompt(&missD, "트럼프"));
        EXPECT_FALSE(shouldEnableTypoPrompt(&missD, "iGluSnFR3"));
        EXPECT_FALSE(shouldEnableTypoPrompt(&missD, "promoci", "promoci6n"));
        EXPECT_FALSE(shouldEnableTypoPrompt(&missD, "espectacular", "espectacular", "La respuesta de la comunidad ha sido espectacular."));
        EXPECT_TRUE(shouldEnableTypoPrompt(&missD, "recieve", "recieve", "Did anyone else recieve the firmware update notification this morning?"));
        EXPECT_TRUE(shouldEnableTypoPrompt(&missD, "Juestic", "Juestic!", "大家都在大喊 Juestic！"));

        auto dictLookup = [&](const std::string& w) {
            const std::string lo = toLowerAscii(w);
            return (lo == "homeostasis") ? homeoD : ((lo == "justice") ? justiceD : DictEntry{});
        };
        AiExplainResult strayAi;
        strayAi.ok = true; strayAi.word = "homeostasis"; strayAi.typoOf = "homeostacis";
        strayAi.sentence = highlightWordInSentence("The human body maintains homeostacis carefully.", "homeostacis");
        strayAi.translation = parseHighlightMarkers("人体谨慎地维持[[稳态]]。");
        strayAi.alignments = resolveWordAlignments(strayAi.sentence, strayAi.translation, { { "homeostacis", "稳态" } });
        const auto trOk = resolveSpellingTypoCorrection("homeostacis", &missD, strayAi, "Simplified Chinese", dictLookup, true);
        EXPECT_TRUE(trOk.applied && trOk.correctedWord == "homeostasis" && extractFirstHl(strayAi.sentence) == "homeostasis");

        AiExplainResult esAi; esAi.ok = true; esAi.word = "promoci\xC3\xB3n"; esAi.typoOf = "promoci";
        const auto esRes = resolveSpellingTypoCorrection("promoci", &missD, esAi, "Simplified Chinese", [](const std::string&) { return DictEntry{}; }, false);
        EXPECT_TRUE(!esRes.applied && !esRes.rejectedForInput && esAi.word == "promoci\xC3\xB3n");

        AiExplainResult bogusAi; bogusAi.ok = true; bogusAi.word = "static"; bogusAi.typoOf = "justice";
        const auto bogRes = resolveSpellingTypoCorrection("justice", &justiceD, bogusAi, "Simplified Chinese", dictLookup, false);
        EXPECT_TRUE(!bogRes.applied && bogRes.rejectedForInput && bogusAi.word == "justice");
    }

    // 5. Language/leak guards, dict mismatch strip, UI in_sentence:false vs 2-word chat, and cursor grounding
    {
        EXPECT_TRUE(sentenceMatchesTargetLanguage("不知道怎么找来的，大家大喊 Juestic！", "Simplified Chinese"));
        EXPECT_FALSE(sentenceMatchesTargetLanguage("日本語のテストです。", "Simplified Chinese"));
        EXPECT_TRUE(sentenceMatchesTargetLanguage("日本語のテストです。", "Japanese"));
        EXPECT_TRUE(textLeaksSourceScriptInsteadOfTarget("n. 작업 파일", "Simplified Chinese"));
        EXPECT_FALSE(textLeaksSourceScriptInsteadOfTarget("n. 工作文件", "Simplified Chinese"));

        struct LeakRow { const char* src; const char* tr; const char* tgt; bool leaks; };
        for (const auto& r : std::vector<LeakRow>{
                 { "お医者さんが入ってきて注射だと察した猫", "猫が「兽医来了，是注射」だと察した。", "Simplified Chinese", true },
                 { "오늘 기자회견에서 상황을 설명했다.", "今天在 기자회견에서 解释了情况。", "Simplified Chinese", true },
                 { "She remained resilient despite the setback.", "She remained 坚韧 despite the setback.", "Simplified Chinese", true },
                 { "Hablando del equipo de promoción de la película después del estreno.", "正在谈论电影首映后的 equipo de promoción 团队。", "Simplified Chinese", true },
                 { "Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var.", "Japonca learning çalışıyorum and these çocukların ayrı bir word var.", "English", true },
                 { "Mình tới thành phố Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.", "I arrived at thành phố Chengdu, looking just like a 2050 city.", "English", true },
                 { "お医者さんが入ってきて注射だと察した猫", "猫察觉到兽医进来了，是要打针。", "Simplified Chinese", false },
                 { "Two mice were only injected with iGluSnFR3 and were included in some analyses.", "仅对两只小鼠注射了 iGluSnFR3 并将其纳入部分分析。", "Simplified Chinese", false },
                 { "女の中国人：熊猫妹(xióng māo mèi,パンダの女の子)", "中国女性：熊猫妹(xióng māo mèi，熊猫女孩)", "Simplified Chinese", false },
                 { "Run npm install before building the project.", "在构建项目之前运行 npm install。", "Simplified Chinese", false },
                 { "Москва (Moskva, столица)", "莫斯科 (Moskva，首都)", "Simplified Chinese", false },
                 { "We met at a quiet café near the station.", "我们在车站附近一家安静的 café 见面。", "Simplified Chinese", false },
                 { "Elle a envoyé son résumé hier.", "She sent her résumé yesterday.", "English", false },
                 { "The classic song \"la vie en rose\" remains iconic.", "经典歌曲“la vie en rose”至今仍是标志性作品。", "Simplified Chinese", false } }) {
            EXPECT_EQ(translationHasUntranslatedSourceLeak(r.src, r.tr, r.tgt), r.leaks);
        }

        DictEntry frColl; frColl.found = true; frColl.source = "TestDict"; frColl.headwordLang = "en";
        frColl.headword = "L'intelligence"; frColl.queriedWord = "L'intelligence"; frColl.lemma = "intelligence"; frColl.senses.push_back({ "n.", "智力", "" });
        EXPECT_TRUE(stripMismatchedChineseDictForContext(frColl, "L'intelligence artificielle transforme le monde.", "", ""));
        EXPECT_FALSE(frColl.found);

        AiExplainResult koChat, bareEcho, promoUi;
        EXPECT_TRUE(parseAiExplainToon("word: 봐\ncontext_meaning: 看\nin_sentence: true\nsentence: 이거 [[봐]]\ntranslation: [[看]]这个\nhighlight_in_translation: 看", OcrHit{}, koChat));
        EXPECT_TRUE(koChat.ok && koChat.hasSentence() && koChat.sentence.text == "이거 봐");
        EXPECT_TRUE(parseAiExplainToon("word: Settings\ncontext_meaning: 设置\nin_sentence: true\nsentence: [[Settings]]\ntranslation: [[设置]]\nhighlight_in_translation: 设置", OcrHit{}, bareEcho));
        EXPECT_TRUE(bareEcho.ok && !bareEcho.hasSentence());
        OcrHit playUi; playUi.found = true; playUi.word = "Play"; playUi.sentence = "Play";
        EXPECT_TRUE(parseAiExplainToon("word: Play\nin_sentence: false\nsentence: null\ntranslation: [[播放]]\ncontext_meaning: null", playUi, promoUi));
        EXPECT_TRUE(promoUi.ok && !promoUi.hasSentence() && promoUi.contextMeaning == "播放");
    }

    checkParseAndGroundingTable();
}

void testHighlightReconciliationAndSpanInvariants() {
    // 1. parseHighlightMarkers & multilingual highlightWordInSentence (EN, ZH, TR DİRENÇLİ, AR, KO, TH unspaced)
    const std::string thaiWord = "เชื้อชาติ";
    const std::string thaiSent = "ความต่างของแต่ล่ะเชื้อชาติสุดๆ";

    struct HlRow { HighlightedText ht; const char* wantText; const char* wantHl; };
    const HlRow kHlRows[] = {
        { parseHighlightMarkers("樱花[[转瞬即逝]]的美。"), "樱花转瞬即逝的美。", "转瞬即逝" },
        { parseHighlightMarkers("The [[ ephemeral ]] beauty fades."), "The ephemeral beauty fades.", "ephemeral" },
        { parseHighlightMarkers("Their [[\"analytical,\"]] approach worked."), "Their \"analytical,\" approach worked.", "analytical" },
        { parseHighlightMarkers("网络已[[ 遍布 ]]各大城市。"), "网络已 遍布 各大城市。", "遍布" },
        { highlightWordInSentence("This is a \"non-interactive\" overlay.", " non-interactive "), "This is a \"non-interactive\" overlay.", "non-interactive" },
        { highlightWordInSentence("Tools facilitating rapid learning are helpful.", "facilitate"), "Tools facilitating rapid learning are helpful.", "facilitating" },
        { highlightWordInSentence("She went home early.", "go"), "She went home early.", "went" },
        { highlightWordInSentence("Aksiliğe rağmen dirençli kaldı.", "DİRENÇLİ"), "Aksiliğe rağmen dirençli kaldı.", "dirençli" },
        { highlightWordInSentence("我们在神经网络建模中取得了突破。", "神经网络"), "我们在神经网络建模中取得了突破。", "神经网络" },
        { highlightWordInSentence("يعتمد الذكاء الاصطناعي.", "الذكاء"), "يعتمد الذكاء الاصطناعي.", "الذكاء" },
        { highlightWordInSentence("지금은 조금 바빠요.", "지금"), "지금은 조금 바빠요.", "지금은" },
        { highlightWordInSentence(thaiSent, thaiWord), thaiSent.c_str(), thaiWord.c_str() }
    };
    for (const auto& r : kHlRows) {
        EXPECT_EQ(r.ht.text, std::string(r.wantText));
        EXPECT_EQ(r.ht.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(extractFirstHl(r.ht), std::string(r.wantHl));
        assertValidSpanList(r.ht.text, r.ht.highlights);
    }

    // 2. 10-row reconcileTranslationHighlight / parseAiExplainToon table (verified via assertValidHighlightAndAlignmentSpans)
    struct ReconcileRow {
        const char* word;
        const char* sent;
        size_t wordOff;
        const char* toon;
        const char* wantSentHl;
        const char* wantTransHl;
    };
    const std::string popSent = "Among synapses with the poorest population coupling, a second population was discovered.";
    const size_t secondPop = popSent.rfind("population");
    const std::string thaiToon =
        "word: " + thaiWord + "\ncontext_meaning: 种族；血统\nin_sentence: true\n"
        "sentence: ความต่างของแต่ล่ะ[[" + thaiWord + "]]สุดๆ\n"
        "translation: 不同[[种族]]之间的差异太夸张了。\nhighlight_in_translation: 种族";

    const ReconcileRow kRecRows[] = {
        { "task-outcome", "Synapses were functionally selective for task-outcome.", std::string::npos,
          "word: task-outcome\nsentence: Synapses were functionally selective for task-outcome.\ntranslation: 突触在功能上具有任务 - 结果的[[选择性]]。\nhighlight_in_translation: 选择性\ncontext_meaning: 任务 - 结果（此处指特定神经活动结果）",
          "task-outcome", "任务 - 结果" },
        { "task-outcome", "Synapses were functionally selective for task-outcome.", std::string::npos,
          "word: task-outcome\ncontext_meaning: 任务结果（与任务执行相关的结果）\nin_sentence: true\nsentence: Synapses were functionally selective for [[task-outcome]].\ntranslation: 突触在功能上具有任务 - 结果的[[选择性]]。\nhighlight_in_translation: 选择性",
          "task-outcome", "任务 - 结果" },
        { "ephemeral", "The ephemeral beauty fades within days.", std::string::npos,
          "word: ephemeral\ncontext_meaning: 转瞬即逝的（形容极其短暂）\nin_sentence: true\nsentence: The [[ephemeral]] beauty fades within days.\ntranslation: 这份美转瞬即逝，在几天内便会[[消逝]]。\nhighlight_in_translation: 消逝",
          "ephemeral", "转瞬即逝" },
        { "ephemeral", "The ephemeral beauty fades within days.", std::string::npos,
          "word: ephemeral\ncontext_meaning: 转瞬即逝的（形容极其短暂）\nin_sentence: true\nsentence: The [[ephemeral]] beauty fades within days.\ntranslation: 转瞬即逝的美在几天内便会[[消逝]]。\nhighlight_in_translation: 消逝",
          "ephemeral", "转瞬即逝的" },
        { "task-outcome", "Synapses were functionally selective for task-outcome.", std::string::npos,
          "word: task-outcome\ncontext_meaning: 任务 - 结果（此处指神经活动结果）\nin_sentence: true\nsentence: Synapses were functionally selective for [[task-outcome]].\ntranslation: 突触在功能上[[具有任务 - 结果的选择性]]。\nhighlight_in_translation: 具有任务 - 结果的选择性",
          "task-outcome", "任务 - 结果" },
        { "task-outcome", "Synapses were functionally selective for task-outcome.", std::string::npos,
          "word: task-outcome\ncontext_meaning: 任务结果\nin_sentence: true\nsentence: Synapses were functionally selective for [[task-outcome]].\ntranslation: 突触在功能上具有[[任务]] - [[结果]]的选择性。\nhighlight_in_translation: 任务 - 结果",
          "task-outcome", "任务 - 结果" },
        { "ubiquitous", "High-speed fiber networks have become ubiquitous across major cities.", std::string::npos,
          "word: ubiquitous\ncontext_meaning: 无所不在的；普遍存在的\nin_sentence: true\nsentence: High-speed fiber networks have become [[ubiquitous]] across major cities.\ntranslation: 高速光纤网络已[[遍布]]各大城市。\nhighlight_in_translation: 遍布",
          "ubiquitous", "遍布" },
        { "resilient", "She remained resilient despite the setback.", std::string::npos,
          "word: resilient\ncontext_meaning: dirençli; zorluklara karşı dayanıklı\nin_sentence: true\nsentence: She remained [[resilient]] despite the setback.\ntranslation: Aksiliğe rağmen dirençli [[kaldı]].\nhighlight_in_translation: dirençli",
          "resilient", "dirençli" },
        { "population", popSent.c_str(), secondPop,
          "word: population\ncontext_meaning: 群体；种群\nin_sentence: true\nsentence: Among synapses with the poorest population coupling, a second population was discovered.\ntranslation: 在群体耦合度最差的突触中，发现了第二组[[群体]]。\nhighlight_in_translation: 群体",
          "population", "群体" },
        { thaiWord.c_str(), thaiSent.c_str(), std::string::npos,
          thaiToon.c_str(),
          thaiWord.c_str(), "种族" }
    };
    for (const auto& r : kRecRows) {
        OcrHit hit;
        hit.found = true;
        hit.word = r.word;
        hit.sentence = r.sent;
        hit.hasSentenceContext = true;
        if (r.wordOff != std::string::npos) {
            hit.wordOffsetInSentence = r.wordOff;
            hit.wordLenInSentence = std::string(r.word).size();
        }
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainToon(r.toon, hit, res));
        EXPECT_EQ(res.translation.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(extractFirstHl(res.sentence), std::string(r.wantSentHl));
        EXPECT_EQ(extractFirstHl(res.translation), std::string(r.wantTransHl));
        if (r.wordOff != std::string::npos && !res.sentence.highlights.empty()) {
            EXPECT_EQ(res.sentence.highlights[0].start, r.wordOff);
        }
        assertValidHighlightAndAlignmentSpans(res.sentence, res.translation, res.alignments);
    }
}

void testBidirectionalWordAlignmentInvariants() {
    // 1. Table-driven resolveWordAlignments across scripts, discontinuous frames, overlapping CJK, Traditional/Simplified, & outliers
    struct AlignCase {
        const char* srcMarked;
        const char* trMarked;
        std::vector<std::pair<std::string, std::string>> rawPairs;
        std::vector<std::pair<const char*, const char*>> expectedMap;
        size_t exactCount; // 0 = don't pin exact total count
        bool allowExactTargetReuse;
    };
    const AlignCase kCases[] = {
        // Reversed EN -> ZH 1-to-1
        { "She remained [[resilient]] despite the setback.",
          "尽管遭遇挫折，她依然保持[[坚韧]]。",
          { { "She", "她" }, { "remained", "依然保持" }, { "resilient", "坚韧" }, { "despite", "尽管遭遇" }, { "the setback", "挫折" } },
          { { "She", "她" }, { "remained", "依然保持" }, { "resilient", "坚韧" }, { "despite", "尽管遭遇" }, { "the setback", "挫折" } },
          5, false },
        // Adjacent source coalescing ("She" + "remained" -> "kaldı") + whole-sentence bloated pair rejection
        { "She remained [[resilient]] despite the setback.",
          "Aksiliğe rağmen [[dirençli]] kaldı.",
          { { "She remained resilient despite the setback.", "Aksiliğe rağmen dirençli kaldı." },
            { "She", "kaldı." }, { "remained", "kaldı" }, { "[[resilient]]", "[[dirençli]]" }, { "the setback", "Aksiliğe" } },
          { { "She remained", "kaldı" }, { "resilient", "dirençli" }, { "the setback", "Aksiliğe" } },
          3, false },
        // Curly apostrophe, explicit ellipsis "在...中", overlapping CJK subtraction ("深远" inside "产生了深远影响"), particle trim, verbatim "12"
        { "In Japan’s 19th-century reforms, Confucianism deeply influenced 12 academies.",
          "在日本的19世纪改革中，儒家思想对12所书院产生了深远影响。",
          { { "In", "在...中" }, { "Japan's", "日本的" }, { "reforms", "改革" }, { "Confucianism", "儒家思想" },
            { "deeply", "深远" }, { "influenced", "产生了深远影响" }, { "academies", "书院们" } },
          { { "In", "在|中" }, { "Japan’s", "日本的" }, { "deeply", "深远" }, { "influenced", "产生了|影响" }, { "academies", "书院" }, { "12", "12" } },
          0, false },
        // Auxiliary overlap ("已经" / "已经变得"), leading "to " + reverse lemma ("to shaped" -> "shape"), 2-char particle ("新的" -> "新")
        { "New rules shape how teams have become faster.",
          "新规则塑造了团队已经变得更快的方式。",
          { { "New", "新的" }, { "rules", "规则" }, { "to shaped", "塑造了" }, { "have", "已经" }, { "become", "已经变得" }, { "faster", "更快" } },
          { { "New", "新" }, { "shape", "塑造了" }, { "have", "已经" }, { "become", "变得" } },
          0, false },
        // Traditional / Simplified Han variant fallback ("江户" -> "江戶", "时代" -> "時代")
        { "during the Edo period.",
          "在江戶時代。",
          { { "during", "在" }, { "Edo", "江户" }, { "period", "时代" } },
          { { "during", "在" }, { "Edo", "江戶" }, { "period", "時代" } },
          3, false },
        // Implicit discontinuous split target ("已经变得" split around "在各大城市")
        { "Networks have become ubiquitous across major cities.",
          "网络已经在各大城市变得无处不在。",
          { { "Networks", "网络" }, { "have become", "已经变得" }, { "ubiquitous", "无处不在" }, { "across", "在" }, { "major", "各大" }, { "cities", "城市" } },
          { { "have become", "已经|变得" }, { "ubiquitous", "无处不在" } },
          0, false },
        // Implicit discontinuous split source ("was discovered" split around "also")
        { "A new synapse was also discovered.",
          "一个新突触也被发现了。",
          { { "was discovered", "被发现了" }, { "also", "也" } },
          { { "was|discovered", "被发现了" }, { "also", "也" } },
          2, false },
        // Punctuation & multi-word clause outliers rejected while valid pairs survive
        { "A company that learned by tearing books apart has now torn out a page from what it was going to pass on.",
          "一家靠拆解书籍学习的公司，如今却从它原本要传承下去的内容里撕掉了一页。",
          { { "company", "，" }, { "！", "！" }, { "that learned by tearing books apart", "靠拆解书籍学习的" },
            { "company", "公司" }, { "torn out", "撕掉了" }, { "from what it was going to pass on", "从它原本要传承下去的内容里" }, { "pass on", "传承下去" } },
          { { "company", "公司" }, { "torn out", "撕掉了" }, { "pass on", "传承下去" } },
          3, false },
        // Adjacent Korean eojeols coalesce ("자기" + "식구" -> "자기 식구에게")
        { "자기 식구에게 주는 약이 다른 의사.",
          "给自家人的药区别对待的医生。",
          { { "자기", "自家人" }, { "식구", "自家人" } },
          { { "자기 식구에게", "自家人" } },
          1, false },
        // Distant Portuguese words sharing a target span must NEVER glue together into 2 sourceSpans
        { "Melhor parte dessa cena é que não é referência a quadrinho nenhum, é totalmente autoral do Sam Raimi.",
          "这一幕最精彩的地方在于它没有任何漫画参考，完全是山姆·雷米的原创。",
          { { "quadrinho", "原创" }, { "autoral", "原创" } },
          { { "quadrinho", "原创" }, { "autoral", "原创" } },
          2, true }
    };
    for (const auto& c : kCases) {
        const HighlightedText s = parseHighlightMarkers(c.srcMarked);
        const HighlightedText t = parseHighlightMarkers(c.trMarked);
        const auto aligns = resolveWordAlignments(s, t, c.rawPairs);
        assertValidHighlightAndAlignmentSpans(s, t, aligns, c.allowExactTargetReuse);
        if (c.exactCount > 0) EXPECT_EQ(aligns.size(), c.exactCount);
        for (const auto& kv : c.expectedMap) {
            EXPECT_EQ(findAlignedTarget(aligns, s.text, t.text, kv.first), std::string(kv.second));
        }
        if (c.allowExactTargetReuse) {
            for (const auto& a : aligns) EXPECT_EQ(a.sourceSpans.size(), static_cast<size_t>(1));
        }
    }

    // 2. Repeated-word neighbor disambiguation ("dog" x2), mergeAlignmentLists ("現在地" x2), trimmed-relPos rebase, & Arabic backfill
    {
        const HighlightedText dogSrc{ "The cat near the dog saw the dog.", {} };
        const HighlightedText dogTr{ "狗旁边的猫看到了狗。", {} };
        const auto dogAligns = resolveWordAlignments(dogSrc, dogTr, {
            { "cat", "猫" }, { "near", "旁边" }, { "dog", "狗" }, { "saw", "看到了" }, { "dog", "狗" }
        });
        assertValidHighlightAndAlignmentSpans(dogSrc, dogTr, dogAligns);
        EXPECT_EQ(dogAligns.size(), static_cast<size_t>(5));
        EXPECT_EQ(dogAligns[2].translationSpans[0].start, static_cast<size_t>(0));
        EXPECT_TRUE(dogAligns[4].translationSpans[0].start > dogAligns[3].translationSpans[0].start);

        const std::string noisyOcr = "Alice @alice · 3h The dog chased the dog. 12 45 890";
        OcrHit trimHit; trimHit.found = true; trimHit.word = "dog"; trimHit.sentence = noisyOcr;
        trimHit.wordOffsetInSentence = noisyOcr.rfind("dog"); trimHit.wordLenInSentence = 3; trimHit.hasSentenceContext = true;
        AiExplainResult trimRes;
        EXPECT_TRUE(parseAiExplainToon(
            "word: dog\ncontext_meaning: 狗\nin_sentence: true\nsentence: \"The dog chased\\nthe dog.\"\n"
            "translation: 这只狗追着那只[[狗]]。\nhighlight_in_translation: 狗\n"
            "alignments[3|]{i|s|t}:\n  1|dog|狗\n  2|chased|追着\n  3|dog|狗",
            trimHit, trimRes));
        assertValidHighlightAndAlignmentSpans(trimRes.sentence, trimRes.translation, trimRes.alignments);
        EXPECT_EQ(trimRes.sentence.text, std::string("The dog chased the dog."));
        EXPECT_EQ(trimRes.sentence.highlights[0].start, trimRes.sentence.text.rfind("dog"));

        const HighlightedText genSent = parseHighlightMarkers("「[[現在地]]」の英訳が「You are here」と見かける「現在地」表示。");
        const HighlightedText genTr = parseHighlightMarkers("把“[[当前位置]]”译成“You are here”的标识。");
        const auto seedAligns = resolveWordAlignments(genSent, genTr, { { "現在地", "当前位置" }, { "You are here", "You are here" } });
        const auto phase2Aligns = resolveWordAlignments(genSent, genTr, {
            { "現在地", "当前位置" }, { "英訳", "译成" }, { "You are here", "You are here" }, { "現在地", "当前位置" }, { "表示", "标识" }
        });
        const auto merged = mergeAlignmentLists(genSent.text, genTr.text, phase2Aligns, seedAligns);
        assertValidHighlightAndAlignmentSpans(genSent, genTr, merged, /*allowExactTargetReuse=*/true);
        const size_t secondGenzai = genSent.text.rfind("現在地");
        bool sawSecondGenzai = false;
        for (const auto& a : merged) {
            for (const auto& sp : a.sourceSpans) {
                if (sp.start == secondGenzai && !a.translationSpans.empty()) sawSecondGenzai = true;
            }
        }
        EXPECT_TRUE(sawSecondGenzai);

        const HighlightedText arSent = parseHighlightMarkers("يعتمد الذكاء [[الاصطناعي]] على نماذج.");
        HighlightedText arTr{ "人工智能依赖于模型。", {} };
        const auto arAligns = resolveWordAlignments(arSent, arTr, {
            { "الذكاء", "智能" }, { "الاصطناعي", "人工" }, { "نماذج", "模型" }
        }, false);
        EXPECT_TRUE(backfillTranslationHighlightFromAlignments(arSent, arTr, arAligns));
        assertValidHighlightAndAlignmentSpans(arSent, arTr, arAligns);
        EXPECT_EQ(extractFirstHl(arTr), std::string("人工"));
    }
}
