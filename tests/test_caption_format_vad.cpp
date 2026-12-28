#include "test_harness.h"
#include "test_net_mocks.h"

#include "audio/audio_codec.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "caption/local_speech_stream.h"
#include "caption/vad_chunker.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace hoverdict;

namespace {

std::vector<int16_t> makeFormantSpeechPcm16(size_t durationMs, float amplitude, float f1Hz = 520.0f, float f2Hz = 1380.0f) {
    const size_t total = (kCaptionSampleRate * durationMs) / 1000;
    std::vector<int16_t> out(total, 0);
    for (size_t i = 0; i < total; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kCaptionSampleRate);
        const float env = 0.72f + 0.28f * std::sin(2.0f * 3.14159265f * 6.5f * t);
        const float v = amplitude * env * (0.65f * std::sin(2.0f * 3.14159265f * f1Hz * t) +
                                           0.35f * std::sin(2.0f * 3.14159265f * f2Hz * t));
        const int s = static_cast<int>(std::lround(std::max(-1.0f, std::min(1.0f, v)) * 32767.0f));
        out[i] = static_cast<int16_t>(s);
    }
    return out;
}

void expectAllSamplesInInt16Range(const std::vector<int16_t>& pcm) {
    int maxAbs = 0;
    for (int16_t s : pcm) {
        const int a = (s == -32768) ? 32768 : std::abs(static_cast<int>(s));
        if (a > maxAbs) maxAbs = a;
    }
    EXPECT_TRUE(maxAbs <= 32767);
}

} // namespace

void testCaptionTextFormatAndGlossaryInvariants() {
    // 1) sanitizeCaptionTranscript & normalizeCaptionRichText (currency, pointers, snake_case, paths, partial bold)
    {
        EXPECT_EQ(sanitizeCaptionTranscript("<think> analyzing </think>\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD"),
                  std::string("\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD"));
        EXPECT_TRUE(sanitizeCaptionTranscript("[Music]").empty());
        EXPECT_TRUE(sanitizeCaptionTranscript("[silence]").empty());
        EXPECT_TRUE(sanitizeCaptionTranscript("(applause)").empty());
        EXPECT_EQ(sanitizeCaptionTranscript("Thank you for watching!"), std::string("Thank you for watching!"));
        EXPECT_EQ(sanitizeCaptionTranscript("None"), std::string("None"));
        EXPECT_EQ(sanitizeCaptionTranscript("Language Python is super fast."), std::string("Language Python is super fast."));
        EXPECT_EQ(sanitizeCaptionTranscript(
                      "\xE5\xA2\xA8\xE8\xA5\xBF\xE5\x93\xA5 \xE7\x9A\x84\xE5\xA2\x93\xE5\x9B\xAD \xE3\x80\x82"),
                  std::string("\xE5\xA2\xA8\xE8\xA5\xBF\xE5\x93\xA5\xE7\x9A\x84\xE5\xA2\x93\xE5\x9B\xAD\xE3\x80\x82"));
        EXPECT_EQ(sanitizeCaptionTranscript(
                      "\xE7\xAE\xA1\xE7\x90\x86\xE5\x91\x98 Adrian\xEF\xBC\x8C \xE8\xBF\x99\xE4\xB8\xAA API \xE5\x9C\xA8 GitHub \xE4\xB8\x8A\xE3\x80\x82"),
                  std::string("\xE7\xAE\xA1\xE7\x90\x86\xE5\x91\x98 Adrian\xEF\xBC\x8C\xE8\xBF\x99\xE4\xB8\xAA API \xE5\x9C\xA8 GitHub \xE4\xB8\x8A\xE3\x80\x82"));
        EXPECT_EQ(sanitizeCaptionTranscript("\xEC\xA0\x9C\xEA\xB0\x80 \xED\x98\xB8\xEA\xB7\xB8 \xEB\xB0\xB4 \xED\x95\xA0\xEA\xB2\x8C\xEC\x9A\x94."),
                  std::string("\xEC\xA0\x9C\xEA\xB0\x80 \xED\x98\xB8\xEA\xB7\xB8 \xEB\xB0\xB4 \xED\x95\xA0\xEA\xB2\x8C\xEC\x9A\x94."));

        EXPECT_EQ(normalizeCaptionRichText("Tickets are $5-$10 or $10/$20 today."),
                  std::string("Tickets are $5-$10 or $10/$20 today."));
        EXPECT_EQ(normalizeCaptionRichText("Compute *ptr1 + deref*ptr2 and foo__bar in C:\\Users\\pi"),
                  std::string("Compute *ptr1 + deref*ptr2 and foo__bar in C:\\Users\\pi"));
        EXPECT_EQ(normalizeCaptionRichText("**Bold**, `code`, ~~old~~, [docs](https://example.com)"),
                  std::string("Bold, code, old, docs"));
        EXPECT_EQ(normalizeCaptionRichText("(optional) **bol", /*streamingPartial=*/true),
                  std::string("(optional) bol"));
        EXPECT_EQ(parseCaptionProtocolText("O: Area value\nT: (optional) **bol", CaptionDisplayMode::Bilingual, true).translation,
                  std::string("(optional) bol"));
    }

    // 2) isPlausibleSpeechForAudioDuration (multi-script + CJK stutter), stabilizeFinalAgainstConvergedInterim, & (ASR:...) traps
    {
        EXPECT_TRUE(isPlausibleSpeechForAudioDuration("Hello everyone, welcome back.", "", 1.6));
        EXPECT_TRUE(isPlausibleSpeechForAudioDuration(
            "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 \xD0\xB2\xD1\x81\xD0\xB5\xD0\xBC, \xD1\x81\xD0\xB5\xD0\xB3\xD0\xBE\xD0\xB4\xD0\xBD\xD1\x8F \xD0\xBE\xD1\x82\xD0\xBB\xD0\xB8\xD1\x87\xD0\xBD\xD1\x8B\xD0\xB9 \xD0\xB4\xD0\xB5\xD0\xBD\xD1\x8C!",
            "", 1.0));
        EXPECT_FALSE(isPlausibleSpeechForAudioDuration(
            "This is a massive twenty five word hallucinated paragraph generated from less than one second of quiet background audio noise.",
            "", 0.90));
        EXPECT_FALSE(isPlausibleSpeechForAudioDuration(
            "\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x80\xE6\xAE\xB5\xE5\x9C\xA8\xE6\x9E\x81\xE7\x9F\xAD\xE9\x9D\x99\xE9\x9F\xB3\xE5\x99\xAA\xE5\xA3\xB0\xE9\x87\x8C\xE5\xB9\xBB\xE8\xA7\x89\xE5\x87\xBA\xE6\x9D\xA5\xE7\x9A\x84\xE8\xB6\x85\xE9\x95\xBF\xE4\xB8\xAD\xE6\x96\x87\xE6\xAE\xB5\xE8\x90\xBD\xE6\x96\x87\xE6\x9C\xAC\xE5\x86\x85\xE5\xAE\xB9"
            "\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x80\xE6\xAE\xB5\xE5\x9C\xA8\xE6\x9E\x81\xE7\x9F\xAD\xE9\x9D\x99\xE9\x9F\xB3\xE5\x99\xAA\xE5\xA3\xB0\xE9\x87\x8C\xE5\xB9\xBB\xE8\xA7\x89\xE5\x87\xBA\xE6\x9D\xA5\xE7\x9A\x84\xE8\xB6\x85\xE9\x95\xBF\xE4\xB8\xAD\xE6\x96\x87\xE6\xAE\xB5\xE8\x90\xBD\xE6\x96\x87\xE6\x9C\xAC\xE5\x86\x85\xE5\xAE\xB9",
            "", 0.30));
        EXPECT_TRUE(isPlausibleSpeechForAudioDuration(
            "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE4\xB8\x80\xE8\xB5\xB7\xE6\xB5\x8B\xE8\xAF\x95\xE5\xAD\x97\xE5\xB9\x95", "", 2.0));

        // Authoritative finals & Stage-1 ASR transcripts stay verbatim without regex mutation
        EXPECT_EQ(stabilizeFinalAgainstConvergedInterim(
                      "\xE6\x88\x91\xE6\x9D\xA5\xE8\xA5\xBF\xE7\x8F\xAD\xE7\x89\x99 26 \xE5\xB9\xB4\xE4\xBA\x86",
                      "\xE6\x88\x91\xE6\x9D\xA5\xE8\xA5\xBF\xE5\x8D\x96" "26\xE5\xB9\xB4\xE4\xBA\x86", 18u),
                  std::string("\xE6\x88\x91\xE6\x9D\xA5\xE8\xA5\xBF\xE5\x8D\x96" "26\xE5\xB9\xB4\xE4\xBA\x86"));
        EXPECT_EQ(stabilizeFinalAgainstConvergedInterim(
                      "\xE5\x9C\xA8\xE5\xB7\xB4\xE5\xA1\x9E\xE7\xBD\x97\xE9\x82\xA3\xE8\xA1\x97\xE5\xA4\xB4\xE7\x9A\x84\xE8\xBF\x99\xE9\x97\xB4\xE8\x8F\x9C\xE5\xB8\x82\xE5\x9C\xBA\xE9\x87\x8C\xE3\x80\x82",
                      "Venga, en Barcelona calle de esta en el mercado.", 10u),
                  std::string("Venga, en Barcelona calle de esta en el mercado."));
        EXPECT_EQ(applyGlossaryAsrTrapRepairs(
                      "We use Hover Deck and flash attention in hover deck.",
                      "HoverDict(ASR:Hover Deck)=\xE6\x82\xAC\xE8\xAF\x8D; FlashAttention(ASR:flash attention)=\xE9\x97\xAA\xE7\x94\xB5\xE6\xB3\xA8\xE6\x84\x8F\xE5\x8A\x9B"),
                  std::string("We use Hover Deck and flash attention in hover deck."));

        EXPECT_FALSE(isDisjointPostActivityUtterance(
            "Flora. I wanted to become an explorer and I",
            "explorer first? I wanted to to become an explorer and I started sailing"));
        EXPECT_FALSE(isDisjointPostActivityUtterance("Peter reading those kinds of stories", "reading those kinds of stories."));
        EXPECT_TRUE(isDisjointPostActivityUtterance("Hello from turn one.", "Brand new second utterance"));
        EXPECT_FALSE(isUnrelatedTurnRewrite(
            "by default lazy. I give the book a six out of ten. Try eSIM from Saily. What's it good for?",
            "default lazy. I give the book a 6 out of 10. Try eSIM from Saley. What's it good for?"));
        EXPECT_TRUE(isUnrelatedTurnRewrite("Hallucinated sentence one. Hallucinated sentence two", "Actual spoken words."));
    }

    // 3) advanceCommittedTurnCursor / sliceUncommittedTurnTail partition conservation & Helium/LocalLines delta parsing
    {
        struct SliceCase { const char* committed; const char* fullAfterEdit; const char* tailHint; const char* wantTail; };
        const SliceCase cases[] = {
            { "Basically, managers said, \"Hey, interview our guy.\"",
              "Basically, managers said, \"Hey, interview our guy.\" It'd be great.", "", "It'd be great." },
            { "We're literally in the factory.",
              "We are literally in the factory. And so I'm going into this one", "", "And so I'm going into this one" },
            { "I give the book a six out of ten.",
              "I give the book a 6 out of 10. Next chapter starts.", "Next chapter starts.", "Next chapter starts." },
            { "Try the electronic SIM card or eSIM from Saily.",
              "Try the electronic SIM card or eSIM from Saley. What is it good for?", "", "What is it good for?" },
            { "Try the electronic SIM card or eSIM from Saily.",
              "Try the electronic SIM card or eSIM from Saly. What is it good for?", "", "What is it good for?" },
            { "Try the electronic SIM card or eSIM from Saily.",
              "Try the electronic SIM card or eSIM from Sailey. What is it good for?", "", "What is it good for?" },
            { "If you have a trip, try the electronic SIM card or eSIM from Saily.",
              "Try the electronic SIM card or eSIM from Saley. What's it good for? Avoid roaming",
              "What's it good for? Avoid roaming", "What's it good for? Avoid roaming" },
            { "\xE5\x89\x8D\xE5\x8D\x8A\xE5\x8F\xA5\xE5\xB7\xB2\xE7\xBB\x8F\xE7\xBB\x93\xE6\x9D\x9F\xE3\x80\x82",
              "\xE5\x89\x8D\xE5\x8D\x8A\xE5\x8F\xA5\xE5\xB7\xB2\xE7\xBB\x8F\xE7\xBB\x93\xE6\x9D\x9F\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE5\xBC\x80\xE5\xA7\x8B",
              "", "\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE5\xBC\x80\xE5\xA7\x8B" },
            { "\xEC\x98\xA4\xEB\x8A\x98 \xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80 \xEC\xA2\x8B\xEC\x95\x84\xEC\x9A\x94.",
              "\xEC\x98\xA4\xEB\x8A\x98 \xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80 \xEC\xA2\x8B\xEC\x95\x84\xEC\x9A\x94. \xEB\x8B\xA4\xEC\x9D\x8C \xEC\xA3\xBC\xEC\xA0\x9C\xEB\xA1\x9C \xEA\xB0\x91\xEC\x8B\x9C\xEB\x8B\xA4.",
              "", "\xEB\x8B\xA4\xEC\x9D\x8C \xEC\xA3\xBC\xEC\xA0\x9C\xEB\xA1\x9C \xEA\xB0\x91\xEC\x8B\x9C\xEB\x8B\xA4." },
            { "\xE8\xBD\xAE\xE5\x88\xB0\xE4\xBA\x86 Windows Vista\xE3\x80\x82",
              "\xE8\xBD\xAE\xE5\x88\xB0\xE4\xBA\x86 Windows Vista \xE3\x80\x82\xE8\xBF\x99\xE6\xAC\xA1\xE8\xA7\xA6\xE5\x8F\x91\xE4\xBA\x86",
              "", "\xE8\xBF\x99\xE6\xAC\xA1\xE8\xA7\xA6\xE5\x8F\x91\xE4\xBA\x86" }
        };
        for (const auto& sc : cases) {
            const std::vector<CaptionCommittedLine> lines{ { sc.committed, "TR" } };
            const size_t cur = countUtf8Codepoints(normalizeCaptionCompareKey(sc.committed));
            const std::string anc = buildCommittedTurnAnchor(lines);
            const size_t cut = findUncommittedTurnTailByteOffset(sc.fullAfterEdit, cur, anc, sc.tailHint);
            EXPECT_TRUE(cut <= std::strlen(sc.fullAfterEdit));
            EXPECT_EQ(sliceUncommittedTurnTail(sc.fullAfterEdit, cur, anc, sc.tailHint), std::string(sc.wantTail));
        }
        EXPECT_EQ(sliceUncommittedTurnTail("from every tenth peck", 2, "unmatchedanchor"), std::string("every tenth peck"));

        CaptionLiveDeltaParsed hd;
        EXPECT_TRUE(parseCaptionLiveDeltaJson("A: world", hd, "Hello world", "", false));
        EXPECT_TRUE(hd.liveOp == "append" && hd.liveText == " world");
        EXPECT_TRUE(parseCaptionLiveDeltaJson(
            "P\nT: Merged.\nO: \xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE3\x80\x82\nT: Second.\n",
            hd, "\xE5\x89\x8D\xE5\x8D\x8A\xE5\x8F\xA5\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE3\x80\x82", "\xE4\xB8\x8A\xE8\xA1\x8C", true));
        EXPECT_TRUE(hd.mergePrev && hd.completed.size() == 2u && hd.completed[0].orig.find("\xE7\xAC\xAC") == std::string::npos);

        std::string pOp, pTxt;
        EXPECT_TRUE(tryExtractCaptionLiveDeltaPartial("T: Same to you", pOp, pTxt) && pTxt == "Same to you");
        EXPECT_FALSE(tryExtractCaptionLiveDeltaPartial("T: S", pOp, pTxt));
        EXPECT_FALSE(tryExtractCaptionLiveDeltaPartial("P\nT:\xE5\x90\x88\xE5\xB9\xB6", pOp, pTxt));

        CaptionLocalLinesParsed loc;
        EXPECT_TRUE(parseCaptionLocalLinesJson(
            R"({"same_lang":false,"merge_prev":false,"lines":[{"o":"\u597d\u7684","t":"[SAME]"},{"o":"Check latency.","t":"\u770b\u5ef6\u8fdf\u3002"}]})", loc));
        EXPECT_TRUE(!loc.sameLang && loc.lines.size() == 2u);
    }
}

void testCaptionStreamAlignAndLanguageInvariants() {
    // 1) normalizeCaptionCompareKey, splitCaptionSentences, & isUnspacedCjkUtf8
    {
        EXPECT_EQ(normalizeCaptionCompareKey("\xC3\x8D""bamos \xC3\x89""tait \xC3\x9C""ber \xD0\xAD\xD1\x82\xD0\xBE"),
                  normalizeCaptionCompareKey("\xC3\xAD""bamos \xC3\xA9""tait \xC3\xBC""ber \xD1\x8D\xD1\x82\xD0\xBE"));

        const auto smart = splitCaptionSentences(
            "He said, \xE2\x80\x9CHello world.\xE2\x80\x9D Pi is 3.14... Wait! "
            "\xE3\x80\x8C\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82\xE3\x80\x8F\xE7\xBB\xA7\xE7\xBB\xAD");
        EXPECT_EQ(smart.size(), static_cast<size_t>(4));
        if (smart.size() == 4u) {
            EXPECT_EQ(smart[0], std::string("He said, \xE2\x80\x9CHello world.\xE2\x80\x9D"));
            EXPECT_EQ(smart[1], std::string("Pi is 3.14... Wait!"));
            EXPECT_EQ(smart[2], std::string("\xE3\x80\x8C\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82\xE3\x80\x8F"));
            EXPECT_EQ(smart[3], std::string("\xE7\xBB\xA7\xE7\xBB\xAD"));
        }
        EXPECT_EQ(splitCaptionSentences("First line\nSecond line\nThird.").size(), static_cast<size_t>(3));
        EXPECT_EQ(splitCaptionSentences(". Hello! ... ? \xE3\x80\x82").size(), static_cast<size_t>(1));
        EXPECT_EQ(splitCaptionSentences("OK!\xEB\x8B\xA4\xEC\x9D\x8C\xEC\x9C\xBC\xEB\xA1\x9C \xEA\xB0\x91\xEC\x8B\x9C\xEB\x8B\xA4.").size(),
                  static_cast<size_t>(2));
        const std::string longComma =
            "When a fast speaker explains distributed systems across multiple regions, the overlay wraps naturally without comma chopping";
        EXPECT_EQ(splitCaptionSentences(longComma).size(), static_cast<size_t>(1));

        EXPECT_TRUE(isUnspacedCjkUtf8("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE5\xBE\x88\xE5\xA5\xBD"));
        EXPECT_FALSE(isUnspacedCjkUtf8("\xEC\x98\xA4\xEB\x8A\x98 \xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80 \xEC\xA2\x8B\xEC\x95\x84\xEC\x9A\x94"));
    }

    // 2) joinOverlapDedupedTranscript, reconcileExtendedSentenceTurn (1-3 token non-collision), & prepareTurnContext
    {
        EXPECT_EQ(joinOverlapDedupedTranscript("In modern cloud computing", "cloud computing high-speed fiber"),
                  std::string("In modern cloud computing high-speed fiber"));
        EXPECT_EQ(joinOverlapDedupedTranscript("\xEC\x98\xA4\xEB\x8A\x98", "\xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80"),
                  std::string("\xEC\x98\xA4\xEB\x8A\x98 \xEB\x82\xA0\xEC\x94\xA8\xEA\xB0\x80"));
        EXPECT_EQ(joinOverlapDedupedTranscript("I think that.", "we should deploy now"),
                  std::string("I think that we should deploy now"));

        EXPECT_EQ(reconcileExtendedSentenceTurn("In modern cloud comp", "ZH", ParsedCaptionTurn{ "In modern", "", true, false }, false).original,
                  std::string("In modern cloud comp"));
        EXPECT_EQ(reconcileExtendedSentenceTurn("In modern cloud", "ZH",
                      ParsedCaptionTurn{ "In modern cloud computing, high-speed fiber.", "ZH_F", true, false }, true).original,
                  std::string("In modern cloud computing, high-speed fiber."));

        struct ShortExtCase { const char* prev; const char* delta; const char* want; };
        const ShortExtCase shortCases[] = {
            { "\xE5\x9C\xA8", "\xE4\xBA\xA1\xE7\x81\xB5\xE8\x8A\x82\xE7\x9A\x84\xE6\x97\xB6\xE5\x80\x99",
              "\xE5\x9C\xA8\xE4\xBA\xA1\xE7\x81\xB5\xE8\x8A\x82\xE7\x9A\x84\xE6\x97\xB6\xE5\x80\x99" },
            { "\xE6\x88\x91\xE4\xBB\xAC", "\xE6\x88\x91\xE8\xA7\x89\xE5\xBE\x97\xE6\x95\x88\xE6\x9E\x9C\xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82",
              "\xE6\x88\x91\xE4\xBB\xAC\xE6\x88\x91\xE8\xA7\x89\xE5\xBE\x97\xE6\x95\x88\xE6\x9E\x9C\xE5\xBE\x88\xE5\xA5\xBD\xE3\x80\x82" },
            { "\xE4\xBB\x8A\xE5\xA4\xA9", "\xE4\xBB\x8A\xE5\xB9\xB4\xE5\x86\xAC\xE5\xA4\xA9\xE5\xBE\x88\xE5\x86\xB7\xE3\x80\x82",
              "\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xBB\x8A\xE5\xB9\xB4\xE5\x86\xAC\xE5\xA4\xA9\xE5\xBE\x88\xE5\x86\xB7\xE3\x80\x82" },
            { "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x9C\xA8", "\xE4\xBB\x8A\xE5\xA4\xA9\xE7\x9C\x8B\xE5\x9C\xA8\xE7\x9C\xBC\xE9\x87\x8C\xE3\x80\x82",
              "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x9C\xA8\xE4\xBB\x8A\xE5\xA4\xA9\xE7\x9C\x8B\xE5\x9C\xA8\xE7\x9C\xBC\xE9\x87\x8C\xE3\x80\x82" },
            { "In a", "in all cases", "In a in all cases" },
            { "In the", "in this second part", "In the in this second part" },
            { "I think that the first trial", "I think that the second part works.", "I think that the first trial I think that the second part works." }
        };
        for (const auto& sc : shortCases) {
            EXPECT_EQ(reconcileExtendedSentenceTurn(sc.prev, "", ParsedCaptionTurn{ sc.delta, "", true, false }, true).original,
                      std::string(sc.want));
        }

        CaptionReconciler flowRec;
        const auto p1 = flowRec.prepareTurnContext(false, 1000);
        flowRec.finalizeSegment(p1.targetSegmentId, parseCaptionProtocolText("O: In modern cloud comp\nT: ZH", CaptionDisplayMode::Bilingual), 1500, false, false);
        const auto p2 = flowRec.prepareTurnContext(true, 2800);
        EXPECT_TRUE(p2.extendingExistingSegment && p2.targetSegmentId == p1.targetSegmentId);
        flowRec.finalizeSegment(p2.targetSegmentId, parseCaptionProtocolText("O: In modern cloud computing.\nT: ZH.", CaptionDisplayMode::Bilingual), 3100, true, false, true);
        EXPECT_FALSE(flowRec.prepareTurnContext(false, 4200).extendingExistingSegment);
        EXPECT_TRUE(flowRec.prepareTurnContext(false, 15000).rollingContextBlock.empty());
    }

    // 3) Target-language purity (untagged Latin/HanTraditional require BCP-47 or Stage-2 [SAME]), embedded brands, & code-switch
    {
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("Hello everyone, let's check how this works.", "English"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("Hola amigos, vamos a ver esto.", "English"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("\xC2\xBF""C\xC3\xB3mo est\xC3\xA1n todos hoy?", "Spanish"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("Bonjour \xC3\xA0 tous, c'est tr\xC3\xA8s bien.", "French"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("Wir m\xC3\xBCssen das heute f\xC3\xBCr alle pr\xC3\xBC" "fen.", "German"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("Merhaba arkada\xC5\x9Flar, bug\xC3\xBCn \xC3\xA7ok g\xC3\xBCzel.", "Turkish"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\xA3\xE7\x9C\x9F\xE4\xB8\x8D\xE9\x8C\xAF\xE3\x80\x82", "Traditional Chinese"));
        EXPECT_TRUE(captionVerifiedApiSameLanguage("en", "English", "Hello everyone, let's check how this works."));
        EXPECT_TRUE(captionVerifiedApiSameLanguage("es", "Spanish", "\xC2\xBF""C\xC3\xB3mo est\xC3\xA1n todos hoy?"));
        EXPECT_TRUE(captionVerifiedApiSameLanguage("zh-Hant", "Traditional Chinese", "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\xA3\xE7\x9C\x9F\xE4\xB8\x8D\xE9\x8C\xAF\xE3\x80\x82"));

        EXPECT_TRUE(captionTextAlreadyPureTargetLang(
            "\xE6\x88\x91\xE4\xBB\xAC\xE9\xA6\x96\xE5\x85\x88\xE5\xB0\x86\xE7\x9B\xAE\xE5\x85\x89\xE6\x94\xBE\xE5\x9C\xA8\xE4\xBA\x86 Windows 98 \xE4\xB8\x8A, \xE7\x8E\xB0\xE6\x9C\x89\xE8\xB5\x84\xE6\x96\x99\xE6\x98\xBE\xE7\xA4\xBA Windows XP \xE4\xB9\x9F\xE6\x94\xAF\xE6\x8C\x81\xE3\x80\x82",
            "Simplified Chinese"));
        EXPECT_TRUE(captionTextAlreadyPureTargetLang(
            "\xE5\x9C\xA8\xE7\xB3\xBB\xE7\xBB\x9F\xE4\xB8\x80\xE4\xB8\xAA\xE5\x90\x8D\xE5\x8F\xAB Microsoft IME \xE7\x9A\x84\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95\xE7\xBB\x84\xE4\xBB\xB6\xE9\x87\x8C\xE3\x80\x82",
            "Simplified Chinese"));
        EXPECT_TRUE(captionTextAlreadyPureTargetLang(
            "\xE5\x9C\xA8""Win32\xE5\x92\x8C""macOS\xE4\xB8\x8A\xE6\xB5\x8B\xE8\xAF\x95""DDR5\xE5\x86\x85\xE5\xAD\x98\xE4\xB8\x8E""IPv4\xE5\x8D\x8F\xE8\xAE\xAE\xE3\x80\x82",
            "Simplified Chinese"));
        EXPECT_TRUE(captionTextAlreadyPureTargetLang(
            "\xE8\x87\xB3\xE5\xB0\x91\xE4\xB8\x8D\xE7\x94\xA8\xE6\x80\x80\xE7\x96\x91\xE8\x87\xAA\xE5\xB7\xB1\xE6\x98\xAF\xE4\xB8\x8D\xE6\x98\xAF\xE9\x81\x87\xE5\x88\xB0\xE4\xBB\x80\xE4\xB9\x88 bug \xE4\xBA\x86\xE3\x80\x82",
            "Simplified Chinese"));
        EXPECT_TRUE(captionTextAlreadyPureTargetLang(
            "\xE8\xBD\xAE\xE5\x88\xB0\xE4\xBA\x86 Windows Vista\xE3\x80\x82\xE8\xBF\x99\xE6\xAC\xA1\xE5\x9C\xA8 Windows Aero \xE5\x92\x8C DirectX \xE4\xB8\x8A\xE6\x9B\xB4\xE6\x96\xB0\xE4\xBA\x86 Vista \xE7\x95\x8C\xE9\x9D\xA2\xE3\x80\x82",
            "Simplified Chinese"));
        EXPECT_TRUE(captionTextAlreadyPureTargetLang("\xE7\x94\xA8 benchmark", "Simplified Chinese"));
        EXPECT_FALSE(captionTextAlreadyPureTargetLang("\xE8\xBF\x99\xE4\xB8\xAA feature in Python is awesome", "Simplified Chinese"));
        EXPECT_TRUE(captionVerifiedApiSameLanguage("zh", "Simplified Chinese", "\xE4\xBB\x8A\xE5\xA4\xA9\xE7\x94\xA8 AI \xE5\x92\x8C GPU \xE5\x8A\xA0\xE9\x80\x9F\xE3\x80\x82"));
        EXPECT_FALSE(captionVerifiedApiSameLanguage("zh", "Simplified Chinese", "\xE8\xBF\x99\xE4\xB8\xAA feature in Python is awesome"));
        EXPECT_FALSE(captionVerifiedApiSameLanguage("en", "English", "Okay \xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE8\xAE\xB2 transformers"));

        EXPECT_FALSE(isUntranslatedCaptionEcho("YouTube", "YouTube", "Simplified Chinese"));
        EXPECT_FALSE(isUntranslatedCaptionEcho("Python 3.12", "Python 3.12", "Simplified Chinese"));
        EXPECT_TRUE(isUntranslatedCaptionEcho("Hello world", "Hello world", "Simplified Chinese"));
        EXPECT_TRUE(isSameLanguageCaptionSentinel("[SAME]") && !isSameLanguageCaptionSentinel("Same"));

        bool stZh = true;
        EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "CCD \xE5\x92\x8C IOD", false, stZh));
        EXPECT_TRUE(evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "5950X", false, stZh));
        EXPECT_TRUE(evaluateCaptionTurnSameLanguage("ja", "Simplified Chinese", "\xE6\x9C\x9F\xE5\xBE\x85", true, stZh));
        EXPECT_FALSE(evaluateCaptionTurnSameLanguage("ja", "Simplified Chinese", "\xE6\x9C\x9F\xE5\xBE\x85\xE3\x81\x97\xE3\x81\xA6", true, stZh));
        stZh = true;
        EXPECT_FALSE(evaluateCaptionTurnSameLanguage("", "Simplified Chinese", "Hello", false, stZh));
        EXPECT_FALSE(stZh);
        EXPECT_FALSE(evaluateCaptionTurnSameLanguage("ja", "Simplified Chinese", "\xE6\x9C\x9F\xE5\xBE\x85", true, stZh));

        bool stEn = false;
        EXPECT_FALSE(evaluateCaptionTurnSameLanguage("", "English", "Welcome back to the live session.", true, stEn));
        EXPECT_TRUE(evaluateCaptionTurnSameLanguage("en", "English", "Welcome back to the live session.", true, stEn));
        EXPECT_TRUE(stEn);
        EXPECT_TRUE(evaluateCaptionTurnSameLanguage("en", "English", "Neural architecture.", false, stEn));
        EXPECT_FALSE(evaluateCaptionTurnSameLanguage("es", "English", "Vale", false, stEn));
        EXPECT_FALSE(stEn);
    }
}

void testAudioCodecAndAdaptiveSpeechLeveler() {
    // 1) AudioCodec: 48k->16k, 5.1 BS.775, soft-knee mixer, WAV, Base64, StreamingResampler16k, normalize, & cloud encode
    {
        constexpr size_t kFrames48k = 4800; // 100 ms @ 48 kHz
        std::vector<float> stereo48k(kFrames48k * 2);
        std::vector<float> surroundCenter(kFrames48k * 6, 0.0f), surroundLfe(kFrames48k * 6, 0.0f);
        for (size_t i = 0; i < kFrames48k; ++i) {
            const float t = static_cast<float>(i) / 48000.0f;
            const float s = 0.5f * std::sin(2.0f * 3.14159265f * 440.0f * t);
            stereo48k[i * 2 + 0] = stereo48k[i * 2 + 1] = s;
            surroundCenter[i * 6 + 2] = 0.6f * std::sin(2.0f * 3.14159265f * 440.0f * t);
            surroundLfe[i * 6 + 3] = 0.8f * std::sin(2.0f * 3.14159265f * 60.0f * t);
        }
        std::vector<int16_t> mono16k, centerOut, lfeOut;
        downmixAndResampleFloatTo16kMono(stereo48k.data(), kFrames48k, 2, 48000, mono16k);
        EXPECT_EQ(mono16k.size(), static_cast<size_t>(1600));
        const float rms = computePcm16Rms(mono16k.data(), mono16k.size());
        EXPECT_TRUE(rms > 0.30f && rms < 0.40f);
        const float meter = computePcm16MeterLevel(mono16k.data(), mono16k.size());
        EXPECT_TRUE(meter > 0.35f && meter <= 1.0f);

        downmixAndResampleFloatTo16kMono(surroundCenter.data(), kFrames48k, 6, 48000, centerOut);
        downmixAndResampleFloatTo16kMono(surroundLfe.data(), kFrames48k, 6, 48000, lfeOut);
        EXPECT_TRUE(computePcm16Rms(centerOut.data(), centerOut.size()) > 0.25f);
        EXPECT_TRUE(computePcm16Rms(lfeOut.data(), lfeOut.size()) < 0.0001f);

        std::vector<int16_t> loudA(320, 26000), loudB(320, 26000), mixed;
        mixPcm16MonoStreams(loudA.data(), loudA.size(), loudB.data(), loudB.size(), mixed);
        EXPECT_TRUE(mixed.size() == 320u && mixed[0] > 26000 && mixed[0] <= 32767);
        expectAllSamplesInInt16Range(mixed);

        std::vector<uint8_t> wav;
        encodePcm16MonoToWav(mono16k.data(), mono16k.size(), kCaptionSampleRate, wav);
        EXPECT_EQ(wav.size(), static_cast<size_t>(44 + mono16k.size() * 2));
        EXPECT_TRUE(std::memcmp(wav.data(), "RIFF", 4) == 0 && std::memcmp(wav.data() + 8, "WAVEfmt ", 8) == 0);
        const std::string hello = "HoverDict-CC";
        EXPECT_EQ(base64Encode(reinterpret_cast<const uint8_t*>(hello.data()), hello.size()), std::string("SG92ZXJEaWN0LUND"));

        StreamingResampler16k streamRes;
        std::vector<int16_t> packetAccum;
        for (size_t p = 0; p < 10; ++p) {
            streamRes.processFloat(stereo48k.data() + p * 480 * 2, 480, 2, 48000, packetAccum);
        }
        EXPECT_EQ(packetAccum.size(), static_cast<size_t>(1600));

        auto quietSpeech = makeFormantSpeechPcm16(600, 0.05f);
        const float qBefore = computePcm16Rms(quietSpeech.data(), quietSpeech.size());
        normalizeSpeechPcm16Chunk(quietSpeech);
        EXPECT_TRUE(computePcm16Rms(quietSpeech.data(), quietSpeech.size()) > qBefore * 2.2f);
        auto faintHiss = makeFormantSpeechPcm16(600, 0.004f);
        const auto hissOrig = faintHiss;
        normalizeSpeechPcm16Chunk(faintHiss);
        EXPECT_TRUE(faintHiss == hissOrig);

        auto sp1s = makeFormantSpeechPcm16(1000, 0.35f);
        EncodedAudioChunk enc;
        EXPECT_TRUE(encodeCaptionAudioForCloud(sp1s.data(), sp1s.size(), kCaptionSampleRate, true, enc));
        EXPECT_TRUE(enc.mimeType == "audio/wav" && enc.bytes.size() == 44u + sp1s.size() * 2u);
    }

    // 2) AdaptiveSpeechLeveler16k boost-only AGC (`|sample| <= 32767` across all samples)
    {
        AdaptiveSpeechLeveler16k agc;
        std::vector<int16_t> sil500((kCaptionSampleRate * 500) / 1000, 0);
        const auto stSil = agc.processInPlace(sil500.data(), sil500.size());
        EXPECT_TRUE(stSil.leveledPeak == 0 && stSil.voiceRatio == 0.0f);

        auto hum500 = test_mock::makeLowFreqBgmPcm16(500, 700);
        const auto stHum = agc.processInPlace(hum500.data(), hum500.size());
        EXPECT_TRUE(stHum.voiceRatio == 0.0f && stHum.appliedGain <= 1.05f);

        auto loud = makeFormantSpeechPcm16(800, 0.50f);
        const auto loudOrig = loud;
        const auto stLoud = agc.processInPlace(loud.data(), loud.size());
        EXPECT_TRUE(stLoud.voiceRatio >= 0.8f && stLoud.appliedGain == 1.0f && loud == loudOrig);

        std::vector<int16_t> microGap((kCaptionSampleRate * 40) / 1000, 12);
        agc.processInPlace(microGap.data(), microGap.size());
        auto quiet1 = makeFormantSpeechPcm16(200, 0.008f), quiet2 = makeFormantSpeechPcm16(500, 0.008f);
        agc.processInPlace(quiet1.data(), quiet1.size());
        const auto stQuiet = agc.processInPlace(quiet2.data(), quiet2.size());
        EXPECT_TRUE(stQuiet.voiceRatio >= 0.8f && stQuiet.leveledRms > stQuiet.rawRms * 10.0f);
        expectAllSamplesInInt16Range(quiet2);

        auto plosive = makeFormantSpeechPcm16(100, 0.008f);
        plosive[100] = 3200;
        const auto stPlos = agc.processInPlace(plosive.data(), plosive.size());
        EXPECT_TRUE(stPlos.leveledPeak <= 32767);
        expectAllSamplesInInt16Range(plosive);
        auto postPlos = makeFormantSpeechPcm16(100, 0.008f);
        EXPECT_TRUE(agc.processInPlace(postPlos.data(), postPlos.size()).leveledRms > stQuiet.rawRms * 8.0f);

        auto burst = makeFormantSpeechPcm16(300, 0.42f);
        const auto stBurst = agc.processInPlace(burst.data(), burst.size());
        EXPECT_TRUE(stBurst.leveledPeak <= 32767 && stBurst.appliedGain <= 1.05f);
        expectAllSamplesInInt16Range(burst);

        for (int p = 0; p < 6; ++p) {
            std::vector<int16_t> gap((kCaptionSampleRate * 440) / 1000, 0);
            auto clink = makeFormantSpeechPcm16(60, 0.018f);
            const auto clinkOrig = clink;
            agc.processInPlace(gap.data(), gap.size());
            EXPECT_TRUE(agc.processInPlace(clink.data(), clink.size()).appliedGain == 1.0f && clink == clinkOrig);
        }

        // Sustained quiet speech (> 2.4s > 1.92s min-stat window) must never poison noiseFloorBandRms and collapse gain
        AdaptiveSpeechLeveler16k sustainedAgc;
        AdaptiveSpeechFrameStats stSustained{};
        for (int f = 0; f < 13; ++f) {
            auto q200 = makeFormantSpeechPcm16(200, 0.008f);
            stSustained = sustainedAgc.processInPlace(q200.data(), q200.size());
            expectAllSamplesInInt16Range(q200);
        }
        EXPECT_TRUE(stSustained.appliedGain > 8.0f && stSustained.leveledRms > stSustained.rawRms * 8.0f);
    }
}

void testVadClauseChunkerAndLocalWindow() {
    // 1) VadClauseChunker + coalesceQueuedAudioChunk (overlap, endedWithFullPause cross-utterance guard, tiny config)
    {
        VadClauseChunker vad;
        std::vector<SpeechAudioChunk> chunks;
        auto sink = [&](SpeechAudioChunk&& c) { chunks.push_back(std::move(c)); };

        std::vector<int16_t> sil3s(kCaptionSampleRate * 3, 0);
        auto hum2s = test_mock::makeLowFreqBgmPcm16(2000, 700);
        vad.feedPcm16(sil3s.data(), sil3s.size(), sink);
        vad.feedPcm16(hum2s.data(), hum2s.size(), sink);
        EXPECT_TRUE(chunks.empty());

        auto lead = makeFormantSpeechPcm16(820, 0.28f), cont = makeFormantSpeechPcm16(400, 0.28f);
        std::vector<int16_t> micro((kCaptionSampleRate * 200) / 1000, 0), stop((kCaptionSampleRate * 520) / 1000, 0);
        vad.feedPcm16(lead.data(), lead.size(), sink);
        vad.feedPcm16(micro.data(), micro.size(), sink);
        vad.feedPcm16(cont.data(), cont.size(), sink);
        vad.feedPcm16(stop.data(), stop.size(), sink);
        EXPECT_EQ(chunks.size(), static_cast<size_t>(2));
        if (chunks.size() == 2u) {
            EXPECT_TRUE(chunks[1].isContinuation && chunks[1].leadingOverlapSamples == 0u && chunks[1].endedWithFullPause);
            SpeechAudioChunk merged = chunks[0];
            merged.endedWithFullPause = false;
            const size_t total = chunks[0].pcm16Mono.size() + chunks[1].pcm16Mono.size();
            EXPECT_TRUE(CaptionFallbackPipeline::coalesceQueuedAudioChunk(merged, SpeechAudioChunk(chunks[1]), total + 64));
            EXPECT_TRUE(merged.pcm16Mono.size() == total && merged.endedWithFullPause);
            SpeechAudioChunk freshUtt;
            freshUtt.pcm16Mono = makeFormantSpeechPcm16(500, 0.25f);
            freshUtt.isContinuation = false;
            EXPECT_FALSE(CaptionFallbackPipeline::coalesceQueuedAudioChunk(merged, std::move(freshUtt), total * 2));
        }

        chunks.clear();
        VadChunkConfig valleyCfg;
        valleyCfg.softMaxFrames = 70;
        valleyCfg.hardMaxFrames = 92;
        VadClauseChunker valleyVad(valleyCfg);
        auto nonStop = makeFormantSpeechPcm16(2300, 0.30f);
        valleyVad.feedPcm16(nonStop.data(), nonStop.size(), sink);
        valleyVad.flush(sink);
        EXPECT_EQ(chunks.size(), static_cast<size_t>(2));
        if (chunks.size() == 2u) {
            EXPECT_TRUE(chunks[1].isContinuation && chunks[1].leadingOverlapSamples > 0u);
            const size_t deduped = chunks[0].pcm16Mono.size() + chunks[1].pcm16Mono.size() - chunks[1].leadingOverlapSamples;
            SpeechAudioChunk merged = chunks[0];
            EXPECT_TRUE(CaptionFallbackPipeline::coalesceQueuedAudioChunk(merged, SpeechAudioChunk(chunks[1]), deduped + 64));
            EXPECT_EQ(merged.pcm16Mono.size(), deduped);
        }

        VadChunkConfig tiny;
        tiny.onsetSpeechFrames = 2; tiny.minActiveVoiceFrames = 3;
        tiny.softMaxFrames = 5; tiny.hardMaxFrames = 7; tiny.overlapFrames = 2;
        VadClauseChunker tinyVad(tiny);
        chunks.clear();
        auto shortBurst = makeFormantSpeechPcm16(300, 0.30f);
        tinyVad.feedPcm16(shortBurst.data(), shortBurst.size(), sink);
        EXPECT_FALSE(chunks.empty());
    }

    // 2) Consolidated LocalSpeechAudioWindow (110Hz baritone, 850ms pause, micro-pause non-double-fire, 0ms reuse,
    //    12s intact, 20s soft-slide reuse & no-rewind, 26.5s/27s valley cuts, stale pre-cut rejection, latency adapt)
    {
        LocalSpeechAudioWindow barWin;
        std::vector<int16_t> baritone((kCaptionSampleRate * 800) / 1000);
        for (size_t i = 0; i < baritone.size(); ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kCaptionSampleRate);
            const float s = 0.55f * std::sin(2.0f * 3.14159265f * 110.0f * t) +
                            0.30f * std::sin(2.0f * 3.14159265f * 220.0f * t) +
                            0.15f * std::sin(2.0f * 3.14159265f * 330.0f * t);
            baritone[i] = static_cast<int16_t>(s * 0.012f * 32767.0f);
        }
        barWin.feedPcm16(baritone.data(), baritone.size());
        LocalAsrDecodeTask task;
        EXPECT_TRUE(barWin.isInUtterance() && barWin.tryPopNextTask(task) && !task.isFinal);

        LocalSpeechAudioWindow win;
        auto sp700 = makeFormantSpeechPcm16(700, 0.30f);
        win.feedPcm16(sp700.data(), sp700.size());
        EXPECT_TRUE(win.tryPopNextTask(task) && !task.isFinal);
        const uint64_t utt1 = task.utteranceId;
        const size_t snap1 = task.pcm16Mono.size();
        // 80ms micro-pause does NOT double-fire; 850ms thinking pause stays in SAME utterance and grows buffer
        std::vector<int16_t> sil80((kCaptionSampleRate * 80) / 1000, 0), sil770((kCaptionSampleRate * 770) / 1000, 0);
        win.feedPcm16(sil80.data(), sil80.size());
        EXPECT_FALSE(win.hasPendingWork());
        win.feedPcm16(sil770.data(), sil770.size());
        EXPECT_TRUE(win.isInUtterance());
        win.feedPcm16(sp700.data(), sp700.size());
        EXPECT_TRUE(win.tryPopNextTask(task) && task.utteranceId == utt1 && task.pcm16Mono.size() > snap1);

        // 140ms tail-settle fires ONCE, extra 40ms does not re-fire, recordInterimResult unlocks 0ms final reuse
        std::vector<int16_t> sil140((kCaptionSampleRate * 140) / 1000, 0), sil40((kCaptionSampleRate * 40) / 1000, 0);
        win.feedPcm16(sil140.data(), sil140.size());
        EXPECT_TRUE(win.tryPopNextTask(task) && !task.isFinal && task.trailingSilenceFrames >= 6u);
        win.feedPcm16(sil40.data(), sil40.size());
        EXPECT_FALSE(win.hasPendingWork());
        EXPECT_TRUE(win.recordInterimResult(task.utteranceId, task.totalVoicedAtSnap, task.trailingSilenceFrames, "Settled sentence."));
        std::vector<int16_t> sil1100((kCaptionSampleRate * 1100) / 1000, 0);
        win.feedPcm16(sil1100.data(), sil1100.size());
        EXPECT_TRUE(!win.isInUtterance() && win.tryPopNextTask(task) && task.isFinal && task.reuseCachedTranscript);
        EXPECT_EQ(task.cachedFinalTranscript, std::string("Settled sentence."));

        // 12s intact utterance + 20.2s soft-slide 0ms cached reuse + 26.5s/27s valley cut & stale pre-cut rejection
        LocalSpeechAudioWindow win12;
        auto sp1s = makeFormantSpeechPcm16(1000, 0.30f);
        for (int s = 0; s < 12; ++s) {
            win12.feedPcm16(sp1s.data(), sp1s.size());
            while (win12.tryPopNextTask(task)) EXPECT_TRUE(!task.isFinal && task.utteranceId == 1ULL);
        }
        EXPECT_EQ(win12.activeFrameCount(), static_cast<size_t>(600));

        LocalSpeechAudioWindow win20;
        auto sp20200 = makeFormantSpeechPcm16(20200, 0.28f), sp400 = makeFormantSpeechPcm16(400, 0.28f);
        std::vector<int16_t> pause200((kCaptionSampleRate * 200) / 1000, 0);
        win20.feedPcm16(sp20200.data(), sp20200.size());
        win20.feedPcm16(pause200.data(), pause200.size());
        EXPECT_TRUE(win20.tryPopNextTask(task) && !task.isFinal);
        const uint64_t shownFrames = task.totalFramesAtSnap;
        EXPECT_TRUE(win20.recordInterimResult(task.utteranceId, task.totalVoicedAtSnap, task.trailingSilenceFrames,
                                              "Twenty seconds cached.", task.totalFramesAtSnap));
        win20.feedPcm16(sp400.data(), sp400.size());
        EXPECT_TRUE(win20.tryPopNextTask(task) && task.isFinal && task.reuseCachedTranscript && task.totalFramesAtSnap >= shownFrames);

        LocalSpeechAudioWindow win27;
        auto sp26500 = makeFormantSpeechPcm16(26500, 0.30f);
        win27.feedPcm16(sp26500.data(), sp26500.size());
        EXPECT_FALSE(win27.recordInterimResult(1, 1310, 0, "Stale post-cut", 1320));
        EXPECT_FALSE(win27.recordInterimResult(1, 1310, 0, "Stale no-frames", 0));
        EXPECT_TRUE(win27.tryPopNextTask(task) && task.isFinal && task.pcm16Mono.size() >= (kCaptionSampleRate * 23000) / 1000);
        EXPECT_TRUE(win27.isInUtterance() && win27.activeFrameCount() < (26500u / 20u));

        win.reset();
        win.adaptToDecodeLatencyMs(1800); win.adaptToDecodeLatencyMs(1800);
        EXPECT_TRUE(win.effectiveStepFrames() >= 60u && win.effectiveSoftSlideFrames() <= 500u);
        for (int k = 0; k < 10; ++k) win.adaptToDecodeLatencyMs(150);
        EXPECT_TRUE(win.effectiveStepFrames() == 28u && win.effectiveSoftSlideFrames() == 1000u);
    }

    // 3) buildLocalAsrSystemContext, computeQwenAsrStablePrefix, & parseQwenAsrLanguageHeader
    {
        const std::string sysCtx = buildLocalAsrSystemContext("HoverDict, Qwen3-ASR", "We are testing live captions.");
        EXPECT_TRUE(isLocalAsrSystemPromptEcho(sysCtx, "HoverDict, Qwen3-ASR", sysCtx));
        EXPECT_FALSE(isLocalAsrSystemPromptEcho("HoverDict works great today.", "HoverDict, Qwen3-ASR", sysCtx));

        EXPECT_TRUE(computeQwenAsrStablePrefix("We have never stopped trying now").empty());
        EXPECT_EQ(computeQwenAsrStablePrefix("We have never stopped considering this right"), std::string("We have"));
        EXPECT_EQ(computeQwenAsrStablePrefix(
                      "\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xB5\x8B\xE8\xAF\x95 GPT-4o \xE5\x9C\xA8\xE6\x9C\xAC\xE5\x9C\xB0\xE8\xBF\x90\xE8\xA1\x8C"),
                  std::string("\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xB5\x8B\xE8\xAF\x95"));

        std::string hdr; bool isSil = false;
        EXPECT_TRUE(parseQwenAsrLanguageHeader("language English", "Hello.", hdr, isSil) && hdr == "language English" && !isSil);
        EXPECT_TRUE(parseQwenAsrLanguageHeader("language None", "", hdr, isSil) && hdr.empty() && isSil);
        EXPECT_TRUE(parseQwenAsrLanguageHeader("", "language Japanese<asr_text>\xE3\x81\xAF\xE3\x81\x84", hdr, isSil) && hdr == "language Japanese");
        EXPECT_FALSE(parseQwenAsrLanguageHeader("", "Plain text.", hdr, isSil));
        EXPECT_EQ(mapQwenAsrLanguageHeaderToBcp47("language Chinese"), std::string("zh"));
        EXPECT_EQ(mapQwenAsrLanguageHeaderToBcp47("language Cantonese"), std::string("yue"));
    }
}
