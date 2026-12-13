#include "ui/symbols.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <string>

int main() {
    using blast::emoji::MatchKind;
    blast::symbols::Catalog catalog;

    using blast::symbols::recentKey;
    assert(recentKey("d[o_0]b") == ":ascii_robot:");
    assert(recentKey("( ͡° ͜ʖ ͡°)") == ":lenny:");
    assert(recentKey("→") == "U+2192");
    assert(recentKey("A") == "U+0041");
    assert(recentKey("🙂") == "U+1F642");
    assert(recentKey("𠀀") == "U+20000");
    for (auto glyph :
         {"", "AA", "❤️", "\xC0\xAF", "\xED\xA0\x80", "\x80", "\n", "\u200D", "\u0378", "\uE000"})
        assert(recentKey(glyph).empty());

    const std::array keys{std::string("U+1F642"), std::string(":missing:"),
                          std::string("U+1f642"), std::string("U+000041"),
                          std::string("U+200D"),  std::string(":ascii_robot:"),
                          std::string("U+0301"),  std::string("U+2192")};
    const std::array<std::string_view, 4> recentGlyphs{"🙂", "d[o_0]b", "\u0301", "→"};
    const auto recent = catalog.recents(keys);
    assert(std::ranges::equal(recent, recentGlyphs, {}, &blast::emoji::Match::glyph));
    assert(recent.front().name == "SLIGHTLY SMILING FACE" && recent[1].kind == MatchKind::Face);
    assert(catalog.recents({}).empty());

    const auto faces = catalog.matches(" \t");
    const std::array expectedFaces{
        blast::emoji::Match{"¯\\_(ツ)_/¯", "shrug", "Shrug", MatchKind::Face},
        blast::emoji::Match{"( ͡° ͜ʖ ͡°)", "lenny", "Lenny face", MatchKind::Face},
        blast::emoji::Match{"(╯°□°)╯︵ ┻━┻", "tableflip", "Table flip", MatchKind::Face},
        blast::emoji::Match{"┬─┬ ノ( ゜-゜ノ)", "unflip", "Table unflip", MatchKind::Face},
    };
    for (const auto &face : expectedFaces)
        assert(std::ranges::any_of(faces, [&](const auto &result) {
            return result.kind == MatchKind::Face && result.shortcode == face.shortcode &&
                   result.glyph == face.glyph;
        }));
    assert(faces.size() <= blast::emoji::maxResults);
    for (auto shortcode : {"lenny_wink", "ascii_robot"})
        assert(std::ranges::any_of(
            faces, [&](const auto &result) { return result.shortcode == shortcode; }));
    const auto flip = catalog.matches("TaBlE fLiP");
    assert(!flip.empty() && flip.front().kind == MatchKind::Face &&
           flip.front().shortcode == "tableflip");
    const auto lenny = catalog.matches("lenny");
    assert(!lenny.empty() && lenny.front().kind == MatchKind::Face);
    assert(lenny.front().shortcode == "lenny");
    assert(std::ranges::count(lenny, MatchKind::Face, &blast::emoji::Match::kind) >= 4);
    for (auto query : {"lenny wink", ":LeNnY_WiNk:"}) {
        const auto wink = catalog.matches(query);
        assert(!wink.empty() && wink.front().glyph == "( ͡° ͜ʖ ^)");
    }
    const auto robot = catalog.matches("ascii robot");
    assert(!robot.empty() && robot.front().glyph == "d[o_0]b");
    const auto pot = catalog.matches("pot");
    assert(std::ranges::any_of(
        pot, [](const auto &result) { return result.shortcode == "ascii_flower"; }));
    for (auto group : {"ascii", "ASCII art", "ART"}) {
        const auto ascii = catalog.matches(group);
        assert(ascii.size() == blast::emoji::maxResults &&
               ascii.front().shortcode == "ascii_robot");
        for (const auto &entry : ascii)
            assert(entry.kind == MatchKind::Face &&
                   std::ranges::all_of(entry.glyph, [](char c) { return c >= 32 && c <= 126; }));
    }

    const auto expectCharacter = [&](std::string_view query, std::string_view glyph,
                                     std::string_view code, std::string_view name) {
        const auto results = catalog.matches(query);
        assert(!results.empty());
        const auto &first = results.front();
        assert(first.kind == MatchKind::Character && first.glyph == glyph &&
               first.shortcode == code && first.name == name);
    };
    expectCharacter("  black   star ", "★", "U+2605", "BLACK STAR");
    expectCharacter("right arrow", "→", "U+2192", "RIGHTWARDS ARROW");
    expectCharacter("heart", "♥", "U+2665", "BLACK HEART SUIT");
    expectCharacter("cat", "🐈", "U+1F408", "CAT");
    const auto cat = catalog.matches("cat");
    assert(std::ranges::any_of(cat,
                               [](const auto &result) { return result.shortcode == "ascii_cat"; }));
    expectCharacter("hangul syllable gag", "각", "U+AC01", "HANGUL SYLLABLE GAG");
    expectCharacter("CJK Unified Ideograph-20000", "𠀀", "U+20000", "CJK UNIFIED IDEOGRAPH-20000");
    expectCharacter("u+1f642", "🙂", "U+1F642", "SLIGHTLY SMILING FACE");
    expectCharacter("U+20", " ", "U+0020", "SPACE");
    expectCharacter("u+0301", "\u0301", "U+0301", "COMBINING ACUTE ACCENT");

    const auto broad = catalog.matches("a");
    assert(std::ranges::count(broad, MatchKind::Character, &blast::emoji::Match::kind) >= 4);

    const auto prefix = catalog.matches("latin small let");
    std::array<std::string, blast::emoji::maxResults> codes;
    assert(prefix.size() == codes.size());
    std::ranges::transform(prefix, codes.begin(), &blast::emoji::Match::shortcode);
    for (auto query :
         {"zxqj not a Unicode name", "U+", "U+-41", "U+21G2", "U+0000041", "U+110000", "U+007F",
          "U+0378", "U+D800", "U+E000", "U+F0000", "U+200D", "U+2028", "U+FE0F"})
        assert(catalog.matches(query).empty());
    assert(std::ranges::equal(codes, catalog.matches("LATIN SMALL LET"), {}, {},
                              &blast::emoji::Match::shortcode));
}
