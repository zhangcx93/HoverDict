#pragma once

#include <windows.h>
#include <d3d11.h>
#include <functional>

namespace hoverdict {

// Returns true when the current thread belongs to an isolated hidden `--qa-test` desktop
// (`HoverDict_QA_*`), where physical-monitor GPU capture (WGC / DXGI Output Duplication) must
// remain disabled so it never leaks pixels from the interactive user desktop.
bool isRunningOnHiddenQaDesktop();

// Returns true on Windows 11+ (Build >= 22000) visible desktops where borderless
// `Windows.Graphics.Capture` (`IsBorderRequired(false)`) is natively supported.
bool isBorderlessWgcSupportedWin11();

// Captures a single composited monitor frame via ephemeral `Windows.Graphics.Capture`
// (`CreateForMonitor` + `CreateFreeThreaded`), invokes `onFrameTex(tex)` to extract the ROI,
// and closes the session & frame pool immediately (~3-5 ms lifetime, zero yellow border,
// zero cursor baked into OCR, and zero persistent DWM MPO/Independent-Flip degradation).
bool tryCaptureSingleMonitorFrameWgc(
    ID3D11Device* d3dDevice,
    HMONITOR hMon,
    bool wantFp16Hdr,
    const std::function<bool(ID3D11Texture2D*)>& onFrameTex);

} // namespace hoverdict
