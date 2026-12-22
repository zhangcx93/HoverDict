#pragma once

#include "common/types.h"
#include "ocr/cjk_glyph_matcher.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace hoverdict {

// Parses `[[highlighted]]` markers (and `**highlighted**` fallback) into clean UTF-8 text + byte spans.
HighlightedText parseHighlightMarkers(const std::string& markedText);

// Highlights occurrences of `word` inside plain sentence text (case-insensitive whole-word match).
// When `preferredRelPos` is in [0, 1] and `word` appears multiple times, picks the occurrence closest to that position.
HighlightedText highlightWordInSentence(const std::string& sentence,
                                        const std::string& word,
                                        double preferredRelPos = -1.0);

// Resolves raw (source substring, translation substring) pairs into validated bidirectional UTF-8 byte-span alignments.
std::vector<WordAlignment> resolveWordAlignments(
    const HighlightedText& sentence,
    const HighlightedText& translation,
    const std::vector<std::pair<std::string, std::string>>& rawPairs,
    bool preferPhase1Highlight = true);

// When `translation.highlights` is empty (e.g. Phase-1 omitted translation [[...]] markers),
// backfills it from the resolved alignment covering `sentence.highlights[0]`. Returns true if filled.
bool backfillTranslationHighlightFromAlignments(
    const HighlightedText& sentence,
    HighlightedText& translation,
    const std::vector<WordAlignment>& alignments,
    std::string* ioContextMeaning = nullptr);

// Strips <think>...</think> and ```json ... ``` fences and extracts the outermost JSON object string.
std::string extractJsonFromLlmOutput(const std::string& llmText);

// Sanitizes a model-returned target word (strips stray [[...]] markers, outer quotes/punctuation,
// and rejects multiline or full-sentence hallucinations). Returns empty string if invalid.
std::string sanitizeAiWord(const std::string& rawWord);

// Decides whether the bigger model's `aiWord` should replace the initial fast-OCR word & dictionary entry.
bool shouldReplaceOcrWordWithAiWord(const std::string& ocrWord,
                                    const DictEntry& initialDict,
                                    const std::string& aiWord,
                                    const std::string& aiSentence = "",
                                    bool fromDirectText = false);

// Strict guard for LLM-flagged spelling typos (e.g. "Juestic" -> "justice", "homeostacis" -> "homeostasis").
// Only returns true when the input token is missing from all offline dictionaries, the corrected word
// is a real dictionary entry, the token is not a code/numeric/mixed-case identifier, and edit distance is tight.
bool isValidSpellingTypoCorrection(const std::string& ocrWord,
                                   const DictEntry& initialDict,
                                   const std::string& typoOf,
                                   const std::string& correctedWord,
                                   const DictEntry& correctedDict);

struct TypoResolutionResult {
    bool applied = false;          // True when a high-confidence spelling typo was validated and applied
    bool rejectedForInput = false; // True when AI claimed inputWord was a typo, but validation rejected it
    std::string originalTypo;      // Original misspelled surface token (e.g. "homeostacis", "Juestic")
    std::string correctedWord;     // Validated canonical dictionary headword (e.g. "homeostasis", "justice")
    DictEntry correctedDict;       // Looked-up & gap-filled dictionary entry with typoOriginal populated
};

// Formal high-confidence spelling typo resolver shared by both Hover pickup and Main UI search.
// Validates AI's `typoOf` -> `word` claim, loads & gap-fills `correctedDict` (setting `typoOriginal`),
// optionally rewrites any stray misspelling out of AI-generated example sentences (`rewriteGeneratedSentence`),
// and clears/reverts rejected typo claims on `ioAi`.
TypoResolutionResult resolveSpellingTypoCorrection(
    const std::string& inputWord,
    const DictEntry* initialDict,
    AiExplainResult& ioAi,
    const std::string& targetLanguage,
    const std::function<DictEntry(const std::string&)>& dictLookup,
    bool rewriteGeneratedSentence = false);

// Returns true when `sentence` is already written in `targetLang` (or `translation` merely echoes it),
// so redundant same-language sentence translation should be omitted while keeping the original sentence.
bool sentenceMatchesTargetLanguage(const std::string& sentence,
                                   const std::string& targetLang,
                                   const std::string& translation = "");

// Returns true when `translationPlain` is untranslated or partially code-switched with leaked source-language
// script/grammar (e.g. Japanese kana like "猫が「兽医来了，是注射」だと察した。" or Korean Hangul inside a Chinese
// translation, CJK characters inside an English translation, or untranslated source prose).
bool translationHasUntranslatedSourceLeak(const std::string& sourcePlain,
                                          const std::string& translationPlain,
                                          const std::string& targetLang);

// Returns false for known text-only cloud endpoints (such as api.deepseek.com) so vision crops
// are skipped cleanly instead of triggering HTTP 400 image rejections.
bool endpointSupportsVision(const std::string& endpoint);

// Returns false when the endpoint/model pair is known to be text-only (either a text-only endpoint
// or a local/Ollama model whose capabilities or prior rejection confirmed no vision support).
bool endpointModelSupportsVision(const std::string& endpoint, const std::string& model);

// Returns true when Ollama /api/show explicitly reported "audio" capability for `endpoint` + `model`.
bool endpointModelSupportsOllamaAudio(const std::string& endpoint, const std::string& model);

// Queries Ollama /api/show once (cached per endpoint|model) to populate vision & thinking capabilities.
// Safe no-op for non-Ollama endpoints.
void probeOllamaModelCapabilities(const std::string& endpoint,
                                  const std::string& model,
                                  const std::string& apiKey = "",
                                  const std::atomic<bool>* cancelFlag = nullptr);

// Decides whether a Cloud API hover lookup needs a screenshot attached.
// Returns false (fast text-only path) only when OCR confidently recognized a dictionary word
// inside a clean prose sentence in a normal app window; returns true for UI labels, games,
// desktop/taskbar, OCR misses, unknown/garbled words, or provisional CJK single characters.
bool shouldAttachVisionForCloudLookup(const OcrHit& hit,
                                      bool offlineDictFound,
                                      const ScreenContext& ctx);

// Formats OS window/app/desktop context and nearby OCR UI labels into concise prompt metadata.
std::string formatScreenContextForPrompt(const ScreenContext* screenCtx,
                                         const std::vector<std::string>& nearbyUiTexts);

// Parses structured JSON output from an AI model into AiExplainResult.
bool parseAiExplainJson(const std::string& rawLlm,
                        const OcrHit& ocrHit,
                        AiExplainResult& out);

// Runs the local CJK pixel-stroke DEF/HOG matcher when appropriate (VisionFallback or provisional CJK char)
// and populates `hit.visualGlyphHint` / `hit.ocrContradictedByGlyphMatch` only on high-precision strong matches.
void attachCjkPixelGlyphHint(const CjkGlyphMatcher* matcher,
                             const std::function<DictEntry(const std::string&)>& dictLookup,
                             const AppConfig& cfg,
                             const CapturedImage& img,
                             OcrHit& hit,
                             CjkGlyphMatch& outMatch);

// Post-VLM look-alike guard: when the local pixel-stroke matcher found an overwhelming CJK winner
// (score >= 0.80, margin >= 0.055) that exists in the offline dictionary, and the VLM slipped into a
// visually similar look-alike (single char or compound containing a look-alike char lagging by >= 0.055),
// runs one fast confirmation pass locked to the pixel-verified character so headword & explanation align.
void refineVlmLookAlikeWithGlyphMatcher(const CjkGlyphMatcher* matcher,
                                        const std::function<DictEntry(const std::string&)>& dictLookup,
                                        const AppConfig& cfg,
                                        const CapturedImage& img,
                                        const OcrHit& baseHit,
                                        const CjkGlyphMatch& cjkMatch,
                                        const std::atomic<bool>* cancelFlag,
                                        AiExplainResult& aiRes);

// Returns true only when the active AI provider is actually configured and usable
// (prevents unconfigured Built-in Local defaults with empty modelPath from firing doomed
// localhost requests or popping up "cannot connect" errors before the user sets up AI).
bool isAiEffectivelyConfigured(const AppConfig& cfg);

class AiClient {
public:
    // Executes contextual word explanation + optional full-sentence extraction & highlighted translation
    // according to `cfg.ai.effectiveProvider()` (built-in local, external local, or cloud API).
    // When `initialDict` is supplied, prompts the model to fill only missing dictionary fields (phonetic/lemma/dict_def).
    static AiExplainResult explainAndTranslate(const AppConfig& cfg,
                                               const OcrHit& ocrHit,
                                               const std::vector<uint8_t>& markedRoiJpeg,
                                               const std::atomic<bool>* cancelFlag = nullptr,
                                               const ScreenContext* screenCtx = nullptr,
                                               const DictEntry* initialDict = nullptr,
                                               bool deferAlignments = true,
                                               const std::function<void(AiExplainResult)>& onPartialResult = nullptr);

    // Translates or explains free-form typed text (single word or full sentence) from the Main UI.
    static AiExplainResult explainOrTranslateText(const AppConfig& cfg,
                                                  const std::string& inputText,
                                                  const std::atomic<bool>* cancelFlag = nullptr,
                                                  const DictEntry* initialDict = nullptr);

    // Phase-2 focused text-only bidirectional word alignment pass (temperature=0, no image),
    // universal across all language pairs.
    static bool alignSentencePair(const AppConfig& cfg,
                                  const HighlightedText& sentence,
                                  const HighlightedText& translation,
                                  std::vector<WordAlignment>& outAlignments,
                                  const std::atomic<bool>* cancelFlag = nullptr);

    // Quick connection test for Settings dialog (cooperatively cancellable).
    static bool testConnection(const std::string& endpoint,
                               const std::string& model,
                               const std::string& apiKey,
                               std::string& outMessage,
                               const std::atomic<bool>* cancelFlag = nullptr,
                               int timeoutMs = 0);

    struct ParagraphTranslateResult {
        bool ok = false;
        bool visionRejected = false;
        std::string translation;
        std::string providerLabel;
        std::string errorMessage;
        double elapsedMs = 0.0;
    };
    using TextStreamCallback = std::function<void(const std::string& deltaUtf8)>;

    // Computes a concise provider label for paragraph translation UI before streaming begins.
    static std::string describeParagraphProvider(const AppConfig& cfg, bool useSplitTranslator);

    // Streams full-paragraph translation directly from a cropped screenshot region (VLM) or
    // OCR text fallback (text-only / split MT), outputting ONLY the translation without original text.
    static ParagraphTranslateResult translateParagraphStream(const AppConfig& cfg,
                                                             const std::vector<uint8_t>& regionJpeg,
                                                             const std::string& ocrTextFallback,
                                                             const ScreenContext* screenCtx,
                                                             TextStreamCallback onDelta,
                                                             const std::atomic<bool>* cancelFlag = nullptr,
                                                             bool highDetailImage = false);
};

} // namespace hoverdict
