#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hoverdict {
namespace platform {

struct WebSocketConnectOptions {
    std::string url;                  // wss://... or ws://...
    std::vector<std::string> headers; // Raw "Header-Name: value" entries
    int connectTimeoutMs = 8000;
};

struct WebSocketCallbacks {
    // Invoked on the WebSocket receive thread for each complete UTF-8 text message.
    std::function<void(const std::string& text)> onTextMessage;
    // Invoked on the WebSocket receive thread for each complete binary message.
    std::function<void(const uint8_t* data, size_t len)> onBinaryMessage;
    // Invoked when the peer closes the connection cleanly or unexpectedly.
    std::function<void(uint16_t closeCode, const std::string& reason)> onClosed;
    // Invoked when a transport error terminates the connection.
    std::function<void(const std::string& error)> onError;
};

// Native cross-platform full-duplex WebSocket client (WinHTTP on Windows, NSURLSessionWebSocketTask on macOS).
// Zero third-party dependencies; supports concurrent sending while receiving and instant cooperative abort.
class WebSocketClient {
public:
    WebSocketClient();
    ~WebSocketClient();

    WebSocketClient(const WebSocketClient&) = delete;
    WebSocketClient& operator=(const WebSocketClient&) = delete;

    // Performs HTTP->WebSocket upgrade handshake and launches full-duplex receive loop.
    bool connect(const WebSocketConnectOptions& opts,
                 WebSocketCallbacks cbs,
                 const std::atomic<bool>* cancelFlag,
                 std::string& outError);

    // Thread-safe serialized sends (safe to call concurrently with background receive loop).
    bool sendText(const std::string& utf8, std::string& outError);
    bool sendBinary(const uint8_t* data, size_t len, std::string& outError);

    // Immediately cancels any in-flight I/O and joins receive thread cleanly (<10ms).
    void close();

    bool isOpen() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace platform
} // namespace hoverdict
