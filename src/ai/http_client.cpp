#include "ai/http_client.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <windows.h>
#include <winhttp.h>
#include <algorithm>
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
    p.pathAndQuery.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0) p.pathAndQuery.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (p.pathAndQuery.empty()) p.pathAndQuery = L"/";
    return p;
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
        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE: {
            DWORD avail = (lpvInfo && dwInfoLen >= sizeof(DWORD)) ? *reinterpret_cast<const DWORD*>(lpvInfo) : 0;
            st->bytesResult.store(avail, std::memory_order_release);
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

    bool open(const ParsedUrl& u, const wchar_t* verb, int resolveMs, int connectMs, int sendMs, int recvMs,
              std::string& outErr) {
        if (!state_.stepEvent || !state_.closedEvent) { outErr = "Event creation failed"; return false; }
        bool isLocal = (u.host == L"127.0.0.1" || u.host == L"localhost" || u.host == L"::1");
        DWORD accessType = isLocal ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
        hSession_ = WinHttpOpen(L"HoverDict/1.0", accessType, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
        if (!hSession_) { outErr = "WinHttpOpen failed"; return false; }
        WinHttpSetTimeouts(hSession_, resolveMs, connectMs, sendMs, recvMs);
        hConnect_ = WinHttpConnect(hSession_, u.host.c_str(), u.port, 0);
        if (!hConnect_) { outErr = "WinHttpConnect failed"; close(); return false; }
        hRequest_ = WinHttpOpenRequest(hConnect_, verb, u.pathAndQuery.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       u.https ? WINHTTP_FLAG_SECURE : 0);
        if (!hRequest_) { outErr = "WinHttpOpenRequest failed"; close(); return false; }
        DWORD_PTR ctxVal = reinterpret_cast<DWORD_PTR>(&state_);
        WinHttpSetOption(hRequest_, WINHTTP_OPTION_CONTEXT_VALUE, &ctxVal, sizeof(ctxVal));
        callbackInstalled_ = (WinHttpSetStatusCallback(
            hRequest_, winHttpStatusCallback,
            WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) != WINHTTP_INVALID_STATUS_CALLBACK);
        if (!callbackInstalled_) { outErr = "WinHttpSetStatusCallback failed"; close(); return false; }
        return true;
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
                    outErr = std::string(stepName) + " failed (" +
                             std::to_string(state_.asyncError.load(std::memory_order_acquire)) + ")";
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
        resetStep();
        DWORD_PTR ctxVal = reinterpret_cast<DWORD_PTR>(&state_);
        if (!WinHttpSendRequest(hRequest_, headers_.c_str(), static_cast<DWORD>(headers_.size()),
                                body ? const_cast<char*>(body->data()) : WINHTTP_NO_REQUEST_DATA,
                                body ? static_cast<DWORD>(body->size()) : 0,
                                body ? static_cast<DWORD>(body->size()) : 0, ctxVal)) {
            outErr = "Send failed (" + std::to_string(GetLastError()) + ")";
            return false;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, "Send", sendDeadline,
                         pollSliceMs, cancelFlag, outCancelled, outErr)) return false;

        resetStep();
        if (!WinHttpReceiveResponse(hRequest_, nullptr)) {
            outErr = "Receive failed (" + std::to_string(GetLastError()) + ")";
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
        if (hConnect_) { WinHttpCloseHandle(hConnect_); hConnect_ = nullptr; }
        if (hSession_) { WinHttpCloseHandle(hSession_); hSession_ = nullptr; }
    }

private:
    void resetStep() {
        ResetEvent(state_.stepEvent);
        state_.lastStatus.store(0, std::memory_order_release);
        state_.asyncError.store(0, std::memory_order_release);
        state_.bytesResult.store(0, std::memory_order_release);
    }

    std::wstring headers_; // Outlives HANDLE_CLOSING
    AsyncHttpState state_;
    HINTERNET hSession_ = nullptr;
    HINTERNET hConnect_ = nullptr;
    HINTERNET hRequest_ = nullptr;
    bool callbackInstalled_ = false;
};

HttpResponse performRequest(const wchar_t* verb, const std::string& url, const std::string* body,
                            const std::string& bearerToken, int timeoutMs,
                            const std::atomic<bool>* cancelFlag) {
    HttpResponse resp;
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) { resp.error = "Cancelled"; return resp; }
    ParsedUrl u = crackUrl(url);
    if (!u.valid) { resp.error = "Invalid URL: " + url; return resp; }

    std::wstring headers = L"Accept: application/json\r\n";
    if (body) headers += L"Content-Type: application/json; charset=utf-8\r\n";
    if (!bearerToken.empty()) headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";

    std::vector<char> chunk(8192); // Declared BEFORE req so it outlives HANDLE_CLOSING
    AsyncWinHttpRequest req;
    const int effTimeout = std::max(300, timeoutMs);
    if (!req.open(u, verb, std::min(effTimeout, 4000), std::min(effTimeout, 5000),
                  effTimeout, effTimeout, resp.error)) return resp;

    const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(effTimeout);
    bool cancelled = false;
    if (!req.sendAndReceive(headers, body, deadline, deadline, 15, cancelFlag, cancelled, resp.error)) return resp;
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
            }
            break;
        }
        resp.body.append(chunk.data(), read);
        if (resp.body.size() > 8 * 1024 * 1024) break;
    }
    return resp;
}

} // namespace

HttpResponse httpPostJson(const std::string& url, const std::string& jsonBody,
                          const std::string& bearerToken, int timeoutMs,
                          const std::atomic<bool>* cancelFlag) {
    return performRequest(L"POST", url, &jsonBody, bearerToken, timeoutMs, cancelFlag);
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
        if (!req.open(u, L"GET", 10000, 15000, 30000, 60000, res.error)) return res;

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
