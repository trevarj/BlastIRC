#pragma once

#include "chat_games.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace blast::games {

enum class BreakoutKind : std::uint8_t {
    Glyph,
    Author,
    Timestamp,
    Reaction,
    Avatar,
    Preview,
    Other
};
enum class BallKind : std::uint8_t { Spark, Heavy, Ember };
enum class BreakoutTokenKind : std::uint8_t { Damage, Ignite, Split, Grow };
enum class BreakoutEventKind : std::uint8_t {
    Serve,
    Impact,
    Destroy,
    Ignite,
    Collect,
    Split,
    Lost,
    AsteroidHit,
    AsteroidPrime,
    Explosion
};

struct BreakoutElement {
    std::uint64_t id = 0;
    Rect bounds;
    BreakoutKind kind = BreakoutKind::Glyph;
};
struct BreakoutElementState {
    std::uint64_t id = 0;
    Rect bounds;
    BreakoutKind kind = BreakoutKind::Glyph;
    int health = 0, maxHealth = 0;
    float burn = 0, flash = 0;
};
struct BreakoutBall {
    Point position, velocity;
    float radius = 0;
    BallKind kind = BallKind::Spark;
    int damage = 1;
    bool ignites = false, grown = false;
};
struct BreakoutToken {
    Point position;
    float radius = 0, age = 0;
    BreakoutTokenKind kind = BreakoutTokenKind::Damage;
};
struct BreakoutEvent {
    Point position;
    float age = 0;
    BreakoutEventKind kind = BreakoutEventKind::Impact;
    BreakoutTokenKind token = BreakoutTokenKind::Damage;
    float radius = 0;
};
struct BreakoutAsteroid {
    std::uint64_t id = 0;
    Point position;
    float radius = 0, fuse = 0, flash = 0;
};
struct BreakoutScene {
    Rect paddle;
    std::span<const BreakoutElementState> elements;
    std::span<const BreakoutBall> balls;
    std::span<const BreakoutToken> tokens;
    std::span<const BreakoutEvent> events;
    std::span<const BreakoutAsteroid> asteroids;
};

class Breakout {
  public:
    static constexpr std::size_t elementCapacity = 4096, ballCapacity = 12, tokenCapacity = 48,
                                 eventCapacity = 64, asteroidCapacity = 12, asteroidWaveSize = 3;
    static constexpr double tokenArmSeconds = .35, tokenLifetimeSeconds = 12.,
                            eventLifetimeSeconds = .45, burnSeconds = 2., flashSeconds = .18,
                            asteroidFuseSeconds = .65;
    static constexpr float growScale = 1.5f, asteroidBlastRadius = 48.f;
    Breakout(float width, float height, std::span<const BreakoutElement> elements);
    ~Breakout();
    Breakout(Breakout &&) noexcept;
    Breakout &operator=(Breakout &&) noexcept;
    Breakout(const Breakout &) = delete;
    Breakout &operator=(const Breakout &) = delete;

    BreakoutScene scene() const;
    void setPaddle(float centerX);
    std::optional<BreakoutBall> preview(BallKind kind, Point target) const;
    bool serve(BallKind kind, Point target);
    std::size_t spawnAsteroids();
    bool advance(double seconds);
    bool active() const;
    void reset();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace blast::games
