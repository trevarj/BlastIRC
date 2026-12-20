#include "presentation.hpp"
#include "../model.hpp"
#include "../theme/theme.hpp"
#include <algorithm>
#include <cmath>
#include <render/animation/animation_manager.h>
#include <render/core/renderer.h>
#include <render/scene/node.h>

namespace blast {
const PresentationMetrics &presentationMetrics() {
    static constexpr PresentationMetrics metrics{15, 16, 8, 22, 10, 4, .80f, 32, false};
    return metrics;
}
void showConversationAffordance(Node &node, bool visible, const Settings &settings) {
    const bool opening = visible && !node.visible();
    node.setVisible(visible);
    auto *animations = node.animationManager();
    if (!visible || settings.reducedMotion || settings.fx == FxLevel::Off || !animations) {
        if (animations)
            animations->cancelForOwner(&node);
        node.setOpacity(1);
    } else if (opening) {
        node.setOpacity(.6f);
        animations->animate(
            .6f, 1, 150, Easing::EaseOutCubic,
            [target = &node](float opacity) { target->setOpacity(opacity); }, {}, &node);
    }
}
std::uint32_t minimumWindowHeight(Renderer &renderer) {
    // Measure growth over each role's own default so either default keeps the 480px floor.
    static const TextFont defaultUi{.family = defaultUiFamily, .features = {}};
    static const TextFont defaultMessage{.family = defaultMessageFamily, .features = {}};
    const float baseSize = presentationMetrics().fontSize;
    const float scale = themeScale();
    const float uiGrowth = renderer.fontRowExtent(baseSize * scale, themeUiFont()) /
                           renderer.fontRowExtent(baseSize, defaultUi);
    const float messageGrowth =
        renderer.fontRowExtent(baseSize * themeMessageScale(), themeMessageFont()) /
        renderer.fontRowExtent(baseSize, defaultMessage);
    const float magnification = std::max({1.f, scale, uiGrowth, messageGrowth});
    return static_cast<std::uint32_t>(std::ceil(480.f * magnification));
}
float typingIndicatorHeight(Renderer &renderer, float scale, float messageSize) {
    return std::max(32 * scale,
                    renderer.fontRowExtent(messageSize, themeMessageFont()) + 7 * scale) +
           8 * scale;
}
MessageLayout messageLayout(const Settings &settings, const Buffer &buffer) {
    if (buffer.kind != "channel" && buffer.kind != "query")
        return MessageLayout::Irc;
    const auto found = settings.messageLayouts.find(buffer.id);
    return found == settings.messageLayouts.end() ? defaultMessageLayout(settings, buffer)
                                                  : found->second;
}
bool messageBubbles(const Settings &settings, const Buffer &buffer) {
    return messageLayout(settings, buffer) == MessageLayout::Bubbles;
}
float messageTextSize(const Settings &settings, const Buffer &buffer) {
    const float scale =
        std::isfinite(settings.messageScale) ? std::clamp(settings.messageScale, .7f, 2.f) : 1.f;
    const float baseSize = messageLayout(settings, buffer) == MessageLayout::Irc
                               ? presentationMetrics().fontSize
                               : 16.f;
    return baseSize * scale;
}
std::string transferByteCount(std::uint64_t bytes) {
    if (bytes < 1024)
        return std::to_string(bytes) + " B";
    const auto unit = bytes < 1024 * 1024 ? 1024 : 1024 * 1024;
    const auto tenths = bytes / unit * 10 + (bytes % unit * 10 + unit / 2) / unit;
    return std::to_string(tenths / 10) + (tenths % 10 ? "." + std::to_string(tenths % 10) : "") +
           (unit == 1024 ? " KiB" : " MiB");
}
} // namespace blast
