#include "games/halfpipe.hpp"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <numbers>

using namespace blast::games;

namespace {
using Control = HalfpipeControl;
using Phase = HalfpipePhase;
using Landing = HalfpipeLanding;
using Pop = HalfpipePop;
using Power = HalfpipePower;
constexpr auto halfSpan = Halfpipe::width / 2;
constexpr auto flat = halfSpan - Halfpipe::radius;
constexpr auto tick = 1. / 120;
constexpr auto pi = std::numbers::pi_v<float>;

void until(Halfpipe &game, auto condition) {
    for (int i = 0; i < 720 && !condition(game.scene()); ++i)
        game.advance(tick);
    assert(condition(game.scene()));
}

void prepare(Halfpipe &game) {
    game.set(Control::Down, true);
    until(game, [](const auto &s) { return s.loading && s.loaded && s.popWindow; });
}

void release(Halfpipe &game) {
    game.set(Control::Down, false);
    until(game, [](const auto &s) { return s.phase == Phase::Air; });
}

void launch(Halfpipe &game) {
    prepare(game);
    release(game);
}

void land(Halfpipe &game) {
    until(game, [](const auto &s) { return s.phase != Phase::Air; });
}

void turnPitch(Halfpipe &game, float target) {
    const auto error = [&](const auto &s) { return std::remainder(target - s.angle, 2 * pi); };
    if (std::abs(error(game.scene())) < .07f)
        return;
    const auto key = error(game.scene()) > 0 ? Control::Left : Control::Right;
    game.set(key, true);
    until(game, [&](const auto &s) {
        assert(s.phase == Phase::Air);
        return std::abs(error(s)) < .07f;
    });
    game.set(key, false);
}

void pitchForCoast(Halfpipe &game) {
    auto coast = game;
    land(coast);
    turnPitch(game, coast.scene().landingAngle);
}

void profile() {
    Halfpipe game;
    bool right = false, left = false, arc = false, vert = false;
    for (int i = 0; i < 1200; ++i) {
        game.advance(tick);
        const auto &s = game.scene();
        const float x = std::abs(s.x);
        assert(s.phase == Phase::Carve && s.score == 0);
        if (x <= flat) {
            assert(s.y == 0 && s.angle == 0);
        } else if (s.y < Halfpipe::radius) {
            assert(std::abs(std::hypot(x - flat, Halfpipe::radius - s.y) - Halfpipe::radius) < .001f);
            arc = true;
        } else {
            assert(std::abs(x - halfSpan) < .001f);
            assert(std::abs(std::abs(s.angle) - pi / 2) < .001f);
            vert |= s.y > Halfpipe::radius + .7f;
            right |= s.x > 0 && s.direction == -1;
            left |= s.x < 0 && s.direction == 1;
        }
    }
    assert(right && left && arc && vert);
}

float apex(Halfpipe &game) {
    float highest = 0;
    for (int i = 0; i < 480 && game.scene().phase == Phase::Air; ++i) {
        game.advance(tick);
        highest = std::max(highest, game.scene().height);
    }
    assert(game.scene().phase != Phase::Air);
    return highest;
}

void pumpAndRelease() {
    Halfpipe handsOff, held;
    held.set(Control::Down, true);
    bool gainedSpeed = false;
    const auto cruise = held.scene().speed;
    float peakSpeed = 0;
    unsigned windowTicks = 0, turns = 0;
    int direction = held.scene().direction;
    for (int i = 0; i < 2400; ++i) {
        handsOff.advance(tick);
        held.advance(tick);
        const auto &s = held.scene();
        assert(s.phase == Phase::Carve && s.loading && s.y < Halfpipe::wallHeight && !s.score);
        assert(s.speed < 13.5f);
        if (i < 110 && s.x > flat && s.speed > handsOff.scene().speed + .7f)
            gainedSpeed = true;
        if (turns == 0)
            peakSpeed = std::max(peakSpeed, s.speed);
        if (turns == 0 && s.loaded && s.popWindow)
            ++windowTicks;
        if (s.direction != direction) {
            ++turns;
            direction = s.direction;
        }
    }
    assert(gainedSpeed && peakSpeed > cruise + .3f && windowTicks >= 35 && turns >= 5);

    Halfpipe missed;
    missed.set(Control::Down, true);
    until(missed, [](const auto &s) { return s.y > .55f; });
    assert(missed.scene().y < .75f && !missed.scene().popWindow);
    missed.set(Control::Down, false);
    assert(missed.scene().pop == Pop::Missed);
    for (int i = 0; i < 300; ++i) {
        missed.advance(tick);
        assert(missed.scene().phase == Phase::Carve);
    }

    Halfpipe early, rushed, shortLoad, lowOnWall, fullLoad, lastMoment;
    early.set(Control::Down, true);
    until(early, [](const auto &s) { return s.y > 1.4f; });
    release(early);
    assert(early.scene().pop == Pop::Low);
    const float earlyPeak = apex(early);
    assert(earlyPeak > .75f);

    rushed.set(Control::Down, true);
    until(rushed, [](const auto &s) { return s.y > 2.25f; });
    release(rushed);
    assert(rushed.scene().pop == Pop::Low);
    const float rushedPeak = apex(rushed);

    until(shortLoad, [](const auto &s) { return s.y > 4.65f; });
    shortLoad.set(Control::Down, true);
    until(shortLoad, [](const auto &s) { return s.y > 5.15f; });
    const auto releaseSpeed = shortLoad.scene().speed;
    release(shortLoad);
    assert(shortLoad.scene().pop == Pop::Low);
    const float shortPeak = apex(shortLoad);

    prepare(lowOnWall);
    assert(lowOnWall.scene().y < 3.5f && lowOnWall.scene().popWindow);
    release(lowOnWall);
    assert(lowOnWall.scene().pop == Pop::High);
    const float lowOnWallPeak = apex(lowOnWall);
    assert(lowOnWall.scene().landing == Landing::Clean);

    prepare(fullLoad);
    until(fullLoad, [](const auto &s) { return s.y > 5.15f; });
    assert(fullLoad.scene().popWindow && fullLoad.scene().speed > releaseSpeed + .8f);
    release(fullLoad);
    assert(fullLoad.scene().pop == Pop::Perfect);
    const float fullPeak = apex(fullLoad);
    assert(fullPeak > earlyPeak + 1.f && fullPeak > shortPeak + 1.f &&
           lowOnWallPeak > rushedPeak + .3f && fullPeak > lowOnWallPeak + .65f);

    prepare(lastMoment);
    until(lastMoment, [](const auto &s) { return s.y > 6.05f; });
    assert(lastMoment.scene().popWindow);
    release(lastMoment);
    assert(lastMoment.scene().pop == Pop::High);
    const auto latePeak = apex(lastMoment);
    assert(latePeak > earlyPeak + 1.f && latePeak < lowOnWallPeak - 1.f);
}

void verticalFlights() {
    constexpr float g = 9.81f;
    for (const int side : {1, -1}) {
        for (const bool full : {false, true}) {
            Halfpipe game;
            const auto &s = game.scene();
            if (side < 0)
                until(game, [](const auto &state) { return state.x < 0 && state.direction < 0; });
            if (full)
                prepare(game);
            else {
                game.set(Control::Down, true);
                until(game, [](const auto &state) { return state.y > 1.4f; });
            }
            game.set(Control::Down, false);
            auto before = s;
            for (int i = 0; i < 240 && s.phase == Phase::Carve; ++i) {
                before = s;
                game.advance(tick);
            }
            assert(s.phase == Phase::Air && s.direction == side && s.airTime == 0);
            assert(s.pop == (full ? Pop::High : Pop::Low));
            const float launchX = side * halfSpan, launchAngle = side * (pi / 2);
            assert(before.x == launchX && s.x == launchX && s.y == Halfpipe::wallHeight);
            assert(before.angle == launchAngle && s.angle == launchAngle);
            const float speed = s.speed, height = speed * speed / (2 * g);
            const float predictedX = s.landingX, predictedY = s.landingY;
            assert(predictedX == launchX && predictedY == Halfpipe::wallHeight);
            float highest = 0;
            unsigned ascentFrames = 0;
            bool enteredLowGravity = false;
            for (int i = 0; i < 480 && s.phase == Phase::Air; ++i) {
                game.advance(tick);
                if (s.phase != Phase::Air)
                    break;
                highest = std::max(highest, s.height);
                if (s.lowGravity && !enteredLowGravity) {
                    auto guide = game;
                    guide.set(side > 0 ? Control::GuideLeft : Control::GuideRight, true);
                    guide.advance(12 * tick);
                    assert(side * guide.scene().x < halfSpan && !guide.scene().rocketFlight);
                    enteredLowGravity = true;
                }
                if (!enteredLowGravity)
                    assert(std::abs(s.height - std::max(0.f, s.airTime * (speed - .5f * g * s.airTime))) <
                           .001f);
                assert(s.guiding == enteredLowGravity);
                if (s.airTime <= speed / g)
                    ++ascentFrames;
                assert(s.x == launchX && s.slope == launchAngle && s.angle == launchAngle && s.yaw == 0);
            }
            assert(std::abs(ascentFrames * tick - speed / g) < tick &&
                   std::abs(highest - height) < (enteredLowGravity ? .025f : .001f));
            assert(s.phase == Phase::Carve && s.landing == Landing::Clean && s.direction == -side);
            assert(s.x == predictedX && s.y == predictedY && s.angle == s.landingAngle);
        }
    }
}

void snowWeighting() {
    Halfpipe coast, left, right, both;
    left.set(Control::GuideLeft, true);
    right.set(Control::GuideRight, true);
    both.set(Control::GuideLeft, true);
    both.set(Control::GuideRight, true);
    for (auto *game : {&coast, &left, &right, &both})
        game->advance(.25);
    assert(left.scene().x > 0 && left.scene().x < coast.scene().x - .05f);
    assert(right.scene().x > coast.scene().x + .05f && right.scene().speed > left.scene().speed + .9f);
    assert(both.scene().x == coast.scene().x && both.scene().steering == 0);
    const float before = right.scene().x;
    right.clearInput();
    assert(!right.scene().steering && right.scene().x == before);
    until(coast, [](const auto &s) { return s.y > Halfpipe::radius + .1f; });
    const float v = coast.scene().speed;
    coast.advance(.1);
    assert(std::abs(v - coast.scene().speed - .981f) < .001f);

    for (auto *game : {&left, &both}) {
        if (game == &both) {
            game->set(Control::GuideLeft, false);
            game->set(Control::Down, true);
        }
        const auto &s = game->scene();
        bool returned = false;
        for (int i = 0; i < 1200; ++i) {
            const float previous = s.x;
            game->advance(tick);
            assert(s.phase == Phase::Carve && s.y < Halfpipe::wallHeight &&
                   std::abs(s.x - previous) < .2f);
            returned |= s.x < -flat;
        }
        assert(returned && !s.score);
    }
}

void airWeighting() {
    for (int side : {-1, 1}) {
        const auto inward = side > 0 ? Control::GuideLeft : Control::GuideRight;
        const auto outward = side > 0 ? Control::GuideRight : Control::GuideLeft;
        Halfpipe game;
        if (side < 0)
            until(game, [](const auto &s) { return s.x < 0 && s.direction < 0; });
        game.set(Control::Down, true);
        until(game, [](const auto &s) { return s.y > 1.4f; });
        game.set(inward, true);
        release(game);
        const auto &s = game.scene();
        assert(s.direction == side && s.steering == -side && s.pop == Pop::Low);
        const float speed = s.speed, angle = s.angle;
        game.advance(12 * tick);
        const float drift = halfSpan - side * s.x;
        assert(drift > .01f && drift < .014f && !s.lowGravity);
        game.set(outward, true);
        const float x = s.x;
        game.advance(12 * tick);
        const float coast = x - s.x;
        assert(!s.steering && side * coast > .02f);
        game.set(inward, false);
        game.set(outward, false);
        game.advance(12 * tick);
        assert(std::abs(x - s.x - 2 * coast) < .001f &&
               std::abs(s.height - .3f * (speed - .15f * 9.81f)) < .001f);
        assert(s.angle == angle && !s.flipProgress && !s.spinProgress &&
               !s.guiding && !game.landingGuideVisible());
        game.set(outward, true);
        until(game, [=](const auto &s) { return side * s.x == halfSpan; });
        assert(s.phase == Phase::Air && s.angle == angle);
        game.set(outward, false);
        land(game);
        assert(s.landing == Landing::Clean && !s.steering && !s.rocketTricks &&
               s.x == side * halfSpan && s.y == Halfpipe::wallHeight);
        game.reset();
        launch(game);
        assert(game.landingGuideVisible());
        until(game, [](const auto &s) { return s.height > Halfpipe::lowGravityHeight + .25f; });
        assert(s.guiding && !game.landingGuideVisible());
        const float lipX = s.x;
        game.set(s.direction > 0 ? Control::GuideLeft : Control::GuideRight, true);
        game.advance(.1);
        assert(s.lowGravity && std::abs(s.x - lipX) > drift * 3 && !s.flipProgress);
    }
}

void popAndReentry() {
    Halfpipe game;
    launch(game);
    const auto &s = game.scene();
    assert(s.x == halfSpan && s.y == Halfpipe::wallHeight);
    assert(std::abs(s.angle - pi / 2) < .001f);
    game.advance(tick);
    assert(s.x > halfSpan - .001f && s.y > Halfpipe::wallHeight + .07f);
    until(game, [](const auto &s) { return s.height > 5; });
    assert(!s.score && s.pending && s.landingReady);
    land(game);
    assert(s.phase == Phase::Carve && s.landing == Landing::Clean);
    assert(s.x == halfSpan && s.y == Halfpipe::wallHeight && s.direction == -1);
    assert(s.landingX == s.x && s.landingY == s.y && s.angle == s.landingAngle);
    assert(s.score == s.lastAward && s.score > 0 && s.combo == 1);
    launch(game);
    assert(s.x == -halfSpan && s.angle < 0);
    land(game);
    assert(s.combo == 2 && s.score > 2 * 100);
}

void curveAndLipContacts() {
    for (const int side : {1, -1}) {
        Halfpipe shallow;
        const auto &s = shallow.scene();
        until(shallow, [side](const auto &state) {
            return state.direction == side && side * state.x > 0 && state.y > 6.37f;
        });
        shallow.set(Control::Down, true);
        shallow.advance(tick);
        release(shallow);
        assert(s.x == side * halfSpan && s.landingX == s.x && s.landingY == Halfpipe::wallHeight);
        assert(apex(shallow) > .05f && s.landing == Landing::Clean);
        assert(s.x == side * halfSpan && s.y == Halfpipe::wallHeight && s.direction == -side);
        shallow.advance(tick);
        assert(s.x == side * halfSpan && s.y < Halfpipe::wallHeight && s.y > Halfpipe::radius);
    }
}

void momentumChain() {
    Halfpipe game;
    const auto &s = game.scene();
    for (unsigned jump = 0; jump < 7; ++jump) {
        launch(game);
        const int side = jump % 2 == 0 ? 1 : -1;
        assert(s.direction == side);
        const float launchSpeed = s.speed;
        const float height = apex(game);
        assert(s.landing == Landing::Clean && s.combo == jump + 1);
        assert(height < Halfpipe::rocketAirHeight && s.y == Halfpipe::wallHeight && s.direction == -side);
        assert(std::abs(s.speed - .97f * launchSpeed) < .015f);
        const float carry = s.speed;
        game.advance(tick);
        assert(s.x == side * halfSpan && s.y < Halfpipe::wallHeight);
        assert(std::abs(s.speed - carry - Halfpipe::earthGravity * tick) < .015f);
    }

    Halfpipe noRelease;
    launch(noRelease);
    land(noRelease);
    noRelease.set(Control::Down, true);
    for (int i = 0; i < 1600; ++i) {
        noRelease.advance(tick);
        assert(noRelease.scene().phase == Phase::Carve && noRelease.scene().y < Halfpipe::wallHeight);
    }
}

void timedExtension() {
    Halfpipe game;
    const auto &s = game.scene();
    for (int i = 0; i < 3; ++i) {
        prepare(game);
        assert(!s.sweetSpot && s.loaded);
        const auto ready = s.timing;
        until(game, [](const auto &s) { return s.sweetSpot && s.y >= 4.7f; });
        const auto pressure = s.speed;
        assert(s.timing > ready && s.charge > .85f);
        game.set(Control::Down, false);
        assert(s.pop == Pop::Perfect && s.speed == pressure && !s.sweetSpot && !s.popWindow);
        for (int step = 0; step < 120 && s.phase == Phase::Carve; ++step) {
            const auto v = s.speed;
            game.advance(tick);
            assert(std::abs(s.speed - v) < .3f);
        }
        assert(s.phase == Phase::Air && s.speed > 10.f);
        const float peak = apex(game);
        assert(s.landing == Landing::Clean && peak > 6.8f && peak < Halfpipe::rocketAirHeight);
    }
}

void powerCircuit() {
    Halfpipe game;
    const auto &s = game.scene();
    const auto compact = HalfpipeProjection::fit(599, 118, 100).viewportTop();
    game.setViewportTop(compact);
    const auto ready = [&] {
        return std::ranges::count_if(s.pickups, &HalfpipePickup::available);
    };
    const auto rideToCenter = [&](int side) {
        until(game, [&](const auto &s) {
            return s.direction == side && side * s.x >= 0 && side * s.x < .25f;
        });
    };
    const auto steer = [&](bool perfect, int ticks) {
        prepare(game);
        if (perfect)
            until(game, [](const auto &s) { return s.sweetSpot && s.y >= 4.7f; });
        release(game);
        until(game, [](const auto &s) { return s.guiding; });
        const auto key = s.direction > 0 ? Control::GuideLeft : Control::GuideRight;
        game.set(key, true);
        for (int i = 0; i < ticks; ++i)
            game.advance(tick);
        game.set(key, false);
    };
    for (const auto &p : s.pickups) {
        assert(game.pickupFits(p) && p.y > Halfpipe::wallHeight + Halfpipe::lowGravityHeight);
        game.setViewportTop(p.y);
        assert(!game.pickupFits(p));
        game.setViewportTop(compact);
    }

    steer(false, 36);
    auto missed = game;
    auto batched = game;
    const float priorContact = s.landingX;
    until(game, [](const auto &s) { return s.power == Power::Lift; });
    const float hitY = s.y, hitAt = s.airTime;
    assert(ready() == 2 && !s.rocketTricks && s.landingX < priorContact);
    game.advance(24 * tick);
    assert(s.y > hitY + .4f && s.powerTime > .19f);
    game.clearInput();
    game.setViewportTop(compact + 2);
    game.setViewportTop(compact);
    assert(s.power == Power::Lift && ready() == 2);
    pitchForCoast(game);
    land(game);
    assert(s.landing == Landing::Clean && s.power == Power::None && s.airTime > 3.3f);
    assert(!s.rocketTricks && s.score == 100);
    until(batched, [](const auto &s) { return s.power == Power::Lift; });
    batched.advance(24 * tick);
    pitchForCoast(batched);
    for (int i = 0; i < 24 && batched.scene().phase == Phase::Air; ++i)
        batched.advance(24 * tick);
    assert(batched.scene().phase == Phase::Carve && batched.scene().landingX == s.landingX &&
           batched.scene().airTime == s.airTime &&
           !batched.scene().pickups[0].available);
    missed.setViewportTop(missed.scene().pickups[0].y);
    until(missed, [hitAt](const auto &state) {
        assert(state.phase == Phase::Air && !state.score && state.power == Power::None &&
               state.pickups[0].available);
        return state.airTime >= hitAt;
    });
    rideToCenter(1);
    steer(false, 36);
    land(game);
    assert(s.airTime < 3.1f && ready() == 2 && !s.pickups[0].available);

    rideToCenter(1);
    steer(true, 90);
    until(game, [](const auto &s) { return s.power == Power::Surge; });
    assert(ready() == 1 && s.pickups[2].available);
    auto dropped = game;
    dropped.set(Control::Up, true);
    land(dropped);
    assert(dropped.scene().phase == Phase::Bail && dropped.scene().power == Power::None &&
           !dropped.scene().pickups[1].available);
    dropped.reset();
    assert(std::ranges::all_of(dropped.scene().pickups, &HalfpipePickup::available));
    turnPitch(game, 0);
    land(game);
    assert(s.power == Power::Surge && s.y == 0);
    const float reentry = s.speed;
    game.advance(30 * tick);
    assert(s.y == 0 && s.speed > reentry + 1.6f);
    rideToCenter(1);
    assert(s.power == Power::None && ready() == 1);

    rideToCenter(-1);
    steer(true, 90);
    assert(s.power == Power::Focus && !ready());
    game.advance(6 * tick);
    const auto x = s.x;
    game.advance(12 * tick);
    const float coast = s.x - x;
    game.advance(12 * tick);
    assert(coast > 0 && std::abs(s.x - x - 2 * coast) < .001f);
    game.set(Control::GuideLeft, true);
    game.advance(12 * tick);
    game.set(Control::GuideLeft, false);
    assert(s.lowGravity && s.x < x + 3 * coast - .055f);
    game.set(Control::Left, true);
    game.advance(30 * tick);
    assert(s.flipProgress > 1);
    const float pitch = s.angle;
    game.set(Control::Down, true);
    game.advance(12 * tick);
    assert(s.angle == pitch && s.extending);
    game.set(Control::Left, false);
    game.set(Control::Down, false);
    pitchForCoast(game);
    land(game);
    assert(s.landing == Landing::Clean && !s.rocketTricks && s.power == Power::None && ready() == 3);
}

void tricksAndRecovery() {
    Halfpipe game;
    const auto &s = game.scene();
    launch(game);
    game.set(Control::Left, true);
    until(game, [](const auto &s) { return s.flipProgress > 2 * pi + .02f; });
    const float pitch = s.angle;
    assert(s.yaw == 0 && !s.grabbing);
    game.set(Control::Left, false);
    game.set(Control::Up, true);
    for (int i = 0; i < 30; ++i)
        game.advance(tick);
    assert(s.grabbing && !s.landingReady && s.angle == pitch && s.pending > 400 && !s.score);
    game.set(Control::Down, true);
    game.advance(tick);
    assert(!s.grabbing && s.extending);
    game.clearInput();
    assert(s.extending);
    game.set(Control::Down, true);
    land(game);
    assert(s.landing == Landing::Clean && s.flips == 1 && !s.spins && s.lastAward > 400 &&
           s.rocketTricks == 2);
    const auto banked = s.score;
    game.clearInput();
    launch(game);
    game.set(Control::Right, true);
    land(game);
    assert(s.phase == Phase::Bail && s.landing == Landing::Bail);
    assert(s.combo == 0 && !s.pending && !s.lastAward && s.score == banked);
    game.clearInput();
    until(game, [](const auto &s) { return s.phase == Phase::Carve; });
    launch(game);
    game.set(Control::Up, true);
    land(game);
    assert(s.phase == Phase::Bail && s.score == banked);
    game.reset();
    assert(s.best == banked && !s.score && !s.loading && !s.grabbing && s.phase == Phase::Carve);
}

void spinChords() {
    Halfpipe shortTurn, heldTurn, otherSide;
    for (auto *game : {&shortTurn, &heldTurn, &otherSide}) {
        launch(*game);
        game->set(Control::Up, true);
        game->set(game == &otherSide ? Control::Left : Control::Right, true);
    }
    const auto &a = shortTurn.scene(), &b = heldTurn.scene(), &c = otherSide.scene();
    for (int i = 0; i < 95; ++i) {
        if (i == 14) {
            shortTurn.set(Control::Right, false);
            shortTurn.set(Control::Up, false);
        }
        for (auto *game : {&shortTurn, &heldTurn, &otherSide}) {
            game->advance(tick);
            const auto &s = game->scene();
            assert(s.phase == Phase::Air && !s.grabbing && !s.flips && s.angle == s.slope);
        }
    }
    assert(a.y == b.y && b.y == c.y && a.yaw > 0 && !a.spins);
    assert(b.spinProgress > 2 * pi && b.spinProgress > a.spinProgress + 3.f &&
           b.spinProgress == -c.spinProgress && b.yaw == b.spinProgress && b.spins >= 1);
    const float yaw = b.yaw;
    heldTurn.set(Control::Down, true);
    heldTurn.advance(12 * tick);
    assert(b.yaw == yaw && b.spinProgress == yaw && b.angle == b.slope);
    heldTurn.set(Control::Right, false);
    heldTurn.set(Control::Up, false);
    heldTurn.set(Control::Down, false);
    heldTurn.advance(12 * tick);
    assert(b.yaw == yaw && b.spinProgress == yaw);
    const float shortPeak = apex(shortTurn);
    assert(apex(heldTurn) == shortPeak && apex(otherSide) == shortPeak);
    assert(b.landing != Landing::Bail && c.landing == Landing::Bail);
}

void manualRotationHold() {
    Halfpipe game;
    const auto &s = game.scene();
    launch(game);
    game.set(Control::Left, true);
    until(game, [](const auto &s) { return s.flipProgress >= 6.1f; });
    const float pitch = s.angle, flip = s.flipProgress;
    game.set(Control::Right, true);
    game.advance(12 * tick);
    assert(s.angle == pitch && s.flipProgress == flip);
    game.set(Control::Right, false);
    game.set(Control::Down, true);
    game.advance(12 * tick);
    assert(s.angle == pitch && s.flipProgress == flip && s.extending);
    game.clearInput();
    game.advance(12 * tick);
    assert(s.angle == pitch && s.flipProgress == flip && !s.extending);
    land(game);
    assert(s.landing == Landing::Clean && s.lastAward >= 400 && s.rocketTricks == 0);
}

void rocketQualification() {
    Halfpipe game;
    const auto &s = game.scene();
    launch(game);
    land(game);
    assert(s.landing == Landing::Clean && s.score && !s.rocketTricks);

    launch(game);
    for (int i = 0; i < 2; ++i) {
        game.set(Control::Up, true);
        for (int j = 0; j < 15; ++j)
            game.advance(tick);
        game.set(Control::Up, false);
        game.advance(tick);
    }
    land(game);
    assert(s.landing == Landing::Clean && !s.rocketTricks);

    launch(game);
    game.set(Control::Up, true);
    game.set(Control::Right, true);
    until(game, [](const auto &s) { return s.spinProgress > pi; });
    land(game);
    assert(s.landing == Landing::Bail && !s.rocketTricks);
}

void grabAndLand(Halfpipe &game) {
    game.set(Control::Up, true);
    until(game, [](const auto &s) { return s.grabTime > .3f; });
    game.set(Control::Up, false);
    land(game);
    assert(game.scene().landing == Landing::Clean);
}

void guideFlight(Halfpipe launched, int side) {
    const auto steer = side > 0 ? Control::GuideLeft : Control::GuideRight;
    const auto flip = side > 0 ? Control::Left : Control::Right;
    const float lipX = side * halfSpan;
    const auto step = [](Halfpipe &game, int ticks) {
        while (ticks--)
            game.advance(tick);
    };
    until(launched, [](const auto &s) { return s.lowGravity; });
    step(launched, 15);
    const auto &s = launched.scene();
    assert(s.lowGravity && s.x == lipX && !s.flipProgress);

    Halfpipe tap = launched;
    tap.set(steer, true);
    auto batched = tap;
    batched.advance(12 * tick);
    step(tap, 12);
    assert(tap.scene().x == batched.scene().x && tap.scene().y == batched.scene().y);
    const float nudge = side * (lipX - tap.scene().x);
    assert(nudge > .02f && nudge < .06f && !tap.scene().flipProgress);
    tap.set(steer, false);
    const float releaseX = tap.scene().x;
    step(tap, 60);
    const float coastX = tap.scene().x;
    step(tap, 60);
    assert(std::abs((releaseX - coastX) - (coastX - tap.scene().x)) < .001f);
    assert(tap.scene().angle == s.angle && !tap.scene().yaw);
    pitchForCoast(tap);
    land(tap);
    assert(tap.scene().landing == Landing::Clean && side * tap.scene().x > flat &&
           side * tap.scene().x < halfSpan - 2 && !tap.scene().crossed);

    Halfpipe center = launched;
    center.set(steer, true);
    step(center, 40);
    center.set(steer, false);
    turnPitch(center, 0);
    land(center);
    const float floorX = center.scene().x;
    assert(center.scene().landing == Landing::Clean && std::abs(floorX) < 2 &&
           center.scene().y == 0 && center.scene().slope == 0 && center.scene().direction == -side);
    center.advance(tick);
    const float floorTravel = side * (floorX - center.scene().x);
    assert(floorTravel > 0 && floorTravel < .1f && center.scene().y == 0);

    Halfpipe bad = launched;
    bad.set(steer, true);
    bad.set(flip, true);
    until(bad, [](const auto &s) { return std::abs(s.flipProgress) >= 2 * pi; });
    bad.set(flip, false);
    until(bad, [side](const auto &s) { return side * s.x <= -halfSpan; });
    assert(bad.scene().phase == Phase::Air && bad.scene().x == -lipX);
    land(bad);
    assert(bad.scene().crossed && bad.scene().landing == Landing::Bail && !bad.scene().steering &&
           bad.scene().x == -lipX && bad.scene().y == Halfpipe::wallHeight && !bad.scene().rocketTricks);

    launched.set(steer, true);
    launched.set(flip, true);
    assert(s.x == lipX && !s.flipProgress);
    until(launched, [](const auto &s) { return std::abs(s.flipProgress) > 3 * pi; });
    assert(s.flipProgress * side > 0 && side * s.x < halfSpan - 2);
    launched.set(flip, false);
    const float crossPitch = s.angle;
    until(launched, [&](const auto &s) { return s.x == -lipX; });
    assert(s.phase == Phase::Air && s.y > Halfpipe::wallHeight && s.angle == crossPitch);
    launched.set(steer, false);
    step(launched, 12);
    assert(s.phase == Phase::Air && s.x == -lipX && s.angle == crossPitch);
    land(launched);
    assert(s.crossed && s.landing == Landing::Clean && s.rocketTricks == 1 && s.flips == 1);
    assert(s.direction == side && s.speed > 5 && s.x == -lipX && s.y == Halfpipe::wallHeight &&
           s.x == s.landingX && s.y == s.landingY && s.angle == s.landingAngle);
}

void rocketCycle() {
    Halfpipe game;
    const auto &s = game.scene();
    launch(game);
    game.set(Control::Left, true);
    until(game, [](const auto &s) { return s.flipProgress > 2 * pi + .12f; });
    game.set(Control::Left, false);
    game.set(Control::Down, true);
    land(game);
    assert(s.landing == Landing::Clean && s.rocketTricks == 1);

    game.clearInput();
    launch(game);
    game.set(Control::Up, true);
    game.set(Control::Right, true);
    until(game, [](const auto &s) { return s.spinProgress > pi + .05f; });
    game.set(Control::Up, false);
    game.set(Control::Right, false);
    game.set(Control::Down, true);
    land(game);
    assert(s.landing == Landing::Clean && s.rocketTricks == 2);

    game.clearInput();
    launch(game);
    grabAndLand(game);
    assert(s.rocketTricks == Halfpipe::rocketCost);

    Halfpipe canceled = game;
    const auto &c = canceled.scene();
    prepare(canceled);
    canceled.set(Control::Down, false);
    assert(c.pop == Pop::Rocket && c.phase == Phase::Carve && c.rocketTricks == Halfpipe::rocketCost);
    canceled.clearInput();
    for (int i = 0; i < 160; ++i) {
        canceled.advance(tick);
        assert(c.phase == Phase::Carve && c.rocketTricks == Halfpipe::rocketCost);
    }

    Halfpipe weak = game;
    const auto &w = weak.scene();
    until(weak, [](const auto &s) { return s.y < .1f; });
    weak.set(Control::Down, true);
    weak.advance(tick);
    weak.set(Control::Down, false);
    assert(w.pop == Pop::Missed && w.rocketTricks == Halfpipe::rocketCost);
    weak.set(Control::Down, true);
    until(weak, [](const auto &s) { return s.y > 1.4f; });
    release(weak);
    assert(w.pop == Pop::Low && !w.rocketFlight && w.rocketTricks == Halfpipe::rocketCost);
    assert(apex(weak) < Halfpipe::rocketAirHeight && w.landing == Landing::Clean &&
           w.rocketTricks == Halfpipe::rocketCost);

    for (const int side : {1, -1}) {
        Halfpipe boosted = game;
        const auto &b = boosted.scene();
        boosted.set(Control::Down, true);
        until(boosted, [side](const auto &s) {
            assert(s.phase == Phase::Carve && s.rocketTricks == Halfpipe::rocketCost);
            return s.direction == side && s.loaded && s.popWindow;
        });
        release(boosted);
        const float lipX = side * halfSpan, tangent = side * pi / 2;
        assert(b.rocketFlight && !b.rocketTricks && b.pop == Pop::Rocket && b.x == lipX);
        guideFlight(boosted, side);
        const float predictedX = b.landingX, predictedY = b.landingY;
        bool lowAltitude = false, highAltitude = false;
        float lastGravity = 9.81f;
        for (int i = 0; i < 480; ++i) {
            const float previousHeight = b.height, previousSpeed = b.speed;
            boosted.advance(tick);
            assert(b.rocketFlight && !b.rocketTricks && !b.crossed);
            assert(b.x == lipX && b.angle == tangent);
            if (b.height < previousHeight)
                break;
            if (b.speed < .12f)
                continue;
            const float g = (previousSpeed - b.speed) / tick;
            assert(std::abs(g - lastGravity) < .18f);
            lastGravity = g;
            if (b.height > 2 && b.height < 5)
                lowAltitude |= std::abs(g - 9.81f) < .01f && !b.lowGravity;
            if (b.height > 11.65f)
                highAltitude |= g > 3.4f && g < 3.5f && b.lowGravity;
        }
        assert(lowAltitude && highAltitude && b.height > 11.9f &&
               b.height <= Halfpipe::rocketAirHeight + .03f);
        const float sampledApex = b.airTime;
        until(boosted, [&](const auto &s) {
            assert(s.x == lipX && s.angle == tangent && s.yaw == 0);
            return s.phase != Phase::Air;
        });
        assert(!b.rocketFlight && !b.guiding && !b.rocketTricks &&
               b.landing == Landing::Clean && std::abs(b.airTime - 2 * sampledApex) < 4 * tick);
        assert(b.direction == -side && b.x == predictedX && b.y == predictedY &&
               b.x == lipX && b.y == Halfpipe::wallHeight);
        launch(boosted);
        assert(!b.rocketFlight && b.pop == Pop::High);
        assert(apex(boosted) < Halfpipe::rocketAirHeight && b.landing == Landing::Clean);
        if (side > 0) {
            for (unsigned count = 1; count <= Halfpipe::rocketCost; ++count) {
                launch(boosted);
                assert(!b.rocketFlight);
                grabAndLand(boosted);
                assert(b.rocketTricks == count);
            }
            launch(boosted);
            assert(b.rocketFlight && !b.rocketTricks);
        }
    }
    const auto best = s.best;
    game.reset();
    assert(!s.rocketTricks && !s.rocketFlight && s.best == best && !s.score);
}

void viewportOverflight() {
    const auto tall = HalfpipeProjection::fit(599, 118, 407);
    const auto compact = HalfpipeProjection::fit(599, 118, 50);
    constexpr float halfSprite = .5f * HalfpipeAtlas::cell * HalfpipeRider::scale;
    const auto fullyAbove = [&](const HalfpipeScene &s, const HalfpipeProjection &view) {
        return s.y * view.unit() > view.floor + halfSprite * view.scale;
    };

    Halfpipe ordinary;
    ordinary.setViewportTop(compact.viewportTop());
    prepare(ordinary);
    until(ordinary, [](const auto &s) { return s.sweetSpot && s.y >= 4.7f; });
    release(ordinary);
    const auto &o = ordinary.scene();
    until(ordinary, [&](const auto &s) {
        assert(s.phase == Phase::Air && !s.rocketFlight);
        return fullyAbove(s, compact);
    });
    until(ordinary, [&](const auto &s) {
        assert(s.phase == Phase::Air);
        return s.y * compact.unit() + halfSprite * compact.scale < compact.floor;
    });
    land(ordinary);
    assert(o.landing == Landing::Clean && o.y == Halfpipe::wallHeight && o.score == o.best && o.score > 0);

    Halfpipe banked;
    banked.setViewportTop(tall.viewportTop());
    for (unsigned i = 0; i < Halfpipe::rocketCost; ++i) {
        launch(banked);
        grabAndLand(banked);
    }
    auto normal = banked;
    auto compactNormal = banked;
    compactNormal.setViewportTop(compact.viewportTop());
    launch(normal);
    launch(compactNormal);
    const float normalSpeed = normal.scene().speed;
    assert(normalSpeed == compactNormal.scene().speed);
    land(normal);
    land(compactNormal);
    assert(normal.scene().landing == Landing::Clean && compactNormal.scene().landing == Landing::Clean &&
           normal.scene().airTime == compactNormal.scene().airTime);

    auto late = banked;
    prepare(late);
    assert(!late.overflightReady());
    until(late, [&](const auto &) { return late.overflightReady(); });
    release(late);
    const auto &s = late.scene();
    const unsigned score = s.score, best = s.best, combo = s.combo;
    const float lip = s.x, launchedAt = s.elapsed;
    assert(s.rocketFlight && s.speed > normalSpeed + 3);
    until(late, [&](const auto &state) {
        assert(state.phase == Phase::Air && state.score == score && state.best == best);
        return fullyAbove(state, tall);
    });
    assert(s.lowGravity && s.guiding && s.height > Halfpipe::rocketAirHeight && s.pending > 0);

    auto resized = late;
    const auto &r = resized.scene();
    resized.setViewportTop(compact.viewportTop());
    auto bail = late;
    bail.set(Control::Up, true);
    land(bail);
    assert(bail.scene().phase == Phase::Bail && bail.scene().y == Halfpipe::wallHeight &&
           bail.scene().landing == Landing::Bail && bail.scene().score == score && bail.scene().best == best);

    late.set(Control::Up, true);
    resized.set(Control::Up, true);
    bool reentered = false;
    float peak = s.y;
    do {
        late.advance(tick);
        resized.advance(tick);
        assert(r.phase == s.phase && r.x == s.x && r.y == s.y && r.angle == s.angle &&
               r.speed == s.speed && r.airTime == s.airTime && r.pending == s.pending);
        peak = std::max(peak, s.y);
        if (s.phase == Phase::Air) {
            assert(s.score == score && s.best == best && s.combo == combo);
            if (s.grabbing && s.grabTime >= Halfpipe::grabMinimum) {
                assert(fullyAbove(s, tall) && s.lowGravity);
                late.set(Control::Up, false);
                resized.set(Control::Up, false);
            }
            reentered |= s.y * tall.unit() + halfSprite * tall.scale < tall.floor;
        }
    } while (s.phase == Phase::Air && s.elapsed - launchedAt < 12);
    const float clearance = peak - tall.viewportTop() - halfSprite / HalfpipeAtlas::pixelsPerMetre;
    assert(reentered && clearance > .2f && clearance < .5f && s.grabTime >= Halfpipe::grabMinimum);
    assert(s.phase == Phase::Carve && s.landing == Landing::Clean && r.landing == Landing::Clean &&
           s.x == lip && s.y == Halfpipe::wallHeight && s.speed > normalSpeed &&
           s.score == score + s.lastAward && s.score > score && s.best == s.score && s.combo == combo + 1);
}

void sketchySave() {
    Halfpipe game;
    launch(game);
    game.set(Control::Right, true);
    until(game, [](const auto &s) { return s.flipProgress < -5.7f; });
    game.set(Control::Right, false);
    land(game);
    const auto &s = game.scene();
    assert(s.landing == Landing::Sketchy && s.combo == 0);
    assert(s.score == s.lastAward && s.score > 0);

    Halfpipe inverted;
    launch(inverted);
    inverted.set(Control::Right, true);
    for (int i = 0; i < 50; ++i)
        inverted.advance(tick);
    inverted.set(Control::Right, false);
    land(inverted);
    assert(inverted.scene().landing == Landing::Bail && !inverted.scene().score);
}

void focusAndCadence() {
    Halfpipe a, b;
    a.set(Control::Down, true);
    a.advance(tick);
    b.advance(tick);
    assert(a.scene().loading);
    a.clearInput();
    assert(a.scene().loading);
    a.set(Control::Down, false);
    for (int i = 0; i < 480; ++i) {
        a.advance(tick);
        if (i % 2)
            b.advance(2 * tick);
    }
    assert(!a.scene().loading && !a.scene().score && a.scene().phase == Phase::Carve);
    assert(a.scene().x == b.scene().x && a.scene().y == b.scene().y);

    Halfpipe canceled;
    prepare(canceled);
    const auto atWindow = canceled.scene();
    canceled.clearInput();
    canceled.set(Control::Down, false);
    assert(canceled.scene().loading && canceled.scene().x == atWindow.x &&
           canceled.scene().speed == atWindow.speed);
    for (int i = 0; i < 360; ++i) {
        canceled.advance(tick);
        assert(canceled.scene().phase == Phase::Carve && !canceled.scene().score);
    }
    prepare(canceled);
    canceled.set(Control::Down, false);
    canceled.clearInput();
    for (int i = 0; i < 360; ++i) {
        canceled.advance(tick);
        assert(canceled.scene().phase == Phase::Carve && !canceled.scene().score);
    }
}
} // namespace

int main() {
    profile();
    pumpAndRelease();
    verticalFlights();
    snowWeighting();
    airWeighting();
    popAndReentry();
    curveAndLipContacts();
    momentumChain();
    timedExtension();
    powerCircuit();
    tricksAndRecovery();
    spinChords();
    manualRotationHold();
    rocketQualification();
    rocketCycle();
    viewportOverflight();
    sketchySave();
    focusAndCadence();
}
