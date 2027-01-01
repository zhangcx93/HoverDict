#include "ai/http_client.h"
#include "common/cancel_signal.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "common/version_info.h"
#include "platform/net.h"
#include "platform/win/net_proxy_win.h"

#include <winsock2.h>
#include <mstcpip.h>
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

namespace {

struct ParsedUrl {
    bool valid = false;
    bool https = false;
    std::wstring host;
    INTERNET_PORT port = 80;
    std::wstring pathAndQuery;
};

bool shouldRewriteLocalhostToV4(INTERNET_PORT port, bool invalidateOnly = false);

ParsedUrl crackUrl(const std::string& urlUtf8) {
    ParsedUrl p;
    std::wstring urlW = utf8ToWide(urlUtf8);
    if (urlW.empty()) return p;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[512]{}, pathBuf[2048]{}, extraBuf[1024]{};
    uc.lpszHostName = hostBuf; uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;  uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    uc.lpszExtraInfo = extraBuf; uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extraBuf));
    if (!WinHttpCrackUrl(urlW.c_str(), static_cast<DWORD>(urlW.size()), 0, &uc)) return p;
    p.valid = true;
    p.https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    p.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    p.port = uc.nPort;
    if (p.host == L"0.0.0.0") {
        p.host = L"127.0.0.1";
    } else if (_wcsicmp(p.host.c_str(), L"localhost") == 0 && p.port > 0) {
        // On Windows, `localhost` resolves IPv6 ::1 before 127.0.0.1, causing a 1-2s connect stall
        // against IPv4-only local servers like default Ollama. Bypass IPv6 when only IPv4 is listening.
        if (shouldRewriteLocalhostToV4(p.port)) {
            p.host = L"127.0.0.1";
        }
    }
    p.pathAndQuery.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0) p.pathAndQuery.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (p.pathAndQuery.empty()) p.pathAndQuery = L"/";
    return p;
}

bool shouldRewriteLocalhostToV4(INTERNET_PORT port, bool invalidateOnly) {
    struct PortCacheEntry { INTERNET_PORT port = 0; bool rewriteV4 = false; uint64_t expiresTick = 0; };
    static std::mutex sMu;
    static std::vector<PortCacheEntry> sCache;
    const uint64_t now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(sMu);
        if (invalidateOnly) {
            if (port == 0) sCache.clear();
            else sCache.erase(std::remove_if(sCache.begin(), sCache.end(),
                                             [port](const PortCacheEntry& e) { return e.port == port; }), sCache.end());
            return false;
        }
        for (const auto& e : sCache) {
            if (e.port == port && now < e.expiresTick) return e.rewriteV4;
        }
    }
    const bool rewrite = platform::isLocalPortListeningV4(port) && !platform::isLocalPortListeningV6(port);
    {
        std::lock_guard<std::mutex> lk(sMu);
        for (auto& e : sCache) {
            if (e.port == port) { e.rewriteV4 = rewrite; e.expiresTick = now + 8000ULL; return rewrite; }
        }
        if (sCache.size() >= 16) sCache.erase(sCache.begin());
        sCache.push_back({ port, rewrite, now + 8000ULL });
    }
    return rewrite;
}

bool isLoopbackHost(const std::wstring& host) {
    if (host == L"127.0.0.1" || host == L"::1" || host == L"[::1]") return true;
    return _wcsicmp(host.c_str(), L"localhost") == 0;
}

HINTERNET openWinHttpSession(bool isLocal, const platform::win32::WinHttpProxySpec& remoteProxy,
                             bool enableHttp2, bool enableDecomp) {
    DWORD accessType = isLocal ? WINHTTP_ACCESS_TYPE_NO_PROXY : remoteProxy.accessType;
    LPCWSTR proxyName = (!isLocal && accessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !remoteProxy.proxy.empty())
        ? remoteProxy.proxy.c_str() : WINHTTP_NO_PROXY_NAME;
    LPCWSTR proxyBypass = (!isLocal && accessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !remoteProxy.bypass.empty())
        ? remoteProxy.bypass.c_str() : WINHTTP_NO_PROXY_BYPASS;

    static const std::wstring kUserAgent = L"HoverDict/" + utf8ToWide(HOVERDICT_VERSION_STR);
    HINTERNET hSession = WinHttpOpen(kUserAgent.c_str(), accessType, proxyName, proxyBypass, WINHTTP_FLAG_ASYNC);
    if (!hSession) return nullptr;

#ifdef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
    if (enableHttp2) {
        DWORD proto = WINHTTP_PROTOCOL_FLAG_HTTP2;
        WinHttpSetOption(hSession, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &proto, sizeof(proto));
    }
#else
    (void)enableHttp2;
#endif
    if (!isLocal) {
#ifdef WINHTTP_OPTION_HTTP2_KEEPALIVE
        if (enableHttp2) {
            // End-to-end encrypted HTTP/2 PING liveness probe (5000ms minimum on Windows).
            // Healthy slow servers answer PING ACK in 1 RTT without aborting inference;
            // silently dead/half-open proxy or NAT paths fail immediately.
            DWORD h2KeepAliveMs = 5000;
            WinHttpSetOption(hSession, WINHTTP_OPTION_HTTP2_KEEPALIVE, &h2KeepAliveMs, sizeof(h2KeepAliveMs));
        }
#endif
#ifdef WINHTTP_OPTION_TCP_KEEPALIVE
        tcp_keepalive ka{};
        ka.onoff = 1;
        ka.keepalivetime = 15000;
        ka.keepaliveinterval = 3000;
        WinHttpSetOption(hSession, WINHTTP_OPTION_TCP_KEEPALIVE, &ka, sizeof(ka));
#endif
#ifdef WINHTTP_OPTION_FAILED_CONNECTION_RETRIES
        WINHTTP_FAILED_CONNECTION_RETRIES retries{};
        retries.dwMaxRetries = 2;
        retries.dwAllowedRetryConditions =
            WINHTTP_CONNECTION_RETRY_CONDITION_STALE_CONNECTION |
            WINHTTP_CONNECTION_RETRY_CONDITION_SSL_HANDSHAKE;
        WinHttpSetOption(hSession, WINHTTP_OPTION_FAILED_CONNECTION_RETRIES, &retries, sizeof(retries));
#endif
    }
#ifdef WINHTTP_OPTION_DECOMPRESSION
    if (enableDecomp) {
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(hSession, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
    }
#else
    (void)enableDecomp;
#endif
    return hSession;
}

struct PooledSession {
    HINTERNET hSession = nullptr;
    explicit PooledSession(HINTERNET h) : hSession(h) {}
    ~PooledSession() {
        if (hSession) WinHttpCloseHandle(hSession);
    }
};

struct PooledConnect {
    std::shared_ptr<PooledSession> session;
    HINTERNET hConnect = nullptr;
    std::wstring host;
    INTERNET_PORT port = 0;

    PooledConnect(std::shared_ptr<PooledSession> s, HINTERNET c,
                  std::wstring h, INTERNET_PORT p)
        : session(std::move(s)), hConnect(c), host(std::move(h)), port(p) {}
    ~PooledConnect() {
        if (hConnect) {
            WinHttpCloseHandle(hConnect);
            hConnect = nullptr;
        }
        session.reset();
    }
};

class WinHttpPool {
public:
    static WinHttpPool& instance() {
        // Intentionally leaked singleton: avoids calling WinHttpCloseHandle under CRT atexit/loader lock.
        // Call httpResetConnectionPool() explicitly during orderly app shutdown.
        static WinHttpPool* s = new WinHttpPool();
        return *s;
    }

    std::shared_ptr<PooledConnect> acquire(bool isLocal, const std::wstring& host,
                                           INTERNET_PORT port, std::string& outErr) {
        const platform::win32::WinHttpProxySpec remoteProxy = isLocal
            ? platform::win32::WinHttpProxySpec{}
            : platform::win32::getCachedWinHttpProxySpec();

        std::lock_guard<std::mutex> lock(mu_);
        std::shared_ptr<PooledSession> sess;
        if (isLocal) {
            if (!localSession_) {
                HINTERNET h = openWinHttpSession(true, remoteProxy, false, true);
                if (!h) { outErr = "WinHttpOpen failed"; return nullptr; }
                localSession_ = std::make_shared<PooledSession>(h);
            }
            sess = localSession_;
        } else {
            if (!remoteSession_ || remoteProxySig_ != remoteProxy.signature) {
                remoteConns_.clear();
                remoteSession_.reset();
                HINTERNET h = openWinHttpSession(false, remoteProxy, true, true);
                if (!h) { outErr = "WinHttpOpen failed"; return nullptr; }
                remoteSession_ = std::make_shared<PooledSession>(h);
                remoteProxySig_ = remoteProxy.signature;
            }
            sess = remoteSession_;
        }

        auto& cache = isLocal ? localConns_ : remoteConns_;
        for (size_t i = 0; i < cache.size(); ++i) {
            if (cache[i]->port == port && cache[i]->host == host) {
                auto found = cache[i];
                if (i + 1 < cache.size()) {
                    cache.erase(cache.begin() + static_cast<ptrdiff_t>(i));
                    cache.push_back(found);
                }
                return found;
            }
        }

        HINTERNET hConn = WinHttpConnect(sess->hSession, host.c_str(), port, 0);
        if (!hConn) { outErr = "WinHttpConnect failed"; return nullptr; }
        auto entry = std::make_shared<PooledConnect>(sess, hConn, host, port);
        if (cache.size() >= kMaxCachedConnects) cache.erase(cache.begin());
        cache.push_back(entry);
        return entry;
    }

    void invalidate(bool isLocal, const std::wstring& host, INTERNET_PORT port) {
        if (isLocal) shouldRewriteLocalhostToV4(port, /*invalidateOnly=*/true);
        else platform::win32::invalidateWinHttpProxyCache();
        std::lock_guard<std::mutex> lock(mu_);
        auto& cache = isLocal ? localConns_ : remoteConns_;
        cache.erase(std::remove_if(cache.begin(), cache.end(), [&](const std::shared_ptr<PooledConnect>& c) {
            return c->port == port && c->host == host;
        }), cache.end());
    }

    void reset() {
        shouldRewriteLocalhostToV4(0, /*invalidateOnly=*/true);
        std::lock_guard<std::mutex> lock(mu_);
        localConns_.clear();
        remoteConns_.clear();
        localSession_.reset();
        remoteSession_.reset();
        remoteProxySig_.clear();
    }

private:
    static constexpr size_t kMaxCachedConnects = 8;
    std::mutex mu_;
    std::shared_ptr<PooledSession> localSession_;
    std::shared_ptr<PooledSession> remoteSession_;
    std::wstring remoteProxySig_;
    std::vector<std::shared_ptr<PooledConnect>> localConns_;
    std::vector<std::shared_ptr<PooledConnect>> remoteConns_;
};

std::string describeWinHttpError(DWORD err) {
    switch (err) {
        case ERROR_WINHTTP_TIMEOUT:             return "timed out";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:   return "DNS lookup failed";
        case ERROR_WINHTTP_CANNOT_CONNECT:      return "cannot connect";
        case ERROR_WINHTTP_CONNECTION_ERROR:    return "connection reset";
        case ERROR_WINHTTP_RESEND_REQUEST:      return "connection reset (resend required)";
        case ERROR_WINHTTP_SECURE_FAILURE:      return "TLS/SSL error";
        case ERROR_WINHTTP_OPERATION_CANCELLED: return "Cancelled";
        default: return "error " + std::to_string(err);
    }
}

struct AsyncHttpState {
    HANDLE stepEvent = nullptr;
    HANDLE cancelEvent = nullptr;
    std::atomic<DWORD> lastStatus{ 0 };
    std::atomic<DWORD> lastPhase{ 0 };
    std::atomic<DWORD> asyncError{ 0 };
    std::atomic<DWORD> bytesResult{ 0 };
    std::atomic<bool> requestSent{ false };
    std::atomic<bool> cancelled{ false };

    // Heap-owned buffers & parent connection hold outliving WinHttpCloseHandle until HANDLE_CLOSING
    std::wstring headersBuf;
    std::string bodyBuf;
    std::vector<char> ioBuf;
    std::shared_ptr<PooledConnect> connHold;

    explicit AsyncHttpState(size_t initialBufBytes) : ioBuf(initialBufBytes) {
        stepEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~AsyncHttpState() {
        if (stepEvent) CloseHandle(stepEvent);
        if (cancelEvent) CloseHandle(cancelEvent);
        connHold.reset();
    }
};

// Self-owning heap callback context released strictly inside WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING,
// eliminating 5,000ms close stalls on hung OS DNS/proxy filters and preventing stack use-after-return.
struct HttpCallbackRef {
    std::shared_ptr<AsyncHttpState> state;
};

void CALLBACK winHttpStatusCallback(HINTERNET, DWORD_PTR dwContext, DWORD dwStatus,
                                    LPVOID lpvInfo, DWORD dwInfoLen) {
    auto* ref = reinterpret_cast<HttpCallbackRef*>(dwContext);
    if (!ref) return;
    if (dwStatus == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        delete ref;
        return;
    }
    AsyncHttpState* st = ref->state.get();
    if (!st) return;
    switch (dwStatus) {
        case WINHTTP_CALLBACK_STATUS_RESOLVING_NAME:
        case WINHTTP_CALLBACK_STATUS_NAME_RESOLVED:
        case WINHTTP_CALLBACK_STATUS_CONNECTING_TO_SERVER:
        case WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER:
        case WINHTTP_CALLBACK_STATUS_SENDING_REQUEST:
        case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE:
            st->lastPhase.store(dwStatus, std::memory_order_release);
            break;
        case WINHTTP_CALLBACK_STATUS_REQUEST_SENT:
            st->requestSent.store(true, std::memory_order_release);
            break;
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            st->lastStatus.store(dwStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;
        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
        case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE: {
            DWORD val = (lpvInfo && dwInfoLen >= sizeof(DWORD)) ? *reinterpret_cast<const DWORD*>(lpvInfo) : 0;
            st->bytesResult.store(val, std::memory_order_release);
            st->lastStatus.store(dwStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;
        }
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            st->bytesResult.store(dwInfoLen, std::memory_order_release);
            st->lastStatus.store(dwStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
            DWORD err = (lpvInfo && dwInfoLen >= sizeof(WINHTTP_ASYNC_RESULT))
                ? reinterpret_cast<const WINHTTP_ASYNC_RESULT*>(lpvInfo)->dwError
                : ERROR_WINHTTP_OPERATION_CANCELLED;
            st->asyncError.store(err, std::memory_order_release);
            st->lastStatus.store(dwStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;
        }
        default: break;
    }
}

class AsyncWinHttpRequest {
public:
    explicit AsyncWinHttpRequest(size_t initialBufBytes)
        : state_(std::make_shared<AsyncHttpState>(initialBufBytes)) {}
    ~AsyncWinHttpRequest() { close(); }

    void armCancelWatch(const std::atomic<bool>* cancelFlag) {
        if (!cancelFlag || !state_) return;
        auto st = state_;
        cancelWatch_.watch(cancelFlag, [st]() {
            st->cancelled.store(true, std::memory_order_release);
            if (st->cancelEvent) SetEvent(st->cancelEvent);
        });
    }

    bool openPooled(const ParsedUrl& u, const wchar_t* verb, int resolveMs, int connectMs,
                    int sendMs, int recvMs, std::string& outErr) {
        if (!state_ || !state_->stepEvent || !state_->cancelEvent) {
            outErr = "Event creation failed";
            return false;
        }
        conn_ = WinHttpPool::instance().acquire(isLoopbackHost(u.host), u.host, u.port, outErr);
        if (!conn_) return false;
        state_->connHold = conn_;
        return openRequestOnConnect(conn_->hConnect, u, verb, resolveMs, connectMs, sendMs, recvMs, outErr);
    }

    bool openIsolated(const ParsedUrl& u, const wchar_t* verb, int resolveMs, int connectMs,
                      int sendMs, int recvMs, std::string& outErr, bool enableDecomp = false) {
        if (!state_ || !state_->stepEvent || !state_->cancelEvent) {
            outErr = "Event creation failed";
            return false;
        }
        const bool isLocal = isLoopbackHost(u.host);
        const platform::win32::WinHttpProxySpec remoteProxy = isLocal
            ? platform::win32::WinHttpProxySpec{}
            : platform::win32::getCachedWinHttpProxySpec();
        HINTERNET hSess = openWinHttpSession(isLocal, remoteProxy, !isLocal, enableDecomp);
        if (!hSess) { outErr = "WinHttpOpen failed"; return false; }
        auto sess = std::make_shared<PooledSession>(hSess);
        HINTERNET hConn = WinHttpConnect(hSess, u.host.c_str(), u.port, 0);
        if (!hConn) { outErr = "WinHttpConnect failed"; return false; }
        conn_ = std::make_shared<PooledConnect>(std::move(sess), hConn, u.host, u.port);
        state_->connHold = conn_;
        return openRequestOnConnect(conn_->hConnect, u, verb, resolveMs, connectMs, sendMs, recvMs, outErr);
    }

    bool hasTransportFailure() const { return transportFailed_; }

    bool waitForStep(DWORD expected, const char* stepName, uint64_t deadline,
                     const std::atomic<bool>* cancelFlag, bool& outCancelled, std::string& outErr,
                     const char* defaultPhase = nullptr, uint64_t postSendDeadline = 0,
                     DWORD* outAsyncErr = nullptr) {
        if (outAsyncErr) *outAsyncErr = 0;
        const auto isRecvPhase = [](const char* ph) {
            return ph && (std::strcmp(ph, "server_ttfb") == 0 || std::strcmp(ph, "read") == 0);
        };
        while (true) {
            if (isCancelled(cancelFlag)) {
                outCancelled = true;
                outErr = "Cancelled";
                return false;
            }
            const bool switchedToRecv = (postSendDeadline != 0 && state_->requestSent.load(std::memory_order_acquire));
            const uint64_t activeDeadline = switchedToRecv ? postSendDeadline : deadline;
            const char* activeStep  = switchedToRecv ? "Receive" : stepName;
            const char* activePhase = switchedToRecv ? "server_ttfb" : defaultPhase;
            const uint64_t now = GetTickCount64();
            if (now >= activeDeadline) {
                if (!isRecvPhase(activePhase)) transportFailed_ = true;
                outErr = std::string(activeStep) + " timed out" + describePhaseTag(activePhase);
                return false;
            }
            const uint64_t remainingMs = activeDeadline - now;
            // Pure event-driven kernel wait: `ScopedCancelWatch` signals `cancelEvent` instantaneously
            // on `signalCancel()` / `CancelSource::cancel()`, eliminating periodic cancel polling.
            const uint64_t waitMs = std::min<uint64_t>(remainingMs, 0x7FFFFFFFULL);
            HANDLE handles[2] = { state_->stepEvent, state_->cancelEvent };
            const DWORD handleCount = cancelFlag ? 2u : 1u;
            const DWORD waitRc = WaitForMultipleObjects(handleCount, handles, FALSE, static_cast<DWORD>(waitMs));
            if (waitRc == WAIT_OBJECT_0 + 1 || isCancelled(cancelFlag)) {
                outCancelled = true;
                outErr = "Cancelled";
                return false;
            }
            if (waitRc == WAIT_OBJECT_0) {
                const DWORD st = state_->lastStatus.load(std::memory_order_acquire);
                if (st == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
                    const DWORD err = state_->asyncError.load(std::memory_order_acquire);
                    if (outAsyncErr) *outAsyncErr = err;
                    if (err == ERROR_WINHTTP_OPERATION_CANCELLED && isCancelled(cancelFlag)) {
                        outCancelled = true;
                        outErr = "Cancelled";
                    } else {
                        if (err != ERROR_WINHTTP_OPERATION_CANCELLED &&
                            (err != ERROR_WINHTTP_TIMEOUT || !isRecvPhase(activePhase))) {
                            transportFailed_ = true;
                        }
                        outErr = std::string(activeStep) + " failed (" + describeWinHttpError(err) + ")" +
                                 describePhaseTag(activePhase);
                    }
                    return false;
                }
                if (st == expected) return true;
                transportFailed_ = true;
                outErr = std::string(activeStep) + " unexpected status (" + std::to_string(st) + ")";
                return false;
            }
        }
    }

    bool sendAndReceive(const std::wstring& headers, const std::string* body,
                        uint64_t transportDeadline, uint64_t recvDeadline,
                        const std::atomic<bool>* cancelFlag, bool& outCancelled, std::string& outErr) {
        state_->headersBuf = headers;
        const DWORD totalBytes = (body && !body->empty()) ? static_cast<DWORD>(body->size()) : 0;
        // Pass typical JSON/VLM bodies inline via heap-owned `state_->bodyBuf` (kept alive until
        // HANDLE_CLOSING) so WinHTTP can transparently resend stale/GOAWAY HTTP/2 connections via
        // WINHTTP_OPTION_FAILED_CONNECTION_RETRIES instead of failing with ERROR_WINHTTP_RESEND_REQUEST (12032).
        static constexpr DWORD kMaxInlineBodyBytes = 256u * 1024u;
        const bool inlineBody = (totalBytes > 0 && totalBytes <= kMaxInlineBodyBytes);
        if (inlineBody) state_->bodyBuf = *body;
        else state_->bodyBuf.clear();

        static constexpr int kMaxResendAttempts = 2;
        bool headersAttached = false;
        for (int resendAttempt = 0; resendAttempt <= kMaxResendAttempts; ++resendAttempt) {
            outErr.clear();
            transportFailed_ = false;
            state_->requestSent.store(false, std::memory_order_release);
            state_->lastPhase.store(0, std::memory_order_release);

            const uint64_t stepTransportDeadline = (resendAttempt == 0)
                ? transportDeadline
                : std::min(recvDeadline, std::max(transportDeadline, GetTickCount64() + 4000ULL));
            auto canResendAfter = [&](DWORD err) -> bool {
                return err == ERROR_WINHTTP_RESEND_REQUEST && !outCancelled && !isCancelled(cancelFlag) &&
                       resendAttempt < kMaxResendAttempts && GetTickCount64() + 300ULL < recvDeadline;
            };

            resetStep();
            LPCWSTR hdrPtr = (!headersAttached && !state_->headersBuf.empty())
                ? state_->headersBuf.c_str() : WINHTTP_NO_ADDITIONAL_HEADERS;
            const DWORD hdrLen = (!headersAttached && !state_->headersBuf.empty())
                ? static_cast<DWORD>(state_->headersBuf.size()) : 0;
            LPVOID optPtr = inlineBody ? static_cast<LPVOID>(state_->bodyBuf.data()) : WINHTTP_NO_REQUEST_DATA;
            const DWORD optLen = inlineBody ? totalBytes : 0;
            if (!WinHttpSendRequest(hRequest_, hdrPtr, hdrLen, optPtr, optLen, totalBytes, ctxVal_)) {
                const DWORD err = GetLastError();
                if (canResendAfter(err)) continue;
                transportFailed_ = (err != ERROR_WINHTTP_OPERATION_CANCELLED);
                outErr = "Send failed (" + describeWinHttpError(err) + ")" + describePhaseTag("connect");
                return false;
            }
            headersAttached = true;
            DWORD stepErr = 0;
            if (!waitForStep(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, "Send", stepTransportDeadline,
                             cancelFlag, outCancelled, outErr, "connect",
                             (totalBytes == 0 || inlineBody) ? recvDeadline : 0, &stepErr)) {
                if (canResendAfter(stepErr)) continue;
                return false;
            }

            bool resendRequested = false;
            if (!inlineBody && totalBytes > 0) {
                for (size_t offset = 0; offset < body->size(); ) {
                    const DWORD chunkLen = static_cast<DWORD>(std::min<size_t>(32768, body->size() - offset));
                    if (state_->ioBuf.size() < chunkLen) state_->ioBuf.resize(chunkLen);
                    std::memcpy(state_->ioBuf.data(), body->data() + offset, chunkLen);
                    resetStep();
                    if (!WinHttpWriteData(hRequest_, state_->ioBuf.data(), chunkLen, nullptr)) {
                        const DWORD err = GetLastError();
                        if (canResendAfter(err)) { resendRequested = true; break; }
                        transportFailed_ = (err != ERROR_WINHTTP_OPERATION_CANCELLED);
                        outErr = "Write failed (" + describeWinHttpError(err) + ")" + describePhaseTag("upload");
                        return false;
                    }
                    stepErr = 0;
                    if (!waitForStep(WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE, "Write", stepTransportDeadline,
                                     cancelFlag, outCancelled, outErr, "upload", 0, &stepErr)) {
                        if (canResendAfter(stepErr)) { resendRequested = true; break; }
                        return false;
                    }
                    const DWORD written = state_->bytesResult.load(std::memory_order_acquire);
                    if (written == 0) { transportFailed_ = true; outErr = "Write stalled (0 bytes written)"; return false; }
                    offset += written;
                }
            }
            if (resendRequested) continue;

            resetStep();
            if (!WinHttpReceiveResponse(hRequest_, nullptr)) {
                const DWORD err = GetLastError();
                if (canResendAfter(err)) continue;
                if (err != ERROR_WINHTTP_OPERATION_CANCELLED) transportFailed_ = true;
                outErr = "Receive failed (" + describeWinHttpError(err) + ")" + describePhaseTag("server_ttfb");
                return false;
            }
            stepErr = 0;
            if (waitForStep(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, "Receive", recvDeadline,
                            cancelFlag, outCancelled, outErr, "server_ttfb", 0, &stepErr)) {
                return true;
            }
            if (canResendAfter(stepErr)) continue;
            return false;
        }
        return false;
    }

    void expireConnection() {
#ifdef WINHTTP_OPTION_EXPIRE_CONNECTION
        if (hRequest_) {
            WinHttpSetOption(hRequest_, WINHTTP_OPTION_EXPIRE_CONNECTION, nullptr, 0);
        }
#endif
    }

    DWORD queryStatusCode() const {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(hRequest_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        return status;
    }

    uint64_t queryContentLength() const {
        wchar_t buf[64]{};
        DWORD bytes = sizeof(buf);
        if (WinHttpQueryHeaders(hRequest_, WINHTTP_QUERY_CONTENT_LENGTH,
                                WINHTTP_HEADER_NAME_BY_INDEX, buf, &bytes, WINHTTP_NO_HEADER_INDEX)) {
            return _wcstoui64(buf, nullptr, 10);
        }
        return 0;
    }

    // Returns: 1 = read `outBytes` (>0) into `outData`, 0 = EOF, -1 = error/cancelled
    int readChunk(DWORD maxRead, uint64_t deadline, const std::atomic<bool>* cancelFlag,
                  const char*& outData, DWORD& outBytes, bool& outCancelled, std::string& outErr) {
        outData = nullptr;
        outBytes = 0;
        if (isCancelled(cancelFlag)) {
            outCancelled = true; outErr = "Cancelled"; return -1;
        }
        resetStep();
        if (!WinHttpQueryDataAvailable(hRequest_, nullptr)) {
            const DWORD err = GetLastError();
            if (err != ERROR_WINHTTP_OPERATION_CANCELLED) transportFailed_ = true;
            outErr = "QueryData failed (" + std::to_string(err) + ")";
            return -1;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, "QueryData", deadline,
                         cancelFlag, outCancelled, outErr, "read")) return -1;

        const DWORD avail = state_->bytesResult.load(std::memory_order_acquire);
        if (avail == 0) return 0;

        const DWORD toRead = std::min<DWORD>(avail, maxRead);
        if (toRead > state_->ioBuf.size()) state_->ioBuf.resize(toRead);
        resetStep();
        if (!WinHttpReadData(hRequest_, state_->ioBuf.data(), toRead, nullptr)) {
            const DWORD err = GetLastError();
            if (err != ERROR_WINHTTP_OPERATION_CANCELLED) transportFailed_ = true;
            outErr = "ReadData failed (" + std::to_string(err) + ")";
            return -1;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, "ReadData", deadline,
                         cancelFlag, outCancelled, outErr, "read")) return -1;

        outBytes = state_->bytesResult.load(std::memory_order_acquire);
        outData = state_->ioBuf.data();
        return outBytes > 0 ? 1 : 0;
    }

    void close() {
        cancelWatch_.reset();
        const bool hadCallbackRef = callbackRefArmed_;
        callbackRefArmed_ = false;
        ctxVal_ = 0;
        if (hRequest_) {
            HINTERNET h = hRequest_;
            hRequest_ = nullptr;
            // Non-blocking handle close: `HttpCallbackRef` keeps `state_` + `ioBuf` + `headersBuf` + `connHold`
            // alive until WinHTTP fires WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING in the background.
            WinHttpCloseHandle(h);
        }
        if (!hadCallbackRef && state_) {
            state_->connHold.reset();
        }
        conn_.reset();
        state_.reset();
    }

private:
    bool isCancelled(const std::atomic<bool>* cancelFlag) const {
        return (state_ && state_->cancelled.load(std::memory_order_acquire)) ||
               (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    }

    bool openRequestOnConnect(HINTERNET hConn, const ParsedUrl& u, const wchar_t* verb,
                              int resolveMs, int connectMs, int sendMs, int recvMs, std::string& outErr) {
        isHttps_ = u.https;
        hRequest_ = WinHttpOpenRequest(hConn, verb, u.pathAndQuery.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       u.https ? WINHTTP_FLAG_SECURE : 0);
        if (!hRequest_) { outErr = "WinHttpOpenRequest failed"; close(); return false; }
        WinHttpSetTimeouts(hRequest_, resolveMs, connectMs, sendMs, recvMs);
        const DWORD cbFlags = WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES |
                              WINHTTP_CALLBACK_FLAG_RESOLVE_NAME | WINHTTP_CALLBACK_FLAG_CONNECT_TO_SERVER |
                              WINHTTP_CALLBACK_FLAG_SEND_REQUEST | WINHTTP_CALLBACK_FLAG_SECURE_FAILURE;
        if (WinHttpSetStatusCallback(hRequest_, winHttpStatusCallback, cbFlags, 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
            outErr = "WinHttpSetStatusCallback failed";
            close();
            return false;
        }
        auto* cbRef = new HttpCallbackRef{ state_ };
        ctxVal_ = reinterpret_cast<DWORD_PTR>(cbRef);
        if (!WinHttpSetOption(hRequest_, WINHTTP_OPTION_CONTEXT_VALUE, &ctxVal_, sizeof(ctxVal_))) {
            delete cbRef;
            ctxVal_ = 0;
            WinHttpSetStatusCallback(hRequest_, nullptr, 0, 0);
            outErr = "WinHttpSetOption(CONTEXT_VALUE) failed";
            close();
            return false;
        }
        callbackRefArmed_ = true;
        return true;
    }

    std::string describePhaseTag(const char* defaultPhase) const {
        if (!defaultPhase || !defaultPhase[0]) return {};
        const char* phase = defaultPhase;
        if (std::strcmp(defaultPhase, "server_ttfb") != 0 && std::strcmp(defaultPhase, "read") != 0) {
#ifdef WINHTTP_OPTION_REQUEST_TIMES
            WINHTTP_REQUEST_TIMES times{};
            times.cTimes = WinHttpRequestTimeLast;
            DWORD sz = sizeof(times);
            if (hRequest_ && WinHttpQueryOption(hRequest_, WINHTTP_OPTION_REQUEST_TIMES, &times, &sz)) {
                const auto& t = times.rgullTimes;
                if (t[WinHttpStreamWaitStart] && !t[WinHttpStreamWaitEnd]) phase = "h2_stream_wait";
                else if (t[WinHttpTlsHandshakeClientLeg1Start] && !t[WinHttpSendRequestStart]) phase = "tls";
                else if (t[WinHttpConnectionEstablishmentStart] && !t[WinHttpConnectionEstablishmentEnd]) phase = "connect";
                else if (t[WinHttpNameResolutionStart] && !t[WinHttpNameResolutionEnd]) phase = "dns";
            }
#endif
            if (phase == defaultPhase && state_) {
                switch (state_->lastPhase.load(std::memory_order_acquire)) {
                    case WINHTTP_CALLBACK_STATUS_RESOLVING_NAME: phase = "dns"; break;
                    case WINHTTP_CALLBACK_STATUS_NAME_RESOLVED:
                    case WINHTTP_CALLBACK_STATUS_CONNECTING_TO_SERVER: phase = "connect"; break;
                    case WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER: phase = isHttps_ ? "tls" : "connect"; break;
                    case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE: phase = "tls"; break;
                    case WINHTTP_CALLBACK_STATUS_SENDING_REQUEST: phase = "upload"; break;
                    default: break;
                }
            }
        }
        return std::string(" [phase=") + phase + "]";
    }

    void resetStep() {
        ResetEvent(state_->stepEvent);
        state_->lastStatus.store(0, std::memory_order_release);
        state_->asyncError.store(0, std::memory_order_release);
        state_->bytesResult.store(0, std::memory_order_release);
    }

    ScopedCancelWatch cancelWatch_;
    std::shared_ptr<AsyncHttpState> state_;
    std::shared_ptr<PooledConnect> conn_;
    HINTERNET hRequest_ = nullptr;
    DWORD_PTR ctxVal_ = 0;
    bool callbackRefArmed_ = false;
    bool isHttps_ = false;
    bool transportFailed_ = false;
};

HttpResponse executeRequest(const wchar_t* verb, const std::string& url, const std::string* body,
                            const std::string& bearerToken, int timeoutMs,
                            HttpStreamChunkFn onChunk, bool streamMode,
                            const std::atomic<bool>* cancelFlag,
                            const std::string& extraHeadersUtf8 = "",
                            bool isolatedConnection = false) {
    HttpResponse resp;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) { resp.error = "Cancelled"; return resp; }
    ParsedUrl u = crackUrl(url);
    if (!u.valid) { resp.error = "Invalid URL: " + url; return resp; }

    std::wstring headers = streamMode
        ? L"Accept: text/event-stream, application/json\r\n"
        : L"Accept: application/json\r\n";
    const bool customContentType = toLowerAscii(extraHeadersUtf8).find("content-type:") != std::string::npos;
    if (body && !customContentType) headers += L"Content-Type: application/json; charset=utf-8\r\n";
    if (!bearerToken.empty()) headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";
    if (!extraHeadersUtf8.empty()) {
        std::wstring ex = utf8ToWide(extraHeadersUtf8);
        headers += ex;
        if (ex.size() < 2 || ex.substr(ex.size() - 2) != L"\r\n") headers += L"\r\n";
    }

    const bool isLocal = isLoopbackHost(u.host);
    const int defaultTimeout = streamMode ? 15000 : 5000;
    const int effTimeout = (timeoutMs > 0) ? std::max(15, timeoutMs) : defaultTimeout;
    const size_t bodyBytes = body ? body->size() : 0;
    // Pure transport (DNS + TCP + TLS + request upload) budget: decoupled from server inference time.
    const int transportBudgetMs = std::min(effTimeout, (bodyBytes > 16384u) ? 8000 : 5000);
    const int recvBudgetMs = streamMode ? std::max(effTimeout, 15000) : effTimeout;
    const uint64_t maxTotalStreamMs = static_cast<uint64_t>(std::max(effTimeout * 4, 90000));

    const size_t initialChunkBytes = streamMode ? 4096u : 8192u;
    AsyncWinHttpRequest req(initialChunkBytes);
    req.armCancelWatch(cancelFlag);
    const bool opened = isolatedConnection
        ? req.openIsolated(u, verb, std::min(effTimeout, 4000), std::min(effTimeout, 5000),
                           transportBudgetMs, recvBudgetMs, resp.error, /*enableDecomp=*/true)
        : req.openPooled(u, verb, std::min(effTimeout, 4000), std::min(effTimeout, 5000),
                         transportBudgetMs, recvBudgetMs, resp.error);
    if (!opened) {
        return resp;
    }

    const uint64_t now0 = GetTickCount64();
    const uint64_t transportDeadline = now0 + static_cast<uint64_t>(transportBudgetMs);
    const uint64_t hdrDeadline = now0 + static_cast<uint64_t>(effTimeout);
    const uint64_t hardDeadline = now0 + maxTotalStreamMs;
    auto evictConnection = [&]() {
        if (!isLocal) platform::win32::invalidateWinHttpProxyCache();
        if (isolatedConnection) return;
        req.expireConnection();
        WinHttpPool::instance().invalidate(isLocal, u.host, u.port);
    };
    bool cancelled = false;
    if (!req.sendAndReceive(headers, body, transportDeadline, hdrDeadline, cancelFlag, cancelled, resp.error)) {
        if (!cancelled && req.hasTransportFailure()) evictConnection();
        return resp;
    }
    resp.statusCode = static_cast<int>(req.queryStatusCode());
    const bool streamToCaller = streamMode && resp.ok() && static_cast<bool>(onChunk);
    const DWORD maxReadBytes = streamMode ? static_cast<DWORD>(initialChunkBytes) : 65536u;
    const size_t maxBodyBytes = streamMode ? (1024u * 1024u) : (8u * 1024u * 1024u);

    while (true) {
        uint64_t stepDeadline = streamToCaller
            ? std::min(hardDeadline, GetTickCount64() + static_cast<uint64_t>(recvBudgetMs))
            : hdrDeadline;
        const char* chunkPtr = nullptr;
        DWORD read = 0;
        std::string chunkErr;
        int rc = req.readChunk(maxReadBytes, stepDeadline, cancelFlag, chunkPtr, read, cancelled, chunkErr);
        if (rc == 0) break;
        if (rc < 0) {
            resp.error = chunkErr;
            resp.statusCode = 0;
            if (!cancelled && req.hasTransportFailure()) evictConnection();
            break;
        }
        if (streamToCaller) {
            if (!onChunk(chunkPtr, read)) {
                if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
                    resp.error = "Cancelled";
                    resp.statusCode = 0;
                }
                break;
            }
        } else {
            resp.body.append(chunkPtr, read);
            if (resp.body.size() > maxBodyBytes) break;
        }
    }
    return resp;
}

} // namespace

void httpResetConnectionPool() {
    platform::win32::invalidateWinHttpProxyCache();
    WinHttpPool::instance().reset();
    platform::win32::resetPooledWebSocketSession();
}

HttpResponse httpPostJson(const std::string& url, const std::string& jsonBody,
                          const std::string& bearerToken, int timeoutMs,
                          const std::atomic<bool>* cancelFlag,
                          const std::string& extraHeadersUtf8,
                          bool isolatedConnection) {
    return executeRequest(L"POST", url, &jsonBody, bearerToken, timeoutMs, nullptr, false, cancelFlag,
                          extraHeadersUtf8, isolatedConnection);
}

HttpResponse httpPostJsonStream(const std::string& url, const std::string& jsonBody,
                                const std::string& bearerToken, int timeoutMs,
                                HttpStreamChunkFn onChunk,
                                const std::atomic<bool>* cancelFlag,
                                const std::string& extraHeadersUtf8,
                                bool isolatedConnection) {
    return executeRequest(L"POST", url, &jsonBody, bearerToken, timeoutMs, std::move(onChunk), true, cancelFlag,
                          extraHeadersUtf8, isolatedConnection);
}

HttpResponse httpGet(const std::string& url, const std::string& bearerToken,
                     int timeoutMs, const std::atomic<bool>* cancelFlag) {
    return executeRequest(L"GET", url, nullptr, bearerToken, timeoutMs, nullptr, false, cancelFlag);
}

HttpDownloadResult httpDownloadFile(const std::string& url, const std::wstring& destPath,
                                    const std::string& bearerToken, HttpDownloadProgressFn onProgress,
                                    const std::atomic<bool>* cancelFlag, bool deletePartOnCancel) {
    HttpDownloadResult res;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        res.cancelled = true; res.error = "Cancelled"; return res;
    }
    ParsedUrl u = crackUrl(url);
    if (!u.valid) { res.error = "Invalid URL: " + url; return res; }
    const bool isLocal = isLoopbackHost(u.host);

    size_t slash = destPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) ensureDirRecursiveW(destPath.substr(0, slash));

    std::wstring partPath = destPath + L".part";
    uint64_t existingBytes = getFileSize64W(partPath);

    std::wstring headers = L"Accept: */*\r\n";
    if (!bearerToken.empty()) headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";
    if (existingBytes > 0) headers += L"Range: bytes=" + std::to_wstring(existingBytes) + L"-\r\n";

    constexpr DWORD kDownloadChunkBytes = 65536u;
    {
        AsyncWinHttpRequest req(kDownloadChunkBytes);
        req.armCancelWatch(cancelFlag);
        if (!req.openIsolated(u, L"GET", 10000, 15000, 30000, 60000, res.error)) return res;

        const uint64_t now0 = GetTickCount64();
        if (!req.sendAndReceive(headers, nullptr, now0 + 30000, now0 + 45000,
                                cancelFlag, res.cancelled, res.error)) {
            if (!res.cancelled && req.hasTransportFailure() && !isLocal) {
                platform::win32::invalidateWinHttpProxyCache();
            }
            if (res.cancelled && deletePartOnCancel) DeleteFileW(partPath.c_str());
            return res;
        }

        DWORD status = req.queryStatusCode();
        res.statusCode = static_cast<int>(status);
        if (status == 416 && existingBytes > 0) {
            req.close();
            DeleteFileW(partPath.c_str());
            return httpDownloadFile(url, destPath, bearerToken, std::move(onProgress), cancelFlag, deletePartOnCancel);
        }
        if (status != 200 && status != 206) {
            if (status == 401 || status == 403)
                res.error = "HTTP " + std::to_string(status) + " (gated/auth required — set hf_token in config.json)";
            else if (status == 404) res.error = "File not found on server (HTTP 404)";
            else res.error = "HTTP " + std::to_string(status);
            return res;
        }

        const bool resumed = (status == 206 && existingBytes > 0);
        const uint64_t contentLength = req.queryContentLength();
        const uint64_t startOffset = resumed ? existingBytes : 0;
        const uint64_t totalExpected = (contentLength > 0) ? (startOffset + contentLength) : 0;
        res.totalBytes = totalExpected;

        HANDLE hFile = CreateFileW(partPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                   resumed ? OPEN_EXISTING : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            res.error = "Failed to open output file (" + std::to_string(GetLastError()) + ")";
            return res;
        }
        if (resumed) { LARGE_INTEGER zero{}; SetFilePointerEx(hFile, zero, nullptr, FILE_END); }

        uint64_t downloaded = startOffset, sessionBytes = 0, tStart = GetTickCount64(), lastEmit = 0;
        if (onProgress) onProgress(downloaded, totalExpected, 0.0);

        while (true) {
            const char* chunkPtr = nullptr;
            DWORD read = 0;
            int rc = req.readChunk(kDownloadChunkBytes, GetTickCount64() + 60000,
                                   cancelFlag, chunkPtr, read, res.cancelled, res.error);
            if (rc == 0) { res.ok = true; break; }
            if (rc < 0) {
                if (!res.cancelled && req.hasTransportFailure() && !isLocal) {
                    platform::win32::invalidateWinHttpProxyCache();
                }
                break;
            }

            DWORD written = 0;
            if (!WriteFile(hFile, chunkPtr, read, &written, nullptr) || written != read) {
                res.error = "Disk write failed (check free space)";
                break;
            }
            downloaded += written;
            sessionBytes += written;
            res.bytesDownloaded = downloaded;

            uint64_t now = GetTickCount64();
            if (onProgress && (now - lastEmit >= 120)) {
                double sec = std::max(0.05, static_cast<double>(now - tStart) / 1000.0);
                onProgress(downloaded, totalExpected, static_cast<double>(sessionBytes) / sec);
                lastEmit = now;
            }
        }
        CloseHandle(hFile);
        res.bytesDownloaded = downloaded;

        if (!res.ok) {
            if (res.cancelled && deletePartOnCancel) DeleteFileW(partPath.c_str());
            return res;
        }
        if (totalExpected > 0 && downloaded < totalExpected) {
            res.ok = false;
            res.error = "Incomplete download (" + std::to_string(downloaded) + "/" + std::to_string(totalExpected) + " bytes)";
            return res;
        }
        if (!MoveFileExW(partPath.c_str(), destPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            res.ok = false;
            res.error = "Failed to finalize downloaded file (" + std::to_string(GetLastError()) + ")";
            return res;
        }
        if (onProgress) {
            double sec = std::max(0.05, static_cast<double>(GetTickCount64() - tStart) / 1000.0);
            onProgress(downloaded, totalExpected > 0 ? totalExpected : downloaded,
                       static_cast<double>(sessionBytes) / sec);
        }
    }
    return res;
}

} // namespace hoverdict
