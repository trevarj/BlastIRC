#include "halfpipe.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>

namespace blast::games {
namespace {
using Control = HalfpipeControl;
using Phase = HalfpipePhase;
using Landing = HalfpipeLanding;
using Pop = HalfpipePop;
using Power = HalfpipePower;
constexpr float pi = std::numbers::pi_v<float>, dt = 1.f / 120;
constexpr float gravity = Halfpipe::earthGravity, thinGravity = 3.45f;
constexpr float lowGravitySpan = 6.f;
constexpr float flat = Halfpipe::width / 2 - Halfpipe::radius;
constexpr float curveEnd = flat + Halfpipe::radius * pi / 2;
constexpr float lip = curveEnd + Halfpipe::wallHeight - Halfpipe::radius;
constexpr float returnAcceleration = .0625f * gravity, returnDelay = .32f;
constexpr float driftAcceleration = .24f * gravity, driftSpeed = 3.f;
constexpr float guideAcceleration = 8.f, guideSpeed = 8.6f;
constexpr float turnHeight = Halfpipe::wallHeight - .16f;
constexpr float releaseStart = .75f, readyStart = 3.25f, readyEnd = Halfpipe::wallHeight - .32f;
constexpr float chargeReady = .55f;
constexpr float pressureSpan = turnHeight - readyStart;
constexpr float riderCenter = 44 * HalfpipeRider::scale / HalfpipeAtlas::pixelsPerMetre;

float smooth(float x) {
    x = std::clamp(x, 0.f, 1.f);
    return x * x * (3 - 2 * x);
}

float speedForHead(float head, float height) {
    return std::sqrt(2 * gravity * std::max(0.f, head - height));
}

float timingAt(float height) {
    return smooth((height - releaseStart) / (readyStart - releaseStart)) *
           (.8f + .2f * smooth((height - readyStart) / 1.45f)) *
           (1 - .85f * smooth((height - 5.3f) / (turnHeight - 5.3f)));
}

float surfaceAt(float x) {
    const float wall = std::max(0.f, std::abs(x) - flat);
    return Halfpipe::radius - std::sqrt(std::max(0.f, Halfpipe::radius * Halfpipe::radius - wall * wall));
}

float tangentAt(float x) {
    return std::copysign(std::asin(std::clamp((std::abs(x) - flat) / Halfpipe::radius, 0.f, 1.f)), x);
}

float gravityAt(float y) {
    const float height = y - Halfpipe::wallHeight;
    return std::lerp(gravity, thinGravity, smooth((height - Halfpipe::lowGravityHeight) / lowGravitySpan));
}

float airPotential(float height) {
    const float u = std::max(0.f, (height - Halfpipe::lowGravityHeight) / lowGravitySpan);
    const float q = std::min(u, 1.f);
    return gravity * height - (gravity - thinGravity) * lowGravitySpan *
                                  (q * q * q * (1 - .5f * q) + (u - q));
}

void verticalStep(float &y, float &vy, float seconds) {
    const float g = gravityAt(y);
    y += seconds * (vy - .5f * g * seconds);
    vy -= .5f * (g + gravityAt(y)) * seconds;
}

float airSurface(float x) {
    return std::abs(x) == Halfpipe::width / 2 ? Halfpipe::wallHeight : surfaceAt(x);
}

float incline(float distance) {
    const float span = std::abs(distance);
    const float angle = span >= curveEnd ? pi / 2 : std::max(0.f, span - flat) / Halfpipe::radius;
    return std::copysign(angle, distance);
}

float cruiseSpeed() {
    static const float speed = speedForHead(Halfpipe::wallHeight - .22f, 0);
    return speed;
}

float rotate(float &angle, float &rate, int axis, float limit, float period, bool brake, bool focus) {
    const float change = (brake ? (focus ? 145.f : 80.f) : 39.f) * dt;
    const float target = brake ? 0.f : axis * limit;
    rate += std::clamp(target - rate, -change, change);
    const float turn = rate * dt;
    angle += turn;
    if (brake) {
        const auto error = std::remainder(angle, period);
        if (std::abs(error) < (focus ? 1.45f : .76f))
            angle -= error * ((focus ? 20 : 12) * dt);
    }
    return turn;
}
} // namespace

HalfpipeProjection HalfpipeProjection::fit(float width, float dockHeight, float transcriptReach) {
    using Atlas = HalfpipeAtlas;
    const float scale = std::min(dockHeight / Atlas::panorama,
                                 width / (Halfpipe::width * Atlas::pixelsPerMetre + Atlas::cell));
    return {scale, transcriptReach + dockHeight * .5f + (Atlas::floorY - Atlas::panorama * .5f) * scale,
            transcriptReach};
}

HalfpipeRider halfpipeRider(const HalfpipeScene &s) {
    using Atlas = HalfpipeAtlas;
    constexpr float standingCenter = 44, tuckedCenter = 32;
    const bool air = s.phase == Phase::Air || s.phase == Phase::Ceiling;
    const bool turning = s.angle != s.slope || s.yaw != 0;
    const bool tucked = air && !s.extending && (s.grabbing || turning);
    float dx = 0, dy = 0;
    if (tucked || s.angle != s.slope) {
        const float center = tucked ? tuckedCenter : standingCenter;
        dx = HalfpipeRider::scale * (center * std::sin(s.angle) - standingCenter * std::sin(s.slope));
        dy = HalfpipeRider::scale * (center * std::cos(s.angle) - standingCenter * std::cos(s.slope));
    }
    const int view = int(std::round(s.yaw * Atlas::views / (2 * pi)));
    const int column = (view % Atlas::views + Atlas::views) % Atlas::views;
    const bool absorbing = s.resultTime > 1.33f &&
                           (s.landing == Landing::Clean || s.landing == Landing::Sketchy);
    const int row = s.phase == Phase::Bail ? 4
                  : tucked ? (s.grabbing ? 3 : 2)
                  : !air && (s.loading || absorbing) ? 1 : 0;
    return {row, column, dx, dy};
}

float HalfpipeRider::topReach(float angle) const {
    constexpr float top[] = {97, 79, 78, 72, 34};
    constexpr float bottom[] = {2, 3, 3, 2, 2};
    const float c = std::cos(angle);
    return scale * (57 * std::abs(std::sin(angle)) +
                    (c >= 0 ? top[row] * c : -bottom[row] * c)) - dy;
}

Halfpipe::Halfpipe() { reset(); }

void Halfpipe::reset() {
    const auto best = state_.best;
    state_ = {};
    state_.best = best;
    state_.speed = speed_ = cruiseSpeed();
    accumulator_ = distance_ = popTime_ = compression_ = 0;
    queuedPop_ = Pop::None;
    clearInput();
}

bool Halfpipe::held(Control control) const { return held_[static_cast<unsigned>(control)]; }

bool Halfpipe::ceilingShotReady() const {
    const auto &s = state_;
    return ceiling_ > wallHeight && s.y >= ceilingReleaseHeight && s.rocketTricks == rocketCost &&
           s.loaded && s.popWindow;
}

void Halfpipe::set(Control control, bool down) {
    if (state_.phase == Phase::Ceiling)
        return;
    auto &key = held_[static_cast<unsigned>(control)];
    if (key == down)
        return;
    key = down;
    auto &s = state_;
    if (control == Control::GuideLeft || control == Control::GuideRight) {
        s.steering = s.phase == Phase::Bail ? 0 : held(Control::GuideRight) - held(Control::GuideLeft);
        return;
    }
    if (control != Control::Down || s.phase != Phase::Carve)
        return;
    const bool ceilingShot = !down && ceilingShotReady();
    const bool perfect = s.sweetSpot;
    s.loading = down && queuedPop_ == Pop::None;
    s.loaded = s.sweetSpot = false;
    if (down || queuedPop_ != Pop::None) {
        s.charge = 0;
        return;
    }
    popTime_ = 1.2f;
    if (s.y < releaseStart || distance_ * speed_ <= 0 || s.speed < 1.f) {
        s.pop = Pop::Missed;
    } else {
        const bool high = s.popWindow && s.charge >= chargeReady;
        const bool rocket = high && s.rocketTricks == rocketCost;
        const float head = s.y - turnHeight + .5f * s.speed * s.speed / gravity;
        const float pressure = s.y < readyStart ? std::max(0.f, head) : compression_;
        const float transfer = pressure / (1 + .17f * pressure);
        const float stroke = .32f + s.charge * (.27f + 4.88f * s.timing);
        const float target = ceilingShot ? std::max(rocketAirHeight, ceiling_ - wallHeight + .35f)
                                         : rocketAirHeight;
        const float energy = rocket ? airPotential(target) :
                                      gravity * (transfer + stroke + turnHeight - wallHeight);
        extension_ = (energy + gravity * (wallHeight - s.y) - .5f * s.speed * s.speed) /
                     (lip - std::abs(distance_));
        s.pop = queuedPop_ = rocket ? Pop::Rocket : perfect ? Pop::Perfect : high ? Pop::High : Pop::Low;
        s.popWindow = false;
    }
    s.charge = 0;
}

void Halfpipe::clearInput() {
    held_.fill(false);
    state_.steering = 0;
    state_.charge = grabHold_ = 0;
    state_.sweetSpot = state_.loaded = false;
    if (queuedPop_ != Pop::None) {
        queuedPop_ = Pop::None;
        state_.pop = Pop::None;
        speed_ = std::copysign(std::min(std::abs(speed_), speedForHead(turnHeight, state_.y)), speed_);
        compression_ = 0;
    }
}

void Halfpipe::ride() {
    auto &s = state_;
    const float midpoint = distance_ + .5f * speed_ * dt;
    const float slope = incline(midpoint);
    const float curve = std::max(0.f, std::sin(2 * std::abs(slope)));
    const float direction = std::copysign(1.f, speed_);
    const bool outward = distance_ * speed_ > 0;
    s.loading = held(Control::Down) && queuedPop_ == Pop::None;
    float acceleration = -gravity * std::sin(slope);
    float lean = s.steering ? s.steering * driftAcceleration * std::cos(slope) : 0.f;
    if (queuedPop_ != Pop::None) {
        acceleration += direction * extension_;
    } else if (outward && s.y >= readyStart) {
        const float strain = (s.y - readyStart) / pressureSpan;
        acceleration *= 1 + 2 * strain * compression_ / pressureSpan;
        compression_ = std::max(0.f, compression_ + lean * speed_ * dt / gravity);
        lean *= 1 - strain * strain;
    } else {
        const float excess = std::max(0.f, speed_ * speed_ + 2 * gravity * (s.y - turnHeight));
        acceleration -= direction * .007f * excess;
        if (std::abs(midpoint) < flat)
            acceleration += direction * std::clamp(3.f * (cruiseSpeed() - std::abs(speed_)), 0.f, 4.f);
        if (s.loading) {
            const float pump = outward ? 3.8f + 6.f * (1 - smooth(s.y / 1.45f)) : 2.6f;
            acceleration += direction * pump * curve;
        }
        if (s.power == Power::Surge)
            acceleration += direction * 3.5f;
    }
    if (s.loading)
        s.charge = std::min(1.f, s.charge + dt * (.28f + .022f * speed_ * speed_ * curve));
    s.loaded = s.loading && s.charge >= chargeReady;
    const float previousY = s.y;
    acceleration += lean;
    distance_ += (speed_ + .5f * acceleration * dt) * dt;
    speed_ += acceleration * dt;
    if (queuedPop_ != Pop::None && distance_ * speed_ <= 0) {
        queuedPop_ = Pop::None;
        s.pop = Pop::Missed;
        popTime_ = 1.2f;
    }
    const float span = std::abs(distance_);
    s.slope = s.angle = incline(distance_);
    s.x = std::copysign(std::min(flat, span), distance_) + radius * std::sin(s.slope);
    s.y = radius * (1 - std::cos(s.slope)) + std::max(0.f, span - curveEnd);
    if (outward && previousY < readyStart && s.y >= readyStart)
        compression_ = std::max(0.f, s.y - turnHeight + .5f * speed_ * speed_ / gravity);
    if (outward && distance_ * speed_ <= 0 && s.power == Power::Surge)
        s.power = Power::None;
    s.direction = speed_ < 0 ? -1 : 1;
    s.speed = std::abs(speed_);
    s.popWindow = queuedPop_ == Pop::None && s.y >= readyStart && s.y <= readyEnd &&
                  distance_ * speed_ > 0 && s.speed >= 2.f;
    s.timing = distance_ * speed_ > 0 && queuedPop_ == Pop::None ? timingAt(s.y) : 0;
    s.sweetSpot = s.popWindow && s.charge >= .85f && s.timing >= .97f;
    if (queuedPop_ == Pop::None || span < lip)
        return;
    s.rocketFlight = queuedPop_ == Pop::Rocket;
    if (s.rocketFlight)
        s.rocketTricks = 0;
    queuedPop_ = Pop::None;
    s.phase = Phase::Air;
    s.power = Power::None;
    s.speed = std::sqrt(std::max(0.f, speed_ * speed_ - 2 * direction * acceleration * (span - lip)));
    s.x = s.direction * width / 2;
    s.y = wallHeight;
    s.slope = s.angle = s.direction * (pi / 2);
    s.loading = s.loaded = s.popWindow = false;
    s.landingReady = true;
    s.flips = s.spins = 0;
    s.airTime = s.grabTime = s.yaw = 0;
    flip_ = flipRate_ = spinRate_ = grabHold_ = 0;
    bank_ = bankRate_ = 0;
    s.lowGravity = s.guiding = s.crossed = steered_ = false;
    flight_ = {0, s.x, s.y, 0, s.speed};
    float y = s.y, vy = s.speed, time = 0;
    while (vy > 0) {
        const float before = vy;
        verticalStep(y, vy, dt);
        time += dt;
        if (vy <= 0)
            returnTime_ = time - dt * (-vy / (before - vy)) + returnDelay;
    }
    constexpr float lowFloor = wallHeight + lowGravityHeight;
    while (y > lowFloor) {
        const float before = y;
        verticalStep(y, vy, dt);
        time += dt;
        if (y <= lowFloor)
            returnTime_ = std::max(returnTime_, time - dt * (lowFloor - y) / (before - y));
    }
    predictContact();
}

Halfpipe::Flight Halfpipe::flightStep(Flight point, float seconds, int steer) const {
    point.time += seconds;
    verticalStep(point.y, point.vy, seconds);
    if (steered_) {
        const float previousVx = point.vx;
        if (steer) {
            const float zone = smooth((point.y - wallHeight - lowGravityHeight) / .25f);
            const float response = state_.power == Power::Focus ? 1.85f : 1.f;
            const float acceleration = response * std::lerp(driftAcceleration, guideAcceleration, zone);
            const float limit = std::lerp(driftSpeed, guideSpeed, zone);
            const float room = std::max(0.f, limit - steer * previousVx);
            point.vx += steer * std::min(room, acceleration * seconds);
        }
        point.x = std::clamp(point.x + .5f * (previousVx + point.vx) * seconds, -width / 2, width / 2);
        if (point.y > wallHeight && std::abs(point.x) == width / 2 && point.x * point.vx > 0)
            point.vx = 0;
    } else {
        const float time = std::max(0.f, point.time - returnTime_);
        point.x = state_.direction * (width / 2 - .5f * returnAcceleration * time * time);
        point.vx = -state_.direction * returnAcceleration * time;
    }
    return point;
}

bool Halfpipe::hitsSnow(const Flight &point) {
    return point.vy < 0 && point.y <= wallHeight && point.y <= airSurface(point.x);
}

Halfpipe::Flight Halfpipe::findContact(Flight from, int steer) const {
    float low = 0, high = dt;
    for (int i = 0; i < 14; ++i) {
        const float mid = (low + high) * .5f;
        if (hitsSnow(flightStep(from, mid, steer)))
            high = mid;
        else
            low = mid;
    }
    auto point = flightStep(from, high, steer);
    if (std::abs(point.x) == width / 2)
        point.y = from.x == point.x ? wallHeight : std::clamp(point.y, radius, wallHeight);
    else
        point.y = surfaceAt(point.x);
    return point;
}

void Halfpipe::markContact(const Flight &point) {
    auto &s = state_;
    s.landingX = point.x;
    s.landingY = point.y;
    s.landingAngle = tangentAt(point.x);
    landingImpact_ = std::abs(point.vy * std::cos(s.landingAngle) -
                              point.vx * std::sin(s.landingAngle));
}

void Halfpipe::predictContact() {
    auto point = flight_;
    for (auto next = flightStep(point, dt, 0); !hitsSnow(next); next = flightStep(point, dt, 0))
        point = next;
    markContact(findContact(point, 0));
}

void Halfpipe::collect(float previousX, float previousY) {
    auto &s = state_;
    const float dx = s.x - riderCenter * std::sin(s.slope) - previousX;
    const float dy = s.y + riderCenter * std::cos(s.slope) - previousY;
    const float length2 = dx * dx + dy * dy;
    for (auto &pickup : s.pickups) {
        if (!pickup.available || !pickupFits(pickup))
            continue;
        const float x = pickup.x - previousX, y = pickup.y - previousY;
        const float t = length2 > 0 ? std::clamp((x * dx + y * dy) / length2, 0.f, 1.f) : 0.f;
        const float reach = pickup.radius + .21f;
        if ((x - dx * t) * (x - dx * t) + (y - dy * t) * (y - dy * t) > reach * reach)
            continue;
        pickup.available = false;
        s.power = pickup.kind;
        s.powerTime = 0;
        if (s.power == Power::Lift) {
            flight_.vy = std::hypot(std::max(0.f, flight_.vy), 3.3f);
            s.speed = std::hypot(flight_.vx, flight_.vy);
            predictContact();
        }
        break;
    }
}

void Halfpipe::fly() {
    auto &s = state_;
    const float previousX = s.x - riderCenter * std::sin(s.slope);
    const float previousY = s.y + riderCenter * std::cos(s.slope);
    const int steer = s.steering;
    steered_ |= steer != 0;
    const auto next = flightStep(flight_, dt, steer);
    const bool touching = hitsSnow(next);
    flight_ = touching ? findContact(flight_, steer) : next;
    const auto &point = flight_;
    if (touching)
        markContact(point);
    s.airTime = point.time;
    s.x = point.x;
    s.y = point.y;
    s.speed = std::hypot(point.vx, point.vy);
    s.height = std::max(0.f, s.y - wallHeight);
    s.lowGravity = s.height >= lowGravityHeight;
    s.guiding |= s.lowGravity;
    const bool left = held(Control::Left), right = held(Control::Right), up = held(Control::Up);
    const int side = right - left;
    const bool brake = held(Control::Down);
    s.extending = brake;
    s.grabbing = up && !left && !right && !brake;
    grabHold_ = s.grabbing ? grabHold_ + dt : 0;
    s.grabTime = std::max(s.grabTime, grabHold_);
    const bool focus = s.power == Power::Focus;
    s.flipProgress += rotate(flip_, flipRate_, up ? 0 : -side, 7.6f, 2 * pi, brake, focus);
    s.spinProgress += rotate(s.yaw, spinRate_, up ? side : 0, 10.f, pi, brake, focus);
    const float launchAngle = s.direction * (pi / 2);
    s.slope = point.vy >= 0 || s.height >= lowGravityHeight
                  ? launchAngle
                  : std::lerp(launchAngle, tangentAt(s.x), smooth(1 - s.height / lowGravityHeight));
    if (steered_) {
        const float target = -.16f * steer;
        bankRate_ += dt * (100 * (target - bank_) - 20 * bankRate_);
        bank_ += dt * bankRate_;
        s.slope += bank_ * smooth(s.height / 1.5f) * smooth((lowGravityHeight - s.height) / 1.5f);
    }
    s.angle = s.slope + flip_;
    if (ceiling_ > 0 && s.y + 3.9f >= ceiling_) {
        const float riderHeight = halfpipeRider(s).topReach(s.angle) / HalfpipeAtlas::pixelsPerMetre;
        if (s.y + riderHeight >= ceiling_) {
            s.y = ceiling_ - riderHeight;
            s.height = std::max(0.f, s.y - wallHeight);
            s.phase = Phase::Ceiling;
            s.landing = Landing::Bail;
            s.resultTime = ceilingResetDelay;
            s.pending = 0;
            s.speed = 0;
            s.guiding = s.lowGravity = false;
            s.power = Power::None;
            clearInput();
            return;
        }
    }
    if (steered_ && s.power == Power::None && s.y > wallHeight)
        collect(previousX, previousY);
    const auto error = std::max(std::abs(std::remainder(flip_, 2 * pi)),
                                std::abs(std::remainder(s.yaw, pi)));
    const auto rate = std::max(std::abs(flipRate_), std::abs(spinRate_));
    const float impact = std::min(1.f, landingImpact_ / 8.f);
    const float alignment = std::lerp(1.02f, .86f, impact);
    s.landingReady = error <= alignment && rate <= std::lerp(5.8f, 4.7f, impact) && !s.grabbing;
    s.flips = unsigned((std::abs(flip_) + .68f) / (2 * pi));
    s.spins = unsigned((std::abs(s.yaw) + .68f) / pi);
    const unsigned tricks = 100 + 300 * s.flips + 120 * s.spins + (s.grabTime >= grabMinimum ? 140 : 0);
    s.pending = tricks * (4 + std::min(s.combo, 8u)) / 4;
    if (touching) {
        const float along = point.vx * std::cos(s.landingAngle) + point.vy * std::sin(s.landingAngle);
        touchDown(along, error, rate);
    }
}

void Halfpipe::touchDown(float along, float turnError, float rate) {
    auto &s = state_;
    const bool onFlat = std::abs(s.x) <= flat;
    const int launchDirection = s.direction;
    s.crossed = !onFlat && s.x * launchDirection < 0;
    s.direction = along != 0 ? (along > 0 ? 1 : -1) : -launchDirection;
    if (onFlat) {
        distance_ = s.x;
    } else {
        const float contactDistance = flat + radius * std::abs(s.landingAngle) +
                                      std::max(0.f, s.landingY - radius);
        distance_ = std::copysign(contactDistance, s.x);
    }
    s.slope = s.angle = s.landingAngle;
    s.y = s.landingY;
    s.resultTime = 1.45f;
    if (s.landingReady) {
        const bool clean = turnError <= .32f && rate <= 2.25f;
        s.phase = Phase::Carve;
        s.landing = clean ? Landing::Clean : Landing::Sketchy;
        s.lastAward = clean ? s.pending : s.pending / 2;
        s.combo = clean ? s.combo + 1 : 0;
        s.score += s.lastAward;
        s.best = std::max(s.best, s.score);
        const unsigned completed = unsigned(std::abs(s.flipProgress) / (2 * pi)) +
                                   unsigned(std::abs(s.spinProgress) / pi) +
                                   unsigned(s.grabTime >= grabMinimum);
        s.rocketTricks = std::min(rocketCost, s.rocketTricks + completed);
        const float absorbed = clean ? (s.extending ? .55f : .4f) : .22f;
        s.speed = std::max(3.4f, std::hypot(along * (clean ? .97f : .74f), absorbed * landingImpact_));
        if (std::ranges::none_of(s.pickups, &HalfpipePickup::available))
            for (auto &pickup : s.pickups)
                pickup.available = true;
    } else {
        s.phase = Phase::Bail;
        s.landing = Landing::Bail;
        s.steering = 0;
        s.lastAward = s.combo = 0;
        s.speed = 0;
    }
    if (s.phase == Phase::Bail || s.power != Power::Surge)
        s.power = Power::None;
    speed_ = s.direction * s.speed;
    s.yaw = s.flipProgress = s.spinProgress = 0;
    s.landingReady = s.grabbing = s.extending = s.rocketFlight = false;
    s.lowGravity = s.guiding = false;
    s.pending = 0;
}

bool Halfpipe::advance(double seconds) {
    constexpr double step = 1. / 120;
    accumulator_ += std::clamp(seconds, 0., .25);
    bool moved = false;
    while (accumulator_ >= step) {
        accumulator_ -= step;
        moved = true;
        state_.elapsed += dt;
        if (state_.power != Power::None)
            state_.powerTime += dt;
        state_.resultTime = std::max(0.f, state_.resultTime - dt);
        if (popTime_ > 0 && (popTime_ -= dt) <= 0)
            state_.pop = Pop::None;
        if (state_.phase == Phase::Air)
            fly();
        else if (state_.phase == Phase::Carve)
            ride();
        else if (state_.phase == Phase::Ceiling) {
            if (state_.resultTime == 0) {
                reset();
                return true;
            }
        } else if (state_.resultTime < .78f) {
            state_.phase = Phase::Carve;
            state_.steering = held(Control::GuideRight) - held(Control::GuideLeft);
            speed_ = state_.direction * 4.f;
        }
    }
    return moved;
}

} // namespace blast::games
