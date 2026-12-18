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
    std::array<bool, 3> seen{};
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
        else
            assert(game.scene().balls.size() == 2 && event(game, BreakoutEventKind::Split));
        seen[index] = true;
    }
    assert(std::ranges::all_of(seen, [](bool value) { return value; }));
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
    paddleLossAndCapacity();
}
