#include "ui/settings/native_modal_dialog.h"

#include <commctrl.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace hoverdict {

NativeModalDialogBase::~NativeModalDialogBase() {
    close();
}

void NativeModalDialogBase::close() {
    if (hwnd_) {
        HWND owner = owner_;
        if (ownerDisabled_ && owner && IsWindow(owner)) {
            EnableWindow(owner, TRUE);
            ownerDisabled_ = false;
        }
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
        if (owner && IsWindow(owner)) {
            SetForegroundWindow(owner);
        }
    } else if (ownerDisabled_ && owner_ && IsWindow(owner_)) {
        EnableWindow(owner_, TRUE);
        ownerDisabled_ = false;
    }
    surface_.releaseTargetOnly();
    appIcons_.reset();
    if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    if (editDisabledBgBrush_) { DeleteObject(editDisabledBgBrush_); editDisabledBgBrush_ = nullptr; }
}

void NativeModalDialogBase::updateThemeVisuals() {
    const auto pal = ui::getPalette(dark_);
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    if (editDisabledBgBrush_) { DeleteObject(editDisabledBgBrush_); editDisabledBgBrush_ = nullptr; }
    editBgBrush_ = CreateSolidBrush(pal.inputBgRef);
    editDisabledBgBrush_ = CreateSolidBrush(pal.inputBgDisabledRef);
    if (hwnd_) {
        ui::applyWindowTheme(hwnd_, dark_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool NativeModalDialogBase::createModalWindow(HINSTANCE hInst,
                                              HWND owner,
                                              const wchar_t* className,
                                              const wchar_t* title,
                                              float widthDip,
                                              float heightDip,
                                              bool dark,
                                              UiLang uiLang) {
    if (hwnd_) {
        SetForegroundWindow(hwnd_);
        return true;
    }
    hInst_ = hInst;
    owner_ = owner;
    dark_ = dark;
    dialogUiLang_ = uiLang;
    hoveredTargetIdx_ = -1;

    if (!surface_.init(dialogUiLang_)) return false;
    surface_.setUiLanguage(dialogUiLang_);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = className;
    applyAppIconToWndClass(wc, hInst_);
    RegisterClassExW(&wc);

    UINT dpi = (owner && IsWindow(owner)) ? GetDpiForWindow(owner) : GetDpiForSystem();
    if (dpi < 96) dpi = 96;
    dpiScale_ = static_cast<float>(dpi) / 96.0f;

    int clientWPx = static_cast<int>(std::round(widthDip * dpiScale_));
    int clientHPx = static_cast<int>(std::round(heightDip * dpiScale_));

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    DWORD exStyle = WS_EX_DLGMODALFRAME;
    RECT wr{ 0, 0, clientWPx, clientHPx };
    AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpi);
    int winW = wr.right - wr.left;
    int winH = wr.bottom - wr.top;

    HMONITOR hMon = (owner && IsWindow(owner))
        ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - winW) / 2;
    int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - winH) / 2;
    if (owner && IsWindow(owner)) {
        RECT orc{};
        if (GetWindowRect(owner, &orc)) {
            x = orc.left + ((orc.right - orc.left) - winW) / 2;
            y = orc.top + ((orc.bottom - orc.top) - winH) / 2;
        }
    }
    x = std::max<int>(mi.rcWork.left + 12, std::min<int>(mi.rcWork.right - winW - 12, x));
    y = std::max<int>(mi.rcWork.top + 12, std::min<int>(mi.rcWork.bottom - winH - 12, y));

    if (owner && IsWindow(owner) && IsWindowEnabled(owner)) {
        EnableWindow(owner, FALSE);
        ownerDisabled_ = true;
    }

    hwnd_ = CreateWindowExW(exStyle, className, title, style,
                            x, y, winW, winH,
                            owner, nullptr, hInst_, this);
    if (!hwnd_) {
        if (ownerDisabled_ && owner && IsWindow(owner)) {
            EnableWindow(owner, TRUE);
            ownerDisabled_ = false;
        }
        return false;
    }

    appIcons_.load(hInst_);
    appIcons_.applyTo(hwnd_);
    updateThemeVisuals();
    onComputeLayout();
    onPositionEdits();
    ShowWindow(hwnd_, SW_SHOW);
    InvalidateRect(hwnd_, nullptr, FALSE);
    SetForegroundWindow(hwnd_);
    return true;
}

HWND NativeModalDialogBase::makeEdit(int id, DWORD extraStyle, const wchar_t* cue) {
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
}

void NativeModalDialogBase::ensureEditFont() {
    if (!hwnd_) return;
    if (!editFont_ || std::fabs(editFontDpi_ - dpiScale_) > 0.01f || editFontLang_ != dialogUiLang_) {
        int fontPx = -static_cast<int>(std::round(13.0f * dpiScale_));
        HFONT newFont = CreateFontW(fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                    ui::preferredEditFontForUiLang(dialogUiLang_));
        if (newFont) {
            if (editFont_) DeleteObject(editFont_);
            editFont_ = newFont;
            editFontDpi_ = dpiScale_;
            editFontLang_ = dialogUiLang_;
            HDC dc = GetDC(hwnd_);
            HGDIOBJ old = SelectObject(dc, editFont_);
            TEXTMETRICW tm{};
            GetTextMetricsW(dc, &tm);
            SelectObject(dc, old);
            ReleaseDC(hwnd_, dc);
            editHeightPx_ = std::max(16, static_cast<int>(tm.tmHeight + 2));
        }
    }
}

void NativeModalDialogBase::placeEdit(HWND h, const RectF& frame, bool visible, bool enabled, float rightReserve) {
    if (!h) return;
    if (editFont_) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), FALSE);
    }
    EnableWindow(h, enabled ? TRUE : FALSE);
    if (!visible || frame.empty()) {
        ShowWindow(h, SW_HIDE);
        return;
    }
    int topPx = static_cast<int>(std::round(frame.top * dpiScale_));
    int hPx = static_cast<int>(std::round(frame.height() * dpiScale_));
    int ey = topPx + (hPx - editHeightPx_) / 2;
    int ex = static_cast<int>(std::round((frame.left + 10.0f) * dpiScale_));
    int ew = static_cast<int>(std::round((frame.width() - 10.0f - rightReserve) * dpiScale_));
    MoveWindow(h, ex, ey, std::max(24, ew), editHeightPx_, TRUE);
    ShowWindow(h, SW_SHOW);
}

void NativeModalDialogBase::cleanupEditSubclasses(const std::vector<HWND>& edits) {
    for (HWND e : edits) {
        if (e) RemoveWindowSubclass(e, editSubProc, 1);
    }
}

bool NativeModalDialogBase::isTargetHovered(int kind, int idx) const {
    if (hoveredTargetIdx_ < 0 || hoveredTargetIdx_ >= static_cast<int>(targets_.size())) return false;
    const auto& t = targets_[hoveredTargetIdx_];
    if (t.kind != kind) return false;
    if (idx >= 0 && t.index != idx) return false;
    return true;
}

std::vector<ui::SegmentItem> NativeModalDialogBase::collectSegments(int actionKind, int count) const {
    std::vector<ui::SegmentItem> items(static_cast<size_t>(count));
    for (const auto& t : targets_) {
        if (t.kind == actionKind && t.index >= 0 && t.index < count) {
            items[static_cast<size_t>(t.index)] = { t.rect, isTargetHovered(actionKind, t.index) };
        }
    }
    return items;
}

float NativeModalDialogBase::measureTextW(const std::wstring& s, ui::TextStyle style, float maxW) const {
    IDWriteFactory* dw = surface_.dwrite();
    IDWriteTextFormat* tf = surface_.formats().get(style);
    if (!dw || !tf || s.empty()) return 0.0f;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> tl;
    if (SUCCEEDED(dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), tf,
                                       std::max(1.0f, maxW), 40.0f, &tl)) && tl) {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        return std::ceil(tm.width);
    }
    return 0.0f;
}

float NativeModalDialogBase::measureBtnW(const std::wstring& s, float minW, float padX) const {
    return std::max(minW, std::ceil(measureTextW(s, ui::text::controlLabel(), 360.0f) + padX * 2.0f));
}

void NativeModalDialogBase::paintToDC(HDC dc) {
    if (!hwnd_ || !dc) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left;
    int hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0 || !surface_.beginDraw(wPx, hPx, dpiScale_)) return;

    const auto pal = ui::getPalette(dark_);
    surface_.rt()->Clear(pal.canvasBg);

    ui::UiBrushes br;
    br.init(surface_.rt(), pal, dark_);
    ui::UiPainter painter{ surface_.rt(), surface_.dwrite(), pal, surface_.formats(), br, dark_ };
    onRender(painter);
    surface_.endDrawAndBlit(dc, wPx, hPx);
}

LRESULT CALLBACK NativeModalDialogBase::editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                                    UINT_PTR, DWORD_PTR refData) {
    auto* self = reinterpret_cast<NativeModalDialogBase*>(refData);
    if (msg == WM_KEYDOWN && wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE && self) {
        self->close();
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_RETURN && self) {
        self->onEditEnter(hwnd);
        return 0;
    }
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
        if (self && self->hwnd_) InvalidateRect(self->hwnd_, nullptr, FALSE);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK NativeModalDialogBase::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    NativeModalDialogBase* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<NativeModalDialogBase*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<NativeModalDialogBase*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT NativeModalDialogBase::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            onCreateControls();
            appIcons_.load(hInst_);
    appIcons_.applyTo(hwnd_);
    updateThemeVisuals();
            onComputeLayout();
            onPositionEdits();
            return 0;

        case WM_SIZE:
            onComputeLayout();
            onPositionEdits();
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
            onComputeLayout();
            onPositionEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            HWND ctrl = reinterpret_cast<HWND>(lParam);
            const auto pal = ui::getPalette(dark_);
            bool en = (!ctrl || IsWindowEnabled(ctrl));
            SetTextColor(hdc, en ? pal.inputFgRef : pal.inputFgDisabledRef);
            SetBkColor(hdc, en ? pal.inputBgRef : pal.inputBgDisabledRef);
            HBRUSH br = en ? editBgBrush_ : editDisabledBgBrush_;
            return reinterpret_cast<LRESULT>(br ? br : GetStockObject(BLACK_BRUSH));
        }

        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE) {
                onEditChanged(reinterpret_cast<HWND>(lParam));
            }
            return 0;

        case WM_MOUSEWHEEL:
            onMouseWheel(GET_WHEEL_DELTA_WPARAM(wParam));
            return 0;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (!onEscapeKey()) close();
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            if (onOverlayMouseMove(x, y)) {
                if (hoveredTargetIdx_ != -1) {
                    hoveredTargetIdx_ = -1;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            int next = -1;
            for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                if (targets_[i].rect.contains(x, y)) { next = i; break; }
            }
            if (next != hoveredTargetIdx_) {
                hoveredTargetIdx_ = next;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, hoveredTargetIdx_ >= 0 ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_LBUTTONUP: {
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            if (onOverlayClick(x, y)) {
                return 0;
            }
            for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                if (targets_[i].rect.contains(x, y)) {
                    ClickTarget copy = targets_[i];
                    onClickTarget(copy);
                    return 0;
                }
            }
            onClickEditFrame(x, y);
            return 0;
        }

        case WM_APP_MODAL_DIALOG_ASYNC:
            onAsyncWake();
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            paintToDC(dc);
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_PRINTCLIENT:
            paintToDC(reinterpret_cast<HDC>(wParam));
            return 0;

        case WM_CLOSE:
            close();
            return 0;

        case WM_DESTROY: {
            if (ownerDisabled_ && owner_ && IsWindow(owner_)) {
                EnableWindow(owner_, TRUE);
                ownerDisabled_ = false;
            }
            onDestroyControls();
            hwnd_ = nullptr;
            surface_.releaseTargetOnly();
            appIcons_.reset();
            if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
            if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
            if (editDisabledBgBrush_) { DeleteObject(editDisabledBgBrush_); editDisabledBgBrush_ = nullptr; }
            onDialogClosed();
            return 0;
        }

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
