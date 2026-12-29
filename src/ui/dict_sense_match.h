#pragma once

#include "common/types.h"
#include "ui/dict_view_model.h"

#include <string>

namespace hoverdict {
namespace ui {

// Resolves which primary Definition sense in each dictionary block of `model` best matches
// the contextual LLM explanation `ai` (combining Smart Pipeline Decision index `ai.matchedSenseIdx`,
// `ai.contextMeaning`, highlighted target span(s) in `ai.translation`, and POS cues).
// Populates `DictViewBlock::matchedReelIdx` (for zero-jump collapsed reel scrolling) and
// `DictViewBlock::matchedLineIdx` (for subtle active-sense highlighting in collapsed & expanded views).
// Deterministic across collapsed and expanded states; leaves single-sense blocks untouched (-1).
void applyAiSenseMatchesToCardModel(DictCardModel& model,
                                    const DictEntry& entry,
                                    const AiExplainResult& ai,
                                    const std::string& targetLang = {});

} // namespace ui
} // namespace hoverdict
