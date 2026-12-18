#pragma once

#include "chat_games.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace blast::games {

enum class Species { Fish, Predator, Crab, Hermit, Turtle };
enum class SceneryKind { Plant, Coral, Driftwood, Rock };
enum class AquariumEventKind { Feed, Predation };

struct AquariumAnimal {
    std::uint64_t id = 0;
    Species species = Species::Fish;
    Rect bounds;
    Point velocity;
    float growth = 1, hunger = 0, phase = 0;
    bool facingRight = true;
};
struct AnimalProbe {
    std::uint64_t id = 0;
    Species species = Species::Fish;
    float hunger = 0, growth = 1;
};
struct AquariumScenery {
    std::uint64_t id = 0;
    SceneryKind kind = SceneryKind::Plant;
    Rect bounds;
    Point velocity{};
    bool falling = false;
};
struct AquariumFood {
    std::uint64_t id = 0;
    Rect bounds;
};
struct AquariumEvent {
    AquariumEventKind kind = AquariumEventKind::Feed;
    Point position;
    float age = 0;
};
enum class PumpStatus {
    Incomplete,
    Off,
    Running,
    IntakeDry,
    IntakeBlocked,
    OutletBlocked,
    SameCell
};
struct AquariumPump {
    std::optional<Point> inlet, outlet;
    bool enabled = false, filterDye = false;
    unsigned rate = 2;
    PumpStatus status = PumpStatus::Incomplete;
};
struct AquariumAirStone {
    std::uint64_t id = 0;
    Point position{};
    bool enabled = true;
};
struct AquariumBubble {
    Point position{};
    float radius = 0;
};
struct AquariumWake {
    Point position{}, direction{};
    float radius = 0, age = 0;
};

struct AquariumScene {
    std::span<const AquariumAnimal> animals;
    std::span<const AquariumScenery> scenery;
    std::span<const AquariumFood> food;
    std::span<const AquariumEvent> events;
    std::uint64_t dragging = 0;
    AquariumPump pump;
    std::span<const AquariumAirStone> airStones;
    std::span<const AquariumBubble> bubbles;
    std::span<const AquariumWake> wakes;
};

class Aquarium {
  public:
    static constexpr std::size_t animalCapacity = 48, sceneryCapacity = 48, foodCapacity = 64,
                                 airStoneCapacity = 8, bubbleCapacity = 128;
    Aquarium(float width, float height, std::uint64_t seed = 1, float cellSize = 4,
             std::span<const GlassfallFixture> fixtures = {});
    ~Aquarium();
    Aquarium(Aquarium &&) noexcept;
    Aquarium &operator=(Aquarium &&) noexcept;
    Aquarium(const Aquarium &) = delete;
    Aquarium &operator=(const Aquarium &) = delete;

    Glassfall &materials();
    const Glassfall &materials() const;
    AquariumScene scene() const;
    std::size_t pour(Point from, Point to, float radius);
    std::size_t drain(Point from, Point to, float radius);
    void paint(Point from, Point to, float radius, Material material, bool erase = false);
    bool setIntake(Point at);
    bool setOutlet(Point at);
    void togglePump();
    void reversePump();
    void clearPump();
    void cyclePumpRate();
    void togglePumpFilter();
    WaterProbe inspect(Point at) const;
    std::optional<AnimalProbe> animalAt(Point at) const;
    bool addAirStone(Point at);
    bool toggleAirStone(Point at);
    bool removeAirStone(Point at);
    void dye(Point from, Point to, float radius, bool erase = false);
    bool addAnimal(Species species, Point center);
    bool addScenery(SceneryKind kind, Point center);
    bool feed(Point center);
    bool beginGrab(Point at);
    void dragGrab(Point to);
    bool endGrab();
    void cancelGrab();
    bool frozen() const;
    void setFrozen(bool frozen);
    bool stepOnce();
    bool advance(double seconds);
    bool active() const;
    void clear();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace blast::games
