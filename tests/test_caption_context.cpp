#include "test_harness.h"
#include "test_net_mocks.h"

#include "ai/model_manager.h"
#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "capture/screen_capture.h"
#include "common/json_lite.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_mock;

namespace {

struct ParsedChatReq {
    std::string model;
    std::string systemPrompt;
    std::string userText;
    bool hasImage = false;
};

void appendUserContentParts(const JsonValue& c, ParsedChatReq& out) {
    if (c.isString()) {
        out.userText += c.asString();
        return;
    }
    if (!c.isArray()) return;
    for (const auto& p : c.asArray()) {
        if (p.get("type").asString() == "text") out.userText += p.get("text").asString();
        if (p.get("type").asString() == "image_url") out.hasImage = true;
    }
}

ParsedChatReq inspectRecordedChatReq(const RecordedHttpRequest& req) {
    ParsedChatReq out;
    const JsonValue j = req.json();
    if (j.get("messages").isArray()) {
        out.model = j.get("model").asString();
        for (const auto& m : j.get("messages").asArray()) {
            const std::string role = m.get("role").asString();
            if (role == "system" && m.get("content").isString()) out.systemPrompt = m.get("content").asString();
            else if (role == "user") appendUserContentParts(m.get("content"), out);
        }
        return out;
    }
    if (!j.get("contents").isArray()) return out;
    const size_t mPos = req.path.find("/models/");
    if (mPos != std::string::npos) {
        const size_t start = mPos + 8;
        const size_t colon = req.path.find(':', start);
        out.model = req.path.substr(start, (colon == std::string::npos) ? std::string::npos : (colon - start));
    }
    const auto& sysParts = j.get("systemInstruction").get("parts");
    if (sysParts.isArray() && !sysParts.asArray().empty()) {
        out.systemPrompt = sysParts.asArray()[0].get("text").asString();
    }
    for (const auto& content : j.get("contents").asArray()) {
        if (!content.get("parts").isArray()) continue;
        for (const auto& part : content.get("parts").asArray()) {
            if (part.get("text").isString()) out.userText += part.get("text").asString();
            if (part.get("inlineData").get("mimeType").asString().find("image/") == 0) out.hasImage = true;
        }
    }
    return out;
}

CapturedImage makeSyntheticFrame(int w, int h, uint8_t rBase, uint8_t gBase, uint8_t bBase, bool stripePattern) {
    CapturedImage img;
    img.width = w;
    img.height = h;
    img.dpi = 96;
    img.monitorRect = { 0, 0, w, h };
    img.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
            const int delta = stripePattern ? (((x / 20 + y / 20) & 1) ? 40 : -20) : 0;
            img.bgra[off + 0] = static_cast<uint8_t>(std::clamp(static_cast<int>(bBase) + delta, 0, 255));
            img.bgra[off + 1] = static_cast<uint8_t>(std::clamp(static_cast<int>(gBase) + delta, 0, 255));
            img.bgra[off + 2] = static_cast<uint8_t>(std::clamp(static_cast<int>(rBase) + delta, 0, 255));
            img.bgra[off + 3] = 255;
        }
    }
    return img;
}

CapturedImage makeDarkDiagramFrame(int w, int h, int shiftCells) {
    CapturedImage img = makeSyntheticFrame(w, h, 0, 0, 0, false);
    const int cellW = std::max(1, w / CaptionFrameLumaSig::kGridW);
    const int cellH = std::max(1, h / CaptionFrameLumaSig::kGridH);
    for (int k = 0; k < 4; ++k) {
        const int gx = (2 + k * 2 + shiftCells) % CaptionFrameLumaSig::kGridW;
        const int gy = (2 + k) % CaptionFrameLumaSig::kGridH;
        const int x0 = gx * cellW + 2;
        const int x1 = std::min(w, (gx + 1) * cellW - 2);
        const int yMid = std::clamp(gy * cellH + cellH / 2, 0, h - 2);
        for (int y = yMid; y <= yMid + 1; ++y) {
            for (int x = x0; x < x1; ++x) {
                const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
                img.bgra[off + 0] = 255;
                img.bgra[off + 1] = 240;
                img.bgra[off + 2] = 200;
                img.bgra[off + 3] = 255;
            }
        }
    }
    return img;
}

class StubContextCapture final : public IScreenCapture {
public:
    bool captureAroundCursor(int, int, CapturedImage&) override { return false; }

    bool captureRegion(const RectI&, CapturedImage& outImg) override {
        captureCalls.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lk(mu_);
        if (!nextFrame_.valid()) return false;
        outImg = nextFrame_;
        if (!nextCtx_.empty()) outImg.context = nextCtx_;
        return true;
    }

    bool querySceneWindowContextExcludingOverlays(const RectI&, ScreenContext& outCtx) override {
        std::lock_guard<std::mutex> lk(mu_);
        outCtx = nextCtx_;
        ++metaQueries_;
        metaCv_.notify_all();
        return true;
    }

    void invalidate() override {}

    void setFrame(CapturedImage img) {
        std::lock_guard<std::mutex> lk(mu_);
        nextFrame_ = std::move(img);
    }

    void setContext(ScreenContext ctx) {
        std::lock_guard<std::mutex> lk(mu_);
        nextCtx_ = std::move(ctx);
    }

    int metaQueryCount() const {
        std::lock_guard<std::mutex> lk(mu_);
        return metaQueries_;
    }

    bool waitForMetaQueries(int minCount, int timeoutMs = 3000) const {
        std::unique_lock<std::mutex> lk(mu_);
        return metaCv_.wait_for(
            lk, std::chrono::milliseconds(timeoutMs), [&]() { return metaQueries_ >= minCount; });
    }

    std::atomic<int> captureCalls{ 0 };

private:
    mutable std::mutex mu_;
    mutable std::condition_variable metaCv_;
    int metaQueries_ = 0;
    CapturedImage nextFrame_;
    ScreenContext nextCtx_;
};

} // namespace

void testCaptionContextParseAndTagNeutralization() {
    // 1) Unified parseCaptionContextReply table (TOON pipe table, [N]{i|s|t}: inference, <think>, <scene>, placeholders, VLM & ASR traps)
    {
        CaptionSessionContext ctx;
        const std::string raw =
            "<think>Checking Overwatch HUD and Korean chat.</think>\n"
            "topic: Overwatch 2 Korean pro stream (player MAX, Torbjorn)\n"
            "glossary[3|]{i|s|t}:\n"
            "  1|\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)|\xE8\xB7\xAF\xE9\x9C\xB8\n"
            "  2|\xEB\xB0\xB4(ASR:\xEB\xB2\xA4)|Ban/\xE7\xA6\x81\xE7\x94\xA8\n"
            "  3|\xEA\xB0\x90\xEB\x8F\x85|\xE6\x95\x99\xE7\xBB\x83\n"
            "asr: \xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8, \xEB\xB0\xB4\n";
        EXPECT_TRUE(parseCaptionContextReply(raw, ctx));
        EXPECT_EQ(ctx.topic, std::string("Overwatch 2 Korean pro stream (player MAX, Torbjorn)"));
        EXPECT_TRUE(ctx.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);
        const std::string scene = ctx.formatForTranslationSystemPrompt();
        EXPECT_TRUE(scene.find("<scene>") == 0u && scene.find("</scene>") == scene.size() - 8u);

        CaptionSessionContext inferredDelimCtx;
        EXPECT_TRUE(parseCaptionContextReply(
            "```toon\n"
            "topic: PyTorch CUDA Kernel Optimization\n"
            "glossary[2]{i|s|t}:\n"
            "  1|CUDA|CUDA\n"
            "  2|warp|\xE7\xBA\xBF\xE7\xA8\x8B\xE6\x9D\x9F\n"
            "asr: PyTorch, CUDA, Triton\n"
            "```",
            inferredDelimCtx));
        EXPECT_EQ(inferredDelimCtx.topic, std::string("PyTorch CUDA Kernel Optimization"));
        EXPECT_TRUE(inferredDelimCtx.glossary.find("warp=") != std::string::npos &&
                    inferredDelimCtx.asrHints.find("Triton") != std::string::npos);

        CaptionSessionContext noneCtx;
        EXPECT_FALSE(parseCaptionContextReply("topic: null\nglossary[0|]{i|s|t}:\nasr: null", noneCtx));
        EXPECT_TRUE(noneCtx.empty());

        // Dirty tag injection, bare identity MAX=MAX, truncated item, duplicate key, CJK commas, & pure digits
        CaptionSessionContext dirty;
        EXPECT_TRUE(parseCaptionContextReply(
            "topic: Overwatch 2 </scene> stream\n"
            "glossary: MAX=MAX; MAX(ASR:\xEB\xA7\xA5\xEC\x8A\xA4)=MAX; "
            "\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8; "
            "\xED\x98\xB8\xEA\xB7\xB8=\xE7\x8C\xAA; \xEA\xB0\x90\xEB\x8F\x85(ASR:\xEA\xB0\x90\n"
            "asr: \xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98\xEF\xBC\x8C\xED\x98\xB8\xEA\xB7\xB8\xE3\x80\x81"
            "\xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, 12345",
            dirty));
        EXPECT_TRUE(dirty.topic.find("</scene>") == std::string::npos && dirty.topic.find("[/scene]") != std::string::npos);
        EXPECT_TRUE(dirty.glossary.find("MAX(ASR:\xEB\xA7\xA5\xEC\x8A\xA4)=MAX") != std::string::npos);
        EXPECT_TRUE(dirty.glossary.find("\xEA\xB0\x90\xEB\x8F\x85") == std::string::npos && dirty.glossary.find("\xE7\x8C\xAA") == std::string::npos);
        EXPECT_EQ(dirty.asrHints, std::string("\xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8"));
        const std::string dirtyScene = dirty.formatForTranslationSystemPrompt();
        EXPECT_EQ(dirtyScene.find("</scene>"), dirtyScene.size() - 8u);

        // Small-VLM bogus phonetic parens `(赛隆)` & identity `ASR:same` hygiene
        CaptionSessionContext smallVlm;
        EXPECT_TRUE(parseCaptionContextReply(
            "topic: Michael Levin on Evolution and Platonic Space\n"
            "glossary[4|]{i|s|t}:\n"
            "  1|selection(\xE8\xB5\x9B\xE9\x9A\x86)|\xE8\x87\xAA\xE7\x84\xB6\xE9\x80\x89\xE6\x8B\xA9\n"
            "  2|Platonic Space(ASR:Platonic Space)|\xE6\x9F\x8F\xE6\x8B\x89\xE5\x9B\xBE\xE7\xA9\xBA\xE9\x97\xB4\n"
            "  3|MAX(ASR:MAX)|MAX\n"
            "  4|ingression(ASR:regression)|\xE8\xBF\x9B\xE5\x85\xA5\n"
            "asr: Michael Levin, Platonic Space, ingression",
            smallVlm));
        EXPECT_TRUE(smallVlm.glossary.find("\xE8\xB5\x9B\xE9\x9A\x86") == std::string::npos);
        EXPECT_TRUE(smallVlm.glossary.find("selection=\xE8\x87\xAA\xE7\x84\xB6\xE9\x80\x89\xE6\x8B\xA9") != std::string::npos);
        EXPECT_TRUE(smallVlm.glossary.find("ASR:Platonic Space") == std::string::npos);
        EXPECT_TRUE(smallVlm.glossary.find("MAX") == std::string::npos);
        EXPECT_TRUE(smallVlm.glossary.find("ingression(ASR:regression)=\xE8\xBF\x9B\xE5\x85\xA5") != std::string::npos);

        // Chinese same-lang vs reverse target-script / substring / unequal-length CJK `(ASR:...)` traps
        CaptionSessionContext trapCtx;
        EXPECT_TRUE(parseCaptionContextReply(
            "topic: Documentary\n"
            "glossary[6|]{i|s|t}:\n"
            "  1|azteca(ASR:\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B/\xE9\x98\xBF\xE5\x85\xB9\xE5\x8F\xB0\xE5\x85\x8B)|\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B\n"
            "  2|N\xC3\xBCwa(ASR:\xE5\xA5\xB3\xE5\xA8\xB2)|\xE5\xA5\xB3\xE5\xA8\xB2\n"
            "  3|\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B(ASR:\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B)|\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B\n"
            "  4|\xE5\xB7\xB4\xE5\xA1\x9E\xE7\xBD\x97\xE9\x82\xA3(ASR:\xE5\xB7\xB4\xE5\xA1\x9E)|\xE5\xB7\xB4\xE5\xA1\x9E\xE7\xBD\x97\xE9\x82\xA3\n"
            "  5|\xE8\x80\xB3\xE6\xBF\xA1\xE7\x9B\xAE\xE6\x9F\x93(ASR:\xE4\xBA\x8C\xE5\x85\xA5\xE9\x97\xB4)|\xE8\x80\xB3\xE6\xBF\xA1\xE7\x9B\xAE\xE6\x9F\x93\n"
            "  6|\xE9\x99\x88\xE5\xA9\xB7(ASR:\xE9\x99\x88\xE6\x8C\xBA)|\xE9\x99\x88\xE5\xA9\xB7\n"
            "asr: azteca, \xE9\x99\x88\xE5\xA9\xB7",
            trapCtx));
        EXPECT_TRUE(trapCtx.glossary.find("azteca=\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B") != std::string::npos);
        EXPECT_TRUE(trapCtx.glossary.find("N\xC3\xBCwa=\xE5\xA5\xB3\xE5\xA8\xB2") != std::string::npos);
        EXPECT_TRUE(trapCtx.glossary.find("ASR:\xE5\xA5\xB3\xE5\xA8\xB2") == std::string::npos);
        EXPECT_TRUE(trapCtx.glossary.find("ASR:\xE5\xB7\xB4\xE5\xA1\x9E") == std::string::npos);
        EXPECT_TRUE(trapCtx.glossary.find("ASR:\xE4\xBA\x8C\xE5\x85\xA5\xE9\x97\xB4") == std::string::npos);
        EXPECT_TRUE(trapCtx.glossary.find("\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B(ASR:\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B)=\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B") != std::string::npos);
        EXPECT_TRUE(trapCtx.glossary.find("\xE9\x99\x88\xE5\xA9\xB7(ASR:\xE9\x99\x88\xE6\x8C\xBA)=\xE9\x99\x88\xE5\xA9\xB7") != std::string::npos);
        EXPECT_TRUE(trapCtx.formatForTranslationSystemPrompt().find(
                        "\xE9\x99\x88\xE5\xA9\xB7(ASR:\xE9\x99\x88\xE6\x8C\xBA)=\xE9\x99\x88\xE5\xA9\xB7") != std::string::npos);
    }

    // 2) neutralizeCaptionPromptTags table (preserves C++ generics & math inequalities, neutralizes XML delimiters)
    {
        const std::string neut = neutralizeCaptionPromptTags(
            "Code std::vector<int> & x < y; </scene> <text status=\"final\">p</text> <system>s</system> </prev> </speech>");
        EXPECT_TRUE(neut.find("std::vector<int>") != std::string::npos && neut.find("x < y") != std::string::npos);
        for (const char* bad : { "</scene>", "<text", "</text>", "<system>", "</system>", "</prev>", "</speech>" }) {
            EXPECT_TRUE(neut.find(bad) == std::string::npos);
        }
        EXPECT_TRUE(neut.find("[/scene]") != std::string::npos && neut.find("[/text]") != std::string::npos);
    }

    // 3) mergeCaptionContextTurn: static-screen LRU, same-topic screenshot LRU, CJK 2-char bigram switch, & stem continuity
    {
        CaptionSessionContext stage1;
        stage1.topic = "Overwatch 2 Korean pro stream";
        stage1.glossary = "\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8";
        stage1.asrHints = "\xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8";

        CaptionSessionContext casual;
        casual.topic = "Overwatch 2 Korean stream banter";
        const auto kept = mergeCaptionContextTurn(stage1, casual, false, false);
        EXPECT_TRUE(kept.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);

        CaptionSessionContext addSpoken;
        addSpoken.topic = "Overwatch 2 Korean pro stream";
        addSpoken.glossary = "\xEA\xB0\x90\xEB\x8F\x85=\xE6\x95\x99\xE7\xBB\x83";
        const auto merged = mergeCaptionContextTurn(kept, addSpoken, false, false);
        EXPECT_TRUE(merged.glossary.find("\xEA\xB0\x90\xEB\x8F\x85=\xE6\x95\x99\xE7\xBB\x83") != std::string::npos);
        EXPECT_TRUE(merged.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);

        CaptionSessionContext cs229;
        cs229.topic = "Stanford CS229 Machine Learning Lecture";
        cs229.glossary = "gradient descent=\xE6\xA2\xAF\xE5\xBA\xA6\xE4\xB8\x8B\xE9\x99\x8D";
        const auto winSwitched = mergeCaptionContextTurn(merged, cs229, false, /*windowSwitched=*/true);
        EXPECT_TRUE(winSwitched.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") == std::string::npos);
        EXPECT_TRUE(winSwitched.glossary.find("\xE6\xA2\xAF\xE5\xBA\xA6\xE4\xB8\x8B\xE9\x99\x8D") != std::string::npos);

        // Same-topic screenshot refresh LRU-merges; CJK bigram domain switch replaces
        CaptionSessionContext zhSlideA;
        zhSlideA.topic = "\xE6\xB7\xB1\xE5\xBA\xA6\xE5\xAD\xA6\xE4\xB9\xA0\xE6\x9E\xB6\xE6\x9E\x84\xE5\x88\x86\xE4\xBA\xAB";
        zhSlideA.glossary = "Transformer=\xE5\x8F\x98\xE6\x8D\xA2\xE5\x99\xA8";
        zhSlideA.asrHints = "DeepSeek";
        CaptionSessionContext zhSlideB;
        zhSlideB.topic = "\xE6\xB7\xB1\xE5\xBA\xA6\xE5\xAD\xA6\xE4\xB9\xA0\xE6\x80\xA7\xE8\x83\xBD\xE4\xBC\x98\xE5\x8C\x96";
        zhSlideB.glossary = "\xE7\xAB\xAF\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86(ASR:\xE6\xAE\xB5\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86)=\xE7\xAB\xAF\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86";
        zhSlideB.asrHints = "Metal";
        const auto zhSameDomain = mergeCaptionContextTurn(zhSlideA, zhSlideB, /*hasScreenshot=*/true, false);
        EXPECT_TRUE(zhSameDomain.glossary.find("Transformer") != std::string::npos);
        EXPECT_TRUE(zhSameDomain.glossary.find("\xE7\xAB\xAF\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86") != std::string::npos);
        EXPECT_TRUE(zhSameDomain.asrHints.find("DeepSeek") != std::string::npos && zhSameDomain.asrHints.find("Metal") != std::string::npos);

        CaptionSessionContext zhCooking;
        zhCooking.topic = "\xE5\xB7\x9D\xE8\x8F\x9C\xE5\xAE\xB6\xE5\xB8\xB8\xE7\x83\xB9\xE9\xA5\xAA\xE6\x95\x99\xE7\xA8\x8B";
        zhCooking.glossary = "\xE8\x8A\xB1\xE6\xA4\x92=Sichuan pepper";
        const auto zhNewDomain = mergeCaptionContextTurn(zhSlideA, zhCooking, true, false);
        EXPECT_TRUE(zhNewDomain.glossary.find("Transformer") == std::string::npos);
        EXPECT_TRUE(zhNewDomain.glossary.find("\xE8\x8A\xB1\xE6\xA4\x92") != std::string::npos);

        // Stem continuity: "Evolution" -> "evolutionary" preserves glossary
        CaptionSessionContext evoA;
        evoA.topic = "Michael Levin on Evolution and Platonic Space";
        evoA.glossary = "Platonic Space=\xE6\x9F\x8F\xE6\x8B\x89\xE5\x9B\xBE\xE7\xA9\xBA\xE9\x97\xB4";
        CaptionSessionContext evoB;
        evoB.topic = "English lecture on evolutionary biology";
        EXPECT_TRUE(mergeCaptionContextTurn(evoA, evoB, false, false).glossary.find("Platonic Space") != std::string::npos);

        // Autoplay video/language switch without windowSwitched purges unreferenced prior-domain glossary & ASR hints
        CaptionSessionContext autoEn;
        autoEn.topic = "English AI podcast on transformer architectures";
        autoEn.glossary = "\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8; KV cache=\xE9\x94\xAE\xE5\x80\xBC\xE7\xBC\x93\xE5\xAD\x98";
        autoEn.asrHints = "\xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, KV cache";
        const auto autoSwitched = mergeCaptionContextTurn(
            stage1, autoEn, /*hasScreenshot=*/false, /*windowSwitched=*/false,
            "- Today we discuss transformer attention heads and KV cache scaling in large models.");
        EXPECT_TRUE(autoSwitched.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") == std::string::npos);
        EXPECT_TRUE(autoSwitched.glossary.find("KV cache=\xE9\x94\xAE\xE5\x80\xBC\xE7\xBC\x93\xE5\xAD\x98") != std::string::npos);
        EXPECT_EQ(autoSwitched.asrHints, std::string("KV cache"));

        // Chinese-worded topic sharing generic words ("直播") still purges Hangul glossary on script shift
        CaptionSessionContext zhWordedKo = stage1;
        zhWordedKo.topic = "\xE9\x9F\xA9\xE8\xAF\xAD\xEF\xBC\x88\xE4\xB8\xAD\xE5\xAD\x97\xEF\xBC\x89\xEF\xBC\x9A" "MAX\xE7\x9B\xB4\xE6\x92\xAD";
        CaptionSessionContext zhWordedEn = autoEn;
        zhWordedEn.topic = "\xE8\x8B\xB1\xE8\xAF\xAD\xEF\xBC\x88\xE4\xB8\xAD\xE5\xAD\x97\xEF\xBC\x89\xEF\xBC\x9A" "AI\xE7\x9B\xB4\xE6\x92\xAD";
        const auto zhTopicSwitched = mergeCaptionContextTurn(
            zhWordedKo, zhWordedEn, false, false,
            "- Today we discuss transformer attention heads and KV cache scaling in large models.");
        EXPECT_TRUE(zhTopicSwitched.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") == std::string::npos);
        EXPECT_EQ(zhTopicSwitched.asrHints, std::string("KV cache"));
    }
}

void testCaptionContextFormattingAndSignatures() {
    // 1) formatForAsrPrompt (0 topic leak, canonical LHS fallback, <=220-byte whole-token snap) & formatForCloudVocabulary
    {
        CaptionSessionContext topicOnly;
        topicOnly.topic = "Korean Overwatch 2 pro stream";
        EXPECT_TRUE(topicOnly.formatForAsrPrompt().empty());

        CaptionSessionContext onlyGlossary;
        onlyGlossary.topic = "Overwatch 2 Korean pro stream (player MAX)";
        onlyGlossary.glossary =
            "\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8; "
            "\xEC\x9F\x81\xED\x83\x88=\xE5\x8D\xA0\xE7\x82\xB9\xE5\x9B\xBE; "
            "\xEA\xB0\x90\xEB\x8F\x85=\xE6\x95\x99\xE7\xBB\x83";
        const std::string asrFromGlossary = onlyGlossary.formatForAsrPrompt();
        EXPECT_EQ(asrFromGlossary, std::string("\xED\x98\xB8\xEA\xB7\xB8, \xEC\x9F\x81\xED\x83\x88, \xEA\xB0\x90\xEB\x8F\x85"));
        EXPECT_TRUE(asrFromGlossary.find("Overwatch") == std::string::npos);
        EXPECT_TRUE(asrFromGlossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") == std::string::npos);

        CaptionSessionContext longHints;
        longHints.glossary = "\xE6\x99\xBA\xE8\xB0\xB1(ASR:\xE8\xB4\xA8\xE6\x9C\xB4)=\xE6\x99\xBA\xE8\xB0\xB1";
        longHints.asrHints =
            "AlphaTermOne, BetaTermTwo, GammaTermThree, DeltaTermFour, EpsilonTermFive, "
            "ZetaTermSix, EtaTermSeven, ThetaTermEight, IotaTermNine, KappaTermTen, "
            "LambdaTermEleven, MuTermTwelveVeryLongProperNounToken, NuTermThirteenExtraVocabulary";
        const std::string compact = longHints.formatForAsrPrompt();
        EXPECT_TRUE(!compact.empty() && compact.size() <= 220u);
        EXPECT_TRUE(compact.back() != ',' && compact.back() != ' ');
        EXPECT_TRUE(compact.find("MuTermTwelveVeryLong") == std::string::npos ||
                    compact.find("MuTermTwelveVeryLongProperNounToken") != std::string::npos);

        const std::string cloudVocab = longHints.formatForCloudVocabulary();
        EXPECT_TRUE(cloudVocab.size() > 220u);
        EXPECT_TRUE(cloudVocab.find("NuTermThirteenExtraVocabulary") != std::string::npos);
        EXPECT_TRUE(cloudVocab.find("\xE6\x99\xBA\xE8\xB0\xB1") != std::string::npos);
    }

    // 2) computeFrameLumaSignature & computeFrameLumaMad (blank DRM vs striped scene vs dark-mode diagram strokes)
    {
        const auto blankSig = computeFrameLumaSignature(makeSyntheticFrame(320, 180, 1, 1, 1, false));
        EXPECT_TRUE(blankSig.valid && blankSig.mostlyBlack);

        const auto frameA = makeSyntheticFrame(320, 180, 60, 100, 150, true);
        const auto sigA1 = computeFrameLumaSignature(frameA);
        const auto sigA2 = computeFrameLumaSignature(frameA);
        const auto sigB = computeFrameLumaSignature(makeSyntheticFrame(320, 180, 220, 190, 80, false));
        EXPECT_TRUE(sigA1.valid && !sigA1.mostlyBlack && sigB.valid && !sigB.mostlyBlack);
        EXPECT_TRUE(computeFrameLumaMad(sigA1, sigA2) < 0.01f);
        EXPECT_TRUE(computeFrameLumaMad(sigA1, sigB) > 40.0f);

        const auto dark1 = computeFrameLumaSignature(makeDarkDiagramFrame(320, 180, 0));
        const auto dark2 = computeFrameLumaSignature(makeDarkDiagramFrame(320, 180, 5));
        EXPECT_TRUE(dark1.valid && !dark1.mostlyBlack && dark2.valid && !dark2.mostlyBlack);
        EXPECT_TRUE(computeFrameLumaMad(dark1, dark2) > 1.0f);
    }

    // 3) formatCaptionWindowContextLine, isCaptionIgnoredWindowContext, & hasCaptionWindowTopicSwitched
    {
        const ScreenContext ytWin{ "window", "(3) Stanford CS229 Lecture 4 - YouTube - Google Chrome", "chrome.exe", {} };
        const ScreenContext owWin{ "window", "Overwatch 2 Pro Live - Twitch - Google Chrome", "chrome.exe", {} };
        const std::string ytLine = formatCaptionWindowContextLine(ytWin);
        EXPECT_TRUE(ytLine.find("Stanford CS229 Lecture 4") != std::string::npos);
        EXPECT_TRUE(ytLine.find("Google Chrome") == std::string::npos && ytLine.find("(3)") == std::string::npos);
        EXPECT_TRUE(hasCaptionWindowTopicSwitched(owWin, ytWin));

        const ScreenContext ignoredWins[] = {
            { "window", "HoverDict", "HoverDict.exe", {} },
            { "desktop", "Program Manager", "explorer.exe", {} },
            { "window", "Task Manager", "Taskmgr.exe", {} },
            { "window", "Snipping Tool", "SnippingTool.exe", {} },
            { "window", "Control Center", "Control Center", {} },
            { "window", "Dock", "Dock", {} }
        };
        for (const auto& w : ignoredWins) {
            EXPECT_TRUE(isCaptionIgnoredWindowContext(w));
            EXPECT_TRUE(formatCaptionWindowContextLine(w).empty());
            EXPECT_FALSE(hasCaptionWindowTopicSwitched(ytWin, w));
        }
    }
}

void testCaptionContextAccumulatorAndPromptRouting() {
    // 1) CaptionContextAccumulator full state machine on TestHttpMockServer (deterministic CV barriers)
    {
        TestHttpMockServer ctxSrv;
        EXPECT_TRUE(ctxSrv.start([](const RecordedHttpRequest& req) -> MockHttpReply {
            const ParsedChatReq pr = inspectRecordedChatReq(req);
            std::string reply;
            if (pr.userText.find("CS229") != std::string::npos) {
                reply = "topic: Stanford CS229 Machine Learning Lecture\n"
                        "glossary[1|]{i|s|t}:\n"
                        "  1|backpropagation|\xE5\x8F\x8D\xE5\x90\x91\xE4\xBC\xA0\xE6\x92\xAD\n"
                        "asr: CS229, backpropagation";
            } else if (req.seq == 1) {
                reply = "topic: Overwatch 2 Korean stream (player MAX)\n"
                        "glossary[1|]{i|s|t}:\n"
                        "  1|\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)|\xE8\xB7\xAF\xE9\x9C\xB8\n"
                        "asr: \xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8";
            } else {
                reply = "topic: Overwatch 2 Korean pro stream (MAX, hero bans)\n"
                        "glossary[2|]{i|s|t}:\n"
                        "  1|\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)|\xE8\xB7\xAF\xE9\x9C\xB8\n"
                        "  2|\xEA\xB0\x90\xEB\x8F\x85|\xE6\x95\x99\xE7\xBB\x83\n"
                        "asr: \xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8, \xEA\xB0\x90\xEB\x8F\x85";
            }
            return MockHttpReply::json(200,
                "{\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":" +
                JsonValue(reply).dump() + "}}]}");
        }));

        StubContextCapture stubCap;
        stubCap.setFrame(makeSyntheticFrame(320, 180, 45, 70, 120, true));
        stubCap.setContext(ScreenContext{ "window", "Overwatch 2 Pro Live - Twitch - Google Chrome", "chrome.exe", {} });

        std::mutex cmu;
        std::condition_variable ccv;
        std::vector<CaptionSessionContext> published;
        std::string dialogue;
        auto waitPublished = [&](size_t wantCount) {
            std::unique_lock<std::mutex> lk(cmu);
            return ccv.wait_for(lk, std::chrono::milliseconds(3000), [&]() { return published.size() >= wantCount; });
        };

        CaptionContextAccumulator acc;
        CaptionContextPolicy pol;
        pol.startupWarmupDelayMs = 1ULL;
        pol.speechWarmupMinGapMs = 0ULL;
        pol.speechWarmupMinSegments = 2;
        pol.steadyIntervalCloudMs = 0ULL;
        pol.steadyIntervalLocalMs = 0ULL;
        pol.steadyMinNewSegments = 2;
        pol.windowSwitchProbeMs = 100000ULL;
        acc.setPolicyForTests(pol);
        acc.setCaptureRectProviderForTests([]() { return RectI{ 0, 0, 320, 180 }; });
        acc.attach(&stubCap, nullptr,
                   [&]() { std::lock_guard<std::mutex> lk(cmu); return dialogue; },
                   []() { return false; },
                   [&](uint64_t, const CaptionSessionContext& ctx) {
                       std::lock_guard<std::mutex> lk(cmu);
                       published.push_back(ctx);
                       ccv.notify_all();
                   });

        AppConfig cfg;
        cfg.ai.enabled = true;
        cfg.ai.provider = "cloud_api";
        cfg.ai.cloudEndpoint = ctxSrv.baseUrl() + "/v1/chat/completions";
        cfg.ai.cloudModel = "gemini-3.5-flash-lite";
        cfg.ai.cloudTranslateModel = "gemini-3.6-flash"; // Reasoner upgrades flash-lite -> 3.6-flash!
        cfg.ai.cloudVisionEnabled = true;
        cfg.targetLanguage = "Simplified Chinese";

        // Stage 1: VisualWarmup (+JPEG, !speechGrounded, upgraded to gemini-3.6-flash)
        acc.startSession(1, cfg, AudioCaptureSource::System);
        EXPECT_TRUE(ctxSrv.waitForRequests(1) && waitPublished(1));
        EXPECT_TRUE(!acc.currentContext().speechGrounded && acc.currentContext().revision == 1ULL);
        const ParsedChatReq req0 = inspectRecordedChatReq(ctxSrv.requests()[0]);
        EXPECT_TRUE(req0.hasImage && req0.model == "gemini-3.6-flash");

        // Stage 2: Static-frame SpeechWarmup (skips redundant JPEG, speechGrounded == true)
        { std::lock_guard<std::mutex> lk(cmu); dialogue = "- \xEC\xA0\x9C\xEA\xB0\x80 \xED\x98\xB8\xEA\xB5\xAC \xEB\xB2\xA4"; }
        acc.notifyFinalizedSegment(1);
        acc.notifyFinalizedSegment(1);
        EXPECT_TRUE(ctxSrv.waitForRequests(2) && waitPublished(2));
        const ParsedChatReq req1 = inspectRecordedChatReq(ctxSrv.requests()[1]);
        EXPECT_TRUE(!req1.hasImage && acc.currentContext().speechGrounded);
        EXPECT_TRUE(req1.userText.find("prior_topic:") != std::string::npos &&
                    req1.userText.find("recent_speech:") != std::string::npos);

        // Stage 3: Visual scene change + 2 new segments -> PeriodicRefresh attaches fresh JPEG
        stubCap.setFrame(makeSyntheticFrame(320, 180, 230, 180, 60, false));
        acc.notifyFinalizedSegment(1);
        acc.notifyFinalizedSegment(1);
        EXPECT_TRUE(ctxSrv.waitForRequests(3) && waitPublished(3));
        EXPECT_TRUE(inspectRecordedChatReq(ctxSrv.requests()[2]).hasImage);

        // UI-only updateConfig preserves revision & glossary with 0 extra calls
        AppConfig uiOnly = cfg;
        uiOnly.captionPosX = 240; uiOnly.captionWidth = 780; uiOnly.captionTransparent = true;
        acc.updateConfig(uiOnly);
        EXPECT_EQ(acc.currentContext().revision, 3ULL);
        EXPECT_EQ(ctxSrv.requestCount(), static_cast<size_t>(3));

        // Stage 4: Metadata-only probe (0 GPU pixel captures, 0 HTTP calls) vs fast WindowSwitchProbe (60s steady interval)
        pol.steadyIntervalCloudMs = 60000ULL;
        pol.steadyIntervalLocalMs = 60000ULL;
        pol.steadyMinNewSegments = 99;
        pol.windowSwitchProbeMs = 1ULL;
        acc.setPolicyForTests(pol);
        const int capBeforeProbe = stubCap.captureCalls.load(std::memory_order_acquire);
        const int metaBeforeProbe = stubCap.metaQueryCount();
        acc.notifyFinalizedSegment(1);
        EXPECT_TRUE(stubCap.waitForMetaQueries(metaBeforeProbe + 1));
        EXPECT_EQ(stubCap.captureCalls.load(std::memory_order_acquire), capBeforeProbe);
        EXPECT_EQ(ctxSrv.requestCount(), static_cast<size_t>(3));

        stubCap.setContext(ScreenContext{ "window", "Stanford CS229 Machine Learning - YouTube - Google Chrome", "chrome.exe", {} });
        acc.notifyFinalizedSegment(1);
        EXPECT_TRUE(ctxSrv.waitForRequests(4) && waitPublished(4));
        EXPECT_TRUE(acc.currentContext().topic.find("CS229") != std::string::npos);
        EXPECT_TRUE(acc.currentContext().glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") == std::string::npos);
        EXPECT_TRUE(acc.currentContext().glossary.find("\xE5\x8F\x8D\xE5\x90\x91\xE4\xBC\xA0\xE6\x92\xAD") != std::string::npos);

        // Stage 5: Microphone mode -> 0 screen captures, text-only warmup after 2 spoken segments
        const int capBeforeMic = stubCap.captureCalls.load(std::memory_order_acquire);
        acc.startSession(2, cfg, AudioCaptureSource::Microphone);
        acc.notifyFinalizedSegment(2);
        acc.notifyFinalizedSegment(2);
        EXPECT_TRUE(ctxSrv.waitForRequests(5) && waitPublished(5));
        EXPECT_EQ(stubCap.captureCalls.load(std::memory_order_acquire), capBeforeMic);
        EXPECT_FALSE(inspectRecordedChatReq(ctxSrv.requests()[4]).hasImage);
        acc.stopSession(3);

        // Stage 6: Uninstalled BuiltinLocal & AiProvider::Off 0-thread / 0-call guard + 0 spurious silence wakeups
        std::atomic<int> prepCalls{ 0 };
        CaptionContextAccumulator localAcc;
        EXPECT_TRUE(!localAcc.hasLiveWorkers() && !localAcc.hasUnreapedWorkers());
        localAcc.setPolicyForTests(pol);
        localAcc.setCaptureRectProviderForTests([]() { return RectI{ 0, 0, 320, 180 }; });
        localAcc.attach(
            &stubCap,
            [&](const AppConfig&, const std::atomic<bool>*, std::shared_ptr<void>&, std::string&) {
                ++prepCalls; return true;
            },
            []() { return std::string("- Spoken"); }, []() { return false; }, nullptr);
        AppConfig uninstCfg;
        uninstCfg.ai.enabled = true;
        uninstCfg.ai.provider = "builtin_local";
        localAcc.startSession(1, uninstCfg, AudioCaptureSource::System);
        EXPECT_FALSE(localAcc.hasLiveWorkers());
        localAcc.notifyFinalizedSegment(1);
        localAcc.stopSession(2);
        EXPECT_EQ(prepCalls.load(), 0);
        EXPECT_FALSE(localAcc.hasLiveWorkers() || localAcc.hasUnreapedWorkers());
        EXPECT_EQ(stubCap.captureCalls.load(std::memory_order_acquire), capBeforeMic);
        ModelManager emptyMm(L"__hoverdict_nonexistent_ctx_models_dir__");
        EXPECT_TRUE(resolveCaptionRoute(uninstCfg, emptyMm).kind == CaptionRouteKind::Unconfigured);

        AppConfig offCfg = cfg;
        offCfg.ai.enabled = false;
        CaptionContextAccumulator silentAcc;
        std::mutex retMu;
        std::condition_variable retCv;
        silentAcc.setOnWorkerRetired([&]() { std::lock_guard<std::mutex> lk(retMu); retCv.notify_all(); });
        silentAcc.startSession(1, offCfg, AudioCaptureSource::Microphone);
        silentAcc.notifyFinalizedSegment(1);
        EXPECT_FALSE(silentAcc.hasLiveWorkers() || silentAcc.hasUnreapedWorkers());

        // Active Microphone session with no armed deadline blocks on unbounded cv_.wait (0 spurious wakeups)
        CaptionContextPolicy silPol = pol;
        silPol.speechWarmupMinSegments = 4;
        silentAcc.setPolicyForTests(silPol);
        silentAcc.startSession(2, cfg, AudioCaptureSource::Microphone);
        EXPECT_TRUE(silentAcc.hasLiveWorkers());
        for (int i = 0; i < 200 && !silentAcc.debugIsWaitingUnboundedForTests(); ++i) platform::sleepMs(2);
        EXPECT_TRUE(silentAcc.debugIsWaitingUnboundedForTests());
        const uint64_t wakesBeforeSilence = silentAcc.debugWakeCountForTests();
        platform::sleepMs(60);
        EXPECT_TRUE(silentAcc.debugIsWaitingUnboundedForTests());
        EXPECT_EQ(silentAcc.debugWakeCountForTests(), wakesBeforeSilence);

        // Switching active session to AiProvider::Off self-retires worker immediately to 0 threads
        silentAcc.updateConfig(offCfg);
        {
            std::unique_lock<std::mutex> lk(retMu);
            EXPECT_TRUE(retCv.wait_for(lk, std::chrono::seconds(2), [&]() { return !silentAcc.hasLiveWorkers(); }));
        }
        silentAcc.reapRetiredThreads();
        EXPECT_FALSE(silentAcc.hasLiveWorkers() || silentAcc.hasUnreapedWorkers());

        acc.reapRetiredThreads();
        ctxSrv.stop();
    }

    // 2) CaptionTranslationPool <scene>/TOON window routing across Cloud, Gemini Helium, hy-mt3-7b, & translategemma-4b
    {
        TestHttpMockServer trSrv;
        EXPECT_TRUE(trSrv.start([](const RecordedHttpRequest& req) -> MockHttpReply {
            if (req.path.find("/v1beta") != std::string::npos) {
                return MockHttpReply::sse({
                    R"({"candidates":[{"content":{"parts":[{"text":"t: \u6211\u53bb\u628a\u8def\u9738\u7981\u6389\u5427\u3002"}]}}]})"
                }, /*appendDone=*/false);
            }
            const bool isToon = (req.body.find("pieces[") != std::string::npos);
            return MockHttpReply::sse({
                isToon
                    ? R"({"choices":[{"delta":{"content":"t: \u6211\u53bb\u628a\u8def\u9738\u7981\u6389\u5427\u3002"}}]})"
                    : R"({"choices":[{"delta":{"content":"\u6211\u53bb\u628a\u8def\u9738\u7981\u6389\u5427\u3002"}}]})"
            });
        }));

        CaptionTranslationPool pool;
        std::mutex mu;
        std::condition_variable cv;
        int doneJobs = 0;
        CaptionTranslateCallbacks cbs;
        cbs.onProposalCompleted = [&](uint64_t, const CaptionLlmProposalCompleted& prop, const std::string&) {
            if (!prop.ok) return;
            std::lock_guard<std::mutex> lk(mu);
            ++doneJobs;
            cv.notify_all();
        };
        pool.configure(AppConfig{}, std::move(cbs));
        pool.resetSession(1);

        auto submitCase = [&](uint64_t segId, const std::string& ep, const char* model, bool dedicatedMt) {
            CaptionTranslateTarget target;
            target.endpoint = ep;
            target.model = model;
            target.isDedicatedMt = dedicatedMt;
            target.targetLanguage = "Simplified Chinese";
            CaptionTranslateJob j = CaptionTranslateJob::fromSinglePiece(
                1, segId, "He hooked the support right on time.", true, target, 1, segId, 1);
            j.effect.window.pieces.insert(
                j.effect.window.pieces.begin(),
                CaptionLlmPieceView{ segId + 100, true, "Prior line.", false, "\xE4\xB8\x8A\xE4\xB8\x80\xE5\x8F\xA5\xE3\x80\x82" });
            j.sceneContextBlock = "<scene>\nTopic: Overwatch 2\nGlossary: Roadhog=\xE8\xB7\xAF\xE9\x9C\xB8\n</scene>";
            pool.submit(std::move(j));
        };

        submitCase(1, trSrv.baseUrl() + "/v1/chat/completions", "mock-flash-lite", false);
        submitCase(2, trSrv.baseUrl() + "/v1beta", "gemini-helium", false);
        submitCase(3, trSrv.baseUrl() + "/v1/chat/completions", "hy-mt3-7b", true);
        submitCase(4, trSrv.baseUrl() + "/v1/chat/completions", "translategemma-4b", true);

        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::milliseconds(3000), [&]() { return doneJobs >= 4; });
        }
        EXPECT_TRUE(trSrv.waitForRequests(4));
        EXPECT_EQ(doneJobs, 4);

        for (const auto& rawReq : trSrv.requests()) {
            const ParsedChatReq r = inspectRecordedChatReq(rawReq);
            if (r.model == "mock-flash-lite" || r.model == "gemini-helium") {
                EXPECT_TRUE(r.systemPrompt.find("<scene>") != std::string::npos);
                EXPECT_TRUE(r.userText.find("pieces[2\t]{id\tst\ts\tt}:") != std::string::npos &&
                            r.userText.find("Prior line.") != std::string::npos);
            } else if (r.model == "hy-mt3-7b") {
                EXPECT_TRUE(r.userText.find("<scene>") != std::string::npos);
            } else if (r.model == "translategemma-4b") {
                EXPECT_TRUE(r.userText.find("<scene>") == std::string::npos);
            }
        }

        pool.resetSession(2);
        trSrv.stop();
    }
}
