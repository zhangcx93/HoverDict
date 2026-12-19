#include "ui/win/settings/model_dialogs.h"
#include "common/utf8.h"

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

enum DelAct : int { DEL_CANCEL = 1, DEL_UNLINK, DEL_DISK };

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
    roleIdx_ = 0;
    dedicatedMt_ = false;
    errorText_.clear();
    std::wstring dlgTitle = trW(uiLang, StrId::DlgManualTitle);
    return createModalWindow(hInst, owner, L"HoverDict_AddManualDlg", dlgTitle.c_str(),
                             548.0f, 418.0f, dark, uiLang, std::move(onClosed));
}

void AddManualModelDialog::onCreateControls() {
    edName_       = makeEdit(4501, 0, trW(uiLang_, StrId::CueManualName).c_str());
    edModelPath_  = makeEdit(4502, 0, trW(uiLang_, StrId::CueManualModelPath).c_str());
    edMmprojPath_ = makeEdit(4503, 0, trW(uiLang_, StrId::CueManualMmprojPath).c_str());
}

void AddManualModelDialog::onDestroyControls() {
    edName_ = edModelPath_ = edMmprojPath_ = nullptr;
}

void AddManualModelDialog::onComputeLayout() {
    if (!beginLayout()) return;

    const float mx = 24.0f;
    ui::VStack page(mx, 20.0f, clientW_ - mx * 2.0f, 14.0f);
    float fieldH = ui::labeledFieldHeight(ui::kControlH);
    float brW = measureBtnW(trW(uiLang_, StrId::Browse), 88.0f, 16.0f);

    fName_ = ui::makeLabeledField(page.take(fieldH), ui::kControlH);

    auto layoutBrowseField = [&](int act) {
        ui::LabeledField f = ui::makeLabeledField(page.take(fieldH), ui::kControlH);
        ui::HStack row(f.control, 10.0f);
        addTarget(act, row.takeRight(brW, ui::kControlH));
        f.control = row.takeRemaining(ui::kControlH);
        return f;
    };
    fModelPath_  = layoutBrowseField(MAN_BROWSE_MODEL);
    fMmprojPath_ = layoutBrowseField(MAN_BROWSE_MMPROJ);

    auto seg = ui::layoutSegmented(page.take(ui::kButtonLgH, 16.0f), 4);
    addTarget(MAN_ROLE_SEG, seg.items[0], 0);
    addTarget(MAN_ROLE_SEG, seg.items[1], 1);
    addTarget(MAN_ROLE_SEG, seg.items[2], 2);
    addTarget(MAN_ROLE_SEG, seg.items[3], 3);
    addTarget(MAN_TOGGLE_MT, page.take(28.0f, 14.0f));

    ui::HStack foot({ mx, clientH_ - kModalDlgFooterH, clientW_ - mx, clientH_ }, 10.0f);
    addTarget(MAN_SUBMIT, foot.takeRight(measureBtnW(trW(uiLang_, StrId::DlgManualBtnAdd), 108.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center));
    addTarget(MAN_CANCEL, foot.takeRight(measureBtnW(trW(uiLang_, StrId::Cancel), 82.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center));
}

void AddManualModelDialog::onPositionEdits() {
    ensureEditFont();
    placeEdit(edName_, fName_.control, true, true);
    placeEdit(edModelPath_, fModelPath_.control, true, true);
    placeEdit(edMmprojPath_, fMmprojPath_.control, true, true);
}

void AddManualModelDialog::onRender(const ui::UiPainter& p) {
    p.drawLabeledInput(fName_, edName_, trW(uiLang_, StrId::DlgManualLblName));
    p.drawLabeledInput(fModelPath_, edModelPath_, trW(uiLang_, StrId::DlgManualLblModelFile));
    p.drawLabeledInput(fMmprojPath_, edMmprojPath_, trW(uiLang_, StrId::DlgManualLblMmproj));
    p.drawSegmented(collectSegments(MAN_ROLE_SEG, 4), roleIdx_,
                    { trW(uiLang_, StrId::DlgManualRoleVlm), trW(uiLang_, StrId::DlgManualRoleTrans),
                      trW(uiLang_, StrId::SetRoleSpeech), trW(uiLang_, StrId::SetRoleTts) });

    float footTop = clientH_ - kModalDlgFooterH;
    if (!errorText_.empty()) {
        p.drawText(errorText_, ui::text::caption(),
                   D2D1::RectF(20.0f, footTop - 24.0f, clientW_ - 20.0f, footTop - 4.0f), p.br.danger.Get());
    }
    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);

    for (const auto& t : targets_) {
        bool hov = isTargetHovered(t.kind);
        if (t.kind == MAN_BROWSE_MODEL || t.kind == MAN_BROWSE_MMPROJ) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Browse), hov);
        } else if (t.kind == MAN_TOGGLE_MT) {
            p.drawToggle(t.rect, dedicatedMt_, hov, trW(uiLang_, StrId::SetToggleDedicatedMt));
        } else if (t.kind == MAN_CANCEL) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), hov);
        } else if (t.kind == MAN_SUBMIT) {
            p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::DlgManualBtnAdd), hov);
        }
    }
}

void AddManualModelDialog::submit() {
    std::string name = ui::getEditTextUtf8(edName_);
    std::string mp = ui::getEditTextUtf8(edModelPath_);
    std::string mm = ui::getEditTextUtf8(edMmprojPath_);
    ModelRole role = (roleIdx_ == 3)
        ? ModelRole::TextToSpeech
        : ((roleIdx_ == 2)
            ? ModelRole::SpeechRecognition
            : ((roleIdx_ == 1 || mm.empty()) ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate));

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
            std::string p = ui::browseForFile(hwnd_, L"GGUF Models (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0", bt.c_str());
            if (!p.empty()) {
                ui::setEditTextUtf8(edModelPath_, p);
                if (ui::getEditTextUtf8(edName_).empty()) {
                    size_t sl = p.find_last_of("\\/");
                    std::string fn = (sl == std::string::npos) ? p : p.substr(sl + 1);
                    size_t dot = fn.find_last_of('.');
                    if (dot != std::string::npos) fn.resize(dot);
                    ui::setEditTextUtf8(edName_, fn);
                    if (isTtsModelName(fn)) {
                        roleIdx_ = 3;
                        dedicatedMt_ = false;
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (isSpeechModelName(fn)) {
                        roleIdx_ = 2;
                        dedicatedMt_ = false;
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (isDedicatedMtModelName(fn)) {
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
            std::string p = ui::browseForFile(hwnd_, L"Vision Projector GGUF (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0", bt.c_str());
            if (!p.empty()) {
                ui::setEditTextUtf8(edMmprojPath_, p);
                if (roleIdx_ == 1) roleIdx_ = 0;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }
        case MAN_ROLE_SEG:
            roleIdx_ = std::clamp(ct.index, 0, 3);
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case MAN_TOGGLE_MT:
            dedicatedMt_ = !dedicatedMt_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case MAN_CANCEL: close(); break;
        case MAN_SUBMIT: submit(); break;
        default: break;
    }
}

bool AddManualModelDialog::onClickEditFrame(float x, float y) {
    return editHost_.focusAt({
        { fName_.control, edName_ },
        { fModelPath_.control, edModelPath_ },
        { fMmprojPath_.control, edMmprojPath_ }
    }, x, y);
}

void AddManualModelDialog::onEditEnter(HWND) { submit(); }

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
    errorText_.clear();
    std::wstring dlgTitle = trW(uiLang, StrId::DlgDelTitle);
    return createModalWindow(hInst, owner, L"HoverDict_ConfirmDeleteDlg", dlgTitle.c_str(),
                             480.0f, 216.0f, dark, uiLang, std::move(onClosed));
}

void ConfirmDeleteDialog::onComputeLayout() {
    if (!beginLayout()) return;
    const float mx = 24.0f;
    ui::HStack foot({ mx, clientH_ - kModalDlgFooterH, clientW_ - mx, clientH_ }, 10.0f);
    float diskW = measureBtnW(trW(uiLang_, StrId::DlgDelBtnFiles), 116.0f, 14.0f);
    float cancelW = measureBtnW(trW(uiLang_, StrId::Cancel), 82.0f, 16.0f);
    addTarget(DEL_DISK, foot.takeRight(diskW, ui::kButtonLgH, ui::VAlign::Center));
    if (model_.source == "manual") {
        addTarget(DEL_UNLINK, foot.takeRight(measureBtnW(trW(uiLang_, StrId::DlgDelBtnUnlink), 108.0f, 14.0f), ui::kButtonLgH, ui::VAlign::Center));
        addTarget(DEL_CANCEL, foot.takeLeft(cancelW, ui::kButtonLgH, ui::VAlign::Center));
    } else {
        addTarget(DEL_CANCEL, foot.takeRight(cancelW, ui::kButtonLgH, ui::VAlign::Center));
    }
}

void ConfirmDeleteDialog::onRender(const ui::UiPainter& p) {
    const float mx = 24.0f, iw = clientW_ - 48.0f;
    std::wstring msg = trFmtW(uiLang_, StrId::DlgDelMsgFmt,
                              utf8ToWide(model_.displayName), utf8ToWide(formatBytesHuman(model_.totalBytes)));
    p.drawText(msg, ui::text::bodyWrap(), D2D1::RectF(mx, 22.0f, mx + iw, 84.0f), p.br.primary.Get());
    p.drawText(utf8ToWide(model_.modelPath), ui::text::caption(),
               D2D1::RectF(mx, 92.0f, mx + iw, 112.0f), p.br.muted.Get());
    if (!errorText_.empty()) {
        p.drawText(errorText_, ui::text::caption(), D2D1::RectF(mx, 120.0f, mx + iw, 142.0f), p.br.danger.Get());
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
    std::string err;
    if (onConfirm_ && !onConfirm_(ct.kind == DEL_DISK, err)) {
        errorText_ = utf8ToWide(err);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    close();
}

} // namespace hoverdict
