#include "ai/http_client.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "platform/platform.h"

#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

@interface HoverDictStreamDelegate : NSObject <NSURLSessionDataDelegate>
@property (nonatomic, assign) hoverdict::HttpStreamChunkFn* onChunk;
@property (nonatomic, assign) const std::atomic<bool>* cancelFlag;
@property (nonatomic, assign) std::mutex* mu;
@property (nonatomic, assign) std::condition_variable* cv;
@property (nonatomic, assign) bool* done;
@property (nonatomic, assign) int* statusCode;
@property (nonatomic, assign) std::string* body;
@property (nonatomic, assign) std::string* error;
@property (nonatomic, assign) bool* abortedByClient;
@property (nonatomic, assign) bool isStreamMode;
@end

@implementation HoverDictStreamDelegate

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
        NSHTTPURLResponse* http = (NSHTTPURLResponse*)response;
        std::lock_guard<std::mutex> lk(*self.mu);
        *self.statusCode = static_cast<int>(http.statusCode);
    }
    if (self.cancelFlag && self.cancelFlag->load(std::memory_order_acquire)) {
        [dataTask cancel];
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data {
    (void)session;
    if (self.cancelFlag && self.cancelFlag->load(std::memory_order_acquire)) {
        [dataTask cancel];
        return;
    }
    int sc = 0;
    {
        std::lock_guard<std::mutex> lk(*self.mu);
        sc = *self.statusCode;
    }
    const char* bytes = static_cast<const char*>(data.bytes);
    size_t len = static_cast<size_t>(data.length);
    if (self.isStreamMode && sc >= 200 && sc < 300 && self.onChunk && *self.onChunk) {
        if (!(*self.onChunk)(bytes, len)) {
            {
                std::lock_guard<std::mutex> lk(*self.mu);
                *self.abortedByClient = true;
            }
            [dataTask cancel];
        }
    } else {
        std::lock_guard<std::mutex> lk(*self.mu);
        if (self.body->size() + len <= 32 * 1024 * 1024) {
            self.body->append(bytes, len);
        }
    }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)err {
    (void)session; (void)task;
    {
        std::lock_guard<std::mutex> lk(*self.mu);
        if (err && !(*self.abortedByClient)) {
            if (err.code == NSURLErrorCancelled) {
                *self.error = "Cancelled";
            } else if (err.localizedDescription) {
                *self.error = std::string([err.localizedDescription UTF8String]);
            } else {
                *self.error = "HTTP request failed";
            }
        }
        *self.done = true;
    }
    self.cv->notify_all();
}

@end

@interface HoverDictDownloadDelegate : NSObject <NSURLSessionDataDelegate>
@property (nonatomic, assign) std::ofstream* file;
@property (nonatomic, assign) uint64_t* downloaded;
@property (nonatomic, assign) uint64_t* total;
@property (nonatomic, assign) uint64_t existingOffset;
@property (nonatomic, assign) uint64_t startMs;
@property (nonatomic, assign) uint64_t lastReportMs;
@property (nonatomic, assign) hoverdict::HttpDownloadProgressFn* onProgress;
@property (nonatomic, assign) const std::atomic<bool>* cancelFlag;
@property (nonatomic, assign) std::mutex* mu;
@property (nonatomic, assign) std::condition_variable* cv;
@property (nonatomic, assign) bool* done;
@property (nonatomic, assign) int* statusCode;
@property (nonatomic, assign) std::string* error;
@end

@implementation HoverDictDownloadDelegate

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
        NSHTTPURLResponse* http = (NSHTTPURLResponse*)response;
        int sc = static_cast<int>(http.statusCode);
        std::lock_guard<std::mutex> lk(*self.mu);
        *self.statusCode = sc;
        int64_t expected = http.expectedContentLength;
        if (sc == 206 && expected > 0) {
            *self.total = self.existingOffset + static_cast<uint64_t>(expected);
        } else if (sc == 200) {
            if (self.existingOffset > 0 && self.file) {
                self.file->seekp(0, std::ios::beg);
                *self.downloaded = 0;
            }
            *self.total = (expected > 0) ? static_cast<uint64_t>(expected) : 0;
        }
    }
    if (self.cancelFlag && self.cancelFlag->load(std::memory_order_acquire)) {
        [dataTask cancel];
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data {
    (void)session;
    if (self.cancelFlag && self.cancelFlag->load(std::memory_order_acquire)) {
        [dataTask cancel];
        return;
    }
    if (!self.file || !self.file->good()) {
        [dataTask cancel];
        return;
    }
    self.file->write(static_cast<const char*>(data.bytes), static_cast<std::streamsize>(data.length));
    *self.downloaded += static_cast<uint64_t>(data.length);

    uint64_t now = hoverdict::platform::monotonicMs();
    if (self.onProgress && *self.onProgress && (now - self.lastReportMs >= 80)) {
        self.lastReportMs = now;
        double secs = std::max(0.05, static_cast<double>(now - self.startMs) / 1000.0);
        double bps = static_cast<double>(*self.downloaded - self.existingOffset) / secs;
        (*self.onProgress)(*self.downloaded, *self.total, bps);
    }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)err {
    (void)session; (void)task;
    {
        std::lock_guard<std::mutex> lk(*self.mu);
        if (err) {
            *self.error = (err.code == NSURLErrorCancelled)
                ? "Cancelled"
                : (err.localizedDescription ? std::string([err.localizedDescription UTF8String]) : "Download failed");
        }
        *self.done = true;
    }
    self.cv->notify_all();
}

@end

namespace hoverdict {

namespace {

NSMutableURLRequest* buildRequest(const std::string& method,
                                  const std::string& url,
                                  const std::string& bearerToken,
                                  int timeoutMs,
                                  const std::string& extraHeadersUtf8,
                                  const std::string* jsonBody) {
    NSString* nsUrl = [NSString stringWithUTF8String:url.c_str()];
    NSURL* u = nsUrl ? [NSURL URLWithString:nsUrl] : nil;
    if (!u) return nil;

    NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:u];
    req.HTTPMethod = [NSString stringWithUTF8String:method.c_str()];
    req.timeoutInterval = std::max(0.5, static_cast<double>(timeoutMs) / 1000.0);
    req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;

    if (jsonBody) {
        [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
        req.HTTPBody = [NSData dataWithBytes:jsonBody->data() length:jsonBody->size()];
    }
    if (!bearerToken.empty()) {
        std::string auth = "Bearer " + bearerToken;
        [req setValue:[NSString stringWithUTF8String:auth.c_str()] forHTTPHeaderField:@"Authorization"];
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
                [req setValue:[NSString stringWithUTF8String:v.c_str()]
           forHTTPHeaderField:[NSString stringWithUTF8String:k.c_str()]];
            }
        }
    }
    return req;
}

HttpResponse executeRequest(const std::string& method,
                            const std::string& url,
                            const std::string* jsonBody,
                            const std::string& bearerToken,
                            int timeoutMs,
                            HttpStreamChunkFn onChunk,
                            bool streamMode,
                            const std::atomic<bool>* cancelFlag,
                            const std::string& extraHeadersUtf8) {
    HttpResponse resp;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        resp.error = "Cancelled";
        return resp;
    }

    @autoreleasepool {
        NSMutableURLRequest* req = buildRequest(method, url, bearerToken, timeoutMs, extraHeadersUtf8, jsonBody);
        if (!req) {
            resp.error = "Invalid URL";
            return resp;
        }

        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        bool aborted = false;

        HoverDictStreamDelegate* del = [[HoverDictStreamDelegate alloc] init];
        del.onChunk = streamMode ? &onChunk : nullptr;
        del.cancelFlag = cancelFlag;
        del.mu = &mu;
        del.cv = &cv;
        del.done = &done;
        del.statusCode = &resp.statusCode;
        del.body = &resp.body;
        del.error = &resp.error;
        del.abortedByClient = &aborted;
        del.isStreamMode = streamMode;

        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = req.timeoutInterval;
        cfg.timeoutIntervalForResource = std::max(req.timeoutInterval * 2.0, 15.0);
        NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:nil];
        NSURLSessionDataTask* task = [session dataTaskWithRequest:req];
        [task resume];

        const uint64_t deadline = platform::monotonicMs() + static_cast<uint64_t>(std::max(500, timeoutMs));
        {
            std::unique_lock<std::mutex> lk(mu);
            while (!done) {
                if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
                    [task cancel];
                    resp.error = "Cancelled";
                    break;
                }
                if (platform::monotonicMs() >= deadline) {
                    [task cancel];
                    resp.error = "Timed out";
                    break;
                }
                cv.wait_for(lk, std::chrono::milliseconds(15));
            }
        }
        [session invalidateAndCancel];
    }
    return resp;
}

} // namespace

HttpResponse httpPostJson(const std::string& url,
                          const std::string& jsonBody,
                          const std::string& bearerToken,
                          int timeoutMs,
                          const std::atomic<bool>* cancelFlag,
                          const std::string& extraHeadersUtf8) {
    return executeRequest("POST", url, &jsonBody, bearerToken, timeoutMs, nullptr, false, cancelFlag, extraHeadersUtf8);
}

HttpResponse httpPostJsonStream(const std::string& url,
                                const std::string& jsonBody,
                                const std::string& bearerToken,
                                int timeoutMs,
                                HttpStreamChunkFn onChunk,
                                const std::atomic<bool>* cancelFlag,
                                const std::string& extraHeadersUtf8) {
    return executeRequest("POST", url, &jsonBody, bearerToken, timeoutMs, std::move(onChunk), true, cancelFlag, extraHeadersUtf8);
}

HttpResponse httpGet(const std::string& url,
                     const std::string& bearerToken,
                     int timeoutMs,
                     const std::atomic<bool>* cancelFlag) {
    return executeRequest("GET", url, nullptr, bearerToken, timeoutMs, nullptr, false, cancelFlag, "");
}

void httpResetConnectionPool() {
    // Ephemeral NSURLSessions clean up per call; persistent pool tuning can be added on macOS if needed.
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

    std::wstring partPath = destPath + L".part";
    uint64_t existing = getFileSize64W(partPath);
    std::ofstream ofs(fsPathFromWide(partPath),
                      existing > 0 ? (std::ios::binary | std::ios::in | std::ios::out | std::ios::ate)
                                   : (std::ios::binary | std::ios::trunc));
    if (!ofs.is_open()) {
        res.error = "Cannot open download target file";
        return res;
    }

    @autoreleasepool {
        NSMutableURLRequest* req = buildRequest("GET", url, bearerToken, 60000, "", nullptr);
        if (!req) {
            res.error = "Invalid download URL";
            return res;
        }
        if (existing > 0) {
            std::string rng = "bytes=" + std::to_string(existing) + "-";
            [req setValue:[NSString stringWithUTF8String:rng.c_str()] forHTTPHeaderField:@"Range"];
        }

        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        uint64_t downloaded = existing;
        uint64_t total = 0;

        HoverDictDownloadDelegate* del = [[HoverDictDownloadDelegate alloc] init];
        del.file = &ofs;
        del.downloaded = &downloaded;
        del.total = &total;
        del.existingOffset = existing;
        del.startMs = platform::monotonicMs();
        del.lastReportMs = del.startMs;
        del.onProgress = onProgress ? &onProgress : nullptr;
        del.cancelFlag = cancelFlag;
        del.mu = &mu;
        del.cv = &cv;
        del.done = &done;
        del.statusCode = &res.statusCode;
        del.error = &res.error;

        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = 60.0;
        cfg.timeoutIntervalForResource = 3600.0;
        NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:nil];
        NSURLSessionDataTask* task = [session dataTaskWithRequest:req];
        [task resume];

        {
            std::unique_lock<std::mutex> lk(mu);
            while (!done) {
                if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
                    [task cancel];
                    res.cancelled = true;
                    res.error = "Cancelled";
                    break;
                }
                cv.wait_for(lk, std::chrono::milliseconds(30));
            }
        }
        [session invalidateAndCancel];
        res.bytesDownloaded = downloaded;
        res.totalBytes = total;
    }

    ofs.flush();
    ofs.close();

    if (res.cancelled || (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
        res.cancelled = true;
        if (deletePartOnCancel) removeFileIfExistsW(partPath);
        return res;
    }
    if (res.statusCode >= 200 && res.statusCode < 300 && res.error.empty()) {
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
