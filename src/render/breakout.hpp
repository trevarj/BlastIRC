#pragma once

#include "../games/breakout.hpp"
#include <optional>
#include <render/scene/custom_draw_node.h>

namespace blast {
// This layer paints only the game's own marks over the retained chat geometry.
class BreakoutNode final : public CustomDrawNode {
  public:
    void setScene(const games::Breakout *game, float visualSeconds, bool reducedMotion);
    void setAim(games::Point target);
    void setBall(games::BallKind kind);
    void draw(RenderBackend &, const CustomDrawContext &) const override;

  private:
    const games::Breakout *game_ = nullptr;
    std::optional<games::Point> aim_;
    games::BallKind ball_ = games::BallKind::Spark;
    float time_ = 0;
    bool reduced_ = false;
};
} // namespace blast
