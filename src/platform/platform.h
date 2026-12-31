#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace hoverdict {
namespace platform {

// Monotonic millisecond clock (never jumps backward on wall-clock adjustment).
uint64_t monotonicMs();

// Cooperative thread sleep (must never be called on the UI thread).
void sleepMs(uint32_t ms);

// Writes a log line to the platform debugger / stderr output without blocking.
void debugOutput(const std::string& line);

// Opens a log file with shared-read permissions (on Windows: _SH_DENYNO; on macOS: fopen)
// and reports its current byte length in `outSizeBytes`.
std::FILE* openLogFile(const std::string& pathUtf8, bool truncate, size_t& outSizeBytes);

// Returns current local time broken down into hour/minute/second/millisecond.
void getLocalTimeFields(uint32_t& hour, uint32_t& minute, uint32_t& second, uint32_t& millis);

// Full path to the currently running executable (UTF-8).
std::string getCurrentExePathUtf8();

// Directory containing the currently running executable (UTF-8).
std::string getExeDirUtf8();

// Read-only bundled resources directory (exeDir on Windows; Contents/Resources inside
// a macOS .app bundle, or exeDir for standalone CLI/dev builds).
std::string getResourceDirUtf8();

// Writable per-user data directory for config.json, downloaded models, and dictionaries
// (exeDir on Windows for portable deployment; ~/Library/Application Support/HoverDict on macOS).
std::string getUserDataDirUtf8();

// Per-user cache directory for derived caches & logs
// (%LOCALAPPDATA%\HoverDict on Windows; ~/Library/Caches/HoverDict on macOS).
std::string getAppCacheDirUtf8();

// Platform-specific default relative path for managed llama-server binary.
std::string defaultLlamaServerRelPath();

// Optional OS-standard fallback path for llama-server (e.g. Homebrew on macOS) when not in bundle/user dir.
std::string findSystemLlamaServerFallbackUtf8();

// Returns the OS user UI language in BCP-47 form (e.g. "en-US", "zh-Hans", "tr-TR").
std::string detectSystemUiLanguageCode();

// Returns true if the OS prefers dark appearance.
bool isSystemDarkMode();

// Returns true if the OS hardware pointer cursor is currently visible (false during 3D game mouselook).
bool isCursorVisible();

// Opens a directory or file in Windows Explorer / macOS Finder.
bool openPathInFileManager(const std::string& pathUtf8);

// Opens an http:// or https:// URL in the user's default web browser.
bool openUrlInBrowser(const std::string& urlUtf8);

// Returns the current process ID.
uint32_t currentProcessId();

// Returns the installation target path for in-place updates
// (exeDir on Windows; the enclosing HoverDict.app bundle on macOS, or exeDir for standalone CLI builds).
std::string getInstallTargetPathUtf8();

// Detects host OS Neural Processing Units / accelerators (Windows ComputeAccelerator / Apple Neural Engine).
std::vector<std::string> detectSystemNpuDevices();

// Hardware touchpad/trackpad capabilities on the current machine (Windows Precision/legacy
// touchpads, built-in MacBook trackpads, external Magic Trackpads, and USB/BT HID touchpads).
struct TouchpadCapabilities {
    bool hasTouchpad = false;
    bool supportsThreeFingerTap = false;
    bool supportsForceClick = false;
};

TouchpadCapabilities detectTouchpadCapabilities();

// Maps a Traditional Chinese BMP ideograph codepoint (U+3400..U+9FFF) to its Simplified form
// when available via OS locale transforms; returns `cp` unchanged otherwise.
uint32_t toSimplifiedChineseCodepoint(uint32_t cp);

// Hints the OS scheduler that the current background worker thread is low-priority.
void setCurrentThreadLowPriority();

// RAII thread initialization helper (COM MTA on Windows; no-op on macOS).
class ScopedThreadInit {
public:
    explicit ScopedThreadInit(bool comMta = false);
    ~ScopedThreadInit();

    ScopedThreadInit(const ScopedThreadInit&) = delete;
    ScopedThreadInit& operator=(const ScopedThreadInit&) = delete;

private:
    [[maybe_unused]] bool initialized_ = false;
};

} // namespace platform
} // namespace hoverdict
