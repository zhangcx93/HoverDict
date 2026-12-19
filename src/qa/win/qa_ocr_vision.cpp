#include "qa/win/qa_helpers.h"
#include "ai/ai_client.h"
#include "common/utf8.h"

#include <chrono>
#include <vector>

namespace hoverdict {
namespace qa {

namespace {

enum class MockSceneKind { GameMenu = 0, MusicApp = 1, WebGitHub = 2, OutlinedCjkVideo = 3 };

LRESULT CALLBACK visualContextWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m != WM_PAINT && m != WM_PRINTCLIENT) return DefWindowProcW(h, m, w, l);
    PAINTSTRUCT ps{};
    HDC dc = (m == WM_PAINT) ? BeginPaint(h, &ps) : reinterpret_cast<HDC>(w);
    if (!dc) {
        if (m == WM_PAINT) EndPaint(h, &ps);
        return 0;
    }
    RECT rc{};
    GetClientRect(h, &rc);
    int kind = static_cast<int>(GetWindowLongPtrW(h, GWLP_USERDATA));
    SetBkMode(dc, TRANSPARENT);

    auto drawTxt = [&](const wchar_t* txt, int x, int y, int sz, int weight, COLORREF col) {
        HFONT f = CreateFontW(-sz, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, f);
        SetTextColor(dc, col);
        TextOutW(dc, x, y, txt, static_cast<int>(wcslen(txt)));
        SelectObject(dc, old);
        DeleteObject(f);
    };
    auto fillBox = [&](int l, int t, int r, int b, COLORREF col) {
        HBRUSH br = CreateSolidBrush(col);
        RECT rr{ l, t, r, b };
        FillRect(dc, &rr, br);
        DeleteObject(br);
    };

    if (kind == static_cast<int>(MockSceneKind::GameMenu)) {
        fillBox(0, 0, rc.right, rc.bottom, RGB(14, 16, 24));
        fillBox(420, 70, 880, 440, RGB(28, 34, 48));
        fillBox(440, 90, 860, 420, RGB(38, 44, 62));
        drawTxt(L"ELDEN RING", 90, 46, 42, FW_BOLD, RGB(224, 194, 118));
        drawTxt(L"SHADOW OF THE ERDTREE", 92, 98, 16, FW_SEMIBOLD, RGB(178, 154, 102));
        drawTxt(L"Continue", 110, 166, 24, FW_NORMAL, RGB(195, 200, 212));
        fillBox(92, 212, 310, 258, RGB(52, 46, 30));
        drawTxt(L"Play", 110, 222, 26, FW_BOLD, RGB(248, 232, 178));
        drawTxt(L"Load Game", 110, 276, 24, FW_NORMAL, RGB(195, 200, 212));
        drawTxt(L"Settings", 110, 328, 24, FW_NORMAL, RGB(195, 200, 212));
        drawTxt(L"Quit", 110, 380, 24, FW_NORMAL, RGB(195, 200, 212));
        drawTxt(L"NEW CAMPAIGN  |  CO-OP MULTIPLAYER", 468, 240, 20, FW_SEMIBOLD, RGB(210, 190, 138));
        drawTxt(L"Press Enter to Start   |   Esc to Exit", 92, 462, 16, FW_NORMAL, RGB(130, 138, 156));
    } else if (kind == static_cast<int>(MockSceneKind::MusicApp)) {
        fillBox(0, 0, rc.right, rc.bottom, RGB(18, 18, 22));
        fillBox(0, 0, 210, rc.bottom - 96, RGB(12, 12, 15));
        fillBox(0, rc.bottom - 96, rc.right, rc.bottom, RGB(26, 28, 34));
        drawTxt(L"Spotify", 24, 24, 24, FW_BOLD, RGB(30, 215, 96));
        drawTxt(L"Home", 24, 76, 18, FW_NORMAL, RGB(210, 210, 215));
        drawTxt(L"Search", 24, 112, 18, FW_NORMAL, RGB(165, 165, 172));
        drawTxt(L"Your Library", 24, 148, 18, FW_NORMAL, RGB(165, 165, 172));
        drawTxt(L"Liked Songs", 24, 198, 16, FW_NORMAL, RGB(130, 135, 145));
        drawTxt(L"Discover Weekly", 24, 228, 16, FW_NORMAL, RGB(130, 135, 145));
        fillBox(246, 36, 406, 196, RGB(46, 82, 140));
        drawTxt(L"ALBUM", 290, 102, 22, FW_BOLD, RGB(220, 236, 255));
        drawTxt(L"Midnight City", 432, 62, 34, FW_BOLD, RGB(246, 248, 252));
        drawTxt(L"M83  -  Hurry Up, We're Dreaming  -  2011  -  4:03", 434, 114, 17, FW_NORMAL, RGB(176, 182, 194));
        fillBox(246, 226, 354, 272, RGB(30, 215, 96));
        drawTxt(L"Play", 276, 236, 24, FW_BOLD, RGB(12, 18, 14));
        drawTxt(L"Shuffle", 380, 238, 20, FW_NORMAL, RGB(200, 206, 216));
        drawTxt(L"Add to Queue", 482, 238, 20, FW_NORMAL, RGB(200, 206, 216));
        drawTxt(L"Midnight City - M83", 24, rc.bottom - 62, 17, FW_SEMIBOLD, RGB(235, 238, 244));
        drawTxt(L"01:42", 340, rc.bottom - 38, 15, FW_NORMAL, RGB(165, 170, 180));
        fillBox(392, rc.bottom - 31, 690, rc.bottom - 26, RGB(70, 74, 84));
        fillBox(392, rc.bottom - 31, 520, rc.bottom - 26, RGB(30, 215, 96));
        drawTxt(L"04:03", 704, rc.bottom - 38, 15, FW_NORMAL, RGB(165, 170, 180));
        drawTxt(L"Prev    Pause    Next    Repeat", 420, rc.bottom - 74, 17, FW_NORMAL, RGB(205, 210, 220));
    } else if (kind == static_cast<int>(MockSceneKind::OutlinedCjkVideo)) {
        fillBox(0, 0, rc.right, rc.bottom, RGB(206, 194, 175));
        auto drawOutlined = [&](const wchar_t* txt, int x, int y, int sz, COLORREF fillCol) {
            HFONT f = CreateFontW(-sz, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Microsoft YaHei");
            HGDIOBJ old = SelectObject(dc, f);
            SetTextColor(dc, RGB(12, 12, 12));
            for (int dy = -3; dy <= 3; ++dy) {
                for (int dx = -3; dx <= 3; ++dx) {
                    if (dx * dx + dy * dy > 10) continue;
                    TextOutW(dc, x + dx, y + dy, txt, static_cast<int>(wcslen(txt)));
                }
            }
            SetTextColor(dc, fillCol);
            TextOutW(dc, x, y, txt, static_cast<int>(wcslen(txt)));
            SelectObject(dc, old);
            DeleteObject(f);
        };
        drawOutlined(L"\x71A5", 90,  86, 52, RGB(252, 244, 130));  // 熥
        drawOutlined(L"\x826E", 162, 86, 52, RGB(252, 244, 130));  // 艮
        drawOutlined(L"\x8585", 234, 86, 52, RGB(252, 244, 130));  // 薅
        drawOutlined(L"\x76B4", 306, 86, 52, RGB(252, 244, 130));  // 皴
        drawOutlined(L"\x82F6", 378, 86, 52, RGB(236, 86, 86));    // 苶
        drawOutlined(L"\x300A\x5E84\x5B50\x00B7\x9F50\x7269\x8BBA\x300B", 90, 210, 44, RGB(120, 235, 210));
        drawOutlined(L"\x82F6", 140, 290, 52, RGB(236, 86, 86));   // 苶
        drawOutlined(L"\x7136\x75B2\x5F79", 196, 290, 52, RGB(120, 235, 210)); // 然疲役
    } else {
        fillBox(0, 0, rc.right, rc.bottom, RGB(13, 17, 23));
        fillBox(0, 0, rc.right, 112, RGB(22, 27, 34));
        drawTxt(L"GitHub", 28, 20, 20, FW_BOLD, RGB(240, 246, 252));
        drawTxt(L"microsoft / vscode", 120, 20, 22, FW_SEMIBOLD, RGB(88, 166, 255));
        drawTxt(L"Public", 344, 24, 15, FW_NORMAL, RGB(139, 148, 158));
        fillBox(530, 18, 636, 52, RGB(33, 38, 45));
        drawTxt(L"Watch", 554, 24, 18, FW_SEMIBOLD, RGB(230, 237, 243));
        fillBox(652, 18, 756, 52, RGB(33, 38, 45));
        drawTxt(L"Fork", 682, 24, 18, FW_SEMIBOLD, RGB(230, 237, 243));
        fillBox(772, 18, 876, 52, RGB(33, 38, 45));
        drawTxt(L"Star", 802, 24, 18, FW_SEMIBOLD, RGB(230, 237, 243));
        drawTxt(L"Code", 36, 76, 18, FW_SEMIBOLD, RGB(240, 246, 252));
        drawTxt(L"Issues", 118, 76, 18, FW_NORMAL, RGB(139, 148, 158));
        drawTxt(L"Pull requests", 206, 76, 18, FW_NORMAL, RGB(139, 148, 158));
        drawTxt(L"Actions", 348, 76, 18, FW_NORMAL, RGB(139, 148, 158));
        drawTxt(L"README.md  -  Visual Studio Code Repository", 36, 154, 20, FW_NORMAL, RGB(201, 209, 217));
    }
    if (m == WM_PAINT) EndPaint(h, &ps);
    return 0;
}

void runMultilingualChecks(QaAppContext& ctx, Reporter& rep, const std::wstring& outDir, bool healthy) {
    TextWindow mlWnd;
    TextWindowSpec spec{ 160, 140, 1020, 200, 40, 44, 40, 36, RGB(24, 28, 38), RGB(236, 240, 248), 28, L"Segoe UI", L"HoverDict ML QA" };
    if (!mlWnd.create(ctx.hInst, spec)) return;

    auto runLine = [&](const std::wstring& line, const std::wstring& pre, const std::wstring& tok,
                       const std::vector<std::string>& srcs, const std::string& tgt,
                       CapturedImage& img, OcrHit& hit, AiExplainResult& ai) {
        mlWnd.setText(line, 120);
        auto [tx, ty] = mlWnd.measureWordCenter(0, pre, tok);
        runCaptureOcrAi(ctx, tx, ty, srcs, tgt, healthy, img, hit, ai);
    };

    // (a) Chinese -> English
    {
        CapturedImage img; OcrHit hit; AiExplainResult ai;
        runLine(L"\x6DF1\x5EA6\x5B66\x4E60\x4E2D\x7684\x795E\x7ECF\x7F51\x7EDC\x5EFA\x6A21\x5927\x5E45\x63D0\x5347\x4E86\x7FFB\x8BD1\x8D28\x91CF\x3002",
                L"\x6DF1\x5EA6\x5B66\x4E60\x4E2D\x7684", L"\x795E\x7ECF\x7F51\x7EDC", { "zh", "en" }, "English", img, hit, ai);
        rep.check("Live ZH->EN OCR + Vision", hit.found && (!healthy || (ai.ok && !ai.translation.text.empty())),
                  "ocr='" + hit.word + "' aiWord='" + ai.word + "' tr='" + ai.translation.text + "'");
        if (healthy && ai.ok) {
            AppConfig c = ctx.cfg; c.uiLanguage = "en"; c.targetLanguage = "English"; c.theme = "dark";
            DictEntry de = ctx.dictMgr.lookup(ai.word.empty() ? hit.word : ai.word);
            if (!de.found) de.headword = de.queriedWord = ai.word.empty() ? hit.word : ai.word;
            ctx.popup.showOffline(31, de, hit, img, c, true);
            ctx.popup.applyAiResult(31, ai, &de);
            ctx.popup.finishAnimationsNow();
            std::string dispPh = ctx.popup.displayedPhonetic();
            bool hasNoToneDigits = dispPh.find_first_of("12345") == std::string::npos;
            bool hasNoSlashes = dispPh.find('/') == std::string::npos;
            ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_23_ml_zh_to_en.png", 0x181C26);
            ctx.popup.hide();
            rep.check("Chinese Pinyin gap-fill & proper tone-mark notation (no digits/slashes)",
                      !dispPh.empty() && hasNoToneDigits && hasNoSlashes,
                      "word='" + (ai.word.empty() ? hit.word : ai.word) + "' pinyin='" + dispPh + "'");
        }
    }
    // (b) English -> Turkish
    {
        CapturedImage img; OcrHit hit; AiExplainResult ai;
        runLine(L"High-speed networks have become ubiquitous across major cities.",
                L"High-speed networks have become ", L"ubiquitous", { "en", "tr" }, "Turkish", img, hit, ai);
        rep.check("Live EN->TR OCR + Vision",
                  hit.found && toLowerAscii(hit.word) == "ubiquitous" && (!healthy || (ai.ok && !ai.translation.text.empty())),
                  "ocr='" + hit.word + "' tr='" + ai.translation.text + "'");
        if (healthy && ai.ok) {
            AppConfig c = ctx.cfg; c.uiLanguage = "tr"; c.targetLanguage = "Turkish"; c.theme = "dark";
            snapshotPopup(ctx, 32, ctx.dictMgr.lookup("ubiquitous"), hit, img, ai, c, outDir + L"\\qa_24_ml_en_to_tr.png", 0x181C26);
        }
    }
    // (c) Turkish -> English
    {
        CapturedImage img; OcrHit hit; AiExplainResult ai;
        runLine(L"Modern yapay zeka algoritmalar\x0131 karma\x015F\x0131k metinleri h\x0131zla \x00E7\x00F6z\x00FCmleyebilir.",
                L"Modern yapay zeka ", L"algoritmalar\x0131", { "tr", "en" }, "English", img, hit, ai);
        rep.check("Live TR->EN OCR + Vision",
                  (!healthy && hit.found) || (healthy && ai.ok && !ai.word.empty() && !ai.translation.text.empty()),
                  "ocr='" + hit.word + "' aiWord='" + ai.word + "' tr='" + ai.translation.text + "'");
        if (healthy && ai.ok) {
            AppConfig c = ctx.cfg; c.uiLanguage = "tr"; c.targetLanguage = "English"; c.theme = "light";
            DictEntry de; de.headword = de.queriedWord = ai.word;
            ctx.popup.showOffline(33, de, hit, img, c, true);
            ctx.popup.applyAiResult(33, ai, &de);
            ctx.popup.finishAnimationsNow();
            std::string trPh = ctx.popup.displayedPhonetic();
            ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_25_ml_tr_to_en.png", 0xF1F3F7);
            ctx.popup.hide();
            rep.check("Non-English (Turkish) LLM phonetic IPA gap-fill",
                      !trPh.empty() && trPh.front() == '/' && trPh.back() == '/',
                      "word='" + ai.word + "' phonetic='" + trPh + "' lemma='" + ai.lemma + "'");
        }
    }
    // (d) Math & Code
    {
        CapturedImage img; OcrHit hit; AiExplainResult ai;
        runLine(L"L(\x03B8) = \x2211_i \x03B1_i log p(y_i|x_i) defines the regularized objective.",
                L"L(\x03B8) = \x2211_i \x03B1_i log p(y_i|x_i) defines the ", L"regularized",
                { "en" }, "Simplified Chinese", img, hit, ai);
        rep.check("Live Math-surrounded word OCR + Vision",
                  hit.found && toLowerAscii(hit.word) == "regularized" && (!healthy || ai.ok),
                  "ocr='" + hit.word + "' tr='" + ai.translation.text + "'");

        runLine(L"result = dictMgr_.compute_gradient(loss_tensor);",
                L"result = dictMgr_.compute_", L"gradient", { "en" }, "Simplified Chinese", img, hit, ai);
        rep.check("Live Code-surrounded word OCR + Vision",
                  hit.found && toLowerAscii(hit.word) == "gradient" && (!healthy || ai.ok),
                  "ocr='" + hit.word + "' tr='" + ai.translation.text + "'");
    }
    // (e) Unselected Arabic Vision Fallback + Loading Popup UX
    {
        std::wstring arLine = L"\x0627\x0644\x0630\x0643\x0627\x0621 \x0627\x0644\x0627\x0635\x0637\x0646\x0627\x0639\x064A \x064A\x063A\x064A\x0631 \x0627\x0644\x0639\x0627\x0644\x0645.";
        std::wstring arWord = L"\x0627\x0644\x0630\x0643\x0627\x0621";
        mlWnd.setText(arLine, 120);
        auto [arX, arY] = mlWnd.measureRtlWordCenter(arLine, arWord);
        CapturedImage img; OcrHit hit; AiExplainResult ai;
        runCaptureOcrAi(ctx, arX, arY, { "en", "zh", "tr" }, "English", healthy, img, hit, ai, true);

        AppConfig fbCfg = ctx.cfg; fbCfg.uiLanguage = "en"; fbCfg.targetLanguage = "English"; fbCfg.theme = "dark";
        ctx.popup.showVisionFallbackPending(34, img, fbCfg);
        ctx.popup.finishAnimationsNow();
        bool loadingShown = ctx.popup.isVisible() && ctx.popup.isVisionFallbackPending();
        ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_26_fallback_loading.png", 0x181C26);
        bool hlUpdated = !healthy;
        RectI locatedArRect{};
        if (healthy && ai.ok && !ai.word.empty()) {
            DictEntry de; de.headword = de.queriedWord = ai.word;
            locatedArRect = locateWordRectAtCursor(img, ai.word);
            if (!locatedArRect.empty()) {
                WordBackdropStyle bg = analyzeWordBackdrop(img, locatedArRect);
                WordHighlightAnchor anc; anc.enableContentWatch = false;
                ctx.popup.updateAnchorWordRect(34, locatedArRect);
                ctx.wordHighlight.showWord(34, locatedArRect, img.dpi, img.monitorRect,
                                           bg, WordContentSignature{}, anc, 100.0f, true);
                ctx.wordHighlight.finishAnimationsNow();
                hlUpdated = ctx.wordHighlight.isVisible() &&
                            locatedArRect.contains(arX, arY, 12, 12);
                ctx.wordHighlight.saveCompositeOnImagePng(outDir + L"\\qa_27_fallback_arabic_highlight.png", img);
            }
            ctx.popup.applyAiResult(34, ai, &de);
            ctx.popup.finishAnimationsNow();
            ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_27_fallback_arabic_resolved.png", 0x181C26);
        }
        bool resolvedOk = !healthy || (ai.ok && !ai.word.empty() && !ctx.popup.isVisionFallbackPending() && ctx.popup.displayedHeadword() == ai.word);
        ctx.wordHighlight.hideImmediate();
        ctx.popup.hide();
        rep.check("Unselected Arabic Vision Fallback + Loading Popup + Highlight UX", !hit.found && loadingShown && resolvedOk && hlUpdated,
                  "ocrDeferred=" + std::to_string(!hit.found) + " ocrWord='" + hit.word + "'" +
                  " loadingShown=" + std::to_string(loadingShown) + " hlUpdated=" + std::to_string(hlUpdated) +
                  " rect=" + std::to_string(locatedArRect.width()) + "x" + std::to_string(locatedArRect.height()) +
                  " aiWord='" + ai.word + "' tr='" + ai.translation.text + "'");
    }
    // (f) Offline dict missing-phonetic gap-fill ('neuroplasticity' in ECDICT has no phonetic -> LLM fills IPA)
    //     + Chinese term missing from CC-CEDICT ('大模型' -> LLM fills tone-marked Pinyin & definition)
    if (healthy) {
        CapturedImage img; OcrHit hit; AiExplainResult ai;
        runLine(L"Adult brains retain remarkable neuroplasticity throughout life.",
                L"Adult brains retain remarkable ", L"neuroplasticity", { "en" }, "Simplified Chinese", img, hit, ai);
        DictEntry npDict = ctx.dictMgr.lookup("neuroplasticity");
        bool offlineMissingPh = npDict.found && npDict.phonetic.empty();
        AppConfig c = ctx.cfg; c.uiLanguage = "zh-Hans"; c.targetLanguage = "Simplified Chinese"; c.theme = "dark";
        ctx.popup.showOffline(35, npDict, hit, img, c, true);
        std::string beforePh = ctx.popup.displayedPhonetic();
        ctx.popup.applyAiResult(35, ai);
        ctx.popup.finishAnimationsNow();
        std::string afterPh = ctx.popup.displayedPhonetic();
        ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_45_gapfill_phonetic_dark.png", 0x181C26);
        ctx.popup.hide();
        rep.check("Offline ECDICT missing-phonetic gap-fill ('neuroplasticity')",
                  ai.ok && (!offlineMissingPh || (beforePh.empty() && !afterPh.empty() && afterPh.front() == '/')),
                  "before='" + beforePh + "' after='" + afterPh + "'");

        CapturedImage zhImg; OcrHit zhHit; AiExplainResult zhAi;
        runLine(L"\x8FD9\x4E2A\x5927\x6A21\x578B\x5728\x591A\x8BED\x8A00\x7406\x89E3\x4E0A\x8868\x73B0\x51FA\x8272\x3002",
                L"\x8FD9\x4E2A", L"\x5927\x6A21\x578B", { "zh", "en" }, "English", zhImg, zhHit, zhAi);
        DictEntry llmDict = ctx.dictMgr.lookup("\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B");
        if (!llmDict.found) llmDict.headword = llmDict.queriedWord = zhAi.word.empty() ? "\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B" : zhAi.word;
        AppConfig cZh = ctx.cfg; cZh.uiLanguage = "en"; cZh.targetLanguage = "English"; cZh.theme = "light";
        ctx.popup.showOffline(36, llmDict, zhHit, zhImg, cZh, true);
        ctx.popup.applyAiResult(36, zhAi, &llmDict);
        ctx.popup.finishAnimationsNow();
        std::string zhFillPh = ctx.popup.displayedPhonetic();
        ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_46_gapfill_pinyin_light.png", 0xF1F3F7);
        ctx.popup.hide();
        rep.check("Missing-from-CEDICT Chinese word LLM Pinyin gap-fill ('\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B')",
                  zhAi.ok && !zhFillPh.empty() && zhFillPh.find_first_of("12345") == std::string::npos &&
                  zhFillPh.find('/') == std::string::npos,
                  "word='" + zhAi.word + "' pinyin='" + zhFillPh + "'");
    }
}

void runVisualContextAndPaperChecks(QaAppContext& ctx, Reporter& rep, const std::wstring& outDir, bool healthy) {
    static constexpr wchar_t kCtxCls[] = L"HoverDict_QaVisualContextWnd";
    WNDCLASSEXW cwc{ sizeof(cwc) };
    cwc.lpfnWndProc = visualContextWndProc;
    cwc.hInstance = ctx.hInst;
    cwc.lpszClassName = kCtxCls;
    RegisterClassExW(&cwc);

    HWND ctxWnd = CreateWindowExW(WS_EX_TOPMOST, kCtxCls, L"Elden Ring",
                                  WS_POPUP | WS_VISIBLE, 140, 110, 920, 520, nullptr, nullptr, ctx.hInst, nullptr);

    struct SceneCheck {
        MockSceneKind kind;
        const wchar_t* winTitle;
        int relX, relY;
        const char* expectWord;
        const char* uiLang;
        const char* theme;
        uint32_t bgRgb;
        uint64_t reqId;
        const wchar_t* pngName;
        const char* checkName;
        std::vector<const char*> expectedMeaningSubstrs;
    };
    const SceneCheck scenes[] = {
        { MockSceneKind::GameMenu, L"Elden Ring", 136, 236, "play", "zh-Hans", "dark", 0x10141C, 40,
          L"\\qa_40_ctx_game_play_dark.png", "Visual Context: Game Menu 'Play' -> Start Game & NO sentence box",
          { "\xE6\xB8\xB8\xE6\x88\x8F", "\xE5\xBC\x80\xE5\xA7\x8B", "\xE6\xB8\xB8\xE7\x8E\xA9" } },
        { MockSceneKind::MusicApp, L"Spotify - Now Playing", 300, 249, "play", "zh-Hans", "light", 0xF1F3F7, 41,
          L"\\qa_41_ctx_music_play_light.png", "Visual Context: Music App 'Play' -> Playback & NO sentence box",
          { "\xE6\x92\xAD\xE6\x94\xBE" } },
        { MockSceneKind::WebGitHub, L"microsoft/vscode - GitHub - Google Chrome", 704, 34, "fork", "en", "dark", 0x0D1117, 42,
          L"\\qa_42_ctx_github_fork_dark.png", "Visual Context: GitHub Web UI 'Fork' -> Repo context & NO sentence box", {} }
    };

    for (const auto& sc : scenes) {
        SetWindowTextW(ctxWnd, sc.winTitle);
        SetWindowLongPtrW(ctxWnd, GWLP_USERDATA, static_cast<LONG_PTR>(sc.kind));
        InvalidateRect(ctxWnd, nullptr, TRUE);
        UpdateWindow(ctxWnd);
        pumpMessages(140);

        CapturedImage img; OcrHit hit; AiExplainResult ai;
        runCaptureOcrAi(ctx, 140 + sc.relX, 110 + sc.relY, { "en", "zh" }, "Simplified Chinese", healthy, img, hit, ai);
        bool ocrOk = hit.found && toLowerAscii(hit.word) == sc.expectWord && !hit.hasSentenceContext;
        bool aiNoSent = !healthy || (ai.ok && !ai.contextMeaning.empty() && !ai.hasSentence());
        bool aiCtxOk = !healthy || sc.expectedMeaningSubstrs.empty();
        if (healthy && !sc.expectedMeaningSubstrs.empty()) {
            for (const char* sub : sc.expectedMeaningSubstrs) {
                if (ai.contextMeaning.find(sub) != std::string::npos) { aiCtxOk = true; break; }
            }
        }
        bool popupNoSentBox = true;
        if (healthy && ai.ok) {
            AppConfig c = ctx.cfg; c.uiLanguage = sc.uiLang; c.targetLanguage = "Simplified Chinese"; c.theme = sc.theme;
            ctx.popup.showOffline(sc.reqId, ctx.dictMgr.lookup(hit.word), hit, img, c, true);
            ctx.popup.applyAiResult(sc.reqId, ai);
            ctx.popup.finishAnimationsNow();
            popupNoSentBox = !ctx.popup.hasSentenceBox() && ctx.popup.sentenceSpeakerRectDip().empty();
            ctx.popup.saveCardSnapshotPng(outDir + sc.pngName, sc.bgRgb);
            ctx.popup.hide();
        }
        rep.check(sc.checkName, ocrOk && aiNoSent && aiCtxOk && popupNoSentBox,
                  "win='" + img.context.windowTitle + "' ocr='" + hit.word +
                  "' hasSent=" + std::to_string(hit.hasSentenceContext) +
                  " aiHasSent=" + std::to_string(ai.hasSentence()) +
                  " noBox=" + std::to_string(popupNoSentBox) + " meaning='" + ai.contextMeaning + "'");
    }

    // (4) Word-order inversion highlight alignment regression
    if (healthy) {
        TextWindow paperWnd;
        TextWindowSpec ps{ 160, 140, 920, 210, 36, 36, 36, 36, RGB(252, 252, 252), RGB(18, 22, 28), 24, L"Georgia", L"Neuroscience Paper - PDF" };
        paperWnd.create(ctx.hInst, ps,
            L"Surprisingly, among synapses with the poorest population coupling, a second\r\n"
            L"population of coactive synapses was discovered that was also associated with\r\n"
            L"tuft spikes and functionally selective for task-outcome.");
        auto [tx, ty] = paperWnd.measureWordCenter(2, L"tuft spikes and functionally selective for ", L"task-outcome");
        CapturedImage pImg; OcrHit pHit; AiExplainResult pAi;
        runCaptureOcrAi(ctx, tx, ty, { "en", "zh" }, "Simplified Chinese", true, pImg, pHit, pAi);

        std::string hlStr;
        if (!pAi.translation.highlights.empty()) {
            const auto& sp = pAi.translation.highlights[0];
            if (sp.start + sp.length <= pAi.translation.text.size()) hlStr = pAi.translation.text.substr(sp.start, sp.length);
        }
        bool ocrTaskOk = pHit.found && toLowerAscii(pHit.word) == "task-outcome" && pHit.hasSentenceContext;
        bool notWrongNeighbor = !hlStr.empty() && hlStr.find("\xE9\x80\x89\xE6\x8B\xA9") == std::string::npos;
        bool matchesTaskOutcome = hlStr.find("\xE4\xBB\xBB\xE5\x8A\xA1") != std::string::npos ||
                                  hlStr.find("\xE7\xBB\x93\xE6\x9E\x9C") != std::string::npos ||
                                  toLowerAscii(hlStr).find("task") != std::string::npos;
        if (pAi.ok) {
            AppConfig c = ctx.cfg; c.uiLanguage = "zh-Hans"; c.targetLanguage = "Simplified Chinese"; c.theme = "light";
            DictEntry de = ctx.dictMgr.lookup(pHit.word);
            if (!de.found) de.headword = de.queriedWord = pHit.word;
            snapshotPopup(ctx, 43, de, pHit, pImg, pAi, c, outDir + L"\\qa_43_highlight_task_outcome_light.png", 0xF1F3F7);
        }
        rep.check("Highlight alignment on word-order inversion ('selective for task-outcome')",
                  ocrTaskOk && pAi.ok && notWrongNeighbor && matchesTaskOutcome,
                  "ocr='" + pHit.word + "' hl='" + hlStr + "' tr='" + pAi.translation.text + "' meaning='" + pAi.contextMeaning + "'");
    }

    // (5) Scientific identifier OCR + full sentence translation regression
    {
        TextWindow sciWnd;
        TextWindowSpec ss{ 150, 140, 880, 230, 36, 32, 36, 32, RGB(252, 252, 252), RGB(18, 22, 28), 22, L"Georgia", L"Zotero - Neuroscience Paper.pdf" };
        sciWnd.create(ctx.hInst, ss,
            L"Cre-dependent adeno-associated viral vectors (pAAV9-hSyn-FLEX-\r\n"
            L"iGluSnFR3-v857-SGZ 175182, pAAV1-Syn-Flex-NES-jRGECO1a-\r\n"
            L"WPRE-SV40 100853; Addgene) were injected into ALM. Two mice\r\n"
            L"(n = 12 sessions) were only injected with iGluSnFR3 and were included\r\n"
            L"in some analyses. Three 100 nl injections were delivered in a pattern.");
        auto [gx, gy] = sciWnd.measureWordCenter(3, L"(n = 12 sessions) were only injected with ", L"iGluSnFR3");
        auto [ix, iy] = sciWnd.measureWordCenter(3, L"(n = 12 sessions) were only injected with iGluSnFR3 and were ", L"included");

        CapturedImage sImg, incImg; OcrHit sHit, incHit; AiExplainResult sAi, dummyAi;
        runCaptureOcrAi(ctx, ix, iy, { "en", "zh" }, "Simplified Chinese", false, incImg, incHit, dummyAi);
        runCaptureOcrAi(ctx, gx, gy, { "en", "zh" }, "Simplified Chinese", healthy, sImg, sHit, sAi);

        bool ocrGluOk = sHit.found && sHit.word == "iGluSnFR3" && sHit.hasSentenceContext &&
                        sHit.sentence.find("Two mice") != std::string::npos && sHit.sentence.find("analyses") != std::string::npos;
        bool ocrIncOk = incHit.found && toLowerAscii(incHit.word) == "included" && incHit.hasSentenceContext &&
                        incHit.sentence.find("iGluSnFR3") != std::string::npos;
        bool aiFullSentOk = !healthy || (sAi.ok && sAi.hasSentence() && !sAi.sentence.text.empty() && !sAi.translation.text.empty());
        bool popupHasBox = true;
        if (healthy && sAi.ok) {
            AppConfig c = ctx.cfg; c.uiLanguage = "zh-Hans"; c.targetLanguage = "Simplified Chinese"; c.theme = "light";
            DictEntry de = ctx.dictMgr.lookup(sHit.word);
            if (!de.found) de.headword = de.queriedWord = sHit.word;
            ctx.popup.showOffline(44, de, sHit, sImg, c, true);
            ctx.popup.applyAiResult(44, sAi);
            ctx.popup.finishAnimationsNow();
            popupHasBox = ctx.popup.hasSentenceBox();
            ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_44_scientific_iglusnfr3_light.png", 0xF1F3F7);
            ctx.popup.hide();
        }
        rep.check("Scientific identifier OCR + full sentence translation ('iGluSnFR3' & 'included')",
                  ocrGluOk && ocrIncOk && aiFullSentOk && popupHasBox,
                  "ocrGlu='" + sHit.word + "' sentCtx=" + std::to_string(sHit.hasSentenceContext) +
                  " ocrInc='" + incHit.word + "' incSentCtx=" + std::to_string(incHit.hasSentenceContext) +
                  " aiWord='" + sAi.word + "' hasSent=" + std::to_string(sAi.hasSentence()) +
                  " box=" + std::to_string(popupHasBox) + " tr='" + sAi.translation.text + "'");
    }

    // (6) Small 14px CJK chat bubble OCR + Vision look-alike recovery ('闻' vs '闫' in '不想闻汽车臭味')
    {
        TextWindow chatWnd;
        TextWindowSpec cs{ 180, 160, 760, 220, 40, 44, 40, 36, RGB(243, 243, 243), RGB(25, 25, 25), 14, L"Microsoft YaHei UI", L"\x5FAE\x4FE1" };
        chatWnd.create(ctx.hInst, cs,
            L"\x4E0D\x60F3\x95FB\x6C7D\x8F66\x81ED\x5473\r\n"
            L"\x5730\x94C1\x4E0A\x4E86");
        auto [wx, wy] = chatWnd.measureWordCenter(0, L"\x4E0D\x60F3", L"\x95FB");

        CapturedImage cImg; OcrHit cHit; AiExplainResult cAi;
        runCaptureOcrAi(ctx, wx, wy, { "en", "ja", "zh" }, "Simplified Chinese", false, cImg, cHit, cAi);
        const bool ocrWenOk = cHit.found && cHit.word.find("\xE9\x97\xBB") != std::string::npos &&
                              cHit.word.find("\xE9\x97\xAB") == std::string::npos && cHit.hasSentenceContext;

        // Also verify live Vision overcomes a deliberately poisoned look-alike OCR hint ('闫' -> '闻')
        // even under VisualScene downscaling, using the magnified close-up strip!
        bool visionRecoveredOk = !healthy;
        std::string poisonedAiWord, poisonedMeaning;
        if (healthy && cImg.valid()) {
            OcrHit poisoned = cHit;
            poisoned.found = true;
            poisoned.word = "\xE9\x97\xAB"; // '闫'
            poisoned.rawToken = "\xE9\x97\xAB";
            poisoned.isProvisionalCjkChar = true;
            poisoned.hasSentenceContext = false;
            poisoned.sentence = "\xE4\xB8\x8D\xE6\x83\xB3\xE9\x97\xAB\xE6\xB1\xBD\xE8\xBD\xA6\xE5\x91\xB3";
            poisoned.nearbyUiTexts = { poisoned.sentence, "\xE5\x9C\xB0\xE9\x93\x81\xE4\xB8\x8A\xE4\xBA\x86" };

            std::vector<uint8_t> jpg;
            bool encOk = ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                cImg, jpg, 800, 85, nullptr, VlmCropMode::VisualScene, 560);
            if (encOk) {
                AppConfig c = ctx.cfg;
                c.sourceLanguages = { "en", "ja", "zh" };
                c.targetLanguage = "Simplified Chinese";
                DictEntry yanDict = ctx.dictMgr.lookup("\xE9\x97\xAB");
                AiExplainResult fixAi = AiClient::explainAndTranslate(c, poisoned, jpg, nullptr, &cImg.context, &yanDict);
                poisonedAiWord = fixAi.word;
                poisonedMeaning = fixAi.contextMeaning;
                visionRecoveredOk = fixAi.ok &&
                    fixAi.word.find("\xE9\x97\xBB") != std::string::npos &&
                    fixAi.word.find("\xE9\x97\xAB") == std::string::npos;
            }
        }
        rep.check("Small 14px CJK chat OCR ('\xE9\x97\xBB') & Vision look-alike recovery ('\xE9\x97\xAB' -> '\xE9\x97\xBB')",
                  ocrWenOk && visionRecoveredOk,
                  "ocr='" + cHit.word + "' sentCtx=" + std::to_string(cHit.hasSentenceContext) +
                  " poisonedAiWord='" + poisonedAiWord + "' meaning='" + poisonedMeaning + "'");
    }

    // (7) Stylized outlined rare CJK video subtitles ('熥 艮 薅 皴 苶' / '《庄子·齐物论》 苶然疲役')
    //     Verifies local pixel-stroke DEF/HOG matcher + 3-zone unoccluded VLM recovers '苶' (NOT '茶'/'荼') & '薅'!
    {
        for (int wait = 0; wait < 80 && !ctx.cjkGlyphMatcher.isReady(); ++wait) pumpMessages(100);
        SetWindowTextW(ctxWnd, L"\x201C\x4E1C\x5317\x5492\x8BED\x201D\x5230\x5E95\x662F\x5565\xFF1F_bilibili - Google Chrome");
        SetWindowPos(ctxWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowLongPtrW(ctxWnd, GWLP_USERDATA, static_cast<LONG_PTR>(MockSceneKind::OutlinedCjkVideo));
        InvalidateRect(ctxWnd, nullptr, TRUE); UpdateWindow(ctxWnd); pumpMessages(200);

        CapturedImage nieImg, haoImg;
        OcrHit nieHit, haoHit;
        AiExplainResult nieAi, haoAi;
        runCaptureOcrAi(ctx, 140 + 404, 110 + 114, { "en", "ja", "zh" }, "Simplified Chinese", healthy, nieImg, nieHit, nieAi, true);
        runCaptureOcrAi(ctx, 140 + 260, 110 + 114, { "en", "ja", "zh" }, "Simplified Chinese", false, haoImg, haoHit, haoAi, true);

        CjkGlyphMatch nieMatch = ctx.cjkGlyphMatcher.matchAtCursor(nieImg);
        CjkGlyphMatch haoMatch = ctx.cjkGlyphMatcher.matchAtCursor(haoImg);
        const bool matcherOk = ctx.cjkGlyphMatcher.isReady() &&
                               nieMatch.valid && nieMatch.isStrong && nieMatch.topCharUtf8 == "\xE8\x8B\xB6" &&
                               haoMatch.valid && haoMatch.isStrong && haoMatch.topCharUtf8 == "\xE8\x96\x85";
        const bool visionNieOk = !healthy || (nieAi.ok &&
                                              nieAi.word.find("\xE8\x8B\xB6") != std::string::npos &&
                                              nieAi.word.find("\xE8\x8C\xB6") == std::string::npos &&
                                              nieAi.word.find("\xE8\x8D\xBC") == std::string::npos);
        if (healthy && nieAi.ok) {
            AppConfig c = ctx.cfg; c.uiLanguage = "zh-Hans"; c.targetLanguage = "Simplified Chinese"; c.theme = "light";
            DictEntry de = ctx.dictMgr.lookup(nieAi.word);
            if (!de.found) de.headword = de.queriedWord = nieAi.word;
            snapshotPopup(ctx, 47, de, nieHit, nieImg, nieAi, c, outDir + L"\\qa_47_outlined_rare_cjk_nie_light.png", 0xCEC2AF);
        }
        rep.check("Stylized outlined rare CJK video subtitles ('\xE8\x8B\xB6' vs '\xE8\x8C\xB6'/'\xE8\x8D\xBC' & '\xE8\x96\x85')",
                  matcherOk && visionNieOk,
                  "ready=" + std::to_string(ctx.cjkGlyphMatcher.isReady()) +
                  " nieMatch='" + nieMatch.topCharUtf8 + "'(" + std::to_string(static_cast<int>(nieMatch.topScore * 100)) + "%)" +
                  " haoMatch='" + haoMatch.topCharUtf8 + "'(" + std::to_string(static_cast<int>(haoMatch.topScore * 100)) + "%)" +
                  " aiWord='" + nieAi.word + "' meaning='" + nieAi.contextMeaning + "'");
    }

    // (8) Text-only noisy OCR sentence boundary cleanup + complete per-word correspondence (e.g. X/Twitter post)
    if (healthy) {
        OcrHit noisyHit;
        noisyHit.found = true;
        noisyHit.word = "Confucianism";
        noisyHit.rawToken = "Confucianism";
        noisyHit.hasSentenceContext = true;
        noisyHit.sentence =
            "History Insights @HistInsights \xC2\xB7 3h East Asian Thought "
            "Confucianism deeply shaped Japanese political institutions across major cities during the Edo period. "
            "Translate post 14 52 890 15K";
        noisyHit.sentenceLines =
            "History Insights @HistInsights \xC2\xB7 3h\n"
            "East Asian Thought\n"
            "Confucianism deeply shaped Japanese political\n"
            "institutions across major cities during the Edo period.\n"
            "Translate post\n"
            "14 52 890 15K";
        noisyHit.wordOffsetInSentence = noisyHit.sentence.find("Confucianism");
        noisyHit.wordLenInSentence = std::string("Confucianism").size();

        ScreenContext xCtx;
        xCtx.surfaceKind = "window";
        xCtx.windowTitle = "Home / X - Google Chrome";
        xCtx.processName = "chrome.exe";

        AppConfig c = ctx.cfg;
        c.sourceLanguages = { "en", "ja", "zh" };
        c.targetLanguage = "Simplified Chinese";
        DictEntry confDict = ctx.dictMgr.lookup("Confucianism");

        const std::vector<uint8_t> noImg;
        AiExplainResult cleanAi = AiClient::explainAndTranslate(c, noisyHit, noImg, nullptr, &xCtx, &confDict);
        if (cleanAi.ok && !cleanAi.hasLlmAlignments && !cleanAi.sentence.text.empty() && !cleanAi.translation.text.empty()) {
            std::vector<WordAlignment> refinedAlign;
            if (AiClient::alignSentencePair(c, cleanAi.sentence, cleanAi.translation, refinedAlign,
                                            nullptr) && !refinedAlign.empty()) {
                cleanAi.alignments = std::move(refinedAlign);
                backfillTranslationHighlightFromAlignments(cleanAi.sentence, cleanAi.translation, cleanAi.alignments);
            }
        }
        const std::string& cs = cleanAi.sentence.text;
        const std::string& ct = cleanAi.translation.text;
        const bool trimmedNoise =
            cs.size() >= 85 && cs.size() <= 115 &&
            cs.find("History Insights") == std::string::npos &&
            cs.find("@HistInsights") == std::string::npos &&
            cs.find("East Asian Thought") == std::string::npos &&
            cs.find("Translate post") == std::string::npos &&
            cs.find("890") == std::string::npos &&
            cs.find("15K") == std::string::npos &&
            cs.find("Confucianism") != std::string::npos &&
            cs.find("shaped") != std::string::npos &&
            cs.find("institutions") != std::string::npos &&
            cs.find("cities") != std::string::npos &&
            cs.find("Edo period") != std::string::npos;

        const bool hlOk = !cleanAi.sentence.highlights.empty() &&
            !cleanAi.translation.highlights.empty() &&
            cleanAi.sentence.highlights[0].start + cleanAi.sentence.highlights[0].length <= cs.size() &&
            toLowerAscii(cs.substr(cleanAi.sentence.highlights[0].start, cleanAi.sentence.highlights[0].length)) == "confucianism";

        static constexpr const char* kContentWords[] = {
            "confucianism", "deeply", "shaped", "japanese", "political",
            "institutions", "major", "cities", "edo", "period"
        };
        bool contentSeen[10] = {};
        std::vector<uint8_t> trCoveredBytes(ct.size(), 0);
        std::string alignPreview;
        bool hasPrep = false;
        bool noBloat = !cleanAi.alignments.empty();

        for (const auto& a : cleanAi.alignments) {
            if (a.sourceSpans.empty() || a.translationSpans.empty()) continue;
            size_t srcBytes = 0, tgtBytes = 0;
            std::string sTok;
            for (size_t k = 0; k < a.sourceSpans.size(); ++k) {
                const auto& sp = a.sourceSpans[k];
                if (sp.start + sp.length > cs.size()) continue;
                srcBytes += sp.length;
                if (k > 0) sTok += "+";
                sTok += cs.substr(sp.start, sp.length);
            }
            std::string tTok;
            for (size_t k = 0; k < a.translationSpans.size(); ++k) {
                const auto& sp = a.translationSpans[k];
                if (sp.start + sp.length > ct.size()) continue;
                tgtBytes += sp.length;
                for (size_t b = sp.start; b < sp.start + sp.length; ++b) trCoveredBytes[b] = 1;
                if (k > 0) tTok += "+";
                tTok += ct.substr(sp.start, sp.length);
            }
            if ((cs.size() >= 20 && srcBytes * 100 > cs.size() * 45) ||
                (ct.size() >= 18 && tgtBytes * 100 > ct.size() * 45)) {
                noBloat = false;
            }
            std::string loS = toLowerAscii(sTok);
            if (loS.find("across") != std::string::npos || loS.find("during") != std::string::npos) hasPrep = true;
            for (size_t wi = 0; wi < 10; ++wi) {
                if (loS.find(kContentWords[wi]) != std::string::npos) contentSeen[wi] = true;
            }
            if (!alignPreview.empty()) alignPreview += ", ";
            alignPreview += sTok + "->" + tTok;
        }

        int contentHits = 0;
        for (bool seen : contentSeen) if (seen) ++contentHits;

        int trTotalCps = 0, trCoveredCps = 0;
        for (size_t pos = 0; pos < ct.size(); ) {
            const size_t b0 = pos;
            const uint32_t cp = decodeUtf8Codepoint(ct, pos);
            if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
                ++trTotalCps;
                bool cov = false;
                for (size_t b = b0; b < pos && b < trCoveredBytes.size(); ++b) {
                    if (trCoveredBytes[b]) { cov = true; break; }
                }
                if (cov) ++trCoveredCps;
            }
        }
        const int trCovPct = (trTotalCps > 0) ? ((trCoveredCps * 100) / trTotalCps) : 0;

        // Require explicit preposition alignment whenever the translation contains an explicit spatial/temporal marker
        // ("在", "期间", "之中", "遍布", "跨越", "横跨", "涵盖", "各地"); if fluent Chinese absorbed prepositions into
        // nominal modifiers ("江户时期各大城市的"), complete content-word + translation coverage verifies accuracy.
        static constexpr const char* kExplicitPrepMarkers[] = {
            "\xE5\x9C\xA8", "\xE6\x9C\x9F\xE9\x97\xB4", "\xE4\xB9\x8B\xE4\xB8\xAD",
            "\xE9\x81\x8D\xE5\xB8\x83", "\xE8\xB7\xA8\xE8\xB6\x8A", "\xE6\xA8\xAA\xE8\xB7\xA8",
            "\xE6\xB6\xB5\xE7\x9B\x96", "\xE5\x90\x84\xE5\x9C\xB0"
        };
        bool trHasExplicitPrep = false;
        for (const char* m : kExplicitPrepMarkers) {
            if (ct.find(m) != std::string::npos) { trHasExplicitPrep = true; break; }
        }
        const bool prepOk = !trHasExplicitPrep || hasPrep;

        rep.check("Noisy OCR sentence cleanup + complete word alignments (text-only X post)",
                  cleanAi.ok && trimmedNoise && hlOk && noBloat &&
                  cleanAi.alignments.size() >= 9 && contentHits >= 9 && trCovPct >= 80 && prepOk,
                  "sent='" + cs + "' | hl=" + std::to_string(hlOk) +
                  " content=" + std::to_string(contentHits) + "/10 trCov=" + std::to_string(trCovPct) + "%" +
                  " prep=" + std::to_string(hasPrep) + "/" + std::to_string(trHasExplicitPrep) +
                  " | align=" + std::to_string(cleanAi.alignments.size()) +
                  " [" + alignPreview + "] | tr='" + ct + "'");
    }

    // (9) High-confidence spelling typo fix ('Juestic' -> 'justice') + same-language sentence translation suppression
    if (healthy) {
        OcrHit typoHit;
        typoHit.found = true;
        typoHit.word = "Juestic";
        typoHit.rawToken = "Juestic";
        typoHit.hasSentenceContext = true;
        typoHit.sentence =
            "\xE4\xB8\x8D\xE7\x9F\xA5\xE9\x81\x93\xE6\x80\x8E\xE4\xB9\x88\xE6\x89\xBE\xE6\x9D\xA5\xE7\x9A\x84\xEF\xBC\x8C"
            "\xE8\xAE\xB2\xE7\x9A\x84\xE4\xB8\x8D\xE7\x9F\xA5\xE6\x89\x80\xE4\xBA\x91\xEF\xBC\x8C"
            "\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA4\xA7\xE5\x96\x8A Juestic\xEF\xBC\x81"
            "\xE8\xA2\xAB\xE8\xBD\xB0\xE4\xB8\x8B\xE5\x8E\xBB\xE4\xBA\x86\xE3\x80\x82";
        typoHit.wordOffsetInSentence = typoHit.sentence.find("Juestic");
        typoHit.wordLenInSentence = std::string("Juestic").size();

        ScreenContext zhCtx;
        zhCtx.surfaceKind = "window";
        zhCtx.windowTitle = "Discussion - Google Chrome";
        zhCtx.processName = "chrome.exe";

        AppConfig c = ctx.cfg;
        c.uiLanguage = "zh-Hans";
        c.sourceLanguages = { "en", "zh" };
        c.targetLanguage = "Simplified Chinese";
        c.theme = "dark";

        DictEntry missDict = ctx.dictMgr.lookup("Juestic");
        if (!missDict.found) {
            missDict.headword = "Juestic";
            missDict.queriedWord = "Juestic";
        }

        const std::vector<uint8_t> noImg;
        AiExplainResult typoAi = AiClient::explainAndTranslate(c, typoHit, noImg, nullptr, &zhCtx, &missDict);
        TypoResolutionResult typoRes = resolveSpellingTypoCorrection(
            typoHit.word, &missDict, typoAi, c.targetLanguage,
            [&](const std::string& w) { return ctx.dictMgr.lookup(w); }, false);
        const bool typoValid = typoRes.applied;

        CapturedImage dummyImg;
        dummyImg.dpi = 96;
        dummyImg.cursorX = 320;
        dummyImg.cursorY = 240;
        dummyImg.monitorRect = { 0, 0, 1920, 1080 };
        dummyImg.workRect = { 0, 0, 1920, 1040 };
        ctx.popup.showOffline(48, missDict, typoHit, dummyImg, c, true);
        ctx.popup.applyAiResult(48, typoAi, typoValid ? &typoRes.correctedDict : nullptr);
        ctx.popup.finishAnimationsNow();
        const bool hasTypoChip = ctx.popup.hasVisibleTypoChip();
        const std::string shownHw = ctx.popup.displayedHeadword();
        const std::string shownTypoOrig = ctx.popup.displayedTypoOriginal();
        ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_48_typo_same_lang_dark.png", 0x181C26);
        ctx.popup.hide();

        const bool sameLangOmitted = !typoAi.sentence.text.empty() &&
                                     typoAi.translation.text.empty() &&
                                     typoAi.alignments.empty();
        rep.check("High-confidence spelling typo fix ('Juestic' -> 'justice') + same-language no-translation",
                  !missDict.found && typoAi.ok && typoValid &&
                  toLowerAscii(typoAi.word) == "justice" &&
                  hasTypoChip && toLowerAscii(shownHw) == "justice" && shownTypoOrig == "Juestic" &&
                  sameLangOmitted,
                  "aiWord='" + typoAi.word + "' typoOf='" + typoAi.typoOf + "'" +
                  " chip=" + std::to_string(hasTypoChip) + " shown='" + shownHw + "'<-'" + shownTypoOrig + "'" +
                  " sent='" + typoAi.sentence.text + "' tr='" + typoAi.translation.text + "'" +
                  " align=" + std::to_string(typoAi.alignments.size()));
    }

    // (10) Korean VisionFallback with local VLM: valid Korean word + full sentence + translation, ZERO false typo!
    if (healthy) {
        TextWindow koWnd;
        TextWindowSpec ks{ 180, 160, 820, 200, 40, 48, 40, 40, RGB(248, 250, 252), RGB(22, 24, 28), 24, L"Malgun Gothic", L"Korean News - Chrome" };
        koWnd.create(ctx.hInst, ks,
            L"\xD2B8\xB7FC\xD504 \xB300\xD1B5\xB839\xC740 \xC624\xB298 \xAE30\xC790\xD68C\xACAC\xC5D0\xC11C \xC9C0\xAE08 \xC0C1\xD669\xC744 \xC124\xBA85\xD588\xB2E4.");
        auto [kx, ky] = koWnd.measureWordCenter(0, L"", L"\xD2B8\xB7FC\xD504");
        CapturedImage koImg; OcrHit koHit; AiExplainResult koAi;
        runCaptureOcrAi(ctx, kx, ky, { "en", "ja", "zh" }, "Simplified Chinese", true, koImg, koHit, koAi, true);
        const bool noFalseTypo = koAi.typoOf.empty() &&
            koAi.contextMeaning.find("\xE6\x8B\xBC\xE5\x86\x99\xE9\x94\x99\xE8\xAF\xAF") == std::string::npos &&
            toLowerAscii(koAi.contextMeaning).find("typo") == std::string::npos;
        const bool wordOk = koAi.word.find("\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84") != std::string::npos ||
                            countScriptsUtf8(koAi.word).hangul >= 2;
        rep.check("Korean VisionFallback sentence pickup + zero false typo ('\xED\x8A\xB8\xEB\x9F\xBC\xED\x94\x84')",
                  koAi.ok && wordOk && noFalseTypo && koAi.hasSentence() && !koAi.translation.text.empty(),
                  "word='" + koAi.word + "' typoOf='" + koAi.typoOf + "' ctx='" + koAi.contextMeaning +
                  "' sent='" + koAi.sentence.text + "' tr='" + koAi.translation.text + "'");
    }

    DestroyWindow(ctxWnd);
    pumpMessages(50);
}

} // namespace

LiveSamples runOcrAndVisionQa(QaAppContext& ctx, Reporter& rep, const std::wstring& outDir, bool healthy) {
    LiveSamples samples;

    // 2) Live Capture -> WinRT OCR -> 770k ECDICT -> Live Qwen3-VL-4B Vision -> Word replacement -> Prefetch -> Highlight
    {
        TextWindow sampleWnd;
        TextWindowSpec ss{ 180, 140, 960, 240, 44, 48, 44, 40, RGB(24, 28, 38), RGB(236, 240, 248), 28, L"Segoe UI", L"HoverDict Sample" };
        sampleWnd.create(ctx.hInst, ss,
            L"In modern cloud computing, high-speed fiber networks have become\r\n"
            L"ubiquitous across major cities. Engineers rely on low-latency\r\n"
            L"protocols to deliver responsive interactive experiences.");
        pumpMessages(60);

        auto [targetX, targetY] = sampleWnd.measureWordCenter(1, L"", L"ubiquitous");
        CapturedImage liveImg;
        bool capOk = ctx.capture.captureAroundCursor(targetX, targetY, liveImg);
        rep.check("Live ScreenCapture after invalidate()", capOk && liveImg.valid(),
                  std::to_string(liveImg.width) + "x" + std::to_string(liveImg.height));

        OcrHit liveOcr = ctx.ocr.recognizeAtCursor(liveImg, [&ctx](const std::string& w) { return ctx.dictMgr.lookup(w).found; });
        rep.check("Live WinRT OCR word & sentence", liveOcr.found && toLowerAscii(liveOcr.word) == "ubiquitous",
                  "word='" + liveOcr.word + "' (" + std::to_string(static_cast<int>(liveOcr.elapsedMs)) + "ms)");

        std::vector<uint8_t> roiJpeg;
        const VlmCropMode liveCropMode = liveOcr.hasSentenceContext ? VlmCropMode::ProseParagraph : VlmCropMode::VisualScene;
        bool jpgOk = ScreenCapture::encodeRoiWithCursorMarkerJpeg(
            liveImg, roiJpeg, 1152, 85,
            (liveCropMode == VlmCropMode::ProseParagraph && !liveOcr.paragraphRect.empty()) ? &liveOcr.paragraphRect : nullptr,
            liveCropMode, 720);
        DictEntry liveDict = ctx.dictMgr.lookup(liveOcr.word);

        samples.img = liveImg;
        samples.img.bgra.clear();
        samples.ocr = liveOcr;
        samples.dict = liveDict;

        if (healthy && jpgOk) {
            AiExplainResult liveAi = AiClient::explainAndTranslate(ctx.cfg, liveOcr, roiJpeg, nullptr, &liveImg.context);
            if (liveAi.ok && !liveAi.hasLlmAlignments && !liveAi.sentence.text.empty() && !liveAi.translation.text.empty()) {
                std::vector<WordAlignment> refinedAlign;
                if (AiClient::alignSentencePair(ctx.cfg, liveAi.sentence, liveAi.translation, refinedAlign,
                                                nullptr) && !refinedAlign.empty()) {
                    liveAi.alignments = std::move(refinedAlign);
                    backfillTranslationHighlightFromAlignments(liveAi.sentence, liveAi.translation, liveAi.alignments);
                }
            }
            samples.ai = liveAi;
            std::string alignPreview;
            for (size_t aiIdx = 0; aiIdx < liveAi.alignments.size(); ++aiIdx) {
                const auto& a = liveAi.alignments[aiIdx];
                if (a.sourceSpans.empty() || a.translationSpans.empty()) continue;
                if (!alignPreview.empty()) alignPreview += ", ";
                alignPreview += liveAi.sentence.text.substr(a.sourceSpans[0].start, a.sourceSpans[0].length) +
                                "->" + liveAi.translation.text.substr(a.translationSpans[0].start, a.translationSpans[0].length);
            }
            rep.check("Live Qwen3-VL-4B Vision + Highlighted Translation",
                      liveAi.ok && !liveAi.translation.text.empty() && !liveAi.translation.highlights.empty() &&
                      liveAi.alignments.size() >= 5,
                      std::to_string(static_cast<int>(liveAi.elapsedMs)) + "ms | hl=" +
                      std::to_string(liveAi.translation.highlights.size()) + " | align=" +
                      std::to_string(liveAi.alignments.size()) + " [" + alignPreview + "] | " + liveAi.translation.text);
            AppConfig darkCfg = ctx.cfg; darkCfg.theme = "dark";
            ctx.popup.showOffline(10, liveDict, liveOcr, liveImg, darkCfg, false);
            ctx.popup.applyAiResult(10, liveAi);
            ctx.popup.finishAnimationsNow();
            ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_7_live_e2e_popup.png", 0x181C26);
            ctx.popup.hide();
        }

        // AI word replacement & lemmatization UI regression
        {
            OcrHit badHit = liveOcr; badHit.word = "ififiPr";
            DictEntry badEntry; badEntry.headword = badEntry.queriedWord = "ififiPr";
            AiExplainResult protAi;
            protAi.ok = true; protAi.word = "Protenix"; protAi.providerLabel = "Local VLM \xC2\xB7 qwen3-vl-4b";
            protAi.contextMeaning = "\xE4\xB8\x80\xE4\xB8\xAA\xE7\x94\x9F\xE7\x89\xA9\xE6\x8A\x80\xE6\x9C\xAF\xE6\x88\x96\xE7\xA7\x91\xE7\xA0\x94\xE6\xA8\xA1\xE5\x9E\x8B\xE5\xB9\xB3\xE5\x8F\xB0";
            protAi.sentence = highlightWordInSentence("\xE6\xBA\x90\xE7\x9A\x84Protenix\xE4\xB9\x8B\xE4\xB8\x8A\xE3\x80\x82", "Protenix");
            protAi.translation = parseHighlightMarkers("\xE6\xBA\x90\xE7\x9A\x84[[Protenix]]\xE4\xB9\x8B\xE4\xB8\x8A\xE3\x80\x82");

            DictEntry protEntry = ctx.dictMgr.lookup("Protenix");
            if (!protEntry.found) protEntry.headword = protEntry.queriedWord = "Protenix";

            auto testRepl = [&](uint64_t id, const DictEntry& initD, const AiExplainResult& ai, const DictEntry& corrD,
                                const std::string& expectW, bool expectOff) {
                ctx.popup.showOffline(id, initD, badHit, liveImg, ctx.cfg, true);
                ctx.popup.applyAiResult(id, ai, &corrD);
                ctx.popup.finishAnimationsNow();
                bool ok = (ctx.popup.displayedHeadword() == expectW && ctx.popup.hasOfflineContent() == expectOff);
                ctx.popup.hide();
                return ok;
            };
            bool replUnknown = testRepl(11, badEntry, protAi, protEntry, "Protenix", false);
            AiExplainResult facAi = protAi; facAi.word = "facilitate";
            bool replToDict = testRepl(12, badEntry, facAi, ctx.dictMgr.lookup("facilitate"), "facilitate", true);
            bool replFromDict = testRepl(13, ctx.dictMgr.lookup("reader"), protAi, protEntry, "Protenix", false);

            OcrHit repreHit = liveOcr; repreHit.word = "repre";
            DictEntry repreMissing; repreMissing.headword = repreMissing.queriedWord = "repre";
            DictEntry reprDict = ctx.dictMgr.lookup("representations");
            AiExplainResult reprAi;
            reprAi.ok = true; reprAi.word = "representations"; reprAi.providerLabel = "Local VLM \xC2\xB7 qwen3-vl-4b";
            reprAi.contextMeaning = "\xE7\xA5\x9E\xE7\xBB\x8F\xE8\xA1\xA8\xE5\xBE\x81\xEF\xBC\x9B\xE8\xA1\xA8\xE7\xA4\xBA\xEF\xBC\x88\xE6\xAD\xA4\xE5\xA4\x84\xE6\x8C\x87L5\xE7\xA5\x9E\xE7\xBB\x8F\xE5\x85\x83\xE5\x86\x85\xE9\x83\xA8\xE5\xAF\xB9\xE4\xBF\xA1\xE6\x81\xAF\xE7\x9A\x84\xE8\xA1\xA8\xE5\xBE\x81\xEF\xBC\x89";
            reprAi.sentence = highlightWordInSentence(
                "Changes in laminar dynamics throughout learning also differ between the frontal and sensory cortex (Pollak et al., 2025), suggesting that representations within L5 neurons could change in both a compartment-specific and area-specific manner.",
                "representations");
            reprAi.translation = parseHighlightMarkers(
                "\xE6\x95\xB4\xE4\xB8\xAA\xE5\xAD\xA6\xE4\xB9\xA0\xE8\xBF\x87\xE7\xA8\x8B\xE4\xB8\xAD\xE7\x9A\xAE\xE5\xB1\x82\xE5\x90\x84\xE5\xB1\x82\xE5\x8A\xA8\xE5\x8A\x9B\xE5\xAD\xA6\xE7\x9A\x84\xE5\x8F\x98\xE5\x8C\x96\xE5\x9C\xA8\xE9\xA2\x9D\xE5\x8F\xB6\xE4\xB8\x8E\xE6\x84\x9F\xE8\xA7\x89\xE7\x9A\xAE\xE5\xB1\x82\xE4\xB9\x8B\xE9\x97\xB4\xE4\xB9\x9F\xE5\xAD\x98\xE5\x9C\xA8\xE5\xB7\xAE\xE5\xBC\x82 (Pollak \xE7\xAD\x89, 2025)\xEF\xBC\x8C\xE8\xA1\xA8\xE6\x98\x8E L5 \xE7\xA5\x9E\xE7\xBB\x8F\xE5\x85\x83\xE5\x86\x85\xE9\x83\xA8\xE7\x9A\x84[[\xE8\xA1\xA8\xE5\xBE\x81]]\xE5\x8F\xAF\xE8\x83\xBD\xE4\xBB\xA5\xE5\x88\x86\xE9\x9A\x94\xE7\x89\xB9\xE5\xBC\x82\xE6\x80\xA7\xE5\x92\x8C\xE5\x8C\xBA\xE5\x9F\x9F\xE7\x89\xB9\xE5\xBC\x82\xE6\x80\xA7\xE7\x9A\x84\xE6\x96\xB9\xE5\xBC\x8F\xE5\x8F\x91\xE7\x94\x9F\xE5\x8F\x98\xE5\x8C\x96\xE3\x80\x82");

            AppConfig lightQaCfg = ctx.cfg; lightQaCfg.theme = "light";
            ctx.popup.showOffline(14, repreMissing, repreHit, liveImg, lightQaCfg, true);
            ctx.popup.applyAiResult(14, reprAi, &reprDict);
            ctx.popup.finishAnimationsNow();
            RectF spkR = ctx.popup.sentenceSpeakerRectDip();
            bool spkInsideBox = !spkR.empty() && spkR.top >= ctx.popup.sentenceBoxTopDip() - 2.0f &&
                                spkR.bottom <= ctx.popup.sentenceBoxBottomDip() + 2.0f;
            bool replLemmaUi = (ctx.popup.displayedHeadword() == "representations" &&
                                ctx.popup.displayedLemma() == "representation" &&
                                ctx.popup.hasVisibleLemmaChip() && spkInsideBox);
            ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_17_corrected_lemma_light.png", 0xF1F3F7);
            ctx.popup.hide();

            AppConfig darkQaCfg = ctx.cfg; darkQaCfg.theme = "dark";
            snapshotPopup(ctx, 15, repreMissing, repreHit, liveImg, reprAi, darkQaCfg, outDir + L"\\qa_18_corrected_lemma_dark.png", 0x181C26, &reprDict);

            rep.check("AI word replacement updates headword, lemma UI & sentence speaker cleanly",
                      replUnknown && replToDict && replFromDict && replLemmaUi,
                      "u2u=" + std::to_string(replUnknown) + " u2d=" + std::to_string(replToDict) +
                      " d2u=" + std::to_string(replFromDict) + " lemmaUi=" + std::to_string(replLemmaUi) +
                      " spkInBox=" + std::to_string(spkInsideBox));
        }

        // Speculative prefetch + highlight fade-in / cancel / promote
        {
            ctx.lookup.beginPrefetchAt(targetX, targetY);
            pumpMessages(135);
            bool popupHiddenOnCancelPath = !ctx.popup.isVisible();
            bool hlActiveDuringWait = ctx.wordHighlight.isVisible() && !ctx.wordHighlight.isArmed() && ctx.wordHighlight.currentAlpha() > 0.05f;
            ctx.lookup.cancelPrefetch();
            pumpMessages(180);
            bool hlClearedAfterCancel = !ctx.wordHighlight.isVisible();

            ctx.lookup.beginPrefetchAt(targetX, targetY);
            pumpMessages(180);
            bool hiddenDuringPrefetch = !ctx.popup.isVisible();
            bool hlFadingInBeforeHold = ctx.wordHighlight.isVisible() && !ctx.wordHighlight.isArmed();
            auto tPop0 = std::chrono::steady_clock::now();
            ctx.lookup.onHoldTriggeredAt(targetX, targetY);
            double popMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tPop0).count();
            bool hlPromotedOnHold = ctx.wordHighlight.isVisible() && ctx.wordHighlight.isArmed();

            rep.check("Speculative background prefetch (hidden before 200ms, instant at 200ms)",
                      hiddenDuringPrefetch && ctx.popup.isVisible() && popMs < 35.0,
                      "popupShow=" + std::to_string(static_cast<int>(popMs)) + "ms");
            rep.check("Word highlight fades in during hold wait, cancels cleanly, and promotes seamlessly",
                      popupHiddenOnCancelPath && hlActiveDuringWait && hlClearedAfterCancel &&
                      hlFadingInBeforeHold && hlPromotedOnHold,
                      "waitVis=" + std::to_string(hlActiveDuringWait) + " cancelClr=" + std::to_string(hlClearedAfterCancel) +
                      " preHold=" + std::to_string(hlFadingInBeforeHold) + " promoted=" + std::to_string(hlPromotedOnHold));

            ctx.lookup.cancelActive();
            ctx.popup.hide();
            ctx.wordHighlight.hideImmediate();
        }

        // Highlight visual snapshots + WDA_EXCLUDEFROMCAPTURE + content-loss auto-removal
        {
            WordBackdropStyle darkBg = analyzeWordBackdrop(liveImg, liveOcr.wordRect);
            WordBackdropStyle lightBg{ 0.96f, 248, 250, 253, false, false };
            WordBackdropStyle blueBg{ 0.36f, 26, 95, 226, true, true };
            WordHighlightAnchor snapAnchor; snapAnchor.enableContentWatch = false;

            ctx.wordHighlight.showWord(901, liveOcr.wordRect, liveImg.dpi, liveImg.monitorRect, darkBg, {}, snapAnchor, 150.0f, true);
            ctx.wordHighlight.finishAnimationsNow();
            bool snapDarkOk = ctx.wordHighlight.saveSnapshotPng(outDir + L"\\qa_43_word_highlight_dark.png", 0x181C26);
            bool snapTextOk = ctx.wordHighlight.saveCompositeOnImagePng(outDir + L"\\qa_43b_word_highlight_on_text.png", liveImg);

            ctx.wordHighlight.showWord(902, liveOcr.wordRect, liveImg.dpi, liveImg.monitorRect, lightBg, {}, snapAnchor, 150.0f, true);
            ctx.wordHighlight.finishAnimationsNow();
            bool snapLightOk = ctx.wordHighlight.saveSnapshotPng(outDir + L"\\qa_44_word_highlight_light.png", 0xF8FAFD);

            ctx.wordHighlight.showWord(903, liveOcr.wordRect, liveImg.dpi, liveImg.monitorRect, blueBg, {}, snapAnchor, 150.0f, true);
            ctx.wordHighlight.finishAnimationsNow();
            bool snapBlueOk = ctx.wordHighlight.saveSnapshotPng(outDir + L"\\qa_45_word_highlight_blue.png", 0x1A5FE2);
            ctx.wordHighlight.hideImmediate();

            WordContentSignature liveSig = extractWordContentSignature(liveImg, liveOcr.wordRect);
            WordHighlightAnchor liveAnchor = platform::captureWordHighlightAnchor(liveImg, liveOcr.wordRect);
            ctx.wordHighlight.showWord(910, liveOcr.wordRect, liveImg.dpi, liveImg.monitorRect, darkBg, liveSig, liveAnchor, 120.0f, true);
            ctx.wordHighlight.finishAnimationsNow();
            pumpMessages(240);
            bool intactWhileStatic = ctx.wordHighlight.isVisible() && !ctx.wordHighlight.wasContentLost();

            CapturedImage throughHlImg;
            bool capThroughHlOk = ctx.capture.captureAroundCursor(targetX, targetY, throughHlImg);
            OcrHit throughHlOcr = capThroughHlOk
                ? ctx.ocr.recognizeAtCursor(throughHlImg, [&ctx](const std::string& w) { return ctx.dictMgr.lookup(w).found; })
                : OcrHit{};
            bool ocrCleanThroughHl = capThroughHlOk && throughHlOcr.found && toLowerAscii(throughHlOcr.word) == "ubiquitous";

            sampleWnd.setText(
                L"In modern cloud computing, high-speed fiber networks have become\r\n"
                L"resilient across major cities. Engineers rely on low-latency\r\n"
                L"protocols to deliver responsive interactive experiences.", 0);
            for (int i = 0; i < 30 && ctx.wordHighlight.isVisible(); ++i) pumpMessages(25);
            bool removedOnTextChange = ctx.wordHighlight.wasContentLost() && !ctx.wordHighlight.isVisible();
            const bool textChgLostFlag = ctx.wordHighlight.wasContentLost();
            const bool textChgStillVis = ctx.wordHighlight.isVisible();

            CapturedImage freshImg;
            bool freshCapOk = ctx.capture.captureAroundCursor(targetX, targetY, freshImg);
            WordContentMatchResult diagMatch{};
            if (freshCapOk) diagMatch = evaluateWordContentMatch(liveSig, extractWordContentSignature(freshImg, liveOcr.wordRect));
            OcrHit freshOcr = freshCapOk
                ? ctx.ocr.recognizeAtCursor(freshImg, [&ctx](const std::string& w) { return ctx.dictMgr.lookup(w).found; })
                : OcrHit{};
            rep.check("Live ScreenCapture freshness (no stale cached frame after redraw)",
                      freshCapOk && freshOcr.found && toLowerAscii(freshOcr.word) == "resilient",
                      "word='" + freshOcr.word + "'");

            bool removedOnMove = false, removedOnOcclusion = false;
            if (freshCapOk && freshOcr.found) {
                WordContentSignature sig = extractWordContentSignature(freshImg, freshOcr.wordRect);
                WordHighlightAnchor anc = platform::captureWordHighlightAnchor(freshImg, freshOcr.wordRect);
                ctx.wordHighlight.showWord(911, freshOcr.wordRect, freshImg.dpi, freshImg.monitorRect, darkBg, sig, anc, 90.0f, true);
                ctx.wordHighlight.finishAnimationsNow();
                SetWindowPos(sampleWnd.hwnd(), nullptr, 240, 140, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                for (int i = 0; i < 20 && ctx.wordHighlight.isVisible(); ++i) pumpMessages(25);
                removedOnMove = ctx.wordHighlight.wasContentLost() && !ctx.wordHighlight.isVisible();
                SetWindowPos(sampleWnd.hwnd(), nullptr, 180, 140, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                pumpMessages(60);

                ctx.wordHighlight.showWord(912, freshOcr.wordRect, freshImg.dpi, freshImg.monitorRect, darkBg, sig, anc, 90.0f, true);
                ctx.wordHighlight.finishAnimationsNow();
                {
                    TextWindow cover;
                    TextWindowSpec cs{ freshOcr.wordRect.left - 40, freshOcr.wordRect.top - 40, 260, 120 };
                    cs.title = L"Cover";
                    cs.extraExStyle = WS_EX_TOOLWINDOW;
                    cover.create(ctx.hInst, cs, L"Cover");
                    for (int i = 0; i < 20 && ctx.wordHighlight.isVisible(); ++i) pumpMessages(25);
                    removedOnOcclusion = ctx.wordHighlight.wasContentLost() && !ctx.wordHighlight.isVisible();
                }
            }
            ctx.wordHighlight.hideImmediate();

            rep.check("Word highlight visual snapshots & capture-exclusion (WDA_EXCLUDEFROMCAPTURE)",
                      snapDarkOk && snapTextOk && snapLightOk && snapBlueOk && intactWhileStatic && ocrCleanThroughHl,
                      "excl=" + std::to_string(ctx.wordHighlight.isExcludedFromCapture()) +
                      " staticOk=" + std::to_string(intactWhileStatic) +
                      " ocrClean=" + std::to_string(ocrCleanThroughHl));
            rep.check("Word highlight auto-removes when content is lost (text change, window move, occlusion)",
                      removedOnTextChange && removedOnMove && removedOnOcclusion,
                      "textChg=" + std::to_string(removedOnTextChange) +
                      "(lost=" + std::to_string(textChgLostFlag) + ",vis=" + std::to_string(textChgStillVis) +
                      ",zncc=" + std::to_string(static_cast<int>(diagMatch.zncc * 100)) +
                      ",inkF1=" + std::to_string(static_cast<int>(diagMatch.inkF1 * 100)) +
                      ",v=" + std::to_string(static_cast<int>(diagMatch.verdict)) +
                      ",hwnd=" + std::to_string(liveAnchor.targetRootHandle != 0 ? 1 : 0) + ")" +
                      " move=" + std::to_string(removedOnMove) + " occlude=" + std::to_string(removedOnOcclusion));
        }
    }

    runMultilingualChecks(ctx, rep, outDir, healthy);
    runVisualContextAndPaperChecks(ctx, rep, outDir, healthy);
    return samples;
}

} // namespace qa
} // namespace hoverdict
