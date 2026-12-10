#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <windows.h>
#include <winhttp.h>
#include <algorithm>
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
        if (LocalRuntimeManager::isLocalPortListeningV4(p.port) &&
            !LocalRuntimeManager::isLocalPortListeningV6(p.port)) {
            p.host = L"127.0.0.1";
        }
    }
    p.pathAndQuery.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0) p.pathAndQuery.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (p.pathAndQuery.empty()) p.pathAndQuery = L"/";
    return p;
}

bool isLoopbackHost(const std::wstring& host) {
    if (host == L"127.0.0.1" || host == L"::1" || host == L"[::1]") return true;
    return _wcsicmp(host.c_str(), L"localhost") == 0;
}

struct ProxySpec {
    DWORD accessType = WINHTTP_ACCESS_TYPE_NO_PROXY;
    std::wstring proxy;
    std::wstring bypass;
    std::wstring signature;
};

ProxySpec resolveRemoteProxySpec() {
    ProxySpec spec;
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie{};
    if (WinHttpGetIEProxyConfigForCurrentUser(&ie)) {
        std::wstring proxy = ie.lpszProxy ? ie.lpszProxy : L"";
        std::wstring bypass = ie.lpszProxyBypass ? ie.lpszProxyBypass : L"";
        std::wstring pac = ie.lpszAutoConfigUrl ? ie.lpszAutoConfigUrl : L"";
        if (ie.lpszProxy) GlobalFree(ie.lpszProxy);
        if (ie.lpszProxyBypass) GlobalFree(ie.lpszProxyBypass);
        if (ie.lpszAutoConfigUrl) GlobalFree(ie.lpszAutoConfigUrl);

        if (!proxy.empty()) {
            spec.accessType = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
            spec.proxy = std::move(proxy);
            spec.bypass = std::move(bypass);
            spec.signature = L"NAMED|" + spec.proxy + L"|" + spec.bypass;
            return spec;
        }
        if (!pac.empty()) {
            spec.accessType = WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
            spec.signature = L"PAC|" + pac;
            return spec;
        }
    }

    // Fall back to machine-level WinHTTP static proxy if configured (never triggers WPAD stalls).
    WINHTTP_PROXY_INFO defInfo{};
    if (WinHttpGetDefaultProxyConfiguration(&defInfo)) {
        std::wstring proxy = defInfo.lpszProxy ? defInfo.lpszProxy : L"";
        std::wstring bypass = defInfo.lpszProxyBypass ? defInfo.lpszProxyBypass : L"";
        if (defInfo.lpszProxy) GlobalFree(defInfo.lpszProxy);
        if (defInfo.lpszProxyBypass) GlobalFree(defInfo.lpszProxyBypass);
        if (defInfo.dwAccessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !proxy.empty()) {
            spec.accessType = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
            spec.proxy = std::move(proxy);
            spec.bypass = std::move(bypass);
            spec.signature = L"DEF|" + spec.proxy + L"|" + spec.bypass;
            return spec;
        }
    }

    spec.accessType = WINHTTP_ACCESS_TYPE_NO_PROXY;
    spec.signature = L"DIRECT";
    return spec;
}

HINTERNET openWinHttpSession(bool isLocal, const ProxySpec& remoteProxy,
                             bool enableHttp2, bool enableDecomp) {
    DWORD accessType = isLocal ? WINHTTP_ACCESS_TYPE_NO_PROXY : remoteProxy.accessType;
    LPCWSTR proxyName = (!isLocal && accessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !remoteProxy.proxy.empty())
        ? remoteProxy.proxy.c_str() : WINHTTP_NO_PROXY_NAME;
    LPCWSTR proxyBypass = (!isLocal && accessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !remoteProxy.bypass.empty())
        ? remoteProxy.bypass.c_str() : WINHTTP_NO_PROXY_BYPASS;

    HINTERNET hSession = WinHttpOpen(L"HoverDict/1.0", accessType, proxyName, proxyBypass, WINHTTP_FLAG_ASYNC);
    if (!hSession) return nullptr;

#ifdef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
    if (enableHttp2) {
        DWORD proto = WINHTTP_PROTOCOL_FLAG_HTTP2;
        WinHttpSetOption(hSession, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &proto, sizeof(proto));
    }
#else
    (void)enableHttp2;
#endif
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
    bool isLocal = false;

    PooledConnect(std::shared_ptr<PooledSession> s, HINTERNET c,
                  std::wstring h, INTERNET_PORT p, bool loc)
        : session(std::move(s)), hConnect(c), host(std::move(h)), port(p), isLocal(loc) {}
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
        ProxySpec remoteProxy;
        if (!isLocal) remoteProxy = resolveRemoteProxySpec();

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
        auto entry = std::make_shared<PooledConnect>(sess, hConn, host, port, isLocal);
        if (cache.size() >= kMaxCachedConnects) cache.erase(cache.begin());
        cache.push_back(entry);
        return entry;
    }

    void invalidate(bool isLocal, const std::wstring& host, INTERNET_PORT port) {
        std::lock_guard<std::mutex> lock(mu_);
        auto& cache = isLocal ? localConns_ : remoteConns_;
        cache.erase(std::remove_if(cache.begin(), cache.end(), [&](const std::shared_ptr<PooledConnect>& c) {
            return c->port == port && c->host == host;
        }), cache.end());
    }

    void reset() {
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
        case ERROR_WINHTTP_TIMEOUT:           return "timed out";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED: return "DNS lookup failed";
        case ERROR_WINHTTP_CANNOT_CONNECT:    return "cannot connect";
        case ERROR_WINHTTP_CONNECTION_ERROR:  return "connection reset";
        case ERROR_WINHTTP_SECURE_FAILURE:    return "TLS/SSL error";
        case ERROR_WINHTTP_OPERATION_CANCELLED: return "Cancelled";
        default: return "error " + std::to_string(err);
    }
}

struct AsyncHttpState {
    HANDLE stepEvent = nullptr;
    HANDLE closedEvent = nullptr;
    std::atomic<DWORD> lastStatus{ 0 };
    std::atomic<DWORD> asyncError{ 0 };
    std::atomic<DWORD> bytesResult{ 0 };

    AsyncHttpState() {
        stepEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        closedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~AsyncHttpState() {
        if (stepEvent) CloseHandle(stepEvent);
        if (closedEvent) CloseHandle(closedEvent);
    }
};

void CALLBACK winHttpStatusCallback(HINTERNET, DWORD_PTR dwContext, DWORD dwStatus,
                                    LPVOID lpvInfo, DWORD dwInfoLen) {
    auto* st = reinterpret_cast<AsyncHttpState*>(dwContext);
    if (!st) return;
    switch (dwStatus) {
        case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
            if (st->closedEvent) SetEvent(st->closedEvent);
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

// RAII wrapper for WINHTTP_FLAG_ASYNC requests with guaranteed HANDLE_CLOSING synchronization.
class AsyncWinHttpRequest {
public:
    ~AsyncWinHttpRequest() { close(); }

    bool openPooled(const ParsedUrl& u, const wchar_t* verb, int resolveMs, int connectMs,
                    int sendMs, int recvMs, std::string& outErr) {
        if (!state_.stepEvent || !state_.closedEvent) { outErr = "Event creation failed"; return false; }
        conn_ = WinHttpPool::instance().acquire(isLoopbackHost(u.host), u.host, u.port, outErr);
        if (!conn_) return false;
        return openRequestOnConnect(conn_->hConnect, u, verb, resolveMs, connectMs, sendMs, recvMs, outErr);
    }

    bool openIsolated(const ParsedUrl& u, const wchar_t* verb, int resolveMs, int connectMs,
                      int sendMs, int recvMs, std::string& outErr) {
        if (!state_.stepEvent || !state_.closedEvent) { outErr = "Event creation failed"; return false; }
        bool isLocal = isLoopbackHost(u.host);
        ProxySpec remoteProxy = isLocal ? ProxySpec{} : resolveRemoteProxySpec();
        HINTERNET hSess = openWinHttpSession(isLocal, remoteProxy, true, false);
        if (!hSess) { outErr = "WinHttpOpen failed"; return false; }
        auto sess = std::make_shared<PooledSession>(hSess);
        HINTERNET hConn = WinHttpConnect(hSess, u.host.c_str(), u.port, 0);
        if (!hConn) { outErr = "WinHttpConnect failed"; return false; }
        conn_ = std::make_shared<PooledConnect>(std::move(sess), hConn, u.host, u.port, isLocal);
        return openRequestOnConnect(conn_->hConnect, u, verb, resolveMs, connectMs, sendMs, recvMs, outErr);
    }

    bool waitForStep(DWORD expected, const char* stepName, uint64_t deadline, DWORD pollSliceMs,
                     const std::atomic<bool>* cancelFlag, bool& outCancelled, std::string& outErr) {
        while (true) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                outCancelled = true;
                outErr = "Cancelled";
                return false;
            }
            uint64_t now = GetTickCount64();
            if (now >= deadline) { outErr = std::string(stepName) + " timed out"; return false; }
            DWORD slice = static_cast<DWORD>(std::min<uint64_t>(pollSliceMs, deadline - now));
            if (WaitForSingleObject(state_.stepEvent, slice) == WAIT_OBJECT_0) {
                DWORD st = state_.lastStatus.load(std::memory_order_acquire);
                if (st == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
                    DWORD err = state_.asyncError.load(std::memory_order_acquire);
                    if (err == ERROR_WINHTTP_OPERATION_CANCELLED && cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                        outCancelled = true;
                        outErr = "Cancelled";
                    } else {
                        outErr = std::string(stepName) + " failed (" + describeWinHttpError(err) + ")";
                    }
                    return false;
                }
                if (st == expected) return true;
                outErr = std::string(stepName) + " unexpected status (" + std::to_string(st) + ")";
                return false;
            }
        }
    }

    bool sendAndReceive(const std::wstring& headers, const std::string* body,
                        uint64_t sendDeadline, uint64_t recvDeadline, DWORD pollSliceMs,
                        const std::atomic<bool>* cancelFlag, bool& outCancelled, std::string& outErr) {
        headers_ = headers;
        const DWORD totalBytes = (body && !body->empty()) ? static_cast<DWORD>(body->size()) : 0;
        // Microsoft async WinHTTP guidance: only pass small bodies via lpOptional; stream larger
        // request bodies (e.g. vision JPEG payloads) chunk-by-chunk with WinHttpWriteData.
        const bool streamBody = (totalBytes > 8192);
        const LPVOID optPtr = (!streamBody && totalBytes > 0)
            ? const_cast<char*>(body->data()) : WINHTTP_NO_REQUEST_DATA;
        const DWORD optLen = (!streamBody && totalBytes > 0) ? totalBytes : 0;

        resetStep();
        DWORD_PTR ctxVal = reinterpret_cast<DWORD_PTR>(&state_);
        if (!WinHttpSendRequest(hRequest_, headers_.c_str(), static_cast<DWORD>(headers_.size()),
                                optPtr, optLen, totalBytes, ctxVal)) {
            outErr = "Send failed (" + describeWinHttpError(GetLastError()) + ")";
            return false;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, "Send", sendDeadline,
                         pollSliceMs, cancelFlag, outCancelled, outErr)) return false;

        if (streamBody) {
            constexpr size_t kWriteChunk = 32768;
            size_t offset = 0;
            while (offset < body->size()) {
                DWORD chunkLen = static_cast<DWORD>(std::min(kWriteChunk, body->size() - offset));
                resetStep();
                if (!WinHttpWriteData(hRequest_, body->data() + offset, chunkLen, nullptr)) {
                    outErr = "Write failed (" + describeWinHttpError(GetLastError()) + ")";
                    return false;
                }
                if (!waitForStep(WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE, "Write", sendDeadline,
                                 pollSliceMs, cancelFlag, outCancelled, outErr)) return false;
                DWORD written = state_.bytesResult.load(std::memory_order_acquire);
                if (written == 0) {
                    outErr = "Write stalled (0 bytes written)";
                    return false;
                }
                offset += written;
            }
        }

        resetStep();
        if (!WinHttpReceiveResponse(hRequest_, nullptr)) {
            outErr = "Receive failed (" + describeWinHttpError(GetLastError()) + ")";
            return false;
        }
        return waitForStep(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, "Receive", recvDeadline,
                           pollSliceMs, cancelFlag, outCancelled, outErr);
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

    // Returns: 1 = read `outBytes` (>0), 0 = EOF, -1 = error/cancelled
    int readChunk(std::vector<char>& buf, DWORD maxRead, uint64_t deadline, DWORD pollSliceMs,
                  const std::atomic<bool>* cancelFlag, DWORD& outBytes, bool& outCancelled, std::string& outErr) {
        outBytes = 0;
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            outCancelled = true; outErr = "Cancelled"; return -1;
        }
        resetStep();
        if (!WinHttpQueryDataAvailable(hRequest_, nullptr)) {
            outErr = "QueryData failed (" + std::to_string(GetLastError()) + ")";
            return -1;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, "QueryData", deadline,
                         pollSliceMs, cancelFlag, outCancelled, outErr)) return -1;

        DWORD avail = state_.bytesResult.load(std::memory_order_acquire);
        if (avail == 0) return 0;

        DWORD toRead = std::min<DWORD>(avail, maxRead);
        if (toRead > buf.size()) buf.resize(toRead);
        resetStep();
        if (!WinHttpReadData(hRequest_, buf.data(), toRead, nullptr)) {
            outErr = "ReadData failed (" + std::to_string(GetLastError()) + ")";
            return -1;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, "ReadData", deadline,
                         pollSliceMs, cancelFlag, outCancelled, outErr)) return -1;

        outBytes = state_.bytesResult.load(std::memory_order_acquire);
        return outBytes > 0 ? 1 : 0;
    }

    void close() {
        if (hRequest_) {
            WinHttpCloseHandle(hRequest_);
            hRequest_ = nullptr;
            if (callbackInstalled_) WaitForSingleObject(state_.closedEvent, 5000);
            callbackInstalled_ = false;
        }
        conn_.reset();
    }

private:
    bool openRequestOnConnect(HINTERNET hConn, const ParsedUrl& u, const wchar_t* verb,
                              int resolveMs, int connectMs, int sendMs, int recvMs, std::string& outErr) {
        hRequest_ = WinHttpOpenRequest(hConn, verb, u.pathAndQuery.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       u.https ? WINHTTP_FLAG_SECURE : 0);
        if (!hRequest_) { outErr = "WinHttpOpenRequest failed"; close(); return false; }
        WinHttpSetTimeouts(hRequest_, resolveMs, connectMs, sendMs, recvMs);
        DWORD_PTR ctxVal = reinterpret_cast<DWORD_PTR>(&state_);
        WinHttpSetOption(hRequest_, WINHTTP_OPTION_CONTEXT_VALUE, &ctxVal, sizeof(ctxVal));
        callbackInstalled_ = (WinHttpSetStatusCallback(
            hRequest_, winHttpStatusCallback,
            WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) != WINHTTP_INVALID_STATUS_CALLBACK);
        if (!callbackInstalled_) { outErr = "WinHttpSetStatusCallback failed"; close(); return false; }
        return true;
    }

    void resetStep() {
        ResetEvent(state_.stepEvent);
        state_.lastStatus.store(0, std::memory_order_release);
        state_.asyncError.store(0, std::memory_order_release);
        state_.bytesResult.store(0, std::memory_order_release);
    }

    std::wstring headers_; // Outlives HANDLE_CLOSING
    AsyncHttpState state_;
    std::shared_ptr<PooledConnect> conn_;
    HINTERNET hRequest_ = nullptr;
    bool callbackInstalled_ = false;
};

HttpResponse performRequest(const wchar_t* verb, const std::string& url, const std::string* body,
                            const std::string& bearerToken, int timeoutMs,
                            const std::atomic<bool>* cancelFlag,
                            const std::string& extraHeadersUtf8 = "") {
    HttpResponse resp;
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) { resp.error = "Cancelled"; return resp; }
    ParsedUrl u = crackUrl(url);
    if (!u.valid) { resp.error = "Invalid URL: " + url; return resp; }

    std::wstring headers = L"Accept: application/json\r\n";
    if (body) headers += L"Content-Type: application/json; charset=utf-8\r\n";
    if (!bearerToken.empty()) headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";
    if (!extraHeadersUtf8.empty()) {
        std::wstring ex = utf8ToWide(extraHeadersUtf8);
        headers += ex;
        if (ex.size() < 2 || ex.substr(ex.size() - 2) != L"\r\n") headers += L"\r\n";
    }

    const bool isLocal = isLoopbackHost(u.host);
    const int effTimeout = std::max(300, timeoutMs);
    const int sendBudgetMs = std::min(effTimeout, std::max(6000, effTimeout / 2));

    std::vector<char> chunk(8192); // Declared BEFORE req so it outlives HANDLE_CLOSING
    AsyncWinHttpRequest req;
    if (!req.openPooled(u, verb, std::min(effTimeout, 4000), std::min(effTimeout, 5000),
                        sendBudgetMs, effTimeout, resp.error)) {
        return resp;
    }

    const uint64_t now0 = GetTickCount64();
    const uint64_t sendDeadline = now0 + static_cast<uint64_t>(sendBudgetMs);
    const uint64_t deadline = now0 + static_cast<uint64_t>(effTimeout);
    bool cancelled = false;
    if (!req.sendAndReceive(headers, body, sendDeadline, deadline, 15, cancelFlag, cancelled, resp.error)) {
        if (!cancelled) WinHttpPool::instance().invalidate(isLocal, u.host, u.port);
        return resp;
    }
    resp.statusCode = static_cast<int>(req.queryStatusCode());

    while (true) {
        DWORD read = 0;
        std::string chunkErr;
        int rc = req.readChunk(chunk, 65536u, deadline, 15, cancelFlag, read, cancelled, chunkErr);
        if (rc == 0) break;
        if (rc < 0) {
            if (cancelled || chunkErr.find("timed out") != std::string::npos ||
                chunkErr.find("failed") != std::string::npos || chunkErr.find("unexpected") != std::string::npos) {
                resp.error = chunkErr;
                resp.statusCode = 0;
                if (!cancelled) WinHttpPool::instance().invalidate(isLocal, u.host, u.port);
            }
            break;
        }
        resp.body.append(chunk.data(), read);
        if (resp.body.size() > 8 * 1024 * 1024) break;
    }
    return resp;
}

} // namespace

void httpResetConnectionPool() {
    WinHttpPool::instance().reset();
}

HttpResponse httpPostJson(const std::string& url, const std::string& jsonBody,
                          const std::string& bearerToken, int timeoutMs,
                          const std::atomic<bool>* cancelFlag,
                          const std::string& extraHeadersUtf8) {
    return performRequest(L"POST", url, &jsonBody, bearerToken, timeoutMs, cancelFlag, extraHeadersUtf8);
}

HttpResponse httpPostJsonStream(const std::string& url, const std::string& jsonBody,
                                const std::string& bearerToken, int timeoutMs,
                                HttpStreamChunkFn onChunk,
                                const std::atomic<bool>* cancelFlag,
                                const std::string& extraHeadersUtf8) {
    HttpResponse resp;
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) { resp.error = "Cancelled"; return resp; }
    ParsedUrl u = crackUrl(url);
    if (!u.valid) { resp.error = "Invalid URL: " + url; return resp; }

    std::wstring headers = L"Accept: text/event-stream, application/json\r\n"
                           L"Content-Type: application/json; charset=utf-8\r\n";
    if (!bearerToken.empty()) headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";
    if (!extraHeadersUtf8.empty()) {
        std::wstring ex = utf8ToWide(extraHeadersUtf8);
        headers += ex;
        if (ex.size() < 2 || ex.substr(ex.size() - 2) != L"\r\n") headers += L"\r\n";
    }

    const bool isLocal = isLoopbackHost(u.host);
    const int effTimeout = std::max(1000, timeoutMs);
    const int sendBudgetMs = std::min(effTimeout, std::max(6000, effTimeout / 2));
    const int idleChunkBudgetMs = std::max(effTimeout, 15000);
    const uint64_t maxTotalStreamMs = static_cast<uint64_t>(std::max(effTimeout * 4, 90000));

    std::vector<char> chunk(4096); // Declared BEFORE req so it outlives HANDLE_CLOSING
    AsyncWinHttpRequest req;
    if (!req.openPooled(u, L"POST", std::min(effTimeout, 4000), std::min(effTimeout, 5000),
                        sendBudgetMs, idleChunkBudgetMs, resp.error)) {
        return resp;
    }

    const uint64_t now0 = GetTickCount64();
    const uint64_t sendDeadline = now0 + static_cast<uint64_t>(sendBudgetMs);
    const uint64_t hdrDeadline = now0 + static_cast<uint64_t>(effTimeout);
    const uint64_t hardDeadline = now0 + maxTotalStreamMs;
    bool cancelled = false;
    if (!req.sendAndReceive(headers, &jsonBody, sendDeadline, hdrDeadline, 15, cancelFlag, cancelled, resp.error)) {
        if (!cancelled) WinHttpPool::instance().invalidate(isLocal, u.host, u.port);
        return resp;
    }
    resp.statusCode = static_cast<int>(req.queryStatusCode());
    const bool streamToCaller = resp.ok() && static_cast<bool>(onChunk);

    while (true) {
        uint64_t now = GetTickCount64();
        uint64_t stepDeadline = streamToCaller
            ? std::min(hardDeadline, now + static_cast<uint64_t>(idleChunkBudgetMs))
            : hdrDeadline;
        DWORD read = 0;
        std::string chunkErr;
        int rc = req.readChunk(chunk, static_cast<DWORD>(chunk.size()), stepDeadline, 15,
                               cancelFlag, read, cancelled, chunkErr);
        if (rc == 0) break;
        if (rc < 0) {
            if (cancelled || chunkErr.find("timed out") != std::string::npos ||
                chunkErr.find("failed") != std::string::npos || chunkErr.find("unexpected") != std::string::npos) {
                resp.error = chunkErr;
                resp.statusCode = 0;
                if (!cancelled) WinHttpPool::instance().invalidate(isLocal, u.host, u.port);
            }
            break;
        }
        if (streamToCaller) {
            if (!onChunk(chunk.data(), read)) {
                if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                    resp.error = "Cancelled";
                    resp.statusCode = 0;
                }
                break;
            }
        } else {
            resp.body.append(chunk.data(), read);
            if (resp.body.size() > 1024 * 1024) break;
        }
    }
    return resp;
}

HttpResponse httpGet(const std::string& url, const std::string& bearerToken,
                     int timeoutMs, const std::atomic<bool>* cancelFlag) {
    return performRequest(L"GET", url, nullptr, bearerToken, timeoutMs, cancelFlag);
}

HttpDownloadResult httpDownloadFile(const std::string& url, const std::wstring& destPath,
                                    const std::string& bearerToken, HttpDownloadProgressFn onProgress,
                                    const std::atomic<bool>* cancelFlag, bool deletePartOnCancel) {
    HttpDownloadResult res;
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
        res.cancelled = true; res.error = "Cancelled"; return res;
    }
    ParsedUrl u = crackUrl(url);
    if (!u.valid) { res.error = "Invalid URL: " + url; return res; }

    size_t slash = destPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) ensureDirRecursiveW(destPath.substr(0, slash));

    std::wstring partPath = destPath + L".part";
    uint64_t existingBytes = getFileSize64W(partPath);

    std::wstring headers = L"Accept: */*\r\n";
    if (!bearerToken.empty()) headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";
    if (existingBytes > 0) headers += L"Range: bytes=" + std::to_wstring(existingBytes) + L"-\r\n";

    std::vector<char> chunk(65536);
    {
        AsyncWinHttpRequest req;
        if (!req.openIsolated(u, L"GET", 10000, 15000, 30000, 60000, res.error)) return res;

        uint64_t now0 = GetTickCount64();
        if (!req.sendAndReceive(headers, nullptr, now0 + 30000, now0 + 45000, 20,
                                cancelFlag, res.cancelled, res.error)) {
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
                res.error = "HTTP " + std::to_string(status) + " (gated/auth required — set HF token in Advanced Config)";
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
            DWORD read = 0;
            int rc = req.readChunk(chunk, static_cast<DWORD>(chunk.size()), GetTickCount64() + 60000,
                                   20, cancelFlag, read, res.cancelled, res.error);
            if (rc == 0) { res.ok = true; break; }
            if (rc < 0) break;

            DWORD written = 0;
            if (!WriteFile(hFile, chunk.data(), read, &written, nullptr) || written != read) {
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
