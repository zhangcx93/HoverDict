#include "capture/win/wgc_capture_win.h"

#include <dxgi.h>
#include <inspectable.h>
#include <unknwn.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <memory>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

// Explicit COM interop declarations so compilation succeeds across all Windows 10/11 SDK versions.
struct __declspec(uuid("3628e81b-3cac-4c60-b7f4-23ce0e0c3356")) IGraphicsCaptureItemInteropRaw : ::IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND window, REFIID riid, void** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID riid, void** result) = 0;
};

struct __declspec(uuid("a9b3d012-3df2-4ee3-b8d1-8695f457d3c1")) IDirect3DDxgiInterfaceAccessRaw : ::IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void** p) = 0;
};

struct __declspec(uuid("2c39ae40-7d2e-5044-804e-8b6799d4cf9e")) IGraphicsCaptureSession2Raw : ::IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_IsCursorCaptureEnabled(unsigned char* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsCursorCaptureEnabled(unsigned char value) = 0;
};

struct __declspec(uuid("f2cdd966-22ae-5ea1-9596-3a289344c3be")) IGraphicsCaptureSession3Raw : ::IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_IsBorderRequired(unsigned char* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsBorderRequired(unsigned char value) = 0;
};

bool isWindows11Build22000OrNewer() {
    static const bool sWin11 = []() {
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        auto fn = ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
        if (!fn) return false;
        OSVERSIONINFOW osvi{ sizeof(osvi) };
        return fn(&osvi) == 0 &&
               (osvi.dwMajorVersion > 10 || (osvi.dwMajorVersion == 10 && osvi.dwBuildNumber >= 22000));
    }();
    return sWin11;
}

bool isRunningOnHiddenQaDesktop() {
    static const bool sHiddenQa = []() {
        HDESK hDesk = GetThreadDesktop(GetCurrentThreadId());
        if (!hDesk) return false;
        wchar_t name[128]{};
        DWORD needed = 0;
        if (!GetUserObjectInformationW(hDesk, UOI_NAME, name, sizeof(name), &needed)) return false;
        return _wcsnicmp(name, L"HoverDict_QA_", 13) == 0;
    }();
    return sHiddenQa;
}

bool wrapD3dDeviceForWinrt(ID3D11Device* d3dDevice,
                           winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& outDevice) {
    outDevice = nullptr;
    if (!d3dDevice) return false;
    using CreateDirect3D11DeviceFromDXGIDeviceFn = HRESULT(WINAPI*)(IDXGIDevice*, ::IInspectable**);
    static CreateDirect3D11DeviceFromDXGIDeviceFn sCreateFn = []() -> CreateDirect3D11DeviceFromDXGIDeviceFn {
        HMODULE mod = GetModuleHandleW(L"d3d11.dll");
        if (!mod) mod = LoadLibraryW(L"d3d11.dll");
        return mod ? reinterpret_cast<CreateDirect3D11DeviceFromDXGIDeviceFn>(
                         GetProcAddress(mod, "CreateDirect3D11DeviceFromDXGIDevice"))
                   : nullptr;
    }();
    if (!sCreateFn) return false;

    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(&dxgiDev))) || !dxgiDev) return false;

    ::IInspectable* rawInsp = nullptr;
    if (FAILED(sCreateFn(dxgiDev.Get(), &rawInsp)) || !rawInsp) return false;

    winrt::Windows::Foundation::IInspectable insp;
    winrt::attach_abi(insp, rawInsp);
    outDevice = insp.try_as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
    return static_cast<bool>(outDevice);
}

struct SingleFrameWaitState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    ComPtr<ID3D11Texture2D> frameTex;
};

} // namespace

bool isBorderlessWgcSupportedWin11() {
    if (!isWindows11Build22000OrNewer() || isRunningOnHiddenQaDesktop()) return false;
    static const bool sWgcSupported = []() {
        try {
            return winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported();
        } catch (...) {
            return false;
        }
    }();
    return sWgcSupported;
}

bool tryCaptureSingleMonitorFrameWgc(
    ID3D11Device* d3dDevice,
    HMONITOR hMon,
    bool wantFp16Hdr,
    const std::function<bool(ID3D11Texture2D*)>& onFrameTex) {
    if (!d3dDevice || !hMon || !onFrameTex || !isBorderlessWgcSupportedWin11()) return false;

    try {
        winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrtDev{ nullptr };
        if (!wrapD3dDeviceForWinrt(d3dDevice, winrtDev)) return false;

        auto factory = winrt::get_activation_factory<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>();
        ComPtr<IGraphicsCaptureItemInteropRaw> interop;
        if (FAILED(reinterpret_cast<::IUnknown*>(winrt::get_abi(factory))->QueryInterface(IID_PPV_ARGS(&interop))) ||
            !interop) {
            return false;
        }

        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{ nullptr };
        const winrt::guid itemIid = winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>();
        if (FAILED(interop->CreateForMonitor(
                hMon, reinterpret_cast<const IID&>(itemIid), winrt::put_abi(item))) ||
            !item) {
            return false;
        }

        const auto sz = item.Size();
        if (sz.Width <= 0 || sz.Height <= 0) return false;

        const auto pixFmt = wantFp16Hdr
            ? winrt::Windows::Graphics::DirectX::DirectXPixelFormat::R16G16B16A16Float
            : winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;

        auto pool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDev, pixFmt, 1, sz);
        if (!pool) return false;

        auto session = pool.CreateCaptureSession(item);
        if (!session) {
            pool.Close();
            return false;
        }

        struct SessionCleanupGuard {
            winrt::Windows::Graphics::Capture::GraphicsCaptureSession& sess;
            winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool& fp;
            winrt::event_token tok{};
            bool hasTok = false;
            ~SessionCleanupGuard() {
                try { if (hasTok && fp) fp.FrameArrived(tok); } catch (...) {}
                try { if (sess) sess.Close(); } catch (...) {}
                try { if (fp) fp.Close(); } catch (...) {}
            }
        } guard{ session, pool };

        auto* rawSessUnk = reinterpret_cast<::IUnknown*>(winrt::get_abi(session));
        ComPtr<IGraphicsCaptureSession2Raw> sess2;
        if (FAILED(rawSessUnk->QueryInterface(IID_PPV_ARGS(&sess2))) || !sess2 ||
            FAILED(sess2->put_IsCursorCaptureEnabled(0))) {
            return false;
        }

        // Strict zero-yellow-border guarantee: abort BEFORE StartCapture() if IsBorderRequired(false)
        // is unsupported or denied so a yellow capture border can never flash over a game.
        ComPtr<IGraphicsCaptureSession3Raw> sess3;
        if (FAILED(rawSessUnk->QueryInterface(IID_PPV_ARGS(&sess3))) || !sess3 ||
            FAILED(sess3->put_IsBorderRequired(0))) {
            return false;
        }

        auto waitState = std::make_shared<SingleFrameWaitState>();
        guard.tok = pool.FrameArrived([waitState](auto const& sender, auto const&) {
            try {
                auto frame = sender.TryGetNextFrame();
                if (!frame) return;
                auto surface = frame.Surface();
                if (!surface) return;
                ComPtr<IDirect3DDxgiInterfaceAccessRaw> dxgiAccess;
                if (FAILED(reinterpret_cast<::IUnknown*>(winrt::get_abi(surface))->QueryInterface(
                        IID_PPV_ARGS(&dxgiAccess))) ||
                    !dxgiAccess) {
                    return;
                }
                ComPtr<ID3D11Texture2D> tex;
                if (FAILED(dxgiAccess->GetInterface(IID_PPV_ARGS(&tex))) || !tex) return;

                {
                    std::lock_guard<std::mutex> lk(waitState->mu);
                    if (!waitState->done) {
                        waitState->frameTex = std::move(tex);
                        waitState->done = true;
                    }
                }
                waitState->cv.notify_all();
            } catch (...) {}
        });
        guard.hasTok = true;

        session.StartCapture();

        ComPtr<ID3D11Texture2D> capturedTex;
        {
            std::unique_lock<std::mutex> lk(waitState->mu);
            waitState->cv.wait_for(lk, std::chrono::milliseconds(45), [&]() { return waitState->done; });
            capturedTex = std::move(waitState->frameTex);
        }

        // Close session and pool immediately before CPU mapping/conversion so total WGC lifetime stays ~3-5 ms.
        if (guard.hasTok) {
            pool.FrameArrived(guard.tok);
            guard.hasTok = false;
        }
        session.Close();
        session = nullptr;
        pool.Close();
        pool = nullptr;

        if (!capturedTex) return false;
        return onFrameTex(capturedTex.Get());
    } catch (...) {
        return false;
    }
}

} // namespace hoverdict
