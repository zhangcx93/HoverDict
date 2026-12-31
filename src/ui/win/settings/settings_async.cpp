#include "ui/win/settings_window.h"
#include "ui/settings_presets.h"
#include "ai/ai_client.h"
#include "ai/ai_decision.h"
#include "audio/tts_cloud.h"
#include "caption/caption_client.h"
#include "common/utf8.h"

#include <algorithm>
#include <thread>

namespace hoverdict {

using namespace settings_ui;

void SettingsWindow::detachAllObservers() {
    if (modelMgr_ && modelObsToken_ != 0) {
        modelMgr_->removeProgressObserver(modelObsToken_);
        modelObsToken_ = 0;
    }
    if (dictDownloader_ && dictObsToken_ != 0) {
        dictDownloader_->removeProgressObserver(dictObsToken_);
        dictObsToken_ = 0;
    }
    if (updateMgr_ && updateObsToken_ != 0) {
        updateMgr_->removeObserver(updateObsToken_);
        updateObsToken_ = 0;
    }
}

void SettingsWindow::rebindModelManagerObserver() {
    if (!modelMgr_) return;
    if (modelObsToken_ != 0) {
        modelMgr_->removeProgressObserver(modelObsToken_);
        modelObsToken_ = 0;
    }
    if (!mailbox_) return;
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

void SettingsWindow::rebindDictDownloaderObserver() {
    if (!dictDownloader_) return;
    if (dictObsToken_ != 0) {
        dictDownloader_->removeProgressObserver(dictObsToken_);
        dictObsToken_ = 0;
    }
    if (!mailbox_) return;
    auto mb = mailbox_;
    dictObsToken_ = dictDownloader_->addProgressObserver([mb](const DictDownloadSnapshot& snap) {
        AsyncMsg m;
        m.type = AsyncMsg::Type::DictDownloadUpdate;
        m.ok = snap.ok;
        m.dictDlSnap = snap;
        mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
            return prev.type == AsyncMsg::Type::DictDownloadUpdate && prev.dictDlSnap.active && snap.active;
        });
    });
}

void SettingsWindow::startHardwareProbe() {
    std::string serverExe = workingCfg_.ai.managedLlama.serverExe.empty()
        ? "runtime/llama-server.exe" : workingCfg_.ai.managedLlama.serverExe;
    if (LocalRuntimeManager::tryGetCachedHardwareAccel(serverExe, hwInv_)) {
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    auto mb = mailbox_;
    if (!mb) return;
    asyncTasks_.spawn([mb, serverExe]() {
        HardwareAccelInventory inv = LocalRuntimeManager::probeHardwareAccel(serverExe, mb->cancelFlag());
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::HwProbe;
        m.ok = inv.probed;
        m.hwInv = std::move(inv);
        mb->post(std::move(m));
    });
}

void SettingsWindow::startStorageScan(bool scanModels, bool scanDictSizes) {
    auto mb = mailbox_;
    if (!mb || (!scanModels && !scanDictSizes)) return;
    ModelManager* mgr = scanModels ? modelMgr_ : nullptr;
    std::vector<std::string> pathsSnap;
    if (scanDictSizes) {
        pathsSnap = dictPaths();
    }
    asyncTasks_.spawn([mb, mgr, scanModels, scanDictSizes, pathsSnap = std::move(pathsSnap)]() {
        AsyncMsg m;
        m.type = AsyncMsg::Type::StorageScan;
        m.ok = true;
        if (scanModels && mgr) {
            m.modelScan = settings_ui::scanModelsOnWorker(mgr, false);
            m.hasModelScan = true;
        }
        if (scanDictSizes && !pathsSnap.empty() && !mb->isCancelled()) {
            m.dictSizes = settings_ui::statDictFileSizesOnWorker(pathsSnap);
            m.hasDictSizes = true;
        }
        if (mb->isCancelled()) return;
        mb->post(std::move(m));
    });
}

void SettingsWindow::triggerExternalAutoDetect() {
    std::string curEp = trimAscii(workingCfg_.ai.externalEndpoint);
    std::string curKey = workingCfg_.ai.externalApiKey;
    externalStatusText_ = trW(uiLang_, StrId::SetStatusScanningExt);
    externalStatusKind_ = 1;
    InvalidateRect(hwnd_, nullptr, FALSE);
    auto mb = mailbox_;
    if (!mb) return;
    UiLang langSnap = uiLang_;
    const uint64_t reqGen = ++asyncReqGen_;
    asyncTasks_.spawn([mb, langSnap, curEp, curKey, reqGen]() {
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
        m.reqGen = reqGen;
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
        m.suggestedAsrModel = std::move(det.suggestedAsrModel);
        m.suggestedTtsModel = std::move(det.suggestedTtsModel);
        mb->post(std::move(m));
    });
}

void SettingsWindow::triggerProviderTestConnection() {
    if (activeProvider_ == AiProvider::Off) return;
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
        if (cloudApiMode_ != CloudApiMode::Custom && trimAscii(preview.ai.cloudApiKey).empty()) {
            cloudStatusText_ = trW(uiLang_, StrId::SetStatusNeedApiKey);
            cloudStatusKind_ = 3;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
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
    bool testExtAsr = (target == 1 && toLowerAscii(trimAscii(preview.ai.externalAsrMode)) == "external");
    bool testExtTts = (target == 1 && toLowerAscii(trimAscii(preview.ai.externalTtsMode)) == "external");
    bool testCloudFast = (target == 2 && preview.ai.cloudFastPipeline);
    std::string cloudTrMd = testCloudFast ? trimAscii(preview.ai.cloudTranslateModel) : std::string{};
    std::string cloudDecMd = testCloudFast ? trimAscii(preview.ai.cloudDecisionModel) : std::string{};
    int testTimeoutMs = std::max(preview.ai.timeoutMs, target == 2 ? 15000 : 30000);
    const uint64_t reqGen = ++asyncReqGen_;
    asyncTasks_.spawn([mb, target, reqGen, preview, ep, md, key, testSplit, trEp, trMd, trKey,
                       testExtAsr, testExtTts, cloudTrMd, cloudDecMd, testTimeoutMs]() {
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
        if (ok && testExtAsr && !mb->isCancelled()) {
            std::string asrErr;
            if (!testExternalAsrConnection(preview, asrErr, mb->cancelFlag(), std::min(testTimeoutMs, 12000))) {
                ok = false;
                msgStr = "Primary OK, ASR failed (" + asrErr + ")";
            } else {
                msgStr += " \xC2\xB7 ASR OK";
            }
        }
        if (ok && testExtTts && !mb->isCancelled()) {
            TtsStreamResult ttsRes = synthesizeCloudTtsStream(
                TtsCloudConfig::fromAppConfig(preview), "Hi", nullptr, mb->cancelFlag(), "-");
            if (!ttsRes.ok) {
                ok = false;
                msgStr = "Primary OK, TTS failed (" + ttsRes.error + ")";
            } else {
                msgStr += " \xC2\xB7 TTS OK";
            }
        }
        if (ok && !cloudTrMd.empty() && cloudTrMd != md && !mb->isCancelled()) {
            std::string trMsg;
            bool trOk = AiClient::testConnection(ep, cloudTrMd, key, trMsg, mb->cancelFlag(), testTimeoutMs);
            if (!trOk) {
                ok = false;
                msgStr = "Primary OK, translator " + trMsg;
            } else {
                msgStr += " · Translate OK";
            }
        }
        const bool distinctDec = !cloudDecMd.empty() &&
            (isGeminiDecisionsTarget(ep, cloudDecMd) || isBailianDecisionsTarget(ep, cloudDecMd) ||
             (cloudDecMd != md && cloudDecMd != cloudTrMd));
        if (ok && distinctDec && !mb->isCancelled()) {
            std::string decMsg;
            bool decOk = testDecisionConnection(ep, cloudDecMd, key, decMsg, mb->cancelFlag(), std::min(testTimeoutMs, 10000));
            if (!decOk) {
                ok = false;
                msgStr = "Primary OK, decision " + decMsg;
            } else {
                msgStr += " · Decision OK";
            }
        }
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::TestConn;
        m.connTarget = target;
        m.reqGen = reqGen;
        m.ok = ok;
        m.text = std::move(msgStr);
        mb->post(std::move(m));
    });
}

void SettingsWindow::drainAsyncMailbox() {
    if (!mailbox_) return;
    auto batch = mailbox_->drain();
    bool needLayout = false;
    for (auto& m : batch) {
        switch (m.type) {
            case AsyncMsg::Type::StorageScan:
                if (m.hasModelScan) {
                    installedModels_ = std::move(m.modelScan.models);
                    totalStorageBytes_ = m.modelScan.totalStorageBytes;
                    if (!userPickedBuiltinModel_) {
                        selectedVisionId_ = modelMgr_ ? modelMgr_->matchActiveVisionId(workingCfg_, installedModels_)
                                                      : workingCfg_.ai.activeVisionModelId;
                        selectedTranslateId_ = modelMgr_ ? modelMgr_->matchActiveTranslateId(workingCfg_, installedModels_)
                                                         : workingCfg_.ai.activeTranslateModelId;
                        if (!selectedSpeechId_.empty()) {
                            const auto* sm = findInstalledById(selectedSpeechId_);
                            if (!sm || sm->role != ModelRole::SpeechRecognition) selectedSpeechId_.clear();
                        }
                        if (!selectedTtsId_.empty()) {
                            const auto* tm = findInstalledById(selectedTtsId_);
                            if (!tm || tm->role != ModelRole::TextToSpeech) selectedTtsId_.clear();
                        }
                        if (selectedVisionId_.empty()) {
                            for (const auto& inst : installedModels_) {
                                if (inst.hasVision()) { selectedVisionId_ = inst.id; break; }
                            }
                        }
                    } else {
                        if (!selectedVisionId_.empty() && !findInstalledById(selectedVisionId_)) selectedVisionId_.clear();
                        if (!selectedTranslateId_.empty() && !findInstalledById(selectedTranslateId_)) selectedTranslateId_.clear();
                        if (!selectedSpeechId_.empty() && !findInstalledById(selectedSpeechId_)) selectedSpeechId_.clear();
                        if (!selectedTtsId_.empty() && !findInstalledById(selectedTtsId_)) selectedTtsId_.clear();
                        if (selectedVisionId_.empty()) {
                            for (const auto& inst : installedModels_) {
                                if (inst.hasVision()) { selectedVisionId_ = inst.id; break; }
                            }
                        }
                    }
                    if (activeProvider_ == AiProvider::BuiltinLocal) applyBuiltinSelectionToWorkingConfig();
                    invalidateDirtyCache();
                    if (activeTab_ == Tab::AiSetup) needLayout = true;
                }
                if (m.hasDictSizes) {
                    for (auto& d : dicts_) {
                        std::string norm = d.path;
                        std::replace(norm.begin(), norm.end(), '\\', '/');
                        auto it = m.dictSizes.find(toLowerAscii(norm));
                        if (it != m.dictSizes.end()) d.sizeBytes = it->second;
                    }
                }
                break;

            case AsyncMsg::Type::HwProbe:
                hwInv_ = std::move(m.hwInv);
                break;

            case AsyncMsg::Type::AutoDetectExternal:
                if (m.reqGen != 0 && m.reqGen != asyncReqGen_) break;
                if (m.ok) {
                    workingCfg_.ai.externalEndpoint = m.endpoint;
                    if (!m.suggestedModel.empty()) workingCfg_.ai.externalModel = m.suggestedModel;
                    if (!m.suggestedAsrModel.empty() && trimAscii(workingCfg_.ai.externalAsrModel).empty()) {
                        workingCfg_.ai.externalAsrModel = m.suggestedAsrModel;
                    }
                    if (!m.suggestedTtsModel.empty() && trimAscii(workingCfg_.ai.externalTtsModel).empty()) {
                        workingCfg_.ai.externalTtsModel = m.suggestedTtsModel;
                    }
                    syncExternalEditsFromConfig();
                    invalidateDirtyCache();
                    needLayout = true;
                }
                externalStatusText_ = utf8ToWide(m.text);
                externalStatusKind_ = (m.connTarget > 0) ? m.connTarget : (m.ok ? 2 : 3);
                break;

            case AsyncMsg::Type::TestConn: {
                if (m.reqGen != 0 && m.reqGen != asyncReqGen_) break;
                std::wstring& dst = (m.connTarget == 0) ? builtinStatusText_
                                  : (m.connTarget == 1 ? externalStatusText_ : cloudStatusText_);
                int& kind = (m.connTarget == 0) ? builtinStatusKind_
                          : (m.connTarget == 1 ? externalStatusKind_ : cloudStatusKind_);
                dst = utf8ToWide(m.text);
                kind = m.ok ? 2 : 3;
                break;
            }

            case AsyncMsg::Type::DownloadUpdate: {
                bool wasActive = dlSnap_.active;
                dlSnap_ = m.dlSnap;
                if (wasActive && !dlSnap_.active && dlSnap_.finished) {
                    refreshInstalledModels();
                    if (dlSnap_.ok) {
                        if (selectedVisionId_.empty()) {
                            for (const auto& inst : installedModels_) {
                                if (inst.hasVision()) { selectedVisionId_ = inst.id; break; }
                            }
                            if (activeProvider_ == AiProvider::BuiltinLocal) applyBuiltinSelectionToWorkingConfig();
                        }
                        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadedModelFmt, utf8ToWide(dlSnap_.displayName));
                        footerNoticeKind_ = 2;
                    } else if (dlSnap_.cancelled) {
                        footerNotice_ = trW(uiLang_, StrId::SetFooterDownloadCancelled);
                        footerNoticeKind_ = 0;
                    } else {
                        footerNotice_ = trFmtW(uiLang_, StrId::SetFooterDownloadFailedFmt, utf8ToWide(dlSnap_.error));
                        footerNoticeKind_ = 3;
                    }
                    invalidateDirtyCache();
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
                    invalidateDirtyCache();
                    needLayout = true;
                }
                break;
            }

            case AsyncMsg::Type::ModelDeleted:
                onModelsChangedFromLibrary(m.text);
                break;

            case AsyncMsg::Type::UpdateState: {
                bool phaseChanged = (updateSnap_.phase != m.updateSnap.phase ||
                                     updateSnap_.changelogs.size() != m.updateSnap.changelogs.size() ||
                                     updateSnap_.latestVersion != m.updateSnap.latestVersion);
                updateSnap_ = std::move(m.updateSnap);
                if (phaseChanged && activeTab_ == Tab::About) needLayout = true;
                break;
            }

            case AsyncMsg::Type::SystemVoicesLoaded:
            case AsyncMsg::Type::GeminiVoicesLoaded:
            case AsyncMsg::Type::VoicePreviewState:
                handleVoicePreviewAsyncMsg(m);
                break;
        }
    }
    if (needLayout) {
        hoveredTargetIdx_ = -1;
        computeLayout();
        positionNativeEdits();
    }
    asyncTasks_.reapFinished();
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

} // namespace hoverdict
