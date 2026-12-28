#include "test_net_mocks.h"

#include "audio/audio_codec.h"
#include "common/utf8.h"
#include "platform/platform.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using RawSock = SOCKET;
constexpr RawSock kInvalidRawSock = INVALID_SOCKET;
inline void closeRawSock(RawSock s) {
    if (s != INVALID_SOCKET) {
        shutdown(s, SD_BOTH);
        closesocket(s);
    }
}
inline void abortRawSock(RawSock s) {
    if (s != INVALID_SOCKET) {
        linger lg{ 1, 0 };
        setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&lg), sizeof(lg));
        closesocket(s);
    }
}
using RawSockLen = int;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using RawSock = int;
constexpr RawSock kInvalidRawSock = -1;
inline void closeRawSock(RawSock s) {
    if (s >= 0) {
        shutdown(s, SHUT_RDWR);
        close(s);
    }
}
inline void abortRawSock(RawSock s) {
    if (s >= 0) {
        linger lg{ 1, 0 };
        setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&lg), sizeof(lg));
        close(s);
    }
}
using RawSockLen = socklen_t;
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>

namespace hoverdict::test_mock {

namespace {

void ensureWinsockInitialized() {
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
#endif
}

void setSocketTimeouts(RawSock s, int timeoutMs) {
#ifdef _WIN32
    DWORD tv = static_cast<DWORD>(std::max(1, timeoutMs));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
#ifdef SO_NOSIGPIPE
    int noSigPipe = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif
    timeval tv{};
    tv.tv_sec = static_cast<decltype(tv.tv_sec)>(timeoutMs / 1000);
    tv.tv_usec = static_cast<decltype(tv.tv_usec)>((timeoutMs % 1000) * 1000);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#endif
}

bool sendAllBytes(RawSock s, const void* data, size_t len) {
    const auto* p = static_cast<const char*>(data);
    size_t sent = 0;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (sent < len) {
        const int r = send(s, p + sent, static_cast<int>(len - sent), flags);
        if (r <= 0) return false;
        sent += static_cast<size_t>(r);
    }
    return true;
}

bool recvExactBytes(RawSock s, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        const int r = recv(s, reinterpret_cast<char*>(dst + got), static_cast<int>(len - got), 0);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

// Wait until either timeoutMs elapses, serverRunning becomes false, or peer closes/cancels socket `s`.
bool waitInterruptibleOrPeerClose(RawSock s, int timeoutMs, const std::atomic<bool>& serverRunning) {
    const uint64_t deadline = platform::monotonicMs() + static_cast<uint64_t>(std::max(0, timeoutMs));
    while (serverRunning.load(std::memory_order_acquire)) {
        const uint64_t now = platform::monotonicMs();
        if (now >= deadline) return true;
        const uint64_t rem = std::min<uint64_t>(25, deadline - now);
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>(rem * 1000);
#ifdef _WIN32
        const int nfds = 0;
#else
        const int nfds = static_cast<int>(s) + 1;
#endif
        const int sel = select(nfds, &rfds, nullptr, nullptr, &tv);
        if (sel > 0) {
            char probe = 0;
            const int n = recv(s, &probe, 1, MSG_PEEK);
            if (n <= 0) return false; // Peer disconnected / cancelled
        }
    }
    return false;
}

const char* httpReasonPhrase(int code) {
    switch (code) {
        case 200: return "OK";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 416: return "Range Not Satisfiable";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default:  return "Error";
    }
}

bool readHttpRequestFromSock(RawSock s, RecordedHttpRequest& out) {
    std::string buf;
    char tmp[4096];
    size_t headerEnd = std::string::npos;
    while (headerEnd == std::string::npos) {
        const int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        buf.append(tmp, static_cast<size_t>(n));
        headerEnd = buf.find("\r\n\r\n");
        if (buf.size() > 4 * 1024 * 1024) return false;
    }

    out.rawHeaders = buf.substr(0, headerEnd);
    const size_t firstLineEnd = out.rawHeaders.find("\r\n");
    const std::string reqLine = (firstLineEnd == std::string::npos)
        ? out.rawHeaders
        : out.rawHeaders.substr(0, firstLineEnd);
    const size_t sp1 = reqLine.find(' ');
    const size_t sp2 = (sp1 != std::string::npos) ? reqLine.find(' ', sp1 + 1) : std::string::npos;
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    out.method = reqLine.substr(0, sp1);
    out.path = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);

    out.headersLower.clear();
    if (firstLineEnd != std::string::npos) {
        size_t pos = firstLineEnd + 2;
        while (pos < out.rawHeaders.size()) {
            size_t eol = out.rawHeaders.find("\r\n", pos);
            if (eol == std::string::npos) eol = out.rawHeaders.size();
            const std::string line = out.rawHeaders.substr(pos, eol - pos);
            const size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string k = toLowerAscii(trimAscii(line.substr(0, colon)));
                std::string v = trimAscii(line.substr(colon + 1));
                out.headersLower[std::move(k)] = std::move(v);
            }
            pos = eol + 2;
        }
    }

    size_t contentLen = 0;
    auto clIt = out.headersLower.find("content-length");
    if (clIt != out.headersLower.end()) {
        contentLen = static_cast<size_t>(std::strtoull(clIt->second.c_str(), nullptr, 10));
    }

    out.body = buf.substr(headerEnd + 4);
    while (out.body.size() < contentLen) {
        const int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        out.body.append(tmp, static_cast<size_t>(n));
    }
    if (out.body.size() > contentLen && contentLen > 0) {
        out.body.resize(contentLen);
    }
    return true;
}

// Minimal RFC 3174 SHA-1 for RFC 6455 Sec-WebSocket-Accept handshake.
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

bool sendWsFrame(RawSock s, uint8_t opcode, const void* payload, size_t len, bool fin = true) {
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

bool readWsFrame(RawSock s, uint8_t& outOpcode, std::string& outPayload) {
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

} // namespace

// ============================================================================
// TestHttpMockServer
// ============================================================================

struct TestHttpMockServer::Impl {
    MockServerOptions opts;
    RawSock listenSock = kInvalidRawSock;
    int port = 0;
    std::atomic<bool> running{ false };

    mutable std::mutex mu;
    mutable std::condition_variable cv;
    Handler handler;
    std::vector<RecordedHttpRequest> history;
    int activeConns = 0;
    int peakConns = 0;

    std::mutex clientsMu;
    std::vector<RawSock> openClients;
    std::thread acceptThr;
    std::vector<std::thread> workerThrs;

    void registerClient(RawSock s) {
        std::lock_guard<std::mutex> lk(clientsMu);
        openClients.push_back(s);
    }

    bool unregisterClient(RawSock s) {
        std::lock_guard<std::mutex> lk(clientsMu);
        auto it = std::find(openClients.begin(), openClients.end(), s);
        if (it == openClients.end()) return false;
        openClients.erase(it);
        return true;
    }

    void handleClient(RawSock cli) {
        registerClient(cli);
        setSocketTimeouts(cli, 2500);

        while (running.load(std::memory_order_acquire)) {
            RecordedHttpRequest req;
            if (!readHttpRequestFromSock(cli, req)) break;

            Handler hCopy;
            {
                std::lock_guard<std::mutex> lk(mu);
                req.seq = history.size();
                history.push_back(req);
                ++activeConns;
                if (activeConns > peakConns) peakConns = activeConns;
                hCopy = handler;
                cv.notify_all();
            }

            struct ActiveDec {
                Impl* self;
                ~ActiveDec() {
                    std::lock_guard<std::mutex> lk(self->mu);
                    --self->activeConns;
                }
            } dec{ this };

            MockHttpReply reply = hCopy ? hCopy(req) : MockHttpReply::text(404, "not found");

            if (reply.fault == FaultAction::TcpResetBeforeHeaders) {
                if (unregisterClient(cli)) abortRawSock(cli);
                return;
            }
            if (reply.fault == FaultAction::HoldHeadersUntilCancelled) {
                waitInterruptibleOrPeerClose(cli, 10000, running);
                break;
            }
            if (reply.preHeaderDelayMs > 0) {
                if (!waitInterruptibleOrPeerClose(cli, reply.preHeaderDelayMs, running)) break;
            }

            const bool connKeepAlive = opts.keepAlive && !opts.concurrent &&
                reply.chunks.empty() && reply.fault == FaultAction::None &&
                toLowerAscii(req.header("connection")) != "close";

            std::ostringstream hdr;
            hdr << "HTTP/1.1 " << reply.status << " " << httpReasonPhrase(reply.status) << "\r\n"
                << "Content-Type: " << reply.contentType << "\r\n";
            for (const auto& kv : reply.extraHeaders) {
                hdr << kv.first << ": " << kv.second << "\r\n";
            }

            if (!reply.chunks.empty()) {
                hdr << "Transfer-Encoding: chunked\r\n"
                    << "Connection: close\r\n\r\n";
                const std::string headStr = hdr.str();
                if (!sendAllBytes(cli, headStr.data(), headStr.size())) break;
                bool ok = true;
                for (size_t i = 0; i < reply.chunks.size(); ++i) {
                    const auto& ch = reply.chunks[i];
                    if (ch.empty()) continue;
                    char hexBuf[32];
                    std::snprintf(hexBuf, sizeof(hexBuf), "%zx\r\n", ch.size());
                    std::string frame = std::string(hexBuf) + ch + "\r\n";
                    if (!sendAllBytes(cli, frame.data(), frame.size())) { ok = false; break; }
                    if (reply.fault == FaultAction::DropMidStream && i == 0) {
                        if (unregisterClient(cli)) abortRawSock(cli);
                        return;
                    }
                    if (reply.interChunkDelayMs > 0) {
                        if (!waitInterruptibleOrPeerClose(cli, reply.interChunkDelayMs, running)) { ok = false; break; }
                    }
                }
                if (ok) sendAllBytes(cli, "0\r\n\r\n", 5);
                break;
            } else {
                hdr << "Content-Length: " << reply.body.size() << "\r\n"
                    << "Connection: " << (connKeepAlive ? "keep-alive" : "close") << "\r\n\r\n";
                std::string raw = hdr.str();
                raw += reply.body;
                if (!sendAllBytes(cli, raw.data(), raw.size())) break;
                if (!connKeepAlive) break;
            }
        }

        if (unregisterClient(cli)) {
            closeRawSock(cli);
        }
    }

    void acceptLoop() {
        while (running.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listenSock, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 30000;
#ifdef _WIN32
            const int nfds = 0;
#else
            const int nfds = static_cast<int>(listenSock) + 1;
#endif
            if (select(nfds, &rfds, nullptr, nullptr, &tv) <= 0) continue;
            RawSock cli = accept(listenSock, nullptr, nullptr);
            if (cli == kInvalidRawSock) continue;
            if (opts.concurrent) {
                workerThrs.emplace_back([this, cli]() { handleClient(cli); });
            } else {
                handleClient(cli);
            }
        }
    }
};

TestHttpMockServer::TestHttpMockServer(MockServerOptions opts)
    : impl_(std::make_unique<Impl>()) {
    impl_->opts = opts;
}

TestHttpMockServer::~TestHttpMockServer() { stop(); }

bool TestHttpMockServer::start(Handler handler) {
    stop();
    ensureWinsockInitialized();
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->handler = std::move(handler);
        impl_->history.clear();
        impl_->activeConns = 0;
        impl_->peakConns = 0;
    }

    impl_->listenSock = socket(impl_->opts.ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (impl_->listenSock == kInvalidRawSock) return false;

    int reuse = 1;
    setsockopt(impl_->listenSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    if (impl_->opts.ipv6) {
        int v6only = 1;
        setsockopt(impl_->listenSock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_loopback;
        addr.sin6_port = 0;
        if (bind(impl_->listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closeRawSock(impl_->listenSock);
            impl_->listenSock = kInvalidRawSock;
            return false;
        }
        RawSockLen len = sizeof(addr);
        getsockname(impl_->listenSock, reinterpret_cast<sockaddr*>(&addr), &len);
        impl_->port = ntohs(addr.sin6_port);
    } else {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(impl_->listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closeRawSock(impl_->listenSock);
            impl_->listenSock = kInvalidRawSock;
            return false;
        }
        RawSockLen len = sizeof(addr);
        getsockname(impl_->listenSock, reinterpret_cast<sockaddr*>(&addr), &len);
        impl_->port = ntohs(addr.sin_port);
    }

    if (listen(impl_->listenSock, 32) != 0 || impl_->port <= 0) {
        closeRawSock(impl_->listenSock);
        impl_->listenSock = kInvalidRawSock;
        return false;
    }

    impl_->running.store(true, std::memory_order_release);
    impl_->acceptThr = std::thread([this]() { impl_->acceptLoop(); });
    return true;
}

void TestHttpMockServer::setHandler(Handler handler) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->handler = std::move(handler);
}

void TestHttpMockServer::stop() {
    impl_->running.store(false, std::memory_order_release);
    if (impl_->listenSock != kInvalidRawSock) {
        closeRawSock(impl_->listenSock);
        impl_->listenSock = kInvalidRawSock;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->clientsMu);
        for (RawSock s : impl_->openClients) closeRawSock(s);
        impl_->openClients.clear();
    }
    if (impl_->acceptThr.joinable()) impl_->acceptThr.join();
    for (auto& t : impl_->workerThrs) {
        if (t.joinable()) t.join();
    }
    impl_->workerThrs.clear();
}

int TestHttpMockServer::port() const { return impl_->port; }

std::string TestHttpMockServer::baseUrl() const {
    return (impl_->opts.ipv6 ? "http://[::1]:" : "http://127.0.0.1:") + std::to_string(impl_->port);
}

void TestHttpMockServer::clearHistory() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->history.clear();
    impl_->peakConns = 0;
}

size_t TestHttpMockServer::requestCount() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->history.size();
}

size_t TestHttpMockServer::requestCountForPath(const std::string& pathSubstr) const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    size_t n = 0;
    for (const auto& r : impl_->history) {
        if (r.path.find(pathSubstr) != std::string::npos) ++n;
    }
    return n;
}

int TestHttpMockServer::peakConcurrency() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->peakConns;
}

std::vector<RecordedHttpRequest> TestHttpMockServer::requests() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->history;
}

RecordedHttpRequest TestHttpMockServer::lastRequest() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->history.empty() ? RecordedHttpRequest{} : impl_->history.back();
}

bool TestHttpMockServer::waitForRequests(size_t minCount, int timeoutMs) const {
    std::unique_lock<std::mutex> lk(impl_->mu);
    return impl_->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                              [&]() { return impl_->history.size() >= minCount; });
}

bool TestHttpMockServer::waitForPathRequests(const std::string& pathSubstr, size_t minCount, int timeoutMs) const {
    std::unique_lock<std::mutex> lk(impl_->mu);
    return impl_->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() {
        size_t n = 0;
        for (const auto& r : impl_->history) {
            if (r.path.find(pathSubstr) != std::string::npos) ++n;
        }
        return n >= minCount;
    });
}

// ============================================================================
// LoopbackMockWsServer
// ============================================================================

bool LoopbackMockWsServer::ClientConn::sendText(const std::string& s) const {
    return sendWsFrame(static_cast<RawSock>(nativeHandle), 0x1, s.data(), s.size(), true);
}

bool LoopbackMockWsServer::ClientConn::sendBinary(const void* data, size_t len) const {
    return sendWsFrame(static_cast<RawSock>(nativeHandle), 0x2, data, len, true);
}

bool LoopbackMockWsServer::ClientConn::sendClose(uint16_t code, const std::string& reason) const {
    std::string body;
    body.push_back(static_cast<char>((code >> 8) & 0xFFu));
    body.push_back(static_cast<char>(code & 0xFFu));
    body += reason;
    return sendWsFrame(static_cast<RawSock>(nativeHandle), 0x8, body.data(), body.size(), true);
}

bool LoopbackMockWsServer::ClientConn::recvMsg(uint8_t& outOpcode, std::string& outPayload) const {
    return readWsFrame(static_cast<RawSock>(nativeHandle), outOpcode, outPayload);
}

void LoopbackMockWsServer::ClientConn::closeTcp() const {
    closeRawSock(static_cast<RawSock>(nativeHandle));
}

struct LoopbackMockWsServer::Impl {
    RawSock listenSock = kInvalidRawSock;
    int port = 0;
    std::atomic<bool> stopFlag{ false };
    SessionHandler handler;
    HandshakeFilter filter;

    mutable std::mutex mu;
    mutable std::condition_variable cv;
    int totalConns = 0;
    std::unordered_map<int, int> audioChunksByConn;

    std::mutex clientsMu;
    std::vector<RawSock> activeClients;
    std::thread acceptThr;
    std::vector<std::thread> workers;

    void handleClient(RawSock client) {
        {
            std::lock_guard<std::mutex> lk(clientsMu);
            activeClients.push_back(client);
        }

        std::string req;
        char buf[2048];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
            const int r = recv(client, buf, sizeof(buf), 0);
            if (r <= 0) break;
            req.append(buf, static_cast<size_t>(r));
        }
        const size_t eol = req.find("\r\n");
        const std::string reqLine = (eol != std::string::npos) ? req.substr(0, eol) : req;

        int cid = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            cid = ++totalConns;
            cv.notify_all();
        }

        int status = 101;
        std::string rejectBody;
        if (filter) {
            status = filter(reqLine, req, rejectBody);
        }

        if (status != 101) {
            std::ostringstream oss;
            oss << "HTTP/1.1 " << status << " " << httpReasonPhrase(status) << "\r\n"
                << "Content-Type: application/json\r\n"
                << "Content-Length: " << rejectBody.size() << "\r\n"
                << "Connection: close\r\n\r\n"
                << rejectBody;
            const std::string resp = oss.str();
            sendAllBytes(client, resp.data(), resp.size());
        } else {
            std::string wsKey;
            const std::string lowReq = toLowerAscii(req);
            const size_t keyPos = lowReq.find("sec-websocket-key:");
            if (keyPos != std::string::npos) {
                size_t vStart = keyPos + 18;
                while (vStart < req.size() && (req[vStart] == ' ' || req[vStart] == '\t')) ++vStart;
                const size_t vEnd = req.find("\r\n", vStart);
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
                if (sendAllBytes(client, resp.data(), resp.size())) {
                    ClientConn cc{ cid, static_cast<intptr_t>(client), reqLine, req };
                    if (handler) handler(cc);
                }
            }
        }

        bool shouldClose = false;
        {
            std::lock_guard<std::mutex> lk(clientsMu);
            auto it = std::find(activeClients.begin(), activeClients.end(), client);
            if (it != activeClients.end()) {
                activeClients.erase(it);
                shouldClose = true;
            }
        }
        if (shouldClose) closeRawSock(client);
    }

    void acceptLoop() {
        while (!stopFlag.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listenSock, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 30000;
#ifdef _WIN32
            const int nfds = 0;
#else
            const int nfds = static_cast<int>(listenSock) + 1;
#endif
            if (select(nfds, &rfds, nullptr, nullptr, &tv) <= 0) continue;
            RawSock client = accept(listenSock, nullptr, nullptr);
            if (client == kInvalidRawSock) continue;
            workers.emplace_back([this, client]() { handleClient(client); });
        }
    }
};

LoopbackMockWsServer::LoopbackMockWsServer() : impl_(std::make_unique<Impl>()) {}
LoopbackMockWsServer::~LoopbackMockWsServer() { stop(); }

bool LoopbackMockWsServer::start(SessionHandler handler, HandshakeFilter filter) {
    stop();
    ensureWinsockInitialized();
    impl_->handler = std::move(handler);
    impl_->filter = std::move(filter);
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->totalConns = 0;
        impl_->audioChunksByConn.clear();
    }

    impl_->listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (impl_->listenSock == kInvalidRawSock) return false;
    int opt = 1;
    setsockopt(impl_->listenSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(impl_->listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(impl_->listenSock, 16) != 0) {
        closeRawSock(impl_->listenSock);
        impl_->listenSock = kInvalidRawSock;
        return false;
    }

    sockaddr_in bound{};
    RawSockLen blen = sizeof(bound);
    getsockname(impl_->listenSock, reinterpret_cast<sockaddr*>(&bound), &blen);
    impl_->port = ntohs(bound.sin_port);
    if (impl_->port <= 0) {
        closeRawSock(impl_->listenSock);
        impl_->listenSock = kInvalidRawSock;
        return false;
    }

    impl_->stopFlag.store(false, std::memory_order_release);
    impl_->acceptThr = std::thread([this]() { impl_->acceptLoop(); });
    return true;
}

void LoopbackMockWsServer::stop() {
    impl_->stopFlag.store(true, std::memory_order_release);
    if (impl_->listenSock != kInvalidRawSock) {
        closeRawSock(impl_->listenSock);
        impl_->listenSock = kInvalidRawSock;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->clientsMu);
        for (RawSock s : impl_->activeClients) closeRawSock(s);
        impl_->activeClients.clear();
    }
    if (impl_->acceptThr.joinable()) impl_->acceptThr.join();
    for (auto& w : impl_->workers) {
        if (w.joinable()) w.join();
    }
    impl_->workers.clear();
}

int LoopbackMockWsServer::port() const { return impl_->port; }

std::string LoopbackMockWsServer::httpBaseUrl() const {
    return "http://127.0.0.1:" + std::to_string(impl_->port);
}

std::string LoopbackMockWsServer::wsBaseUrl() const {
    return "ws://127.0.0.1:" + std::to_string(impl_->port);
}

int LoopbackMockWsServer::connCount() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->totalConns;
}

bool LoopbackMockWsServer::waitForConnCount(int minConns, int timeoutMs) const {
    std::unique_lock<std::mutex> lk(impl_->mu);
    return impl_->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                              [&]() { return impl_->totalConns >= minConns; });
}

void LoopbackMockWsServer::recordClientAudio(int connId, int /*peakAbs*/) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    ++impl_->audioChunksByConn[connId];
    impl_->cv.notify_all();
}

int LoopbackMockWsServer::clientAudioChunks(int connId) const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    auto it = impl_->audioChunksByConn.find(connId);
    return (it != impl_->audioChunksByConn.end()) ? it->second : 0;
}

bool LoopbackMockWsServer::waitForClientAudio(int connId, int minChunks, int timeoutMs) const {
    std::unique_lock<std::mutex> lk(impl_->mu);
    return impl_->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() {
        auto it = impl_->audioChunksByConn.find(connId);
        return it != impl_->audioChunksByConn.end() && it->second >= minChunks;
    });
}

// ============================================================================
// Audio Wire Inspectors & Synthetic PCM Generators
// ============================================================================

std::vector<uint8_t> decodeTestBase64(const std::string& b64) {
    std::vector<uint8_t> out;
    out.reserve((b64.size() * 3u) / 4u);
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char ch : b64) {
        const int v = (ch >= 'A' && ch <= 'Z') ? (ch - 'A')
                    : (ch >= 'a' && ch <= 'z') ? (ch - 'a' + 26)
                    : (ch >= '0' && ch <= '9') ? (ch - '0' + 52)
                    : (ch == '+') ? 62 : (ch == '/') ? 63 : -1;
        if (v < 0) continue;
        acc = (acc << 6u) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    return out;
}

bool decodeGeminiWireAudioChunk(const JsonValue& msgJson,
                                std::vector<int16_t>& outSamples,
                                int& outPeakAbs) {
    outSamples.clear();
    outPeakAbs = 0;
    const auto& ri = msgJson.get("realtimeInput");
    std::string b64 = ri.get("audio").get("data").asString();
    if (b64.empty()) {
        const auto& mc = ri.get("mediaChunks");
        if (mc.isArray() && !mc.asArray().empty()) {
            b64 = mc.asArray()[0].get("data").asString();
        }
    }
    if (b64.empty()) return false;

    std::vector<uint8_t> raw = decodeTestBase64(b64);
    const size_t n = raw.size() / 2u;
    outSamples.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const auto u = static_cast<uint16_t>(raw[i * 2u]) |
                       (static_cast<uint16_t>(raw[i * 2u + 1u]) << 8u);
        const auto s = static_cast<int16_t>(u);
        outSamples[i] = s;
        const int a = (s == -32768) ? 32768 : std::abs(static_cast<int>(s));
        if (a > outPeakAbs) outPeakAbs = a;
    }
    return true;
}

std::vector<int16_t> makeVoicedSpeechPcm16(int durationMs, float amplitude, int sampleRate) {
    const size_t total = static_cast<size_t>(std::max(0, durationMs)) * static_cast<size_t>(sampleRate) / 1000u;
    std::vector<int16_t> pcm(total, 0);
    for (size_t i = 0; i < total; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(sampleRate);
        const double env = 0.72 + 0.28 * std::sin(2.0 * 3.14159265358979 * 4.5 * t);
        const double v = amplitude * env * (0.65 * std::sin(2.0 * 3.14159265358979 * 240.0 * t) +
                                            0.35 * std::sin(2.0 * 3.14159265358979 * 620.0 * t));
        pcm[i] = static_cast<int16_t>(std::clamp(v * 32767.0, -32767.0, 32767.0));
    }
    return pcm;
}

std::vector<int16_t> makeLowFreqBgmPcm16(int durationMs, int peak, int sampleRate) {
    const size_t total = static_cast<size_t>(std::max(0, durationMs)) * static_cast<size_t>(sampleRate) / 1000u;
    std::vector<int16_t> pcm(total, 0);
    for (size_t i = 0; i < total; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(sampleRate);
        pcm[i] = static_cast<int16_t>(std::clamp(
            static_cast<double>(peak) * std::sin(2.0 * 3.14159265358979 * 50.0 * t),
            -32767.0, 32767.0));
    }
    return pcm;
}

} // namespace hoverdict::test_mock
