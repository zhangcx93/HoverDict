#include "platform/websocket.h"
#include "common/cancel_signal.h"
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
#include <thread>
#include <vector>

namespace hoverdict {
namespace platform {

namespace {

constexpr size_t kMaxWsMessageBytes = 4u * 1024u * 1024u;
constexpr size_t kWsRecvBufBytes = 16384u;

struct ParsedWsUrl {
    bool valid = false;
    bool secure = false;
    std::wstring host;
    INTERNET_PORT port = 80;
    std::wstring pathAndQuery;
};

ParsedWsUrl parseWsUrl(const std::string& rawUrl) {
    ParsedWsUrl out;
    std::string url = trimAscii(rawUrl);
    if (url.empty()) return out;

    bool secure = false;
    if (url.rfind("wss://", 0) == 0 || url.rfind("WSS://", 0) == 0) {
        url = "https://" + url.substr(6);
        secure = true;
    } else if (url.rfind("ws://", 0) == 0 || url.rfind("WS://", 0) == 0) {
        url = "http://" + url.substr(5);
        secure = false;
    } else if (url.rfind("https://", 0) == 0 || url.rfind("HTTPS://", 0) == 0) {
        secure = true;
    }

    std::wstring urlW = utf8ToWide(url);
    if (urlW.empty()) return out;

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[512]{}, pathBuf[2048]{}, extraBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    uc.lpszExtraInfo = extraBuf;
    uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extraBuf));
    if (!WinHttpCrackUrl(urlW.c_str(), static_cast<DWORD>(urlW.size()), 0, &uc)) {
        return out;
    }

    out.valid = true;
    out.secure = secure || (uc.nScheme == INTERNET_SCHEME_HTTPS);
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.port = uc.nPort;
    if (out.host == L"0.0.0.0") {
        out.host = L"127.0.0.1";
    } else if (_wcsicmp(out.host.c_str(), L"localhost") == 0 && out.port > 0) {
        if (isLocalPortListeningV4(out.port) && !isLocalPortListeningV6(out.port)) {
            out.host = L"127.0.0.1";
        }
    }
    out.pathAndQuery.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0) {
        out.pathAndQuery.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }
    if (out.pathAndQuery.empty()) out.pathAndQuery = L"/";
    return out;
}

bool isLoopbackHostW(const std::wstring& host) {
    if (host == L"127.0.0.1" || host == L"::1" || host == L"[::1]") return true;
    return _wcsicmp(host.c_str(), L"localhost") == 0;
}

std::string describeWinHttpWsError(DWORD err) {
    switch (err) {
        case ERROR_WINHTTP_TIMEOUT:                 return "timed out";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:       return "DNS lookup failed";
        case ERROR_WINHTTP_CANNOT_CONNECT:          return "cannot connect";
        case ERROR_WINHTTP_CONNECTION_ERROR:        return "connection reset";
        case ERROR_WINHTTP_SECURE_FAILURE:          return "TLS/SSL error";
        case ERROR_WINHTTP_OPERATION_CANCELLED:     return "Cancelled";
        case ERROR_WINHTTP_INVALID_SERVER_RESPONSE: return "invalid server response";
        default: return "error " + std::to_string(err);
    }
}

struct PooledWsSession {
    HINTERNET hSession = nullptr;
    explicit PooledWsSession(HINTERNET h) : hSession(h) {}
    ~PooledWsSession() {
        if (hSession) WinHttpCloseHandle(hSession);
    }
};

// Lazy shared WinHTTP session pool for WebSocket connections (separate local vs remote proxy signature):
// preserves Schannel TLS session tickets and WinHTTP's async worker pool across ~140s Gemini Live rollovers.
class WsSessionPool {
public:
    static WsSessionPool& instance() {
        static auto* s = new WsSessionPool();
        return *s;
    }

    std::shared_ptr<PooledWsSession> acquire(bool isLocal, std::string& outError) {
        const win32::WinHttpProxySpec proxy = isLocal
            ? win32::WinHttpProxySpec{}
            : win32::getCachedWinHttpProxySpec();

        std::lock_guard<std::mutex> lk(mu_);
        if (isLocal) {
            if (!localSession_) {
                HINTERNET h = openSession(true, proxy);
                if (!h) {
                    outError = "WinHttpOpen failed (" + std::to_string(GetLastError()) + ")";
                    return nullptr;
                }
                localSession_ = std::make_shared<PooledWsSession>(h);
            }
            return localSession_;
        }

        if (!remoteSession_ || remoteProxySig_ != proxy.signature) {
            remoteSession_.reset();
            HINTERNET h = openSession(false, proxy);
            if (!h) {
                outError = "WinHttpOpen failed (" + std::to_string(GetLastError()) + ")";
                return nullptr;
            }
            remoteSession_ = std::make_shared<PooledWsSession>(h);
            remoteProxySig_ = proxy.signature;
        }
        return remoteSession_;
    }

    void reset() {
        std::lock_guard<std::mutex> lk(mu_);
        localSession_.reset();
        remoteSession_.reset();
        remoteProxySig_.clear();
    }

private:
    static HINTERNET openSession(bool isLocal, const win32::WinHttpProxySpec& proxy) {
        const DWORD accessType = isLocal ? WINHTTP_ACCESS_TYPE_NO_PROXY : proxy.accessType;
        LPCWSTR proxyName = (!isLocal && accessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !proxy.proxy.empty())
            ? proxy.proxy.c_str() : WINHTTP_NO_PROXY_NAME;
        LPCWSTR proxyBypass = (!isLocal && accessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !proxy.bypass.empty())
            ? proxy.bypass.c_str() : WINHTTP_NO_PROXY_BYPASS;

        static const std::wstring kUa = L"HoverDict/" + utf8ToWide(HOVERDICT_VERSION_STR);
        HINTERNET sess = WinHttpOpen(kUa.c_str(), accessType, proxyName, proxyBypass, WINHTTP_FLAG_ASYNC);
        if (!sess) return nullptr;
        if (!isLocal) {
#ifdef WINHTTP_OPTION_TCP_KEEPALIVE
            tcp_keepalive ka{};
            ka.onoff = 1;
            ka.keepalivetime = 15000;
            ka.keepaliveinterval = 3000;
            WinHttpSetOption(sess, WINHTTP_OPTION_TCP_KEEPALIVE, &ka, sizeof(ka));
#endif
        }
        return sess;
    }

    std::mutex mu_;
    std::shared_ptr<PooledWsSession> localSession_;
    std::shared_ptr<PooledWsSession> remoteSession_;
    std::wstring remoteProxySig_;
};

struct HandshakeAsyncState {
    HANDLE stepEvent = nullptr;
    HANDLE cancelEvent = nullptr;
    HANDLE closedEvent = nullptr;
    std::atomic<DWORD> lastStatus{ 0 };
    std::atomic<DWORD> asyncError{ 0 };
    std::atomic<DWORD> bytesResult{ 0 };
    std::atomic<bool> cancelled{ false };
    std::wstring headersBuf;
    std::vector<char> errReadBuf;
    std::shared_ptr<PooledWsSession> sessionHold;

    HandshakeAsyncState() : errReadBuf(4096) {
        stepEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        closedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~HandshakeAsyncState() {
        if (stepEvent) CloseHandle(stepEvent);
        if (cancelEvent) CloseHandle(cancelEvent);
        if (closedEvent) CloseHandle(closedEvent);
        sessionHold.reset();
    }
};

struct WsDuplexState {
    HANDLE recvEvent = nullptr;
    HANDLE sendEvent = nullptr;
    HANDLE closedEvent = nullptr;

    std::atomic<DWORD> recvBytes{ 0 };
    std::atomic<DWORD> recvBufType{ 0 };
    std::atomic<DWORD> recvError{ 0 };
    std::atomic<DWORD> sendError{ 0 };
    std::atomic<bool> handleClosed{ false };
    std::atomic<bool> duplexClosed{ false };

    // Buffers and pooled session reference live inside WsDuplexState until HANDLE_CLOSING.
    std::vector<uint8_t> recvBuf;
    std::vector<uint8_t> sendBuf;
    std::shared_ptr<PooledWsSession> sessionHold;

    WsDuplexState() : recvBuf(kWsRecvBufBytes) {
        recvEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        sendEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        closedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~WsDuplexState() {
        if (recvEvent) CloseHandle(recvEvent);
        if (sendEvent) CloseHandle(sendEvent);
        if (closedEvent) CloseHandle(closedEvent);
        sessionHold.reset();
    }

    // Single terminal FSM transition: atomically marks the duplex channel closed and wakes
    // both RX and TX waiters so an RX failure or peer close can never strand a blocked sendFrame().
    void markClosed(bool fromHandleClosing = false) {
        if (fromHandleClosing) {
            handleClosed.store(true, std::memory_order_release);
        }
        duplexClosed.store(true, std::memory_order_release);
        if (recvEvent) SetEvent(recvEvent);
        if (sendEvent) SetEvent(sendEvent);
        if (fromHandleClosing && closedEvent) SetEvent(closedEvent);
    }
};

struct HandshakeCallbackRef {
    std::shared_ptr<HandshakeAsyncState> state;
};

struct WsDuplexCallbackRef {
    std::shared_ptr<WsDuplexState> state;
};

void CALLBACK handshakeCallback(HINTERNET, DWORD_PTR dwContext, DWORD dwStatus,
                                LPVOID lpvInfo, DWORD dwInfoLen) {
    auto* ref = reinterpret_cast<HandshakeCallbackRef*>(dwContext);
    if (!ref) return;
    if (dwStatus == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        auto st = std::move(ref->state);
        delete ref;
        if (st && st->closedEvent) SetEvent(st->closedEvent);
        return;
    }
    HandshakeAsyncState* st = ref->state.get();
    if (!st) return;
    switch (dwStatus) {
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            st->lastStatus.store(dwStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;
        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE: {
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
        default:
            break;
    }
}

void CALLBACK wsDuplexCallback(HINTERNET, DWORD_PTR dwContext, DWORD dwStatus,
                               LPVOID lpvInfo, DWORD dwInfoLen) {
    auto* ref = reinterpret_cast<WsDuplexCallbackRef*>(dwContext);
    if (!ref) return;
    if (dwStatus == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        auto st = std::move(ref->state);
        delete ref;
        if (st) st->markClosed(/*fromHandleClosing=*/true);
        return;
    }
    WsDuplexState* st = ref->state.get();
    if (!st) return;
    switch (dwStatus) {
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            if (lpvInfo && dwInfoLen >= sizeof(WINHTTP_WEB_SOCKET_STATUS)) {
                const auto* ws = reinterpret_cast<const WINHTTP_WEB_SOCKET_STATUS*>(lpvInfo);
                st->recvBytes.store(ws->dwBytesTransferred, std::memory_order_release);
                st->recvBufType.store(static_cast<DWORD>(ws->eBufferType), std::memory_order_release);
                st->recvError.store(0, std::memory_order_release);
            } else {
                st->recvBytes.store(0, std::memory_order_release);
                st->recvError.store(ERROR_WINHTTP_INVALID_SERVER_RESPONSE, std::memory_order_release);
            }
            if (st->recvEvent) SetEvent(st->recvEvent);
            break;
        case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE:
            st->sendError.store(0, std::memory_order_release);
            if (st->sendEvent) SetEvent(st->sendEvent);
            break;
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
            DWORD err = ERROR_WINHTTP_CONNECTION_ERROR;
            DWORD_PTR api = 0;
            if (lpvInfo && dwInfoLen >= sizeof(WINHTTP_ASYNC_RESULT)) {
                const auto* ar = reinterpret_cast<const WINHTTP_ASYNC_RESULT*>(lpvInfo);
                err = ar->dwError;
                api = ar->dwResult;
            }
            if (api == API_WRITE_DATA) {
                st->sendError.store(err, std::memory_order_release);
                if (st->sendEvent) SetEvent(st->sendEvent);
            } else if (api == API_READ_DATA || api == API_RECEIVE_RESPONSE) {
                st->recvError.store(err, std::memory_order_release);
                st->markClosed();
            } else {
                st->recvError.store(err, std::memory_order_release);
                st->sendError.store(err, std::memory_order_release);
                st->markClosed();
            }
            break;
        }
        default:
            break;
    }
}

bool waitHandshakeStep(HandshakeAsyncState& st, DWORD expected, uint64_t deadline,
                       const std::atomic<bool>* cancelFlag, bool& outCancelled, std::string& outErr) {
    const auto isCancelled = [&]() {
        return st.cancelled.load(std::memory_order_acquire) ||
               (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    };
    while (true) {
        if (isCancelled()) {
            outCancelled = true;
            outErr = "Cancelled";
            return false;
        }
        const uint64_t now = GetTickCount64();
        if (now >= deadline) {
            outErr = "WebSocket handshake timed out";
            return false;
        }
        const uint64_t remMs = deadline - now;
        const uint64_t waitMs = std::min<uint64_t>(remMs, 0x7FFFFFFFULL);
        HANDLE handles[2] = { st.stepEvent, st.cancelEvent };
        const DWORD handleCount = cancelFlag ? 2u : 1u;
        const DWORD waitRc = WaitForMultipleObjects(handleCount, handles, FALSE, static_cast<DWORD>(waitMs));
        if (waitRc == WAIT_OBJECT_0 + 1 || isCancelled()) {
            outCancelled = true;
            outErr = "Cancelled";
            return false;
        }
        if (waitRc == WAIT_OBJECT_0) {
            const DWORD got = st.lastStatus.load(std::memory_order_acquire);
            if (got == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
                const DWORD err = st.asyncError.load(std::memory_order_acquire);
                outErr = "WebSocket handshake failed (" + describeWinHttpWsError(err) + ")";
                return false;
            }
            if (got == expected) return true;
            outErr = "WebSocket handshake unexpected status (" + std::to_string(got) + ")";
            return false;
        }
    }
}

std::string readShortHttpErrorBody(HINTERNET hReq, HandshakeAsyncState& st, uint64_t deadline) {
    std::string body;
    while (body.size() < 4096 && GetTickCount64() < deadline) {
        ResetEvent(st.stepEvent);
        st.lastStatus.store(0, std::memory_order_release);
        if (!WinHttpQueryDataAvailable(hReq, nullptr)) break;
        bool ignoredCancel = false;
        std::string ignored;
        if (!waitHandshakeStep(st, WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, deadline, nullptr, ignoredCancel, ignored)) break;
        const DWORD avail = st.bytesResult.load(std::memory_order_acquire);
        if (avail == 0) break;
        const DWORD take = std::min<DWORD>(avail, static_cast<DWORD>(st.errReadBuf.size()));
        ResetEvent(st.stepEvent);
        st.lastStatus.store(0, std::memory_order_release);
        if (!WinHttpReadData(hReq, st.errReadBuf.data(), take, nullptr)) break;
        if (!waitHandshakeStep(st, WINHTTP_CALLBACK_STATUS_READ_COMPLETE, deadline, nullptr, ignoredCancel, ignored)) break;
        const DWORD got = st.bytesResult.load(std::memory_order_acquire);
        if (got == 0) break;
        body.append(st.errReadBuf.data(), got);
    }
    return body;
}

} // namespace

namespace win32 {

void resetPooledWebSocketSession() {
    WsSessionPool::instance().reset();
}

} // namespace win32

struct WebSocketClient::Impl {
    std::mutex handleMu;
    std::mutex sendMu;
    std::mutex cbMu;

    std::shared_ptr<PooledWsSession> session;
    HINTERNET hConnect = nullptr;
    HINTERNET hWs = nullptr;
    std::shared_ptr<WsDuplexState> wsState;
    WebSocketCallbacks cbs;

    std::atomic<bool> open{ false };
    std::atomic<bool> closing{ false };
    std::thread recvThread;

    ~Impl() {
        close(/*waitForRecvThread=*/true);
    }

    bool connect(const WebSocketConnectOptions& opts,
                 WebSocketCallbacks callbacks,
                 const std::atomic<bool>* cancelFlag,
                 std::string& outError) {
        close(true);
        outError.clear();
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            outError = "Cancelled";
            return false;
        }

        const ParsedWsUrl u = parseWsUrl(opts.url);
        if (!u.valid) {
            outError = "Invalid WebSocket URL";
            return false;
        }

        const bool isLocal = isLoopbackHostW(u.host);
        auto pooledSess = WsSessionPool::instance().acquire(isLocal, outError);
        if (!pooledSess) {
            return false;
        }

        HINTERNET conn = WinHttpConnect(pooledSess->hSession, u.host.c_str(), u.port, 0);
        if (!conn) {
            outError = "WinHttpConnect failed (" + std::to_string(GetLastError()) + ")";
            return false;
        }

        HINTERNET req = WinHttpOpenRequest(conn, L"GET", u.pathAndQuery.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           u.secure ? WINHTTP_FLAG_SECURE : 0);
        if (!req) {
            outError = "WinHttpOpenRequest failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(conn);
            return false;
        }

        const int timeoutMs = std::clamp(opts.connectTimeoutMs, 1500, 30000);
        WinHttpSetTimeouts(req, std::min(timeoutMs, 5000), timeoutMs, timeoutMs, timeoutMs);

        if (!WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
            outError = "WinHttpSetOption(UPGRADE_TO_WEB_SOCKET) failed";
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return false;
        }

        auto hsState = std::make_shared<HandshakeAsyncState>();
        if (!hsState->stepEvent || !hsState->cancelEvent || !hsState->closedEvent) {
            outError = "Event creation failed";
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return false;
        }
        hsState->sessionHold = pooledSess;

        ScopedCancelWatch hsCancelWatch(cancelFlag, [hsState]() {
            hsState->cancelled.store(true, std::memory_order_release);
            if (hsState->cancelEvent) SetEvent(hsState->cancelEvent);
        });

        if (WinHttpSetStatusCallback(req, handshakeCallback,
                                     WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
                                     0) == WINHTTP_INVALID_STATUS_CALLBACK) {
            outError = "WinHttpSetStatusCallback failed";
            hsCancelWatch.reset();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return false;
        }
        // Self-owning heap ref freed strictly inside WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING
        // so OS DNS/TLS background threads can never touch freed memory.
        auto* hsRef = new HandshakeCallbackRef{ hsState };
        DWORD_PTR hsCtx = reinterpret_cast<DWORD_PTR>(hsRef);
        if (!WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &hsCtx, sizeof(hsCtx))) {
            delete hsRef;
            WinHttpSetStatusCallback(req, nullptr, 0, 0);
            outError = "WinHttpSetOption(CONTEXT_VALUE) failed";
            hsCancelWatch.reset();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return false;
        }

        for (const auto& h : opts.headers) {
            std::string trimmed = trimAscii(h);
            if (trimmed.empty()) continue;
            hsState->headersBuf += utf8ToWide(trimmed) + L"\r\n";
        }

        auto cleanupReqOnly = [&]() {
            hsCancelWatch.reset();
            if (req) {
                WinHttpCloseHandle(req);
                req = nullptr;
            }
        };

        auto failTransport = [&]() {
            if (!isLocal) win32::invalidateWinHttpProxyCache();
            cleanupReqOnly();
            WinHttpCloseHandle(conn);
            return false;
        };

        const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(timeoutMs);
        ResetEvent(hsState->stepEvent);
        if (!WinHttpSendRequest(req,
                                hsState->headersBuf.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hsState->headersBuf.c_str(),
                                hsState->headersBuf.empty() ? 0 : static_cast<DWORD>(hsState->headersBuf.size()),
                                WINHTTP_NO_REQUEST_DATA, 0, 0, hsCtx)) {
            outError = "WebSocket SendRequest failed (" + describeWinHttpWsError(GetLastError()) + ")";
            return failTransport();
        }
        bool hsCancelled = false;
        if (!waitHandshakeStep(*hsState, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, deadline,
                               cancelFlag, hsCancelled, outError)) {
            if (hsCancelled) {
                cleanupReqOnly();
                WinHttpCloseHandle(conn);
                return false;
            }
            return failTransport();
        }

        ResetEvent(hsState->stepEvent);
        if (!WinHttpReceiveResponse(req, nullptr)) {
            outError = "WebSocket ReceiveResponse failed (" + describeWinHttpWsError(GetLastError()) + ")";
            return failTransport();
        }
        if (!waitHandshakeStep(*hsState, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, deadline,
                               cancelFlag, hsCancelled, outError)) {
            if (hsCancelled) {
                cleanupReqOnly();
                WinHttpCloseHandle(conn);
                return false;
            }
            return failTransport();
        }

        DWORD statusCode = 0;
        DWORD statusSz = sizeof(statusCode);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSz, WINHTTP_NO_HEADER_INDEX);
        if (statusCode != 101) {
            std::string errBody = readShortHttpErrorBody(req, *hsState, GetTickCount64() + 1200ULL);
            cleanupReqOnly();
            WinHttpCloseHandle(conn);
            outError = "WebSocket upgrade rejected (HTTP " + std::to_string(statusCode) + ")";
            if (!errBody.empty()) {
                if (errBody.size() > 240) errBody.resize(240);
                outError += ": " + errBody;
            }
            return false;
        }

        auto state = std::make_shared<WsDuplexState>();
        if (!state->recvEvent || !state->sendEvent || !state->closedEvent) {
            cleanupReqOnly();
            WinHttpCloseHandle(conn);
            outError = "WebSocket event creation failed";
            return false;
        }
        state->sessionHold = pooledSess;

        // Pass 0 context during CompleteUpgrade so the inherited handshakeCallback cannot misinterpret
        // `WsDuplexState*` as `HandshakeCallbackRef*`, then install `wsDuplexCallback` + self-owning ref.
        HINTERNET ws = WinHttpWebSocketCompleteUpgrade(req, 0);
        cleanupReqOnly();
        if (!ws) {
            outError = "WinHttpWebSocketCompleteUpgrade failed (" + describeWinHttpWsError(GetLastError()) + ")";
            WinHttpCloseHandle(conn);
            return false;
        }

        if (WinHttpSetStatusCallback(ws, wsDuplexCallback,
                                     WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
                                     0) == WINHTTP_INVALID_STATUS_CALLBACK) {
            outError = "WinHttpSetStatusCallback(ws) failed";
            WinHttpSetStatusCallback(ws, nullptr, 0, 0);
            WinHttpCloseHandle(ws);
            WinHttpCloseHandle(conn);
            return false;
        }
        auto* wsRef = new WsDuplexCallbackRef{ state };
        DWORD_PTR wsCtx = reinterpret_cast<DWORD_PTR>(wsRef);
        if (!WinHttpSetOption(ws, WINHTTP_OPTION_CONTEXT_VALUE, &wsCtx, sizeof(wsCtx))) {
            delete wsRef;
            WinHttpSetStatusCallback(ws, nullptr, 0, 0);
            outError = "WinHttpSetOption(ws CONTEXT_VALUE) failed";
            WinHttpCloseHandle(ws);
            WinHttpCloseHandle(conn);
            return false;
        }

        {
            std::lock_guard<std::mutex> clk(cbMu);
            cbs = std::move(callbacks);
        }
        {
            std::lock_guard<std::mutex> hlk(handleMu);
            session = std::move(pooledSess);
            hConnect = conn;
            hWs = ws;
            wsState = state;
            closing.store(false, std::memory_order_release);
            open.store(true, std::memory_order_release);
        }

        recvThread = std::thread([this, state]() { recvLoop(state); });
        return true;
    }

    bool sendFrame(WINHTTP_WEB_SOCKET_BUFFER_TYPE bufType, const uint8_t* data, size_t len, std::string& outError) {
        outError.clear();
        std::lock_guard<std::mutex> slk(sendMu);
        if (!open.load(std::memory_order_acquire) || closing.load(std::memory_order_acquire)) {
            outError = "WebSocket closed";
            return false;
        }

        std::shared_ptr<WsDuplexState> st;
        DWORD rc = ERROR_INVALID_HANDLE;
        {
            std::lock_guard<std::mutex> hlk(handleMu);
            if (!hWs || !wsState || closing.load(std::memory_order_acquire)) {
                outError = "WebSocket closed";
                return false;
            }
            st = wsState;
            st->sendBuf.assign(data, data + len);
            ResetEvent(st->sendEvent);
            st->sendError.store(0, std::memory_order_release);
            rc = WinHttpWebSocketSend(
                hWs,
                bufType,
                st->sendBuf.empty() ? nullptr : st->sendBuf.data(),
                static_cast<DWORD>(st->sendBuf.size()));
        }

        if (rc != ERROR_SUCCESS) {
            outError = "WebSocket send failed (" + describeWinHttpWsError(rc) + ")";
            return false;
        }

        const uint64_t deadline = GetTickCount64() + 10000ULL;
        auto isChannelClosed = [&]() {
            return !open.load(std::memory_order_acquire) ||
                   closing.load(std::memory_order_acquire) ||
                   st->duplexClosed.load(std::memory_order_acquire) ||
                   st->handleClosed.load(std::memory_order_acquire);
        };
        while (true) {
            if (isChannelClosed()) {
                outError = "WebSocket closed";
                return false;
            }
            const uint64_t now = GetTickCount64();
            if (now >= deadline) {
                outError = "WebSocket send timed out";
                return false;
            }
            const DWORD slice = static_cast<DWORD>(std::min<uint64_t>(deadline - now, 0x7FFFFFFFULL));
            if (WaitForSingleObject(st->sendEvent, slice) == WAIT_OBJECT_0) {
                if (isChannelClosed()) {
                    outError = "WebSocket closed";
                    return false;
                }
                const DWORD err = st->sendError.load(std::memory_order_acquire);
                if (err != 0) {
                    outError = "WebSocket send failed (" + describeWinHttpWsError(err) + ")";
                    return false;
                }
                return true;
            }
        }
    }

    void recvLoop(std::shared_ptr<WsDuplexState> st) {
        std::string textAccum;
        std::vector<uint8_t> binAccum;
        bool textOverflow = false;
        bool binOverflow = false;

        while (!closing.load(std::memory_order_acquire)) {
            DWORD rc = ERROR_INVALID_HANDLE;
            {
                std::lock_guard<std::mutex> hlk(handleMu);
                if (!hWs || closing.load(std::memory_order_acquire)) break;
                ResetEvent(st->recvEvent);
                st->recvError.store(0, std::memory_order_release);
                st->recvBytes.store(0, std::memory_order_release);
                rc = WinHttpWebSocketReceive(
                    hWs,
                    st->recvBuf.data(),
                    static_cast<DWORD>(st->recvBuf.size()),
                    nullptr,
                    nullptr);
            }

            if (rc != ERROR_SUCCESS) {
                if (!closing.load(std::memory_order_acquire)) {
                    open.store(false, std::memory_order_release);
                    st->markClosed();
                    notifyError("WebSocket receive failed (" + describeWinHttpWsError(rc) + ")");
                }
                break;
            }

            if (WaitForSingleObject(st->recvEvent, INFINITE) != WAIT_OBJECT_0) {
                break;
            }
            if (closing.load(std::memory_order_acquire) || st->handleClosed.load(std::memory_order_acquire)) {
                break;
            }

            const DWORD err = st->recvError.load(std::memory_order_acquire);
            if (err != 0) {
                open.store(false, std::memory_order_release);
                st->markClosed();
                notifyError("WebSocket receive error (" + describeWinHttpWsError(err) + ")");
                break;
            }

            const DWORD bytes = st->recvBytes.load(std::memory_order_acquire);
            const auto bType = static_cast<WINHTTP_WEB_SOCKET_BUFFER_TYPE>(st->recvBufType.load(std::memory_order_acquire));

            if (bType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                USHORT closeCode = 1000;
                char reasonBuf[256]{};
                DWORD reasonLen = 0;
                {
                    std::lock_guard<std::mutex> hlk(handleMu);
                    if (hWs) {
                        WinHttpWebSocketQueryCloseStatus(hWs, &closeCode, reasonBuf, sizeof(reasonBuf) - 1, &reasonLen);
                    }
                }
                open.store(false, std::memory_order_release);
                st->markClosed();
                std::string reason(reasonBuf, std::min<DWORD>(reasonLen, static_cast<DWORD>(sizeof(reasonBuf) - 1)));
                notifyClosed(closeCode, reason);
                break;
            }

            if (bType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE ||
                bType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                if (!textOverflow && textAccum.size() + bytes <= kMaxWsMessageBytes) {
                    textAccum.append(reinterpret_cast<const char*>(st->recvBuf.data()), bytes);
                } else {
                    textOverflow = true;
                    textAccum.clear();
                }
                if (bType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                    if (!textOverflow) {
                        std::string msg = std::move(textAccum);
                        textAccum.clear();
                        notifyText(msg);
                    }
                    textOverflow = false;
                }
            } else if (bType == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE ||
                       bType == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                if (!binOverflow && binAccum.size() + bytes <= kMaxWsMessageBytes) {
                    binAccum.insert(binAccum.end(), st->recvBuf.data(), st->recvBuf.data() + bytes);
                } else {
                    binOverflow = true;
                    binAccum.clear();
                }
                if (bType == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                    if (!binOverflow) {
                        std::vector<uint8_t> msg = std::move(binAccum);
                        binAccum.clear();
                        notifyBinary(msg.data(), msg.size());
                    }
                    binOverflow = false;
                }
            }
        }
        open.store(false, std::memory_order_release);
        st->markClosed();
    }

    void notifyText(const std::string& msg) {
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = cbs.onTextMessage;
        }
        if (cb && !closing.load(std::memory_order_acquire)) cb(msg);
    }

    void notifyBinary(const uint8_t* data, size_t len) {
        std::function<void(const uint8_t*, size_t)> cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = cbs.onBinaryMessage;
        }
        if (cb && !closing.load(std::memory_order_acquire)) cb(data, len);
    }

    void notifyClosed(uint16_t code, const std::string& reason) {
        std::function<void(uint16_t, const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = cbs.onClosed;
        }
        if (cb && !closing.load(std::memory_order_acquire)) cb(code, reason);
    }

    void notifyError(const std::string& err) {
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            cb = cbs.onError;
        }
        if (cb && !closing.load(std::memory_order_acquire)) cb(err);
    }

    void close(bool waitForRecvThread) {
        closing.store(true, std::memory_order_release);
        open.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> clk(cbMu);
            cbs = {};
        }

        HINTERNET wsToClose = nullptr;
        HINTERNET connToClose = nullptr;
        std::shared_ptr<PooledWsSession> sessToRelease;
        std::shared_ptr<WsDuplexState> st;
        {
            std::lock_guard<std::mutex> hlk(handleMu);
            wsToClose = hWs; hWs = nullptr;
            connToClose = hConnect; hConnect = nullptr;
            sessToRelease = std::move(session);
            st = wsState;
        }

        if (st) st->markClosed();
        if (wsToClose) {
            WinHttpCloseHandle(wsToClose);
            if (st && st->closedEvent) {
                WaitForSingleObject(st->closedEvent, 1500);
            }
        }
        if (st) st->markClosed();

        if (waitForRecvThread && recvThread.joinable()) {
            if (recvThread.get_id() != std::this_thread::get_id()) {
                recvThread.join();
            }
        }

        {
            std::lock_guard<std::mutex> slk(sendMu);
            std::lock_guard<std::mutex> hlk(handleMu);
            wsState.reset();
        }
        if (connToClose) WinHttpCloseHandle(connToClose);
        // `sessToRelease` drops this socket's shared_ptr without closing the pooled WinHTTP session.
        sessToRelease.reset();
    }
};

WebSocketClient::WebSocketClient() : impl_(std::make_unique<Impl>()) {}
WebSocketClient::~WebSocketClient() = default;

bool WebSocketClient::connect(const WebSocketConnectOptions& opts,
                              WebSocketCallbacks cbs,
                              const std::atomic<bool>* cancelFlag,
                              std::string& outError) {
    return impl_->connect(opts, std::move(cbs), cancelFlag, outError);
}

bool WebSocketClient::sendText(const std::string& utf8, std::string& outError) {
    return impl_->sendFrame(
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        reinterpret_cast<const uint8_t*>(utf8.data()),
        utf8.size(),
        outError);
}

bool WebSocketClient::sendBinary(const uint8_t* data, size_t len, std::string& outError) {
    return impl_->sendFrame(WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, data, len, outError);
}

void WebSocketClient::close() {
    if (impl_) impl_->close(/*waitForRecvThread=*/true);
}

bool WebSocketClient::isOpen() const {
    return impl_ && impl_->open.load(std::memory_order_acquire);
}

} // namespace platform
} // namespace hoverdict
