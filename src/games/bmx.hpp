#pragma once

#include <array>
#include <optional>

namespace blast::games {

enum class BmxControl { Pedal, Brake, Left, Right, Trick };
enum class BmxPhase { Ride, Air, Bail, Finished };
enum class BmxLanding { None, Clean, Sketchy, Bail };

struct BmxGround {
    double y, slope;
};

struct BmxScene {
    BmxPhase phase = BmxPhase::Ride;
    BmxLanding landing = BmxLanding::None;
    unsigned score = 0, best = 0, combo = 0, pending = 0, lastAward = 0;
    unsigned flips = 0, frontFlips = 0, wheeliePoints = 0;
    bool rearContact = true, frontContact = true;
    bool trick = false, landingReady = false;
    bool releaseWindow = false, wheelie = false, pedaling = false;
    unsigned flow = 0;
    float weight = 0;
    double x = 0, y = 0;
    float vx = 0, vy = 0, speed = 0, height = 0, angle = 0, angularVelocity = 0;
    float elapsed = 0, resultTime = 0, airTime = 0, trickTime = 0, wheelAngle = 0;
};

class Bmx {
  public:
    static constexpr double wheelBase = 1.06, wheelRadius = .27;
    static constexpr double finishX = 518;
    static constexpr unsigned maxFlow = 4;
    static constexpr float leanReach = .32f, leanDrop = .10f;
    Bmx();
    static BmxGround ground(double x);
    static BmxGround wheelGround(double x);
    const BmxScene &scene() const { return state_; }
    void set(BmxControl control, bool down);
    void clearInput();
    void reset();
    bool advance(double seconds);

  private:
    struct Knot {
        double x, y, slope;
    };
    struct Surface {
        double y, slope, bend;
    };
    BmxScene state_;
    std::array<bool, static_cast<unsigned>(BmxControl::Trick) + 1> held_{};
    double accumulator_ = 0;
    std::optional<float> spot_;
    float manualTime_ = 0, wheelSpeed_ = 0;
    bool spinning_ = false, rearCleared_ = true;
    static Surface interpolate(const Knot &a, const Knot &b, double x);
    static Surface surface(double x);
    bool held(BmxControl control) const;
    void ride();
    void fly();
    void settle(BmxLanding landing);
    void bail(double slope);
    void place();
};

} // namespace blast::games
