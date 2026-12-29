#include "platform/process.h"
#include "ai/local_runtime.h"
#include "common/cancel_signal.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <utility>
#include <vector>

namespace hoverdict {

std::vector<wchar_t> buildManagedLlamaEnvBlock(const std::vector<std::wstring>& baseEntries) {
    constexpr wchar_t kKey[] = L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM";
    constexpr size_t kKeyLen = 35;

    std::vector<std::wstring> entries;
    entries.reserve(baseEntries.size() + 1);
    bool hasSetting = false;
    for (const auto& item : baseEntries) {
        if (item.empty()) continue;
        if (item.size() > kKeyLen && item[kKeyLen] == L'=' && _wcsnicmp(item.c_str(), kKey, kKeyLen) == 0) {
            hasSetting = true;
        }
        entries.push_back(item);
    }
    if (!hasSetting) entries.emplace_back(L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1");

    auto envKey = [](const std::wstring& s) {
        size_t pos = s.find(L'=', s.size() > 1 && s[0] == L'=' ? 1 : 0);
        return (pos == std::wstring::npos) ? s : s.substr(0, pos);
    };
    std::stable_sort(entries.begin(), entries.end(), [&](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(envKey(a).c_str(), envKey(b).c_str()) < 0;
    });

    std::vector<wchar_t> block;
    size_t totalChars = 1;
    for (const auto& e : entries) totalChars += e.size() + 1;
    block.reserve(std::max<size_t>(2, totalChars));
    for (const auto& e : entries) {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(L'\0');
    }
    if (block.empty()) block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

namespace platform {

void cleanupOrphanedManagedProcesses(const std::string&) {
    // Windows Job Objects with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE guarantee zero orphaned children.
}

namespace {

std::vector<wchar_t> buildCurrentManagedLlamaEnvBlockWin() {
    std::vector<std::wstring> entries;
    if (LPWCH raw = GetEnvironmentStringsW()) {
        for (const wchar_t* p = raw; *p != L'\0'; ) {
            std::wstring item(p);
            p += item.size() + 1;
            if (!item.empty()) entries.push_back(std::move(item));
        }
        FreeEnvironmentStringsW(raw);
    }
    return buildManagedLlamaEnvBlock(entries);
}

std::wstring quoteWinArg(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    if (arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out;
    out.push_back(L'"');
    for (auto it = arg.begin(); ; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') { ++it; ++backslashes; }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        } else if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}

std::wstring buildCommandLineW(const std::string& exeUtf8, const std::vector<std::string>& args) {
    std::wstring cmd = L"\"" + utf8ToWide(exeUtf8) + L"\"";
    for (const auto& a : args) {
        cmd.push_back(L' ');
        cmd += quoteWinArg(utf8ToWide(a));
    }
    return cmd;
}

bool tryLowerWinGpuPriority(HANDLE hProcess) {
    if (!hProcess) return false;
    using FnSetGpuPrio = LONG(WINAPI*)(HANDLE, int);
    static FnSetGpuPrio fn = []() -> FnSetGpuPrio {
        HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
        return gdi ? reinterpret_cast<FnSetGpuPrio>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"))
                   : nullptr;
    }();
    return fn && fn(hProcess, 1) == 0;
}

std::mutex& unexpectedExitHandlerMutex() {
    static auto* mu = new std::mutex();
    return *mu;
}

std::function<void(uint32_t)>& unexpectedExitHandlerStorage() {
    static auto* fn = new std::function<void(uint32_t)>();
    return *fn;
}

void notifyUnexpectedManagedProcessExit(uint32_t pid) {
    std::function<void(uint32_t)> cb;
    {
        std::lock_guard<std::mutex> lk(unexpectedExitHandlerMutex());
        cb = unexpectedExitHandlerStorage();
    }
    if (cb) cb(pid);
}

struct ProcessExitWatchCtx {
    std::atomic<bool> intentionalStop{ false };
    uint32_t pid = 0;
};

void CALLBACK onManagedProcessExitedStatic(PVOID lpParameter, BOOLEAN /*TimerOrWaitFired*/) {
    auto* ctx = static_cast<ProcessExitWatchCtx*>(lpParameter);
    if (!ctx) return;
    if (!ctx->intentionalStop.load(std::memory_order_acquire)) {
        notifyUnexpectedManagedProcessExit(ctx->pid);
    }
}

} // namespace

void setWin32ManagedProcessUnexpectedExitHandler(std::function<void(uint32_t pid)> handler) {
    std::lock_guard<std::mutex> lk(unexpectedExitHandlerMutex());
    unexpectedExitHandlerStorage() = std::move(handler);
}

struct ManagedProcess::Impl {
    HANDLE job = nullptr;
    HANDLE proc = nullptr;
    HANDLE waitHandle = nullptr;
    std::unique_ptr<ProcessExitWatchCtx> watchCtx;

    void ensureJob() {
        if (job) return;
        job = CreateJobObjectW(nullptr, nullptr);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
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

    if (opts.killOnParentExit) impl_->ensureJob();

    std::wstring cmd = buildCommandLineW(opts.exePathUtf8, opts.args);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    std::wstring workDirW = utf8ToWide(opts.workingDirUtf8);
    if (workDirW.empty()) {
        workDirW = utf8ToWide(opts.exePathUtf8);
        size_t slash = workDirW.find_last_of(L"\\/");
        if (slash != std::wstring::npos) workDirW.resize(slash);
        else workDirW.clear();
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
    if (opts.lowPriority) flags |= BELOW_NORMAL_PRIORITY_CLASS;

    std::vector<wchar_t> envBlock;
    void* envPtr = nullptr;
    if (opts.applyLlamaEnv) {
        envBlock = buildCurrentManagedLlamaEnvBlockWin();
        envPtr = envBlock.data();
        flags |= CREATE_UNICODE_ENVIRONMENT;
    }

    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, flags,
                        envPtr, workDirW.empty() ? nullptr : workDirW.c_str(), &si, &pi)) {
        outError = "Failed to launch process (" + std::to_string(GetLastError()) + ")";
        return false;
    }

    if (impl_->job) AssignProcessToJobObject(impl_->job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    impl_->proc = pi.hProcess;

    auto ctx = std::make_unique<ProcessExitWatchCtx>();
    ctx->pid = static_cast<uint32_t>(pi.dwProcessId);
    HANDLE wh = nullptr;
    if (RegisterWaitForSingleObject(&wh, pi.hProcess, onManagedProcessExitedStatic,
                                    ctx.get(), INFINITE, WT_EXECUTEONLYONCE)) {
        impl_->waitHandle = wh;
        impl_->watchCtx = std::move(ctx);
    }
    return true;
}

bool ManagedProcess::isAlive() const {
    if (!impl_ || !impl_->proc) return false;
    DWORD code = 0;
    return GetExitCodeProcess(impl_->proc, &code) && code == STILL_ACTIVE;
}

uint32_t ManagedProcess::processId() const {
    return isAlive() ? static_cast<uint32_t>(GetProcessId(impl_->proc)) : 0u;
}

bool ManagedProcess::tryLowerGpuPriority() const {
    return (impl_ && impl_->proc) ? tryLowerWinGpuPriority(impl_->proc) : false;
}

void ManagedProcess::terminate(uint32_t waitMs) {
    if (!impl_) return;
    if (impl_->watchCtx) {
        impl_->watchCtx->intentionalStop.store(true, std::memory_order_release);
    }
    if (impl_->waitHandle) {
        UnregisterWaitEx(impl_->waitHandle, INVALID_HANDLE_VALUE);
        impl_->waitHandle = nullptr;
    }
    impl_->watchCtx.reset();
    if (impl_->proc) {
        TerminateProcess(impl_->proc, 0);
        WaitForSingleObject(impl_->proc, waitMs);
        CloseHandle(impl_->proc);
        impl_->proc = nullptr;
    }
    if (impl_->job) {
        CloseHandle(impl_->job);
        impl_->job = nullptr;
    }
}

bool runProcessWait(const std::string& exePathUtf8,
                    const std::vector<std::string>& args,
                    const std::string& workingDirUtf8,
                    const std::atomic<bool>* cancelFlag,
                    std::string& outError) {
    std::wstring cmd = buildCommandLineW(exePathUtf8, args);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    std::wstring workDirW = utf8ToWide(workingDirUtf8);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr,
                        workDirW.empty() ? nullptr : workDirW.c_str(), &si, &pi)) {
        outError = "Failed to launch " + exePathUtf8 + " (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    HANDLE cancelEv = cancelFlag ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr;
    ScopedCancelWatch watch(cancelFlag, [cancelEv]() {
        if (cancelEv) SetEvent(cancelEv);
    });
    const DWORD waitSlice = cancelFlag ? 100u : INFINITE;
    while (true) {
        HANDLE handles[2] = { pi.hProcess, cancelEv };
        const DWORD cnt = (cancelFlag && cancelEv) ? 2u : 1u;
        const DWORD rc = WaitForMultipleObjects(cnt, handles, FALSE, waitSlice);
        if (rc == WAIT_OBJECT_0) break;
        if (rc == WAIT_OBJECT_0 + 1 || (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
            watch.reset();
            if (cancelEv) CloseHandle(cancelEv);
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            outError = "Cancelled";
            return false;
        }
    }
    watch.reset();
    if (cancelEv) CloseHandle(cancelEv);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitCode != 0) {
        outError = "Process failed (exit code " + std::to_string(exitCode) + ")";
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
    std::wstring exeW = utf8ToWide(exePathUtf8);
    if (exeW.empty() || GetFileAttributesW(exeW.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return false;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = si.hStdError = writePipe;

    std::wstring cmd = buildCommandLineW(exePathUtf8, args);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    std::wstring workDir = exeW;
    size_t slash = workDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) workDir.resize(slash);

    DWORD flags = CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS;
    std::vector<wchar_t> envBlock;
    void* envPtr = nullptr;
    if (applyLlamaEnv) {
        envBlock = buildCurrentManagedLlamaEnvBlockWin();
        envPtr = envBlock.data();
        flags |= CREATE_UNICODE_ENVIRONMENT;
    }

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE, flags,
                             envPtr, workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
    CloseHandle(writePipe);
    if (!ok) {
        CloseHandle(readPipe);
        return false;
    }

    auto drainPipe = [&]() {
        char buf[1024];
        DWORD avail = 0;
        while (outText.size() <= 32768 && PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD rd = 0;
            if (!ReadFile(readPipe, buf, std::min<DWORD>(avail, sizeof(buf)), &rd, nullptr) || rd == 0) break;
            outText.append(buf, rd);
        }
    };

    uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(std::max(300, timeoutMs));
    bool exited = false;
    while (GetTickCount64() < deadline && outText.size() <= 32768) {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            TerminateProcess(pi.hProcess, 0);
            break;
        }
        DWORD avail = 0;
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            drainPipe();
        } else if (WaitForSingleObject(pi.hProcess, 25) == WAIT_OBJECT_0) {
            exited = true;
            drainPipe();
            break;
        }
    }
    if (!exited) {
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 300);
    }
    CloseHandle(readPipe);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return !outText.empty();
}

bool extractTarArchive(const std::string& archivePathUtf8,
                       const std::string& destDirUtf8,
                       const std::atomic<bool>* cancelFlag,
                       std::string& outError) {
    return runProcessWait("tar.exe", { "-xf", archivePathUtf8, "-C", destDirUtf8 },
                          destDirUtf8, cancelFlag, outError);
}

bool cleanupSelfUpdateArtifacts() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path updDir = fsPathFromUtf8(getAppCacheDirUtf8()) / "updates";
    if (!fs::is_directory(updDir, ec)) return true;

    bool allClean = true;
    for (const auto& entry : fs::directory_iterator(updDir, ec)) {
        if (ec) break;
        std::error_code fEc;
        if (!entry.is_regular_file(fEc)) continue;
        std::string name = toLowerAscii(pathToUtf8(entry.path().filename()));
        const bool isHelperExe = (name.rfind("hoverdict_updater", 0) == 0 && name.size() > 4 &&
                                  name.compare(name.size() - 4, 4, ".exe") == 0);
        const bool isLegacyPs1 = (name == "apply_update.ps1");
        if (!isHelperExe && !isLegacyPs1) continue;

        if (!DeleteFileW(entry.path().c_str())) {
            DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                allClean = false;
            }
        }
    }
    return allClean;
}

bool tryRunSelfUpdateHelperIfRequested(int& outExitCode) {
    outExitCode = 0;
    const wchar_t* rawCmd = GetCommandLineW();
    if (!rawCmd || wcsstr(rawCmd, L"--apply-update") == nullptr) {
        return false;
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(rawCmd, &argc);
    if (!argv || argc < 2) {
        if (argv) LocalFree(argv);
        return false;
    }

    bool hasFlag = false;
    uint32_t parentPid = 0;
    std::wstring stagedW, targetW, relaunchW;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--apply-update") == 0) {
            hasFlag = true;
        } else if (wcscmp(argv[i], L"--pid") == 0 && i + 1 < argc) {
            parentPid = static_cast<uint32_t>(_wtoi64(argv[++i]));
        } else if (wcscmp(argv[i], L"--staged") == 0 && i + 1 < argc) {
            stagedW = argv[++i];
        } else if (wcscmp(argv[i], L"--target") == 0 && i + 1 < argc) {
            targetW = argv[++i];
        } else if (wcscmp(argv[i], L"--relaunch") == 0 && i + 1 < argc) {
            relaunchW = argv[++i];
        }
    }
    LocalFree(argv);
    if (!hasFlag) return false;

    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path updDir = fsPathFromUtf8(getAppCacheDirUtf8()) / "updates";
    fs::create_directories(updDir, ec);
    fs::path logPath = updDir / "update_apply.log";

    auto writeApplyError = [&](const std::string& msg) {
        std::ofstream ofs(logPath, std::ios::binary | std::ios::trunc);
        if (ofs.is_open()) ofs << msg << "\n";
    };

    if (parentPid > 0) {
        if (HANDLE hParent = OpenProcess(SYNCHRONIZE, FALSE, parentPid)) {
            WaitForSingleObject(hParent, 20000);
            CloseHandle(hParent);
        }
        Sleep(150);
    }

    bool applied = false;
    fs::path stagedPath(stagedW);
    fs::path targetPath(targetW);
    fs::path relaunchPath(relaunchW);
    std::vector<std::pair<fs::path, fs::path>> backups; // {dst, bak}

    if (stagedPath.empty() || targetPath.empty() || !fs::is_directory(stagedPath, ec)) {
        writeApplyError("Invalid staged or target directory");
    } else {
        std::vector<fs::path> stagedFiles;
        for (const auto& entry : fs::recursive_directory_iterator(stagedPath, ec)) {
            if (ec) break;
            std::error_code fEc;
            if (entry.is_regular_file(fEc)) {
                stagedFiles.push_back(entry.path());
            }
        }

        if (stagedFiles.empty()) {
            writeApplyError("No staged update files found in " + pathToUtf8(stagedPath));
        } else {
            bool allOk = true;
            std::string failMsg;
            for (const auto& srcFile : stagedFiles) {
                std::error_code relEc;
                fs::path rel = fs::relative(srcFile, stagedPath, relEc);
                if (relEc || rel.empty() || rel.is_absolute()) {
                    allOk = false;
                    failMsg = "Failed to compute relative path for " + pathToUtf8(srcFile);
                    break;
                }
                bool escapes = false;
                for (const auto& part : rel) {
                    if (part == L"..") { escapes = true; break; }
                }
                if (escapes) {
                    allOk = false;
                    failMsg = "Refusing staged path escaping target: " + pathToUtf8(rel);
                    break;
                }

                fs::path dstFile = targetPath / rel;
                fs::create_directories(dstFile.parent_path(), ec);
                fs::path bakFile = dstFile;
                bakFile += L".update_bak";

                bool replacedOne = false;
                DWORD lastErr = 0;
                for (int attempt = 0; attempt < 25; ++attempt) {
                    if (GetFileAttributesW(bakFile.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        DeleteFileW(bakFile.c_str());
                    }
                    bool movedOrig = false;
                    if (GetFileAttributesW(dstFile.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        if (!MoveFileExW(dstFile.c_str(), bakFile.c_str(),
                                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                            lastErr = GetLastError();
                            Sleep(200);
                            continue;
                        }
                        movedOrig = true;
                    }
                    if (CopyFileW(srcFile.c_str(), dstFile.c_str(), FALSE)) {
                        backups.emplace_back(dstFile, movedOrig ? bakFile : fs::path{});
                        replacedOne = true;
                        break;
                    }
                    lastErr = GetLastError();
                    if (movedOrig) {
                        MoveFileExW(bakFile.c_str(), dstFile.c_str(), MOVEFILE_REPLACE_EXISTING);
                    }
                    Sleep(200);
                }

                if (!replacedOne) {
                    allOk = false;
                    failMsg = "Failed replacing " + pathToUtf8(dstFile) +
                              " (Win32 error " + std::to_string(lastErr) + ")";
                    break;
                }
            }

            if (allOk) {
                applied = true;
                for (const auto& pair : backups) {
                    if (!pair.second.empty()) DeleteFileW(pair.second.c_str());
                }
                DeleteFileW(logPath.c_str());
            } else {
                writeApplyError(failMsg);
                for (const auto& pair : backups) {
                    if (!pair.second.empty()) {
                        MoveFileExW(pair.second.c_str(), pair.first.c_str(), MOVEFILE_REPLACE_EXISTING);
                    } else {
                        DeleteFileW(pair.first.c_str());
                    }
                }
            }
        }
    }

    if (applied) {
        fs::remove_all(stagedPath, ec);
        fs::path verDir = stagedPath.parent_path();
        if (!verDir.empty() && fs::is_directory(verDir, ec) && fs::is_empty(verDir, ec)) {
            fs::remove(verDir, ec);
        }
    }

    if (!relaunchPath.empty() && fs::is_regular_file(relaunchPath, ec)) {
        std::wstring relaunchCmd = L"\"" + relaunchPath.wstring() + L"\" --show";
        std::wstring workDir = targetPath.wstring();
        for (int attempt = 0; attempt < 10; ++attempt) {
            std::vector<wchar_t> cmdBuf(relaunchCmd.begin(), relaunchCmd.end());
            cmdBuf.push_back(L'\0');
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_SHOWNORMAL;
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(relaunchPath.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                               CREATE_NEW_PROCESS_GROUP, nullptr,
                               workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                break;
            }
            Sleep(250);
        }
    }

    outExitCode = applied ? 0 : 1;
    return true;
}

bool launchDetachedSelfUpdate(const std::string& stagedDirUtf8,
                              const std::string& installTargetUtf8,
                              const std::string& relaunchPathUtf8,
                              std::string& outError,
                              int64_t waitForPid) {
    outError.clear();
    cleanupSelfUpdateArtifacts();

    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path updDir = fsPathFromUtf8(getAppCacheDirUtf8()) / "updates";
    fs::create_directories(updDir, ec);

    std::wstring selfExeW = utf8ToWide(getCurrentExePathUtf8());
    if (selfExeW.empty() || GetFileAttributesW(selfExeW.c_str()) == INVALID_FILE_ATTRIBUTES) {
        outError = "Failed to locate current executable";
        return false;
    }

    fs::path helperPath = updDir / ("HoverDict_updater_" + std::to_string(currentProcessId()) + ".exe");
    if (!CopyFileW(selfExeW.c_str(), helperPath.c_str(), FALSE)) {
        outError = "Failed to stage native updater helper (error " + std::to_string(GetLastError()) + ")";
        return false;
    }

    const uint32_t pidToWait = (waitForPid < 0) ? currentProcessId() : static_cast<uint32_t>(waitForPid);
    std::vector<std::string> args = {
        "--apply-update",
        "--pid", std::to_string(pidToWait),
        "--staged", stagedDirUtf8,
        "--target", installTargetUtf8,
        "--relaunch", relaunchPathUtf8
    };
    std::wstring cmd = buildCommandLineW(pathToUtf8(helperPath), args);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    // HoverDict.exe is a native Windows GUI-subsystem binary, so spawning this copied helper
    // never allocates a console or flashes a black window (no PowerShell / cmd.exe needed).
    // CREATE_NO_WINDOW additionally keeps console-subsystem test binaries completely silent.
    DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    if (!CreateProcessW(helperPath.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE, flags,
                        nullptr, updDir.c_str(), &si, &pi)) {
        outError = "Failed to launch native updater helper (error " + std::to_string(GetLastError()) + ")";
        DeleteFileW(helperPath.c_str());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool tryRelaunchCurrentProcessElevated(const std::wstring& extraArgs) {
    std::wstring selfExeW = utf8ToWide(getCurrentExePathUtf8());
    if (selfExeW.empty() || GetFileAttributesW(selfExeW.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    std::wstring workDirW = utf8ToWide(getExeDirUtf8());
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = selfExeW.c_str();
    sei.lpParameters = extraArgs.empty() ? nullptr : extraArgs.c_str();
    sei.lpDirectory = workDirW.empty() ? nullptr : workDirW.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

} // namespace platform
} // namespace hoverdict
