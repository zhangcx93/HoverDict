#include "caption/caption_stage2_adapter.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "common/utf8.h"

#include <utility>

namespace hoverdict {

namespace {

bool isVerbatimNormMatchPostParse(const std::string& src, const std::string& tr) {
    if (src.empty() || tr.empty()) return false;
    const std::string ns = normalizeCaptionCompareKey(src);
    return ns.size() >= 2u && ns == normalizeCaptionCompareKey(tr);
}

bool isVerbatimForeignEchoLine(const std::string& src, const std::string& tr, const std::string& destLang) {
    if (src.empty() || tr.empty()) return false;
    if (isVerbatimNormMatchPostParse(src, tr) && captionTextCanBeUnmarkedSameLanguage(src, destLang)) {
        return false;
    }
    return isUntranslatedCaptionEcho(src, tr, destLang);
}

} // namespace

std::string joinCaptionPrevAndCurSource(const std::string& prev, const std::string& cur) {
    std::string a = trimAscii(prev);
    const std::string b = trimAscii(cur);
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == '.' && (a.size() < 2 || a[a.size() - 2] != '.')) {
        a.pop_back();
        a = trimAscii(a);
    } else if (a.size() >= 3 && a.compare(a.size() - 3, 3, "\xE3\x80\x82") == 0) {
        a.erase(a.size() - 3);
        a = trimAscii(a);
    }
    return sanitizeCaptionTranscript(isUnspacedCjkUtf8(b) ? (a + b) : (a + " " + b), /*streamingPartial=*/false);
}

bool applyCaptionMergePrevAutoPrepend(bool mergePrev,
                                      std::vector<CaptionCommittedLine>& ioLines,
                                      const std::string& fallbackOrig,
                                      const std::string& fallbackPrevOrig,
                                      const std::string& liveReplaceText,
                                      std::string* ioLiveOpStr,
                                      std::string* ioLiveText) {
    if (!mergePrev || fallbackPrevOrig.empty()) return false;
    if (!ioLines.empty()) {
        if (!doesLineCoverPrevPrefix(fallbackPrevOrig, ioLines[0].orig) &&
            !fallbackOrig.empty() && areCommittedLinesGroundedInSource(fallbackOrig, { ioLines[0] })) {
            ioLines[0].orig = joinCaptionPrevAndCurSource(fallbackPrevOrig, ioLines[0].orig);
        }
        return false;
    }
    if (!liveReplaceText.empty() && !fallbackOrig.empty()) {
        ioLines.push_back(CaptionCommittedLine{
            joinCaptionPrevAndCurSource(fallbackPrevOrig, fallbackOrig),
            liveReplaceText
        });
        if (ioLiveOpStr) *ioLiveOpStr = "keep";
        if (ioLiveText) ioLiveText->clear();
        return true;
    }
    return false;
}

CaptionStage2Decision resolveCaptionStage2Decision(const CaptionStage2WireParsed& parsed,
                                                   const CaptionStage2RequestInput& in,
                                                   bool sentDraftInReq,
                                                   bool allowSameSentinel,
                                                   bool isFinalJob,
                                                   bool canRetryDraftSame,
                                                   bool canRetryForeignEcho,
                                                   bool allowVerbatimEchoRetry) {
    CaptionStage2Decision dec;

    auto foldStructuredVerbatimEcho = [&](const std::string& src, std::string& ioTrans) -> bool {
        if (ioTrans.empty()) return false;
        if (isVerbatimNormMatchPostParse(src, ioTrans) && captionTextCanBeUnmarkedSameLanguage(src, in.destLang)) {
            ioTrans.clear();
            dec.isSameLang = true;
            return true;
        }
        if (isUntranslatedCaptionEcho(src, ioTrans, in.destLang)) {
            ioTrans.clear();
            dec.suppressedEcho = true;
            return true;
        }
        return false;
    };

    // 1. Whole-turn explicit same-language sentinel (`[SAME]`, `same_lang: true`, `S`)
    if (parsed.explicitSameLanguage && parsed.lines.empty()) {
        if (!captionTextCanPlausiblyBeTargetLang(in.originalText, in.destLang)) {
            if (canRetryForeignEcho) {
                dec.action = CaptionStage2Decision::Action::RetryStrictTargetLanguage;
            } else {
                dec.suppressedEcho = true;
            }
            return dec;
        }
        if (!parsed.parsedStructured && !allowSameSentinel) {
            if (canRetryDraftSame) {
                dec.action = CaptionStage2Decision::Action::RetryWithoutDraft;
            }
            return dec;
        }
        if (!parsed.parsedStructured && canRetryDraftSame && !in.existingTranslationDraft.empty()) {
            dec.action = CaptionStage2Decision::Action::RetryWithoutDraft;
            return dec;
        }
        dec.isSameLang = true;
        return dec;
    }

    // 2. Non-structured plain-text path (or unparsed fallback on structured adapter)
    if (!parsed.parsedStructured) {
        dec.finalTrans = trimAscii(parsed.plainFallbackText);
        if (!allowVerbatimEchoRetry) {
            foldStructuredVerbatimEcho(in.originalText, dec.finalTrans);
            return dec;
        }
        if (!dec.finalTrans.empty()) {
            if (isVerbatimNormMatchPostParse(in.originalText, dec.finalTrans) &&
                captionTextCanBeUnmarkedSameLanguage(in.originalText, in.destLang)) {
                dec.finalTrans.clear();
                dec.isSameLang = true;
                return dec;
            }
            if (isUntranslatedCaptionEcho(in.originalText, dec.finalTrans, in.destLang)) {
                if (canRetryForeignEcho) {
                    dec.action = CaptionStage2Decision::Action::RetryStrictTargetLanguage;
                } else {
                    dec.finalTrans.clear();
                    dec.suppressedEcho = true;
                }
                return dec;
            }
        }
        return dec;
    }

    // 3. Shared `<prev>` hygiene across ALL structured adapters (Gemini Helium, Cloud JSON, Local JSON):
    //    - Strip accidental `<prev>` repetition when `mergePrev == false`;
    //    - Promote implicit `<prev>+cur` single-line merges when model merged `<prev>` without setting flag;
    //    - Auto-prepend `<prev>` when `mergePrev == true` but `lines[0].orig` omitted `<prev>`;
    //    - Trim redundant duplicate trailing lines when `lines[0]` already covers `<prev> + <speech>`.
    const bool hasPrev = (in.prevMergeSegId != 0 && !in.prevMergeOriginal.empty());
    bool mergePrev = parsed.mergePrev && hasPrev;
    std::vector<CaptionCommittedLine> lines = parsed.lines;

    if (!mergePrev && hasPrev && !lines.empty()) {
        const std::string nPrev = normalizeCaptionCompareKey(in.prevMergeOriginal);
        if (!nPrev.empty() && lines.size() >= 2u && normalizeCaptionCompareKey(lines[0].orig) == nPrev) {
            lines.erase(lines.begin());
        } else if (lines.size() == 1u && !parsed.hasExplicitLiveTail &&
                   doesLineCoverPrevPrefix(in.prevMergeOriginal, lines[0].orig) &&
                   !doesLineCoverPrevPrefix(in.prevMergeOriginal, in.originalText)) {
            mergePrev = true;
        }
    }

    if (mergePrev) {
        applyCaptionMergePrevAutoPrepend(
            true, lines, in.originalText, in.prevMergeOriginal,
            (parsed.liveOp == CaptionLiveTailOp::Replace) ? parsed.liveText : std::string{});
        if (lines.size() >= 2u) {
            const std::string comb = joinCaptionPrevAndCurSource(in.prevMergeOriginal, in.originalText);
            const std::vector<CaptionCommittedLine> firstOnly{ lines[0] };
            const std::string tail0 = sliceUncommittedTurnTail(
                comb, advanceCommittedTurnCursor(comb, 0, firstOnly), buildCommittedTurnAnchor(firstOnly));
            if (!hasCaptionSpokenToken(tail0)) lines.resize(1u);
        }
    }

    // 4. Shared unmarked same-language vs. verbatim foreign-echo normalization per line:
    //    Legitimate unmarked same-language clears `ln.trans` (marking that row `sameLanguage = true`),
    //    whereas a verbatim FOREIGN echo NEVER clears `ln.trans` inside `committedSplit`
    //    (preventing foreign rows from being poisoned as `sameLanguage = true`).
    for (auto& ln : lines) {
        if (!ln.trans.empty() && isVerbatimNormMatchPostParse(ln.orig, ln.trans) &&
            captionTextCanBeUnmarkedSameLanguage(ln.orig, in.destLang)) {
            ln.trans.clear();
        }
    }

    // 5A. Explicit live-tail delta protocols (`HeliumTaggedDelta`, `CloudJsonDelta`)
    if (parsed.hasExplicitLiveTail) {
        if (!lines.empty()) {
            for (const auto& ln : lines) {
                if (isVerbatimForeignEchoLine(ln.orig, ln.trans, in.destLang)) {
                    dec.suppressedEcho = true;
                    return dec;
                }
            }
            dec.didMergePrev = mergePrev;
            dec.liveTailSameLang = (parsed.liveOp == CaptionLiveTailOp::AlreadyTargetLanguage);
            dec.finalTrans = (dec.liveTailSameLang || parsed.liveOp == CaptionLiveTailOp::Keep)
                ? std::string{} : trimAscii(parsed.liveText);
            if (isVerbatimForeignEchoLine(in.originalText, dec.finalTrans, in.destLang)) {
                dec.finalTrans.clear();
            }
            if (!dec.didMergePrev && lines.size() == 1u && lines[0].trans.empty() && dec.finalTrans.empty()) {
                dec.isSameLang = true;
                return dec;
            }
            dec.committedSplit = std::move(lines);
            dec.action = CaptionStage2Decision::Action::EmitCommittedSplit;
            return dec;
        }

        if (mergePrev && parsed.liveOp == CaptionLiveTailOp::Append && !in.prevTransForDelta.empty()) {
            dec.didMergePrev = true;
            dec.committedSplit.push_back(CaptionCommittedLine{
                joinCaptionPrevAndCurSource(in.prevMergeOriginal, in.originalText),
                sanitizeCaptionTranscript(in.prevTransForDelta + parsed.liveText, false, true)
            });
            dec.action = CaptionStage2Decision::Action::EmitCommittedSplit;
            return dec;
        }
        if (parsed.liveOp == CaptionLiveTailOp::AlreadyTargetLanguage) {
            if (!captionTextCanPlausiblyBeTargetLang(in.originalText, in.destLang)) {
                if (canRetryForeignEcho) {
                    dec.action = CaptionStage2Decision::Action::RetryStrictTargetLanguage;
                } else {
                    dec.suppressedEcho = true;
                }
                return dec;
            }
            dec.isSameLang = true;
            return dec;
        }
        if (parsed.liveOp == CaptionLiveTailOp::Keep) {
            if (isFinalJob && !in.prevTransForDelta.empty()) {
                dec.finalTrans = in.prevTransForDelta;
            } else if (!isFinalJob) {
                dec.action = CaptionStage2Decision::Action::HoldNoop;
            }
            return dec;
        }
        if (parsed.liveOp == CaptionLiveTailOp::Append) {
            dec.finalTrans = (!sentDraftInReq || in.prevTransForDelta.empty())
                ? trimAscii(parsed.liveText)
                : sanitizeCaptionTranscript(in.prevTransForDelta + parsed.liveText, false, true);
        } else {
            dec.finalTrans = trimAscii(parsed.liveText);
        }
        if (foldStructuredVerbatimEcho(in.originalText, dec.finalTrans)) return dec;
        return dec;
    }

    // 5B. Partition-lines protocol (`LocalStructuredLines`)
    if (lines.empty()) return dec;

    if (lines.size() == 1u && !mergePrev &&
        isVerbatimForeignEchoLine(lines[0].orig, lines[0].trans, in.destLang)) {
        dec.suppressedEcho = true;
        return dec;
    }

    const std::string cursorSource = mergePrev
        ? joinCaptionPrevAndCurSource(in.prevMergeOriginal, in.originalText)
        : in.originalText;
    const std::string remAfterAll = sliceUncommittedTurnTail(
        cursorSource, advanceCommittedTurnCursor(cursorSource, 0, lines), buildCommittedTurnAnchor(lines));
    const bool omittedTrailingSpeech = hasCaptionSpokenToken(remAfterAll);

    const bool commitAllLines = omittedTrailingSpeech || isFinalJob || (mergePrev && lines.size() == 1u);
    if (mergePrev || lines.size() >= 2u || omittedTrailingSpeech) {
        dec.didMergePrev = mergePrev;
        if (!commitAllLines && lines.size() >= 2u) {
            CaptionCommittedLine tailLine = std::move(lines.back());
            lines.pop_back();
            if (isVerbatimForeignEchoLine(tailLine.orig, tailLine.trans, in.destLang)) {
                dec.finalTrans.clear();
                dec.liveTailSameLang = false;
            } else {
                dec.finalTrans = trimAscii(tailLine.trans);
                dec.liveTailSameLang = dec.finalTrans.empty() &&
                                       captionTextCanPlausiblyBeTargetLang(tailLine.orig, in.destLang);
            }
        }
        for (const auto& ln : lines) {
            if (isVerbatimForeignEchoLine(ln.orig, ln.trans, in.destLang)) {
                dec.suppressedEcho = true;
                dec.committedSplit.clear();
                dec.finalTrans.clear();
                return dec;
            }
        }
        dec.committedSplit = std::move(lines);
        dec.action = CaptionStage2Decision::Action::EmitCommittedSplit;
        return dec;
    }

    dec.finalTrans = trimAscii(lines[0].trans);
    if (dec.finalTrans.empty() && captionTextCanPlausiblyBeTargetLang(lines[0].orig, in.destLang)) {
        dec.isSameLang = true;
        return dec;
    }
    if (foldStructuredVerbatimEcho(in.originalText, dec.finalTrans)) return dec;
    return dec;
}

} // namespace hoverdict
