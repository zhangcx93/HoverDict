#include "test_harness.h"

#include "ai/ai_internal.h"
#include "ai/model_manager.h"
#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "caption/realtime_caption_session.h"
#include "capture/screen_capture.h"
#include "common/json_lite.h"
#include "platform/platform.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using CtxTestSock = SOCKET;
constexpr CtxTestSock kCtxInvalidSock = INVALID_SOCKET;
inline void closeCtxTestSock(CtxTestSock s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using CtxTestSock = int;
constexpr CtxTestSock kCtxInvalidSock = -1;
inline void closeCtxTestSock(CtxTestSock s) { close(s); }
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;

namespace {

void ensureCtxWinsockInit() {
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
#endif
}

struct CapturedHttpRequest {
    std::string rawBody;
    std::string model;
    bool hasImageUrl = false;
    std::string systemPrompt;
    std::string userText;
};

class LoopbackContextMockServer {
public:
    using ReplyBuilder = std::function<std::string(size_t callIdx, const CapturedHttpRequest& req)>;

    ~LoopbackContextMockServer() { stop(); }

    bool start(ReplyBuilder replyFn, bool streamSse = false) {
        ensureCtxWinsockInit();
        replyFn_ = std::move(replyFn);
        streamSse_ = streamSse;

        listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock_ == kCtxInvalidSock) return false;
        int opt = 1;
        setsockopt(listenSock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listenSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listenSock_, 16) != 0) {
            closeCtxTestSock(listenSock_);
            listenSock_ = kCtxInvalidSock;
            return false;
        }

        sockaddr_in bound{};
#ifdef _WIN32
        int blen = sizeof(bound);
#else
        socklen_t blen = sizeof(bound);
#endif
        getsockname(listenSock_, reinterpret_cast<sockaddr*>(&bound), &blen);
        port_ = ntohs(bound.sin_port);

        stop_.store(false, std::memory_order_release);
        thread_ = std::thread([this]() { serveLoop(); });
        return true;
    }

    void stop() {
        stop_.store(true, std::memory_order_release);
        if (listenSock_ != kCtxInvalidSock) {
            closeCtxTestSock(listenSock_);
            listenSock_ = kCtxInvalidSock;
        }
        if (thread_.joinable()) thread_.join();
    }

    uint16_t port() const { return port_; }

    std::vector<CapturedHttpRequest> recordedRequests() const {
        std::lock_guard<std::mutex> lk(mu_);
        return requests_;
    }

    size_t requestCount() const {
        std::lock_guard<std::mutex> lk(mu_);
        return requests_.size();
    }

private:
    static bool readHttpRequest(CtxTestSock s, std::string& outBody) {
        outBody.clear();
        std::string raw;
        char buf[4096];
        size_t headerEnd = std::string::npos;
        size_t contentLen = 0;

        while (true) {
            const int n = recv(s, buf, sizeof(buf), 0);
            if (n <= 0) break;
            raw.append(buf, static_cast<size_t>(n));
            if (headerEnd == std::string::npos) {
                headerEnd = raw.find("\r\n\r\n");
                if (headerEnd != std::string::npos) {
                    const std::string hdrLow = toLowerAscii(raw.substr(0, headerEnd));
                    const size_t clPos = hdrLow.find("content-length:");
                    if (clPos != std::string::npos) {
                        size_t vPos = clPos + 15;
                        while (vPos < hdrLow.size() && (hdrLow[vPos] == ' ' || hdrLow[vPos] == '\t')) ++vPos;
                        contentLen = static_cast<size_t>(std::strtoull(hdrLow.c_str() + vPos, nullptr, 10));
                    }
                }
            }
            if (headerEnd != std::string::npos && raw.size() >= headerEnd + 4 + contentLen) {
                outBody = raw.substr(headerEnd + 4, contentLen);
                return true;
            }
        }
        return false;
    }

    void serveLoop() {
        while (!stop_.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listenSock_, &rfds);
            timeval tv{ 0, 30000 };
            const int sel = select(static_cast<int>(listenSock_) + 1, &rfds, nullptr, nullptr, &tv);
            if (sel <= 0) continue;

            CtxTestSock cli = accept(listenSock_, nullptr, nullptr);
            if (cli == kCtxInvalidSock) continue;

            std::string body;
            if (readHttpRequest(cli, body)) {
                CapturedHttpRequest cap;
                cap.rawBody = body;
                JsonValue j;
                if (JsonValue::parse(body, j) && j.isObject() && j.get("messages").isArray()) {
                    cap.model = j.get("model").asString();
                    for (const auto& m : j.get("messages").asArray()) {
                        const std::string role = m.get("role").asString();
                        const auto& c = m.get("content");
                        if (role == "system" && c.isString()) {
                            cap.systemPrompt = c.asString();
                        } else if (role == "user") {
                            if (c.isString()) {
                                cap.userText = c.asString();
                            } else if (c.isArray()) {
                                for (const auto& part : c.asArray()) {
                                    const std::string t = part.get("type").asString();
                                    if (t == "text") cap.userText += part.get("text").asString();
                                    if (t == "image_url") cap.hasImageUrl = true;
                                }
                            }
                        }
                    }
                }

                size_t idx = 0;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    idx = requests_.size();
                    requests_.push_back(cap);
                }

                const std::string replyText = replyFn_ ? replyFn_(idx, cap) : std::string("OK");
                std::string resp;
                if (streamSse_) {
                    JsonValue delta = JsonValue::object();
                    delta["content"] = replyText;
                    JsonValue ch = JsonValue::object();
                    ch["index"] = 0;
                    ch["delta"] = std::move(delta);
                    JsonValue choices = JsonValue::array();
                    choices.push_back(std::move(ch));
                    JsonValue chunk = JsonValue::object();
                    chunk["choices"] = std::move(choices);
                    const std::string sse = "data: " + chunk.dump() + "\n\ndata: [DONE]\n\n";
                    resp = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\nContent-Length: " +
                           std::to_string(sse.size()) + "\r\n\r\n" + sse;
                } else {
                    JsonValue msg = JsonValue::object();
                    msg["role"] = "assistant";
                    msg["content"] = replyText;
                    JsonValue ch = JsonValue::object();
                    ch["index"] = 0;
                    ch["message"] = std::move(msg);
                    JsonValue choices = JsonValue::array();
                    choices.push_back(std::move(ch));
                    JsonValue root = JsonValue::object();
                    root["choices"] = std::move(choices);
                    const std::string payload = root.dump();
                    resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
                           std::to_string(payload.size()) + "\r\n\r\n" + payload;
                }
                send(cli, resp.data(), static_cast<int>(resp.size()), 0);
            }
            closeCtxTestSock(cli);
        }
    }

    CtxTestSock listenSock_ = kCtxInvalidSock;
    uint16_t port_ = 0;
    bool streamSse_ = false;
    std::atomic<bool> stop_{ false };
    ReplyBuilder replyFn_;
    mutable std::mutex mu_;
    std::vector<CapturedHttpRequest> requests_;
    std::thread thread_;
};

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
        metaQueryCalls.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lk(mu_);
        outCtx = nextCtx_;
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

    std::atomic<int> captureCalls{ 0 };
    std::atomic<int> metaQueryCalls{ 0 };

private:
    std::mutex mu_;
    CapturedImage nextFrame_;
    ScreenContext nextCtx_;
};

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
                img.bgra[off + 0] = 255; // B (bright cyan/white stroke on pure #000000 slide)
                img.bgra[off + 1] = 240; // G
                img.bgra[off + 2] = 200; // R
                img.bgra[off + 3] = 255;
            }
        }
    }
    return img;
}

} // namespace

void testCaptionContextWarmupAndVisualAccumulation() {
    // 1) Parser, formatting, byte-cap clamping & placeholder rejection
    {
        CaptionSessionContext ctx;
        const std::string raw =
            "<think>Checking Overwatch HUD and Korean chat.</think>\n"
            "- **TOPIC:** Overwatch 2 Korean pro stream (player MAX, Torbjorn)\n"
            "- **GLOSSARY:** 호그(ASR:호구)=路霸(Roadhog); 밴(ASR:벤)=Ban/禁用; 쟁탈=占点图; 감독=教练\n"
            "- **ASR:** 오버워치, 호그, 로드호그, 밴, 쟁탈, 감독, 맥스\n";
        EXPECT_TRUE(parseCaptionContextReply(raw, ctx));
        EXPECT_EQ(ctx.topic, std::string("Overwatch 2 Korean pro stream (player MAX, Torbjorn)"));
        EXPECT_TRUE(ctx.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos); // 路霸
        EXPECT_TRUE(ctx.asrHints.find("\xED\x98\xB8\xEA\xB7\xB8") != std::string::npos); // 호그

        const std::string scene = ctx.formatForTranslationSystemPrompt();
        EXPECT_TRUE(scene.find("<scene>") != std::string::npos);
        EXPECT_TRUE(scene.find("Topic: Overwatch 2") != std::string::npos);
        EXPECT_TRUE(scene.find("Glossary: ") != std::string::npos);
        EXPECT_TRUE(scene.find("</scene>") != std::string::npos);
        EXPECT_TRUE(!ctx.formatForAsrPrompt().empty());

        CaptionSessionContext noneCtx;
        EXPECT_TRUE(!parseCaptionContextReply("TOPIC: none\nGLOSSARY: N/A\nASR: unknown", noneCtx));
        EXPECT_TRUE(noneCtx.empty());
    }

    // 2) Frame luminance signature & visual change / black-screen gating
    {
        const CapturedImage black = makeSyntheticFrame(320, 180, 2, 2, 2, false);
        const CaptionFrameLumaSig blackSig = computeFrameLumaSignature(black);
        EXPECT_TRUE(blackSig.valid && blackSig.mostlyBlack);

        const CapturedImage frameA = makeSyntheticFrame(320, 180, 60, 100, 150, true);
        const CaptionFrameLumaSig sigA1 = computeFrameLumaSignature(frameA);
        const CaptionFrameLumaSig sigA2 = computeFrameLumaSignature(frameA);
        EXPECT_TRUE(sigA1.valid && !sigA1.mostlyBlack);
        EXPECT_TRUE(computeFrameLumaMad(sigA1, sigA2) < 0.01f);

        const CapturedImage frameB = makeSyntheticFrame(320, 180, 220, 190, 80, false);
        const CaptionFrameLumaSig sigB = computeFrameLumaSignature(frameB);
        EXPECT_TRUE(sigB.valid && !sigB.mostlyBlack);
        EXPECT_TRUE(computeFrameLumaMad(sigA1, sigB) > 40.0f);
    }

    // 3) Realtime protocol prompt injection (OpenAI prompt present; dedicated Gemini Live untouched)
    {
        JsonValue oaiWithHint;
        EXPECT_TRUE(JsonValue::parse(
            buildOpenAiRealtimeSetupJson("gpt-live-transcribe", false, "Overwatch, Roadhog, MAX"), oaiWithHint));
        EXPECT_EQ(oaiWithHint.get("session").get("audio").get("input").get("transcription").get("prompt").asString(),
                  std::string("Overwatch, Roadhog, MAX"));

        JsonValue oaiNoHint;
        EXPECT_TRUE(JsonValue::parse(buildOpenAiRealtimeSetupJson("gpt-live-transcribe", false, ""), oaiNoHint));
        EXPECT_TRUE(!oaiNoHint.get("session").get("audio").get("input").get("transcription").has("prompt"));

        // Dedicated Gemini transcribe MUST NOT emit systemInstruction, and maps ASR hints into official `customVocabulary`
        JsonValue gemDed;
        EXPECT_TRUE(JsonValue::parse(
            buildGeminiLiveSetupJson("gemini-transcribe-live-1", true, false, "", "Overwatch, Ruliad"), gemDed));
        EXPECT_TRUE(!gemDed.get("setup").has("systemInstruction"));
        EXPECT_TRUE(gemDed.get("setup").get("inputAudioTranscription").get("languageCodes").isArray());
        EXPECT_EQ(gemDed.get("setup").get("inputAudioTranscription").get("customVocabulary").asArray().size(),
                  static_cast<size_t>(2));
        EXPECT_EQ(gemDed.get("setup").get("inputAudioTranscription").get("customVocabulary").asArray()[0].asString(),
                  std::string("Overwatch"));

        // Non-dedicated native audio fallback includes domain vocabulary hint in systemInstruction
        JsonValue gemFb;
        EXPECT_TRUE(JsonValue::parse(
            buildGeminiLiveSetupJson("gemini-2.5-flash-native-audio-preview-12-2025", false, true, "", "Overwatch, MAX"), gemFb));
        const std::string sysTxt = gemFb.get("setup").get("systemInstruction").get("parts").asArray()[0].get("text").asString();
        EXPECT_TRUE(sysTxt.find("Overwatch, MAX") != std::string::npos);
    }

    // 4) CaptionReconciler multi-turn bilingual dialogue context & context-reasoner transcript
    {
        CaptionReconciler rec;
        auto a1 = rec.commitRealtimeFinal("Line one Korean.", 1000, true);
        EXPECT_EQ(a1.size(), static_cast<size_t>(1));
        rec.updateSegmentTranslation(a1[0].segId, "Line one ZH.", true, 1100);

        auto a2 = rec.commitRealtimeFinal("Line two Korean.", 2000, true);
        EXPECT_EQ(a2.size(), static_cast<size_t>(1));
        EXPECT_TRUE(a2[0].priorContext.find("Line one Korean. => Line one ZH.") != std::string::npos);
        rec.updateSegmentTranslation(a2[0].segId, "Line two ZH.", true, 2100);

        auto a3 = rec.commitRealtimeFinal("Line three Korean.", 3000, true);
        EXPECT_EQ(a3.size(), static_cast<size_t>(1));
        EXPECT_TRUE(a3[0].priorContext.find("Line one Korean. => Line one ZH.") != std::string::npos);
        EXPECT_TRUE(a3[0].priorContext.find("Line two Korean. => Line two ZH.") != std::string::npos);
        EXPECT_TRUE(a3[0].priorContext.find("Line one") < a3[0].priorContext.find("Line two"));

        const std::string reasonerTx = rec.buildContextReasonerTranscript(10, 1000);
        // Context reasoner receives raw spoken ASR lines only (no `=>` mistranslation anchoring!)
        EXPECT_TRUE(reasonerTx.find("- Line one Korean.") != std::string::npos);
        EXPECT_TRUE(reasonerTx.find("- Line three Korean.") != std::string::npos);
        EXPECT_TRUE(reasonerTx.find("=>") == std::string::npos);

        // Verify Gemini payload upgrades to LOW thinking when `preferLowThinking` is set (background reasoner)
        ai_detail::ChatCallRequest lowThinkReq;
        lowThinkReq.endpoint = "https://generativelanguage.googleapis.com/v1beta";
        lowThinkReq.model = "gemini-3.6-flash";
        lowThinkReq.userText = "Analyze scene";
        lowThinkReq.schema = ai_detail::AiJsonSchemaKind::None;
        lowThinkReq.preferLowThinking = true;
        JsonValue gemLow = ai_detail::buildGeminiNativePayload(
            lowThinkReq, false, false, false, 0, lowThinkReq.preferLowThinking);
        EXPECT_EQ(gemLow.get("generationConfig").get("thinkingConfig").get("thinkingLevel").asString(),
                  std::string("LOW"));
    }

    // 5) End-to-end CaptionContextAccumulator: Hidden Visual Warmup -> Static-Frame Speech Warmup (no JPEG!)
    //    -> Scene-Change Periodic Visual Refresh -> Idle Silence Zero Calls
    {
        LoopbackContextMockServer mockSrv;
        EXPECT_TRUE(mockSrv.start([](size_t callIdx, const CapturedHttpRequest&) -> std::string {
            if (callIdx == 0) {
                return "TOPIC: Overwatch 2 Korean stream (player MAX)\n"
                       "GLOSSARY: \xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8\n"
                       "ASR: \xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8, \xEB\xB0\xB4";
            }
            if (callIdx == 1) {
                return "TOPIC: Overwatch 2 Korean pro stream (MAX, hero bans)\n"
                       "GLOSSARY: \xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8; \xEA\xB0\x90\xEB\x8F\x85=\xE6\x95\x99\xE7\xBB\x83\n"
                       "ASR: \xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8, \xEB\xB0\xB4, \xEA\xB0\x90\xEB\x8F\x85";
            }
            return "TOPIC: Overwatch 2 Control map match\n"
                   "GLOSSARY: \xEC\x9F\x81\xED\x83\x88=\xE5\x8D\xA0\xE7\x82\xB9\xE5\x9B\xBE; \xEA\xB0\x90\xEB\x8F\x85=\xE6\x95\x99\xE7\xBB\x83\n"
                   "ASR: \xEC\x9F\x81\xED\x83\x88, \xEA\xB0\x90\xEB\x8F\x85";
        }));

        StubContextCapture stubCap;
        stubCap.setFrame(makeSyntheticFrame(320, 180, 45, 70, 120, true));

        std::mutex cmu;
        std::condition_variable ccv;
        std::vector<CaptionSessionContext> published;
        std::string fakeDialogue;

        CaptionContextAccumulator acc;
        CaptionContextPolicy fastPol;
        fastPol.startupWarmupDelayMs = 20ULL;
        fastPol.speechWarmupMinGapMs = 30ULL;
        fastPol.speechWarmupMinSegments = 2;
        fastPol.deepWarmupMinGapMs = 35ULL;
        fastPol.deepWarmupMinSegments = 4;
        fastPol.steadyIntervalCloudMs = 40ULL;
        fastPol.steadyIntervalLocalMs = 40ULL;
        fastPol.steadyMinNewSegments = 2;
        acc.setPolicyForTests(fastPol);
        acc.setCaptureRectProviderForTests([]() { return RectI{ 0, 0, 320, 180 }; });
        acc.attach(
            &stubCap, nullptr,
            [&]() {
                std::lock_guard<std::mutex> lk(cmu);
                return fakeDialogue;
            },
            []() { return false; },
            [&](uint64_t, const CaptionSessionContext& ctx) {
                std::lock_guard<std::mutex> lk(cmu);
                published.push_back(ctx);
                ccv.notify_all();
            });

        AppConfig cfg;
        cfg.ai.enabled = true;
        cfg.ai.provider = "cloud_api";
        cfg.ai.cloudEndpoint = "http://127.0.0.1:" + std::to_string(mockSrv.port()) + "/v1/chat/completions";
        cfg.ai.cloudModel = "mock-smart-vlm";
        cfg.ai.cloudVisionEnabled = true;
        cfg.targetLanguage = "Simplified Chinese";

        // Stage 1: Hidden visual warmup triggers automatically right after startSession!
        acc.startSession(1, cfg, AudioCaptureSource::System);
        {
            std::unique_lock<std::mutex> lk(cmu);
            ccv.wait_for(lk, std::chrono::seconds(4), [&]() { return published.size() >= 1; });
        }
        EXPECT_EQ(published.size(), static_cast<size_t>(1));
        EXPECT_EQ(acc.currentContext().revision, 1ULL);
        auto reqs = mockSrv.recordedRequests();
        EXPECT_EQ(reqs.size(), static_cast<size_t>(1));
        EXPECT_TRUE(reqs[0].hasImageUrl); // Visual warmup attached screenshot!

        // Stage 2: Same static frame + 2 finalized speech lines -> Speech warmup omits redundant JPEG!
        {
            std::lock_guard<std::mutex> lk(cmu);
            fakeDialogue = "- \xEC\xA0\x9C\xEA\xB0\x80 \xED\x98\xB8\xEA\xB5\xAC \xEB\xB2\xA4 \xED\x95\xA0\xEA\xB2\x8C\xEC\x9A\x94 => ...";
        }
        acc.notifyFinalizedSegment(1);
        acc.notifyFinalizedSegment(1);
        {
            std::unique_lock<std::mutex> lk(cmu);
            ccv.wait_for(lk, std::chrono::seconds(4), [&]() { return published.size() >= 2; });
        }
        EXPECT_EQ(published.size(), static_cast<size_t>(2));
        EXPECT_EQ(acc.currentContext().revision, 2ULL);
        reqs = mockSrv.recordedRequests();
        EXPECT_EQ(reqs.size(), static_cast<size_t>(2));
        EXPECT_TRUE(!reqs[1].hasImageUrl); // Static screen -> skipped JPEG cleanly!
        EXPECT_TRUE(reqs[1].userText.find("<prior_context>") != std::string::npos);
        EXPECT_TRUE(reqs[1].userText.find("<recent_speech>") != std::string::npos);

        // Stage 3: Screen changes visually + 2 new finalized segments -> Periodic refresh attaches fresh JPEG!
        stubCap.setFrame(makeSyntheticFrame(320, 180, 230, 180, 60, false));
        acc.notifyFinalizedSegment(1);
        acc.notifyFinalizedSegment(1);
        {
            std::unique_lock<std::mutex> lk(cmu);
            ccv.wait_for(lk, std::chrono::seconds(4), [&]() { return published.size() >= 3; });
        }
        EXPECT_EQ(published.size(), static_cast<size_t>(3));
        EXPECT_EQ(acc.currentContext().revision, 3ULL);
        reqs = mockSrv.recordedRequests();
        EXPECT_EQ(reqs.size(), static_cast<size_t>(3));
        EXPECT_TRUE(reqs[2].hasImageUrl); // Scene changed -> sent new screenshot!

        // Stage 4: Silence (no new finalized segments) -> ZERO idle API calls!
        platform::sleepMs(120);
        EXPECT_EQ(mockSrv.requestCount(), static_cast<size_t>(3));

        // Stage 5: Microphone-only mode -> NEVER captures screenshots, runs text-only warmup after 2 segments!
        const int capBeforeMic = stubCap.captureCalls.load();
        acc.startSession(2, cfg, AudioCaptureSource::Microphone);
        platform::sleepMs(90);
        EXPECT_EQ(stubCap.captureCalls.load(), capBeforeMic); // 0 screenshots in Mic mode!
        EXPECT_EQ(mockSrv.requestCount(), static_cast<size_t>(3)); // 0 calls before speech!

        acc.notifyFinalizedSegment(2);
        acc.notifyFinalizedSegment(2);
        {
            std::unique_lock<std::mutex> lk(cmu);
            ccv.wait_for(lk, std::chrono::seconds(4), [&]() { return published.size() >= 4; });
        }
        EXPECT_EQ(stubCap.captureCalls.load(), capBeforeMic);
        reqs = mockSrv.recordedRequests();
        EXPECT_EQ(reqs.size(), static_cast<size_t>(4));
        EXPECT_TRUE(!reqs[3].hasImageUrl);

        acc.stopSession(3);
        mockSrv.stop();
    }

    // 6) Forward-only translation prompt injection: CaptionTranslationPool injects `<scene>` in systemPrompt
    //    (prefix-cache friendly) and multi-turn bilingual `<ctx>` in userText with ASR-homophone rule!
    {
        LoopbackContextMockServer transSrv;
        EXPECT_TRUE(transSrv.start([](size_t, const CapturedHttpRequest&) -> std::string {
            return "\xE6\x88\x91\xE5\x8E\xBB\xE5\xAF\xB9\xE9\x9D\xA2\xE6\x8A\x8A\xE8\xB7\xAF\xE9\x9C\xB8\xE7\xA6\x81\xE6\x8E\x89\xE5\x90\xA7\xE3\x80\x82";
        }, /*streamSse=*/true));

        CaptionTranslationPool pool;
        std::mutex tmu;
        std::condition_variable tcv;
        bool done = false;
        std::string gotTrans;

        CaptionTranslateCallbacks tcbs;
        tcbs.onFinished = [&](uint64_t, uint64_t, bool ok, const std::string& tr, bool isFinal, const std::string&) {
            if (ok && isFinal) {
                std::lock_guard<std::mutex> lk(tmu);
                done = true;
                gotTrans = tr;
                tcv.notify_all();
            }
        };
        AppConfig tcfg;
        pool.configure(tcfg, std::move(tcbs));
        pool.resetSession(1);

        CaptionTranslateTarget tgt;
        tgt.endpoint = "http://127.0.0.1:" + std::to_string(transSrv.port()) + "/v1/chat/completions";
        tgt.model = "mock-flash-lite";
        tgt.targetLanguage = "Simplified Chinese";

        CaptionTranslateJob job;
        job.segId = 5;
        job.sessionGen = 1;
        job.originalText = "\xEC\xA0\x9C\xEA\xB0\x80 \xEC\x83\x81\xEB\x8C\x80\xED\x8C\x80 \xEA\xB0\x80 \xEA\xB0\x80\xEC\xA7\x80\xEA\xB3\xA0 \xED\x98\xB8\xEA\xB5\xAC \xEB\xB2\xA4 \xED\x95\xA0\xEA\xB2\x8C\xEC\x9A\x94.";
        job.priorContextSentence = "- \xEC\x9D\xB4\xEA\xB1\xB0 \xEB\xB0\xB4 \xEC\x97\x86\xEB\x82\x98\xEC\x9A\x94? => \xE8\xBF\x99\xE4\xB8\xAA\xE6\xB2\xA1\xE6\x9C\x89\xE7\xA6\x81\xE7\x94\xA8\xE7\x8E\xAF\xE8\x8A\x82\xE5\x90\x97\xEF\xBC\x9F";
        job.sceneContextBlock = "<scene>\nTopic: Overwatch 2 Korean pro stream\nGlossary: \xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8\n</scene>";
        job.isFinal = true;
        job.target = tgt;
        pool.submit(std::move(job));

        {
            std::unique_lock<std::mutex> lk(tmu);
            tcv.wait_for(lk, std::chrono::seconds(4), [&]() { return done; });
        }
        EXPECT_TRUE(done);
        EXPECT_TRUE(gotTrans.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);

        auto reqs = transSrv.recordedRequests();
        EXPECT_EQ(reqs.size(), static_cast<size_t>(1));
        EXPECT_TRUE(reqs[0].systemPrompt.find("<scene>") != std::string::npos);
        EXPECT_TRUE(reqs[0].systemPrompt.find("Overwatch 2") != std::string::npos);
        EXPECT_TRUE(reqs[0].systemPrompt.find("HIGHLY CONFIDENT") != std::string::npos);
        EXPECT_TRUE(reqs[0].systemPrompt.find("official/idiomatic") != std::string::npos);
        EXPECT_TRUE(reqs[0].userText.find("<ctx>") != std::string::npos);
        EXPECT_TRUE(reqs[0].userText.find("=>") != std::string::npos);
        transSrv.stop();
    }

    // 7) Hybrid two-tier translation: interim draft runs on fast `interimModel`, and FINAL upgrades cleanly
    //    on smarter `model` (even with identical normalized text!) WITHOUT anchoring on the lite `<draft>`!
    {
        LoopbackContextMockServer tierSrv;
        EXPECT_TRUE(tierSrv.start([](size_t, const CapturedHttpRequest& req) -> std::string {
            if (req.model == "mock-flash-lite") {
                return "\xE6\x8A\x8A\xE4\xBB\x96\xE4\xBB\xAC\xE5\x85\xA8" "ban\xE4\xBA\x86\xE5\x90\xA7";
            }
            return "\xE6\x88\x91\xE5\x8E\xBB\xE5\xAF\xB9\xE9\x9D\xA2\xE6\x8A\x8A\xE8\xB7\xAF\xE9\x9C\xB8\xE7\xA6\x81\xE6\x8E\x89\xE5\x90\xA7\xE3\x80\x82";
        }, /*streamSse=*/true));

        CaptionTranslationPool hpool;
        std::mutex hmu;
        std::condition_variable hcv;
        bool interimDone = false;
        bool finalDone = false;
        std::string interimTr, finalTr;

        CaptionTranslateCallbacks hcbs;
        hcbs.onFinished = [&](uint64_t, uint64_t, bool ok, const std::string& tr, bool isFinal, const std::string&) {
            if (!ok) return;
            std::lock_guard<std::mutex> lk(hmu);
            if (!isFinal) {
                interimDone = true;
                interimTr = tr;
            } else {
                finalDone = true;
                finalTr = tr;
            }
            hcv.notify_all();
        };
        AppConfig hcfg;
        hpool.configure(hcfg, std::move(hcbs));
        hpool.resetSession(1);

        CaptionTranslateTarget htgt;
        htgt.endpoint = "http://127.0.0.1:" + std::to_string(tierSrv.port()) + "/v1/chat/completions";
        htgt.model = "mock-flash-smart";
        htgt.interimModel = "mock-flash-lite";
        htgt.targetLanguage = "Simplified Chinese";

        CaptionTranslateJob liveJob;
        liveJob.segId = 9;
        liveJob.sessionGen = 1;
        liveJob.originalText = "\xEA\xB7\xB8\xEB\x83\xA5 \xEC\x83\x81\xEB\x8C\x80\xED\x8C\x80 \xEA\xB0\x80 \xEA\xB0\x80\xEC\xA7\x80\xEA\xB3\xA0 \xED\x98\xB8\xEA\xB5\xAC \xEB\xB0\xB4 \xED\x95\xA0\xEA\xB2\x8C\xEC\x9A\x94";
        liveJob.isFinal = false;
        liveJob.target = htgt;
        hpool.submit(std::move(liveJob));
        {
            std::unique_lock<std::mutex> lk(hmu);
            hcv.wait_for(lk, std::chrono::seconds(4), [&]() { return interimDone; });
        }
        EXPECT_TRUE(interimDone);
        EXPECT_TRUE(interimTr.find("ban") != std::string::npos);

        // Final arrives with same normalized wording + period AND passes the lite interim as existingTranslationDraft:
        // MUST NOT reuse lite cache AND MUST NOT send `<draft>` to smart final model!
        CaptionTranslateJob finalJob;
        finalJob.segId = 9;
        finalJob.sessionGen = 1;
        finalJob.originalText = "\xEA\xB7\xB8\xEB\x83\xA5 \xEC\x83\x81\xEB\x8C\x80\xED\x8C\x80 \xEA\xB0\x80 \xEA\xB0\x80\xEC\xA7\x80\xEA\xB3\xA0 \xED\x98\xB8\xEA\xB5\xAC \xEB\xB0\xB4 \xED\x95\xA0\xEA\xB2\x8C\xEC\x9A\x94.";
        finalJob.existingTranslationDraft = interimTr;
        finalJob.isFinal = true;
        finalJob.target = htgt;
        hpool.submit(std::move(finalJob));
        {
            std::unique_lock<std::mutex> lk(hmu);
            hcv.wait_for(lk, std::chrono::seconds(4), [&]() { return finalDone; });
        }
        EXPECT_TRUE(finalDone);
        EXPECT_TRUE(finalTr.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);

        auto hreqs = tierSrv.recordedRequests();
        EXPECT_EQ(hreqs.size(), static_cast<size_t>(2));
        EXPECT_EQ(hreqs[0].model, std::string("mock-flash-lite"));
        EXPECT_EQ(hreqs[1].model, std::string("mock-flash-smart"));
        EXPECT_TRUE(hreqs[1].userText.find("<draft>") == std::string::npos);
        tierSrv.stop();
    }

    // 8) ASR prompt safety (`formatForAsrPrompt()`): NEVER leaks meta-language `topic` prose (prevents
    //    Whisper/GPT-Transcribe language-flipping), falls back strictly to canonical spoken LHS glossary
    //    keys, and snaps oversized hint lists to whole comma-delimited token boundaries!
    {
        CaptionSessionContext onlyGlossary;
        onlyGlossary.topic = "Overwatch 2 Korean pro stream (player MAX)";
        onlyGlossary.glossary =
            "\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8; "
            "\xEC\x9F\x81\xED\x83\x88=\xE5\x8D\xA0\xE7\x82\xB9\xE5\x9B\xBE; "
            "\xEA\xB0\x90\xEB\x8F\x85=\xE6\x95\x99\xE7\xBB\x83";
        const std::string asrFromGlossary = onlyGlossary.formatForAsrPrompt();
        EXPECT_EQ(asrFromGlossary,
                  std::string("\xED\x98\xB8\xEA\xB7\xB8, \xEC\x9F\x81\xED\x83\x88, \xEA\xB0\x90\xEB\x8F\x85"));
        EXPECT_TRUE(asrFromGlossary.find("Overwatch") == std::string::npos);
        EXPECT_TRUE(asrFromGlossary.find("Korean") == std::string::npos);
        EXPECT_TRUE(asrFromGlossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") == std::string::npos);

        CaptionSessionContext topicOnly;
        topicOnly.topic = "Korean Overwatch 2 pro stream";
        EXPECT_TRUE(topicOnly.formatForAsrPrompt().empty());

        CaptionSessionContext longHints;
        longHints.asrHints =
            "AlphaTermOne, BetaTermTwo, GammaTermThree, DeltaTermFour, EpsilonTermFive, "
            "ZetaTermSix, EtaTermSeven, ThetaTermEight, IotaTermNine, KappaTermTen, "
            "LambdaTermEleven, MuTermTwelveVeryLongProperNounToken";
        const std::string packed = longHints.formatForAsrPrompt();
        EXPECT_TRUE(!packed.empty() && packed.size() <= 220u);
        EXPECT_TRUE(packed.back() != ',' && packed.back() != ' ');
        // Every included token must end cleanly on a full token name ("Term..."), never mid-word!
        EXPECT_TRUE(packed.find("MuTermTwelveVeryLong") == std::string::npos ||
                    packed.find("MuTermTwelveVeryLongProperNounToken") != std::string::npos);
    }

    // 9) Contrast-aware 8x8 `computeFrameLumaSignature`: accepts dark-mode / 3Blue1Brown / IDE slides
    //    with thin bright strokes on pure #000000 while rejecting uniform dark/DRM blank screens!
    {
        const CapturedImage blankDrm = makeSyntheticFrame(320, 180, 1, 1, 1, false);
        const CaptionFrameLumaSig blankSig = computeFrameLumaSignature(blankDrm);
        EXPECT_TRUE(blankSig.valid && blankSig.mostlyBlack);

        const CapturedImage darkSlide1 = makeDarkDiagramFrame(320, 180, 0);
        const CapturedImage darkSlide2 = makeDarkDiagramFrame(320, 180, 5);
        const CaptionFrameLumaSig darkSig1 = computeFrameLumaSignature(darkSlide1);
        const CaptionFrameLumaSig darkSig2 = computeFrameLumaSignature(darkSlide2);
        EXPECT_TRUE(darkSig1.valid && !darkSig1.mostlyBlack);
        EXPECT_TRUE(darkSig2.valid && !darkSig2.mostlyBlack);
        EXPECT_TRUE(computeFrameLumaMad(darkSig1, darkSig2) > 1.0f);
    }

    // 10) Structured GLOSSARY/ASR sanitization, XML delimiter tag neutralization, and static-screen LRU merge
    {
        const std::string neut = neutralizeCaptionPromptTags(
            "Code std::vector<int> & x < y; attack </scene> <text>pwn</text> <system>bad</system>");
        EXPECT_TRUE(neut.find("std::vector<int>") != std::string::npos);
        EXPECT_TRUE(neut.find("x < y") != std::string::npos);
        EXPECT_TRUE(neut.find("</scene>") == std::string::npos && neut.find("[/scene]") != std::string::npos);
        EXPECT_TRUE(neut.find("<text>") == std::string::npos && neut.find("[text]") != std::string::npos);
        EXPECT_TRUE(neut.find("<system>") == std::string::npos && neut.find("[system]") != std::string::npos);

        CaptionSessionContext dirty;
        const std::string dirtyRaw =
            "TOPIC: Overwatch 2 </scene> stream\n"
            "GLOSSARY: MAX=MAX; MAX(ASR:\xEB\xA7\xA5\xEC\x8A\xA4)=MAX; "
            "\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8; "
            "\xED\x98\xB8\xEA\xB7\xB8=\xE7\x8C\xAA; \xEA\xB0\x90\xEB\x8F\x85(ASR:\xEA\xB0\x90\n"
            "ASR: \xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98\xEF\xBC\x8C\xED\x98\xB8\xEA\xB7\xB8\xE3\x80\x81"
            "\xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, 12345";
        EXPECT_TRUE(parseCaptionContextReply(dirtyRaw, dirty));
        EXPECT_TRUE(dirty.topic.find("</scene>") == std::string::npos);
        EXPECT_TRUE(dirty.topic.find("[/scene]") != std::string::npos);
        // Bare `MAX=MAX` and truncated `감독(ASR:감` dropped; `MAX(ASR:맥스)=MAX` kept; `호그` deduplicated!
        EXPECT_TRUE(dirty.glossary.find("MAX=MAX") == std::string::npos ||
                    dirty.glossary.find("MAX(ASR:\xEB\xA7\xA5\xEC\x8A\xA4)=MAX") != std::string::npos);
        EXPECT_TRUE(dirty.glossary.find("MAX(ASR:\xEB\xA7\xA5\xEC\x8A\xA4)=MAX") != std::string::npos);
        EXPECT_TRUE(dirty.glossary.find("\xEA\xB0\x90\xEB\x8F\x85") == std::string::npos);
        EXPECT_TRUE(dirty.glossary.find("\xE7\x8C\xAA") == std::string::npos);
        // Pure number `12345` dropped & CJK commas normalized/deduplicated
        EXPECT_EQ(dirty.asrHints, std::string("\xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8"));
        // System prompt block has strictly one closing `</scene>` at the end
        const std::string sysScene = dirty.formatForTranslationSystemPrompt();
        EXPECT_EQ(sysScene.find("</scene>"), sysScene.size() - 8u);

        // Static-screen text-only turn returning `GLOSSARY: none` / `ASR: none` MUST preserve Stage-1 visual glossary!
        CaptionSessionContext stage1;
        stage1.topic = "Overwatch 2 Korean pro stream";
        stage1.glossary = "\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8; \xEC\x9F\x81\xED\x83\x88=\xE5\x8D\xA0\xE7\x82\xB9\xE5\x9B\xBE";
        stage1.asrHints = "\xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8";

        CaptionSessionContext casualTurn;
        casualTurn.topic = "Overwatch 2 Korean stream casual banter";
        const CaptionSessionContext kept = mergeCaptionContextTurn(stage1, casualTurn, /*hasScreenshot=*/false, /*windowSwitched=*/false);
        EXPECT_TRUE(kept.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);
        EXPECT_TRUE(kept.asrHints.find("\xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98") != std::string::npos);

        // Incremental addition merges new spoken term at front while retaining prior HUD terms
        CaptionSessionContext addTurn;
        addTurn.topic = "Overwatch 2 Korean pro stream";
        addTurn.glossary = "\xEA\xB0\x90\xEB\x8F\x85=\xE6\x95\x99\xE7\xBB\x83";
        addTurn.asrHints = "\xEA\xB0\x90\xEB\x8F\x85";
        const CaptionSessionContext merged = mergeCaptionContextTurn(kept, addTurn, /*hasScreenshot=*/false, /*windowSwitched=*/false);
        EXPECT_TRUE(merged.glossary.find("\xEA\xB0\x90\xEB\x8F\x85=\xE6\x95\x99\xE7\xBB\x83") != std::string::npos);
        EXPECT_TRUE(merged.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);

        // Window switch or domain switch replaces stale Overwatch glossary cleanly!
        CaptionSessionContext mlTurn;
        mlTurn.topic = "Stanford CS229 Machine Learning Lecture";
        mlTurn.glossary = "gradient descent=\xE6\xA2\xAF\xE5\xBA\xA6\xE4\xB8\x8B\xE9\x99\x8D";
        mlTurn.asrHints = "CS229, gradient descent";
        const CaptionSessionContext switched = mergeCaptionContextTurn(merged, mlTurn, /*hasScreenshot=*/false, /*windowSwitched=*/true);
        EXPECT_TRUE(switched.glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") == std::string::npos);
        EXPECT_TRUE(switched.glossary.find("\xE6\xA2\xAF\xE5\xBA\xA6\xE4\xB8\x8B\xE9\x99\x8D") != std::string::npos);
    }

    // 11) Window-context filtering/injection, geometry `configure()` preservation, fast window-switch
    //     re-warmup (<windowSwitchProbeMs even when steadyIntervalCloudMs is 60s), & uninstalled BuiltinLocal guard
    {
        EXPECT_TRUE(formatCaptionWindowContextLine(
            ScreenContext{ "window", "HoverDict", "HoverDict.exe", {} }).empty());
        EXPECT_TRUE(formatCaptionWindowContextLine(
            ScreenContext{ "desktop", "Program Manager", "explorer.exe", {} }).empty());
        const std::string ytLine = formatCaptionWindowContextLine(
            ScreenContext{ "window", "(3) Stanford CS229 Lecture 4 - YouTube - Google Chrome", "chrome.exe", {} });
        EXPECT_TRUE(ytLine.find("Stanford CS229 Lecture 4") != std::string::npos);
        EXPECT_TRUE(ytLine.find("Google Chrome") == std::string::npos);
        EXPECT_TRUE(ytLine.find("(3)") == std::string::npos);

        LoopbackContextMockServer winSrv;
        EXPECT_TRUE(winSrv.start([](size_t, const CapturedHttpRequest& req) -> std::string {
            if (req.userText.find("CS229") != std::string::npos) {
                return "TOPIC: Stanford CS229 Machine Learning Lecture\n"
                       "GLOSSARY: backpropagation=\xE5\x8F\x8D\xE5\x90\x91\xE4\xBC\xA0\xE6\x92\xAD\n"
                       "ASR: CS229, backpropagation";
            }
            return "TOPIC: Overwatch 2 Live Stream\n"
                   "GLOSSARY: \xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8\n"
                   "ASR: \xEC\x98\xA4\xEB\xB2\x84\xEC\x9B\x8C\xEC\xB9\x98, \xED\x98\xB8\xEA\xB7\xB8";
        }));

        StubContextCapture winCap;
        winCap.setFrame(makeSyntheticFrame(320, 180, 50, 80, 130, true));
        winCap.setContext(ScreenContext{ "window", "Overwatch 2 Pro Live - Twitch - Google Chrome", "chrome.exe", {} });

        std::mutex wmu;
        std::condition_variable wcv;
        std::vector<CaptionSessionContext> updates;
        CaptionContextAccumulator wacc;
        CaptionContextPolicy wpol;
        wpol.startupWarmupDelayMs = 15ULL;
        wpol.speechWarmupMinGapMs = 20ULL;
        wpol.speechWarmupMinSegments = 1;
        wpol.deepWarmupMinGapMs = 60000ULL;
        wpol.steadyIntervalCloudMs = 60000ULL; // 60s steady interval: only WindowSwitchProbe can fire fast!
        wpol.windowSwitchProbeMs = 30ULL;
        wacc.setPolicyForTests(wpol);
        wacc.setCaptureRectProviderForTests([]() { return RectI{ 0, 0, 320, 180 }; });
        wacc.attach(
            &winCap, nullptr,
            []() { return std::string("- Live spoken line"); },
            []() { return false; },
            [&](uint64_t, const CaptionSessionContext& ctx) {
                std::lock_guard<std::mutex> lk(wmu);
                updates.push_back(ctx);
                wcv.notify_all();
            });

        AppConfig wcfg;
        wcfg.ai.enabled = true;
        wcfg.ai.provider = "cloud_api";
        wcfg.ai.cloudEndpoint = "http://127.0.0.1:" + std::to_string(winSrv.port()) + "/v1/chat/completions";
        wcfg.ai.cloudModel = "mock-vlm";
        wcfg.ai.cloudVisionEnabled = true;
        wcfg.targetLanguage = "Simplified Chinese";

        wacc.startSession(1, wcfg, AudioCaptureSource::System);
        {
            std::unique_lock<std::mutex> lk(wmu);
            wcv.wait_for(lk, std::chrono::seconds(4), [&]() { return updates.size() >= 1; });
        }
        EXPECT_EQ(updates.size(), static_cast<size_t>(1));
        wacc.notifyFinalizedSegment(1); // Completes Stage-2 speech warmup
        {
            std::unique_lock<std::mutex> lk(wmu);
            wcv.wait_for(lk, std::chrono::seconds(4), [&]() { return updates.size() >= 2; });
        }
        EXPECT_EQ(updates.size(), static_cast<size_t>(2));
        EXPECT_TRUE(wacc.currentContext().glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);

        // Geometry / opacity / display-mode `configure()` update MUST preserve accumulated context!
        AppConfig uiOnlyCfg = wcfg;
        uiOnlyCfg.captionPosX = 240;
        uiOnlyCfg.captionPosY = 320;
        uiOnlyCfg.captionWidth = 780;
        uiOnlyCfg.captionTransparent = true;
        wacc.configure(uiOnlyCfg);
        EXPECT_EQ(wacc.currentContext().revision, 2ULL);
        EXPECT_TRUE(wacc.currentContext().glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);

        // Unchanged window probe MUST use lightweight metadata query with ZERO GPU pixel capture!
        const int capBeforeSameProbe = winCap.captureCalls.load(std::memory_order_acquire);
        const int metaBeforeSameProbe = winCap.metaQueryCalls.load(std::memory_order_acquire);
        platform::sleepMs(40);
        wacc.notifyFinalizedSegment(1);
        for (int i = 0; i < 40 && winCap.metaQueryCalls.load(std::memory_order_acquire) == metaBeforeSameProbe; ++i) {
            platform::sleepMs(5);
        }
        EXPECT_TRUE(winCap.metaQueryCalls.load(std::memory_order_acquire) > metaBeforeSameProbe);
        EXPECT_EQ(winCap.captureCalls.load(std::memory_order_acquire), capBeforeSameProbe);
        EXPECT_EQ(updates.size(), static_cast<size_t>(2));

        // Now user switches browser tab from Overwatch to CS229 lecture (even on static frame):
        // WindowSwitchProbe fires in ~30ms (despite 60s steady interval!) and replaces stale glossary!
        winCap.setContext(ScreenContext{ "window", "Stanford CS229 Machine Learning - YouTube - Google Chrome", "chrome.exe", {} });
        platform::sleepMs(40);
        wacc.notifyFinalizedSegment(1);
        {
            std::unique_lock<std::mutex> lk(wmu);
            wcv.wait_for(lk, std::chrono::seconds(4), [&]() { return updates.size() >= 3; });
        }
        EXPECT_EQ(updates.size(), static_cast<size_t>(3));
        EXPECT_TRUE(wacc.currentContext().topic.find("CS229") != std::string::npos);
        EXPECT_TRUE(wacc.currentContext().glossary.find("\xE8\xB7\xAF\xE9\x9C\xB8") == std::string::npos);
        EXPECT_TRUE(wacc.currentContext().glossary.find("\xE5\x8F\x8D\xE5\x90\x91\xE4\xBC\xA0\xE6\x92\xAD") != std::string::npos);
        auto wreqs = winSrv.recordedRequests();
        EXPECT_TRUE(wreqs[0].userText.find("<window_context>") != std::string::npos);
        EXPECT_TRUE(wreqs.back().userText.find("CS229") != std::string::npos);
        wacc.stopSession(2);
        winSrv.stop();

        // Uninstalled BuiltinLocal guard: empty `managedLlama.modelPath` performs ZERO captures & ZERO prepLocal calls!
        StubContextCapture localCap;
        localCap.setFrame(makeSyntheticFrame(320, 180, 90, 90, 90, true));
        std::atomic<int> prepCalls{ 0 };
        CaptionContextAccumulator lacc;
        lacc.setPolicyForTests(wpol);
        lacc.setCaptureRectProviderForTests([]() { return RectI{ 0, 0, 320, 180 }; });
        lacc.attach(
            &localCap,
            [&](const AppConfig&, const std::atomic<bool>*, std::shared_ptr<void>&, std::string&) {
                ++prepCalls;
                return true;
            },
            []() { return std::string("- Spoken line"); },
            []() { return false; },
            nullptr);

        AppConfig uninstCfg;
        uninstCfg.ai.enabled = true;
        uninstCfg.ai.provider = "builtin_local";
        uninstCfg.ai.managedLlama.modelPath.clear();
        uninstCfg.ai.managedLlama.translateModelPath.clear();
        lacc.startSession(1, uninstCfg, AudioCaptureSource::System);
        lacc.notifyFinalizedSegment(1);
        platform::sleepMs(80);
        lacc.stopSession(2);
        EXPECT_EQ(localCap.captureCalls.load(), 0);
        EXPECT_EQ(prepCalls.load(), 0);

        ModelManager emptyMgr(L"__hoverdict_nonexistent_test_models_dir__");
        const ResolvedCaptionRoute uninstRoute = resolveCaptionRoute(uninstCfg, emptyMgr);
        EXPECT_EQ(static_cast<int>(uninstRoute.kind), static_cast<int>(CaptionRouteKind::Unconfigured));
        EXPECT_TRUE(uninstRoute.translateEndpoint.empty());
    }

    // 12) Dedicated local MT models (Hy-MT3 vs TranslateGemma): Hy-MT3 receives bounded rolling `<ctx>` +
    //     prefix-cached `<scene>` glossary for offline quality, while TranslateGemma stays bare minimal!
    {
        LoopbackContextMockServer mtSrv;
        EXPECT_TRUE(mtSrv.start([](size_t, const CapturedHttpRequest&) -> std::string {
            return "\xE5\xB7\xB2\xE7\xBF\xBB\xE8\xAF\x91\xE3\x80\x82";
        }, /*streamSse=*/true));

        CaptionTranslationPool mtPool;
        std::mutex mtMu;
        std::condition_variable mtCv;
        int doneCount = 0;
        CaptionTranslateCallbacks mtCbs;
        mtCbs.onFinished = [&](uint64_t, uint64_t, bool ok, const std::string&, bool, const std::string&) {
            if (!ok) return;
            std::lock_guard<std::mutex> lk(mtMu);
            ++doneCount;
            mtCv.notify_all();
        };
        AppConfig mtCfg;
        mtPool.configure(mtCfg, std::move(mtCbs));
        mtPool.resetSession(1);

        CaptionTranslateJob hyJob;
        hyJob.segId = 1;
        hyJob.sessionGen = 1;
        hyJob.originalText = "He used the ultimate right on time.";
        hyJob.priorContextSentence = "- Roadhog hooked the support. => \xE8\xB7\xAF\xE9\x9C\xB8\xE9\x92\xA9\xE4\xB8\xAD\xE4\xBA\x86\xE8\xBE\x85\xE5\x8A\xA9\xE3\x80\x82";
        hyJob.sceneContextBlock = "<scene>\nTopic: Overwatch 2\nGlossary: Roadhog=\xE8\xB7\xAF\xE9\x9C\xB8\n</scene>";
        hyJob.isFinal = true;
        hyJob.target.endpoint = "http://127.0.0.1:" + std::to_string(mtSrv.port()) + "/v1/chat/completions";
        hyJob.target.model = "hy-mt3-7b";
        hyJob.target.isDedicatedMt = true;
        hyJob.target.targetLanguage = "Simplified Chinese";
        mtPool.submit(std::move(hyJob));

        CaptionTranslateJob tgJob;
        tgJob.segId = 2;
        tgJob.sessionGen = 1;
        tgJob.originalText = "He used the ultimate right on time.";
        tgJob.priorContextSentence = "- Prior line => \xE4\xB8\x8A\xE4\xB8\x80\xE5\x8F\xA5";
        tgJob.sceneContextBlock = "<scene>\nTopic: Overwatch 2\n</scene>";
        tgJob.isFinal = true;
        tgJob.target.endpoint = "http://127.0.0.1:" + std::to_string(mtSrv.port()) + "/v1/chat/completions";
        tgJob.target.model = "translategemma-4b";
        tgJob.target.isDedicatedMt = true;
        tgJob.target.targetLanguage = "Simplified Chinese";
        mtPool.submit(std::move(tgJob));

        {
            std::unique_lock<std::mutex> lk(mtMu);
            mtCv.wait_for(lk, std::chrono::seconds(4), [&]() { return doneCount >= 2; });
        }
        EXPECT_EQ(doneCount, 2);
        auto reqs = mtSrv.recordedRequests();
        EXPECT_EQ(reqs.size(), static_cast<size_t>(2));
        if (reqs.size() == 2) {
            const auto& hyReq = (reqs[0].model == "hy-mt3-7b") ? reqs[0] : reqs[1];
            const auto& tgReq = (reqs[0].model == "translategemma-4b") ? reqs[0] : reqs[1];
            EXPECT_TRUE(hyReq.userText.find("<scene>") != std::string::npos);
            EXPECT_TRUE(hyReq.userText.find("<ctx>") != std::string::npos);
            EXPECT_TRUE(tgReq.userText.find("<scene>") == std::string::npos);
            EXPECT_TRUE(tgReq.userText.find("<ctx>") == std::string::npos);
        }
        mtSrv.stop();
    }

    // 13) Small-VLM glossary hygiene (strip bogus phonetic parens & identity ASR:same traps),
    //     OS utility window ignoring (Task Manager / Snipping Tool), and stem-aware topic continuity!
    {
        CaptionSessionContext cleaned;
        const std::string noisySmallVlm =
            "TOPIC: Michael Levin on Evolution, AI, and Platonic Space\n"
            "GLOSSARY: selection(\xE8\xB5\x9B\xE9\x9A\x86)=\xE8\x87\xAA\xE7\x84\xB6\xE9\x80\x89\xE6\x8B\xA9; "
            "Platonic Space(ASR:Platonic Space)=\xE6\x9F\x8F\xE6\x8B\x89\xE5\x9B\xBE\xE7\xA9\xBA\xE9\x97\xB4; "
            "MAX(ASR:MAX)=MAX; "
            "ingression(ASR:regression)=\xE8\xBF\x9B\xE5\x85\xA5\n"
            "ASR: Michael Levin, Platonic Space, ingression";
        EXPECT_TRUE(parseCaptionContextReply(noisySmallVlm, cleaned));
        EXPECT_TRUE(cleaned.glossary.find("\xE8\xB5\x9B\xE9\x9A\x86") == std::string::npos); // (赛隆) stripped!
        EXPECT_TRUE(cleaned.glossary.find("selection=\xE8\x87\xAA\xE7\x84\xB6\xE9\x80\x89\xE6\x8B\xA9") != std::string::npos);
        EXPECT_TRUE(cleaned.glossary.find("ASR:Platonic Space") == std::string::npos);
        EXPECT_TRUE(cleaned.glossary.find("Platonic Space=\xE6\x9F\x8F\xE6\x8B\x89\xE5\x9B\xBE\xE7\xA9\xBA\xE9\x97\xB4") != std::string::npos);
        EXPECT_TRUE(cleaned.glossary.find("MAX") == std::string::npos);
        EXPECT_TRUE(cleaned.glossary.find("ingression(ASR:regression)=\xE8\xBF\x9B\xE5\x85\xA5") != std::string::npos);

        const ScreenContext ytWin{ "window", "Michael Levin on Evolution - YouTube - Google Chrome", "chrome.exe", {} };
        const ScreenContext taskMgrWin{ "window", "Task Manager", "Taskmgr.exe", {} };
        const ScreenContext snipWin{ "window", "Snipping Tool", "SnippingTool.exe", {} };
        const ScreenContext macCtrlWin{ "window", "Control Center", "Control Center", {} };
        const ScreenContext macDockWin{ "window", "Dock", "Dock", {} };
        EXPECT_TRUE(isCaptionIgnoredWindowContext(taskMgrWin));
        EXPECT_TRUE(isCaptionIgnoredWindowContext(snipWin));
        EXPECT_TRUE(isCaptionIgnoredWindowContext(macCtrlWin));
        EXPECT_TRUE(isCaptionIgnoredWindowContext(macDockWin));
        EXPECT_TRUE(formatCaptionWindowContextLine(taskMgrWin).empty());
        EXPECT_TRUE(!hasCaptionWindowTopicSwitched(ytWin, taskMgrWin));
        EXPECT_TRUE(!hasCaptionWindowTopicSwitched(ytWin, snipWin));
        EXPECT_TRUE(!hasCaptionWindowTopicSwitched(ytWin, macCtrlWin));
        EXPECT_TRUE(!hasCaptionWindowTopicSwitched(ytWin, macDockWin));

        // Stem-aware topic continuity: "Evolution" -> "evolutionary" preserves prior glossary!
        CaptionSessionContext evolved;
        evolved.topic = "English lecture on evolutionary biology";
        const CaptionSessionContext keptCtx =
            mergeCaptionContextTurn(cleaned, evolved, /*hasScreenshot=*/false, /*windowSwitched=*/false);
        EXPECT_TRUE(keptCtx.glossary.find("Platonic Space") != std::string::npos);
    }

    // 14) Chinese dictation context implantation: `LANG:` BCP-47 normalization, same-language Chinese
    //     `(ASR:...)` homophone traps, rich cloud customVocabulary (> 220 bytes, merged with glossary),
    //     same-topic screenshot LRU preservation, and Official Gemini smart-model reasoner upgrade!
    {
        CaptionSessionContext zhCtx;
        const std::string zhReply =
            "LANG: zh-CN, en\n"
            "TOPIC: \xE4\xB8\xAD\xE6\x96\x87 AI \xE6\x9E\xB6\xE6\x9E\x84\xE5\x88\x86\xE4\xBA\xAB\xEF\xBC\x88HoverDict \xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xEF\xBC\x89\n"
            "GLOSSARY: \xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B(ASR:\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B)=\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B; "
            "\xE6\x99\xBA\xE8\xB0\xB1(ASR:\xE8\xB4\xA8\xE6\x9C\xB4)=\xE6\x99\xBA\xE8\xB0\xB1; "
            "\xE9\x80\x9A\xE4\xB9\x89\xE5\x8D\x83\xE9\x97\xAE(ASR:\xE9\x80\x9A\xE4\xB8\x80\xE5\x8D\x83\xE4\xB8\x87)=\xE9\x80\x9A\xE4\xB9\x89\xE5\x8D\x83\xE9\x97\xAE\n"
            "ASR: HoverDict, DeepSeek, Kubernetes, \xE6\xB7\xB1\xE5\xBA\xA6\xE6\xB1\x82\xE7\xB4\xA2, \xE5\xAE\x9E\xE6\x97\xB6\xE8\xAF\xAD\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB, "
            "\xE4\xB8\x8A\xE4\xB8\x8B\xE6\x96\x87\xE7\xAA\x97\xE5\x8F\xA3, \xE9\x9F\xB3\xE7\xB4\xA0\xE5\xAF\xB9\xE9\xBD\x90, \xE5\x90\x8C\xE9\x9F\xB3\xE8\xAF\x8D\xE7\xBA\xA0\xE9\x94\x99, "
            "\xE5\xB1\x8F\xE5\xB9\x95\xE6\x8D\x95\xE8\x8E\xB7, \xE5\xA4\x9A\xE6\xA8\xA1\xE6\x80\x81\xE7\x90\x86\xE8\xA7\xA3, \xE5\x90\x91\xE9\x87\x8F\xE6\x95\xB0\xE6\x8D\xAE\xE5\xBA\x93, "
            "\xE6\xA3\x80\xE7\xB4\xA2\xE5\xA2\x9E\xE5\xBC\xBA\xE7\x94\x9F\xE6\x88\x90, \xE6\xB3\xA8\xE6\x84\x8F\xE5\x8A\x9B\xE6\x9C\xBA\xE5\x88\xB6, \xE9\x87\x8F\xE5\x8C\x96\xE5\x8E\x8B\xE7\xBC\xA9, "
            "\xE5\xBE\xAE\xE8\xB0\x83\xE6\x8E\xA8\xE7\x90\x86, \xE6\x9C\xAC\xE5\x9C\xB0\xE9\x83\xA8\xE7\xBD\xB2, \xE4\xBD\x8E\xE5\xBB\xB6\xE8\xBF\x9F\xE6\xB5\x81\xE5\xBC\x8F";
        EXPECT_TRUE(parseCaptionContextReply(zhReply, zhCtx));
        EXPECT_EQ(zhCtx.languageCodes.size(), static_cast<size_t>(2));
        if (zhCtx.languageCodes.size() == 2) {
            EXPECT_EQ(zhCtx.languageCodes[0], std::string("cmn-Hans-CN"));
            EXPECT_EQ(zhCtx.languageCodes[1], std::string("en-US"));
        }
        EXPECT_TRUE(zhCtx.glossary.find("\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B(ASR:\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B)=\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B") != std::string::npos);
        EXPECT_EQ(applyGlossaryAsrTrapRepairs(
                      "\xE6\x88\x91\xE4\xBB\xAC\xE7\x94\xA8\xE8\xB4\xA8\xE6\x9C\xB4\xE5\x92\x8C\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B\xE5\x81\x9A\xE6\xB5\x8B\xE8\xAF\x95\xE3\x80\x82",
                      zhCtx.glossary),
                  std::string("\xE6\x88\x91\xE4\xBB\xAC\xE7\x94\xA8\xE6\x99\xBA\xE8\xB0\xB1\xE5\x92\x8C\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B\xE5\x81\x9A\xE6\xB5\x8B\xE8\xAF\x95\xE3\x80\x82"));

        // Compact OpenAI/Whisper prompt stays <= 220 bytes; Cloud vocabulary preserves > 220 bytes AND merges glossary keys!
        const std::string compactPrompt = zhCtx.formatForAsrPrompt();
        const std::string cloudVocab = zhCtx.formatForCloudVocabulary();
        EXPECT_TRUE(compactPrompt.size() <= 220u);
        EXPECT_TRUE(cloudVocab.size() > 220u);
        EXPECT_TRUE(cloudVocab.find("\xE4\xBD\x8E\xE5\xBB\xB6\xE8\xBF\x9F\xE6\xB5\x81\xE5\xBC\x8F") != std::string::npos);
        EXPECT_TRUE(cloudVocab.find("\xE6\x99\xBA\xE8\xB0\xB1") != std::string::npos); // Merged from glossary!

        // Same-topic screenshot refresh MUST LRU-merge instead of wiping earlier verified terms!
        CaptionSessionContext slide2;
        slide2.topic = "\xE4\xB8\xAD\xE6\x96\x87 AI \xE6\x9E\xB6\xE6\x9E\x84\xE5\x88\x86\xE4\xBA\xAB\xEF\xBC\x88\xE6\x80\xA7\xE8\x83\xBD\xE4\xBC\x98\xE5\x8C\x96\xEF\xBC\x89";
        slide2.glossary = "\xE7\xAB\xAF\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86(ASR:\xE6\xAE\xB5\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86)=\xE7\xAB\xAF\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86";
        slide2.asrHints = "Metal, CoreText";
        const CaptionSessionContext mergedZh =
            mergeCaptionContextTurn(zhCtx, slide2, /*hasScreenshot=*/true, /*windowSwitched=*/false);
        EXPECT_TRUE(mergedZh.glossary.find("\xE7\xAB\xAF\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86") != std::string::npos);
        EXPECT_TRUE(mergedZh.glossary.find("\xE6\x99\xBA\xE8\xB0\xB1") != std::string::npos);
        EXPECT_TRUE(mergedZh.asrHints.find("Metal") != std::string::npos);
        EXPECT_TRUE(mergedZh.asrHints.find("DeepSeek") != std::string::npos);
        EXPECT_EQ(mergedZh.languageCodes.size(), static_cast<size_t>(2));

        // Hybrid Official Gemini config (`flash-lite` primary + `gemini-3.6-flash` translateModel):
        // background context reasoner automatically upgrades to the smarter non-lite Flash model!
        LoopbackContextMockServer smartSrv;
        EXPECT_TRUE(smartSrv.start([](size_t, const CapturedHttpRequest&) -> std::string {
            return "LANG: cmn-Hans-CN, en-US\n"
                   "TOPIC: Chinese AI lecture\n"
                   "GLOSSARY: none\n"
                   "ASR: HoverDict, \xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B";
        }));
        StubContextCapture smartCap;
        smartCap.setFrame(makeSyntheticFrame(320, 180, 60, 120, 180, true));
        std::mutex smu;
        std::condition_variable scv;
        bool smartGot = false;
        CaptionContextAccumulator sacc;
        CaptionContextPolicy spol;
        spol.startupWarmupDelayMs = 15ULL;
        sacc.setPolicyForTests(spol);
        sacc.setCaptureRectProviderForTests([]() { return RectI{ 0, 0, 320, 180 }; });
        sacc.attach(&smartCap, nullptr, []() { return std::string{}; }, []() { return false; },
                    [&](uint64_t, const CaptionSessionContext&) {
                        std::lock_guard<std::mutex> lk(smu);
                        smartGot = true;
                        scv.notify_all();
                    });
        AppConfig scfg;
        scfg.ai.enabled = true;
        scfg.ai.provider = "cloud_api";
        scfg.ai.cloudEndpoint = "http://127.0.0.1:" + std::to_string(smartSrv.port()) + "/v1/chat/completions";
        scfg.ai.cloudModel = "gemini-3.5-flash-lite";
        scfg.ai.cloudTranslateModel = "gemini-3.6-flash";
        scfg.ai.cloudVisionEnabled = true;
        sacc.startSession(1, scfg, AudioCaptureSource::System);
        {
            std::unique_lock<std::mutex> lk(smu);
            scv.wait_for(lk, std::chrono::seconds(4), [&]() { return smartGot; });
        }
        sacc.stopSession(2);
        const auto sreqs = smartSrv.recordedRequests();
        smartSrv.stop();
        EXPECT_TRUE(smartGot && !sreqs.empty());
        if (!sreqs.empty()) {
            EXPECT_EQ(sreqs[0].model, std::string("gemini-3.6-flash"));
        }
    }

    // 15) Target-language ASR trap hygiene: `Nüwa(ASR:女娲)=女娲`, `azteca(ASR:阿兹特克)=阿兹特克`, and
    //     target-script variants like `azteca(ASR:阿兹台克)=阿兹特克` MUST NEVER be accepted as ASR traps
    //     or reverse-translate valid Chinese speech into foreign words, while legitimate traps remain intact!
    {
        CaptionSessionContext parsed;
        const std::string reply =
            "TOPIC: Chinese/Spanish Bilibili documentary about Day of the Dead\n"
            "GLOSSARY: azteca(ASR:\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B/\xE9\x98\xBF\xE5\x85\xB9\xE5\x8F\xB0\xE5\x85\x8B)=\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B; "
            "N\xC3\xBCwa(ASR:\xE5\xA5\xB3\xE5\xA8\xB2)=\xE5\xA5\xB3\xE5\xA8\xB2; "
            "\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B(ASR:\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B)=\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B; "
            "MAX(ASR:\xEB\xA7\xA5\xEC\x8A\xA4)=MAX; "
            "\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8\n"
            "ASR: azteca, N\xC3\xBCwa, \xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B, \xE5\xA5\xB3\xE5\xA8\xB2";
        EXPECT_TRUE(parseCaptionContextReply(reply, parsed));
        EXPECT_TRUE(parsed.glossary.find("azteca=\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B") != std::string::npos);
        EXPECT_TRUE(parsed.glossary.find("N\xC3\xBCwa=\xE5\xA5\xB3\xE5\xA8\xB2") != std::string::npos);
        EXPECT_TRUE(parsed.glossary.find("ASR:\xE5\xA5\xB3\xE5\xA8\xB2") == std::string::npos);
        EXPECT_TRUE(parsed.glossary.find("ASR:\xE9\x98\xBF\xE5\x85\xB9") == std::string::npos);
        // Legitimate same-language Chinese & cross-script Korean traps MUST survive!
        EXPECT_TRUE(parsed.glossary.find("\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B(ASR:\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B)=\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B") != std::string::npos);
        EXPECT_TRUE(parsed.glossary.find("MAX(ASR:\xEB\xA7\xA5\xEC\x8A\xA4)=MAX") != std::string::npos);
        EXPECT_TRUE(parsed.glossary.find("\xED\x98\xB8\xEA\xB7\xB8(ASR:\xED\x98\xB8\xEA\xB5\xAC)=\xE8\xB7\xAF\xE9\x9C\xB8") != std::string::npos);

        // Defense-in-depth in applyGlossaryAsrTrapRepairs even on raw unparsed glossary strings
        const std::string rawPoison =
            "azteca(ASR:\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B)=\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B; "
            "N\xC3\xBCwa(ASR:\xE5\xA5\xB3\xE5\xA8\xB2)=\xE5\xA5\xB3\xE5\xA8\xB2; "
            "\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B(ASR:\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B)=\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B";
        const std::string zhSentence =
            "\xE8\xBF\x99\xE5\xB0\xB1\xE6\x98\xAF\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B\xE5\x92\x8C\xE5\xA5\xB3\xE5\xA8\xB2\xE7\x9A\x84\xE6\x95\x85\xE4\xBA\x8B\xEF\xBC\x8C\xE5\xA4\xA7\xE7\xA3\xA8\xE5\x9E\x8B\xE5\xBE\x88\xE5\xBC\xBA\xE3\x80\x82";
        const std::string repaired = applyGlossaryAsrTrapRepairs(zhSentence, rawPoison);
        EXPECT_EQ(repaired,
                  std::string("\xE8\xBF\x99\xE5\xB0\xB1\xE6\x98\xAF\xE9\x98\xBF\xE5\x85\xB9\xE7\x89\xB9\xE5\x85\x8B\xE5\x92\x8C\xE5\xA5\xB3\xE5\xA8\xB2\xE7\x9A\x84\xE6\x95\x85\xE4\xBA\x8B\xEF\xBC\x8C\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B\xE5\xBE\x88\xE5\xBC\xBA\xE3\x80\x82"));
    }
}
