#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace blast::games {

// Coordinates are game-local logical pixels, with the origin at the upper left.
struct Point {
    float x = 0, y = 0;
};
struct Rect {
    float x = 0, y = 0, width = 0, height = 0;
};
struct Pixel {
    std::uint8_t r = 0, g = 0, b = 0, a = 0;
};
enum class WaterState { OutOfBounds, Solid, Dry, Wet };
struct WaterProbe {
    WaterState state = WaterState::OutOfBounds;
    float depth = 0;
    Point velocity{};
};
enum class Material : std::uint8_t {
    Sand = 1,
    Water,
    Fire,
    Wood,
    Stone,
    Oil,
    Ice,
    Steam,
    Lava,
    TNT
};

// The host supplies already-shaped visible words. Grapheme rectangles are in the
// same coordinate system; byte offsets are into text, not the original IRC data.
struct Grapheme {
    Rect bounds;
    std::size_t begin = 0, end = 0;
};
struct Word {
    std::uint64_t message = 0;
    std::string text;
    std::vector<Grapheme> graphemes;
    std::uint64_t id = 0; // Stable within message; distinct for each word.
};

enum class GlassfallSubstrate : std::uint8_t { Paper, Photo, Card };
struct GlassfallFixture {
    Rect bounds;
    std::uint64_t id;
    GlassfallSubstrate substrate;
};
struct GlassfallFixtureState {
    std::uint64_t id;
    std::uint8_t integrity = 255;
    bool burning = false, destroyed = false;
};

class Glassfall {
  public:
    Glassfall(float width, float height, std::span<const GlassfallFixture> fixtures,
              float cellSize = 3);
    ~Glassfall();
    Glassfall(Glassfall &&) noexcept;
    Glassfall &operator=(Glassfall &&) noexcept;
    Glassfall(const Glassfall &) = delete;
    Glassfall &operator=(const Glassfall &) = delete;

    // Row-major RGBA: R is Material, G is age/phase or Water dye, B is scratch; alpha zero is
    // empty. Chat obstacles are separate.
    int columns() const;
    int rows() const;
    float cellWidth() const;
    float cellHeight() const;
    std::span<const Pixel> pixels() const;
    // R/G velocity, B depth (255 for dry solids); A is vertical offset, or 0 for an optically
    // submerged prop.
    std::span<const Pixel> flow() const;
    std::span<const GlassfallFixtureState> fixtures() const;
    bool obstacle(int column, int row) const;
    // A stroke interpolates both endpoints; erase removes loose material.
    void stroke(Point from, Point to, float radius, Material material, bool erase = false);
    std::size_t pour(Point from, Point to, float radius, Material material);
    std::size_t drain(Point from, Point to, float radius, Material material);
    std::optional<Material> materialAt(Point at) const;
    WaterProbe inspect(Point at) const;
    bool transferWater(Point from, Point to, Point impulse, bool filterDye);
    void dye(Point from, Point to, float radius, bool erase = false);
    bool moveMaterial(Point from, Point to, float radius);
    void enableFluidDynamics();
    void disturb(Point at, Point impulse, float radius);
    bool setPropObstacle(std::uint64_t id, Rect bounds);
    void clear();
    // Fixed 30 Hz; returns true when pixels changed. While active() is false the
    // host can stop requesting frames until input changes the simulation.
    bool advance(double seconds);
    bool active() const;
    // Dirty bounds are grid-cell coordinates, empty when no upload is needed.
    Rect takeDirty();
    Rect takeFlowDirty();

  private:
    enum class Brush { Paint, Erase, Pour, Drain };
    std::size_t paint(Point from, Point to, float radius, Material material, Brush mode);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

enum class PickupKind { Fuel, Jump, Shield, FuelCore, ShieldCore, ScrapCore };
enum class HazardKind { Bomb, Mite };
enum class RunState { Playing, Dead, Won };
enum class SupportKind { None, Preview, Avatar, Author, Clock, Reaction, Quote, Separator, Bubble };
struct TerrainCell {
    Rect bounds;
    std::uint64_t message = 0;
    std::size_t word = 0, grapheme = 0;
    bool solid = true, moving = false, scaffold = false, support = false;
    SupportKind supportKind = SupportKind::None;
    std::uint64_t supportId = 0;
    bool rewarded = false;
};
struct SceneSupport {
    Rect bounds;
    std::uint64_t id = 0;
    SupportKind kind = SupportKind::Preview;
};
struct AvatarTarget {
    Rect bounds;
    std::uint64_t id = 0;
};
struct AvatarState {
    Rect bounds;
    std::uint64_t id = 0;
    int health = 3;
    float flash = 0;
    bool moving = false;
};
struct Pickup {
    Rect bounds;
    PickupKind kind = PickupKind::Fuel;
    Point velocity{};
    bool gravity = false;
};
struct Hazard {
    Rect bounds;
    HazardKind kind = HazardKind::Bomb;
    float phase = 0;
};
struct Projectile {
    Point position;
};
enum class FeedbackKind { Spark, ArmorDry, AvatarHit, Landing, Reward };
struct Feedback {
    Point position;
    float age = 0;
    FeedbackKind kind = FeedbackKind::Spark;
    SupportKind supportKind = SupportKind::None;
};
enum class ReclaimResult { Missing, InUse, Recovered };
struct ScaffoldTarget {
    Rect bounds;
    bool reclaimable = false;
};
struct ClimbProgress {
    double elapsedSeconds = 0;
    std::optional<double> bestSeconds;
    bool started = false, ranked = true, newBest = false;
    bool usedThrust = false, usedScaffold = false;
    bool noThrustMedal = false, noScaffoldMedal = false;
    bool bestNoThrustMedal = false, bestNoScaffoldMedal = false;
};
struct ClimbScene {
    Rect player, goal;
    std::span<const TerrainCell> terrain;
    std::span<const Pickup> pickups;
    std::span<const Hazard> hazards;
    std::span<const Projectile> projectiles;
    std::span<const Feedback> feedback;
    int fuel = 0, shields = 0;
    RunState state = RunState::Playing;
    Point velocity;
    bool grounded = false;
    bool thrusting = false;
    std::span<const AvatarState> avatars{};
    int scrap = 0;
    ClimbProgress progress{};
};

class FuseClimb {
  public:
    static constexpr int fuelCapacity = 480, scrapCapacity = 128, shieldCapacity = 3;
    FuseClimb(float width, float height, std::span<const Word> words, std::uint64_t seed = 1,
              std::span<const AvatarTarget> avatars = {},
              std::span<const SceneSupport> supports = {});
    ~FuseClimb();
    FuseClimb(FuseClimb &&) noexcept;
    FuseClimb &operator=(FuseClimb &&) noexcept;
    FuseClimb(const FuseClimb &) = delete;
    FuseClimb &operator=(const FuseClimb &) = delete;

    ClimbScene scene() const;
    void setMove(float horizontal); // -1 left, 0 stop, +1 right
    void setThrust(bool held);
    void jump();             // one edge-triggered jump request
    void fire(Point target); // local aim point; host may supply keyboard aim
    // Host passes only genuine live arrivals, never replay. The (message,id)
    // pair must identify one word; duplicate words and over-cap additions fail.
    std::optional<Rect> scaffoldPreview(Point target) const;
    bool buildScaffold(Point target);
    std::optional<ScaffoldTarget> scaffoldAt(Point target) const;
    ReclaimResult reclaimScaffold(Point target);
    bool addLiveWords(std::span<const Word> words, std::span<const AvatarTarget> avatars = {},
                      std::span<const SceneSupport> supports = {}, bool animate = true);
    // Fixed 60 Hz. Host pauses by not calling advance(); no elapsed catch-up.
    bool advance(double seconds);
    void reset();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace blast::games
