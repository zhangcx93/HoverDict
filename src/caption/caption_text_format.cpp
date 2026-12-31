#include "caption/caption_text_format.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_translator.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>
#include <vector>

namespace hoverdict {

namespace {

bool isAsciiAlnumCh(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool isInlineIdentByte(unsigned char u) {
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
           (u >= '0' && u <= '9') || u == '_' || u >= 0x80u;
}

bool hasMarkdownSyntax(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '`' || c == '[' || c == '*') return true;
        if ((c == '_' || c == '~') && i + 1 < s.size() && s[i + 1] == c) return true;
        if (c == '-' && i + 1 < s.size() && s[i + 1] == ' ' &&
            (i == 0 || s[i - 1] == '\n' || s[i - 1] == ' ' || s[i - 1] == '\t')) {
            return true;
        }
    }
    return false;
}

std::string stripSafeInlineMarkdown(const std::string& in, bool streamingPartial) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    bool atLineLead = true;
    while (i < in.size()) {
        if (atLineLead) {
            size_t ws = i;
            while (ws < in.size() && (in[ws] == ' ' || in[ws] == '\t')) ++ws;
            if (ws + 2 <= in.size() && in[ws] == '-' && in[ws + 1] == ' ') {
                i = ws + 2;
                while (i < in.size() && (in[i] == ' ' || in[i] == '\t')) ++i;
                atLineLead = false;
                continue;
            }
            atLineLead = false;
        }
        if (in[i] == '\n') {
            out.push_back(in[i++]);
            atLineLead = true;
            continue;
        }

        // Inline code: `code`
        if (in[i] == '`') {
            const size_t close = in.find('`', i + 1);
            if (close != std::string::npos) {
                out.append(in, i + 1, close - (i + 1));
                i = close + 1;
                continue;
            }
            if (streamingPartial) {
                out.append(in, i + 1, in.size() - (i + 1));
                break;
            }
        }

        // Markdown link: [label](https://...)
        if (in[i] == '[') {
            const size_t rb = in.find(']', i + 1);
            if (rb != std::string::npos && rb + 1 < in.size() && in[rb + 1] == '(') {
                const size_t rp = in.find(')', rb + 2);
                if (rp != std::string::npos) {
                    const std::string url = in.substr(rb + 2, rp - (rb + 2));
                    if (url.find("://") != std::string::npos || url.rfind("www.", 0) == 0 ||
                        url.rfind("mailto:", 0) == 0) {
                        out.append(in, i + 1, rb - (i + 1));
                        i = rp + 1;
                        continue;
                    }
                }
            }
        }

        // Doubled emphasis markers: **bold**, __bold__, ~~strike~~
        if ((in[i] == '*' || in[i] == '_' || in[i] == '~') &&
            i + 1 < in.size() && in[i + 1] == in[i]) {
            const char d = in[i];
            if (d == '_' && i > 0 && isAsciiAlnumCh(in[i - 1])) {
                out.push_back(in[i++]);
                continue;
            }
            size_t close = i + 2;
            while (close + 1 < in.size()) {
                if (in[close] == d && in[close + 1] == d) break;
                ++close;
            }
            if (close + 1 < in.size() && in[close] == d && in[close + 1] == d) {
                if (d != '_' || close + 2 >= in.size() || !isAsciiAlnumCh(in[close + 2])) {
                    out.append(in, i + 2, close - (i + 2));
                    i = close + 2;
                    continue;
                }
            } else if (streamingPartial) {
                out.append(in, i + 2, in.size() - (i + 2));
                break;
            }
        }

        // CommonMark-safe single *italic* (closed pairs only; preserves `*ptr1 + deref*ptr2`, `2 * 3`, `C* algebra`)
        if (in[i] == '*' && i + 1 < in.size() && in[i + 1] != '*' &&
            in[i + 1] != ' ' && in[i + 1] != '\t' && in[i + 1] != '\r' && in[i + 1] != '\n' &&
            (i == 0 || !isInlineIdentByte(static_cast<unsigned char>(in[i - 1])))) {
            size_t close = i + 2;
            size_t foundClose = std::string::npos;
            while (close < in.size() && in[close] != '\n' && in[close] != '\r') {
                if (in[close] == '*' && close + 1 < in.size() && in[close + 1] == '*') {
                    close += 2;
                    continue;
                }
                if (in[close] == '*' &&
                    in[close - 1] != ' ' && in[close - 1] != '\t' && in[close - 1] != '*' &&
                    (close + 1 >= in.size() || !isInlineIdentByte(static_cast<unsigned char>(in[close + 1])))) {
                    foundClose = close;
                    break;
                }
                ++close;
            }
            if (foundClose != std::string::npos) {
                out.append(in, i + 1, foundClose - (i + 1));
                i = foundClose + 1;
                continue;
            }
        }

        out.push_back(in[i++]);
    }

    if (streamingPartial && !out.empty() && (out.back() == '*' || out.back() == '~')) {
        if (out.size() == 1 || out[out.size() - 2] == ' ') {
            out.pop_back();
        }
    }
    return out;
}

} // namespace

std::string stripWireProtocolArtifacts(const std::string& s) {
    size_t lead = 0;
    while (lead < s.size() && (s[lead] == ' ' || s[lead] == '\t')) ++lead;
    if (lead + 3u < s.size() && (s[lead] == '*' || s[lead] == '-' || s[lead] == '+') &&
        (s[lead + 1u] == ' ' || s[lead + 1u] == '\t')) {
        size_t b = lead + 1u;
        while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
        if (b + 1u < s.size() && s[b] == '*' && s[b + 1u] == '*') return {};
    }
    if (s.find("{}") == std::string::npos && s.find(':') == std::string::npos) return s;
    auto isIdentAscii = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_';
    };
    auto matchOneSpk = [&](size_t pos, size_t& outEnd) -> bool {
        if (pos + 4u >= s.size()) return false;
        if ((s[pos] != 's' && s[pos] != 'S') ||
            (s[pos + 1u] != 'p' && s[pos + 1u] != 'P') ||
            (s[pos + 2u] != 'k' && s[pos + 2u] != 'K') ||
            s[pos + 3u] != ':' || s[pos + 4u] < '0' || s[pos + 4u] > '9') {
            return false;
        }
        size_t j = pos + 4u;
        while (j < s.size() && j - (pos + 4u) < 3u && s[j] >= '0' && s[j] <= '9') ++j;
        if (j < s.size() && s[j] >= '0' && s[j] <= '9') return false;
        outEnd = j;
        return true;
    };
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '{' && i + 1u < s.size() && s[i + 1u] == '}') {
            i += 2u;
            while (i < s.size() && s[i] == ' ') ++i;
            if (!out.empty() && out.back() != ' ' && i < s.size()) out.push_back(' ');
            continue;
        }
        if (i == 0 || !isIdentAscii(s[i - 1u])) {
            size_t endK = i, nextEnd = 0;
            while (matchOneSpk(endK, nextEnd)) endK = nextEnd;
            if (endK > i && (endK == s.size() || !isIdentAscii(s[endK]))) {
                i = endK;
                while (i < s.size() && s[i] == ' ') ++i;
                if (!out.empty() && out.back() != ' ' && i < s.size()) out.push_back(' ');
                continue;
            }
        }
        out.push_back(s[i++]);
    }
    return trimAscii(out);
}

std::string normalizeCaptionRichText(const std::string& raw, bool streamingPartial) {
    if (raw.empty()) return {};
    if (!hasMarkdownSyntax(raw)) {
        if (streamingPartial && !raw.empty() && (raw.back() == '*' || raw.back() == '~') &&
            (raw.size() == 1 || raw[raw.size() - 2] == ' ')) {
            return raw.substr(0, raw.size() - 1);
        }
        return raw;
    }
    return stripSafeInlineMarkdown(raw, streamingPartial);
}

std::string applyGlossaryAsrTrapRepairs(const std::string& text, const std::string& /*glossary*/) {
    return text;
}

std::string stabilizeFinalAgainstConvergedInterim(const std::string& /*settledInterim*/,
                                                  const std::string& finalText,
                                                  uint32_t /*interimFrames*/) {
    return finalText;
}

std::string buildLocalCaptionLinesSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live simultaneous subtitle segmenter and translator into " + destLang + ".\n"
        "Input: optional <prev> (preceding line, possibly cut mid-clause) and <speech>.\n"
        "Output JSON: {\"same_lang\": boolean, \"merge_prev\": boolean, \"lines\": [{\"o\": \"<verbatim clause slice>\", \"t\": \"<translation>\"}, ...]}.\n"
        "1) Set \"same_lang\": true, \"merge_prev\": false, \"lines\": [] ONLY when <speech> itself is already completely in " + destLang + ".\n"
        "2) Set \"merge_prev\": true ONLY when <prev> ended mid-clause AND <speech>'s opening directly completes that unfinished clause (lines[0] = merged <prev>+completing clause; subsequent independent clauses = lines[1], lines[2], ...). Otherwise \"merge_prev\": false and NEVER repeat <prev>.\n"
        "3) Each element of \"lines\" MUST hold at most ONE self-contained sentence or ONE independent clause — because live ASR streams long turns joined by periods, question marks, commas, or spaces, emit separate elements [{\"o\": sent_1, \"t\": trans_1}, {\"o\": sent_2, \"t\": trans_2}, ...] for EVERY distinct sentence or confirmed independent clause in <speech>. Never bundle two complete sentences into one element, and never split mid-phrase or inside a dependent/modifier clause.\n"
        "4) Every \"o\" must be the exact verbatim slice from <speech> so all \"o\" slices concatenate to <speech> in order; every \"t\" must be 100% natural pure " + destLang + " with ZERO untranslated source-script characters (use \"[SAME]\" only for a line already completely in " + destLang + "; omit trailing period if the final fragment is unfinished). Apply <scene> domain/homophone inference in \"t\" without inventing unspoken content. Plain text only.";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildGeminiLiveDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live simultaneous subtitle segmenter and translator to " + destLang + ".\n"
        "Input: optional <ctx>, optional <prev> (immediately preceding line, possibly cut mid-clause), optional Previous speech / Already on screen (temporary draft of the current unsplit row), and Current speech.\n"
        "Output ONLY single-line minified JSON: {\"merge_prev\":false,\"completed\":[],\"live_op\":\"replace\",\"live_t\":\"...\"}\n"
        "1) \"merge_prev\": true ONLY when an explicit <prev>...</prev> block is present in the user input AND <prev> ended mid-clause AND Current speech's opening directly completes that clause (put FULL merged <prev>+completing clause as completed[0] with FULL " + destLang + " translation). ALWAYS false when <prev> is absent, and NEVER repeat <prev> when false.\n"
        "2) Retrospective split (scan ALL of Current speech left-to-right FIRST, even inside text already covered by Already on screen):\n"
        "   - Split ONLY at complete semantic sentence or independent-clause boundaries where trailing words in Current speech already begin the next independent thought so the breakpoint is certain (1 complete sentence or independent clause per completed item; never split inside subordinate/modifier clauses that invert target-language word order, and never lump multiple independent sentences together).\n"
        "   - Keep each completed item's \"o\" strictly as the exact verbatim source slice from Current speech (never rewrite or paraphrase \"o\"), put natural " + destLang + " in \"t\" (or \"\" if already " + destLang + "), and set live_op/live_t for ONLY the trailing thought after the last confirmed breakpoint (\"replace\"=trailing translation; \"already_target_lang\"=trailing speech already " + destLang + "; \"keep\"=empty tail).\n"
        "   - Hold off splitting if a boundary is still grammatically incomplete or mid-clause.\n"
        "3) No confirmed internal breakpoint yet (Current speech is still one single subtitle thought, completed is empty & !merge_prev): set live_op/live_t to \"append\" (ONLY new suffix after Already on screen when Already on screen is present and accurate), \"replace\" (full translation; preserve Already on screen's opening wording if accurate), \"keep\" (unchanged), or \"already_target_lang\".\n"
        "4) Write natural pure " + destLang + " in \"t\"/\"live_t\" (omit trailing period on unfinished fragments; punctuate completed thoughts naturally). Apply <scene> and <ctx> domain/homophone inference in \"t\"/\"live_t\" to resolve noisy ASR mishearings without inventing unspoken content. Plain text only.";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildGeminiHeliumDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock) {
    std::string prompt = "Live subtitle segmenter & translator to " + destLang +
        ". Output ONLY tagged lines (one tag per line; no JSON/markdown/prose):\n"
        "- P: optional line 1 ONLY if <prev> exists, ended mid-clause, and Current speech opens by completing it (first O:/T: merges all of <prev>+completion; never emit P without <prev> or echo <prev> otherwise).\n"
        "- O:<exact verbatim ASR slice> then T:<natural " + destLang + ", or S if already " + destLang + "> (1 complete sentence or independent clause per pair).\n"
        "- A:<new suffix after Already on screen> (only if Already on screen accurately translates Previous speech).\n"
        "- R:<full translation of Current speech or remaining tail; preserve accurate opening of Already on screen> (or R:S).\n"
        "- K (Already on screen covers Current speech) | S (already " + destLang + ").\n"
        "Scan ALL of Current speech first (including text covered by Already on screen). Split ONLY at confirmed complete sentence/independent-clause boundaries where trailing words start the next thought (never mid-clause or inside word-order-inverting modifiers; never bundle multiple independent sentences in A:/R:): emit O:/T: per confirmed unit + R:<tail> (or R:S). Hold split if ambiguous. "
        "If unsplit: emit P+O:+T: (if P applies) else ONE line (A:, R:, K, or S). Keep O: strictly verbatim ASR; apply <scene>/<ctx> for jargon/homophones in T:/A:/R: without inventing speech; omit trailing period on unfinished fragments.";
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string buildFastCaptionTranslateSystemPrompt(const std::string& destLang,
                                                  bool allowSameSentinel,
                                                  const std::string& sceneContextBlock) {
    std::string prompt = "Live subtitle translator to " + destLang + ".\n"
        "- Translate ONLY <text> faithfully; never repeat or extrapolate from <ctx>/<scene>.\n"
        "- Judge completeness purely from content: omit a trailing period if <text> ends mid-sentence; punctuate naturally when syntactically complete.\n"
        "- If <draft> is given: keep its opening verbatim and smoothly append new words; revise only if meaning changed.\n"
        "- Apply <scene>/<ctx> domain and homophone inference in the translation rather than translating literal ASR mishearings. Plain text only (no Markdown/LaTeX).";
    if (!allowSameSentinel) {
        prompt += "\n- Always translate into " + destLang + ". Output ONLY the translation.";
    } else {
        prompt += "\n- Output ONLY [SAME] if <text> itself is already completely " + destLang +
                  "; for mixed speech translate foreign parts naturally. Output ONLY the translation or [SAME].";
    }
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

bool isDisjointPostActivityUtterance(const std::string& prevInterim, const std::string& nextText) {
    const std::string nPrev = normalizeCaptionCompareKey(prevInterim);
    const std::string nNext = normalizeCaptionCompareKey(nextText);
    if (nPrev.empty() || nNext.empty()) return false;
    std::vector<uint32_t> pCps, nCps;
    for (size_t i = 0; i < nPrev.size(); ) pCps.push_back(decodeUtf8Codepoint(nPrev, i));
    for (size_t i = 0; i < nNext.size(); ) nCps.push_back(decodeUtf8Codepoint(nNext, i));
    if (pCps.empty() || nCps.empty()) return false;
    const auto& shorter = (pCps.size() <= nCps.size()) ? pCps : nCps;
    const auto& longer  = (pCps.size() <= nCps.size()) ? nCps : pCps;
    if ((shorter.size() >= 4u || longer.size() <= shorter.size() + 4u) &&
        (nNext.find(nPrev) != std::string::npos || nPrev.find(nNext) != std::string::npos)) {
        return false;
    }
    size_t sharedHead = 0;
    while (sharedHead < pCps.size() && sharedHead < nCps.size() && pCps[sharedHead] == nCps[sharedHead]) ++sharedHead;
    if (sharedHead >= 3u && shorter.size() < 10u) return pCps.size() >= 6u && nCps.size() + 3u < pCps.size();
    if (shorter.size() >= 6u && longer.size() >= 6u) {
        auto pack3 = [](const std::vector<uint32_t>& v, size_t i) -> uint64_t {
            return (static_cast<uint64_t>(v[i] & 0x1FFFFFu) << 42) |
                   (static_cast<uint64_t>(v[i + 1] & 0x1FFFFFu) << 21) |
                   static_cast<uint64_t>(v[i + 2] & 0x1FFFFFu);
        };
        std::unordered_set<uint64_t> longGrams;
        longGrams.reserve(longer.size());
        for (size_t i = 0; i + 3u <= longer.size(); ++i) longGrams.insert(pack3(longer, i));
        size_t hits = 0;
        const size_t total = shorter.size() - 2u;
        for (size_t i = 0; i < total; ++i) if (longGrams.find(pack3(shorter, i)) != longGrams.end()) ++hits;
        if (hits * 100u >= total * 35u) return false;
    }
    return true;
}

bool isUnrelatedTurnRewrite(const std::string& priorText, const std::string& candidateText) {
    const std::string oldNorm = normalizeCaptionCompareKey(priorText);
    const std::string newNorm = normalizeCaptionCompareKey(candidateText);
    if (oldNorm.empty() || newNorm.empty()) return false;
    if (newNorm.find(oldNorm) != std::string::npos) return false;

    std::vector<uint32_t> oldCps, newCps;
    for (size_t i = 0; i < oldNorm.size(); ) oldCps.push_back(decodeUtf8Codepoint(oldNorm, i));
    for (size_t i = 0; i < newNorm.size(); ) newCps.push_back(decodeUtf8Codepoint(newNorm, i));
    if (oldNorm.find(newNorm) != std::string::npos && newCps.size() * 2u >= oldCps.size()) return false;

    const size_t minLen = std::min(oldCps.size(), newCps.size());
    const size_t maxLen = std::max(oldCps.size(), newCps.size());
    auto has60PctLcs = [&]() -> bool {
        if (maxLen == 0 || maxLen > 20u) return false;
        size_t dp[21]{};
        for (size_t ai = 0; ai < oldCps.size(); ++ai) {
            size_t prevDiag = 0;
            for (size_t bi = 1; bi <= newCps.size(); ++bi) {
                const size_t tmp = dp[bi];
                dp[bi] = (oldCps[ai] == newCps[bi - 1]) ? (prevDiag + 1u) : std::max(dp[bi], dp[bi - 1]);
                prevDiag = tmp;
            }
        }
        return dp[newCps.size()] * 5u >= maxLen * 3u;
    };
    if (minLen < 6u) {
        return !has60PctLcs();
    }

    const bool denseScript = isUnspacedCjkUtf8(priorText) || isUnspacedCjkUtf8(candidateText) ||
                             countScriptsUtf8(priorText).hangul > 0 || countScriptsUtf8(candidateText).hangul > 0;
    const size_t gramN = denseScript ? 3u : ((minLen >= 24u) ? 5u : 3u);
    auto hashN = [&](const std::vector<uint32_t>& v, size_t start) -> uint64_t {
        uint64_t h = 14695981039346656037ULL;
        for (size_t k = 0; k < gramN; ++k) {
            h ^= static_cast<uint64_t>(v[start + k]);
            h *= 1099511628211ULL;
        }
        return h;
    };
    std::unordered_set<uint64_t> newGrams;
    newGrams.reserve(newCps.size());
    for (size_t i = 0; i + gramN <= newCps.size(); ++i) newGrams.insert(hashN(newCps, i));
    const size_t oldTotal = oldCps.size() - gramN + 1u;
    size_t oldHits = 0;
    for (size_t i = 0; i < oldTotal; ++i) {
        if (newGrams.find(hashN(oldCps, i)) != newGrams.end()) ++oldHits;
    }
    if (oldHits * 100u >= oldTotal * 35u) return false;
    return !has60PctLcs();
}

namespace {

std::vector<size_t> buildCpByteOffsets(const std::string& utf8) {
    std::vector<size_t> pos;
    pos.reserve(utf8.size());
    for (size_t bi = 0; bi < utf8.size(); ) {
        pos.push_back(bi);
        decodeUtf8Codepoint(utf8, bi);
    }
    return pos;
}

size_t byteToCpIndex(const std::vector<size_t>& cpOffsets, size_t bytePos) {
    return static_cast<size_t>(std::lower_bound(cpOffsets.begin(), cpOffsets.end(), bytePos) - cpOffsets.begin());
}

bool isWordCharCp(uint32_t cp) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
           (cp >= '0' && cp <= '9') || (cp >= 0x0080u && isUnicodeLetterCp(cp));
}

bool isTerminalSentencePunctCp(uint32_t cp) {
    return cp == '.' || cp == '?' || cp == '!' ||
           cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u ||
           cp == 0x061Fu || cp == 0x06D4u || cp == 0x0964u;
}

bool isPostSpaceClosingPunctCp(uint32_t cp,
                               bool sawTerminalPunct,
                               bool doubleQuoteOdd,
                               bool singleQuoteOdd) {
    if (isTerminalSentencePunctCp(cp)) {
        return !(cp == '.' && sawTerminalPunct);
    }
    if (cp == ',' || cp == ';' || cp == ':' ||
        cp == 0xFF0Cu || cp == 0x3001u || cp == 0xFF1Bu || cp == 0xFF1Au) {
        return true;
    }
    if (cp == ')' || cp == ']' ||
        cp == 0x201Du || cp == 0x2019u || cp == 0x00BBu ||
        cp == 0x300Du || cp == 0x300Fu || cp == 0xFF09u ||
        cp == 0x3011u || cp == 0x300Bu) {
        return true;
    }
    if (cp == '"' && doubleQuoteOdd) return true;
    if (cp == '\'' && singleQuoteOdd) return true;
    return false;
}

} // namespace

std::string buildCommittedTurnAnchor(const std::vector<CaptionCommittedLine>& newlyCommitted) {
    if (newlyCommitted.empty()) return {};
    const std::string lastNorm = normalizeCaptionCompareKey(newlyCommitted.back().orig);
    if (lastNorm.empty()) return {};
    const auto cpBytes = buildCpByteOffsets(lastNorm);
    const size_t anchorCps = std::min<size_t>(16u, cpBytes.size());
    return lastNorm.substr(cpBytes[cpBytes.size() - anchorCps]);
}

size_t findUncommittedTurnTailByteOffset(const std::string& fullText,
                                         size_t committedNormCps,
                                         const std::string& committedAnchor,
                                         const std::string& uncommittedTailHint) {
    if (committedNormCps == 0) {
        size_t s = 0;
        while (s < fullText.size() && (fullText[s] == ' ' || fullText[s] == '\t' || fullText[s] == '\r' || fullText[s] == '\n')) ++s;
        return s;
    }

    size_t targetCps = committedNormCps;
    bool matchedAnchor = false;
    bool matchedAnchorHead = false;
    if (!committedAnchor.empty() || !uncommittedTailHint.empty()) {
        const std::string fullNorm = normalizeCaptionCompareKey(fullText);
        if (!fullNorm.empty()) {
            const auto fullCpBytes = buildCpByteOffsets(fullNorm);
            auto findClosest = [&](const std::string& needle, bool useEnd, bool allowZero,
                                   size_t refCps, size_t maxDist, size_t& outCps) -> bool {
                if (needle.empty()) return false;
                size_t sb = 0, bestCps = 0, bestDist = maxDist;
                bool hit = false;
                while (sb < fullNorm.size()) {
                    const size_t f = fullNorm.find(needle, sb);
                    if (f == std::string::npos) break;
                    const size_t pc = byteToCpIndex(fullCpBytes, useEnd ? (f + needle.size()) : f);
                    const size_t d = (pc >= refCps) ? (pc - refCps) : (refCps - pc);
                    if ((allowZero || pc > 0) && d < bestDist) { bestDist = d; bestCps = pc; hit = true; }
                    size_t nb = f;
                    decodeUtf8Codepoint(fullNorm, nb);
                    sb = nb;
                }
                if (hit) outCps = bestCps;
                return hit;
            };

            const auto aPos = buildCpByteOffsets(committedAnchor);
            const size_t fullAnchorLim = std::max<size_t>(48u, committedNormCps / 2u);
            if (!committedAnchor.empty()) {
                if (findClosest(committedAnchor, true, false, committedNormCps, fullAnchorLim, targetCps)) {
                    matchedAnchor = true;
                } else {
                    for (size_t tc : { size_t{ 10u }, size_t{ 7u }, size_t{ 4u }, size_t{ 3u } }) {
                        if (matchedAnchor || aPos.size() <= tc) continue;
                        const size_t lim = (tc >= 7u) ? 13u : ((tc >= 4u) ? 7u : 5u);
                        matchedAnchor = findClosest(
                            committedAnchor.substr(aPos[aPos.size() - tc]), true, false, committedNormCps, lim, targetCps);
                    }
                }
            }

            const size_t driftLim = std::max<size_t>(36u, committedNormCps / 4u);
            if (!matchedAnchor && !uncommittedTailHint.empty()) {
                const std::string tailNorm = normalizeCaptionCompareKey(uncommittedTailHint);
                const auto tPos = buildCpByteOffsets(tailNorm);
                if (tPos.size() >= 3u) {
                    const size_t fullHead = std::min<size_t>(16u, tPos.size());
                    for (size_t hc : { fullHead, size_t{ 10u }, size_t{ 7u }, size_t{ 5u }, size_t{ 4u }, size_t{ 3u } }) {
                        if (matchedAnchor || hc < 3u || hc > tPos.size()) continue;
                        const std::string head = (hc < tPos.size()) ? tailNorm.substr(0, tPos[hc]) : tailNorm;
                        const size_t lim = (hc >= 12u) ? std::max<size_t>(48u, driftLim)
                            : ((hc >= 6u) ? driftLim : std::min<size_t>(driftLim, 10u));
                        matchedAnchor = findClosest(head, false, false, committedNormCps, lim, targetCps);
                    }
                }
            }

            if (!matchedAnchor && !committedAnchor.empty()) {
                const size_t refStart = (committedNormCps > aPos.size()) ? (committedNormCps - aPos.size()) : 0u;
                for (size_t hc : { size_t{ 10u }, size_t{ 7u } }) {
                    if (matchedAnchorHead || aPos.size() <= hc) continue;
                    size_t startCps = 0;
                    const size_t lim = (hc >= 10u) ? std::max<size_t>(48u, driftLim) : driftLim;
                    if (findClosest(committedAnchor.substr(0, aPos[hc]), false, true, refStart, lim, startCps)) {
                        targetCps = std::min(fullCpBytes.size(), startCps + aPos.size());
                        matchedAnchorHead = true;
                    }
                }
            }
        }
    }

    struct BoundarySnap { size_t i = 0; uint32_t prev = 0; bool dq = false, sq = false; };
    BoundarySnap snapEnd, snapTerm;
    size_t i = 0, seen = 0;
    uint32_t lastWordCp = 0, prevRawCp = 0;
    bool doubleQuoteOdd = false, singleQuoteOdd = false;
    while (i < fullText.size() && seen < targetCps) {
        const uint32_t cp = decodeUtf8Codepoint(fullText, i);
        if (cp == '"') doubleQuoteOdd = !doubleQuoteOdd;
        else if (cp == '\'' && !isWordCharCp(prevRawCp)) singleQuoteOdd = !singleQuoteOdd;
        if (isWordCharCp(cp)) {
            ++seen;
            lastWordCp = cp;
            if (matchedAnchorHead && seen + 2u >= targetCps && seen < targetCps && i < fullText.size()) {
                size_t p = i;
                const uint32_t ncp = decodeUtf8Codepoint(fullText, p);
                if (!isWordCharCp(ncp)) {
                    snapEnd = BoundarySnap{ i, cp, doubleQuoteOdd, singleQuoteOdd };
                    if (isTerminalSentencePunctCp(ncp)) snapTerm = snapEnd;
                }
            }
        }
        prevRawCp = cp;
    }
    if (seen < targetCps || i >= fullText.size()) return fullText.size();

    if (matchedAnchorHead) {
        size_t p = i;
        const uint32_t nextCp = decodeUtf8Codepoint(fullText, p);
        if (snapTerm.i != 0 && !isTerminalSentencePunctCp(nextCp)) {
            i = snapTerm.i; prevRawCp = snapTerm.prev;
            doubleQuoteOdd = snapTerm.dq; singleQuoteOdd = snapTerm.sq;
            matchedAnchor = true;
        } else if (snapEnd.i != 0 && isWordCharCp(nextCp) && !isCjkIdeographCp(nextCp) && !isKanaCp(nextCp)) {
            i = snapEnd.i; prevRawCp = snapEnd.prev;
            doubleQuoteOdd = snapEnd.dq; singleQuoteOdd = snapEnd.sq;
            matchedAnchor = true;
        }
    }

    if (lastWordCp != 0 && !isCjkIdeographCp(lastWordCp) && !isKanaCp(lastWordCp)) {
        while (i < fullText.size()) {
            size_t probe = i;
            const uint32_t cp = decodeUtf8Codepoint(fullText, probe);
            if (isWordCharCp(cp) && !isCjkIdeographCp(cp) && !isKanaCp(cp)) {
                i = probe;
                prevRawCp = cp;
                continue;
            }
            if (!matchedAnchor && (cp == '\'' || cp == 0x2019u || cp == '-' || cp == '.') && probe < fullText.size()) {
                size_t p2 = probe;
                const uint32_t ncp = decodeUtf8Codepoint(fullText, p2);
                if (isWordCharCp(ncp) && !isCjkIdeographCp(ncp) && !isKanaCp(ncp)) {
                    i = p2;
                    prevRawCp = ncp;
                    continue;
                }
            }
            break;
        }
    }

    bool sawSpace = false, sawTerminalPunct = isTerminalSentencePunctCp(prevRawCp);
    while (i < fullText.size()) {
        size_t probe = i;
        const uint32_t cp = decodeUtf8Codepoint(fullText, probe);
        if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x3000u) {
            sawSpace = true;
            i = probe;
            continue;
        }
        if (sawSpace && !isPostSpaceClosingPunctCp(cp, sawTerminalPunct, doubleQuoteOdd, singleQuoteOdd)) break;
        const bool isOpeningAsciiDoubleQuote = (cp == '"' && !doubleQuoteOdd && sawTerminalPunct);
        const bool isOpeningAsciiSingleQuote = (cp == '\'' && !singleQuoteOdd && sawTerminalPunct);
        const bool isWordOrOpen =
            isWordCharCp(cp) || isOpeningAsciiDoubleQuote || isOpeningAsciiSingleQuote ||
            cp == '(' || cp == '[' || cp == '$' || cp == '@' || cp == '#' ||
            cp == 0x00A1u || cp == 0x00BFu || cp == 0x00ABu ||
            cp == 0x201Cu || cp == 0x2018u || cp == 0x3008u || cp == 0x300Au ||
            cp == 0x300Cu || cp == 0x300Eu || cp == 0x3010u || cp == 0x3014u ||
            cp == 0xFF08u || cp == 0xFF3Bu;
        if (isWordOrOpen) break;
        if (cp == '"') doubleQuoteOdd = !doubleQuoteOdd;
        else if (cp == '\'') singleQuoteOdd = !singleQuoteOdd;
        if (isTerminalSentencePunctCp(cp)) sawTerminalPunct = true;
        i = probe;
    }
    return i;
}

std::string sliceUncommittedTurnTail(const std::string& fullText,
                                     size_t committedNormCps,
                                     const std::string& committedAnchor,
                                     const std::string& uncommittedTailHint) {
    const size_t cut = findUncommittedTurnTailByteOffset(fullText, committedNormCps, committedAnchor, uncommittedTailHint);
    return (cut < fullText.size()) ? trimAscii(fullText.substr(cut)) : std::string{};
}

size_t advanceCommittedTurnCursor(const std::string& fullText,
                                  size_t prevCommittedNormCps,
                                  const std::vector<CaptionCommittedLine>& newlyCommitted) {
    if (newlyCommitted.empty()) return prevCommittedNormCps;
    size_t added = 0;
    for (const auto& line : newlyCommitted) added += countUtf8Codepoints(normalizeCaptionCompareKey(line.orig));
    const size_t expectedEndCps = prevCommittedNormCps + added;
    const std::string fullNorm = normalizeCaptionCompareKey(fullText);
    const auto fullCpBytes = buildCpByteOffsets(fullNorm);
    const size_t fullTotalCps = fullCpBytes.size();
    const std::string anchor = buildCommittedTurnAnchor(newlyCommitted);
    if (!anchor.empty() && !fullNorm.empty()) {
        const size_t maxDrift = std::max<size_t>(32u, added / 3u);
        auto tryAnchor = [&](const std::string& anc, size_t driftLim) -> size_t {
            const size_t ancCps = countUtf8Codepoints(anc);
            if (ancCps == 0) return 0;
            const size_t minStartCp = (expectedEndCps > ancCps + driftLim) ? (expectedEndCps - ancCps - driftLim) : 0u;
            size_t searchByte = (minStartCp < fullCpBytes.size()) ? fullCpBytes[minStartCp] : fullNorm.size();
            size_t bestEndCps = 0, bestDist = static_cast<size_t>(-1);
            while (searchByte < fullNorm.size()) {
                const size_t foundByte = fullNorm.find(anc, searchByte);
                if (foundByte == std::string::npos) break;
                const size_t endCps = byteToCpIndex(fullCpBytes, foundByte + anc.size());
                if (endCps > expectedEndCps + driftLim) break;
                if (endCps > prevCommittedNormCps) {
                    const size_t dist = (endCps >= expectedEndCps) ? (endCps - expectedEndCps) : (expectedEndCps - endCps);
                    if (dist < bestDist) { bestDist = dist; bestEndCps = endCps; }
                }
                size_t nextB = foundByte;
                decodeUtf8Codepoint(fullNorm, nextB);
                searchByte = nextB;
            }
            return (bestDist <= driftLim && bestEndCps > prevCommittedNormCps) ? std::min(bestEndCps, fullTotalCps) : 0u;
        };
        if (const size_t hit = tryAnchor(anchor, maxDrift); hit > 0) return hit;
        const auto ancPos = buildCpByteOffsets(anchor);
        for (size_t tc : { size_t{ 10u }, size_t{ 7u }, size_t{ 5u }, size_t{ 4u } }) {
            if (ancPos.size() > tc) {
                const size_t lim = (tc >= 7u) ? maxDrift : std::min<size_t>(maxDrift, 14u);
                if (const size_t hit = tryAnchor(anchor.substr(ancPos[ancPos.size() - tc]), lim); hit > 0) return hit;
            }
        }
    }
    return std::min(expectedEndCps, fullTotalCps);
}

std::string stripAdjacentTurnBoundaryEcho(const std::string& prevOrig,
                                          bool prevClosed,
                                          const std::string& cleanFull) {
    if (prevOrig.empty() || cleanFull.empty()) return cleanFull;
    const std::string nPrev = normalizeCaptionCompareKey(prevOrig);
    const std::string nCur = normalizeCaptionCompareKey(cleanFull);
    if (nPrev.empty() || nCur.empty()) return cleanFull;

    std::vector<uint32_t> pCps, cCps;
    for (size_t i = 0; i < nPrev.size(); ) pCps.push_back(decodeUtf8Codepoint(nPrev, i));
    for (size_t i = 0; i < nCur.size(); ) cCps.push_back(decodeUtf8Codepoint(nCur, i));
    if (pCps.empty() || cCps.empty()) return cleanFull;

    if (pCps.size() >= 2u && cCps.size() >= pCps.size() &&
        std::equal(pCps.begin(), pCps.end(), cCps.begin())) {
        if (cCps.size() == pCps.size()) return {};
        return sliceUncommittedTurnTail(cleanFull, pCps.size(), buildCommittedTurnAnchor({ { prevOrig, {} } }));
    }

    const auto curParts = splitCaptionSentences(cleanFull);
    if (curParts.size() >= 2u) {
        size_t lastClausePos = 0;
        for (size_t i = 0; i < prevOrig.size(); ) {
            const size_t cpStart = i;
            const uint32_t cp = decodeUtf8Codepoint(prevOrig, i);
            const bool inlineAsciiDot = (cp == '.' && cpStart > 0 && i < prevOrig.size() &&
                                         isAsciiAlnumCh(prevOrig[cpStart - 1u]) && isAsciiAlnumCh(prevOrig[i]));
            if (!inlineAsciiDot &&
                (cp == ',' || cp == ';' || cp == ':' || cp == 0xFF0Cu || cp == 0x3001u || cp == 0xFF1Bu || cp == 0xFF1Au ||
                 isTerminalSentencePunctCp(cp))) {
                std::string after = trimAscii(prevOrig.substr(i));
                if (!normalizeCaptionCompareKey(after).empty()) lastClausePos = i;
            }
        }
        const std::string prevTailClause = trimAscii(prevOrig.substr(lastClausePos));
        const size_t prevClauseCps = countUtf8Codepoints(normalizeCaptionCompareKey(prevTailClause));
        const std::string p0Norm = normalizeCaptionCompareKey(curParts[0]);
        const size_t p0Cps = countUtf8Codepoints(p0Norm);
        const bool exactShortSuffix = (p0Cps >= 1u && p0Cps <= 3u && nPrev.size() >= p0Norm.size() &&
                                       nPrev.compare(nPrev.size() - p0Norm.size(), p0Norm.size(), p0Norm) == 0);
        const bool echoClauseMatch = (prevClauseCps >= 3u && p0Cps >= 3u && p0Cps <= prevClauseCps + 3u &&
                                      !isUnrelatedTurnRewrite(prevTailClause, curParts[0]) &&
                                      !isUnrelatedTurnRewrite(curParts[0], prevTailClause));
        if (p0Cps >= 1u && (exactShortSuffix || echoClauseMatch)) {
            const std::string tail = sliceUncommittedTurnTail(cleanFull, p0Cps);
            if (!tail.empty()) return tail;
        }
    }

    const bool unspaced = isUnspacedCjkUtf8(prevOrig) || isUnspacedCjkUtf8(cleanFull);
    const size_t maxK = std::min(pCps.size(), cCps.size());
    for (size_t k = maxK; k >= 1u; --k) {
        if (!std::equal(pCps.end() - static_cast<std::ptrdiff_t>(k), pCps.end(), cCps.begin())) continue;
        const bool standalone = (k == cCps.size());
        if (unspaced) {
            if (standalone) return {};
            if (k < (prevClosed ? 3u : 2u)) break;
            return sliceUncommittedTurnTail(cleanFull, k);
        }
        // Spaced script: require clean word boundaries on both sides. Standalone verbatim tail echoes
        // (e.g. `"...when I'm gone."` + `"gone."`, `"...because of you."` + `"you."`) always suppress;
        // non-standalone stripping after a closed sentence requires `>= 2` spaced words to preserve
        // genuine speaker emphasis like `"...tolerance."` + `"Tolerance means..."`.
        if (!standalone && prevClosed && k < 6u) break;
        const size_t prevCut = (k == pCps.size()) ? 0u : findUncommittedTurnTailByteOffset(prevOrig, pCps.size() - k);
        if (prevCut > 0 && static_cast<unsigned char>(prevOrig[prevCut - 1]) > 0x20u) {
            size_t probe = prevCut - 1;
            while (probe > 0 && (static_cast<unsigned char>(prevOrig[probe]) & 0xC0u) == 0x80u) --probe;
            if (isWordCharCp(decodeUtf8Codepoint(prevOrig, probe))) continue;
        }
        size_t rawEnd = 0, seen = 0;
        bool hasInteriorSpace = false;
        while (rawEnd < cleanFull.size() && seen < k) {
            const uint32_t cp = decodeUtf8Codepoint(cleanFull, rawEnd);
            if (isWordCharCp(cp)) ++seen;
            else if (seen > 0 && cp <= 0x20u) hasInteriorSpace = true;
        }
        if (rawEnd < cleanFull.size()) {
            size_t peek = rawEnd;
            if (isWordCharCp(decodeUtf8Codepoint(cleanFull, peek))) continue;
        }
        if (standalone) return {};
        if (prevClosed && !hasInteriorSpace) continue;
        return sliceUncommittedTurnTail(cleanFull, k);
    }
    return cleanFull;
}

bool isSameLanguageCaptionSentinel(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    return lo == "[same]" || lo == "[same_lang]" || lo == "[no_translation]";
}

namespace {

void stripXmlBlock(std::string& s, const char* openTag, const char* closeTag) {
    if (s.find('<') == std::string::npos) return;
    const size_t openLen = std::strlen(openTag);
    const size_t closeLen = std::strlen(closeTag);
    while (true) {
        const std::string lo = toLowerAscii(s);
        const size_t p = lo.find(openTag);
        if (p == std::string::npos) break;
        const size_t q = lo.find(closeTag, p + openLen);
        if (q != std::string::npos) s.erase(p, (q + closeLen) - p);
        else s.erase(p, openLen);
    }
}

} // namespace

std::string cleanTranslatedCaptionOutput(std::string raw, bool streamingPartial) {
    raw = ai_detail::stripThinkBlocks(std::move(raw));
    if (isSameLanguageCaptionSentinel(raw)) return {};
    stripXmlBlock(raw, "<scene>", "</scene>");
    stripXmlBlock(raw, "<ctx>", "</ctx>");
    stripXmlBlock(raw, "<draft>", "</draft>");
    raw = trimAscii(raw);
    if (isSameLanguageCaptionSentinel(raw)) return {};
    if (asciiStartsWithIgnoreCase(raw, "<text")) {
        const size_t gt = raw.find('>');
        if (gt != std::string::npos && gt <= 32 && (gt == 5 || raw[5] == ' ')) {
            raw = trimAscii(raw.substr(gt + 1));
        } else if (streamingPartial && raw.size() <= 32 && (raw.size() == 5 || raw[5] == ' ')) {
            return {};
        }
    } else if (streamingPartial && !raw.empty() && raw.front() == '<' && raw.size() < 7) {
        const std::string lowHead = toLowerAscii(raw);
        for (const char* tag : { "<text", "<ctx>", "<scene>", "<draft>" }) {
            if (std::strncmp(tag, lowHead.c_str(), lowHead.size()) == 0) return {};
        }
    }
    if (raw.size() >= 7 && asciiStartsWithIgnoreCase(raw.substr(raw.size() - 7), "</text>")) {
        raw = trimAscii(raw.substr(0, raw.size() - 7));
    } else if (streamingPartial && !raw.empty()) {
        static constexpr const char* kCloseTag = "</text>";
        for (size_t k = std::min<size_t>(6, raw.size()); k >= 1; --k) {
            if (std::strncmp(kCloseTag, toLowerAscii(raw.substr(raw.size() - k)).c_str(), k) == 0) {
                raw = trimAscii(raw.substr(0, raw.size() - k));
                break;
            }
        }
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    raw = sanitizeCaptionTranscript(std::move(raw), streamingPartial, /*isTranslation=*/true);
    if (asciiStartsWithIgnoreCase(raw, "t:")) raw = trimAscii(raw.substr(2));
    else if (asciiStartsWithIgnoreCase(raw, "translation:")) raw = trimAscii(raw.substr(12));
    if (raw.size() >= 2 &&
        ((raw.front() == '"' && raw.back() == '"') || (raw.front() == '\'' && raw.back() == '\''))) {
        raw = trimAscii(raw.substr(1, raw.size() - 2));
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    return raw;
}

bool endsWithSentenceTerminalPunct(const std::string& s) {
    std::string t = trimAscii(s);
    while (!t.empty()) {
        if (t.back() == '"' || t.back() == '\'' || t.back() == ')' || t.back() == ']') {
            t.pop_back();
            continue;
        }
        bool poppedUtf8Closer = false;
        for (const char* q : { "\xE2\x80\x9D", "\xE2\x80\x99", "\xE3\x80\x8D", "\xE3\x80\x8F", "\xEF\xBC\x89", "\xE3\x80\x91", "\xE3\x80\x8B" }) {
            const size_t n = std::strlen(q);
            if (t.size() >= n && t.compare(t.size() - n, n, q) == 0) {
                t.erase(t.size() - n);
                poppedUtf8Closer = true;
                break;
            }
        }
        if (!poppedUtf8Closer) break;
    }
    if (t.empty()) return false;
    const char last = t.back();
    if (last == '?' || last == '!') return true;
    if (last == '.' && (t.size() < 2 || t[t.size() - 2] != '.')) return true;
    static constexpr const char* kTerms[] = {
        "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81", // 。 ？ ！
        "\xD8\x9F", "\xDB\x94", "\xE0\xA5\xA4"          // ؟ ۔ ।
    };
    for (const char* p : kTerms) {
        const size_t n = std::strlen(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

} // namespace hoverdict
