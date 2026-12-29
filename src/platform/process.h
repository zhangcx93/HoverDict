#pragma once

#include <atomic>
#include <cstdint>
#ifdef _WIN32
#include <functional>
#endif
#include <memory>
#include <string>
#include <vector>

namespace hoverdict {
namespace platform {

struct ProcessLaunchOptions {
    std::string exePathUtf8;
    std::vector<std::string> args;
    std::string workingDirUtf8;
    bool lowPriority = true;
    bool killOnParentExit = true;
    bool applyLlamaEnv = false; // Applies platform-specific Vulkan/Metal & idle-efficiency env
};

// Cleans up any orphaned HoverDict-owned managed runtime processes left behind by a prior crash/SIGKILL.
// Never touches external user-run services (Ollama, LM Studio, or interactive terminal servers).
void cleanupOrphanedManagedProcesses(const std::string& exePathUtf8);

// Managed long-running child process (e.g. llama-server) with guaranteed cleanup on termination
// and automatic parent-exit teardown (Windows Job Object / macOS process group + teardown).
class ManagedProcess {
public:
    ManagedProcess();
    ~ManagedProcess();

    ManagedProcess(const ManagedProcess&) = delete;
    ManagedProcess& operator=(const ManagedProcess&) = delete;

    bool start(const ProcessLaunchOptions& opts, std::string& outError);
    bool isAlive() const;
    uint32_t processId() const;
    bool tryLowerGpuPriority() const;
    void terminate(uint32_t waitMs = 1500);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Runs a short-lived process hidden and waits for completion, checking `cancelFlag` cooperatively.
bool runProcessWait(const std::string& exePathUtf8,
                    const std::vector<std::string>& args,
                    const std::string& workingDirUtf8,
                    const std::atomic<bool>* cancelFlag,
                    std::string& outError);

// Runs a short-lived process hidden, capturing stdout+stderr up to 32KB with cooperative timeout/cancel.
bool runProcessCaptureOutput(const std::string& exePathUtf8,
                             const std::vector<std::string>& args,
                             int timeoutMs,
                             const std::atomic<bool>* cancelFlag,
                             std::string& outText,
                             bool applyLlamaEnv = false);

// Extracts a .tar.xz / .tar.gz / .tar archive into `destDirUtf8` using OS-native `tar`.
bool extractTarArchive(const std::string& archivePathUtf8,
                       const std::string& destDirUtf8,
                       const std::atomic<bool>* cancelFlag,
                       std::string& outError);

// Spawns a detached OS helper that waits for the current process to exit (or `waitForPid` when >= 0;
// pass 0 in tests to skip waiting), atomically replaces files in `installTargetUtf8` from `stagedDirUtf8`
// (leaving user data untouched), and relaunches.
bool launchDetachedSelfUpdate(const std::string& stagedDirUtf8,
                              const std::string& installTargetUtf8,
                              const std::string& relaunchPathUtf8,
                              std::string& outError,
                              int64_t waitForPid = -1);

// If this process was launched as HoverDict's native self-updater helper (`--apply-update ...`),
// performs the file swap + relaunch silently and returns true with `outExitCode` set.
bool tryRunSelfUpdateHelperIfRequested(int& outExitCode);

// Best-effort cleanup of leftover temporary self-updater helper files in the update cache dir.
// Returns true if no temporary helper binaries remain (or none existed).
bool cleanupSelfUpdateArtifacts();

#ifdef _WIN32
// Registers an event-driven callback invoked on a Win32 wait-pool worker when any ManagedProcess
// exits unexpectedly (i.e. without ManagedProcess::terminate() having been called).
void setWin32ManagedProcessUnexpectedExitHandler(std::function<void(uint32_t pid)> handler);

// Launches a new elevated instance of the current executable via UAC ("runas") with `extraArgs`.
// Returns true if the elevated child process started (caller should exit cleanly); false if UAC was cancelled.
bool tryRelaunchCurrentProcessElevated(const std::wstring& extraArgs = L"");

// Launches a new standard (Medium-integrity) instance of the current executable via the interactive
// desktop shell (`explorer.exe`) when turning off Administrator Mode.
bool tryRelaunchCurrentProcessDeElevated(const std::wstring& extraArgs = L"");
#endif

} // namespace platform
} // namespace hoverdict
