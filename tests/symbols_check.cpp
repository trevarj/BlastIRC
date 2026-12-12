#include "ui/symbols.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <string>

int main() {
    using blast::emoji::MatchKind;
    blast::symbols::Catalog catalog;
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
    const auto flip = catalog.matches("TaBlE fLiP");
    assert(!flip.empty() && flip.front().kind == MatchKind::Face &&
           flip.front().shortcode == "tableflip");
    const auto lenny = catalog.matches("lenny");
    assert(!lenny.empty() && lenny.front().kind == MatchKind::Face);
    assert(std::ranges::count(lenny, MatchKind::Face, &blast::emoji::Match::kind) == 1);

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
    expectCharacter("hangul syllable gag", "각", "U+AC01", "HANGUL SYLLABLE GAG");
    expectCharacter("CJK Unified Ideograph-20000", "𠀀", "U+20000", "CJK UNIFIED IDEOGRAPH-20000");
    expectCharacter("u+1f642", "🙂", "U+1F642", "SLIGHTLY SMILING FACE");
    expectCharacter("U+20", " ", "U+0020", "SPACE");
    expectCharacter("u+0301", "\u0301", "U+0301", "COMBINING ACUTE ACCENT");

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
