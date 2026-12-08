#pragma once

#include "ui/design_system.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {
namespace ui {

struct HighlightRange16 {
    uint32_t start = 0;
    uint32_t length = 0;
};

float getOpticalMidOffset(IDWriteTextLayout* layout, float fontSize, float factor = 0.35f);

std::vector<HighlightRange16> buildCleanHighlightRanges16(const std::string& utf8Text,
                                                          const std::vector<TextSpan>& utf8Spans);

void drawAlignedPosBadge(ID2D1RenderTarget* rt,
                         const std::string& pos,
                         IDWriteTextLayout* posLayout,
                         float posFontSize,
                         IDWriteTextLayout* defLayout,
                         float defFontSize,
                         float x,
                         float defY,
                         float pillW,
                         float pillH,
                         bool dark,
                         float alpha = 1.0f);

void drawEditorialHighlights(ID2D1RenderTarget* rt,
                             IDWriteTextLayout* layout,
                             float originX,
                             float originY,
                             const std::vector<HighlightRange16>& ranges,
                             const UiPalette& pal,
                             float fontSize,
                             bool isCjk,
                             float alpha = 1.0f);

void drawSpeakerGlyph(ID2D1Factory* factory,
                      ID2D1RenderTarget* rt,
                      const RectF& btnRect,
                      bool hovered,
                      bool pulsing,
                      float pulsePhase,
                      const UiPalette& pal);

float measureLemmaChipWidth(IDWriteTextLayout* wordLayout);

void drawLemmaChip(ID2D1Factory* factory,
                   ID2D1RenderTarget* rt,
                   IDWriteFactory* dwrite,
                   const RectF& chipRect,
                   IDWriteTextLayout* wordLayout,
                   const std::wstring& wordText,
                   bool isReturnArrow,
                   bool hovered,
                   const UiPalette& pal,
                   bool dark,
                   float alpha = 1.0f);

void drawRightAlignedPill(ID2D1RenderTarget* rt,
                          IDWriteTextLayout* layout,
                          float fontSize,
                          float rightX,
                          float midY,
                          float pillH,
                          float padX,
                          const D2D1_COLOR_F& bgCol,
                          const D2D1_COLOR_F& bdCol,
                          ID2D1Brush* fgBr);

void drawStatusDotHint(ID2D1RenderTarget* rt,
                       float x,
                       float y,
                       IDWriteTextLayout* layout,
                       float fontSize,
                       float dotOffsetX,
                       float textOffsetX,
                       const D2D1_COLOR_F& dotCol,
                       ID2D1Brush* textBr);

// Shared dictionary-card font scale & DirectWrite format set (MainWindow + PopupWindow).
struct DictFontSizes {
    float headword, phonetic, badge, badgeCjk, meta, metaCjk;
    float def, lineDef, section, sectionCjk;
    float sentEn, lineSentEn, sentZh, lineSentZh;
};

struct DictTextFormats {
    Microsoft::WRL::ComPtr<IDWriteTextFormat> headword, phonetic, badge, meta, def, section, sentEn, sentZh;
    UiLang builtLang = UiLang::En;
    bool built = false;

    void rebuild(IDWriteFactory* dwrite, UiLang uiLang, const DictFontSizes& sz);
    void reset();
};

// Shared POS-aligned dictionary sense list layout & renderer.
struct SenseRowLayout {
    std::string pos;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> posLay;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> defLay;
    float relY = 0.0f;
    float h = 0.0f;
};

struct DictSenseBlock {
    std::vector<SenseRowLayout> rows;
    float posColW = 0.0f;
    float totalH = 0.0f;

    void clear() { rows.clear(); posColW = 0.0f; totalH = 0.0f; }

    bool build(IDWriteFactory* dwrite,
               const DictEntry& dict,
               const std::string& targetLang,
               IDWriteTextFormat* fmtBadge,
               IDWriteTextFormat* fmtDef,
               float availW,
               float posGap,
               float rowGap,
               float lineDef,
               float minPosW,
               float maxPosW,
               float posPad,
               size_t maxSenses,
               bool includeRawFallback);

    void draw(ID2D1RenderTarget* rt,
              float originX,
              float originY,
              float posGap,
              float fontBadge,
              float fontDef,
              float pillH,
              float minPosW,
              float posPad,
              bool dark,
              ID2D1Brush* defBr) const;
};

// Shared inset bilingual sentence card with editorial highlights + top-right speaker glyph.
struct BilingualSentenceBlock {
    Microsoft::WRL::ComPtr<IDWriteTextLayout> enLay;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> zhLay;
    std::vector<HighlightRange16> enHl;
    std::vector<HighlightRange16> zhHl;
    bool srcIsCjk = false;
    bool trIsCjk = false;
    float enRelY = 0.0f;
    float zhRelY = 0.0f;
    float boxH = 0.0f;
    RectF speakerRelRect{}; // Relative to box top-left (boxX, boxY)

    void clear();

    bool build(IDWriteFactory* dwrite,
               const HighlightedText& sentence,
               const HighlightedText& translation,
               IDWriteTextFormat* fmtSentEn,
               IDWriteTextFormat* fmtSentZh,
               float fontSentEn,
               float lineSentEn,
               float lineSentZh,
               float boxW,
               float spkSize,
               float spkRightInset,
               float spkGap);

    void draw(ID2D1Factory* factory,
              ID2D1RenderTarget* rt,
              float boxX,
              float boxY,
              float boxW,
              float fontSentEn,
              float fontSentZh,
              const UiPalette& pal,
              float alpha,
              bool hoveredSpeaker,
              bool pulsingSpeaker,
              float pulsePhase,
              RectF* outSpeakerRect = nullptr) const;
};

} // namespace ui
} // namespace hoverdict
