#include "bmx.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace blast::games {
namespace {
using Control = BmxControl;
using Phase = BmxPhase;
using Landing = BmxLanding;
constexpr double step = 1. / 240, groundGravity = 9.81, airGravity = 8.9,
                 axle = Bmx::wheelBase / 2, wheel = Bmx::wheelRadius;
constexpr float tau = std::numbers::pi_v<float> * 2;
constexpr float brakeTorque = 36, spotTorque = 145, airDrive = 5, brake = 14;
constexpr double inertia = .61, separationSlop = .000001, contactSlop = .0001;
constexpr double contactTravel = airGravity * step * step;

struct Pose {
    double x, y, angle;
};

struct Velocity {
    double x, y, rate;
};

struct Contact {
    double gap, nx, ny, arm, height;

    double response(const Contact &other) const {
        return nx * other.nx + ny * other.ny + arm * other.arm / inertia;
    }
    double normal(Velocity v) const { return nx * v.x + ny * v.y + arm * v.rate; }
    double slope() const { return -nx / ny; }
    bool seated() const { return gap <= contactSlop; }
};

struct Tires {
    Contact rear, front;

    Velocity reaction(double back, double ahead) const {
        if (back >= 0 && ahead >= 0)
            return {};
        const double a = rear.response(rear), b = rear.response(front), c = front.response(front);
        double r = std::max(0., -back / a), f = std::max(0., -ahead / c);
        if (ahead + b * r >= 0)
            f = 0;
        else if (back + b * f >= 0)
            r = 0;
        else {
            const double det = a * c - b * b;
            r = (b * ahead - c * back) / det;
            f = (b * back - a * ahead) / det;
        }
        return {r * rear.nx + f * front.nx, r * rear.ny + f * front.ny,
                (r * rear.arm + f * front.arm) / inertia};
    }

    Velocity impact(Velocity v) const {
        const double none = std::numeric_limits<double>::infinity();
        const auto impulse = reaction(rear.seated() ? rear.normal(v) : none,
                                      front.seated() ? front.normal(v) : none);
        return {v.x + impulse.x, v.y + impulse.y, v.rate + impulse.rate};
    }

    double pitch(double angle) const {
        return std::atan2(front.height - rear.height, 2 * axle * std::abs(std::cos(angle)));
    }
};

Tires tires(Pose p) {
    const double dx = axle * std::cos(p.angle), dy = axle * std::sin(p.angle);
    const auto wheel = [&](double x, double y) {
        const auto surface = Bmx::wheelGround(p.x + x);
        const double ny = 1 / std::hypot(1., surface.slope), nx = -surface.slope * ny;
        return Contact{(p.y + y - surface.y) * ny, nx, ny, x * ny - y * nx, surface.y};
    };
    return {wheel(-dx, -dy), wheel(dx, dy)};
}

Tires project(Pose &p, Tires wheels, double from) {
    const auto correction = wheels.reaction(wheels.rear.gap, wheels.front.gap);
    p.x = std::max(from, p.x + correction.x);
    p.y += correction.y;
    p.angle += correction.rate;
    if (correction.x || correction.rate)
        wheels = tires(p);
    else {
        wheels.rear.gap += correction.y * wheels.rear.ny;
        wheels.front.gap += correction.y * wheels.front.ny;
    }
    const double seat = std::max({0., -wheels.rear.gap / wheels.rear.ny,
                                 -wheels.front.gap / wheels.front.ny});
    p.y += seat;
    wheels.rear.gap += seat * wheels.rear.ny;
    wheels.front.gap += seat * wheels.front.ny;
    return wheels;
}

double helmetGap(Pose p, double weight, bool trick) {
    const double headX = (trick ? -.02 : .24) + Bmx::leanReach * weight;
    const double headY = (trick ? 1.08 : .98) - Bmx::leanDrop * std::max(0., weight);
    const double sin = std::sin(p.angle), cos = std::cos(p.angle);
    return p.y + headY * cos + headX * sin - .16 -
           Bmx::ground(p.x - headY * sin + headX * cos).y;
}

double crossing(double before, double after) {
    return after > 0 ? 2 : before <= 0 ? 0 : before / (before - after);
}

float approach(float value, float target, float change) {
    return value + std::clamp(target - value, -change, change);
}

std::optional<float> landingSpot(const BmxScene &s) {
    const float target = tau * std::round(s.angle / tau);
    if (target * s.angularVelocity <= 0)
        return std::nullopt;
    const float error = std::abs(s.angle) - std::abs(target);
    const float stopping = s.angularVelocity * s.angularVelocity / (2 * brakeTorque);
    if (error < -stopping || error > .7f)
        return std::nullopt;
    return target;
}
} // namespace

Bmx::Surface Bmx::interpolate(const Knot &a, const Knot &b, double x) {
    const double length = b.x - a.x, t = (x - a.x) / length;
    const double rise = (b.y - a.y) / length;
    const double p = 3 * rise - 2 * a.slope - b.slope;
    const double q = a.slope + b.slope - 2 * rise;
    return {a.y + length * t * (a.slope + t * (p + t * q)),
            a.slope + t * (2 * p + 3 * t * q), (2 * p + 6 * t * q) / length};
}

Bmx::Surface Bmx::surface(double x) {
    struct Course {
        std::array<Knot, 104> knots{};
        unsigned size = 0;
    };
    static constexpr auto course = [] {
        Course c;
        const auto put = [&](double x, double y = 0, double slope = 0) {
            c.knots[c.size++] = {x, y, slope};
        };
        const auto roller = [&](double start, double crest, double end, double rise) {
            put(start);
            put(crest, rise);
            put(end);
        };
        const auto bowl = [&](double start, double end, double down, double bottom, double depth) {
            const double turn = down * .24, up = end - start - down - bottom;
            put(start);
            put(start + down - turn, -.76 * depth, -2 * depth / down);
            put(start + down, -depth);
            put(start + down + bottom, -depth);
            put(start + down + bottom + .24 * up, -.76 * depth, 2 * depth / up);
            put(end);
        };
        const auto jump = [&](double start, double end, double grade, double approach, double lip,
                              double round, double deck = 0.) {
            const double curved = approach - lip;
            const double rise = (.5 * curved + lip) * grade;
            const double crown = start + approach + round;
            put(start);
            put(start + .5 * curved, curved * grade / 12, .5 * grade);
            put(start + curved, .5 * curved * grade, grade);
            put(start + approach, rise, grade);
            if (deck) {
                const double height = rise + .5 * round * grade;
                const double tail = end - crown - deck, ease = .17 * tail;
                const double catchGrade = -2 * height / tail;
                put(crown, height);
                put(crown + deck, height);
                put(crown + deck + ease, height + .5 * ease * catchGrade, catchGrade);
            } else {
                const double catchGrade = -(2 * rise + round * grade) / (end - start - approach);
                put(crown, -.5 * (end - crown) * catchGrade, catchGrade);
            }
            put(end);
        };
        put(6.5);
        put(10.8, .5 * 4.3 * .62, .62);
        put(11.94, .62 * 3.29, .62);
        put(12.06, 3.35 * .62 * (1 - .06 / 16) * (1 - .06 / 16),
            -6.7 * .62 * (1 - .06 / 16) / 16);
        put(28);
        bowl(39.5, 68., 12., 3., 2.45);
        jump(70., 98., .88, 4.9, 1.35, .22);
        jump(104., 130., .90, 5.1, 1.44, .26, 5.3);
        roller(133., 137., 141., .48);
        roller(142., 146.6, 151., .64);
        roller(152., 155.2, 159., .43);
        jump(162., 190., .90, 4.76, 1.48, .24);
        bowl(194., 222., 12.6, 3.8, 2.83);
        jump(225., 254., .94, 5.2, 1.46, .24);
        jump(263., 291., .88, 4.72, 1.40, .26, 6.3);
        jump(304., 332., .93, 5.04, 1.47, .24);
        bowl(335., 368., 14.6, 3.6, 3.16);
        jump(371., 400., .96, 5.3, 1.65, .34);
        jump(408., 441., .98, 5.48, 1.60, .24, 5.6);
        roller(444., 448.5, 452.5, .47);
        roller(454., 460., 465., .65);
        jump(468., 497., .96, 5.36, 1.61, .22);
        return c;
    }();
    const auto begin = course.knots.begin(), end = begin + course.size;
    const auto next = std::upper_bound(begin, end, x,
                                      [](double x, const Knot &knot) { return x < knot.x; });
    return next != begin && next != end ? interpolate(next[-1], *next, x) : Surface{};
}

BmxGround Bmx::ground(double x) {
    const auto s = surface(x);
    return {s.y, s.slope};
}

BmxGround Bmx::wheelGround(double x) {
    double patch = x, low = x - wheel, high = x + wheel;
    auto s = surface(patch);
    for (int i = 0; i < 16; ++i) {
        const double norm = std::hypot(1., s.slope);
        const double error = patch - x - wheel * s.slope / norm;
        if (std::abs(error) < 1e-8)
            return {s.y + wheel / norm, s.slope};
        if (error < 0)
            low = patch;
        else
            high = patch;
        const double next = patch - error / (1 - wheel * s.bend / (norm * norm * norm));
        patch = low < next && next < high ? next : (low + high) / 2;
        s = surface(patch);
    }
    return {s.y + wheel / std::hypot(1., s.slope), s.slope};
}

Bmx::Bmx() { reset(); }

void Bmx::reset() {
    const auto best = state_.best;
    state_ = {};
    state_.best = best;
    state_.y = wheel;
    accumulator_ = manualTime_ = wheelSpeed_ = 0;
    clearInput();
}

bool Bmx::held(Control control) const { return held_[static_cast<unsigned>(control)]; }

void Bmx::clearInput() {
    held_.fill(false);
    spot_.reset();
}

void Bmx::set(Control control, bool down) {
    auto &key = held_[static_cast<unsigned>(control)];
    if (key == down)
        return;
    key = down;
    auto &s = state_;
    if (control == Control::Left || control == Control::Right) {
        if (down)
            spot_.reset();
        else if (!held(Control::Left) && !held(Control::Right) && s.releaseWindow)
            spot_ = landingSpot(s);
    }
}

void Bmx::place() {
    auto &s = state_;
    s.angle = float(std::atan(ground(s.x).slope));
    for (int i = 0; i < 4; ++i) {
        const double dx = axle * std::cos(s.angle);
        s.angle = float(std::atan2(wheelGround(s.x + dx).y - wheelGround(s.x - dx).y, 2 * dx));
    }
    const auto wheels = tires({s.x, 0, s.angle});
    s.y = std::max(-wheels.rear.gap / wheels.rear.ny, -wheels.front.gap / wheels.front.ny);
    s.rearContact = s.phase != Phase::Bail && wheels.rear.gap + s.y * wheels.rear.ny <= contactSlop;
    s.frontContact = s.phase != Phase::Bail && wheels.front.gap + s.y * wheels.front.ny <= contactSlop;
    s.height = 0;
}

void Bmx::ride() {
    auto &s = state_;
    const double support = s.rearContact && s.frontContact ? s.angle :
        std::atan(wheelGround(s.x + (s.frontContact ? axle : -axle) * std::cos(s.angle)).slope);
    const double tx = std::cos(support), ty = std::sin(support);
    const bool braking = held(Control::Brake);
    s.pedaling = !braking && held(Control::Pedal);

    const int lean = held(Control::Left) - held(Control::Right);
    const double traction = s.rearContact && lean > 0 ? .4 * std::max(0.f, -s.weight) : 0.;
    const double drive = s.pedaling ? std::clamp((15. - s.speed) * 1.4, 0., 8. + traction) : 0.;
    const double force = (braking ? -brake : drive) - .16 - .016 * s.speed * s.speed;
    if (s.rearContact && s.frontContact &&
        ((!s.pedaling && !s.speed) || s.speed + (force - groundGravity * ty) * step <= 0)) {
        s.speed = s.vx = s.vy = s.angularVelocity = wheelSpeed_ = 0;
        return;
    }
    const double vx = std::max(0., s.vx + tx * force * step);
    const double vy = s.vy + (ty * force - groundGravity) * step;
    double rate = s.angularVelocity;
    if (s.weight && !braking && s.speed > 0) {
        const double effort = std::min(1., s.speed / 3.) * std::min(1., 4. * std::abs(s.weight));
        double torque = -16 * rate;
        if (lean > 0 && s.weight < 0) {
            const double cadence = s.speed / 6;
            const double gearing = cadence * cadence * cadence;
            const double load = s.rearContact ? drive / (1 + gearing * gearing) : 0.;
            torque -= (55 + 24 * load) * s.weight + load * rate;
        } else if (lean < 0 && s.weight > 0)
            torque += 108 * (support - .2 * s.weight - s.angle);
        torque *= effort;
        if (s.rearContact != s.frontContact) {
            const double side = s.frontContact ? 1 : -1;
            const double pitch = s.angle - support;
            const double arm = axle * std::cos(pitch);
            const double load = groundGravity * tx + side * axle * std::sin(pitch) * rate * rate;
            if (arm > 0)
                torque = side * std::min(side * torque, .8 * std::max(0., load) / arm);
        }
        rate += torque * step;
    }

    Pose predicted{s.x + vx * step, s.y + vy * step, s.angle + rate * step};
    const auto wheels = tires(predicted);
    if (wheels.rear.gap > separationSlop && wheels.front.gap > separationSlop) {
        s.phase = Phase::Air;
        s.x = predicted.x;
        s.y = predicted.y;
        s.vx = vx;
        s.vy = vy;
        s.angle = predicted.angle;
        s.angularVelocity = rate;
        s.speed = std::hypot(s.vx, s.vy);
        s.airTime = step;
        s.trickTime = 0;
        s.flips = s.frontFlips = 0;
        rearCleared_ = !s.rearContact || wheels.rear.gap > contactSlop + contactTravel;
        s.rearContact = s.frontContact = s.wheelie = false;
        spinning_ = false;
        manualTime_ = 0;
        return;
    }

    const auto supported = project(predicted, wheels, s.x);
    const bool rear = supported.rear.seated(), front = supported.front.seated();
    Velocity motion{(predicted.x - s.x) / step, (predicted.y - s.y) / step,
                    (predicted.angle - s.angle) / step};
    if ((rear && !s.rearContact) || (front && !s.frontContact)) {
        motion = supported.impact(motion);
        if (motion.x < 0)
            motion = {};
    }
    s.vx = motion.x;
    s.vy = motion.y;
    s.angularVelocity = motion.rate;
    s.x = predicted.x;
    s.y = predicted.y;
    s.angle = predicted.angle;
    s.rearContact = rear;
    s.frontContact = front;
    s.speed = std::max(0., s.vx * tx + s.vy * ty);
    wheelSpeed_ = float(s.speed / wheel);
    s.wheelie = s.rearContact && !s.frontContact && s.angle > support + .08;
    if (rear && !front && ((supported.rear.arm >= 0 && s.angularVelocity >= 0) ||
                          helmetGap(predicted, s.weight, false) <= 0)) {
        bail(supported.rear.slope());
        return;
    }
    if (s.wheelie && s.weight < 0 && s.angle > support + .3)
        manualTime_ += step;
    if (s.frontContact && manualTime_ > 0) {
        if (manualTime_ >= .28f) {
            const auto bonus = unsigned(manualTime_ * 50);
            s.wheeliePoints += bonus;
            s.score += bonus;
            s.best = std::max(s.best, s.score);
        }
        manualTime_ = 0;
    }
}

void Bmx::fly() {
    constexpr double dt = step;
    auto &s = state_;
    const Pose from{s.x, s.y, s.angle};
    s.airTime += dt;
    const float vx = s.vx, airDriveSpeed = 10;
    const bool braking = held(Control::Brake);
    s.pedaling = !braking && held(Control::Pedal);
    if (braking)
        s.vx = std::max(0.f, vx - float(brake * dt));
    else if (s.pedaling && vx < airDriveSpeed)
        s.vx = std::min(airDriveSpeed, vx + float(airDrive * dt));
    s.x += .5 * (vx + s.vx) * dt;
    s.y += (s.vy - .5 * airGravity * dt) * dt;
    s.vy -= airGravity * dt;
    s.speed = std::hypot(s.vx, s.vy);
    s.trick = held(Control::Trick);
    if (s.trick)
        s.trickTime += dt;
    s.height = std::max(0., s.y - ground(s.x).y - wheel);
    const int lean = held(Control::Left) - held(Control::Right);
    spinning_ |= lean != 0;
    const float previous = s.angularVelocity;
    if (spot_ && std::abs(s.angle) >= std::abs(*spot_))
        s.angularVelocity = approach(previous, std::clamp(12 * (*spot_ - s.angle), -8.5f, 8.5f),
                                     float(dt * spotTorque));
    else if (spinning_)
        s.angularVelocity = approach(previous, lean * 8.5f,
                                     float(dt * (lean ? 36 : brakeTorque)));
    s.angle += .5f * (previous + s.angularVelocity) * dt;
    const float rate = std::abs(s.angularVelocity);
    s.releaseWindow = lean * s.angularVelocity > 0 && landingSpot(s).has_value();
    const int rotations = int(s.angle / tau);
    if (rotations > 0)
        s.flips = std::max(s.flips, unsigned(rotations));
    else if (rotations < 0)
        s.frontFlips = std::max(s.frontFlips, unsigned(-rotations));
    const auto value = 40 + 450 * s.flips + 550 * s.frontFlips +
                       (!s.trick && s.trickTime >= .2f ? 180 : 0);
    s.pending = value * (4 + std::min(s.combo, 8u)) / 4;
    Pose pose{s.x, s.y, s.angle};
    const auto wheels = tires(pose);
    rearCleared_ |= wheels.rear.gap > contactSlop + contactTravel;
    const double error = std::abs(std::remainder(s.angle - wheels.pitch(s.angle), tau));
    s.landingReady = error <= .64 && rate <= 4.5f && !s.trick;
    const double head = helmetGap(pose, s.weight, s.trick);
    const bool hitRear = wheels.rear.gap <= 0, hitFront = wheels.front.gap <= 0;
    if (head > 0 && !hitRear && !hitFront)
        return;

    if (head <= 0) {
        const auto before = tires(from);
        const double helmet = crossing(helmetGap(from, s.weight, s.trick), head);
        const double tire = std::min(crossing(before.rear.gap, wheels.rear.gap),
                                     crossing(before.front.gap, wheels.front.gap));
        if (helmet <= tire) {
            bail(ground(s.x).slope);
            return;
        }
    }

    pose.angle = std::remainder(pose.angle, tau);
    const auto support = project(pose, wheels, from.x);
    const Velocity incoming{s.vx, s.vy, s.angularVelocity};
    const auto v = support.impact(incoming);
    const bool rear = support.rear.seated() &&
                      (!support.front.seated() || wheels.rear.gap <= wheels.front.gap);
    const auto &primary = rear ? support.rear : support.front;
    const auto &other = rear ? support.front : support.rear;
    const bool bilateral = (hitRear && hitFront) || other.seated() ||
                           other.gap <= std::min(.02, -other.normal(v) * step);
    const double sign = rear ? 1 : -1;
    const double cosine = std::cos(pose.angle), sine = std::sin(pose.angle);
    const double pitch = pose.angle - std::atan(primary.slope());
    const double reach = axle * cosine + sign * wheel * primary.nx;
    const double rise = sign * axle * sine + wheel * primary.ny;
    const double away = sign * v.rate;
    const double tip = groundGravity * (std::hypot(reach, rise) - rise);
    const double closing = -primary.normal(incoming);
    const bool recoverable = reach > 0 && closing <= 10.5 &&
                             (std::abs(pitch) <= .68 || (rear && pitch > 0)) &&
                             (away <= 0 || .5 * (inertia + primary.arm * primary.arm) * away * away < tip);
    const bool rearRecontact = rear && !rearCleared_ && primary.arm < 0 && closing <= 2 * airGravity * step;
    if (helmetGap(pose, s.weight, s.trick) <= 0 ||
        (!rearRecontact && (cosine <= 0 || (!bilateral && !recoverable)))) {
        bail(primary.slope());
        return;
    }

    const bool clean = error <= .28 && rate < 2.3f && !s.trick;
    double retain = rearRecontact ? 1. : clean ? .98 : .72;
    if (v.x < 0)
        retain = 0;
    else if (braking && v.x * retain > s.vx)
        retain = s.vx / v.x;
    s.x = pose.x;
    s.y = pose.y;
    s.angle = pose.angle;
    s.vx = v.x * retain;
    s.vy = v.y * retain;
    s.angularVelocity = v.rate * retain;
    s.rearContact = support.rear.seated();
    s.frontContact = support.front.seated();
    const double tangent = std::atan(primary.slope());
    s.speed = std::max(0., s.vx * std::cos(tangent) + s.vy * std::sin(tangent));
    s.wheelie = s.rearContact && !s.frontContact && pitch > .08;
    s.height = 0;
    if (s.trick)
        s.trickTime = 0;
    if (rearRecontact) {
        s.phase = Phase::Ride;
        s.trick = s.releaseWindow = s.landingReady = false;
        s.pending = 0;
    } else
        settle(clean ? Landing::Clean : Landing::Sketchy);
}

void Bmx::settle(Landing landing) {
    auto &s = state_;
    s.landing = landing;
    s.resultTime = 1.2f;
    if (landing == Landing::Bail) {
        s.phase = Phase::Bail;
        s.lastAward = s.combo = s.flow = 0;
    } else {
        const bool clean = landing == Landing::Clean;
        s.phase = Phase::Ride;
        s.lastAward = clean ? s.pending : s.pending / 2;
        s.score += s.lastAward;
        s.best = std::max(s.best, s.score);
        s.combo = clean ? s.combo + 1 : 0;
        const bool linked = clean && (s.flips || s.frontFlips || s.trickTime >= .2f);
        s.flow = linked ? std::min(maxFlow, s.flow + 1) : 0;
    }
    manualTime_ = 0;
    spot_.reset();
    s.trick = s.releaseWindow = s.landingReady = false;
    s.pending = 0;
}

void Bmx::bail(double slope) {
    auto &s = state_;
    const double tangent = std::atan(slope);
    s.speed = float(.22 * std::max(0., s.vx * std::cos(tangent) + s.vy * std::sin(tangent)));
    if (held(Control::Brake))
        s.speed = std::min(s.speed, s.vx);
    s.vx = s.speed * std::cos(tangent);
    s.vy = s.speed * std::sin(tangent);
    s.angularVelocity = 0;
    s.pedaling = s.wheelie = false;
    settle(Landing::Bail);
    place();
}

bool Bmx::advance(double seconds) {
    if (state_.phase == Phase::Finished)
        return false;
    accumulator_ += std::clamp(seconds, 0., .25);
    bool moved = false;
    while (accumulator_ >= step) {
        accumulator_ -= step;
        moved = true;
        auto &s = state_;
        const double before = s.x;
        s.elapsed += step;
        s.resultTime = std::max(0.f, s.resultTime - float(step));
        const int lean = s.phase == Phase::Bail ? 0 : held(Control::Right) - held(Control::Left);
        s.weight = approach(s.weight, float(lean), float(step / .15));
        if (s.phase == Phase::Ride)
            ride();
        else if (s.phase == Phase::Air)
            fly();
        else {
            s.speed = std::max(0.f, s.speed - float(9 * step));
            wheelSpeed_ = float(s.speed / wheel);
            s.vx = s.speed * std::cos(s.angle);
            s.vy = s.speed * std::sin(s.angle);
            s.x += s.vx * step;
            if (s.resultTime <= .42f)
                s.phase = Phase::Ride;
            place();
        }
        s.wheelAngle = std::fmod(s.wheelAngle + wheelSpeed_ * float(step), tau);
        if (s.x >= finishX) {
            s.elapsed -= float(step * (s.x - finishX) / (s.x - before));
            s.x = finishX;
            s.phase = Phase::Finished;
            s.pending = 0;
            s.pedaling = s.trick = s.wheelie = s.releaseWindow = s.landingReady = false;
            s.vx = s.vy = s.speed = s.angularVelocity = 0;
            accumulator_ = 0;
            clearInput();
            break;
        }
    }
    return moved;
}

} // namespace blast::games
