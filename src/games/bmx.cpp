#include "bmx.hpp"
#include <algorithm>
#include <array>
#include <cmath>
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
constexpr double inertia = .61;

struct Contact {
    double gap, nx, ny, arm;

    double response(const Contact &other) const {
        return nx * other.nx + ny * other.ny + arm * other.arm / inertia;
    }
};

Contact contact(double x, double y, double dx, double dy) {
    const auto surface = Bmx::wheelGround(x + dx);
    const double ny = 1 / std::hypot(1., surface.slope), nx = -surface.slope * ny;
    return {(y + dy - surface.y) * ny, nx, ny, dx * ny - dy * nx};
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
    if (s.phase == Phase::Bail) {
        s.angle = float(std::atan(ground(s.x).slope));
        for (int i = 0; i < 4; ++i) {
            const double dx = axle * std::cos(s.angle);
            s.angle = float(std::atan2(wheelGround(s.x + dx).y - wheelGround(s.x - dx).y, 2 * dx));
        }
    }
    const double dx = axle * std::cos(s.angle), dy = axle * std::sin(s.angle);
    const double rear = wheelGround(s.x - dx).y + dy, front = wheelGround(s.x + dx).y - dy;
    s.y = std::max(rear, front);
    s.rearContact = rear >= front - 1e-5;
    s.frontContact = front >= rear - 1e-5;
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

    const double x = s.x + vx * step, y = s.y + vy * step;
    const double angle = s.angle + rate * step;
    const double dx = axle * std::cos(angle), dy = axle * std::sin(angle);
    const auto rear = contact(x, y, -dx, -dy);
    const auto front = contact(x, y, dx, dy);
    if (rear.gap > 0 && front.gap > 0) {
        s.phase = Phase::Air;
        s.x = x;
        s.y = y;
        s.vx = vx;
        s.vy = vy;
        s.angle = angle;
        s.angularVelocity = rate;
        s.speed = std::hypot(s.vx, s.vy);
        s.airTime = step;
        s.trickTime = 0;
        s.flips = s.frontFlips = 0;
        s.rearContact = s.frontContact = s.wheelie = false;
        spinning_ = false;
        manualTime_ = 0;
        return;
    }

    const double a = rear.response(rear), b = rear.response(front), c = front.response(front);
    double back = std::max(0., -rear.gap / a), ahead = std::max(0., -front.gap / c);
    if (front.gap + b * back >= 0)
        ahead = 0;
    else if (rear.gap + b * ahead >= 0)
        back = 0;
    else {
        const double det = a * c - b * b;
        back = (b * front.gap - c * rear.gap) / det;
        ahead = (b * rear.gap - a * front.gap) / det;
    }
    const double oldX = s.x, oldY = s.y;
    s.x = std::max(oldX, x + back * rear.nx + ahead * front.nx);
    s.angularVelocity = rate + (back * rear.arm + ahead * front.arm) / (inertia * step);
    s.angle += s.angularVelocity * step;
    s.y = y + back * rear.ny + ahead * front.ny;
    s.rearContact = back > 0;
    s.frontContact = ahead > 0;
    s.vx = (s.x - oldX) / step;
    s.vy = (s.y - oldY) / step;
    s.speed = std::max(0., s.vx * tx + s.vy * ty);
    wheelSpeed_ = float(s.speed / wheel);
    s.wheelie = s.rearContact && !s.frontContact && s.angle > support + .08;
    if (s.rearContact && !s.frontContact && axle * std::cos(s.angle) + wheel * rear.nx <= 0) {
        settle(true, -rear.nx / rear.ny);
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
    const auto surface = ground(s.x);
    s.height = std::max(0., s.y - surface.y - wheel);
    const float targetAngle = float(std::atan(surface.slope));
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
    const float angle = s.angle - targetAngle;
    const float alignment = std::abs(std::remainder(angle, tau));
    s.releaseWindow = lean * s.angularVelocity > 0 && landingSpot(s).has_value();
    const int rotations = int(s.angle / tau);
    if (rotations > 0)
        s.flips = std::max(s.flips, unsigned(rotations));
    else if (rotations < 0)
        s.frontFlips = std::max(s.frontFlips, unsigned(-rotations));
    const auto value = 40 + 450 * s.flips + 550 * s.frontFlips + (s.trickTime >= .2f ? 180 : 0);
    s.pending = value * (4 + std::min(s.combo, 8u)) / 4;
    const double sin = std::sin(s.angle), cos = std::cos(s.angle);
    const auto frontGround = wheelGround(s.x + axle * cos);
    const auto rearGround = wheelGround(s.x - axle * cos);
    const double front = s.y + axle * sin - frontGround.y;
    const double rear = s.y - axle * sin - rearGround.y;
    const double slope = (front < rear ? frontGround : rearGround).slope;
    const double pitch = std::remainder(s.angle - std::atan(slope), tau);
    s.landingReady = rate <= 4.5f && !s.trick;
    double rearRate = 0;
    if (rear < front && front > 0 && pitch > .28) {
        const double ny = 1 / std::hypot(1., slope), nx = -slope * ny;
        const double arm = -axle * std::cos(pitch);
        const double closing = -(s.vx * nx + s.vy * ny + arm * s.angularVelocity);
        const double base = axle * cos + wheel * nx, rise = axle * sin + wheel * ny;
        rearRate = s.angularVelocity + closing * arm / (inertia + arm * arm);
        const double tip = groundGravity * (std::hypot(base, rise) - rise);
        s.landingReady = s.landingReady && base > 0 && arm < 0 && closing > 0 && closing <= 10.5 &&
                         (rearRate <= 0 || .5 * (inertia + arm * arm) * rearRate * rearRate < tip);
    } else {
        s.landingReady = s.landingReady && alignment <= .64f && std::abs(pitch) <= .68;
    }
    const double headX = (s.trick ? -.02 : .24) + leanReach * s.weight;
    const double headY = (s.trick ? 1.08 : .98) - leanDrop * std::max(0.f, s.weight);
    const double helmet = s.y + headY * cos + headX * sin - .16 -
                          ground(s.x - headY * sin + headX * cos).y;
    if (helmet <= 0 || std::min(front, rear) <= 0)
        settle(helmet <= 0 || !s.landingReady, slope, rearRate);
}

void Bmx::settle(bool crash, double slope, double rearRate) {
    auto &s = state_;
    const double tangent = std::atan(slope);
    const auto error = std::abs(std::remainder(s.angle - float(tangent), tau));
    const bool clean = error <= .28f && std::abs(s.angularVelocity) < 2.3f;
    const double retain = clean ? .98 : .72;
    const double along = std::max(0., s.vx * std::cos(tangent) + s.vy * std::sin(tangent));
    s.resultTime = 1.2f;
    if (crash) {
        s.phase = Phase::Bail;
        s.pedaling = false;
        s.landing = Landing::Bail;
        s.lastAward = s.combo = s.flow = 0;
        s.speed = float(along * .22);
    } else {
        s.phase = Phase::Ride;
        s.landing = clean ? Landing::Clean : Landing::Sketchy;
        s.lastAward = clean ? s.pending : s.pending / 2;
        s.score += s.lastAward;
        s.best = std::max(s.best, s.score);
        s.combo = clean ? s.combo + 1 : 0;
        const bool linked = clean && (s.flips || s.frontFlips || s.trickTime >= .2f);
        s.flow = linked ? std::min(maxFlow, s.flow + 1) : 0;
        s.speed = float(along * retain);
    }
    if (held(Control::Brake))
        s.speed = std::min(s.speed, s.vx);
    s.angle = std::remainder(s.angle, tau);
    s.angularVelocity = crash ? 0 : rearRate * retain;
    const double normal = axle * std::cos(s.angle - tangent) * s.angularVelocity;
    const double vx = s.speed * std::cos(tangent) - normal * std::sin(tangent);
    s.vx = std::max(0., held(Control::Brake) ? std::min(vx, double(s.vx)) : vx);
    s.vy = s.speed * std::sin(tangent) + normal * std::cos(tangent) + (s.vx - vx) * slope;
    manualTime_ = 0;
    spot_.reset();
    s.trick = s.releaseWindow = s.landingReady = false;
    s.pending = 0;
    place();
    s.wheelie = !crash && s.rearContact && !s.frontContact && s.angle > tangent + .08;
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
            place();
            if (s.resultTime <= .42f)
                s.phase = Phase::Ride;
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
