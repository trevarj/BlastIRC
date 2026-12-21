#include "fuse_jump.hpp"
#include <algorithm>
#include <cmath>
#include <deque>
#include <ranges>
#include <utility>

namespace blast::games {
namespace {
constexpr float step = 1.f / 120, gravity = 860, bounce = 398, spring = 494;
constexpr float speed = 208, steering = 2700, bodyWidth = 19, bodyHeight = 24;
constexpr float artWidth = 144, ledgeHeight = 7, margin = 4;
constexpr float bootsImpulse = 940, bootsGravity = 1560, bootsDuration = .48f;
struct BoostTier {
    float altitude;
    unsigned cost;
    float impulse, duration;
};
constexpr BoostTier tiers[]{{0, 2, 489, .22f}, {156, 3, 596, .39f}, {420, 4, 750, .62f}};

float centerX(Rect r) { return r.x + r.width * .5f; }
float centerY(Rect r) { return r.y + r.height * .5f; }
float wrap(float x, float width) {
    if (x < 0)
        x += width;
    if (x >= width)
        x -= width;
    return x;
}
float separation(float from, float to, float width) {
    return std::remainder(to - from, width);
}
bool overlaps(Rect a, Rect b, float width) {
    return std::abs(separation(centerX(a), centerX(b), width)) < (a.width + b.width) * .5f &&
           a.y < b.y + b.height && b.y < a.y + a.height;
}
} // namespace

struct FuseJump::Impl {
    float width, height;
    std::uint64_t seed, rng, level = 0, id = 0;
    std::vector<JumpSource> sources;
    std::deque<std::uint64_t> incoming;
    std::size_t nextSource = 0;
    std::vector<JumpPlatform> platforms;
    std::vector<JumpPickup> pickups;
    std::vector<JumpHazard> hazards;
    std::vector<JumpShot> shots;
    std::vector<JumpFeedback> feedback;
    std::string word;
    Point player{}, velocity{};
    float startY = 0, routeX = 0, routeY = 0, camera = 0, move = 0, clock = 0,
          shotWait = 0, magnet = 0, thrust = 0, protection = 0, bootsThrust = 0;
    double accumulator = 0, baseAltitude = 0, altitude = 0, bestAltitude = 0, ghostAltitude = 0;
    std::uint64_t points = 0, best = 0;
    unsigned collectibles = 0, shields = 0, charge = 0, letters = 0, nextLetter = 0,
             wordsCompleted = 0;
    std::size_t tier = 0;
    JumpBoostKind thrustKind = JumpBoostKind::Spring;
    bool started = false, safetyWire = false;
    RunState state = RunState::Playing;

    Impl(float w, float h, std::span<const JumpSource> initial, std::uint64_t seed,
         std::string_view challenge)
        : width(std::max(40.f, w)), height(std::max(100.f, h)), seed(seed ? seed : 1), rng(this->seed) {
        if (challenge.size() >= 3 && challenge.size() <= 7 &&
            std::ranges::all_of(challenge, [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
            })) {
            for (const char c : challenge)
                word += c >= 'a' && c <= 'z' ? char(c - 'a' + 'A') : c;
        } else {
            word = "FUSE";
        }
        add(initial, false);
        reset();
    }

    bool add(std::span<const JumpSource> more, bool live) {
        bool added = false;
        for (auto source : more) {
            if (!source.id || !std::isfinite(source.width) || source.width <= 0 ||
                std::ranges::find(sources, source.id, &JumpSource::id) != sources.end())
                continue;
            if (sources.size() == FuseJump::sourceCapacity) {
                std::erase(incoming, sources.front().id);
                sources.erase(sources.begin());
                if (nextSource)
                    --nextSource;
            }
            source.width = std::min(source.width, artWidth);
            sources.push_back(source);
            if (live)
                incoming.push_back(source.id);
            added = true;
        }
        return added;
    }

    float random() {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return float((rng * 2685821657736338717ULL) >> 40) / 16777216.f;
    }

    JumpSource takeSource(bool prioritize) {
        if (prioritize && !incoming.empty()) {
            const auto sid = incoming.front();
            incoming.pop_front();
            return *std::ranges::find(sources, sid, &JumpSource::id);
        }
        if (sources.empty())
            return {};
        nextSource %= sources.size();
        return sources[nextSource++];
    }

    Rect hitbox() const {
        return {player.x - bodyWidth * .5f, player.y - bodyHeight, bodyWidth, bodyHeight};
    }
    std::uint64_t score() const { return std::uint64_t(altitude / 8) + points; }

    float platformWidth(JumpSource source) const {
        return std::min(width - 2 * margin, std::clamp(source.width + 12, 49.f, artWidth + 12));
    }

    void ledge(float x, float y, float span, JumpSource source, JumpPlatformKind kind) {
        platforms.push_back({{x - span * .5f, y, span, ledgeHeight}, ++id, source.id, kind});
    }

    void prize(float x, float y, JumpPickupKind kind, unsigned letter = 0) {
        const float size = kind == JumpPickupKind::Boots ? 22 : 14;
        pickups.push_back({{x - size * .5f, y - size * .5f, size, size}, kind, letter});
    }

    void extend() {
        using Platform = JumpPlatformKind;
        using Pickup = JumpPickupKind;
        while (routeY > camera - 130) {
            ++level;
            const float difficulty = float(std::min(level, std::uint64_t(100))) / 100;
            const auto source = takeSource(true);
            const float span = platformWidth(source);
            const float steeringRoom = std::clamp(width * .20f, 19.f, 44.f + 12 * difficulty);
            const float minX = span * .5f + margin;
            routeX = std::clamp(routeX + (2 * random() - 1) * steeringRoom, minX, width - minX);
            routeY -= 44 + 12 * random() + 10 * difficulty;
            const auto kind = level == 2 || level % 11 == 5 ? Platform::Spring : Platform::Relay;
            ledge(routeX, routeY, span, source, kind);
            if (level == 5 || level % 31 == 23) {
                prize(routeX, routeY - 20, Pickup::Boots);
            } else if (level % 6 == 3) {
                prize(routeX, routeY - 19, Pickup::Letter, nextLetter);
                nextLetter = (nextLetter + 1) % word.size();
            } else if (level % 4 == 2) {
                prize(routeX + (random() - .5f) * span * .53f, routeY - 17, Pickup::Spark);
            } else if (level % 17 == 7) {
                constexpr JumpPickupKind gifts[]{Pickup::Balloon, Pickup::Shield, Pickup::Rocket,
                                                 Pickup::SafetyWire, Pickup::Magnet};
                prize(routeX, routeY - 21, gifts[level / 17 % std::size(gifts)]);
            }

            constexpr float laneGap = 22, laneReach = 136;
            const float leftFree = routeX - span * .5f - laneGap;
            const float rightFree = width - routeX - span * .5f - laneGap;
            bool right = level % 6 < 3;
            if ((right ? rightFree : leftFree) < 51)
                right = !right;
            const float free = right ? rightFree : leftFree;
            if (free < 51)
                continue;
            const float sideDirection = right ? 1.f : -1.f;
            const auto bonus = takeSource(false);
            const float sideSpan = std::min({platformWidth(bonus), free - 10,
                                             2 * (laneReach - laneGap) - span});
            const float sideX = routeX + sideDirection * ((span + sideSpan) * .5f + laneGap);
            const float sideY = routeY + 13;
            constexpr Platform options[]{Platform::Slipper, Platform::Brittle, Platform::Blink,
                                         Platform::Spring, Platform::Spiked, Platform::Relay};
            const auto option = options[(level - 1) % std::size(options)];
            ledge(sideX, sideY, sideSpan, bonus.width <= sideSpan * 1.3f ? bonus : JumpSource{},
                  option);
            const float enemyX = std::clamp(sideX + sideDirection * 24, 21.f, width - 21);
            if (level > 4 && level % 5 == 0 && std::abs(enemyX - routeX) >= 92) {
                using Hazard = JumpHazardKind;
                const bool rift = level % 10 == 0;
                const float size = rift ? 25 : 24;
                hazards.push_back({{enemyX - size * .5f, routeY - 30, size, size - 4},
                                   rift ? Hazard::Rift : Hazard::Drone});
            } else if (level % 4 == 0 && option != Platform::Spiked) {
                constexpr JumpPickupKind bonuses[]{Pickup::Gem, Pickup::Magnet, Pickup::SafetyWire,
                                                   Pickup::Gem, Pickup::Shield, Pickup::Balloon};
                prize(sideX, sideY - 18, bonuses[(level / 4 - 1) % std::size(bonuses)]);
            }
        }
    }

    void reset() {
        rng = seed;
        id = level = nextSource = 0;
        nextLetter = letters = wordsCompleted = 0;
        incoming.clear();
        platforms.clear();
        pickups.clear();
        hazards.clear();
        shots.clear();
        feedback.clear();
        ghostAltitude = bestAltitude;
        accumulator = baseAltitude = altitude = 0;
        camera = move = clock = shotWait = magnet = thrust = protection = bootsThrust = 0;
        shields = collectibles = points = 0;
        tier = 0;
        thrustKind = JumpBoostKind::Spring;
        charge = tiers[0].cost;
        started = safetyWire = false;
        state = RunState::Playing;
        velocity = {};
        startY = routeY = height - 31;
        routeX = width * .5f;
        player = {routeX, routeY};
        const auto first = takeSource(true);
        ledge(routeX, routeY, platformWidth(first), first, JumpPlatformKind::Relay);
        extend();
    }

    void effect(Point p, JumpFeedbackKind kind) {
        feedback.push_back({p, kind, 1});
    }

    void start() {
        if (started || state != RunState::Playing)
            return;
        started = true;
        velocity.y = -bounce;
        effect(player, JumpFeedbackKind::Bounce);
    }

    void fire() {
        if (state != RunState::Playing || shotWait > 0)
            return;
        start();
        shots.push_back({{player.x, player.y - bodyHeight + 3}});
        shotWait = .19f;
    }

    void launch(JumpBoostKind kind, float impulse, float time) {
        velocity.y = std::min(velocity.y, -impulse);
        if (time >= thrust) {
            thrust = time;
            thrustKind = kind;
        }
        protection = std::max(protection, time + .18f);
        effect(player, JumpFeedbackKind::Boost);
    }

    void boost() {
        const auto &power = tiers[tier];
        if (state != RunState::Playing || charge < power.cost ||
            (thrust > 0 && std::size_t(thrustKind) >= tier))
            return;
        start();
        charge -= power.cost;
        launch(JumpBoostKind(tier), power.impulse, power.duration);
    }

    void collect(const JumpPickup &p) {
        using Kind = JumpPickupKind;
        switch (p.kind) {
        case Kind::Spark:
            ++collectibles;
            points += 10;
            charge = std::min(charge + 1, FuseJump::chargeCapacity);
            break;
        case Kind::Gem:
            ++collectibles;
            points += 35;
            charge = std::min(charge + 2, FuseJump::chargeCapacity);
            break;
        case Kind::Shield:
            shields = std::min(shields + 1, 2u);
            break;
        case Kind::Magnet:
            magnet = 8;
            break;
        case Kind::Balloon:
            launch(JumpBoostKind::Propeller, 552, .31f);
            break;
        case Kind::Rocket:
            charge = FuseJump::chargeCapacity;
            launch(JumpBoostKind::Rocket, 808, .68f);
            break;
        case Kind::SafetyWire:
            safetyWire = true;
            break;
        case Kind::Boots:
            velocity.y = std::min(velocity.y, -bootsImpulse);
            bootsThrust = bootsDuration;
            protection = std::max(protection, bootsDuration + .14f);
            effect(player, JumpFeedbackKind::BootsLaunch);
            return;
        case Kind::Letter:
            if (const unsigned bit = 1u << p.letter; !(letters & bit)) {
                letters |= bit;
                points += 15;
                if (letters == (1u << word.size()) - 1) {
                    ++wordsCompleted;
                    letters = 0;
                    points += 100;
                    safetyWire = true;
                    effect({centerX(p.bounds), centerY(p.bounds)}, JumpFeedbackKind::WordSet);
                    return;
                }
            }
            break;
        }
        effect({centerX(p.bounds), centerY(p.bounds)}, JumpFeedbackKind::Spark);
    }

    bool hit(Point at) {
        if (protection > 0)
            return true;
        if (shields) {
            --shields;
            protection = .78f;
            velocity.y = -bounce;
            effect(at, JumpFeedbackKind::Shield);
            return true;
        }
        effect(at, JumpFeedbackKind::Hit);
        state = RunState::Dead;
        return false;
    }

    void bounceOn(JumpPlatform &p) {
        using Kind = JumpPlatformKind;
        player.y = p.bounds.y;
        if (p.kind == Kind::Spiked) {
            if (hit(player))
                velocity.y = std::min(velocity.y, -bounce);
            return;
        }
        const bool strong = p.kind == Kind::Spring;
        velocity.y = strong ? -spring : -bounce;
        if (p.kind == Kind::Brittle)
            p.integrity = .99f;
        effect(player, strong ? JumpFeedbackKind::Spring : JumpFeedbackKind::Bounce);
    }

    void terrain(float previousClock, Point previous, float nextX) {
        using Kind = JumpPlatformKind;
        JumpPlatform *landing = nullptr;
        for (auto &p : platforms) {
            const float phase = float(p.id % 17) * .87f;
            if (p.kind == Kind::Slipper)
                p.bounds.x += 4 * (std::sin(clock * 2.4f + phase) -
                                   std::sin(previousClock * 2.4f + phase));
            else if (p.kind == Kind::Brittle && p.integrity < 1) {
                p.integrity = std::max(0.f, p.integrity - step * 2.6f);
                p.solid = p.integrity > .28f;
            } else if (p.kind == Kind::Blink) {
                const float cycle = std::fmod(clock + phase, 2.8f);
                p.integrity = cycle < 1.8f ? 1.f : std::clamp((2.12f - cycle) * 3.125f, .17f, 1.f);
                p.solid = cycle < 2.12f;
            }
            if (!p.solid || velocity.y <= 0 || previous.y > p.bounds.y || player.y < p.bounds.y ||
                (landing && landing->bounds.y <= p.bounds.y))
                continue;
            const float t = (p.bounds.y - previous.y) / (player.y - previous.y);
            const float x = std::lerp(previous.x, nextX, t);
            if (std::abs(separation(x, centerX(p.bounds), width)) <
                (bodyWidth + p.bounds.width) * .5f - 2)
                landing = &p;
        }
        if (landing)
            bounceOn(*landing);
    }

    void enemies(float previousClock, Point previous) {
        using Kind = JumpHazardKind;
        const auto playerBox = hitbox();
        std::erase_if(hazards, [&](JumpHazard &h) {
            if (h.kind == Kind::Drone) {
                const float phase = std::fmod(std::abs(h.bounds.y), 7.f);
                h.bounds.x += 5 * (std::sin(clock * 2.7f + phase) -
                                    std::sin(previousClock * 2.7f + phase));
                const auto shot = std::ranges::find_if(shots, [&](const JumpShot &s) {
                    return overlaps({s.position.x - 2, s.position.y - 7, 4, 10}, h.bounds, width);
                });
                const bool stomp = velocity.y > 0 && previous.y <= h.bounds.y + 3 &&
                                   overlaps(playerBox, h.bounds, width);
                if (shot != shots.end() || stomp || (thrust > 0 && overlaps(playerBox, h.bounds, width))) {
                    if (shot != shots.end())
                        shots.erase(shot);
                    if (stomp) {
                        player.y = h.bounds.y;
                        velocity.y = -spring;
                    }
                    points += 25;
                    effect({centerX(h.bounds), centerY(h.bounds)}, JumpFeedbackKind::Stomp);
                    return true;
                }
            } else if (thrust <= 0) {
                const float dx = separation(player.x, centerX(h.bounds), width);
                const float dy = centerY(h.bounds) - centerY(playerBox);
                const float pull = std::clamp(1 - std::hypot(dx, dy) / 50, 0.f, 1.f);
                velocity.x += std::copysign(pull * 980 * step, dx);
            }
            if (state == RunState::Playing && overlaps(playerBox, h.bounds, width))
                hit({centerX(h.bounds), centerY(h.bounds)});
            return false;
        });
    }

    void stepFrame() {
        const auto tick = [](float &value) { value = std::max(0.f, value - step); };
        tick(shotWait);
        tick(thrust);
        tick(bootsThrust);
        tick(protection);
        tick(magnet);
        const float previousClock = clock;
        clock += step;
        const Point previous = player;
        velocity.x += std::clamp(move * speed - velocity.x, -steering * step, steering * step);
        const float pull = bootsThrust > 0 && velocity.y < 0 ? bootsGravity : gravity;
        velocity.y = std::min(570.f, velocity.y + pull * step);
        const float x = player.x + velocity.x * step;
        player = {wrap(x, width), player.y + velocity.y * step};
        terrain(previousClock, previous, x);
        for (auto &shot : shots)
            shot.position.y -= 560 * step;
        if (state == RunState::Playing)
            enemies(previousClock, previous);
        if (state == RunState::Playing)
            std::erase_if(pickups, [&](JumpPickup &p) {
                if (magnet > 0 && (p.kind == JumpPickupKind::Spark || p.kind == JumpPickupKind::Gem ||
                                   p.kind == JumpPickupKind::Letter)) {
                    const float dx = separation(centerX(p.bounds), player.x, width);
                    const float dy = player.y - bodyHeight * .5f - centerY(p.bounds);
                    const float d = std::hypot(dx, dy);
                    if (d < 85 && d > 1) {
                        const float pull = std::min(230 * step / d, 1.f);
                        p.bounds.x = wrap(centerX(p.bounds) + dx * pull, width) - p.bounds.width * .5f;
                        p.bounds.y += dy * pull;
                    }
                }
                if (!overlaps(hitbox(), p.bounds, width))
                    return false;
                collect(p);
                return true;
            });
        if (player.y - bodyHeight > camera + height + 10) {
            if (safetyWire) {
                safetyWire = false;
                player.y = camera + height + 6;
                launch(JumpBoostKind::Rocket,
                       std::max(610.f, std::sqrt(2 * gravity * (.63f * height + 70))), .78f);
                effect(player, JumpFeedbackKind::Rescue);
            } else {
                state = RunState::Dead;
            }
        }
        altitude = std::max(altitude, baseAltitude + startY - player.y);
        while (tier + 1 < std::size(tiers) && altitude >= tiers[tier + 1].altitude) {
            ++tier;
            charge = std::max(charge, tiers[tier].cost);
            effect(player, JumpFeedbackKind::Upgrade);
        }
        best = std::max(best, score());
        bestAltitude = std::max(bestAltitude, altitude);
        camera = std::min(camera, player.y - height * .48f);
        extend();
        const float bottom = camera + height + 55;
        const auto below = [&](const auto &item) { return item.bounds.y > bottom; };
        std::erase_if(platforms, below);
        std::erase_if(pickups, below);
        std::erase_if(hazards, below);
        std::erase_if(shots, [&](const auto &s) { return s.position.y < camera - 20; });
        std::erase_if(feedback, [](auto &e) { return (e.life -= step * 2.8f) <= 0; });
        if (camera < -16384) {
            constexpr float shift = 16384;
            baseAltitude += shift;
            camera += shift;
            routeY += shift;
            player.y += shift;
            for (auto &p : platforms)
                p.bounds.y += shift;
            for (auto &p : pickups)
                p.bounds.y += shift;
            for (auto &h : hazards)
                h.bounds.y += shift;
            for (auto &s : shots)
                s.position.y += shift;
            for (auto &e : feedback)
                e.position.y += shift;
        }
    }
};

FuseJump::FuseJump(float width, float height, std::span<const JumpSource> sources, std::uint64_t seed,
                   std::string_view word)
    : impl_(std::make_unique<Impl>(width, height, sources, seed, word)) {}
FuseJump::~FuseJump() = default;
FuseJump::FuseJump(FuseJump &&) noexcept = default;
FuseJump &FuseJump::operator=(FuseJump &&) noexcept = default;
JumpScene FuseJump::scene() const {
    const auto &v = *impl_;
    const auto ghost = v.ghostAltitude > 0
                           ? std::optional(float(v.baseAltitude + v.startY - v.ghostAltitude))
                           : std::nullopt;
    return {v.hitbox(), v.velocity, v.camera, float(v.altitude), float(v.baseAltitude - v.camera),
            v.clock, ghost, v.score(), v.best, v.collectibles, v.shields, v.charge, v.magnet,
            v.thrust, v.protection, v.bootsThrust, JumpBoostKind(v.tier), v.thrustKind,
            tiers[v.tier].cost, v.tier + 1 < std::size(tiers) ? tiers[v.tier + 1].altitude : 0,
            v.safetyWire, v.started, v.word, v.letters, v.wordsCompleted, v.state, v.platforms,
            v.pickups, v.hazards, v.shots, v.feedback};
}
std::span<const JumpSource> FuseJump::sources() const { return impl_->sources; }
bool FuseJump::addSources(std::span<const JumpSource> sources) { return impl_->add(sources, true); }
void FuseJump::forgetSources(std::span<const std::uint64_t> ids) {
    auto &v = *impl_;
    const auto contains = [&](auto id) {
        return std::ranges::find(ids, id) != ids.end();
    };
    v.nextSource -= std::ranges::count_if(v.sources | std::views::take(v.nextSource),
                                         [&](const auto &s) { return contains(s.id); });
    std::erase_if(v.sources, [&](const auto &s) { return contains(s.id); });
    std::erase_if(v.incoming, contains);
    for (auto &p : v.platforms)
        if (p.source && contains(p.source))
            p.source = 0;
}
void FuseJump::forgetWord() {
    auto &v = *impl_;
    v.word = "FUSE";
    v.letters = 0;
    v.nextLetter %= v.word.size();
    for (auto &p : v.pickups)
        if (p.kind == JumpPickupKind::Letter)
            p.letter %= v.word.size();
}
void FuseJump::start() { impl_->start(); }
void FuseJump::setMove(float horizontal) { impl_->move = std::clamp(horizontal, -1.f, 1.f); }
void FuseJump::fire() { impl_->fire(); }
void FuseJump::boost() { impl_->boost(); }
bool FuseJump::advance(double seconds) {
    auto &v = *impl_;
    if (seconds <= 0 || v.state != RunState::Playing)
        return false;
    v.start();
    v.accumulator += std::min(seconds, .1);
    bool advanced = false;
    constexpr double fixedStep = 1. / 120;
    while (v.accumulator >= fixedStep && v.state == RunState::Playing) {
        v.accumulator -= fixedStep;
        v.stepFrame();
        advanced = true;
    }
    return advanced;
}
void FuseJump::reset() { impl_->reset(); }

} // namespace blast::games
