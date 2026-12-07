#include "ui/settings_window.h"
#include "ui/tray_icon.h"
#include "ai/ai_client.h"
#include "ai/local_runtime.h"
#include "common/config.h"
#include "common/utf8.h"

#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr wchar_t kSettingsClass[] = L"HoverDict_SettingsWndV3";
constexpr UINT WM_APP_SETTINGS_ASYNC = WM_APP + 52;

constexpr float kHeaderH = 60.0f;
constexpr float kFooterH = 56.0f;
constexpr float kBodyPadX = 22.0f;
constexpr float kCardPadX = 18.0f;
constexpr float kCardPadY = 14.0f;
constexpr float kCardGap = 14.0f;
constexpr float kInputH = 32.0f;
constexpr float kDropItemH = 38.0f;

enum EditId : int {
    IDE_HOLD_MS = 4201,
    IDE_CLOUD_ENDPOINT,
    IDE_CLOUD_MODEL,
    IDE_CLOUD_KEY,
    IDE_MARKET_QUERY,
    IDE_ADV_ENDPOINT,
    IDE_ADV_MODEL,
    IDE_ADV_KEY,
    IDE_ADV_TRANS_EP,
    IDE_ADV_TRANS_MODEL,
    IDE_ADV_GPU_LAYERS,
    IDE_ADV_CTX_SIZE,
    IDE_ADV_PORT,
    IDE_ADV_TRANS_PORT,
    IDE_ADV_HF_MIRROR,
    IDE_ADV_HF_TOKEN,
    IDE_MANUAL_NAME,
    IDE_MANUAL_MODEL_PATH,
    IDE_MANUAL_MMPROJ_PATH
};

enum ActionKind : int {
    ACT_NONE = 0,
    ACT_NAV_TAB,
    ACT_OPEN_ADVANCED,
    ACT_OPEN_ADD_MANUAL,
    ACT_OPEN_MODELS_FOLDER,
    ACT_TOP_MODE,
    ACT_OPEN_VISION_DROP,
    ACT_OPEN_TRANS_DROP,
    ACT_CLOUD_PRESET,
    ACT_CLOUD_TEST,
    ACT_CATALOG_FILTER,
    ACT_CATALOG_DOWNLOAD,
    ACT_CATALOG_CANCEL_DL,
    ACT_CATALOG_USE,
    ACT_INSTALLED_USE,
    ACT_INSTALLED_DELETE,
    ACT_MARKET_LOOKUP,
    ACT_MARKET_INSPECT_HIT,
    ACT_MARKET_SELECT_QUANT,
    ACT_MARKET_TOGGLE_VISION,
    ACT_MARKET_TOGGLE_MT,
    ACT_MARKET_DOWNLOAD,
    ACT_SHORTCUT_DROP,
    ACT_TARGET_LANG_DROP,
    ACT_THEME_SEG,
    ACT_TTS_ACCENT_SEG,
    ACT_TOGGLE_PREFETCH,
    ACT_TOGGLE_AUTOREAD,
    ACT_TOGGLE_AUTODISMISS,
    ACT_DICT_SELECT,
    ACT_DICT_ADD,
    ACT_DICT_REMOVE,
    ACT_DICT_UP,
    ACT_DICT_DOWN,
    ACT_SAVE,
    ACT_CANCEL,
    // Modal actions
    ACT_MODAL_CLOSE,
    ACT_ADV_BACKEND_SEG,
    ACT_ADV_TOGGLE_VISION,
    ACT_ADV_MIRROR_PRESET,
    ACT_ADV_AUTO_DETECT,
    ACT_ADV_TEST_CONN,
    ACT_ADV_DONE,
    ACT_MANUAL_BROWSE_MODEL,
    ACT_MANUAL_BROWSE_MMPROJ,
    ACT_MANUAL_ROLE_SEG,
    ACT_MANUAL_TOGGLE_MT,
    ACT_MANUAL_SUBMIT,
    ACT_DELETE_CONFIRM_UNLINK,
    ACT_DELETE_CONFIRM_DISK
};

struct ShortcutPreset {
    const wchar_t* label;
    std::vector<int> vks;
};

const std::vector<ShortcutPreset>& shortcutPresets() {
    static const std::vector<ShortcutPreset> kPresets = {
        { L"Ctrl + Shift + Alt", { VK_CONTROL, VK_SHIFT, VK_MENU } },
        { L"Ctrl + Shift",       { VK_CONTROL, VK_SHIFT } },
        { L"Ctrl + Alt",         { VK_CONTROL, VK_MENU } },
        { L"Alt + Shift",        { VK_MENU, VK_SHIFT } },
        { L"Ctrl",               { VK_CONTROL } },
        { L"Alt",                { VK_MENU } },
        { L"Shift",              { VK_SHIFT } },
        { L"Mouse4 (XButton1)",  { VK_XBUTTON1 } },
        { L"Mouse5 (XButton2)",  { VK_XBUTTON2 } }
    };
    return kPresets;
}

struct TargetLangPreset {
    const char* value;
    const wchar_t* label;
};

const std::vector<TargetLangPreset>& targetLangPresets() {
    static const std::vector<TargetLangPreset> kLangs = {
        { "Simplified Chinese",  L"Simplified Chinese (\x7B80\x4F53\x4E2D\x6587)" },
        { "Traditional Chinese", L"Traditional Chinese (\x7E41\x9AD4\x4E2D\x6587)" },
        { "Japanese",            L"Japanese (\x65E5\x672C\x8A9E)" },
        { "Korean",              L"Korean (\xD55C\xAD6D\xC5B4)" },
        { "English",             L"English" },
        { "French",              L"French (Fran\x00E7" L"ais)" },
        { "German",              L"German (Deutsch)" },
        { "Spanish",             L"Spanish (Espa\x00F1ol)" }
    };
    return kLangs;
}

struct CloudPreset {
    const wchar_t* label;
    const char* endpoint;
    const char* model;
};

const std::vector<CloudPreset>& cloudPresets() {
    static const std::vector<CloudPreset> kPresets = {
        { L"OpenAI",     "https://api.openai.com/v1/chat/completions",                    "gpt-4o-mini" },
        { L"Gemini",     "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions", "gemini-2.5-flash" },
        { L"DeepSeek",   "https://api.deepseek.com/v1/chat/completions",                  "deepseek-chat" },
        { L"OpenRouter", "https://openrouter.ai/api/v1/chat/completions",                 "google/gemini-2.5-flash" }
    };
    return kPresets;
}

std::string getEditUtf8(HWND h) {
    if (!h) return {};
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len), L'\0');
    GetWindowTextW(h, buf.data(), len + 1);
    return trimAscii(wideToUtf8(buf));
}

void setEditUtf8(HWND h, const std::string& s) {
    if (!h) return;
    std::wstring w = utf8ToWide(s);
    SetWindowTextW(h, w.c_str());
}

void applyEllipsisTrimming(IDWriteFactory* dwrite, IDWriteTextFormat* fmt) {
    if (!dwrite || !fmt) return;
    ComPtr<IDWriteInlineObject> sign;
    if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(fmt, &sign)) && sign) {
        DWRITE_TRIMMING tr{};
        tr.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        fmt->SetTrimming(&tr, sign.Get());
    }
}

uint64_t fileSize64(const std::string& pathUtf8) {
    std::wstring w = resolvePathW(pathUtf8);
    if (w.empty()) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fad)) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    LARGE_INTEGER li{};
    li.LowPart = fad.nFileSizeLow;
    li.HighPart = static_cast<LONG>(fad.nFileSizeHigh);
    return li.QuadPart > 0 ? static_cast<uint64_t>(li.QuadPart) : 0;
}

std::wstring formatVramEst(float gb) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"~%.1f GB VRAM", gb);
    return buf;
}

std::wstring formatSpeed(double bps) {
    if (bps <= 1.0) return L"";
    wchar_t buf[40]{};
    if (bps >= 1024.0 * 1024.0) {
        swprintf_s(buf, L"%.1f MB/s", bps / (1024.0 * 1024.0));
    } else {
        swprintf_s(buf, L"%.0f KB/s", bps / 1024.0);
    }
    return buf;
}

std::wstring formatDownloadsCompact(uint64_t dl) {
    wchar_t buf[32]{};
    if (dl >= 1000000ULL) swprintf_s(buf, L"%.1fM dl", dl / 1000000.0);
    else if (dl >= 1000ULL) swprintf_s(buf, L"%.0fK dl", dl / 1000.0);
    else swprintf_s(buf, L"%llu dl", static_cast<unsigned long long>(dl));
    return buf;
}

std::string browseForFile(HWND owner, const wchar_t* filter, const wchar_t* title) {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrTitle = title;
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        return wideToUtf8(fileBuf);
    }
    return {};
}

bool rectsOverlap(const RectF& a, const RectF& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

} // namespace

SettingsWindow::~SettingsWindow() {
    close();
    if (appIcon_) { DestroyIcon(appIcon_); appIcon_ = nullptr; }
}

void SettingsWindow::close() {
    if (modelMgr_) {
        modelMgr_->setProgressObserver(nullptr);
    }
    if (mailbox_) {
        mailbox_->cancelled.store(true, std::memory_order_release);
        mailbox_->hwnd.store(nullptr, std::memory_order_release);
        mailbox_.reset();
    }
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    releaseRenderTarget();
    if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
}

void SettingsWindow::selectTab(int tabIndex) {
    if (tabIndex < 0 || tabIndex > 3) return;
    activeTab_ = static_cast<Tab>(tabIndex);
    activeDropdown_ = DropdownKind::None;
    scrollY_ = 0.0f;
    if (hwnd_) {
        computeLayout();
        positionNativeEdits();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::openAdvancedModalForQa(bool open) {
    if (open) openModal(ModalKind::Advanced);
    else closeModal();
}

bool SettingsWindow::initD2D() {
    if (!d2dFactory_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf()))) return false;
    }
    if (!dwrite_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) return false;
    }

    if (!fmtTitle_) {
        std::wstring displayFont = ui::pickLatinFontFamily(dwrite_.Get(), true);
        std::wstring latinFont = ui::pickLatinFontFamily(dwrite_.Get(), false);
        std::wstring cjkFont = ui::pickCjkFontFamily(dwrite_.Get());

        ui::createTextFormat(dwrite_.Get(), displayFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             17.0f, false, 0.0f, fmtTitle_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_NORMAL,
                             12.0f, false, 0.0f, fmtSubtitle_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             10.5f, false, 0.0f, fmtSection_);
        ui::createTextFormat(dwrite_.Get(), displayFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             14.0f, false, 0.0f, fmtCardTitle_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             11.5f, false, 0.0f, fmtLabel_);
        ui::createTextFormat(dwrite_.Get(), cjkFont.c_str(), L"zh-cn", DWRITE_FONT_WEIGHT_NORMAL,
                             12.5f, false, 0.0f, fmtBody_);
        ui::createTextFormat(dwrite_.Get(), cjkFont.c_str(), L"zh-cn", DWRITE_FONT_WEIGHT_NORMAL,
                             12.5f, true, 17.5f, fmtBodyWrap_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_NORMAL,
                             11.5f, true, 16.0f, fmtSmall_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_NORMAL,
                             11.5f, false, 0.0f, fmtSmallNoWrap_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             11.5f, false, 0.0f, fmtBadge_);
        ui::createTextFormat(dwrite_.Get(), displayFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             22.0f, false, 0.0f, fmtBigMetric_);

        applyEllipsisTrimming(dwrite_.Get(), fmtTitle_.Get());
        applyEllipsisTrimming(dwrite_.Get(), fmtSubtitle_.Get());
        applyEllipsisTrimming(dwrite_.Get(), fmtCardTitle_.Get());
        applyEllipsisTrimming(dwrite_.Get(), fmtBody_.Get());
        applyEllipsisTrimming(dwrite_.Get(), fmtSmallNoWrap_.Get());
        applyEllipsisTrimming(dwrite_.Get(), fmtBadge_.Get());
    }

    if (!rt_) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(d2dFactory_->CreateDCRenderTarget(&props, &rt_))) return false;
    }
    return true;
}

bool SettingsWindow::ensureBackBuffer(int wPx, int hPx) {
    if (wPx <= 0 || hPx <= 0) return false;
    if (backDc_ && backBmp_ && backW_ == wPx && backH_ == hPx) return true;

    if (backDc_) {
        if (backOldBmp_) { SelectObject(backDc_, backOldBmp_); backOldBmp_ = nullptr; }
        if (backBmp_) { DeleteObject(backBmp_); backBmp_ = nullptr; }
        DeleteDC(backDc_);
        backDc_ = nullptr;
    }
    backW_ = 0;
    backH_ = 0;

    HDC sdc = GetDC(nullptr);
    backDc_ = CreateCompatibleDC(sdc);
    ReleaseDC(nullptr, sdc);
    if (!backDc_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = wPx;
    bmi.bmiHeader.biHeight = -hPx;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    backBmp_ = CreateDIBSection(backDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!backBmp_) {
        DeleteDC(backDc_);
        backDc_ = nullptr;
        return false;
    }
    backOldBmp_ = SelectObject(backDc_, backBmp_);
    backW_ = wPx;
    backH_ = hPx;
    return true;
}

void SettingsWindow::releaseRenderTarget() {
    rt_.Reset();
    if (backDc_) {
        if (backOldBmp_) { SelectObject(backDc_, backOldBmp_); backOldBmp_ = nullptr; }
        if (backBmp_) { DeleteObject(backBmp_); backBmp_ = nullptr; }
        DeleteDC(backDc_);
        backDc_ = nullptr;
    }
    backW_ = 0;
    backH_ = 0;
}

void SettingsWindow::updateThemeVisuals() {
    std::string pref = (themeIdx_ == 1) ? "dark" : (themeIdx_ == 2 ? "light" : "auto");
    dark_ = ui::resolveDarkTheme(pref);
    const auto pal = ui::getPalette(dark_);
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    editBgBrush_ = CreateSolidBrush(pal.inputBgRef);

    if (hwnd_) {
        ui::applyWindowTheme(hwnd_, dark_);
        HWND allEdits[] = {
            edHoldMs_, edCloudEndpoint_, edCloudModel_, edCloudApiKey_, edMarketQuery_,
            edAdvEndpoint_, edAdvModel_, edAdvApiKey_, edAdvTransEp_, edAdvTransModel_,
            edAdvGpuLayers_, edAdvCtxSize_, edAdvPort_, edAdvTransPort_, edAdvHfMirror_, edAdvHfToken_,
            edManualName_, edManualModelPath_, edManualMmprojPath_
        };
        for (HWND e : allEdits) {
            if (e) InvalidateRect(e, nullptr, TRUE);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::show(HINSTANCE hInst,
                          HWND owner,
                          const AppConfig& currentCfg,
                          ModelManager* modelMgr,
                          ApplyCallback onApply,
                          BeforeDeleteCallback onBeforeDelete) {
    if (hwnd_) {
        SetForegroundWindow(hwnd_);
        return;
    }

    hInst_ = hInst;
    workingCfg_ = currentCfg;
    onApply_ = std::move(onApply);
    onBeforeDelete_ = std::move(onBeforeDelete);
    if (modelMgr) {
        modelMgr_ = modelMgr;
        ownedModelMgr_.reset();
    } else {
        ownedModelMgr_ = std::make_unique<ModelManager>();
        modelMgr_ = ownedModelMgr_.get();
    }

    activeTab_ = Tab::AiModels;
    activeModal_ = ModalKind::None;
    activeDropdown_ = DropdownKind::None;
    catalogFilter_ = 0;
    scrollY_ = 0.0f;
    hoveredTargetIdx_ = -1;
    dropHoverIdx_ = -1;
    advStatusText_.clear();
    advStatusKind_ = 0;
    cloudStatusText_.clear();
    cloudStatusKind_ = 0;
    marketBusy_ = false;
    marketStatus_.clear();
    marketStatusKind_ = 0;
    marketSearchHits_.clear();
    marketInspect_ = {};
    footerNotice_.clear();
    footerNoticeKind_ = 0;
    dlSnap_ = modelMgr_->downloadState();

    if (!initD2D()) return;
    if (!appIcon_) appIcon_ = createAppIcon();

    mailbox_ = std::make_shared<AsyncMailbox>();

    // Wire live download progress observer from shared ModelManager
    auto mb = mailbox_;
    modelMgr_->setProgressObserver([mb](const DownloadStateSnapshot& snap) {
        if (!mb || mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::DownloadUpdate;
        m.ok = snap.ok;
        m.dlSnap = snap;
        {
            std::lock_guard<std::mutex> lock(mb->mu);
            // Coalesce frequent download progress ticks so UI never lags
            if (!mb->items.empty() && mb->items.back().type == AsyncMsg::Type::DownloadUpdate &&
                mb->items.back().dlSnap.active && snap.active) {
                mb->items.back() = std::move(m);
            } else {
                mb->items.push_back(std::move(m));
            }
        }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    });

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSettingsClass;
    RegisterClassExW(&wc);

    POINT pt{};
    GetCursorPos(&pt);
    HMONITOR hMon = owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
                          : MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    UINT sysDpi = GetDpiForSystem();
    float scale = std::max(1.0f, static_cast<float>(sysDpi ? sysDpi : 96) / 96.0f);
    int monW = mi.rcWork.right - mi.rcWork.left;
    int monH = mi.rcWork.bottom - mi.rcWork.top;
    int clientW = std::min(static_cast<int>(std::round(940.0f * scale)), std::max(680, monW - 80));
    int clientH = std::min(static_cast<int>(std::round(672.0f * scale)), std::max(520, monH - 72));

    DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    RECT wr{ 0, 0, clientW, clientH };
    AdjustWindowRectExForDpi(&wr, style, FALSE, 0, sysDpi ? sysDpi : 96);
    int w = wr.right - wr.left;
    int h = wr.bottom - wr.top;
    int sx = mi.rcWork.left + std::max<int>(0, (monW - w) / 2);
    int sy = mi.rcWork.top + std::max<int>(0, (monH - h) / 2);

    hwnd_ = CreateWindowExW(
        0,
        kSettingsClass,
        L"HoverDict Settings",
        style | WS_VISIBLE,
        sx, sy, w, h,
        owner, nullptr, hInst, this);

    if (hwnd_) {
        if (mailbox_) mailbox_->hwnd.store(hwnd_, std::memory_order_release);
        if (appIcon_) {
            SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(appIcon_));
            SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(appIcon_));
        }
        updateThemeVisuals();
        computeLayout();
        positionNativeEdits();
        InvalidateRect(hwnd_, nullptr, FALSE);
        SetForegroundWindow(hwnd_);
    }
}

void SettingsWindow::createEditControls() {
    auto makeEdit = [&](int id, DWORD extraStyle, const wchar_t* cue) -> HWND {
        HWND h = CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
            0, 0, 100, 22,
            hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        if (h) {
            if (cue && *cue) {
                SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue));
            }
            SetWindowSubclass(h, editSubProc, 1, reinterpret_cast<DWORD_PTR>(this));
        }
        return h;
    };

    edHoldMs_          = makeEdit(IDE_HOLD_MS,           ES_NUMBER,   L"200");
    edCloudEndpoint_   = makeEdit(IDE_CLOUD_ENDPOINT,    0,           L"https://api.openai.com/v1/chat/completions");
    edCloudModel_      = makeEdit(IDE_CLOUD_MODEL,       0,           L"gpt-4o-mini");
    edCloudApiKey_     = makeEdit(IDE_CLOUD_KEY,         ES_PASSWORD, L"sk-...");
    edMarketQuery_     = makeEdit(IDE_MARKET_QUERY,      0,           L"e.g. tencent/Hy-MT3-7B-GGUF or unsloth/Qwen3.5-9B-GGUF");

    edAdvEndpoint_     = makeEdit(IDE_ADV_ENDPOINT,      0,           L"http://127.0.0.1:18080/v1/chat/completions");
    edAdvModel_        = makeEdit(IDE_ADV_MODEL,         0,           L"qwen3-vl-4b");
    edAdvApiKey_       = makeEdit(IDE_ADV_KEY,           ES_PASSWORD, L"Optional");
    edAdvTransEp_      = makeEdit(IDE_ADV_TRANS_EP,      0,           L"http://127.0.0.1:18081/v1/chat/completions");
    edAdvTransModel_   = makeEdit(IDE_ADV_TRANS_MODEL,   0,           L"hy-mt3-7b");
    edAdvGpuLayers_    = makeEdit(IDE_ADV_GPU_LAYERS,    ES_NUMBER,   L"99");
    edAdvCtxSize_      = makeEdit(IDE_ADV_CTX_SIZE,      ES_NUMBER,   L"4096");
    edAdvPort_         = makeEdit(IDE_ADV_PORT,          ES_NUMBER,   L"18080");
    edAdvTransPort_    = makeEdit(IDE_ADV_TRANS_PORT,    ES_NUMBER,   L"18081");
    edAdvHfMirror_     = makeEdit(IDE_ADV_HF_MIRROR,     0,           L"https://huggingface.co");
    edAdvHfToken_      = makeEdit(IDE_ADV_HF_TOKEN,      ES_PASSWORD, L"Optional (for gated HF repos)");

    edManualName_      = makeEdit(IDE_MANUAL_NAME,       0,           L"Display name (optional)");
    edManualModelPath_ = makeEdit(IDE_MANUAL_MODEL_PATH, 0,           L"Path to .gguf model file");
    edManualMmprojPath_= makeEdit(IDE_MANUAL_MMPROJ_PATH,0,           L"Optional path to mmproj .gguf for Vision");
}

void SettingsWindow::destroyEditControls() {
    HWND allEdits[] = {
        edHoldMs_, edCloudEndpoint_, edCloudModel_, edCloudApiKey_, edMarketQuery_,
        edAdvEndpoint_, edAdvModel_, edAdvApiKey_, edAdvTransEp_, edAdvTransModel_,
        edAdvGpuLayers_, edAdvCtxSize_, edAdvPort_, edAdvTransPort_, edAdvHfMirror_, edAdvHfToken_,
        edManualName_, edManualModelPath_, edManualMmprojPath_
    };
    for (HWND e : allEdits) {
        if (e) RemoveWindowSubclass(e, editSubProc, 1);
    }
    edHoldMs_ = edCloudEndpoint_ = edCloudModel_ = edCloudApiKey_ = edMarketQuery_ = nullptr;
    edAdvEndpoint_ = edAdvModel_ = edAdvApiKey_ = edAdvTransEp_ = edAdvTransModel_ = nullptr;
    edAdvGpuLayers_ = edAdvCtxSize_ = edAdvPort_ = edAdvTransPort_ = edAdvHfMirror_ = edAdvHfToken_ = nullptr;
    edManualName_ = edManualModelPath_ = edManualMmprojPath_ = nullptr;
}

void SettingsWindow::refreshInstalledModels() {
    if (!modelMgr_) return;
    installedModels_ = modelMgr_->scanInstalledModels();
    totalStorageBytes_ = modelMgr_->totalManagedStorageBytes(installedModels_);

    // Revalidate selected IDs if a model was deleted
    if (!selectedVisionId_.empty() && !findInstalledById(selectedVisionId_)) {
        selectedVisionId_.clear();
    }
    if (!selectedTranslateId_.empty() && !findInstalledById(selectedTranslateId_)) {
        selectedTranslateId_.clear();
    }
}

const InstalledModel* SettingsWindow::findInstalledById(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& m : installedModels_) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

void SettingsWindow::populateFromConfig(const AppConfig& cfg) {
    refreshInstalledModels();

    shortcutIdx_ = 0;
    const auto& presets = shortcutPresets();
    for (size_t i = 0; i < presets.size(); ++i) {
        if (presets[i].vks == cfg.shortcutVks) { shortcutIdx_ = static_cast<int>(i); break; }
    }
    setEditUtf8(edHoldMs_, std::to_string(cfg.holdMs));
    prefetchOn_ = cfg.shouldPrefetchOnPress();
    themeIdx_ = (cfg.theme == "dark") ? 1 : (cfg.theme == "light" ? 2 : 0);
    autoRead_ = cfg.autoReadOnHover;
    autoDismiss_ = cfg.autoDismissOnLeave;
    ttsAccentIdx_ = (toLowerAscii(cfg.ttsAccent) == "uk") ? 1 : 0;

    targetLangIdx_ = 0;
    const auto& langs = targetLangPresets();
    for (size_t i = 0; i < langs.size(); ++i) {
        if (toLowerAscii(langs[i].value) == toLowerAscii(cfg.targetLanguage)) {
            targetLangIdx_ = static_cast<int>(i);
            break;
        }
    }

    dictList_ = cfg.dictionaries;
    selectedDictIdx_ = dictList_.empty() ? -1 : 0;

    if (!cfg.ai.enabled || cfg.ai.mode == "off") topAiMode_ = 2;
    else if (cfg.ai.mode == "openai_api") topAiMode_ = 1;
    else topAiMode_ = 0;

    visionOn_ = (topAiMode_ == 1) ? cfg.ai.cloudVisionEnabled : cfg.ai.visionEnabled;
    useExternalLocal_ = !cfg.ai.managedLlama.autoStart;

    selectedVisionId_ = modelMgr_->matchActiveVisionId(cfg, installedModels_);
    selectedTranslateId_ = modelMgr_->matchActiveTranslateId(cfg, installedModels_);
    if (!useExternalLocal_ && selectedVisionId_.empty()) {
        // Default to first installed VLM if available
        for (const auto& m : installedModels_) {
            if (m.hasVision()) { selectedVisionId_ = m.id; break; }
        }
    }

    syncCloudEditsFromConfig();
    syncAdvancedEditsFromConfig();
}

void SettingsWindow::syncCloudEditsFromConfig() {
    setEditUtf8(edCloudEndpoint_, workingCfg_.ai.cloudEndpoint);
    setEditUtf8(edCloudModel_, workingCfg_.ai.cloudModel);
    setEditUtf8(edCloudApiKey_, workingCfg_.ai.cloudApiKey);
}

void SettingsWindow::saveCloudEditsToConfig() {
    workingCfg_.ai.cloudEndpoint = getEditUtf8(edCloudEndpoint_);
    workingCfg_.ai.cloudModel = getEditUtf8(edCloudModel_);
    workingCfg_.ai.cloudApiKey = getEditUtf8(edCloudApiKey_);
}

void SettingsWindow::syncAdvancedEditsFromConfig() {
    setEditUtf8(edAdvEndpoint_, workingCfg_.ai.endpoint);
    setEditUtf8(edAdvModel_, workingCfg_.ai.model);
    setEditUtf8(edAdvApiKey_, workingCfg_.ai.apiKey);
    setEditUtf8(edAdvTransEp_, workingCfg_.ai.translateEndpoint);
    setEditUtf8(edAdvTransModel_, workingCfg_.ai.translateModel);
    setEditUtf8(edAdvGpuLayers_, std::to_string(workingCfg_.ai.managedLlama.gpuLayers));
    setEditUtf8(edAdvCtxSize_, std::to_string(workingCfg_.ai.managedLlama.ctxSize));
    setEditUtf8(edAdvPort_, std::to_string(workingCfg_.ai.managedLlama.port));
    setEditUtf8(edAdvTransPort_, std::to_string(workingCfg_.ai.managedLlama.translatePort));
    setEditUtf8(edAdvHfMirror_, workingCfg_.ai.hfMirrorUrl.empty() ? "https://huggingface.co" : workingCfg_.ai.hfMirrorUrl);
    setEditUtf8(edAdvHfToken_, workingCfg_.ai.hfToken);
}

void SettingsWindow::saveAdvancedEditsToConfig() {
    workingCfg_.ai.managedLlama.autoStart = !useExternalLocal_;
    workingCfg_.ai.visionEnabled = visionOn_;
    workingCfg_.ai.cloudVisionEnabled = visionOn_;

    int ngl = std::atoi(getEditUtf8(edAdvGpuLayers_).c_str());
    workingCfg_.ai.managedLlama.gpuLayers = std::max(0, std::min(999, ngl));
    int ctx = std::atoi(getEditUtf8(edAdvCtxSize_).c_str());
    workingCfg_.ai.managedLlama.ctxSize = std::max(512, std::min(32768, ctx > 0 ? ctx : 4096));
    int p1 = std::atoi(getEditUtf8(edAdvPort_).c_str());
    workingCfg_.ai.managedLlama.port = (p1 > 1024 && p1 < 65535) ? p1 : 18080;
    int p2 = std::atoi(getEditUtf8(edAdvTransPort_).c_str());
    workingCfg_.ai.managedLlama.translatePort = (p2 > 1024 && p2 < 65535 && p2 != workingCfg_.ai.managedLlama.port)
        ? p2 : (workingCfg_.ai.managedLlama.port + 1);

    std::string mir = getEditUtf8(edAdvHfMirror_);
    workingCfg_.ai.hfMirrorUrl = mir.empty() ? "https://huggingface.co" : mir;
    workingCfg_.ai.hfToken = getEditUtf8(edAdvHfToken_);

    if (useExternalLocal_) {
        workingCfg_.ai.endpoint = getEditUtf8(edAdvEndpoint_);
        workingCfg_.ai.model = getEditUtf8(edAdvModel_);
        workingCfg_.ai.apiKey = getEditUtf8(edAdvApiKey_);
        workingCfg_.ai.translateEndpoint = getEditUtf8(edAdvTransEp_);
        workingCfg_.ai.translateModel = getEditUtf8(edAdvTransModel_);
        workingCfg_.ai.managedLlama.translateAutoStart = false;
        workingCfg_.ai.mode = (!workingCfg_.ai.translateModel.empty() &&
                               workingCfg_.ai.translateModel != workingCfg_.ai.model)
            ? "local_split" : "local_vlm";
    } else {
        applyInstalledSelectionToWorkingConfig();
    }
}

void SettingsWindow::applyInstalledSelectionToWorkingConfig() {
    if (useExternalLocal_) return;
    const InstalledModel* vm = findInstalledById(selectedVisionId_);
    const InstalledModel* tm = findInstalledById(selectedTranslateId_);
    ModelManager::applyLocalModelSelection(workingCfg_, vm, tm);
    if (!visionOn_) workingCfg_.ai.visionEnabled = false;
    syncAdvancedEditsFromConfig();
}

AppConfig SettingsWindow::buildFinalConfig() {
    saveCloudEditsToConfig();
    if (activeModal_ == ModalKind::Advanced) {
        saveAdvancedEditsToConfig();
    }

    AppConfig cfg = workingCfg_;
    const auto& presets = shortcutPresets();
    if (shortcutIdx_ >= 0 && shortcutIdx_ < static_cast<int>(presets.size())) {
        cfg.shortcutVks = presets[shortcutIdx_].vks;
    }

    int hold = std::atoi(getEditUtf8(edHoldMs_).c_str());
    cfg.holdMs = std::max(50, std::min(2000, hold > 0 ? hold : 200));

    bool autoDef = (cfg.shortcutVks.size() >= 2);
    if (prefetchOn_ == autoDef) cfg.prefetchMode = "auto";
    else cfg.prefetchMode = prefetchOn_ ? "on" : "off";

    cfg.theme = (themeIdx_ == 1) ? "dark" : (themeIdx_ == 2 ? "light" : "auto");
    const auto& langs = targetLangPresets();
    if (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size())) {
        cfg.targetLanguage = langs[targetLangIdx_].value;
    }
    cfg.ttsAccent = (ttsAccentIdx_ == 1) ? "uk" : "us";
    cfg.autoReadOnHover = autoRead_;
    cfg.autoDismissOnLeave = autoDismiss_;
    cfg.dictionaries = dictList_;

    if (topAiMode_ == 2) {
        cfg.ai.enabled = false;
        cfg.ai.mode = "off";
    } else if (topAiMode_ == 1) {
        cfg.ai.enabled = true;
        cfg.ai.mode = "openai_api";
        cfg.ai.cloudVisionEnabled = visionOn_;
    } else {
        cfg.ai.enabled = true;
        if (!useExternalLocal_) {
            const InstalledModel* vm = findInstalledById(selectedVisionId_);
            const InstalledModel* tm = findInstalledById(selectedTranslateId_);
            ModelManager::applyLocalModelSelection(cfg, vm, tm);
            if (!visionOn_) cfg.ai.visionEnabled = false;
        } else {
            cfg.ai.managedLlama.autoStart = false;
            cfg.ai.managedLlama.translateAutoStart = false;
            cfg.ai.visionEnabled = visionOn_;
            cfg.ai.mode = (!cfg.ai.translateModel.empty() && cfg.ai.translateModel != cfg.ai.model)
                ? "local_split" : "local_vlm";
        }
    }
    return cfg;
}

std::string SettingsWindow::activePipelineSummaryUtf8() const {
    if (topAiMode_ == 2) return "Offline dictionaries only (0 VRAM)";
    if (topAiMode_ == 1) {
        std::string cm = getEditUtf8(edCloudModel_);
        if (cm.empty()) cm = workingCfg_.ai.cloudModel;
        return "Cloud API: " + (cm.empty() ? "Not configured" : cm);
    }
    if (useExternalLocal_) {
        std::string m = workingCfg_.ai.model.empty() ? "External" : workingCfg_.ai.model;
        if (!workingCfg_.ai.translateModel.empty() && workingCfg_.ai.translateModel != workingCfg_.ai.model) {
            return "External Split: " + m + " + " + workingCfg_.ai.translateModel;
        }
        return "External Local: " + m;
    }
    const InstalledModel* vm = findInstalledById(selectedVisionId_);
    const InstalledModel* tm = findInstalledById(selectedTranslateId_);
    if (!vm) return "No local Vision model installed — download one below";
    if (tm && tm->id != vm->id) {
        return "Split: " + vm->displayName + " (Detect) + " + tm->displayName + " (Translate)";
    }
    return "All-in-One VLM: " + vm->displayName;
}

void SettingsWindow::openDropdown(DropdownKind kind, const RectF& anchorDocRect) {
    if (activeDropdown_ == kind) {
        closeDropdown();
        return;
    }
    dropItems_.clear();
    dropHoverIdx_ = -1;

    if (kind == DropdownKind::VisionModel) {
        for (const auto& m : installedModels_) {
            if (!m.hasVision()) continue;
            DropdownItem it;
            it.id = m.id;
            it.title = utf8ToWide(m.displayName);
            it.subtitle = utf8ToWide(formatBytesHuman(m.totalBytes) + " · Vision + Translate");
            it.selected = (!useExternalLocal_ && m.id == selectedVisionId_);
            dropItems_.push_back(std::move(it));
        }
        if (dropItems_.empty()) {
            DropdownItem none;
            none.id = "";
            none.title = L"No Vision (VLM) model installed yet";
            none.subtitle = L"Download Qwen3.5 9B or Qwen3-VL 4B from the list below";
            dropItems_.push_back(std::move(none));
        }
    } else if (kind == DropdownKind::TranslateModel) {
        DropdownItem same;
        same.id = "";
        same.title = L"Same as Vision Model (All-in-One)";
        same.subtitle = L"Single model does detection & translation (lowest VRAM)";
        same.selected = selectedTranslateId_.empty();
        dropItems_.push_back(std::move(same));

        // Put dedicated translators first, then other installed models
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& m : installedModels_) {
                bool isTransOnly = (m.role == ModelRole::TranslatorOnly);
                if ((pass == 0 && !isTransOnly) || (pass == 1 && isTransOnly)) continue;
                if (m.id == selectedVisionId_) continue;
                DropdownItem it;
                it.id = m.id;
                it.title = utf8ToWide(m.displayName);
                std::string tag = m.isDedicatedMt ? "Dedicated Translator (Split)"
                                                  : (isTransOnly ? "Text LLM Translator (Split)" : "VLM as Translator (Split)");
                it.subtitle = utf8ToWide(formatBytesHuman(m.totalBytes) + " · " + tag);
                it.selected = (m.id == selectedTranslateId_);
                dropItems_.push_back(std::move(it));
            }
        }
    } else if (kind == DropdownKind::Shortcut) {
        const auto& presets = shortcutPresets();
        for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
            DropdownItem it;
            it.id = std::to_string(i);
            it.title = presets[i].label;
            it.selected = (i == shortcutIdx_);
            dropItems_.push_back(std::move(it));
        }
    } else if (kind == DropdownKind::TargetLang) {
        const auto& langs = targetLangPresets();
        for (int i = 0; i < static_cast<int>(langs.size()); ++i) {
            DropdownItem it;
            it.id = std::to_string(i);
            it.title = langs[i].label;
            it.selected = (i == targetLangIdx_);
            dropItems_.push_back(std::move(it));
        }
    }

    float itemH = (kind == DropdownKind::VisionModel || kind == DropdownKind::TranslateModel) ? kDropItemH : 29.0f;
    float dropH = std::min(280.0f, static_cast<float>(dropItems_.size()) * itemH + 10.0f);
    float dropW = std::max(anchorDocRect.width(), 240.0f);
    float left = anchorDocRect.left;
    if (left + dropW > clientW_ - 14.0f) left = std::max(sidebarW_ + 10.0f, clientW_ - 14.0f - dropW);

    float anchorBotWin = anchorDocRect.bottom - scrollY_;
    float anchorTopWin = anchorDocRect.top - scrollY_;
    float top = anchorBotWin + 4.0f;
    if (top + dropH > clientH_ - kFooterH - 6.0f && anchorTopWin - 4.0f - dropH > kHeaderH) {
        top = anchorTopWin - 4.0f - dropH;
    }

    dropRect_ = { left, top, left + dropW, top + dropH };
    activeDropdown_ = kind;
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::closeDropdown() {
    if (activeDropdown_ == DropdownKind::None) return;
    activeDropdown_ = DropdownKind::None;
    dropHoverIdx_ = -1;
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::openModal(ModalKind kind) {
    closeDropdown();
    if (kind == ModalKind::Advanced) {
        syncAdvancedEditsFromConfig();
        advStatusText_.clear();
        advStatusKind_ = 0;
    } else if (kind == ModalKind::AddManual) {
        setEditUtf8(edManualName_, "");
        setEditUtf8(edManualModelPath_, "");
        setEditUtf8(edManualMmprojPath_, "");
        manualRoleIdx_ = 0;
        manualDedicatedMt_ = false;
        manualError_.clear();
    } else if (kind == ModalKind::ConfirmDelete) {
        deleteError_.clear();
    }
    activeModal_ = kind;
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::closeModal() {
    if (activeModal_ == ModalKind::None) return;
    activeModal_ = ModalKind::None;
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::computeLayout() {
    if (!hwnd_) return;
    UINT dpi = GetDpiForWindow(hwnd_);
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi ? dpi : 96) / 96.0f);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;

    sidebarW_ = (clientW_ >= 820.0f) ? 204.0f : 172.0f;
    const float contentX = sidebarW_;
    const float contentW = std::max(360.0f, clientW_ - contentX);
    const float cardLeft = contentX + kBodyPadX;
    const float cardW = std::max(310.0f, contentW - kBodyPadX * 2.0f);
    const float ix = cardLeft + kCardPadX;
    const float innerW = cardW - kCardPadX * 2.0f;
    const float footerTop = clientH_ - kFooterH;

    targets_.clear();
    catalogCards_.clear();
    installedRows_.clear();
    marketHitRows_.clear();
    marketQuantRows_.clear();

    // Reset edit rects
    rEdHoldMs_ = rEdCloudEndpoint_ = rEdCloudModel_ = rEdCloudApiKey_ = rEdMarketQuery_ = {};
    rEdAdvEndpoint_ = rEdAdvModel_ = rEdAdvApiKey_ = rEdAdvTransEp_ = rEdAdvTransModel_ = {};
    rEdAdvGpuLayers_ = rEdAdvCtxSize_ = rEdAdvPort_ = rEdAdvTransPort_ = rEdAdvHfMirror_ = rEdAdvHfToken_ = {};
    rEdManualName_ = rEdManualModelPath_ = rEdManualMmprojPath_ = {};
    rMarketDownloadBtn_ = rMarketVisionToggle_ = rMarketMtToggle_ = {};

    auto addTarget = [&](int kind, const RectF& r, bool sticky = false, int idx = -1, std::string arg = {}) {
        targets_.push_back({ kind, idx, std::move(arg), r, sticky });
    };

    // ---- 1) SIDEBAR NAV TARGETS (sticky) ----
    {
        float ny = 76.0f;
        for (int i = 0; i < 4; ++i) {
            RectF nr{ 12.0f, ny, sidebarW_ - 12.0f, ny + 38.0f };
            addTarget(ACT_NAV_TAB, nr, true, i);
            ny += 42.0f;
        }
        // Bottom sidebar clickable Storage summary card -> jumps to Model Library
        RectF storageSide{ 12.0f, clientH_ - 66.0f, sidebarW_ - 12.0f, clientH_ - 14.0f };
        addTarget(ACT_NAV_TAB, storageSide, true, 1);
    }

    // ---- 2) HEADER CONTEXTUAL BUTTONS (sticky) ----
    {
        float btnY = 14.0f;
        float btnH = 31.0f;
        float rightEdge = clientW_ - kBodyPadX;
        if (activeTab_ == Tab::AiModels) {
            RectF advBtn{ rightEdge - 138.0f, btnY, rightEdge, btnY + btnH };
            addTarget(ACT_OPEN_ADVANCED, advBtn, true, 1);
        } else if (activeTab_ == Tab::Library) {
            RectF addBtn{ rightEdge - 118.0f, btnY, rightEdge, btnY + btnH };
            RectF openBtn{ addBtn.left - 8.0f - 104.0f, btnY, addBtn.left - 8.0f, btnY + btnH };
            addTarget(ACT_OPEN_ADD_MANUAL, addBtn, true, 0);
            addTarget(ACT_OPEN_MODELS_FOLDER, openBtn, true, 0);
        } else if (activeTab_ == Tab::Dictionaries) {
            RectF addDict{ rightEdge - 132.0f, btnY, rightEdge, btnY + btnH };
            addTarget(ACT_DICT_ADD, addDict, true, 0);
        }
    }

    // ---- 3) STICKY FOOTER BUTTONS ----
    {
        float btnY = footerTop + (kFooterH - 34.0f) * 0.5f;
        RectF saveR{ clientW_ - kBodyPadX - 122.0f, btnY, clientW_ - kBodyPadX, btnY + 34.0f };
        RectF cancelR{ saveR.left - 10.0f - 84.0f, btnY, saveR.left - 10.0f, btnY + 34.0f };
        addTarget(ACT_SAVE, saveR, true);
        addTarget(ACT_CANCEL, cancelR, true);
    }

    // ---- 4) TAB SCROLLABLE BODY ----
    float y = kHeaderH + 16.0f;

    if (activeTab_ == Tab::AiModels) {
        // ---- CARD A: ACTIVE AI PIPELINE ----
        float cTop = y;
        float cy = cTop + kCardPadY;

        // Top row: label on left, 3-way mode segmented control on right
        float segW = std::min(288.0f, innerW * 0.58f);
        float segX = ix + innerW - segW;
        float segH = 29.0f;
        float eachW = (segW - 6.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            RectF sr{ segX + 3.0f + i * eachW, cy + 3.0f, segX + 3.0f + (i + 1) * eachW, cy + segH - 3.0f };
            addTarget(ACT_TOP_MODE, sr, false, i);
        }
        cy += segH + 14.0f;

        if (topAiMode_ == 0) {
            // Local Models: Vision & Translation Pickers (2-col responsive -> 1-col when narrow)
            bool twoCol = (innerW >= 470.0f);
            float colGap = 14.0f;
            float colW = twoCol ? std::floor((innerW - colGap) * 0.5f) : innerW;

            cy += 17.0f; // Field label
            rVisionPicker_ = { ix, cy, ix + colW, cy + 38.0f };
            addTarget(ACT_OPEN_VISION_DROP, rVisionPicker_, false);

            if (twoCol) {
                rTranslatePicker_ = { ix + colW + colGap, cy, ix + innerW, cy + 38.0f };
                cy += 38.0f + 12.0f;
            } else {
                cy += 38.0f + 10.0f + 17.0f;
                rTranslatePicker_ = { ix, cy, ix + innerW, cy + 38.0f };
                cy += 38.0f + 12.0f;
            }
            addTarget(ACT_OPEN_TRANS_DROP, rTranslatePicker_, false);

            // 1-line pipeline summary strip height
            cy += 22.0f;
        } else if (topAiMode_ == 1) {
            // Cloud API quick presets + fields
            float px = ix;
            const auto& cp = cloudPresets();
            for (int i = 0; i < static_cast<int>(cp.size()); ++i) {
                float pw = 86.0f;
                RectF pr{ px, cy, px + pw, cy + 26.0f };
                addTarget(ACT_CLOUD_PRESET, pr, false, i);
                px += pw + 8.0f;
            }
            cy += 26.0f + 12.0f;

            cy += 16.0f;
            rEdCloudEndpoint_ = { ix, cy, ix + innerW, cy + kInputH };
            cy += kInputH + 10.0f;

            cy += 16.0f;
            float gap = 12.0f;
            float mw = std::floor((innerW - gap) * 0.48f);
            rEdCloudModel_ = { ix, cy, ix + mw, cy + kInputH };
            rEdCloudApiKey_ = { ix + mw + gap, cy, ix + innerW, cy + kInputH };
            cy += kInputH + 12.0f;

            RectF testBtn{ ix, cy, ix + 128.0f, cy + 30.0f };
            addTarget(ACT_CLOUD_TEST, testBtn, false);
            cy += 30.0f;
        } else {
            // Offline only note
            cy += 32.0f;
        }

        rPipelineCard_ = { cardLeft, cTop, cardLeft + cardW, cy + kCardPadY };
        y = rPipelineCard_.bottom + 18.0f;

        // ---- SECTION B: OFFICIAL RECOMMENDED PARETO MODELS ----
        {
            // Filter pills row
            float filterW = 294.0f;
            float fx = cardLeft + cardW - filterW;
            if (fx < cardLeft + 220.0f) {
                // Narrow layout: put filter row beneath title
                y += 34.0f;
                fx = cardLeft;
            }
            float fEach = (filterW - 6.0f) / 3.0f;
            for (int i = 0; i < 3; ++i) {
                RectF fr{ fx + 3.0f + i * fEach, y + 3.0f, fx + 3.0f + (i + 1) * fEach, y + 27.0f };
                addTarget(ACT_CATALOG_FILTER, fr, false, i);
            }
            y += 40.0f;

            const auto& catalog = getOfficialModelCatalog();
            std::vector<int> visibleIdx;
            for (int i = 0; i < static_cast<int>(catalog.size()); ++i) {
                if (catalogFilter_ == 1 && catalog[i].role != ModelRole::VisionAndTranslate) continue;
                if (catalogFilter_ == 2 && catalog[i].role != ModelRole::TranslatorOnly) continue;
                visibleIdx.push_back(i);
            }

            bool twoCols = (cardW >= 576.0f);
            float gridGap = 12.0f;
            float colW = twoCols ? std::floor((cardW - gridGap) * 0.5f) : cardW;
            float cardH = 148.0f;

            for (size_t k = 0; k < visibleIdx.size(); ++k) {
                int cIdx = visibleIdx[k];
                const auto& spec = catalog[cIdx];
                int col = twoCols ? static_cast<int>(k % 2) : 0;
                int row = twoCols ? static_cast<int>(k / 2) : static_cast<int>(k);

                float cx = cardLeft + col * (colW + gridGap);
                float cy0 = y + row * (cardH + gridGap);

                CatalogCardLayout cl;
                cl.catalogIdx = cIdx;
                cl.cardRect = { cx, cy0, cx + colW, cy0 + cardH };

                const InstalledModel* inst = findInstalledById(spec.id);
                cl.isInstalled = (inst != nullptr);
                cl.installedBytes = inst ? inst->totalBytes : 0;
                cl.isDownloading = (dlSnap_.active && dlSnap_.modelId == spec.id);
                cl.isActiveVision = (topAiMode_ == 0 && !useExternalLocal_ && selectedVisionId_ == spec.id);
                cl.isActiveTranslate = (topAiMode_ == 0 && !useExternalLocal_ && selectedTranslateId_ == spec.id);

                float footY = cl.cardRect.bottom - 40.0f;
                if (cl.isDownloading) {
                    cl.actionBtnRect = { cl.cardRect.right - 14.0f - 72.0f, footY, cl.cardRect.right - 14.0f, footY + 28.0f };
                    cl.progressBarRect = { cl.cardRect.left + 14.0f, footY + 14.0f, cl.actionBtnRect.left - 12.0f, footY + 22.0f };
                    addTarget(ACT_CATALOG_CANCEL_DL, cl.actionBtnRect, false, cIdx, spec.id);
                } else if (cl.isInstalled) {
                    float bw = 112.0f;
                    cl.actionBtnRect = { cl.cardRect.right - 14.0f - bw, footY, cl.cardRect.right - 14.0f, footY + 28.0f };
                    addTarget(ACT_CATALOG_USE, cl.actionBtnRect, false, cIdx, spec.id);
                } else {
                    float bw = 128.0f;
                    cl.actionBtnRect = { cl.cardRect.right - 14.0f - bw, footY, cl.cardRect.right - 14.0f, footY + 28.0f };
                    addTarget(ACT_CATALOG_DOWNLOAD, cl.actionBtnRect, false, cIdx, spec.id);
                }

                catalogCards_.push_back(cl);
            }

            int totalRows = twoCols ? static_cast<int>((visibleIdx.size() + 1) / 2) : static_cast<int>(visibleIdx.size());
            if (totalRows > 0) {
                y += totalRows * cardH + (totalRows - 1) * gridGap + 18.0f;
            }
        }
    } else if (activeTab_ == Tab::Library) {
        // ---- CARD 1: STORAGE OVERVIEW ----
        {
            float cTop = y;
            float cy = cTop + kCardPadY + 72.0f;
            rStorageCard_ = { cardLeft, cTop, cardLeft + cardW, cy + kCardPadY };
            y = rStorageCard_.bottom + kCardGap;
        }

        // ---- CARD 2: INSTALLED MODELS ----
        {
            float cTop = y;
            float cy = cTop + kCardPadY + 26.0f;
            if (installedModels_.empty()) {
                cy += 48.0f;
            } else {
                for (int i = 0; i < static_cast<int>(installedModels_.size()); ++i) {
                    const auto& m = installedModels_[i];
                    float rowH = 62.0f;
                    InstalledRowLayout rl;
                    rl.installedIdx = i;
                    rl.rowRect = { ix, cy, ix + innerW, cy + rowH };
                    rl.isActiveVision = (topAiMode_ == 0 && !useExternalLocal_ && selectedVisionId_ == m.id);
                    rl.isActiveTranslate = (topAiMode_ == 0 && !useExternalLocal_ && selectedTranslateId_ == m.id);

                    float btnY = cy + (rowH - 28.0f) * 0.5f;
                    rl.deleteBtnRect = { ix + innerW - 72.0f, btnY, ix + innerW - 8.0f, btnY + 28.0f };
                    rl.useBtnRect    = { rl.deleteBtnRect.left - 8.0f - 76.0f, btnY, rl.deleteBtnRect.left - 8.0f, btnY + 28.0f };

                    addTarget(ACT_INSTALLED_USE, rl.useBtnRect, false, i, m.id);
                    addTarget(ACT_INSTALLED_DELETE, rl.deleteBtnRect, false, i, m.id);

                    installedRows_.push_back(rl);
                    cy += rowH + 8.0f;
                }
                cy -= 2.0f;
            }
            rInstalledCard_ = { cardLeft, cTop, cardLeft + cardW, cy + kCardPadY };
            y = rInstalledCard_.bottom + kCardGap;
        }

        // ---- CARD 3: DOWNLOAD FROM HUGGING FACE MARKET ----
        {
            float cTop = y;
            float cy = cTop + kCardPadY + 38.0f; // Section title + subtitle

            float btnW = 114.0f;
            rEdMarketQuery_ = { ix, cy, ix + innerW - btnW - 10.0f, cy + kInputH };
            RectF lookupBtn{ ix + innerW - btnW, cy, ix + innerW, cy + kInputH };
            addTarget(ACT_MARKET_LOOKUP, lookupBtn, false);
            cy += kInputH + 10.0f;

            if (!marketStatus_.empty()) {
                cy += 22.0f;
            }

            if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
                cy += 26.0f; // Repo header line

                // Optional Vision + Dedicated MT toggles
                if (!marketInspect_.mmprojFiles.empty()) {
                    rMarketVisionToggle_ = { ix, cy, ix + innerW, cy + 24.0f };
                    addTarget(ACT_MARKET_TOGGLE_VISION, rMarketVisionToggle_, false);
                    cy += 28.0f;
                }
                rMarketMtToggle_ = { ix, cy, ix + innerW, cy + 24.0f };
                addTarget(ACT_MARKET_TOGGLE_MT, rMarketMtToggle_, false);
                cy += 30.0f;

                int showN = std::min<int>(static_cast<int>(marketInspect_.modelFiles.size()), 8);
                for (int i = 0; i < showN; ++i) {
                    RectF rr{ ix, cy, ix + innerW, cy + 32.0f };
                    marketQuantRows_.push_back({ i, rr, rr });
                    addTarget(ACT_MARKET_SELECT_QUANT, rr, false, i);
                    cy += 36.0f;
                }
                cy += 6.0f;

                rMarketDownloadBtn_ = { ix, cy, ix + 210.0f, cy + 32.0f };
                if (dlSnap_.active) {
                    addTarget(ACT_CATALOG_CANCEL_DL, { ix + innerW - 84.0f, cy, ix + innerW, cy + 32.0f }, false);
                } else {
                    addTarget(ACT_MARKET_DOWNLOAD, rMarketDownloadBtn_, false);
                }
                cy += 34.0f;
            } else if (!marketSearchHits_.empty()) {
                int showN = std::min<int>(static_cast<int>(marketSearchHits_.size()), 8);
                for (int i = 0; i < showN; ++i) {
                    RectF rr{ ix, cy, ix + innerW, cy + 36.0f };
                    RectF br{ ix + innerW - 84.0f, cy + 4.0f, ix + innerW - 6.0f, cy + 32.0f };
                    marketHitRows_.push_back({ i, rr, br });
                    addTarget(ACT_MARKET_INSPECT_HIT, rr, false, i, marketSearchHits_[i].repoId);
                    cy += 40.0f;
                }
            }

            rMarketCard_ = { cardLeft, cTop, cardLeft + cardW, cy + kCardPadY };
            y = rMarketCard_.bottom + 18.0f;
        }
    } else if (activeTab_ == Tab::General) {
        // Card 1: Hover Trigger
        {
            float cTop = y;
            float cy = cTop + kCardPadY + 24.0f + 16.0f;
            float gap = 14.0f;
            float delayW = 144.0f;
            float shortW = innerW - delayW - gap;
            rShortcutBtn_ = { ix, cy, ix + shortW, cy + kInputH };
            rEdHoldMs_    = { ix + shortW + gap, cy, ix + innerW, cy + kInputH };
            addTarget(ACT_SHORTCUT_DROP, rShortcutBtn_, false);
            cy += kInputH + 14.0f;

            RectF prefR{ ix, cy, ix + innerW, cy + 34.0f };
            addTarget(ACT_TOGGLE_PREFETCH, prefR, false);
            cy += 36.0f;

            rGeneralCard1_ = { cardLeft, cTop, cardLeft + cardW, cy + kCardPadY };
            y = rGeneralCard1_.bottom + kCardGap;
        }

        // Card 2: Appearance & Language
        {
            float cTop = y;
            float cy = cTop + kCardPadY + 26.0f;

            float segW = 234.0f;
            float segX = ix + innerW - segW;
            float segH = 29.0f;
            float eachW = (segW - 6.0f) / 3.0f;
            for (int i = 0; i < 3; ++i) {
                addTarget(ACT_THEME_SEG, { segX + 3.0f + i * eachW, cy + 3.0f, segX + 3.0f + (i + 1) * eachW, cy + segH - 3.0f }, false, i);
            }
            cy += segH + 14.0f;

            float langW = std::min(260.0f, innerW * 0.55f);
            rTargetLangBtn_ = { ix + innerW - langW, cy, ix + innerW, cy + kInputH };
            addTarget(ACT_TARGET_LANG_DROP, rTargetLangBtn_, false);
            cy += kInputH + 14.0f;

            addTarget(ACT_TOGGLE_AUTODISMISS, { ix, cy, ix + innerW, cy + 26.0f }, false);
            cy += 28.0f;

            rGeneralCard2_ = { cardLeft, cTop, cardLeft + cardW, cy + kCardPadY };
            y = rGeneralCard2_.bottom + kCardGap;
        }

        // Card 3: Pronunciation / TTS
        {
            float cTop = y;
            float cy = cTop + kCardPadY + 26.0f;
            addTarget(ACT_TOGGLE_AUTOREAD, { ix, cy, ix + innerW, cy + 26.0f }, false);
            cy += 34.0f;

            float segW = 200.0f;
            float segX = ix + innerW - segW;
            float segH = 29.0f;
            float eachW = (segW - 6.0f) / 2.0f;
            for (int i = 0; i < 2; ++i) {
                addTarget(ACT_TTS_ACCENT_SEG, { segX + 3.0f + i * eachW, cy + 3.0f, segX + 3.0f + (i + 1) * eachW, cy + segH - 3.0f }, false, i);
            }
            cy += segH + 4.0f;

            rGeneralCard3_ = { cardLeft, cTop, cardLeft + cardW, cy + kCardPadY };
            y = rGeneralCard3_.bottom + 18.0f;
        }
    } else if (activeTab_ == Tab::Dictionaries) {
        float cTop = y;
        float cy = cTop + kCardPadY + 28.0f;
        float btnW = 104.0f;
        float listW = innerW - btnW - 14.0f;
        float listH = std::max(180.0f, static_cast<float>(dictList_.size()) * 36.0f + 16.0f);
        rDictBox_ = { ix, cy, ix + listW, cy + listH };

        for (int i = 0; i < static_cast<int>(dictList_.size()); ++i) {
            RectF rr{ rDictBox_.left + 6.0f, rDictBox_.top + 6.0f + i * 36.0f, rDictBox_.right - 6.0f, rDictBox_.top + 38.0f + i * 36.0f };
            addTarget(ACT_DICT_SELECT, rr, false, i);
        }

        float bx = ix + listW + 14.0f;
        addTarget(ACT_DICT_ADD,    { bx, cy,         bx + btnW, cy + 30.0f }, false, 1);
        addTarget(ACT_DICT_REMOVE, { bx, cy + 38.0f, bx + btnW, cy + 68.0f }, false);
        addTarget(ACT_DICT_UP,     { bx, cy + 76.0f, bx + btnW, cy + 106.0f }, false);
        addTarget(ACT_DICT_DOWN,   { bx, cy + 114.0f,bx + btnW, cy + 144.0f }, false);

        rDictCard_ = { cardLeft, cTop, cardLeft + cardW, cy + listH + kCardPadY };
        y = rDictCard_.bottom + 18.0f;
    }

    bodyContentH_ = y - kHeaderH;
    float viewH = std::max(1.0f, footerTop - kHeaderH);
    maxScrollY_ = std::max(0.0f, bodyContentH_ - viewH);
    if (scrollY_ > maxScrollY_) scrollY_ = maxScrollY_;
    if (scrollY_ < 0.0f) scrollY_ = 0.0f;

    // ---- 5) MODAL OVERLAY LAYOUT (window coords, sticky) ----
    if (activeModal_ == ModalKind::Advanced) {
        float mw = std::min(620.0f, clientW_ - 40.0f);
        float mh = useExternalLocal_ ? std::min(486.0f, clientH_ - 32.0f) : std::min(368.0f, clientH_ - 32.0f);
        float ml = std::floor((clientW_ - mw) * 0.5f);
        float mt = std::floor((clientH_ - mh) * 0.5f);
        modalCardRect_ = { ml, mt, ml + mw, mt + mh };

        // Clear non-modal targets so clicks never leak behind modal
        targets_.clear();
        addTarget(ACT_MODAL_CLOSE, { modalCardRect_.right - 38.0f, modalCardRect_.top + 12.0f, modalCardRect_.right - 12.0f, modalCardRect_.top + 38.0f }, true, 0);

        float mx = ml + 20.0f;
        float miw = mw - 40.0f;
        float my = mt + 58.0f;

        // Backend segmented toggle: Managed llama-server vs External (Ollama/LM Studio)
        float segH = 30.0f;
        float sw = (miw - 6.0f) * 0.5f;
        addTarget(ACT_ADV_BACKEND_SEG, { mx + 3.0f, my + 3.0f, mx + 3.0f + sw, my + segH - 3.0f }, true, 0);
        addTarget(ACT_ADV_BACKEND_SEG, { mx + 3.0f + sw, my + 3.0f, mx + miw - 3.0f, my + segH - 3.0f }, true, 1);
        my += segH + 14.0f;

        // Vision toggle
        addTarget(ACT_ADV_TOGGLE_VISION, { mx, my, mx + miw, my + 24.0f }, true);
        my += 34.0f;

        float gap = 10.0f;
        if (useExternalLocal_) {
            // External endpoints & models
            my += 16.0f;
            float epW = std::floor((miw - gap) * 0.64f);
            rEdAdvEndpoint_ = { mx, my, mx + epW, my + 30.0f };
            rEdAdvModel_    = { mx + epW + gap, my, mx + miw, my + 30.0f };
            my += 30.0f + 10.0f;

            my += 16.0f;
            rEdAdvTransEp_    = { mx, my, mx + epW, my + 30.0f };
            rEdAdvTransModel_ = { mx + epW + gap, my, mx + miw, my + 30.0f };
            my += 30.0f + 10.0f;

            my += 16.0f;
            rEdAdvApiKey_ = { mx, my, mx + miw, my + 30.0f };
            my += 30.0f + 16.0f;
        } else {
            // Managed llama-server tuning (4 compact numeric fields in 1 row)
            my += 16.0f;
            float qW = std::floor((miw - gap * 3.0f) / 4.0f);
            rEdAdvGpuLayers_ = { mx, my, mx + qW, my + 30.0f };
            rEdAdvCtxSize_   = { mx + (qW + gap), my, mx + (qW + gap) + qW, my + 30.0f };
            rEdAdvPort_      = { mx + (qW + gap) * 2.0f, my, mx + (qW + gap) * 2.0f + qW, my + 30.0f };
            rEdAdvTransPort_ = { mx + (qW + gap) * 3.0f, my, mx + miw, my + 30.0f };
            my += 30.0f + 18.0f;
        }

        // Hugging Face Market Download settings
        my += 26.0f; // Section label + 22px preset chips
        addTarget(ACT_ADV_MIRROR_PRESET, { mx + miw - 208.0f, my - 26.0f, mx + miw - 106.0f, my - 4.0f }, true, 0);
        addTarget(ACT_ADV_MIRROR_PRESET, { mx + miw - 100.0f, my - 26.0f, mx + miw,          my - 4.0f }, true, 1);

        float mirW = std::floor((miw - gap) * 0.56f);
        rEdAdvHfMirror_ = { mx, my, mx + mirW, my + 30.0f };
        rEdAdvHfToken_  = { mx + mirW + gap, my, mx + miw, my + 30.0f };
        my += 30.0f + 14.0f;

        // Action row: Auto-Detect Local + Test Connection
        addTarget(ACT_ADV_AUTO_DETECT, { mx, my, mx + 142.0f, my + 30.0f }, true);
        addTarget(ACT_ADV_TEST_CONN,   { mx + 152.0f, my, mx + 278.0f, my + 30.0f }, true);

        // Modal footer
        float mFootY = modalCardRect_.bottom - 46.0f;
        addTarget(ACT_ADV_DONE, { modalCardRect_.right - 20.0f - 104.0f, mFootY, modalCardRect_.right - 20.0f, mFootY + 32.0f }, true);
    } else if (activeModal_ == ModalKind::AddManual) {
        float mw = std::min(540.0f, clientW_ - 44.0f);
        float mh = 376.0f;
        float ml = std::floor((clientW_ - mw) * 0.5f);
        float mt = std::floor((clientH_ - mh) * 0.5f);
        modalCardRect_ = { ml, mt, ml + mw, mt + mh };

        targets_.clear();
        addTarget(ACT_MODAL_CLOSE, { modalCardRect_.right - 38.0f, modalCardRect_.top + 12.0f, modalCardRect_.right - 12.0f, modalCardRect_.top + 38.0f }, true, 0);

        float mx = ml + 20.0f;
        float miw = mw - 40.0f;
        float my = mt + 68.0f;

        rEdManualName_ = { mx, my, mx + miw, my + 30.0f };
        my += 30.0f + 24.0f;

        float brW = 86.0f;
        rEdManualModelPath_ = { mx, my, mx + miw - brW - 8.0f, my + 30.0f };
        addTarget(ACT_MANUAL_BROWSE_MODEL, { mx + miw - brW, my, mx + miw, my + 30.0f }, true);
        my += 30.0f + 24.0f;

        rEdManualMmprojPath_ = { mx, my, mx + miw - brW - 8.0f, my + 30.0f };
        addTarget(ACT_MANUAL_BROWSE_MMPROJ, { mx + miw - brW, my, mx + miw, my + 30.0f }, true);
        my += 30.0f + 16.0f;

        float segH = 29.0f;
        float sw = (miw - 6.0f) * 0.5f;
        addTarget(ACT_MANUAL_ROLE_SEG, { mx + 3.0f, my + 3.0f, mx + 3.0f + sw, my + segH - 3.0f }, true, 0);
        addTarget(ACT_MANUAL_ROLE_SEG, { mx + 3.0f + sw, my + 3.0f, mx + miw - 3.0f, my + segH - 3.0f }, true, 1);
        my += segH + 10.0f;

        addTarget(ACT_MANUAL_TOGGLE_MT, { mx, my, mx + miw, my + 24.0f }, true);

        float mFootY = modalCardRect_.bottom - 48.0f;
        addTarget(ACT_MANUAL_SUBMIT, { modalCardRect_.right - 20.0f - 112.0f, mFootY, modalCardRect_.right - 20.0f, mFootY + 32.0f }, true);
        addTarget(ACT_MODAL_CLOSE,   { modalCardRect_.right - 20.0f - 112.0f - 10.0f - 82.0f, mFootY, modalCardRect_.right - 20.0f - 112.0f - 10.0f, mFootY + 32.0f }, true, 1);
    } else if (activeModal_ == ModalKind::ConfirmDelete) {
        float mw = std::min(460.0f, clientW_ - 44.0f);
        float mh = 224.0f;
        float ml = std::floor((clientW_ - mw) * 0.5f);
        float mt = std::floor((clientH_ - mh) * 0.5f);
        modalCardRect_ = { ml, mt, ml + mw, mt + mh };

        targets_.clear();
        addTarget(ACT_MODAL_CLOSE, { modalCardRect_.right - 38.0f, modalCardRect_.top + 12.0f, modalCardRect_.right - 12.0f, modalCardRect_.top + 38.0f }, true, 0);

        float mFootY = modalCardRect_.bottom - 48.0f;
        if (pendingDeleteModel_.source == "manual") {
            addTarget(ACT_DELETE_CONFIRM_DISK,   { modalCardRect_.right - 20.0f - 128.0f, mFootY, modalCardRect_.right - 20.0f, mFootY + 32.0f }, true);
            addTarget(ACT_DELETE_CONFIRM_UNLINK, { modalCardRect_.right - 20.0f - 128.0f - 8.0f - 118.0f, mFootY, modalCardRect_.right - 20.0f - 128.0f - 8.0f, mFootY + 32.0f }, true);
            addTarget(ACT_MODAL_CLOSE,           { modalCardRect_.left + 20.0f, mFootY, modalCardRect_.left + 96.0f, mFootY + 32.0f }, true, 1);
        } else {
            addTarget(ACT_DELETE_CONFIRM_DISK, { modalCardRect_.right - 20.0f - 134.0f, mFootY, modalCardRect_.right - 20.0f, mFootY + 32.0f }, true);
            addTarget(ACT_MODAL_CLOSE,         { modalCardRect_.right - 20.0f - 134.0f - 10.0f - 82.0f, mFootY, modalCardRect_.right - 20.0f - 134.0f - 10.0f, mFootY + 32.0f }, true, 1);
        }
    }
}

void SettingsWindow::positionNativeEdits() {
    if (!hwnd_) return;

    HWND allEdits[] = {
        edHoldMs_, edCloudEndpoint_, edCloudModel_, edCloudApiKey_, edMarketQuery_,
        edAdvEndpoint_, edAdvModel_, edAdvApiKey_, edAdvTransEp_, edAdvTransModel_,
        edAdvGpuLayers_, edAdvCtxSize_, edAdvPort_, edAdvTransPort_, edAdvHfMirror_, edAdvHfToken_,
        edManualName_, edManualModelPath_, edManualMmprojPath_
    };

    if (!editFont_ || std::fabs(editFontDpi_ - dpiScale_) > 0.01f) {
        int fontPx = -static_cast<int>(std::round(13.0f * dpiScale_));
        HFONT newFont = CreateFontW(fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        if (newFont) {
            for (HWND e : allEdits) {
                if (e) SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(newFont), FALSE);
            }
            if (editFont_) DeleteObject(editFont_);
            editFont_ = newFont;
            editFontDpi_ = dpiScale_;

            HDC dc = GetDC(hwnd_);
            HGDIOBJ old = SelectObject(dc, editFont_);
            TEXTMETRICW tm{};
            GetTextMetricsW(dc, &tm);
            SelectObject(dc, old);
            ReleaseDC(hwnd_, dc);
            editHeightPx_ = std::max(16, static_cast<int>(tm.tmHeight + 2));
        }
    }

    const float viewTop = kHeaderH + 2.0f;
    const float viewBot = clientH_ - kFooterH - 2.0f;
    const bool modalOpen = (activeModal_ != ModalKind::None);
    const bool dropOpen = (activeDropdown_ != DropdownKind::None);

    auto placeDoc = [&](HWND h, const RectF& frameDoc, bool active, float rightReserve = 10.0f) {
        if (!h) return;
        if (!active || modalOpen || frameDoc.empty()) {
            ShowWindow(h, SW_HIDE);
            return;
        }
        RectF fv{ frameDoc.left, frameDoc.top - scrollY_, frameDoc.right, frameDoc.bottom - scrollY_ };
        if (fv.top < viewTop || fv.bottom > viewBot || (dropOpen && rectsOverlap(fv, dropRect_))) {
            ShowWindow(h, SW_HIDE);
            return;
        }
        int topPx = static_cast<int>(std::round(fv.top * dpiScale_));
        int hPx = static_cast<int>(std::round(fv.height() * dpiScale_));
        int ey = topPx + (hPx - editHeightPx_) / 2;
        int ex = static_cast<int>(std::round((fv.left + 10.0f) * dpiScale_));
        int ew = static_cast<int>(std::round((fv.width() - 10.0f - rightReserve) * dpiScale_));
        MoveWindow(h, ex, ey, std::max(24, ew), editHeightPx_, TRUE);
        ShowWindow(h, SW_SHOW);
    };

    auto placeWin = [&](HWND h, const RectF& frameWin, bool active) {
        if (!h) return;
        if (!active || frameWin.empty()) {
            ShowWindow(h, SW_HIDE);
            return;
        }
        int topPx = static_cast<int>(std::round(frameWin.top * dpiScale_));
        int hPx = static_cast<int>(std::round(frameWin.height() * dpiScale_));
        int ey = topPx + (hPx - editHeightPx_) / 2;
        int ex = static_cast<int>(std::round((frameWin.left + 10.0f) * dpiScale_));
        int ew = static_cast<int>(std::round((frameWin.width() - 20.0f) * dpiScale_));
        MoveWindow(h, ex, ey, std::max(24, ew), editHeightPx_, TRUE);
        ShowWindow(h, SW_SHOW);
    };

    placeDoc(edHoldMs_,        rEdHoldMs_,        activeTab_ == Tab::General, 32.0f);
    placeDoc(edCloudEndpoint_, rEdCloudEndpoint_, activeTab_ == Tab::AiModels && topAiMode_ == 1);
    placeDoc(edCloudModel_,    rEdCloudModel_,    activeTab_ == Tab::AiModels && topAiMode_ == 1);
    placeDoc(edCloudApiKey_,   rEdCloudApiKey_,   activeTab_ == Tab::AiModels && topAiMode_ == 1);
    placeDoc(edMarketQuery_,   rEdMarketQuery_,   activeTab_ == Tab::Library);

    bool advOpen = (activeModal_ == ModalKind::Advanced);
    placeWin(edAdvEndpoint_,   rEdAdvEndpoint_,   advOpen && useExternalLocal_);
    placeWin(edAdvModel_,      rEdAdvModel_,      advOpen && useExternalLocal_);
    placeWin(edAdvApiKey_,     rEdAdvApiKey_,     advOpen && useExternalLocal_);
    placeWin(edAdvTransEp_,    rEdAdvTransEp_,    advOpen && useExternalLocal_);
    placeWin(edAdvTransModel_, rEdAdvTransModel_, advOpen && useExternalLocal_);
    placeWin(edAdvGpuLayers_,  rEdAdvGpuLayers_,  advOpen && !useExternalLocal_);
    placeWin(edAdvCtxSize_,    rEdAdvCtxSize_,    advOpen && !useExternalLocal_);
    placeWin(edAdvPort_,       rEdAdvPort_,       advOpen && !useExternalLocal_);
    placeWin(edAdvTransPort_,  rEdAdvTransPort_,  advOpen && !useExternalLocal_);
    placeWin(edAdvHfMirror_,   rEdAdvHfMirror_,   advOpen);
    placeWin(edAdvHfToken_,    rEdAdvHfToken_,    advOpen);

    bool manOpen = (activeModal_ == ModalKind::AddManual);
    placeWin(edManualName_,      rEdManualName_,      manOpen);
    placeWin(edManualModelPath_, rEdManualModelPath_, manOpen);
    placeWin(edManualMmprojPath_,rEdManualMmprojPath_,manOpen);
}

void SettingsWindow::renderToDC(HDC targetDc) {
    if (!hwnd_ || !targetDc) return;
    if (!rt_ && !initD2D()) return;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left;
    int hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0 || !ensureBackBuffer(wPx, hPx)) return;

    RECT bindRc{ 0, 0, wPx, hPx };
    if (FAILED(rt_->BindDC(backDc_, &bindRc))) return;
    rt_->SetDpi(96.0f * dpiScale_, 96.0f * dpiScale_);

    const auto pal = ui::getPalette(dark_);
    const float W = clientW_;
    const float H = clientH_;
    const float footerTop = H - kFooterH;
    const float contentX = sidebarW_;
    const float cardLeft = contentX + kBodyPadX;
    const float cardW = std::max(310.0f, (W - contentX) - kBodyPadX * 2.0f);
    const float ix = cardLeft + kCardPadX;
    const float innerW = cardW - kCardPadX * 2.0f;

    rt_->BeginDraw();
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    rt_->Clear(pal.canvasBg);

    ComPtr<ID2D1SolidColorBrush> brSidebar, brSurface, brBorder, brDiv, brInset, brInsetBorder;
    ComPtr<ID2D1SolidColorBrush> brInput, brInputBorder, brCtrl, brCtrlHov, brSegTrack, brSegActive, brSegActiveBd;
    ComPtr<ID2D1SolidColorBrush> brPrimary, brSec, brMuted, brDisabled;
    ComPtr<ID2D1SolidColorBrush> brAccent, brAccentHover, brAccentSoft, brAccentBd, brAccentTxt, brOnAccent;
    ComPtr<ID2D1SolidColorBrush> brSuccess, brSuccessSoft, brWarning, brWarningSoft, brDanger, brDangerSoft;
    ComPtr<ID2D1SolidColorBrush> brLemmaBg, brLemmaBd, brLemmaTxt;

    rt_->CreateSolidColorBrush(dark_ ? ui::rgba(12, 14, 20) : ui::rgba(236, 240, 248), &brSidebar);
    rt_->CreateSolidColorBrush(pal.surface, &brSurface);
    rt_->CreateSolidColorBrush(pal.surfaceBorder, &brBorder);
    rt_->CreateSolidColorBrush(pal.divider, &brDiv);
    rt_->CreateSolidColorBrush(pal.insetBg, &brInset);
    rt_->CreateSolidColorBrush(pal.insetBorder, &brInsetBorder);
    rt_->CreateSolidColorBrush(pal.inputBg, &brInput);
    rt_->CreateSolidColorBrush(pal.inputBorder, &brInputBorder);
    rt_->CreateSolidColorBrush(pal.controlBg, &brCtrl);
    rt_->CreateSolidColorBrush(pal.controlHover, &brCtrlHov);
    rt_->CreateSolidColorBrush(pal.segTrackBg, &brSegTrack);
    rt_->CreateSolidColorBrush(pal.segActiveBg, &brSegActive);
    rt_->CreateSolidColorBrush(pal.segActiveBorder, &brSegActiveBd);
    rt_->CreateSolidColorBrush(pal.textPrimary, &brPrimary);
    rt_->CreateSolidColorBrush(pal.textSecondary, &brSec);
    rt_->CreateSolidColorBrush(pal.textMuted, &brMuted);
    rt_->CreateSolidColorBrush(pal.textDisabled, &brDisabled);
    rt_->CreateSolidColorBrush(pal.accent, &brAccent);
    rt_->CreateSolidColorBrush(pal.accentHover, &brAccentHover);
    rt_->CreateSolidColorBrush(pal.accentSoft, &brAccentSoft);
    rt_->CreateSolidColorBrush(pal.accentBorder, &brAccentBd);
    rt_->CreateSolidColorBrush(pal.accentText, &brAccentTxt);
    rt_->CreateSolidColorBrush(pal.onAccent, &brOnAccent);
    rt_->CreateSolidColorBrush(pal.success, &brSuccess);
    rt_->CreateSolidColorBrush(pal.successSoft, &brSuccessSoft);
    rt_->CreateSolidColorBrush(pal.warning, &brWarning);
    rt_->CreateSolidColorBrush(pal.warningSoft, &brWarningSoft);
    rt_->CreateSolidColorBrush(pal.danger, &brDanger);
    rt_->CreateSolidColorBrush(pal.dangerSoft, &brDangerSoft);
    rt_->CreateSolidColorBrush(pal.lemmaBg, &brLemmaBg);
    rt_->CreateSolidColorBrush(pal.lemmaBorder, &brLemmaBd);
    rt_->CreateSolidColorBrush(pal.lemmaText, &brLemmaTxt);

    auto isTargetHovered = [&](int kind, int idx = -1, const std::string& arg = "") -> bool {
        if (hoveredTargetIdx_ < 0 || hoveredTargetIdx_ >= static_cast<int>(targets_.size())) return false;
        const auto& t = targets_[hoveredTargetIdx_];
        if (t.kind != kind) return false;
        if (idx >= 0 && t.index != idx) return false;
        if (!arg.empty() && t.strArg != arg) return false;
        return true;
    };

    auto drawText = [&](const std::wstring& s, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, ID2D1Brush* br) {
        if (!fmt || s.empty()) return;
        rt_->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt, r, br);
    };

    auto drawCentered = [&](const std::wstring& s, IDWriteTextFormat* fmt, const RectF& r, ID2D1Brush* br) {
        if (!fmt || s.empty()) return;
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        rt_->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt,
                       D2D1::RectF(r.left, r.top, r.right, r.bottom), br);
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    };

    auto drawVCentered = [&](const std::wstring& s, IDWriteTextFormat* fmt, const RectF& r, ID2D1Brush* br,
                             DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
        if (!fmt || s.empty()) return;
        fmt->SetTextAlignment(align);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        rt_->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt,
                       D2D1::RectF(r.left, r.top, r.right, r.bottom), br);
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    };

    auto drawCard = [&](const RectF& r, bool accentHighlight = false) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom),
                                                 ui::kRadiusCard, ui::kRadiusCard);
        rt_->FillRoundedRectangle(rr, brSurface.Get());
        rt_->DrawRoundedRectangle(rr, accentHighlight ? brAccentBd.Get() : brBorder.Get(), accentHighlight ? 1.25f : 1.0f);
    };

    auto drawPill = [&](float x, float y, const std::wstring& text, ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg) -> float {
        float w = 48.0f;
        if (dwrite_ && fmtBadge_) {
            ComPtr<IDWriteTextLayout> tl;
            dwrite_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fmtBadge_.Get(), 220.0f, 20.0f, &tl);
            if (tl) {
                DWRITE_TEXT_METRICS tm{};
                tl->GetMetrics(&tm);
                w = std::ceil(tm.width) + 14.0f;
            }
        }
        RectF pr{ x, y, x + w, y + 20.0f };
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(pr.left, pr.top, pr.right, pr.bottom), 5.0f, 5.0f);
        rt_->FillRoundedRectangle(rr, bg);
        if (bd) rt_->DrawRoundedRectangle(rr, bd, 0.75f);
        drawCentered(text, fmtBadge_.Get(), pr, fg);
        return w;
    };

    auto drawPrimaryBtn = [&](const RectF& r, const std::wstring& text, bool hovered, bool enabled = true) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom),
                                                 ui::kRadiusControl, ui::kRadiusControl);
        rt_->FillRoundedRectangle(rr, !enabled ? brCtrl.Get() : (hovered ? brAccentHover.Get() : brAccent.Get()));
        drawCentered(text, fmtBadge_.Get(), r, enabled ? brOnAccent.Get() : brDisabled.Get());
    };

    auto drawSecondaryBtn = [&](const RectF& r, const std::wstring& text, bool hovered, bool enabled = true,
                                bool dangerHover = false, bool accentTint = false) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom),
                                                 ui::kRadiusControl, ui::kRadiusControl);
        ID2D1Brush* bg = accentTint ? brAccentSoft.Get() : brCtrl.Get();
        ID2D1Brush* bd = accentTint ? brAccentBd.Get() : brBorder.Get();
        ID2D1Brush* fg = accentTint ? brAccentTxt.Get() : brPrimary.Get();
        if (!enabled) {
            bg = brInset.Get();
            bd = brDiv.Get();
            fg = brDisabled.Get();
        } else if (hovered) {
            if (dangerHover) {
                bg = brDangerSoft.Get();
                bd = brDanger.Get();
                fg = brDanger.Get();
            } else {
                bg = accentTint ? brAccent.Get() : brCtrlHov.Get();
                fg = accentTint ? brOnAccent.Get() : brPrimary.Get();
            }
        }
        rt_->FillRoundedRectangle(rr, bg);
        rt_->DrawRoundedRectangle(rr, bd, 1.0f);
        drawCentered(text, fmtBadge_.Get(), r, fg);
    };

    auto drawInputFrame = [&](const RectF& r, HWND editHwnd, const wchar_t* label, const wchar_t* suffix = nullptr) {
        if (label && *label) {
            drawText(label, fmtLabel_.Get(), D2D1::RectF(r.left + 1.0f, r.top - 16.0f, r.right, r.top - 1.0f), brSec.Get());
        }
        bool focused = (editHwnd && GetFocus() == editHwnd);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom),
                                                 ui::kRadiusControl, ui::kRadiusControl);
        rt_->FillRoundedRectangle(rr, brInput.Get());
        rt_->DrawRoundedRectangle(rr, focused ? brAccent.Get() : brInputBorder.Get(), focused ? 1.5f : 1.0f);
        if (suffix && *suffix) {
            drawVCentered(suffix, fmtSmallNoWrap_.Get(), { r.right - 34.0f, r.top, r.right - 10.0f, r.bottom },
                          brMuted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    };

    auto drawToggle = [&](const RectF& rowR, bool on, bool hovered, const wchar_t* title, const wchar_t* sub = nullptr) {
        float swW = 36.0f, swH = 20.0f;
        float swX = rowR.right - swW;
        float swY = rowR.top + (rowR.height() - swH) * 0.5f;

        if (sub && *sub) {
            drawText(title, fmtBody_.Get(), D2D1::RectF(rowR.left, rowR.top, swX - 14.0f, rowR.top + 18.0f), brPrimary.Get());
            drawText(sub, fmtSmallNoWrap_.Get(), D2D1::RectF(rowR.left, rowR.top + 18.0f, swX - 14.0f, rowR.bottom + 2.0f), brMuted.Get());
        } else {
            drawVCentered(title, fmtBody_.Get(), { rowR.left, rowR.top, swX - 14.0f, rowR.bottom }, brPrimary.Get());
        }

        D2D1_ROUNDED_RECT track = D2D1::RoundedRect(D2D1::RectF(swX, swY, swX + swW, swY + swH), swH * 0.5f, swH * 0.5f);
        if (on) {
            rt_->FillRoundedRectangle(track, hovered ? brAccentHover.Get() : brAccent.Get());
        } else {
            ComPtr<ID2D1SolidColorBrush> offTrack;
            rt_->CreateSolidColorBrush(dark_ ? ui::rgba(255, 255, 255, hovered ? 0.14f : 0.085f)
                                             : ui::rgba(15, 23, 42, hovered ? 0.22f : 0.14f), &offTrack);
            rt_->FillRoundedRectangle(track, offTrack.Get());
            rt_->DrawRoundedRectangle(track, brInputBorder.Get(), 0.75f);
        }

        float knobCx = on ? (swX + swW - 10.0f) : (swX + 10.0f);
        float knobCy = swY + swH * 0.5f;
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), 7.0f, 7.0f),
                         on ? brOnAccent.Get() : (dark_ ? brSec.Get() : brSurface.Get()));
    };

    auto drawPickerBox = [&](const RectF& r, const wchar_t* label, const std::wstring& value,
                             const std::wstring& sub, bool open, bool hovered) {
        if (label && *label) {
            drawText(label, fmtLabel_.Get(), D2D1::RectF(r.left + 1.0f, r.top - 17.0f, r.right, r.top - 2.0f), brSec.Get());
        }
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom),
                                                 ui::kRadiusControl, ui::kRadiusControl);
        rt_->FillRoundedRectangle(rr, (hovered && !open) ? brCtrl.Get() : brInput.Get());
        rt_->DrawRoundedRectangle(rr, open ? brAccent.Get() : brInputBorder.Get(), open ? 1.5f : 1.0f);

        if (!sub.empty()) {
            drawText(value, fmtBadge_.Get(), D2D1::RectF(r.left + 11.0f, r.top + 4.0f, r.right - 28.0f, r.top + 20.0f), brPrimary.Get());
            drawText(sub, fmtSmallNoWrap_.Get(), D2D1::RectF(r.left + 11.0f, r.top + 20.0f, r.right - 28.0f, r.bottom - 2.0f), brMuted.Get());
        } else {
            drawVCentered(value, fmtBody_.Get(), { r.left + 11.0f, r.top, r.right - 28.0f, r.bottom }, brPrimary.Get());
        }

        float cx = r.right - 15.0f;
        float cy = (r.top + r.bottom) * 0.5f;
        float dir = open ? -1.0f : 1.0f;
        rt_->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 2.0f * dir), D2D1::Point2F(cx, cy + 2.0f * dir), brMuted.Get(), 1.5f);
        rt_->DrawLine(D2D1::Point2F(cx, cy + 2.0f * dir), D2D1::Point2F(cx + 4.0f, cy - 2.0f * dir), brMuted.Get(), 1.5f);
    };

    auto drawSegmented = [&](int actionKind, int count, int activeIdx, const wchar_t* const* labels) {
        RectF firstR{}, lastR{};
        bool foundAny = false;
        for (const auto& t : targets_) {
            if (t.kind == actionKind && t.index == 0) { firstR = t.rect; foundAny = true; }
            if (t.kind == actionKind && t.index == count - 1) lastR = t.rect;
        }
        if (!foundAny) return;

        D2D1_ROUNDED_RECT track = D2D1::RoundedRect(
            D2D1::RectF(firstR.left - 3.0f, firstR.top - 3.0f, lastR.right + 3.0f, lastR.bottom + 3.0f),
            ui::kRadiusControl, ui::kRadiusControl);
        rt_->FillRoundedRectangle(track, brSegTrack.Get());
        rt_->DrawRoundedRectangle(track, brDiv.Get(), 1.0f);

        for (const auto& t : targets_) {
            if (t.kind != actionKind || t.index < 0 || t.index >= count) continue;
            bool sel = (t.index == activeIdx);
            bool hov = isTargetHovered(actionKind, t.index);
            D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(
                D2D1::RectF(t.rect.left, t.rect.top, t.rect.right, t.rect.bottom), 6.0f, 6.0f);
            if (sel) {
                rt_->FillRoundedRectangle(sr, brSegActive.Get());
                rt_->DrawRoundedRectangle(sr, brSegActiveBd.Get(), 0.9f);
            } else if (hov) {
                rt_->FillRoundedRectangle(sr, brCtrl.Get());
            }
            drawCentered(labels[t.index], fmtBadge_.Get(), t.rect, sel ? brPrimary.Get() : brMuted.Get());
        }
    };

    auto drawMeterDots = [&](float x, float y, int filled, int total, ID2D1Brush* activeBr) {
        for (int i = 0; i < total; ++i) {
            D2D1_ROUNDED_RECT b = D2D1::RoundedRect(
                D2D1::RectF(x + i * 7.5f, y, x + i * 7.5f + 5.0f, y + 5.0f), 2.5f, 2.5f);
            rt_->FillRoundedRectangle(b, (i < filled) ? activeBr : brDiv.Get());
        }
    };

    auto drawProgressBar = [&](const RectF& r, float frac) {
        frac = std::max(0.0f, std::min(1.0f, frac));
        float rad = r.height() * 0.5f;
        rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), rad, rad), brSegTrack.Get());
        float fw = std::max(r.height(), r.width() * frac);
        if (frac > 0.005f) {
            rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, r.top, std::min(r.right, r.left + fw), r.bottom), rad, rad), brAccent.Get());
        }
    };

    auto drawSidebarIcon = [&](int tabIdx, float cx, float cy, ID2D1Brush* br) {
        if (tabIdx == 0) {
            // AI & Models: 4-point sparkle diamond + orbit dot
            rt_->DrawLine(D2D1::Point2F(cx, cy - 6.0f), D2D1::Point2F(cx, cy + 6.0f), br, 1.5f);
            rt_->DrawLine(D2D1::Point2F(cx - 6.0f, cy), D2D1::Point2F(cx + 6.0f, cy), br, 1.5f);
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.0f, 3.0f), br, 1.25f);
        } else if (tabIdx == 1) {
            // Model Library: stacked drive/layers
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.0f, cy - 5.5f, cx + 6.0f, cy - 1.0f), 1.5f, 1.5f), br, 1.3f);
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.0f, cy + 1.0f, cx + 6.0f, cy + 5.5f), 1.5f, 1.5f), br, 1.3f);
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 3.0f, cy - 3.2f), 1.0f, 1.0f), br);
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 3.0f, cy + 3.2f), 1.0f, 1.0f), br);
        } else if (tabIdx == 2) {
            // General: horizontal sliders
            rt_->DrawLine(D2D1::Point2F(cx - 6.0f, cy - 3.5f), D2D1::Point2F(cx + 6.0f, cy - 3.5f), br, 1.3f);
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 2.0f, cy - 3.5f), 2.1f, 2.1f), br);
            rt_->DrawLine(D2D1::Point2F(cx - 6.0f, cy + 3.5f), D2D1::Point2F(cx + 6.0f, cy + 3.5f), br, 1.3f);
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 2.5f, cy + 3.5f), 2.1f, 2.1f), br);
        } else {
            // Dictionaries: clean book outline
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.5f, cy - 6.0f, cx + 5.5f, cy + 6.0f), 1.8f, 1.8f), br, 1.3f);
            rt_->DrawLine(D2D1::Point2F(cx - 2.2f, cy - 6.0f), D2D1::Point2F(cx - 2.2f, cy + 6.0f), br, 1.2f);
        }
    };

    // =========================================================================
    // 1) LEFT SIDEBAR
    // =========================================================================
    {
        rt_->FillRectangle(D2D1::RectF(0, 0, sidebarW_, H), brSidebar.Get());
        rt_->DrawLine(D2D1::Point2F(sidebarW_, 0), D2D1::Point2F(sidebarW_, H), brDiv.Get(), 1.0f);

        // Brand block
        RectF badgeR{ 16.0f, 16.0f, 44.0f, 44.0f };
        rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(badgeR.left, badgeR.top, badgeR.right, badgeR.bottom), 8.0f, 8.0f), brAccent.Get());
        drawCentered(L"H", fmtCardTitle_.Get(), badgeR, brOnAccent.Get());

        drawText(L"HoverDict", fmtCardTitle_.Get(), D2D1::RectF(54.0f, 14.0f, sidebarW_ - 10.0f, 34.0f), brPrimary.Get());
        drawText(L"Settings", fmtSmallNoWrap_.Get(), D2D1::RectF(54.0f, 32.0f, sidebarW_ - 10.0f, 48.0f), brMuted.Get());

        static const wchar_t* kNavLabels[4] = { L"AI & Models", L"Model Library", L"General", L"Dictionaries" };
        for (int i = 0; i < 4; ++i) {
            RectF nr{ 12.0f, 76.0f + i * 42.0f, sidebarW_ - 12.0f, 76.0f + i * 42.0f + 38.0f };
            bool sel = (static_cast<int>(activeTab_) == i);
            bool hov = (activeModal_ == ModalKind::None && isTargetHovered(ACT_NAV_TAB, i));

            if (sel || hov) {
                D2D1_ROUNDED_RECT nrr = D2D1::RoundedRect(D2D1::RectF(nr.left, nr.top, nr.right, nr.bottom), 8.0f, 8.0f);
                rt_->FillRoundedRectangle(nrr, sel ? brAccentSoft.Get() : brCtrl.Get());
                if (sel) {
                    rt_->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(nr.left, nr.top + 8.0f, nr.left + 3.2f, nr.bottom - 8.0f), 1.6f, 1.6f),
                        brAccent.Get());
                }
            }

            ID2D1Brush* fg = sel ? brAccentTxt.Get() : brSec.Get();
            drawSidebarIcon(i, nr.left + 18.0f, (nr.top + nr.bottom) * 0.5f, fg);
            drawVCentered(kNavLabels[i], sel ? fmtBadge_.Get() : fmtBody_.Get(),
                          { nr.left + 36.0f, nr.top, nr.right - (i == 1 ? 52.0f : 8.0f), nr.bottom },
                          sel ? brPrimary.Get() : brSec.Get());

            // Live storage badge on Model Library nav item
            if (i == 1 && totalStorageBytes_ > 0) {
                std::wstring szBadge = utf8ToWide(formatBytesHuman(totalStorageBytes_));
                drawVCentered(szBadge, fmtSmallNoWrap_.Get(),
                              { nr.right - 56.0f, nr.top, nr.right - 8.0f, nr.bottom },
                              brMuted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        }

        // Bottom sidebar clickable Local Storage card
        RectF stCard{ 12.0f, H - 66.0f, sidebarW_ - 12.0f, H - 14.0f };
        D2D1_ROUNDED_RECT scRR = D2D1::RoundedRect(D2D1::RectF(stCard.left, stCard.top, stCard.right, stCard.bottom), 9.0f, 9.0f);
        rt_->FillRoundedRectangle(scRR, brSurface.Get());
        rt_->DrawRoundedRectangle(scRR, brBorder.Get(), 1.0f);
        drawText(L"LOCAL STORAGE", fmtSection_.Get(), D2D1::RectF(stCard.left + 11.0f, stCard.top + 8.0f, stCard.right - 10.0f, stCard.top + 22.0f), brMuted.Get());
        std::wstring countLbl = utf8ToWide(formatBytesHuman(totalStorageBytes_)) + L"  \x00B7  " +
                                std::to_wstring(installedModels_.size()) +
                                (installedModels_.size() == 1 ? L" model" : L" models");
        drawText(countLbl, fmtBadge_.Get(), D2D1::RectF(stCard.left + 11.0f, stCard.top + 25.0f, stCard.right - 10.0f, stCard.bottom - 6.0f), brPrimary.Get());
    }

    // =========================================================================
    // 2) CONTENT HEADER BAR
    // =========================================================================
    {
        const wchar_t* tabTitle = L"AI & Models";
        const wchar_t* tabSub = L"Pick active models on demand or download Pareto-optimal local models";
        if (activeTab_ == Tab::Library) {
            tabTitle = L"Model Library & Storage";
            tabSub = L"Inspect disk space, delete models, add local GGUFs, or download from Hugging Face";
        } else if (activeTab_ == Tab::General) {
            tabTitle = L"General & Appearance";
            tabSub = L"Hover shortcut, hold timing, theme, target language & pronunciation";
        } else if (activeTab_ == Tab::Dictionaries) {
            tabTitle = L"Offline Dictionaries";
            tabSub = L"Instant <1ms local lookup (.hdict, StarDict .ifo, MDict .mdx)";
        }

        float rightLimit = W - kBodyPadX - (activeTab_ == Tab::Library ? 238.0f : 152.0f);
        drawText(tabTitle, fmtTitle_.Get(), D2D1::RectF(cardLeft, 10.0f, rightLimit, 33.0f), brPrimary.Get());
        drawText(tabSub, fmtSubtitle_.Get(), D2D1::RectF(cardLeft, 33.0f, rightLimit, 52.0f), brMuted.Get());

        for (const auto& t : targets_) {
            if (!t.sticky || t.rect.top >= kHeaderH) continue;
            bool hov = (activeModal_ == ModalKind::None && isTargetHovered(t.kind, t.index));
            if (t.kind == ACT_OPEN_ADVANCED && t.rect.left > sidebarW_) {
                drawSecondaryBtn(t.rect, L"Advanced Config...", hov);
            } else if (t.kind == ACT_OPEN_ADD_MANUAL) {
                drawPrimaryBtn(t.rect, L"+ Add Local...", hov);
            } else if (t.kind == ACT_OPEN_MODELS_FOLDER) {
                drawSecondaryBtn(t.rect, L"Open Folder", hov);
            } else if (t.kind == ACT_DICT_ADD) {
                drawPrimaryBtn(t.rect, L"+ Add Dictionary", hov);
            }
        }

        rt_->DrawLine(D2D1::Point2F(contentX, kHeaderH), D2D1::Point2F(W, kHeaderH), brDiv.Get(), 1.0f);
    }

    // =========================================================================
    // 3) SCROLLABLE CONTENT BODY
    // =========================================================================
    rt_->PushAxisAlignedClip(D2D1::RectF(contentX + 1.0f, kHeaderH + 1.0f, W, footerTop), D2D1_ANTIALIAS_MODE_ALIASED);
    rt_->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -scrollY_));

    if (activeTab_ == Tab::AiModels) {
        // ---- Active Pipeline Card ----
        drawCard(rPipelineCard_);
        drawText(L"ACTIVE AI PIPELINE", fmtSection_.Get(),
                 D2D1::RectF(ix, rPipelineCard_.top + kCardPadY + 6.0f, ix + 180.0f, rPipelineCard_.top + kCardPadY + 24.0f),
                 brAccentTxt.Get());
        static const wchar_t* kTopModes[3] = { L"Local Models", L"Cloud API", L"Offline Only" };
        drawSegmented(ACT_TOP_MODE, 3, topAiMode_, kTopModes);

        if (topAiMode_ == 0) {
            const InstalledModel* vm = findInstalledById(selectedVisionId_);
            const InstalledModel* tm = findInstalledById(selectedTranslateId_);

            std::wstring vTitle = useExternalLocal_
                ? utf8ToWide(workingCfg_.ai.model.empty() ? "External Server" : workingCfg_.ai.model)
                : (vm ? utf8ToWide(vm->displayName) : L"None selected");
            std::wstring vSub = useExternalLocal_
                ? L"Configured via Advanced Config (External)"
                : (vm ? utf8ToWide(formatBytesHuman(vm->totalBytes) + " · Local VLM")
                      : L"Download a Vision model below");

            std::wstring tTitle = useExternalLocal_
                ? utf8ToWide(workingCfg_.ai.translateModel.empty() ? "Same as Primary" : workingCfg_.ai.translateModel)
                : (tm ? utf8ToWide(tm->displayName) : L"Same as Vision Model (All-in-One)");
            std::wstring tSub = useExternalLocal_
                ? L"External translator endpoint"
                : (tm ? utf8ToWide(formatBytesHuman(tm->totalBytes) + (tm->isDedicatedMt ? " · Dedicated MT (Split)" : " · Split Translator"))
                      : L"Pick a Dedicated Translator below for higher fluency");

            drawPickerBox(rVisionPicker_, L"Word & Sentence Detection (Vision)", vTitle, vSub,
                          activeDropdown_ == DropdownKind::VisionModel,
                          isTargetHovered(ACT_OPEN_VISION_DROP));
            drawPickerBox(rTranslatePicker_, L"Translation Model", tTitle, tSub,
                          activeDropdown_ == DropdownKind::TranslateModel,
                          isTargetHovered(ACT_OPEN_TRANS_DROP));

            // Pipeline status line
            float sy = rPipelineCard_.bottom - kCardPadY - 18.0f;
            bool ready = (vm != nullptr) || useExternalLocal_;
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ix + 5.0f, sy + 9.0f), 3.5f, 3.5f),
                             ready ? brSuccess.Get() : brWarning.Get());
            drawVCentered(utf8ToWide(activePipelineSummaryUtf8()), fmtSmallNoWrap_.Get(),
                          { ix + 15.0f, sy, ix + innerW, sy + 18.0f }, brSec.Get());
        } else if (topAiMode_ == 1) {
            const auto& cp = cloudPresets();
            for (const auto& t : targets_) {
                if (t.kind == ACT_CLOUD_PRESET && t.index >= 0 && t.index < static_cast<int>(cp.size())) {
                    drawSecondaryBtn(t.rect, cp[t.index].label, isTargetHovered(ACT_CLOUD_PRESET, t.index));
                }
            }
            drawInputFrame(rEdCloudEndpoint_, edCloudEndpoint_, L"Cloud API Endpoint URL");
            drawInputFrame(rEdCloudModel_, edCloudModel_, L"Model Name");
            drawInputFrame(rEdCloudApiKey_, edCloudApiKey_, L"API Key");

            for (const auto& t : targets_) {
                if (t.kind == ACT_CLOUD_TEST) {
                    drawSecondaryBtn(t.rect, L"Test Connection", isTargetHovered(ACT_CLOUD_TEST));
                    if (!cloudStatusText_.empty()) {
                        ID2D1Brush* sb = (cloudStatusKind_ == 2) ? brSuccess.Get()
                                       : ((cloudStatusKind_ == 3) ? brWarning.Get() : brAccentTxt.Get());
                        drawVCentered(cloudStatusText_, fmtSmallNoWrap_.Get(),
                                      { t.rect.right + 12.0f, t.rect.top, ix + innerW, t.rect.bottom }, sb);
                    }
                }
            }
        } else {
            drawText(L"AI context & translation are paused. HoverDict uses your offline dictionaries only with zero GPU memory.",
                     fmtSmall_.Get(),
                     D2D1::RectF(ix, rPipelineCard_.top + 56.0f, ix + innerW, rPipelineCard_.bottom - 10.0f),
                     brMuted.Get());
        }

        // ---- Official Recommended Models Header & Filter ----
        {
            float secY = rPipelineCard_.bottom + 18.0f;
            drawText(L"OFFICIAL RECOMMENDED MODELS", fmtSection_.Get(),
                     D2D1::RectF(cardLeft + 2.0f, secY, cardLeft + 260.0f, secY + 16.0f), brAccentTxt.Get());
            drawText(L"Pareto-optimal local models balanced for quality, VRAM & storage",
                     fmtSmallNoWrap_.Get(),
                     D2D1::RectF(cardLeft + 2.0f, secY + 15.0f, cardLeft + cardW - 304.0f, secY + 32.0f), brMuted.Get());

            static const wchar_t* kFilters[3] = { L"All Models", L"Vision (VLM)", L"Translators" };
            drawSegmented(ACT_CATALOG_FILTER, 3, catalogFilter_, kFilters);
        }

        // ---- Official Model Cards Grid ----
        const auto& catalog = getOfficialModelCatalog();
        for (const auto& cl : catalogCards_) {
            const auto& spec = catalog[cl.catalogIdx];
            bool isActive = cl.isActiveVision || cl.isActiveTranslate;
            drawCard(cl.cardRect, isActive || spec.isFeatured);

            float x = cl.cardRect.left + 14.0f;
            float rEdge = cl.cardRect.right - 14.0f;
            float y0 = cl.cardRect.top + 12.0f;

            // Row 1: Model Name + Tier Pill + Role Pill
            drawText(utf8ToWide(spec.displayName), fmtCardTitle_.Get(),
                     D2D1::RectF(x, y0, rEdge - 148.0f, y0 + 22.0f), brPrimary.Get());

            float px = rEdge;
            std::wstring roleLbl = (spec.role == ModelRole::TranslatorOnly) ? L"Translator" : L"VLM";
            float roleW = (spec.role == ModelRole::TranslatorOnly) ? 70.0f : 42.0f;
            px -= roleW;
            drawPill(px, y0 + 1.0f, roleLbl,
                     spec.role == ModelRole::TranslatorOnly ? brLemmaBg.Get() : brCtrl.Get(),
                     spec.role == ModelRole::TranslatorOnly ? brLemmaBd.Get() : brBorder.Get(),
                     spec.role == ModelRole::TranslatorOnly ? brLemmaTxt.Get() : brSec.Get());

            if (!spec.tierBadge.empty()) {
                std::wstring tb = utf8ToWide(spec.tierBadge);
                ComPtr<IDWriteTextLayout> tl;
                float bw = 80.0f;
                if (dwrite_ && fmtBadge_ && SUCCEEDED(dwrite_->CreateTextLayout(tb.c_str(), static_cast<UINT32>(tb.size()), fmtBadge_.Get(), 200.0f, 20.0f, &tl))) {
                    DWRITE_TEXT_METRICS tm{};
                    tl->GetMetrics(&tm);
                    bw = std::ceil(tm.width) + 14.0f;
                }
                px -= (bw + 6.0f);
                bool greenBadge = (spec.role == ModelRole::TranslatorOnly && spec.isFeatured);
                drawPill(px, y0 + 1.0f, tb,
                         greenBadge ? brSuccessSoft.Get() : (spec.isFeatured ? brAccentSoft.Get() : brInset.Get()),
                         greenBadge ? brSuccess.Get() : (spec.isFeatured ? brAccentBd.Get() : brDiv.Get()),
                         greenBadge ? brSuccess.Get() : (spec.isFeatured ? brAccentTxt.Get() : brMuted.Get()));
            }

            // Row 2: Storage · VRAM · Quality meter · Speed meter
            float y1 = y0 + 27.0f;
            std::wstring specsLine = utf8ToWide(formatBytesHuman(spec.approxStorageBytes)) + L" disk  \x00B7  " +
                                     formatVramEst(spec.estVramGb);
            drawText(specsLine, fmtSmallNoWrap_.Get(), D2D1::RectF(x, y1, rEdge - 140.0f, y1 + 16.0f), brSec.Get());

            // Compact Quality & Speed dot meters on right
            float qx = rEdge - 134.0f;
            drawText(L"Qual", fmtSmallNoWrap_.Get(), D2D1::RectF(qx, y1, qx + 28.0f, y1 + 16.0f), brMuted.Get());
            drawMeterDots(qx + 29.0f, y1 + 5.0f, spec.qualityStars, 5, brAccent.Get());
            drawText(L"Spd", fmtSmallNoWrap_.Get(), D2D1::RectF(qx + 71.0f, y1, qx + 95.0f, y1 + 16.0f), brMuted.Get());
            drawMeterDots(qx + 96.0f, y1 + 5.0f, spec.speedStars, 5, brSuccess.Get());

            // Row 3: Concise Pareto summary (2 lines max)
            float y2 = y1 + 21.0f;
            drawText(utf8ToWide(spec.summary), fmtSmall_.Get(),
                     D2D1::RectF(x, y2, rEdge, cl.cardRect.bottom - 44.0f), brMuted.Get());

            // Row 4: Action footer inside card
            float fy = cl.cardRect.bottom - 40.0f;
            if (cl.isDownloading) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.0f;
                int pctInt = static_cast<int>(std::round(pct * 100.0f));
                std::wstring dlInfo = std::to_wstring(pctInt) + L"%  \x00B7  " +
                                      utf8ToWide(formatBytesHuman(dlSnap_.downloadedBytes));
                std::wstring spd = formatSpeed(dlSnap_.bytesPerSec);
                if (!spd.empty()) dlInfo += L"  \x00B7  " + spd;
                drawText(dlInfo, fmtSmallNoWrap_.Get(),
                         D2D1::RectF(x, fy - 2.0f, cl.actionBtnRect.left - 10.0f, fy + 14.0f), brAccentTxt.Get());
                drawProgressBar(cl.progressBarRect, pct);
                drawSecondaryBtn(cl.actionBtnRect, L"Cancel",
                                 isTargetHovered(ACT_CATALOG_CANCEL_DL, cl.catalogIdx, spec.id), true, true);
            } else if (cl.isInstalled) {
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 4.5f, fy + 14.0f), 3.5f, 3.5f), brSuccess.Get());
                std::wstring instLbl = L"Installed (" + utf8ToWide(formatBytesHuman(cl.installedBytes)) + L")";
                drawVCentered(instLbl, fmtSmallNoWrap_.Get(),
                              { x + 13.0f, fy, cl.actionBtnRect.left - 8.0f, fy + 28.0f }, brSuccess.Get());

                bool hov = isTargetHovered(ACT_CATALOG_USE, cl.catalogIdx, spec.id);
                if (cl.isActiveVision && selectedTranslateId_.empty()) {
                    drawSecondaryBtn(cl.actionBtnRect, L"Active \x2713", hov, true, false, true);
                } else if (cl.isActiveVision) {
                    drawSecondaryBtn(cl.actionBtnRect, L"Active Vision \x2713", hov, true, false, true);
                } else if (cl.isActiveTranslate) {
                    drawSecondaryBtn(cl.actionBtnRect, L"Active MT \x2713", hov, true, false, true);
                } else {
                    std::wstring btnTxt = (spec.role == ModelRole::TranslatorOnly) ? L"Use Translator" : L"Use Model";
                    drawSecondaryBtn(cl.actionBtnRect, btnTxt, hov, true, false, true);
                }
            } else {
                drawVCentered(utf8ToWide(spec.hardwareHint), fmtSmallNoWrap_.Get(),
                              { x, fy, cl.actionBtnRect.left - 8.0f, fy + 28.0f }, brMuted.Get());
                bool busy = dlSnap_.active;
                bool hov = !busy && isTargetHovered(ACT_CATALOG_DOWNLOAD, cl.catalogIdx, spec.id);
                std::wstring dlBtn = busy
                    ? L"Busy..."
                    : (L"Download \x00B7 " + utf8ToWide(formatBytesHuman(spec.approxStorageBytes)));
                drawPrimaryBtn(cl.actionBtnRect, dlBtn, hov, !busy);
            }
        }
    } else if (activeTab_ == Tab::Library) {
        // ---- CARD 1: STORAGE OVERVIEW ----
        drawCard(rStorageCard_);
        drawText(L"MODEL STORAGE USAGE", fmtSection_.Get(),
                 D2D1::RectF(ix, rStorageCard_.top + kCardPadY, ix + 240.0f, rStorageCard_.top + kCardPadY + 16.0f),
                 brAccentTxt.Get());

        float sy = rStorageCard_.top + kCardPadY + 18.0f;
        drawText(utf8ToWide(formatBytesHuman(totalStorageBytes_)), fmtBigMetric_.Get(),
                 D2D1::RectF(ix, sy, ix + 160.0f, sy + 30.0f), brPrimary.Get());
        std::wstring stMeta = L"across " + std::to_wstring(installedModels_.size()) +
                              (installedModels_.size() == 1 ? L" installed model" : L" installed models") +
                              L"  \x00B7  " + utf8ToWide(modelMgr_->modelsDirUtf8());
        drawVCentered(stMeta, fmtSmallNoWrap_.Get(),
                      { ix + 106.0f, sy + 6.0f, ix + innerW, sy + 28.0f }, brMuted.Get());

        // Segmented multi-color storage bar
        RectF barR{ ix, sy + 36.0f, ix + innerW, sy + 48.0f };
        rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barR.left, barR.top, barR.right, barR.bottom), 6.0f, 6.0f), brSegTrack.Get());
        if (totalStorageBytes_ > 0 && !installedModels_.empty()) {
            D2D1_COLOR_F segCols[5] = { pal.accent, pal.success, pal.warning, pal.lemmaText, pal.danger };
            float curX = barR.left;
            for (size_t i = 0; i < installedModels_.size(); ++i) {
                float frac = static_cast<float>(static_cast<double>(installedModels_[i].totalBytes) /
                                                static_cast<double>(totalStorageBytes_));
                float sw = std::max(6.0f, barR.width() * frac);
                float endX = (i + 1 == installedModels_.size()) ? barR.right : std::min(barR.right, curX + sw - 2.0f);
                if (endX > curX) {
                    ComPtr<ID2D1SolidColorBrush> sb;
                    rt_->CreateSolidColorBrush(segCols[i % 5], &sb);
                    rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(curX, barR.top, endX, barR.bottom), 4.0f, 4.0f), sb.Get());
                }
                curX += sw;
            }
        }

        // ---- CARD 2: INSTALLED MODELS ----
        drawCard(rInstalledCard_);
        drawText(L"INSTALLED MODELS", fmtSection_.Get(),
                 D2D1::RectF(ix, rInstalledCard_.top + kCardPadY, ix + 240.0f, rInstalledCard_.top + kCardPadY + 16.0f),
                 brAccentTxt.Get());

        if (installedModels_.empty()) {
            drawCentered(L"No local GGUF models installed yet. Download from Official Recommendations or Hugging Face below.",
                         fmtSmall_.Get(),
                         { ix, rInstalledCard_.top + 38.0f, ix + innerW, rInstalledCard_.bottom - 10.0f }, brMuted.Get());
        } else {
            for (const auto& rl : installedRows_) {
                const auto& m = installedModels_[rl.installedIdx];
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(rl.rowRect.left, rl.rowRect.top, rl.rowRect.right, rl.rowRect.bottom),
                                                         ui::kRadiusInset, ui::kRadiusInset);
                bool active = rl.isActiveVision || rl.isActiveTranslate;
                rt_->FillRoundedRectangle(rr, active ? brAccentSoft.Get() : brInset.Get());
                rt_->DrawRoundedRectangle(rr, active ? brAccentBd.Get() : brInsetBorder.Get(), 1.0f);

                float lx = rl.rowRect.left + 12.0f;
                float ly = rl.rowRect.top + 8.0f;
                float textRight = rl.useBtnRect.left - 84.0f;

                // Row 1: Name + role/source/active badges
                drawText(utf8ToWide(m.displayName), fmtCardTitle_.Get(),
                         D2D1::RectF(lx, ly, std::max(lx + 110.0f, textRight - 140.0f), ly + 21.0f), brPrimary.Get());

                float bx = lx;
                if (dwrite_ && fmtCardTitle_) {
                    std::wstring nm = utf8ToWide(m.displayName);
                    ComPtr<IDWriteTextLayout> tl;
                    dwrite_->CreateTextLayout(nm.c_str(), static_cast<UINT32>(nm.size()), fmtCardTitle_.Get(), 260.0f, 22.0f, &tl);
                    if (tl) { DWRITE_TEXT_METRICS tm{}; tl->GetMetrics(&tm); bx = lx + std::min(220.0f, std::ceil(tm.width)) + 10.0f; }
                }
                if (bx + 54.0f < textRight) {
                    bx += drawPill(bx, ly + 1.0f, m.hasVision() ? L"VLM" : L"Translator",
                                   m.hasVision() ? brCtrl.Get() : brLemmaBg.Get(),
                                   m.hasVision() ? brBorder.Get() : brLemmaBd.Get(),
                                   m.hasVision() ? brSec.Get() : brLemmaTxt.Get()) + 6.0f;
                }
                if (rl.isActiveVision && bx + 90.0f < textRight) {
                    bx += drawPill(bx, ly + 1.0f, selectedTranslateId_.empty() ? L"Active" : L"Active Vision",
                                   brSuccessSoft.Get(), brSuccess.Get(), brSuccess.Get()) + 6.0f;
                }
                if (rl.isActiveTranslate && bx + 96.0f < textRight) {
                    bx += drawPill(bx, ly + 1.0f, L"Active Translator",
                                   brSuccessSoft.Get(), brSuccess.Get(), brSuccess.Get()) + 6.0f;
                }

                // Row 2: Path & file breakdown
                std::string detail = m.modelPath;
                if (m.mmprojBytes > 0) {
                    detail += "  (" + formatBytesHuman(m.modelBytes) + " + " + formatBytesHuman(m.mmprojBytes) + " vision)";
                }
                drawText(utf8ToWide(detail), fmtSmallNoWrap_.Get(),
                         D2D1::RectF(lx, ly + 26.0f, textRight, rl.rowRect.bottom - 6.0f), brMuted.Get());

                // Exact Disk Size right before buttons
                drawVCentered(utf8ToWide(formatBytesHuman(m.totalBytes)), fmtBadge_.Get(),
                              { textRight + 4.0f, rl.rowRect.top, rl.useBtnRect.left - 10.0f, rl.rowRect.bottom },
                              brPrimary.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);

                drawSecondaryBtn(rl.useBtnRect, active ? L"Active" : L"Use",
                                 isTargetHovered(ACT_INSTALLED_USE, rl.installedIdx, m.id), true, false, !active);
                drawSecondaryBtn(rl.deleteBtnRect, L"Delete",
                                 isTargetHovered(ACT_INSTALLED_DELETE, rl.installedIdx, m.id), true, true, false);
            }
        }

        // ---- CARD 3: HUGGING FACE MARKET DOWNLOAD ----
        drawCard(rMarketCard_);
        drawText(L"DOWNLOAD FROM HUGGING FACE MARKET", fmtSection_.Get(),
                 D2D1::RectF(ix, rMarketCard_.top + kCardPadY, ix + 340.0f, rMarketCard_.top + kCardPadY + 16.0f),
                 brAccentTxt.Get());
        drawText(L"Type any repo ID (owner/repo or owner/repo:Q4_K_M), paste a Hugging Face URL, or search by keyword",
                 fmtSmallNoWrap_.Get(),
                 D2D1::RectF(ix, rMarketCard_.top + kCardPadY + 16.0f, ix + innerW, rMarketCard_.top + kCardPadY + 34.0f),
                 brMuted.Get());

        drawInputFrame(rEdMarketQuery_, edMarketQuery_, nullptr);
        for (const auto& t : targets_) {
            if (t.kind == ACT_MARKET_LOOKUP) {
                drawPrimaryBtn(t.rect, marketBusy_ ? L"Looking up..." : L"Lookup",
                               !marketBusy_ && isTargetHovered(ACT_MARKET_LOOKUP), !marketBusy_);
            }
        }

        if (!marketStatus_.empty()) {
            ID2D1Brush* sb = (marketStatusKind_ == 2) ? brSuccess.Get()
                           : ((marketStatusKind_ == 3) ? brWarning.Get() : brAccentTxt.Get());
            drawText(marketStatus_, fmtSmallNoWrap_.Get(),
                     D2D1::RectF(ix, rEdMarketQuery_.bottom + 8.0f, ix + innerW, rEdMarketQuery_.bottom + 26.0f), sb);
        }

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            float ry = rEdMarketQuery_.bottom + (marketStatus_.empty() ? 10.0f : 32.0f);
            std::wstring rHead = utf8ToWide(marketInspect_.repoId) + L"  \x00B7  " + formatDownloadsCompact(marketInspect_.downloads);
            drawText(rHead, fmtBadge_.Get(), D2D1::RectF(ix, ry, ix + innerW, ry + 20.0f), brPrimary.Get());

            if (!rMarketVisionToggle_.empty()) {
                const auto& mm = marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)];
                std::wstring vLbl = L"Include Vision projector (" + utf8ToWide(mm.filename) + L" \x00B7 " +
                                    utf8ToWide(formatBytesHuman(mm.sizeBytes)) + L")";
                drawToggle(rMarketVisionToggle_, marketIncludeVision_, isTargetHovered(ACT_MARKET_TOGGLE_VISION), vLbl.c_str());
            }
            if (!rMarketMtToggle_.empty()) {
                drawToggle(rMarketMtToggle_, marketDedicatedMt_, isTargetHovered(ACT_MARKET_TOGGLE_MT),
                           L"Use Dedicated Translator prompt mode (recommended for Hy-MT / TranslateGemma)");
            }

            for (const auto& qr : marketQuantRows_) {
                const auto& opt = marketInspect_.modelFiles[qr.index];
                bool sel = (qr.index == selectedQuantIdx_);
                bool hov = isTargetHovered(ACT_MARKET_SELECT_QUANT, qr.index);
                D2D1_ROUNDED_RECT qrr = D2D1::RoundedRect(D2D1::RectF(qr.rowRect.left, qr.rowRect.top, qr.rowRect.right, qr.rowRect.bottom), 7.0f, 7.0f);
                rt_->FillRoundedRectangle(qrr, sel ? brAccentSoft.Get() : (hov ? brCtrl.Get() : brInset.Get()));
                rt_->DrawRoundedRectangle(qrr, sel ? brAccentBd.Get() : brInsetBorder.Get(), 1.0f);

                drawVCentered(utf8ToWide(opt.quantLabel), fmtBadge_.Get(),
                              { qr.rowRect.left + 12.0f, qr.rowRect.top, qr.rowRect.left + 130.0f, qr.rowRect.bottom },
                              sel ? brAccentTxt.Get() : brPrimary.Get());
                drawVCentered(utf8ToWide(opt.filename), fmtSmallNoWrap_.Get(),
                              { qr.rowRect.left + 132.0f, qr.rowRect.top, qr.rowRect.right - 92.0f, qr.rowRect.bottom },
                              brMuted.Get());
                drawVCentered(utf8ToWide(formatBytesHuman(opt.sizeBytes)), fmtBadge_.Get(),
                              { qr.rowRect.right - 90.0f, qr.rowRect.top, qr.rowRect.right - 12.0f, qr.rowRect.bottom },
                              brSec.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }

            if (dlSnap_.active) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.0f;
                std::wstring dlTxt = utf8ToWide(dlSnap_.stageText) + L" (" + std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%)";
                drawText(dlTxt, fmtSmallNoWrap_.Get(),
                         D2D1::RectF(ix, rMarketDownloadBtn_.top, ix + innerW - 96.0f, rMarketDownloadBtn_.top + 16.0f), brAccentTxt.Get());
                drawProgressBar({ ix, rMarketDownloadBtn_.top + 20.0f, ix + innerW - 96.0f, rMarketDownloadBtn_.top + 28.0f }, pct);
                drawSecondaryBtn({ ix + innerW - 84.0f, rMarketDownloadBtn_.top, ix + innerW, rMarketDownloadBtn_.bottom },
                                 L"Cancel", isTargetHovered(ACT_CATALOG_CANCEL_DL), true, true);
            } else if (!rMarketDownloadBtn_.empty()) {
                int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
                uint64_t tot = marketInspect_.modelFiles[qi].sizeBytes;
                if (marketIncludeVision_ && !marketInspect_.mmprojFiles.empty()) {
                    tot += marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)].sizeBytes;
                }
                std::wstring btnTxt = L"Download Selected (" + utf8ToWide(formatBytesHuman(tot)) + L")";
                drawPrimaryBtn(rMarketDownloadBtn_, btnTxt, isTargetHovered(ACT_MARKET_DOWNLOAD));
            }
        } else if (!marketSearchHits_.empty()) {
            for (const auto& hr : marketHitRows_) {
                const auto& h = marketSearchHits_[hr.index];
                bool hov = isTargetHovered(ACT_MARKET_INSPECT_HIT, hr.index, h.repoId);
                D2D1_ROUNDED_RECT hrr = D2D1::RoundedRect(D2D1::RectF(hr.rowRect.left, hr.rowRect.top, hr.rowRect.right, hr.rowRect.bottom), 7.0f, 7.0f);
                rt_->FillRoundedRectangle(hrr, hov ? brCtrl.Get() : brInset.Get());
                rt_->DrawRoundedRectangle(hrr, brInsetBorder.Get(), 1.0f);

                drawVCentered(utf8ToWide(h.repoId), fmtBody_.Get(),
                              { hr.rowRect.left + 12.0f, hr.rowRect.top, hr.btnRect.left - 88.0f, hr.rowRect.bottom }, brPrimary.Get());
                drawVCentered(formatDownloadsCompact(h.downloads), fmtSmallNoWrap_.Get(),
                              { hr.btnRect.left - 84.0f, hr.rowRect.top, hr.btnRect.left - 10.0f, hr.rowRect.bottom },
                              brMuted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
                drawSecondaryBtn(hr.btnRect, L"Select", hov, true, false, true);
            }
        }
    } else if (activeTab_ == Tab::General) {
        // Card 1: Hover Trigger
        drawCard(rGeneralCard1_);
        drawText(L"HOVER TRIGGER", fmtSection_.Get(),
                 D2D1::RectF(ix, rGeneralCard1_.top + kCardPadY, ix + 240.0f, rGeneralCard1_.top + kCardPadY + 16.0f),
                 brAccentTxt.Get());
        const auto& presets = shortcutPresets();
        std::wstring curShort = (shortcutIdx_ >= 0 && shortcutIdx_ < static_cast<int>(presets.size()))
            ? presets[shortcutIdx_].label : L"Ctrl + Shift + Alt";
        drawPickerBox(rShortcutBtn_, L"Hold Shortcut", curShort, L"",
                      activeDropdown_ == DropdownKind::Shortcut, isTargetHovered(ACT_SHORTCUT_DROP));
        drawInputFrame(rEdHoldMs_, edHoldMs_, L"Hold Delay", L"ms");
        for (const auto& t : targets_) {
            if (t.kind == ACT_TOGGLE_PREFETCH) {
                drawToggle(t.rect, prefetchOn_, isTargetHovered(ACT_TOGGLE_PREFETCH),
                           L"Pre-lookup on key press",
                           L"Capture silently while holding multi-key combo for 0ms popup latency");
            }
        }

        // Card 2: Appearance & Language
        drawCard(rGeneralCard2_);
        drawText(L"APPEARANCE & LANGUAGE", fmtSection_.Get(),
                 D2D1::RectF(ix, rGeneralCard2_.top + kCardPadY, ix + 240.0f, rGeneralCard2_.top + kCardPadY + 16.0f),
                 brAccentTxt.Get());

        float row1Y = rGeneralCard2_.top + kCardPadY + 26.0f;
        drawVCentered(L"Appearance Theme", fmtBody_.Get(), { ix, row1Y, ix + innerW - 244.0f, row1Y + 29.0f }, brPrimary.Get());
        static const wchar_t* kThemes[3] = { L"Auto", L"Dark", L"Light" };
        drawSegmented(ACT_THEME_SEG, 3, themeIdx_, kThemes);

        drawVCentered(L"Target Translation Language", fmtBody_.Get(),
                      { ix, rTargetLangBtn_.top, rTargetLangBtn_.left - 12.0f, rTargetLangBtn_.bottom }, brPrimary.Get());
        const auto& langs = targetLangPresets();
        std::wstring curLang = (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size()))
            ? langs[targetLangIdx_].label : L"Simplified Chinese";
        drawPickerBox(rTargetLangBtn_, nullptr, curLang, L"",
                      activeDropdown_ == DropdownKind::TargetLang, isTargetHovered(ACT_TARGET_LANG_DROP));

        for (const auto& t : targets_) {
            if (t.kind == ACT_TOGGLE_AUTODISMISS) {
                drawToggle(t.rect, autoDismiss_, isTargetHovered(ACT_TOGGLE_AUTODISMISS),
                           L"Auto-hide popup when cursor leaves");
            }
        }

        // Card 3: TTS
        drawCard(rGeneralCard3_);
        drawText(L"PRONUNCIATION (TTS)", fmtSection_.Get(),
                 D2D1::RectF(ix, rGeneralCard3_.top + kCardPadY, ix + 240.0f, rGeneralCard3_.top + kCardPadY + 16.0f),
                 brAccentTxt.Get());
        for (const auto& t : targets_) {
            if (t.kind == ACT_TOGGLE_AUTOREAD) {
                drawToggle(t.rect, autoRead_, isTargetHovered(ACT_TOGGLE_AUTOREAD),
                           L"Auto-read word pronunciation on hover");
            }
        }
        float ttsRowY = rGeneralCard3_.top + kCardPadY + 60.0f;
        drawVCentered(L"Voice Accent", fmtBody_.Get(), { ix, ttsRowY, ix + innerW - 210.0f, ttsRowY + 29.0f }, brPrimary.Get());
        static const wchar_t* kAccents[2] = { L"US English", L"UK English" };
        drawSegmented(ACT_TTS_ACCENT_SEG, 2, ttsAccentIdx_, kAccents);
    } else if (activeTab_ == Tab::Dictionaries) {
        drawCard(rDictCard_);
        drawText(L"PRIORITY ORDER (TOP TO BOTTOM)", fmtSection_.Get(),
                 D2D1::RectF(ix, rDictCard_.top + kCardPadY, ix + innerW, rDictCard_.top + kCardPadY + 16.0f),
                 brAccentTxt.Get());

        D2D1_ROUNDED_RECT listRR = D2D1::RoundedRect(
            D2D1::RectF(rDictBox_.left, rDictBox_.top, rDictBox_.right, rDictBox_.bottom), ui::kRadiusInset, ui::kRadiusInset);
        rt_->FillRoundedRectangle(listRR, brInset.Get());
        rt_->DrawRoundedRectangle(listRR, brInsetBorder.Get(), 1.0f);

        if (dictList_.empty()) {
            drawCentered(L"No dictionaries configured", fmtSmall_.Get(), rDictBox_, brMuted.Get());
        } else {
            for (const auto& t : targets_) {
                if (t.kind != ACT_DICT_SELECT || t.index < 0 || t.index >= static_cast<int>(dictList_.size())) continue;
                bool sel = (t.index == selectedDictIdx_);
                bool hov = isTargetHovered(ACT_DICT_SELECT, t.index);
                if (sel || hov) {
                    D2D1_ROUNDED_RECT rrr = D2D1::RoundedRect(D2D1::RectF(t.rect.left, t.rect.top, t.rect.right, t.rect.bottom), 6.0f, 6.0f);
                    rt_->FillRoundedRectangle(rrr, sel ? brAccentSoft.Get() : brCtrl.Get());
                    if (sel) rt_->DrawRoundedRectangle(rrr, brAccentBd.Get(), 0.75f);
                }
                float midY = (t.rect.top + t.rect.bottom) * 0.5f;
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(t.rect.left + 12.0f, midY), 3.0f, 3.0f),
                                 sel ? brAccent.Get() : brMuted.Get());
                drawVCentered(utf8ToWide(dictList_[t.index]), fmtBody_.Get(),
                              { t.rect.left + 24.0f, t.rect.top, t.rect.right - 78.0f, t.rect.bottom },
                              sel ? brAccentTxt.Get() : brPrimary.Get());
                uint64_t dsz = fileSize64(dictList_[t.index]);
                if (dsz > 0) {
                    drawVCentered(utf8ToWide(formatBytesHuman(dsz)), fmtSmallNoWrap_.Get(),
                                  { t.rect.right - 76.0f, t.rect.top, t.rect.right - 10.0f, t.rect.bottom },
                                  brMuted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
                }
            }
        }

        bool hasSel = (selectedDictIdx_ >= 0 && selectedDictIdx_ < static_cast<int>(dictList_.size()));
        for (const auto& t : targets_) {
            if (t.sticky) continue;
            if (t.kind == ACT_DICT_ADD) drawSecondaryBtn(t.rect, L"Add...", isTargetHovered(ACT_DICT_ADD, 1));
            else if (t.kind == ACT_DICT_REMOVE) drawSecondaryBtn(t.rect, L"Remove", isTargetHovered(ACT_DICT_REMOVE), hasSel, true);
            else if (t.kind == ACT_DICT_UP) drawSecondaryBtn(t.rect, L"Move Up", isTargetHovered(ACT_DICT_UP), hasSel && selectedDictIdx_ > 0);
            else if (t.kind == ACT_DICT_DOWN) drawSecondaryBtn(t.rect, L"Move Down", isTargetHovered(ACT_DICT_DOWN), hasSel && selectedDictIdx_ + 1 < static_cast<int>(dictList_.size()));
        }
    }

    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    rt_->PopAxisAlignedClip();

    // Scrollbar thumb
    if (maxScrollY_ > 1.0f) {
        float viewH = std::max(1.0f, footerTop - kHeaderH);
        float trackTop = kHeaderH + 8.0f;
        float trackH = std::max(24.0f, viewH - 16.0f);
        float thumbH = std::max(28.0f, trackH * (viewH / bodyContentH_));
        float thumbY = trackTop + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        ComPtr<ID2D1SolidColorBrush> sbBr;
        rt_->CreateSolidColorBrush(pal.scrollThumb, &sbBr);
        rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(W - 8.0f, thumbY, W - 4.0f, thumbY + thumbH), 2.0f, 2.0f), sbBr.Get());
    }

    // =========================================================================
    // 4) STICKY FOOTER BAR (right content pane)
    // =========================================================================
    {
        ComPtr<ID2D1SolidColorBrush> footBg;
        rt_->CreateSolidColorBrush(pal.canvasBg, &footBg);
        rt_->FillRectangle(D2D1::RectF(contentX + 1.0f, footerTop, W, H), footBg.Get());
        rt_->DrawLine(D2D1::Point2F(contentX, footerTop), D2D1::Point2F(W, footerTop), brDiv.Get(), 1.0f);

        float textRight = W - kBodyPadX - 224.0f;
        if (dlSnap_.active) {
            float pct = (dlSnap_.totalBytes > 0)
                ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                : 0.0f;
            std::wstring txt = L"Downloading " + utf8ToWide(dlSnap_.displayName) + L"  " +
                               std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%";
            std::wstring spd = formatSpeed(dlSnap_.bytesPerSec);
            if (!spd.empty()) txt += L" \x00B7 " + spd;
            drawText(txt, fmtSmallNoWrap_.Get(), D2D1::RectF(cardLeft, footerTop + 10.0f, textRight, footerTop + 26.0f), brAccentTxt.Get());
            drawProgressBar({ cardLeft, footerTop + 32.0f, std::min(textRight, cardLeft + 260.0f), footerTop + 39.0f }, pct);
        } else if (!footerNotice_.empty()) {
            ID2D1Brush* nb = (footerNoticeKind_ == 2) ? brSuccess.Get()
                           : ((footerNoticeKind_ == 3) ? brWarning.Get() : brAccentTxt.Get());
            drawVCentered(footerNotice_, fmtSmallNoWrap_.Get(), { cardLeft, footerTop, textRight, H }, nb);
        } else {
            drawVCentered(utf8ToWide(activePipelineSummaryUtf8()), fmtSmallNoWrap_.Get(),
                          { cardLeft, footerTop, textRight, H }, brMuted.Get());
        }

        for (const auto& t : targets_) {
            if (!t.sticky || t.rect.top < footerTop) continue;
            if (t.kind == ACT_CANCEL) drawSecondaryBtn(t.rect, L"Cancel", activeModal_ == ModalKind::None && isTargetHovered(ACT_CANCEL));
            else if (t.kind == ACT_SAVE) drawPrimaryBtn(t.rect, L"Save & Apply", activeModal_ == ModalKind::None && isTargetHovered(ACT_SAVE));
        }
    }

    // =========================================================================
    // 5) DROPDOWN OVERLAY (window coords)
    // =========================================================================
    if (activeDropdown_ != DropdownKind::None && !dropItems_.empty()) {
        ComPtr<ID2D1SolidColorBrush> shBr;
        rt_->CreateSolidColorBrush(ui::withAlpha(pal.shadowColor, 0.50f), &shBr);
        rt_->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(dropRect_.left - 3.0f, dropRect_.top - 1.0f, dropRect_.right + 3.0f, dropRect_.bottom + 6.0f),
            ui::kRadiusInset + 2.0f, ui::kRadiusInset + 2.0f), shBr.Get());

        D2D1_ROUNDED_RECT drr = D2D1::RoundedRect(
            D2D1::RectF(dropRect_.left, dropRect_.top, dropRect_.right, dropRect_.bottom), ui::kRadiusInset, ui::kRadiusInset);
        rt_->FillRoundedRectangle(drr, brSurface.Get());
        rt_->DrawRoundedRectangle(drr, brAccentBd.Get(), 1.0f);

        bool tallItem = (activeDropdown_ == DropdownKind::VisionModel || activeDropdown_ == DropdownKind::TranslateModel);
        float itemH = tallItem ? kDropItemH : 29.0f;
        rt_->PushAxisAlignedClip(D2D1::RectF(dropRect_.left + 2.0f, dropRect_.top + 3.0f, dropRect_.right - 2.0f, dropRect_.bottom - 3.0f),
                                 D2D1_ANTIALIAS_MODE_ALIASED);
        float iy = dropRect_.top + 5.0f;
        for (int i = 0; i < static_cast<int>(dropItems_.size()); ++i) {
            const auto& it = dropItems_[i];
            RectF ir{ dropRect_.left + 5.0f, iy, dropRect_.right - 5.0f, iy + itemH };
            bool hov = (i == dropHoverIdx_);
            if (it.selected || hov) {
                rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ir.left, ir.top, ir.right, ir.bottom), 6.0f, 6.0f),
                                          it.selected ? brAccentSoft.Get() : brCtrlHov.Get());
            }
            if (tallItem && !it.subtitle.empty()) {
                drawText(it.title, fmtBadge_.Get(), D2D1::RectF(ir.left + 10.0f, ir.top + 4.0f, ir.right - 26.0f, ir.top + 20.0f),
                         it.selected ? brAccentTxt.Get() : brPrimary.Get());
                drawText(it.subtitle, fmtSmallNoWrap_.Get(), D2D1::RectF(ir.left + 10.0f, ir.top + 20.0f, ir.right - 26.0f, ir.bottom - 2.0f),
                         brMuted.Get());
            } else {
                drawVCentered(it.title, fmtBody_.Get(), { ir.left + 10.0f, ir.top, ir.right - 26.0f, ir.bottom },
                              it.selected ? brAccentTxt.Get() : brPrimary.Get());
            }
            if (it.selected) {
                float cx = ir.right - 14.0f;
                float cy = (ir.top + ir.bottom) * 0.5f;
                rt_->DrawLine(D2D1::Point2F(cx - 4.0f, cy), D2D1::Point2F(cx - 1.0f, cy + 3.0f), brAccent.Get(), 1.7f);
                rt_->DrawLine(D2D1::Point2F(cx - 1.0f, cy + 3.0f), D2D1::Point2F(cx + 4.5f, cy - 3.5f), brAccent.Get(), 1.7f);
            }
            iy += itemH;
        }
        rt_->PopAxisAlignedClip();
    }

    // =========================================================================
    // 6) IN-WINDOW MODAL POPUPS (Advanced Config / Add Local / Confirm Delete)
    // =========================================================================
    if (activeModal_ != ModalKind::None) {
        ComPtr<ID2D1SolidColorBrush> scrimBr;
        rt_->CreateSolidColorBrush(dark_ ? ui::rgba(4, 6, 12, 0.68f) : ui::rgba(15, 23, 42, 0.36f), &scrimBr);
        rt_->FillRectangle(D2D1::RectF(0, 0, W, H), scrimBr.Get());

        D2D1_ROUNDED_RECT mrr = D2D1::RoundedRect(
            D2D1::RectF(modalCardRect_.left, modalCardRect_.top, modalCardRect_.right, modalCardRect_.bottom),
            ui::kRadiusCard, ui::kRadiusCard);
        rt_->FillRoundedRectangle(mrr, brSurface.Get());
        rt_->DrawRoundedRectangle(mrr, brAccentBd.Get(), 1.2f);

        float mx = modalCardRect_.left + 20.0f;
        float miw = modalCardRect_.width() - 40.0f;

        // Close X icon top-right
        for (const auto& t : targets_) {
            if (t.kind == ACT_MODAL_CLOSE && t.index == 0) {
                if (isTargetHovered(ACT_MODAL_CLOSE, 0)) {
                    rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(t.rect.left, t.rect.top, t.rect.right, t.rect.bottom), 6.0f, 6.0f), brCtrlHov.Get());
                }
                float cx = (t.rect.left + t.rect.right) * 0.5f;
                float cy = (t.rect.top + t.rect.bottom) * 0.5f;
                rt_->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy + 4.5f), brMuted.Get(), 1.5f);
                rt_->DrawLine(D2D1::Point2F(cx + 4.5f, cy - 4.5f), D2D1::Point2F(cx - 4.5f, cy + 4.5f), brMuted.Get(), 1.5f);
            }
        }

        if (activeModal_ == ModalKind::Advanced) {
            drawText(L"Advanced AI & Runtime Configuration", fmtTitle_.Get(),
                     D2D1::RectF(mx, modalCardRect_.top + 14.0f, modalCardRect_.right - 46.0f, modalCardRect_.top + 38.0f), brPrimary.Get());
            rt_->DrawLine(D2D1::Point2F(modalCardRect_.left, modalCardRect_.top + 46.0f),
                          D2D1::Point2F(modalCardRect_.right, modalCardRect_.top + 46.0f), brDiv.Get(), 1.0f);

            static const wchar_t* kBackends[2] = { L"Managed Built-in Server", L"External Server (Ollama / LM Studio)" };
            drawSegmented(ACT_ADV_BACKEND_SEG, 2, useExternalLocal_ ? 1 : 0, kBackends);

            for (const auto& t : targets_) {
                if (t.kind == ACT_ADV_TOGGLE_VISION) {
                    drawToggle(t.rect, visionOn_, isTargetHovered(ACT_ADV_TOGGLE_VISION),
                               L"Send ROI Vision screenshot to verify OCR & stylized text");
                }
            }

            if (useExternalLocal_) {
                drawInputFrame(rEdAdvEndpoint_, edAdvEndpoint_, L"Primary Endpoint URL");
                drawInputFrame(rEdAdvModel_, edAdvModel_, L"Primary Model Name");
                drawInputFrame(rEdAdvTransEp_, edAdvTransEp_, L"Translator Endpoint URL (Optional Split)");
                drawInputFrame(rEdAdvTransModel_, edAdvTransModel_, L"Translator Model Name");
                drawInputFrame(rEdAdvApiKey_, edAdvApiKey_, L"Local API Key (Optional)");
            } else {
                drawInputFrame(rEdAdvGpuLayers_, edAdvGpuLayers_, L"GPU Layers (-ngl)");
                drawInputFrame(rEdAdvCtxSize_, edAdvCtxSize_, L"Context Size (-c)");
                drawInputFrame(rEdAdvPort_, edAdvPort_, L"Vision Port");
                drawInputFrame(rEdAdvTransPort_, edAdvTransPort_, L"Translator Port");
            }

            // HF Download Mirror section
            drawText(L"HUGGING FACE DOWNLOAD MIRROR & TOKEN", fmtSection_.Get(),
                     D2D1::RectF(mx, rEdAdvHfMirror_.top - 22.0f, mx + 290.0f, rEdAdvHfMirror_.top - 4.0f), brAccentTxt.Get());
            for (const auto& t : targets_) {
                if (t.kind == ACT_ADV_MIRROR_PRESET) {
                    drawSecondaryBtn(t.rect, t.index == 0 ? L"huggingface.co" : L"hf-mirror.com",
                                     isTargetHovered(ACT_ADV_MIRROR_PRESET, t.index));
                }
            }
            drawInputFrame(rEdAdvHfMirror_, edAdvHfMirror_, nullptr);
            drawInputFrame(rEdAdvHfToken_, edAdvHfToken_, nullptr);

            // Clean divider above modal footer + subtle tip
            float footDivY = modalCardRect_.bottom - 58.0f;
            rt_->DrawLine(D2D1::Point2F(modalCardRect_.left, footDivY), D2D1::Point2F(modalCardRect_.right, footDivY), brDiv.Get(), 1.0f);
            drawVCentered(useExternalLocal_
                              ? L"Tip: Auto-Detect scans running Ollama (11434) and LM Studio (1234)"
                              : L"Built-in llama-server runs with --reasoning off for low-latency hover lookups",
                          fmtSmallNoWrap_.Get(),
                          { mx, footDivY, modalCardRect_.right - 134.0f, modalCardRect_.bottom }, brMuted.Get());

            for (const auto& t : targets_) {
                if (t.kind == ACT_ADV_AUTO_DETECT) drawSecondaryBtn(t.rect, L"Auto-Detect Local", isTargetHovered(ACT_ADV_AUTO_DETECT));
                else if (t.kind == ACT_ADV_TEST_CONN) {
                    drawSecondaryBtn(t.rect, L"Test Connection", isTargetHovered(ACT_ADV_TEST_CONN));
                    if (!advStatusText_.empty()) {
                        ID2D1Brush* sb = (advStatusKind_ == 2) ? brSuccess.Get()
                                       : ((advStatusKind_ == 3) ? brWarning.Get() : brAccentTxt.Get());
                        drawVCentered(advStatusText_, fmtSmallNoWrap_.Get(),
                                      { t.rect.right + 12.0f, t.rect.top, modalCardRect_.right - 20.0f, t.rect.bottom }, sb);
                    }
                } else if (t.kind == ACT_ADV_DONE) {
                    drawPrimaryBtn(t.rect, L"Done", isTargetHovered(ACT_ADV_DONE));
                }
            }
        } else if (activeModal_ == ModalKind::AddManual) {
            drawText(L"Add Local GGUF Model", fmtTitle_.Get(),
                     D2D1::RectF(mx, modalCardRect_.top + 14.0f, modalCardRect_.right - 46.0f, modalCardRect_.top + 38.0f), brPrimary.Get());
            rt_->DrawLine(D2D1::Point2F(modalCardRect_.left, modalCardRect_.top + 46.0f),
                          D2D1::Point2F(modalCardRect_.right, modalCardRect_.top + 46.0f), brDiv.Get(), 1.0f);

            drawInputFrame(rEdManualName_, edManualName_, L"Display Name (optional)");
            drawInputFrame(rEdManualModelPath_, edManualModelPath_, L"Model GGUF File *");
            drawInputFrame(rEdManualMmprojPath_, edManualMmprojPath_, L"Vision Projector (mmproj.gguf, optional for VLM)");

            static const wchar_t* kRoles[2] = { L"Vision + Translate (VLM)", L"Dedicated Translator" };
            drawSegmented(ACT_MANUAL_ROLE_SEG, 2, manualRoleIdx_, kRoles);

            for (const auto& t : targets_) {
                if (t.kind == ACT_MANUAL_BROWSE_MODEL) drawSecondaryBtn(t.rect, L"Browse...", isTargetHovered(ACT_MANUAL_BROWSE_MODEL));
                else if (t.kind == ACT_MANUAL_BROWSE_MMPROJ) drawSecondaryBtn(t.rect, L"Browse...", isTargetHovered(ACT_MANUAL_BROWSE_MMPROJ));
                else if (t.kind == ACT_MANUAL_TOGGLE_MT) {
                    drawToggle(t.rect, manualDedicatedMt_, isTargetHovered(ACT_MANUAL_TOGGLE_MT),
                               L"Dedicated MT prompt mode (for Hy-MT / TranslateGemma)");
                } else if (t.kind == ACT_MANUAL_SUBMIT) {
                    drawPrimaryBtn(t.rect, L"Add Model", isTargetHovered(ACT_MANUAL_SUBMIT));
                } else if (t.kind == ACT_MODAL_CLOSE && t.index == 1) {
                    drawSecondaryBtn(t.rect, L"Cancel", isTargetHovered(ACT_MODAL_CLOSE, 1));
                }
            }

            if (!manualError_.empty()) {
                drawText(manualError_, fmtSmallNoWrap_.Get(),
                         D2D1::RectF(mx, modalCardRect_.bottom - 72.0f, mx + miw, modalCardRect_.bottom - 52.0f), brDanger.Get());
            }
        } else if (activeModal_ == ModalKind::ConfirmDelete) {
            drawText(L"Delete Model", fmtTitle_.Get(),
                     D2D1::RectF(mx, modalCardRect_.top + 14.0f, modalCardRect_.right - 46.0f, modalCardRect_.top + 38.0f), brPrimary.Get());
            rt_->DrawLine(D2D1::Point2F(modalCardRect_.left, modalCardRect_.top + 46.0f),
                          D2D1::Point2F(modalCardRect_.right, modalCardRect_.top + 46.0f), brDiv.Get(), 1.0f);

            std::wstring msg = L"Remove \"" + utf8ToWide(pendingDeleteModel_.displayName) + L"\"? "
                               L"Deleting its GGUF files from disk will free " +
                               utf8ToWide(formatBytesHuman(pendingDeleteModel_.totalBytes)) + L".";
            drawText(msg, fmtBodyWrap_.Get(),
                     D2D1::RectF(mx, modalCardRect_.top + 60.0f, mx + miw, modalCardRect_.top + 114.0f), brPrimary.Get());

            drawText(utf8ToWide(pendingDeleteModel_.modelPath), fmtSmallNoWrap_.Get(),
                     D2D1::RectF(mx, modalCardRect_.top + 118.0f, mx + miw, modalCardRect_.top + 138.0f), brMuted.Get());

            if (!deleteError_.empty()) {
                drawText(deleteError_, fmtSmallNoWrap_.Get(),
                         D2D1::RectF(mx, modalCardRect_.top + 142.0f, mx + miw, modalCardRect_.top + 162.0f), brDanger.Get());
            }

            for (const auto& t : targets_) {
                if (t.kind == ACT_DELETE_CONFIRM_DISK) {
                    drawSecondaryBtn(t.rect, L"Delete Files", isTargetHovered(ACT_DELETE_CONFIRM_DISK), true, true, false);
                } else if (t.kind == ACT_DELETE_CONFIRM_UNLINK) {
                    drawSecondaryBtn(t.rect, L"Unlink Only", isTargetHovered(ACT_DELETE_CONFIRM_UNLINK));
                } else if (t.kind == ACT_MODAL_CLOSE && t.index == 1) {
                    drawSecondaryBtn(t.rect, L"Cancel", isTargetHovered(ACT_MODAL_CLOSE, 1));
                }
            }
        }
    }

    HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        releaseRenderTarget();
        return;
    }

    BitBlt(targetDc, 0, 0, wPx, hPx, backDc_, 0, 0, SRCCOPY);
}

void SettingsWindow::handleDropdownPick(int idx) {
    if (idx < 0 || idx >= static_cast<int>(dropItems_.size())) {
        closeDropdown();
        return;
    }
    const auto& it = dropItems_[idx];
    if (activeDropdown_ == DropdownKind::VisionModel) {
        if (!it.id.empty()) {
            useExternalLocal_ = false;
            selectedVisionId_ = it.id;
            if (selectedTranslateId_ == selectedVisionId_) selectedTranslateId_.clear();
            applyInstalledSelectionToWorkingConfig();
            footerNotice_ = L"Selected " + it.title + L" — click Save & Apply to switch";
            footerNoticeKind_ = 1;
        }
    } else if (activeDropdown_ == DropdownKind::TranslateModel) {
        useExternalLocal_ = false;
        selectedTranslateId_ = it.id;
        applyInstalledSelectionToWorkingConfig();
        footerNotice_ = it.id.empty()
            ? L"Using Vision model for translation (All-in-One) — click Save & Apply"
            : (L"Selected " + it.title + L" for translation — click Save & Apply");
        footerNoticeKind_ = 1;
    } else if (activeDropdown_ == DropdownKind::Shortcut) {
        int sIdx = std::atoi(it.id.c_str());
        const auto& presets = shortcutPresets();
        if (sIdx >= 0 && sIdx < static_cast<int>(presets.size())) {
            shortcutIdx_ = sIdx;
            prefetchOn_ = (presets[sIdx].vks.size() >= 2);
        }
    } else if (activeDropdown_ == DropdownKind::TargetLang) {
        int lIdx = std::atoi(it.id.c_str());
        if (lIdx >= 0 && lIdx < static_cast<int>(targetLangPresets().size())) {
            targetLangIdx_ = lIdx;
        }
    }
    closeDropdown();
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::handleClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_NAV_TAB:
            if (ct.index >= 0 && ct.index <= 3) {
                if (activeTab_ == Tab::AiModels && topAiMode_ == 1) saveCloudEditsToConfig();
                activeTab_ = static_cast<Tab>(ct.index);
                closeDropdown();
                scrollY_ = 0.0f;
                if (activeTab_ == Tab::Library) refreshInstalledModels();
                computeLayout();
                positionNativeEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;

        case ACT_OPEN_ADVANCED:
            openModal(ModalKind::Advanced);
            break;

        case ACT_OPEN_ADD_MANUAL:
            openModal(ModalKind::AddManual);
            break;

        case ACT_OPEN_MODELS_FOLDER:
            if (modelMgr_) {
                std::wstring dir = modelMgr_->modelsDir();
                CreateDirectoryW(dir.c_str(), nullptr);
                ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;

        case ACT_TOP_MODE:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != topAiMode_) {
                if (topAiMode_ == 1) saveCloudEditsToConfig();
                topAiMode_ = ct.index;
                if (topAiMode_ == 1) syncCloudEditsFromConfig();
                closeDropdown();
                computeLayout();
                positionNativeEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;

        case ACT_OPEN_VISION_DROP:
            openDropdown(DropdownKind::VisionModel, rVisionPicker_);
            break;

        case ACT_OPEN_TRANS_DROP:
            openDropdown(DropdownKind::TranslateModel, rTranslatePicker_);
            break;

        case ACT_CLOUD_PRESET: {
            const auto& cp = cloudPresets();
            if (ct.index >= 0 && ct.index < static_cast<int>(cp.size())) {
                setEditUtf8(edCloudEndpoint_, cp[ct.index].endpoint);
                setEditUtf8(edCloudModel_, cp[ct.index].model);
                saveCloudEditsToConfig();
            }
            break;
        }

        case ACT_CLOUD_TEST: {
            saveCloudEditsToConfig();
            cloudStatusText_ = L"Testing connection...";
            cloudStatusKind_ = 1;
            InvalidateRect(hwnd_, nullptr, FALSE);
            std::string ep = workingCfg_.ai.cloudEndpoint;
            std::string md = workingCfg_.ai.cloudModel;
            std::string key = workingCfg_.ai.cloudApiKey;
            auto mb = mailbox_;
            if (!mb) break;
            std::thread([mb, ep, md, key]() {
                std::string msgStr;
                bool ok = AiClient::testConnection(ep, md, key, msgStr, &mb->cancelled);
                if (mb->cancelled.load(std::memory_order_acquire)) return;
                AsyncMsg m;
                m.type = AsyncMsg::Type::TestConn;
                m.ok = ok;
                m.text = std::move(msgStr);
                { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
                HWND h = mb->hwnd.load(std::memory_order_acquire);
                if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
            }).detach();
            break;
        }

        case ACT_CATALOG_FILTER:
            if (ct.index >= 0 && ct.index <= 2) {
                catalogFilter_ = ct.index;
                computeLayout();
                positionNativeEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;

        case ACT_CATALOG_DOWNLOAD: {
            const auto& cat = getOfficialModelCatalog();
            if (ct.index >= 0 && ct.index < static_cast<int>(cat.size())) {
                startOfficialDownload(cat[ct.index]);
            }
            break;
        }

        case ACT_CATALOG_CANCEL_DL:
            if (modelMgr_) modelMgr_->cancelDownload();
            dlSnap_ = modelMgr_ ? modelMgr_->downloadState() : DownloadStateSnapshot{};
            computeLayout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_CATALOG_USE:
        case ACT_INSTALLED_USE: {
            const InstalledModel* m = findInstalledById(ct.strArg);
            if (m) {
                topAiMode_ = 0;
                useExternalLocal_ = false;
                if (m->role == ModelRole::TranslatorOnly) {
                    selectedTranslateId_ = m->id;
                    if (selectedVisionId_.empty()) {
                        for (const auto& cand : installedModels_) {
                            if (cand.hasVision()) { selectedVisionId_ = cand.id; break; }
                        }
                    }
                    footerNotice_ = L"Paired " + utf8ToWide(m->displayName) + L" as Translator — click Save & Apply";
                } else {
                    selectedVisionId_ = m->id;
                    if (selectedTranslateId_ == m->id) selectedTranslateId_.clear();
                    footerNotice_ = L"Selected " + utf8ToWide(m->displayName) + L" — click Save & Apply to switch";
                }
                footerNoticeKind_ = 2;
                applyInstalledSelectionToWorkingConfig();
                computeLayout();
                positionNativeEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }

        case ACT_INSTALLED_DELETE: {
            const InstalledModel* m = findInstalledById(ct.strArg);
            if (m) {
                pendingDeleteModel_ = *m;
                openModal(ModalKind::ConfirmDelete);
            }
            break;
        }

        case ACT_MARKET_LOOKUP:
            startMarketLookup();
            break;

        case ACT_MARKET_INSPECT_HIT:
            if (!ct.strArg.empty()) {
                startMarketInspect(ct.strArg, "");
            }
            break;

        case ACT_MARKET_SELECT_QUANT:
            if (ct.index >= 0 && ct.index < static_cast<int>(marketInspect_.modelFiles.size())) {
                selectedQuantIdx_ = ct.index;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;

        case ACT_MARKET_TOGGLE_VISION:
            marketIncludeVision_ = !marketIncludeVision_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_MARKET_TOGGLE_MT:
            marketDedicatedMt_ = !marketDedicatedMt_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_MARKET_DOWNLOAD:
            startMarketDownload();
            break;

        case ACT_SHORTCUT_DROP:
            openDropdown(DropdownKind::Shortcut, rShortcutBtn_);
            break;

        case ACT_TARGET_LANG_DROP:
            openDropdown(DropdownKind::TargetLang, rTargetLangBtn_);
            break;

        case ACT_THEME_SEG:
            if (ct.index >= 0 && ct.index <= 2) {
                themeIdx_ = ct.index;
                updateThemeVisuals();
            }
            break;

        case ACT_TTS_ACCENT_SEG:
            if (ct.index == 0 || ct.index == 1) {
                ttsAccentIdx_ = ct.index;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;

        case ACT_TOGGLE_PREFETCH:
            prefetchOn_ = !prefetchOn_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_TOGGLE_AUTOREAD:
            autoRead_ = !autoRead_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_TOGGLE_AUTODISMISS:
            autoDismiss_ = !autoDismiss_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_DICT_SELECT:
            selectedDictIdx_ = ct.index;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_DICT_ADD: {
            std::string p = browseForFile(
                hwnd_,
                L"Dictionaries (*.hdict;*.ifo;*.mdx)\0*.hdict;*.ifo;*.mdx\0All Files (*.*)\0*.*\0",
                L"Add Offline Dictionary");
            if (!p.empty()) {
                dictList_.push_back(std::move(p));
                selectedDictIdx_ = static_cast<int>(dictList_.size()) - 1;
                computeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }

        case ACT_DICT_REMOVE:
            if (selectedDictIdx_ >= 0 && selectedDictIdx_ < static_cast<int>(dictList_.size())) {
                dictList_.erase(dictList_.begin() + selectedDictIdx_);
                if (selectedDictIdx_ >= static_cast<int>(dictList_.size())) {
                    selectedDictIdx_ = static_cast<int>(dictList_.size()) - 1;
                }
                computeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;

        case ACT_DICT_UP:
            if (selectedDictIdx_ > 0 && selectedDictIdx_ < static_cast<int>(dictList_.size())) {
                std::swap(dictList_[selectedDictIdx_], dictList_[selectedDictIdx_ - 1]);
                --selectedDictIdx_;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;

        case ACT_DICT_DOWN:
            if (selectedDictIdx_ >= 0 && selectedDictIdx_ + 1 < static_cast<int>(dictList_.size())) {
                std::swap(dictList_[selectedDictIdx_], dictList_[selectedDictIdx_ + 1]);
                ++selectedDictIdx_;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;

        case ACT_SAVE: {
            AppConfig updated = buildFinalConfig();
            if (onApply_) onApply_(updated);
            DestroyWindow(hwnd_);
            break;
        }

        case ACT_CANCEL:
            DestroyWindow(hwnd_);
            break;

        // ---- MODAL ACTIONS ----
        case ACT_MODAL_CLOSE:
            closeModal();
            break;

        case ACT_ADV_BACKEND_SEG:
            useExternalLocal_ = (ct.index == 1);
            computeLayout();
            positionNativeEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_ADV_TOGGLE_VISION:
            visionOn_ = !visionOn_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_ADV_MIRROR_PRESET:
            setEditUtf8(edAdvHfMirror_, ct.index == 1 ? "https://hf-mirror.com" : "https://huggingface.co");
            break;

        case ACT_ADV_AUTO_DETECT:
            triggerAutoDetect();
            break;

        case ACT_ADV_TEST_CONN:
            triggerTestConnection();
            break;

        case ACT_ADV_DONE:
            saveAdvancedEditsToConfig();
            closeModal();
            break;

        case ACT_MANUAL_BROWSE_MODEL: {
            std::string p = browseForFile(hwnd_, L"GGUF Models (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0", L"Select Local GGUF Model");
            if (!p.empty()) {
                setEditUtf8(edManualModelPath_, p);
                if (getEditUtf8(edManualName_).empty()) {
                    size_t sl = p.find_last_of("\\/");
                    std::string fn = (sl == std::string::npos) ? p : p.substr(sl + 1);
                    size_t dot = fn.find_last_of('.');
                    if (dot != std::string::npos) fn.resize(dot);
                    setEditUtf8(edManualName_, fn);
                    if (isDedicatedMtModelName(fn)) {
                        manualRoleIdx_ = 1;
                        manualDedicatedMt_ = true;
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                }
            }
            break;
        }

        case ACT_MANUAL_BROWSE_MMPROJ: {
            std::string p = browseForFile(hwnd_, L"Vision Projector GGUF (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0", L"Select mmproj Vision File");
            if (!p.empty()) {
                setEditUtf8(edManualMmprojPath_, p);
                manualRoleIdx_ = 0;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }

        case ACT_MANUAL_ROLE_SEG:
            manualRoleIdx_ = (ct.index == 1) ? 1 : 0;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_MANUAL_TOGGLE_MT:
            manualDedicatedMt_ = !manualDedicatedMt_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ACT_MANUAL_SUBMIT:
            executeManualAdd();
            break;

        case ACT_DELETE_CONFIRM_UNLINK:
            executeConfirmedDelete(false);
            break;

        case ACT_DELETE_CONFIRM_DISK:
            executeConfirmedDelete(true);
            break;

        default:
            break;
    }
}

void SettingsWindow::startOfficialDownload(const OfficialModelSpec& spec) {
    if (!modelMgr_ || modelMgr_->isDownloading()) return;
    if (modelMgr_->startDownloadOfficial(spec, workingCfg_.ai.hfMirrorUrl, workingCfg_.ai.hfToken)) {
        dlSnap_ = modelMgr_->downloadState();
        footerNotice_ = L"Downloading " + utf8ToWide(spec.displayName) + L"...";
        footerNoticeKind_ = 1;
        computeLayout();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::startMarketLookup() {
    if (marketBusy_) return;
    std::string raw = getEditUtf8(edMarketQuery_);
    std::string repoOrQuery, quantHint;
    parseMarketInput(raw, repoOrQuery, quantHint);
    if (repoOrQuery.empty()) {
        marketStatus_ = L"Enter a repo ID (e.g. unsloth/Qwen3.5-9B-GGUF) or search keyword";
        marketStatusKind_ = 3;
        computeLayout();
        positionNativeEdits();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    if (repoOrQuery.find('/') != std::string::npos) {
        startMarketInspect(repoOrQuery, quantHint);
        return;
    }

    marketBusy_ = true;
    marketSearchHits_.clear();
    marketInspect_ = {};
    marketStatus_ = L"Searching Hugging Face for GGUF models...";
    marketStatusKind_ = 1;
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);

    std::string hfBase = workingCfg_.ai.hfMirrorUrl;
    std::string hfTok = workingCfg_.ai.hfToken;
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, repoOrQuery, hfBase, hfTok]() {
        std::vector<MarketSearchHit> hits;
        std::string err;
        bool ok = ModelManager::searchMarketRepos(repoOrQuery, hfBase, hfTok, hits, err, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketSearch;
        m.ok = ok;
        m.text = ok ? ("Found " + std::to_string(hits.size()) + " GGUF repositories — pick one to inspect") : err;
        m.searchHits = std::move(hits);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::startMarketInspect(const std::string& repoId, const std::string& quantHint) {
    if (marketBusy_) return;
    marketBusy_ = true;
    marketInspect_ = {};
    marketStatus_ = L"Fetching GGUF files for " + utf8ToWide(repoId) + L"...";
    marketStatusKind_ = 1;
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);

    std::string hfBase = workingCfg_.ai.hfMirrorUrl;
    std::string hfTok = workingCfg_.ai.hfToken;
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, repoId, quantHint, hfBase, hfTok]() {
        MarketRepoInspect insp = ModelManager::inspectMarketRepo(repoId, quantHint, hfBase, hfTok, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketInspect;
        m.ok = insp.ok;
        m.text = insp.ok ? ("Found " + std::to_string(insp.modelFiles.size()) + " GGUF quantization(s)") : insp.error;
        m.inspect = std::move(insp);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::startMarketDownload() {
    if (!modelMgr_ || modelMgr_->isDownloading() || !marketInspect_.ok || marketInspect_.modelFiles.empty()) return;
    int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
    const auto& mf = marketInspect_.modelFiles[qi];

    std::string mmFile;
    uint64_t total = mf.sizeBytes;
    if (marketIncludeVision_ && !marketInspect_.mmprojFiles.empty()) {
        int mi = std::max(0, std::min<int>(marketInspect_.defaultMmprojIdx, static_cast<int>(marketInspect_.mmprojFiles.size()) - 1));
        mmFile = marketInspect_.mmprojFiles[mi].filename;
        total += marketInspect_.mmprojFiles[mi].sizeBytes;
    }

    ModelRole role = mmFile.empty() ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate;
    if (modelMgr_->startDownloadCustom(marketInspect_.repoId, "", mf.filename, mmFile, total,
                                       role, marketDedicatedMt_,
                                       workingCfg_.ai.hfMirrorUrl, workingCfg_.ai.hfToken)) {
        dlSnap_ = modelMgr_->downloadState();
        footerNotice_ = L"Downloading " + utf8ToWide(dlSnap_.displayName) + L"...";
        footerNoticeKind_ = 1;
        computeLayout();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::executeManualAdd() {
    if (!modelMgr_) return;
    std::string name = getEditUtf8(edManualName_);
    std::string mp = getEditUtf8(edManualModelPath_);
    std::string mm = getEditUtf8(edManualMmprojPath_);
    ModelRole role = (manualRoleIdx_ == 1 || mm.empty()) ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate;

    std::string newId, err;
    if (!modelMgr_->addManualModel(name, mp, mm, role, manualDedicatedMt_, newId, err)) {
        manualError_ = utf8ToWide(err);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    refreshInstalledModels();
    footerNotice_ = L"Added local model to library";
    footerNoticeKind_ = 2;
    closeModal();
}

void SettingsWindow::executeConfirmedDelete(bool deleteFilesOnDisk) {
    if (!modelMgr_) return;
    if (onBeforeDelete_) {
        onBeforeDelete_(pendingDeleteModel_);
    }

    uint64_t freed = 0;
    std::string err;
    if (!modelMgr_->deleteModel(pendingDeleteModel_.id, deleteFilesOnDisk, &freed, err)) {
        deleteError_ = utf8ToWide(err);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    std::string deletedName = pendingDeleteModel_.displayName;
    if (selectedVisionId_ == pendingDeleteModel_.id) selectedVisionId_.clear();
    if (selectedTranslateId_ == pendingDeleteModel_.id) selectedTranslateId_.clear();

    refreshInstalledModels();
    if (selectedVisionId_.empty()) {
        for (const auto& m : installedModels_) {
            if (m.hasVision()) { selectedVisionId_ = m.id; break; }
        }
    }
    applyInstalledSelectionToWorkingConfig();

    footerNotice_ = deleteFilesOnDisk
        ? (L"Deleted " + utf8ToWide(deletedName) + L" (freed " + utf8ToWide(formatBytesHuman(freed)) + L")")
        : (L"Removed " + utf8ToWide(deletedName) + L" from library");
    footerNoticeKind_ = 2;
    closeModal();
}

void SettingsWindow::triggerAutoDetect() {
    advStatusText_ = L"Scanning local servers...";
    advStatusKind_ = 1;
    InvalidateRect(hwnd_, nullptr, FALSE);
    int port = workingCfg_.ai.managedLlama.port;
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, port]() {
        auto det = LocalRuntimeManager::probeLocalServers(port, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::AutoDetect;
        m.ok = det.found;
        m.text = det.found ? ("Found " + det.runtimeName) : "No local server found";
        m.endpoint = std::move(det.endpoint);
        m.suggestedModel = std::move(det.suggestedVlmModel);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::triggerTestConnection() {
    advStatusText_ = L"Testing connection...";
    advStatusKind_ = 1;
    InvalidateRect(hwnd_, nullptr, FALSE);

    int pNum = std::atoi(getEditUtf8(edAdvPort_).c_str());
    if (pNum <= 0) pNum = workingCfg_.ai.managedLlama.port > 0 ? workingCfg_.ai.managedLlama.port : 18080;
    std::string ep = useExternalLocal_ ? getEditUtf8(edAdvEndpoint_)
                                       : ("http://127.0.0.1:" + std::to_string(pNum) + "/v1/chat/completions");
    std::string md = useExternalLocal_ ? getEditUtf8(edAdvModel_) : workingCfg_.ai.model;
    std::string key = useExternalLocal_ ? getEditUtf8(edAdvApiKey_) : "";
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, ep, md, key]() {
        std::string msgStr;
        bool ok = AiClient::testConnection(ep, md, key, msgStr, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::TestConn;
        m.ok = ok;
        m.text = std::move(msgStr);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    }).detach();
}

void SettingsWindow::drainAsyncMailbox() {
    if (!mailbox_) return;
    std::deque<AsyncMsg> batch;
    {
        std::lock_guard<std::mutex> lock(mailbox_->mu);
        batch.swap(mailbox_->items);
    }
    bool needLayout = false;
    for (auto& m : batch) {
        switch (m.type) {
            case AsyncMsg::Type::AutoDetect:
                if (m.ok) {
                    useExternalLocal_ = true;
                    setEditUtf8(edAdvEndpoint_, m.endpoint);
                    if (!m.suggestedModel.empty()) setEditUtf8(edAdvModel_, m.suggestedModel);
                    needLayout = true;
                }
                advStatusText_ = utf8ToWide(m.text);
                advStatusKind_ = m.ok ? 2 : 3;
                break;

            case AsyncMsg::Type::TestConn:
                if (activeModal_ == ModalKind::Advanced) {
                    advStatusText_ = utf8ToWide(m.text);
                    advStatusKind_ = m.ok ? 2 : 3;
                } else {
                    cloudStatusText_ = utf8ToWide(m.text);
                    cloudStatusKind_ = m.ok ? 2 : 3;
                }
                break;

            case AsyncMsg::Type::MarketSearch:
                marketBusy_ = false;
                marketSearchHits_ = std::move(m.searchHits);
                marketStatus_ = utf8ToWide(m.text);
                marketStatusKind_ = m.ok ? 2 : 3;
                needLayout = true;
                break;

            case AsyncMsg::Type::MarketInspect:
                marketBusy_ = false;
                marketInspect_ = std::move(m.inspect);
                selectedQuantIdx_ = std::max(0, marketInspect_.defaultModelIdx);
                marketIncludeVision_ = !marketInspect_.mmprojFiles.empty();
                marketDedicatedMt_ = marketInspect_.suggestedDedicatedMt;
                marketStatus_ = utf8ToWide(m.text);
                marketStatusKind_ = m.ok ? 2 : 3;
                needLayout = true;
                break;

            case AsyncMsg::Type::DownloadUpdate: {
                bool wasActive = dlSnap_.active;
                dlSnap_ = m.dlSnap;
                if (wasActive && !dlSnap_.active && dlSnap_.finished) {
                    refreshInstalledModels();
                    if (dlSnap_.ok) {
                        footerNotice_ = L"Downloaded " + utf8ToWide(dlSnap_.displayName) + L" — ready to use!";
                        footerNoticeKind_ = 2;
                    } else if (dlSnap_.cancelled) {
                        footerNotice_ = L"Download cancelled";
                        footerNoticeKind_ = 0;
                    } else {
                        footerNotice_ = L"Download failed: " + utf8ToWide(dlSnap_.error);
                        footerNoticeKind_ = 3;
                    }
                    needLayout = true;
                }
                break;
            }
        }
    }
    if (needLayout) {
        computeLayout();
        positionNativeEdits();
    }
    if (!batch.empty() && hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

LRESULT CALLBACK SettingsWindow::editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                             UINT_PTR, DWORD_PTR refData) {
    auto* self = reinterpret_cast<SettingsWindow*>(refData);
    if (msg == WM_KEYDOWN && wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_RETURN && self) {
        if (hwnd == self->edMarketQuery_) {
            self->startMarketLookup();
            return 0;
        }
    }
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE && self && self->hwnd_) {
        if (self->activeModal_ != ModalKind::None) {
            self->closeModal();
        } else {
            DestroyWindow(self->hwnd_);
        }
        return 0;
    }
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
        if (self && self->hwnd_) InvalidateRect(self->hwnd_, nullptr, FALSE);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK SettingsWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SettingsWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SettingsWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            createEditControls();
            populateFromConfig(workingCfg_);
            updateThemeVisuals();
            computeLayout();
            positionNativeEdits();
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi) {
                float sc = std::max(1.0f, dpiScale_);
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::round(680.0f * sc));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::round(520.0f * sc));
            }
            return 0;
        }

        case WM_SIZE:
            closeDropdown();
            computeLayout();
            positionNativeEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                SetWindowPos(hwnd_, nullptr,
                             suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            computeLayout();
            positionNativeEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            const auto pal = ui::getPalette(dark_);
            SetTextColor(hdc, pal.inputFgRef);
            SetBkColor(hdc, pal.inputBgRef);
            return reinterpret_cast<LRESULT>(editBgBrush_ ? editBgBrush_ : GetStockObject(BLACK_BRUSH));
        }

        case WM_MOUSEWHEEL: {
            if (activeDropdown_ != DropdownKind::None || activeModal_ != ModalKind::None) return 0;
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            float next = std::max(0.0f, std::min(maxScrollY_, scrollY_ - delta * (48.0f / 120.0f)));
            if (std::fabs(next - scrollY_) > 0.25f) {
                scrollY_ = next;
                positionNativeEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (activeDropdown_ != DropdownKind::None) closeDropdown();
                else if (activeModal_ != ModalKind::None) closeModal();
                else DestroyWindow(hwnd_);
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            float ys = y + scrollY_;

            int nextDrop = -1;
            int nextTarget = -1;

            if (activeDropdown_ != DropdownKind::None) {
                if (dropRect_.contains(x, y)) {
                    bool tallItem = (activeDropdown_ == DropdownKind::VisionModel || activeDropdown_ == DropdownKind::TranslateModel);
                    float itemH = tallItem ? kDropItemH : 29.0f;
                    int idx = static_cast<int>((y - (dropRect_.top + 5.0f)) / itemH);
                    if (idx >= 0 && idx < static_cast<int>(dropItems_.size())) nextDrop = idx;
                }
            } else {
                // Check sticky targets first, then scrollable body targets (within viewport)
                for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                    const auto& t = targets_[i];
                    if (t.sticky) {
                        if (t.rect.contains(x, y)) { nextTarget = i; break; }
                    } else if (x >= sidebarW_ && y > kHeaderH && y < clientH_ - kFooterH) {
                        if (t.rect.contains(x, ys)) { nextTarget = i; break; }
                    }
                }
            }

            if (nextTarget != hoveredTargetIdx_ || nextDrop != dropHoverIdx_) {
                hoveredTargetIdx_ = nextTarget;
                dropHoverIdx_ = nextDrop;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                bool hand = (hoveredTargetIdx_ >= 0 || dropHoverIdx_ >= 0);
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_LBUTTONUP: {
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            float ys = y + scrollY_;

            if (activeDropdown_ != DropdownKind::None) {
                if (dropRect_.contains(x, y)) {
                    bool tallItem = (activeDropdown_ == DropdownKind::VisionModel || activeDropdown_ == DropdownKind::TranslateModel);
                    float itemH = tallItem ? kDropItemH : 29.0f;
                    int idx = static_cast<int>((y - (dropRect_.top + 5.0f)) / itemH);
                    handleDropdownPick(idx);
                } else {
                    closeDropdown();
                }
                return 0;
            }

            // Hit-test targets (sticky first, then scrollable body)
            for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                const auto& t = targets_[i];
                if (t.sticky) {
                    if (t.rect.contains(x, y)) {
                        ClickTarget copy = t;
                        handleClickTarget(copy);
                        return 0;
                    }
                } else if (activeModal_ == ModalKind::None && x >= sidebarW_ && y > kHeaderH && y < clientH_ - kFooterH) {
                    if (t.rect.contains(x, ys)) {
                        ClickTarget copy = t;
                        handleClickTarget(copy);
                        return 0;
                    }
                }
            }

            // Clicking outside modal closes modal cleanly
            if (activeModal_ != ModalKind::None && !modalCardRect_.contains(x, y)) {
                closeModal();
                return 0;
            }

            // Clicking inside an input frame focuses its EDIT control
            auto tryFocusWin = [&](const RectF& r, HWND e) -> bool {
                if (!r.empty() && e && IsWindowVisible(e) && r.contains(x, y)) { SetFocus(e); return true; }
                return false;
            };
            auto tryFocusDoc = [&](const RectF& r, HWND e) -> bool {
                if (!r.empty() && e && IsWindowVisible(e) && r.contains(x, ys)) { SetFocus(e); return true; }
                return false;
            };
            if (activeModal_ != ModalKind::None) {
                if (tryFocusWin(rEdAdvEndpoint_, edAdvEndpoint_) ||
                    tryFocusWin(rEdAdvModel_, edAdvModel_) ||
                    tryFocusWin(rEdAdvApiKey_, edAdvApiKey_) ||
                    tryFocusWin(rEdAdvTransEp_, edAdvTransEp_) ||
                    tryFocusWin(rEdAdvTransModel_, edAdvTransModel_) ||
                    tryFocusWin(rEdAdvGpuLayers_, edAdvGpuLayers_) ||
                    tryFocusWin(rEdAdvCtxSize_, edAdvCtxSize_) ||
                    tryFocusWin(rEdAdvPort_, edAdvPort_) ||
                    tryFocusWin(rEdAdvTransPort_, edAdvTransPort_) ||
                    tryFocusWin(rEdAdvHfMirror_, edAdvHfMirror_) ||
                    tryFocusWin(rEdAdvHfToken_, edAdvHfToken_) ||
                    tryFocusWin(rEdManualName_, edManualName_) ||
                    tryFocusWin(rEdManualModelPath_, edManualModelPath_) ||
                    tryFocusWin(rEdManualMmprojPath_, edManualMmprojPath_)) {
                    return 0;
                }
            } else {
                if (tryFocusDoc(rEdHoldMs_, edHoldMs_) ||
                    tryFocusDoc(rEdCloudEndpoint_, edCloudEndpoint_) ||
                    tryFocusDoc(rEdCloudModel_, edCloudModel_) ||
                    tryFocusDoc(rEdCloudApiKey_, edCloudApiKey_) ||
                    tryFocusDoc(rEdMarketQuery_, edMarketQuery_)) {
                    return 0;
                }
            }
            return 0;
        }

        case WM_APP_SETTINGS_ASYNC:
            drainAsyncMailbox();
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            renderToDC(dc);
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_PRINTCLIENT:
            renderToDC(reinterpret_cast<HDC>(wParam));
            return 0;

        case WM_DESTROY:
            if (modelMgr_) modelMgr_->setProgressObserver(nullptr);
            if (mailbox_) {
                mailbox_->cancelled.store(true, std::memory_order_release);
                mailbox_->hwnd.store(nullptr, std::memory_order_release);
                mailbox_.reset();
            }
            destroyEditControls();
            hwnd_ = nullptr;
            releaseRenderTarget();
            if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
            if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
