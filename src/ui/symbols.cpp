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
    {"( ͡° ͜ʖ ^)", "lenny_wink", "Lenny wink", MatchKind::Face},
    {"d[o_0]b", "ascii_robot", "Robot", MatchKind::Face},
    {"=^._.^=", "ascii_cat", "Curious Cat", MatchKind::Face},
    {"><((((`>", "ascii_fish", "Swimming Fish", MatchKind::Face},
    {"( ͡°_ʖ ͡°)", "lenny_deadpan", "Lenny deadpan", MatchKind::Face},
    {"(// ͡° ͜ʖ ͡° //)", "lenny_blush", "Lenny blush", MatchKind::Face},
    {"| ͡° ͜ʖ ͡°)", "lenny_peek", "Lenny peek", MatchKind::Face},
    {R"(\( ͡° ͜ʖ ͡°)/)", "lenny_cheer", "Lenny cheer", MatchKind::Face},
    {"<3", "ascii_heart", "Text Heart", MatchKind::Face},
    {"========>", "ascii_arrow", "Long Arrow", MatchKind::Face},
    {"d[-_-]b", "ascii_headphones", "Headphones", MatchKind::Face},
    {"[::]", "ascii_die", "Four Pip Die", MatchKind::Face},
    {"|-o-|", "ascii_fighter", "Space Fighter", MatchKind::Face},
    {R"(~\__|>_/~)", "ascii_boat", "Sailing Boat", MatchKind::Face},
    {"c[_]~", "ascii_coffee", "Coffee Mug", MatchKind::Face},
    {R"(<*=={o}=>)", "ascii_rocket", "Little Rocket", MatchKind::Face},
    {R"(_/\_/\/\_)", "ascii_mountains", "Mountain Peaks", MatchKind::Face},
    {"{O,O}", "ascii_owl", "Night Owl", MatchKind::Face},
    {"-@-[_]", "ascii_flower", "Flower in a Pot", MatchKind::Face},
    {R"(\^v^/)", "ascii_crown", "Tiny Crown", MatchKind::Face},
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

bool faceStartsWith(std::string_view name, std::string_view query) {
    return name.size() >= query.size() &&
           std::equal(query.begin(), query.end(), name.begin(),
                      [](char a, char b) { return a == upper(b) || (a == ' ' && b == '_'); });
}

bool faceEquals(std::string_view name, std::string_view query) {
    return name.size() == query.size() && faceStartsWith(name, query);
}

bool faceWordPrefix(std::string_view name, std::string_view query) {
    while (!name.empty()) {
        if (faceStartsWith(name, query))
            return true;
        const auto next = name.find(' ');
        if (next == name.npos)
            break;
        name.remove_prefix(next + 1);
    }
    return false;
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

UChar32 parseCodepoint(std::string_view hex) {
    if (hex.empty() || hex.size() > 6)
        return U_SENTINEL;
    const auto *end = hex.data() + hex.size();
    std::uint32_t cp;
    const auto [last, error] = std::from_chars(hex.data(), end, cp, 16);
    if (error != std::errc{} || last != end || cp > 0x10FFFF ||
        !insertable(static_cast<UChar32>(cp)))
        return U_SENTINEL;
    return static_cast<UChar32>(cp);
}

std::string_view characterCode(char32_t cp, std::array<char, 8> &code) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    const std::size_t length = cp > 0xFFFFF ? 8 : cp > 0xFFFF ? 7 : 6;
    code[0] = 'U';
    code[1] = '+';
    for (auto i = length; i > 2; cp >>= 4)
        code[--i] = hex[cp & 0xF];
    return {code.data(), length};
}

std::string_view characterName(UChar32 cp, std::span<char> buffer) {
    UErrorCode status = U_ZERO_ERROR;
    const auto length = u_charName(cp, U_UNICODE_CHAR_NAME, buffer.data(),
                                   static_cast<int32_t>(buffer.size()), &status);
    if (U_FAILURE(status))
        return {};
    return {buffer.data(), static_cast<std::size_t>(length)};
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

std::string recentKey(std::string_view glyph) {
    const auto face = std::ranges::find(faceEntries, glyph, &Match::glyph);
    if (face != std::end(faceEntries)) {
        std::string key{":"};
        key += face->shortcode;
        key += ':';
        return key;
    }
    if (glyph.empty() || glyph.size() > U8_MAX_LENGTH)
        return {};
    int32_t offset = 0;
    UChar32 cp;
    U8_NEXT(glyph.data(), offset, static_cast<int32_t>(glyph.size()), cp);
    if (cp < 0 || static_cast<std::size_t>(offset) != glyph.size() || !insertable(cp))
        return {};
    std::array<char, 128> name;
    if (characterName(cp, name).empty())
        return {};
    std::array<char, 8> code;
    return std::string(characterCode(static_cast<char32_t>(cp), code));
}

void Catalog::addCharacter(char32_t cp, std::string_view name) {
    if (used_ == results_.size())
        return;
    for (std::size_t i = 0; i < used_; ++i)
        if (results_[i].kind == MatchKind::Character && characters_[i].codepoint == cp)
            return;

    auto &character = characters_[used_];
    if (name.empty()) {
        name = characterName(static_cast<UChar32>(cp), character.name);
        if (name.empty())
            return;
    }
    character.codepoint = cp;
    int length = 0;
    U8_APPEND_UNSAFE(character.glyph.data(), length, cp);

    results_[used_++] = {{character.glyph.data(), static_cast<std::size_t>(length)},
                         characterCode(cp, character.shortcode),
                         name,
                         MatchKind::Character};
}

std::span<const Match> Catalog::recents(std::span<const std::string> keys) {
    used_ = 0;
    for (std::string_view key : keys) {
        if (used_ == results_.size())
            break;
        if (key.size() > 2 && key.front() == ':' && key.back() == ':') {
            const auto face =
                std::ranges::find(faceEntries, key.substr(1, key.size() - 2), &Match::shortcode);
            if (face != std::end(faceEntries))
                results_[used_++] = *face;
        } else if (key.starts_with("U+")) {
            const auto cp = parseCodepoint(key.substr(2));
            std::array<char, 8> code;
            if (cp >= 0 && key == characterCode(static_cast<char32_t>(cp), code))
                addCharacter(static_cast<char32_t>(cp));
        }
    }
    return std::span{results_}.first(used_);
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
        return std::span{faceEntries}.first(emoji::maxResults);
    query = {normalized.data(), size};

    const auto results = [&] { return std::span{results_}.first(used_); };
    if (query.starts_with("U+")) {
        if (const auto cp = parseCodepoint(query.substr(2)); cp >= 0)
            addCharacter(static_cast<char32_t>(cp));
        return results();
    }
    const bool asciiGroup = query == "ASCII" || query == "ASCII ART" || query == "ART";
    if (asciiGroup || query == "LENNY") {
        for (const auto &face : faceEntries) {
            if (used_ == results_.size())
                break;
            if (asciiGroup ? face.shortcode.starts_with("ascii_")
                           : face.shortcode.starts_with("lenny"))
                results_[used_++] = face;
        }
        return results();
    }
    if (query.size() > 2 && query.front() == ':' && query.back() == ':') {
        query = query.substr(1, query.size() - 2);
        for (const auto &face : faceEntries)
            if (faceEquals(face.shortcode, query)) {
                results_[used_++] = face;
                break;
            }
        return results();
    }

    static const CharacterNames index;
    const auto nameOf = [&](const CharacterNames::Entry &entry) { return index.name(entry); };
    const auto first = std::ranges::lower_bound(index.entries, query, {}, nameOf);
    if (first != index.entries.end() && nameOf(*first) == query)
        addCharacter(first->codepoint, nameOf(*first));
    for (const auto &alias : aliases)
        if (alias.name == query)
            addCharacter(alias.codepoint);
    const auto exact = [&](const Match &face) {
        return faceEquals(face.shortcode, query) || faceEquals(face.name, query);
    };
    for (const auto &face : faceEntries)
        if (used_ < results_.size() && exact(face))
            results_[used_++] = face;
    for (const auto &alias : aliases)
        if (alias.name != query && wordPrefix(alias.name, query))
            addCharacter(alias.codepoint);

    // ponytail: reserve space for Unicode on ambiguous prefixes, not explicit groups or aliases.
    const auto faceLimit = first != index.entries.end() && nameOf(*first).starts_with(query)
                               ? std::min(used_ + 3, results_.size())
                               : results_.size();
    for (const auto &face : faceEntries) {
        if (used_ == faceLimit)
            break;
        if (!exact(face) &&
            (faceStartsWith(face.shortcode, query) || faceWordPrefix(face.name, query)))
            results_[used_++] = face;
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
