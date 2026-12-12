#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <core/application_identity.h>
#include <memory>
#include <optional>
#include <render/scene/input_area.h>
#include <render/scene/rect_node.h>
#include <ui/controls/button.h>
#include <ui/controls/glyph.h>
#include <ui/controls/label.h>
#include <ui/palette.h>
#include <ui/style.h>

namespace {
const RoundedRectStyle &background(const Button &button) {
    const auto *rect = dynamic_cast<const RectNode *>(button.children().front().get());
    assert(rect);
    return rect->style();
}
void assertSurface(const Button &button, float alpha) {
    assert(std::abs(background(button).fill.a - alpha) < 1e-5f);
    assert(button.foregroundColor().a == 1.f);
}
void buttonSurfaces() {
    const auto original = palette;
    for (const float alpha : std::array{1.f, .4f}) {
        auto colors = original;
        colors.surface.a = colors.surfaceContainer.a = colors.surfaceContainerHigh.a =
            colors.surfaceContainerHighest.a = alpha;
        colors.hover.a = alpha;
        colors.primary.a = colors.secondary.a = colors.error.a = 1.f;
        colors.onSurface.a = colors.onPrimary.a = colors.onSecondary.a = colors.onError.a =
            colors.onHover.a = 1.f;
        setPalette(colors);
        for (const auto variant :
             std::array{ButtonVariant::Default, ButtonVariant::Primary, ButtonVariant::Secondary,
                        ButtonVariant::Destructive, ButtonVariant::Outline, ButtonVariant::Ghost,
                        ButtonVariant::Tab, ButtonVariant::TabActive}) {
            Button button;
            button.setVariant(variant);
            assertSurface(button, variant == ButtonVariant::Ghost || variant == ButtonVariant::Tab
                                      ? 0.f
                                      : alpha);
            button.setHoveredVisual(true);
            assertSurface(button, alpha);
            button.setPressedVisual(true);
            assertSurface(button, alpha);
            button.setPressedVisual(false);
            button.setHoveredVisual(false);
            button.setSelected(true);
            assertSurface(button, alpha);
            button.setSelected(false);
            if (variant == ButtonVariant::Tab || variant == ButtonVariant::TabActive) {
                button.setKeyboardFocusHint(true);
                assertSurface(button, alpha);
            }
            button.setSurfaceOpacity(.5f);
            button.setPressedVisual(true);
            assertSurface(button, alpha * .5f);
            button.setPressedVisual(false);
            button.setKeyboardFocusHint(false);
            button.setHoveredVisual(true);
            assertSurface(button, alpha * .5f);
            button.setHoveredVisual(false);
            if (variant != ButtonVariant::Ghost && variant != ButtonVariant::Tab)
                assertSurface(button, alpha * .5f);
            button.setSurfaceOpacity(1.f);
            button.setEnabled(false);
            const float disabled = variant == ButtonVariant::Ghost || variant == ButtonVariant::Tab
                                       ? 0.f
                                       : alpha * .55f;
            assert(std::abs(background(button).fill.a - disabled) < 1e-5f);
        }
    }
    setPalette(original);
}

float contrast(Color foreground, Color fill, Color backdrop) {
    const float bg = relativeLuminance(lerpColor(backdrop, fill, fill.a));
    const float fg = relativeLuminance(foreground);
    return (std::max(fg, bg) + .05f) / (std::min(fg, bg) + .05f);
}

void buttonContrast() {
    const auto original = palette;
    const bool borders = Style::buttonBordersEnabled();
    Style::setButtonBordersEnabled(false);
    for (const bool light : {false, true}) {
        auto colors = original;
        colors.surface = light ? hex("#f8f6f2") : hex("#121316");
        colors.surfaceContainer = light ? hex("#efede9") : hex("#202127");
        colors.surfaceContainerHigh = light ? hex("#e8e5e0") : hex("#292b33");
        colors.surfaceContainerHighest = light ? hex("#dfdcd7") : hex("#33353e");
        colors.onSurface = light ? hex("#242329") : hex("#e5e3e7");
        colors.hover = colors.onSurface;
        colors.onHover = colors.surface;
        colors.primary = light ? hex("#283987") : hex("#c1cfff");
        colors.error = light ? hex("#922120") : hex("#ffc2bf");
        colors.onPrimary = colors.onError = colors.surface;
        setPalette(colors);

        for (const auto variant : {ButtonVariant::Default, ButtonVariant::Ghost}) {
            Button button;
            button.setVariant(variant);
            const auto normal = background(button).fill;
            assert(button.foregroundColor() == colors.onSurface);
            button.setHoveredVisual(true);
            const auto hover = background(button).fill;
            assert(button.foregroundColor() == colors.onSurface);
            button.setPressedVisual(true);
            const auto pressed = background(button).fill;
            assert(button.foregroundColor() == colors.onSurface);
            assert(normal != hover && hover != pressed);
            for (const float t : {0.f, .25f, .5f, .75f, 1.f}) {
                assert(contrast(colors.onSurface, lerpColor(normal, hover, t), colors.surface) >=
                       4.5f);
                assert(contrast(colors.onSurface, lerpColor(hover, pressed, t), colors.surface) >=
                       4.5f);
            }

            button.setPressedVisual(false);
            button.setHoveredVisual(false);
            button.setKeyboardFocusHint(true);
            assert(background(button).fill == normal &&
                   button.foregroundColor() == colors.onSurface);
            assert(background(button).borderWidth >= Style::focusRingWidth);
            assert(contrast(background(button).border, normal, colors.surface) >= 3.f);
            button.setKeyboardFocusHint(false);
            assert(background(button).borderWidth == 0.f);
        }

        for (const auto variant : {ButtonVariant::Primary, ButtonVariant::Destructive}) {
            Button button;
            button.setVariant(variant);
            button.setPressedVisual(true);
            assert(background(button).fill ==
                   (variant == ButtonVariant::Primary ? colors.primary : colors.error));
            assert(button.foregroundColor() == colors.surface);
            assert(contrast(button.foregroundColor(), background(button).fill, colors.surface) >=
                   4.5f);
        }

        Button custom;
        custom.setVariant(ButtonVariant::Ghost);
        auto colorsOverride = Button::defaultPalette(ButtonVariant::Ghost);
        colorsOverride.hover.bg = colorSpecFromRole(ColorRole::Hover);
        colorsOverride.hover.label = colorSpecFromRole(ColorRole::OnHover);
        custom.setCustomPalette(colorsOverride);
        custom.setHoveredVisual(true);
        assert(background(custom).fill == colors.hover &&
               custom.foregroundColor() == colors.onHover);
    }
    Style::setButtonBordersEnabled(borders);
    setPalette(original);
}

void buttonChildOrder() {
    for (const bool glyphFirst : {false, true}) {
        Button button;
        if (glyphFirst)
            button.setGlyph("check");
        button.setText("Apply");
        if (!glyphFirst)
            button.setGlyph("check");
        button.setBadge("2");
        const auto &children = button.children();
        assert(std::ranges::is_sorted(children, {},
                                      [](const auto &child) { return child->zIndex(); }));
        assert(dynamic_cast<RectNode *>(children.front().get()));
        assert(children[1].get() == button.glyph() && children[2].get() == button.label());
        assert(children.back().get() == button.inputArea());

        button.setOnClick([] {});
        button.setSize(60.f, 30.f);
        button.updateInputArea();
        auto overlay = std::make_unique<InputArea>();
        overlay->setFrameSize(20.f, 20.f);
        auto *overlayArea = button.addChild(std::move(overlay));
        assert(Node::hitTest(&button, 10.f, 10.f) == button.inputArea());
        overlayArea->setZIndex(button.inputArea()->zIndex());
        assert(Node::hitTest(&button, 10.f, 10.f) == overlayArea);
    }
}
} // namespace

int main() {
    setApplicationIdentity({.name = "blastirc", .envPrefix = "BLASTIRC"});
    Style::setCornerRadiusScale(1.f);
    Style::setRectangleCornerRadius(std::nullopt);
    constexpr std::array localScales{1.f, 14.f / 13.f};
    for (const float localScale : localScales) {
        assert(Style::scaledRadiusMd(localScale) == Style::radiusMd * localScale);
        assert(Style::scaledRadiusLg(localScale) == Style::radiusLg * localScale);
        assert(Style::scaledRadiusXl(localScale) == Style::radiusXl * localScale);
    }
    for (const float zoom : std::array{.7f, 1.f, 2.f}) {
        const float radius = Style::radiusMd * zoom;
        Style::setRectangleCornerRadius(radius);
        for (const float localScale : localScales) {
            assert(Style::scaledRadiusMd(localScale) == radius);
            assert(Style::scaledRadiusLg(localScale) == radius);
            assert(Style::scaledRadiusXl(localScale) == radius);
            // Semantic progress caps and explicit full/zero geometry stay independent.
            assert(Style::scaledRadiusSm(localScale) == Style::radiusSm * localScale);
            assert(Style::scaledRadius(0.f, localScale) == 0.f);
            constexpr float fullRadius = 1000.f;
            assert(Style::scaledRadius(fullRadius, localScale) == fullRadius * localScale);
        }
    }
    Style::setRectangleCornerRadius(std::nullopt);
    buttonSurfaces();
    buttonContrast();
    buttonChildOrder();
}
