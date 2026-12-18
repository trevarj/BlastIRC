#pragma once

#include "../games/chat_games.hpp"
#include <optional>
#include <render/scene/custom_draw_node.h>

namespace blast {
namespace games {
class Aquarium;
}

// Borrows the channel's simulation until detached; never samples a transcript or window texture.
class AquariumNode final : public CustomDrawNode {
  public:
    void setScene(games::Aquarium *tank, float visualTime, bool reducedMotion);
    void setProbe(std::optional<games::Point> point);
    void draw(RenderBackend &, const CustomDrawContext &) const override;

  private:
    const games::Aquarium *tank_ = nullptr;
    std::optional<games::Point> probe_;
    mutable LayoutRect dirty_{}, flowDirty_{};
    float time_ = 0;
    bool reduced_ = false;
};
} // namespace blast
