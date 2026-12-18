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
    std::size_t asteroid = std::numeric_limits<std::size_t>::max();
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
float crossing(Point start, Point delta, Point center, float radius) {
    const Point relative{start.x - center.x, start.y - center.y};
    const float c = dot(relative, relative) - radius * radius;
    if (c <= 0)
        return 0;
    const float a = dot(delta, delta), b = dot(relative, delta), d = b * b - a * c;
    if (a <= 0 || b >= 0 || d < 0)
        return std::numeric_limits<float>::infinity();
    const float t = (-b - std::sqrt(d)) / a;
    return t >= 0 && t <= 1 ? t : std::numeric_limits<float>::infinity();
}
bool overlaps(Rect rect, Point center, float radius) {
    const float dx = center.x - std::clamp(center.x, rect.x, rect.x + rect.width);
    const float dy = center.y - std::clamp(center.y, rect.y, rect.y + rect.height);
    return dx * dx + dy * dy < radius * radius;
}
Impact sweepCircle(Point origin, Point delta, float radius, Point center, float otherRadius) {
    const Point offset{origin.x - center.x, origin.y - center.y};
    const float distance = length(offset), combined = radius + otherRadius;
    Impact result;
    if (distance < combined)
        candidate(result, 0, unit(offset), delta, combined - distance + separation);
    else {
        const float t = crossing(origin, delta, center, combined);
        if (std::isfinite(t))
            candidate(result, t, unit(add(offset, scale(delta, t))), delta);
    }
    return result;
}
} // namespace

struct Breakout::Impl {
    struct Group {
        std::uint64_t id = 0;
        Rect bounds{};
        int health = 0, maximum = 0, burn = 0, elapsed = 0, flash = 0;
        bool spread = false;
        std::uint64_t lastBlast = 0;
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
    std::vector<BreakoutAsteroid> asteroids;
    std::uint64_t nextAsteroidId = 1, blastSerial = 0;
    std::size_t asteroidWave = 0;

    Impl(float w, float h, std::span<const BreakoutElement> input)
        : width(std::max(24.f, w)), height(std::max(32.f, h)) {
        groups.reserve(std::min(input.size(), elementCapacity));
        elements.reserve(std::min(input.size(), elementCapacity));
        owners.reserve(std::min(input.size(), elementCapacity));
        balls.reserve(ballCapacity);
        tokens.reserve(tokenCapacity);
        events.reserve(eventCapacity);
        asteroids.reserve(asteroidCapacity);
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
        spawnAsteroids();
    }
    std::size_t spawnAsteroids() {
        constexpr std::array<float, 8> columns{.3f, .7f, .18f, .82f, .39f, .61f, .1f, .9f};
        constexpr std::array<float, 10> rows{.48f, .27f, .65f, .13f, .37f,
                                             .57f, .2f,  .7f,  .33f, .54f};
        constexpr std::size_t candidates = columns.size() * rows.size();
        std::size_t added = 0;
        for (std::size_t n = 0;
             n < candidates && added < asteroidWaveSize && asteroids.size() < asteroidCapacity;
             ++n) {
            const auto candidate = (n + asteroidWave * 13) % candidates;
            const Point position{width * columns[candidate % columns.size()],
                                 height * rows[candidate / columns.size()]};
            const float radius = 10.f + float(mix(nextAsteroidId) % 3);
            if (position.x < radius + 2 || position.x > width - radius - 2 ||
                position.y < radius + 2 || position.y > height - radius - 22 ||
                std::abs(position.x - width * .5f) < radius + 9 ||
                overlaps(paddle, position, radius + 8))
                continue;
            bool blocked = false;
            for (std::size_t i = 0; i < elements.size() && !blocked; ++i)
                blocked =
                    groups[owners[i]].health && overlaps(elements[i].bounds, position, radius + 6);
            for (const auto &rock : asteroids)
                blocked |= length({position.x - rock.position.x, position.y - rock.position.y}) <
                           radius + rock.radius + 8;
            for (const auto &ball : balls)
                blocked |= length({position.x - ball.position.x, position.y - ball.position.y}) <
                           radius + ball.radius + 8;
            for (const auto &token : tokens)
                blocked |= length({position.x - token.position.x, position.y - token.position.y}) <
                           radius + token.radius + 8;
            if (!blocked) {
                asteroids.push_back({nextAsteroidId++, position, radius});
                ++added;
            }
        }
        ++asteroidWave;
        return added;
    }
    void event(BreakoutEventKind kind, Point at,
               BreakoutTokenKind token = BreakoutTokenKind::Damage, float radius = 0) {
        if (events.size() == eventCapacity)
            events.erase(events.begin());
        events.push_back({at, 0, kind, token, radius});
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
            const auto kind = static_cast<BreakoutTokenKind>(mix(group.id) % 4);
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
    void explode(std::size_t index) {
        const Point center = asteroids[index].position;
        asteroids.erase(asteroids.begin() + index);
        event(BreakoutEventKind::Explosion, center, BreakoutTokenKind::Damage, asteroidBlastRadius);
        const auto serial = ++blastSerial;
        for (std::size_t i = 0; i < elements.size(); ++i) {
            auto &group = groups[owners[i]];
            if (group.health && group.lastBlast != serial &&
                overlaps(elements[i].bounds, center, asteroidBlastRadius)) {
                group.lastBlast = serial;
                const auto bounds = elements[i].bounds;
                damage(owners[i], 2,
                       {std::clamp(center.x, bounds.x, bounds.x + bounds.width),
                        std::clamp(center.y, bounds.y, bounds.y + bounds.height)});
            }
        }
    }
    bool fits(Point position, float radius) const {
        if (position.x < radius || position.x > width - radius || position.y < radius ||
            position.y > height - radius || overlaps(paddle, position, radius))
            return false;
        for (std::size_t i = 0; i < elements.size(); ++i)
            if (groups[owners[i]].health && overlaps(elements[i].bounds, position, radius))
                return false;
        for (const auto &rock : asteroids)
            if (length({position.x - rock.position.x, position.y - rock.position.y}) <
                radius + rock.radius)
                return false;
        return true;
    }
    bool clearPath(Point from, Point to, float radius) const {
        const Point delta{to.x - from.x, to.y - from.y};
        if (std::isfinite(sweep(from, delta, radius, paddle).t))
            return false;
        for (std::size_t i = 0; i < elements.size(); ++i)
            if (groups[owners[i]].health &&
                std::isfinite(sweep(from, delta, radius, elements[i].bounds).t))
                return false;
        for (const auto &rock : asteroids)
            if (std::isfinite(sweepCircle(from, delta, radius, rock.position, rock.radius).t))
                return false;
        return true;
    }
    bool grow(BreakoutBall &ball) {
        if (ball.grown)
            return true;
        const float radius = ball.radius * growScale;
        Point position = ball.position;
        bool found = fits(position, radius);
        constexpr std::array<Point, 8> directions{Point{0, -1},
                                                  Point{-1, 0},
                                                  Point{1, 0},
                                                  Point{0, 1},
                                                  Point{-.7071f, -.7071f},
                                                  Point{.7071f, -.7071f},
                                                  Point{-.7071f, .7071f},
                                                  Point{.7071f, .7071f}};
        for (int ring = 1; !found && ring <= 8; ++ring)
            for (const auto direction : directions) {
                const auto next = add(ball.position, scale(direction, float(ring * 4)));
                if (fits(next, radius) && clearPath(ball.position, next, ball.radius)) {
                    position = next;
                    found = true;
                    break;
                }
            }
        if (!found)
            return false;
        ball.position = position;
        ball.radius = radius;
        ball.grown = true;
        ++ball.damage;
        return true;
    }
    bool collect(BreakoutBall &ball, std::size_t index) {
        const auto token = tokens[index];
        if (token.kind == BreakoutTokenKind::Grow && !grow(ball))
            return false;
        tokens.erase(tokens.begin() + index);
        event(BreakoutEventKind::Collect, token.position, token.kind);
        if (token.kind == BreakoutTokenKind::Damage) {
            const int base = ball.kind == BallKind::Heavy ? 2 : 1;
            ball.damage = std::min(ball.damage + 1, base + 2 + int(ball.grown));
        } else if (token.kind == BreakoutTokenKind::Ignite) {
            ball.ignites = true;
        } else if (token.kind == BreakoutTokenKind::Split && balls.size() < ballCapacity) {
            auto next = ball;
            const float angle = .62f, c = std::cos(angle), s = std::sin(angle);
            next.velocity = {ball.velocity.x * c - ball.velocity.y * s,
                             ball.velocity.x * s + ball.velocity.y * c};
            next.position = add(ball.position, scale(unit(next.velocity), ball.radius * 2 + 1));
            next.position.x = std::clamp(next.position.x, next.radius, width - next.radius);
            next.position.y = std::clamp(next.position.y, next.radius, height - next.radius);
            if (!fits(next.position, next.radius))
                next.position = ball.position;
            balls.push_back(next);
            event(BreakoutEventKind::Split, token.position, token.kind);
        }
        return true;
    }
    void moveBall(std::size_t index) {
        auto &ball = balls[index];
        float remaining = float(stepSeconds);
        std::array<std::size_t, 12> hitGroups{}, ignoredTokens{};
        std::array<std::uint64_t, 12> hitAsteroids{};
        std::size_t hitCount = 0, ignoredCount = 0, asteroidHits = 0;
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
            for (std::size_t i = 0; i < asteroids.size(); ++i) {
                const auto &rock = asteroids[i];
                if (std::find(hitAsteroids.begin(), hitAsteroids.begin() + asteroidHits, rock.id) !=
                    hitAsteroids.begin() + asteroidHits)
                    continue;
                auto next =
                    sweepCircle(ball.position, delta, ball.radius, rock.position, rock.radius);
                if (next.t < best.t) {
                    best = next;
                    best.asteroid = i;
                }
            }
            auto pickup = tokens.size();
            float pickupTime = std::min(best.t, 1.f) + 1e-6f;
            for (std::size_t i = 0; i < tokens.size(); ++i) {
                if (tokens[i].age < tokenArmSeconds ||
                    std::find(ignoredTokens.begin(), ignoredTokens.begin() + ignoredCount, i) !=
                        ignoredTokens.begin() + ignoredCount)
                    continue;
                const float t = crossing(ball.position, delta, tokens[i].position,
                                         ball.radius + tokens[i].radius);
                if (t <= 1 && t < pickupTime) {
                    pickup = i;
                    pickupTime = t;
                }
            }
            if (pickup != tokens.size()) {
                ball.position = add(ball.position, scale(delta, pickupTime));
                remaining *= 1 - pickupTime;
                if (collect(ball, pickup)) {
                    for (std::size_t i = 0; i < ignoredCount; ++i)
                        if (ignoredTokens[i] > pickup)
                            --ignoredTokens[i];
                } else {
                    ignoredTokens[ignoredCount++] = pickup;
                }
                continue;
            }
            const float t = std::min(best.t, 1.f);
            ball.position = add(ball.position, scale(delta, t));
            if (!std::isfinite(best.t))
                break;
            if (best.group != std::numeric_limits<std::size_t>::max()) {
                hitGroups[hitCount++] = best.group;
                event(BreakoutEventKind::Impact, ball.position);
                damage(best.group, ball.damage, ball.position);
                if (ball.ignites)
                    ignite(best.group, ball.position, true);
            } else if (best.asteroid != std::numeric_limits<std::size_t>::max()) {
                auto &rock = asteroids[best.asteroid];
                hitAsteroids[asteroidHits++] = rock.id;
                rock.flash = 1;
                event(BreakoutEventKind::AsteroidHit, rock.position);
                if (ball.ignites) {
                    if (!rock.fuse) {
                        rock.fuse = 1;
                        event(BreakoutEventKind::AsteroidPrime, rock.position);
                    }
                } else if (ball.kind == BallKind::Heavy) {
                    explode(best.asteroid);
                }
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
        for (std::size_t i = 0; i < asteroids.size();) {
            auto &rock = asteroids[i];
            rock.flash = std::max(0.f, rock.flash - float(stepSeconds / flashSeconds));
            if (rock.fuse > 0) {
                rock.fuse = std::max(0.f, rock.fuse - float(stepSeconds / asteroidFuseSeconds));
                if (rock.fuse == 0) {
                    explode(i);
                    continue;
                }
            }
            ++i;
        }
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
    return {s.paddle, s.elements, s.balls, s.tokens, s.events, s.asteroids};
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
std::size_t Breakout::spawnAsteroids() { return impl_->spawnAsteroids(); }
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
                               [](const auto &group) { return group.burn || group.flash; }) ||
           std::ranges::any_of(s.asteroids,
                               [](const auto &rock) { return rock.fuse > 0 || rock.flash > 0; });
}
void Breakout::reset() {
    auto &s = *impl_;
    s.accumulator = 0;
    s.balls.clear();
    s.tokens.clear();
    s.events.clear();
    s.asteroids.clear();
    s.nextAsteroidId = 1;
    s.blastSerial = 0;
    s.asteroidWave = 0;
    for (auto &group : s.groups) {
        group.health = group.maximum;
        group.burn = group.elapsed = group.flash = 0;
        group.spread = false;
        group.lastBlast = 0;
    }
    s.refresh();
    s.paddle.x = (s.width - s.paddle.width) * .5f;
    s.spawnAsteroids();
}

} // namespace blast::games
