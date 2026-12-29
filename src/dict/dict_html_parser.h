#pragma once

#include "common/types.h"
#include <string>

namespace hoverdict {

// Decodes HTML character references (named entities like &amp;, &nbsp;, &rsquo;, &mdash;, &bull;,
// decimal &#39;, and hexadecimal &#x27; / &#x2019;) into clean UTF-8.
std::string decodeHtmlEntitiesUtf8(const std::string& htmlText);

// Generalized structural HTML / XDXF offline dictionary parser shared by MDict (.mdx) and
// HTML/XDXF StarDict (.ifo) readers.
// Extracts cased headword, US/UK accent-aware IPA phonetic, header level/exam tags, inflection lemma,
// POS-grouped structured senses, ▸ examples, • sub-senses/patterns/relations, and collapsible appendices
// into HoverDict's native DictEntry / DictSourceBlock AST without external CSS or WebViews.
bool parseRichDictHtml(const std::string& queriedKey,
                       const std::string& indexHeadword,
                       const std::string& dictTitle,
                       const std::string& rawMarkup,
                       const std::string& accent,
                       DictEntry& outEntry);

} // namespace hoverdict
