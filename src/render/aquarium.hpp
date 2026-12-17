#pragma once

#include <cstdint>
#include <render/scene/custom_draw_node.h>

namespace blast {
namespace games {
class Aquarium;
}

// Both modes borrow their simulation until detached. No transcript or window texture is captured.
class AquariumNode final : public CustomDrawNode {
  public:
    void setGrid(const std::uint8_t *rgba, int columns, int rows, LayoutRect dirty);
    void setScene(games::Aquarium *tank, float visualTime, bool reducedMotion);
    void draw(RenderBackend &, const CustomDrawContext &) const override;

  private:
    const games::Aquarium *tank_ = nullptr;
    const std::uint8_t *pixels_ = nullptr;
    int columns_ = 0, rows_ = 0;
    mutable LayoutRect dirty_{};
    float time_ = 0;
    bool reduced_ = false;
};
} // namespace blast
