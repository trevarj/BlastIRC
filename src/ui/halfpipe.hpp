#pragma once

#include "../games/halfpipe.hpp"
#include <array>
#include <functional>
#include <optional>
#include <render/scene/input_area.h>
#include <string>
#include <string_view>

class Box;
class Button;
class Label;

namespace blast {
class HalfpipePaint;
class GameChrome;

class HalfpipeDock final : public Node {
  public:
    HalfpipeDock(std::string focusPrefix, std::function<void()> compose,
                 std::function<void()> close, std::function<void()> requestFrame);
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
    friend struct HalfpipeNativeTestAccess;
    void resume();
    void replay();
    void updatePaint();
    void updateHud();
    void replaceControls(unsigned next, unsigned &source);
    void setControls(unsigned controls, unsigned &held, bool down);

    games::Halfpipe game_;
    HalfpipePaint *paint_;
    GameChrome *mast_, *shelf_;
    InputArea *field_;
    Label *score_, *cue_, *trick_, *rocket_, *drop_;
    Box *pressureTrack_, *pressureFill_;
    Button *toggle_, *replay_, *close_;
    std::array<Button *, 8> pads_;
    std::function<void()> compose_, requestFrame_;
    std::string buffer_;
    std::optional<double> previous_;
    struct Trick {
        int flip = 0, spin = 0;
        bool grab = false;
        bool operator==(const Trick &) const = default;
    };
    struct Hud {
        unsigned score, best, combo, rocketTricks;
        std::string_view cue;
        unsigned award;
        Trick trick;
        games::HalfpipePower power;
        unsigned drops, pressure;
        bool running, airborne, rocketFlight, sweet;
    };
    std::optional<Hud> hud_;
    float overscan_ = 0, scale_ = 1;
    unsigned keyboard_ = 0, letters_ = 0, pointer_ = 0, padKeys_ = 0;
    unsigned shifts_ = 0, heldLetters_ = 0;
    bool playable_ = false, running_ = false, reduced_ = false;
};
} // namespace blast
