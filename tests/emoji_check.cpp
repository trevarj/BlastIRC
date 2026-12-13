#include "../src/model.hpp"
#include "../src/theme/theme.hpp"
#include "../src/ui/emoji.hpp"
#include "../src/ui/emoji_picker.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <glib.h>
#include <render/core/renderer.h>
#include <render/scene/input_area.h>
#include <render/scene/rect_node.h>
#include <string>
#include <string_view>
#include <ui/controls/scroll_view.h>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {
InputArea *suggestionRow(Node &node) {
    if (auto *area = dynamic_cast<InputArea *>(&node); area && area->passiveTouchPress())
        return area;
    for (const auto &child : node.children())
        if (auto *area = suggestionRow(*child))
            return area;
    return nullptr;
}
void preservesInputFocus(const Node &node) {
    if (auto *area = dynamic_cast<const InputArea *>(&node))
        assert(!area->focusable() && !area->tabStop() && !area->focusOnPointerPress());
    for (const auto &child : node.children())
        preservesInputFocus(*child);
}
} // namespace

void checkEmojiCompletion() {
    using namespace blast::emoji;
    Catalog catalog;
    assert(catalog.size() == 1913);
    for (auto query : {"thumbsup", "+", "+1", "THUMBSUP", "thumbs_up"}) {
        const auto matches = catalog.matches(query);
        assert(!matches.empty() && matches.front().glyph == "👍");
    }
    for (auto query : {"-", "-1"}) {
        const auto matches = catalog.matches(query);
        assert(!matches.empty() && matches.front().glyph == "👎");
    }
    const auto fuzzy = catalog.matches("smle");
    assert(!fuzzy.empty() && fuzzy.front().glyph == "😄");
    const auto held = fuzzy.front();
    const auto *cached = fuzzy.data();
    assert(catalog.matches("smle").data() == cached);
    assert(catalog.matches("heart").front().glyph == "❤️");
    // Returned string views survive replacement of the bounded result array.
    assert(held.glyph == "😄" && held.shortcode == "smile");
    const auto family = catalog.matches("family_man_woman_girl_boy");
    assert(!family.empty() && family.front().glyph == "👨‍👩‍👧‍👦");
    assert(catalog.matches("zzzzzzzzzzzzzzzzzzzzzzzzzzzz").empty());

    const auto faces = catalog.composerMatches("SHRUG");
    assert(!faces.empty() && faces.front().kind == MatchKind::Face);
    assert(faces.front().glyph == "¯\\_(ツ)_/¯");
    const auto reactions = catalog.matches("shrug");
    assert(!reactions.empty() && std::ranges::all_of(reactions, [](const Match &match) {
               return match.kind == MatchKind::Emoji;
           }));
    assert(faces.front().kind == MatchKind::Face && faces.front().shortcode == "shrug");
    const auto prefix = catalog.composerMatches("shru");
    assert(!prefix.empty() && prefix.front().shortcode == "shrug");
    for (const auto &[alias, glyph] :
         {std::pair{"lenny_wink", "( ͡° ͜ʖ ^)"}, std::pair{"ascii_robot", "d[o_0]b"}}) {
        const auto suggestions = catalog.composerMatches(alias);
        assert(!suggestions.empty() && suggestions.front().kind == MatchKind::Face &&
               suggestions.front().glyph == glyph);
        const auto emoji = catalog.matches(alias);
        assert(std::ranges::none_of(
            emoji, [&](const Match &reaction) { return reaction.glyph == glyph; }));
    }
    const auto partialArt = catalog.composerMatches("a");
    assert(!partialArt.empty() && partialArt.front().kind == MatchKind::Emoji);
    const auto ascii = catalog.composerMatches("ascii");
    assert(!ascii.empty() && ascii.front().shortcode == "ascii_robot");
    const auto composerBare = catalog.composerMatches("");
    assert(!composerBare.empty() && std::ranges::all_of(composerBare, [](const Match &match) {
               return match.kind == MatchKind::Emoji;
           }));

    const auto bare = catalog.matches("");
    assert(bare.size() == maxResults && bare.front().glyph == "😄");
    std::array<Match, maxResults> stable;
    std::copy(bare.begin(), bare.end(), stable.begin());
    for (std::size_t i = 0; i < bare.size(); ++i) {
        assert(g_utf8_validate(bare[i].glyph.data(), bare[i].glyph.size(), nullptr));
        assert(g_utf8_validate(bare[i].name.data(), bare[i].name.size(), nullptr));
        assert(!bare[i].shortcode.empty());
        for (std::size_t j = 0; j < i; ++j)
            assert(bare[i].glyph != bare[j].glyph);
    }
    catalog.matches("smle");
    const auto again = catalog.matches("");
    for (std::size_t i = 0; i < again.size(); ++i)
        assert(again[i].glyph == stable[i].glyph);

    blast::Model model;
    model.settings.transparency = true;
    model.settings.opacity = .3f;
    blast::Theme theme;
    theme.update(model);
    CompletionView view;
    view.setMatches(again, 0);
    view.setAnchor({280, 180, 200, 40}, {10, 20, 300, 220}, 1, TextFont{});
    view.setVisible(true);
    assert(view.visible() && view.x() >= 10 && view.y() >= 20);
    assert(view.x() + view.width() <= 310 && view.y() + view.height() <= 240);
    auto *scroll = dynamic_cast<ScrollView *>(view.children().front().get());
    assert(scroll);
    auto *plate = dynamic_cast<RectNode *>(scroll->children().front().get());
    assert(plate && plate->style().fill.a == 1.f);
    preservesInputFocus(view);
    auto *row = suggestionRow(view);
    assert(row);
    auto *selected = dynamic_cast<RectNode *>(row->children().front().get());
    assert(selected && selected->style().fill == blast::themeForegroundColor("primary_container"));
    row->dispatchPress(1, 1, BTN_LEFT, true);
    assert(row->pressed());
    view.setMatches(catalog.matches("+1"), 0);
    assert(!row->pressed()); // A held tap must not activate the new binding on release.
    row->dispatchPress(1, 1, BTN_LEFT, true);
    view.setVisible(false);
    assert(!view.visible() && !row->pressed());

    std::string choice, face = "^_^";
    std::array symbols{Match{"Ω", "U+03A9", "GREEK CAPITAL LETTER OMEGA", MatchKind::Character},
                       Match{face, "happy", "Happy", MatchKind::Face}};
    const auto choose = [&](std::string glyph) { choice = std::move(glyph); };
    const auto search = [&](std::string_view) -> Picker::SearchResults {
        return {symbols, "Recently used"};
    };
    Picker picker(catalog);
    picker.sync(800, 600, 1, false);
    picker.show("Insert text", {}, choose, {}, search);
    face[0] = 'x';
    InputArea::KeyData key{};
    key.pressed = true;
    key.sym = XKB_KEY_Down;
    assert(picker.handleKey(key));
    key.sym = XKB_KEY_Return;
    assert(picker.handleKey(key) && choice == "^_^");

    picker.show("Insert text", {}, choose, {}, search);
    picker.show("React", {}, choose, {});
    assert(picker.handleKey(key) && choice == "😄");

    model.settings.transparency = false;
    theme.update(model);
}
