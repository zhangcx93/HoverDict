#include "platform/net.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <cstdint>
#include <vector>

namespace hoverdict {
namespace platform {

namespace {

template <typename TableT, typename FetchFn>
bool queryTcpTable(FetchFn fetch, std::vector<uint8_t>& buf, const TableT*& outTable) {
    outTable = nullptr;
    DWORD size = 0;
    DWORD rc = fetch(nullptr, &size, FALSE);
    if (rc != ERROR_INSUFFICIENT_BUFFER && rc != NO_ERROR) return false;
    if (size < sizeof(TableT)) { buf.clear(); return true; }

    buf.resize(size + 4096);
    DWORD bufSize = static_cast<DWORD>(buf.size());
    rc = fetch(reinterpret_cast<TableT*>(buf.data()), &bufSize, FALSE);
    if (rc == ERROR_INSUFFICIENT_BUFFER && bufSize > buf.size()) {
        buf.resize(bufSize + 4096);
        bufSize = static_cast<DWORD>(buf.size());
        rc = fetch(reinterpret_cast<TableT*>(buf.data()), &bufSize, FALSE);
    }
    if (rc != NO_ERROR) return false;
    outTable = reinterpret_cast<const TableT*>(buf.data());
    return true;
}

int decodeNetPort(DWORD raw) {
    return static_cast<int>(((raw & 0xFFu) << 8) | ((raw >> 8) & 0xFFu));
}

bool isLoopbackOrAny6(const IN6_ADDR& addr) {
    const unsigned char* b = addr.u.Byte;
    bool allZero15 = true;
    for (int i = 0; i < 15; ++i) if (b[i] != 0) { allZero15 = false; break; }
    if (allZero15 && (b[15] == 0 || b[15] == 1)) return true; // :: or ::1
    for (int i = 0; i < 10; ++i) if (b[i] != 0) return false;
    return b[10] == 0xFF && b[11] == 0xFF && b[12] == 127 && b[13] == 0 && b[14] == 0 && b[15] == 1;
}

} // namespace

bool isLocalPortListeningV4(int port) {
    if (port <= 0 || port > 65535) return false;
    std::vector<uint8_t> buf;
    const MIB_TCPTABLE* table = nullptr;
    if (!queryTcpTable<MIB_TCPTABLE>(GetTcpTable, buf, table)) return true;
    if (!table) return false;

    constexpr DWORD kLoopbackAddr = 0x0100007Fu;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCPROW& row = table->table[i];
        if (row.dwState == MIB_TCP_STATE_LISTEN &&
            (row.dwLocalAddr == 0 || row.dwLocalAddr == kLoopbackAddr) &&
            decodeNetPort(row.dwLocalPort) == port) {
            return true;
        }
    }
    return false;
}

bool isLocalPortListeningV6(int port) {
    if (port <= 0 || port > 65535) return false;
    std::vector<uint8_t> buf;
    const MIB_TCP6TABLE* table = nullptr;
    if (!queryTcpTable<MIB_TCP6TABLE>(GetTcp6Table, buf, table) || !table) return false;

    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCP6ROW& row = table->table[i];
        if (row.State == MIB_TCP_STATE_LISTEN &&
            isLoopbackOrAny6(row.LocalAddr) &&
            decodeNetPort(row.dwLocalPort) == port) {
            return true;
        }
    }
    return false;
}

bool isLocalPortListening(int port) {
    return isLocalPortListeningV4(port) || isLocalPortListeningV6(port);
}

} // namespace platform
} // namespace hoverdict
