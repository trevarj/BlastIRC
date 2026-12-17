#pragma once
#include "../model.hpp"
#include <algorithm>
#include <cmath>
namespace blast::fx {
inline float cubicOut(float t) {
    t = 1 - std::clamp(t, 0.f, 1.f);
    return 1 - t * t * t;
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
struct SendAxis {
    float reach = 0, remaining = 0;
    float offset(float room, float scale) const {
        return std::min(reach * scale, std::max(room, 0.f)) * remaining;
    }
};
struct SendSettle {
    SendAxis x, y;
    float scale = 1, tint = 0;
    bool moving() const { return x.remaining > 0 || y.remaining > 0 || scale != 1; }
};
inline SendSettle sendSettle(double age, FxLevel level, SendMotion motion, SendReveal reveal) {
    if (level == FxLevel::Off || !std::isfinite(age) || age < 0)
        return {};
    const bool full = level == FxLevel::Full;
    const double duration = full ? .24 : .155;
    SendSettle settle;
    if (reveal == SendReveal::Fade)
        settle.tint = (full ? .15f : .10f) * (1 - smooth(float(age / duration)));
    if (age >= duration)
        return settle;
    const float t = float(age / duration);
    const float remaining = 1 - smooth(t);
    switch (motion) {
    case SendMotion::Flight:
        settle.x = {full ? 16.f : 11.f, 1 - smooth(t * 1.16f)};
        settle.y = {full ? 12.f : 9.f, remaining};
        break;
    case SendMotion::Rise:
        settle.y = {full ? 12.f : 8.f, remaining};
        break;
    case SendMotion::Pop:
        settle.scale = 1 - (full ? .04f : .025f) * (1 - cubicOut(t));
        break;
    case SendMotion::Slide:
        settle.x = {full ? 17.f : 12.f, remaining};
        break;
    case SendMotion::None:
    case SendMotion::IonBreach:
        break;
    }
    return settle;
}
struct MessageEntrance {
    float x = 0, y = 0, reveal = 1, scale = 1;
    bool active = false;
};
inline constexpr double incomingDuration = .28;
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
inline MessageEntrance incomingEntrance(double age, bool enabled,
                                        SendMotion motion = SendMotion::Pop,
                                        SendReveal reveal = SendReveal::None,
                                        float durationMs = float(incomingDuration * 1000)) {
    if (!enabled || !std::isfinite(age) || age < 0)
        return {};
    // Ion Breach owns a paint clock, not a row transform. Fade stays independent.
    if (motion == SendMotion::Flight || motion == SendMotion::IonBreach)
        motion = SendMotion::None;
    const double duration = messageIncomingDuration(durationMs);
    const double motionDuration = motion == SendMotion::None ? 0 : duration;
    const double revealDuration = reveal == SendReveal::None ? 0 : duration;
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
            result.scale = .94f + .06f * cubicOut(t);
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
