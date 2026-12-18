#include "test_harness.h"

#include "audio/audio_codec.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "caption/realtime_caption_session.h"
#include "ui/caption_animator.h"
#include "ui/caption_layout.h"
#include "common/json_lite.h"
#include "platform/platform.h"
#include "platform/websocket.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using WsTestSock = SOCKET;
constexpr WsTestSock kWsInvalidSock = INVALID_SOCKET;
inline void closeWsTestSock(WsTestSock s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using WsTestSock = int;
constexpr WsTestSock kWsInvalidSock = -1;
inline void closeWsTestSock(WsTestSock s) { close(s); }
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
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

// Minimal self-contained SHA-1 (RFC 3174) for RFC 6455 Sec-WebSocket-Accept handshake in loopback mock server.
void computeSha1(const uint8_t* data, size_t len, uint8_t out20[20]) {
    auto rol32 = [](uint32_t v, unsigned bits) { return (v << bits) | (v >> (32u - bits)); };
    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;

    std::vector<uint8_t> msg(data, data + len);
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0x00u);
    const uint64_t bitLen = static_cast<uint64_t>(len) * 8ULL;
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu));

    for (size_t off = 0; off < msg.size(); off += 64u) {
        uint32_t w[80]{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4 + 0]) << 24) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8)  |
                   (static_cast<uint32_t>(msg[off + i * 4 + 3]));
        }
        for (int i = 16; i < 80; ++i) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
            const uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol32(b, 30); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    const uint32_t hs[5] = { h0, h1, h2, h3, h4 };
    for (int i = 0; i < 5; ++i) {
        out20[i * 4 + 0] = static_cast<uint8_t>((hs[i] >> 24) & 0xFFu);
        out20[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFFu);
        out20[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFFu);
        out20[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFFu);
    }
}

bool recvExactBytes(WsTestSock s, uint8_t* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        const int r = recv(s, reinterpret_cast<char*>(dst + got), static_cast<int>(n - got), 0);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

bool sendAllBytes(WsTestSock s, const void* data, size_t n) {
    const auto* p = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < n) {
        const int r = send(s, p + sent, static_cast<int>(n - sent), 0);
        if (r <= 0) return false;
        sent += static_cast<size_t>(r);
    }
    return true;
}

bool sendWsServerFrame(WsTestSock s, uint8_t opcode, const void* payload, size_t len, bool fin = true) {
    std::vector<uint8_t> frame;
    frame.reserve(10 + len);
    frame.push_back(static_cast<uint8_t>((fin ? 0x80u : 0x00u) | (opcode & 0x0Fu)));
    if (len < 126u) {
        frame.push_back(static_cast<uint8_t>(len));
    } else if (len <= 65535u) {
        frame.push_back(126u);
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFFu));
        frame.push_back(static_cast<uint8_t>(len & 0xFFu));
    } else {
        frame.push_back(127u);
        for (int i = 7; i >= 0; --i) frame.push_back(static_cast<uint8_t>((len >> (i * 8)) & 0xFFu));
    }
    if (payload && len > 0) {
        const auto* b = static_cast<const uint8_t*>(payload);
        frame.insert(frame.end(), b, b + len);
    }
    return sendAllBytes(s, frame.data(), frame.size());
}

bool readWsClientFrame(WsTestSock s, uint8_t& outOpcode, std::string& outPayload) {
    outPayload.clear();
    uint8_t hdr[2]{};
    if (!recvExactBytes(s, hdr, 2)) return false;
    outOpcode = hdr[0] & 0x0Fu;
    const bool masked = (hdr[1] & 0x80u) != 0;
    uint64_t len = hdr[1] & 0x7Fu;
    if (len == 126u) {
        uint8_t ext[2]{};
        if (!recvExactBytes(s, ext, 2)) return false;
        len = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
    } else if (len == 127u) {
        uint8_t ext[8]{};
        if (!recvExactBytes(s, ext, 8)) return false;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | ext[i];
    }
    uint8_t mask[4]{};
    if (masked && !recvExactBytes(s, mask, 4)) return false;
    if (len > 4u * 1024u * 1024u) return false;
    outPayload.resize(static_cast<size_t>(len));
    if (len > 0 && !recvExactBytes(s, reinterpret_cast<uint8_t*>(outPayload.data()), static_cast<size_t>(len))) {
        return false;
    }
    if (masked) {
        for (size_t i = 0; i < outPayload.size(); ++i) {
            outPayload[i] = static_cast<char>(static_cast<uint8_t>(outPayload[i]) ^ mask[i & 3u]);
        }
    }
    return true;
}

void ensureTestWinsockInit() {
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
#endif
}

class LoopbackMockWsServer {
public:
    struct ClientConn {
        WsTestSock sock = kWsInvalidSock;
        std::string requestLine;
        std::string rawHeaders;
        bool sendText(const std::string& s) const { return sendWsServerFrame(sock, 0x1, s.data(), s.size(), true); }
        bool sendBinary(const std::string& s) const { return sendWsServerFrame(sock, 0x2, s.data(), s.size(), true); }
        bool sendClose(uint16_t code, const std::string& reason) const {
            std::string body;
            body.push_back(static_cast<char>((code >> 8) & 0xFFu));
            body.push_back(static_cast<char>(code & 0xFFu));
            body += reason;
            return sendWsServerFrame(sock, 0x8, body.data(), body.size(), true);
        }
        bool recvMsg(uint8_t& op, std::string& payload) const { return readWsClientFrame(sock, op, payload); }
    };

    using SessionHandler = std::function<void(const ClientConn&)>;

    ~LoopbackMockWsServer() { stop(); }

    bool start(SessionHandler handler) {
        ensureTestWinsockInit();
        handler_ = std::move(handler);
        listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock_ == kInvalidSocket) return false;
        int opt = 1;
        setsockopt(listenSock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listenSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closeWsTestSock(listenSock_);
            listenSock_ = kWsInvalidSock;
            return false;
        }
        if (listen(listenSock_, 8) != 0) {
            closeWsTestSock(listenSock_);
            listenSock_ = kWsInvalidSock;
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
        thr_ = std::thread([this]() { acceptLoop(); });
        return port_ > 0;
    }

    int port() const { return port_; }

    void stop() {
        stop_.store(true, std::memory_order_release);
        if (listenSock_ != kWsInvalidSock) {
            closeWsTestSock(listenSock_);
            listenSock_ = kWsInvalidSock;
        }
        if (thr_.joinable()) thr_.join();
    }

private:
    static constexpr WsTestSock kInvalidSocket = kWsInvalidSock;

    void acceptLoop() {
        while (!stop_.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listenSock_, &rfds);
            timeval tv{ 0, 50000 };
            int sel = select(static_cast<int>(listenSock_) + 1, &rfds, nullptr, nullptr, &tv);
            if (sel <= 0) continue;

            WsTestSock client = accept(listenSock_, nullptr, nullptr);
            if (client == kWsInvalidSock) continue;

            std::string req;
            char buf[2048];
            while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
                int r = recv(client, buf, sizeof(buf), 0);
                if (r <= 0) break;
                req.append(buf, static_cast<size_t>(r));
            }
            const size_t eol = req.find("\r\n");
            const std::string reqLine = (eol != std::string::npos) ? req.substr(0, eol) : req;

            std::string wsKey;
            const std::string lowReq = toLowerAscii(req);
            const size_t keyPos = lowReq.find("sec-websocket-key:");
            if (keyPos != std::string::npos) {
                size_t vStart = keyPos + 18;
                while (vStart < req.size() && (req[vStart] == ' ' || req[vStart] == '\t')) ++vStart;
                size_t vEnd = req.find("\r\n", vStart);
                wsKey = trimAscii(req.substr(vStart, vEnd - vStart));
            }

            if (!wsKey.empty()) {
                const std::string combined = wsKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
                uint8_t digest[20]{};
                computeSha1(reinterpret_cast<const uint8_t*>(combined.data()), combined.size(), digest);
                const std::string acceptVal = base64Encode(digest, 20);
                const std::string resp =
                    "HTTP/1.1 101 Switching Protocols\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: " + acceptVal + "\r\n\r\n";
                sendAllBytes(client, resp.data(), resp.size());

                ClientConn cc{ client, reqLine, req };
                if (handler_) handler_(cc);
            }
            closeWsTestSock(client);
        }
    }

    SessionHandler handler_;
    WsTestSock listenSock_ = kWsInvalidSock;
    int port_ = 0;
    std::atomic<bool> stop_{ false };
    std::thread thr_;
};

// Minimal loopback HTTP SSE mock server for testing concurrent CaptionTranslationPool.
class LoopbackMockTranslateServer {
public:
    ~LoopbackMockTranslateServer() { stop(); }

    bool start(int perRequestDelayMs) {
        ensureTestWinsockInit();
        delayMs_ = perRequestDelayMs;
        listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock_ == kWsInvalidSock) return false;
        int opt = 1;
        setsockopt(listenSock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listenSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listenSock_, 16) != 0) {
            closeWsTestSock(listenSock_);
            listenSock_ = kWsInvalidSock;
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
        thr_ = std::thread([this]() { acceptLoop(); });
        return port_ > 0;
    }

    int port() const { return port_; }
    int peakConcurrency() const { return peakConcurrent_.load(std::memory_order_acquire); }
    int totalServed() const { return totalServed_.load(std::memory_order_acquire); }

    void stop() {
        stop_.store(true, std::memory_order_release);
        if (listenSock_ != kWsInvalidSock) {
            closeWsTestSock(listenSock_);
            listenSock_ = kWsInvalidSock;
        }
        if (thr_.joinable()) thr_.join();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
        workers_.clear();
    }

private:
    void handleClient(WsTestSock client) {
        const int cur = ++curConcurrent_;
        int prevPeak = peakConcurrent_.load(std::memory_order_relaxed);
        while (cur > prevPeak && !peakConcurrent_.compare_exchange_weak(prevPeak, cur)) {}

        std::string req;
        char buf[4096];
        size_t hdrEnd = std::string::npos;
        size_t contentLen = 0;
        while (req.size() < 65536) {
            int r = recv(client, buf, sizeof(buf), 0);
            if (r <= 0) break;
            req.append(buf, static_cast<size_t>(r));
            if (hdrEnd == std::string::npos) {
                hdrEnd = req.find("\r\n\r\n");
                if (hdrEnd != std::string::npos) {
                    const std::string low = toLowerAscii(req.substr(0, hdrEnd));
                    const size_t cl = low.find("content-length:");
                    if (cl != std::string::npos) {
                        contentLen = static_cast<size_t>(std::strtoull(low.c_str() + cl + 15, nullptr, 10));
                    }
                }
            }
            if (hdrEnd != std::string::npos && req.size() >= hdrEnd + 4 + contentLen) break;
        }

        const std::string body = (hdrEnd != std::string::npos) ? req.substr(hdrEnd + 4) : std::string{};
        const bool returnFalseSame = (body.find("<draft>TRIGGER_FALSE_SAME</draft>") != std::string::npos);
        const bool returnKoEcho = (body.find("TRIGGER_KO_ECHO") != std::string::npos) &&
                                  (body.find("CRITICAL: Do NOT echo") == std::string::npos);
        std::string tag = "X";
        const size_t pSent = body.find("Sentence ");
        if (pSent != std::string::npos && pSent + 10 <= body.size()) {
            tag = body.substr(pSent + 9, 1);
        }

        if (delayMs_ > 0) platform::sleepMs(static_cast<uint32_t>(delayMs_));
        ++totalServed_;

        std::string sseBody;
        if (returnFalseSame) {
            sseBody = "data: {\"choices\":[{\"delta\":{\"content\":\"[SAME]\"}}]}\n\ndata: [DONE]\n\n";
        } else if (returnKoEcho) {
            // Simulates flash-lite echoing Korean Hangul ("아 이게 방송이") instead of translating to Chinese
            sseBody = "data: {\"choices\":[{\"delta\":{\"content\":\"\\uc544 \\uc774\\uac8c \\ubc29\\uc1a1\\uc774\"}}]}\n\ndata: [DONE]\n\n";
        } else {
            sseBody = "data: {\"choices\":[{\"delta\":{\"content\":\"\\u53e5\\u5b50" + tag + " \"}}]}\n\n"
                      "data: {\"choices\":[{\"delta\":{\"content\":\"\\u5df2\\u7ffb\\u8bd1\"}}]}\n\ndata: [DONE]\n\n";
        }
        const std::string resp =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n" + sseBody;
        sendAllBytes(client, resp.data(), resp.size());
        closeWsTestSock(client);
        --curConcurrent_;
    }

    void acceptLoop() {
        while (!stop_.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listenSock_, &rfds);
            timeval tv{ 0, 40000 };
            int sel = select(static_cast<int>(listenSock_) + 1, &rfds, nullptr, nullptr, &tv);
            if (sel <= 0) continue;
            WsTestSock c = accept(listenSock_, nullptr, nullptr);
            if (c == kWsInvalidSock) continue;
            workers_.emplace_back([this, c]() { handleClient(c); });
        }
    }

    WsTestSock listenSock_ = kWsInvalidSock;
    int port_ = 0;
    int delayMs_ = 120;
    std::atomic<bool> stop_{ false };
    std::atomic<int> curConcurrent_{ 0 };
    std::atomic<int> peakConcurrent_{ 0 };
    std::atomic<int> totalServed_{ 0 };
    std::thread thr_;
    std::vector<std::thread> workers_;
};

std::vector<int16_t> makeTestSpeechPcm16(size_t durationMs) {
    const size_t n = (kCaptionSampleRate * durationMs) / 1000;
    std::vector<int16_t> out(n);
    for (size_t i = 0; i < n; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kCaptionSampleRate);
        const float v = 0.28f * std::sin(2.0f * 3.14159265f * 480.0f * t);
        out[i] = static_cast<int16_t>(std::lround(v * 32767.0f));
    }
    return out;
}

} // namespace

void testRealtimeStreamingCaptionPipeline() {
    // 1) Pure protocol builders, parsers, and 16kHz -> 24kHz causal upsampler
    {
        EXPECT_EQ(buildGeminiLiveWsUrl("https://generativelanguage.googleapis.com/v1beta", "AIza-test_1"),
                  std::string("wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=AIza-test_1"));
        EXPECT_EQ(buildOpenAiRealtimeWsUrl("https://api.openai.com/v1/chat/completions"),
                  std::string("wss://api.openai.com/v1/realtime?intent=transcription"));

        JsonValue gSetup;
        EXPECT_TRUE(JsonValue::parse(buildGeminiLiveSetupJson("gemini-transcribe-live-1", true, false, "tok123"), gSetup));
        EXPECT_EQ(gSetup.get("setup").get("model").asString(), std::string("models/gemini-transcribe-live-1"));
        EXPECT_EQ(gSetup.get("setup").get("generationConfig").get("responseModalities").asArray()[0].asString(), std::string("TEXT"));
        EXPECT_EQ(gSetup.get("setup").get("sessionResumption").get("handle").asString(), std::string("tok123"));

        JsonValue oSetup;
        EXPECT_TRUE(JsonValue::parse(buildOpenAiRealtimeSetupJson("gpt-live-transcribe", false), oSetup));
        EXPECT_EQ(oSetup.get("type").asString(), std::string("session.update"));
        EXPECT_EQ(oSetup.get("session").get("type").asString(), std::string("transcription"));
        EXPECT_EQ(oSetup.get("session").get("audio").get("input").get("transcription").get("model").asString(),
                  std::string("gpt-live-transcribe"));
        EXPECT_TRUE(oSetup.get("session").get("audio").get("input").get("turn_detection").isNull());

        GeminiLiveServerEvent gev;
        EXPECT_TRUE(parseGeminiLiveServerMessage(
            "{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Hello world\"}},"
            "\"sessionResumptionUpdate\":{\"newHandle\":\"h99\",\"resumable\":true},"
            "\"goAway\":{\"timeLeft\":\"45s\"}}", gev));
        EXPECT_EQ(gev.interimText, std::string("Hello world"));
        EXPECT_EQ(gev.resumptionHandle, std::string("h99"));
        EXPECT_TRUE(gev.isGoAway && gev.goAwayTimeLeft == "45s");

        OpenAiRealtimeServerEvent oev;
        EXPECT_TRUE(parseOpenAiRealtimeServerMessage(
            "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"it1\",\"delta\":\"fast \"}", oev));
        EXPECT_EQ(oev.delta, std::string("fast "));

        Upsampler16kTo24k up;
        auto s16 = makeTestSpeechPcm16(100); // 1600 samples @ 16kHz -> 2400 samples @ 24kHz
        std::vector<int16_t> s24;
        up.process(s16.data(), s16.size(), s24);
        EXPECT_EQ(s24.size(), static_cast<size_t>(2400));
    }

    // 2) Streaming CaptionReconciler: sentence splitter, abbreviation safety, monologue peeling & out-of-order translation
    {
        auto sents = splitCaptionSentences("Dr. Smith visited the U.S. at 3.14 p.m. Then he spoke! Was it fast?");
        EXPECT_EQ(sents.size(), static_cast<size_t>(3));
        if (sents.size() == 3) {
            EXPECT_EQ(sents[0], std::string("Dr. Smith visited the U.S. at 3.14 p.m."));
            EXPECT_EQ(sents[1], std::string("Then he spoke!"));
            EXPECT_EQ(sents[2], std::string("Was it fast?"));
        }

        auto cjkSents = splitCaptionSentences("\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xAE\x8C\xE6\x88\x90\xE3\x80\x82\xE7\xAC\xAC\xE4\xBA\x8C\xE5\x8F\xA5\xE5\xBC\x80\xE5\xA7\x8B\xEF\xBC\x81");
        EXPECT_EQ(cjkSents.size(), static_cast<size_t>(2));

        CaptionReconciler rec;
        std::vector<RealtimeSegmentAction> acts;
        // Live interim word-by-word update
        EXPECT_TRUE(rec.applyRealtimeInterim("First sentence is", 1000, true, acts));
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(1));
        const uint64_t seg1Id = rec.segments()[0].id;

        // Non-stop monologue grows into 2 sentences -> peels sentence 1 as finalized & starts sentence 2 live!
        EXPECT_TRUE(rec.applyRealtimeInterim("First sentence is done. Second sentence is starting", 1400, true, acts));
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(rec.segments()[0].id, seg1Id); // Zero visual jump!
        EXPECT_EQ(rec.segments()[0].original, std::string("First sentence is done."));
        EXPECT_EQ(rec.segments()[1].original, std::string("Second sentence is starting"));
        EXPECT_EQ(acts.size(), static_cast<size_t>(2));
        EXPECT_TRUE(acts[0].isFinal && !acts[1].isFinal);

        // Final commit arrives with full utterance -> strips already-peeled sentence 1, commits sentence 2 cleanly!
        auto committed = rec.commitRealtimeFinal("First sentence is done. Second sentence is starting now.", 1900, true);
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(committed.size(), static_cast<size_t>(1));
        EXPECT_EQ(rec.segments()[1].original, std::string("Second sentence is starting now."));

        // Out-of-order translation completes on sentence 1 even after sentence 2 is already committed below it!
        EXPECT_TRUE(rec.updateSegmentTranslation(seg1Id, "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xAE\x8C\xE6\x88\x90\xE4\xBA\x86\xE3\x80\x82", true, 2000));
        EXPECT_EQ(rec.segments()[0].translation, std::string("\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE5\xAE\x8C\xE6\x88\x90\xE4\xBA\x86\xE3\x80\x82"));
        EXPECT_TRUE(!rec.segments()[0].streaming);

        // Live Gemini decoder tail-echo suppression: leaked suffix from previous turn must NOT pollute Turn N+1 interim!
        CaptionReconciler echoRec;
        echoRec.commitRealtimeFinal("The second sentence follows immediately without blocking.", 1000, true);
        EXPECT_TRUE(!echoRec.applyRealtimeInterim("follows immediately with", 1100, true, acts));
        EXPECT_EQ(echoRec.segments().size(), static_cast<size_t>(1));
        EXPECT_TRUE(echoRec.applyRealtimeInterim("follows immediately with our third sentence", 1200, true, acts));
        EXPECT_EQ(echoRec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(echoRec.segments()[1].original, std::string("our third sentence"));
        auto finEcho = echoRec.commitRealtimeFinal("Our third sentence verifies speed.", 1500, true);
        EXPECT_EQ(finEcho.size(), static_cast<size_t>(1));
        EXPECT_EQ(echoRec.segments()[1].original, std::string("Our third sentence verifies speed."));

        // Natural short phrase repetition ("Apple pie") must NOT be false-positive stripped!
        CaptionReconciler safeRec;
        safeRec.commitRealtimeFinal("I really like apple pie.", 1000, true);
        EXPECT_TRUE(safeRec.applyRealtimeInterim("Apple pie is my favorite", 1100, true, acts));
        EXPECT_EQ(safeRec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(safeRec.segments()[1].original, std::string("Apple pie is my favorite"));
    }

    // 3) Native platform::WebSocketClient full-duplex loopback test (text, binary, close status, instant close)
    {
        LoopbackMockWsServer srv;
        EXPECT_TRUE(srv.start([](const LoopbackMockWsServer::ClientConn& cc) {
            uint8_t op = 0;
            std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            cc.sendText("echo:" + msg);
            cc.sendBinary("bin:" + msg);
            cc.sendClose(1000, "done");
        }));

        std::mutex mu;
        std::condition_variable cv;
        std::string gotText, gotBin, gotReason;
        uint16_t gotCloseCode = 0;
        bool closed = false;

        platform::WebSocketClient ws;
        platform::WebSocketConnectOptions opts;
        opts.url = "ws://127.0.0.1:" + std::to_string(srv.port()) + "/test";
        platform::WebSocketCallbacks cbs;
        cbs.onTextMessage = [&](const std::string& t) {
            std::lock_guard<std::mutex> lk(mu);
            gotText = t;
            cv.notify_all();
        };
        cbs.onBinaryMessage = [&](const uint8_t* d, size_t n) {
            std::lock_guard<std::mutex> lk(mu);
            gotBin.assign(reinterpret_cast<const char*>(d), n);
            cv.notify_all();
        };
        cbs.onClosed = [&](uint16_t code, const std::string& reason) {
            std::lock_guard<std::mutex> lk(mu);
            gotCloseCode = code;
            gotReason = reason;
            closed = true;
            cv.notify_all();
        };

        std::string err;
        EXPECT_TRUE(ws.connect(opts, std::move(cbs), nullptr, err));
        EXPECT_TRUE(ws.sendText("hello-ws", err));
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::seconds(3), [&]() { return closed; });
        }
        ws.close();
        srv.stop();

        EXPECT_EQ(gotText, std::string("echo:hello-ws"));
        EXPECT_EQ(gotBin, std::string("bin:hello-ws"));
        EXPECT_EQ(gotCloseCode, static_cast<uint16_t>(1000));
        EXPECT_EQ(gotReason, std::string("done"));
    }

    // 4) RealtimeCaptionSession end-to-end against loopback Mock Gemini Live WebSocket server
    {
        std::atomic<int> receivedAudioFrames{ 0 };
        std::string capturedSetupModel;
        LoopbackMockWsServer gemSrv;
        EXPECT_TRUE(gemSrv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            uint8_t op = 0;
            std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            JsonValue setup;
            if (JsonValue::parse(msg, setup) && setup.has("setup")) {
                capturedSetupModel = setup.get("setup").get("model").asString();
            }
            cc.sendText("{\"setupComplete\":{}}");
            while (cc.recvMsg(op, msg)) {
                if (op == 0x8) break;
                JsonValue j;
                if (JsonValue::parse(msg, j) && j.get("realtimeInput").get("audio").isObject()) {
                    const int n = ++receivedAudioFrames;
                    if (n == 1) {
                        // Gemini Live often sends JSON inside binary frames — verify binary JSON handling too!
                        cc.sendBinary("{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"Streaming captions\"}}}");
                    } else if (n == 2) {
                        cc.sendText("{\"serverContent\":{\"inputTranscription\":{\"text\":\"Streaming captions work in milliseconds.\"}}}");
                    }
                }
            }
        }));

        std::mutex mu;
        std::condition_variable cv;
        std::string gotInterim, gotFinal;

        RealtimeCaptionSession rt;
        RealtimeSessionConfig rcfg;
        rcfg.kind = RealtimeStreamKind::GeminiLiveTranscribe;
        rcfg.endpoint = "http://127.0.0.1:" + std::to_string(gemSrv.port());
        rcfg.apiKey = "mock-key";

        RealtimeCaptionCallbacks rcbs;
        rcbs.onInterimTranscript = [&](const std::string& t) {
            std::lock_guard<std::mutex> lk(mu);
            gotInterim = t;
            cv.notify_all();
        };
        rcbs.onFinalTranscript = [&](const std::string& t) {
            std::lock_guard<std::mutex> lk(mu);
            gotFinal = t;
            cv.notify_all();
        };

        rt.start(rcfg, std::move(rcbs));
        // Wait briefly for mock WS connect + setupComplete, then feed 300ms of speech audio!
        const uint64_t waitConn0 = platform::monotonicMs();
        while (!rt.isConnected() && platform::monotonicMs() - waitConn0 < 2500ULL) platform::sleepMs(10);
        EXPECT_TRUE(rt.isConnected());

        auto speech300 = makeTestSpeechPcm16(300);
        rt.pushPcm16(speech300.data(), speech300.size());
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::seconds(3), [&]() { return !gotFinal.empty(); });
        }
        rt.stop();
        gemSrv.stop();

        EXPECT_EQ(capturedSetupModel, std::string("models/gemini-transcribe-live-1"));
        EXPECT_TRUE(receivedAudioFrames.load() >= 2);
        EXPECT_EQ(gotInterim, std::string("Streaming captions"));
        EXPECT_EQ(gotFinal, std::string("Streaming captions work in milliseconds."));
    }

    // 5) RealtimeCaptionSession end-to-end against loopback Mock OpenAI Realtime Transcription server
    {
        bool sawBetaHeader = false;
        std::string capturedOaiModel;
        LoopbackMockWsServer oaiSrv;
        EXPECT_TRUE(oaiSrv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            if (toLowerAscii(cc.rawHeaders).find("openai-beta:") != std::string::npos) sawBetaHeader = true;
            uint8_t op = 0;
            std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            JsonValue j;
            if (JsonValue::parse(msg, j) && j.get("type").asString() == "session.update") {
                capturedOaiModel = j.get("session").get("audio").get("input").get("transcription").get("model").asString();
                cc.sendText("{\"type\":\"session.updated\"}");
            }
            int appends = 0;
            while (cc.recvMsg(op, msg)) {
                if (op == 0x8) break;
                JsonValue m;
                if (JsonValue::parse(msg, m) && m.get("type").asString() == "input_audio_buffer.append") {
                    ++appends;
                    if (appends == 1) {
                        cc.sendText("{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"i1\",\"delta\":\"Live \"}");
                    } else if (appends == 2) {
                        cc.sendText("{\"type\":\"conversation.item.input_audio_transcription.completed\",\"item_id\":\"i1\",\"transcript\":\"Live OpenAI captions.\"}");
                    }
                }
            }
        }));

        std::mutex mu;
        std::condition_variable cv;
        std::string gotInterim, gotFinal;

        RealtimeCaptionSession rt;
        RealtimeSessionConfig rcfg;
        rcfg.kind = RealtimeStreamKind::OpenAiRealtimeTranscribe;
        rcfg.endpoint = "http://127.0.0.1:" + std::to_string(oaiSrv.port());
        rcfg.apiKey = "sk-mock";

        RealtimeCaptionCallbacks rcbs;
        rcbs.onInterimTranscript = [&](const std::string& t) {
            std::lock_guard<std::mutex> lk(mu);
            gotInterim = t;
            cv.notify_all();
        };
        rcbs.onFinalTranscript = [&](const std::string& t) {
            std::lock_guard<std::mutex> lk(mu);
            gotFinal = t;
            cv.notify_all();
        };

        rt.start(rcfg, std::move(rcbs));
        const uint64_t waitConn0 = platform::monotonicMs();
        while (!rt.isConnected() && platform::monotonicMs() - waitConn0 < 2500ULL) platform::sleepMs(10);
        EXPECT_TRUE(rt.isConnected());

        auto speech300 = makeTestSpeechPcm16(300);
        rt.pushPcm16(speech300.data(), speech300.size());
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::seconds(3), [&]() { return !gotFinal.empty(); });
        }
        rt.stop();
        oaiSrv.stop();

        EXPECT_TRUE(!sawBetaHeader); // GA Realtime API omits OpenAI-Beta header!
        EXPECT_EQ(capturedOaiModel, std::string("gpt-live-transcribe"));
        EXPECT_EQ(gotInterim, std::string("Live"));
        EXPECT_EQ(gotFinal, std::string("Live OpenAI captions."));
    }

    // 6) CaptionTranslationPool: 5 rapid sentences finish cleanly without blocking or dropping!
    {
        LoopbackMockTranslateServer trSrv;
        EXPECT_TRUE(trSrv.start(/*perRequestDelayMs=*/40));

        CaptionTranslationPool pool;
        AppConfig cfg;
        cfg.targetLanguage = "Simplified Chinese";

        std::mutex mu;
        std::condition_variable cv;
        std::unordered_map<uint64_t, std::string> finishedBySeg;

        CaptionTranslateCallbacks tcbs;
        tcbs.onFinished = [&](uint64_t, uint64_t segId, bool ok, const std::string& trans, bool, const std::string&) {
            std::lock_guard<std::mutex> lk(mu);
            if (ok) finishedBySeg[segId] = trans;
            cv.notify_all();
        };
        pool.configure(cfg, std::move(tcbs));
        pool.resetSession(1);

        CaptionTranslateTarget tgt;
        tgt.endpoint = "http://127.0.0.1:" + std::to_string(trSrv.port()) + "/v1/chat/completions";
        tgt.model = "mock-fast";
        tgt.targetLanguage = "Simplified Chinese";

        for (uint64_t i = 1; i <= 5; ++i) {
            CaptionTranslateJob job;
            job.segId = i;
            job.sessionGen = 1;
            job.originalText = "Sentence " + std::to_string(i) + " spoken rapidly in real time.";
            job.isFinal = true;
            job.target = tgt;
            pool.submit(std::move(job));
        }

        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::seconds(5), [&]() { return finishedBySeg.size() == 5; });
        }
        EXPECT_EQ(finishedBySeg.size(), static_cast<size_t>(5));
        for (uint64_t i = 1; i <= 5; ++i) {
            EXPECT_TRUE(!finishedBySeg[i].empty());
        }

        // Pure target-language (Chinese) job must skip translation cleanly (never flip to English!)
        {
            std::unique_lock<std::mutex> lk(mu);
            finishedBySeg.clear();
        }
        CaptionTranslateJob zhJob;
        zhJob.segId = 99;
        zhJob.sessionGen = 1;
        zhJob.originalText = "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE4\xB8\x80\xE8\xB5\xB7\xE6\xB5\x8B\xE8\xAF\x95\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xE3\x80\x82";
        zhJob.isFinal = true;
        zhJob.target = tgt;
        pool.submit(std::move(zhJob));
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::seconds(2), [&]() { return finishedBySeg.count(99) > 0; });
        }
        EXPECT_TRUE(finishedBySeg.count(99) > 0);
        EXPECT_TRUE(finishedBySeg[99].empty());

        trSrv.stop();
    }

    // 7) Long-running monologue auto-correction invariance (ZERO flush / ZERO duplicate re-translation!)
    {
        CaptionReconciler mono;
        std::vector<RealtimeSegmentAction> acts;

        // 5 completed sentences + 6th active tail inside one long continuous monologue
        EXPECT_TRUE(mono.applyRealtimeInterim(
            "Hola amigos, vamos a probar esto. La segunda frase sigue bien. "
            "La tercera llega sin pausas. La cuarta funciona rapido. "
            "La quinta casi termina. La sexta esta", 1000, true, acts));
        EXPECT_EQ(mono.segments().size(), static_cast<size_t>(6));
        for (size_t i = 0; i < 5; ++i) {
            mono.updateSegmentTranslation(mono.segments()[i].id, "ZH_" + std::to_string(i + 1), true, 1100);
        }

        // Now Gemini auto-corrects 1 char in Sentence 1 ("vamos" -> "íbamos") + casing while continuing Sentence 6!
        // Must update slot 0 IN PLACE, NEVER duplicate all 6 rows, and NEVER flush translations 1..5!
        EXPECT_TRUE(mono.applyRealtimeInterim(
            "Hola amigos, \xC3\xAD""bamos a probar esto. La segunda frase sigue bien. "
            "La tercera llega sin pausas. La cuarta funciona rapido. "
            "La quinta casi termina. La sexta esta terminando", 1400, true, acts));
        EXPECT_EQ(mono.segments().size(), static_cast<size_t>(6));
        for (size_t i = 0; i < 5; ++i) {
            EXPECT_EQ(mono.segments()[i].translation, std::string("ZH_" + std::to_string(i + 1)));
        }

        // Final commit arrives -> must ONLY dispatch Sentence 6 (not re-translate Sentences 1..5!)
        auto finActs = mono.commitRealtimeFinal(
            "Hola amigos, \xC3\xAD""bamos a probar esto. La segunda frase sigue bien. "
            "La tercera llega sin pausas. La cuarta funciona rapido. "
            "La quinta casi termina. La sexta esta terminando ahora.", 1800, true);
        EXPECT_EQ(mono.segments().size(), static_cast<size_t>(6));
        EXPECT_EQ(finActs.size(), static_cast<size_t>(1));
        if (!finActs.empty()) {
            EXPECT_EQ(finActs[0].segId, mono.segments()[5].id);
        }

        // Reconnect replay duplicate guard: server replaying last committed sentence creates 0 duplicates
        auto dupActs = mono.commitRealtimeFinal("La sexta esta terminando ahora.", 2000, true);
        EXPECT_TRUE(dupActs.empty());
        EXPECT_EQ(mono.segments().size(), static_cast<size_t>(6));

        // 7b) Punctuation shift (period -> comma merge) AND sliding-window head drop NEVER shift/delete committed rows!
        {
            CaptionReconciler punc;
            std::vector<RealtimeSegmentAction> pActs;
            EXPECT_TRUE(punc.applyRealtimeInterim(
                "Hola amigos, vamos a probar esto. La segunda frase sigue bien. Tercera frase", 1000, true, pActs));
            EXPECT_EQ(punc.segments().size(), static_cast<size_t>(3));
            const uint64_t id1 = punc.segments()[0].id;
            const uint64_t id2 = punc.segments()[1].id;
            const uint64_t id3 = punc.segments()[2].id;
            punc.updateSegmentTranslation(id1, "ZH_1", true, 1050);
            punc.updateSegmentTranslation(id2, "ZH_2", true, 1060);

            // Gemini merges S1 + S2 with a comma AND edits "vamos" -> "íbamos": committed rows 1 & 2 stay IMMUTABLE!
            EXPECT_TRUE(punc.applyRealtimeInterim(
                "Hola amigos, \xC3\xAD""bamos a probar esto, la segunda frase sigue bien. Tercera frase sigue", 1200, true, pActs));
            EXPECT_EQ(punc.segments().size(), static_cast<size_t>(3));
            EXPECT_EQ(punc.segments()[0].id, id1);
            EXPECT_EQ(punc.segments()[1].id, id2);
            EXPECT_EQ(punc.segments()[2].id, id3);
            EXPECT_EQ(punc.segments()[0].translation, std::string("ZH_1"));
            EXPECT_EQ(punc.segments()[1].translation, std::string("ZH_2"));
            EXPECT_EQ(punc.segments()[2].original, std::string("Tercera frase sigue"));

            // Transient truncated glitch sending only S1 must NOT wipe S2 or S3!
            EXPECT_TRUE(!punc.applyRealtimeInterim("Hola amigos, vamos a probar esto.", 1300, true, pActs));
            EXPECT_EQ(punc.segments().size(), static_cast<size_t>(3));

            // Sliding-window head drop: Gemini drops S1 and emits "La segunda frase sigue bien. Tercera frase acaba. Cuarta empieza"
            EXPECT_TRUE(punc.applyRealtimeInterim(
                "La segunda frase sigue bien. Tercera frase acaba. Cuarta empieza", 1500, true, pActs));
            EXPECT_EQ(punc.segments().size(), static_cast<size_t>(4));
            EXPECT_EQ(punc.segments()[0].id, id1);
            EXPECT_EQ(punc.segments()[1].id, id2);
            EXPECT_EQ(punc.segments()[2].id, id3);
            EXPECT_EQ(punc.segments()[2].original, std::string("Tercera frase acaba."));
            EXPECT_EQ(punc.segments()[3].original, std::string("Cuarta empieza"));
        }

        // 7c) Long unpunctuated run-on clause auto-peeling creates clean new lines automatically!
        {
            CaptionReconciler runon;
            std::vector<RealtimeSegmentAction> rActs;
            EXPECT_TRUE(runon.applyRealtimeInterim(
                "When a podcast speaker talks very quickly for a long time without stopping, "
                "new clauses should automatically flow onto a fresh line below", 1000, true, rActs));
            EXPECT_EQ(runon.segments().size(), static_cast<size_t>(2));
            const uint64_t headId = runon.segments()[0].id;
            const std::string headOrig = runon.segments()[0].original;
            // Continuing the run-on speech keeps the peeled head clause 100% immutable and extends only row 2!
            EXPECT_TRUE(runon.applyRealtimeInterim(
                "When a podcast speaker talks very quickly for a long time without stopping, "
                "new clauses should automatically flow onto a fresh line below smoothly", 1300, true, rActs));
            EXPECT_EQ(runon.segments().size(), static_cast<size_t>(2));
            EXPECT_EQ(runon.segments()[0].id, headId);
            EXPECT_EQ(runon.segments()[0].original, headOrig);
        }

        // 7d) No-wipe streaming translation hold: shorter rephrased partial must NEVER erase an already-shown translation!
        {
            CaptionReconciler trRec;
            std::vector<RealtimeSegmentAction> tActs;
            trRec.applyRealtimeInterim("Today we are testing smooth streaming subtitles", 1000, true, tActs);
            const uint64_t sid = trRec.segments()[0].id;
            // First streaming translation populates immediately
            EXPECT_TRUE(trRec.updateSegmentTranslation(sid, "\xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE6\xAD\xA3\xE5\x9C\xA8\xE6\xB5\x8B\xE8\xAF\x95\xE5\xAD\x97\xE5\xB9\x95", false, 1100));
            const std::string shownFirst = trRec.segments()[0].translation;
            // Revised translation starts streaming with different wording ("我们今天") shorter than shown -> HELD STEADY!
            EXPECT_TRUE(!trRec.updateSegmentTranslation(sid, "\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9", false, 1200));
            EXPECT_EQ(trRec.segments()[0].translation, shownFirst);
            // Prefix extension longer than shown -> streams immediately!
            EXPECT_TRUE(trRec.updateSegmentTranslation(sid, shownFirst + "\xE7\x9A\x84\xE6\xB5\x81\xE7\x95\x85\xE5\xBA\xA6", false, 1300));
            // Final translation always commits cleanly
            EXPECT_TRUE(trRec.updateSegmentTranslation(sid, "\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE6\xAD\xA3\xE5\x9C\xA8\xE6\xB5\x8B\xE8\xAF\x95\xE6\xB5\x81\xE7\x95\x85\xE7\x9A\x84\xE5\xAE\x9E\xE6\x97\xB6\xE5\xAD\x97\xE5\xB9\x95\xE3\x80\x82", true, 1500));
        }

        // Session boundary sealing cleanly closes an unfinalized interim turn without losing text
        EXPECT_TRUE(mono.applyRealtimeInterim("A fresh sentence before disconnect", 2200, true, acts));
        EXPECT_EQ(mono.segments().size(), static_cast<size_t>(7));
        auto sealed = mono.sealOpenRealtimeTurn(2300, true);
        EXPECT_EQ(sealed.size(), static_cast<size_t>(1));
        EXPECT_EQ(sealed[0].original, std::string("A fresh sentence before disconnect"));
    }

    // 8) Mixed-language target intention detector (translate foreign + mixed; skip pure target language!)
    {
        EXPECT_TRUE(captionTextAlreadyPureTargetLang(
            "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE7\x9C\x9F\xE4\xB8\x8D\xE9\x94\x99\xE3\x80\x82",
            "Simplified Chinese"));
        EXPECT_TRUE(captionTextAlreadyPureTargetLang(
            "\xE8\xBF\x99\xE4\xB8\xAA API \xE5\x9C\xA8 GitHub \xE4\xB8\x8A\xE5\xBE\x88\xE7\x81\xAB\xE3\x80\x82",
            "Simplified Chinese"));
        // Pure Spanish -> MUST translate into Chinese
        EXPECT_TRUE(!captionTextAlreadyPureTargetLang("Hola amigos, \xC2\xBF""c\xC3\xB3mo est\xC3\xA1n hoy?", "Simplified Chinese"));
        // Mixed Spanish + Chinese -> MUST translate Spanish parts into Chinese!
        EXPECT_TRUE(!captionTextAlreadyPureTargetLang(
            "Hola amigos, \xE4\xBB\x8A\xE5\xA4\xA9\xE6\x88\x91\xE4\xBB\xAC\xE6\x9D\xA5\xE7\x9C\x8B el proyecto.",
            "Simplified Chinese"));
        EXPECT_TRUE(!captionTextAlreadyPureTargetLang(
            "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE4\xB8\x8D\xE9\x94\x99\xEF\xBC\x8C""pero no tengo tiempo.",
            "Simplified Chinese"));
        EXPECT_TRUE(isSameLanguageCaptionSentinel("[SAME]"));
        EXPECT_TRUE(!isSameLanguageCaptionSentinel("\xE4\xBD\xA0\xE5\xA5\xBD"));
    }

    // 9) VSync CaptionTextAnimator: smooth forward reveal, fast backspace-and-retype auto-correction,
    //    large-rephrase atomic swap, and focus cursor lifecycle
    {
        ui::CaptionTextAnimator::LineState ls;
        ls.shown = "Welcome to the Live";
        ls.target = "Welcome to the live streaming";
        int erasingFrames = 0;
        bool sawRetypingCorrect = false;
        bool reachedDivergence = false;
        for (int frame = 0; frame < 120 && ls.shown != ls.target; ++frame) {
            ui::CaptionTextAnimator::advanceLine(ls, 1.0f / 120.0f, false);
            if (ls.erasing) ++erasingFrames;
            if (!ls.erasing && ls.retyping) sawRetypingCorrect = true;
            if (ls.shown == "Welcome to the ") reachedDivergence = true;
        }
        EXPECT_TRUE(erasingFrames >= 4); // Must be visibly animated across multiple frames, never instant 1-frame pop!
        EXPECT_TRUE(sawRetypingCorrect);
        EXPECT_TRUE(reachedDivergence);
        EXPECT_EQ(ls.shown, std::string("Welcome to the live streaming"));
        EXPECT_TRUE(!ls.erasing && !ls.retyping);

        // 9b) Continuous line-break carry-over transfer: peeled trailing words move directly onto row 2
        //     without fake backspacing on row 1 or re-typing from scratch on row 2!
        {
            ui::CaptionTextAnimator carryAnim;
            std::vector<CaptionSegment> cSegs;
            cSegs.push_back(CaptionSegment{ 1, "When a speaker talks very quickly, new clauses keep", "", true, false, 100 });
            carryAnim.syncFromSegments(cSegs, /*snapImmediate=*/true);
            EXPECT_EQ(carryAnim.displayedOriginal(cSegs[0]), cSegs[0].original);

            // Now line break peels "new clauses keep" onto brand-new segment 2 while streaming "flowing"!
            cSegs[0].original = "When a speaker talks very quickly,";
            cSegs[0].streaming = false;
            cSegs.push_back(CaptionSegment{ 2, "new clauses keep flowing", "", true, false, 200 });
            carryAnim.syncFromSegments(cSegs, /*snapImmediate=*/false);

            // Row 1 trimmed cleanly (no fake backspace); row 2 ALREADY shows carried prefix immediately!
            EXPECT_EQ(carryAnim.displayedOriginal(cSegs[0]), std::string("When a speaker talks very quickly,"));
            EXPECT_TRUE(!carryAnim.isSegmentCorrecting(1, false));
            EXPECT_EQ(carryAnim.displayedOriginal(cSegs[1]), std::string("new clauses keep"));
            const auto* tr = carryAnim.findTransferForTarget(2);
            EXPECT_TRUE(tr != nullptr && tr->fromSegId == 1 && tr->fromSplitUtf8Byte >= 34);
            EXPECT_TRUE(carryAnim.hasActiveMotion(true));

            // Advance 300ms: spatial transfer completes cleanly and row 2 finishes streaming "flowing"
            for (int f = 0; f < 36; ++f) carryAnim.tick(1.0f / 120.0f, true);
            EXPECT_TRUE(carryAnim.findTransferForTarget(2) == nullptr);
            EXPECT_EQ(carryAnim.displayedOriginal(cSegs[1]), std::string("new clauses keep flowing"));
        }

        // Huge full-sentence rephrase swaps atomically instead of erasing 30+ chars
        ui::CaptionTextAnimator::LineState big;
        big.shown = "Completely different original wording across a very long subtitle sentence.";
        big.target = "Brand new refined phrasing expressing the real meaning cleanly.";
        EXPECT_TRUE(ui::CaptionTextAnimator::advanceLine(big, 1.0f / 60.0f, true));
        EXPECT_EQ(big.shown, big.target);
        EXPECT_TRUE(!big.erasing);

        // Multi-segment concurrent animation + independent Source & Translation focus cursors
        ui::CaptionTextAnimator anim;
        std::vector<CaptionSegment> segs;
        segs.push_back(CaptionSegment{ 1, "First sentence.", "", false, false, 100 });
        segs.push_back(CaptionSegment{ 2, "Second live line", "", true, false, 200 });
        anim.syncFromSegments(segs, /*snapImmediate=*/false);
        EXPECT_TRUE(anim.hasActiveMotion(true));
        for (int f = 0; f < 10; ++f) anim.tick(1.0f / 60.0f, true);
        // Before any translation arrives, ONLY the Source cursor is active on seg 2!
        EXPECT_EQ(anim.sourceCursor().segId, static_cast<uint64_t>(2));
        EXPECT_TRUE(anim.sourceCursor().alpha > 0.5f);
        EXPECT_EQ(anim.translationCursor().segId, static_cast<uint64_t>(0));
        EXPECT_TRUE(anim.translationCursor().alpha < 0.05f);

        // Late SSE translation arrives on already-finalized row 1 -> animates smoothly concurrently!
        // Source cursor stays on seg 2 while Translation cursor independently tracks seg 1!
        segs[0].translation = "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE8\xAF\x9D\xE7\xBF\xBB\xE8\xAF\x91\xE3\x80\x82";
        anim.syncFromSegments(segs, false);
        EXPECT_TRUE(anim.isLineAnimating(1, true));
        for (int f = 0; f < 5; ++f) anim.tick(1.0f / 60.0f, true);
        EXPECT_EQ(anim.sourceCursor().segId, static_cast<uint64_t>(2));
        EXPECT_EQ(anim.translationCursor().segId, static_cast<uint64_t>(1));
        EXPECT_TRUE(anim.translationCursor().alpha > 0.4f);

        for (int f = 0; f < 120; ++f) anim.tick(1.0f / 60.0f, true);
        EXPECT_EQ(anim.displayedTranslation(segs[0]), segs[0].translation);
        EXPECT_TRUE(anim.sourceCursor().alpha > 0.7f);
        EXPECT_TRUE(anim.translationCursor().alpha > 0.7f);

        // Independent auto-correction flag: correcting translation ONLY flags translationCursor().correcting!
        segs[0].translation = "\xE7\xAC\xAC\xE4\xB8\x80\xE5\x8F\xA5\xE8\xAF\x9D\xE6\xA0\xA1\xE6\xAD\xA3\xE3\x80\x82";
        anim.syncFromSegments(segs, false);
        anim.tick(1.0f / 60.0f, true);
        EXPECT_TRUE(anim.translationCursor().correcting);
        EXPECT_TRUE(!anim.sourceCursor().correcting);

        // Once tail finishes and hold timer expires, both cursors smoothly fade to 0 and motion stops
        segs[1].streaming = false;
        anim.syncFromSegments(segs, false);
        for (int f = 0; f < 240; ++f) anim.tick(1.0f / 60.0f, true);
        EXPECT_TRUE(anim.sourceCursor().alpha < 0.05f);
        EXPECT_TRUE(anim.translationCursor().alpha < 0.05f);
        EXPECT_TRUE(!anim.hasActiveMotion(true));
    }

    // 10) Linguistic run-on line break scorer avoids dangling articles/prepositions and prefers conjunctions
    {
        CaptionReconciler ling;
        std::vector<RealtimeSegmentAction> lActs;
        // Unpunctuated 24+ word stream with a clear "because" clause boundary near word 12
        EXPECT_TRUE(ling.applyRealtimeInterim(
            "Engineers design low latency streaming pipelines carefully for the desktop "
            "because responsive captions feel much smoother during fast technical discussions",
            1000, true, lActs));
        EXPECT_EQ(ling.segments().size(), static_cast<size_t>(2));
        // Row 2 should start cleanly with "because", and row 1 must NOT end with dangling "the"/"for"!
        EXPECT_TRUE(ling.segments()[1].original.rfind("because ", 0) == 0);
        EXPECT_TRUE(ling.segments()[0].original.find("desktop") != std::string::npos);
    }

    // 11) Zero-cost final deduplication & in-flight speculative-to-final promotion
    {
        LoopbackMockTranslateServer mockDedup;
        EXPECT_TRUE(mockDedup.start(80));
        CaptionTranslationPool dpool;
        std::mutex dmu;
        std::condition_variable dcv;
        int finCount = 0;
        int finalFlagCount = 0;
        std::unordered_map<uint64_t, std::string> finTrans;

        CaptionTranslateCallbacks dcbs;
        dcbs.onFinished = [&](uint64_t, uint64_t segId, bool ok, const std::string& tr, bool isFinal, const std::string&) {
            std::lock_guard<std::mutex> lk(dmu);
            if (ok) {
                ++finCount;
                if (isFinal) ++finalFlagCount;
                finTrans[segId] = tr;
            }
            dcv.notify_all();
        };
        AppConfig dcfg;
        dpool.configure(dcfg, std::move(dcbs));
        dpool.resetSession(1);

        CaptionTranslateTarget dtgt;
        dtgt.endpoint = "http://127.0.0.1:" + std::to_string(mockDedup.port()) + "/v1/chat/completions";
        dtgt.model = "mock-fast";
        dtgt.targetLanguage = "Simplified Chinese";

        // Case A: completed speculative -> identical normalized FINAL (trailing '.') reuses cache (0 extra HTTP calls!)
        dpool.submit(CaptionTranslateJob{ 10, 1, "Sentence 1 hello world", "", "", false, dtgt });
        {
            std::unique_lock<std::mutex> lk(dmu);
            dcv.wait_for(lk, std::chrono::seconds(5), [&]() { return finCount >= 1; });
        }
        EXPECT_EQ(mockDedup.totalServed(), 1);
        dpool.submit(CaptionTranslateJob{ 10, 1, "Sentence 1 hello world.", "", "", true, dtgt });
        {
            std::unique_lock<std::mutex> lk(dmu);
            dcv.wait_for(lk, std::chrono::seconds(5), [&]() { return finalFlagCount >= 1; });
        }
        EXPECT_EQ(mockDedup.totalServed(), 1); // ZERO extra API calls!
        EXPECT_TRUE(!finTrans[10].empty());

        // Case B: in-flight speculative -> identical normalized FINAL promotes in-place (1 total HTTP call!)
        dpool.submit(CaptionTranslateJob{ 11, 1, "Sentence 2 live promo", "", "", false, dtgt });
        platform::sleepMs(15);
        dpool.submit(CaptionTranslateJob{ 11, 1, "Sentence 2 live promo!", "", "", true, dtgt });
        {
            std::unique_lock<std::mutex> lk(dmu);
            dcv.wait_for(lk, std::chrono::seconds(5), [&]() { return finalFlagCount >= 2; });
        }
        EXPECT_EQ(mockDedup.totalServed(), 2); // Only 1 call for seg 10 + 1 call for seg 11!
        EXPECT_TRUE(!finTrans[11].empty());

        // Case C: spurious [SAME] on foreign English text with <draft> MUST be rejected & retried without <draft>!
        EXPECT_TRUE(!captionTextCanPlausiblyBeTargetLang("Sentence 3 pure English clause.", "Simplified Chinese"));
        EXPECT_TRUE(captionTextCanPlausiblyBeTargetLang("\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE5\xBE\x88\xE5\xA5\xBD", "Simplified Chinese"));
        dpool.submit(CaptionTranslateJob{ 12, 1, "Sentence 3 pure English clause.", "", "TRIGGER_FALSE_SAME", true, dtgt });
        {
            std::unique_lock<std::mutex> lk(dmu);
            dcv.wait_for(lk, std::chrono::seconds(5), [&]() { return finalFlagCount >= 3; });
        }
        EXPECT_TRUE(!finTrans[12].empty()); // Never wiped to empty!
        EXPECT_EQ(mockDedup.totalServed(), 4); // 1 rejected [SAME] + 1 clean retry without <draft>!
        mockDedup.stop();
    }

    // 12) Peeling a long run-on clause keeps existing translation on screen while omitting oversized <draft>
    {
        CaptionReconciler peelDraft;
        std::vector<RealtimeSegmentAction> acts;
        EXPECT_TRUE(peelDraft.applyRealtimeInterim(
            "When a speaker talks very quickly for a long time without stopping, new clauses", 1000, true, acts));
        EXPECT_EQ(peelDraft.segments().size(), static_cast<size_t>(1));
        const uint64_t sid = peelDraft.segments()[0].id;
        EXPECT_TRUE(peelDraft.updateSegmentTranslation(sid, "OVERSIZED_MULTI_CLAUSE_DRAFT", false, 1100));
        // Now enough words arrive to trigger run-on peel -> row 1 keeps visible translation, but action omits oversized draft!
        EXPECT_TRUE(peelDraft.applyRealtimeInterim(
            "When a speaker talks very quickly for a long time without stopping, new clauses keep flowing nicely", 1300, true, acts));
        EXPECT_EQ(peelDraft.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(peelDraft.segments()[0].translation, std::string("OVERSIZED_MULTI_CLAUSE_DRAFT"));
        bool sawCleanFinalForHead = false;
        for (const auto& a : acts) {
            if (a.segId == sid && a.isFinal) {
                EXPECT_TRUE(a.existingTranslation.empty());
                sawCleanFinalForHead = true;
            }
        }
        EXPECT_TRUE(sawCleanFinalForHead);
    }

    // 13) General LaTeX math + Markdown -> clean plain Unicode subtitle sanitizer (streaming & final)
    {
        // Exact user screenshot sentences with inline $\pi r^2$ and $\pi$
        EXPECT_EQ(
            normalizeCaptionRichText("\xE5\x85\xB6\xE9\x9D\xA2\xE7\xA7\xAF $\\pi r^2$ \xE5\xB0\xB1\xE7\xAD\x89\xE4\xBA\x8E $\\pi$\xEF\xBC\x8C"),
            std::string("\xE5\x85\xB6\xE9\x9D\xA2\xE7\xA7\xAF \xCF\x80 r\xC2\xB2 \xE5\xB0\xB1\xE7\xAD\x89\xE4\xBA\x8E \xCF\x80\xEF\xBC\x8C"));
        EXPECT_EQ(
            normalizeCaptionRichText("\xE8\xBF\x99\xE6\x84\x8F\xE5\x91\xB3\xE7\x9D\x80\xE8\xBF\x99\xE4\xB8\xA4\xE8\x80\x85\xE7\x9A\x84\xE6\xAF\x94\xE5\x80\xBC\xE5\xB0\xB1\xE6\x98\xAF $\\pi$ \xE9\x99\xA4\xE4\xBB\xA5 12 \xE7\x9A\x84\xE5\xB9\xB3\xE6\x96\xB9\xE6\xA0\xB9\xE3\x80\x82"),
            std::string("\xE8\xBF\x99\xE6\x84\x8F\xE5\x91\xB3\xE7\x9D\x80\xE8\xBF\x99\xE4\xB8\xA4\xE8\x80\x85\xE7\x9A\x84\xE6\xAF\x94\xE5\x80\xBC\xE5\xB0\xB1\xE6\x98\xAF \xCF\x80 \xE9\x99\xA4\xE4\xBB\xA5 12 \xE7\x9A\x84\xE5\xB9\xB3\xE6\x96\xB9\xE6\xA0\xB9\xE3\x80\x82"));

        // Fractions, roots, subscripts, negative exponents, degrees, relations, \(...\) and bare commands
        EXPECT_EQ(normalizeCaptionRichText("$\\frac{\\pi}{\\sqrt{12}} \\approx 0.907$"),
                  std::string("\xCF\x80/\xE2\x88\x9A" "12 \xE2\x89\x88 0.907"));
        EXPECT_EQ(normalizeCaptionRichText("$x_i + 10^{-3} \\le 90^\\circ$"),
                  std::string("x\xE1\xB5\xA2 + 10\xE2\x81\xBB\xC2\xB3 \xE2\x89\xA4 90\xC2\xB0"));
        EXPECT_EQ(normalizeCaptionRichText("Angle \\(a^2 + b^2 = c^2\\) holds."),
                  std::string("Angle a\xC2\xB2 + b\xC2\xB2 = c\xC2\xB2 holds."));
        EXPECT_EQ(normalizeCaptionRichText("Value \\pi \\times 2"),
                  std::string("Value \xCF\x80 \xC3\x97 2"));

        // Markdown stripping (bold, italic, inline code, strike, links, headings)
        EXPECT_EQ(normalizeCaptionRichText("## **Important**: use `printf` for *fast* ~~old~~ [docs](https://example.com)."),
                  std::string("Important: use printf for fast old docs."));

        // Safety: preserve currency, snake_case, spaced multiplication, and Windows paths!
        EXPECT_EQ(normalizeCaptionRichText("It costs $100, or between $5 to $10 for my_var_name."),
                  std::string("It costs $100, or between $5 to $10 for my_var_name."));
        EXPECT_EQ(normalizeCaptionRichText("Compute 2 * 3 = 6 in C:\\Users\\pi"),
                  std::string("Compute 2 * 3 = 6 in C:\\Users\\pi"));

        // Streaming partial flicker suppression: no raw $, \p, or ** flashes mid-stream!
        EXPECT_EQ(normalizeCaptionRichText("Area $", true), std::string("Area"));
        EXPECT_EQ(normalizeCaptionRichText("Area $\\p", true), std::string("Area"));
        EXPECT_EQ(normalizeCaptionRichText("Area $\\pi r^2", true), std::string("Area \xCF\x80 r\xC2\xB2"));
        EXPECT_EQ(normalizeCaptionRichText("Hello **wor", true), std::string("Hello wor"));

        // Integrated into sanitizeCaptionTranscript() for ASR originals too!
        EXPECT_EQ(sanitizeCaptionTranscript("Area is $\\pi r^2$ and **clean**."),
                  std::string("Area is \xCF\x80 r\xC2\xB2 and clean."));

        // Locked unlock hover-reveal zone sits at top-left and generously encloses unlockPillDip
        ui::CaptionToolbarMeasure tm;
        const auto ch = ui::computeCaptionChromeLayout(680.0f, 180.0f, 17, true, false, tm);
        EXPECT_TRUE(ch.unlockPillDip.left < 20.0f);
        EXPECT_TRUE(ch.unlockRevealZoneDip.right > ch.unlockPillDip.right);
        EXPECT_TRUE(ch.unlockRevealZoneDip.bottom > ch.unlockPillDip.bottom);
        EXPECT_TRUE(ch.unlockRevealZoneDip.contains(
            (ch.unlockPillDip.left + ch.unlockPillDip.right) * 0.5f,
            (ch.unlockPillDip.top + ch.unlockPillDip.bottom) * 0.5f));
    }

    // 14) Disjoint new utterance after long active tail is NEVER blocked by anti-flicker guard;
    //     genuine same-prefix truncation flicker IS still suppressed!
    {
        CaptionReconciler rec;
        std::vector<RealtimeSegmentAction> acts;
        EXPECT_TRUE(rec.applyRealtimeInterim(
            "The area of the circle equals pi times radius squared", 1000, true, acts));
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(1));
        const uint64_t seg1 = rec.segments()[0].id;
        // Same-prefix transient truncation flicker -> suppressed cleanly
        EXPECT_TRUE(!rec.applyRealtimeInterim("The area of", 1100, true, acts));
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(1));
        // Brand-new disjoint utterance (e.g., silent server turn rollover) -> NEVER blocked!
        EXPECT_TRUE(rec.applyRealtimeInterim("Now look at this", 1300, true, acts));
        EXPECT_EQ(rec.segments().size(), static_cast<size_t>(2));
        EXPECT_EQ(rec.segments()[0].id, seg1);
        EXPECT_EQ(rec.segments()[1].original, std::string("Now look at this"));
        bool finalizedOld = false, startedNew = false;
        for (const auto& a : acts) {
            if (a.segId == seg1 && a.isFinal) finalizedOld = true;
            if (a.segId == rec.segments()[1].id && !a.isFinal) startedNew = true;
        }
        EXPECT_TRUE(finalizedOld && startedNew);

        // TranslationOnly sameLanguage contract: pending foreign row has sameLanguage=false;
        // confirmed same-language clear sets sameLanguage=true; translation update resets it to false.
        EXPECT_TRUE(!rec.segments()[1].sameLanguage);
        rec.clearSegmentTranslationAndFinish(rec.segments()[1].id);
        EXPECT_TRUE(rec.segments()[1].sameLanguage);
        rec.updateSegmentTranslation(seg1, "\xE5\x9C\x86\xE7\x9A\x84\xE9\x9D\xA2\xE7\xA7\xAF", true, 1400);
        EXPECT_TRUE(!rec.segments()[0].sameLanguage);
    }

    // 15) RealtimeCaptionSession::setPaused(true/false) closes WebSocket cleanly while paused
    //     (no idle reconnects, drops paused audio) and opens a fresh zero-lag socket on resume!
    {
        std::atomic<int> connCount{ 0 };
        std::atomic<int> conn2AudioFrames{ 0 };
        std::atomic<bool> conn2SawResumptionHandle{ false };
        LoopbackMockWsServer pauseSrv;
        EXPECT_TRUE(pauseSrv.start([&](const LoopbackMockWsServer::ClientConn& cc) {
            const int cid = ++connCount;
            uint8_t op = 0;
            std::string msg;
            if (!cc.recvMsg(op, msg)) return;
            if (cid == 2 && msg.find("stale_handle_123") != std::string::npos) {
                conn2SawResumptionHandle.store(true, std::memory_order_release);
            }
            cc.sendText("{\"setupComplete\":{}}");
            cc.sendText("{\"sessionResumptionUpdate\":{\"newHandle\":\"stale_handle_123\",\"resumable\":true}}");
            while (cc.recvMsg(op, msg)) {
                if (op == 0x8) break;
                JsonValue j;
                if (JsonValue::parse(msg, j) && j.get("realtimeInput").get("audio").isObject()) {
                    if (cid == 2) ++conn2AudioFrames;
                    cc.sendText("{\"serverContent\":{\"interimInputTranscription\":{\"text\":\"resumed speech\"}}}");
                }
            }
        }));

        std::atomic<int> interimCount{ 0 };
        RealtimeSessionConfig pcfg;
        pcfg.kind = RealtimeStreamKind::GeminiLiveTranscribe;
        pcfg.endpoint = "http://127.0.0.1:" + std::to_string(pauseSrv.port()) + "/v1beta";
        pcfg.apiKey = "test-key";
        RealtimeCaptionCallbacks pcbs;
        pcbs.onInterimTranscript = [&](const std::string&) { ++interimCount; };

        RealtimeCaptionSession psess;
        psess.start(pcfg, std::move(pcbs));
        for (int i = 0; i < 60 && !psess.isConnected(); ++i) platform::sleepMs(25);
        EXPECT_TRUE(psess.isConnected());
        EXPECT_EQ(connCount.load(), 1);

        auto speech = makeTestSpeechPcm16(200);
        psess.pushPcm16(speech.data(), speech.size());
        platform::sleepMs(150);

        // Pause: WebSocket must close cleanly and stay disconnected (no spurious reconnects!)
        psess.setPaused(true);
        for (int i = 0; i < 60 && psess.isConnected(); ++i) platform::sleepMs(25);
        EXPECT_TRUE(!psess.isConnected());
        psess.pushPcm16(speech.data(), speech.size()); // Must be ignored while paused
        platform::sleepMs(200);
        EXPECT_EQ(connCount.load(), 1);

        // Resume: opens a BRAND-NEW connection #2 with NO stale resumptionHandle, streams immediately!
        psess.setPaused(false);
        for (int i = 0; i < 80 && !psess.isConnected(); ++i) platform::sleepMs(25);
        EXPECT_TRUE(psess.isConnected());
        EXPECT_EQ(connCount.load(), 2);
        EXPECT_TRUE(!conn2SawResumptionHandle.load());
        psess.pushPcm16(speech.data(), speech.size());
        for (int i = 0; i < 60 && conn2AudioFrames.load() < 1; ++i) platform::sleepMs(25);
        EXPECT_TRUE(conn2AudioFrames.load() >= 1);

        psess.stop();
        pauseSrv.stop();
    }

    // 16) Untranslated source-language echo guard (e.g. Korean colloquial fragments echoed as Hangul
    //     when target is Chinese) suppresses partial echoes AND retries cleanly on fallback model!
    {
        // Exact & near-identical Hangul echoes from real Korean livestream captions -> MUST be flagged!
        EXPECT_TRUE(isUntranslatedCaptionEcho(
            "\xED\x95\xA9\xEB\x8B\x88\xEB\x8B\xA4.",                 // 합니다.
            "\xED\x95\xA9\xEB\x8B\x88\xEB\x8B\xA4.",                 // 합니다.
            "Simplified Chinese"));
        EXPECT_TRUE(isUntranslatedCaptionEcho(
            "\xEC\x95\x84 \xEC\x9D\xB4\xEA\xB2\x8C \xEB\xB0\xA9\xEC\x86\xA1\xEC\x9D\xB4", // 아 이게 방송이
            "\xEC\x95\x84 \xEC\x9D\xB4\xEA\xB2\x8C \xEB\xB0\xA9\xEC\x86\xA1\xEC\x9D\xB4",
            "Simplified Chinese"));
        // Even 1-character variant (하 -> 아) in source script with 0 CJK -> MUST still be flagged!
        EXPECT_TRUE(isUntranslatedCaptionEcho(
            "\xED\x95\x98 \xEC\xA0\x9C\xEA\xB0\x80 \xEB\x98\x90 \xEC\x95\x88 \xEC\xBC\x9C\xEB\x8B\xA4 \xEB\xB3\xB4\xEB\x8B\x88\xEA\xB9\x8C",
            "\xEC\x95\x84 \xEC\xA0\x9C\xEA\xB0\x80 \xEB\x98\x90 \xEC\x95\x88 \xEC\xBC\x9C\xEB\x8B\xA4 \xEB\xB3\xB4\xEB\x8B\x88\xEA\xB9\x8C",
            "Simplified Chinese"));
        // English verbatim echo for Chinese target -> flagged
        EXPECT_TRUE(isUntranslatedCaptionEcho("Hello world", "Hello world", "Simplified Chinese"));
        // Valid Chinese translation, pure numbers, and already-target text -> NEVER flagged!
        EXPECT_TRUE(!isUntranslatedCaptionEcho(
            "\xEC\x95\x88\xEB\x85\x95\xED\x95\x98\xEC\x84\xB8\xEC\x9A\x94.", // 안녕하세요.
            "\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA5\xBD\xE3\x80\x82",             // 大家好。
            "Simplified Chinese"));
        EXPECT_TRUE(!isUntranslatedCaptionEcho("0.907", "0.907", "Simplified Chinese"));
        EXPECT_TRUE(!isUntranslatedCaptionEcho(
            "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE5\xBE\x88\xE5\xA5\xBD",
            "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE5\xBE\x88\xE5\xA5\xBD",
            "Simplified Chinese"));

        // Live CaptionTranslationPool check: Korean echo partial MUST NOT leak to UI, and pool retries cleanly!
        LoopbackMockTranslateServer mockEcho;
        EXPECT_TRUE(mockEcho.start(10));
        CaptionTranslationPool epool;
        std::mutex emu;
        std::condition_variable ecv;
        bool sawEchoPartial = false;
        bool done = false;
        bool finalOk = false;
        std::string finalTr;

        CaptionTranslateCallbacks ecbs;
        ecbs.onPartial = [&](uint64_t, uint64_t, const std::string& partial, bool) {
            std::lock_guard<std::mutex> lk(emu);
            // Any Hangul partial leaked to UI would fail this check!
            if (partial.find("\xEC\x95\x84") != std::string::npos) sawEchoPartial = true;
        };
        ecbs.onFinished = [&](uint64_t, uint64_t, bool ok, const std::string& tr, bool isFinal, const std::string&) {
            std::lock_guard<std::mutex> lk(emu);
            if (isFinal) {
                done = true;
                finalOk = ok;
                finalTr = tr;
                ecv.notify_all();
            }
        };
        AppConfig ecfg;
        epool.configure(ecfg, std::move(ecbs));
        epool.resetSession(1);

        CaptionTranslateTarget etgt;
        etgt.endpoint = "http://127.0.0.1:" + std::to_string(mockEcho.port()) + "/v1/chat/completions";
        etgt.model = "mock-flash-lite";
        etgt.fallbackModel = "mock-flash";
        etgt.targetLanguage = "Simplified Chinese";

        epool.submit(CaptionTranslateJob{
            77, 1,
            "\xEC\x95\x84 \xEC\x9D\xB4\xEA\xB2\x8C \xEB\xB0\xA9\xEC\x86\xA1\xEC\x9D\xB4 TRIGGER_KO_ECHO",
            "", "", true, etgt
        });
        {
            std::unique_lock<std::mutex> lk(emu);
            ecv.wait_for(lk, std::chrono::seconds(5), [&]() { return done; });
        }
        EXPECT_TRUE(done && finalOk);
        EXPECT_TRUE(!sawEchoPartial);
        EXPECT_TRUE(finalTr.find("\xE5\xB7\xB2\xE7\xBF\xBB\xE8\xAF\x91") != std::string::npos); // 已翻译
        EXPECT_EQ(mockEcho.totalServed(), 2); // 1 rejected Korean echo + 1 clean retry!
        mockEcho.stop();
    }
}
