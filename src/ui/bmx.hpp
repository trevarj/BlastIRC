#pragma once

#include "../games/bmx.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <render/scene/input_area.h>
#include <string>
#include <string_view>

class Button;
class Label;

namespace blast {
class BmxPaint;
class GameChrome;

class BmxDock final : public Node {
  public:
    BmxDock(std::string focusPrefix, std::function<void()> compose, std::function<void()> close,
            std::function<void()> requestFrame);
    static float heightFor(float width, float scale);
    void start(std::string_view buffer);
    void close();
    void pause();
    void setPlayable(bool playable, float overscan, float scale);
    void sync(double now, bool reducedMotion);
    bool activeFor(std::string_view buffer) const { return buffer_ == buffer; }
    bool open() const { return !buffer_.empty(); }
    InputArea *field() const { return field_; }
    bool handleKey(InputArea *, const InputArea::KeyData &, bool repeat);

  protected:
    void doLayout(Renderer &) override;

  private:
    friend struct BmxNativeTestAccess;
    void resume();
    void replay();
    void updatePaint();
    void updateHud();
    void setControls(unsigned controls, unsigned &held, bool down);

    games::Bmx game_;
    BmxPaint *paint_;
    GameChrome *mast_, *shelf_;
    InputArea *field_;
    Label *score_, *cue_;
    Button *toggle_, *replay_, *close_;
    std::array<Button *, 5> pads_;
    std::function<void()> compose_, requestFrame_;
    std::string buffer_;
    std::optional<double> previous_;
    struct Hud {
        unsigned score, best, combo, flow, award, pending, finishTenths;
        std::string_view cue;
        bool running;
        bool operator==(const Hud &) const = default;
    };
    std::optional<Hud> hud_;
    float overscan_ = 0, scale_ = 1;
    unsigned keyboard_ = 0, pointer_ = 0, padKeys_ = 0, shiftKeys_ = 0;
    std::uint32_t padKey_ = 0;
    bool playable_ = false, running_ = false, reduced_ = false;
};
} // namespace blast
