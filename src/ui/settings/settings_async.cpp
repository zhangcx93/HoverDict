#include "ui/settings_window.h"
#include "ui/settings/advanced_settings_dialog.h"
#include "ui/settings/settings_presets.h"
#include "ai/ai_client.h"
#include "common/utf8.h"

#include <algorithm>
#include <thread>

namespace hoverdict {

using namespace settings_ui;

void SettingsWindow::rebindDictDownloaderObserver() {
    if (!dictDownloader_ || !mailbox_) return;
    auto mb = mailbox_;
    dictDownloader_->setProgressObserver([mb](const DictDownloadSnapshot& snap) {
        AsyncMsg m;
        m.type = AsyncMsg::Type::DictDownloadUpdate;
        m.ok = snap.ok;
        m.dictDlSnap = snap;
        mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
            return prev.type == AsyncMsg::Type::DictDownloadUpdate && prev.dictDlSnap.active && snap.active;
        });
    });
}

void SettingsWindow::startAsyncModelDelete(const InstalledModel& model, bool deleteFilesOnDisk) {
    if (!modelMgr_ || deleteBusy_.exchange(true, std::memory_order_acq_rel)) return;
    if (deleteThread_.joinable()) deleteThread_.join();
    footerNotice_ = trFmtW(uiLang_, StrId::SetFooterRemovingFmt, utf8ToWide(model.displayName));
    footerNoticeKind_ = 1;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);

    auto mb = mailbox_;
    ModelManager* mgr = modelMgr_;
    auto beforeDel = onBeforeDelete_;
    deleteThread_ = std::thread([this, mb, mgr, beforeDel, model, deleteFilesOnDisk]() {
        if (beforeDel) beforeDel(model);
        uint64_t freed = 0;
        std::string err;
        bool ok = mgr->deleteModel(model.id, deleteFilesOnDisk, &freed, err);
        deleteBusy_.store(false, std::memory_order_release);
        if (!mb || mb->isCancelled()) return;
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

void SettingsWindow::startHardwareProbe() {
    std::string serverExe = workingCfg_.ai.managedLlama.serverExe.empty()
        ? "runtime/llama-server.exe" : workingCfg_.ai.managedLlama.serverExe;
    if (LocalRuntimeManager::tryGetCachedHardwareAccel(serverExe, hwInv_)) {
        if (advDlg_ && advDlg_->isOpen()) advDlg_->updateHardwareInventory(hwInv_);
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb, serverExe]() {
        HardwareAccelInventory inv = LocalRuntimeManager::probeHardwareAccel(serverExe, mb->cancelFlag());
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::HwProbe;
        m.ok = inv.probed;
        m.hwInv = std::move(inv);
        mb->post(std::move(m));
    }).detach();
}

void SettingsWindow::triggerExternalAutoDetect() {
    saveExternalEditsToConfig();
    std::string curEp = trimAscii(workingCfg_.ai.externalEndpoint);
    std::string curKey = workingCfg_.ai.externalApiKey;
    externalStatusText_ = trW(uiLang_, StrId::SetStatusScanningExt);
    externalStatusKind_ = 1;
    InvalidateRect(hwnd_, nullptr, FALSE);
    auto mb = mailbox_;
    if (!mb) return;
    UiLang langSnap = uiLang_;
    std::thread([mb, langSnap, curEp, curKey]() {
        DetectedLocalRuntime det;
        std::string lowCur = toLowerAscii(curEp);
        bool isDefaultLoopback = lowCur.empty() ||
            lowCur.find("127.0.0.1:11434") != std::string::npos ||
            lowCur.find("127.0.0.1:1234") != std::string::npos ||
            lowCur.find("127.0.0.1:8080") != std::string::npos;
        if (!isDefaultLoopback) {
            det = LocalRuntimeManager::probeEndpointModels(curEp, curKey, mb->cancelFlag());
        }
        if (!det.found && !mb->isCancelled()) {
            det = LocalRuntimeManager::probeExternalServers(mb->cancelFlag());
        }
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::AutoDetectExternal;
        m.ok = det.found;
        m.connTarget = (!det.found || det.suggestedVlmModel.empty()) ? 3 : 2;
        if (det.found) {
            if (det.suggestedVlmModel.empty()) {
                m.text = det.runtimeName + " online — no chat models found (run 'ollama pull ...')";
            } else {
                std::string suffix = (det.models.size() > 1)
                    ? (" (" + std::to_string(det.models.size()) + " models)") : "";
                std::wstring detLbl = utf8ToWide(det.runtimeName + " \xC2\xB7 " + det.suggestedVlmModel + suffix);
                m.text = wideToUtf8(trFmtW(langSnap, StrId::SetStatusDetectedFmt, detLbl));
            }
        } else {
            m.text = trUtf8(langSnap, StrId::SetStatusNoExtFound);
        }
        m.endpoint = std::move(det.endpoint);
        m.suggestedModel = std::move(det.suggestedVlmModel);
        mb->post(std::move(m));
    }).detach();
}

void SettingsWindow::triggerProviderTestConnection() {
    if (activeProvider_ == AiProvider::Off) return;
    if (activeProvider_ == AiProvider::ExternalLocal) saveExternalEditsToConfig();
    else if (activeProvider_ == AiProvider::CloudApi) saveCloudEditsToConfig();

    AppConfig preview = buildFinalConfig();
    int target = 0;
    if (activeProvider_ == AiProvider::BuiltinLocal) {
        builtinStatusText_ = trW(uiLang_, StrId::SetStatusTestingBuiltin);
        builtinStatusKind_ = 1;
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        target = 1;
        externalStatusText_ = trW(uiLang_, StrId::SetStatusTestingExt);
        externalStatusKind_ = 1;
    } else {
        target = 2;
        cloudStatusText_ = trW(uiLang_, StrId::SetStatusTestingCloud);
        cloudStatusKind_ = 1;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);

    auto mb = mailbox_;
    if (!mb) return;
    std::string ep = preview.ai.effectivePrimaryEndpoint();
    std::string md = preview.ai.effectivePrimaryModel();
    std::string key = preview.ai.effectivePrimaryApiKey();
    bool testSplit = (target == 1 && preview.ai.effectiveIsSplit());
    std::string trEp = testSplit ? preview.ai.effectiveTranslateEndpoint() : std::string{};
    std::string trMd = testSplit ? preview.ai.effectiveTranslateModel() : std::string{};
    std::string trKey = testSplit ? preview.ai.effectiveTranslateApiKey() : std::string{};
    int testTimeoutMs = std::max(preview.ai.timeoutMs, target == 2 ? 15000 : 30000);
    std::thread([mb, target, ep, md, key, testSplit, trEp, trMd, trKey, testTimeoutMs]() {
        std::string msgStr;
        bool ok = AiClient::testConnection(ep, md, key, msgStr, mb->cancelFlag(), testTimeoutMs);
        if (ok && testSplit && !mb->isCancelled()) {
            std::string trMsg;
            bool trOk = AiClient::testConnection(trEp, trMd, trKey, trMsg, mb->cancelFlag(), testTimeoutMs);
            if (!trOk) {
                ok = false;
                msgStr = "Primary OK, split translator " + trMsg;
            } else {
                msgStr += " (split OK)";
            }
        }
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::TestConn;
        m.connTarget = target;
        m.ok = ok;
        m.text = std::move(msgStr);
        mb->post(std::move(m));
    }).detach();
}

void SettingsWindow::startOfficialDownload(const OfficialModelSpec& spec) {
    if (!modelMgr_ || modelMgr_->isDownloading()) return;
    if (modelMgr_->startDownloadOfficial(spec, workingCfg_.ai.hfMirrorUrl, workingCfg_.ai.hfToken)) {
        dlSnap_ = modelMgr_->downloadState();
        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(spec.displayName), L"0");
        footerNoticeKind_ = 1;
        computeLayout();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::startMarketLookup() {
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
    std::string hfBase = workingCfg_.ai.hfMirrorUrl, hfTok = workingCfg_.ai.hfToken;
    UiLang langSnap = uiLang_;
    std::thread([mb, repoOrQuery, hfBase, hfTok, langSnap]() {
        std::vector<MarketSearchHit> hits;
        std::string err;
        bool ok = ModelManager::searchMarketRepos(repoOrQuery, hfBase, hfTok, hits, err, mb->cancelFlag());
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketSearch;
        m.ok = ok;
        m.text = ok ? wideToUtf8(trFmtW(langSnap, StrId::SetMarketFoundReposFmt, std::to_wstring(hits.size()))) : err;
        m.searchHits = std::move(hits);
        mb->post(std::move(m));
    }).detach();
}

void SettingsWindow::startMarketInspect(const std::string& repoId, const std::string& quantHint) {
    if (marketBusy_) return;
    marketBusy_ = true;
    marketInspect_ = {};
    marketStatus_ = trFmtW(uiLang_, StrId::SetMarketFetchingFilesFmt, utf8ToWide(repoId));
    marketStatusKind_ = 1;
    relayoutAndRepaint();

    auto mb = mailbox_;
    if (!mb) return;
    std::string hfBase = workingCfg_.ai.hfMirrorUrl, hfTok = workingCfg_.ai.hfToken;
    UiLang langSnap = uiLang_;
    std::thread([mb, repoId, quantHint, hfBase, hfTok, langSnap]() {
        MarketRepoInspect insp = ModelManager::inspectMarketRepo(repoId, quantHint, hfBase, hfTok, mb->cancelFlag());
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketInspect;
        m.ok = insp.ok;
        m.text = insp.ok ? wideToUtf8(trFmtW(langSnap, StrId::SetMarketFoundQuantsFmt, std::to_wstring(insp.modelFiles.size()))) : insp.error;
        m.inspect = std::move(insp);
        mb->post(std::move(m));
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
        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(dlSnap_.displayName), L"0");
        footerNoticeKind_ = 1;
        computeLayout();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::drainAsyncMailbox() {
    if (!mailbox_) return;
    auto batch = mailbox_->drain();
    bool needLayout = false;
    for (auto& m : batch) {
        switch (m.type) {
            case AsyncMsg::Type::HwProbe:
                hwInv_ = std::move(m.hwInv);
                if (advDlg_ && advDlg_->isOpen()) advDlg_->updateHardwareInventory(hwInv_);
                break;

            case AsyncMsg::Type::AutoDetectExternal:
                if (m.ok) {
                    bool prev = suppressEditChange_;
                    suppressEditChange_ = true;
                    ui::setEditTextUtf8(edExtEndpoint_, m.endpoint);
                    if (!m.suggestedModel.empty()) ui::setEditTextUtf8(edExtModel_, m.suggestedModel);
                    suppressEditChange_ = prev;
                    saveExternalEditsToConfig();
                    needLayout = true;
                }
                externalStatusText_ = utf8ToWide(m.text);
                externalStatusKind_ = (m.connTarget > 0) ? m.connTarget : (m.ok ? 2 : 3);
                break;

            case AsyncMsg::Type::TestConn: {
                std::wstring& dst = (m.connTarget == 0) ? builtinStatusText_
                                  : (m.connTarget == 1 ? externalStatusText_ : cloudStatusText_);
                int& kind = (m.connTarget == 0) ? builtinStatusKind_
                          : (m.connTarget == 1 ? externalStatusKind_ : cloudStatusKind_);
                dst = utf8ToWide(m.text);
                kind = m.ok ? 2 : 3;
                break;
            }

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
                        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadedModelFmt, utf8ToWide(dlSnap_.displayName));
                        footerNoticeKind_ = 2;
                    } else if (dlSnap_.cancelled) {
                        footerNotice_ = trW(uiLang_, StrId::SetFooterDownloadCancelled);
                        footerNoticeKind_ = 0;
                    } else {
                        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadFailedFmt, utf8ToWide(dlSnap_.error));
                        footerNoticeKind_ = 3;
                    }
                    needLayout = true;
                }
                break;
            }

            case AsyncMsg::Type::DictDownloadUpdate: {
                bool wasActive = dictDlSnap_.active;
                dictDlSnap_ = m.dictDlSnap;
                if (wasActive && !dictDlSnap_.active && dictDlSnap_.finished) {
                    if (dictDlSnap_.ok && !dictDlSnap_.installedPath.empty()) {
                        addDictionaryPath(dictDlSnap_.installedPath);
                        footerNotice_ = L"\x2713 " + utf8ToWide(dictDlSnap_.displayName);
                        footerNoticeKind_ = 2;
                    } else if (dictDlSnap_.cancelled) {
                        footerNotice_ = trW(uiLang_, StrId::Cancel);
                        footerNoticeKind_ = 0;
                    } else {
                        footerNotice_ = utf8ToWide(dictDlSnap_.error);
                        footerNoticeKind_ = 3;
                    }
                    needLayout = true;
                }
                break;
            }

            case AsyncMsg::Type::DeleteDone:
                if (m.ok) {
                    std::string prevVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_) : savedCfg_.ai.activeVisionModelId;
                    std::string prevTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;
                    if (m.deletedModelId == prevVid || m.deletedModelId == prevTid ||
                        m.deletedModelId == savedCfg_.ai.activeVisionModelId || m.deletedModelId == savedCfg_.ai.activeTranslateModelId) {
                        deletedActiveModel_ = true;
                    }
                    if (selectedVisionId_ == m.deletedModelId) selectedVisionId_.clear();
                    if (selectedTranslateId_ == m.deletedModelId) selectedTranslateId_.clear();
                    refreshInstalledModels();
                    if (selectedVisionId_.empty()) {
                        for (const auto& inst : installedModels_) {
                            if (inst.hasVision()) { selectedVisionId_ = inst.id; break; }
                        }
                    }
                    if (activeProvider_ == AiProvider::BuiltinLocal) applyBuiltinSelectionToWorkingConfig();
                    footerNotice_ = m.deletedFilesOnDisk
                        ? trFmtW(uiLang_, StrId::SetFooterDeletedFreedFmt, utf8ToWide(m.deletedDisplayName), utf8ToWide(formatBytesHuman(m.freedBytes)))
                        : trFmtW(uiLang_, StrId::SetFooterRemovedFromLibFmt, utf8ToWide(m.deletedDisplayName));
                    footerNoticeKind_ = 2;
                    needLayout = true;
                } else {
                    footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDeleteFailedFmt,
                                           utf8ToWide(m.text.empty() ? "Could not remove model files" : m.text));
                    footerNoticeKind_ = 3;
                }
                break;
        }
    }
    if (needLayout) {
        computeLayout();
        positionNativeEdits();
    }
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

} // namespace hoverdict
