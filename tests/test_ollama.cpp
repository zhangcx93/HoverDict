#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "audio/tts_cloud.h"
#include "audio/tts_local.h"
#include "caption/caption_client.h"
#include "caption/local_speech_stream.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "platform/platform.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using TestSocket = SOCKET;
constexpr TestSocket kInvalidSocket = INVALID_SOCKET;
inline void closeTestSocket(TestSocket s) { closesocket(s); }
using SockLenT = int;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using TestSocket = int;
constexpr TestSocket kInvalidSocket = -1;
inline void closeTestSocket(TestSocket s) { close(s); }
using SockLenT = socklen_t;
#endif

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::ai_detail;

namespace {

struct MockHttpRequest {
    std::string method;
    std::string path;
    std::string body;
};

struct MockHttpResponse {
    int status = 200;
    std::string contentType = "application/json";
    std::string body;
    std::vector<std::string> streamChunks; // If non-empty, sent chunk-by-chunk with tiny delay
    bool resetConnection = false;          // Abruptly close socket without response (simulates stale keep-alive reset)
    int delayBeforeHeadersMs = 0;          // Simulate slow server TTFB after full request has been received
};

// Lightweight loopback HTTP/1.1 test server (supports IPv4 127.0.0.1 or IPv6 [::1]).
class LoopbackMockServer {
public:
    using Handler = std::function<MockHttpResponse(const MockHttpRequest&)>;

    explicit LoopbackMockServer(bool ipv6 = false, bool concurrent = false)
        : ipv6_(ipv6), concurrent_(concurrent) {}
    ~LoopbackMockServer() { stop(); }

    bool start(Handler h) {
#ifdef _WIN32
        static std::once_flag wsaOnce;
        std::call_once(wsaOnce, []() {
            WSADATA wsa{};
            WSAStartup(MAKEWORD(2, 2), &wsa);
        });
#endif

        handler_ = std::move(h);
        listenSock_ = socket(ipv6_ ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock_ == kInvalidSocket) return false;

        if (ipv6_) {
            int v6only = 1;
            setsockopt(listenSock_, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
            sockaddr_in6 addr{};
            addr.sin6_family = AF_INET6;
            addr.sin6_addr = in6addr_loopback;
            addr.sin6_port = 0;
            if (bind(listenSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                closeTestSocket(listenSock_); listenSock_ = kInvalidSocket; return false;
            }
            SockLenT len = sizeof(addr);
            getsockname(listenSock_, reinterpret_cast<sockaddr*>(&addr), &len);
            port_ = ntohs(addr.sin6_port);
        } else {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            if (bind(listenSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                closeTestSocket(listenSock_); listenSock_ = kInvalidSocket; return false;
            }
            SockLenT len = sizeof(addr);
            getsockname(listenSock_, reinterpret_cast<sockaddr*>(&addr), &len);
            port_ = ntohs(addr.sin_port);
        }

        if (listen(listenSock_, 16) != 0) {
            closeTestSocket(listenSock_); listenSock_ = kInvalidSocket; return false;
        }

        running_.store(true, std::memory_order_release);
        thread_ = std::thread([this]() { serveLoop(); });
        return true;
    }

    void stop() {
        running_.store(false, std::memory_order_release);
        if (listenSock_ != kInvalidSocket) {
            closeTestSocket(listenSock_);
            listenSock_ = kInvalidSocket;
        }
        if (thread_.joinable()) thread_.join();
        for (auto& ct : clientThreads_) {
            if (ct.joinable()) ct.join();
        }
        clientThreads_.clear();
    }

    int port() const { return port_; }
    std::string baseUrl() const {
        return (ipv6_ ? "http://[::1]:" : "http://127.0.0.1:") + std::to_string(port_);
    }

private:
    static bool sendAll(TestSocket s, const char* data, size_t len) {
        size_t sent = 0;
        int sendFlags = 0;
#ifdef MSG_NOSIGNAL
        sendFlags |= MSG_NOSIGNAL;
#endif
        while (sent < len) {
            auto n = send(s, data + sent, static_cast<int>(len - sent), sendFlags);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    static bool readHttpRequest(TestSocket s, MockHttpRequest& out) {
        std::string buf;
        char tmp[4096];
        size_t headerEnd = std::string::npos;
        while (headerEnd == std::string::npos) {
            int n = recv(s, tmp, sizeof(tmp), 0);
            if (n <= 0) return false;
            buf.append(tmp, static_cast<size_t>(n));
            headerEnd = buf.find("\r\n\r\n");
            if (buf.size() > 2 * 1024 * 1024) return false;
        }
        std::string hdrs = buf.substr(0, headerEnd);
        size_t firstLineEnd = hdrs.find("\r\n");
        std::string reqLine = (firstLineEnd == std::string::npos) ? hdrs : hdrs.substr(0, firstLineEnd);
        size_t sp1 = reqLine.find(' ');
        size_t sp2 = (sp1 != std::string::npos) ? reqLine.find(' ', sp1 + 1) : std::string::npos;
        if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
        out.method = reqLine.substr(0, sp1);
        out.path = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);

        size_t contentLen = 0;
        std::string lowHdrs = toLowerAscii(hdrs);
        size_t clPos = lowHdrs.find("content-length:");
        if (clPos != std::string::npos) {
            size_t vStart = clPos + 15;
            while (vStart < lowHdrs.size() && (lowHdrs[vStart] == ' ' || lowHdrs[vStart] == '\t')) ++vStart;
            contentLen = static_cast<size_t>(std::strtoull(lowHdrs.c_str() + vStart, nullptr, 10));
        }

        out.body = buf.substr(headerEnd + 4);
        while (out.body.size() < contentLen) {
            int n = recv(s, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            out.body.append(tmp, static_cast<size_t>(n));
        }
        if (out.body.size() > contentLen) out.body.resize(contentLen);
        return true;
    }

    void handleClient(TestSocket cli) {
#ifdef _WIN32
        DWORD tv = 1500;
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
#ifdef SO_NOSIGPIPE
        int noSigPipe = 1;
        setsockopt(cli, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif
        timeval tv{ 1, 500000 };
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#endif
        while (running_.load(std::memory_order_acquire)) {
            MockHttpRequest req;
            if (!readHttpRequest(cli, req)) break;
            MockHttpResponse resp = handler_ ? handler_(req) : MockHttpResponse{ 404, "text/plain", "not found" };
            if (resp.resetConnection) {
                linger lg{ 1, 0 }; // Send TCP RST immediately
                setsockopt(cli, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&lg), sizeof(lg));
                break;
            }
            if (resp.delayBeforeHeadersMs > 0) {
                const uint64_t wakeAt = platform::monotonicMs() + static_cast<uint64_t>(resp.delayBeforeHeadersMs);
                while (running_.load(std::memory_order_acquire) && platform::monotonicMs() < wakeAt) {
                    platform::sleepMs(15);
                }
                if (!running_.load(std::memory_order_acquire)) break;
            }
            const char* reason = (resp.status == 200) ? "OK" : (resp.status == 400 ? "Bad Request"
                                : (resp.status == 404 ? "Not Found" : (resp.status == 405 ? "Method Not Allowed" : "Error")));
            if (!resp.streamChunks.empty()) {
                std::ostringstream oss;
                oss << "HTTP/1.1 " << resp.status << " " << reason << "\r\n"
                    << "Content-Type: " << resp.contentType << "\r\n"
                    << "Transfer-Encoding: chunked\r\n"
                    << "Connection: close\r\n\r\n";
                std::string head = oss.str();
                if (!sendAll(cli, head.data(), head.size())) break;
                for (const auto& ch : resp.streamChunks) {
                    char hexBuf[32];
                    snprintf(hexBuf, sizeof(hexBuf), "%zx\r\n", ch.size());
                    std::string frame = std::string(hexBuf) + ch + "\r\n";
                    if (!sendAll(cli, frame.data(), frame.size())) break;
                    platform::sleepMs(5);
                }
                sendAll(cli, "0\r\n\r\n", 5);
                break;
            } else {
                std::ostringstream oss;
                oss << "HTTP/1.1 " << resp.status << " " << reason << "\r\n"
                    << "Content-Type: " << resp.contentType << "\r\n"
                    << "Content-Length: " << resp.body.size() << "\r\n"
                    << "Connection: " << (concurrent_ ? "close" : "keep-alive") << "\r\n\r\n"
                    << resp.body;
                std::string raw = oss.str();
                if (!sendAll(cli, raw.data(), raw.size())) break;
                if (concurrent_) break;
            }
        }
        closeTestSocket(cli);
    }

    void serveLoop() {
        while (running_.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listenSock_, &rfds);
            timeval tv{ 0, 50000 }; // 50ms poll
            int nfds =
#ifdef _WIN32
                0;
#else
                static_cast<int>(listenSock_) + 1;
#endif
            int r = select(nfds, &rfds, nullptr, nullptr, &tv);
            if (r <= 0) continue;
            TestSocket cli = accept(listenSock_, nullptr, nullptr);
            if (cli == kInvalidSocket) break;
            if (concurrent_) {
                clientThreads_.emplace_back([this, cli]() { handleClient(cli); });
            } else {
                handleClient(cli);
            }
        }
    }

    bool ipv6_ = false;
    bool concurrent_ = false;
    TestSocket listenSock_ = kInvalidSocket;
    int port_ = 0;
    std::atomic<bool> running_{ false };
    Handler handler_;
    std::thread thread_;
    std::vector<std::thread> clientThreads_;
};

} // namespace

void testOllamaLocalEndToEnd() {
    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();

    // =========================================================================
    // 1. Pure unit tests: URL normalization, connector detection, model matching, BOM & provider precedence
    // =========================================================================
    {
        EXPECT_EQ(normalizeEndpointUrl("127.0.0.1:11434"), std::string("http://127.0.0.1:11434"));
        EXPECT_EQ(normalizeEndpointUrl("http://0.0.0.0:11434/"), std::string("http://127.0.0.1:11434"));
        EXPECT_EQ(normalizeEndpointUrl("http://localhost:11434/v1/"), std::string("http://localhost:11434/v1"));

        EXPECT_EQ(buildOllamaNativeUrl("http://127.0.0.1:11434"), std::string("http://127.0.0.1:11434/api/chat"));
        EXPECT_EQ(buildOllamaNativeUrl("http://127.0.0.1:11434/v1"), std::string("http://127.0.0.1:11434/api/chat"));
        EXPECT_EQ(buildOllamaNativeUrl("http://127.0.0.1:11434/v1/chat/completions"), std::string("http://127.0.0.1:11434/api/chat"));
        EXPECT_EQ(buildOllamaNativeUrl("http://127.0.0.1:11434/api/generate"), std::string("http://127.0.0.1:11434/api/chat"));
        EXPECT_EQ(buildOllamaNativeUrl("http://0.0.0.0:11434/v1/"), std::string("http://127.0.0.1:11434/api/chat"));
        EXPECT_EQ(buildOllamaNativeUrl("http://[::1]:11434/v1/chat/completions"), std::string("http://[::1]:11434/api/chat"));
        EXPECT_EQ(buildOllamaNativeUrl("http://192.168.1.50:11434"), std::string("http://192.168.1.50:11434/api/chat"));

        EXPECT_EQ(normalizeOpenAiChatUrl("http://127.0.0.1:1234"), std::string("http://127.0.0.1:1234/v1/chat/completions"));
        EXPECT_EQ(normalizeOpenAiChatUrl("http://127.0.0.1:1234/v1"), std::string("http://127.0.0.1:1234/v1/chat/completions"));
        EXPECT_EQ(normalizeOpenAiChatUrl("http://127.0.0.1:1234/v1/"), std::string("http://127.0.0.1:1234/v1/chat/completions"));
        EXPECT_EQ(normalizeOpenAiChatUrl("http://127.0.0.1:1234/v1/chat/completions"), std::string("http://127.0.0.1:1234/v1/chat/completions"));

        EXPECT_TRUE(detectCloudConnector("http://127.0.0.1:11434/v1/chat/completions") == CloudConnectorKind::OllamaNative);
        EXPECT_TRUE(detectCloudConnector("http://127.0.0.1:11434") == CloudConnectorKind::OllamaNative);
        EXPECT_TRUE(detectCloudConnector("http://localhost:11434/v1") == CloudConnectorKind::OllamaNative);
        EXPECT_TRUE(detectCloudConnector("http://127.0.0.1:11435/api/chat") == CloudConnectorKind::OllamaNative);
        EXPECT_TRUE(detectCloudConnector("http://192.168.1.50:11434/v1/chat/completions") == CloudConnectorKind::OllamaNative);
        EXPECT_TRUE(detectCloudConnector("http://127.0.0.1:1234/v1/chat/completions") == CloudConnectorKind::GenericOpenAi);
        EXPECT_EQ(inferExternalServerLabel("http://127.0.0.1:11435/api/chat"), std::string("Ollama"));

        EXPECT_TRUE(ollamaModelNameMatches("qwen3:latest", "qwen3"));
        EXPECT_TRUE(ollamaModelNameMatches("qwen3", "qwen3:latest"));
        EXPECT_TRUE(ollamaModelNameMatches("library/qwen2.5vl:3b", "Qwen2.5VL:3b"));
        EXPECT_TRUE(!ollamaModelNameMatches("qwen3:8b", "qwen3:4b"));
        EXPECT_TRUE(!ollamaModelNameMatches("qwen3:8b", "qwen3"));

        // UTF-8 BOM JSON parsing + explicit provider precedence over stale legacy mode + "ollama" alias
        std::wstring bomCfgPath = tempTestDirW() + L"hoverdict_ollama_bom_cfg.json";
        {
            std::ofstream f(fsPathFromWide(bomCfgPath), std::ios::binary | std::ios::trunc);
            f << "\xEF\xBB\xBF"
              << R"({"ai":{"enabled":true,"provider":"ollama","mode":"openai_api","external_endpoint":"http://127.0.0.1:11434/v1/chat/completions","external_model":"qwen3.5:4b","external_translate_endpoint":"http://127.0.0.1:11435/v1/chat/completions","external_translate_model":"qwen3.5:4b"}})";
        }
        AppConfig bomCfg;
        EXPECT_TRUE(loadConfig(bomCfgPath, bomCfg));
        EXPECT_TRUE(bomCfg.ai.effectiveProvider() == AiProvider::ExternalLocal);
        EXPECT_TRUE(bomCfg.ai.effectiveIsSplit());
        EXPECT_EQ(bomCfg.ai.effectivePrimaryModel(), std::string("qwen3.5:4b"));
        bomCfg.ai.mode = "off"; // Stale legacy mode must NOT override explicit provider="external_local"
        EXPECT_TRUE(bomCfg.ai.effectiveProvider() == AiProvider::ExternalLocal);
        removeFileIfExistsW(bomCfgPath);

        // Native Ollama NDJSON streaming unit test (mid-line split, thinking ignored, inline <think> stripped, usage, error)
        {
            SseDeltaExtractor nd(CloudConnectorKind::OllamaNative);
            std::string out;
            auto onTxt = [&](const std::string& d) { out += d; };
            std::string c1 =
                "{\"model\":\"qwen3.5:4b\",\"message\":{\"role\":\"assistant\",\"content\":\"\",\"thinking\":\"secret\"},\"done\":false}\n"
                "{\"model\":\"qwen3.5:4b\",\"message\":{\"role\":\"assistant\",\"content\":\"<think>hid\"},\"done\":false}\n"
                "{\"model\":\"qwen3.5:4b\",\"message\":{\"role\":\"assistant\",\"content\":\"den</think> \xE4\xBD\xA0";
            std::string c2 =
                "\xE5\xA5\xBD\"},\"done\":false}\n"
                "{\"model\":\"qwen3.5:4b\",\"message\":{\"role\":\"assistant\",\"content\":\"\xE4\xB8\x96\xE7\x95\x8C\"},\"done\":true,\"prompt_eval_count\":91,\"eval_count\":12}\n";
            nd.feed(c1.data(), c1.size(), onTxt);
            nd.feed(c2.data(), c2.size(), onTxt);
            nd.finish(onTxt);
            EXPECT_EQ(out, std::string("\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C"));
            EXPECT_EQ(nd.usageSummary(), std::string("in=91 out=12"));
            EXPECT_TRUE(nd.streamError().empty());
        }
        {
            SseDeltaExtractor ndErr(CloudConnectorKind::OllamaNative);
            std::string out;
            std::string errLine = "{\"error\":\"model runner crashed\"}\n";
            ndErr.feed(errLine.data(), errLine.size(), [&](const std::string& d) { out += d; });
            ndErr.finish([&](const std::string& d) { out += d; });
            EXPECT_TRUE(out.empty());
            EXPECT_EQ(ndErr.streamError(), std::string("model runner crashed"));
        }
    }

    // =========================================================================
    // 2. Live Mock Ollama Server (IPv4): Probe, Thinking+Vision, Non-Thinking VLM,
    //    Text-Only Auto-Detect, Split Mode, NDJSON Streaming, Test Connection, Reset Retry
    // =========================================================================
    std::mutex stateMu;
    bool emptyTagsMode = false;
    bool legacyNoCapsMode = false;
    bool rejectObjFormat = false;
    bool forceThinkingBudgetExhaust = false;
    bool streamMidError = false;
    bool dropNextConnectionOnce = false;
    int chatCallCount = 0;
    int lastShowCalls = 0;
    bool sawNativeApiChat = false;
    bool sawThinkFalse = false;
    bool sawSchemaFormat = false;
    bool sawRawBase64Image = false;
    std::vector<std::string> lastRequestedModels;

    LoopbackMockServer ollamaSrv(false);
    bool ollamaStarted = ollamaSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
        std::lock_guard<std::mutex> lk(stateMu);
        if (dropNextConnectionOnce) {
            dropNextConnectionOnce = false;
            MockHttpResponse r;
            r.resetConnection = true;
            return r;
        }
        if (req.method == "GET" && req.path == "/api/tags") {
            if (emptyTagsMode) return { 200, "application/json", R"({"models":[]})" };
            return { 200, "application/json", R"({"models":[{"name":"nomic-embed-text:latest"},{"name":"qwen3:8b"},{"name":"qwen2.5vl:3b"},{"name":"qwen3.5:4b"}]})" };
        }
        if (req.method == "GET" && req.path == "/v1/models") {
            if (emptyTagsMode) return { 200, "application/json", R"({"object":"list","data":null})" };
            return { 200, "application/json", R"({"object":"list","data":[{"id":"nomic-embed-text:latest"},{"id":"qwen3:8b"},{"id":"qwen2.5vl:3b"}]})" };
        }
        if (req.method == "POST" && req.path == "/api/show") {
            ++lastShowCalls;
            JsonValue body;
            JsonValue::parse(req.body, body);
            std::string md = body.get("model").asString();
            if (md == "missing:1b") {
                return { 404, "application/json", R"({"error":"model 'missing:1b' not found"})" };
            }
            if (legacyNoCapsMode) {
                return { 200, "application/json", R"({"modelfile":"FROM llama","details":{"family":"qwen"}})" };
            }
            if (md == "qwen3.5:4b" || md == "gpt-oss:20b") {
                return { 200, "application/json", R"({"capabilities":["completion","vision","thinking"]})" };
            }
            if (md == "qwen2.5vl:3b") {
                return { 200, "application/json", R"({"capabilities":["completion","vision"]})" };
            }
            if (md == "qwen3:8b" || md == "qwen2.5:7b") {
                return { 200, "application/json", R"({"capabilities":["completion","thinking"]})" };
            }
            return { 200, "application/json", R"({"capabilities":["completion"]})" };
        }
        if (req.method == "POST" && req.path == "/api/chat") {
            ++chatCallCount;
            sawNativeApiChat = true;
            JsonValue body;
            if (!JsonValue::parse(req.body, body) || !body.isObject()) {
                return { 400, "application/json", R"({"error":"invalid json"})" };
            }
            std::string md = body.get("model").asString();
            lastRequestedModels.push_back(md);
            if (md == "missing:1b") {
                return { 404, "application/json", R"({"error":"model 'missing:1b' not found"})" };
            }

            // Simulate Ollama gpt-oss rejecting boolean think:false (requires "low"/"medium"/"high")
            if (md == "gpt-oss:20b") {
                if (!body.has("think") || !body.get("think").isString() || body.get("think").asString() != "low") {
                    return { 400, "application/json", R"({"error":"invalid think value for gpt-oss"})" };
                }
            }
            // Simulate Ollama rejecting "think" on non-thinking model qwen2.5vl:3b
            if (md == "qwen2.5vl:3b" && body.has("think")) {
                return { 400, "application/json", R"({"error":"\"qwen2.5vl:3b\" does not support thinking"})" };
            }
            // Simulate older Ollama rejecting structured schema object in "format"
            if (rejectObjFormat && body.has("format") && body.get("format").isObject()) {
                return { 400, "application/json", R"({"error":"invalid format parameter"})" };
            }

            bool hasImages = false;
            if (body.has("messages") && body.get("messages").isArray()) {
                for (const auto& m : body.get("messages").asArray()) {
                    if (m.has("images") && m.get("images").isArray() && !m.get("images").asArray().empty()) {
                        hasImages = true;
                        std::string img0 = m.get("images").asArray()[0].asString();
                        if (!img0.empty() && img0.rfind("data:", 0) != 0) sawRawBase64Image = true;
                    }
                }
            }

            // Text-only models reject image input (just like real Ollama returns HTTP 500 or 400!)
            if (hasImages && (md == "qwen3:8b" || md == "legacy-text:7b" || md == "qwen2.5:7b")) {
                return { 500, "application/json", R"({"error":"failed to process inputs: this model is missing data required for image input"})" };
            }

            if (body.has("think") && body.get("think").isBool() && !body.get("think").asBool(true)) {
                sawThinkFalse = true;
            }
            if (body.has("format") && body.get("format").isObject() &&
                body.get("format").get("properties").has("word")) {
                sawSchemaFormat = true;
            }

            bool isStream = body.get("stream").asBool(true);
            if (isStream) {
                MockHttpResponse sr;
                sr.status = 200;
                sr.contentType = "application/x-ndjson";
                if (streamMidError) {
                    sr.streamChunks = { R"({"error":"runner process has terminated"})" "\n" };
                } else {
                    sr.streamChunks = {
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"","thinking":"hmm"},"done":false})" "\n",
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"\u8fd9\u662f"},"done":false})" "\n",
                        R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"\u6d4b\u8bd5\u7ffb\u8bd1\u3002"},"done":true,"prompt_eval_count":42,"eval_count":9})" "\n"
                    };
                }
                return sr;
            }

            // Simulate thinking model burning num_predict when thinking is NOT disabled
            int numPredict = body.get("options").get("num_predict").asInt(128);
            if (forceThinkingBudgetExhaust && numPredict < 2500 && !body.has("think")) {
                return { 200, "application/json",
                         R"({"model":"deepseek-r1:8b","message":{"role":"assistant","content":"","thinking":"still reasoning..."},"done":true,"done_reason":"length","prompt_eval_count":50,"eval_count":128})" };
            }
            if (md == "qwen3.5:4b" && !body.has("think")) {
                // Real Ollama behavior on thinking model if client forgot think:false!
                return { 200, "application/json",
                         R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"","thinking":"thinking forever"},"done":true,"done_reason":"length"})" };
            }

            // Dedicated MT plain-text reply (no format schema)
            if (md == "hy-mt3:7b" && !body.has("format")) {
                return { 200, "application/json",
                         R"({"model":"hy-mt3:7b","message":{"role":"assistant","content":"\u8fd9\u662f\u4e13\u7528\u7ffb\u8bd1\u6a21\u578b\u8f93\u51fa\u3002"},"done":true,"prompt_eval_count":20,"eval_count":10})" };
            }
            // SentenceTranslate schema (has translation + context_meaning, no word)
            if (body.has("format") && body.get("format").isObject() &&
                body.get("format").get("properties").has("translation") &&
                !body.get("format").get("properties").has("word")) {
                return { 200, "application/json",
                         R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"translation\":\"\u6574\u53e5\u7ffb\u8bd1\u6210\u529f\u3002\",\"context_meaning\":\"\u8bed\u5883\u8bf4\u660e\"}"},"done":true,"prompt_eval_count":35,"eval_count":15})" };
            }
            // Check if this is Ping schema
            if (body.has("format") && body.get("format").isObject() && body.get("format").get("properties").has("ok")) {
                return { 200, "application/json",
                         R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"ok\":true}"},"done":true,"prompt_eval_count":12,"eval_count":4})" };
            }
            // Check if this is VisionStage1 schema
            if (body.has("format") && body.get("format").isObject() &&
                body.get("format").get("properties").has("sentence") &&
                !body.get("format").get("properties").has("translation")) {
                return { 200, "application/json",
                         R"({"model":"qwen2.5vl:3b","message":{"role":"assistant","content":"{\"word\":\"resilient\",\"phonetic\":\"r\u026a\u02c8z\u026ali\u0259nt\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u6709\u97e7\u6027\u7684\",\"in_sentence\":true,\"sentence\":\"She remained [[resilient]] despite the setback.\"}"},"done":true,"prompt_eval_count":100,"eval_count":30})" };
            }
            // Standard HoverExplain / WordExplain reply
            return { 200, "application/json",
                     R"({"model":"qwen3.5:4b","message":{"role":"assistant","content":"{\"word\":\"resilient\",\"phonetic\":\"r\u026a\u02c8z\u026ali\u0259nt\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u6709\u97e7\u6027\u7684\",\"in_sentence\":true,\"sentence\":\"She remained [[resilient]] despite the setback.\",\"translation\":\"\u5c3d\u7ba1\u906d\u9047\u632b\u6298\uff0c\u5979\u4f9d\u7136\u4fdd\u6301[[\u575a\u97e7]]\u3002\",\"highlight_in_translation\":\"\u575a\u97e7\"}"},"done":true,"prompt_eval_count":210,"eval_count":65})" };
        }
        return { 404, "text/plain", "404 page not found" };
    });
    EXPECT_TRUE(ollamaStarted);

    const std::string base = ollamaSrv.baseUrl();
    const std::vector<uint8_t> dummyJpeg{ 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0xFF, 0xD9 };
    OcrHit sampleHit;
    sampleHit.found = true;
    sampleHit.word = "resilient";
    sampleHit.rawToken = "resilient";
    sampleHit.hasSentenceContext = true;
    sampleHit.sentence = "She remained resilient despite the setback.";

    // 2a. Probe with empty Ollama (0 models pulled) -> found=true, isOllama=true, suggestedVlmModel=""
    {
        emptyTagsMode = true;
        auto det = LocalRuntimeManager::probeEndpointModels(base + "/v1");
        EXPECT_TRUE(det.found && det.isOllama && det.models.empty() && det.suggestedVlmModel.empty());
        emptyTagsMode = false;
    }

    // 2b. Probe skips embedding model and picks VLM, works with bare host, /v1, /api/chat, localhost (fast!), 0.0.0.0
    {
        auto det1 = LocalRuntimeManager::probeEndpointModels(base);
        EXPECT_TRUE(det1.found && det1.isOllama && det1.models.size() == 4);
        EXPECT_EQ(det1.suggestedVlmModel, std::string("qwen2.5vl:3b"));

        auto t0 = std::chrono::steady_clock::now();
        auto detLocal = LocalRuntimeManager::probeEndpointModels("http://localhost:" + std::to_string(ollamaSrv.port()) + "/v1");
        double localMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        EXPECT_TRUE(detLocal.found && detLocal.isOllama && localMs < 800.0);

        auto detZero = LocalRuntimeManager::probeEndpointModels("http://0.0.0.0:" + std::to_string(ollamaSrv.port()) + "/api/chat");
        EXPECT_TRUE(detZero.found && detZero.isOllama);
    }

    // 2c. Thinking + Vision Ollama model (qwen3.5:4b) configured with /v1/chat/completions URL ->
    //     routes to native /api/chat with think:false, JSON schema format, raw base64 image!
    {
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/v1/chat/completions";
        cfg.ai.externalModel = "qwen3.5:4b";
        cfg.ai.externalVisionEnabled = true;

        AiExplainResult r = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r.ok);
        EXPECT_TRUE(sawNativeApiChat && sawThinkFalse && sawSchemaFormat && sawRawBase64Image);
        EXPECT_EQ(r.word, std::string("resilient"));
        EXPECT_TRUE(!r.translation.text.empty() && !r.translation.highlights.empty());

        std::string testMsg;
        EXPECT_TRUE(AiClient::testConnection(cfg.ai.externalEndpoint, "qwen3.5:4b", "", testMsg));
        EXPECT_TRUE(testMsg.find("Connected") != std::string::npos);
    }

    // 2d. Non-thinking VLM (qwen2.5vl:3b) -> /api/show says no "thinking" -> omits "think", succeeds on 1st try!
    {
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/api/chat";
        cfg.ai.externalModel = "qwen2.5vl:3b";
        cfg.ai.externalVisionEnabled = true;

        int beforeCalls = chatCallCount;
        AiExplainResult r = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(chatCallCount - beforeCalls, 1);
    }

    // 2e. Text-only thinking model (qwen3:8b) with externalVisionEnabled=true ->
    //     /api/show reports no vision -> sends text-only prompt + think:false -> succeeds on 1st try!
    {
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/v1/chat/completions";
        cfg.ai.externalModel = "qwen3:8b";
        cfg.ai.externalVisionEnabled = true;

        int beforeCalls = chatCallCount;
        AiExplainResult r = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(chatCallCount - beforeCalls, 1);
        EXPECT_TRUE(!endpointModelSupportsVision(cfg.ai.externalEndpoint, "qwen3:8b"));
    }

    // 2f. Legacy Ollama WITHOUT /api/show capabilities + HTTP 500 image rejection ->
    //     auto-detects vision rejection, caches omitVision, retries text-only immediately & succeeds!
    {
        legacyNoCapsMode = true;
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/api/chat";
        cfg.ai.externalModel = "legacy-text:7b";
        cfg.ai.externalVisionEnabled = true;

        AiExplainResult r1 = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r1.ok);
        EXPECT_TRUE(!endpointModelSupportsVision(cfg.ai.externalEndpoint, "legacy-text:7b"));

        // Second call must skip vision immediately (1 call, no 500 error)
        int before2 = chatCallCount;
        AiExplainResult r2 = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r2.ok);
        EXPECT_EQ(chatCallCount - before2, 1);
        legacyNoCapsMode = false;
    }

    // 2g. Legacy Ollama rejecting structured schema object in `format` -> auto-downgrades to "json" & succeeds!
    {
        rejectObjFormat = true;
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/api/chat";
        cfg.ai.externalModel = "old-ollama:3b";
        cfg.ai.externalVisionEnabled = false;

        AiExplainResult r = AiClient::explainAndTranslate(cfg, sampleHit, {});
        EXPECT_TRUE(r.ok);
        rejectObjFormat = false;
    }

    // 2h. Mandatory thinking model exhausting num_predict -> auto-retries with larger budget & succeeds!
    {
        legacyNoCapsMode = true;
        forceThinkingBudgetExhaust = true;
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/api/chat";
        cfg.ai.externalModel = "custom-reasoner-nohint:8b";
        cfg.ai.externalVisionEnabled = false;

        AiExplainResult r = AiClient::explainAndTranslate(cfg, sampleHit, {});
        EXPECT_TRUE(r.ok);
        forceThinkingBudgetExhaust = false;
        legacyNoCapsMode = false;
    }

    // 2i. NDJSON streaming paragraph translation + mid-stream error + vision-rejected stream fallback
    {
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/v1/chat/completions";
        cfg.ai.externalModel = "qwen3.5:4b";
        cfg.ai.externalVisionEnabled = true;

        std::string streamed;
        auto pr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr, [&](const std::string& d) {
            streamed += d;
        });
        EXPECT_TRUE(pr.ok);
        EXPECT_EQ(streamed, std::string("\xE8\xBF\x99\xE6\x98\xAF\xE6\xB5\x8B\xE8\xAF\x95\xE7\xBF\xBB\xE8\xAF\x91\xE3\x80\x82"));
        EXPECT_EQ(pr.translation, streamed);

        streamMidError = true;
        std::string errStreamed;
        auto prErr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr, [&](const std::string& d) {
            errStreamed += d;
        });
        EXPECT_TRUE(!prErr.ok && prErr.errorMessage.find("runner") != std::string::npos);
        streamMidError = false;

        // Vision-rejected paragraph stream: with OCR text -> auto-retries text-only stream & succeeds!
        legacyNoCapsMode = true;
        cfg.ai.externalModel = "qwen2.5:7b"; // Rejects images with HTTP 500
        resetEndpointCapCacheForTests();
        registerConfirmedOllamaEndpoint(base);
        std::string fbStreamed;
        auto prFb = AiClient::translateParagraphStream(cfg, dummyJpeg, "Fallback paragraph OCR text.", nullptr,
                                                       [&](const std::string& d) { fbStreamed += d; });
        EXPECT_TRUE(prFb.ok && !fbStreamed.empty());
        EXPECT_TRUE(!endpointModelSupportsVision(cfg.ai.externalEndpoint, "qwen2.5:7b"));

        // Vision-rejected paragraph stream WITHOUT OCR text -> flags visionRejected=true for orchestrator OCR fallback!
        resetEndpointCapCacheForTests();
        registerConfirmedOllamaEndpoint(base);
        auto prNoOcr = AiClient::translateParagraphStream(cfg, dummyJpeg, "", nullptr, [](const std::string&) {});
        EXPECT_TRUE(!prNoOcr.ok && prNoOcr.visionRejected);
        legacyNoCapsMode = false;

        // MainWindow typed word + sentence + dedicated MT + gpt-oss mandatory "think": "low"
        cfg.ai.externalModel = "qwen3.5:4b";
        AiExplainResult mainWord = AiClient::explainOrTranslateText(cfg, "resilient");
        EXPECT_TRUE(mainWord.ok && mainWord.word == "resilient");
        AiExplainResult mainSent = AiClient::explainOrTranslateText(cfg, "This is a full sentence to translate.");
        EXPECT_TRUE(mainSent.ok && mainSent.translation.text == "\xE6\x95\xB4\xE5\x8F\xA5\xE7\xBF\xBB\xE8\xAF\x91\xE6\x88\x90\xE5\x8A\x9F\xE3\x80\x82");

        AppConfig mtCfg = cfg;
        mtCfg.ai.externalTranslateModel = "hy-mt3:7b";
        AiExplainResult mainMt = AiClient::explainOrTranslateText(mtCfg, "Translate this sentence via dedicated MT.");
        EXPECT_TRUE(mainMt.ok && mainMt.translation.text == "\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x93\xE7\x94\xA8\xE7\xBF\xBB\xE8\xAF\x91\xE6\xA8\xA1\xE5\x9E\x8B\xE8\xBE\x93\xE5\x87\xBA\xE3\x80\x82");

        std::string gptOssMsg;
        EXPECT_TRUE(AiClient::testConnection(base + "/v1/chat/completions", "gpt-oss:20b", "", gptOssMsg));
    }

    // 2j. Split Mode on Ollama (qwen2.5vl:3b + qwen2.5:7b) + Stage-1 error surfaced on OCR miss
    {
        lastRequestedModels.clear();
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/v1/chat/completions";
        cfg.ai.externalModel = "qwen2.5vl:3b";
        cfg.ai.externalTranslateModel = "qwen2.5:7b";
        cfg.ai.externalVisionEnabled = true;

        AiExplainResult r = AiClient::explainAndTranslate(cfg, sampleHit, dummyJpeg);
        EXPECT_TRUE(r.ok);
        EXPECT_TRUE(lastRequestedModels.size() == 2 &&
                    lastRequestedModels[0] == "qwen2.5vl:3b" &&
                    lastRequestedModels[1] == "qwen2.5:7b");

        // When OCR missed and Stage 1 returns HTTP 404, must report actual HTTP 404 (not "No readable word at cursor")
        cfg.ai.externalModel = "missing:1b";
        OcrHit missHit;
        missHit.found = false;
        AiExplainResult rMiss = AiClient::explainAndTranslate(cfg, missHit, dummyJpeg);
        EXPECT_TRUE(!rMiss.ok && rMiss.errorMessage.find("404") != std::string::npos);
    }

    // 2k. Stale loopback keep-alive socket reset -> automatic immediate retry succeeds!
    {
        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = base + "/api/chat";
        cfg.ai.externalModel = "qwen3.5:4b";
        cfg.ai.externalVisionEnabled = false;

        dropNextConnectionOnce = true;
        AiExplainResult r = AiClient::explainAndTranslate(cfg, sampleHit, {});
        EXPECT_TRUE(r.ok);
    }

    // 2l. testConnection validation & clear 404 error reporting
    {
        std::string msg;
        EXPECT_TRUE(!AiClient::testConnection("", "qwen3.5:4b", "", msg) && msg.find("empty") != std::string::npos);
        EXPECT_TRUE(!AiClient::testConnection(base, "", "", msg) && msg.find("model") != std::string::npos);
        EXPECT_TRUE(!AiClient::testConnection(base, "missing:1b", "", msg) && msg.find("404") != std::string::npos);
    }

    ollamaSrv.stop();

    // =========================================================================
    // 3. OpenAI-Only Proxy Server (no /api/show, no /api/chat) -> clean /v1/chat/completions fallback
    // =========================================================================
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        bool sawOpenAiChat = false;
        LoopbackMockServer oaiProxy(false);
        bool proxyStarted = oaiProxy.start([&](const MockHttpRequest& req) -> MockHttpResponse {
            if (req.method == "GET" && req.path == "/v1/models") {
                return { 200, "application/json", R"({"object":"list","data":[{"id":"proxy-vlm"}]})" };
            }
            if (req.method == "POST" && req.path == "/v1/chat/completions") {
                sawOpenAiChat = true;
                JsonValue body;
                JsonValue::parse(req.body, body);
                if (body.get("stream").asBool(false)) {
                    MockHttpResponse sr;
                    sr.status = 200;
                    sr.contentType = "text/event-stream";
                    sr.streamChunks = {
                        "data: {\"choices\":[{\"delta\":{\"content\":\"Proxy stream OK\"}}]}\n\n",
                        "data: [DONE]\n\n"
                    };
                    return sr;
                }
                return { 200, "application/json",
                         R"({"choices":[{"message":{"content":"{\"ok\":true}"}}]})" };
            }
            return { 404, "text/plain", "404 page not found" };
        });
        EXPECT_TRUE(proxyStarted);

        // Even if previously marked Ollama-like, 404 without "model" falls back to /v1/chat/completions!
        registerConfirmedOllamaEndpoint(oaiProxy.baseUrl());
        std::string msg;
        EXPECT_TRUE(AiClient::testConnection(oaiProxy.baseUrl() + "/v1", "proxy-vlm", "", msg));
        EXPECT_TRUE(sawOpenAiChat);

        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = oaiProxy.baseUrl();
        cfg.ai.externalModel = "proxy-vlm";
        cfg.ai.externalVisionEnabled = false;
        std::string streamed;
        auto sr = AiClient::translateParagraphStream(cfg, {}, "Hello world.", nullptr, [&](const std::string& d) {
            streamed += d;
        });
        EXPECT_TRUE(sr.ok && streamed == "Proxy stream OK");
        oaiProxy.stop();
    }

    // =========================================================================
    // 3b. Local OpenAI server: json_schema 400 downgrade + truncated JSON retry + empty Vision dismissal
    // =========================================================================
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        int chatCalls = 0;
        bool rejectSchema = true;
        bool truncFirst = true;
        bool returnEmptyVision = false;
        int lastMaxTokens = 0;
        LoopbackMockServer resSrv(false);
        bool startedRes = resSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
            if (req.method == "POST" && req.path == "/v1/chat/completions") {
                ++chatCalls;
                JsonValue body;
                JsonValue::parse(req.body, body);
                lastMaxTokens = body.get("max_tokens").asInt(0);
                if (rejectSchema && body.get("response_format").get("type").asString() == "json_schema") {
                    return { 400, "application/json", R"({"error":{"message":"json_schema unsupported"}})" };
                }
                if (returnEmptyVision) {
                    return { 200, "application/json",
                             R"({"choices":[{"message":{"content":"{\"word\":\"\",\"phonetic\":\"\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\",\"alignments\":[]}"},"finish_reason":"stop"}]})" };
                }
                if (truncFirst && lastMaxTokens <= 2048) {
                    return { 200, "application/json",
                             R"({"choices":[{"message":{"content":"{\"word\":\"glyph\",\"context_meaning\":\"\u5b57\u5f62\",\"in_sentence\":true,\"sentence\":\"Add [[glyph]]"},"finish_reason":"length"}]})" };
                }
                return { 200, "application/json",
                         R"({"choices":[{"message":{"content":"{\"word\":\"glyph\",\"phonetic\":\"\u0261l\u026af\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"\u5b57\u5f62\",\"in_sentence\":true,\"sentence\":\"Add [[glyph]] matcher.\",\"translation\":\"\u6dfb\u52a0[[\u5b57\u5f62]]\u5339\u914d\u5668\u3002\",\"highlight_in_translation\":\"\u5b57\u5f62\",\"alignments\":[{\"s\":\"glyph\",\"t\":\"\u5b57\u5f62\"}]}"},"finish_reason":"stop"}]})" };
            }
            return { 404, "text/plain", "not found" };
        });
        EXPECT_TRUE(startedRes);

        AppConfig cfg;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = resSrv.baseUrl() + "/v1/chat/completions";
        cfg.ai.externalModel = "mock-llama";
        cfg.ai.externalVisionEnabled = false;

        OcrHit hit;
        hit.found = true;
        hit.word = "glyph";
        hit.sentence = "Add glyph matcher.";
        hit.hasSentenceContext = true;

        // First call downgrades json_schema -> json_object (400), gets finish_reason=length mid-sentence,
        // automatically retries once with boosted max_tokens (>2048), and succeeds!
        AiExplainResult r = AiClient::explainAndTranslate(cfg, hit, {});
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.word, std::string("glyph"));
        EXPECT_TRUE(lastMaxTokens >= 3072);
        EXPECT_TRUE(chatCalls == 3); // 1: json_schema 400 -> 2: json_object truncated -> 3: boosted retry OK

        // Empty Vision JSON when ocrHit.word is empty -> ok=true, word="" (cleanly hides blank Vision popup)
        returnEmptyVision = true;
        truncFirst = false;
        OcrHit emptyHit;
        AiExplainResult rEmpty = AiClient::explainAndTranslate(cfg, emptyHit, {});
        EXPECT_TRUE(rEmpty.ok && rEmpty.word.empty() && rEmpty.errorMessage.empty());

        resSrv.stop();
    }

    // =========================================================================
    // 4. IPv6-only loopback Ollama server ([::1]) -> port detection + probe + chat all work!
    // =========================================================================
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        LoopbackMockServer ipv6Srv(true);
        if (ipv6Srv.start([](const MockHttpRequest& req) -> MockHttpResponse {
            if (req.method == "GET" && req.path == "/api/tags") {
                return { 200, "application/json", R"({"models":[{"name":"qwen2.5vl:3b"}]})" };
            }
            if (req.method == "POST" && req.path == "/api/show") {
                return { 200, "application/json", R"({"capabilities":["completion","vision"]})" };
            }
            if (req.method == "POST" && req.path == "/api/chat") {
                return { 200, "application/json",
                         R"({"model":"qwen2.5vl:3b","message":{"role":"assistant","content":"{\"ok\":true}"},"done":true})" };
            }
            return { 404, "text/plain", "not found" };
        })) {
            EXPECT_TRUE(LocalRuntimeManager::isLocalPortListeningV6(ipv6Srv.port()));
            EXPECT_TRUE(LocalRuntimeManager::isLocalPortListening(ipv6Srv.port()));
            auto det = LocalRuntimeManager::probeEndpointModels(ipv6Srv.baseUrl());
            EXPECT_TRUE(det.found && det.isOllama && det.suggestedVlmModel == "qwen2.5vl:3b");
            std::string msg;
            EXPECT_TRUE(AiClient::testConnection(ipv6Srv.baseUrl() + "/v1/chat/completions", "qwen2.5vl:3b", "", msg));
            ipv6Srv.stop();
        }
    }

    // =========================================================================
    // 5. Transport phase separation (POST WriteData + GET REQUEST_SENT) & pool recovery
    // =========================================================================
    {
        resetEndpointCapCacheForTests();
        httpResetConnectionPool();
        std::string lastEchoBody;
        LoopbackMockServer phaseSrv(false);
        bool startedPhase = phaseSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
            if (req.path == "/echo") {
                lastEchoBody = req.body;
                return { 200, "application/json", req.body };
            }
            if (req.path == "/slow-stall") {
                MockHttpResponse r{ 200, "application/json", R"({"ok":true})" };
                r.delayBeforeHeadersMs = 900;
                return r;
            }
            return { 200, "application/json", R"({"ok":true})" };
        });
        EXPECT_TRUE(startedPhase);

        // 5a) Small POST and multi-chunk >32KB POST both deliver exact body bytes via unified WriteData path
        const std::string smallBody = R"({"q":"epistemology"})";
        HttpResponse rSmall = httpPostJson(phaseSrv.baseUrl() + "/echo", smallBody, "", 3000);
        EXPECT_TRUE(rSmall.ok() && rSmall.body == smallBody && lastEchoBody == smallBody);

        const std::string bigBody = std::string("{\"blob\":\"") + std::string(40000, 'A') + "\"}";
        HttpResponse rBig = httpPostJson(phaseSrv.baseUrl() + "/echo", bigBody, "", 3000);
        EXPECT_TRUE(rBig.ok() && rBig.body == bigBody && lastEchoBody == bigBody);

        // 5b) Server stalling AFTER receiving full POST/GET must report Receive/TTFB timeout, never Send timeout
        HttpResponse rPostTo = httpPostJson(phaseSrv.baseUrl() + "/slow-stall", smallBody, "", 400);
        EXPECT_TRUE(!rPostTo.ok());
        EXPECT_TRUE(rPostTo.error.find("timed out") != std::string::npos);
#ifdef _WIN32
        EXPECT_TRUE(rPostTo.error.find("Receive timed out") != std::string::npos);
        EXPECT_TRUE(rPostTo.error.find("server_ttfb") != std::string::npos);
#endif
        // Pool remains clean & subsequent request on same host succeeds immediately
        HttpResponse rRecover = httpPostJson(phaseSrv.baseUrl() + "/echo", smallBody, "", 3000);
        EXPECT_TRUE(rRecover.ok() && rRecover.body == smallBody);

        HttpResponse rGetTo = httpGet(phaseSrv.baseUrl() + "/slow-stall", "", 400);
        EXPECT_TRUE(!rGetTo.ok());
        EXPECT_TRUE(rGetTo.error.find("timed out") != std::string::npos);
#ifdef _WIN32
        EXPECT_TRUE(rGetTo.error.find("Receive timed out") != std::string::npos);
        EXPECT_TRUE(rGetTo.error.find("server_ttfb") != std::string::npos);
#endif

        phaseSrv.stop();
    }

    // =========================================================================
    // 6. Wave 1 regressions: 4xx non-poisoning, streaming 55% TTFB retry,
    //    /api/show negative cache, multi-file GGUF resume skip & Cloud TTS fallback cache
    // =========================================================================
    {
        resetEndpointCapCacheForTests();
        resetCloudTtsCapCacheForTests();
        httpResetConnectionPool();

        std::atomic<int> geminiPosts{ 0 };
        std::atomic<bool> failInvalidKey{ true };
        std::atomic<bool> failOpaque400{ false };
        std::atomic<bool> rejectBudgetZero{ false };
        std::string lastGeminiReqBody;

        LoopbackMockServer gemSrv(false);
        bool startedGem = gemSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
            if (req.path.find(":generateContent") != std::string::npos ||
                req.path.find(":streamGenerateContent") != std::string::npos) {
                ++geminiPosts;
                lastGeminiReqBody = req.body;
                if (failInvalidKey.load()) {
                    return { 400, "application/json",
                             R"({"error":{"code":400,"message":"API key not valid. Please pass a valid API key.","status":"INVALID_ARGUMENT"}})" };
                }
                if (failOpaque400.load()) {
                    return { 400, "application/json",
                             R"({"error":{"code":400,"message":"Malformed custom field"}})" };
                }
                if (rejectBudgetZero.load() && req.body.find("\"thinkingBudget\":0") != std::string::npos) {
                    return { 400, "application/json",
                             R"({"error":{"code":400,"message":"Opaque thinking rejection"}})" };
                }
                return { 200, "application/json",
                         R"({"candidates":[{"content":{"parts":[{"text":"{\"ok\":true}"}]}, "finishReason":"STOP"}]})" };
            }
            return { 404, "text/plain", "not found" };
        });
        EXPECT_TRUE(startedGem);

        const std::string gemEp = gemSrv.baseUrl() + "/v1beta";
        const std::string capKey = makeEndpointCapKey(gemEp, "gemini-3.8-flash");

        // 6a) Gemini HTTP 400 API_KEY_INVALID must NOT retry 4x and must NOT poison EndpointCapCache
        ChatCallRequest badKeyReq;
        badKeyReq.endpoint = gemEp;
        badKeyReq.model = "gemini-3.8-flash";
        badKeyReq.apiKey = "typo-key";
        badKeyReq.userText = "ping";
        badKeyReq.maxTokens = 128;
        badKeyReq.timeoutMs = 3000;
        badKeyReq.schema = AiJsonSchemaKind::Ping;
        ChatCallResponse badKeyRes = executeChatCompletion(badKeyReq);
        EXPECT_TRUE(!badKeyRes.ok);
        EXPECT_EQ(geminiPosts.load(), 1);
        EndpointCapFlags afterBadKey = getEndpointCapFlags(capKey);
        EXPECT_TRUE(!afterBadKey.omitReasoningEffort && !afterBadKey.geminiPreferLowThinking &&
                    !afterBadKey.omitJsonSchema && !afterBadKey.omitMediaResolution);

        // Fixing the API key immediately preserves thinkingBudget=0 and responseSchema!
        failInvalidKey.store(false);
        badKeyReq.apiKey = "valid-key";
        ChatCallResponse fixedKeyRes = executeChatCompletion(badKeyReq);
        EXPECT_TRUE(fixedKeyRes.ok);
        EXPECT_TRUE(lastGeminiReqBody.find("\"thinkingBudget\":0") != std::string::npos);
        EXPECT_TRUE(lastGeminiReqBody.find("\"responseSchema\"") != std::string::npos);

        // 6b) Opaque 400 that keeps failing must NOT commit speculative downgrades globally,
        //     whereas a speculative downgrade that succeeds DOES commit globally.
        failOpaque400.store(true);
        ChatCallResponse opqFail = executeChatCompletion(badKeyReq);
        EXPECT_TRUE(!opqFail.ok);
        EndpointCapFlags afterOpqFail = getEndpointCapFlags(capKey);
        EXPECT_TRUE(!afterOpqFail.geminiPreferLowThinking && !afterOpqFail.omitReasoningEffort && !afterOpqFail.omitJsonSchema);

        failOpaque400.store(false);
        rejectBudgetZero.store(true);
        ChatCallResponse specOk = executeChatCompletion(badKeyReq);
        EXPECT_TRUE(specOk.ok);
        EXPECT_TRUE(getEndpointCapFlags(capKey).geminiPreferLowThinking);
        gemSrv.stop();

        // 6c) Streaming adaptive TTFB hedge recovers concurrently from a hung node without waiting for full timeout
        {
            resetAdaptiveHedgeStateForTests();
            std::atomic<int> streamHits{ 0 };
            LoopbackMockServer ttfbSrv(false, /*concurrent=*/true);
            bool startedTtfb = ttfbSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
                if (req.path == "/v1/chat/completions") {
                    int n = ++streamHits;
                    MockHttpResponse r;
                    r.status = 200;
                    r.contentType = "text/event-stream";
                    if (n == 1) {
                        r.delayBeforeHeadersMs = 3100; // Stalls well past adaptive hedge threshold (~1500ms)
                    }
                    r.streamChunks = {
                        n == 1
                            ? "data: {\"choices\":[{\"delta\":{\"content\":\"Stalled primary\"}}]}\n\n"
                            : "data: {\"choices\":[{\"delta\":{\"content\":\"Recovered after TTFB stall\"}}]}\n\n",
                        "data: [DONE]\n\n"
                    };
                    return r;
                }
                return { 404, "text/plain", "not found" };
            });
            EXPECT_TRUE(startedTtfb);

            ChatCallRequest sreq;
            sreq.endpoint = ttfbSrv.baseUrl() + "/v1/chat/completions";
            sreq.model = "cloud-fast";
            sreq.userText = "hello";
            sreq.timeoutMs = 5000;
            sreq.schema = AiJsonSchemaKind::None;
            sreq.allowLocalTransientRetry = true;
            std::string acc;
            const uint64_t t0 = platform::monotonicMs();
            ChatCallResponse sres = executeChatCompletionStream(sreq, [&](const std::string& d) { acc += d; });
            const uint64_t dt = platform::monotonicMs() - t0;
            EXPECT_TRUE(sres.ok);
            EXPECT_EQ(streamHits.load(), 2);
            EXPECT_EQ(acc, std::string("Recovered after TTFB stall"));
            EXPECT_TRUE(dt < 2600);
            ttfbSrv.stop();
        }

        // 6d) Negative-caching failed /api/show avoids 3x-5x sequential probes on the same lookup
        {
            resetEndpointCapCacheForTests();
            std::atomic<int> showHits{ 0 };
            LoopbackMockServer badShowSrv(false);
            bool startedBadShow = badShowSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
                if (req.path == "/api/show") {
                    ++showHits;
                    return { 500, "application/json", R"({"error":"ollama busy"})" };
                }
                return { 404, "text/plain", "not found" };
            });
            EXPECT_TRUE(startedBadShow);
            registerConfirmedOllamaEndpoint(badShowSrv.baseUrl());
            for (int i = 0; i < 4; ++i) {
                probeOllamaModelCapabilities(badShowSrv.baseUrl(), "qwen3:4b", "", nullptr);
            }
            EXPECT_EQ(showHits.load(), 1);
            badShowSrv.stop();
        }

        // 6e) Multi-file ModelManager download skips already-completed GGUF when retrying failed mmproj
        {
            std::atomic<int> ggufHits{ 0 }, mmprojHits{ 0 };
            std::atomic<bool> failMmprojOnce{ true };
            const std::string fakeGguf(2048, 'G');
            const std::string fakeMmproj(1536, 'M');

            LoopbackMockServer hfSrv(false);
            bool startedHf = hfSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
                if (req.path.find("vision.gguf") != std::string::npos) {
                    ++ggufHits;
                    return { 200, "application/octet-stream", fakeGguf };
                }
                if (req.path.find("mmproj.gguf") != std::string::npos) {
                    ++mmprojHits;
                    if (failMmprojOnce.exchange(false)) {
                        return { 503, "text/plain", "temporary error" };
                    }
                    return { 200, "application/octet-stream", fakeMmproj };
                }
                return { 404, "text/plain", "not found" };
            });
            EXPECT_TRUE(startedHf);

            std::wstring tmpModelsDir = tempTestDirW() + L"hoverdict_wave1_models_test";
            std::error_code ec;
            std::filesystem::remove_all(fsPathFromWide(tmpModelsDir), ec);
            {
                ModelManager mgr(tmpModelsDir);
                EXPECT_TRUE(mgr.startDownloadCustom("org/test-vlm-GGUF", "Test VLM", "vision.gguf", "mmproj.gguf",
                                                    fakeGguf.size() + fakeMmproj.size(), ModelRole::VisionAndTranslate,
                                                    false, hfSrv.baseUrl(), ""));
                while (mgr.isDownloading()) platform::sleepMs(10);
                EXPECT_TRUE(!mgr.downloadState().ok);
                EXPECT_EQ(ggufHits.load(), 1);
                EXPECT_EQ(mmprojHits.load(), 1);

                // Retry: vision.gguf (>1KB, no .part) must be skipped, downloading ONLY mmproj.gguf!
                EXPECT_TRUE(mgr.startDownloadCustom("org/test-vlm-GGUF", "Test VLM", "vision.gguf", "mmproj.gguf",
                                                    fakeGguf.size() + fakeMmproj.size(), ModelRole::VisionAndTranslate,
                                                    false, hfSrv.baseUrl(), ""));
                while (mgr.isDownloading()) platform::sleepMs(10);
                EXPECT_TRUE(mgr.downloadState().ok);
                EXPECT_EQ(ggufHits.load(), 1);
                EXPECT_EQ(mmprojHits.load(), 2);
            }
            std::filesystem::remove_all(fsPathFromWide(tmpModelsDir), ec);
            hfSrv.stop();
        }

        // 6f) Cloud TTS Gemini /v1beta/interactions -> :streamGenerateContent fallback cache & 400 auth guard
        {
            resetCloudTtsCapCacheForTests();
            std::atomic<int> interHits{ 0 }, genHits{ 0 };
            std::atomic<bool> failTtsAuth{ true };
            std::vector<uint8_t> pcm(640, 1);
            const std::string b64Audio = base64Encode(pcm.data(), pcm.size());

            LoopbackMockServer ttsSrv(false);
            bool startedTts = ttsSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
                if (req.path == "/v1beta/interactions") {
                    ++interHits;
                    if (failTtsAuth.load()) {
                        return { 400, "application/json",
                                 R"({"error":{"code":400,"message":"API key not valid","status":"INVALID_ARGUMENT"}})" };
                    }
                    return { 404, "application/json", R"({"error":{"message":"Interactions unsupported for model"}})" };
                }
                if (req.path.find(":streamGenerateContent") != std::string::npos) {
                    ++genHits;
                    MockHttpResponse r;
                    r.status = 200;
                    r.contentType = "text/event-stream";
                    r.streamChunks = {
                        "data: {\"candidates\":[{\"content\":{\"parts\":[{\"inlineData\":{\"mimeType\":\"audio/l16;rate=24000\",\"data\":\"" + b64Audio + "\"}}]}}]}\n\n"
                    };
                    return r;
                }
                return { 404, "text/plain", "not found" };
            });
            EXPECT_TRUE(startedTts);

            std::string ttsCacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_wave1_tts_cache");
            std::error_code ec;
            std::filesystem::remove_all(fsPathFromUtf8(ttsCacheDir), ec);

            TtsCloudConfig tcfg;
            tcfg.enabled = true;
            tcfg.endpoint = ttsSrv.baseUrl() + "/v1beta";
            tcfg.model = "gemini-2.5-flash-preview-tts";
            tcfg.apiKey = "bad-key";
            tcfg.voice = "Kore";

            // Invalid key 400 must NOT fall back to :streamGenerateContent and must NOT cache fallback
            TtsStreamResult rAuth = synthesizeCloudTtsStream(tcfg, "alpha", nullptr, nullptr, ttsCacheDir);
            EXPECT_TRUE(!rAuth.ok);
            EXPECT_EQ(interHits.load(), 1);
            EXPECT_EQ(genHits.load(), 0);

            // Model without /v1beta/interactions (404) falls back once and caches for all subsequent words!
            failTtsAuth.store(false);
            tcfg.apiKey = "good-key";
            TtsStreamResult r1 = synthesizeCloudTtsStream(tcfg, "alpha", nullptr, nullptr, ttsCacheDir);
            EXPECT_TRUE(r1.ok && !r1.fromCache);
            EXPECT_EQ(interHits.load(), 2);
            EXPECT_EQ(genHits.load(), 1);

            TtsStreamResult r2 = synthesizeCloudTtsStream(tcfg, "bravo", nullptr, nullptr, ttsCacheDir);
            EXPECT_TRUE(r2.ok && !r2.fromCache);
            EXPECT_EQ(interHits.load(), 2); // Zero wasted /v1beta/interactions POST on 2nd word!
            EXPECT_EQ(genHits.load(), 2);

            std::filesystem::remove_all(fsPathFromUtf8(ttsCacheDir), ec);
            ttsSrv.stop();
            resetCloudTtsCapCacheForTests();
        }

        // 6g) Adaptive Hedged TTFB: slow primary wins without false-kill, non-streaming hedge wins, 4xx never hedges
        {
            resetAdaptiveHedgeStateForTests();
            std::atomic<int> raceHits{ 0 };
            LoopbackMockServer raceSrv(false, /*concurrent=*/true);
            bool startedRace = raceSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
                if (req.path == "/v1/chat/completions") {
                    int n = ++raceHits;
                    MockHttpResponse r;
                    r.status = 200;
                    if (req.body.find("\"stream\":true") != std::string::npos) {
                        r.contentType = "text/event-stream";
                        // Attempt 1 finishes shortly after hedge threshold (~1500ms); Attempt 2 is slower.
                        r.delayBeforeHeadersMs = (n == 1) ? 1750 : 2500;
                        r.streamChunks = {
                            n == 1
                                ? "data: {\"choices\":[{\"delta\":{\"content\":\"Primary finished first\"}}]}\n\n"
                                : "data: {\"choices\":[{\"delta\":{\"content\":\"Slower hedge\"}}]}\n\n",
                            "data: [DONE]\n\n"
                        };
                    } else if (req.body.find("non-stream-stall") != std::string::npos) {
                        r.contentType = "application/json";
                        r.delayBeforeHeadersMs = (n == 1) ? 3200 : 0;
                        r.body = (n == 1)
                            ? R"({"choices":[{"message":{"content":"primary-late"}}]})"
                            : R"({"choices":[{"message":{"content":"hedge-fast"}}]})";
                    } else {
                        r.status = 400;
                        r.contentType = "application/json";
                        r.body = R"({"error":{"message":"API key not valid"}})";
                    }
                    return r;
                }
                return { 404, "text/plain", "not found" };
            });
            EXPECT_TRUE(startedRace);

            // 6g-1) Slow-but-healthy primary completes after hedge launches -> primary wins, zero duplicate deltas
            ChatCallRequest r1;
            r1.endpoint = raceSrv.baseUrl() + "/v1/chat/completions";
            r1.model = "cloud-fast";
            r1.userText = "slow-primary";
            r1.timeoutMs = 5000;
            r1.schema = AiJsonSchemaKind::None;
            r1.allowLocalTransientRetry = true;
            std::string acc1;
            const uint64_t t1 = platform::monotonicMs();
            ChatCallResponse res1 = executeChatCompletionStream(r1, [&](const std::string& d) { acc1 += d; });
            const uint64_t dt1 = platform::monotonicMs() - t1;
            EXPECT_TRUE(res1.ok);
            EXPECT_EQ(raceHits.load(), 2);
            EXPECT_EQ(acc1, std::string("Primary finished first"));
            EXPECT_TRUE(dt1 < 2700);

            // 6g-2) Non-streaming POST hedge beats stalled primary
            resetAdaptiveHedgeStateForTests();
            raceHits.store(0);
            ChatCallRequest r2 = r1;
            r2.userText = "non-stream-stall";
            const uint64_t t2 = platform::monotonicMs();
            ChatCallResponse res2 = executeChatCompletion(r2);
            const uint64_t dt2 = platform::monotonicMs() - t2;
            EXPECT_TRUE(res2.ok);
            EXPECT_EQ(raceHits.load(), 2);
            EXPECT_EQ(res2.assistantText, std::string("hedge-fast"));
            EXPECT_TRUE(dt2 < 2700);

            // 6g-3) Immediate HTTP 400 auth error fails fast with zero hedge
            resetAdaptiveHedgeStateForTests();
            raceHits.store(0);
            ChatCallRequest r3 = r1;
            r3.userText = "bad-auth";
            ChatCallResponse res3 = executeChatCompletion(r3);
            EXPECT_TRUE(!res3.ok);
            EXPECT_EQ(raceHits.load(), 1);

            raceSrv.stop();
        }

        // 6h) Local TTS /tts PCM16 streaming, odd-byte alignment, WAV header stripping, 0ms disk cache & cancel
        {
            std::atomic<int> ttsHits{ 0 };
            std::string pcmA(2400, '\0');
            for (size_t i = 0; i < pcmA.size(); ++i) {
                pcmA[i] = static_cast<char>((i * 37) & 0xFF);
            }
            std::string pcmB(1200, '\0');
            for (size_t i = 0; i < pcmB.size(); ++i) {
                pcmB[i] = static_cast<char>((i * 19 + 5) & 0xFF);
            }
            // Minimal 44-byte RIFF/WAVE header around pcmB
            std::string wavB;
            wavB.resize(44 + pcmB.size(), '\0');
            std::memcpy(wavB.data(), "RIFF", 4);
            uint32_t riffSz = static_cast<uint32_t>(36 + pcmB.size());
            std::memcpy(wavB.data() + 4, &riffSz, 4);
            std::memcpy(wavB.data() + 8, "WAVEfmt ", 8);
            uint32_t fmtSz = 16; uint16_t fmtTag = 1, ch = 1, align = 2, bps = 16;
            uint32_t sr = 24000, byteRate = 48000;
            std::memcpy(wavB.data() + 16, &fmtSz, 4);
            std::memcpy(wavB.data() + 20, &fmtTag, 2);
            std::memcpy(wavB.data() + 22, &ch, 2);
            std::memcpy(wavB.data() + 24, &sr, 4);
            std::memcpy(wavB.data() + 28, &byteRate, 4);
            std::memcpy(wavB.data() + 32, &align, 2);
            std::memcpy(wavB.data() + 34, &bps, 2);
            std::memcpy(wavB.data() + 36, "data", 4);
            uint32_t dataSz = static_cast<uint32_t>(pcmB.size());
            std::memcpy(wavB.data() + 40, &dataSz, 4);
            std::memcpy(wavB.data() + 44, pcmB.data(), pcmB.size());

            LoopbackMockServer localTtsSrv;
            bool startedLocalTts = localTtsSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
                if (req.path == "/tts") {
                    ++ttsHits;
                    MockHttpResponse r;
                    r.status = 200;
                    if (req.body.find("\"wavwrap\"") != std::string::npos) {
                        r.contentType = "audio/wav";
                        // Split right inside the 44-byte WAV header and PCM body
                        r.streamChunks = { wavB.substr(0, 17), wavB.substr(17, 40), wavB.substr(57) };
                        return r;
                    }
                    r.contentType = "audio/pcm;rate=24000;encoding=signed-int;bits=16";
                    // Deliberate odd-byte chunk split (513 + 700 + rest) to test 16-bit alignment carry buffer
                    r.streamChunks = { pcmA.substr(0, 513), pcmA.substr(513, 700), pcmA.substr(1213) };
                    return r;
                }
                return { 404, "text/plain", "not found" };
            });
            EXPECT_TRUE(startedLocalTts);

            std::string cacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_local_tts_cache_test");
            std::error_code ec;
            std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);

            TtsLocalConfig lcfg;
            lcfg.enabled = true;
            lcfg.modelId = "kokoro-82m";
            lcfg.displayName = "Kokoro 82M";
            lcfg.modelPath = "dummy_kokoro.gguf";
            lcfg.accent = "us";
            lcfg.serverExe = "C:\\nonexistent\\llama-server.exe";
            const std::string ttsEndpoint = localTtsSrv.baseUrl() + "/tts";
            const LocalTtsRequestPlan planA = planLocalTtsRequest(lcfg, "homeostasis");

            // 1) Raw PCM16 streaming with odd-byte split -> exact reassembly + WAV cached
            std::string receivedA;
            bool allEvenChunks = true;
            uint32_t receivedSrA = 0;
            TtsStreamResult ra1 = streamLocalTtsFromEndpoint(
                ttsEndpoint, lcfg, planA, "homeostasis",
                [&](const uint8_t* d, size_t n, uint32_t sr) -> bool {
                    if ((n & 1u) != 0) allEvenChunks = false;
                    receivedSrA = sr;
                    receivedA.append(reinterpret_cast<const char*>(d), n);
                    return true;
                },
                nullptr, cacheDir);
            EXPECT_TRUE(ra1.ok && !ra1.fromCache && allEvenChunks && receivedSrA == 24000);
            EXPECT_EQ(ttsHits.load(), 1);
            EXPECT_EQ(receivedA, pcmA);

            // 2) Second call serves from 0ms disk cache with ZERO HTTP hits!
            std::string receivedA2;
            TtsStreamResult ra2 = streamLocalTtsFromEndpoint(
                ttsEndpoint, lcfg, planA, "homeostasis",
                [&](const uint8_t* d, size_t n, uint32_t) -> bool {
                    receivedA2.append(reinterpret_cast<const char*>(d), n);
                    return true;
                },
                nullptr, cacheDir);
            EXPECT_TRUE(ra2.ok && ra2.fromCache);
            EXPECT_EQ(ttsHits.load(), 1);
            EXPECT_EQ(receivedA2, pcmA);

            // 3) LocalTtsRuntime serves cached audio BEFORE attempting to spawn llama-server (0 RAM, 0 process!)
            LocalTtsRuntime rt;
            std::string receivedA3;
            TtsStreamResult ra3 = rt.synthesizeStream(
                lcfg, "homeostasis",
                [&](const uint8_t* d, size_t n, uint32_t) -> bool {
                    receivedA3.append(reinterpret_cast<const char*>(d), n);
                    return true;
                },
                nullptr, cacheDir);
            EXPECT_TRUE(ra3.ok && ra3.fromCache && !rt.isRunning());
            EXPECT_EQ(receivedA3, pcmA);

            // 4) Unsupported language short-circuits BEFORE spawning llama-server
            TtsStreamResult rZh = rt.synthesizeStream(lcfg, "\xE4\xBD\xA0\xE5\xA5\xBD", nullptr, nullptr, cacheDir);
            EXPECT_TRUE(!rZh.ok && rZh.unsupportedLanguage && !rt.isRunning());

            // 5) WAV-wrapped /tts response strips header cleanly and caches valid PCM16
            std::string receivedB;
            const LocalTtsRequestPlan planB = planLocalTtsRequest(lcfg, "wavwrap");
            TtsStreamResult rb1 = streamLocalTtsFromEndpoint(
                ttsEndpoint, lcfg, planB, "wavwrap",
                [&](const uint8_t* d, size_t n, uint32_t) -> bool {
                    receivedB.append(reinterpret_cast<const char*>(d), n);
                    return true;
                },
                nullptr, cacheDir);
            EXPECT_TRUE(rb1.ok && !rb1.fromCache);
            EXPECT_EQ(ttsHits.load(), 2);
            EXPECT_EQ(receivedB, pcmB);

            // 6) Pre-cancelled flag aborts immediately with 0 HTTP hits
            std::atomic<bool> preCancel{ true };
            const LocalTtsRequestPlan planC = planLocalTtsRequest(lcfg, "uncached_word");
            TtsStreamResult rCan = streamLocalTtsFromEndpoint(
                ttsEndpoint, lcfg, planC, "uncached_word", nullptr, &preCancel, cacheDir);
            EXPECT_TRUE(!rCan.ok && rCan.cancelled);
            EXPECT_EQ(ttsHits.load(), 2);

            std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
            localTtsSrv.stop();
        }

        // 6i) Optional live end-to-end verification of production LocalTtsRuntime with real GGUF models
        //     (run via HOVERDICT_LIVE_LOCAL_TTS_DIR=<dir containing kokoro_gguf/ lfm3/ tiny_voca/>)
        std::string liveDirStr;
#ifdef _WIN32
        {
            char* buf = nullptr;
            size_t len = 0;
            if (_dupenv_s(&buf, &len, "HOVERDICT_LIVE_LOCAL_TTS_DIR") == 0 && buf) {
                liveDirStr = buf;
                std::free(buf);
            }
        }
#else
        if (const char* envVal = std::getenv("HOVERDICT_LIVE_LOCAL_TTS_DIR")) {
            liveDirStr = envVal;
        }
#endif
        if (!liveDirStr.empty()) {
            std::filesystem::path root = fsPathFromUtf8(liveDirStr);
            std::string serverExe = pathToUtf8(std::filesystem::current_path() / "release" / "runtime" / "llama-server.exe");
            if (!fileExistsUtf8(serverExe)) {
                serverExe = pathToUtf8(std::filesystem::current_path() / "runtime" / "llama-server.exe");
            }
            EXPECT_TRUE(fileExistsUtf8(serverExe));

            std::string liveCache = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_live_local_tts_cache");
            std::error_code ec;
            std::filesystem::remove_all(fsPathFromUtf8(liveCache), ec);

            struct LiveModelCase {
                const char* id;
                std::filesystem::path relModel;
                std::filesystem::path relMmproj;
                const char* word1;
                const char* word2;
                const char* sent;
                const char* zhText;
                bool expectZhSupported;
            };
            const LiveModelCase cases[] = {
                { "kokoro-82m",
                  root / "kokoro_gguf" / "Kokoro-82M-F32.gguf",
                  root / "kokoro_gguf" / "mmproj-Kokoro-82M-F16.gguf",
                  "hello", "homeostasis", "The quick brown fox jumps over the lazy dog.",
                  "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD", false },
                { "tiny-voca-4.5m",
                  root / "tiny_voca" / "tiny-voca-F32.gguf",
                  root / "tiny_voca" / "mmproj-tiny-voca-F32.gguf",
                  "hello", "homeostasis", "The quick brown fox jumps over the lazy dog.",
                  "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD", false },
                { "lfm3-audio-2b-q4_k_m",
                  root / "lfm3" / "LFM3-Audio-2B-Q4_K_M.gguf",
                  root / "lfm3" / "mmproj-LFM3-Audio-2B-Q4_K_M.gguf",
                  "hello", "homeostasis", "The quick brown fox jumps over the lazy dog.",
                  "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD", true },
            };

            LocalTtsRuntime rt;
            int liveRan = 0;
            for (const auto& mc : cases) {
                std::string mPath = pathToUtf8(mc.relModel);
                std::string mmPath = pathToUtf8(mc.relMmproj);
                if (!fileExistsUtf8(mPath) || !fileExistsUtf8(mmPath)) continue;
                ++liveRan;

                TtsLocalConfig lcfg;
                lcfg.enabled = true;
                lcfg.modelId = mc.id;
                lcfg.displayName = mc.id;
                lcfg.alias = mc.id;
                lcfg.modelPath = mPath;
                lcfg.mmprojPath = mmPath;
                lcfg.accent = "us";
                lcfg.serverExe = serverExe;
                applyIdealManagedLlamaDefaults(lcfg.llamaCfg);
                EXPECT_TRUE(!rt.isRunning()); // Lazy: 0 RAM before first speak!

                auto runTimed = [&](const char* txt, double& outTtfaMs, double& outTotalMs, size_t& outBytes) {
                    outTtfaMs = -1.0;
                    outBytes = 0;
                    auto t0 = std::chrono::steady_clock::now();
                    TtsStreamResult res = rt.synthesizeStream(
                        lcfg, txt,
                        [&](const uint8_t*, size_t n, uint32_t) -> bool {
                            if (outTtfaMs < 0.0 && n > 0) {
                                outTtfaMs = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - t0).count();
                            }
                            outBytes += n;
                            return true;
                        },
                        nullptr, liveCache);
                    outTotalMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
                    return res;
                };

                double ttfaCold = 0, totCold = 0, ttfaWarm = 0, totWarm = 0, ttfaSent = 0, totSent = 0, ttfaCache = 0, totCache = 0;
                size_t bCold = 0, bWarm = 0, bSent = 0, bCache = 0;
                auto rCold  = runTimed(mc.word1, ttfaCold, totCold, bCold);
                auto rWarm  = runTimed(mc.word2, ttfaWarm, totWarm, bWarm);
                auto rSent  = runTimed(mc.sent,  ttfaSent, totSent, bSent);
                auto rCache = runTimed(mc.word2, ttfaCache, totCache, bCache);

                double ttfaZh = 0, totZh = 0; size_t bZh = 0;
                auto rZh = runTimed(mc.zhText, ttfaZh, totZh, bZh);

                std::cout << "[LIVE LOCAL TTS] " << mc.id
                          << " pid=" << rt.processId()
                          << " cold(ttfa=" << static_cast<int>(ttfaCold) << "ms tot=" << static_cast<int>(totCold) << "ms bytes=" << bCold << ")"
                          << " warm(ttfa=" << static_cast<int>(ttfaWarm) << "ms tot=" << static_cast<int>(totWarm) << "ms bytes=" << bWarm << ")"
                          << " sent(ttfa=" << static_cast<int>(ttfaSent) << "ms tot=" << static_cast<int>(totSent) << "ms bytes=" << bSent << ")"
                          << " cache(tot=" << totCache << "ms fromCache=" << rCache.fromCache << ")"
                          << " zh(ok=" << rZh.ok << " unsup=" << rZh.unsupportedLanguage << " tot=" << static_cast<int>(totZh) << "ms bytes=" << bZh << ")"
                          << (rCold.ok ? "" : (" coldErr=" + rCold.error)) << "\n";

                EXPECT_TRUE(rCold.ok && bCold > 4000);
                EXPECT_TRUE(rWarm.ok && bWarm > 4000);
                EXPECT_TRUE(rSent.ok && bSent > 20000);
                EXPECT_TRUE(rCache.ok && rCache.fromCache && bCache == bWarm && totCache < 25.0);
                if (mc.expectZhSupported) {
                    EXPECT_TRUE(rZh.ok && bZh > 4000);
                } else {
                    EXPECT_TRUE(!rZh.ok && rZh.unsupportedLanguage);
                }
                EXPECT_TRUE(rt.isRunning());

                // Verify immediate idle auto-unload frees llama-server cleanly back to 0 RAM / 0 child processes
                EXPECT_TRUE(rt.unloadIfIdle(platform::monotonicMs() + 1000, 10));
                EXPECT_TRUE(!rt.isRunning());

                // Verify cached audio still plays in <25ms with ZERO server relaunch!
                double ttfaNoSrv = 0, totNoSrv = 0; size_t bNoSrv = 0;
                auto rNoSrv = runTimed(mc.word1, ttfaNoSrv, totNoSrv, bNoSrv);
                EXPECT_TRUE(rNoSrv.ok && rNoSrv.fromCache && !rt.isRunning() && bNoSrv == bCold);
            }
            EXPECT_EQ(liveRan, 3);
            rt.stopImmediate();
            std::filesystem::remove_all(fsPathFromUtf8(liveCache), ec);
        }
    }

    // 7. External Local (Ollama / LM Studio / Custom) Equal TTS & ASR Support:
    //    config persistence, keyless External TTS (pcm->wav auto-downgrade, streaming 0xFFFFFFFF stereo/22050Hz WAV,
    //    /v1/audio/speech -> /tts auto-fallback), External ASR (/v1/audio/transcriptions, /inference, chat audio),
    //    Ollama omni colon tags & /api/show audio capability, and Auto-Detect model role separation.
    {
        resetCloudTtsCapCacheForTests();
        resetEndpointCapCacheForTests();

        // 7a) Config round-trip & inheritance for External Local ASR + TTS
        {
            std::wstring cfgPath = tempTestDirW() + L"hoverdict_ext_asr_tts_cfg_test.json";
            AppConfig c1;
            c1.ai.enabled = true;
            c1.ai.provider = "external_local";
            c1.ai.externalEndpoint = "http://127.0.0.1:11434/v1/chat/completions";
            c1.ai.externalModel = "qwen3.5:4b";
            c1.ai.externalApiKey = "local-shared-key";
            c1.ai.externalAsrMode = "external";
            c1.ai.externalAsrEndpoint = "http://127.0.0.1:8000/v1/audio/transcriptions";
            c1.ai.externalAsrModel = "Systran/faster-whisper-small";
            c1.ai.externalTtsMode = "external";
            c1.ai.externalTtsEndpoint = ""; // inherits externalEndpoint
            c1.ai.externalTtsModel = "kokoro";
            c1.ai.externalTtsVoice = "";
            c1.ttsAccent = "uk";
            EXPECT_TRUE(saveConfig(cfgPath, c1));

            AppConfig c2;
            EXPECT_TRUE(loadConfig(cfgPath, c2));
            EXPECT_EQ(c2.ai.externalAsrMode, std::string("external"));
            EXPECT_EQ(c2.ai.externalAsrEndpoint, std::string("http://127.0.0.1:8000/v1/audio/transcriptions"));
            EXPECT_EQ(c2.ai.externalAsrModel, std::string("Systran/faster-whisper-small"));
            EXPECT_EQ(c2.ai.effectiveExternalAsrApiKey(), std::string("local-shared-key"));
            EXPECT_EQ(c2.ai.externalTtsMode, std::string("external"));
            EXPECT_EQ(c2.ai.effectiveExternalTtsEndpoint(), std::string("http://127.0.0.1:11434/v1/chat/completions"));
            EXPECT_EQ(c2.ai.externalTtsModel, std::string("kokoro"));

            // Keyless External TTS config + UK Kokoro voice default
            c2.ai.externalApiKey.clear();
            TtsCloudConfig extTts = TtsCloudConfig::fromAppConfig(c2);
            EXPECT_TRUE(extTts.isUsable() && extTts.allowEmptyApiKey && extTts.apiKey.empty());
            EXPECT_EQ(extTts.voice, std::string("bf_emma"));

            // External Local with externalTtsMode == "builtin" activates Local Neural GGUF TTS
            std::wstring fakeGguf = tempTestDirW() + L"hoverdict_ext_fake_kokoro.gguf";
            {
                std::ofstream f(fsPathFromWide(fakeGguf), std::ios::binary | std::ios::trunc);
                f << "GGUF";
            }
            InstalledModel kokoro;
            kokoro.id = "kokoro-82m";
            kokoro.displayName = "Kokoro 82M";
            kokoro.role = ModelRole::TextToSpeech;
            kokoro.modelPath = wideToUtf8(fakeGguf);
            c2.ai.externalTtsMode = "builtin";
            c2.ai.activeTtsModelId = "kokoro-82m";
            EXPECT_TRUE(!TtsCloudConfig::fromAppConfig(c2).isUsable());
            EXPECT_TRUE(TtsLocalConfig::fromAppConfig(c2, { kokoro }).isUsable());
            removeFileIfExistsW(fakeGguf);
            removeFileIfExistsW(cfgPath);
        }

        // 7b) Ollama omni colon tags, /v1/audio/transcriptions URL preservation, and /api/show audio capability
        {
            EXPECT_TRUE(isAudioCapableOmniModelName("gemma4:e2b"));
            EXPECT_TRUE(isAudioCapableOmniModelName("gemma4:e4b"));
            EXPECT_TRUE(isAudioCapableOmniModelName("gemma-4:12b"));
            EXPECT_TRUE(isAudioCapableOmniModelName("gemma3n:e4b"));
            EXPECT_TRUE(isAudioCapableOmniModelName("qwen2.5_omni:7b"));
            EXPECT_TRUE(!isAudioCapableOmniModelName("gemma4:27b"));
            EXPECT_TRUE(!isAudioCapableOmniModelName("qwen3.5:4b"));

            EXPECT_EQ(buildAudioTranscriptionsUrl("http://127.0.0.1:8000/v1/audio/transcriptions"),
                      std::string("http://127.0.0.1:8000/v1/audio/transcriptions"));
            EXPECT_EQ(buildAudioTranscriptionsUrl("http://127.0.0.1:8080/inference"),
                      std::string("http://127.0.0.1:8080/inference"));
            EXPECT_EQ(buildAudioTranscriptionsUrl("http://127.0.0.1:11434/v1/chat/completions"),
                      std::string("http://127.0.0.1:11434/v1/audio/transcriptions"));
            EXPECT_EQ(buildOpenAiTtsUrl("http://127.0.0.1:8000/openai/v1/chat/completions"),
                      std::string("http://127.0.0.1:8000/openai/v1/audio/speech"));
            EXPECT_EQ(buildOpenAiTtsUrl("http://127.0.0.1:8085/tts"),
                      std::string("http://127.0.0.1:8085/tts"));
        }

        // 7c) Live Mock External TTS Server: keyless pcm->wav 422 downgrade + 0xFFFFFFFF streaming 22050Hz stereo WAV
        //     + /v1/audio/speech 404 -> /tts fallback
        {
            std::atomic<int> pcmHits{ 0 }, wavHits{ 0 }, llamaTtsHits{ 0 };
            const size_t numFrames = 600;
            std::string stereoWav(44 + numFrames * 4, '\0');
            std::memcpy(stereoWav.data(), "RIFF", 4);
            uint32_t unknownSize = 0xFFFFFFFFu;
            std::memcpy(stereoWav.data() + 4, &unknownSize, 4);
            std::memcpy(stereoWav.data() + 8, "WAVEfmt ", 8);
            uint32_t fmtSz = 16, sr = 22050, byteRate = 22050 * 4;
            uint16_t fmtTag = 1, ch = 2, align = 4, bps = 16;
            std::memcpy(stereoWav.data() + 16, &fmtSz, 4);
            std::memcpy(stereoWav.data() + 20, &fmtTag, 2);
            std::memcpy(stereoWav.data() + 22, &ch, 2);
            std::memcpy(stereoWav.data() + 24, &sr, 4);
            std::memcpy(stereoWav.data() + 28, &byteRate, 4);
            std::memcpy(stereoWav.data() + 32, &align, 2);
            std::memcpy(stereoWav.data() + 34, &bps, 2);
            std::memcpy(stereoWav.data() + 36, "data", 4);
            std::memcpy(stereoWav.data() + 40, &unknownSize, 4);
            for (size_t i = 0; i < numFrames; ++i) {
                int16_t left = 2000, right = 4000;
                std::memcpy(stereoWav.data() + 44 + i * 4, &left, 2);
                std::memcpy(stereoWav.data() + 44 + i * 4 + 2, &right, 2);
            }

            LoopbackMockServer extTtsSrv(false, /*concurrent=*/true);
            bool startedExtTts = extTtsSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
                if (req.path == "/v1/audio/speech") {
                    if (req.body.find("\"llama-only\"") != std::string::npos) {
                        return { 404, "application/json", R"({"error":"not found"})" };
                    }
                    if (req.body.find("\"response_format\":\"pcm\"") != std::string::npos) {
                        ++pcmHits;
                        return { 422, "application/json", R"({"detail":"Input should be 'mp3', 'wav', or 'opus'"})" };
                    }
                    ++wavHits;
                    MockHttpResponse r;
                    r.status = 200;
                    r.contentType = "audio/wav";
                    r.streamChunks = { stereoWav.substr(0, 19), stereoWav.substr(19, 30), stereoWav.substr(49) };
                    return r;
                }
                if (req.path == "/tts") {
                    ++llamaTtsHits;
                    std::string rawPcm(1600, '\x12');
                    return { 200, "audio/pcm", rawPcm };
                }
                return { 404, "text/plain", "not found" };
            });
            EXPECT_TRUE(startedExtTts);

            std::string cacheDir = pathToUtf8(fsPathFromWide(tempTestDirW()) / "hoverdict_ext_tts_cache_test");
            std::error_code ec;
            std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);

            AppConfig appCfg;
            appCfg.ai.enabled = true;
            appCfg.ai.provider = "external_local";
            appCfg.ai.externalEndpoint = extTtsSrv.baseUrl() + "/v1/chat/completions";
            appCfg.ai.externalTtsMode = "external";
            appCfg.ai.externalTtsModel = "kokoro";
            TtsCloudConfig tcfg = TtsCloudConfig::fromAppConfig(appCfg);
            EXPECT_TRUE(tcfg.isUsable());

            uint32_t gotSr = 0;
            TtsStreamResult tr1 = synthesizeCloudTtsStream(
                tcfg, "word_one",
                [&](const uint8_t*, size_t, uint32_t s) { gotSr = s; return true; },
                nullptr, cacheDir);
            EXPECT_TRUE(tr1.ok && gotSr == 22050 && tr1.sampleRate == 22050);
            EXPECT_EQ(tr1.fullPcm.size(), numFrames * 2);
            int16_t firstSample = 0;
            std::memcpy(&firstSample, tr1.fullPcm.data(), 2);
            EXPECT_EQ(firstSample, static_cast<int16_t>(3000));
            EXPECT_EQ(pcmHits.load(), 1);
            EXPECT_EQ(wavHits.load(), 1);

            // Second word skips "pcm" 422 directly via cached wav preference!
            TtsStreamResult tr2 = synthesizeCloudTtsStream(tcfg, "word_two", nullptr, nullptr, cacheDir);
            EXPECT_TRUE(tr2.ok);
            EXPECT_EQ(pcmHits.load(), 1);
            EXPECT_EQ(wavHits.load(), 2);

            // Base URL pointing at llama-server (404 on /v1/audio/speech) falls back to /tts & caches!
            appCfg.ai.externalTtsModel = "llama-only";
            TtsCloudConfig llamaTcfg = TtsCloudConfig::fromAppConfig(appCfg);
            TtsStreamResult tr3 = synthesizeCloudTtsStream(llamaTcfg, "hello", nullptr, nullptr, "-");
            EXPECT_TRUE(tr3.ok);
            EXPECT_EQ(llamaTtsHits.load(), 1);

            std::filesystem::remove_all(fsPathFromUtf8(cacheDir), ec);
            extTtsSrv.stop();
            resetCloudTtsCapCacheForTests();
        }

        // 7d) Live Mock Ollama + External ASR Server: Auto-Detect role separation, /api/show audio capability,
        //     resolveCaptionRoute, testExternalAsrConnection, and LocalSpeechStream direct Whisper multipart
        {
            std::atomic<int> transcribeHits{ 0 }, chatHits{ 0 };
            LoopbackMockServer extAsrSrv(false, /*concurrent=*/true);
            bool startedExtAsr = extAsrSrv.start([&](const MockHttpRequest& req) -> MockHttpResponse {
                if (req.path == "/api/tags") {
                    return { 200, "application/json",
                             R"({"models":[{"name":"whisper:large-v3"},{"name":"kokoro-tts:latest"},{"name":"custom-omni:4b"}]})" };
                }
                if (req.path == "/api/show") {
                    return { 200, "application/json", R"({"capabilities":["completion","vision","audio"]})" };
                }
                if (req.path == "/v1/audio/transcriptions") {
                    ++transcribeHits;
                    return { 200, "application/json", R"({"text":"Hello from external Whisper"})" };
                }
                if (req.path == "/v1/chat/completions") {
                    ++chatHits;
                    return { 404, "application/json", R"({"error":"chat not supported on whisper server"})" };
                }
                return { 404, "text/plain", "not found" };
            });
            EXPECT_TRUE(startedExtAsr);

            auto det = LocalRuntimeManager::probeEndpointModels(extAsrSrv.baseUrl());
            EXPECT_TRUE(det.found && det.isOllama);
            EXPECT_EQ(det.suggestedVlmModel, std::string("custom-omni:4b"));
            EXPECT_EQ(det.suggestedAsrModel, std::string("whisper:large-v3"));
            EXPECT_EQ(det.suggestedTtsModel, std::string("kokoro-tts:latest"));

            std::wstring emptyModelsDir = tempTestDirW() + L"hoverdict_empty_models_ext_test";
            std::error_code ec;
            std::filesystem::remove_all(fsPathFromWide(emptyModelsDir), ec);
            ModelManager emptyMm(emptyModelsDir);

            AppConfig omniCfg;
            omniCfg.ai.enabled = true;
            omniCfg.ai.provider = "external_local";
            omniCfg.ai.externalEndpoint = extAsrSrv.baseUrl() + "/v1/chat/completions";
            omniCfg.ai.externalModel = "custom-omni:4b";
            probeOllamaModelCapabilities(omniCfg.ai.externalEndpoint, omniCfg.ai.externalModel);
            EXPECT_TRUE(endpointModelSupportsOllamaAudio(omniCfg.ai.externalEndpoint, omniCfg.ai.externalModel));
            auto rOmni = resolveCaptionRoute(omniCfg, emptyMm);
            EXPECT_TRUE(rOmni.kind == CaptionRouteKind::SinglePassLocalOmni);
            EXPECT_EQ(rOmni.primaryModel, std::string("custom-omni:4b"));

            AppConfig twoStageCfg = omniCfg;
            twoStageCfg.ai.externalAsrMode = "external";
            twoStageCfg.ai.externalAsrEndpoint = extAsrSrv.baseUrl() + "/v1/audio/transcriptions";
            twoStageCfg.ai.externalAsrModel = "whisper-large-v3";
            auto rExtAsr = resolveCaptionRoute(twoStageCfg, emptyMm);
            EXPECT_TRUE(rExtAsr.kind == CaptionRouteKind::TwoStageLocalSpeech);
            EXPECT_EQ(rExtAsr.externalSpeechEndpoint, twoStageCfg.ai.externalAsrEndpoint);
            EXPECT_EQ(rExtAsr.externalSpeechModel, std::string("whisper-large-v3"));
            EXPECT_EQ(rExtAsr.translateModel, std::string("custom-omni:4b"));

            std::string probeErr;
            EXPECT_TRUE(testExternalAsrConnection(twoStageCfg, probeErr));
            EXPECT_TRUE(probeErr.empty());
            EXPECT_EQ(transcribeHits.load(), 1);
            EXPECT_EQ(chatHits.load(), 0);

            LocalSpeechStream stream;
            std::string gotFinal;
            std::atomic<bool> doneFinal{ false };
            LocalSpeechStream::Callbacks cbs;
            cbs.onTurnUpdate = [&](uint64_t, const CaptionTurnUpdate& upd) {
                if (upd.isFinal && !upd.fullText.empty()) {
                    gotFinal = upd.fullText;
                    doneFinal.store(true, std::memory_order_release);
                }
            };
            stream.setCallbacks(std::move(cbs));
            auto cancel = std::make_shared<std::atomic<bool>>(false);
            stream.configureSession(1, twoStageCfg, InstalledModel{}, cancel, false,
                                    rExtAsr.externalSpeechEndpoint, rExtAsr.externalSpeechModel, "");
            std::vector<int16_t> voiced(7200, 0);
            for (size_t i = 0; i < voiced.size(); ++i) {
                voiced[i] = static_cast<int16_t>((i % 36 < 18) ? 7000 : -7000);
            }
            stream.pushPcm16(voiced.data(), voiced.size(), true);
            stream.flushActiveSpeech();
            const uint64_t waitDeadline = platform::monotonicMs() + 8000ULL;
            while (!doneFinal.load(std::memory_order_acquire) && platform::monotonicMs() < waitDeadline) {
                platform::sleepMs(20);
            }
            stream.shutdownBlocking();
            stream.shutdownWorker();
            EXPECT_TRUE(doneFinal.load());
            EXPECT_EQ(gotFinal, std::string("Hello from external Whisper"));
            EXPECT_TRUE(!stream.isSpeechRuntimeRunning());
            EXPECT_EQ(chatHits.load(), 0);

            std::filesystem::remove_all(fsPathFromWide(emptyModelsDir), ec);
            extAsrSrv.stop();
        }
    }

    resetEndpointCapCacheForTests();
    resetAdaptiveHedgeStateForTests();
    httpResetConnectionPool();
}
