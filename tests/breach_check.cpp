#include "games/breach.hpp"
#include <cassert>
#include <initializer_list>

using namespace blast::games;
using Control = BreachControl;

namespace {
void hold(Breach &game, int ticks, std::initializer_list<Control> controls = {}) {
    for (const auto key : controls)
        game.set(key, true);
    for (int i = 0; i < ticks; ++i)
        game.advance(1. / 120);
    game.clearInput();
}
} // namespace

int main() {
    Breach game;
    const auto &s = game.scene();
    const auto unblocked = game.project(0, 640, 180);
    assert(unblocked.visible && unblocked.x > .46f && unblocked.x < .54f);
    game.set(Control::Fire, true);
    game.set(Control::Fire, false);
    hold(game, 1);
    assert(s.ammo == 23 && s.enemies[0].health == 1 && s.hit > 0);

    game.reset();
    hold(game, 40, {Control::Right});
    assert(game.cast(5, 5).depth < .4f && !game.project(3, 640, 180).visible);
    hold(game, 30, {Control::Fire});
    assert(s.ammo < 24 && s.kills == 0 && s.enemies[3].health == 2);

    game.reset();
    hold(game, 180, {Control::Back});
    assert(s.x >= 1.2f && s.x < 1.24f && s.y == 2.5f);
    assert(game.cast(-1, 0).depth >= .2f && game.cast(-1, 0).depth < .24f);

    game.reset();
    hold(game, 440, {Control::Forward, Control::Fire});
    assert(s.key && s.phase == BreachPhase::Playing && s.kills > 0 && s.ammo > 0);
    hold(game, 80, {Control::Right});
    hold(game, 320, {Control::Forward, Control::Fire});
    hold(game, 80, {Control::Right});
    hold(game, 490, {Control::Forward, Control::Fire});
    assert(s.phase == BreachPhase::Won && s.x < 1.65f && s.y > 10 && s.y < 11);
    const auto wonElapsed = s.elapsed;
    hold(game, 120, {Control::Back});
    assert(s.elapsed == wonElapsed && s.phase == BreachPhase::Won);

    game.reset();
    hold(game, 450);
    assert(s.health < 100 && s.health > 0 && s.phase == BreachPhase::Playing);
    hold(game, 3600);
    assert(s.health == 0 && s.phase == BreachPhase::Dead);
    game.reset();
    assert(s.health == 100 && s.ammo == 24 && !s.key && s.phase == BreachPhase::Playing);
}
