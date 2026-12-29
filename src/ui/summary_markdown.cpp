#include "summary_markdown.hpp"
#include "irc_format.hpp"
#include <charconv>
#include <glib.h>
#include <libxml/HTMLparser.h>
#include <limits>
#include <md4c.h>
#include <memory>
#include <vector>

namespace blast {
namespace {
void appendLiteral(SummaryMarkdown &out, std::string_view text) {
    out.text.append(text);
    for (auto cr = text.find('\r'); cr != text.npos; cr = text.find('\r')) {
        irc_detail::appendEscaped(out.markup, text.substr(0, cr));
        out.markup += "&#13;";
        text.remove_prefix(cr + 1);
    }
    irc_detail::appendEscaped(out.markup, text);
}

gunichar decodeEntity(std::string_view entity) {
    entity.remove_prefix(1);
    entity.remove_suffix(1);
    if (entity.front() != '#') {
        if (entity == "apos")
            return '\'';
        xmlChar name[49]{};
        entity.copy(reinterpret_cast<char *>(name), sizeof name - 1);
        const auto *entry = htmlEntityLookup(name);
        return entry ? entry->value : 0;
    }
    entity.remove_prefix(1);
    const bool hex = entity.front() == 'x' || entity.front() == 'X';
    if (hex)
        entity.remove_prefix(1);
    gunichar value = 0;
    const auto end = entity.data() + entity.size();
    const auto [stop, error] = std::from_chars(entity.data(), end, value, hex ? 16 : 10);
    return error == std::errc{} && stop == end && value && g_unichar_validate(value) ? value
                                                                                     : 0xfffd;
}

struct Renderer {
    struct List {
        bool tight, ordered;
        unsigned next;
    };
    struct Prefix {
        bool quote;
        std::string marker;
        size_t width;
    };
    SummaryMarkdown out;
    std::vector<List> lists;
    std::vector<Prefix> prefixes;
    unsigned gap = 0, trailing = 0, imageDepth = 0;

    void separate(unsigned lines) { gap = std::max(gap, lines); }
    void newlines(unsigned lines) {
        out.text.append(lines, '\n');
        out.markup.append(lines, '\n');
        trailing += lines;
    }
    void line() {
        if (!out.text.empty() && gap > trailing)
            newlines(gap - trailing);
        gap = 0;
        if (!out.text.empty() && !trailing)
            return;
        trailing = 0;
        for (auto &prefix : prefixes) {
            if (prefix.quote)
                appendLiteral(out, "│ ");
            else if (!prefix.marker.empty()) {
                appendLiteral(out, prefix.marker);
                prefix.marker.clear();
            } else {
                out.text.append(prefix.width, ' ');
                out.markup.append(prefix.width, ' ');
            }
        }
    }
    void write(std::string_view text) {
        while (!text.empty()) {
            line();
            const auto nl = text.find('\n');
            appendLiteral(out, text.substr(0, nl));
            if (nl == text.npos)
                break;
            newlines(1);
            text.remove_prefix(nl + 1);
        }
    }
    void startBlock() {
        if (prefixes.empty() || prefixes.back().marker.empty())
            separate(1);
    }
    void endVerbatim() {
        if (!out.markup.empty() && out.markup.back() == '\n') {
            out.text.pop_back();
            out.markup.pop_back();
            --trailing;
        }
    }

    void enter(MD_BLOCKTYPE type, void *detail) {
        switch (type) {
        case MD_BLOCK_QUOTE:
            startBlock();
            prefixes.push_back({true, {}, 0});
            break;
        case MD_BLOCK_UL:
            lists.push_back({static_cast<MD_BLOCK_UL_DETAIL *>(detail)->is_tight != 0, false, 0});
            break;
        case MD_BLOCK_OL: {
            const auto &list = *static_cast<MD_BLOCK_OL_DETAIL *>(detail);
            lists.push_back({list.is_tight != 0, true, list.start});
            break;
        }
        case MD_BLOCK_LI: {
            if (!prefixes.empty() && !prefixes.back().marker.empty())
                line();
            separate(1);
            auto &list = lists.back();
            auto marker = list.ordered ? std::to_string(list.next++) + ". " : "• ";
            const auto width = list.ordered ? marker.size() : 2;
            prefixes.push_back({false, std::move(marker), width});
            break;
        }
        case MD_BLOCK_H: {
            startBlock();
            line();
            const auto level = static_cast<MD_BLOCK_H_DETAIL *>(detail)->level;
            out.markup += level == 1   ? "<span size=\"x-large\" weight=\"bold\">"
                          : level == 2 ? "<span size=\"large\" weight=\"bold\">"
                                       : "<span weight=\"bold\">";
            break;
        }
        case MD_BLOCK_CODE:
            startBlock();
            line();
            out.markup += "<tt>";
            break;
        case MD_BLOCK_HR:
            startBlock();
            write("────────");
            break;
        case MD_BLOCK_HTML:
        case MD_BLOCK_P:
            startBlock();
            break;
        default:
            break;
        }
    }
    void leave(MD_BLOCKTYPE type) {
        switch (type) {
        case MD_BLOCK_QUOTE:
            prefixes.pop_back();
            break;
        case MD_BLOCK_UL:
        case MD_BLOCK_OL:
            lists.pop_back();
            if (!lists.empty())
                return;
            break;
        case MD_BLOCK_LI:
            if (!prefixes.back().marker.empty())
                line();
            prefixes.pop_back();
            separate(lists.back().tight ? 1 : 2);
            return;
        case MD_BLOCK_H:
            out.markup += "</span>";
            break;
        case MD_BLOCK_CODE:
            endVerbatim();
            out.markup += "</tt>";
            break;
        case MD_BLOCK_HTML:
            endVerbatim();
            break;
        case MD_BLOCK_HR:
        case MD_BLOCK_P:
            break;
        default:
            return;
        }
        separate(2);
    }
    void span(MD_SPANTYPE type, bool opening) {
        if (type == MD_SPAN_IMG) {
            if (opening)
                ++imageDepth;
            else
                --imageDepth;
            return;
        }
        if (imageDepth)
            return;
        const char *tag;
        switch (type) {
        case MD_SPAN_EM:
            tag = opening ? "<i>" : "</i>";
            break;
        case MD_SPAN_STRONG:
            tag = opening ? "<b>" : "</b>";
            break;
        case MD_SPAN_A:
            tag = opening ? "<u>" : "</u>";
            break;
        case MD_SPAN_CODE:
            tag = opening ? "<tt>" : "</tt>";
            break;
        case MD_SPAN_DEL:
            tag = opening ? "<s>" : "</s>";
            break;
        default:
            return;
        }
        if (opening)
            line();
        out.markup += tag;
    }
    void text(MD_TEXTTYPE type, std::string_view value) {
        switch (type) {
        case MD_TEXT_SOFTBR:
            write(" ");
            break;
        case MD_TEXT_BR:
            write("\n");
            break;
        case MD_TEXT_NULLCHAR:
            write("�");
            break;
        case MD_TEXT_ENTITY:
            if (const auto scalar = decodeEntity(value)) {
                char utf8[6];
                write({utf8, static_cast<size_t>(g_unichar_to_utf8(scalar, utf8))});
            } else
                write(value);
            break;
        default:
            write(value);
            break;
        }
    }
};
} // namespace

SummaryMarkdown renderSummaryMarkdown(std::string_view markdown) {
    if (markdown.empty())
        return {};
    std::unique_ptr<gchar, decltype(&g_free)> valid(nullptr, g_free);
    if (!g_utf8_validate_len(markdown.data(), markdown.size(), nullptr)) {
        valid.reset(g_utf8_make_valid(markdown.data(), markdown.size()));
        markdown = valid.get();
    }

    static constexpr MD_PARSER parser{
        0,
        MD_FLAG_STRIKETHROUGH,
        [](MD_BLOCKTYPE type, void *detail, void *user) {
            static_cast<Renderer *>(user)->enter(type, detail);
            return 0;
        },
        [](MD_BLOCKTYPE type, void *, void *user) {
            static_cast<Renderer *>(user)->leave(type);
            return 0;
        },
        [](MD_SPANTYPE type, void *, void *user) {
            static_cast<Renderer *>(user)->span(type, true);
            return 0;
        },
        [](MD_SPANTYPE type, void *, void *user) {
            static_cast<Renderer *>(user)->span(type, false);
            return 0;
        },
        [](MD_TEXTTYPE type, const MD_CHAR *text, MD_SIZE size, void *user) {
            static_cast<Renderer *>(user)->text(type, {text, size});
            return 0;
        },
        nullptr,
        nullptr,
    };
    Renderer renderer;
    if (markdown.size() <= std::numeric_limits<MD_SIZE>::max() &&
        md_parse(markdown.data(), static_cast<MD_SIZE>(markdown.size()), &parser, &renderer) == 0)
        return std::move(renderer.out);

    SummaryMarkdown fallback;
    appendLiteral(fallback, markdown);
    return fallback;
}
} // namespace blast
