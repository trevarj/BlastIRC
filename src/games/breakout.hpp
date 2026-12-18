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
enum class BreakoutTokenKind : std::uint8_t { Damage, Ignite, Split };
enum class BreakoutEventKind : std::uint8_t {
    Serve,
    Impact,
    Destroy,
    Ignite,
    Collect,
    Split,
    Lost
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
    bool ignites = false;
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
};
struct BreakoutScene {
    Rect paddle;
    std::span<const BreakoutElementState> elements;
    std::span<const BreakoutBall> balls;
    std::span<const BreakoutToken> tokens;
    std::span<const BreakoutEvent> events;
};

class Breakout {
  public:
    static constexpr std::size_t elementCapacity = 4096, ballCapacity = 12, tokenCapacity = 48,
                                 eventCapacity = 64;
    static constexpr double tokenArmSeconds = .35, tokenLifetimeSeconds = 12.,
                            eventLifetimeSeconds = .45, burnSeconds = 2., flashSeconds = .18;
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
    bool advance(double seconds);
    bool active() const;
    void reset();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace blast::games
