#include "../src/games/bmx.hpp"
#include <cassert>
#include <cmath>
#include <utility>

namespace {
using namespace blast::games;
using Control = BmxControl;
using Phase = BmxPhase;
using Landing = BmxLanding;
constexpr double step = 1. / 240, airGravity = 8.9;

void until(Bmx &game, auto condition, double frame = step) {
    for (double elapsed = 0; elapsed < 5 && !condition(game.scene()); elapsed += frame)
        game.advance(frame);
    assert(condition(game.scene()));
}

struct WheelClearance {
    double rear, front;
};

WheelClearance clearance(const BmxScene &s) {
    const double dx = Bmx::wheelBase * .5 * std::cos(s.angle);
    const double dy = Bmx::wheelBase * .5 * std::sin(s.angle);
    return {s.y - dy - Bmx::wheelRadius - Bmx::ground(s.x - dx).y,
            s.y + dy - Bmx::wheelRadius - Bmx::ground(s.x + dx).y};
}

void pedalFromRestAndCoast() {
    Bmx game;
    const auto &s = game.scene();
    const double trailhead = s.x;
    const auto tick = [&](int frames) {
        for (int i = 0; i < frames; ++i)
            game.advance(step);
    };
    for (auto control : {Control::Left, Control::Right, Control::Brake, Control::Trick}) {
        game.set(control, true);
        tick(96);
        assert(s.phase == Phase::Ride && s.x == trailhead && s.speed == 0 && !s.pedaling);
        game.set(control, false);
    }

    game.set(Control::Pedal, true);
    tick(20);
    const float firstSpeed = s.speed;
    assert(s.pedaling && firstSpeed > 0 && s.x > trailhead);
    tick(15);
    assert(s.speed > firstSpeed);
    game.set(Control::Pedal, false);
    const double releaseX = s.x;
    const float releaseSpeed = s.speed;
    tick(60);
    assert(!s.pedaling && s.x > releaseX && s.speed > 0 && s.speed < releaseSpeed);
    tick(9 * 240);
    const double stoppedX = s.x;
    assert(s.speed == 0);
    tick(240);
    assert(s.x == stoppedX);

    game.set(Control::Pedal, true);
    tick(50);
    const float beforeBrake = s.speed;
    assert(beforeBrake > 1 && Bmx::ground(s.x).slope == 0);
    game.set(Control::Brake, true);
    tick(120);
    const double brakeStop = s.x;
    assert(s.speed == 0 && !s.pedaling && Bmx::ground(s.x).slope == 0);
    game.set(Control::Pedal, false);
    game.set(Control::Brake, false);
    tick(240);
    assert(s.x == brakeStop);
    game.reset();
    tick(240);
    assert(s.x == trailhead && s.speed == 0 && !s.pedaling);
}

void groundWeightFollowsHeldArrows() {
    for (auto lean : {Control::Left, Control::Right}) {
        const float sign = lean == Control::Left ? -1.f : 1.f;
        const auto opposite = lean == Control::Left ? Control::Right : Control::Left;
        Bmx weightFirst, pedalFirst;
        const auto &a = weightFirst.scene(), &b = pedalFirst.scene();
        weightFirst.set(lean, true);
        weightFirst.advance(.075);
        assert(a.x == 0 && a.speed == 0 && sign * a.weight > .2f && sign * a.weight < .8f);
        weightFirst.advance(.15);
        assert(a.x == 0 && a.speed == 0 && sign * a.weight > .9f);
        weightFirst.set(Control::Pedal, true);
        pedalFirst.set(Control::Pedal, true);
        weightFirst.advance(.25);
        pedalFirst.advance(.25);
        pedalFirst.set(lean, true);
        for (auto *game : {&weightFirst, &pedalFirst}) {
            game->advance(.2);
            game->advance(.2);
            const auto &s = game->scene();
            const auto tyres = clearance(s);
            assert(s.phase == Phase::Ride && s.pedaling && s.vx > 0 && sign * s.weight > .9f);
            if (sign < 0)
                assert(s.angle > .3f && std::abs(tyres.rear) < .025 && tyres.front > .2);
            else
                assert(s.angle < -.06f && std::abs(tyres.front) < .025 && tyres.rear > .05);
        }

        const auto coastX = a.x, pedalX = b.x;
        weightFirst.set(Control::Pedal, false);
        pedalFirst.set(lean, false);
        weightFirst.advance(.2);
        pedalFirst.advance(.2);
        assert(a.x > coastX && a.vx > 0 && !a.pedaling && sign * a.weight > .9f);
        assert(b.x > pedalX && b.pedaling && std::abs(b.weight) < .05f);

        weightFirst.set(opposite, true);
        weightFirst.advance(.2);
        assert(std::abs(a.weight) < .05f && !a.pedaling);
        weightFirst.set(lean, false);
        weightFirst.advance(.2);
        assert(-sign * a.weight > .9f && !a.pedaling);
    }
}

void ordinaryTakeoffCarriesContactMotion() {
    Bmx plain, loaded;
    plain.set(Control::Pedal, true);
    loaded.set(Control::Pedal, true);
    loaded.set(Control::Pop, true);
    const auto &s = plain.scene(), &armed = loaded.scene();
    for (int i = 0; i < 720 && s.phase == Phase::Ride; ++i) {
        const double x = s.x, y = s.y;
        const float vx = s.vx, vy = s.vy, angle = s.angle, rate = s.angularVelocity;
        assert(s.rearContact || s.frontContact);
        plain.advance(step);
        loaded.advance(step);
        assert(s.phase == armed.phase && s.x == armed.x && s.y == armed.y &&
               s.vx == armed.vx && s.vy == armed.vy && s.angle == armed.angle &&
               s.angularVelocity == armed.angularVelocity);
        if (s.phase == Phase::Air) {
            assert(s.x > x && s.x - x < .07 && std::abs(s.y - y) < .04);
            assert(std::hypot(s.vx - vx, s.vy - vy) < .14);
            assert(std::abs(s.angle - angle) < .016f && std::abs(s.angularVelocity - rate) < .1f);
        }
    }
    assert(s.phase == Phase::Air && s.vx > 0 && s.vy > 0 && !s.popped && !armed.popped);
    assert(!s.rearContact && !s.frontContact && armed.charge == 0);
    Bmx coast = plain;
    coast.set(Control::Pedal, false);
    const auto launch = coast.scene();
    coast.advance(.125);
    const auto &glide = coast.scene();
    assert(glide.phase == Phase::Air && glide.vx == launch.vx);
    assert(std::abs(glide.vy - (launch.vy - .125 * airGravity)) < .018);
    assert(std::abs(glide.x - (launch.x + .125 * launch.vx)) < .01);
    assert(std::abs(glide.y - (launch.y + .125 * launch.vy - .5 * airGravity * .125 * .125)) < .01);
    assert(std::abs(glide.angularVelocity - launch.angularVelocity) < .02f &&
           std::abs(glide.angle - (launch.angle + .125 * launch.angularVelocity)) < .012f);
    until(plain, [](const auto &pose) { return pose.phase != Phase::Air; });
    assert(s.phase == Phase::Ride && s.landing == Landing::Clean && s.score == 40);
}

void slowRolloffStaysOnTheTires() {
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    for (int i = 0; i < 240; ++i)
        game.advance(step);
    game.set(Control::Pedal, false);
    bool descended = false;
    for (int i = 0; i < 4 * 240; ++i) {
        game.advance(step);
        assert(s.phase == Phase::Ride && (s.rearContact || s.frontContact) &&
               s.score == 0 && !s.popped && !s.pedaling);
        descended |= s.x > 12 && s.vy < -.1f;
    }
    assert(descended && s.x > 17 && s.vx > 0);
}

void rearLeanCarriesThroughTheRamp() {
    Bmx rear, front;
    for (auto *game : {&rear, &front})
        game->set(Control::Pedal, true);
    until(rear, [](const auto &s) { return s.elapsed >= 1.5f; });
    front = rear;
    rear.set(Control::Left, true);
    front.set(Control::Right, true);
    for (auto *game : {&rear, &front})
        until(*game, [](const auto &s) { return s.phase != Phase::Ride; });
    const auto &a = rear.scene(), &b = front.scene();
    assert(a.phase == Phase::Air && b.phase == Phase::Air && !a.popped && !b.popped);
    assert(a.weight < -.95f && a.angle > 1.05f && b.weight > .95f && b.angle < .6f);
    assert(a.x > b.x && a.vx > 0 && b.vx > 0);
    for (auto *game : {&rear, &front})
        game->advance(.08);
    assert(a.phase == Phase::Air && b.phase == Phase::Air && !a.releaseWindow && !b.releaseWindow);
    assert(a.angularVelocity > 0 && a.angularVelocity < 3.5f &&
           std::abs(b.angularVelocity) < 1.f);
}

void quickFlatPopRequiresContact() {
    Bmx game;
    game.set(Control::Pedal, true);
    until(game, [](const auto &s) { return s.elapsed >= .4f; });
    game.set(Control::Pop, true);
    game.advance(.05);
    game.set(Control::Pop, true);
    const auto &s = game.scene();
    assert(s.phase == Phase::Ride && s.frontContact && s.rearContact && s.charge > 0 && s.x < 3);
    const auto x = s.x;
    const auto vx = s.vx;
    game.set(Control::Pedal, false);
    game.set(Control::Pop, false);
    until(game, [](const auto &pose) { return pose.phase == Phase::Air; });
    assert(s.popped && !s.rearContact && !s.frontContact && s.charge == 0);
    assert(s.vy > 1.4f && std::abs(s.vx - vx) < .06f && s.x - x < .09);
    Bmx ballistic = game;
    game.set(Control::Pop, true);
    game.advance(.075);
    ballistic.advance(.075);
    assert(s.phase == Phase::Air && s.tucked && s.charge == 0);
    game.set(Control::Pop, false);
    game.set(Control::Pop, false);
    game.advance(.075);
    ballistic.advance(.075);
    const auto &comparison = ballistic.scene();
    assert(s.phase == Phase::Air && !s.tucked && s.charge == 0 &&
           s.vx == comparison.vx && s.vy == comparison.vy &&
           s.x == comparison.x && s.y == comparison.y);
    until(game, [](const auto &pose) { return pose.phase != Phase::Air; });
    assert(s.landing == Landing::Clean && s.score == 80 && s.flow == 1);
}

void flowRewardsDoNotDriveTheBike() {
    Bmx plain;
    plain.set(Control::Pedal, true);
    until(plain, [](const auto &s) { return s.phase == Phase::Air; });
    Bmx trick = plain;
    trick.set(Control::Trick, true);
    for (int i = 0; i < 60; ++i) {
        plain.advance(step);
        trick.advance(step);
    }
    assert(trick.scene().phase == Phase::Air && trick.scene().score == 0 && trick.scene().trickTime > .2f);
    trick.set(Control::Trick, false);
    const auto &a = plain.scene(), &b = trick.scene();
    until(plain, [](const auto &s) { return s.phase != Phase::Air; });
    until(trick, [](const auto &s) { return s.phase != Phase::Air; });
    assert(a.landing == Landing::Clean && b.landing == Landing::Clean);
    assert(a.score == 40 && b.score == 220 && a.flow == 0 && b.flow == 1);
    assert(a.combo == b.combo && b.best == b.score);
    for (int i = 0; i < 720; ++i) {
        assert(a.x == b.x && a.y == b.y && a.vx == b.vx && a.vy == b.vy &&
               a.angle == b.angle && a.angularVelocity == b.angularVelocity && a.phase == b.phase);
        plain.advance(step);
        trick.advance(step);
    }
}

void airborneRotationAndSpeedAreSeparate() {
    Bmx coast;
    coast.set(Control::Pedal, true);
    until(coast, [](const auto &s) { return s.phase == Phase::Air; });
    coast.set(Control::Pedal, false);
    const auto launched = coast.scene();
    Bmx left = coast, right = coast, pedal = coast, brake = coast, pedalLeft = coast, pedalRight = coast;
    left.set(Control::Left, true);
    right.set(Control::Right, true);
    pedal.set(Control::Pedal, true);
    brake.set(Control::Brake, true);
    brake.set(Control::Pedal, true);
    pedalLeft.set(Control::Pedal, true);
    pedalLeft.set(Control::Left, true);
    pedalRight.set(Control::Right, true);
    pedalRight.set(Control::Pedal, true);
    for (int i = 0; i < 48; ++i)
        for (auto *game : {&coast, &left, &right, &pedal, &brake, &pedalLeft, &pedalRight})
            game->advance(step);
    const auto &neutral = coast.scene(), &ccw = left.scene(), &cw = right.scene(),
               &faster = pedal.scene(), &slower = brake.scene();
    for (const auto *s : {&ccw, &cw, &faster, &slower}) {
        assert(s->phase == Phase::Air && s->y == neutral.y && s->vy == neutral.vy);
        assert(s->vx >= 0);
    }
    assert(ccw.angle > neutral.angle + .2f && ccw.angularVelocity > 0);
    assert(cw.angle < neutral.angle - .2f && cw.angularVelocity < 0);
    for (const auto &[spun, powered] :
         {std::pair{&ccw, &pedalLeft.scene()}, std::pair{&cw, &pedalRight.scene()}}) {
        assert(powered->phase == Phase::Air && powered->angle == spun->angle &&
               powered->angularVelocity == spun->angularVelocity);
        assert(powered->x == faster.x && powered->vx == faster.vx &&
               powered->y == faster.y && powered->vy == faster.vy);
    }
    assert(ccw.x == neutral.x && cw.x == neutral.x &&
           ccw.vx == neutral.vx && cw.vx == neutral.vx);
    assert(faster.x > neutral.x && slower.x < neutral.x &&
           faster.vx > neutral.vx && slower.vx < neutral.vx);
    assert(faster.angle == neutral.angle && slower.angle == neutral.angle &&
           faster.angularVelocity == neutral.angularVelocity && slower.angularVelocity == neutral.angularVelocity);
    assert(neutral.vx == launched.vx && std::abs(neutral.vy - (launched.vy - .2 * airGravity)) < .02);
    assert(std::abs(neutral.x - (launched.x + .2 * launched.vx)) < .01);
    left.set(Control::Left, false);
    left.advance(.25);
    assert(left.scene().phase == Phase::Air && left.scene().angle > .7f &&
           std::abs(left.scene().angularVelocity) < 1);
    until(brake, [](const auto &s) { return s.phase != Phase::Air || s.vx <= 0; });
    assert(slower.phase == Phase::Air && slower.vx == 0);
    const double stopped = slower.x;
    brake.advance(.1);
    assert(slower.phase == Phase::Air && slower.x == stopped && slower.vx == 0);
}

void fixedStepCadence() {
    Bmx fine, coarse;
    for (auto *game : {&fine, &coarse})
        game->set(Control::Pedal, true);
    for (int i = 0; i < 128; ++i)
        fine.advance(1. / 64);
    for (int i = 0; i < 16; ++i)
        coarse.advance(1. / 8);
    const auto &a = fine.scene(), &b = coarse.scene();
    assert(a.phase == b.phase && a.landing == b.landing && a.score == b.score);
    assert(std::abs(a.x - b.x) < .001 && std::abs(a.y - b.y) < .001);
    assert(std::abs(a.angle - b.angle) < .001f && std::abs(a.elapsed - b.elapsed) < .001f);
}

enum class FlipStart { Crest, Takeoff, Late };

void rideFlip(bool forward, double frame, FlipStart start, float reaction) {
    Bmx game;
    const auto lean = forward ? Control::Right : Control::Left;
    game.set(Control::Pedal, true);
    const auto &s = game.scene();
    if (start == FlipStart::Crest)
        until(game, [](const auto &pose) { return pose.x >= 11.7; }, frame);
    else
        until(game, [&](const auto &pose) {
            return pose.phase == Phase::Air && (start != FlipStart::Late || pose.airTime >= .3f);
        }, frame);
    assert(s.phase == (start == FlipStart::Crest ? Phase::Ride : Phase::Air));
    game.set(lean, true);
    if (start == FlipStart::Crest)
        until(game, [](const auto &pose) { return pose.phase != Phase::Ride; }, frame);
    assert(s.phase == Phase::Air && !s.popped);
    const float onset = s.airTime;
    until(game, [&](const auto &pose) { return pose.airTime >= onset + .1f; }, frame);
    assert(s.phase == Phase::Air && s.pedaling && (forward ? s.angularVelocity < -2 : s.angularVelocity > 2));
    game.set(lean, true);
    game.set(Control::Pedal, true);
    until(game, [](const auto &pose) { return pose.phase != Phase::Air || pose.releaseWindow; }, frame);
    assert(s.phase == Phase::Air && s.releaseWindow && s.pending > 0 && s.score == 0);
    const float cue = s.airTime;
    until(game, [&](const auto &pose) { return pose.airTime >= cue + reaction; }, frame);
    game.set(lean, false);
    until(game, [](const auto &pose) { return pose.phase != Phase::Air; }, frame);
    assert(s.phase == Phase::Ride && s.landing == Landing::Clean);
    assert((forward ? s.frontFlips : s.flips) == 1);
    const unsigned score = forward ? 590 : 490;
    assert(s.lastAward == score && s.score == score && s.best == score);
    game.reset();
    assert(s.score == 0 && s.best == score);
}

void wheelieAwardsOnContact() {
    Bmx manual;
    const auto &s = manual.scene();
    manual.set(Control::Pedal, true);
    until(manual, [](const auto &pose) { return pose.speed > 3; });
    manual.set(Control::Left, true);
    until(manual, [](const auto &pose) { return pose.wheelie && pose.angle > .3f; });
    const auto tyres = clearance(s);
    assert(s.phase == Phase::Ride && std::abs(tyres.rear) < .02 && tyres.front > .2);
    for (int i = 0; i < 72; ++i) {
        assert(s.phase == Phase::Ride && s.wheelie && s.score == 0);
        manual.advance(step);
    }
    manual.set(Control::Left, false);
    until(manual, [](const auto &pose) { return !pose.wheelie; });
    assert(s.phase == Phase::Ride && !s.wheelie && s.wheeliePoints > 0 && s.score > 0);
    assert(std::abs(clearance(s).front) < .035);
}

void bailDoesNotBankOrTeleport() {
    Bmx game;
    game.set(Control::Pedal, true);
    const auto &s = game.scene();
    until(game, [](const auto &pose) { return pose.phase == Phase::Air; });
    game.set(Control::Pedal, false);
    game.set(Control::Trick, true);
    until(game, [](const auto &pose) { return pose.phase != Phase::Air; });
    assert(s.phase == Phase::Bail && s.landing == Landing::Bail && s.score == 0 && s.pending == 0);
    game.clearInput();
    const double crashX = s.x;
    for (int i = 0; i < 480 && s.phase == Phase::Bail; ++i) {
        const double before = s.x;
        game.advance(step);
        assert(s.x >= before && s.x - before < .08);
    }
    assert(s.phase == Phase::Ride && s.x - crashX < 1 && s.score == 0);
    const double remountX = s.x;
    assert(Bmx::ground(remountX).slope < 0);
    for (int i = 0; i < 720; ++i)
        game.advance(step);
    assert(s.phase == Phase::Ride && s.x == remountX && s.speed == 0);
    game.set(Control::Pedal, true);
    until(game, [](const auto &pose) { return pose.checkpoint >= Bmx::sectionLength; });
    assert(s.x >= s.checkpoint && s.x - s.checkpoint < 1);
}
} // namespace

int main() {
    pedalFromRestAndCoast();
    groundWeightFollowsHeldArrows();
    ordinaryTakeoffCarriesContactMotion();
    slowRolloffStaysOnTheTires();
    rearLeanCarriesThroughTheRamp();
    quickFlatPopRequiresContact();
    flowRewardsDoNotDriveTheBike();
    airborneRotationAndSpeedAreSeparate();
    fixedStepCadence();
    for (bool forward : {false, true})
        for (auto start : {FlipStart::Crest, FlipStart::Takeoff, FlipStart::Late}) {
            rideFlip(forward, step, start, 0);
            rideFlip(forward, 1. / 60, start, .15f);
        }
    wheelieAwardsOnContact();
    bailDoesNotBankOrTeleport();
}
