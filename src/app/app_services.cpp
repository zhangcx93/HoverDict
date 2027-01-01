#include "app/app_services.h"

#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "platform/platform.h"
#include "ui/theme_tokens.h"

namespace hoverdict {

void ActiveModelsGuard::update(const AppConfig& cfg) {
    std::lock_guard<std::mutex> lock(mu_);
    primPath_ = toLowerAscii(cfg.ai.managedLlama.modelPath);
    transPath_ = toLowerAscii(cfg.ai.managedLlama.translateModelPath);
    visId_ = cfg.ai.activeVisionModelId;
    transId_ = cfg.ai.activeTranslateModelId;
    speechId_ = cfg.ai.activeSpeechModelId;
    ttsId_ = cfg.ai.activeTtsModelId;
}

bool ActiveModelsGuard::matches(const InstalledModel& model) const {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string mpLow = toLowerAscii(model.modelPath);
    return (!mpLow.empty() && (mpLow == primPath_ || mpLow == transPath_)) ||
           (!model.id.empty() && (model.id == visId_ || model.id == transId_ ||
                                  model.id == speechId_ || model.id == ttsId_));
}

namespace {

ManagedLlamaConfig buildManagedLlamaConfig(const AppConfig& cfg) {
    ManagedLlamaConfig mlCfg = cfg.ai.managedLlama;
    if (mlCfg.serverExe.empty()) mlCfg.serverExe = platform::defaultLlamaServerRelPath();
    if (mlCfg.modelAlias.empty()) mlCfg.modelAlias = cfg.ai.model;
    if (mlCfg.translateModelAlias.empty()) mlCfg.translateModelAlias = cfg.ai.translateModel;
    if (cfg.ai.mode != "local_split") mlCfg.translateAutoStart = false;
    return mlCfg;
}

} // namespace

AiStatusLabel formatLocalizedAiStatus(const AppConfig& cfg) {
    const UiLang lang = resolveUiLanguage(cfg.uiLanguage);
    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) {
        return { trUtf8(lang, StrId::MainAiStatusOffline), false };
    }
    if (!isAiEffectivelyConfigured(cfg)) {
        return { trUtf8(lang, StrId::MainAiStatusNotConfigured), false };
    }
    if (prov == AiProvider::CloudApi) {
        const CloudApiMode cm = inferCloudApiMode(cfg.ai);
        if (cm == CloudApiMode::GeminiOfficial) {
            return { trUtf8(lang, StrId::SetCloudModeGemini), true };
        }
        if (cm == CloudApiMode::BailianOfficial) {
            return { trUtf8(lang, StrId::SetCloudModeBailian), true };
        }
        if (cm == CloudApiMode::OpenAiOfficial) {
            return { trUtf8(lang, StrId::SetCloudModeOpenAi), true };
        }
        return { "Cloud \xC2\xB7 " + cfg.ai.cloudModel, true };
    }
    if (prov == AiProvider::ExternalLocal) {
        const std::string srv = inferExternalServerLabel(cfg.ai.externalEndpoint);
        return { srv + " \xC2\xB7 " + std::string(trUtf8(lang, StrId::MainAiStatusChecking)), false };
    }
    return formatPendingAiStatus(cfg);
}

std::string formatStandbyAiStatus(const AppConfig& cfg) {
    const UiLang lang = resolveUiLanguage(cfg.uiLanguage);
    std::string label = !cfg.ai.managedLlama.modelAlias.empty()
        ? cfg.ai.managedLlama.modelAlias
        : (!cfg.ai.model.empty() ? cfg.ai.model : std::string("Local AI"));
    return label + " \xC2\xB7 " + std::string(trUtf8(lang, StrId::MainAiStatusStandby));
}

bool autoBindInstalledLocalModelIfNeeded(AppConfig& cfg, ModelManager& modelMgr) {
    if (cfg.ai.effectiveProvider() != AiProvider::BuiltinLocal) return false;
    if (!cfg.ai.managedLlama.modelPath.empty() &&
        fileExistsUtf8(resolvePathUtf8(cfg.ai.managedLlama.modelPath))) {
        return false;
    }

    auto installed = modelMgr.scanInstalledModels();
    const InstalledModel* chosen = nullptr;
    for (const auto& m : installed) {
        if (m.hasVision() || m.role == ModelRole::VisionAndTranslate) {
            chosen = &m;
            break;
        }
    }
    if (!chosen) {
        for (const auto& m : installed) {
            if (m.role != ModelRole::SpeechRecognition && m.role != ModelRole::TextToSpeech) {
                chosen = &m;
                break;
            }
        }
    }
    if (!chosen) return false;

    ModelManager::applyLocalModelSelection(cfg, chosen, nullptr);
    logInfo("Auto-selected installed local model: " + chosen->displayName + " (" + chosen->modelPath + ")");
    return true;
}

AppServices::~AppServices() {
    caption_.shutdownBlocking();
    stopWorkers();
    localRuntime_.stopManagedLlama();
}

void AppServices::emitUiEvent(UiEvent ev) {
    if (postUiEvent_) postUiEvent_(std::move(ev));
}

void AppServices::attachOrchestrator(IScreenCapture* capture,
                                     IOcrEngine* ocr,
                                     IPopupPresenter* popup,
                                     IWordHighlightPresenter* wordHighlight,
                                     AppConfig* cfg,
                                     UiEventSink postUiEvent,
                                     HistoryUpdatedFn onHistoryUpdated,
                                     std::function<bool(int, int, OcrHit&)> resolveDirectHit,
                                     std::function<void(bool)> onCaptionHoverFreeze) {
    postUiEvent_ = std::move(postUiEvent);
    onHistoryUpdated_ = std::move(onHistoryUpdated);

    caption_.attach(
        &modelMgr_,
        [this](const AppConfig& cfgSnap, const std::atomic<bool>* cancelFlag,
               std::shared_ptr<void>& outGuard, std::string& outError) {
            return prepareLocalAiForRequest(cfgSnap, cancelFlag, outGuard, outError);
        },
        [this]() {
            if (shuttingDown_.load(std::memory_order_acquire)) return;
            UiEvent ev;
            ev.kind = UiEvent::Kind::CaptionUpdated;
            emitUiEvent(std::move(ev));
        },
        capture);

    lookup_.attach({
        capture, ocr, &cjkGlyphMatcher_, &dictMgr_, popup, wordHighlight, cfg,
        postUiEvent_,
        [this, cfg](uint64_t reqId, const OcrHit& hit, const DictEntry& entry) {
            if (!cfg || !cfg->historyEnabled || !historyEnabled_) return;
            if (uint64_t id = history_.recordHoverOffline(reqId, hit, entry, cfg->targetLanguage); id != 0) {
                saveHistoryAsync();
                if (onHistoryUpdated_) onHistoryUpdated_(id, true);
            }
        },
        [this, cfg](uint64_t reqId, const AiExplainResult& ai, const DictEntry* correctedDict) {
            if (!cfg || !cfg->historyEnabled || !historyEnabled_) return;
            const uint64_t prevTopId = history_.empty() ? 0 : history_.items().front().id;
            if (uint64_t id = history_.updateHoverAi(reqId, ai, correctedDict, cfg->targetLanguage); id != 0) {
                saveHistoryAsync();
                const bool movedToTop = (!history_.empty() && history_.items().front().id == id && id != prevTopId);
                if (onHistoryUpdated_) onHistoryUpdated_(id, movedToTop);
            }
        },
        [this, cfg](uint64_t reqId, const std::vector<WordAlignment>& alignments) {
            if (!cfg || !cfg->historyEnabled || !historyEnabled_) return;
            if (uint64_t id = history_.updateHoverAlignments(reqId, alignments); id != 0) {
                saveHistoryAsync();
                if (onHistoryUpdated_) onHistoryUpdated_(id, false);
            }
        },
        [this]() { return localRuntime_.isInStandby(); },
        [this](const AppConfig& cfgSnap, const std::atomic<bool>* cancelFlag,
               std::shared_ptr<void>& outGuard, std::string& outError) {
            return prepareLocalAiForRequest(cfgSnap, cancelFlag, outGuard, outError);
        },
        std::move(resolveDirectHit),
        std::move(onCaptionHoverFreeze)
    });
}

void AppServices::startWorkers() {
    shuttingDown_.store(false, std::memory_order_release);
    lookup_.start();
    mainAiWorker_.start([this](MainAiJob& job, const std::atomic<bool>& stop) {
        if (job.cancelFlag && job.cancelFlag->load(std::memory_order_acquire)) return;
        DictEntry initDict;
        const DictEntry* initPtr = nullptr;
        if (job.query.find(' ') == std::string::npos) {
            initDict = dictMgr_.lookup(job.query);
            initPtr = &initDict;
        }
        std::shared_ptr<void> localAiGuard;
        std::string wakeErr;
        AiExplainResult res;
        if (!prepareLocalAiForRequest(job.cfgSnap, job.cancelFlag.get(), localAiGuard, wakeErr)) {
            if ((job.cancelFlag && job.cancelFlag->load(std::memory_order_acquire)) ||
                stop.load(std::memory_order_acquire)) {
                return;
            }
            res.ok = false;
            res.errorMessage = wakeErr.empty() ? "Local AI failed to start" : wakeErr;
        } else {
            res = AiClient::explainOrTranslateText(job.cfgSnap, job.query, job.cancelFlag.get(), initPtr);
        }
        TypoResolutionResult typoRes;
        if (res.ok && initPtr && !res.typoOf.empty()) {
            typoRes = resolveSpellingTypoCorrection(
                job.query, initPtr, res, job.cfgSnap.targetLanguage,
                [this](const std::string& w) { return dictMgr_.lookup(w); },
                /*rewriteGeneratedSentence=*/true);
            if (typoRes.applied) {
                logInfo("Main UI spelling typo fix '" + typoRes.originalTypo + "' -> '" + typoRes.correctedWord + "'");
            }
        }
        if ((!job.cancelFlag || !job.cancelFlag->load(std::memory_order_acquire)) &&
            !stop.load(std::memory_order_acquire)) {
            auto payload = std::make_unique<AiPayload>();
            payload->requestId = job.reqId;
            payload->result = std::move(res);
            if (typoRes.applied) {
                payload->hasCorrectedDict = true;
                payload->headwordReplaced = true;
                payload->correctedDict = std::move(typoRes.correctedDict);
            } else if (payload->result.ok && !payload->result.word.empty() &&
                       payload->result.word.find(' ') == std::string::npos) {
                payload->enrichedHistoryDict = dictMgr_.lookup(payload->result.word);
                applyAiDictionaryGaps(payload->enrichedHistoryDict, payload->result, job.cfgSnap.targetLanguage,
                                      [this](const std::string& w) { return dictMgr_.lookup(w); });
                payload->hasEnrichedHistoryDict = true;
            }
            UiEvent ev;
            ev.kind = UiEvent::Kind::MainAiResult;
            ev.ai = std::move(payload);
            emitUiEvent(std::move(ev));
        }
    }, /*comMta=*/false, /*lazy=*/true, /*idleTimeoutMs=*/5000);
    historySaveWorker_.start([](HistorySaveJob& job, const std::atomic<bool>&) {
        if (job.path.empty()) return;
        JsonValue snap = LookupHistoryStore::serializeItemsToJson(job.items);
        LookupHistoryStore::saveJsonSnapshotAtomic(job.path, snap);
    }, /*comMta=*/false, /*lazy=*/true, /*idleTimeoutMs=*/2000);
    configSaveWorker_.start([](ConfigSaveJob& job, const std::atomic<bool>&) {
        if (!job.pathW.empty()) saveConfig(job.pathW, job.cfg);
        else if (!job.pathUtf8.empty()) saveConfigUtf8(job.pathUtf8, job.cfg);
    }, /*comMta=*/false, /*lazy=*/true, /*idleTimeoutMs=*/2000);
    bgWorker_.start(/*idleTimeoutMs=*/3000);
    runtimeWorker_.start([](BoundedTaskWorker::Task& task, const std::atomic<bool>& stop) {
        if (task) task(stop);
    }, /*comMta=*/false, /*lazy=*/true, /*idleTimeoutMs=*/3000);
}

void AppServices::stopWorkers() {
    shuttingDown_.store(true, std::memory_order_release);
    cancelMainAi();
    localRuntime_.requestStop();
    cjkGlyphMatcher_.stop();
    lookup_.stop();
    mainAiWorker_.stop();
    historySaveWorker_.flushAndStop();
    configSaveWorker_.flushAndStop();
    bgWorker_.stop();
    runtimeWorker_.stop();
}

void AppServices::shutdownCore(bool persistHistory) {
    caption_.shutdownBlocking();
    updateMgr_.cancelActive();
    dictDownloader_.cancelDownload();
    localRuntime_.requestStop();
    updateMgr_.cancelAndJoin();
    dictDownloader_.cancelAndJoin();
    modelMgr_.cancelDownload();
    stopWorkers();
    if (persistHistory && historyEnabled_ && !historyPath_.empty()) {
        history_.saveToFile(historyPath_);
    }
    localRuntime_.stopManagedLlama();
    httpResetConnectionPool();
}

void AppServices::applyPendingAsyncHistoryLoadOnUiThread() {
    std::unique_ptr<LookupHistoryStore> loaded;
    {
        std::lock_guard<std::mutex> hlk(asyncHistoryLoadMu_);
        if (!completedHistoryLoad_) return;
        if (completedHistoryGen_ == historyToggleGen_.load(std::memory_order_acquire)) {
            loaded = std::move(completedHistoryLoad_);
        } else {
            completedHistoryLoad_.reset();
        }
    }
    if (!loaded || !historyEnabled_) return;
    if (history_.empty()) {
        history_ = std::move(*loaded);
        if (onHistoryUpdated_ && !history_.empty()) {
            onHistoryUpdated_(history_.items().front().id, false);
        }
    }
}

void AppServices::setHistoryEnabled(bool enabled) {
    if (historyEnabled_ == enabled) return;
    historyEnabled_ = enabled;
    const uint64_t gen = historyToggleGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!historyEnabled_) {
        {
            std::lock_guard<std::mutex> hlk(asyncHistoryLoadMu_);
            completedHistoryLoad_.reset();
        }
        // Clear in-memory history without touching/wiping the file on disk.
        history_.clear();
    } else if (history_.empty() && !historyPath_.empty()) {
        if (!shuttingDown_.load(std::memory_order_acquire) && postUiEvent_) {
            const std::string pathSnap = historyPath_;
            bgWorker_.submit([this, gen, pathSnap](const std::atomic<bool>& stop) {
                if (stop.load(std::memory_order_acquire) ||
                    gen != historyToggleGen_.load(std::memory_order_acquire)) {
                    return;
                }
                auto loaded = std::make_unique<LookupHistoryStore>();
                loaded->loadFromFile(pathSnap);
                if (stop.load(std::memory_order_acquire) ||
                    gen != historyToggleGen_.load(std::memory_order_acquire)) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> hlk(asyncHistoryLoadMu_);
                    completedHistoryGen_ = gen;
                    completedHistoryLoad_ = std::move(loaded);
                }
                UiEvent wakeEv;
                wakeEv.kind = UiEvent::Kind::ParagraphChunk;
                wakeEv.requestId = 0;
                emitUiEvent(std::move(wakeEv));
            });
        } else {
            history_.loadFromFile(historyPath_);
        }
    }
}

void AppServices::initHistoryPath(std::string pathUtf8, bool loadExisting) {
    historyPath_ = std::move(pathUtf8);
    if (loadExisting && historyEnabled_ && !historyPath_.empty()) {
        history_.loadFromFile(historyPath_);
    }
}

void AppServices::saveHistoryAsync() {
    if (!historyEnabled_ || historyPath_.empty()) return;
    HistorySaveJob job{ historyPath_, history_.snapshotItems() };
    if (!historySaveWorker_.isRunning()) {
        JsonValue snap = LookupHistoryStore::serializeItemsToJson(job.items);
        LookupHistoryStore::saveJsonSnapshotAtomic(job.path, snap);
        return;
    }
    historySaveWorker_.submit(std::move(job));
}

void AppServices::saveConfigAsync(const std::string& pathUtf8, const AppConfig& cfg) {
    if (pathUtf8.empty()) return;
    if (!configSaveWorker_.isRunning()) {
        saveConfigUtf8(pathUtf8, cfg);
        return;
    }
    configSaveWorker_.submit(ConfigSaveJob{ pathUtf8, {}, cfg });
}

void AppServices::saveConfigAsync(const std::wstring& pathW, const AppConfig& cfg) {
    if (pathW.empty()) return;
    if (!configSaveWorker_.isRunning()) {
        saveConfig(pathW, cfg);
        return;
    }
    configSaveWorker_.submit(ConfigSaveJob{ {}, pathW, cfg });
}

uint64_t AppServices::recordManualSearch(uint64_t reqId, const std::string& query, bool isSentence,
                                         const DictEntry* dict, const std::string& targetLang) {
    if (!historyEnabled_) return 0;
    uint64_t id = history_.recordManualSearch(reqId, query, isSentence, dict, targetLang);
    if (id != 0) saveHistoryAsync();
    return id;
}

void AppServices::bindManualAiToItem(uint64_t reqId, uint64_t itemId) {
    if (!historyEnabled_) return;
    history_.bindManualAiRequestToItem(reqId, itemId);
}

void AppServices::deleteHistoryItem(uint64_t id) {
    if (history_.removeById(id)) saveHistoryAsync();
}

void AppServices::clearHistory() {
    history_.clear();
    saveHistoryAsync();
}

size_t AppServices::totalLoadedEntries() const {
    size_t total = 0;
    for (const auto& info : dictMgr_.loadedInfo()) total += info.entries;
    return total;
}

void AppServices::enqueueBgDictLoad(const std::vector<std::string>& paths,
                                    bool useSystemDict,
                                    const std::string& ttsAccent,
                                    bool firstMatchOnly) {
    dictMgr_.setFirstMatchOnly(firstMatchOnly);
    bgWorker_.submit([this, paths, useSystemDict, ttsAccent, firstMatchOnly](const std::atomic<bool>& stop) {
        if (stop.load(std::memory_order_acquire)) return;
        dictMgr_.loadFromPaths(paths, useSystemDict, ttsAccent, firstMatchOnly);
        if (stop.load(std::memory_order_acquire)) return;

        UiEvent ev;
        ev.kind = UiEvent::Kind::DictsLoaded;
        ev.count = totalLoadedEntries();
        ev.flag = dictMgr_.hasSystemDictionary();
        emitUiEvent(std::move(ev));

        // Map or build local CJK pixel-stroke glyph index as a follow-up bgWorker_ task:
        // warm `MappedFile` cache loads in <0.1ms with ~0 KB private dirty heap; cold first-boot
        // build lowers background worker thread priority and remaps immediately after saving.
        if (stop.load(std::memory_order_acquire)) return;
        bgWorker_.submit([this](const std::atomic<bool>& warmupStop) {
            if (warmupStop.load(std::memory_order_acquire)) return;
            const std::wstring cachePath = CjkGlyphMatcher::defaultCachePath();
            if (cachePath.empty() || !fileExistsW(cachePath)) {
                platform::setCurrentThreadLowPriority();
            }
            auto cps = CjkGlyphMatcher::collectCodepoints([this](const std::string& w) {
                return dictMgr_.hasLocalOfflineEntry(w);
            });
            if (!warmupStop.load(std::memory_order_acquire)) {
                cjkGlyphMatcher_.warmup(std::move(cps), cachePath, &warmupStop);
            }
        });
    });
}

void AppServices::cancelMainAi() {
    mainCancelSlot_.cancel();
}

void AppServices::enqueueMainAiQuery(uint64_t reqId, const std::string& query, const AppConfig& cfg) {
    auto lease = mainCancelSlot_.restart();
    mainAiWorker_.submit(MainAiJob{ reqId, query, cfg, std::move(lease.cancel) });
}

void AppServices::enqueueRuntimeTask(BoundedTaskWorker::Task fn) {
    localRuntime_.requestStop();
    runtimeWorker_.submit(std::move(fn));
}

void AppServices::startManagedAiOrProbe(const AppConfig& cfg,
                                        bool isAutoRecovery,
                                        const std::function<void(const std::string&, bool)>& onImmediateStatus) {
    if (!isAutoRecovery) {
        localAiCrashRecoverCount_ = 0;
        lastLocalAiRecoverMs_ = 0;
    }
    AppConfig snap = cfg;
    const AiProvider prov = snap.ai.effectiveProvider();
    auto st = formatLocalizedAiStatus(snap);
    if (onImmediateStatus) onImmediateStatus(st.text, st.ready);

    if (prov == AiProvider::Off || prov == AiProvider::CloudApi || !isAiEffectivelyConfigured(snap)) {
        const bool unloadSpeech = (prov == AiProvider::Off || !isAiEffectivelyConfigured(snap)) && !caption_.isActive();
        if (unloadSpeech) caption_.unloadIdleSpeechRuntime(0);
        if (localRuntime_.isRunningOrStarting()) {
            enqueueRuntimeTask([this](const std::atomic<bool>&) {
                localRuntime_.stopManagedLlama();
            });
        }
        return;
    }

    if (prov == AiProvider::ExternalLocal) {
        const std::string srvLbl = inferExternalServerLabel(snap.ai.externalEndpoint);
        const std::string mdLbl = trimAscii(snap.ai.externalModel);
        enqueueRuntimeTask([this, snap, srvLbl, mdLbl](const std::atomic<bool>& stop) {
            if (stop.load(std::memory_order_acquire)) return;
            localRuntime_.stopManagedLlama();
            if (stop.load(std::memory_order_acquire)) return;
            auto det = LocalRuntimeManager::probeEndpointModels(snap.ai.externalEndpoint, snap.ai.externalApiKey, &stop);
            if (stop.load(std::memory_order_acquire)) return;

            const UiLang lang = resolveUiLanguage(snap.uiLanguage);
            UiEvent ev;
            ev.kind = UiEvent::Kind::AiStatus;
            if (!det.found) {
                ev.flag = false;
                ev.text = srvLbl + " \xC2\xB7 " + std::string(trUtf8(lang, StrId::MainAiStatusOffline));
            } else if (mdLbl.empty()) {
                ev.flag = false;
                ev.text = srvLbl + " \xC2\xB7 " + std::string(trUtf8(lang, StrId::SetPipeNoModelSet));
            } else {
                bool modelPresent = det.models.empty() && !det.isOllama;
                for (const auto& m : det.models) {
                    if (ollamaModelNameMatches(m, mdLbl)) { modelPresent = true; break; }
                }
                if (!modelPresent) {
                    ev.flag = false;
                    ev.text = srvLbl + " \xC2\xB7 " + mdLbl + " (?)";
                } else {
                    if (det.isOllama) {
                        probeOllamaModelCapabilities(snap.ai.externalEndpoint, mdLbl, snap.ai.externalApiKey, &stop);
                        if (snap.ai.effectiveIsSplit() && !stop.load(std::memory_order_acquire)) {
                            probeOllamaModelCapabilities(snap.ai.effectiveTranslateEndpoint(),
                                                         snap.ai.effectiveTranslateModel(),
                                                         snap.ai.effectiveTranslateApiKey(), &stop);
                        }
                    }
                    if (stop.load(std::memory_order_acquire)) return;
                    ev.flag = true;
                    ev.text = srvLbl + " \xC2\xB7 " + mdLbl;
                }
            }
            emitUiEvent(std::move(ev));
        });
        return;
    }

    // Built-in local managed llama-server
    ManagedLlamaConfig mlCfg = buildManagedLlamaConfig(snap);
    if (mlCfg.autoStart || mlCfg.translateAutoStart) {
        enqueueRuntimeTask([this, mlCfg](const std::atomic<bool>& stop) {
            if (stop.load(std::memory_order_acquire)) return;
            localRuntime_.startManagedLlamaAsync(mlCfg, [this](bool ready, const std::string& detail) {
                UiEvent ev;
                ev.kind = UiEvent::Kind::AiStatus;
                ev.flag = ready;
                ev.text = detail;
                emitUiEvent(std::move(ev));
            });
        });
    } else if (localRuntime_.isRunningOrStarting()) {
        enqueueRuntimeTask([this](const std::atomic<bool>&) { localRuntime_.stopManagedLlama(); });
    }
}

bool AppServices::suspendManagedLlamaForStandby(const AppConfig& cfg,
                                                const std::function<void(const std::string&, bool)>& onStatus) {
    const bool unloadedSpeech = caption_.unloadIdleSpeechRuntime(0);
    if (cfg.ai.effectiveProvider() != AiProvider::BuiltinLocal) return unloadedSpeech;
    const uint64_t gen = localRuntime_.requestStandbyForSuspend();
    if (gen == 0) return unloadedSpeech;
    logInfo("System sleep detected — unloading managed llama-server to save RAM/battery (will wake automatically on next lookup)");
    if (onStatus) onStatus(formatStandbyAiStatus(cfg), false);
    runtimeWorker_.submit([this, gen](const std::atomic<bool>&) {
        localRuntime_.stopManagedLlamaForStandby(gen);
    });
    return true;
}

bool AppServices::checkIdleManagedLlamaUnload(const AppConfig& cfg,
                                              const std::function<void(const std::string&, bool)>& onStatus,
                                              uint64_t idleTimeoutMs) {
    const bool unloadedSpeech = caption_.unloadIdleSpeechRuntime(idleTimeoutMs);
    if (cfg.ai.effectiveProvider() != AiProvider::BuiltinLocal) return unloadedSpeech;
    const uint64_t gen = localRuntime_.requestStandbyIfIdle(platform::monotonicMs(), idleTimeoutMs);
    if (gen == 0) return unloadedSpeech;
    const uint64_t mins = std::max<uint64_t>(1, idleTimeoutMs / 60000ULL);
    logInfo("Managed llama-server idle for " + std::to_string(mins) +
            " min — unloading to save RAM/battery (will wake automatically on next lookup)");
    if (onStatus) onStatus(formatStandbyAiStatus(cfg), false);
    runtimeWorker_.submit([this, gen](const std::atomic<bool>&) {
        localRuntime_.stopManagedLlamaForStandby(gen);
    });
    return true;
}

uint64_t AppServices::nextIdleUnloadDeadlineMs(const AppConfig& cfg,
                                               uint64_t nowMs,
                                               uint64_t idleTimeoutMs) const {
    const uint64_t now = nowMs > 0 ? nowMs : platform::monotonicMs();
    uint64_t earliest = 0;
    auto merge = [&](uint64_t dl) {
        if (dl != 0 && (earliest == 0 || dl < earliest)) earliest = dl;
    };
    merge(caption_.nextSpeechIdleUnloadDeadlineMs(now, idleTimeoutMs));
    if (cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal) {
        merge(localRuntime_.nextIdleUnloadDeadlineMs(now, idleTimeoutMs));
    }
    return earliest;
}

bool AppServices::prepareLocalAiForRequest(const AppConfig& cfg,
                                           const std::atomic<bool>* cancelFlag,
                                           std::shared_ptr<void>& outGuard,
                                           std::string& outError) {
    if (shuttingDown_.load(std::memory_order_acquire) ||
        (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
        return false;
    }
    if (cfg.ai.effectiveProvider() != AiProvider::BuiltinLocal) return true;
    if (!cfg.ai.managedLlama.autoStart && !cfg.ai.managedLlama.translateAutoStart) return true;

    outGuard = std::make_shared<LocalRuntimeManager::ScopedActivityGuard>(&localRuntime_);
    ManagedLlamaConfig mlCfg = buildManagedLlamaConfig(cfg);
    return localRuntime_.ensureManagedLlamaReady(
        mlCfg,
        [this](bool ready, const std::string& detail) {
            UiEvent ev;
            ev.kind = UiEvent::Kind::AiStatus;
            ev.flag = ready;
            ev.text = detail;
            emitUiEvent(std::move(ev));
        },
        cancelFlag,
        &outError);
}

AiStatusLabel AppServices::formatCurrentAiStatus(const AppConfig& cfg) const {
    if (cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal && localRuntime_.isInStandby()) {
        return { formatStandbyAiStatus(cfg), false };
    }
    return formatLocalizedAiStatus(cfg);
}

bool AppServices::tryRecoverUnexpectedLlamaDeath(const AppConfig& cfg,
                                                 const std::function<void(const std::string&, bool)>& onStatus) {
    if (cfg.ai.effectiveProvider() != AiProvider::BuiltinLocal) return false;
    if (!cfg.ai.managedLlama.autoStart && !cfg.ai.managedLlama.translateAutoStart) return false;
    if (!localRuntime_.isManagedLlamaUnexpectedlyDead()) return false;

    const uint64_t nowMs = platform::monotonicMs();
    if (lastLocalAiRecoverMs_ > 0 && nowMs - lastLocalAiRecoverMs_ > 300000ULL) {
        localAiCrashRecoverCount_ = 0;
    }
    if (localAiCrashRecoverCount_ < 3 &&
        (lastLocalAiRecoverMs_ == 0 || nowMs - lastLocalAiRecoverMs_ >= 5000ULL)) {
        ++localAiCrashRecoverCount_;
        lastLocalAiRecoverMs_ = nowMs;
        logWarn("Managed llama-server exited unexpectedly — restarting automatically (attempt " +
                std::to_string(localAiCrashRecoverCount_) + "/3)");
        startManagedAiOrProbe(cfg, true, onStatus);
        return true;
    }
    if (localAiCrashRecoverCount_ >= 3 && onStatus) {
        const UiLang lang = resolveUiLanguage(cfg.uiLanguage);
        onStatus(std::string(trUtf8(lang, StrId::MainAiStatusOffline)), false);
    }
    return false;
}

void AppServices::dispatchUiEvent(UiEvent ev, const AppConfig& cfg, const UiDispatchCallbacks& cbs) {
    applyPendingAsyncHistoryLoadOnUiThread();
    switch (ev.kind) {
        case UiEvent::Kind::OfflineReady:
            if (ev.offline) lookup_.handleOfflineReady(std::move(ev.offline));
            break;
        case UiEvent::Kind::LookupMissed:
            lookup_.handleLookupMissed(ev.requestId, ev.flag);
            break;
        case UiEvent::Kind::AiResult:
            if (ev.ai) lookup_.handleAiResult(std::move(ev.ai));
            break;
        case UiEvent::Kind::AiAlignments:
            lookup_.handleAiAlignments(ev.requestId, std::move(ev.alignments));
            break;
        case UiEvent::Kind::AiDone:
            lookup_.handleAiDone(ev.requestId, ev.flag, ev.text);
            break;
        case UiEvent::Kind::ParagraphStarted:
            if (ev.paragraph) lookup_.handleParagraphStarted(std::move(ev.paragraph));
            break;
        case UiEvent::Kind::ParagraphChunk:
            lookup_.handleParagraphChunk(ev.requestId, ev.text);
            break;
        case UiEvent::Kind::ParagraphDone:
            lookup_.handleParagraphDone(ev.requestId, ev.flag, ev.extraText, ev.text);
            break;
        case UiEvent::Kind::MainAiResult:
            if (ev.ai) {
                const DictEntry* updatedPtr = ev.ai->hasCorrectedDict ? &ev.ai->correctedDict
                    : (ev.ai->hasEnrichedHistoryDict ? &ev.ai->enrichedHistoryDict : nullptr);
                uint64_t resolvedHistId = 0;
                if (cfg.historyEnabled && historyEnabled_) {
                    resolvedHistId = history_.updateManualAi(ev.ai->requestId, ev.ai->result, updatedPtr, cfg.targetLanguage);
                    if (resolvedHistId != 0) saveHistoryAsync();
                }
                if (cbs.onMainAiResult) {
                    cbs.onMainAiResult(ev.ai->requestId, ev.ai->result,
                                       ev.ai->hasCorrectedDict ? &ev.ai->correctedDict : nullptr,
                                       resolvedHistId);
                }
            }
            break;
        case UiEvent::Kind::AiStatus:
            if (cbs.onAiStatus) cbs.onAiStatus(ev.text, ev.flag);
            break;
        case UiEvent::Kind::DictsLoaded:
            if (cbs.onDictsLoaded) cbs.onDictsLoaded(ev.count, ev.flag);
            break;
        case UiEvent::Kind::TtsState:
            if (cbs.onTtsState) cbs.onTtsState(ev.requestId, ev.flag);
            break;
        case UiEvent::Kind::CaptionUpdated:
            if (cbs.onCaptionUpdated) cbs.onCaptionUpdated();
            break;
    }
}

void AppServices::dispatchHookEvent(const HookEvent& ev, const AppConfig& cfg, const HookDispatchCallbacks& cbs) {
    switch (ev.kind) {
        case HookEventKind::Prefetch:
            lookup_.beginPrefetchAt(ev.point.x, ev.point.y);
            break;
        case HookEventKind::CancelPrefetch:
            lookup_.cancelPrefetch();
            break;
        case HookEventKind::Trigger:
            lookup_.onHoldTriggeredAt(ev.point.x, ev.point.y);
            break;
        case HookEventKind::Dismiss:
            lookup_.onPopupDismissed(ev.dismissReason == DismissReason::Escape);
            break;
        case HookEventKind::Wheel:
            if (cbs.onWheel) cbs.onWheel(ev.wheelDelta);
            break;
        case HookEventKind::RegionUpdate:
            if (cbs.onRegionUpdate) cbs.onRegionUpdate(ev.rect, ui::resolveDarkTheme(cfg.theme));
            break;
        case HookEventKind::RegionCommit:
            if (cbs.onRegionCommit) cbs.onRegionCommit(ev.rect);
            break;
        case HookEventKind::RegionCancel:
            if (cbs.onRegionCancel) cbs.onRegionCancel();
            break;
        case HookEventKind::SnipStart:
            if (cbs.onSnipStart) cbs.onSnipStart();
            break;
        case HookEventKind::CaptionToggle:
            if (cbs.onCaptionToggle) cbs.onCaptionToggle();
            break;
    }
}

} // namespace hoverdict
