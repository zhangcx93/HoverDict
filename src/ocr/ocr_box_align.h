#pragma once

#include "common/types.h"
#include "ocr/ocr_engine.h"
#include "ocr/sentence_extractor.h"

#include <string>
#include <vector>

namespace hoverdict {

// Language-agnostic Unicode folding key (letters + ASCII/superscript digits, stripping spaces,
// hyphens, quotes, brackets, and punctuation) for matching target words against OCR word/char boxes
// across Latin, CJK, Japanese, Korean, Arabic, Hebrew, Cyrillic, Greek, Indic, Thai, and Math.
std::string foldOcrAlignKey(const std::string& s);

// Reorders `opts.sourceLanguages` to prioritize the OCR language pack matching the dominant
// non-Latin Unicode script of `text` (CJK, Kana, Hangul, Cyrillic, Arabic, Greek, Hebrew).
OcrPickupOptions prioritizeOcrOptionsForTextScript(const OcrPickupOptions& opts,
                                                   const std::string& text);

// Computes a tight single-line image-pixel strip covering `hintRect` and `(anchorX, anchorY)`
// with horizontal margin to capture drifted PDF/canvas text layers in ~3-5ms of 2x OCR.
RectI computeSingleLineOcrStripPx(const CapturedImage& img,
                                  const RectI& hintRect,
                                  int anchorX,
                                  int anchorY);

// Language-agnostic alignment of `targetWord` to OCR word/character boxes on the target visual row.
// Supports exact single-box, contiguous multi-box (CJK per-char, hyphenated, superscripted `Ca`+`2+`,
// RTL logical order), single-box substring slicing (wrapped punctuation or merged tokens), and
// cursor-anchored 1-char OCR typo / dropped-superscript tolerance.
RectI alignWordToOcrLines(const CapturedImage& img,
                          const std::vector<OcrLineBox>& lines,
                          const std::string& targetWord,
                          int anchorX,
                          int anchorY,
                          const RectI& hintRect,
                          bool cursorIsExact);

// Tightens DirectText (UIA / macOS AX) primary and cross-line boxes to rendered ink; when a box
// edge bisects glyph ink or misses the cursor (e.g. PDF.js horizontal CSS drift), aligns the box
// geometrically against a tight 1-line 2x OCR pass using DirectText's exact UTF-8 token.
void refineDirectTextHitWithOcr(IOcrEngine& ocr,
                                const CapturedImage& img,
                                OcrHit& hit,
                                const OcrPickupOptions& opts);

// Splices sharper 2x single-line OCR word boxes over an unknown/merged 1x box on `targetRect`
// inside `lines` (in-place) so cross-line and single-line extraction re-runs cleanly on any script
// without language-specific dictionary prefix hacking. Returns true if `lines` was improved.
bool refineMergedOcrLineBoxAt2x(IOcrEngine& ocr,
                                const CapturedImage& img,
                                const RectI& targetRect,
                                const OcrPickupOptions& opts,
                                std::vector<OcrLineBox>& lines);

} // namespace hoverdict
