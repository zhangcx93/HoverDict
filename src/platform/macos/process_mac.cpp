#include "platform/process.h"
#include "ai/local_runtime.h"
#include "common/log.h"
#include "platform/platform.h"

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

extern char** environ;

namespace hoverdict {

std::vector<std::string> buildMacManagedLlamaEnvEntries(const std::vector<std::string>& baseEntries,
                                                        const std::vector<std::string>& args,
                                                        const std::string& resolvedExePathUtf8) {
    std::vector<std::string> out;
    out.reserve(baseEntries.size() + 6);

    bool hasOmpNumThreads = false;
    bool hasOmpWaitPolicy = false;
    bool hasKmpBlocktime = false;
    bool hasMetalNoResidency = false;
    bool hasGgmlBackendPath = false;

    for (const auto& entry : baseEntries) {
        if (entry.empty()) continue;
        if (entry.rfind("OMP_NUM_THREADS=", 0) == 0) hasOmpNumThreads = true;
        else if (entry.rfind("OMP_WAIT_POLICY=", 0) == 0) hasOmpWaitPolicy = true;
        else if (entry.rfind("KMP_BLOCKTIME=", 0) == 0) hasKmpBlocktime = true;
        else if (entry.rfind("GGML_METAL_NO_RESIDENCY=", 0) == 0) hasMetalNoResidency = true;
        else if (entry.rfind("GGML_BACKEND_PATH=", 0) == 0) hasGgmlBackendPath = true;
        out.push_back(entry);
    }

    // Disable ggml-metal's background residency-set keep-alive loop (usleep(5000) 200x/sec forever),
    // which otherwise causes continuous ~0.5% idle CPU, ~200 context switches/sec, and IOKit GPU
    // traps on standby. Metal still tracks buffer residency cleanly per command buffer.
    if (!hasMetalNoResidency) {
        out.emplace_back("GGML_METAL_NO_RESIDENCY=1");
    }

    // Prefer bundled ggml backend plugins next to llama-server to avoid double-loading Homebrew dylibs.
    if (!hasGgmlBackendPath && !resolvedExePathUtf8.empty()) {
        std::error_code ec;
        std::filesystem::path exeDir = std::filesystem::path(resolvedExePathUtf8).parent_path();
        if (!exeDir.empty() && std::filesystem::exists(exeDir / "libggml-metal.so", ec)) {
            out.push_back("GGML_BACKEND_PATH=" + exeDir.string());
        }
    }

    int explicitThreads = 1;
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "-t" || args[i] == "--threads") {
            try { explicitThreads = std::stoi(args[i + 1]); } catch (...) {}
        }
    }

    // Prevent LLVM libomp 23.x barrier-suspend SIGSEGV (__kmp_suspend_64) on macOS:
    // keep OpenMP single-threaded for Metal GPU / probe runs, or keep workers active if multi-threaded.
    if (explicitThreads <= 1) {
        if (!hasOmpNumThreads) out.emplace_back("OMP_NUM_THREADS=1");
    } else {
        if (!hasOmpWaitPolicy) out.emplace_back("OMP_WAIT_POLICY=ACTIVE");
        if (!hasKmpBlocktime) out.emplace_back("KMP_BLOCKTIME=infinite");
    }

    return out;
}

namespace platform {

namespace {

bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string resolveMacExecutableFallback(const std::string& exePathUtf8) {
    if (exePathUtf8.empty()) return exePathUtf8;
    struct stat st{};
    if (stat(exePathUtf8.c_str(), &st) == 0) return exePathUtf8;
    // If bundled runtime/llama-server is absent during local dev, fall back to Homebrew llama-server if installed.
    const std::string suffix = "/llama-server";
    if (exePathUtf8 == "llama-server" || endsWith(exePathUtf8, suffix)) {
        static constexpr const char* kCandidates[] = {
            "/opt/homebrew/bin/llama-server",
            "/usr/local/bin/llama-server"
        };
        for (const char* c : kCandidates) {
            if (stat(c, &st) == 0 && (st.st_mode & S_IXUSR)) return c;
        }
    }
    return exePathUtf8;
}

std::vector<char*> buildArgv(const std::string& exe, const std::vector<std::string>& args,
                             std::vector<std::string>& storage) {
    storage.clear();
    storage.reserve(args.size() + 1);
    storage.push_back(exe);
    for (const auto& a : args) storage.push_back(a);

    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& s : storage) argv.push_back(s.data());
    argv.push_back(nullptr);
    return argv;
}

std::vector<char*> buildLlamaChildEnv(const std::vector<std::string>& args,
                                      const std::string& resolvedExe,
                                      std::vector<std::string>& storage) {
    std::vector<std::string> base;
    if (environ) {
        for (char** e = environ; *e; ++e) base.emplace_back(*e);
    }
    storage = buildMacManagedLlamaEnvEntries(base, args, resolvedExe);

    std::vector<char*> envp;
    envp.reserve(storage.size() + 1);
    for (auto& s : storage) envp.push_back(s.data());
    envp.push_back(nullptr);
    return envp;
}

std::string extractPortArg(const std::vector<std::string>& args) {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "--port" || args[i] == "-p") {
            bool allDigits = !args[i + 1].empty();
            for (char c : args[i + 1]) {
                if (c < '0' || c > '9') { allDigits = false; break; }
            }
            if (allDigits) return args[i + 1];
        }
    }
    return {};
}

std::string pidPathForProcess(pid_t pid) {
    char buf[PROC_PIDPATHINFO_MAXSIZE]{};
    int len = proc_pidpath(pid, buf, sizeof(buf));
    return (len > 0) ? std::string(buf, static_cast<size_t>(len)) : std::string{};
}

bool isOrphanedProcess(pid_t pid) {
    struct proc_bsdinfo info{};
    int n = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, static_cast<int>(sizeof(info)));
    return n == static_cast<int>(sizeof(info)) && info.pbi_ppid == 1;
}

bool terminatePidGracefully(pid_t pid, uint32_t waitMs = 1200) {
    if (pid <= 1 || pid == getpid()) return false;
    if (kill(pid, 0) != 0) return false;
    kill(-pid, SIGTERM);
    kill(pid, SIGTERM);
    const uint64_t deadline = monotonicMs() + waitMs;
    while (monotonicMs() < deadline) {
        if (kill(pid, 0) != 0 && errno == ESRCH) return true;
        sleepMs(25);
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    const uint64_t killDeadline = monotonicMs() + 300;
    while (monotonicMs() < killDeadline) {
        if (kill(pid, 0) != 0 && errno == ESRCH) return true;
        sleepMs(20);
    }
    return true;
}

bool isHoverDictOwnedLlamaPath(const std::string& procPath, const std::string& resolvedHint) {
    if (procPath.empty()) return false;
    if (endsWith(procPath, "/HoverDict.app/Contents/Resources/runtime/llama-server")) return true;
    if (!resolvedHint.empty() && procPath == resolvedHint && endsWith(procPath, "/llama-server")) {
        // Never blindly reap system/Homebrew llama-server unless recorded in our own PID file.
        if (procPath.rfind("/opt/homebrew/", 0) != 0 && procPath.rfind("/usr/local/", 0) != 0) {
            return true;
        }
    }
    return false;
}

} // namespace

void cleanupOrphanedManagedProcesses(const std::string& exePathUtf8) {
    const pid_t selfPid = getpid();
    const std::string resolvedHint = resolveMacExecutableFallback(exePathUtf8);

    // 1) Reap any stale PID recorded in HoverDict's cache directory (if orphaned under launchd).
    std::error_code ec;
    std::filesystem::path cacheDir(getAppCacheDirUtf8());
    if (std::filesystem::exists(cacheDir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(cacheDir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string fname = entry.path().filename().string();
            if (fname.rfind("llama-server-", 0) != 0 || !endsWith(fname, ".pid")) continue;

            pid_t recordedPid = -1;
            {
                std::ifstream f(entry.path());
                long long v = -1;
                if (f >> v && v > 1) recordedPid = static_cast<pid_t>(v);
            }
            if (recordedPid > 1 && recordedPid != selfPid && kill(recordedPid, 0) == 0) {
                std::string ppath = pidPathForProcess(recordedPid);
                if (endsWith(ppath, "/llama-server") && isOrphanedProcess(recordedPid)) {
                    logInfo("Reaping orphaned HoverDict llama-server from PID file (pid=" +
                            std::to_string(recordedPid) + ")");
                    terminatePidGracefully(recordedPid);
                    std::filesystem::remove(entry.path(), ec);
                }
            } else {
                std::filesystem::remove(entry.path(), ec);
            }
        }
    }

    // 2) Also reap any orphaned (ppid == 1) bundled HoverDict.app llama-server (e.g. from older builds).
    int bufBytes = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (bufBytes <= 0) return;
    std::vector<pid_t> pids(static_cast<size_t>(bufBytes / static_cast<int>(sizeof(pid_t))) + 32, 0);
    int actualBytes = proc_listpids(PROC_ALL_PIDS, 0, pids.data(),
                                    static_cast<int>(pids.size() * sizeof(pid_t)));
    if (actualBytes <= 0) return;
    const size_t count = static_cast<size_t>(actualBytes) / sizeof(pid_t);
    for (size_t i = 0; i < count; ++i) {
        pid_t p = pids[i];
        if (p <= 1 || p == selfPid) continue;
        if (!isOrphanedProcess(p)) continue;
        std::string ppath = pidPathForProcess(p);
        if (isHoverDictOwnedLlamaPath(ppath, resolvedHint)) {
            logInfo("Reaping orphaned bundled HoverDict llama-server (pid=" + std::to_string(p) + ")");
            terminatePidGracefully(p);
        }
    }
}

struct ManagedProcess::Impl {
    pid_t pid = -1;
    pid_t guardianPid = -1;
    int guardPipeWriteFd = -1;
    std::string pidFilePath;

    void cleanupGuardian() {
        // Kill & reap guardian BEFORE closing the pipe write end so it never fires after normal teardown.
        if (guardianPid > 0) {
            kill(guardianPid, SIGKILL);
            int st = 0;
            waitpid(guardianPid, &st, 0);
            guardianPid = -1;
        }
        if (guardPipeWriteFd >= 0) {
            close(guardPipeWriteFd);
            guardPipeWriteFd = -1;
        }
    }

    void removePidFile() {
        if (!pidFilePath.empty()) {
            std::error_code ec;
            std::filesystem::remove(pidFilePath, ec);
            pidFilePath.clear();
        }
    }

    void startParentDeathGuardian(pid_t targetPid) {
        cleanupGuardian();
        if (targetPid <= 1) return;

        int pipeFds[2]{ -1, -1 };
        if (pipe(pipeFds) != 0) return;
        // Mark both ends CLOEXEC so no other subprocess ever inherits the write end.
        fcntl(pipeFds[0], F_SETFD, FD_CLOEXEC);
        fcntl(pipeFds[1], F_SETFD, FD_CLOEXEC);

        // Zero-CPU, zero-wakeup guardian: blocks in kernel read() on pipeFds[0].
        // The instant HoverDict exits (even via SIGKILL or crash), kernel closes pipeFds[1],
        // waking read() with EOF -> immediately terminates targetPid's process group and exits.
        const std::string pidStr = std::to_string(targetPid);
        const std::string script =
            "read _ 2>/dev/null; "
            "kill -TERM -- -" + pidStr + " " + pidStr + " 2>/dev/null; "
            "for i in 1 2 3 4 5; do kill -0 " + pidStr + " 2>/dev/null || exit 0; sleep 0.2; done; "
            "kill -KILL -- -" + pidStr + " " + pidStr + " 2>/dev/null";

        std::vector<std::string> gStorage;
        std::vector<char*> gArgv = buildArgv("/bin/sh", { "-c", script }, gStorage);

        posix_spawnattr_t gAttr;
        posix_spawnattr_init(&gAttr);
        posix_spawnattr_setflags(&gAttr, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&gAttr, 0);

        posix_spawn_file_actions_t gAct;
        posix_spawn_file_actions_init(&gAct);
        // dup2 clears FD_CLOEXEC on STDIN_FILENO in the guardian while pipeFds[0]/[1] stay CLOEXEC.
        posix_spawn_file_actions_adddup2(&gAct, pipeFds[0], STDIN_FILENO);
        posix_spawn_file_actions_addopen(&gAct, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&gAct, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

        pid_t gPid = -1;
        int grc = posix_spawn(&gPid, "/bin/sh", &gAct, &gAttr, gArgv.data(), environ);
        posix_spawn_file_actions_destroy(&gAct);
        posix_spawnattr_destroy(&gAttr);
        close(pipeFds[0]);

        if (grc == 0 && gPid > 0) {
            guardianPid = gPid;
            guardPipeWriteFd = pipeFds[1];
        } else {
            close(pipeFds[1]);
        }
    }
};

ManagedProcess::ManagedProcess() : impl_(std::make_unique<Impl>()) {}
ManagedProcess::~ManagedProcess() { terminate(); }

bool ManagedProcess::start(const ProcessLaunchOptions& opts, std::string& outError) {
    terminate();
    if (opts.exePathUtf8.empty()) {
        outError = "Empty executable path";
        return false;
    }

    std::string resolvedExe = resolveMacExecutableFallback(opts.exePathUtf8);
    std::vector<std::string> storage;
    std::vector<char*> argv = buildArgv(resolvedExe, opts.args, storage);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    if (!opts.workingDirUtf8.empty()) {
        posix_spawn_file_actions_addchdir_np(&actions, opts.workingDirUtf8.c_str());
    }
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    std::string stderrLog = opts.applyLlamaEnv ? (getAppCacheDirUtf8() + "/llama-server.log") : std::string{};
    if (!stderrLog.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(stderrLog).parent_path(), ec);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, stderrLog.c_str(),
                                         O_WRONLY | O_CREAT | O_TRUNC, 0644);
    } else {
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }

    std::vector<std::string> envStorage;
    std::vector<char*> envp;
    char** spawnEnv = environ;
    if (opts.applyLlamaEnv) {
        envp = buildLlamaChildEnv(opts.args, resolvedExe, envStorage);
        spawnEnv = envp.data();
    }

    pid_t pid = -1;
    int rc = posix_spawn(&pid, resolvedExe.c_str(), &actions, &attr, argv.data(), spawnEnv);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);

    if (rc != 0 || pid <= 0) {
        outError = "Failed to launch process (errno " + std::to_string(rc) + ")";
        return false;
    }

    if (opts.lowPriority) {
        setpriority(PRIO_PROCESS, static_cast<id_t>(pid), 10);
    }

    impl_->pid = pid;
    // Spawn parent-death guardian AFTER target child so target cannot inherit the guard pipe write FD.
    if (opts.killOnParentExit) {
        impl_->startParentDeathGuardian(pid);
    }
    if (opts.applyLlamaEnv) {
        std::string portStr = extractPortArg(opts.args);
        if (!portStr.empty()) {
            std::string pf = getAppCacheDirUtf8() + "/llama-server-" + portStr + ".pid";
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(pf).parent_path(), ec);
            std::ofstream f(pf, std::ios::binary | std::ios::trunc);
            if (f.is_open()) {
                f << pid << "\n" << resolvedExe << "\n";
                impl_->pidFilePath = std::move(pf);
            }
        }
    }
    return true;
}

bool ManagedProcess::isAlive() const {
    if (!impl_ || impl_->pid <= 0) return false;
    int status = 0;
    pid_t r = waitpid(impl_->pid, &status, WNOHANG);
    if (r == 0) return true;
    if (r == impl_->pid || (r < 0 && errno == ECHILD)) {
        impl_->pid = -1;
        impl_->cleanupGuardian();
        impl_->removePidFile();
        return false;
    }
    return false;
}

uint32_t ManagedProcess::processId() const {
    return isAlive() ? static_cast<uint32_t>(impl_->pid) : 0u;
}

bool ManagedProcess::tryLowerGpuPriority() const {
    // Metal manages GPU scheduling priority automatically on macOS.
    return true;
}

void ManagedProcess::terminate(uint32_t waitMs) {
    if (!impl_) return;
    if (impl_->pid > 0) {
        pid_t pid = impl_->pid;
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);

        const uint64_t deadline = monotonicMs() + waitMs;
        int status = 0;
        bool reaped = false;
        while (monotonicMs() < deadline) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid || (r < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            sleepMs(20);
        }
        if (!reaped) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
        impl_->pid = -1;
    }
    impl_->cleanupGuardian();
    impl_->removePidFile();
}

bool runProcessWait(const std::string& exePathUtf8,
                    const std::vector<std::string>& args,
                    const std::string& /*workingDirUtf8*/,
                    const std::atomic<bool>* cancelFlag,
                    std::string& outError) {
    std::vector<std::string> storage;
    std::vector<char*> argv = buildArgv(exePathUtf8, args, storage);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, exePathUtf8.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0 || pid <= 0) {
        outError = "Failed to launch " + exePathUtf8 + " (errno " + std::to_string(rc) + ")";
        return false;
    }

    int status = 0;
    while (true) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0 && errno != EINTR) {
            outError = "waitpid failed";
            return false;
        }
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            outError = "Cancelled";
            return false;
        }
        sleepMs(50);
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        outError = "Process failed (exit code " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1) + ")";
        return false;
    }
    return true;
}

bool runProcessCaptureOutput(const std::string& exePathUtf8,
                             const std::vector<std::string>& args,
                             int timeoutMs,
                             const std::atomic<bool>* cancelFlag,
                             std::string& outText,
                             bool applyLlamaEnv) {
    outText.clear();
    std::string resolvedExe = resolveMacExecutableFallback(exePathUtf8);
    struct stat st{};
    if (resolvedExe.empty() || stat(resolvedExe.c_str(), &st) != 0) return false;

    int pipefd[2]{ -1, -1 };
    if (pipe(pipefd) != 0) return false;
    fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);

    std::vector<std::string> storage;
    std::vector<char*> argv = buildArgv(resolvedExe, args, storage);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipefd[1]);

    std::vector<std::string> envStorage;
    std::vector<char*> envp;
    char** spawnEnv = environ;
    if (applyLlamaEnv) {
        envp = buildLlamaChildEnv(args, resolvedExe, envStorage);
        spawnEnv = envp.data();
    }

    pid_t pid = -1;
    int rc = posix_spawn(&pid, resolvedExe.c_str(), &actions, nullptr, argv.data(), spawnEnv);
    posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);
    if (rc != 0 || pid <= 0) {
        close(pipefd[0]);
        return false;
    }

    setpriority(PRIO_PROCESS, static_cast<id_t>(pid), 10);

    auto drainPipe = [&]() {
        char buf[1024];
        while (outText.size() <= 32768) {
            ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n > 0) outText.append(buf, static_cast<size_t>(n));
            else break;
        }
    };

    const uint64_t deadline = monotonicMs() + static_cast<uint64_t>(std::max(300, timeoutMs));
    bool exited = false;
    int status = 0;
    while (monotonicMs() < deadline && outText.size() <= 32768) {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfd{ pipefd[0], POLLIN, 0 };
        if (poll(&pfd, 1, 25) > 0) {
            drainPipe();
        }
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            exited = true;
            drainPipe();
            break;
        }
    }

    if (!exited) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    close(pipefd[0]);
    return !outText.empty();
}

bool extractTarArchive(const std::string& archivePathUtf8,
                       const std::string& destDirUtf8,
                       const std::atomic<bool>* cancelFlag,
                       std::string& outError) {
    return runProcessWait("/usr/bin/tar", { "-xf", archivePathUtf8, "-C", destDirUtf8 },
                          destDirUtf8, cancelFlag, outError);
}

bool launchDetachedSelfUpdate(const std::string& stagedDirUtf8,
                              const std::string& installTargetUtf8,
                              const std::string& relaunchPathUtf8,
                              std::string& outError,
                              int64_t waitForPid) {
    outError.clear();
    std::error_code ec;
    std::filesystem::path scriptDir = std::filesystem::path(getAppCacheDirUtf8()) / "updates";
    std::filesystem::create_directories(scriptDir, ec);
    std::filesystem::path scriptPath = scriptDir / "apply_update.sh";

    static constexpr const char* kShScript =
        "#!/bin/sh\n"
        "PARENT_PID=\"$1\"\n"
        "STAGED_DIR=\"$2\"\n"
        "TARGET=\"$3\"\n"
        "RELAUNCH=\"$4\"\n"
        "USER_DATA=\"$5\"\n"
        "if [ \"$PARENT_PID\" -gt 0 ] 2>/dev/null; then\n"
        "  i=0\n"
        "  while [ $i -lt 120 ]; do\n"
        "    kill -0 \"$PARENT_PID\" 2>/dev/null || break\n"
        "    sleep 0.15\n"
        "    i=$((i + 1))\n"
        "  done\n"
        "  sleep 0.25\n"
        "fi\n"
        "APPLIED=0\n"
        "case \"$TARGET\" in\n"
        "  *.app)\n"
        "    NEW_APP=\"$STAGED_DIR/HoverDict.app\"\n"
        "    if [ -d \"$NEW_APP\" ]; then\n"
        "      if [ -d \"$TARGET/Contents/Resources/runtime\" ] && [ ! -e \"$USER_DATA/runtime/llama-server\" ]; then\n"
        "        mkdir -p \"$USER_DATA\"\n"
        "        cp -R \"$TARGET/Contents/Resources/runtime\" \"$USER_DATA/runtime\" 2>/dev/null || true\n"
        "      fi\n"
        "      BAK=\"${TARGET}.update_bak\"\n"
        "      rm -rf \"$BAK\" 2>/dev/null || true\n"
        "      if mv \"$TARGET\" \"$BAK\"; then\n"
        "        if mv \"$NEW_APP\" \"$TARGET\"; then\n"
        "          xattr -dr com.apple.quarantine \"$TARGET\" 2>/dev/null || true\n"
        "          rm -rf \"$BAK\" 2>/dev/null || true\n"
        "          APPLIED=1\n"
        "        else\n"
        "          mv \"$BAK\" \"$TARGET\" 2>/dev/null || true\n"
        "        fi\n"
        "      fi\n"
        "    fi\n"
        "    open -n \"$TARGET\" --args --show 2>/dev/null || open \"$TARGET\" 2>/dev/null || true\n"
        "    ;;\n"
        "  *)\n"
        "    if [ -f \"$STAGED_DIR/HoverDict\" ]; then\n"
        "      rm -f \"$TARGET/HoverDict\" 2>/dev/null || true\n"
        "      cp -f \"$STAGED_DIR/HoverDict\" \"$TARGET/HoverDict\" && chmod +x \"$TARGET/HoverDict\" && APPLIED=1\n"
        "    fi\n"
        "    [ -x \"$RELAUNCH\" ] && \"$RELAUNCH\" --show >/dev/null 2>&1 &\n"
        "    ;;\n"
        "esac\n"
        "if [ \"$APPLIED\" -eq 1 ]; then\n"
        "  rm -rf \"$STAGED_DIR\" 2>/dev/null || true\n"
        "fi\n"
        "rm -f \"$0\" 2>/dev/null || true\n";

    {
        std::ofstream ofs(scriptPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            outError = "Failed to write macOS update script";
            return false;
        }
        ofs << kShScript;
        if (!ofs.good()) {
            outError = "Failed to flush macOS update script";
            return false;
        }
    }
    chmod(scriptPath.c_str(), 0700);

    const uint32_t pidToWait = (waitForPid < 0) ? currentProcessId() : static_cast<uint32_t>(waitForPid);
    std::vector<std::string> storage;
    std::vector<char*> argv = buildArgv("/bin/sh", {
        scriptPath.string(),
        std::to_string(pidToWait),
        stagedDirUtf8,
        installTargetUtf8,
        relaunchPathUtf8,
        getUserDataDirUtf8()
    }, storage);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    int rc = posix_spawn(&pid, "/bin/sh", &actions, &attr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc != 0 || pid <= 0) {
        outError = "Failed to spawn updater helper (errno " + std::to_string(rc) + ")";
        return false;
    }
    return true;
}

bool tryRunSelfUpdateHelperIfRequested(int& outExitCode) {
    outExitCode = 0;
    return false;
}

bool cleanupSelfUpdateArtifacts() {
    std::error_code ec;
    std::filesystem::path scriptPath = std::filesystem::path(getAppCacheDirUtf8()) / "updates" / "apply_update.sh";
    std::filesystem::remove(scriptPath, ec);
    return true;
}

} // namespace platform
} // namespace hoverdict
