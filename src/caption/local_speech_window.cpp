#include "caption/local_speech_stream.h"
#include "caption/caption_stream_align.h"
#include "common/utf8.h"

#include <algorithm>
#include <vector>

namespace hoverdict {

namespace {

std::string truncateTailUtf8Clean(const std::string& text, size_t maxBytes) {
    const std::string t = trimAscii(text);
    if (t.size() <= maxBytes) return t;
    size_t start = t.size() - maxBytes;
    while (start < t.size() && (static_cast<unsigned char>(t[start]) & 0xC0u) == 0x80u) {
        ++start;
    }
    if (start > 0 && start < t.size() && static_cast<unsigned char>(t[start]) < 0x80u && t[start] != ' ') {
        const size_t sp = t.find(' ', start);
        if (sp != std::string::npos && sp + 1 < t.size() && (t.size() - (sp + 1)) >= 16) {
            start = sp + 1;
        }
    }
    return trimAscii(t.substr(start));
}

bool isValidLangNameToken(const std::string& s) {
    if (s.size() < 2u || s.size() > 24u) return false;
    for (char c : s) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == ' ')) return false;
    }
    return true;
}

std::string stripAsrPromptMetadataHeaders(std::string raw) {
    for (char& c : raw) if (c == '\r' || c == '\n' || c == '\t') c = ';';
    if (const size_t sc = raw.find("<scene>"); sc != std::string::npos) raw.erase(sc, 7);
    if (const size_t esc = raw.find("</scene>"); esc != std::string::npos) raw.erase(esc, 8);

    std::vector<std::string> cleanTerms;
    for (size_t pos = 0; pos < raw.size(); ) {
        size_t sep = raw.find(';', pos);
        if (sep == std::string::npos) sep = raw.size();
        std::string seg = trimAscii(raw.substr(pos, sep - pos));
        pos = sep + 1;
        if (seg.empty()) continue;
        if (asciiStartsWithIgnoreCase(seg, "topic:") || asciiStartsWithIgnoreCase(seg, "context:") ||
            asciiStartsWithIgnoreCase(seg, "subject:") || asciiStartsWithIgnoreCase(seg, "scene:")) {
            continue;
        }
        for (const char* pfx : { "terms:", "glossary:", "asr:", "vocabulary:", "keywords:", "hints:" }) {
            const size_t n = std::char_traits<char>::length(pfx);
            if (asciiStartsWithIgnoreCase(seg, pfx)) { seg = trimAscii(seg.substr(n)); break; }
        }
        for (size_t cPos = 0; cPos < seg.size(); ) {
            size_t cm = seg.find(',', cPos);
            if (cm == std::string::npos) cm = seg.size();
            std::string tok = trimAscii(seg.substr(cPos, cm - cPos));
            cPos = cm + 1;
            if (const size_t eq = tok.find('='); eq != std::string::npos) tok = trimAscii(tok.substr(0, eq));
            if (const size_t lp = tok.find('('); lp != std::string::npos) tok = trimAscii(tok.substr(0, lp));
            if (!tok.empty()) cleanTerms.push_back(std::move(tok));
        }
    }
    std::string out;
    for (const auto& t : cleanTerms) {
        if (!out.empty()) out += ", ";
        out += t;
    }
    return out;
}

struct ScriptPrefixUnit {
    size_t endByte = 0;
    size_t rollbackCost = 0;
    bool isWord = false;
    std::string normKey;
};

std::vector<ScriptPrefixUnit> tokenizeLocalScriptUnits(const std::string& t,
                                                       size_t wordCost,
                                                       size_t cjkCost) {
    std::vector<ScriptPrefixUnit> units;
    auto isWs = [](uint32_t cp) { return cp <= 0x20u || cp == 0x3000u; };
    auto isCjkOrKana = [](uint32_t cp) { return isCjkIdeographCp(cp) || isKanaCp(cp); };
    auto isWordCore = [](uint32_t cp) { return isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9'); };

    for (size_t i = 0; i < t.size(); ) {
        const size_t b0 = i;
        const uint32_t cp = decodeUtf8Codepoint(t, i);
        if (isWs(cp)) continue;

        if (isCjkOrKana(cp)) {
            std::string key;
            encodeUtf8Codepoint(toLowerCodepoint(cp), key);
            size_t endB = i;
            while (endB < t.size()) {
                size_t next = endB;
                const uint32_t pCp = decodeUtf8Codepoint(t, next);
                if (isWs(pCp) || isCjkOrKana(pCp) || isWordCore(pCp)) break;
                endB = next;
            }
            units.push_back(ScriptPrefixUnit{ endB, cjkCost, false, std::move(key) });
            i = endB;
            continue;
        }

        if (isWordCore(cp)) {
            std::string key;
            encodeUtf8Codepoint(toLowerCodepoint(cp), key);
            size_t endB = i;
            size_t subSegments = 1u;
            bool sawConnector = false;
            while (endB < t.size()) {
                size_t next = endB;
                const uint32_t nCp = decodeUtf8Codepoint(t, next);
                if (isWs(nCp) || isCjkOrKana(nCp)) break;
                if (isWordCore(nCp)) {
                    if (sawConnector && subSegments < 2u) ++subSegments;
                    sawConnector = false;
                    encodeUtf8Codepoint(toLowerCodepoint(nCp), key);
                } else if (nCp == '-' || nCp == '/' || nCp == '_') {
                    sawConnector = true;
                }
                endB = next;
            }
            units.push_back(ScriptPrefixUnit{ endB, wordCost * subSegments, true, std::move(key) });
            i = endB;
            continue;
        }
        if (!units.empty()) units.back().endByte = i;
        (void)b0;
    }
    return units;
}

} // namespace

std::string buildLocalAsrSystemContext(const std::string& asrContextHint,
                                       const std::string& priorTranscriptTail,
                                       size_t maxBytes) {
    if (maxBytes == 0) return {};
    const std::string hint = trimAscii(truncateUtf8Bytes(trimAscii(asrContextHint), std::min<size_t>(180, maxBytes)));
    const size_t tailBudget = hint.empty()
        ? std::min<size_t>(200, maxBytes)
        : ((maxBytes > hint.size() + 24) ? std::min<size_t>(160, maxBytes - hint.size() - 1) : 0);
    const std::string tail = (tailBudget >= 24) ? truncateTailUtf8Clean(priorTranscriptTail, tailBudget) : std::string{};

    if (hint.empty()) return tail;
    if (tail.empty()) return hint;
    return hint + "\n" + tail;
}

std::string buildWhisperNaturalPrompt(const std::string& asrContextHint,
                                      const std::string& priorTranscriptTail,
                                      size_t maxBytes) {
    if (maxBytes == 0) return {};
    const std::string cleanTerms = trimAscii(truncateUtf8Bytes(
        stripAsrPromptMetadataHeaders(asrContextHint), std::min<size_t>(160, maxBytes)));
    const size_t tailBudget = cleanTerms.empty()
        ? maxBytes
        : ((maxBytes > cleanTerms.size() + 18) ? (maxBytes - cleanTerms.size() - 2) : 0);
    const std::string tail = (tailBudget >= 16) ? truncateTailUtf8Clean(priorTranscriptTail, tailBudget) : std::string{};
    if (cleanTerms.empty()) return tail;
    if (tail.empty()) return cleanTerms;
    return truncateUtf8Bytes(cleanTerms + ". " + tail, maxBytes);
}

bool isLocalAsrSystemPromptEcho(const std::string& rawTranscript,
                                const std::string& asrContextHint,
                                const std::string& systemContext) {
    const std::string normOut = normalizeCaptionCompareKey(rawTranscript);
    if (normOut.empty()) return false;
    if (!systemContext.empty()) {
        const std::string normSys = normalizeCaptionCompareKey(systemContext);
        if (!normSys.empty() && normOut == normSys) return true;
    }
    if (!asrContextHint.empty()) {
        const std::string normHint = normalizeCaptionCompareKey(asrContextHint);
        if (normHint.size() >= 8 && normOut == normHint) return true;
        const std::string normNat = normalizeCaptionCompareKey(stripAsrPromptMetadataHeaders(asrContextHint));
        if (normNat.size() >= 8 && normOut == normNat) return true;
    }
    return false;
}

std::string computeQwenAsrStablePrefix(const std::string& text,
                                       size_t unfixedWords,
                                       size_t unfixedCjkChars) {
    const std::string t = trimAscii(text);
    if (t.empty()) return {};
    const size_t w = std::max<size_t>(1u, unfixedWords);
    const size_t c = std::max<size_t>(1u, unfixedCjkChars);
    const auto units = tokenizeLocalScriptUnits(t, /*wordCost=*/c, /*cjkCost=*/w);
    if (units.empty()) return {};

    const size_t targetRollback = w * c;
    size_t rolledCost = 0;
    size_t cutCount = units.size();
    while (cutCount > 0 && rolledCost < targetRollback) {
        --cutCount;
        rolledCost += units[cutCount].rollbackCost;
    }
    if (cutCount == 0 || rolledCost < targetRollback) return {};

    size_t prefWords = 0, prefCjk = 0;
    for (size_t k = 0; k < cutCount; ++k) {
        if (units[k].isWord) ++prefWords;
        else ++prefCjk;
    }
    if (prefWords * 2u + prefCjk < 3u) return {};
    return trimAscii(t.substr(0, units[cutCount - 1u].endByte));
}

std::string computeLocalAgreementPrefix(const std::string& prevText,
                                        const std::string& curText) {
    const std::string p = trimAscii(prevText);
    const std::string c = trimAscii(curText);
    if (p.empty() || c.empty()) return {};
    const auto pUnits = tokenizeLocalScriptUnits(p, 1u, 1u);
    const auto cUnits = tokenizeLocalScriptUnits(c, 1u, 1u);
    const size_t n = std::min(pUnits.size(), cUnits.size());
    size_t matched = 0;
    while (matched < n && !pUnits[matched].normKey.empty() &&
           pUnits[matched].normKey == cUnits[matched].normKey) {
        ++matched;
    }
    return (matched == 0) ? std::string{} : trimAscii(c.substr(0, cUnits[matched - 1u].endByte));
}

bool parseQwenAsrLanguageHeader(const std::string& reasoningText,
                                const std::string& rawContent,
                                std::string& outLangHeader,
                                bool& outIsSilence) {
    outLangHeader.clear();
    outIsSilence = false;

    auto extractFrom = [&](const std::string& src) -> bool {
        const std::string s = trimAscii(src);
        if (!asciiStartsWithIgnoreCase(s, "language ")) return false;
        size_t end = s.find("<asr_text>");
        if (end == std::string::npos) {
            end = s.find('\n');
            if (end == std::string::npos) end = s.size();
        }
        std::string header = trimAscii(s.substr(0, end));
        if (header.size() <= 9u) return false;
        const std::string langName = trimAscii(header.substr(9));
        if (!isValidLangNameToken(langName)) return false;
        if (toLowerAscii(langName) == "none") {
            outIsSilence = true;
            return true;
        }
        outLangHeader = "language " + langName;
        return true;
    };

    if (!reasoningText.empty() && extractFrom(reasoningText)) return true;
    if (!rawContent.empty()) {
        const size_t tag = rawContent.find("<asr_text>");
        if (tag != std::string::npos && extractFrom(rawContent.substr(0, tag))) return true;
        if (extractFrom(rawContent)) return true;
    }
    return false;
}

std::string mapQwenAsrLanguageHeaderToBcp47(const std::string& langHeader) {
    std::string s = toLowerAscii(trimAscii(langHeader));
    if (s.rfind("language ", 0) == 0) s = trimAscii(s.substr(9));
    if (s.empty() || s == "none") return {};
    if (s == "chinese" || s == "mandarin") return "zh";
    if (s == "cantonese") return "yue";
    if (s == "english") return "en";
    if (s == "japanese") return "ja";
    if (s == "korean") return "ko";
    if (s == "french") return "fr";
    if (s == "german") return "de";
    if (s == "spanish") return "es";
    if (s == "russian") return "ru";
    if (s == "arabic") return "ar";
    if (s == "portuguese") return "pt";
    if (s == "italian") return "it";
    if (s == "turkish") return "tr";
    if (s == "vietnamese") return "vi";
    if (s == "thai") return "th";
    if (s == "indonesian") return "id";
    if (s == "hindi") return "hi";
    if (s == "malay") return "ms";
    if (s == "dutch") return "nl";
    if (s == "swedish") return "sv";
    if (s == "danish") return "da";
    if (s == "finnish") return "fi";
    if (s == "polish") return "pl";
    if (s == "czech") return "cs";
    if (s == "filipino") return "fil";
    if (s == "persian") return "fa";
    if (s == "greek") return "el";
    if (s == "romanian") return "ro";
    if (s == "hungarian") return "hu";
    if (s == "macedonian") return "mk";
    return {};
}

LocalSpeechAudioWindow::LocalSpeechAudioWindow(LocalSpeechWindowConfig cfg) : cfg_(cfg) {
    if (cfg_.frameSamples < 80) cfg_.frameSamples = 320;
    if (cfg_.endPauseSilenceFrames < 10) cfg_.endPauseSilenceFrames = 35;
    if (cfg_.leadInMinFrames < 8) cfg_.leadInMinFrames = 28;
    if (cfg_.redecodeStepFrames < 6) cfg_.redecodeStepFrames = 28;
    if (cfg_.softSlideFrames < 80) cfg_.softSlideFrames = 1000;
    if (cfg_.hardSlideFrames < cfg_.softSlideFrames + 20) cfg_.hardSlideFrames = cfg_.softSlideFrames + 150;
    if (cfg_.keepAfterSlideFrames > 20) cfg_.keepAfterSlideFrames = 4;
    effectiveStepFrames_ = cfg_.redecodeStepFrames;
    effectiveSoftSlideFrames_ = cfg_.softSlideFrames;
    effectiveHardSlideFrames_ = cfg_.hardSlideFrames;
    partialFrame_.reserve(cfg_.frameSamples);
}

void LocalSpeechAudioWindow::reset() {
    detector_.reset();
    partialFrame_.clear();
    preRoll_.clear();
    activeFrames_.clear();
    pendingFinals_.clear();
    inUtterance_ = false;
    totalFramesInUtt_ = 0;
    totalVoicedInUtt_ = 0;
    activeVoicedCount_ = 0;
    consecutiveVoice_ = 0;
    consecutiveSilence_ = 0;
    maxSilenceSinceSnap_ = 0;
    lastSnapUttId_ = 0;
    lastSnapTotalFrames_ = 0;
    lastSnapVoicedFrames_ = 0;
    lastSnapTrailSilence_ = 0;
    maxSilenceSinceSnap_ = consecutiveSilence_;
    hasCachedInterim_ = false;
    cachedInterimUttId_ = 0;
    cachedInterimVoiced_ = 0;
    cachedInterimTrailSil_ = 0;
    cachedInterimText_.clear();
    cachedInterimLangHeader_.clear();
}

void LocalSpeechAudioWindow::adaptToDecodeLatencyMs(uint64_t decodeMs) {
    const double d = static_cast<double>(std::clamp<uint64_t>(decodeMs, 20ULL, 12000ULL));
    emaDecodeMs_ = (emaDecodeMs_ <= 1.0) ? d : (emaDecodeMs_ * 0.65 + d * 0.35);

    if (emaDecodeMs_ <= 450.0) {
        effectiveStepFrames_ = cfg_.redecodeStepFrames;
        effectiveSoftSlideFrames_ = cfg_.softSlideFrames;
        effectiveHardSlideFrames_ = cfg_.hardSlideFrames;
    } else if (emaDecodeMs_ <= 1200.0) {
        effectiveStepFrames_ = std::max(cfg_.redecodeStepFrames, static_cast<size_t>(42));  // ~840 ms
        effectiveSoftSlideFrames_ = std::min(cfg_.softSlideFrames, static_cast<size_t>(700)); // 14.0 s
        effectiveHardSlideFrames_ = std::min(cfg_.hardSlideFrames, static_cast<size_t>(850)); // 17.0 s
    } else {
        effectiveStepFrames_ = std::max(cfg_.redecodeStepFrames, static_cast<size_t>(60));  // 1.2 s
        effectiveSoftSlideFrames_ = std::min(cfg_.softSlideFrames, static_cast<size_t>(500)); // 10.0 s
        effectiveHardSlideFrames_ = std::min(cfg_.hardSlideFrames, static_cast<size_t>(620)); // 12.4 s
    }
}

float LocalSpeechAudioWindow::computeMeanVoicedRms(size_t frameCount, size_t& outVoicedCount) const {
    outVoicedCount = 0;
    double sum = 0.0;
    const size_t n = std::min(frameCount, activeFrames_.size());
    for (size_t i = 0; i < n; ++i) {
        if (activeFrames_[i].isVoice) {
            ++outVoicedCount;
            sum += activeFrames_[i].rms;
        }
    }
    return (outVoicedCount > 0) ? static_cast<float>(sum / static_cast<double>(outVoicedCount)) : 0.0f;
}

size_t LocalSpeechAudioWindow::trimExcessTrailingSilence(size_t frameCount) const {
    size_t end = std::min(frameCount, activeFrames_.size());
    const size_t pad = cfg_.tailSilenceKeepFrames;
    while (end > cfg_.minActiveVoiceFrames + pad && !activeFrames_[end - 1].isVoice) {
        bool allTailSilent = true;
        for (size_t k = end - pad; k < end; ++k) {
            if (activeFrames_[k].isVoice) { allTailSilent = false; break; }
        }
        if (!allTailSilent) break;
        --end;
    }
    return end;
}

void LocalSpeechAudioWindow::buildNormalizedPcm(size_t frameCount, std::vector<int16_t>& outPcm) const {
    const size_t n = std::min(frameCount, activeFrames_.size());
    outPcm.clear();
    outPcm.reserve(n * cfg_.frameSamples);
    for (size_t i = 0; i < n; ++i) {
        outPcm.insert(outPcm.end(), activeFrames_[i].samples.begin(), activeFrames_[i].samples.end());
    }
}

void LocalSpeechAudioWindow::pushPendingFinal(LocalAsrDecodeTask&& task) {
    while (pendingFinals_.size() >= cfg_.maxPendingFinals) {
        pendingFinals_.pop_front();
    }
    pendingFinals_.push_back(std::move(task));
}

void LocalSpeechAudioWindow::finalizeActiveUtterance() {
    if (!inUtterance_ || activeFrames_.empty()) {
        inUtterance_ = false;
        activeFrames_.clear();
        activeVoicedCount_ = 0;
        consecutiveVoice_ = 0;
        consecutiveSilence_ = 0;
        maxSilenceSinceSnap_ = 0;
        return;
    }

    size_t voiced = 0;
    const float meanRms = computeMeanVoicedRms(activeFrames_.size(), voiced);
    const bool alreadyShownOrSnapped =
        (hasCachedInterim_ && cachedInterimUttId_ == utteranceId_) || (lastSnapUttId_ == utteranceId_);
    if (voiced >= cfg_.minActiveVoiceFrames && meanRms >= (alreadyShownOrSnapped ? 0.0015f : 0.0030f)) {
        const bool canReuseZeroCost =
            hasCachedInterim_ &&
            cachedInterimUttId_ == utteranceId_ &&
            cachedInterimVoiced_ == totalVoicedInUtt_ &&
            cachedInterimTrailSil_ >= cfg_.minTrailSilenceForReuse &&
            !cachedInterimText_.empty();

        LocalAsrDecodeTask task;
        task.utteranceId = utteranceId_;
        task.totalFramesAtSnap = totalFramesInUtt_;
        task.totalVoicedAtSnap = totalVoicedInUtt_;
        task.trailingSilenceFrames = consecutiveSilence_;
        task.maxSilenceFramesSinceSnap = std::max(maxSilenceSinceSnap_, consecutiveSilence_);
        task.isFinal = true;
        if (canReuseZeroCost) {
            task.reuseCachedTranscript = true;
            task.cachedFinalTranscript = cachedInterimText_;
            task.cachedFinalLangHeader = cachedInterimLangHeader_;
        } else {
            const size_t trimmedEnd = trimExcessTrailingSilence(activeFrames_.size());
            buildNormalizedPcm(trimmedEnd, task.pcm16Mono);
        }
        pushPendingFinal(std::move(task));
    }

    preRoll_.clear();
    const size_t seedStart = (activeFrames_.size() > 4) ? (activeFrames_.size() - 4) : 0;
    for (size_t i = seedStart; i < activeFrames_.size(); ++i) {
        preRoll_.push_back(std::move(activeFrames_[i]));
    }
    activeFrames_.clear();
    activeVoicedCount_ = 0;
    consecutiveVoice_ = 0;
    consecutiveSilence_ = 0;
    maxSilenceSinceSnap_ = 0;
    inUtterance_ = false;
    hasCachedInterim_ = false;
    cachedInterimText_.clear();
    cachedInterimLangHeader_.clear();
}

void LocalSpeechAudioWindow::cutActiveWindowAtValley(bool triggeredByBreathPause) {
    const size_t total = activeFrames_.size();
    if (total <= 60u) return;

    auto scorePauseValleyAt = [&](size_t i) -> float {
        const float wRms = activeFrames_[i - 1].rms + activeFrames_[i].rms + activeFrames_[i + 1].rms;
        const bool nonVoiceTriplet =
            !activeFrames_[i - 1].isVoice && !activeFrames_[i].isVoice && !activeFrames_[i + 1].isVoice;
        if (!nonVoiceTriplet) return wRms;
        const bool nonVoiceQuint =
            (i >= 2 && !activeFrames_[i - 2].isVoice) && (i + 2 < total && !activeFrames_[i + 2].isVoice);
        return nonVoiceQuint ? (wRms * 0.08f) : (wRms * 0.25f);
    };

    const bool hasReusableInterim =
        hasCachedInterim_ && cachedInterimUttId_ == utteranceId_ && !cachedInterimText_.empty();
    std::vector<size_t> voicedAfterIdx;
    if (hasReusableInterim) {
        voicedAfterIdx.assign(total + 1u, 0u);
        for (size_t k = total; k > 0; --k) {
            voicedAfterIdx[k - 1u] = voicedAfterIdx[k] + (activeFrames_[k - 1u].isVoice ? 1u : 0u);
        }
    }

    size_t bestCut = total - 1u;
    if (triggeredByBreathPause) {
        // A clean acoustic breath pause (>= 180ms) literally just ended at `total - 2` right before
        // this new voiced frame. Cutting right here guarantees ZERO rewind of already-displayed words!
        bestCut = total - 1u;
    } else {
        // Hard-cap fallback: search the trailing ~3.0 s, clamped so we NEVER rewind already-displayed
        // speech behind `lastSnapTotalFrames_` (eliminates mid-phrase orphan jumps across utterances).
        const size_t searchSpan = std::min<size_t>(150u, total / 3u);
        size_t searchBegin = (total > searchSpan + 4u) ? (total - searchSpan) : 1u;
        const size_t searchEnd = total - 4u;
        const bool hasLiveSnap = (lastSnapUttId_ == utteranceId_ && lastSnapTotalFrames_ > 0);
        if (hasLiveSnap && totalFramesInUtt_ >= total) {
            const uint64_t uttBaseFrame = totalFramesInUtt_ - total;
            if (lastSnapTotalFrames_ > uttBaseFrame + 4u) {
                const size_t snapRel = static_cast<size_t>(lastSnapTotalFrames_ - uttBaseFrame);
                const size_t minNoRewind = (snapRel > 4u) ? (snapRel - 4u) : 1u;
                if (minNoRewind <= searchEnd) {
                    searchBegin = std::max(searchBegin, minNoRewind);
                } else {
                    searchBegin = searchEnd;
                }
            }
        }
        bestCut = searchEnd;
        float bestScore = 1e9f;
        for (size_t i = searchBegin; i <= searchEnd && i + 1 < total; ++i) {
            float score = scorePauseValleyAt(i);
            const size_t candCut = i + 1u;
            if (hasReusableInterim && candCut <= total) {
                const size_t vAfter = voicedAfterIdx[candCut];
                const uint64_t cumVoiced = (totalVoicedInUtt_ >= vAfter) ? (totalVoicedInUtt_ - vAfter) : 0;
                if (cumVoiced == cachedInterimVoiced_ &&
                    (cachedInterimTrailSil_ >= 3u || !activeFrames_[candCut - 1u].isVoice)) {
                    score *= 0.35f;
                }
            }
            if (score < bestScore) {
                bestScore = score;
                bestCut = candCut;
            }
        }
    }

    // Finalize `[0 .. bestCut]` as an authoritative complete turn (`isFinal = true`) before opening
    // a clean new `utteranceId_` for the audio after `bestCut`.
    if (bestCut >= cfg_.minActiveVoiceFrames) {
        size_t prefVoiced = 0;
        const float prefRms = computeMeanVoicedRms(bestCut, prefVoiced);
        const bool alreadyShownOrSnapped = hasReusableInterim || (lastSnapUttId_ == utteranceId_);
        if (prefVoiced >= cfg_.minActiveVoiceFrames && prefRms >= (alreadyShownOrSnapped ? 0.0015f : 0.0030f)) {
            size_t voicedAfterCut = 0;
            if (!voicedAfterIdx.empty() && bestCut <= total) {
                voicedAfterCut = voicedAfterIdx[bestCut];
            } else {
                for (size_t k = bestCut; k < total; ++k) {
                    if (activeFrames_[k].isVoice) ++voicedAfterCut;
                }
            }
            const uint64_t cumVoicedAtCut =
                (totalVoicedInUtt_ >= voicedAfterCut) ? (totalVoicedInUtt_ - voicedAfterCut) : prefVoiced;
            const size_t framesAfterCut = total - bestCut;
            const uint64_t cumTotalAtCut =
                (totalFramesInUtt_ >= framesAfterCut) ? (totalFramesInUtt_ - framesAfterCut) : bestCut;
            const bool canReuseCachedSlice =
                hasReusableInterim &&
                cumVoicedAtCut == cachedInterimVoiced_ &&
                (cachedInterimTrailSil_ >= 3u || !activeFrames_[bestCut - 1u].isVoice);

            LocalAsrDecodeTask finalSlice;
            finalSlice.utteranceId = utteranceId_;
            finalSlice.totalFramesAtSnap = cumTotalAtCut;
            finalSlice.windowFramesAtSnap = cumTotalAtCut;
            finalSlice.totalVoicedAtSnap = cumVoicedAtCut;
            finalSlice.isFinal = true;
            if (canReuseCachedSlice) {
                finalSlice.reuseCachedTranscript = true;
                finalSlice.cachedFinalTranscript = cachedInterimText_;
                finalSlice.cachedFinalLangHeader = cachedInterimLangHeader_;
            } else {
                buildNormalizedPcm(bestCut, finalSlice.pcm16Mono);
            }
            pushPendingFinal(std::move(finalSlice));
        }
    }

    const size_t keepGuard = std::min<size_t>(cfg_.keepAfterSlideFrames, 4u);
    const size_t eraseCount = (bestCut > keepGuard) ? (bestCut - keepGuard) : bestCut;
    activeFrames_.erase(activeFrames_.begin(), activeFrames_.begin() + static_cast<std::ptrdiff_t>(eraseCount));
    activeVoicedCount_ = 0;
    for (const auto& f : activeFrames_) {
        if (f.isVoice) ++activeVoicedCount_;
    }

    // Advance explicitly to a brand-new `utteranceId_` so Qwen3-ASR & CaptionReconciler start fresh.
    ++utteranceId_;
    totalFramesInUtt_ = activeFrames_.size();
    totalVoicedInUtt_ = activeVoicedCount_;
    lastSnapUttId_ = 0;
    lastSnapTotalFrames_ = 0;
    lastSnapVoicedFrames_ = 0;
    lastSnapTrailSilence_ = 0;
    maxSilenceSinceSnap_ = consecutiveSilence_;
    hasCachedInterim_ = false;
    cachedInterimText_.clear();
    cachedInterimLangHeader_.clear();
}

void LocalSpeechAudioWindow::processSingleFrame(const int16_t* frame) {
    float rms = 0.0f;
    const bool voice = detector_.classifyFrame(frame, cfg_.frameSamples, inUtterance_, rms);

    if (!inUtterance_) {
        const size_t maxPreRoll = cfg_.preRollFrames + cfg_.onsetSpeechFrames;
        if (preRoll_.size() >= maxPreRoll && maxPreRoll > 0) {
            Frame recycled = std::move(preRoll_.front());
            preRoll_.pop_front();
            while (preRoll_.size() >= maxPreRoll) preRoll_.pop_front();
            recycled.samples.assign(frame, frame + cfg_.frameSamples);
            recycled.rms = rms;
            recycled.isVoice = voice;
            preRoll_.push_back(std::move(recycled));
        } else if (maxPreRoll > 0) {
            Frame meta;
            meta.samples.assign(frame, frame + cfg_.frameSamples);
            meta.rms = rms;
            meta.isVoice = voice;
            preRoll_.push_back(std::move(meta));
        }
        if (voice) {
            ++consecutiveVoice_;
            if (consecutiveVoice_ >= cfg_.onsetSpeechFrames) {
                inUtterance_ = true;
                ++utteranceId_;
                totalFramesInUtt_ = 0;
                totalVoicedInUtt_ = 0;
                activeVoicedCount_ = 0;
                consecutiveSilence_ = 0;
                maxSilenceSinceSnap_ = 0;
                activeFrames_.clear();
                for (auto& pr : preRoll_) {
                    ++totalFramesInUtt_;
                    if (pr.isVoice) {
                        ++activeVoicedCount_;
                        ++totalVoicedInUtt_;
                    }
                    activeFrames_.push_back(std::move(pr));
                }
                preRoll_.clear();
                hasCachedInterim_ = false;
                cachedInterimText_.clear();
                cachedInterimLangHeader_.clear();
            }
        } else {
            consecutiveVoice_ = 0;
        }
        return;
    }

    Frame meta;
    meta.samples.assign(frame, frame + cfg_.frameSamples);
    meta.rms = rms;
    meta.isVoice = voice;
    ++totalFramesInUtt_;
    size_t pauseJustEndedFrames = 0;
    if (voice) {
        pauseJustEndedFrames = consecutiveSilence_;
        ++activeVoicedCount_;
        ++totalVoicedInUtt_;
        consecutiveSilence_ = 0;
    } else {
        ++consecutiveSilence_;
        if (consecutiveSilence_ > maxSilenceSinceSnap_) {
            maxSilenceSinceSnap_ = consecutiveSilence_;
        }
    }
    activeFrames_.push_back(std::move(meta));

    if (consecutiveSilence_ >= cfg_.endPauseSilenceFrames) {
        finalizeActiveUtterance();
        return;
    }

    // Never slice mid-utterance unless a non-stop monologue reaches the ~20-26s ceiling!
    if (voice && activeFrames_.size() >= effectiveSoftSlideFrames_ &&
        pauseJustEndedFrames >= cfg_.slideMicroPauseFrames) {
        cutActiveWindowAtValley(/*triggeredByBreathPause=*/true);
    } else if (voice && activeFrames_.size() >= effectiveHardSlideFrames_) {
        cutActiveWindowAtValley(/*triggeredByBreathPause=*/false);
    }
}

void LocalSpeechAudioWindow::feedPcm16(const int16_t* samples, size_t count) {
    if (!samples || count == 0) return;
    size_t idx = 0;

    if (!partialFrame_.empty()) {
        const size_t need = cfg_.frameSamples - partialFrame_.size();
        const size_t take = std::min(need, count);
        partialFrame_.insert(partialFrame_.end(), samples, samples + take);
        idx += take;
        if (partialFrame_.size() == cfg_.frameSamples) {
            processSingleFrame(partialFrame_.data());
            partialFrame_.clear();
        }
    }

    while (idx + cfg_.frameSamples <= count) {
        processSingleFrame(samples + idx);
        idx += cfg_.frameSamples;
    }

    if (idx < count) {
        partialFrame_.insert(partialFrame_.end(), samples + idx, samples + count);
    }
}

void LocalSpeechAudioWindow::flush() {
    if (inUtterance_) {
        finalizeActiveUtterance();
    }
    partialFrame_.clear();
    preRoll_.clear();
    consecutiveVoice_ = 0;
    consecutiveSilence_ = 0;
    maxSilenceSinceSnap_ = 0;
}

bool LocalSpeechAudioWindow::hasPendingWork() const {
    if (!pendingFinals_.empty()) return true;
    if (!inUtterance_ || activeVoicedCount_ < cfg_.minActiveVoiceFrames) return false;
    if (lastSnapUttId_ != utteranceId_) {
        return activeFrames_.size() >= cfg_.leadInMinFrames || consecutiveSilence_ >= 8;
    }
    const bool hasNewVoice = (totalVoicedInUtt_ > lastSnapVoicedFrames_);
    const bool needTailSettle =
        (consecutiveSilence_ >= cfg_.minTrailSilenceForReuse && lastSnapTrailSilence_ < cfg_.minTrailSilenceForReuse);
    if (!hasNewVoice && !needTailSettle) return false;
    // Gently scale step cadence on long rolling monologues (8s+ / 14s+) to cut redundant full-window
    // re-decodes by ~35% while staying sub-second responsive, and never double-fire on brief micro-pauses.
    size_t activeStep = effectiveStepFrames_;
    if (activeFrames_.size() >= 700u) activeStep += 16u;
    else if (activeFrames_.size() >= 400u) activeStep += 8u;
    if (totalFramesInUtt_ >= lastSnapTotalFrames_ + activeStep) return true;
    return needTailSettle && (totalFramesInUtt_ >= lastSnapTotalFrames_ + cfg_.minTrailSilenceForReuse);
}

bool LocalSpeechAudioWindow::tryPopNextTask(LocalAsrDecodeTask& outTask) {
    outTask = LocalAsrDecodeTask{};
    if (!pendingFinals_.empty()) {
        outTask = std::move(pendingFinals_.front());
        pendingFinals_.pop_front();
        return true;
    }
    if (!hasPendingWork()) return false;

    size_t voiced = 0;
    const float meanRms = computeMeanVoicedRms(activeFrames_.size(), voiced);
    if (voiced < cfg_.minActiveVoiceFrames || meanRms < 0.0030f) {
        // Advance snapshot watermark so `hasPendingWork()` immediately returns false (prevents 100% CPU spin!).
        lastSnapUttId_ = utteranceId_;
        lastSnapTotalFrames_ = totalFramesInUtt_;
        lastSnapVoicedFrames_ = totalVoicedInUtt_;
        lastSnapTrailSilence_ = consecutiveSilence_;
        maxSilenceSinceSnap_ = consecutiveSilence_;
        return false;
    }

    const size_t trimmedEnd = trimExcessTrailingSilence(activeFrames_.size());
    buildNormalizedPcm(trimmedEnd, outTask.pcm16Mono);
    outTask.utteranceId = utteranceId_;
    outTask.totalFramesAtSnap = totalFramesInUtt_;
    outTask.windowFramesAtSnap = trimmedEnd;
    outTask.totalVoicedAtSnap = totalVoicedInUtt_;
    outTask.trailingSilenceFrames = consecutiveSilence_;
    outTask.maxSilenceFramesSinceSnap = std::max(maxSilenceSinceSnap_, consecutiveSilence_);
    outTask.isFinal = false;

    lastSnapUttId_ = utteranceId_;
    lastSnapTotalFrames_ = totalFramesInUtt_;
    lastSnapVoicedFrames_ = totalVoicedInUtt_;
    lastSnapTrailSilence_ = consecutiveSilence_;
    maxSilenceSinceSnap_ = consecutiveSilence_;
    return true;
}

bool LocalSpeechAudioWindow::recordInterimResult(uint64_t utteranceId,
                                                 uint64_t voicedFramesAtSnap,
                                                 size_t trailingSilenceAtSnap,
                                                 const std::string& transcript,
                                                 uint64_t totalFramesAtSnap,
                                                 const std::string& langHeader) {
    if (transcript.empty()) return false;
    if (inUtterance_ && utteranceId_ == utteranceId) {
        const bool outOfOrderOlder = (hasCachedInterim_ && cachedInterimUttId_ == utteranceId &&
                                      voicedFramesAtSnap < cachedInterimVoiced_);
        if (!outOfOrderOlder) {
            hasCachedInterim_ = true;
            cachedInterimUttId_ = utteranceId;
            cachedInterimVoiced_ = voicedFramesAtSnap;
            cachedInterimTrailSil_ = trailingSilenceAtSnap;
            cachedInterimText_ = transcript;
            if (!langHeader.empty()) cachedInterimLangHeader_ = langHeader;
        }
        return !outOfOrderOlder;
    }
    for (auto& pf : pendingFinals_) {
        if (pf.utteranceId != utteranceId) continue;
        if (voicedFramesAtSnap > pf.totalVoicedAtSnap ||
            (pf.windowFramesAtSnap > 0 && totalFramesAtSnap > pf.windowFramesAtSnap)) {
            return false;
        }
        const bool canUpgradeNaturalFinal =
            (pf.windowFramesAtSnap == 0 && pf.totalVoicedAtSnap == voicedFramesAtSnap &&
             trailingSilenceAtSnap >= cfg_.minTrailSilenceForReuse);
        const bool canUpgradeHardCapFinal =
            (pf.windowFramesAtSnap > 0 && !pf.reuseCachedTranscript &&
             pf.totalVoicedAtSnap == voicedFramesAtSnap &&
             (trailingSilenceAtSnap >= 3u || (totalFramesAtSnap > 0 && totalFramesAtSnap == pf.totalFramesAtSnap)));
        if (canUpgradeNaturalFinal || canUpgradeHardCapFinal) {
            pf.reuseCachedTranscript = true;
            pf.cachedFinalTranscript = transcript;
            if (!langHeader.empty()) pf.cachedFinalLangHeader = langHeader;
            pf.pcm16Mono.clear();
        }
        return true;
    }
    return false;
}

} // namespace hoverdict
