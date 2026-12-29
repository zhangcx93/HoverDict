#pragma once

#include <string>
#include <unordered_set>
#include <vector>

namespace hoverdict {
namespace dict_html {

struct HtmlNode {
    std::string tag;       // Lowercase tag name; empty for text node
    std::string cls;       // Space-padded lowercase classes: " od-s foo "
    std::string href;
    std::string dataLayer;
    std::string text;      // Decoded UTF-8 text (text nodes only)
    std::vector<int> children;

    bool isText() const { return tag.empty(); }
    bool hasClass(const char* c) const {
        if (cls.empty()) return false;
        std::string needle = std::string(" ") + c + " ";
        return cls.find(needle) != std::string::npos;
    }
    bool hasClassSubstr(const char* sub) const {
        return !cls.empty() && cls.find(sub) != std::string::npos;
    }
};

std::unordered_set<std::string> scanInlineHiddenClasses(const std::string& html);
bool isBlockHtmlTag(const std::string& t);
std::vector<HtmlNode> buildHtmlArena(const std::string& html,
                                     const std::unordered_set<std::string>& hiddenClasses);
bool needsSiblingElementSpace(const std::string& left, const std::string& right);
std::string collectCleanInlineText(const std::vector<HtmlNode>& arena, int idx);
std::string extractAccentIpaFromNode(const std::vector<HtmlNode>& arena, int idx, const std::string& accent);
std::string normalizeStandardPosBadge(const std::string& rawPos);
std::string extractEntryLinkTarget(const std::string& href);

} // namespace dict_html
} // namespace hoverdict
