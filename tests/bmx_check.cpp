#include "../src/games/bmx.hpp"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <numbers>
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

Control opposite(Control spin) {
    return spin == Control::Left ? Control::Right : Control::Left;
}

bool fullTurn(const BmxScene &s, Control spin, float margin) {
    const float angle = spin == Control::Left ? s.angle : -s.angle;
    return angle >= 2 * std::numbers::pi_v<float> + margin;
}

struct WheelClearance {
    double rear, front;
};

WheelClearance clearance(const BmxScene &s) {
    const double dx = Bmx::wheelBase * .5 * std::cos(s.angle);
    const double dy = Bmx::wheelBase * .5 * std::sin(s.angle);
    return {s.y - dy - Bmx::wheelGround(s.x - dx).y,
            s.y + dy - Bmx::wheelGround(s.x + dx).y};
}

WheelClearance clearance(const Bmx &game) {
    return clearance(game.scene());
}

double slopeAtWheel(const BmxScene &s, int side) {
    return Bmx::wheelGround(s.x + side * Bmx::wheelBase * .5 * std::cos(s.angle)).slope;
}

double wheelNormalSpeed(const BmxScene &s, int side) {
    const double dx = side * Bmx::wheelBase * .5 * std::cos(s.angle);
    const double dy = side * Bmx::wheelBase * .5 * std::sin(s.angle);
    const double slope = slopeAtWheel(s, side);
    return (s.vy - slope * s.vx + (dx + slope * dy) * s.angularVelocity) / std::hypot(1., slope);
}

BmxScene nextAirPose(BmxScene s) {
    s.x += s.vx * step;
    s.y += (s.vy - .5 * airGravity * step) * step;
    s.vy -= airGravity * step;
    s.angle += s.angularVelocity * step;
    return s;
}

double motionEnergy(const BmxScene &s) {
    return s.vx * s.vx + s.vy * s.vy + .61 * s.angularVelocity * s.angularVelocity;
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
    assert(beforeBrake > 1 && game.ground(s.x).slope == 0);
    game.set(Control::Brake, true);
    tick(120);
    const double brakeStop = s.x;
    assert(s.speed == 0 && !s.pedaling && game.ground(s.x).slope == 0);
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
        const bool rear = lean == Control::Left;
        const float sign = rear ? -1.f : 1.f;
        Bmx weightFirst, pedalFirst;
        const auto &a = weightFirst.scene(), &b = pedalFirst.scene();
        weightFirst.set(lean, true);
        weightFirst.advance(.075);
        assert(a.x == 0 && a.speed == 0 && sign * a.weight > .2f && sign * a.weight < .8f);
        weightFirst.advance(.15);
        assert(a.x == 0 && a.speed == 0 && sign * a.weight > .9f);
        weightFirst.set(Control::Pedal, true);
        pedalFirst.set(Control::Pedal, true);
        pedalFirst.advance(.25);
        pedalFirst.set(lean, true);
        for (auto *game : {&weightFirst, &pedalFirst}) {
            until(*game, [&](const auto &pose) {
                return pose.phase != Phase::Ride || -sign * pose.angle > (rear ? .1f : .06f);
            });
            const auto &s = game->scene();
            const auto tyres = clearance(*game);
            assert(s.phase == Phase::Ride && s.pedaling && s.vx > 0 && sign * s.weight > .55f);
            if (rear)
                assert(s.rearContact && !s.frontContact && std::abs(tyres.rear) < .025 &&
                       tyres.front > .09);
            else
                assert(s.frontContact && !s.rearContact && std::abs(tyres.front) < .025 &&
                       tyres.rear > .05);
        }

        const auto coastX = a.x, pedalX = b.x;
        weightFirst.set(Control::Pedal, false);
        pedalFirst.set(lean, false);
        weightFirst.advance(.18);
        pedalFirst.advance(.18);
        assert(a.phase == Phase::Ride && a.x > coastX && a.vx > 0 && !a.pedaling &&
               sign * a.weight > .9f);
        assert(b.phase == Phase::Ride && b.x > pedalX && b.pedaling && std::abs(b.weight) < .05f);
    }
}

void ordinaryTakeoffCarriesContactMotion() {
    Bmx plain, cancelled;
    plain.set(Control::Pedal, true);
    cancelled.set(Control::Pedal, true);
    cancelled.set(Control::Left, true);
    cancelled.set(Control::Right, true);
    const auto &s = plain.scene(), &same = cancelled.scene();
    for (int i = 0; i < 720 && s.phase == Phase::Ride; ++i) {
        const double x = s.x, y = s.y;
        const float vx = s.vx, vy = s.vy, angle = s.angle, rate = s.angularVelocity;
        assert(s.rearContact || s.frontContact);
        plain.advance(step);
        cancelled.advance(step);
        assert(s.phase == same.phase && s.x == same.x && s.y == same.y &&
               s.vx == same.vx && s.vy == same.vy && s.angle == same.angle &&
               s.angularVelocity == same.angularVelocity);
        if (s.phase == Phase::Air) {
            assert(s.x > x && s.x - x < .07 && std::abs(s.y - y) < .04);
            assert(std::hypot(s.vx - vx, s.vy - vy) < .14);
            assert(std::abs(s.angle - angle) < .016f && std::abs(s.angularVelocity - rate) < .1f);
        }
    }
    assert(s.phase == Phase::Air && s.vx > 0 && s.vy > 0 && !s.rearContact && !s.frontContact);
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
               s.score == 0 && !s.pedaling);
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
    assert(a.phase == Phase::Air && b.phase == Phase::Air);
    assert(a.weight < -.95f && b.weight > .95f && a.angle > b.angle + .4f);
    assert(a.vx > 0 && b.vx > 0);
    const auto rearLaunch = a, frontLaunch = b;
    Bmx released = rear;
    released.set(Control::Left, false);
    released.advance(step);
    const auto &held = released.scene();
    assert(held.phase == Phase::Air && held.angle == rearLaunch.angle &&
           held.angularVelocity == 0 && held.x > rearLaunch.x && held.y > rearLaunch.y);
    for (auto *game : {&rear, &front})
        for (int i = 0; i < 19; ++i)
            game->advance(step);
    assert(a.phase == Phase::Air && b.phase == Phase::Air);
    assert(a.angularVelocity > rearLaunch.angularVelocity + .9f &&
           b.angularVelocity < frontLaunch.angularVelocity - .9f);
}

void uphillRearLeanKeepsSupportIntoTakeoff() {
    constexpr struct {
        double pull, takeoff;
    } climbs[] = {{70., 74.65}, {104., 108.8}, {164., 166.4}, {408., 413.05}};
    Bmx ordinary;
    const auto &path = ordinary.scene();
    ordinary.set(Control::Pedal, true);
    for (const auto climb : climbs) {
        for (int i = 0; path.x < climb.pull && i < 30 * 240; ++i)
            ordinary.advance(step);
        assert(path.phase == Phase::Ride && path.x >= climb.pull);
        assert(climb.pull == 164 ? path.speed > 7 && path.speed < 9 : path.speed > 11);
        Bmx lean = ordinary;
        const auto &s = lean.scene();
        lean.set(Control::Left, true);
        const auto score = s.score;
        bool supportedPastOldLimit = false, clearedRamp = false;
        for (int i = 0; i < 240 && !clearedRamp; ++i) {
            const auto before = s;
            lean.advance(step);
            const auto gaps = clearance(s);
            assert(s.phase != Phase::Bail && s.pedaling && s.x > before.x &&
                   s.score == score && std::min(gaps.rear, gaps.front) > -.00001);
            if (s.phase == Phase::Ride && s.rearContact && !s.frontContact) {
                const double slope = slopeAtWheel(s, -1);
                const double axleX = Bmx::wheelBase * .5 * std::cos(s.angle);
                if (slope > .7 && axleX - Bmx::wheelRadius * slope / std::hypot(1., slope) < -.01) {
                    assert(std::abs(gaps.rear) < .0002 && gaps.front > .5 && s.weight < -.9f);
                    supportedPastOldLimit = true;
                }
            }
            clearedRamp = s.phase == Phase::Air && gaps.rear > .008 && gaps.front > .5;
        }
        assert(supportedPastOldLimit && clearedRamp && s.x > climb.takeoff &&
               s.vx > 4 && s.vy > 5 && s.angularVelocity > 2);
    }
}

void shortFlatPullStaysSupported() {
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    game.advance(.25);
    game.set(Control::Left, true);
    game.advance(.075);
    assert(s.phase == Phase::Ride && s.rearContact && s.pedaling);
    game.set(Control::Left, false);
    game.set(Control::Pedal, false);
    for (int i = 0; i < 80; ++i) {
        game.advance(step);
        assert(s.phase == Phase::Ride && (s.rearContact || s.frontContact) &&
               !s.flips && !s.lastAward && game.ground(s.x + Bmx::wheelBase * .5).y == 0);
    }
}

void flatBackflip(double frame, float leanAt, float margin, bool coastInAir = false) {
    constexpr float tau = 2 * std::numbers::pi_v<float>;
    Bmx game;
    const auto flat = [&](const auto &s) {
        const double dx = Bmx::wheelBase * .5 * std::cos(s.angle);
        return game.ground(s.x - dx).y == 0 && game.ground(s.x + dx).y == 0;
    };
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    until(game, [&](const auto &pose) { return pose.elapsed >= leanAt; }, frame);
    assert(flat(s) && s.phase == Phase::Ride && s.rearContact && s.frontContact &&
           (leanAt == 0 ? s.speed == 0 : s.pedaling && s.speed > .5f));
    game.set(Control::Left, true);
    bool liftedFront = false;
    BmxScene supported;
    until(game, [&](const auto &pose) {
        if (pose.phase == Phase::Ride) {
            assert(flat(pose) && pose.rearContact && (pose.elapsed == 0 || pose.pedaling));
            liftedFront |= !pose.frontContact;
            supported = pose;
        }
        return pose.phase != Phase::Ride;
    });
    assert(flat(s) && liftedFront && s.phase == Phase::Air && !s.rearContact && !s.frontContact &&
           s.pedaling && s.vy > 2 && s.vx > 2 && s.angle > supported.angle &&
           std::hypot(s.vx - supported.vx, s.vy - supported.vy) < .16 &&
           std::abs(s.angularVelocity - supported.angularVelocity) < .4f);
    if (coastInAir)
        game.set(Control::Pedal, false);

    Bmx shortTurn = game;
    const auto &shortPose = shortTurn.scene();
    until(shortTurn, [](const auto &pose) { return pose.angle > 1.8f; }, frame);
    assert(shortPose.phase == Phase::Air);
    shortTurn.set(Control::Left, false);
    until(shortTurn, [](const auto &pose) { return pose.phase != Phase::Air; }, frame);
    assert(!shortPose.flips && shortPose.score < 490);

    bool inverted = false;
    float highest = s.angle;
    const auto sample = [&](const auto &pose) {
        assert(flat(pose));
        if (pose.phase == Phase::Air) {
            assert(!pose.score && !pose.rearContact && !pose.frontContact);
            if (pose.angle < tau - .18f)
                assert(!pose.flips);
            inverted |= pose.angle >= 3 && pose.angle <= 3.4f && pose.height > .75f;
            highest = std::max(highest, pose.angle);
        }
    };
    until(game, [&](const auto &pose) {
        sample(pose);
        return pose.phase != Phase::Air || fullTurn(pose, Control::Left, margin);
    }, frame);
    assert(inverted && s.phase == Phase::Air && s.angularVelocity > 0);
    game.set(Control::Left, false);
    until(game, [&](const auto &pose) {
        sample(pose);
        return pose.phase != Phase::Air;
    }, frame);
    assert(highest > tau - .18f && s.phase == Phase::Ride && s.landing == Landing::Clean &&
           s.flips == 1 && !s.frontFlips && s.lastAward == 490 && s.score == 490);
}

void flatBackflipAfterFirstRamp() {
    constexpr double frame = 1. / 60;
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    until(game, [](const auto &pose) { return pose.phase == Phase::Air; }, frame);
    until(game, [](const auto &pose) { return pose.phase != Phase::Air; }, frame);
    assert(s.landing == Landing::Clean && s.score == 40);

    game.set(Control::Brake, true);
    for (int i = 0; i < 28; ++i)
        game.advance(frame);
    game.set(Control::Brake, false);
    game.set(Control::Left, true);
    until(game, [](const auto &pose) { return pose.phase != Phase::Ride; }, frame);
    assert(s.phase == Phase::Air && s.x > 29 && s.vx > 3 && s.pedaling &&
           game.ground(s.x - Bmx::wheelBase * .5).y == 0);
    until(game, [](const auto &pose) {
        return pose.phase != Phase::Air || fullTurn(pose, Control::Left, .06f);
    }, frame);
    assert(s.phase == Phase::Air && s.score == 40);
    game.set(Control::Left, false);
    until(game, [](const auto &pose) { return pose.phase != Phase::Air; }, frame);
    assert(s.phase == Phase::Ride && s.landing == Landing::Clean && s.flips == 1 &&
           s.lastAward == 612 && s.score == 652 && s.combo == 2 &&
           game.ground(s.x + Bmx::wheelBase * .5).y == 0);
}

void flatWheelieOverbalanceDoesNotLaunch() {
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    game.advance(.25);
    game.set(Control::Pedal, false);
    game.set(Control::Left, true);
    float steepest = 0;
    until(game, [&](const auto &pose) {
        if (pose.phase == Phase::Ride) {
            assert(game.ground(pose.x + Bmx::wheelBase / 2).y == 0 &&
                   pose.rearContact && !pose.score);
            steepest = std::max(steepest, pose.angle);
        }
        return pose.phase != Phase::Ride;
    });
    assert(steepest > 1.4f && s.phase == Phase::Bail && s.landing == Landing::Bail &&
           !s.score);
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
    Bmx left = coast, right = coast, both = coast, pedal = coast, brake = coast, trickLeft = coast,
        pedalLeft = coast, pedalRight = coast;
    left.set(Control::Left, true);
    trickLeft.set(Control::Left, true);
    trickLeft.set(Control::Trick, true);
    right.set(Control::Right, true);
    both.set(Control::Right, true);
    both.set(Control::Left, true);
    pedal.set(Control::Pedal, true);
    brake.set(Control::Brake, true);
    brake.set(Control::Pedal, true);
    pedalLeft.set(Control::Pedal, true);
    pedalLeft.set(Control::Left, true);
    pedalRight.set(Control::Right, true);
    pedalRight.set(Control::Pedal, true);
    for (int i = 0; i < 48; ++i)
        for (auto *game :
             {&coast, &left, &right, &both, &pedal, &brake, &trickLeft, &pedalLeft, &pedalRight})
            game->advance(step);
    const auto &neutral = coast.scene(), &ccw = left.scene(), &cw = right.scene(),
               &cancelled = both.scene(), &faster = pedal.scene(), &slower = brake.scene();
    assert(cancelled.phase == Phase::Air && cancelled.weight == neutral.weight &&
           cancelled.angle == neutral.angle && cancelled.angularVelocity == neutral.angularVelocity &&
           cancelled.x == neutral.x && cancelled.y == neutral.y);
    both.set(Control::Right, false);
    both.advance(.08);
    assert(cancelled.angularVelocity > neutral.angularVelocity + 1);
    for (const auto *s : {&ccw, &cw, &faster, &slower}) {
        assert(s->phase == Phase::Air && s->y == neutral.y && s->vy == neutral.vy);
        assert(s->vx >= 0);
    }
    assert(ccw.angle > neutral.angle + .2f && ccw.angularVelocity > 0);
    assert(cw.angle < neutral.angle - .2f && cw.angularVelocity < 0);
    const auto &oneHand = trickLeft.scene();
    assert(oneHand.phase == Phase::Air && oneHand.trick &&
           oneHand.x == ccw.x && oneHand.y == ccw.y && oneHand.angle == ccw.angle);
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
    Bmx chord = left;
    chord.set(Control::Right, true);
    const auto spinning = ccw;
    left.set(Control::Left, false);
    for (int i = 0; i < 60; ++i) {
        left.advance(step);
        chord.advance(step);
    }
    assert(ccw.phase == Phase::Air && ccw.angularVelocity == 0 && ccw.angle == spinning.angle &&
           ccw.x > spinning.x && ccw.y > spinning.y &&
           chord.scene().angle == ccw.angle && chord.scene().angularVelocity == 0);
    left.set(Control::Right, true);
    chord.set(Control::Left, false);
    left.advance(step);
    chord.advance(step);
    assert(ccw.phase == Phase::Air && ccw.angularVelocity < 0 && ccw.angle < spinning.angle &&
           chord.scene().angle == ccw.angle && chord.scene().angularVelocity == ccw.angularVelocity);
    until(brake, [](const auto &s) { return s.phase != Phase::Air || s.vx <= 0; });
    assert(slower.phase == Phase::Air && slower.vx == 0);
    const double stopped = slower.x;
    brake.advance(.1);
    assert(slower.phase == Phase::Air && slower.x == stopped && slower.vx == 0);
}

void releaseHoldsAngleBeforeFullTurn() {
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    until(game, [](const auto &pose) { return pose.phase == Phase::Air; });
    game.set(Control::Left, true);
    until(game, [](const auto &pose) { return pose.angle >= 6.15f; });
    assert(s.phase == Phase::Air && !s.flips && s.angularVelocity > 0);
    const auto release = s;
    game.set(Control::Left, false);
    for (int i = 0; i < 36; ++i)
        game.advance(step);
    assert(s.phase == Phase::Air && !s.flips && !s.score &&
           s.angularVelocity == 0 && s.angle == release.angle && s.x > release.x);
    game.set(Control::Left, true);
    until(game, [](const auto &pose) { return pose.phase != Phase::Air || pose.flips; });
    assert(s.phase == Phase::Air && s.flips == 1 && s.angle > release.angle);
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

void rideFlip(bool forward, double frame, FlipStart start, float margin) {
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
    assert(s.phase == Phase::Air);
    const float onset = s.airTime;
    until(game, [&](const auto &pose) { return pose.airTime >= onset + .1f; }, frame);
    assert(s.phase == Phase::Air && s.pedaling && (forward ? s.angularVelocity < -2 : s.angularVelocity > 2));
    until(game, [&](const auto &pose) {
        return pose.phase != Phase::Air || fullTurn(pose, lean, margin);
    }, frame);
    assert(s.phase == Phase::Air && s.pending > 0 && s.score == 0);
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
    manual.advance(.25);
    manual.set(Control::Pedal, false);
    manual.set(Control::Left, true);
    for (int i = 0; i < 120; ++i) {
        assert(s.phase == Phase::Ride && s.rearContact && s.score == 0);
        manual.advance(step);
    }
    const auto tyres = clearance(manual);
    assert(s.phase == Phase::Ride && s.wheelie && s.angle > .3f &&
           std::abs(tyres.rear) < .02 && tyres.front > .2);
    manual.set(Control::Left, false);
    until(manual, [](const auto &pose) { return pose.frontContact || pose.phase != Phase::Ride; });
    assert(s.phase == Phase::Ride && s.frontContact && !s.wheelie && s.wheeliePoints > 0 && s.score > 0);
    assert(std::abs(clearance(manual).front) < .035);
}

void reachAir(Bmx &game) {
    game.set(Control::Pedal, true);
    until(game, [](const auto &pose) { return pose.phase == Phase::Air; });
}

BmxScene beforeTouchdown(Bmx &game) {
    BmxScene airborne;
    until(game, [&](const auto &pose) {
        if (pose.phase != Phase::Air)
            return true;
        airborne = pose;
        return false;
    });
    return airborne;
}

void bothWheelsSettleUnderBrakeAndTrick() {
    Bmx game;
    const auto &s = game.scene();
    reachAir(game);
    game.set(Control::Brake, true);
    game.set(Control::Trick, true);
    game.set(Control::Right, true);
    for (int i = 0; i < 45; ++i)
        game.advance(step);
    game.set(Control::Right, false);
    const auto airborne = beforeTouchdown(game);
    const auto free = nextAirPose(airborne);
    const auto penetration = clearance(free);
    assert(airborne.trick && airborne.trickTime > .2f && airborne.vx == 0 &&
           penetration.rear < -.004 && penetration.front < -.004 &&
           std::abs(slopeAtWheel(free, -1) - slopeAtWheel(free, 1)) > .015);
    const auto gaps = clearance(s);
    assert(s.phase == Phase::Ride && s.landing == Landing::Sketchy && s.rearContact && s.frontContact &&
           std::abs(gaps.rear) < .00015 && std::abs(gaps.front) < .00015 &&
           std::abs(s.angle - airborne.angle) < .02 && s.x - airborne.x < .01 &&
           std::abs(wheelNormalSpeed(s, -1)) < .01 && std::abs(wheelNormalSpeed(s, 1)) < .01 &&
           s.vx == 0 && s.speed == 0 && s.score == 20 && s.lastAward == 20 && !s.pending);
    const auto x = s.x;
    for (int i = 0; i < 48; ++i) {
        game.advance(step);
        assert(s.phase == Phase::Ride && s.rearContact && s.frontContact && s.x == x &&
               s.score == 20 && s.speed == 0);
    }
}

void progressiveTireContactDoesNotPullOrAwardTwice() {
    Bmx game;
    const auto &s = game.scene();
    reachAir(game);
    game.set(Control::Trick, true);
    until(game, [](const auto &pose) { return pose.airTime >= .04166f; });
    game.set(Control::Right, true);
    for (int i = 0; i < 38; ++i)
        game.advance(step);
    game.set(Control::Right, false);
    const auto free = nextAirPose(beforeTouchdown(game));
    const auto approach = clearance(free);
    assert(approach.front < -.004 && approach.rear > .004 && approach.rear < .015 && free.trick);
    const auto front = clearance(s);
    assert(s.phase == Phase::Ride && s.landing == Landing::Sketchy && s.frontContact && !s.rearContact &&
           std::abs(front.front) < .00015 && front.rear > .005 &&
           std::abs(wheelNormalSpeed(s, 1)) < .02 && wheelNormalSpeed(s, -1) < -2 &&
           s.vx < free.vx && motionEnergy(s) < motionEnergy(free) && s.score == 20);
    const auto frontMotion = s;
    game.advance(step);
    const auto rear = clearance(s);
    assert(s.phase == Phase::Ride && s.rearContact && std::abs(rear.rear) < .00015 &&
           std::abs(wheelNormalSpeed(s, -1)) < .02 && wheelNormalSpeed(s, 1) > 0 &&
           s.x > frontMotion.x && motionEnergy(s) < motionEnergy(frontMotion) && s.score == 20);
    for (int i = 0; i < 60; ++i) {
        game.advance(step);
        assert(s.phase == Phase::Ride && s.score == 20 && (s.rearContact || s.frontContact));
    }
}

void uprightTirePairAbsorbsFastRotation() {
    Bmx game;
    const auto &s = game.scene();
    reachAir(game);
    for (int i = 0; i < 12 * 240 && (s.x < 70 || s.phase != Phase::Air); ++i)
        game.advance(step);
    assert(s.x > 70 && s.phase == Phase::Air);
    const auto score = s.score;
    for (int i = 0; i < 261; ++i)
        game.advance(step);
    game.set(Control::Left, true);
    const auto free = nextAirPose(beforeTouchdown(game));
    game.set(Control::Left, false);
    const auto approach = clearance(free);
    assert(approach.rear < -.002 && approach.front < -.002 &&
           std::abs(free.angularVelocity) > 8 && std::cos(free.angle) > .98 &&
           std::abs(slopeAtWheel(free, -1) - slopeAtWheel(free, 1)) > .01);
    assert(s.phase == Phase::Ride && s.landing == Landing::Sketchy &&
           (s.rearContact || s.frontContact) && std::abs(s.angle) < .12 &&
           s.vx < free.vx && motionEnergy(s) < motionEnergy(free) && s.score > score);
    const auto banked = s.score;
    for (int i = 0; i < 36; ++i) {
        game.advance(step);
        const auto gaps = clearance(s);
        assert(s.phase == Phase::Ride && std::min(gaps.rear, gaps.front) > -.00001 &&
               (s.frontContact || s.rearContact) && s.score == banked);
    }
}

Bmx highKicker(double x) {
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    for (int i = 0; i < 12 * 240 && (s.x < x || s.phase != Phase::Air); ++i)
        game.advance(step);
    assert(s.x >= x && s.x < x + 1 && s.phase == Phase::Air && s.vy > 6);
    return game;
}

void fastBalancedTrickLandingsKeepRolling() {
    enum Tire { Rear = -1, Both, Front };
    constexpr struct {
        Tire first;
        int rotation;
        bool heldTrick;
        unsigned award;
    } trials[] = {{Front, 202, false, 481}, {Front, 202, true, 368}, {Both, 196, true, 368},
                  {Rear, 196, false, 502}};
    const auto firstKicker = highKicker(75), secondKicker = highKicker(109);
    for (const auto trial : trials) {
        const bool rear = trial.first == Rear;
        const auto rotation = rear ? Control::Left : Control::Right;
        Bmx game = rear ? secondKicker : firstKicker;
        const auto &s = game.scene();
        const auto score = s.score;
        game.set(Control::Trick, true);
        for (int i = 0; i < 245; ++i) {
            if (i == 85 && !trial.heldTrick)
                game.set(Control::Trick, false);
            game.advance(step);
        }
        game.set(rotation, true);
        for (int i = 0; i < trial.rotation; ++i)
            game.advance(step);
        game.set(rotation, false);
        game.set(opposite(rotation), true);
        const auto free = nextAirPose(beforeTouchdown(game));
        game.set(opposite(rotation), false);
        const auto approach = clearance(free);
        const auto seated = clearance(s);
        const int side = rear ? -1 : 1;
        assert(free.trick == trial.heldTrick && free.trickTime > .2f &&
               (rear ? free.flips : free.frontFlips) == 1 &&
               std::abs(std::remainder(free.angle, 2 * std::numbers::pi_v<double>)) < .18 &&
               wheelNormalSpeed(free, side) < -11);
        if (trial.first == Both) {
            assert(approach.rear < -.003 && approach.front < -.003 &&
                   s.rearContact && s.frontContact && std::abs(wheelNormalSpeed(s, -1)) < .02 &&
                   std::abs(seated.rear) < .00015);
        } else {
            assert((rear ? approach.rear : approach.front) < -.015 &&
                   (rear ? approach.front : approach.rear) > .02 &&
                   s.rearContact == rear && s.frontContact != rear &&
                   (rear ? seated.front : seated.rear) > .02 && side * s.angularVelocity > 0);
        }
        assert(s.phase == Phase::Ride && s.landing == Landing::Sketchy && s.score == score + trial.award &&
               s.lastAward == trial.award && !s.pending && std::abs(s.angle) < .14 &&
               std::abs(rear ? seated.rear : seated.front) < .00015 &&
               std::abs(wheelNormalSpeed(s, side)) < .02 && s.vx > free.vx * .7f &&
               motionEnergy(s) < motionEnergy(free));
        const double caught = s.x;
        bool bothSeated = s.rearContact && s.frontContact;
        for (int i = 0; i < 108; ++i) {
            game.advance(step);
            const auto gaps = clearance(s);
            assert(s.phase == Phase::Ride && (s.rearContact || s.frontContact) &&
                   std::min(gaps.rear, gaps.front) > -.00001 && s.score == score + trial.award);
            bothSeated |= s.rearContact && s.frontContact;
        }
        assert(bothSeated && s.x > caught + 3 && s.vx > 8);
    }
}

void highHeadStrikeStillBails() {
    auto game = highKicker(109);
    const auto &s = game.scene();
    const auto score = s.score;
    game.set(Control::Left, true);
    for (int i = 0; i < 92; ++i)
        game.advance(step);
    game.set(Control::Left, false);
    const auto free = nextAirPose(beforeTouchdown(game));
    const auto gaps = clearance(free);
    assert(free.vy < -9 && std::cos(free.angle) < -.9 && std::min(gaps.rear, gaps.front) > .5 &&
           s.phase == Phase::Bail && s.landing == Landing::Bail && s.score == score &&
           !s.pending && !s.lastAward);
}

void leanDuringAir(Bmx &game, int ticks) {
    for (int i = 0; i < 48; ++i)
        game.advance(step);
    game.set(Control::Left, true);
    for (int i = 0; i < ticks; ++i)
        game.advance(step);
    assert(game.scene().phase == Phase::Air);
    game.set(Control::Left, false);
}

void assertRearLanding(Bmx &game, bool flat) {
    const auto &s = game.scene();
    const auto score = s.score;
    BmxScene airborne;
    until(game, [&](const auto &pose) {
        if (pose.phase != Phase::Air)
            return true;
        airborne = pose;
        return false;
    });
    const auto tyres = clearance(game);
    const auto surface = game.wheelGround(s.x - Bmx::wheelBase * .5 * std::cos(s.angle));
    const double pitch = s.angle - std::atan(surface.slope);
    const double norm = std::hypot(1., surface.slope);
    const double normal = (s.vy - s.vx * surface.slope) / norm -
                          Bmx::wheelBase * .5 * std::cos(pitch) * s.angularVelocity;
    assert(flat ? surface.slope == 0 : surface.slope < -.015);
    assert(s.phase == Phase::Ride && s.rearContact && !s.frontContact && s.wheelie &&
           s.vx > 2 && s.angularVelocity < -.65f && pitch > .69 &&
           std::abs(tyres.rear) < .005 && tyres.front > .5 && std::abs(normal) < .012);
    assert(s.x > airborne.x && s.x - airborne.x < .075 && std::abs(s.y - airborne.y) < .04 &&
           std::abs(s.angle - airborne.angle) < .03 && s.vx > airborne.vx * .6f);
    assert(s.landing == Landing::Sketchy && s.lastAward > 0 && s.score == score + s.lastAward);
    const auto award = s.score;
    const double x = s.x;
    until(game, [&](const auto &pose) {
        assert(pose.phase == Phase::Ride && pose.x >= x && pose.score == award &&
               (pose.rearContact || pose.frontContact));
        return pose.frontContact;
    });
    assert(std::abs(clearance(game).front) < .005 && s.x > x + .4);
    for (int i = 0; i < 36; ++i) {
        game.advance(step);
        assert(s.phase == Phase::Ride && s.score == award);
    }
}

void rearFirstImpactCarriesSupportedMotion() {
    Bmx ramp;
    reachAir(ramp);
    leanDuringAir(ramp, 38);
    assertRearLanding(ramp, false);

    const auto pullAndTrim = [](Bmx &game, int trim) {
        game.set(Control::Pedal, true);
        game.set(Control::Left, true);
        until(game, [](const auto &pose) { return pose.phase != Phase::Ride; });
        assert(game.scene().phase == Phase::Air);
        game.set(Control::Left, false);
        game.set(Control::Right, true);
        for (int i = 0; i < trim; ++i)
            game.advance(step);
        game.set(Control::Right, false);
        assert(game.scene().phase == Phase::Air);
    };

    Bmx flat;
    flat.set(Control::Pedal, true);
    for (int i = 0; i < 36; ++i)
        flat.advance(step);
    pullAndTrim(flat, 118);
    assertRearLanding(flat, true);

    Bmx dish;
    reachAir(dish);
    until(dish, [](const auto &pose) { return pose.phase != Phase::Air; });
    dish.set(Control::Brake, true);
    for (int i = 0; i < 106; ++i)
        dish.advance(step);
    dish.clearInput();
    until(dish, [](const auto &pose) { return pose.x >= 36; });
    pullAndTrim(dish, 116);
    assertRearLanding(dish, false);
    assert(dish.ground(dish.scene().x).y < 0);
}

void unrecoverableRearImpactsBail() {
    Bmx steep, fast;
    reachAir(steep);
    leanDuringAir(steep, 70);
    until(steep, [](const auto &pose) { return pose.phase != Phase::Air; });
    assert(steep.scene().phase == Phase::Bail && !steep.scene().score && !steep.scene().lastAward);

    reachAir(fast);
    until(fast, [](const auto &pose) { return pose.airTime >= 1.15; });
    fast.set(Control::Left, true);
    float rate = 0;
    until(fast, [&](const auto &pose) {
        if (pose.phase != Phase::Air)
            return true;
        rate = pose.angularVelocity;
        return false;
    });
    assert(rate > 4.5f && fast.scene().phase == Phase::Bail && !fast.scene().score && !fast.scene().lastAward);
}

void courseContoursRemainTireSafe() {
    double deepest = 0, highest = 0, steepest = 0;
    for (double x = -2.02; x <= Bmx::finishX + 5; x += .075) {
        const auto s = Bmx::ground(x), wheel = Bmx::wheelGround(x);
        const double norm = std::hypot(1., wheel.slope);
        const auto dirt = Bmx::ground(x + Bmx::wheelRadius * wheel.slope / norm);
        assert(std::abs(wheel.y - dirt.y - Bmx::wheelRadius / norm) < .00002 &&
               std::abs(wheel.slope - dirt.slope) < .00002);
        const auto before = Bmx::ground(x - .00005), after = Bmx::ground(x + .00005);
        assert(std::abs((after.y - before.y) / .0001 - s.slope) < .0002 &&
               std::abs(after.slope - before.slope) < .001);
        assert(std::abs(s.slope) <= 1.01 && std::abs(s.y) < 4.3);
        deepest = std::min(deepest, s.y);
        highest = std::max(highest, s.y);
        steepest = std::max(steepest, s.slope);
    }
    assert(deepest < -3 && highest > 3.4 && steepest > .9);
    for (double x = Bmx::finishX - 18; x < Bmx::finishX + 5; x += .25)
        assert(Bmx::ground(x).y == 0 && Bmx::ground(x).slope == 0);
}

BmxScene pedalThroughCourse(double frame) {
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    unsigned jumps = 0, early = 0, clean = 0;
    double launch = 0;
    float peak = 0;
    for (int i = 0; i * frame < 60 && s.phase != Phase::Finished; ++i) {
        const auto before = s;
        assert(s.x < Bmx::finishX);
        game.advance(frame);
        assert(s.phase != Phase::Bail && s.x >= before.x);
        if (frame == step) {
            const auto tires = clearance(game);
            assert(std::min(tires.rear, tires.front) > -.035 && s.x - before.x < .075);
        }
        if (s.phase == Phase::Air) {
            if (before.phase != Phase::Air) {
                launch = s.x;
                peak = 0;
                if (frame == step)
                    assert(std::hypot(s.vx - before.vx, s.vy - before.vy) < .13 &&
                           std::abs(s.angle - before.angle) < .025);
            }
            peak = std::max(peak, s.height);
        } else if (before.phase == Phase::Air) {
            assert(before.airTime > .25f && s.x - launch > 2);
            if (peak > 1 && launch > 28) {
                assert(before.airTime > .75f && s.x - launch > 9);
                ++jumps;
                early += launch < 130;
                clean += s.landing == Landing::Clean;
            }
        }
    }
    assert(s.phase == Phase::Finished && s.x == Bmx::finishX && s.elapsed > 38 && s.elapsed < 58 &&
           s.rearContact && s.frontContact && jumps >= 8 && early >= 2 && clean >= 2 && s.score > 0);
    const auto finish = s;
    game.set(Control::Pedal, true);
    game.set(Control::Left, true);
    assert(!game.advance(.25) && s.elapsed == finish.elapsed && s.x == finish.x &&
           s.score == finish.score && !s.pedaling);
    game.reset();
    assert(s.phase == Phase::Ride && !s.elapsed && !s.x && !s.score && s.best == finish.score);
    return finish;
}

void steepKickerRestartsFromTheTires() {
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    for (int i = 0; s.x <= 64 && i < 9 * 240; ++i)
        game.advance(step);
    assert(s.x > 64);
    game.set(Control::Brake, true);
    until(game, [](const auto &pose) { return pose.speed == 0; });
    game.set(Control::Brake, false);
    until(game, [](const auto &pose) { return pose.x > 73; });
    game.set(Control::Brake, true);
    until(game, [](const auto &pose) { return pose.speed == 0; });
    assert(s.phase == Phase::Ride && s.rearContact && Bmx::ground(s.x).slope > .78);
    game.set(Control::Brake, false);
    until(game, [](const auto &pose) { return pose.x >= 74.9; });
    assert(s.phase == Phase::Ride && s.vx > 1 && s.vx < 2.2);
    game.set(Control::Pedal, false);
    bool straddledCrest = false;
    until(game, [&](const auto &pose) {
        const auto gaps = clearance(pose);
        assert(pose.phase == Phase::Ride && (pose.rearContact || pose.frontContact) &&
               std::min(gaps.rear, gaps.front) > -.00001);
        if (pose.rearContact && pose.frontContact &&
            slopeAtWheel(pose, -1) > .6 && slopeAtWheel(pose, 1) < -.15) {
            assert(std::abs(gaps.rear) < .00015 && std::abs(gaps.front) < .00015 &&
                   wheelNormalSpeed(pose, -1) > -.04 && wheelNormalSpeed(pose, 1) > -.04);
            straddledCrest = true;
        }
        return pose.x > 77;
    });
    assert(straddledCrest && s.vx > 1 && !s.pedaling);
}

void finishesWhileAirborneWithoutBanking() {
    Bmx game;
    const auto &s = game.scene();
    game.set(Control::Pedal, true);
    for (int i = 0; s.x <= 507 && i < 58 * 240; ++i)
        game.advance(step);
    assert(s.phase == Phase::Ride && s.x > 507);
    game.set(Control::Brake, true);
    until(game, [](const auto &pose) { return pose.speed < 3; });
    game.clearInput();
    until(game, [](const auto &pose) { return pose.x > 515; });
    game.set(Control::Pedal, true);
    game.set(Control::Left, true);
    until(game, [](const auto &pose) { return pose.phase != Phase::Ride; });
    assert(s.phase == Phase::Air && s.x < Bmx::finishX);
    const auto score = s.score;
    until(game, [](const auto &pose) { return pose.phase != Phase::Air; });
    assert(s.phase == Phase::Finished && s.x == Bmx::finishX && s.height > .5f &&
           !s.rearContact && !s.frontContact && s.score == score && !s.pending);
    assert(!game.advance(.25));
}

void headFirstBailDoesNotBankOrTeleport() {
    Bmx game;
    const auto &s = game.scene();
    reachAir(game);
    for (int i = 0; i < 40; ++i)
        game.advance(step);
    game.set(Control::Left, true);
    const auto free = nextAirPose(beforeTouchdown(game));
    const auto gaps = clearance(free);
    const double headX = .24 + Bmx::leanReach * free.weight, headY = .98;
    const double helmet = free.y + headY * std::cos(free.angle) + headX * std::sin(free.angle) - .16 -
                          Bmx::ground(free.x - headY * std::sin(free.angle) + headX * std::cos(free.angle)).y;
    assert(helmet < 0 && gaps.rear > .2 && gaps.front > .2 &&
           s.phase == Phase::Bail && s.landing == Landing::Bail &&
           !s.rearContact && !s.frontContact && s.score == 0 && s.pending == 0);
    game.clearInput();
    const double crashX = s.x;
    for (int i = 0; i < 480 && s.phase == Phase::Bail; ++i) {
        const double before = s.x;
        game.advance(step);
        assert(s.x >= before && s.x - before < .08);
    }
    assert(s.phase == Phase::Ride && s.x - crashX < 1 && s.score == 0);
    const double remountX = s.x;
    assert(game.ground(remountX).slope < 0);
    for (int i = 0; i < 720; ++i)
        game.advance(step);
    assert(s.phase == Phase::Ride && s.x == remountX && s.speed == 0);
    game.set(Control::Pedal, true);
    until(game, [&](const auto &pose) { return pose.x > remountX + 6; });
    assert(s.phase == Phase::Ride && s.pedaling && s.speed > 1);
}
} // namespace

int main() {
    courseContoursRemainTireSafe();
    const auto fine = pedalThroughCourse(step), coarse = pedalThroughCourse(1. / 60);
    assert(std::abs(fine.elapsed - coarse.elapsed) < .05f && fine.score == coarse.score);
    steepKickerRestartsFromTheTires();
    finishesWhileAirborneWithoutBanking();
    rearFirstImpactCarriesSupportedMotion();
    bothWheelsSettleUnderBrakeAndTrick();
    progressiveTireContactDoesNotPullOrAwardTwice();
    uprightTirePairAbsorbsFastRotation();
    fastBalancedTrickLandingsKeepRolling();
    highHeadStrikeStillBails();
    unrecoverableRearImpactsBail();
    pedalFromRestAndCoast();
    groundWeightFollowsHeldArrows();
    ordinaryTakeoffCarriesContactMotion();
    slowRolloffStaysOnTheTires();
    rearLeanCarriesThroughTheRamp();
    uphillRearLeanKeepsSupportIntoTakeoff();
    shortFlatPullStaysSupported();
    flatBackflip(step, 0, .04f);
    flatBackflip(1. / 60, .16f, .10f);
    flatBackflip(1. / 60, .40f, .10f, true);
    flatBackflipAfterFirstRamp();
    flatWheelieOverbalanceDoesNotLaunch();
    flowRewardsDoNotDriveTheBike();
    airborneRotationAndSpeedAreSeparate();
    releaseHoldsAngleBeforeFullTurn();
    fixedStepCadence();
    for (bool forward : {false, true})
        for (auto start : {FlipStart::Crest, FlipStart::Takeoff, FlipStart::Late}) {
            rideFlip(forward, step, start, 0);
            rideFlip(forward, 1. / 60, start, .07f);
        }
    wheelieAwardsOnContact();
    headFirstBailDoesNotBankOrTeleport();
}
