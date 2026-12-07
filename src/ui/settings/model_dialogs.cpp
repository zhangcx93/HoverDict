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
                                ClosedCallback onClosed,
                                UiLang uiLang) {
    onSubmit_ = std::move(onSubmit);
    onClosed_ = std::move(onClosed);
    uiLang_ = uiLang;
    roleIdx_ = 0;
    dedicatedMt_ = false;
    errorText_.clear();
    std::wstring dlgTitle = trW(uiLang_, StrId::DlgManualTitle);
    return createModalWindow(hInst, owner,
                             L"HoverDict_AddManualDlg",
                             dlgTitle.c_str(),
                             548.0f, 418.0f, dark, uiLang_);
}

void AddManualModelDialog::onCreateControls() {
    std::wstring c1 = trW(uiLang_, StrId::CueManualName);
    std::wstring c2 = trW(uiLang_, StrId::CueManualModelPath);
    std::wstring c3 = trW(uiLang_, StrId::CueManualMmprojPath);
    edName_       = makeEdit(4501, 0, c1.c_str());
    edModelPath_  = makeEdit(4502, 0, c2.c_str());
    edMmprojPath_ = makeEdit(4503, 0, c3.c_str());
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

    const float mx = 24.0f;
    ui::VStack page(mx, 20.0f, clientW_ - mx * 2.0f, 14.0f);
    float fieldH = ui::labeledFieldHeight(ui::kControlH);
    float brW = measureBtnW(trW(uiLang_, StrId::Browse), 88.0f, 16.0f);

    fName_ = ui::makeLabeledField(page.take(fieldH), ui::kControlH);
    rEdName_ = fName_.control;

    fModelPath_ = ui::makeLabeledField(page.take(fieldH), ui::kControlH);
    {
        ui::HStack row(fModelPath_.control, 10.0f);
        addT(MAN_BROWSE_MODEL, row.takeRight(brW, ui::kControlH));
        fModelPath_.control = row.takeRemaining(ui::kControlH);
        rEdModelPath_ = fModelPath_.control;
    }

    fMmprojPath_ = ui::makeLabeledField(page.take(fieldH), ui::kControlH);
    {
        ui::HStack row(fMmprojPath_.control, 10.0f);
        addT(MAN_BROWSE_MMPROJ, row.takeRight(brW, ui::kControlH));
        fMmprojPath_.control = row.takeRemaining(ui::kControlH);
        rEdMmprojPath_ = fMmprojPath_.control;
    }

    RectF segR = page.take(ui::kButtonLgH, 16.0f);
    auto seg = ui::layoutSegmented(segR, 2);
    addT(MAN_ROLE_SEG, seg.items[0], 0);
    addT(MAN_ROLE_SEG, seg.items[1], 1);

    addT(MAN_TOGGLE_MT, page.take(28.0f, 14.0f));

    float footTop = clientH_ - kModalDlgFooterH;
    ui::HStack foot({ mx, footTop, clientW_ - mx, clientH_ }, 10.0f);
    addT(MAN_SUBMIT, foot.takeRight(measureBtnW(trW(uiLang_, StrId::DlgManualBtnAdd), 108.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center));
    addT(MAN_CANCEL, foot.takeRight(measureBtnW(trW(uiLang_, StrId::Cancel), 82.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center));
}

void AddManualModelDialog::onPositionEdits() {
    ensureEditFont();
    placeEdit(edName_, rEdName_, true, true);
    placeEdit(edModelPath_, rEdModelPath_, true, true);
    placeEdit(edMmprojPath_, rEdMmprojPath_, true, true);
}

void AddManualModelDialog::onRender(const ui::UiPainter& p) {
    std::wstring l1 = trW(uiLang_, StrId::DlgManualLblName);
    std::wstring l2 = trW(uiLang_, StrId::DlgManualLblModelFile);
    std::wstring l3 = trW(uiLang_, StrId::DlgManualLblMmproj);
    std::wstring lMt = trW(uiLang_, StrId::SetToggleDedicatedMt);
    p.drawLabeledInput(fName_, edName_, l1.c_str());
    p.drawLabeledInput(fModelPath_, edModelPath_, l2.c_str());
    p.drawLabeledInput(fMmprojPath_, edMmprojPath_, l3.c_str());

    p.drawSegmented(collectSegments(MAN_ROLE_SEG, 2), roleIdx_,
                    { trW(uiLang_, StrId::DlgManualRoleVlm), trW(uiLang_, StrId::DlgManualRoleTrans) });

    for (const auto& t : targets_) {
        if (t.kind == MAN_BROWSE_MODEL) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Browse), isTargetHovered(MAN_BROWSE_MODEL));
        else if (t.kind == MAN_BROWSE_MMPROJ) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Browse), isTargetHovered(MAN_BROWSE_MMPROJ));
        else if (t.kind == MAN_TOGGLE_MT) {
            p.drawToggle(t.rect, dedicatedMt_, isTargetHovered(MAN_TOGGLE_MT), lMt.c_str());
        }
    }

    float footTop = clientH_ - kModalDlgFooterH;
    if (!errorText_.empty()) {
        p.drawText(errorText_, ui::text::caption(),
                   D2D1::RectF(20.0f, footTop - 24.0f, clientW_ - 20.0f, footTop - 4.0f), p.br.danger.Get());
    }

    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);
    for (const auto& t : targets_) {
        if (t.kind == MAN_CANCEL) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), isTargetHovered(MAN_CANCEL));
        else if (t.kind == MAN_SUBMIT) p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::DlgManualBtnAdd), isTargetHovered(MAN_SUBMIT));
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
            std::wstring bt = trW(uiLang_, StrId::BrowseTitleGguf);
            std::string p = ui::browseForFile(hwnd_, L"GGUF Models (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0",
                                              bt.c_str());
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
            std::wstring bt = trW(uiLang_, StrId::BrowseTitleMmproj);
            std::string p = ui::browseForFile(hwnd_, L"Vision Projector GGUF (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0",
                                              bt.c_str());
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
                               ClosedCallback onClosed,
                               UiLang uiLang) {
    model_ = model;
    onConfirm_ = std::move(onConfirm);
    onClosed_ = std::move(onClosed);
    uiLang_ = uiLang;
    errorText_.clear();
    std::wstring dlgTitle = trW(uiLang_, StrId::DlgDelTitle);
    return createModalWindow(hInst, owner,
                             L"HoverDict_ConfirmDeleteDlg",
                             dlgTitle.c_str(),
                             480.0f, 216.0f, dark, uiLang_);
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

    const float mx = 24.0f;
    float footTop = clientH_ - kModalDlgFooterH;
    ui::HStack foot({ mx, footTop, clientW_ - mx, clientH_ }, 10.0f);
    float diskW = measureBtnW(trW(uiLang_, StrId::DlgDelBtnFiles), 116.0f, 14.0f);
    float cancelW = measureBtnW(trW(uiLang_, StrId::Cancel), 82.0f, 16.0f);

    if (model_.source == "manual") {
        float unlinkW = measureBtnW(trW(uiLang_, StrId::DlgDelBtnUnlink), 108.0f, 14.0f);
        addT(DEL_DISK,   foot.takeRight(diskW, ui::kButtonLgH, ui::VAlign::Center));
        addT(DEL_UNLINK, foot.takeRight(unlinkW, ui::kButtonLgH, ui::VAlign::Center));
        addT(DEL_CANCEL, foot.takeLeft(cancelW, ui::kButtonLgH, ui::VAlign::Center));
    } else {
        addT(DEL_DISK,   foot.takeRight(diskW, ui::kButtonLgH, ui::VAlign::Center));
        addT(DEL_CANCEL, foot.takeRight(cancelW, ui::kButtonLgH, ui::VAlign::Center));
    }
}

void ConfirmDeleteDialog::onRender(const ui::UiPainter& p) {
    const float mx = 24.0f;
    const float iw = clientW_ - 48.0f;
    std::wstring msg = trFmtW(uiLang_, StrId::DlgDelMsgFmt,
                              utf8ToWide(model_.displayName),
                              utf8ToWide(formatBytesHuman(model_.totalBytes)));
    p.drawText(msg, ui::text::bodyWrap(), D2D1::RectF(mx, 22.0f, mx + iw, 84.0f), p.br.primary.Get());
    p.drawText(utf8ToWide(model_.modelPath), ui::text::caption(),
               D2D1::RectF(mx, 92.0f, mx + iw, 112.0f), p.br.muted.Get());

    if (!errorText_.empty()) {
        p.drawText(errorText_, ui::text::caption(),
                   D2D1::RectF(mx, 120.0f, mx + iw, 142.0f), p.br.danger.Get());
    }

    float footTop = clientH_ - kModalDlgFooterH;
    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);
    for (const auto& t : targets_) {
        if (t.kind == DEL_DISK) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::DlgDelBtnFiles), isTargetHovered(DEL_DISK), true, true);
        else if (t.kind == DEL_UNLINK) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::DlgDelBtnUnlink), isTargetHovered(DEL_UNLINK));
        else if (t.kind == DEL_CANCEL) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), isTargetHovered(DEL_CANCEL));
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
