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

// Native HTTP POST (JSON) & GET helpers (WinHTTP on Windows; NSURLSession on macOS).
// Reuses persistent keep-alive / HTTP/2 sessions unless `isolatedConnection` is true (used by hedged retries).
HttpResponse httpPostJson(const std::string& url,
                          const std::string& jsonBody,
                          const std::string& bearerToken,
                          int timeoutMs,
                          const std::atomic<bool>* cancelFlag = nullptr,
                          const std::string& extraHeadersUtf8 = "",
                          bool isolatedConnection = false);

// Streaming POST helper for Server-Sent Events (SSE) LLM output.
// On HTTP 2xx, invokes `onChunk` incrementally as bytes arrive; on non-2xx, collects `resp.body` for error/downgrade handling.
HttpResponse httpPostJsonStream(const std::string& url,
                                const std::string& jsonBody,
                                const std::string& bearerToken,
                                int timeoutMs,
                                HttpStreamChunkFn onChunk,
                                const std::atomic<bool>* cancelFlag = nullptr,
                                const std::string& extraHeadersUtf8 = "",
                                bool isolatedConnection = false);

HttpResponse httpGet(const std::string& url,
                     const std::string& bearerToken,
                     int timeoutMs,
                     const std::atomic<bool>* cancelFlag = nullptr);

// Drops cached pooled connections (safe to call during clean app shutdown after workers stop).
void httpResetConnectionPool();

// Streaming 64-bit file downloader (supports >4GB files, resume via .part, redirects,
// instant cooperative cancellation, and <128KB memory footprint).
HttpDownloadResult httpDownloadFile(const std::string& url,
                                    const std::wstring& destPath,
                                    const std::string& bearerToken,
                                    HttpDownloadProgressFn onProgress = nullptr,
                                    const std::atomic<bool>* cancelFlag = nullptr,
                                    bool deletePartOnCancel = true);

} // namespace hoverdict
