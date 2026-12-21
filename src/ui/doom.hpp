#pragma once

#include "../games/breach.hpp"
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
struct Buffer;
struct Model;
class BreachPaint;
class GameChrome;

using DoomNicknames = std::array<std::string, games::Breach::enemyCount>;
bool doomBufferEligible(const Buffer &buffer);
DoomNicknames doomNicknames(const Model &model, const Buffer &buffer);

class DoomDock final : public Node {
  public:
    DoomDock(std::string prefix, std::function<void()> compose, std::function<void()> close,
             std::function<void()> requestFrame);
    static float heightFor(float width, float scale);
    void start(std::string_view buffer, DoomNicknames names);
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
    friend struct DoomNativeTestAccess;
    void resume();
    void replay();
    void updateView();
    void updateTags();
    void updateHud();

    games::Breach game_;
    Box *background_;
    BreachPaint *paint_;
    GameChrome *shelf_, *vitals_;
    InputArea *field_;
    Label *stats_, *cue_;
    Button *toggle_, *replay_, *close_;
    std::array<Label *, games::Breach::enemyCount> tags_{};
    std::function<void()> compose_, requestFrame_;
    std::string buffer_;
    std::optional<double> previous_;
    struct Hud {
        std::string_view cue;
        int health, ammo, kills;
        bool key, running, playing;
        bool operator==(const Hud &) const = default;
    };
    std::optional<Hud> hud_;
    float scale_ = 1;
    unsigned held_ = 0;
    bool playable_ = false, running_ = false, reduced_ = false, callsignsOnly_ = true;
};
} // namespace blast
