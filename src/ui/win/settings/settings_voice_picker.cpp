#include "ui/win/settings_window.h"
#include "ui/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>

namespace hoverdict {

using namespace settings_ui;

void SettingsWindow::setTtsPreviewCallbacks(PreviewTtsCallback onPreview,
                                            CancelPreviewTtsCallback onCancel) {
    onPreviewTts_ = std::move(onPreview);
    onCancelPreviewTts_ = std::move(onCancel);
}

void SettingsWindow::openVoiceDropdownForQa() {
    if (!hwnd_) return;
    scroll_.reset(scroll_.maxScroll);
    positionNativeEdits();
    const VoiceBarLayout& vb = (activeTab_ == Tab::Languages) ? langLay_.voiceBar : aiLay_.voiceBar;
    const RectF anchor = !vb.presetsBtn.empty() ? vb.presetsBtn : vb.picker.control;
    if (!anchor.empty()) openVoiceDropdown(anchor);
}

void SettingsWindow::openGeminiTransDropdownForQa() {
    if (!hwnd_ || aiLay_.fGeminiTransPicker.control.empty()) return;
    scroll_.reset(0.0f);
    positionNativeEdits();
    openDropdown(DropdownKind::GeminiTransModel, aiLay_.fGeminiTransPicker.control);
}

TtsVoicePlatform SettingsWindow::activeVoicePlatform() const {
    const AppConfig draft = buildDraftConfig();
    return resolveActiveTtsVoicePlatform(draft, installedModels_);
}

std::wstring SettingsWindow::localizedVoicePlatformLabelW(TtsVoicePlatform plat) const {
    switch (plat) {
        case TtsVoicePlatform::SystemOs:        return trW(uiLang_, StrId::SetTtsEngineSystem);
        case TtsVoicePlatform::GeminiOfficial:  return trW(uiLang_, StrId::SetCloudModeGemini);
        case TtsVoicePlatform::BailianOfficial: return trW(uiLang_, StrId::SetCloudModeBailian);
        case TtsVoicePlatform::OpenAiOfficial:  return trW(uiLang_, StrId::SetCloudModeOpenAi);
        case TtsVoicePlatform::CloudCustom:     return trW(uiLang_, StrId::SetCloudModeCustom);
        case TtsVoicePlatform::LocalKokoro:     return L"Kokoro 82M";
        case TtsVoicePlatform::LocalLfmAudio:   return L"LFM3-Audio 2B";
        case TtsVoicePlatform::LocalTinyVoca:   return L"Tiny-Voca 4.5M";
        case TtsVoicePlatform::LocalGeneric: {
            if (const auto* m = findInstalledById(selectedTtsId_)) return utf8ToWide(m->displayName);
            return trW(uiLang_, StrId::SetRoleTts);
        }
        case TtsVoicePlatform::ExternalApi:     return trW(uiLang_, StrId::SetExtEngineApi);
    }
    return trW(uiLang_, StrId::SetTtsEngineSystem);
}

std::wstring SettingsWindow::localizedVoiceDisplayTitleW(TtsVoicePlatform plat,
                                                         const TtsVoiceOption& opt) const {
    if (opt.isAuto || opt.id.empty()) {
        if (plat == TtsVoicePlatform::SystemOs)        return trW(uiLang_, StrId::SetVoiceAutoSystem);
        if (plat == TtsVoicePlatform::BailianOfficial) return trW(uiLang_, StrId::SetVoiceAutoBailian);
        if (plat == TtsVoicePlatform::LocalKokoro)     return trW(uiLang_, StrId::SetVoiceAutoKokoro);
        return trW(uiLang_, StrId::Auto);
    }
    return utf8ToWide(opt.displayName);
}

std::wstring SettingsWindow::localizedTtsStyleLabelW(const std::string& styleKey) const {
    const std::string k = normalizeTtsStyleKey(styleKey);
    if (k == "clear")    return trW(uiLang_, StrId::SetTtsStyleClear);
    if (k == "warm")     return trW(uiLang_, StrId::SetTtsStyleWarm);
    if (k == "calm")     return trW(uiLang_, StrId::SetTtsStyleCalm);
    if (k == "cheerful") return trW(uiLang_, StrId::SetTtsStyleCheerful);
    return trW(uiLang_, StrId::SetTtsStyleDefault);
}

std::vector<TtsVoiceOption> SettingsWindow::currentPlatformVoiceOptions(TtsVoicePlatform plat) const {
    switch (plat) {
        case TtsVoicePlatform::SystemOs:
            return buildSystemTtsVoiceOptions(osSystemVoices_);
        case TtsVoicePlatform::GeminiOfficial:
            return geminiDiscoveredVoices_.empty() ? officialGeminiTtsVoices() : geminiDiscoveredVoices_;
        case TtsVoicePlatform::BailianOfficial:
            return officialBailianTtsVoices();
        case TtsVoicePlatform::OpenAiOfficial:
            return officialOpenAiTtsVoices();
        case TtsVoicePlatform::CloudCustom: {
            const AppConfig draft = buildDraftConfig();
            return presetVoicesForEndpointAndModel(draft.ai.cloudEndpoint, draft.ttsCloudModel);
        }
        case TtsVoicePlatform::LocalKokoro:
            return localTtsVoicesForFamily(LocalTtsFamily::Kokoro);
        case TtsVoicePlatform::LocalLfmAudio:
            return localTtsVoicesForFamily(LocalTtsFamily::LfmAudio);
        case TtsVoicePlatform::LocalTinyVoca:
            return localTtsVoicesForFamily(LocalTtsFamily::TinyVoca);
        case TtsVoicePlatform::LocalGeneric:
            return localTtsVoicesForFamily(LocalTtsFamily::GenericLlamaTts);
        case TtsVoicePlatform::ExternalApi: {
            const AppConfig draft = buildDraftConfig();
            return presetVoicesForEndpointAndModel(draft.ai.effectiveExternalTtsEndpoint(),
                                                   draft.ai.externalTtsModel);
        }
    }
    return {};
}

std::string SettingsWindow::resolvedDemoLangForVoice(TtsVoicePlatform plat,
                                                     const std::string& voiceId) const {
    const AppConfig draft = buildDraftConfig();
    const auto opts = currentPlatformVoiceOptions(plat);
    std::string langTag;
    if (const auto* vo = findTtsVoiceOption(opts, voiceId)) {
        langTag = vo->languageTag;
    }
    const auto samples = demoSamplesForContext(draft, plat, voiceId, langTag);
    if (!activeDemoLangCode_.empty()) {
        for (const auto& s : samples) {
            if (asciiCaseInsensitiveEquals(s.langCode, activeDemoLangCode_)) return s.langCode;
        }
    }
    return samples.empty() ? "en-US" : samples[0].langCode;
}

void SettingsWindow::startSystemVoicesScan() {
    if (osSystemVoicesLoaded_ || osSystemVoicesScanning_) return;
    auto mb = mailbox_;
    if (!mb) return;
    osSystemVoicesScanning_ = true;
    asyncTasks_.spawn([mb]() {
        std::vector<SystemTtsVoiceInfo> voices = enumerateSystemTtsVoices();
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::SystemVoicesLoaded;
        m.ok = true;
        m.systemVoices = std::move(voices);
        mb->post(std::move(m));
    });
}

void SettingsWindow::startGeminiVoicesFetchIfNeeded() {
    if (activeProvider_ != AiProvider::CloudApi || cloudApiMode_ != CloudApiMode::GeminiOfficial) return;
    const AppConfig draft = buildDraftConfig();
    const std::string ep = trimAscii(draft.ai.cloudEndpoint);
    const std::string key = trimAscii(draft.ai.cloudApiKey);
    if (key.empty()) return;
    const std::string cacheKey = ep + "|" + key;
    if (cacheKey == geminiVoicesCacheKey_) return;
    auto mb = mailbox_;
    if (!mb) return;
    geminiVoicesCacheKey_ = cacheKey;
    asyncTasks_.spawn([mb, ep, key, cacheKey]() {
        std::vector<TtsVoiceOption> merged = fetchGeminiVoicesFromApi(ep, key, mb->cancelFlag(), 6000);
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::GeminiVoicesLoaded;
        m.ok = !merged.empty();
        m.geminiVoicesCacheKey = cacheKey;
        m.geminiVoices = std::move(merged);
        mb->post(std::move(m));
    });
}

void SettingsWindow::openVoiceDropdown(const RectF& anchorDocRect) {
    const int tag = static_cast<int>(DropdownKind::TtsVoice);
    if (dropdown_.isOpen() && dropdown_.tag() == tag) {
        closeDropdown();
        return;
    }

    const AppConfig draft = buildDraftConfig();
    const TtsVoicePlatform plat = resolveActiveTtsVoicePlatform(draft, installedModels_);
    if (plat == TtsVoicePlatform::SystemOs && !osSystemVoicesLoaded_) startSystemVoicesScan();
    if (plat == TtsVoicePlatform::GeminiOfficial) startGeminiVoicesFetchIfNeeded();

    const std::string curVoice = getConfiguredTtsVoice(draft, plat);
    const auto opts = currentPlatformVoiceOptions(plat);
    std::vector<DropdownItem> items;
    items.reserve(opts.size());
    for (const auto& opt : opts) {
        const bool sel = asciiCaseInsensitiveEquals(trimAscii(opt.id), trimAscii(curVoice));
        items.push_back({
            opt.id,
            localizedVoiceDisplayTitleW(plat, opt),
            localizedTtsVoiceSubtitle(uiLang_, formatTtsVoiceGender(opt.gender),
                                      opt.styleTag, opt.languageTag, opt.isAuto),
            sel,
            true
        });
    }

    const std::string curDemoLang = resolvedDemoLangForVoice(plat, curVoice);
    const auto* curVo = findTtsVoiceOption(opts, curVoice);
    const auto demoList = demoSamplesForContext(draft, plat, curVoice, curVo ? curVo->languageTag : "");
    std::vector<DropdownDemoChip> chips;
    chips.reserve(demoList.size());
    for (const auto& s : demoList) {
        chips.push_back({
            s.langCode,
            localizedDemoLanguageName(uiLang_, s.langCode),
            asciiCaseInsensitiveEquals(s.langCode, curDemoLang),
            s.isTargetLang
        });
    }

    const float effScrollY = scroll_.snappedDip(dpiScale_);
    RectF anchorWin{ anchorDocRect.left, anchorDocRect.top - effScrollY,
                     anchorDocRect.right, anchorDocRect.bottom - effScrollY };
    dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
    dropdown_.open(tag, std::move(items), anchorWin,
                   sidebarW_ + 10.0f, clientW_ - 14.0f, kHeaderH, clientH_ - kFooterH - 6.0f,
                   kDropItemH, true, 380.0f, 380.0f);
    dropdown_.setDemoHeader(trW(uiLang_, StrId::SetVoiceDemoLabel) + L":", std::move(chips));
    previewErrorText_.clear();
    syncVoiceDropdownState();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::openTtsSpeedDropdown(const RectF& anchorDocRect) {
    const int tag = static_cast<int>(DropdownKind::TtsSpeed);
    if (dropdown_.isOpen() && dropdown_.tag() == tag) {
        closeDropdown();
        return;
    }
    const AppConfig draft = buildDraftConfig();
    const TtsVoicePlatform plat = resolveActiveTtsVoicePlatform(draft, installedModels_);
    const int curIdx = findTtsSpeedPresetIdx(getConfiguredTtsSpeed(draft, plat));
    const auto& presets = ttsSpeedPresets();
    std::vector<DropdownItem> items;
    items.reserve(presets.size());
    for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
        items.push_back({
            std::to_string(i),
            utf8ToWide(formatTtsSpeedLabel(presets[static_cast<size_t>(i)])),
            L"",
            i == curIdx,
            false
        });
    }
    const float effScrollY = scroll_.snappedDip(dpiScale_);
    RectF anchorWin{ anchorDocRect.left, anchorDocRect.top - effScrollY,
                     anchorDocRect.right, anchorDocRect.bottom - effScrollY };
    dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
    dropdown_.open(tag, std::move(items), anchorWin,
                   sidebarW_ + 10.0f, clientW_ - 14.0f, kHeaderH, clientH_ - kFooterH - 6.0f,
                   kDropItemCompactH, false, 240.0f, 160.0f);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::openTtsStyleDropdown(const RectF& anchorDocRect) {
    const int tag = static_cast<int>(DropdownKind::TtsStyle);
    if (dropdown_.isOpen() && dropdown_.tag() == tag) {
        closeDropdown();
        return;
    }
    const AppConfig draft = buildDraftConfig();
    const TtsVoicePlatform plat = resolveActiveTtsVoicePlatform(draft, installedModels_);
    const int curIdx = findTtsStylePresetIdx(getConfiguredTtsStyle(draft, plat));
    const auto& presets = ttsStylePresets();
    std::vector<DropdownItem> items;
    items.reserve(presets.size());
    for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
        items.push_back({
            std::to_string(i),
            localizedTtsStyleLabelW(presets[static_cast<size_t>(i)]),
            L"",
            i == curIdx,
            false
        });
    }
    const float effScrollY = scroll_.snappedDip(dpiScale_);
    RectF anchorWin{ anchorDocRect.left, anchorDocRect.top - effScrollY,
                     anchorDocRect.right, anchorDocRect.bottom - effScrollY };
    dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
    dropdown_.open(tag, std::move(items), anchorWin,
                   sidebarW_ + 10.0f, clientW_ - 14.0f, kHeaderH, clientH_ - kFooterH - 6.0f,
                   kDropItemCompactH, false, 240.0f, 200.0f);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::handleTtsPitchSelect(int pitchIdx) {
    const auto& presets = ttsPitchPresets();
    if (pitchIdx < 0 || pitchIdx >= static_cast<int>(presets.size())) return;
    const TtsVoicePlatform plat = activeVoicePlatform();
    const double next = presets[static_cast<size_t>(pitchIdx)];
    if (findTtsPitchPresetIdx(getConfiguredTtsPitch(workingCfg_, plat)) == pitchIdx) return;
    stopVoicePreview();
    setConfiguredTtsPitch(workingCfg_, plat, next);
    footerNotice_.clear();
    invalidateDirtyCache();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::syncVoiceDropdownState() {
    if (!dropdown_.isOpen() || dropdown_.tag() != static_cast<int>(DropdownKind::TtsVoice)) return;
    dropdown_.setPlaybackState(
        previewPlaying_, previewVoiceId_,
        previewLoading_, previewVoiceId_);
    dropdown_.setErrorNotice(previewErrorText_);
}

void SettingsWindow::handleVoiceDropdownHit(const DropdownHit& hit) {
    if (hit.kind == DropdownHit::Kind::DemoChip) {
        activeDemoLangCode_ = hit.id;
        const AppConfig draft = buildDraftConfig();
        const TtsVoicePlatform plat = resolveActiveTtsVoicePlatform(draft, installedModels_);
        const std::string curVoice = getConfiguredTtsVoice(draft, plat);
        const auto opts = currentPlatformVoiceOptions(plat);
        const auto* curVo = findTtsVoiceOption(opts, curVoice);
        const auto demoList = demoSamplesForContext(draft, plat, curVoice, curVo ? curVo->languageTag : "");
        std::vector<DropdownDemoChip> chips;
        chips.reserve(demoList.size());
        for (const auto& s : demoList) {
            chips.push_back({
                s.langCode,
                localizedDemoLanguageName(uiLang_, s.langCode),
                asciiCaseInsensitiveEquals(s.langCode, activeDemoLangCode_),
                s.isTargetLang
            });
        }
        dropdown_.setDemoHeader(trW(uiLang_, StrId::SetVoiceDemoLabel) + L":", std::move(chips));
        if (previewPlaying_ || previewLoading_) {
            const std::string replayId = previewVoiceId_;
            stopVoicePreview();
            toggleVoicePreview(replayId, true);
        }
        return;
    }

    if (hit.kind == DropdownHit::Kind::PlayItem) {
        if ((previewPlaying_ || previewLoading_) && previewVoiceId_ == hit.id) {
            stopVoicePreview();
        } else {
            toggleVoicePreview(hit.id, true);
        }
        return;
    }

    if (hit.kind == DropdownHit::Kind::SelectItem) {
        const AppConfig draft = buildDraftConfig();
        const TtsVoicePlatform plat = resolveActiveTtsVoicePlatform(draft, installedModels_);
        setConfiguredTtsVoice(workingCfg_, plat, hit.id);
        if (plat == TtsVoicePlatform::CloudCustom && edTtsCloudVoice_) {
            bool prev = suppressEditChange_;
            suppressEditChange_ = true;
            ui::setEditTextUtf8(edTtsCloudVoice_, hit.id);
            suppressEditChange_ = prev;
        } else if (plat == TtsVoicePlatform::ExternalApi && edExtTtsVoice_) {
            bool prev = suppressEditChange_;
            suppressEditChange_ = true;
            ui::setEditTextUtf8(edExtTtsVoice_, hit.id);
            suppressEditChange_ = prev;
        }
        footerNotice_.clear();
        dropdown_.close();
        invalidateDirtyCache();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::stopVoicePreview() {
    ++activePreviewGen_;
    previewPlaying_ = false;
    previewLoading_ = false;
    previewVoiceId_.clear();
    previewErrorText_.clear();
    if (footerNoticeKind_ == 3) footerNotice_.clear();
    if (onCancelPreviewTts_) onCancelPreviewTts_();
    syncVoiceDropdownState();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::toggleVoicePreview(const std::string& overrideVoiceId, bool useOverride) {
    const AppConfig draft = buildDraftConfig();
    const TtsVoicePlatform plat = resolveActiveTtsVoicePlatform(draft, installedModels_);
    const std::string targetVoice = useOverride ? overrideVoiceId : getConfiguredTtsVoice(draft, plat);

    if (!useOverride && (previewPlaying_ || previewLoading_)) {
        stopVoicePreview();
        return;
    }
    if (!onPreviewTts_) return;

    const std::string demoLang = resolvedDemoLangForVoice(plat, targetVoice);
    const TtsDemoSample& sample = findDemoSampleByLangCode(demoLang, draft.ttsAccent);

    TtsPreviewRequest req;
    req.text = sample.sampleText;
    req.langHint = sample.langCode;
    req.accent = (sample.langCode == "en-GB") ? "uk"
               : ((sample.langCode == "en-US") ? "us" : draft.ttsAccent);

    AppConfig previewCfg = draft;
    previewCfg.ttsAccent = req.accent;
    setConfiguredTtsVoice(previewCfg, plat, targetVoice);

    if (plat == TtsVoicePlatform::SystemOs) {
        req.engine = TtsPreviewRequest::Engine::System;
        req.systemVoiceId = targetVoice;
        req.systemSpeed = getConfiguredTtsSpeed(previewCfg, TtsVoicePlatform::SystemOs);
        req.systemPitch = getConfiguredTtsPitch(previewCfg, TtsVoicePlatform::SystemOs);
    } else if (plat == TtsVoicePlatform::LocalKokoro ||
               plat == TtsVoicePlatform::LocalLfmAudio ||
               plat == TtsVoicePlatform::LocalTinyVoca ||
               plat == TtsVoicePlatform::LocalGeneric) {
        req.engine = TtsPreviewRequest::Engine::Local;
        req.localCfg = TtsLocalConfig::fromAppConfig(previewCfg, installedModels_);
        req.localCfg.voiceHint = targetVoice;
    } else {
        req.engine = TtsPreviewRequest::Engine::Cloud;
        req.cloudCfg = TtsCloudConfig::fromAppConfig(previewCfg);
        if (!targetVoice.empty()) req.cloudCfg.voice = targetVoice;
    }

    previewVoiceId_ = targetVoice;
    previewLoading_ = (req.engine != TtsPreviewRequest::Engine::System);
    previewPlaying_ = !previewLoading_;
    previewErrorText_.clear();
    if (footerNoticeKind_ == 3) footerNotice_.clear();

    auto mb = mailbox_;
    const uint64_t uiGen = ++activePreviewGen_;
    onPreviewTts_(req, [mb, uiGen](uint64_t, bool playing, bool loading, const std::string& err) {
        if (!mb || mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::VoicePreviewState;
        m.previewGen = uiGen;
        m.previewPlaying = playing;
        m.previewLoading = loading;
        m.ok = err.empty();
        m.text = err;
        mb->post(std::move(m));
    });

    syncVoiceDropdownState();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::handleVoicePreviewAsyncMsg(const AsyncMsg& m) {
    if (m.type == AsyncMsg::Type::SystemVoicesLoaded) {
        osSystemVoicesLoaded_ = true;
        osSystemVoicesScanning_ = false;
        osSystemVoices_ = m.systemVoices;
        if (dropdown_.isOpen() && dropdown_.tag() == static_cast<int>(DropdownKind::TtsVoice) &&
            activeVoicePlatform() == TtsVoicePlatform::SystemOs) {
            const AppConfig draft = buildDraftConfig();
            const std::string curVoice = getConfiguredTtsVoice(draft, TtsVoicePlatform::SystemOs);
            const auto opts = buildSystemTtsVoiceOptions(osSystemVoices_);
            std::vector<DropdownItem> items;
            items.reserve(opts.size());
            for (const auto& opt : opts) {
                items.push_back({
                    opt.id,
                    localizedVoiceDisplayTitleW(TtsVoicePlatform::SystemOs, opt),
                    localizedTtsVoiceSubtitle(uiLang_, formatTtsVoiceGender(opt.gender),
                                              opt.styleTag, opt.languageTag, opt.isAuto),
                    asciiCaseInsensitiveEquals(trimAscii(opt.id), trimAscii(curVoice)),
                    true
                });
            }
            dropdown_.updateItemsPreservingScroll(std::move(items));
        }
        return;
    }

    if (m.type == AsyncMsg::Type::GeminiVoicesLoaded) {
        if (m.geminiVoicesCacheKey == geminiVoicesCacheKey_ && !m.geminiVoices.empty()) {
            geminiDiscoveredVoices_ = m.geminiVoices;
            if (dropdown_.isOpen() && dropdown_.tag() == static_cast<int>(DropdownKind::TtsVoice) &&
                activeVoicePlatform() == TtsVoicePlatform::GeminiOfficial) {
                const AppConfig draft = buildDraftConfig();
                const std::string curVoice = getConfiguredTtsVoice(draft, TtsVoicePlatform::GeminiOfficial);
                std::vector<DropdownItem> items;
                items.reserve(geminiDiscoveredVoices_.size());
                for (const auto& opt : geminiDiscoveredVoices_) {
                    items.push_back({
                        opt.id,
                        localizedVoiceDisplayTitleW(TtsVoicePlatform::GeminiOfficial, opt),
                        localizedTtsVoiceSubtitle(uiLang_, formatTtsVoiceGender(opt.gender),
                                                  opt.styleTag, opt.languageTag, opt.isAuto),
                        asciiCaseInsensitiveEquals(trimAscii(opt.id), trimAscii(curVoice)),
                        true
                    });
                }
                dropdown_.updateItemsPreservingScroll(std::move(items));
            }
        }
        return;
    }

    if (m.type == AsyncMsg::Type::VoicePreviewState) {
        if (m.previewGen != activePreviewGen_) return;
        previewPlaying_ = m.previewPlaying;
        previewLoading_ = m.previewLoading;
        if (!m.ok && !m.text.empty()) {
            previewVoiceId_.clear();
            previewErrorText_ = utf8ToWide(m.text);
            footerNotice_ = previewErrorText_;
            footerNoticeKind_ = 3;
        } else {
            if (m.previewPlaying) {
                previewErrorText_.clear();
                if (footerNoticeKind_ == 3) footerNotice_.clear();
            }
            if (!m.previewLoading && !m.previewPlaying) {
                previewVoiceId_.clear();
            }
        }
        syncVoiceDropdownState();
    }
}

void SettingsWindow::layoutVoiceSelectorRow(ui::VStack& body,
                                            VoiceBarLayout& out,
                                            bool showCustomInput,
                                            ui::LabeledField* customEditField,
                                            float gapBefore) {
    out = {};
    const float tryW = std::max(
        measureBtnW(L"\x25B6 " + trW(uiLang_, StrId::SetBtnVoiceTry), 78.0f, 14.0f),
        measureBtnW(L"\x25A0 " + trW(uiLang_, StrId::SetBtnVoiceStop), 78.0f, 14.0f));
    const float ctrlH = showCustomInput ? kInputH : ui::kPickerTallH;
    const float totalH = ui::labeledFieldHeight(ctrlH);
    const RectF fieldBox = body.take(totalH, gapBefore);
    const ui::LabeledField full = ui::makeLabeledField(fieldBox, ctrlH);

    if (showCustomInput && customEditField) {
        const float presetsW = measureBtnW(trW(uiLang_, StrId::SetBtnVoicePresets), 78.0f, 16.0f);
        ui::HStack row(full.control, ui::kSpaceSM);
        out.previewBtn = row.takeRight(tryW, kInputH, ui::VAlign::Center);
        out.presetsBtn = row.takeRight(presetsW, kInputH, ui::VAlign::Center);
        *customEditField = { full.label, row.takeRemaining() };
        out.picker = *customEditField;
        addTarget(ACT_OPEN_VOICE_DROP, out.presetsBtn, false);
        addTarget(ACT_VOICE_PREVIEW_TOGGLE, out.previewBtn, false);
    } else {
        ui::HStack row(full.control, ui::kSpaceSM);
        out.previewBtn = row.takeRight(tryW, ctrlH, ui::VAlign::Center);
        out.picker = { full.label, row.takeRemaining() };
        addTarget(ACT_OPEN_VOICE_DROP, out.picker.control, false);
        addTarget(ACT_VOICE_PREVIEW_TOGGLE, out.previewBtn, false);
    }

    // Platform-specific extra TTS API configuration row (Speed + Pitch or Delivery Style)
    const TtsVoicePlatform plat = activeVoicePlatform();
    const TtsPlatformExtraCaps caps = ttsPlatformExtraCaps(plat);
    if (caps.supportsSpeed || caps.supportsPitch || caps.supportsStyle) {
        const float extraH = ui::labeledFieldHeight(kInputH);
        const RectF extraRow = body.take(extraH, 8.0f);
        if (caps.supportsStyle) {
            auto cols = ui::splitWeighted(extraRow, { 0.42f, 0.58f }, ui::kSpaceLG);
            out.fSpeedPicker = ui::makeLabeledField(cols[0], kInputH);
            out.fStylePicker = ui::makeLabeledField(cols[1], kInputH);
            addTarget(ACT_OPEN_TTS_SPEED_DROP, out.fSpeedPicker.control, false);
            addTarget(ACT_OPEN_TTS_STYLE_DROP, out.fStylePicker.control, false);
        } else if (caps.supportsPitch) {
            auto cols = ui::splitWeighted(extraRow, { 0.42f, 0.58f }, ui::kSpaceLG);
            out.fSpeedPicker = ui::makeLabeledField(cols[0], kInputH);
            out.fPitchField  = ui::makeLabeledField(cols[1], kInputH);
            addTarget(ACT_OPEN_TTS_SPEED_DROP, out.fSpeedPicker.control, false);
            auto seg = ui::layoutSegmented(out.fPitchField.control, 3);
            for (int i = 0; i < 3; ++i) addTarget(ACT_TTS_PITCH_SEG, seg.items[i], false, i);
        } else {
            auto cols = ui::splitWeighted(extraRow, { 0.42f, 0.58f }, ui::kSpaceLG);
            out.fSpeedPicker = ui::makeLabeledField(cols[0], kInputH);
            addTarget(ACT_OPEN_TTS_SPEED_DROP, out.fSpeedPicker.control, false);
        }
    }
}

void SettingsWindow::renderVoiceSelectorRow(const ui::UiPainter& p,
                                            const VoiceBarLayout& lay,
                                            bool showCustomInput,
                                            const ui::LabeledField* customEditField,
                                            HWND customEditHwnd) const {
    if (lay.picker.control.empty()) return;
    const AppConfig draft = buildDraftConfig();
    const TtsVoicePlatform plat = resolveActiveTtsVoicePlatform(draft, installedModels_);
    const std::wstring fieldLbl = trFmtW(uiLang_, StrId::SetVoicePlatformFmt, localizedVoicePlatformLabelW(plat));

    if (showCustomInput && customEditField) {
        p.drawLabeledInput(*customEditField, customEditHwnd, fieldLbl);
        p.drawSecondaryBtn(lay.presetsBtn, trW(uiLang_, StrId::SetBtnVoicePresets) + L" \x25BE",
                           isTargetHovered(ACT_OPEN_VOICE_DROP));
    } else {
        const std::string curVoice = getConfiguredTtsVoice(draft, plat);
        const auto opts = currentPlatformVoiceOptions(plat);
        const auto* vo = findTtsVoiceOption(opts, curVoice);
        std::wstring vTitle = vo
            ? localizedVoiceDisplayTitleW(plat, *vo)
            : (curVoice.empty() ? trW(uiLang_, StrId::Auto) : utf8ToWide(curVoice));
        std::wstring vSub = vo
            ? localizedTtsVoiceSubtitle(uiLang_, formatTtsVoiceGender(vo->gender),
                                        vo->styleTag, vo->languageTag, vo->isAuto)
            : localizedVoicePlatformLabelW(plat);
        p.drawLabeledPicker(lay.picker, fieldLbl, vTitle, vSub,
                            isDropdownOpen(DropdownKind::TtsVoice),
                            isTargetHovered(ACT_OPEN_VOICE_DROP));
    }

    const bool active = (previewPlaying_ || previewLoading_);
    const std::wstring btnText = active
        ? (L"\x25A0 " + trW(uiLang_, StrId::SetBtnVoiceStop))
        : (L"\x25B6 " + trW(uiLang_, StrId::SetBtnVoiceTry));
    p.drawSecondaryBtn(lay.previewBtn, btnText, isTargetHovered(ACT_VOICE_PREVIEW_TOGGLE),
                       true, false, active);

    if (!lay.fSpeedPicker.control.empty()) {
        const double spd = getConfiguredTtsSpeed(draft, plat);
        p.drawLabeledPicker(lay.fSpeedPicker, trW(uiLang_, StrId::SetLblTtsSpeed),
                            utf8ToWide(formatTtsSpeedLabel(spd)), L"",
                            isDropdownOpen(DropdownKind::TtsSpeed),
                            isTargetHovered(ACT_OPEN_TTS_SPEED_DROP));
    }
    if (!lay.fStylePicker.control.empty()) {
        const std::string sty = getConfiguredTtsStyle(draft, plat);
        p.drawLabeledPicker(lay.fStylePicker, trW(uiLang_, StrId::SetLblTtsStyle),
                            localizedTtsStyleLabelW(sty), L"",
                            isDropdownOpen(DropdownKind::TtsStyle),
                            isTargetHovered(ACT_OPEN_TTS_STYLE_DROP));
    }
    if (!lay.fPitchField.control.empty()) {
        p.drawVCentered(trW(uiLang_, StrId::SetLblTtsPitch), ui::text::fieldLabel(),
                        lay.fPitchField.label, p.br.sec.Get());
        const int pitchIdx = findTtsPitchPresetIdx(getConfiguredTtsPitch(draft, plat));
        p.drawSegmented(collectSegments(ACT_TTS_PITCH_SEG, 3), pitchIdx,
                        { trW(uiLang_, StrId::SetTtsPitchLow),
                          trW(uiLang_, StrId::SetTtsPitchNormal),
                          trW(uiLang_, StrId::SetTtsPitchHigh) });
    }
}

} // namespace hoverdict
