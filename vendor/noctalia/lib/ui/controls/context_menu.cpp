#include "ui/controls/context_menu.h"

#include "core/ui_phase.h"
#include "render/animation/animation_manager.h"
#include "render/scene/input_area.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <cmath>
#include <linux/input-event-codes.h>

namespace {

  constexpr float kMenuPadding = 6.0F;
  constexpr float kItemHeight = Style::controlHeightSm;
  constexpr float kSeparatorHeight = 10.0F;
  constexpr float kItemGap = 0.0F;
  constexpr float kMenuFontSize = Style::fontSizeCaption;
  constexpr float kMenuGlyphSize = Style::fontSizeCaption - 1.0F;
  // Leading check/radio column: the glyph plus a small gap before the label (or leading visual).
  constexpr float kToggleSlot = kMenuGlyphSize + Style::spaceXs;

  float safeScale(float scale) noexcept { return std::max(0.1F, scale); }

  ColorSpec enabledItemColor() { return colorSpecFromRole(ColorRole::OnSurface); }

  ColorSpec disabledItemColor() { return colorSpecFromRole(ColorRole::OnSurface, 0.55F); }

  bool isInteractive(const ContextMenuControlEntry& entry) {
    return entry.enabled && !entry.separator && !entry.header;
  }
  float entryIndent(const ContextMenuControlEntry& entry, float scale) {
    return static_cast<float>(entry.indentLevel) * Style::spaceMd * scale;
  }

  // Horizontal space the entry's leading indicator dot / swatch strip occupies, including its
  // trailing gap. The strip's metrics are font-derived, so this is layout-independent.
  float leadingVisualSlot(const ContextMenuControlEntry& entry, float scale) {
    if (!entry.swatchPreview.empty()) {
      ColorSwatchPreviewStrip strip;
      strip.setMetricsFromFontSize(kMenuFontSize * scale);
      strip.setPreview(entry.swatchPreview);
      return strip.preferredWidth() + Style::spaceSm * scale;
    }
    if (entry.indicatorColor.has_value()) {
      return std::round(kMenuFontSize * scale) + Style::spaceSm * scale;
    }
    return 0.0F;
  }

  std::string_view toggleGlyphName(const ContextMenuControlEntry& entry) {
    if (!entry.hasToggle()) {
      return "";
    }
    if (entry.toggleState == 2) {
      return "minus";
    }
    if (entry.radio) {
      return entry.toggleState == 1 ? "circle-dot" : "circle";
    }
    return entry.toggleState == 1 ? "check" : "";
  }

} // namespace

ContextMenuControl::ContextMenuControl() : Node(NodeType::Base) {}

void ContextMenuControl::setEntries(std::vector<ContextMenuControlEntry> entries) {
  m_entries = std::move(entries);
  m_highlightedIndex = firstInteractiveIndex();
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setReserveToggleSpace(bool reserve) {
  if (m_reserveToggleSpace == reserve) {
    return;
  }
  m_reserveToggleSpace = reserve;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setMaxVisible(std::size_t maxVisible) {
  m_maxVisible = std::max<std::size_t>(1, maxVisible);
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setMenuWidth(float width) {
  m_menuWidth = std::max(1.0F, width);
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setContentScale(float scale) {
  const float clamped = safeScale(scale);
  if (m_contentScale == clamped) {
    return;
  }
  m_contentScale = clamped;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setFont(const TextFont& font) {
  if (m_font == font) {
    return;
  }
  m_font = font;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setSubmenuDirection(ContextSubmenuDirection direction) {
  m_submenuDirection = direction;
  m_needsRebuild = true;
  markLayoutDirty();
}

void ContextMenuControl::setOnActivate(std::function<void(const ContextMenuControlEntry&)> onActivate) {
  m_onActivate = std::move(onActivate);
}

void ContextMenuControl::setOnSubmenuOpen(
    std::function<void(const ContextMenuControlEntry&, float rowCenterY)> onSubmenuOpen
) {
  m_onSubmenuOpen = std::move(onSubmenuOpen);
}

void ContextMenuControl::setOnHighlightChanged(std::function<void(const ContextMenuControlEntry&)> onHighlightChanged) {
  m_onHighlightChanged = std::move(onHighlightChanged);
}

void ContextMenuControl::setRedrawCallback(std::function<void()> redrawCallback) {
  m_redrawCallback = std::move(redrawCallback);
}

std::size_t ContextMenuControl::firstInteractiveIndex() const noexcept {
  for (std::size_t i = 0; i < m_entries.size(); ++i) {
    if (isInteractive(m_entries[i])) {
      return i;
    }
  }
  return 0;
}

void ContextMenuControl::applyHighlightVisuals() {
  for (std::size_t i = 0; i < m_rows.size(); ++i) {
    auto& visual = m_rows[i];
    if (!visual.apply) {
      continue;
    }
    const bool highlighted = i == m_highlightedIndex && visual.interactive;
    const auto background = highlighted ? ColorSpec{.role = ColorRole::Hover, .opaque = true} : clearColorSpec();
    const auto foreground = highlighted ? colorSpecFromRole(ColorRole::OnHover) : visual.normalForeground;
    if (visual.initialized && background == visual.targetBackground && foreground == visual.targetForeground) {
      continue;
    }
    auto* manager = animationManager();
    if (manager != nullptr && visual.animation != 0) {
      manager->cancel(visual.animation);
      visual.animation = 0;
    }
    visual.targetBackground = background;
    visual.targetForeground = foreground;
    if (!visual.initialized || manager == nullptr) {
      visual.apply(background, foreground);
    } else {
      const Color targetBackground = resolveColorSpec(background);
      const Color targetForeground = resolveColorSpec(foreground);
      const Color fromBackground = visual.background->style().fill;
      const Color fromForeground = visual.foreground->color();
      visual.animation = manager->animate(
          0.0F, 1.0F, Style::animFast, Easing::EaseOutCubic,
          [&visual, fromBackground, fromForeground, targetBackground, targetForeground](float t) {
            visual.apply(
                t >= 1.0F ? visual.targetBackground : fixedColorSpec(lerpColor(fromBackground, targetBackground, t)),
                t >= 1.0F ? visual.targetForeground : fixedColorSpec(lerpColor(fromForeground, targetForeground, t))
            );
          },
          {}, visual.owner
      );
      markPaintDirty();
      if (m_redrawCallback) {
        m_redrawCallback();
      }
    }
    visual.initialized = true;
  }
}

void ContextMenuControl::setHighlightedIndex(std::size_t index) {
  if (m_entries.empty()) {
    m_highlightedIndex = 0;
    applyHighlightVisuals();
    return;
  }
  m_highlightedIndex = std::min(index, m_entries.size() - 1);
  if (m_highlightedIndex < m_rows.size() && !m_rows[m_highlightedIndex].interactive) {
    if (!moveHighlight(1) && !moveHighlight(-1)) {
      applyHighlightVisuals();
    }
    return;
  }
  applyHighlightVisuals();
  if (m_onHighlightChanged) {
    m_onHighlightChanged(m_entries[m_highlightedIndex]);
  }
  if (m_redrawCallback) {
    m_redrawCallback();
  }
}

bool ContextMenuControl::moveHighlight(int delta) {
  if (m_rows.empty() || delta == 0) {
    return false;
  }
  const std::size_t count = m_rows.size();
  std::size_t idx = m_highlightedIndex < count ? m_highlightedIndex : 0;
  for (std::size_t step = 0; step < count; ++step) {
    if (delta > 0) {
      idx = (idx + 1) % count;
    } else {
      idx = (idx + count - 1) % count;
    }
    if (m_rows[idx].interactive) {
      m_highlightedIndex = idx;
      applyHighlightVisuals();
      if (m_onHighlightChanged) {
        m_onHighlightChanged(m_entries[m_highlightedIndex]);
      }
      if (m_redrawCallback) {
        m_redrawCallback();
      }
      return true;
    }
  }
  return false;
}

bool ContextMenuControl::activateHighlighted() {
  if (m_highlightedIndex >= m_entries.size() || m_highlightedIndex >= m_rows.size()) {
    return false;
  }
  const ContextMenuControlEntry& entry = m_entries[m_highlightedIndex];
  if (!isInteractive(entry)) {
    return false;
  }
  if (entry.hasSubmenu) {
    if (m_onSubmenuOpen) {
      const float centerY = m_rows[m_highlightedIndex].y + m_rows[m_highlightedIndex].height * 0.5F;
      m_onSubmenuOpen(entry, centerY);
    }
    return true;
  }
  if (m_onActivate) {
    m_onActivate(entry);
  }
  return true;
}

float ContextMenuControl::rowTop(std::size_t index) const noexcept {
  return index < m_rows.size() ? m_rows[index].y : 0.0F;
}

float ContextMenuControl::rowBottom(std::size_t index) const noexcept {
  if (index >= m_rows.size()) {
    return 0.0F;
  }
  return m_rows[index].y + m_rows[index].height;
}

float ContextMenuControl::preferredHeight() const { return preferredHeight(m_entries, m_maxVisible, m_contentScale); }

float ContextMenuControl::preferredWidth(
    Renderer& renderer, const std::vector<ContextMenuControlEntry>& entries, float scale, bool reserveToggleSpace,
    const TextFont& font
) {
  scale = safeScale(scale);
  float maxRowWidth = 0.0F;
  TextFont headerFont = font;
  headerFont.weight = FontWeight::Bold;
  for (const ContextMenuControlEntry& entry : entries) {
    if (entry.separator) {
      continue;
    }
    const float toggleSlot = (reserveToggleSpace || entry.hasToggle()) ? kToggleSlot * scale : 0.0F;
    const float iconSlot = entry.icon.empty() ? 0.0F : (kMenuGlyphSize + Style::spaceSm) * scale;
    const bool markup = !entry.markupPreview.empty();
    const auto& text = markup ? entry.markupPreview : entry.label;
    const float textWidth = std::ceil(renderer
                                          .measureText(
                                              text, kMenuFontSize * scale, entry.header ? headerFont : font, 0.0F, 1,
                                              TextAlign::Start, entry.ellipsize, markup
                                          )
                                          .width);
    // Mirrors rebuildRows: 8px label inset each side, 30px right when a chevron is drawn.
    const float sidePadding = (entry.hasSubmenu ? 30.0F : 16.0F) * scale;
    maxRowWidth = std::max(
        maxRowWidth,
        textWidth + entryIndent(entry, scale) + toggleSlot + iconSlot + leadingVisualSlot(entry, scale) + sidePadding
    );
  }
  return maxRowWidth + kMenuPadding * scale * 2.0F;
}

float ContextMenuControl::preferredHeight(
    const std::vector<ContextMenuControlEntry>& entries, std::size_t maxVisible, float scale
) {
  scale = safeScale(scale);
  const std::size_t visibleEntries = std::min(entries.size(), std::max<std::size_t>(1, maxVisible));
  if (visibleEntries == 0) {
    return kMenuPadding * scale * 2.0F;
  }

  float contentHeight = 0.0F;
  for (std::size_t i = 0; i < visibleEntries; ++i) {
    contentHeight += (entries[i].separator ? kSeparatorHeight : kItemHeight) * scale;
  }
  return kMenuPadding * scale * 2.0F + contentHeight + kItemGap * scale * static_cast<float>(visibleEntries - 1);
}

void ContextMenuControl::doLayout(Renderer& renderer) {
  if (m_needsRebuild) {
    rebuild(renderer);
  }
  Node::doLayout(renderer);
}

void ContextMenuControl::rebuild(Renderer& renderer) {
  uiAssertNotRendering("ContextMenuControl::rebuild");
  while (!children().empty()) {
    removeChild(children().back().get());
  }

  setSize(m_menuWidth, preferredHeight());

  // No background here: the control is scrolled content, so the rounded popup card is drawn by
  // the host at the fixed viewport rect (popup_chrome::addCardBackground) — otherwise the card's
  // corners scroll away with the rows.
  rebuildRows(renderer);
  m_needsRebuild = false;
}

void ContextMenuControl::rebuildRows(Renderer& renderer) {
  const float scale = m_contentScale;
  const float menuPadding = kMenuPadding * scale;
  const float itemHeight = kItemHeight * scale;
  const float separatorHeight = kSeparatorHeight * scale;
  const float itemGap = kItemGap * scale;
  const std::size_t visibleItems = std::min(m_entries.size(), m_maxVisible);
  const float rowWidth = width() - menuPadding * 2.0F;
  const float highlightRadius = Style::scaledRadiusMd(scale);
  float currentY = menuPadding;
  m_rows.clear();
  m_rows.reserve(visibleItems);

  for (std::size_t i = 0; i < visibleItems; ++i) {
    const ContextMenuControlEntry& entry = m_entries[i];
    const bool interactive = isInteractive(entry);
    const bool separator = entry.separator;
    const float rowHeight = separator ? separatorHeight : itemHeight;

    auto row = std::make_unique<InputArea>();
    row->setFrameSize(rowWidth, rowHeight);
    row->setPosition(menuPadding, currentY);
    row->setEnabled(interactive);

    Box* rowBgPtr = nullptr;
    Label* labelPtr = nullptr;
    Glyph* togglePtr = nullptr;
    Glyph* iconPtr = nullptr;
    Glyph* chevronPtr = nullptr;

    const float rowCenterY = currentY + rowHeight * 0.5F;
    row->setOnClick([this, i, rowCenterY](const InputArea::PointerData& data) {
      const ContextMenuControlEntry& activeEntry = m_entries[i];
      if (!isInteractive(activeEntry) || data.button != BTN_LEFT) {
        return;
      }
      if (activeEntry.hasSubmenu) {
        if (m_onSubmenuOpen) {
          m_onSubmenuOpen(activeEntry, rowCenterY);
        }
      } else {
        if (m_onActivate) {
          m_onActivate(activeEntry);
        }
      }
    });

    if (!entry.separator) {
      row->addChild(
          ui::box({
              .out = &rowBgPtr,
              .fill = clearColorSpec(),
              .radius = highlightRadius,
              .width = rowWidth,
              .height = rowHeight,
          })
      );

      const float toggleSlot = (m_reserveToggleSpace || entry.hasToggle()) ? kToggleSlot * scale : 0.0F;
      const float indent = entryIndent(entry, scale);
      const std::string_view toggleGlyph = toggleGlyphName(entry);
      if (!toggleGlyph.empty()) {
        auto glyph = ui::glyph({
            .out = &togglePtr,
            .glyph = std::string(toggleGlyph),
            .glyphSize = kMenuGlyphSize * scale,
            .color = entry.enabled ? enabledItemColor() : disabledItemColor(),
        });
        glyph->measure(renderer);
        glyph->setPosition(8.0F * scale + indent, (rowHeight - glyph->height()) * 0.5F);
        row->addChild(std::move(glyph));
      }

      const float iconSlot = entry.icon.empty() ? 0.0F : (kMenuGlyphSize + Style::spaceSm) * scale;
      if (!entry.icon.empty()) {
        auto glyph = ui::glyph({
            .out = &iconPtr,
            .glyph = entry.icon,
            .glyphSize = kMenuGlyphSize * scale,
            .color = entry.enabled ? enabledItemColor() : disabledItemColor(),
        });
        glyph->measure(renderer);
        glyph->setPosition(8.0F * scale + indent + toggleSlot, (rowHeight - glyph->height()) * 0.5F);
        row->addChild(std::move(glyph));
      }

      const float leadingSlot = leadingVisualSlot(entry, scale);
      if (!entry.swatchPreview.empty()) {
        auto strip = std::make_unique<ColorSwatchPreviewStrip>();
        strip->setMetricsFromFontSize(kMenuFontSize * scale);
        strip->setPreview(entry.swatchPreview);
        strip->setPosition(
            8.0F * scale + indent + toggleSlot + iconSlot, std::round((rowHeight - strip->preferredHeight()) * 0.5F)
        );
        row->addChild(std::move(strip));
      } else if (entry.indicatorColor.has_value()) {
        const float dotSize = std::round(kMenuFontSize * scale);
        auto dot = std::make_unique<Box>();
        dot->setFill(*entry.indicatorColor);
        dot->setBorder(colorSpecFromRole(ColorRole::OutlineVariant), 1.5F);
        dot->setFrameSize(dotSize, dotSize);
        dot->setRadius(dotSize * 0.5F);
        dot->setPosition(8.0F * scale + indent + toggleSlot + iconSlot, std::round((rowHeight - dotSize) * 0.5F));
        row->addChild(std::move(dot));
      }

      auto label = ui::label({
          .out = &labelPtr,
          .text = entry.label,
          .fontSize = kMenuFontSize * scale,
          .fontWeight = entry.header ? FontWeight::Bold : m_font.weight,
          .fontFamily = m_font.family,
          .fontFeatures = m_font.features,
          .color = entry.header ? colorSpecFromRole(ColorRole::OnSurfaceVariant)
              : entry.enabled   ? enabledItemColor()
                                : disabledItemColor(),
          .maxWidth = entry.hasSubmenu ? (rowWidth - 30.0F * scale - indent - toggleSlot - iconSlot - leadingSlot)
                                       : (rowWidth - 16.0F * scale - indent - toggleSlot - iconSlot - leadingSlot),
          .maxLines = 1,
          .ellipsize = entry.ellipsize,
      });
      label->setUseMarkup(!entry.markupPreview.empty());
      if (!entry.markupPreview.empty()) {
        label->setText(entry.markupPreview);
      }
      label->measure(renderer);
      label->setPosition(
          8.0F * scale + indent + toggleSlot + iconSlot + leadingSlot, (rowHeight - label->height()) * 0.5F
      );
      row->addChild(std::move(label));

      if (entry.hasSubmenu) {
        auto chevron = ui::glyph({
            .out = &chevronPtr,
            .glyph = m_submenuDirection == ContextSubmenuDirection::Right ? "chevron-right" : "chevron-left",
            .glyphSize = kMenuGlyphSize * scale,
            .color = entry.enabled ? enabledItemColor() : disabledItemColor(),
        });
        chevron->measure(renderer);
        chevron->setPosition(rowWidth - 8.0F * scale - chevron->width(), (rowHeight - chevron->height()) * 0.5F);
        row->addChild(std::move(chevron));
      }
    } else {
      row->addChild(
          ui::box({
              .out = &rowBgPtr,
              .fill = clearColorSpec(),
              .radius = highlightRadius,
              .width = rowWidth,
              .height = rowHeight,
          })
      );

      row->addChild(
          ui::label({
              .out = &labelPtr,
              .text = "",
              .fontSize = kMenuFontSize * scale,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          })
      );

      const float separatorThickness = std::max(1.0F, scale);

      row->addChild(
          ui::separator({
              .orientation = SeparatorOrientation::HorizontalRule,
              .width = rowWidth,
              .height = separatorThickness,
              .configure = [rowHeight, separatorThickness](Separator& sep) {
                sep.setThickness(separatorThickness);
                sep.setPosition(0.0F, (rowHeight - separatorThickness) * 0.5F);
              },
          })
      );
    }

    RowVisual visual{
        .owner = row.get(),
        .normalForeground = separator || entry.header ? colorSpecFromRole(ColorRole::OnSurfaceVariant)
            : interactive                             ? enabledItemColor()
                                                      : disabledItemColor(),
        .background = rowBgPtr,
        .foreground = labelPtr,
        .y = currentY,
        .height = rowHeight,
        .interactive = interactive,
    };
    if (rowBgPtr != nullptr && labelPtr != nullptr) {
      visual.apply = [rowBgPtr, labelPtr, togglePtr, iconPtr, chevronPtr, header = entry.header,
                      normalGlyph = interactive
                          ? enabledItemColor()
                          : disabledItemColor()](const ColorSpec& background, const ColorSpec& foreground) {
        rowBgPtr->setFill(background);
        labelPtr->setColor(foreground);
        const auto& glyphForeground = header ? normalGlyph : foreground;
        if (togglePtr != nullptr) {
          togglePtr->setColor(glyphForeground);
        }
        if (iconPtr != nullptr) {
          iconPtr->setColor(glyphForeground);
        }
        if (chevronPtr != nullptr) {
          chevronPtr->setColor(glyphForeground);
        }
      };

      row->setOnEnter([this, i, interactive, rowCenterY](const InputArea::PointerData& /*data*/) {
        if (!interactive) {
          return;
        }
        setHighlightedIndex(i);
        const ContextMenuControlEntry& hoverEntry = m_entries[i];
        if (hoverEntry.hasSubmenu && m_onSubmenuOpen) {
          m_onSubmenuOpen(hoverEntry, rowCenterY);
        }
      });
      row->setOnLeave([this] {
        applyHighlightVisuals();
        if (m_redrawCallback) {
          m_redrawCallback();
        }
      });
      row->setOnPress([this, i, interactive](const InputArea::PointerData& /*data*/) {
        if (!interactive) {
          return;
        }
        setHighlightedIndex(i);
      });
    }
    m_rows.push_back(std::move(visual));

    addChild(std::move(row));
    currentY += rowHeight + itemGap;
  }

  if (m_highlightedIndex >= m_rows.size()) {
    m_highlightedIndex = firstInteractiveIndex();
  }
  applyHighlightVisuals();
}
