#pragma once

#include "ui/dict_view_model.h"
#include "ui/reactive_kit.h"
#include "ui/win/design_system.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <tuple>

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

void drawEditorialHighlightsStyled(ID2D1RenderTarget* rt,
                                   IDWriteTextLayout* layout,
                                   float originX,
                                   float originY,
                                   const std::vector<HighlightRange16>& ranges,
                                   const D2D1_COLOR_F& bgCol,
                                   const D2D1_COLOR_F& ulCol,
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

void drawPinGlyph(ID2D1Factory* factory,
                  ID2D1RenderTarget* rt,
                  const RectF& btnRect,
                  bool pinned,
                  bool hovered,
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
                   float alpha = 1.0f,
                   bool isTypoStyle = false);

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

// Shared POS-aligned structured multi-dictionary layout & renderer (backed by cross-platform ui::DictCardModel).
struct SenseRowLayout {
    DictLineKind kind = DictLineKind::Definition;
    std::string pos;
    std::string senseNum;
    bool drawTopRule = false;
    bool hasExampleBar = false;
    bool subIsMuted = false;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> posLay;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> numLay;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> defLay;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> subLay;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> metaLay;
    float posX = 0.0f;
    float numX = 0.0f;
    float relX = 0.0f;
    float subRelX = 0.0f;
    float subRelY = 0.0f;
    float metaRelX = 0.0f;
    float metaRelY = 0.0f;
    float exBarX = 0.0f;
    float relY = 0.0f;
    float h = 0.0f;
};

struct DictBlockVisual {
    size_t blockIndex = 0;
    bool drawCardBg = false;
    RectF cardRect{};
    float posColW = 0.0f;
    float numColW = 0.0f;
    bool hasFooter = false;
    float footerY = 0.0f;
    bool canExpand = false;
    bool expanded = false;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> sourceLay;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> toggleLay;
    RectF toggleRect{};
    std::vector<SenseRowLayout> rows;

    // Zero-layout-jump collapsed sense-reel & subtle active-sense highlight state:
    bool useReel = false;
    float reelViewportTop = 0.0f;
    float reelViewportBottom = 0.0f;
    float reelTotalH = 0.0f;
    float reelScrollY = 0.0f;
    float targetReelScrollY = 0.0f;
    int matchedRowIdx = -1;
    int matchedReelIdx = -1;
    std::vector<SenseRowLayout> reelRows; // 0-based relY relative to reelViewportTop
};

struct DictSenseBlock {
    std::vector<DictBlockVisual> blocks;
    float posColW = 0.0f;
    float totalH = 0.0f;

    void clear() { blocks.clear(); posColW = 0.0f; totalH = 0.0f; }
    bool empty() const { return blocks.empty(); }

    bool buildFromModel(IDWriteFactory* dwrite,
                        const DictCardModel& model,
                        IDWriteTextFormat* fmtBadge,
                        IDWriteTextFormat* fmtDef,
                        IDWriteTextFormat* fmtMeta,
                        float availW,
                        float posGap,
                        float rowGap,
                        float lineDef,
                        float minPosW,
                        float maxPosW,
                        float posPad);

    void applySenseMatches(const DictCardModel& model, bool snapImmediate = false);
    bool advanceReelScroll(float dt, float epsDip = 0.15f);
    bool isReelAnimating(float epsDip = 0.15f) const;
    void snapReelScrollToTarget();

    void offsetY(float dy);
    int hitTestToggle(float relX, float relY) const;

    void draw(ID2D1RenderTarget* rt,
              float originX,
              float originY,
              float fontBadge,
              float fontDef,
              float pillH,
              float minPosW,
              float posPad,
              bool dark,
              const UiPalette& pal,
              int hoveredToggleBlock = -1,
              float matchHighlightAlpha = 1.0f) const;
};

enum class SentenceSide {
    None = 0,
    Source = 1,
    Translation = 2
};

struct AlignmentRange16 {
    std::vector<HighlightRange16> srcRanges;
    std::vector<HighlightRange16> trRanges;
    std::string srcSpeakText;
    std::string trSpeakText;
};

struct SentenceWordHover {
    int alignIdx = -1;                // >= 0 when hovering a mapped bidirectional alignment pair
    SentenceSide side = SentenceSide::None;
    HighlightRange16 fallbackRange{}; // Non-empty when hovering an unaligned clickable word token
    std::string speakText;            // Clean UTF-8 text to speak on click

    bool active() const { return alignIdx >= 0 || fallbackRange.length > 0; }
    bool isAligned() const { return alignIdx >= 0; }
    bool hasSpeakText() const { return !speakText.empty(); }

    bool operator==(const SentenceWordHover& o) const {
        return alignIdx == o.alignIdx && side == o.side &&
               fallbackRange.start == o.fallbackRange.start &&
               fallbackRange.length == o.fallbackRange.length;
    }
    bool operator!=(const SentenceWordHover& o) const { return !(*this == o); }
};

// Shared inset bilingual sentence card with editorial highlights, interactive hover word-pair mapping & top-right speaker glyph.
struct BilingualSentenceBlock {
    using SideKey = std::tuple<std::string, std::vector<TextSpan>, int32_t, IDWriteTextFormat*, IDWriteTextFormat*>;
    using AlignKey = std::tuple<uint64_t, uint64_t, std::vector<WordAlignment>>;

    Microsoft::WRL::ComPtr<IDWriteTextLayout> enLay;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> zhLay;
    std::wstring enWide;
    std::wstring zhWide;
    std::vector<HighlightRange16> enHl;
    std::vector<HighlightRange16> zhHl;
    std::vector<AlignmentRange16> alignRanges;
    bool srcIsCjk = false;
    bool trIsCjk = false;
    float enRelY = 0.0f;
    float zhRelY = 0.0f;
    float enH_ = 0.0f;
    float zhH_ = 0.0f;
    float enOptMid_ = 0.0f;
    float boxH = 0.0f;
    RectF speakerRelRect{}; // Relative to box top-left (boxX, boxY)
    MemoCell<SideKey> srcMemo_;
    MemoCell<SideKey> trMemo_;
    MemoCell<AlignKey> alignMemo_;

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
               float spkGap,
               const std::vector<WordAlignment>& alignments = {});

    // Hit-tests a box-local DIP point (relX = x - boxX, relY = y - boxY) against aligned pairs or clickable words.
    SentenceWordHover hitTest(float relX, float relY) const;

    // Returns the box-local DIP visual center of an alignment's first range on `side` (for QA / testing).
    bool getAlignmentCenterRel(size_t alignIdx, SentenceSide side, float& outRelX, float& outRelY) const;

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
              RectF* outSpeakerRect = nullptr,
              const SentenceWordHover* hover = nullptr) const;
};

} // namespace ui
} // namespace hoverdict
