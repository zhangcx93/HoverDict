#include "test_harness.h"

#include "ai/ai_client.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

#include <string>
#include <vector>

using namespace hoverdict;

void testMultilingualCodeMathAndFallbackOcr() {
    EXPECT_TRUE(!looksLikeMojibakeToken("d\xC3\xBC\xC5\x9F\xC3\xBCn\xC3\xBC\xC5\x9F"));
    EXPECT_TRUE(!looksLikeMojibakeToken("g\xC3\xB6r\xC3\xBCnt\xC3\xBCleme"));
    EXPECT_TRUE(!looksLikeMojibakeToken("\xC3\xA7\xC3\xB6z\xC3\xBCmleme"));
    EXPECT_TRUE(!looksLikeMojibakeToken("\xC4\xB0stanbul'da"));
    EXPECT_TRUE(looksLikeMojibakeToken("eJ12Jl"));
    EXPECT_TRUE(looksLikeMojibakeToken("CIS-iJl"));
    EXPECT_TRUE(!looksLikeMojibakeToken("base64Encode"));
    EXPECT_TRUE(!looksLikeMojibakeToken("utf8ToWide"));
    EXPECT_TRUE(!looksLikeMojibakeToken("H2O"));
    EXPECT_EQ(cleanLookupToken("\xC3\xB6\xC4\x9Frenci,"), std::string("\xC3\xB6\xC4\x9Frenci"));
    EXPECT_EQ(cleanLookupToken("\xC3\xA7\xC3\xB6z\xC3\xBCmleme."), std::string("\xC3\xA7\xC3\xB6z\xC3\xBCmleme"));

    {
        OcrLineBox trLine{ "", {
            { "Algoritmalar,", { 20, 40, 140, 62 } }, { "metin,", { 148, 40, 210, 62 } },
            { "ses", { 218, 40, 250, 62 } }, { "vb.", { 258, 40, 286, 62 } },
            { "verileri", { 294, 40, 368, 62 } }, { "\xC3\xA7\xC3\xB6z\xC3\xBCmleyebilir.", { 376, 40, 520, 62 } }
        }, { 20, 40, 620, 62 } };
        OcrPickupOptions trOpts{ { "tr", "en" } };
        OcrHit hit = extractHoveredWordAndSentence({ trLine }, 440, 51, 96, nullptr, trOpts);
        EXPECT_TRUE(hit.found);
        EXPECT_EQ(hit.word, std::string("\xC3\xA7\xC3\xB6z\xC3\xBCmleyebilir"));
        EXPECT_TRUE(hit.sentence.find("Algoritmalar") != std::string::npos);
        EXPECT_TRUE(hit.sentence.find("vb.") != std::string::npos);
    }

    {
        OcrLineBox zhLine{ "", {
            { "\xE6\x88\x91", { 20, 40, 44, 64 } }, { "\xE4\xBB\xAC", { 44, 40, 68, 64 } },
            { "\xE5\x9C\xA8", { 68, 40, 92, 64 } }, { "PyTorch", { 98, 40, 178, 64 } },
            { "\xE4\xB8\xAD", { 184, 40, 208, 64 } }, { "\xE5\xAE\x9E", { 208, 40, 232, 64 } },
            { "\xE7\x8E\xB0", { 232, 40, 256, 64 } }, { "\xE7\xA5\x9E", { 256, 40, 280, 64 } },
            { "\xE7\xBB\x8F", { 280, 40, 304, 64 } }, { "\xE7\xBD\x91", { 304, 40, 328, 64 } },
            { "\xE7\xBB\x9C", { 328, 40, 352, 64 } }, { "\xE3\x80\x82", { 352, 40, 370, 64 } }
        }, { 20, 40, 420, 64 } };
        OcrPickupOptions zhOpts{ { "zh", "en" } };
        auto knownFn = [](const std::string& w) {
            return w == "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C" || w == "PyTorch";
        };
        OcrHit zhCompound = extractHoveredWordAndSentence({ zhLine }, 290, 52, 96, knownFn, zhOpts);
        EXPECT_TRUE(zhCompound.found && !zhCompound.isProvisionalCjkChar);
        EXPECT_EQ(zhCompound.word, std::string("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C"));

        OcrHit mixedEn = extractHoveredWordAndSentence({ zhLine }, 135, 52, 96, knownFn, zhOpts);
        EXPECT_TRUE(mixedEn.found);
        EXPECT_EQ(mixedEn.word, std::string("PyTorch"));
    }

    {
        OcrLineBox arLine{ "", {
            { "AI", { 20, 40, 50, 66 } },
            { "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1", { 64, 40, 148, 66 } },
            { "\xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A", { 156, 40, 270, 66 } }
        }, { 20, 40, 300, 66 } };
        OcrPickupOptions enZhTr{ { "en", "zh", "tr" } };
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arLine }, 100, 52, 96, nullptr, enZhTr).found);

        OcrPickupOptions withAr{ { "ar", "en" } };
        OcrHit arHit = extractHoveredWordAndSentence({ arLine }, 100, 52, 96, nullptr, withAr);
        EXPECT_TRUE(arHit.found);
        EXPECT_EQ(arHit.word, std::string("\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1"));

        OcrLineBox arHalluc{ "", { { "ISj", { 20, 40, 72, 66 } }, { "Jl", { 84, 40, 120, 66 } } }, { 20, 40, 220, 66 } };
        auto noDict = [](const std::string&) { return false; };
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 45, 52, 96, noDict, enZhTr).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 100, 52, 96, noDict, enZhTr).found);
    }

    {
        EXPECT_TRUE(!looksLikeGarbledOcrText("L(\xCE\xB8) = \xCE\xA3_i \xCE\xB1_i log p(y_i|x_i) defines the regularized objective."));
        OcrLineBox mathLine{ "", {
            { "L(\xCE\xB8)", { 20, 40, 68, 64 } }, { "=", { 74, 40, 90, 64 } },
            { "\xCE\xA3_i", { 96, 40, 130, 64 } }, { "f(x)=convex(x)+g(y)", { 140, 40, 340, 64 } },
            { "defines", { 350, 40, 425, 64 } }, { "the", { 433, 40, 468, 64 } },
            { "regularized", { 476, 40, 586, 64 } }, { "objective.", { 594, 40, 690, 64 } }
        }, { 20, 40, 720, 64 } };
        OcrHit hReg = extractHoveredWordAndSentence({ mathLine }, 530, 52, 96);
        EXPECT_TRUE(hReg.found);
        EXPECT_EQ(hReg.word, std::string("regularized"));
        EXPECT_TRUE(hReg.sentence.find("objective") != std::string::npos);

        OcrHit hConv = extractHoveredWordAndSentence({ mathLine }, 220, 52, 96);
        EXPECT_TRUE(hConv.found);
        EXPECT_EQ(hConv.word, std::string("convex"));
    }

    {
        OcrLineBox codeLine{ "", {
            { "dictMgr_.compute_gradient(loss_tensor);", { 20, 40, 420, 62 } },
            { "std::unordered_map<std::string,int>", { 436, 40, 756, 62 } }
        }, { 20, 40, 760, 62 } };
        EXPECT_EQ(extractHoveredWordAndSentence({ codeLine }, 230, 51, 96).word, std::string("gradient"));
        EXPECT_EQ(extractHoveredWordAndSentence({ codeLine }, 360, 51, 96).word, std::string("tensor"));
        EXPECT_EQ(extractHoveredWordAndSentence({ codeLine }, 520, 51, 96).word, std::string("unordered"));

        OcrLineBox camelLine{ "", { { "isResilientNode", { 20, 80, 170, 102 } }, { "PyTorch", { 190, 80, 260, 102 } } }, { 20, 80, 320, 102 } };
        EXPECT_EQ(extractHoveredWordAndSentence({ camelLine }, 80, 91, 96).word, std::string("Resilient"));
        EXPECT_EQ(extractHoveredWordAndSentence({ camelLine }, 225, 91, 96).word, std::string("PyTorch"));
    }

    {
        auto smallDict = [](const std::string& w) {
            return w == "deploy" || w == "pipeline" || w == "using" || w == "text";
        };
        OcrLineBox arHalluc{ "", {
            { "CIS-WI", { 20, 40, 110, 66 } }, { "ISj", { 120, 40, 170, 66 } },
            { "Jl", { 180, 40, 220, 66 } }, { "cISjJl", { 230, 40, 340, 66 } }
        }, { 20, 40, 360, 66 } };
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 60, 52, 96, smallDict).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 145, 52, 96, smallDict).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 200, 52, 96, smallDict).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 285, 52, 96, smallDict).found);

        OcrLineBox realLine{ "", {
            { "HWND", { 20, 80, 80, 104 } }, { "UTF-8", { 96, 80, 160, 104 } },
            { "co-op", { 176, 80, 240, 104 } }, { "NON-LINEAR", { 256, 80, 360, 104 } },
            { "CI-CD", { 376, 80, 440, 104 } }, { "pipeline", { 456, 80, 550, 104 } }
        }, { 20, 80, 620, 104 } };
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 50, 92, 96, smallDict).word, std::string("HWND"));
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 128, 92, 96, smallDict).word, std::string("UTF"));
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 208, 92, 96, smallDict).word, std::string("co-op"));
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 308, 92, 96, smallDict).word, std::string("NON-LINEAR"));
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 408, 92, 96, smallDict).word, std::string("CI-CD"));
    }
}

void testScientificIdentifiersAndSentencePreservation() {
    const char* validIds[] = {
        "iGluSnFR3", "iGluSnR3", "(pAAV9-hSyn-FLEX-", "iGluSnFR3-v857-SGZ",
        "pAAV1-Syn-Flex-NES-jRGECO1a-WPRE-SV40", "jRGECO1a", "GCaMP6s",
        "jGCaMP8m", "mCherry", "eGFP", "mRNA", "cDNA", "dCas9", "iPhone16"
    };
    for (const char* s : validIds) EXPECT_TRUE(!looksLikeMojibakeToken(s));

    const char* badIds[] = { "fN3A\xC3\x85-}\xC3\xA4Yyf+Z", "bE9LlCu", "eJ12Jl", "CIS-iJl", "rsor*QWi" };
    for (const char* s : badIds) EXPECT_TRUE(looksLikeMojibakeToken(s));

    const std::string sent1 =
        "Cre-dependent adeno-associated viral vectors (pAAV9-hSyn-FLEX-iGluSnFR3-v857-SGZ 175182, "
        "pAAV1-Syn-Flex-NES-jRGECO1a-WPRE-SV40 100853; Addgene) were injected into ALM.";
    const std::string sent2 =
        "Two mice (n = 12 sessions) were only injected with iGluSnFR3 and were included in some analyses.";
    EXPECT_TRUE(!looksLikeGarbledOcrText(sent1));
    EXPECT_TRUE(!looksLikeGarbledOcrText(sent2));
    EXPECT_TRUE(!looksLikeGarbledOcrText(
        "Two mice (n = 12 sessions) were only injected with bE9LlCu and were included in some analyses."));
    EXPECT_TRUE(looksLikeGarbledOcrText("eJ12Jl Jl CIS-iJl"));

    EXPECT_EQ(cleanLookupToken("iGluSnFR3"), std::string("iGluSnFR3"));
    EXPECT_EQ(cleanLookupToken("jRGECO1a"), std::string("jRGECO1a"));
    EXPECT_EQ(cleanLookupToken("GCaMP6s"), std::string("GCaMP6s"));
    EXPECT_EQ(cleanLookupToken("pAAV9"), std::string("pAAV9"));
    EXPECT_EQ(cleanLookupToken("mCherry"), std::string("mCherry"));
    EXPECT_EQ(cleanLookupToken("eGFP"), std::string("eGFP"));
    EXPECT_EQ(cleanLookupToken("mRNA"), std::string("mRNA"));
    EXPECT_EQ(cleanLookupToken("AlphaFold3"), std::string("AlphaFold3"));
    EXPECT_EQ(cleanLookupToken("analyses2"), std::string("analyses"));
    EXPECT_EQ(cleanLookupToken("UTF-8"), std::string("UTF"));

    {
        auto smallDict = [](const std::string& w) {
            std::string lo = toLowerAscii(w);
            return lo == "viral" || lo == "vectors" || lo == "were" || lo == "injected" ||
                   lo == "into" || lo == "two" || lo == "mice" || lo == "sessions" ||
                   lo == "only" || lo == "with" || lo == "and" || lo == "included" ||
                   lo == "some" || lo == "analyses";
        };
        OcrLineBox l1{ "", { { "Cre-dependent", { 20, 20, 145, 44 } }, { "adeno-associated", { 155, 20, 300, 44 } },
                             { "viral", { 310, 20, 355, 44 } }, { "vectors", { 365, 20, 430, 44 } },
                             { "(pAAV9-hSyn-FLEX-", { 440, 20, 620, 44 } } }, { 20, 20, 620, 44 } };
        OcrLineBox l2{ "", { { "iGluSnFR3-v857-SGZ", { 20, 50, 210, 74 } }, { "175182,", { 220, 50, 290, 74 } },
                             { "pAAV1-Syn-Flex-NES-jRGECO1a-", { 300, 50, 620, 74 } } }, { 20, 50, 620, 74 } };
        OcrLineBox l3{ "", { { "WPRE-SV40", { 20, 80, 130, 104 } }, { "100853;", { 140, 80, 210, 104 } },
                             { "Addgene)", { 220, 80, 305, 104 } }, { "were", { 315, 80, 360, 104 } },
                             { "injected", { 370, 80, 440, 104 } }, { "into", { 450, 80, 488, 104 } },
                             { "ALM.", { 498, 80, 545, 104 } }, { "Two", { 555, 80, 595, 104 } },
                             { "mice", { 600, 80, 645, 104 } } }, { 20, 80, 620, 104 } };
        OcrLineBox l4{ "", { { "(n", { 20, 110, 42, 134 } }, { "=", { 48, 110, 62, 134 } },
                             { "12", { 68, 110, 92, 134 } }, { "sessions)", { 98, 110, 185, 134 } },
                             { "were", { 195, 110, 240, 134 } }, { "only", { 250, 110, 290, 134 } },
                             { "injected", { 300, 110, 370, 134 } }, { "with", { 380, 110, 420, 134 } },
                             { "iGluSnFR3", { 430, 110, 520, 134 } }, { "and", { 530, 110, 565, 134 } },
                             { "were", { 575, 110, 615, 134 } }, { "included", { 620, 110, 695, 134 } } }, { 20, 110, 645, 134 } };
        OcrLineBox l5{ "", { { "in", { 20, 140, 40, 164 } }, { "some", { 48, 140, 96, 164 } },
                             { "analyses.", { 104, 140, 195, 164 } } }, { 20, 140, 200, 164 } };
        std::vector<OcrLineBox> para = { l1, l2, l3, l4, l5 };

        OcrHit hGlu = extractHoveredWordAndSentence(para, 475, 122, 96, smallDict);
        EXPECT_TRUE(hGlu.found && hGlu.hasSentenceContext);
        EXPECT_EQ(hGlu.word, std::string("iGluSnFR3"));
        EXPECT_EQ(hGlu.sentence, sent2);

        OcrHit hInc = extractHoveredWordAndSentence(para, 655, 122, 96, smallDict);
        EXPECT_TRUE(hInc.found && hInc.hasSentenceContext);
        EXPECT_EQ(hInc.word, std::string("included"));
        EXPECT_EQ(hInc.sentence, sent2);

        OcrHit hVec = extractHoveredWordAndSentence(para, 65, 62, 96, smallDict);
        EXPECT_TRUE(hVec.found && hVec.hasSentenceContext);
        EXPECT_EQ(hVec.word, std::string("iGluSnFR3"));
        EXPECT_TRUE(hVec.sentence.find("pAAV9-hSyn-FLEX-iGluSnFR3-v857-SGZ") != std::string::npos);

        OcrHit hRgeco = extractHoveredWordAndSentence(para, 575, 62, 96, smallDict);
        EXPECT_TRUE(hRgeco.found);
        EXPECT_EQ(hRgeco.word, std::string("jRGECO1a"));

        OcrLineBox bioHdr{ "", { { "mRNA", { 20, 20, 90, 44 } }, { "eGFP", { 110, 20, 180, 44 } } }, { 20, 20, 200, 44 } };
        EXPECT_EQ(extractHoveredWordAndSentence({ bioHdr }, 55, 32, 96, smallDict).word, std::string("mRNA"));
        EXPECT_EQ(extractHoveredWordAndSentence({ bioHdr }, 145, 32, 96, smallDict).word, std::string("eGFP"));
    }

    {
        OcrHit hint; hint.word = "iGluSnFR3"; hint.sentence = sent2; hint.hasSentenceContext = true;
        std::string raw =
            R"({"word":"iGluSnFR3","context_meaning":"第三代谷氨酸荧光指示剂（一种基因编码的神经递质传感器）","in_sentence":true,)"
            R"("sentence":"Two mice (n = 12 sessions) were only injected with [[iGluSnFR3]] and were included in some analyses.",)"
            R"("translation":"有两只小鼠（n = 12次实验）仅注射了[[iGluSnFR3]]，并被纳入了部分分析中。",)"
            R"("highlight_in_translation":"iGluSnFR3"})";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(raw, hint, res));
        EXPECT_TRUE(res.ok && res.hasSentence());
        EXPECT_EQ(res.word, std::string("iGluSnFR3"));
        EXPECT_EQ(res.sentence.text, sent2);
        EXPECT_TRUE(!res.translation.text.empty());
        EXPECT_EQ(res.translation.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(res.translation.text.substr(res.translation.highlights[0].start, res.translation.highlights[0].length),
                  std::string("iGluSnFR3"));
    }

    {
        OcrHit hint; hint.word = "bE9LlCu";
        std::string raw =
            R"({"word":"bE9LlCu","context_meaning":"实验样本编码","in_sentence":true,)"
            R"("sentence":"Sample [[bE9LlCu]] passed validation.",)"
            R"("translation":"样本[[bE9LlCu]]通过了验证。",)"
            R"("highlight_in_translation":"bE9LlCu"})";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(raw, hint, res));
        EXPECT_TRUE(res.hasSentence());
        EXPECT_EQ(res.sentence.text, std::string("Sample bE9LlCu passed validation."));
        EXPECT_TRUE(!res.translation.text.empty());
    }

    // Regression: Thai & unspaced Southeast Asian scripts must preserve full sentence context,
    // target word highlighting, and word-by-word alignments without requiring ASCII word spaces.
    {
        const std::string thaiWord = "\xE0\xB9\x80\xE0\xB8\x8A\xE0\xB8\xB7\xE0\xB9\x89\xE0\xB8\xAD\xE0\xB8\x8A\xE0\xB8\xB2\xE0\xB8\x95\xE0\xB8\xB4"; // เชื้อชาติ
        const std::string thaiSent =
            "\xE0\xB8\x84\xE0\xB8\xA7\xE0\xB8\xB2\xE0\xB8\xA1\xE0\xB8\x95\xE0\xB9\x88\xE0\xB8\xB2\xE0\xB8\x87"
            "\xE0\xB8\x82\xE0\xB8\xAD\xE0\xB8\x87\xE0\xB9\x81\xE0\xB8\x95\xE0\xB9\x88\xE0\xB8\xA5\xE0\xB9\x88\xE0\xB8\xB0"
            "\xE0\xB9\x80\xE0\xB8\x8A\xE0\xB8\xB7\xE0\xB9\x89\xE0\xB8\xAD\xE0\xB8\x8A\xE0\xB8\xB2\xE0\xB8\x95\xE0\xB8\xB4"
            "\xE0\xB8\xAA\xE0\xB8\xB8\xE0\xB8\x94\xE0\xB9\x86"; // ความต่างของแต่ล่ะเชื้อชาติสุดๆ
        EXPECT_TRUE(textLooksLikeSentenceContext(thaiSent, thaiWord, false));
        EXPECT_TRUE(!textLooksLikeSentenceContext(thaiWord, thaiWord, false));

        OcrHit thaiHint;
        std::string rawThaiJson =
            "{\"word\":\"" + thaiWord + "\","
            "\"phonetic\":\"/ch\xC9\xAF\xCC\x81\xCB\x90" "a-ch\xC3\xA2\xCB\x90t/\","
            "\"dict_def\":\"n. \xE7\xA7\x8D\xE6\x97\x8F\xEF\xBC\x9B\xE8\xA1\x80\xE7\xBB\x9F\xEF\xBC\x9B\xE6\xB0\x91\xE6\x97\x8F\","
            "\"context_meaning\":\"\xE7\xA7\x8D\xE6\x97\x8F\xEF\xBC\x9B\xE8\xA1\x80\xE7\xBB\x9F\","
            "\"in_sentence\":true,"
            "\"sentence\":\"\xE0\xB8\x84\xE0\xB8\xA7\xE0\xB8\xB2\xE0\xB8\xA1\xE0\xB8\x95\xE0\xB9\x88\xE0\xB8\xB2\xE0\xB8\x87"
            "\xE0\xB8\x82\xE0\xB8\xAD\xE0\xB8\x87\xE0\xB9\x81\xE0\xB8\x95\xE0\xB9\x88\xE0\xB8\xA5\xE0\xB9\x88\xE0\xB8\xB0"
            "[[" + thaiWord + "]]\xE0\xB8\xAA\xE0\xB8\xB8\xE0\xB8\x94\xE0\xB9\x86\","
            "\"translation\":\"\xE4\xB8\x8D\xE5\x90\x8C[[\xE7\xA7\x8D\xE6\x97\x8F]]\xE4\xB9\x8B\xE9\x97\xB4\xE7\x9A\x84\xE5\xB7\xAE\xE5\xBC\x82\xE5\xA4\xAA\xE5\xA4\xB8\xE5\xBC\xA0\xE4\xBA\x86\xE3\x80\x82\","
            "\"highlight_in_translation\":\"\xE7\xA7\x8D\xE6\x97\x8F\"}";
        AiExplainResult thaiRes;
        EXPECT_TRUE(parseAiExplainJson(rawThaiJson, thaiHint, thaiRes));
        EXPECT_TRUE(thaiRes.ok && thaiRes.hasSentence());
        EXPECT_EQ(thaiRes.word, thaiWord);
        EXPECT_EQ(thaiRes.sentence.text, thaiSent);
        EXPECT_EQ(thaiRes.sentence.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(thaiRes.sentence.text.substr(thaiRes.sentence.highlights[0].start,
                                               thaiRes.sentence.highlights[0].length), thaiWord);
        EXPECT_EQ(thaiRes.translation.highlights.size(), static_cast<size_t>(1));

        HighlightedText unbracketedThai = highlightWordInSentence(thaiSent, thaiWord);
        EXPECT_EQ(unbracketedThai.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(unbracketedThai.text.substr(unbracketedThai.highlights[0].start,
                                              unbracketedThai.highlights[0].length), thaiWord);

        // C++ must NEVER veto an LLM's explicit `in_sentence: true` on short 2-word utterances in any script,
        // while still rejecting a degenerate bare single-word echo.
        AiExplainResult shortChatRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"봐","context_meaning":"看","in_sentence":true,"sentence":"이거 [[봐]]","translation":"[[看]]这个","highlight_in_translation":"看"})",
            OcrHit{}, shortChatRes));
        EXPECT_TRUE(shortChatRes.ok && shortChatRes.hasSentence());
        EXPECT_EQ(shortChatRes.sentence.text, std::string("이거 봐"));

        AiExplainResult bareEchoRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Settings","context_meaning":"设置","in_sentence":true,"sentence":"[[Settings]]","translation":"[[设置]]","highlight_in_translation":"设置"})",
            OcrHit{}, bareEchoRes));
        EXPECT_TRUE(bareEchoRes.ok && !bareEchoRes.hasSentence());
    }

    // Regression: Japanese cross-script OCR corruption detection, Kana-bounded Kanji compounds,
    // and Chinese CC-CEDICT suppression on Japanese contexts ('著作'/'著作権' & '現在'/'現在地').
    {
        // 1) Chinese WinRT OCR hallucinating Japanese Kana as standalone CJK radicals/strokes & non-numeric '℃'
        EXPECT_TRUE(looksLikeGarbledOcrText(
            "14h ShOW translation @\xE6\xB0\xB5\xE5\x86\xAB\xE2\x84\x83\xE8\x91\x97\xE4\xBD\x9C\xE6\xA6\xB7\xE7\x9A\x84\xE9\x95\xBF\xE4\xB8\x86\xE5\x90\xBB\xE5\x8D\x9C\xE9\x81\x8E \xE2\x84\x83\xE7\xB5\xB6\xE5\xAF\xB9\xE5\xA4\x8A\xE4\xB9\x99\xE7\xB5\x84\xE5\x90\x88" "b\xE4\xB8\x96\xE4\xB9\x99\xE4\xB8\x86\xE4\xBA\x8C\xE4\xB8\x80\xE5\x86\xAB\xE5\xBD\x90\xE4\xB8\xBF\xE2\x84\x83\xE8\xA6\x8B\xE4\xB9\x99\xE5\x8C\x95\xE4\xB8\xBF\xE3\x80\x82"));
        EXPECT_TRUE(looksLikeGarbledOcrText(
            "ShOW translation @\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0\xE3\x80\x8D\xE5\x88\x80\xE8\x8B\xB1\xE8\xA8\x81\xE5\xB0\xBA\xE5\xB0\x8F\xE3\x80\x8CYou a re here \xE4\xBA\x8C\xE3\x80\x82"));
        // Real temperature values with digits must NOT be flagged as garbled
        EXPECT_TRUE(!looksLikeGarbledOcrText("\xE5\xAE\xA4\xE6\xB8\xA9\xE4\xBF\x9D\xE6\x8C\x81\xE5\x9C\xA8 25\xE2\x84\x83 \xE5\xB7\xA6\xE5\x8F\xB3\xE3\x80\x82"));

        // Unbalanced Japanese corner quotes 「...」 flag suspicious sentence boundary
        OcrHit unclosedCorner;
        unclosedCorner.found = true; unclosedCorner.word = "\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0"; unclosedCorner.hasSentenceContext = true;
        unclosedCorner.sentence = "\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0\xE3\x80\x8D\xE3\x81\xAE\xE8\x8B\xB1\xE8\xA8\xB3\xE3\x81\x8C\xE3\x80\x8CYou are here";
        EXPECT_TRUE(hasSuspiciousOcrSentenceBoundary(unclosedCorner));

        // 2) Clean Japanese OCR line with Kana must NOT let Chinese CC-CEDICT chop 3-Kanji '現在地' into 2-char '現在'
        auto zhOnlyKnown = [](const std::string& w) {
            return w == "\xE7\x8F\xBE\xE5\x9C\xA8" || w == "\xE8\x91\x97\xE4\xBD\x9C"; // 現在, 著作 in CC-CEDICT
        };
        std::vector<OcrLineBox> jaLines = {
            { "\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0\xE3\x80\x8D\xE3\x81\xAE\xE8\x8B\xB1\xE8\xA8\xB3\xE3\x81\x8C\xE3\x80\x8CYou are here\xE3\x80\x8D\xE3\x81\xAB\xE3\x81\xAA\xE3\x81\xA3\xE3\x81\xA6\xE3\x82\x8B\xE3\x80\x82", {
                { "\xE3\x80\x8C", { 100, 100, 116, 122 } },
                { "\xE7\x8F\xBE", { 117, 100, 138, 122 } },
                { "\xE5\x9C\xA8", { 139, 100, 160, 122 } },
                { "\xE5\x9C\xB0", { 161, 100, 182, 122 } },
                { "\xE3\x80\x8D\xE3\x81\xAE", { 183, 100, 222, 122 } },
                { "\xE8\x8B\xB1\xE8\xA8\xB3\xE3\x81\x8C", { 223, 100, 285, 122 } }
            }, { 100, 100, 285, 122 } }
        };
        OcrPickupOptions jaOpts;
        jaOpts.sourceLanguages = { "en", "zh", "ja" };
        OcrHit jaHit = extractHoveredWordAndSentence(jaLines, 128, 110, 96, zhOnlyKnown, jaOpts);
        EXPECT_TRUE(jaHit.found);
        EXPECT_EQ(jaHit.word, std::string("\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0")); // Full 現在地 preserved!

        // 3) stripMismatchedChineseDictForContext strips Chinese CC-CEDICT on Japanese Kana sentences
        //    while keeping CC-CEDICT intact on real Chinese sentences
        DictEntry cedictEntry;
        cedictEntry.found = true;
        cedictEntry.headword = "\xE7\x8F\xBE\xE5\x9C\xA8";
        cedictEntry.queriedWord = "\xE7\x8F\xBE\xE5\x9C\xA8";
        cedictEntry.phonetic = "xi\xC3\xA0n z\xC3\xA0i";
        cedictEntry.source = "CC-CEDICT";
        cedictEntry.senses.push_back({ "", "", "now; at present; currently" });

        DictEntry zhKeep = cedictEntry;
        EXPECT_TRUE(!stripMismatchedChineseDictForContext(zhKeep, "\xE4\xBB\x96\xE7\x8F\xBE\xE5\x9C\xA8\xE4\xB8\x8D\xE5\x9C\xA8\xE5\xAE\xB6\xE3\x80\x82"));
        EXPECT_TRUE(zhKeep.found);

        DictEntry jaStrip = cedictEntry;
        EXPECT_TRUE(stripMismatchedChineseDictForContext(jaStrip, jaLines[0].text));
        EXPECT_TRUE(!jaStrip.found && jaStrip.phonetic.empty() && jaStrip.senses.empty());

        // 4) Outer-punct-attached Kanji boxes (e.g. ["「現", "在", "地」", "の"]) still group full '現在地'
        //    with exact sentence span, while separate adjacent quoted words ["「現在」", "「未来」"] never merge!
        std::vector<OcrLineBox> attachedQuoteJa = {
            { "\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0\xE3\x80\x8D\xE3\x81\xAE\xE7\xA2\xBA\xE8\xAA\x8D\xE3\x80\x82", {
                { "\xE3\x80\x8C\xE7\x8F\xBE", { 100, 100, 138, 122 } }, // 「現
                { "\xE5\x9C\xA8",             { 139, 100, 160, 122 } }, // 在
                { "\xE5\x9C\xB0\xE3\x80\x8D", { 161, 100, 198, 122 } }, // 地」
                { "\xE3\x81\xAE",             { 199, 100, 220, 122 } }, // の
                { "\xE7\xA2\xBA\xE8\xAA\x8D\xE3\x80\x82", { 221, 100, 282, 122 } } // 確認。
            }, { 100, 100, 282, 122 } }
        };
        for (int hx : { 130, 149, 168 }) {
            OcrHit attHit = extractHoveredWordAndSentence(attachedQuoteJa, hx, 110, 96, zhOnlyKnown, jaOpts);
            EXPECT_TRUE(attHit.found);
            EXPECT_EQ(attHit.word, std::string("\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0"));
            EXPECT_EQ(attHit.sentence.substr(attHit.wordOffsetInSentence, attHit.wordLenInSentence),
                      std::string("\xE7\x8F\xBE\xE5\x9C\xA8\xE5\x9C\xB0"));
            EXPECT_TRUE(!hasSuspiciousOcrSentenceBoundary(attHit));
        }

        std::vector<OcrLineBox> separateQuotedCjk = {
            { "\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE3\x80\x8D\xE3\x80\x8C\xE6\x9C\xAA\xE6\x9D\xA5\xE3\x80\x8D\xE3\x81\xAE\xE9\x81\xB8\xE6\x8A\x9E\xE3\x80\x82", {
                { "\xE3\x80\x8C\xE7\x8F\xBE\xE5\x9C\xA8\xE3\x80\x8D", { 100, 100, 180, 122 } }, // 「現在」
                { "\xE3\x80\x8C\xE6\x9C\xAA\xE6\x9D\xA5\xE3\x80\x8D", { 182, 100, 262, 122 } }, // 「未来」
                { "\xE3\x81\xAE\xE9\x81\xB8\xE6\x8A\x9E\xE3\x80\x82", { 264, 100, 344, 122 } }
            }, { 100, 100, 344, 122 } }
        };
        OcrHit sepHit = extractHoveredWordAndSentence(separateQuotedCjk, 140, 110, 96, nullptr, jaOpts);
        EXPECT_TRUE(sepHit.found);
        EXPECT_EQ(sepHit.word, std::string("\xE7\x8F\xBE\xE5\x9C\xA8"));

        // 5) Multi-sentence Japanese dialogue with 「...。」 and 『...？』 keeps closing corner quotes balanced
        //    on sentence 1 and strips them cleanly from sentence 2 (zero false suspicious-boundary flags!)
        std::vector<OcrLineBox> dialogueJa = {
            { "\xE3\x80\x8C\xE6\x98\xA8\xE6\x97\xA5\xE3\x81\xAF\xE9\x9B\xA8\xE3\x81\xA0\xE3\x81\xA3\xE3\x81\x9F\xE3\x80\x82\xE3\x80\x8D\xE4\xBB\x8A\xE6\x97\xA5\xE3\x81\xAF\xE6\x99\xB4\xE3\x82\x8C\xE3\x81\xA6\xE3\x81\x84\xE3\x82\x8B\xE3\x80\x82", {
                { "\xE3\x80\x8C\xE6\x98\xA8\xE6\x97\xA5", { 100, 100, 160, 122 } }, // 「昨日
                { "\xE3\x81\xAF\xE9\x9B\xA8\xE3\x81\xA0\xE3\x81\xA3\xE3\x81\x9F\xE3\x80\x82\xE3\x80\x8D", { 161, 100, 290, 122 } }, // は雨だった。」
                { "\xE4\xBB\x8A\xE6\x97\xA5",             { 292, 100, 336, 122 } }, // 今日
                { "\xE3\x81\xAF\xE6\x99\xB4\xE3\x82\x8C\xE3\x81\xA6\xE3\x81\x84\xE3\x82\x8B\xE3\x80\x82", { 337, 100, 466, 122 } } // は晴れている。
            }, { 100, 100, 466, 122 } }
        };
        OcrHit s1Hit = extractHoveredWordAndSentence(dialogueJa, 140, 110, 96, nullptr, jaOpts);
        EXPECT_TRUE(s1Hit.found);
        EXPECT_EQ(s1Hit.sentence, std::string("\xE3\x80\x8C\xE6\x98\xA8\xE6\x97\xA5\xE3\x81\xAF\xE9\x9B\xA8\xE3\x81\xA0\xE3\x81\xA3\xE3\x81\x9F\xE3\x80\x82\xE3\x80\x8D"));
        EXPECT_TRUE(!hasSuspiciousOcrSentenceBoundary(s1Hit));

        OcrHit s2Hit = extractHoveredWordAndSentence(dialogueJa, 314, 110, 96, nullptr, jaOpts);
        EXPECT_TRUE(s2Hit.found);
        EXPECT_EQ(s2Hit.sentence, std::string("\xE4\xBB\x8A\xE6\x97\xA5\xE3\x81\xAF\xE6\x99\xB4\xE3\x82\x8C\xE3\x81\xA6\xE3\x81\x84\xE3\x82\x8B\xE3\x80\x82"));
        EXPECT_TRUE(!hasSuspiciousOcrSentenceBoundary(s2Hit));

        // 6) Polish sentence starting with uppercase Ł (U+0141, odd codepoint) with lowercase ł (U+0142) words
        //    is recognized as genuine prose rather than title-case menu labels
        EXPECT_TRUE(textLooksLikeSentenceContext(
            "\xC5\x81" "atwo zauwa\xC5\xBCy\xC4\x87 ma\xC5\x82y b\xC5\x82\xC4\x85" "d w kodzie", "zauwa\xC5\xBCy\xC4\x87", false));
    }

    // Regression: Unified multilingual script taxonomy, Korean/Hebrew/Indic/Greek/Arabic pickup,
    // multi-engine scoring, sentence boundaries, visual-width clamping, and script-aware sentence context.
    {
        // 1) Space-delimited Hangul must NEVER be classified as unspaced or Han-only Chinese
        EXPECT_TRUE(!isUnspacedDominantUtf8("\xEC\xA7\x80\xEA\xB8\x88 \xEA\xB0\x80."));               // 지금 가.
        EXPECT_TRUE(!isUnspacedDominantUtf8("\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84 \xEB\x8C\x80\xED\x86\xB5\xEB\xA0\xB9")); // 트럼프 대통령
        EXPECT_TRUE(isUnspacedDominantUtf8("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82"));
        EXPECT_TRUE(isUnspacedDominantUtf8("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88"));
        EXPECT_TRUE(isHanDominantUtf8("\xE8\xBF\x99\xE4\xB8\xAA API \xE5\xBE\x88\xE7\xA8\xB3\xE5\xAE\x9A"));
        EXPECT_TRUE(!isHanDominantUtf8("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88"));
        EXPECT_TRUE(!isHanDominantUtf8("\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84 \xEB\x8C\x80\xED\x86\xB5\xEB\xA0\xB9"));

        // 2) Non-ASCII punctuation stripping & world-script tokenization (Arabic, Devanagari, Hebrew, Greek)
        EXPECT_EQ(cleanLookupToken("\xD8\xAD\xD8\xA7\xD9\x84\xD9\x83\xD8\x9F"), std::string("\xD8\xAD\xD8\xA7\xD9\x84\xD9\x83")); // حالك؟ -> حالك
        EXPECT_EQ(cleanLookupToken("\xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87\xE0\xA5\xA4"),
                  std::string("\xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87")); // नमस्ते। -> नमस्ते
        EXPECT_EQ(cleanLookupToken("\xCE\xB8"), std::string("")); // Single Greek math variable θ still skipped
        EXPECT_EQ(cleanLookupToken("\xCE\x95\xCE\xBB\xCE\xBB\xCE\xAC\xCE\xB4\xCE\xB1,"),
                  std::string("\xCE\x95\xCE\xBB\xCE\xBB\xCE\xAC\xCE\xB4\xCE\xB1")); // Ελλάδα, -> Ελλάδα

        // World scripts with combining marks / RTL pick up cleanly when enabled
        OcrLineBox hiLine{ "", {
            { "\xE0\xA4\xB5\xE0\xA4\xB9", { 20, 40, 60, 64 } },
            { "\xE0\xA4\x98\xE0\xA4\xB0", { 68, 40, 108, 64 } },
            { "\xE0\xA4\x97\xE0\xA4\xAF\xE0\xA4\xBE\xE0\xA5\xA4", { 116, 40, 176, 64 } }
        }, { 20, 40, 176, 64 } }; // वह घर गया।
        OcrHit hiHit = extractHoveredWordAndSentence({ hiLine }, 140, 52, 96, nullptr, OcrPickupOptions{ { "hi", "en" } });
        EXPECT_TRUE(hiHit.found && hiHit.hasSentenceContext);
        EXPECT_EQ(hiHit.word, std::string("\xE0\xA4\x97\xE0\xA4\xAF\xE0\xA4\xBE"));

        OcrLineBox heLine{ "", {
            { "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D", { 20, 40, 80, 64 } },
            { "\xD7\xA2\xD7\x95\xD7\x9C\xD7\x9D!", { 88, 40, 150, 64 } }
        }, { 20, 40, 150, 64 } }; // שלום עולם!
        OcrHit heHit = extractHoveredWordAndSentence({ heLine }, 50, 52, 96, nullptr, OcrPickupOptions{ { "he" } });
        EXPECT_TRUE(heHit.found && heHit.hasSentenceContext);
        EXPECT_EQ(heHit.word, std::string("\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D"));

        // 3) Korean sentence boundaries: ". 2시간", ". go로", inline parenthetical "?", line-wrap Latin+Hangul, and long >340B sentences
        OcrPickupOptions koOpts{ { "ko", "en" } };
        std::vector<OcrLineBox> koSplitLines = {
            { "", {
                { "\xED\x9A\x8C\xEC\x9D\x98\xEA\xB0\x80", { 20, 40, 90, 62 } },     // 회의가
                { "\xEB\x81\x9D\xEB\x82\xAC\xEB\x8B\xA4.", { 98, 40, 168, 62 } },   // 끝났다.
                { "2\xEC\x8B\x9C\xEA\xB0\x84", { 176, 40, 232, 62 } },              // 2시간
                { "\xED\x9B\x84\xEC\x97\x90", { 240, 40, 286, 62 } },               // 후에
                { "\xEC\x8B\x9C\xEC\x9E\x91\xED\x95\x9C\xEB\x8B\xA4.", { 294, 40, 384, 62 } } // 시작한다.
            }, { 20, 40, 384, 62 } }
        };
        OcrHit koNumHit = extractHoveredWordAndSentence(koSplitLines, 260, 51, 96, nullptr, koOpts);
        EXPECT_TRUE(koNumHit.found && koNumHit.hasSentenceContext);
        EXPECT_EQ(koNumHit.sentence, std::string("2\xEC\x8B\x9C\xEA\xB0\x84 \xED\x9B\x84\xEC\x97\x90 \xEC\x8B\x9C\xEC\x9E\x91\xED\x95\x9C\xEB\x8B\xA4."));

        std::vector<OcrLineBox> koParenLines = {
            { "", {
                { "\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84", { 20, 40, 92, 62 } }, // 트럼프
                { "(\xEC\x98\x86\xEC\x97\x90", { 100, 40, 152, 62 } },          // (옆에
                { "\xEC\x9E\x88\xEB\x8D\x98", { 160, 40, 206, 62 } },           // 있던
                { "\"\xEC\x95\xBC,", { 214, 40, 248, 62 } },                    // "야,
                { "\xEC\xA0\x80\xEA\xB2\x8C", { 256, 40, 300, 62 } },           // 저게
                { "\xEB\xAD\x94", { 308, 40, 330, 62 } },                       // 뭔
                { "\xEC\x86\x8C\xEB\xA6\xAC\xEB\x83\x90?\")", { 338, 40, 430, 62 } }, // 소리냐?")
                { "\xEB\x9D\xBC\xEA\xB3\xA0", { 438, 40, 482, 62 } },           // 라고
                { "\xEB\xA7\x90\xED\x96\x88\xEB\x8B\xA4.", { 490, 40, 560, 62 } } // 말했다.
            }, { 20, 40, 560, 62 } }
        };
        OcrHit koParenHit = extractHoveredWordAndSentence(koParenLines, 56, 51, 96, nullptr, koOpts);
        EXPECT_TRUE(koParenHit.found && koParenHit.hasSentenceContext);
        EXPECT_EQ(koParenHit.word, std::string("\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84"));
        EXPECT_TRUE(koParenHit.sentence.find("\xEB\xA7\x90\xED\x96\x88\xEB\x8B\xA4.") != std::string::npos);

        // Line-wrap between Latin & Hangul inserts a space while same-line particle attachment stays tight
        std::vector<OcrLineBox> koWrapLines = {
            { "", {
                { "GPT", { 20, 40, 58, 62 } }, { "\xEC\x9D\x98", { 59, 40, 80, 62 } }, // GPT의 (tight gap=1)
                { "\xEC\x83\x88", { 92, 40, 114, 62 } }, { "AI", { 126, 40, 150, 62 } }
            }, { 20, 40, 150, 62 } },
            { "", {
                { "\xEA\xB8\xB0\xEC\x88\xA0\xEC\x9D\xB4", { 20, 68, 90, 90 } },       // 기술이
                { "\xEB\xB0\x9C\xEC\xA0\x84\xED\x95\x9C\xEB\x8B\xA4.", { 98, 68, 190, 90 } } // 발전한다.
            }, { 20, 68, 190, 90 } }
        };
        OcrHit koWrapHit = extractHoveredWordAndSentence(koWrapLines, 55, 79, 96, nullptr, koOpts);
        EXPECT_TRUE(koWrapHit.found && koWrapHit.hasSentenceContext);
        EXPECT_TRUE(koWrapHit.sentence.find("GPT\xEC\x9D\x98") != std::string::npos);
        EXPECT_TRUE(koWrapHit.sentence.find("AI \xEA\xB8\xB0\xEC\x88\xA0\xEC\x9D\xB4") != std::string::npos);

        // Long Korean sentence (>360 UTF-8 bytes but <280 visual width units) is NOT prematurely truncated
        std::vector<OcrWordBox> longKoWords;
        int lx = 20;
        for (int i = 0; i < 20; ++i) {
            std::string w = (i == 10) ? "\xEC\xA7\x80\xEA\xB8\x88" : "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4\xEB\xAC\xB8\xEC\x9E\xA5\xEC\x9D\xB4"; // 한국어문장이 (6 syllables)
            if (i == 19) w += ".";
            longKoWords.push_back({ w, { lx, 40, lx + 80, 62 } });
            lx += 88;
        }
        OcrHit longKoHit = extractHoveredWordAndSentence({ OcrLineBox{ "", longKoWords, { 20, 40, lx, 62 } } },
                                                         longKoWords[10].screenRect.left + 20, 51, 96, nullptr, koOpts);
        EXPECT_TRUE(longKoHit.found && longKoHit.hasSentenceContext);
        EXPECT_TRUE(!longKoHit.sentenceTruncated);
        EXPECT_TRUE(longKoHit.sentence.size() > 350);

        // 4) Script-aware textLooksLikeSentenceContext for Korean/Arabic/English
        EXPECT_TRUE(textLooksLikeSentenceContext("\xEC\xA7\x80\xEA\xB8\x88 \xEA\xB0\x80.", "\xEC\xA7\x80\xEA\xB8\x88", false));              // 지금 가.
        EXPECT_TRUE(textLooksLikeSentenceContext("\xEC\x9D\xB4\xEA\xB1\xB0 \xEB\xB4\x90!", "\xEB\xB4\x90", false));                          // 이거 봐!
        EXPECT_TRUE(textLooksLikeSentenceContext("\xEC\xA7\x80\xEA\xB8\x88 \xEA\xB0\x80\xEB\xA9\xB4...", "\xEC\xA7\x80\xEA\xB8\x88", false)); // 지금 가면...
        EXPECT_TRUE(textLooksLikeSentenceContext("\xEC\x98\xA4\xEB\x8A\x98 \xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80 \xEC\xA2\x8B\xEC\x95\x84\xEC\x9A\x94",
                                                 "\xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80", false)); // 오늘 날씨가 좋아요
        EXPECT_TRUE(!textLooksLikeSentenceContext("\xED\x8C\x8C\xEC\x9D\xBC \xEC\x97\xB4\xEA\xB8\xB0", "\xEC\x97\xB4\xEA\xB8\xB0", false));   // 파일 열기 (2-word UI button)
        EXPECT_TRUE(textLooksLikeSentenceContext("\xD9\x83\xD9\x8A\xD9\x81 \xD8\xAD\xD8\xA7\xD9\x84\xD9\x83\xD8\x9F",
                                                 "\xD8\xAD\xD8\xA7\xD9\x84\xD9\x83", false)); // كيف حالك؟

        // 5) Multi-engine chooseBetterOcrHit: clean 2-syllable Korean word beats en-US short noise & isolated stopword
        auto enOnlyDict = [](const std::string& w) {
            std::string lo = toLowerAscii(w);
            return lo == "in" || lo == "ubiquitous";
        };
        OcrHit enNoise;
        enNoise.found = true; enNoise.word = "ol"; enNoise.sentence = "ol"; enNoise.hasSentenceContext = false;
        OcrHit koClean;
        koClean.found = true; koClean.word = "\xEC\xA7\x80\xEA\xB8\x88"; // 지금 (2 codepoints!)
        koClean.sentence = "\xEC\xA7\x80\xEA\xB8\x88 \xEC\x96\xB4\xEB\x94\x94 \xEA\xB0\x80\xEA\xB3\xA0 \xEC\x9E\x88\xEC\x96\xB4\xEC\x9A\x94?";
        koClean.hasSentenceContext = true;
        EXPECT_EQ(chooseBetterOcrHit(enNoise, koClean, enOnlyDict).word, koClean.word);

        OcrHit enTinyStop;
        enTinyStop.found = true; enTinyStop.word = "in"; enTinyStop.sentence = "in"; enTinyStop.hasSentenceContext = false;
        EXPECT_EQ(chooseBetterOcrHit(enTinyStop, koClean, enOnlyDict).word, koClean.word);

        OcrHit enReal;
        enReal.found = true; enReal.word = "ubiquitous";
        enReal.sentence = "Fiber networks are ubiquitous today.";
        enReal.hasSentenceContext = true;
        EXPECT_EQ(chooseBetterOcrHit(enReal, koClean, enOnlyDict).word, std::string("ubiquitous"));
    }
}
