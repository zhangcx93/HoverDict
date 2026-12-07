#include "ai/http_client.h"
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
    wchar_t hostBuf[512]{};
    wchar_t pathBuf[2048]{};
    wchar_t extraBuf[1024]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    uc.lpszExtraInfo = extraBuf;
    uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extraBuf));

    if (!WinHttpCrackUrl(urlW.c_str(), static_cast<DWORD>(urlW.size()), 0, &uc)) {
        return p;
    }
    p.valid = true;
    p.https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    p.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    p.port = uc.nPort;
    p.pathAndQuery.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0) {
        p.pathAndQuery.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }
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

void CALLBACK winHttpStatusCallback(HINTERNET /*hInternet*/,
                                    DWORD_PTR dwContext,
                                    DWORD dwInternetStatus,
                                    LPVOID lpvStatusInformation,
                                    DWORD dwStatusInformationLength) {
    auto* st = reinterpret_cast<AsyncHttpState*>(dwContext);
    if (!st) return;

    switch (dwInternetStatus) {
        case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
            if (st->closedEvent) SetEvent(st->closedEvent);
            break;

        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            st->lastStatus.store(dwInternetStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;

        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE: {
            DWORD avail = 0;
            if (lpvStatusInformation && dwStatusInformationLength >= sizeof(DWORD)) {
                avail = *reinterpret_cast<const DWORD*>(lpvStatusInformation);
            }
            st->bytesResult.store(avail, std::memory_order_release);
            st->lastStatus.store(dwInternetStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;
        }

        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            st->bytesResult.store(dwStatusInformationLength, std::memory_order_release);
            st->lastStatus.store(dwInternetStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;

        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
            DWORD err = ERROR_WINHTTP_OPERATION_CANCELLED;
            if (lpvStatusInformation && dwStatusInformationLength >= sizeof(WINHTTP_ASYNC_RESULT)) {
                err = reinterpret_cast<const WINHTTP_ASYNC_RESULT*>(lpvStatusInformation)->dwError;
            }
            st->asyncError.store(err, std::memory_order_release);
            st->lastStatus.store(dwInternetStatus, std::memory_order_release);
            if (st->stepEvent) SetEvent(st->stepEvent);
            break;
        }

        default:
            break;
    }
}

HttpResponse performRequest(const wchar_t* verb,
                            const std::string& url,
                            const std::string* body,
                            const std::string& bearerToken,
                            int timeoutMs,
                            const std::atomic<bool>* cancelFlag) {
    HttpResponse resp;
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
        resp.error = "Cancelled";
        return resp;
    }

    ParsedUrl u = crackUrl(url);
    if (!u.valid) {
        resp.error = "Invalid URL: " + url;
        return resp;
    }

    // Buffers declared BEFORE AsyncHttpState & handles so they strictly outlive HANDLE_CLOSING
    std::wstring headers = L"Accept: application/json\r\n";
    if (body) {
        headers += L"Content-Type: application/json; charset=utf-8\r\n";
    }
    if (!bearerToken.empty()) {
        headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";
    }
    std::vector<char> chunk(8192);

    AsyncHttpState state;
    if (!state.stepEvent || !state.closedEvent) {
        resp.error = "Event creation failed";
        return resp;
    }

    // Bypass proxy for loopback addresses so local Ollama/llama-server never hits system VPN/proxy
    bool isLocal = (u.host == L"127.0.0.1" || u.host == L"localhost" || u.host == L"::1");
    DWORD accessType = isLocal ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;

    // WINHTTP_FLAG_ASYNC enables instant (<15ms) cooperative cancellation even during DNS/connect/receive!
    HINTERNET hSession = WinHttpOpen(L"HoverDict/1.0", accessType,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                     WINHTTP_FLAG_ASYNC);
    if (!hSession) {
        resp.error = "WinHttpOpen failed";
        return resp;
    }

    const int effTimeout = std::max(300, timeoutMs);
    WinHttpSetTimeouts(hSession,
                       std::min(effTimeout, 4000),
                       std::min(effTimeout, 5000),
                       effTimeout,
                       effTimeout);

    HINTERNET hConnect = WinHttpConnect(hSession, u.host.c_str(), u.port, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        resp.error = "WinHttpConnect failed";
        return resp;
    }

    DWORD flags = u.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, verb, u.pathAndQuery.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        resp.error = "WinHttpOpenRequest failed";
        return resp;
    }

    DWORD_PTR ctxVal = reinterpret_cast<DWORD_PTR>(&state);
    WinHttpSetOption(hRequest, WINHTTP_OPTION_CONTEXT_VALUE, &ctxVal, sizeof(ctxVal));
    bool callbackInstalled = (WinHttpSetStatusCallback(
        hRequest,
        winHttpStatusCallback,
        WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
        0) != WINHTTP_INVALID_STATUS_CALLBACK);

    auto closeAllSafe = [&]() {
        WinHttpCloseHandle(hRequest);
        if (callbackInstalled) {
            // Wait for WinHTTP's guaranteed HANDLE_CLOSING callback before destroying stack buffers/state
            WaitForSingleObject(state.closedEvent, 5000);
        }
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
    };

    if (!callbackInstalled) {
        closeAllSafe();
        resp.error = "WinHttpSetStatusCallback failed";
        return resp;
    }

    const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(effTimeout);

    auto waitForStep = [&](DWORD expectedStatus, const char* stepName) -> bool {
        while (true) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                resp.error = "Cancelled";
                return false;
            }
            uint64_t now = GetTickCount64();
            if (now >= deadline) {
                resp.error = std::string(stepName) + " timed out";
                return false;
            }
            DWORD slice = static_cast<DWORD>(std::min<uint64_t>(15ULL, deadline - now));
            DWORD w = WaitForSingleObject(state.stepEvent, slice);
            if (w == WAIT_OBJECT_0) {
                DWORD st = state.lastStatus.load(std::memory_order_acquire);
                if (st == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
                    resp.error = std::string(stepName) + " failed (" +
                                 std::to_string(state.asyncError.load(std::memory_order_acquire)) + ")";
                    return false;
                }
                if (st == expectedStatus) {
                    return true;
                }
                resp.error = std::string(stepName) + " unexpected status (" + std::to_string(st) + ")";
                return false;
            }
        }
    };

    // 1) Send request asynchronously
    ResetEvent(state.stepEvent);
    state.lastStatus.store(0, std::memory_order_release);
    state.asyncError.store(0, std::memory_order_release);
    if (!WinHttpSendRequest(
            hRequest,
            headers.c_str(),
            static_cast<DWORD>(headers.size()),
            body ? const_cast<char*>(body->data()) : WINHTTP_NO_REQUEST_DATA,
            body ? static_cast<DWORD>(body->size()) : 0,
            body ? static_cast<DWORD>(body->size()) : 0,
            ctxVal)) {
        DWORD err = GetLastError();
        closeAllSafe();
        resp.error = "Send failed (" + std::to_string(err) + ")";
        return resp;
    }
    if (!waitForStep(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, "Send")) {
        closeAllSafe();
        return resp;
    }

    // 2) Receive headers asynchronously
    ResetEvent(state.stepEvent);
    state.lastStatus.store(0, std::memory_order_release);
    if (!WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD err = GetLastError();
        closeAllSafe();
        resp.error = "Receive failed (" + std::to_string(err) + ")";
        return resp;
    }
    if (!waitForStep(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, "Receive")) {
        closeAllSafe();
        return resp;
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
    resp.statusCode = static_cast<int>(status);

    // 3) Stream response body asynchronously
    while (true) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            resp.error = "Cancelled";
            resp.statusCode = 0;
            break;
        }

        ResetEvent(state.stepEvent);
        state.lastStatus.store(0, std::memory_order_release);
        state.bytesResult.store(0, std::memory_order_release);
        if (!WinHttpQueryDataAvailable(hRequest, nullptr)) {
            break;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, "QueryData")) {
            resp.statusCode = 0;
            break;
        }

        DWORD avail = state.bytesResult.load(std::memory_order_acquire);
        if (avail == 0) break;

        DWORD toRead = std::min<DWORD>(avail, 65536u);
        if (toRead > chunk.size()) chunk.resize(toRead);

        ResetEvent(state.stepEvent);
        state.lastStatus.store(0, std::memory_order_release);
        state.bytesResult.store(0, std::memory_order_release);
        if (!WinHttpReadData(hRequest, chunk.data(), toRead, nullptr)) {
            break;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, "ReadData")) {
            resp.statusCode = 0;
            break;
        }

        DWORD read = state.bytesResult.load(std::memory_order_acquire);
        if (read == 0) break;
        resp.body.append(chunk.data(), read);
        if (resp.body.size() > 8 * 1024 * 1024) break; // Safety memory cap
    }

    closeAllSafe();
    return resp;
}

} // namespace

HttpResponse httpPostJson(const std::string& url,
                          const std::string& jsonBody,
                          const std::string& bearerToken,
                          int timeoutMs,
                          const std::atomic<bool>* cancelFlag) {
    return performRequest(L"POST", url, &jsonBody, bearerToken, timeoutMs, cancelFlag);
}

HttpResponse httpGet(const std::string& url,
                     const std::string& bearerToken,
                     int timeoutMs,
                     const std::atomic<bool>* cancelFlag) {
    return performRequest(L"GET", url, nullptr, bearerToken, timeoutMs, cancelFlag);
}

HttpDownloadResult httpDownloadFile(const std::string& url,
                                    const std::wstring& destPath,
                                    const std::string& bearerToken,
                                    HttpDownloadProgressFn onProgress,
                                    const std::atomic<bool>* cancelFlag,
                                    bool deletePartOnCancel) {
    HttpDownloadResult res;
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    ParsedUrl u = crackUrl(url);
    if (!u.valid) {
        res.error = "Invalid URL: " + url;
        return res;
    }

    // Ensure parent directory exists
    {
        size_t pos = 0;
        while ((pos = destPath.find_first_of(L"\\/", pos + 1)) != std::wstring::npos) {
            std::wstring sub = destPath.substr(0, pos);
            if (sub.size() >= 2 && sub.back() != L':') {
                CreateDirectoryW(sub.c_str(), nullptr);
            }
        }
    }

    std::wstring partPath = destPath + L".part";
    uint64_t existingBytes = 0;
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(partPath.c_str(), GetFileExInfoStandard, &fad) &&
            !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            LARGE_INTEGER li{};
            li.LowPart = fad.nFileSizeLow;
            li.HighPart = static_cast<LONG>(fad.nFileSizeHigh);
            if (li.QuadPart > 0) existingBytes = static_cast<uint64_t>(li.QuadPart);
        }
    }

    // Buffers declared BEFORE AsyncHttpState so they strictly outlive HANDLE_CLOSING
    std::wstring headers = L"Accept: */*\r\n";
    if (!bearerToken.empty()) {
        headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";
    }
    if (existingBytes > 0) {
        headers += L"Range: bytes=" + std::to_wstring(existingBytes) + L"-\r\n";
    }
    std::vector<char> chunk(65536);

    AsyncHttpState state;
    if (!state.stepEvent || !state.closedEvent) {
        res.error = "Event creation failed";
        return res;
    }

    bool isLocal = (u.host == L"127.0.0.1" || u.host == L"localhost" || u.host == L"::1");
    DWORD accessType = isLocal ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;

    HINTERNET hSession = WinHttpOpen(L"HoverDict/1.0", accessType,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                     WINHTTP_FLAG_ASYNC);
    if (!hSession) {
        res.error = "WinHttpOpen failed";
        return res;
    }

    WinHttpSetTimeouts(hSession, 10000, 15000, 30000, 60000);

    HINTERNET hConnect = WinHttpConnect(hSession, u.host.c_str(), u.port, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        res.error = "WinHttpConnect failed";
        return res;
    }

    DWORD flags = u.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", u.pathAndQuery.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        res.error = "WinHttpOpenRequest failed";
        return res;
    }

    DWORD_PTR ctxVal = reinterpret_cast<DWORD_PTR>(&state);
    WinHttpSetOption(hRequest, WINHTTP_OPTION_CONTEXT_VALUE, &ctxVal, sizeof(ctxVal));
    bool callbackInstalled = (WinHttpSetStatusCallback(
        hRequest,
        winHttpStatusCallback,
        WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
        0) != WINHTTP_INVALID_STATUS_CALLBACK);

    HANDLE hFile = INVALID_HANDLE_VALUE;
    auto closeAllSafe = [&]() {
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
        }
        WinHttpCloseHandle(hRequest);
        if (callbackInstalled) {
            WaitForSingleObject(state.closedEvent, 5000);
        }
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
    };

    if (!callbackInstalled) {
        closeAllSafe();
        res.error = "WinHttpSetStatusCallback failed";
        return res;
    }

    auto waitForStep = [&](DWORD expectedStatus, const char* stepName, uint64_t stepTimeoutMs) -> bool {
        uint64_t deadline = GetTickCount64() + stepTimeoutMs;
        while (true) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                res.cancelled = true;
                res.error = "Cancelled";
                return false;
            }
            uint64_t now = GetTickCount64();
            if (now >= deadline) {
                res.error = std::string(stepName) + " timed out";
                return false;
            }
            DWORD slice = static_cast<DWORD>(std::min<uint64_t>(20ULL, deadline - now));
            DWORD w = WaitForSingleObject(state.stepEvent, slice);
            if (w == WAIT_OBJECT_0) {
                DWORD st = state.lastStatus.load(std::memory_order_acquire);
                if (st == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
                    res.error = std::string(stepName) + " failed (" +
                                std::to_string(state.asyncError.load(std::memory_order_acquire)) + ")";
                    return false;
                }
                if (st == expectedStatus) return true;
                res.error = std::string(stepName) + " unexpected status (" + std::to_string(st) + ")";
                return false;
            }
        }
    };

    // 1) Send request
    ResetEvent(state.stepEvent);
    state.lastStatus.store(0, std::memory_order_release);
    state.asyncError.store(0, std::memory_order_release);
    if (!WinHttpSendRequest(hRequest, headers.c_str(), static_cast<DWORD>(headers.size()),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, ctxVal)) {
        DWORD err = GetLastError();
        closeAllSafe();
        res.error = "Send failed (" + std::to_string(err) + ")";
        return res;
    }
    if (!waitForStep(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, "Send", 30000)) {
        closeAllSafe();
        if (res.cancelled && deletePartOnCancel) DeleteFileW(partPath.c_str());
        return res;
    }

    // 2) Receive response headers (redirects handled automatically by WinHTTP)
    ResetEvent(state.stepEvent);
    state.lastStatus.store(0, std::memory_order_release);
    if (!WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD err = GetLastError();
        closeAllSafe();
        res.error = "Receive failed (" + std::to_string(err) + ")";
        return res;
    }
    if (!waitForStep(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, "Receive", 45000)) {
        closeAllSafe();
        if (res.cancelled && deletePartOnCancel) DeleteFileW(partPath.c_str());
        return res;
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
    res.statusCode = static_cast<int>(status);

    // Handle 416 Range Not Satisfiable (stale .part >= remote file size): delete .part and retry cleanly once
    if (status == 416 && existingBytes > 0) {
        closeAllSafe();
        DeleteFileW(partPath.c_str());
        return httpDownloadFile(url, destPath, bearerToken, std::move(onProgress), cancelFlag, deletePartOnCancel);
    }

    if (status != 200 && status != 206) {
        closeAllSafe();
        if (status == 401 || status == 403) {
            res.error = "HTTP " + std::to_string(status) + " (gated/auth required — set HF token in Advanced Config)";
        } else if (status == 404) {
            res.error = "File not found on server (HTTP 404)";
        } else {
            res.error = "HTTP " + std::to_string(status);
        }
        return res;
    }

    bool resumed = (status == 206 && existingBytes > 0);
    uint64_t contentLength = 0;
    {
        wchar_t clBuf[64]{};
        DWORD clBytes = sizeof(clBuf);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH,
                                WINHTTP_HEADER_NAME_BY_INDEX, clBuf, &clBytes, WINHTTP_NO_HEADER_INDEX)) {
            contentLength = _wcstoui64(clBuf, nullptr, 10);
        }
    }

    uint64_t startOffset = resumed ? existingBytes : 0;
    uint64_t totalExpected = (contentLength > 0) ? (startOffset + contentLength) : 0;
    res.totalBytes = totalExpected;

    hFile = CreateFileW(partPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                        resumed ? OPEN_EXISTING : CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        closeAllSafe();
        res.error = "Failed to open output file (" + std::to_string(err) + ")";
        return res;
    }
    if (resumed) {
        LARGE_INTEGER zero{};
        SetFilePointerEx(hFile, zero, nullptr, FILE_END);
    }

    uint64_t downloaded = startOffset;
    uint64_t sessionBytes = 0;
    uint64_t tStart = GetTickCount64();
    uint64_t lastEmit = 0;

    if (onProgress) {
        onProgress(downloaded, totalExpected, 0.0);
    }

    // 3) Stream response chunks to disk
    while (true) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            res.cancelled = true;
            res.error = "Cancelled";
            break;
        }

        ResetEvent(state.stepEvent);
        state.lastStatus.store(0, std::memory_order_release);
        state.bytesResult.store(0, std::memory_order_release);
        if (!WinHttpQueryDataAvailable(hRequest, nullptr)) {
            res.error = "QueryData failed (" + std::to_string(GetLastError()) + ")";
            break;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, "QueryData", 60000)) {
            break;
        }

        DWORD avail = state.bytesResult.load(std::memory_order_acquire);
        if (avail == 0) {
            res.ok = true;
            break;
        }

        DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(chunk.size()));
        ResetEvent(state.stepEvent);
        state.lastStatus.store(0, std::memory_order_release);
        state.bytesResult.store(0, std::memory_order_release);
        if (!WinHttpReadData(hRequest, chunk.data(), toRead, nullptr)) {
            res.error = "ReadData failed (" + std::to_string(GetLastError()) + ")";
            break;
        }
        if (!waitForStep(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, "ReadData", 60000)) {
            break;
        }

        DWORD read = state.bytesResult.load(std::memory_order_acquire);
        if (read == 0) {
            res.ok = true;
            break;
        }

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

    res.bytesDownloaded = downloaded;
    closeAllSafe();

    if (!res.ok) {
        if (res.cancelled && deletePartOnCancel) {
            DeleteFileW(partPath.c_str());
        }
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
        uint64_t now = GetTickCount64();
        double sec = std::max(0.05, static_cast<double>(now - tStart) / 1000.0);
        onProgress(downloaded, totalExpected > 0 ? totalExpected : downloaded,
                   static_cast<double>(sessionBytes) / sec);
    }
    return res;
}

} // namespace hoverdict
