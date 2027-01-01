#include "test_harness.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <unordered_set>
#include <vector>

using namespace hoverdict;

namespace {

bool isIdentChar(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_';
}

bool hasLiteralPrefixBefore(const std::string& src, size_t idx) {
    if (idx == 0 || !isIdentChar(src[idx - 1])) return true;
    const char p1 = src[idx - 1];
    if ((p1 == 'L' || p1 == 'u' || p1 == 'U') && (idx == 1 || !isIdentChar(src[idx - 2]))) return true;
    return idx >= 2 && src[idx - 2] == 'u' && p1 == '8' && (idx == 2 || !isIdentChar(src[idx - 3]));
}

// Line-count & leading-indentation preserving C++ comment (+ optional char/string/raw-string) stripper.
// When `stripLiterals` is true, blanks regular literals to spaces while preserving `#include "..."` header-names.
std::string stripCppSource(const std::string& src, bool stripLiterals) {
    std::string out;
    out.reserve(src.size());
    bool inLine = false, inBlock = false, inStr = false, inChar = false, inRaw = false;
    bool lineSawNonWs = false, lineIsInclude = false;
    std::string rawEnd;

    for (size_t i = 0; i < src.size(); ++i) {
        if (i == 0 && src.size() >= 3 && src.compare(0, 3, "\xEF\xBB\xBF") == 0) {
            i = 2;
            continue;
        }
        const char c = src[i], n = (i + 1 < src.size()) ? src[i + 1] : '\0';
        if (c == '\n') {
            inLine = inStr = inChar = lineSawNonWs = lineIsInclude = false;
            out.push_back('\n');
            continue;
        }
        if (inLine) { out.push_back(' '); continue; }
        if (inBlock) {
            if (c == '*' && n == '/') { inBlock = false; out.append("  "); ++i; } else out.push_back(' ');
            continue;
        }
        if (inRaw) {
            if (!rawEnd.empty() && i + rawEnd.size() <= src.size() && src.compare(i, rawEnd.size(), rawEnd) == 0) {
                out.append(stripLiterals ? std::string(rawEnd.size(), ' ') : rawEnd);
                i += rawEnd.size() - 1; inRaw = false;
            } else out.push_back(stripLiterals ? ' ' : c);
            continue;
        }
        if (inStr) {
            if (c == '\\' && i + 1 < src.size()) {
                out.push_back(stripLiterals ? ' ' : c); ++i;
                out.push_back((src[i] == '\n' || !stripLiterals) ? src[i] : ' ');
                if (src[i] == '\n') lineSawNonWs = lineIsInclude = false;
            } else { if (c == '"') inStr = false; out.push_back(stripLiterals ? ' ' : c); }
            continue;
        }
        if (inChar) {
            if (c == '\\' && i + 1 < src.size() && src[i + 1] != '\n') {
                if (stripLiterals) out.append("  "); else { out.push_back(c); out.push_back(src[i + 1]); }
                ++i;
            } else { if (c == '\'') inChar = false; out.push_back(stripLiterals ? ' ' : c); }
            continue;
        }
        if (c == '/' && n == '/') { inLine = true; out.append("  "); ++i; continue; }
        if (c == '/' && n == '*') { inBlock = true; out.append("  "); ++i; continue; }

        if (!lineSawNonWs && c != ' ' && c != '\t' && c != '\r') {
            lineSawNonWs = true;
            if (c == '#') {
                size_t p = i + 1;
                while (p < src.size() && (src[p] == ' ' || src[p] == '\t')) ++p;
                if (p + 7 <= src.size() && src.compare(p, 7, "include") == 0 &&
                    (p + 7 == src.size() || !isIdentChar(src[p + 7]))) lineIsInclude = true;
            }
        }
        if (c == 'R' && n == '"' && hasLiteralPrefixBefore(src, i)) {
            size_t p = i + 2;
            bool bad = false;
            while (p < src.size() && src[p] != '(' && (p - (i + 2)) <= 16) {
                const char dc = src[p];
                if (dc == ' ' || dc == '\t' || dc == '\r' || dc == '\n' || dc == ')' || dc == '\\') { bad = true; break; }
                ++p;
            }
            if (!bad && p < src.size() && src[p] == '(') {
                rawEnd = ")" + src.substr(i + 2, p - (i + 2)) + "\"";
                if (stripLiterals) out.append(p - i + 1, ' '); else out.append(src, i, p - i + 1);
                i = p; inRaw = true;
                continue;
            }
        }
        if (c == '"' && !(stripLiterals && lineIsInclude)) {
            inStr = true; out.push_back(stripLiterals ? ' ' : c); continue;
        }
        if (c == '\'' && hasLiteralPrefixBefore(src, i)) {
            inChar = true; out.push_back(stripLiterals ? ' ' : c); continue;
        }
        out.push_back(c == '\r' ? ' ' : c);
    }
    return out;
}

std::string stripCppComments(const std::string& src) { return stripCppSource(src, false); }
std::string stripCppCommentsAndLiterals(const std::string& src) { return stripCppSource(src, true); }
void collectSourceFilesRecursive(
    const std::filesystem::path& dir, std::vector<std::filesystem::path>& out,
    bool skipPlatformSubdirs = false, bool skipMacosDir = false, bool includeObjCpp = false) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        std::error_code tEc;
        if (entry.is_directory(tEc)) {
            const std::string name = toLowerAscii(pathToUtf8(entry.path().filename()));
            if (skipPlatformSubdirs && (name == "win" || name == "macos")) continue;
            if (skipMacosDir && name == "macos") continue;
            collectSourceFilesRecursive(entry.path(), out, skipPlatformSubdirs, skipMacosDir, includeObjCpp);
        } else if (entry.is_regular_file(tEc)) {
            const std::string ext = toLowerAscii(pathToUtf8(entry.path().extension()));
            if (ext == ".cpp" || ext == ".h" || (includeObjCpp && ext == ".mm")) out.push_back(entry.path());
        }
    }
}

std::string readFileUtf8(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    EXPECT_TRUE(f.good());
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

size_t countLinesUtf8(const std::string& raw) {
    size_t lines = 0;
    for (char c : raw) if (c == '\n') ++lines;
    if (!raw.empty() && raw.back() != '\n') ++lines;
    return lines;
}

void auditTestCppStructure(const std::filesystem::path& path, const std::string& code) {
    const std::string relName = pathToUtf8(path.filename());
    auto skipWs = [&](size_t& p, size_t& ln) {
        while (p < code.size() && (code[p] == ' ' || code[p] == '\t' || code[p] == '\n')) {
            if (code[p++] == '\n') ++ln;
        }
    };

    // Gate 4: Top-level `void test...(` function body size ceiling (<= 350 lines)
    size_t lineNo = 1;
    int braceDepth = 0;
    for (size_t i = 0; i < code.size(); ++i) {
        const char c = code[i];
        if (c == '\n') { ++lineNo; continue; }
        if (c == '{') { ++braceDepth; continue; }
        if (c == '}') { braceDepth = std::max(0, braceDepth - 1); continue; }
        if (braceDepth != 0 || c != 'v' || (i > 0 && isIdentChar(code[i - 1]))) continue;
        if (i + 4 >= code.size() || code.compare(i, 4, "void") != 0 || isIdentChar(code[i + 4])) continue;

        size_t p = i + 4, pLine = lineNo;
        skipWs(p, pLine);
        const size_t nameStart = p;
        while (p < code.size() && isIdentChar(code[p])) ++p;
        const std::string fnName = code.substr(nameStart, p - nameStart);
        if (fnName.rfind("test", 0) != 0) continue;

        skipWs(p, pLine);
        if (p >= code.size() || code[p] != '(') continue;
        ++p;
        for (int pd = 1; p < code.size() && pd > 0; ++p) {
            if (code[p] == '\n') ++pLine;
            else if (code[p] == '(') ++pd;
            else if (code[p] == ')') --pd;
        }
        skipWs(p, pLine);
        if (p >= code.size() || code[p] != '{') continue;

        const size_t startLine = pLine;
        ++p;
        for (int fd = 1; p < code.size() && fd > 0; ++p) {
            if (code[p] == '\n') ++pLine;
            else if (code[p] == '{') ++fd;
            else if (code[p] == '}') --fd;
        }
        const size_t spanLines = (pLine >= startLine) ? (pLine - startLine + 1) : 1;
        if (spanLines > 350) {
            std::cerr << "[FAIL] Test function size ceiling exceeded in " << relName
                      << ": " << fnName << "() spans " << spanLines << " lines (limit: 350)\n";
            ++gFailures;
        }
        i = p - 1;
        lineNo = pLine;
    }

    // Gate 5: Anti-pyramid multi-line brace depth (<= 8) & block-opening leading indent (<= 48 spaces)
    std::vector<size_t> openLineStack;
    size_t curLine = 1, maxDepth = 0, worstDepthLine = 1, maxOpenIndent = 0, worstIndentLine = 1;
    for (size_t lineStart = 0; lineStart <= code.size(); ++curLine) {
        size_t lineEnd = code.find('\n', lineStart);
        if (lineEnd == std::string::npos) lineEnd = code.size();
        size_t leadingSpaces = 0;
        for (size_t k = lineStart; k < lineEnd; ++k) {
            if (code[k] == ' ') ++leadingSpaces;
            else if (code[k] == '\t') leadingSpaces += 4;
            else break;
        }
        for (size_t k = lineStart; k < lineEnd; ++k) {
            if (code[k] == '{') openLineStack.push_back(curLine);
            else if (code[k] == '}' && !openLineStack.empty()) openLineStack.pop_back();
        }
        if (openLineStack.size() > maxDepth) { maxDepth = openLineStack.size(); worstDepthLine = curLine; }
        if (!openLineStack.empty() && openLineStack.back() == curLine && leadingSpaces > maxOpenIndent) {
            maxOpenIndent = leadingSpaces; worstIndentLine = curLine;
        }
        if (lineEnd == code.size()) break;
        lineStart = lineEnd + 1;
    }
    if (maxDepth > 8) {
        std::cerr << "[FAIL] Anti-pyramid brace depth exceeded in " << relName << ":" << worstDepthLine << " (" << maxDepth << " > 8)\n";
        ++gFailures;
    }
    if (maxOpenIndent > 48) {
        std::cerr << "[FAIL] Anti-pyramid block-opening indent exceeded in " << relName << ":" << worstIndentLine << " (" << maxOpenIndent << " > 48)\n";
        ++gFailures;
    }
}

} // namespace

void testNonBlockingUiSourceInvariants() {
    EXPECT_TRUE(stripCppComments("// D3D11CreateDevice\nint x = 1;").find("D3D11CreateDevice") == std::string::npos);
    EXPECT_TRUE(stripCppComments("/* Sleep(100); */\nint x = 1;").find("Sleep(") == std::string::npos);
    EXPECT_TRUE(stripCppComments("D3D11CreateDevice(nullptr);").find("D3D11CreateDevice") != std::string::npos);

#ifdef HOVERDICT_SOURCE_DIR
    const std::filesystem::path srcRoot = fsPathFromUtf8(std::string(HOVERDICT_SOURCE_DIR) + "/src");
#else
    const std::filesystem::path srcRoot = fsPathFromUtf8("src");
#endif
    std::vector<std::filesystem::path> uiWinFiles;
    collectSourceFilesRecursive(srcRoot / "ui" / "win", uiWinFiles);
    EXPECT_TRUE(uiWinFiles.size() >= 15);

    struct Rule { const char* token; const char* allowedFile; const char* reason; };
    const Rule winUiRules[] = {
        { "D2D1_RENDER_TARGET_TYPE_DEFAULT",  nullptr,            "GDI-backed UI render targets must use SOFTWARE via ui::createUiDCRenderTarget" },
        { "D2D1_RENDER_TARGET_TYPE_HARDWARE", nullptr,            "UI DC render targets must never create hardware D3D/DXGI devices on UI thread" },
        { "D3D11CreateDevice",                nullptr,            "D3D11 device creation is forbidden in src/ui/win/ (stalls UI/DWM during Vulkan load)" },
        { "CreateDCRenderTarget(",            "design_system.cpp","Route all UI DCRenderTarget creation through ui::createUiDCRenderTarget" },
        { "SetTimer(",                        nullptr,            "Direct SetTimer is forbidden in src/ui/win/; use platform::win32::WindowFrameDriver" },
        { "VsyncFramePacer",                  nullptr,            "Direct VsyncFramePacer is forbidden in src/ui/win/; use platform::win32::WindowFrameDriver" },
        { "WaitForSingleObject(",             nullptr,            "Synchronous WaitForSingleObject is forbidden in src/ui/win/" },
        { "Sleep(",                           nullptr,            "Synchronous Sleep is forbidden in src/ui/win/" },
        { "stopManagedLlama(",                nullptr,            "Managed llama-server shutdown must run off the UI thread" },
    };

    auto checkRules = [](const std::vector<std::filesystem::path>& fileList, const Rule* ruleArr, size_t ruleCnt, const char* domain) {
        for (const auto& path : fileList) {
            const std::string code = stripCppComments(readFileUtf8(path));
            const std::string baseName = pathToUtf8(path.filename());
            for (size_t ri = 0; ri < ruleCnt; ++ri) {
                const auto& r = ruleArr[ri];
                if (r.allowedFile && asciiCaseInsensitiveEquals(baseName, r.allowedFile)) continue;
                if (code.find(r.token) != std::string::npos) {
                    std::cerr << "[FAIL] " << domain << " invariant violated in " << baseName
                              << ": forbidden token '" << r.token << "' (" << r.reason << ")\n";
                    ++gFailures;
                }
            }
        }
    };
    checkRules(uiWinFiles, winUiRules, sizeof(winUiRules) / sizeof(winUiRules[0]), "Win32 UI non-blocking");

    // Zero short-timeout WaitForSingleObject(<50ms) polling loops in Win32 audio/HTTP backends
    std::vector<std::filesystem::path> winIoFiles;
    collectSourceFilesRecursive(srcRoot / "audio" / "win", winIoFiles);
    collectSourceFilesRecursive(srcRoot / "ai" / "win", winIoFiles);
    for (const auto& path : winIoFiles) {
        const std::string code = stripCppComments(readFileUtf8(path));
        const std::string baseName = pathToUtf8(path.filename());
        for (size_t pos = 0; (pos = code.find("WaitForSingleObject(", pos)) != std::string::npos; ) {
            pos += 20;
            int depth = 1, commaIdx = 0;
            std::string secondArg;
            for (size_t i = pos; i < code.size() && depth > 0; ++i) {
                const char c = code[i];
                if (c == '(') ++depth;
                else if (c == ')') --depth;
                else if (c == ',' && depth == 1) ++commaIdx;
                else if (depth == 1 && commaIdx == 1) secondArg.push_back(c);
            }
            const std::string trimmed = trimAscii(secondArg);
            if (!trimmed.empty() && std::isdigit(static_cast<unsigned char>(trimmed[0]))) {
                const long msVal = std::strtol(trimmed.c_str(), nullptr, 10);
                if (msVal > 0 && msVal < 50) {
                    std::cerr << "[FAIL] Event-driven kernel-wait invariant violated in " << baseName
                              << ": polling WaitForSingleObject timeout " << msVal << "ms (<50ms)\n";
                    ++gFailures;
                }
            }
        }
    }

    // Zero raw `cancel*->store(true` bypasses outside `cancel_signal.h` in async/UI/network layers
    const char* cancelCheckedDirs[] = { "ai", "audio", "caption", "app", "common", "ui" };
    std::vector<std::filesystem::path> cancelCheckedFiles;
    for (const char* d : cancelCheckedDirs) collectSourceFilesRecursive(srcRoot / d, cancelCheckedFiles, false, false, true);
    for (const auto& path : cancelCheckedFiles) {
        const std::string baseName = pathToUtf8(path.filename());
        if (asciiCaseInsensitiveEquals(baseName, "cancel_signal.h")) continue;
        const std::string code = stripCppCommentsAndLiterals(readFileUtf8(path));
        for (size_t pos = 0; (pos = code.find("->store(", pos)) != std::string::npos; pos += 8) {
            size_t argPos = pos + 8;
            while (argPos < code.size() && (code[argPos] == ' ' || code[argPos] == '\t')) ++argPos;
            if (code.compare(argPos, 4, "true") != 0 ||
                (argPos + 4 < code.size() && isIdentChar(code[argPos + 4]))) continue;
            size_t idEnd = pos;
            while (idEnd > 0 && (code[idEnd - 1] == ' ' || code[idEnd - 1] == '\t')) --idEnd;
            size_t idStart = idEnd;
            while (idStart > 0 && isIdentChar(code[idStart - 1])) --idStart;
            const std::string identLow = toLowerAscii(code.substr(idStart, idEnd - idStart));
            if (identLow.find("cancel") != std::string::npos) {
                std::cerr << "[FAIL] Structured cancellation invariant violated in " << baseName
                          << ": raw '" << code.substr(idStart, idEnd - idStart)
                          << "->store(true...)' bypasses signalCancel()\n";
                ++gFailures;
            }
        }
    }

    std::vector<std::filesystem::path> macUiFiles;
    collectSourceFilesRecursive(srcRoot / "ui" / "macos", macUiFiles, false, false, true);
    EXPECT_TRUE(macUiFiles.size() >= 8);
    const Rule macUiRules[] = {
        { "1.0 / 60.0",             nullptr, "Hardcoded 60Hz NSTimer caps are forbidden in src/ui/macos/; use macui::MacDisplayFramePacer" },
        { "1.0/60.0",               nullptr, "Hardcoded 60Hz NSTimer caps are forbidden in src/ui/macos/; use macui::MacDisplayFramePacer" },
        { "1.0f / 60.0f",           nullptr, "Hardcoded 60Hz timer caps are forbidden in src/ui/macos/; use macui::MacDisplayFramePacer" },
        { "0.016",                  nullptr, "Hardcoded ~16.6ms (60Hz) timer intervals are forbidden in src/ui/macos/; use macui::MacDisplayFramePacer" },
        { "showsBaselineSeparator", nullptr, "Deprecated NSToolbar.showsBaselineSeparator is forbidden; use window.titlebarSeparatorStyle" },
    };
    checkRules(macUiFiles, macUiRules, sizeof(macUiRules) / sizeof(macUiRules[0]), "macOS UI native-Hz");
    {
        const std::string mainWinMac = stripCppComments(readFileUtf8(srcRoot / "ui" / "macos" / "macos_main_window.mm"));
        if (mainWinMac.find("NSTrackingActiveAlways") != std::string::npos) {
            std::cerr << "[FAIL] macOS idle mouse invariant violated in macos_main_window.mm: use NSTrackingActiveInKeyWindow so unfocused Main Window does not wake on mouse move\n";
            ++gFailures;
        }
    }

    std::vector<std::filesystem::path> nonMacUiFiles;
    collectSourceFilesRecursive(srcRoot / "ui", nonMacUiFiles, false, true);
    EXPECT_TRUE(nonMacUiFiles.size() >= 18);
    const Rule uiDiskRules[] = {
        { "scanInstalledModels(", "settings_widgets.cpp", "Model directory scans must run off the UI thread via settings_ui::scanModelsOnWorker" },
        { "findInstalledPath(",   nullptr,                "Synchronous dictionary path probes are forbidden in src/ui/; use single-pass worker discovery" },
    };
    checkRules(nonMacUiFiles, uiDiskRules, sizeof(uiDiskRules) / sizeof(uiDiskRules[0]), "UI zero-sync-disk-scan");

    std::vector<std::filesystem::path> allUiFiles;
    collectSourceFilesRecursive(srcRoot / "ui", allUiFiles, false, false, true);
    EXPECT_TRUE(allUiFiles.size() >= 20);
    const Rule crossUiRules[] = {
        { ".detach(",          nullptr, "UI async tasks must use JoinableTaskGroup or GCD queues, never detached threads" },
        { "saveConfig(",       nullptr, "Config disk persistence must run on AppServices::bgWorker, not UI code" },
        { "saveConfigUtf8(",   nullptr, "Config disk persistence must run on AppServices::bgWorker, not UI code" },
        { "stopManagedLlama(", nullptr, "Managed llama-server shutdown must run off the UI thread" },
    };
    checkRules(allUiFiles, crossUiRules, sizeof(crossUiRules) / sizeof(crossUiRules[0]), "Cross-platform UI non-blocking");

    std::vector<std::filesystem::path> allInputFiles;
    collectSourceFilesRecursive(srcRoot / "input", allInputFiles, false, false, true);
    EXPECT_TRUE(allInputFiles.size() >= 4);
    const Rule inputHookRules[] = {
        { ".detach(",               nullptr, "Input hook layer must never spawn detached threads" },
        { "SetupDiGetClassDevs",    nullptr, "SetupAPI PnP registry enumeration is forbidden in input hook layer (risks LowLevelHooksTimeout)" },
        { "CGEventCreate(nullptr)", nullptr, "Use CGEventGetLocation(event) or display cursor query instead of CGEventCreate(nullptr) IPC in event taps" },
        { "CGCursorIsVisible",      nullptr, "Deprecated CGCursorIsVisible() stub is forbidden; use event-driven mouselook cursor-lock tracking" },
        { "NSEventMaskPressure",    nullptr, "Do not install AppKit NSEventMaskPressure monitors in input layer; use on-demand forceGestureTap" },
    };
    checkRules(allInputFiles, inputHookRules, sizeof(inputHookRules) / sizeof(inputHookRules[0]), "Input hook non-blocking");

    std::vector<std::filesystem::path> macPlatformFiles;
    collectSourceFilesRecursive(srcRoot / "platform" / "macos", macPlatformFiles, false, false, true);
    const Rule macPlatformRules[] = {
        { "CGCursorIsVisible", nullptr, "Deprecated CGCursorIsVisible() stub is forbidden on macOS" },
    };
    checkRules(macPlatformFiles, macPlatformRules, sizeof(macPlatformRules) / sizeof(macPlatformRules[0]), "macOS platform SDK compliance");
}

void testCrossPlatformSourceInvariants() {
#ifdef HOVERDICT_SOURCE_DIR
    const std::filesystem::path srcRoot = fsPathFromUtf8(std::string(HOVERDICT_SOURCE_DIR) + "/src");
#else
    const std::filesystem::path srcRoot = fsPathFromUtf8("src");
#endif
    const char* sharedDirs[] = {
        "common", "dict", "ocr", "ai", "input", "capture", "audio", "caption", "app", "ui", "platform"
    };
    std::vector<std::filesystem::path> sharedFiles;
    for (const char* d : sharedDirs) collectSourceFilesRecursive(srcRoot / d, sharedFiles, true);
    EXPECT_TRUE(sharedFiles.size() >= 40);

    struct PortableRule { const char* token; const char* reason; };
    const PortableRule rules[] = {
        { "<windows.h>",     "Shared layer must not include <windows.h>; route OS calls through src/platform/" },
        { "<winsock2.h>",    "Shared layer must not include Winsock headers" },
        { "<winhttp.h>",     "Shared layer must not include WinHTTP headers" },
        { "<wincodec.h>",    "Shared layer must not include WIC headers; use platform::encodeBgraToJpeg" },
        { "<d2d1.h>",        "Shared layer must not include Direct2D headers" },
        { "CreateFileW(",    "Shared layer must use std::filesystem or platform::MappedFile" },
        { "DeleteFileW(",    "Shared layer must use fs_utils.h / std::filesystem" },
        { "MoveFileExW(",    "Shared layer must use atomicReplaceFileW / std::filesystem" },
        { "FindFirstFileW(", "Shared layer must use std::filesystem::directory_iterator" },
        { "GetTickCount64(", "Shared layer must use platform::monotonicMs()" },
        { "Sleep(",          "Shared layer must use platform::sleepMs()" },
        { "_stricmp(",       "Shared layer must use asciiCaseInsensitiveEquals / toLowerAscii" },
        { "_wcsicmp(",       "Shared layer must use portable case-folding" },
        { "_wfsopen(",       "Shared layer must use platform::openLogFile / std::fstream" },
        { "_wfopen_s(",      "Shared layer must use std::ifstream / std::ofstream with fsPathFromWide" },
        { "VK_CONTROL",      "Shared layer must use hoverdict::KeyCode constants" },
        { "WM_APP",          "Shared layer must not depend on Win32 WM_APP message IDs" },
    };

    for (const auto& path : sharedFiles) {
        const std::string code = stripCppComments(readFileUtf8(path));
        const std::string relName = pathToUtf8(path);
        for (const auto& r : rules) {
            if (code.find(r.token) != std::string::npos) {
                std::cerr << "[FAIL] Cross-platform invariant violated in " << relName
                          << ": forbidden Windows/MSVC token '" << r.token << "' (" << r.reason << ")\n";
                ++gFailures;
            }
        }
    }
}

void testStructuralCodebaseInvariants() {
    {
        const std::string sample =
            "// StrId::DeadKey\n/* block\nsocket(\n*/\n"
            "const char* a = \"{ <winsock2.h> ai/ai_internal.h }\";\n"
            "const char* b = R\"delim({ \"socket(\" }\nline2)delim\";\n"
            "int sep = 1'000'000; char ch = '{';\n"
            "#include \"ai/ai_internal.h\"\n";
        const std::string stripped = stripCppCommentsAndLiterals(sample);
        EXPECT_EQ(countLinesUtf8(stripped), countLinesUtf8(sample));
        EXPECT_TRUE(stripped.find("DeadKey") == std::string::npos && stripped.find("socket(") == std::string::npos);
        EXPECT_TRUE(stripped.find("<winsock2.h>") == std::string::npos && stripped.find('{') == std::string::npos);
        EXPECT_TRUE(stripped.find("int sep = 1'000'000;") != std::string::npos);
        EXPECT_TRUE(stripped.find("ai/ai_internal.h") != std::string::npos);
        const std::string bomInclude = "\xEF\xBB\xBF#include \"ai/ai_internal.h\"\n";
        EXPECT_TRUE(stripCppCommentsAndLiterals(bomInclude).find("ai/ai_internal.h") != std::string::npos);
    }

#ifdef HOVERDICT_SOURCE_DIR
    const std::filesystem::path repoRoot = fsPathFromUtf8(std::string(HOVERDICT_SOURCE_DIR));
#else
    const std::filesystem::path repoRoot = fsPathFromUtf8(".");
#endif
    const std::filesystem::path srcRoot = repoRoot / "src", testsRoot = repoRoot / "tests";

    // 1. Universal <= 1,050 line ceiling across non-macOS src/**/*.cpp AND all tests/*.{cpp,h}
    constexpr size_t kMaxFileLines = 1050;
    std::vector<std::filesystem::path> nonMacSrcFiles, testFiles;
    collectSourceFilesRecursive(srcRoot, nonMacSrcFiles, false, true);
    collectSourceFilesRecursive(testsRoot, testFiles);
    EXPECT_TRUE(testFiles.size() >= 10);

    size_t checkedSrcCpp = 0;
    for (const auto& path : nonMacSrcFiles) {
        if (!asciiCaseInsensitiveEquals(pathToUtf8(path.extension()), ".cpp")) continue;
        ++checkedSrcCpp;
        const size_t lines = countLinesUtf8(readFileUtf8(path));
        if (lines > kMaxFileLines) {
            std::cerr << "[FAIL] Structural file-size ceiling exceeded in " << pathToUtf8(path) << ": " << lines << " lines\n";
            ++gFailures;
        }
    }
    EXPECT_TRUE(checkedSrcCpp >= 50);

    // 2. src/-only StrId liveness check (never scan testsRoot so tests cannot mask dead StrId keys)
    std::vector<std::string> declaredKeys;
    {
        std::ifstream inc(srcRoot / "common" / "i18n_en.inc", std::ios::binary);
        EXPECT_TRUE(inc.good());
        for (std::string line; std::getline(inc, line); ) {
            size_t pos = line.find("HOVERDICT_STR(");
            if (pos == std::string::npos) continue;
            pos += 14;
            while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
            const size_t start = pos;
            while (pos < line.size() && isIdentChar(line[pos])) ++pos;
            if (pos > start) declaredKeys.push_back(line.substr(start, pos - start));
        }
    }
    EXPECT_TRUE(declaredKeys.size() >= 300);

    std::vector<std::filesystem::path> allSrcFiles;
    collectSourceFilesRecursive(srcRoot, allSrcFiles, false, false, true);
    std::unordered_set<std::string> usedKeys;
    usedKeys.reserve(declaredKeys.size() * 2);
    const std::string aiPrefix = toLowerAscii(pathToUtf8((srcRoot / "ai").lexically_normal()));

    for (const auto& path : allSrcFiles) {
        const std::string code = stripCppCommentsAndLiterals(readFileUtf8(path));
        const std::string base = toLowerAscii(pathToUtf8(path.filename()));

        if (base != "i18n.h" && base != "i18n_en.inc" && base != "i18n_zh.cpp" &&
            base != "i18n_tr.cpp" && base != "i18n_locales.cpp") {
            for (size_t pos = 0; (pos = code.find("StrId::", pos)) != std::string::npos; ) {
                pos += 7;
                const size_t start = pos;
                while (pos < code.size() && isIdentChar(code[pos])) ++pos;
                if (pos > start) usedKeys.insert(code.substr(start, pos - start));
            }
        }

        // 3a. Module encapsulation in srcRoot: forbid ai/ai_internal.h outside src/ai/
        const std::string normStr = toLowerAscii(pathToUtf8(path.lexically_normal()));
        const bool inAiDir = (normStr.size() > aiPrefix.size() && normStr.compare(0, aiPrefix.size(), aiPrefix) == 0 &&
                              (normStr[aiPrefix.size()] == '/' || normStr[aiPrefix.size()] == '\\'));
        if (!inAiDir && (code.find("ai/ai_internal.h") != std::string::npos || code.find("ai\\ai_internal.h") != std::string::npos)) {
            std::cerr << "[FAIL] Module encapsulation violated in " << pathToUtf8(path) << ": 'ai/ai_internal.h' outside src/ai/\n";
            ++gFailures;
        }
    }
    for (const auto& key : declaredKeys) {
        if (usedKeys.find(key) == usedKeys.end()) {
            std::cerr << "[FAIL] Dead i18n key in src/common/i18n_en.inc (0 src/ callers): StrId::" << key << "\n";
            ++gFailures;
        }
    }

    // 1b, 3b, 4, 5, & 6 across testsRoot: <=1050L file, encapsulation, <=350L fn body, anti-pyramid, & zero raw sockets
    const char* kForbiddenSocketTokens[] = {
        "<winsock2.h>", "<ws2tcpip.h>", "<sys/socket.h>", "<netinet/in.h>", "WSAStartup(", "socket(", "listen("
    };
    for (const auto& path : testFiles) {
        const std::string raw = readFileUtf8(path);
        const size_t lines = countLinesUtf8(raw);
        if (lines > kMaxFileLines) {
            std::cerr << "[FAIL] Test file-size ceiling exceeded in " << pathToUtf8(path) << ": " << lines << " lines\n";
            ++gFailures;
        }
        const std::string code = stripCppCommentsAndLiterals(raw);
        const std::string base = toLowerAscii(pathToUtf8(path.filename()));

        if (base.rfind("test_ai_", 0) != 0 &&
            (code.find("ai/ai_internal.h") != std::string::npos || code.find("ai\\ai_internal.h") != std::string::npos)) {
            std::cerr << "[FAIL] Test module encapsulation violated in " << base << ": 'ai/ai_internal.h' outside test_ai_*\n";
            ++gFailures;
        }
        if (asciiCaseInsensitiveEquals(pathToUtf8(path.extension()), ".cpp")) {
            auditTestCppStructure(path, code);
        }
        if (base != "test_net_mocks.cpp") {
            for (const char* tok : kForbiddenSocketTokens) {
                if (code.find(tok) != std::string::npos) {
                    std::cerr << "[FAIL] Raw socket ban violated in " << base << ": forbidden token '" << tok << "'\n";
                    ++gFailures;
                }
            }
        }
    }
}
