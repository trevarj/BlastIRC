#pragma once

#include "../games/breach.hpp"
#include <render/scene/custom_draw_node.h>

namespace blast {

class BreachPaint final : public CustomDrawNode {
  public:
    BreachPaint() { setHitTestVisible(false); }
    void setScene(const games::Breach *game, bool reducedMotion);
    void draw(RenderBackend &, const CustomDrawContext &) const override;

  private:
    const games::Breach *game_ = nullptr;
    bool reduced_ = false;
};

}
