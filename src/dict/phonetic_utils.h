#pragma once

#include "common/types.h"

#include <functional>
#include <string>

namespace hoverdict {

// Converts numbered Hanyu Pinyin (e.g. "shen2 jing1 wang3 luo4", "nu:3", "lu:e4", "yi1 xia4 r5")
// into standard Unicode tone-marked Pinyin ("shén jīng wǎng luò", "nǚ", "lüè", "yī xiàr").
// Returns empty string for CC-CEDICT unknown-pronunciation markers like "xx5".
// When `chineseContext` is false, non-Pinyin tokens such as "CO2", "H2O", "MP3", "iGluSnFR3"
// are strictly preserved untouched.
std::string convertNumberedPinyinToToneMarks(const std::string& input, bool chineseContext = false);

// Converts inline CC-CEDICT bracketed pinyin spans inside definitions, e.g.
// "CL:趟[tang4],次[ci4]" -> "CL:趟[tàng],次[cì]", while leaving non-pinyin brackets
// like "[计]" or "[医]" untouched.
std::string convertInlineBracketedPinyin(const std::string& text);

// Returns true if `phonetic` is empty, whitespace-only, a placeholder ("N/A", "xx5"),
// or an incomplete suffix stub (e.g. ECDICT "-tiv" for a non-suffix headword).
bool isMissingOrStubPhonetic(const std::string& phonetic, const std::string& headword = "");
bool hasPinyinUniqueToneMark(const std::string& s);
bool looksLikeChinesePinyinForNonChineseWord(const std::string& word, const std::string& phonetic);
bool isCrossScriptInvalidLemma(const std::string& word, const std::string& lemma);
bool isPureInflectionStubEntry(const DictEntry& entry);
bool isChineseHeadwordDictSource(const std::string& source, const std::string& phonetic = "");
// Strips Chinese-only dictionary matches (e.g. CC-CEDICT Pinyin entries) when surrounding context, AI reading,
// or AI-detected source language is Japanese or Korean, preserving any installed Japanese/Korean dictionary blocks.
bool stripMismatchedChineseDictForContext(DictEntry& dict,
                                          const std::string& contextSentence,
                                          const std::string& aiPhonetic = "",
                                          const std::string& aiSourceLang = "");

// Normalizes a raw phonetic string (from offline dictionary or LLM) for storage in DictEntry::phonetic:
// - Rejects missing/stub/garbage/multiline/overlong values.
// - Strips redundant outer delimiters (/.../, [...]) while preserving mixed readings like "にほんご /ɲihoŋɡo/".
// - Converts numbered Pinyin to proper Unicode tone-marked Pinyin.
// - Normalizes ECDICT IPA quirks (Cyrillic 'ә' -> 'ə', ASCII stress/length markers in IPA).
std::string normalizePhoneticForWord(const std::string& word, const std::string& rawPhonetic);

// Formats a phonetic string for UI rendering:
// - Chinese Pinyin -> bare tone-marked Pinyin without IPA slashes (e.g. "shén jīng wǎng luò").
// - Japanese / mixed kana+IPA readings -> clean bare / mixed notation (e.g. "にほんご /ɲihoŋɡo/").
// - IPA (English & other languages) -> wrapped in single slashes (e.g. "/ɪˈfemərəl/", "/alɡoɾitmaˈlaɾɯ/").
std::string formatPhoneticForDisplay(const std::string& word, const std::string& phonetic);

// Merges LLM-provided dictionary gap fields (phonetic, lemma, concise dictDef) into `dict`
// without overwriting valid existing offline dictionary data.
// If `dictLookup` is provided and `dict` lacks senses while `ai.lemma` is non-empty, also attempts
// to enrich `dict` from local dictionaries via `ai.lemma`.
// Returns true if any field of `dict` was updated.
bool applyAiDictionaryGaps(DictEntry& dict,
                           const AiExplainResult& ai,
                           const std::string& targetLang,
                           const std::function<DictEntry(const std::string&)>& dictLookup = nullptr);

} // namespace hoverdict
