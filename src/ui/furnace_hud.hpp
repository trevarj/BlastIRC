#pragma once

#include "game_skin.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <core/timer_manager.h>
#include <optional>
#include <render/scene/input_area.h>
#include <ui/controls/button.h>
#include <ui/controls/label.h>

namespace blast {

class FurnaceHudBack final : public Node {
  public:
    explicit FurnaceHudBack(GamePatch patch) : patch_(patch) { setHitTestVisible(false); }

    void setSkin(GameSkin skin) {
        if (chrome_)
            chrome_->setSkin(skin);
        else
            chrome_ = static_cast<GameChrome *>(
                addChild(std::make_unique<GameChrome>(skin, patch_)));
    }

  protected:
    void doLayout(Renderer &renderer) override {
        if (chrome_)
            chrome_->arrange(renderer, {0, 0, width(), height()});
    }

  private:
    GamePatch patch_;
    GameChrome *chrome_ = nullptr;
};

class FurnaceTip final : public Node {
  public:
    explicit FurnaceTip(Node &surface) : surface_(surface) {
        back_ = static_cast<FurnaceHudBack *>(addChild(std::make_unique<FurnaceHudBack>(GamePatch::Badge)));
        label_ = static_cast<Label *>(addChild(std::make_unique<Label>()));
        label_->setHitTestVisible(false);
        label_->setMaxLines(4);
        setHitTestVisible(false);
        setZIndex(2);
        setVisible(false);
    }

    void watch(Button &button, std::optional<GameSkin> skin = {}) {
        auto *area = button.inputArea();
        button.setOnEnter([this, area, skin] { enter(*area, skin); });
        button.setOnLeave([this, area] { leave(*area); });
        observe(*area);
    }

    void watch(InputArea &area) {
        area.setOnEnter([this, &area](const auto &) { enter(area, {}); });
        area.setOnLeave([this, &area] { leave(area); });
        observe(area);
    }

    void presentation(GameSkin skin, float scale, float header) {
        skin_ = skin;
        scale_ = scale;
        header_ = header;
    }

    void clear() {
        delay_.stop();
        anchor_ = nullptr;
        setVisible(false);
    }

  protected:
    void doLayout(Renderer &renderer) override {
        if (!anchor_ || !anchor_->hovered()) {
            clear();
            return;
        }
        const float u = scale_;
        const float margin = 4 * u;
        const float padx = 10 * u, pady = 6 * u;
        const float available = std::max(1.f, std::min(340 * u, surface_.width() - 2 * margin) - 2 * padx);
        const auto skin = anchorSkin_.value_or(skin_);
        gameLabel(*label_, skin, 11 * u);
        label_->setMaxWidth(available);
        auto constraints = LayoutConstraints::unconstrained();
        constraints.setMaxWidth(available);
        const auto size = label_->Node::measure(renderer, constraints);
        const float w = std::ceil(size.width) + 2 * padx;
        const float h = std::ceil(size.height) + 2 * pady;
        float left, top, right, bottom;
        Node::transformedBounds(anchor_, left, top, right, bottom);
        float midpoint, a, unused, b;
        Node::mapFromScene(&surface_, (left + right) * .5f, top, midpoint, a);
        Node::mapFromScene(&surface_, left, bottom, unused, b);
        const float x = std::clamp(midpoint - w * .5f, margin,
                                   std::max(margin, surface_.width() - w - margin));
        const float prefer = header_ > 0 ? std::max(b, header_) + margin
                            : a >= h + margin * 2 ? a - h - margin
                                                  : b + margin;
        const float y = std::clamp(prefer, margin, std::max(margin, surface_.height() - h - margin));
        setPosition(x, y);
        setSize(w, h);
        back_->setSkin(skin);
        back_->arrange(renderer, {0, 0, w, h});
        label_->arrange(renderer, {padx, pady, w - 2 * padx, size.height});
    }

  private:
    void enter(InputArea &area, std::optional<GameSkin> skin) {
        if (!area.hasTooltip())
            return;
        anchor_ = &area;
        anchorSkin_ = skin;
        setVisible(false);
        delay_.start(std::chrono::milliseconds(380), [this] {
            if (anchor_ && anchor_->hovered())
                show();
        });
    }

    void leave(InputArea &area) {
        if (anchor_ == &area)
            clear();
    }

    void observe(InputArea &area) {
        area.setTooltipChangedCallback([this](InputArea *changed) {
            if (anchor_ == changed && visible())
                show();
        });
    }

    void show() {
        const auto content = anchor_->tooltipContent();
        if (const auto *text = std::get_if<std::string>(&content); text && !text->empty()) {
            label_->setText(*text);
            setVisible(true);
        } else {
            clear();
        }
    }

    Node &surface_;
    FurnaceHudBack *back_ = nullptr;
    Label *label_ = nullptr;
    Timer delay_;
    InputArea *anchor_ = nullptr;
    std::optional<GameSkin> anchorSkin_;
    GameSkin skin_ = GameSkin::Aquarium;
    float scale_ = 1, header_ = 0;
};

} // namespace blast
