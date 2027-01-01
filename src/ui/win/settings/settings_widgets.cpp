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
    // Created hidden (no WS_VISIBLE): unfocused/scrolling fields render directly in Direct2D
    // and materialize as a live Win32 EDIT child HWND only while actively focused.
    HWND h = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_CLIPSIBLINGS | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
        0, 0, 100, 22,
        parent_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    if (h) {
        EditSlot slot{};
        slot.hwnd = h;
        slot.known = true;
        slot.visible = false;
        if (cue && *cue) {
            slot.cue = cue;
            SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue));
        }
        edits_.push_back(std::move(slot));
        SetWindowSubclass(h, subProc, 1, reinterpret_cast<DWORD_PTR>(this));
    }
    return h;
}

void NativeEditHost::setCue(HWND h, const std::wstring& cue) const {
    if (!h) return;
    if (EditSlot* slot = findSlot(h)) slot->cue = cue;
    SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue.c_str()));
}

NativeEditHost::EditSlot* NativeEditHost::findSlot(HWND h) const {
    if (!h) return nullptr;
    for (auto& e : edits_) {
        if (e.hwnd == h) return &e;
    }
    return nullptr;
}

void NativeEditHost::computeChildPixels(const EditSlot& slot, int& outX, int& outY, int& outW, int& outH) const {
    const float sc = std::max(0.5f, slot.dpiScale);
    const int topPx = static_cast<int>(std::round(slot.viewRect.top * sc));
    const int hPx = static_cast<int>(std::round(slot.viewRect.height() * sc));
    outY = topPx + (hPx - editHeightPx_) / 2;
    outX = static_cast<int>(std::round((slot.viewRect.left + 10.0f) * sc));
    outW = std::max(24, static_cast<int>(std::round((slot.viewRect.width() - 10.0f - slot.rightReserve) * sc)));
    outH = editHeightPx_;
}

void NativeEditHost::hideSlotHwnd(EditSlot& slot, bool useBatch) const {
    if (!slot.hwnd) return;
    if (!slot.known || slot.visible || IsWindowVisible(slot.hwnd) != FALSE) {
        constexpr UINT hideFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW;
        if (useBatch && hdwp_) {
            hdwp_ = DeferWindowPos(hdwp_, slot.hwnd, nullptr, 0, 0, 0, 0, hideFlags);
            if (!hdwp_) SetWindowPos(slot.hwnd, nullptr, 0, 0, 0, 0, hideFlags);
        } else {
            SetWindowPos(slot.hwnd, nullptr, 0, 0, 0, 0, hideFlags);
        }
    }
    slot.visible = false;
    slot.known = true;
}

void NativeEditHost::materializeSlot(EditSlot& slot) const {
    if (!slot.hwnd || !slot.logicalVisible || !slot.enabled) return;
    int ex = 0, ey = 0, ew = 0, eh = 0;
    computeChildPixels(slot, ex, ey, ew, eh);
    const bool needShow = !slot.known || !slot.visible || IsWindowVisible(slot.hwnd) == FALSE;
    if (!needShow && slot.x == ex && slot.y == ey && slot.w == ew && slot.h == eh) return;
    const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | (needShow ? SWP_SHOWWINDOW : 0);
    SetWindowPos(slot.hwnd, nullptr, ex, ey, ew, eh, flags);
    slot.x = ex;
    slot.y = ey;
    slot.w = ew;
    slot.h = eh;
    slot.visible = true;
    slot.known = true;
}

void NativeEditHost::updateTheme(bool dark) {
    const auto pal = ui::getPalette(dark);
    if (bgBrush_) { DeleteObject(bgBrush_); bgBrush_ = nullptr; }
    if (disabledBgBrush_) { DeleteObject(disabledBgBrush_); disabledBgBrush_ = nullptr; }
    bgBrush_ = CreateSolidBrush(pal.inputBgRef);
    disabledBgBrush_ = CreateSolidBrush(pal.inputBgDisabledRef);
    for (const auto& e : edits_) {
        if (e.hwnd && e.visible) InvalidateRect(e.hwnd, nullptr, TRUE);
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
    EditSlot* slot = findSlot(h);
    if (!h || !slot) return;

    if (!slot->known || slot->enabled != enabled) {
        EnableWindow(h, enabled ? TRUE : FALSE);
        slot->enabled = enabled;
    }

    slot->logicalVisible = visible && !frameDoc.empty();
    slot->dpiScale = std::max(0.5f, dpiScale);
    slot->rightReserve = rightReserve;
    slot->clipTop = clipTop;
    slot->clipBot = clipBot;
    slot->viewRect = slot->logicalVisible
        ? RectF{ frameDoc.left, frameDoc.top - scrollY, frameDoc.right, frameDoc.bottom - scrollY }
        : RectF{};

    const bool fullyInView = slot->logicalVisible &&
                             slot->viewRect.top >= clipTop &&
                             slot->viewRect.bottom <= clipBot;
    const bool isFocused = (GetFocus() == h);
    const bool wantHwndVis = isFocused && enabled && fullyInView;

    if (!wantHwndVis) {
        if (isFocused && parent_) {
            SetFocus(parent_);
        }
        hideSlotHwnd(*slot, true);
        return;
    }

    int ex = 0, ey = 0, ew = 0, eh = 0;
    computeChildPixels(*slot, ex, ey, ew, eh);
    if (slot->known && slot->visible &&
        slot->x == ex && slot->y == ey && slot->w == ew && slot->h == eh) {
        return;
    }

    const bool needShow = !slot->known || !slot->visible || IsWindowVisible(h) == FALSE;
    const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | (needShow ? SWP_SHOWWINDOW : 0);
    if (hdwp_) {
        hdwp_ = DeferWindowPos(hdwp_, h, nullptr, ex, ey, ew, eh, flags);
        if (!hdwp_) SetWindowPos(h, nullptr, ex, ey, ew, eh, flags);
    } else {
        SetWindowPos(h, nullptr, ex, ey, ew, eh, flags);
    }
    slot->x = ex;
    slot->y = ey;
    slot->w = ew;
    slot->h = eh;
    slot->visible = true;
    slot->known = true;
}

bool NativeEditHost::isFieldVisible(HWND h) const {
    const EditSlot* slot = findSlot(h);
    if (!slot || !slot->logicalVisible || slot->viewRect.empty()) return false;
    const float top = std::max(slot->viewRect.top, slot->clipTop);
    const float bot = std::min(slot->viewRect.bottom, slot->clipBot);
    return bot > top + 2.0f;
}

HWND NativeEditHost::hitTestClientPx(int mxPx, int myPx) const {
    for (const auto& slot : edits_) {
        if (!slot.hwnd || !slot.logicalVisible || !slot.enabled || slot.viewRect.empty()) continue;
        const float xDip = static_cast<float>(mxPx) / slot.dpiScale;
        const float yDip = static_cast<float>(myPx) / slot.dpiScale;
        if (yDip < slot.clipTop || yDip > slot.clipBot) continue;
        if (slot.viewRect.contains(xDip, yDip)) return slot.hwnd;
    }
    return nullptr;
}

bool NativeEditHost::handleMouseDownClientPx(int mxPx, int myPx, UINT mouseMsg, WPARAM wParam) const {
    HWND hitHwnd = hitTestClientPx(mxPx, myPx);
    EditSlot* slot = findSlot(hitHwnd);
    if (!slot) return false;
    if (cb_.onInteraction) cb_.onInteraction();

    const bool fullyInView = (slot->viewRect.top >= slot->clipTop && slot->viewRect.bottom <= slot->clipBot);
    if (!fullyInView) return false;

    materializeSlot(*slot);
    if (GetFocus() != slot->hwnd) SetFocus(slot->hwnd);
    if (parent_) {
        RedrawWindow(parent_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOCHILDREN);
    }
    if (mouseMsg == WM_LBUTTONDOWN || mouseMsg == WM_RBUTTONDOWN) {
        const int lx = std::clamp(mxPx - slot->x, 1, std::max(1, slot->w - 2));
        const int ly = std::clamp(myPx - slot->y, 1, std::max(1, slot->h - 2));
        SendMessageW(slot->hwnd, mouseMsg, wParam, MAKELPARAM(lx, ly));
    }
    return true;
}

bool NativeEditHost::focus(HWND h, bool selectAll) const {
    EditSlot* slot = findSlot(h);
    if (!slot || !slot->logicalVisible || !slot->enabled) return false;
    if (slot->viewRect.top < slot->clipTop || slot->viewRect.bottom > slot->clipBot) return false;
    materializeSlot(*slot);
    if (GetFocus() != slot->hwnd) SetFocus(slot->hwnd);
    if (selectAll) SendMessageW(slot->hwnd, EM_SETSEL, 0, -1);
    if (parent_) InvalidateRect(parent_, nullptr, FALSE);
    return true;
}

bool NativeEditHost::focusAt(std::initializer_list<std::pair<RectF, HWND>> fields, float x, float yDoc) const {
    for (const auto& kv : fields) {
        if (!kv.first.empty() && kv.second && kv.first.contains(x, yDoc)) {
            if (focus(kv.second, false)) return true;
        }
    }
    return false;
}

void NativeEditHost::blurActive() const {
    if (!parent_) return;
    HWND fg = GetFocus();
    if (fg && findSlot(fg)) {
        SetFocus(parent_);
    }
}

bool NativeEditHost::hasFocusedEdit() const {
    HWND fg = GetFocus();
    return fg != nullptr && findSlot(fg) != nullptr;
}

void NativeEditHost::cycleTabFocus(HWND currentHwnd, bool reverse) const {
    if (edits_.empty()) return;
    int curIdx = -1;
    for (size_t i = 0; i < edits_.size(); ++i) {
        if (edits_[i].hwnd == currentHwnd) { curIdx = static_cast<int>(i); break; }
    }
    const int n = static_cast<int>(edits_.size());
    const int step = reverse ? -1 : 1;
    for (int k = 1; k <= n; ++k) {
        const int idx = ((curIdx < 0 ? (reverse ? 0 : -1) : curIdx) + k * step % n + n) % n;
        const auto& cand = edits_[static_cast<size_t>(idx)];
        if (cand.hwnd && cand.logicalVisible && cand.enabled &&
            cand.viewRect.top >= cand.clipTop && cand.viewRect.bottom <= cand.clipBot) {
            focus(cand.hwnd, true);
            return;
        }
    }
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
    if (msg == EM_GETCUEBANNER && self) {
        if (const EditSlot* slot = self->findSlot(hwnd)) {
            auto* dst = reinterpret_cast<wchar_t*>(wParam);
            const size_t cap = (lParam > 0) ? static_cast<size_t>(lParam) : 0;
            if (dst && cap > 0) {
                const size_t n = std::min(slot->cue.size(), cap - 1);
                std::copy_n(slot->cue.data(), n, dst);
                dst[n] = L'\0';
                return TRUE;
            }
            return FALSE;
        }
    }
    if (msg == WM_KEYDOWN) {
        if (wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
        if (wParam == VK_TAB && self) {
            self->cycleTabFocus(hwnd, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            return 0;
        }
        if (wParam == VK_ESCAPE && self && self->cb_.onEscape) {
            self->cb_.onEscape();
            return 0;
        }
        if (wParam == VK_RETURN && self) {
            if (self->cb_.onEnter) self->cb_.onEnter(hwnd);
            return 0;
        }
    }
    if (msg == WM_CHAR && (wParam == L'\t' || wParam == L'\r' || wParam == L'\x1B' || wParam == 1)) {
        return 0;
    }
    if (msg == WM_LBUTTONDOWN && self && self->cb_.onInteraction) {
        self->cb_.onInteraction();
    }
    if (msg == WM_SETFOCUS && self) {
        if (self->cb_.onFocusChanged) self->cb_.onFocusChanged();
    }
    if (msg == WM_KILLFOCUS && self) {
        const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        if (EditSlot* slot = self->findSlot(hwnd)) {
            self->hideSlotHwnd(*slot, false);
        }
        if (self->cb_.onFocusChanged) self->cb_.onFocusChanged();
        return res;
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
