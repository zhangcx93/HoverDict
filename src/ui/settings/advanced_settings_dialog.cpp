#include "ui/settings/advanced_settings_dialog.h"
#include "ui/settings/settings_presets.h"
#include "ai/ai_client.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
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

} // namespace

AdvancedSettingsDialog::~AdvancedSettingsDialog() {
    if (mailbox_) {
        mailbox_->cancelled.store(true, std::memory_order_release);
        mailbox_->hwnd.store(nullptr, std::memory_order_release);
        mailbox_.reset();
    }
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
    uiLang_ = uiLang;
    onAccept_ = std::move(onAccept);
    onClosed_ = std::move(onClosed);
    statusText_.clear();
    statusKind_ = 0;

    std::string am = toLowerAscii(trimAscii(draft_.accelMode));
    if (am == "gpu") accelIdx_ = 1;
    else if (am == "npu") accelIdx_ = 2;
    else if (am == "cpu") accelIdx_ = 3;
    else accelIdx_ = 0;

    std::string fa = toLowerAscii(trimAscii(draft_.flashAttn));
    if (fa == "on") flashAttnIdx_ = 1;
    else if (fa == "off") flashAttnIdx_ = 2;
    else flashAttnIdx_ = 0;

    visionOn_ = draft_.visionEnabled;

    mailbox_ = std::make_shared<Mailbox>();
    std::wstring dlgTitle = trW(uiLang_, StrId::DlgAdvTitle);
    bool ok = createModalWindow(hInst, owner,
                                L"HoverDict_AdvSettingsDlg",
                                dlgTitle.c_str(),
                                660.0f, 704.0f, dark, uiLang_);
    if (ok && mailbox_) {
        mailbox_->hwnd.store(hwnd_, std::memory_order_release);
        if (!hwInv_.probed) {
            startHwProbe(draft_.serverExe);
        }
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
    edGpuLayers_  = makeEdit(4401, ES_NUMBER,   L"99");
    edCtxSize_    = makeEdit(4402, ES_NUMBER,   L"4096");
    edPort_       = makeEdit(4403, ES_NUMBER,   L"18080");
    edTransPort_  = makeEdit(4404, ES_NUMBER,   L"18081");
    edDevice_     = makeEdit(4405, 0,           cueDev.c_str());
    edCpuThreads_ = makeEdit(4406, ES_NUMBER,   cueThr.c_str());
    edServerExe_  = makeEdit(4407, 0,           L"runtime/llama-server.exe");
    edTimeoutMs_  = makeEdit(4408, ES_NUMBER,   L"20000");
    edHfMirror_   = makeEdit(4409, 0,           L"https://huggingface.co");
    edHfToken_    = makeEdit(4410, ES_PASSWORD, cueTok.c_str());

    ui::setEditTextUtf8(edGpuLayers_, std::to_string(draft_.gpuLayers));
    ui::setEditTextUtf8(edCtxSize_, std::to_string(draft_.ctxSize));
    ui::setEditTextUtf8(edPort_, std::to_string(draft_.port));
    ui::setEditTextUtf8(edTransPort_, std::to_string(draft_.translatePort));
    ui::setEditTextUtf8(edDevice_, draft_.accelDevice);
    ui::setEditTextUtf8(edCpuThreads_, std::to_string(draft_.cpuThreads));
    ui::setEditTextUtf8(edServerExe_, draft_.serverExe.empty() ? "runtime/llama-server.exe" : draft_.serverExe);
    ui::setEditTextUtf8(edTimeoutMs_, std::to_string(draft_.timeoutMs));
    ui::setEditTextUtf8(edHfMirror_, draft_.hfMirrorUrl.empty() ? "https://huggingface.co" : draft_.hfMirrorUrl);
    ui::setEditTextUtf8(edHfToken_, draft_.hfToken);
}

void AdvancedSettingsDialog::onDestroyControls() {
    if (mailbox_) {
        mailbox_->cancelled.store(true, std::memory_order_release);
        mailbox_->hwnd.store(nullptr, std::memory_order_release);
        mailbox_.reset();
    }
    cleanupEditSubclasses({
        edGpuLayers_, edCtxSize_, edPort_, edTransPort_, edDevice_,
        edCpuThreads_, edServerExe_, edTimeoutMs_, edHfMirror_, edHfToken_
    });
    edGpuLayers_ = edCtxSize_ = edPort_ = edTransPort_ = edDevice_ = nullptr;
    edCpuThreads_ = edServerExe_ = edTimeoutMs_ = edHfMirror_ = edHfToken_ = nullptr;
}

void AdvancedSettingsDialog::onComputeLayout() {
    if (!hwnd_) return;
    UINT dpi = GetDpiForWindow(hwnd_);
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi ? dpi : 96) / 96.0f);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;

    targets_.clear();
    auto addT = [&](int k, const RectF& r, int idx = -1) { targets_.push_back({ k, idx, r }); };

    const float padX = 22.0f;
    const float gap = ui::kSpaceMD;
    ui::VStack page(padX, 18.0f, clientW_ - padX * 2.0f, 14.0f);

    // Card 1: Built-in llama.cpp Acceleration & Runtime
    {
        ui::CardBuilder card(page, 20.0f, 16.0f, 14.0f);
        rSecRuntime_ = card.addSectionHeader();
        auto& body = card.body();

        RectF segR = body.take(ui::kButtonLgH, 10.0f);
        auto seg = ui::layoutSegmented(segR, 4);
        for (int i = 0; i < 4; ++i) addT(ADV_ACCEL_SEG, seg.items[i], i);

        rHwHint1_ = body.take(16.0f, 8.0f);
        rHwHint2_ = body.take(16.0f, 2.0f);

        float fieldH = ui::labeledFieldHeight(ui::kControlH);
        auto row1 = ui::splitColumns(body.take(fieldH, 14.0f), 4, gap);
        fGpuLayers_ = ui::makeLabeledField(row1[0], ui::kControlH);
        fCtxSize_   = ui::makeLabeledField(row1[1], ui::kControlH);
        fPort_      = ui::makeLabeledField(row1[2], ui::kControlH);
        fTransPort_ = ui::makeLabeledField(row1[3], ui::kControlH);
        rEdGpuLayers_ = fGpuLayers_.control;
        rEdCtxSize_   = fCtxSize_.control;
        rEdPort_      = fPort_.control;
        rEdTransPort_ = fTransPort_.control;

        auto row2 = ui::splitWeighted(body.take(fieldH), { 0.44f, 0.34f, 0.22f }, gap);
        fDevice_     = ui::makeLabeledField(row2[0], ui::kControlH);
        fFlashAttn_  = ui::makeLabeledField(row2[1], ui::kControlH);
        fCpuThreads_ = ui::makeLabeledField(row2[2], ui::kControlH);
        rEdDevice_     = fDevice_.control;
        rEdCpuThreads_ = fCpuThreads_.control;
        auto faSeg = ui::layoutSegmented(fFlashAttn_.control, 3);
        for (int i = 0; i < 3; ++i) addT(ADV_FLASH_SEG, faSeg.items[i], i);

        fServerExe_ = ui::makeLabeledField(body.take(fieldH), ui::kControlH);
        ui::HStack exeRow(fServerExe_.control, 10.0f);
        float brW = measureBtnW(trW(uiLang_, StrId::Browse), 88.0f, 16.0f);
        addT(ADV_BROWSE_EXE, exeRow.takeRight(brW, ui::kControlH));
        fServerExe_.control = exeRow.takeRemaining(ui::kControlH);
        rEdServerExe_ = fServerExe_.control;

        rCardRuntime_ = card.finish();
    }

    // Card 2: Vision & Network (two clean rows — zero truncation, zero floating label!)
    {
        ui::CardBuilder card(page, 20.0f, 16.0f, 12.0f);
        rSecVision_ = card.addSectionHeader();
        auto& body = card.body();

        addT(ADV_TOGGLE_VISION, body.take(28.0f, 10.0f));

        RectF toRow = body.take(ui::kControlH);
        ui::HStack toH(toRow, 12.0f);
        rEdTimeoutMs_ = toH.takeRight(124.0f, ui::kControlH);
        rTimeoutRowLbl_ = toH.takeRemaining();

        rCardVision_ = card.finish();
    }

    // Card 3: Hugging Face Model Downloads
    {
        ui::CardBuilder card(page, 20.0f, 16.0f, 12.0f);
        RectF hdrRow = card.body().take(24.0f);
        ui::HStack hdrH(hdrRow, 8.0f);
        float p1W = measureBtnW(L"hf-mirror.com", 98.0f, 12.0f);
        float p0W = measureBtnW(L"huggingface.co", 104.0f, 12.0f);
        addT(ADV_MIRROR_PRESET, hdrH.takeRight(p1W, 24.0f, ui::VAlign::Center), 1);
        addT(ADV_MIRROR_PRESET, hdrH.takeRight(p0W, 24.0f, ui::VAlign::Center), 0);
        rSecHf_ = hdrH.takeRemaining();

        float fieldH = ui::labeledFieldHeight(ui::kControlH);
        auto hfCols = ui::splitWeighted(card.body().take(fieldH), { 0.56f, 0.44f }, gap);
        fHfMirror_ = ui::makeLabeledField(hfCols[0], ui::kControlH);
        fHfToken_  = ui::makeLabeledField(hfCols[1], ui::kControlH);
        rEdHfMirror_ = fHfMirror_.control;
        rEdHfToken_  = fHfToken_.control;

        rCardHf_ = card.finish();
    }

    // Footer
    float footTop = clientH_ - kModalDlgFooterH;
    ui::HStack foot({ padX, footTop, clientW_ - padX, clientH_ }, 10.0f);
    float testW = measureBtnW(trW(uiLang_, StrId::DlgAdvBtnTestActive), 132.0f, 16.0f);
    float applyW = measureBtnW(trW(uiLang_, StrId::Apply), 92.0f, 18.0f);
    float cancelW = measureBtnW(trW(uiLang_, StrId::Cancel), 82.0f, 16.0f);
    addT(ADV_TEST_CONN, foot.takeLeft(testW, ui::kButtonLgH, ui::VAlign::Center));
    addT(ADV_APPLY,     foot.takeRight(applyW, ui::kButtonLgH, ui::VAlign::Center));
    addT(ADV_CANCEL,    foot.takeRight(cancelW, ui::kButtonLgH, ui::VAlign::Center));
    rFooterStatus_ = foot.takeRemaining();
}

void AdvancedSettingsDialog::onPositionEdits() {
    ensureEditFont();
    bool cpuOnly = (accelIdx_ == 3);
    placeEdit(edGpuLayers_,  rEdGpuLayers_,  true, !cpuOnly);
    placeEdit(edCtxSize_,    rEdCtxSize_,    true, true);
    placeEdit(edPort_,       rEdPort_,       true, true);
    placeEdit(edTransPort_,  rEdTransPort_,  true, true);
    placeEdit(edDevice_,     rEdDevice_,     true, !cpuOnly);
    placeEdit(edCpuThreads_, rEdCpuThreads_, true, true);
    placeEdit(edServerExe_,  rEdServerExe_,  true, true);
    placeEdit(edTimeoutMs_,  rEdTimeoutMs_,  true, true, 26.0f);
    placeEdit(edHfMirror_,   rEdHfMirror_,   true, true);
    placeEdit(edHfToken_,    rEdHfToken_,    true, true);
}

void AdvancedSettingsDialog::onRender(const ui::UiPainter& p) {
    const bool cpuOnly = (accelIdx_ == 3);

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
        if (hwInv_.probed && !hwInv_.hasRuntimeNpu()) {
            modeNote = trW(uiLang_, StrId::SetHwModeNpuMissing);
            noteBr = p.br.warning.Get();
        } else {
            modeNote = trW(uiLang_, StrId::SetHwModeNpuNote);
        }
    } else if (accelIdx_ == 1) {
        modeNote = hwInv_.hasRuntimeGpu()
            ? trW(uiLang_, StrId::SetHwModeGpuOk)
            : trW(uiLang_, StrId::SetHwModeGpuMissing);
        if (hwInv_.probed && !hwInv_.hasRuntimeGpu()) noteBr = p.br.warning.Get();
    } else {
        modeNote = trW(uiLang_, StrId::SetHwModeAutoNote);
    }
    p.drawVCentered(modeNote, ui::text::caption(), rHwHint2_, noteBr);

    std::wstring lGpu = trW(uiLang_, StrId::DlgAdvLblGpuLayers);
    std::wstring lCtx = trW(uiLang_, StrId::DlgAdvLblCtxSize);
    std::wstring lVp  = trW(uiLang_, StrId::DlgAdvLblVisionPort);
    std::wstring lTp  = trW(uiLang_, StrId::DlgAdvLblTransPort);
    std::wstring lDev = trW(uiLang_, StrId::DlgAdvLblDevice);
    std::wstring lThr = trW(uiLang_, StrId::DlgAdvLblCpuThreads);
    std::wstring lExe = trW(uiLang_, StrId::DlgAdvLblServerExe);
    std::wstring lTo  = trW(uiLang_, StrId::DlgAdvLblTimeout);
    std::wstring lMir = trW(uiLang_, StrId::DlgAdvLblHfMirror);
    std::wstring lTok = trW(uiLang_, StrId::DlgAdvLblHfToken);
    std::wstring lVis = trW(uiLang_, StrId::DlgAdvToggleVision);

    p.drawLabeledInput(fGpuLayers_, edGpuLayers_, lGpu.c_str(), !cpuOnly);
    p.drawLabeledInput(fCtxSize_, edCtxSize_, lCtx.c_str());
    p.drawLabeledInput(fPort_, edPort_, lVp.c_str());
    p.drawLabeledInput(fTransPort_, edTransPort_, lTp.c_str());

    p.drawLabeledInput(fDevice_, edDevice_, lDev.c_str(), !cpuOnly);
    p.drawVCentered(trW(uiLang_, StrId::DlgAdvLblFlashAttn), ui::text::fieldLabel(), fFlashAttn_.label, p.br.sec.Get());
    p.drawSegmented(collectSegments(ADV_FLASH_SEG, 3), flashAttnIdx_,
                    { trW(uiLang_, StrId::Auto), trW(uiLang_, StrId::On), trW(uiLang_, StrId::Off) });
    p.drawLabeledInput(fCpuThreads_, edCpuThreads_, lThr.c_str());

    p.drawLabeledInput(fServerExe_, edServerExe_, lExe.c_str());
    for (const auto& t : targets_) {
        if (t.kind == ADV_BROWSE_EXE) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Browse), isTargetHovered(ADV_BROWSE_EXE));
    }

    p.drawCard(rCardVision_);
    p.drawSectionLabel(rSecVision_, trW(uiLang_, StrId::DlgAdvSecVisionNet));
    for (const auto& t : targets_) {
        if (t.kind == ADV_TOGGLE_VISION) {
            p.drawToggle(t.rect, visionOn_, isTargetHovered(ADV_TOGGLE_VISION), lVis.c_str());
        }
    }
    p.drawVCentered(lTo, ui::text::body(), rTimeoutRowLbl_, p.br.primary.Get());
    p.drawInputFrame(rEdTimeoutMs_, edTimeoutMs_, nullptr, true, L"ms");

    p.drawCard(rCardHf_);
    p.drawSectionLabel(rSecHf_, trW(uiLang_, StrId::DlgAdvSecHfDownloads));
    for (const auto& t : targets_) {
        if (t.kind == ADV_MIRROR_PRESET) {
            p.drawSecondaryBtn(t.rect, t.index == 0 ? L"huggingface.co" : L"hf-mirror.com",
                               isTargetHovered(ADV_MIRROR_PRESET, t.index));
        }
    }
    p.drawLabeledInput(fHfMirror_, edHfMirror_, lMir.c_str());
    p.drawLabeledInput(fHfToken_, edHfToken_, lTok.c_str());

    float footTop = clientH_ - kModalDlgFooterH;
    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);
    for (const auto& t : targets_) {
        if (t.kind == ADV_TEST_CONN) {
            bool canTest = (draft_.activeProvider != AiProvider::Off);
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::DlgAdvBtnTestActive), canTest && isTargetHovered(ADV_TEST_CONN), canTest);
            if (!statusText_.empty()) {
                ID2D1Brush* sb = (statusKind_ == 2) ? p.br.success.Get()
                               : ((statusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                p.drawVCentered(statusText_, ui::text::caption(), rFooterStatus_, sb);
            }
        } else if (t.kind == ADV_CANCEL) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), isTargetHovered(ADV_CANCEL));
        } else if (t.kind == ADV_APPLY) {
            p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::Apply), isTargetHovered(ADV_APPLY));
        }
    }
}

AdvancedSettingsDraft AdvancedSettingsDialog::collectDraft() const {
    AdvancedSettingsDraft out = draft_;
    static const char* kAccelVals[4] = { "auto", "gpu", "npu", "cpu" };
    static const char* kFlashVals[3] = { "auto", "on", "off" };
    out.accelMode = kAccelVals[std::max(0, std::min(3, accelIdx_))];
    out.flashAttn = kFlashVals[std::max(0, std::min(2, flashAttnIdx_))];
    out.visionEnabled = visionOn_;

    int ngl = std::atoi(ui::getEditTextUtf8(edGpuLayers_).c_str());
    out.gpuLayers = std::max(0, std::min(999, ngl));
    int ctx = std::atoi(ui::getEditTextUtf8(edCtxSize_).c_str());
    out.ctxSize = std::max(512, std::min(32768, ctx > 0 ? ctx : 4096));
    int p1 = std::atoi(ui::getEditTextUtf8(edPort_).c_str());
    out.port = (p1 > 1024 && p1 < 65535) ? p1 : 18080;
    int p2 = std::atoi(ui::getEditTextUtf8(edTransPort_).c_str());
    out.translatePort = (p2 > 1024 && p2 < 65535 && p2 != out.port) ? p2 : (out.port + 1);

    out.accelDevice = ui::getEditTextUtf8(edDevice_);
    int th = std::atoi(ui::getEditTextUtf8(edCpuThreads_).c_str());
    out.cpuThreads = std::max(0, std::min(256, th));
    std::string exe = ui::getEditTextUtf8(edServerExe_);
    out.serverExe = exe.empty() ? "runtime/llama-server.exe" : exe;

    int to = std::atoi(ui::getEditTextUtf8(edTimeoutMs_).c_str());
    out.timeoutMs = std::max(2000, std::min(60000, to > 0 ? to : 20000));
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
            std::string p = ui::browseForFile(hwnd_, L"Executable (*.exe)\0*.exe\0All Files (*.*)\0*.*\0",
                                              bt.c_str());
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
    auto tryF = [&](const RectF& r, HWND e) -> bool {
        if (!r.empty() && e && IsWindowVisible(e) && IsWindowEnabled(e) && r.contains(x, y)) {
            SetFocus(e);
            return true;
        }
        return false;
    };
    return tryF(rEdGpuLayers_, edGpuLayers_) || tryF(rEdCtxSize_, edCtxSize_) ||
           tryF(rEdPort_, edPort_) || tryF(rEdTransPort_, edTransPort_) ||
           tryF(rEdDevice_, edDevice_) || tryF(rEdCpuThreads_, edCpuThreads_) ||
           tryF(rEdServerExe_, edServerExe_) || tryF(rEdTimeoutMs_, edTimeoutMs_) ||
           tryF(rEdHfMirror_, edHfMirror_) || tryF(rEdHfToken_, edHfToken_);
}

void AdvancedSettingsDialog::startHwProbe(const std::string& serverExe) {
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, serverExe]() {
        HardwareAccelInventory inv = LocalRuntimeManager::probeHardwareAccel(serverExe, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::HwProbe;
        m.ok = inv.probed;
        m.hwInv = std::move(inv);
        { std::lock_guard<std::mutex> lock(mb->mu); mb->items.push_back(std::move(m)); }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_MODAL_DIALOG_ASYNC, 0, 0);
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
    std::string md = draft_.testModel;
    std::string key = draft_.testApiKey;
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
        if (h) PostMessageW(h, WM_APP_MODAL_DIALOG_ASYNC, 0, 0);
    }).detach();
}

void AdvancedSettingsDialog::onAsyncWake() {
    if (!mailbox_) return;
    std::deque<AsyncMsg> batch;
    {
        std::lock_guard<std::mutex> lock(mailbox_->mu);
        batch.swap(mailbox_->items);
    }
    for (auto& m : batch) {
        if (m.type == AsyncMsg::Type::HwProbe) hwInv_ = std::move(m.hwInv);
        else if (m.type == AsyncMsg::Type::TestConn) {
            statusText_ = utf8ToWide(m.text);
            statusKind_ = m.ok ? 2 : 3;
        }
    }
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AdvancedSettingsDialog::onDialogClosed() {
    if (onClosed_) {
        auto cb = std::move(onClosed_);
        cb();
    }
}

} // namespace hoverdict
