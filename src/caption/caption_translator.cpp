#include "caption/caption_translator.h"
#include "ai/ai_internal.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_text_format.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>

namespace hoverdict {

namespace {

std::string buildFastCaptionTranslateSystemPrompt(const std::string& destLang, bool allowSameSentinel) {
    if (!allowSameSentinel) {
        return "Live subtitle translator to " + destLang + ".\n"
               "- Translate ONLY <text>; NEVER repeat <ctx>.\n"
               "- Even if <text> is a short or incomplete spoken fragment, ALWAYS translate it into " + destLang + "; NEVER copy or echo the source language.\n"
               "- If <draft> is given, preserve its opening wording when accurate and extend smoothly.\n"
               "- Plain text only: NEVER use LaTeX ($...$, \\pi) or Markdown (**...**); use Unicode symbols (\xCF\x80, \xC3\x97, \xC2\xB2).\n"
               "- Output ONLY the natural " + destLang + " translation of <text>.";
    }
    return "Live subtitle translator to " + destLang + ".\n"
           "- Translate ONLY <text>; NEVER repeat <ctx>.\n"
           "- If <draft> is given, preserve its opening wording when accurate and extend smoothly.\n"
           "- Output ONLY [SAME] if <text> ITSELF is already completely " + destLang +
           " (ignoring acronyms/brands) — NEVER output [SAME] just because <draft> already matches.\n"
           "- If mixed-language or foreign (even a short fragment), translate ALL foreign parts to " + destLang +
           " and keep " + destLang + " natural; NEVER copy the foreign language or translate to English.\n"
           "- Plain text only: NEVER use LaTeX ($...$, \\pi) or Markdown (**...**); use Unicode symbols (\xCF\x80, \xC3\x97, \xC2\xB2).\n"
           "- Output ONLY the translation or [SAME].";
}

std::string normalizeDedupKey(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            out.push_back(static_cast<char>(cp));
        } else if (cp >= 'A' && cp <= 'Z') {
            out.push_back(static_cast<char>(cp + 32));
        } else if (cp > 0x7Fu && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), out);
        }
    }
    return out;
}

bool isModelUnavailableError(const std::string& err) {
    const std::string lo = toLowerAscii(err);
    return lo.find("404") != std::string::npos ||
           lo.find("400") != std::string::npos ||
           lo.find("not found") != std::string::npos ||
           lo.find("not supported") != std::string::npos ||
           lo.find("does not exist") != std::string::npos ||
           lo.find("model_not_found") != std::string::npos ||
           lo.find("invalid model") != std::string::npos;
}

std::string stripThinkBlocksLite(std::string s) {
    while (true) {
        const size_t open = s.find("<think>");
        if (open == std::string::npos) break;
        const size_t close = s.find("</think>", open + 7);
        if (close == std::string::npos) { s.erase(open); break; }
        s.erase(open, close + 8 - open);
    }
    return trimAscii(s);
}

bool mightStillBeSameSentinelPrefix(const std::string& raw) {
    const std::string t = trimAscii(raw);
    if (t.empty()) return true;
    if (t[0] != '[') return false;
    const std::string lo = toLowerAscii(t);
    static constexpr const char* kFull = "[same]";
    return lo.size() <= 6 && std::string(kFull).compare(0, lo.size(), lo) == 0;
}

std::string cleanTranslatedCaptionOutput(std::string raw, bool streamingPartial = false) {
    raw = stripThinkBlocksLite(std::move(raw));
    if (isSameLanguageCaptionSentinel(raw)) return {};
    if (raw.rfind("<text>", 0) == 0) raw = trimAscii(raw.substr(6));
    if (raw.size() >= 7 && raw.compare(raw.size() - 7, 7, "</text>") == 0) {
        raw = trimAscii(raw.substr(0, raw.size() - 7));
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    raw = normalizeCaptionRichText(raw, streamingPartial);
    raw = sanitizeCaptionTranscript(std::move(raw));
    // Strip accidental "T:" or "Translation:" prefix if a smaller model echoes it
    const std::string low = toLowerAscii(raw);
    if (low.rfind("t:", 0) == 0) {
        raw = trimAscii(raw.substr(2));
    } else if (low.rfind("translation:", 0) == 0) {
        raw = trimAscii(raw.substr(12));
    }
    if (raw.size() >= 2 &&
        ((raw.front() == '"' && raw.back() == '"') ||
         (raw.front() == '\'' && raw.back() == '\''))) {
        raw = trimAscii(raw.substr(1, raw.size() - 2));
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    return raw;
}

struct LatinWordStats {
    int totalWords = 0;
    int nonAcronymWords = 0;
    int diacriticWords = 0;
};

LatinWordStats analyzeLatinWordsUtf8(const std::string& text) {
    LatinWordStats st;
    size_t i = 0;
    int len = 0;
    bool allUpper = true;
    bool hasDiacritic = false;
    auto flush = [&]() {
        if (len >= 2) {
            ++st.totalWords;
            if (hasDiacritic) ++st.diacriticWords;
            if (!allUpper || hasDiacritic || len >= 6) {
                ++st.nonAcronymWords;
            }
        }
        len = 0;
        allUpper = true;
        hasDiacritic = false;
    };
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if ((cp >= 'A' && cp <= 'Z')) {
            ++len;
        } else if (cp >= 'a' && cp <= 'z') {
            ++len;
            allUpper = false;
        } else if (cp >= 0x00C0u && cp <= 0x024Fu && isUnicodeLetterCp(cp)) {
            ++len;
            hasDiacritic = true;
            allUpper = false;
        } else {
            flush();
        }
    }
    flush();
    return st;
}

} // namespace

bool isSameLanguageCaptionSentinel(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    return lo == "[same]" || lo == "[same_lang]" || lo == "[no_translation]" || lo == "same";
}

bool captionTextAlreadyPureTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;

    const ScriptCounts sc = countScriptsUtf8(trimmed);
    const int totalLetters = sc.cjkAll() + sc.latin + sc.cyrillic + sc.arabic + sc.greek;
    if (totalLetters == 0) return true; // Numbers / punctuation only -> nothing to translate

    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const LatinWordStats lat = analyzeLatinWordsUtf8(trimmed);

    const bool isZhTarget = (low.find("chinese") != std::string::npos ||
                             low.find("zh") != std::string::npos ||
                             low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZhTarget) {
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0) return false;
        if (lat.diacriticWords > 0) return false; // Spanish/French/German words mixed into Chinese!
        if (lat.nonAcronymWords >= 2) return false; // Mixed foreign phrase (e.g. "Hola amigos, 今天...")
        if (lat.nonAcronymWords == 1 && sc.cjk < 3) return false;
        if (sc.latin >= 12 && sc.cjk < sc.latin) return false;
        return true;
    }
    if (low.find("japanese") != std::string::npos) {
        if (sc.kana == 0) return false;
        if (sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.cjkAll() >= sc.latin);
    }
    if (low.find("korean") != std::string::npos) {
        if (sc.hangul == 0) return false;
        if (sc.kana > 0 || sc.cjk > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.hangul >= sc.latin);
    }
    if (low.find("russian") != std::string::npos) {
        if (sc.cyrillic == 0) return false;
        if (sc.cjkAll() > 0 || sc.arabic > 0 || sc.greek > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.cyrillic >= sc.latin);
    }
    if (low.find("arabic") != std::string::npos) {
        if (sc.arabic == 0) return false;
        if (sc.cjkAll() > 0 || sc.cyrillic > 0 || sc.greek > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.arabic >= sc.latin);
    }
    // For Latin-script target languages (English, Spanish, French, German, etc.), let the translator
    // distinguish languages accurately and return `[SAME]` when no translation is needed.
    return false;
}

bool captionTextCanPlausiblyBeTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;
    const ScriptCounts sc = countScriptsUtf8(trimmed);
    const int totalLetters = sc.cjkAll() + sc.latin + sc.cyrillic + sc.arabic + sc.greek;
    if (totalLetters == 0) return true;

    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const bool isZhTarget = (low.find("chinese") != std::string::npos ||
                             low.find("zh") != std::string::npos ||
                             low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZhTarget) {
        // Pure English/Spanish/Japanese-kana/Korean/etc. with ZERO Hanzi can NEVER be Chinese!
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.cyrillic > 0 || sc.arabic > 0 || sc.greek > 0) return false;
        return sc.cjk * 2 >= sc.latin;
    }
    if (low.find("japanese") != std::string::npos) {
        return (sc.kana > 0 || sc.cjk > 0) && sc.hangul == 0 && sc.cyrillic == 0 && sc.arabic == 0;
    }
    if (low.find("korean") != std::string::npos) {
        return sc.hangul > 0 && sc.kana == 0 && sc.cyrillic == 0 && sc.arabic == 0;
    }
    if (low.find("russian") != std::string::npos) {
        return sc.cyrillic > 0 && sc.cjkAll() == 0 && sc.arabic == 0;
    }
    if (low.find("arabic") != std::string::npos) {
        return sc.arabic > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0;
    }
    // Latin-script targets (English/Spanish/French/German/etc.): only plausible if Latin letters exist
    return sc.latin > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && sc.arabic == 0;
}

bool isUntranslatedCaptionEcho(const std::string& originalText,
                               const std::string& candidateTrans,
                               const std::string& targetLang) {
    const std::string orig = trimAscii(originalText);
    const std::string trans = trimAscii(candidateTrans);
    if (orig.empty() || trans.empty()) return false;
    if (captionTextAlreadyPureTargetLang(orig, targetLang)) return false;

    const std::string nOrig = normalizeDedupKey(orig);
    const std::string nTrans = normalizeDedupKey(trans);
    if (nOrig.size() >= 2 && nOrig == nTrans) return true;

    const ScriptCounts oSc = countScriptsUtf8(orig);
    const ScriptCounts tSc = countScriptsUtf8(trans);
    const int tLetters = tSc.cjkAll() + tSc.latin + tSc.cyrillic + tSc.arabic + tSc.greek;
    if (tLetters == 0) return false; // Pure numbers / punctuation (e.g. "0.907") are valid in any language

    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const bool isZh = (low.find("chinese") != std::string::npos ||
                       low.find("zh") != std::string::npos ||
                       low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZh) {
        if (tSc.cjk == 0 &&
            (tSc.hangul > 0 || tSc.kana > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tSc.greek > 0 ||
             (tSc.latin >= 3 && oSc.latin >= 3))) {
            return true;
        }
        if (tSc.hangul > 0 && tSc.hangul >= tSc.cjk) return true;
        if (tSc.kana > 0 && tSc.kana >= tSc.cjk) return true;
        return false;
    }
    if (low.find("japanese") != std::string::npos) {
        return (tSc.kana == 0 && tSc.cjk == 0) &&
               (tSc.hangul > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("korean") != std::string::npos) {
        return tSc.hangul == 0 &&
               (tSc.cjk > 0 || tSc.kana > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("russian") != std::string::npos) {
        return tSc.cyrillic == 0 && (tSc.cjkAll() > 0 || tSc.arabic > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("arabic") != std::string::npos) {
        return tSc.arabic == 0 && (tSc.cjkAll() > 0 || tSc.cyrillic > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    // Latin-script targets (English, Spanish, French, German, etc.)
    return tSc.latin == 0 && (tSc.cjkAll() > 0 || tSc.cyrillic > 0 || tSc.arabic > 0);
}

CaptionTranslationPool::CaptionTranslationPool() {
    workers_.reserve(kPoolThreads);
    for (size_t i = 0; i < kPoolThreads; ++i) {
        workers_.emplace_back([this]() { workerMain(); });
    }
}

CaptionTranslationPool::~CaptionTranslationPool() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        exit_ = true;
        pending_.clear();
        for (auto& slot : inFlight_) {
            if (slot.cancel) slot.cancel->store(true, std::memory_order_release);
        }
    }
    cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
}

void CaptionTranslationPool::configure(const AppConfig& cfg, CaptionTranslateCallbacks cbs) {
    std::lock_guard<std::mutex> lk(mu_);
    cfgSnap_ = cfg;
    cbs_ = std::move(cbs);
}

void CaptionTranslationPool::resetSession(uint64_t newSessionGen) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeSessionGen_ = newSessionGen;
        pending_.clear();
        latestRevBySeg_.clear();
        latestFinalRevBySeg_.clear();
        completedBySeg_.clear();
        for (auto& slot : inFlight_) {
            if (slot.cancel) slot.cancel->store(true, std::memory_order_release);
        }
    }
    cv_.notify_all();
}

bool CaptionTranslationPool::hasActiveWork() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !pending_.empty() || !inFlight_.empty();
}

void CaptionTranslationPool::submit(CaptionTranslateJob job) {
    if (job.segId == 0 || trimAscii(job.originalText).empty()) return;
    if (job.target.endpoint.empty() || job.target.model.empty()) return;

    const std::string effTargetLang = job.target.targetLanguage.empty()
        ? "Simplified Chinese" : job.target.targetLanguage;
    const std::string normKey = normalizeDedupKey(job.originalText);

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || job.sessionGen != activeSessionGen_) return;

        // Never let a late speculative draft overwrite or supersede an already finalized segment!
        if (!job.isFinal && latestFinalRevBySeg_.find(job.segId) != latestFinalRevBySeg_.end()) {
            return;
        }

        // Zero-waste in-flight promotion: if FINAL arrives with the exact same normalized wording as an
        // already in-flight speculative translation (only trailing punctuation added!), promote the
        // running request to FINAL instead of cancelling it mid-flight and paying for a brand-new RTT!
        if (job.isFinal && !normKey.empty()) {
            for (auto& slot : inFlight_) {
                if (slot.segId == job.segId && slot.cancel && !slot.cancel->load(std::memory_order_acquire) &&
                    slot.origNormKey == normKey && slot.targetLang == effTargetLang) {
                    slot.isFinal = true;
                    if (slot.promotedFinal) slot.promotedFinal->store(true, std::memory_order_release);
                    latestRevBySeg_[job.segId] = slot.revision;
                    latestFinalRevBySeg_[job.segId] = slot.revision;
                    pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
                        return e.job.segId == job.segId;
                    }), pending_.end());
                    return;
                }
            }
        }

        const uint64_t rev = ++latestRevBySeg_[job.segId];
        if (job.isFinal) {
            latestFinalRevBySeg_[job.segId] = rev;
        }
        if (latestRevBySeg_.size() > 256) {
            uint64_t minKeep = (job.segId > 128) ? (job.segId - 128) : 0;
            for (auto it = latestRevBySeg_.begin(); it != latestRevBySeg_.end(); ) {
                if (it->first < minKeep) it = latestRevBySeg_.erase(it);
                else ++it;
            }
            for (auto it = latestFinalRevBySeg_.begin(); it != latestFinalRevBySeg_.end(); ) {
                if (it->first < minKeep) it = latestFinalRevBySeg_.erase(it);
                else ++it;
            }
            for (auto it = completedBySeg_.begin(); it != completedBySeg_.end(); ) {
                if (it->first < minKeep) it = completedBySeg_.erase(it);
                else ++it;
            }
        }

        // Only cancel an in-flight job for this segment when the NEW job is FINAL (or supersedes an older final).
        // Let an in-flight speculative job finish streaming live tokens instead of thrashing mid-TTFB!
        if (job.isFinal) {
            for (auto& slot : inFlight_) {
                if (slot.segId == job.segId && slot.revision < rev && slot.cancel) {
                    slot.cancel->store(true, std::memory_order_release);
                }
            }
        }

        // Coalesce if a pending job for this segment already exists
        for (auto& q : pending_) {
            if (q.job.segId == job.segId) {
                if (q.job.isFinal && !job.isFinal) return;
                q.job = std::move(job);
                q.revision = rev;
                cv_.notify_one();
                return;
            }
        }

        // Cap pending backlog so extreme outages never build up multi-sentence lag
        while (pending_.size() >= 10) {
            auto specIt = std::find_if(pending_.begin(), pending_.end(),
                                       [](const QueuedEntry& e) { return !e.job.isFinal; });
            if (specIt != pending_.end()) {
                pending_.erase(specIt);
            } else {
                pending_.pop_front();
            }
        }

        pending_.push_back(QueuedEntry{ std::move(job), rev });
    }
    cv_.notify_one();
}

bool CaptionTranslationPool::popNextJob(QueuedEntry& outEntry,
                                        std::shared_ptr<std::atomic<bool>>& outCancel,
                                        std::shared_ptr<std::atomic<bool>>& outPromotedFinal) {
    std::unique_lock<std::mutex> lk(mu_);
    while (true) {
        if (exit_) return false;

        // Pick best eligible job:
        // 1) Finalized sentences first (in ascending segId order so earlier sentences finish cleanly),
        // 2) Speculative interim jobs second (most recent segId),
        // respecting max concurrency = 1 for local GPU endpoints and up to kPoolThreads for cloud HTTP/2.
        int bestIdx = -1;
        for (size_t i = 0; i < pending_.size(); ++i) {
            const auto& cand = pending_[i];
            if (cand.job.sessionGen != activeSessionGen_) continue;
            const bool isLocal = ai_detail::isLocalEndpointUrl(cand.job.target.endpoint);
            if (isLocal && activeLocalCount_ >= 1) continue;

            // Avoid running two concurrent jobs for the exact same segment simultaneously
            bool segBusy = false;
            for (const auto& slot : inFlight_) {
                if (slot.segId == cand.job.segId) {
                    segBusy = true;
                    break;
                }
            }
            if (segBusy) continue;

            if (bestIdx < 0) {
                bestIdx = static_cast<int>(i);
            } else {
                const auto& cur = pending_[static_cast<size_t>(bestIdx)];
                if (cand.job.isFinal && !cur.job.isFinal) {
                    bestIdx = static_cast<int>(i);
                } else if (cand.job.isFinal == cur.job.isFinal) {
                    if (cand.job.isFinal ? (cand.job.segId < cur.job.segId)
                                         : (cand.job.segId > cur.job.segId)) {
                        bestIdx = static_cast<int>(i);
                    }
                }
            }
        }

        if (bestIdx >= 0) {
            outEntry = std::move(pending_[static_cast<size_t>(bestIdx)]);
            pending_.erase(pending_.begin() + bestIdx);
            outCancel = std::make_shared<std::atomic<bool>>(false);
            outPromotedFinal = std::make_shared<std::atomic<bool>>(outEntry.job.isFinal);
            const std::string effLang = outEntry.job.target.targetLanguage.empty()
                ? "Simplified Chinese" : outEntry.job.target.targetLanguage;
            inFlight_.push_back(InFlightSlot{
                outEntry.job.segId, outEntry.revision, outEntry.job.isFinal,
                normalizeDedupKey(outEntry.job.originalText), effLang,
                outCancel, outPromotedFinal
            });
            if (ai_detail::isLocalEndpointUrl(outEntry.job.target.endpoint)) {
                ++activeLocalCount_;
            }
            return true;
        }

        // Prune stale-session jobs if any remain
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
            return e.job.sessionGen != activeSessionGen_;
        }), pending_.end());

        cv_.wait(lk);
    }
}

void CaptionTranslationPool::workerMain() {
    while (true) {
        QueuedEntry entry;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::shared_ptr<std::atomic<bool>> promotedFinal;
        if (!popNextJob(entry, cancel, promotedFinal)) break;

        const bool isLocal = ai_detail::isLocalEndpointUrl(entry.job.target.endpoint);
        const std::string targetLang = entry.job.target.targetLanguage.empty()
            ? "Simplified Chinese" : entry.job.target.targetLanguage;
        const std::string normKey = normalizeDedupKey(entry.job.originalText);

        AppConfig cfg;
        CaptionTranslateCallbacks cbs;
        bool hasCompletedMatch = false;
        std::string cachedTrans;
        std::string activeModel = entry.job.target.model;
        const std::string fallbackKey = entry.job.target.endpoint + "|" + entry.job.target.model;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cfg = cfgSnap_;
            cbs = cbs_;
            auto cit = completedBySeg_.find(entry.job.segId);
            if (!normKey.empty() && cit != completedBySeg_.end() &&
                cit->second.origNormKey == normKey && cit->second.targetLang == targetLang) {
                hasCompletedMatch = true;
                cachedTrans = cit->second.translation;
            }
            auto fbit = activeModelFallback_.find(fallbackKey);
            if (fbit != activeModelFallback_.end() && !fbit->second.empty()) {
                activeModel = fbit->second;
            }
        }

        auto releaseSlot = [&]() {
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
                    if (it->cancel == cancel) {
                        inFlight_.erase(it);
                        break;
                    }
                }
                if (isLocal && activeLocalCount_ > 0) --activeLocalCount_;
            }
            cv_.notify_all();
        };

        auto isStillCurrent = [&]() -> bool {
            if (cancel->load(std::memory_order_acquire)) return false;
            std::lock_guard<std::mutex> lk(mu_);
            if (exit_ || entry.job.sessionGen != activeSessionGen_) return false;
            auto fit = latestFinalRevBySeg_.find(entry.job.segId);
            if (fit != latestFinalRevBySeg_.end() && fit->second > entry.revision) return false;
            if (entry.job.isFinal || promotedFinal->load(std::memory_order_acquire)) {
                auto it = latestRevBySeg_.find(entry.job.segId);
                return it != latestRevBySeg_.end() && it->second == entry.revision;
            }
            return true;
        };

        // Zero-cost deduplication: FINAL matches an already-completed speculative translation (punctuation only!)
        if (hasCompletedMatch) {
            const bool cur = isStillCurrent();
            const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
            releaseSlot();
            if (cur && cbs.onFinished) {
                logInfo("LiveCaption [Translate dedup] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final)" : " (live)") + " reused cached translation (0 tokens)");
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, cachedTrans, effFinal, {});
            }
            continue;
        }

        std::shared_ptr<void> localGuard;
        if (entry.job.target.isBuiltinLocal && cbs.prepareLocalLlm) {
            std::string wakeErr;
            if (!cbs.prepareLocalLlm(cfg, cancel.get(), localGuard, wakeErr)) {
                const bool cur = isStillCurrent();
                const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                releaseSlot();
                if (cur && cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, wakeErr);
                }
                continue;
            }
        }

        if (captionTextAlreadyPureTargetLang(entry.job.originalText, targetLang)) {
            const bool cur = isStillCurrent();
            const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
            releaseSlot();
            if (cur && cbs.onFinished) {
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, {}, effFinal, {});
            }
            continue;
        }
        const std::string destLang = targetLang;
        const bool allowSameSentinel = captionTextCanPlausiblyBeTargetLang(entry.job.originalText, destLang);

        ai_detail::ChatCallRequest req;
        req.endpoint = entry.job.target.endpoint;
        req.model = activeModel;
        req.apiKey = entry.job.target.apiKey;
        req.maxTokens = 140;
        req.timeoutMs = isLocal ? 9000 : 5500;
        req.cancelFlag = cancel.get();
        req.schema = ai_detail::AiJsonSchemaKind::None;
        req.allowLocalTransientRetry = isLocal;

        auto configureRequestBody = [&](bool includeDraft, bool permitSame) {
            req.systemPrompt.clear();
            req.userText.clear();
            if (entry.job.target.isDedicatedMt) {
                req.userText = permitSame
                    ? ("Translate the following spoken subtitle into natural " + destLang +
                       " (if already completely in " + destLang + ", output [SAME]; keep any " + destLang +
                       " words as-is):\n" + entry.job.originalText)
                    : ("Translate the following spoken subtitle into natural " + destLang + ":\n" + entry.job.originalText);
            } else {
                req.systemPrompt = buildFastCaptionTranslateSystemPrompt(destLang, permitSame);
                if (!entry.job.priorContextSentence.empty()) {
                    req.userText += "<ctx>" + entry.job.priorContextSentence + "</ctx>\n";
                }
                if (includeDraft && !entry.job.existingTranslationDraft.empty()) {
                    req.userText += "<draft>" + entry.job.existingTranslationDraft + "</draft>\n";
                }
                req.userText += "<text>" + entry.job.originalText + "</text>";
            }
        };
        configureRequestBody(/*includeDraft=*/true, /*permitSame=*/allowSameSentinel);

        const uint64_t t0 = platform::monotonicMs();
        std::string acc;
        uint64_t lastEmitMs = 0;

        auto runAttempt = [&]() -> ai_detail::ChatCallResponse {
            acc.clear();
            lastEmitMs = 0;
            return ai_detail::executeChatCompletionStream(req, [&](const std::string& delta) {
                acc += delta;
                if (!isStillCurrent()) {
                    cancel->store(true, std::memory_order_release);
                    return;
                }
                if (mightStillBeSameSentinelPrefix(acc)) return;
                const uint64_t now = platform::monotonicMs();
                if (lastEmitMs == 0 || now - lastEmitMs >= 16ULL) {
                    const std::string clean = cleanTranslatedCaptionOutput(acc, /*streamingPartial=*/true);
                    if (!clean.empty() && cbs.onPartial &&
                        !isUntranslatedCaptionEcho(entry.job.originalText, clean, destLang)) {
                        lastEmitMs = now;
                        const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                        cbs.onPartial(entry.job.sessionGen, entry.job.segId, clean, effFinal);
                    }
                }
            });
        };

        ai_detail::ChatCallResponse resp = runAttempt();
        if (!resp.ok && !cancel->load(std::memory_order_acquire) &&
            !entry.job.target.fallbackModel.empty() && activeModel != entry.job.target.fallbackModel &&
            isModelUnavailableError(resp.error)) {
            logWarn("LiveCaption [Translate] model '" + activeModel + "' unavailable (" + resp.error +
                    ") — falling back to '" + entry.job.target.fallbackModel + "'");
            activeModel = entry.job.target.fallbackModel;
            {
                std::lock_guard<std::mutex> lk(mu_);
                activeModelFallback_[fallbackKey] = activeModel;
            }
            req.model = activeModel;
            resp = runAttempt();
        }

        std::string rawResult = stripThinkBlocksLite(acc.empty() ? resp.assistantText : acc);
        bool isSameLang = resp.ok && isSameLanguageCaptionSentinel(rawResult);
        // Defense against false `[SAME]` (e.g., LLM mistaking `<draft>` match for `[SAME]` on foreign speech!):
        // Never wipe a line's translation when `[SAME]` is implausible or contradicts an existing foreign draft.
        if (isSameLang && !cancel->load(std::memory_order_acquire) &&
            (!allowSameSentinel || !entry.job.existingTranslationDraft.empty())) {
            logWarn("LiveCaption [Translate] rejected spurious [SAME] on seg=" +
                    std::to_string(entry.job.segId) + " — retrying cleanly without <draft>");
            configureRequestBody(/*includeDraft=*/false, /*permitSame=*/false);
            resp = runAttempt();
            rawResult = stripThinkBlocksLite(acc.empty() ? resp.assistantText : acc);
            isSameLang = false;
        }

        const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
        std::string finalTrans = isSameLang ? std::string{} : cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);

        // Defense against untranslated source-language echoes (e.g. flash-lite repeating Korean Hangul
        // on short colloquial fragments instead of translating to Chinese): retry once cleanly without
        // <draft>, upgrading to fallbackModel if available, and NEVER pollute UI with echoed foreign text!
        if (resp.ok && !isSameLang && !finalTrans.empty() && !cancel->load(std::memory_order_acquire) &&
            isUntranslatedCaptionEcho(entry.job.originalText, finalTrans, destLang)) {
            logWarn("LiveCaption [Translate] rejected untranslated source echo on seg=" +
                    std::to_string(entry.job.segId) + " — retrying strictly in " + destLang);
            configureRequestBody(/*includeDraft=*/false, /*permitSame=*/false);
            req.systemPrompt += "\nCRITICAL: Do NOT echo or copy the foreign source words! Output ONLY a " +
                                destLang + " translation.";
            const std::string prevModel = req.model;
            if (!entry.job.target.fallbackModel.empty() && entry.job.target.fallbackModel != req.model) {
                req.model = entry.job.target.fallbackModel;
            }
            resp = runAttempt();
            req.model = prevModel;
            rawResult = stripThinkBlocksLite(acc.empty() ? resp.assistantText : acc);
            finalTrans = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
            if (!finalTrans.empty() && isUntranslatedCaptionEcho(entry.job.originalText, finalTrans, destLang)) {
                logWarn("LiveCaption [Translate] retry still echoed source language on seg=" +
                        std::to_string(entry.job.segId) + " — suppressing untranslated echo");
                finalTrans.clear();
                resp.ok = false;
                resp.error.clear();
            }
        }

        const bool stillCurrent = isStillCurrent();
        if (resp.ok && (isSameLang || !finalTrans.empty()) && !normKey.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            if (entry.job.sessionGen == activeSessionGen_) {
                completedBySeg_[entry.job.segId] = CompletedSegCache{ normKey, targetLang, finalTrans };
            }
        }
        releaseSlot();

        if (!stillCurrent) continue;

        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        if (resp.ok && (isSameLang || !finalTrans.empty())) {
            logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                    (effFinal ? " (final)" : " (live)") +
                    (isSameLang ? " [same-lang]" : "") +
                    " latency=" + std::to_string(elapsedMs) + "ms" +
                    (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
            if (cbs.onFinished) {
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, finalTrans, effFinal, {});
            }
        } else {
            if (!resp.error.empty() && resp.error != "Cancelled") {
                logWarn("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        " failed in " + std::to_string(elapsedMs) + "ms: " + resp.error);
            }
            if (cbs.onFinished) {
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, resp.error);
            }
        }
    }
}

} // namespace hoverdict
