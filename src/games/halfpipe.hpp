#pragma once

#include <array>

namespace blast::games {

enum class HalfpipeControl { Down, Left, Right, Up, GuideLeft, GuideRight };
enum class HalfpipePhase { Carve, Air, Bail, Ceiling };
enum class HalfpipeLanding { None, Clean, Sketchy, Bail };
enum class HalfpipePop { None, Missed, Low, High, Perfect, Rocket };
enum class HalfpipePower { None, Lift, Surge, Focus };

struct HalfpipePickup {
    HalfpipePower kind;
    float x, y, radius;
    bool available;
};

struct HalfpipeScene {
    HalfpipePhase phase = HalfpipePhase::Carve;
    HalfpipeLanding landing = HalfpipeLanding::None;
    HalfpipePop pop = HalfpipePop::None;
    std::array<HalfpipePickup, 3> pickups{{
        {HalfpipePower::Lift, 8.15f, 12.4f, .52f, true},
        {HalfpipePower::Surge, 6.05f, 13.15f, .52f, true},
        {HalfpipePower::Focus, -7.25f, 13.35f, .52f, true},
    }};
    HalfpipePower power = HalfpipePower::None;
    float powerTime = 0, charge = 0, timing = 0;
    bool sweetSpot = false;
    unsigned score = 0, best = 0, combo = 0, pending = 0, lastAward = 0, flips = 0, spins = 0;
    bool loading = false, loaded = false, grabbing = false, extending = false;
    unsigned rocketTricks = 0;
    bool landingReady = false, popWindow = false, rocketFlight = false;
    bool lowGravity = false, guiding = false, crossed = false;
    float x = 0, y = 0, slope = 0, angle = 0, yaw = 0, speed = 0, height = 0;
    float elapsed = 0, resultTime = 0, airTime = 0, grabTime = 0;
    float flipProgress = 0, spinProgress = 0;
    float landingX = 0, landingY = 0, landingAngle = 0;
    int direction = 1, steering = 0;
};

struct HalfpipeAtlas {
    static constexpr int atlasWidth = 2048, atlasHeight = 1024;
    static constexpr int panorama = 280, floorY = 244, pixelsPerMetre = 32;
    static constexpr int cell = 128, firstRow = 320, contact = 105, views = 16;
    static constexpr int steeringRow = 4, edgeCell = 4, driftCell = 5, lowGCell = 6;
};

struct HalfpipeProjection {
    float scale = 0, floor = 0, transcriptReach = 0;
    static HalfpipeProjection fit(float width, float dockHeight, float transcriptReach);
    float unit() const { return scale * HalfpipeAtlas::pixelsPerMetre; }
    float ceiling() const { return scale > 0 ? floor / unit() : 0; }
};

struct HalfpipeRider {
    static constexpr float scale = .62f;
    int row, column;
    float dx, dy;
    float topReach(float angle) const;
};

HalfpipeRider halfpipeRider(const HalfpipeScene &scene);

class Halfpipe {
  public:
    static constexpr float width = 21, wallHeight = 6.7f, radius = 5.5f;
    static constexpr float earthGravity = 9.81f;
    static constexpr float rocketAirHeight = 12.4f, lowGravityHeight = 5.6f, grabMinimum = .2f;
    static constexpr float ceilingReleaseHeight = 5.65f, ceilingResetDelay = .72f;
    static constexpr unsigned rocketCost = 3;

    Halfpipe();
    const HalfpipeScene &scene() const { return state_; }
    void setCeiling(float height) { ceiling_ = height; }
    bool pickupFits(const HalfpipePickup &pickup) const {
        return ceiling_ <= 0 || pickup.y + pickup.radius <= ceiling_;
    }
    bool landingGuideVisible() const {
        return state_.phase == HalfpipePhase::Air && !state_.guiding && !steered_;
    }
    bool ceilingShotReady() const;
    void set(HalfpipeControl control, bool down);
    void clearInput();
    bool advance(double seconds);
    void reset();

  private:
    HalfpipeScene state_;
    std::array<bool, 6> held_{};
    double accumulator_ = 0;
    float distance_ = 0, speed_ = 0, popTime_ = 0, ceiling_ = 0;
    float compression_ = 0, extension_ = 0;
    HalfpipePop queuedPop_ = HalfpipePop::None;
    struct Flight {
        float time, x, y, vx, vy;
    };
    Flight flight_{};
    float returnTime_ = 0, landingImpact_ = 0;
    bool steered_ = false;
    float flip_ = 0, flipRate_ = 0, spinRate_ = 0, grabHold_ = 0;
    float bank_ = 0, bankRate_ = 0;
    bool held(HalfpipeControl control) const;
    Flight flightStep(Flight point, float seconds, int steer) const;
    static bool hitsSnow(const Flight &point);
    Flight findContact(Flight from, int steer) const;
    void markContact(const Flight &point);
    void predictContact();
    void collect(float previousX, float previousY);
    void ride();
    void fly();
    void touchDown(float along, float turnError, float rate);
};

} // namespace blast::games
