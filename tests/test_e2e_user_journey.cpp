#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/local_runtime.h"
#include "app/lookup_history.h"
#include "app/lookup_orchestrator.h"
#include "audio/tts_lang.h"
#include "capture/screen_capture.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "dict/phonetic_utils.h"
#include "ocr/selectable_text_picker.h"
#include "ocr/sentence_extractor.h"
#include "platform/platform.h"
#include "ui/dict_view_model.h"
#include "ui/popup_layout.h"
#include "ui/word_highlight_core.h"

#ifdef _WIN32
#include "ocr/win/winrt_ocr.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <richedit.h>
using E2eSocket = SOCKET;
constexpr E2eSocket kBadSock = INVALID_SOCKET;
inline void closeE2eSock(E2eSocket s) { closesocket(s); }
using E2eSockLen = int;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using E2eSocket = int;
constexpr E2eSocket kBadSock = -1;
inline void closeE2eSock(E2eSocket s) { close(s); }
using E2eSockLen = socklen_t;
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;

namespace {

// ---------------------------------------------------------------------------
// Minimal Loopback HTTP/1.1 Server for End-to-End LookupOrchestrator Tests
// ---------------------------------------------------------------------------
class E2eLlmServer {
public:
    using Handler = std::function<std::string(const std::string& reqBody)>;

    ~E2eLlmServer() { stop(); }

    bool start(Handler h) {
#ifdef _WIN32
        static std::once_flag wsaOnce;
        std::call_once(wsaOnce, []() {
            WSADATA wsa{};
            WSAStartup(MAKEWORD(2, 2), &wsa);
        });
#endif
        handler_ = std::move(h);
        sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock_ == kBadSock) return false;

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closeE2eSock(sock_);
            sock_ = kBadSock;
            return false;
        }
        E2eSockLen len = sizeof(addr);
        getsockname(sock_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        if (listen(sock_, 16) != 0) {
            closeE2eSock(sock_);
            sock_ = kBadSock;
            return false;
        }
        running_.store(true, std::memory_order_release);
        acceptThread_ = std::thread([this]() { acceptLoop(); });
        return true;
    }

    void setHandler(Handler h) {
        std::lock_guard<std::mutex> lk(mu_);
        handler_ = std::move(h);
    }

    void stop() {
        running_.store(false, std::memory_order_release);
        if (sock_ != kBadSock) {
            closeE2eSock(sock_);
            sock_ = kBadSock;
        }
        if (acceptThread_.joinable()) acceptThread_.join();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
        workers_.clear();
    }

    std::string chatUrl() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/v1/chat/completions";
    }

private:
    static bool sendAll(E2eSocket s, const std::string& data) {
        size_t off = 0;
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        while (off < data.size()) {
            auto n = send(s, data.data() + off, static_cast<int>(data.size() - off), flags);
            if (n <= 0) return false;
            off += static_cast<size_t>(n);
        }
        return true;
    }

    static bool readOneHttpBody(E2eSocket s, std::string& outBody) {
        std::string buf;
        char tmp[4096];
        size_t hdrEnd = std::string::npos;
        while (hdrEnd == std::string::npos) {
            int n = recv(s, tmp, sizeof(tmp), 0);
            if (n <= 0) return false;
            buf.append(tmp, static_cast<size_t>(n));
            hdrEnd = buf.find("\r\n\r\n");
            if (buf.size() > 4 * 1024 * 1024) return false;
        }
        std::string lowHdr = toLowerAscii(buf.substr(0, hdrEnd));
        size_t contentLen = 0;
        size_t clPos = lowHdr.find("content-length:");
        if (clPos != std::string::npos) {
            size_t v = clPos + 15;
            while (v < lowHdr.size() && (lowHdr[v] == ' ' || lowHdr[v] == '\t')) ++v;
            contentLen = static_cast<size_t>(std::strtoull(lowHdr.c_str() + v, nullptr, 10));
        }
        outBody = buf.substr(hdrEnd + 4);
        while (outBody.size() < contentLen) {
            int n = recv(s, tmp, sizeof(tmp), 0);
            if (n <= 0) return false;
            outBody.append(tmp, static_cast<size_t>(n));
        }
        if (outBody.size() > contentLen) outBody.resize(contentLen);
        return true;
    }

    void handleClient(E2eSocket cli) {
#ifdef _WIN32
        DWORD tv = 1500;
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(cli, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        timeval tv{ 1, 500000 };
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#endif
        while (running_.load(std::memory_order_acquire)) {
            std::string reqBody;
            if (!readOneHttpBody(cli, reqBody)) break;
            Handler fn;
            {
                std::lock_guard<std::mutex> lk(mu_);
                fn = handler_;
            }
            std::string assistantContent = fn ? fn(reqBody) : "{}";
            JsonValue msg = JsonValue::object();
            msg["role"] = "assistant";
            msg["content"] = assistantContent;
            JsonValue choice = JsonValue::object();
            choice["index"] = 0;
            choice["message"] = std::move(msg);
            choice["finish_reason"] = "stop";
            JsonValue arr = JsonValue::array();
            arr.push_back(std::move(choice));
            JsonValue resp = JsonValue::object();
            resp["choices"] = std::move(arr);
            const std::string payload = resp.dump();

            std::string wire =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: " + std::to_string(payload.size()) + "\r\n"
                "Connection: keep-alive\r\n\r\n" + payload;
            if (!sendAll(cli, wire)) break;
        }
        closeE2eSock(cli);
    }

    void acceptLoop() {
        while (running_.load(std::memory_order_acquire)) {
            sockaddr_in cliAddr{};
            E2eSockLen len = sizeof(cliAddr);
            E2eSocket cli = accept(sock_, reinterpret_cast<sockaddr*>(&cliAddr), &len);
            if (cli == kBadSock) break;
            workers_.emplace_back([this, cli]() { handleClient(cli); });
        }
    }

    E2eSocket sock_ = kBadSock;
    int port_ = 0;
    std::atomic<bool> running_{ false };
    std::mutex mu_;
    Handler handler_;
    std::thread acceptThread_;
    std::vector<std::thread> workers_;
};

// ---------------------------------------------------------------------------
// UI Presenter Harnesses driving real DictCardModel, PopupPlacement & TTS
// ---------------------------------------------------------------------------
class E2eHighlightHarness final : public IWordHighlightPresenter {
public:
    bool visible = false;
    bool armed = false;
    uint64_t reqId = 0;
    RectI rect{};

    void showWord(uint64_t requestId, const RectI& wordRect, uint32_t, const RectI&,
                  const WordBackdropStyle&, const WordContentSignature&,
                  const WordHighlightAnchor&, float, bool isArmed) override {
        reqId = requestId;
        rect = wordRect;
        visible = !wordRect.empty();
        armed = isArmed;
    }
    bool promoteOrAcknowledgeArmed(uint64_t requestId) override {
        if (visible && reqId == requestId) { armed = true; return true; }
        return false;
    }
    void cancelUnarmed(uint64_t requestId) override {
        if (!armed && (requestId == 0 || reqId == requestId)) { visible = false; rect = {}; }
    }
    void onPopupDismissed(bool) override { visible = false; armed = false; }
    void hideImmediate() override { visible = false; armed = false; rect = {}; }
    bool isVisible() const override { return visible; }
    uint64_t activeRequestId() const override { return reqId; }
};

class E2ePopupHarness final : public IPopupPresenter {
public:
    bool visible = false;
    bool pinned = false;
    bool aiPending = false;
    bool visionFallbackPending = false;
    uint64_t reqId = 0;
    DictEntry dict;
    OcrHit ocrHit;
    AiExplainResult ai;
    RectI anchorWordRect{};
    CapturedImage capMeta;
    AppConfig activeCfg;
    std::string errorText;
    std::string lastSpokenText;
    std::string lastSpokenLangHint;

    void showOffline(uint64_t requestId, const DictEntry& entry, const OcrHit& hit,
                     const CapturedImage& capInfo, const AppConfig& cfg, bool pending) override {
        reqId = requestId;
        visible = true;
        visionFallbackPending = false;
        aiPending = pending;
        dict = entry;
        ocrHit = hit;
        ai = AiExplainResult{};
        anchorWordRect = hit.wordRect;
        capMeta = capInfo;
        activeCfg = cfg;
        errorText.clear();
    }

    void showVisionFallbackPending(uint64_t requestId, const CapturedImage& capInfo, const AppConfig& cfg) override {
        reqId = requestId;
        visible = true;
        visionFallbackPending = true;
        aiPending = true;
        dict = DictEntry{};
        ocrHit = OcrHit{};
        ai = AiExplainResult{};
        anchorWordRect = {};
        capMeta = capInfo;
        activeCfg = cfg;
        errorText.clear();
    }

    void applyAiResult(uint64_t requestId, const AiExplainResult& aiRes, const DictEntry* correctedDict) override {
        if (requestId != reqId) return;
        visionFallbackPending = false;
        if (!aiRes.isPartial) aiPending = false;
        ai = aiRes;
        if (correctedDict) {
            dict = *correctedDict;
        } else if (!aiRes.word.empty() && dict.headword.empty()) {
            dict.headword = dict.queriedWord = aiRes.word;
        }
    }

    void updateAiAlignments(uint64_t requestId, const std::vector<WordAlignment>& alignments) override {
        if (requestId != reqId) return;
        ai.alignments = alignments;
    }

    void updateAnchorWordRect(uint64_t requestId, const RectI& wordRect) override {
        if (requestId == reqId) anchorWordRect = wordRect;
    }

    void finishAiPending(uint64_t requestId, bool hideIfBlank, const std::string& errorMessage) override {
        if (requestId != reqId) return;
        aiPending = false;
        errorText = errorMessage;
        if (hideIfBlank && visionFallbackPending && !ai.ok) visible = false;
        visionFallbackPending = false;
    }

    void showParagraphPending(uint64_t, const RectI&, const CapturedImage&, const AppConfig&, const std::string&) override {}
    void appendParagraphStreamChunk(uint64_t, const std::string&) override {}
    void finishParagraphStream(uint64_t, bool, const std::string&, const std::string&) override {}

    std::string activeSourceLang() const {
        if (!ai.sourceLang.empty()) return ai.sourceLang;
        const std::string hw = dict.headword.empty() ? dict.queriedWord : dict.headword;
        const std::string& sent = !ai.sentence.text.empty() ? ai.sentence.text : ocrHit.sentence;
        return inferContextualSourceLanguage(hw, sent, dict.phonetic, activeCfg.sourceLanguages);
    }

    void speakWord() override {
        lastSpokenText = dict.headword.empty() ? dict.queriedWord : dict.headword;
        lastSpokenLangHint = activeSourceLang();
    }

    void speakSentence() {
        lastSpokenText = !ai.sentence.text.empty() ? ai.sentence.text : ocrHit.sentence;
        lastSpokenLangHint = activeSourceLang();
    }

    std::string clickAlignmentWord(size_t idx, bool sourceSide) {
        if (idx >= ai.alignments.size()) return {};
        const auto& spans = sourceSide ? ai.alignments[idx].sourceSpans : ai.alignments[idx].translationSpans;
        const std::string& txt = sourceSide ? ai.sentence.text : ai.translation.text;
        if (spans.empty() || spans[0].start + spans[0].length > txt.size()) return {};
        lastSpokenText = txt.substr(spans[0].start, spans[0].length);
        lastSpokenLangHint = sourceSide ? activeSourceLang() : activeCfg.targetLanguage;
        return lastSpokenText;
    }

    ui::DictCardModel buildCardModel() const {
        return ui::buildDictCardModel(dict, activeCfg.targetLanguage, resolveUiLanguage(activeCfg.uiLanguage), {});
    }

    void hide() override { visible = false; }
    bool isPinned() const override { return pinned; }
};

class FixedCanvasCapture final : public IScreenCapture {
public:
    CapturedImage canvas;

    bool captureAroundCursor(int cursorX, int cursorY, CapturedImage& out) override {
        out = canvas;
        out.cursorX = cursorX;
        out.cursorY = cursorY;
        return out.valid();
    }

    bool captureRegion(const RectI& screenRect, CapturedImage& out) override {
        out = canvas;
        out.cursorX = (screenRect.left + screenRect.right) / 2;
        out.cursorY = (screenRect.top + screenRect.bottom) / 2;
        return out.valid();
    }

    void invalidate() override {}
};

#ifdef _WIN32
void pumpWin32TestMessages(int durationMs = 40) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(durationMs);
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (std::chrono::steady_clock::now() >= end) break;
        Sleep(5);
    } while (true);
}

// Real live top-level RichEdit (MSFTEDIT_CLASS) / Win32 EDIT window exposing genuine OS
// IUIAutomationTextPattern + EM_CHARFROMPOS/EM_POSFROMCHAR for selectable-text E2E tests.
class LiveSelectableTextWindow {
public:
    ~LiveSelectableTextWindow() { destroy(); }

    bool create(bool useRichEdit = true, int w = 1120, int h = 300) {
        destroy();
        const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int x = vx - w - 512;
        const int y = vy;
        const wchar_t* cls = L"EDIT";
        if (useRichEdit) {
            static HMODULE sMsftEdit = LoadLibraryW(L"Msftedit.dll");
            if (sMsftEdit) cls = MSFTEDIT_CLASS;
        }
        isRichEdit_ = (std::wcscmp(cls, L"EDIT") != 0);
        hwnd_ = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            cls,
            L"",
            WS_POPUP | ES_MULTILINE | ES_LEFT | ES_READONLY | ES_AUTOVSCROLL,
            x, y, w, h,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!hwnd_) return false;

        font_ = CreateFontW(-24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
        if (font_) SendMessageW(hwnd_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
        RECT inset{ 24, 20, w - 24, h - 20 };
        SendMessageW(hwnd_, EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&inset));
        SetWindowPos(hwnd_, HWND_BOTTOM, x, y, w, h, SWP_SHOWWINDOW | SWP_NOACTIVATE);
        UpdateWindow(hwnd_);
        pumpWin32TestMessages(30);
        return true;
    }

    void destroy() {
        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        if (font_) {
            DeleteObject(font_);
            font_ = nullptr;
        }
    }

    void setTextUtf8(const std::string& utf8Text, FixedCanvasCapture& outCap,
                     const std::string& winTitle = "Home / X - Google Chrome",
                     const std::string& procName = "chrome.exe") {
        textUtf8_ = utf8Text;
        textW_ = utf8ToWide(utf8Text);
        SetWindowTextW(hwnd_, textW_.c_str());
        InvalidateRect(hwnd_, nullptr, TRUE);
        UpdateWindow(hwnd_);
        pumpWin32TestMessages(40);

        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        const int w = std::max(1, static_cast<int>(wr.right - wr.left));
        const int h = std::max(1, static_cast<int>(wr.bottom - wr.top));

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        HDC screenDc = GetDC(nullptr);
        HDC memDc = CreateCompatibleDC(screenDc);
        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ oldBmp = SelectObject(memDc, dib);
        RECT fillR{ 0, 0, w, h };
        FillRect(memDc, &fillR, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        if (!PrintWindow(hwnd_, memDc, 2 /*PW_RENDERFULLCONTENT*/)) {
            SendMessageW(hwnd_, WM_PRINT, reinterpret_cast<WPARAM>(memDc),
                         PRF_CLIENT | PRF_NONCLIENT | PRF_ERASEBKGND);
        }

        CapturedImage img;
        img.screenX = wr.left;
        img.screenY = wr.top;
        img.width = w;
        img.height = h;
        img.dpi = 96;
        img.pixelScale = 1.0f;
        img.monitorRect = { wr.left - 80, wr.top - 100, wr.left - 80 + 1920, wr.top - 100 + 1080 };
        img.workRect = { wr.left - 80, wr.top - 100, wr.left - 80 + 1920, wr.top - 100 + 1040 };
        img.targetRootHwnd = reinterpret_cast<uintptr_t>(hwnd_);
        img.context.surfaceKind = "window";
        img.context.windowTitle = winTitle;
        img.context.processName = procName;
        img.context.targetWindowRect = { wr.left, wr.top, wr.right, wr.bottom };
        img.bgra.resize(static_cast<size_t>(w) * h * 4);
        if (bits) {
            std::memcpy(img.bgra.data(), bits, img.bgra.size());
            for (size_t i = 3; i < img.bgra.size(); i += 4) img.bgra[i] = 255;
        }

        SelectObject(memDc, oldBmp);
        DeleteObject(dib);
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        outCap.canvas = std::move(img);
    }

    RectI measureSubstringScreenRect(const std::string& subUtf8) const {
        if (!hwnd_ || subUtf8.empty()) return {};
        const std::wstring subW = utf8ToWide(subUtf8);
        std::wstring activeBuf = textW_;
        if (isRichEdit_) {
            activeBuf.assign(textW_.size() + 4, L'\0');
            GETTEXTEX gt{};
            gt.cb = static_cast<DWORD>(activeBuf.size() * sizeof(wchar_t));
            gt.flags = GT_DEFAULT;
            gt.codepage = 1200;
            const LRESULT copied = SendMessageW(hwnd_, EM_GETTEXTEX,
                                                reinterpret_cast<WPARAM>(&gt),
                                                reinterpret_cast<LPARAM>(activeBuf.data()));
            if (copied > 0) activeBuf.resize(static_cast<size_t>(copied));
            else activeBuf = textW_;
        }
        const size_t idx = activeBuf.find(subW);
        if (idx == std::wstring::npos) return {};

        auto queryPos = [&](size_t wIdx, POINT& outPt) -> bool {
            if (isRichEdit_) {
                POINTL ptl{};
                SendMessageW(hwnd_, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&ptl), static_cast<LPARAM>(wIdx));
                outPt.x = ptl.x;
                outPt.y = ptl.y;
                return true;
            }
            const LRESULT r = SendMessageW(hwnd_, EM_POSFROMCHAR, static_cast<WPARAM>(wIdx), 0);
            if (r == -1) return false;
            outPt.x = static_cast<short>(LOWORD(r));
            outPt.y = static_cast<short>(HIWORD(r));
            return true;
        };

        POINT pt0{};
        if (!queryPos(idx, pt0)) return {};

        HDC dc = GetDC(hwnd_);
        HGDIOBJ oldF = font_ ? SelectObject(dc, font_) : nullptr;
        TEXTMETRICW tm{};
        GetTextMetricsW(dc, &tm);
        SIZE sz{};
        GetTextExtentPoint32W(dc, subW.c_str(), static_cast<int>(subW.size()), &sz);
        if (oldF) SelectObject(dc, oldF);
        ReleaseDC(hwnd_, dc);

        int rightX = pt0.x + std::max(4, static_cast<int>(sz.cx));
        POINT pt1{};
        if (idx + subW.size() < activeBuf.size() && queryPos(idx + subW.size(), pt1) &&
            std::abs(pt1.y - pt0.y) <= std::max(6, static_cast<int>(tm.tmHeight) / 2) && pt1.x > pt0.x) {
            rightX = pt1.x;
        }

        POINT tl{ pt0.x, pt0.y };
        POINT br{ rightX, pt0.y + std::max(12, static_cast<int>(tm.tmHeight)) };
        ClientToScreen(hwnd_, &tl);
        ClientToScreen(hwnd_, &br);
        return { tl.x, tl.y, br.x, br.y };
    }

    HWND hwnd() const { return hwnd_; }

private:
    HWND hwnd_ = nullptr;
    HFONT font_ = nullptr;
    bool isRichEdit_ = true;
    std::string textUtf8_;
    std::wstring textW_;
};

// Renders pure-pixel non-selectable image bitmaps (`targetRootHwnd == 0`) with real TrueType fonts
// to test pure image WinRT OCR + Vision/LLM repair end-to-end!
struct RenderedImageCard {
    CapturedImage img;
    std::vector<std::wstring> linesW;
    int padL = 44;
    int padT = 38;
    int fontPx = 26;
    std::wstring fontName = L"Segoe UI";

    static std::wstring selectInstalledFontForLines(HDC dc,
                                                    const wchar_t* preferredFace,
                                                    int fPx,
                                                    const std::vector<std::wstring>& lines) {
        std::wstring sample;
        for (const auto& ln : lines) {
            for (wchar_t ch : ln) {
                if (ch > 0x20u && sample.size() < 96u) sample.push_back(ch);
            }
        }
        const wchar_t* candidates[] = {
            preferredFace,
            L"Yu Gothic UI",
            L"Meiryo",
            L"MS UI Gothic",
            L"MS Gothic",
            L"Microsoft YaHei UI",
            L"Microsoft YaHei",
            L"SimSun",
            L"Malgun Gothic",
            L"Arial Unicode MS",
            L"Segoe UI"
        };
        std::wstring bestFace = (preferredFace && preferredFace[0]) ? preferredFace : L"Segoe UI";
        size_t bestMissing = static_cast<size_t>(-1);
        for (const wchar_t* cand : candidates) {
            if (!cand || !cand[0]) continue;
            HFONT hf = CreateFontW(-fPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH, cand);
            if (!hf) continue;
            HGDIOBJ old = SelectObject(dc, hf);
            size_t missing = 0;
            if (!sample.empty()) {
                std::vector<WORD> glyphs(sample.size(), 0);
                if (GetGlyphIndicesW(dc, sample.c_str(), static_cast<int>(sample.size()),
                                     glyphs.data(), GGI_MARK_NONEXISTING_GLYPHS) != GDI_ERROR) {
                    for (WORD g : glyphs) {
                        if (g == 0xFFFFu || g == 0u) ++missing;
                    }
                }
            }
            SelectObject(dc, old);
            DeleteObject(hf);
            if (missing < bestMissing) {
                bestMissing = missing;
                bestFace = cand;
                if (missing == 0) break;
            }
        }
        return bestFace;
    }

    void render(const std::vector<std::string>& linesUtf8,
                const wchar_t* face = L"Segoe UI",
                int fPx = 26,
                const std::string& winTitle = "Photo Viewer - tweet_screenshot.png",
                const std::string& procName = "Photos.exe") {
        fontPx = fPx;
        linesW.clear();
        for (const auto& s : linesUtf8) linesW.push_back(utf8ToWide(s));

        HDC memDc = CreateCompatibleDC(nullptr);
        fontName = selectInstalledFontForLines(memDc, face, fontPx, linesW);
        HFONT f = CreateFontW(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH, fontName.c_str());
        HGDIOBJ oldF = SelectObject(memDc, f);

        TEXTMETRICW tm{};
        GetTextMetricsW(memDc, &tm);
        lineStepPx_ = std::max(fontPx + 10, static_cast<int>(tm.tmHeight) + 8);
        lineHeightPx_ = std::max(14, static_cast<int>(tm.tmHeight));

        int maxTextW = 0;
        for (const auto& ln : linesW) {
            if (ln.empty()) continue;
            SIZE lnSz{};
            if (GetTextExtentPoint32W(memDc, ln.c_str(), static_cast<int>(ln.size()), &lnSz)) {
                maxTextW = std::max(maxTextW, static_cast<int>(lnSz.cx));
            }
        }

        const int w = std::max(1040, padL * 2 + maxTextW + 72);
        const int h = std::max(240, padT * 2 + static_cast<int>(linesW.size()) * (fontPx + 14) + 30);

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ oldBmp = SelectObject(memDc, dib);

        HBRUSH bg = CreateSolidBrush(RGB(250, 251, 253));
        RECT rc{ 0, 0, w, h };
        FillRect(memDc, &rc, bg);
        DeleteObject(bg);

        SetBkMode(memDc, TRANSPARENT);
        SetTextColor(memDc, RGB(20, 24, 31));

        for (size_t i = 0; i < linesW.size(); ++i) {
            TextOutW(memDc, padL, padT + static_cast<int>(i) * lineStepPx_,
                     linesW[i].c_str(), static_cast<int>(linesW[i].size()));
        }

        img = CapturedImage{};
        img.screenX = 200;
        img.screenY = 160;
        img.width = w;
        img.height = h;
        img.dpi = 96;
        img.pixelScale = 1.0f;
        img.monitorRect = { 0, 0, std::max(1920, 240 + w), 1080 };
        img.workRect = { 0, 0, std::max(1920, 240 + w), 1040 };
        img.targetRootHwnd = 0; // Pure image bitmap: ZERO selectable UIA text!
        img.context.surfaceKind = "window";
        img.context.windowTitle = winTitle;
        img.context.processName = procName;
        img.context.targetWindowRect = { 200, 160, 200 + w, 160 + h };
        img.bgra.resize(static_cast<size_t>(w) * h * 4);
        if (bits) {
            std::memcpy(img.bgra.data(), bits, img.bgra.size());
            for (size_t i = 3; i < img.bgra.size(); i += 4) img.bgra[i] = 255;
        }

        SelectObject(memDc, oldF);
        DeleteObject(f);
        SelectObject(memDc, oldBmp);
        DeleteObject(dib);
        DeleteDC(memDc);
    }

    RectI measureWordRect(size_t lineIdx, const std::string& subUtf8) const {
        if (lineIdx >= linesW.size()) return {};
        const std::wstring subW = utf8ToWide(subUtf8);
        const size_t idx = linesW[lineIdx].find(subW);
        if (idx == std::wstring::npos) return {};

        HDC memDc = CreateCompatibleDC(nullptr);
        HFONT f = CreateFontW(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH, fontName.c_str());
        HGDIOBJ oldF = SelectObject(memDc, f);
        SIZE preSz{}, subSz{};
        if (idx > 0) {
            GetTextExtentPoint32W(memDc, linesW[lineIdx].c_str(), static_cast<int>(idx), &preSz);
        }
        GetTextExtentPoint32W(memDc, subW.c_str(), static_cast<int>(subW.size()), &subSz);
        SelectObject(memDc, oldF);
        DeleteObject(f);
        DeleteDC(memDc);

        const int l = img.screenX + padL + preSz.cx;
        const int t = img.screenY + padT + static_cast<int>(lineIdx) * lineStepPx_;
        return { l, t, l + std::max(6, static_cast<int>(subSz.cx)), t + lineHeightPx_ };
    }

private:
    int lineStepPx_ = 36;
    int lineHeightPx_ = 28;
};
#endif // _WIN32

class E2eUserSession {
public:
    FixedCanvasCapture capture;
    DictManager dictMgr;
    LookupHistoryStore history{ 64 };
    E2ePopupHarness popup;
    E2eHighlightHarness highlight;
    LookupOrchestrator orchestrator;
    AppConfig cfg;

    bool init(IOcrEngine* ocrEngine,
              const std::string& llmEndpoint,
              const std::wstring& dictPath,
              const std::wstring& histPath) {
        dictMgr.loadFromPaths({ wideToUtf8(dictPath) });
        history.loadFromFile(wideToUtf8(histPath));

        cfg.uiLanguage = "zh-Hans";
        cfg.targetLanguage = "Simplified Chinese";
        cfg.sourceLanguages = { "en", "ja", "zh", "ko", "tr", "es", "vi" };
        cfg.highlightPickedWord = true;
        cfg.autoReadOnHover = false;
        cfg.holdMs = 200;
        cfg.ai.enabled = true;
        cfg.ai.provider = "external_local";
        cfg.ai.externalEndpoint = llmEndpoint;
        cfg.ai.externalModel = "qwen3.5-4b-vision";
        cfg.ai.externalVisionEnabled = true;
        cfg.ai.timeoutMs = 15000;

        LookupOrchestrator::Deps deps;
        deps.capture = &capture;
        deps.ocr = ocrEngine;
        deps.cjkGlyphMatcher = nullptr;
        deps.dictMgr = &dictMgr;
        deps.popup = &popup;
        deps.wordHighlight = &highlight;
        deps.cfg = &cfg;
        deps.postUiEvent = [this](UiEvent ev) {
            {
                std::lock_guard<std::mutex> lk(evMu_);
                events_.push_back(std::move(ev));
            }
            evCv_.notify_all();
        };
        deps.onHistoryOffline = [this](uint64_t reqId, const OcrHit& h, const DictEntry& e) {
            history.recordHoverOffline(reqId, h, e, cfg.targetLanguage);
        };
        deps.onHistoryAi = [this](uint64_t reqId, const AiExplainResult& a, const DictEntry* cd) {
            history.updateHoverAi(reqId, a, cd, cfg.targetLanguage);
        };
        deps.onHistoryAlignments = [this](uint64_t reqId, const std::vector<WordAlignment>& al) {
            history.updateHoverAlignments(reqId, al);
        };
        orchestrator.attach(std::move(deps));
        orchestrator.start();
        return true;
    }

    void shutdown() {
        orchestrator.stop();
        drainPendingEvents();
    }

    bool hoverLikeUser(int cursorX, int cursorY, size_t minAlignments = 2, int timeoutMs = 6000) {
        drainPendingEvents();
        if (popup.visible) {
            orchestrator.onPopupDismissed(false);
            drainPendingEvents();
        }
        const uint64_t prevReqId = popup.reqId;
        popup.ai = AiExplainResult{};
        orchestrator.beginPrefetchAt(cursorX, cursorY);
#ifdef _WIN32
        pumpWin32TestMessages(15);
#else
        platform::sleepMs(15);
#endif
        drainPendingEvents();
        orchestrator.onHoldTriggeredAt(cursorX, cursorY);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
#ifdef _WIN32
            pumpWin32TestMessages(4);
#endif
            drainPendingEvents();
            const bool isFresh = popup.reqId > prevReqId;
            const bool doneAi = isFresh && popup.visible && !popup.aiPending && !popup.visionFallbackPending && popup.ai.ok;
            const bool doneAlign = (minAlignments == 0) || (popup.ai.alignments.size() >= minAlignments);
            if (doneAi && doneAlign) {
                drainPendingEvents();
                return true;
            }
            std::unique_lock<std::mutex> lk(evMu_);
            evCv_.wait_for(lk, std::chrono::milliseconds(8), [&]() { return !events_.empty(); });
        }
        drainPendingEvents();
        return popup.reqId > prevReqId && popup.visible && !popup.aiPending && popup.ai.ok;
    }

    void drainPendingEvents() {
        std::deque<UiEvent> batch;
        {
            std::lock_guard<std::mutex> lk(evMu_);
            batch.swap(events_);
        }
        for (auto& ev : batch) {
            switch (ev.kind) {
                case UiEvent::Kind::OfflineReady:  orchestrator.handleOfflineReady(std::move(ev.offline)); break;
                case UiEvent::Kind::LookupMissed:  orchestrator.handleLookupMissed(ev.requestId, ev.flag); break;
                case UiEvent::Kind::AiResult:      orchestrator.handleAiResult(std::move(ev.ai)); break;
                case UiEvent::Kind::AiAlignments:  orchestrator.handleAiAlignments(ev.requestId, std::move(ev.alignments)); break;
                case UiEvent::Kind::AiDone:        orchestrator.handleAiDone(ev.requestId, ev.flag, ev.text); break;
                default: break;
            }
        }
    }

private:
    std::mutex evMu_;
    std::condition_variable evCv_;
    std::deque<UiEvent> events_;
};

#ifdef _WIN32
struct E2eExpectation {
    std::string label;
    std::string expectedHeadword;
    std::string expectedTypoOriginal;
    std::string expectedSentenceSubstr1;
    std::string expectedSentenceSubstr2;
    std::string expectedSourceBcp47;
    std::string expectedTargetBcp47 = "zh-CN";
    size_t minAlignments = 2;
};

void assertFullUserExperience(E2eUserSession& s, int cursorX, int cursorY, const E2eExpectation& exp) {
    const auto card = s.popup.buildCardModel();

    // 1. Popup visible, finished loading, zero error, exact lexical headword
    EXPECT_TRUE(s.popup.visible && !s.popup.aiPending && !s.popup.visionFallbackPending && s.popup.errorText.empty());
    EXPECT_EQ(card.headword, exp.expectedHeadword);
    EXPECT_EQ(s.popup.dict.typoOriginal, exp.expectedTypoOriginal);

    // 2. Phonetic & Lemma integrity: zero Chinese Pinyin on JA/KO, zero cross-script Romanization lemma
    if (exp.expectedSourceBcp47 == "ja-JP" || exp.expectedSourceBcp47 == "ko-KR") {
        EXPECT_TRUE(!looksLikeChinesePinyinForNonChineseWord(card.headword, s.popup.dict.phonetic));
    }
    EXPECT_TRUE(!isCrossScriptInvalidLemma(card.headword, card.lemma));
    EXPECT_TRUE(!card.blocks.empty() || !s.popup.ai.contextMeaning.empty());

    // 3. Contextual meaning & Source sentence completeness, chrome stripping, zero raw brackets
    EXPECT_TRUE(!s.popup.ai.contextMeaning.empty());
    const std::string& sent = s.popup.ai.sentence.text;
    EXPECT_TRUE(!sent.empty());
    if (!exp.expectedSentenceSubstr1.empty()) EXPECT_TRUE(sent.find(exp.expectedSentenceSubstr1) != std::string::npos);
    if (!exp.expectedSentenceSubstr2.empty()) EXPECT_TRUE(sent.find(exp.expectedSentenceSubstr2) != std::string::npos);
    EXPECT_TRUE(sent.find("Show translation") == std::string::npos);
    EXPECT_TRUE(sent.find("@") == std::string::npos);
    EXPECT_TRUE(sent.find("[[") == std::string::npos && sent.find("]]") == std::string::npos);
    EXPECT_TRUE(sent.find('[') == std::string::npos && sent.find(']') == std::string::npos);
    EXPECT_EQ(s.popup.ai.sentence.highlights.size(), static_cast<size_t>(1));
    if (!s.popup.ai.sentence.highlights.empty()) {
        const auto& sp = s.popup.ai.sentence.highlights[0];
        EXPECT_TRUE(sp.length > 0 && sp.start + sp.length <= sent.size());
    }

    // 4. Translation purity: non-empty, 100% translated (ZERO leaked Japanese kana / Hangul / source clauses / brackets)
    const std::string& tr = s.popup.ai.translation.text;
    EXPECT_TRUE(!tr.empty());
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(sent, tr, s.cfg.targetLanguage));
    EXPECT_TRUE(tr.find("[[") == std::string::npos && tr.find("]]") == std::string::npos);
    EXPECT_TRUE(tr.find('[') == std::string::npos && tr.find(']') == std::string::npos);
    EXPECT_TRUE(!s.popup.ai.translation.highlights.empty());
    if (!s.popup.ai.translation.highlights.empty()) {
        const auto& tsp = s.popup.ai.translation.highlights[0];
        EXPECT_TRUE(tsp.length > 0 && tsp.start + tsp.length <= tr.size());
    }

    // 5. Interactive bilingual word alignments: in-bounds
    EXPECT_TRUE(s.popup.ai.alignments.size() >= exp.minAlignments);
    for (const auto& al : s.popup.ai.alignments) {
        EXPECT_TRUE(!al.sourceSpans.empty() && !al.translationSpans.empty());
        for (const auto& sp : al.sourceSpans) EXPECT_TRUE(sp.length > 0 && sp.start + sp.length <= sent.size());
        for (const auto& sp : al.translationSpans) EXPECT_TRUE(sp.length > 0 && sp.start + sp.length <= tr.size());
    }

    // 6. Screen WordHighlight & non-overlapping PopupPlacement
    EXPECT_TRUE(s.highlight.visible && s.highlight.armed && !s.highlight.rect.empty());
    EXPECT_TRUE(s.highlight.rect.contains(cursorX, cursorY, 24, 18));
    const auto placement = computePopupPlacement(
        s.popup.anchorWordRect, s.capture.canvas.monitorRect, s.capture.canvas.workRect,
        false, s.capture.canvas.dpi, 396.0f, 96.0f, 440.0f, 240.0f);
    if (placement.placedBelow) {
        EXPECT_TRUE(placement.cardTopPx >= s.popup.anchorWordRect.bottom);
    } else {
        EXPECT_TRUE(placement.anchorBottomPx <= s.popup.anchorWordRect.top);
    }

    // 7. Universal TTS Language Routing (headword + full sentence + inline alignment tokens)
    s.popup.speakWord();
    EXPECT_EQ(resolveTtsLanguage(s.popup.lastSpokenText, s.popup.lastSpokenLangHint).bcp47, exp.expectedSourceBcp47);
    s.popup.speakSentence();
    EXPECT_EQ(resolveTtsLanguage(s.popup.lastSpokenText, s.popup.lastSpokenLangHint).bcp47, exp.expectedSourceBcp47);
    if (!s.popup.ai.alignments.empty()) {
        const std::string trTok = s.popup.clickAlignmentWord(0, false);
        if (!trTok.empty()) {
            EXPECT_EQ(resolveTtsLanguage(trTok, s.popup.lastSpokenLangHint).bcp47, exp.expectedTargetBcp47);
        }
    }

    // 8. History recorded final cleaned word & pure translation
    const auto& items = s.history.items();
    EXPECT_TRUE(!items.empty());
    if (!items.empty() && !items.front().contexts.empty()) {
        const auto& latest = items.front();
        EXPECT_EQ(latest.query, exp.expectedHeadword);
        EXPECT_TRUE(!translationHasUntranslatedSourceLeak(sent, latest.contexts.front().ai.translation.text, s.cfg.targetLanguage));
    }
}
#endif // _WIN32

void testSelectableTextResolverCrossPlatform() {
    auto runPick = [](const std::string& doc, const std::string& targetSub, size_t subCharOffset,
                      bool clickMargin = false) -> OcrHit {
        std::vector<uint32_t> cps;
        std::vector<size_t> byteOffs;
        for (size_t pos = 0; pos < doc.size(); ) {
            byteOffs.push_back(pos);
            cps.push_back(decodeUtf8Codepoint(doc, pos));
        }
        byteOffs.push_back(doc.size());

        std::vector<RectI> cpRects(cps.size());
        int x = 100, y = 120;
        for (size_t i = 0; i < cps.size(); ++i) {
            if (cps[i] == '\n') {
                cpRects[i] = { x, y, x + 2, y + 22 };
                x = 100;
                y += 30;
                continue;
            }
            const bool wide = isCjkIdeographCp(cps[i]) || isKanaCp(cps[i]) || isHangulCp(cps[i]);
            const int w = wide ? 20 : 10;
            cpRects[i] = { x, y, x + w, y + 22 };
            x += w;
        }

        const size_t bPos = doc.find(targetSub);
        size_t targetIdx = 0;
        for (size_t i = 0; i + 1 < byteOffs.size(); ++i) {
            if (byteOffs[i] == bPos) { targetIdx = i + subCharOffset; break; }
        }
        const RectI& r = cpRects[targetIdx];
        const int cx = clickMargin ? (r.right + 180) : ((r.left + r.right) / 2);
        const int cy = (r.top + r.bottom) / 2;
        // Pass `targetIdx + 1` on even tests to verify degenerate caret disambiguation (`idx` vs `idx - 1`)!
        const size_t caretIdx = (!clickMargin && targetIdx + 1 < cps.size() && (targetIdx % 2 == 0))
            ? (targetIdx + 1) : targetIdx;

        OcrPickupOptions opts;
        opts.sourceLanguages = { "en" }; // Even English-only config must pick up all selectable Unicode scripts!
        return resolveSelectableTextHit(
            cps, caretIdx, cx, cy, 96,
            [](const std::string& w) { return w == "注射" || w == "警戒"; },
            opts,
            [&](size_t s, size_t e, RectI& out) -> bool {
                if (s >= e || e > cpRects.size()) return false;
                out = cpRects[s];
                for (size_t k = s + 1; k < e; ++k) {
                    out.left = std::min(out.left, cpRects[k].left);
                    out.top = std::min(out.top, cpRects[k].top);
                    out.right = std::max(out.right, cpRects[k].right);
                    out.bottom = std::max(out.bottom, cpRects[k].bottom);
                }
                return true;
            });
    };

    // 1. Japanese wrapped tweet: preserves 'て' across soft line wrap, delivers natural multi-line context to LLM, & provides exact per-char lineWords
    const std::string jaDoc = "可愛い猫速報 @pwkwjwt · 7h\nShow translation\nお医者さんが入ってきて\n注射だと察した猫";
    OcrHit hJa = runPick(jaDoc, "医", 0);
    EXPECT_TRUE(hJa.found && hJa.fromDirectText);
    EXPECT_EQ(hJa.word, std::string("医者"));
    EXPECT_TRUE(hJa.sentence.find("お医者さんが入ってきて注射だと察した猫") != std::string::npos);
    EXPECT_TRUE(hJa.sentence.find("@pwkwjwt") == std::string::npos);
    EXPECT_TRUE(hJa.spatialLinesContext.find("Show translation\nお[[医者]]さんが入ってきて\n注射だと察した猫") != std::string::npos);
    RectI rOisha = resolveDirectTextWordRect(hJa.lineWords, "お医者", hJa.wordRect.left + 5);
    EXPECT_EQ(rOisha.width(), 60); // Exact 3 wide chars (3 * 20px)

    // 1b. Long unpunctuated multi-line tweet with parenthetical Pinyin snaps clamped fallback sentence to line breaks
    //     (never slicing an open '(' in half) and grounds the hovered line `もしかして熊猫太郎？` cleanly.
    const std::string eastAsiaTweet =
        "びゃくや.txt @Byakuya_txt · 5h\nShow translation\n"
        "中国での東アジアの人の呼び方\n"
        "女の日本人：樱花妹(yīng huā mèi,桜の女の子)\n"
        "男の日本人：寿司郎(shòu sī láng,スシロー、寿司の男の子)\n"
        "女の韓国人：泡菜妹(pào cài mèi,キムチの女の子)\n"
        "男の韓国人：泡菜欧巴(pào cài ǒu bà,キムチのオッパ、キムチのイケメン)\n"
        "女の中国人：熊猫妹(xióng māo mèi,パンダの女の子)\n"
        "男の中国人←これ見たことない\n"
        "もしかして熊猫太郎？";
    OcrHit hMoshi = runPick(eastAsiaTweet, "もしかして", 0);
    EXPECT_TRUE(hMoshi.found && hMoshi.fromDirectText);
    EXPECT_EQ(hMoshi.word, std::string("も"));
    EXPECT_TRUE(hMoshi.sentence.find("bà,キムチのオッパ") == std::string::npos);
    EXPECT_TRUE(hMoshi.spatialLinesContext.find("\n[[も]]しかして熊猫太郎？") != std::string::npos);
    AiExplainResult moshiE2e;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"もしかして","lang":"ja","phonetic":"moshikashite","lemma":"","dict_def":"adv. 莫非","context_meaning":"莫非，难道","in_sentence":true,"sentence":"[[もしかして]]熊猫太郎？","translation":"[[莫非]]是熊猫太郎？","highlight_in_translation":"莫非"})",
        hMoshi, moshiE2e));
    EXPECT_EQ(moshiE2e.sentence.text, std::string("もしかして熊猫太郎？"));
    EXPECT_EQ(moshiE2e.translation.text, std::string("莫非是熊猫太郎？"));

    // 1c. Document containing literal `[[nodiscard]]` / `[[WikiLink]]` above the hovered line never confuses
    //     structured `OcrHit::hoveredLine` / `wordOffsetInParagraph` cursor grounding.
    const std::string codeAndWikiDoc =
        "[[nodiscard]] bool validateToken();\n"
        "See [[ArchitectureGuide]] for details.\n"
        "// Verify resilient retry behavior under packet loss.";
    OcrHit hCodeComment = runPick(codeAndWikiDoc, "resilient", 0);
    EXPECT_TRUE(hCodeComment.found && hCodeComment.fromDirectText);
    EXPECT_EQ(hCodeComment.hoveredLine, std::string("// Verify resilient retry behavior under packet loss."));
    EXPECT_EQ(hCodeComment.hoveredLine.substr(hCodeComment.wordOffsetInLine, hCodeComment.wordLenInLine),
              std::string("resilient"));
    AiExplainResult codeCommentAi;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"resilient","lang":"en","phonetic":"rɪˈzɪliənt","lemma":"","dict_def":"","context_meaning":"有容错弹性的","in_sentence":true,"sentence":"Verify [[resilient]] retry behavior under packet loss.","translation":"验证丢包情况下的[[弹性]]重试行为。","highlight_in_translation":"弹性"})",
        hCodeComment, codeCommentAi));
    EXPECT_EQ(codeCommentAi.sentence.text, std::string("Verify resilient retry behavior under packet loss."));
    EXPECT_EQ(codeCommentAi.translation.text, std::string("验证丢包情况下的弹性重试行为。"));

    // 2. Margin / whitespace click outside glyph bounds is cleanly rejected
    OcrHit hMargin = runPick(jaDoc, "猫", 0, /*clickMargin=*/true);
    EXPECT_TRUE(!hMargin.found);

    // 3. Korean, Turkish, Spanish, Vietnamese selectable text with 0% error under default {"en"} config
    OcrHit hKo = runPick("바둑언어는 통해서 한국인의 한국말을 손짓만 보고 이해해서 설명했다.", "한국말을", 1);
    EXPECT_TRUE(hKo.found && hKo.fromDirectText && hKo.word == "한국말을");
    RectI rKoTrimmed = resolveDirectTextWordRect(hKo.lineWords, "한국말", hKo.wordRect.left + 10);
    EXPECT_EQ(rKoTrimmed.width(), 60); // Exact 3 syllables ("한국말"), excluding particle "을" (80px)!

    OcrHit hTr = runPick("Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var.", "öğrenmeye", 2);
    EXPECT_TRUE(hTr.found && hTr.fromDirectText && hTr.word == "öğrenmeye");

    OcrHit hEs = runPick("Hablando del equipo de promoción de la película después del estreno.", "promoción", 6);
    EXPECT_TRUE(hEs.found && hTr.fromDirectText && hEs.word == "promoción");

    // Single-line repeated token preserves exact cursor-anchored [[...]] occurrence in spatialLinesContext
    OcrHit hVi = runPick("Mình tới thành phố Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.", "thành phố năm", 1);
    EXPECT_TRUE(hVi.found && hVi.fromDirectText && hVi.word == "thành");
    EXPECT_EQ(hVi.spatialLinesContext,
              std::string("Mình tới thành phố Thành Đô, nhìn đúng kiểu [[thành]] phố năm 2050 luôn."));
    RectI rViCompound = resolveDirectTextWordRect(hVi.lineWords, "thành phố", hVi.wordRect.left + 5);
    EXPECT_EQ(rViCompound.width(), 90); // "thành" (50) + space (10) + "phố" (30)

    // French elision: full token picked, and sub-token "intelligence" resolves exact OS bounds without "L'"
    OcrHit hFr = runPick("L'intelligence artificielle transforme le monde.", "L'intelligence", 5);
    EXPECT_TRUE(hFr.found && hFr.fromDirectText && hFr.word == "L'intelligence");
    RectI rFrStem = resolveDirectTextWordRect(hFr.lineWords, "intelligence", hFr.wordRect.left + 50);
    EXPECT_EQ(rFrStem.width(), 120); // "intelligence" = 12 * 10px, excluding "L'" (20px)

    // Thai unspaced script with combining vowel/tone marks picks up cleanly & resolves compound span
    OcrHit hTh = runPick("เทคโนโลยีปัญญาประดิษฐ์กำลังเปลี่ยนโลก", "ปัญญาประดิษฐ์", 4);
    EXPECT_TRUE(hTh.found && hTh.fromDirectText && !hTh.word.empty());
    RectI rThCompound = resolveDirectTextWordRect(hTh.lineWords, "ปัญญาประดิษฐ์", hTh.wordRect.left + 5);
    EXPECT_TRUE(!rThCompound.empty() && rThCompound.width() >= 100);

    // Outward row-bounded scan & cancelFlag short-circuit (avoids wasted AX/UIA IPCs on wrapped rows)
    {
        const std::string softWrapped = "第一行测试文字内容非常长第二行中第三行尾巴文字内容很长";
        std::vector<uint32_t> cps;
        for (size_t pos = 0; pos < softWrapped.size(); ) cps.push_back(decodeUtf8Codepoint(softWrapped, pos));
        // Soft-wrap without '\n': [0..11) on row 0 (y=100), [11..15) on row 1 (y=130), [15..end) on row 2 (y=160)
        std::vector<RectI> rects(cps.size());
        for (size_t i = 0; i < cps.size(); ++i) {
            int row = (i < 11) ? 0 : ((i < 15) ? 1 : 2);
            int col = (row == 0) ? static_cast<int>(i) : ((row == 1) ? static_cast<int>(i - 11) : static_cast<int>(i - 15));
            rects[i] = { 100 + col * 20, 100 + row * 30, 120 + col * 20, 122 + row * 30 };
        }
        size_t queries = 0;
        std::atomic<bool> cancelFlag{ false };
        OcrPickupOptions opts{ { "zh" }, &cancelFlag };
        const size_t targetIdx = 13; // '行' on row 1
        OcrHit hWrap = resolveSelectableTextHit(
            cps, targetIdx, (rects[targetIdx].left + rects[targetIdx].right) / 2,
            (rects[targetIdx].top + rects[targetIdx].bottom) / 2, 96,
            [](const std::string&) { return false; }, opts,
            [&](size_t s, size_t e, RectI& out) -> bool {
                ++queries;
                if (s >= e || e > rects.size()) return false;
                out = rects[s];
                for (size_t k = s + 1; k < e; ++k) {
                    out.left = std::min(out.left, rects[k].left);
                    out.top = std::min(out.top, rects[k].top);
                    out.right = std::max(out.right, rects[k].right);
                    out.bottom = std::max(out.bottom, rects[k].bottom);
                }
                return true;
            });
        EXPECT_TRUE(hWrap.found);
        EXPECT_EQ(hWrap.lineWords.size(), static_cast<size_t>(4)); // Only row 1 ('第','二','行','中')
        // Must stop immediately upon seeing row 0 & row 2 instead of querying all +/-10 off-row chars
        EXPECT_TRUE(queries <= 8);

        // Pre-cancelled lookup performs 0 bounds queries
        queries = 0;
        cancelFlag.store(true, std::memory_order_release);
        OcrHit hCancel = resolveSelectableTextHit(
            cps, targetIdx, (rects[targetIdx].left + rects[targetIdx].right) / 2,
            (rects[targetIdx].top + rects[targetIdx].bottom) / 2, 96,
            [](const std::string&) { return false; }, opts,
            [&](size_t, size_t, RectI&) -> bool { ++queries; return true; });
        EXPECT_TRUE(!hCancel.found);
        EXPECT_EQ(queries, static_cast<size_t>(0));
    }
}

#ifdef _WIN32
void runLiveQwen35VerificationIfRequested(WinrtOcrEngine& realOcr,
                                          const std::wstring& dictPath,
                                          const std::wstring& histPath) {
    char* envBuf = nullptr;
    size_t envLen = 0;
    const bool wantLive = (_dupenv_s(&envBuf, &envLen, "HOVERDICT_RUN_LIVE_LLM_E2E") == 0 &&
                           envBuf && std::string(envBuf) == "1");
    if (envBuf) std::free(envBuf);
    if (!wantLive) return;

    const std::string srcDir = HOVERDICT_SOURCE_DIR;
    const std::string llamaExe = srcDir + "/release/runtime/llama-server.exe";
    const std::string modelPath = srcDir + "/release/models/qwen3.5-4b-q4_k_m/Qwen3.5-4B-Q4_K_M.gguf";
    const std::string mmprojPath = srcDir + "/release/models/qwen3.5-4b-q4_k_m/mmproj-F16.gguf";
    if (!fileExistsUtf8(llamaExe) || !fileExistsUtf8(modelPath) || !fileExistsUtf8(mmprojPath)) {
        std::cout << "[SKIP] Live Qwen3.5-4B E2E skipped (runtime/model not found under release/)\n";
        return;
    }

    std::cout << "[LIVE-E2E] Starting real llama-server + Qwen3.5-4B-Q4_K_M for user-level E2E verification...\n";
    ManagedLlamaConfig mCfg;
    applyIdealManagedLlamaDefaults(mCfg);
    mCfg.serverExe = llamaExe;
    mCfg.modelPath = modelPath;
    mCfg.mmprojPath = mmprojPath;
    mCfg.modelAlias = "qwen3.5-4b";
    mCfg.port = 18189;
    mCfg.ctxSize = 4096;
    mCfg.autoStart = true;

    LocalRuntimeManager runtimeMgr;
    std::string startErr;
    if (!runtimeMgr.ensureManagedLlamaReady(mCfg, nullptr, nullptr, &startErr)) {
        std::cerr << "[FAIL] Failed to start live llama-server: " << startErr << "\n";
        ++gFailures;
        return;
    }

    const std::string liveEndpoint = "http://127.0.0.1:" + std::to_string(mCfg.port) + "/v1/chat/completions";
    E2eUserSession liveSession;
    EXPECT_TRUE(liveSession.init(&realOcr, liveEndpoint, dictPath, histPath));
    liveSession.cfg.ai.provider = "builtin_local";
    liveSession.cfg.ai.endpoint = liveEndpoint;
    liveSession.cfg.ai.model = "qwen3.5-4b";
    liveSession.cfg.ai.visionEnabled = true;
    liveSession.cfg.ai.managedLlama = mCfg;
    liveSession.cfg.ai.timeoutMs = 35000;

    LiveSelectableTextWindow selWnd;
    EXPECT_TRUE(selWnd.create(/*useRichEdit=*/true));
    EXPECT_TRUE((GetWindowLongPtrW(selWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST) == 0);
    EXPECT_TRUE(MonitorFromWindow(selWnd.hwnd(), MONITOR_DEFAULTTONULL) == nullptr);

    // 1. LIVE Selectable Screenshot 1 (English UI "Show translation" with ZWJ/surrogate emojis & localized Japanese UI "翻訳を表示")
    for (const char* headerAndBanner : {
             "🐱🐾👨‍⚕️ 可愛い猫速報 @pwkwjwt · 7h\r\nShow translation\r\n",
             "可愛い猫速報 @pwkwjwt · 7時間\r\n翻訳を表示\r\n" }) {
        const std::string tweet1 =
            std::string(headerAndBanner) + "お医者さんが入ってきて\r\n注射だと察した猫";
        selWnd.setTextUtf8(tweet1, liveSession.capture);
        const RectI r = selWnd.measureSubstringScreenRect("医");
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 2, 35000));
        const auto card = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Tweet1 Selectable: headword='" << card.headword
                  << "' phonetic='" << liveSession.popup.dict.phonetic
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " sent='" << liveSession.popup.ai.sentence.text
                  << "' tr='" << liveSession.popup.ai.translation.text << "'\n";
        EXPECT_TRUE(liveSession.popup.ocrHit.fromDirectText);
        EXPECT_TRUE(card.headword == "お医者" || card.headword == "お医者さん" || card.headword == "医者");
        EXPECT_TRUE(liveSession.popup.ai.sentence.text.find("翻訳を表示") == std::string::npos);
        assertFullUserExperience(liveSession, cx, cy, {
            "Live_Selectable_JA_Tweet1", card.headword, "",
            "入ってきて", "察した猫", "ja-JP", "zh-CN", 2
        });
    }

    // 2. LIVE Selectable Screenshot 2 ("こういう一見すると...警戒\r\nされるようで\r\n本当に...") hovering '警戒'
    {
        const std::string tweet2 =
            "SpaceX株主 @hirosan1911 · 19h\r\nShow translation\r\n"
            "こういう一見するとすぐに美人とわかるのは明らかに罠だとわかるので警戒\r\n"
            "されるようで\r\n"
            "本当にどこにでもいるような素朴な人があてがわれる";
        liveSession.cfg.sourceLanguages = { "en" }; // Even default English-only sourceLanguages!
        selWnd.setTextUtf8(tweet2, liveSession.capture);
        const RectI r = selWnd.measureSubstringScreenRect("警戒");
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 2, 35000));
        const auto card = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Tweet2 Selectable: headword='" << card.headword
                  << "' phonetic='" << liveSession.popup.dict.phonetic
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " sent='" << liveSession.popup.ai.sentence.text
                  << "' tr='" << liveSession.popup.ai.translation.text << "'\n";
        EXPECT_TRUE(liveSession.popup.ocrHit.fromDirectText);
        EXPECT_TRUE(card.headword.find("警戒") != std::string::npos);
        EXPECT_TRUE(card.headword != "H" && card.headword != "h");
        assertFullUserExperience(liveSession, cx, cy, {
            "Live_Selectable_JA_Tweet2", card.headword, "",
            "こういう一見すると", "素朴な人があてがわれる", "ja-JP", "zh-CN", 2
        });
        liveSession.cfg.sourceLanguages = { "en", "ja", "zh", "ko", "tr", "es", "vi" };
    }

    // 3. LIVE Selectable Korean ("한국말을" -> LLM strips particle '을' to "한국말" without any C++ particle table!)
    {
        const std::string koTweet =
            "바둑뉴스 @baduk_kr · 3h\r\nShow translation\r\n"
            "바둑언어는 통해서 한국인의 한국말을 손짓만 보고 이해해서 설명했다.";
        selWnd.setTextUtf8(koTweet, liveSession.capture);
        const RectI r = selWnd.measureSubstringScreenRect("한국말");
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 2, 35000));
        const auto card = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Korean Selectable: headword='" << card.headword
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " sent='" << liveSession.popup.ai.sentence.text
                  << "' tr='" << liveSession.popup.ai.translation.text << "'\n";
        EXPECT_TRUE(liveSession.popup.ocrHit.fromDirectText);
        assertFullUserExperience(liveSession, cx, cy, {
            "Live_Selectable_KO_Hangukmal", "한국말", "",
            "한국인의 한국말을", "설명했다", "ko-KR", "zh-CN", 2
        });
    }

    // 4. LIVE Selectable Mixed Chinese+English Typo ("Juestic" -> "justice")
    {
        const std::string typoLine = "讲的不知所云，大家大喊 Juestic 并要求公平处理。";
        selWnd.setTextUtf8(typoLine, liveSession.capture);
        const RectI r = selWnd.measureSubstringScreenRect("Juestic");
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 0, 35000));
        const auto card = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Typo Selectable: headword='" << card.headword
                  << "' typoOriginal='" << liveSession.popup.dict.typoOriginal
                  << "' tr='" << liveSession.popup.ai.translation.text << "'\n";
        EXPECT_EQ(card.headword, std::string("justice"));
        EXPECT_EQ(liveSession.popup.dict.typoOriginal, std::string("Juestic"));
        EXPECT_TRUE(!liveSession.popup.ai.contextMeaning.empty());
        EXPECT_TRUE(liveSession.popup.ai.translation.text.empty());
        EXPECT_TRUE(liveSession.highlight.visible && liveSession.highlight.rect.contains(cx, cy, 24, 18));
        liveSession.popup.speakWord();
        EXPECT_EQ(resolveTtsLanguage(liveSession.popup.lastSpokenText, liveSession.popup.lastSpokenLangHint).bcp47,
                  std::string("en-US"));
    }

    selWnd.destroy();

    // 5. LIVE Pure-Image Screenshot 1 (NO selectable text -> real WinRT OCR + Qwen3.5-4B Vision!)
    {
        RenderedImageCard imgCard;
        imgCard.render({
            "可愛い猫速報 @pwkwjwt · 7h",
            "Show translation",
            "お医者さんが入ってきて",
            "注射だと察した猫"
        }, L"Yu Gothic UI", 28);
        liveSession.capture.canvas = imgCard.img;
        const RectI r = imgCard.measureWordRect(2, "医");
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 2, 35000));
        const auto card = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Tweet1 Image VLM: headword='" << card.headword
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " sent='" << liveSession.popup.ai.sentence.text
                  << "' tr='" << liveSession.popup.ai.translation.text << "'\n";
        EXPECT_TRUE(card.headword == "お医者" || card.headword == "お医者さん" || card.headword == "医者");
        assertFullUserExperience(liveSession, cx, cy, {
            "Live_Image_JA_Tweet1", card.headword, "",
            "入ってきて", "察した猫", "ja-JP", "zh-CN", 2
        });
    }

    // 6. LIVE Pure-Image Turkish (NO selectable text -> real en-US WinRT OCR + Qwen3.5-4B Vision diacritic repair!)
    {
        RenderedImageCard imgCard;
        imgCard.render({
            "Dil @tr_user · 5h",
            "Show translation",
            "Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var."
        }, L"Segoe UI", 26);
        liveSession.capture.canvas = imgCard.img;
        const RectI r = imgCard.measureWordRect(2, "öğrenmeye");
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 2, 35000));
        const auto card = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Turkish Image VLM: ocrWord='" << liveSession.popup.ocrHit.word
                  << "' headword='" << card.headword
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " tr='" << liveSession.popup.ai.translation.text << "'\n";
        assertFullUserExperience(liveSession, cx, cy, {
            "Live_Image_TR_Ogrenmeye", "öğrenmeye", "",
            "Japonca öğrenmeye", "kelimesi var", "tr-TR", "zh-CN", 2
        });
    }

    // 7. LIVE Pure-Image Screenshot 2 (NO selectable text -> real WinRT OCR + Qwen3.5-4B Vision, zero bogus 'H'!)
    {
        RenderedImageCard imgCard;
        imgCard.render({
            "SpaceX株主 @hirosan1911 · 19h",
            "Show translation",
            "こういう一見するとすぐに美人とわかるのは明らかに罠だとわかるので警戒",
            "されるようで",
            "本当にどこにでもいるような素朴な人があてがわれる"
        }, L"Yu Gothic UI", 26);
        liveSession.capture.canvas = imgCard.img;
        const RectI r = imgCard.measureWordRect(2, "警戒");
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 2, 35000));
        const auto card = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Tweet2 Image VLM: ocrWord='" << liveSession.popup.ocrHit.word
                  << "' headword='" << card.headword
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " sent='" << liveSession.popup.ai.sentence.text
                  << "' tr='" << liveSession.popup.ai.translation.text << "'\n";
        EXPECT_TRUE(card.headword != "H" && card.headword != "h");
        EXPECT_TRUE(card.headword.find("警戒") != std::string::npos);
        assertFullUserExperience(liveSession, cx, cy, {
            "Live_Image_JA_Tweet2", card.headword, "",
            "こういう一見すると", "素朴な人があてがわれる", "ja-JP", "zh-CN", 2
        });
    }

    // 8. LIVE Pure-Image Spanish (including inverted '¿...?' + English target-language translation verification!)
    {
        RenderedImageCard imgCard;
        imgCard.render({
            "Cine @es_cine · 2h",
            "Show translation",
            "¿Qué opinas del equipo de promoción de la película después del estreno?"
        }, L"Segoe UI", 26);
        liveSession.capture.canvas = imgCard.img;
        const RectI r = imgCard.measureWordRect(2, "promoción");
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 2, 35000));
        const auto card = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Spanish->ZH Image VLM: ocrWord='" << liveSession.popup.ocrHit.word
                  << "' headword='" << card.headword
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " sent='" << liveSession.popup.ai.sentence.text
                  << "' tr='" << liveSession.popup.ai.translation.text << "'\n";
        assertFullUserExperience(liveSession, cx, cy, {
            "Live_Image_ES_Promocion_ZH", "promoción", "",
            "equipo de promoción", "estreno", "es-ES", "zh-CN", 2
        });

        // Also test non-Chinese targetLanguage ("English") end-to-end like an English-speaking user!
        liveSession.cfg.uiLanguage = "en";
        liveSession.cfg.targetLanguage = "English";
        EXPECT_TRUE(liveSession.hoverLikeUser(cx, cy, 2, 35000));
        const auto cardEn = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Spanish->EN Image VLM: headword='" << cardEn.headword
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " tr='" << liveSession.popup.ai.translation.text << "'\n";
        assertFullUserExperience(liveSession, cx, cy, {
            "Live_Image_ES_Promocion_EN", "promoción", "",
            "equipo de promoción", "estreno", "es-ES", "en-US", 2
        });
        liveSession.cfg.uiLanguage = "zh-Hans";
        liveSession.cfg.targetLanguage = "Simplified Chinese";
    }

    // 9. LIVE Pure-Image Korean & Vietnamese (NO selectable text, NO Korean/Vietnamese WinRT OCR pack!)
    {
        RenderedImageCard imgCard;
        imgCard.render({
            "뉴스 @kr_news · 1h",
            "Show translation",
            "트럼프 대통령은 오늘 기자회견에서 지금 상황을 설명했다."
        }, L"Malgun Gothic", 26);
        liveSession.capture.canvas = imgCard.img;
        const RectI rKo = imgCard.measureWordRect(2, "기자회견");
        const int cxKo = (rKo.left + rKo.right) / 2, cyKo = (rKo.top + rKo.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cxKo, cyKo, 2, 35000));
        const auto koCard = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Korean Image VLM: headword='" << koCard.headword
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " sent='" << liveSession.popup.ai.sentence.text
                  << "' tr='" << liveSession.popup.ai.translation.text << "'\n";
        assertFullUserExperience(liveSession, cxKo, cyKo, {
            "Live_Image_KO_Gijahoegyeon", "기자회견", "",
            "기자회견에서", "설명했다", "ko-KR", "zh-CN", 2
        });

        imgCard.render({
            "Du Lịch @vi_travel · 1h",
            "Show translation",
            "Mình tới thành phố Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn."
        }, L"Segoe UI", 26);
        liveSession.capture.canvas = imgCard.img;
        const RectI rVi = imgCard.measureWordRect(2, "thành");
        const int cxVi = (rVi.left + rVi.right) / 2, cyVi = (rVi.top + rVi.bottom) / 2;
        EXPECT_TRUE(liveSession.hoverLikeUser(cxVi, cyVi, 2, 35000));
        const auto viCard = liveSession.popup.buildCardModel();
        std::cout << "[LIVE-E2E] Vietnamese Image VLM: ocrWord='" << liveSession.popup.ocrHit.word
                  << "' headword='" << viCard.headword
                  << "' align=" << liveSession.popup.ai.alignments.size()
                  << " tr='" << liveSession.popup.ai.translation.text << "'\n";
        EXPECT_TRUE(viCard.headword == "thành phố" || viCard.headword == "thành");
        assertFullUserExperience(liveSession, cxVi, cyVi, {
            "Live_Image_VI_ThanhPho", viCard.headword, "",
            "thành phố Thành Đô", "2050", "vi-VN", "zh-CN", 2
        });
    }

    liveSession.shutdown();
    liveSession.dictMgr.loadFromPaths({});
    runtimeMgr.stopManagedLlama();
}
#endif // _WIN32

} // namespace

void testEndToEndMultilingualUserJourneys() {
    // 0. Translation quality validator & pipeline regressions:
    //    - Catches code-switched / leaked source grammar & scripts across both non-Latin and Latin targets
    //    - Spanish ¿ / ¡ opening punctuation is NEVER misclassified as mojibake
    //    - General OS Traditional Chinese detection works without any hardcoded 15-char list
    //    - Artificial LLM spaces outside [[...]] inside unspaced/particle-attached words are stripped
    EXPECT_TRUE(translationHasUntranslatedSourceLeak(
        "お医者さんが入ってきて注射だと察した猫",
        "猫が「兽医来了，是注射」だと察した。",
        "Simplified Chinese"));
    EXPECT_TRUE(translationHasUntranslatedSourceLeak(
        "오늘 기자회견에서 상황을 설명했다.",
        "今天在 기자회견에서 解释了情况。",
        "Simplified Chinese"));
    EXPECT_TRUE(translationHasUntranslatedSourceLeak(
        "She remained resilient despite the setback.",
        "She remained 坚韧 despite the setback.",
        "Simplified Chinese"));
    EXPECT_TRUE(translationHasUntranslatedSourceLeak(
        "Hablando del equipo de promoción de la película después del estreno.",
        "正在谈论电影首映后的 equipo de promoción 团队。",
        "Simplified Chinese"));
    EXPECT_TRUE(translationHasUntranslatedSourceLeak(
        "Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var.",
        "Japonca learning çalışıyorum and these çocukların ayrı bir word var.",
        "English"));
    EXPECT_TRUE(translationHasUntranslatedSourceLeak(
        "Mình tới thành phố Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.",
        "I arrived at thành phố Chengdu, looking just like a 2050 city.",
        "English"));
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "お医者さんが入ってきて注射だと察した猫",
        "猫察觉到兽医进来了，是要打针。",
        "Simplified Chinese"));
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var.",
        "I am trying to learn Japanese and these children have a separate word.",
        "English"));
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "Two mice were only injected with iGluSnFR3 and were included in some analyses.",
        "仅对两只小鼠注射了 iGluSnFR3 并将其纳入部分分析。",
        "Simplified Chinese"));
    // Preserved Hanyu Pinyin / romanizations inside Japanese/CJK sentences and short CLI commands must NOT be flagged as leaks
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "女の中国人：熊猫妹(xióng māo mèi,パンダの女の子)",
        "中国女性：熊猫妹(xióng māo mèi，熊猫女孩)",
        "Simplified Chinese"));
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "樱花妹(yīng huā mèi, 桜っ子)",
        "樱花妹(yīng huā mèi，樱花女孩)",
        "Simplified Chinese"));
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "Run npm install before building the project.",
        "在构建项目之前运行 npm install。",
        "Simplified Chinese"));
    // Non-CJK scripts with parenthetical romanization, single accented loanwords, and quoted titles must NOT false-positive
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "Москва (Moskva, столица)",
        "莫斯科 (Moskva，首都)",
        "Simplified Chinese"));
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "We met at a quiet café near the station.",
        "我们在车站附近一家安静的 café 见面。",
        "Simplified Chinese"));
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "Elle a envoyé son résumé hier.",
        "She sent her résumé yesterday.",
        "English"));
    EXPECT_TRUE(!translationHasUntranslatedSourceLeak(
        "The classic song \"la vie en rose\" remains iconic.",
        "经典歌曲“la vie en rose”至今仍是标志性作品。",
        "Simplified Chinese"));

    // Spanish inverted ¿ / ¡ must never trigger mojibake or garbled-OCR rejection
    EXPECT_TRUE(!looksLikeMojibakeToken("¿Qué"));
    EXPECT_TRUE(!looksLikeMojibakeToken("¿Dónde"));
    EXPECT_TRUE(!looksLikeMojibakeToken("¡Increíble!"));
    EXPECT_TRUE(!looksLikeGarbledOcrText("¿Qué opinas del equipo de promoción de la película?"));
    EXPECT_EQ(cleanLookupToken("¿Qué"), std::string("Qué"));
    EXPECT_EQ(cleanLookupToken("¡Increíble!"), std::string("Increíble"));

    // OS-level Traditional Chinese detection without hardcoded character lists
    EXPECT_EQ(resolveTtsLanguage("點開設定視窗調整醫藥與字型", "").bcp47, std::string("zh-TW"));
    EXPECT_EQ(resolveTtsLanguage("点开设置窗口调整医药与字体", "").bcp47, std::string("zh-CN"));

    // Artificial space cleanup around [[...]] in unspaced & particle-attached sentences/translations
    EXPECT_EQ(parseHighlightMarkers("猫察觉到 [[兽医]] 进来了。").text, std::string("猫察觉到兽医进来了。"));
    EXPECT_EQ(parseHighlightMarkers("お [[医者]] さんが入ってきて").text, std::string("お医者さんが入ってきて"));
    {
        OcrHit koRef;
        koRef.found = true;
        koRef.word = "기자회견을";
        koRef.sentence = "트럼프 대통령은 오늘 기자회견에서 지금 상황을 설명했다.";
        AiExplainResult koParsed;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"기자회견","lang":"ko","phonetic":"kidʑaɦweɡjʌn","lemma":"","dict_def":"n. 记者会","context_meaning":"记者招待会","in_sentence":true,"sentence":"트럼프 대통령은 오늘 [[기자회견]] 에서 지금 상황을 설명했다.","translation":"特朗普总统在今天的[[记者会]]上解释了目前的情况。","highlight_in_translation":"记者会"})",
            koRef, koParsed));
        EXPECT_EQ(koParsed.sentence.text, std::string("트럼프 대통령은 오늘 기자회견에서 지금 상황을 설명했다."));
    }

    // 1. Cross-platform selectable-text resolver + exact OS box unioning
    testSelectableTextResolverCrossPlatform();

#ifdef _WIN32
    platform::ScopedThreadInit comInit(true);
    WinrtOcrEngine realOcr;

    const std::wstring dictPath = tempTestDirW() + L"hoverdict_e2e_user_journey.hdict";
    const std::wstring histPath = tempTestDirW() + L"hoverdict_e2e_user_history.json";
    removeFileIfExistsW(histPath);
    {
        std::vector<HdictRawEntry> entries = {
            { "h",           "H",           "eɪtʃ",           "",     "", "[计] 硬件, 高度\n[医] 氢", "H" },
            { "the",         "the",         "ðə",             "gk",   "", "art. 这；那",             "the" },
            { "justice",     "justice",     "ˈdʒʌstɪs",       "cet4", "", "n. 正义；公平",           "justice" },
            // Chinese CC-CEDICT homograph traps that MUST NEVER pollute Japanese lookups!
            { "医",          "医",          "yi1",            "",     "", "n. 医生；医学",           "医" },
            { "注射",        "注射",        "zhu4 she4",      "",     "", "v. 注射；打针",           "注射" },
            { "警戒",        "警戒",        "jing3 jie4",     "",     "", "v. 警戒；防备",           "警戒" },
            { "美人",        "美人",        "mei3 ren2",      "",     "", "n. 美人；美女",           "美人" },
        };
        std::string err;
        EXPECT_TRUE(writeHdictFile(dictPath, "CC-CEDICT", std::move(entries), err));
    }

    E2eLlmServer server;
    EXPECT_TRUE(server.start([](const std::string&) { return "{}"; }));

    E2eUserSession session;
    EXPECT_TRUE(session.init(&realOcr, server.chatUrl(), dictPath, histPath));

    // =========================================================================
    // TRACK A: REAL SELECTABLE TEXT WINDOW (UIA IUIAutomationTextPattern + Win32 EDIT)
    // Zero OCR errors, zero Vision image overhead on prose, exact OS highlight bounds!
    // =========================================================================
    {
        LiveSelectableTextWindow selWnd;
        EXPECT_TRUE(selWnd.create(/*useRichEdit=*/true));
        EXPECT_TRUE((GetWindowLongPtrW(selWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST) == 0);
        EXPECT_TRUE(MonitorFromWindow(selWnd.hwnd(), MONITOR_DEFAULTTONULL) == nullptr);

        // A1. Screenshot 1 ("お医者さんが入ってきて\r\n注射だと察した猫") — including localized non-English header/banner
        // Verifies:
        //  - Direct UIA selectable pickup (`fromDirectText == true`, `!sawVisionImage`)
        //  - `[above]`/`[CUR]`/`[below]` spatial lines preserve line boundaries & 'て' at end of line 1
        //  - Stage-1 half-Japanese code-switched output ("猫が「[[兽医]]来了，是注射」だと察した。")
        //    is caught by output quality validation and recovered via MT pass into 100% pure Chinese!
        //  - Highlight expands from '医' to exact OS 3-char bounds of 'お医者'!
        {
            const std::string tweet1 =
                "可愛い猫速報 7時間前\r\n翻訳を表示\r\nお医者さんが入ってきて\r\n注射だと察した猫";
            selWnd.setTextUtf8(tweet1, session.capture);

            std::atomic<bool> sawVisionImage{ false };
            std::atomic<bool> promptPreservedTe{ false };
            std::atomic<bool> promptHadNaturalLines{ false };
            std::atomic<int> mtRecoveryCalls{ 0 };
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("image_url") != std::string::npos) sawVisionImage.store(true);
                if (body.find("入ってきて") != std::string::npos) promptPreservedTe.store(true);
                if (body.find("翻訳を表示\\nお[[医者]]さんが入ってきて\\n注射だと察した猫") != std::string::npos) {
                    promptHadNaturalLines.store(true);
                }
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"お医者","t":"兽医"},{"s":"入ってきて","t":"进来了"},{"s":"注射","t":"打针"},{"s":"察した","t":"察觉到"},{"s":"猫","t":"猫"}]})";
                }
                if (body.find("Please accurately translate") != std::string::npos ||
                    body.find("Translate the following sentence 100%") != std::string::npos) {
                    mtRecoveryCalls.fetch_add(1);
                    return "猫察觉到[[兽医]]进来了，是要打针。";
                }
                return R"({"word":"お医者","lang":"ja","phonetic":"おいしゃ","lemma":"","dict_def":"n. 医生（兽医）","context_meaning":"兽医（此处指给猫打针的兽医）","in_sentence":true,"sentence":"[[お医者]]さんが入ってきて注射だと察した猫","translation":"猫が「[[兽医]]来了，是注射」だと察した。","highlight_in_translation":"兽医"})";
            });

            const RectI rMed = selWnd.measureSubstringScreenRect("医");
            const RectI rOishaExact = selWnd.measureSubstringScreenRect("お医者");
            const int cx = (rMed.left + rMed.right) / 2, cy = (rMed.top + rMed.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cx, cy, 4));
            EXPECT_TRUE(session.popup.ocrHit.fromDirectText);
            EXPECT_TRUE(!sawVisionImage.load()); // Zero Vision overhead on selectable prose!
            EXPECT_TRUE(promptPreservedTe.load()); // 'て' preserved in prompt sent to LLM!
            EXPECT_TRUE(promptHadNaturalLines.load()); // Exact multi-line boundaries delivered to LLM without artificial prefix noise!
            EXPECT_TRUE(mtRecoveryCalls.load() >= 1); // Code-switched output caught & recovered!
            assertFullUserExperience(session, cx, cy, {
                "Selectable_JA_Tweet1_Oisha", "お医者", "",
                "お医者さんが入ってきて", "注射だと察した猫", "ja-JP", "zh-CN", 4
            });
            EXPECT_TRUE(std::abs(session.highlight.rect.left - rOishaExact.left) <= 4);
            EXPECT_TRUE(std::abs(session.highlight.rect.right - rOishaExact.right) <= 4);

            // Hover pure-Kanji "注射" on line 2 -> strips mismatched CC-CEDICT Chinese Pinyin "zhù shè" & speaks "ja-JP"
            const RectI rChuusha = selWnd.measureSubstringScreenRect("注射");
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"お医者","t":"兽医"},{"s":"入ってきて","t":"进来"},{"s":"注射","t":"打针"},{"s":"察した","t":"察觉到"},{"s":"猫","t":"猫"}]})";
                }
                return R"({"word":"注射","lang":"","phonetic":"zhù shè","lemma":"","dict_def":"v. 注射；打针","context_meaning":"打针（给猫注射）","in_sentence":true,"sentence":"お医者さんが入ってきて[[注射]]だと察した猫","translation":"猫察觉到兽医进来是要[[打针]]。","highlight_in_translation":"打针"})";
            });
            const int cx2 = (rChuusha.left + rChuusha.right) / 2, cy2 = (rChuusha.top + rChuusha.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cx2, cy2, 4));
            assertFullUserExperience(session, cx2, cy2, {
                "Selectable_JA_Tweet1_Chuusha", "注射", "",
                "お医者さんが入ってきて", "注射だと察した猫", "ja-JP", "zh-CN", 4
            });
            EXPECT_TRUE(session.popup.dict.phonetic.empty());
        }

        // A2. Screenshot 2 ("SpaceX株主 @hirosan1911 · 19h\r\n...\r\n警戒\r\nされるようで\r\n本当に...")
        // Even with default English-only `sourceLanguages = {"en"}`, selectable pickup gets "警戒" with 0% error!
        {
            const std::string tweet2 =
                "SpaceX株主 @hirosan1911 · 19h\r\nShow translation\r\n"
                "こういう一見するとすぐに美人とわかるのは明らかに罠だとわかるので警戒\r\n"
                "されるようで\r\n"
                "本当にどこにでもいるような素朴な人があてがわれる";
            session.cfg.sourceLanguages = { "en" };
            selWnd.setTextUtf8(tweet2, session.capture);

            std::atomic<bool> promptHadAll3Lines{ false };
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("こういう一見すると") != std::string::npos &&
                    body.find("されるようで") != std::string::npos &&
                    body.find("素朴な人があてがわれる") != std::string::npos) {
                    promptHadAll3Lines.store(true);
                }
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"一見","t":"一眼"},{"s":"美人","t":"美女"},{"s":"罠","t":"陷阱"},{"s":"警戒","t":"警惕"},{"s":"素朴","t":"朴素"}]})";
                }
                return R"({"word":"警戒","lang":"ja","phonetic":"けいかい","lemma":"","dict_def":"n./v. 警戒；警惕","context_meaning":"警惕；戒备","in_sentence":true,"sentence":"こういう一見するとすぐに美人とわかるのは明らかに罠だとわかるので[[警戒]]されるようで本当にどこにでもいるような素朴な人があてがわれる","translation":"这种一眼看上去就能认出是美女的明显是陷阱，容易引起[[警惕]]，所以实际上会安排随处可见的朴素之人。","highlight_in_translation":"警惕"})";
            });

            const RectI rKeikai = selWnd.measureSubstringScreenRect("警戒");
            const int cx = (rKeikai.left + rKeikai.right) / 2, cy = (rKeikai.top + rKeikai.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cx, cy, 4));
            EXPECT_TRUE(session.popup.ocrHit.fromDirectText);
            EXPECT_EQ(session.popup.ocrHit.word, std::string("警戒")); // NEVER "H"!
            EXPECT_TRUE(promptHadAll3Lines.load());
            assertFullUserExperience(session, cx, cy, {
                "Selectable_JA_Tweet2_Keikai", "警戒", "",
                "こういう一見すると", "素朴な人があてがわれる", "ja-JP", "zh-CN", 4
            });
            session.cfg.sourceLanguages = { "en", "ja", "zh", "ko", "tr", "es", "vi" };
        }

        // A3. Korean Selectable Text ("한국말을" -> LLM strips particle '을' -> exact OS 3-syllable highlight "한국말"
        //     + cross-script Romanized lemma stripped + single-bracket "[이]"/"[这个]" stripped!)
        {
            const std::string koTweet =
                "바둑뉴스 @baduk_kr · 3h\r\nShow translation\r\n"
                "바둑언어는 통해서 한국인의 한국말을 손짓만 보고 이해해서 설명했다.";
            selWnd.setTextUtf8(koTweet, session.capture);

            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"한국인","t":"韩国人"},{"s":"한국말","t":"韩语"},{"s":"손짓","t":"手势"},{"s":"이해해서","t":"理解"},{"s":"설명했다","t":"解释了"}]})";
                }
                return R"({"word":"한국말","lang":"ko","phonetic":"hɑnɡuŋmɑl","lemma":"hangukmal","dict_def":"n. 韩语；韩国话","context_meaning":"韩语（韩国人的语言）","in_sentence":true,"sentence":"바둑언어는 통해서 한국인의 [[한국말]]을 손짓만 보고 이해해서 설명했다.","translation":"围棋语言是相通的，仅凭手势就能理解韩国人的[[韩语]]并作出了解释。","highlight_in_translation":"韩语"})";
            });

            const RectI rFullToken = selWnd.measureSubstringScreenRect("한국말을");
            const RectI rStemOnly = selWnd.measureSubstringScreenRect("한국말");
            const int cx = (rStemOnly.left + rStemOnly.right) / 2, cy = (rStemOnly.top + rStemOnly.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cx, cy, 4));
            EXPECT_TRUE(session.popup.ocrHit.fromDirectText);
            EXPECT_EQ(session.popup.ocrHit.word, std::string("한국말을"));
            assertFullUserExperience(session, cx, cy, {
                "Selectable_KO_Hangukmal", "한국말", "",
                "한국인의 한국말을", "설명했다.", "ko-KR", "zh-CN", 4
            });
            EXPECT_TRUE(session.popup.dict.lemma.empty()); // Romanized "hangukmal" stripped!
            EXPECT_TRUE(session.highlight.rect.width() < rFullToken.width() - 6); // Excludes particle '을'!
            EXPECT_TRUE(std::abs(session.highlight.rect.right - rStemOnly.right) <= 4);

            // Single-bracket marker cleanup (`[이]` / `[这个]`)
            const std::string koSingle = "이 영상은 진짜 볼 때마다 말이 안 돼.";
            selWnd.setTextUtf8(koSingle, session.capture);
            const RectI rI = selWnd.measureSubstringScreenRect("이 ");
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"이","t":"这个"},{"s":"영상","t":"视频"},{"s":"진짜","t":"真的"}]})";
                }
                return R"({"word":"이","lang":"ko","phonetic":"i","lemma":"","dict_def":"det. 这，这个","context_meaning":"这个（指示代词）","in_sentence":true,"sentence":"[이] 영상은 진짜 볼 때마다 말이 안 돼.","translation":"[这个] 视频真的每次看都觉得不可思议。","highlight_in_translation":"这个"})";
            });
            EXPECT_TRUE(session.hoverLikeUser(rI.left + 6, (rI.top + rI.bottom) / 2));
            assertFullUserExperience(session, rI.left + 6, (rI.top + rI.bottom) / 2, {
                "Selectable_KO_SingleBracket", "이", "",
                "이 영상은 진짜", "말이 안 돼.", "ko-KR", "zh-CN", 2
            });
        }

        // A4. Turkish, Spanish, Vietnamese, and Mixed Chinese+English Typo on Classic Win32 EDIT control fallback!
        selWnd.destroy();
        EXPECT_TRUE(selWnd.create(/*useRichEdit=*/false)); // Also verifies classic Win32 EDIT EM_CHARFROMPOS path!
        EXPECT_TRUE((GetWindowLongPtrW(selWnd.hwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST) == 0);
        EXPECT_TRUE(MonitorFromWindow(selWnd.hwnd(), MONITOR_DEFAULTTONULL) == nullptr);

        {
            // Turkish selectable text: exact "öğrenmeye", zero OCR diacritic corruption, self-echo phonetic stripped
            const std::string trText = "Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var.";
            selWnd.setTextUtf8(trText, session.capture);
            const RectI rOgr = selWnd.measureSubstringScreenRect("öğrenmeye");
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"Japonca","t":"日语"},{"s":"öğrenmeye","t":"学习"},{"s":"çalışıyorum","t":"正在努力"},{"s":"kelimesi","t":"词汇"}]})";
                }
                return R"({"word":"öğrenmeye","lang":"tr","phonetic":"øːɾenmeˈje","lemma":"öğrenmek","dict_def":"v. 学习","context_meaning":"学习（此处指学习日语）","in_sentence":true,"sentence":"Japonca [[öğrenmeye]] çalışıyorum ve bu çocukların ayrı bir kelimesi var.","translation":"我正在努力[[学习]]日语，而且孩子们有专门的词汇。","highlight_in_translation":"学习"})";
            });
            const int cx = (rOgr.left + rOgr.right) / 2, cy = (rOgr.top + rOgr.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cx, cy, 4));
            EXPECT_TRUE(session.popup.ocrHit.fromDirectText);
            EXPECT_EQ(session.popup.ocrHit.word, std::string("öğrenmeye"));
            assertFullUserExperience(session, cx, cy, {
                "Selectable_TR_Ogrenmeye", "öğrenmeye", "",
                "Japonca öğrenmeye", "kelimesi var.", "tr-TR", "zh-CN", 3
            });
            EXPECT_TRUE(normalizePhoneticForWord("çocukların", "çocuk-lar-ın").empty());

            // Spanish selectable text: exact "promoción"
            const std::string esText = "Hablando del equipo de promoción de la película después del estreno.";
            selWnd.setTextUtf8(esText, session.capture);
            const RectI rProm = selWnd.measureSubstringScreenRect("promoción");
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"Hablando","t":"谈论"},{"s":"equipo","t":"团队"},{"s":"promoción","t":"宣传"},{"s":"película","t":"电影"},{"s":"estreno","t":"首映"}]})";
                }
                return R"({"word":"promoción","lang":"es","phonetic":"pɾomoˈθjon","lemma":"","dict_def":"n. 宣传；推广","context_meaning":"宣传推广（电影宣发团队）","in_sentence":true,"sentence":"Hablando del equipo de [[promoción]] de la película después del estreno.","translation":"正在谈论电影首映后的[[宣传]]团队。","highlight_in_translation":"宣传"})";
            });
            const int cxEs = (rProm.left + rProm.right) / 2, cyEs = (rProm.top + rProm.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cxEs, cyEs, 4));
            EXPECT_TRUE(session.popup.ocrHit.fromDirectText);
            EXPECT_EQ(session.popup.ocrHit.word, std::string("promoción"));
            assertFullUserExperience(session, cxEs, cyEs, {
                "Selectable_ES_Promocion", "promoción", "",
                "equipo de promoción", "después del estreno.", "es-ES", "zh-CN", 4
            });

            // Vietnamese selectable text: hovering "thành" -> LLM expands compound "thành phố" + exact 2-word OS rect
            const std::string viText = "Mình tới thành phố Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.";
            selWnd.setTextUtf8(viText, session.capture);
            const RectI rThanh = selWnd.measureSubstringScreenRect("thành ");
            const RectI rThanhPho = selWnd.measureSubstringScreenRect("thành phố");
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"Mình","t":"我"},{"s":"tới","t":"来到"},{"s":"thành phố","t":"城市"},{"s":"Thành Đô","t":"成都"},{"s":"năm 2050","t":"2050年"}]})";
                }
                return R"({"word":"thành phố","lang":"vi","phonetic":"tʰaːɲ˨˩ fo˧˥","lemma":"","dict_def":"n. 城市；都市","context_meaning":"城市","in_sentence":true,"sentence":"Mình tới [[thành phố]] Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.","translation":"我来到了成都这座[[城市]]，看起来简直就像2050年的城市一样。","highlight_in_translation":"城市"})";
            });
            const int cxVi = rThanh.left + 12, cyVi = (rThanh.top + rThanh.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cxVi, cyVi, 4));
            EXPECT_TRUE(session.popup.ocrHit.fromDirectText);
            assertFullUserExperience(session, cxVi, cyVi, {
                "Selectable_VI_ThanhPho", "thành phố", "",
                "Mình tới thành phố Thành Đô", "năm 2050 luôn.", "vi-VN", "zh-CN", 4
            });
            EXPECT_TRUE(std::abs(session.highlight.rect.right - rThanhPho.right) <= 6);

            // Mixed Chinese+English spelling typo ("Juestic" -> "justice")
            const std::string zhEnLine = "讲的不知所云，大家大喊 Juestic 并要求公平处理。";
            selWnd.setTextUtf8(zhEnLine, session.capture);
            const RectI rTypo = selWnd.measureSubstringScreenRect("Juestic");
            server.setHandler([&](const std::string&) -> std::string {
                return R"({"context_meaning":"正义（此处指观众高呼要求正义）","typo_of":"Juestic","word":"justice","lang":"en","phonetic":"ˈdʒʌstɪs","lemma":"","dict_def":"n. 正义；公平","in_sentence":true,"sentence":"讲的不知所云，大家大喊 [[Juestic]] 并要求公平处理。","translation":"","highlight_in_translation":""})";
            });
            const int cxTy = (rTypo.left + rTypo.right) / 2, cyTy = (rTypo.top + rTypo.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cxTy, cyTy, 0));
            EXPECT_TRUE(session.popup.ocrHit.fromDirectText);
            EXPECT_EQ(session.popup.ocrHit.word, std::string("Juestic"));
            const auto typoCard = session.popup.buildCardModel();
            EXPECT_EQ(typoCard.headword, std::string("justice"));
            EXPECT_EQ(session.popup.dict.typoOriginal, std::string("Juestic"));
            EXPECT_TRUE(session.popup.ai.translation.text.empty());
            session.popup.speakWord();
            EXPECT_EQ(resolveTtsLanguage(session.popup.lastSpokenText, session.popup.lastSpokenLangHint).bcp47,
                      std::string("en-US"));
            EXPECT_EQ(session.history.items().front().query, std::string("justice"));
        }

        selWnd.destroy();
    }

    // =========================================================================
    // TRACK B: REAL PURE-PIXEL IMAGE OCR (`targetRootHwnd == 0`, NO selectable text!)
    // Real WinRT OCR on rendered TrueType bitmaps + Vision/LLM repair + quality validation!
    // =========================================================================
    {
        RenderedImageCard imgCard;

        // B1. Image Screenshot 2 ("こういう一見すると...警戒\nされるようで\n本当に...")
        // Real WinRT OCR on rendered pixels MUST NEVER return bogus "H" (`[计] 硬件`) and MUST attach Vision!
        {
            imgCard.render({
                "SpaceX株主 @hirosan1911 · 19h",
                "Show translation",
                "こういう一見するとすぐに美人とわかるのは明らかに罠だとわかるので警戒",
                "されるようで",
                "本当にどこにでもいるような素朴な人があてがわれる"
            }, L"Yu Gothic UI", 26);
            session.capture.canvas = imgCard.img;

            std::atomic<bool> sawVisionImage{ false };
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("image_url") != std::string::npos) sawVisionImage.store(true);
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"一見","t":"一眼"},{"s":"美人","t":"美女"},{"s":"罠","t":"陷阱"},{"s":"警戒","t":"警惕"},{"s":"素朴","t":"朴素"}]})";
                }
                return R"({"word":"警戒","lang":"ja","phonetic":"けいかい","lemma":"","dict_def":"n./v. 警戒；警惕","context_meaning":"警惕；戒备","in_sentence":true,"sentence":"こういう一見するとすぐに美人とわかるのは明らかに罠だとわかるので[[警戒]]されるようで本当にどこにでもいるような素朴な人があてがわれる","translation":"这种一眼看上去就能认出是美女的明显是陷阱，容易引起[[警惕]]，所以实际上会安排随处可见的朴素之人。","highlight_in_translation":"警惕"})";
            });

            const RectI rKeikai = imgCard.measureWordRect(2, "警戒");
            const int cx = (rKeikai.left + rKeikai.right) / 2, cy = (rKeikai.top + rKeikai.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cx, cy, 4));
            EXPECT_TRUE(!session.popup.ocrHit.fromDirectText);
            EXPECT_TRUE(session.popup.ocrHit.word != "H" && session.popup.ocrHit.word != "h");
            EXPECT_TRUE(sawVisionImage.load());
            assertFullUserExperience(session, cx, cy, {
                "Image_JA_Tweet2_Keikai", "警戒", "",
                "こういう一見すると", "素朴な人があてがわれる", "ja-JP", "zh-CN", 4
            });
        }

        // B2. Image Turkish ("öğrenmeye") & Image Spanish ("promoción") & Image Vietnamese ("thành phố")
        // Real en-US WinRT OCR reads rendered image pixels -> escalates to Vision -> LLM repairs diacritics cleanly!
        {
            imgCard.render({
                "Dil @tr_user · 5h",
                "Show translation",
                "Japonca öğrenmeye çalışıyorum ve bu çocukların ayrı bir kelimesi var."
            }, L"Segoe UI", 26);
            session.capture.canvas = imgCard.img;

            std::atomic<bool> sawVisionTr{ false };
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("image_url") != std::string::npos) sawVisionTr.store(true);
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"Japonca","t":"日语"},{"s":"öğrenmeye","t":"学习"},{"s":"çalışıyorum","t":"正在努力"},{"s":"kelimesi","t":"词汇"}]})";
                }
                return R"({"word":"öğrenmeye","lang":"tr","phonetic":"øːɾenmeˈje","lemma":"öğrenmek","dict_def":"v. 学习","context_meaning":"学习（此处指学习日语）","in_sentence":true,"sentence":"Japonca [[öğrenmeye]] çalışıyorum ve bu çocukların ayrı bir kelimesi var.","translation":"我正在努力[[学习]]日语，而且孩子们有专门的词汇。","highlight_in_translation":"学习"})";
            });
            const RectI rOgr = imgCard.measureWordRect(2, "öğrenmeye");
            const int cxTr = (rOgr.left + rOgr.right) / 2, cyTr = (rOgr.top + rOgr.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cxTr, cyTr, 3));
            EXPECT_TRUE(!session.popup.ocrHit.fromDirectText);
            EXPECT_TRUE(sawVisionTr.load());
            assertFullUserExperience(session, cxTr, cyTr, {
                "Image_TR_Ogrenmeye", "öğrenmeye", "",
                "Japonca öğrenmeye", "kelimesi var.", "tr-TR", "zh-CN", 3
            });

            imgCard.render({
                "Cine @es_cine · 2h",
                "Show translation",
                "Hablando del equipo de promoción de la película después del estreno."
            }, L"Segoe UI", 26);
            session.capture.canvas = imgCard.img;
            std::atomic<bool> sawVisionEs{ false };
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("image_url") != std::string::npos) sawVisionEs.store(true);
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"Hablando","t":"谈论"},{"s":"equipo","t":"团队"},{"s":"promoción","t":"宣传"},{"s":"película","t":"电影"},{"s":"estreno","t":"首映"}]})";
                }
                return R"({"word":"promoción","lang":"es","phonetic":"pɾomoˈθjon","lemma":"","dict_def":"n. 宣传；推广","context_meaning":"宣传推广（电影宣发团队）","in_sentence":true,"sentence":"Hablando del equipo de [[promoción]] de la película después del estreno.","translation":"正在谈论电影首映后的[[宣传]]团队。","highlight_in_translation":"宣传"})";
            });
            const RectI rProm = imgCard.measureWordRect(2, "promoción");
            const int cxEs = (rProm.left + rProm.right) / 2, cyEs = (rProm.top + rProm.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cxEs, cyEs, 4));
            EXPECT_TRUE(!session.popup.ocrHit.fromDirectText);
            EXPECT_TRUE(sawVisionEs.load());
            assertFullUserExperience(session, cxEs, cyEs, {
                "Image_ES_Promocion", "promoción", "",
                "equipo de promoción", "después del estreno.", "es-ES", "zh-CN", 4
            });

            imgCard.render({
                "Du Lịch @vi_travel · 1h",
                "Show translation",
                "Mình tới thành phố Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn."
            }, L"Segoe UI", 26);
            session.capture.canvas = imgCard.img;
            std::atomic<bool> sawVisionVi{ false };
            server.setHandler([&](const std::string& body) -> std::string {
                if (body.find("image_url") != std::string::npos) sawVisionVi.store(true);
                if (body.find("\"S: ") != std::string::npos) {
                    return R"({"a":[{"s":"Mình","t":"我"},{"s":"tới","t":"来到"},{"s":"thành phố","t":"城市"},{"s":"Thành Đô","t":"成都"},{"s":"năm 2050","t":"2050年"}]})";
                }
                return R"({"word":"thành phố","lang":"vi","phonetic":"tʰaːɲ˨˩ fo˧˥","lemma":"","dict_def":"n. 城市；都市","context_meaning":"城市","in_sentence":true,"sentence":"Mình tới [[thành phố]] Thành Đô, nhìn đúng kiểu thành phố năm 2050 luôn.","translation":"我来到了成都这座[[城市]]，看起来简直就像2050年的城市一样。","highlight_in_translation":"城市"})";
            });
            const RectI rThanh = imgCard.measureWordRect(2, "thành");
            const int cxVi = (rThanh.left + rThanh.right) / 2, cyVi = (rThanh.top + rThanh.bottom) / 2;
            EXPECT_TRUE(session.hoverLikeUser(cxVi, cyVi, 4));
            EXPECT_TRUE(!session.popup.ocrHit.fromDirectText);
            EXPECT_TRUE(sawVisionVi.load());
            assertFullUserExperience(session, cxVi, cyVi, {
                "Image_VI_ThanhPho", "thành phố", "",
                "Mình tới thành phố Thành Đô", "năm 2050 luôn.", "vi-VN", "zh-CN", 4
            });
        }
    }

    session.shutdown();
    server.stop();
    session.dictMgr.loadFromPaths({});

    // =========================================================================
    // TRACK C: OPTIONAL LIVE `llama-server.exe` + `qwen3.5-4b` E2E VERIFICATION
    // =========================================================================
    runLiveQwen35VerificationIfRequested(realOcr, dictPath, histPath);

    removeFileIfExistsW(dictPath);
    removeFileIfExistsW(histPath);
#endif // _WIN32
}
