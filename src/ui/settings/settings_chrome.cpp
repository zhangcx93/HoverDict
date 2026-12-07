#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

using namespace settings_ui;

namespace {

void drawSidebarIcon(ID2D1RenderTarget* rt, int tabIdx, float cx, float cy, ID2D1Brush* br) {
    if (tabIdx == 0) {
        rt->DrawLine(D2D1::Point2F(cx, cy - 6.0f), D2D1::Point2F(cx, cy + 6.0f), br, 1.5f);
        rt->DrawLine(D2D1::Point2F(cx - 6.0f, cy), D2D1::Point2F(cx + 6.0f, cy), br, 1.5f);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.0f, 3.0f), br, 1.25f);
    } else if (tabIdx == 1) {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.0f, cy - 5.5f, cx + 6.0f, cy - 1.0f), 1.5f, 1.5f), br, 1.3f);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.0f, cy + 1.0f, cx + 6.0f, cy + 5.5f), 1.5f, 1.5f), br, 1.3f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 3.0f, cy - 3.2f), 1.0f, 1.0f), br);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 3.0f, cy + 3.2f), 1.0f, 1.0f), br);
    } else if (tabIdx == 2) {
        rt->DrawLine(D2D1::Point2F(cx - 6.0f, cy - 3.5f), D2D1::Point2F(cx + 6.0f, cy - 3.5f), br, 1.3f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 2.0f, cy - 3.5f), 2.1f, 2.1f), br);
        rt->DrawLine(D2D1::Point2F(cx - 6.0f, cy + 3.5f), D2D1::Point2F(cx + 6.0f, cy + 3.5f), br, 1.3f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 2.5f, cy + 3.5f), 2.1f, 2.1f), br);
    } else {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.5f, cy - 6.0f, cx + 5.5f, cy + 6.0f), 1.8f, 1.8f), br, 1.3f);
        rt->DrawLine(D2D1::Point2F(cx - 2.2f, cy - 6.0f), D2D1::Point2F(cx - 2.2f, cy + 6.0f), br, 1.2f);
    }
}

} // namespace

// =============================================================================
// Dropdown overlay state & selection
// =============================================================================

void SettingsWindow::openDropdown(DropdownKind kind, const RectF& anchorDocRect) {
    if (activeDropdown_ == kind) { closeDropdown(); return; }
    dropItems_.clear();
    dropHoverIdx_ = -1;

    if (kind == DropdownKind::VisionModel) {
        for (const auto& m : installedModels_) {
            if (!m.hasVision()) continue;
            std::wstring sub = utf8ToWide(formatBytesHuman(m.totalBytes)) + L" \x00B7 " + trW(uiLang_, StrId::SetDropVisionTranslateTag);
            if (!m.mmprojPath.empty()) {
                size_t sl = m.mmprojPath.find_last_of("\\/");
                std::string mmName = (sl == std::string::npos) ? m.mmprojPath : m.mmprojPath.substr(sl + 1);
                sub += L" \x00B7 " + utf8ToWide(mmName);
            }
            dropItems_.push_back({ m.id, utf8ToWide(m.displayName), sub, m.id == selectedVisionId_ });
        }
        if (dropItems_.empty()) {
            dropItems_.push_back({ "", trW(uiLang_, StrId::SetDropNoVlmTitle),
                trW(uiLang_, StrId::SetDropNoVlmSub), false });
        }
    } else if (kind == DropdownKind::TranslateModel) {
        dropItems_.push_back({ "", trW(uiLang_, StrId::SetSameAsVision),
            trW(uiLang_, StrId::SetDropSameAsVisionSub), selectedTranslateId_.empty() });
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& m : installedModels_) {
                bool isTransOnly = (m.role == ModelRole::TranslatorOnly);
                if ((pass == 0 && !isTransOnly) || (pass == 1 && isTransOnly)) continue;
                if (m.id == selectedVisionId_) continue;
                std::wstring tag = m.isDedicatedMt ? trW(uiLang_, StrId::SetDropDedicatedMtSplit)
                                                   : (isTransOnly ? trW(uiLang_, StrId::SetDropTextLlmSplit)
                                                                  : trW(uiLang_, StrId::SetDropVlmSplit));
                dropItems_.push_back({ m.id, utf8ToWide(m.displayName),
                    utf8ToWide(formatBytesHuman(m.totalBytes)) + L" \x00B7 " + tag, m.id == selectedTranslateId_ });
            }
        }
    } else if (kind == DropdownKind::Shortcut) {
        const auto& presets = shortcutPresets();
        for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
            dropItems_.push_back({ std::to_string(i), presets[i].label, L"", i == shortcutIdx_ });
        }
    } else if (kind == DropdownKind::TargetLang) {
        const auto& langs = targetLangPresets();
        for (int i = 0; i < static_cast<int>(langs.size()); ++i) {
            dropItems_.push_back({ std::to_string(i), langs[i].label, L"", i == targetLangIdx_ });
        }
    } else if (kind == DropdownKind::UiLang) {
        const auto& uiLangs = uiLanguagePresets();
        for (int i = 0; i < static_cast<int>(uiLangs.size()); ++i) {
            std::wstring lbl = (std::string(uiLangs[i].code) == "auto")
                ? localizedUiLangAutoLabel(uiLang_)
                : std::wstring(uiLangs[i].nativeLabel);
            dropItems_.push_back({ std::to_string(i), lbl, L"", i == uiLangIdx_ });
        }
    }

    float itemH = (kind == DropdownKind::VisionModel || kind == DropdownKind::TranslateModel) ? kDropItemH : kDropItemCompactH;
    float fullH = static_cast<float>(dropItems_.size()) * itemH + 10.0f;
    float dropH = std::min(280.0f, fullH);
    dropScrollY_ = 0.0f;
    dropMaxScrollY_ = std::max(0.0f, fullH - dropH);
    float dropW = std::max(anchorDocRect.width(), 240.0f);
    float left = anchorDocRect.left;
    if (left + dropW > clientW_ - 14.0f) left = std::max(sidebarW_ + 10.0f, clientW_ - 14.0f - dropW);

    float anchorBotWin = anchorDocRect.bottom - scrollY_;
    float anchorTopWin = anchorDocRect.top - scrollY_;
    float top = anchorBotWin + 4.0f;
    if (top + dropH > clientH_ - kFooterH - 6.0f && anchorTopWin - 4.0f - dropH > kHeaderH) {
        top = anchorTopWin - 4.0f - dropH;
    }

    dropRect_ = { left, top, left + dropW, top + dropH };
    activeDropdown_ = kind;
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::closeDropdown() {
    if (activeDropdown_ == DropdownKind::None) return;
    activeDropdown_ = DropdownKind::None;
    dropHoverIdx_ = -1;
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::handleDropdownPick(int idx) {
    if (idx < 0 || idx >= static_cast<int>(dropItems_.size())) { closeDropdown(); return; }
    const auto& it = dropItems_[idx];
    if (activeDropdown_ == DropdownKind::VisionModel) {
        if (!it.id.empty()) {
            selectedVisionId_ = it.id;
            if (selectedTranslateId_ == selectedVisionId_) selectedTranslateId_.clear();
            applyBuiltinSelectionToWorkingConfig();
            footerNotice_.clear();
        }
    } else if (activeDropdown_ == DropdownKind::TranslateModel) {
        selectedTranslateId_ = it.id;
        applyBuiltinSelectionToWorkingConfig();
        footerNotice_.clear();
    } else if (activeDropdown_ == DropdownKind::Shortcut) {
        int sIdx = std::atoi(it.id.c_str());
        const auto& presets = shortcutPresets();
        if (sIdx >= 0 && sIdx < static_cast<int>(presets.size())) {
            shortcutIdx_ = sIdx;
            prefetchOn_ = (presets[sIdx].vks.size() >= 2);
            footerNotice_.clear();
        }
    } else if (activeDropdown_ == DropdownKind::TargetLang) {
        int lIdx = std::atoi(it.id.c_str());
        if (lIdx >= 0 && lIdx < static_cast<int>(targetLangPresets().size())) {
            targetLangIdx_ = lIdx;
            footerNotice_.clear();
        }
    } else if (activeDropdown_ == DropdownKind::UiLang) {
        int uIdx = std::atoi(it.id.c_str());
        const auto& uiLangs = uiLanguagePresets();
        if (uIdx >= 0 && uIdx < static_cast<int>(uiLangs.size())) {
            uiLangIdx_ = uIdx;
            workingCfg_.uiLanguage = uiLangs[uIdx].code;
            uiLang_ = resolveUiLanguage(workingCfg_.uiLanguage);
            surface_.setUiLanguage(uiLang_);
            updateEditCueBanners();
            if (hwnd_) SetWindowTextW(hwnd_, trW(uiLang_, StrId::SetWindowTitle).c_str());
            footerNotice_.clear();
        }
    }
    closeDropdown();
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

// =============================================================================
// Frame layout & native EDIT positioning
// =============================================================================

void SettingsWindow::computeLayout() {
    if (!hwnd_) return;
    UINT dpi = GetDpiForWindow(hwnd_);
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi ? dpi : 96) / 96.0f);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;
    sidebarW_ = (clientW_ >= 820.0f) ? 204.0f : 172.0f;
    chrome_.updateLayout(clientW_);

    LayoutMetrics m;
    m.contentX = sidebarW_;
    float contentW = std::max(360.0f, clientW_ - m.contentX);
    m.cardLeft = m.contentX + kBodyPadX;
    m.cardW = std::max(310.0f, contentW - kBodyPadX * 2.0f);
    m.ix = m.cardLeft + kCardPadX;
    m.innerW = m.cardW - kCardPadX * 2.0f;
    m.footerTop = clientH_ - kFooterH;

    targets_.clear();
    catalogCards_.clear();
    installedRows_.clear();
    marketHitRows_.clear();
    marketQuantRows_.clear();
    dictCatalogRows_.clear();

    rEdHoldMs_ = rEdExtEndpoint_ = rEdExtModel_ = rEdExtTransEp_ = rEdExtTransModel_ = rEdExtApiKey_ = {};
    rEdCloudEndpoint_ = rEdCloudModel_ = rEdCloudApiKey_ = rEdMarketQuery_ = {};
    rEffectiveBanner_ = rProviderCard_ = rConfigCard_ = rVisionPicker_ = rTranslatePicker_ = rAccelSection_ = {};
    for (int i = 0; i < 4; ++i) rProviderTiles_[i] = {};
    rMarketDownloadBtn_ = rMarketVisionToggle_ = rMarketMtToggle_ = {};

    // 1) Sidebar nav targets (sticky, cleanly below integrated title bar brand)
    float ny = kTitleBarH + 18.0f;
    for (int i = 0; i < 4; ++i) {
        addTarget(ACT_NAV_TAB, { 12.0f, ny, sidebarW_ - 12.0f, ny + 38.0f }, true, i);
        ny += 44.0f;
    }
    addTarget(ACT_SIDEBAR_STORAGE, { 12.0f, clientH_ - 70.0f, sidebarW_ - 12.0f, clientH_ - 16.0f }, true);

    // 2) Header contextual buttons (sticky, positioned cleanly below caption buttons)
    {
        float btnY = kTitleBarH + 12.0f, btnH = 32.0f, rightEdge = clientW_ - kBodyPadX;
        if (activeTab_ == Tab::AiSetup) {
            addTarget(ACT_OPEN_ADVANCED, { rightEdge - 146.0f, btnY, rightEdge, btnY + btnH }, true, 1);
        } else if (activeTab_ == Tab::Library) {
            RectF addBtn{ rightEdge - 118.0f, btnY, rightEdge, btnY + btnH };
            RectF openBtn{ addBtn.left - 10.0f - 104.0f, btnY, addBtn.left - 10.0f, btnY + btnH };
            addTarget(ACT_OPEN_ADD_MANUAL, addBtn, true, 0);
            addTarget(ACT_OPEN_MODELS_FOLDER, openBtn, true, 0);
        } else if (activeTab_ == Tab::Dictionaries) {
            if (dictDownloader_) {
                RectF dlBtn{ rightEdge - 166.0f, btnY, rightEdge, btnY + btnH };
                RectF addBtn{ dlBtn.left - 10.0f - 118.0f, btnY, dlBtn.left - 10.0f, btnY + btnH };
                addTarget(ACT_OPEN_DICT_CATALOG, dlBtn, true, 0);
                addTarget(ACT_DICT_ADD, addBtn, true, 0);
            } else {
                addTarget(ACT_DICT_ADD, { rightEdge - 132.0f, btnY, rightEdge, btnY + btnH }, true, 0);
            }
        }
    }

    // 3) Sticky footer buttons
    {
        float btnY = m.footerTop + (kFooterH - 36.0f) * 0.5f;
        RectF saveR{ clientW_ - kBodyPadX - 126.0f, btnY, clientW_ - kBodyPadX, btnY + 36.0f };
        RectF cancelR{ saveR.left - 12.0f - 86.0f, btnY, saveR.left - 12.0f, btnY + 36.0f };
        addTarget(ACT_SAVE, saveR, true);
        addTarget(ACT_CANCEL, cancelR, true);
    }

    // 4) Tab scrollable body
    float y = kHeaderH + 20.0f;
    if (activeTab_ == Tab::AiSetup)           y = layoutAiSetupTab(m, y);
    else if (activeTab_ == Tab::Library)      y = layoutLibraryTab(m, y);
    else if (activeTab_ == Tab::General)      y = layoutGeneralTab(m, y);
    else                                      y = layoutDictionariesTab(m, y);

    bodyContentH_ = std::max(0.0f, y - kHeaderH);
    float viewH = std::max(80.0f, m.footerTop - kHeaderH);
    maxScrollY_ = std::max(0.0f, bodyContentH_ - viewH);
    scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_));
}

void SettingsWindow::positionNativeEdits() {
    if (!hwnd_) return;

    HWND allEdits[] = {
        edHoldMs_, edExtEndpoint_, edExtModel_, edExtTransEp_, edExtTransModel_, edExtApiKey_,
        edCloudEndpoint_, edCloudModel_, edCloudApiKey_, edMarketQuery_
    };

    if (!editFont_ || std::fabs(editFontDpi_ - dpiScale_) > 0.01f || editFontLang_ != uiLang_) {
        int fontPx = -static_cast<int>(std::round(13.0f * dpiScale_));
        HFONT newFont = CreateFontW(fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                    ui::preferredEditFontForUiLang(uiLang_));
        if (newFont) {
            for (HWND e : allEdits) {
                if (e) SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(newFont), FALSE);
            }
            if (editFont_) DeleteObject(editFont_);
            editFont_ = newFont;
            editFontDpi_ = dpiScale_;
            editFontLang_ = uiLang_;

            HDC dc = GetDC(hwnd_);
            HGDIOBJ old = SelectObject(dc, editFont_);
            TEXTMETRICW tm{};
            GetTextMetricsW(dc, &tm);
            SelectObject(dc, old);
            ReleaseDC(hwnd_, dc);
            editHeightPx_ = std::max(16, static_cast<int>(tm.tmHeight + 2));
        }
    }

    const float viewTop = kHeaderH + 2.0f;
    const float viewBot = clientH_ - kFooterH - 2.0f;
    const bool dropOpen = (activeDropdown_ != DropdownKind::None);

    auto placeDoc = [&](HWND h, const RectF& frameDoc, bool active, float rightReserve = 10.0f) {
        if (!h) return;
        if (!active || frameDoc.empty()) { ShowWindow(h, SW_HIDE); return; }
        RectF fv{ frameDoc.left, frameDoc.top - scrollY_, frameDoc.right, frameDoc.bottom - scrollY_ };
        if (fv.top < viewTop || fv.bottom > viewBot || (dropOpen && ui::rectsOverlap(fv, dropRect_))) {
            ShowWindow(h, SW_HIDE);
            return;
        }
        int topPx = static_cast<int>(std::round(fv.top * dpiScale_));
        int hPx = static_cast<int>(std::round(fv.height() * dpiScale_));
        int ey = topPx + (hPx - editHeightPx_) / 2;
        int ex = static_cast<int>(std::round((fv.left + 10.0f) * dpiScale_));
        int ew = static_cast<int>(std::round((fv.width() - 10.0f - rightReserve) * dpiScale_));
        MoveWindow(h, ex, ey, std::max(24, ew), editHeightPx_, TRUE);
        ShowWindow(h, SW_SHOW);
    };

    bool extVis = (activeTab_ == Tab::AiSetup && activeProvider_ == AiProvider::ExternalLocal);
    bool cloudVis = (activeTab_ == Tab::AiSetup && activeProvider_ == AiProvider::CloudApi);

    placeDoc(edHoldMs_,        rEdHoldMs_,        activeTab_ == Tab::General, 32.0f);
    placeDoc(edExtEndpoint_,   rEdExtEndpoint_,   extVis);
    placeDoc(edExtModel_,      rEdExtModel_,      extVis);
    placeDoc(edExtTransEp_,    rEdExtTransEp_,    extVis);
    placeDoc(edExtTransModel_, rEdExtTransModel_, extVis);
    placeDoc(edExtApiKey_,     rEdExtApiKey_,     extVis);
    placeDoc(edCloudEndpoint_, rEdCloudEndpoint_, cloudVis);
    placeDoc(edCloudModel_,    rEdCloudModel_,    cloudVis);
    placeDoc(edCloudApiKey_,   rEdCloudApiKey_,   cloudVis);
    placeDoc(edMarketQuery_,   rEdMarketQuery_,   activeTab_ == Tab::Library && librarySubTab_ == 2);
}

// =============================================================================
// Direct2D frame composition (Sidebar, Header, Body dispatch, Footer, Dropdown)
// =============================================================================

void SettingsWindow::renderToDC(HDC targetDc) {
    if (!hwnd_ || !targetDc) return;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left;
    int hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0) return;
    if (!surface_.beginDraw(wPx, hPx, dpiScale_)) return;

    const auto pal = ui::getPalette(dark_);
    ui::UiBrushes br;
    br.init(surface_.rt(), pal, dark_);
    ui::UiPainter p{ surface_.rt(), surface_.dwrite(), pal, surface_.formats(), br, dark_ };

    LayoutMetrics m;
    m.contentX = sidebarW_;
    m.cardLeft = m.contentX + kBodyPadX;
    m.cardW = std::max(310.0f, (clientW_ - m.contentX) - kBodyPadX * 2.0f);
    m.ix = m.cardLeft + kCardPadX;
    m.innerW = m.cardW - kCardPadX * 2.0f;
    m.footerTop = clientH_ - kFooterH;

    p.rt->Clear(pal.canvasBg);

    renderSidebar(p);
    renderHeader(p, m);
    chrome_.renderCaptionButtons(hwnd_, surface_.rt(), pal, dark_, dpiScale_);

    p.rt->PushAxisAlignedClip(D2D1::RectF(m.contentX + 1.0f, kHeaderH + 1.0f, clientW_, m.footerTop),
                              D2D1_ANTIALIAS_MODE_ALIASED);
    p.rt->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -scrollY_));

    if (activeTab_ == Tab::AiSetup)           renderAiSetupTab(p, m);
    else if (activeTab_ == Tab::Library)      renderLibraryTab(p, m);
    else if (activeTab_ == Tab::General)      renderGeneralTab(p, m);
    else                                      renderDictionariesTab(p, m);

    p.rt->SetTransform(D2D1::Matrix3x2F::Identity());
    p.rt->PopAxisAlignedClip();

    if (maxScrollY_ > 1.0f) {
        float viewH = std::max(1.0f, m.footerTop - kHeaderH);
        float trackTop = kHeaderH + 8.0f;
        float trackH = std::max(24.0f, viewH - 16.0f);
        float thumbH = std::max(28.0f, trackH * (viewH / bodyContentH_));
        float thumbY = trackTop + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        ComPtr<ID2D1SolidColorBrush> sbBr;
        p.rt->CreateSolidColorBrush(pal.scrollThumb, &sbBr);
        p.rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(clientW_ - 8.0f, thumbY, clientW_ - 4.0f, thumbY + thumbH), 2.0f, 2.0f), sbBr.Get());
    }

    renderFooter(p, m);
    renderDropdown(p);

    surface_.endDrawAndBlit(targetDc, wPx, hPx);
}

void SettingsWindow::renderSidebar(const ui::UiPainter& p) const {
    const float H = clientH_;
    p.rt->FillRectangle(D2D1::RectF(0, 0, sidebarW_, H), p.br.sidebar.Get());
    p.rt->DrawLine(D2D1::Point2F(sidebarW_, 0), D2D1::Point2F(sidebarW_, H), p.br.div.Get(), 1.0f);

    // Single integrated title-bar brand in top of sidebar (replaces redundant OS title bar)
    {
        const bool winActive = chrome_.isActive();
        RectF badgeR{ 14.0f, (kTitleBarH - 20.0f) * 0.5f, 34.0f, (kTitleBarH + 20.0f) * 0.5f };
        ComPtr<ID2D1SolidColorBrush> brBadgeBg;
        p.rt->CreateSolidColorBrush(winActive ? p.pal.accent : ui::withAlpha(p.pal.accent, 0.58f), &brBadgeBg);
        p.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(badgeR.left, badgeR.top, badgeR.right, badgeR.bottom), 5.5f, 5.5f),
                                   brBadgeBg.Get());
        p.drawCentered(L"H", ui::text::badge(), badgeR, p.br.onAccent.Get());

        float titleW = p.measureTextW(L"HoverDict", ui::text::cardTitle(), 110.0f);
        float tx = 42.0f;
        p.drawVCentered(L"HoverDict", ui::text::cardTitle(),
                        { tx, 0.0f, std::min(sidebarW_ - 10.0f, tx + titleW + 2.0f), kTitleBarH },
                        winActive ? p.br.primary.Get() : p.br.muted.Get());
        float subX = tx + titleW + 6.0f;
        if (subX + 28.0f < sidebarW_ - 8.0f) {
            p.drawVCentered(trW(uiLang_, StrId::Settings), ui::text::subtitle(),
                            { subX, 1.0f, sidebarW_ - 10.0f, kTitleBarH + 1.0f },
                            p.br.muted.Get());
        }
    }

    const StrId kNavIds[4] = { StrId::SetTabAiSetup, StrId::SetTabModelLibrary, StrId::SetTabGeneral, StrId::SetTabDictionaries };
    const float navStartY = kTitleBarH + 18.0f;
    for (int i = 0; i < 4; ++i) {
        RectF nr{ 12.0f, navStartY + i * 44.0f, sidebarW_ - 12.0f, navStartY + i * 44.0f + 38.0f };
        bool sel = (static_cast<int>(activeTab_) == i);
        bool hov = isTargetHovered(ACT_NAV_TAB, i);

        if (sel || hov) {
            D2D1_ROUNDED_RECT nrr = D2D1::RoundedRect(D2D1::RectF(nr.left, nr.top, nr.right, nr.bottom), 8.0f, 8.0f);
            p.rt->FillRoundedRectangle(nrr, sel ? p.br.accentSoft.Get() : p.br.ctrl.Get());
            if (sel) {
                p.rt->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(nr.left, nr.top + 8.0f, nr.left + 3.2f, nr.bottom - 8.0f), 1.6f, 1.6f),
                    p.br.accent.Get());
            }
        }

        ID2D1Brush* fg = sel ? p.br.accentTxt.Get() : p.br.sec.Get();
        drawSidebarIcon(p.rt, i, nr.left + 18.0f, (nr.top + nr.bottom) * 0.5f, fg);
        p.drawVCentered(trW(uiLang_, kNavIds[i]), ui::text::kNavItem(sel),
                        { nr.left + 36.0f, nr.top, nr.right - 8.0f, nr.bottom },
                        sel ? p.br.primary.Get() : p.br.sec.Get());
    }

    RectF stCard{ 12.0f, H - 70.0f, sidebarW_ - 12.0f, H - 16.0f };
    bool stHov = isTargetHovered(ACT_SIDEBAR_STORAGE);
    D2D1_ROUNDED_RECT scRR = D2D1::RoundedRect(D2D1::RectF(stCard.left, stCard.top, stCard.right, stCard.bottom), 9.0f, 9.0f);
    p.rt->FillRoundedRectangle(scRR, stHov ? p.br.ctrl.Get() : p.br.surface.Get());
    p.rt->DrawRoundedRectangle(scRR, stHov ? p.br.accentBd.Get() : p.br.border.Get(), 1.0f);
    p.drawText(trW(uiLang_, StrId::SetLocalStorage), ui::text::section(),
               D2D1::RectF(stCard.left + 12.0f, stCard.top + 9.0f, stCard.right - 10.0f, stCard.top + 25.0f), p.br.muted.Get());
    std::wstring countLbl = utf8ToWide(formatBytesHuman(totalStorageBytes_)) + L"  \x00B7  " +
                            std::to_wstring(installedModels_.size()) + L" " +
                            trW(uiLang_, installedModels_.size() == 1 ? StrId::SetModelSingular : StrId::SetModelPlural);
    p.drawText(countLbl, ui::text::caption(true),
               D2D1::RectF(stCard.left + 12.0f, stCard.top + 27.0f, stCard.right - 10.0f, stCard.bottom - 7.0f), p.br.primary.Get());
}

void SettingsWindow::renderHeader(const ui::UiPainter& p, const LayoutMetrics& m) const {
    std::wstring tabTitle = trW(uiLang_, StrId::SetHdrAiTitle);
    std::wstring tabSub = trW(uiLang_, StrId::SetHdrAiSub);
    if (activeTab_ == Tab::Library) {
        tabTitle = trW(uiLang_, StrId::SetHdrLibTitle);
        tabSub = trW(uiLang_, StrId::SetHdrLibSub);
    } else if (activeTab_ == Tab::General) {
        tabTitle = trW(uiLang_, StrId::SetHdrGenTitle);
        tabSub = trW(uiLang_, StrId::SetHdrGenSub);
    } else if (activeTab_ == Tab::Dictionaries) {
        tabTitle = trW(uiLang_, StrId::SetHdrDictTitle);
        tabSub = trW(uiLang_, StrId::SetHdrDictSub);
    }

    float rightReserve = (activeTab_ == Tab::Library) ? 238.0f
                       : (activeTab_ == Tab::Dictionaries && dictDownloader_ ? 300.0f
                       : (activeTab_ == Tab::General ? 0.0f : 158.0f));
    float rightLimit = clientW_ - kBodyPadX - rightReserve;
    p.drawText(tabTitle, ui::text::title(), D2D1::RectF(m.cardLeft, kTitleBarH + 4.0f, rightLimit, kTitleBarH + 28.0f), p.br.primary.Get());
    p.drawText(tabSub, ui::text::subtitle(), D2D1::RectF(m.cardLeft, kTitleBarH + 30.0f, rightLimit, kTitleBarH + 50.0f), p.br.muted.Get());

    for (const auto& t : targets_) {
        if (!t.sticky || t.rect.top < kTitleBarH || t.rect.top >= kHeaderH) continue;
        bool hov = isTargetHovered(t.kind, t.index);
        if (t.kind == ACT_OPEN_ADVANCED && t.rect.left > sidebarW_) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAdvanced), hov);
        else if (t.kind == ACT_OPEN_ADD_MANUAL) p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAddLocal), hov);
        else if (t.kind == ACT_OPEN_MODELS_FOLDER) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnOpenFolder), hov);
        else if (t.kind == ACT_OPEN_DICT_CATALOG) p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SetBtnBrowseDicts), hov);
        else if (t.kind == ACT_DICT_ADD) {
            if (dictDownloader_) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAddDict), hov);
            else p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAddDict), hov);
        }
    }

    p.rt->DrawLine(D2D1::Point2F(m.contentX, kHeaderH), D2D1::Point2F(clientW_, kHeaderH), p.br.div.Get(), 1.0f);
}

void SettingsWindow::renderFooter(const ui::UiPainter& p, const LayoutMetrics& m) const {
    ComPtr<ID2D1SolidColorBrush> footBg;
    p.rt->CreateSolidColorBrush(p.pal.canvasBg, &footBg);
    p.rt->FillRectangle(D2D1::RectF(m.contentX + 1.0f, m.footerTop, clientW_, clientH_), footBg.Get());
    p.rt->DrawLine(D2D1::Point2F(m.contentX, m.footerTop), D2D1::Point2F(clientW_, m.footerTop), p.br.div.Get(), 1.0f);

    const bool canSave = hasPendingChanges();
    float textRight = clientW_ - kBodyPadX - 230.0f;
    if (dlSnap_.active) {
        float pct = (dlSnap_.totalBytes > 0)
            ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
            : 0.0f;
        std::wstring txt = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt,
                                  utf8ToWide(dlSnap_.displayName),
                                  std::to_wstring(static_cast<int>(std::round(pct * 100.0f))));
        std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
        if (!spd.empty()) txt += L" \x00B7 " + spd;
        p.drawText(txt, ui::text::caption(), D2D1::RectF(m.cardLeft, m.footerTop + 10.0f, textRight, m.footerTop + 26.0f),
                   p.br.accentTxt.Get());
        p.drawProgressBar({ m.cardLeft, m.footerTop + 32.0f, std::min(textRight, m.cardLeft + 260.0f), m.footerTop + 39.0f }, pct);
    } else if (hasPendingAiChanges()) {
        std::wstring pendTxt = trFmtW(uiLang_, StrId::SetPendingFmt, utf8ToWide(currentSelectedPipelineUtf8()));
        std::wstring unsavedLbl = trW(uiLang_, StrId::Unsaved);
        float pillW = p.measureBadgeW(unsavedLbl);
        float maxAvail = std::max(40.0f, textRight - m.cardLeft);
        float txtW = p.measureTextW(pendTxt, ui::text::caption(), std::max(40.0f, maxAvail - pillW - 8.0f));
        float totalW = std::min(maxAvail, pillW + 8.0f + txtW);
        float startX = std::max(m.cardLeft, textRight - totalW);
        float pillY = m.footerTop + (kFooterH - 20.0f) * 0.5f;
        p.drawPill(startX, pillY, unsavedLbl, p.br.warningSoft.Get(), p.br.warning.Get(), p.br.warning.Get());
        p.drawVCentered(pendTxt, ui::text::caption(),
                        { startX + pillW + 8.0f, m.footerTop, textRight, clientH_ }, p.br.warning.Get());
    } else if (!footerNotice_.empty()) {
        ID2D1Brush* nb = (footerNoticeKind_ == 2) ? p.br.success.Get()
                       : ((footerNoticeKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
        p.drawVCentered(footerNotice_, ui::text::caption(), { m.cardLeft, m.footerTop, textRight, clientH_ }, nb);
    } else if (canSave) {
        std::wstring pendTxt = trW(uiLang_, StrId::SetFooterDefaultTip);
        std::wstring unsavedLbl = trW(uiLang_, StrId::Unsaved);
        float pillW = p.measureBadgeW(unsavedLbl);
        float maxAvail = std::max(40.0f, textRight - m.cardLeft);
        float txtW = p.measureTextW(pendTxt, ui::text::caption(), std::max(40.0f, maxAvail - pillW - 8.0f));
        float totalW = std::min(maxAvail, pillW + 8.0f + txtW);
        float startX = std::max(m.cardLeft, textRight - totalW);
        float pillY = m.footerTop + (kFooterH - 20.0f) * 0.5f;
        p.drawPill(startX, pillY, unsavedLbl, p.br.warningSoft.Get(), p.br.warning.Get(), p.br.warning.Get());
        p.drawVCentered(pendTxt, ui::text::caption(),
                        { startX + pillW + 8.0f, m.footerTop, textRight, clientH_ }, p.br.warning.Get());
    } else if (activeTab_ != Tab::AiSetup) {
        p.drawVCentered(utf8ToWide(describePipelineUtf8(savedCfg_)), ui::text::caption(),
                        { m.cardLeft, m.footerTop, textRight, clientH_ }, p.br.muted.Get());
    } else {
        p.drawVCentered(trW(uiLang_, StrId::SetFooterDefaultTip), ui::text::caption(),
                        { m.cardLeft, m.footerTop, textRight, clientH_ }, p.br.muted.Get());
    }

    for (const auto& t : targets_) {
        if (!t.sticky || t.rect.top < m.footerTop) continue;
        if (t.kind == ACT_CANCEL) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, canSave ? StrId::Cancel : StrId::Close), isTargetHovered(ACT_CANCEL));
        } else if (t.kind == ACT_SAVE) {
            p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SaveAndApply), canSave && isTargetHovered(ACT_SAVE), canSave);
        }
    }
}

void SettingsWindow::renderDropdown(const ui::UiPainter& p) const {
    if (activeDropdown_ == DropdownKind::None || dropItems_.empty()) return;

    ComPtr<ID2D1SolidColorBrush> shBr;
    p.rt->CreateSolidColorBrush(ui::withAlpha(p.pal.shadowColor, 0.50f), &shBr);
    p.rt->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(dropRect_.left - 3.0f, dropRect_.top - 1.0f, dropRect_.right + 3.0f, dropRect_.bottom + 6.0f),
        ui::kRadiusInset + 2.0f, ui::kRadiusInset + 2.0f), shBr.Get());

    D2D1_ROUNDED_RECT drr = D2D1::RoundedRect(
        D2D1::RectF(dropRect_.left, dropRect_.top, dropRect_.right, dropRect_.bottom), ui::kRadiusInset, ui::kRadiusInset);
    p.rt->FillRoundedRectangle(drr, p.br.surface.Get());
    p.rt->DrawRoundedRectangle(drr, p.br.accentBd.Get(), 1.0f);

    bool tallItem = (activeDropdown_ == DropdownKind::VisionModel || activeDropdown_ == DropdownKind::TranslateModel);
    float itemH = tallItem ? kDropItemH : kDropItemCompactH;
    p.rt->PushAxisAlignedClip(
        D2D1::RectF(dropRect_.left + 2.0f, dropRect_.top + 3.0f, dropRect_.right - 2.0f, dropRect_.bottom - 3.0f),
        D2D1_ANTIALIAS_MODE_ALIASED);
    float iy = dropRect_.top + 5.0f - dropScrollY_;
    for (int i = 0; i < static_cast<int>(dropItems_.size()); ++i) {
        const auto& it = dropItems_[i];
        RectF ir{ dropRect_.left + 5.0f, iy, dropRect_.right - (dropMaxScrollY_ > 1.0f ? 12.0f : 5.0f), iy + itemH };
        if (ir.bottom < dropRect_.top || ir.top > dropRect_.bottom) {
            iy += itemH;
            continue;
        }
        bool hov = (i == dropHoverIdx_);
        if (it.selected || hov) {
            p.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ir.left, ir.top, ir.right, ir.bottom), 6.0f, 6.0f),
                                       it.selected ? p.br.accentSoft.Get() : p.br.ctrlHover.Get());
        }
        if (tallItem && !it.subtitle.empty()) {
            p.drawText(it.title, ui::text::caption(true), D2D1::RectF(ir.left + 11.0f, ir.top + 5.0f, ir.right - 26.0f, ir.top + 22.0f),
                       it.selected ? p.br.accentTxt.Get() : p.br.primary.Get());
            p.drawText(it.subtitle, ui::text::caption(), D2D1::RectF(ir.left + 11.0f, ir.top + 23.0f, ir.right - 26.0f, ir.bottom - 3.0f),
                       p.br.muted.Get());
        } else {
            p.drawVCentered(it.title, ui::text::kDropdownItem(it.selected), { ir.left + 10.0f, ir.top, ir.right - 26.0f, ir.bottom },
                            it.selected ? p.br.accentTxt.Get() : p.br.primary.Get());
        }
        if (it.selected) {
            float cx = ir.right - 14.0f, cy = (ir.top + ir.bottom) * 0.5f;
            p.rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy), D2D1::Point2F(cx - 1.0f, cy + 3.0f), p.br.accent.Get(), 1.7f);
            p.rt->DrawLine(D2D1::Point2F(cx - 1.0f, cy + 3.0f), D2D1::Point2F(cx + 4.5f, cy - 3.5f), p.br.accent.Get(), 1.7f);
        }
        iy += itemH;
    }
    p.rt->PopAxisAlignedClip();

    if (dropMaxScrollY_ > 1.0f) {
        float trackTop = dropRect_.top + 6.0f;
        float trackH = std::max(24.0f, dropRect_.height() - 12.0f);
        float fullH = dropRect_.height() + dropMaxScrollY_;
        float thumbH = std::max(24.0f, trackH * (dropRect_.height() / fullH));
        float thumbY = trackTop + (dropScrollY_ / dropMaxScrollY_) * (trackH - thumbH);
        ComPtr<ID2D1SolidColorBrush> sbBr;
        p.rt->CreateSolidColorBrush(p.pal.scrollThumb, &sbBr);
        p.rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(dropRect_.right - 7.5f, thumbY, dropRect_.right - 3.5f, thumbY + thumbH), 2.0f, 2.0f), sbBr.Get());
    }
}

} // namespace hoverdict
