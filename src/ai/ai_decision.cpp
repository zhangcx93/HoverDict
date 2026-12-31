#include "ai/ai_decision.h"
#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/toon.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

namespace hoverdict {

namespace {

using namespace ai_detail;

std::string cleanModelId(const std::string& raw) {
    std::string m = trimAscii(raw);
    if (m.rfind("models/", 0) == 0) m = m.substr(7);
    return m;
}

bool isEnglishInflectionStubGloss(const std::string& gloss) {
    std::string low = toLowerAscii(trimAscii(gloss));
    if (low.empty() || low.size() > 72) return false;
    static constexpr const char* kPrefixes[] = {
        "plural of ", "past tense of ", "past participle of ", "present participle of ",
        "third-person singular", "third person singular", "simple past of ",
        "comparative of ", "superlative of ", "inflection of "
    };
    for (const char* p : kPrefixes) {
        if (low.rfind(p, 0) == 0) return true;
    }
    return false;
}

std::string normalizeDisplayPosTag(const std::string& rawPos) {
    std::string p = trimAscii(rawPos);
    std::string low = toLowerAscii(p);
    if (low == "a." || low == "a") return "adj.";
    if (low == "ad." || low == "ad") return "adv.";
    if (low == "vi." || low == "vt." || low == "v.i." || low == "v.t.") return "v.";
    return p;
}

// Splits a packed dictionary definition string on ';' or '；' into concise distinct sense glosses.
std::vector<std::string> splitDefinitionClauses(const std::string& text) {
    std::vector<std::string> parts;
    std::string cur;
    for (size_t i = 0; i < text.size(); ) {
        if (text[i] == ';') {
            std::string t = trimAscii(cur);
            if (!t.empty()) parts.push_back(std::move(t));
            cur.clear();
            ++i;
            continue;
        }
        // UTF-8 full-width semicolon '；' = EF BC 9B
        if (i + 2 < text.size() &&
            static_cast<unsigned char>(text[i]) == 0xEF &&
            static_cast<unsigned char>(text[i + 1]) == 0xBC &&
            static_cast<unsigned char>(text[i + 2]) == 0x9B) {
            std::string t = trimAscii(cur);
            if (!t.empty()) parts.push_back(std::move(t));
            cur.clear();
            i += 3;
            continue;
        }
        cur.push_back(text[i++]);
    }
    std::string t = trimAscii(cur);
    if (!t.empty()) parts.push_back(std::move(t));
    return parts;
}

std::string buildDecisionContextText(const HoverDecisionInput& in) {
    std::string out = "Target word: \"" + in.word + "\"";
    if (!in.sentence.empty()) {
        out += "\nContext excerpt: \"" + truncateUtf8Bytes(in.sentence, 360) + "\"";
    } else {
        out += "\nContext excerpt: (none — standalone element or short label)";
    }
    std::string screenMeta = formatScreenContextForPrompt(in.screenCtx, in.nearbyUiTexts);
    if (!screenMeta.empty()) {
        out += "\n" + screenMeta;
    }
    if (in.jpegImage && !in.jpegImage->empty()) {
        out += "\nScreenshot layout: top panel = surrounding scene with hollow red ring at cursor; "
               "bottom-left = magnified cursor line; bottom-right red-framed square = close-up of hovered word.";
    }
    return out;
}

int parseSenseIndexId(const std::string& id, size_t senseCount) {
    if (id.size() < 2 || id[0] != 's') return -1;
    char* end = nullptr;
    long idx = std::strtol(id.c_str() + 1, &end, 10);
    if (!end || *end != '\0' || idx < 0 || static_cast<size_t>(idx) >= senseCount) return -1;
    return static_cast<int>(idx);
}

bool readDecisionBoolAnswer(const JsonValue& answers, const char* key,
                            bool& outHas, bool& outVal, double& outProb) {
    outHas = false;
    if (!answers.has(key) || !answers.get(key).isObject()) return false;
    const auto& a = answers.get(key);
    if (!a.has("noul") || !a.get("noul").isNumber()) return false;
    outProb = std::clamp(a.get("noul").asDouble(0.5), 0.0, 1.0);
    outVal = (outProb >= 0.5);
    outHas = true;
    return true;
}

} // namespace

bool isGeminiDecisionsTarget(const std::string& endpoint, const std::string& model) {
    if (detectCloudConnector(endpoint) != CloudConnectorKind::GeminiNative) return false;
    std::string low = toLowerAscii(cleanModelId(model));
    return low.find("decision") != std::string::npos;
}

std::string buildGeminiDecisionsUrl(const std::string& endpoint) {
    std::string ep = normalizeEndpointUrl(endpoint);
    if (ep.find("/v1beta/decisions") != std::string::npos) return ep;
    std::string origin = parseEndpointUrl(ep).origin;
    if (origin.empty()) origin = "https://generativelanguage.googleapis.com";
    return origin + "/v1beta/decisions";
}

bool isBailianDecisionsTarget(const std::string& endpoint, const std::string& model) {
    if (detectCloudConnector(endpoint) != CloudConnectorKind::Bailian) return false;
    const ParsedEndpointUrl p = parseEndpointUrl(normalizeEndpointUrl(endpoint));
    // `/compatible-mode/v1/systemone` is served on workspace MaaS hosts (`*.maas.aliyuncs.com`) or explicit `/systemone`.
    const bool workspaceOrExplicit =
        p.pathLower.find("/systemone") != std::string::npos ||
        (p.hostLower.size() >= 18 && p.hostLower.find(".maas.aliyuncs.com") != std::string::npos) ||
        isLocalEndpointUrl(endpoint);
    if (!workspaceOrExplicit) return false;
    std::string low = toLowerAscii(cleanModelId(model));
    return low.find("decision") != std::string::npos;
}

std::string buildBailianDecisionsUrl(const std::string& endpoint) {
    std::string ep = normalizeEndpointUrl(endpoint);
    if (ep.find("/compatible-mode/v1/systemone") != std::string::npos) return ep;
    std::string origin = parseEndpointUrl(ep).origin;
    if (origin.empty()) origin = "https://dashscope.aliyuncs.com";
    return origin + "/compatible-mode/v1/systemone";
}

std::vector<SenseCandidate> extractSenseCandidatesFromDict(const DictEntry& entry,
                                                           const std::string& targetLanguage,
                                                           size_t maxCount) {
    std::vector<SenseCandidate> out;
    if (!entry.found || maxCount == 0) return out;

    const bool preferZh = isChineseTargetLanguage(targetLanguage);
    std::unordered_set<std::string> seen;

    auto pushCandidate = [&](const std::string& pos, const std::string& rawGloss) {
        if (out.size() >= maxCount) return;
        std::string g = trimAscii(rawGloss);
        if (g.empty() || isEnglishInflectionStubGloss(g)) return;
        g = truncateUtf8Bytes(g, 96);
        std::string normPos = normalizeDisplayPosTag(pos);
        std::string key = toLowerAscii(normPos) + "|" + toLowerUtf8(g);
        if (!seen.insert(key).second) return;
        SenseCandidate sc;
        sc.id = "s" + std::to_string(out.size());
        sc.pos = std::move(normPos);
        sc.gloss = std::move(g);
        out.push_back(std::move(sc));
    };

    auto collectFromSenseList = [&](const std::vector<DictSense>& list, bool useZhField) {
        for (const auto& s : list) {
            if (out.size() >= maxCount) break;
            const std::string& primary = useZhField ? s.zh : s.en;
            if (primary.empty()) continue;
            auto clauses = splitDefinitionClauses(primary);
            if (clauses.size() <= 1) {
                pushCandidate(s.pos, primary);
            } else {
                // Keep up to 3 distinct clauses per POS block so polysemous entries (e.g. "play", "pitch")
                // expose each distinct sense separately without drowning out other parts of speech.
                size_t addedForBlock = 0;
                for (const auto& cl : clauses) {
                    if (out.size() >= maxCount || addedForBlock >= 3) break;
                    pushCandidate(s.pos, cl);
                    ++addedForBlock;
                }
            }
        }
    };

    // Pass 1: strictly collect target-language senses first (never pollute Chinese choices with English stubs!)
    if (preferZh) {
        collectFromSenseList(entry.senses, true);
        for (const auto& blk : entry.dictBlocks) {
            if (out.size() >= maxCount) break;
            collectFromSenseList(blk.senses, true);
        }
        // Only fall back to English glosses if ZERO target-language glosses exist
        if (out.empty()) {
            collectFromSenseList(entry.enSenses, false);
            collectFromSenseList(entry.senses, false);
            for (const auto& blk : entry.dictBlocks) {
                if (out.size() >= maxCount) break;
                collectFromSenseList(blk.enSenses, false);
            }
        }
    } else {
        collectFromSenseList(entry.enSenses, false);
        collectFromSenseList(entry.senses, false);
        for (const auto& blk : entry.dictBlocks) {
            if (out.size() >= maxCount) break;
            collectFromSenseList(blk.enSenses, false);
            collectFromSenseList(blk.senses, false);
        }
        if (out.empty()) {
            collectFromSenseList(entry.senses, true);
            for (const auto& blk : entry.dictBlocks) {
                if (out.size() >= maxCount) break;
                collectFromSenseList(blk.senses, true);
            }
        }
    }
    // Pass 2: if fullSections contain rich definitions not already covered in concise `senses`
    // (e.g. macOS DictionaryServices or multi-POS rich MDX entries), extract primary definition lines too.
    auto collectFromFullSections = [&](const std::vector<DictRichSection>& secs) {
        for (const auto& sec : secs) {
            if (out.size() >= maxCount) break;
            if (sec.isAppendix) continue;
            if (sec.heading == "PHRASES" || sec.heading == "PHRASAL VERBS" || sec.heading == "DERIVATIVES" ||
                sec.heading == "ORIGIN" || sec.heading == "USAGE" || sec.heading == "WORD LINKS") {
                continue;
            }
            for (const auto& ln : sec.lines) {
                if (out.size() >= maxCount) break;
                if (ln.empty() || ln.front() == '(') continue;
                if (ln.rfind("\xE2\x96\xB8 ", 0) == 0 || ln.rfind("\xE2\x80\xA2 ", 0) == 0) continue;
                std::string head = ln;
                size_t midDot = head.find("  \xC2\xB7  ");
                if (midDot != std::string::npos) head.resize(midDot);
                pushCandidate(sec.heading, head);
            }
        }
    };
    for (const auto& blk : entry.dictBlocks) {
        if (out.size() >= maxCount) break;
        collectFromFullSections(blk.fullSections);
    }
    return out;
}

std::string formatChosenSenseMeaning(const SenseCandidate& sense) {
    const std::string pos = normalizeDisplayPosTag(sense.pos);
    if (pos.empty()) return sense.gloss;
    if (sense.gloss.empty()) return pos;
    return pos + " " + sense.gloss;
}

std::string buildGeminiHoverDecisionPayloadJson(const std::string& model,
                                                const HoverDecisionInput& in) {
    JsonValue payload = JsonValue::object();
    payload["model"] = cleanModelId(model);

    const std::string textBlock = buildDecisionContextText(in);
    if (in.jpegImage && !in.jpegImage->empty()) {
        JsonValue arr = JsonValue::array();
        JsonValue tObj = JsonValue::object();
        tObj["type"] = "text";
        tObj["text"] = textBlock;
        arr.push_back(std::move(tObj));

        JsonValue imgObj = JsonValue::object();
        imgObj["type"] = "image";
        imgObj["data"] = base64Encode(in.jpegImage->data(), in.jpegImage->size());
        imgObj["mime_type"] = "image/jpeg";
        arr.push_back(std::move(imgObj));
        payload["input"] = std::move(arr);
    } else {
        payload["input"] = textBlock;
    }

    JsonValue qs = JsonValue::object();

    if (in.senses.size() >= 2) {
        JsonValue senseQ = JsonValue::object();
        senseQ["type"] = "choice";
        senseQ["instructions"] =
            "Select the single dictionary sense that best matches the target word in this exact context (or 'none' if none fit).";
        JsonValue criteria = JsonValue::object();
        for (const auto& sc : in.senses) {
            criteria[sc.id] = formatChosenSenseMeaning(sc);
        }
        criteria["none"] = "Completely unrelated to ALL listed senses (e.g., an unrelated proper noun, acronym, brand, idiom, or opposite meaning).";
        senseQ["criteria"] = std::move(criteria);
        qs["sense"] = std::move(senseQ);
    } else if (in.senses.size() == 1) {
        JsonValue fitQ = JsonValue::object();
        fitQ["type"] = "noul";
        fitQ["instructions"] = "Does the dictionary meaning \"" + formatChosenSenseMeaning(in.senses[0]) +
                               "\" accurately describe the target word in this exact context?";
        qs["sense_fits"] = std::move(fitQ);
    }

    {
        JsonValue q = JsonValue::object();
        q["type"] = "noul";
        q["instructions"] =
            "Is the target word genuinely inside a complete prose sentence, chat line, or statement "
            "(NOT a standalone UI button, menu item, tab, heading, icon, or isolated label)?";
        qs["in_sentence"] = std::move(q);
    }

    if (in.hasSentenceContext && !in.sentence.empty() && !in.targetLanguage.empty()) {
        JsonValue q = JsonValue::object();
        q["type"] = "noul";
        q["instructions"] = "Is the context excerpt already written primarily in " + in.targetLanguage + "?";
        qs["already_target_lang"] = std::move(q);
    }

    if (in.jpegImage && !in.jpegImage->empty()) {
        JsonValue q = JsonValue::object();
        q["type"] = "noul";
        q["instructions"] =
            "Does the target word \"" + in.word + "\" accurately match the exact characters visible inside the "
            "bottom-right red-framed close-up (not misread or missing diacritics/characters)?";
        qs["ocr_matches_pixels"] = std::move(q);
    }

    payload["questions"] = std::move(qs);
    return payload.dump();
}

bool parseGeminiHoverDecisionResponse(const std::string& body,
                                      size_t senseCount,
                                      HoverDecisionResult& out) {
    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) {
        out.error = "Invalid JSON response from Decisions API";
        return false;
    }

    if (root.get("usage").isObject()) {
        const auto& u = root.get("usage");
        out.inputTokens = u.get("total_input_tokens").asInt(u.get("total_tokens").asInt(0));
    }

    if (!root.get("answers").isObject()) {
        out.error = "Decisions API response missing answers";
        return false;
    }
    const auto& answers = root.get("answers");

    if (senseCount >= 2 && answers.has("sense") && answers.get("sense").isObject()) {
        const auto& sa = answers.get("sense");
        std::string choice = sa.get("choice").asString();
        double conf = std::clamp(sa.get("confidence").asDouble(0.0), 0.0, 1.0);
        int idx = parseSenseIndexId(choice, senseCount);
        if (idx >= 0) {
            out.chosenSenseIndex = idx;
            out.senseConfidence = conf;
        }
    } else if (senseCount == 1 && answers.has("sense_fits") && answers.get("sense_fits").isObject()) {
        const auto& sa = answers.get("sense_fits");
        double prob = std::clamp(sa.get("noul").asDouble(0.0), 0.0, 1.0);
        if (prob >= 0.5) {
            out.chosenSenseIndex = 0;
            out.senseConfidence = prob;
        }
    }

    readDecisionBoolAnswer(answers, "in_sentence",
                           out.hasInSentence, out.inSentence, out.inSentenceProb);
    readDecisionBoolAnswer(answers, "already_target_lang",
                           out.hasAlreadyTargetLang, out.alreadyTargetLang, out.alreadyTargetProb);
    readDecisionBoolAnswer(answers, "ocr_matches_pixels",
                           out.hasOcrMatchesPixels, out.ocrMatchesPixels, out.ocrMatchesProb);

    out.ok = true;
    return true;
}

std::string buildBailianHoverDecisionPayloadJson(const std::string& model,
                                                 const HoverDecisionInput& in) {
    // Bailian's `/compatible-mode/v1/systemone` (`decision-model`) uses the exact same `questions`
    // (`choice` / `noul`) & `answers` probability contract as Gemini Decisions, taking `"state"` instead of `"input"`.
    HoverDecisionInput textOnlyIn = in;
    textOnlyIn.jpegImage = nullptr;
    JsonValue gem;
    if (!JsonValue::parse(buildGeminiHoverDecisionPayloadJson(model, textOnlyIn), gem) || !gem.isObject()) {
        return "{}";
    }
    JsonValue payload = JsonValue::object();
    payload["model"] = cleanModelId(model);
    payload["state"] = buildDecisionContextText(in);
    payload["questions"] = gem.get("questions");
    return payload.dump();
}

bool parseBailianLogprobsDecisionResponse(const std::string& body,
                                          size_t senseCount,
                                          bool expectOcrToken,
                                          HoverDecisionResult& out) {
    JsonValue root;
    if (!JsonValue::parse(body, root) || !root.isObject()) return false;
    if (root.get("usage").isObject()) {
        const auto& u = root.get("usage");
        out.inputTokens = u.get("prompt_tokens").asInt(u.get("total_tokens").asInt(0));
    }
    const auto& choices = root.get("choices");
    if (!choices.isArray() || choices.asArray().empty() || !choices.asArray()[0].isObject()) return false;
    const auto& ch0 = choices.asArray()[0];
    const std::string content = trimAscii(stripThinkBlocks(ch0.get("message").get("content").asString()));
    if (content.empty()) return false;

    struct TokProb { std::string tok; double prob = 0.90; };
    std::vector<TokProb> toks;
    const auto& lpContent = ch0.get("logprobs").get("content");
    if (lpContent.isArray()) {
        for (const auto& item : lpContent.asArray()) {
            if (!item.isObject()) continue;
            std::string t = trimAscii(item.get("token").asString());
            if (t.empty()) continue;
            double lp = item.get("logprob").asDouble(-0.10536);
            double p = (lp <= -50.0) ? 0.0 : std::clamp(std::exp(lp), 0.0, 1.0);
            toks.push_back({ std::move(t), p });
        }
    }
    if (toks.empty()) {
        size_t pos = 0;
        while (pos < content.size()) {
            while (pos < content.size() && content[pos] <= ' ') ++pos;
            size_t end = pos;
            while (end < content.size() && content[end] > ' ') ++end;
            if (end > pos) toks.push_back({ content.substr(pos, end - pos), 0.90 });
            pos = end;
        }
    }
    if (toks.size() < 3) return false;

    // Token 0: 0-based sense index ("0".."9") or "N" when no sense fits
    if (senseCount > 0 && toks[0].tok != "N" && toks[0].tok != "n" && toks[0].tok != "-1") {
        char* endp = nullptr;
        long idx = std::strtol(toks[0].tok.c_str(), &endp, 10);
        if (endp && *endp == '\0' && idx >= 0 && static_cast<size_t>(idx) < senseCount) {
            out.chosenSenseIndex = static_cast<int>(idx);
            out.senseConfidence = std::clamp(toks[0].prob, 0.5, 1.0);
        }
    }

    auto readYN = [](const TokProb& tp, bool& outHas, bool& outVal, double& outProb) {
        if (tp.tok.empty()) return false;
        const char c = tp.tok[0];
        if (c != 'Y' && c != 'y' && c != 'N' && c != 'n') return false;
        outVal = (c == 'Y' || c == 'y');
        const double p = std::clamp(tp.prob, 0.5, 1.0);
        outProb = outVal ? p : (1.0 - p);
        outHas = true;
        return true;
    };

    if (!readYN(toks[1], out.hasInSentence, out.inSentence, out.inSentenceProb)) return false;
    if (!readYN(toks[2], out.hasAlreadyTargetLang, out.alreadyTargetLang, out.alreadyTargetProb)) return false;
    if (expectOcrToken && toks.size() >= 4) {
        readYN(toks[3], out.hasOcrMatchesPixels, out.ocrMatchesPixels, out.ocrMatchesProb);
    }
    out.ok = true;
    return true;
}

namespace {

HoverDecisionResult runBailianLogprobsDecision(const std::string& endpoint,
                                               const std::string& model,
                                               const std::string& apiKey,
                                               const HoverDecisionInput& in,
                                               int timeoutMs,
                                               const std::atomic<bool>* cancelFlag) {
    HoverDecisionResult res;
    const uint64_t t0 = platform::monotonicMs();
    const bool attachImg = (in.jpegImage && !in.jpegImage->empty() &&
                            endpointModelSupportsVision(endpoint, model));

    std::string sys =
        "Fast hover-dictionary classifier. Output ONLY 4 space-separated tokens: "
        "<SENSE> <IN_SENT> <SAME_LANG> <OCR_OK>\n"
        "- <SENSE>: 0-based matching sense index (0, 1, ...), or N if none fit.\n"
        "- <IN_SENT>: Y if target word sits in a grammatical sentence/clause, N if standalone UI label/button.\n"
        "- <SAME_LANG>: Y if context is already primarily in Target language, else N.\n"
        "- <OCR_OK>: Y if target word matches the red-framed screenshot characters, else N.";

    std::string usr = buildDecisionContextText(in);
    usr += "\nTarget language: " + in.targetLanguage;
    if (!in.senses.empty()) {
        usr += "\nCandidate senses:";
        for (size_t i = 0; i < in.senses.size(); ++i) {
            usr += "\n" + std::to_string(i) + ": " + formatChosenSenseMeaning(in.senses[i]);
        }
    }

    ChatCallRequest req;
    req.endpoint = endpoint;
    req.model = model;
    req.apiKey = apiKey;
    req.systemPrompt = std::move(sys);
    req.userText = std::move(usr);
    req.jpegImage = attachImg ? in.jpegImage : nullptr;
    req.maxTokens = 8;
    req.schema = AiJsonSchemaKind::None;
    req.imageDetail = attachImg ? "low" : nullptr;

    JsonValue payload = buildOpenAiCompatiblePayload(req, CloudConnectorKind::Bailian);
    payload["temperature"] = 0.0;
    payload["logprobs"] = true;
    payload["top_logprobs"] = 5;

    const std::string url = normalizeOpenAiChatUrl(endpoint);
    const int effTimeout = std::min(std::max(2500, timeoutMs), 8000);
    HttpResponse resp = httpPostJson(url, payload.dump(), apiKey, effTimeout, cancelFlag);
    res.elapsedMs = static_cast<double>(platform::monotonicMs() - t0);
    if (!resp.ok()) {
        res.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
        return res;
    }
    if (parseBailianLogprobsDecisionResponse(resp.body, in.senses.size(), attachImg, res)) {
        return res;
    }
    res.error = "Invalid Bailian logprobs classifier output";
    return res;
}

HoverDecisionResult runGenericClassifierDecision(const std::string& endpoint,
                                                 const std::string& model,
                                                 const std::string& apiKey,
                                                 const HoverDecisionInput& in,
                                                 int timeoutMs,
                                                 const std::atomic<bool>* cancelFlag) {
    HoverDecisionResult res;
    const uint64_t t0 = platform::monotonicMs();

    std::string sys =
        "You are a fast hover-dictionary sense & context classifier. Output ONLY raw TOON (no fences, no prose):\n"
        "sense_idx: <0-based index or -1>\n"
        "sense_conf: <0.0 to 1.0>\n"
        "in_sentence: <true or false>\n"
        "already_target_lang: <true or false>\n"
        "ocr_matches_pixels: <true or false>";

    ToonWriter uw;
    uw.setStrIfNonEmpty("word", in.word);
    uw.setStrIfNonEmpty("excerpt", in.sentence);
    const std::string screenCtxText = formatScreenContextForPrompt(in.screenCtx, in.nearbyUiTexts);
    if (!screenCtxText.empty()) {
        if (screenCtxText.find('\n') == std::string::npos) {
            uw.setStr("screen_context", screenCtxText);
        } else {
            std::vector<std::string> lines;
            for (size_t pos = 0; pos <= screenCtxText.size(); ) {
                const size_t nl = screenCtxText.find('\n', pos);
                std::string ln = trimAscii((nl == std::string::npos)
                    ? screenCtxText.substr(pos) : screenCtxText.substr(pos, nl - pos));
                if (!ln.empty()) lines.push_back(std::move(ln));
                if (nl == std::string::npos) break;
                pos = nl + 1;
            }
            uw.setStrArray("screen_context_lines", lines);
        }
    }
    uw.setStrIfNonEmpty("to", in.targetLanguage);
    if (!in.senses.empty()) {
        ToonMutArr arr = uw.addArray("senses");
        for (size_t i = 0; i < in.senses.size(); ++i) {
            ToonMutObj row = arr.addObj();
            row.setInt("idx", static_cast<int64_t>(i));
            row.setStr("def", formatChosenSenseMeaning(in.senses[i]));
        }
    }
    std::string usr = uw.encode(ToonDelimiter::Pipe);

    ChatCallRequest req;
    req.endpoint = endpoint;
    req.model = model;
    req.apiKey = apiKey;
    req.systemPrompt = std::move(sys);
    req.userText = std::move(usr);
    req.jpegImage = (in.jpegImage && !in.jpegImage->empty() && endpointModelSupportsVision(endpoint, model))
        ? in.jpegImage : nullptr;
    req.maxTokens = 160;
    req.timeoutMs = std::min(std::max(2500, timeoutMs), 8000);
    req.cancelFlag = cancelFlag;
    req.schema = AiJsonSchemaKind::Toon;
    req.imageDetail = req.jpegImage ? "low" : nullptr;

    ChatCallResponse cr = executeChatCompletion(req);
    res.elapsedMs = static_cast<double>(platform::monotonicMs() - t0);
    if (!cr.ok) {
        res.error = std::move(cr.error);
        return res;
    }

    ToonDoc doc;
    if (!ToonDoc::parseLlm(cr.assistantText, doc) || !doc.root().isObj()) {
        res.error = "Invalid classifier TOON";
        return res;
    }
    const ToonVal obj = doc.root();

    const int idx = static_cast<int>(obj.getInt("sense_idx", -1));
    if (idx >= 0 && static_cast<size_t>(idx) < in.senses.size()) {
        res.chosenSenseIndex = idx;
        res.senseConfidence = std::clamp(obj.getDouble("sense_conf", 0.8), 0.0, 1.0);
    }
    bool hasB = false;
    bool bVal = obj.getBool("in_sentence", false, &hasB);
    if (hasB) {
        res.hasInSentence = true;
        res.inSentence = bVal;
        res.inSentenceProb = res.inSentence ? 0.95 : 0.04;
    }
    bVal = obj.getBool("already_target_lang", false, &hasB);
    if (hasB) {
        res.hasAlreadyTargetLang = true;
        res.alreadyTargetLang = bVal;
        res.alreadyTargetProb = res.alreadyTargetLang ? 0.95 : 0.04;
    }
    if (in.jpegImage && !in.jpegImage->empty()) {
        bVal = obj.getBool("ocr_matches_pixels", true, &hasB);
        if (hasB) {
            res.hasOcrMatchesPixels = true;
            res.ocrMatchesPixels = bVal;
            res.ocrMatchesProb = res.ocrMatchesPixels ? 0.90 : 0.10;
        }
    }
    res.ok = true;
    return res;
}

} // namespace

HoverDecisionResult runHoverDecision(const std::string& endpoint,
                                     const std::string& model,
                                     const std::string& apiKey,
                                     const HoverDecisionInput& in,
                                     int timeoutMs,
                                     const std::atomic<bool>* cancelFlag) {
    HoverDecisionResult res;
    if (trimAscii(endpoint).empty() || trimAscii(model).empty()) {
        res.error = "Decision model not configured";
        return res;
    }
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        res.error = "Cancelled";
        return res;
    }

    if (isBailianDecisionsTarget(endpoint, model)) {
        const uint64_t t0 = platform::monotonicMs();
        const std::string url = buildBailianDecisionsUrl(endpoint);
        const std::string bodyJson = buildBailianHoverDecisionPayloadJson(model, in);
        const int effTimeout = std::min(std::max(2500, timeoutMs), 8000);
        HttpResponse resp = httpPostJson(url, bodyJson, apiKey, effTimeout, cancelFlag);
        res.elapsedMs = static_cast<double>(platform::monotonicMs() - t0);
        if (!resp.ok()) {
            res.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
            return res;
        }
        parseGeminiHoverDecisionResponse(resp.body, in.senses.size(), res);
        return res;
    }

    if (detectCloudConnector(endpoint) == CloudConnectorKind::Bailian) {
        HoverDecisionResult lpRes = runBailianLogprobsDecision(endpoint, model, apiKey, in, timeoutMs, cancelFlag);
        if (lpRes.ok || isFatalSameEndpointError(lpRes.error) ||
            (cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
            return lpRes;
        }
        return runGenericClassifierDecision(endpoint, model, apiKey, in, timeoutMs, cancelFlag);
    }

    if (!isGeminiDecisionsTarget(endpoint, model)) {
        return runGenericClassifierDecision(endpoint, model, apiKey, in, timeoutMs, cancelFlag);
    }

    const uint64_t t0 = platform::monotonicMs();
    const std::string url = buildGeminiDecisionsUrl(endpoint);
    const std::string bodyJson = buildGeminiHoverDecisionPayloadJson(model, in);
    const std::string extraHdrs = apiKey.empty() ? std::string{} : ("x-goog-api-key: " + apiKey + "\r\n");
    const int effTimeout = std::min(std::max(2500, timeoutMs), 8000);

    HttpResponse resp = httpPostJson(url, bodyJson, "", effTimeout, cancelFlag, extraHdrs);
    res.elapsedMs = static_cast<double>(platform::monotonicMs() - t0);

    if (!resp.ok()) {
        res.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
        return res;
    }
    parseGeminiHoverDecisionResponse(resp.body, in.senses.size(), res);
    return res;
}

bool testDecisionConnection(const std::string& endpoint,
                            const std::string& model,
                            const std::string& apiKey,
                            std::string& outMessage,
                            const std::atomic<bool>* cancelFlag,
                            int timeoutMs) {
    if (isBailianDecisionsTarget(endpoint, model)) {
        const uint64_t t0 = platform::monotonicMs();
        JsonValue q = JsonValue::object();
        q["type"] = "noul";
        q["instructions"] = "Is this a ping?";
        JsonValue qs = JsonValue::object();
        qs["ping"] = std::move(q);
        JsonValue payload = JsonValue::object();
        payload["model"] = cleanModelId(model);
        payload["state"] = "ping";
        payload["questions"] = std::move(qs);
        HttpResponse resp = httpPostJson(buildBailianDecisionsUrl(endpoint), payload.dump(),
                                         apiKey, std::max(3000, timeoutMs), cancelFlag);
        int ms = static_cast<int>(platform::monotonicMs() - t0);
        if (resp.ok()) {
            outMessage = "Connected (" + std::to_string(ms) + " ms)";
            return true;
        }
        outMessage = "Failed: " + (!resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body));
        return false;
    }
    if (!isGeminiDecisionsTarget(endpoint, model)) {
        return AiClient::testConnection(endpoint, model, apiKey, outMessage, cancelFlag, timeoutMs);
    }
    const uint64_t t0 = platform::monotonicMs();
    JsonValue q = JsonValue::object();
    q["type"] = "noul";
    q["instructions"] = "Is this a ping?";
    JsonValue qs = JsonValue::object();
    qs["ping"] = std::move(q);
    JsonValue payload = JsonValue::object();
    payload["model"] = cleanModelId(model);
    payload["input"] = "ping";
    payload["questions"] = std::move(qs);

    const std::string url = buildGeminiDecisionsUrl(endpoint);
    const std::string extraHdrs = apiKey.empty() ? std::string{} : ("x-goog-api-key: " + apiKey + "\r\n");
    HttpResponse resp = httpPostJson(url, payload.dump(), "", std::max(3000, timeoutMs), cancelFlag, extraHdrs);
    int ms = static_cast<int>(platform::monotonicMs() - t0);
    if (resp.ok()) {
        outMessage = "Connected (" + std::to_string(ms) + " ms)";
        return true;
    }
    outMessage = "Failed: " + (!resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body));
    return false;
}

} // namespace hoverdict
