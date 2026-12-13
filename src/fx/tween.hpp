#pragma once
#include "../model.hpp"
#include <algorithm>
#include <cmath>
namespace blast::fx {
inline float cubicOut(float t) {
    t = 1 - std::clamp(t, 0.f, 1.f);
    return 1 - t * t * t;
}
inline float backOut(float t) {
    t = std::clamp(t, 0.f, 1.f) - 1;
    return 1 + 2.70158f * t * t * t + 1.70158f * t * t;
}
inline float bounceOut(float t) {
    t = std::clamp(t, 0.f, 1.f);
    if (t < 1 / 2.75f)
        return 7.5625f * t * t;
    if (t < 2 / 2.75f) {
        t -= 1.5f / 2.75f;
        return 7.5625f * t * t + .75f;
    }
    if (t < 2.5f / 2.75f) {
        t -= 2.25f / 2.75f;
        return 7.5625f * t * t + .9375f;
    }
    t -= 2.625f / 2.75f;
    return 7.5625f * t * t + .984375f;
}
inline float smooth(float t) {
    t = std::clamp(t, 0.f, 1.f);
    return t * t * (3 - 2 * t);
}
inline constexpr double outgoingArrivalWindow = .44;
struct ComposerHandoff {
    float progress = 1, spread = 1, opacity = 0;
    bool active = false;
};
inline ComposerHandoff composerHandoff(double age, FxLevel level, bool landingOnly) {
    const bool full = level == FxLevel::Full;
    const double travel = landingOnly ? 0 : full ? .16 : .12;
    const double landing = full ? .07 : .06;
    if (level == FxLevel::Off || !std::isfinite(age) || age < 0 || age >= travel + landing)
        return {};
    const float finish = float((age - travel) / landing);
    return {landingOnly ? 1.f : smooth(float(age / travel)), cubicOut(finish),
            1 - smooth(finish), true};
}
struct MessageEntrance {
    float x = 0, y = 0, reveal = 1, scale = 1;
    bool active = false;
};
// Independent native transforms and reveal clocks; a row stays live until both settle.
inline constexpr double incomingDuration = .28, sendRevealDuration = .45;
inline double messageMotionDuration(SendMotion motion) {
    switch (motion) {
    case SendMotion::Rise:
        return .38;
    case SendMotion::Pop:
        return .32;
    case SendMotion::Slide:
        return .55;
    case SendMotion::Flight:
    case SendMotion::IonBreach:
    case SendMotion::None:
        return 0;
    }
    return 0;
}
inline double messageIncomingDuration(float milliseconds) {
    return std::isfinite(milliseconds) ? std::clamp(double(milliseconds), 100., 2000.) / 1000.
                                       : incomingDuration;
}
inline float ionBreachProgress(double age, FxLevel level, float milliseconds) {
    if (level == FxLevel::Off || !std::isfinite(age) || age < 0)
        return 1;
    const double duration = messageIncomingDuration(milliseconds) *
                            (level == FxLevel::Full ? 1. : 180. / 280.);
    return std::min(1.f, float(age / duration));
}
inline MessageEntrance messageEntrance(double age, bool own, bool enabled,
                                       SendMotion motion = SendMotion::Flight,
                                       SendReveal reveal = SendReveal::None,
                                       SendMotion incomingMotion = SendMotion::Pop,
                                       SendReveal incomingReveal = SendReveal::None,
                                       float incomingDurationMs = float(incomingDuration * 1000)) {
    if (!enabled || !std::isfinite(age) || age < 0)
        return {};
    if (!own) {
        // Ion Breach owns a paint clock, not a row transform. Fade stays independent.
        motion = incomingMotion == SendMotion::Flight || incomingMotion == SendMotion::IonBreach
                     ? SendMotion::None
                     : incomingMotion;
        reveal = incomingReveal;
    }
    const double duration = own ? 0 : messageIncomingDuration(incomingDurationMs);
    const double motionDuration =
        motion == SendMotion::None ? 0 : (own ? messageMotionDuration(motion) : duration);
    const double revealDuration =
        reveal == SendReveal::None ? 0 : (own ? sendRevealDuration : duration);
    MessageEntrance result;
    result.active = age < std::max(motionDuration, revealDuration);
    if (age < revealDuration)
        result.reveal = static_cast<float>(age / revealDuration);
    if (age < motionDuration) {
        const float t = static_cast<float>(age / motionDuration);
        switch (motion) {
        case SendMotion::Rise:
            result.y = 18 * (1 - cubicOut(t));
            break;
        case SendMotion::Pop:
            result.scale = own ? .92f + .08f * backOut(t) : .94f + .06f * cubicOut(t);
            break;
        case SendMotion::Slide:
            result.x = 24 * (1 - smooth(t));
            break;
        case SendMotion::Flight:
        case SendMotion::IonBreach:
        case SendMotion::None:
            break;
        }
    }
    return result;
}
} // namespace blast::fx
