#include "chat_games.hpp"
#include "../games/aquarium.hpp"
#include "../model.hpp"
#include "../render/aquarium.hpp"
#include "../render/graphics.hpp"
#include "../theme/theme.hpp"
#include "foundry_avatar.hpp"
#include "media_preview.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/files/resource_paths.h>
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
using Simulation = std::variant<games::Aquarium, games::FuseClimb>;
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
enum class PumpAction { Power, Reverse, Rate, Remove };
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

std::vector<games::AvatarTarget> avatarTargets(const FurnaceSnapshot &snapshot, float dy = 0) {
    std::vector<games::AvatarTarget> avatars;
    avatars.reserve(snapshot.avatars.size());
    for (const auto &avatar : snapshot.avatars) {
        const auto &b = avatar.bounds;
        if (b.x >= 0 && b.y + dy >= 0 && b.width >= 6 && b.height >= 6 &&
            b.x + b.width <= snapshot.width && b.y + b.height + dy <= snapshot.height - 8)
            avatars.push_back({{b.x, b.y + dy, b.width, b.height}, avatar.id});
    }
    return avatars;
}
std::vector<games::SceneSupport> sceneSupports(const FurnaceSnapshot &snapshot, float dy = 0) {
    std::vector<games::SceneSupport> supports;
    supports.reserve(snapshot.supports.size());
    const auto add = [&](games::Rect b, std::uint64_t id, games::SupportKind kind) {
        b.y += dy;
        if (b.y >= 0 && b.y < snapshot.height - 8 && b.x + b.width > 0 && b.x < snapshot.width)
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
            fixtures.push_back({{left, top, right - left, bottom - top}, id, substrate});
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
Simulation gameSimulation(FurnaceGame mode, const FurnaceSnapshot &scene,
                          std::span<const games::GlassfallFixture> fixtures) {
    if (mode == FurnaceGame::Aquarium)
        return Simulation(std::in_place_type<games::Aquarium>, scene.width, scene.height, 1, 4,
                          fixtures);
    return Simulation(std::in_place_type<games::FuseClimb>, scene.width, scene.height, scene.words,
                      1, avatarTargets(scene), sceneSupports(scene));
}

struct Session {
    std::string buffer, server, target;
    FurnaceGame game;
    FurnaceSnapshot scenery;
    std::vector<games::GlassfallFixture> fixtureLayout;
    Simulation sim;
    std::deque<LiveRow> live;
    std::size_t runCount = 0;
    std::uint64_t used = 0, messages = 0, content = 0;
    std::string mapping;
    bool valid = true, armed = false;
    bool proxied = false;
    float tankTime = 0;

    Session(const Buffer &b, FurnaceGame mode, FurnaceSnapshot scene)
        : buffer(b.id), server(b.server), target(b.target), game(mode), scenery(std::move(scene)),
          fixtureLayout(mode == FurnaceGame::FuseClimb ? std::vector<games::GlassfallFixture>{}
                                                       : glassfallFixtures(scenery)),
          sim(gameSimulation(mode, scenery, fixtureLayout)), runCount(scenery.runs.size()),
          messages(b.messagesRevision), content(b.messagesContentRevision) {
        std::vector<games::Word>().swap(scenery.words);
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
        SDL_GAMEPAD_BUTTON_DPAD_UP,       SDL_GAMEPAD_BUTTON_DPAD_DOWN};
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

    std::shared_ptr<Session> acquire(const Buffer &buffer, FurnaceGame game,
                                     FurnaceSnapshot scene) {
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
                old.width == scene.width && old.height == scene.height) {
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
        clear();
        return;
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
        if (entry->mapping == mapping && entry->messages == buffer.messagesRevision &&
            entry->content == buffer.messagesContentRevision)
            return false;
        entry->mapping = mapping;
        entry->messages = buffer.messagesRevision;
        entry->content = buffer.messagesContentRevision;
        entry->valid = std::ranges::all_of(entry->scenery.sources, [&](auto &source) {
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
        });
        return !entry->valid;
    });
}

struct FurnaceSurface::Impl {
    FurnaceSurface &node;
    std::function<void(bool)> leave;
    Box *beam = nullptr, *cursor = nullptr;
    Label *title = nullptr, *toolName = nullptr, *status = nullptr, *receipt = nullptr;
    struct Meter {
        InputArea *area = nullptr;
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
    FurnaceArtNode *art = nullptr;
    Button *back = nullptr, *clear = nullptr, *restart = nullptr;
    Button *previousTools = nullptr, *nextTools = nullptr;
    Button *flowPage = nullptr;
    std::array<Button *, 4> pumpButtons{};
    RectNode *probeCard = nullptr;
    Label *probeDepth = nullptr, *probeCurrent = nullptr;
    struct ProbeReading {
        games::WaterState state;
        int depth, speed, direction;
        bool operator==(const ProbeReading &) const = default;
    };
    std::optional<ProbeReading> reading;
    struct PumpControls {
        games::PumpStatus status;
        unsigned rate;
        bool intake, outlet, enabled;
        bool operator==(const PumpControls &) const = default;
    };
    std::optional<PumpControls> pumpHud;
    std::array<bool, 4> pumpKeysHeld{};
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
    std::array<bool, tankPalette.size()> tankIconLoaded{};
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
    Builder builder = Builder::None;
    bool aimBuild = false;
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
        beam = add.operator()<Box>(node);
        beam->setHitTestVisible(false);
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
            } else if (event.button == BTN_RIGHT) {
                mouseThrust = event.pressed;
                thrust();
            } else if (event.pressed && event.button == BTN_LEFT)
                fire(next);
        });
        field->setOnMotion([this](const auto &event) {
            aim = {event.localX, event.localY};
            if (tank() && tankInput != TankInput::Keyboard && tankInput != TankInput::Pad) {
                tankCursor(CursorOwner::Pointer, aim);
                if (probing())
                    sampleProbe(aim);
            }
            if (builder == Builder::Keyboard)
                aimBuild = true;
        });
        field->setOnFocusLoss([this] {
            if (tankInput == TankInput::Keyboard) {
                cancelTankInput();
                paintTank();
            }
            keyboardUse = false;
            pumpKeysHeld.fill(false);
        });
        field->setOnCancel([this] {
            if (tankInput == TankInput::Pointer || tankInput == TankInput::PointerErase) {
                cancelTankInput();
                paintTank();
            }
            mouseThrust = false;
            builder = Builder::None;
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
        cursor = add.operator()<Box>(*field);
        cursor->setHitTestVisible(false);
        cursor->setVisible(false);
        probeCard = add.operator()<RectNode>(*field);
        probeCard->setHitTestVisible(false);
        probeCard->setVisible(false);
        probeDepth = add.operator()<Label>(*probeCard);
        probeCurrent = add.operator()<Label>(*probeCard);
        for (auto *label : {probeDepth, probeCurrent}) {
            label->setHitTestVisible(false);
            label->setFontSize(11);
            label->setMaxLines(1);
        }
        hud = add.operator()<Node>(node);
        hud->setClipChildren(true);
        title = add.operator()<Label>(*hud);
        toolName = add.operator()<Label>(*hud);
        status = add.operator()<Label>(*hud);
        const auto indicator = [&](std::string tooltip, std::string key) {
            auto *area = add.operator()<InputArea>(*hud);
            area->setAcceptedButtons(0);
            area->setFocusOnPointerPress(false);
            area->setTabFocusKey(std::move(key));
            area->setTooltip(std::move(tooltip));
            return area;
        };
        constexpr std::array meterNames{"Fuel", "Scaffold scrap", "Shield"};
        for (std::size_t i = 0; i < meters.size(); ++i) {
            auto &meter = meters[i];
            meter.area = indicator(meterNames[i], std::string("blast-furnace:") + meterNames[i]);
            meter.art = add.operator()<FurnaceArtNode>(*meter.area);
            meter.art->setHitTestVisible(false);
        }
        receiptArea = indicator("New message", "blast-furnace:arrival");
        receiptArt = add.operator()<FurnaceArtNode>(*receiptArea);
        receiptArt->setHitTestVisible(false);
        receipt = add.operator()<Label>(*receiptArea);
        for (auto *label : {title, toolName, status, receipt}) {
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
            return item;
        };
        back = button("Back to chat", [this] { node.pause(true); });
        back->setTooltip("Back to chat (Esc)");
        clear = button("Reset", [this] { resetTank(); });
        clear->setTooltip("Reset the aquarium and restore chat scenery");
        restart = button("Reset", [this] { resetRun(); });
        restart->setTooltip("Reset Fuse Climb (R)");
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
        previousTools = button("‹", [this] { turnToolPage(false); });
        nextTools = button("›", [this] { turnToolPage(true); });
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
        constexpr std::array pumpKeys{"power", "reverse", "rate", "unlink"};
        constexpr std::array pumpGlyphs{"player-play", "arrows-exchange", "", "link-off"};
        constexpr std::array pumpHints{"Start or pause the pump (P)", "Reverse current (V)",
                                       "Cycle pump rate (1–3, =)", "Unlink the pump (Delete)"};
        for (std::size_t i = 0; i < pumpButtons.size(); ++i) {
            auto *item = button("", [this, i] { usePump(PumpAction(i)); });
            item->setPadding(0);
            if (pumpGlyphs[i][0]) {
                item->setGlyph(pumpGlyphs[i]);
                item->setGlyphSize(15);
            }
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
    static void selectTool(std::span<Button *const> tools, std::size_t selected) {
        const auto plate = fixedColorSpec(themeForegroundColor("surface_container_high"));
        const auto ink = fixedColorSpec(themeForegroundColor("on_surface"));
        for (std::size_t i = 0; i < tools.size(); ++i) {
            const auto edge =
                fixedColorSpec(themeForegroundColor(i == selected ? "primary" : "outline_variant"));
            const Button::ButtonStateColors state{plate, edge, ink};
            tools[i]->setCustomPalette({.borderWidth = i == selected ? 2.f : 1.f,
                                        .normal = state,
                                        .hover = state,
                                        .pressed = state,
                                        .disabled = state,
                                        .selected = state});
            tools[i]->setSelected(i == selected);
        }
    }
    const TankCategory &category() const { return tankCategories[std::size_t(tankGroup)]; }
    void tankCursor(CursorOwner owner, games::Point at) {
        cursorOwner = owner;
        cursor->setVisible(owner != CursorOwner::Pointer);
        if (owner != CursorOwner::Pointer)
            cursor->setPosition(at.x - 2, at.y - 2);
    }
    games::Point boundAim(games::Point at) const {
        return {std::clamp(at.x, 0.f, session->scenery.width - 1),
                std::clamp(at.y, 0.f, session->scenery.height - 1)};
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
        const auto speed = std::lround(std::hypot(sample.velocity.x, sample.velocity.y));
        constexpr float eighthTurn = .7853981634f;
        const int angle =
            speed ? (8 + int(std::lround(std::atan2(sample.velocity.y, sample.velocity.x) /
                                         eighthTurn))) %
                        8
                  : 0;
        const ProbeReading next{sample.state, int(std::lround(sample.depth)), int(speed), angle};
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
            probeCard->setVisible(true);
            node.markLayoutDirty();
        }
        const float width = probeCard->width();
        const float height = probeCard->height();
        const auto &stage = session->scenery;
        const auto x = at.x + 12 + width <= stage.width ? at.x + 12 : at.x - width - 12;
        const auto y = at.y >= height + 10 ? at.y - height - 8 : at.y + 12;
        probeCard->setPosition(std::clamp(x, 0.f, std::max(0.f, stage.width - width)),
                               std::clamp(y, 0.f, std::max(0.f, stage.height - height)));
        tankPaint->setProbe(at);
    }
    void setTankHint(std::string_view hint) {
        tankHint = hint;
        updateHud();
    }
    void updatePumpControls() {
        const auto pump = tank()->scene().pump;
        const PumpControls next{pump.status, pump.rate, pump.inlet.has_value(),
                                pump.outlet.has_value(), pump.enabled};
        if (pumpHud == next)
            return;
        pumpHud = next;
        const bool linked = next.intake && next.outlet;
        pumpButtons[0]->setGlyph(next.enabled ? "player-pause" : "player-play");
        pumpButtons[0]->setEnabled(linked);
        pumpButtons[1]->setEnabled(linked);
        pumpButtons[2]->setText(std::to_string(next.rate) + "×");
        pumpButtons[3]->setEnabled(next.intake || next.outlet);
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
        }
        setTankHint({});
        paintTank();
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
            const float brush = std::clamp(session->scenery.width * .045f, 26.f, 38.f);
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
    void releaseInput() {
        cancelTankInput();
        keyboardUse = false;
        pumpKeysHeld.fill(false);
        builder = Builder::None;
        mouseThrust = keyThrust = padThrust = padReady = false;
        left = right = jumpKey = fireKey = false;
        padMove = 0;
        if (auto *run = climb()) {
            run->setMove(0);
            run->setThrust(false);
        }
    }
    void resetRun() {
        if (auto *run = climb()) {
            releaseInput();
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
            if (builder == Builder::None && run->scene().state == games::RunState::Playing) {
                builder = source;
                aimBuild = false;
            }
            return;
        }
        if (builder == source) {
            builder = Builder::None;
            run->buildScaffold(buildTarget());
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
        const auto width = meter.area->width();
        if (width <= 0)
            return;
        const float h = meter.area->height();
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
            if (hudState == scene.state && hudArmorDry == low && hudArrivals == arrivalCount &&
                hudReward == perk)
                return;
            hudState = scene.state;
            hudArmorDry = low;
            if (std::exchange(hudArrivals, arrivalCount) != arrivalCount)
                node.markLayoutDirty();
            hudReward = perk;
            receiptArea->setVisible(arrivalCount != 0);
            if (arrivalCount)
                receipt->setText(arrivalCount > 1 ? "New messages " + std::to_string(arrivalCount)
                                                  : "New message");
            status->setText(scene.state == games::RunState::Won    ? "Furnace clear!"
                            : scene.state == games::RunState::Dead ? "Restarting…"
                            : low                                  ? "Not enough fuel for armor"
                            : perk == games::SupportKind::Clock    ? "Clock: fuel restored"
                            : perk == games::SupportKind::Quote    ? "Quote: scrap recovered"
                            : perk == games::SupportKind::Reaction ? "Reaction: boosted jump"
                            : showPadHints
                                ? "Y build · A jump · X bolt · RT jetpack"
                                : "B build · Space jump · F / L-click bolt · E / RMB jetpack");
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
            padReady = false;
            if (std::exchange(padThrust, false))
                thrust();
            if (cursorOwner == CursorOwner::Pad)
                tankCursor(CursorOwner::Pointer, aim);
            return;
        }
        if (pad.button(SDL_GAMEPAD_BUTTON_EAST) && !climb()) {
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
        if (auto *run = climb()) {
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
            if (pad.button(SDL_GAMEPAD_BUTTON_NORTH))
                buildInput(Builder::Pad, true);
            if (!pad.held(SDL_GAMEPAD_BUTTON_NORTH))
                buildInput(Builder::Pad, false);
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
            const bool pumpPower = pad.button(SDL_GAMEPAD_BUTTON_DPAD_UP);
            const bool pumpReverse = pad.button(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
            if (tankGroup == TankGroup::Flow) {
                if (pumpPower)
                    usePump(PumpAction::Power);
                if (pumpReverse)
                    usePump(PumpAction::Reverse);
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
    }
    void paintDamage(const games::ClimbScene &scene) {
        const auto &wordRuns = session->scenery.wordRuns;
        for (std::size_t i = 0; i < liveGroups.size(); ++i) {
            const auto &row = session->live[i];
            const auto &first = scene.terrain[row.firstCell];
            liveGroups[i]->setPosition(0, first.bounds.y - row.anchorY);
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
            if (!cell.solid && mapped(cell))
                ink[wordRuns[cell.word]].holes.emplace_back(cell.bounds.x,
                                                            cell.bounds.x + cell.bounds.width);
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
        sprite(A::Launch, {session->scenery.width * .5f - 10, session->scenery.height - 8, 20, 8});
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
            const float right = std::min(stage.width, row.seat.x + row.seat.width);
            const bool flip = left < 17 && stage.width - right >= 17;
            const float edge = flip ? right : left;
            if (alpha > 0) {
                if (left >= 17 || flip) {
                    const float x = flip ? edge + 1 : edge - 17;
                    const float y = std::clamp((top + bottom) * .5f - 12, 0.f, stage.height - 24);
                    sprite(A::LiveArrival, {x, y, 16, 24}, flip, alpha);
                    sprite(A::ArrivalScan, {flip ? edge + 1 : edge - 3, top, 2, row.seat.height},
                           false, .8f * alpha);
                }
                const float y = top >= 5 ? top - 4 : bottom + 2;
                const float length = std::min(right - left, 240.f);
                if (length >= 14 && y <= stage.height - 4) {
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
                          FurnaceGame mode, FurnaceSnapshot shot, Node *hudHost) {
    pause();
    bank.validate(model);
    auto &v = *impl_;
    v.session = bank.impl_->acquire(buffer, mode, std::move(shot));
    v.session->proxied = usesNetworkProxy(model, buffer.server);
    v.session->armed = mode == FurnaceGame::FuseClimb;
    attach(model, hudHost);
}
bool FurnaceSurface::resume(FurnaceSessions &bank, const Model &model, const Buffer &buffer,
                            std::string_view presentation, Node *hudHost) {
    if (impl_->session)
        return false;
    auto &entries = bank.impl_->entries;
    const auto found = std::ranges::find_if(entries, [&](const auto &entry) {
        return entry->armed && entry->valid && entry->buffer == buffer.id;
    });
    if (found == entries.end())
        return false;
    auto &session = **found;
    if (session.scenery.presentation != presentation || session.scenery.width != width() ||
        session.scenery.height != height()) {
        session.valid = session.armed = false;
        return false;
    }
    session.used = ++bank.impl_->clock;
    impl_->session = *found;
    attach(model, hudHost);
    return true;
}
void FurnaceSurface::attach(const Model &model, Node *hudHost) {
    auto &v = *impl_;
    const bool fuse = v.climb();
    Node *destination = fuse && hudHost ? hudHost : this;
    if (destination != v.hud->parent())
        destination->addChild(v.hud->parent()->removeChild(v.hud));
    v.opened = v.last = model.now;
    v.suspended = false;
    v.quietMotion = model.settings.reducedMotion;
    v.arrivalCount = 0;
    v.arrivalFlight.reset();
    v.wasGrounded = !fuse || v.climb()->scene().grounded;
    v.pourAt = v.landed = v.dead = -1;
    v.aim = v.keyboardPoint =
        v.padPoint = {v.session->scenery.width * .5f, v.session->scenery.height * .5f};
    v.pumpHud.reset();
    v.bindScene();
    v.pad.open();
    v.beam->setVisible(!fuse);
    v.title->setText("Aquarium Creator ·");
    v.toolName->setVisible(!fuse);
    v.tankPaint->setVisible(!fuse);
    v.clear->setVisible(!fuse);
    v.restart->setVisible(fuse);
    v.receiptArea->setVisible(false);
    for (auto &meter : v.meters)
        meter.area->setVisible(fuse);
    for (auto *tab : v.categoryTabs)
        tab->setVisible(!fuse);
    if (!fuse) {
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
        v.drawRun(model.now, true, model.settings.reducedMotion);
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
    if (v.hud->parent() != this)
        addChild(v.hud->parent()->removeChild(v.hud));
    v.tankPaint->setScene(nullptr, 0, false);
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
    if (!climbing() || v.suspended == suspended)
        return;
    v.suspended = suspended;
    if (suspended) {
        v.releaseInput();
        v.pad.close();
        v.arrivalCount = 0;
        v.arrivalFlight.reset();
        v.dead = -1;
        v.drawRun(v.last, true, v.quietMotion);
    } else {
        v.last = -1;
        v.pad.open();
    }
}
bool FurnaceSurface::playing() const { return impl_->session && impl_->session->valid; }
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
    if (v.suspended || (!v.climb() && !v.field->focused()) || (key.pressed && key.modifiers))
        return false;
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
        v.buildInput(Impl::Builder::Keyboard, key.pressed);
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
    v.controls(now, dt);
    if (auto *aquarium = v.tank()) {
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
        v.session->tankTime += float(dt);
        if (aquarium->advance(dt) || repaint)
            v.paintTank();
        if (v.probing())
            v.sampleProbe(at);
    } else if (auto *run = v.climb()) {
        run->setMove(v.left != v.right ? (v.left ? -1.f : 1.f) : v.padMove);
        if (v.dead >= 0 && now - v.dead >= .65)
            v.resetRun();
        if (run->advance(dt) || (v.arrivalCount && now >= v.arrivalUntil))
            v.drawRun(now, false, quiet);
    }
}
void FurnaceSurface::validatePresentation(std::string_view presentation) {
    if (playing()) {
        auto &session = *impl_->session;
        const auto &stage = session.scenery;
        if (stage.presentation != presentation || stage.width != width() ||
            stage.height != height() - barHeight(width(), session.game)) {
            session.valid = false;
            setVisible(false);
        }
    }
}
void FurnaceSurface::considerLive(const Buffer &buffer, FurnaceSnapshot row) {
    auto &v = *impl_;
    if (!climbing() || buffer.id != v.session->buffer || row.sources.size() != 1 ||
        (row.words.empty() && !row.previewBytes && row.supports.empty()) ||
        v.session->live.size() == 24)
        return;
    auto &stage = v.session->scenery;
    if (row.previewBytes > FurnaceSnapshot::maxPreviewBytes - stage.previewBytes ||
        std::ranges::find(stage.sources, row.sources.front().id, &FurnaceSource::id) !=
            stage.sources.end())
        return;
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
        include(plate.bounds);
    for (const auto &support : row.supports)
        include(gameRect(support.bounds));
    for (const auto &avatar : row.avatars)
        include(avatar.bounds);
    const auto terrain = v.climb()->scene().terrain;
    const auto player = gameRect(v.climb()->scene().player);
    const auto fits = [&](float delta) {
        LayoutRect seat{bounds.x, bounds.y + delta - 1, bounds.width, bounds.height + 2};
        return seat.y >= 2 && seat.y + seat.height <= stage.height - 9 &&
               !intersects(seat, player) &&
               std::ranges::none_of(
                   stage.plates,
                   [&](const auto &plate) { return intersects(plate.bounds, seat); }) &&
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
        for (float delta = 12; delta < stage.height; delta += 12) {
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
    for (auto &run : row.runs) {
        run.origin.y += *lane;
        if (run.clip)
            run.clip->y += *lane;
    }
    for (auto &plate : row.plates) {
        plate.bounds.y += *lane;
        if (plate.preview)
            plate.preview->bounds.y += *lane;
    }
    for (auto &mark : row.marks) {
        mark.bounds.y += *lane;
        if (mark.clip)
            mark.clip->y += *lane;
    }
    for (auto &avatar : row.avatars) {
        avatar.bounds.y += *lane;
        if (avatar.initials) {
            avatar.initials->origin.y += *lane;
            if (avatar.initials->clip)
                avatar.initials->clip->y += *lane;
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
void FurnaceSurface::doLayout(Renderer &renderer) {
    auto &v = *impl_;
    if (!playing())
        return;
    const float w = width(), h = height();
    const float header = std::min(barHeight(w, v.session->game), h);
    const auto &stage = v.session->scenery;
    v.beam->setPosition(0, header - 2);
    v.beam->setSize(w, 2);
    v.beam->setFill(withAlpha(themeForegroundColor("outline_variant"), .70f));
    const float scale = std::max(.01f, std::min(w / stage.width, (h - header) / stage.height));
    v.field->setPosition((w - stage.width * scale) * .5f, header);
    v.field->setTransformOrigin(0, 0);
    v.field->setSize(stage.width, stage.height);
    v.field->setScale(scale);
    for (auto *layer :
         {static_cast<Node *>(v.tankPaint), static_cast<Node *>(v.art), v.scenery, v.sceneryPlates})
        layer->setSize(stage.width, stage.height);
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
    v.title->setFontSize(16);
    v.status->setFontSize(12);
    for (auto *label : {v.title, v.toolName, v.status, v.receipt}) {
        label->setColor(themeForegroundColor("on_surface"));
        label->setFontFamily(themeUiFont().family);
    }
    if (v.tank()) {
        RoundedRectStyle probeStyle;
        probeStyle.fill = withAlpha(themeForegroundColor("surface_container_high"), .94f);
        probeStyle.border = themeForegroundColor("outline_variant");
        probeStyle.radius = {7, 7, 7, 7};
        probeStyle.borderWidth = 1.f;
        v.probeCard->setStyle(probeStyle);
        v.probeCard->setSize(142, 41);
        for (auto *label : {v.probeDepth, v.probeCurrent}) {
            label->setColor(themeForegroundColor("on_surface"));
            label->setFontFamily(themeUiFont().family);
            label->setMaxWidth(128);
        }
        v.probeDepth->arrange(renderer, {7, 4, 128, 16});
        v.probeCurrent->arrange(renderer, {7, 20, 128, 16});
    }
    const auto buttonWidth = [&](Button &button) {
        return 2 + std::ceil(button.measure(renderer, LayoutConstraints::unconstrained()).width);
    };
    if (v.climb()) {
        const auto *host = v.hud->parent();
        const auto hudWidth = host->width(), hudHeight = host == this ? 30.f : host->height();
        const auto y = (hudHeight - 27) * .5f;
        v.hud->setPosition(0, host == this ? std::max(0.f, h - hudHeight) : 0);
        v.hud->setSize(hudWidth, hudHeight);
        v.back->setText(hudWidth < 235 ? "Back" : "Back to chat");
        const auto back = buttonWidth(*v.back), reset = buttonWidth(*v.restart);
        const auto resetX = hudWidth - back - reset - 12;
        v.back->arrange(renderer, {resetX + reset + 6, y, back, 27});
        v.restart->arrange(renderer, {resetX, y, reset, 27});
        v.title->setVisible(false);
        constexpr float inset = 4, badge = 20;
        const float room = resetX - inset - 5;
        const bool compact = room < 230;
        const bool restyled = std::exchange(v.compactMeters, compact) != compact;
        const float gap = compact ? 3 : 8;
        const float meterY = (hudHeight - 22) * .5f;
        const float mini = std::clamp((room - badge - 3 * gap - 5) / 3, 8.f, 31.f);
        const std::array widths =
            compact ? std::array{mini, mini + 5, mini} : std::array{78.f, 80.f, 48.f};
        float x = inset;
        for (std::size_t i = 0; i < v.meters.size(); ++i) {
            auto &meter = v.meters[i];
            meter.area->setPosition(x, meterY);
            meter.area->setSize(widths[i], 22);
            if (restyled || meter.art->width() != widths[i]) {
                meter.art->setSize(widths[i], 22);
                v.paintMeter(i);
            }
            x += widths[i] + gap;
        }
        const float remaining = std::max(1.f, resetX - x - 5);
        v.status->setVisible(!v.receiptArea->visible() && remaining >= 100);
        if (v.status->visible()) {
            v.status->setMaxWidth(remaining);
            v.status->setClipChildren(true);
            v.status->arrange(renderer, {x, y + 6, remaining, 21});
        }
        if (v.receiptArea->visible()) {
            v.receipt->setFontSize(12);
            const float caption = std::ceil(
                renderer
                    .measureText(v.receipt->text(), v.receipt->fontSize(), v.receipt->font(), 0, 1)
                    .width);
            const bool readable = badge + caption + 9 <= remaining;
            const float width = readable ? badge + caption + 9 : badge;
            v.receiptArea->setPosition(x, y + 3);
            v.receiptArea->setSize(width, 21);
            v.receiptArt->setSize(width, 21);
            v.receiptArt->frame() = {{FurnaceArtNode::ArrivalBadge, {0, 0, width, 21}},
                                     {FurnaceArtNode::LiveArrival, {5, 3, 10, 15}}};
            v.receiptArt->markPaintDirty();
            v.receipt->setVisible(readable);
            if (readable) {
                v.receipt->setMaxWidth(caption + 2);
                v.receipt->arrange(renderer, {badge, 4, caption + 2, 16});
            }
        }
        v.field->layout(renderer);
        return;
    }
    v.hud->setPosition(0, 0);
    v.hud->setSize(w, header);
    const bool wide = header == 68;
    const bool compact = w < 245;
    const float toolsY = wide ? 34.f : 63.f;
    v.back->setText(compact ? "Back" : "Back to chat");
    const auto back = buttonWidth(*v.back), reset = buttonWidth(*v.clear);
    const float resetX = w - 9 - back - 6 - reset;
    const float moveX = compact ? w - 37 : resetX - 35;
    v.back->arrange(renderer, {w - 9 - back, 4, back, 27});
    v.clear->arrange(renderer, {resetX, 4, reset, 27});

    std::array<float, tankCategories.size()> tabWidths{};
    constexpr std::array shortTabs{"Paint", "Decor", "Life", "Flow"};
    const float tabGap = compact ? 2 : 3;
    float tabsWidth = 0;
    for (std::size_t i = 0; i < tabWidths.size(); ++i) {
        v.categoryTabs[i]->setText(compact ? shortTabs[i] : tankCategories[i].name);
        v.categoryTabs[i]->setPadding(1, compact ? 2 : 5);
        v.categoryTabs[i]->setFontSize(compact ? 10 : 11);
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
        v.categoryTabs[i]->arrange(renderer, {tabX, wide ? 4.f : 34.f, tabWidths[i], 26});
        tabX += tabWidths[i] + tabGap;
    }
    const float room = std::max(1.f, (wide ? tabsX : compact ? resetX : moveX) - 16);
    const auto open = LayoutConstraints::unconstrained();
    const float prefix = v.title->Node::measure(renderer, open).width;
    v.toolName->setFontSize(w < 310 ? 11 : 16);
    v.toolName->setText(v.tankTool == TankTool::Pump ? pumpCaption(v.tank()->scene().pump, compact)
                        : compact && v.tankTool == TankTool::Pour ? "Pour"
                        : compact && v.tankTool == TankTool::Drain
                            ? "Drain"
                            : tankPalette[toolIndex(v.tankTool)].name);
    const float label =
        renderer
            .measureText(v.toolName->text(), v.toolName->fontSize(), v.toolName->font(), 0, 1,
                         v.toolName->textAlign(), v.toolName->ellipsize(), false)
            .width;
    const bool showTitle = prefix + label + 5 <= room;
    v.title->setVisible(showTitle);
    if (showTitle)
        v.title->arrange(renderer, {9, 8, prefix, 22});
    const float offset = showTitle ? prefix + 5 : 0;
    v.toolName->setMaxWidth(room - offset);
    v.toolName->arrange(renderer, {9 + offset, 8, room - offset, 22});

    const auto placeTool = [&](std::size_t i, float x, float y) {
        v.tankTools[i]->arrange(renderer, {x, y, 28, 26});
        auto &icon = *v.tankIcons[i];
        icon.setSize(20, 20);
        icon.setPosition(4, 3);
        if (!v.tankIconLoaded[i]) {
            const auto asset = std::string("games/") + tankPalette[i].art + ".svg";
            icon.setSourceFile(renderer, paths::assetPath(asset).string(), 32);
            v.tankIconLoaded[i] = true;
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
        v.previousTools->arrange(renderer, {w - 57, toolsY, 22, 26});
        v.nextTools->arrange(renderer, {w - 32, toolsY, 22, 26});
    }
    v.flowPage->setVisible(flowPaged);
    if (flowPaged) {
        v.flowPage->setGlyph(flowActions ? "arrow-left" : "adjustments-horizontal");
        v.flowPage->setGlyphSize(15);
        v.flowPage->setTooltip(flowActions ? "Back to Flow tools"
                                           : "Pump controls: start, reverse, rate, unlink");
        v.flowPage->arrange(renderer, {w - 37, toolsY, 28, 26});
    }
    const bool pumpVisible = flow && (!flowPaged || flowActions);
    const auto visibleTools = end - start;
    for (std::size_t i = 0; i < v.pumpButtons.size(); ++i) {
        auto *button = v.pumpButtons[i];
        button->setVisible(pumpVisible);
        if (pumpVisible)
            button->arrange(renderer, {9 + (visibleTools + i) * pitch, toolsY, 28, 26});
    }
    const float statusX = 9 + (visibleTools + (pumpVisible ? v.pumpButtons.size() : 0)) * pitch;
    v.status->setVisible(!paging && !flowPaged && w - statusX >= 140);
    if (v.status->visible()) {
        v.status->setMaxWidth(w - statusX - 9);
        v.status->arrange(renderer, {statusX, toolsY + 5, w - statusX - 9, 20});
    }
    v.field->layout(renderer);
}
} // namespace blast
