#include "ai/http_client.h"
#include "common/cancel_signal.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "common/version_info.h"
#include "platform/net.h"
#include "platform/platform.h"

#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {
namespace {

std::string describeNsUrlError(NSError* err) {
    if (!err) return {};
    if ([err.domain isEqualToString:NSURLErrorDomain]) {
        switch (err.code) {
            case NSURLErrorCancelled:
                return "Cancelled";
            case NSURLErrorTimedOut:
                return "timed out";
            case NSURLErrorCannotFindHost:
            case NSURLErrorDNSLookupFailed:
                return "DNS lookup failed";
            case NSURLErrorCannotConnectToHost:
                return "cannot connect";
            case NSURLErrorNetworkConnectionLost:
            case NSURLErrorNotConnectedToInternet:
                return "connection reset";
            case NSURLErrorSecureConnectionFailed:
            case NSURLErrorServerCertificateHasBadDate:
            case NSURLErrorServerCertificateUntrusted:
            case NSURLErrorServerCertificateHasUnknownRoot:
            case NSURLErrorServerCertificateNotYetValid:
            case NSURLErrorClientCertificateRejected:
            case NSURLErrorClientCertificateRequired:
                return "TLS/SSL error";
            default:
                break;
        }
    }
    if (err.localizedDescription && err.localizedDescription.length > 0) {
        return std::string([err.localizedDescription UTF8String]);
    }
    return "HTTP request failed";
}

bool isLoopbackHostUtf8(const std::string& host) {
    std::string low = toLowerAscii(trimAscii(host));
    return low == "localhost" || low == "127.0.0.1" || low == "::1" || low == "[::1]" || low == "0.0.0.0";
}

bool shouldRewriteMacLocalhostToV4(int port, bool invalidateOnly = false) {
    struct Entry { int port = 0; bool rewriteV4 = false; uint64_t expiresMs = 0; };
    static std::mutex sMu;
    static std::vector<Entry> sCache;
    const uint64_t now = platform::monotonicMs();
    {
        std::lock_guard<std::mutex> lk(sMu);
        if (invalidateOnly) {
            if (port <= 0) sCache.clear();
            else sCache.erase(std::remove_if(sCache.begin(), sCache.end(),
                                             [port](const Entry& e) { return e.port == port; }), sCache.end());
            return false;
        }
        for (const auto& e : sCache) {
            if (e.port == port && now < e.expiresMs) return e.rewriteV4;
        }
    }
    const bool rewrite = platform::isLocalPortListeningV4(port) && !platform::isLocalPortListeningV6(port);
    {
        std::lock_guard<std::mutex> lk(sMu);
        for (auto& e : sCache) {
            if (e.port == port) { e.rewriteV4 = rewrite; e.expiresMs = now + 8000ULL; return rewrite; }
        }
        if (sCache.size() >= 16) sCache.erase(sCache.begin());
        sCache.push_back({ port, rewrite, now + 8000ULL });
    }
    return rewrite;
}

// Rewrites 0.0.0.0 -> 127.0.0.1 and bypasses IPv6 ::1 stalls on localhost when only IPv4 is listening.
std::string normalizeMacRequestUrl(const std::string& url, bool& outIsLocal, int* outPort = nullptr) {
    outIsLocal = false;
    if (outPort) *outPort = 0;
    NSString* nsUrl = [NSString stringWithUTF8String:url.c_str()];
    if (!nsUrl) return url;
    NSURLComponents* comps = [NSURLComponents componentsWithString:nsUrl];
    if (!comps || !comps.host) return url;

    std::string host([comps.host UTF8String]);
    int port = comps.port ? [comps.port intValue] : ([comps.scheme isEqualToString:@"https"] ? 443 : 80);
    if (outPort) *outPort = port;
    outIsLocal = isLoopbackHostUtf8(host);
    if (!outIsLocal) return url;

    std::string low = toLowerAscii(host);
    if (low == "0.0.0.0") {
        comps.host = @"127.0.0.1";
    } else if (low == "localhost" && port > 0 && shouldRewriteMacLocalhostToV4(port)) {
        comps.host = @"127.0.0.1";
    }
    NSString* rebuilt = comps.URL.absoluteString;
    return rebuilt ? std::string([rebuilt UTF8String]) : url;
}

NSMutableURLRequest* buildRequest(const std::string& method,
                                  const std::string& url,
                                  const std::string& bearerToken,
                                  int timeoutMs,
                                  const std::string& extraHeadersUtf8,
                                  const std::string* jsonBody,
                                  bool streamMode) {
    NSString* nsUrl = [NSString stringWithUTF8String:url.c_str()];
    NSURL* u = nsUrl ? [NSURL URLWithString:nsUrl] : nil;
    if (!u) return nil;

    NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:u];
    req.HTTPMethod = [NSString stringWithUTF8String:method.c_str()];
    req.timeoutInterval = std::max(0.015, static_cast<double>(timeoutMs) / 1000.0);
    req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;

    [req setValue:(streamMode ? @"text/event-stream, application/json" : @"application/json")
        forHTTPHeaderField:@"Accept"];
    [req setValue:@"HoverDict/" HOVERDICT_VERSION_STR forHTTPHeaderField:@"User-Agent"];
    if (jsonBody) {
        [req setValue:@"application/json; charset=utf-8" forHTTPHeaderField:@"Content-Type"];
        req.HTTPBody = [NSData dataWithBytes:jsonBody->data() length:jsonBody->size()];
    }
    if (!bearerToken.empty()) {
        std::string auth = "Bearer " + bearerToken;
        NSString* nsAuth = [NSString stringWithUTF8String:auth.c_str()];
        if (nsAuth) [req setValue:nsAuth forHTTPHeaderField:@"Authorization"];
    }
    if (!extraHeadersUtf8.empty()) {
        size_t pos = 0;
        while (pos < extraHeadersUtf8.size()) {
            size_t eol = extraHeadersUtf8.find('\n', pos);
            if (eol == std::string::npos) eol = extraHeadersUtf8.size();
            std::string line = trimAscii(extraHeadersUtf8.substr(pos, eol - pos));
            pos = eol + 1;
            size_t colon = line.find(':');
            if (colon == std::string::npos || colon == 0) continue;
            std::string k = trimAscii(line.substr(0, colon));
            std::string v = trimAscii(line.substr(colon + 1));
            if (!k.empty()) {
                NSString* nsK = [NSString stringWithUTF8String:k.c_str()];
                NSString* nsV = [NSString stringWithUTF8String:v.c_str()];
                if (nsK && nsV) [req setValue:nsV forHTTPHeaderField:nsK];
            }
        }
    }
    return req;
}

struct StreamTaskContext {
    std::mutex mu;
    std::condition_variable cv;
    bool headersReceived = false;
    bool done = false;
    bool detachedByCaller = false;
    bool abortedByClient = false;
    bool transportFailure = false;
    bool isStreamMode = false;
    bool hasChunkCallback = false;
    bool cancelSignalled = false;
    int statusCode = 0;
    uint64_t lastActivityMs = 0;
    std::string body;
    std::deque<std::string> pendingChunks;
    std::string error;
    const std::atomic<bool>* cancelFlag = nullptr;
};

struct DownloadTaskContext {
    std::mutex mu;
    std::condition_variable cv;
    std::ofstream file;
    std::wstring partPath;
    uint64_t downloaded = 0;
    uint64_t total = 0;
    uint64_t existingOffset = 0;
    uint64_t startMs = 0;
    uint64_t lastReportMs = 0;
    HttpDownloadProgressFn onProgress;
    const std::atomic<bool>* cancelFlag = nullptr;
    bool done = false;
    bool cancelledByClient = false;
    bool acceptBody = false;
    int statusCode = 0;
    std::string error;
};

} // namespace
} // namespace hoverdict

@interface HoverDictPoolDelegate : NSObject <NSURLSessionDataDelegate> {
    std::mutex _mapMu;
    std::unordered_map<NSUInteger, std::shared_ptr<hoverdict::StreamTaskContext>> _tasks;
}
- (void)registerContext:(std::shared_ptr<hoverdict::StreamTaskContext>)ctx forTaskId:(NSUInteger)taskId;
- (void)unregisterTaskId:(NSUInteger)taskId;
- (std::shared_ptr<hoverdict::StreamTaskContext>)contextForTaskId:(NSUInteger)taskId;
@end

@implementation HoverDictPoolDelegate

- (void)registerContext:(std::shared_ptr<hoverdict::StreamTaskContext>)ctx forTaskId:(NSUInteger)taskId {
    std::lock_guard<std::mutex> lk(_mapMu);
    _tasks[taskId] = std::move(ctx);
}

- (void)unregisterTaskId:(NSUInteger)taskId {
    std::lock_guard<std::mutex> lk(_mapMu);
    _tasks.erase(taskId);
}

- (std::shared_ptr<hoverdict::StreamTaskContext>)contextForTaskId:(NSUInteger)taskId {
    std::lock_guard<std::mutex> lk(_mapMu);
    auto it = _tasks.find(taskId);
    return (it != _tasks.end()) ? it->second : nullptr;
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    auto ctx = [self contextForTaskId:dataTask.taskIdentifier];
    if (!ctx) {
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    const std::atomic<bool>* cfSnap = nullptr;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (ctx->detachedByCaller || ctx->cancelSignalled) {
            [dataTask cancel];
            completionHandler(NSURLSessionResponseCancel);
            return;
        }
        cfSnap = ctx->cancelFlag;
    }
    if (cfSnap && cfSnap->load(std::memory_order_acquire)) {
        [dataTask cancel];
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
            ctx->statusCode = static_cast<int>(((NSHTTPURLResponse*)response).statusCode);
        }
        ctx->headersReceived = true;
        ctx->lastActivityMs = hoverdict::platform::monotonicMs();
    }
    ctx->cv.notify_all();
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data {
    (void)session;
    auto ctx = [self contextForTaskId:dataTask.taskIdentifier];
    if (!ctx) return;

    const char* bytes = static_cast<const char*>(data.bytes);
    const size_t len = static_cast<size_t>(data.length);
    bool shouldCancel = false;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (ctx->detachedByCaller || ctx->abortedByClient || ctx->cancelSignalled ||
            (ctx->cancelFlag && ctx->cancelFlag->load(std::memory_order_acquire))) {
            shouldCancel = true;
        } else {
            ctx->lastActivityMs = hoverdict::platform::monotonicMs();
            if (ctx->isStreamMode && ctx->hasChunkCallback && ctx->statusCode >= 200 && ctx->statusCode < 300) {
                // Hand off bytes to the calling worker thread instead of executing user callbacks on the
                // shared serial NSURLSession delegateQueue (prevents cross-stream head-of-line blocking).
                if (len > 0) ctx->pendingChunks.emplace_back(bytes, len);
            } else if (ctx->body.size() + len <= 32 * 1024 * 1024) {
                ctx->body.append(bytes, len);
            }
        }
    }
    if (shouldCancel) [dataTask cancel];
    ctx->cv.notify_all();
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)err {
    (void)session;
    auto ctx = [self contextForTaskId:task.taskIdentifier];
    [self unregisterTaskId:task.taskIdentifier];
    if (!ctx) return;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (err && !ctx->abortedByClient) {
            const bool isUrlDomain = [err.domain isEqualToString:NSURLErrorDomain];
            const bool isCancelOrTimeout = isUrlDomain &&
                (err.code == NSURLErrorCancelled || err.code == NSURLErrorTimedOut);
            if (!isCancelOrTimeout) ctx->transportFailure = true;
            if (ctx->error.empty()) ctx->error = hoverdict::describeNsUrlError(err);
        }
        ctx->done = true;
    }
    ctx->cv.notify_all();
}

@end

@interface HoverDictDownloadDelegate : NSObject <NSURLSessionDataDelegate> {
    std::shared_ptr<hoverdict::DownloadTaskContext> _ctx;
}
- (instancetype)initWithContext:(std::shared_ptr<hoverdict::DownloadTaskContext>)ctx;
@end

@implementation HoverDictDownloadDelegate

- (instancetype)initWithContext:(std::shared_ptr<hoverdict::DownloadTaskContext>)ctx {
    self = [super init];
    if (self) {
        _ctx = std::move(ctx);
    }
    return self;
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    auto ctx = _ctx;
    if (!ctx) {
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    bool shouldCancel = false;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (ctx->cancelledByClient || (ctx->cancelFlag && ctx->cancelFlag->load(std::memory_order_acquire))) {
            shouldCancel = true;
        } else if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
            NSHTTPURLResponse* http = (NSHTTPURLResponse*)response;
            int sc = static_cast<int>(http.statusCode);
            ctx->statusCode = sc;
            int64_t expected = http.expectedContentLength;
            if (sc == 206) {
                ctx->acceptBody = true;
                if (expected > 0) ctx->total = ctx->existingOffset + static_cast<uint64_t>(expected);
            } else if (sc == 200) {
                ctx->acceptBody = true;
                if (ctx->existingOffset > 0) {
                    if (ctx->file.is_open()) ctx->file.close();
                    ctx->file.open(hoverdict::fsPathFromWide(ctx->partPath), std::ios::binary | std::ios::trunc);
                    ctx->downloaded = 0;
                    ctx->existingOffset = 0;
                }
                ctx->total = (expected > 0) ? static_cast<uint64_t>(expected) : 0;
            } else {
                // Never append 4xx/5xx/416 error bodies onto an existing .part file.
                ctx->acceptBody = false;
                ctx->done = true;
                shouldCancel = true;
            }
        }
    }
    if (shouldCancel) {
        ctx->cv.notify_all();
        [dataTask cancel];
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data {
    (void)session;
    auto ctx = _ctx;
    if (!ctx) return;
    bool shouldCancel = false;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (ctx->cancelledByClient || (ctx->cancelFlag && ctx->cancelFlag->load(std::memory_order_acquire))) {
            shouldCancel = true;
        } else if (!ctx->acceptBody || !ctx->file.is_open() || !ctx->file.good()) {
            shouldCancel = true;
        } else {
            ctx->file.write(static_cast<const char*>(data.bytes), static_cast<std::streamsize>(data.length));
            ctx->downloaded += static_cast<uint64_t>(data.length);

            uint64_t now = hoverdict::platform::monotonicMs();
            if (ctx->onProgress && (now - ctx->lastReportMs >= 80)) {
                ctx->lastReportMs = now;
                double secs = std::max(0.05, static_cast<double>(now - ctx->startMs) / 1000.0);
                uint64_t deltaBytes = (ctx->downloaded >= ctx->existingOffset)
                    ? (ctx->downloaded - ctx->existingOffset) : ctx->downloaded;
                double bps = static_cast<double>(deltaBytes) / secs;
                ctx->onProgress(ctx->downloaded, ctx->total, bps);
            }
        }
    }
    if (shouldCancel) {
        [dataTask cancel];
    }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)err {
    (void)session; (void)task;
    auto ctx = _ctx;
    if (!ctx) return;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (!ctx->cancelledByClient && err && ctx->error.empty() &&
            (ctx->acceptBody || ctx->statusCode == 0)) {
            ctx->error = hoverdict::describeNsUrlError(err);
        }
        ctx->done = true;
    }
    ctx->cv.notify_all();
}

@end

namespace hoverdict {
namespace {

class MacHttpSessionPool {
public:
    static MacHttpSessionPool& instance() {
        static MacHttpSessionPool* s = new MacHttpSessionPool();
        return *s;
    }

    struct Handle {
        NSURLSession* session = nil;
        HoverDictPoolDelegate* delegate = nil;
    };

    Handle acquire(bool isLocal) {
        std::lock_guard<std::mutex> lk(mu_);
        NSURLSession* __strong& sess = isLocal ? localSession_ : remoteSession_;
        HoverDictPoolDelegate* __strong& del = isLocal ? localDelegate_ : remoteDelegate_;
        if (!sess) {
            del = [[HoverDictPoolDelegate alloc] init];
            NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
            cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
            cfg.URLCache = nil;
            cfg.HTTPCookieStorage = nil;
            cfg.HTTPMaximumConnectionsPerHost = 6;
            cfg.timeoutIntervalForRequest = 60.0;
            cfg.timeoutIntervalForResource = 300.0;
            if (isLocal) {
                // Bypass system HTTP/SOCKS proxies for loopback connections (Ollama / llama-server / tests).
                cfg.connectionProxyDictionary = @{};
            }
            NSOperationQueue* q = [[NSOperationQueue alloc] init];
            q.name = isLocal ? @"com.hoverdict.http.local" : @"com.hoverdict.http.remote";
            // NSURLSession requires a serial delegateQueue (maxConcurrentOperationCount = 1) to guarantee
            // strictly ordered per-task response/chunk/completion delivery.
            q.maxConcurrentOperationCount = 1;
            sess = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:q];
        }
        return { sess, del };
    }

    static Handle createIsolated(bool isLocal) {
        HoverDictPoolDelegate* del = [[HoverDictPoolDelegate alloc] init];
        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        cfg.URLCache = nil;
        cfg.HTTPCookieStorage = nil;
        cfg.HTTPMaximumConnectionsPerHost = 2;
        cfg.timeoutIntervalForRequest = 60.0;
        cfg.timeoutIntervalForResource = 300.0;
        if (isLocal) {
            cfg.connectionProxyDictionary = @{};
        }
        NSOperationQueue* q = [[NSOperationQueue alloc] init];
        q.name = @"com.hoverdict.http.isolated";
        q.maxConcurrentOperationCount = 1;
        NSURLSession* sess = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:q];
        return { sess, del };
    }

    void reset() {
        shouldRewriteMacLocalhostToV4(0, /*invalidateOnly=*/true);
        NSURLSession* oldLocal = nil;
        NSURLSession* oldRemote = nil;
        {
            std::lock_guard<std::mutex> lk(mu_);
            oldLocal = localSession_;
            oldRemote = remoteSession_;
            localSession_ = nil;
            remoteSession_ = nil;
            localDelegate_ = nil;
            remoteDelegate_ = nil;
        }
        if (oldLocal) [oldLocal invalidateAndCancel];
        if (oldRemote) [oldRemote invalidateAndCancel];
    }

private:
    std::mutex mu_;
    NSURLSession* localSession_ = nil;
    NSURLSession* remoteSession_ = nil;
    HoverDictPoolDelegate* localDelegate_ = nil;
    HoverDictPoolDelegate* remoteDelegate_ = nil;
};

HttpResponse executeRequest(const std::string& method,
                            const std::string& rawUrl,
                            const std::string* jsonBody,
                            const std::string& bearerToken,
                            int timeoutMs,
                            HttpStreamChunkFn onChunk,
                            bool streamMode,
                            const std::atomic<bool>* cancelFlag,
                            const std::string& extraHeadersUtf8,
                            bool isolatedConnection = false) {
    HttpResponse resp;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        resp.error = "Cancelled";
        return resp;
    }

    @autoreleasepool {
        bool isLocal = false;
        int resolvedPort = 0;
        std::string url = normalizeMacRequestUrl(rawUrl, isLocal, &resolvedPort);
        const int defaultTimeout = streamMode ? 15000 : 5000;
        const int effTimeout = (timeoutMs > 0) ? std::max(15, timeoutMs) : defaultTimeout;
        NSMutableURLRequest* req = buildRequest(method, url, bearerToken, effTimeout, extraHeadersUtf8, jsonBody, streamMode);
        if (!req) {
            resp.error = "Invalid URL: " + rawUrl;
            return resp;
        }

        auto ctx = std::make_shared<StreamTaskContext>();
        ctx->isStreamMode = streamMode;
        ctx->hasChunkCallback = (onChunk != nullptr);
        ctx->cancelFlag = cancelFlag;
        ctx->lastActivityMs = platform::monotonicMs();

        auto handle = isolatedConnection
            ? MacHttpSessionPool::createIsolated(isLocal)
            : MacHttpSessionPool::instance().acquire(isLocal);
        NSURLSessionDataTask* task = [handle.session dataTaskWithRequest:req];
        [handle.delegate registerContext:ctx forTaskId:task.taskIdentifier];

        ScopedCancelWatch cancelWatch;
        if (cancelFlag) {
            cancelWatch.watch(cancelFlag, [ctx, task]() {
                {
                    std::lock_guard<std::mutex> lk(ctx->mu);
                    ctx->cancelSignalled = true;
                }
                ctx->cv.notify_all();
                [task cancel];
            });
        }

        [task resume];

        const uint64_t now0 = platform::monotonicMs();
        const uint64_t hdrDeadline = now0 + static_cast<uint64_t>(effTimeout);
        const uint64_t idleBudgetMs = static_cast<uint64_t>(std::max(effTimeout, 15000));
        const uint64_t hardDeadline = streamMode
            ? (now0 + static_cast<uint64_t>(std::max(effTimeout * 4, 90000)))
            : hdrDeadline;

        bool clientCancelled = false;
        bool transportFailed = false;
        {
            std::unique_lock<std::mutex> lk(ctx->mu);
            while (true) {
                if (ctx->cancelSignalled || (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                    ctx->error = "Cancelled";
                    clientCancelled = true;
                    break;
                }
                if (streamMode && onChunk && !ctx->pendingChunks.empty()) {
                    std::deque<std::string> batch;
                    batch.swap(ctx->pendingChunks);
                    lk.unlock();
                    bool keepGoing = true;
                    for (const std::string& chunk : batch) {
                        if (!onChunk(chunk.data(), chunk.size())) {
                            keepGoing = false;
                            break;
                        }
                    }
                    lk.lock();
                    if (!keepGoing) {
                        ctx->abortedByClient = true;
                        break;
                    }
                    continue;
                }
                if (ctx->done) break;
                const uint64_t now = platform::monotonicMs();
                const uint64_t activeDeadline = (!ctx->headersReceived || !streamMode)
                    ? hdrDeadline
                    : std::min(hardDeadline, ctx->lastActivityMs + idleBudgetMs);
                if (now >= activeDeadline) {
                    ctx->error = "timed out";
                    break;
                }
                const uint64_t remainingMs = activeDeadline - now;
                // ScopedCancelWatch wakes cv immediately on signalCancel(); 100ms ceiling (matching
                // Windows http_client_win.cpp) preserves compatibility with raw atomic .store(true) callers.
                const uint64_t waitMs = cancelFlag
                    ? std::min<uint64_t>(remainingMs, 100ULL)
                    : remainingMs;
                ctx->cv.wait_for(lk, std::chrono::milliseconds(waitMs));
            }
            const bool needAbortTask = !ctx->done || ctx->abortedByClient;
            ctx->detachedByCaller = true;
            ctx->cancelFlag = nullptr;
            ctx->pendingChunks.clear();
            if (ctx->transportFailure && !clientCancelled) {
                transportFailed = true;
            }
            resp.statusCode = ctx->statusCode;
            resp.body = std::move(ctx->body);
            resp.error = std::move(ctx->error);
            if (!resp.error.empty() && resp.statusCode == 0) {
                resp.body.clear();
            }
            lk.unlock();
            if (needAbortTask) [task cancel];
        }
        cancelWatch.reset();
        [handle.delegate unregisterTaskId:task.taskIdentifier];
        if (isolatedConnection) {
            [handle.session invalidateAndCancel];
        } else if (transportFailed) {
            if (isLocal && resolvedPort > 0) {
                shouldRewriteMacLocalhostToV4(resolvedPort, /*invalidateOnly=*/true);
            }
            // Only flush the shared host HTTP/2 session pool on genuine socket/transport errors
            // (never on single-request application receive timeouts, which cancel only that stream).
            [handle.session flushWithCompletionHandler:^{}];
        }
    }
    return resp;
}

} // namespace

HttpResponse httpPostJson(const std::string& url,
                          const std::string& jsonBody,
                          const std::string& bearerToken,
                          int timeoutMs,
                          const std::atomic<bool>* cancelFlag,
                          const std::string& extraHeadersUtf8,
                          bool isolatedConnection) {
    return executeRequest("POST", url, &jsonBody, bearerToken, timeoutMs, nullptr, false, cancelFlag,
                          extraHeadersUtf8, isolatedConnection);
}

HttpResponse httpPostJsonStream(const std::string& url,
                                const std::string& jsonBody,
                                const std::string& bearerToken,
                                int timeoutMs,
                                HttpStreamChunkFn onChunk,
                                const std::atomic<bool>* cancelFlag,
                                const std::string& extraHeadersUtf8,
                                bool isolatedConnection) {
    return executeRequest("POST", url, &jsonBody, bearerToken, timeoutMs, std::move(onChunk), true, cancelFlag,
                          extraHeadersUtf8, isolatedConnection);
}

HttpResponse httpGet(const std::string& url,
                     const std::string& bearerToken,
                     int timeoutMs,
                     const std::atomic<bool>* cancelFlag) {
    return executeRequest("GET", url, nullptr, bearerToken, timeoutMs, nullptr, false, cancelFlag, "");
}

void httpResetConnectionPool() {
    MacHttpSessionPool::instance().reset();
}

HttpDownloadResult httpDownloadFile(const std::string& url,
                                    const std::wstring& destPath,
                                    const std::string& bearerToken,
                                    HttpDownloadProgressFn onProgress,
                                    const std::atomic<bool>* cancelFlag,
                                    bool deletePartOnCancel) {
    HttpDownloadResult res;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    size_t slash = destPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) ensureDirRecursiveW(destPath.substr(0, slash));

    std::wstring partPath = destPath + L".part";
    uint64_t existing = getFileSize64W(partPath);
    auto ctx = std::make_shared<DownloadTaskContext>();
    ctx->partPath = partPath;
    ctx->file.open(fsPathFromWide(partPath),
                   existing > 0 ? (std::ios::binary | std::ios::in | std::ios::out | std::ios::ate)
                                : (std::ios::binary | std::ios::trunc));
    if (!ctx->file.is_open()) {
        res.error = "Cannot open download target file";
        return res;
    }
    ctx->downloaded = existing;
    ctx->existingOffset = existing;
    ctx->startMs = platform::monotonicMs();
    ctx->lastReportMs = ctx->startMs;
    ctx->onProgress = onProgress;
    ctx->cancelFlag = cancelFlag;

    @autoreleasepool {
        bool isLocal = false;
        std::string normUrl = normalizeMacRequestUrl(url, isLocal);
        NSMutableURLRequest* req = buildRequest("GET", normUrl, bearerToken, 60000, "", nullptr, false);
        if (!req) {
            ctx->file.close();
            res.error = "Invalid download URL";
            return res;
        }
        [req setValue:@"*/*" forHTTPHeaderField:@"Accept"];
        if (existing > 0) {
            std::string rng = "bytes=" + std::to_string(existing) + "-";
            [req setValue:[NSString stringWithUTF8String:rng.c_str()] forHTTPHeaderField:@"Range"];
        }

        HoverDictDownloadDelegate* del = [[HoverDictDownloadDelegate alloc] initWithContext:ctx];

        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = 60.0;
        cfg.timeoutIntervalForResource = 7.0 * 86400.0;
        if (isLocal) cfg.connectionProxyDictionary = @{};
        NSOperationQueue* dlQueue = [[NSOperationQueue alloc] init];
        dlQueue.name = @"com.hoverdict.http.download";
        dlQueue.maxConcurrentOperationCount = 1;
        NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:dlQueue];
        NSURLSessionDataTask* task = [session dataTaskWithRequest:req];
        ScopedCancelWatch dlCancelWatch;
        if (cancelFlag) {
            dlCancelWatch.watch(cancelFlag, [ctx, task]() {
                {
                    std::lock_guard<std::mutex> lk(ctx->mu);
                    ctx->cancelledByClient = true;
                }
                ctx->cv.notify_all();
                [task cancel];
            });
        }
        [task resume];

        {
            std::unique_lock<std::mutex> lk(ctx->mu);
            while (!ctx->done) {
                if (ctx->cancelledByClient || (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                    ctx->cancelledByClient = true;
                    ctx->onProgress = nullptr;
                    ctx->cancelFlag = nullptr;
                    res.cancelled = true;
                    res.error = "Cancelled";
                    lk.unlock();
                    [task cancel];
                    lk.lock();
                    break;
                }
                if (cancelFlag) {
                    ctx->cv.wait_for(lk, std::chrono::milliseconds(100));
                } else {
                    ctx->cv.wait(lk, [&]() { return ctx->done; });
                }
            }
            // Detach caller-owned pointers and close file under ctx->mu so any late
            // NSURLSession delegate callback cannot touch them after we return.
            ctx->cancelledByClient = true;
            ctx->onProgress = nullptr;
            ctx->cancelFlag = nullptr;
            if (ctx->file.is_open()) {
                ctx->file.flush();
                ctx->file.close();
            }
            res.bytesDownloaded = ctx->downloaded;
            res.totalBytes = ctx->total;
            res.statusCode = ctx->statusCode;
            if (!res.cancelled) res.error = ctx->error;
        }
        dlCancelWatch.reset();
        [session invalidateAndCancel];
    }

    if (res.cancelled || (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
        res.cancelled = true;
        if (deletePartOnCancel) removeFileIfExistsW(partPath);
        return res;
    }
    if (res.statusCode == 416 && existing > 0) {
        removeFileIfExistsW(partPath);
        return httpDownloadFile(url, destPath, bearerToken, std::move(onProgress), cancelFlag, deletePartOnCancel);
    }
    if ((res.statusCode == 200 || res.statusCode == 206) && res.error.empty()) {
        if (res.totalBytes > 0 && res.bytesDownloaded < res.totalBytes) {
            res.error = "Incomplete download (" + std::to_string(res.bytesDownloaded) + "/" +
                        std::to_string(res.totalBytes) + " bytes)";
            return res;
        }
        if (!atomicReplaceFileW(partPath, destPath)) {
            res.error = "Failed to move downloaded file into place";
            return res;
        }
        res.ok = true;
        if (onProgress) onProgress(res.bytesDownloaded, std::max(res.bytesDownloaded, res.totalBytes), 0.0);
        return res;
    }
    if (res.error.empty()) res.error = "HTTP " + std::to_string(res.statusCode);
    return res;
}

} // namespace hoverdict
