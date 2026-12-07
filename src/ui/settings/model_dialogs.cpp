#include "ui/settings/model_dialogs.h"
#include "common/utf8.h"

#include <algorithm>

namespace hoverdict {

namespace {

enum ManAct : int {
    MAN_BROWSE_MODEL = 1,
    MAN_BROWSE_MMPROJ,
    MAN_ROLE_SEG,
    MAN_TOGGLE_MT,
    MAN_CANCEL,
    MAN_SUBMIT
};

enum DelAct : int {
    DEL_CANCEL = 1,
    DEL_UNLINK,
    DEL_DISK
};

} // namespace

// =============================================================================
// AddManualModelDialog
// =============================================================================

bool AddManualModelDialog::show(HINSTANCE hInst,
                                HWND owner,
                                bool dark,
                                SubmitCallback onSubmit,
                                ClosedCallback onClosed) {
    onSubmit_ = std::move(onSubmit);
    onClosed_ = std::move(onClosed);
    roleIdx_ = 0;
    dedicatedMt_ = false;
    errorText_.clear();
    return createModalWindow(hInst, owner,
                             L"HoverDict_AddManualDlg",
                             L"Add Local GGUF Model",
                             520.0f, 366.0f, dark);
}

void AddManualModelDialog::onCreateControls() {
    edName_       = makeEdit(4501, 0, L"Display name (optional)");
    edModelPath_  = makeEdit(4502, 0, L"Path to .gguf model file");
    edMmprojPath_ = makeEdit(4503, 0, L"Optional path to mmproj .gguf for Vision");
}

void AddManualModelDialog::onDestroyControls() {
    cleanupEditSubclasses({ edName_, edModelPath_, edMmprojPath_ });
    edName_ = edModelPath_ = edMmprojPath_ = nullptr;
}

void AddManualModelDialog::onComputeLayout() {
    if (!hwnd_) return;
    UINT dpi = GetDpiForWindow(hwnd_);
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi ? dpi : 96) / 96.0f);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;

    targets_.clear();
    auto addT = [&](int k, const RectF& r, int idx = -1) { targets_.push_back({ k, idx, r }); };

    const float mx = 20.0f;
    const float iw = clientW_ - 40.0f;
    float y = 32.0f;

    rEdName_ = { mx, y, mx + iw, y + 30.0f };
    y += 30.0f + 26.0f;

    float brW = 86.0f;
    rEdModelPath_ = { mx, y, mx + iw - brW - 8.0f, y + 30.0f };
    addT(MAN_BROWSE_MODEL, { mx + iw - brW, y, mx + iw, y + 30.0f });
    y += 30.0f + 26.0f;

    rEdMmprojPath_ = { mx, y, mx + iw - brW - 8.0f, y + 30.0f };
    addT(MAN_BROWSE_MMPROJ, { mx + iw - brW, y, mx + iw, y + 30.0f });
    y += 30.0f + 16.0f;

    float segH = 30.0f;
    float sw = (iw - 6.0f) * 0.5f;
    addT(MAN_ROLE_SEG, { mx + 3.0f, y + 3.0f, mx + 3.0f + sw, y + segH - 3.0f }, 0);
    addT(MAN_ROLE_SEG, { mx + 3.0f + sw, y + 3.0f, mx + iw - 3.0f, y + segH - 3.0f }, 1);
    y += segH + 12.0f;

    addT(MAN_TOGGLE_MT, { mx, y, mx + iw, y + 26.0f });

    float footTop = clientH_ - kModalDlgFooterH;
    float btnY = footTop + (kModalDlgFooterH - 32.0f) * 0.5f;
    addT(MAN_SUBMIT, { clientW_ - mx - 112.0f, btnY, clientW_ - mx, btnY + 32.0f });
    addT(MAN_CANCEL, { clientW_ - mx - 112.0f - 10.0f - 82.0f, btnY, clientW_ - mx - 112.0f - 10.0f, btnY + 32.0f });
}

void AddManualModelDialog::onPositionEdits() {
    ensureEditFont();
    placeEdit(edName_, rEdName_, true, true);
    placeEdit(edModelPath_, rEdModelPath_, true, true);
    placeEdit(edMmprojPath_, rEdMmprojPath_, true, true);
}

void AddManualModelDialog::onRender(const ui::UiPainter& p) {
    p.drawInputFrame(rEdName_, edName_, L"Display Name (optional)");
    p.drawInputFrame(rEdModelPath_, edModelPath_, L"Model GGUF File *");
    p.drawInputFrame(rEdMmprojPath_, edMmprojPath_, L"Vision Projector (mmproj.gguf, optional for VLM)");

    p.drawSegmented(collectSegments(MAN_ROLE_SEG, 2), roleIdx_, { L"Vision + Translate (VLM)", L"Translator Only" });

    for (const auto& t : targets_) {
        if (t.kind == MAN_BROWSE_MODEL) p.drawSecondaryBtn(t.rect, L"Browse...", isTargetHovered(MAN_BROWSE_MODEL));
        else if (t.kind == MAN_BROWSE_MMPROJ) p.drawSecondaryBtn(t.rect, L"Browse...", isTargetHovered(MAN_BROWSE_MMPROJ));
        else if (t.kind == MAN_TOGGLE_MT) {
            p.drawToggle(t.rect, dedicatedMt_, isTargetHovered(MAN_TOGGLE_MT),
                         L"Dedicated MT prompt mode (for Hy-MT / TranslateGemma)");
        }
    }

    float footTop = clientH_ - kModalDlgFooterH;
    if (!errorText_.empty()) {
        p.drawText(errorText_, p.fmt.smallNoWrap.Get(),
                   D2D1::RectF(20.0f, footTop - 24.0f, clientW_ - 20.0f, footTop - 4.0f), p.br.danger.Get());
    }

    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);
    for (const auto& t : targets_) {
        if (t.kind == MAN_CANCEL) p.drawSecondaryBtn(t.rect, L"Cancel", isTargetHovered(MAN_CANCEL));
        else if (t.kind == MAN_SUBMIT) p.drawPrimaryBtn(t.rect, L"Add Model", isTargetHovered(MAN_SUBMIT));
    }
}

void AddManualModelDialog::submit() {
    std::string name = ui::getEditTextUtf8(edName_);
    std::string mp = ui::getEditTextUtf8(edModelPath_);
    std::string mm = ui::getEditTextUtf8(edMmprojPath_);
    ModelRole role = (roleIdx_ == 1 || mm.empty()) ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate;

    std::string err;
    if (onSubmit_ && !onSubmit_(name, mp, mm, role, dedicatedMt_, err)) {
        errorText_ = utf8ToWide(err);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    close();
}

void AddManualModelDialog::onClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case MAN_BROWSE_MODEL: {
            std::string p = ui::browseForFile(hwnd_, L"GGUF Models (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0",
                                              L"Select Local GGUF Model");
            if (!p.empty()) {
                ui::setEditTextUtf8(edModelPath_, p);
                if (ui::getEditTextUtf8(edName_).empty()) {
                    size_t sl = p.find_last_of("\\/");
                    std::string fn = (sl == std::string::npos) ? p : p.substr(sl + 1);
                    size_t dot = fn.find_last_of('.');
                    if (dot != std::string::npos) fn.resize(dot);
                    ui::setEditTextUtf8(edName_, fn);
                    if (isDedicatedMtModelName(fn)) {
                        roleIdx_ = 1;
                        dedicatedMt_ = true;
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                }
            }
            break;
        }
        case MAN_BROWSE_MMPROJ: {
            std::string p = ui::browseForFile(hwnd_, L"Vision Projector GGUF (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0",
                                              L"Select mmproj Vision File");
            if (!p.empty()) {
                ui::setEditTextUtf8(edMmprojPath_, p);
                roleIdx_ = 0;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }
        case MAN_ROLE_SEG:
            roleIdx_ = (ct.index == 1) ? 1 : 0;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case MAN_TOGGLE_MT:
            dedicatedMt_ = !dedicatedMt_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case MAN_CANCEL:
            close();
            break;
        case MAN_SUBMIT:
            submit();
            break;
        default:
            break;
    }
}

bool AddManualModelDialog::onClickEditFrame(float x, float y) {
    auto tryF = [&](const RectF& r, HWND e) -> bool {
        if (!r.empty() && e && IsWindowVisible(e) && r.contains(x, y)) { SetFocus(e); return true; }
        return false;
    };
    return tryF(rEdName_, edName_) || tryF(rEdModelPath_, edModelPath_) || tryF(rEdMmprojPath_, edMmprojPath_);
}

void AddManualModelDialog::onEditEnter(HWND) { submit(); }

void AddManualModelDialog::onDialogClosed() {
    if (onClosed_) { auto cb = std::move(onClosed_); cb(); }
}

// =============================================================================
// ConfirmDeleteDialog
// =============================================================================

bool ConfirmDeleteDialog::show(HINSTANCE hInst,
                               HWND owner,
                               bool dark,
                               const InstalledModel& model,
                               ConfirmCallback onConfirm,
                               ClosedCallback onClosed) {
    model_ = model;
    onConfirm_ = std::move(onConfirm);
    onClosed_ = std::move(onClosed);
    errorText_.clear();
    return createModalWindow(hInst, owner,
                             L"HoverDict_ConfirmDeleteDlg",
                             L"Delete Model",
                             460.0f, 204.0f, dark);
}

void ConfirmDeleteDialog::onCreateControls() {}
void ConfirmDeleteDialog::onDestroyControls() {}
void ConfirmDeleteDialog::onPositionEdits() {}

void ConfirmDeleteDialog::onComputeLayout() {
    if (!hwnd_) return;
    UINT dpi = GetDpiForWindow(hwnd_);
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi ? dpi : 96) / 96.0f);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;

    targets_.clear();
    auto addT = [&](int k, const RectF& r) { targets_.push_back({ k, -1, r }); };

    const float mx = 20.0f;
    float footTop = clientH_ - kModalDlgFooterH;
    float btnY = footTop + (kModalDlgFooterH - 32.0f) * 0.5f;

    if (model_.source == "manual") {
        addT(DEL_DISK,   { clientW_ - mx - 124.0f, btnY, clientW_ - mx, btnY + 32.0f });
        addT(DEL_UNLINK, { clientW_ - mx - 124.0f - 8.0f - 114.0f, btnY, clientW_ - mx - 124.0f - 8.0f, btnY + 32.0f });
        addT(DEL_CANCEL, { mx, btnY, mx + 82.0f, btnY + 32.0f });
    } else {
        addT(DEL_DISK,   { clientW_ - mx - 128.0f, btnY, clientW_ - mx, btnY + 32.0f });
        addT(DEL_CANCEL, { clientW_ - mx - 128.0f - 10.0f - 82.0f, btnY, clientW_ - mx - 128.0f - 10.0f, btnY + 32.0f });
    }
}

void ConfirmDeleteDialog::onRender(const ui::UiPainter& p) {
    const float mx = 20.0f;
    const float iw = clientW_ - 40.0f;
    std::wstring msg = L"Remove \"" + utf8ToWide(model_.displayName) + L"\"? "
                       L"Deleting its GGUF files from disk will free " +
                       utf8ToWide(formatBytesHuman(model_.totalBytes)) + L".";
    p.drawText(msg, p.fmt.bodyWrap.Get(), D2D1::RectF(mx, 20.0f, mx + iw, 82.0f), p.br.primary.Get());
    p.drawText(utf8ToWide(model_.modelPath), p.fmt.smallNoWrap.Get(),
               D2D1::RectF(mx, 88.0f, mx + iw, 108.0f), p.br.muted.Get());

    if (!errorText_.empty()) {
        p.drawText(errorText_, p.fmt.smallNoWrap.Get(),
                   D2D1::RectF(mx, 114.0f, mx + iw, 136.0f), p.br.danger.Get());
    }

    float footTop = clientH_ - kModalDlgFooterH;
    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);
    for (const auto& t : targets_) {
        if (t.kind == DEL_DISK) p.drawSecondaryBtn(t.rect, L"Delete Files", isTargetHovered(DEL_DISK), true, true);
        else if (t.kind == DEL_UNLINK) p.drawSecondaryBtn(t.rect, L"Unlink Only", isTargetHovered(DEL_UNLINK));
        else if (t.kind == DEL_CANCEL) p.drawSecondaryBtn(t.rect, L"Cancel", isTargetHovered(DEL_CANCEL));
    }
}

void ConfirmDeleteDialog::onClickTarget(const ClickTarget& ct) {
    if (ct.kind == DEL_CANCEL) { close(); return; }
    bool delDisk = (ct.kind == DEL_DISK);
    std::string err;
    if (onConfirm_ && !onConfirm_(delDisk, err)) {
        errorText_ = utf8ToWide(err);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    close();
}

void ConfirmDeleteDialog::onDialogClosed() {
    if (onClosed_) { auto cb = std::move(onClosed_); cb(); }
}

} // namespace hoverdict
