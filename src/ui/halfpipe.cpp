#include "halfpipe.hpp"
#include "../render/halfpipe.hpp"
#include "game_skin.hpp"
#include <algorithm>
#include <cmath>
#include <core/input/key_modifiers.h>
#include <memory>
#include <numbers>
#include <ui/controls/box.h>
#include <ui/controls/button.h>
#include <ui/controls/label.h>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace blast {
namespace {
using Control = games::HalfpipeControl;
using Phase = games::HalfpipePhase;
using Landing = games::HalfpipeLanding;
using Pop = games::HalfpipePop;
using Power = games::HalfpipePower;
constexpr float controlShelf = 28;
constexpr auto skin = GameSkin::NightShift;
constexpr unsigned guidePadStart = 6;

constexpr unsigned bit(Control control) { return 1u << static_cast<unsigned>(control); }
constexpr unsigned downArrow = bit(Control::Down), leftArrow = bit(Control::Left),
                   rightArrow = bit(Control::Right), upArrow = bit(Control::Up);
constexpr unsigned guideLeft = bit(Control::GuideLeft), guideRight = bit(Control::GuideRight);
constexpr unsigned flipArrows = leftArrow | rightArrow, guideArrows = guideLeft | guideRight;

constexpr unsigned guideFor(unsigned arrows) {
    return ((arrows & leftArrow) ? guideLeft : 0u) | ((arrows & rightArrow) ? guideRight : 0u);
}
constexpr struct Pad {
    unsigned controls;
    const char *text;
    const char *tip;
} pads[] = {{downArrow, "Pump ↓",
             "Hold Down to pump; release when loaded to launch or fire Rocket. In the air, hold Down to stop rotating and brace."},
            {leftArrow, "Flip ←", "Hold Left to flip left in the air"},
            {upArrow, "Grab ↑", "Hold Up to grab in the air; release before landing"},
            {rightArrow, "Flip →", "Hold Right to flip right in the air"},
            {upArrow | leftArrow, "Spin ↖", "Hold Up + Left to spin left in the air"},
            {upArrow | rightArrow, "Spin ↗", "Hold Up + Right to spin right in the air"},
            {guideLeft, "⇧A", "Hold this pad or Shift+A to steer left on snow or in the air"},
            {guideRight, "⇧D", "Hold this pad or Shift+D to steer right on snow or in the air"}};

unsigned rideControl(std::uint32_t sym) {
    switch (sym) {
    case XKB_KEY_Down: return downArrow;
    case XKB_KEY_Left: return leftArrow;
    case XKB_KEY_Right: return rightArrow;
    case XKB_KEY_Up: return upArrow;
    default: return 0;
    }
}

int trickDegrees(float radians) {
    constexpr int bucket = 5;
    return static_cast<int>(radians * (180. / (bucket * std::numbers::pi))) * bucket;
}

template <class T> T *add(Node &parent) {
    return static_cast<T *>(parent.addChild(std::make_unique<T>()));
}
} // namespace

HalfpipeDock::HalfpipeDock(std::string prefix, std::function<void()> compose,
                           std::function<void()> close, std::function<void()> requestFrame)
    : paint_(add<HalfpipePaint>(*this)),
      mast_(static_cast<GameChrome *>(addChild(std::make_unique<GameChrome>(skin, GamePatch::Header, GameGlyph::Spark)))),
      shelf_(static_cast<GameChrome *>(addChild(std::make_unique<GameChrome>(skin, GamePatch::Footer)))),
      field_(add<InputArea>(*this)), score_(add<Label>(*this)),
      cue_(add<Label>(*this)), trick_(add<Label>(*this)), rocket_(add<Label>(*this)),
      drop_(add<Label>(*this)), pressureTrack_(add<Box>(*this)), pressureFill_(add<Box>(*this)),
      compose_(std::move(compose)), requestFrame_(std::move(requestFrame)) {
    setVisible(false);
    paint_->setHitTestVisible(false);
    field_->setFocusable(true);
    field_->setTabFocusKey(prefix + "field");
    field_->setRetainsFocusOnPointerRelease(true);
    field_->setTooltip("Down pumps on snow and braces in the air. Left/Right flip; Up grabs; "
                       "Up + Left/Right spins. Release the rotation keys to hold your angle. "
                       "Land three full flips, 180° spins or held grabs to bank a Rocket. "
                       "Release early for a Rocket or wait for the late ceiling shot. Shift+A/D steers on snow and in the air. "
                       "Steering is stronger in Low G, where Shift+Left/Right also works. "
                       "Release steering to coast; steer the other way to slow the drift. "
                       "Lift gives extra air, Surge carries carving speed, and Focus strengthens steering. Esc returns to chat.");
    field_->setOnClick([this](const auto &) { resume(); });
    for (auto *label : {score_, cue_, trick_, rocket_, drop_}) {
        label->setHitTestVisible(false);
        label->setMaxLines(1);
        label->setEllipsize(TextEllipsize::End);
    }
    trick_->setTextAlign(TextAlign::Center);
    rocket_->setTextAlign(TextAlign::End);
    drop_->setTextAlign(TextAlign::End);
    for (auto *bar : {pressureTrack_, pressureFill_})
        bar->setHitTestVisible(false);
    pressureTrack_->setFill(rgbHex(0x244962));
    const auto button = [&](std::string_view id, std::string_view text, std::string_view tip,
                            GameGlyph glyph = GameGlyph::None) {
        auto *b = add<Button>(*this);
        b->setText(text);
        styleGameButton(*b, skin, 11, glyph);
        b->setTooltip(tip);
        b->inputArea()->setTabFocusKey(prefix + std::string(id));
        b->inputArea()->setRetainsFocusOnPointerRelease(true);
        return b;
    };
    toggle_ = button("pause", "Pause", "Pause or resume the ride (P)", GameGlyph::Pause);
    toggle_->setOnClick([this] { running_ ? pause() : resume(); });
    replay_ = button("replay", "Replay", "Restart the ride and keep your best score (R)", GameGlyph::Replay);
    replay_->setOnClick([this] { replay(); });
    close_ = button("close", "Close", "Close Night Shift and return to chat", GameGlyph::Close);
    close_->setOnClick(std::move(close));
    for (unsigned i = 0; i < pads_.size(); ++i) {
        const auto &pad = pads[i];
        auto *b = pads_[i] = button("pad-" + std::to_string(i), pad.text, pad.tip);
        b->setOnPress([this, controls = pad.controls](float, float, bool down) {
            if (down)
                resume();
            if (running_)
                setControls(controls, pointer_, down);
        });
        if (i >= guidePadStart)
            b->inputArea()->setOnCancel([this, controls = pad.controls] {
                setControls(controls, pointer_, false);
            });
        else
            b->inputArea()->setOnCancel([this] { pause(); });
    }
    updateHud();
}

float HalfpipeDock::heightFor(float width, float scale) {
    if (width < 300 * scale)
        return 0;
    return (width < 720 * scale ? 146.f : 160.f) * scale;
}

void HalfpipeDock::start(std::string_view buffer) {
    if (!activeFor(buffer)) {
        pause();
        game_.reset();
        buffer_ = buffer;
    }
    setVisible(playable_);
    resume();
}

void HalfpipeDock::close() {
    pause();
    buffer_.clear();
    setVisible(false);
    paint_->setScene(nullptr, reduced_);
}

void HalfpipeDock::resume() {
    if (running_ || !playable_ || !open())
        return;
    running_ = true;
    requestFrame_();
    updateHud();
}

void HalfpipeDock::pause() {
    if (!running_)
        return;
    running_ = false;
    previous_.reset();
    keyboard_ = letters_ = pointer_ = padKeys_ = shifts_ = heldLetters_ = 0;
    game_.clearInput();
    updatePaint();
    updateHud();
}

void HalfpipeDock::replay() {
    pause();
    game_.reset();
    updatePaint();
    resume();
}

void HalfpipeDock::setPlayable(bool playable, float overscan, float scale) {
    playable_ = playable;
    if (!playable_)
        pause();
    setVisible(open() && playable_);
    if (overscan_ != overscan || scale_ != scale) {
        overscan_ = overscan;
        scale_ = scale;
        markLayoutDirty();
    }
}

void HalfpipeDock::sync(double now, bool reducedMotion) {
    const bool changed = reduced_ != reducedMotion;
    reduced_ = reducedMotion;
    const bool impact = game_.scene().phase == Phase::Ceiling;
    if (!running_ && !impact) {
        if (changed && visible())
            updatePaint();
        return;
    }
    const bool guiding = game_.scene().guiding;
    if (game_.advance(now - previous_.value_or(now)) || changed) {
        if (impact != (game_.scene().phase == Phase::Ceiling)) {
            keyboard_ = letters_ = pointer_ = padKeys_ = shifts_ = heldLetters_ = 0;
        } else if (guiding && !game_.scene().guiding) {
            setControls(guideArrows, keyboard_, false);
        }
        updatePaint();
        updateHud();
    }
    if (running_ || game_.scene().phase == Phase::Ceiling) {
        previous_ = now;
        requestFrame_();
    } else {
        previous_.reset();
    }
}

void HalfpipeDock::setControls(unsigned controls, unsigned &held, bool down) {
    replaceControls(down ? held | controls : held & ~controls, held);
}

void HalfpipeDock::replaceControls(unsigned next, unsigned &source) {
    const unsigned before = keyboard_ | letters_ | pointer_ | padKeys_;
    source = next;
    const unsigned after = keyboard_ | letters_ | pointer_ | padKeys_;
    if (const unsigned changed = before ^ after) {
        for (const auto control : {Control::Down, Control::Up, Control::Left, Control::Right,
                                   Control::GuideLeft, Control::GuideRight})
            if (changed & bit(control))
                game_.set(control, (after & bit(control)) != 0);
        updatePaint();
        updateHud();
    }
}

bool HalfpipeDock::handleKey(InputArea *area, const InputArea::KeyData &key, bool repeat) {
    const bool local = !key.preedit && !(key.modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super));
    const unsigned shift = key.sym == XKB_KEY_Shift_L ? 1u : key.sym == XKB_KEY_Shift_R ? 2u : 0u;
    if (shift) {
        if (!key.pressed) {
            shifts_ &= ~shift;
            if (!shifts_) {
                replaceControls(0, letters_);
                setControls(guideArrows, keyboard_, false);
            }
        } else if (local && !repeat && running_) {
            shifts_ |= shift;
            if (game_.scene().guiding)
                replaceControls((keyboard_ & ~flipArrows) | guideFor(keyboard_), keyboard_);
            replaceControls(heldLetters_, letters_);
        }
        return false;
    }
    if (key.pressed && !local)
        return false;
    const bool left = key.sym == XKB_KEY_a || key.sym == XKB_KEY_A;
    const bool right = key.sym == XKB_KEY_d || key.sym == XKB_KEY_D;
    if (left || right) {
        const unsigned control = left ? guideLeft : guideRight;
        if (!key.pressed) {
            heldLetters_ &= ~control;
            setControls(control, letters_, false);
        } else if (!repeat && running_) {
            heldLetters_ |= control;
            if (shifts_ || (key.modifiers & KeyMod::Shift))
                setControls(control, letters_, true);
        }
        return true;
    }
    if (const unsigned control = rideControl(key.sym)) {
        if (control & flipArrows) {
            if (!key.pressed) {
                setControls(control | guideFor(control), keyboard_, false);
                return true;
            }
            const bool steer = shifts_ || (key.modifiers & KeyMod::Shift);
            if (steer && !game_.scene().guiding)
                return false;
            if (!repeat && running_)
                setControls(steer ? guideFor(control) : control, keyboard_, true);
            return true;
        }
        if (!repeat) {
            if (key.pressed && control == downArrow)
                resume();
            if (running_)
                setControls(control, keyboard_, key.pressed);
        }
        return true;
    }
    if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter) {
        if (!key.pressed && padKeys_) {
            setControls(padKeys_, padKeys_, false);
            return true;
        }
        for (unsigned i = 0; i < pads_.size(); ++i) {
            if (!pads_[i]->visible() || pads_[i]->inputArea() != area)
                continue;
            if (key.pressed && !repeat) {
                resume();
                if (running_)
                    setControls(pads[i].controls, padKeys_, true);
            }
            return true;
        }
    }
    if (!key.pressed)
        return false;
    switch (key.sym) {
    case XKB_KEY_Escape:
        if (!repeat) {
            pause();
            compose_();
        }
        return true;
    case XKB_KEY_p:
    case XKB_KEY_P:
        if (!repeat)
            running_ ? pause() : resume();
        return true;
    case XKB_KEY_r:
    case XKB_KEY_R:
        if (!repeat)
            replay();
        return true;
    default: return false;
    }
}

void HalfpipeDock::updatePaint() {
    paint_->setScene(&game_, reduced_);
}

void HalfpipeDock::updateHud() {
    const auto &s = game_.scene();
    using Game = games::Halfpipe;
    const auto drops = static_cast<unsigned>(std::ranges::count_if(s.pickups, [&](const auto &drop) {
        return drop.available && game_.pickupFits(drop);
    }));
    const auto pressure = s.loading && running_ ? unsigned(std::clamp(s.charge, 0.f, 1.f) * 20.f) : 0u;
    Hud next{s.score, s.best, s.combo, s.rocketTricks, {}, 0, {}, s.power, drops, pressure,
             running_, s.phase == Phase::Air, s.rocketFlight, s.sweetSpot};
    const bool ready = next.rocketTricks == Game::rocketCost;
    if (next.airborne)
        next.trick = {trickDegrees(s.direction * s.flipProgress), trickDegrees(s.spinProgress),
                      s.grabbing || s.grabTime >= Game::grabMinimum};
    if (s.phase == Phase::Ceiling)
        next.cue = "Ceiling hit · Restarting";
    else if (!running_)
        next.cue = "Paused · Resume or press ↓";
    else if (s.phase == Phase::Bail)
        next.cue = s.crossed ? "Cross bail · Recovering" : "Bail · Recovering";
    else if (next.airborne) {
        if (s.lowGravity)
            next.cue = "Low G · Shift+A/D";
        else if (s.steering)
            next.cue = s.steering < 0 ? "Air steer ←" : "Air steer →";
        else if (!next.rocketFlight && s.airTime < .68f)
            next.cue = s.pop == Pop::Perfect ? "Perfect pop" : s.pop == Pop::High ? "High pop" : "Low pop";
    } else if (s.loading && s.loaded && s.popWindow) {
        next.cue = game_.ceilingShotReady() ? "Ceiling shot · Release ↓"
                   : ready                 ? "Release ↓ for Rocket"
                   : next.sweet            ? "Perfect · Release ↓ now"
                                           : "Loaded · Release ↓ now";
    } else if (s.loading) {
        next.cue = s.y > Game::wallHeight - .3f ? "Too late · Keep pumping" :
                   s.loaded ? "Loaded · Keep climbing" : "Hold ↓ through the curve";
    } else if (s.x * s.direction > 0 && s.pop == Pop::Perfect) {
        next.cue = "Perfect release · Rising";
    } else if (s.resultTime > 0 && s.landing != Landing::None && s.landing != Landing::Bail) {
        if (s.crossed)
            next.cue = s.landing == Landing::Clean ? "Clean cross" : "Sketchy cross";
        else
            next.cue = s.landing == Landing::Clean ? "Clean" : "Sketchy save";
        next.award = s.lastAward;
    } else if (s.pop == Pop::Missed) {
        next.cue = "Missed · Release ↓ while climbing";
    } else if (s.steering) {
        next.cue = s.steering < 0 ? "Edge ←" : "Edge →";
    } else
        next.cue = ready ? "Hold ↓ for Rocket" : "Hold ↓ to pump · Release while climbing";

    if (!hud_ || hud_->score != next.score || hud_->best != next.best || hud_->combo != next.combo) {
        std::string points = "Night Shift · " + std::to_string(next.score);
        if (next.combo > 1)
            points += " ×" + std::to_string(next.combo);
        if (next.best > next.score)
            points += " · Best " + std::to_string(next.best);
        score_->setText(points);
    }
    if (!hud_ || hud_->running != next.running) {
        toggle_->setText(next.running ? "Pause" : "Resume");
        styleGameButton(*toggle_, skin, 11 * scale_, next.running ? GameGlyph::Pause : GameGlyph::Play);
    }
    if (!hud_ || hud_->airborne != next.airborne)
        pads_.front()->setText(next.airborne ? "Brace ↓" : "Pump ↓");
    if (!hud_ || hud_->cue != next.cue || hud_->award != next.award) {
        cue_->setVisible(next.award || !next.cue.empty());
        if (next.award)
            cue_->setText(std::string(next.cue) + " +" + std::to_string(next.award));
        else
            cue_->setText(next.cue);
    }
    if (!hud_ || hud_->rocketTricks != next.rocketTricks || hud_->rocketFlight != next.rocketFlight) {
        if (next.rocketFlight)
            rocket_->setText("Rocket flight");
        else if (ready)
            rocket_->setText("Rocket ready");
        else
            rocket_->setText("Rocket " + std::to_string(next.rocketTricks) + "/" +
                             std::to_string(Game::rocketCost) + " tricks");
    }
    if (!hud_ || hud_->power != next.power || hud_->drops != next.drops) {
        drop_->setVisible(next.power != Power::None || next.drops > 0);
        switch (next.power) {
        case Power::Lift: drop_->setText("Lift · Extra air"); break;
        case Power::Surge: drop_->setText("Surge · Carry speed"); break;
        case Power::Focus: drop_->setText("Focus · Stronger steer"); break;
        case Power::None:
            if (next.drops)
                drop_->setText("Chase air drops · " + std::to_string(next.drops));
            else
                drop_->setText("");
            break;
        }
    }
    if (!hud_ || hud_->pressure != next.pressure || hud_->sweet != next.sweet) {
        pressureTrack_->setVisible(next.pressure > 0);
        pressureFill_->setVisible(next.pressure > 0);
        pressureFill_->setFill(gameInk(skin, next.sweet ? GameInk::Warning : GameInk::Accent));
        pressureFill_->setSize(pressureTrack_->width() * next.pressure / 20.f, pressureTrack_->height());
    }
    if (!hud_ || hud_->trick != next.trick) {
        std::string text;
        if (next.trick.flip) {
            text = next.trick.flip > 0 ? "Backflip" : "Frontflip";
            const int degrees = std::abs(next.trick.flip);
            if (degrees >= 360)
                text += " ×" + std::to_string(degrees / 360);
            if (degrees % 360)
                text += (degrees >= 360 ? " +" : " ") + std::to_string(degrees % 360) + "°";
        }
        if (next.trick.spin) {
            if (!text.empty())
                text += " · ";
            text += next.trick.spin > 0 ? "Spin → " : "Spin ← ";
            text += std::to_string(std::abs(next.trick.spin)) + "°";
        }
        if (next.trick.grab) {
            if (!text.empty())
                text += " · ";
            text += "Grab";
        }
        trick_->setVisible(!text.empty());
        trick_->setText(text);
    }
    hud_ = next;
}

void HalfpipeDock::doLayout(Renderer &renderer) {
    const float s = scale_;
    const float pad = 6 * s, buttonHeight = 24 * s, gap = 3 * s;
    const float rideHeight = std::max(0.f, height() - controlShelf * s);
    const auto projection = games::HalfpipeProjection::fit(width(), rideHeight, overscan_);
    paint_->setPosition(0, -overscan_);
    paint_->setSize(width(), rideHeight + overscan_);
    paint_->setProjection(projection);
    game_.setCeiling(projection.ceiling());
    updatePaint();
    updateHud();
    field_->setSize(width(), height());
    float right = width() - pad;
    for (const auto &[button, extent] :
         std::array{std::pair{close_, 50.f}, std::pair{replay_, 55.f}, std::pair{toggle_, 64.f}}) {
        const float w = extent * s;
        right -= w;
        button->setFontSize(11 * s);
        button->setPadding(0, 7 * s);
        button->setControlHeight(buttonHeight);
        button->arrange(renderer, {right, pad, w, buttonHeight});
        right -= gap;
    }
    gameLabel(*score_, skin, 11 * s);
    gameLabel(*cue_, skin, 11 * s, GameInk::Accent);
    gameLabel(*trick_, skin, 13 * s);
    gameLabel(*rocket_, skin, 11 * s, GameInk::Warning);
    gameLabel(*drop_, skin, 11 * s);
    for (auto *label : {score_, cue_, trick_, rocket_, drop_})
        label->setShadow(rgba(.02f, .04f, .08f, .9f), 0, s);
    const float scoreWidth = std::min(224 * s, std::max(0.f, right - pad));
    const float mastInset = 20 * s, scoreText = std::max(0.f, scoreWidth - mastInset);
    mast_->arrange(renderer, {pad * .5f, pad * .5f, scoreWidth + pad * .5f, 29 * s});
    shelf_->arrange(renderer, {0, height() - controlShelf * s, width(), controlShelf * s});
    score_->setMaxWidth(scoreText);
    score_->arrange(renderer, {pad + mastInset, pad, scoreText, buttonHeight});
    const float hudWidth = width() - 2 * pad;
    const float rocketWidth = 100 * s;
    const float cueWidth = std::min(250 * s, hudWidth - rocketWidth - gap);
    const float infoY = pad + buttonHeight * 2;
    if (cue_->visible()) {
        cue_->setMaxWidth(cueWidth);
        cue_->arrange(renderer, {pad, infoY, cueWidth, buttonHeight});
    }
    rocket_->setMinWidth(rocketWidth);
    rocket_->setMaxWidth(rocketWidth);
    rocket_->arrange(renderer, {width() - pad - rocketWidth, infoY, rocketWidth, buttonHeight});
    if (drop_->visible()) {
        const float dropWidth = 138 * s;
        drop_->setMaxWidth(dropWidth);
        drop_->arrange(renderer, {width() - pad - dropWidth, infoY + 15 * s, dropWidth, buttonHeight});
    }
    if (trick_->visible()) {
        trick_->setMinWidth(hudWidth);
        trick_->setMaxWidth(hudWidth);
        trick_->arrange(renderer, {pad, pad + buttonHeight, hudWidth, buttonHeight});
    }
    const float small = 26 * s, gaps = gap * (pads_.size() - 1);
    const float buttonWidth = std::min(68 * s, (width() - 2 * pad - gaps - 2 * small) / guidePadStart);
    float x = (width() - buttonWidth * guidePadStart - gaps - 2 * small) / 2;
    const float meterWidth = buttonWidth - 8 * s;
    pressureTrack_->setPosition(x + 4 * s, height() - 3.5f * s);
    pressureTrack_->setSize(meterWidth, 2 * s);
    pressureFill_->setPosition(pressureTrack_->x(), pressureTrack_->y());
    pressureFill_->setSize(meterWidth * (hud_ ? hud_->pressure / 20.f : 0.f), 2 * s);
    for (unsigned i = 0; i < pads_.size(); ++i) {
        auto *b = pads_[i];
        const float extent = i < guidePadStart ? buttonWidth : small;
        b->setFontSize(11 * s);
        b->setPadding(0, s);
        b->setControlHeight(buttonHeight);
        b->arrange(renderer, {x, height() - buttonHeight - pad, extent, buttonHeight});
        x += extent + gap;
    }
    Node::doLayout(renderer);
}
} // namespace blast
