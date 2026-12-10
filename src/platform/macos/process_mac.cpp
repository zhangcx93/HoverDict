#include "platform/process.h"
#include "platform/platform.h"

#include <errno.h>
#include <fcntl.h>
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
#include <vector>

extern char** environ;

namespace hoverdict {
namespace platform {

namespace {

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

} // namespace

struct ManagedProcess::Impl {
    pid_t pid = -1;
};

ManagedProcess::ManagedProcess() : impl_(std::make_unique<Impl>()) {}
ManagedProcess::~ManagedProcess() { terminate(); }

bool ManagedProcess::start(const ProcessLaunchOptions& opts, std::string& outError) {
    terminate();
    if (opts.exePathUtf8.empty()) {
        outError = "Empty executable path";
        return false;
    }

    std::vector<std::string> storage;
    std::vector<char*> argv = buildArgv(opts.exePathUtf8, opts.args, storage);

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
    int rc = posix_spawn(&pid, opts.exePathUtf8.c_str(), &actions, &attr, argv.data(), environ);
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
    return true;
}

bool ManagedProcess::isAlive() const {
    if (!impl_ || impl_->pid <= 0) return false;
    int status = 0;
    pid_t r = waitpid(impl_->pid, &status, WNOHANG);
    if (r == 0) return true;
    if (r == impl_->pid) {
        impl_->pid = -1;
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
    if (!impl_ || impl_->pid <= 0) return;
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
                             bool /*applyLlamaEnv*/) {
    outText.clear();
    struct stat st{};
    if (exePathUtf8.empty() || stat(exePathUtf8.c_str(), &st) != 0) return false;

    int pipefd[2]{ -1, -1 };
    if (pipe(pipefd) != 0) return false;
    fcntl(pipefd[0], F_SETFL, O_NONBLOCK);

    std::vector<std::string> storage;
    std::vector<char*> argv = buildArgv(exePathUtf8, args, storage);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipefd[1]);

    pid_t pid = -1;
    int rc = posix_spawn(&pid, exePathUtf8.c_str(), &actions, nullptr, argv.data(), environ);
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

} // namespace platform
} // namespace hoverdict
