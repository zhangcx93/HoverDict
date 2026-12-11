#pragma once

#include "ui/word_highlight_core.h"

#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict::locator_detail {

struct VisualGlyph {
    uint32_t cp = 0;
    char32_t folded = 0;
    bool isSpace = false;
    bool isCjk = false;
    float emStart = 0.0f;
    float emEnd = 0.0f;
};

struct WordVisualMetrics {
    int totalCps = 0;
    int cjkCps = 0;
    int spaceCount = 0;
    float visualEmWidth = 0.0f;
    std::vector<VisualGlyph> glyphs;

    bool isSingleCjk() const { return totalCps == 1 && cjkCps == 1 && spaceCount == 0; }
    bool isCjkDominant() const { return cjkCps > 0 && cjkCps * 2 >= totalCps; }
};

struct OcrLineGuidance {
    bool hasExactRect = false;
    RectI exactScreenRect{};
    bool hasHardLeft = false;
    int hardLeftScreen = 0;
    bool leftFromTrimmedPunct = false;
    bool hasHardRight = false;
    int hardRightScreen = 0;
    bool rightFromTrimmedPunct = false;
};

struct AnchorProjection {
    bool valid = false;
    bool lockLeft = false;
    bool lockRight = false;
    bool isShrink = false;
    int predL = 0;
    int predR = 0;
    float pxPerEm = 0.0f;
};

WordVisualMetrics measureWordVisualMetrics(const std::string& word);
int computeMedianInt(std::vector<int>& v);

int snapToColValley(const std::vector<float>& colSum,
                    float colThresh,
                    int targetX,
                    int minX,
                    int maxX,
                    int searchRadius);

void trimEdgeInk(const std::vector<float>& colSum, float thr, int& bx0, int& bx1);

OcrLineGuidance analyzeOcrLineHints(const std::string& word,
                                    const WordLocateHint& hint,
                                    int cursorX,
                                    int cursorY,
                                    float estWordWScreen,
                                    int lineHScreen);

AnchorProjection computeAnchorProjection(const WordVisualMetrics& wordMetrics,
                                         const std::string& anchorText,
                                         int kL,
                                         int kR,
                                         int lcx,
                                         float fontEmPx,
                                         int boundL,
                                         int boundR,
                                         const std::vector<float>& colSum,
                                         float colThresh);

} // namespace hoverdict::locator_detail
