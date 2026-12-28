#pragma once

#include "common/json_lite.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hoverdict::test_mock {

// Deterministic barrier for pausing an in-flight mock HTTP/WS request without sleepMs races.
class RequestGate {
public:
    ~RequestGate() { release(); }

    void enter() {
        std::unique_lock<std::mutex> lk(mu_);
        ++entered_;
        cv_.notify_all();
        cv_.wait(lk, [&]() { return released_; });
    }

    bool waitEntered(int minEntered = 1, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                            [&]() { return entered_ >= minEntered; });
    }

    void release() {
        std::lock_guard<std::mutex> lk(mu_);
        released_ = true;
        cv_.notify_all();
    }

    void reset() {
        std::lock_guard<std::mutex> lk(mu_);
        entered_ = 0;
        released_ = false;
    }

    int enteredCount() const {
        std::lock_guard<std::mutex> lk(mu_);
        return entered_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    int entered_ = 0;
    bool released_ = false;
};

struct RecordedHttpRequest {
    size_t seq = 0;
    std::string method;
    std::string path;
    std::string rawHeaders;
    std::unordered_map<std::string, std::string> headersLower;
    std::string body;

    JsonValue json() const {
        JsonValue j;
        JsonValue::parse(body, j);
        return j;
    }

    std::string header(const std::string& lowerKey) const {
        auto it = headersLower.find(lowerKey);
        return (it != headersLower.end()) ? it->second : std::string();
    }
};

enum class FaultAction {
    None = 0,
    TcpResetBeforeHeaders,
    HoldHeadersUntilCancelled,
    DropMidStream
};

struct MockHttpReply {
    int status = 200;
    std::string contentType = "application/json";
    std::vector<std::pair<std::string, std::string>> extraHeaders;
    std::string body;
    std::vector<std::string> chunks;       // Sent via HTTP/1.1 Transfer-Encoding: chunked when non-empty
    int preHeaderDelayMs = 0;              // Interruptible via server stop or client close
    int interChunkDelayMs = 0;             // Default 0ms (zero artificial sleep tax)
    FaultAction fault = FaultAction::None;

    static MockHttpReply json(int statusCode, std::string jsonBody) {
        MockHttpReply r;
        r.status = statusCode;
        r.contentType = "application/json";
        r.body = std::move(jsonBody);
        return r;
    }

    static MockHttpReply text(int statusCode, std::string plainBody) {
        MockHttpReply r;
        r.status = statusCode;
        r.contentType = "text/plain; charset=utf-8";
        r.body = std::move(plainBody);
        return r;
    }

    static MockHttpReply binary(int statusCode, std::string mime, std::string rawBytes) {
        MockHttpReply r;
        r.status = statusCode;
        r.contentType = std::move(mime);
        r.body = std::move(rawBytes);
        return r;
    }

    static MockHttpReply sse(const std::vector<std::string>& dataPayloads, bool appendDone = true) {
        MockHttpReply r;
        r.status = 200;
        r.contentType = "text/event-stream";
        for (const auto& p : dataPayloads) r.chunks.push_back("data: " + p + "\n\n");
        if (appendDone) r.chunks.push_back("data: [DONE]\n\n");
        return r;
    }

    static MockHttpReply rawChunks(std::string mime, std::vector<std::string> rawPieces, int statusCode = 200) {
        MockHttpReply r;
        r.status = statusCode;
        r.contentType = std::move(mime);
        r.chunks = std::move(rawPieces);
        return r;
    }

    static MockHttpReply ndjson(const std::vector<std::string>& jsonLines) {
        MockHttpReply r;
        r.status = 200;
        r.contentType = "application/x-ndjson";
        for (const auto& l : jsonLines) r.chunks.push_back(l + "\n");
        return r;
    }

    static MockHttpReply tcpReset() {
        MockHttpReply r;
        r.fault = FaultAction::TcpResetBeforeHeaders;
        return r;
    }

    static MockHttpReply holdUntilCancel() {
        MockHttpReply r;
        r.fault = FaultAction::HoldHeadersUntilCancelled;
        return r;
    }
};

struct MockServerOptions {
    bool ipv6 = false;
    bool concurrent = true;
    bool keepAlive = false;
};

class TestHttpMockServer {
public:
    using Handler = std::function<MockHttpReply(const RecordedHttpRequest&)>;

    explicit TestHttpMockServer(MockServerOptions opts = {});
    ~TestHttpMockServer();

    TestHttpMockServer(const TestHttpMockServer&) = delete;
    TestHttpMockServer& operator=(const TestHttpMockServer&) = delete;

    bool start(Handler handler);
    void setHandler(Handler handler);
    void stop();

    int port() const;
    std::string baseUrl() const;

    void clearHistory();
    size_t requestCount() const;
    size_t requestCountForPath(const std::string& pathSubstr) const;
    int peakConcurrency() const;
    std::vector<RecordedHttpRequest> requests() const;
    RecordedHttpRequest lastRequest() const;
    bool waitForRequests(size_t minCount, int timeoutMs = 3000) const;
    bool waitForPathRequests(const std::string& pathSubstr, size_t minCount, int timeoutMs = 3000) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Shared RFC 6455 loopback WebSocket mock server with deterministic connection & wire-audio barriers.
class LoopbackMockWsServer {
public:
    struct ClientConn {
        int connId = 0;
        intptr_t nativeHandle = -1;
        std::string requestLine;
        std::string rawHeaders;

        bool sendText(const std::string& s) const;
        bool sendBinary(const void* data, size_t len) const;
        bool sendBinary(const std::string& s) const { return sendBinary(s.data(), s.size()); }
        bool sendClose(uint16_t code, const std::string& reason = "") const;
        bool recvMsg(uint8_t& outOpcode, std::string& outPayload) const;
        void closeTcp() const;
    };

    using SessionHandler = std::function<void(const ClientConn&)>;
    // Return 101 to proceed with WebSocket upgrade; return HTTP error code (e.g. 403, 502) to reject upgrade.
    using HandshakeFilter = std::function<int(const std::string& reqLine, const std::string& rawHeaders, std::string& outRejectBody)>;

    LoopbackMockWsServer();
    ~LoopbackMockWsServer();

    LoopbackMockWsServer(const LoopbackMockWsServer&) = delete;
    LoopbackMockWsServer& operator=(const LoopbackMockWsServer&) = delete;

    bool start(SessionHandler handler, HandshakeFilter filter = {});
    void stop();

    int port() const;
    std::string httpBaseUrl() const;
    std::string wsBaseUrl() const;

    int connCount() const;
    bool waitForConnCount(int minConns, int timeoutMs = 3000) const;

    void recordClientAudio(int connId, int peakAbs = 0);
    int clientAudioChunks(int connId) const;
    bool waitForClientAudio(int connId, int minChunks = 1, int timeoutMs = 3000) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// RFC 4648 Base64 decoder & Gemini Live `realtimeInput.audio.data` PCM16 wire inspector.
std::vector<uint8_t> decodeTestBase64(const std::string& b64);
bool decodeGeminiWireAudioChunk(const JsonValue& msgJson,
                                std::vector<int16_t>& outSamples,
                                int& outPeakAbs);

// Synthetic 16 kHz PCM16 test generators (voiced speech vs low-frequency 50 Hz BGM bed).
std::vector<int16_t> makeVoicedSpeechPcm16(int durationMs, float amplitude = 0.28f, int sampleRate = 16000);
std::vector<int16_t> makeLowFreqBgmPcm16(int durationMs, int peak = 1800, int sampleRate = 16000);

} // namespace hoverdict::test_mock
