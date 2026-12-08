#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

struct HttpResponse {
    int statusCode = 0;
    std::string body;
    std::string error;
    bool ok() const { return statusCode >= 200 && statusCode < 300; }
};

struct HttpDownloadResult {
    bool ok = false;
    bool cancelled = false;
    int statusCode = 0;
    uint64_t bytesDownloaded = 0;
    uint64_t totalBytes = 0;
    std::string error;
};

using HttpDownloadProgressFn = std::function<void(uint64_t downloadedBytes, uint64_t totalBytes, double bytesPerSec)>;
using HttpStreamChunkFn = std::function<bool(const char* data, size_t len)>; // return false to abort stream

// Lightweight native WinHTTP POST (JSON) & GET helpers (zero curl/OpenSSL binary bloat).
// Reuses persistent keep-alive / HTTP/2 sessions and streams large async bodies via WinHttpWriteData.
// Checks `cancelFlag` cooperatively so stale requests abort immediately.
HttpResponse httpPostJson(const std::string& url,
                          const std::string& jsonBody,
                          const std::string& bearerToken,
                          int timeoutMs,
                          const std::atomic<bool>* cancelFlag = nullptr,
                          const std::string& extraHeadersUtf8 = "");

// Streaming POST helper for Server-Sent Events (SSE) LLM output.
// On HTTP 2xx, invokes `onChunk` incrementally as bytes arrive; on non-2xx, collects `resp.body` for error/downgrade handling.
HttpResponse httpPostJsonStream(const std::string& url,
                                const std::string& jsonBody,
                                const std::string& bearerToken,
                                int timeoutMs,
                                HttpStreamChunkFn onChunk,
                                const std::atomic<bool>* cancelFlag = nullptr,
                                const std::string& extraHeadersUtf8 = "");

HttpResponse httpGet(const std::string& url,
                     const std::string& bearerToken,
                     int timeoutMs,
                     const std::atomic<bool>* cancelFlag = nullptr);

// Drops cached pooled connections (safe to call during clean app shutdown after workers stop).
void httpResetConnectionPool();

// Streaming 64-bit WinHTTP file downloader (supports >4GB files, resume via .part, redirects,
// instant cooperative cancellation, and <128KB memory footprint).
HttpDownloadResult httpDownloadFile(const std::string& url,
                                    const std::wstring& destPath,
                                    const std::string& bearerToken,
                                    HttpDownloadProgressFn onProgress = nullptr,
                                    const std::atomic<bool>* cancelFlag = nullptr,
                                    bool deletePartOnCancel = true);

} // namespace hoverdict
