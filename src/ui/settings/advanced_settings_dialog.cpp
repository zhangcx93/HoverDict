#include "ui/settings/advanced_settings_dialog.h"
#include "ui/settings/settings_presets.h"
#include "ai/ai_client.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstdlib>
#include <thread>

namespace hoverdict {

namespace {

enum AdvAct : int {
    ADV_ACCEL_SEG = 1,
    ADV_FLASH_SEG,
    ADV_BROWSE_EXE,
    ADV_TOGGLE_VISION,
    ADV_MIRROR_PRESET,
    ADV_TEST_CONN,
    ADV_CANCEL,
    ADV_APPLY
};

int parseClampedInt(HWND edit, int fallback, int lo, int hi) {
    int v = std::atoi(ui::getEditTextUtf8(edit).c_str());
    return std::max(lo, std::min(hi, v > 0 ? v : fallback));
}

} // namespace

AdvancedSettingsDialog::~AdvancedSettingsDialog() {
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    close();
}

bool AdvancedSettingsDialog::show(HINSTANCE hInst,
                                  HWND owner,
                                  bool dark,
                                  const AdvancedSettingsDraft& initial,
                                  const HardwareAccelInventory& hwInv,
                                  AcceptCallback onAccept,
                                  ClosedCallback onClosed,
                                  UiLang uiLang) {
    draft_ = initial;
    hwInv_ = hwInv;
    onAccept_ = std::move(onAccept);
    statusText_.clear();
    statusKind_ = 0;

    accelIdx_ = settings_ui::accelModeToIdx(draft_.llama.accelMode);
    std::string fa = toLowerAscii(trimAscii(draft_.llama.flashAttn));
    flashAttnIdx_ = (fa == "on") ? 1 : (fa == "off" ? 2 : 0);
    visionOn_ = draft_.visionEnabled;

    mailbox_ = std::make_shared<settings_ui::AsyncMailbox<AsyncMsg>>(WM_APP_MODAL_DIALOG_ASYNC);
    std::wstring dlgTitle = trW(uiLang, StrId::DlgAdvTitle);
    bool ok = createModalWindow(hInst, owner, L"HoverDict_AdvSettingsDlg", dlgTitle.c_str(),
                                660.0f, 704.0f, dark, uiLang, std::move(onClosed));
    if (ok && mailbox_) {
        mailbox_->attach(hwnd_);
        if (!hwInv_.probed) startHwProbe(draft_.llama.serverExe);
    }
    return ok;
}

void AdvancedSettingsDialog::updateHardwareInventory(const HardwareAccelInventory& hwInv) {
    hwInv_ = hwInv;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AdvancedSettingsDialog::onCreateControls() {
    std::wstring cueDev = trW(uiLang_, StrId::CueAdvDevice);
    std::wstring cueThr = trW(uiLang_, StrId::CueAdvCpuThreads);
    std::wstring cueTok = trW(uiLang_, StrId::CueAdvHfToken);

    struct Spec { HWND* slot; int id; DWORD style; const wchar_t* cue; std::string val; };
    const Spec specs[] = {
        { &edGpuLayers_,  4401, ES_NUMBER,   L"99",                     std::to_string(draft_.llama.gpuLayers) },
        { &edCtxSize_,    4402, ES_NUMBER,   L"4096",                   std::to_string(draft_.llama.ctxSize) },
        { &edPort_,       4403, ES_NUMBER,   L"18080",                  std::to_string(draft_.llama.port) },
        { &edTransPort_,  4404, ES_NUMBER,   L"18081",                  std::to_string(draft_.llama.translatePort) },
        { &edDevice_,     4405, 0,           cueDev.c_str(),            draft_.llama.accelDevice },
        { &edCpuThreads_, 4406, ES_NUMBER,   cueThr.c_str(),            std::to_string(draft_.llama.cpuThreads) },
        { &edServerExe_,  4407, 0,           L"runtime/llama-server.exe",
          draft_.llama.serverExe.empty() ? "runtime/llama-server.exe" : draft_.llama.serverExe },
        { &edTimeoutMs_,  4408, ES_NUMBER,   L"20000",                  std::to_string(draft_.timeoutMs) },
        { &edHfMirror_,   4409, 0,           L"https://huggingface.co",
          draft_.hfMirrorUrl.empty() ? "https://huggingface.co" : draft_.hfMirrorUrl },
        { &edHfToken_,    4410, ES_PASSWORD, cueTok.c_str(),            draft_.hfToken }
    };
    for (const auto& s : specs) {
        *s.slot = makeEdit(s.id, s.style, s.cue);
        ui::setEditTextUtf8(*s.slot, s.val);
    }
}

void AdvancedSettingsDialog::onDestroyControls() {
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    edGpuLayers_ = edCtxSize_ = edPort_ = edTransPort_ = edDevice_ = nullptr;
    edCpuThreads_ = edServerExe_ = edTimeoutMs_ = edHfMirror_ = edHfToken_ = nullptr;
}

void AdvancedSettingsDialog::onComputeLayout() {
    if (!beginLayout()) return;

    const float padX = 22.0f;
    const float gap = ui::kSpaceMD;
    const float fieldH = ui::labeledFieldHeight(ui::kControlH);
    ui::VStack page(padX, 18.0f, clientW_ - padX * 2.0f, 14.0f);

    // Card 1: Built-in llama.cpp Acceleration & Runtime
    {
        ui::CardBuilder card(page, 20.0f, 16.0f, 14.0f);
        rSecRuntime_ = card.addSectionHeader();
        auto& body = card.body();

        auto seg = ui::layoutSegmented(body.take(ui::kButtonLgH, 10.0f), 4);
        for (int i = 0; i < 4; ++i) addTarget(ADV_ACCEL_SEG, seg.items[i], i);

        rHwHint1_ = body.take(16.0f, 8.0f);
        rHwHint2_ = body.take(16.0f, 2.0f);

        auto row1 = ui::splitColumns(body.take(fieldH, 14.0f), 4, gap);
        fGpuLayers_ = ui::makeLabeledField(row1[0], ui::kControlH);
        fCtxSize_   = ui::makeLabeledField(row1[1], ui::kControlH);
        fPort_      = ui::makeLabeledField(row1[2], ui::kControlH);
        fTransPort_ = ui::makeLabeledField(row1[3], ui::kControlH);

        auto row2 = ui::splitWeighted(body.take(fieldH), { 0.44f, 0.34f, 0.22f }, gap);
        fDevice_     = ui::makeLabeledField(row2[0], ui::kControlH);
        fFlashAttn_  = ui::makeLabeledField(row2[1], ui::kControlH);
        fCpuThreads_ = ui::makeLabeledField(row2[2], ui::kControlH);
        auto faSeg = ui::layoutSegmented(fFlashAttn_.control, 3);
        for (int i = 0; i < 3; ++i) addTarget(ADV_FLASH_SEG, faSeg.items[i], i);

        fServerExe_ = ui::makeLabeledField(body.take(fieldH), ui::kControlH);
        ui::HStack exeRow(fServerExe_.control, 10.0f);
        addTarget(ADV_BROWSE_EXE, exeRow.takeRight(measureBtnW(trW(uiLang_, StrId::Browse), 88.0f, 16.0f), ui::kControlH));
        fServerExe_.control = exeRow.takeRemaining(ui::kControlH);
        rCardRuntime_ = card.finish();
    }

    // Card 2: Vision & Network
    {
        ui::CardBuilder card(page, 20.0f, 16.0f, 12.0f);
        rSecVision_ = card.addSectionHeader();
        auto& body = card.body();
        addTarget(ADV_TOGGLE_VISION, body.take(28.0f, 10.0f));
        ui::HStack toH(body.take(ui::kControlH), 12.0f);
        rEdTimeoutMs_ = toH.takeRight(124.0f, ui::kControlH);
        rTimeoutRowLbl_ = toH.takeRemaining();
        rCardVision_ = card.finish();
    }

    // Card 3: Hugging Face Model Downloads
    {
        ui::CardBuilder card(page, 20.0f, 16.0f, 12.0f);
        ui::HStack hdrH(card.body().take(24.0f), 8.0f);
        addTarget(ADV_MIRROR_PRESET, hdrH.takeRight(measureBtnW(L"hf-mirror.com", 98.0f, 12.0f), 24.0f, ui::VAlign::Center), 1);
        addTarget(ADV_MIRROR_PRESET, hdrH.takeRight(measureBtnW(L"huggingface.co", 104.0f, 12.0f), 24.0f, ui::VAlign::Center), 0);
        rSecHf_ = hdrH.takeRemaining();

        auto hfCols = ui::splitWeighted(card.body().take(fieldH), { 0.56f, 0.44f }, gap);
        fHfMirror_ = ui::makeLabeledField(hfCols[0], ui::kControlH);
        fHfToken_  = ui::makeLabeledField(hfCols[1], ui::kControlH);
        rCardHf_ = card.finish();
    }

    // Footer
    ui::HStack foot({ padX, clientH_ - kModalDlgFooterH, clientW_ - padX, clientH_ }, 10.0f);
    addTarget(ADV_TEST_CONN, foot.takeLeft(measureBtnW(trW(uiLang_, StrId::DlgAdvBtnTestActive), 132.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center));
    addTarget(ADV_APPLY,     foot.takeRight(measureBtnW(trW(uiLang_, StrId::Apply), 92.0f, 18.0f), ui::kButtonLgH, ui::VAlign::Center));
    addTarget(ADV_CANCEL,    foot.takeRight(measureBtnW(trW(uiLang_, StrId::Cancel), 82.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center));
    rFooterStatus_ = foot.takeRemaining();
}

void AdvancedSettingsDialog::onPositionEdits() {
    ensureEditFont();
    bool gpuEn = (accelIdx_ != 3);
    placeEdit(edGpuLayers_,  fGpuLayers_.control,  true, gpuEn);
    placeEdit(edCtxSize_,    fCtxSize_.control,    true, true);
    placeEdit(edPort_,       fPort_.control,       true, true);
    placeEdit(edTransPort_,  fTransPort_.control,  true, true);
    placeEdit(edDevice_,     fDevice_.control,     true, gpuEn);
    placeEdit(edCpuThreads_, fCpuThreads_.control, true, true);
    placeEdit(edServerExe_,  fServerExe_.control,  true, true);
    placeEdit(edTimeoutMs_,  rEdTimeoutMs_,        true, true, 26.0f);
    placeEdit(edHfMirror_,   fHfMirror_.control,   true, true);
    placeEdit(edHfToken_,    fHfToken_.control,    true, true);
}

void AdvancedSettingsDialog::onRender(const ui::UiPainter& p) {
    const bool gpuEn = (accelIdx_ != 3);

    p.drawCard(rCardRuntime_);
    p.drawSectionLabel(rSecRuntime_, trW(uiLang_, StrId::DlgAdvSecRuntime));
    p.drawSegmented(collectSegments(ADV_ACCEL_SEG, 4), accelIdx_,
                    { trW(uiLang_, StrId::Auto), L"GPU", L"NPU", trW(uiLang_, StrId::SetAccelCpuOnly) });

    p.drawVCentered(settings_ui::formatHwSummaryLocalized(uiLang_, hwInv_), ui::text::caption(),
                    rHwHint1_, p.br.sec.Get());

    std::wstring modeNote;
    ID2D1Brush* noteBr = p.br.muted.Get();
    if (accelIdx_ == 3) {
        modeNote = trW(uiLang_, StrId::SetHwModeCpuNote);
    } else if (accelIdx_ == 2) {
        bool miss = (hwInv_.probed && !hwInv_.hasRuntimeNpu());
        modeNote = trW(uiLang_, miss ? StrId::SetHwModeNpuMissing : StrId::SetHwModeNpuNote);
        if (miss) noteBr = p.br.warning.Get();
    } else if (accelIdx_ == 1) {
        modeNote = trW(uiLang_, hwInv_.hasRuntimeGpu() ? StrId::SetHwModeGpuOk : StrId::SetHwModeGpuMissing);
        if (hwInv_.probed && !hwInv_.hasRuntimeGpu()) noteBr = p.br.warning.Get();
    } else {
        modeNote = trW(uiLang_, StrId::SetHwModeAutoNote);
    }
    p.drawVCentered(modeNote, ui::text::caption(), rHwHint2_, noteBr);

    p.drawLabeledInput(fGpuLayers_, edGpuLayers_, trW(uiLang_, StrId::DlgAdvLblGpuLayers), gpuEn);
    p.drawLabeledInput(fCtxSize_, edCtxSize_, trW(uiLang_, StrId::DlgAdvLblCtxSize));
    p.drawLabeledInput(fPort_, edPort_, trW(uiLang_, StrId::DlgAdvLblVisionPort));
    p.drawLabeledInput(fTransPort_, edTransPort_, trW(uiLang_, StrId::DlgAdvLblTransPort));

    p.drawLabeledInput(fDevice_, edDevice_, trW(uiLang_, StrId::DlgAdvLblDevice), gpuEn);
    p.drawVCentered(trW(uiLang_, StrId::DlgAdvLblFlashAttn), ui::text::fieldLabel(), fFlashAttn_.label, p.br.sec.Get());
    p.drawSegmented(collectSegments(ADV_FLASH_SEG, 3), flashAttnIdx_,
                    { trW(uiLang_, StrId::Auto), trW(uiLang_, StrId::On), trW(uiLang_, StrId::Off) });
    p.drawLabeledInput(fCpuThreads_, edCpuThreads_, trW(uiLang_, StrId::DlgAdvLblCpuThreads));
    p.drawLabeledInput(fServerExe_, edServerExe_, trW(uiLang_, StrId::DlgAdvLblServerExe));

    p.drawCard(rCardVision_);
    p.drawSectionLabel(rSecVision_, trW(uiLang_, StrId::DlgAdvSecVisionNet));
    p.drawVCentered(trW(uiLang_, StrId::DlgAdvLblTimeout), ui::text::body(), rTimeoutRowLbl_, p.br.primary.Get());
    p.drawInputFrame(rEdTimeoutMs_, edTimeoutMs_, nullptr, true, L"ms");

    p.drawCard(rCardHf_);
    p.drawSectionLabel(rSecHf_, trW(uiLang_, StrId::DlgAdvSecHfDownloads));
    p.drawLabeledInput(fHfMirror_, edHfMirror_, trW(uiLang_, StrId::DlgAdvLblHfMirror));
    p.drawLabeledInput(fHfToken_, edHfToken_, trW(uiLang_, StrId::DlgAdvLblHfToken));

    float footTop = clientH_ - kModalDlgFooterH;
    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);

    for (const auto& t : targets_) {
        bool hov = isTargetHovered(t.kind, t.index);
        if (t.kind == ADV_BROWSE_EXE) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Browse), hov);
        } else if (t.kind == ADV_TOGGLE_VISION) {
            p.drawToggle(t.rect, visionOn_, hov, trW(uiLang_, StrId::DlgAdvToggleVision));
        } else if (t.kind == ADV_MIRROR_PRESET) {
            p.drawSecondaryBtn(t.rect, t.index == 0 ? L"huggingface.co" : L"hf-mirror.com", hov);
        } else if (t.kind == ADV_TEST_CONN) {
            bool canTest = (draft_.activeProvider != AiProvider::Off);
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::DlgAdvBtnTestActive), canTest && hov, canTest);
            if (!statusText_.empty()) {
                p.drawVCentered(statusText_, ui::text::caption(), rFooterStatus_,
                                settings_ui::noticeBrush(p, statusKind_));
            }
        } else if (t.kind == ADV_CANCEL) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), hov);
        } else if (t.kind == ADV_APPLY) {
            p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::Apply), hov);
        }
    }
}

AdvancedSettingsDraft AdvancedSettingsDialog::collectDraft() const {
    AdvancedSettingsDraft out = draft_;
    static const char* kFlashVals[3] = { "auto", "on", "off" };
    out.llama.accelMode = settings_ui::accelIdxToMode(accelIdx_);
    out.llama.flashAttn = kFlashVals[std::max(0, std::min(2, flashAttnIdx_))];
    out.visionEnabled = visionOn_;

    out.llama.gpuLayers = std::max(0, std::min(999, std::atoi(ui::getEditTextUtf8(edGpuLayers_).c_str())));
    out.llama.ctxSize = parseClampedInt(edCtxSize_, 4096, 512, 32768);
    int p1 = std::atoi(ui::getEditTextUtf8(edPort_).c_str());
    out.llama.port = (p1 > 1024 && p1 < 65535) ? p1 : 18080;
    int p2 = std::atoi(ui::getEditTextUtf8(edTransPort_).c_str());
    out.llama.translatePort = (p2 > 1024 && p2 < 65535 && p2 != out.llama.port) ? p2 : (out.llama.port + 1);

    out.llama.accelDevice = ui::getEditTextUtf8(edDevice_);
    out.llama.cpuThreads = std::max(0, std::min(256, std::atoi(ui::getEditTextUtf8(edCpuThreads_).c_str())));
    std::string exe = ui::getEditTextUtf8(edServerExe_);
    out.llama.serverExe = exe.empty() ? "runtime/llama-server.exe" : exe;

    out.timeoutMs = parseClampedInt(edTimeoutMs_, 20000, 2000, 60000);
    std::string mir = ui::getEditTextUtf8(edHfMirror_);
    out.hfMirrorUrl = mir.empty() ? "https://huggingface.co" : mir;
    out.hfToken = ui::getEditTextUtf8(edHfToken_);
    return out;
}

void AdvancedSettingsDialog::onClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case ADV_ACCEL_SEG:
            if (ct.index >= 0 && ct.index <= 3) {
                accelIdx_ = ct.index;
                onPositionEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case ADV_FLASH_SEG:
            if (ct.index >= 0 && ct.index <= 2) {
                flashAttnIdx_ = ct.index;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case ADV_BROWSE_EXE: {
            std::wstring bt = trW(uiLang_, StrId::BrowseTitleLlamaExe);
            std::string p = ui::browseForFile(hwnd_, L"Executable (*.exe)\0*.exe\0All Files (*.*)\0*.*\0", bt.c_str());
            if (!p.empty()) {
                ui::setEditTextUtf8(edServerExe_, p);
                hwInv_ = {};
                startHwProbe(p);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }
        case ADV_TOGGLE_VISION:
            visionOn_ = !visionOn_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case ADV_MIRROR_PRESET:
            ui::setEditTextUtf8(edHfMirror_, ct.index == 1 ? "https://hf-mirror.com" : "https://huggingface.co");
            break;
        case ADV_TEST_CONN:
            if (draft_.activeProvider != AiProvider::Off) startTestConnection();
            break;
        case ADV_CANCEL:
            close();
            break;
        case ADV_APPLY: {
            AdvancedSettingsDraft res = collectDraft();
            auto cb = onAccept_;
            close();
            if (cb) cb(res);
            break;
        }
        default:
            break;
    }
}

bool AdvancedSettingsDialog::onClickEditFrame(float x, float y) {
    return editHost_.focusAt({
        { fGpuLayers_.control, edGpuLayers_ }, { fCtxSize_.control, edCtxSize_ },
        { fPort_.control, edPort_ },           { fTransPort_.control, edTransPort_ },
        { fDevice_.control, edDevice_ },       { fCpuThreads_.control, edCpuThreads_ },
        { fServerExe_.control, edServerExe_ }, { rEdTimeoutMs_, edTimeoutMs_ },
        { fHfMirror_.control, edHfMirror_ },   { fHfToken_.control, edHfToken_ }
    }, x, y);
}

void AdvancedSettingsDialog::startHwProbe(const std::string& serverExe) {
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, serverExe]() {
        HardwareAccelInventory inv = LocalRuntimeManager::probeHardwareAccel(serverExe, mb->cancelFlag());
        if (mb->isCancelled()) return;
        mb->post({ AsyncMsg::Type::HwProbe, inv.probed, {}, std::move(inv) });
    }).detach();
}

void AdvancedSettingsDialog::startTestConnection() {
    statusText_ = trFmtW(uiLang_, StrId::SetStatusTestingFmt, utf8ToWide(draft_.activeProviderLabel));
    statusKind_ = 1;
    InvalidateRect(hwnd_, nullptr, FALSE);

    std::string ep = draft_.testEndpoint;
    if (draft_.activeProvider == AiProvider::BuiltinLocal) {
        int pNum = std::atoi(ui::getEditTextUtf8(edPort_).c_str());
        if (pNum > 1024 && pNum < 65535) {
            ep = "http://127.0.0.1:" + std::to_string(pNum) + "/v1/chat/completions";
        }
    }
    auto mb = mailbox_;
    if (!mb) return;
    std::string md = draft_.testModel, key = draft_.testApiKey;
    int testTimeoutMs = std::max(draft_.timeoutMs, draft_.activeProvider == AiProvider::CloudApi ? 15000 : 30000);
    std::thread([mb, ep, md, key, testTimeoutMs]() {
        std::string msgStr;
        bool ok = AiClient::testConnection(ep, md, key, msgStr, mb->cancelFlag(), testTimeoutMs);
        if (mb->isCancelled()) return;
        mb->post({ AsyncMsg::Type::TestConn, ok, std::move(msgStr), {} });
    }).detach();
}

void AdvancedSettingsDialog::onAsyncWake() {
    if (!mailbox_) return;
    auto batch = mailbox_->drain();
    for (auto& m : batch) {
        if (m.type == AsyncMsg::Type::HwProbe) {
            hwInv_ = std::move(m.hwInv);
        } else if (m.type == AsyncMsg::Type::TestConn) {
            statusText_ = utf8ToWide(m.text);
            statusKind_ = m.ok ? 2 : 3;
        }
    }
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

} // namespace hoverdict
