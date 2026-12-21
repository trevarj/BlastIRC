#pragma once

#include <render/core/color.h>
#include <render/core/renderer.h>
#include <render/scene/custom_draw_node.h>

class Button;
class Label;

namespace blast {

enum class GameSkin { SignalRidge, NightShift, RelayBelow, FuseJump, FuseClimb, Aquarium, Breakout, Glassfall };
enum class GamePatch { Header, Footer, Badge, Key, Glyph };
enum class GameInk { Primary, Muted, Accent, Warning };
enum class GameGlyph { None, Pause, Play, Replay, Close, Back, Up, Down, Left, Right,
                       Jump, Grab, Spin, Heart, Target, Wave, Spark, Key, Drop, Gear,
                       Boot, Fuel, Shield, Trophy, Step, Filter, Link, Core, Asteroid, Previous, Next, Flame };

const TextFont &gameFont(GameSkin skin);
Color gameInk(GameSkin skin, GameInk ink = GameInk::Primary);
void gameLabel(Label &label, GameSkin skin, float fontSize, GameInk ink = GameInk::Primary);
void styleGameButton(Button &button, GameSkin skin, float fontSize, GameGlyph glyph = GameGlyph::None);
void setGameButtonSelected(Button &button, bool selected);

class GameChrome final : public CustomDrawNode {
  public:
    GameChrome(GameSkin skin, GamePatch patch, GameGlyph glyph = GameGlyph::None);
    void draw(RenderBackend &, const CustomDrawContext &) const override;
    void setSkin(GameSkin skin);
    void setGlyph(GameGlyph glyph);

  private:
    friend void styleGameButton(Button &, GameSkin, float, GameGlyph);
    friend void setGameButtonSelected(Button &, bool);
    GameSkin skin_;
    GamePatch patch_;
    GameGlyph glyph_;
    const Button *button_ = nullptr;
    bool selected_ = false;
};

} // namespace blast
