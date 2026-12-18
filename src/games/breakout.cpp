#include "breakout.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blast::games {
namespace {
constexpr double stepSeconds = 1. / 120.;
constexpr int burnTicks = 240, burnInterval = 48, flashTicks = 22;
constexpr float separation = .02f;

float dot(Point a, Point b) { return a.x * b.x + a.y * b.y; }
Point add(Point a, Point b) { return {a.x + b.x, a.y + b.y}; }
Point scale(Point a, float b) { return {a.x * b, a.y * b}; }
float length(Point a) { return std::sqrt(dot(a, a)); }
Point unit(Point a) {
    const float magnitude = length(a);
    return magnitude > 1e-6f ? scale(a, 1.f / magnitude) : Point{0, -1};
}
int healthFor(BreakoutKind kind) {
    switch (kind) {
    case BreakoutKind::Timestamp:
        return 1;
    case BreakoutKind::Avatar:
        return 5;
    case BreakoutKind::Preview:
        return 4;
    default:
        return 2;
    }
}
std::uint64_t mix(std::uint64_t value) {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}
bool finite(Point p) { return std::isfinite(p.x) && std::isfinite(p.y); }

struct Impact {
    float t = std::numeric_limits<float>::infinity(), push = separation;
    Point normal{};
    std::size_t group = std::numeric_limits<std::size_t>::max();
    bool paddle = false;
};
void candidate(Impact &best, float t, Point normal, Point delta, float push = separation) {
    if (t >= 0 && t <= 1 && t < best.t && dot(delta, normal) < -1e-6f)
        best = {t, push, normal};
}
Impact sweep(Point origin, Point delta, float radius, Rect r) {
    Impact best;
    const float left = r.x, right = r.x + r.width, top = r.y, bottom = r.y + r.height;
    const float cx = std::clamp(origin.x, left, right), cy = std::clamp(origin.y, top, bottom);
    const Point offset{origin.x - cx, origin.y - cy};
    const float distance = length(offset);
    if (distance < radius) {
        if (distance > 1e-6f) {
            candidate(best, 0, scale(offset, 1 / distance), delta, radius - distance + separation);
        } else {
            const std::array<float, 4> gaps{origin.x - left, right - origin.x, origin.y - top,
                                            bottom - origin.y};
            const std::array<Point, 4> normals{Point{-1, 0}, Point{1, 0}, Point{0, -1},
                                               Point{0, 1}};
            const auto nearest = std::min_element(gaps.begin(), gaps.end()) - gaps.begin();
            candidate(best, 0, normals[nearest], delta, radius + gaps[nearest] + separation);
        }
    }
    if (delta.x != 0) {
        const bool rightward = delta.x > 0;
        const float t = ((rightward ? left - radius : right + radius) - origin.x) / delta.x;
        const float y = origin.y + t * delta.y;
        if (y >= top && y <= bottom)
            candidate(best, t, {rightward ? -1.f : 1.f, 0}, delta);
    }
    if (delta.y != 0) {
        const bool downward = delta.y > 0;
        const float t = ((downward ? top - radius : bottom + radius) - origin.y) / delta.y;
        const float x = origin.x + t * delta.x;
        if (x >= left && x <= right)
            candidate(best, t, {0, downward ? -1.f : 1.f}, delta);
    }
    const float a = dot(delta, delta);
    if (a > 0) {
        for (const Point corner :
             {Point{left, top}, Point{right, top}, Point{left, bottom}, Point{right, bottom}}) {
            const Point start{origin.x - corner.x, origin.y - corner.y};
            const float b = dot(start, delta), c = dot(start, start) - radius * radius;
            const float discriminant = b * b - a * c;
            if (discriminant < 0)
                continue;
            const float t = (-b - std::sqrt(discriminant)) / a;
            const Point point = add(origin, scale(delta, t));
            if ((corner.x == left ? point.x <= left : point.x >= right) &&
                (corner.y == top ? point.y <= top : point.y >= bottom))
                candidate(best, t, unit({point.x - corner.x, point.y - corner.y}), delta);
        }
    }
    return best;
}
bool crosses(Point start, Point delta, Point center, float radius) {
    const Point relative{start.x - center.x, start.y - center.y};
    const float a = dot(delta, delta);
    const float t = a > 0 ? std::clamp(-dot(relative, delta) / a, 0.f, 1.f) : 0.f;
    return dot(add(relative, scale(delta, t)), add(relative, scale(delta, t))) <= radius * radius;
}
} // namespace

struct Breakout::Impl {
    struct Group {
        std::uint64_t id = 0;
        Rect bounds{};
        int health = 0, maximum = 0, burn = 0, elapsed = 0, flash = 0;
        bool spread = false;
    };
    float width, height;
    Rect paddle{};
    double accumulator = 0;
    std::vector<Group> groups;
    std::vector<BreakoutElementState> elements;
    std::vector<std::size_t> owners;
    std::vector<BreakoutBall> balls;
    std::vector<BreakoutToken> tokens;
    std::vector<BreakoutEvent> events;

    Impl(float w, float h, std::span<const BreakoutElement> input)
        : width(std::max(24.f, w)), height(std::max(32.f, h)) {
        groups.reserve(std::min(input.size(), elementCapacity));
        elements.reserve(std::min(input.size(), elementCapacity));
        owners.reserve(std::min(input.size(), elementCapacity));
        balls.reserve(ballCapacity);
        tokens.reserve(tokenCapacity);
        events.reserve(eventCapacity);
        std::unordered_map<std::uint64_t, std::size_t> index;
        index.reserve(std::min(input.size(), elementCapacity));
        for (const auto &item : input) {
            if (elements.size() == elementCapacity)
                break;
            const auto r = item.bounds;
            if (!finite({r.x, r.y}) || !std::isfinite(r.width) || !std::isfinite(r.height) ||
                r.width <= 0 || r.height <= 0)
                continue;
            const float x = std::clamp(r.x, 0.f, width), y = std::clamp(r.y, 0.f, height);
            const float right = std::clamp(r.x + r.width, 0.f, width);
            const float bottom = std::clamp(r.y + r.height, 0.f, height);
            if (right <= x || bottom <= y)
                continue;
            const Rect clipped{x, y, right - x, bottom - y};
            const auto [it, inserted] = index.try_emplace(item.id, groups.size());
            if (inserted) {
                const int health = healthFor(item.kind);
                groups.push_back({item.id, clipped, health, health});
            } else {
                auto &b = groups[it->second].bounds;
                const float x2 = std::max(b.x + b.width, right),
                            y2 = std::max(b.y + b.height, bottom);
                b.x = std::min(b.x, x);
                b.y = std::min(b.y, y);
                b.width = x2 - b.x;
                b.height = y2 - b.y;
            }
            const auto &group = groups[it->second];
            elements.push_back({item.id, clipped, item.kind, group.health, group.maximum});
            owners.push_back(it->second);
        }
        paddle.width = std::min(72.f, width - 8);
        paddle.height = 8;
        paddle.x = (width - paddle.width) * .5f;
        paddle.y = height - 18;
    }
    void event(BreakoutEventKind kind, Point at,
               BreakoutTokenKind token = BreakoutTokenKind::Damage) {
        if (events.size() == eventCapacity)
            events.erase(events.begin());
        events.push_back({at, 0, kind, token});
    }
    void refresh() {
        for (std::size_t i = 0; i < elements.size(); ++i) {
            const auto &group = groups[owners[i]];
            auto &state = elements[i];
            state.health = group.health;
            state.burn = float(group.burn) / burnTicks;
            state.flash = float(group.flash) / flashTicks;
        }
    }
    void ignite(std::size_t index, Point at, bool spread) {
        auto &group = groups[index];
        if (!group.health || group.burn)
            return;
        group.burn = burnTicks;
        group.elapsed = 0;
        group.spread = spread;
        event(BreakoutEventKind::Ignite, at);
    }
    void damage(std::size_t index, int amount, Point at) {
        auto &group = groups[index];
        if (!group.health)
            return;
        group.health = std::max(0, group.health - amount);
        group.flash = flashTicks;
        if (group.health)
            return;
        group.burn = 0;
        event(BreakoutEventKind::Destroy, at);
        if (tokens.size() < tokenCapacity) {
            const auto kind = static_cast<BreakoutTokenKind>(mix(group.id) % 3);
            tokens.push_back({{std::clamp(at.x, 7.f, width - 7), std::clamp(at.y, 7.f, height - 7)},
                              6,
                              0,
                              kind});
        }
    }
    void spreadFire(std::size_t source) {
        const auto bounds = groups[source].bounds;
        const Point center{bounds.x + bounds.width * .5f, bounds.y + bounds.height * .5f};
        std::size_t count = 0;
        for (std::size_t i = 0; i < groups.size() && count < 2; ++i) {
            if (i == source || !groups[i].health || groups[i].burn)
                continue;
            const auto r = groups[i].bounds;
            const float dx =
                std::max({r.x - bounds.x - bounds.width, bounds.x - r.x - r.width, 0.f});
            const float dy =
                std::max({r.y - bounds.y - bounds.height, bounds.y - r.y - r.height, 0.f});
            if (dx * dx + dy * dy <= 18.f * 18.f) {
                ignite(i, center, false);
                ++count;
            }
        }
    }
    void collect(BreakoutBall &ball, Point from, Point delta) {
        for (std::size_t i = 0; i < tokens.size();) {
            const auto token = tokens[i];
            if (token.age < tokenArmSeconds ||
                !crosses(from, delta, token.position, ball.radius + token.radius)) {
                ++i;
                continue;
            }
            tokens.erase(tokens.begin() + i);
            event(BreakoutEventKind::Collect, token.position, token.kind);
            if (token.kind == BreakoutTokenKind::Damage) {
                const int base = ball.kind == BallKind::Heavy ? 2 : 1;
                ball.damage = std::min(ball.damage + 1, base + 2);
            } else if (token.kind == BreakoutTokenKind::Ignite) {
                ball.ignites = true;
            } else if (balls.size() < ballCapacity) {
                auto next = ball;
                const float angle = .62f, c = std::cos(angle), s = std::sin(angle);
                next.velocity = {ball.velocity.x * c - ball.velocity.y * s,
                                 ball.velocity.x * s + ball.velocity.y * c};
                next.position = add(ball.position, scale(unit(next.velocity), ball.radius * 2 + 1));
                next.position.x = std::clamp(next.position.x, next.radius, width - next.radius);
                next.position.y = std::clamp(next.position.y, next.radius, height - next.radius);
                balls.push_back(next);
                event(BreakoutEventKind::Split, token.position, token.kind);
            }
        }
    }
    void moveBall(std::size_t index) {
        auto &ball = balls[index];
        float remaining = float(stepSeconds);
        std::array<std::size_t, 12> hitGroups{};
        std::size_t hitCount = 0;
        for (int impact = 0; impact < 12 && remaining > 1e-6f; ++impact) {
            const Point delta = scale(ball.velocity, remaining);
            Impact best;
            const auto wall = [&](float t, Point normal) { candidate(best, t, normal, delta); };
            if (delta.x < 0)
                wall((ball.radius - ball.position.x) / delta.x, {1, 0});
            if (delta.x > 0)
                wall((width - ball.radius - ball.position.x) / delta.x, {-1, 0});
            if (delta.y < 0)
                wall((ball.radius - ball.position.y) / delta.y, {0, 1});
            if (delta.y > 0 && ball.position.y <= paddle.y) {
                auto next = sweep(ball.position, delta, ball.radius, paddle);
                if (next.t < best.t && next.normal.y < 0) {
                    best = next;
                    best.paddle = true;
                }
            }
            const float minX = std::min(ball.position.x, ball.position.x + delta.x) - ball.radius;
            const float maxX = std::max(ball.position.x, ball.position.x + delta.x) + ball.radius;
            const float minY = std::min(ball.position.y, ball.position.y + delta.y) - ball.radius;
            const float maxY = std::max(ball.position.y, ball.position.y + delta.y) + ball.radius;
            for (std::size_t i = 0; i < elements.size(); ++i) {
                const auto group = owners[i];
                if (!groups[group].health ||
                    std::find(hitGroups.begin(), hitGroups.begin() + hitCount, group) !=
                        hitGroups.begin() + hitCount)
                    continue;
                const auto r = elements[i].bounds;
                if (r.x > maxX || r.x + r.width < minX || r.y > maxY || r.y + r.height < minY)
                    continue;
                auto next = sweep(ball.position, delta, ball.radius, r);
                if (next.t < best.t) {
                    best = next;
                    best.group = group;
                }
            }
            const float t = std::min(best.t, 1.f);
            const Point segment = scale(delta, t);
            collect(ball, ball.position, segment);
            ball.position = add(ball.position, segment);
            if (!std::isfinite(best.t))
                break;
            if (best.group != std::numeric_limits<std::size_t>::max()) {
                hitGroups[hitCount++] = best.group;
                event(BreakoutEventKind::Impact, ball.position);
                damage(best.group, ball.damage, ball.position);
                if (ball.ignites)
                    ignite(best.group, ball.position, true);
            } else if (best.paddle) {
                event(BreakoutEventKind::Impact, ball.position);
            }
            if (best.paddle) {
                const float offset =
                    std::clamp((ball.position.x - paddle.x) / paddle.width * 2 - 1, -.92f, .92f);
                const float speed = length(ball.velocity);
                ball.velocity = {speed * offset * .8f,
                                 -speed * std::sqrt(1 - offset * offset * .64f)};
            } else {
                const float component = dot(ball.velocity, best.normal);
                ball.velocity = add(ball.velocity, scale(best.normal, -2 * component));
            }
            ball.position = add(ball.position, scale(best.normal, best.push));
            remaining *= 1 - t;
        }
    }
    bool tick() {
        for (auto &token : tokens)
            token.age += float(stepSeconds);
        std::erase_if(tokens, [](const auto &token) { return token.age >= tokenLifetimeSeconds; });
        for (auto &effect : events)
            effect.age += float(stepSeconds);
        std::erase_if(events,
                      [](const auto &effect) { return effect.age >= eventLifetimeSeconds; });
        for (std::size_t i = 0; i < groups.size(); ++i) {
            auto &group = groups[i];
            if (group.flash)
                --group.flash;
            if (!group.burn || !group.health)
                continue;
            --group.burn;
            ++group.elapsed;
            const Point center{group.bounds.x + group.bounds.width * .5f,
                               group.bounds.y + group.bounds.height * .5f};
            if (group.spread && group.elapsed == burnInterval * 2)
                spreadFire(i);
            if (group.elapsed % burnInterval == 0)
                damage(i, 1, center);
        }
        for (std::size_t i = 0; i < balls.size();) {
            moveBall(i);
            if (balls[i].position.y - balls[i].radius > height) {
                event(BreakoutEventKind::Lost, balls[i].position);
                balls.erase(balls.begin() + i);
            } else {
                ++i;
            }
        }
        refresh();
        return true;
    }
};

Breakout::Breakout(float width, float height, std::span<const BreakoutElement> elements)
    : impl_(std::make_unique<Impl>(width, height, elements)) {}
Breakout::~Breakout() = default;
Breakout::Breakout(Breakout &&) noexcept = default;
Breakout &Breakout::operator=(Breakout &&) noexcept = default;
BreakoutScene Breakout::scene() const {
    const auto &s = *impl_;
    return {s.paddle, s.elements, s.balls, s.tokens, s.events};
}
void Breakout::setPaddle(float centerX) {
    if (std::isfinite(centerX))
        impl_->paddle.x = std::clamp(centerX - impl_->paddle.width * .5f, 0.f,
                                     impl_->width - impl_->paddle.width);
}
std::optional<BreakoutBall> Breakout::preview(BallKind kind, Point target) const {
    const auto &s = *impl_;
    if (s.balls.size() == ballCapacity || !finite(target))
        return {};
    const float radius = kind == BallKind::Heavy ? 5.5f : kind == BallKind::Ember ? 4.5f : 4.f;
    const float speed = kind == BallKind::Heavy ? 220.f : kind == BallKind::Ember ? 250.f : 300.f;
    const Point origin{s.paddle.x + s.paddle.width * .5f, s.paddle.y - radius - separation};
    Point direction{target.x - origin.x, std::min(target.y - origin.y, -1.f)};
    direction = unit(direction);
    if (direction.y > -.2f)
        direction = unit({direction.x, -.2f});
    return BreakoutBall{origin, scale(direction, speed),         radius,
                        kind,   kind == BallKind::Heavy ? 2 : 1, kind == BallKind::Ember};
}
bool Breakout::serve(BallKind kind, Point target) {
    auto ball = preview(kind, target);
    if (!ball)
        return false;
    impl_->balls.push_back(*ball);
    impl_->event(BreakoutEventKind::Serve, ball->position);
    return true;
}
bool Breakout::advance(double seconds) {
    auto &s = *impl_;
    if (!active() || !std::isfinite(seconds) || seconds <= 0)
        return false;
    s.accumulator = std::min(s.accumulator + seconds, stepSeconds * 16);
    bool changed = false;
    while (s.accumulator + 1e-12 >= stepSeconds) {
        s.accumulator -= stepSeconds;
        changed |= s.tick();
        if (!active()) {
            s.accumulator = 0;
            break;
        }
    }
    return changed;
}
bool Breakout::active() const {
    const auto &s = *impl_;
    return !s.balls.empty() || !s.tokens.empty() || !s.events.empty() ||
           std::ranges::any_of(s.groups,
                               [](const auto &group) { return group.burn || group.flash; });
}
void Breakout::reset() {
    auto &s = *impl_;
    s.accumulator = 0;
    s.balls.clear();
    s.tokens.clear();
    s.events.clear();
    for (auto &group : s.groups) {
        group.health = group.maximum;
        group.burn = group.elapsed = group.flash = 0;
        group.spread = false;
    }
    s.refresh();
    s.paddle.x = (s.width - s.paddle.width) * .5f;
}

} // namespace blast::games
