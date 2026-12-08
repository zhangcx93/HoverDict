#pragma once

#include "ai/ai_client.h"
#include "common/types.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict::ai_detail {

// Highlight & Unicode text matching primitives (highlight_matcher.cpp)
void trimHighlightSpanBounds(const std::string& s, size_t& start, size_t& end);
bool isLemmaOfToken(const std::string& candidateBase, const std::string& surfaceToken);
bool tokenHasCjkOrKana(const std::string& s);
bool isFlexibleSeparatorCp(uint32_t cp);
size_t countWordTokens(const std::string& s);
size_t countMeaningfulCps(const std::string& s);

bool findWordSpanUnicode(const std::string& haystack,
                         const std::string& needle,
                         bool wholeWord,
                         size_t& outStart,
                         size_t& outLen,
                         double preferredRelPos = -1.0);
bool containsWholeWordUnicode(const std::string& sentence, const std::string& word);
bool findFlexibleSpanInText(const std::string& haystack,
                            const std::string& needle,
                            double preferredRelPos,
                            TextSpan& outSpan);
std::string wrapWordWithBrackets(const std::string& sentence,
                                 const std::string& word,
                                 double preferredRelPos = -1.0);

// Highlight reconciliation & gloss extraction (highlight_reconcile.cpp)
std::string buildCompactNormalizedKey(const std::string& s, bool stripCjkMod = true);
void reconcileTranslationHighlight(HighlightedText& trans,
                                   const std::string& hlField,
                                   const std::string& contextMeaning,
                                   const std::string& sourceWord,
                                   double srcRelPos);

// LLM protocol & prompt helpers (ai_protocol.cpp)
std::string stripThinkBlocks(std::string s);
double computeOcrWordRelPos(const OcrHit& hit);
bool callChatCompletion(const std::string& endpoint,
                        const std::string& model,
                        const std::string& apiKey,
                        const std::string& systemPrompt,
                        const std::string& userText,
                        const std::vector<uint8_t>* jpegImage,
                        int maxTokens,
                        int timeoutMs,
                        const std::atomic<bool>* cancelFlag,
                        std::string& outAssistantText,
                        std::string& outError,
                        bool requireJson = true);
std::string buildPromptExamplesForHover(const std::string& targetLang);
std::string buildPromptExampleJson(const std::string& targetLang);
std::string buildSourceHintLine(const AppConfig& cfg);
bool inputLooksLikeSentence(const std::string& trimmed);
std::string pickAlternateTargetForSameLangInput(const AppConfig& cfg, const std::string& targetLang);
bool inputProbablyMatchesTargetLang(const std::string& text, const std::string& targetLang);

} // namespace hoverdict::ai_detail
