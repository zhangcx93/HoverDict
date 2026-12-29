#include "platform/websocket.h"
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
#include <vector>

namespace hoverdict {
namespace platform {

namespace {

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

struct MacWsShared {
    std::mutex mu;
    std::condition_variable openCv;
    bool openResolved = false;
    bool openOk = false;
    std::string openError;
    std::vector<std::shared_ptr<MacWsSendWait>> activeSendWaits;

    std::atomic<bool> open{ false };
    std::atomic<bool> closing{ false };

    std::mutex cbMu;
    WebSocketCallbacks cbs;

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

    void notifyText(const std::string& msg) {
        std::function<void(const std::string&)> fn;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            fn = cbs.onTextMessage;
        }
        if (fn && !closing.load(std::memory_order_acquire)) fn(msg);
    }

    void notifyBinary(const uint8_t* data, size_t len) {
        std::function<void(const uint8_t*, size_t)> fn;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            fn = cbs.onBinaryMessage;
        }
        if (fn && !closing.load(std::memory_order_acquire)) fn(data, len);
    }

    void notifyClosed(uint16_t code, const std::string& reason) {
        std::function<void(uint16_t, const std::string&)> fn;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            fn = cbs.onClosed;
        }
        if (fn && !closing.load(std::memory_order_acquire)) fn(code, reason);
    }

    void notifyError(const std::string& err) {
        std::function<void(const std::string&)> fn;
        {
            std::lock_guard<std::mutex> lk(cbMu);
            fn = cbs.onError;
        }
        if (fn && !closing.load(std::memory_order_acquire)) fn(err);
    }
};

} // namespace
} // namespace platform
} // namespace hoverdict

@interface HoverDictWsDelegate : NSObject <NSURLSessionWebSocketDelegate> {
    std::shared_ptr<hoverdict::platform::MacWsShared> _shared;
}
- (instancetype)initWithShared:(std::shared_ptr<hoverdict::platform::MacWsShared>)shared;
@end

@implementation HoverDictWsDelegate

- (instancetype)initWithShared:(std::shared_ptr<hoverdict::platform::MacWsShared>)shared {
    self = [super init];
    if (self) {
        _shared = std::move(shared);
    }
    return self;
}

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
didOpenWithProtocol:(NSString*)protocol {
    (void)session;
    (void)webSocketTask;
    (void)protocol;
    if (!_shared) return;
    {
        std::lock_guard<std::mutex> lk(_shared->mu);
        _shared->openOk = true;
        _shared->openResolved = true;
        _shared->open.store(true, std::memory_order_release);
    }
    _shared->openCv.notify_all();
}

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
  didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
            reason:(NSData*)reason {
    (void)session;
    (void)webSocketTask;
    if (!_shared) return;
    std::string reasonStr;
    if (reason && reason.length > 0) {
        reasonStr.assign(static_cast<const char*>(reason.bytes), reason.length);
    }
    _shared->open.store(false, std::memory_order_release);
    _shared->wakeSendWaiters();
    {
        std::lock_guard<std::mutex> lk(_shared->mu);
        if (!_shared->openResolved) {
            _shared->openOk = false;
            _shared->openError = reasonStr.empty()
                ? ("WebSocket closed (" + std::to_string(static_cast<int>(closeCode)) + ")")
                : reasonStr;
            _shared->openResolved = true;
            _shared->openCv.notify_all();
            return;
        }
    }
    _shared->notifyClosed(static_cast<uint16_t>(closeCode), reasonStr);
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    (void)session;
    if (!_shared) return;
    _shared->open.store(false, std::memory_order_release);
    _shared->wakeSendWaiters();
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
        std::lock_guard<std::mutex> lk(_shared->mu);
        if (!_shared->openResolved) {
            _shared->openOk = false;
            _shared->openError = errMsg;
            _shared->openResolved = true;
            _shared->openCv.notify_all();
            return;
        }
    }
    if (error && !_shared->closing.load(std::memory_order_acquire)) {
        _shared->notifyError(errMsg);
    }
}

@end

namespace hoverdict {
namespace platform {

namespace {

void armMacWsReceive(NSURLSessionWebSocketTask* activeTask, std::shared_ptr<MacWsShared> st) {
    if (!activeTask || !st || st->closing.load(std::memory_order_acquire)) return;
    __weak NSURLSessionWebSocketTask* weakTask = activeTask;
    [activeTask receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message, NSError* error) {
        if (!st || st->closing.load(std::memory_order_acquire)) return;
        if (error) {
            st->open.store(false, std::memory_order_release);
            st->notifyError(nsStrUtf8(error.localizedDescription, "WebSocket receive failed"));
            return;
        }
        if (message) {
            if (message.type == NSURLSessionWebSocketMessageTypeString && message.string) {
                NSData* utf8Data = [message.string dataUsingEncoding:NSUTF8StringEncoding];
                if (utf8Data) {
                    if (utf8Data.bytes && utf8Data.length > 0) {
                        st->notifyText(std::string(static_cast<const char*>(utf8Data.bytes), utf8Data.length));
                    } else {
                        st->notifyText(std::string{});
                    }
                }
            } else if (message.type == NSURLSessionWebSocketMessageTypeData && message.data) {
                if (message.data.bytes && message.data.length > 0) {
                    st->notifyBinary(static_cast<const uint8_t*>(message.data.bytes), message.data.length);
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
    NSURLSession* session = nil;
    NSURLSessionWebSocketTask* task = nil;
    HoverDictWsDelegate* delegate = nil;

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

            NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
            cfg.URLCache = nil;
            cfg.HTTPCookieStorage = nil;
            if (isLocal) cfg.connectionProxyDictionary = @{};

            HoverDictWsDelegate* del = [[HoverDictWsDelegate alloc] initWithShared:st];
            NSOperationQueue* q = [[NSOperationQueue alloc] init];
            q.name = @"com.hoverdict.websocket";
            q.maxConcurrentOperationCount = 1;

            NSURLSession* sess = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:q];
            NSURLSessionWebSocketTask* wsTask = [sess webSocketTaskWithRequest:req];
            wsTask.maximumMessageSize = 4 * 1024 * 1024;

            {
                std::lock_guard<std::mutex> lk(stateMu);
                shared = st;
                session = sess;
                task = wsTask;
                delegate = del;
            }

            [wsTask resume];

            const uint64_t deadline = monotonicMs() + static_cast<uint64_t>(timeoutMs);
            bool ok = false;
            {
                std::unique_lock<std::mutex> lk(st->mu);
                while (!st->openResolved) {
                    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
                        outError = "Cancelled";
                        break;
                    }
                    const uint64_t now = monotonicMs();
                    if (now >= deadline) {
                        outError = "WebSocket handshake timed out";
                        break;
                    }
                    const uint64_t remMs = deadline - now;
                    const uint64_t waitMs = cancelFlag ? std::min<uint64_t>(remMs, 35ULL) : remMs;
                    st->openCv.wait_for(lk, std::chrono::milliseconds(waitMs));
                }
                if (st->openResolved) {
                    ok = st->openOk;
                    if (!ok) outError = st->openError;
                }
            }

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
        NSURLSession* oldSess = nil;
        {
            std::lock_guard<std::mutex> lk(stateMu);
            st = std::move(shared);
            oldTask = task;
            oldSess = session;
            task = nil;
            session = nil;
            delegate = nil;
        }
        if (st) {
            st->closing.store(true, std::memory_order_release);
            st->open.store(false, std::memory_order_release);
            st->openCv.notify_all();
            st->wakeSendWaiters();
        }
        if (oldTask) {
            [oldTask cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
        }
        if (oldSess) {
            [oldSess invalidateAndCancel];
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
