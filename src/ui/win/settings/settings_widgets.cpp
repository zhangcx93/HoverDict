#include "ui/win/settings/settings_widgets.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "platform/win/win32_window_utils.h"

#include <commctrl.h>
#include <algorithm>
#include <cmath>
#include <filesystem>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace settings_ui {

// =============================================================================
// NativeEditHost
// =============================================================================

void NativeEditHost::attach(HWND parent, HINSTANCE hInst, Callbacks cb) {
    parent_ = parent;
    hInst_ = hInst;
    cb_ = std::move(cb);
}

HWND NativeEditHost::createEdit(int id, DWORD extraStyle, const wchar_t* cue) {
    if (!parent_) return nullptr;
    HWND h = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_CLIPSIBLINGS | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
        0, 0, 100, 22,
        parent_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    if (h) {
        if (cue && *cue) {
            SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue));
        }
        SetWindowSubclass(h, subProc, 1, reinterpret_cast<DWORD_PTR>(this));
        edits_.push_back({ h });
    }
    return h;
}

void NativeEditHost::setCue(HWND h, const std::wstring& cue) const {
    if (h) SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue.c_str()));
}

void NativeEditHost::updateTheme(bool dark) {
    const auto pal = ui::getPalette(dark);
    if (bgBrush_) { DeleteObject(bgBrush_); bgBrush_ = nullptr; }
    if (disabledBgBrush_) { DeleteObject(disabledBgBrush_); disabledBgBrush_ = nullptr; }
    bgBrush_ = CreateSolidBrush(pal.inputBgRef);
    disabledBgBrush_ = CreateSolidBrush(pal.inputBgDisabledRef);
    for (const auto& e : edits_) {
        if (e.hwnd) InvalidateRect(e.hwnd, nullptr, TRUE);
    }
}

LRESULT NativeEditHost::handleCtlColor(HDC hdc, HWND ctrl, bool dark) const {
    const auto pal = ui::getPalette(dark);
    bool en = (!ctrl || IsWindowEnabled(ctrl));
    SetTextColor(hdc, en ? pal.inputFgRef : pal.inputFgDisabledRef);
    SetBkColor(hdc, en ? pal.inputBgRef : pal.inputBgDisabledRef);
    HBRUSH br = en ? bgBrush_ : disabledBgBrush_;
    return reinterpret_cast<LRESULT>(br ? br : GetStockObject(BLACK_BRUSH));
}

void NativeEditHost::ensureFont(float dpiScale, UiLang uiLang) {
    if (!parent_) return;
    if (font_ && std::fabs(fontDpi_ - dpiScale) <= 0.01f && fontLang_ == uiLang) return;

    int fontPx = -static_cast<int>(std::round(13.0f * dpiScale));
    HFONT newFont = CreateFontW(fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                ui::preferredEditFontForUiLang(uiLang));
    if (!newFont) return;

    for (auto& e : edits_) {
        if (e.hwnd) SendMessageW(e.hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(newFont), FALSE);
        e.known = false;
    }
    if (font_) DeleteObject(font_);
    font_ = newFont;
    fontDpi_ = dpiScale;
    fontLang_ = uiLang;

    HDC dc = GetDC(parent_);
    HGDIOBJ old = SelectObject(dc, font_);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(parent_, dc);
    editHeightPx_ = std::max(16, static_cast<int>(tm.tmHeight + 2));
}

void NativeEditHost::beginBatch() const {
    if (!hdwp_ && !edits_.empty()) {
        hdwp_ = BeginDeferWindowPos(static_cast<int>(edits_.size()));
    }
}

void NativeEditHost::endBatch() const {
    if (hdwp_) {
        EndDeferWindowPos(hdwp_);
        hdwp_ = nullptr;
    }
}

void NativeEditHost::place(HWND h,
                           const RectF& frameDoc,
                           float dpiScale,
                           bool visible,
                           bool enabled,
                           float rightReserve,
                           float scrollY,
                           float clipTop,
                           float clipBot) const {
    if (!h) return;
    EditSlot* slot = nullptr;
    for (auto& e : edits_) {
        if (e.hwnd == h) { slot = &e; break; }
    }

    if (!slot || !slot->known || slot->enabled != enabled) {
        EnableWindow(h, enabled ? TRUE : FALSE);
        if (slot) slot->enabled = enabled;
    }

    bool wantVis = visible && !frameDoc.empty();
    RectF fv{};
    if (wantVis) {
        fv = { frameDoc.left, frameDoc.top - scrollY, frameDoc.right, frameDoc.bottom - scrollY };
        if (fv.top < clipTop || fv.bottom > clipBot) {
            wantVis = false;
        }
    }

    if (!wantVis) {
        if (!slot || !slot->known || slot->visible) {
            constexpr UINT hideFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW;
            if (hdwp_) {
                hdwp_ = DeferWindowPos(hdwp_, h, nullptr, 0, 0, 0, 0, hideFlags);
                if (!hdwp_) ShowWindow(h, SW_HIDE);
            } else {
                ShowWindow(h, SW_HIDE);
            }
            if (slot) { slot->visible = false; slot->known = true; }
        }
        return;
    }

    const int topPx = static_cast<int>(std::round(fv.top * dpiScale));
    const int hPx = static_cast<int>(std::round(fv.height() * dpiScale));
    const int ey = topPx + (hPx - editHeightPx_) / 2;
    const int ex = static_cast<int>(std::round((fv.left + 10.0f) * dpiScale));
    const int ew = std::max(24, static_cast<int>(std::round((fv.width() - 10.0f - rightReserve) * dpiScale)));
    const int eh = editHeightPx_;

    if (slot && slot->known && slot->visible &&
        slot->x == ex && slot->y == ey && slot->w == ew && slot->h == eh) {
        return;
    }

    const bool needShow = !slot || !slot->known || !slot->visible;
    const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | (needShow ? SWP_SHOWWINDOW : 0);
    if (hdwp_) {
        hdwp_ = DeferWindowPos(hdwp_, h, nullptr, ex, ey, ew, eh, flags);
        if (!hdwp_) SetWindowPos(h, nullptr, ex, ey, ew, eh, flags);
    } else {
        SetWindowPos(h, nullptr, ex, ey, ew, eh, flags);
    }
    if (slot) {
        slot->x = ex;
        slot->y = ey;
        slot->w = ew;
        slot->h = eh;
        slot->visible = true;
        slot->known = true;
    }
}

bool NativeEditHost::focusAt(std::initializer_list<std::pair<RectF, HWND>> fields, float x, float yDoc) const {
    for (const auto& kv : fields) {
        if (!kv.first.empty() && kv.second && IsWindowVisible(kv.second) &&
            IsWindowEnabled(kv.second) && kv.first.contains(x, yDoc)) {
            SetFocus(kv.second);
            return true;
        }
    }
    return false;
}

void NativeEditHost::destroyEdits() {
    endBatch();
    for (const auto& e : edits_) {
        if (e.hwnd) RemoveWindowSubclass(e.hwnd, subProc, 1);
    }
    edits_.clear();
    parent_ = nullptr;
}

void NativeEditHost::resetResources() {
    if (font_) { DeleteObject(font_); font_ = nullptr; fontDpi_ = 0.0f; }
    if (bgBrush_) { DeleteObject(bgBrush_); bgBrush_ = nullptr; }
    if (disabledBgBrush_) { DeleteObject(disabledBgBrush_); disabledBgBrush_ = nullptr; }
}

LRESULT CALLBACK NativeEditHost::subProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                         UINT_PTR, DWORD_PTR refData) {
    auto* self = reinterpret_cast<NativeEditHost*>(refData);
    if (msg == WM_KEYDOWN && wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE && self && self->cb_.onEscape) {
        self->cb_.onEscape();
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_RETURN && self && self->cb_.onEnter) {
        self->cb_.onEnter(hwnd);
        return 0;
    }
    if (msg == WM_LBUTTONDOWN && self && self->cb_.onInteraction) {
        self->cb_.onInteraction();
    }
    if ((msg == WM_SETFOCUS || msg == WM_KILLFOCUS) && self && self->cb_.onFocusChanged) {
        self->cb_.onFocusChanged();
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

// =============================================================================
// Background-worker-only disk scan gateways
// =============================================================================

InstalledModelScanResult scanModelsOnWorker(ModelManager* mgr, bool queryFreeDisk) {
    InstalledModelScanResult out;
    if (!mgr) return out;
    out.models = mgr->scanInstalledModels();
    out.totalStorageBytes = mgr->totalManagedStorageBytes(out.models);
    if (queryFreeDisk) {
        ULARGE_INTEGER avail{};
        std::wstring dir = mgr->modelsDir();
        if ((!dir.empty() && GetDiskFreeSpaceExW(dir.c_str(), &avail, nullptr, nullptr)) ||
            GetDiskFreeSpaceExW(utf8ToWide(getExeDirUtf8()).c_str(), &avail, nullptr, nullptr)) {
            out.freeDiskBytes = avail.QuadPart;
        }
    }
    return out;
}

InstalledDictScanResult scanInstalledDictsOnWorker(DictDownloader* downloader,
                                                   const std::vector<OfficialDictSpec>& catalog,
                                                   const std::vector<std::string>& existingDictPaths) {
    namespace fs = std::filesystem;
    InstalledDictScanResult out;

    std::vector<std::string> normExisting;
    normExisting.reserve(existingDictPaths.size());
    for (const auto& d : existingDictPaths) {
        std::string dn = toLowerAscii(d);
        std::replace(dn.begin(), dn.end(), '\\', '/');
        normExisting.push_back(std::move(dn));
    }

    std::string ecdictPath, cedictPath;
    std::unordered_map<std::string, std::string> mdxByFilenameLow;
    std::unordered_map<std::string, std::string> freeDictIfoById;
    if (downloader) {
        std::error_code ec;
        fs::path base = fsPathFromWide(downloader->dictsDir());
        if (fs::exists(base, ec) && fs::is_directory(base, ec)) {
            for (auto it = fs::directory_iterator(base, ec); !ec && it != fs::directory_iterator(); ++it) {
                const fs::path entryPath = it->path();
                const std::string nameLow = toLowerAscii(pathToUtf8(entryPath.filename()));
                if (it->is_regular_file(ec)) {
                    if (nameLow == "ecdict.hdict" && it->file_size(ec) > 1024) {
                        ecdictPath = toStoredPathUtf8(pathToWide(entryPath));
                    } else if (nameLow == "cedict.hdict" && it->file_size(ec) > 1024) {
                        cedictPath = toStoredPathUtf8(pathToWide(entryPath));
                    } else if (toLowerAscii(pathToUtf8(entryPath.extension())) == ".mdx" && it->file_size(ec) > 64) {
                        mdxByFilenameLow.emplace(nameLow, toStoredPathUtf8(pathToWide(entryPath)));
                    }
                } else if (it->is_directory(ec)) {
                    std::error_code subEc;
                    for (auto rit = fs::recursive_directory_iterator(entryPath, subEc);
                         !subEc && rit != fs::recursive_directory_iterator(); ++rit) {
                        if (rit->is_regular_file(subEc) &&
                            toLowerAscii(pathToUtf8(rit->path().extension())) == ".ifo") {
                            freeDictIfoById.emplace(nameLow, toStoredPathUtf8(pathToWide(rit->path())));
                            break;
                        }
                    }
                }
            }
        }
    }

    std::unordered_set<std::string> seenPathsLow;
    auto pushUniquePath = [&](const std::string& stored) {
        if (stored.empty()) return;
        std::string norm = stored;
        std::replace(norm.begin(), norm.end(), '\\', '/');
        std::string low = toLowerAscii(norm);
        if (seenPathsLow.insert(low).second) {
            out.installedPaths.push_back(std::move(norm));
        }
    };

    for (const auto& spec : catalog) {
        std::string foundPath;
        if (spec.kind == OfficialDictKind::EcdictCompact || spec.kind == OfficialDictKind::EcdictFull) {
            foundPath = ecdictPath;
        } else if (spec.kind == OfficialDictKind::CcCedictGzip) {
            foundPath = cedictPath;
        } else if (spec.kind == OfficialDictKind::FreeDictTarXz) {
            auto fit = freeDictIfoById.find(toLowerAscii(spec.id));
            if (fit != freeDictIfoById.end()) foundPath = fit->second;
        } else if (spec.kind == OfficialDictKind::MdxZip) {
            std::string fnLow = toLowerAscii(pathToUtf8(fsPathFromUtf8(spec.installedHintRelPath).filename()));
            if (fnLow.empty()) fnLow = toLowerAscii(spec.id + ".mdx");
            auto mit = mdxByFilenameLow.find(fnLow);
            if (mit != mdxByFilenameLow.end()) foundPath = mit->second;
        }

        bool inst = !foundPath.empty();
        if (inst) {
            pushUniquePath(foundPath);
        } else {
            std::string hintLow = toLowerAscii(spec.installedHintRelPath);
            if (!hintLow.empty()) {
                for (const auto& dn : normExisting) {
                    if (dn.find(hintLow) != std::string::npos) { inst = true; break; }
                }
            }
        }
        if (inst) out.installedSpecIds.insert(spec.id);
    }
    return out;
}

std::unordered_map<std::string, uint64_t> statDictFileSizesOnWorker(const std::vector<std::string>& paths) {
    std::unordered_map<std::string, uint64_t> sizes;
    sizes.reserve(paths.size());
    for (const auto& p : paths) {
        std::string norm = p;
        std::replace(norm.begin(), norm.end(), '\\', '/');
        sizes[toLowerAscii(norm)] = getFileSize64W(resolvePathW(p));
    }
    return sizes;
}

} // namespace settings_ui
} // namespace hoverdict
