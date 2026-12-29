#pragma once
#include <string>
#include <string_view>

namespace blast {
struct SummaryMarkdown {
    std::string text, markup;
};

// The markup contains only Pango styles and displays exactly the selectable text.
SummaryMarkdown renderSummaryMarkdown(std::string_view markdown);
} // namespace blast
