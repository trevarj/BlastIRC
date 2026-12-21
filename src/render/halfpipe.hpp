#pragma once

#include "../games/halfpipe.hpp"
#include <render/scene/custom_draw_node.h>

namespace blast {

class HalfpipePaint final : public CustomDrawNode {
  public:
    HalfpipePaint() { setHitTestVisible(false); }
    void setScene(const games::Halfpipe *game, bool reducedMotion);
    void setProjection(games::HalfpipeProjection projection) { projection_ = projection; }
    void draw(RenderBackend &, const CustomDrawContext &) const override;

  private:
    const games::Halfpipe *game_ = nullptr;
    games::HalfpipeProjection projection_;
    bool reduced_ = false;
};

} // namespace blast
