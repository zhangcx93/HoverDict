#include "platform/websocket.h"
#include "common/cancel_signal.h"
#include "common/utf8.h"
#include "common/version_info.h"
#include "platform/platform.h"

#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {
namespace platform {

namespace {

static const void* const kMacWsRxQueueKey = &kMacWsRxQueueKey;

bool isLoopbackHostUtf8(const std::string& host) {
    std::string low = toLowerAscii(trimAscii(host));
    return low == "localhost" || low == "127.0.0.1" || low == "::1" || low == "[::1]" || low == "0.0.0.0";
}

std::string nsStrUtf8(NSString* s, const char* fallback = "") {
    if (!s) return fallback ? std::string(fallback) : std::string{};
    const char* p = [s UTF8String];
    return p ? std::string(p) : (fallback ? std::string(fallback) : std::string{});
}

struct MacWsSendWait {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::string err;
};

struct MacWsShared : std::enable_shared_from_this<MacWsShared> {
    std::mutex mu;
    std::condition_variable openCv;
    bool openResolved = false;
    bool openOk = false;
    bool cancelSignalled = false;
    std::string openError;
    std::vector<std::shared_ptr<MacWsSendWait>> activeSendWaits;

    std::atomic<bool> open{ false };
    std::atomic<bool> closing{ false };

    // Dedicated per-connection serial callback queue: keeps strict FIFO message ordering while
    // keeping NSURLSession's delegateQueue completely free for sendMessage completions & reads.
    dispatch_queue_t rxQueue = nil;

    std::mutex cbMu;
    WebSocketCallbacks cbs;

    MacWsShared() {
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
        rxQueue = dispatch_queue_create("com.hoverdict.websocket.rx", attr);
        dispatch_queue_set_specific(rxQueue, kMacWsRxQueueKey, this, nullptr);
    }

    bool registerSendWait(const std::shared_ptr<MacWsSendWait>& sw) {
        std::lock_guard<std::mutex> lk(mu);
        if (closing.load(std::memory_order_acquire) || !open.load(std::memory_order_acquire)) {
            return false;
        }
        activeSendWaits.push_back(sw);
        return true;
    }

    void unregisterSendWait(const std::shared_ptr<MacWsSendWait>& sw) {
        std::lock_guard<std::mutex> lk(mu);
        activeSendWaits.erase(
            std::remove(activeSendWaits.begin(), activeSendWaits.end(), sw),
            activeSendWaits.end());
    }

    void wakeSendWaiters() {
        std::vector<std::shared_ptr<MacWsSendWait>> waits;
        {
            std::lock_guard<std::mutex> lk(mu);
            waits = activeSendWaits;
        }
        for (const auto& sw : waits) {
            if (!sw) continue;
            {
                std::lock_guard<std::mutex> slk(sw->mu);
            }
            sw->cv.notify_all();
        }
    }

    void clearCallbacks() {
        std::lock_guard<std::mutex> lk(cbMu);
        cbs = {};
    }

    void drainRxQueueIfNotCurrent() {
        if (!rxQueue) return;
        if (dispatch_get_specific(kMacWsRxQueueKey) == this) return;
        dispatch_sync(rxQueue, ^{});
    }

    void enqueueText(std::string msg) {
        if (closing.load(std::memory_order_acquire) || !rxQueue) return;
        auto self = shared_from_this();
        auto payload = std::make_shared<std::string>(std::move(msg));
        dispatch_async(rxQueue, ^{
            if (self->closing.load(std::memory_order_acquire)) return;
            std::function<void(const std::string&)> fn;
            {
                std::lock_guard<std::mutex> lk(self->cbMu);
                fn = self->cbs.onTextMessage;
            }
            if (fn && !self->closing.load(std::memory_order_acquire)) fn(*payload);
        });
    }

    void enqueueBinary(std::vector<uint8_t> data) {
        if (closing.load(std::memory_order_acquire) || !rxQueue) return;
        auto self = shared_from_this();
        auto payload = std::make_shared<std::vector<uint8_t>>(std::move(data));
        dispatch_async(rxQueue, ^{
            if (self->closing.load(std::memory_order_acquire)) return;
            std::function<void(const uint8_t*, size_t)> fn;
            {
                std::lock_guard<std::mutex> lk(self->cbMu);
                fn = self->cbs.onBinaryMessage;
            }
            if (fn && !self->closing.load(std::memory_order_acquire)) {
                fn(payload->data(), payload->size());
            }
        });
    }

    void enqueueClosed(uint16_t code, std::string reason) {
        if (closing.load(std::memory_order_acquire) || !rxQueue) return;
        auto self = shared_from_this();
        auto reasonBox = std::make_shared<std::string>(std::move(reason));
        dispatch_async(rxQueue, ^{
            if (self->closing.load(std::memory_order_acquire)) return;
            std::function<void(uint16_t, const std::string&)> fn;
            {
                std::lock_guard<std::mutex> lk(self->cbMu);
                fn = self->cbs.onClosed;
            }
            if (fn && !self->closing.load(std::memory_order_acquire)) fn(code, *reasonBox);
        });
    }

    void enqueueError(std::string err) {
        if (closing.load(std::memory_order_acquire) || !rxQueue) return;
        auto self = shared_from_this();
        auto errBox = std::make_shared<std::string>(std::move(err));
        dispatch_async(rxQueue, ^{
            if (self->closing.load(std::memory_order_acquire)) return;
            std::function<void(const std::string&)> fn;
            {
                std::lock_guard<std::mutex> lk(self->cbMu);
                fn = self->cbs.onError;
            }
            if (fn && !self->closing.load(std::memory_order_acquire)) fn(*errBox);
        });
    }
};

} // namespace
} // namespace platform
} // namespace hoverdict

@interface HoverDictWsPoolDelegate : NSObject <NSURLSessionWebSocketDelegate> {
    std::mutex _mapMu;
    std::unordered_map<NSUInteger, std::shared_ptr<hoverdict::platform::MacWsShared>> _tasks;
}
- (void)registerShared:(std::shared_ptr<hoverdict::platform::MacWsShared>)shared forTaskId:(NSUInteger)taskId;
- (void)unregisterTaskId:(NSUInteger)taskId;
- (std::shared_ptr<hoverdict::platform::MacWsShared>)sharedForTaskId:(NSUInteger)taskId;
@end

@implementation HoverDictWsPoolDelegate

- (void)registerShared:(std::shared_ptr<hoverdict::platform::MacWsShared>)shared forTaskId:(NSUInteger)taskId {
    std::lock_guard<std::mutex> lk(_mapMu);
    _tasks[taskId] = std::move(shared);
}

- (void)unregisterTaskId:(NSUInteger)taskId {
    std::lock_guard<std::mutex> lk(_mapMu);
    _tasks.erase(taskId);
}

- (std::shared_ptr<hoverdict::platform::MacWsShared>)sharedForTaskId:(NSUInteger)taskId {
    std::lock_guard<std::mutex> lk(_mapMu);
    auto it = _tasks.find(taskId);
    return (it != _tasks.end()) ? it->second : nullptr;
}

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
didOpenWithProtocol:(NSString*)protocol {
    (void)session;
    (void)protocol;
    auto shared = [self sharedForTaskId:webSocketTask.taskIdentifier];
    if (!shared) return;
    {
        std::lock_guard<std::mutex> lk(shared->mu);
        shared->openOk = true;
        shared->openResolved = true;
        shared->open.store(true, std::memory_order_release);
    }
    shared->openCv.notify_all();
}

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
  didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
            reason:(NSData*)reason {
    (void)session;
    auto shared = [self sharedForTaskId:webSocketTask.taskIdentifier];
    if (!shared) return;
    std::string reasonStr;
    if (reason && reason.length > 0) {
        reasonStr.assign(static_cast<const char*>(reason.bytes), reason.length);
    }
    shared->open.store(false, std::memory_order_release);
    shared->wakeSendWaiters();
    {
        std::lock_guard<std::mutex> lk(shared->mu);
        if (!shared->openResolved) {
            shared->openOk = false;
            shared->openError = reasonStr.empty()
                ? ("WebSocket closed (" + std::to_string(static_cast<int>(closeCode)) + ")")
                : reasonStr;
            shared->openResolved = true;
            shared->openCv.notify_all();
            return;
        }
    }
    shared->enqueueClosed(static_cast<uint16_t>(closeCode), std::move(reasonStr));
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    (void)session;
    auto shared = [self sharedForTaskId:task.taskIdentifier];
    [self unregisterTaskId:task.taskIdentifier];
    if (!shared) return;
    shared->open.store(false, std::memory_order_release);
    shared->wakeSendWaiters();
    std::string errMsg = (error && error.localizedDescription)
        ? hoverdict::platform::nsStrUtf8(error.localizedDescription, "WebSocket disconnected")
        : "WebSocket disconnected";
    int httpStatus = 0;
    if (task && task.response && [task.response isKindOfClass:[NSHTTPURLResponse class]]) {
        httpStatus = static_cast<int>([(NSHTTPURLResponse*)task.response statusCode]);
    }
    if (httpStatus > 0 && httpStatus != 101) {
        errMsg = "WebSocket upgrade rejected (HTTP " + std::to_string(httpStatus) + ")" +
                 (errMsg.empty() ? std::string{} : (": " + errMsg));
    }
    {
        std::lock_guard<std::mutex> lk(shared->mu);
        if (!shared->openResolved) {
            shared->openOk = false;
            shared->openError = errMsg;
            shared->openResolved = true;
            shared->openCv.notify_all();
            return;
        }
    }
    if (error && !shared->closing.load(std::memory_order_acquire)) {
        shared->enqueueError(std::move(errMsg));
    }
}

@end

namespace hoverdict {
namespace platform {

namespace {

// Pooled NSURLSession per locality (local vs remote) preserves TLS 1.3 session tickets across
// planned Live Caption ~140s rollovers and avoids per-connect NSURLSession/NSOperationQueue churn.
class MacWsSessionPool {
public:
    static MacWsSessionPool& instance() {
        static MacWsSessionPool* s = new MacWsSessionPool();
        return *s;
    }

    struct Handle {
        NSURLSession* session = nil;
        HoverDictWsPoolDelegate* delegate = nil;
    };

    Handle acquire(bool isLocal) {
        std::lock_guard<std::mutex> lk(mu_);
        NSURLSession* __strong& sess = isLocal ? localSession_ : remoteSession_;
        HoverDictWsPoolDelegate* __strong& del = isLocal ? localDelegate_ : remoteDelegate_;
        if (!sess) {
            del = [[HoverDictWsPoolDelegate alloc] init];
            NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
            cfg.URLCache = nil;
            cfg.HTTPCookieStorage = nil;
            if (isLocal) cfg.connectionProxyDictionary = @{};
            NSOperationQueue* q = [[NSOperationQueue alloc] init];
            q.name = isLocal ? @"com.hoverdict.websocket.local" : @"com.hoverdict.websocket.remote";
            q.maxConcurrentOperationCount = 1;
            sess = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:q];
        }
        return { sess, del };
    }

private:
    std::mutex mu_;
    NSURLSession* localSession_ = nil;
    NSURLSession* remoteSession_ = nil;
    HoverDictWsPoolDelegate* localDelegate_ = nil;
    HoverDictWsPoolDelegate* remoteDelegate_ = nil;
};

void armMacWsReceive(NSURLSessionWebSocketTask* activeTask, std::shared_ptr<MacWsShared> st) {
    if (!activeTask || !st || st->closing.load(std::memory_order_acquire)) return;
    __weak NSURLSessionWebSocketTask* weakTask = activeTask;
    [activeTask receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message, NSError* error) {
        if (!st || st->closing.load(std::memory_order_acquire)) return;
        if (error) {
            st->open.store(false, std::memory_order_release);
            st->wakeSendWaiters();
            st->enqueueError(nsStrUtf8(error.localizedDescription, "WebSocket receive failed"));
            return;
        }
        if (message) {
            if (message.type == NSURLSessionWebSocketMessageTypeString && message.string) {
                NSData* utf8Data = [message.string dataUsingEncoding:NSUTF8StringEncoding];
                if (utf8Data) {
                    std::string payload;
                    if (utf8Data.bytes && utf8Data.length > 0) {
                        payload.assign(static_cast<const char*>(utf8Data.bytes), utf8Data.length);
                    }
                    st->enqueueText(std::move(payload));
                }
            } else if (message.type == NSURLSessionWebSocketMessageTypeData && message.data) {
                if (message.data.bytes && message.data.length > 0) {
                    const uint8_t* ptr = static_cast<const uint8_t*>(message.data.bytes);
                    st->enqueueBinary(std::vector<uint8_t>(ptr, ptr + message.data.length));
                }
            }
        }
        NSURLSessionWebSocketTask* strongTask = weakTask;
        if (strongTask && !st->closing.load(std::memory_order_acquire) && st->open.load(std::memory_order_acquire)) {
            armMacWsReceive(strongTask, st);
        }
    }];
}

} // namespace

struct WebSocketClient::Impl {
    std::mutex stateMu;
    std::mutex sendMu;
    std::shared_ptr<MacWsShared> shared;
    NSURLSessionWebSocketTask* task = nil;
    HoverDictWsPoolDelegate* delegate = nil;

    ~Impl() { close(); }

    bool connect(const WebSocketConnectOptions& opts,
                 WebSocketCallbacks cbs,
                 const std::atomic<bool>* cancelFlag,
                 std::string& outError) {
        close();
        outError.clear();
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            outError = "Cancelled";
            return false;
        }

        @autoreleasepool {
            NSString* nsUrl = [NSString stringWithUTF8String:opts.url.c_str()];
            NSURL* u = nsUrl ? [NSURL URLWithString:nsUrl] : nil;
            if (!u || !u.host) {
                outError = "Invalid WebSocket URL";
                return false;
            }

            const std::string hostStr = nsStrUtf8(u.host);
            const bool isLocal = isLoopbackHostUtf8(hostStr);
            const int timeoutMs = std::clamp(opts.connectTimeoutMs, 1500, 30000);

            NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:u];
            req.timeoutInterval = static_cast<double>(timeoutMs) / 1000.0;
            [req setValue:@"HoverDict/" HOVERDICT_VERSION_STR forHTTPHeaderField:@"User-Agent"];
            for (const auto& h : opts.headers) {
                const size_t colon = h.find(':');
                if (colon == std::string::npos || colon == 0) continue;
                const std::string k = trimAscii(h.substr(0, colon));
                const std::string v = trimAscii(h.substr(colon + 1));
                if (k.empty()) continue;
                NSString* nsK = [NSString stringWithUTF8String:k.c_str()];
                NSString* nsV = [NSString stringWithUTF8String:v.c_str()];
                if (nsK && nsV) [req setValue:nsV forHTTPHeaderField:nsK];
            }

            auto st = std::make_shared<MacWsShared>();
            st->cbs = std::move(cbs);

            auto handle = MacWsSessionPool::instance().acquire(isLocal);
            NSURLSessionWebSocketTask* wsTask = [handle.session webSocketTaskWithRequest:req];
            wsTask.maximumMessageSize = 4 * 1024 * 1024;
            [handle.delegate registerShared:st forTaskId:wsTask.taskIdentifier];

            {
                std::lock_guard<std::mutex> lk(stateMu);
                shared = st;
                task = wsTask;
                delegate = handle.delegate;
            }

            ScopedCancelWatch hsCancelWatch;
            if (cancelFlag) {
                hsCancelWatch.watch(cancelFlag, [st, wsTask]() {
                    {
                        std::lock_guard<std::mutex> lk(st->mu);
                        st->cancelSignalled = true;
                    }
                    st->openCv.notify_all();
                    [wsTask cancel];
                });
            }

            [wsTask resume];

            const uint64_t deadline = monotonicMs() + static_cast<uint64_t>(timeoutMs);
            bool ok = false;
            {
                std::unique_lock<std::mutex> lk(st->mu);
                while (!st->openResolved) {
                    if (st->cancelSignalled || (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                        outError = "Cancelled";
                        break;
                    }
                    const uint64_t now = monotonicMs();
                    if (now >= deadline) {
                        outError = "WebSocket handshake timed out";
                        break;
                    }
                    const uint64_t remMs = deadline - now;
                    const uint64_t waitMs = cancelFlag ? std::min<uint64_t>(remMs, 100ULL) : remMs;
                    st->openCv.wait_for(lk, std::chrono::milliseconds(waitMs));
                }
                if (st->openResolved) {
                    ok = st->openOk;
                    if (!ok) outError = st->openError;
                }
            }
            hsCancelWatch.reset();

            if (!ok) {
                close();
                return false;
            }

            armMacWsReceive(wsTask, st);
            return true;
        }
    }

    bool sendMessage(NSURLSessionWebSocketMessage* msg, std::string& outError) {
        outError.clear();
        std::lock_guard<std::mutex> slk(sendMu);
        std::shared_ptr<MacWsShared> st;
        NSURLSessionWebSocketTask* activeTask = nil;
        {
            std::lock_guard<std::mutex> lk(stateMu);
            st = shared;
            activeTask = task;
        }
        if (!st || !activeTask || !st->open.load(std::memory_order_acquire) ||
            st->closing.load(std::memory_order_acquire)) {
            outError = "WebSocket closed";
            return false;
        }

        auto sw = std::make_shared<MacWsSendWait>();
        if (!st->registerSendWait(sw)) {
            outError = "WebSocket closed";
            return false;
        }
        struct UnregGuard {
            std::shared_ptr<MacWsShared> st;
            std::shared_ptr<MacWsSendWait> sw;
            ~UnregGuard() { st->unregisterSendWait(sw); }
        } unreg{ st, sw };

        [activeTask sendMessage:msg completionHandler:^(NSError* error) {
            {
                std::lock_guard<std::mutex> lk(sw->mu);
                if (error) {
                    sw->err = nsStrUtf8(error.localizedDescription, "WebSocket send failed");
                }
                sw->done = true;
            }
            sw->cv.notify_all();
        }];

        const uint64_t deadline = monotonicMs() + 10000ULL;
        std::unique_lock<std::mutex> lk(sw->mu);
        while (!sw->done) {
            if (st->closing.load(std::memory_order_acquire) ||
                !st->open.load(std::memory_order_acquire)) {
                outError = "WebSocket closed";
                return false;
            }
            const uint64_t now = monotonicMs();
            if (now >= deadline) {
                outError = "WebSocket send timed out";
                return false;
            }
            sw->cv.wait_for(lk, std::chrono::milliseconds(deadline - now));
        }
        if (!sw->err.empty()) {
            outError = sw->err;
            return false;
        }
        return true;
    }

    void close() {
        std::shared_ptr<MacWsShared> st;
        NSURLSessionWebSocketTask* oldTask = nil;
        HoverDictWsPoolDelegate* oldDelegate = nil;
        {
            std::lock_guard<std::mutex> lk(stateMu);
            st = std::move(shared);
            oldTask = task;
            oldDelegate = delegate;
            task = nil;
            delegate = nil;
        }
        if (oldDelegate && oldTask) {
            [oldDelegate unregisterTaskId:oldTask.taskIdentifier];
        }
        if (st) {
            st->closing.store(true, std::memory_order_release);
            st->open.store(false, std::memory_order_release);
            st->openCv.notify_all();
            st->wakeSendWaiters();
            st->clearCallbacks();
        }
        if (oldTask) {
            [oldTask cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
        }
        if (st) {
            st->drainRxQueueIfNotCurrent();
        }
    }

    bool isOpen() {
        std::shared_ptr<MacWsShared> st;
        {
            std::lock_guard<std::mutex> lk(stateMu);
            st = shared;
        }
        return st && st->open.load(std::memory_order_acquire);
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
    @autoreleasepool {
        NSString* s = [[NSString alloc] initWithBytes:utf8.data()
                                               length:utf8.size()
                                             encoding:NSUTF8StringEncoding];
        if (!s) {
            outError = "Invalid UTF-8 WebSocket text";
            return false;
        }
        return impl_->sendMessage([[NSURLSessionWebSocketMessage alloc] initWithString:s], outError);
    }
}

bool WebSocketClient::sendBinary(const uint8_t* data, size_t len, std::string& outError) {
    @autoreleasepool {
        NSData* d = [NSData dataWithBytes:data length:len];
        return impl_->sendMessage([[NSURLSessionWebSocketMessage alloc] initWithData:d], outError);
    }
}

void WebSocketClient::close() {
    if (impl_) impl_->close();
}

bool WebSocketClient::isOpen() const {
    return impl_ && impl_->isOpen();
}

} // namespace platform
} // namespace hoverdict
