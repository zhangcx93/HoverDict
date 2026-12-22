#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "common/json_lite.h"
#include "common/types.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

#include <string>
#include <vector>

using namespace hoverdict;

namespace {

std::string extractFirstHl(const HighlightedText& ht) {
    if (ht.highlights.empty()) return {};
    const auto& sp = ht.highlights[0];
    return ht.text.substr(sp.start, sp.length);
}

} // namespace

void testHighlightAndLlmParsing() {
    auto hl = parseHighlightMarkers("\xE6\xA8\xB1\xE8\x8A\xB1[[\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D]]\xE7\x9A\x84\xE7\xBE\x8E\xE5\x9C\xA8\xE5\x87\xA0\xE5\xA4\xA9\xE5\x86\x85\xE4\xBE\xBF\xE4\xBC\x9A\xE6\xB6\x88\xE9\x80\x9D\xE3\x80\x82");
    EXPECT_EQ(hl.text, std::string("\xE6\xA8\xB1\xE8\x8A\xB1\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84\xE7\xBE\x8E\xE5\x9C\xA8\xE5\x87\xA0\xE5\xA4\xA9\xE5\x86\x85\xE4\xBE\xBF\xE4\xBC\x9A\xE6\xB6\x88\xE9\x80\x9D\xE3\x80\x82"));
    EXPECT_EQ(hl.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(extractFirstHl(hl), std::string("\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D"));

    auto enHl = highlightWordInSentence("The ephemeral beauty fades.", "ephemeral");
    EXPECT_EQ(enHl.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(extractFirstHl(enHl), std::string("ephemeral"));

    auto spacedEn = parseHighlightMarkers("The [[ ephemeral ]] beauty fades.");
    EXPECT_EQ(spacedEn.text, std::string("The ephemeral beauty fades."));
    EXPECT_EQ(extractFirstHl(spacedEn), std::string("ephemeral"));

    auto quotedEn = parseHighlightMarkers("Their [[\"analytical,\"]] approach worked.");
    EXPECT_EQ(extractFirstHl(quotedEn), std::string("analytical"));

    auto spacedZh = parseHighlightMarkers("\xE9\xAB\x98\xE9\x80\x9F\xE5\x85\x89\xE7\xBA\xA4\xE7\xBD\x91\xE7\xBB\x9C\xE5\xB7\xB2[[ \xE9\x81\x8D\xE5\xB8\x83 ]]\xE5\x90\x84\xE5\xA4\xA7\xE5\x9F\x8E\xE5\xB8\x82\xE3\x80\x82");
    EXPECT_EQ(extractFirstHl(spacedZh), std::string("\xE9\x81\x8D\xE5\xB8\x83"));

    auto hyphenEn = highlightWordInSentence("This is a \"non-interactive\" overlay.", " non-interactive ");
    EXPECT_EQ(extractFirstHl(hyphenEn), std::string("non-interactive"));

    std::string rawLlm = "<think>reasoning here</think>\n```json\n{\"word\":\"ephemeral\",\"translation\":\"[[短暂]]\"}\n```";
    JsonValue obj;
    EXPECT_TRUE(JsonValue::parse(extractJsonFromLlmOutput(rawLlm), obj));
    EXPECT_EQ(obj.get("word").asString(), std::string("ephemeral"));

    EXPECT_EQ(sanitizeAiWord("  \"[[Protenix]].\" "), std::string("Protenix"));
    EXPECT_EQ(sanitizeAiWord("C++"), std::string("C++"));
    EXPECT_EQ(sanitizeAiWord("non-interactive"), std::string("non-interactive"));
    EXPECT_EQ(sanitizeAiWord("machine learning"), std::string("machine learning"));
    EXPECT_EQ(sanitizeAiWord("This is a full sentence hallucination."), std::string(""));
    EXPECT_EQ(sanitizeAiWord("foo\nbar"), std::string(""));
    EXPECT_EQ(sanitizeAiWord("..."), std::string(""));

    DictEntry missingDict;
    DictEntry foundSimple; foundSimple.found = true; foundSimple.headword = "reader";
    DictEntry foundInflected; foundInflected.found = true; foundInflected.headword = "running"; foundInflected.lemma = "run";

    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("ififiPr", missingDict, "Protenix"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("facil", missingDict, "facilitate"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("reader", foundSimple, "render"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("protein", foundSimple, "Protenix"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("protenIx", missingDict, "Protenix"));
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("running", foundInflected, "run"));
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("Reader", foundSimple, "reader"));
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("reader", foundSimple, "The reader finished the book."));

    OcrHit badOcr; badOcr.found = true; badOcr.word = "ififiPr"; badOcr.sentence = "ififiPr";
    AiExplainResult protRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"Protenix","sentence":"源的Protenix之上。","translation":"源的[[Protenix]]之上。","highlight_in_translation":"Protenix","context_meaning":"科研模型平台"})",
        badOcr, protRes));
    EXPECT_EQ(protRes.word, std::string("Protenix"));
    EXPECT_EQ(extractFirstHl(protRes.sentence), std::string("Protenix"));

    AiExplainResult recoveredRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"ififiPr","sentence":"源的[[Protenix]]之上。","translation":"源的[[Protenix]]之上。","context_meaning":"科研模型平台"})",
        badOcr, recoveredRes));
    EXPECT_EQ(recoveredRes.word, std::string("Protenix"));

    OcrHit emptyOcr;
    AiExplainResult blankRes, blankNoteRes;
    EXPECT_TRUE(!parseAiExplainJson(R"({"word":"","sentence":"","translation":"","context_meaning":""})", emptyOcr, blankRes));
    EXPECT_TRUE(parseAiExplainJson(R"({"word":"","sentence":"","translation":"","context_meaning":"无可读单词"})", emptyOcr, blankNoteRes));
    EXPECT_EQ(blankNoteRes.word, std::string(""));

    EXPECT_EQ(extractFirstHl(highlightWordInSentence("Tools facilitating rapid learning are helpful.", "facilitate")), std::string("facilitating"));
    EXPECT_EQ(extractFirstHl(highlightWordInSentence("She went home early.", "go")), std::string("went"));

    OcrHit facilOcr; facilOcr.found = true; facilOcr.word = "facil"; facilOcr.sentence = "Tools facil rapid learning.";
    AiExplainResult facilRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"facilitate","sentence":"Tools facilitating rapid learning are helpful.","translation":"[[促进]]快速学习的工具很有用。","highlight_in_translation":"促进","context_meaning":"促进；使便利"})",
        facilOcr, facilRes));
    EXPECT_EQ(facilRes.word, std::string("facilitating"));

    OcrHit repreOcr; repreOcr.found = true; repreOcr.word = "repre"; repreOcr.sentence = "suggesting that repre change.";
    AiExplainResult reprLemRes, reprStemRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"representation","sentence":"suggesting that representations within L5 neurons could change.","translation":"表明 L5 神经元内部的[[表征]]可能发生变化。","highlight_in_translation":"表征","context_meaning":"神经表征"})",
        repreOcr, reprLemRes));
    EXPECT_EQ(reprLemRes.word, std::string("representations"));

    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"represent","sentence":"suggesting that representations within L5 neurons could change.","translation":"表明 L5 神经元内部的[[表征]]可能发生变化。","highlight_in_translation":"表征","context_meaning":"神经表征"})",
        repreOcr, reprStemRes));
    EXPECT_EQ(reprStemRes.word, std::string("representations"));

    DictEntry foundRepr; foundRepr.found = true; foundRepr.headword = "representations"; foundRepr.lemma = "representation";
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("representations", foundRepr, "represent",
        "suggesting that representations within L5 neurons could change."));
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("representations", foundRepr, "representation",
        "suggesting that representations within L5 neurons could change."));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("reader", foundSimple, "render",
        "The GPU can render frames smoothly."));

    // Spelling typo correction strict guards & JSON parsing
    DictEntry justiceDict; justiceDict.found = true; justiceDict.headword = "justice";
    DictEntry receiveDict; receiveDict.found = true; receiveDict.headword = "receive";
    DictEntry stericDict; stericDict.found = true; stericDict.headword = "steric";
    DictEntry staticDict; staticDict.found = true; staticDict.headword = "static";
    EXPECT_TRUE(isValidSpellingTypoCorrection("Juestic", missingDict, "Juestic", "justice", justiceDict));
    EXPECT_TRUE(isValidSpellingTypoCorrection("recieve", missingDict, "recieve", "receive", receiveDict));
    EXPECT_TRUE(!isValidSpellingTypoCorrection("steric", stericDict, "steric", "static", staticDict)); // Found in dict -> blocked!
    EXPECT_TRUE(!isValidSpellingTypoCorrection("Juestic", missingDict, "Juestic", "notawordxyz", missingDict)); // Target missing from dict -> blocked!
    EXPECT_TRUE(!isValidSpellingTypoCorrection("iGluSnFR3", missingDict, "iGluSnFR3", "justice", justiceDict)); // Code/numeric ID -> blocked!
    EXPECT_TRUE(!isValidSpellingTypoCorrection("CortexNet", missingDict, "CortexNet", "justice", justiceDict)); // Mixed-case ID -> blocked!
    EXPECT_TRUE(!isValidSpellingTypoCorrection("foo", missingDict, "Juestic", "justice", justiceDict)); // Mismatched OCR word -> blocked!
    EXPECT_TRUE(!isValidSpellingTypoCorrection("xyzabc", missingDict, "xyzabc", "justice", justiceDict)); // Edit distance too high -> blocked!

    OcrHit typoHit; typoHit.found = true; typoHit.word = "Juestic"; typoHit.hasSentenceContext = true;
    typoHit.sentence = "\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA4\xA7\xE5\x96\x8A Juestic\xEF\xBC\x81\xE8\xA2\xAB\xE8\xBD\xB0\xE4\xB8\x8B\xE5\x8E\xBB\xE4\xBA\x86\xE3\x80\x82";
    AiExplainResult typoRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"justice","typo_of":"Juestic","phonetic":"dʒʌstɪs","lemma":"","dict_def":"","context_meaning":"正义","in_sentence":true,"sentence":"大家大喊 [[Juestic]]！被轰下去了。","translation":"","highlight_in_translation":"","alignments":[]})",
        typoHit, typoRes));
    EXPECT_EQ(typoRes.word, std::string("justice"));
    EXPECT_EQ(typoRes.typoOf, std::string("Juestic"));
    EXPECT_EQ(extractFirstHl(typoRes.sentence), std::string("Juestic"));
    EXPECT_TRUE(typoRes.translation.text.empty());

    // Formal Main UI spelling typo resolution ('homeostacis' -> 'homeostasis') + stray typo rewrite in generated example
    DictEntry homeoDict; homeoDict.found = true; homeoDict.headword = "homeostasis"; homeoDict.phonetic = "ˌhəʊmiəʊˈsteɪsɪs";
    homeoDict.senses.push_back({ "n.", "\xE4\xBD\x93\xE5\x86\x85\xE5\xB9\xB3\xE8\xA1\xA1", "" });
    auto mockTypoLookup = [&](const std::string& w) -> DictEntry {
        std::string lo = toLowerAscii(w);
        if (lo == "homeostasis") return homeoDict;
        if (lo == "justice") return justiceDict;
        return DictEntry{};
    };
    {
        OcrHit mainHit; mainHit.word = "homeostacis"; mainHit.sentence = "";
        AiExplainResult mainAi;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"homeostasis","typo_of":"homeostacis","phonetic":"","lemma":"","dict_def":"","context_meaning":"体内平衡；稳态","sentence":"The human body maintains [[homeostasis]] carefully.","translation":"人体谨慎地维持[[稳态]]。","highlight_in_translation":"稳态","alignments":[{"s":"body","t":"人体"},{"s":"maintains","t":"维持"},{"s":"homeostasis","t":"稳态"}]})",
            mainHit, mainAi));
        EXPECT_EQ(mainAi.word, std::string("homeostasis"));
        EXPECT_EQ(mainAi.typoOf, std::string("homeostacis"));
        EXPECT_EQ(extractFirstHl(mainAi.sentence), std::string("homeostasis"));
        EXPECT_EQ(extractFirstHl(mainAi.translation), std::string("\xE7\xA8\xB3\xE6\x80\x81"));

        // Even if an LLM accidentally kept 'homeostacis' inside a generated example sentence,
        // resolveSpellingTypoCorrection(rewriteGeneratedSentence=true) sanitizes it to 'homeostasis'!
        AiExplainResult strayAi = mainAi;
        strayAi.sentence = highlightWordInSentence("The human body maintains homeostacis carefully.", "homeostacis");
        strayAi.alignments = resolveWordAlignments(strayAi.sentence, strayAi.translation,
            { { "body", "\xE4\xBA\xBA\xE4\xBD\x93" }, { "maintains", "\xE7\xBB\xB4\xE6\x8C\x81" }, { "homeostacis", "\xE7\xA8\xB3\xE6\x80\x81" } });
        TypoResolutionResult resolved = resolveSpellingTypoCorrection(
            "homeostacis", &missingDict, strayAi, "Simplified Chinese", mockTypoLookup, true);
        EXPECT_TRUE(resolved.applied);
        EXPECT_EQ(resolved.originalTypo, std::string("homeostacis"));
        EXPECT_EQ(resolved.correctedWord, std::string("homeostasis"));
        EXPECT_EQ(resolved.correctedDict.typoOriginal, std::string("homeostacis"));
        EXPECT_EQ(strayAi.word, std::string("homeostasis"));
        EXPECT_TRUE(strayAi.sentence.text.find("homeostacis") == std::string::npos);
        EXPECT_TRUE(strayAi.sentence.text.find("homeostasis") != std::string::npos);
        EXPECT_EQ(extractFirstHl(strayAi.sentence), std::string("homeostasis"));
        EXPECT_EQ(strayAi.alignments.size(), static_cast<size_t>(3));
    }

    // Same-language sentence translation suppression detection
    EXPECT_TRUE(sentenceMatchesTargetLanguage(
        "\xE4\xB8\x8D\xE7\x9F\xA5\xE9\x81\x93\xE6\x80\x8E\xE4\xB9\x88\xE6\x89\xBE\xE6\x9D\xA5\xE7\x9A\x84\xEF\xBC\x8C\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA4\xA7\xE5\x96\x8A Juestic\xEF\xBC\x81\xE8\xA2\xAB\xE8\xBD\xB0\xE4\xB8\x8B\xE5\x8E\xBB\xE4\xBA\x86\xE3\x80\x82",
        "Simplified Chinese"));
    EXPECT_TRUE(sentenceMatchesTargetLanguage(
        "\xE8\xBF\x99\xE6\xAE\xB5\xE5\x8E\x86\xE5\x8F\xB2\xE4\xB9\x9F\xE9\x80\x9A\xE8\xBF\x87\xE8\x91\x97\xE5\x90\x8D\xE7\x9A\x84\xE3\x80\x8A" "Bayeux Tapestry\xE3\x80\x8B\xE6\xB5\x81\xE4\xBC\xA0\xE8\x87\xB3\xE4\xBB\x8A\xE3\x80\x82",
        "Simplified Chinese"));
    EXPECT_TRUE(!sentenceMatchesTargetLanguage("The ephemeral beauty of cherry blossoms fades within days.", "Simplified Chinese"));
    EXPECT_TRUE(!sentenceMatchesTargetLanguage("result = dictMgr_.compute_\xE6\xA2\xAF\xE5\xBA\xA6(loss_tensor);", "Simplified Chinese"));
    EXPECT_TRUE(sentenceMatchesTargetLanguage("The ephemeral beauty of cherry blossoms fades within days.", "English"));
    EXPECT_TRUE(!sentenceMatchesTargetLanguage("\xE6\xB7\xB1\xE5\xBA\xA6\xE5\xAD\xA6\xE4\xB9\xA0\xE4\xB8\xAD\xE7\x9A\x84\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1\xE5\xA4\xA7\xE5\xB9\x85\xE6\x8F\x90\xE5\x8D\x87\xE4\xBA\x86\xE7\xBF\xBB\xE8\xAF\x91\xE8\xB4\xA8\xE9\x87\x8F\xE3\x80\x82", "English"));
    EXPECT_TRUE(!sentenceMatchesTargetLanguage("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xE3\x81\xA7\xE3\x81\x99\xE3\x80\x82", "Simplified Chinese"));
    EXPECT_TRUE(sentenceMatchesTargetLanguage("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xE3\x81\xA7\xE3\x81\x99\xE3\x80\x82", "Japanese"));
    EXPECT_TRUE(sentenceMatchesTargetLanguage("Modern yapay zeka algoritmalar\xC4\xB1 h\xC4\xB1zla \xC3\xA7\xC3\xB6z\xC3\xBCmleyebilir.", "Turkish"));
    EXPECT_TRUE(!sentenceMatchesTargetLanguage("Modern yapay zeka algoritmalar\xC4\xB1 h\xC4\xB1zla \xC3\xA7\xC3\xB6z\xC3\xBCmleyebilir.", "English"));
    EXPECT_TRUE(sentenceMatchesTargetLanguage("Bonjour le monde entier.", "French", "Bonjour le monde entier."));
}

void testMultilingualAiParsingAndHighlighting() {
    auto trHl = highlightWordInSentence("Aksili\xC4\x9F" "e ra\xC4\x9Fmen diren\xC3\xA7li kald\xC4\xB1.", "D\xC4\xB0REN\xC3\x87L\xC4\xB0");
    EXPECT_EQ(extractFirstHl(trHl), std::string("diren\xC3\xA7li"));

    auto zhHl = highlightWordInSentence("\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1\xE4\xB8\xAD\xE5\x8F\x96\xE5\xBE\x97\xE4\xBA\x86\xE7\xAA\x81\xE7\xA0\xB4\xE3\x80\x82",
                                        "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C");
    EXPECT_EQ(extractFirstHl(zhHl), std::string("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C"));

    auto arHl = highlightWordInSentence("\xD9\x8A\xD8\xB9\xD8\xAA\xD9\x85\xD8\xAF \xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1 \xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A.",
                                        "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1");
    EXPECT_EQ(arHl.highlights.size(), static_cast<size_t>(1));

    DictEntry missing;
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("\xE7\xA5\x9E", missing,
                                               "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C",
                                               "\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1\xE4\xB8\xAD\xE3\x80\x82"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("cozumleme", missing,
                                               "\xC3\xA7\xC3\xB6z\xC3\xBCmleme",
                                               "Bu algoritma \xC3\xA7\xC3\xB6z\xC3\xBCmleme yapar."));

    OcrHit enHit; enHit.found = true; enHit.word = "resilient"; enHit.sentence = "She remained resilient despite the setback.";
    AiExplainResult trRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"resilient","sentence":"She remained resilient despite the setback.","translation":"Aksiliğe rağmen dirençli kaldı.","highlight_in_translation":"","context_meaning":"dirençli; zorluklara karşı dayanıklı"})",
        enHit, trRes));
    EXPECT_TRUE(trRes.ok);
    EXPECT_EQ(extractFirstHl(trRes.translation), std::string("diren\xC3\xA7li"));

    // LLM dictionary gap-filling: parsing phonetic/lemma/dict_def + merging without overwriting offline data
    {
        // 1) Chinese numbered pinyin slipped from LLM is auto-converted to proper tone marks
        OcrHit zhHit; zhHit.found = true; zhHit.word = "\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B";
        AiExplainResult zhAi;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"大模型","phonetic":"da4 mo2 xing2","lemma":"","dict_def":"n. large model; large language model","context_meaning":"large language model","in_sentence":false,"sentence":"","translation":"","highlight_in_translation":""})",
            zhHit, zhAi));
        EXPECT_EQ(zhAi.phonetic, std::string("d\xC3\xA0 m\xC3\xB3 x\xC3\xADng"));
        EXPECT_EQ(formatPhoneticForDisplay(zhAi.word, zhAi.phonetic), std::string("d\xC3\xA0 m\xC3\xB3 x\xC3\xADng"));

        DictEntry missingZh;
        missingZh.headword = missingZh.queriedWord = zhAi.word;
        EXPECT_TRUE(applyAiDictionaryGaps(missingZh, zhAi, "English"));
        EXPECT_TRUE(!missingZh.found && missingZh.aiFilledPhonetic && missingZh.aiFilledSenses);
        EXPECT_EQ(missingZh.phonetic, std::string("d\xC3\xA0 m\xC3\xB3 x\xC3\xADng"));
        EXPECT_TRUE(!missingZh.senses.empty() && missingZh.senses[0].pos == "n.");

        // 2) Existing offline dict entry missing phonetic (e.g. ECDICT neuroplasticity or FreeDict)
        DictEntry noPhDict;
        noPhDict.found = true;
        noPhDict.headword = "neuroplasticity";
        noPhDict.source = "ECDICT";
        noPhDict.senses.push_back({ "n.", "\xE7\xA5\x9E\xE7\xBB\x8F\xE5\x8F\xAF\xE5\xA1\x91\xE6\x80\xA7", "" });

        AiExplainResult npAi;
        npAi.ok = true;
        npAi.word = "neuroplasticity";
        npAi.phonetic = "/\xCB\x8Cnj\xCA\x8A\xC9\x99r\xC9\x99\xCA\x8Apl\xC3\xA6\xCB\x88st\xC9\xAAs\xC9\x99ti/";
        npAi.dictDef = "n. should not overwrite offline senses";
        EXPECT_TRUE(applyAiDictionaryGaps(noPhDict, npAi, "Simplified Chinese"));
        EXPECT_TRUE(noPhDict.found && noPhDict.aiFilledPhonetic && !noPhDict.aiFilledSenses);
        EXPECT_EQ(formatPhoneticForDisplay(noPhDict.headword, noPhDict.phonetic),
                  std::string("/\xCB\x8Cnj\xCA\x8A\xC9\x99r\xC9\x99\xCA\x8Apl\xC3\xA6\xCB\x88st\xC9\xAAs\xC9\x99ti/"));
        EXPECT_EQ(noPhDict.senses.size(), static_cast<size_t>(1));
        EXPECT_EQ(noPhDict.senses[0].zh, std::string("\xE7\xA5\x9E\xE7\xBB\x8F\xE5\x8F\xAF\xE5\xA1\x91\xE6\x80\xA7"));

        // 3) Existing offline dict entry with complete phonetic & senses is NOT overwritten
        DictEntry completeDict = noPhDict;
        completeDict.aiFilledPhonetic = false;
        AiExplainResult otherAi = npAi;
        otherAi.phonetic = "fake";
        EXPECT_TRUE(!applyAiDictionaryGaps(completeDict, otherAi, "Simplified Chinese"));
        EXPECT_TRUE(!completeDict.aiFilledPhonetic);

        // 4) Inflected foreign word (Turkish) missing offline -> LLM lemma resolves base in local dict + keeps surface IPA
        DictEntry trMissing;
        trMissing.headword = trMissing.queriedWord = "algoritmalar\xC4\xB1";
        AiExplainResult trAi;
        trAi.ok = true;
        trAi.word = "algoritmalar\xC4\xB1";
        trAi.phonetic = "al\xC9\xA1o\xC9\xBEitma\xCB\x88la\xC9\xBE\xC9\xAF";
        trAi.lemma = "algoritma";
        trAi.dictDef = "n. algorithms";
        auto mockLookup = [](const std::string& w) -> DictEntry {
            DictEntry d;
            if (w == "algoritma") {
                d.found = true;
                d.headword = "algoritma";
                d.source = "FreeDict TR-EN";
                d.senses.push_back({ "n.", "algorithm", "" });
            }
            return d;
        };
        EXPECT_TRUE(applyAiDictionaryGaps(trMissing, trAi, "English", mockLookup));
        EXPECT_TRUE(trMissing.found && !trMissing.aiFilledSenses && trMissing.aiFilledPhonetic);
        EXPECT_EQ(trMissing.lemma, std::string("algoritma"));
        EXPECT_EQ(trMissing.senses[0].zh, std::string("algorithm"));
        EXPECT_EQ(formatPhoneticForDisplay(trMissing.headword, trMissing.phonetic),
                  std::string("/al\xC9\xA1o\xC9\xBEitma\xCB\x88la\xC9\xBE\xC9\xAF/"));

        // 5) Deduplicate redundant POS-less dict_def identical to context_meaning
        DictEntry dedupEntry;
        dedupEntry.headword = "Protenix";
        AiExplainResult dedupAi;
        dedupAi.ok = true;
        dedupAi.word = "Protenix";
        dedupAi.dictDef = "protein structure prediction model";
        dedupAi.contextMeaning = "protein structure prediction model (open-source framework)";
        EXPECT_TRUE(!applyAiDictionaryGaps(dedupEntry, dedupAi, "English"));
        EXPECT_TRUE(dedupEntry.senses.empty());

        // 6) Alphanumeric scientific identifiers (e.g. iGluSnFR3) ignore spurious spelled-out phonetic
        DictEntry codeEntry;
        codeEntry.headword = "iGluSnFR3";
        AiExplainResult codeAi;
        codeAi.ok = true;
        codeAi.word = "iGluSnFR3";
        codeAi.phonetic = "a\xC9\xAA glu\xCB\x90 \xC9\x9Bs \xC9\x9Bn \xC9\x9B""f \xCB\x88ri\xCB\x90";
        EXPECT_TRUE(!applyAiDictionaryGaps(codeEntry, codeAi, "Simplified Chinese"));
        EXPECT_TRUE(codeEntry.phonetic.empty());
    }
}

void testContextualUiAndNonSentenceHandling() {
    EXPECT_TRUE(!textLooksLikeSentenceContext("Play", "Play"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Play.", "Play"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("New Game", "Game"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Load Game", "Load"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Adobe Acrobat", "Acrobat"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Pull requests", "Pull"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Add to Queue", "Queue"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("File Edit View Selection Go Run Terminal Help", "Run"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Continue Play Load Game Settings Quit", "Play"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB8\xB8\xE6\x88\x8F", "\xE5\xBC\x80\xE5\xA7\x8B"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("\xE4\xBF\x9D\xE5\xAD\x98\xE5\x88\xB0\xE6\xA1\x8C\xE9\x9D\xA2", "\xE6\xA1\x8C\xE9\x9D\xA2"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1", "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C"));
    EXPECT_TRUE(textLooksLikeSentenceContext("\xE4\xB8\x8D\xE6\x83\xB3\xE9\x97\xBB\xE6\xB1\xBD\xE8\xBD\xA6\xE8\x87\xAD\xE5\x91\xB3", "\xE9\x97\xBB"));

    // Misread single CJK look-alike (闫 -> 闻) in a short unpunctuated Chinese chat sentence must replace headword & keep sentence
    {
        DictEntry yanDict;
        yanDict.found = true;
        yanDict.headword = "\xE9\x97\xAB";
        OcrHit misHit;
        misHit.found = true;
        misHit.word = "\xE9\x97\xAB";
        misHit.isProvisionalCjkChar = true;
        misHit.sentence = "\xE4\xB8\x8D\xE6\x83\xB3\xE9\x97\xAB\xE6\xB1\xBD\xE8\xBD\xA6\xE5\x91\xB3";
        AiExplainResult fixedRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"闻","phonetic":"wén","lemma":"","dict_def":"","context_meaning":"嗅；用鼻子感受气味","in_sentence":true,"sentence":"不想[[闻]]汽车臭味","translation":"不想[[嗅到]]汽车里的臭味","highlight_in_translation":"嗅到"})",
            misHit, fixedRes));
        EXPECT_EQ(fixedRes.word, std::string("\xE9\x97\xBB"));
        EXPECT_TRUE(fixedRes.hasSentence());
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord(misHit.word, yanDict, fixedRes.word, fixedRes.sentence.text));
    }

    EXPECT_TRUE(textLooksLikeSentenceContext("The ephemeral beauty fades.", "ephemeral"));
    EXPECT_TRUE(textLooksLikeSentenceContext("Press F to interact with the merchant.", "interact"));
    EXPECT_TRUE(textLooksLikeSentenceContext("Save changes?", "Save"));
    EXPECT_TRUE(textLooksLikeSentenceContext("that representations work.", "representations"));
    EXPECT_TRUE(textLooksLikeSentenceContext("\xE6\xBA\x90\xE7\x9A\x84Protenix\xE4\xB9\x8B\xE4\xB8\x8A\xE3\x80\x82", "Protenix"));
    EXPECT_TRUE(textLooksLikeSentenceContext("result = dictMgr_.compute_gradient(loss_tensor);", "gradient"));
    EXPECT_TRUE(textLooksLikeSentenceContext("L(\xCE\xB8) = \xCE\xA3_i \xCE\xB1_i log p(y_i|x_i) defines the regularized objective.", "regularized"));
    EXPECT_TRUE(textLooksLikeSentenceContext("\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1 \xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A \xD9\x8A\xD8\xBA\xD9\x8A\xD8\xB1 \xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85.", "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1"));
    EXPECT_TRUE(textLooksLikeSentenceContext("PRESS F TO INTERACT", "INTERACT"));

    {
        std::vector<OcrLineBox> menuLines = {
            { "ELDEN RING", { { "ELDEN", { 120, 80, 220, 120 } }, { "RING", { 232, 80, 310, 120 } } }, { 120, 80, 310, 120 } },
            { "Continue",   { { "Continue", { 140, 180, 230, 204 } } }, { 140, 180, 230, 204 } },
            { "Play",       { { "Play", { 140, 224, 195, 248 } } }, { 140, 224, 195, 248 } },
            { "Load Game",  { { "Load", { 140, 268, 192, 292 } }, { "Game", { 200, 268, 258, 292 } } }, { 140, 268, 258, 292 } },
            { "Settings",   { { "Settings", { 140, 312, 224, 336 } } }, { 140, 312, 224, 336 } },
            { "Quit",       { { "Quit", { 140, 356, 188, 380 } } }, { 140, 356, 188, 380 } }
        };
        OcrHit menuHit = extractHoveredWordAndSentence(menuLines, 165, 236, 96);
        EXPECT_TRUE(menuHit.found && !menuHit.hasSentenceContext);
        EXPECT_EQ(menuHit.word, std::string("Play"));
        EXPECT_EQ(menuHit.sentence, std::string("Play"));
        EXPECT_TRUE(menuHit.nearbyUiTexts.size() >= 3);
        bool sawContinue = false, sawSettings = false;
        for (const auto& s : menuHit.nearbyUiTexts) {
            if (s.find("Continue") != std::string::npos) sawContinue = true;
            if (s.find("Settings") != std::string::npos) sawSettings = true;
        }
        EXPECT_TRUE(sawContinue && sawSettings);
    }

    {
        ScreenContext desk;
        desk.surfaceKind = "desktop";
        desk.windowTitle = "Windows Desktop";
        desk.processName = "explorer.exe";
        std::string df = formatScreenContextForPrompt(&desk, { "Adobe Acrobat", "Recycle Bin" });
        EXPECT_TRUE(df.find("Windows Desktop") != std::string::npos && df.find("Adobe Acrobat") != std::string::npos);

        ScreenContext game;
        game.surfaceKind = "fullscreen";
        game.windowTitle = "Elden Ring";
        game.processName = "eldenring.exe";
        std::string gf = formatScreenContextForPrompt(&game, { "Continue", "Load Game", "Settings" });
        EXPECT_TRUE(gf.find("Fullscreen app") != std::string::npos && gf.find("Elden Ring") != std::string::npos &&
                    gf.find("eldenring.exe") != std::string::npos && gf.find("Load Game") != std::string::npos);
    }

    {
        OcrHit uiHit; uiHit.found = true; uiHit.word = "Play"; uiHit.sentence = "Play"; uiHit.hasSentenceContext = false;
        AiExplainResult gameRes, leakRes, promoRes, echoRes;

        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":false,"sentence":"","translation":"","highlight_in_translation":"","context_meaning":"开始游戏（游戏主菜单中的启动按钮）"})",
            uiHit, gameRes));
        EXPECT_TRUE(gameRes.ok && !gameRes.hasSentence() && gameRes.sentence.text.empty() && gameRes.translation.text.empty());
        EXPECT_EQ(gameRes.word, std::string("Play"));
        EXPECT_TRUE(gameRes.contextMeaning.find("\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB8\xB8\xE6\x88\x8F") != std::string::npos);

        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":false,"sentence":"Play","translation":"[[播放]]","context_meaning":"播放（音乐播放器中的播放控制按钮）"})",
            uiHit, leakRes));
        EXPECT_TRUE(leakRes.ok && !leakRes.hasSentence() && leakRes.contextMeaning.find("\xE6\x92\xAD\xE6\x94\xBE") != std::string::npos);

        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":false,"sentence":"","translation":"[[播放]]","context_meaning":""})",
            uiHit, promoRes));
        EXPECT_TRUE(promoRes.ok && !promoRes.hasSentence());
        EXPECT_EQ(promoRes.contextMeaning, std::string("\xE6\x92\xAD\xE6\x94\xBE"));

        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":true,"sentence":"Play","translation":"[[开始游戏]]","context_meaning":"开始游戏（游戏主菜单按钮）"})",
            uiHit, echoRes));
        EXPECT_TRUE(echoRes.ok && !echoRes.hasSentence());

        OcrHit loadHit; loadHit.found = true; loadHit.word = "Load"; loadHit.sentence = "Load Game"; loadHit.hasSentenceContext = false;
        AiExplainResult btnRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Load","in_sentence":false,"sentence":"Load Game","translation":"[[加载]]游戏","context_meaning":"加载游戏存档"})",
            loadHit, btnRes));
        EXPECT_TRUE(btnRes.ok && !btnRes.hasSentence());

        OcrHit proseHit; proseHit.found = true; proseHit.word = "Play"; proseHit.sentence = "Press Play to start a new campaign."; proseHit.hasSentenceContext = true;
        AiExplainResult sentRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":true,"sentence":"Press Play to start a new campaign.","translation":"按下[[开始游戏]]以开启新战役。","highlight_in_translation":"开始游戏","context_meaning":"开始游戏（此处指启动新战役的按钮）"})",
            proseHit, sentRes));
        EXPECT_TRUE(sentRes.ok && sentRes.hasSentence());
        EXPECT_EQ(sentRes.sentence.text, std::string("Press Play to start a new campaign."));
        EXPECT_EQ(sentRes.translation.highlights.size(), static_cast<size_t>(1));
    }
}

void testHighlightReconciliationGeneralFix() {
    auto parseCase = [](const std::string& word, const std::string& sent, const std::string& json) {
        OcrHit hit; hit.found = true; hit.word = word; hit.sentence = sent; hit.hasSentenceContext = true;
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(json, hit, res));
        return res;
    };

    {
        auto res = parseCase("task-outcome",
            "Surprisingly, among synapses with the poorest population coupling, a second population of coactive synapses was discovered that was also associated with tuft spikes and functionally selective for task-outcome.",
            R"({"word":"task-outcome","sentence":"Surprisingly, among synapses with the poorest population coupling, a second population of coactive synapses was discovered that was also associated with tuft spikes and functionally selective for task-outcome.","translation":"令人惊讶的是，在具有最差群体耦合度的突触中，发现了一个第二组协同突触，该突触也与树突棘相关，并且在功能上具有任务 - 结果的[[选择性]]。","highlight_in_translation":"选择性","context_meaning":"任务 - 结果（此处指与特定任务执行相关的神经活动结果）"})");
        EXPECT_TRUE(res.ok && res.hasSentence());
        EXPECT_EQ(extractFirstHl(res.sentence), std::string("task-outcome"));
        EXPECT_EQ(extractFirstHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
    }

    {
        auto res = parseCase("task-outcome", "Synapses were functionally selective for task-outcome.",
            R"({"word":"task-outcome","context_meaning":"任务结果（与任务执行相关的结果）","in_sentence":true,"sentence":"Synapses were functionally selective for [[task-outcome]].","translation":"突触在功能上具有任务 - 结果的[[选择性]]。","highlight_in_translation":"选择性"})");
        EXPECT_EQ(extractFirstHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
    }

    {
        auto res1 = parseCase("ephemeral", "The ephemeral beauty fades within days.",
            R"({"word":"ephemeral","context_meaning":"转瞬即逝的（形容极其短暂）","in_sentence":true,"sentence":"The [[ephemeral]] beauty fades within days.","translation":"这份美转瞬即逝，在几天内便会[[消逝]]。","highlight_in_translation":"消逝"})");
        EXPECT_EQ(extractFirstHl(res1.translation), std::string("\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D"));

        auto res2 = parseCase("ephemeral", "The ephemeral beauty fades within days.",
            R"({"word":"ephemeral","context_meaning":"转瞬即逝的（形容极其短暂）","in_sentence":true,"sentence":"The [[ephemeral]] beauty fades within days.","translation":"转瞬即逝的美在几天内便会[[消逝]]。","highlight_in_translation":"消逝"})");
        EXPECT_EQ(extractFirstHl(res2.translation), std::string("\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84"));
    }

    {
        auto res = parseCase("task-outcome", "Synapses were functionally selective for task-outcome.",
            R"({"word":"task-outcome","context_meaning":"任务 - 结果（此处指神经活动结果）","in_sentence":true,"sentence":"Synapses were functionally selective for [[task-outcome]].","translation":"突触在功能上[[具有任务 - 结果的选择性]]。","highlight_in_translation":"具有任务 - 结果的选择性"})");
        EXPECT_EQ(extractFirstHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
    }

    {
        auto res = parseCase("task-outcome", "Synapses were functionally selective for task-outcome.",
            R"({"word":"task-outcome","context_meaning":"任务结果","in_sentence":true,"sentence":"Synapses were functionally selective for [[task-outcome]].","translation":"突触在功能上具有[[任务]] - [[结果]]的选择性。","highlight_in_translation":"任务 - 结果"})");
        EXPECT_EQ(res.translation.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(extractFirstHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
    }

    {
        auto res = parseCase("ubiquitous", "High-speed fiber networks have become ubiquitous across major cities.",
            R"({"word":"ubiquitous","context_meaning":"无所不在的；普遍存在的（此处指高速光纤网络已广泛覆盖各大城市）","in_sentence":true,"sentence":"High-speed fiber networks have become [[ubiquitous]] across major cities.","translation":"高速光纤网络已[[遍布]]各大城市。","highlight_in_translation":"遍布"})");
        EXPECT_EQ(extractFirstHl(res.translation), std::string("\xE9\x81\x8D\xE5\xB8\x83"));
    }

    {
        auto res = parseCase("resilient", "She remained resilient despite the setback.",
            R"({"word":"resilient","context_meaning":"dirençli; zorluklara karşı dayanıklı","in_sentence":true,"sentence":"She remained [[resilient]] despite the setback.","translation":"Aksiliğe rağmen dirençli [[kaldı]].","highlight_in_translation":"dirençli"})");
        EXPECT_EQ(extractFirstHl(res.translation), std::string("diren\xC3\xA7li"));
    }

    {
        std::string s = "Among synapses with the poorest population coupling, a second population was discovered.";
        size_t secondPos = s.rfind("population");
        OcrHit hit; hit.found = true; hit.word = "population"; hit.sentence = s;
        hit.wordOffsetInSentence = secondPos; hit.wordLenInSentence = 10; hit.hasSentenceContext = true;
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"population","context_meaning":"群体；种群","in_sentence":true,"sentence":"Among synapses with the poorest population coupling, a second population was discovered.","translation":"在群体耦合度最差的突触中，发现了第二组[[群体]]。","highlight_in_translation":"群体"})",
            hit, res));
        EXPECT_EQ(res.sentence.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(res.sentence.highlights[0].start, secondPos);
    }
}

void testBidirectionalWordAlignments() {
    auto sliceSpans = [](const std::string& text, const std::vector<TextSpan>& spans) {
        std::string out;
        for (const auto& sp : spans) {
            if (!out.empty()) out += "|";
            out += text.substr(sp.start, sp.length);
        }
        return out;
    };

    // 1) Standard EN -> ZH sentence with reversed word order & full 1-to-1 alignment map
    {
        OcrHit hit; hit.found = true; hit.word = "resilient"; hit.hasSentenceContext = true;
        hit.sentence = "She remained resilient despite the setback.";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"resilient","phonetic":"rɪˈzɪliənt","lemma":"","dict_def":"","context_meaning":"坚韧的","in_sentence":true,"sentence":"She remained [[resilient]] despite the setback.","translation":"尽管遭遇挫折，她依然保持[[坚韧]]。","highlight_in_translation":"坚韧","alignments":[{"s":"She","t":"她"},{"s":"remained","t":"依然保持"},{"s":"resilient","t":"坚韧"},{"s":"despite","t":"尽管遭遇"},{"s":"the setback","t":"挫折"}]})",
            hit, res));
        EXPECT_TRUE(res.ok && res.hasSentence());
        EXPECT_EQ(res.alignments.size(), static_cast<size_t>(5));
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[0].sourceSpans), std::string("She"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[0].translationSpans), std::string("\xE5\xA5\xB9"));
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[1].sourceSpans), std::string("remained"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[1].translationSpans), std::string("\xE4\xBE\x9D\xE7\x84\xB6\xE4\xBF\x9D\xE6\x8C\x81"));
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[2].sourceSpans), std::string("resilient"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[2].translationSpans), std::string("\xE5\x9D\x9A\xE9\x9F\xA7"));
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[3].sourceSpans), std::string("despite"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[3].translationSpans), std::string("\xE5\xB0\xBD\xE7\xAE\xA1\xE9\x81\xAD\xE9\x81\x87"));
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[4].sourceSpans), std::string("the setback"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[4].translationSpans), std::string("\xE6\x8C\xAB\xE6\x8A\x98"));
    }

    // 2) Repeated words with local reordering ("near the dog" -> "狗旁边", "saw the dog" -> "看到了狗")
    {
        HighlightedText src{ "The cat near the dog saw the dog.", {} };
        HighlightedText tr{ "\xE7\x8B\x97\xE6\x97\x81\xE8\xBE\xB9\xE7\x9A\x84\xE7\x8C\xAB\xE7\x9C\x8B\xE5\x88\xB0\xE4\xBA\x86\xE7\x8B\x97\xE3\x80\x82", {} };
        auto aligns = resolveWordAlignments(src, tr, {
            { "cat", "\xE7\x8C\xAB" },
            { "near", "\xE6\x97\x81\xE8\xBE\xB9" },
            { "dog", "\xE7\x8B\x97" },
            { "saw", "\xE7\x9C\x8B\xE5\x88\xB0\xE4\xBA\x86" },
            { "dog", "\xE7\x8B\x97" }
        });
        EXPECT_EQ(aligns.size(), static_cast<size_t>(5));
        // First "dog" (index 2 in source order) must map to the FIRST "狗" (byte 0),
        // and second "dog" (index 4) must map to the SECOND "狗" (near the end)!
        EXPECT_EQ(sliceSpans(src.text, aligns[2].sourceSpans), std::string("dog"));
        EXPECT_EQ(aligns[2].translationSpans[0].start, static_cast<size_t>(0));
        EXPECT_EQ(sliceSpans(src.text, aligns[4].sourceSpans), std::string("dog"));
        EXPECT_TRUE(aligns[4].translationSpans[0].start > aligns[3].translationSpans[0].start);
    }

    // 3) Many-to-one merging & coalescing + alternative JSON key names + stray markers/punctuation + bloated pair rejection
    {
        OcrHit hit; hit.found = true; hit.word = "resilient"; hit.hasSentenceContext = true;
        hit.sentence = "She remained resilient despite the setback.";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"resilient","context_meaning":"dirençli","in_sentence":true,"sentence":"She remained [[resilient]] despite the setback.","translation":"Aksiliğe rağmen [[dirençli]] kaldı.","highlight_in_translation":"dirençli","alignments":[{"src":"She remained resilient despite the setback.","tgt":"Aksiliğe rağmen dirençli kaldı."},{"src":"She","tgt":"kaldı."},{"source":"remained","target":"kaldı"},{"s":"[[resilient]]","t":"[[dirençli]]"},["the setback","Aksiliğe"]]})",
            hit, res));
        EXPECT_EQ(res.alignments.size(), static_cast<size_t>(3));
        // "She" + "remained" both mapping to "kaldı" coalesce cleanly into "She remained" <-> "kaldı"
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[0].sourceSpans), std::string("She remained"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[0].translationSpans), std::string("kald\xC4\xB1"));
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[1].sourceSpans), std::string("resilient"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[1].translationSpans), std::string("diren\xC3\xA7li"));
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[2].sourceSpans), std::string("the setback"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[2].translationSpans), std::string("Aksili\xC4\x9F" "e"));
    }

    // 4) Legacy JSON without `alignments` field still synthesizes 1-pair fallback for selected word
    {
        OcrHit hit; hit.found = true; hit.word = "ephemeral"; hit.hasSentenceContext = true;
        hit.sentence = "The ephemeral beauty fades.";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"ephemeral","context_meaning":"短暂的","in_sentence":true,"sentence":"The [[ephemeral]] beauty fades.","translation":"[[短暂]]的美会消逝。","highlight_in_translation":"短暂"})",
            hit, res));
        EXPECT_EQ(res.alignments.size(), static_cast<size_t>(1));
        EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[0].sourceSpans), std::string("ephemeral"));
        EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[0].translationSpans), std::string("\xE7\x9F\xAD\xE6\x9A\x82"));
    }

    // 5) Selected-word alignment reconciles cleanly when LLM misplaced translation highlight, and in_sentence=false clears alignments
    {
        OcrHit hit; hit.found = true; hit.word = "task-outcome"; hit.hasSentenceContext = true;
        hit.sentence = "Synapses were selective for task-outcome.";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"task-outcome","context_meaning":"任务结果","in_sentence":true,"sentence":"Synapses were selective for [[task-outcome]].","translation":"突触具有任务 - 结果的[[选择性]]。","highlight_in_translation":"选择性","alignments":[{"s":"Synapses","t":"突触"},{"s":"selective","t":"选择性"},{"s":"task-outcome","t":"选择性"}]})",
            hit, res));
        EXPECT_EQ(extractFirstHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
        bool foundTaskOutcome = false;
        for (const auto& a : res.alignments) {
            if (sliceSpans(res.sentence.text, a.sourceSpans) == "task-outcome") {
                foundTaskOutcome = true;
                EXPECT_EQ(sliceSpans(res.translation.text, a.translationSpans), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
            }
        }
        EXPECT_TRUE(foundTaskOutcome);

        OcrHit btnHit; btnHit.found = true; btnHit.word = "Play"; btnHit.sentence = "Play";
        AiExplainResult btnRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","context_meaning":"播放","in_sentence":false,"sentence":"","translation":"","highlight_in_translation":"","alignments":[{"s":"Play","t":"播放"}]})",
            btnHit, btnRes));
        EXPECT_TRUE(btnRes.alignments.empty());
    }

    // 6) Full-sentence translation mode (no single target word) still resolves all alignments with empty default highlights
    {
        OcrHit sentHit;
        sentHit.word = "";
        sentHit.sentence = "Cherry blossoms fade quickly.";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"translation":"樱花凋谢得很快。","context_meaning":"","alignments":[{"s":"Cherry blossoms","t":"樱花"},{"s":"fade","t":"凋谢"},{"s":"quickly","t":"很快"}]})",
            sentHit, res));
        EXPECT_TRUE(res.ok && res.sentence.highlights.empty() && res.translation.highlights.empty());
        EXPECT_EQ(res.alignments.size(), static_cast<size_t>(3));
        if (res.alignments.size() >= 1) {
            EXPECT_EQ(sliceSpans(res.sentence.text, res.alignments[0].sourceSpans), std::string("Cherry blossoms"));
            EXPECT_EQ(sliceSpans(res.translation.text, res.alignments[0].translationSpans), std::string("\xE6\xA8\xB1\xE8\x8A\xB1"));
        }
    }

    // 7) Resilient LLM JSON decoding: truncated alignments, tail garbage, bad escapes, trailing commas, empty Vision
    {
        using namespace hoverdict::ai_detail;
        OcrHit glyphHit;
        glyphHit.found = true;
        glyphHit.word = "glyph";
        glyphHit.sentence = "Add local CJK pixel-stroke glyph matcher.";
        glyphHit.hasSentenceContext = true;

        // 7a. Truncated mid-alignments (MAX_TOKENS): lossless recovery of all core fields + completed alignments
        const std::string truncAlign =
            "{\n"
            "  \"word\": \"glyph\",\n"
            "  \"phonetic\": \"\xC9\xA1l\xC9\xAA" "f\",\n"
            "  \"lemma\": \"\",\n"
            "  \"dict_def\": \"\",\n"
            "  \"context_meaning\": \"\xE5\xAD\x97\xE5\xBD\xA2\",\n"
            "  \"in_sentence\": true,\n"
            "  \"sentence\": \"Add local CJK pixel-stroke [[glyph]] matcher.\",\n"
            "  \"translation\": \"\xE6\xB7\xBB\xE5\x8A\xA0\xE6\x9C\xAC\xE5\x9C\xB0 CJK \xE5\x83\x8F\xE7\xB4\xA0\xE7\xAC\x94\xE7\x94\xBB[[\xE5\xAD\x97\xE5\xBD\xA2]]\xE5\x8C\xB9\xE9\x85\x8D\xE5\x99\xA8\xE3\x80\x82\",\n"
            "  \"highlight_in_translation\": \"\xE5\xAD\x97\xE5\xBD\xA2\",\n"
            "  \"alignments\": [\n"
            "    {\"s\": \"Add\", \"t\": \"\xE6\xB7\xBB\xE5\x8A\xA0\"},\n"
            "    {\"s\": \"glyph\", \"t\": \"\xE5\xAD\x97\xE5\xBD\xA2\"},\n"
            "    {\"s\": \"matcher\", \"t\": \"\xE5\x8C\xB9";
        AiExplainResult resAlign;
        std::string diag;
        EXPECT_TRUE(parseAiExplainJsonDetailed(truncAlign, glyphHit, resAlign, &diag) == LlmJsonParseStatus::OkSalvaged);
        EXPECT_TRUE(resAlign.ok);
        EXPECT_EQ(resAlign.word, std::string("glyph"));
        EXPECT_EQ(extractFirstHl(resAlign.translation), std::string("\xE5\xAD\x97\xE5\xBD\xA2"));
        EXPECT_TRUE(resAlign.alignments.size() >= 2);

        // 7b. Truncated inside highlight_in_translation after translation finished -> salvaged cleanly
        const std::string truncHl =
            R"({"word":"glyph","context_meaning":"字形","in_sentence":true,"sentence":"Add [[glyph]] matcher.","translation":"添加[[字形]]匹配器。","highlight_in_translation":"字)";
        AiExplainResult resHl;
        EXPECT_TRUE(parseAiExplainJsonDetailed(truncHl, glyphHit, resHl) == LlmJsonParseStatus::OkSalvaged);
        EXPECT_EQ(extractFirstHl(resHl.translation), std::string("\xE5\xAD\x97\xE5\xBD\xA2"));

        // 7c. Truncated BEFORE translation finishes (mid-sentence or mid-translation) -> MUST reject so caller retries!
        const std::string truncBeforeTrans =
            "{\n"
            "  \"word\": \"glyph\",\n"
            "  \"phonetic\": \"\xC9\xA1l\xC9\xAA" "f\",\n"
            "  \"context_meaning\": \"\xE5\xAD\x97\xE5\xBD\xA2\",\n"
            "  \"in_sentence\": true,\n"
            "  \"sentence\": \"Add local CJK pixel-stroke glyph m";
        AiExplainResult resEarlyCut;
        EXPECT_TRUE(parseAiExplainJsonDetailed(truncBeforeTrans, glyphHit, resEarlyCut, &diag) == LlmJsonParseStatus::InvalidJson);

        const std::string truncMidTrans =
            R"({"word":"glyph","context_meaning":"字形","in_sentence":true,"sentence":"Add [[glyph]] matcher.","translation":"添加字)";
        AiExplainResult resMidTrans;
        EXPECT_TRUE(parseAiExplainJsonDetailed(truncMidTrans, glyphHit, resMidTrans) == LlmJsonParseStatus::InvalidJson);

        // 7d. Local 4B tail garbage after completed translation -> salvaged cleanly
        const std::string tailGarbage =
            R"({"word":"ubiquitous","sentence":"Networks are ubiquitous across cities.","translation":"网络已[[遍布]]各大城市。", "Why is this )";
        OcrHit ubiHit; ubiHit.found = true; ubiHit.word = "ubiquitous"; ubiHit.sentence = "Networks are ubiquitous across cities.";
        AiExplainResult resTail;
        EXPECT_TRUE(parseAiExplainJsonDetailed(tailGarbage, ubiHit, resTail) == LlmJsonParseStatus::OkSalvaged);
        EXPECT_EQ(resTail.word, std::string("ubiquitous"));
        EXPECT_EQ(extractFirstHl(resTail.translation), std::string("\xE9\x81\x8D\xE5\xB8\x83"));

        // 7e. Invalid escape sequences (Windows paths C:\users & src\ocr) + trailing commas + preamble {note}
        const std::string messyNonSchema =
            "Note {format}: \n```json\n"
            "{\"word\":\"glyph\",\"context_meaning\":\"字形\",\"in_sentence\":true,"
            "\"sentence\":\"Check C:\\users\\dev\\src\\ocr\\[[glyph]].cpp with \\alpha.\","
            "\"translation\":\"检查 C:\\users\\dev\\src\\ocr\\[[\xE5\xAD\x97\xE5\xBD\xA2]].cpp 中的 \\alpha。\","
            "\"highlight_in_translation\":\"\xE5\xAD\x97\xE5\xBD\xA2\","
            "\"alignments\":[{\"s\":\"glyph\",\"t\":\"\xE5\xAD\x97\xE5\xBD\xA2\",},],}\n```";
        AiExplainResult resMessy;
        OcrHit messyHit;
        messyHit.found = true;
        messyHit.word = "glyph";
        messyHit.sentence = "Check C:\\users\\dev\\src\\ocr\\glyph.cpp with \\alpha.";
        messyHit.hasSentenceContext = true;
        EXPECT_TRUE(parseAiExplainJsonDetailed(messyNonSchema, messyHit, resMessy) == LlmJsonParseStatus::Ok);
        EXPECT_TRUE(resMessy.sentence.text.find("C:\\users\\dev\\src\\ocr\\glyph.cpp") != std::string::npos);
        EXPECT_TRUE(resMessy.sentence.text.find("\\alpha") != std::string::npos);
        EXPECT_EQ(extractFirstHl(resMessy.translation), std::string("\xE5\xAD\x97\xE5\xBD\xA2"));

        // 7f. Valid all-empty Vision JSON reports EmptyResponse (distinct from InvalidJson), while bool wrapper stays false
        OcrHit blankHit;
        AiExplainResult resEmpty;
        const std::string emptyVision = R"({"word":"","sentence":"","translation":"","highlight_in_translation":"","context_meaning":""})";
        EXPECT_TRUE(parseAiExplainJsonDetailed(emptyVision, blankHit, resEmpty) == LlmJsonParseStatus::EmptyResponse);
        EXPECT_TRUE(!parseAiExplainJson(emptyVision, blankHit, resEmpty));
    }

    // 8) Alignment completeness & robustness: curly apostrophes, discontinuous ellipses, overlapping CJK spans,
    //    CJK particle fallback, bidirectional lemmatization, verbatim token recovery, and trimmed-sentence relPos rebase
    {
        auto findAlignTgt = [&](const std::vector<WordAlignment>& aligns,
                                const std::string& srcText,
                                const std::string& trText,
                                const std::string& wantSrc) -> std::string {
            for (const auto& a : aligns) {
                if (sliceSpans(srcText, a.sourceSpans) == wantSrc) {
                    return sliceSpans(trText, a.translationSpans);
                }
            }
            return {};
        };

        // 8a. Curly apostrophes + discontinuous ellipsis ("在...中") + overlapping CJK spans + verbatim token recovery ("19th", "12")
        HighlightedText src1{
            "In Japan\xE2\x80\x99s 19th-century reforms, Confucianism deeply influenced 12 academies.",
            {}
        };
        HighlightedText tr1{
            "\xE5\x9C\xA8\xE6\x97\xA5\xE6\x9C\xAC\xE7\x9A\x84" "19\xE4\xB8\x96\xE7\xBA\xAA\xE6\x94\xB9\xE9\x9D\xA9\xE4\xB8\xAD\xEF\xBC\x8C\xE5\x84\x92\xE5\xAE\xB6\xE6\x80\x9D\xE6\x83\xB3\xE5\xAF\xB9" "12\xE6\x89\x80\xE4\xB9\xA6\xE9\x99\xA2\xE4\xBA\xA7\xE7\x94\x9F\xE4\xBA\x86\xE6\xB7\xB1\xE8\xBF\x9C\xE5\xBD\xB1\xE5\x93\x8D\xE3\x80\x82",
            {}
        };
        auto al1 = resolveWordAlignments(src1, tr1, {
            { "In", "\xE5\x9C\xA8...\xE4\xB8\xAD" },                         // Discontinuous circumposition
            { "Japan's", "\xE6\x97\xA5\xE6\x9C\xAC\xE7\x9A\x84" },            // ASCII apostrophe vs curly U+2019 in sentence
            { "reforms", "\xE6\x94\xB9\xE9\x9D\xA9" },
            { "Confucianism", "\xE5\x84\x92\xE5\xAE\xB6\xE6\x80\x9D\xE6\x83\xB3" },
            { "deeply", "\xE6\xB7\xB1\xE8\xBF\x9C" },                         // Tight inner span inside "产生了深远影响"
            { "influenced", "\xE4\xBA\xA7\xE7\x94\x9F\xE4\xBA\x86\xE6\xB7\xB1\xE8\xBF\x9C\xE5\xBD\xB1\xE5\x93\x8D" }, // Overlapping outer span -> must trim around "深远" instead of dropping!
            { "academies", "\xE4\xB9\xA6\xE9\x99\xA2\xE4\xBB\xAC" }           // Trailing CJK particle fallback ("书院们" -> "书院")
            // Note: "12" intentionally omitted by LLM -> deterministic verbatim recovery must align "12" <-> "12"!
        });
        EXPECT_EQ(findAlignTgt(al1, src1.text, tr1.text, "In"), std::string("\xE5\x9C\xA8|\xE4\xB8\xAD"));
        EXPECT_EQ(findAlignTgt(al1, src1.text, tr1.text, "Japan\xE2\x80\x99s"), std::string("\xE6\x97\xA5\xE6\x9C\xAC\xE7\x9A\x84"));
        EXPECT_EQ(findAlignTgt(al1, src1.text, tr1.text, "deeply"), std::string("\xE6\xB7\xB1\xE8\xBF\x9C"));
        EXPECT_EQ(findAlignTgt(al1, src1.text, tr1.text, "influenced"), std::string("\xE4\xBA\xA7\xE7\x94\x9F\xE4\xBA\x86|\xE5\xBD\xB1\xE5\x93\x8D"));
        EXPECT_EQ(findAlignTgt(al1, src1.text, tr1.text, "academies"), std::string("\xE4\xB9\xA6\xE9\x99\xA2"));
        EXPECT_EQ(findAlignTgt(al1, src1.text, tr1.text, "12"), std::string("12"));

        // 8b. Overlapping auxiliary + main verb ("have"->"已经", "become"->"已经变得") + bidirectional lemma + leading "to " strip
        HighlightedText src2{ "New rules shape how teams have become faster.", {} };
        HighlightedText tr2{ "\xE6\x96\xB0\xE8\xA7\x84\xE5\x88\x99\xE5\xA1\x91\xE9\x80\xA0\xE4\xBA\x86\xE5\x9B\xA2\xE9\x98\x9F\xE5\xB7\xB2\xE7\xBB\x8F\xE5\x8F\x98\xE5\xBE\x97\xE6\x9B\xB4\xE5\xBF\xAB\xE7\x9A\x84\xE6\x96\xB9\xE5\xBC\x8F\xE3\x80\x82", {} };
        auto al2 = resolveWordAlignments(src2, tr2, {
            { "New", "\xE6\x96\xB0\xE7\x9A\x84" },             // 2-char CJK particle fallback ("新的" -> "新")
            { "rules", "\xE8\xA7\x84\xE5\x88\x99" },
            { "to shaped", "\xE5\xA1\x91\xE9\x80\xA0\xE4\xBA\x86" }, // Leading "to " + reverse inflection ("shaped" -> "shape")
            { "have", "\xE5\xB7\xB2\xE7\xBB\x8F" },
            { "become", "\xE5\xB7\xB2\xE7\xBB\x8F\xE5\x8F\x98\xE5\xBE\x97" }, // Trims "已经" -> "变得"
            { "faster", "\xE6\x9B\xB4\xE5\xBF\xAB" }
        });
        EXPECT_EQ(findAlignTgt(al2, src2.text, tr2.text, "New"), std::string("\xE6\x96\xB0"));
        EXPECT_EQ(findAlignTgt(al2, src2.text, tr2.text, "shape"), std::string("\xE5\xA1\x91\xE9\x80\xA0\xE4\xBA\x86"));
        EXPECT_EQ(findAlignTgt(al2, src2.text, tr2.text, "have"), std::string("\xE5\xB7\xB2\xE7\xBB\x8F"));
        EXPECT_EQ(findAlignTgt(al2, src2.text, tr2.text, "become"), std::string("\xE5\x8F\x98\xE5\xBE\x97"));

        // 8b2. Traditional/Simplified CJK variant alignment fallback ("江戶時代" matched by "江户" / "时代")
        HighlightedText srcTrad{ "during the Edo period.", {} };
        HighlightedText trTrad{ "\xE5\x9C\xA8\xE6\xB1\x9F\xE6\x88\xB6\xE6\x99\x82\xE4\xBB\xA3\xE3\x80\x82", {} }; // 在江戶時代。
        auto alTrad = resolveWordAlignments(srcTrad, trTrad, {
            { "during", "\xE5\x9C\xA8" },
            { "Edo", "\xE6\xB1\x9F\xE6\x88\xB7" },     // Simplified 江户 vs Traditional 江戶
            { "period", "\xE6\x97\xB6\xE4\xBB\xA3" }   // Simplified 时代 vs Traditional 時代
        });
        EXPECT_EQ(findAlignTgt(alTrad, srcTrad.text, trTrad.text, "Edo"), std::string("\xE6\xB1\x9F\xE6\x88\xB6"));
        EXPECT_EQ(findAlignTgt(alTrad, srcTrad.text, trTrad.text, "period"), std::string("\xE6\x99\x82\xE4\xBB\xA3"));

        // 8b3. Discontinuous split-phrase recovery (without explicit "..." in LLM output!):
        //      "已经变得" in "已经在各大城市变得", "产生影响" in "产生了深远影响", "was discovered" in "was also discovered"
        {
            HighlightedText srcSplit{ "Networks have become ubiquitous across major cities.", {} };
            HighlightedText trSplit{ "\xE7\xBD\x91\xE7\xBB\x9C\xE5\xB7\xB2\xE7\xBB\x8F\xE5\x9C\xA8\xE5\x90\x84\xE5\xA4\xA7\xE5\x9F\x8E\xE5\xB8\x82\xE5\x8F\x98\xE5\xBE\x97\xE6\x97\xA0\xE5\xA4\x84\xE4\xB8\x8D\xE5\x9C\xA8\xE3\x80\x82", {} };
            auto alSplit = resolveWordAlignments(srcSplit, trSplit, {
                { "Networks", "\xE7\xBD\x91\xE7\xBB\x9C" },
                { "have become", "\xE5\xB7\xB2\xE7\xBB\x8F\xE5\x8F\x98\xE5\xBE\x97" }, // Separated by "在各大城市" in trSplit!
                { "ubiquitous", "\xE6\x97\xA0\xE5\xA4\x84\xE4\xB8\x8D\xE5\x9C\xA8" },
                { "across", "\xE5\x9C\xA8" },
                { "major", "\xE5\x90\x84\xE5\xA4\xA7" },
                { "cities", "\xE5\x9F\x8E\xE5\xB8\x82" }
            });
            EXPECT_EQ(findAlignTgt(alSplit, srcSplit.text, trSplit.text, "have become"), std::string("\xE5\xB7\xB2\xE7\xBB\x8F|\xE5\x8F\x98\xE5\xBE\x97"));

            HighlightedText srcEnSplit{ "A new synapse was also discovered.", {} };
            HighlightedText trEnSplit{ "\xE4\xB8\x80\xE4\xB8\xAA\xE6\x96\xB0\xE7\xAA\x81\xE8\xA7\xA6\xE4\xB9\x9F\xE8\xA2\xAB\xE5\x8F\x91\xE7\x8E\xB0\xE4\xBA\x86\xE3\x80\x82", {} };
            auto alEnSplit = resolveWordAlignments(srcEnSplit, trEnSplit, {
                { "was discovered", "\xE8\xA2\xAB\xE5\x8F\x91\xE7\x8E\xB0\xE4\xBA\x86" }, // Separated by "also" in srcEnSplit!
                { "also", "\xE4\xB9\x9F" }
            });
            EXPECT_EQ(findAlignTgt(alEnSplit, srcEnSplit.text, trEnSplit.text, "was|discovered"), std::string("\xE8\xA2\xAB\xE5\x8F\x91\xE7\x8E\xB0\xE4\xBA\x86"));
        }

        // 8c. Trimmed noisy OCR excerpt rebases ocrRelPos accurately onto the cleaned sentence (2nd occurrence of "dog")
        //     and collapses stray newlines cleanly.
        const std::string noisyOcr = "Alice @alice · 3h The dog chased the dog. 12 45 890";
        OcrHit trimHit;
        trimHit.found = true;
        trimHit.word = "dog";
        trimHit.sentence = noisyOcr;
        trimHit.wordOffsetInSentence = noisyOcr.rfind("dog");
        trimHit.wordLenInSentence = 3;
        trimHit.hasSentenceContext = true;

        AiExplainResult trimRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"dog","context_meaning":"狗","in_sentence":true,"sentence":"The dog chased\nthe dog.","translation":"这只狗追着那只[[狗]]。","highlight_in_translation":"狗","alignments":[{"s":"dog","t":"狗"},{"s":"chased","t":"追着"},{"s":"dog","t":"狗"}]})",
            trimHit, trimRes));
        EXPECT_EQ(trimRes.sentence.text, std::string("The dog chased the dog."));
        EXPECT_EQ(trimRes.sentence.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(trimRes.sentence.highlights[0].start, trimRes.sentence.text.rfind("dog"));
        EXPECT_EQ(trimRes.alignments.size(), static_cast<size_t>(3));
    }

    // 7) Small-LLM alignment outlier guards + deterministic offline-dictionary lexical aligner
    {
        HighlightedText sent = parseHighlightMarkers(
            "The ephemeral beauty of cherry blossoms feels remarkably [[resilient]] amidst the ubiquitous bustle of spring.");
        HighlightedText tr = parseHighlightMarkers(
            "\xE6\xA8\xB1\xE8\x8A\xB1\xE9\x82\xA3\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84\xE7\xBE\x8E\xEF\xBC\x8C\xE5\x9C\xA8\xE6\x98\xA5\xE6\x97\xA5\xE6\x97\xA0\xE5\xA4\x84\xE4\xB8\x8D\xE5\x9C\xA8\xE7\x9A\x84\xE5\x96\xA7\xE5\x9A\xA3\xE4\xB8\xAD\xE6\x98\xBE\xE5\xBE\x97\xE6\xA0\xBC\xE5\xA4\x96[[\xE5\x9D\x9A\xE9\x9F\xA7]]\xE3\x80\x82");

        // Bogus punctuation-only & whole-clause outlier pairs must be rejected across all scripts while valid pairs survive
        std::vector<std::pair<std::string, std::string>> noisyPairs = {
            { "Did", "\xEF\xBC\x9F" },                                             // word -> punctuation ？ (reject)
            { "bustle", "\xEF\xBC\x8C" },                                          // word -> comma ， (reject)
            { "\xEF\xBC\x81", "\xEF\xBC\x81" },                                    // punctuation -> punctuation (reject)
            { "feels", "\xE5\x9C\xA8\xE6\x98\xA5\xE6\x97\xA5\xE6\x97\xA0\xE5\xA4\x84\xE4\xB8\x8D\xE5\x9C\xA8\xE7\x9A\x84\xE5\x96\xA7\xE5\x9A\xA3\xE4\xB8\xAD" }, // 1 word -> whole clause (reject)
            { "cherry blossoms", "\xE6\xA8\xB1\xE8\x8A\xB1" },                     // valid compound (keep)
            { "resilient", "\xE5\x9D\x9A\xE9\x9F\xA7" }                            // valid anchor (keep)
        };
        auto cleaned = resolveWordAlignments(sent, tr, noisyPairs);
        EXPECT_EQ(cleaned.size(), static_cast<size_t>(2));
        EXPECT_EQ(sliceSpans(sent.text, cleaned[0].sourceSpans), std::string("cherry blossoms"));
        EXPECT_EQ(sliceSpans(tr.text, cleaned[0].translationSpans), std::string("\xE6\xA8\xB1\xE8\x8A\xB1"));
        EXPECT_EQ(sliceSpans(sent.text, cleaned[1].sourceSpans), std::string("resilient"));
        EXPECT_EQ(sliceSpans(tr.text, cleaned[1].translationSpans), std::string("\xE5\x9D\x9A\xE9\x9F\xA7"));

        // Missing Phase-1 translation highlight (e.g. Arabic RTL) backfills cleanly from Phase-2 alignment
        HighlightedText arSent = parseHighlightMarkers(
            "\xD9\x8A\xD8\xB9\xD8\xAA\xD9\x85\xD8\xAF \xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1 [[\xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A]] \xD8\xB9\xD9\x84\xD9\x89 \xD9\x86\xD9\x85\xD8\xA7\xD8\xB0\xD8\xAC.");
        HighlightedText arTr{ "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD\xE4\xBE\x9D\xE8\xB5\x96\xE4\xBA\x8E\xE6\xA8\xA1\xE5\x9E\x8B\xE3\x80\x82", {} };
        auto arAligns = resolveWordAlignments(arSent, arTr, {
            { "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1", "\xE6\x99\xBA\xE8\x83\xBD" },
            { "\xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A", "\xE4\xBA\xBA\xE5\xB7\xA5" },
            { "\xD9\x86\xD9\x85\xD8\xA7\xD8\xB0\xD8\xAC", "\xE6\xA8\xA1\xE5\x9E\x8B" }
        }, /*preferPhase1Highlight=*/false);
        EXPECT_TRUE(backfillTranslationHighlightFromAlignments(arSent, arTr, arAligns));
        EXPECT_EQ(extractFirstHl(arTr), std::string("\xE4\xBA\xBA\xE5\xB7\xA5"));
    }

    // 8) Local VLM typo-prompt gating, Korean/Japanese target-language separation, & 2-syllable Korean highlighting
    {
        DictEntry missDict; missDict.found = false;
        DictEntry foundDict; foundDict.found = true; foundDict.headword = "justice";

        // Vision Fallback (nullptr) and non-Latin / code tokens must NEVER prime local models with spelling-typo rules
        EXPECT_TRUE(!ai_detail::shouldEnableTypoPrompt(nullptr, ""));
        EXPECT_TRUE(!ai_detail::shouldEnableTypoPrompt(&missDict, "\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84")); // 트럼프
        EXPECT_TRUE(!ai_detail::shouldEnableTypoPrompt(&missDict, "\xEC\xA7\x80\xEA\xB8\x88"));             // 지금
        EXPECT_TRUE(!ai_detail::shouldEnableTypoPrompt(&missDict, "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1")); // الذكاء
        EXPECT_TRUE(!ai_detail::shouldEnableTypoPrompt(&missDict, "iGluSnFR3"));
        EXPECT_TRUE(!ai_detail::shouldEnableTypoPrompt(&foundDict, "justice"));

        // Unknown plain Latin tokens (e.g. Juestic, homeostacis) DO enable typo checking
        EXPECT_TRUE(ai_detail::shouldEnableTypoPrompt(&missDict, "Juestic"));
        EXPECT_TRUE(ai_detail::shouldEnableTypoPrompt(&missDict, "homeostacis"));

        const std::string vfHint = ai_detail::formatDictGapHintForPrompt(nullptr, "");
        EXPECT_TRUE(vfHint.find("typo") == std::string::npos);
        const std::string koHint = ai_detail::formatDictGapHintForPrompt(&missDict, "\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84");
        EXPECT_TRUE(koHint.find("typo") == std::string::npos);
        const std::string latinTypoHint = ai_detail::formatDictGapHintForPrompt(&missDict, "Juestic");
        EXPECT_TRUE(latinTypoHint.find("typo_of") != std::string::npos);

        const std::string noTypoSys = ai_detail::buildLocalHoverSystemPrompt("Simplified Chinese", true, "", false, true);
        EXPECT_TRUE(noTypoSys.find("typo_of") == std::string::npos);
        EXPECT_TRUE(noTypoSys.find("r\xC9\xAA\xCB\x88z\xC9\xAAli\xC9\x99nt") != std::string::npos);
        const std::string withTypoSys = ai_detail::buildLocalHoverSystemPrompt("Simplified Chinese", false, "", true, false);
        EXPECT_TRUE(withTypoSys.find("typo_of") != std::string::npos);

        // Parsing JSON without `typo_of` key (HoverExplainFastNoTypo) succeeds cleanly
        AiExplainResult noTypoRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"트럼프","phonetic":"tʰɯɾʌmpʰɯ","lemma":"","dict_def":"n. 特朗普","context_meaning":"特朗普（美国前总统）","in_sentence":true,"sentence":"[[트럼프]]는 기자회견에서 말했다.","translation":"[[特朗普]]在记者会上说道。","highlight_in_translation":"特朗普"})",
            OcrHit{}, noTypoRes));
        EXPECT_TRUE(noTypoRes.ok && noTypoRes.typoOf.empty() && noTypoRes.hasSentence());
        EXPECT_EQ(noTypoRes.word, std::string("\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84"));
        EXPECT_EQ(extractFirstHl(noTypoRes.translation), std::string("\xE7\x89\xB9\xE6\x9C\x97\xE6\x99\xAE"));

        // Korean and Japanese must NOT match Simplified Chinese in inputProbablyMatchesTargetLang,
        // and a single 6-syllable Korean word must NOT be misclassified as a sentence!
        EXPECT_TRUE(!ai_detail::inputProbablyMatchesTargetLang("\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84 \xEB\x8C\x80\xED\x86\xB5\xEB\xA0\xB9", "Simplified Chinese"));
        EXPECT_TRUE(!ai_detail::inputProbablyMatchesTargetLang("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88", "Simplified Chinese"));
        EXPECT_TRUE(ai_detail::inputProbablyMatchesTargetLang("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE6\xA8\xA1\xE5\x9E\x8B", "Simplified Chinese"));
        EXPECT_TRUE(ai_detail::inputProbablyMatchesTargetLang("\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84 \xEB\x8C\x80\xED\x86\xB5\xEB\xA0\xB9", "Korean"));
        EXPECT_TRUE(!ai_detail::inputLooksLikeSentence("\xEC\xBB\xA4\xEB\xAE\xA4\xEB\x8B\x88\xEC\xBC\x80\xEC\x9D\xB4\xEC\x85\x98")); // 커뮤니케이션
        EXPECT_TRUE(ai_detail::inputLooksLikeSentence("\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84 \xEB\x8C\x80\xED\x86\xB5\xEB\xA0\xB9"));

        // 2-syllable Korean stem matches particle-attached eojeol in sentence highlighting
        auto koStem1 = highlightWordInSentence("\xEC\xA7\x80\xEA\xB8\x88\xEC\x9D\x80 \xEC\xA1\xB0\xEA\xB8\x88 \xEB\xB0\x94\xEB\xB9\xA0\xEC\x9A\x94.", "\xEC\xA7\x80\xEA\xB8\x88");
        EXPECT_EQ(extractFirstHl(koStem1), std::string("\xEC\xA7\x80\xEA\xB8\x88\xEC\x9D\x80")); // 지금은
        auto koStem2 = highlightWordInSentence("\xED\x95\x9C\xEA\xB5\xAD\xEC\x97\x90\xEC\x84\x9C \xEA\xB0\x80\xEC\x9E\xA5 \xEC\x9D\xB8\xEA\xB8\xB0 \xEC\x9E\x88\xEB\x8A\x94 \xEC\x9D\x8C\xEC\x8B\x9D\xEC\x9D\xB4\xEB\x8B\xA4.", "\xED\x95\x9C\xEA\xB5\xAD");
        EXPECT_EQ(extractFirstHl(koStem2), std::string("\xED\x95\x9C\xEA\xB5\xAD\xEC\x97\x90\xEC\x84\x9C")); // 한국에서

        // 9) Vision OCR diacritic/truncation correction (e.g. Spanish "promoci6n" -> OCR "promoci" -> VLM "promoción")
        //    must NOT enable typo_of on digit-corrupted rawTokens AND must NOT revert `ai.word` when VLM sets typo_of
        //    for an unindexed foreign language!
        EXPECT_TRUE(!ai_detail::shouldEnableTypoPrompt(&missDict, "promoci", "promoci6n"));
        EXPECT_TRUE(ai_detail::shouldEnableTypoPrompt(&missDict, "Juestic", "Juestic!"));
        auto noSpanishDict = [](const std::string&) { return DictEntry{}; };

        AiExplainResult esAi;
        esAi.ok = true;
        esAi.word = "promoci\xC3\xB3n";
        esAi.typoOf = "promoci";
        esAi.sentence = parseHighlightMarkers("Soy yo ahora mismo hablando del equipo de [[promoci\xC3\xB3n]] de Dune Parte Tres.");
        TypoResolutionResult esRes = resolveSpellingTypoCorrection(
            "promoci", &missDict, esAi, "Simplified Chinese", noSpanishDict, false);
        EXPECT_TRUE(!esRes.applied && !esRes.rejectedForInput);
        EXPECT_TRUE(esAi.typoOf.empty());
        EXPECT_EQ(esAi.word, std::string("promoci\xC3\xB3n")); // Preserved for headword + highlight refinement!
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("promoci", missDict, esAi.word, esAi.sentence.text));

        // Standalone Turkish diacritic recovery without sentence also preserves corrected headword
        AiExplainResult trBtnAi;
        trBtnAi.ok = true;
        trBtnAi.word = "\xC3\xA7\xC3\xB6z\xC3\xBCmleme";
        trBtnAi.typoOf = "cozumleme";
        TypoResolutionResult trBtnRes = resolveSpellingTypoCorrection(
            "cozumleme", &missDict, trBtnAi, "English", noSpanishDict, false);
        EXPECT_TRUE(!trBtnRes.applied && !trBtnRes.rejectedForInput);
        EXPECT_EQ(trBtnAi.word, std::string("\xC3\xA7\xC3\xB6z\xC3\xBCmleme"));

        // Bogus typo on a real found word or manual search still rejects & reverts cleanly
        AiExplainResult bogusAi;
        bogusAi.ok = true;
        bogusAi.word = "static";
        bogusAi.typoOf = "justice";
        TypoResolutionResult bogusRes = resolveSpellingTypoCorrection(
            "justice", &foundDict, bogusAi, "Simplified Chinese", noSpanishDict, false);
        EXPECT_TRUE(!bogusRes.applied && bogusRes.rejectedForInput);
        EXPECT_EQ(bogusAi.word, std::string("justice"));

        // English spelling typo inside a non-Latin (Chinese) sentence is allowed when English dict matches
        auto enDict = [](const std::string& w) {
            DictEntry d;
            if (w == "Justice" || w == "justice") {
                d.found = true; d.headword = "justice"; d.senses.push_back({"n.", "正义", ""});
            }
            return d;
        };
        AiExplainResult zhEnTypo;
        zhEnTypo.ok = true;
        zhEnTypo.sourceLang = "zh";
        zhEnTypo.word = "Justice";
        zhEnTypo.typoOf = "Juestic";
        zhEnTypo.sentence = parseHighlightMarkers("\xE8\xAF\xB7\xE8\xAE\xB0\xE4\xBD\x8F[[Juestic]]\xE6\xB0\xB8\xE8\xBF\x9C\xE5\xAD\x98\xE5\x9C\xA8\xE3\x80\x82");
        TypoResolutionResult zhEnTypoRes = resolveSpellingTypoCorrection(
            "Juestic", &missDict, zhEnTypo, "Simplified Chinese", enDict, false);
        EXPECT_TRUE(zhEnTypoRes.applied);
        EXPECT_EQ(zhEnTypoRes.correctedWord, std::string("justice"));

        // Case-only degradation is rejected (e.g. German noun capitalization preserved)
        EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord(
            "Weihnachtsmarkt", missDict, "weihnachtsmarkt", "Der Weihnachtsmarkt ist heute offen."));

        // Raw-word phonetic echo without IPA is stripped across scripts
        EXPECT_EQ(formatPhoneticForDisplay("작업파일", "작업파일"), std::string(""));
        EXPECT_EQ(formatPhoneticForDisplay("AI", "AI"), std::string(""));

        // DirectText verbatim affix restoration + raw-word phonetic strip + lowercase POS normalization
        OcrHit koDirHit;
        koDirHit.found = true;
        koDirHit.fromDirectText = true;
        koDirHit.word = "작업파일을";
        koDirHit.sentence = "오늘 작업파일을 보냈어요.";
        AiExplainResult koParseRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"작업파일","lang":"ko","phonetic":"작업파일","lemma":"","dict_def":"N. 工作文件","context_meaning":"工作文件","in_sentence":true,"sentence":"오늘 [[작업파일]] 보냈어요.","translation":"今天发了[[工作文件]]。","highlight_in_translation":"工作文件"})",
            koDirHit, koParseRes));
        EXPECT_EQ(koParseRes.sentence.text, std::string("오늘 작업파일을 보냈어요."));
        EXPECT_EQ(koParseRes.phonetic, std::string(""));
        EXPECT_EQ(koParseRes.dictDef, std::string("n. 工作文件"));

        // Source-script leakage in dict_def / context_meaning is caught for any non-Latin target language
        EXPECT_TRUE(ai_detail::textLeaksSourceScriptInsteadOfTarget("n. ปัญญาประดิษฐ์", "Simplified Chinese"));
        EXPECT_TRUE(ai_detail::textLeaksSourceScriptInsteadOfTarget("adj. искусственный", "Simplified Chinese"));
        EXPECT_TRUE(ai_detail::textLeaksSourceScriptInsteadOfTarget("n. 작업 파일", "Simplified Chinese"));
        EXPECT_TRUE(!ai_detail::textLeaksSourceScriptInsteadOfTarget("n. 工作文件", "Simplified Chinese"));

        // Language-tagged English dictionary entry is stripped for proclitic lemma fallbacks & non-English sourceLang
        DictEntry frEnCollision;
        frEnCollision.found = true;
        frEnCollision.source = "TestDict";
        frEnCollision.headwordLang = "en";
        frEnCollision.headword = "L'intelligence";
        frEnCollision.queriedWord = "L'intelligence";
        frEnCollision.lemma = "intelligence";
        frEnCollision.phonetic = "inˈtelidʒəns";
        frEnCollision.senses.push_back({ "n.", "智力", "" });
        EXPECT_TRUE(stripMismatchedChineseDictForContext(
            frEnCollision, "L'intelligence artificielle transforme le monde.", "", ""));
        EXPECT_TRUE(!frEnCollision.found);
        EXPECT_EQ(frEnCollision.headword, std::string("L'intelligence"));

        // Non-English Latin sentences do not prompt English spelling-typo suggestions on valid foreign cognates
        EXPECT_TRUE(!ai_detail::shouldEnableTypoPrompt(
            &missDict, "espectacular", "espectacular",
            "Acabamos de lanzarlo hoy y la respuesta de la comunidad ha sido espectacular."));
        EXPECT_TRUE(ai_detail::shouldEnableTypoPrompt(
            &missDict, "recieve", "recieve",
            "Did anyone else recieve the firmware update notification this morning?"));
        EXPECT_TRUE(ai_detail::shouldEnableTypoPrompt(
            &missDict, "Juestic", "Juestic!",
            "\xE5\xA4\xA7\xE5\xAE\xB6\xE9\x83\xBD\xE5\x9C\xA8\xE8\xAF\x84\xE8\xAE\xBA\xE5\x8C\xBA\xE5\xA4\xA7\xE5\x96\x8A Juestic\xEF\xBC\x81"));

        // Out-of-dictionary neighbor-word hijacks must be rejected on both pixel OCR and DirectText
        EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord(
            "gguf", missDict, "humming",
            "The speed gap between humming and gguf kernels is closed!", false));
        EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord(
            "gguf", missDict, "humming",
            "The speed gap between humming and gguf kernels is closed!", true));
        EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord(
            "iGluSnFR3", missDict, "injected",
            "Two mice (n = 12 sessions) were only injected with iGluSnFR3 and were included in some analyses.", false));
        // DirectText particle detachment and real pixel-OCR error repairs still succeed
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord(
            "작업파일을", missDict, "작업파일", "오늘 작업파일을 보냈어요.", true));
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord(
            "algoritmalarl", missDict, "algoritmalar\xC4\xB1",
            "Modern yapay zeka algoritmalar\xC4\xB1 karma\xC5\x9F\xC4\xB1k metinleri h\xC4\xB1zla \xC3\xA7\xC3\xB6z\xC3\xBCmleyebilir.", false));

        // Multi-word source clause chunks must be rejected even for CJK/unspaced targets,
        // and distant non-adjacent source words sharing a target span must never glue together.
        HighlightedText tearSrc{
            "A company that learned by tearing books apart has now torn out a page from what it was going to pass on.", {}
        };
        HighlightedText tearTr{
            "一家靠拆解书籍学习的公司，如今却从它原本要传承下去的内容里撕掉了一页。", {}
        };
        auto tearAligns = resolveWordAlignments(tearSrc, tearTr, {
            { "company", "公司" },
            { "that learned by tearing books apart", "靠拆解书籍学习的" }, // 6-word clause -> reject!
            { "torn out", "撕掉了" },
            { "from what it was going to pass on", "从它原本要传承下去的内容里" }, // 8-word clause -> reject!
            { "pass on", "传承下去" }
        });
        EXPECT_EQ(tearAligns.size(), static_cast<size_t>(3));

        HighlightedText ptSrc{
            "Melhor parte dessa cena \xC3\xA9 que n\xC3\xA3o \xC3\xA9 refer\xC3\xAAncia a quadrinho nenhum, \xC3\xA9 totalmente autoral do Sam Raimi.", {}
        };
        HighlightedText ptTr{
            "这一幕最精彩的地方在于它没有任何漫画参考，完全是山姆·雷米的原创。", {}
        };
        auto ptAligns = resolveWordAlignments(ptSrc, ptTr, {
            { "quadrinho", "原创" },
            { "autoral", "原创" }
        });
        for (const auto& a : ptAligns) {
            EXPECT_EQ(a.sourceSpans.size(), static_cast<size_t>(1)); // Never glue distant "quadrinho" + "autoral"!
        }

        HighlightedText koSrc{ "자기 식구에게 주는 약이 다른 의사.", {} };
        HighlightedText koTr{ "给自家人的药区别对待的医生。", {} };
        auto koAdjAligns = resolveWordAlignments(koSrc, koTr, {
            { "자기", "自家人" },
            { "식구", "自家人" }
        });
        EXPECT_EQ(koAdjAligns.size(), static_cast<size_t>(1));
        EXPECT_EQ(sliceSpans(koSrc.text, koAdjAligns[0].sourceSpans), std::string("자기 식구에게"));

        // 10) Cursor-location sentence grounding & scene-vs-cursor scope separation:
        //     Hovering a standalone banner ("Gemini Silicon") beneath a tweet containing "Silicon"
        //     must NOT pull distant tweet prose into spatialLinesContext or accept a drifted LLM sentence.
        {
            std::vector<OcrLineBox> tweetAndBanner = {
                { "so yeah, Helium didn't even last a day before the Silicon hype started. At",
                  { { "so", { 100, 505, 122, 523 } }, { "yeah,", { 128, 505, 175, 523 } },
                    { "Helium", { 182, 505, 240, 523 } }, { "didn't", { 246, 505, 294, 523 } },
                    { "even", { 300, 505, 340, 523 } }, { "last", { 346, 505, 378, 523 } },
                    { "a", { 384, 505, 396, 523 } }, { "day", { 402, 505, 434, 523 } },
                    { "before", { 440, 505, 495, 523 } }, { "the", { 501, 505, 530, 523 } },
                    { "Silicon", { 536, 505, 595, 523 } }, { "hype", { 601, 505, 642, 523 } },
                    { "started.", { 648, 505, 712, 523 } }, { "At", { 718, 505, 738, 523 } } },
                  { 100, 505, 738, 523 } },
                { "this rate, Google will finish the entire periodic table before OpenAI even",
                  { { "this", { 100, 535, 134, 553 } }, { "rate,", { 140, 535, 180, 553 } },
                    { "Google", { 186, 535, 246, 553 } } },
                  { 100, 535, 730, 553 } },
                { "gives GPT-5 a release date.",
                  { { "gives", { 100, 565, 145, 583 } }, { "GPT-5", { 152, 565, 206, 583 } },
                    { "a", { 212, 565, 224, 583 } }, { "release", { 230, 565, 292, 583 } },
                    { "date.", { 298, 565, 342, 583 } } },
                  { 100, 565, 342, 583 } },
                { "Gemini Silicon",
                  { { "Gemini", { 340, 795, 560, 855 } }, { "Silicon", { 590, 795, 810, 855 } } },
                  { 340, 795, 810, 855 } }
            };
            OcrHit bannerHit = extractHoveredWordAndSentence(tweetAndBanner, 650, 825, 144);
            EXPECT_TRUE(bannerHit.found && !bannerHit.hasSentenceContext);
            EXPECT_EQ(bannerHit.word, std::string("Silicon"));
            EXPECT_EQ(bannerHit.sentence, std::string("Gemini Silicon"));
            EXPECT_TRUE(bannerHit.spatialLinesContext.find("[CUR] Gemini [[Silicon]]") != std::string::npos);
            EXPECT_TRUE(bannerHit.spatialLinesContext.find("so yeah") == std::string::npos);
            EXPECT_TRUE(bannerHit.spatialLinesContext.find("GPT-5") == std::string::npos);

            // Vision user prompt anchors the cursor line even when `!ocrHasSafeSentence`, and labels
            // nearby text strictly as Background screen text for context_meaning only.
            ScreenContext sc;
            sc.surfaceKind = "window";
            sc.windowTitle = "X";
            sc.processName = "chrome.exe";
            const std::string bgMeta = formatScreenContextForPrompt(&sc, bannerHit.nearbyUiTexts);
            EXPECT_TRUE(bgMeta.find("Background screen text") != std::string::npos);
            const std::string visPrompt = ai_detail::buildVisionUserPrompt(
                "Lead", bgMeta, bannerHit, /*ocrHasSafeSentence=*/false, "dict hint", /*includeOcrTextHints=*/true);
            EXPECT_TRUE(visPrompt.find("[CUR] Gemini [[Silicon]]") != std::string::npos);
            EXPECT_TRUE(visPrompt.find("Cursor line OCR") != std::string::npos);

            // Local hover system prompt includes a negative standalone example without leaking `typo_of`.
            const std::string locVisNoTypo = ai_detail::buildLocalHoverSystemPrompt("Simplified Chinese", true, "", false, true);
            EXPECT_TRUE(locVisNoTypo.find("\"in_sentence\":false") != std::string::npos);
            EXPECT_TRUE(locVisNoTypo.find("typo_of") == std::string::npos);

            // Drifted LLM sentence from tweet above is suppressed while keeping word & context_meaning
            AiExplainResult driftBannerRes;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"Silicon","lang":"en","phonetic":"","lemma":"","dict_def":"","context_meaning":"硅（此处指硅基芯片或硅元素）","in_sentence":true,"sentence":"so yeah, Helium didn't even last a day before the [[Silicon]] hype started.","translation":"所以，氦在[[硅]]热潮开始前甚至都没撑过一天。","highlight_in_translation":"硅"})",
                bannerHit, driftBannerRes));
            EXPECT_TRUE(driftBannerRes.ok && !driftBannerRes.hasSentence());
            EXPECT_TRUE(driftBannerRes.sentence.text.empty() && driftBannerRes.translation.text.empty());
            EXPECT_EQ(driftBannerRes.contextMeaning, std::string("\xE7\xA1\x85\xEF\xBC\x88\xE6\xAD\xA4\xE5\xA4\x84\xE6\x8C\x87\xE7\xA1\x85\xE5\x9F\xBA\xE8\x8A\xAF\xE7\x89\x87\xE6\x88\x96\xE7\xA1\x85\xE5\x85\x83\xE7\xB4\xA0\xEF\xBC\x89"));

            // Even if "Gemini" also appears far away in a drifted sentence, local window grounding rejects it
            AiExplainResult distantGeminiDrift;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"Silicon","lang":"en","phonetic":"","lemma":"","dict_def":"","context_meaning":"硅","in_sentence":true,"sentence":"Gemini barely had 24 hours before the [[Silicon]] hype started.","translation":"Gemini 在[[硅]]热潮开始前只撑了24小时。","highlight_in_translation":"硅"})",
                bannerHit, distantGeminiDrift));
            EXPECT_TRUE(distantGeminiDrift.ok && !distantGeminiDrift.hasSentence());

            // Legitimate sentence actually containing "Gemini Silicon" right around the hovered word passes
            AiExplainResult validBannerSent;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"Silicon","lang":"en","phonetic":"","lemma":"","dict_def":"","context_meaning":"硅","in_sentence":true,"sentence":"The new Gemini [[Silicon]] model launched today.","translation":"全新的 Gemini [[Silicon]] 模型今天发布了。","highlight_in_translation":"Silicon"})",
                bannerHit, validBannerSent));
            EXPECT_TRUE(validBannerSent.ok && validBannerSent.hasSentence());

            // Prose hit drifting to a different sentence sharing a non-adjacent word ("Helium") reverts to local sentence
            // and clears the mismatched translation so AiClient's MT recovery pass translates the true sentence.
            OcrHit bulletHit;
            bulletHit.found = true;
            bulletHit.word = "Silicon";
            bulletHit.hasSentenceContext = true;
            bulletHit.sentence = "Google literally just shipped Helium yesterday, but \"Silicon\" is already spotted in the upcoming element sequence.";
            bulletHit.wordOffsetInSentence = bulletHit.sentence.find("Silicon");
            bulletHit.wordLenInSentence = 7;
            bulletHit.lineWords = {
                { "Google", { 100, 160, 155, 178 } }, { "literally", { 160, 160, 225, 178 } },
                { "just", { 230, 160, 265, 178 } }, { "shipped", { 270, 160, 335, 178 } },
                { "Helium", { 340, 160, 398, 178 } }, { "yesterday,", { 404, 160, 488, 178 } },
                { "but", { 494, 160, 524, 178 } }, { "\"Silicon\"", { 530, 160, 602, 178 } },
                { "is", { 608, 160, 624, 178 } }, { "already", { 630, 160, 692, 178 } }
            };
            bulletHit.wordRect = { 536, 160, 596, 178 };
            bulletHit.spatialLinesContext = "[CUR] Google literally just shipped Helium yesterday, but \"[[Silicon]]\" is already";

            // Vision prompt preserves `[CUR]` and `[[...]]` markers on prose hits
            const std::string proseVisPrompt = ai_detail::buildVisionUserPrompt(
                "Lead", "", bulletHit, /*ocrHasSafeSentence=*/true, "dict hint", /*includeOcrTextHints=*/true);
            EXPECT_TRUE(proseVisPrompt.find("[[Silicon]]") != std::string::npos);

            AiExplainResult driftedProseRes;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"Silicon","lang":"en","phonetic":"","lemma":"","dict_def":"","context_meaning":"硅","in_sentence":true,"sentence":"so yeah, Helium didn't even last a day before the [[Silicon]] hype started.","translation":"所以，氦在[[硅]]热潮开始前甚至都没撑过一天。","highlight_in_translation":"硅"})",
                bulletHit, driftedProseRes));
            EXPECT_TRUE(driftedProseRes.ok && driftedProseRes.hasSentence());
            EXPECT_EQ(driftedProseRes.sentence.text, bulletHit.sentence);
            EXPECT_TRUE(driftedProseRes.translation.text.empty());

            // Unspaced CJK banner drift is also caught cleanly
            OcrHit cjkBanner;
            cjkBanner.found = true;
            cjkBanner.word = "\xE7\xA1\x85"; // 硅
            cjkBanner.sentence = "\xE8\xB0\xB7\xE6\xAD\x8C\xE7\xA1\x85"; // 谷歌硅
            cjkBanner.wordOffsetInSentence = 6;
            cjkBanner.wordLenInSentence = 3;
            cjkBanner.hasSentenceContext = false;
            AiExplainResult cjkDriftRes;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"硅","lang":"zh","phonetic":"","lemma":"","dict_def":"","context_meaning":"silicon","in_sentence":true,"sentence":"所以[[硅]]热潮开始前甚至都没撑过一天。","translation":"So before the [[silicon]] hype even started.","highlight_in_translation":"silicon"})",
                cjkBanner, cjkDriftRes));
            EXPECT_TRUE(cjkDriftRes.ok && !cjkDriftRes.hasSentence());

            // Mixed-script chat line stripping a leading nickname still passes grounding
            OcrHit chatJa;
            chatJa.found = true;
            chatJa.word = "\xE5\x8C\xBB\xE8\x80\x85"; // 医者
            chatJa.sentence = "User123 \xE3\x81\x8A\xE5\x8C\xBB\xE8\x80\x85\xE3\x81\x95\xE3\x82\x93\xE3\x81\x8C\xE5\x85\xA5\xE3\x81\xA3\xE3\x81\xA6\xE3\x81\x8D\xE3\x81\xA6";
            chatJa.wordOffsetInSentence = chatJa.sentence.find(chatJa.word);
            chatJa.wordLenInSentence = chatJa.word.size();
            chatJa.hasSentenceContext = true;
            AiExplainResult chatJaRes;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"お医者","lang":"ja","phonetic":"おいしゃ","lemma":"","dict_def":"","context_meaning":"兽医","in_sentence":true,"sentence":"お[[医者]]さんが入ってきて注射だと察した猫","translation":"察觉到[[兽医]]进来了要打针的猫","highlight_in_translation":"兽医"})",
                chatJa, chatJaRes));
            EXPECT_TRUE(chatJaRes.ok && chatJaRes.hasSentence());

            // Multi-line unpunctuated Japanese tweet with parenthetical Pinyin on earlier lines (`もしかして熊猫太郎？`):
            // LLM isolating the hovered line must NOT be falsely rejected as drifted by off-line Pinyin/Kana anchors,
            // while a truly drifted `もしかして` sentence from elsewhere is still rejected.
            OcrHit multiJa;
            multiJa.found = true;
            multiJa.fromDirectText = true;
            multiJa.word = "も";
            multiJa.hasSentenceContext = true;
            multiJa.sentence =
                "女の中国人：熊猫妹(xióng māo mèi,パンダの女の子) 男の中国人←これ見たことないもしかして熊猫太郎？";
            multiJa.wordOffsetInSentence = multiJa.sentence.rfind("も");
            multiJa.wordLenInSentence = 3;
            multiJa.spatialLinesContext =
                "男の韓国人：泡菜欧巴(pào cài ǒu bà,キムチのオッパ、キムチのイケメン)\n"
                "女の中国人：熊猫妹(xióng māo mèi,パンダの女の子)\n"
                "男の中国人←これ見たことない\n"
                "[[も]]しかして熊猫太郎？";
            AiExplainResult moshiRes;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"もしかして","lang":"ja","phonetic":"もしかして /moshikashite/","lemma":"","dict_def":"adv. 莫非，或者，说不定","context_meaning":"莫非，难道（表示某种猜测）","in_sentence":true,"sentence":"[[もしかして]]熊猫太郎？","translation":"[[莫非]]是熊猫太郎？","highlight_in_translation":"莫非"})",
                multiJa, moshiRes));
            EXPECT_TRUE(moshiRes.ok && moshiRes.hasSentence());
            EXPECT_EQ(moshiRes.word, std::string("もしかして"));
            EXPECT_EQ(moshiRes.sentence.text, std::string("もしかして熊猫太郎？"));
            EXPECT_EQ(extractFirstHl(moshiRes.sentence), std::string("もしかして"));
            EXPECT_EQ(moshiRes.translation.text, std::string("莫非是熊猫太郎？"));
            EXPECT_EQ(extractFirstHl(moshiRes.translation), std::string("莫非"));

            // True drift to a different `もしかして` sentence not matching hovered line neighbors (`熊猫太郎`) is still caught,
            // and fallback highlights the expanded target word (`もしかして`) in the local sentence.
            AiExplainResult moshiDrift;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"もしかして","lang":"ja","phonetic":"moshikashite","lemma":"","dict_def":"adv. 莫非","context_meaning":"莫非","in_sentence":true,"sentence":"[[もしかして]]今日は雨が降るのかな？","translation":"[[莫非]]今天要下雨吗？","highlight_in_translation":"莫非"})",
                multiJa, moshiDrift));
            EXPECT_EQ(moshiDrift.sentence.text, multiJa.sentence);
            EXPECT_EQ(extractFirstHl(moshiDrift.sentence), std::string("もしかして"));
            EXPECT_TRUE(moshiDrift.translation.text.empty());

            // Long single-line CJK/Japanese sentence with distant Latin parenthetical (>30 chars before cursor)
            // must pass grounding even without spatialLinesContext.
            OcrHit longMixed;
            longMixed.found = true;
            longMixed.word = "試して";
            longMixed.hasSentenceContext = true;
            longMixed.sentence = "Protenix (open source) に基づく新しいタンパク質構造予測モデルが公開されたので早速試してみた。";
            longMixed.wordOffsetInSentence = longMixed.sentence.find("試して");
            longMixed.wordLenInSentence = std::string("試して").size();
            AiExplainResult longMixedRes;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"試して","lang":"ja","phonetic":"ためして","lemma":"試す","dict_def":"v. 尝试","context_meaning":"试用","in_sentence":true,"sentence":"Protenix (open source) に基づく新しいタンパク質構造予測モデルが公開されたので早速[[試して]]みた。","translation":"基于 Protenix (open source) 的新蛋白质结构预测模型公开了，所以立刻[[试用]]了一下。","highlight_in_translation":"试用"})",
                longMixed, longMixedRes));
            EXPECT_TRUE(longMixedRes.ok && !longMixedRes.translation.text.empty());

            // 1-word chat utterance after stripping speaker handle (`Alice: [[なんで]]？` -> `[[なんで]]？`) passes
            OcrHit shortChatLine;
            shortChatLine.found = true;
            shortChatLine.fromDirectText = true;
            shortChatLine.word = "なんで";
            shortChatLine.hasSentenceContext = true;
            shortChatLine.paragraphContext = "Alice: なんで？";
            shortChatLine.hoveredLine = "Alice: なんで？";
            shortChatLine.sentence = "Alice: なんで？";
            shortChatLine.wordOffsetInParagraph = shortChatLine.paragraphContext.find("なんで");
            shortChatLine.wordLenInParagraph = std::string("なんで").size();
            shortChatLine.wordOffsetInLine = shortChatLine.wordOffsetInParagraph;
            shortChatLine.wordLenInLine = shortChatLine.wordLenInParagraph;
            AiExplainResult shortChatParsed;
            EXPECT_TRUE(parseAiExplainJson(
                R"({"word":"なんで","lang":"ja","phonetic":"なんで","lemma":"","dict_def":"adv. 为什么","context_meaning":"为什么","in_sentence":true,"sentence":"[[なんで]]？","translation":"[[为什么]]？","highlight_in_translation":"为什么"})",
                shortChatLine, shortChatParsed));
            EXPECT_EQ(shortChatParsed.sentence.text, std::string("なんで？"));
            EXPECT_EQ(shortChatParsed.translation.text, std::string("为什么？"));
        }
    }
}
