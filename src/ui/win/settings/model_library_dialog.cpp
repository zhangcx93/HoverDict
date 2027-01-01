#include "ui/win/settings/model_library_dialog.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <shellapi.h>

#include <algorithm>
#include <thread>

namespace hoverdict {

ModelLibraryDialog::~ModelLibraryDialog() {
    close();
    waitForBackgroundTasks();
}

void ModelLibraryDialog::waitForBackgroundTasks() {
    asyncTasks_.joinAll();
}

void ModelLibraryDialog::selectSubTabForQa(int subTab) {
    if (subTab < 0 || subTab > 2) return;
    subTab_ = subTab;
    scrollY_ = 0.0f;
    if (subTab_ == 0) refreshInstalledModels();
    relayoutAndRepaint();
}

bool ModelLibraryDialog::show(HINSTANCE hInst,
                              HWND owner,
                              bool dark,
                              UiLang uiLang,
                              ModelManager* modelMgr,
                              const AppConfig& savedCfg,
                              const std::string& hfMirrorUrl,
                              const std::string& hfToken,
                              ModelsChangedCallback onModelsChanged,
                              MirrorChangedCallback onMirrorChanged,
                              BeforeDeleteCallback onBeforeDelete,
                              ClosedCallback onClosed,
                              ModelsChangedCallback onBackgroundDeleteDone) {
    modelMgr_ = modelMgr;
    savedCfg_ = savedCfg;
    hfMirrorUrl_ = hfMirrorUrl.empty() ? "https://huggingface.co" : hfMirrorUrl;
    hfToken_ = hfToken;
    mirrorIdx_ = (toLowerAscii(hfMirrorUrl_).find("hf-mirror.com") != std::string::npos) ? 1 : 0;

    onModelsChanged_ = std::move(onModelsChanged);
    onMirrorChanged_ = std::move(onMirrorChanged);
    onBeforeDelete_ = std::move(onBeforeDelete);
    onBackgroundDeleteDone_ = std::move(onBackgroundDeleteDone);

    subTab_ = 0;
    catalogFilter_ = 0;
    scrollY_ = 0.0f;
    marketBusy_ = false;
    marketStatus_.clear();
    marketStatusKind_ = 0;
    marketSearchHits_.clear();
    marketInspect_ = {};
    selectedQuantIdx_ = 0;
    noticeText_.clear();
    noticeKind_ = 0;
    dlSnap_ = modelMgr_ ? modelMgr_->downloadState() : DownloadStateSnapshot{};

    mailbox_ = std::make_shared<settings_ui::AsyncMailbox<AsyncMsg>>(WM_APP_MODAL_DIALOG_ASYNC);
    refreshInstalledModels();
    std::wstring dlgTitle = trW(uiLang, StrId::SetTabModelLibrary);
    bool ok = createModalWindow(hInst, owner, L"HoverDict_ModelLibraryDlg", dlgTitle.c_str(),
                                780.0f, 620.0f, dark, uiLang, std::move(onClosed));
    if (ok && mailbox_) {
        mailbox_->attach(hwnd_);
        if (modelMgr_) {
            if (modelObsToken_ != 0) modelMgr_->removeProgressObserver(modelObsToken_);
            auto mb = mailbox_;
            modelObsToken_ = modelMgr_->addProgressObserver([mb](const DownloadStateSnapshot& snap) {
                AsyncMsg m;
                m.type = AsyncMsg::Type::DownloadUpdate;
                m.ok = snap.ok;
                m.dlSnap = snap;
                mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
                    return prev.type == AsyncMsg::Type::DownloadUpdate && prev.dlSnap.active && snap.active;
                });
            });
        }
    }
    return ok;
}

void ModelLibraryDialog::refreshInstalledModels() {
    if (!modelMgr_ || !mailbox_) return;
    auto mb = mailbox_;
    ModelManager* mgr = modelMgr_;
    asyncTasks_.spawn([mb, mgr]() {
        auto scan = settings_ui::scanModelsOnWorker(mgr, true);
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::InstalledScan;
        m.ok = true;
        m.scan = std::move(scan);
        mb->post(std::move(m));
    });
}

const InstalledModel* ModelLibraryDialog::findInstalledById(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& m : installedModels_) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

void ModelLibraryDialog::onCreateControls() {
    std::wstring cue = trW(uiLang_, StrId::CueMarketQuery);
    edMarketQuery_ = makeEdit(4701, 0, cue.c_str());
}

void ModelLibraryDialog::onDestroyControls() {
    if (manualDlg_) { manualDlg_->close(); manualDlg_.reset(); }
    if (deleteDlg_) { deleteDlg_->close(); deleteDlg_.reset(); }
    if (modelMgr_ && modelObsToken_ != 0) {
        modelMgr_->removeProgressObserver(modelObsToken_);
        modelObsToken_ = 0;
    }
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    edMarketQuery_ = nullptr;
}

void ModelLibraryDialog::openAddManualDialog() {
    if (!hwnd_) return;
    if (manualDlg_ && manualDlg_->isOpen()) { SetForegroundWindow(manualDlg_->hwnd()); return; }

    manualDlg_ = std::make_unique<AddManualModelDialog>();
    manualDlg_->show(
        hInst_, hwnd_, dark_,
        [this](const std::string& name, const std::string& mp, const std::string& mm,
               ModelRole role, bool isDedicatedMt, std::string& outErr) -> bool {
            if (!modelMgr_) { outErr = "Model manager unavailable"; return false; }
            std::string newId;
            if (!modelMgr_->addManualModel(name, mp, mm, role, isDedicatedMt, newId, outErr)) return false;
            refreshInstalledModels();
            if (onModelsChanged_) onModelsChanged_("");
            noticeText_ = trW(uiLang_, StrId::SetFooterAddedManual);
            noticeKind_ = 2;
            relayoutAndRepaint();
            return true;
        },
        nullptr, uiLang_);
}

void ModelLibraryDialog::openConfirmDeleteDialog(const InstalledModel& model) {
    if (!hwnd_) return;
    if (deleteDlg_ && deleteDlg_->isOpen()) { SetForegroundWindow(deleteDlg_->hwnd()); return; }

    deleteDlg_ = std::make_unique<ConfirmDeleteDialog>();
    deleteDlg_->show(
        hInst_, hwnd_, dark_, model,
        [this, model](bool deleteFilesOnDisk, std::string& outErr) -> bool {
            if (!modelMgr_) { outErr = "Model manager unavailable"; return false; }
            if (deleteBusy_->load(std::memory_order_acquire)) {
                outErr = "Another model deletion is already in progress";
                return false;
            }
            startAsyncModelDelete(model, deleteFilesOnDisk);
            return true;
        },
        nullptr, uiLang_);
}

void ModelLibraryDialog::startAsyncModelDelete(const InstalledModel& model, bool deleteFilesOnDisk) {
    if (!modelMgr_ || deleteBusy_->exchange(true, std::memory_order_acq_rel)) return;
    noticeText_ = trFmtW(uiLang_, StrId::SetFooterRemovingFmt, utf8ToWide(model.displayName));
    noticeKind_ = 1;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);

    auto mb = mailbox_;
    auto busyFlag = deleteBusy_;
    ModelManager* mgr = modelMgr_;
    auto beforeDel = onBeforeDelete_;
    auto bgDelDone = onBackgroundDeleteDone_;
    asyncTasks_.spawn([mb, busyFlag, mgr, beforeDel, bgDelDone, model, deleteFilesOnDisk]() {
        if (beforeDel) beforeDel(model);
        uint64_t freed = 0;
        std::string err;
        bool ok = mgr->deleteModel(model.id, deleteFilesOnDisk, &freed, err);
        busyFlag->store(false, std::memory_order_release);
        if (!mb || mb->isCancelled()) {
            if (ok && bgDelDone) bgDelDone(model.id);
            return;
        }
        AsyncMsg m;
        m.type = AsyncMsg::Type::DeleteDone;
        m.ok = ok;
        m.text = err;
        m.deletedModelId = model.id;
        m.deletedDisplayName = model.displayName;
        m.freedBytes = freed;
        m.deletedFilesOnDisk = deleteFilesOnDisk;
        mb->post(std::move(m));
    });
}

void ModelLibraryDialog::startOfficialDownload(const OfficialModelSpec& spec) {
    if (!modelMgr_ || modelMgr_->isDownloading()) return;
    if (modelMgr_->startDownloadOfficial(spec, hfMirrorUrl_, hfToken_)) {
        dlSnap_ = modelMgr_->downloadState();
        noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(spec.displayName), L"0");
        noticeKind_ = 1;
        relayoutAndRepaint();
    }
}

void ModelLibraryDialog::startMarketLookup() {
    if (marketBusy_) return;
    std::string repoOrQuery, quantHint;
    parseMarketInput(ui::getEditTextUtf8(edMarketQuery_), repoOrQuery, quantHint);
    if (repoOrQuery.empty()) {
        marketStatus_ = trW(uiLang_, StrId::SetMarketEnterRepoHint);
        marketStatusKind_ = 3;
        relayoutAndRepaint();
        return;
    }
    if (repoOrQuery.find('/') != std::string::npos) {
        startMarketInspect(repoOrQuery, quantHint);
        return;
    }

    marketBusy_ = true;
    marketSearchHits_.clear();
    marketInspect_ = {};
    marketStatus_ = trW(uiLang_, StrId::SetMarketSearching);
    marketStatusKind_ = 1;
    relayoutAndRepaint();

    auto mb = mailbox_;
    if (!mb) return;
    std::string hfBase = hfMirrorUrl_, hfTok = hfToken_;
    UiLang langSnap = uiLang_;
    auto lease = marketReqSlot_.restart(mb->cancelFlag());
    asyncTasks_.spawn([mb, lease, repoOrQuery, hfBase, hfTok, langSnap]() {
        std::vector<MarketSearchHit> hits;
        std::string err;
        bool ok = ModelManager::searchMarketRepos(repoOrQuery, hfBase, hfTok, hits, err, lease.flag());
        if (lease.isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketSearch;
        m.reqGen = lease.gen;
        m.ok = ok;
        m.text = ok ? wideToUtf8(trFmtW(langSnap, StrId::SetMarketFoundReposFmt, std::to_wstring(hits.size()))) : err;
        m.searchHits = std::move(hits);
        mb->post(std::move(m));
    });
}

void ModelLibraryDialog::startMarketInspect(const std::string& repoId, const std::string& quantHint) {
    if (marketBusy_) return;
    marketBusy_ = true;
    marketInspect_ = {};
    marketStatus_ = trFmtW(uiLang_, StrId::SetMarketFetchingFilesFmt, utf8ToWide(repoId));
    marketStatusKind_ = 1;
    relayoutAndRepaint();

    auto mb = mailbox_;
    if (!mb) return;
    std::string hfBase = hfMirrorUrl_, hfTok = hfToken_;
    UiLang langSnap = uiLang_;
    auto lease = marketReqSlot_.restart(mb->cancelFlag());
    asyncTasks_.spawn([mb, lease, repoId, quantHint, hfBase, hfTok, langSnap]() {
        MarketRepoInspect insp = ModelManager::inspectMarketRepo(repoId, quantHint, hfBase, hfTok, lease.flag());
        if (lease.isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketInspect;
        m.reqGen = lease.gen;
        m.ok = insp.ok;
        m.text = insp.ok ? wideToUtf8(trFmtW(langSnap, StrId::SetMarketFoundQuantsFmt, std::to_wstring(insp.modelFiles.size()))) : insp.error;
        m.inspect = std::move(insp);
        mb->post(std::move(m));
    });
}

void ModelLibraryDialog::startMarketDownload() {
    if (!modelMgr_ || modelMgr_->isDownloading() || !marketInspect_.ok || marketInspect_.modelFiles.empty()) return;
    int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
    const auto& mf = marketInspect_.modelFiles[qi];

    // Automatically include mmproj when available and auto-detect dedicated MT models.
    std::string mmFile;
    uint64_t total = mf.sizeBytes;
    if (!marketInspect_.mmprojFiles.empty()) {
        int mi = std::max(0, std::min<int>(marketInspect_.defaultMmprojIdx, static_cast<int>(marketInspect_.mmprojFiles.size()) - 1));
        mmFile = marketInspect_.mmprojFiles[mi].filename;
        total += marketInspect_.mmprojFiles[mi].sizeBytes;
    }
    const std::string roleHint = marketInspect_.repoId + " " + mf.filename;
    ModelRole role = isTtsModelName(roleHint)
        ? ModelRole::TextToSpeech
        : (isSpeechModelName(roleHint)
            ? ModelRole::SpeechRecognition
            : (mmFile.empty() ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate));
    if (modelMgr_->startDownloadCustom(marketInspect_.repoId, "", mf.filename, mmFile, total,
                                       role, marketInspect_.suggestedDedicatedMt, hfMirrorUrl_, hfToken_)) {
        dlSnap_ = modelMgr_->downloadState();
        noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(dlSnap_.displayName), L"0");
        noticeKind_ = 1;
        relayoutAndRepaint();
    }
}

void ModelLibraryDialog::onClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case MLACT_ADD_LOCAL:
            openAddManualDialog();
            break;
        case MLACT_OPEN_FOLDER:
            if (modelMgr_) {
                std::wstring dir = modelMgr_->modelsDir();
                CreateDirectoryW(dir.c_str(), nullptr);
                ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        case MLACT_SUBTAB:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != subTab_) {
                subTab_ = ct.index;
                scrollY_ = 0.0f;
                if (subTab_ == 0) refreshInstalledModels();
                relayoutAndRepaint();
            }
            break;
        case MLACT_MIRROR_SEG:
            if ((ct.index == 0 || ct.index == 1) && ct.index != mirrorIdx_) {
                mirrorIdx_ = ct.index;
                hfMirrorUrl_ = (mirrorIdx_ == 1) ? "https://hf-mirror.com" : "https://huggingface.co";
                if (onMirrorChanged_) onMirrorChanged_(hfMirrorUrl_);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case MLACT_INSTALLED_DELETE:
            if (ct.index >= 0 && ct.index < static_cast<int>(installedModels_.size())) {
                openConfirmDeleteDialog(installedModels_[ct.index]);
            }
            break;
        case MLACT_CATALOG_FILTER:
            if (ct.index >= 0 && ct.index <= 4 && ct.index != catalogFilter_) {
                catalogFilter_ = ct.index;
                scrollY_ = 0.0f;
                relayoutAndRepaint();
            }
            break;
        case MLACT_CATALOG_DOWNLOAD: {
            const auto& cat = getOfficialModelCatalog();
            if (ct.index >= 0 && ct.index < static_cast<int>(cat.size())) {
                startOfficialDownload(cat[ct.index]);
            }
            break;
        }
        case MLACT_CATALOG_CANCEL_DL:
            if (modelMgr_) modelMgr_->cancelDownload();
            dlSnap_ = modelMgr_ ? modelMgr_->downloadState() : DownloadStateSnapshot{};
            relayoutAndRepaint();
            break;
        case MLACT_MARKET_LOOKUP:
            startMarketLookup();
            break;
        case MLACT_MARKET_INSPECT_HIT:
            if (ct.index >= 0 && ct.index < static_cast<int>(marketSearchHits_.size())) {
                startMarketInspect(marketSearchHits_[ct.index].repoId, "");
            }
            break;
        case MLACT_MARKET_SELECT_QUANT:
            if (ct.index >= 0 && ct.index < static_cast<int>(marketInspect_.modelFiles.size())) {
                selectedQuantIdx_ = ct.index;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case MLACT_MARKET_DOWNLOAD:
            startMarketDownload();
            break;
        case MLACT_DONE:
            close();
            break;
        default:
            break;
    }
}

bool ModelLibraryDialog::onClickEditFrame(float x, float y) {
    if (subTab_ != 2 || y < rBodyView_.top || y > rBodyView_.bottom) return false;
    return editHost_.focusAt({ { rEdMarketQuery_, edMarketQuery_ } }, x, y);
}

void ModelLibraryDialog::onEditEnter(HWND editHwnd) {
    if (editHwnd == edMarketQuery_) startMarketLookup();
}

void ModelLibraryDialog::onMouseWheel(int delta) {
    if (applyScrollWheel(scrollY_, maxScrollY_, delta)) {
        relayoutAndRepaint();
    }
}

void ModelLibraryDialog::onAsyncWake() {
    if (!mailbox_) return;
    auto batch = mailbox_->drain();
    bool needLayout = false;
    for (auto& m : batch) {
        switch (m.type) {
            case AsyncMsg::Type::InstalledScan:
                installedModels_ = std::move(m.scan.models);
                totalStorageBytes_ = m.scan.totalStorageBytes;
                freeDiskBytes_ = m.scan.freeDiskBytes;
                needLayout = true;
                break;

            case AsyncMsg::Type::MarketSearch:
                if (m.reqGen != 0 && !marketReqSlot_.isCurrent(m.reqGen)) break;
                marketBusy_ = false;
                marketSearchHits_ = std::move(m.searchHits);
                marketStatus_ = utf8ToWide(m.text);
                marketStatusKind_ = m.ok ? 2 : 3;
                needLayout = true;
                break;

            case AsyncMsg::Type::MarketInspect:
                if (m.reqGen != 0 && !marketReqSlot_.isCurrent(m.reqGen)) break;
                marketBusy_ = false;
                marketInspect_ = std::move(m.inspect);
                selectedQuantIdx_ = std::max(0, marketInspect_.defaultModelIdx);
                marketStatus_ = utf8ToWide(m.text);
                marketStatusKind_ = m.ok ? 2 : 3;
                needLayout = true;
                break;

            case AsyncMsg::Type::DownloadUpdate: {
                bool wasActive = dlSnap_.active;
                dlSnap_ = m.dlSnap;
                if (wasActive && !dlSnap_.active && dlSnap_.finished) {
                    refreshInstalledModels();
                    if (onModelsChanged_) onModelsChanged_("");
                    if (dlSnap_.ok) {
                        noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadedModelFmt, utf8ToWide(dlSnap_.displayName));
                        noticeKind_ = 2;
                    } else if (dlSnap_.cancelled) {
                        noticeText_ = trW(uiLang_, StrId::SetFooterDownloadCancelled);
                        noticeKind_ = 0;
                    } else {
                        noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadFailedFmt, utf8ToWide(dlSnap_.error));
                        noticeKind_ = 3;
                    }
                    needLayout = true;
                }
                break;
            }

            case AsyncMsg::Type::DeleteDone:
                if (m.ok) {
                    refreshInstalledModels();
                    if (onModelsChanged_) onModelsChanged_(m.deletedModelId);
                    noticeText_ = m.deletedFilesOnDisk
                        ? trFmtW(uiLang_, StrId::SetFooterDeletedFreedFmt, utf8ToWide(m.deletedDisplayName), utf8ToWide(formatBytesHuman(m.freedBytes)))
                        : trFmtW(uiLang_, StrId::SetFooterRemovedFromLibFmt, utf8ToWide(m.deletedDisplayName));
                    noticeKind_ = 2;
                    needLayout = true;
                } else {
                    noticeText_ = trFmtW(uiLang_, StrId::SetFooterDeleteFailedFmt,
                                         utf8ToWide(m.text.empty() ? "Could not remove model files" : m.text));
                    noticeKind_ = 3;
                }
                break;
        }
    }
    if (needLayout) {
        hoveredTargetIdx_ = -1;
        onComputeLayout();
        onPositionEdits();
    }
    asyncTasks_.reapFinished();
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

} // namespace hoverdict
