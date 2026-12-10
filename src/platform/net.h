#pragma once

namespace hoverdict {
namespace platform {

// Fast (<0.2ms) check whether any local TCP socket is listening on loopback/wildcard `port`.
bool isLocalPortListeningV4(int port);
bool isLocalPortListeningV6(int port);
bool isLocalPortListening(int port);

} // namespace platform
} // namespace hoverdict
