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
constexpr float brakeTorque = 42, spotTorque = 145, airDrive = 5, brake = 14;
constexpr double inertia = .61;

struct Ramp {
    double lip, grade, runout;
};

Ramp ramp(double x) {
    constexpr std::array shapes{Ramp{12, .62, 16}, Ramp{10, .72, 17}, Ramp{14, .49, 13},
                                Ramp{11, .77, 18}, Ramp{13, .57, 14}, Ramp{10, .67, 13}};
    const auto section = static_cast<std::size_t>(x / Bmx::sectionLength);
    auto r = shapes[section % shapes.size()];
    r.lip += Bmx::sectionLength * section;
    return r;
}

BmxGround terrain(const Ramp &r, double x) {
    const double d = x - r.lip;
    if (d < -5.5 || d >= r.runout)
        return {0, 0};
    if (d < -1.2) {
        const double rise = d + 5.5;
        const double slope = r.grade * rise / 4.3;
        return {.5 * rise * slope, slope};
    }
    if (d <= 0)
        return {r.grade * (3.35 + d), r.grade};
    const double remaining = 1 - d / r.runout;
    return {3.35 * r.grade * remaining * remaining, -6.7 * r.grade * remaining / r.runout};
}

BmxGround hub(const Ramp &r, double x) {
    const double offset = x - r.lip;
    if (std::abs(offset) < wheel) {
        const double left = -wheel * r.grade / std::hypot(1., r.grade);
        const double fall = 6.7 * r.grade / r.runout;
        if (offset >= left && offset <= wheel * fall / std::hypot(1., fall)) {
            const double h = std::sqrt(wheel * wheel - offset * offset);
            return {3.35 * r.grade + h, -offset / h};
        }
    }
    auto contact = terrain(r, x);
    for (int i = 0; i < 3 && contact.slope; ++i)
        contact = terrain(r, x + wheel * contact.slope / std::hypot(1., contact.slope));
    return {contact.y + wheel / std::hypot(1., contact.slope), contact.slope};
}

struct Contact {
    double gap, nx, ny, arm;

    double response(const Contact &other) const {
        return nx * other.nx + ny * other.ny + arm * other.arm / inertia;
    }
};

Contact contact(const Ramp &r, double x, double y, double dx, double dy) {
    const auto surface = hub(r, x + dx);
    const double ny = 1 / std::hypot(1., surface.slope), nx = -surface.slope * ny;
    return {(y + dy - surface.y) * ny, nx, ny, dx * ny - dy * nx};
}

float approach(float value, float target, float change) {
    return value + std::clamp(target - value, -change, change);
}

std::optional<float> landingSpot(const BmxScene &s) {
    if (std::abs(s.angle) < 4)
        return std::nullopt;
    const double remaining = (s.vy + std::sqrt(s.vy * s.vy + 2 * airGravity * s.height)) / airGravity;
    const float landing = float(std::atan(Bmx::ground(s.x + remaining * s.vx).slope));
    const float target = landing + tau * std::round((s.angle - landing) / tau);
    const float error = std::copysign(1.f, s.angularVelocity) * (s.angle - target);
    if (error < -1.1f || error > .7f)
        return std::nullopt;
    return target;
}
} // namespace

BmxGround Bmx::ground(double x) { return x < 0 ? BmxGround{} : terrain(ramp(x), x); }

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
    pop_ = spinLeft_ = spinRight_ = 0;
    loading_ = false;
    spot_.reset();
}

void Bmx::set(Control control, bool down) {
    auto &key = held_[static_cast<unsigned>(control)];
    if (key == down)
        return;
    key = down;
    auto &s = state_;
    if (control == Control::Left || control == Control::Right) {
        auto &spin = control == Control::Left ? spinLeft_ : spinRight_;
        const bool releasedSpin = !down && spin > 0;
        spin = down && s.phase != Phase::Bail ? .15f : 0.f;
        if (down)
            spot_.reset();
        else if (releasedSpin && !spinLeft_ && !spinRight_ && s.releaseWindow)
            spot_ = landingSpot(s);
    } else if (control == Control::Pop) {
        const bool supported = s.phase == Phase::Ride && (s.rearContact || s.frontContact);
        if (!down && loading_ && supported && !held(Control::Brake))
            pop_ = 1.95f + 1.3f * s.charge;
        loading_ = down && supported && !held(Control::Brake);
        s.charge = 0;
    }
}

void Bmx::place() {
    auto &s = state_;
    const auto r = ramp(s.x);
    if (s.phase == Phase::Bail) {
        s.angle = float(std::atan(terrain(r, s.x).slope));
        for (int i = 0; i < 4; ++i) {
            const double dx = axle * std::cos(s.angle);
            s.angle = float(std::atan2(hub(r, s.x + dx).y - hub(r, s.x - dx).y, 2 * dx));
        }
    }
    const double dx = axle * std::cos(s.angle), dy = axle * std::sin(s.angle);
    const double rear = hub(r, s.x - dx).y + dy, front = hub(r, s.x + dx).y - dy;
    s.y = std::max(rear, front);
    s.rearContact = rear >= front - 1e-5;
    s.frontContact = front >= rear - 1e-5;
    s.height = 0;
}

void Bmx::ride() {
    auto &s = state_;
    const auto r = ramp(s.x);
    const double support = s.rearContact && s.frontContact ? s.angle :
        std::atan(hub(r, s.x + (s.frontContact ? axle : -axle) * std::cos(s.angle)).slope);
    const double tx = std::cos(support), ty = std::sin(support);
    const bool braking = held(Control::Brake);
    s.pedaling = !braking && held(Control::Pedal);
    if (braking)
        loading_ = false;
    s.charge = loading_ ? std::min(1.f, s.charge + float(step * 2.5)) : 0.f;
    spinLeft_ = std::max(0.f, spinLeft_ - float(step));
    spinRight_ = std::max(0.f, spinRight_ - float(step));

    const double drive = s.pedaling ? std::clamp((15. - s.speed) * 1.4, 0., 8.) : 0.;
    const double force = (braking ? -brake : drive) - .16 - .016 * s.speed * s.speed;
    const double pop = braking ? 0 : pop_;
    pop_ = 0;
    if (!pop && s.rearContact && s.frontContact &&
        ((!s.pedaling && !s.speed) || s.speed + (force - groundGravity * ty) * step <= 0)) {
        s.speed = s.vx = s.vy = s.angularVelocity = wheelSpeed_ = 0;
        return;
    }
    const double vx = std::max(0., s.vx + tx * force * step - ty * pop);
    const double vy = s.vy + (ty * force - groundGravity) * step + tx * pop;
    double rate = s.angularVelocity;
    if (s.weight && !braking && s.speed > 0) {
        const double tilt = -s.weight * (s.weight < 0 ? .9 : .2);
        const double effort = std::min(1., s.speed / 3.) * std::min(1., 4. * std::abs(s.weight));
        double torque = effort * (108 * (support + tilt - s.angle) - 15 * rate);
        if (s.rearContact != s.frontContact) {
            const double side = s.frontContact ? 1 : -1;
            const double unload = groundGravity * tx / Bmx::wheelBase;
            torque = side * std::min(side * torque, unload);
        }
        rate += torque * step;
    }

    const double x = s.x + vx * step, y = s.y + vy * step;
    const double angle = s.angle + rate * step;
    const double dx = axle * std::cos(angle), dy = axle * std::sin(angle);
    const auto rear = contact(r, x, y, -dx, -dy);
    const auto front = contact(r, x, y, dx, dy);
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
        s.trickTime = s.charge = 0;
        s.popped = pop > 0;
        s.flips = s.frontFlips = 0;
        s.rearContact = s.frontContact = s.wheelie = false;
        loading_ = spinning_ = false;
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
    s.tucked = held(Control::Pop);
    if (s.trick)
        s.trickTime += dt;
    const auto r = ramp(s.x);
    const auto surface = terrain(r, s.x);
    s.height = std::max(0., s.y - surface.y - wheel);
    const float targetAngle = float(std::atan(surface.slope));
    const int lean = (spinLeft_ > 0) - (spinRight_ > 0);
    spinning_ |= lean != 0;
    const float previous = s.angularVelocity;
    if (spot_)
        s.angularVelocity = approach(previous, std::clamp(12 * (*spot_ - s.angle), -8.5f, 8.5f),
                                     float(dt * spotTorque));
    else if (spinning_)
        s.angularVelocity = approach(previous, lean * (s.tucked ? 10.f : 8.5f),
                                     float(dt * (lean ? 36 : brakeTorque)));
    s.angle += .5f * (previous + s.angularVelocity) * dt;
    const float rate = std::abs(s.angularVelocity);
    const float angle = s.angle - targetAngle;
    const float alignment = std::abs(std::remainder(angle, tau));
    s.releaseWindow = lean * s.angularVelocity > 0 && landingSpot(s).has_value();
    s.landingReady = alignment <= .64f && rate <= 4.5f && !s.trick;
    const int rotations = int(std::round(angle / tau));
    s.flips = std::max(0, rotations);
    s.frontFlips = std::max(0, -rotations);
    const unsigned takeoff = s.popped ? 40 : 0;
    const auto value = 40 + takeoff + 450 * s.flips + 550 * s.frontFlips + (s.trickTime >= .2f ? 180 : 0);
    s.pending = value * (4 + std::min(s.combo, 8u)) / 4;
    const double sin = std::sin(s.angle), cos = std::cos(s.angle);
    const double front = s.y + axle * sin - hub(r, s.x + axle * cos).y;
    const double rear = s.y - axle * sin - hub(r, s.x - axle * cos).y;
    const double headX = (s.trick ? -.02 : s.tucked ? .18 : .24) + leanReach * s.weight;
    const double headY = (s.trick ? 1.08 : s.tucked ? .78 : .98) - leanDrop * std::max(0.f, s.weight);
    const double helmet = s.y + headY * cos + headX * sin - .16 -
                          terrain(r, s.x - headY * sin + headX * cos).y;
    if (helmet <= 0 || std::min(front, rear) <= 0) {
        const auto slope = hub(r, s.x + (front < rear ? axle : -axle) * cos).slope;
        settle(helmet <= 0 || !s.landingReady, slope);
    }
}

void Bmx::settle(bool crash, double slope) {
    auto &s = state_;
    const double tangent = std::atan(slope);
    const auto error = std::abs(std::remainder(s.angle - float(tangent), tau));
    const bool clean = error <= .28f && std::abs(s.angularVelocity) < 2.3f;
    const double along = std::max(0., s.vx * std::cos(tangent) + s.vy * std::sin(tangent));
    s.resultTime = 1.2f;
    if (crash || error > .68f) {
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
        const bool linked = clean && (s.popped || s.flips || s.frontFlips || s.trickTime >= .2f);
        s.flow = linked ? std::min(maxFlow, s.flow + 1) : 0;
        s.speed = float(along * (clean ? .98 : .72));
    }
    if (held(Control::Brake))
        s.speed = std::min(s.speed, s.vx);
    s.vx = s.speed * std::cos(tangent);
    s.vy = s.speed * std::sin(tangent);
    s.angle = std::remainder(s.angle, tau);
    manualTime_ = pop_ = spinLeft_ = spinRight_ = 0;
    loading_ = false;
    spot_.reset();
    s.trick = s.tucked = s.wheelie = s.releaseWindow = s.landingReady = false;
    s.angularVelocity = s.charge = 0;
    s.pending = 0;
    place();
}

bool Bmx::advance(double seconds) {
    accumulator_ += std::clamp(seconds, 0., .25);
    bool moved = false;
    while (accumulator_ >= step) {
        accumulator_ -= step;
        moved = true;
        auto &s = state_;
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
        if (s.x >= s.checkpoint + sectionLength)
            s.checkpoint += sectionLength;
        s.wheelAngle = std::fmod(s.wheelAngle + wheelSpeed_ * float(step), tau);
    }
    return moved;
}

} // namespace blast::games
