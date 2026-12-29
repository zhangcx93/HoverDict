#include "test_harness.h"
#include "test_ocr_fixtures.h"

#include "common/fs_utils.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/ocr_game_preprocess.h"
#include "ocr/ocr_internal.h"
#include "platform/platform.h"
#ifdef _WIN32
#include "ocr/win/winrt_ocr.h"
#endif
#include "ocr/selectable_text_picker.h"
#include "ocr/sentence_extractor.h"

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_ocr;

namespace {

int wordCenterX(const OcrLineBox& ln, size_t idx) {
    const RectI& r = ln.words[idx].screenRect;
    return (r.left + r.right) / 2;
}

int lineCenterY(const OcrLineBox& ln) {
    return (ln.screenRect.top + ln.screenRect.bottom) / 2;
}

void expectValidHitSpan(const OcrHit& hit) {
    EXPECT_TRUE(hit.found);
    if (hit.found && hit.wordOffsetInSentence != std::string::npos) {
        EXPECT_TRUE(hit.wordOffsetInSentence + hit.wordLenInSentence <= hit.sentence.size());
        if (hit.wordOffsetInSentence + hit.wordLenInSentence <= hit.sentence.size()) {
            EXPECT_EQ(hit.sentence.substr(hit.wordOffsetInSentence, hit.wordLenInSentence), hit.word);
        }
    }
}

OcrHit hoverWordAt(const std::vector<OcrLineBox>& lines, size_t lineIdx, size_t wordIdx,
                   uint32_t dpi = 96, const WordExistsFn& kw = nullptr,
                   const OcrPickupOptions& opts = {}, int dx = 0) {
    OcrHit h = extractHoveredWordAndSentence(
        lines, wordCenterX(lines[lineIdx], wordIdx) + dx, lineCenterY(lines[lineIdx]), dpi, kw, opts);
    expectValidHitSpan(h);
    return h;
}

OcrHit pickFromSyntheticDoc(const std::string& doc, const std::string& targetSub,
        size_t subCharOffset, bool clickMargin = false) {
    std::vector<uint32_t> cps;
    std::vector<size_t> byteOffs;
    for (size_t pos = 0; pos < doc.size(); ) {
        byteOffs.push_back(pos);
        cps.push_back(decodeUtf8Codepoint(doc, pos));
    }
    byteOffs.push_back(doc.size());

    std::vector<RectI> cpRects(cps.size());
    int x = 100, y = 120;
    for (size_t i = 0; i < cps.size(); ++i) {
        if (cps[i] == '\n') {
            cpRects[i] = { x, y, x + 2, y + 22 };
            x = 100; y += 30;
            continue;
        }
        const int w = isEastAsianWideCp(cps[i]) ? 20 : 10;
        cpRects[i] = { x, y, x + w, y + 22 };
        x += w;
    }

    const size_t bPos = doc.find(targetSub);
    size_t targetIdx = 0;
    for (size_t i = 0; i + 1 < byteOffs.size(); ++i) {
        if (byteOffs[i] == bPos) { targetIdx = i + subCharOffset; break; }
    }
    const RectI& r = cpRects[targetIdx];
    const int cx = clickMargin ? (r.right + 180) : ((r.left + r.right) / 2);
    const int cy = (r.top + r.bottom) / 2;
    const size_t caretIdx = (!clickMargin && targetIdx + 1 < cps.size() && (targetIdx % 2 == 0))
        ? (targetIdx + 1) : targetIdx;

    OcrPickupOptions opts;
    opts.sourceLanguages = { "en" };
    return resolveSelectableTextHit(
        cps, caretIdx, cx, cy, 96,
        [](const std::string& w) { return w == "注射" || w == "警戒"; }, opts,
        [&](size_t s, size_t e, RectI& out) -> bool {
            if (s >= e || e > cpRects.size()) return false;
            out = cpRects[s];
            for (size_t k = s + 1; k < e; ++k) {
                out.left = std::min(out.left, cpRects[k].left);
                out.top = std::min(out.top, cpRects[k].top);
                out.right = std::max(out.right, cpRects[k].right);
                out.bottom = std::max(out.bottom, cpRects[k].bottom);
            }
            return true;
        });
}

} // namespace

void testOcrTokenizationAndMojibakeInvariants() {
    struct TokenCase { const char* raw; bool expectMojibake; const char* expectClean; };
    const TokenCase tokenTable[] = {
        { "\"ephemeral,\"", false, "ephemeral" }, { "author's.", false, "author" },
        { "(well-known)", false, "well-known" },  { "Mercor\\", false, "Mercor" },
        { "Surge*", false, "Surge" },             { "Windsurf%", false, "Windsurf" },
        { "status:active", false, "status" },     { "analyses2", false, "analyses" },
        { "a", false, "a" },                      { "I", false, "I" },
        { "E7,", false, "" },                     { "3D", false, "" },
        { "H2O", false, "" },                     { "1,000", false, "" },
        { "100MHz", false, "MHz" },               { "HWND", false, "HWND" },
        { "UTF-8", false, "UTF" },                { "co-op", false, "co-op" },
        { "NON-LINEAR", false, "NON-LINEAR" },    { "CI-CD", false, "CI-CD" },
        { "base64Encode", false, "base" },        { "utf8ToWide", false, "utf" },
        { "queryOver1ayWindowIds", false, "query" },
        { "queryOver1ayWindowIds()", false, "query" },
        { "runSmartC1oudHoverPipe1ine", false, "run" },
        { "WinHttpGetDefau1tProxyConfiguration", false, "WinHttpGetDefau" },
        { "executeChatComp1etionStream", false, "execute" },
        { "std::unordered_map<std::string,int>", false, "std" },
        { "¿Qué", false, "Qué" },                 { "¿Dónde", false, "Dónde" },
        { "¡Increíble!", false, "Increíble" },    { "Poincaré", false, "Poincaré" },
        { "Schrödinger", false, "Schrödinger" },  { "résumé", false, "résumé" },
        { "naïve", false, "naïve" },              { "İstanbul'da", false, "İstanbul'da" },
        { "düşünüş", false, "düşünüş" },          { "görüntüleme", false, "görüntüleme" },
        { "çözümleme.", false, "çözümleme" },     { "öğrenci,", false, "öğrenci" },
        { "pAAV9-hSyn-FLEX-iGluSnFR3-v857-SGZ", false, "pAAV9" },
        { "(pAAV9-hSyn-FLEX-", false, "pAAV9" },  { "iGluSnFR3-v857-SGZ", false, "iGluSnFR3" },
        { "pAAV1-Syn-Flex-NES-jRGECO1a-WPRE-SV40", false, "pAAV1" },
        { "iGluSnFR3", false, "iGluSnFR3" },      { "iGluSnR3", false, "iGluSnR3" },
        { "jRGECO1a", false, "jRGECO1a" },        { "GCaMP6s", false, "GCaMP6s" },
        { "jGCaMP8m", false, "jGCaMP8m" },        { "mCherry", false, "mCherry" },
        { "eGFP", false, "eGFP" },                { "mRNA", false, "mRNA" },
        { "cDNA", false, "cDNA" },                { "dCas9", false, "dCas9" },
        { "iPhone16", false, "iPhone16" },        { "AlphaFold3", false, "AlphaFold3" },
        { "Qwen3-VL-4B", false, "Qwen3" },        { "Astra建模", false, "Astra" },
        { "حالك؟", false, "حالك" },               { "नमस्ते।", false, "नमस्ते" },
        { "Ελλάδα,", false, "Ελλάδα" },           { "θ", false, "" },
        { "Σ", false, "" },
        // Severe CJK-as-Latin & Cyrillic-as-Latin mojibake
        { "fN3A\xC3\x85-}\xC3\xA4Yyf+Z", true, "" },
        { "GPT\xC3\xA4" "5\xC3\xA4\xC3\xA6,G/z\xC3\x84\xC3\xA4LF70", true, "" },
        { "rf%\xC3\x9F\xC3\xBC\xC3\x9FMCPihik0", true, "" },
        { "bE9LlCu", true, "" },      { "rsor*QWi", true, "" },
        { "eJ12Jl", true, "" },       { "CIS-iJl", true, "" },
        { "3eneHcbKMii", true, "" },  { "eneHcbKMii", true, "" },
        { "BonoAhMVIP", true, "" },   { "BOJIOA'.IMMP", true, "" },
        { "npe3'.ueHT", true, "" },   { "YKpaiH1,1", true, "" },
        { "npMBeT", true, "" },       { "yKpaMHa", true, "" },
        { "npe3MAeHT", true, "" },
    };
    for (const auto& tc : tokenTable) {
        EXPECT_EQ(looksLikeMojibakeToken(tc.raw), tc.expectMojibake);
        EXPECT_EQ(cleanLookupToken(tc.raw), std::string(tc.expectClean));
    }

    struct GarbleTextCase { const char* text; bool garbled; };
    const GarbleTextCase garbleCases[] = {
        { "Show translation E7, 6.3 fN3A\xC3\x85-}\xC3\xA4Yyf+Z", true },
        { "r a n e r L L R e a son i", true },
        { "eJ12Jl Jl CIS-iJl", true },
        { "14h ShOW translation @氵冫℃著作榷的长丆吻卜過 ℃絶対夊乙組合b世乙丆二一冫彐丿℃見乙匕丿。", true },
        { "ShOW translation @「現在地」刀英訁尺小「You a re here 二。", true },
        { "Dr. Smith noted that the ephemeral glow fades fast.", false },
        { "破案了，6.3 Astra建模", false },
        { "L(θ) = Σ_i α_i log p(y_i|x_i) defines the regularized objective.", false },
        { "Two mice (n = 12 sessions) were only injected with iGluSnFR3 and were included in some analyses.", false },
        { "Two mice (n = 12 sessions) were only injected with bE9LlCu and were included in some analyses.", false },
        { "室温保持在 25℃ 左右。", false },
        { "他拿着一把匕首。", false },
        { "图穷匕见是成语。", false },
        { "¿Qué opinas del equipo de promoción de la película?", false },
    };
    for (const auto& gc : garbleCases) {
        EXPECT_EQ(looksLikeGarbledOcrText(gc.text), gc.garbled);
    }

    // Vowelless / erratic mixed-case hallucinations ("SJl", "ISj", "Jl") defer even if "SJL" is in dict
    auto dictWithSjl = [](const std::string& w) {
        const std::string lo = toLowerAscii(w);
        return lo == "sjl" || lo == "pipeline";
    };
    const OcrLineBox hallucLine = makeOcrLine(20, 40, 24, { "SJl", "CIS-WI", "ISj", "Jl", "cISjJl" }, 10, 12);
    for (size_t i = 0; i < hallucLine.words.size(); ++i) {
        EXPECT_FALSE(extractHoveredWordAndSentence({ hallucLine }, wordCenterX(hallucLine, i), lineCenterY(hallucLine), 96, dictWithSjl).found);
    }
    const OcrLineBox realLine = makeOcrLine(20, 80, 24, { "HWND", "UTF-8", "co-op", "NON-LINEAR", "CI-CD", "pipeline" }, 14, 10);
    const char* expectedReal[] = { "HWND", "UTF", "co-op", "NON-LINEAR", "CI-CD", "pipeline" };
    for (size_t i = 0; i < 6; ++i) {
        EXPECT_EQ(hoverWordAt({ realLine }, 0, i, 96, dictWithSjl).word, std::string(expectedReal[i]));
    }

    EXPECT_FALSE(isUnspacedDominantUtf8("지금 가."));
    EXPECT_FALSE(isUnspacedDominantUtf8("트럼프 대통령"));
    EXPECT_TRUE(isUnspacedDominantUtf8("今天天气很好。"));
    EXPECT_TRUE(isUnspacedDominantUtf8("日本語のテスト"));
    EXPECT_TRUE(isUnspacedDominantUtf8("ความต่างของแต่ล่ะเชื้อชาติสุดๆ"));
    EXPECT_TRUE(isHanDominantUtf8("这个 API 很稳定"));
    EXPECT_FALSE(isHanDominantUtf8("日本語のテスト"));
    EXPECT_FALSE(isHanDominantUtf8("트럼프 대통령"));
}

void testOcrSentenceAndParagraphExtractionInvariants() {
    // 1. Sidebar column exclusion & multi-line hyphenated word reassembly
    {
        std::vector<OcrLineBox> cols = {
            makeOcrLine(100, 200, 20, { "Dr.", "Smith", "noted", "that", "the" }),
            makeOcrLine(100, 228, 20, { "ephemeral", "glow", "fades", "fast.", "Next" }),
            makeOcrLine(650, 200, 20, { "SIDEBAR", "NOTES" })
        };
        OcrHit hit = hoverWordAt(cols, 1, 0);
        EXPECT_EQ(hit.word, std::string("ephemeral"));
        EXPECT_EQ(hit.sentence, std::string("Dr. Smith noted that the ephemeral glow fades fast."));
        EXPECT_TRUE(!hit.paragraphRect.empty());

        auto fakeDict = [](const std::string& w) {
            const std::string l = toLowerAscii(w);
            return l == "representations" || l == "representation" || l == "compartment" || l == "specific";
        };
        std::vector<OcrLineBox> hLines = {
            makeOcrLine(100, 300, 20, { "suggesting", "that", "repre-" }),
            makeOcrLine(100, 328, 20, { "sentations", "change", "in", "compartment-" }),
            makeOcrLine(100, 356, 20, { "specific", "ways." })
        };
        OcrHit hFirst = hoverWordAt(hLines, 0, 2, 96, fakeDict);
        EXPECT_EQ(hFirst.word, std::string("representations"));
        EXPECT_EQ(hFirst.sentence, std::string("suggesting that representations change in compartment-specific ways."));
        EXPECT_EQ(hoverWordAt(hLines, 1, 0, 96, fakeDict).word, std::string("representations"));
        EXPECT_EQ(hoverWordAt(hLines, 1, 3, 96, fakeDict).word, std::string("compartment-specific"));

        std::vector<OcrLineBox> hSplit = {
            { "", { { "that", { 100, 400, 140, 420 } }, { "repre", { 150, 400, 200, 420 } }, { "-", { 202, 400, 210, 420 } } }, { 100, 400, 210, 420 } },
            makeOcrLine(100, 428, 20, { "sentations", "work." })
        };
        EXPECT_EQ(hoverWordAt(hSplit, 0, 1, 96, fakeDict).sentence, std::string("that representations work."));
    }

    // 2. Social feed chrome, large heading, paragraph gap, and bullet list isolation
    {
        std::vector<OcrLineBox> feed = {
            makeOcrLine(100, 100, 20, { "History", "Insights", "@HistInsights", "\xC2\xB7", "3h" }),
            makeOcrLine(100, 128, 20, { "Confucianism", "shaped", "Japanese", "governance" }),
            makeOcrLine(100, 154, 20, { "during", "the", "Edo", "period." }),
            makeOcrLine(100, 182, 20, { "Translate", "post" }),
            makeOcrLine(100, 210, 20, { "12", "45", "890", "15K" }, 34)
        };
        OcrHit fHit = hoverWordAt(feed, 1, 0);
        EXPECT_EQ(fHit.sentence, std::string("Confucianism shaped Japanese governance during the Edo period."));
        EXPECT_EQ(fHit.sentenceLines, std::string("Confucianism shaped Japanese governance\nduring the Edo period."));

        std::vector<OcrLineBox> paraBreak = {
            makeOcrLine(100,  50, 34, { "East", "Asian", "Thought" }, 10, 15),
            makeOcrLine(100,  96, 20, { "First", "paragraph", "without", "ending", "period" }),
            makeOcrLine(100, 136, 20, { "Confucianism", "influenced", "Japanese", "schools" }),
            makeOcrLine(100, 162, 20, { "across", "multiple", "centuries." })
        };
        EXPECT_EQ(hoverWordAt(paraBreak, 2, 0).sentence, std::string("Confucianism influenced Japanese schools across multiple centuries."));

        std::vector<OcrLineBox> bullets = {
            makeOcrLine(100, 100, 20, { "-", "First", "bullet", "without", "period" }),
            makeOcrLine(100, 126, 20, { "-", "Confucianism", "shaped", "civic", "duty" }),
            makeOcrLine(100, 152, 20, { "-", "Third", "bullet", "item" })
        };
        OcrHit bHit = hoverWordAt(bullets, 1, 1);
        EXPECT_TRUE(bHit.sentence.find("First") == std::string::npos && bHit.sentence.find("Third") == std::string::npos);

        std::vector<OcrLineBox> tearedFeed = {
            makeOcrLine(100,  72, 20, { "Alenky", "@AlenkyNew" }),
            makeOcrLine(100, 100, 18, { "O", "Translated", "from", "Russian", "Show", "original" }),
            makeOcrLine(100, 126, 20, { "I", "teared", "up..." }),
            makeOcrLine(100, 152, 20, { "This", "is", "literally", "a", "test", "of", "how", "well-off", "you", "are" })
        };
        OcrHit tearHit = hoverWordAt(tearedFeed, 2, 1);
        EXPECT_TRUE(tearHit.paragraphContext.find('\n') != std::string::npos && tearHit.sentence.find("This is literally") == std::string::npos);
        EXPECT_FALSE(hasSuspiciousOcrSentenceBoundary(tearHit));
    }

    // 3. 11-row SentenceBoundaryCase table + suspicious-boundary structural detector
    {
        OcrLineBox tightCode1 = makeOcrLine(100, 100, 20, { "Added", "strict", "truncation", "retry", "(cr.", "truncated", "/", "salvaged", "JSON)", "plus" });
        const int shift = (tightCode1.words[4].screenRect.right + 1) - tightCode1.words[5].screenRect.left;
        for (size_t k = 5; k < tightCode1.words.size(); ++k) {
            tightCode1.words[k].screenRect.left += shift;
            tightCode1.words[k].screenRect.right += shift;
        }
        tightCode1.screenRect.right += shift;

        struct SentenceBoundaryCase {
            std::vector<OcrLineBox> lines; size_t lineIdx; size_t wordIdx;
            const char* expectWord; const char* expectSubstr;
        };
        const SentenceBoundaryCase sbCases[] = {
            { { tightCode1, makeOcrLine(100, 126, 20, { "completeness", "guard", "so", "partial", "translations", "are", "never", "saved." }) },
              0, 7, "salvaged", "Added strict truncation retry (cr.truncated / salvaged JSON) plus completeness guard so partial translations are never saved." },
            { { makeOcrLine(86, 100, 20, { "-", "Added", "strict", "truncation", "retry", "(cr." }),
                makeOcrLine(100, 126, 20, { "truncated", "/", "salvaged", "JSON)", "plus", "completeness", "guard." }) },
              1, 2, "salvaged", "Added strict truncation retry" },
            { { makeOcrLine(100, 100, 20, { "Latency", "stayed", "around", "0.9s-1.5s.", "I", "left", "config.json", "untouched." }) }, 0, 0, "Latency", "Latency stayed around 0.9s-1.5s." },
            { { makeOcrLine(100, 100, 20, { "Latency", "stayed", "around", "0.9s-1.5s.", "I", "left", "config.json", "untouched." }) }, 0, 7, "untouched", "I left config.json untouched." },
            { { makeOcrLine(100, 100, 20, { "i", "tried", "it.", "it", "worked", "great." }) }, 0, 4, "worked", "it worked great." },
            { { makeOcrLine(100, 100, 20, { "First", "sentence.", "(Second", "sentence.)", "Third", "sentence." }) }, 0, 4, "Third", "Third sentence." },
            { { makeOcrLine(84, 100, 20, { "\xE2\x80\xA2", "Slightly", "relaxed", "lower", "line-height", "clustering", "ratio", "(", "o.", "72", "\xE2\x86\x92" }),
                makeOcrLine(100, 126, 20, { "0.", "65,", "keeping", "upper", "bound", "1.35)", "so", "short", "lines", "stay", "attached." }) }, 0, 5, "clustering", "stay attached." },
            { { makeOcrLine(100, 100, 20, { "In", "Physics", "(esp.", "in", "fluid", "mech.)", "we're", "trying", "to", "model", "details" }),
                makeOcrLine(100, 126, 20, { "such", "as", "turbulences,", "vortices,", "correct", "spectra/phases." }) },
              1, 3, "vortices", "In Physics (esp. in fluid mech.) we're trying to model details such as turbulences, vortices, correct spectra/phases." },
            { { makeOcrLine(100, 100, 20, { "He", "paused...", "and", "then", "smiled", "quietly." }) }, 0, 4, "smiled", "He paused... and then smiled quietly." },
            { { makeOcrLine(100, 100, 20, { "Translated", "from", "Russian,", "the", "novel", "became", "a", "classic." }) }, 0, 4, "novel", "Translated from Russian, the novel became a classic." },
            { { makeOcrLine(20,  20, 24, { "Cre-dependent", "adeno-associated", "viral", "vectors", "(pAAV9-hSyn-FLEX-" }),
                makeOcrLine(20,  50, 24, { "iGluSnFR3-v857-SGZ", "175182,", "pAAV1-Syn-Flex-NES-jRGECO1a-" }),
                makeOcrLine(20,  80, 24, { "WPRE-SV40", "100853;", "Addgene)", "were", "injected", "into", "ALM.", "Two", "mice" }),
                makeOcrLine(20, 110, 24, { "(n", "=", "12", "sessions)", "were", "only", "injected", "with", "iGluSnFR3", "and", "were", "included" }),
                makeOcrLine(20, 140, 24, { "in", "some", "analyses." }) },
              3, 8, "iGluSnFR3", "Two mice (n = 12 sessions) were only injected with iGluSnFR3 and were included in some analyses." },
        };
        for (const auto& sc : sbCases) {
            OcrHit h = hoverWordAt(sc.lines, sc.lineIdx, sc.wordIdx);
            EXPECT_EQ(h.word, std::string(sc.expectWord));
            EXPECT_TRUE(h.sentence.find(sc.expectSubstr) != std::string::npos);
            EXPECT_FALSE(hasSuspiciousOcrSentenceBoundary(h));
        }

        auto makeBndHit = [](const char* w, const char* sent, bool trunc = false) {
            OcrHit h; h.found = h.hasSentenceContext = true; h.word = w; h.sentence = sent; h.sentenceTruncated = trunc;
            return h;
        };
        EXPECT_TRUE(hasSuspiciousOcrSentenceBoundary(makeBndHit("clustering", "Slightly relaxed lower line-height clustering ratio ( o.")));
        EXPECT_TRUE(hasSuspiciousOcrSentenceBoundary(makeBndHit("salvaged", "truncated / salvaged JSON) plus completeness guard.")));
        EXPECT_TRUE(hasSuspiciousOcrSentenceBoundary(makeBndHit("thinking", "Note on config.json: latency spikes occurred", true)));
        EXPECT_TRUE(hasSuspiciousOcrSentenceBoundary(makeBndHit("現在地", "「現在地」の英訳が「You are here")));
        EXPECT_FALSE(hasSuspiciousOcrSentenceBoundary(makeBndHit("resilient", "1) She remained resilient (even after setbacks).")));
    }

    // 4. textLooksLikeSentenceContext, Elden Ring menu, and Gemini Silicon tweet+banner layout
    {
        struct ContextCase { const char* sent; const char* word; bool checkGarb; bool expected; };
        const ContextCase ctxCases[] = {
            { "Play", "Play", true, false },                          { "Load Game", "Load", true, false },
            { "Adobe Acrobat", "Acrobat", true, false },              { "Save As...", "Save", true, false },
            { "File Edit View Selection Go Run Help", "Run", true, false },
            { "开始游戏", "开始", true, false },                      { "神经网络建模", "神经网络", true, false },
            { "파일 열기", "열기", false, false },                    { "เชื้อชาติ", "เชื้อชาติ", false, false },
            { "不想闻汽车臭味", "闻", true, true },                   { "The ephemeral beauty fades.", "ephemeral", true, true },
            { "源的Protenix之上。", "Protenix", true, true },         { "result = dictMgr_.compute_gradient(loss_tensor);", "gradient", true, true },
            { "PRESS F TO INTERACT", "INTERACT", true, true },        { "지금 가.", "지금", false, true },
            { "이거 봐!", "봐", false, true },                        { "오늘 날씨가 좋아요", "날씨가", false, true },
            { "كيف حالك؟", "حالك", false, true },                     { "ความต่างของแต่ล่ะเชื้อชาติสุดๆ", "เชื้อชาติ", false, true },
            { "Łatwo zauważyć mały błąd w kodzie", "zauważyć", false, true },
        };
        for (const auto& cc : ctxCases) EXPECT_EQ(textLooksLikeSentenceContext(cc.sent, cc.word, cc.checkGarb), cc.expected);

        std::vector<OcrLineBox> menuLines = {
            makeOcrLine(120, 80, 40, { "ELDEN", "RING" }, 12, 18), makeOcrLine(140, 180, 24, { "Continue" }),
            makeOcrLine(140, 224, 24, { "Play" }), makeOcrLine(140, 268, 24, { "Load", "Game" }),
            makeOcrLine(140, 312, 24, { "Settings" }), makeOcrLine(140, 356, 24, { "Quit" })
        };
        OcrHit menuHit = hoverWordAt(menuLines, 2, 0);
        EXPECT_TRUE(!menuHit.hasSentenceContext && menuHit.word == "Play" && menuHit.nearbyUiTexts.size() >= 3);

        std::vector<OcrLineBox> tweetAndBanner = {
            makeOcrLine(100, 505, 18, { "so", "yeah,", "Helium", "didn't", "even", "last", "a", "day", "before", "the", "Silicon", "hype", "started.", "At" }),
            makeOcrLine(100, 535, 18, { "this", "rate,", "Google", "will", "finish", "the", "entire", "periodic", "table" }),
            makeOcrLine(100, 565, 18, { "gives", "GPT-5", "a", "release", "date." }),
            makeOcrLine(340, 795, 60, { "Gemini", "Silicon" }, 30, 28)
        };
        OcrHit bannerHit = hoverWordAt(tweetAndBanner, 3, 1, 144);
        EXPECT_TRUE(!bannerHit.hasSentenceContext && bannerHit.sentence == "Gemini Silicon");
        EXPECT_TRUE(bannerHit.spatialLinesContext.find("[CUR] Gemini [[Silicon]]") != std::string::npos);
        EXPECT_TRUE(bannerHit.spatialLinesContext.find("so yeah") == std::string::npos && bannerHit.spatialLinesContext.find("GPT-5") == std::string::npos);
    }

    // 5. Horizontal inline code-pill coalescing, reading-order sort, >340B visual-unit clamping
    {
        std::vector<OcrLineBox> splitRow = {
            makeOcrLine(100, 100, 20, { "Compounding", "Timeout", "Multiplication:" }),
            makeOcrLine(416,  99, 22, { "executeChatComp1etionStream" }),
            makeOcrLine(668, 100, 20, { "previously", "passed", "100%", "of", "budgetMs", "into" }),
            makeOcrLine(100, 128, 20, { "fallback,", "4xx", "downgrade,", "and", "thinking-truncation", "retry." })
        };
        EXPECT_EQ(hoverWordAt(splitRow, 0, 2).sentence, std::string(
            "Compounding Timeout Multiplication: executeChatComp1etionStream previously passed 100% of budgetMs into "
            "fallback, 4xx downgrade, and thinking-truncation retry."));

        std::vector<OcrLineBox> staggered = {
            makeOcrLine(300, 90, 20, { "right" }), makeOcrLine(180, 96, 20, { "middle" }),
            makeOcrLine(60, 102, 20, { "left" }),  makeOcrLine(60, 134, 20, { "nextRow" })
        };
        EXPECT_EQ(ocr_detail::sortOcrLineIndicesByReadingOrder(staggered), (std::vector<int>{ 1, 0, 2, 3 }));

        const std::string cjkLead = "在现代大规模分布式存储与容错复制系统的工程实践当中，为了在网络分区和节点故障期间依然保证状态机日志的严格线性一致性与跨地域多副本高可用容灾能力，";
        const std::string cjkTail = "通过任期选举与多数派日志提交机制确保每个副本按相同顺序应用所有已提交的状态变更指令并避免脑裂风险以及陈旧领导者节点的脏读请求。";
        std::vector<OcrLineBox> longCjk = { makeOcrLine(100, 100, 22, { cjkLead, "Raft", "consensus", cjkTail }) };
        OcrHit rHit = hoverWordAt(longCjk, 0, 2);
        EXPECT_TRUE(rHit.sentenceTruncated && rHit.wordOffsetInSentence >= 80u);
        EXPECT_TRUE(rHit.sentence.size() >= rHit.wordOffsetInSentence + rHit.wordLenInSentence + 80u);
    }

    // 6. Multilingual pickup, tight-split merge, chooseBetterOcrHit, C++/math sub-tokens, Zelenskyy, and Japanese
    {
        auto cjkDict = [](const std::string& w) {
            const std::string l = toLowerAscii(w);
            return l == "show" || l == "translation" || l == "handshake" || l == "g" || l == "pt" || w == "神经网络" || w == "PyTorch";
        };
        std::vector<OcrLineBox> splitAscii = {
            { "", { { "Show", { 44, 36, 89, 50 } }, { "transl", { 94, 36, 139, 50 } }, { "ation", { 142, 36, 183, 50 } } }, { 44, 36, 183, 50 } },
            { "", { { "G", { 25, 80, 40, 97 } }, { "PT", { 43, 80, 68, 97 } }, { "的", { 70, 76, 91, 100 } } }, { 25, 76, 95, 100 } }
        };
        mergeTightSplitAsciiWords(splitAscii, cjkDict);
        EXPECT_TRUE(splitAscii[0].words[1].text == "translation" && splitAscii[1].words[0].text == "GPT");

        OcrHit enGarb; enGarb.found = true; enGarb.word = "Handshake"; enGarb.sentence = "Handshake E7, 6.3 fN3A\xC3\x85-}\xC3\xA4Yyf+Z";
        OcrHit zhClean; zhClean.found = true; zhClean.word = "Handshake"; zhClean.sentence = "Mercor、Surge、Handshake AI";
        EXPECT_EQ(chooseBetterOcrHit(enGarb, zhClean, cjkDict).sentence, zhClean.sentence);
        OcrHit enStop; enStop.found = true; enStop.word = enStop.sentence = "in";
        OcrHit koClean; koClean.found = koClean.hasSentenceContext = true; koClean.word = "지금"; koClean.sentence = "지금 어디 가고 있어요?";
        EXPECT_EQ(chooseBetterOcrHit(enStop, koClean, [](const std::string& w) { return toLowerAscii(w) == "in"; }).word, std::string("지금"));

        OcrHit trHit = hoverWordAt({ makeOcrLine(20, 40, 22, { "Algoritmalar,", "metin,", "ses", "vb.", "verileri", "çözümleyebilir." }) }, 0, 5, 96, nullptr, { { "tr", "en" } });
        EXPECT_TRUE(trHit.word == "çözümleyebilir" && trHit.sentence.find("vb.") != std::string::npos);

        const OcrLineBox zhLine = makeOcrLine(20, 40, 24, { "我", "们", "在", "PyTorch", "中", "实", "现", "神", "经", "网", "络", "。" }, 2, 12, "");
        OcrHit zhComp = hoverWordAt({ zhLine }, 0, 8, 96, cjkDict, { { "zh", "en" } });
        EXPECT_TRUE(!zhComp.isProvisionalCjkChar && zhComp.word == "神经网络");
        EXPECT_EQ(hoverWordAt({ zhLine }, 0, 3, 96, cjkDict, { { "zh", "en" } }).word, std::string("PyTorch"));

        const OcrLineBox arLine = makeOcrLine(20, 40, 26, { "AI", "الذكاء", "الاصطناعي" });
        EXPECT_FALSE(extractHoveredWordAndSentence({ arLine }, wordCenterX(arLine, 1), lineCenterY(arLine), 96, nullptr, { { "en", "zh", "tr" } }).found);
        EXPECT_EQ(hoverWordAt({ arLine }, 0, 1, 96, nullptr, { { "ar", "en" } }).word, std::string("الذكاء"));
        EXPECT_EQ(hoverWordAt({ makeOcrLine(20, 40, 24, { "वह", "घर", "गया।" }) }, 0, 2, 96, nullptr, { { "hi", "en" } }).word, std::string("गया"));
        EXPECT_EQ(hoverWordAt({ makeOcrLine(20, 40, 24, { "שלום", "עולם!" }) }, 0, 0, 96, nullptr, { { "he" } }).word, std::string("שלום"));

        const OcrLineBox mathLine = makeOcrLine(20, 40, 24, { "L(θ)", "=", "Σ_i", "f(x)=convex(x)+g(y)", "defines", "the", "regularized", "objective." });
        EXPECT_FALSE(extractHoveredWordAndSentence({ mathLine }, wordCenterX(mathLine, 2), lineCenterY(mathLine), 96).found);
        EXPECT_EQ(hoverWordAt({ mathLine }, 0, 6).word, std::string("regularized"));

        const OcrLineBox codeLine{ "", {
            { "dictMgr_.compute_gradient(loss_tensor);", { 20, 40, 420, 62 } },
            { "std::unordered_map<std::string,int>", { 436, 40, 756, 62 } },
            { "isResilientNode", { 770, 40, 920, 62 } } }, { 20, 40, 920, 62 } };
        EXPECT_EQ(extractHoveredWordAndSentence({ codeLine }, 230, 51, 96).word, std::string("gradient"));
        EXPECT_EQ(extractHoveredWordAndSentence({ codeLine }, 360, 51, 96).word, std::string("tensor"));
        EXPECT_EQ(extractHoveredWordAndSentence({ codeLine }, 520, 51, 96).word, std::string("unordered"));
        EXPECT_EQ(extractHoveredWordAndSentence({ codeLine }, 830, 51, 96).word, std::string("Resilient"));

        auto ecdictMock = [](const std::string& w) { return toLowerAscii(w) == "ene" || toLowerAscii(w) == "president"; };
        const OcrLineBox zelLine = makeOcrLine(100, 100, 21, { "Volodymyr", "Zelenskyy", "/", "BonoAhMVIP", "3eneHcbKMii" });
        EXPECT_FALSE(extractHoveredWordAndSentence({ zelLine }, wordCenterX(zelLine, 3), lineCenterY(zelLine), 96, ecdictMock, { { "en", "zh" } }).found);
        EXPECT_FALSE(extractHoveredWordAndSentence({ zelLine }, wordCenterX(zelLine, 4), lineCenterY(zelLine), 96, ecdictMock, { { "en", "zh" } }).found);
        EXPECT_EQ(hoverWordAt({ zelLine }, 0, 1, 96, ecdictMock, { { "en", "zh" } }).word, std::string("Zelenskyy"));

        EXPECT_EQ(hoverWordAt({ makeOcrLine(20, 40, 22, { "회의가", "끝났다.", "2시간", "후에", "시작한다." }) }, 0, 3, 96, nullptr, { { "ko", "en" } }).sentence,
                  std::string("2시간 후에 시작한다."));
        std::vector<std::string> ko20(20, "한국어문장이");
        ko20[10] = "지금"; ko20[19] += ".";
        OcrHit lkHit = hoverWordAt({ makeOcrLine(20, 40, 22, ko20) }, 0, 10, 96, nullptr, { { "ko", "en" } });
        EXPECT_TRUE(!lkHit.sentenceTruncated && lkHit.sentence.size() > 350);

        auto zhOnlyKnown = [](const std::string& w) { return w == "現在" || w == "著作"; };
        OcrPickupOptions jaOpts{ { "en", "zh", "ja" } };
        const OcrLineBox attachedJa = makeOcrLine(100, 100, 22, { "「現", "在", "地」", "の", "確認。" }, 1, 16, "");
        for (size_t wi : { size_t(0), size_t(1), size_t(2) }) {
            OcrHit jaHit = hoverWordAt({ attachedJa }, 0, wi, 96, zhOnlyKnown, jaOpts, (wi == 0 ? 8 : (wi == 2 ? -8 : 0)));
            EXPECT_TRUE(jaHit.word == "現在地" && !hasSuspiciousOcrSentenceBoundary(jaHit));
        }
        EXPECT_EQ(hoverWordAt({ makeOcrLine(100, 100, 22, { "「現在」", "「未来」", "の選択。" }, 2, 14, "") }, 0, 0, 96, nullptr, jaOpts).word,
                  std::string("現在"));

        const OcrLineBox dialogueJa = makeOcrLine(100, 100, 22, { "「昨日", "は雨だった。」", "今日", "は晴れている。" }, 1, 14, "");
        OcrHit d1 = hoverWordAt({ dialogueJa }, 0, 0, 96, nullptr, jaOpts, 6);
        OcrHit d2 = hoverWordAt({ dialogueJa }, 0, 2, 96, nullptr, jaOpts);
        EXPECT_TRUE(d1.sentence == "「昨日は雨だった。」" && d2.sentence == "今日は晴れている。");
        EXPECT_TRUE(!hasSuspiciousOcrSentenceBoundary(d1) && !hasSuspiciousOcrSentenceBoundary(d2));

        DictEntry cedict; cedict.found = true; cedict.headword = "現在"; cedict.phonetic = "xiàn zài"; cedict.source = "CC-CEDICT";
        cedict.senses.push_back({ "", "", "now" });
        DictEntry zhKeep = cedict, jaStrip = cedict;
        EXPECT_TRUE(!stripMismatchedChineseDictForContext(zhKeep, "他現在不在家。") && stripMismatchedChineseDictForContext(jaStrip, "「現在地」の確認。"));
        EXPECT_FALSE(jaStrip.found);
    }
}

void testSelectableTextPickerCrossPlatformInvariants() {
    const std::string jaDoc = "可愛い猫速報 @pwkwjwt · 7h\nShow translation\nお医者さんが入ってきて\n注射だと察した猫";
    OcrHit hJa = pickFromSyntheticDoc(jaDoc, "医", 0);
    expectValidHitSpan(hJa);
    EXPECT_TRUE(hJa.fromDirectText && hJa.word == "医者");
    EXPECT_TRUE(hJa.sentence.find("お医者さんが入ってきて注射だと察した猫") != std::string::npos);
    EXPECT_TRUE(hJa.sentence.find("@pwkwjwt") == std::string::npos);
    EXPECT_TRUE(hJa.spatialLinesContext.find("Show translation\nお[[医者]]さんが入ってきて\n注射だと察した猫") != std::string::npos);
    EXPECT_EQ(resolveDirectTextWordRect(hJa.lineWords, "お医者", hJa.wordRect.left + 5).width(), 60);

    const std::string eastAsiaTweet =
        "びゃくや.txt @Byakuya_txt · 5h\nShow translation\n"
        "中国での東アジアの人の呼び方\n"
        "女の日本人：樱花妹(yīng huā mèi,桜の女の子)\n"
        "男の日本人：寿司郎(shòu sī láng,スシロー、寿司の男の子)\n"
        "女の韓国人：泡菜妹(pào cài mèi,キムチの女の子)\n"
        "男の韓国人：泡菜欧巴(pào cài ǒu bà,キムチのオッパ、キムチのイケメン)\n"
        "女の中国人：熊猫妹(xióng māo mèi,パンダの女の子)\n"
        "男の中国人←これ見たことない\n"
        "もしかして熊猫太郎？";
    OcrHit hMoshi = pickFromSyntheticDoc(eastAsiaTweet, "もしかして", 0);
    EXPECT_TRUE(hMoshi.found && hMoshi.fromDirectText && hMoshi.word == "も");
    EXPECT_TRUE(hMoshi.sentence.find("bà,キムチのオッパ") == std::string::npos);
    EXPECT_TRUE(hMoshi.spatialLinesContext.find("\n[[も]]しかして熊猫太郎？") != std::string::npos);

    const std::string codeAndWikiDoc =
        "[[nodiscard]] bool validateToken();\nSee [[ArchitectureGuide]] for details.\n// Verify resilient retry behavior under packet loss.";
    OcrHit hCode = pickFromSyntheticDoc(codeAndWikiDoc, "resilient", 0);
    expectValidHitSpan(hCode);
    EXPECT_TRUE(hCode.fromDirectText && hCode.hoveredLine == "// Verify resilient retry behavior under packet loss.");
    EXPECT_EQ(hCode.hoveredLine.substr(hCode.wordOffsetInLine, hCode.wordLenInLine), std::string("resilient"));

    EXPECT_FALSE(pickFromSyntheticDoc(jaDoc, "猫", 0, /*clickMargin=*/true).found);

    struct DirectLangCase {
        const char* doc; const char* sub; size_t subOff; const char* expectWord;
        const char* refineTarget; int cursorOffX; int expectMinW; int expectExactW;
    };
    const DirectLangCase langCases[] = {
        { "바둑언어는 통해서 한국인의 한국말을 손짓만 보고 이해해서 설명했다.", "한국말을", 1, "한국말을", "한국말", 10, 60, 60 },
        { "Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var.", "öğrenmeye", 2, "öğrenmeye", "öğrenmeye", 10, 90, 90 },
        { "Hablando del equipo de promoción de la película después del estreno.", "promoción", 6, "promoción", "promoción", 10, 90, 90 },
        { "Mình tới thành phố Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.", "thành phố năm", 1, "thành", "thành phố", 5, 90, 90 },
        { "L'intelligence artificielle transforme le monde.", "L'intelligence", 5, "L'intelligence", "intelligence", 50, 120, 120 },
        { "เทคโนโลยีปัญญาประดิษฐ์กำลังเปลี่ยนโลก", "ปัญญาประดิษฐ์", 4, "", "ปัญญาประดิษฐ์", 5, 100, 0 },
    };
    for (const auto& lc : langCases) {
        OcrHit h = pickFromSyntheticDoc(lc.doc, lc.sub, lc.subOff);
        EXPECT_TRUE(h.found && h.fromDirectText);
        if (lc.expectWord[0] != '\0') EXPECT_EQ(h.word, std::string(lc.expectWord));
        else EXPECT_TRUE(!h.word.empty());
        RectI rr = resolveDirectTextWordRect(h.lineWords, lc.refineTarget, h.wordRect.left + lc.cursorOffX);
        EXPECT_TRUE(!rr.empty() && rr.width() >= lc.expectMinW);
        if (lc.expectExactW > 0) EXPECT_EQ(rr.width(), lc.expectExactW);
    }
    EXPECT_EQ(pickFromSyntheticDoc(langCases[3].doc, langCases[3].sub, langCases[3].subOff).spatialLinesContext,
              std::string("Mình tới thành phố Thành Đô, nhìn đúng kiểu [[thành]] phố năm 2050 luôn."));

    const std::string softWrapped = "第一行测试文字内容非常长第二行中第三行尾巴文字内容很长";
    std::vector<uint32_t> cps;
    for (size_t pos = 0; pos < softWrapped.size(); ) cps.push_back(decodeUtf8Codepoint(softWrapped, pos));
    std::vector<RectI> rects(cps.size());
    for (size_t i = 0; i < cps.size(); ++i) {
        const int row = (i < 11) ? 0 : ((i < 15) ? 1 : 2);
        const int col = (row == 0) ? static_cast<int>(i) : ((row == 1) ? static_cast<int>(i - 11) : static_cast<int>(i - 15));
        rects[i] = { 100 + col * 20, 100 + row * 30, 120 + col * 20, 122 + row * 30 };
    }
    size_t queries = 0;
    std::atomic<bool> cancelFlag{ false };
    OcrPickupOptions opts{ { "zh" }, &cancelFlag };
    const size_t targetIdx = 13;
    auto queryFn = [&](size_t s, size_t e, RectI& out) -> bool {
        ++queries;
        if (s >= e || e > rects.size()) return false;
        out = rects[s];
        for (size_t k = s + 1; k < e; ++k) {
            out.left = std::min(out.left, rects[k].left);
            out.top = std::min(out.top, rects[k].top);
            out.right = std::max(out.right, rects[k].right);
            out.bottom = std::max(out.bottom, rects[k].bottom);
        }
        return true;
    };
    OcrHit hWrap = resolveSelectableTextHit(cps, targetIdx, (rects[targetIdx].left + rects[targetIdx].right) / 2,
        (rects[targetIdx].top + rects[targetIdx].bottom) / 2, 96, [](const std::string&) { return false; }, opts, queryFn);
    EXPECT_TRUE(hWrap.found && hWrap.lineWords.size() == 4 && queries <= 8);

    queries = 0;
    cancelFlag.store(true, std::memory_order_release);
    OcrHit hCancel = resolveSelectableTextHit(cps, targetIdx, (rects[targetIdx].left + rects[targetIdx].right) / 2,
        (rects[targetIdx].top + rects[targetIdx].bottom) / 2, 96, [](const std::string&) { return false; }, opts, queryFn);
    EXPECT_TRUE(!hCancel.found && queries == 0);
}

void testCjkGlyphMatcherAndLookAlikes() {
    static constexpr uint32_t kSpecialCps[] = {
        0x71A5, 0x826E, 0x8585, 0x76B4, 0x82F6, 0x8336, 0x837C, 0x95FB, 0x95AB,
        0x81ED, 0x7687, 0x672A, 0x672B, 0x5DF1, 0x5DF2, 0x5DF3, 0x620A, 0x620C,
        0x620D, 0x8FA8, 0x8FA9, 0x74E3, 0x7136, 0x75B2, 0x5F79, 0x4E0D, 0x6C7D
    };
    auto inTestPool = [](const std::string& u8) -> bool {
        size_t pos = 0;
        const uint32_t cp = decodeUtf8Codepoint(u8, pos);
        if (pos != u8.size()) return false;
        if (cp >= 0x4E00 && cp < 0x5280) return true;
        for (uint32_t sp : kSpecialCps) if (cp == sp) return true;
        return false;
    };

    const std::wstring cacheFile = tempTestDirW() + L"hoverdict_test_cjk_def_v1.bin";
    removeFileIfExistsW(cacheFile);

#ifdef _WIN32
    const bool hasYaHei   = hasGdiCjkFont(L"Microsoft YaHei");
    const bool hasYaHeiUi = hasGdiCjkFont(L"Microsoft YaHei UI");
    const bool hasSimSun  = hasGdiCjkFont(L"SimSun");
    const bool hasAnyCjkFont = hasYaHei || hasYaHeiUi || hasSimSun;
#else
    const bool hasAnyCjkFont = true;
#endif

    CjkGlyphMatcher matcher;
    matcher.buildSync(inTestPool, cacheFile);
    CjkGlyphMatcher cachedMatcher;
    if (hasAnyCjkFont) {
        EXPECT_TRUE(matcher.isReady() && matcher.indexedCharCount() >= 1150);
        cachedMatcher.buildSync(inTestPool, cacheFile);
        EXPECT_TRUE(cachedMatcher.isReady());
        EXPECT_EQ(cachedMatcher.indexedCharCount(), matcher.indexedCharCount());
    }
    removeFileIfExistsW(cacheFile);

#ifdef _WIN32
    if (hasYaHei && cachedMatcher.isReady()) {
        struct OutlinedCase { const wchar_t* wch; const char* utf8; COLORREF fill; };
        const OutlinedCase cases[] = {
            { L"\x82F6", "苶", RGB(236, 86, 86)  }, { L"\x71A5", "熥", RGB(252, 244, 130) },
            { L"\x826E", "艮", RGB(252, 244, 130) }, { L"\x8585", "薅", RGB(252, 244, 130) },
            { L"\x76B4", "皴", RGB(252, 244, 130) }
        };
        for (const auto& c : cases) {
            CapturedImage img = renderTestTextBitmap(180, 140, RGB(206, 194, 175), c.fill, L"Microsoft YaHei", 48, FW_BOLD, c.wch, true, 144);
            img.cursorX = 90; img.cursorY = 70;
            CjkGlyphMatch m = cachedMatcher.matchAtCursor(img);
            EXPECT_TRUE(m.valid && m.outlinedText && m.isStrong && m.topCharUtf8 == c.utf8);
        }

        CapturedImage nieImg = renderTestTextBitmap(180, 140, RGB(206, 194, 175), RGB(236, 86, 86), L"Microsoft YaHei", 48, FW_BOLD, L"\x82F6", true, 144);
        nieImg.cursorX = 90; nieImg.cursorY = 70;
        CjkGlyphMatch nieM = cachedMatcher.matchAtCursor(nieImg);
        EXPECT_TRUE(nieM.topScore > cachedMatcher.scoreCandidate(nieM, "茶") + 0.05f);
        EXPECT_TRUE(nieM.topScore > cachedMatcher.scoreCandidate(nieM, "荼") + 0.08f);

        DictEntry nieDict;
        nieDict.found = true; nieDict.headword = "苶"; nieDict.phonetic = "nié";
        nieDict.senses.push_back({ "", "疲惫", "tired; exhausted" });
        const std::string hint = CjkGlyphMatcher::formatVisualHint(nieM, &nieDict);
        EXPECT_TRUE(hint.find("苶") != std::string::npos && hint.find("nié") != std::string::npos && hint.find("茶") == std::string::npos);

        // Multi-character OutlinedCjkVideo 920x520 line ('熥 艮 薅 皴 苶') at 144 DPI
        {
            HDC sdc = GetDC(nullptr);
            HDC mdc = CreateCompatibleDC(sdc);
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = 920; bmi.bmiHeader.biHeight = -520;
            bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP hbmp = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            HGDIOBJ oldB = SelectObject(mdc, hbmp);
            HBRUSH bgBr = CreateSolidBrush(RGB(206, 194, 175));
            RECT fullRc{ 0, 0, 920, 520 };
            FillRect(mdc, &fullRc, bgBr);
            DeleteObject(bgBr);
            SetBkMode(mdc, TRANSPARENT);
            auto drawOut = [&](const wchar_t* t, int x, int y, int sz, COLORREF fc) {
                HFONT f = CreateFontW(-sz, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Microsoft YaHei");
                HGDIOBJ of = SelectObject(mdc, f);
                SetTextColor(mdc, RGB(12, 12, 12));
                for (int dy = -3; dy <= 3; ++dy) for (int dx = -3; dx <= 3; ++dx) if (dx * dx + dy * dy <= 10) TextOutW(mdc, x + dx, y + dy, t, static_cast<int>(wcslen(t)));
                SetTextColor(mdc, fc);
                TextOutW(mdc, x, y, t, static_cast<int>(wcslen(t)));
                SelectObject(mdc, of); DeleteObject(f);
            };
            drawOut(L"\x71A5", 90, 86, 52, RGB(252, 244, 130));
            drawOut(L"\x826E", 162, 86, 52, RGB(252, 244, 130));
            drawOut(L"\x8585", 234, 86, 52, RGB(252, 244, 130));
            drawOut(L"\x76B4", 306, 86, 52, RGB(252, 244, 130));
            drawOut(L"\x82F6", 378, 86, 52, RGB(236, 86, 86));
            CapturedImage scene;
            scene.width = 920; scene.height = 520; scene.dpi = 144;
            scene.screenX = 140; scene.screenY = 110;
            scene.bgra.assign(static_cast<const uint8_t*>(bits), static_cast<const uint8_t*>(bits) + 920 * 520 * 4);
            for (size_t i = 3; i < scene.bgra.size(); i += 4) scene.bgra[i] = 255;
            SelectObject(mdc, oldB); DeleteObject(hbmp); DeleteDC(mdc); ReleaseDC(nullptr, sdc);

            scene.cursorX = 140 + 404; scene.cursorY = 110 + 114;
            CjkGlyphMatch mNie = cachedMatcher.matchAtCursor(scene);
            scene.cursorX = 140 + 260; scene.cursorY = 110 + 114;
            CjkGlyphMatch mHao = cachedMatcher.matchAtCursor(scene);
            EXPECT_EQ(mNie.topCharUtf8, std::string("苶"));
            EXPECT_EQ(mHao.topCharUtf8, std::string("薅"));
        }
    }

    if (hasYaHeiUi && cachedMatcher.isReady()) {
        CapturedImage img = renderTestTextBitmap(140, 80, RGB(243, 243, 243), RGB(25, 25, 25), L"Microsoft YaHei UI", 14, FW_NORMAL, L"\x4E0D\x95FB\x6C7D", false, 96);
        img.cursorX = 70; img.cursorY = 40;
        RectI knownBox{ 63, 33, 77, 47 };
        CjkGlyphMatch m = cachedMatcher.matchAtCursor(img, &knownBox);
        EXPECT_TRUE(m.valid && cachedMatcher.scoreCandidate(m, "闻") > cachedMatcher.scoreCandidate(m, "闫") + 0.05f);

        CapturedImage retina = renderTestTextBitmap(280, 160, RGB(243, 243, 243), RGB(25, 25, 25), L"Microsoft YaHei UI", 28, FW_NORMAL, L"\x4E0D\x95FB\x6C7D", false, 96);
        retina.pixelScale = 2.0f; retina.screenX = 100; retina.screenY = 50;
        retina.cursorX = 170; retina.cursorY = 90;
        RectI retinaKnownBox{ 163, 83, 177, 97 };
        CjkGlyphMatch rm = cachedMatcher.matchAtCursor(retina, &retinaKnownBox);
        EXPECT_TRUE(rm.valid && rm.glyphScreenRect.left >= 160 && rm.glyphScreenRect.right <= 180);
        EXPECT_TRUE(cachedMatcher.scoreCandidate(rm, "闻") > cachedMatcher.scoreCandidate(rm, "闫") + 0.05f);
    }

    if (hasSimSun && cachedMatcher.isReady()) {
        struct SerifPair { const wchar_t* text; const char* expectUtf8; };
        const SerifPair pairs[] = {
            { L"\x4E0D\x672A\x6C7D", "未" }, { L"\x4E0D\x672B\x6C7D", "末" },
            { L"\x4E0D\x82F6\x6C7D", "苶" }, { L"\x4E0D\x8336\x6C7D", "茶" }, { L"\x4E0D\x837C\x6C7D", "荼" },
            { L"\x4E0D\x620A\x6C7D", "戊" }, { L"\x4E0D\x620C\x6C7D", "戌" }, { L"\x4E0D\x620D\x6C7D", "戍" }
        };
        for (const auto& p : pairs) {
            CapturedImage img = renderTestTextBitmap(140, 80, RGB(250, 250, 250), RGB(20, 20, 20), L"SimSun", 22, FW_NORMAL, p.text, false, 96);
            img.cursorX = 70; img.cursorY = 40;
            CjkGlyphMatch m = cachedMatcher.matchAtCursor(img);
            EXPECT_TRUE(m.valid && m.topCharUtf8 == p.expectUtf8);
        }
    }

    if (cachedMatcher.isReady()) {
        CapturedImage eng = renderTestTextBitmap(240, 80, RGB(255, 255, 255), RGB(20, 20, 20), L"Segoe UI", 22, FW_NORMAL, L"ubiquitous", false, 96);
        eng.cursorX = 120; eng.cursorY = 40;
        EXPECT_FALSE(cachedMatcher.matchAtCursor(eng).isStrong);

        for (const wchar_t* koWord : { L"\xD2B8\xB7FC\xD504", L"\xC9C0\xAE08", L"\xCD9C\xAD6D\xAE08\xC9C0" }) {
            CapturedImage koImg = renderTestTextBitmap(220, 80, RGB(255, 255, 255), RGB(20, 20, 20), L"Malgun Gothic", 22, FW_NORMAL, koWord, false, 144);
            koImg.cursorX = 110; koImg.cursorY = 40;
            EXPECT_FALSE(cachedMatcher.matchAtCursor(koImg).isStrong);
        }
    }
#endif

    CapturedImage blank;
    blank.width = 120; blank.height = 100; blank.dpi = 96;
    blank.cursorX = 60; blank.cursorY = 50;
    blank.bgra.assign(static_cast<size_t>(120) * 100 * 4, 240);
    EXPECT_FALSE(cachedMatcher.matchAtCursor(blank).valid);

    // Outlined game subtitle fill-isolation over bright textured 3D background
    CapturedImage noisySky = blank;
    noisySky.width = 320; noisySky.height = 96; noisySky.cursorX = 160; noisySky.cursorY = 48;
    noisySky.bgra.resize(static_cast<size_t>(320) * 96 * 4);
    for (int y = 0; y < 96; ++y) {
        for (int x = 0; x < 320; ++x) {
            const uint8_t v = static_cast<uint8_t>(192 + ((x * 13 + y * 29) % 48));
            uint8_t* p = noisySky.bgra.data() + (static_cast<size_t>(y) * 320 + x) * 4;
            p[0] = static_cast<uint8_t>(v - 10); p[1] = v; p[2] = std::min<int>(255, v + 8); p[3] = 255;
        }
    }
    CapturedImage isolated;
    EXPECT_FALSE(tryBuildOutlinedSubtitleStrip(noisySky, isolated));

    // Stamp synthetic white-fill + dark-outline glyph bars across cursor neighborhood
    auto putPx = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
        if (x < 0 || x >= 320 || y < 0 || y >= 96) return;
        uint8_t* p = noisySky.bgra.data() + (static_cast<size_t>(y) * 320 + x) * 4;
        p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
    };
    for (int gx = 120; gx <= 200; gx += 16) {
        for (int y = 34; y <= 62; ++y) {
            for (int x = gx - 3; x <= gx + 3; ++x) putPx(x, y, 22, 22, 28);
        }
        for (int y = 36; y <= 60; ++y) {
            for (int x = gx - 1; x <= gx + 1; ++x) putPx(x, y, 248, 248, 250);
        }
    }
    EXPECT_TRUE(tryBuildOutlinedSubtitleStrip(noisySky, isolated) && isolated.valid());
    const uint8_t* corePx = isolated.bgra.data() + (static_cast<size_t>(48 - isolated.screenY) * isolated.width + (152 - isolated.screenX)) * 4;
    const uint8_t* bgPx   = isolated.bgra.data() + (static_cast<size_t>(12) * isolated.width + 12) * 4;
    EXPECT_TRUE(corePx[0] <= 40 && bgPx[0] == 255);

    // 2x Retina (pixelScale=2.0, point-space screenX/cursorX vs physical-pixel width/height)
    {
        CapturedImage retinaSky;
        retinaSky.width = 1200; retinaSky.height = 360;
        retinaSky.dpi = 96; retinaSky.pixelScale = 2.0f;
        retinaSky.screenX = 100; retinaSky.screenY = 200;
        retinaSky.cursorX = 480; retinaSky.cursorY = 320; // -> pixel (760, 240)
        retinaSky.bgra.resize(static_cast<size_t>(1200) * 360 * 4);
        for (int y = 0; y < 360; ++y) {
            for (int x = 0; x < 1200; ++x) {
                const uint8_t v = static_cast<uint8_t>(192 + ((x * 13 + y * 29) % 48));
                uint8_t* p = retinaSky.bgra.data() + (static_cast<size_t>(y) * 1200 + x) * 4;
                p[0] = static_cast<uint8_t>(v - 10); p[1] = v; p[2] = std::min<int>(255, v + 8); p[3] = 255;
            }
        }
        auto putRetinaPx = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
            if (x < 0 || x >= 1200 || y < 0 || y >= 360) return;
            uint8_t* p = retinaSky.bgra.data() + (static_cast<size_t>(y) * 1200 + x) * 4;
            p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
        };
        for (int gx = 680; gx <= 840; gx += 32) {
            for (int y = 212; y <= 268; ++y) {
                for (int x = gx - 6; x <= gx + 6; ++x) putRetinaPx(x, y, 22, 22, 28);
            }
            for (int y = 216; y <= 264; ++y) {
                for (int x = gx - 2; x <= gx + 2; ++x) putRetinaPx(x, y, 248, 248, 250);
            }
        }
        CapturedImage retinaStrip;
        EXPECT_TRUE(tryBuildOutlinedSubtitleStrip(retinaSky, retinaStrip) && retinaStrip.valid());
        EXPECT_EQ(retinaStrip.pixelScale, 2.0f);
        const int stripCurPxX = static_cast<int>((retinaSky.cursorX - retinaStrip.screenX) * 2);
        const int stripCurPxY = static_cast<int>((retinaSky.cursorY - retinaStrip.screenY) * 2);
        EXPECT_TRUE(stripCurPxX >= 0 && stripCurPxX < retinaStrip.width);
        EXPECT_TRUE(stripCurPxY >= 0 && stripCurPxY < retinaStrip.height);
        const int glyphCenterX = stripCurPxX - ((760 - 744));
        const uint8_t* rCore = retinaStrip.bgra.data() + (static_cast<size_t>(stripCurPxY) * retinaStrip.width + glyphCenterX) * 4;
        EXPECT_TRUE(rCore[0] <= 40);
    }

    // Shared paragraph line-unwrapping (hyphenated wraps, paragraph breaks, CJK unspaced wraps)
    {
        auto mkLine = [](const char* t, RectI r) {
            OcrLineBox l;
            l.text = t;
            l.screenRect = r;
            return l;
        };
        std::vector<OcrLineBox> pLines = {
            mkLine("Deep neural architectures are trans-", { 20, 10, 320, 30 }),
            mkLine("forming modern machine translation.", { 20, 34, 310, 54 }),
            mkLine("Second paragraph starts here.", { 20, 84, 260, 104 })
        };
        EXPECT_EQ(ocr_detail::joinOcrLinesToParagraphs(pLines),
                  std::string("Deep neural architectures are transforming modern machine translation.\n\nSecond paragraph starts here."));

        std::vector<OcrLineBox> cjkLines = {
            mkLine("自然语言处理技术正在", { 20, 10, 220, 30 }),
            mkLine("迅速改变机器翻译体验。", { 20, 34, 230, 54 })
        };
        EXPECT_EQ(ocr_detail::joinOcrLinesToParagraphs(cjkLines),
                  std::string("自然语言处理技术正在迅速改变机器翻译体验。"));
    }

    // Traditional -> Simplified codepoint lookup accuracy
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint(0x570Bu), 0x56FDu); // 國 -> 国
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint(0x9AD4u), 0x4F53u); // 體 -> 体
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint(0x8A9Eu), 0x8BEDu); // 語 -> 语
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint(0x5B78u), 0x5B66u); // 學 -> 学
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint(static_cast<uint32_t>('A')), static_cast<uint32_t>('A'));

#ifdef _WIN32
    {
        CapturedImage subImg = renderTestTextBitmap(520, 120, RGB(218, 214, 202), RGB(250, 250, 252),
                                                    L"Segoe UI", 24, FW_SEMIBOLD, L"Traveler adventure awaits", true, 96);
        subImg.cursorX = 255; subImg.cursorY = 60;
        CapturedImage subStrip;
        EXPECT_TRUE(tryBuildOutlinedSubtitleStrip(subImg, subStrip) && subStrip.valid());
        WinrtOcrEngine ocrEng;
        OcrPickupOptions ocrOpts;
        ocrOpts.sourceLanguages = { "en" };
        OcrHit ocrHit = ocrEng.recognizeAtCursor(subImg, [](const std::string& w) { return w == "adventure" || w == "traveler"; }, ocrOpts);
        EXPECT_TRUE(ocrHit.found && !ocrHit.word.empty());

        // White outlined subtitle over pure white snowfield must still isolate cleanly
        CapturedImage snowImg = renderTestTextBitmap(520, 120, RGB(248, 250, 252), RGB(250, 250, 252),
                                                     L"Segoe UI", 24, FW_SEMIBOLD, L"Traveler adventure awaits", true, 96);
        snowImg.cursorX = 255; snowImg.cursorY = 60;
        CapturedImage snowStrip;
        EXPECT_TRUE(tryBuildOutlinedSubtitleStrip(snowImg, snowStrip) && snowStrip.valid());

        // Dark non-outlined foreign-script ink on white paper must NOT trigger outlined-subtitle
        // counter-space inversion (must defer cleanly to Vision Fallback)
        CapturedImage arPaper = renderTestTextBitmap(520, 120, RGB(255, 255, 255), RGB(22, 22, 26),
                                                     L"Segoe UI", 24, FW_NORMAL,
                                                     L"\x0627\x0644\x0630\x0643\x0627\x0621 \x0627\x0644\x0627\x0635\x0637\x0646\x0627\x0639\x064A",
                                                     false, 96);
        arPaper.cursorX = 260; arPaper.cursorY = 60;
        CapturedImage arStrip;
        EXPECT_FALSE(tryBuildOutlinedSubtitleStrip(arPaper, arStrip));
        OcrHit arHit = ocrEng.recognizeAtCursor(arPaper, [](const std::string&) { return false; }, ocrOpts);
        EXPECT_FALSE(arHit.found);
    }
#endif
}
