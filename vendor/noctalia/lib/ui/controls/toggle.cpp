#include "ui/controls/toggle.h"

#include "core/input/keybind_matcher.h"
#include "render/animation/animation_manager.h"
#include "render/core/color.h"
#include "render/core/render_styles.h"
#include "render/scene/input_area.h"
#include "render/scene/rect_node.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <memory>

Toggle::Toggle() {
  setMirrorInRtl(false);

  auto thumb = std::make_unique<RectNode>();
  m_thumb = static_cast<RectNode*>(addChild(std::move(thumb)));
  m_thumb->setParticipatesInLayout(false);

  auto area = std::make_unique<InputArea>();
  area->setOnEnter([this](const InputArea::PointerData& /*data*/) { applyState(); });
  area->setOnLeave([this] { applyState(); });
  area->setOnClick([this](const InputArea::PointerData& /*data*/) {
    if (!m_enabled) {
      return;
    }
    activateFromInput();
  });
  area->setFocusable(true);
  area->setOnFocusGain([this] { applyState(); });
  area->setOnFocusLoss([this] { applyState(); });
  area->setOnKeyDown([this](const InputArea::KeyData& key) {
    if (!key.pressed || !m_enabled) {
      return;
    }
    if (KeybindMatcher::matches(KeybindAction::Validate, key.sym, key.modifiers)) {
      activateFromInput();
    }
  });
  m_inputArea = static_cast<InputArea*>(addChild(std::move(area)));
  m_inputArea->setParticipatesInLayout(false);
  m_inputArea->setZIndex(1);

  applySize();
  applyState();
  applyAnimatedState(m_animationProgress);
  m_paletteConn = paletteChanged().connect([this] { applyAnimatedState(m_animationProgress); });
}

void Toggle::setChecked(bool checked) {
  if (m_checked == checked) {
    return;
  }
  m_checked = checked;

  const float target = m_checked ? 1.0F : 0.0F;
  if (auto* manager = animationManager()) {
    if (m_animId != 0) {
      manager->cancel(m_animId);
      m_animId = 0;
    }
    if (m_animationProgress != target) {
      m_animId = manager->animate(
          m_animationProgress, target, Style::animFast, Easing::EaseOutCubic,
          [this](float t) { applyAnimatedState(t); }, [this] { m_animId = 0; }, this
      );
      // Mark dirty so the surface's frame loop restarts and ticks the animation
      markPaintDirty();
    }
  } else {
    applyAnimatedState(target);
  }
  applyState();
}

void Toggle::setCheckedImmediate(bool checked) {
  if (m_checked == checked) {
    return;
  }
  m_checked = checked;
  if (m_animId != 0 && animationManager() != nullptr) {
    animationManager()->cancel(m_animId);
    m_animId = 0;
  }
  applyAnimatedState(m_checked ? 1.0F : 0.0F);
  applyState();
}

void Toggle::setEnabled(bool enabled) {
  if (m_enabled == enabled) {
    return;
  }
  m_enabled = enabled;
  if (m_inputArea != nullptr) {
    m_inputArea->setEnabled(enabled);
  }
  applyState();
}

void Toggle::setToggleSize(ToggleSize size) {
  if (m_size == size) {
    return;
  }
  m_size = size;
  applySize();
}

void Toggle::setScale(float scale) {
  scale = std::max(0.1F, scale);
  if (m_scale == scale) {
    return;
  }
  m_scale = scale;
  applySize();
}

void Toggle::setOnChange(std::function<void(bool)> callback) { m_onChange = std::move(callback); }

void Toggle::setTabFocusKey(std::string key) {
  if (m_inputArea != nullptr) {
    m_inputArea->setTabFocusKey(std::move(key));
  }
}

void Toggle::activateFromInput() {
  const bool next = !m_checked;
  setChecked(next);
  if (m_onChange) {
    m_onChange(next);
  }
}

bool Toggle::hovered() const noexcept { return m_inputArea != nullptr && m_inputArea->hovered(); }

bool Toggle::pressed() const noexcept { return m_inputArea != nullptr && m_inputArea->pressed(); }

void Toggle::doLayout(Renderer& renderer) {
  Flex::doLayout(renderer);
  positionThumb();

  if (m_inputArea != nullptr) {
    m_inputArea->setPosition(0.0F, 0.0F);
    m_inputArea->setFrameSize(width(), height());
  }
}

LayoutSize Toggle::doMeasure(Renderer& renderer, const LayoutConstraints& constraints) {
  return measureByLayout(renderer, constraints);
}

void Toggle::doArrange(Renderer& renderer, const LayoutRect& rect) { arrangeByLayout(renderer, rect); }

void Toggle::applySize() {
  switch (m_size) {
  case ToggleSize::Small:
    m_thumbSize = Style::toggleThumbSizeSm * m_scale;
    m_inset = Style::toggleInsetSm * m_scale;
    m_travel = Style::toggleTravelSm * m_scale;
    break;
  case ToggleSize::Medium:
    m_thumbSize = Style::toggleThumbSizeMd * m_scale;
    m_inset = Style::toggleInsetMd * m_scale;
    m_travel = Style::toggleTravelMd * m_scale;
    break;
  case ToggleSize::Large:
    m_thumbSize = Style::toggleThumbSizeLg * m_scale;
    m_inset = Style::toggleInsetLg * m_scale;
    m_travel = Style::toggleTravelLg * m_scale;
    break;
  }

  const float trackHeight = m_thumbSize + m_inset * 2.0F;
  setMinWidth(trackHeight + m_travel);
  setMinHeight(trackHeight);
  setRadius(trackHeight * 0.5F);

  m_thumb->setFrameSize(m_thumbSize, m_thumbSize);
  auto thumbStyle = m_thumb->style();
  thumbStyle.fillMode = FillMode::Solid;
  thumbStyle.radius = m_thumbSize * 0.5F;
  thumbStyle.softness = 1.0F;
  thumbStyle.borderWidth = 0.0F;
  m_thumb->setStyle(thumbStyle);
  positionThumb();
}

void Toggle::applyState() {
  const bool focused = m_enabled && m_inputArea != nullptr && m_inputArea->focused();
  ColorSpec borderColor = colorSpecFromRole(ColorRole::OutlineVariant);
  if (focused) {
    borderColor = focusRingColorSpec();
  } else if (m_enabled && hovered()) {
    borderColor = colorSpecFromRole(ColorRole::Hover);
  } else if (m_enabled && m_checked) {
    borderColor = colorSpecFromRole(ColorRole::Primary);
  }
  setBorder(borderColor, focused ? Style::focusRingWidth : Style::borderWidth);
  setOpacity(m_enabled ? 1.0F : 0.55F);
}

void Toggle::applyAnimatedState(float t) {
  m_animationProgress = t;
  setFill(lerpColor(colorForRole(ColorRole::OutlineVariant), colorForRole(ColorRole::Primary), t));
  auto thumbStyle = m_thumb->style();
  thumbStyle.fill = lerpColor(colorForRole(ColorRole::OnSurfaceVariant), colorForRole(ColorRole::OnPrimary), t);
  m_thumb->setStyle(thumbStyle);
  positionThumb();
}

void Toggle::positionThumb() {
  const float progress = Style::rtl() ? 1.0F - m_animationProgress : m_animationProgress;
  m_thumb->setPosition(m_inset + m_travel * progress, m_inset);
}
