#include "games/chat_games.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

using namespace blast::games;

namespace {
Word word(std::uint64_t message, std::string text, float x, float y, int count = 1) {
    Word value{message, std::move(text), {}};
    for (int i = 0; i < count; ++i)
        value.graphemes.push_back({{x + i * 4, y, 4, 12}, std::size_t(i), std::size_t(i + 1)});
    return value;
}
void tick(FuseClimb &game, int frames) {
    for (int i = 0; i < frames; ++i)
        game.advance(1. / 60.);
}
void glassfall() {
    const std::vector<GlassfallFixture> fixtures{{{9, 15, 12, 12}, 1, GlassfallSubstrate::Paper}};
    Glassfall game(30, 30, fixtures, 3);
    assert(game.columns() == 10 && game.rows() == 10);
    assert(game.obstacle(3, 5) && game.obstacle(6, 5) && !game.obstacle(2, 5));
    game.stroke({1.5f, 1.5f}, {28.5f, 1.5f}, 2, Material::Sand);
    auto changed = game.takeDirty();
    assert(changed.width > 0 && changed.height > 0 && game.active());
    for (int i = 0; i < 120 && game.active(); ++i)
        game.advance(1. / 30.);
    assert(!game.active());
    bool left = false, right = false;
    for (int x = 0; x < game.columns(); ++x) {
        if (game.pixels()[9 * game.columns() + x].a) {
            left |= x < 3;
            right |= x > 6;
        }
    }
    assert(left && right);
    const auto occupied = [](std::span<const Pixel> pixels) {
        return std::ranges::count_if(pixels, [](Pixel pixel) { return pixel.a != 0; });
    };
    const auto beforeErase = occupied(game.pixels());
    game.stroke({0, 28.5f}, {10, 28.5f}, 2, Material::Sand, true);
    assert(occupied(game.pixels()) < beforeErase);
    assert(game.takeDirty().width > 0 && game.obstacle(3, 5));
    game.clear();
    assert(std::ranges::all_of(game.pixels(), [](Pixel p) { return p.a == 0; }));
    assert(game.obstacle(3, 5) && game.obstacle(6, 5) && !game.active());
    game.stroke({-100, -100}, {-90, -90}, 1, Material::Sand);
    assert(std::ranges::all_of(game.pixels(), [](Pixel p) { return p.a == 0; }));
}
void glassfallMaterials() {
    const auto paint = [](Glassfall &game, int x, int y, Material material, bool erase = false) {
        const Point p{(x + .5f) * 3, (y + .5f) * 3};
        game.stroke(p, p, 1, material, erase);
    };
    const auto at = [](const Glassfall &game, int x, int y) {
        return game.pixels()[y * game.columns() + x];
    };
    const auto is = [&](const Glassfall &game, int x, int y, Material material) {
        const auto p = at(game, x, y);
        return p.a == 255 && p.r == static_cast<std::uint8_t>(material);
    };
    const auto tick = [](Glassfall &game, int count) {
        for (int i = 0; i < count; ++i)
            game.advance(1. / 30.);
    };

    Glassfall water(30, 30, {}, 3);
    paint(water, 5, 9, Material::Water);
    assert(!water.advance(0));
    assert(is(water, 5, 9, Material::Water));
    tick(water, 1);
    assert(!at(water, 5, 9).a && is(water, 6, 9, Material::Water));
    tick(water, 10);
    assert(is(water, 9, 9, Material::Water) && !water.active());
    paint(water, 9, 9, Material::Water, true);
    assert(!at(water, 9, 9).a);

    Glassfall outlet(30, 30, {}, 3);
    for (int x = 2; x <= 5; ++x)
        paint(outlet, x, 6, Material::Stone);
    paint(outlet, 2, 5, Material::Stone);
    paint(outlet, 3, 5, Material::Water);
    tick(outlet, 1);
    assert(is(outlet, 4, 5, Material::Water));
    tick(outlet, 2);
    assert(is(outlet, 6, 6, Material::Water));

    Glassfall displacement(30, 30, {}, 3);
    for (int x = 3; x <= 5; ++x)
        paint(displacement, x, 6, Material::Stone);
    paint(displacement, 3, 5, Material::Stone);
    paint(displacement, 5, 5, Material::Stone);
    paint(displacement, 4, 5, Material::Water);
    paint(displacement, 4, 4, Material::Sand);
    tick(displacement, 1);
    assert(is(displacement, 4, 5, Material::Sand));
    assert(is(displacement, 4, 4, Material::Water));

    Glassfall extinguish(30, 30, {}, 3);
    for (int x = 3; x <= 6; ++x)
        paint(extinguish, x, 6, Material::Stone);
    paint(extinguish, 3, 5, Material::Stone);
    paint(extinguish, 4, 5, Material::Water);
    paint(extinguish, 5, 5, Material::Fire);
    tick(extinguish, 1);
    assert(std::ranges::none_of(extinguish.pixels(), [](Pixel p) {
        return p.r == static_cast<std::uint8_t>(Material::Fire);
    }));
    assert(std::ranges::count_if(extinguish.pixels(), [](Pixel p) {
               return p.a && p.r == static_cast<std::uint8_t>(Material::Water);
           }) == 1);
    assert(is(extinguish, 3, 5, Material::Stone) && is(extinguish, 4, 6, Material::Stone));

    Glassfall fire(30, 30, {}, 3);
    paint(fire, 5, 8, Material::Fire);
    assert(!fire.advance(0) && at(fire, 5, 8).g == 0);
    tick(fire, 1);
    assert(!at(fire, 5, 8).a && is(fire, 5, 7, Material::Fire) && at(fire, 5, 7).g == 1);
    tick(fire, 50);
    assert(!fire.active() && std::ranges::none_of(fire.pixels(), [](Pixel p) { return p.a; }));

    Glassfall burning(30, 30, {}, 3);
    paint(burning, 5, 5, Material::Wood);
    paint(burning, 4, 6, Material::Stone);
    paint(burning, 5, 6, Material::Fire);
    tick(burning, 1);
    assert(is(burning, 5, 5, Material::Fire));
    assert(is(burning, 4, 6, Material::Stone));
    tick(burning, 50);
    assert(is(burning, 4, 6, Material::Stone) && !burning.active());
    assert(std::ranges::none_of(burning.pixels(), [](Pixel p) {
        return p.r == static_cast<std::uint8_t>(Material::Fire) ||
               p.r == static_cast<std::uint8_t>(Material::Wood);
    }));
    burning.clear();
    assert(std::ranges::all_of(burning.pixels(), [](Pixel p) { return !p.a; }));

    Glassfall floating(30, 30, {}, 3);
    paint(floating, 5, 5, Material::Water);
    paint(floating, 5, 6, Material::Oil);
    tick(floating, 1);
    assert(is(floating, 5, 5, Material::Oil) && is(floating, 5, 6, Material::Water));

    Glassfall spreading(30, 30, {}, 3);
    paint(spreading, 5, 9, Material::Oil);
    tick(spreading, 1);
    assert(!at(spreading, 5, 9).a && is(spreading, 6, 9, Material::Oil));
    tick(spreading, 10);
    assert(!spreading.active() && is(spreading, 9, 9, Material::Oil));

    Glassfall oilFire(30, 30, {}, 3);
    paint(oilFire, 5, 5, Material::Oil);
    paint(oilFire, 5, 6, Material::Fire);
    tick(oilFire, 1);
    assert(is(oilFire, 5, 5, Material::Fire));
    tick(oilFire, 50);
    assert(!oilFire.active() && std::ranges::none_of(oilFire.pixels(), [](Pixel p) {
        return p.a && (p.r == static_cast<std::uint8_t>(Material::Oil) ||
                       p.r == static_cast<std::uint8_t>(Material::Fire));
    }));

    Glassfall melting(30, 30, {}, 3);
    paint(melting, 3, 5, Material::Ice);
    tick(melting, 1);
    assert(!melting.active() && is(melting, 3, 5, Material::Ice));
    paint(melting, 4, 5, Material::Fire);
    tick(melting, 1);
    assert(is(melting, 3, 5, Material::Water));
    assert(std::ranges::count_if(melting.pixels(), [](Pixel p) {
               return p.a && p.r == static_cast<std::uint8_t>(Material::Fire);
           }) == 1);

    Glassfall mirroredMelt(30, 30, {}, 3);
    paint(mirroredMelt, 4, 5, Material::Ice);
    tick(mirroredMelt, 1);
    paint(mirroredMelt, 3, 5, Material::Fire);
    tick(mirroredMelt, 1);
    assert(is(mirroredMelt, 4, 5, Material::Water));
    assert(std::ranges::count_if(mirroredMelt.pixels(), [](Pixel p) {
               return p.a && p.r == static_cast<std::uint8_t>(Material::Fire);
           }) == 1);

    Glassfall vapor(30, 30, {}, 3);
    paint(vapor, 5, 8, Material::Steam);
    assert(!vapor.advance(0) && is(vapor, 5, 8, Material::Steam));
    tick(vapor, 1);
    assert(!at(vapor, 5, 8).a && is(vapor, 5, 7, Material::Steam));
    tick(vapor, 74);
    assert(is(vapor, 5, 0, Material::Water));

    Glassfall cold(30, 30, {}, 3);
    paint(cold, 5, 4, Material::Ice);
    paint(cold, 5, 5, Material::Steam);
    tick(cold, 1);
    assert(is(cold, 5, 5, Material::Water) && is(cold, 5, 4, Material::Ice));

    Glassfall slow(30, 30, {}, 3);
    paint(slow, 5, 5, Material::Lava);
    tick(slow, 2);
    assert(is(slow, 5, 5, Material::Lava));
    tick(slow, 1);
    assert(!at(slow, 5, 5).a && is(slow, 5, 6, Material::Lava));

    Glassfall hot(30, 30, {}, 3);
    paint(hot, 5, 6, Material::Lava);
    paint(hot, 5, 5, Material::Wood);
    paint(hot, 6, 6, Material::Oil);
    tick(hot, 1);
    assert(is(hot, 5, 5, Material::Fire) && is(hot, 6, 6, Material::Fire));

    Glassfall quench(30, 30, {}, 3);
    paint(quench, 4, 5, Material::Water);
    paint(quench, 5, 5, Material::Lava);
    tick(quench, 1);
    assert(is(quench, 4, 5, Material::Steam) && is(quench, 5, 5, Material::Stone));
    tick(quench, 120);
    assert(!quench.active() && is(quench, 5, 5, Material::Stone));
    assert(std::ranges::count_if(quench.pixels(), [](Pixel p) {
               return p.a && p.r == static_cast<std::uint8_t>(Material::Water);
           }) == 1);

    Glassfall restingLava(30, 30, {}, 3);
    for (int x = 3; x <= 5; ++x)
        paint(restingLava, x, 6, Material::Stone);
    paint(restingLava, 3, 5, Material::Stone);
    paint(restingLava, 5, 5, Material::Stone);
    paint(restingLava, 4, 5, Material::Lava);
    tick(restingLava, 1);
    assert(!restingLava.active() && is(restingLava, 4, 5, Material::Lava));

    Glassfall coarse(30, 30, {}, 3), fine(30, 30, {}, 3);
    for (auto *game : {&coarse, &fine}) {
        paint(*game, 5, 8, Material::Fire);
        paint(*game, 1, 9, Material::Water);
        paint(*game, 8, 5, Material::Lava);
    }
    for (int i = 0; i < 10; ++i) {
        coarse.advance(1. / 30.);
        fine.advance(1. / 60.);
        fine.advance(1. / 60.);
    }
    assert(is(coarse, 5, 0, Material::Fire) && at(coarse, 5, 0).g > 0);
    for (std::size_t i = 0; i < coarse.pixels().size(); ++i) {
        const auto a = coarse.pixels()[i], b = fine.pixels()[i];
        assert(a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a);
    }
}
void glassfallFixturesAndTnt() {
    const auto paint = [](Glassfall &game, int x, int y, Material material) {
        const Point p{(x + .5f) * 3, (y + .5f) * 3};
        game.stroke(p, p, 1, material);
    };
    const auto at = [](const Glassfall &game, int x, int y) {
        return game.pixels()[y * game.columns() + x];
    };
    const auto is = [&](const Glassfall &game, int x, int y, Material material) {
        const auto p = at(game, x, y);
        return p.a && p.r == static_cast<std::uint8_t>(material);
    };
    const auto tick = [](Glassfall &game, int count) {
        for (int i = 0; i < count; ++i)
            game.advance(1. / 30.);
    };

    const std::vector<GlassfallFixture> overlap{
        {{9, 15, 9, 3}, 1, GlassfallSubstrate::Paper},
        {{15, 15, 9, 3}, 2, GlassfallSubstrate::Card},
    };
    Glassfall burn(30, 30, overlap, 3);
    paint(burn, 2, 5, Material::Stone);
    paint(burn, 3, 4, Material::Sand);
    paint(burn, 3, 5, Material::Fire);
    assert(burn.fixtures()[0].burning && !burn.fixtures()[1].burning);
    assert(burn.fixtures()[0].integrity == 255 && burn.fixtures()[1].integrity == 255);
    tick(burn, 10);
    assert(burn.fixtures()[0].integrity < 255 && !burn.fixtures()[0].destroyed);
    assert(is(burn, 3, 4, Material::Sand));
    tick(burn, 12);
    assert(burn.fixtures()[0].destroyed && !burn.fixtures()[1].destroyed);
    assert(!burn.obstacle(3, 5) && burn.obstacle(5, 5));
    assert(!is(burn, 3, 4, Material::Sand));
    tick(burn, 40);
    assert(!burn.active());
    burn.clear();
    assert(!burn.active() && burn.obstacle(3, 5) && burn.obstacle(5, 5));
    for (const auto &state : burn.fixtures())
        assert(state.integrity == 255 && !state.burning && !state.destroyed);

    const std::vector<GlassfallFixture> crossingBins{
        {{45, 45, 6, 6}, 30, GlassfallSubstrate::Paper},
        {{6, 6, 3, 3}, 31, GlassfallSubstrate::Photo},
    };
    Glassfall binned(96, 96, crossingBins, 3);
    paint(binned, 16, 16, Material::Fire);
    assert(binned.fixtures()[0].burning && !binned.fixtures()[1].burning);
    tick(binned, 21);
    assert(binned.fixtures()[0].destroyed && !binned.fixtures()[1].destroyed);
    assert(!binned.obstacle(15, 15) && !binned.obstacle(16, 16) && binned.obstacle(2, 2));

    const std::vector<GlassfallFixture> resistances{
        {{6, 15, 3, 3}, 10, GlassfallSubstrate::Paper},
        {{15, 15, 3, 3}, 11, GlassfallSubstrate::Photo},
        {{24, 15, 3, 3}, 12, GlassfallSubstrate::Card},
    };
    Glassfall resistance(36, 30, resistances, 3);
    paint(resistance, 2, 5, Material::Fire);
    paint(resistance, 5, 5, Material::Fire);
    paint(resistance, 8, 5, Material::Fire);
    tick(resistance, 25);
    assert(resistance.fixtures()[0].destroyed && !resistance.fixtures()[1].destroyed &&
           !resistance.fixtures()[2].destroyed);
    assert(resistance.fixtures()[1].integrity < resistance.fixtures()[2].integrity);
    tick(resistance, 40);
    assert(!resistance.active() &&
           std::ranges::all_of(resistance.fixtures(), [](const auto &f) { return f.destroyed; }));

    const std::vector<GlassfallFixture> components{
        {{12, 21, 12, 3}, 20, GlassfallSubstrate::Paper},
        {{24, 12, 6, 6}, 21, GlassfallSubstrate::Photo},
        {{30, 21, 6, 3}, 22, GlassfallSubstrate::Card},
        {{54, 54, 3, 3}, 23, GlassfallSubstrate::Paper},
    };
    Glassfall blast(60, 60, components, 3);
    for (int x = 11; x <= 13; ++x)
        paint(blast, x, 8, Material::Stone);
    paint(blast, 8, 7, Material::TNT);
    tick(blast, 1);
    assert(!blast.active() && is(blast, 8, 7, Material::TNT) && at(blast, 8, 7).g == 0);
    paint(blast, 8, 7, Material::Fire);
    assert(is(blast, 8, 7, Material::TNT) && at(blast, 8, 7).g != 0);
    tick(blast, 17);
    paint(blast, 12, 7, Material::Sand);
    tick(blast, 1);
    assert(blast.fixtures()[0].destroyed && blast.fixtures()[1].destroyed &&
           blast.fixtures()[2].destroyed && !blast.fixtures()[3].destroyed);
    assert(!blast.obstacle(4, 7) && !blast.obstacle(8, 4) && !blast.obstacle(10, 7) &&
           blast.obstacle(18, 18));
    assert(!at(blast, 12, 7).a && is(blast, 13, 7, Material::Sand));
    assert(components[0].id == 20 && components[0].bounds.x == 12 && components[1].id == 21 &&
           components[2].id == 22);
    blast.clear();
    assert(!blast.active() && blast.obstacle(4, 7) && blast.obstacle(8, 4) &&
           blast.obstacle(10, 7) && blast.obstacle(18, 18));
    assert(std::ranges::all_of(blast.fixtures(), [](const auto &f) {
        return f.integrity == 255 && !f.burning && !f.destroyed;
    }));

    Glassfall chain(120, 30, {}, 3);
    for (int x : {3, 9, 15, 21, 27})
        paint(chain, x, 5, Material::TNT);
    tick(chain, 1);
    assert(!chain.active());
    paint(chain, 3, 5, Material::Fire);
    tick(chain, 100);
    assert(!chain.active() && is(chain, 27, 5, Material::TNT) && !at(chain, 27, 5).g);
    for (int x : {3, 9, 15, 21})
        assert(!at(chain, x, 5).a);

    Glassfall lavaFuse(30, 30, {}, 3);
    paint(lavaFuse, 5, 5, Material::TNT);
    paint(lavaFuse, 5, 6, Material::Lava);
    tick(lavaFuse, 1);
    assert(is(lavaFuse, 5, 5, Material::TNT) && at(lavaFuse, 5, 5).g != 0);
    tick(lavaFuse, 30);
    assert(!is(lavaFuse, 5, 5, Material::TNT));
    assert(std::ranges::any_of(lavaFuse.pixels(), [](Pixel p) {
        return p.a && p.r == static_cast<std::uint8_t>(Material::Lava);
    }));
}

void projectilesAndReset() {
    const std::vector<Word> words{word(42, "abcdefgh", 120, 176, 8)};
    FuseClimb game(200, 200, words, 7);
    const auto initial = game.scene();
    const auto before = std::ranges::count_if(
        initial.terrain, [](const auto &cell) { return cell.message == 42 && cell.solid; });
    assert(before == 8);
    game.fire({150, 182});
    tick(game, 20);
    const auto after = game.scene();
    const auto broken = std::ranges::count_if(
        after.terrain, [](const auto &cell) { return cell.message == 42 && !cell.solid; });
    assert(broken >= 4 && broken < before && after.fuel == initial.fuel - 2);
    assert(words[0].text == "abcdefgh" && words[0].graphemes.size() == 8 &&
           words[0].graphemes[0].bounds.x == 120);
    game.reset();
    const auto restored = game.scene();
    assert(std::ranges::count_if(restored.terrain, [](const auto &cell) {
               return cell.message == 42 && cell.solid;
           }) == before);
    assert(restored.fuel == initial.fuel && restored.state == RunState::Playing);
}
void fallsThroughShotGap() {
    Word platform = word(43, "hello", 160, 150, 5);
    for (std::size_t i = 0; i < platform.graphemes.size(); ++i) {
        platform.graphemes[i].bounds.x = 160 + i * 8;
        platform.graphemes[i].bounds.width = 8;
    }
    const std::vector<Word> words{platform};
    FuseClimb intact(200, 200, words, 2), broken(200, 200, words, 2);
    intact.setMove(1);
    broken.setMove(1);
    intact.jump();
    broken.jump();
    tick(intact, 20);
    tick(broken, 20);
    broken.fire({164, 155});
    tick(intact, 7);
    tick(broken, 7);
    intact.setMove(0);
    broken.setMove(0);
    tick(intact, 35);
    tick(broken, 35);
    const auto standing = intact.scene(), fallen = broken.scene();
    const float standingFeet = standing.player.y + standing.player.height;
    const float fallenFeet = fallen.player.y + fallen.player.height;
    assert(standing.grounded && std::abs(standingFeet - 150) < .01f);
    assert(fallen.grounded && fallenFeet > standingFeet + 1);
    float floor = 200;
    for (const auto &cell : fallen.terrain)
        if (cell.message == 0 && !cell.scaffold && cell.solid && cell.bounds.y >= standingFeet &&
            fallen.player.x < cell.bounds.x + cell.bounds.width &&
            fallen.player.x + fallen.player.width > cell.bounds.x)
            floor = std::min(floor, cell.bounds.y);
    assert(std::abs(fallenFeet - floor) < .01f);
    assert(std::ranges::count_if(fallen.terrain, [](const auto &cell) {
               return cell.message == 43 && !cell.solid;
           }) >= 2);
}

void shootsThroughEmptyCourse() {
    const std::vector<Word> words{word(66, "abcdefgh", 84, 135, 8)};
    FuseClimb game(200, 200, words, 1);
    game.fire({100, 100});
    tick(game, 15);
    assert(std::ranges::count_if(game.scene().terrain, [](const auto &cell) {
               return cell.message == 66 && !cell.solid;
           }) >= 4);
}

void urlAndPreviewSupport() {
    const std::vector<Word> url{word(66, "https://example.invalid/path", 84, 120, 8)};
    const std::array support{SceneSupport{{70, 150, 60, 8}, 71}};
    FuseClimb shooting(200, 200, url, 1, {}, support);
    const auto initial = shooting.scene();
    shooting.fire({100, 90});
    tick(shooting, 20);
    const auto after = shooting.scene();
    assert(after.fuel == initial.fuel - 2);
    assert(std::ranges::count_if(after.terrain, [](const auto &cell) {
               return cell.message == 66 && !cell.solid;
           }) >= 4);
    assert(std::ranges::any_of(after.terrain, [](const auto &cell) {
        return cell.support && cell.solid && cell.bounds.x == 70 && cell.bounds.y == 150 &&
               cell.bounds.width == 60;
    }));
    assert(url[0].text == "https://example.invalid/path");

    auto wrappedUrl = word(67, "https://example.invalid/wrapped", 84, 135, 8);
    for (std::size_t i = 4; i < wrappedUrl.graphemes.size(); ++i) {
        wrappedUrl.graphemes[i].bounds.x = 84 + float(i - 4) * 4;
        wrappedUrl.graphemes[i].bounds.y = 105;
    }
    const std::array wrapped{wrappedUrl};
    FuseClimb wrappedGame(200, 200, wrapped, 1);
    wrappedGame.fire({92, 80});
    tick(wrappedGame, 20);
    assert(std::ranges::count_if(wrappedGame.scene().terrain, [](const auto &cell) {
               return cell.message == 67 && !cell.solid;
           }) == 4);
    wrappedGame.fire({92, 80});
    tick(wrappedGame, 20);
    assert(std::ranges::count_if(wrappedGame.scene().terrain, [](const auto &cell) {
               return cell.message == 67 && !cell.solid;
           }) == 8);

    FuseClimb landing(200, 200, {}, 1, {}, support);
    const auto scrap = landing.scene().scrap;
    assert(!landing.buildScaffold({100, 150}) && landing.scene().scrap == scrap);
    landing.jump();
    tick(landing, 60);
    const auto landed = landing.scene();
    assert(landed.grounded && std::abs(landed.player.y + landed.player.height - 150) < .01f);
    assert(std::ranges::any_of(landed.terrain, [](const auto &cell) {
        return cell.support && cell.solid && cell.bounds.y == 150;
    }));

    FuseClimb live(200, 200, {}, 1);
    const std::array arriving{SceneSupport{{20, 80, 40, 8}, 72}};
    assert(live.addLiveWords({}, {}, arriving));
    assert(!live.addLiveWords({}, {}, arriving));
    assert(std::ranges::any_of(live.scene().terrain,
                               [](const auto &cell) { return cell.support && cell.moving; }));
    tick(live, 40);
    assert(std::ranges::any_of(live.scene().terrain, [](const auto &cell) {
        return cell.support && cell.solid && !cell.moving && std::abs(cell.bounds.y - 80) < .01f;
    }));
}

void chromeSupportsAndRewards() {
    for (const auto kind : {SupportKind::Author, SupportKind::Clock, SupportKind::Reaction,
                            SupportKind::Quote, SupportKind::Separator, SupportKind::Bubble}) {
        const std::array support{SceneSupport{{90, 150, 20, 8}, 100, kind}};
        const std::array words{word(108, "abcdefgh", 84, 120, 8)};
        FuseClimb shooter(200, 200, words, 1, {}, support);
        shooter.fire({100, 100});
        tick(shooter, 20);
        assert(std::ranges::count_if(shooter.scene().terrain, [](const auto &cell) {
                   return cell.message == 108 && !cell.solid;
               }) >= 4);
        FuseClimb game(200, 200, {}, 1, {}, support);
        const int initialFuel = game.scene().fuel;
        const int initialScrap = game.scene().scrap;
        if (kind == SupportKind::Clock) {
            game.fire({0, 180});
            tick(game, 10);
        }
        game.jump();
        tick(game, 60);
        const auto landed = game.scene();
        assert(landed.grounded && std::abs(landed.player.y + landed.player.height - 150) < .01f);
        assert(std::ranges::any_of(landed.terrain, [&](const auto &cell) {
            return cell.support && cell.supportKind == kind && cell.solid && cell.bounds.x == 90 &&
                   cell.bounds.width == 20;
        }));
        const auto expected = kind == SupportKind::Clock || kind == SupportKind::Quote ||
                                      kind == SupportKind::Reaction
                                  ? FeedbackKind::Reward
                                  : FeedbackKind::Landing;
        assert(std::ranges::any_of(landed.feedback, [&](const auto &effect) {
            return effect.kind == expected && effect.supportKind == kind;
        }));
        if (kind == SupportKind::Clock)
            assert(landed.fuel == initialFuel - 2 + 30);
        if (kind == SupportKind::Quote)
            assert(landed.scrap == initialScrap + 1);
        const int fuel = landed.fuel, scrap = landed.scrap;
        game.jump();
        tick(game, 100);
        assert(game.scene().grounded && game.scene().fuel == fuel && game.scene().scrap == scrap);
    }

    const std::array separated{SceneSupport{{30, 150, 20, 8}, 101, SupportKind::Author},
                               SceneSupport{{150, 150, 20, 8}, 102, SupportKind::Clock}};
    FuseClimb gap(200, 200, {}, 1, {}, separated);
    const float floor = gap.scene().player.y + gap.scene().player.height;
    gap.jump();
    tick(gap, 60);
    assert(gap.scene().grounded &&
           std::abs(gap.scene().player.y + gap.scene().player.height - floor) < .01f);

    const std::array ordinary{SceneSupport{{90, 150, 20, 8}, 103, SupportKind::Author}};
    const std::array reaction{SceneSupport{{90, 150, 20, 8}, 104, SupportKind::Reaction}};
    FuseClimb normal(200, 200, {}, 1, {}, ordinary), boosted(200, 200, {}, 1, {}, reaction);
    normal.jump();
    boosted.jump();
    tick(normal, 60);
    tick(boosted, 60);
    assert(normal.scene().grounded && boosted.scene().grounded);
    normal.jump();
    boosted.jump();
    float ordinaryTop = normal.scene().player.y, boostedTop = boosted.scene().player.y;
    for (int i = 0; i < 32; ++i) {
        tick(normal, 1);
        tick(boosted, 1);
        ordinaryTop = std::min(ordinaryTop, normal.scene().player.y);
        boostedTop = std::min(boostedTop, boosted.scene().player.y);
    }
    assert(boostedTop < ordinaryTop - 15);
}

void resetRestoresEntireCourse() {
    const std::array words{word(106, "test", 120, 176, 4)};
    const std::array avatar{AvatarTarget{{160, 174, 16, 16}, 107}};
    FuseClimb game(200, 200, words, 1, avatar);
    const auto initial = game.scene();
    const int initialFuel = initial.fuel, initialScrap = initial.scrap;
    const auto initialPlayer = initial.player;
    game.fire({130, 182});
    tick(game, 10);
    assert(std::ranges::any_of(
        game.scene().terrain, [](const auto &cell) { return cell.message == 106 && !cell.solid; }));
    game.fire({168, 182});
    tick(game, 15);
    assert(game.scene().avatars.front().health == 2);
    const auto player = game.scene().player;
    assert(game.buildScaffold({player.x + player.width / 2, player.y + player.height - 38}));
    assert(
        std::ranges::any_of(game.scene().terrain, [](const auto &cell) { return cell.scaffold; }));
    assert(game.scene().fuel < initialFuel);
    game.reset();
    const auto restored = game.scene();
    assert(restored.state == RunState::Playing && restored.fuel == initialFuel &&
           restored.scrap == initialScrap && restored.avatars.front().health == 3 &&
           restored.player.x == initialPlayer.x && restored.player.y == initialPlayer.y);
    assert(std::ranges::none_of(restored.terrain, [](const auto &cell) { return cell.scaffold; }));
    assert(std::ranges::count_if(restored.terrain, [](const auto &cell) {
               return cell.message == 106 && cell.solid;
           }) == 4);
}

void avatarLandingAndRemoval() {
    const std::array avatar{AvatarTarget{{90, 150, 20, 12}, 105}};
    FuseClimb game(200, 200, {}, 1, avatar);
    game.jump();
    tick(game, 60);
    const auto landed = game.scene();
    assert(landed.grounded && std::abs(landed.player.y + landed.player.height - 150) < .01f);
    assert(std::ranges::any_of(landed.feedback, [](const auto &effect) {
        return effect.kind == FeedbackKind::Landing && effect.supportKind == SupportKind::Avatar;
    }));
    game.jump();
    tick(game, 5);
    assert(game.scene().player.y + game.scene().player.height < 150);
    tick(game, 75);
    assert(game.scene().grounded &&
           std::abs(game.scene().player.y + game.scene().player.height - 150) < .01f);
    const int initialFuel = game.scene().fuel;
    for (int remaining = 2; remaining >= 0; --remaining) {
        game.fire({100, 158});
        tick(game, 10);
        assert(game.scene().avatars.front().health == remaining &&
               game.scene().fuel == initialFuel - (3 - remaining) * 6);
    }
    tick(game, 50);
    const auto fallen = game.scene();
    assert(fallen.avatars.front().health == 0 && fallen.grounded &&
           fallen.player.y + fallen.player.height > 150);
}

void pickupsAndBomb() {
    const std::vector<Word> common{word(30, "the", 120, 176, 3)};
    FuseClimb refuel(200, 200, common, 9);
    const auto initialFuel = refuel.scene().fuel;
    assert(refuel.scene().pickups.empty());
    refuel.fire({140, 182});
    tick(refuel, 10);
    assert(refuel.scene().pickups.size() == 1 &&
           refuel.scene().pickups.front().kind == PickupKind::Fuel &&
           refuel.scene().fuel == initialFuel - 2);
    refuel.setMove(1);
    tick(refuel, 4);
    assert(refuel.scene().pickups.empty() && refuel.scene().fuel == initialFuel - 2 + 65);

    FuseClimb normal(200, 200, {}, 9);
    const std::vector<Word> initial{word(31, "jump", 120, 176)};
    FuseClimb boosted(200, 200, initial, 9);
    assert(boosted.scene().pickups.empty());
    boosted.fire({140, 182});
    tick(boosted, 10);
    assert(boosted.scene().pickups.size() == 1 &&
           boosted.scene().pickups.front().kind == PickupKind::Jump);
    boosted.setMove(1);
    tick(boosted, 4);
    boosted.setMove(0);
    assert(boosted.scene().pickups.empty());
    normal.jump();
    boosted.jump();
    float normalTop = normal.scene().player.y, boostedTop = boosted.scene().player.y;
    for (int i = 0; i < 32; ++i) {
        tick(normal, 1);
        tick(boosted, 1);
        normalTop = std::min(normalTop, normal.scene().player.y);
        boostedTop = std::min(boostedTop, boosted.scene().player.y);
    }
    assert(boostedTop < normalTop - 20);

    FuseClimb bomb(200, 200, {}, 11);
    const auto live = word(77, "boom", 120, 176);
    Word second = word(77, "boom", 130, 176);
    second.id = 1;
    const std::array row{live, second};
    assert(bomb.addLiveWords(row));
    assert(!bomb.addLiveWords(row) && bomb.scene().hazards.empty());
    tick(bomb, 30);
    bomb.fire({140, 182});
    tick(bomb, 10);
    assert(bomb.scene().hazards.size() == 1 &&
           bomb.scene().hazards.front().kind == HazardKind::Bomb);
    bomb.fire({150, 182});
    tick(bomb, 10);
    assert(bomb.scene().hazards.size() == 1);
    tick(bomb, 80);
    assert(bomb.scene().state == RunState::Dead);
    const auto stopped = bomb.scene().progress.elapsedSeconds;
    bomb.jump();
    tick(bomb, 8);
    assert(bomb.scene().progress.elapsedSeconds == stopped);
    bomb.reset();
    tick(bomb, 1);
    assert(bomb.scene().state == RunState::Playing && bomb.scene().hazards.empty() &&
           bomb.scene().grounded);
}
void blockedThenCut() {
    Word barrier = word(33, "abcdefgh", 84, 160, 8);
    for (auto &glyph : barrier.graphemes)
        glyph.bounds.height = 8;
    const std::vector<Word> words{barrier};
    FuseClimb game(200, 200, words, 3);
    game.jump();
    tick(game, 20);
    assert(game.scene().player.y >= 168);
    tick(game, 50);
    assert(game.scene().grounded);
    game.fire({100, 150});
    tick(game, 10);
    assert(std::ranges::count_if(game.scene().terrain, [](const auto &cell) {
               return cell.message == 33 && !cell.solid;
           }) >= 4);
    game.jump();
    tick(game, 20);
    assert(game.scene().player.y < 150);
}

void floorAndThrust() {
    FuseClimb game(400, 2000, {}, 1);
    const auto initial = game.scene();
    assert(initial.fuel >= 300);
    assert(initial.terrain.size() == 1);
    const auto &floor = initial.terrain.front();
    assert(floor.message == 0 && !floor.scaffold && floor.solid && floor.bounds.x <= 0 &&
           floor.bounds.x + floor.bounds.width >= 400 && floor.bounds.y >= 1990);

    game.setMove(-1);
    tick(game, 300);
    assert(game.scene().grounded && game.scene().player.x <= 1);
    game.setMove(1);
    tick(game, 600);
    assert(game.scene().grounded && game.scene().player.x + game.scene().player.width >= 399);
    game.setMove(0);

    const auto beforeThrust = game.scene();
    game.setThrust(true);
    tick(game, 45);
    const auto lifted = game.scene();
    assert(lifted.thrusting && lifted.player.y < beforeThrust.player.y - 20 &&
           lifted.fuel < beforeThrust.fuel && lifted.fuel > 0);
    game.setThrust(false);
    tick(game, 1);
    const auto released = game.scene();
    assert(!released.thrusting && released.fuel == lifted.fuel);
    tick(game, 30);
    assert(!game.scene().thrusting && game.scene().fuel == released.fuel);
    game.setThrust(true);
    for (int i = 0; i < 10; ++i) {
        game.fire({0, game.scene().player.y});
        tick(game, 20);
    }
    const auto sustained = game.scene();
    assert(sustained.thrusting && sustained.fuel > 100 && sustained.fuel < released.fuel - 20);
    const int limit = initial.fuel * 10;
    for (int i = 0; i < limit && game.scene().fuel > 0; ++i)
        tick(game, 1);
    tick(game, 1);
    assert(game.scene().fuel == 0 && !game.scene().thrusting);
    const auto depleted = game.scene();
    assert(!game.advance(0));
    assert(game.scene().fuel == depleted.fuel && game.scene().player.y == depleted.player.y);
    tick(game, 10);
    assert(game.scene().fuel == 0 && !game.scene().thrusting);
    game.setThrust(false);
}

void buildAndClimb() {
    const auto pointAbove = [](const ClimbScene &scene) {
        return Point{scene.player.x + scene.player.width / 2,
                     scene.player.y + scene.player.height - 38};
    };
    const auto landAbove = [](FuseClimb &game) {
        const auto start = game.scene();
        const float feet = start.player.y + start.player.height;
        game.jump();
        for (int i = 0; i < 120; ++i) {
            tick(game, 1);
            const auto now = game.scene();
            if (now.state == RunState::Won ||
                (now.grounded && now.player.y + now.player.height < feet - 1))
                return;
        }
        assert(false && "jump did not land on the built scaffold");
    };

    FuseClimb basic(200, 200, {}, 1);
    const auto initial = basic.scene();
    const auto target = pointAbove(initial);
    const auto ghost = basic.scaffoldPreview(target);
    assert(ghost && ghost->width > 0 && ghost->width <= 36 && ghost->height > 0);
    assert(!basic.buildScaffold({-1, -1}) && basic.scene().scrap == initial.scrap);
    assert(!basic.buildScaffold({10, 10}) && basic.scene().scrap == initial.scrap);
    assert(!basic.buildScaffold({initial.player.x + initial.player.width / 2,
                                 initial.player.y + initial.player.height / 2}) &&
           basic.scene().scrap == initial.scrap);
    assert(basic.buildScaffold(target) && basic.scene().scrap == initial.scrap - 1);
    assert(!basic.buildScaffold(target) && basic.scene().scrap == initial.scrap - 1);
    const std::array avatar{AvatarTarget{{90, target.y, 20, 8}, 1}};
    FuseClimb occupied(200, 200, {}, 1, avatar);
    const auto beforeOccupied = occupied.scene().scrap;
    assert(!occupied.buildScaffold(target) && occupied.scene().scrap == beforeOccupied);
    landAbove(basic);
    const auto landed = basic.scene();
    assert(landed.grounded && std::abs(landed.player.y + landed.player.height - ghost->y) < .01f);
    assert(std::ranges::any_of(landed.terrain, [&](const auto &cell) {
        return cell.scaffold && cell.solid && std::abs(cell.bounds.y - ghost->y) < .01f;
    }));
    const auto selected = basic.scaffoldAt(target);
    assert(selected && !selected->reclaimable);
    assert(basic.reclaimScaffold(target) == ReclaimResult::InUse);
    assert(basic.scene().scrap == initial.scrap - 1);
    basic.jump();
    tick(basic, 1);
    assert(basic.scaffoldAt(target)->reclaimable);
    assert(basic.reclaimScaffold(target) == ReclaimResult::Recovered);
    assert(basic.scene().scrap == initial.scrap);
    assert(basic.reclaimScaffold(target) == ReclaimResult::Missing);
    assert(basic.reclaimScaffold({5, 192}) == ReclaimResult::Missing);
    assert(basic.scene().scrap == initial.scrap && basic.scene().progress.usedScaffold);

    const std::array neighbor{SceneSupport{{110, 154, 20, 4}, 333, SupportKind::Preview}};
    FuseClimb mixed(200, 200, {}, 1, {}, neighbor);
    assert(mixed.buildScaffold({92, 154}));
    mixed.jump();
    tick(mixed, 10);
    mixed.setMove(1);
    tick(mixed, 4);
    mixed.setMove(0);
    for (int i = 0; i < 120 && !mixed.scene().grounded; ++i)
        tick(mixed, 1);
    assert(mixed.scene().grounded);
    assert(mixed.scaffoldAt({92, 154})->reclaimable);
    assert(mixed.reclaimScaffold({92, 154}) == ReclaimResult::Recovered);
    assert(std::ranges::any_of(mixed.scene().terrain, [](const auto &cell) {
        return cell.support && cell.supportId == 333 && cell.solid;
    }));

    FuseClimb reach(400, 200, {}, 1);
    const Point distant{200, 154};
    const int reachScrap = reach.scene().scrap;
    assert(reach.buildScaffold(distant));
    reach.setMove(1);
    tick(reach, 50);
    reach.setMove(0);
    assert(!reach.scaffoldAt(distant));
    assert(reach.reclaimScaffold(distant) == ReclaimResult::Missing);
    assert(reach.scene().scrap == reachScrap - 1);
    reach.setMove(-1);
    tick(reach, 50);
    reach.setMove(0);
    assert(reach.scaffoldAt(distant)->reclaimable);
    assert(reach.reclaimScaffold(distant) == ReclaimResult::Recovered);
    assert(reach.scene().scrap == reachScrap);

    FuseClimb tall(200, 1600, {}, 1);
    for (int i = 0; i < 50 && tall.scene().state == RunState::Playing; ++i) {
        const auto scene = tall.scene();
        assert(scene.scrap > 0 && tall.buildScaffold(pointAbove(scene)));
        landAbove(tall);
    }
    assert(tall.scene().state == RunState::Won);

    FuseClimb empty(200, 1600, {}, 1);
    const float floor = empty.scene().player.y + empty.scene().player.height;
    for (const float x : {60.f, 140.f})
        for (const float offset : {24.f, 29.f, 34.f, 39.f})
            assert(empty.buildScaffold({x, floor - offset}));
    for (int i = 0; i < 50 && empty.scene().scrap > 0; ++i) {
        assert(empty.scene().state == RunState::Playing);
        assert(empty.buildScaffold(pointAbove(empty.scene())));
        landAbove(empty);
    }
    const auto exhausted = empty.scene();
    assert(exhausted.state == RunState::Playing && exhausted.scrap == 0);
    assert(!empty.buildScaffold(pointAbove(exhausted)) && empty.scene().scrap == 0);
}

void jumpGraceAndBuffer() {
    const auto leaveSeat = [] {
        FuseClimb game(200, 200, {}, 1);
        assert(game.buildScaffold({100, 154}));
        game.jump();
        bool landed = false;
        for (int i = 0; i < 120; ++i) {
            tick(game, 1);
            const auto scene = game.scene();
            if (scene.grounded && std::abs(scene.player.y + scene.player.height - 154) < .01f) {
                landed = true;
                break;
            }
        }
        assert(landed);
        game.setMove(1);
        for (int i = 0; i < 30 && game.scene().grounded; ++i)
            tick(game, 1);
        assert(!game.scene().grounded);
        game.setMove(0);
        return game;
    };

    auto grace = leaveSeat();
    tick(grace, 5);
    grace.jump();
    tick(grace, 1);
    assert(grace.scene().velocity.y < 0);

    auto expired = leaveSeat();
    tick(expired, 6);
    expired.jump();
    tick(expired, 1);
    assert(expired.scene().velocity.y > 0);

    auto buffered = leaveSeat();
    tick(buffered, 7);
    for (int i = 0; i < 60 && 192 - buffered.scene().player.y - buffered.scene().player.height > 8;
         ++i)
        tick(buffered, 1);
    assert(!buffered.scene().grounded);
    buffered.jump();
    bool bounced = false;
    for (int i = 0; i < 6; ++i) {
        tick(buffered, 1);
        if (buffered.scene().velocity.y < 0) {
            bounced = true;
            break;
        }
    }
    assert(bounced && !buffered.scene().grounded);

    auto early = leaveSeat();
    tick(early, 7);
    early.jump();
    for (int i = 0; i < 90 && !early.scene().grounded; ++i)
        tick(early, 1);
    assert(early.scene().grounded);
    tick(early, 2);
    assert(early.scene().grounded && early.scene().velocity.y == 0);

    FuseClimb single(200, 200, {}, 1);
    single.jump();
    tick(single, 1);
    const auto firstVelocity = single.scene().velocity.y;
    single.jump();
    tick(single, 1);
    assert(single.scene().velocity.y > firstVelocity);
    for (int i = 0; i < 120 && !single.scene().grounded; ++i)
        tick(single, 1);
    assert(single.scene().grounded);
    tick(single, 2);
    assert(single.scene().grounded);
    single.reset();
    tick(single, 1);
    assert(single.scene().grounded && single.scene().velocity.y == 0);
}

void runRecords() {
    const auto finishJump = [](FuseClimb &game) {
        game.jump();
        for (int i = 0; i < 120 && game.scene().state == RunState::Playing; ++i)
            tick(game, 1);
        assert(game.scene().state == RunState::Won);
    };

    FuseClimb game(200, 48, {}, 1);
    tick(game, 120);
    assert(!game.scene().progress.started && game.scene().progress.elapsedSeconds == 0);
    game.setMove(1);
    tick(game, 2);
    game.setMove(0);
    finishJump(game);
    const auto slow = game.scene().progress;
    assert(slow.started && slow.ranked && slow.newBest && slow.bestSeconds &&
           slow.elapsedSeconds == *slow.bestSeconds);
    assert(slow.noThrustMedal && slow.noScaffoldMedal && slow.bestNoThrustMedal &&
           slow.bestNoScaffoldMedal);
    tick(game, 10);
    assert(game.scene().progress.elapsedSeconds == slow.elapsedSeconds);
    game.reset();
    assert(!game.scene().progress.started && game.scene().progress.bestSeconds == slow.bestSeconds);
    finishJump(game);
    const auto fast = game.scene().progress;
    assert(fast.newBest && fast.bestSeconds && *fast.bestSeconds < *slow.bestSeconds);
    game.reset();
    finishJump(game);
    assert(!game.scene().progress.newBest && game.scene().progress.bestSeconds == fast.bestSeconds);

    const std::array late{word(500, "late", 20, 20)};
    const auto finished = game.scene().progress;
    assert(game.addLiveWords(late, {}, {}, false));
    assert(game.scene().progress.bestSeconds == finished.bestSeconds &&
           game.scene().progress.noThrustMedal == finished.noThrustMedal &&
           game.scene().progress.newBest == finished.newBest);
    game.reset();
    assert(!game.scene().progress.bestSeconds && !game.scene().progress.bestNoThrustMedal &&
           game.scene().progress.ranked);
    finishJump(game);
    const auto currentBest = game.scene().progress.bestSeconds;
    assert(currentBest);
    game.reset();
    game.setMove(1);
    tick(game, 1);
    game.setMove(0);
    assert(!game.addLiveWords(late, {}, {}, false));
    assert(game.scene().progress.ranked && game.scene().progress.bestSeconds == currentBest);
    const std::array newer{word(501, "new", 30, 20)};
    assert(game.addLiveWords(newer, {}, {}, false));
    assert(!game.scene().progress.ranked && !game.scene().progress.bestSeconds);
    finishJump(game);
    const auto unranked = game.scene().progress;
    assert(!unranked.ranked && !unranked.bestSeconds && !unranked.newBest &&
           unranked.noThrustMedal && unranked.noScaffoldMedal);
    game.reset();
    assert(game.scene().progress.ranked);
    finishJump(game);
    assert(game.scene().progress.bestSeconds);
    game.reset();
    const std::array beforeStart{word(502, "more", 40, 20)};
    assert(game.addLiveWords(beforeStart, {}, {}, false));
    assert(!game.scene().progress.started && game.scene().progress.ranked &&
           !game.scene().progress.bestSeconds);
    finishJump(game);
    assert(game.scene().progress.bestSeconds);

    FuseClimb aided(200, 100, {}, 1);
    assert(aided.buildScaffold({100, 54}));
    assert(aided.reclaimScaffold({100, 54}) == ReclaimResult::Recovered);
    aided.setThrust(true);
    for (int i = 0; i < 120 && aided.scene().state == RunState::Playing; ++i)
        tick(aided, 1);
    assert(aided.scene().state == RunState::Won);
    assert(aided.scene().progress.usedScaffold && aided.scene().progress.usedThrust &&
           !aided.scene().progress.noScaffoldMedal && !aided.scene().progress.noThrustMedal);
}

void avatarArmorAndDrops() {
    const std::array avatar{AvatarTarget{{140, 174, 16, 16}, 17}};
    const Point aim{148, 182};
    const std::vector<Word> shield{word(40, "test", 120, 176, 4)};
    FuseClimb blocked(200, 200, shield, 1, avatar);
    const auto beforeBlocked = blocked.scene();
    blocked.fire(aim);
    tick(blocked, 10);
    const auto afterBlocked = blocked.scene();
    assert(afterBlocked.avatars.front().health == 3 &&
           afterBlocked.fuel == beforeBlocked.fuel - 2 &&
           afterBlocked.scrap == beforeBlocked.scrap + 1);
    assert(std::ranges::any_of(afterBlocked.terrain,
                               [](const auto &cell) { return cell.message == 40 && !cell.solid; }));
    blocked.fire(aim);
    tick(blocked, 10);
    assert(blocked.scene().avatars.front().health == 2 &&
           blocked.scene().fuel == beforeBlocked.fuel - 8);

    const std::array nearest{AvatarTarget{{130, 174, 12, 16}, 30},
                             AvatarTarget{{160, 174, 12, 16}, 31}};
    FuseClimb ray(200, 200, {}, 1, nearest);
    const int rayFuel = ray.scene().fuel;
    ray.fire({180, 182});
    tick(ray, 15);
    assert(ray.scene().avatars[0].health == 2 && ray.scene().avatars[1].health == 3 &&
           ray.scene().fuel == rayFuel - 6);

    FuseClimb poor(200, 200, {}, 1, avatar);
    const int maxShots = poor.scene().fuel / 2;
    for (int i = 0; i < maxShots && poor.scene().fuel > 4; ++i) {
        poor.fire({0, 182});
        tick(poor, 20);
    }
    const int remaining = poor.scene().fuel;
    assert(remaining >= 2 && remaining <= 4);
    poor.fire(aim);
    tick(poor, 10);
    assert(poor.scene().fuel == remaining - 2 && poor.scene().avatars.front().health == 3 &&
           poor.scene().pickups.empty());

    std::array<bool, 3> seen{};
    for (std::uint64_t seed = 1; seed <= 64 && !std::ranges::all_of(seen, [](bool v) { return v; });
         ++seed) {
        FuseClimb game(200, 200, {}, seed, avatar);
        const auto initial = game.scene();
        for (int remaining = 2; remaining >= 0; --remaining) {
            const int fuel = game.scene().fuel;
            game.fire(aim);
            assert(game.scene().fuel == fuel - 2);
            tick(game, 10);
            assert(game.scene().avatars.front().health == remaining &&
                   game.scene().fuel == fuel - 6);
        }
        assert(game.scene().pickups.size() == 1);
        const auto kind = game.scene().pickups.front().kind;
        const int index = kind == PickupKind::FuelCore     ? 0
                          : kind == PickupKind::ShieldCore ? 1
                          : kind == PickupKind::ScrapCore  ? 2
                                                           : -1;
        assert(index >= 0);
        game.fire(aim);
        tick(game, 20);
        assert(game.scene().avatars.front().health == 0 && game.scene().pickups.size() == 1);
        const auto beforePickup = game.scene();
        for (int i = 0; i < 120 && !game.scene().pickups.empty(); ++i) {
            const auto scene = game.scene();
            const float playerCenter = scene.player.x + scene.player.width / 2;
            const auto &drop = scene.pickups.front().bounds;
            const float difference = drop.x + drop.width / 2 - playerCenter;
            game.setMove(difference > 2 ? 1 : difference < -2 ? -1 : 0);
            tick(game, 1);
        }
        game.setMove(0);
        const auto afterPickup = game.scene();
        assert(afterPickup.pickups.empty());
        if (kind == PickupKind::FuelCore)
            assert(afterPickup.fuel == std::min(480, beforePickup.fuel + 160));
        else if (kind == PickupKind::ShieldCore)
            assert(afterPickup.shields == beforePickup.shields + 2);
        else
            assert(afterPickup.scrap == std::min(FuseClimb::scrapCapacity, beforePickup.scrap + 8));
        seen[index] = true;
        game.reset();
        const auto reset = game.scene();
        assert(reset.avatars.front().health == 3 && reset.pickups.empty() &&
               reset.fuel == initial.fuel && reset.shields == initial.shields &&
               reset.scrap == initial.scrap);
    }
    assert(std::ranges::all_of(seen, [](bool value) { return value; }));
    assert(avatar[0].id == 17 && avatar[0].bounds.x == 140 && shield[0].text == "test");
}

void climbAndLiveBounds() {
    FuseClimb first(200, 200, {}, 1), second(200, 200, {}, 1);
    first.setMove(.5f);
    second.setMove(.5f);
    first.jump();
    second.jump();
    for (int i = 0; i < 60; ++i)
        first.advance(1. / 60.);
    for (int i = 0; i < 30; ++i)
        second.advance(1. / 30.);
    assert(std::abs(first.scene().player.x - second.scene().player.x) < .001f &&
           std::abs(first.scene().player.y - second.scene().player.y) < .001f);

    FuseClimb live(200, 200, {}, 3);
    Word oversized = word(999, "overflow", 10, 50);
    oversized.graphemes.resize(5000, oversized.graphemes.front());
    const auto beforeCap = live.scene().terrain.size();
    assert(!live.addLiveWords({&oversized, 1}) && live.scene().terrain.size() == beforeCap);
    const auto acceptedWord = word(999, "accepted", 10, 50);
    assert(live.addLiveWords({&acceptedWord, 1}));
    const auto duplicateWord = word(998, "duplicate", 30, 50);
    const std::array duplicateRow{duplicateWord, duplicateWord};
    const auto beforeDuplicate = live.scene().terrain.size();
    assert(!live.addLiveWords(duplicateRow));
    assert(live.scene().terrain.size() == beforeDuplicate);
    assert(live.addLiveWords({&duplicateWord, 1}));
    const auto player = live.scene().player;
    Word crossing{
        100,
        "ordinary",
        {{{player.x, player.y, player.width, player.height}, 0, 1}, {{10, 50, 4, 12}, 1, 2}}};
    const auto beforeCrossing = live.scene().terrain.size();
    assert(!live.addLiveWords({&crossing, 1}));
    assert(live.scene().terrain.size() == beforeCrossing);
    const auto admitted = word(100, "ordinary", 10, 50);
    assert(live.addLiveWords({&admitted, 1}));
    assert(!live.addLiveWords({&admitted, 1}));
    auto firstWord = word(101, "first", 30, 60);
    auto secondWord = word(101, "second", 70, 74);
    secondWord.id = 1;
    const std::array liveRow{firstWord, secondWord};
    assert(live.addLiveWords(liveRow));
    const auto rowCell = [&](float x) {
        const auto cells = live.scene().terrain;
        const auto pos = std::ranges::find_if(
            cells, [=](const auto &cell) { return cell.message == 101 && cell.bounds.x == x; });
        assert(pos != cells.end());
        return *pos;
    };
    const auto firstBefore = rowCell(30), secondBefore = rowCell(70);
    tick(live, 6);
    const auto firstAfter = rowCell(30), secondAfter = rowCell(70);
    assert(firstAfter.moving && secondAfter.moving);
    assert(std::abs((firstAfter.bounds.y - firstBefore.bounds.y) -
                    (secondAfter.bounds.y - secondBefore.bounds.y)) < .001f);
    assert(std::abs((secondAfter.bounds.y - firstAfter.bounds.y) - 14) < .001f &&
           firstAfter.bounds.x == 30 && secondAfter.bounds.x == 70);
    const auto scene = live.scene();
    assert(scene.player.x == player.x && scene.player.y == player.y);
    const auto moving =
        std::ranges::find_if(scene.terrain, [](const auto &cell) { return cell.message == 100; });
    assert(moving != scene.terrain.end() && moving->moving);
    const float start = moving->bounds.y;
    assert(!live.advance(0));
    assert(std::ranges::find_if(live.scene().terrain, [](const auto &cell) {
               return cell.message == 100;
           })->bounds.y == start);
    tick(live, 6);
    const auto falling = std::ranges::find_if(live.scene().terrain,
                                              [](const auto &cell) { return cell.message == 100; });
    assert(falling->moving && falling->bounds.y > start);
    tick(live, 30);
    assert(!std::ranges::find_if(live.scene().terrain, [](const auto &cell) {
                return cell.message == 100;
            })->moving);
    const auto accepted =
        std::ranges::count_if(scene.terrain, [](const auto &cell) { return cell.message == 100; });
    assert(accepted == 1);
    int added = 0;
    for (int i = 0; i < 600; ++i) {
        const auto next = word(102 + i, "the", 10, 50);
        added += live.addLiveWords({&next, 1});
    }
    assert(added > 0 && added < 600);
    assert(live.scene().terrain.size() <= 4096);

    FuseClimb safe(200, 200, {}, 4);
    const auto incoming = word(901, "the", 130, 165);
    assert(safe.addLiveWords({&incoming, 1}));
    safe.setMove(1);
    tick(safe, 12);
    safe.setMove(0);
    tick(safe, 30);
    auto ledge = std::ranges::find_if(safe.scene().terrain,
                                      [](const auto &cell) { return cell.message == 901; });
    assert(ledge != safe.scene().terrain.end() && ledge->moving &&
           std::abs(ledge->bounds.y - 165) < .01f);
    assert(safe.scene().player.y == player.y);
    safe.setMove(-1);
    tick(safe, 20);
    ledge = std::ranges::find_if(safe.scene().terrain,
                                 [](const auto &cell) { return cell.message == 901; });
    assert(!ledge->moving);
}
} // namespace

int main() {
    glassfall();
    glassfallMaterials();
    glassfallFixturesAndTnt();
    projectilesAndReset();
    fallsThroughShotGap();
    shootsThroughEmptyCourse();
    urlAndPreviewSupport();
    chromeSupportsAndRewards();
    avatarLandingAndRemoval();
    resetRestoresEntireCourse();
    pickupsAndBomb();
    blockedThenCut();
    floorAndThrust();
    buildAndClimb();
    jumpGraceAndBuffer();
    runRecords();
    avatarArmorAndDrops();
    climbAndLiveBounds();
}
