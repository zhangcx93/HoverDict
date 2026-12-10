#include "platform/net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

namespace hoverdict {
namespace platform {

namespace {

bool probeLoopbackTcp(int family, int port) {
    if (port <= 0 || port > 65535) return false;
    int fd = socket(family, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int rc = -1;
    if (family == AF_INET) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(port));
        rc = connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    } else {
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_loopback;
        addr.sin6_port = htons(static_cast<uint16_t>(port));
        rc = connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    }

    bool listening = false;
    if (rc == 0) {
        listening = true;
    } else if (errno == EINPROGRESS) {
        struct pollfd pfd{ fd, POLLOUT, 0 };
        if (poll(&pfd, 1, 20) > 0) {
            int soErr = 0;
            socklen_t len = sizeof(soErr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) == 0 && soErr == 0) {
                listening = true;
            }
        }
    }
    close(fd);
    return listening;
}

} // namespace

bool isLocalPortListeningV4(int port) {
    return probeLoopbackTcp(AF_INET, port);
}

bool isLocalPortListeningV6(int port) {
    return probeLoopbackTcp(AF_INET6, port);
}

bool isLocalPortListening(int port) {
    return isLocalPortListeningV4(port) || isLocalPortListeningV6(port);
}

} // namespace platform
} // namespace hoverdict
