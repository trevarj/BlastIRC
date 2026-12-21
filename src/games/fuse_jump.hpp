#pragma once

#include "chat_games.hpp"
#include <string_view>

namespace blast::games {

struct JumpSource {
    std::uint64_t id = 0;
    float width = 0;
};
enum class JumpPlatformKind { Relay, Slipper, Brittle, Blink, Spring, Spiked };
struct JumpPlatform {
    Rect bounds;
    std::uint64_t id = 0, source = 0;
    JumpPlatformKind kind = JumpPlatformKind::Relay;
    bool solid = true;
    float integrity = 1;
};
enum class JumpPickupKind { Spark, Gem, Shield, Magnet, Balloon, Rocket, SafetyWire, Letter, Boots };
struct JumpPickup {
    Rect bounds;
    JumpPickupKind kind = JumpPickupKind::Spark;
    unsigned letter = 0;
};
enum class JumpHazardKind { Drone, Rift };
struct JumpHazard {
    Rect bounds;
    JumpHazardKind kind = JumpHazardKind::Drone;
};
struct JumpShot {
    Point position;
};
enum class JumpBoostKind { Spring, Propeller, Rocket };
enum class JumpFeedbackKind {
    Bounce, Spring, Spark, Stomp, Shield, Boost, Rescue, Hit, Upgrade, WordSet, BootsLaunch
};
struct JumpFeedback {
    Point position;
    JumpFeedbackKind kind = JumpFeedbackKind::Bounce;
    float life = 0;
};
struct JumpScene {
    Rect player;
    Point velocity;
    float camera = 0, altitude = 0, climbOffset = 0, elapsed = 0;
    std::optional<float> previousBestLine;
    std::uint64_t score = 0, best = 0;
    unsigned collectibles = 0, shields = 0, charge = 0;
    float magnet = 0, thrust = 0, protection = 0, bootsThrust = 0;
    JumpBoostKind tier = JumpBoostKind::Spring, thrustKind = JumpBoostKind::Spring;
    unsigned boostCost = 0;
    float nextUpgrade = 0;
    bool safetyWire = false, started = false;
    std::string_view word;
    unsigned letters = 0, wordsCompleted = 0;
    RunState state = RunState::Playing;
    std::span<const JumpPlatform> platforms;
    std::span<const JumpPickup> pickups;
    std::span<const JumpHazard> hazards;
    std::span<const JumpShot> shots;
    std::span<const JumpFeedback> feedback;
};

class FuseJump {
  public:
    static constexpr unsigned chargeCapacity = 5;
    static constexpr std::size_t sourceCapacity = 256;

    FuseJump(float width, float height, std::span<const JumpSource> sources = {},
             std::uint64_t seed = 1, std::string_view word = {});
    ~FuseJump();
    FuseJump(FuseJump &&) noexcept;
    FuseJump &operator=(FuseJump &&) noexcept;
    FuseJump(const FuseJump &) = delete;
    FuseJump &operator=(const FuseJump &) = delete;

    JumpScene scene() const;
    std::span<const JumpSource> sources() const;
    bool addSources(std::span<const JumpSource>);
    void forgetSources(std::span<const std::uint64_t>);
    void forgetWord();
    void start();
    void setMove(float horizontal);
    void fire();
    void boost();
    bool advance(double seconds);
    void reset();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace blast::games
