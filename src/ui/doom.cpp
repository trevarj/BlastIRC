#include "doom.hpp"
#include "../model.hpp"
#include "../render/breach.hpp"
#include "game_skin.hpp"
#include <algorithm>
#include <core/input/key_modifiers.h>
#include <glib.h>
#include <memory>
#include <ranges>
#include <ui/controls/box.h>
#include <ui/controls/button.h>
#include <ui/controls/label.h>
#include <utility>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace blast {
namespace {
using Control = games::BreachControl;
using Phase = games::BreachPhase;
constexpr auto controls = std::to_array<std::pair<xkb_keysym_t, Control>>({
    {XKB_KEY_w, Control::Forward},    {XKB_KEY_Up, Control::Forward},
    {XKB_KEY_s, Control::Back},       {XKB_KEY_Down, Control::Back},
    {XKB_KEY_a, Control::StrafeLeft}, {XKB_KEY_d, Control::StrafeRight},
    {XKB_KEY_Left, Control::Left},    {XKB_KEY_Right, Control::Right},
    {XKB_KEY_space, Control::Fire},
});
constexpr auto help = "WASD move · ←/→ turn · Space fires · P pauses · R replays · Esc returns to chat";
constexpr std::array<std::string_view, games::Breach::enemyCount> callsigns{
    "Cinder 01", "Lumen 02", "Ferrite 03", "Beacon 04", "Vapor 05", "Quartz 06",
};
constexpr float shelf = 53;
constexpr auto skin = GameSkin::RelayBelow;

template <class T> T *add(Node &parent) {
    return static_cast<T *>(parent.addChild(std::make_unique<T>()));
}
} // namespace

bool doomBufferEligible(const Buffer &buffer) {
    return !buffer.archived && !buffer.server.empty() && !buffer.target.empty() &&
           (buffer.kind == "channel" || buffer.kind == "query");
}

DoomNicknames doomNicknames(const Model &model, const Buffer &buffer) {
    DoomNicknames names;
    if (!doomBufferEligible(buffer))
        return names;
    const auto network = model.networks.find(buffer.server);
    const auto mapping = network == model.networks.end() ? std::string_view{"rfc1459"}
                                                        : std::string_view{network->second.caseMapping};
    const auto own = network == model.networks.end() ? std::string_view{}
                                                    : std::string_view{network->second.nick};
    std::size_t count = 0;
    constexpr std::size_t recentRows = 96;
    for (const auto &row : buffer.messages | std::views::reverse | std::views::take(recentRows)) {
        if (row.own || row.pending || row.deleted || row.presence ||
            row.activity != ActivityKind::None || !row.sourceBuffer.empty() ||
            (!row.liveChat && row.previewOrigin != PreviewOrigin::Chat) ||
            !irc::validNickname(row.nick) || !g_utf8_validate(row.nick.data(), row.nick.size(), nullptr) ||
            irc::casefoldEqual(own, row.nick, mapping) ||
            effectiveFoolDisplay(model, buffer, row.nick, false) == FoolDisplay::Hidden)
            continue;
        if (std::any_of(names.begin(), names.begin() + count, [&](const auto &name) {
                return irc::casefoldEqual(name, row.nick, mapping);
            }))
            continue;
        names[count++] = row.nick;
        if (count == names.size())
            break;
    }
    return names;
}

DoomDock::DoomDock(std::string prefix, std::function<void()> compose, std::function<void()> close,
                   std::function<void()> requestFrame)
    : background_(add<Box>(*this)), paint_(add<BreachPaint>(*this)),
      shelf_(static_cast<GameChrome *>(addChild(std::make_unique<GameChrome>(skin, GamePatch::Footer)))),
      vitals_(static_cast<GameChrome *>(addChild(std::make_unique<GameChrome>(skin, GamePatch::Badge, GameGlyph::Heart)))),
      field_(add<InputArea>(*this)),
      stats_(add<Label>(*this)), cue_(add<Label>(*this)), compose_(std::move(compose)),
      requestFrame_(std::move(requestFrame)) {
    setVisible(false);
    setClipChildren(true);
    background_->setHitTestVisible(false);
    field_->setFocusable(true);
    field_->setTabStop(true);
    field_->setTabFocusKey(prefix + "field");
    field_->setRetainsFocusOnPointerRelease(true);
    field_->setTooltip(help);
    field_->setOnClick([this](const auto &) { resume(); });
    const auto styleLabel = [](Label &label) {
        label.setUseMarkup(false);
        label.setHitTestVisible(false);
        label.setMaxLines(1);
        label.setEllipsize(TextEllipsize::End);
    };
    for (auto *label : {stats_, cue_})
        styleLabel(*label);
    for (auto *&tag : tags_) {
        tag = add<Label>(*this);
        styleLabel(*tag);
        tag->setTextAlign(TextAlign::Center);
        tag->setVisible(false);
    }
    const auto button = [&](std::string_view id, std::string_view text, std::string_view tip, GameGlyph glyph) {
        auto *b = add<Button>(*this);
        b->setTabStop(true);
        b->setText(text);
        styleGameButton(*b, skin, 11, glyph);
        b->setTooltip(tip);
        b->inputArea()->setTabFocusKey(prefix + std::string(id));
        b->inputArea()->setRetainsFocusOnPointerRelease(true);
        return b;
    };
    toggle_ = button("pause", "Pause", "Pause or resume the game (P)", GameGlyph::Pause);
    toggle_->setOnClick([this] { running_ ? pause() : resume(); });
    replay_ = button("replay", "Replay", "Restart Relay Below (R)", GameGlyph::Replay);
    replay_->setOnClick([this] { replay(); });
    close_ = button("close", "Close", "Close Relay Below and return to chat", GameGlyph::Close);
    close_->setOnClick(std::move(close));
}

float DoomDock::heightFor(float width, float scale) {
    if (width < 336 * scale)
        return 0;
    return std::clamp(width * .29f, 160 * scale, 222 * scale) + shelf * scale;
}

void DoomDock::start(std::string_view buffer, DoomNicknames names) {
    buffer_ = buffer;
    callsignsOnly_ = names.front().empty();
    for (std::size_t i = 0; i < tags_.size(); ++i)
        tags_[i]->setText(names[i].empty() ? callsigns[i] : std::string_view{names[i]});
    setVisible(playable_);
    replay();
}

void DoomDock::close() {
    pause();
    buffer_.clear();
    for (auto *tag : tags_) {
        tag->setVisible(false);
        tag->setText({});
    }
    setVisible(false);
    paint_->setScene(nullptr, reduced_);
}

void DoomDock::resume() {
    if (running_ || !visible() || game_.scene().phase != Phase::Playing)
        return;
    running_ = true;
    updateHud();
    requestFrame_();
}

void DoomDock::pause() {
    if (!running_)
        return;
    running_ = false;
    previous_.reset();
    held_ = 0;
    game_.clearInput();
    updateHud();
}

void DoomDock::replay() {
    pause();
    game_.reset();
    resume();
    updateView();
}

void DoomDock::setPlayable(bool playable, float, float scale) {
    playable_ = playable;
    if (!playable_)
        pause();
    if (scale_ != scale) {
        scale_ = scale;
        markLayoutDirty();
    }
    setVisible(open() && playable_);
}

void DoomDock::sync(double now, bool reducedMotion) {
    const bool preferenceChanged = reduced_ != reducedMotion;
    reduced_ = reducedMotion;
    bool repaint = preferenceChanged;
    if (running_) {
        repaint |= game_.advance(now - previous_.value_or(now));
        previous_ = now;
        if (game_.scene().phase != Phase::Playing)
            pause();
        else
            requestFrame_();
    }
    if (repaint && visible())
        updateView();
}

bool DoomDock::handleKey(InputArea *area, const InputArea::KeyData &key, bool repeat) {
    if (key.pressed && (key.preedit || (key.modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super))))
        return false;
    const auto sym = xkb_keysym_to_lower(key.sym);
    for (std::size_t i = 0; i < controls.size(); ++i) {
        const auto [symbol, control] = controls[i];
        const unsigned bit = 1u << i;
        if (sym != symbol || (control == Control::Fire && area != field_ && !(held_ & bit)))
            continue;
        if (!repeat && running_) {
            held_ = key.pressed ? held_ | bit : held_ & ~bit;
            bool down = false;
            for (std::size_t j = 0; j < controls.size(); ++j)
                down |= controls[j].second == control && (held_ & (1u << j));
            game_.set(control, down);
        }
        return true;
    }
    if (!key.pressed)
        return false;
    switch (sym) {
    case XKB_KEY_Escape:
        if (!repeat) {
            pause();
            compose_();
        }
        return true;
    case XKB_KEY_p:
        if (!repeat)
            running_ ? pause() : resume();
        return true;
    case XKB_KEY_r:
        if (!repeat)
            replay();
        return true;
    default: return false;
    }
}

void DoomDock::updateView() {
    paint_->setScene(&game_, reduced_);
    updateTags();
    updateHud();
}

void DoomDock::updateTags() {
    const float w = paint_->width(), h = paint_->height();
    for (std::size_t i = 0; i < tags_.size(); ++i) {
        auto &tag = *tags_[i];
        const auto projected =
            w > 0 && h > 0 && game_.scene().phase == Phase::Playing ? game_.project(i, w, h)
                                                                   : games::BreachTag{};
        tag.setVisible(projected.visible);
        if (!projected.visible)
            continue;
        const float left = std::clamp(projected.x * w - tag.width() / 2, 0.f,
                                      std::max(0.f, w - tag.width())) + paint_->x();
        float top = std::max(0.f, projected.y * h - tag.height() - 2 * scale_);
        for (std::size_t j = i; j-- > 0;) {
            const auto &prior = *tags_[j];
            if (prior.visible() && left + tag.width() > prior.x() && left < prior.x() + prior.width() &&
                top < prior.y() + prior.height() && top + tag.height() > prior.y())
                top = prior.y() - tag.height();
        }
        if (top < 0) {
            tag.setVisible(false);
        } else {
            tag.setPosition(left, top);
        }
    }
}

void DoomDock::updateHud() {
    const auto &s = game_.scene();
    std::string_view cue = "Find the keycard · WASD move · ←/→ turn · Space fire";
    if (s.phase == Phase::Won)
        cue = "Relay restored · Replay or close";
    else if (s.phase == Phase::Dead)
        cue = "Signal lost · Replay or close";
    else if (!running_)
        cue = "Paused · Resume or press P";
    else if (s.key)
        cue = "Keycard found · Reach the exit · WASD move · ←/→ turn · Space fire";
    else if (callsignsOnly_)
        cue = "No recent chat authors · Practice drones · Find the keycard";
    const Hud next{cue, s.health, s.ammo, s.kills, s.key, running_, s.phase == Phase::Playing};
    if (hud_ == next)
        return;
    if (!hud_ || hud_->health != next.health || hud_->ammo != next.ammo || hud_->key != next.key ||
        hud_->kills != next.kills) {
        stats_->setText("HP " + std::to_string(s.health) + " · Ammo " + std::to_string(s.ammo) +
                        " · " + std::to_string(s.kills) + "/" + std::to_string(tags_.size()) +
                        (s.key ? " · Key ✓" : " · Key —"));
    }
    if (!hud_ || hud_->cue != next.cue)
        cue_->setText(cue);
    if (!hud_ || hud_->running != next.running) {
        toggle_->setText(running_ ? "Pause" : "Resume");
        styleGameButton(*toggle_, skin, 11 * scale_, running_ ? GameGlyph::Pause : GameGlyph::Play);
    }
    toggle_->setEnabled(next.playing);
    hud_ = next;
}

void DoomDock::doLayout(Renderer &renderer) {
    const float s = scale_;
    const float viewportHeight = std::max(0.f, height() - shelf * s);
    const float viewportWidth = std::min(width(), 5 * viewportHeight);
    const float pad = 6 * s, buttonHeight = 24 * s;
    background_->setSize(width(), height());
    background_->setFill(rgbHex(0x140b12));
    paint_->setPosition((width() - viewportWidth) / 2, 0);
    paint_->setSize(viewportWidth, viewportHeight);
    field_->setPosition(paint_->x(), 0);
    field_->setSize(viewportWidth, viewportHeight);
    float right = width() - pad;
    for (const auto &[button, extent] :
         std::array{std::pair{close_, 46.f}, std::pair{replay_, 49.f}, std::pair{toggle_, 58.f}}) {
        const float w = extent * s;
        right -= w;
        button->setFontSize(11 * s);
        button->setPadding(0, 5 * s);
        button->setControlHeight(buttonHeight);
        button->arrange(renderer, {right, viewportHeight + 4 * s, w, buttonHeight});
        right -= 4 * s;
    }
    gameLabel(*stats_, skin, 11 * s);
    gameLabel(*cue_, skin, 11 * s, GameInk::Accent);
    const float statsWidth = std::min(260 * s, std::max(0.f, right - pad));
    const float statInset = 19 * s, statsText = std::max(0.f, statsWidth - statInset);
    const float cueWidth = width() - 2 * pad;
    shelf_->arrange(renderer, {0, viewportHeight, width(), shelf * s});
    vitals_->arrange(renderer, {pad * .5f, viewportHeight + 3 * s, statsWidth + pad * .5f, 25 * s});
    stats_->setMaxWidth(statsText);
    stats_->arrange(renderer, {pad + statInset, viewportHeight + 4 * s, statsText, buttonHeight});
    cue_->setMaxWidth(cueWidth);
    cue_->arrange(renderer, {pad, viewportHeight + 28 * s, cueWidth, 20 * s});
    for (auto *tag : tags_) {
        gameLabel(*tag, skin, 12 * s);
        tag->setShadow(rgba(.02f, .01f, .025f, 1.f), 0, s);
        tag->setMaxWidth(106 * s);
        const auto box = tag->Node::measure(renderer, LayoutConstraints::available(106 * s, 17 * s));
        tag->arrange(renderer, {tag->x(), tag->y(), box.width, 17 * s});
    }
    updateTags();
    Node::doLayout(renderer);
}
} // namespace blast
