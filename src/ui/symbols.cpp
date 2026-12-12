#include "symbols.hpp"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <vector>

namespace blast::symbols {
namespace {
using emoji::Match;
using emoji::MatchKind;

constexpr Match faceEntries[] = {
    {"¯\\_(ツ)_/¯", "shrug", "Shrug", MatchKind::Face},
    {"( ͡° ͜ʖ ͡°)", "lenny", "Lenny face", MatchKind::Face},
    {"(╯°□°)╯︵ ┻━┻", "tableflip", "Table flip", MatchKind::Face},
    {"┬─┬ ノ( ゜-゜ノ)", "unflip", "Table unflip", MatchKind::Face},
};

constexpr struct {
    std::string_view name;
    char32_t codepoint;
} aliases[] = {
    {"LEFT ARROW", 0x2190},
    {"UP ARROW", 0x2191},
    {"RIGHT ARROW", 0x2192},
    {"DOWN ARROW", 0x2193},
    {"LEFT RIGHT ARROW", 0x2194},
    {"CHECKMARK", 0x2713},
    {"CHECK MARK", 0x2713},
    {"DEGREE", 0x00B0},
    {"ELLIPSIS", 0x2026},
    {"HEART", 0x2665},
    {"STAR", 0x2605},
    {"NONBREAKING SPACE", 0x00A0},
};

constexpr char upper(char c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c; }
constexpr bool space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

bool faceMatch(std::string_view name, std::string_view query, bool exact) {
    return (exact ? name.size() == query.size() : name.size() > query.size()) &&
           std::equal(query.begin(), query.end(), name.begin(),
                      [](char a, char b) { return a == upper(b); });
}

bool wordPrefix(std::string_view name, std::string_view query) {
    for (auto pos = name.find(query); pos != name.npos; pos = name.find(query, pos + 1))
        if (pos == 0 || name[pos - 1] == ' ' || name[pos - 1] == '-')
            return true;
    return false;
}

bool insertable(UChar32 cp) {
    switch (u_charType(cp)) {
    case U_UNASSIGNED:
    case U_CONTROL_CHAR:
    case U_FORMAT_CHAR:
    case U_PRIVATE_USE_CHAR:
    case U_SURROGATE:
    case U_LINE_SEPARATOR:
    case U_PARAGRAPH_SEPARATOR:
        return false;
    default:
        return !u_hasBinaryProperty(cp, UCHAR_DEFAULT_IGNORABLE_CODE_POINT);
    }
}

struct CharacterNames {
    struct Entry {
        char32_t codepoint;
        std::uint32_t offset, length;
    };

    std::string text;
    std::vector<Entry> entries;

    CharacterNames() {
        UErrorCode status = U_ZERO_ERROR;
        u_enumCharNames(0, 0x110000, collect, this, U_UNICODE_CHAR_NAME, &status);
        std::ranges::sort(entries, {}, [this](const Entry &entry) { return name(entry); });
    }

    std::string_view name(const Entry &entry) const {
        return {text.data() + entry.offset, entry.length};
    }

    static UBool U_CALLCONV collect(void *context, UChar32 cp, UCharNameChoice, const char *name,
                                    int32_t length) {
        if (length && insertable(cp)) {
            auto &index = *static_cast<CharacterNames *>(context);
            index.entries.push_back({static_cast<char32_t>(cp),
                                     static_cast<std::uint32_t>(index.text.size()),
                                     static_cast<std::uint32_t>(length)});
            index.text.append(name, static_cast<std::size_t>(length));
        }
        return true;
    }
};
} // namespace

std::span<const Match> faces() { return faceEntries; }

void Catalog::addCharacter(char32_t cp, std::string_view name) {
    if (used_ == results_.size())
        return;
    for (std::size_t i = 0; i < used_; ++i)
        if (results_[i].kind == MatchKind::Character && characters_[i].codepoint == cp)
            return;

    auto &character = characters_[used_];
    if (name.empty()) {
        UErrorCode status = U_ZERO_ERROR;
        const auto length =
            u_charName(static_cast<UChar32>(cp), U_UNICODE_CHAR_NAME, character.name.data(),
                       static_cast<int32_t>(character.name.size()), &status);
        if (U_FAILURE(status) || !length)
            return;
        name = {character.name.data(), static_cast<std::size_t>(length)};
    }
    character.codepoint = cp;
    int length = 0;
    U8_APPEND_UNSAFE(character.glyph.data(), length, cp);

    constexpr std::string_view hex = "0123456789ABCDEF";
    const std::size_t codeLength = cp > 0xFFFFF ? 8 : cp > 0xFFFF ? 7 : 6;
    auto &code = character.shortcode;
    code[0] = 'U';
    code[1] = '+';
    for (auto i = codeLength; i > 2; cp >>= 4)
        code[--i] = hex[cp & 0xF];

    results_[used_++] = {{character.glyph.data(), static_cast<std::size_t>(length)},
                         {code.data(), codeLength},
                         name,
                         MatchKind::Character};
}

std::span<const Match> Catalog::matches(std::string_view query) {
    used_ = 0;
    std::array<char, 128> normalized;
    std::size_t size = 0;
    bool separator = false;
    for (char c : query) {
        if (space(c)) {
            separator = size != 0;
            continue;
        }
        if (size + separator >= normalized.size())
            return {};
        if (separator)
            normalized[size++] = ' ';
        normalized[size++] = upper(c);
        separator = false;
    }
    if (!size)
        return faces();
    query = {normalized.data(), size};

    const auto results = [&] { return std::span{results_}.first(used_); };
    if (query.starts_with("U+")) {
        query.remove_prefix(2);
        if (query.empty() || query.size() > 6)
            return {};
        const auto *end = query.data() + query.size();
        std::uint32_t cp;
        const auto [last, error] = std::from_chars(query.data(), end, cp, 16);
        if (error == std::errc{} && last == end && cp <= 0x10FFFF &&
            insertable(static_cast<UChar32>(cp)))
            addCharacter(static_cast<char32_t>(cp));
        return results();
    }

    static const CharacterNames index;
    const auto nameOf = [&](const CharacterNames::Entry &entry) { return index.name(entry); };
    const auto first = std::ranges::lower_bound(index.entries, query, {}, nameOf);
    for (bool exact : {true, false}) {
        for (const auto &face : faceEntries) {
            const bool exactFace =
                faceMatch(face.shortcode, query, true) || faceMatch(face.name, query, true);
            if (used_ < results_.size() &&
                (exact ? exactFace
                       : !exactFace && (faceMatch(face.shortcode, query, false) ||
                                        faceMatch(face.name, query, false))))
                results_[used_++] = face;
        }
        if (exact && first != index.entries.end() && nameOf(*first) == query)
            addCharacter(first->codepoint, nameOf(*first));
        for (const auto &alias : aliases)
            if (exact ? alias.name == query : alias.name != query && wordPrefix(alias.name, query))
                addCharacter(alias.codepoint);
    }

    for (auto it = first;
         used_ < results_.size() && it != index.entries.end() && nameOf(*it).starts_with(query);
         ++it)
        addCharacter(it->codepoint, nameOf(*it));
    for (const auto &entry : index.entries) {
        if (used_ == results_.size())
            break;
        const auto name = nameOf(entry);
        if (wordPrefix(name, query))
            addCharacter(entry.codepoint, name);
    }
    return results();
}
} // namespace blast::symbols
