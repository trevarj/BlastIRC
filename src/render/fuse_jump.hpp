#pragma once

#include "../games/fuse_jump.hpp"
#include <render/scene/custom_draw_node.h>

namespace blast {
class FuseJumpPaint final : public CustomDrawNode {
  public:
    explicit FuseJumpPaint(bool foreground) : foreground_(foreground) {}
    void setScene(const games::FuseJump *game, bool reducedMotion);
    void draw(RenderBackend &, const CustomDrawContext &) const override;

  private:
    const games::FuseJump *game_ = nullptr;
    bool foreground_, reduced_ = false;
};
} // namespace blast
