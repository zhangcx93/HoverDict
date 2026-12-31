#pragma once

#include "caption/caption_center.h"
#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "common/types.h"

#include <cstdint>
#include <vector>

namespace hoverdict {

CaptionTranslateTarget buildCaptionTranslateTarget(const AppConfig& cfg, const ResolvedCaptionRoute& route);
bool isStructuredCaptionTranslateTarget(const CaptionTranslateTarget& target);

// Stateless executor translating pure `CaptionLlmEffect`s emitted by `LlmTranslationWatcher`
// into async `CaptionTranslationPool` submissions, promotions, and cancellations outside `stateMu`.
void executeCaptionLlmEffects(uint64_t gen,
                              const AppConfig& cfg,
                              const ResolvedCaptionRoute& route,
                              CaptionDisplayMode mode,
                              const std::vector<CaptionLlmEffect>& effects,
                              CaptionTranslationPool& translationPool,
                              CaptionContextAccumulator& contextAccumulator);

} // namespace hoverdict
