#include "games/breakout.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>

using namespace blast::games;

namespace {
void tick(Breakout &game, int count) {
    for (int i = 0; i < count; ++i)
        game.advance(1. / 120.);
}
bool event(const Breakout &game, BreakoutEventKind kind) {
    return std::ranges::any_of(game.scene().events,
                               [=](const auto &value) { return value.kind == kind; });
}
void firstImpactAndReset() {
    const std::array elements{
        BreakoutElement{11, {80, 135, 40, 1}, BreakoutKind::Glyph},
        BreakoutElement{12, {80, 60, 40, 4}, BreakoutKind::Avatar},
        BreakoutElement{11, {130, 135, 20, 1}, BreakoutKind::Glyph},
    };
    Breakout game(200, 200, elements);
    assert(!game.active() && !game.advance(1));
    const auto preview = game.preview(BallKind::Spark, {100, 0});
    assert(preview && game.scene().balls.empty() && preview->velocity.y < 0);
    assert(game.serve(BallKind::Spark, {100, 0}));
    assert(game.advance(.2));
    const auto scene = game.scene();
    assert(scene.elements[0].health == 1 && scene.elements[2].health == 1);
    assert(scene.elements[1].health == scene.elements[1].maxHealth);
    assert(scene.balls.size() == 1 && scene.balls[0].velocity.y > 0);
    assert(event(game, BreakoutEventKind::Impact));
    tick(game, 1);
    assert(game.scene().elements[0].health == 1);
    for (int i = 0; i < 180 && game.scene().elements[0].health; ++i)
        tick(game, 1);
    assert(game.scene().elements[0].health == 0 && game.scene().elements[2].health == 0);
    assert(game.scene().elements[1].health == game.scene().elements[1].maxHealth);
    assert(game.scene().tokens.size() == 1 && event(game, BreakoutEventKind::Destroy));
    game.reset();
    const auto reset = game.scene();
    assert(reset.elements[0].health == reset.elements[0].maxHealth &&
           reset.elements[2].health == reset.elements[2].maxHealth);
    assert(reset.balls.empty() && reset.tokens.empty() && reset.events.empty() && !game.active());
}
void ballTypesAndBurn() {
    const std::array avatar{BreakoutElement{201, {75, 75, 50, 8}, BreakoutKind::Avatar}};
    Breakout spark(200, 200, avatar), heavy(200, 200, avatar), ember(200, 200, avatar);
    const auto fast = spark.preview(BallKind::Spark, {100, 0});
    const auto core = heavy.preview(BallKind::Heavy, {100, 0});
    const auto fire = ember.preview(BallKind::Ember, {100, 0});
    assert(fast && core && fire && -fast->velocity.y > -fire->velocity.y &&
           -fire->velocity.y > -core->velocity.y && core->damage > fast->damage && fire->ignites);
    assert(spark.serve(BallKind::Spark, {100, 0}));
    assert(heavy.serve(BallKind::Heavy, {100, 0}));
    assert(ember.serve(BallKind::Ember, {100, 0}));
    for (int i = 0; i < 120 && (spark.scene().elements[0].health == 5 ||
                                heavy.scene().elements[0].health == 5 ||
                                ember.scene().elements[0].health == 5);
         ++i) {
        tick(spark, 1);
        tick(heavy, 1);
        tick(ember, 1);
    }
    assert(spark.scene().elements[0].health == 4 && heavy.scene().elements[0].health == 3);
    assert(ember.scene().elements[0].health == 4 && ember.scene().elements[0].burn > 0);
    ember.setPaddle(20);
    tick(ember, 15);
    assert(ember.scene().elements[0].health == 4 && ember.scene().elements[0].burn > 0);
    for (int i = 0; i < 300 && ember.scene().elements[0].health; ++i)
        tick(ember, 1);
    assert(ember.scene().elements[0].health == 0 && ember.scene().elements[0].burn == 0);
    assert(ember.scene().tokens.size() == 1 && event(ember, BreakoutEventKind::Destroy));
    tick(ember, 30);
    assert(ember.scene().tokens.size() == 1);
    ember.reset();
    assert(ember.scene().elements[0].health == 5 && ember.scene().elements[0].burn == 0);
}
void fireSpread() {
    const std::array elements{
        BreakoutElement{301, {80, 75, 40, 8}, BreakoutKind::Avatar},
        BreakoutElement{302, {123, 75, 12, 8}, BreakoutKind::Reaction},
        BreakoutElement{303, {175, 75, 12, 8}, BreakoutKind::Reaction},
    };
    Breakout game(200, 200, elements);
    assert(game.serve(BallKind::Ember, {100, 0}));
    for (int i = 0; i < 120 && game.scene().elements[0].health == 5; ++i)
        tick(game, 1);
    assert(game.scene().elements[0].burn > 0);
    game.setPaddle(20);
    tick(game, 70);
    assert(game.scene().elements[1].burn == 0 && game.scene().elements[2].burn == 0);
    for (int i = 0; i < 35 && game.scene().elements[1].burn == 0; ++i)
        tick(game, 1);
    assert(game.scene().elements[1].burn > 0 && game.scene().elements[2].burn == 0);
}
void ballCollectedPowers() {
    std::array<bool, 4> seen{};
    for (std::uint64_t id = 0;
         id < 64 && !std::ranges::all_of(seen, [](bool value) { return value; }); ++id) {
        const std::array element{BreakoutElement{id, {80, 140, 40, 4}, BreakoutKind::Timestamp}};
        Breakout game(200, 300, element);
        assert(game.serve(BallKind::Spark, {100, 0}));
        for (int i = 0; i < 100 && game.scene().tokens.empty(); ++i)
            tick(game, 1);
        assert(game.scene().elements[0].health == 0 && game.scene().tokens.size() == 1);
        const auto kind = game.scene().tokens[0].kind;
        const auto index = static_cast<std::size_t>(kind);
        if (seen[index])
            continue;
        assert(game.scene().tokens[0].age < Breakout::tokenArmSeconds);
        assert(game.scene().balls[0].damage == 1 && !game.scene().balls[0].ignites);
        tick(game, 20);
        assert(game.scene().tokens.size() == 1 && !event(game, BreakoutEventKind::Collect));
        for (int i = 0; i < 200 && !game.scene().tokens.empty(); ++i)
            tick(game, 1);
        assert(game.scene().tokens.empty() && event(game, BreakoutEventKind::Collect));
        assert(!game.scene().balls.empty());
        if (kind == BreakoutTokenKind::Damage)
            assert(game.scene().balls[0].damage == 2);
        else if (kind == BreakoutTokenKind::Ignite)
            assert(game.scene().balls[0].ignites);
        else if (kind == BreakoutTokenKind::Split)
            assert(game.scene().balls.size() == 2 && event(game, BreakoutEventKind::Split));
        else
            assert(game.scene().balls[0].grown && game.scene().balls[0].damage == 2 &&
                   game.scene().balls[0].radius == 4 * Breakout::growScale);
        seen[index] = true;
    }
    assert(std::ranges::all_of(seen, [](bool value) { return value; }));
}
std::uint64_t idForDrop(BreakoutTokenKind kind, std::uint64_t skip = UINT64_MAX) {
    for (std::uint64_t id = 0; id < 256; ++id) {
        if (id == skip)
            continue;
        const std::array element{BreakoutElement{id, {80, 200, 40, 4}, BreakoutKind::Timestamp}};
        Breakout game(200, 300, element);
        assert(game.serve(BallKind::Spark, {100, 0}));
        for (int i = 0; i < 100 && game.scene().tokens.empty(); ++i)
            tick(game, 1);
        assert(game.scene().tokens.size() == 1);
        if (game.scene().tokens[0].kind == kind)
            return id;
    }
    assert(false);
    return 0;
}
void growthAndSplit() {
    const auto first = idForDrop(BreakoutTokenKind::Grow);
    const auto second = idForDrop(BreakoutTokenKind::Grow, first);
    const auto split = idForDrop(BreakoutTokenKind::Split);
    const auto course = [&](std::uint64_t secondId) {
        return std::array{
            BreakoutElement{first, {80, 200, 40, 4}, BreakoutKind::Timestamp},
            BreakoutElement{secondId, {80, 160, 40, 4}, BreakoutKind::Timestamp},
            BreakoutElement{1000, {105, 100, 2, 4}, BreakoutKind::Avatar},
        };
    };
    const auto firstGrow = [&](Breakout &game) {
        assert(game.serve(BallKind::Spark, {100, 0}));
        for (int i = 0; i < 400 && (game.scene().balls.empty() || !game.scene().balls[0].grown);
             ++i)
            tick(game, 1);
        assert(game.scene().balls.size() == 1 && game.scene().balls[0].grown);
        assert(game.scene().balls[0].radius == 6 && game.scene().balls[0].damage == 2);
    };
    const auto nextDrop = [&](Breakout &game) {
        for (int i = 0; i < 400 && game.scene().elements[1].health; ++i)
            tick(game, 1);
        assert(game.scene().elements[1].health == 0 && game.scene().tokens.size() == 1);
    };
    const auto elements = course(second);
    Breakout grown(200, 300, elements);
    firstGrow(grown);
    nextDrop(grown);
    assert(grown.scene().tokens[0].kind == BreakoutTokenKind::Grow);
    for (int i = 0; i < 400 && !grown.scene().tokens.empty(); ++i)
        tick(grown, 1);
    assert(grown.scene().tokens.empty() && grown.scene().balls[0].grown &&
           grown.scene().balls[0].radius == 6 && grown.scene().balls[0].damage == 2);
    for (int i = 0; i < 400 && grown.scene().elements[2].health == 5; ++i) {
        tick(grown, 1);
        for (const auto &ball : grown.scene().balls)
            assert(ball.position.x >= ball.radius - .1f &&
                   ball.position.x <= 200 - ball.radius + .1f &&
                   ball.position.y >= ball.radius - .1f);
    }
    assert(grown.scene().elements[2].health == 3);

    const auto splitElements = course(split);
    Breakout dividing(200, 300, splitElements);
    firstGrow(dividing);
    nextDrop(dividing);
    assert(dividing.scene().tokens[0].kind == BreakoutTokenKind::Split);
    for (int i = 0; i < 400 && dividing.scene().balls.size() < 2; ++i)
        tick(dividing, 1);
    assert(dividing.scene().balls.size() == 2);
    for (const auto &ball : dividing.scene().balls)
        assert(ball.grown && ball.radius == 6 && ball.damage == 2);
}
void asteroidWavesAndCollisions() {
    Breakout field(400, 300, {});
    assert(!field.active() && field.scene().asteroids.size() == Breakout::asteroidWaveSize);
    const auto initial = field.scene().asteroids.front();
    for (const auto &rock : field.scene().asteroids) {
        assert(rock.position.x - rock.radius >= 0 && rock.position.x + rock.radius <= 400 &&
               rock.position.y - rock.radius >= 0 && rock.position.y + rock.radius < 282);
        assert(std::abs(rock.position.x - 200) > rock.radius + 8);
    }
    for (int wave = 0; wave < 8 && field.scene().asteroids.size() < Breakout::asteroidCapacity;
         ++wave)
        field.spawnAsteroids();
    assert(field.scene().asteroids.size() == Breakout::asteroidCapacity);
    assert(field.spawnAsteroids() == 0 && !field.active());
    field.reset();
    assert(field.scene().asteroids.size() == Breakout::asteroidWaveSize &&
           field.scene().asteroids.front().id == initial.id &&
           field.scene().asteroids.front().position.x == initial.position.x &&
           field.scene().asteroids.front().position.y == initial.position.y && !field.active());
    const std::array blocked{BreakoutElement{999, {0, 0, 24, 32}, BreakoutKind::Preview}};
    Breakout tight(24, 32, blocked);
    assert(tight.scene().asteroids.empty() && tight.spawnAsteroids() == 0 && !tight.active());

    const Point center = initial.position;
    const float r = initial.radius;
    const std::array targets{
        BreakoutElement{601, {center.x - r - 14, center.y - 2, 5, 4}, BreakoutKind::Glyph},
        BreakoutElement{602, {center.x + r + 9, center.y - 10, 4, 6}, BreakoutKind::Avatar},
        BreakoutElement{602, {center.x + r + 9, center.y + 4, 4, 6}, BreakoutKind::Avatar},
        BreakoutElement{603, {355, 30, 10, 8}, BreakoutKind::Avatar},
    };
    const auto launch = [&](Breakout &game, BallKind kind) {
        assert(!game.scene().asteroids.empty() && game.scene().asteroids.front().id == initial.id);
        game.setPaddle(center.x);
        assert(game.serve(kind, center));
    };
    const auto hasInitial = [&](const Breakout &game) {
        return std::ranges::any_of(game.scene().asteroids,
                                   [&](const auto &rock) { return rock.id == initial.id; });
    };
    Breakout spark(400, 300, targets);
    launch(spark, BallKind::Spark);
    for (int i = 0; i < 150 && !event(spark, BreakoutEventKind::AsteroidHit); ++i)
        tick(spark, 1);
    assert(event(spark, BreakoutEventKind::AsteroidHit) && hasInitial(spark));
    assert(!event(spark, BreakoutEventKind::Explosion) && spark.scene().balls[0].velocity.y > 0 &&
           spark.scene().elements[0].health == 2 && spark.scene().asteroids.front().fuse == 0);
    spark.setPaddle(0);
    tick(spark, 400);
    assert(!spark.active() && hasInitial(spark));

    Breakout heavy(400, 300, targets);
    launch(heavy, BallKind::Heavy);
    for (int i = 0; i < 150 && hasInitial(heavy); ++i)
        tick(heavy, 1);
    assert(!hasInitial(heavy) && event(heavy, BreakoutEventKind::Explosion));
    assert(heavy.scene().elements[0].health == 0 && heavy.scene().elements[1].health == 3 &&
           heavy.scene().elements[2].health == 3 && heavy.scene().elements[3].health == 5);
    assert(heavy.scene().tokens.size() == 1);

    Breakout ember(400, 300, targets);
    launch(ember, BallKind::Ember);
    for (int i = 0; i < 150 && !event(ember, BreakoutEventKind::AsteroidPrime); ++i)
        tick(ember, 1);
    assert(hasInitial(ember) && event(ember, BreakoutEventKind::AsteroidPrime) &&
           ember.scene().asteroids.front().fuse > 0 && ember.scene().elements[0].health == 2);
    tick(ember, 30);
    assert(hasInitial(ember) && ember.scene().elements[0].health == 2);
    for (int i = 0; i < 100 && hasInitial(ember); ++i)
        tick(ember, 1);
    assert(!hasInitial(ember) && event(ember, BreakoutEventKind::Explosion));
    assert(ember.scene().elements[0].health == 0 && ember.scene().elements[1].health == 3 &&
           ember.scene().elements[3].health == 5);
}
void paddleLossAndCapacity() {
    Breakout game(200, 300, {});
    assert(game.serve(BallKind::Spark, {100, 0}));
    tick(game, 250);
    assert(game.scene().balls.size() == 1 && game.scene().balls[0].velocity.y < 0);
    game.setPaddle(0);
    tick(game, 400);
    assert(game.scene().balls.empty() && !game.active() && !game.advance(1));
    game.setPaddle(200);
    assert(game.scene().paddle.x + game.scene().paddle.width == 200);
    assert(game.serve(BallKind::Heavy, {0, 0}));
    assert(game.scene().balls.size() == 1);
    game.reset();
    for (std::size_t i = 0; i < Breakout::ballCapacity; ++i)
        assert(game.serve(static_cast<BallKind>(i % 3), {i % 2 ? 0.f : 200.f, 0}));
    assert(!game.preview(BallKind::Spark, {100, 0}));
    assert(!game.serve(BallKind::Spark, {100, 0}));
    tick(game, 120);
    for (const auto &ball : game.scene().balls)
        assert(std::isfinite(ball.position.x) && std::isfinite(ball.position.y) &&
               std::isfinite(ball.velocity.x) && std::isfinite(ball.velocity.y) &&
               ball.position.x >= ball.radius - .1f && ball.position.x <= 200 - ball.radius + .1f);
    game.reset();
    assert(!game.active());
}
} // namespace

int main() {
    firstImpactAndReset();
    ballTypesAndBurn();
    fireSpread();
    ballCollectedPowers();
    growthAndSplit();
    asteroidWavesAndCollisions();
    paddleLossAndCapacity();
}
