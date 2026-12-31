#include "caption/caption_stage2_coordinator.h"
#include "ai/ai_chat_transport.h"
#include "common/utf8.h"

#include <utility>

namespace hoverdict {

namespace {

std::string makeCaptionErrorKey(bool isTranslation, CaptionErrorKind kind) {
    return std::string(isTranslation ? "T:" : "A:") + std::to_string(static_cast<int>(kind));
}

} // namespace

bool CaptionErrorState::recordAsr(const std::string& err, bool isUnconfigured) {
    if (err.empty()) return false;
    const std::string key = makeCaptionErrorKey(false, classifyCaptionError(err, isUnconfigured));
    const bool changed = (asrError != err || asrUnconfigured != isUnconfigured);
    asrError = err;
    asrUnconfigured = isUnconfigured;
    return changed && suppressedKey != key;
}

bool CaptionErrorState::recordTranslation(const std::string& err, bool isFinalJob) {
    if (err.empty()) return false;
    const CaptionErrorKind kind = classifyCaptionError(err, false);
    if (!isFinalJob && kind == CaptionErrorKind::NetworkTimeout) {
        if (++transientSpecTimeouts < 2u) return false;
    } else {
        transientSpecTimeouts = 0;
    }
    const std::string key = makeCaptionErrorKey(true, kind);
    const bool changed = (translationError != err);
    translationError = err;
    return changed && suppressedKey != key;
}

bool CaptionErrorState::clearAsr() {
    const bool had = !asrError.empty();
    asrError.clear();
    asrUnconfigured = false;
    if (suppressedKey.rfind("A:", 0) == 0) suppressedKey.clear();
    return had;
}

bool CaptionErrorState::clearTranslation() {
    const bool had = !translationError.empty();
    translationError.clear();
    transientSpecTimeouts = 0;
    if (suppressedKey.rfind("T:", 0) == 0) suppressedKey.clear();
    return had;
}

void CaptionErrorState::clearAll() {
    asrError.clear();
    asrUnconfigured = false;
    translationError.clear();
    suppressedKey.clear();
    transientSpecTimeouts = 0;
}

bool CaptionErrorState::dismissActive(CaptionDisplayMode mode) {
    std::string key;
    if (!asrError.empty()) {
        key = makeCaptionErrorKey(false, classifyCaptionError(asrError, asrUnconfigured));
    } else if (!translationError.empty() && mode != CaptionDisplayMode::OriginalOnly) {
        key = makeCaptionErrorKey(true, classifyCaptionError(translationError, false));
    }
    if (key.empty() || suppressedKey == key) return false;
    suppressedKey = std::move(key);
    return true;
}

void CaptionErrorState::applyToSnapshot(CaptionViewSnapshot& snap, const std::string& defaultListeningStatus) const {
    if (!asrError.empty()) {
        const auto kind = classifyCaptionError(asrError, asrUnconfigured);
        if (suppressedKey != makeCaptionErrorKey(false, kind)) {
            snap.errorMessage = asrError;
            snap.errorKind = kind;
            snap.errorIsTranslation = false;
            snap.isErrorStatus = true;
        } else {
            snap.isErrorStatus = false;
            snap.statusText = defaultListeningStatus;
        }
    } else if (!translationError.empty() && snap.displayMode != CaptionDisplayMode::OriginalOnly) {
        const auto kind = classifyCaptionError(translationError, false);
        if (suppressedKey != makeCaptionErrorKey(true, kind)) {
            snap.errorMessage = translationError;
            snap.errorKind = kind;
            snap.errorIsTranslation = true;
            snap.isErrorStatus = true;
        }
    }
}

CaptionTranslateTarget buildCaptionTranslateTarget(const AppConfig& cfg, const ResolvedCaptionRoute& route) {
    CaptionTranslateTarget t;
    t.endpoint = route.translateEndpoint;
    t.model = route.translateModel;
    t.fallbackModel = route.translateFallbackModel;
    t.apiKey = route.translateApiKey;
    t.isDedicatedMt = route.translateIsDedicatedMt;
    const AiProvider prov = cfg.ai.effectiveProvider();
    t.isBuiltinLocal = (prov == AiProvider::BuiltinLocal);
    const bool isLocalProvider = (prov == AiProvider::BuiltinLocal || prov == AiProvider::ExternalLocal);
    t.isLocalServer = isLocalProvider ||
                      ai_detail::isLocalEndpointUrl(route.translateEndpoint) ||
                      (ai_detail::detectCloudConnector(route.translateEndpoint) ==
                       ai_detail::CloudConnectorKind::OllamaNative);
    t.targetLanguage = cfg.targetLanguage;
    t.sourceLanguages = cfg.sourceLanguages;
    return t;
}

bool isStructuredCaptionTranslateTarget(const CaptionTranslateTarget& target) {
    return !target.endpoint.empty() && !target.model.empty() && !target.isDedicatedMt;
}

void executeCaptionLlmEffects(uint64_t gen,
                              const AppConfig& cfg,
                              const ResolvedCaptionRoute& route,
                              CaptionDisplayMode mode,
                              const std::vector<CaptionLlmEffect>& effects,
                              CaptionTranslationPool& translationPool,
                              CaptionContextAccumulator& contextAccumulator) {
    if (effects.empty()) return;
    const bool routeReady = (mode != CaptionDisplayMode::OriginalOnly &&
                             !route.translateEndpoint.empty() && !route.translateModel.empty());
    if (!routeReady) {
        for (const auto& eff : effects) {
            if (eff.kind == CaptionLlmEffectKind::Cancel && eff.pieceId != 0) {
                translationPool.cancelJob(gen, eff.pieceId, eff.jobId);
            } else if (eff.kind != CaptionLlmEffectKind::Cancel && eff.isFinal && eff.pieceId != 0) {
                contextAccumulator.notifyFinalizedSegment(gen);
            }
        }
        return;
    }

    const CaptionTranslateTarget target = buildCaptionTranslateTarget(cfg, route);
    const std::string sceneBlock = contextAccumulator.currentContext().formatForTranslationSystemPrompt();

    for (const auto& eff : effects) {
        if (eff.pieceId == 0) continue;
        switch (eff.kind) {
            case CaptionLlmEffectKind::Cancel:
                translationPool.cancelJob(gen, eff.pieceId, eff.jobId);
                break;
            case CaptionLlmEffectKind::PromoteToFinal:
                translationPool.promoteToFinal(gen, eff.pieceId, eff.jobId, eff.basedOnSourceRev);
                break;
            case CaptionLlmEffectKind::Submit: {
                if (!eff.window.valid()) break;
                CaptionTranslateJob job;
                job.sessionGen = gen;
                job.effect = eff;
                job.target = target;
                job.sceneContextBlock = sceneBlock;
                translationPool.submit(std::move(job));
                break;
            }
        }
    }
}

} // namespace hoverdict
