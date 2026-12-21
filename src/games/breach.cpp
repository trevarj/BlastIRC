#include "breach.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>

namespace blast::games {
namespace {
using Control = BreachControl;
using Phase = BreachPhase;
constexpr double step = 1. / 120;
constexpr float dt = float(step), pi = std::numbers::pi_v<float>;

bool open(float x, float y) {
    for (float j : {-.2f, .2f})
        for (float i : {-.2f, .2f})
            if (Breach::map[int(y + j)][int(x + i)] != '.')
                return false;
    return true;
}

void decay(float &time) { time = std::max(0.f, time - dt); }
}

BreachRay Breach::cast(float dx, float dy) const {
    const auto &s = state_;
    int x = int(s.x), y = int(s.y);
    const int ix = dx < 0 ? -1 : 1, iy = dy < 0 ? -1 : 1;
    const float sx = dx ? std::abs(1 / dx) : 1e30f, sy = dy ? std::abs(1 / dy) : 1e30f;
    float tx = (ix < 0 ? s.x - x : x + 1 - s.x) * sx;
    float ty = (iy < 0 ? s.y - y : y + 1 - s.y) * sy;
    for (;;) {
        const bool side = ty < tx;
        const float depth = side ? ty : tx;
        if (side) {
            y += iy;
            ty += sy;
        } else {
            x += ix;
            tx += sx;
        }
        const char cell = map[y][x];
        if (cell != '.') {
            const float edge = side ? s.x + dx * depth : s.y + dy * depth;
            const int tile = cell == 'C' ? 1 : cell == 'E' ? (s.key ? 7 : 3) : 0;
            return {depth, edge - std::floor(edge), tile, side};
        }
    }
}

BreachTag Breach::project(unsigned index, float width, float height) const {
    const auto &s = state_;
    const auto &e = s.enemies[index];
    const float dx = e.x - s.x, dy = e.y - s.y, c = std::cos(s.angle), d = std::sin(s.angle);
    const float z = dx * c + dy * d;
    if (!e.health || z <= .05f || width <= 0 || height <= 0)
        return {};
    const float f = focal(width / height) / z, lateral = dy * c - dx * d;
    float sum = 0;
    int count = 0;
    for (float offset : {-.24f, -.12f, 0.f, .12f, .24f}) {
        const float x = .5f + (lateral + offset) * f * height / width;
        if (x >= 0 && x <= 1 && cast(dx - d * offset, dy + c * offset).depth >= 1) {
            sum += x;
            ++count;
        }
    }
    return count ? BreachTag{sum / count, std::max(0.f, .5f - .41f * f), true} : BreachTag{};
}

void Breach::set(Control control, bool down) {
    auto &key = held_[unsigned(control)];
    if (control == Control::Fire && down && !key)
        pressed_ = true;
    key = down;
}

void Breach::clearInput() {
    held_.fill(false);
    pressed_ = false;
}

void Breach::reset() { *this = {}; }

bool Breach::advance(double seconds) {
    remainder_ += std::clamp(seconds, 0., .25);
    bool moved = false;
    while (remainder_ >= step && state_.phase == Phase::Playing) {
        remainder_ -= step;
        tick();
        moved = true;
    }
    return moved;
}

void Breach::tick() {
    auto &s = state_;
    s.elapsed += dt;
    for (float *time : {&s.shot, &s.hit, &s.hurt, &s.pickup})
        decay(*time);
    const auto held = [&](Control k) { return held_[unsigned(k)]; };
    const int turn = held(Control::Right) - held(Control::Left);
    s.angle = std::remainder(s.angle + turn * dt * .75f * pi, 2 * pi);
    const float c = std::cos(s.angle), d = std::sin(s.angle);
    const int fwd = held(Control::Forward) - held(Control::Back);
    const int side = held(Control::StrafeRight) - held(Control::StrafeLeft);
    const auto move = [&](auto &actor, float dx, float dy) {
        const auto free = [&](float x, float y) {
            if (!open(x, y))
                return false;
            for (const auto &e : s.enemies)
                if (e.health && &e.x != &actor.x && std::hypot(e.x - x, e.y - y) < .72f)
                    return false;
            return true;
        };
        if (free(actor.x + dx, actor.y))
            actor.x += dx;
        if (free(actor.x, actor.y + dy))
            actor.y += dy;
    };
    if (fwd || side) {
        const float speed = dt * 3 * (fwd && side ? .70710678f : 1);
        move(s, (fwd * c - side * d) * speed, (fwd * d + side * c) * speed);
        s.stride += dt * 11;
    }
    for (auto &item : s.supplies) {
        if (item.taken || std::hypot(item.x - s.x, item.y - s.y) > .55f)
            continue;
        if (item.type == BreachItem::Key)
            s.key = true;
        else if (item.type == BreachItem::Health && s.health < 100)
            s.health = std::min(s.health + 35, 100);
        else if (item.type == BreachItem::Ammo && s.ammo < 48)
            s.ammo = std::min(s.ammo + 12, 48);
        else
            continue;
        item.taken = true;
        s.pickup = .45f;
    }
    if (s.key && s.x < 1.65f && int(s.y) == 10) {
        s.phase = Phase::Won;
        return;
    }
    if ((pressed_ || held(Control::Fire)) && !s.shot && s.ammo) {
        --s.ammo;
        s.shot = .23f;
        BreachEnemy *target = nullptr;
        float closest = cast(c, d).depth;
        for (auto &e : s.enemies) {
            const float x = e.x - s.x, y = e.y - s.y, depth = x * c + y * d;
            if (e.health && depth > 0 && depth < closest && std::abs(y * c - x * d) < .29f) {
                target = &e;
                closest = depth;
            }
        }
        if (target) {
            target->hurt = s.hit = .15f;
            target->attack = 0;
            target->cooldown = .85f;
            if (!--target->health)
                ++s.kills;
        }
    }
    pressed_ = false;
    for (auto &e : s.enemies) {
        decay(e.hurt);
        if (!e.health || e.hurt)
            continue;
        const float x = e.x - s.x, y = e.y - s.y, distance = std::hypot(x, y);
        if (distance > 7 || cast(x, y).depth < 1) {
            e.attack = 0;
            continue;
        }
        decay(e.cooldown);
        if (e.attack) {
            decay(e.attack);
            if (!e.attack) {
                s.hurt = .32f;
                s.health = std::max(0, s.health - 10);
                e.cooldown = 2.2f;
                if (!s.health) {
                    s.phase = Phase::Dead;
                    return;
                }
            }
        } else if (distance > 2.2f) {
            const float pace = -.75f * dt / distance;
            move(e, x * pace, y * pace);
        } else if (!e.cooldown)
            e.attack = .6f;
    }
}

}
