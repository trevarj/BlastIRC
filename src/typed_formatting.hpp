#pragma once

#include "commands.hpp"
#include "model.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace blast {

inline bool serviceMessage(std::string_view target, std::string_view text) {
    if (target.starts_with('*') || target.find('@') != target.npos)
        return true;
    if (target.size() >= 4 && commandEqual(target.substr(target.size() - 4), "serv"))
        return true;
    if (commandEqual(target, "q") || commandEqual(target, "x") || commandEqual(target, "service"))
        return true;
    for (;;) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        const auto verb = commandWord(line);
        for (auto credential : {"identify", "id", "login", "auth", "register", "password", "pass",
                                "setpass", "resetpass", "recover", "release", "ghost", "sasl"})
            if (commandEqual(verb, credential))
                return true;
        if (commandEqual(verb, "set")) {
            const auto field = commandWord(line);
            if (commandEqual(field, "password") || commandEqual(field, "pass"))
                return true;
        }
        if (end == text.npos)
            break;
        text.remove_prefix(end + 1);
    }
    return false;
}

namespace typed_formatting {
inline constexpr std::string_view tokens = "biusm";
inline constexpr std::string_view controls = "\x02\x1d\x1f\x1e\x11";
inline constexpr unsigned bold = 1, italic = 2, underline = 4, strike = 8, mono = 16;

inline bool word(unsigned char ch) {
    return ch >= 128 || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9');
}
inline bool space(char ch) { return ch == ' ' || ch == '\t'; }
inline bool digit(char ch) { return ch >= '0' && ch <= '9'; }
inline unsigned style(char ch, std::size_t count) {
    if (ch == '*')
        return count == 1 ? italic : count == 2 ? bold : count == 3 ? bold | italic : 0;
    if (ch == '_')
        return count == 1 ? italic : count == 2 ? underline : 0;
    return ch == '~' && count == 2 ? strike : 0;
}
inline int color(std::string_view &text) {
    if (!text.empty() && digit(text.front())) {
        int result = text.front() - '0';
        text.remove_prefix(1);
        if (!text.empty() && digit(text.front())) {
            result = 10 * result + text.front() - '0';
            text.remove_prefix(1);
        }
        return result;
    }
    constexpr std::array<std::string_view, 16> names{
        "white", "black", "blue", "green", "red", "brown", "magenta", "orange", "yellow",
        "lightgreen", "cyan", "lightcyan", "lightblue", "pink", "grey", "lightgrey"};
    for (std::size_t i = 0; i < names.size(); ++i)
        if (commandEqual(text.substr(0, names[i].size()), names[i])) {
            text.remove_prefix(names[i].size());
            return static_cast<int>(i);
        }
    return -1;
}

inline void appendLine(std::string &out, std::string_view line, bool all, bool continued) {
    enum class Kind { Literal, Open, Close, Toggle, Reset, Color };
    struct Edit {
        std::size_t at, size;
        Kind kind;
        unsigned mask = 0;
        int fg = -1, bg = -1;
    };
    std::vector<Edit> edits;
    std::array<std::size_t, 6> opens{};
    std::size_t depth = 0;
    const auto first = line.find_first_not_of(" \t");
    if (first == line.npos || line[first] == '>') {
        out += line;
        return;
    }
    const auto firstWord = line.substr(first, line.find_first_of(" \t", first) - first);
    const auto angleEnd = line.rfind('>');
    for (std::size_t i = 0; i < line.size();) {
        const char ch = line[i];
        const auto rest = line.substr(i);
        if (i == first && ch == '_' && firstWord.ends_with(':')) {
            i += firstWord.size();
        } else if (ch == '<' && angleEnd != line.npos && i < angleEnd) {
            i = line.find('>', i) + 1;
        } else if (rest.starts_with("https://") || rest.starts_with("http://") ||
                   rest.starts_with("irc://") || rest.starts_with("ircs://") ||
                   rest.starts_with("www.")) {
            i = std::min(line.find_first_of(" \t", i), line.size());
        } else if (ch == '\\' && rest.size() > 1 &&
                   std::string_view(all ? "\\*_~`$" : "\\*_~`").find(rest[1]) != rest.npos) {
            edits.push_back({i, 1, Kind::Literal});
            i += 2;
        } else if (ch == '`') {
            std::size_t size = 1;
            while (size < rest.size() && rest[size] == '`')
                ++size;
            auto end = line.find('`', i + size);
            while (end != line.npos) {
                auto after = end + 1;
                while (after < line.size() && line[after] == '`')
                    ++after;
                if (after - end == size && end > i + size) {
                    edits.push_back({i, size, Kind::Open, mono});
                    edits.push_back({end, size, Kind::Close, mono});
                    i = end;
                    break;
                }
                end = line.find('`', after);
            }
            i += size;
        } else if (all && ch == '$' && rest.size() > 1) {
            const auto token = tokens.find(rest[1]);
            if (token != tokens.npos) {
                edits.push_back({i, 2, Kind::Toggle, 1u << token});
                i += 2;
            } else if (rest[1] == '$' || rest[1] == 'r') {
                edits.push_back({i, rest[1] == '$' ? 1u : 2u,
                                 rest[1] == '$' ? Kind::Literal : Kind::Reset});
                i += 2;
            } else if (rest[1] == 'c') {
                auto after = rest.substr(2);
                const int fg = color(after);
                int bg = -1;
                if (fg >= 0 && after.starts_with(',')) {
                    auto background = after.substr(1);
                    bg = color(background);
                    if (bg >= 0)
                        after = background;
                }
                const auto size = rest.size() - after.size();
                edits.push_back({i, size, Kind::Color, 0, fg, bg});
                i += size;
            } else {
                ++i;
            }
        } else if (ch == '*' || ch == '_' || ch == '~') {
            auto end = i + 1;
            while (end < line.size() && line[end] == ch)
                ++end;
            const bool pathSuffix = ch == '_' && end + 1 < line.size() &&
                                    line[end] == '.' && word(line[end + 1]);
            const bool canClose = i > 0 && !pathSuffix && !space(line[i - 1]) &&
                                  (end == line.size() || !word(line[end]));
            auto tail = i;
            while (canClose && tail < end) {
                auto match = depth;
                while (match > 0) {
                    const auto &open = edits[opens[match - 1]];
                    if (line[open.at] == ch && open.size <= end - tail)
                        break;
                    --match;
                }
                if (!match)
                    break;
                auto &open = edits[opens[match - 1]];
                open.kind = Kind::Open;
                const auto size = open.size;
                edits.push_back({tail, size, Kind::Close, open.mask});
                tail += size;
                depth = match - 1;
            }
            const auto mask = style(ch, end - tail);
            if (mask && depth < opens.size() && (!i || !word(line[i - 1])) &&
                end < line.size() && !space(line[end])) {
                opens[depth++] = edits.size();
                edits.push_back({tail, end - tail, Kind::Literal, mask});
            }
            i = end;
        } else {
            ++i;
        }
    }

    std::array<unsigned, controls.size()> scopes{};
    unsigned markup = 0, toggles = 0;
    bool colored = false;
    const auto switchStyle = [&](unsigned before, unsigned after) {
        for (std::size_t bit = 0; bit < controls.size(); ++bit)
            if ((before ^ after) & (1u << bit))
                out += controls[bit];
    };
    const auto number = [&](int n) {
        out += static_cast<char>('0' + n / 10);
        out += static_cast<char>('0' + n % 10);
    };
    std::size_t from = 0;
    for (const auto &edit : edits) {
        if (edit.kind == Kind::Literal && edit.mask)
            continue;
        out += line.substr(from, edit.at - from);
        from = edit.at + edit.size;
        const unsigned before = markup | toggles;
        switch (edit.kind) {
        case Kind::Open:
        case Kind::Close:
            for (std::size_t i = 0; i < scopes.size(); ++i)
                if (edit.mask & (1u << i)) {
                    if (edit.kind == Kind::Open)
                        ++scopes[i];
                    else
                        --scopes[i];
                    if (scopes[i])
                        markup |= 1u << i;
                    else
                        markup &= ~(1u << i);
                }
            break;
        case Kind::Toggle:
            toggles ^= edit.mask;
            break;
        case Kind::Reset:
            out += '\x0f';
            toggles = 0;
            colored = false;
            switchStyle(0, markup);
            continue;
        case Kind::Color:
            colored = edit.fg >= 0;
            out += '\x03';
            if (edit.fg >= 0) {
                number(edit.fg);
                if (edit.bg >= 0) {
                    out += ',';
                    number(edit.bg);
                }
            }
            break;
        case Kind::Literal:
            break;
        }
        switchStyle(before, markup | toggles);
    }
    out += line.substr(from);
    if (continued && (toggles || colored))
        out += '\x0f';
}
} // namespace typed_formatting

inline std::string formatTypedBody(std::string_view text, TypedFormatting mode) {
    if (mode == TypedFormatting::Off)
        return std::string(text);
    std::string output;
    output.reserve(text.size());
    for (;;) {
        const auto end = text.find('\n');
        typed_formatting::appendLine(output, text.substr(0, end), mode == TypedFormatting::All,
                                     end != text.npos);
        if (end == text.npos)
            break;
        output += '\n';
        text.remove_prefix(end + 1);
    }
    return output;
}
} // namespace blast
