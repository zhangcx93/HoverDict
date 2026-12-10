#include "platform/process.h"
#include "ai/local_runtime.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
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

} // namespace

struct ManagedProcess::Impl {
    HANDLE job = nullptr;
    HANDLE proc = nullptr;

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
    while (WaitForSingleObject(pi.hProcess, 100) != WAIT_OBJECT_0) {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            outError = "Cancelled";
            return false;
        }
    }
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

bool launchDetachedSelfUpdate(const std::string& stagedDirUtf8,
                              const std::string& installTargetUtf8,
                              const std::string& relaunchPathUtf8,
                              std::string& outError) {
    outError.clear();
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path scriptDir = fsPathFromUtf8(getAppCacheDirUtf8()) / "updates";
    fs::create_directories(scriptDir, ec);
    fs::path scriptPath = scriptDir / "apply_update.ps1";

    static constexpr const char* kPsScript =
        "param(\n"
        "  [int]$ParentPid,\n"
        "  [string]$StagedDir,\n"
        "  [string]$TargetDir,\n"
        "  [string]$RelaunchExe\n"
        ")\n"
        "$ErrorActionPreference = 'Stop'\n"
        "$deadline = (Get-Date).AddSeconds(20)\n"
        "while ((Get-Date) -lt $deadline) {\n"
        "  if (-not (Get-Process -Id $ParentPid -ErrorAction SilentlyContinue)) { break }\n"
        "  Start-Sleep -Milliseconds 150\n"
        "}\n"
        "Start-Sleep -Milliseconds 250\n"
        "$applied = $false\n"
        "$stagedFiles = Get-ChildItem -Path $StagedDir -Recurse -File\n"
        "$stagedRoot = (Resolve-Path $StagedDir).Path\n"
        "$backups = @()\n"
        "try {\n"
        "  foreach ($f in $stagedFiles) {\n"
        "    $rel = $f.FullName.Substring($stagedRoot.Length).TrimStart('\\', '/')\n"
        "    $dst = Join-Path $TargetDir $rel\n"
        "    $dstParent = Split-Path -Parent $dst\n"
        "    if (-not (Test-Path $dstParent)) { New-Item -ItemType Directory -Force -Path $dstParent | Out-Null }\n"
        "    $bak = $dst + '.update_bak'\n"
        "    $ok = $false\n"
        "    for ($i = 0; $i -lt 20; $i++) {\n"
        "      try {\n"
        "        if (Test-Path $bak) { Remove-Item $bak -Force -ErrorAction SilentlyContinue }\n"
        "        if (Test-Path $dst) { Move-Item -LiteralPath $dst -Destination $bak -Force }\n"
        "        Copy-Item -LiteralPath $f.FullName -Destination $dst -Force\n"
        "        $backups += ,@($dst, $bak)\n"
        "        $ok = $true\n"
        "        break\n"
        "      } catch {\n"
        "        Start-Sleep -Milliseconds 300\n"
        "      }\n"
        "    }\n"
        "    if (-not $ok) { throw ('Failed replacing ' + $dst) }\n"
        "  }\n"
        "  $applied = $true\n"
        "  foreach ($pair in $backups) {\n"
        "    if (Test-Path $pair[1]) { Remove-Item -LiteralPath $pair[1] -Force -ErrorAction SilentlyContinue }\n"
        "  }\n"
        "} catch {\n"
        "  foreach ($pair in $backups) {\n"
        "    if (Test-Path $pair[1]) {\n"
        "      Move-Item -LiteralPath $pair[1] -Destination $pair[0] -Force -ErrorAction SilentlyContinue\n"
        "    }\n"
        "  }\n"
        "}\n"
        "if (Test-Path $RelaunchExe) {\n"
        "  Start-Process -FilePath $RelaunchExe -ArgumentList '--show' -WorkingDirectory $TargetDir\n"
        "}\n"
        "if ($applied) {\n"
        "  Remove-Item -LiteralPath $StagedDir -Recurse -Force -ErrorAction SilentlyContinue\n"
        "}\n"
        "Remove-Item -LiteralPath $MyInvocation.MyCommand.Path -Force -ErrorAction SilentlyContinue\n";

    {
        std::ofstream ofs(scriptPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            outError = "Failed to write Windows update script";
            return false;
        }
        // UTF-8 BOM ensures PowerShell 5.1 parses non-ASCII script/path content cleanly.
        const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
        ofs.write(reinterpret_cast<const char*>(bom), 3);
        ofs << kPsScript;
        if (!ofs.good()) {
            outError = "Failed to flush Windows update script";
            return false;
        }
    }

    std::vector<std::string> args = {
        "-NoProfile", "-NonInteractive", "-WindowStyle", "Hidden",
        "-ExecutionPolicy", "Bypass",
        "-File", pathToUtf8(scriptPath),
        "-ParentPid", std::to_string(currentProcessId()),
        "-StagedDir", stagedDirUtf8,
        "-TargetDir", installTargetUtf8,
        "-RelaunchExe", relaunchPathUtf8
    };
    std::wstring cmd = buildCommandLineW("powershell.exe", args);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, flags,
                        nullptr, nullptr, &si, &pi)) {
        outError = "Failed to launch updater helper (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

} // namespace platform
} // namespace hoverdict
