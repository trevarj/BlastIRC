#include "chat_games.hpp"
#include "../games/aquarium.hpp"
#include "../games/breakout.hpp"
#include "../model.hpp"
#include "../render/aquarium.hpp"
#include "../render/breakout.hpp"
#include "../render/graphics.hpp"
#include "../theme/theme.hpp"
#include "foundry_avatar.hpp"
#include "furnace_hud.hpp"
#include "fuse_jump.hpp"
#include "media_preview.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/files/resource_paths.h>
#include <core/input/key_modifiers.h>
#include <deque>
#include <limits>
#include <linux/input-event-codes.h>
#include <optional>
#include <ranges>
#include <render/core/image_decoder.h>
#include <render/core/texture_manager.h>
#include <render/scene/rect_node.h>
#include <render/scene/text_node.h>
#include <ui/controls/box.h>
#include <ui/controls/button.h>
#include <ui/controls/glyph.h>
#include <ui/controls/image.h>
#include <ui/controls/label.h>
#include <unordered_map>
#include <utility>
#include <variant>
#include <xkbcommon/xkbcommon.h>

namespace blast {
namespace {
constexpr double arrivalHold = 1.6;
constexpr double reclaimHold = 1.2;
std::string climbTime(double seconds, bool precise) {
    const auto ticks =
        static_cast<std::uint64_t>(precise ? std::round(seconds * 100) : std::floor(seconds) * 100);
    const auto two = [](std::uint64_t value) {
        return (value < 10 ? "0" : "") + std::to_string(value);
    };
    auto text = std::to_string(ticks / 6000) + ':' + two(ticks / 100 % 60);
    if (precise)
        text += '.' + two(ticks % 100);
    return text;
}
using Simulation = std::variant<games::Aquarium, games::FuseClimb, games::Breakout, JumpCourse>;
constexpr std::array breakoutNames{"Spark", "Core", "Ember"};
constexpr std::array breakoutGlyphs{GameGlyph::Spark, GameGlyph::Core, GameGlyph::Flame};
GameSkin furnaceSkin(FurnaceGame game) {
    switch (game) {
    case FurnaceGame::Aquarium: return GameSkin::Aquarium;
    case FurnaceGame::FuseClimb: return GameSkin::FuseClimb;
    case FurnaceGame::Breakout: return GameSkin::Breakout;
    case FurnaceGame::FuseJump: return GameSkin::FuseJump;
    }
    std::unreachable();
}
constexpr std::array breakoutHints{"Spark · fast and light (1)", "Core · heavy impact (2)",
                                   "Ember · ignites on contact (3)"};
void furnaceButton(Button &button, GameSkin skin, float font, float ui, GameGlyph glyph,
                   float v, float h) {
    styleGameButton(button, skin, font * ui, glyph);
    const bool withLabel = button.label() && button.label()->visible();
    const bool withIcon = withLabel && glyph != GameGlyph::None;
    button.setContentAlign(withIcon ? ButtonContentAlign::Start : ButtonContentAlign::Center);
    button.setPadding(v * ui, h * ui, v * ui, (h + (withIcon ? 17 : 0)) * ui);
}
enum class TankTool {
    Pour,
    Drain,
    Erase,
    Sand,
    Water,
    Fire,
    Wood,
    Stone,
    Oil,
    Ice,
    Steam,
    Lava,
    TNT,
    Rock,
    Plant,
    Coral,
    Driftwood,
    Fish,
    Predator,
    Crab,
    Hermit,
    Turtle,
    Feed,
    Pump,
    Probe,
    Aerator,
    Dye,
    Move
};
enum class TankGroup : std::size_t { Materials, Decor, Animals, Flow };
enum class PumpAction { Power, Reverse, Rate, Remove, Filter };
enum class TankAction { Freeze, Step };
constexpr std::size_t toolIndex(TankTool tool) { return std::size_t(tool); }
struct TankCategory {
    const char *name;
    TankTool first, end;
};
constexpr std::array tankCategories{
    TankCategory{"Materials", TankTool::Pour, TankTool::Rock},
    TankCategory{"Decor", TankTool::Rock, TankTool::Fish},
    TankCategory{"Animals", TankTool::Fish, TankTool::Pump},
    TankCategory{"Flow", TankTool::Pump, TankTool::Move},
};
struct TankPaletteItem {
    const char *name;
    const char *art;
    const char *hint;
};
constexpr std::array tankPalette{
    TankPaletteItem{"Pour water", "aquarium/tool-pour", "Pour a wide stream of water"},
    TankPaletteItem{"Drain water", "aquarium/tool-drain", "Drain water under the brush"},
    TankPaletteItem{"Erase", "aquarium/tool-erase",
                    "Erase loose materials · right drag also erases"},
    TankPaletteItem{"Sand", "material-sand", "Paint sand"},
    TankPaletteItem{"Water", "material-water", "Paint water with a small brush"},
    TankPaletteItem{"Fire", "material-fire", "Burn scenery or light TNT"},
    TankPaletteItem{"Wood", "material-wood", "Paint combustible wood"},
    TankPaletteItem{"Stone", "material-stone", "Paint solid stone"},
    TankPaletteItem{"Oil", "material-oil", "Paint oil · floats and burns"},
    TankPaletteItem{"Ice", "material-ice", "Paint ice · melts near heat"},
    TankPaletteItem{"Steam", "material-steam", "Paint steam · rises and condenses"},
    TankPaletteItem{"Lava", "material-lava", "Paint lava · cools on contact with water"},
    TankPaletteItem{"TNT", "material-tnt", "Place TNT · light with fire or lava"},
    TankPaletteItem{"Rock", "aquarium/rock", "Drop a river rock · it sinks"},
    TankPaletteItem{"Plant", "aquarium/plant", "Place an anchored plant"},
    TankPaletteItem{"Coral", "aquarium/coral", "Place anchored coral"},
    TankPaletteItem{"Driftwood", "aquarium/wood", "Drop driftwood · sinks slowly in water"},
    TankPaletteItem{"Fish", "aquarium/fish", "Place a schooling fish in the water"},
    TankPaletteItem{"Predator", "aquarium/predator",
                    "Place a predator · eats smaller fish and grows"},
    TankPaletteItem{"Crab", "aquarium/crab", "Place a crab near the bottom"},
    TankPaletteItem{"Hermit crab", "aquarium/hermit", "Place a hermit crab near the bottom"},
    TankPaletteItem{"Turtle", "aquarium/turtle", "Place a turtle"},
    TankPaletteItem{"Feed", "aquarium/food", "Drop food for animals"},
    TankPaletteItem{"Pump", "aquarium/tool-pump",
                    "Place intake, then outlet · P start/pause · V reverse · Delete unlink"},
    TankPaletteItem{"Probe", "aquarium/tool-probe",
                    "Hold click, Space, or A in water to inspect depth and current"},
    TankPaletteItem{"Air stone", "aquarium/tool-air",
                    "Click to place or toggle · right click or Delete to remove"},
    TankPaletteItem{"Dye", "aquarium/tool-dye", "Brush dye into water to trace the current"},
    TankPaletteItem{"Move", "aquarium/tool-move", "Move animals, decor, food, or loose material"},
};
static_assert(tankPalette.size() == toolIndex(TankTool::Move) + 1);
std::string_view pumpCaption(const games::AquariumPump &pump, bool compact) {
    switch (pump.status) {
    case games::PumpStatus::Incomplete:
        return pump.inlet ? (compact ? "Set outlet" : "Place outlet")
                          : (compact ? "Set intake" : "Place intake");
    case games::PumpStatus::Off:
        return compact ? "Paused" : "Pump paused";
    case games::PumpStatus::Running:
        return compact ? "Running" : "Pump running";
    case games::PumpStatus::IntakeDry:
        return "Intake dry";
    case games::PumpStatus::IntakeBlocked:
        return compact ? "Inlet solid" : "Intake blocked";
    case games::PumpStatus::OutletBlocked:
        return compact ? "Exit blocked" : "Outlet blocked";
    case games::PumpStatus::SameCell:
        return compact ? "Move outlet" : "Separate ends";
    }
    return {};
}
struct LiveRow {
    FurnaceSnapshot scenery;
    LayoutRect seat;
    std::size_t firstCell;
    float anchorY;
};

template <class Rect> Rect scaleBounds(Rect bounds, float scale) {
    return {bounds.x * scale, bounds.y * scale, bounds.width * scale, bounds.height * scale};
}
void placeWords(FurnaceSnapshot &snapshot) {
    const auto toWorld = 1 / snapshot.scale.chat;
    for (auto &word : snapshot.words)
        for (auto &glyph : word.graphemes)
            glyph.bounds = scaleBounds(glyph.bounds, toWorld);
}
std::vector<games::AvatarTarget> avatarTargets(const FurnaceSnapshot &snapshot, float dy = 0) {
    std::vector<games::AvatarTarget> avatars;
    avatars.reserve(snapshot.avatars.size());
    for (const auto &avatar : snapshot.avatars) {
        const auto b = scaleBounds(avatar.bounds, 1 / snapshot.scale.chat);
        if (b.x >= 0 && b.y + dy >= 0 && b.width >= 6 && b.height >= 6 &&
            b.x + b.width <= snapshot.worldWidth() &&
            b.y + b.height + dy <= snapshot.worldHeight() - 8)
            avatars.push_back({{b.x, b.y + dy, b.width, b.height}, avatar.id});
    }
    return avatars;
}
std::vector<games::SceneSupport> sceneSupports(const FurnaceSnapshot &snapshot, float dy = 0) {
    std::vector<games::SceneSupport> supports;
    supports.reserve(snapshot.supports.size());
    const auto add = [&](games::Rect b, std::uint64_t id, games::SupportKind kind) {
        b = scaleBounds(b, 1 / snapshot.scale.chat);
        b.y += dy;
        if (b.y >= 0 && b.y < snapshot.worldHeight() - 8 && b.x + b.width > 0 &&
            b.x < snapshot.worldWidth())
            supports.push_back({b, id, kind});
    };
    for (const auto &support : snapshot.supports)
        add(support.bounds, support.id, support.kind);
    for (const auto &plate : snapshot.plates)
        if (plate.preview) {
            const auto &b = plate.bounds;
            add({b.x, b.y, b.width, b.height}, plate.preview->id, games::SupportKind::Preview);
        }
    return supports;
}
} // namespace

std::vector<games::GlassfallFixture> glassfallFixtures(const FurnaceSnapshot &scene) {
    using Substrate = games::GlassfallSubstrate;
    std::vector<games::GlassfallFixture> fixtures;
    fixtures.reserve(scene.plates.size() + scene.avatars.size() + scene.runs.size());
    std::uint64_t id = 0;
    const auto add = [&](LayoutRect box, Substrate substrate) {
        ++id;
        const float left = std::max(0.f, box.x), top = std::max(0.f, box.y);
        const float right = std::min(scene.width, box.x + box.width);
        const float bottom = std::min(scene.height, box.y + box.height);
        if (left < right && top < bottom)
            fixtures.push_back({scaleBounds(games::Rect{left, top, right - left, bottom - top},
                                            1 / scene.scale.chat),
                                id, substrate});
    };
    for (const auto &plate : scene.plates) {
        auto box = plate.bounds;
        if (plate.collision) {
            const auto &ink = *plate.collision;
            const float x = std::max(box.x, ink.x), y = std::max(box.y, ink.y);
            box = {x, y, std::min(box.x + box.width, ink.x + ink.width) - x,
                   std::min(box.y + box.height, ink.y + ink.height) - y};
        }
        add(box, Substrate::Card);
    }
    for (const auto &avatar : scene.avatars)
        add(avatar.bounds, Substrate::Photo);
    for (const auto &run : scene.runs) {
        auto box = run.extent;
        if (run.clip) {
            const auto &clip = *run.clip;
            const float left = std::max(box.x, clip.x), top = std::max(box.y, clip.y);
            box = {left, top, std::min(box.x + box.width, clip.x + clip.width) - left,
                   std::min(box.y + box.height, clip.y + clip.height) - top};
        }
        add(box, Substrate::Paper);
    }
    return fixtures;
}
namespace {
struct BreakoutPiece {
    enum class Part { Word, Run, Plate, Avatar };
    Part part;
    std::size_t index, word = 0;
    bool operator==(const BreakoutPiece &) const = default;
};
struct BreakoutLayout {
    std::vector<games::BreakoutElement> elements;
    std::vector<BreakoutPiece> pieces;
};

BreakoutLayout makeBreakoutLayout(const FurnaceSnapshot &stage) {
    using Kind = games::BreakoutKind;
    using Role = games::SupportKind;
    using Part = BreakoutPiece::Part;
    const auto kind = [](Role role) {
        switch (role) {
        case Role::Author:
            return Kind::Author;
        case Role::Clock:
            return Kind::Timestamp;
        case Role::Reaction:
            return Kind::Reaction;
        case Role::Avatar:
            return Kind::Avatar;
        case Role::Preview:
            return Kind::Preview;
        default:
            return Kind::Other;
        }
    };
    const auto overlap = [](LayoutRect a, LayoutRect b) -> LayoutRect {
        const float x = std::max(a.x, b.x), y = std::max(a.y, b.y);
        return {x, y, std::min(a.x + a.width, b.x + b.width) - x,
                std::min(a.y + a.height, b.y + b.height) - y};
    };
    const LayoutRect field{0, 0, stage.width, stage.height};
    BreakoutLayout layout;
    const auto add = [&](BreakoutPiece piece, LayoutRect rect, Kind type) {
        rect = scaleBounds(overlap(field, rect), 1 / stage.scale.chat);
        if (rect.width <= .5f || rect.height <= .5f ||
            layout.elements.size() == games::Breakout::elementCapacity)
            return;
        if (layout.pieces.empty() || layout.pieces.back() != piece)
            layout.pieces.push_back(piece);
        layout.elements.push_back(
            {layout.pieces.size(), {rect.x, rect.y, rect.width, rect.height}, type});
    };
    for (std::size_t i = 0; i < stage.avatars.size(); ++i)
        add({Part::Avatar, i}, stage.avatars[i].bounds, Kind::Avatar);
    for (std::size_t i = 0; i < stage.plates.size(); ++i) {
        const auto &plate = stage.plates[i];
        if (plate.preview) {
            add({Part::Plate, i}, plate.collision.value_or(plate.preview->bounds), Kind::Preview);
        } else if (plate.role != Role::None && plate.role != Role::Bubble) {
            add({Part::Plate, i}, plate.bounds, kind(plate.role));
        }
    }
    for (std::size_t i = 0; i < stage.runs.size(); ++i) {
        const auto &run = stage.runs[i];
        if (!run.plate && run.role != Role::None && run.ink.a > 0) {
            const auto bounds = run.clip ? overlap(run.extent, *run.clip) : run.extent;
            add({Part::Run, i}, bounds, kind(run.role));
        }
    }
    for (std::size_t i = 0; i < stage.words.size(); ++i) {
        const auto index = stage.wordRuns[i];
        const auto &run = stage.runs[index];
        const auto clip = run.clip.value_or(field);
        if (run.ink.a > 0)
            for (const auto &cell : stage.words[i].graphemes) {
                const auto &r = cell.bounds;
                add({Part::Word, index, i}, overlap({r.x, r.y, r.width, r.height}, clip),
                    Kind::Glyph);
            }
    }
    return layout;
}

Simulation gameSimulation(FurnaceGame mode, FurnaceSnapshot &scene,
                          std::span<const games::GlassfallFixture> fixtures,
                          std::span<const games::BreakoutElement> breakout) {
    const float width = scene.worldWidth(), height = scene.worldHeight();
    if (mode == FurnaceGame::Breakout)
        return Simulation(std::in_place_type<games::Breakout>, width, height, breakout);
    if (mode == FurnaceGame::Aquarium)
        return Simulation(std::in_place_type<games::Aquarium>, width, height, 1, 4, fixtures);
    if (mode == FurnaceGame::FuseJump)
        return Simulation(std::in_place_type<JumpCourse>, scene);
    placeWords(scene);
    return Simulation(std::in_place_type<games::FuseClimb>, width, height, scene.words, 1,
                      avatarTargets(scene), sceneSupports(scene));
}

struct Session {
    std::string buffer, server, target;
    FurnaceGame game;
    FurnaceSnapshot scenery;
    std::vector<games::GlassfallFixture> fixtureLayout;
    BreakoutLayout breakoutLayout;
    Simulation sim;
    games::BallKind ball = games::BallKind::Spark;
    std::deque<LiveRow> live;
    std::size_t runCount = 0;
    std::uint64_t used = 0, messages = 0, content = 0;
    std::string mapping;
    bool valid = true, armed = false;
    bool proxied = false;
    float tankTime = 0, breakoutTime = 0;
    float checkedDensity = 0;

    bool fits(std::string_view presentation, FurnaceScale scale, float width, float height) const {
        return scenery.presentation == presentation && scenery.scale == scale &&
               scenery.width == width &&
               scenery.height == height - FurnaceSurface::barHeight(width, game, scale.ui);
    }

    bool inkFits(Renderer &renderer) {
        const auto density = renderer.renderScale();
        const auto matches = [&](const FurnaceSnapshot &board) {
            if (board.rasterDensity == density || board.rasterDensity == 0)
                return true;
            const auto stable = [&](const FurnaceRun &run) {
                if (!run.capturedMetrics)
                    return true;
                const auto &old = *run.capturedMetrics;
                const auto now =
                    renderer.measureText(run.markup, run.size, run.font, run.maxWidth, run.maxLines,
                                         run.align, run.ellipsize, run.useMarkup);
                return old.width == now.width && old.lineCount == now.lineCount &&
                       old.alignOffsetX == now.alignOffsetX && old.inkLeft == now.inkLeft &&
                       old.inkRight == now.inkRight && old.layoutBaseline == now.layoutBaseline &&
                       old.layoutHeight == now.layoutHeight;
            };
            return std::ranges::all_of(board.runs, stable) &&
                   std::ranges::all_of(board.avatars, [&](const FurnaceAvatar &avatar) {
                       return !avatar.initials || stable(*avatar.initials);
                   });
        };
        if (checkedDensity == density)
            return true;
        if (const auto *jump = std::get_if<JumpCourse>(&sim);
            jump && scenery.rasterDensity != density && !jump->matches(renderer))
            return false;
        if (!matches(scenery) ||
            !std::ranges::all_of(live, [&](const LiveRow &row) { return matches(row.scenery); }))
            return false;
        checkedDensity = density;
        return true;
    }

    Session(const Buffer &b, FurnaceGame mode, FurnaceSnapshot scene)
        : buffer(b.id), server(b.server), target(b.target), game(mode), scenery(std::move(scene)),
          fixtureLayout(mode == FurnaceGame::Aquarium ? glassfallFixtures(scenery)
                                                      : std::vector<games::GlassfallFixture>{}),
          breakoutLayout(mode == FurnaceGame::Breakout ? makeBreakoutLayout(scenery)
                                                       : BreakoutLayout{}),
          sim(gameSimulation(mode, scenery, fixtureLayout, breakoutLayout.elements)),
          runCount(scenery.runs.size()), messages(b.messagesRevision),
          content(b.messagesContentRevision) {
        std::vector<games::Word>().swap(scenery.words);
        std::vector<games::BreakoutElement>().swap(breakoutLayout.elements);
    }
};
std::size_t sourceRevision(const Message &m) { return std::hash<std::string>{}(m.text); }
LayoutRect gameRect(games::Rect r) { return {r.x, r.y, r.width, r.height}; }
bool intersects(LayoutRect a, LayoutRect b) {
    return a.x < b.x + b.width && a.x + a.width > b.x && a.y < b.y + b.height &&
           a.y + a.height > b.y;
}

struct Pad {
    SDL_Gamepad *handle = nullptr;
    bool enabled = false;
    double nextScan = 0;
    static constexpr std::array edgeButtons{
        SDL_GAMEPAD_BUTTON_SOUTH,         SDL_GAMEPAD_BUTTON_WEST,
        SDL_GAMEPAD_BUTTON_EAST,          SDL_GAMEPAD_BUTTON_NORTH,
        SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
        SDL_GAMEPAD_BUTTON_DPAD_UP,       SDL_GAMEPAD_BUTTON_DPAD_DOWN,
        SDL_GAMEPAD_BUTTON_START,         SDL_GAMEPAD_BUTTON_BACK,
        SDL_GAMEPAD_BUTTON_RIGHT_STICK};
    std::array<bool, edgeButtons.size()> previous{};
    ~Pad() { close(); }
    void open() {
        enabled = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        if (enabled)
            SDL_SetGamepadEventsEnabled(false);
    }
    void close() {
        if (handle)
            SDL_CloseGamepad(std::exchange(handle, nullptr));
        if (std::exchange(enabled, false))
            SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        nextScan = 0;
        previous.fill(false);
    }
    bool update(double now) {
        if (!enabled)
            return false;
        SDL_UpdateGamepads();
        if (handle && !SDL_GamepadConnected(handle)) {
            SDL_CloseGamepad(std::exchange(handle, nullptr));
            previous.fill(false);
            nextScan = now;
        }
        if (!handle && now >= nextScan) {
            nextScan = now + 1;
            int count = 0;
            auto *ids = SDL_GetGamepads(&count);
            for (int i = 0; i < count && !handle; ++i)
                handle = SDL_OpenGamepad(ids[i]);
            SDL_free(ids);
            if (handle)
                std::ranges::transform(edgeButtons, previous.begin(),
                                       [this](auto button) { return held(button); });
        }
        return handle;
    }
    float axis(SDL_GamepadAxis which) const {
        const float raw = float(SDL_GetGamepadAxis(handle, which)) / 32768.f;
        const float magnitude = std::abs(raw);
        return magnitude < .22f ? 0.f : std::copysign((magnitude - .22f) / .78f, raw);
    }
    bool held(SDL_GamepadButton which) const { return SDL_GetGamepadButton(handle, which); }
    bool button(SDL_GamepadButton which) {
        const auto slot = std::ranges::find(edgeButtons, which) - edgeButtons.begin();
        const bool value = held(which);
        const bool wasHeld = std::exchange(previous[slot], value);
        return value && !wasHeld;
    }
};

std::unique_ptr<TextNode> gameInk(const FurnaceRun &run) {
    auto text = std::make_unique<TextNode>();
    text->setHitTestVisible(false);
    text->setUseMarkup(run.useMarkup);
    text->setMaxWidth(run.maxWidth);
    text->setMaxLines(run.maxLines);
    text->setTextAlign(run.align);
    text->setEllipsize(run.ellipsize);
    text->setInkCenterY(run.inkCenterY);
    text->setText(run.markup);
    text->setFontFamily(run.font.family);
    text->setFontFeatures(run.font.features);
    text->setFontWeight(run.font.weight);
    text->setFontSize(run.size);
    text->setColor(run.ink);
    return text;
}
} // namespace

bool furnaceMessageEligible(const Model &model, const Buffer &buffer, const Message &message) {
    return buffer.kind == "channel" && !buffer.archived && !message.id.empty() &&
           !message.nick.empty() && !message.deleted && !message.pending &&
           isHistoryWindowMessage(message) && !isFool(model, buffer.server, message.nick);
}
FurnaceSource furnaceSource(const Message &message, std::size_t hint) {
    return {message.id, hint, sourceRevision(message)};
}

struct FurnaceSessions::Impl {
    std::vector<std::shared_ptr<Session>> entries;
    std::uint64_t clock = 0;
    decltype(Settings::foolRules) rules;
    decltype(Settings::bufferFools) overrides;
    FoolDisplay display = FoolDisplay::Shown;
    MediaPreviewPolicy mediaPolicy{};
    std::uint64_t cacheReset = 0;

    std::shared_ptr<Session> acquire(const Buffer &buffer, FurnaceGame game, FurnaceSnapshot scene,
                                     Renderer *renderer) {
        const auto found = std::ranges::find_if(
            entries, [&](const auto &s) { return s->buffer == buffer.id && s->game == game; });
        if (found != entries.end()) {
            const auto &old = (*found)->scenery;
            const bool mediaChanged = std::ranges::any_of(scene.sources, [&](const auto &shown) {
                if (!shown.previewRevision && !old.previewBytes)
                    return false;
                const auto before = std::ranges::find(old.sources, shown.id, &FurnaceSource::id);
                return before == old.sources.end()
                           ? shown.previewRevision != 0
                           : before->previewRevision != shown.previewRevision;
            });
            if ((*found)->valid && !mediaChanged && old.presentation == scene.presentation &&
                old.scale == scene.scale && old.width == scene.width &&
                old.height == scene.height && (!renderer || (*found)->inkFits(*renderer))) {
                (*found)->used = ++clock;
                return *found;
            }
            (*found)->valid = false;
            entries.erase(found);
        }
        if (entries.size() == 4) {
            auto entry =
                std::ranges::min_element(entries, {}, [](const auto &s) { return s->used; });
            (*entry)->valid = false;
            entries.erase(entry);
        }
        auto entry = std::make_shared<Session>(buffer, game, std::move(scene));
        entry->used = ++clock;
        entries.push_back(entry);
        return entry;
    }
};
FurnaceSessions::FurnaceSessions() : impl_(std::make_unique<Impl>()) {}
FurnaceSessions::~FurnaceSessions() = default;
bool FurnaceSessions::retains(std::string_view buffer) const {
    return std::ranges::any_of(impl_->entries, [&](const auto &entry) {
        return entry->armed && entry->valid && entry->buffer == buffer;
    });
}
void FurnaceSessions::clear() {
    for (const auto &entry : impl_->entries)
        entry->valid = false;
    impl_->entries.clear();
}
void FurnaceSessions::validate(const Model &model) {
    const auto media = mediaPreviewPolicy(model);
    const bool policy = impl_->rules != model.settings.foolRules ||
                        impl_->overrides != model.settings.bufferFools ||
                        impl_->display != model.settings.foolDisplay ||
                        impl_->mediaPolicy != media ||
                        impl_->cacheReset != model.cacheResetRevision;
    if (policy) {
        impl_->rules = model.settings.foolRules;
        impl_->overrides = model.settings.bufferFools;
        impl_->display = model.settings.foolDisplay;
        impl_->mediaPolicy = media;
        impl_->cacheReset = model.cacheResetRevision;
        std::erase_if(impl_->entries, [](const auto &entry) {
            if (entry->game == FurnaceGame::FuseJump)
                return false;
            entry->valid = false;
            return true;
        });
    }
    std::erase_if(impl_->entries, [&](const auto &entry) {
        const auto found = model.buffers.find(entry->buffer);
        if (found == model.buffers.end() || found->second.archived ||
            found->second.kind != "channel" || found->second.server != entry->server ||
            found->second.target != entry->target ||
            entry->proxied != usesNetworkProxy(model, entry->server)) {
            entry->valid = false;
            return true;
        }
        const auto &buffer = found->second;
        const auto network = model.networks.find(buffer.server);
        const auto mapping = network == model.networks.end()
                                 ? std::string_view("rfc1459")
                                 : std::string_view(network->second.caseMapping);
        if (!policy && entry->mapping == mapping && entry->messages == buffer.messagesRevision &&
            entry->content == buffer.messagesContentRevision)
            return false;
        entry->mapping = mapping;
        entry->messages = buffer.messagesRevision;
        entry->content = buffer.messagesContentRevision;
        const auto retained = [&](auto &source) {
            if (source.hint >= buffer.messages.size() ||
                buffer.messages[source.hint].id != source.id) {
                const auto pos = std::ranges::find(buffer.messages, source.id, &Message::id);
                if (pos == buffer.messages.end())
                    return false;
                source.hint = std::distance(buffer.messages.begin(), pos);
            }
            const auto &message = buffer.messages[source.hint];
            return furnaceMessageEligible(model, buffer, message) &&
                   source.revision == sourceRevision(message);
        };
        if (auto *jump = std::get_if<JumpCourse>(&entry->sim)) {
            std::erase_if(entry->scenery.sources, [&](auto &source) {
                if (retained(source))
                    return false;
                jump->forget(jumpMessageId(source.id));
                return true;
            });
            return false;
        }
        entry->valid = std::ranges::all_of(entry->scenery.sources, retained);
        return !entry->valid;
    });
}

struct FurnaceSurface::Impl {
    FurnaceSurface &node;
    std::function<void(bool)> leave;
    Box *cursor = nullptr;
    FurnaceHudBack *headerBack = nullptr, *footerBack = nullptr, *statusBack = nullptr;
    FurnaceTip *tooltip = nullptr;
    GameChrome *clockBack = nullptr, *receiptBack = nullptr, *resultBack = nullptr;
    Label *title = nullptr, *toolName = nullptr, *status = nullptr, *receipt = nullptr;
    Label *clock = nullptr, *clearTime = nullptr, *bestTime = nullptr, *medals = nullptr;
    InputArea *resultArea = nullptr;
    GameChrome *medalMark = nullptr;
    Label *medalCount = nullptr;
    struct Recap {
        std::string time, best, earned;
        unsigned count = 0;
    } recap;
    int clockSecond = -1;
    struct Meter {
        InputArea *area = nullptr;
        GameChrome *back = nullptr;
        FurnaceArtNode *art = nullptr;
        int value = -1;
    };
    std::array<Meter, 3> meters;
    bool compactMeters = false;
    InputArea *receiptArea = nullptr;
    FurnaceArtNode *receiptArt = nullptr;
    InputArea *field = nullptr;
    Node *sceneryPlates = nullptr, *scenery = nullptr, *hud = nullptr;
    AquariumNode *tankPaint = nullptr;
    BreakoutNode *breakoutPaint = nullptr;
    FuseJumpView *jumpView = nullptr;
    FurnaceArtNode *art = nullptr;
    std::array<Button *, breakoutNames.size()> ballButtons{};
    Button *asteroidButton = nullptr;
    Label *breakoutHud = nullptr;
    struct BreakoutHud {
        enum class Cue {
            Ready,
            Aiming,
            Running,
            Full,
            Cleared,
            Lost,
            Damage,
            Ignite,
            Split,
            Grow,
            Added,
            NoRoom,
            RockCap,
            HotRock,
            Burst
        };
        Cue cue = Cue::Ready;
        std::size_t balls = 0, left = 0, rocks = 0;
        bool pad = false;
        bool operator==(const BreakoutHud &) const = default;
    };
    std::optional<BreakoutHud> breakoutStatus;
    std::optional<BreakoutHud::Cue> asteroidNotice;
    double asteroidNoticeUntil = 0;
    bool mouseServe = false, serveKey = false, resetKey = false, asteroidKey = false,
         shortBreakoutHud = false;
    float serveAngle = 0;
    Button *back = nullptr, *clear = nullptr, *restart = nullptr;
    Button *previousTools = nullptr, *nextTools = nullptr;
    Button *flowPage = nullptr, *freezeTank = nullptr, *stepTank = nullptr;
    std::array<Button *, 5> pumpButtons{};
    std::optional<bool> frozenHud;
    std::array<bool, 2> tankKeysHeld{};
    FurnaceHudBack *probeCard = nullptr;
    Label *probeDepth = nullptr, *probeCurrent = nullptr, *probeAnimal = nullptr,
          *probeAnimalStats = nullptr;
    struct ProbeReading {
        games::WaterState state;
        int depth, speed, direction;
        std::optional<games::Species> species;
        int hunger = 0, growth = 0;
        bool operator==(const ProbeReading &) const = default;
    };
    std::optional<ProbeReading> reading;
    struct PumpControls {
        games::PumpStatus status;
        unsigned rate;
        bool intake, outlet, enabled, filterDye;
        bool operator==(const PumpControls &) const = default;
    };
    std::optional<PumpControls> pumpHud;
    std::array<bool, 5> pumpKeysHeld{};
    std::array<Button *, tankCategories.size()> categoryTabs{};
    std::array<Button *, tankPalette.size()> tankTools{};
    std::array<Image *, tankPalette.size()> tankIcons{};
    TankTool tankTool = TankTool::Pour;
    TankGroup tankGroup = TankGroup::Materials;
    std::array<TankTool, tankCategories.size()> lastTools{TankTool::Pour, TankTool::Rock,
                                                          TankTool::Fish, TankTool::Pump};
    std::size_t pageStart = 0, pageCapacity = tankPalette.size();
    enum class TankInput { None, Pointer, PointerErase, Keyboard, Pad };
    TankInput tankInput = TankInput::None;
    enum class CursorOwner { Pointer, Keyboard, Pad };
    CursorOwner cursorOwner = CursorOwner::Pointer;
    bool tankBrush = false, tankGrab = false, keyboardUse = false, showPumpControls = false;
    std::string_view tankHint;
    struct Ink {
        Node *holder = nullptr;
        TextNode *whole = nullptr;
        const FurnaceRun *spec = nullptr;
        std::vector<Node *> slices;
        std::vector<std::pair<float, float>> holes;
    };
    std::vector<Ink> ink;
    std::vector<Node *> liveGroups;
    std::unordered_map<std::uint64_t, Node *> avatarNodes;
    std::vector<std::array<Node *, 2>> fixtureNodes;
    std::vector<unsigned> fixturePaint;
    std::vector<std::array<Node *, 2>> breakoutPlates;
    std::vector<Node *> breakoutAvatars;
    std::vector<bool> breakoutDamage;
    struct AvatarUpload {
        Image *image;
        const FurnaceAvatar *spec;
    };
    std::vector<AvatarUpload> pendingAvatars;
    std::vector<std::pair<Image *, const FurnacePreview *>> pendingPreviews;
    std::vector<Image *> pendingActionMarks;
    std::shared_ptr<Session> session;
    Pad pad;
    games::Point aim{}, pointer{}, keyboardPoint{}, padPoint{};
    enum class Builder { None, Keyboard, Pad };
    Builder builder = Builder::None, reclaimer = Builder::None;
    bool aimBuild = false, buildKey = false, reclaimKey = false;
    std::optional<games::Point> mouseAim, padAim;
    RectNode *reclaimOutline = nullptr;
    enum class ReclaimCue { None, Aiming, Ready, Occupied, Missing, Recovered };
    ReclaimCue reclaimCue = ReclaimCue::None, hudReclaimCue = ReclaimCue::None;
    double reclaimUntil = -1;
    bool facingLeft = false;
    bool left = false, right = false, jumpKey = false, fireKey = false, wasGrounded = false;
    bool mouseThrust = false, keyThrust = false, padThrust = false, padReady = false;
    bool suspended = false, quietMotion = false;
    bool showPadHints = false;
    std::optional<games::RunState> hudState;
    bool hudArmorDry = false;
    unsigned arrivalCount = 0, hudArrivals = 0;
    double arrivalUntil = 0;
    struct ArrivalFlight {
        std::size_t seat;
        double started;
        std::optional<double> docked{};
    };
    std::optional<ArrivalFlight> arrivalFlight;
    games::SupportKind hudReward = games::SupportKind::None;
    double opened = 0, last = 0, pourAt = 0, landed = -1, dead = -1;
    float padMove = 0;
    std::size_t damage = 0;

    explicit Impl(FurnaceSurface &owner, std::function<void(bool)> backToChat)
        : node(owner), leave(std::move(backToChat)) {
        const auto add = []<class T>(Node &host) {
            return static_cast<T *>(host.addChild(std::make_unique<T>()));
        };
        field = add.operator()<InputArea>(node);
        field->setClipChildren(true);
        field->setFocusable(true);
        field->setRetainsFocusOnPointerRelease(true);
        field->setTabStop(true);
        field->setTabFocusKey("blast-furnace:field");
        field->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
        field->setCursorShape(8);
        field->setOnPress([this](const auto &event) {
            if (!session || suspended)
                return;
            const games::Point next{event.localX, event.localY};
            if (tank()) {
                aim = next;
                if (event.pressed)
                    tankCursor(CursorOwner::Pointer, next);
                aquariumButton(event.button == BTN_RIGHT ? TankInput::PointerErase
                                                         : TankInput::Pointer,
                               next, event.pressed);
            } else if (breakout()) {
                if (event.button != BTN_LEFT)
                    return;
                if (event.pressed) {
                    moveBreakoutPaddle(next.x);
                    mouseServe = true;
                    setBreakoutAim(next);
                } else if (std::exchange(mouseServe, false)) {
                    setBreakoutAim(next);
                    serveBreakout();
                }
            } else if (auto *course = jump()) {
                if (event.pressed) {
                    if (event.button == BTN_RIGHT)
                        course->game.boost();
                    else
                        course->game.fire();
                    jumpView->sync(quietMotion, showPadHints);
                }
            } else {
                mouseAim = next;
                if (event.button == BTN_RIGHT) {
                    mouseThrust = event.pressed;
                    thrust();
                } else if (event.pressed && event.button == BTN_LEFT)
                    fire(next);
            }
        });
        field->setOnMotion([this](const auto &event) {
            aim = {event.localX, event.localY};
            if (tank() && tankInput != TankInput::Keyboard && tankInput != TankInput::Pad) {
                tankCursor(CursorOwner::Pointer, aim);
                if (probing())
                    sampleProbe(aim);
            }
            if (breakout() && !suspended) {
                if (!mouseServe)
                    moveBreakoutPaddle(aim.x);
                setBreakoutAim(aim);
            }
            if (climb()) {
                mouseAim = aim;
                if (builder == Builder::Keyboard)
                    aimBuild = true;
                if (reclaimer == Builder::Keyboard)
                    refreshReclaim();
            }
        });
        field->setOnEnter([this](const auto &event) {
            if (breakout() && !suspended && !mouseServe) {
                moveBreakoutPaddle(event.localX);
                setBreakoutAim({event.localX, event.localY});
            }
            if (climb()) {
                mouseAim = games::Point{event.localX, event.localY};
                if (reclaimer == Builder::Keyboard)
                    refreshReclaim();
            }
        });
        field->setOnLeave([this] {
            if (mouseAim)
                mouseAim = games::Point{-1, -1};
            if (reclaimer == Builder::Keyboard)
                refreshReclaim();
        });
        field->setOnFocusLoss([this] {
            if (breakout()) {
                left = right = serveKey = resetKey = asteroidKey = mouseServe = false;
                updateBreakoutHud();
            } else if (jump()) {
                left = right = fireKey = keyThrust = resetKey = false;
            }
            if (tankInput == TankInput::Keyboard) {
                cancelTankInput();
                paintTank();
            }
            keyboardUse = false;
            pumpKeysHeld.fill(false);
            tankKeysHeld.fill(false);
            if (reclaimer != Builder::None) {
                reclaimer = Builder::None;
                showReclaim({}, ReclaimCue::None);
            }
        });
        field->setOnCancel([this] {
            if (breakout()) {
                mouseServe = false;
                updateBreakoutHud();
            }
            if (tankInput == TankInput::Pointer || tankInput == TankInput::PointerErase) {
                cancelTankInput();
                paintTank();
            }
            mouseThrust = false;
            builder = reclaimer = Builder::None;
            showReclaim({}, ReclaimCue::None);
            thrust();
        });
        node.setOnAxisHandler([](const auto &) { return true; });
        sceneryPlates = add.operator()<Node>(*field);
        sceneryPlates->setHitTestVisible(false);
        tankPaint = add.operator()<AquariumNode>(*field);
        tankPaint->setHitTestVisible(false);
        scenery = add.operator()<Node>(*field);
        scenery->setHitTestVisible(false);
        art = add.operator()<FurnaceArtNode>(*field);
        art->setHitTestVisible(false);
        breakoutPaint = add.operator()<BreakoutNode>(*field);
        breakoutPaint->setHitTestVisible(false);
        breakoutPaint->setVisible(false);
        jumpView = add.operator()<FuseJumpView>(*field);
        jumpView->setHitTestVisible(false);
        jumpView->setVisible(false);
        reclaimOutline = add.operator()<RectNode>(*field);
        reclaimOutline->setHitTestVisible(false);
        reclaimOutline->setVisible(false);
        cursor = add.operator()<Box>(*field);
        cursor->setHitTestVisible(false);
        cursor->setVisible(false);
        probeCard = static_cast<FurnaceHudBack *>(
            node.addChild(std::make_unique<FurnaceHudBack>(GamePatch::Badge)));
        probeCard->setSkin(GameSkin::Aquarium);
        probeCard->setVisible(false);
        probeDepth = add.operator()<Label>(*probeCard);
        probeCurrent = add.operator()<Label>(*probeCard);
        probeAnimal = add.operator()<Label>(*probeCard);
        probeAnimalStats = add.operator()<Label>(*probeCard);
        for (auto *label : {probeDepth, probeCurrent, probeAnimal, probeAnimalStats}) {
            label->setHitTestVisible(false);
            label->setFontSize(11);
            label->setMaxLines(1);
        }
        probeAnimalStats->setFontSize(10);
        hud = add.operator()<Node>(node);
        hud->setClipChildren(true);
        const auto backplate = [](Node &host, GamePatch patch) {
            return static_cast<FurnaceHudBack *>(host.addChild(std::make_unique<FurnaceHudBack>(patch)));
        };
        const auto chrome = [](Node &host, GamePatch patch, GameGlyph glyph = GameGlyph::None) {
            auto art = std::make_unique<GameChrome>(GameSkin::FuseClimb, patch, glyph);
            art->setHitTestVisible(false);
            return static_cast<GameChrome *>(host.addChild(std::move(art)));
        };
        headerBack = backplate(*hud, GamePatch::Header);
        headerBack->setSkin(GameSkin::Aquarium);
        footerBack = backplate(*hud, GamePatch::Footer);
        statusBack = backplate(*hud, GamePatch::Badge);
        tooltip = static_cast<FurnaceTip *>(node.addChild(std::make_unique<FurnaceTip>(node)));
        title = add.operator()<Label>(*hud);
        toolName = add.operator()<Label>(*hud);
        status = add.operator()<Label>(*hud);
        breakoutHud = add.operator()<Label>(*hud);
        breakoutHud->setMaxLines(1);
        breakoutHud->setHitTestVisible(false);
        const auto indicator = [&](std::string tooltip, std::string key) {
            auto *area = add.operator()<InputArea>(*hud);
            area->setAcceptedButtons(0);
            area->setFocusOnPointerPress(false);
            area->setTabFocusKey(std::move(key));
            area->setTooltip(std::move(tooltip));
            this->tooltip->watch(*area);
            return area;
        };
        constexpr std::array meterNames{"Fuel", "Scaffold scrap", "Shield"};
        constexpr std::array meterHints{"Fuel", "Scaffold scrap · B build · X or LB reclaim",
                                        "Shield"};
        for (std::size_t i = 0; i < meters.size(); ++i) {
            auto &meter = meters[i];
            meter.area = indicator(meterHints[i], std::string("blast-furnace:") + meterNames[i]);
            meter.back = chrome(*meter.area, GamePatch::Badge);
            meter.art = add.operator()<FurnaceArtNode>(*meter.area);
            meter.art->setHitTestVisible(false);
        }
        receiptArea = indicator("New message", "blast-furnace:arrival");
        receiptBack = chrome(*receiptArea, GamePatch::Badge);
        receiptArt = add.operator()<FurnaceArtNode>(*receiptArea);
        receiptArt->setHitTestVisible(false);
        receipt = add.operator()<Label>(*receiptArea);
        clockBack = chrome(*hud, GamePatch::Badge);
        clock = add.operator()<Label>(*hud);
        resultArea = indicator("Fuse Climb result", "blast-furnace:result");
        resultArea->setFocusable(true);
        resultArea->setTabStop(true);
        resultArea->setVisible(false);
        resultBack = chrome(*resultArea, GamePatch::Badge);
        clearTime = add.operator()<Label>(*resultArea);
        bestTime = add.operator()<Label>(*resultArea);
        medals = add.operator()<Label>(*resultArea);
        medalMark = chrome(*resultArea, GamePatch::Glyph, GameGlyph::Trophy);
        medalCount = add.operator()<Label>(*resultArea);
        for (auto *label :
             {title, toolName, status, receipt, clock, clearTime, bestTime, medals, medalCount}) {
            label->setHitTestVisible(false);
            label->setMaxLines(1);
        }
        const auto button = [&](const char *name, std::function<void()> action) {
            auto *item = add.operator()<Button>(*hud);
            item->setText(name);
            item->setControlHeight(27);
            item->setPadding(2, 7);
            item->setFontSize(12);
            item->setTabStop(true);
            item->inputArea()->setFocusOnPointerPress(false);
            item->setOnClick(std::move(action));
            tooltip->watch(*item);
            return item;
        };
        back = button("Back to chat", [this] { node.pause(true); });
        back->setTooltip("Back to chat (Esc)");
        clear = button("Reset", [this] { resetTank(); });
        clear->setTooltip("Reset the aquarium and restore chat scenery");
        freezeTank = button("Freeze", [this] { useTankAction(TankAction::Freeze); });
        freezeTank->setPadding(1, 4);
        freezeTank->setFontSize(11);
        freezeTank->inputArea()->setTabFocusKey("blast-aquarium:freeze");
        stepTank = button("Step", [this] { useTankAction(TankAction::Step); });
        stepTank->setPadding(1, 4);
        stepTank->setFontSize(11);
        stepTank->setTooltip("Advance the frozen tank by one tick (. or gamepad Back)");
        stepTank->inputArea()->setTabFocusKey("blast-aquarium:step");
        restart = button("Reset", [this] {
            if (breakout())
                resetBreakout();
            else if (jump())
                resetJump();
            else
                resetRun();
        });
        for (std::size_t i = 0; i < ballButtons.size(); ++i) {
            auto *item = button(breakoutNames[i], [this, i] { chooseBall(games::BallKind(i)); });
            item->setPadding(1, 4);
            item->setFontSize(11);
            item->setTooltip(breakoutHints[i]);
            item->inputArea()->setTabFocusKey(std::string("blast-breakout:") + breakoutNames[i]);
            ballButtons[i] = item;
        }
        asteroidButton = button("Asteroids", [this] { spawnBreakoutAsteroids(); });
        asteroidButton->setFontSize(11);
        asteroidButton->inputArea()->setTabFocusKey("blast-breakout:asteroids");
        for (std::size_t i = 0; i < tankCategories.size(); ++i) {
            auto *tab = button(tankCategories[i].name, [this, i] { chooseTank(lastTools[i]); });
            tab->setPadding(1, 5);
            tab->setFontSize(11);
            tab->setTooltip(i == std::size_t(TankGroup::Materials)
                                ? "Materials · 1–9, 0 · right drag erases"
                                : tankCategories[i].name);
            tab->inputArea()->setTabFocusKey(std::string("blast-aquarium:") +
                                             tankCategories[i].name);
            categoryTabs[i] = tab;
        }
        previousTools = button("", [this] { turnToolPage(false); });
        nextTools = button("", [this] { turnToolPage(true); });
        previousTools->setPadding(0);
        nextTools->setPadding(0);
        previousTools->setTooltip("Previous tools in this category");
        nextTools->setTooltip("More tools in this category");
        previousTools->inputArea()->setTabFocusKey("blast-aquarium:previous-tools");
        nextTools->inputArea()->setTabFocusKey("blast-aquarium:next-tools");
        flowPage = button("", [this] {
            showPumpControls = !showPumpControls;
            node.markLayoutDirty();
        });
        flowPage->setPadding(0);
        flowPage->inputArea()->setTabFocusKey("blast-aquarium:flow-page");
        constexpr std::array pumpKeys{"power", "reverse", "rate", "unlink", "filter"};
        constexpr std::array pumpHints{"Start or pause the pump (P)", "Reverse current (V)",
                                       "Cycle pump rate (1–3, =)", "Unlink the pump (Delete)",
                                       "Filter dye through the pump (G or right stick click)"};
        for (std::size_t i = 0; i < pumpButtons.size(); ++i) {
            auto *item = button("", [this, i] { usePump(PumpAction(i)); });
            item->setPadding(0);
            item->setTooltip(pumpHints[i]);
            item->inputArea()->setTabFocusKey(std::string("blast-aquarium:pump-") + pumpKeys[i]);
            pumpButtons[i] = item;
        }
        for (std::size_t i = 0; i < tankPalette.size(); ++i) {
            const auto &tool = tankPalette[i];
            auto *item = button("", [this, i] { chooseTank(TankTool(i)); });
            item->setPadding(0);
            std::string hint(tool.hint);
            if (i >= toolIndex(TankTool::Sand) && i <= toolIndex(TankTool::TNT)) {
                hint += " · ";
                hint += char('0' + (i - toolIndex(TankTool::Sand) + 1) % 10);
            }
            item->setTooltip(std::move(hint));
            if (i < toolIndex(TankTool::Rock))
                tooltip->watch(*item, GameSkin::Glassfall);
            item->inputArea()->setTabFocusKey(std::string("blast-aquarium:") + tool.name);
            auto *icon = add.operator()<Image>(*item);
            icon->setHitTestVisible(false);
            icon->setParticipatesInLayout(false);
            icon->setZIndex(1);
            icon->setFit(ImageFit::Contain);
            tankTools[i] = item;
            tankIcons[i] = icon;
        }
        node.setClipChildren(true);
        node.setTabStop(false);
        node.setFocusOnPointerPress(false);
        node.setVisible(false);
        node.setExcludeSubtreeFromTabOrder(true);
        node.setZIndex(20);
    }
    games::Aquarium *tank() const {
        return session ? std::get_if<games::Aquarium>(&session->sim) : nullptr;
    }
    games::FuseClimb *climb() const {
        return session ? std::get_if<games::FuseClimb>(&session->sim) : nullptr;
    }
    games::Breakout *breakout() const {
        return session ? std::get_if<games::Breakout>(&session->sim) : nullptr;
    }
    JumpCourse *jump() const {
        return session ? std::get_if<JumpCourse>(&session->sim) : nullptr;
    }
    void resetJump() {
        jump()->game.reset();
        fireKey = left = right = padReady = false;
        jumpView->attach(jump(), session->scenery.scale, session->mapping);
        jumpView->sync(quietMotion, showPadHints);
    }
    bool jumpInput(const InputArea::KeyData &key) {
        auto &game = jump()->game;
        switch (xkb_keysym_to_lower(key.sym)) {
        case XKB_KEY_a:
        case XKB_KEY_Left:
            left = key.pressed;
            break;
        case XKB_KEY_d:
        case XKB_KEY_Right:
            right = key.pressed;
            break;
        case XKB_KEY_Up:
        case XKB_KEY_w:
        case XKB_KEY_Return:
            if (key.pressed)
                game.start();
            break;
        case XKB_KEY_space:
        case XKB_KEY_f:
            if (std::exchange(fireKey, key.pressed) != key.pressed && key.pressed)
                game.fire();
            break;
        case XKB_KEY_e:
        case XKB_KEY_Shift_L:
        case XKB_KEY_Shift_R:
            if (std::exchange(keyThrust, key.pressed) != key.pressed && key.pressed)
                game.boost();
            break;
        case XKB_KEY_r:
            if (std::exchange(resetKey, key.pressed) != key.pressed && key.pressed)
                resetJump();
            break;
        default:
            return false;
        }
        if (key.pressed)
            jumpView->sync(quietMotion, showPadHints);
        return true;
    }
    void selectTool(std::span<Button *const> tools, std::size_t selected) {
        for (std::size_t i = 0; i < tools.size(); ++i)
            setGameButtonSelected(*tools[i], i == selected);
    }
    const TankCategory &category() const { return tankCategories[std::size_t(tankGroup)]; }
    void tankCursor(CursorOwner owner, games::Point at) {
        cursorOwner = owner;
        cursor->setVisible(owner != CursorOwner::Pointer);
        if (owner != CursorOwner::Pointer)
            cursor->setPosition(at.x - 2, at.y - 2);
    }
    games::Point boundAim(games::Point at) const {
        return {std::clamp(at.x, 0.f, session->scenery.worldWidth() - 1),
                std::clamp(at.y, 0.f, session->scenery.worldHeight() - 1)};
    }
    games::Point toolPoint(TankInput input) const {
        if (input == TankInput::Keyboard)
            return keyboardPoint;
        if (input == TankInput::Pad)
            return padPoint;
        return aim;
    }
    games::Point cursorPoint() const {
        return cursorOwner == CursorOwner::Pad        ? padPoint
               : cursorOwner == CursorOwner::Keyboard ? keyboardPoint
                                                      : aim;
    }
    bool probing() const { return tankTool == TankTool::Probe && tankInput != TankInput::None; }
    void hideProbe() {
        if (reading) {
            reading.reset();
            probeCard->setVisible(false);
            tankPaint->setProbe({});
        }
    }
    void sampleProbe(games::Point at) {
        const auto sample = tank()->inspect(at);
        if (sample.state == games::WaterState::OutOfBounds) {
            hideProbe();
            return;
        }
        constexpr std::array compass{"E", "SE", "S", "SW", "W", "NW", "N", "NE"};
        const auto &stage = session->scenery;
        const float ui = stage.scale.ui;
        const auto speed =
            std::lround(std::hypot(sample.velocity.x, sample.velocity.y) * stage.scale.chat);
        constexpr float eighthTurn = .7853981634f;
        const int angle =
            speed ? (8 + int(std::lround(std::atan2(sample.velocity.y, sample.velocity.x) /
                                         eighthTurn))) %
                        8
                  : 0;
        const auto animal = tank()->animalAt(at);
        ProbeReading next{
            sample.state, int(std::lround(sample.depth * stage.scale.chat)), int(speed), angle, {}};
        if (animal) {
            next.species = animal->species;
            next.hunger = std::lround(animal->hunger * 100);
            next.growth = std::lround(animal->growth * 100);
        }
        if (reading != next) {
            reading = next;
            const bool wet = sample.state == games::WaterState::Wet;
            probeDepth->setText(wet ? "Depth " + std::to_string(next.depth) + " px"
                                : sample.state == games::WaterState::Solid ? "Solid obstacle"
                                                                           : "Dry · no water");
            probeCurrent->setVisible(wet);
            if (wet)
                probeCurrent->setText("Current " + std::to_string(next.speed) + " px/s" +
                                      (speed ? std::string(" ") + compass[angle] : ""));
            probeAnimal->setVisible(animal.has_value());
            probeAnimalStats->setVisible(animal.has_value());
            if (animal) {
                constexpr std::array species{"Fish", "Predator", "Crab", "Hermit crab", "Turtle"};
                probeAnimal->setText(std::string(species[std::size_t(*next.species)]) +
                                     (next.hunger >= 75 ? " · Hungry" : ""));
                const auto growth = std::to_string(next.growth / 100) + '.' +
                                    (next.growth % 100 < 10 ? "0" : "") +
                                    std::to_string(next.growth % 100);
                probeAnimalStats->setText("Hunger " + std::to_string(next.hunger) + "% · Growth " +
                                          growth + "×");
            }
            probeCard->setSize(std::min((animal ? 170.f : 142.f) * ui, stage.width),
                               (25 + (wet ? 16 : 0) + (animal ? 29 : 0)) * ui);
            probeCard->setVisible(true);
            node.markLayoutDirty();
        }
        const float width = probeCard->width(), height = probeCard->height(), offset = 12 * ui;
        const float px = at.x * stage.scale.chat, py = at.y * stage.scale.chat;
        const auto x = px + offset + width <= stage.width ? px + offset : px - width - offset;
        const auto y = py >= height + 10 * ui ? py - height - 8 * ui : py + offset;
        probeCard->setPosition(std::clamp(x, 0.f, std::max(0.f, stage.width - width)),
                               field->y() +
                                   std::clamp(y, 0.f, std::max(0.f, stage.height - height)));
        tankPaint->setProbe(at);
    }
    void setTankHint(std::string_view hint) {
        tankHint = hint;
        updateHud();
    }
    void updatePumpControls() {
        const auto pump = tank()->scene().pump;
        const PumpControls next{
            pump.status,  pump.rate,     pump.inlet.has_value(), pump.outlet.has_value(),
            pump.enabled, pump.filterDye};
        if (pumpHud == next)
            return;
        pumpHud = next;
        const bool linked = next.intake && next.outlet;
        const float ui = session->scenery.scale.ui;
        styleGameButton(*pumpButtons[0], GameSkin::Aquarium, 11 * ui,
                        next.enabled ? GameGlyph::Pause : GameGlyph::Play);
        pumpButtons[0]->setEnabled(linked);
        pumpButtons[1]->setEnabled(linked);
        pumpButtons[2]->setText(std::to_string(next.rate) + "×");
        styleGameButton(*pumpButtons[2], GameSkin::Aquarium, 11 * ui);
        pumpButtons[2]->setPadding(0);
        pumpButtons[3]->setEnabled(next.intake || next.outlet);
        auto *filter = pumpButtons[std::size_t(PumpAction::Filter)];
        setGameButtonSelected(*filter, next.filterDye);
        filter->setTooltip(next.filterDye ? "Filter dye on (G or right stick click)"
                                          : "Filter dye off (G or right stick click)");
        if (tankGroup == TankGroup::Flow) {
            updateHud();
            node.markLayoutDirty();
        }
    }
    void usePump(PumpAction action) {
        auto &aquarium = *tank();
        const auto pump = aquarium.scene().pump;
        if (((action == PumpAction::Power || action == PumpAction::Reverse) &&
             (!pump.inlet || !pump.outlet)) ||
            (action == PumpAction::Remove && !pump.inlet && !pump.outlet))
            return;
        switch (action) {
        case PumpAction::Power:
            aquarium.togglePump();
            break;
        case PumpAction::Reverse:
            aquarium.reversePump();
            break;
        case PumpAction::Rate:
            aquarium.cyclePumpRate();
            break;
        case PumpAction::Remove:
            aquarium.clearPump();
            break;
        case PumpAction::Filter:
            aquarium.togglePumpFilter();
            break;
        }
        setTankHint(action != PumpAction::Filter      ? ""
                    : aquarium.scene().pump.filterDye ? "Filter dye on"
                                                      : "Filter dye off");
        paintTank();
    }
    void updateFreezeControls(bool frozen) {
        if (frozenHud == frozen)
            return;
        frozenHud = frozen;
        freezeTank->setText(frozen ? "Resume" : "Freeze");
        const auto ui = session->scenery.scale.ui;
        furnaceButton(*freezeTank, GameSkin::Aquarium, 11, ui,
                       frozen ? GameGlyph::Play : GameGlyph::Pause, 1, 4);
        setGameButtonSelected(*freezeTank, frozen);
        freezeTank->setTooltip(
            frozen ? "Resume the whole tank (Z or gamepad Start)"
                   : "Freeze the whole tank; tools still work (Z or gamepad Start)");
        stepTank->setEnabled(frozen);
        node.markLayoutDirty();
    }
    void useTankAction(TankAction action) {
        auto &aquarium = *tank();
        if (action == TankAction::Freeze) {
            aquarium.setFrozen(!aquarium.frozen());
        } else {
            if (!aquarium.frozen())
                return;
            aquarium.stepOnce();
            session->tankTime += 1.f / 30;
        }
        paintTank();
        if (probing())
            sampleProbe(toolPoint(tankInput));
    }
    void chooseTank(TankTool tool) {
        if (tankInput != TankInput::None) {
            cancelTankInput();
            paintTank();
        }
        if (tool != TankTool::Move) {
            tankGroup = tool >= TankTool::Pump   ? TankGroup::Flow
                        : tool >= TankTool::Fish ? TankGroup::Animals
                        : tool >= TankTool::Rock ? TankGroup::Decor
                                                 : TankGroup::Materials;
            lastTools[std::size_t(tankGroup)] = tool;
            pageStart =
                (toolIndex(tool) - toolIndex(category().first)) / pageCapacity * pageCapacity;
        }
        tankTool = tool;
        showPumpControls = false;
        tankHint = {};
        selectTool(tankTools, toolIndex(tool));
        selectTool(categoryTabs, std::size_t(tankGroup));
        updateHud();
        node.markLayoutDirty();
    }
    void stepTankTool(bool forward) {
        const auto first = toolIndex(category().first);
        const auto count = toolIndex(category().end) - first;
        const auto prior = toolIndex(lastTools[std::size_t(tankGroup)]) - first;
        chooseTank(TankTool(first + (prior + (forward ? 1 : count - 1)) % count));
    }
    void turnToolPage(bool forward) {
        const auto count = toolIndex(category().end) - toolIndex(category().first);
        if (forward && pageStart + pageCapacity < count)
            pageStart += pageCapacity;
        else if (!forward && pageStart > 0)
            pageStart -= pageCapacity;
        node.markLayoutDirty();
    }
    void paintTank() {
        tankPaint->setScene(tank(), session->tankTime, quietMotion);
        paintFixtures(tank()->materials().fixtures());
        updatePumpControls();
        updateFreezeControls(tank()->frozen());
    }
    void cancelTankInput() {
        if (tankGrab)
            tank()->cancelGrab();
        hideProbe();
        tankInput = TankInput::None;
        tankBrush = tankGrab = false;
    }
    void tankStroke(games::Point to) {
        auto &aquarium = *tank();
        const bool erase = tankInput == TankInput::PointerErase;
        const auto tool = erase && tankTool != TankTool::Dye ? TankTool::Erase : tankTool;
        if (tool == TankTool::Dye) {
            aquarium.dye(pointer, to, 12, erase);
        } else if (tool == TankTool::Pour || tool == TankTool::Drain) {
            const float brush = std::clamp(session->scenery.worldWidth() * .045f, 26.f, 38.f);
            if (tool == TankTool::Pour)
                aquarium.pour(pointer, to, brush);
            else
                aquarium.drain(pointer, to, brush + 5);
        } else if (tool == TankTool::Erase) {
            aquarium.paint(pointer, to, 8, games::Material::Sand, true);
        } else {
            const auto material = games::Material(toolIndex(tool) - toolIndex(TankTool::Sand) + 1);
            aquarium.paint(pointer, to, 7, material);
        }
        pointer = to;
    }
    void aquariumButton(TankInput input, games::Point at, bool pressed) {
        auto &aquarium = *tank();
        if (!pressed) {
            if (input != tankInput)
                return;
            if (std::exchange(tankGrab, false)) {
                aquarium.dragGrab(at);
                if (!aquarium.endGrab()) {
                    tankHint = "Could not move here";
                    updateHud();
                }
            } else if (tankBrush && (at.x != pointer.x || at.y != pointer.y)) {
                tankStroke(at);
            }
            cancelTankInput();
            paintTank();
            return;
        }
        if (tankInput != TankInput::None)
            return;
        if (input == TankInput::PointerErase && tankTool >= TankTool::Pump &&
            tankTool < TankTool::Dye) {
            if (tankTool == TankTool::Pump)
                usePump(PumpAction::Remove);
            else if (tankTool == TankTool::Aerator)
                removeAirStone(at);
            return;
        }
        if (tankTool == TankTool::Probe) {
            tankInput = input;
            sampleProbe(at);
            return;
        }
        if (input == TankInput::PointerErase || tankTool <= TankTool::TNT ||
            tankTool == TankTool::Dye) {
            tankInput = input;
            tankBrush = true;
            aim = pointer = at;
            tankStroke(at);
            pourAt = last + 1. / 30;
            setTankHint({});
            paintTank();
            return;
        }
        bool placed = true;
        constexpr std::array decor{games::SceneryKind::Rock, games::SceneryKind::Plant,
                                   games::SceneryKind::Coral, games::SceneryKind::Driftwood};
        constexpr std::array animals{games::Species::Fish, games::Species::Predator,
                                     games::Species::Crab, games::Species::Hermit,
                                     games::Species::Turtle};
        switch (tankTool) {
        case TankTool::Move:
            if (aquarium.beginGrab(at)) {
                tankInput = input;
                tankGrab = true;
                aim = pointer = at;
            } else {
                setTankHint("Grab an animal, decoration, food, or loose material");
                return;
            }
            break;
        case TankTool::Rock:
        case TankTool::Plant:
        case TankTool::Coral:
        case TankTool::Driftwood:
            placed =
                aquarium.addScenery(decor[std::size_t(tankTool) - std::size_t(TankTool::Rock)], at);
            break;
        case TankTool::Fish:
        case TankTool::Predator:
        case TankTool::Crab:
        case TankTool::Hermit:
        case TankTool::Turtle:
            if (!aquarium.addAnimal(animals[std::size_t(tankTool) - std::size_t(TankTool::Fish)],
                                    at)) {
                setTankHint("Try an open spot with enough water");
                return;
            }
            break;
        case TankTool::Feed:
            placed = aquarium.feed(at);
            break;
        case TankTool::Pump:
            placed = aquarium.scene().pump.inlet ? aquarium.setOutlet(at) : aquarium.setIntake(at);
            break;
        case TankTool::Aerator:
            placed = aquarium.toggleAirStone(at) || aquarium.addAirStone(at);
            break;
        default:
            return;
        }
        setTankHint(placed ? std::string_view{} : "Try an open spot in the tank");
        paintTank();
    }
    void removeAirStone(games::Point at) {
        const bool changed = tank()->removeAirStone(at);
        setTankHint(changed ? "" : "No air stone here");
        if (changed)
            paintTank();
    }
    bool tankKey(const InputArea::KeyData &key) {
        const auto pressed = key.pressed;
        games::Point direction{};
        switch (key.sym) {
        case XKB_KEY_Left:
            direction.x = -1;
            break;
        case XKB_KEY_Right:
            direction.x = 1;
            break;
        case XKB_KEY_Up:
            direction.y = -1;
            break;
        case XKB_KEY_Down:
            direction.y = 1;
            break;
        default:
            break;
        }
        if (direction.x || direction.y) {
            if (pressed && (tankInput == TankInput::None || tankInput == TankInput::Keyboard)) {
                const auto point = cursorPoint();
                keyboardPoint = boundAim({point.x + 10 * direction.x, point.y + 10 * direction.y});
                tankCursor(CursorOwner::Keyboard, keyboardPoint);
                if (probing())
                    sampleProbe(keyboardPoint);
            }
            return true;
        }
        if (key.sym == XKB_KEY_space) {
            if (std::exchange(keyboardUse, pressed) != pressed) {
                if (pressed) {
                    if (tankInput != TankInput::None)
                        return true;
                    keyboardPoint = boundAim(cursorPoint());
                    tankCursor(CursorOwner::Keyboard, keyboardPoint);
                }
                aquariumButton(TankInput::Keyboard, keyboardPoint, pressed);
            }
            return true;
        }
        if (key.sym == XKB_KEY_z || key.sym == XKB_KEY_period) {
            const auto action = key.sym == XKB_KEY_z ? TankAction::Freeze : TankAction::Step;
            if (!std::exchange(tankKeysHeld[std::size_t(action)], pressed) && pressed)
                useTankAction(action);
            return true;
        }
        if (tankGroup != TankGroup::Flow) {
            pumpKeysHeld.fill(false);
            return false;
        }
        const auto action = [&]() -> std::optional<PumpAction> {
            switch (key.sym) {
            case XKB_KEY_p:
                return PumpAction::Power;
            case XKB_KEY_v:
                return PumpAction::Reverse;
            case XKB_KEY_equal:
                return PumpAction::Rate;
            case XKB_KEY_g:
                return PumpAction::Filter;
            case XKB_KEY_Delete:
                return PumpAction::Remove;
            default:
                return {};
            }
        }();
        if (!action)
            return false;
        if (!std::exchange(pumpKeysHeld[std::size_t(*action)], pressed) && pressed) {
            if (*action != PumpAction::Remove || tankTool == TankTool::Pump)
                usePump(*action);
            else if (tankTool == TankTool::Aerator)
                removeAirStone(cursorPoint());
        }
        return true;
    }
    void thrust() {
        if (auto *run = climb())
            run->setThrust(mouseThrust || keyThrust || padThrust);
    }
    void resetTank() {
        cancelTankInput();
        tank()->clear();
        tankHint = {};
        updateHud();
        paintTank();
    }
    void paintFixtures(std::span<const games::GlassfallFixtureState> view) {
        bool changed = false;
        for (const auto &fixture : view) {
            const auto index = fixture.id - 1;
            const auto state = unsigned(fixture.integrity) | (unsigned(fixture.burning) << 8) |
                               (unsigned(fixture.destroyed) << 9);
            if (std::exchange(fixturePaint[index], state) == state)
                continue;
            changed = true;
            for (auto *piece : fixtureNodes[index]) {
                if (piece) {
                    piece->setVisible(!fixture.destroyed);
                    piece->setOpacity(.40f + .60f * (fixture.integrity / 255.f));
                }
            }
        }
        if (!changed)
            return;
        using A = FurnaceArtNode;
        auto &sprites = art->frame();
        const bool hadHeat = !sprites.empty();
        sprites.clear();
        for (std::size_t i = 0; i < view.size(); ++i) {
            const auto &fixture = view[i];
            if (fixture.burning && !fixture.destroyed && sprites.size() < 48) {
                const auto b = session->fixtureLayout[i].bounds;
                const float x = b.x + b.width * .55f, y = std::max(0.f, b.y - 2);
                sprites.push_back({A::Heat, {x, y, std::min(3.f, b.width * .35f), 3}, false, .9f});
                if (b.width > 19)
                    sprites.push_back({A::Heat, {b.x + b.width * .21f, y + 2, 2, 2}, false, .65f});
            }
        }
        if (hadHeat || !sprites.empty())
            art->markPaintDirty();
    }
    void updateBreakoutHud(bool force = false) {
        const auto scene = breakout()->scene();
        using C = BreakoutHud::Cue;
        BreakoutHud next;
        next.pad = showPadHints;
        next.balls = scene.balls.size();
        next.left = breakoutDamage.size() - std::size_t(std::ranges::count(breakoutDamage, true));
        next.rocks = scene.asteroids.size();
        if (mouseServe)
            next.cue = C::Aiming;
        else if (next.balls == games::Breakout::ballCapacity)
            next.cue = C::Full;
        else if (!next.left && !scene.elements.empty())
            next.cue = C::Cleared;
        else if (next.balls)
            next.cue = C::Running;
        if (!mouseServe &&
            std::ranges::any_of(scene.asteroids, [](const auto &rock) { return rock.fuse > 0; }))
            next.cue = C::HotRock;
        for (auto event = scene.events.rbegin(); !mouseServe && event != scene.events.rend();
             ++event) {
            if (event->kind == games::BreakoutEventKind::Collect) {
                switch (event->token) {
                case games::BreakoutTokenKind::Damage:
                    next.cue = C::Damage;
                    break;
                case games::BreakoutTokenKind::Ignite:
                    next.cue = C::Ignite;
                    break;
                case games::BreakoutTokenKind::Split:
                    next.cue = C::Split;
                    break;
                case games::BreakoutTokenKind::Grow:
                    next.cue = C::Grow;
                    break;
                }
                break;
            }
            if (event->kind == games::BreakoutEventKind::Explosion) {
                next.cue = C::Burst;
                break;
            }
            if (event->kind == games::BreakoutEventKind::Lost && !next.balls) {
                next.cue = C::Lost;
                break;
            }
        }
        if (asteroidNotice && (next.cue == C::Ready || next.cue == C::Running ||
                               next.cue == C::Full || next.cue == C::Cleared))
            next.cue = *asteroidNotice;
        if (!force && next == breakoutStatus)
            return;
        const auto waveLimit = [](C cue) -> std::string_view {
            return cue == C::NoRoom    ? " · No open space"
                   : cue == C::RockCap ? " · Limit reached"
                                       : "";
        };
        if (!breakoutStatus || breakoutStatus->rocks != next.rocks ||
            waveLimit(breakoutStatus->cue) != waveLimit(next.cue)) {
            asteroidButton->setTooltip(
                "Spawn asteroids (M or gamepad Y) · " + std::to_string(next.rocks) + "/" +
                std::to_string(games::Breakout::asteroidCapacity) + " in play" +
                std::string(waveLimit(next.cue)) + " · Spark bounces, Core bursts, Ember primes");
        }
        breakoutStatus = next;
        std::string caption;
        switch (next.cue) {
        case C::Ready:
            caption = shortBreakoutHud ? "Serve"
                      : next.pad       ? "Stick move · R-stick aim · A serve"
                                       : "Move paddle · drag to aim · release or Space to serve";
            break;
        case C::Aiming:
            caption = shortBreakoutHud ? "Release" : "Release to serve";
            break;
        case C::Running:
            caption = std::to_string(next.balls) + (shortBreakoutHud ? " in play" : " in play · ") +
                      (shortBreakoutHud ? "" : std::to_string(next.left) + " targets left");
            break;
        case C::Full:
            caption = shortBreakoutHud ? "Full" : "All balls in play";
            break;
        case C::Cleared:
            caption = shortBreakoutHud ? "Clear!" : "Board cleared · Reset to replay";
            break;
        case C::Lost:
            caption = "Serve again";
            break;
        case C::Damage:
            caption = shortBreakoutHud ? "Damage +" : "Damage collected";
            break;
        case C::Ignite:
            caption = shortBreakoutHud ? "Ignite" : "Ignition collected";
            break;
        case C::Split:
            caption = shortBreakoutHud ? "Split" : "Split collected";
            break;
        case C::Grow:
            caption = shortBreakoutHud ? "Grow!" : "Grow collected · bigger and stronger";
            break;
        case C::Added:
            caption = shortBreakoutHud ? "Rocks added" : "Asteroids added";
            break;
        case C::NoRoom:
            caption = shortBreakoutHud ? "No space" : "No room for more asteroids";
            break;
        case C::RockCap:
            caption = shortBreakoutHud ? "Rock limit" : "Asteroid limit reached";
            break;
        case C::HotRock:
            caption = shortBreakoutHud ? "Primed!" : "Asteroid primed";
            break;
        case C::Burst:
            caption = shortBreakoutHud ? "Blast!" : "Asteroid exploded";
            break;
        }
        breakoutHud->setText(caption);
    }
    void drawBreakout() {
        const auto *game = breakout();
        const auto scene = game->scene();
        paintBreakoutDamage(scene);
        breakoutPaint->setScene(game, session->breakoutTime, quietMotion);
        updateBreakoutHud();
    }
    void moveBreakoutPaddle(float x) {
        auto *game = breakout();
        const auto before = game->scene().paddle.x;
        game->setPaddle(x);
        if (before != game->scene().paddle.x)
            breakoutPaint->markPaintDirty();
    }
    void setBreakoutAim(games::Point target) {
        aim = boundAim(target);
        breakoutPaint->setAim(aim);
        if (mouseServe)
            updateBreakoutHud();
    }
    void keyboardBreakoutAim() {
        const auto b = breakout()->scene().paddle;
        const float reach = std::min(session->scenery.worldHeight() * .45f, 160.f);
        setBreakoutAim({b.x + b.width * .5f + reach * serveAngle, b.y - reach});
    }
    void chooseBall(games::BallKind ball) {
        session->ball = ball;
        selectTool(ballButtons, std::size_t(ball));
        breakoutPaint->setBall(ball);
    }
    void serveBreakout() {
        if (breakout()->serve(session->ball, aim))
            drawBreakout();
        else
            updateBreakoutHud();
    }
    void spawnBreakoutAsteroids() {
        auto *game = breakout();
        using C = BreakoutHud::Cue;
        const auto count = game->scene().asteroids.size();
        asteroidNotice = game->spawnAsteroids()                       ? C::Added
                         : count == games::Breakout::asteroidCapacity ? C::RockCap
                                                                      : C::NoRoom;
        asteroidNoticeUntil = last + 1.15;
        drawBreakout();
    }
    void resetBreakout() {
        mouseServe = false;
        asteroidNotice.reset();
        serveAngle = 0;
        session->breakoutTime = 0;
        breakout()->reset();
        keyboardBreakoutAim();
        drawBreakout();
    }
    bool breakoutKey(const InputArea::KeyData &key) {
        switch (xkb_keysym_to_lower(key.sym)) {
        case XKB_KEY_a:
        case XKB_KEY_Left:
            left = key.pressed;
            break;
        case XKB_KEY_d:
        case XKB_KEY_Right:
            right = key.pressed;
            break;
        case XKB_KEY_q:
        case XKB_KEY_e:
            if (key.pressed) {
                serveAngle = std::clamp(
                    serveAngle + (xkb_keysym_to_lower(key.sym) == XKB_KEY_q ? -.23f : .23f), -1.f,
                    1.f);
                keyboardBreakoutAim();
            }
            break;
        case XKB_KEY_1:
        case XKB_KEY_2:
        case XKB_KEY_3:
            if (key.pressed)
                chooseBall(games::BallKind(key.sym - XKB_KEY_1));
            break;
        case XKB_KEY_space:
        case XKB_KEY_Return:
            if (key.pressed && !serveKey)
                serveBreakout();
            serveKey = key.pressed;
            break;
        case XKB_KEY_r:
            if (key.pressed && !resetKey)
                resetBreakout();
            resetKey = key.pressed;
            break;
        case XKB_KEY_m:
            if (key.pressed && !asteroidKey)
                spawnBreakoutAsteroids();
            asteroidKey = key.pressed;
            break;
        default:
            return false;
        }
        return true;
    }
    void releaseInput() {
        cancelTankInput();
        mouseServe = serveKey = resetKey = asteroidKey = false;
        asteroidNotice.reset();
        keyboardUse = false;
        pumpKeysHeld.fill(false);
        tankKeysHeld.fill(false);
        builder = reclaimer = Builder::None;
        reclaimUntil = -1;
        showReclaim({}, ReclaimCue::None);
        padAim.reset();
        mouseThrust = keyThrust = padThrust = padReady = false;
        left = right = jumpKey = fireKey = buildKey = reclaimKey = false;
        padMove = 0;
        if (auto *run = climb()) {
            run->setMove(0);
            run->setThrust(false);
        }
    }
    void resetRun() {
        if (auto *run = climb()) {
            const auto held = std::array{jumpKey, fireKey, buildKey, reclaimKey};
            releaseInput();
            jumpKey = held[0];
            fireKey = held[1];
            buildKey = held[2];
            reclaimKey = held[3];
            if (pad.handle)
                std::ranges::transform(Pad::edgeButtons, pad.previous.begin(),
                                       [this](auto button) { return pad.held(button); });
            run->reset();
            dead = landed = -1;
            wasGrounded = true;
            arrivalCount = 0;
            arrivalFlight.reset();
            drawRun(last, true, quietMotion);
        }
    }
    void fire(games::Point target) {
        if (auto *run = climb(); run && run->scene().state == games::RunState::Playing)
            run->fire(target);
    }
    void shootAbove() {
        if (auto *run = climb()) {
            const auto &player = run->scene().player;
            fire({player.x + player.width * .5f, 0});
        }
    }
    games::Point buildTarget() const {
        if (aimBuild)
            return aim;
        const auto *run = climb();
        const auto player = run->scene().player;
        const float x = player.x + player.width * .5f;
        const float y = player.y + player.height;
        const float steer = left != right ? (left ? -1.f : 1.f) : padMove;
        const float preferred = steer * 25;
        for (const float rise : {38.f, 46.f, 32.f})
            for (const float offset : {preferred, preferred + 30, preferred - 30}) {
                const games::Point candidate{x + offset, y - rise};
                if (run->scaffoldPreview(candidate))
                    return candidate;
            }
        return {x + preferred, y - 38};
    }
    void buildInput(Builder source, bool down) {
        auto *run = climb();
        if (down) {
            if (builder == Builder::None && reclaimer == Builder::None &&
                run->scene().state == games::RunState::Playing) {
                builder = source;
                aimBuild = false;
            }
            return;
        }
        if (builder == source) {
            const auto target = buildTarget();
            builder = Builder::None;
            run->buildScaffold(target);
        }
    }
    std::optional<games::Point> reclaimTarget() const {
        if (reclaimer == Builder::Keyboard && mouseAim)
            return mouseAim;
        const bool aimed = reclaimer == Builder::Pad && padAim.has_value();
        const float length = aimed ? std::hypot(padAim->x, padAim->y) : 1;
        const games::Point ray =
            aimed ? games::Point{padAim->x / length, padAim->y / length} : games::Point{};
        const auto *run = climb();
        const auto scene = run->scene();
        const games::Point feet{scene.player.x + scene.player.width * .5f,
                                scene.player.y + scene.player.height};
        std::optional<games::Point> target;
        float distance = std::numeric_limits<float>::max();
        bool available = false;
        for (auto cell = scene.terrain.rbegin(); cell != scene.terrain.rend() && cell->scaffold;
             ++cell) {
            const auto &r = cell->bounds;
            const games::Point point{r.x + r.width * .5f, r.y + r.height * .5f};
            const auto option = run->scaffoldAt(point);
            if (!option || (!aimed && available && !option->reclaimable))
                continue;
            const float dx = point.x - feet.x, dy = point.y - feet.y;
            float next = dx * dx + dy * dy;
            if (aimed) {
                const float along = dx * ray.x + dy * ray.y;
                const float across = std::abs(dx * ray.y - dy * ray.x);
                const float halfSeat =
                    .5f * (std::abs(ray.y) * r.width + std::abs(ray.x) * r.height);
                if (along <= 0 || across > halfSeat + 2 + along * .10f)
                    continue;
                next = along;
            }
            if (next < distance || (!aimed && option->reclaimable && !available)) {
                target = point;
                distance = next;
                available = option->reclaimable;
            }
        }
        return target;
    }
    void showReclaim(std::optional<games::ScaffoldTarget> target, ReclaimCue cue) {
        reclaimOutline->setVisible(target.has_value());
        if (target) {
            const auto &r = target->bounds;
            reclaimOutline->setPosition(r.x - 1, r.y - 1);
            reclaimOutline->setSize(r.width + 2, r.height + 2);
            RoundedRectStyle ring;
            ring.radius = {3, 3, 3, 3};
            ring.border =
                withAlpha(themeForegroundColor(target->reclaimable ? "tertiary" : "error"), .95f);
            ring.borderWidth = 1.5f;
            reclaimOutline->setStyle(ring);
        }
        if (std::exchange(reclaimCue, cue) != cue && climb())
            updateHud();
    }
    void refreshReclaim() {
        const auto at = reclaimTarget();
        const auto target = at ? climb()->scaffoldAt(*at) : std::nullopt;
        showReclaim(target, !target               ? ReclaimCue::Aiming
                            : target->reclaimable ? ReclaimCue::Ready
                                                  : ReclaimCue::Occupied);
    }
    void reclaimInput(Builder source, bool down) {
        auto *run = climb();
        if (down) {
            if (builder == Builder::None && reclaimer == Builder::None &&
                run->scene().state == games::RunState::Playing) {
                reclaimer = source;
                reclaimUntil = -1;
                refreshReclaim();
            }
            return;
        }
        if (reclaimer != source)
            return;
        const auto at = reclaimTarget();
        reclaimer = Builder::None;
        const auto result = at ? run->reclaimScaffold(*at) : games::ReclaimResult::Missing;
        reclaimUntil = last + reclaimHold;
        showReclaim({}, result == games::ReclaimResult::Recovered ? ReclaimCue::Recovered
                        : result == games::ReclaimResult::InUse   ? ReclaimCue::Occupied
                                                                  : ReclaimCue::Missing);
        if (result == games::ReclaimResult::Recovered)
            drawRun(last, false, quietMotion);
    }
    std::string_view reclaimCaption(bool compact) const {
        constexpr std::array full{"",
                                  "Aim at scaffold",
                                  "Release to reclaim",
                                  "Step off first",
                                  "No scaffold in reach",
                                  "Scaffold reclaimed"};
        constexpr std::array shortLabels{
            "", "Aim at beam", "Release X/LB", "Step off first", "No scaffold", "Reclaimed"};
        return (compact ? shortLabels : full)[std::size_t(reclaimCue)];
    }
    void updateRecap(const games::ClimbProgress &progress) {
        const auto earnedMedals = [](bool jetpack, bool scaffold) {
            if (jetpack && scaffold)
                return "No jetpack · No scaffold";
            return jetpack ? "No jetpack" : scaffold ? "No scaffold" : "";
        };
        recap.time = climbTime(progress.elapsedSeconds, true);
        recap.best = !progress.ranked       ? "Course changed"
                     : progress.newBest     ? "New best"
                     : progress.bestSeconds ? "PB " + climbTime(*progress.bestSeconds, true)
                                            : "";
        recap.earned = earnedMedals(progress.noThrustMedal, progress.noScaffoldMedal);
        recap.count = unsigned(progress.noThrustMedal) + unsigned(progress.noScaffoldMedal);
        std::string details = "Clear " + recap.time;
        if (progress.ranked && progress.bestSeconds)
            details += "\nSame-course best " + climbTime(*progress.bestSeconds, true);
        else if (!progress.ranked)
            details += "\nCourse changed · reset to compare";
        if (!recap.earned.empty())
            details += "\nEarned: " + recap.earned;
        const std::string_view unlocked =
            earnedMedals(progress.bestNoThrustMedal, progress.bestNoScaffoldMedal);
        if (!unlocked.empty() && unlocked != recap.earned) {
            details += "\nCourse medals: ";
            details += unlocked;
        }
        resultArea->setTooltip(std::move(details));
    }
    void layoutRecap(Renderer &renderer, float x, float width, float height, float ui) {
        resultArea->setPosition(x * ui, 0);
        resultArea->setSize(width * ui, height * ui);
        using enum GameInk;
        resultBack->arrange(renderer, scaleBounds(LayoutRect{0, 1, width, height - 2}, ui));
        gameLabel(*clearTime, GameSkin::FuseClimb, 14 * ui, Accent);
        gameLabel(*bestTime, GameSkin::FuseClimb, 12 * ui, Muted);
        gameLabel(*medals, GameSkin::FuseClimb, 12 * ui);
        gameLabel(*medalCount, GameSkin::FuseClimb, 10 * ui, Accent);
        const auto place = [&](Label *label, float left, float y, float room) {
            label->setMaxWidth(room * ui);
            label->arrange(renderer, scaleBounds(LayoutRect{left, y, room, 16}, ui));
        };
        const auto measure = [&](const Label &label, std::string_view text) {
            return std::ceil(
                       renderer.measureText(text, label.fontSize(), label.font(), 0, 1).width /
                       ui) +
                   1;
        };
        const auto heading = "Clear " + recap.time;
        constexpr float gap = 8, pad = 5;
        width = std::max(1.f, width - 2 * pad);
        const float head = measure(*clearTime, heading);
        const float best = recap.best.empty() ? 0 : measure(*bestTime, recap.best) + gap;
        const float earned = recap.earned.empty() ? 0 : measure(*medals, recap.earned) + gap;
        if (head + best + earned <= width) {
            const float top = (height - 16) * .5f;
            clearTime->setText(heading);
            bestTime->setText(recap.best);
            medals->setText(recap.earned);
            place(clearTime, pad, top, head);
            bestTime->setVisible(best > 0);
            if (best > 0)
                place(bestTime, pad + head + gap, top, best - gap);
            medals->setVisible(earned > 0);
            if (earned > 0)
                place(medals, pad + head + best + gap, top, earned - gap);
            medalMark->setVisible(false);
            medalCount->setVisible(false);
            return;
        }
        const float top = std::max(0.f, (height - 29) * .5f);
        clearTime->setFontSize(12 * ui);
        clearTime->setText(measure(*clearTime, heading) <= width ? heading : recap.time);
        place(clearTime, pad, top, width);
        const float badge = recap.count && width >= 50 ? 25 : 0;
        bestTime->setFontSize(10 * ui);
        bestTime->setText(recap.best);
        bestTime->setVisible(!recap.best.empty());
        place(bestTime, pad, top + 14, width - badge);
        medals->setVisible(false);
        medalMark->setVisible(badge != 0);
        medalCount->setVisible(badge != 0);
        if (badge > 0) {
            medalMark->arrange(renderer, scaleBounds(LayoutRect{pad + width - badge + 2,
                                                                top + 15, 12, 12}, ui));
            medalCount->setText(std::to_string(recap.count));
            place(medalCount, pad + width - 9, top + 14, 9);
        }
    }
    void paintMeter(std::size_t index) {
        using A = FurnaceArtNode;
        constexpr std::array icons{A::Fuel, A::ScrapCore, A::Shield};
        constexpr std::array fuel{games::FuseClimb::fuelCapacity};
        constexpr std::array scrap{16, 32, 32, games::FuseClimb::scrapCapacity - 80};
        constexpr std::array shield{1, 1, 1};
        static_assert(shield.size() == games::FuseClimb::shieldCapacity);
        const std::span<const int> bins = index == 0   ? std::span<const int>(fuel)
                                          : index == 1 ? std::span<const int>(scrap)
                                                       : std::span<const int>(shield);
        const auto &meter = meters[index];
        auto &frame = meter.art->frame();
        frame.clear();
        const auto width = meter.art->width();
        if (width <= 0)
            return;
        const float h = meter.art->height();
        const float icon = compactMeters ? std::min(14.f, width) : 18.f;
        const float trackX = compactMeters ? 0.f : icon + 4.f;
        const float trackY = compactMeters ? h - 6.f : std::floor((h - 8.f) * .5f);
        const float trackH = compactMeters ? 6.f : 8.f;
        const float gap = compactMeters ? 1.f : 2.f;
        const float part = (width - trackX - gap * (bins.size() - 1)) / bins.size();
        frame.push_back({icons[index],
                         {compactMeters ? (width - icon) * .5f : 0.f,
                          compactMeters ? (trackY - icon) * .5f : (h - icon) * .5f, icon, icon},
                         false,
                         index == 2 && meter.value == 0 ? .55f : 1.f});
        const auto ink =
            index == 0
                ? (meter.value <= games::FuseClimb::fuelCapacity / 6 ? A::FuelLow : A::FuelInk)
            : index == 1 ? A::ScrapInk
                         : A::ShieldInk;
        int resource = meter.value;
        for (std::size_t n = 0; n < bins.size(); ++n) {
            const float x = trackX + n * (part + gap);
            frame.push_back({A::MeterTrack, {x, trackY, part, trackH}});
            const float fraction = float(std::clamp(resource, 0, bins[n])) / bins[n];
            if (fraction > 0 && part > 2)
                frame.push_back({ink, {x + 1, trackY + 1, (part - 2) * fraction, trackH - 2}});
            resource -= bins[n];
        }
        meter.art->markPaintDirty();
    }
    void updateHud() {
        if (auto *run = climb()) {
            const auto scene = run->scene();
            const bool low = std::ranges::any_of(scene.feedback, [](const auto &feedback) {
                return feedback.kind == games::FeedbackKind::ArmorDry;
            });
            const auto reward =
                std::ranges::find(std::views::reverse(scene.feedback), games::FeedbackKind::Reward,
                                  &games::Feedback::kind);
            const auto perk =
                reward == scene.feedback.rend() ? games::SupportKind::None : reward->supportKind;
            const std::array values{scene.fuel, scene.scrap, scene.shields};
            for (std::size_t i = 0; i < meters.size(); ++i)
                if (std::exchange(meters[i].value, values[i]) != values[i])
                    paintMeter(i);
            const bool won = scene.state == games::RunState::Won;
            const int second = scene.state == games::RunState::Playing && scene.progress.started
                                   ? static_cast<int>(scene.progress.elapsedSeconds)
                                   : -1;
            const int previousSecond = std::exchange(clockSecond, second);
            if (previousSecond != second) {
                clock->setText(second < 0 ? "" : climbTime(second, false));
                if (previousSecond < 0 || second < 0)
                    node.markLayoutDirty();
            }
            if (hudState == scene.state && hudArmorDry == low && hudArrivals == arrivalCount &&
                hudReward == perk && hudReclaimCue == reclaimCue)
                return;
            if (hudState != scene.state || hudReclaimCue != reclaimCue)
                node.markLayoutDirty();
            if (won && hudState != scene.state)
                updateRecap(scene.progress);
            resultArea->setVisible(won);
            hudReclaimCue = reclaimCue;
            hudState = scene.state;
            hudArmorDry = low;
            if (std::exchange(hudArrivals, arrivalCount) != arrivalCount)
                node.markLayoutDirty();
            hudReward = perk;
            receiptArea->setVisible(!won && reclaimCue == ReclaimCue::None && arrivalCount != 0);
            if (arrivalCount)
                receipt->setText(arrivalCount > 1 ? "New messages " + std::to_string(arrivalCount)
                                                  : "New message");
            status->setText(
                scene.state == games::RunState::Dead   ? "Restarting…"
                : reclaimCue != ReclaimCue::None       ? reclaimCaption(false)
                : low                                  ? "Not enough fuel for armor"
                : perk == games::SupportKind::Clock    ? "Clock: fuel restored"
                : perk == games::SupportKind::Quote    ? "Quote: scrap recovered"
                : perk == games::SupportKind::Reaction ? "Reaction: boosted jump"
                : showPadHints ? "Y build · LB reclaim · R-stick aim · A jump · X bolt · RT jetpack"
                               : "B build · X reclaim · Space jump · F bolt · E jetpack");
        } else if (tank()) {
            if (!tankHint.empty()) {
                status->setText(tankHint);
                return;
            }
            switch (tankTool) {
            case TankTool::Pump:
                status->setText(showPadHints ? "A place · ↑ start/pause · ↓ reverse"
                                             : "Click to place · P start/pause · V reverse");
                break;
            case TankTool::Probe:
                status->setText("Hold click, Space, or A to inspect");
                break;
            case TankTool::Aerator:
                status->setText("Place or toggle · right click removes");
                break;
            case TankTool::Dye:
                status->setText("Brush in water · right drag removes dye only");
                break;
            default:
                status->setText(showPadHints
                                    ? "Stick aim · A use · X move · Y category · LB/RB tools"
                                    : "Click or drag · right drag erases · [ / ] tools");
                break;
            }
        }
    }
    void controls(double now, double dt) {
        padMove = 0;
        const bool connected = pad.update(now);
        if (showPadHints != connected) {
            showPadHints = connected;
            hudState.reset();
            updateHud();
        }
        if (!connected) {
            if (tankInput == TankInput::Pad) {
                cancelTankInput();
                paintTank();
            }
            if (builder == Builder::Pad)
                builder = Builder::None;
            if (reclaimer == Builder::Pad) {
                reclaimer = Builder::None;
                showReclaim({}, ReclaimCue::None);
            }
            padAim.reset();
            padReady = false;
            if (std::exchange(padThrust, false))
                thrust();
            if (tank() && cursorOwner == CursorOwner::Pad)
                tankCursor(CursorOwner::Pointer, aim);
            return;
        }
        if (pad.button(SDL_GAMEPAD_BUTTON_EAST) && !climb() && !jump()) {
            node.pause(true);
            return;
        }
        const bool action = pad.button(SDL_GAMEPAD_BUTTON_SOUTH);
        const bool tool = pad.button(SDL_GAMEPAD_BUTTON_WEST);
        float x = pad.axis(SDL_GAMEPAD_AXIS_LEFTX);
        if (pad.held(SDL_GAMEPAD_BUTTON_DPAD_LEFT))
            x = -1;
        if (pad.held(SDL_GAMEPAD_BUTTON_DPAD_RIGHT))
            x = 1;
        if (auto *game = breakout()) {
            const auto paddle = game->scene().paddle;
            const float paddleCenter = paddle.x + paddle.width * .5f;
            const bool previous = pad.button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
            const bool next = pad.button(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
            if (previous != next)
                chooseBall(games::BallKind((std::size_t(session->ball) + (previous ? 2 : 1)) %
                                           breakoutNames.size()));
            const float rx = pad.axis(SDL_GAMEPAD_AXIS_RIGHTX);
            const float ry = pad.axis(SDL_GAMEPAD_AXIS_RIGHTY);
            if (x != 0 && !mouseServe)
                moveBreakoutPaddle(paddleCenter + x * float(dt) * 460);
            if (rx != 0 || ry != 0) {
                const auto b = game->scene().paddle;
                const float reach = std::min(session->scenery.worldHeight() * .45f, 160.f);
                setBreakoutAim({b.x + b.width * .5f + rx * reach, b.y - reach * (1.f - ry * .5f)});
            } else if (x != 0 && !mouseServe) {
                keyboardBreakoutAim();
            }
            if (action)
                serveBreakout();
            if (pad.button(SDL_GAMEPAD_BUTTON_NORTH))
                spawnBreakoutAsteroids();
            if (pad.button(SDL_GAMEPAD_BUTTON_START))
                resetBreakout();
        } else if (auto *course = jump()) {
            if (pad.button(SDL_GAMEPAD_BUTTON_BACK)) {
                node.pause(true);
                return;
            }
            padReady |= x == 0;
            padMove = padReady ? x : 0;
            if (action)
                course->game.fire();
            const bool shoulder = pad.button(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
            if (tool || shoulder)
                course->game.boost();
            if (pad.button(SDL_GAMEPAD_BUTTON_START))
                resetJump();
        } else if (auto *run = climb()) {
            const bool trigger = pad.axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > .15f;
            padReady |= !trigger && x == 0;
            padMove = padReady ? x : 0;
            if (const bool next = padReady && trigger; std::exchange(padThrust, next) != next)
                thrust();
            if (action) {
                if (run->scene().state == games::RunState::Playing)
                    run->jump();
                else
                    resetRun();
            }
            if (tool)
                shootAbove();
            const games::Point direction{pad.axis(SDL_GAMEPAD_AXIS_RIGHTX),
                                         pad.axis(SDL_GAMEPAD_AXIS_RIGHTY)};
            if (direction.x != 0 || direction.y != 0)
                padAim = direction;
            if (pad.button(SDL_GAMEPAD_BUTTON_NORTH))
                buildInput(Builder::Pad, true);
            if (!pad.held(SDL_GAMEPAD_BUTTON_NORTH))
                buildInput(Builder::Pad, false);
            if (pad.button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))
                reclaimInput(Builder::Pad, true);
            if (!pad.held(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))
                reclaimInput(Builder::Pad, false);
        } else if (tank()) {
            const float y = pad.axis(SDL_GAMEPAD_AXIS_LEFTY);
            if ((x != 0 || y != 0 || action) &&
                (tankInput == TankInput::None || tankInput == TankInput::Pad)) {
                padPoint =
                    boundAim({padPoint.x + float(dt) * 245 * x, padPoint.y + float(dt) * 245 * y});
                tankCursor(CursorOwner::Pad, padPoint);
            }
            if (pad.button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))
                stepTankTool(false);
            if (pad.button(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER))
                stepTankTool(true);
            if (tool)
                chooseTank(TankTool::Move);
            if (pad.button(SDL_GAMEPAD_BUTTON_NORTH))
                chooseTank(lastTools[(std::size_t(tankGroup) + 1) % tankCategories.size()]);
            if (pad.button(SDL_GAMEPAD_BUTTON_START))
                useTankAction(TankAction::Freeze);
            if (pad.button(SDL_GAMEPAD_BUTTON_BACK))
                useTankAction(TankAction::Step);
            const bool pumpPower = pad.button(SDL_GAMEPAD_BUTTON_DPAD_UP);
            const bool pumpReverse = pad.button(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
            const bool pumpFilter = pad.button(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
            if (tankGroup == TankGroup::Flow) {
                if (pumpPower)
                    usePump(PumpAction::Power);
                if (pumpReverse)
                    usePump(PumpAction::Reverse);
                if (pumpFilter)
                    usePump(PumpAction::Filter);
            }
            if (action)
                aquariumButton(TankInput::Pad, padPoint, true);
            else if (!pad.held(SDL_GAMEPAD_BUTTON_SOUTH))
                aquariumButton(TankInput::Pad, padPoint, false);
        }
    }
    static void clearChildren(Node &target) {
        while (!target.children().empty())
            target.removeChild(target.children().back().get());
    }
    void clearScenery() {
        ink.clear();
        liveGroups.clear();
        avatarNodes.clear();
        fixtureNodes.clear();
        fixturePaint.clear();
        breakoutPlates.clear();
        breakoutAvatars.clear();
        breakoutDamage.clear();
        pendingAvatars.clear();
        pendingPreviews.clear();
        pendingActionMarks.clear();
        clearChildren(*sceneryPlates);
        clearChildren(*scenery);
    }
    Node *paintScenery(const FurnaceSnapshot &snapshot) {
        auto *group = scenery->addChild(std::make_unique<Node>());
        for (const auto &plate : snapshot.plates) {
            auto rect = std::make_unique<RectNode>();
            rect->setPosition(plate.bounds.x, plate.bounds.y);
            rect->setSize(plate.bounds.width, plate.bounds.height);
            rect->setStyle(plate.style);
            auto *backing = (tank() ? sceneryPlates : group)->addChild(std::move(rect));
            Node *picture = nullptr;
            if (plate.preview) {
                const auto &spec = *plate.preview;
                auto image = std::make_unique<Image>();
                image->setPosition(spec.bounds.x, spec.bounds.y);
                image->setSize(spec.bounds.width, spec.bounds.height);
                image->setFit(spec.cover ? ImageFit::Cover : ImageFit::Contain);
                image->setRadius(spec.radius);
                image->setHitTestVisible(false);
                pendingPreviews.emplace_back(image.get(), &spec);
                picture = group->addChild(std::move(image));
            }
            if (tank())
                fixtureNodes.push_back({backing, picture});
            else if (breakout())
                breakoutPlates.push_back({backing, picture});
        }
        for (const auto &spec : snapshot.avatars) {
            auto *avatar = group->addChild(std::make_unique<Node>());
            avatar->setPosition(spec.bounds.x, spec.bounds.y);
            auto plate = std::make_unique<RectNode>();
            plate->setSize(spec.bounds.width, spec.bounds.height);
            plate->setStyle(spec.backing);
            avatar->addChild(std::move(plate));
            if (spec.initials) {
                auto initials = gameInk(*spec.initials);
                initials->setPosition(spec.initials->origin.x - spec.bounds.x,
                                      spec.initials->origin.y - spec.bounds.y);
                avatar->addChild(std::move(initials));
            } else {
                auto image = std::make_unique<Image>();
                image->setSize(spec.bounds.width, spec.bounds.height);
                image->setRadius(spec.radius);
                if (spec.borderWidth > 0)
                    image->setBorder(spec.border, spec.borderWidth);
                pendingAvatars.push_back({image.get(), &spec});
                avatar->addChild(std::move(image));
            }
            if (tank())
                fixtureNodes.push_back({avatar, nullptr});
            else if (breakout())
                breakoutAvatars.push_back(avatar);
            else
                avatarNodes.emplace(spec.id, avatar);
        }
        for (const auto &mark : snapshot.marks) {
            auto *parent = group;
            auto bounds = mark.bounds;
            if (mark.clip) {
                parent = group->addChild(std::make_unique<Node>());
                parent->setPosition(mark.clip->x, mark.clip->y);
                parent->setSize(mark.clip->width, mark.clip->height);
                parent->setClipChildren(true);
                bounds.x -= mark.clip->x;
                bounds.y -= mark.clip->y;
            }
            Node *paint = nullptr;
            switch (mark.kind) {
            case FurnaceMark::Kind::Stroke: {
                auto rect = std::make_unique<RectNode>();
                rect->setStyle(mark.style);
                paint = parent->addChild(std::move(rect));
                break;
            }
            case FurnaceMark::Kind::Friend: {
                auto glyph = std::make_unique<Glyph>();
                glyph->setGlyph("star");
                glyph->setGlyphSize(bounds.width);
                glyph->setColor(mark.style.fill);
                paint = parent->addChild(std::move(glyph));
                break;
            }
            case FurnaceMark::Kind::Action: {
                auto image = std::make_unique<Image>();
                image->setTint(mark.style.fill);
                pendingActionMarks.push_back(image.get());
                paint = parent->addChild(std::move(image));
                break;
            }
            }
            paint->setPosition(bounds.x, bounds.y);
            paint->setSize(bounds.width, bounds.height);
            paint->setTransformOrigin(mark.pivot.x, mark.pivot.y);
            paint->setRotation(mark.angle);
            paint->setHitTestVisible(false);
        }
        for (const auto &spec : snapshot.runs) {
            const auto clip = spec.clip.value_or(
                LayoutRect{0, 0, session->scenery.width, session->scenery.height});
            auto holder = std::make_unique<Node>();
            holder->setClipChildren(true);
            holder->setPosition(clip.x, clip.y);
            holder->setSize(clip.width, clip.height);
            auto text = gameInk(spec);
            text->setPosition(spec.origin.x - clip.x, spec.origin.y - clip.y);
            auto &run = ink.emplace_back();
            run.spec = &spec;
            run.whole = static_cast<TextNode *>(holder->addChild(std::move(text)));
            run.holder = group->addChild(std::move(holder));
            if (tank())
                fixtureNodes.push_back({run.holder, nullptr});
        }
        return group;
    }
    void bindScene() {
        clearScenery();
        jumpView->attach(jump(), session->scenery.scale, session->mapping);
        if (jump())
            return;
        ink.reserve(session->runCount);
        paintScenery(session->scenery);
        if (tank()) {
            fixturePaint.resize(fixtureNodes.size(), ~0u);
            art->frame().clear();
            art->markPaintDirty();
        }
        for (const auto &row : session->live)
            liveGroups.push_back(paintScenery(row.scenery));
        damage = 0;
        if (breakout())
            breakoutDamage.resize(session->breakoutLayout.pieces.size());
    }
    void paintBreakoutDamage(const games::BreakoutScene &scene) {
        using Part = BreakoutPiece::Part;
        bool changed = false;
        for (const auto &element : scene.elements) {
            const auto i = element.id - 1;
            const bool broken = element.health <= 0;
            if (breakoutDamage[i] != broken) {
                breakoutDamage[i] = broken;
                changed = true;
            }
        }
        if (!changed)
            return;
        for (auto &run : ink)
            run.holes.clear();
        for (const auto &element : scene.elements) {
            if (element.health > 0)
                continue;
            const auto &piece = session->breakoutLayout.pieces[element.id - 1];
            if (piece.part == Part::Word) {
                auto &run = ink[piece.index];
                const auto b = scaleBounds(element.bounds, session->scenery.scale.chat);
                run.holes.emplace_back(b.x, b.x + b.width);
            }
        }
        paintHoles();
        const auto plates = std::span(session->scenery.plates);
        const auto setPlate = [&](std::size_t index, bool intact) {
            for (auto *node : breakoutPlates[index])
                if (node)
                    node->setVisible(intact);
        };
        for (std::size_t i = 0; i < breakoutDamage.size(); ++i) {
            const auto &piece = session->breakoutLayout.pieces[i];
            const bool intact = !breakoutDamage[i];
            switch (piece.part) {
            case Part::Word:
                break;
            case Part::Run:
                ink[piece.index].holder->setVisible(intact);
                break;
            case Part::Plate:
                setPlate(piece.index, intact);
                break;
            case Part::Avatar:
                breakoutAvatars[piece.index]->setVisible(intact);
                break;
            }
        }
        for (std::size_t i = 0; i < plates.size(); ++i)
            if (plates[i].parent)
                setPlate(i, breakoutPlates[*plates[i].parent][0]->visible());
        for (auto &run : ink)
            if (run.spec->plate)
                run.holder->setVisible(breakoutPlates[*run.spec->plate][0]->visible());
    }
    void paintDamage(const games::ClimbScene &scene) {
        const auto &wordRuns = session->scenery.wordRuns;
        for (std::size_t i = 0; i < liveGroups.size(); ++i) {
            const auto &row = session->live[i];
            const auto &first = scene.terrain[row.firstCell];
            liveGroups[i]->setPosition(0, (first.bounds.y - row.anchorY) *
                                              session->scenery.scale.chat);
            liveGroups[i]->setOpacity(first.moving ? .77f : 1.f);
        }
        const auto mapped = [&](const games::TerrainCell &cell) {
            return cell.word < wordRuns.size() && wordRuns[cell.word] < ink.size();
        };
        std::size_t revision = 1;
        for (const auto &cell : scene.terrain)
            if (!cell.solid && mapped(cell))
                revision = revision * 65599 + cell.word * 97 + cell.grapheme + 1;
        if (damage == revision)
            return;
        damage = revision;
        for (auto &run : ink)
            run.holes.clear();
        for (const auto &cell : scene.terrain)
            if (!cell.solid && mapped(cell)) {
                const auto b = scaleBounds(cell.bounds, session->scenery.scale.chat);
                ink[wordRuns[cell.word]].holes.emplace_back(b.x, b.x + b.width);
            }
        paintHoles();
    }
    void paintHoles() {
        for (auto &run : ink) {
            const auto &spec = *run.spec;
            const float width = run.holder->width(), height = run.holder->height();
            const float x = spec.origin.x - run.holder->x(), y = spec.origin.y - run.holder->y();
            std::ranges::sort(run.holes);
            std::size_t count = 0;
            for (const auto &[left, right] : run.holes) {
                const float first = std::clamp(left - run.holder->x(), 0.f, width);
                const float end = std::clamp(right - run.holder->x(), 0.f, width);
                if (end <= first)
                    continue;
                if (count && first <= run.holes[count - 1].second + .05f)
                    run.holes[count - 1].second = std::max(run.holes[count - 1].second, end);
                else
                    run.holes[count++] = {first, end};
            }
            run.holes.resize(count);
            run.whole->setVisible(count < 2);
            run.whole->setPaintExclusion(
                count == 1
                    ? std::optional{LayoutRect{run.holes[0].first - x, -y,
                                               run.holes[0].second - run.holes[0].first, height}}
                    : std::nullopt);
            std::size_t used = 0;
            if (count > 1) {
                float start = 0;
                const auto slice = [&](float end) {
                    if (end <= start)
                        return;
                    if (used == run.slices.size()) {
                        auto clip = std::make_unique<Node>();
                        clip->setClipChildren(true);
                        clip->addChild(gameInk(spec));
                        run.slices.push_back(run.holder->addChild(std::move(clip)));
                    }
                    auto *node = run.slices[used++];
                    node->setPosition(start, 0);
                    node->setSize(end - start, height);
                    node->children().front()->setPosition(x - start, y);
                    node->setVisible(true);
                };
                for (const auto &[first, end] : run.holes) {
                    slice(first);
                    start = end;
                }
                slice(width);
            }
            for (; used < run.slices.size(); ++used)
                run.slices[used]->setVisible(false);
        }
    }
    void drawRun(double now, bool force, bool quiet) {
        auto *run = climb();
        if (!run)
            return;
        const auto scene = run->scene();
        if (scene.grounded && !wasGrounded)
            landed = now;
        wasGrounded = scene.grounded;
        if (scene.velocity.x != 0)
            facingLeft = scene.velocity.x < 0;
        if (scene.state == games::RunState::Dead && dead < 0)
            dead = now;
        if (scene.state != games::RunState::Dead)
            dead = -1;
        auto &frame = art->frame();
        frame.clear();
        using A = FurnaceArtNode;
        const auto sprite = [&](A::Art kind, games::Rect bounds, bool flip = false,
                                float alpha = 1.f) {
            frame.push_back({kind, gameRect(bounds), flip, alpha});
        };
        sprite(A::Exit, scene.goal);
        sprite(A::Launch, {session->scenery.worldWidth() * .5f - 10,
                           session->scenery.worldHeight() - 8, 20, 8});
        const auto scaffold = [&](games::Rect r, float alpha) {
            const float cap = std::min(8.f, r.width * .5f);
            sprite(A::ScaffoldBeam, {r.x + cap, r.y + 1, r.width - 2 * cap, 2}, false, alpha);
            sprite(A::ScaffoldJoint, {r.x, r.y, cap, r.height}, false, alpha);
            sprite(A::ScaffoldJoint, {r.x + r.width - cap, r.y, cap, r.height}, true, alpha);
        };
        for (auto cell = scene.terrain.rbegin(); cell != scene.terrain.rend() && cell->scaffold;
             ++cell)
            scaffold(cell->bounds, 1);
        if (builder != Builder::None)
            if (auto seat = run->scaffoldPreview(buildTarget()))
                scaffold(*seat, .55f);
        const auto pickupArt = [](games::PickupKind kind) {
            switch (kind) {
            case games::PickupKind::Jump:
                return A::Spring;
            case games::PickupKind::Shield:
                return A::Shield;
            case games::PickupKind::FuelCore:
                return A::FuelCore;
            case games::PickupKind::ShieldCore:
                return A::ShieldCore;
            case games::PickupKind::ScrapCore:
                return A::ScrapCore;
            case games::PickupKind::Fuel:
                return A::Fuel;
            }
            return A::Fuel;
        };
        for (const auto &pickup : scene.pickups)
            sprite(pickupArt(pickup.kind), pickup.bounds);
        for (const auto &hazard : scene.hazards)
            sprite(hazard.kind == games::HazardKind::Bomb ? A::Fuse
                   : hazard.phase > .5f                   ? A::FlyingMite
                                                          : A::GroundMite,
                   hazard.bounds);
        for (const auto &shot : scene.projectiles)
            sprite(A::Chip, {shot.position.x - 2, shot.position.y - 2, 5, 4});
        for (const auto &avatar : scene.avatars) {
            if (!avatar.health || avatar.moving || (avatar.health == 3 && avatar.flash <= 0))
                continue;
            const auto &b = avatar.bounds;
            const float y = b.y + b.height - 3;
            const float w = (b.width - 4) / 3;
            sprite(A::HealthBack, {b.x + 1, y - 1, b.width - 2, 4});
            for (int i = 0; i < avatar.health; ++i)
                sprite(avatar.flash > 0 && !quiet ? A::Chip : A::HealthInk,
                       {b.x + 2 + i * w, y, w - 1, 2});
        }
        if (!quiet)
            for (const auto &spark : scene.feedback) {
                using K = games::FeedbackKind;
                const auto at = spark.position;
                const float alpha = std::clamp(1.f - spark.age * 3.f, 0.f, 1.f);
                if (spark.kind == K::Landing)
                    sprite(A::ContactTick, {at.x - 4, at.y, 8, 4}, false, alpha);
                else if (spark.kind == K::Reward) {
                    const auto kind = spark.supportKind == games::SupportKind::Clock ? A::Fuel
                                      : spark.supportKind == games::SupportKind::Quote
                                          ? A::ScaffoldJoint
                                          : A::Spring;
                    sprite(kind, {at.x + 7, at.y - 7 - 14 * spark.age, 8, 8}, false, alpha);
                } else if (spark.kind == K::Spark)
                    sprite(A::Chip, {at.x - 1, at.y - 1, 2, 2}, false, alpha);
                else
                    sprite(A::ImpactBurst, {at.x - 5, at.y - 5, 10, 10}, false, alpha);
            }
        if (arrivalCount && now >= arrivalUntil) {
            arrivalCount = 0;
            arrivalFlight.reset();
        }
        if (!quiet && arrivalFlight) {
            auto &flight = *arrivalFlight;
            const auto &row = session->live[flight.seat];
            const auto &first = scene.terrain[row.firstCell];
            if (!first.moving && !flight.docked)
                flight.docked = now;
            const auto &stage = session->scenery;
            const float age = float(now - flight.started);
            const float tail = float(arrivalUntil - now);
            const float alpha = std::clamp(std::min(tail, .95f - age) * 4.f, 0.f, 1.f);
            const float top = row.seat.y + first.bounds.y - row.anchorY;
            const float bottom = top + row.seat.height;
            const float left = std::max(0.f, row.seat.x);
            const float right = std::min(stage.worldWidth(), row.seat.x + row.seat.width);
            const bool flip = left < 17 && stage.worldWidth() - right >= 17;
            const float edge = flip ? right : left;
            if (alpha > 0) {
                if (left >= 17 || flip) {
                    const float x = flip ? edge + 1 : edge - 17;
                    const float y =
                        std::clamp((top + bottom) * .5f - 12, 0.f, stage.worldHeight() - 24);
                    sprite(A::LiveArrival, {x, y, 16, 24}, flip, alpha);
                    sprite(A::ArrivalScan, {flip ? edge + 1 : edge - 3, top, 2, row.seat.height},
                           false, .8f * alpha);
                }
                const float y = top >= 5 ? top - 4 : bottom + 2;
                const float length = std::min(right - left, 240.f);
                if (length >= 14 && y <= stage.worldHeight() - 4) {
                    const float x = flip ? right - length : left;
                    const float along = std::clamp(age / .56f, 0.f, 1.f);
                    const float sweep = std::min(42.f, length * .56f);
                    const float leading = flip ? 1 - along : along;
                    sprite(A::ArrivalScan, {x, y + 1, length, 1}, false, .45f * alpha);
                    sprite(A::ArrivalScan, {x, y, 8, 3}, false, .85f * alpha);
                    sprite(A::ArrivalScan, {x + length - 8, y, 8, 3}, false, .85f * alpha);
                    sprite(A::ArrivalScan, {x + leading * (length - sweep), y, sweep, 3}, false,
                           alpha);
                    sprite(A::ArrivalSpark,
                           {x + leading * (length - sweep) + (flip ? 0 : sweep - 8), y, 8, 3},
                           false, alpha);
                    if (flight.docked) {
                        const float impact = float(now - *flight.docked) / .30f;
                        if (impact < 1) {
                            const float strike = flip ? x + length - 5 : x + 5;
                            const float rise = top >= 12 ? -1.f : 1.f;
                            const float scale = 1 - impact;
                            sprite(A::ImpactBurst,
                                   {strike - 7, y + rise * (7 + 7 * impact) - 5, 14, 14}, false,
                                   scale);
                            sprite(
                                A::ArrivalSpark,
                                {strike + (flip ? -1 : 1) * (8 + 18 * impact), y + rise * 7, 3, 3},
                                false, scale);
                        }
                    }
                }
            }
        }
        const auto suit = scene.state == games::RunState::Dead ? A::Death
                          : !scene.grounded                    ? A::Jump
                          : landed >= 0 && now - landed < .09  ? A::Land
                          : std::abs(scene.velocity.x) > 1 ? (int(now * 8) & 1 ? A::RunA : A::RunB)
                                                           : A::Idle;
        const float height = std::max(22.f, scene.player.height);
        const float width = height * 16 / 18;
        const float x = scene.player.x + (scene.player.width - width) * .5f;
        const float y = scene.player.y + scene.player.height - height;
        if (scene.thrusting) {
            const float pixel = height / 18;
            const float nozzle = x + (facingLeft ? 13.8f : 2.2f) * pixel;
            const float length = quiet ? 8.f : (int(now * 14) % 2 ? 11.f : 12.f);
            sprite(A::JetFlame, {nozzle - 4 * pixel, y + 12 * pixel, 8 * pixel, length * pixel},
                   facingLeft);
        }
        sprite(suit, {x, y, width, height}, facingLeft);
        art->markPaintDirty();
        paintDamage(scene);
        for (const auto &state : scene.avatars)
            if (auto it = avatarNodes.find(state.id); it != avatarNodes.end())
                it->second->setVisible(state.health > 0);
        if (force)
            hudState.reset();
        updateHud();
    }
};

FurnaceSurface::FurnaceSurface(std::function<void(bool)> leave)
    : impl_(std::make_unique<Impl>(*this, std::move(leave))) {}
FurnaceSurface::~FurnaceSurface() { impl_->releaseInput(); }
void FurnaceSurface::open(FurnaceSessions &bank, const Model &model, const Buffer &buffer,
                          FurnaceGame mode, FurnaceSnapshot shot, Node *hudHost,
                          Renderer *renderer) {
    pause();
    bank.validate(model);
    auto &v = *impl_;
    v.session = bank.impl_->acquire(buffer, mode, std::move(shot), renderer);
    for (const auto &entry : bank.impl_->entries)
        if (entry != v.session && entry->buffer == buffer.id)
            entry->armed = false;
    v.session->proxied = usesNetworkProxy(model, buffer.server);
    v.session->armed = mode != FurnaceGame::Aquarium;
    attach(model, hudHost);
}
std::optional<FurnaceGame>
FurnaceSurface::restoreOrRestage(FurnaceSessions &bank, const Model &model, const Buffer &buffer,
                                 std::string_view presentation, FurnaceScale scale, Node *hudHost,
                                 Renderer &renderer) {
    if (impl_->session)
        return {};
    auto &entries = bank.impl_->entries;
    const auto found = std::ranges::find_if(entries, [&](const auto &entry) {
        return entry->armed && entry->valid && entry->buffer == buffer.id;
    });
    if (found == entries.end())
        return {};
    auto &session = **found;
    if (!session.fits(presentation, scale, width(), height()) || !session.inkFits(renderer)) {
        session.valid = session.armed = false;
        return session.game;
    }
    session.used = ++bank.impl_->clock;
    impl_->session = *found;
    attach(model, hudHost);
    return {};
}
void FurnaceSurface::attach(const Model &model, Node *hudHost) {
    auto &v = *impl_;
    const bool fuse = v.climb(), breakout = v.breakout(), aquarium = v.tank(), jump = v.jump();
    Node *destination = !aquarium && hudHost ? hudHost : this;
    if (destination != v.hud->parent())
        destination->addChild(v.hud->parent()->removeChild(v.hud));
    v.opened = v.last = model.now;
    v.suspended = false;
    v.quietMotion = model.settings.reducedMotion;
    v.arrivalCount = 0;
    v.arrivalFlight.reset();
    v.wasGrounded = !fuse || v.climb()->scene().grounded;
    v.pourAt = v.landed = v.dead = -1;
    v.aim = v.keyboardPoint = v.padPoint = {v.session->scenery.worldWidth() * .5f,
                                            v.session->scenery.worldHeight() * .5f};
    v.pumpHud.reset();
    v.frozenHud.reset();
    v.mouseAim.reset();
    v.clockSecond = -1;
    v.clock->setVisible(false);
    v.resultArea->setVisible(false);
    v.bindScene();
    v.pad.open();
    const auto skin = furnaceSkin(v.session->game);
    v.headerBack->setVisible(aquarium);
    v.footerBack->setVisible(!aquarium);
    v.footerBack->setSkin(skin);
    v.statusBack->setSkin(skin);
    v.statusBack->setVisible(false);
    v.clockBack->setVisible(false);
    v.title->setText(aquarium ? "Aquarium Creator ·" : fuse ? "Fuse Climb"
                                                : breakout ? "Blast Breakout"
                                                           : "Fuse Jump");
    v.toolName->setVisible(aquarium);
    v.tankPaint->setVisible(aquarium);
    v.art->setVisible(aquarium || fuse);
    v.clear->setVisible(aquarium);
    v.freezeTank->setVisible(aquarium);
    v.stepTank->setVisible(aquarium);
    v.restart->setVisible(!aquarium);
    const auto uiScale = v.session->scenery.scale.ui;
    for (const auto &child : v.hud->children())
        if (auto *button = dynamic_cast<Button *>(child.get())) {
            button->setControlHeight(27 * uiScale);
            button->setGap(4 * uiScale);
        }
    v.restart->setText(jump ? "Replay" : "Reset");
    styleGameButton(*v.back, skin, 12 * uiScale);
    styleGameButton(*v.restart, skin, 12 * uiScale);
    if (aquarium) {
        styleGameButton(*v.clear, skin, 12 * uiScale);
        furnaceButton(*v.stepTank, skin, 11, uiScale, GameGlyph::Step, 1, 4);
        constexpr std::array pumpGlyphs{GameGlyph::Play, GameGlyph::Spin, GameGlyph::None,
                                        GameGlyph::Link, GameGlyph::Filter};
        for (std::size_t i = 0; i < v.pumpButtons.size(); ++i) {
            styleGameButton(*v.pumpButtons[i], skin, 11 * uiScale, pumpGlyphs[i]);
            v.pumpButtons[i]->setPadding(0);
        }
        styleGameButton(*v.previousTools, GameSkin::Glassfall, 11 * uiScale, GameGlyph::Previous);
        styleGameButton(*v.nextTools, GameSkin::Glassfall, 11 * uiScale, GameGlyph::Next);
        for (std::size_t i = 0; i < v.tankTools.size(); ++i)
            styleGameButton(*v.tankTools[i], i < toolIndex(TankTool::Rock) ? GameSkin::Glassfall
                                                                         : skin,
                            11 * uiScale);
        for (std::size_t i = 0; i < v.categoryTabs.size(); ++i)
            styleGameButton(*v.categoryTabs[i], i == std::size_t(TankGroup::Materials)
                                                   ? GameSkin::Glassfall : skin,
                            11 * uiScale);
    } else if (breakout) {
        for (std::size_t i = 0; i < v.ballButtons.size(); ++i)
            styleGameButton(*v.ballButtons[i], skin, 11 * uiScale, breakoutGlyphs[i]);
    }
    v.restart->setTooltip(jump ? "Replay Fuse Jump (R)" : breakout ? "Restore the Breakout board (R)"
                                                                 : "Restart this Fuse Climb course (R)");
    v.breakoutPaint->setVisible(breakout);
    v.breakoutHud->setVisible(breakout);
    v.asteroidButton->setTooltip("Summon asteroids (M)");
    v.asteroidButton->setVisible(breakout);
    v.breakoutStatus.reset();
    for (auto *ball : v.ballButtons)
        ball->setVisible(breakout);
    v.receiptArea->setVisible(false);
    for (auto &meter : v.meters)
        meter.area->setVisible(fuse);
    for (auto *tab : v.categoryTabs)
        tab->setVisible(aquarium);
    if (aquarium) {
        v.chooseTank(v.tankTool);
        v.paintTank();
    } else {
        for (auto *item : v.tankTools)
            item->setVisible(false);
        v.previousTools->setVisible(false);
        v.nextTools->setVisible(false);
        v.flowPage->setVisible(false);
        for (auto *button : v.pumpButtons)
            button->setVisible(false);
        if (breakout) {
            v.status->setVisible(false);
            v.serveAngle = 0;
            v.keyboardBreakoutAim();
            v.chooseBall(v.session->ball);
            v.drawBreakout();
        } else if (jump) {
            v.status->setVisible(false);
            v.jumpView->sync(v.quietMotion, v.showPadHints);
        } else {
            v.drawRun(model.now, true, model.settings.reducedMotion);
        }
    }
    setVisible(true);
    setExcludeSubtreeFromTabOrder(false);
    markLayoutDirty();
}
void FurnaceSurface::pause(bool restoreComposer) { close(restoreComposer, false); }
void FurnaceSurface::shelve() { close(false, true); }
void FurnaceSurface::close(bool restoreComposer, bool keepArmed) {
    auto &v = *impl_;
    if (!v.session)
        return;
    if (!keepArmed)
        v.session->armed = false;
    v.tooltip->clear();
    if (v.hud->parent() != this)
        addChild(v.hud->parent()->removeChild(v.hud));
    v.tankPaint->setScene(nullptr, 0, false);
    v.breakoutPaint->setScene(nullptr, 0, false);
    v.jumpView->attach(nullptr);
    v.pad.close();
    v.releaseInput();
    v.clearScenery();
    v.session.reset();
    v.wasGrounded = v.showPadHints = false;
    v.tankCursor(Impl::CursorOwner::Pointer, {});
    setVisible(false);
    setExcludeSubtreeFromTabOrder(true);
    v.leave(restoreComposer);
}
void FurnaceSurface::setSuspended(bool suspended) {
    auto &v = *impl_;
    if (!actionGame() || v.suspended == suspended)
        return;
    v.suspended = suspended;
    if (suspended) {
        v.tooltip->clear();
        v.releaseInput();
        v.pad.close();
        v.arrivalCount = 0;
        v.arrivalFlight.reset();
        v.dead = -1;
        if (v.breakout())
            v.updateBreakoutHud();
        else if (v.jump())
            v.jumpView->sync(v.quietMotion, false);
        else
            v.drawRun(v.last, true, v.quietMotion);
    } else {
        v.last = -1;
        v.pad.open();
    }
}
bool FurnaceSurface::playing() const { return impl_->session && impl_->session->valid; }
bool FurnaceSurface::actionGame() const { return playing() && !impl_->tank(); }
bool FurnaceSurface::owns(const Node *target) const {
    while (target) {
        if (target == this || target == impl_->hud)
            return true;
        target = target->parent();
    }
    return false;
}
InputArea *FurnaceSurface::inputArea() const { return impl_->field; }
Node *FurnaceSurface::controls() const { return impl_->hud; }
void FurnaceSurface::noteArrival(double now) {
    auto &v = *impl_;
    if (!climbing() || v.suspended)
        return;
    if (now >= v.arrivalUntil) {
        v.arrivalCount = 0;
        v.arrivalFlight.reset();
    }
    v.arrivalCount = std::min(v.arrivalCount + 1, 99u);
    v.arrivalUntil = now + arrivalHold;
    v.updateHud();
}
bool FurnaceSurface::handleKey(const InputArea::KeyData &key) {
    if (!playing() || key.preedit)
        return false;
    auto &v = *impl_;
    if (key.sym == XKB_KEY_Escape && !key.modifiers) {
        if (key.pressed)
            pause(true);
        return true;
    }
    if (v.suspended || (v.tank() && !v.field->focused()))
        return false;
    const bool jumpShift = v.jump() && !(key.modifiers & ~KeyMod::Shift);
    if (key.pressed && key.modifiers && !jumpShift)
        return false;
    if (v.jump())
        return v.jumpInput(key);
    if (v.tank()) {
        if (key.sym == XKB_KEY_bracketleft || key.sym == XKB_KEY_bracketright) {
            if (key.pressed)
                v.stepTankTool(key.sym == XKB_KEY_bracketright);
            return true;
        }
        if (key.sym >= XKB_KEY_0 && key.sym <= XKB_KEY_9) {
            if (key.pressed)
                v.chooseTank(TankTool(toolIndex(TankTool::Sand) +
                                      (key.sym == XKB_KEY_0 ? 9 : key.sym - XKB_KEY_1)));
            return true;
        }
        if (key.sym == XKB_KEY_m) {
            if (key.pressed)
                v.chooseTank(TankTool::Move);
            return true;
        }
        if (key.sym == XKB_KEY_c) {
            if (key.pressed)
                v.resetTank();
            return true;
        }
        return v.tankKey(key);
    }
    if (v.breakout())
        return v.breakoutKey(key);
    auto *run = v.climb();
    switch (xkb_keysym_to_lower(key.sym)) {
    case XKB_KEY_a:
    case XKB_KEY_Left:
        v.left = key.pressed;
        break;
    case XKB_KEY_d:
    case XKB_KEY_Right:
        v.right = key.pressed;
        break;
    case XKB_KEY_Up:
    case XKB_KEY_w:
    case XKB_KEY_space:
        if (key.pressed && !v.jumpKey)
            run->jump();
        v.jumpKey = key.pressed;
        break;
    case XKB_KEY_b:
        if (std::exchange(v.buildKey, key.pressed) != key.pressed)
            v.buildInput(Impl::Builder::Keyboard, key.pressed);
        break;
    case XKB_KEY_x:
        if (std::exchange(v.reclaimKey, key.pressed) != key.pressed)
            v.reclaimInput(Impl::Builder::Keyboard, key.pressed);
        break;
    case XKB_KEY_e:
        v.keyThrust = key.pressed;
        v.thrust();
        break;
    case XKB_KEY_f:
        if (key.pressed && !v.fireKey)
            v.shootAbove();
        v.fireKey = key.pressed;
        break;
    case XKB_KEY_r:
        if (key.pressed)
            v.resetRun();
        break;
    default:
        return false;
    }
    return true;
}
void FurnaceSurface::sync(double now, bool quiet) {
    auto &v = *impl_;
    if (!v.session)
        return;
    if (!playing()) {
        pause(true);
        return;
    }
    if (v.suspended)
        return;
    const double previous = std::exchange(v.last, now);
    const double dt = previous < 0 ? 0 : std::clamp(now - previous, 0., .05);
    const bool changedMotion = std::exchange(v.quietMotion, quiet) != quiet;
    const bool hadPad = v.showPadHints;
    v.controls(now, dt);
    if (auto *course = v.jump()) {
        auto &game = course->game;
        const float move = v.left == v.right ? v.padMove : v.left ? -1.f : 1.f;
        game.setMove(move);
        if (move != 0)
            game.start();
        if (v.fireKey || (v.padReady && v.pad.handle && v.pad.held(SDL_GAMEPAD_BUTTON_SOUTH)))
            game.fire();
        if ((game.scene().started && game.advance(dt)) || changedMotion ||
            hadPad != v.showPadHints || v.jumpView->needsSync())
            v.jumpView->sync(quiet, v.showPadHints);
    } else if (auto *game = v.breakout()) {
        if (v.left != v.right && !v.mouseServe) {
            const auto bar = game->scene().paddle;
            v.moveBreakoutPaddle(bar.x + bar.width * .5f + float(dt) * (v.left ? -460 : 460));
            v.keyboardBreakoutAim();
        }
        if (game->active())
            v.session->breakoutTime += float(dt);
        const bool cueExpired = v.asteroidNotice && now >= v.asteroidNoticeUntil;
        if (cueExpired)
            v.asteroidNotice.reset();
        if (game->advance(dt) || changedMotion)
            v.drawBreakout();
        else if (cueExpired)
            v.updateBreakoutHud();
    } else if (auto *aquarium = v.tank()) {
        const auto at = v.toolPoint(v.tankInput);
        bool repaint = changedMotion;
        if (v.tankGrab && (v.pointer.x != at.x || v.pointer.y != at.y)) {
            aquarium->dragGrab(at);
            v.pointer = at;
            repaint = true;
        }
        if (v.tankBrush && now >= v.pourAt) {
            v.tankStroke(at);
            v.pourAt = now + 1. / 30;
            repaint = true;
        }
        if (!aquarium->frozen())
            v.session->tankTime += float(dt);
        if (aquarium->advance(dt) || repaint)
            v.paintTank();
        if (v.probing())
            v.sampleProbe(at);
    } else if (auto *run = v.climb()) {
        run->setMove(v.left != v.right ? (v.left ? -1.f : 1.f) : v.padMove);
        if (v.dead >= 0 && now - v.dead >= .65)
            v.resetRun();
        if (run->advance(dt) || changedMotion || (v.arrivalCount && now >= v.arrivalUntil))
            v.drawRun(now, false, quiet);
        if (v.reclaimer != Impl::Builder::None) {
            if (run->scene().state == games::RunState::Playing)
                v.refreshReclaim();
            else {
                v.reclaimer = Impl::Builder::None;
                v.showReclaim({}, Impl::ReclaimCue::None);
            }
        } else if (v.reclaimCue != Impl::ReclaimCue::None && now >= v.reclaimUntil) {
            v.showReclaim({}, Impl::ReclaimCue::None);
        }
    }
}
std::optional<FurnaceGame> FurnaceSurface::restageIfChanged(std::string_view presentation,
                                                            FurnaceScale scale,
                                                            Renderer &renderer) {
    if (playing() && (!impl_->session->fits(presentation, scale, width(), height()) ||
                      !impl_->session->inkFits(renderer))) {
        impl_->session->valid = false;
        return impl_->session->game;
    }
    return {};
}
void FurnaceSurface::considerLive(const Buffer &buffer, FurnaceSnapshot row) {
    auto &v = *impl_;
    if (jumping()) {
        if (buffer.id != v.session->buffer || row.sources.size() != 1 || row.jumpTiles.empty() ||
            row.scale != v.session->scenery.scale)
            return;
        auto &sources = v.session->scenery.sources;
        auto &source = row.sources.front();
        if (std::ranges::find(sources, source.id, &FurnaceSource::id) != sources.end())
            return;
        if (v.jump()->append(std::move(row.jumpTiles))) {
            sources.push_back(std::move(source));
            if (sources.size() > games::FuseJump::sourceCapacity)
                std::erase_if(sources, [&](const FurnaceSource &s) {
                    return !v.jump()->usesMessage(jumpMessageId(s.id));
                });
            v.jumpView->noteArrival();
        }
        return;
    }
    if (!climbing() || buffer.id != v.session->buffer || row.sources.size() != 1 ||
        (row.words.empty() && !row.previewBytes && row.supports.empty()) ||
        v.session->live.size() == 24)
        return;
    auto &stage = v.session->scenery;
    if (row.scale != stage.scale ||
        row.previewBytes > FurnaceSnapshot::maxPreviewBytes - stage.previewBytes ||
        std::ranges::find(stage.sources, row.sources.front().id, &FurnaceSource::id) !=
            stage.sources.end())
        return;
    placeWords(row);
    const auto toWorld = 1 / stage.scale.chat;
    LayoutRect bounds{};
    const auto include = [&](LayoutRect r) {
        if (bounds.width <= 0)
            bounds = r;
        else {
            const auto x = std::min(bounds.x, r.x), y = std::min(bounds.y, r.y);
            bounds = {x, y, std::max(bounds.x + bounds.width, r.x + r.width) - x,
                      std::max(bounds.y + bounds.height, r.y + r.height) - y};
        }
    };
    for (const auto &word : row.words)
        for (const auto &glyph : word.graphemes)
            include(gameRect(glyph.bounds));
    for (const auto &plate : row.plates)
        include(scaleBounds(plate.bounds, toWorld));
    for (const auto &support : row.supports)
        include(scaleBounds(gameRect(support.bounds), toWorld));
    for (const auto &avatar : row.avatars)
        include(scaleBounds(avatar.bounds, toWorld));
    const auto terrain = v.climb()->scene().terrain;
    const auto player = gameRect(v.climb()->scene().player);
    const auto fits = [&](float delta) {
        LayoutRect seat{bounds.x, bounds.y + delta - 1, bounds.width, bounds.height + 2};
        return seat.y >= 2 && seat.y + seat.height <= stage.worldHeight() - 9 &&
               !intersects(seat, player) &&
               std::ranges::none_of(stage.plates,
                                    [&](const auto &plate) {
                                        return intersects(scaleBounds(plate.bounds, toWorld), seat);
                                    }) &&
               std::ranges::none_of(v.session->live,
                                    [&](const auto &old) { return intersects(old.seat, seat); }) &&
               std::ranges::none_of(terrain, [&](const auto &cell) {
                   return (cell.message != 0 || cell.scaffold || cell.support) &&
                          intersects(gameRect(cell.bounds), seat);
               });
    };
    const auto lane = [&]() -> std::optional<float> {
        if (fits(0))
            return 0;
        for (float delta = 12; delta < stage.worldHeight(); delta += 12) {
            if (fits(-delta))
                return -delta;
            if (fits(delta))
                return delta;
        }
        return {};
    }();
    if (!lane)
        return;
    for (auto &word : row.words)
        for (auto &glyph : word.graphemes)
            glyph.bounds.y += *lane;
    const auto firstCell =
        terrain.size() - std::ranges::count(terrain, true, &games::TerrainCell::scaffold);
    const auto supports = sceneSupports(row, *lane);
    if (!v.climb()->addLiveWords(row.words, avatarTargets(row, *lane), supports, !v.quietMotion))
        return;
    const float anchorY = row.words.empty() ? supports.front().bounds.y
                                            : row.words.front().graphemes.front().bounds.y;
    const auto nativeShift = *lane * stage.scale.chat;
    for (auto &run : row.runs) {
        run.origin.y += nativeShift;
        if (run.clip)
            run.clip->y += nativeShift;
    }
    for (auto &plate : row.plates) {
        plate.bounds.y += nativeShift;
        if (plate.preview)
            plate.preview->bounds.y += nativeShift;
    }
    for (auto &mark : row.marks) {
        mark.bounds.y += nativeShift;
        if (mark.clip)
            mark.clip->y += nativeShift;
    }
    for (auto &avatar : row.avatars) {
        avatar.bounds.y += nativeShift;
        if (avatar.initials) {
            avatar.initials->origin.y += nativeShift;
            if (avatar.initials->clip)
                avatar.initials->clip->y += nativeShift;
        }
    }
    stage.sources.push_back(std::move(row.sources.front()));
    stage.previewBytes += row.previewBytes;
    for (const auto run : row.wordRuns)
        stage.wordRuns.push_back(v.session->runCount + run);
    v.session->runCount += row.runs.size();
    bounds.y += *lane;
    std::vector<games::Word>().swap(row.words);
    auto &live = v.session->live.emplace_back(LiveRow{std::move(row), bounds, firstCell, anchorY});
    v.liveGroups.push_back(v.paintScenery(live.scenery));
    const double visualStart = std::max(v.last, v.arrivalUntil - arrivalHold);
    if (!v.quietMotion && v.arrivalCount &&
        (!v.arrivalFlight || visualStart - v.arrivalFlight->started >= .32))
        v.arrivalFlight = Impl::ArrivalFlight{v.session->live.size() - 1, visualStart};
    v.damage = 0;
    markLayoutDirty();
}
double FurnaceSurface::started() const { return impl_->opened; }
bool FurnaceSurface::climbing() const { return playing() && impl_->climb(); }
bool FurnaceSurface::jumping() const { return playing() && impl_->jump(); }
void FurnaceSurface::doLayout(Renderer &renderer) {
    auto &v = *impl_;
    if (!playing())
        return;
    const auto &stage = v.session->scenery;
    const auto [uiScale, chatScale] = stage.scale;
    const auto skin = furnaceSkin(v.session->game);
    const float w = width() / uiScale, h = height() / uiScale;
    const float bar = barHeight(width(), v.session->game, uiScale);
    const float header = bar / uiScale;
    v.tooltip->presentation(skin, uiScale, bar);
    v.field->setPosition(0, bar);
    v.field->setTransformOrigin(0, 0);
    v.field->setSize(stage.worldWidth(), stage.worldHeight());
    v.field->setScale(chatScale);
    for (auto *layer : {static_cast<Node *>(v.tankPaint), static_cast<Node *>(v.breakoutPaint),
                        static_cast<Node *>(v.jumpView), static_cast<Node *>(v.art)})
        layer->setSize(stage.worldWidth(), stage.worldHeight());
    for (auto *layer : {v.scenery, v.sceneryPlates}) {
        layer->setTransformOrigin(0, 0);
        layer->setScale(1 / chatScale);
        layer->setSize(stage.width, stage.height);
    }
    const auto put = [&](Node &child, LayoutRect rect) {
        child.arrange(renderer, scaleBounds(rect, uiScale));
    };
    const auto frame = [&](Node &child, LayoutRect rect) {
        const auto native = scaleBounds(rect, uiScale);
        child.setPosition(native.x, native.y);
        child.setSize(native.width, native.height);
    };
    for (const auto &pending : v.pendingAvatars)
        setFoundryAvatar(*pending.image, renderer, pending.spec->nick, pending.spec->tint,
                         v.session->mapping.empty() ? std::string_view("rfc1459")
                                                    : std::string_view(v.session->mapping));
    v.pendingAvatars.clear();
    for (const auto &[image, preview] : v.pendingPreviews) {
        const auto &raster = *preview->still;
        image->setSourceRaw(renderer, raster.pixels.data(), raster.pixels.size(), raster.width,
                            raster.height, 0, PixmapFormat::RGBA);
    }
    v.pendingPreviews.clear();
    for (auto *image : v.pendingActionMarks)
        image->setSourceFile(renderer, paths::assetPath("action-star.svg").string(),
                             static_cast<int>(image->width()));
    v.pendingActionMarks.clear();
    v.cursor->setFill(themeForegroundColor("on_surface"));
    v.cursor->setSize(4, 4);
    const auto finish = [&] {
        v.field->layout(renderer);
        if (v.tooltip->visible())
            v.tooltip->layout(renderer);
    };
    gameLabel(*v.status, skin, 11 * uiScale);
    if (v.tank() && v.probeCard->visible()) {
        v.probeCard->layout(renderer);
        const float width = std::max(1.f, v.probeCard->width() / uiScale - 14);
        float y = 4;
        for (auto *label : {v.probeDepth, v.probeCurrent, v.probeAnimal, v.probeAnimalStats}) {
            gameLabel(*label, skin, (label == v.probeAnimalStats ? 10 : 11) * uiScale,
                      label == v.probeAnimal ? GameInk::Accent : GameInk::Primary);
            label->setMaxWidth(width * uiScale);
            if (label->visible()) {
                put(*label, {7, y, width, 16});
                y += 16;
            }
        }
    }
    const auto buttonWidth = [&](Button &button) {
        return 2 + std::ceil(button.measure(renderer, LayoutConstraints::unconstrained()).width /
                             uiScale);
    };
    if (actionGame()) {
        const auto *host = v.hud->parent();
        const auto hudWidth = host->width() / uiScale;
        const auto hudHeight = host == this ? 30.f : host->height() / uiScale;
        frame(*v.hud, {0, host == this ? std::max(0.f, h - hudHeight) : 0, hudWidth, hudHeight});
        put(*v.footerBack, {0, 0, hudWidth, hudHeight});
        const bool tight = hudWidth < 235;
        const bool branded = hudWidth >= 700 || (v.jump() && hudWidth >= 300);
        v.back->setText(tight ? "Back" : "Back to chat");
        furnaceButton(*v.back, skin, tight ? 11 : 12, uiScale,
                       branded ? GameGlyph::Back : GameGlyph::None, 2, tight ? 3 : 7);
        furnaceButton(*v.restart, skin, tight ? 11 : 12, uiScale,
                       branded ? GameGlyph::Replay : GameGlyph::None, 2, tight ? 3 : 7);
        const auto back = buttonWidth(*v.back), reset = buttonWidth(*v.restart);
        const auto resetX = hudWidth - back - reset - 12;
        constexpr float edge = 4, badge = 20;
        const auto inset = edge + (branded ? 112 : 0);
        const float room = std::max(1.f, resetX - inset - 5);
        const bool breakoutBelow = v.breakout() && room < 162 && hudHeight >= 44;
        const auto y = (hudHeight - (breakoutBelow ? 44 : 27)) * .5f;
        put(*v.back, {resetX + reset + 6, y, back, 27});
        put(*v.restart, {resetX, y, reset, 27});
        v.title->setVisible(branded);
        if (branded) {
            gameLabel(*v.title, skin, 12 * uiScale, GameInk::Accent);
            put(*v.title, {edge + 6, y + 5, inset - edge - 10, 17});
        }
        if (v.breakout()) {
            constexpr float gap = 2, glyph = 13, padding = 4;
            const auto count = v.ballButtons.size() + 1;
            const auto textWidth = [&](std::string_view text) {
                return renderer.measureText(text, 11 * uiScale, gameFont(skin)).width / uiScale;
            };
            const auto meas = [&](Button &button, std::string_view text) {
                return std::ceil(textWidth(text) + glyph + 2 * padding + button.gap() / uiScale) +
                       2;
            };
            float buttons = count * gap + meas(*v.asteroidButton, "Asteroids");
            for (std::size_t i = 0; i < v.ballButtons.size(); ++i)
                buttons += meas(*v.ballButtons[i], breakoutNames[i]);
            const bool iconsOnly = room < buttons + textWidth("Rocks added") + 4;
            float x = inset;
            const float iconWidth = std::clamp((room - (count - 1) * gap) / count, 1.f, 27.f);
            const auto placeBreakoutButton = [&](Button &button, const char *name, GameGlyph mark) {
                button.setText(iconsOnly ? "" : name);
                furnaceButton(button, skin, 11, uiScale, mark, 1, iconsOnly ? 1 : padding);
                const float seat = iconsOnly ? iconWidth : buttonWidth(button);
                put(button, {x, y, seat, 27});
                x += seat + gap;
            };
            for (std::size_t i = 0; i < v.ballButtons.size(); ++i)
                placeBreakoutButton(*v.ballButtons[i], breakoutNames[i], breakoutGlyphs[i]);
            placeBreakoutButton(*v.asteroidButton, "Asteroids", GameGlyph::Asteroid);
            const float labelWidth = breakoutBelow ? hudWidth - 2 * inset : resetX - x - 5;
            gameLabel(*v.breakoutHud, skin, 11 * uiScale, GameInk::Accent);
            v.breakoutHud->setVisible(labelWidth >= 48);
            v.statusBack->setVisible(v.breakoutHud->visible());
            const bool shortHud = labelWidth < 255;
            if (std::exchange(v.shortBreakoutHud, shortHud) != shortHud)
                v.updateBreakoutHud(true);
            if (v.breakoutHud->visible()) {
                const float left = breakoutBelow ? edge : x;
                const float top = y + (breakoutBelow ? 27 : 4);
                put(*v.statusBack, {left, top, labelWidth, breakoutBelow ? 17.f : 19.f});
                v.breakoutHud->setMaxWidth((labelWidth - 10) * uiScale);
                put(*v.breakoutHud, {left + 5, top + 1, labelWidth - 10, 16});
            }
            finish();
            return;
        }
        if (v.jump()) {
            finish();
            return;
        }
        if (v.resultArea->visible()) {
            v.status->setVisible(false);
            v.statusBack->setVisible(false);
            v.clock->setVisible(false);
            v.clockBack->setVisible(false);
            for (auto &meter : v.meters)
                meter.area->setVisible(false);
            v.layoutRecap(renderer, inset, room, hudHeight, uiScale);
            finish();
            return;
        }
        const bool compact = room < 230;
        const bool reclaiming = v.reclaimCue != Impl::ReclaimCue::None;
        const bool showMeters = !reclaiming || !compact;
        const bool restyled = std::exchange(v.compactMeters, compact) != compact;
        const float gap = compact ? 3 : 8;
        const float meterY = (hudHeight - 22) * .5f;
        const float mini = std::clamp((room - badge - 3 * gap - 5) / 3, 8.f, 31.f);
        const std::array widths =
            compact ? std::array{mini, mini + 5, mini} : std::array{78.f, 80.f, 48.f};
        float x = inset;
        for (std::size_t i = 0; i < v.meters.size(); ++i) {
            auto &meter = v.meters[i];
            meter.area->setVisible(showMeters);
            if (!showMeters)
                continue;
            frame(*meter.area, {x, meterY, widths[i], 22});
            put(*meter.back, {0, 0, widths[i], 22});
            meter.art->setTransformOrigin(0, 0);
            meter.art->setScale(uiScale);
            if (restyled || meter.art->width() != widths[i]) {
                meter.art->setSize(widths[i], 22);
                v.paintMeter(i);
            }
            x += widths[i] + gap;
        }
        const bool showClock =
            v.clockSecond >= 0 && !reclaiming && !v.receiptArea->visible() && resetX - x >= 54;
        v.clock->setVisible(showClock);
        v.clockBack->setVisible(showClock);
        if (showClock) {
            gameLabel(*v.clock, skin, 11 * uiScale, GameInk::Muted);
            v.clock->setMaxWidth(36 * uiScale);
            put(*v.clockBack, {x, y + 3, 44, 21});
            put(*v.clock, {x + 4, y + 4, 36, 19});
            x += 48;
        }
        const float remaining = std::max(1.f, resetX - x - 5);
        if (reclaiming)
            v.status->setText(v.reclaimCaption(remaining < 120));
        v.status->setVisible(!v.receiptArea->visible() && (reclaiming || remaining >= 100));
        v.statusBack->setVisible(v.status->visible());
        if (v.status->visible()) {
            put(*v.statusBack, {x, y + 3, remaining, 21});
            v.status->setMaxWidth(std::max(1.f, remaining - 10) * uiScale);
            v.status->setClipChildren(true);
            put(*v.status, {x + 5, y + 4, std::max(1.f, remaining - 10), 19});
        }
        if (v.receiptArea->visible()) {
            gameLabel(*v.receipt, skin, 11 * uiScale, GameInk::Accent);
            const float caption = std::ceil(
                renderer
                    .measureText(v.receipt->text(), v.receipt->fontSize(), v.receipt->font(), 0, 1)
                    .width /
                uiScale);
            const bool readable = badge + caption + 9 <= remaining;
            const float width = readable ? badge + caption + 9 : badge;
            frame(*v.receiptArea, {x, y + 3, width, 21});
            put(*v.receiptBack, {0, 0, width, 21});
            v.receiptArt->setSize(width, 21);
            v.receiptArt->setTransformOrigin(0, 0);
            v.receiptArt->setScale(uiScale);
            v.receiptArt->frame() = {{FurnaceArtNode::LiveArrival, {5, 3, 10, 15}}};
            v.receiptArt->markPaintDirty();
            v.receipt->setVisible(readable);
            if (readable) {
                v.receipt->setMaxWidth((caption + 2) * uiScale);
                put(*v.receipt, {badge, 4, caption + 2, 16});
            }
        }
        finish();
        return;
    }
    frame(*v.hud, {0, 0, w, header});
    put(*v.headerBack, {0, 0, w, header});
    gameLabel(*v.title, skin, 15 * uiScale, GameInk::Primary);
    const bool wide = header == 68;
    const bool labelIcons = w >= 860;
    const bool stackedControls = header > 96;
    const bool compact = w < 245;
    const float toolsY = wide ? 34.f : 63.f;
    v.back->setText(compact ? "Back" : "Back to chat");
    furnaceButton(*v.back, skin, compact ? 11 : 12, uiScale,
                   labelIcons ? GameGlyph::Back : GameGlyph::None, 2, compact ? 4 : 7);
    furnaceButton(*v.clear, skin, compact ? 11 : 12, uiScale,
                   labelIcons ? GameGlyph::Replay : GameGlyph::None, 2, compact ? 4 : 7);
    const auto back = buttonWidth(*v.back), reset = buttonWidth(*v.clear);
    const float resetX = w - 9 - back - 6 - reset;
    const auto freezeWidth = buttonWidth(*v.freezeTank), stepWidth = buttonWidth(*v.stepTank);
    constexpr float stepGap = 5;
    const float freezeX = stackedControls ? 9 : resetX - freezeWidth - stepWidth - stepGap - 6;
    const float controlsY = stackedControls ? 92 : 4;
    put(*v.freezeTank, {freezeX, controlsY, freezeWidth, 26});
    put(*v.stepTank, {freezeX + freezeWidth + stepGap, controlsY, stepWidth, 26});
    const float moveX = compact ? w - 37 : (stackedControls ? resetX : freezeX) - 35;
    put(*v.back, {w - 9 - back, 4, back, 27});
    put(*v.clear, {resetX, 4, reset, 27});

    std::array<float, tankCategories.size()> tabWidths{};
    constexpr std::array shortTabs{"Paint", "Decor", "Life", "Flow"};
    const float tabGap = compact ? 2 : 3;
    float tabsWidth = 0;
    for (std::size_t i = 0; i < tabWidths.size(); ++i) {
        v.categoryTabs[i]->setText(compact ? shortTabs[i] : tankCategories[i].name);
        styleGameButton(*v.categoryTabs[i], i == std::size_t(TankGroup::Materials)
                                               ? GameSkin::Glassfall : skin,
                        (compact ? 10 : 11) * uiScale);
        v.categoryTabs[i]->setPadding(uiScale, (compact ? 2 : 5) * uiScale);
        tabWidths[i] = buttonWidth(*v.categoryTabs[i]);
        tabsWidth += tabWidths[i];
    }
    const float tabsGaps = (tabWidths.size() - 1) * tabGap;
    const float tabsX = wide ? moveX - tabsWidth - tabsGaps - 8 : 9.f;
    if (compact && tabsWidth + tabsGaps > moveX - tabsX - 4) {
        const float scale = (moveX - tabsX - 4 - tabsGaps) / tabsWidth;
        for (float &width : tabWidths)
            width *= scale;
    }
    float tabX = tabsX;
    for (std::size_t i = 0; i < tabWidths.size(); ++i) {
        put(*v.categoryTabs[i], {tabX, wide ? 4.f : 34.f, tabWidths[i], 26});
        tabX += tabWidths[i] + tabGap;
    }
    const float room = std::max(1.f, (wide ? tabsX : compact ? resetX : moveX) - 16);
    const auto open = LayoutConstraints::unconstrained();
    const float prefix = v.title->Node::measure(renderer, open).width / uiScale;
    const auto toolSkin = v.tankGroup == TankGroup::Materials ? GameSkin::Glassfall : skin;
    gameLabel(*v.toolName, toolSkin, (w < 310 ? 11 : w < 830 ? 13 : 15) * uiScale,
              GameInk::Accent);
    v.toolName->setText(v.tankTool == TankTool::Pump ? pumpCaption(v.tank()->scene().pump, compact)
                        : compact && v.tankTool == TankTool::Pour ? "Pour"
                        : compact && v.tankTool == TankTool::Drain
                            ? "Drain"
                            : tankPalette[toolIndex(v.tankTool)].name);
    const float label =
        renderer
            .measureText(v.toolName->text(), v.toolName->fontSize(), v.toolName->font(), 0, 1,
                         v.toolName->textAlign(), v.toolName->ellipsize(), false)
            .width /
        uiScale;
    const bool showTitle = prefix + label + 5 <= room;
    v.title->setVisible(showTitle);
    if (showTitle)
        put(*v.title, {9, 8, prefix, 22});
    const float offset = showTitle ? prefix + 5 : 0;
    v.toolName->setMaxWidth((room - offset) * uiScale);
    put(*v.toolName, {9 + offset, 8, room - offset, 22});

    const auto placeTool = [&](std::size_t i, float x, float y) {
        put(*v.tankTools[i], {x, y, 28, 26});
        auto &icon = *v.tankIcons[i];
        frame(icon, {4, 3, 20, 20});
        if (!icon.hasImage()) {
            const auto asset = std::string("games/ui/tools/") + tankPalette[i].art + ".png";
            icon.setSourceFile(renderer, paths::assetPath(asset).string());
        }
    };
    v.tankTools[toolIndex(TankTool::Move)]->setVisible(true);
    placeTool(toolIndex(TankTool::Move), moveX, compact ? 34.f : 4.f);
    constexpr float pitch = 31, arrows = 51;
    const auto first = toolIndex(v.category().first);
    const auto count = toolIndex(v.category().end) - first;
    const auto fullCapacity = std::size_t(std::max(1.f, std::floor((w - 15) / pitch)));
    const bool flow = v.tankGroup == TankGroup::Flow;
    const bool flowPaged = flow && count + v.pumpButtons.size() > fullCapacity;
    const bool flowActions = flowPaged && v.showPumpControls;
    const bool paging = !flow && count > fullCapacity;
    const auto capacity =
        paging ? std::size_t(std::max(1.f, std::floor((w - 15 - arrows) / pitch))) : fullCapacity;
    if (std::exchange(v.pageCapacity, capacity) != capacity) {
        v.pageStart =
            (toolIndex(v.lastTools[std::size_t(v.tankGroup)]) - first) / capacity * capacity;
    }
    const auto start = flow ? first : first + v.pageStart;
    const auto end = flowActions ? start : std::min(first + count, start + capacity);
    for (std::size_t i = 0; i < toolIndex(TankTool::Move); ++i) {
        const bool current = i >= start && i < end;
        v.tankTools[i]->setVisible(current);
        if (current)
            placeTool(i, 9 + (i - start) * pitch, toolsY);
    }
    v.previousTools->setVisible(paging);
    v.nextTools->setVisible(paging);
    if (paging) {
        v.previousTools->setEnabled(v.pageStart > 0);
        v.nextTools->setEnabled(end < first + count);
        put(*v.previousTools, {w - 57, toolsY, 22, 26});
        put(*v.nextTools, {w - 32, toolsY, 22, 26});
    }
    v.flowPage->setVisible(flowPaged);
    if (flowPaged) {
        styleGameButton(*v.flowPage, skin, 11 * uiScale,
                        flowActions ? GameGlyph::Back : GameGlyph::Gear);
        v.flowPage->setTooltip(flowActions ? "Back to Flow tools"
                                           : "Pump controls: start, reverse, rate, unlink, filter");
        put(*v.flowPage, {w - 37, toolsY, 28, 26});
    }
    const bool pumpVisible = flow && (!flowPaged || flowActions);
    const auto visibleTools = end - start;
    const float pumpPitch = flowActions && w < 220 ? 26.f : pitch;
    for (std::size_t i = 0; i < v.pumpButtons.size(); ++i) {
        auto *button = v.pumpButtons[i];
        button->setVisible(pumpVisible);
        if (pumpVisible)
            put(*button, {9 + visibleTools * pitch + i * pumpPitch, toolsY, pumpPitch - 2, 26});
    }
    const float statusX = 9 + (visibleTools + (pumpVisible ? v.pumpButtons.size() : 0)) * pitch;
    v.status->setVisible(!paging && !flowPaged && w - statusX >= 140);
    v.statusBack->setVisible(v.status->visible());
    if (v.status->visible()) {
        put(*v.statusBack, {statusX, toolsY + 3, w - statusX - 9, 20});
        v.status->setMaxWidth((w - statusX - 19) * uiScale);
        put(*v.status, {statusX + 5, toolsY + 4, w - statusX - 19, 18});
    }
    finish();
}
} // namespace blast
