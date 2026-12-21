#pragma once

#include "../games/bmx.hpp"
#include <render/scene/custom_draw_node.h>

namespace blast {

class BmxPaint final : public CustomDrawNode {
  public:
    BmxPaint() { setHitTestVisible(false); }
    void setScene(const games::Bmx *game, float dockHeight, bool reducedMotion);
    void draw(RenderBackend &, const CustomDrawContext &) const override;

  private:
    const games::Bmx *game_ = nullptr;
    float dockHeight_ = 0;
    bool reduced_ = false;
};

} // namespace blast
