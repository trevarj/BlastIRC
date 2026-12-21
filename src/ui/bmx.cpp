#include "bmx.hpp"
#include "../render/bmx.hpp"
#include "game_skin.hpp"
#include <algorithm>
#include <cmath>
#include <core/input/key_modifiers.h>
#include <memory>
#include <ui/controls/button.h>
#include <ui/controls/label.h>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace blast {
namespace {
using Control = games::BmxControl;
using Phase = games::BmxPhase;
using Landing = games::BmxLanding;
constexpr float controlShelf = 32;
constexpr auto skin = GameSkin::SignalRidge;

constexpr unsigned bit(Control control) { return 1u << static_cast<unsigned>(control); }
constexpr struct Pad {
    Control control;
    const char *text;
    const char *tip;
    float width;
} pads[] = {{Control::Pedal, "↑ Pedal", "Accelerate forward on the ground or in the air", 78},
            {Control::Brake, "↓ Brake", "Slow down on the ground or in the air", 82},
            {Control::Left, "← ↶", "While rolling, hold to pull up into a backflip; release at the landing cue", 44},
            {Control::Right, "→ ↷", "Shift weight forward on the ground; spin clockwise in the air", 44},
            {Control::Trick, "Shift Trick", "Hold in the air for a one-hander; release for a clean landing", 108}};
constexpr float padWidths = [] {
    float width = 0;
    for (const auto &pad : pads)
        width += pad.width;
    return width;
}();

template <class T> T *add(Node &parent) {
    return static_cast<T *>(parent.addChild(std::make_unique<T>()));
}
} // namespace

BmxDock::BmxDock(std::string prefix, std::function<void()> compose, std::function<void()> close,
                 std::function<void()> requestFrame)
    : paint_(add<BmxPaint>(*this)),
      mast_(static_cast<GameChrome *>(addChild(std::make_unique<GameChrome>(skin, GamePatch::Header, GameGlyph::Gear)))),
      shelf_(static_cast<GameChrome *>(addChild(std::make_unique<GameChrome>(skin, GamePatch::Footer)))),
      field_(add<InputArea>(*this)), score_(add<Label>(*this)),
      cue_(add<Label>(*this)), compose_(std::move(compose)), requestFrame_(std::move(requestFrame)) {
    setVisible(false);
    field_->setFocusable(true);
    field_->setTabFocusKey(prefix + "field");
    field_->setRetainsFocusOnPointerRelease(true);
    field_->setTooltip("Up accelerates · Down brakes · Left leans back, Right leans forward · "
                       "Flat backflip: roll, hold Left to pull up, then release it at the landing cue · "
                       "Hold Shift for a one-hander · Ride to the checkered flag · Replay (R) · Esc returns to chat");
    field_->setOnClick([this](const auto &) { resume(); });
    for (auto *label : {score_, cue_}) {
        label->setHitTestVisible(false);
        label->setMaxLines(1);
        label->setEllipsize(TextEllipsize::End);
    }
    cue_->setTextAlign(TextAlign::Center);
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
    replay_ = button("replay", "Replay", "Restart from the trailhead and keep your best score (R)", GameGlyph::Replay);
    replay_->setOnClick([this] { replay(); });
    close_ = button("close", "Close", "Close Signal Ridge and return to chat", GameGlyph::Close);
    close_->setOnClick(std::move(close));
    for (unsigned i = 0; i < pads_.size(); ++i) {
        const auto &pad = pads[i];
        auto *b = pads_[i] = button("pad-" + std::to_string(i), pad.text, pad.tip);
        b->setOnPress([this, control = bit(pad.control)](float, float, bool down) {
            if (down)
                resume();
            if (running_)
                setControls(control, pointer_, down);
        });
        b->inputArea()->setOnCancel([this] { pause(); });
    }
    updateHud();
}

float BmxDock::heightFor(float width, float scale) {
    if (width < 320 * scale)
        return 0;
    return (width < 720 * scale ? 166.f : 180.f) * scale;
}

void BmxDock::start(std::string_view buffer) {
    if (!activeFor(buffer)) {
        pause();
        game_.reset();
        buffer_ = buffer;
    }
    setVisible(playable_);
    resume();
}

void BmxDock::close() {
    pause();
    buffer_.clear();
    setVisible(false);
    updatePaint();
}

void BmxDock::resume() {
    if (running_ || !playable_ || !open() || game_.scene().phase == Phase::Finished)
        return;
    running_ = true;
    requestFrame_();
    updateHud();
}

void BmxDock::pause() {
    if (!running_)
        return;
    running_ = false;
    previous_.reset();
    keyboard_ = pointer_ = padKeys_ = shiftKeys_ = 0;
    padKey_ = 0;
    game_.clearInput();
    updatePaint();
    updateHud();
}

void BmxDock::replay() {
    pause();
    game_.reset();
    updatePaint();
    resume();
}

void BmxDock::setPlayable(bool playable, float overscan, float scale) {
    playable_ = playable;
    if (!playable_)
        pause();
    setVisible(open() && playable_);
    overscan_ = overscan;
    scale_ = scale;
}

void BmxDock::sync(double now, bool reducedMotion) {
    const bool changed = reduced_ != reducedMotion;
    reduced_ = reducedMotion;
    if (!running_) {
        if (changed && visible())
            updatePaint();
        return;
    }
    if (game_.advance(now - previous_.value_or(now)) || changed) {
        if (game_.scene().phase == Phase::Finished) {
            pause();
            return;
        }
        updatePaint();
        updateHud();
    }
    previous_ = now;
    requestFrame_();
}

void BmxDock::setControls(unsigned controls, unsigned &held, bool down) {
    const unsigned before = keyboard_ | pointer_ | padKeys_;
    held = down ? held | controls : held & ~controls;
    const unsigned after = keyboard_ | pointer_ | padKeys_;
    if (const unsigned changed = before ^ after) {
        for (const auto &pad : pads)
            if (const unsigned mask = bit(pad.control); changed & mask)
                game_.set(pad.control, (after & mask) != 0);
        updatePaint();
        updateHud();
    }
}

bool BmxDock::handleKey(InputArea *area, const InputArea::KeyData &key, bool repeat) {
    if (key.pressed && (key.preedit || (key.modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super))))
        return false;
    if (key.sym == XKB_KEY_space)
        return true;
    if (!key.pressed && padKey_ && key.sym == padKey_) {
        setControls(padKeys_, padKeys_, false);
        padKey_ = 0;
        return true;
    }
    unsigned control = 0;
    switch (key.sym) {
    case XKB_KEY_Up: control = bit(Control::Pedal); break;
    case XKB_KEY_Down: control = bit(Control::Brake); break;
    case XKB_KEY_Left: control = bit(Control::Left); break;
    case XKB_KEY_Right: control = bit(Control::Right); break;
    case XKB_KEY_Shift_L:
    case XKB_KEY_Shift_R:
        if (running_ && !repeat) {
            const unsigned shift = key.sym == XKB_KEY_Shift_L ? 1u : 2u;
            shiftKeys_ = key.pressed ? shiftKeys_ | shift : shiftKeys_ & ~shift;
            setControls(bit(Control::Trick), keyboard_, shiftKeys_ != 0);
        }
        return true;
    }
    if (control) {
        if (!repeat) {
            if (key.pressed && control == bit(Control::Pedal))
                resume();
            if (running_)
                setControls(control, keyboard_, key.pressed);
        }
        return true;
    }
    if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter) {
        for (unsigned i = 0; i < pads_.size(); ++i) {
            if (pads_[i]->inputArea() != area)
                continue;
            if (key.pressed && !repeat && !padKey_) {
                resume();
                if (running_) {
                    padKey_ = key.sym;
                    setControls(bit(pads[i].control), padKeys_, true);
                }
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

void BmxDock::updatePaint() {
    paint_->setScene(open() ? &game_ : nullptr, std::max(0.f, height() - controlShelf * scale_),
                     reduced_);
}

void BmxDock::updateHud() {
    const auto &s = game_.scene();
    const auto finish = s.phase == Phase::Finished ? unsigned(std::round(s.elapsed * 10)) : 0;
    Hud next{s.score, s.best, s.combo, s.flow, 0, 0, finish, {}, running_};
    if (finish)
        next.cue = "Finished";
    else if (!running_)
        next.cue = "Paused · Resume or press ↑";
    else if (s.phase == Phase::Bail)
        next.cue = "Bail · Remounting here";
    else if (s.phase == Phase::Air) {
        next.pending = s.pending;
        if (s.trick)
            next.cue = "One-hander · Release to land clean";
        else if (s.releaseWindow)
            next.cue = s.angularVelocity > 0 ? "Release ← to land the backflip"
                                            : "Release → to land the frontflip";
        else if (s.landingReady && s.vy < 0 && s.height < 1)
            next.cue = "Lined up · Release rotation arrows";
        else
            next.cue = "← backflip · → frontflip";
    } else if (s.wheelie) {
        const unsigned lean =
            (keyboard_ | pointer_ | padKeys_) & (bit(Control::Left) | bit(Control::Right));
        next.cue = s.pedaling && lean == bit(Control::Left) ? "Wheelie · Hold ← to flip"
                                                          : "Wheelie · Release ← to lower the front tire";
    } else if (s.resultTime > 0 && s.landing != Landing::None && s.landing != Landing::Bail) {
        const bool clean = s.landing == Landing::Clean;
        if (s.flips)
            next.cue = clean ? "Clean backflip" : "Sketchy backflip";
        else if (s.frontFlips)
            next.cue = clean ? "Clean frontflip" : "Sketchy frontflip";
        else if (s.trickTime >= .2f)
            next.cue = clean ? "Clean one-hander" : "Sketchy one-hander";
        else
            next.cue = clean ? "Clean landing" : "Sketchy landing";
        next.award = s.lastAward;
    } else
        next.cue = "↑ pedal · Hold ← to pull a backflip";

    if (hud_ == next)
        return;
    if (!hud_ || hud_->score != next.score || hud_->best != next.best || hud_->combo != next.combo ||
        hud_->flow != next.flow) {
        std::string points = std::to_string(next.score);
        if (next.combo > 1)
            points += " ×" + std::to_string(next.combo);
        if (next.flow)
            points += " · Flow " + std::to_string(next.flow) + "/" + std::to_string(games::Bmx::maxFlow);
        else
            points += " · Signal Ridge";
        if (next.best > next.score)
            points += " · Best " + std::to_string(next.best);
        score_->setText(points);
    }
    if (!hud_ || hud_->running != next.running || hud_->finishTenths != next.finishTenths) {
        toggle_->setText(finish ? "Done" : next.running ? "Pause" : "Resume");
        toggle_->setEnabled(!finish);
        styleGameButton(*toggle_, skin, 11 * scale_,
                        finish ? GameGlyph::Trophy : next.running ? GameGlyph::Pause : GameGlyph::Play);
    }
    if (!hud_ || hud_->cue != next.cue || hud_->award != next.award || hud_->pending != next.pending ||
        hud_->finishTenths != next.finishTenths) {
        if (finish)
            cue_->setText("Finished · " + std::to_string(finish / 10) + "." +
                          std::to_string(finish % 10) + " s · Replay (R)");
        else if (next.award)
            cue_->setText(std::string(next.cue) + " +" + std::to_string(next.award));
        else if (next.pending)
            cue_->setText(std::to_string(next.pending) + " pending · " + std::string(next.cue));
        else
            cue_->setText(next.cue);
    }
    hud_ = next;
}

void BmxDock::doLayout(Renderer &renderer) {
    const float s = scale_;
    const float pad = 6 * s, buttonHeight = 24 * s, gap = 3 * s;
    paint_->setPosition(0, -overscan_);
    paint_->setSize(width(), std::max(0.f, height() + overscan_ - controlShelf * s));
    updatePaint();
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
    for (auto *label : {score_, cue_})
        label->setShadow(rgba(.08f, .04f, .03f, .95f), 0, s);
    const bool compact = width() < 720 * s;
    const float scoreWidth = std::min(237 * s, std::max(0.f, right - pad));
    const float mastInset = 20 * s, scoreText = std::max(0.f, scoreWidth - mastInset);
    mast_->arrange(renderer, {pad * .5f, pad * .5f, scoreWidth + pad * .5f, 29 * s});
    shelf_->arrange(renderer, {0, height() - controlShelf * s, width(), controlShelf * s});
    score_->setMaxWidth(scoreText);
    score_->arrange(renderer, {pad + mastInset, pad, scoreText, buttonHeight});
    const float cueLeft = compact ? pad : pad + scoreWidth + gap;
    const float cueWidth = std::max(0.f, compact ? width() - 2 * pad : right - gap - cueLeft);
    cue_->setMinWidth(cueWidth);
    cue_->setMaxWidth(cueWidth);
    cue_->arrange(renderer, {cueLeft, compact ? pad + buttonHeight : pad, cueWidth, buttonHeight});
    const float gaps = gap * (pads_.size() - 1);
    const float padScale = std::clamp((width() - 2 * pad - gaps) / padWidths, 0.f, s);
    float x = (width() - padWidths * padScale - gaps) / 2;
    for (std::size_t i = 0; i < pads_.size(); ++i) {
        auto *b = pads_[i];
        const float buttonWidth = pads[i].width * padScale;
        b->setFontSize(11 * s);
        b->setPadding(0, 3 * s);
        b->setControlHeight(buttonHeight);
        b->arrange(renderer, {x, height() - buttonHeight - pad, buttonWidth, buttonHeight});
        x += buttonWidth + gap;
    }
    Node::doLayout(renderer);
}
} // namespace blast
