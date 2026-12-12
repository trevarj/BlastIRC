#include "sidebar.hpp"
#include "../irc/protocol.hpp"
#include "../model.hpp"
#include "../render/graphics.hpp"
#include "../theme/theme.hpp"
#include "channel_avatar.hpp"
#include "dialogs.hpp"
#include "foundry_avatar.hpp"
#include "logic.hpp"
#include "transcript.hpp"
#include "ui.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <core/input/key_symbols.h>
#include <core/timer_manager.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <map>
#include <render/scene/input_area.h>
#include <render/scene/rect_node.h>
#include <span>
#include <ui/controls/button.h>
#include <ui/controls/flex.h>
#include <ui/controls/glyph.h>
#include <ui/controls/image.h>
#include <ui/controls/input.h>
#include <ui/controls/label.h>
#include <ui/controls/scroll_view.h>
#include <ui/controls/select.h>
#include <ui/controls/select_popup_context.h>
#include <ui/controls/virtual_list_view.h>
#include <ui/style.h>
#include <utility>
#include <vector>

namespace blast {
namespace {
constexpr float railPadding = 6;
constexpr float avatarRowExtra = 12;
} // namespace
LayoutRect serverAvatarBox(float railWidth, float scale) {
    const float itemWidth = std::max(0.f, railWidth - 2 * railPadding * scale);
    const float itemHeight = itemWidth + avatarRowExtra * scale;
    const float extent = std::max(0.f, std::min(itemWidth - 8 * scale, itemHeight - 32 * scale));
    return {(railWidth - extent) / 2, 2 * railPadding * scale, extent, extent};
}
namespace {

template <class T, class... Args> T *child(Node &parent, Args &&...args) {
    auto node = std::make_unique<T>(std::forward<Args>(args)...);
    auto *result = node.get();
    parent.addChild(std::move(node));
    return result;
}

std::string countBadge(int unread, int mentions, int cap) {
    const int count = mentions ? mentions : unread;
    if (count <= 0)
        return {};
    return (mentions ? "@" : "") +
           (cap > 0 && count > cap ? std::to_string(cap) + "+" : std::to_string(count));
}

void labelFont(Label &label, float size, bool emphasized = false) {
    const auto &font = themeUiFont();
    if (label.font().family != font.family)
        label.setFontFamily(font.family);
    const auto weight = emphasized ? FontWeight::SemiBold : font.weight;
    if (label.font().weight != weight)
        label.setFontWeight(weight);
    if (label.font().features != font.features)
        label.setFontFeatures(font.features);
    label.setFontSize(size);
}

bool menuKey(const InputArea::KeyData &key) {
    return key.sym == XKB_KEY_Menu || (key.sym == XKB_KEY_F10 && (key.modifiers & KeyMod::Shift));
}

struct SidebarReorder {
    std::function<void(int)> step;
    std::function<void(const InputArea::PointerData &)> drop;
    std::optional<float> startY;
    bool enabled = false, dragged = false;

    void press(const InputArea::PointerData &event) {
        if (event.button != BTN_LEFT)
            return;
        if (event.pressed) {
            dragged = false;
            if (enabled && drop)
                startY = event.sceneY;
        } else if (startY) {
            dragged = std::abs(event.sceneY - *startY) >= 6;
            startY.reset();
            if (dragged && enabled && drop)
                drop(event);
        }
    }

    bool key(const InputArea::KeyData &key) const {
        if (!enabled || !step || key.modifiers != (KeyMod::Alt | KeyMod::Shift) ||
            (key.sym != XKB_KEY_Up && key.sym != XKB_KEY_Down))
            return false;
        step(key.sym == XKB_KEY_Up ? -1 : 1);
        return true;
    }
};

template <class T, class Eligible, class Move>
void stepSidebarRow(const std::vector<T *> &rows, const T &source, int step,
                    Eligible eligible, Move move) {
    const auto found = std::ranges::find(rows, &source);
    if (found == rows.end())
        return;
    if (step < 0) {
        for (auto it = std::make_reverse_iterator(found); it != rows.rend(); ++it)
            if (eligible(**it)) {
                move(**it, false);
                break;
            }
    } else {
        for (auto it = found + 1; it != rows.end(); ++it)
            if (eligible(**it)) {
                move(**it, true);
                break;
            }
    }
}

template <class T, class Eligible, class Move>
void dropSidebarRow(const std::vector<T *> &rows, const ScrollView &scroll,
                    const InputArea::PointerData &event, Eligible eligible, Move move) {
    if (!scroll.containsScenePoint(event.sceneX, event.sceneY))
        return;
    for (auto *row : rows) {
        if (!eligible(*row) || !row->containsScenePoint(event.sceneX, event.sceneY))
            continue;
        float x, y;
        if (Node::mapFromScene(row, event.sceneX, event.sceneY, x, y))
            move(*row, y >= row->height() / 2);
        return;
    }
}

void expandedInteraction(Node &node, bool eligible, const std::function<void(Node &)> &retire) {
    if (!eligible && node.hitTestVisible() && retire)
        retire(node);
    node.setHitTestVisible(eligible);
    node.setExcludeSubtreeFromTabOrder(!eligible || !node.visible());
}

// Retained text rows keep their keys, callbacks and text storage across model updates.
class Row final : public InputArea {
  public:
    explicit Row(std::string_view iconName = {}, bool withAvatar = false) {
        setFocusable(true);
        setRetainsFocusOnPointerRelease(true);
        setAcceptedButtons(buttonMask({BTN_LEFT, BTN_RIGHT}));
        setClipChildren(true);
        setPaintContained(true);
        background = child<RectNode>(*this);
        background->setHitTestVisible(false);
        if (withAvatar) {
            avatarBackground = child<RectNode>(*this);
            avatarBackground->setHitTestVisible(false);
            avatarImage = child<Image>(*this);
            avatarImage->setFit(ImageFit::Cover);
            avatarImage->setHitTestVisible(false);
            avatarInitials = child<Label>(*this);
            avatarInitials->setUseMarkup(false);
            avatarInitials->setMaxLines(1);
            avatarInitials->setHitTestVisible(false);
            draftBackground = child<RectNode>(*this);
            draftBackground->setHitTestVisible(false);
        }
        if (!iconName.empty()) {
            icon = child<LucideIcon>(*this, iconName);
            icon->setHitTestVisible(false);
        }
        title = child<Label>(*this);
        subtitle = child<Label>(*this);
        if (withAvatar) {
            badgeBackground = child<RectNode>(*this);
            badgeBackground->setHitTestVisible(false);
        }
        badge = child<Label>(*this);
        for (auto *label : {title, subtitle, badge}) {
            label->setUseMarkup(false);
            label->setMaxLines(1);
            label->setEllipsize(TextEllipsize::End);
            label->setHitTestVisible(false);
        }
        setOnClick([this](const PointerData &data) {
            if (data.button == BTN_RIGHT) {
                if (menu)
                    menu(*this, data);
            } else if (!reorder.dragged && activate)
                activate(*this);
        });
        setOnKeyDown([this](const KeyData &key) {
            if (!key.pressed || reorder.key(key))
                return;
            if (menuKey(key)) {
                if (menu)
                    menu(*this, std::nullopt);
            } else if (KeySymbol::isEnterOrSpace(key.sym) && activate)
                activate(*this);
        });
        setOnEnter([this](const PointerData &) { paint(); });
        setOnPress([this](const PointerData &event) {
            reorder.press(event);
            paint();
        });
        setOnCancel([this] { reorder.startY.reset(); });
        setOnLeave([this] { paint(); });
        setOnFocusGain([this] {
            paint();
            if (reveal)
                reveal(*this);
        });
        setOnFocusLoss([this] { paint(); });
    }

    void style(float scale, bool selected = false) {
        zoom = scale;
        active = selected;
        labelFont(*title, 14 * scale, active || emphasized);
        labelFont(*subtitle, 12 * scale);
        labelFont(*badge, (avatarOnly ? 11.f : 12.f) * scale);
        paint();
    }

    float minimumHeight(Renderer &renderer) {
        // Reserve the badge lane even when there is no unread count.
        float minimum = unreadCountBadge
                            ? std::max(16 * zoom, badgeFontHeight.get(*badge, renderer)) +
                                  (avatarOnly ? 4 * zoom : 0)
                            : 0;
        if (avatarOnly) {
            const float indicatorHeight = (int(muted) + int(pinned) + int(friendNick)) * 12 * zoom;
            return std::max({minimum + (draft ? 20 * zoom : 0),
                             indicatorHeight ? minimum + indicatorHeight + 4 * zoom : 0.f,
                             muted || pinned || friendNick || draft ? 48 * zoom : 0.f});
        }
        title->measure(renderer);
        float textHeight = std::max(title->height(), titleFontHeight.get(*title, renderer, true));
        if (!subtitle->text().empty()) {
            subtitle->measure(renderer);
            const float subtitleHeight =
                std::max(subtitle->height(), subtitleFontHeight.get(*subtitle, renderer));
            textHeight = inlineSubtitle ? std::max(textHeight, subtitleHeight)
                                        : textHeight + subtitleHeight + 3 * zoom;
        }
        if (!unreadCountBadge && !badge->text().empty()) {
            badge->measure(renderer);
            minimum = std::max(16 * zoom, badge->height()) + 4 * zoom;
        }
        return std::max(minimum, textHeight + 4 * zoom);
    }

    void tooltip(std::string_view value) {
        if (tooltipText != value) {
            tooltipText.assign(value);
            setTooltip(tooltipText);
        }
    }

    void syncAvatar(std::string_view path, std::string_view caption) {
        if (avatarSource != path) {
            avatarSource.assign(path);
            markLayoutDirty();
        }
        if (avatarCaption != caption) {
            avatarCaption.assign(caption);
            avatarInitials->setText(nativeAvatarInitials(caption, true));
            markLayoutDirty();
        }
    }

    void enableIndicators() {
        selectionMarker = child<RectNode>(*this);
        selectionMarker->setHitTestVisible(false);
        mutedIcon = child<Glyph>(*this);
        pinIcon = child<Glyph>(*this);
        friendIcon = child<Glyph>(*this);
        mutedIcon->setGlyph("bell-off");
        pinIcon->setGlyph("pin");
        friendIcon->setGlyph("star");
        mutedIcon->setHitTestVisible(false);
        pinIcon->setHitTestVisible(false);
        friendIcon->setHitTestVisible(false);
    }
    void syncSpriteAvatar(bool enabled, std::string_view mapping, const Color &color) {
        if (spriteAvatar != enabled || avatarMapping != mapping || avatarColor != color) {
            spriteAvatar = enabled;
            avatarMapping.assign(mapping);
            avatarColor = color;
            markLayoutDirty();
        }
    }

    void paint() {
        const Color clear{0, 0, 0, 0};
        RoundedRectStyle style{};
        const bool primary = pressed() || (active && !selectionMarker);
        const bool hover = hovered() && !primary;
        const bool showAvatar = avatarImage && avatarLaneVisible;
        style.fill = primary  ? themeSurfaceColor("primary_container")
                     : hover  ? themeSurfaceColor("hover")
                     : active ? themeSurfaceColor("surface_container_high")
                              : clear;
        style.border = focused() ? themeForegroundColor("secondary")
                       : primary ? themeForegroundColor("primary")
                                 : clear;
        style.radius = themeCornerRadius();
        style.borderWidth = primary || focused() ? zoom : 0.f;
        background->setStyle(style);
        const auto panel =
            nickTitle ? themeConversationBackdrop() : themeForegroundColor("background");
        const auto rowBackdrop = lerpColor(panel, style.fill, style.fill.a);
        if (selectionMarker) {
            RoundedRectStyle marker{};
            marker.fill = themePairedForeground(rowBackdrop, themeForegroundColor("primary"));
            marker.radius = 1.5f * zoom;
            selectionMarker->setStyle(marker);
            selectionMarker->setVisible(active);
        }
        const auto nickInk = [this](Color backdrop) {
            return titleOverride
                       ? titleColor
                       : withAlpha(themePairedForeground(backdrop, withAlpha(titleColor, 1.f)),
                                   titleColor.a);
        };
        const auto rowInk = [rowBackdrop](std::string_view role) {
            return themePairedForeground(rowBackdrop, themeForegroundColor(role));
        };
        if (avatarBackground && showAvatar) {
            auto avatarStyle = avatarBackground->style();
            avatarStyle.fill =
                themeSurfaceColor(primary ? "surface_container_highest" : "surface_container_high");
            avatarBackground->setStyle(avatarStyle);
            const auto avatarBackdrop =
                lerpColor(rowBackdrop, avatarStyle.fill, avatarStyle.fill.a);
            avatarInitials->setColor(
                !primary && nickTitle
                    ? nickInk(avatarBackdrop)
                    : themePairedForeground(avatarBackdrop,
                                            themeForegroundColor(primary ? "on_primary_container"
                                                                         : "on_surface_variant")));
            RoundedRectStyle draftStyle{};
            draftStyle.fill = themeForegroundColor("tertiary_container");
            draftStyle.radius = std::min(themeCornerRadius(), 8 * zoom);
            draftBackground->setStyle(draftStyle);
            draftBackground->setVisible(draft);
        }
        title->setColor(!primary && !hover && nickTitle ? nickInk(rowBackdrop)
                                                        : rowInk(primary ? "on_primary_container"
                                                                 : hover ? "on_hover"
                                                                         : "on_surface"));
        subtitle->setColor(rowInk(hover     ? "on_hover"
                                  : primary ? "on_primary_container"
                                  : error   ? "error"
                                  : draft   ? "tertiary"
                                            : "on_surface_variant"));
        const bool mutedBadge = unreadCountBadge && muted;
        const Color mutedBadgeFill =
            mutedBadge ? themeForegroundColor("surface_container_highest") : clear;
        if (!badgeBackground) {
            badge->setColor(rowInk(hover      ? "on_hover"
                                   : mentions ? "error"
                                   : primary  ? "on_primary_container"
                                              : "primary"));
        } else {
            RoundedRectStyle badgeStyle{};
            badgeStyle.fill = mutedBadge ? mutedBadgeFill
                              : unreadCountBadge
                                  ? (mentions ? ::palette.error : ::palette.primary)
                                  : themeSurfaceColor(mentions ? "error" : "primary");
            badgeStyle.radius = 4 * zoom;
            badgeBackground->setStyle(badgeStyle);
            if (mutedBadge)
                badge->setColor(
                    withAlpha(themePairedForeground(mutedBadgeFill,
                                                    themeForegroundColor("on_surface_variant")),
                              1.f));
            else if (unreadCountBadge)
                badge->setColor(mentions ? ::palette.onError : ::palette.onPrimary);
            else
                badge->setColor(themePairedForeground(
                    lerpColor(rowBackdrop, badgeStyle.fill, badgeStyle.fill.a),
                    themeForegroundColor(mentions ? "on_error" : "on_primary")));
        }
        if (mutedIcon) {
            const auto ink = rowInk(primary ? "on_primary_container"
                                    : hover ? "on_hover"
                                            : "on_surface_variant");
            for (auto *indicator : {mutedIcon, pinIcon, friendIcon})
                indicator->setColor(ink);
        }
        if (icon) {
            icon->setVisible(!showAvatar || draft);
            icon->setColor(showAvatar && draft ? themePairedForeground(
                                                     themeForegroundColor("tertiary_container"),
                                                     themeForegroundColor("on_tertiary_container"))
                                               : rowInk(hover     ? "on_hover"
                                                        : primary ? "on_primary_container"
                                                        : draft   ? "tertiary"
                                                                  : "on_surface_variant"));
        }
    }

    std::string key, context, preview, scratch;
    bool matched = true, draft = false, error = false, nickTitle = false, titleOverride = false;
    bool inlineSubtitle = false, emphasized = false;
    bool avatarOnly = false, avatarLaneVisible = true;
    int mentions = 0;
    bool unreadCountBadge = false;
    bool pinnedCurrent = false;
    bool muted = false, pinned = false, friendNick = false;
    float allocatedMinimum = 0, nativeMinimum = 0;
    Color titleColor{};
    Label *title = nullptr, *subtitle = nullptr, *badge = nullptr;
    std::function<void(Row &)> activate, reveal;
    std::function<void(Row &, std::optional<PointerData>)> menu;

  protected:
    void doLayout(Renderer &renderer) override {
        background->setSize(width(), height());
        if (selectionMarker) {
            const float markerHeight = std::min(20 * zoom, height());
            selectionMarker->setPosition(0, (height() - markerHeight) / 2);
            selectionMarker->setSize(3 * zoom, markerHeight);
        }
        const float padding = avatarOnly ? 2 * zoom : 9 * zoom;
        const bool showAvatar = avatarImage && avatarLaneVisible;
        const float indicatorSize = (avatarOnly ? 10.f : 12.f) * zoom;
        const float indicatorGap = (avatarOnly ? 2.f : 4.f) * zoom;
        const int indicatorCount = int(muted) + int(pinned) + int(friendNick);
        const float compactIndicatorLane =
            avatarOnly && indicatorCount ? indicatorSize + indicatorGap : 0;
        const float avatarSize =
            showAvatar
                ? std::max(
                      0.f,
                      std::min(
                          {width() - 2 * padding, height() - 8 * zoom,
                           avatarOnly
                               ? width() - std::max(16 * zoom, compactIndicatorLane + 2 * padding)
                               : 32 * zoom * std::clamp(width() / (240 * zoom), .85f, 1.25f)}))
                : 0;
        const float avatarLeft =
            avatarOnly ? compactIndicatorLane + (width() - compactIndicatorLane - avatarSize) / 2
                       : padding;
        const float avatarTop = (height() - avatarSize) / 2;
        float left = padding;
        if (avatarImage && !showAvatar) {
            avatarBackground->setVisible(false);
            avatarImage->setVisible(false);
            avatarInitials->setVisible(false);
            draftBackground->setVisible(false);
        }
        if (showAvatar) {
            const float avatarRadius = nativeAvatarRadius(avatarSize);
            avatarBackground->setPosition(avatarLeft, avatarTop);
            avatarBackground->setSize(avatarSize, avatarSize);
            auto avatarStyle = avatarBackground->style();
            avatarStyle.radius = avatarRadius;
            avatarBackground->setStyle(avatarStyle);
            avatarImage->setPosition(avatarLeft, avatarTop);
            avatarImage->setSize(avatarSize, avatarSize);
            avatarImage->setRadius(avatarRadius);
            const int target =
                std::max(1, int(std::ceil(avatarSize * std::max(1.f, renderer.renderScale()))));
            if (spriteAvatar && avatarSource.empty()) {
                if (!loadedSprite || loadedSpriteNick != avatarCaption ||
                    loadedSpriteMapping != avatarMapping || loadedSpriteColor != avatarColor) {
                    avatarImage->clear(renderer);
                    setFoundryAvatar(*avatarImage, renderer, avatarCaption, avatarColor,
                                     avatarMapping);
                    loadedSprite = true;
                    loadedSpriteNick = avatarCaption;
                    loadedSpriteMapping = avatarMapping;
                    loadedSpriteColor = avatarColor;
                }
            } else if (loadedSprite || loadedAvatarSource != avatarSource ||
                       loadedAvatarSize != target) {
                loadedSprite = false;
                loadedAvatarSource = avatarSource;
                loadedAvatarSize = target;
                loadChannelAvatarRaster(*avatarImage, renderer, avatarSource, target);
            }
            avatarBackground->setVisible(true);
            avatarImage->setVisible(avatarImage->hasImage());
            if (avatarImage->visible())
                avatarImage->layout(renderer);
            labelFont(*avatarInitials, avatarSize * (13.f / 32.f));
            avatarInitials->setVisible(!avatarImage->hasImage());
            if (avatarInitials->visible())
                avatarInitialsPlacement.place(*avatarInitials, renderer, avatarLeft, avatarTop,
                                              avatarSize, avatarSize);
            left += avatarSize + 10 * zoom;
        }
        if (icon) {
            const bool overlay = showAvatar && draft;
            const float iconSize = (overlay ? 12.f : 18.f) * zoom;
            const bool iconOnly = title->text().empty() && subtitle->text().empty();
            const float iconLeft = showAvatar ? avatarLeft + avatarSize - iconSize
                                   : iconOnly ? (width() - iconSize) / 2
                                              : padding;
            icon->setVisible(!showAvatar || draft);
            const float iconTop = overlay ? (avatarOnly ? height() - iconSize - 4 * zoom
                                                        : avatarTop + avatarSize - iconSize)
                                          : (height() - iconSize) / 2;
            icon->setPosition(iconLeft, iconTop);
            if (overlay) {
                draftBackground->setPosition(iconLeft - 2 * zoom, iconTop - 2 * zoom);
                draftBackground->setSize(iconSize + 4 * zoom, iconSize + 4 * zoom);
            }
            icon->setSize(iconSize, iconSize);
            if (icon->visible())
                icon->layout(renderer);
            if (!showAvatar)
                left += iconSize + 7 * zoom;
        }
        badge->setVisible(!badge->text().empty());
        badge->setMaxWidth(avatarOnly ? std::max(1.f, std::min(30 * zoom, width() - 6 * zoom))
                                      : std::max(1.f, width() * .35f));
        badge->measure(renderer);
        const float badgeHeight = std::max(16 * zoom, badge->height());
        const float badgeExtent =
            badgeBackground ? std::max(badgeHeight, badge->width() + (avatarOnly ? 4 : 8) * zoom)
                            : badge->width();
        const float badgeWidth =
            badge->visible() ? badgeExtent + (badgeBackground ? 6 : 8) * zoom : 0;
        const float indicatorWidth =
            !avatarOnly ? indicatorCount * (indicatorSize + indicatorGap) : 0;
        float indicatorX = avatarOnly ? padding + (selectionMarker ? 3 * zoom : 0.f)
                                      : width() - padding - badgeWidth - indicatorWidth;
        float indicatorY =
            avatarOnly ? std::max(badge->visible() ? badgeHeight + 4 * zoom : 0.f,
                                  (height() - (indicatorCount * (indicatorSize + indicatorGap) -
                                               indicatorGap)) /
                                      2)
                       : (height() - indicatorSize) / 2;
        for (const auto &[indicator, visible] :
             {std::pair{mutedIcon, muted}, std::pair{pinIcon, pinned},
              std::pair{friendIcon, friendNick}}) {
            if (!indicator)
                continue;
            indicator->setVisible(visible);
            if (!visible)
                continue;
            indicator->setPosition(indicatorX, indicatorY);
            indicator->setSize(indicatorSize, indicatorSize);
            indicator->setGlyphSize(indicatorSize);
            indicator->layout(renderer);
            if (avatarOnly)
                indicatorY += indicatorSize + indicatorGap;
            else
                indicatorX += indicatorSize + indicatorGap;
        }
        title->setVisible(!avatarOnly);
        if (badgeBackground)
            badgeBackground->setVisible(badge->visible());
        if (avatarOnly) {
            subtitle->setVisible(false);
            const float badgeX = std::max(0.f, width() - badgeExtent - 2 * zoom);
            if (badgeBackground) {
                badgeBackground->setPosition(badgeX, 2 * zoom);
                badgeBackground->setSize(badgeExtent, badgeHeight);
            }
            badge->setPosition(badgeX + (badgeExtent - badge->width()) / 2,
                               2 * zoom + (badgeHeight - badge->height()) / 2);
            return;
        }
        const float available =
            std::max(0.f, width() - left - padding - badgeWidth - indicatorWidth);
        const bool hasSubtitle = !subtitle->text().empty();
        subtitle->setVisible(hasSubtitle);
        subtitle->setMaxWidth(inlineSubtitle ? available * .45f : available);
        if (hasSubtitle)
            subtitle->measure(renderer);
        const float stateWidth = hasSubtitle && inlineSubtitle ? subtitle->width() + 8 * zoom : 0;
        title->setMaxWidth(std::max(0.f, available - stateWidth));
        title->measure(renderer);
        const bool twoLines = hasSubtitle && !inlineSubtitle;
        const float textHeight = title->height() + (twoLines ? subtitle->height() + 3 * zoom : 0);
        const float top = std::max(2 * zoom, (height() - textHeight) / 2);
        title->setPosition(left, top);
        subtitle->setPosition(inlineSubtitle ? width() - padding - badgeWidth - indicatorWidth -
                                                   subtitle->width()
                                             : left,
                              inlineSubtitle ? (height() - subtitle->height()) / 2
                                             : top + title->height() + 3 * zoom);
        const float badgeX = width() - padding - badgeExtent;
        if (badgeBackground) {
            badgeBackground->setPosition(badgeX, (height() - badgeHeight) / 2);
            badgeBackground->setSize(badgeExtent, badgeHeight);
        }
        badge->setPosition(badgeX + (badgeExtent - badge->width()) / 2,
                           (height() - badge->height()) / 2);
    }
  public:
    SidebarReorder reorder;
    Row *categoryHeader = nullptr;

  private:
    struct FontHeight {
        TextFont font;
        float size = 0, renderScale = 0, height = 0;
        std::uint64_t generation = 0;
        FontWeight normalWeight{};
        bool valid = false;

        float get(const Label &label, Renderer &renderer, bool reserveEmphasis = false) {
            const auto weight = themeUiFont().weight;
            if (!valid || font != label.font() || size != label.fontSize() ||
                renderScale != renderer.renderScale() ||
                generation != renderer.textMetricsGeneration() ||
                (reserveEmphasis && normalWeight != weight)) {
                font = label.font();
                size = label.fontSize();
                renderScale = renderer.renderScale();
                generation = renderer.textMetricsGeneration();
                normalWeight = weight;
                height = renderer.fontRowExtent(size, font);
                if (reserveEmphasis) {
                    auto emphasizedFont = font;
                    emphasizedFont.weight = weight;
                    height = std::max(height, renderer.fontRowExtent(size, emphasizedFont));
                    emphasizedFont.weight = FontWeight::SemiBold;
                    height = std::max(height, renderer.fontRowExtent(size, emphasizedFont));
                }
                valid = true;
            }
            return height;
        }
    };
    FontHeight titleFontHeight, subtitleFontHeight, badgeFontHeight;
    RectNode *background = nullptr, *avatarBackground = nullptr, *draftBackground = nullptr;
    RectNode *badgeBackground = nullptr, *selectionMarker = nullptr;
    Image *avatarImage = nullptr;
    Label *avatarInitials = nullptr;
    LucideIcon *icon = nullptr;
    Glyph *mutedIcon = nullptr, *pinIcon = nullptr, *friendIcon = nullptr;
    std::string tooltipText, avatarSource, loadedAvatarSource, avatarCaption;
    int loadedAvatarSize = 0;
    std::string avatarMapping, loadedSpriteNick, loadedSpriteMapping;
    Color avatarColor{}, loadedSpriteColor{};
    bool spriteAvatar = false, loadedSprite = false;
    NativeAvatarLabelPlacement avatarInitialsPlacement;
    float zoom = 1;
    bool active = false;
};

ContextMenuEntry menuEntry(std::string_view label, std::string_view icon,
                           std::size_t value = static_cast<std::size_t>(-1)) {
    ContextMenuEntry entry;
    entry.label.assign(label);
    entry.icon.assign(icon);
    entry.value = value;
    return entry;
}

void addSidebarMoves(ContextMenuEntry &menu, std::size_t up, std::size_t down) {
    menu.children.push_back(menuEntry("Move up (Alt+Shift+↑)", "arrow-up", up));
    menu.children.push_back(menuEntry("Move down (Alt+Shift+↓)", "arrow-down", down));
}

struct Popup {
    Node &owner;
    std::shared_ptr<int> alive = std::make_shared<int>(0);
    bool open = false;
    std::uint64_t generation = 0;

    explicit Popup(Node &node) : owner(node) {}
    ~Popup() {
        alive.reset();
        if (open && owner.popupContext())
            owner.popupContext()->closeSelectDropdown();
    }
    void show(Node &anchor, float scale, std::vector<ContextMenuEntry> menu,
              std::function<void(std::size_t)> select,
              std::optional<InputArea::PointerData> pointer = {}) {
        auto *context = owner.popupContext();
        if (!context)
            return;
        float left, top, right, bottom;
        Node::transformedBounds(&anchor, left, top, right, bottom);
        SelectPopupContext::DropdownRequest request;
        request.pointerContextMenu = pointer.has_value();
        request.anchorX = int(std::round(left));
        request.anchorY = int(std::round(top));
        request.anchorWidth = std::max(1, int(std::round(right - left)));
        request.anchorHeight = std::max(1, int(std::round(bottom - top)));
        if (pointer) {
            request.anchorX = int(std::round(pointer->sceneX));
            request.anchorY = int(std::round(pointer->sceneY));
            request.anchorWidth = request.anchorHeight = 1;
            request.inputSerial = pointer->serial;
        }
        request.menuWidth = 230 * scale;
        request.maxMenuWidth = 330 * scale;
        request.fontSize = 14 * scale;
        request.font = themeUiFont();
        request.maxVisibleOptions = menu.size();
        request.menu = std::move(menu);
        const std::weak_ptr<int> guard = alive;
        const auto current = ++generation;
        open = true;
        context->openSelectDropdown(
            request, {[this, guard, current, select = std::move(select)](std::size_t index) {
                          if (guard.expired() || current != generation)
                              return;
                          open = false;
                          select(index);
                      },
                      [this, guard, current] {
                          if (!guard.expired() && current == generation)
                              open = false;
                      }});
    }
};

void serverMenu(Model &model, Popup &popup, Node &anchor, float scale, const std::string &name,
                const std::function<void(std::string)> &execute,
                std::optional<InputArea::PointerData> pointer = {},
                std::function<void(int)> move = {}) {
    const auto connectionState = [](const Model &model, const std::string &name) {
        const auto network = model.networks.find(name);
        if (network == model.networks.end())
            return std::pair{std::string_view{"Disconnected"}, std::uint64_t{0}};
        const auto &current = network->second;
        const std::string_view state = current.retrying        ? "Retrying"
                                       : current.state.empty() ? "Disconnected"
                                                               : std::string_view{current.state};
        return std::pair{state, current.sessionGeneration};
    };
    const auto [state, session] = connectionState(model, name);
    const bool retrying = state == "Retrying";
    const bool connected = state != "Disconnected" && state != "Failed";
    const auto profile = std::find_if(model.servers.begin(), model.servers.end(),
                                      [&](const auto &config) { return config.name == name; });
    const bool account = profile != model.servers.end() && profile->sojuAccount;
    const bool childNetwork = profile != model.servers.end() && !profile->sojuParent.empty();
    auto connection = menuEntry("Connection", "plug");
    connection.children.reserve(3);
    connection.children.push_back(menuEntry(retrying    ? "Retry now"
                                            : connected ? "Reconnect"
                                                        : "Connect",
                                            connected ? "refresh" : "plug", 0));
    if (connected)
        connection.children.push_back(
            menuEntry(retrying ? "Stop retrying" : "Disconnect", "plug-off", 1));
    if (!Dialogs::certificateReviewNetwork(model, name).empty())
        connection.children.push_back(menuEntry("Review certificate…", "certificate", 8));
    std::vector<ContextMenuEntry> menu;
    menu.reserve(4);
    menu.push_back(menuEntry("Open server log", "terminal", 3));
    menu.push_back(std::move(connection));
    ContextMenuEntry separator;
    separator.separator = true;
    menu.push_back(std::move(separator));
    menu.push_back(menuEntry("Edit profile…", "settings", connected ? 2 : 1));
    if (account) {
        menu.push_back(menuEntry("Manage account and networks…", "settings", 4));
        menu.push_back(menuEntry("Add network…", "plus", 5));
    } else if (childNetwork) {
        menu.push_back(menuEntry("Edit remote network…", "settings", 6));
        menu.push_back(menuEntry("Delete remote network…", "trash", 7));
    }
    auto sidebar = menuEntry("Sidebar", "panel-left");
    const bool hideMuted = model.settings.sidebar.hideMuted.contains(name);
    const bool manual = model.settings.sidebar.manualOrder;
    if (!account)
        sidebar.children.push_back(menuEntry(hideMuted ? "Show muted conversations"
                                                       : "Hide muted until highlighted",
                                              hideMuted ? "bell" : "bell-off", 100));
    sidebar.children.push_back(menuEntry(manual ? "Use automatic order" : "Use manual order",
                                          "list-ordered", 101));
    sidebar.children.push_back(menuEntry("New category…", "folder-plus", 102));
    if (manual && move)
        addSidebarMoves(sidebar, 103, 104);
    menu.push_back(std::move(sidebar));
    if (profile != model.servers.end()) {
        auto notifications = menuEntry("Notifications", "bell");
        const auto selected = networkNotificationLevel(model.settings, name);
        for (auto level : notificationLevels) {
            auto entry = menuEntry(std::string(notificationName(level)), {},
                                   200 + static_cast<size_t>(level));
            entry.radio = true;
            entry.toggleState = selected == level ? 1 : 0;
            notifications.children.push_back(std::move(entry));
        }
        menu.push_back(std::move(notifications));
    }
    popup.show(
        anchor, scale, std::move(menu),
        [&model, execute, name, connected, connectionState, state = std::string(state),
         session, hideMuted, manual, move = std::move(move)](std::size_t index) {
            if (index > 200 && index <= 205) {
                const auto level = static_cast<NotificationLevel>(index - 200);
                model.actions.push_back(
                    {"notification_network", name, std::string(notificationName(level)), {}});
            } else if (index == 3)
                execute("open-server-log:" + name);
            else if (index == (connected ? 2u : 1u))
                execute("server:" + name);
            else if (index == 4)
                execute("soju-manage:" + name);
            else if (index == 5)
                execute("soju-add:" + name);
            else if (index == 6)
                execute("soju-edit:" + name);
            else if (index == 7)
                execute("soju-delete:" + name);
            else if (index == 8)
                execute("review-certificate:" + name);
            else if (index == 100)
                model.actions.push_back({"sidebar-hide-muted", name, hideMuted ? "off" : "on", {}});
            else if (index == 101)
                model.actions.push_back({"sidebar-manual-order", {}, manual ? "off" : "on", {}});
            else if (index == 102)
                execute("sidebar-category-create:");
            else if ((index == 103 || index == 104) && move)
                move(index == 103 ? -1 : 1);
            else if (index <= (connected ? 1u : 0u)) {
                const auto [latestState, latestSession] = connectionState(model, name);
                if (latestState == state && latestSession == session &&
                    std::any_of(model.servers.begin(), model.servers.end(),
                                [&](const auto &config) { return config.name == name; }))
                    model.actions.push_back({index == 1 ? "disconnect" : "connect", {}, name, {}});
            }
        },
        pointer);
}

class Avatar final : public InputArea {
  public:
    explicit Avatar(std::string name) : key(std::move(name)) {
        setFocusable(true);
        setRetainsFocusOnPointerRelease(true);
        setTabFocusKey("server:" + key);
        setAcceptedButtons(buttonMask({BTN_LEFT, BTN_RIGHT}));
        setClipChildren(true);
        setPaintContained(true);
        background = child<RectNode>(*this);
        selectionMarker = child<RectNode>(*this);
        image = child<Image>(*this);
        image->setFit(ImageFit::Cover);
        initials = child<Label>(*this);
        alias = child<Label>(*this);
        dot = child<RectNode>(*this);
        unreadBackground = child<RectNode>(*this);
        unreadBadge = child<Label>(*this);
        for (auto *node : {static_cast<Node *>(background), static_cast<Node *>(selectionMarker),
                           static_cast<Node *>(image), static_cast<Node *>(initials),
                           static_cast<Node *>(alias), static_cast<Node *>(dot),
                           static_cast<Node *>(unreadBackground), static_cast<Node *>(unreadBadge)})
            node->setHitTestVisible(false);
        for (auto *label : {initials, alias, unreadBadge}) {
            label->setUseMarkup(false);
            label->setMaxLines(1);
        }
        setOnClick([this](const PointerData &data) {
            if (data.button == BTN_RIGHT) {
                if (menu)
                    menu(*this, data);
            } else if (!reorder.dragged && activate)
                activate(*this);
        });
        setOnKeyDown([this](const KeyData &event) {
            if (!event.pressed || reorder.key(event))
                return;
            if (menuKey(event)) {
                if (menu)
                    menu(*this, std::nullopt);
            } else if (KeySymbol::isEnterOrSpace(event.sym) && activate)
                activate(*this);
        });
        setOnEnter([this](const PointerData &) { paint(); });
        setOnLeave([this] { paint(); });
        setOnPress([this](const PointerData &event) {
            reorder.press(event);
            paint();
        });
        setOnCancel([this] { reorder.startY.reset(); });
        setOnFocusGain([this] {
            paint();
            if (reveal)
                reveal(*this);
        });
        setOnFocusLoss([this] { paint(); });
    }

    void sync(std::string_view caption, std::string_view path, const Network *network,
              Color backdrop, bool selected, float scale, bool account = false,
              bool collapsed = false, bool hiddenSelected = false, int unread = 0, int mentions = 0,
              std::string_view childStatus = {}, bool childError = false) {
        zoom = scale;
        backdrop_ = backdrop;
        setFocusOnPointerPress(!account);
        active = selected;
        activeChild = hiddenSelected;
        unreadMention = mentions > 0;
        hiddenError = childError;
        unreadBadge->setText(countBadge(unread, mentions, 99));
        unreadBadge->setVisible(!unreadBadge->text().empty());
        if (alias->text() != caption) {
            alias->setText(caption);
            initials->setText(nativeAvatarInitials(caption));
        }
        if (source != path) {
            source.assign(path);
            markLayoutDirty();
        }
        const std::string_view state = !network            ? "Disconnected"
                                       : network->retrying ? "Retrying"
                                                           : std::string_view(network->state);
        dotColor = themeForegroundColor(state == "Retrying"                  ? "secondary"
                                        : network && !network->error.empty() ? "error"
                                        : state == "Ready"                   ? "primary"
                                        : state == "Failed"                  ? "error"
                                        : state == "Disconnected"            ? "outline"
                                                                             : "secondary");
        scratch.assign(caption);
        scratch.append("\n").append(state);
        if (network && !network->error.empty())
            scratch.append("\n").append(network->error);
        scratch.append(
            account ? (collapsed ? "\nClick to expand account" : "\nClick to collapse account")
                    : "\nClick to select network");
        scratch.append("; Menu for profile and connection actions");
        if (hiddenSelected)
            scratch.append("\nCurrent conversation is in this collapsed account");
        if (unread > 0)
            scratch.append("\nUnread: ").append(std::to_string(unread));
        if (mentions)
            scratch.append("\nUnread mentions: ").append(std::to_string(mentions));
        scratch.append(childStatus);
        if (tooltipText != scratch) {
            tooltipText = scratch;
            setTooltip(tooltipText);
        }
        labelFont(*alias, 11 * scale);
        labelFont(*unreadBadge, 10 * scale, true);
        paint();
    }

    std::string key;
    SidebarReorder reorder;
    std::function<void(Avatar &)> activate, reveal;
    std::function<void(Avatar &, std::optional<PointerData>)> menu;

  protected:
    void doLayout(Renderer &renderer) override {
        const auto box = serverAvatarBox(width() + 2 * railPadding * zoom, zoom);
        const float extent = box.width;
        const float radius = nativeAvatarRadius(extent);
        const float inset = 2 * zoom;
        const float left = box.x - railPadding * zoom;
        const float top = box.y - railPadding * zoom;
        background->setPosition(left, top);
        background->setSize(extent, extent);
        auto avatarStyle = background->style();
        avatarStyle.radius = radius;
        background->setStyle(avatarStyle);
        const float markerHeight = std::min(20 * zoom, extent);
        selectionMarker->setPosition(0, top + (extent - markerHeight) / 2);
        selectionMarker->setSize(3 * zoom, markerHeight);
        const float imageExtent = std::max(0.f, extent - 2 * inset);
        image->setPosition(left + inset, top + inset);
        image->setSize(imageExtent, imageExtent);
        image->setRadius(std::max(0.f, radius - inset));
        const int target = std::max(1, int(std::ceil(image->width())));
        const float renderScale = renderer.renderScale();
        if (loadedSource != source || loadedSize != target || loadedScale != renderScale) {
            loadedSource = source;
            loadedSize = target;
            loadedScale = renderScale;
            if (source.empty())
                image->clear(renderer);
            else
                image->setSourceFile(renderer, source, target, false, true);
        }
        image->setVisible(image->hasImage());
        if (image->visible())
            image->layout(renderer);
        initials->setVisible(!image->hasImage());
        labelFont(*initials, extent * (17.f / 44.f));
        if (initials->visible())
            initialsPlacement.place(*initials, renderer, left, top, extent, extent);
        alias->setMaxWidth(std::max(0.f, width() - 4 * zoom));
        alias->measure(renderer);
        alias->setPosition((width() - alias->width()) / 2, top + extent + 6 * zoom);
        const float dotSize = 8 * zoom;
        dot->setPosition(left + extent - dotSize, top + extent - dotSize);
        dot->setSize(dotSize, dotSize);
        unreadBadge->setMaxWidth(std::max(0.f, width() - 8 * zoom));
        unreadBadge->measure(renderer);
        const float badgeHeight = std::max(16 * zoom, unreadBadge->height());
        const float badgeWidth = std::max(badgeHeight, unreadBadge->width() + 8 * zoom);
        const float badgeLeft =
            std::max(0.f, std::min(left + extent - badgeWidth, width() - badgeWidth));
        unreadBackground->setVisible(unreadBadge->visible());
        unreadBackground->setPosition(badgeLeft, top);
        unreadBackground->setSize(badgeWidth, badgeHeight);
        unreadBadge->setPosition(badgeLeft + (badgeWidth - unreadBadge->width()) / 2,
                                 top + (badgeHeight - unreadBadge->height()) / 2);
    }

  private:
    void paint() {
        const bool highlight = active || pressed();
        auto style = background->style();
        style.fill = themeSurfaceColor(highlight   ? "primary_container"
                                       : hovered() ? "hover"
                                                   : "surface_container_high");
        style.border = themeForegroundColor(focused() ? "secondary"
                                            : active  ? "primary"
                                                      : "outline_variant");
        style.borderWidth = zoom;
        background->setStyle(style);
        selectionMarker->setVisible(active || activeChild);
        RoundedRectStyle marker{};
        marker.fill = themeForegroundColor("primary");
        marker.radius = 1.5f * zoom;
        selectionMarker->setStyle(marker);
        const auto initialsBackdrop = lerpColor(backdrop_, style.fill, style.fill.a);
        initials->setColor(themePairedForeground(
            initialsBackdrop, themeForegroundColor(highlight   ? "on_primary_container"
                                                   : hovered() ? "on_hover"
                                                               : "on_surface")));
        const auto aliasRole = hiddenError ? "error" : active ? "primary" : "on_surface_variant";
        alias->setColor(themePairedForeground(backdrop_, themeForegroundColor(aliasRole)));
        RoundedRectStyle status{};
        status.fill = dotColor;
        status.border = themeForegroundColor("surface");
        status.borderWidth = zoom;
        status.radius = 4 * zoom;
        dot->setStyle(status);
        RoundedRectStyle unreadStyle{};
        unreadStyle.fill = unreadMention ? ::palette.error : ::palette.primary;
        unreadStyle.radius = 4 * zoom;
        unreadBackground->setStyle(unreadStyle);
        unreadBadge->setColor(unreadMention ? ::palette.onError : ::palette.onPrimary);
    }

    RectNode *background = nullptr, *selectionMarker = nullptr, *dot = nullptr;
    RectNode *unreadBackground = nullptr;
    Image *image = nullptr;
    Label *initials = nullptr, *alias = nullptr;
    Label *unreadBadge = nullptr;
    std::string source, loadedSource, scratch, tooltipText;
    int loadedSize = 0;
    NativeAvatarLabelPlacement initialsPlacement;
    float zoom = 1, loadedScale = 0;
    bool active = false, activeChild = false, unreadMention = false, hiddenError = false;
    Color dotColor{}, backdrop_{};
};

std::string folded(std::string_view text) {
    std::string result(text);
    for (char &c : result)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

int prefixRank(std::string_view prefix) {
    for (std::size_t i = 0; i < 5; ++i)
        if (prefix.find("~&@%+"[i]) != std::string_view::npos)
            return int(i);
    return 5;
}

Color memberColor(const Model &model, const std::string &name, std::uint32_t hash,
                  bool &overridden) {
    Color parsed;
    const auto color = model.settings.nickColors.find(name);
    overridden =
        color != model.settings.nickColors.end() && tryParseHexColor(color->second, parsed);
    if (overridden)
        return parsed;
    if (model.settings.nickPalette == "THEME")
        return withAlpha(themeNickColor(hash), 1.f);
    const bool classic = model.settings.nickPalette == "CLASSIC";
    return hsv(classic ? float(hash % 12) / 12 : float(hash % 360) / 360,
               model.settings.nickPalette == "VIVID" ? .85f
               : classic                             ? .6f
                                                     : .55f,
               classic ? .85f : .92f);
}
} // namespace

struct ServerRail::Impl {
    struct Entry {
        Avatar *avatar = nullptr;
        RectNode *capsule = nullptr;
        int unread = 0, mentions = 0;
        bool account = false;
        std::uint64_t seen = 0, placed = 0;
        const ServerConfig *profile = nullptr;
    };
    ServerRail &owner;
    Model &model;
    std::function<void(std::string)> execute;
    Popup popup;
    ScrollView *scroll = nullptr;
    Node *canvas = nullptr;
    std::map<std::string, Entry> servers;
    std::vector<std::string> order;
    std::vector<Entry *> projected;
    std::vector<Avatar *> presented;
    std::uint64_t epoch = 0;
    float zoom = 1;

    Impl(ServerRail &node, Model &value, std::function<void(std::string)> command)
        : owner(node), model(value), execute(std::move(command)), popup(node) {
        scroll = child<ScrollView>(owner);
        scroll->setViewportPaddingH(0);
        scroll->setViewportPaddingV(0);
        canvas = child<Node>(*scroll->content());
    }

    void moveNetwork(const std::string &name, int step,
                     const InputArea::PointerData *event = nullptr) {
        if (!model.settings.sidebar.manualOrder)
            return;
        const auto source = servers.find(name);
        if (source == servers.end() || source->second.placed != epoch ||
            !source->second.avatar->visible())
            return;
        const auto parent = [&](const std::string &key) -> std::string_view {
            const auto config = std::ranges::find(model.servers, key, &ServerConfig::name);
            if (config != model.servers.end() && !config->sojuParent.empty()) {
                const auto group = servers.find(config->sojuParent);
                if (group != servers.end() && group->second.account)
                    return config->sojuParent;
            }
            return {};
        };
        const auto eligible = [&](const Avatar &other) {
            return other.key != name && parent(other.key) == parent(name);
        };
        const auto move = [&](const Avatar &other, bool after) {
            model.actions.push_back(
                {"sidebar-move-network", name, other.key, after ? "after" : ""});
        };
        if (event)
            dropSidebarRow(presented, *scroll, *event, eligible, move);
        else
            stepSidebarRow(presented, *source->second.avatar, step, eligible, move);
    }
    Entry &entry(const std::string &name) {
        auto [it, inserted] = servers.try_emplace(name);
        auto &result = it->second;
        result.seen = epoch;
        if (inserted) {
            order.push_back(name);
            result.avatar = child<Avatar>(*canvas, name);
            result.avatar->activate = [this](Avatar &avatar) {
                const auto item = servers.find(avatar.key);
                if (item != servers.end())
                    execute(std::string(item->second.account ? "soju-group-toggle:"
                                                             : "select-server:") +
                            avatar.key);
            };
            result.avatar->menu = [this](Avatar &avatar,
                                         std::optional<InputArea::PointerData> pointer) {
                serverMenu(model, popup, avatar, zoom, avatar.key, execute, pointer,
                           [this, name = avatar.key](int step) { moveNetwork(name, step); });
            };
            result.avatar->reveal = [this](Avatar &avatar) {
                scroll->requestScrollIntoView(&avatar);
            };
            result.avatar->reorder.step = [this, avatar = result.avatar](int step) {
                moveNetwork(avatar->key, step);
            };
            result.avatar->reorder.drop =
                [this, avatar = result.avatar](const InputArea::PointerData &event) {
                    moveNetwork(avatar->key, 0, &event);
                };
        }
        return result;
    }

    void sync(std::string_view selected, float width, float height, float scale) {
        zoom = scale;
        ++epoch;
        const auto activeBuffer = model.buffers.find(model.activeBuffer);
        const std::string_view activeServer = activeBuffer == model.buffers.end()
                                                  ? std::string_view{}
                                                  : std::string_view(activeBuffer->second.server);
        for (auto &[name, item] : servers) {
            item.unread = 0;
            item.mentions = 0;
            item.account = false;
            item.profile = nullptr;
        }
        projected.clear();
        presented.clear();
        for (const auto &config : model.servers) {
            auto &item = entry(config.name);
            item.account = config.sojuAccount;
            item.profile = &config;
            projected.push_back(&item);
        }
        for (const auto &[name, network] : model.networks)
            entry(name);
        for (const auto &name : order) {
            auto &item = servers.at(name);
            if (item.seen == epoch && !item.profile)
                projected.push_back(&item);
        }
        if (model.settings.sidebar.manualOrder) {
            auto next = projected.begin();
            for (const auto &name : model.settings.sidebar.networks) {
                if (next == projected.end())
                    break;
                const auto found = std::find_if(next, projected.end(), [&](const Entry *item) {
                    return item->avatar->key == name;
                });
                if (found != projected.end()) {
                    std::rotate(next, found, found + 1);
                    ++next;
                }
            }
        }
        for (const auto &[id, buffer] : model.buffers) {
            const auto item = servers.find(buffer.server);
            if (item != servers.end() && (buffer.kind == "channel" || buffer.kind == "query")) {
                item->second.unread += visibleUnreadCount(model.settings, buffer);
                item->second.mentions += ui_logic::unreadMentionCount(model, buffer);
            }
        }
        const float padding = railPadding * scale, gap = 6 * scale;
        const float inner = std::max(0.f, width - 2 * padding);
        scroll->setPosition(padding, padding);
        scroll->setSize(inner, std::max(0.f, height - 2 * padding));
        scroll->setContentScale(scale);
        const float itemHeight = inner + avatarRowExtra * scale;
        float y = 0;
        std::size_t childIndex = 0;
        const auto railBackdrop = themeForegroundColor("background");
        const auto place = [&](Entry &item, std::string_view caption, std::string_view avatar,
                               Color backdrop, bool collapsed = false, bool hiddenSelected = false,
                               int aggregateUnread = -1, int aggregateMentions = 0,
                               std::string_view childStatus = {}, bool childError = false) {
            if (item.placed == epoch)
                return;
            item.placed = epoch;
            auto &node = *item.avatar;
            presented.push_back(&node);
            node.reorder.enabled = model.settings.sidebar.manualOrder;
            node.setVisible(true);
            node.setExcludeSubtreeFromTabOrder(false);
            const auto network = model.networks.find(node.key);
            node.sync(caption, avatar, network == model.networks.end() ? nullptr : &network->second,
                      backdrop, node.key == selected, scale, item.account, collapsed,
                      hiddenSelected, aggregateUnread < 0 ? item.unread : aggregateUnread,
                      aggregateUnread < 0 ? item.mentions : aggregateMentions, childStatus,
                      childError);
            if (canvas->children()[childIndex].get() != &node) {
                auto retained = canvas->removeChild(&node);
                canvas->insertChildAt(childIndex, std::move(retained));
            }
            ++childIndex;
            node.setPosition(0, y);
            node.setSize(inner, itemHeight);
            y += itemHeight + gap;
        };
        // ponytail: profiles are few; saved-order scans keep group order without another index.
        const auto grouped = [&](const ServerConfig &config) {
            return !config.sojuAccount && !config.sojuParent.empty() &&
                   std::any_of(model.servers.begin(), model.servers.end(), [&](const auto &parent) {
                       return parent.sojuAccount && parent.name == config.sojuParent;
                   });
        };
        const auto placeProfile = [&](const ServerConfig &config, Color backdrop) {
            place(entry(config.name), serverDisplayName(model, config.name), config.avatar,
                  backdrop, false, false, -1, 0,
                  !config.sojuParent.empty() && !config.sojuEnabled
                      ? "\nLocally disabled; remote upstream network is unchanged"
                      : "");
        };
        for (auto *projectedItem : projected) {
            auto &item = *projectedItem;
            if (!item.profile) {
                place(item, serverDisplayName(model, item.avatar->key), {}, railBackdrop);
                continue;
            }
            const auto &config = *item.profile;
            if (grouped(config))
                continue;
            if (!config.sojuAccount) {
                placeProfile(config, railBackdrop);
                continue;
            }
            const auto fold = model.settings.workspace.find("soju-group:" + config.name);
            const bool collapsed =
                fold != model.settings.workspace.end() && fold->second == "collapsed";
            int aggregateUnread = item.unread, aggregateMentions = item.mentions;
            bool hiddenSelected = false, childError = false;
            std::string childStatus;
            for (const auto &configChild : model.servers) {
                if (configChild.sojuAccount || configChild.sojuParent != config.name)
                    continue;
                auto &childItem = entry(configChild.name);
                aggregateUnread += childItem.unread;
                aggregateMentions += childItem.mentions;
                hiddenSelected |= configChild.name == activeServer;
                if (collapsed) {
                    const auto network = model.networks.find(configChild.name);
                    childError |=
                        network != model.networks.end() &&
                        (network->second.state == "Failed" || !network->second.error.empty());
                    childStatus.append("\n").append(serverDisplayName(model, configChild.name));
                    childStatus.append(": ").append(network == model.networks.end() ? "Disconnected"
                                                    : network->second.retrying
                                                        ? "Retrying"
                                                        : std::string_view(network->second.state));
                    if (!configChild.sojuEnabled)
                        childStatus.append(" (locally disabled)");
                    if (network != model.networks.end() && !network->second.error.empty())
                        childStatus.append(" · ").append(network->second.error);
                }
            }
            if (!item.capsule) {
                item.capsule = child<RectNode>(*canvas);
                item.capsule->setHitTestVisible(false);
                item.capsule->setZIndex(-1);
            }
            RoundedRectStyle capsuleStyle{};
            capsuleStyle.fill = withAlpha(themeSurfaceColor("surface_container_high"), .45f);
            capsuleStyle.radius = std::min(themeCornerRadius() + 4 * scale, inner / 2);
            item.capsule->setStyle(capsuleStyle);
            item.capsule->setVisible(true);
            const float groupTop = y;
            y += 3 * scale;
            const auto capsuleBackdrop =
                lerpColor(railBackdrop, capsuleStyle.fill, capsuleStyle.fill.a);
            place(item, serverDisplayName(model, config.name), config.avatar, capsuleBackdrop,
                  collapsed, collapsed && hiddenSelected, collapsed ? aggregateUnread : item.unread,
                  collapsed ? aggregateMentions : item.mentions, childStatus, childError);
            for (auto *projectedChild : projected) {
                const auto *childProfile = projectedChild->profile;
                if (!childProfile || childProfile->sojuAccount ||
                    childProfile->sojuParent != config.name)
                    continue;
                const auto &configChild = *childProfile;
                auto &childItem = *projectedChild;
                if (collapsed) {
                    childItem.placed = epoch;
                    childItem.avatar->setVisible(false);
                    childItem.avatar->setExcludeSubtreeFromTabOrder(true);
                } else {
                    placeProfile(configChild, capsuleBackdrop);
                }
            }
            item.capsule->setPosition(0, groupTop);
            item.capsule->setSize(inner, std::max(0.f, y - gap + 3 * scale - groupTop));
            y += 3 * scale;
        }
        for (auto it = servers.begin(); it != servers.end();) {
            if (it->second.seen != epoch) {
                if (it->second.capsule)
                    canvas->removeChild(it->second.capsule);
                canvas->removeChild(it->second.avatar);
                it = servers.erase(it);
            } else
                ++it;
        }
        for (auto &[name, item] : servers)
            if (item.capsule && !item.account)
                item.capsule->setVisible(false);
        std::erase_if(order, [this](const std::string &name) { return !servers.contains(name); });
        canvas->setSize(inner, y);
    }
};

ServerRail::ServerRail(Model &model, std::function<void(std::string)> execute,
                       std::function<void(Node &, InputArea *)>)
    : impl_(std::make_unique<Impl>(*this, model, std::move(execute))) {
    setClipChildren(true);
}
ServerRail::~ServerRail() = default;
void ServerRail::sync(std::string_view selected, float width, float height, float scale) {
    impl_->sync(selected, width, height, scale);
}

struct Sidebar::Impl {
    struct Group {
        Row *header = nullptr, *error = nullptr, *friendsHeader = nullptr;
        Row *conversationsHeader = nullptr;
        std::map<std::string, Row *> buffers;
        std::vector<Row *> order;
        bool orderDirty = true;
        std::uint64_t seen = 0;
        std::string state;
    };
    struct Conversation {
        Row *row;
        std::string server;
        std::string readMarker;
        std::string caseMapping;
        std::uint64_t revision = 0;
        std::size_t size = 0;
        int unread = -1;
        int64_t lastChatTimestamp = 0, lastChatSequence = 0;
        std::string lastChatTime;
        std::size_t pinRank = SIZE_MAX;
        std::string friendTarget;
    };
    struct CategoryRows {
        Row *header = nullptr;
        std::vector<Row *> members;
        bool collapsed = false;
        std::uint64_t seen = 0;
    };

    Sidebar &owner;
    Model &model;
    std::function<void(std::string)> execute;
    Popup popup;
    Input *search = nullptr;
    Select *compactFilter = nullptr;
    LucideIcon *searchIcon = nullptr;
    Button *all = nullptr, *unread = nullptr, *dms = nullptr, *archived = nullptr, *clear = nullptr;
    ScrollView *scroll = nullptr;
    Scrollbar *scrollbar = nullptr;
    LucideIcon *moreBelow = nullptr;
    Timer scrollbarIdle;
    bool layingOutScroll = false, scrollActivity = false, scrollbarCaptured = false;
    Node *canvas = nullptr, *filterHeader = nullptr;
    Label *empty = nullptr;
    std::map<std::string, Group> groups;
    std::map<std::string, Conversation> conversations;
    std::map<std::string, CategoryRows> categories;
    std::vector<Row *> presentedChats, presentedCategories;
    std::vector<std::string> cachedManualOrder;
    std::map<std::string, std::size_t> manualRanks;
    bool manual = false;
    std::vector<std::string> cachedPins;
    decltype(Settings::foolRules) cachedFoolRules;
    decltype(Settings::friends) cachedFriends;
    std::map<std::string, std::size_t> pinRanks;
    ui_logic::SidebarFilter filter = ui_logic::SidebarFilter::All;
    std::uint64_t epoch = 0;
    int archivedUnread = -1;
    std::array<float, 4> filterWidths{};
    TextFont measuredFilterFont;
    float measuredFilterScale = 0, measuredFilterRenderScale = 0;
    std::uint64_t measuredFilterGeneration = 0;
    int measuredArchiveUnread = -1;
    std::size_t canvasOrder = 0;
    float zoom = 1, rowWidth = 0, viewportHeight = 0;
    float nativeConversationHeight = 0;
    SidebarMode mode = SidebarMode::Expanded;
    bool expandedInteractive = true;
    bool hintsActive = false, revealFocused = false;
    bool restoringHintFocus = false;
    float hintScroll = 0, hintScrollPosition = 0, hintMaxScroll = 0;
    bool hintScrollRestorePending = false, hintNormalGeometryReady = false;
    // Keep inactive strings alive so prefix edits reuse their capacity.
    std::vector<std::string> hintCandidates;
    std::size_t hintCount = 0;
    mutable std::vector<SidebarHintRect> hintRectCache;
    std::string selectedServer, lastPinnedBuffer;

    void discardHintScrollRestore() {
        if (!hintScrollRestorePending)
            return;
        hintScrollRestorePending = false;
        hintNormalGeometryReady = false;
        restoringHintFocus = false;
        scroll->cancelPendingScrollRequests();
    }

    void resetViewScroll() {
        hintScrollRestorePending = false;
        hintNormalGeometryReady = false;
        restoringHintFocus = false;
        if (scroll) {
            scroll->requestScrollIntoView(nullptr);
            scroll->setScrollOffset(0);
            scroll->requestScrollToOffset(0);
            resetScrollbar();
        }
    }

    Impl(Sidebar &node, Model &value, std::function<void(std::string)> command)
        : owner(node), model(value), execute(std::move(command)), popup(node) {
        filterHeader = child<Node>(owner);
        filterHeader->setClipChildren(true);
        searchIcon = child<LucideIcon>(*filterHeader, "search");
        searchIcon->setZIndex(1);
        searchIcon->setHitTestVisible(false);
        search = child<Input>(*filterHeader);
        search->setPlaceholder("Filter");
        search->setClearButtonEnabled(true);
        search->inputArea()->setTooltip("Filter loaded channel, person and network names");
        search->inputArea()->setTabFocusKey("sidebar-search");
        search->setOnChange([this](const std::string &) { resetViewScroll(); });
        for (auto entry : {std::pair{"All", ui_logic::SidebarFilter::All},
                           std::pair{"Unread", ui_logic::SidebarFilter::Unread},
                           std::pair{"DMs", ui_logic::SidebarFilter::Dms},
                           std::pair{"Archived", ui_logic::SidebarFilter::Archived}}) {
            auto *button = child<Button>(*filterHeader);
            button->setText(entry.first);
            button->inputArea()->setTabFocusKey(
                entry.second == ui_logic::SidebarFilter::All      ? "sidebar-filter:all"
                : entry.second == ui_logic::SidebarFilter::Unread ? "sidebar-filter:unread"
                : entry.second == ui_logic::SidebarFilter::Dms    ? "sidebar-filter:dms"
                                                                  : "sidebar-filter:archived");
            button->setVariant(ButtonVariant::Tab);
            button->setOnClick([this, selected = entry.second] {
                filter = selected;
                resetViewScroll();
            });
            button->setTooltip(entry.second == ui_logic::SidebarFilter::All
                                   ? "All loaded conversations"
                               : entry.second == ui_logic::SidebarFilter::Unread
                                   ? "Conversations with unread messages"
                               : entry.second == ui_logic::SidebarFilter::Dms
                                   ? "Direct messages"
                                   : "Archived conversations (unread counts are preserved)");
            if (entry.second == ui_logic::SidebarFilter::All)
                all = button;
            else if (entry.second == ui_logic::SidebarFilter::Unread)
                unread = button;
            else if (entry.second == ui_logic::SidebarFilter::Dms)
                dms = button;
            else
                archived = button;
        }
        compactFilter = child<Select>(*filterHeader);
        // Select owns its native trigger but does not expose an inputArea() accessor.
        for (const auto &node : compactFilter->children())
            if (auto *area = dynamic_cast<InputArea *>(node.get()); area && area->focusable()) {
                area->setTabFocusKey("sidebar-filter-menu");
                break;
            }
        compactFilter->setOptions({"All", "Unread", "DMs", "Archived"});
        compactFilter->setOptionIcons({"list", "inbox", "message", "archive"});
        compactFilter->setOnSelectionChanged([this](std::size_t index, std::string_view) {
            filter = index == 1   ? ui_logic::SidebarFilter::Unread
                     : index == 2 ? ui_logic::SidebarFilter::Dms
                     : index == 3 ? ui_logic::SidebarFilter::Archived
                                  : ui_logic::SidebarFilter::All;
            resetViewScroll();
        });
        scroll = child<ScrollView>(owner);
        scroll->setViewportPaddingH(0);
        scroll->setViewportPaddingV(0);
        scroll->setReserveScrollbarGutter(true);
        for (const auto &node : scroll->children())
            if (auto *bar = dynamic_cast<Scrollbar *>(node.get())) {
                scrollbar = bar;
                break;
            }
        setScrollbarShown(false);
        scroll->setOnScrollChanged([this](float) {
            refreshPreviews();
            updateScrollCue();
            if (!layingOutScroll && expandedInteractive && !hintsActive && !scrollActivity) {
                scrollActivity = true;
                owner.markLayoutDirty();
            }
        });
        moreBelow = child<LucideIcon>(owner, "chevron-down");
        moreBelow->setHitTestVisible(false);
        moreBelow->setVisible(false);
        canvas = child<Node>(*scroll->content());
        empty = child<Label>(*canvas);
        empty->setUseMarkup(false);
        empty->setMaxLines(0);
        clear = child<Button>(*canvas);
        clear->setText("Clear filters");
        clear->inputArea()->setTabFocusKey("sidebar-clear-filters");
        clear->setOnClick([this] {
            search->setValue("");
            filter = ui_logic::SidebarFilter::All;
            resetViewScroll();
        });
    }

    void updateScrollCue() {
        moreBelow->setVisible(!hintsActive && viewportHeight > 0 &&
                              scroll->maxScrollOffset() - scroll->scrollOffset() > 1);
    }

    void setScrollbarShown(bool shown) {
        scrollbar->setOpacity(shown ? 1.f : 0.f);
        scrollbar->setHitTestVisible(shown);
        scrollbar->setExcludeSubtreeFromTabOrder(!shown);
    }

    void resetScrollbar() {
        scrollbarIdle.stop();
        scrollActivity = scrollbarCaptured = false;
        setScrollbarShown(false);
    }

    bool scrollbarCanShow() const {
        if (!expandedInteractive || mode != SidebarMode::Expanded || hintsActive ||
            scroll->maxScrollOffset() <= 1)
            return false;
        for (const Node *node = scrollbar; node; node = node->parent())
            if (!node->visible())
                return false;
        return true;
    }

    bool scrollbarHasCapture() const {
        return std::ranges::any_of(scrollbar->children(), [](const auto &node) {
            const auto *area = dynamic_cast<const InputArea *>(node.get());
            return area && area->pressed();
        });
    }

    void updateScrollbarIdle(bool captured) {
        scrollbarCaptured = captured;
        if (captured) {
            scrollbarIdle.stop();
        } else {
            scrollbarIdle.start(std::chrono::milliseconds(600), [this] {
                if (!scrollbarCanShow() || scrollActivity)
                    return;
                scrollbarCaptured = scrollbarHasCapture();
                if (!scrollbarCaptured)
                    setScrollbarShown(false);
            });
        }
    }

    void updateScrollbar() {
        if (!scrollbarCanShow()) {
            resetScrollbar();
        } else if (std::exchange(scrollActivity, false)) {
            setScrollbarShown(true);
            updateScrollbarIdle(scrollbarHasCapture());
        }
    }

    Group &group(const std::string &name) {
        auto [it, inserted] = groups.try_emplace(name);
        auto &result = it->second;
        result.seen = epoch;
        if (inserted) {
            result.header = child<Row>(*canvas, "server");
            result.header->key = name;
            result.header->setTabFocusKey("sidebar-server:" + name);
            result.header->title->setText(serverDisplayName(model, name));
            result.header->inlineSubtitle = true;
            result.header->emphasized = true;
            result.header->activate = [this](Row &row) {
                const auto buffer =
                    std::find_if(model.buffers.begin(), model.buffers.end(), [&](const auto &item) {
                        return item.second.server == row.key && item.second.kind == "server";
                    });
                execute(buffer == model.buffers.end() ? "server:" + row.key
                                                      : "buffer:" + buffer->first);
            };
            result.header->menu = [this](Row &row, std::optional<InputArea::PointerData> pointer) {
                networkMenu(row, pointer);
            };
            result.header->reveal = [this](Row &row) {
                if (!restoringHintFocus) {
                    discardHintScrollRestore();
                    scroll->requestScrollIntoView(&row);
                }
            };
            result.error = child<Row>(*canvas, "terminal");
            result.error->key = name;
            result.error->setTabFocusKey("sidebar-connect:" + name);
            result.error->error = true;
            result.error->title->setText("Reconnect");
            result.error->activate = [this](Row &row) {
                model.actions.push_back({"connect", {}, row.key, {}});
            };
            result.error->reveal = result.header->reveal;
            result.friendsHeader = child<Row>(*canvas);
            result.friendsHeader->title->setText("Friends");
            result.friendsHeader->setFocusable(false);
            result.friendsHeader->setHitTestVisible(false);
            result.friendsHeader->setExcludeSubtreeFromTabOrder(true);
            result.conversationsHeader = child<Row>(*canvas);
            result.conversationsHeader->title->setText("Conversations");
            result.conversationsHeader->setFocusable(false);
            result.conversationsHeader->setHitTestVisible(false);
            result.conversationsHeader->setExcludeSubtreeFromTabOrder(true);
        }
        return result;
    }

    void networkMenu(Row &row, std::optional<InputArea::PointerData> pointer) {
        serverMenu(model, popup, row, zoom, row.key, execute, pointer);
    }

    void moveRow(Row &row, int step, const InputArea::PointerData *event = nullptr) {
        const auto chat = model.buffers.find(row.key);
        const bool category = !row.unreadCountBadge;
        if (!row.reorder.enabled || hintsActive || (!category && chat == model.buffers.end()))
            return;
        const auto &rows = category ? presentedCategories : presentedChats;
        const auto eligible = [&](const Row &other) {
            if (&other == &row)
                return false;
            if (category)
                return true;
            const auto buffer = model.buffers.find(other.key);
            return buffer != model.buffers.end() && other.reorder.enabled &&
                   row.categoryHeader == other.categoryHeader &&
                   (row.categoryHeader || buffer->second.server == chat->second.server) &&
                   row.pinned == other.pinned &&
                   (row.pinned || row.friendNick == other.friendNick);
        };
        const auto move = [&](const Row &other, bool after) {
            model.actions.push_back({category ? "sidebar-category-move" : "sidebar-move-chat",
                                     row.key, other.key, after ? "after" : ""});
        };
        if (event)
            dropSidebarRow(rows, *scroll, *event, eligible, move);
        else
            stepSidebarRow(rows, row, step, eligible, move);
    }

    void enableReordering(Row &row) {
        row.reorder.step = [this, &row](int step) { moveRow(row, step); };
        row.reorder.drop =
            [this, &row](const InputArea::PointerData &event) { moveRow(row, 0, &event); };
    }

    void syncCategories() {
        for (const auto &category : model.settings.sidebar.categories) {
            auto &rows = categories[category.id];
            rows.members.clear();
            rows.collapsed = category.collapsed;
            rows.seen = epoch;
            if (!rows.header) {
                rows.header = child<Row>(*canvas, "chevron-down");
                rows.header->key = category.id;
                rows.header->setTabFocusKey("sidebar-category:" + category.id);
                rows.header->emphasized = true;
                rows.header->inlineSubtitle = true;
                rows.header->activate = [this](Row &row) {
                    model.actions.push_back({"sidebar-category-fold", row.key, {}, {}});
                };
                rows.header->menu = [this](Row &row, std::optional<InputArea::PointerData> pointer) {
                    const auto id = row.key;
                    auto options = menuEntry("Category", "folder");
                    options.children.push_back(menuEntry(
                        categories.at(id).collapsed ? "Expand" : "Collapse", "folder", 0));
                    options.children.push_back(menuEntry("Rename…", "pencil", 1));
                    addSidebarMoves(options, 2, 3);
                    options.children.push_back(menuEntry("Delete category (keep chats)", "trash", 4));
                    options.children.push_back(menuEntry("New category…", "folder-plus", 5));
                    popup.show(
                        row, zoom, {std::move(options)},
                        [this, id](std::size_t index) {
                            const auto found = categories.find(id);
                            if (found == categories.end())
                                return;
                            if (index == 0 || index == 4)
                                model.actions.push_back({index == 0 ? "sidebar-category-fold"
                                                                     : "sidebar-category-delete",
                                                         id, {}, {}});
                            else if (index == 1)
                                execute("sidebar-category-rename:" + id);
                            else if (index == 2 || index == 3)
                                moveRow(*found->second.header, index == 2 ? -1 : 1);
                            else if (index == 5)
                                execute("sidebar-category-create:");
                        },
                        pointer);
                };
                rows.header->reveal = [this](Row &row) { scroll->requestScrollIntoView(&row); };
                enableReordering(*rows.header);
            }
            auto &row = *rows.header;
            row.reorder.enabled = !hintsActive;
            row.setVisible(!hintsActive);
            row.setExcludeSubtreeFromTabOrder(hintsActive);
            row.title->setText(category.name);
            row.subtitle->setText(category.collapsed ? "Collapsed" : "Expanded");
            row.scratch.assign(category.name);
            row.scratch.append(category.collapsed ? "\nExpand category" : "\nCollapse category");
            row.tooltip(row.scratch);
            row.style(zoom);
        }
        std::erase_if(categories, [&](const auto &entry) {
            if (entry.second.seen == epoch)
                return false;
            canvas->removeChild(entry.second.header);
            return true;
        });
    }

    bool chatBefore(const Row *a, const Row *b) const {
        const auto left = conversations.at(a->key).pinRank;
        const auto right = conversations.at(b->key).pinRank;
        if (a->pinned != b->pinned)
            return a->pinned;
        if (!a->pinned && a->friendNick != b->friendNick)
            return a->friendNick;
        if (manual) {
            const auto l = manualRanks.find(a->key), r = manualRanks.find(b->key);
            const auto rankA = l == manualRanks.end() ? SIZE_MAX : l->second;
            const auto rankB = r == manualRanks.end() ? SIZE_MAX : r->second;
            if (rankA != rankB)
                return rankA < rankB;
        }
        if (left != right)
            return left < right;
        if (manual)
            return a->key < b->key;
        return chatActivityBefore(model.buffers.at(a->key), model.buffers.at(b->key));
    }

    void bufferMenu(Row &row, std::optional<InputArea::PointerData> pointer) {
        const std::string id = row.key;
        const auto buffer = model.buffers.find(id);
        if (buffer == model.buffers.end())
            return;
        const bool chat = buffer->second.kind == "channel" || buffer->second.kind == "query";
        const bool mute =
            effectiveNotificationLevel(model.settings, buffer->second) != NotificationLevel::Muted;
        const bool archive = !buffer->second.archived;
        const bool pinned =
            std::find(model.settings.pinnedBuffers.begin(), model.settings.pinnedBuffers.end(),
                      id) != model.settings.pinnedBuffers.end();
        std::vector<ContextMenuEntry> menu;
        menu.reserve(buffer->second.kind == "server" ? 3 : 5);
        constexpr std::size_t categoryMenuChoice = 1000;
        auto conversation = menuEntry("Conversation", "messages");
        conversation.children.push_back(menuEntry("Open conversation", "message-circle", 0));
        if (chat)
            conversation.children.push_back(menuEntry(archive ? "Archive" : "Unarchive",
                                                      archive ? "archive" : "archive-off", 5));
        if (chat) {
            conversation.children.push_back(
                menuEntry(pinned ? "Unpin chat" : "Pin chat", pinned ? "unpin" : "pin", 6));
            if (row.reorder.enabled)
                addSidebarMoves(conversation, 100, 101);
        }
        menu.push_back(std::move(conversation));
        auto history = menuEntry("History", "history");
        history.children.push_back(menuEntry("Load older messages", "history", 1));
        menu.push_back(std::move(history));
        auto notifications = menuEntry("Notifications", "bell");
        notifications.children.push_back(menuEntry("Mark read", "circle-check", 2));
        if (chat) {
            notifications.children.push_back(
                menuEntry(mute ? "Mute" : "Unmute", mute ? "bell-off" : "bell", 4));
            const auto selected = buffer->second.conversationNotificationLevel();
            const auto addLevel = [&](NotificationLevel level, std::string label) {
                auto entry = menuEntry(std::move(label), {}, 200 + static_cast<size_t>(level));
                entry.radio = true;
                entry.toggleState = selected == level ? 1 : 0;
                notifications.children.push_back(std::move(entry));
            };
            const auto network = networkNotificationLevel(model.settings, buffer->second.server);
            addLevel(NotificationLevel::Inherit,
                     "Use network default (" + std::string(notificationName(network)) + ")");
            for (auto level : notificationLevels)
                addLevel(level, std::string(notificationName(level)));
        }
        menu.push_back(std::move(notifications));
        std::vector<std::string> categoryChoices;
        if (chat) {
            auto category = menuEntry("Sidebar category", "folder");
            category.children.push_back(menuEntry("New category…", "folder-plus", 102));
            const auto current = model.settings.sidebar.membership.find(id);
            if (current != model.settings.sidebar.membership.end())
                category.children.push_back(menuEntry("Remove from category", "folder-minus", 103));
            for (const auto &group : model.settings.sidebar.categories) {
                if (current != model.settings.sidebar.membership.end() &&
                    current->second == group.id)
                    continue;
                category.children.push_back(menuEntry(group.name, "folder",
                                                      categoryMenuChoice + categoryChoices.size()));
                categoryChoices.push_back(group.id);
            }
            menu.push_back(std::move(category));
        }
        if (buffer->second.kind != "server") {
            ContextMenuEntry separator;
            separator.separator = true;
            menu.push_back(std::move(separator));
            menu.push_back(menuEntry("Close buffer", "x", 3));
        }
        popup.show(
            row, zoom, std::move(menu),
            [this, id, mute, archive, pinned,
             categoryChoices = std::move(categoryChoices)](std::size_t index) {
                const auto current = model.buffers.find(id);
                if (current == model.buffers.end())
                    return;
                if (index == 100 || index == 101) {
                    if (const auto found = conversations.find(id); found != conversations.end())
                        moveRow(*found->second.row, index == 100 ? -1 : 1);
                    return;
                }
                if (index == 102) {
                    execute("sidebar-category-create:" + id);
                    return;
                }
                if (index == 103 ||
                    (index >= categoryMenuChoice && index - categoryMenuChoice < categoryChoices.size())) {
                    model.actions.push_back(
                        {"sidebar-category-select", id,
                         index == 103 ? std::string{} : categoryChoices[index - categoryMenuChoice], {}});
                    return;
                }
                if (index >= 200 && index <= 205) {
                    const auto level = static_cast<NotificationLevel>(index - 200);
                    model.actions.push_back(
                        {"notification_buffer", id, std::string(notificationName(level)), {}});
                    return;
                }
                if (index == 6) {
                    if (current->second.kind == "channel" || current->second.kind == "query") {
                        model.actions.push_back({"pin_buffer", id, pinned ? "off" : "on", {}});
                    }
                    return;
                }
                if (index == 4 || index == 5) {
                    if (current->second.kind == "channel" || current->second.kind == "query")
                        model.actions.push_back({index == 4 ? "mute_buffer" : "archive_buffer",
                                                 id,
                                                 (index == 4 ? mute : archive) ? "on" : "off",
                                                 {}});
                    return;
                }
                if (index == 0)
                    execute("buffer:" + id);
                else if (index < 3 || (index == 3 && current->second.kind != "server"))
                    model.actions.push_back({index == 1   ? "history"
                                             : index == 2 ? "read"
                                                          : "close_buffer",
                                             id,
                                             {},
                                             {}});
            },
            pointer);
    }

    void refreshPreviews() {
        const float top = scroll->scrollOffset() - 64 * zoom;
        const float bottom = top + viewportHeight + 128 * zoom;
        for (auto &[id, conversation] : conversations) {
            auto &row = *conversation.row;
            if (!row.matched || row.y() + row.height() < top || row.y() > bottom)
                continue;
            auto found = model.buffers.find(id);
            if (found == model.buffers.end())
                continue;
            const auto &buffer = found->second;
            ui_logic::sidebarPreview(model, buffer, buffer.draft, row.preview);
            row.scratch.clear();
            row.scratch
                .append(buffer.kind == "server" ? serverDisplayName(model, buffer.server)
                                                : std::string_view(buffer.target))
                .append("\n")
                .append(serverDisplayName(model, buffer.server))
                .append("\n")
                .append(row.preview);
            if (buffer.kind == "query")
                row.scratch.append("\n").append(peerPresenceLabel(buffer.peerPresence));
            if (const auto unread = visibleUnreadCount(model.settings, buffer); unread > 0)
                row.scratch.append("\nUnread: ").append(std::to_string(unread));
            if (row.mentions)
                row.scratch.append("\nUnread mentions: ").append(std::to_string(row.mentions));
            if (row.muted)
                row.scratch.append("\nMuted");
            if (row.pinned)
                row.scratch.append("\nPinned");
            if (row.friendNick)
                row.scratch.append("\nFriend");
            if (row.pinnedCurrent)
                row.scratch.append("\nCurrent conversation (outside regular filters)");
            row.tooltip(row.scratch);
            row.paint();
        }
    }

    void orderChild(Node &node) {
        if (canvasOrder < canvas->children().size() &&
            canvas->children()[canvasOrder].get() != &node) {
            auto retained = canvas->removeChild(&node);
            canvas->insertChildAt(canvasOrder, std::move(retained));
        }
        ++canvasOrder;
    }

    void place(Row &row, float &y, float height, float indent = 0) {
        orderChild(row);
        row.allocatedMinimum = height;
        row.setPosition(indent, y);
        row.setSize(std::max(0.f, rowWidth - indent), height);
        y += height + 4 * zoom;
    }

    float conversationHeight() const {
        return std::max(
            {32.f, mode == SidebarMode::Compact ? rowWidth : 48 * zoom, nativeConversationHeight});
    }

    void layoutRows(Renderer &renderer) {
        nativeConversationHeight = 0;
        for (const auto &node : canvas->children()) {
            auto *row = dynamic_cast<Row *>(node.get());
            if (!row || !row->visible())
                continue;
            row->nativeMinimum = row->minimumHeight(renderer);
            if (row->unreadCountBadge)
                nativeConversationHeight = std::max(nativeConversationHeight, row->nativeMinimum);
        }
        float delta = 0;
        bool resized = false;
        for (const auto &node : canvas->children()) {
            if (!node->visible())
                continue;
            if (delta != 0)
                node->setPosition(node->x(), node->y() + delta);
            if (auto *row = dynamic_cast<Row *>(node.get())) {
                const float height = row->unreadCountBadge
                                         ? conversationHeight()
                                         : std::max(row->allocatedMinimum, row->nativeMinimum);
                const float change = height - row->height();
                if (change != 0) {
                    row->setSize(row->width(), height);
                    delta += change;
                    resized = true;
                }
            }
        }
        if (!resized)
            return;
        // Adjust only heights and positions: retained order, gaps and focus stay intact.
        canvas->setSize(canvas->width(), canvas->height() + delta);
        if (hintsActive) {
            hintMaxScroll = std::max(0.f, canvas->height() - viewportHeight);
            hintScrollPosition = std::clamp(hintScrollPosition, 0.f, hintMaxScroll);
            scroll->requestScrollToOffset(hintScrollPosition);
        }
        refreshPreviews();
    }

    void placeGroup(const std::string &name, Group &group, float &y, std::size_t &matched) {
        const auto network = model.networks.find(name);
        const Network *net = network == model.networks.end() ? nullptr : &network->second;
        const bool expanded = mode == SidebarMode::Expanded;
        const bool details = expanded && !hintsActive;
        group.header->setVisible(details);
        group.header->setExcludeSubtreeFromTabOrder(!details || !expandedInteractive);
        const std::string_view state = net ? std::string_view(net->state) : "Disconnected";
        if (group.state != state) {
            group.state = state;
            group.header->subtitle->setText(state);
        }
        const auto caption = serverDisplayName(model, name);
        group.header->title->setText(caption);
        group.header->scratch.assign(caption);
        group.header->scratch.append(" · Open server or connection settings\n");
        group.header->scratch.append(net ? net->state : "Disconnected");
        group.header->tooltip(group.header->scratch);
        group.header->error = net && !net->error.empty();
        group.header->style(zoom);
        if (details)
            place(*group.header, y, std::max(32.f, 36 * zoom));
        const bool hasError = details && net && !net->error.empty();
        group.error->setVisible(hasError);
        group.error->setExcludeSubtreeFromTabOrder(!hasError || !expandedInteractive);
        if (hasError) {
            group.error->title->setText(
                net->state == "Disconnected" || net->state == "Failed" ? "Connect" : "Reconnect");
            group.error->subtitle->setText(net->error);
            group.error->tooltip(net->error);
            group.error->style(zoom);
            place(*group.error, y, std::max(32.f, 54 * zoom), 16 * zoom);
        }
        if (group.orderDirty) {
            group.order.clear();
            group.order.reserve(group.buffers.size());
            for (auto &[id, row] : group.buffers)
                group.order.push_back(row);
            std::sort(group.order.begin(), group.order.end(),
                      [this](const Row *a, const Row *b) { return chatBefore(a, b); });
            group.orderDirty = false;
        }
        bool friendsPlaced = false, conversationsPlaced = false;
        for (auto *row : group.order) {
            if (!row->matched || row->pinnedCurrent || row->categoryHeader)
                continue;
            if (row->friendNick && !row->pinned && !friendsPlaced) {
                friendsPlaced = true;
                if (details) {
                    group.friendsHeader->style(zoom);
                    place(*group.friendsHeader, y, std::max(28.f, 28 * zoom), 4 * zoom);
                }
            }
            if (friendsPlaced && !row->friendNick && !conversationsPlaced) {
                conversationsPlaced = true;
                if (details) {
                    group.conversationsHeader->style(zoom);
                    place(*group.conversationsHeader, y, std::max(28.f, 28 * zoom), 4 * zoom);
                }
            }
            ++matched;
            presentedChats.push_back(row);
            place(*row, y, conversationHeight(), expanded ? 4 * zoom : 0);
        }
        group.friendsHeader->setVisible(details && friendsPlaced);
        group.conversationsHeader->setVisible(details && conversationsPlaced);
        y += 6 * zoom;
    }

    void layoutFilters(Renderer &renderer) {
        const bool expanded = mode == SidebarMode::Expanded;
        const bool shortHeader = owner.height() < 360 * zoom;
        const float searchHeight = std::max(32.f, (shortHeader ? 36.f : 40.f) * zoom);
        const float filterHeight = std::max(32.f, 32 * zoom);
        const float filterTop = searchHeight + 8 * zoom;
        const float available = filterHeader->width();
        const std::array buttons{all, unread, dms, archived};
        compactFilter->setFontSize(12 * zoom);
        for (const auto &node : compactFilter->children())
            if (auto *label = dynamic_cast<Label *>(node.get()))
                labelFont(*label, 12 * zoom);
        compactFilter->setHorizontalPadding(8 * zoom);
        compactFilter->setGlyphSize(12 * zoom);
        compactFilter->setRadius(themeCornerRadius());
        search->setVisible(expanded);
        search->setExcludeSubtreeFromTabOrder(!expanded || !expandedInteractive);
        searchIcon->setVisible(expanded);
        searchIcon->setPosition(10 * zoom, (searchHeight - 18 * zoom) / 2);
        searchIcon->setSize(18 * zoom, 18 * zoom);
        search->setPosition(0, 0);
        search->setControlHeight(searchHeight);
        search->setHorizontalPadding(34 * zoom);
        search->setFrameRadius(themeCornerRadius());
        search->setFontSize(14 * zoom);
        search->setFontFamily(themeUiFont().family);
        search->setFontFeatures(themeUiFont().features);
        search->setFontWeight(themeUiFont().weight);
        for (auto *button : buttons) {
            button->setPadding(0, 6 * zoom);
            button->setControlHeight(filterHeight);
            button->setRadius(themeCornerRadius());
            labelFont(*button->label(), 12 * zoom);
        }
        if (!expanded) {
            compactFilter->setVisible(true);
            compactFilter->setExcludeSubtreeFromTabOrder(false);
            compactFilter->setPosition(0, 0);
            compactFilter->setSize(available, searchHeight);
            compactFilter->setControlHeight(searchHeight);
            for (auto *button : buttons) {
                button->setVisible(false);
                button->setExcludeSubtreeFromTabOrder(true);
            }
            return;
        }
        if (measuredFilterScale != zoom || measuredFilterRenderScale != renderer.renderScale() ||
            measuredFilterGeneration != renderer.textMetricsGeneration() ||
            measuredFilterFont != all->label()->font() || measuredArchiveUnread != archivedUnread) {
            measuredFilterScale = zoom;
            measuredFilterRenderScale = renderer.renderScale();
            measuredFilterGeneration = renderer.textMetricsGeneration();
            measuredFilterFont = all->label()->font();
            measuredArchiveUnread = archivedUnread;
            for (std::size_t i = 0; i < buttons.size(); ++i) {
                const auto *label = buttons[i]->label();
                filterWidths[i] =
                    std::ceil(renderer.measureText(label->text(), label->fontSize(), label->font())
                                  .width) +
                    12 * zoom;
            }
        }
        const float gap = 6 * zoom;
        const float required =
            filterWidths[0] + filterWidths[1] + filterWidths[2] + filterWidths[3] + 3 * gap;
        const bool tabsFit = !shortHeader && required <= available;
        float selectorWidth = available;
        if (shortHeader)
            selectorWidth = std::min(available, std::max(96 * zoom, filterWidths[3] + 20 * zoom));
        search->setSize(shortHeader ? std::max(0.f, available - selectorWidth - gap) : available,
                        searchHeight);
        compactFilter->setVisible(!tabsFit);
        compactFilter->setExcludeSubtreeFromTabOrder(tabsFit);
        if (!tabsFit) {
            const float selectorHeight = shortHeader ? searchHeight : filterHeight;
            compactFilter->setPosition(shortHeader ? available - selectorWidth : 0,
                                       shortHeader ? 0 : filterTop);
            compactFilter->setSize(selectorWidth, selectorHeight);
            compactFilter->setControlHeight(selectorHeight);
        }
        float x = 0;
        for (std::size_t i = 0; i < buttons.size(); ++i) {
            auto *button = buttons[i];
            button->setVisible(tabsFit);
            button->setExcludeSubtreeFromTabOrder(!tabsFit || !expandedInteractive);
            button->setPosition(x, filterTop);
            button->setSize(filterWidths[i], filterHeight);
            x += filterWidths[i] + gap;
        }
    }

    void sync(std::string_view selected, std::string_view focused, float width, float height,
              float scale, SidebarMode effectiveMode) {
        zoom = scale;
        if (mode != effectiveMode)
            owner.markLayoutDirty();
        mode = effectiveMode;
        const bool expanded = mode == SidebarMode::Expanded;
        owner.setVisible(mode != SidebarMode::Hidden);
        owner.setExcludeSubtreeFromTabOrder(mode == SidebarMode::Hidden);
        if (selectedServer != selected) {
            resetViewScroll();
            hintScroll = hintScrollPosition = 0;
            selectedServer.assign(selected);
        }
        if (mode == SidebarMode::Hidden) {
            resetScrollbar();
            return;
        }
        if (scrollbar->opacity() > 0 && scrollbarCanShow()) {
            const bool captured = scrollbarHasCapture();
            if (captured != scrollbarCaptured)
                updateScrollbarIdle(captured);
        }
        ++epoch;
        const bool shortHeader = height < 360 * scale;
        int unreadInArchive = 0;
        for (const auto &[id, buffer] : model.buffers)
            if (buffer.archived && buffer.server == selected &&
                (buffer.kind == "channel" || buffer.kind == "query")) {
                const auto unread = visibleUnreadCount(model.settings, buffer);
                unreadInArchive += unread > 0 ? unread : ui_logic::unreadMentionCount(model, buffer);
            }
        if (archivedUnread != unreadInArchive) {
            archivedUnread = unreadInArchive;
            const auto label = archivedUnread ? "Archived · " + std::to_string(archivedUnread)
                                              : std::string("Archived");
            archived->setText(label);
            compactFilter->setOptions({"All", "Unread", "DMs", label});
        }
        const float padding = (expanded ? 8.f : 4.f) * scale;
        const float verticalPadding = padding;
        const float inner = std::max(0.f, width - 2 * padding);
        const float searchHeight = std::max(32.f, (shortHeader ? 36.f : 40.f) * scale);
        const float filterHeight = std::max(32.f, 32 * scale);
        const float filterTop = searchHeight + 8 * scale;
        const float headerHeight =
            expanded ? (shortHeader ? searchHeight : filterTop + filterHeight) : searchHeight;
        const float listTop = verticalPadding + headerHeight + 8 * scale;
        const float cueSize = 12 * scale;
        viewportHeight = std::max(0.f, height - cueSize - listTop);
        moreBelow->setPosition((width - cueSize) / 2, height - cueSize);
        moreBelow->setSize(cueSize, cueSize);
        moreBelow->setColor(withAlpha(themeForegroundColor("on_surface_variant"), .68f));
        scroll->setPosition(padding, listTop);
        scroll->setSize(inner, viewportHeight);
        scroll->setScrollbarVisible(expanded);
        scroll->setReserveScrollbarGutter(expanded);
        scroll->setContentScale(scale);
        rowWidth = expanded ? std::max(0.f, inner - scroll->scrollbarGutter()) : inner;
        const float headerWidth = inner;
        filterHeader->setVisible(true);
        filterHeader->setExcludeSubtreeFromTabOrder(false);
        filterHeader->setPosition(padding, verticalPadding);
        filterHeader->setSize(headerWidth, headerHeight);
        compactFilter->setSelectedIndexSilently(filter == ui_logic::SidebarFilter::Unread     ? 1
                                                : filter == ui_logic::SidebarFilter::Dms      ? 2
                                                : filter == ui_logic::SidebarFilter::Archived ? 3
                                                                                              : 0);
        for (auto [button, value] : {std::pair{all, ui_logic::SidebarFilter::All},
                                     std::pair{unread, ui_logic::SidebarFilter::Unread},
                                     std::pair{dms, ui_logic::SidebarFilter::Dms},
                                     std::pair{archived, ui_logic::SidebarFilter::Archived}})
            button->setSelected(filter == value);
        syncCategories();
        for (auto it = conversations.begin(); it != conversations.end();) {
            const auto buffer = model.buffers.find(it->first);
            if (buffer == model.buffers.end() || buffer->second.kind == "server") {
                groups.at(it->second.server).buffers.erase(it->first);
                groups.at(it->second.server).orderDirty = true;
                canvas->removeChild(it->second.row);
                it = conversations.erase(it);
            } else
                ++it;
        }
        for (const auto &server : model.servers)
            group(server.name);
        for (const auto &[name, network] : model.networks)
            group(name);
        const auto &order = model.settings.sidebar.conversations;
        if (manual != model.settings.sidebar.manualOrder ||
            (manual && cachedManualOrder != order)) {
            manual = model.settings.sidebar.manualOrder;
            manualRanks.clear();
            if (manual) {
                cachedManualOrder = order;
                for (std::size_t i = 0; i < order.size(); ++i)
                    manualRanks.emplace(order[i], i);
            }
            for (auto &[name, value] : groups)
                value.orderDirty = true;
        }
        if (cachedPins != model.settings.pinnedBuffers) {
            cachedPins = model.settings.pinnedBuffers;
            pinRanks.clear();
            for (std::size_t i = 0; i < cachedPins.size(); ++i)
                pinRanks.emplace(cachedPins[i], i);
        }
        const bool foolRulesChanged = cachedFoolRules != model.settings.foolRules;
        if (foolRulesChanged)
            cachedFoolRules = model.settings.foolRules;
        const bool friendRulesChanged = cachedFriends != model.settings.friends;
        if (friendRulesChanged)
            cachedFriends = model.settings.friends;
        Row *pinnedCurrent = nullptr;
        for (const auto &[id, buffer] : model.buffers) {
            auto &target = group(buffer.server);
            if (buffer.kind == "server")
                continue;
            auto it = conversations.find(id);
            const bool inserted = it == conversations.end();
            if (inserted) {
                Conversation value{};
                value.server = buffer.server;
                it = conversations.emplace(id, std::move(value)).first;
            }
            auto &conversation = it->second;
            if (inserted) {
                conversation.row = child<Row>(*canvas, "type", true);
                conversation.row->enableIndicators();
                conversation.row->unreadCountBadge = true;
                conversation.row->key = id;
                conversation.row->setTabFocusKey("buffer:" + id);
                conversation.row->activate = [this](Row &row) {
                    if (model.buffers.contains(row.key))
                        execute("buffer:" + row.key);
                };
                conversation.row->menu = [this](Row &row,
                                                std::optional<InputArea::PointerData> pointer) {
                    bufferMenu(row, pointer);
                };
                conversation.row->reveal = [this](Row &row) {
                    if (!restoringHintFocus) {
                        discardHintScrollRestore();
                        scroll->requestScrollIntoView(&row);
                    }
                };
                enableReordering(*conversation.row);
                target.buffers.emplace(id, conversation.row);
                target.orderDirty = true;
            } else if (conversation.server != buffer.server) {
                groups.at(conversation.server).buffers.erase(id);
                groups.at(conversation.server).orderDirty = true;
                target.buffers.emplace(id, conversation.row);
                conversation.server = buffer.server;
                target.orderDirty = true;
            }
            auto &row = *conversation.row;
            const auto rank = pinRanks.find(id);
            const auto pinRank = rank == pinRanks.end() ? SIZE_MAX : rank->second;
            if (conversation.lastChatTimestamp != buffer.lastChatTimestamp ||
                conversation.lastChatSequence != buffer.lastChatSequence ||
                conversation.lastChatTime != buffer.lastChatTime ||
                conversation.pinRank != pinRank) {
                conversation.lastChatTimestamp = buffer.lastChatTimestamp;
                conversation.lastChatSequence = buffer.lastChatSequence;
                conversation.lastChatTime = buffer.lastChatTime;
                conversation.pinRank = pinRank;
                target.orderDirty = true;
            }
            const auto caption = buffer.kind == "search" ? std::string_view("Search")
                                 : !buffer.profileName.empty() ? std::string_view(buffer.profileName)
                                                               : std::string_view(buffer.target);
            const bool isTarget = buffer.kind == "channel" || buffer.kind == "query";
            CategoryRows *category = nullptr;
            if (!hintsActive && isTarget) {
                const auto member = model.settings.sidebar.membership.find(id);
                if (member != model.settings.sidebar.membership.end()) {
                    const auto found = categories.find(member->second);
                    if (found != categories.end())
                        category = &found->second;
                }
            }
            row.categoryHeader = category ? category->header : nullptr;
            row.title->setText(caption);
            row.draft = !buffer.draft.empty();
            const bool muted =
                effectiveNotificationLevel(model.settings, buffer) == NotificationLevel::Muted;
            if (row.muted != muted || row.pinned != (conversation.pinRank != SIZE_MAX))
                row.markLayoutDirty();
            row.muted = muted;
            row.pinned = conversation.pinRank != SIZE_MAX;
            row.avatarOnly = !expanded;
            const auto network = model.networks.find(buffer.server);
            const std::string_view mapping = network == model.networks.end()
                                                 ? std::string_view{"rfc1459"}
                                                 : std::string_view(network->second.caseMapping);
            if (inserted || friendRulesChanged || conversation.friendTarget != buffer.target ||
                conversation.caseMapping != mapping || (row.friendNick && buffer.kind != "query")) {
                const bool friendNick =
                    buffer.kind == "query" && isFriend(model, buffer.server, buffer.target);
                if (row.friendNick != friendNick) {
                    target.orderDirty = true;
                    row.friendNick = friendNick;
                    row.markLayoutDirty();
                }
                conversation.friendTarget = buffer.target;
            }
            if (conversation.unread != buffer.unread ||
                conversation.size != buffer.messages.size() ||
                conversation.revision != buffer.messagesRevision ||
                conversation.readMarker != buffer.readMarker ||
                conversation.caseMapping != mapping || foolRulesChanged) {
                conversation.unread = buffer.unread;
                conversation.size = buffer.messages.size();
                conversation.revision = buffer.messagesRevision;
                conversation.readMarker = buffer.readMarker;
                conversation.caseMapping = mapping;
                row.mentions = ui_logic::unreadMentionCount(model, buffer);
            }
            const bool decluttered =
                !hintsActive && ui_logic::sidebarDecluttered(model, buffer, id == focused,
                                                             row.pinned, row.mentions > 0);
            const auto matchingFilter = filter == ui_logic::SidebarFilter::Unread && row.mentions
                                            ? ui_logic::SidebarFilter::All
                                            : filter;
            const bool filterMatch =
                !hintsActive && !decluttered &&
                (category ? !category->collapsed : buffer.server == selected) &&
                (expanded || isTarget) &&
                ui_logic::sidebarMatches(model.settings, buffer, search->value(), matchingFilter,
                                         serverDisplayName(model, buffer.server));
            const bool pin =
                !buffer.archived && filter != ui_logic::SidebarFilter::Archived && id == focused;
            row.pinnedCurrent = !hintsActive && pin && !filterMatch;
            row.matched = hintsActive
                              ? !buffer.archived && buffer.server == selected && isTarget &&
                                    std::binary_search(hintCandidates.begin(),
                                                       hintCandidates.begin() + hintCount, id)
                              : filterMatch || pin;
            row.reorder.enabled = manual && isTarget && filterMatch;
            if (row.pinnedCurrent) {
                pinnedCurrent = &row;
                row.subtitle->setText("Current");
            } else if (category) {
                row.subtitle->setText(serverDisplayName(model, buffer.server));
                if (filterMatch)
                    category->members.push_back(&row);
            } else {
                row.subtitle->setText(buffer.kind == "query"
                                          ? peerPresenceLabel(buffer.peerPresence)
                                          : "");
            }
            row.setVisible(row.matched);
            row.setExcludeSubtreeFromTabOrder(!row.matched);
            row.syncAvatar(isTarget && model.settings.avatars
                               ? std::string_view(buffer.avatarPath)
                               : std::string_view{},
                           isTarget ? std::string_view(buffer.target) : caption);
            const auto unread = visibleUnreadCount(model.settings, buffer);
            row.emphasized = unread > 0 || row.mentions > 0;
            row.badge->setText(countBadge(unread, row.mentions, expanded ? 0 : 9));
            row.style(scale, id == focused);
        }
        if (!hintsActive) {
            if (pinnedCurrent) {
                if (lastPinnedBuffer != pinnedCurrent->key) {
                    if (!hintScrollRestorePending)
                        revealFocused = true;
                    lastPinnedBuffer = pinnedCurrent->key;
                }
            } else
                lastPinnedBuffer.clear();
        }
        for (auto it = groups.begin(); it != groups.end();) {
            if (it->second.seen != epoch) {
                canvas->removeChild(it->second.header);
                canvas->removeChild(it->second.error);
                canvas->removeChild(it->second.friendsHeader);
                canvas->removeChild(it->second.conversationsHeader);
                it = groups.erase(it);
            } else
                ++it;
        }
        float y = 0;
        canvasOrder = 0;
        presentedChats.clear();
        presentedCategories.clear();
        std::size_t matched = 0;
        if (pinnedCurrent)
            place(*pinnedCurrent, y, conversationHeight(), expanded ? 4 * zoom : 0);
        for (auto &[name, value] : groups) {
            if (name == selected) {
                placeGroup(name, value, y, matched);
                continue;
            }
            for (auto *row :
                 {value.header, value.error, value.friendsHeader, value.conversationsHeader}) {
                row->setVisible(false);
                row->setExcludeSubtreeFromTabOrder(true);
            }
        }
        if (!hintsActive) {
            for (const auto &category : model.settings.sidebar.categories) {
                auto &rows = categories.at(category.id);
                presentedCategories.push_back(rows.header);
                place(*rows.header, y, std::max(32.f, 36 * zoom));
                std::sort(rows.members.begin(), rows.members.end(),
                          [this](const Row *a, const Row *b) { return chatBefore(a, b); });
                for (auto *row : rows.members) {
                    ++matched;
                    presentedChats.push_back(row);
                    place(*row, y, conversationHeight(), expanded ? 4 * zoom : 0);
                }
                y += 6 * zoom;
            }
        }
        const bool hasSelected = groups.contains(selectedServer);
        const bool noNetworks = groups.empty();
        const bool showEmpty = expanded && !hintsActive && !matched && presentedCategories.empty();
        empty->setVisible(showEmpty);
        const bool showClear =
            showEmpty && (!search->value().empty() || filter != ui_logic::SidebarFilter::All);
        clear->setVisible(showClear);
        clear->setExcludeSubtreeFromTabOrder(!showClear || !expandedInteractive);
        if (showEmpty) {
            orderChild(*empty);
            const char *filterName = filter == ui_logic::SidebarFilter::Unread     ? "Unread"
                                     : filter == ui_logic::SidebarFilter::Dms      ? "DMs"
                                     : filter == ui_logic::SidebarFilter::Archived ? "Archived"
                                                                                   : "All";
            empty->setText(
                noNetworks ? "Your conversations live here. Add a network from the "
                             "BlastIRC application menu."
                : !hasSelected
                    ? (pinnedCurrent ? "No other conversations are shown for this network "
                                       "selection. Show Networks to choose a network."
                                     : "Show Networks to select a network.")
                : !showClear && model.settings.sidebar.hideMuted.contains(selectedServer)
                    ? "No conversations shown. Use the quick switcher to find hidden chats."
                : !showClear ? "No conversations yet. Join a channel with /join #channel."
                    : std::string(pinnedCurrent ? "No other conversations match "
                                                : "No conversations match ") +
                          filterName + (search->value().empty() ? "." : " and this search."));
            labelFont(*empty, 13 * scale);
            empty->setColor(themePairedForeground(themeForegroundColor("background"),
                                                  themeForegroundColor("on_surface_variant")));
            empty->setMaxWidth(rowWidth);
            empty->setPosition(0, y);
            y += 78 * scale;
            if (showClear) {
                orderChild(*clear);
                clear->setPosition(0, y);
                const float clearHeight = std::max(32.f, 34 * scale);
                clear->setSize(rowWidth, clearHeight);
                clear->setControlHeight(clearHeight);
                clear->setRadius(themeCornerRadius());
                clear->setFontSize(13 * scale);
                clear->label()->setFontFamily(themeUiFont().family);
                clear->label()->setFontFeatures(themeUiFont().features);
                clear->label()->setFontWeight(themeUiFont().weight);
                y += clearHeight + 4 * scale;
            }
        }
        canvas->setSize(rowWidth, y);
        if (hintsActive) {
            hintMaxScroll = std::max(0.f, y - viewportHeight);
            const float bounded = std::clamp(hintScrollPosition, 0.f, hintMaxScroll);
            if (bounded != hintScrollPosition) {
                hintScrollPosition = bounded;
                scroll->requestScrollToOffset(bounded);
            }
        }
        if (hintScrollRestorePending && !hintsActive) {
            hintNormalGeometryReady = true;
            scroll->requestScrollIntoView(nullptr);
            scroll->requestScrollToOffset(hintScroll);
        }
        if (revealFocused && !hintsActive) {
            const auto row = conversations.find(std::string(focused));
            if (row != conversations.end() && row->second.row->matched)
                scroll->requestScrollIntoView(row->second.row);
            revealFocused = false;
        }
        refreshPreviews();
    }
};

Sidebar::Sidebar(Model &model, std::function<void(std::string)> execute)
    : impl_(std::make_unique<Impl>(*this, model, std::move(execute))) {
    setClipChildren(true);
}
Sidebar::~Sidebar() = default;
void Sidebar::doLayout(Renderer &renderer) {
    impl_->layoutFilters(renderer);
    impl_->layoutRows(renderer);
    impl_->layingOutScroll = true;
    Node::doLayout(renderer);
    impl_->layingOutScroll = false;
    impl_->updateScrollCue();
    impl_->updateScrollbar();
    if (impl_->hintsActive) {
        impl_->hintMaxScroll = impl_->scroll->maxScrollOffset();
        impl_->hintScrollPosition =
            std::clamp(impl_->hintScrollPosition, 0.f, impl_->hintMaxScroll);
    } else if (impl_->hintScrollRestorePending && impl_->hintNormalGeometryReady) {
        const float restored = std::clamp(impl_->hintScroll, 0.f, impl_->scroll->maxScrollOffset());
        if (std::abs(impl_->scroll->scrollOffset() - restored) < .01f)
            impl_->hintScrollRestorePending = false;
    }
}
void Sidebar::sync(std::string_view selectedServer, std::string_view focusedBuffer, float width,
                   float height, float scale, SidebarMode effectiveMode) {
    impl_->sync(selectedServer, focusedBuffer, width, height, scale, effectiveMode);
}
void Sidebar::setInteractionMode(SidebarMode mode, const std::function<void(Node &)> &retire) {
    auto &s = *impl_;
    s.expandedInteractive = mode == SidebarMode::Expanded;
    for (auto *control :
         std::array<Node *, 6>{s.search, s.all, s.unread, s.dms, s.archived, s.clear})
        expandedInteraction(*control, s.expandedInteractive, retire);
    for (auto &[name, group] : s.groups)
        for (auto *control : {group.header, group.error})
            expandedInteraction(*control, s.expandedInteractive, retire);
    if (!s.expandedInteractive) {
        expandedInteraction(*s.scrollbar, false, retire);
        s.resetScrollbar();
    }
}
void Sidebar::setHintCandidates(std::span<const std::string_view> buffers) {
    auto &s = *impl_;
    if (!s.hintsActive) {
        if (!s.hintScrollRestorePending)
            s.hintScroll = s.scroll->scrollOffset();
        s.hintScrollRestorePending = false;
        s.hintNormalGeometryReady = false;
        s.hintScrollPosition = s.hintScroll;
        s.hintsActive = true;
    } else
        s.hintScrollPosition = 0;
    s.hintCount = buffers.size();
    if (s.hintCandidates.size() < s.hintCount)
        s.hintCandidates.resize(s.hintCount);
    std::size_t matched = 0;
    for (std::size_t i = 0; i < s.hintCount; ++i) {
        s.hintCandidates[i].assign(buffers[i]);
        const auto buffer = s.model.buffers.find(s.hintCandidates[i]);
        if (buffer != s.model.buffers.end() && !buffer->second.archived &&
            buffer->second.server == s.selectedServer &&
            (buffer->second.kind == "channel" || buffer->second.kind == "query"))
            ++matched;
    }
    std::sort(s.hintCandidates.begin(), s.hintCandidates.begin() + s.hintCount);
    const float contentHeight = matched * (s.conversationHeight() + 4 * s.zoom) + 6 * s.zoom;
    s.hintMaxScroll = std::max(0.f, contentHeight - s.viewportHeight);
    s.hintScrollPosition = std::clamp(s.hintScrollPosition, 0.f, s.hintMaxScroll);
    s.scroll->requestScrollIntoView(nullptr);
    s.scroll->requestScrollToOffset(s.hintScrollPosition);
    s.hintRectCache.clear();
    markLayoutDirty();
}
void Sidebar::clearHintCandidates(bool committed) {
    auto &s = *impl_;
    if (!s.hintsActive)
        return;
    s.hintsActive = false;
    s.restoringHintFocus = !committed;
    s.hintScrollRestorePending = !committed;
    s.hintNormalGeometryReady = false;
    s.hintCount = 0;
    s.hintRectCache.clear();
    if (committed)
        s.revealFocused = true;
    else {
        s.scroll->requestScrollIntoView(nullptr);
        s.scroll->requestScrollToOffset(s.hintScroll);
    }
    markLayoutDirty();
}
bool Sidebar::finishHintFocusRestore() {
    auto &s = *impl_;
    if (!s.restoringHintFocus)
        return false;
    s.restoringHintFocus = false;
    if (!s.hintScrollRestorePending)
        return false;
    s.scroll->requestScrollIntoView(nullptr);
    s.scroll->requestScrollToOffset(s.hintScroll);
    markLayoutDirty();
    return true;
}
void Sidebar::cancelHintScrollRestore() { impl_->discardHintScrollRestore(); }
void Sidebar::scrollHintCandidates(float logicalDelta) {
    auto &s = *impl_;
    if (!s.hintsActive)
        return;
    s.hintScrollPosition = std::clamp(s.hintScrollPosition + logicalDelta, 0.f, s.hintMaxScroll);
    s.scroll->requestScrollToOffset(s.hintScrollPosition);
    markLayoutDirty();
}
std::span<const SidebarHintRect> Sidebar::hintRects() const {
    auto &s = *impl_;
    s.hintRectCache.clear();
    if (!s.hintsActive)
        return s.hintRectCache;
    s.hintRectCache.reserve(s.hintCount);
    float viewLeft, viewTop, viewRight, viewBottom;
    Node::transformedBounds(s.scroll, viewLeft, viewTop, viewRight, viewBottom);
    for (const auto &[id, conversation] : s.conversations) {
        const auto &row = *conversation.row;
        if (!row.visible() || !row.matched)
            continue;
        float left, top, right, bottom;
        Node::transformedBounds(&row, left, top, right, bottom);
        left = std::max(left, viewLeft);
        top = std::max(top, viewTop);
        right = std::min(right, viewRight);
        bottom = std::min(bottom, viewBottom);
        if (right > left && bottom > top)
            s.hintRectCache.push_back({row.key, left, top, right - left, bottom - top});
    }
    return s.hintRectCache;
}
void Sidebar::remapBuffer(std::string_view oldId, std::string_view newId) {
    auto &s = *impl_;
    ++s.popup.generation;
    if (s.popup.open && popupContext())
        popupContext()->closeSelectDropdown();
    s.popup.open = false;
    if (oldId != newId) {
        s.presentedChats.clear();
        s.hintRectCache.clear();
        if (s.lastPinnedBuffer == oldId)
            s.lastPinnedBuffer.assign(newId);
        for (std::size_t i = 0; i < s.hintCount; ++i)
            if (s.hintCandidates[i] == oldId)
                s.hintCandidates[i].assign(newId);
        auto begin = s.hintCandidates.begin();
        auto end = begin + s.hintCount;
        std::sort(begin, end);
        s.hintCount = std::unique(begin, end) - begin;
        auto source = s.conversations.find(std::string(oldId));
        auto target = s.conversations.find(std::string(newId));
        if (source != s.conversations.end()) {
            s.groups.at(source->second.server).orderDirty = true;
            if (target != s.conversations.end())
                s.groups.at(target->second.server).orderDirty = true;
            if (target != s.conversations.end() && target->second.row->focused()) {
                s.groups.at(source->second.server).buffers.erase(source->first);
                s.canvas->removeChild(source->second.row);
                s.conversations.erase(source);
            } else {
                if (target != s.conversations.end()) {
                    s.groups.at(target->second.server).buffers.erase(target->first);
                    s.canvas->removeChild(target->second.row);
                    s.conversations.erase(target);
                }
                s.groups.at(source->second.server).buffers.erase(source->first);
                auto retained = s.conversations.extract(source);
                retained.key() = newId;
                auto &conversation = s.conversations.insert(std::move(retained)).position->second;
                conversation.row->key = newId;
                conversation.row->setTabFocusKey("buffer:" + std::string(newId));
                s.groups.at(conversation.server).buffers.emplace(newId, conversation.row);
            }
        }
    }
    const auto row = s.conversations.find(std::string(newId));
    const auto buffer = s.model.buffers.find(std::string(newId));
    if (row != s.conversations.end() && buffer != s.model.buffers.end())
        row->second.row->title->setText(buffer->second.target);
}

struct People::Impl final : VirtualListAdapter {
    struct Member {
        std::string name, prefix, account, lower, title, tooltip;
        bool away = false, friendNick = false, colorOverride = false;
        double arrived = 0;
        std::uint32_t hash = 2166136261u;
        std::uint64_t key = 0, revision = 1, seen = 0;
        Color color{}, avatarColor{};
    };
    People &owner;
    Model &model;
    std::function<void(std::string)> execute;
    std::function<void(SidebarMenuInvocation)> menu;
    Label *heading = nullptr, *count = nullptr, *empty = nullptr;
    Node *header = nullptr;
    LucideIcon *peopleIcon = nullptr;
    RectNode *divider = nullptr;
    InputArea *navigation = nullptr;
    VirtualListView *list = nullptr;
    std::map<std::string, Member> members;
    std::vector<Member *> order;
    std::vector<const Member *> sourceOrder;
    std::string buffer, keyboardNick;
    std::uint64_t epoch = 0, nextKey = 0, visualRevision = 0;
    float zoom = 1, lastRadius = -1, lastWidth = 0, lastHeight = 0;
    std::uint64_t lastThemeRevision = 0;
    std::string lastFont, lastFeatures, lastAvatarStyle;
    FontWeight lastWeight = FontWeight::Normal;
    bool lastAvatars = false;
    decltype(Settings::friends) cachedFriends;
    decltype(Settings::nickColors) cachedNickColors;
    std::string cachedFriendMapping, cachedNickPalette;
    bool animateArrivals = false, fadingArrivals = false;
    SidebarMode mode = SidebarMode::Hidden;

    Impl(People &node, Model &value, std::function<void(std::string)> command,
         std::function<void(SidebarMenuInvocation)> contextMenu)
        : owner(node), model(value), execute(std::move(command)), menu(std::move(contextMenu)) {
        header = child<Node>(owner);
        peopleIcon = child<LucideIcon>(*header, "users");
        peopleIcon->setHitTestVisible(false);
        heading = child<Label>(*header);
        heading->setText("People");
        count = child<Label>(*header);
        count->setText("0 members");
        for (auto *label : {heading, count}) {
            label->setMaxLines(1);
            label->setEllipsize(TextEllipsize::End);
            label->setUseMarkup(false);
            label->setHitTestVisible(false);
            label->setBaselineMode(LabelBaselineMode::TextFixedHeight);
        }
        divider = child<RectNode>(*header);
        divider->setHitTestVisible(false);
        navigation = child<InputArea>(owner);
        navigation->setFocusable(true);
        navigation->setRetainsFocusOnPointerRelease(true);
        navigation->setTabFocusKey("people-members");
        navigation->setTooltip(
            "Channel members. Arrow keys select; Enter inserts a nick; Menu opens member actions.");
        navigation->setOnFocusGain([this] {
            if (keyboardNick.empty() && !order.empty())
                keyboardNick = order.front()->name;
            refreshKeyboard();
        });
        navigation->setOnFocusLoss([this] { refreshKeyboard(); });
        navigation->setOnKeyDown([this](const InputArea::KeyData &key) { handleKey(key); });
        list = child<VirtualListView>(*navigation);
        list->setAdapter(this);
        list->setOverscanItems(4);
        list->scrollView().setReserveScrollbarGutter(true);
        empty = child<Label>(owner);
        empty->setUseMarkup(false);
        empty->setMaxLines(0);
    }

    ~Impl() override { list->setAdapter(nullptr); }
    std::size_t itemCount() const override { return order.size(); }
    std::uint64_t itemKey(std::size_t index) const override { return order[index]->key; }
    std::uint64_t itemRevision(std::size_t index) const override {
        return order[index]->revision + visualRevision;
    }
    bool itemInteractive(std::size_t) const override { return true; }
    float rowHeight() const {
        return std::max(32.f, (mode == SidebarMode::Compact ? 48.f : 36.f) * zoom);
    }
    float measureItem(Renderer &, std::size_t, float) override { return rowHeight(); }
    std::unique_ptr<Node> createItem() override {
        auto row = std::make_unique<Row>(std::string_view{}, true);
        row->setFocusable(false);
        row->setTabStop(false);
        row->nickTitle = true;
        row->activate = [this](Row &item) {
            keyboardNick = item.key;
            execute("insert-nick:" + item.context + "\n" + item.key);
            refreshKeyboard();
        };
        row->menu = [this](Row &item, std::optional<InputArea::PointerData> pointer) {
            keyboardNick = item.key;
            if (menu)
                menu({"nick:" + item.context + "\n" + item.key, pointer});
            else
                execute("nick:" + item.context + "\n" + item.key);
            refreshKeyboard();
        };
        return row;
    }
    void bindItem(Renderer &, Node &node, std::size_t index, float, bool) override {
        auto &row = static_cast<Row &>(node);
        const auto &member = *order[index];
        if (row.key != member.name || row.context != buffer)
            row.dispatchCancel();
        row.key = member.name;
        row.context = buffer;
        row.title->setText(member.title);
        row.titleColor = member.color;
        row.titleOverride = member.colorOverride;
        const bool compact = mode == SidebarMode::Compact;
        const bool avatars = model.settings.avatars && model.settings.avatarStyle != "none";
        const bool avatarOnly = compact && avatars;
        if (row.avatarOnly != avatarOnly || row.avatarLaneVisible != avatars) {
            row.avatarOnly = avatarOnly;
            row.avatarLaneVisible = avatars;
            row.markLayoutDirty();
        }
        row.syncSpriteAvatar(model.settings.avatarStyle == "sprite", cachedFriendMapping,
                             member.avatarColor);
        row.syncAvatar({}, member.name);
        const auto privilege = std::string_view(member.prefix).substr(0, 1);
        row.badge->setText(compact ? privilege : std::string_view{});
        row.tooltip(member.tooltip);
        row.style(zoom, navigation->focused() && member.name == keyboardNick);
    }

    void refreshKeyboard() {
        ++visualRevision;
        list->markLayoutDirty();
    }
    void handleKey(const InputArea::KeyData &key) {
        if (!key.pressed || key.preedit || order.empty())
            return;
        auto current = std::find_if(order.begin(), order.end(), [&](const Member *member) {
            return member->name == keyboardNick;
        });
        std::size_t index = current == order.end() ? 0 : std::size_t(current - order.begin());
        if (KeySymbol::isEnterOrSpace(key.sym)) {
            execute("insert-nick:" + buffer + "\n" + order[index]->name);
            return;
        }
        if (menuKey(key)) {
            if (menu)
                menu({"nick:" + buffer + "\n" + order[index]->name, std::nullopt});
            else
                execute("nick:" + buffer + "\n" + order[index]->name);
            return;
        }
        const int step = emacsListStep(key.sym, key.modifiers);
        if (KeySymbol::isUp(key.sym) || step < 0)
            index = index ? index - 1 : 0;
        else if (KeySymbol::isDown(key.sym) || step > 0)
            index = std::min(index + 1, order.size() - 1);
        else if (KeySymbol::isHome(key.sym))
            index = 0;
        else if (KeySymbol::isEnd(key.sym))
            index = order.size() - 1;
        else if (KeySymbol::isPageUp(key.sym) || KeySymbol::isPageDown(key.sym)) {
            const auto page = std::max(std::size_t(1), std::size_t(list->height() / rowHeight()));
            index = KeySymbol::isPageUp(key.sym) ? index - std::min(index, page)
                                                 : std::min(index + page, order.size() - 1);
        } else
            return;
        keyboardNick = order[index]->name;
        list->scrollToIndex(index);
        refreshKeyboard();
    }

    void sync(std::string_view focused, float width, float height, float scale,
              SidebarMode effectiveMode) {
        const bool presentationChanged = mode != effectiveMode;
        mode = effectiveMode;
        owner.setVisible(mode != SidebarMode::Hidden);
        owner.setExcludeSubtreeFromTabOrder(mode == SidebarMode::Hidden);
        if (mode == SidebarMode::Hidden)
            return;
        bool reordered = false, changed = false;
        if (buffer != focused) {
            buffer.assign(focused);
            sourceOrder.clear();
            members.clear();
            order.clear();
            keyboardNick.clear();
            reordered = true;
            list->scrollView().requestScrollToOffset(0);
        }
        const auto found = model.buffers.find(buffer);
        const bool channel = found != model.buffers.end() && found->second.kind == "channel";
        const auto network =
            channel ? model.networks.find(found->second.server) : model.networks.end();
        const std::string_view mapping = network == model.networks.end()
                                             ? std::string_view{"rfc1459"}
                                             : std::string_view(network->second.caseMapping);
        const auto nicks =
            channel ? std::span<const Nick>(found->second.nicks) : std::span<const Nick>{};
        const auto emptyText = channel ? "No members are loaded for this channel."
                                       : "Select a channel to see its members.";
        const bool expanded = mode == SidebarMode::Expanded;
        const auto &headerFont = themeMessageFont();
        if (expanded && (presentationChanged || zoom != scale || count->font() != headerFont)) {
            for (auto *label : {heading, count}) {
                if (label->font().family != headerFont.family)
                    label->setFontFamily(headerFont.family);
                if (label->font().features != headerFont.features)
                    label->setFontFeatures(headerFont.features);
                label->setFontWeight(label == heading
                                         ? std::max(headerFont.weight, FontWeight::SemiBold)
                                         : headerFont.weight);
                label->setFontSize((label == heading ? 14.f : 11.f) * scale);
            }
        }
        const auto &settings = model.settings;
        const auto &font = themeUiFont();
        const auto revision = themeRevision();
        const float radius = themeCornerRadius();
        const bool mappingChanged = cachedFriendMapping != mapping;
        const bool friendRulesChanged = cachedFriends != settings.friends || mappingChanged;
        const bool animate = !settings.reducedMotion && settings.fx != FxLevel::Off;
        const bool stylingChanged = presentationChanged || zoom != scale || lastRadius != radius ||
                                    lastThemeRevision != revision || lastFont != font.family ||
                                    lastFeatures != font.features || lastWeight != font.weight ||
                                    lastAvatars != settings.avatars ||
                                    lastAvatarStyle != settings.avatarStyle;
        const bool paletteChanged =
            cachedNickColors != settings.nickColors || cachedNickPalette != settings.nickPalette;
        // The source-order index borrows the last reconciled members; compare the exact inputs
        // without repeating their map lookups, color computation, or row styling while idle.
        if (!reordered && !stylingChanged && !friendRulesChanged && !paletteChanged &&
            animateArrivals == animate && !fadingArrivals && lastWidth == width &&
            lastHeight == height && empty->text() == emptyText &&
            std::ranges::equal(nicks, sourceOrder, [](const Nick &nick, const Member *member) {
                return nick.name == member->name && nick.account == member->account &&
                       nick.prefix == member->prefix && nick.away == member->away &&
                       nick.arrived == member->arrived;
            }))
            return;

        static const bool traceRefresh = std::getenv("BLASTIRC_TRACE_PEOPLE_REFRESH") != nullptr;
        if (traceRefresh)
            std::fprintf(stderr, "BlastIRC people refresh: %zu members\n", nicks.size());

        lastWidth = width;
        lastHeight = height;
        animateArrivals = animate;
        fadingArrivals = false;
        if (paletteChanged) {
            cachedNickColors = settings.nickColors;
            cachedNickPalette = settings.nickPalette;
        }
        ++epoch;
        sourceOrder.clear();
        sourceOrder.reserve(nicks.size());
        if (mappingChanged) {
            ++visualRevision;
            changed = true;
        }
        if (friendRulesChanged) {
            cachedFriends = settings.friends;
            cachedFriendMapping = mapping;
        }
        if (channel)
            for (const auto &nick : nicks) {
                auto [it, inserted] = members.try_emplace(nick.name);
                auto &member = it->second;
                sourceOrder.push_back(&member);
                member.seen = epoch;
                if (inserted) {
                    member.name = nick.name;
                    member.lower = folded(nick.name);
                    member.key = ++nextKey;
                    for (unsigned char c : member.lower) {
                        member.hash ^= c;
                        member.hash *= 16777619;
                    }
                }
                if (inserted || friendRulesChanged) {
                    const bool friendNick = isFriend(model, found->second.server, nick.name);
                    if (member.friendNick != friendNick) {
                        member.friendNick = friendNick;
                        reordered = changed = true;
                        ++member.revision;
                    }
                }
                if (inserted || member.prefix != nick.prefix || member.account != nick.account ||
                    member.away != nick.away || member.arrived != nick.arrived) {
                    reordered |= inserted || member.prefix != nick.prefix;
                    member.prefix = nick.prefix;
                    member.account = nick.account;
                    member.away = nick.away;
                    member.arrived = nick.arrived;
                    member.title = member.prefix + member.name;
                    member.tooltip = member.name;
                    if (!member.account.empty())
                        member.tooltip.append("\nAccount: ").append(member.account);
                    if (!member.prefix.empty())
                        member.tooltip.append("\nPrefix: ").append(member.prefix);
                    if (member.away)
                        member.tooltip.append("\nAway");
                    ++member.revision;
                    changed = true;
                }
                const auto avatarColor = nickColor(model, member.name, found->second.server);
                if (member.avatarColor != avatarColor) {
                    member.avatarColor = avatarColor;
                    ++member.revision;
                    changed = true;
                }
                bool colorOverride;
                auto color = memberColor(model, member.name, member.hash, colorOverride);
                float fade = member.away ? .4f : 1.f;
                if (animate && member.arrived > 0) {
                    const float progress =
                        std::clamp(float((model.now - member.arrived) / .18), 0.f, 1.f);
                    fadingArrivals |= progress < 1.f;
                    fade *= progress;
                }
                color.a *= fade;
                if (member.color != color || member.colorOverride != colorOverride) {
                    member.colorOverride = colorOverride;
                    member.color = color;
                    ++member.revision;
                    changed = true;
                }
            }
        for (auto it = members.begin(); it != members.end();) {
            if (it->second.seen != epoch) {
                it = members.erase(it);
                reordered = true;
            } else
                ++it;
        }
        if (reordered) {
            order.clear();
            order.reserve(members.size());
            for (auto &[name, member] : members)
                order.push_back(&member);
            std::sort(order.begin(), order.end(), [](const Member *a, const Member *b) {
                if (a->friendNick != b->friendNick)
                    return a->friendNick;
                const int left = prefixRank(a->prefix), right = prefixRank(b->prefix);
                return left != right          ? left < right
                       : a->lower != b->lower ? a->lower < b->lower
                                              : a->name < b->name;
            });
            if (!members.contains(keyboardNick)) {
                auto selected = order.begin();
                if (selected != order.end() && !keyboardNick.empty()) {
                    const auto foldedNick = irc::casefold(keyboardNick, mapping);
                    const auto renamed =
                        std::find_if(order.begin(), order.end(), [&](const Member *member) {
                            return irc::casefold(member->name, mapping) == foldedNick;
                        });
                    if (renamed != order.end())
                        selected = renamed;
                }
                keyboardNick = selected == order.end() ? std::string{} : (*selected)->name;
                if (navigation->focused() && selected != order.end())
                    list->scrollToIndex(std::size_t(selected - order.begin()));
            }
            list->notifyDataChanged();
            count->setText(std::to_string(order.size()) +
                           (order.size() == 1 ? " member" : " members"));
        }
        if (stylingChanged) {
            zoom = scale;
            lastRadius = radius;
            lastThemeRevision = revision;
            lastFont = font.family;
            lastFeatures = font.features;
            lastWeight = font.weight;
            lastAvatars = model.settings.avatars;
            lastAvatarStyle = model.settings.avatarStyle;
            ++visualRevision;
            changed = true;
        }
        if (changed)
            list->markLayoutDirty();
        header->setVisible(expanded);
        header->setExcludeSubtreeFromTabOrder(!expanded);
        list->scrollView().setScrollbarVisible(expanded);
        list->scrollView().setReserveScrollbarGutter(expanded);
        list->setContentScale(scale);
        const auto backdrop = themeConversationBackdrop();
        const auto ink = themePairedForeground(backdrop, themeForegroundColor("on_surface_variant"));
        if (expanded) {
            const auto titleInk = themePairedForeground(backdrop, themeForegroundColor("on_surface"));
            heading->setColor(titleInk);
            count->setColor(ink == titleInk
                                ? themePairedForeground(backdrop, lerpColor(titleInk, backdrop, .18f))
                                : ink);
            peopleIcon->setColor(ink);
            RoundedRectStyle dividerStyle;
            dividerStyle.fill = withAlpha(themeColor("outline_variant"), .25f * themeSurfaceAlpha());
            divider->setStyle(dividerStyle);
        }
        empty->setVisible(expanded && order.empty());
        empty->setText(emptyText);
        labelFont(*empty, 13 * scale);
        empty->setColor(ink);
    }

    void layout(Renderer &renderer) {
        const bool expanded = mode == SidebarMode::Expanded;
        const float padding = (expanded ? 8.f : 4.f) * zoom;
        const float width = std::max(0.f, owner.width() - 2 * padding);
        const float height = owner.height();
        float top = padding;
        if (expanded) {
            const float extent = std::max(32.f, 32 * zoom);
            const float identityHeight = std::max(
                24 * zoom, renderer.fontRowExtent(heading->fontSize(), heading->font()));
            const float headerHeight = std::min(
                height, std::max(extent + (height < 360 * zoom ? 0.f : 2 * zoom),
                                 identityHeight + 4 * zoom));
            const float iconExtent = 18 * zoom;
            const float titleX = iconExtent + 6 * zoom;
            header->setPosition(padding, 0);
            header->setSize(width, headerHeight);
            peopleIcon->setPosition(0, (headerHeight - iconExtent) / 2);
            peopleIcon->setSize(iconExtent, iconExtent);
            heading->setMaxWidth(std::max(1.f, width - titleX));
            heading->measure(renderer);
            heading->setPosition(titleX, (headerHeight - heading->height()) / 2);
            const float countX = titleX + heading->width() + 6 * zoom;
            count->setMaxWidth(std::max(1.f, width - countX));
            count->measure(renderer);
            const float baseline = heading->y() + heading->baselineOffset();
            count->setPosition(countX, baseline - count->baselineOffset());
            const float dividerHeight = std::min(1.f, headerHeight);
            divider->setPosition(0, headerHeight - dividerHeight);
            divider->setSize(width, dividerHeight);
            top = std::max(headerHeight, padding + extent) + 4 * zoom;
        }
        navigation->setPosition(padding, top);
        navigation->setSize(width, std::max(0.f, height - top - padding));
        list->setSize(navigation->width(), navigation->height());
        empty->setPosition(padding, top);
        empty->setMaxWidth(width);
    }
};

People::People(Model &model, std::function<void(std::string)> execute,
               std::function<void(SidebarMenuInvocation)> menu)
    : impl_(std::make_unique<Impl>(*this, model, std::move(execute), std::move(menu))) {
    setClipChildren(true);
}
People::~People() = default;
void People::doLayout(Renderer &renderer) {
    impl_->layout(renderer);
    Node::doLayout(renderer);
}
void People::sync(std::string_view focusedBuffer, float width, float height, float scale,
                  SidebarMode effectiveMode) {
    impl_->sync(focusedBuffer, width, height, scale, effectiveMode);
}
void People::setInteractionMode(SidebarMode mode, const std::function<void(Node &)> &retire) {
    auto &s = *impl_;
    const bool expanded = mode == SidebarMode::Expanded;
    expandedInteraction(*s.header, expanded, retire);
    for (const auto &child : s.list->scrollView().children())
        if (auto *scrollbar = dynamic_cast<Scrollbar *>(child.get()))
            expandedInteraction(*scrollbar, expanded, retire);
}
void People::remapBuffer(std::string_view oldId, std::string_view newId) {
    if (oldId != newId && impl_->buffer == oldId) {
        impl_->buffer = newId;
        impl_->refreshKeyboard();
    }
}
} // namespace blast
