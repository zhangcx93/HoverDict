#include "platform/net.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <cstdint>
#include <vector>

namespace hoverdict {
namespace platform {

bool isLocalPortListeningV4(int port) {
    if (port <= 0 || port > 65535) return false;
    DWORD size = 0;
    DWORD rc = GetTcpTable(nullptr, &size, FALSE);
    if (rc != ERROR_INSUFFICIENT_BUFFER && rc != NO_ERROR) return true;
    if (size < sizeof(MIB_TCPTABLE)) return false;

    std::vector<uint8_t> buf(size + 4096);
    auto* table = reinterpret_cast<PMIB_TCPTABLE>(buf.data());
    DWORD bufSize = static_cast<DWORD>(buf.size());
    rc = GetTcpTable(table, &bufSize, FALSE);
    if (rc == ERROR_INSUFFICIENT_BUFFER && bufSize > buf.size()) {
        buf.resize(bufSize + 4096);
        table = reinterpret_cast<PMIB_TCPTABLE>(buf.data());
        bufSize = static_cast<DWORD>(buf.size());
        rc = GetTcpTable(table, &bufSize, FALSE);
    }
    if (rc != NO_ERROR) return true;

    constexpr DWORD kLoopbackAddr = 0x0100007Fu;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCPROW& row = table->table[i];
        if (row.dwState != MIB_TCP_STATE_LISTEN) continue;
        if (row.dwLocalAddr != 0 && row.dwLocalAddr != kLoopbackAddr) continue;
        int rowPort = static_cast<int>(((row.dwLocalPort & 0xFFu) << 8) | ((row.dwLocalPort >> 8) & 0xFFu));
        if (rowPort == port) return true;
    }
    return false;
}

bool isLocalPortListeningV6(int port) {
    if (port <= 0 || port > 65535) return false;
    DWORD size = 0;
    DWORD rc = GetTcp6Table(nullptr, &size, FALSE);
    if (rc != ERROR_INSUFFICIENT_BUFFER && rc != NO_ERROR) return false;
    if (size < sizeof(MIB_TCP6TABLE)) return false;

    std::vector<uint8_t> buf(size + 4096);
    auto* table = reinterpret_cast<PMIB_TCP6TABLE>(buf.data());
    DWORD bufSize = static_cast<DWORD>(buf.size());
    rc = GetTcp6Table(table, &bufSize, FALSE);
    if (rc == ERROR_INSUFFICIENT_BUFFER && bufSize > buf.size()) {
        buf.resize(bufSize + 4096);
        table = reinterpret_cast<PMIB_TCP6TABLE>(buf.data());
        bufSize = static_cast<DWORD>(buf.size());
        rc = GetTcp6Table(table, &bufSize, FALSE);
    }
    if (rc != NO_ERROR) return false;

    auto isLoopbackOrAny6 = [](const IN6_ADDR& addr) {
        const unsigned char* b = addr.u.Byte;
        bool allZero15 = true;
        for (int i = 0; i < 15; ++i) {
            if (b[i] != 0) { allZero15 = false; break; }
        }
        if (allZero15 && (b[15] == 0 || b[15] == 1)) return true; // :: or ::1
        bool mapped = true;
        for (int i = 0; i < 10; ++i) if (b[i] != 0) { mapped = false; break; }
        return mapped && b[10] == 0xFF && b[11] == 0xFF &&
               b[12] == 127 && b[13] == 0 && b[14] == 0 && b[15] == 1;
    };

    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCP6ROW& row = table->table[i];
        if (row.State != MIB_TCP_STATE_LISTEN) continue;
        if (!isLoopbackOrAny6(row.LocalAddr)) continue;
        int rowPort = static_cast<int>(((row.dwLocalPort & 0xFFu) << 8) | ((row.dwLocalPort >> 8) & 0xFFu));
        if (rowPort == port) return true;
    }
    return false;
}

bool isLocalPortListening(int port) {
    return isLocalPortListeningV4(port) || isLocalPortListeningV6(port);
}

} // namespace platform
} // namespace hoverdict
