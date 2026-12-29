#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace hoverdict {
namespace platform {
namespace win32 {

struct WinHttpProxySpec {
    DWORD accessType = WINHTTP_ACCESS_TYPE_NO_PROXY;
    std::wstring proxy;
    std::wstring bypass;
    std::wstring signature;
};

namespace detail {

inline WinHttpProxySpec queryUncachedWinHttpProxySpec() {
    WinHttpProxySpec spec;
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie{};
    if (WinHttpGetIEProxyConfigForCurrentUser(&ie)) {
        std::wstring proxy = ie.lpszProxy ? ie.lpszProxy : L"";
        std::wstring bypass = ie.lpszProxyBypass ? ie.lpszProxyBypass : L"";
        std::wstring pac = ie.lpszAutoConfigUrl ? ie.lpszAutoConfigUrl : L"";
        if (ie.lpszProxy) GlobalFree(ie.lpszProxy);
        if (ie.lpszProxyBypass) GlobalFree(ie.lpszProxyBypass);
        if (ie.lpszAutoConfigUrl) GlobalFree(ie.lpszAutoConfigUrl);

        if (!proxy.empty()) {
            spec.accessType = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
            spec.proxy = std::move(proxy);
            spec.bypass = std::move(bypass);
            spec.signature = L"NAMED|" + spec.proxy + L"|" + spec.bypass;
            return spec;
        }
        if (!pac.empty()) {
            spec.accessType = WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
            spec.signature = L"PAC|" + pac;
            return spec;
        }
    }

    // Fall back to machine-level WinHTTP static proxy if configured (never triggers WPAD stalls).
    WINHTTP_PROXY_INFO defInfo{};
    if (WinHttpGetDefaultProxyConfiguration(&defInfo)) {
        std::wstring proxy = defInfo.lpszProxy ? defInfo.lpszProxy : L"";
        std::wstring bypass = defInfo.lpszProxyBypass ? defInfo.lpszProxyBypass : L"";
        if (defInfo.lpszProxy) GlobalFree(defInfo.lpszProxy);
        if (defInfo.lpszProxyBypass) GlobalFree(defInfo.lpszProxyBypass);
        if (defInfo.dwAccessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !proxy.empty()) {
            spec.accessType = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
            spec.proxy = std::move(proxy);
            spec.bypass = std::move(bypass);
            spec.signature = L"DEF|" + spec.proxy + L"|" + spec.bypass;
            return spec;
        }
    }

    spec.accessType = WINHTTP_ACCESS_TYPE_NO_PROXY;
    spec.signature = L"DIRECT";
    return spec;
}

struct WinHttpProxyCacheState {
    std::mutex mu;
    WinHttpProxySpec spec;
    uint64_t expiresTick = 0;
    uint64_t epoch = 1;
};

inline WinHttpProxyCacheState& winHttpProxyCacheState() {
    // Intentionally leaked singleton: safe across worker shutdown and CRT teardown.
    static auto* s = new WinHttpProxyCacheState();
    return *s;
}

} // namespace detail

inline constexpr uint64_t kWinHttpProxyCacheTtlMs = 60000ULL;

inline WinHttpProxySpec getCachedWinHttpProxySpec() {
    auto& st = detail::winHttpProxyCacheState();
    const uint64_t now = GetTickCount64();
    uint64_t epochBefore = 0;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        if (now < st.expiresTick && !st.spec.signature.empty()) {
            return st.spec;
        }
        epochBefore = st.epoch;
    }

    WinHttpProxySpec fresh = detail::queryUncachedWinHttpProxySpec();
    {
        std::lock_guard<std::mutex> lk(st.mu);
        if (st.epoch == epochBefore) {
            st.spec = fresh;
            st.expiresTick = GetTickCount64() + kWinHttpProxyCacheTtlMs;
        } else if (GetTickCount64() < st.expiresTick && !st.spec.signature.empty()) {
            return st.spec;
        }
    }
    return fresh;
}

inline void invalidateWinHttpProxyCache() {
    auto& st = detail::winHttpProxyCacheState();
    std::lock_guard<std::mutex> lk(st.mu);
    ++st.epoch;
    st.expiresTick = 0;
    st.spec = {};
}

// Resets the pooled remote/local WinHTTP session handles owned by websocket_win.cpp.
void resetPooledWebSocketSession();

} // namespace win32
} // namespace platform
} // namespace hoverdict
