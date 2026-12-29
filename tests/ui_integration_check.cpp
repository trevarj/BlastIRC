#include "../src/application.hpp"
#include "../src/desktop_model.hpp"
#include "../src/games/aquarium.hpp"
#include "../src/key_bindings.hpp"
#include "../src/model.hpp"
#include "../src/render/graphics.hpp"
#include "../src/render/halfpipe.hpp"
#include "../src/spellcheck.hpp"
#include "../src/storage.hpp"
#include "../src/theme/theme.hpp"
#include "../src/ui/bmx.hpp"
#include "../src/ui/buffer_chrome.hpp"
#include "../src/ui/chat_games.hpp"
#include "../src/ui/dialogs.hpp"
#include "../src/ui/doom.hpp"
#include "../src/ui/emoji_picker.hpp"
#include "../src/ui/halfpipe.hpp"
#include "../src/ui/mode_line.hpp"
#include "../src/ui/presentation.hpp"
#include "../src/ui/sidebar.hpp"
#include "../src/ui/transcript.hpp"
#include "../src/ui/ui.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cairo.h>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cmath>
#include <core/input/key_modifiers.h>
#include <core/input/key_symbols.h>
#include <core/text_clipboard.h>
#include <core/timer_manager.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <glib.h>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <pango/pango-markup.h>
#include <render/animation/animation_manager.h>
#include <render/animation/motion_service.h>
#include <render/codecs/codecs.h>
#include <render/core/image_decoder.h>
#include <render/core/texture_manager.h>
#include <render/scene/image_node.h>
#include <render/scene/input_dispatcher.h>
#include <render/scene/rect_node.h>
#include <render/scene/text_node.h>
#include <render/text/cairo_text_renderer.h>
#include <string>
#include <string_view>
#include <thread>
#include <ui/controls/box.h>
#include <ui/controls/button.h>
#include <ui/controls/glyph.h>
#include <ui/controls/image.h>
#include <ui/controls/input.h>
#include <ui/controls/label.h>
#include <ui/controls/scroll_view.h>
#include <ui/controls/select.h>
#include <ui/controls/select_popup_context.h>
#include <ui/controls/spinner.h>
#include <ui/controls/toggle.h>
#include <ui/palette.h>
#include <utility>
#include <variant>
#include <vector>

static const blast::FurnaceArtNode *furnaceMeter(const blast::FurnaceSurface &scene,
                                                 blast::FurnaceArtNode::Art icon) {
    for (const auto &area : scene.controls()->children())
        if (area->visible())
            for (const auto &child : area->children())
                if (const auto *art = dynamic_cast<const blast::FurnaceArtNode *>(child.get());
                    art && !art->frame().empty() && art->frame().front().art == icon)
                    return art;
    return nullptr;
}

static std::optional<float> furnaceFuel(const blast::FurnaceSurface &scene) {
    using A = blast::FurnaceArtNode;
    const auto *art = furnaceMeter(scene, A::Fuel);
    if (!art)
        return std::nullopt;
    const auto track = std::ranges::find(art->frame(), A::MeterTrack, &A::Sprite::art);
    assert(track != art->frame().end());
    const auto ink = std::ranges::find_if(art->frame(), [](const auto &sprite) {
        return sprite.art == A::FuelInk || sprite.art == A::FuelLow;
    });
    return ink != art->frame().end() ? ink->bounds.width / (track->bounds.width - 2) : 0.f;
}

static void furnaceVirtualPadCheck(Renderer &renderer) {
    using namespace blast;
    Model model;
    Buffer channel;
    channel.id = "private:#test";
    channel.kind = "channel";
    auto &message = channel.messages.emplace_back();
    message.id = "source";
    message.nick = "miner";
    message.text = "jump";
    auto &buffer = model.buffers.emplace(channel.id, std::move(channel)).first->second;
    FurnaceSessions sessions;
    bool returned = false;
    FurnaceSurface scene([&](bool toChat) { returned = toChat; });
    FurnaceSnapshot snapshot;
    snapshot.width = 400;
    snapshot.height = 320;
    snapshot.sources.push_back(furnaceSource(buffer.messages.front(), 0));
    assert(SDL_InitSubSystem(SDL_INIT_GAMEPAD));
    int existing = 0;
    SDL_free(SDL_GetGamepads(&existing));
    SDL_JoystickID virtualId = 0;
    SDL_Joystick *stick = nullptr;
    if (existing == 0) {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
        desc.name = "Blast Furnace virtual pad";
        virtualId = SDL_AttachVirtualJoystick(&desc);
        assert(virtualId != 0);
        stick = SDL_OpenJoystick(virtualId);
        assert(stick);
        assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_WEST, true));
    }
    scene.setSize(snapshot.width, snapshot.height);
    scene.open(sessions, model, buffer, FurnaceGame::FuseClimb, snapshot);
    scene.layout(renderer);
    const auto fuel = [&] { return furnaceFuel(scene); };
    const auto fullFuel = fuel();
    assert(fullFuel && std::abs(*fullFuel - .75f) < .001f);
    if (stick) {
        scene.sync(.025, false);
        assert(fuel() == fullFuel);
        const auto update = [&](bool down, double at) {
            assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_WEST, down));
            scene.sync(at, false);
        };
        update(false, .05);
        update(true, .075);
        const auto once = fuel();
        assert(once && once != fullFuel);
        update(true, .10);
        assert(fuel() == once);
        update(false, .125);
        update(true, .15);
        assert(fuel() && fuel() != once);
        using A = FurnaceArtNode;
        const auto scrap = [&] {
            const auto *bar = furnaceMeter(scene, A::ScrapCore);
            assert(bar);
            const auto fill = std::ranges::find(bar->frame(), A::ScrapInk, &A::Sprite::art);
            assert(fill != bar->frame().end());
            return fill->bounds.width;
        };
        double now = .15;
        const auto button = [&](SDL_GamepadButton key, bool pressed) {
            assert(SDL_SetJoystickVirtualButton(stick, key, pressed));
            now += .03;
            scene.sync(now, false);
            scene.layout(renderer);
        };
        const auto initialScrap = scrap();
        button(SDL_GAMEPAD_BUTTON_NORTH, true);
        button(SDL_GAMEPAD_BUTTON_NORTH, false);
        const auto built = scrap();
        assert(built < initialScrap);
        assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHTX, 32767));
        button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, true);
        button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, false);
        assert(scrap() == built);
        assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHTX, 0));
        assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHTY, -32768));
        button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, true);
        button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, false);
        assert(scrap() == initialScrap);
        SDL_CloseJoystick(stick);
        assert(SDL_DetachVirtualJoystick(virtualId));
    }
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    auto &newMessage = buffer.messages.emplace_back();
    newMessage.id = "second";
    newMessage.nick = "miner";
    newMessage.text = "boom";
    sessions.validate(model);
    assert(scene.playing());
    scene.pause();
    buffer.messages.front().deleted = true;
    ++buffer.messagesContentRevision;
    sessions.validate(model);
    snapshot.sources.clear();
    scene.open(sessions, model, buffer, FurnaceGame::FuseClimb, std::move(snapshot));
    assert(scene.playing() && fuel() == fullFuel);
    scene.handleKey({.sym = XKB_KEY_Escape, .pressed = true});
    assert(returned && !scene.playing());
}

namespace {
// Same CPU-only native layout adapter as transcript_check: real text and icon
// decoding, with texture uploads retained only as handles, not GPU pixels.
class CpuTextureUploadSink final : public TextureManager {
  public:
    TextureHandle loadFromRgba(const std::uint8_t *data, int width, int height, bool) override {
        return upload(data, width, height);
    }
    TextureHandle loadFromRaw(const std::uint8_t *data, std::size_t, int width, int height, int,
                              PixmapFormat, bool) override {
        return upload(data, width, height);
    }
    TextureHandle loadFromPixels(const std::uint8_t *data, int width, int height, TextureDataFormat,
                                 TextureFilter, bool) override {
        return upload(data, width, height);
    }
    TextureHandle createEmpty(int, int, TextureDataFormat, TextureFilter) override { std::abort(); }
    bool replace(TextureHandle &, const std::uint8_t *, int, int, TextureDataFormat, TextureFilter,
                 bool) override {
        std::abort();
    }
    bool updateSubImage(TextureHandle &, const std::uint8_t *, int, int, int, int,
                        TextureDataFormat) override {
        std::abort();
    }
    void unload(TextureHandle &handle) override { handle = {}; }
    void cleanup() override {}
    void abandonGpuResources() noexcept override {}
    void probeExtensions() override { std::abort(); }
    std::uint32_t uploadCount() const { return uploads; }

  private:
    std::uint32_t uploads = 0;
    TextureHandle upload(const std::uint8_t *data, int width, int height) {
        assert(data && width > 0 && height > 0);
        return {.id = TextureId(++uploads),
                .width = width,
                .height = height,
                .sourceWidth = width,
                .sourceHeight = height};
    }
};

class PangoRenderer final : public Renderer {
  public:
    PangoRenderer() { text.initialize(nullptr, nullptr); }
    TextMetrics measureText(std::string_view value, float size, const TextFont &font, float width,
                            int lines, TextAlign align, TextEllipsize ellipsize,
                            bool markup) override {
        return metrics(text.measure(measurementScale(), value, size, font, width, lines, align,
                                    ellipsize, markup));
    }
    TextMetrics measureFont(float size, const TextFont &font) override {
        return metrics(text.measureFont(measurementScale(), size, font));
    }
    void measureTextCursorStops(std::string_view value, float size,
                                const std::vector<std::size_t> &offsets, std::vector<float> &stops,
                                const TextFont &font) override {
        text.measureCursorStops(measurementScale(), value, size, offsets, stops, font);
    }
    void measureTextCursorStopsWrapped(std::string_view value, float size,
                                       const std::vector<std::size_t> &offsets, float width,
                                       std::vector<TextCursorStop> &stops, const TextFont &font,
                                       bool useMarkup) override {
        text.measureCursorStopsWrapped(measurementScale(), value, size, offsets, width, stops, font,
                                       false, useMarkup);
    }
    std::size_t largestCaretRequest = 0;
    void measureTextCaretStops(std::string_view value, float size,
                               const std::vector<std::size_t> &offsets, float width,
                               std::vector<TextCursorStop> &stops, const TextFont &font,
                               bool useMarkup) override {
        largestCaretRequest = std::max(largestCaretRequest, offsets.size());
        text.measureCursorStopsWrapped(measurementScale(), value, size, offsets, width, stops, font,
                                       true, useMarkup);
    }
    void measureTextCharSpans(std::string_view value, float size,
                              const std::vector<std::size_t> &offsets,
                              std::vector<TextCharSpan> &spans, const TextFont &font) override {
        text.measureCharSpans(measurementScale(), value, size, offsets, spans, font);
    }
    TextMetrics measureGlyph(char32_t codepoint, float size) override {
        assert(g_unichar_validate(codepoint));
        char utf8[6];
        const int length = g_unichar_to_utf8(codepoint, utf8);
        return metrics(text.measure(measurementScale(), std::string_view(utf8, length), size));
    }
    TextureManager &textureManager() override { return textures; }
    float renderScale() const noexcept override { return density; }
    void setDensity(float value, bool hintLayout = false) {
        density = value;
        scaledMetrics = hintLayout;
    }
    std::uint32_t uploadCount() const { return textures.uploadCount(); }

  private:
    CpuTextureUploadSink textures;
    CairoTextRenderer text;
    float measurementScale() const { return scaledMetrics ? density : 1.f; }
    float density = 1;
    bool scaledMetrics = false;
    static TextMetrics metrics(const CairoTextRenderer::TextMetrics &m) {
        return {.width = m.width,
                .left = m.left,
                .right = m.right,
                .top = m.top,
                .bottom = m.bottom,
                .inkTop = m.inkTop,
                .inkBottom = m.inkBottom,
                .inkLeft = m.inkLeft,
                .inkRight = m.inkRight,
                .capHeight = m.capHeight,
                .lineCount = m.lineCount,
                .alignOffsetX = m.alignOffsetX,
                .layoutBaseline = m.layoutBaseline,
                .layoutHeight = m.layoutHeight};
    }
};

class MenuHost final : public SelectPopupContext {
  public:
    DropdownRequest request;
    DropdownCallbacks callbacks;
    bool open = false;
    void openSelectDropdown(const DropdownRequest &value, DropdownCallbacks handlers) override {
        request = value;
        callbacks = std::move(handlers);
        open = true;
    }
    void closeSelectDropdown() override {
        open = false;
        callbacks = {};
    }
    bool isSelectDropdownOpen() const override { return open; }
    void select(std::string_view label) {
        assert(open && callbacks.onSelect);
        std::size_t value;
        if (!request.menu.empty()) {
            const auto findLeaf =
                [&](auto &&self,
                    const std::vector<ContextMenuEntry> &entries) -> const ContextMenuEntry * {
                for (const auto &entry : entries) {
                    if (!entry.enabled || entry.separator || entry.header)
                        continue;
                    if (!entry.children.empty()) {
                        if (const auto *leaf = self(self, entry.children))
                            return leaf;
                    } else if (entry.label == label)
                        return &entry;
                }
                return nullptr;
            };
            const auto *leaf = findLeaf(findLeaf, request.menu);
            assert(leaf);
            value = leaf->value;
        } else {
            const auto found = std::find(request.options.begin(), request.options.end(), label);
            assert(found != request.options.end());
            value = std::size_t(found - request.options.begin());
        }
        auto select = std::move(callbacks.onSelect);
        closeSelectDropdown();
        select(value);
    }
};

class Clipboard final : public TextClipboard {
  public:
    std::optional<std::string> clipboardText() override { return std::nullopt; }
    void setClipboardText(std::string) override {}
};

Input *inputWithText(Node &node, const std::string &text) {
    if (auto *input = dynamic_cast<Input *>(&node); input && input->value() == text)
        return input;
    for (const auto &child : node.children())
        if (auto *input = inputWithText(*child, text))
            return input;
    return nullptr;
}

InputArea *areaWithKey(Node &node, std::string_view key) {
    if (auto *area = dynamic_cast<InputArea *>(&node); area && area->tabFocusKey() == key)
        return area;
    for (const auto &child : node.children())
        if (auto *area = areaWithKey(*child, key))
            return area;
    return nullptr;
}

InputArea *followNewestControl(Node &node) {
    if (auto *area = dynamic_cast<InputArea *>(&node);
        area && area->tabFocusKey().ends_with(":follow-newest"))
        return area;
    for (const auto &child : node.children())
        if (auto *area = followNewestControl(*child))
            return area;
    return nullptr;
}

InputArea *composerControl(Node &node, std::string_view role) {
    if (auto *area = dynamic_cast<InputArea *>(&node);
        area && area->tabFocusKey().starts_with("composer:") && area->tabFocusKey().ends_with(role))
        return area;
    for (const auto &child : node.children())
        if (auto *area = composerControl(*child, role))
            return area;
    return nullptr;
}

InputArea *areaWithTooltip(Node &node, std::string_view text) {
    if (auto *area = dynamic_cast<InputArea *>(&node); area && area->focusable()) {
        const auto tooltip = area->tooltipContent();
        if (const auto *value = std::get_if<std::string>(&tooltip); value && *value == text)
            return area;
    }
    for (const auto &child : node.children())
        if (auto *area = areaWithTooltip(*child, text))
            return area;
    return nullptr;
}

Node *paneFor(Input &input) {
    for (auto *node = input.parent(); node; node = node->parent())
        for (const auto &child : node->children())
            if (dynamic_cast<blast::TranscriptView *>(child.get()))
                return node;
    assert(false && "Composer must belong to a real Ui conversation pane");
    return nullptr;
}

bool visible(const Node &node) {
    for (const auto *ancestor = &node; ancestor; ancestor = ancestor->parent())
        if (!ancestor->visible())
            return false;
    return true;
}

template <class T> T *visibleNode(Node &node) {
    if (!visible(node))
        return nullptr;
    if (auto *found = dynamic_cast<T *>(&node))
        return found;
    for (const auto &child : node.children())
        if (auto *found = visibleNode<T>(*child))
            return found;
    return nullptr;
}

void hostKey(blast::Ui &ui, InputDispatcher &dispatcher, std::uint32_t sym,
             std::uint32_t modifiers = 0, std::uint32_t utf32 = 0) {
    for (const bool pressed : {true, false}) {
        if (pressed && !KeySymbol::isModifier(sym))
            assert(ui.synchronizeInput(sym));
        InputArea::KeyData event{};
        event.sym = sym;
        event.utf32 = utf32;
        event.modifiers = modifiers;
        event.pressed = pressed;
        if (!ui.handleKey(event))
            dispatcher.keyEvent(sym, utf32, modifiers, pressed);
    }
}

void nativeKey(blast::Ui &ui, InputDispatcher &dispatcher, std::uint32_t sym,
               std::uint32_t modifiers = 0, std::uint32_t utf32 = 0) {
    for (const bool pressed : {true, false})
        if (!ui.handleKey({.sym = sym, .utf32 = utf32, .modifiers = modifiers, .pressed = pressed}))
            dispatcher.keyEvent(sym, utf32, modifiers, pressed);
}

std::array<float, 2> pointerPoint(const Node &node) {
    std::array<float, 2> point{};
    Node::mapToScene(&node, node.width() / 4, node.height() / 2, point[0], point[1]);
    return point;
}

void pointerButton(InputDispatcher &dispatcher, const std::array<float, 2> &point,
                   std::uint32_t button, bool pressed) {
    static std::uint32_t serial = 0;
    ++serial;
    assert(
        dispatcher.pointerButton(point[0], point[1], button, pressed, serial, serial * 10, false));
}

void click(InputDispatcher &dispatcher, const Node &node, std::uint32_t button = BTN_LEFT) {
    const auto point = pointerPoint(node);
    pointerButton(dispatcher, point, button, true);
    pointerButton(dispatcher, point, button, false);
}

Label *labelWithText(Node &node, std::string_view text, bool contains = false) {
    if (auto *label = dynamic_cast<Label *>(&node);
        label && (contains ? label->text().find(text) != std::string::npos : label->text() == text))
        return label;
    for (const auto &child : node.children())
        if (auto *label = labelWithText(*child, text, contains))
            return label;
    return nullptr;
}

Label *visibleLabelContaining(Node &node, std::string_view text) {
    if (!visible(node))
        return nullptr;
    if (auto *label = dynamic_cast<Label *>(&node);
        label && label->text().find(text) != std::string::npos)
        return label;
    for (const auto &child : node.children())
        if (auto *label = visibleLabelContaining(*child, text))
            return label;
    return nullptr;
}

void assertGameButtons(blast::Ui &ui, Node &dock, InputDispatcher &input, Renderer &renderer) {
    const auto clickButton = [&](std::string_view text) {
        const auto *caption = labelWithText(dock, text);
        assert(caption && visible(*caption));
        const auto *button = dynamic_cast<const Button *>(caption->parent());
        assert(button && button->enabled() && caption->font().family.starts_with("Blast Cabinet,"));
        const auto ink = renderer.measureText(caption->text(), caption->fontSize(), caption->font(), 0, 1,
                                              TextAlign::Center, TextEllipsize::End, false);
        assert(ink.width <= caption->width() + 1 && caption->x() + caption->width() <= button->width());
        const auto point = pointerPoint(*button->inputArea());
        assert(input.inputAreaAt(point[0], point[1]) == button->inputArea());
        ui.beginPointerInteraction(point[0], point[1], true);
        for (const bool pressed : {true, false}) {
            assert(!ui.handlePointerButton(BTN_LEFT, pressed, point[0], point[1], false));
            pointerButton(input, point, BTN_LEFT, pressed);
        }
    };
    auto *field = input.focusedArea();
    clickButton("Pause");
    assert(labelWithText(dock, "Resume") && visibleLabelContaining(dock, "Paused"));
    clickButton("Replay");
    assert(labelWithText(dock, "Pause") && !visibleLabelContaining(dock, "Paused"));
    input.setFocus(field);
}

Label *paintedHintAt(Node &node, const blast::SidebarHintRect &row) {
    if (!visible(node))
        return nullptr;
    if (auto *label = dynamic_cast<Label *>(&node)) {
        float x = 0, y = 0;
        Node::mapToScene(label, label->width() / 2, label->height() / 2, x, y);
        if (x >= row.x && x < row.x + row.width && y >= row.y && y < row.y + row.height)
            return label;
    }
    for (const auto &child : node.children())
        if (auto *label = paintedHintAt(*child, row))
            return label;
    return nullptr;
}

Button *primaryButton(Node &node) {
    if (!visible(node))
        return nullptr;
    if (auto *button = dynamic_cast<Button *>(&node);
        button && button->variant() == ButtonVariant::Primary)
        return button;
    for (const auto &child : node.children())
        if (auto *button = primaryButton(*child))
            return button;
    return nullptr;
}

InputArea *memberRow(Node &node, std::string_view nick) {
    if (auto *area = dynamic_cast<InputArea *>(&node))
        for (const auto &child : area->children())
            if (auto *label = dynamic_cast<Label *>(child.get()); label && label->text() == nick)
                return area;
    for (const auto &child : node.children())
        if (auto *area = memberRow(*child, nick))
            return area;
    return nullptr;
}

std::vector<std::array<float, 5>> selectionGeometry(const Node &node) {
    std::vector<std::array<float, 5>> geometry;
    for (const auto &child : node.children())
        if (const auto *rect = dynamic_cast<const RectNode *>(child.get()); rect && rect->visible())
            geometry.push_back(
                {rect->x(), rect->y(), rect->width(), rect->height(), rect->style().borderWidth});
    return geometry;
}

constexpr std::array edgeBuffers{"test/first", "test/second", "test/third", "test/fourth"};
constexpr std::array edgeDrafts{"first draft", "second draft", "third draft", "fourth draft"};

blast::Model edgeModel() {
    blast::Model model;
    model.firstRun = false;
    model.now = 100;
    model.settings.retentionDays = 0;
    model.settings.reducedMotion = true;
    model.settings.typingSend = false;
    model.settings.peopleMode = blast::SidebarMode::Hidden;
    model.identities.emplace_back();
    blast::ServerConfig server;
    server.name = "test";
    server.host = "example.invalid";
    model.servers.push_back(server);
    model.networks["test"].nick = "Me";
    for (std::size_t i = 0; i < edgeBuffers.size(); ++i) {
        auto &buffer = model.buffers[edgeBuffers[i]];
        buffer.id = edgeBuffers[i];
        buffer.server = "test";
        buffer.target = std::string(edgeBuffers[i]).substr(5);
        buffer.kind = "query";
        buffer.draft = edgeDrafts[i];
    }
    model.activeBuffer = edgeBuffers[0];
    model.settings.workspace["selected_server"] = "test";
    return model;
}

template <class T> int visibleCount(Node &node) {
    if (!node.visible())
        return 0;
    int count = dynamic_cast<T *>(&node) ? 1 : 0;
    for (const auto &child : node.children())
        count += visibleCount<T>(*child);
    return count;
}

blast::BufferTitleLine *headerFor(Input &input) {
    for (const auto &child : paneFor(input)->children())
        if (auto *header = dynamic_cast<blast::BufferTitleLine *>(child.get()))
            return header;
    assert(false && "Every conversation keeps its header");
    return nullptr;
}

InputArea *headerTool(Input &input, std::string_view actionLabel) {
    for (const auto &child : headerFor(input)->children())
        if (auto *area = dynamic_cast<InputArea *>(child.get()); area && area->focusable()) {
            const auto tooltip = area->tooltipContent();
            if (const auto *text = std::get_if<std::string>(&tooltip);
                text && text->find(actionLabel) != std::string::npos)
                return area;
        }
    assert(false && "Expected the conversation's actual header tool");
    return nullptr;
}
void shellMotionCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.settings.reducedMotion = false;
    model.settings.fx = FxLevel::Full;
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    buffer.kind = "channel";
    buffer.joined = true;
    buffer.nicks.push_back({.name = "Person", .account = {}, .prefix = {}});
    Theme theme;
    theme.update(model);
    auto &motion = MotionService::instance();
    const bool oldEnabled = motion.enabled();
    const float oldSpeed = motion.speed();
    motion.setEnabled(true);
    motion.setSpeed(.25f);
    Clipboard clipboard;
    PangoRenderer renderer;
    AnimationManager animations;
    InputDispatcher dispatcher;
    Ui ui(model, clipboard);
    ui.root().setAnimationManager(&animations);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&](float width = 2000.f) {
        ui.update(width, 1200, 1);
        ui.root().layout(renderer);
    };
    const auto advance = [&](unsigned milliseconds) {
        g_usleep(milliseconds * 1000);
        animations.tick(0);
        ui.root().layout(renderer);
    };
    frame();
    Sidebar *sidebar = nullptr;
    People *people = nullptr;
    for (const auto &child : ui.root().children()) {
        if (auto *panel = dynamic_cast<Sidebar *>(child.get()))
            sidebar = panel;
        if (auto *panel = dynamic_cast<People *>(child.get()))
            people = panel;
    }
    auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
    assert(sidebar && people && composer);
    auto *pane = paneFor(*composer);
    const float expanded = sidebar->width();
    model.settings.reducedMotion = true;
    ui.execute("toggle-navigation");
    const float compact = sidebar->width();
    ui.execute("toggle-navigation");
    ui.execute("toggle-navigation");
    ui.execute("toggle-people");
    const float peopleExpanded = people->width();
    ui.execute("toggle-people");
    const float peopleCompact = people->width();
    ui.execute("toggle-people");
    model.settings.reducedMotion = false;
    const float chatLeft = pane->x();
    auto *searchArea = areaWithKey(ui.root(), "sidebar-search");
    auto *search = searchArea ? dynamic_cast<Input *>(searchArea->textInputClient()) : nullptr;
    assert(search && visible(*search));
    dispatcher.setFocus(searchArea);
    nativeKey(ui, dispatcher, 'f', 0, 'f');
    frame();
    const auto filterValue = search->value();
    const auto draftValue = composer->value();
    pointerButton(dispatcher, pointerPoint(*searchArea), BTN_LEFT, true);
    ui.execute("toggle-navigation");
    assert(model.settings.workspace.at("native_navigation_mode") == "compact");
    assert(sidebar->width() == compact && sidebar->opacity() == .6f);
    assert(dispatcher.focusedArea() == composer->inputArea() && !dispatcher.pointerCaptured());
    assert(search->value() == filterValue && composer->value() == draftValue);
    assert(!dispatcher.firstTabFocusUnder(search));
    const auto interactive = [](const Node *node) {
        for (; node; node = node->parent())
            if (!node->visible() || !node->hitTestVisible())
                return false;
        return true;
    };
    assert(!interactive(searchArea));
    const auto sidebarGeometry = [&] {
        return std::array{sidebar->x(), sidebar->width(), pane->x(), pane->width()};
    };
    frame();
    assert(pane->x() < chatLeft && pane->width() >= 360);
    const auto compactGeometry = sidebarGeometry();
    ui.root().clearDirty();
    g_usleep(60000);
    animations.tick(0);
    assert(sidebar->opacity() > .6f && sidebar->opacity() < 1.f);
    assert(ui.root().paintDirty() && !ui.root().layoutDirty());
    assert(sidebarGeometry() == compactGeometry);
    auto *handle = areaWithKey(ui.root(), "channel-sidebar-resize");
    float handleX = 0, handleY = 0;
    assert(handle);
    Node::mapToScene(handle, handle->width() / 2, handle->height() / 2, handleX, handleY);
    assert(std::abs(handleX - (sidebar->x() + sidebar->width() + pane->x()) / 2) < .1f);
    ui.execute("toggle-navigation");
    assert(sidebar->width() == 0 && !visible(*sidebar) && !sidebar->hitTestVisible() &&
           sidebar->excludeSubtreeFromTabOrder());
    assert(!dispatcher.firstTabFocusUnder(sidebar));
    ui.execute("toggle-navigation");
    assert(sidebar->width() == expanded && sidebar->hitTestVisible());
    ui.root().layout(renderer);
    assert(interactive(searchArea) && dispatcher.firstTabFocusUnder(search) == searchArea);
    assert(search->value() == filterValue && composer->value() == draftValue);
    advance(800);
    assert(sidebar->width() == expanded && sidebar->opacity() == 1.f);
    ui.execute("toggle-people");
    assert(people->width() == peopleExpanded && people->opacity() == .6f && pane->width() >= 360);
    advance(60);
    assert(people->width() == peopleExpanded && people->opacity() > .6f && people->opacity() < 1.f);
    ui.execute("toggle-people");
    frame();
    assert(people->width() == peopleCompact);
    auto *person = memberRow(ui.root(), "Person");
    assert(person && visible(*person));
    dispatcher.setFocus(person);
    pointerButton(dispatcher, pointerPoint(*person), BTN_LEFT, true);
    ui.execute("toggle-people");
    assert(!dispatcher.pointerCaptured() && dispatcher.focusedArea() != person);
    assert(people->width() == 0 && !visible(*people) && !people->hitTestVisible() &&
           people->excludeSubtreeFromTabOrder());
    ui.execute("toggle-navigation");
    dispatcher.setFocus(handle);
    nativeKey(ui, dispatcher, XKB_KEY_Right);
    frame();
    const float resizedCompact = sidebar->width();
    assert(resizedCompact > compact && resizedCompact < expanded);
    advance(800);
    assert(sidebar->width() == resizedCompact);
    ui.execute("toggle-navigation");
    frame(720);
    const float resized = sidebar->width();
    advance(800);
    assert(sidebar->width() == resized);
    frame();
    model.settings.reducedMotion = true;
    ui.execute("toggle-navigation");
    assert(sidebar->width() == expanded && sidebar->opacity() == 1.f);
    model.settings.reducedMotion = false;
    ui.execute("toggle-navigation");
    advance(60);
    model.settings.fx = FxLevel::Off;
    frame();
    assert(sidebar->width() == resizedCompact && sidebar->opacity() == 1.f);
    advance(800);
    assert(sidebar->width() == resizedCompact);
    model.settings.fx = FxLevel::Full;
    ui.execute("toggle-navigation");
    assert(!visible(*sidebar) && sidebar->width() == 0);
    ui.execute("toggle-navigation");
    assert(sidebar->width() == expanded && sidebar->opacity() == .6f);
    motion.setEnabled(false);
    frame();
    assert(sidebar->width() == expanded && sidebar->opacity() == 1.f);
    motion.setEnabled(true);
    ServerRail *serverRail = nullptr;
    for (const auto &child : ui.root().children())
        if (auto *panel = dynamic_cast<ServerRail *>(child.get()))
            serverRail = panel;
    assert(serverRail);
    const float fullRailWidth = serverRail->width();
    const auto navigationPreference = model.settings.workspace.at("native_navigation_mode");
    ui.execute("toggle-networks");
    assert(serverRail->width() == 0 && !visible(*serverRail) && !serverRail->hitTestVisible() &&
           serverRail->excludeSubtreeFromTabOrder());
    assert(dispatcher.firstTabFocusUnder(serverRail) == nullptr);
    ui.execute("toggle-networks");
    assert(serverRail->width() == fullRailWidth && serverRail->hitTestVisible() &&
           serverRail->opacity() == .6f);
    advance(60);
    assert(serverRail->width() == fullRailWidth && serverRail->opacity() > .6f &&
           serverRail->opacity() < 1.f);
    model.settings.reducedMotion = true;
    frame();
    assert(visible(*serverRail) && serverRail->width() == fullRailWidth &&
           serverRail->opacity() == 1.f);
    assert(model.settings.workspace.at("native_navigation_mode") == navigationPreference);
    model.settings.reducedMotion = false;
    dispatcher.setFocus(composer->inputArea());
    ui.execute("execute-command");
    Node *palettePanel = dispatcher.focusedArea();
    while (palettePanel && palettePanel->opacity() == 1.f)
        palettePanel = palettePanel->parent();
    assert(palettePanel && palettePanel->opacity() == .6f);
    assert(dispatcher.focusedArea() != composer->inputArea());
    frame();
    const std::array paletteBounds{palettePanel->x(), palettePanel->y(), palettePanel->width(),
                                   palettePanel->height()};
    advance(60);
    assert(palettePanel->opacity() > .6f && palettePanel->opacity() < 1.f);
    assert((paletteBounds == std::array{palettePanel->x(), palettePanel->y(), palettePanel->width(),
                                        palettePanel->height()}));
    ui.execute("cancel");
    assert(dispatcher.focusedArea() == composer->inputArea());
    assert(palettePanel->opacity() == 1.f && !visible(*palettePanel));
    ui.execute("jump-channel");
    auto *jump = areaWithKey(ui.root(), "channel-jump");
    assert(jump && visible(*jump) && jump->opacity() == .6f && dispatcher.focusedArea() == jump);
    advance(60);
    assert(jump->opacity() > .6f && jump->opacity() < 1.f);
    model.settings.reducedMotion = true;
    frame();
    assert(jump->opacity() == 1.f);
    ui.execute("cancel");
    assert(!visible(*jump) && jump->opacity() == 1.f);
    model.settings.reducedMotion = false;
    auto *commandButton = areaWithKey(ui.root(), "topbar-command");
    assert(commandButton);
    auto *buttonFill = dynamic_cast<Box *>(commandButton->children().front().get());
    assert(buttonFill);
    dispatcher.pointerMotion(0, 0, 4000);
    frame();
    const auto restingFill = buttonFill->style().fill;
    const auto hoverPoint = pointerPoint(*commandButton);
    dispatcher.pointerMotion(hoverPoint[0], hoverPoint[1], 4001);
    frame();
    assert(commandButton->hovered() && buttonFill->style().fill == restingFill);
    advance(60);
    const auto intermediateFill = buttonFill->style().fill;
    assert(intermediateFill != restingFill && intermediateFill != themeSurfaceColor("hover"));
    dispatcher.pointerMotion(0, 0, 4002);
    frame();
    assert(buttonFill->style().fill == intermediateFill);
    model.settings.fx = FxLevel::Off;
    frame();
    assert(buttonFill->style().fill == restingFill);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
    motion.setSpeed(oldSpeed);
    motion.setEnabled(oldEnabled);
}

void presentation(blast::Ui &ui, const blast::Model &model, std::string_view active,
                  blast::SidebarMode people,
                  blast::SidebarMode navigation = blast::SidebarMode::Expanded) {
    using blast::SidebarMode;
    assert(visibleCount<blast::TranscriptView>(ui.root()) == 1);
    assert(visibleCount<blast::Sidebar>(ui.root()) == int(navigation != SidebarMode::Hidden));
    assert(visibleCount<blast::People>(ui.root()) == int(people != SidebarMode::Hidden));
    assert(visibleCount<blast::BufferTitleLine>(ui.root()) == 1);
    const auto geometry = [&](auto &&self, Node &node) -> void {
        if (visible(node)) {
            if (dynamic_cast<blast::Sidebar *>(&node))
                assert(node.width() ==
                       (navigation == SidebarMode::Expanded ? 250 : 56) * model.settings.scale);
            if (dynamic_cast<blast::People *>(&node))
                assert(node.width() ==
                       (people == SidebarMode::Expanded ? 220 : 56) * model.settings.scale);
        }
        for (const auto &child : node.children())
            self(self, *child);
    };
    geometry(geometry, ui.root());
    assert(model.activeBuffer == active);
    assert(model.settings.workspace.at("visible_buffers") == active);
}

void minimumWindowHeightCheck() {
    using namespace blast;
    Model model;
    Theme theme;
    PangoRenderer renderer;
    theme.update(model);
    assert(themeScale() == 1 && presentationMetrics().fontSize == 15);
    assert(minimumWindowHeight(renderer) == 480);
    const float defaultUiRow = renderer.fontRowExtent(15, themeUiFont());
    const float defaultMessageRow = renderer.fontRowExtent(15, themeMessageFont());
    model.settings.scale = .7f;
    theme.update(model);
    assert(minimumWindowHeight(renderer) == 480);
    model.settings.scale = 2;
    theme.update(model);
    assert(minimumWindowHeight(renderer) >= 960);
    model.settings.scale = .7f;
    model.settings.messageScale = 2;
    theme.update(model);
    const auto largeMessageMinimum = minimumWindowHeight(renderer);
    assert(largeMessageMinimum > 480 && themeScale() == .7f && themeMessageScale() == 2.f);
    assert(largeMessageMinimum ==
           static_cast<std::uint32_t>(std::ceil(
               480.f * (renderer.fontRowExtent(30, themeMessageFont()) / defaultMessageRow))));
    model.settings.messageScale = .7f;
    theme.update(model);
    assert(minimumWindowHeight(renderer) == 480);
    model.settings.messageScale = 1;
    model.settings.scale = 1;
    theme.update(model);
    // Compare resolved native metrics, not names: available faces and their fallbacks vary.
    for (const auto *family : {"sans-serif", "serif", "monospace", "DejaVu Serif",
                               "Liberation Serif", "JetBrains Mono"}) {
        model.settings.uiFont = family;
        model.settings.messageFont.clear();
        theme.update(model);
        const float uiRow = renderer.fontRowExtent(15, themeUiFont());
        const auto uiMinimum = minimumWindowHeight(renderer);
        assert(uiMinimum >= 480 && (uiMinimum > 480) == (uiRow > defaultUiRow));
        model.settings.uiFont.clear();
        model.settings.messageFont = family;
        theme.update(model);
        const float messageRow = renderer.fontRowExtent(15, themeMessageFont());
        const auto messageMinimum = minimumWindowHeight(renderer);
        assert(messageMinimum >= 480 && (messageMinimum > 480) == (messageRow > defaultMessageRow));
    }
}

void retainedBufferStateCheck(bool directMessage, blast::SidebarMode peoplePreference) {
    using namespace blast;
    constexpr std::array buffers{"test/#channel", "test/#second", "test/#third", "test/#fourth"};
    constexpr std::array drafts{"channel draft", "second draft", "third draft", "fourth draft"};
    std::string destination = directMessage ? "test/person" : "test/*server*";
    const std::string destinationDraft = directMessage ? "private draft" : "server draft";
    Clipboard clipboard;
    {
        Storage storage;
        Model model;
        storage.load(model);
        model = Model{};
        model.firstRun = false;
        model.now = 100;
        model.settings.retentionDays = 0;
        model.settings.reducedMotion = true;
        model.settings.typingSend = false;
        model.settings.peopleMode = peoplePreference;
        model.identities.emplace_back();
        ServerConfig server;
        server.name = "test";
        server.host = "example.invalid";
        model.servers.push_back(server);
        model.networks["test"].name = "Retained editor regression network";
        model.networks["test"].nick = "Me";
        for (std::size_t i = 0; i < drafts.size(); ++i) {
            auto &buffer = model.buffers[buffers[i]];
            buffer.id = buffers[i];
            buffer.server = "test";
            buffer.target = std::string(buffers[i]).substr(5);
            buffer.draft = drafts[i];
            buffer.kind = "channel";
            buffer.joined = true;
            buffer.nicks.push_back({.name = "Person", .account = {}, .prefix = {}});
        }
        auto &target = model.buffers[destination];
        target.id = destination;
        target.server = "test";
        target.target = directMessage ? "Person" : "*server*";
        target.kind = directMessage ? "query" : "server";
        target.draft = destinationDraft;
        if (directMessage) {
            Message incoming;
            incoming.id = "fresh-query-message";
            incoming.nick = "Person";
            incoming.text = "Opening this conversation must acknowledge its visible transcript.";
            incoming.time = "2026-11-07T13:43:05.545Z";
            incoming.timestamp = 1794058985545000000LL;
            target.messages.push_back(std::move(incoming));
            ++target.messagesRevision;
            target.unread = 1;
        }
        model.activeBuffer = buffers[0];
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        ui.update(2000, 1200, 1);
        presentation(ui, model, buffers[0], peoplePreference);
        std::array<Input *, 4> inputs{};
        std::array<Node *, 4> panes{};
        std::array<Input::EditingState, 4> states;
        std::array<Input::EditHistory, 4> histories;
        const auto documentMatches = [](const Input &input, const Input::EditingState &expected) {
            const auto actual = input.editingState();
            // Native layout may clamp caret scrolling, never the retained document.
            return actual.current == expected.current &&
                   actual.preeditBase == expected.preeditBase &&
                   actual.preeditStart == expected.preeditStart &&
                   actual.preeditLength == expected.preeditLength &&
                   actual.preeditCaretHidden == expected.preeditCaretHidden &&
                   actual.history == expected.history;
        };
        for (std::size_t i = 0; i < drafts.size(); ++i) {
            ui.execute("buffer:" + std::string(buffers[i]));
            inputs[i] = inputWithText(ui.root(), drafts[i]);
            assert(inputs[i] && visible(*inputs[i]));
            panes[i] = paneFor(*inputs[i]);
            assert(inputs[i]->insertText("!"));
            ui.execute("undo");
            dispatcher.setFocus(inputs[i]->inputArea());
            ui.root().layout(renderer);
            RectNode *caret = nullptr;
            for (const auto &child : inputs[i]->children())
                for (const auto &layer : child->children())
                    if (auto *rect = dynamic_cast<RectNode *>(layer.get());
                        rect && rect->zIndex() == 1)
                        caret = rect;
            assert(caret && caret->visible());
            const auto activeState = inputs[i]->editingState();
            const auto activeIme = inputs[i]->textInputState();
            ui.setWindowActive(false);
            ui.update(2000, 1200, 1);
            ui.root().layout(renderer);
            assert(!caret->visible() && dispatcher.focusedArea() == inputs[i]->inputArea());
            dispatcher.setFocus(nullptr);
            dispatcher.setFocus(inputs[i]->inputArea());
            ui.root().layout(renderer);
            assert(!caret->visible());
            assert(documentMatches(*inputs[i], activeState));
            const auto inactiveIme = inputs[i]->textInputState();
            assert(activeIme.cursorRectX == inactiveIme.cursorRectX &&
                   activeIme.cursorRectY == inactiveIme.cursorRectY &&
                   activeIme.cursorRectWidth == inactiveIme.cursorRectWidth &&
                   activeIme.cursorRectHeight == inactiveIme.cursorRectHeight);
            ui.setWindowActive(true);
            ui.root().layout(renderer);
            assert(caret->visible() && dispatcher.focusedArea() == inputs[i]->inputArea());
            assert(documentMatches(*inputs[i], activeState));
            auto state = inputs[i]->editingState();
            state.current.cursorPos = 3;
            state.current.selectionAnchor = 1;
            state.scrollY = float(17 * (i + 1));
            inputs[i]->restoreEditingState(state);
            states[i] = inputs[i]->editingState();
            histories[i] = *states[i].history;
            assert(!states[i].history->redo.empty());
        }
        ui.execute("buffer:" + std::string(buffers[0]));
        const auto channelUndo = states[0].history->undo;
        const auto channelRedo = states[0].history->redo;
        auto *retainedSearch = headerTool(*inputs[0], "Search conversation");
        assert(retainedSearch);
        const auto unchanged = [&] {
            assert(model.activeBuffer == buffers[0]);
            assert(model.settings.peopleMode == peoplePreference);
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                assert(inputWithText(ui.root(), drafts[i]) == inputs[i]);
                assert(documentMatches(*inputs[i], states[i]) &&
                       states[i].history->undo == histories[i].undo &&
                       states[i].history->redo == histories[i].redo);
                assert(visible(*panes[i]) == (i == 0));
            }
            assert(visible(*headerFor(*inputs[0])));
            auto *search = headerTool(*inputs[0], "Search conversation");
            auto *more = headerTool(*inputs[0], "More conversation actions");
            // Narrow native headers intentionally fold Search into More. The
            // responsive-header consumer below verifies that menu action and focus.
            assert(search == retainedSearch && more && visible(*more) && more->focusable() &&
                   (more->acceptedButtons() & InputArea::buttonMask({BTN_LEFT})) != 0 &&
                   (visible(*search) || search->excludeSubtreeFromTabOrder()));
        };
        // Scale changes and compact navigation retain each real native editor.
        for (const float scale : {.7f, 1.f, 2.f}) {
            model.settings.scale = scale;
            theme.update(model);
            const auto minimumHeight = minimumWindowHeight(renderer);
            assert(minimumHeight >= (scale == 2 ? 960u : 480u));
            ui.update(720, minimumHeight, 1);
            ui.root().layout(renderer);
            unchanged();
            ui.update(2400, 1200, 1);
            unchanged();
            ui.execute("toggle-navigation");
            unchanged();
            assert(visibleCount<Sidebar>(ui.root()) == 1);
            ui.execute("toggle-navigation");
            unchanged();
            assert(visibleCount<Sidebar>(ui.root()) == 0);
            ui.execute("toggle-navigation");
            unchanged();
        }
        // Live family changes use the same declared minimum as startup and keep editors.
        for (const auto *family : {"sans-serif", "serif", "monospace"}) {
            model.settings.uiFont = family;
            model.settings.messageFont = family;
            theme.update(model);
            ui.update(720, minimumWindowHeight(renderer), 1);
            ui.root().layout(renderer);
            unchanged();
        }
        model.settings.uiFont = model.settings.messageFont = "DejaVu Serif";
        for (const int messageWeight : {400, 700, 400})
            for (const int uiWeight : {400, 700, 400}) {
                model.settings.uiFontWeight = uiWeight;
                model.settings.messageFontWeight = messageWeight;
                theme.update(model);
                ui.update(720, minimumWindowHeight(renderer), 1);
                ui.root().layout(renderer);
                unchanged();
                assert(static_cast<int>(themeUiFont().weight) == uiWeight);
                assert(static_cast<int>(themeMessageFont().weight) == messageWeight);
                for (std::size_t i = 0; i < inputs.size(); ++i) {
                    auto *text = labelWithText(*inputs[i], drafts[i], true);
                    assert(text && text->font() == themeMessageFont());
                    assert(renderer
                               .measureText(text->text(), text->fontSize(), text->font(), 0, 0,
                                            TextAlign::Start, TextEllipsize::End, true)
                               .width ==
                           renderer
                               .measureText(drafts[i], text->fontSize(), themeMessageFont(), 0, 0,
                                            TextAlign::Start, TextEllipsize::End, false)
                               .width);
                }
            }
        model.settings.uiFont.clear();
        model.settings.messageFont.clear();
        model.settings.scale = 1;
        theme.update(model);
        ui.update(2000, 1200, 1);
        unchanged();
        ui.execute("buffer:" + destination);
        auto *active = inputWithText(ui.root(), destinationDraft);
        assert(active && active != inputs[0] && visible(*active));
        presentation(ui, model, destination, SidebarMode::Hidden);
        assert(model.settings.peopleMode == peoplePreference);
        if (directMessage) {
            // Visible composition must establish actual read eligibility, not just a caret.
            model.now += 1;
            ui.update(2000, 1200, 1);
            ui.root().layout(renderer);
            model.now += 1;
            ui.update(2000, 1200, 1);
            ui.root().layout(renderer);
            auto *title = labelWithText(*headerFor(*active), model.buffers.at(destination).target);
            assert(title && visible(*title) && title->width() > 0);
            assert(dispatcher.focusedArea() == active->inputArea());
            assert(
                std::any_of(model.actions.begin(), model.actions.end(), [&](const Action &action) {
                    return action.type == "read" && action.buffer == destination;
                }));
        }
        assert(active->insertText("!"));
        ui.execute("undo");
        auto destinationState = active->editingState();
        destinationState.current.cursorPos = 4;
        destinationState.current.selectionAnchor = 1;
        destinationState.scrollY = 29;
        active->restoreEditingState(destinationState);
        destinationState = active->editingState();
        const auto destinationUndo = destinationState.history->undo;
        const auto destinationRedo = destinationState.history->redo;
        assert(!destinationRedo.empty());
        ui.execute("buffer:" + std::string(buffers[0]));
        assert(inputWithText(ui.root(), drafts[0]) == inputs[0] && visible(*inputs[0]));
        assert(documentMatches(*inputs[0], states[0]) &&
               dispatcher.focusedArea() == inputs[0]->inputArea());
        assert(states[0].history->undo == channelUndo && states[0].history->redo == channelRedo);
        // After a legitimate offset clamp, the native insertion rectangle still
        // belongs to the actual visible text viewport (not an inactive caret node).
        const Node *viewport = nullptr;
        for (const auto &child : inputs[0]->children())
            if (child->clipChildren())
                viewport = child.get();
        assert(viewport && visible(*viewport));
        const auto caret = inputs[0]->textInputState();
        float left, top, right, bottom;
        Node::mapToScene(viewport, 0, 0, left, top);
        Node::mapToScene(viewport, viewport->width(), viewport->height(), right, bottom);
        assert(caret.cursorRectWidth > 0 && caret.cursorRectHeight > 0 &&
               caret.cursorRectX >= std::min(left, right) - .5f &&
               caret.cursorRectY >= std::min(top, bottom) - .5f &&
               caret.cursorRectX + caret.cursorRectWidth <= std::max(left, right) + .5f &&
               caret.cursorRectY + caret.cursorRectHeight <= std::max(top, bottom) + .5f);
        presentation(ui, model, buffers[0], peoplePreference);
        ui.execute("buffer:" + std::string(buffers[1]));
        assert(model.activeBuffer == buffers[1] && visible(*inputs[1]));
        ui.execute("buffer:" + destination);
        assert(active->editingStateMatches(destinationState) && visible(*active));

        if (directMessage) {
            static_cast<TextInputClient &>(*active).textInputApplyEdit({.commitText = {},
                                                                        .preeditText = "猫",
                                                                        .preeditCursorBegin = 3,
                                                                        .preeditCursorEnd = 3,
                                                                        .hasPreedit = true});
            const auto composing = active->editingState();
            assert(active->composing() && model.bufferRenamed);
            const auto oldId = destination;
            destination = "test/renamed-person";
            auto renamed = model.buffers.extract(oldId);
            renamed.key() = renamed.mapped().id = destination;
            renamed.mapped().target = "RenamedPerson";
            model.buffers.insert(std::move(renamed));
            model.activeBuffer = destination;
            model.bufferRenamed(oldId, destination);
            assert(model.settings.workspace.at("visible_buffers") == destination);
            assert(active->editingStateMatches(composing));
            assert(dispatcher.focusedArea() == active->inputArea());
            assert(composing.history->undo == destinationUndo &&
                   composing.history->redo == destinationRedo);
            static_cast<TextInputClient &>(*active).textInputResetPreedit();
            assert(active->editingStateMatches(destinationState));
        }
        const auto actions = model.actions.size();
        ui.execute("buffer:" + std::string(buffers[3]));
        assert(inputWithText(ui.root(), drafts[3]) == inputs[3] && visible(*inputs[3]));
        assert(documentMatches(*inputs[3], states[3]) &&
               states[3].history->undo == histories[3].undo &&
               states[3].history->redo == histories[3].redo);
        ui.execute("buffer:" + destination);
        assert(std::none_of(model.actions.begin() + actions, model.actions.end(),
                            [](const Action &action) { return action.type == "part"; }));
        assert(active->editingStateMatches(destinationState));
        presentation(ui, model, destination, SidebarMode::Hidden);
        ui.flush();
        assert(model.buffers.at(destination).draft == destinationDraft);
        for (std::size_t i = 0; i < drafts.size(); ++i)
            assert(model.buffers.at(buffers[i]).draft == drafts[i]);
        const auto frame = [&](float width = 2000, float height = 1200) {
            ui.update(width, height, 1);
            ui.root().layout(renderer);
        };
        // Complete retained-document checks before testing laid-out panel geometry.
        ui.execute("buffer:" + std::string(buffers[0]));
        frame();
        const auto panelEditingState = inputs[0]->editingState();
        const auto panelState = [&](SidebarMode people, SidebarMode navigation) {
            frame();
            presentation(ui, model, buffers[0], people, navigation);
            auto *identity =
                labelWithText(*headerFor(*inputs[0]), model.buffers.at(buffers[0]).target);
            assert(identity && visible(*identity) && identity->width() > 0);
            auto *channel = areaWithKey(ui.root(), std::string("buffer:") + buffers[0]);
            assert(channel && visible(*channel) == (navigation != SidebarMode::Hidden));
            auto *channelName = labelWithText(*channel, model.buffers.at(buffers[0]).target);
            assert(channelName && visible(*channelName) == (navigation == SidebarMode::Expanded));
            auto *person = memberRow(ui.root(), "Person");
            if (people == SidebarMode::Hidden) {
                assert(!person || !visible(*person));
            } else {
                assert(person && visible(*person));
                auto *nick = labelWithText(*person, "Person");
                assert(nick && visible(*nick) == (people == SidebarMode::Expanded));
                if (people == SidebarMode::Compact)
                    assert(person->width() <= 56 && person->height() > 0);
            }
            assert(inputs[0]->editingStateMatches(panelEditingState));
            assert(model.buffers.at(buffers[0]).draft == drafts[0]);
        };
        const auto peopleCycle =
            peoplePreference == SidebarMode::Expanded
                ? std::array{SidebarMode::Compact, SidebarMode::Hidden, SidebarMode::Expanded}
            : peoplePreference == SidebarMode::Compact
                ? std::array{SidebarMode::Hidden, SidebarMode::Expanded, SidebarMode::Compact}
                : std::array{SidebarMode::Expanded, SidebarMode::Compact, SidebarMode::Hidden};
        // Commands and the actual native tools both traverse all three presentations.
        for (const bool button : {false, true}) {
            for (const auto navigation :
                 {SidebarMode::Compact, SidebarMode::Hidden, SidebarMode::Expanded}) {
                if (button) {
                    auto *toggle = areaWithKey(ui.root(), "topbar-navigation");
                    assert(toggle && visible(*toggle));
                    click(dispatcher, *toggle);
                } else {
                    ui.execute("toggle-navigation");
                }
                panelState(peoplePreference, navigation);
                unchanged();
            }
            for (const auto people : peopleCycle) {
                if (button)
                    click(dispatcher, *headerTool(*inputs[0], "People"));
                else
                    ui.execute("toggle-people");
                panelState(people, SidebarMode::Expanded);
                assert(model.settings.peopleMode == people);
            }
            unchanged();
        }
        for (int step = 0; step < 3 && model.settings.peopleMode != SidebarMode::Expanded; ++step)
            ui.execute("toggle-people");
        frame(820, 650);
        presentation(ui, model, buffers[0], SidebarMode::Compact, SidebarMode::Compact);
        frame(720, 480);
        presentation(ui, model, buffers[0], SidebarMode::Compact, SidebarMode::Compact);
        assert(model.settings.peopleMode == SidebarMode::Expanded);
        assert(model.settings.workspace.at("native_navigation_mode") == "expanded");
        frame();
        presentation(ui, model, buffers[0], SidebarMode::Expanded);
        auto *navigationToggle = areaWithKey(ui.root(), "topbar-navigation");
        auto *peopleToggle = headerTool(*inputs[0], "People");
        assert(navigationToggle && visible(*navigationToggle) && visible(*peopleToggle));
        // Both completed clicks queue before one native update; each must advance the mode.
        click(dispatcher, *navigationToggle);
        click(dispatcher, *navigationToggle);
        click(dispatcher, *peopleToggle);
        click(dispatcher, *peopleToggle);
        frame();
        panelState(SidebarMode::Hidden, SidebarMode::Hidden);
        assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
        assert(model.settings.peopleMode == SidebarMode::Hidden);
        ui.execute("toggle-navigation");
        for (int step = 0; step < 3 && model.settings.peopleMode != peoplePreference; ++step)
            ui.execute("toggle-people");
        frame();
        unchanged();
        // Responsive fitting is presentation only; widening restores each preferred mode.
        frame(720, 480);
        assert(model.settings.peopleMode == peoplePreference);
        assert(model.settings.workspace.at("native_navigation_mode") == "expanded");
        frame();
        panelState(peoplePreference, SidebarMode::Expanded);
        unchanged();
        frame(360, 480);
        presentation(ui, model, buffers[0], SidebarMode::Hidden, SidebarMode::Compact);
        assert(model.settings.peopleMode == peoplePreference);
        for (const auto constrainedPeople : peopleCycle) {
            ui.execute("toggle-people");
            frame(360, 480);
            assert(model.settings.peopleMode == constrainedPeople);
            assert(visibleCount<People>(ui.root()) == 0);
            assert(inputs[0]->editingStateMatches(panelEditingState));
        }
        ui.execute("toggle-navigation");
        frame(360, 480);
        assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
        assert(visibleCount<Sidebar>(ui.root()) == 0);
        ui.execute("toggle-navigation");
        frame();
        panelState(peoplePreference, SidebarMode::Expanded);
        ui.execute("toggle-navigation");
        ui.execute("toggle-navigation");
        panelState(peoplePreference, SidebarMode::Hidden);
        frame(720, 480);
        assert(visibleCount<Sidebar>(ui.root()) == 0);
        frame();
        panelState(peoplePreference, SidebarMode::Hidden);
        ui.execute("toggle-navigation");
        unchanged();
        // A temporary Hidden→Compact jump still reserves real space for the transcript.
        ui.execute("toggle-navigation");
        ui.execute("toggle-navigation");
        for (int step = 0; step < 3 && model.settings.peopleMode != SidebarMode::Expanded; ++step)
            ui.execute("toggle-people");
        frame(720, 480);
        presentation(ui, model, buffers[0], SidebarMode::Expanded, SidebarMode::Hidden);
        for (const bool cancel : {true, false}) {
            dispatcher.setFocus(inputs[0]->inputArea());
            ui.execute("jump-channel");
            frame(720, 480);
            presentation(ui, model, buffers[0], SidebarMode::Compact, SidebarMode::Compact);
            auto *jump = areaWithKey(ui.root(), "channel-jump");
            assert(jump && visible(*jump));
            bool checkedTranscriptWidth = false;
            for (const auto &child : paneFor(*inputs[0])->children())
                if (auto *transcript = dynamic_cast<TranscriptView *>(child.get())) {
                    assert(visible(*transcript) && transcript->width() >= 360);
                    checkedTranscriptWidth = true;
                }
            assert(checkedTranscriptWidth);
            assert(model.settings.peopleMode == SidebarMode::Expanded);
            assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
            if (cancel) {
                nativeKey(ui, dispatcher, XKB_KEY_Escape);
            } else {
                auto *sidebar = visibleNode<Sidebar>(ui.root());
                assert(sidebar);
                Label *choice = nullptr;
                for (const auto &hint : sidebar->hintRects())
                    if (hint.buffer == buffers[1])
                        choice = paintedHintAt(*jump, hint);
                assert(choice && visible(*choice));
                const auto keys = choice->text();
                for (const auto key : keys) {
                    nativeKey(ui, dispatcher, key, 0, key);
                    frame(720, 480);
                }
            }
            frame(720, 480);
            const auto selected = cancel ? 0 : 1;
            presentation(ui, model, buffers[selected], SidebarMode::Expanded, SidebarMode::Hidden);
            assert(!visible(*jump) && dispatcher.focusedArea() == inputs[selected]->inputArea());
            assert(inputs[0]->editingStateMatches(panelEditingState));
            assert(model.settings.peopleMode == SidebarMode::Expanded);
            assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
            ui.execute("buffer:" + std::string(buffers[0]));
            frame(720, 480);
        }
        for (int step = 0; step < 3 && model.settings.peopleMode != peoplePreference; ++step)
            ui.execute("toggle-people");
        ui.execute("toggle-navigation");
        frame();
        unchanged();

        ui.execute("buffer:" + destination);
        assert(documentMatches(*active, destinationState) &&
               destinationState.history->undo == destinationUndo &&
               destinationState.history->redo == destinationRedo);
        ui.execute("buffer:" + std::string(buffers[0]));
        for (int step = 0; step < 3 && model.settings.peopleMode != SidebarMode::Expanded; ++step)
            ui.execute("toggle-people");
        frame();
        // A resize delivered with a queued click determines the choice, not the preceding frame.
        click(dispatcher, *navigationToggle);
        frame(700, 480);
        presentation(ui, model, buffers[0], SidebarMode::Expanded, SidebarMode::Hidden);
        assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
        assert(model.settings.peopleMode == SidebarMode::Expanded);
        ui.execute("toggle-navigation");
        frame(860, 480);
        if (directMessage) {
            // A queued DM switch and navigation toggle still apply to the retained DM editor.
            auto *sidebar = visibleNode<Sidebar>(ui.root());
            assert(sidebar);
            auto *query = areaWithKey(*sidebar, "buffer:" + destination);
            assert(query && visible(*query));
            click(dispatcher, *query);
            click(dispatcher, *navigationToggle);
            frame(860, 480);
            presentation(ui, model, destination, SidebarMode::Hidden, SidebarMode::Compact);
            assert(model.settings.workspace.at("native_navigation_mode") == "compact");
            assert(model.settings.peopleMode == SidebarMode::Expanded);
            assert(model.buffers.at(destination).draft == destinationDraft);
            ui.execute("toggle-navigation");
            ui.execute("toggle-navigation");
        } else {
            ui.execute("buffer:" + destination);
        }
        for (int step = 0; step < 3 && model.settings.peopleMode != peoplePreference; ++step)
            ui.execute("toggle-people");
        frame();
        ui.execute("toggle-navigation");
        ui.execute("toggle-navigation");
        assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
        storage.save(model);
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
    {
        Storage storage;
        Model restarted;
        storage.load(restarted);
        assert(!restarted.firstRun && restarted.activeBuffer == destination);
        assert(restarted.settings.peopleMode == peoplePreference);
        assert(restarted.settings.workspace.at("native_navigation_mode") == "hidden");
        Theme theme;
        theme.update(restarted);
        InputDispatcher dispatcher;
        Ui ui(restarted, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        ui.update(2000, 1200, 1);
        presentation(ui, restarted, destination, SidebarMode::Hidden, SidebarMode::Hidden);
        auto *active = inputWithText(ui.root(), destinationDraft);
        assert(active && visible(*active));
        for (std::size_t i = 0; i < drafts.size(); ++i) {
            assert(restarted.buffers.at(buffers[i]).draft == drafts[i]);
            ui.execute("buffer:" + std::string(buffers[i]));
            auto *input = inputWithText(ui.root(), drafts[i]);
            assert(input && visible(*input) && !visible(*active));
        }
        ui.execute("buffer:" + std::string(buffers[0]));
        presentation(ui, restarted, buffers[0], peoplePreference, SidebarMode::Hidden);
        assert(restarted.settings.peopleMode == peoplePreference);
        ui.flush();
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
}

void nativePanelResizeCheck() {
    using namespace blast;
    for (const float scale : {1.f, 1.5f}) {
        Storage storage;
        Model model;
        storage.load(model);
        model = edgeModel();
        model.settings.scale = scale;
        model.settings.workspace["native_navigation_mode"] = "expanded";
        Clipboard clipboard;
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        const auto frame = [&](float width = 2400.f) {
            ui.update(width, 1200, 1);
            ui.applyPendingResize();
            ui.root().layout(renderer);
        };
        frame();
        auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
        assert(composer && visible(*composer));
        auto state = composer->editingState();
        state.current.cursorPos = 4;
        state.current.selectionAnchor = 1;
        composer->restoreEditingState(state);
        state = composer->editingState();
        dispatcher.setFocus(composer->inputArea());
        std::string expectedNavigation = "expanded";
        const auto unchanged = [&] {
            assert(model.activeBuffer == edgeBuffers[0]);
            assert(model.settings.peopleMode == SidebarMode::Hidden);
            assert(model.settings.workspace.at("native_navigation_mode") == expectedNavigation);
            assert(inputWithText(ui.root(), edgeDrafts[0]) == composer);
            assert(composer->editingStateMatches(state));
            assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
        };
        const auto drag = [&](std::string_view key, float logicalDelta) {
            auto *handle = areaWithKey(ui.root(), key);
            assert(handle && visible(*handle));
            const auto start = pointerPoint(*handle);
            pointerButton(dispatcher, start, BTN_LEFT, true);
            assert(dispatcher.pointerCaptured());
            // Leave the narrow handle: native capture must retain the drag.
            const std::array end{start[0] + logicalDelta * scale, start[1]};
            dispatcher.pointerMotion(end[0], end[1], 1000);
            frame();
            assert(dispatcher.pointerCaptured());
            pointerButton(dispatcher, end, BTN_LEFT, false);
            assert(!dispatcher.pointerCaptured());
            frame();
            unchanged();
            assert(dispatcher.focusedArea() == composer->inputArea());
        };
        auto *rail = areaWithKey(ui.root(), "server-rail-resize");
        auto *channels = areaWithKey(ui.root(), "channel-sidebar-resize");
        assert(rail && channels && visible(*rail) && visible(*channels));
        const auto liveStart = pointerPoint(*rail);
        pointerButton(dispatcher, liveStart, BTN_LEFT, true);
        dispatcher.pointerMotion(liveStart[0] + 12 * scale, liveStart[1], 1001);
        dispatcher.pointerMotion(liveStart[0] + 20 * scale, liveStart[1], 1002);
        assert(std::abs(pointerPoint(*rail)[0] - liveStart[0]) < .1f);
        frame();
        assert(std::abs(pointerPoint(*rail)[0] - liveStart[0] - 20 * scale) < .1f);
        assert(dispatcher.pointerCaptured());
        dispatcher.cancelPointerCapture();
        frame();
        drag("server-rail-resize", -20);
        // Batched native motions do not move geometry until the surface tick; release
        // still applies its own latest scene coordinate when no tick has arrived.
        const auto batchedStart = pointerPoint(*rail);
        pointerButton(dispatcher, batchedStart, BTN_LEFT, true);
        dispatcher.pointerMotion(batchedStart[0] + 12 * scale, batchedStart[1], 1001);
        dispatcher.pointerMotion(batchedStart[0] + 20 * scale, batchedStart[1], 1002);
        assert(std::abs(pointerPoint(*rail)[0] - batchedStart[0]) < .1f);
        const std::array batchedEnd{batchedStart[0] + 24 * scale, batchedStart[1]};
        pointerButton(dispatcher, batchedEnd, BTN_LEFT, false);
        assert(std::abs(std::stof(model.settings.workspace.at("server_rail_width")) - 100) < .1f);
        frame();
        assert(std::abs(pointerPoint(*rail)[0] - batchedEnd[0]) < .1f);
        frame();
        assert(std::abs(pointerPoint(*rail)[0] - batchedEnd[0]) < .1f);
        drag("server-rail-resize", -24);

        // Pending coordinates belong only to their original capture and geometry.
        for (int transition = 0; transition < 5; ++transition) {
            const auto start = pointerPoint(*rail);
            pointerButton(dispatcher, start, BTN_LEFT, true);
            dispatcher.pointerMotion(start[0] + 32 * scale, start[1], 1003);
            if (transition == 0)
                dispatcher.cancelPointerCapture();
            else if (transition == 1)
                frame(720);
            else if (transition == 2) {
                model.settings.scale = scale + .25f;
                frame();
                model.settings.scale = scale;
            } else if (transition == 3)
                ui.execute("settings");
            else
                ui.execute("toggle-navigation");
            frame();
            assert(!dispatcher.pointerCaptured());
            assert(std::abs(std::stof(model.settings.workspace.at("server_rail_width")) - 76) <
                   .1f);
            pointerButton(dispatcher, start, BTN_LEFT, false);
            if (transition == 3)
                ui.execute("settings"); // Dismiss only; composer Cancel would collapse selection.
            else if (transition == 4) {
                ui.execute("toggle-navigation");
                ui.execute("toggle-navigation");
            }
            frame();
            assert(std::abs(pointerPoint(*rail)[0] - start[0]) < .1f);
        }
        dispatcher.setFocus(composer->inputArea());
        const auto railBefore = pointerPoint(*rail);
        const auto channelsBefore = pointerPoint(*channels);
        drag("server-rail-resize", 24);
        assert(std::abs(pointerPoint(*rail)[0] - railBefore[0] - 24 * scale) < .1f);
        assert(std::abs(pointerPoint(*channels)[0] - channelsBefore[0] - 24 * scale) < .1f);
        assert(std::abs(std::stof(model.settings.workspace.at("server_rail_width")) - 100) < .1f);
        const auto channelStart = pointerPoint(*channels);
        drag("channel-sidebar-resize", 48);
        assert(std::abs(pointerPoint(*channels)[0] - channelStart[0] - 48 * scale) < .1f);
        assert(std::abs(std::stof(model.settings.workspace.at("channel_sidebar_width")) - 298) <
               .1f);
        assert(std::abs(pointerPoint(*rail)[0] - railBefore[0] - 24 * scale) < .1f);
        for (const auto key : {"server-rail-resize", "channel-sidebar-resize"})
            drag(key, 10000);
        assert(std::stof(model.settings.workspace.at("server_rail_width")) == 160);
        assert(std::stof(model.settings.workspace.at("channel_sidebar_width")) == 420);
        assert(composer->width() > 0 && visible(*composer));
        for (const auto key : {"server-rail-resize", "channel-sidebar-resize"})
            drag(key, -10000);
        assert(std::stof(model.settings.workspace.at("server_rail_width")) == 56);
        assert(std::stof(model.settings.workspace.at("channel_sidebar_width")) == 160);
        dispatcher.setFocus(channels);
        nativeKey(ui, dispatcher, XKB_KEY_Right);
        frame();
        assert(std::stof(model.settings.workspace.at("channel_sidebar_width")) == 168);
        unchanged();
        dispatcher.setFocus(composer->inputArea());
        drag("server-rail-resize", 44);
        drag("channel-sidebar-resize", 130);
        const auto savedRail = pointerPoint(*rail);
        const auto savedChannels = pointerPoint(*channels);
        frame(720);
        unchanged();
        assert(std::stof(model.settings.workspace.at("server_rail_width")) == 100);
        assert(std::stof(model.settings.workspace.at("channel_sidebar_width")) == 298);
        frame();
        assert(std::abs(pointerPoint(*rail)[0] - savedRail[0]) < .1f);
        assert(std::abs(pointerPoint(*channels)[0] - savedChannels[0]) < .1f);
        auto *serverRow = areaWithKey(ui.root(), "server:test");
        auto *networkToggle = areaWithKey(ui.root(), "topbar-networks");
        assert(serverRow && networkToggle);
        Node *ancestor = serverRow;
        while (ancestor && !dynamic_cast<ServerRail *>(ancestor))
            ancestor = ancestor->parent();
        auto *serverRail = dynamic_cast<ServerRail *>(ancestor);
        assert(serverRail);
        assert(!areaWithKey(*serverRail, "rail-add-server") &&
               !areaWithKey(*serverRail, "rail-settings") &&
               !areaWithKey(*serverRail, "rail-mark-all-read"));
        const float reclaimedRailExtent = serverRail->width() + 12 * scale;
        const auto visibleComposerWidth = composer->width();
        const auto visibleSidebarX = pointerPoint(*channels)[0];
        const auto hiddenState = [&] {
            assert(!visible(*serverRail) && serverRail->width() == 0);
            assert(!visible(*serverRow) && !visible(*rail));
            assert(dispatcher.firstTabFocusUnder(serverRail) == nullptr &&
                   dispatcher.firstTabFocusUnder(rail) == nullptr);
            assert(std::stof(model.settings.workspace.at("server_rail_width")) == 100);
            assert(model.settings.workspace.at("native_server_rail_visible") == "false");
            unchanged();
        };
        for (const bool touch : {false, true}) {
            const auto point = pointerPoint(*serverRow);
            dispatcher.setFocus(serverRow);
            ui.beginPointerInteraction(point[0], point[1]);
            assert(!ui.handlePointerButton(BTN_LEFT, true, point[0], point[1], touch));
            dispatcher.pointerButton(point[0], point[1], BTN_LEFT, true, 301, 3010, touch);
            ui.execute("toggle-networks");
            frame();
            hiddenState();
            assert(!dispatcher.pointerCaptured() && dispatcher.focusedArea() != serverRow);
            assert(std::abs(composer->width() - visibleComposerWidth - reclaimedRailExtent) < .1f);
            assert(std::abs(pointerPoint(*channels)[0] - visibleSidebarX + reclaimedRailExtent) <
                   .1f);
            ui.execute("toggle-networks");
            frame();
            assert(visible(*serverRow) && visible(*rail));
            assert(ui.handlePointerButton(BTN_LEFT, false, point[0], point[1], touch));
            frame();
            unchanged();
            assert(std::abs(composer->width() - visibleComposerWidth) < .1f);
        }
        click(dispatcher, *networkToggle);
        frame();
        hiddenState();
        click(dispatcher, *networkToggle);
        frame();
        unchanged();
        const auto dragPoint = pointerPoint(*rail);
        pointerButton(dispatcher, dragPoint, BTN_LEFT, true);
        dispatcher.pointerMotion(dragPoint[0] + 32 * scale, dragPoint[1], 1004);
        ui.execute("toggle-networks");
        frame();
        hiddenState();
        assert(!dispatcher.pointerCaptured());
        pointerButton(dispatcher, dragPoint, BTN_LEFT, false);
        ui.execute("toggle-networks");
        frame();
        dispatcher.setFocus(composer->inputArea());
        expectedNavigation = "compact";
        ui.execute("toggle-navigation");
        frame();
        unchanged();
        assert(visible(*channels));
        auto *compactRow = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[0]);
        assert(compactRow && visible(*compactRow));
        auto *compactInitials = labelWithText(*compactRow, "FI");
        assert(compactInitials && visible(*compactInitials));
        const float compactWidthBefore = compactRow->width();
        const float compactFontBefore = compactInitials->fontSize();
        const auto compactHandleBefore = pointerPoint(*channels);
        dispatcher.setFocus(composer->inputArea());
        drag("channel-sidebar-resize", 24);
        assert(std::abs(pointerPoint(*channels)[0] - compactHandleBefore[0] - 24 * scale) < .1f);
        assert(std::abs(compactRow->width() - compactWidthBefore - 24 * scale) < .1f);
        assert(compactInitials->fontSize() > compactFontBefore);
        assert(std::stof(model.settings.workspace.at("compact_channel_sidebar_width")) == 80);
        assert(std::stof(model.settings.workspace.at("channel_sidebar_width")) == 298);
        expectedNavigation = "hidden";
        ui.execute("toggle-navigation");
        frame();
        unchanged();
        assert(!visible(*channels));
        assert(std::stof(model.settings.workspace.at("compact_channel_sidebar_width")) == 80);
        expectedNavigation = "expanded";
        ui.execute("toggle-navigation");
        frame();
        unchanged();
        assert(visible(*channels));
        assert(std::abs(pointerPoint(*channels)[0] - savedChannels[0]) < .1f);
        ui.execute("toggle-networks");
        frame();
        hiddenState();
        for (const auto mode : {"compact", "hidden", "expanded"}) {
            expectedNavigation = mode;
            ui.execute("toggle-navigation");
            frame();
            hiddenState();
            assert(visible(*channels) == (expectedNavigation != "hidden"));
        }
        ui.flush();
        storage.save(model);
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);

        Storage reopened;
        Model restored;
        reopened.load(restored);
        assert(restored.settings.workspace.at("server_rail_width") ==
               model.settings.workspace.at("server_rail_width"));
        assert(restored.settings.workspace.at("channel_sidebar_width") ==
               model.settings.workspace.at("channel_sidebar_width"));
        assert(restored.settings.workspace.at("compact_channel_sidebar_width") ==
               model.settings.workspace.at("compact_channel_sidebar_width"));
        theme.update(restored);
        Ui restarted(restored, clipboard);
        restarted.update(2400, 1200, 1);
        restarted.root().layout(renderer);
        auto *restoredRail = areaWithKey(restarted.root(), "server-rail-resize");
        auto *restoredChannels = areaWithKey(restarted.root(), "channel-sidebar-resize");
        assert(restoredRail && restoredChannels && !visible(*restoredRail) &&
               visible(*restoredChannels));
        assert(restored.settings.workspace.at("native_server_rail_visible") == "false");
        assert(std::abs(pointerPoint(*restoredChannels)[0] - savedChannels[0] +
                        reclaimedRailExtent) < .1f);
        restarted.execute("toggle-networks");
        restarted.update(2400, 1200, 1);
        restarted.root().layout(renderer);
        assert(visible(*restoredRail));
        assert(std::abs(pointerPoint(*restoredRail)[0] - savedRail[0]) < .1f);
        assert(std::abs(pointerPoint(*restoredChannels)[0] - savedChannels[0]) < .1f);
        assert(inputWithText(restarted.root(), edgeDrafts[0]));
        restarted.execute("toggle-navigation");
        restarted.update(2400, 1200, 1);
        restarted.root().layout(renderer);
        assert(restored.settings.workspace.at("native_navigation_mode") == "compact");
        assert(visible(*restoredChannels));
        auto *restoredCompactRow =
            areaWithKey(restarted.root(), std::string("buffer:") + edgeBuffers[0]);
        assert(restoredCompactRow && visible(*restoredCompactRow));
        assert(std::abs(restoredCompactRow->width() - compactWidthBefore - 24 * scale) < .1f);
    }
}

void sidebarScrollCueCheck() {
    using namespace blast;
    auto model = edgeModel();
    for (int i = 0; i < 40; ++i) {
        const auto nick = "person" + std::to_string(i);
        const auto id = "test/" + nick;
        auto &buffer = model.buffers[id];
        buffer.id = id;
        buffer.server = "test";
        buffer.target = nick;
        buffer.kind = "query";
    }
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    PangoRenderer renderer;
    AnimationManager animations;
    Ui ui(model, clipboard);
    ui.root().setAnimationManager(&animations);
    const auto frame = [&] {
        ui.update(1280, 800, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *sidebar = visibleNode<Sidebar>(ui.root());
    assert(sidebar);
    auto *scroll = visibleNode<ScrollView>(*sidebar);
    LucideIcon *cue = nullptr;
    for (const auto &node : sidebar->children())
        if (auto *icon = dynamic_cast<LucideIcon *>(node.get()))
            cue = icon;
    assert(scroll && cue && visible(*cue) && !cue->hitTestVisible() && scroll->scrollable());
    auto *bar = visibleNode<Scrollbar>(*scroll);
    assert(bar && bar->opacity() == 0 && !bar->hitTestVisible());
    const float contentWidth = scroll->contentViewportWidth();
    scroll->setScrollOffset(scroll->maxScrollOffset());
    frame();
    assert(!visible(*cue) && bar->opacity() == 1 && bar->hitTestVisible());
    animations.tick(0);
    assert(!animations.hasActive());
    g_usleep(625000);
    TimerManager::instance().tick();
    assert(bar->opacity() == 0 && !bar->hitTestVisible());
    assert(scroll->contentViewportWidth() == contentWidth);
    scroll->setScrollOffset(0);
    frame();
    assert(visible(*cue));
    ui.execute("toggle-navigation");
    frame();
    assert(visible(*cue) && bar->opacity() == 0);
    ui.execute("toggle-navigation");
    frame();
    assert(!visible(*cue));
}

void sidebarConversationFilterCheck() {
    using namespace blast;
    const std::string firstLog = "one/*server*", secondLog = "two/*server*";
    const std::string channelId = "one/#room", queryId = "one/person";
    const std::string secondQueryId = "two/remote-person", archivedId = "two/#archived";
    Model model;
    model.firstRun = false;
    model.now = 100;
    model.settings.retentionDays = 0;
    model.settings.reducedMotion = true;
    model.settings.typingSend = false;
    model.settings.peopleMode = SidebarMode::Hidden;
    model.identities.emplace_back();
    for (const std::string network : {"one", "two"}) {
        ServerConfig config;
        config.name = network;
        config.host = "example.invalid";
        model.servers.push_back(config);
        auto &log = model.buffers[network + "/*server*"];
        log.id = network + "/*server*";
        log.server = network;
        log.target = "*server*";
        log.kind = "server";
        log.unread = network == "one" ? 0 : 3;
    }
    auto &channel = model.buffers[channelId];
    channel.id = channelId;
    channel.server = "one";
    channel.target = "#room";
    channel.kind = "channel";
    auto &query = model.buffers[queryId];
    channel.draft = "Keep this channel draft";
    query.id = queryId;
    query.server = "one";
    query.target = "person";
    query.kind = "query";
    query.draft = "Keep this query draft";
    auto &remoteQuery = model.buffers[secondQueryId];
    remoteQuery.id = secondQueryId;
    remoteQuery.server = "two";
    remoteQuery.target = "remote-person";
    remoteQuery.kind = "query";
    remoteQuery.unread = 3;
    remoteQuery.draft = "Keep this remote draft";
    auto &archived = model.buffers[archivedId];
    archived.id = archivedId;
    archived.server = "two";
    archived.target = "#archived";
    archived.kind = "channel";
    archived.archived = true;
    model.activeBuffer = channelId;
    model.settings.workspace["selected_server"] = "one";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    MenuHost menu;
    ui.root().setPopupContext(&menu);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *first = areaWithKey(ui.root(), "buffer:" + queryId);
    auto *second = areaWithKey(ui.root(), "buffer:" + secondQueryId);
    auto *channelRow = areaWithKey(ui.root(), "buffer:" + channelId);
    auto *queryRow = areaWithKey(ui.root(), "buffer:" + queryId);
    auto *searchArea = areaWithKey(ui.root(), "sidebar-search");
    auto *firstServer = areaWithKey(ui.root(), "server:one");
    auto *secondServer = areaWithKey(ui.root(), "server:two");
    assert(first && channelRow && queryRow && searchArea && visible(*first));
    assert(!second || !visible(*second));
    assert(firstServer && secondServer && visible(*firstServer) && visible(*secondServer));
    const auto selectedGeometry = selectionGeometry(*firstServer);
    const auto unselectedGeometry = selectionGeometry(*secondServer);
    Node *sidebar = searchArea;
    while (sidebar && !dynamic_cast<Sidebar *>(sidebar))
        sidebar = sidebar->parent();
    assert(sidebar);
    auto *search = inputWithText(*sidebar, "");
    assert(search && search->inputArea() == searchArea);
    Button *all = nullptr, *unread = nullptr, *dms = nullptr;
    for (const auto &child : search->parent()->children())
        if (auto *button = dynamic_cast<Button *>(child.get())) {
            if (button->label()->text() == "All")
                all = button;
            else if (button->label()->text() == "Unread")
                unread = button;
            else if (button->label()->text() == "DMs")
                dms = button;
        }
    assert(all && unread && dms);
    const auto activate = [&](InputArea &area) {
        dispatcher.setFocus(&area);
        dispatcher.keyEvent(XKB_KEY_Return, 0, 0, true);
        dispatcher.keyEvent(XKB_KEY_Return, 0, 0, false);
        frame();
    };
    const auto logsHidden = [&] {
        for (const auto &id : {firstLog, secondLog}) {
            const auto *row = areaWithKey(ui.root(), "buffer:" + id);
            assert(!row || !visible(*row));
        }
    };
    const auto unchangedSelection = [&] {
        assert(model.activeBuffer == channelId);
        assert(model.buffers.at(firstLog).unread == 0 && model.buffers.at(secondLog).unread == 3);
        assert(model.buffers.at(channelId).draft == "Keep this channel draft");
        assert(model.buffers.at(queryId).draft == "Keep this query draft");
        assert(model.buffers.at(secondQueryId).draft == "Keep this remote draft");
        assert(std::none_of(model.actions.begin(), model.actions.end(), [&](const Action &action) {
            return action.type == "read" &&
                   (action.buffer == firstLog || action.buffer == secondLog);
        }));
        logsHidden();
    };

    // Selecting the current server is never a second sidebar toggle.
    activate(*firstServer);
    unchangedSelection();
    assert(model.settings.workspace.at("native_navigation_mode") == "expanded");
    assert(visibleCount<Sidebar>(ui.root()) == 1);
    ui.execute("toggle-navigation");
    frame();
    activate(*firstServer);
    unchangedSelection();
    assert(model.settings.workspace.at("native_navigation_mode") == "compact");
    assert(visibleCount<Sidebar>(ui.root()) == 1 && sidebar->width() == 56);
    assert(!visible(*searchArea) && visible(*channelRow) && visible(*queryRow));
    ui.execute("toggle-navigation");
    ui.execute("toggle-navigation");
    frame();
    Dialogs *dialogs = nullptr;
    for (const auto &child : ui.root().children())
        if (auto *candidate = dynamic_cast<Dialogs *>(child.get()))
            dialogs = candidate;
    assert(dialogs);
    auto *settings = areaWithKey(ui.root(), "topbar-settings");
    assert(settings && visible(*settings));
    click(dispatcher, *settings);
    frame();
    assert(dialogs->settingsOpen() && visible(*dialogs));
    unchangedSelection();
    ui.execute("settings");
    frame();
    assert(!dialogs->active() && !visible(*dialogs));
    unchangedSelection();
    auto *application = areaWithKey(ui.root(), "topbar-application");
    assert(application && visible(*application));
    activate(*application);
    assert(menu.open);
    assert(!menu.request.menu.empty() && menu.request.menu.front().label == "Add network");
    assert(std::none_of(
        menu.request.menu.begin(), menu.request.menu.end(),
        [](const ContextMenuEntry &entry) { return entry.label.starts_with("Settings"); }));
    const auto profilesBefore = model.servers.size();
    menu.select("Add network");
    frame();
    assert(dialogs->active() && visible(*dialogs) && model.servers.size() == profilesBefore);
    assert(!model.connectionSetup);
    unchangedSelection();
    ui.execute("cancel");
    frame();
    assert(!dialogs->active() && !visible(*dialogs) && model.servers.size() == profilesBefore);
    unchangedSelection();

    // Search ordinary conversations while the active channel remains pinned.
    search->setValue(model.buffers.at(queryId).target);
    frame();
    assert(visible(*first) && visible(*channelRow));
    unchangedSelection();
    activate(*unread->inputArea());
    assert(!visible(*first));
    unchangedSelection();
    activate(*all->inputArea());
    search->setValue(model.buffers.at(queryId).target);
    frame();
    assert(visible(*first));
    search->setValue(model.buffers.at(queryId).server);
    frame();
    assert(visible(*first));
    unchangedSelection();
    search->setValue(model.buffers.at(queryId).target);
    frame();
    activate(*first);
    assert(model.activeBuffer == queryId);
    assert(model.settings.workspace.at("visible_buffers") == queryId);
    // No remembered buffer: the live query wins over both earlier map entries.
    assert(!model.settings.workspace.contains("last_buffer:two"));
    activate(*secondServer);
    assert(model.settings.workspace.at("selected_server") == "two");
    assert(model.activeBuffer == secondQueryId);
    const auto *archivedRow = areaWithKey(ui.root(), "buffer:" + archivedId);
    assert(archivedRow && !visible(*archivedRow));
    // Selection changes painted geometry even with every color ignored.
    assert(selectionGeometry(*firstServer) != selectedGeometry);
    assert(selectionGeometry(*secondServer) != unselectedGeometry);
    first = areaWithKey(*sidebar, "buffer:" + queryId);
    second = areaWithKey(*sidebar, "buffer:" + secondQueryId);
    assert((!first || !visible(*first)) && second && visible(*second));
    assert(visible(*firstServer) && visible(*secondServer));
    activate(*firstServer);
    assert(model.settings.workspace.at("selected_server") == "one");
    assert(model.activeBuffer == queryId); // Each server restores its last conversation.
    assert(selectionGeometry(*firstServer) == selectedGeometry);
    assert(selectionGeometry(*secondServer) == unselectedGeometry);
    first = areaWithKey(*sidebar, "buffer:" + queryId);
    second = areaWithKey(*sidebar, "buffer:" + secondQueryId);
    channelRow = areaWithKey(*sidebar, "buffer:" + channelId);
    queryRow = first;
    assert(first && channelRow);
    activate(*dms->inputArea());
    assert(visible(*first));
    search->setValue("");
    frame();
    assert(visible(*queryRow) && visible(*first) && !visible(*channelRow));
    assert(!second || !visible(*second));
    assert(model.activeBuffer == queryId);
    assert(model.settings.workspace.at("visible_buffers") == queryId);
    search->setValue("no matching conversation");
    frame();
    assert(visible(*queryRow) && !visible(*channelRow)); // Active conversations stay reachable.
    logsHidden();
    ui.execute("buffer:" + firstLog);
    frame();
    assert(model.activeBuffer == firstLog);
    logsHidden(); // Even selected or unread logs never become ordinary channel rows.
    assert(model.buffers.at(queryId).draft == "Keep this query draft");

    // An explicit open can remember an archived chat, but the rail must not restore it.
    ui.execute("buffer:" + archivedId);
    frame();
    assert(model.activeBuffer == archivedId);
    assert(model.settings.workspace.at("last_buffer:two") == archivedId);
    activate(*firstServer);
    activate(*secondServer);
    assert(model.activeBuffer == secondQueryId);
    model.buffers.at(secondQueryId).archived = true;
    activate(*firstServer);
    activate(*secondServer);
    assert(model.activeBuffer == secondLog);
    logsHidden();
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void sidebarAvatarCheck() {
    using namespace blast;
    const auto path = std::filesystem::path(std::getenv("XDG_CONFIG_HOME")) / "sidebar-avatar.png";
    auto *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1024, 1024);
    auto *context = cairo_create(surface);
    cairo_set_source_rgb(context, .8, .2, .1);
    cairo_paint(context);
    assert(cairo_surface_write_to_png(surface, path.c_str()) == CAIRO_STATUS_SUCCESS);
    cairo_destroy(context);
    cairo_surface_destroy(surface);
    // Valid PNG metadata mentioning SVG must still take the bounded raster path.
    constexpr unsigned char textChunk[]{0x00, 0x00, 0x00, 0x09, 0x74, 0x45, 0x58,
                                        0x74, 0x6e, 0x6f, 0x74, 0x65, 0x00, 0x3c,
                                        0x73, 0x76, 0x67, 0x7b, 0xab, 0xb0, 0x98};
    std::string png;
    {
        std::ifstream input(path, std::ios::binary);
        png.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    assert(png.size() > 33 && png.substr(12, 4) == "IHDR");
    png.insert(33, reinterpret_cast<const char *>(textChunk), sizeof(textChunk));
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(png.data(), png.size());
        assert(output);
    }
    auto model = edgeModel();
    model.settings.workspace["native_navigation_mode"] = "expanded";
    for (auto &[id, buffer] : model.buffers) {
        buffer.draft.clear();
        buffer.avatarPath = path.string();
    }
    model.buffers.at(edgeBuffers[0]).kind = "channel";
    model.buffers.at(edgeBuffers[3]).kind = "server";
    model.buffers.at(edgeBuffers[0]).draft = "avatar draft";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *channel = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[0]);
    auto *query = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]);
    auto *server = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[3]);
    assert(channel && query);
    assert(!server || !visible(*server));
    auto *initials = labelWithText(*channel, "FI");
    assert(initials && !visible(*initials));
    Image *avatar = nullptr;
    LucideIcon *draft = nullptr;
    for (const auto &child : channel->children()) {
        if (auto *image = dynamic_cast<Image *>(child.get()))
            avatar = image;
        if (auto *icon = dynamic_cast<LucideIcon *>(child.get()))
            draft = icon;
    }
    assert(avatar && avatar->hasImage() && visible(*avatar));
    const auto targetPixels = int(std::ceil(avatar->width() * renderer.renderScale()));
    assert(avatar->sourceWidth() == targetPixels && avatar->sourceHeight() == targetPixels);
    const auto *picture = visibleNode<ImageNode>(*avatar);
    const auto radius = avatar->width() * (7.f / 24.f);
    assert(picture && std::abs(picture->radius() - radius) < .01f);
    assert(std::ranges::any_of(channel->children(), [&](const auto &child) {
        const auto *plate = dynamic_cast<const RectNode *>(child.get());
        return plate && visible(*plate) && plate->x() == avatar->x() && plate->y() == avatar->y() &&
               plate->width() == avatar->width() && plate->height() == avatar->height() &&
               std::abs(plate->style().radius.tl - radius) < .01f;
    }));
    assert(draft && visible(*draft) && draft->width() < avatar->width() &&
           draft->height() < avatar->height());
    bool backedDraft = false;
    for (const auto &child : channel->children())
        if (const auto *rect = dynamic_cast<const RectNode *>(child.get());
            rect && visible(*rect) &&
            rect->style().fill == themeForegroundColor("tertiary_container"))
            backedDraft = rect->style().fill.a == 1.f && rect->x() <= draft->x() &&
                          rect->y() <= draft->y() &&
                          rect->x() + rect->width() >= draft->x() + draft->width() &&
                          rect->y() + rect->height() >= draft->y() + draft->height();
    assert(backedDraft);
    const auto *queryAvatar = visibleNode<Image>(*query);
    assert(queryAvatar && queryAvatar->hasImage() &&
           queryAvatar->sourceWidth() == int(std::ceil(queryAvatar->width() * renderer.renderScale())) &&
           queryAvatar->sourceHeight() == queryAvatar->sourceWidth());
    auto *input = inputWithText(ui.root(), "avatar draft");
    assert(input);
    auto *header = headerFor(*input);
    auto *headerInitials = labelWithText(*header, "FI");
    auto *headerName = labelWithText(*header, model.buffers.at(edgeBuffers[0]).target);
    assert(headerInitials && headerName);
    Image *headerAvatar = nullptr;
    for (const auto &child : headerName->parent()->children())
        if (auto *image = dynamic_cast<Image *>(child.get()))
            headerAvatar = image;
    assert(headerAvatar);
    assert(!visible(*headerAvatar) && !visible(*headerInitials) && visible(*headerName));
    auto *transcript = visibleNode<TranscriptView>(*paneFor(*input));
    assert(transcript);
    const auto checkAvatarAlignment = [&] {
        assert(headerAvatar->parent()->x() + headerAvatar->x() == transcript->x());
        assert(headerAvatar->y() * 2 + headerAvatar->height() == header->height());
    };
    ui.execute("toggle-navigation");
    frame();
    assert(headerAvatar->hasImage() && visible(*headerAvatar) && !visible(*headerInitials));
    assert(headerAvatar->width() == 24 && headerAvatar->height() == 24);
    assert(headerAvatar->sourceWidth() == 24 && headerAvatar->sourceHeight() == 24);
    checkAvatarAlignment();
    float avatarRight = 0, avatarY = 0, nameLeft = 0, nameY = 0;
    Node::mapToScene(headerAvatar, headerAvatar->width(), 0, avatarRight, avatarY);
    Node::mapToScene(headerName, 0, 0, nameLeft, nameY);
    assert(visible(*headerName) && avatarRight < nameLeft);
    model.settings.scale = 2;
    theme.update(model);
    frame();
    assert(headerAvatar->width() == 48 && headerAvatar->sourceWidth() == 48);
    checkAvatarAlignment();
    model.settings.scale = 1;
    theme.update(model);
    frame();
    model.buffers.at(edgeBuffers[0]).avatarPath.clear();
    frame();
    assert(!visible(*avatar) && visible(*initials) && visible(*draft));
    assert(!visible(*headerAvatar) && visible(*headerInitials) && visible(*headerName));
    model.buffers.at(edgeBuffers[0]).avatarPath = path.string();
    frame();
    assert(avatar->hasImage() && visible(*avatar) && !visible(*initials) && visible(*draft));
    assert(headerAvatar->hasImage() && visible(*headerAvatar) && !visible(*headerInitials));
    model.settings.avatars = false;
    frame();
    assert(!visible(*avatar) && visible(*initials) && visible(*draft));
    assert(!visible(*headerAvatar) && visible(*headerInitials) && visible(*headerName));
    assert(visibleCount<Image>(*query) == 0);
    input->selectAll();
    ui.execute("kill-region");
    frame();
    assert(input->value().empty() && model.buffers.at(edgeBuffers[0]).draft.empty());
    assert(visible(*initials) && !visible(*draft) && !visible(*avatar));
    model.settings.avatars = true;
    model.buffers.at(edgeBuffers[0]).avatarPath = path.string() + ".missing";
    frame();
    assert(!visible(*headerAvatar) && visible(*headerInitials));
    assert(!visible(*avatar) && visible(*initials));
    model.buffers.at(edgeBuffers[0]).avatarPath = path.string();
    frame();
    assert(headerAvatar->hasImage() && visible(*headerAvatar) && visible(*avatar));
    std::filesystem::remove(path);
    model.buffers.at(edgeBuffers[0]).avatarPath.clear();
    frame();
    assert(!visible(*headerAvatar) && visible(*headerInitials));
    assert(!visible(*avatar) && visible(*initials));
    ui.execute("toggle-navigation");
    ui.execute("toggle-navigation");
    frame();
    assert(!visible(*headerAvatar) && !visible(*headerInitials) && visible(*headerName));
}

void serverLogConsumerCheck() {
    using namespace blast;
    auto model = edgeModel();
    for (const auto *name : {"logged", "saved-empty"}) {
        ServerConfig server;
        server.name = name;
        server.host = "example.invalid";
        model.servers.push_back(std::move(server));
    }
    auto &log = model.buffers["logged/*server*"];
    log.id = "logged/*server*";
    log.server = "logged";
    log.kind = "server";
    log.target = "*internal-server-target*";
    log.topic = "not a channel topic";
    log.draft = "retained log draft";
    model.settings.workspace["native_navigation_mode"] = "compact";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input));
    const auto document = input->editingState();
    for (const auto *source : {"logged", "saved-empty"}) {
        auto *avatar = areaWithKey(ui.root(), std::string("server:") + source);
        assert(avatar && visible(*avatar));
        click(dispatcher, *avatar, BTN_RIGHT);
        assert(menu.open);
        menu.select("Open server log");
        frame();
        // The public Ui/Core boundary carries the menu source, not the active chat
        // or an invented log buffer ID. Core owns creation for saved empty profiles.
        assert(std::any_of(model.actions.begin(), model.actions.end(), [&](const Action &a) {
            return a.type == "open-server-log" && a.buffer == source && a.text.empty() &&
                   a.extra.empty();
        }));
        assert(model.activeBuffer == edgeBuffers[0] && input->editingStateMatches(document));
        assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
    }
    assert(!model.buffers.contains("saved-empty/*server*"));
    assert(!areaWithKey(ui.root(), "buffer:logged/*server*"));
    ui.execute("buffer:" + log.id);
    frame();
    auto *logInput = inputWithText(ui.root(), log.draft);
    assert(logInput && visible(*logInput));
    auto *header = headerFor(*logInput);
    auto *title = labelWithText(*header, "Server log");
    auto *network = labelWithText(*header, "· " + log.server);
    assert(title && network && visible(*title) && visible(*network));
    float titleRight = 0, titleY = 0, networkLeft = 0, networkY = 0;
    Node::mapToScene(title, title->width(), 0, titleRight, titleY);
    Node::mapToScene(network, 0, 0, networkLeft, networkY);
    assert(title->width() > 0 && network->width() > 0 && titleRight < networkLeft);
    assert(!visibleLabelContaining(*header, log.target));
    assert(!visibleLabelContaining(*header, log.topic));
    assert(!visible(*headerTool(*logInput, "People"))); // No channel-only People tool.
    dispatcher.setFocus(logInput->inputArea());
    const auto logDocument = logInput->editingState();
    for (auto *identity : {title, network}) {
        click(dispatcher, *identity);
        frame();
        assert(!menu.open && model.activeBuffer == log.id);
        assert(dispatcher.focusedArea() == logInput->inputArea());
        assert(logInput->editingStateMatches(logDocument) && log.draft == "retained log draft");
    }
    // Reusing the pane for an ordinary conversation must replace log identity.
    ui.execute("buffer:" + std::string(edgeBuffers[0]));
    frame();
    header = headerFor(*input);
    assert(visibleLabelContaining(*header, model.buffers.at(edgeBuffers[0]).target));
    assert(!visibleLabelContaining(*header, "Server log"));
    assert(!visibleLabelContaining(*header, "logged"));
    assert(input->editingStateMatches(document));
    ui.execute("toggle-navigation");
    ui.execute("toggle-navigation");
    for (const auto &[kind, caption] :
         {std::pair{"search", "Search: missing word"}, std::pair{"mentions", "Mentions"}}) {
        const std::string id = std::string("test/*") + kind + "*";
        auto &utility = model.buffers[id];
        utility.id = id;
        utility.server = "test";
        utility.kind = kind;
        utility.target = id;
        utility.title = caption;
        ui.execute("buffer:" + id);
        frame();
        auto *utilityHeader = visibleNode<BufferTitleLine>(ui.root());
        assert(utilityHeader && visibleLabelContaining(*utilityHeader, caption));
    }
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void queuedServerLogPaletteCheck() {
    using namespace blast;
    const std::string configHome = std::getenv("XDG_CONFIG_HOME");
    const std::string dataHome = std::getenv("XDG_DATA_HOME");
    const auto isolated = std::filesystem::path(configHome) / "queued-log-palette";
    assert(setenv("XDG_CONFIG_HOME", isolated.c_str(), 1) == 0);
    assert(setenv("XDG_DATA_HOME", isolated.c_str(), 1) == 0);
    {
        Application app;
        for (const bool composing : {false, true}) {
            app.model = edgeModel();
            auto &model = app.model;
            ServerConfig source;
            source.name = "queued-log-source";
            source.host = "example.invalid";
            model.servers.push_back(source);
            for (auto &server : model.servers)
                server.sojuEnabled = false;
            const std::string logId = source.name + "/*server*";
            assert(!model.buffers.contains(logId));
            model.settings.workspace["native_navigation_mode"] = "compact";
            Clipboard clipboard;
            Theme theme;
            theme.update(model);
            InputDispatcher dispatcher;
            PangoRenderer renderer;
            MenuHost menu;
            Ui ui(model, clipboard);
            dispatcher.setSceneRoot(&ui.root());
            ui.setInputDispatcher(dispatcher);
            ui.setWindowActive(true);
            ui.root().setPopupContext(&menu);
            const auto frame = [&] {
                ui.update(1600, 1000, 1);
                ui.root().layout(renderer);
            };
            WindowActions actions{};
            actions.synchronizeLayout = [&] {
                frame();
                return true;
            };
            ui.setWindowActions(std::move(actions));
            frame();
            auto *origin = inputWithText(ui.root(), edgeDrafts[0]);
            auto *avatar = areaWithKey(ui.root(), "server:" + source.name);
            assert(origin && avatar && visible(*origin) && visible(*avatar));
            dispatcher.setFocus(origin->inputArea());
            const auto originDocument = origin->editingState();
            const auto firstAction = model.actions.size();
            click(dispatcher, *avatar, BTN_RIGHT);
            assert(menu.open);
            menu.select("Open server log");
            frame(); // Admit native menu intent into Core's queue without ticking Core.
            const auto queued =
                std::find_if(model.actions.begin() + firstAction, model.actions.end(),
                             [](const Action &action) { return action.type == "open-server-log"; });
            assert(queued != model.actions.end());
            const Action selectedLog = *queued;
            assert(selectedLog.buffer == source.name && selectedLog.text.empty() &&
                   selectedLog.extra.empty());
            assert(model.activeBuffer == edgeBuffers[0] && !model.buffers.contains(logId));

            // Deliver Alt+x and native text before Core drains the actual menu action.
            hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
            frame();
            auto *query = dispatcher.focusedArea()
                              ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                              : nullptr;
            assert(query && query != origin && visible(*query) && query->value().empty());
            for (const char ch : std::string_view("sett"))
                hostKey(ui, dispatcher, ch, 0, ch);
            hostKey(ui, dispatcher, XKB_KEY_Left);
            hostKey(ui, dispatcher, XKB_KEY_x, 0, 'x');
            hostKey(ui, dispatcher, XKB_KEY_z, KeyMod::Ctrl);
            assert(query->value() == "sett");
            hostKey(ui, dispatcher, XKB_KEY_Left, KeyMod::Shift);
            const auto selectedQuery = query->editingState();
            assert(selectedQuery.current.cursorPos != selectedQuery.current.selectionAnchor);
            assert(!selectedQuery.history->undo.empty() && !selectedQuery.history->redo.empty());
            if (composing)
                static_cast<TextInputClient &>(*query).textInputApplyEdit({.commitText = {},
                                                                           .preeditText = "猫",
                                                                           .preeditCursorBegin = 3,
                                                                           .preeditCursorEnd = 3,
                                                                           .hasPreedit = true});
            frame();
            const auto document = query->editingState();
            const auto undo = document.history->undo, redo = document.history->redo;
            assert(query->composing() == composing);
            if (composing)
                assert(document.preeditBase == selectedQuery.current);
            assert(model.activeBuffer == edgeBuffers[0] && !model.buffers.contains(logId));
            assert(std::count_if(model.actions.begin(), model.actions.end(),
                                 [&](const Action &action) {
                                     return action.type == selectedLog.type &&
                                            action.buffer == selectedLog.buffer &&
                                            action.text == selectedLog.text &&
                                            action.extra == selectedLog.extra;
                                 }) == 1);

            // No callback stand-in: Application creates/selects the saved profile's log.
            app.tick(1);
            assert(model.activeBuffer == logId);
            const auto &log = model.buffers.at(model.activeBuffer);
            assert(log.server == selectedLog.buffer && log.kind == "server" && log.draft.empty());
            frame();
            const auto unchanged = [&] {
                assert(visible(*query) && dispatcher.focusedArea() == query->inputArea());
                assert(query->value() == document.current.value &&
                       query->editingStateMatches(document) && query->composing() == composing);
                assert(query->editingState().history == document.history &&
                       document.history->undo == undo && document.history->redo == redo);
                assert(origin->editingStateMatches(originDocument));
                for (std::size_t i = 0; i < edgeBuffers.size(); ++i)
                    assert(model.buffers.at(edgeBuffers[i]).draft == edgeDrafts[i]);
                assert(log.draft.empty() && model.activeBuffer == log.id &&
                       model.settings.workspace.at("selected_server") == log.server);
            };
            unchanged();
            frame();
            unchanged();
            if (composing) {
                static_cast<TextInputClient &>(*query).textInputResetPreedit();
                assert(query->editingStateMatches(selectedQuery));
            } else {
                hostKey(ui, dispatcher, XKB_KEY_s, 0, 's');
                assert(query->value() != document.current.value && log.draft.empty());
            }
            hostKey(ui, dispatcher, XKB_KEY_Escape);
            frame();
            auto *logInput =
                dispatcher.focusedArea()
                    ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                    : nullptr;
            assert(!visible(*query) && logInput && logInput != query && visible(*logInput) &&
                   logInput->value().empty());
            auto *network = labelWithText(*headerFor(*logInput), "· " + log.server);
            assert(network && visible(*network));
            assert(model.activeBuffer == log.id &&
                   model.settings.workspace.at("selected_server") == log.server);

            // Explicit user selection still dismisses, unlike delayed Core reconciliation.
            hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
            frame();
            assert(visible(*query) && dispatcher.focusedArea() == query->inputArea());
            ui.execute("buffer:" + std::string(edgeBuffers[1]));
            frame();
            auto *next = inputWithText(ui.root(), edgeDrafts[1]);
            assert(next && visible(*next) && !visible(*query) &&
                   dispatcher.focusedArea() == next->inputArea());
            assert(model.activeBuffer == edgeBuffers[1] &&
                   model.settings.workspace.at("selected_server") ==
                       model.buffers.at(edgeBuffers[1]).server);
            for (std::size_t i = 0; i < edgeBuffers.size(); ++i)
                assert(model.buffers.at(edgeBuffers[i]).draft == edgeDrafts[i]);
            assert(log.draft.empty());
            dispatcher.setFocus(nullptr);
            dispatcher.setSceneRoot(nullptr);
        }
    }
    assert(setenv("XDG_CONFIG_HOME", configHome.c_str(), 1) == 0);
    assert(setenv("XDG_DATA_HOME", dataHome.c_str(), 1) == 0);
}

void sojuDisplayNameConsumerCheck() {
    using namespace blast;
    auto model = edgeModel();
    const std::string childKey = "soju-managed-opaque-42";
    const std::string childId = childKey + "/#label-proof";
    ServerConfig parent;
    parent.name = "label-account";
    parent.alias = "Bouncer account";
    parent.sojuAccount = true;
    parent.bouncer = "soju";
    model.servers.push_back(parent);
    ServerConfig child;
    child.name = childKey;
    child.sojuParent = parent.name;
    child.sojuNetworkId = "42";
    child.bouncer = "soju:42";
    model.servers.push_back(child);
    auto &buffer = model.buffers[childId];
    buffer.id = childId;
    buffer.server = childKey;
    buffer.target = "#label-proof";
    buffer.kind = "channel";
    buffer.joined = true;
    buffer.topic = "A live catalog must not change this conversation's identity.";
    model.networks[childKey].name = childKey;
    model.networks[childKey].state = "Ready";
    model.networks[childKey].nick = "Me";
    model.settings.workspace["native_navigation_mode"] = "expanded";
    model.settings.workspace["soju-group:" + parent.name] = "expanded";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    WindowActions actions{};
    actions.synchronizeLayout = [&] {
        frame();
        return true;
    };
    ui.setWindowActions(std::move(actions));
    ui.execute("buffer:" + childId);
    frame();
    const auto consumers = [&](std::string_view caption) {
        assert(model.activeBuffer == childId && buffer.id == childId && buffer.server == childKey);
        assert(model.settings.workspace.at("selected_server") == childKey);
        auto *placeholder =
            visibleLabelContaining(ui.root(), "Message #label-proof · " + std::string(caption));
        assert(placeholder);
        Node *editor = placeholder->parent();
        while (editor && !dynamic_cast<Input *>(editor))
            editor = editor->parent();
        auto *input = dynamic_cast<Input *>(editor);
        assert(input && input->value().empty() && visible(*input));
        auto *header = headerFor(*input);
        auto *headerAlias = labelWithText(*header, "· " + std::string(caption));
        assert(headerAlias && visible(*headerAlias));
        auto *identity = dynamic_cast<InputArea *>(headerAlias->parent());
        assert(identity);
        const auto hint = identity->tooltipContent();
        const auto *text = std::get_if<std::string>(&hint);
        assert(text && *text == "#label-proof\n" + std::string(caption) + "\n" + buffer.topic);
        ui.execute("toggle-navigation");
        frame();
        assert(model.settings.workspace.at("native_navigation_mode") == "compact");
        assert(visible(*headerAlias) && visibleCount<Box>(*identity) == 1);
        assert(!visibleLabelContaining(*header, childKey));
        ui.execute("toggle-navigation");
        ui.execute("toggle-navigation");
        frame();
        assert(model.settings.workspace.at("native_navigation_mode") == "expanded");
        auto *rail = areaWithKey(ui.root(), "server:" + childKey);
        assert(rail && visible(*rail) && labelWithText(*rail, caption));
        const auto railHint = rail->tooltipContent();
        const auto *railText = std::get_if<std::string>(&railHint);
        assert(railText && railText->find(caption) != std::string::npos &&
               railText->find(childKey) == std::string::npos);
        auto *row = areaWithKey(ui.root(), "buffer:" + childId);
        assert(row && visible(*row));
        const auto rowHint = row->tooltipContent();
        const auto *rowText = std::get_if<std::string>(&rowHint);
        assert(rowText && rowText->find("#label-proof\n" + std::string(caption) + "\n") == 0 &&
               rowText->find(childKey) == std::string::npos);
        auto *line = visibleNode<ModeLine>(ui.root());
        assert(line && visibleLabelContaining(*line, caption));
    };
    consumers("Network");

    // A filtered-out buffer must enter an already-open palette on catalog arrival
    // and again on rename, without another query edit or a buffer revision change.
    for (const std::string caption : {"Aurora network", "Borealis network"}) {
        ui.execute("buffer:" + std::string(edgeBuffers[0]));
        frame();
        ui.execute("switch-buffer");
        frame();
        auto *query = dispatcher.focusedArea()
                          ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                          : nullptr;
        assert(query && visible(*query) && query->value().empty());
        assert(visibleLabelContaining(*query, "Find a conversation…"));
        assert(query->insertText(caption));
        frame();
        const auto document = query->editingState();
        const std::string result = "#label-proof  ·  " + caption;
        assert(!visibleLabelContaining(ui.root(), result));
        model.networks[parent.name].sojuNetworks["42"].attributes["name"] = caption;
        frame();
        assert(visible(*query) && dispatcher.focusedArea() == query->inputArea() &&
               query->editingStateMatches(document) && query->value() == caption);
        assert(visibleLabelContaining(ui.root(), result));
        assert(model.servers.back().alias.empty() && buffer.messagesRevision == 0);
        hostKey(ui, dispatcher, XKB_KEY_Return);
        frame();
        assert(!visible(*query));
        consumers(caption);
    }

    ui.execute("topic");
    frame();
    auto *dialogs = visibleNode<Dialogs>(ui.root());
    assert(dialogs && visibleLabelContaining(*dialogs, "#label-proof · Borealis network"));
    assert(model.status == "#label-proof · Borealis network\n" + buffer.topic);
    model.servers.back().alias = "My personal network";
    frame();
    assert(visibleLabelContaining(*dialogs, "#label-proof · My personal network"));
    assert(!visibleLabelContaining(*dialogs, "Borealis network"));
    model.networks[parent.name].sojuNetworks["42"].attributes["name"] = "Remote renamed again";
    frame();
    assert(model.servers.back().alias == "My personal network");
    assert(visibleLabelContaining(*dialogs, "#label-proof · My personal network"));
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    consumers("My personal network");

    for (const std::string &search :
         {std::string("My personal network"), "#label-proof " + childKey}) {
        ui.execute("buffer:" + std::string(edgeBuffers[0]));
        frame();
        ui.execute("switch-buffer");
        frame();
        auto *query = dispatcher.focusedArea()
                          ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                          : nullptr;
        assert(query && visible(*query) && query->value().empty());
        assert(visibleLabelContaining(*query, "Find a conversation…"));
        assert(query->insertText(search));
        frame();
        auto *result = visibleLabelContaining(ui.root(), "#label-proof  ·  My personal network");
        assert(result && result->text() == "#label-proof  ·  My personal network");
        assert(result->text().find(childKey) == std::string::npos);
        assert(!visibleLabelContaining(ui.root(), "Remote renamed again"));
        hostKey(ui, dispatcher, XKB_KEY_Return);
        frame();
        assert(!visible(*query) && model.activeBuffer == childId);
        consumers("My personal network");
    }
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void sojuFoldConsumerCheck() {
    using namespace blast;
    Storage storage;
    Model loaded;
    storage.load(loaded);
    auto model = edgeModel();
    ServerConfig parent;
    parent.name = "fold-account";
    parent.alias = "Original account alias";
    parent.host = "bouncer.invalid";
    parent.bouncer = "soju";
    parent.sojuAccount = true;
    parent.identity = model.identities.front().name;
    parent.sasl = "PLAIN";
    model.identities.front().username = "fold-account-user";
    model.identities.front().password = "fold-account-secret";
    model.servers.push_back(parent);
    model.servers[0].sojuParent = parent.name;
    model.servers[0].sojuNetworkId = "7";
    model.servers[0].bouncer = "soju:7";
    model.settings.workspace["native_navigation_mode"] = "expanded";
    model.buffers.at(edgeBuffers[2]).unread = 5;
    auto &accountUnread = model.buffers["fold-account/query"];
    accountUnread.id = "fold-account/query";
    accountUnread.server = parent.name;
    accountUnread.kind = "query";
    accountUnread.target = "query";
    accountUnread.unread = 3;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    PangoRenderer renderer;
    {
        InputDispatcher dispatcher;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        const auto frame = [&] {
            ui.update(1600, 1000, 1);
            ui.root().layout(renderer);
        };
        frame();
        auto *input = inputWithText(ui.root(), edgeDrafts[0]);
        auto *avatar = areaWithKey(ui.root(), "server:fold-account");
        auto *child = areaWithKey(ui.root(), "server:test");
        assert(input && avatar && child && visible(*child));
        auto *accountCaption = labelWithText(*avatar, parent.alias);
        assert(accountCaption);
        auto state = input->editingState();
        state.current.cursorPos = 8;
        state.current.selectionAnchor = 2;
        input->restoreEditingState(state);
        dispatcher.setFocus(input->inputArea());
        static_cast<TextInputClient &>(*input).textInputApplyEdit({.commitText = {},
                                                                   .preeditText = "猫",
                                                                   .preeditCursorBegin = 3,
                                                                   .preeditCursorEnd = 3,
                                                                   .hasPreedit = true});
        frame();
        const auto composing = input->editingState();
        const auto undo = composing.history->undo, redo = composing.history->redo;
        const std::array geometry{input->x(),
                                  input->y(),
                                  input->width(),
                                  input->height(),
                                  paneFor(*input)->width(),
                                  paneFor(*input)->height()};
        const auto unchanged = [&] {
            assert(model.activeBuffer == edgeBuffers[0] && input->composing());
            assert(dispatcher.focusedArea() == input->inputArea());
            assert(input->editingStateMatches(composing));
            assert(composing.history->undo == undo && composing.history->redo == redo);
            assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
            assert((geometry == std::array{input->x(), input->y(), input->width(), input->height(),
                                           paneFor(*input)->width(), paneFor(*input)->height()}));
        };
        for (const auto *intent : {"collapsed", "expanded", "collapsed"}) {
            click(dispatcher, *avatar);
            frame();
            assert(model.settings.workspace.at("soju-group:fold-account") == intent);
            assert(visible(*child) == (std::string_view(intent) == "expanded"));
            const bool collapsed = std::string_view(intent) == "collapsed";
            auto *count = labelWithText(*avatar, collapsed ? "8" : "3");
            assert(count && visible(*count) && count->color() == ::palette.onPrimary);
            assert(labelWithText(*child, "5"));
            bool plateFound = false;
            for (const auto &node : avatar->children())
                if (const auto *rect = dynamic_cast<const RectNode *>(node.get());
                    rect && visible(*rect) && rect->style().fill == ::palette.primary &&
                    rect->style().radius == 4.f) {
                    plateFound = true;
                    assert(rect->style().fill.a == 1.f);
                    assert(count->x() >= rect->x() && count->y() >= rect->y());
                    assert(count->x() + count->width() <= rect->x() + rect->width() + .5f);
                }
            assert(plateFound);
            unchanged();
        }
        // Invalid parents and ordinary children cannot acquire account fold state.
        ui.execute("soju-group-toggle:test");
        ui.execute("soju-group-toggle:missing");
        frame();
        assert(!model.settings.workspace.contains("soju-group:test"));
        assert(!model.settings.workspace.contains("soju-group:missing"));
        unchanged();
        assert(std::any_of(model.actions.begin(), model.actions.end(),
                           [](const Action &a) { return a.type == "save"; }));
        // Edit the live profile, not a replacement rail or a caption-only model stand-in.
        ui.execute("server:" + parent.name);
        frame();
        auto *dialogs = visibleNode<Dialogs>(ui.root());
        assert(dialogs && dialogs->settingsOpen());
        auto *alias = inputWithText(*dialogs, parent.alias);
        auto *pickerCaption = labelWithText(*dialogs, parent.alias);
        auto *picker = pickerCaption ? dynamic_cast<Select *>(pickerCaption->parent()) : nullptr;
        assert(alias && alias->enabled() && picker);
        dispatcher.setFocus(alias->inputArea());
        alias->selectAll();
        alias->textInputApplyEdit(
            {.commitText = "Renamed account", .preeditText = {}, .hasCommitText = true});
        frame();
        assert(inputWithText(*dialogs, "Renamed account") == alias &&
               picker->selectedText() == "Renamed account");
        assert(areaWithKey(ui.root(), "server:" + parent.name) == avatar &&
               accountCaption->text() == "Renamed account");
        assert(model.servers.back().name == parent.name &&
               model.servers.back().alias == "Renamed account" &&
               model.servers.front().sojuParent == parent.name &&
               model.servers.front().sojuNetworkId == "7" &&
               model.settings.workspace.at("soju-group:" + parent.name) == "collapsed");
        auto *username = inputWithText(*dialogs, "fold-account-user");
        auto *password = inputWithText(*dialogs, "fold-account-secret");
        assert(username && password && password->enabled());
        dispatcher.setFocus(username->inputArea());
        username->selectAll();
        username->textInputApplyEdit(
            {.commitText = "edited-account-user", .preeditText = {}, .hasCommitText = true});
        dispatcher.setFocus(password->inputArea());
        password->selectAll();
        password->textInputApplyEdit(
            {.commitText = "edited-account-secret", .preeditText = {}, .hasCommitText = true});
        const auto passwordEditing = password->editingState();
        model.networks[parent.name].state = "Failed";
        model.networks[parent.name].error = "Account connection refused";
        frame();
        assert(inputWithText(*dialogs, "edited-account-user") == username &&
               inputWithText(*dialogs, "edited-account-secret") == password &&
               password->editingStateMatches(passwordEditing) &&
               dispatcher.focusedArea() == password->inputArea() &&
               model.identities.front().password == "edited-account-secret" &&
               model.servers.back().sasl == "PLAIN" && model.servers.back().password.empty());
        hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
        ui.flush();
        storage.save(model);
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
    Model restarted;
    storage.load(restarted);
    assert(restarted.settings.workspace.at("soju-group:fold-account") == "collapsed");
    const auto savedParent =
        std::find_if(restarted.servers.begin(), restarted.servers.end(),
                     [&](const auto &profile) { return profile.name == parent.name; });
    const auto savedChild =
        std::find_if(restarted.servers.begin(), restarted.servers.end(),
                     [](const auto &profile) { return profile.name == "test"; });
    assert(savedParent != restarted.servers.end() && savedParent->sojuAccount &&
           savedParent->alias == "Renamed account" && savedParent->host == parent.host &&
           savedChild != restarted.servers.end() && savedChild->sojuParent == parent.name &&
           savedChild->sojuNetworkId == "7");
    assert(savedParent->sasl == "PLAIN" && savedParent->password.empty() &&
           restarted.identities.size() == model.identities.size() &&
           restarted.identities.front().username == "edited-account-user" &&
           restarted.identities.front().password.empty() &&
           Storage::identityPassword(restarted.identities.front()) == "edited-account-secret");
    theme.update(restarted);
    Ui ui(restarted, clipboard);
    ui.update(1600, 1000, 1);
    ui.root().layout(renderer);
    auto *avatar = areaWithKey(ui.root(), "server:fold-account");
    auto *child = areaWithKey(ui.root(), "server:test");
    assert(avatar && visible(*avatar) && child && !visible(*child));
    assert(labelWithText(*avatar, "Renamed account"));
    assert(restarted.activeBuffer == edgeBuffers[0]);
}

void staleUploadHostMenuCheck() {
    using namespace blast;
    for (const bool hostStage : {false, true})
        for (const std::string_view change :
             {"typed", "preedit", "switch", "delete", "cancel", "replace"}) {
            auto model = edgeModel();
            model.buffers.at(edgeBuffers[0]).draft.clear();
            model.settings.transparency = true;
            model.settings.opacity = .3f;
            Clipboard clipboard;
            Theme theme;
            theme.update(model);
            InputDispatcher dispatcher;
            PangoRenderer renderer;
            MenuHost menu;
            Ui ui(model, clipboard);
            dispatcher.setSceneRoot(&ui.root());
            ui.setInputDispatcher(dispatcher);
            ui.setWindowActive(true);
            ui.root().setPopupContext(&menu);
            const auto frame = [&] {
                ui.update(1600, 1000, 1);
                ui.root().layout(renderer);
            };
            // Reproduce the native producer's close/dismiss-before-activation order,
            // retaining the selected callback across close just as ContextMenuPopup does.
            const auto closeNative = [&] {
                auto dismiss = menu.callbacks.onDismiss;
                menu.closeSelectDropdown();
                if (dismiss)
                    dismiss();
            };
            const auto selectNative = [&](std::size_t value) {
                auto select = menu.callbacks.onSelect;
                assert(menu.open && select);
                closeNative();
                select(value);
            };
            const auto textSource = [&] {
                const auto found =
                    std::find_if(menu.request.menu.begin(), menu.request.menu.end(),
                                 [](const ContextMenuEntry &entry) {
                                     return entry.enabled && entry.label == "Text / paste…";
                                 });
                assert(found != menu.request.menu.end());
                return found->value;
            };
            frame();
            auto *composer = composerControl(ui.root(), "input");
            assert(composer);
            auto *input = dynamic_cast<Input *>(composer->textInputClient());
            auto *paperclip = composerControl(ui.root(), "upload");
            assert(input && visible(*input) && paperclip && visible(*paperclip));
            click(dispatcher, *paperclip);
            assert(menu.open && menu.callbacks.onSelect);
            std::size_t choice = textSource();
            Input *retainedUpload = nullptr;
            if (hostStage) {
                selectNative(choice);
                frame();
                assert(!menu.open);
                auto *editor = areaWithKey(ui.root(), "upload-text");
                retainedUpload =
                    editor ? dynamic_cast<Input *>(editor->textInputClient()) : nullptr;
                assert(retainedUpload && retainedUpload->insertText("retained upload\n猫"));
                auto *sheet = retainedUpload->parent();
                while (sheet && !dynamic_cast<Box *>(sheet))
                    sheet = sheet->parent();
                assert(sheet && static_cast<Box *>(sheet)->style().fill.a == 1.f);
                auto *hostChoice = areaWithKey(ui.root(), "upload-host");
                assert(hostChoice && visible(*hostChoice));
                ui.execute("upload-host");
                frame();
                assert(menu.open && menu.callbacks.onSelect);
                const auto provider =
                    std::find_if(menu.request.menu.begin(), menu.request.menu.end(),
                                 [&](const ContextMenuEntry &entry) {
                                     return entry.enabled && entry.radio &&
                                            entry.value == static_cast<std::size_t>(
                                                               model.settings.uploads.provider);
                                 });
                assert(provider != menu.request.menu.end() && provider->toggleState == 1 &&
                       menu.request.selectedIndex == provider->value);
                const auto other = std::find_if(menu.request.menu.begin(), menu.request.menu.end(),
                                                [&](const ContextMenuEntry &entry) {
                                                    return entry.enabled && entry.radio &&
                                                           entry.value != provider->value;
                                                });
                assert(other != menu.request.menu.end());
                choice = other->value;
            }
            auto staleSelect = menu.callbacks.onSelect;
            auto *closeUpload = areaWithKey(ui.root(), "upload-close");
            assert(closeUpload && visible(*closeUpload) == hostStage);
            const auto providerBefore = model.settings.uploads.provider;
            std::optional<Input::EditingState> expectedComposition;
            std::vector<Input::EditSnapshot> expectedUndo, expectedRedo;
            if (change == "cancel" || change == "replace") {
                closeNative();
            } else if (change == "switch") {
                ui.execute("buffer:" + std::string(edgeBuffers[1]));
            } else if (change == "delete") {
                model.buffers.erase(edgeBuffers[0]);
            } else {
                TextInputEdit edit{};
                if (change == "typed") {
                    edit.commitText = "new draft";
                    edit.hasCommitText = true;
                } else {
                    edit.preeditText = "猫";
                    edit.preeditCursorBegin = edit.preeditCursorEnd = 3;
                    edit.hasPreedit = true;
                }
                static_cast<TextInputClient &>(*input).textInputApplyEdit(edit);
                if (change == "preedit") {
                    expectedComposition = input->editingState();
                    expectedUndo = expectedComposition->history->undo;
                    expectedRedo = expectedComposition->history->redo;
                    assert(input->composing() && expectedComposition->preeditBase &&
                           expectedComposition->preeditBase->value.empty() &&
                           expectedComposition->current.value == edit.preeditText);
                }
            }
            // Once editing has begun, changing the original draft is allowed: the
            // retained upload can still be recovered without replacing that draft.
            // Dismiss this optional host menu before delivering its late callback.
            if (hostStage && change != "cancel" && change != "replace")
                closeNative();
            frame();
            assert(!menu.open);
            if (change == "replace") {
                if (hostStage) {
                    ui.execute("upload-host");
                    frame();
                } else {
                    click(dispatcher, *paperclip);
                }
                assert(menu.open && menu.callbacks.onSelect);
                if (!hostStage)
                    textSource();
            }
            // Late source callbacks cannot start an upload; dismissed host callbacks
            // cannot replace the retained upload or a newer host/source popup.
            staleSelect(choice);
            frame();
            assert(menu.open == (change == "replace") && visible(*closeUpload) == hostStage &&
                   model.settings.uploads.provider == providerBefore);
            if (change == "replace") {
                if (!hostStage)
                    textSource();
                closeNative();
                frame();
                assert(!menu.open);
            }
            if (hostStage) {
                assert(retainedUpload && retainedUpload->value() == "retained upload\n猫");
                ui.execute("upload-host");
                frame();
                assert(menu.open &&
                       menu.request.selectedIndex == static_cast<std::size_t>(providerBefore));
                closeNative();
                frame();
            }
            assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
            if (change == "typed")
                assert(input->value() == "new draft" &&
                       model.buffers.at(edgeBuffers[0]).draft == "new draft");
            if (change == "preedit") {
                assert(expectedComposition && input->composing() &&
                       input->editingStateMatches(*expectedComposition) &&
                       expectedComposition->history->undo == expectedUndo &&
                       expectedComposition->history->redo == expectedRedo &&
                       model.buffers.at(edgeBuffers[0]).draft.empty());
            }
            if (change == "switch")
                assert(model.activeBuffer == edgeBuffers[1]);
            if (change == "delete")
                assert(!model.buffers.contains(edgeBuffers[0]));
            dispatcher.setFocus(nullptr);
            dispatcher.setSceneRoot(nullptr);
        }
}

void titlebarGeometryCheck() {
    auto model = edgeModel();
    model.settings.workspace["native_navigation_mode"] = "hidden";
    model.settings.workspace["native_server_rail_visible"] = "false";
    Clipboard clipboard;
    blast::Theme theme;
    PangoRenderer renderer;
    blast::Ui ui(model, clipboard);
    const auto checkRightmostControls = [&](float width, float scale) {
        auto *settings = areaWithKey(ui.root(), "topbar-settings");
        auto *close = areaWithKey(ui.root(), "topbar-close");
        assert(settings && visible(*settings) && close && visible(*close));
        assert(settings->width() >= 32 * scale && settings->height() >= 32 * scale);
        assert(std::abs(close->x() - (settings->x() + settings->width()) - 6 * scale) < .1f);
        const float right = close->x() + close->width();
        assert(right <= width && right >= width - 12 * scale);
    };
    for (const float scale : {1.f, 1.33f, 2.f}) {
        model.settings.scale = scale;
        theme.update(model);
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
        auto *title = visibleLabelContaining(ui.root(), "BlastIRC");
        auto *logo = visibleNode<Image>(ui.root());
        auto *control = areaWithKey(ui.root(), "topbar-navigation");
        assert(title && logo && logo->hasImage() && control);
        float titleX = 0, titleY = 0, logoRight = 0, logoY = 0;
        Node::mapToScene(title, 0, 0, titleX, titleY);
        Node::mapToScene(logo, logo->width(), 0, logoRight, logoY);
        assert(logoRight < titleX);
        // Optical placement must not move the shared native titlebar hit targets.
        float controlX = 0, controlCenter = 0, logoX = 0, logoCenter = 0;
        Node::mapToScene(control, 0, control->height() / 2, controlX, controlCenter);
        Node::mapToScene(logo, 0, logo->height() / 2, logoX, logoCenter);
        assert(std::abs(controlCenter - logoCenter) <= .5f);
        assert(control->width() >= 32 * scale && control->height() >= 32 * scale);
        assert(logoY <= 8 * scale);
        auto *application = areaWithKey(ui.root(), "topbar-application");
        assert(application && visible(*application));
        auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
        assert(composer);
        assert(application->x() == paneFor(*composer)->x() && logoX == application->x() &&
               headerFor(*composer)->x() == 0);
        const float paneY = paneFor(*composer)->y();
        const bool compact = 1600 < 1000 * scale || 1000 < 600 * scale;
        assert(std::abs(paneY - (compact ? 57.f : 63.f) * scale) < .1f);
        assert(headerFor(*composer)->height() >= 32 * scale &&
               headerFor(*composer)->height() <= 36 * scale);
        auto *pane = paneFor(*composer);
        auto *transcript = visibleNode<blast::TranscriptView>(*pane);
        assert(transcript);
        int dividers = 0;
        for (const auto &child : headerFor(*composer)->children())
            if (const auto *rule = dynamic_cast<const Box *>(child.get()); rule && visible(*rule)) {
                ++dividers;
                assert(rule->x() == transcript->x() && rule->width() == transcript->width());
                assert(rule->height() <= 1.f && rule->style().borderWidth == 0 &&
                       rule->style().fill.a > 0 && rule->style().fill.a < 1.f);
            }
        assert(dividers == 1);
        assert(std::ranges::any_of(pane->children(), [&](const auto &child) {
            const auto *surface = dynamic_cast<const Box *>(child.get());
            return surface && surface->width() == pane->width() &&
                   surface->height() == pane->height() && surface->style().borderWidth == 0;
        }));
        auto *status = areaWithKey(ui.root(), "status-nick");
        assert(status && visible(*status));
        const float footerTop = 1000 - (compact ? 32.f : 40.f) * scale;
        const float chatBottom = paneY + paneFor(*composer)->height();
        assert(std::abs(chatBottom - (footerTop - 4 * scale)) < .1f);
        assert(std::abs(pointerPoint(*status)[1] - (footerTop + 1 + 1000) / 2) < .1f);
        auto *statusLabel = visibleNode<Label>(*status);
        assert(statusLabel);
        assert(std::abs(pointerPoint(*statusLabel)[1] - (chatBottom + 1000) / 2) < .1f);
        const auto naturalTitle =
            renderer.measureText(title->text(), title->fontSize(), title->font(), 0, 1,
                                 title->textAlign(), title->ellipsize(), false);
        assert(title->width() + .5f >= naturalTitle.width);
        assert(application->x() + application->width() + 64 * scale <=
               areaWithKey(ui.root(), "topbar-networks")->x());
        InputArea *previous = nullptr;
        for (const auto key :
             {"topbar-networks", "topbar-mentions", "topbar-mark-all-read", "topbar-navigation",
              "topbar-command", "topbar-settings", "topbar-close"}) {
            auto *button = areaWithKey(ui.root(), key);
            assert(button);
            if (!visible(*button))
                continue;
            assert(button->width() >= 32 && button->height() >= 32);
            const auto point = pointerPoint(*button);
            assert(point[0] > 0 && point[0] < 1600);
            if (previous) {
                float previousRight = 0, previousY = 0, left = 0, y = 0;
                Node::mapToScene(previous, previous->width(), 0, previousRight, previousY);
                Node::mapToScene(button, 0, 0, left, y);
                assert(std::abs(left - previousRight - 6 * scale) < .1f &&
                       std::abs(y - previousY) < .1f);
            }
            previous = button;
        }
        checkRightmostControls(1600, scale);
        const float compactWidth = 760 * scale - 1;
        ui.update(compactWidth, 1000, 1);
        ui.root().layout(renderer);
        checkRightmostControls(compactWidth, scale);
    }
}

void topbarReadAllCheck() {
    using namespace blast;
    auto model = edgeModel();
    for (auto &[id, buffer] : model.buffers)
        buffer.unread = 0;
    auto &search = model.buffers["search:topbar"];
    search.kind = "search";
    search.unread = 9;
    auto &serverLog = model.buffers["other/*server*"];
    serverLog.id = "other/*server*";
    serverLog.server = "other";
    serverLog.kind = "server";
    serverLog.unread = 4;
    auto &feed = model.buffers[GlobalMentionsBufferId];
    feed.id = GlobalMentionsBufferId;
    feed.kind = "mentions";
    feed.target = "Mentions";
    Theme theme;
    PangoRenderer renderer;
    InputDispatcher dispatcher;
    Clipboard clipboard;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    float currentWidth = 1600;
    const auto frame = [&](float width = 1600) {
        theme.update(model);
        currentWidth = width;
        ui.update(width, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *readAll = areaWithKey(ui.root(), "topbar-mark-all-read");
    auto *application = areaWithKey(ui.root(), "topbar-application");
    assert(readAll && application && !visible(*readAll));
    assert(dispatcher.firstTabFocusUnder(readAll) == nullptr);
    auto *title = visibleLabelContaining(ui.root(), "BlastIRC ▾");
    assert(title && title->text() == "BlastIRC ▾");
    const auto menuHasReadAll = [&] {
        click(dispatcher, *application);
        frame(currentWidth);
        assert(menu.open);
        const bool found = std::any_of(menu.request.menu.begin(), menu.request.menu.end(),
                                       [](const ContextMenuEntry &entry) {
                                           return entry.label == "Mark all read" && entry.enabled;
                                       });
        assert(!menu.request.menu.empty() && menu.request.menu.front().label == "Add network");
        if (found)
            assert(menu.request.menu.size() > 1 && menu.request.menu[1].label == "Mark all read");
        menu.closeSelectDropdown();
        return found;
    };
    frame(759);
    assert(!menuHasReadAll());
    frame();
    auto *mentions = areaWithKey(ui.root(), "topbar-mentions");
    auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
    assert(mentions && visible(*mentions) && composer);
    const auto document = composer->editingState();
    const auto selectedServer = model.settings.workspace.at("selected_server");
    click(dispatcher, *mentions);
    frame();
    assert(model.activeBuffer == GlobalMentionsBufferId);
    assert(model.settings.workspace.at("selected_server") == selectedServer);
    ui.execute("buffer:" + std::string(edgeBuffers[0]));
    frame();
    assert(inputWithText(ui.root(), edgeDrafts[0]) == composer &&
           composer->editingStateMatches(document));
    auto &chat = model.buffers.at(edgeBuffers[1]);
    chat.archived = true;
    chat.unread = 1;
    for (const float scale : {1.f, 1.5f, 2.f}) {
        model.settings.scale = scale;
        frame(760 * scale);
        assert(visible(*readAll) && !menuHasReadAll());
        frame(760 * scale - 1);
        assert(!visible(*readAll) && dispatcher.firstTabFocusUnder(readAll) == nullptr);
        assert(menuHasReadAll());
        frame(760 * scale);
        assert(visible(*readAll));
    }
    model.settings.scale = 1;
    frame();
    title = visibleLabelContaining(ui.root(), "BlastIRC ▾");
    assert(title && title->text() == "BlastIRC ▾ · 1 unread");
    for (const auto key : {XKB_KEY_Return, XKB_KEY_space}) {
        dispatcher.setFocus(readAll);
        const auto before = model.actions.size();
        nativeKey(ui, dispatcher, key);
        frame();
        assert(std::count_if(model.actions.begin() + before, model.actions.end(),
                             [](const Action &action) { return action.type == "read-all"; }) == 1);
    }
    model.actions.clear();
    for (const bool touch : {false, true}) {
        for (const bool fold : {false, true}) {
            frame();
            const auto point = pointerPoint(*readAll);
            dispatcher.setFocus(readAll);
            ui.beginPointerInteraction(point[0], point[1]);
            assert(!ui.handlePointerButton(BTN_LEFT, true, point[0], point[1], touch));
            dispatcher.pointerButton(point[0], point[1], BTN_LEFT, true, 201, 2010, touch);
            chat.muted = !fold;
            frame(fold ? 759 : 1600);
            assert(!visible(*readAll) && !dispatcher.pointerCaptured());
            assert(dispatcher.focusedArea() != readAll &&
                   dispatcher.firstTabFocusUnder(readAll) == nullptr);
            chat.muted = false;
            frame();
            assert(ui.handlePointerButton(BTN_LEFT, false, point[0], point[1], touch));
            frame();
            assert(std::none_of(model.actions.begin(), model.actions.end(),
                                [](const Action &action) { return action.type == "read-all"; }));
        }
    }
    frame(759);
    click(dispatcher, *application);
    frame();
    assert(menu.open);
    menu.select("Mark all read");
    frame(759);
    assert(std::count_if(model.actions.begin(), model.actions.end(),
                         [](const Action &action) { return action.type == "read-all"; }) == 1);
    chat.unread = 0;
    frame(759);
    assert(!menuHasReadAll());
    dispatcher.setSceneRoot(nullptr);
}

void initialHistoryConsumerCheck() {
    using namespace blast;
    auto model = edgeModel();
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    buffer.kind = "channel";
    buffer.joined = true;
    Message cached;
    cached.id = "cached-initial-history";
    cached.nick = "Peer";
    cached.text = "Retained conversation https://example.invalid/cached-history";
    cached.time = "2026-11-07T12:34:56Z";
    cached.history = true;
    buffer.messages.push_back(cached);
    ++buffer.messagesRevision;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    const auto frame = [&](float width = 1600.f) {
        ui.update(width, 900, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input));
    auto *header = headerFor(*input);
    // History status remains independent of the conversation identity.
    InputArea *historyArea = nullptr;
    for (const auto &child : header->children())
        if (auto *area = dynamic_cast<InputArea *>(child.get()))
            for (const auto &item : area->children())
                if (dynamic_cast<Spinner *>(item.get()))
                    historyArea = area;
    assert(historyArea);
    const float headerHeight = header->height();
    const auto status = [&] { return visibleNode<Label>(*historyArea); };
    auto *spinner = visibleNode<Spinner>(*header);
    assert(!spinner && !status());
    buffer.loading = true; // Manual history/search activity is not initial synchronization.
    frame();
    assert(!status() && !visibleNode<Spinner>(*header));
    for (const auto navigation :
         {SidebarMode::Expanded, SidebarMode::Compact, SidebarMode::Hidden}) {
        for (const auto state :
             {HistorySyncState::Queued, HistorySyncState::Loading, HistorySyncState::Idle}) {
            buffer.initialHistorySync = state;
            frame();
            assert(header->height() == headerHeight);
            auto *label = status();
            assert(bool(label) == (state != HistorySyncState::Idle));
            if (label) {
                assert(!label->text().empty() && label->width() > 0 && label->height() > 0);
                assert(label->x() >= 0 && label->x() + label->width() <= historyArea->width() + 1);
                assert(label->y() >= 0 &&
                       label->y() + label->height() <= historyArea->height() + 1);
            }
            spinner = visibleNode<Spinner>(*header);
            assert(bool(spinner) == (state == HistorySyncState::Loading));
            assert(!spinner || !spinner->spinning()); // Reduced motion retains legible status.
            auto *retained =
                areaWithTooltip(*paneFor(*input), "https://example.invalid/cached-history");
            assert(retained && visible(*retained));
            assert(visibleCount<TranscriptView>(ui.root()) == 1);
            assert(visibleCount<Sidebar>(ui.root()) == int(navigation != SidebarMode::Hidden));
            assert(buffer.messages.size() == 1 && buffer.messages.front().id == cached.id);
        }
        ui.execute("toggle-navigation");
        frame();
    }
    buffer.initialHistorySync = HistorySyncState::Loading;
    frame(360);
    assert(header->height() == headerHeight && visible(*historyArea));
    assert(historyArea->width() >= 12 && visibleNode<Spinner>(*historyArea));
    assert(historyArea->hasTooltip());
    const auto narrowTooltip = historyArea->tooltipContent();
    const auto *narrowCaption = std::get_if<std::string>(&narrowTooltip);
    assert(narrowCaption && !narrowCaption->empty());
    buffer.initialHistorySync = HistorySyncState::Idle;
    frame();
    auto *line = visibleNode<ModeLine>(ui.root());
    assert(line);
    auto &background = model.buffers.at(edgeBuffers[1]);
    background.initialHistorySync = HistorySyncState::Queued;
    frame();
    auto *history = areaWithKey(*line, "status-history");
    assert(history && visible(*history) && !status());
    auto *remaining = visibleLabelContaining(*history, "History ");
    assert(remaining &&
           areaWithTooltip(*history, "History 1 left\nShow queued and loading conversations") ==
               history);
    buffer.initialHistorySync = HistorySyncState::Loading;
    frame();
    assert(visible(*remaining) &&
           areaWithTooltip(*history, "History 2 left\nShow queued and loading conversations") ==
               history);
    buffer.initialHistorySync = background.initialHistorySync = HistorySyncState::Idle;
    frame();
    assert(!visible(*remaining) && !status());
    model.settings.reducedMotion = false;
    buffer.initialHistorySync = HistorySyncState::Loading;
    frame();
    spinner = visibleNode<Spinner>(*header);
    assert(spinner && spinner->spinning());
    ui.execute("buffer:" + std::string(edgeBuffers[1]));
    frame();
    assert(!visible(*header) && !spinner->spinning());
    buffer.initialHistorySync = HistorySyncState::Idle;
    frame();
    ui.execute("buffer:" + std::string(edgeBuffers[0]));
    frame();
    assert(visible(*header) && !status() && !spinner->spinning());
    buffer.loading = false;
    auto &network = model.networks.at(buffer.server);
    network.state = "Ready";
    network.caps.insert("draft/chathistory");
    model.actions.clear();
    buffer.historyState.gaps = {{915, {}, {cached.id, cached.time}, false}};
    frame();
    auto *gapArea =
        areaWithTooltip(*paneFor(*input), "Missing history loads when this interval is visible");
    assert(gapArea && visible(*gapArea));
    assert(model.actions.size() == 1 && model.actions.back().type == "history-gap" &&
           model.actions.back().buffer == buffer.id && model.actions.back().text == "915");
    model.actions.clear();
    buffer.historyState.gaps.clear();
    click(dispatcher, *gapArea); // Dismissed metadata cannot dispatch a retained native action.
    assert(model.actions.empty());
    frame();
    assert(!visible(*gapArea) && buffer.messages.size() == 1 &&
           buffer.messages.front().id == cached.id);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void statusIdentityCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.identities[0].nick = "ConfiguredLocal";
    Identity otherIdentity;
    otherIdentity.name = "other";
    otherIdentity.nick = "ConfiguredOther";
    model.identities.push_back(std::move(otherIdentity));
    ServerConfig otherServer;
    otherServer.name = "other";
    otherServer.identity = "other";
    model.servers.push_back(std::move(otherServer));
    auto &other = model.buffers["other/*server*"];
    other.id = "other/*server*";
    other.server = "other";
    other.kind = "server";
    model.networks["other"].state = "Disconnected";
    auto &network = model.networks["test"];
    network.state = "Ready";
    network.nick = "CurrentLocal";
    Theme theme;
    theme.update(model);
    PangoRenderer renderer;
    ModeLine line(model, [](std::string) {}, [](Node &) {});
    line.setSize(1200, 30);
    const auto frame = [&] {
        line.sync(1, SidebarMode::Expanded);
        line.layout(renderer);
    };
    frame();
    assert(visibleLabelContaining(line, "CurrentLocal") && visibleLabelContaining(line, "test") &&
           visibleLabelContaining(line, "Online"));
    assert(visibleCount<Glyph>(line) == 3);
    assert(!visibleLabelContaining(line, model.buffers.at(edgeBuffers[0]).target));
    assert(!visibleLabelContaining(line, "ConfiguredLocal"));
    network.nick = "RenamedLocal";
    assert(!areaWithKey(line, "status-mark-all-read"));
    frame();
    assert(visibleLabelContaining(line, "RenamedLocal"));
    assert(!visibleLabelContaining(line, "CurrentLocal"));
    network.state = "Disconnected";
    frame();
    assert(visibleLabelContaining(line, "ConfiguredLocal"));
    assert(!visibleLabelContaining(line, "RenamedLocal"));
    model.activeBuffer = other.id;
    frame();
    assert(visibleLabelContaining(line, "ConfiguredOther"));
    assert(!visibleLabelContaining(line, "ConfiguredLocal"));
    model.activeBuffer = edgeBuffers[0];
    model.servers[0].alias.assign(200, 'a');
    network.nick.assign(30, 'n');
    network.state = "Ready";
    model.status = "Reconnect failed; retained draft.";
    line.setSize(720, 30);
    frame();
    auto *feedback = labelWithText(line, model.status);
    assert(feedback && visible(*feedback));
    const auto feedbackNatural =
        renderer.measureText(feedback->text(), feedback->fontSize(), feedback->font(), 0, 1,
                             TextAlign::Start, TextEllipsize::End, false);
    assert(feedback->width() + .5f >= feedbackNatural.width);
    model.networks.erase("test");
    model.servers.erase(model.servers.begin());
    model.networks["other"].state = "Ready";
    model.networks["other"].nick = "UnrelatedLiveNick";
    model.status.clear();
    line.setSize(1200, 30);
    frame();
    assert(visibleLabelContaining(line, "Network"));
    assert(visibleLabelContaining(line, "Disconnected"));
    assert(!visibleLabelContaining(line, "UnrelatedLiveNick"));
    // A serverless global view has no single network connection or nick to report.
    auto &feed = model.buffers[GlobalMentionsBufferId];
    feed.id = GlobalMentionsBufferId;
    feed.kind = "mentions";
    feed.target = "Mentions";
    model.activeBuffer = feed.id;
    model.networks["test"].state = "Ready";
    model.networks["test"].nick = "LocalConnectedNick";
    frame();
    assert(!visibleLabelContaining(line, "Disconnected"));
    assert(!visibleLabelContaining(line, "UnrelatedLiveNick"));
    assert(!visibleLabelContaining(line, "LocalConnectedNick"));
    auto *globalContext = visibleLabelContaining(line, "All networks");
    auto *readOnly = visibleLabelContaining(line, "Read only");
    assert(globalContext && readOnly && visibleLabelContaining(line, "Mentions"));
    assert(globalContext->width() > 0 && readOnly->width() > 0);
    // Unrelated connection failure cannot change global view identity or status.
    model.networks["other"].state = "Failed";
    model.networks["other"].error = "Unrelated failure";
    frame();
    assert(!visibleLabelContaining(line, "Disconnected"));
    assert(!visibleLabelContaining(line, "Unrelated failure"));
    assert(visibleLabelContaining(line, "All networks") &&
           visibleLabelContaining(line, "Read only"));
}

void statusDetailsCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.networks["test"].state = "Ready";
    const std::string snapshot = "Command failed\n" + std::string(500, 'x') + "\nEnd";
    model.status = snapshot;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *status = areaWithKey(ui.root(), "status-feedback");
    assert(status && visible(*status));
    assert(areaWithTooltip(ui.root(), snapshot + "\nOpen status details") == status);
    for (const std::uint32_t key :
         {std::uint32_t(XKB_KEY_Return), std::uint32_t(XKB_KEY_space), 0u}) {
        dispatcher.setFocus(status);
        if (key)
            nativeKey(ui, dispatcher, key);
        else
            click(dispatcher, *status);
        frame();
        auto *dialog = visibleNode<Dialogs>(ui.root());
        assert(dialog && dialog->active());
        auto *value = inputWithText(*dialog, snapshot);
        assert(value && visible(*value));
        assert(value->cursorPosition() == 0 && value->selectionAnchor() == 0);
        value->selectAll();
        assert(!value->insertText("changed"));
        assert(value->value() == snapshot && model.status == snapshot);
        model.status = "Later feedback";
        frame();
        assert(value->value() == snapshot);
        model.status = snapshot;
        hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
        assert(!dialog->active() && dispatcher.focusedArea() == status);
    }
    model.networks["test"].error = "Connection failure\nDetails";
    frame();
    dispatcher.setFocus(status);
    nativeKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    auto *dialog = visibleNode<Dialogs>(ui.root());
    assert(dialog && inputWithText(*dialog, model.networks["test"].error));
    assert(model.status == snapshot);
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void statusActionsCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.networks.at("test").state = "Ready";
    model.servers.front().alias = "Local alias";
    model.buffers.at(edgeBuffers[1]).initialHistorySync = HistorySyncState::Queued;
    model.buffers.at(edgeBuffers[2]).initialHistorySync = HistorySyncState::Loading;
    model.buffers.at(edgeBuffers[2]).muted = true;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    ui.root().setPopupContext(&menu);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1400, 900, 1);
        ui.root().layout(renderer);
    };
    const auto control = [&](std::string_view key) {
        auto *area = areaWithKey(ui.root(), key);
        assert(area && visible(*area));
        return area;
    };
    frame();
    auto *nick = control("status-nick");
    auto *networkName = control("status-network");
    auto *connection = control("status-connection");
    auto *line = connection->parent();
    assert(dynamic_cast<ModeLine *>(line));
    assert(areaWithTooltip(*connection, "Online\nShow connection actions") == connection);
    const auto roundedPlate = [](Node &node) {
        Box *plate = nullptr;
        for (const auto &child : node.children())
            if (auto *box = dynamic_cast<Box *>(child.get());
                box && visible(*box) && box->style().radius != 0.f && box->style().fill.a > 0) {
                assert(!plate && !box->hitTestVisible());
                plate = box;
            }
        assert(plate);
        return plate;
    };
    const auto bounds = [](const Node &node) {
        std::array<float, 4> rect{};
        Node::transformedBounds(&node, rect[0], rect[1], rect[2], rect[3]);
        return rect;
    };
    const auto fitsInside = [&](const Node &outer, const Node &inner) {
        const auto [l, t, r, b] = bounds(outer);
        const auto [x, y, endX, endY] = bounds(inner);
        return l <= x && t <= y && endX <= r && endY <= b;
    };
    auto *identityPlate = roundedPlate(*line);
    const std::array segments{nick, networkName, connection};
    for (auto *area : segments) {
        assert(area->parent() == line && area->hitTestVisible() && area->focusable());
        auto *label = visibleNode<Label>(*area);
        auto *icon = visibleNode<Glyph>(*area);
        assert(label && icon && fitsInside(*identityPlate, *label) &&
               fitsInside(*identityPlate, *icon));
    }
    std::vector<const Box *> dividers;
    for (const auto &child : identityPlate->children())
        if (const auto *box = dynamic_cast<const Box *>(child.get()); box && visible(*box)) {
            assert(!box->hitTestVisible() && box->style().fill.a > 0 && box->width() > 0 &&
                   box->width() < box->height() && box->height() < identityPlate->height() &&
                   fitsInside(*identityPlate, *box));
            dividers.push_back(box);
        }
    assert(dividers.size() == 2);
    std::ranges::sort(dividers, {}, [](const Box *rule) { return rule->x(); });
    for (size_t i = 0; i < dividers.size(); ++i) {
        const float left = bounds(*segments[i])[2], right = bounds(*segments[i + 1])[0];
        const auto rule = bounds(*dividers[i]);
        assert(left <= right + .5f && std::abs(rule[0] + rule[2] - left - right) <= 2.f);
    }
    const auto segmentHighlighted = [](const InputArea &area) {
        return std::ranges::any_of(area.children(), [&](const auto &node) {
            auto *box = dynamic_cast<Box *>(node.get());
            return box && visible(*box) && box->style().fill.a > 0 && box->height() > 1 &&
                   box->x() >= 0 && box->x() + box->width() <= area.width() + .5f;
        });
    };
    const auto noneHighlighted = [&] {
        return std::ranges::none_of(segments,
                                    [&](const auto *area) { return segmentHighlighted(*area); });
    };
    assert(noneHighlighted());
    const auto hasUnderline = [&] {
        return std::ranges::any_of(connection->children(), [&](const auto &node) {
            return node->visible() && node->width() == connection->width() && node->height() == 1 &&
                   node->y() == connection->height() - 1;
        });
    };
    dispatcher.setFocus(networkName);
    nativeKey(ui, dispatcher, XKB_KEY_Tab);
    frame();
    assert(dispatcher.focusedArea() == connection && hasUnderline());
    assert(segmentHighlighted(*connection) && !segmentHighlighted(*networkName) &&
           !segmentHighlighted(*nick));
    dispatcher.setFocus(nullptr);
    assert(!hasUnderline() && noneHighlighted());
    float x = 0, y = 0;
    Node::mapToScene(connection, connection->width() / 2, connection->height() / 2, x, y);
    dispatcher.pointerMotion(x, y, 1);
    assert(connection->hovered() && segmentHighlighted(*connection) &&
           !segmentHighlighted(*networkName) && !segmentHighlighted(*nick));
    dispatcher.setFocus(connection);
    assert(hasUnderline());
    dispatcher.pointerButton(x, y, BTN_LEFT, true, 2, 2, false);
    assert(!hasUnderline());
    dispatcher.cancelPointerCapture();
    dispatcher.pointerLeave();
    click(dispatcher, *nick);
    frame();
    auto *composer = inputWithText(ui.root(), "/nick ");
    assert(composer && dispatcher.focusedArea() == composer->inputArea());
    assert(composer->cursorPosition() == 6 && model.buffers.at(edgeBuffers[0]).draft == "/nick ");
    ui.execute("undo");
    frame();
    assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
    dispatcher.setFocus(nick);
    const InputArea::KeyData enter{.sym = XKB_KEY_Return, .pressed = true};
    assert(ui.handleKey(enter));
    frame();
    assert(ui.handleKey(enter));
    assert(ui.handleKey({.sym = XKB_KEY_Return, .pressed = false}));
    assert(model.buffers.at(edgeBuffers[0]).draft == "/nick ");
    ui.execute("undo");
    frame();
    assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);

    model.status = "Retained feedback";
    nativeKey(ui, dispatcher, 'x', KeyMod::Ctrl);
    frame();
    auto *pendingChord = control("status-chord");
    auto *rightPlate = identityPlate;
    for (auto *area : {pendingChord, control("status-feedback"), control("status-history")}) {
        auto *plate = roundedPlate(*area);
        auto *label = visibleNode<Label>(*area);
        assert(label && fitsInside(*plate, *label));
        const auto rect = bounds(*plate), right = bounds(*rightPlate);
        assert(rect[2] < right[0] && rect[1] == right[1] && rect[3] == right[3]);
        rightPlate = plate;
    }
    dispatcher.setFocus(pendingChord);
    nativeKey(ui, dispatcher, XKB_KEY_space);
    frame();
    auto *chord = areaWithKey(ui.root(), "status-chord");
    assert(chord && !visible(*chord) && model.status == "Retained feedback");
    assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);

    click(dispatcher, *control("status-network"));
    frame();
    auto *dialogs = visibleNode<Dialogs>(ui.root());
    assert(dialogs && dialogs->settingsOpen() && inputWithText(*dialogs, "example.invalid"));
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();

    click(dispatcher, *connection);
    assert(menu.open);
    menu.select("Reconnect");
    frame();
    assert(std::any_of(model.actions.begin(), model.actions.end(), [](const auto &action) {
        return action.type == "connect" && action.text == "test";
    }));
    auto &network = model.networks.at("test");
    network.state = "Disconnected";
    network.retrying = true;
    frame();
    assert(visibleLabelContaining(*connection, "Retrying"));
    for (const auto key : {"status-connection", "server:test"}) {
        click(dispatcher, *control(key),
              key == std::string_view("server:test") ? BTN_RIGHT : BTN_LEFT);
        menu.select("Stop retrying");
        frame();
    }
    assert(std::count_if(model.actions.begin(), model.actions.end(), [](const auto &action) {
               return action.type == "disconnect" && action.text == "test";
           }) == 2);
    const auto openAvatarMenu = [&] { click(dispatcher, *control("server:test"), BTN_RIGHT); };
    const auto actionCount = model.actions.size();
    for (const auto label : {"Stop retrying", "Retry now"}) {
        network.state = "Disconnected";
        network.retrying = true;
        frame();
        openAvatarMenu();
        network.retrying = false;
        network.state = "Ready";
        frame();
        menu.select(label);
        assert(model.actions.size() == actionCount);
    }
    openAvatarMenu();
    ++network.sessionGeneration;
    frame();
    menu.select("Disconnect");
    assert(model.actions.size() == actionCount);
    openAvatarMenu();
    menu.select("Disconnect");
    assert(model.actions.size() == actionCount + 1 && model.actions.back().type == "disconnect" &&
           model.actions.back().text == "test");
    network.state = "Disconnected";
    frame();
    openAvatarMenu();
    menu.select("Connect");
    assert(model.actions.size() == actionCount + 2 && model.actions.back().type == "connect" &&
           model.actions.back().text == "test");
    network.state = "Ready";
    frame();
    click(dispatcher, *connection);
    assert(menu.open);
    menu.select("Open server log");
    frame();
    assert(std::any_of(model.actions.begin(), model.actions.end(), [](const auto &action) {
        return action.type == "open-server-log" && action.buffer == "test";
    }));

    click(dispatcher, *control("status-history"));
    assert(menu.open && menu.request.menu.size() == 1);
    menu.select("Local alias/DM second — Queued");
    frame();
    assert(model.activeBuffer == edgeBuffers[1]);

    network.state.clear();
    network.sessionGeneration = 0;
    frame();
    openAvatarMenu();
    const auto beforeRemoval = model.actions.size();
    model.networks.erase("test");
    model.servers.clear();
    menu.select("Connect");
    assert(model.actions.size() == beforeRemoval);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void onboardingWorkspaceCheck() {
    using namespace blast;
    Model model;
    model.firstRun = false;
    model.settings.reducedMotion = true;
    model.settings.workspace["native_server_rail_visible"] = "false";
    model.settings.workspace["server_rail_width"] = "120";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1280, 760, 1);
        ui.root().layout(renderer);
    };
    const auto control = [&](std::string_view key) -> InputArea * {
        for (const auto &child : ui.root().children())
            if (child->visible())
                if (auto *area = areaWithKey(*child, key); area && visible(*area))
                    return area;
        return nullptr;
    };
    const auto press = [&](std::string_view key) {
        auto *area = control(key);
        assert(area);
        click(dispatcher, *area);
        frame();
    };
    const auto text = [&](std::string_view expected) {
        return visibleLabelContaining(ui.root(), expected);
    };
    const auto action = [&](const char *type, const char *buffer, const char *value) {
        return std::ranges::any_of(model.actions, [&](const Action &a) {
            return a.type == type && a.buffer == buffer && a.text == value;
        });
    };
    const auto addLog = [&](const std::string &server) -> Buffer & {
        const auto id = server + "/*server*";
        auto &buffer = model.buffers[id];
        buffer.id = id;
        buffer.server = server;
        buffer.target = "*server*";
        buffer.kind = "server";
        return buffer;
    };
    frame();
    assert(text("Welcome to BlastIRC"));
    ui.root().clearDirty();
    model.now += .016;
    ui.update(1280, 760, 1);
    assert(!ui.root().paintDirty());
    const auto searchTooltip = commandLabel(model, "Search conversation", "search");
    auto *welcomeHeader = visibleNode<BufferTitleLine>(ui.root());
    assert(welcomeHeader);
    auto *welcomeSearch = areaWithTooltip(*welcomeHeader, searchTooltip);
    assert(welcomeSearch && !visible(*welcomeSearch));
    assert(!dispatcher.firstTabFocusUnder(welcomeSearch));
    auto *more = dispatcher.firstTabFocusUnder(welcomeHeader);
    assert(more && visible(*more));
    ui.root().setPopupContext(&menu);
    click(dispatcher, *more);
    assert(menu.open && !menu.request.menu.empty() &&
           menu.request.menu.front().label == "Navigation");
    menu.closeSelectDropdown();
    press("welcome-add");
    auto *dialogs = visibleNode<Dialogs>(ui.root());
    assert(dialogs && dialogs->active());
    dialogs->dismiss();

    model.identities.emplace_back();
    model.servers.emplace_back().name = "direct";
    auto &network = model.networks["direct"];
    auto &log = addLog("direct");
    log.draft = "Keep this server draft";
    model.onboardingNetwork = "direct";
    model.activeBuffer = log.id;
    for (const auto state : {"Connecting", "Registering"}) {
        network.state = state;
        frame();
        assert(text(std::string(state) + " · direct") && control("onboarding-stop"));
        assert(!control("onboarding-target") && !visibleNode<TranscriptView>(ui.root()));
        auto *header = visibleNode<BufferTitleLine>(ui.root());
        assert(header);
        auto *search = areaWithTooltip(*header, searchTooltip);
        assert(search && visible(*search) && dispatcher.firstTabFocusUnder(search) == search);
    }
    network.state = "Disconnected";
    network.retrying = true;
    frame();
    assert(text("Retrying · direct"));
    press("onboarding-stop");
    assert(action("disconnect", "", "direct"));
    network.retrying = false;
    network.state = "Failed";
    network.error = "TLS certificate rejected";
    frame();
    assert(text("Failed · direct") && text("TLS certificate rejected"));
    assert(control("onboarding-edit") && !control("onboarding-stop"));
    press("onboarding-retry");
    assert(action("connect", "", "direct"));

    network.state = "Ready";
    network.nick = "ServerAccepted";
    network.error.clear();
    frame();
    assert(text("Ready · direct") && text("Connected as ServerAccepted."));
    auto *fieldArea = control("onboarding-target");
    assert(fieldArea && control("onboarding-join") && control("onboarding-dm"));
    auto *field = dynamic_cast<Input *>(fieldArea->textInputClient());
    assert(field);
    field->setValue("#first key");
    press("onboarding-join");
    assert(text("Enter one valid channel name"));
    field->setValue("#first");
    assert(!action("onboarding-join", "direct", "#first"));
    press("onboarding-join");
    assert(action("onboarding-join", "direct", "#first") && model.activeBuffer == log.id);
    assert(!model.buffers.contains("direct/#first"));
    network.firstChannel = "#first";
    frame();
    assert(text("Waiting for the server to confirm joining #first"));
    network.firstChannel.clear();
    network.firstChannelError = "Cannot join channel (+i)";
    frame();
    assert(text("Cannot join channel (+i)") && text("view the server log, then try again"));
    press("onboarding-log");
    assert(model.onboardingNetwork.empty() && action("open-server-log", "direct", ""));
    assert(visibleNode<TranscriptView>(ui.root()) && !control("onboarding-target"));
    assert(log.draft == "Keep this server draft");
    model.onboardingNetwork = "direct";
    frame();
    dispatcher.setFocus(fieldArea);
    field->setValue("Peer");
    frame();
    assert(!action("query", "direct/*server*", "Peer"));
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(action("query", "direct/*server*", "Peer") && model.onboardingNetwork.empty());

    model.servers.emplace_back().name = "account";
    model.servers.back().sojuAccount = true;
    auto &parent = model.networks["account"];
    parent.state = "Ready";
    parent.nick = "BouncerNick";
    model.onboardingNetwork = "account";
    model.activeBuffer = addLog("account").id;
    frame();
    assert(text("Soju account connected as BouncerNick.") &&
           text("does not support Soju network discovery") && !control("onboarding-target"));
    parent.caps.insert("soju.im/bouncer-networks");
    frame();
    assert(text("Discovering IRC networks") && !control("onboarding-target"));
    parent.sojuDiscoveryComplete = true;
    parent.sojuNetworks.try_emplace("remote");
    frame();
    assert(text("set to management only") && control("onboarding-soju") &&
           !control("onboarding-networks"));
    model.servers.back().sasl = "account";
    model.servers.emplace_back().name = "child";
    model.servers.back().sojuParent = "account";
    model.settings.workspace["soju-group:account"] = "collapsed";
    model.networks["child"].state = "Ready";
    model.networks["child"].nick = "ChildNick";
    frame();
    assert(control("onboarding-soju") && !control("onboarding-target"));
    press("onboarding-networks");
    press("server:child");
    assert(model.activeBuffer == "account/*server*");
    addLog("child");
    frame();
    press("server:child");
    assert(text("Connected as ChildNick.") && control("onboarding-target"));

    // A saved chat, including one whose profile was removed, is not onboarding UI.
    auto &retained = model.buffers["account/retained"];
    retained.id = "account/retained";
    retained.server = "account";
    retained.target = "retained";
    retained.kind = "query";
    retained.draft = "Retained chat draft";
    model.activeBuffer = retained.id;
    frame();
    assert(visibleNode<TranscriptView>(ui.root()) && !control("onboarding-target"));
    model.servers.clear();
    frame();
    assert(model.activeBuffer == retained.id && retained.draft == "Retained chat draft");
    assert(visibleNode<TranscriptView>(ui.root()));
    auto &saved = model.settings.workspace;
    assert(saved.contains("server_rail_width") && saved.contains("last_buffer:direct"));
    ui.execute("toggle-networks");
    assert(saved.at("native_server_rail_visible") == "false");
    saved.clear();
    ++model.preferencesResetRevision;
    frame();
    assert(saved.at("native_server_rail_visible") == "true");
    assert(!saved.contains("server_rail_width") && !saved.contains("last_buffer:direct"));
    assert(model.activeBuffer == retained.id && retained.draft == "Retained chat draft");
    assert(std::ranges::none_of(model.actions, [](const Action &a) { return a.type == "send"; }));
    dispatcher.setSceneRoot(nullptr);
}

void selectedServerAvyCheck() {
    using namespace blast;
    auto model = edgeModel();
    const auto add = [&](std::string id, std::string server, std::string target, std::string kind) {
        auto &buffer = model.buffers[id];
        buffer.id = std::move(id);
        buffer.server = std::move(server);
        buffer.target = std::move(target);
        buffer.kind = std::move(kind);
        buffer.draft = buffer.target + " draft";
    };
    for (const auto *name : {"#alpha", "#alpine", "#beta"})
        add("test/" + std::string(name), "test", name, "channel");
    for (const auto *name : {"zulu", "zumba"})
        add("test/" + std::string(name), "test", name, "query");
    add("test/9lives", "test", "9lives", "query");
    for (int i = 0; i < 30; ++i) {
        const auto name = "middle" + std::to_string(i);
        add("test/" + name, "test", name, "query");
        const auto remoteName = "middle-remote" + std::to_string(i);
        add("other/" + remoteName, "other", remoteName, "query");
    }
    add("test/*server*", "test", "*server*", "server");
    add("test/search-results", "test", "search-results", "search");
    add("other/#alpha", "other", "#alpha", "channel");
    add("other/#onlyother", "other", "#onlyother", "channel");
    ServerConfig other;
    other.name = "other";
    other.host = "other.invalid";
    model.servers.push_back(std::move(other));
    model.networks["other"].nick = "OtherMe";
    auto &originBuffer = model.buffers.at(edgeBuffers[0]);
    Message focusAnchor;
    focusAnchor.id = "avy-transcript-focus-anchor";
    focusAnchor.nick = "Peer";
    focusAnchor.text = "Retain native transcript keyboard focus when sidebar rows change.";
    focusAnchor.time = "2026-11-07T12:34:56Z";
    originBuffer.messages.push_back(std::move(focusAnchor));
    ++originBuffer.messagesRevision;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    const auto frame = [&] {
        ui.update(1600, 900, 1);
        ui.root().layout(renderer);
    };
    const auto prefix = [&](std::uint32_t finalKey) {
        nativeKey(ui, dispatcher, 'x', KeyMod::Ctrl);
        nativeKey(ui, dispatcher, finalKey, 0, finalKey);
        frame();
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input));
    auto *searchArea = areaWithKey(ui.root(), "sidebar-search");
    auto *search = searchArea ? dynamic_cast<Input *>(searchArea->textInputClient()) : nullptr;
    assert(search);
    Sidebar *sidebar = nullptr;
    for (auto *node = searchArea->parent(); node; node = node->parent())
        if (auto *candidate = dynamic_cast<Sidebar *>(node))
            sidebar = candidate;
    assert(sidebar);
    auto state = input->editingState();
    state.current.cursorPos = 2;
    state.current.selectionAnchor = 1;
    input->restoreEditingState(state);
    state = input->editingState();
    dispatcher.setFocus(input->inputArea());
    assert(model.settings.bindings.at("jump-channel") == "C-x j");
    assert(model.settings.bindings.at("switch-buffer") == "C-x b");
    prefix('j');
    auto *jump = areaWithKey(ui.root(), "channel-jump");
    assert(jump && visible(*jump) && dispatcher.focusedArea() == jump);
    assert(!jump->textInputClient());
    const auto hint = [&](std::string_view id) -> Label * {
        for (const auto &row : sidebar->hintRects())
            if (row.buffer == id)
                return paintedHintAt(*jump, row);
        return nullptr;
    };
    auto *alpha = hint("test/#alpha");
    auto *alpine = hint("test/#alpine");
    auto *beta = hint("test/#beta");
    assert(alpha && alpine && beta && visible(*alpha) && visible(*alpine) && visible(*beta));
    const auto alphaKeys = alpha->text(), alpineKeys = alpine->text();
    assert(alphaKeys == "aa" && alpineKeys == "as" && beta->text() == "b");
    assert(!hint("test/*server*") && !hint("test/search-results") && !hint("other/#alpha"));
    assert(input->editingStateMatches(state) && model.activeBuffer == edgeBuffers[0]);
    // Unsupported keys must not fall through to the native composer.
    for (const bool pressed : {true, false})
        assert(ui.handleKey({.sym = XKB_KEY_exclam, .utf32 = '!', .pressed = pressed}));
    frame();
    assert(!visible(*jump) && dispatcher.focusedArea() == input->inputArea());
    assert(input->editingStateMatches(state));
    prefix('j');
    nativeKey(ui, dispatcher, 'x', 0, 'x'); // No candidate has this initial.
    frame();
    assert(!visible(*jump) && input->editingStateMatches(state));
    prefix('j');
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(!visible(*jump) && dispatcher.focusedArea() == input->inputArea());
    assert(input->editingStateMatches(state));

    model.settings.bindings["jump-channel"] = "C-x q";
    prefix('j');
    assert(!visible(*jump) && input->editingStateMatches(state));
    prefix('q');
    assert(visible(*jump));
    nativeKey(ui, dispatcher, 'a', 0, 'a');
    frame();
    alpha = hint("test/#alpha");
    alpine = hint("test/#alpine");
    assert(alpha && alpine && visible(*alpha) && visible(*alpine));
    assert(alpha->text() == "a" && alpine->text() == "s");
    assert(model.activeBuffer == edgeBuffers[0] && !hint("test/#beta"));
    nativeKey(ui, dispatcher, XKB_KEY_BackSpace);
    frame();
    assert(hint("test/#alpha")->text() == alphaKeys && hint("test/#beta")->text() == "b");
    for (const auto key : alpineKeys)
        nativeKey(ui, dispatcher, key, 0, key);
    frame();
    assert(!visible(*jump) && model.activeBuffer == "test/#alpine");
    auto *alpineInput = inputWithText(ui.root(), "#alpine draft");
    assert(alpineInput && visible(*alpineInput) &&
           dispatcher.focusedArea() == alpineInput->inputArea());
    assert(input->editingStateMatches(state));
    prefix('q');
    auto *numericHint = hint("test/9lives");
    assert(numericHint && numericHint->text() == "9");
    nativeKey(ui, dispatcher, XKB_KEY_KP_9, 0, '9');
    frame();
    assert(!visible(*jump) && model.activeBuffer == "test/9lives");
    auto *numericInput = inputWithText(ui.root(), "9lives draft");
    assert(numericInput && visible(*numericInput) &&
           dispatcher.focusedArea() == numericInput->inputArea());
    assert(input->editingStateMatches(state));

    // The global picker remains independent of the selected-network jump scope.
    prefix('b');
    auto *picker = dispatcher.focusedArea()
                       ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                       : nullptr;
    assert(picker && picker != input && picker != alpineInput && visible(*picker));
    TextInputEdit pickerEdit{};
    pickerEdit.commitText = "onlyother";
    pickerEdit.hasCommitText = true;
    static_cast<TextInputClient &>(*picker).textInputApplyEdit(pickerEdit);
    assert(picker->value() == "onlyother");
    frame();
    nativeKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(model.activeBuffer == "other/#onlyother");
    prefix('q');
    assert(visible(*jump) && hint("other/#alpha") && hint("other/#onlyother"));
    assert(!hint("test/#alpha") && !hint("test/first"));
    nativeKey(ui, dispatcher, 'a', 0, 'a');
    frame();
    assert(model.activeBuffer == "other/#alpha" && !visible(*jump));

    ui.execute("buffer:" + std::string(edgeBuffers[0]));
    frame();
    ScrollView *scroll = nullptr;
    auto *firstRow = areaWithKey(*sidebar, std::string("buffer:") + edgeBuffers[0]);
    assert(firstRow);
    for (auto *node = firstRow->parent(); node; node = node->parent())
        if (auto *candidate = dynamic_cast<ScrollView *>(node))
            scroll = candidate;
    assert(scroll);
    Button *dms = nullptr;
    for (const auto &child : search->parent()->children())
        if (auto *button = dynamic_cast<Button *>(child.get());
            button && button->label()->text() == "DMs")
            dms = button;
    assert(dms);
    auto *unreadFilter = areaWithKey(*sidebar, "sidebar-filter:unread");
    assert(unreadFilter && visible(*unreadFilter));
    model.buffers.at("test/middle0").unread = 1;
    click(dispatcher, *unreadFilter);
    frame();
    assert(visible(*areaWithKey(*sidebar, "buffer:test/middle0")));
    assert(!visible(*areaWithKey(*sidebar, "buffer:test/middle1")));
    TranscriptView *transcript = nullptr;
    for (const auto &child : paneFor(*input)->children())
        if (auto *view = dynamic_cast<TranscriptView *>(child.get()))
            transcript = view;
    assert(transcript && visible(*transcript));
    const auto keyboardArea = [&](auto &&self, Node &node) -> InputArea * {
        if (auto *area = dynamic_cast<InputArea *>(&node);
            area && visible(*area) && area->tabFocusKey().starts_with("transcript:") &&
            area->tabFocusKey().ends_with(":keyboard"))
            return area;
        for (const auto &child : node.children())
            if (auto *area = self(self, *child))
                return area;
        return nullptr;
    };
    auto *transcriptKeyboard = keyboardArea(keyboardArea, *transcript);
    assert(transcriptKeyboard);
    dispatcher.setFocus(transcriptKeyboard);
    prefix('q');
    assert(visible(*jump));
    model.buffers.at("test/middle0").unread = 0;
    model.buffers.at("test/middle1").unread = 1;
    model.buffers.at("test/middle2").unread = 2;
    frame();
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(!visible(*jump) && dispatcher.focusedArea() == transcriptKeyboard);
    assert(visible(*transcriptKeyboard));
    assert(!visible(*areaWithKey(*sidebar, "buffer:test/middle0")));
    assert(visible(*areaWithKey(*sidebar, "buffer:test/middle1")));
    assert(visible(*areaWithKey(*sidebar, "buffer:test/middle2")));
    assert(model.activeBuffer == edgeBuffers[0] && input->editingStateMatches(state));
    model.buffers.at("test/middle1").unread = 0;
    model.buffers.at("test/middle2").unread = 0;
    click(dispatcher, *dms);
    search->setValue("middle");
    frame();
    assert(!visible(*areaWithKey(*sidebar, "buffer:test/#alpha")));
    scroll->setScrollOffset(160);
    frame();
    const float savedOffset = scroll->scrollOffset();
    assert(savedOffset > 0);
    dispatcher.setFocus(searchArea);
    std::uint32_t pointerSerial = 10000;
    const auto nativeMotion = [&](const std::array<float, 2> &point, bool touch) {
        ui.handlePointerMotion(point[0], point[1], touch);
        dispatcher.pointerMotion(point[0], point[1], ++pointerSerial);
    };
    const auto nativeButton = [&](const std::array<float, 2> &point, bool pressed, bool touch) {
        ++pointerSerial;
        if (pressed)
            ui.beginPointerInteraction(point[0], point[1]);
        if (ui.handlePointerButton(BTN_LEFT, pressed, point[0], point[1], touch))
            return true;
        assert(dispatcher.pointerButton(point[0], point[1], BTN_LEFT, pressed, pointerSerial,
                                        pointerSerial * 10, touch));
        return false;
    };
    // A competing touch must not interfere with dismissal of the held native mouse source.
    dispatcher.setFocus(nullptr);
    prefix('q');
    assert(visible(*jump) && dispatcher.focusedArea() == jump);
    const auto heldPoint = pointerPoint(*headerTool(*input, "More conversation actions"));
    nativeMotion(heldPoint, false);
    assert(!nativeButton(heldPoint, true, false));
    nativeButton(heldPoint, true, true);
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    assert(!visible(*jump) && !dispatcher.focusedArea() && !dispatcher.pointerCaptured());
    assert(nativeButton(heldPoint, false, false));
    assert(nativeButton(heldPoint, false, true));
    frame();
    assert(!menu.open && !dispatcher.focusedArea() && scroll->scrollOffset() == savedOffset);
    assert(model.activeBuffer == edgeBuffers[0] && input->editingStateMatches(state));

    dispatcher.setFocus(searchArea);
    prefix('q');
    const auto touchPoint = pointerPoint(*sidebar);
    nativeMotion(touchPoint, true);
    assert(!nativeButton(touchPoint, true, true));
    const float beforeDrag = scroll->scrollOffset();
    auto dragPoint = touchPoint;
    dragPoint[1] -= 4;
    nativeMotion(dragPoint, true);
    frame();
    assert(visible(*jump) && scroll->scrollOffset() == beforeDrag);
    dragPoint[1] = touchPoint[1] - 48;
    nativeMotion(dragPoint, true);
    frame();
    assert(visible(*jump) && scroll->scrollOffset() > beforeDrag);
    assert(nativeButton(dragPoint, false, true));
    frame();
    assert(visible(*jump) && dispatcher.focusedArea() == jump && !dispatcher.pointerCaptured());
    // The next stationary native touch is a tap, not the preceding drag's release.
    nativeMotion(touchPoint, true);
    assert(!nativeButton(touchPoint, true, true));
    assert(!nativeButton(touchPoint, false, true));
    assert(!visible(*jump) && dispatcher.focusedArea() == searchArea);
    frame();
    assert(scroll->scrollOffset() == savedOffset && search->value() == "middle");
    assert(model.activeBuffer == edgeBuffers[0] && input->editingStateMatches(state));
    for (const bool controlCancel : {false, true}) {
        prefix('q');
        assert(visible(*jump) && !hint("test/zulu") && !hint("test/zumba"));
        assert(search->value() == "middle");
        if (!controlCancel) {
            for (std::size_t page = 0; page < model.buffers.size() && !hint("test/zumba"); ++page) {
                nativeKey(ui, dispatcher, XKB_KEY_Page_Down);
                frame();
            }
            auto *zulu = hint("test/zulu");
            auto *zumba = hint("test/zumba");
            assert(zulu && zumba && zulu->text() == "za" && zumba->text() == "zs");
            nativeKey(ui, dispatcher, XKB_KEY_Page_Down);
            frame();
            const float bottom = scroll->scrollOffset();
            assert(bottom == scroll->maxScrollOffset());
            // The clamped Down must not cancel the following Up before layout.
            nativeKey(ui, dispatcher, XKB_KEY_Down);
            nativeKey(ui, dispatcher, XKB_KEY_Up);
            frame();
            assert(scroll->scrollOffset() < bottom && input->editingStateMatches(state));
            const float pagedOffset = scroll->scrollOffset();
            assert(pagedOffset > savedOffset && input->editingStateMatches(state));
            nativeKey(ui, dispatcher, XKB_KEY_Page_Up);
            frame();
            assert(scroll->scrollOffset() < pagedOffset);
        }
        nativeKey(ui, dispatcher, 'z', 0, 'z');
        frame();
        auto *zulu = hint("test/zulu");
        auto *zumba = hint("test/zumba");
        assert(zulu && zumba && zulu->text() == "a" && zumba->text() == "s");
        assert(scroll->scrollOffset() == 0);
        assert(!visible(*areaWithKey(*sidebar, "buffer:test/middle0")));
        if (controlCancel)
            nativeKey(ui, dispatcher, 'g', KeyMod::Ctrl);
        else
            nativeKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
        assert(!visible(*jump) && dispatcher.focusedArea() == searchArea);
        assert(search->value() == "middle" && scroll->scrollOffset() == savedOffset);
        assert(!visible(*areaWithKey(*sidebar, "buffer:test/#alpha")));
        assert(visible(*areaWithKey(*sidebar, "buffer:test/middle0")));
        assert(model.activeBuffer == edgeBuffers[0] && input->editingStateMatches(state));
    }
    // Later paging must win over a prefix reset queued before the same layout.
    prefix('q');
    nativeKey(ui, dispatcher, 'm', 0, 'm');
    nativeKey(ui, dispatcher, XKB_KEY_Page_Down);
    frame();
    assert(visible(*jump) && scroll->scrollOffset() > 0);
    assert(search->value() == "middle" && input->editingStateMatches(state));
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    // A second jump before layout must retain the original cancellation offset.
    nativeKey(ui, dispatcher, 'x', KeyMod::Ctrl);
    nativeKey(ui, dispatcher, 'q', 0, 'q');
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(dispatcher.focusedArea() == searchArea && scroll->scrollOffset() == savedOffset);

    // Entering and cancelling before layout must discard an older row-focus reveal.
    auto *offscreenRow = areaWithKey(*sidebar, "buffer:test/middle0");
    assert(offscreenRow && visible(*offscreenRow));
    dispatcher.setFocus(offscreenRow);
    assert(scroll->scrollOffset() == savedOffset);
    nativeKey(ui, dispatcher, 'x', KeyMod::Ctrl);
    nativeKey(ui, dispatcher, 'q', 0, 'q');
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(!visible(*jump) && dispatcher.focusedArea() == offscreenRow);
    assert(scroll->scrollOffset() == savedOffset && search->value() == "middle");
    assert(input->editingStateMatches(state));
    dispatcher.setFocus(searchArea);
    // A stale short-list layout must not acknowledge cancellation before normal sync.
    constexpr std::array<std::string_view, 2> shortlist{"test/zulu", "test/zumba"};
    sidebar->setHintCandidates(shortlist);
    frame();
    assert(scroll->scrollOffset() == 0 && !visible(*jump));
    sidebar->clearHintCandidates(false);
    sidebar->finishHintFocusRestore();
    ui.root().layout(renderer);
    frame();
    assert(scroll->scrollOffset() == savedOffset && search->value() == "middle");
    assert(!visible(*areaWithKey(*sidebar, "buffer:test/#alpha")));

    // A later native search edit supersedes cancellation's queued offset.
    prefix('q');
    nativeKey(ui, dispatcher, 'm', 0, 'm');
    nativeKey(ui, dispatcher, XKB_KEY_Page_Down);
    frame();
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    search->selectAll();
    TextInputEdit filterEdit{};
    filterEdit.commitText = "m";
    filterEdit.hasCommitText = true;
    static_cast<TextInputClient &>(*search).textInputApplyEdit(filterEdit);
    frame();
    assert(search->value() == "m" && scroll->maxScrollOffset() > savedOffset);
    assert(scroll->scrollOffset() == 0 && input->editingStateMatches(state));
    search->selectAll();
    filterEdit.commitText = "middle";
    static_cast<TextInputClient &>(*search).textInputApplyEdit(filterEdit);
    frame();
    scroll->setScrollOffset(savedOffset);
    frame();

    // A later real row focus must reveal that row instead of applying old scroll.
    prefix('q');
    nativeKey(ui, dispatcher, 'm', 0, 'm');
    nativeKey(ui, dispatcher, XKB_KEY_Page_Down);
    frame();
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    auto *revealRow = areaWithKey(*sidebar, "buffer:test/middle9");
    assert(revealRow && visible(*revealRow));
    std::array<float, 4> rowBounds{}, viewBounds{};
    Node::transformedBounds(revealRow, rowBounds[0], rowBounds[1], rowBounds[2], rowBounds[3]);
    Node::transformedBounds(scroll, viewBounds[0], viewBounds[1], viewBounds[2], viewBounds[3]);
    assert(rowBounds[3] > viewBounds[3]);
    dispatcher.setFocus(revealRow);
    frame();
    Node::transformedBounds(revealRow, rowBounds[0], rowBounds[1], rowBounds[2], rowBounds[3]);
    assert(dispatcher.focusedArea() == revealRow && scroll->scrollOffset() != savedOffset);
    assert(rowBounds[1] + .5f >= viewBounds[1] && rowBounds[3] <= viewBounds[3] + .5f);
    assert(search->value() == "middle" && input->editingStateMatches(state));
    dispatcher.setFocus(searchArea);
    scroll->setScrollOffset(savedOffset);
    frame();

    // A cancelled network's pending offset must never scroll the next network.
    prefix('q');
    nativeKey(ui, dispatcher, 'm', 0, 'm');
    nativeKey(ui, dispatcher, XKB_KEY_Page_Down);
    frame();
    assert(scroll->scrollOffset() > 0);
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    auto *otherRail = areaWithKey(ui.root(), "server:other");
    auto *testRail = areaWithKey(ui.root(), "server:test");
    assert(otherRail && testRail && visible(*otherRail) && visible(*testRail));
    click(dispatcher, *otherRail);
    frame();
    assert(model.activeBuffer == "other/#alpha");
    assert(scroll->maxScrollOffset() > savedOffset && scroll->scrollOffset() == 0);
    assert(visible(*areaWithKey(*sidebar, "buffer:other/middle-remote0")));
    assert(search->value() == "middle" && input->editingStateMatches(state));
    click(dispatcher, *testRail);
    frame();
    assert(model.activeBuffer == edgeBuffers[0]);
    scroll->setScrollOffset(savedOffset);
    frame();
    dispatcher.setFocus(searchArea);
    prefix('q');
    nativeKey(ui, dispatcher, 'z', 0, 'z');
    frame();
    nativeKey(ui, dispatcher, 's', 0, 's');
    frame();
    assert(model.activeBuffer == "test/zumba" && !visible(*jump));
    assert(search->value() == "middle");
    auto *committed = areaWithKey(*sidebar, "buffer:test/zumba");
    auto *zumbaInput = inputWithText(ui.root(), "zumba draft");
    assert(committed && visible(*committed) && zumbaInput && visible(*zumbaInput));
    assert(dispatcher.focusedArea() == zumbaInput->inputArea());

    ui.execute("buffer:" + std::string(edgeBuffers[0]));
    frame();
    auto *header = headerFor(*input);
    auto *title = visibleLabelContaining(*header, "first");
    assert(visible(*header) && title);
    ui.execute("toggle-navigation");
    frame();
    assert(visibleCount<Sidebar>(ui.root()) == 1 && sidebar->width() == 56);
    assert(visible(*title) && visible(*headerTool(*input, "Search conversation")) &&
           visible(*headerTool(*input, "More conversation actions")));
    dispatcher.setFocus(input->inputArea());
    const auto point = pointerPoint(*title);
    dispatcher.pointerButton(point[0], point[1], BTN_LEFT, true, 500, 5000, false);
    dispatcher.pointerButton(point[0], point[1], BTN_LEFT, false, 501, 5010, false);
    frame();
    assert(!menu.open && model.activeBuffer == edgeBuffers[0]);
    assert(dispatcher.focusedArea() == input->inputArea() && input->editingStateMatches(state));
    ui.execute("toggle-navigation");
    frame();
    assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
    assert(visibleCount<Sidebar>(ui.root()) == 0 && visible(*title));
    const auto hiddenReadMarker = model.buffers.at(edgeBuffers[0]).readMarker;
    for (const bool controlCancel : {false, true}) {
        prefix('q');
        assert(visible(*jump) && sidebar->width() == 56 && visible(*sidebar));
        assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
        if (controlCancel)
            nativeKey(ui, dispatcher, 'g', KeyMod::Ctrl);
        else
            nativeKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
        assert(!visible(*jump) && !visible(*sidebar));
        assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
        assert(model.activeBuffer == edgeBuffers[0] && input->editingStateMatches(state));
        assert(dispatcher.focusedArea() == input->inputArea());
        assert(model.buffers.at(edgeBuffers[0]).readMarker == hiddenReadMarker);
    }
    prefix('q');
    auto *hiddenChoice = hint("test/#alpha");
    assert(hiddenChoice && visible(*hiddenChoice));
    const auto hiddenKeys = hiddenChoice->text();
    for (const auto key : hiddenKeys) {
        nativeKey(ui, dispatcher, key, 0, key);
        frame();
    }
    assert(model.activeBuffer == "test/#alpha" && !visible(*jump) && !visible(*sidebar));
    assert(model.settings.workspace.at("native_navigation_mode") == "hidden");
    assert(input->editingStateMatches(state));
    assert(visibleCount<TranscriptView>(ui.root()) == 1);
    assert(model.settings.workspace.at("visible_buffers") == "test/#alpha");
    auto *chosenTranscript = visibleNode<TranscriptView>(ui.root());
    assert(chosenTranscript);
    auto *chosenInput = inputWithText(*chosenTranscript->parent(), "#alpha draft");
    assert(chosenInput && visible(*chosenInput));
    assert(dispatcher.focusedArea() == chosenInput->inputArea());
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void renameFixtureBuffer(blast::Model &model, const std::string &from, const std::string &to) {
    auto buffer = model.buffers.extract(from);
    assert(!buffer.empty() && model.bufferRenamed);
    buffer.key() = to;
    buffer.mapped().id = to;
    buffer.mapped().target = to.substr(to.find('/') + 1);
    model.buffers.insert(std::move(buffer));
    model.bufferRenamed(from, to);
}
void sidebarActivityPinsCheck() {
    using namespace blast;
    Model model;
    constexpr std::array ids{"one/#alpha", "one/person", "one/#beta", "one/visitor"};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        auto &buffer = model.buffers[ids[i]];
        buffer.id = ids[i];
        buffer.server = "one";
        buffer.target = std::string(ids[i]).substr(4);
        buffer.kind = i % 2 == 0 ? "channel" : "query";
        buffer.lastChatTimestamp = 400 - i * 100;
        buffer.lastChatSequence = i + 1;
    }
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    std::vector<std::string> commands;
    Sidebar sidebar(model, [&](std::string command) { commands.push_back(std::move(command)); });
    sidebar.setPopupContext(&menu);
    dispatcher.setSceneRoot(&sidebar);
    const auto frame = [&] {
        sidebar.setSize(320, 900);
        sidebar.sync("one", ids[0], 320, 900, 1, SidebarMode::Expanded);
        sidebar.layout(renderer);
    };
    frame();
    std::array<InputArea *, 4> rows{};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        rows[i] = areaWithKey(sidebar, "buffer:" + std::string(ids[i]));
        assert(rows[i] && visible(*rows[i]));
    }
    const auto order = [&](std::array<int, 4> expected) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            assert(areaWithKey(sidebar, "buffer:" + std::string(ids[i])) == rows[i]);
            assert(visible(*rows[i]));
        }
        for (std::size_t i = 1; i < expected.size(); ++i)
            assert(pointerPoint(*rows[expected[i - 1]])[1] < pointerPoint(*rows[expected[i]])[1]);
    };
    order({0, 1, 2, 3}); // Channels and queries share one activity order.
    dispatcher.setFocus(rows[1]);
    const auto oldPoint = pointerPoint(*rows[3]);
    model.buffers.at(ids[3]).lastChatTimestamp = 500;
    frame();
    order({3, 0, 1, 2});
    assert(pointerPoint(*rows[3])[1] < oldPoint[1]);
    assert(dispatcher.focusedArea() == rows[1]);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        click(dispatcher, *rows[i]);
        assert(commands.back() == "buffer:" + std::string(ids[i]));
    }

    // Backfill, typing and presence update presentation, not chat activity metadata.
    auto &quiet = model.buffers.at(ids[2]);
    Message history;
    history.id = "newer-history-only";
    history.time = "2099-01-01T00:00:00Z";
    history.timestamp = 4070908800;
    history.history = true;
    quiet.messages.push_back(history);
    ++quiet.messagesRevision;
    frame();
    order({3, 0, 1, 2});
    quiet.typing["Peer"] = model.now + 30;
    frame();
    order({3, 0, 1, 2});
    Message presence = history;
    presence.id = "newer-presence-only";
    presence.history = false;
    presence.presence = true;
    presence.activity = ActivityKind::Join;
    quiet.messages.push_back(std::move(presence));
    ++quiet.messagesRevision;
    ++quiet.participationRevision;
    quiet.nicks.push_back({"Peer", {}, {}});
    frame();
    order({3, 0, 1, 2});

    // A held popup belongs to its full ID, even when another row takes its old slot.
    click(dispatcher, *rows[2], BTN_RIGHT);
    assert(menu.open);
    model.buffers.at(ids[2]).lastChatTimestamp = 600;
    frame();
    order({2, 3, 0, 1});
    assert(menu.open);
    menu.select("Pin chat");
    assert(model.actions.back().type == "pin_buffer" && model.actions.back().buffer == ids[2] &&
           model.actions.back().text == "on");
    model.settings.pinnedBuffers = {ids[2]};
    frame();
    order({2, 3, 0, 1});
    click(dispatcher, *rows[1], BTN_RIGHT);
    menu.select("Pin chat");
    assert(model.actions.back().type == "pin_buffer" && model.actions.back().buffer == ids[1] &&
           model.actions.back().text == "on");
    model.settings.pinnedBuffers.insert(model.settings.pinnedBuffers.begin(), ids[1]);
    frame();
    order({1, 2, 3, 0}); // Newest pin first, not newest message first.
    model.buffers.at(ids[0]).lastChatTimestamp = 900;
    model.buffers.at(ids[2]).lastChatTimestamp = 1000;
    frame();
    order({1, 2, 0, 3});
    click(dispatcher, *rows[1], BTN_RIGHT);
    model.buffers.at(ids[3]).lastChatTimestamp = 1100;
    frame();
    order({1, 2, 3, 0});
    menu.select("Unpin chat");
    assert(model.actions.back().type == "pin_buffer" && model.actions.back().buffer == ids[1] &&
           model.actions.back().text == "off");
    model.settings.pinnedBuffers.erase(model.settings.pinnedBuffers.begin());
    frame();
    order({2, 3, 0, 1}); // Unpin rejoins its actual activity position.
    click(dispatcher, *rows[1]);
    assert(commands.back() == "buffer:" + std::string(ids[1]));

    // Live relationship changes reorder the native rows, not just their menu actions.
    model.settings.friends = {"PERSON"};
    frame();
    order({2, 1, 3, 0});
    auto *friends = visibleLabelContaining(sidebar, "Friends");
    assert(friends && pointerPoint(*rows[2])[1] < pointerPoint(*friends)[1] &&
           pointerPoint(*friends)[1] < pointerPoint(*rows[1])[1]);
    model.settings.pinnedBuffers = {ids[1], ids[2]};
    frame();
    order({1, 2, 3, 0});
    assert(!visibleLabelContaining(sidebar, "Friends")); // A pinned friend has no second row.
    const auto countRows = [&](auto &&self, Node &node, std::string_view key) -> int {
        int count = 0;
        if (auto *area = dynamic_cast<InputArea *>(&node);
            area && visible(*area) && area->tabFocusKey() == key)
            ++count;
        for (const auto &child : node.children())
            count += self(self, *child, key);
        return count;
    };
    assert(countRows(countRows, sidebar, "buffer:" + std::string(ids[1])) == 1);
    model.settings.friends.insert("VISITOR");
    frame();
    order({1, 2, 3, 0});
    friends = visibleLabelContaining(sidebar, "Friends");
    assert(friends && pointerPoint(*rows[2])[1] < pointerPoint(*friends)[1] &&
           pointerPoint(*friends)[1] < pointerPoint(*rows[3])[1]);

    model.settings.pinnedBuffers = {ids[2]};
    model.settings.friends = {"pal{"};
    model.buffers.at(ids[1]).target = "Pal[";
    model.networks["one"].caseMapping = "rfc1459";
    frame();
    order({2, 1, 3, 0});
    model.networks["one"].caseMapping = "ascii";
    frame();
    order({2, 3, 0, 1});
    assert(!visibleLabelContaining(sidebar, "Friends"));
    model.networks["one"].caseMapping = "rfc1459";
    frame();
    order({2, 1, 3, 0});
    model.buffers.at(ids[1]).target = "Stranger";
    frame();
    order({2, 3, 0, 1}); // Same buffer ID, renamed query target is no longer a friend.
    model.settings.friends = {"Stranger", "visitor"};
    frame();
    order({2, 3, 1, 0}); // Friends retain their activity comparator within the partition.

    auto *search = inputWithText(sidebar, "");
    assert(search);
    search->setValue("Stranger");
    frame();
    assert(visible(*rows[0]) && visible(*rows[1]));
    assert(!visible(*rows[2]) && !visible(*rows[3])); // Neither pins nor friends bypass search.
    assert(pointerPoint(*rows[0])[1] < pointerPoint(*rows[1])[1]);
    assert(countRows(countRows, sidebar, "buffer:" + std::string(ids[0])) == 1);
    search->setValue("");
    auto *dms = areaWithKey(sidebar, "sidebar-filter:dms");
    assert(dms && visible(*dms));
    click(dispatcher, *dms);
    frame();
    assert(visible(*rows[0]) && !visible(*rows[2]));
    assert(pointerPoint(*rows[0])[1] < pointerPoint(*rows[3])[1] &&
           pointerPoint(*rows[3])[1] < pointerPoint(*rows[1])[1]);
    assert(countRows(countRows, sidebar, "buffer:" + std::string(ids[0])) == 1);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void sidebarPreferencesCheck() {
    using namespace blast;
    Model model;
    model.servers = {ServerConfig{.name = "one"}, ServerConfig{.name = "two"}};
    const auto add = [&](const char *id, const char *server, const char *target) -> Buffer & {
        auto &buffer = model.buffers[id];
        buffer.id = id;
        buffer.server = server;
        buffer.target = target;
        return buffer;
    };
    auto &active = add("one/#active", "one", "#active");
    auto &muted = add("one/#same", "one", "#same");
    auto &other = add("two/#same", "two", "#same");
    muted.muted = other.muted = true;
    muted.unread = other.unread = 1;
    auto &preferences = model.settings.sidebar;
    preferences.hideMuted.insert("one");
    preferences.categories = {{"shared", "Shared"}, {"empty", "Empty"}};
    preferences.membership = {{muted.id, "shared"}, {other.id, "shared"}};
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Sidebar sidebar(model, [](std::string) {});
    sidebar.setPopupContext(&menu);
    dispatcher.setSceneRoot(&sidebar);
    const auto frame = [&](std::string_view focus) {
        sidebar.setSize(320, 600);
        sidebar.sync("one", focus, 320, 600, 1, SidebarMode::Expanded);
        sidebar.layout(renderer);
    };
    frame(active.id);
    auto *one = areaWithKey(sidebar, "buffer:" + muted.id);
    auto *two = areaWithKey(sidebar, "buffer:" + other.id);
    auto *group = areaWithKey(sidebar, "sidebar-category:shared");
    auto *empty = areaWithKey(sidebar, "sidebar-category:empty");
    assert(one && two && group && empty && !visible(*one) && visible(*two));
    assert(pointerPoint(*group)[1] < pointerPoint(*two)[1] &&
           pointerPoint(*two)[1] < pointerPoint(*empty)[1]);
    frame(muted.id);
    assert(visible(*one)); // Opening a hidden conversation keeps its row visible.
    frame(active.id);
    assert(!visible(*one));
    model.settings.pinnedBuffers = {muted.id};
    frame(active.id);
    assert(visible(*one));
    model.settings.pinnedBuffers.clear();
    muted.messages.push_back(Message{.id = "highlight", .mention = true});
    frame(active.id);
    assert(visible(*one));
    muted.readMarker = "local:highlight";
    muted.unread = 0;
    frame(active.id);
    assert(!visible(*one));
    click(dispatcher, *group);
    assert(model.actions.back().type == "sidebar-category-fold" &&
           model.actions.back().buffer == "shared");
    preferences.categories[0].collapsed = true;
    frame(active.id);
    assert(visible(*group) && !visible(*two));
    dispatcher.setFocus(empty);
    dispatcher.keyEvent(XKB_KEY_Up, 0, KeyMod::Alt | KeyMod::Shift, true);
    assert(model.actions.back().type == "sidebar-category-move" &&
           model.actions.back().buffer == "empty" && model.actions.back().text == "shared");

    preferences.categories[0].collapsed = false;
    preferences.hideMuted.clear();
    preferences.manualOrder = true;
    preferences.conversations = {other.id, muted.id, active.id};
    muted.lastChatTimestamp = 100;
    frame(active.id);
    assert(pointerPoint(*two)[1] < pointerPoint(*one)[1]);
    click(dispatcher, *one, BTN_RIGHT);
    menu.select("Move up (Alt+Shift+↑)");
    assert(model.actions.back().type == "sidebar-move-chat" &&
           model.actions.back().buffer == muted.id && model.actions.back().text == other.id);
    const auto drag = [&](const Node &source, const Node &target) {
        pointerButton(dispatcher, pointerPoint(source), BTN_LEFT, true);
        auto end = pointerPoint(target);
        end[1] += 3;
        dispatcher.pointerMotion(end[0], end[1], 0);
        pointerButton(dispatcher, end, BTN_LEFT, false);
    };
    drag(*two, *one);
    assert(model.actions.back().type == "sidebar-move-chat" &&
           model.actions.back().buffer == other.id && model.actions.back().text == muted.id &&
           model.actions.back().extra == "after");
    dispatcher.setFocus(nullptr);

    ServerRail rail(model, [](std::string) {}, {});
    rail.setPopupContext(&menu);
    dispatcher.setSceneRoot(&rail);
    rail.setSize(64, 500);
    preferences.networks = {"two", "one"};
    rail.sync("one", 64, 500, 1);
    rail.layout(renderer);
    auto *first = areaWithKey(rail, "server:two"), *second = areaWithKey(rail, "server:one");
    assert(first && second && pointerPoint(*first)[1] < pointerPoint(*second)[1]);
    drag(*first, *second);
    assert(model.actions.back().type == "sidebar-move-network" &&
           model.actions.back().buffer == "two" && model.actions.back().text == "one" &&
           model.actions.back().extra == "after");
    dispatcher.setFocus(second);
    dispatcher.keyEvent(XKB_KEY_Up, 0, KeyMod::Alt | KeyMod::Shift, true);
    assert(model.actions.back().type == "sidebar-move-network" &&
           model.actions.back().buffer == "one" && model.actions.back().text == "two");
    preferences.manualOrder = false;
    rail.sync("one", 64, 500, 1);
    rail.layout(renderer);
    assert(pointerPoint(*second)[1] < pointerPoint(*first)[1]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void activityReorderAvySourceIdentityCheck() {
    using namespace blast;
    auto model = edgeModel();
    for (std::size_t i = 0; i < edgeBuffers.size(); ++i) {
        auto &buffer = model.buffers.at(edgeBuffers[i]);
        buffer.lastChatTimestamp = 400 - i * 100;
        Message message;
        message.id = "same-raw-message-id";
        message.nick = "Peer" + std::to_string(i);
        message.text = "Distinct source with a repeated raw message ID";
        message.time = "2026-11-07T12:34:56Z";
        buffer.messages.push_back(std::move(message));
        ++buffer.messagesRevision;
    }
    model.networks["test"].caps = {"message-tags"};
    model.networks["test"].state = "Ready";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    const auto frame = [&] {
        ui.update(1600, 900, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input));
    auto state = input->editingState();
    state.current.cursorPos = 2;
    state.current.selectionAnchor = 1;
    input->restoreEditingState(state);
    state = input->editingState();
    dispatcher.setFocus(input->inputArea());
    nativeKey(ui, dispatcher, 'p', KeyMod::Ctrl);
    frame();
    auto *transcript = visibleNode<TranscriptView>(*paneFor(*input));
    assert(transcript);
    const auto selected = transcript->selectedMessage();
    auto *messageFocus = dispatcher.focusedArea();
    assert(selected && selected->buffer == edgeBuffers[0] && selected->nick == "Peer0");
    auto *originRow = areaWithKey(ui.root(), "buffer:" + std::string(edgeBuffers[0]));
    auto *destinationRow = areaWithKey(ui.root(), "buffer:" + std::string(edgeBuffers[3]));
    assert(originRow && destinationRow);
    assert(pointerPoint(*originRow)[1] < pointerPoint(*destinationRow)[1]);
    model.buffers.at(edgeBuffers[3]).lastChatTimestamp = 500;
    frame();
    assert(areaWithKey(ui.root(), "buffer:" + std::string(edgeBuffers[0])) == originRow);
    assert(areaWithKey(ui.root(), "buffer:" + std::string(edgeBuffers[3])) == destinationRow);
    assert(pointerPoint(*destinationRow)[1] < pointerPoint(*originRow)[1]);
    assert(dispatcher.focusedArea() == messageFocus && input->editingStateMatches(state));
    const auto resolved = transcript->resolveMessage(*selected);
    assert(resolved && resolved->buffer == edgeBuffers[0] && resolved->nick == "Peer0" &&
           resolved->identity == selected->identity);
    assert(transcript->reactToMessage(*selected, "👍"));
    assert(model.actions.back().type == "react" && model.actions.back().buffer == edgeBuffers[0] &&
           model.actions.back().extra == "same-raw-message-id");

    nativeKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    ui.execute("jump-channel");
    frame();
    auto *jump = areaWithKey(ui.root(), "channel-jump");
    auto *search = areaWithKey(ui.root(), "sidebar-search");
    Sidebar *sidebar = nullptr;
    for (Node *node = search; node; node = node->parent())
        if (auto *candidate = dynamic_cast<Sidebar *>(node))
            sidebar = candidate;
    assert(jump && visible(*jump) && sidebar);
    // Reorder while hints are live; choose the keys painted on the actual destination row.
    model.buffers.at(edgeBuffers[2]).lastChatTimestamp = 600;
    frame();
    std::string keys;
    for (const auto &hint : sidebar->hintRects())
        if (hint.buffer == edgeBuffers[3]) {
            auto *label = paintedHintAt(*jump, hint);
            assert(label && visible(*label));
            keys = label->text();
        }
    assert(!keys.empty());
    for (const auto key : keys)
        nativeKey(ui, dispatcher, key, 0, key);
    frame();
    assert(model.activeBuffer == edgeBuffers[3] && !visible(*jump));
    assert(input->editingStateMatches(state));
    auto *destinationInput = inputWithText(ui.root(), edgeDrafts[3]);
    assert(destinationInput && visible(*destinationInput) &&
           dispatcher.focusedArea() == destinationInput->inputArea());
    nativeKey(ui, dispatcher, 'p', KeyMod::Ctrl);
    frame();
    auto *destinationTranscript = visibleNode<TranscriptView>(*paneFor(*destinationInput));
    assert(destinationTranscript);
    const auto destination = destinationTranscript->selectedMessage();
    assert(destination && destination->buffer == edgeBuffers[3] && destination->nick == "Peer3");
    assert(destinationTranscript->reactToMessage(*destination, "👍"));
    assert(model.actions.back().type == "react" && model.actions.back().buffer == edgeBuffers[3] &&
           model.actions.back().extra == "same-raw-message-id");

    // Overflow actions retain the displayed conversation through a further activity move.
    nativeKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    click(dispatcher, *headerTool(*destinationInput, "More conversation actions"));
    assert(menu.open);
    model.buffers.at(edgeBuffers[1]).lastChatTimestamp = 700;
    frame();
    menu.select("Pin chat");
    frame();
    assert(model.actions.back().type == "pin_buffer" &&
           model.actions.back().buffer == edgeBuffers[3] && model.actions.back().text == "on");
    model.settings.pinnedBuffers = {edgeBuffers[3]};
    frame();
    assert(pointerPoint(*destinationRow)[1] < pointerPoint(*originRow)[1]);
    click(dispatcher, *headerTool(*destinationInput, "More conversation actions"));
    menu.select("Unpin chat");
    frame();
    assert(model.actions.back().type == "pin_buffer" &&
           model.actions.back().buffer == edgeBuffers[3] && model.actions.back().text == "off");
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void sidebarArchiveControlsCheck() {
    using namespace blast;
    Model model;
    for (const auto &[id, kind] :
         {std::pair{"one/#room", "channel"}, std::pair{"one/person", "query"},
          std::pair{"one/search", "search"}}) {
        auto &buffer = model.buffers[id];
        buffer.id = id;
        buffer.server = "one";
        buffer.target = std::string(id).substr(4);
        buffer.kind = kind;
        buffer.draft = "retained draft";
        buffer.unread = 7;
    }
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    std::vector<std::string> commands;
    Sidebar sidebar(model, [&](std::string command) { commands.push_back(std::move(command)); });
    sidebar.setSize(320, 900);
    sidebar.setPopupContext(&menu);
    dispatcher.setSceneRoot(&sidebar);
    std::string focused = "one/#room";
    SidebarMode mode = SidebarMode::Expanded;
    float height = 900, width = 320, scale = 1;
    const auto frame = [&] {
        sidebar.setSize(mode == SidebarMode::Compact ? 76 * scale : width, height);
        sidebar.sync("one", focused, sidebar.width(), height, scale, mode);
        sidebar.layout(renderer);
    };
    const auto row = [&](std::string_view id) {
        auto *area = areaWithKey(sidebar, "buffer:" + std::string(id));
        assert(area);
        return area;
    };
    const auto entry = [&](std::string_view label) -> const ContextMenuEntry * {
        const auto find = [&](auto &&self, const auto &entries) -> const ContextMenuEntry * {
            for (const auto &item : entries) {
                if (item.label == label)
                    return &item;
                if (const auto *found = self(self, item.children))
                    return found;
            }
            return nullptr;
        };
        return find(find, menu.request.menu);
    };
    frame();
    click(dispatcher, *row("one/#room"), BTN_RIGHT);
    assert(menu.open && entry("Mute") && !entry("Mute")->icon.empty());
    assert(entry("Archive") && !entry("Archive")->icon.empty());
    focused = "one/person"; // A later focus change cannot retarget the captured row.
    menu.select("Mute");
    assert(model.actions.size() == 1 && model.actions.back().type == "mute_buffer" &&
           model.actions.back().buffer == "one/#room" && model.actions.back().text == "on");
    model.buffers.at("one/#room").muted = true;
    frame();
    click(dispatcher, *row("one/#room"), BTN_RIGHT);
    assert(entry("Unmute") && !entry("Unmute")->icon.empty());
    menu.select("Archive");
    assert(model.actions.back().type == "archive_buffer" &&
           model.actions.back().buffer == "one/#room" && model.actions.back().text == "on");
    model.buffers.at("one/#room").archived = true;
    focused = "one/#room";
    frame();
    assert(!visible(*row("one/#room"))); // Active pin must not leak an archived chat.
    auto *archived = areaWithKey(sidebar, "sidebar-filter:archived");
    assert(archived && visible(*archived));
    click(dispatcher, *archived);
    frame();
    assert(visible(*row("one/#room")) && !visible(*row("one/person")));
    click(dispatcher, *row("one/#room"));
    assert(commands.back() == "buffer:one/#room" && model.buffers.at("one/#room").archived);
    click(dispatcher, *row("one/#room"), BTN_RIGHT);
    assert(entry("Unarchive") && !entry("Unarchive")->icon.empty());
    menu.select("Unarchive");
    assert(model.actions.back().type == "archive_buffer" &&
           model.actions.back().buffer == "one/#room" && model.actions.back().text == "off");
    assert(model.buffers.at("one/#room").unread == 7 &&
           model.buffers.at("one/#room").draft == "retained draft");
    assert(dynamic_cast<Button *>(archived->parent())->label()->text() == "Archived");
    model.buffers.at("one/#room").archived = false;
    frame();
    assert(labelWithText(sidebar, "No conversations match Archived."));
    model.buffers.at("one/#room").archived = true;
    model.buffers.at("one/#room").muted = false;
    frame();
    // Natural filter captions retain the unread count through resize, zoom and count changes.
    for (const float nextScale : {.7f, 1.f, 2.f}) {
        scale = nextScale;
        height = 900 * scale;
        for (const int unread : {1, 99, 9999999}) {
            model.buffers.at("one/#room").unread = unread;
            for (const float logicalWidth : {250.f, 160.f, 320.f}) {
                width = logicalWidth * scale;
                frame();
                auto *archiveButton = dynamic_cast<Button *>(archived->parent());
                assert(archiveButton &&
                       archiveButton->label()->text() == "Archived · " + std::to_string(unread));
                auto *selector = areaWithKey(sidebar, "sidebar-filter-menu");
                assert(selector);
                if (unread == 1 && logicalWidth == 250)
                    assert(visible(*archived));
                if (visible(*archived)) {
                    assert(!visible(*selector));
                    float right = 0, top = -1;
                    for (const auto key : {"sidebar-filter:all", "sidebar-filter:unread",
                                           "sidebar-filter:dms", "sidebar-filter:archived"}) {
                        auto *area = areaWithKey(sidebar, key);
                        assert(area && visible(*area));
                        auto *button = dynamic_cast<Button *>(area->parent());
                        assert(button && button->x() >= right);
                        if (top < 0)
                            top = button->y();
                        assert(button->y() == top &&
                               button->x() + button->width() <= button->parent()->width() + .01f);
                        const auto *label = button->label();
                        const auto natural =
                            renderer
                                .measureText(label->text(), label->fontSize(), label->font(), 0.f,
                                             0, TextAlign::Start, TextEllipsize::End, false)
                                .width;
                        const bool wrapFits =
                            label->textWrapWidth() == 0 || label->textWrapWidth() + .01f >= natural;
                        assert(wrapFits && label->width() + .01f >= natural);
                        right = button->x() + button->width();
                    }
                } else {
                    assert(visible(*selector));
                    click(dispatcher, *selector);
                    menu.select("Archived · " + std::to_string(unread));
                    frame();
                    assert(visible(*row("one/#room")));
                }
            }
        }
    }
    scale = 1;
    width = 320;
    height = 900;
    model.buffers.at("one/#room").unread = 7;
    for (const auto nextMode : {SidebarMode::Expanded, SidebarMode::Compact}) {
        mode = nextMode;
        height = 300;
        frame();
        auto *selector = areaWithKey(sidebar, "sidebar-filter-menu");
        assert(selector && visible(*selector));
        click(dispatcher, *selector);
        assert(menu.open);
        menu.select("All");
        frame();
        assert(!visible(*row("one/#room")) && visible(*row("one/person")));
        click(dispatcher, *selector);
        menu.select("Archived · 7");
        frame();
        assert(visible(*row("one/#room")) && !visible(*row("one/person")));
    }
    // Stale callbacks reject removed/nonchat origins and rename invalidates the popup.
    mode = SidebarMode::Expanded;
    height = 900;
    frame();
    click(dispatcher, *row("one/#room"), BTN_RIGHT);
    auto stale = menu.callbacks.onSelect;
    const auto count = model.actions.size();
    model.buffers.at("one/#room").kind = "search";
    menu.closeSelectDropdown();
    stale(4);
    assert(model.actions.size() == count);
    model.buffers.at("one/#room").kind = "channel";
    click(dispatcher, *row("one/#room"), BTN_RIGHT);
    stale = menu.callbacks.onSelect;
    sidebar.remapBuffer("one/#room", "one/#renamed");
    stale(5);
    assert(!menu.open && model.actions.size() == count);
    frame();
    click(dispatcher, *row("one/#room"), BTN_RIGHT);
    stale = menu.callbacks.onSelect;
    model.buffers.erase("one/#room");
    stale(4);
    assert(model.actions.size() == count);
    menu.closeSelectDropdown();
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);

    auto paneModel = edgeModel();
    theme.update(paneModel);
    Clipboard clipboard;
    Ui ui(paneModel, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    const auto paneFrame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    std::string origin = edgeBuffers[0];
    for (const auto &[label, command] :
         {std::pair{"Mute", "mute-buffer"}, std::pair{"Unmute", "unmute-buffer"},
          std::pair{"Archive", "archive-buffer"}, std::pair{"Unarchive", "unarchive-buffer"}}) {
        auto &buffer = paneModel.buffers.at(origin);
        buffer.muted = std::string_view(label) == "Unmute";
        buffer.archived = std::string_view(label) == "Unarchive";
        ui.execute("buffer:" + origin);
        paneFrame();
        auto *input = inputWithText(ui.root(), edgeDrafts[0]);
        assert(input && visible(*input));
        click(dispatcher, *areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]));
        click(dispatcher, *headerTool(*input, "More conversation actions"));
        paneFrame();
        assert(menu.open && paneModel.activeBuffer == edgeBuffers[1]);
        assert(entry(label) && !entry(label)->icon.empty());
        const auto before = paneModel.actions.size();
        menu.select(label);
        if (std::string_view(label) == "Mute") {
            const auto old = origin;
            origin = "test/renamed-controls";
            renameFixtureBuffer(paneModel, old, origin);
        }
        paneFrame();
        assert(paneModel.actions.size() == before + 1);
        const auto &action = paneModel.actions.back();
        const bool mute = std::string_view(command).find("mute") != std::string_view::npos;
        const bool enabled =
            std::string_view(label) == "Mute" || std::string_view(label) == "Archive";
        assert(action.type == (mute ? "mute_buffer" : "archive_buffer") &&
               action.buffer == origin && action.text == (enabled ? "on" : "off"));
        assert(paneModel.activeBuffer == edgeBuffers[1]);
    }
    for (const std::string kind : {"server", "search"}) {
        paneModel.buffers.at(origin).kind = kind;
        const auto before = paneModel.actions.size();
        for (const std::string command :
             {"mute-buffer", "unmute-buffer", "archive-buffer", "unarchive-buffer"})
            ui.execute("buffer-command:" + origin + "\n" + command);
        paneFrame();
        assert(paneModel.actions.size() == before);
    }
    const auto beforeMissing = paneModel.actions.size();
    ui.execute("buffer-command:missing/origin\narchive-buffer");
    paneFrame();
    assert(paneModel.actions.size() == beforeMissing);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void queuedPaneCommandCheck(bool rename) {
    using namespace blast;
    enum class Intent { History, Read, Style, Presence, Close };
    const std::array cases{std::pair{"Load older messages", Intent::History},
                           std::pair{"Mark read", Intent::Read},
                           std::pair{"Traditional IRC", Intent::Style},
                           std::pair{"Traditional · two-line", Intent::Style},
                           std::pair{"Message bubbles", Intent::Style},
                           std::pair{"Use global default", Intent::Style},
                           std::pair{"Hidden", Intent::Presence},
                           std::pair{"Close buffer", Intent::Close}};
    auto model = edgeModel();
    model.settings.directMessageLayout = MessageLayout::Stacked;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *originInput = inputWithText(ui.root(), edgeDrafts[0]);
    assert(originInput && originInput->insertText("!"));
    ui.execute("undo");
    const auto originState = originInput->editingState();
    assert(!originState.history->redo.empty());
    std::string origin = edgeBuffers[0];
    for (const auto &[label, intent] : cases) {
        ui.execute("buffer:" + origin);
        frame();
        auto *input = inputWithText(ui.root(), edgeDrafts[0]);
        assert(input && visible(*input));
        click(dispatcher, *areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]));
        click(dispatcher, *headerTool(*input, "More conversation actions"));
        assert(menu.open && model.activeBuffer == origin);
        frame();
        assert(menu.open && model.activeBuffer == edgeBuffers[1]);
        const auto display = std::find_if(
            menu.request.menu.begin(), menu.request.menu.end(),
            [](const ContextMenuEntry &entry) { return entry.label == "Message display"; });
        assert(display != menu.request.menu.end() && display->children.size() == 4);
        const auto selected = model.settings.messageLayouts.find(origin);
        const std::array expected{MessageLayout::Bubbles, MessageLayout::Irc,
                                  MessageLayout::Stacked};
        const auto override = selected != model.settings.messageLayouts.end();
        for (std::size_t i = 0; i < expected.size(); ++i)
            assert(display->children[i].radio && display->children[i].toggleState ==
                                                     (override && selected->second == expected[i]));
        assert(display->children.back().radio && display->children.back().toggleState == !override);
        const auto firstAction = model.actions.size();
        menu.select(label);
        if (rename && intent == Intent::History) {
            const auto previous = origin;
            origin = "test/renamed";
            renameFixtureBuffer(model, previous, origin);
        }
        frame();
        const auto targeted = [&](std::string_view type) {
            const auto first = model.actions.begin() + firstAction;
            assert(std::count_if(first, model.actions.end(), [&](const Action &action) {
                       return action.type == type && action.buffer == origin;
                   }) == 1);
            assert(std::none_of(first, model.actions.end(), [&](const Action &action) {
                return action.type == type && action.buffer != origin;
            }));
        };
        switch (intent) {
        case Intent::History:
            targeted("history");
            break;
        case Intent::Read:
            targeted("read");
            break;
        case Intent::Style:
            if (std::string_view(label) == "Use global default")
                assert(!model.settings.messageLayouts.contains(origin));
            else {
                const auto expectedLayout =
                    std::string_view(label) == "Traditional IRC"          ? MessageLayout::Irc
                    : std::string_view(label) == "Traditional · two-line" ? MessageLayout::Stacked
                                                                          : MessageLayout::Bubbles;
                assert(model.settings.messageLayouts.at(origin) == expectedLayout);
            }
            assert(!model.settings.messageLayouts.contains(edgeBuffers[1]));
            break;
        case Intent::Presence:
            assert(model.settings.channelPresence.at(origin) == PresenceMode::Hidden);
            assert(!model.settings.channelPresence.contains(edgeBuffers[1]));
            break;
        case Intent::Close:
            targeted("close_buffer");
            break;
        }
        assert(model.activeBuffer == origin);
        assert(model.buffers.at(origin).draft == edgeDrafts[0]);
        assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
        assert(model.settings.workspace.at("visible_buffers") == origin);
        assert(inputWithText(ui.root(), edgeDrafts[0]) == input && visible(*input));
        assert(input == originInput && input->editingStateMatches(originState));
    }
    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
    frame();
    for (const char ch : std::string_view("message-style:stacked"))
        hostKey(ui, dispatcher, ch, 0, ch);
    frame();
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(model.settings.messageLayouts.at(origin) == MessageLayout::Stacked);
    assert(!model.settings.messageLayouts.contains(edgeBuffers[1]));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void channelToolsAuthorityCheck() {
    using namespace blast;
    auto model = edgeModel();
    auto &source = model.buffers.at(edgeBuffers[0]);
    source.kind = "channel";
    source.joined = true;
    source.nicks = {{.name = "Self", .account = "", .prefix = "@"}};
    auto &network = model.networks[source.server];
    network.state = "Ready";
    network.nick = "Self";
    network.sessionGeneration = 9;
    auto &state = model.channelTools;
    state.open = true;
    state.buffer = source.id;
    state.server = source.server;
    state.sessionGeneration = network.sessionGeneration;
    state.modesKnown = true;
    ++state.revision;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *dialogs = visibleNode<Dialogs>(ui.root());
    assert(dialogs && dialogs->active());
    auto *requestLabel = labelWithText(*dialogs, "Request operator");
    Node *node = requestLabel;
    while (node && !dynamic_cast<Button *>(node))
        node = node->parent();
    auto *request = dynamic_cast<Button *>(node);
    auto *modeLabel = labelWithText(*dialogs, "Moderated (+m)");
    auto *mode = modeLabel ? visibleNode<Toggle>(*modeLabel->parent()) : nullptr;
    auto *modeArea = mode ? visibleNode<InputArea>(*mode) : nullptr;
    assert(request && mode && modeArea && mode->enabled());
    const auto pending = model.actions.size();
    model.activeBuffer = edgeBuffers[1];
    click(dispatcher, *request->inputArea());
    frame();
    assert(std::any_of(model.actions.begin() + pending, model.actions.end(), [&](const Action &a) {
        return a.type == "command" && a.buffer == source.id &&
               a.text == "/requestop " + source.target + " ChanServ";
    }));
    click(dispatcher, *modeArea);
    frame();
    assert(!state.modes.contains('m') && !mode->checked());
    state.modes['m'] = {};
    ++state.revision;
    frame();
    assert(mode->checked());
    const std::string mask = "BlockedNick!*@explicit.example";
    auto *maskInput = inputWithText(*dialogs, "");
    assert(maskInput && maskInput->insertText(mask));
    frame();
    auto *addLabel = labelWithText(*dialogs, "Add ban…");
    Node *addNode = addLabel;
    while (addNode && !dynamic_cast<Button *>(addNode))
        addNode = addNode->parent();
    auto *add = dynamic_cast<Button *>(addNode);
    assert(add);
    for (auto *ancestor = add->parent(); ancestor; ancestor = ancestor->parent())
        if (auto *viewport = dynamic_cast<ScrollView *>(ancestor)) {
            viewport->requestScrollIntoView(add);
            break;
        }
    frame();
    click(dispatcher, *add->inputArea());
    frame();
    auto *confirmation = visibleLabelContaining(*dialogs, mask);
    assert(confirmation && confirmation->text().find(source.target) != std::string::npos);
    const auto beforeBan = model.actions.size();
    auto *acceptLabel = labelWithText(*dialogs, "Add ban");
    Node *acceptNode = acceptLabel;
    while (acceptNode && !dynamic_cast<Button *>(acceptNode))
        acceptNode = acceptNode->parent();
    auto *accept = dynamic_cast<Button *>(acceptNode);
    assert(accept);
    auto *cancelLabel = labelWithText(*dialogs, "Cancel");
    Node *cancelNode = cancelLabel;
    while (cancelNode && !dynamic_cast<Button *>(cancelNode))
        cancelNode = cancelNode->parent();
    auto *cancel = dynamic_cast<Button *>(cancelNode);
    assert(cancel && dispatcher.focusedArea() == cancel->inputArea());
    hostKey(ui, dispatcher, XKB_KEY_Tab);
    assert(dispatcher.focusedArea() == accept->inputArea());
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(std::count_if(model.actions.begin() + beforeBan, model.actions.end(),
                         [&](const Action &action) {
                             return action.type == "channel-list-add" &&
                                    action.buffer == source.id && action.text == mask &&
                                    action.extra == "bb" &&
                                    action.requestId == network.sessionGeneration;
                         }) == 1);
    assert(state.lists[0].entries.empty() && !state.lists[0].known);
    source.nicks[0].prefix.clear();
    frame();
    assert(!mode->enabled());
    source.joined = false;
    frame();
    assert(!request->enabled());
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void channelDirectoryFilterCheck() {
    using namespace blast;
    auto model = edgeModel();
    const auto server = model.buffers.at(edgeBuffers[0]).server;
    auto &network = model.networks[server];
    network.state = "Ready";
    network.sessionGeneration = 11;
    auto &directory = model.channelDirectory;
    directory.server = server;
    directory.request = "directory-request";
    directory.sessionGeneration = network.sessionGeneration;
    directory.open = directory.loading = true;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *dialogs = visibleNode<Dialogs>(ui.root());
    assert(dialogs && dialogs->active());
    const auto input = [&](const char *name) {
        auto *label = labelWithText(*dialogs, name);
        auto *field = label ? visibleNode<Input>(*label->parent()) : nullptr;
        assert(field);
        return field;
    };
    auto *name = input("Channel name contains");
    dispatcher.setFocus(name->inputArea());
    assert(name->insertText("#dev"));
    directory.entries = std::make_shared<const vector<ChannelDirectoryEntry>>(
        vector<ChannelDirectoryEntry>{{"#dev-other", "Cooking", 80},
                                      {"#workshop", "Robotics", 120},
                                      {"#dev-quiet", "Robotics", 3},
                                      {"#DevKit", "Field Robotics", 42}});
    directory.loading = false;
    model.activeBuffer = edgeBuffers[1];
    frame();
    assert(input("Channel name contains") == name && name->value() == "#dev");
    assert(input("Topic contains")->insertText("robotics"));
    assert(input("Minimum users")->insertText("10"));
    frame();
    auto *caption = labelWithText(*dialogs, "Matching channels");
    auto *selection = caption ? visibleNode<Select>(*caption->parent()) : nullptr;
    assert(selection && selection->enabled());
    selection->setSelectedIndex(0);
    frame();
    assert(selection->selectedText() == "#DevKit · 42 users");
    assert(visibleLabelContaining(*dialogs, "Field Robotics"));
    auto *joinLabel = labelWithText(*dialogs, "Join selected channel");
    Node *joinNode = joinLabel;
    while (joinNode && !dynamic_cast<Button *>(joinNode))
        joinNode = joinNode->parent();
    auto *join = dynamic_cast<Button *>(joinNode);
    assert(join && join->enabled());
    click(dispatcher, *join->inputArea());
    assert(std::ranges::any_of(model.actions, [&](const Action &action) {
        return action.type == "channel-directory-join" && action.buffer == server &&
               action.text == "#DevKit" && action.extra == "directory-request";
    }));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void channelOperatorSourceCheck() {
    using namespace blast;
    for (const int change : {0, 1, 2, 3, 4, 5, 6, 7}) {
        auto model = edgeModel();
        auto &source = model.buffers.at(edgeBuffers[0]);
        source.kind = "channel";
        source.joined = true;
        source.nicks = {{.name = "Self[", .account = "", .prefix = "!"},
                        {.name = "Target", .account = "", .prefix = ""}};
        auto &network = model.networks[source.server];
        network.state = "Ready";
        network.nick = "sELF{";
        network.prefixModes = "(ohv)!%+";
        network.sessionGeneration = 7;
        Clipboard clipboard;
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        const auto frame = [&] {
            ui.update(1600, 1000, 1);
            ui.root().layout(renderer);
        };
        frame();
        ui.execute("nick-action:" + source.id + "\nTarget\nmoderate:+o");
        frame();
        auto *dialogs = visibleNode<Dialogs>(ui.root());
        assert(dialogs && dialogs->active());
        const auto pending = model.actions.size();
        const auto expected = "/mode " + source.target + " +o Target";
        assert(source.nicks[1].prefix.empty());
        model.activeBuffer = edgeBuffers[1];
        if (change == 1)
            source.nicks[0].prefix.clear();
        else if (change == 2)
            source.joined = false;
        else if (change == 3)
            model.buffers.erase(edgeBuffers[0]);
        else if (change == 4)
            ++network.sessionGeneration;
        else if (change == 5)
            source.nicks.pop_back();
        else if (change == 6)
            source.nicks[1].account = "different-account";
        else if (change == 7)
            source.nicks[1].arrived += 1;
        auto *caption = labelWithText(*dialogs, "Confirm");
        assert(caption);
        Node *node = caption;
        while (node && !dynamic_cast<Button *>(node))
            node = node->parent();
        auto *accept = dynamic_cast<Button *>(node);
        assert(accept);
        click(dispatcher, *accept->inputArea());
        frame();
        const auto requests = std::count_if(
            model.actions.begin() + pending, model.actions.end(), [&](const Action &action) {
                return action.type == "command" && action.buffer == edgeBuffers[0] &&
                       action.text == expected;
            });
        assert(requests == (change == 0 ? 1 : 0));
        if (change != 3 && change != 5)
            assert(model.buffers.at(edgeBuffers[0]).nicks[1].prefix.empty());
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
}

void peopleFriendOrderingCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.settings.peopleMode = SidebarMode::Expanded;
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    buffer.kind = "channel";
    buffer.joined = true;
    buffer.nicks = {{.name = "Zoe[", .account = {}, .prefix = {}},
                    {.name = "Carl", .account = {}, .prefix = {}},
                    {.name = "Zed", .account = {}, .prefix = "@"},
                    {.name = "Bea", .account = {}, .prefix = "+"},
                    {.name = "Amy", .account = {}, .prefix = {}},
                    {.name = "Aaron", .account = {}, .prefix = "@"}};
    model.settings.friends = {"zOE{", "AMY", "zed"};
    model.networks["test"].caseMapping = "rfc1459";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    const auto order = [&](std::array<std::string_view, 6> expected) {
        auto *people = areaWithKey(ui.root(), "people-members");
        assert(people && visible(*people));
        InputArea *previous = nullptr;
        for (const auto name : expected) {
            auto *row = memberRow(*people, name);
            assert(row && visible(*row));
            if (previous)
                assert(pointerPoint(*previous)[1] < pointerPoint(*row)[1]);
            previous = row;
        }
    };
    frame();
    order({"@Zed", "Amy", "Zoe[", "@Aaron", "+Bea", "Carl"});
    model.settings.friends.erase("AMY");
    frame();
    order({"@Zed", "Zoe[", "@Aaron", "+Bea", "Amy", "Carl"});
    model.networks["test"].caseMapping = "ascii";
    frame();
    order({"@Zed", "@Aaron", "+Bea", "Amy", "Carl", "Zoe["});
    model.networks["test"].caseMapping = "rfc1459";
    frame();
    order({"@Zed", "Zoe[", "@Aaron", "+Bea", "Amy", "Carl"});
    model.settings.friends.clear();
    frame();
    order({"@Aaron", "@Zed", "+Bea", "Amy", "Carl", "Zoe["});

    for (int i = 0; i < 64; ++i)
        buffer.nicks.push_back({.name = "Roster" + std::to_string(i), .account = {}, .prefix = {}});
    buffer.nicks.push_back({.name = "zzzLast[", .account = {}, .prefix = {}});
    frame();
    auto *people = areaWithKey(ui.root(), "people-members");
    assert(people && visible(*people));
    auto *scroll = visibleNode<ScrollView>(*people);
    assert(scroll && scroll->maxScrollOffset() > 0 && scroll->scrollOffset() == 0);
    dispatcher.setFocus(people);
    nativeKey(ui, dispatcher, XKB_KEY_End);
    frame();
    assert(scroll->scrollOffset() == scroll->maxScrollOffset());

    const auto beforeRename = buffer.draft;
    buffer.nicks.back().name = "ZZZLast{";
    frame();
    nativeKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(buffer.draft == beforeRename + "ZZZLast{: ");
    dispatcher.setFocus(people);

    buffer.nicks.pop_back();
    frame();
    assert(dispatcher.focusedArea() == people && scroll->scrollOffset() == 0);
    frame();
    auto *first = memberRow(*people, "@Aaron");
    assert(first && visible(*first));

    const float offset = scroll->maxScrollOffset() / 2;
    scroll->setScrollOffset(offset);
    buffer.nicks.push_back({.name = "zzzLast", .account = {}, .prefix = {}});
    frame();
    assert(offset > 0 && scroll->scrollOffset() == offset && dispatcher.focusedArea() == people);
    const auto draft = buffer.draft;
    nativeKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(buffer.draft == draft + "Aaron: ");
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void queuedMemberInsertCheck(bool rename, bool keyboard) {
    using namespace blast;
    auto model = edgeModel();
    model.settings.peopleMode = SidebarMode::Expanded;
    for (const auto *id : {edgeBuffers[0], edgeBuffers[1]}) {
        auto &buffer = model.buffers.at(id);
        buffer.kind = "channel";
        buffer.joined = true;
        buffer.nicks.push_back({.name = "Bob", .account = {}, .prefix = {}});
    }
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *people = areaWithKey(ui.root(), "people-members");
    assert(people && visible(*people));
    auto *bob = memberRow(*people, "Bob");
    assert(bob && visible(*bob));
    if (keyboard) {
        // A key first resolves older pointer intents. Accept the A-roster key
        // before B's click instead of pretending Enter can bypass that refresh.
        dispatcher.setFocus(people);
        nativeKey(ui, dispatcher, XKB_KEY_Return);
        click(dispatcher, *areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]));
    } else {
        click(dispatcher, *areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]));
        click(dispatcher, *bob);
    }
    assert(model.activeBuffer == edgeBuffers[0]); // Both native intents still await a frame.
    std::string origin = edgeBuffers[0];
    if (rename) {
        origin = "test/renamed";
        renameFixtureBuffer(model, edgeBuffers[0], origin);
    }
    frame();
    assert(keyboard ? model.activeBuffer == edgeBuffers[1] : model.activeBuffer == origin);
    assert(model.buffers.at(origin).draft == std::string(edgeDrafts[0]) + "Bob: ");
    assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    ui.execute("buffer:" + origin);
    frame();
    ui.execute("undo");
    assert(model.buffers.at(origin).draft == edgeDrafts[0]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void pendingShutdownFlushCheck() {
    using namespace blast;
    auto model = edgeModel();
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.update(1600, 1000, 1);
    ui.root().layout(renderer);
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && input->insertText("!"));
    click(dispatcher, *areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]));
    assert(model.activeBuffer == edgeBuffers[0]);
    // Shutdown flush must persist accepted native intents without another UI update.
    ui.flush();
    assert(model.activeBuffer == edgeBuffers[1]);
    assert(model.settings.workspace.at("visible_buffers") == edgeBuffers[1]);
    Storage storage;
    storage.save(model);
    Model restored;
    storage.load(restored);
    assert(restored.activeBuffer == edgeBuffers[1]);
    assert(restored.buffers.at(edgeBuffers[0]).draft == std::string(edgeDrafts[0]) + "!");
    for (std::size_t i = 1; i < edgeBuffers.size(); ++i)
        assert(restored.buffers.at(edgeBuffers[i]).draft == edgeDrafts[i]);
    // A final core tick may publish a newly selected query after the first flush.
    auto &query = model.buffers["test/ShutdownPeer"];
    query.id = "test/ShutdownPeer";
    query.server = "test";
    query.target = "ShutdownPeer";
    query.kind = "query";
    query.draft = "external shutdown draft";
    model.activeBuffer = query.id;
    ui.flush();
    assert(model.settings.workspace.at("visible_buffers") == query.id);
    storage.save(model);
    storage.load(restored);
    assert(restored.activeBuffer == query.id);
    assert(restored.settings.workspace.at("visible_buffers") == query.id);
    assert(restored.buffers.at(edgeBuffers[0]).draft == std::string(edgeDrafts[0]) + "!");
    assert(restored.buffers.at(query.id).draft == "external shutdown draft");
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void queuedBufferMergeCheck(bool contextCommand) {
    using namespace blast;
    auto model = edgeModel();
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    const auto firstAction = model.actions.size();
    if (contextCommand) {
        ui.execute("buffer:" + std::string(edgeBuffers[2]));
        frame();
        auto *source = inputWithText(ui.root(), edgeDrafts[2]);
        assert(source && visible(*source));
        click(dispatcher, *areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[0]));
        click(dispatcher, *headerTool(*source, "More conversation actions"));
        assert(menu.open && model.activeBuffer == edgeBuffers[2]);
        menu.select("Close buffer");
    } else {
        auto *source = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[2]);
        assert(source && visible(*source));
        click(dispatcher, *source);
        assert(model.activeBuffer == edgeBuffers[0]);
    }
    assert(model.bufferRenamed);
    model.buffers.erase(edgeBuffers[2]);
    model.bufferRenamed(edgeBuffers[2], edgeBuffers[1]);
    frame();
    assert(model.activeBuffer == edgeBuffers[1]);
    assert(model.settings.workspace.at("visible_buffers") == edgeBuffers[1]);
    assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    auto *destination = inputWithText(ui.root(), edgeDrafts[1]);
    assert(destination && visible(*destination));
    if (contextCommand)
        assert(std::count_if(model.actions.begin() + firstAction, model.actions.end(),
                             [&](const Action &action) {
                                 return action.type == "close_buffer" &&
                                        action.buffer == edgeBuffers[1];
                             }) == 1);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void heldMemberIdentityCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.settings.peopleMode = SidebarMode::Expanded;
    for (const auto *id : {edgeBuffers[0], edgeBuffers[1]}) {
        auto &buffer = model.buffers.at(id);
        buffer.kind = "channel";
        buffer.joined = true;
        buffer.nicks.push_back({.name = "Bob", .account = {}, .prefix = {}});
    }
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *people = areaWithKey(ui.root(), "people-members");
    assert(people && visible(*people));
    auto *bob = memberRow(*people, "Bob");
    assert(bob && visible(*bob));
    auto point = pointerPoint(*bob);
    pointerButton(dispatcher, point, BTN_LEFT, true);
    assert(bob->pressed() && dispatcher.pointerCaptured());
    model.buffers.at(edgeBuffers[0])
        .nicks.push_back({.name = "Aaron", .account = {}, .prefix = {}});
    frame();
    pointerButton(dispatcher, point, BTN_LEFT, false);
    frame();
    assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);

    // A real subsequent click still inserts the intended row, proving cancellation
    // did not merely disable members or miss the native hit target.
    auto *aaron = memberRow(*people, "Aaron");
    assert(aaron && visible(*aaron));
    click(dispatcher, *aaron);
    frame();
    const auto &inserted = model.buffers.at(edgeBuffers[0]).draft;
    assert(inserted != edgeDrafts[0] && inserted.find("Aaron") != std::string::npos);
    ui.execute("undo");
    assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);

    model.buffers.at(edgeBuffers[0])
        .nicks.erase(model.buffers.at(edgeBuffers[0]).nicks.begin() + 1);
    frame();
    bob = memberRow(*people, "Bob");
    assert(bob && visible(*bob));
    point = pointerPoint(*bob);
    pointerButton(dispatcher, point, BTN_LEFT, true);
    assert(bob->pressed());
    auto *next = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]);
    assert(next && visible(*next));
    dispatcher.setFocus(next);
    nativeKey(ui, dispatcher, XKB_KEY_Return); // Same nick, different channel via sidebar.
    frame();
    pointerButton(dispatcher, point, BTN_LEFT, false);
    frame();
    assert(model.activeBuffer == edgeBuffers[1]);
    assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
    assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    // Deferred touch admission requires actual overflow, unlike the immediate presses above.
    for (int index = 0; index < 40; ++index) {
        const auto suffix = std::to_string(index);
        model.buffers.at(edgeBuffers[1])
            .nicks.push_back({.name = "Overflow" + suffix, .account = {}, .prefix = {}});
        const auto id = "test/zz-overflow-" + suffix;
        auto &buffer = model.buffers[id];
        buffer.id = id;
        buffer.server = "test";
        buffer.target = "zz-overflow-" + suffix;
        buffer.kind = "query";
    }
    frame();
    // A deferred touch has no pressed row/capture; mouse Enter must not lose its panel origin.
    std::uint32_t serial = 30000;
    for (const bool navigation : {false, true}) {
        auto *channel = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[0]);
        auto *member = memberRow(*people, "Bob");
        assert(channel && member && visible(*channel) && visible(*member));
        auto *origin = navigation ? channel : member;
        auto *otherPanel = navigation ? member : channel;
        ScrollView *viewport = nullptr;
        for (Node *node = origin->parent(); node; node = node->parent())
            if (auto *candidate = dynamic_cast<ScrollView *>(node))
                viewport = candidate;
        assert(viewport && viewport->maxScrollOffset() > 0);
        const auto downPoint = pointerPoint(*origin);
        const auto enterPoint = pointerPoint(*otherPanel);
        dispatcher.pointerEnter(downPoint[0], downPoint[1], ++serial);
        ui.beginPointerInteraction(downPoint[0], downPoint[1]);
        assert(!ui.handlePointerButton(BTN_LEFT, true, downPoint[0], downPoint[1], true));
        ++serial;
        assert(dispatcher.pointerButton(downPoint[0], downPoint[1], BTN_LEFT, true, serial,
                                        serial * 10, true));
        assert(!origin->pressed() && !dispatcher.pointerCaptured());
        dispatcher.pointerEnter(enterPoint[0], enterPoint[1], ++serial);
        assert(dispatcher.hoveredArea() == otherPanel);
        const auto command = navigation ? "toggle-navigation" : "toggle-people";
        ui.execute(command);
        ui.execute(command);
        frame();
        assert(navigation ? visibleCount<Sidebar>(ui.root()) == 0
                          : visibleCount<People>(ui.root()) == 0);
        // Restore a live action at the original coordinates before releasing the old touch.
        ui.execute(command);
        frame();
        assert(visible(*origin) && pointerPoint(*origin) == downPoint);
        auto *const releaseFocus = dispatcher.focusedArea();
        const bool retired = ui.retiredTouch();
        if (retired) {
            ui.discardPointerRelease(BTN_LEFT, true);
        } else if (!ui.handlePointerButton(BTN_LEFT, false, downPoint[0], downPoint[1], true)) {
            ++serial;
            dispatcher.pointerButton(downPoint[0], downPoint[1], BTN_LEFT, false, serial,
                                     serial * 10, true);
        }
        const bool leaveConsumed = ui.consumeTouchLeave();
        if (!leaveConsumed)
            dispatcher.pointerLeave();
        assert(leaveConsumed);
        frame();
        assert(retired && !dispatcher.pointerCaptured() && !origin->pressed());
        assert(dispatcher.focusedArea() == releaseFocus);
        assert(model.activeBuffer == edgeBuffers[1]);
        assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
        assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    }
    // Retiring an old touch must preserve a newer mouse capture in either release order.
    for (const bool touchReleaseFirst : {false, true}) {
        auto *touchChannel = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[0]);
        auto *mouseMember = memberRow(*people, "Bob");
        assert(touchChannel && mouseMember && visible(*touchChannel) && visible(*mouseMember));
        const auto oldTouchPoint = pointerPoint(*touchChannel);
        const auto mousePoint = pointerPoint(*mouseMember);
        ScrollView *touchScroll = nullptr;
        for (auto *node = touchChannel->parent(); node; node = node->parent())
            if (auto *candidate = dynamic_cast<ScrollView *>(node))
                touchScroll = candidate;
        assert(touchScroll && touchScroll->maxScrollOffset() > 0);
        assert(!ui.prepareTouchPress());
        dispatcher.pointerEnter(oldTouchPoint[0], oldTouchPoint[1], ++serial);
        assert(!ui.prepareTouchPress());
        ui.beginPointerInteraction(oldTouchPoint[0], oldTouchPoint[1]);
        assert(!ui.handlePointerButton(BTN_LEFT, true, oldTouchPoint[0], oldTouchPoint[1], true));
        ++serial;
        assert(dispatcher.pointerButton(oldTouchPoint[0], oldTouchPoint[1], BTN_LEFT, true, serial,
                                        serial * 10, true));
        assert(!touchChannel->pressed() && !dispatcher.pointerCaptured());
        dispatcher.pointerEnter(mousePoint[0], mousePoint[1], ++serial);
        ui.prepareMousePress();
        ui.beginPointerInteraction(mousePoint[0], mousePoint[1]);
        assert(!ui.handlePointerButton(BTN_LEFT, true, mousePoint[0], mousePoint[1], false));
        ++serial;
        assert(dispatcher.pointerButton(mousePoint[0], mousePoint[1], BTN_LEFT, true, serial,
                                        serial * 10, false));
        assert(mouseMember->pressed() && dispatcher.pointerCaptured());
        ui.execute("toggle-navigation");
        ui.execute("toggle-navigation");
        frame();
        assert(visibleCount<Sidebar>(ui.root()) == 0);
        assert(mouseMember->pressed() && dispatcher.pointerCaptured());
        const auto retireOldTouch = [&] {
            assert(ui.retiredTouch());
            ui.discardPointerRelease(BTN_LEFT, true);
            const bool consumed = ui.consumeTouchLeave();
            if (!consumed)
                dispatcher.pointerLeave();
            assert(consumed);
        };
        if (touchReleaseFirst) {
            auto *const heldFocus = dispatcher.focusedArea();
            auto *composer = inputWithText(ui.root(), edgeDrafts[1]);
            assert(composer && visible(*composer));
            const auto heldEditing = composer->editingState();
            const auto heldScroll = touchScroll->scrollOffset();
            const bool motionRetired = ui.retiredTouch();
            if (!motionRetired) {
                ui.handlePointerMotion(oldTouchPoint[0], oldTouchPoint[1] - 48, true);
                dispatcher.pointerMotion(oldTouchPoint[0], oldTouchPoint[1] - 48, ++serial);
            }
            assert(motionRetired);
            retireOldTouch();
            frame();
            assert(mouseMember->pressed() && dispatcher.pointerCaptured());
            assert(dispatcher.focusedArea() == heldFocus);
            assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
            assert(composer->editingStateMatches(heldEditing));
            assert(touchScroll->scrollOffset() == heldScroll);
        }
        assert(!ui.handlePointerButton(BTN_LEFT, false, mousePoint[0], mousePoint[1], false));
        ++serial;
        assert(dispatcher.pointerButton(mousePoint[0], mousePoint[1], BTN_LEFT, false, serial,
                                        serial * 10, false));
        frame();
        const auto mouseDraft = model.buffers.at(edgeBuffers[1]).draft;
        const auto insertedBob = mouseDraft.find("Bob");
        assert(insertedBob != std::string::npos &&
               mouseDraft.find("Bob", insertedBob + 3) == std::string::npos);
        assert(model.activeBuffer == edgeBuffers[1] && !dispatcher.pointerCaptured());
        if (!touchReleaseFirst) {
            auto *const mouseFocus = dispatcher.focusedArea();
            retireOldTouch();
            frame();
            assert(model.activeBuffer == edgeBuffers[1]);
            assert(model.buffers.at(edgeBuffers[1]).draft == mouseDraft);
            assert(dispatcher.focusedArea() == mouseFocus);
        }
        ui.execute("undo");
        assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
        ui.execute("toggle-navigation");
        frame();
    }
    // A new touch stream is consumed before it can disturb an existing mouse capture.
    auto *capturedMember = memberRow(*people, "Bob");
    auto *uncapturedChannel = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[0]);
    assert(capturedMember && uncapturedChannel && visible(*capturedMember) &&
           visible(*uncapturedChannel));
    const auto capturedPoint = pointerPoint(*capturedMember);
    const auto uncapturedPoint = pointerPoint(*uncapturedChannel);
    dispatcher.pointerEnter(capturedPoint[0], capturedPoint[1], ++serial);
    ui.prepareMousePress();
    ui.beginPointerInteraction(capturedPoint[0], capturedPoint[1]);
    assert(!ui.handlePointerButton(BTN_LEFT, true, capturedPoint[0], capturedPoint[1], false));
    ++serial;
    assert(dispatcher.pointerButton(capturedPoint[0], capturedPoint[1], BTN_LEFT, true, serial,
                                    serial * 10, false));
    assert(capturedMember->pressed() && dispatcher.pointerCaptured());
    auto *capturedComposer = inputWithText(ui.root(), edgeDrafts[1]);
    assert(capturedComposer && visible(*capturedComposer));
    const auto capturedEditing = capturedComposer->editingState();
    auto *const capturedFocus = dispatcher.focusedArea();
    const bool enterConsumed = ui.prepareTouchPress();
    if (!enterConsumed)
        dispatcher.pointerEnter(uncapturedPoint[0], uncapturedPoint[1], ++serial);
    assert(enterConsumed);
    const bool downConsumed = ui.prepareTouchPress();
    if (!downConsumed) {
        ui.beginPointerInteraction(uncapturedPoint[0], uncapturedPoint[1]);
        if (!ui.handlePointerButton(BTN_LEFT, true, uncapturedPoint[0], uncapturedPoint[1], true)) {
            ++serial;
            dispatcher.pointerButton(uncapturedPoint[0], uncapturedPoint[1], BTN_LEFT, true, serial,
                                     serial * 10, true);
        }
    }
    assert(downConsumed);
    ui.execute("toggle-navigation");
    ui.execute("toggle-navigation");
    frame();
    assert(visibleCount<Sidebar>(ui.root()) == 0 && ui.retiredTouch());
    assert(capturedMember->pressed() && dispatcher.pointerCaptured());
    const bool motionRetired = ui.retiredTouch();
    if (!motionRetired) {
        ui.handlePointerMotion(uncapturedPoint[0], uncapturedPoint[1] - 48, true);
        dispatcher.pointerMotion(uncapturedPoint[0], uncapturedPoint[1] - 48, ++serial);
    }
    assert(motionRetired);
    ui.discardPointerRelease(BTN_LEFT, true);
    const bool capturedLeaveConsumed = ui.consumeTouchLeave();
    if (!capturedLeaveConsumed)
        dispatcher.pointerLeave();
    assert(capturedLeaveConsumed);
    frame();
    assert(capturedMember->pressed() && dispatcher.pointerCaptured());
    assert(dispatcher.focusedArea() == capturedFocus);
    assert(capturedComposer->editingStateMatches(capturedEditing));
    assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    assert(!ui.handlePointerButton(BTN_LEFT, false, capturedPoint[0], capturedPoint[1], false));
    ++serial;
    assert(dispatcher.pointerButton(capturedPoint[0], capturedPoint[1], BTN_LEFT, false, serial,
                                    serial * 10, false));
    frame();
    const auto capturedDraft = model.buffers.at(edgeBuffers[1]).draft;
    const auto capturedBob = capturedDraft.find("Bob");
    assert(capturedBob != std::string::npos &&
           capturedDraft.find("Bob", capturedBob + 3) == std::string::npos);
    assert(model.activeBuffer == edgeBuffers[1] && !dispatcher.pointerCaptured());
    ui.execute("undo");
    assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    ui.execute("toggle-navigation");
    frame();
    // A new legitimate touch works after the consumed stream's paired Leave.
    auto *freshMember = memberRow(*people, "Bob");
    assert(freshMember && visible(*freshMember));
    const auto freshPoint = pointerPoint(*freshMember);
    assert(!ui.prepareTouchPress());
    dispatcher.pointerEnter(freshPoint[0], freshPoint[1], ++serial);
    assert(!ui.prepareTouchPress());
    assert(!ui.retiredTouch());
    ui.beginPointerInteraction(freshPoint[0], freshPoint[1]);
    assert(!ui.handlePointerButton(BTN_LEFT, true, freshPoint[0], freshPoint[1], true));
    ++serial;
    assert(dispatcher.pointerButton(freshPoint[0], freshPoint[1], BTN_LEFT, true, serial,
                                    serial * 10, true));
    assert(!ui.handlePointerButton(BTN_LEFT, false, freshPoint[0], freshPoint[1], true));
    ++serial;
    assert(dispatcher.pointerButton(freshPoint[0], freshPoint[1], BTN_LEFT, false, serial,
                                    serial * 10, true));
    const bool freshLeaveConsumed = ui.consumeTouchLeave();
    if (!freshLeaveConsumed)
        dispatcher.pointerLeave();
    assert(!freshLeaveConsumed);
    frame();
    const auto &freshDraft = model.buffers.at(edgeBuffers[1]).draft;
    const auto freshBob = freshDraft.find("Bob");
    assert(freshBob != std::string::npos &&
           freshDraft.find("Bob", freshBob + 3) == std::string::npos);
    assert(model.activeBuffer == edgeBuffers[1] && !dispatcher.pointerCaptured());
    ui.execute("undo");
    assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    // Cancelling a touch before its first frame delivers only Leave, not Enter or Down.
    auto *cancelMember = memberRow(*people, "Bob");
    assert(cancelMember && visible(*cancelMember));
    const auto cancelPoint = pointerPoint(*cancelMember);
    dispatcher.pointerEnter(cancelPoint[0], cancelPoint[1], ++serial);
    ui.prepareMousePress();
    ui.beginPointerInteraction(cancelPoint[0], cancelPoint[1]);
    assert(!ui.handlePointerButton(BTN_LEFT, true, cancelPoint[0], cancelPoint[1], false));
    ++serial;
    assert(dispatcher.pointerButton(cancelPoint[0], cancelPoint[1], BTN_LEFT, true, serial,
                                    serial * 10, false));
    assert(cancelMember->pressed() && dispatcher.pointerCaptured() && !ui.retiredTouch());
    auto *const cancelFocus = dispatcher.focusedArea();
    auto *cancelComposer = inputWithText(ui.root(), edgeDrafts[1]);
    assert(cancelComposer && visible(*cancelComposer));
    const auto cancelEditing = cancelComposer->editingState();
    const bool cancelConsumed = ui.consumeTouchLeave();
    if (!cancelConsumed)
        dispatcher.pointerLeave();
    assert(cancelConsumed);
    frame();
    assert(cancelMember->pressed() && dispatcher.pointerCaptured());
    assert(dispatcher.focusedArea() == cancelFocus);
    assert(cancelComposer->editingStateMatches(cancelEditing));
    assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    assert(!ui.handlePointerButton(BTN_LEFT, false, cancelPoint[0], cancelPoint[1], false));
    ++serial;
    assert(dispatcher.pointerButton(cancelPoint[0], cancelPoint[1], BTN_LEFT, false, serial,
                                    serial * 10, false));
    frame();
    const auto &cancelDraft = model.buffers.at(edgeBuffers[1]).draft;
    const auto cancelBob = cancelDraft.find("Bob");
    assert(cancelBob != std::string::npos &&
           cancelDraft.find("Bob", cancelBob + 3) == std::string::npos);
    assert(model.activeBuffer == edgeBuffers[1] && !dispatcher.pointerCaptured());
    ui.execute("undo");
    assert(model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void pendingComposerWidthGeometryCheck() {
    using namespace blast;
    std::string draft;
    for (int segment = 0; segment < 32; ++segment)
        draft += "alpha beta gamma delta ";
    for (const auto key : {XKB_KEY_Home, XKB_KEY_End}) {
        auto model = edgeModel();
        model.buffers.at(edgeBuffers[0]).draft = draft.substr(0, draft.size() - 1);
        Clipboard clipboard;
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        const auto frame = [&] {
            ui.update(1600, 1000, 1);
            ui.root().layout(renderer);
        };
        WindowActions actions{};
        actions.synchronizeLayout = [&] {
            frame();
            return true;
        };
        ui.setWindowActions(std::move(actions));
        frame();
        auto *input = inputWithText(ui.root(), model.buffers.at(edgeBuffers[0]).draft);
        assert(input && visible(*input));
        dispatcher.setFocus(input->inputArea());
        assert(input->insertText(std::string_view(draft).substr(draft.size() - 1)));
        assert(input->insertText("!"));
        ui.execute("undo");
        frame();
        assert(input->value() == draft);
        Label *main = nullptr;
        for (const auto &child : input->children())
            if (child->clipChildren())
                for (const auto &layer : child->children())
                    if (auto *label = dynamic_cast<Label *>(layer.get()))
                        main = label;
        assert(main && main->textWrapWidth() > 0);
        const auto rows = [&] {
            const auto *projection = input->displayProjection();
            assert(projection && projection->text == draft && main->text() == projection->markup);
            std::vector<std::size_t> displayed;
            displayed.reserve(draft.size() + 1);
            for (std::size_t raw = 0; raw <= draft.size(); ++raw)
                displayed.push_back(projection->rawToDisplay[raw]);
            std::vector<TextCursorStop> result;
            renderer.measureTextCaretStops(main->text(), main->fontSize(), displayed,
                                           main->textWrapWidth(), result, main->font(), true);
            assert(result.size() == draft.size() + 1 && result.front().lineIndex == 0);
            return result;
        };
        const auto lineStart = [](const auto &measured, auto line) {
            const auto found =
                std::find_if(measured.begin(), measured.end(),
                             [line](const auto &stop) { return stop.lineIndex == line; });
            assert(found != measured.end());
            return std::size_t(found - measured.begin());
        };
        const auto oldRows = rows();
        const auto secondLine = oldRows.front().lineIndex + 1;
        const auto thirdLine = secondLine + 1;
        const auto oldHome = lineStart(oldRows, secondLine);
        const auto oldEnd = lineStart(oldRows, thirdLine);
        const auto oldWidth = input->width();
        const auto oldWrapWidth = main->textWrapWidth();
        ui.execute("toggle-navigation");
        frame();
        assert(input->width() > oldWidth && main->textWrapWidth() > oldWrapWidth);
        const auto compactRows = rows();
        const auto compactHome = lineStart(compactRows, secondLine);
        const auto compactEnd = lineStart(compactRows, thirdLine);
        assert(compactHome != oldHome && compactEnd != oldEnd);
        const auto cursor = std::max(oldHome, compactHome) + 1;
        assert(cursor < std::min(oldEnd, compactEnd));
        ui.execute("toggle-navigation");
        ui.execute("toggle-navigation");
        frame();
        auto base = input->editingState();
        base.current.cursorPos = base.current.selectionAnchor = cursor;
        input->restoreEditingState(base);
        frame();
        base = input->editingState();
        assert(!base.history->undo.empty() && !base.history->redo.empty());
        const auto undo = base.history->undo, redo = base.history->redo;
        assert(input->width() == oldWidth && main->textWrapWidth() == oldWrapWidth &&
               !input->textGeometryDirty());
        auto *toggle = areaWithKey(ui.root(), "topbar-navigation");
        assert(toggle && visible(*toggle));
        click(dispatcher, *toggle);
        assert(input->width() == oldWidth && !input->textGeometryDirty());
        // The queued sidebar click changes allocation inside key admission, without a fixture
        // frame.
        hostKey(ui, dispatcher, key);
        assert(input->width() > oldWidth && main->textWrapWidth() > oldWrapWidth);
        const auto currentRows = rows();
        const auto expected = key == XKB_KEY_Home ? lineStart(currentRows, secondLine)
                                                  : lineStart(currentRows, thirdLine);
        assert(expected == (key == XKB_KEY_Home ? compactHome : compactEnd));
        const auto current = input->editingState();
        assert(current.current.value == draft && current.current.cursorPos == expected &&
               current.current.selectionAnchor == expected);
        assert(current.history == base.history && current.history->undo == undo &&
               current.history->redo == redo);
        const auto caret = input->textInputState();
        assert(caret.surroundingText == draft && caret.cursor == int(expected) &&
               caret.anchor == int(expected));
        assert(dispatcher.focusedArea() == input->inputArea());
        presentation(ui, model, edgeBuffers[0], SidebarMode::Hidden, SidebarMode::Compact);
        assert(model.buffers.at(edgeBuffers[0]).draft == draft);
        if (key == XKB_KEY_End) {
            // Measure a distinct next click before opening the dialog or holding any pointer.
            auto nextGesture = current;
            nextGesture.current.cursorPos = nextGesture.current.selectionAnchor = cursor;
            input->restoreEditingState(nextGesture);
            frame();
            const auto nextCaret = input->textInputState();
            assert(input->cursorPosition() == cursor && expected != cursor);
            assert(input->editingState().scrollY == current.scrollY &&
                   input->editingState().scrollX == current.scrollX);
            input->restoreEditingState(current);
            frame();
            assert(input->editingStateMatches(current));
            auto *const originalFocus = dispatcher.focusedArea();
            const std::array<float, 2> nextPoint{float(nextCaret.cursorRectX),
                                                 nextCaret.cursorRectY +
                                                     nextCaret.cursorRectHeight / 2.f};
            const auto first = model.actions.size();
            ui.execute("search");
            frame();
            auto *searchArea = dispatcher.focusedArea();
            auto *search =
                searchArea ? dynamic_cast<Input *>(searchArea->textInputClient()) : nullptr;
            assert(search && search != input && visible(*search));
            Dialogs *searchOwner = nullptr;
            for (Node *node = search; node; node = node->parent())
                if (auto *dialogs = dynamic_cast<Dialogs *>(node))
                    searchOwner = dialogs;
            assert(searchOwner && searchOwner->active());
            const auto searchPoint = pointerPoint(*searchArea);
            std::uint32_t serial = 60000;
            dispatcher.pointerEnter(searchPoint[0], searchPoint[1], ++serial);
            ui.prepareMousePress();
            ui.beginPointerInteraction(searchPoint[0], searchPoint[1]);
            assert(!ui.handlePointerButton(BTN_LEFT, true, searchPoint[0], searchPoint[1], false));
            ++serial;
            assert(dispatcher.pointerButton(searchPoint[0], searchPoint[1], BTN_LEFT, true, serial,
                                            serial * 10, false));
            assert(searchArea->pressed() && dispatcher.pointerCaptured());
            TextInputEdit edit{};
            edit.commitText = "dismissed held query";
            edit.hasCommitText = true;
            search->textInputApplyEdit(edit);
            assert(search->textGeometryDirty());
            hostKey(ui, dispatcher, XKB_KEY_Escape);
            assert(!visible(*search));
            // No fixture frame after the edit/dismissal: hidden capture must retire before motion.
            ui.handlePointerMotion(nextPoint[0], nextPoint[1], false);
            assert(!dispatcher.pointerCaptured() && !searchArea->pressed());
            dispatcher.pointerMotion(nextPoint[0], nextPoint[1], ++serial);
            const bool consumed =
                ui.handlePointerButton(BTN_LEFT, false, nextPoint[0], nextPoint[1], false);
            if (!consumed) {
                ++serial;
                dispatcher.pointerButton(nextPoint[0], nextPoint[1], BTN_LEFT, false, serial,
                                         serial * 10, false);
            }
            assert(consumed && !dispatcher.pointerCaptured());
            assert(dispatcher.focusedArea() == originalFocus &&
                   input->editingStateMatches(current));
            assert(current.history->undo == undo && current.history->redo == redo);
            assert(model.buffers.at(edgeBuffers[0]).draft == draft);
            assert(std::none_of(
                model.actions.begin() + first, model.actions.end(), [](const Action &a) {
                    return a.type == "search" || a.type == "send" || a.type == "command";
                }));
            assert(dispatcher.inputAreaAt(nextPoint[0], nextPoint[1]) == input->inputArea());
            ui.prepareMousePress();
            ui.beginPointerInteraction(nextPoint[0], nextPoint[1]);
            assert(!ui.handlePointerButton(BTN_LEFT, true, nextPoint[0], nextPoint[1], false));
            ++serial;
            assert(dispatcher.pointerButton(nextPoint[0], nextPoint[1], BTN_LEFT, true, serial,
                                            serial * 10, false));
            assert(input->inputArea()->pressed() && dispatcher.pointerCaptured());
            assert(input->cursorPosition() == cursor && input->selectionAnchor() == cursor);
            assert(!ui.handlePointerButton(BTN_LEFT, false, nextPoint[0], nextPoint[1], false));
            ++serial;
            assert(dispatcher.pointerButton(nextPoint[0], nextPoint[1], BTN_LEFT, false, serial,
                                            serial * 10, false));
            assert(!input->inputArea()->pressed() && !dispatcher.pointerCaptured());
            assert(dispatcher.focusedArea() == originalFocus && input->value() == draft);
            assert(current.history->undo == undo && current.history->redo == redo);
            // A touch must be admitted even when the previous mouse Up is still outstanding.
            assert(input->editingState().scrollY == current.scrollY &&
                   input->editingState().scrollX == current.scrollX);
            ui.execute("search");
            frame();
            searchArea = dispatcher.focusedArea();
            search = searchArea ? dynamic_cast<Input *>(searchArea->textInputClient()) : nullptr;
            assert(search && search != input && visible(*search));
            const auto heldSearchPoint = pointerPoint(*searchArea);
            dispatcher.pointerEnter(heldSearchPoint[0], heldSearchPoint[1], ++serial);
            ui.prepareMousePress();
            ui.beginPointerInteraction(heldSearchPoint[0], heldSearchPoint[1]);
            assert(!ui.handlePointerButton(BTN_LEFT, true, heldSearchPoint[0], heldSearchPoint[1],
                                           false));
            ++serial;
            assert(dispatcher.pointerButton(heldSearchPoint[0], heldSearchPoint[1], BTN_LEFT, true,
                                            serial, serial * 10, false));
            assert(searchArea->pressed() && dispatcher.pointerCaptured());
            search->textInputApplyEdit(edit);
            assert(search->textGeometryDirty());
            hostKey(ui, dispatcher, XKB_KEY_Escape);
            assert(!visible(*search));
            const std::array<float, 2> touchPoint{float(caret.cursorRectX),
                                                  caret.cursorRectY + caret.cursorRectHeight / 2.f};
            assert(!ui.prepareTouchPress());
            ui.beginPointerInteraction(touchPoint[0], touchPoint[1]);
            dispatcher.pointerEnter(touchPoint[0], touchPoint[1], ++serial);
            assert(!ui.prepareTouchPress());
            ui.beginPointerInteraction(touchPoint[0], touchPoint[1]);
            assert(!ui.handlePointerButton(BTN_LEFT, true, touchPoint[0], touchPoint[1], true));
            ++serial;
            assert(dispatcher.pointerButton(touchPoint[0], touchPoint[1], BTN_LEFT, true, serial,
                                            serial * 10, true));
            assert(input->inputArea()->pressed() && dispatcher.pointerCaptured());
            assert(input->cursorPosition() == expected && input->selectionAnchor() == expected);
            assert(ui.handlePointerButton(BTN_LEFT, false, heldSearchPoint[0], heldSearchPoint[1],
                                          false));
            assert(input->inputArea()->pressed() && dispatcher.pointerCaptured());
            assert(!ui.handlePointerButton(BTN_LEFT, false, touchPoint[0], touchPoint[1], true));
            ++serial;
            assert(dispatcher.pointerButton(touchPoint[0], touchPoint[1], BTN_LEFT, false, serial,
                                            serial * 10, true));
            assert(!ui.consumeTouchLeave());
            dispatcher.pointerLeave();
            assert(!input->inputArea()->pressed() && !dispatcher.pointerCaptured());
            assert(dispatcher.focusedArea() == originalFocus && input->value() == draft);
            assert(current.history->undo == undo && current.history->redo == redo);
            assert(std::none_of(
                model.actions.begin() + first, model.actions.end(), [](const Action &a) {
                    return a.type == "search" || a.type == "send" || a.type == "command";
                }));

            // Core may publish a search-result pane while the native window is inactive.
            TextInputEdit committedEdit{};
            committedEdit.commitText = "!";
            committedEdit.hasCommitText = true;
            input->textInputApplyEdit(committedEdit);
            assert(input->textGeometryDirty());
            const auto inactiveState = input->editingState();
            const auto inactiveUndo = inactiveState.history->undo;
            const auto inactiveRedo = inactiveState.history->redo;
            const std::string resultId = "test/*search*";
            auto &results = model.buffers[resultId];
            results.id = resultId;
            results.server = "test";
            results.target = "*search*";
            results.kind = "search";
            ui.setWindowActive(false);
            model.activeBuffer = resultId;
            ui.update(1600, 1000, 1);
            if (ui.root().layoutDirty())
                ui.root().layout(renderer);
            auto *inactiveTranscript = visibleNode<TranscriptView>(ui.root());
            assert(inactiveTranscript && inactiveTranscript->width() > 0 &&
                   inactiveTranscript->height() > 0);
            assert(dispatcher.focusedArea() == input->inputArea() && !visible(*input) &&
                   input->textGeometryDirty());
            // A re-entry key precedes the next active tick; private handling repairs and consumes
            // it.
            assert(ui.synchronizeInput(XKB_KEY_End));
            InputArea::KeyData repairKey{};
            repairKey.sym = XKB_KEY_End;
            repairKey.pressed = true;
            const bool repairConsumed = ui.handleKey(repairKey);
            if (!repairConsumed)
                dispatcher.keyEvent(XKB_KEY_End, 0, 0, true);
            assert(repairConsumed);
            repairKey.pressed = false;
            if (!ui.handleKey(repairKey))
                dispatcher.keyEvent(XKB_KEY_End, 0, 0, false);
            auto *repairedFocus = dispatcher.focusedArea();
            auto *resultTranscript = visibleNode<TranscriptView>(ui.root());
            assert(repairedFocus && visible(*repairedFocus) && repairedFocus != input->inputArea());
            assert(resultTranscript && repairedFocus->tabFocusKey().starts_with("buffer-tool:"));
            BufferTitleLine *focusedHeader = nullptr;
            bool inResultPane = false;
            for (Node *node = repairedFocus; node; node = node->parent()) {
                if (auto *header = dynamic_cast<BufferTitleLine *>(node))
                    focusedHeader = header;
                if (node == resultTranscript->parent())
                    inResultPane = true;
            }
            assert(focusedHeader && visible(*focusedHeader) && inResultPane);
            presentation(ui, model, resultId, SidebarMode::Hidden, SidebarMode::Compact);
            assert(input->editingStateMatches(inactiveState));
            assert(inactiveState.history->undo == inactiveUndo &&
                   inactiveState.history->redo == inactiveRedo);
            assert(model.buffers.at(edgeBuffers[0]).draft == inactiveState.current.value);
            assert(results.draft.empty() && results.messages.empty());
        }
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
}

void deferredSettingsTouchGeometryCheck() {
    using namespace blast;
    for (const bool motion : {false, true}) {
        auto model = edgeModel();
        const std::string committed(20, 'i');
        model.settings.bindings["complete"] = committed;
        Clipboard clipboard;
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        const auto frame = [&] {
            ui.update(1600, 1000, 1);
            ui.root().layout(renderer);
        };
        int synchronizations = 0;
        WindowActions actions{};
        actions.synchronizeLayout = [&] {
            ++synchronizations;
            frame();
            return true;
        };
        ui.setWindowActions(std::move(actions));
        frame();
        auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
        assert(composer);
        const auto composerState = composer->editingState();
        const auto composerUndo = composerState.history->undo;
        const auto composerRedo = composerState.history->redo;
        ui.execute("settings");
        frame();
        auto *dialogs = visibleNode<Dialogs>(ui.root());
        assert(dialogs && dialogs->settingsOpen());
        auto *keyboard = areaWithKey(*dialogs, "blastirc.settings.category.1");
        assert(keyboard && visible(*keyboard) && dynamic_cast<Button *>(keyboard->parent()));
        click(dispatcher, *keyboard);
        frame();
        auto *area = areaWithKey(ui.root(), "blastirc.settings.binding.complete");
        assert(area && visible(*area) && !area->passiveTouchPress());
        auto *field = dynamic_cast<Input *>(area->textInputClient());
        assert(field && field->value() == committed);
        ScrollView *viewport = nullptr;
        for (Node *node = area->parent(); node; node = node->parent()) {
            if (auto *ancestor = dynamic_cast<InputArea *>(node))
                assert(ancestor->touchScrollAxis() != InputArea::TouchScrollAxis::Horizontal);
            if (auto *scroll = dynamic_cast<ScrollView *>(node))
                viewport = scroll;
        }
        assert(viewport && viewport->orientation() == ScrollOrientation::Vertical);
        dispatcher.setFocus(area);
        frame();
        assert(viewport->maxScrollOffset() > 0);
        auto base = field->editingState();
        base.current.cursorPos = base.current.selectionAnchor = 3;
        field->restoreEditingState(base);
        frame();
        base = field->editingState();
        const auto undo = base.history->undo, redo = base.history->redo;
        const auto caretAt = [&](std::size_t raw) {
            auto state = base;
            state.current.cursorPos = state.current.selectionAnchor = raw;
            field->restoreEditingState(state);
            frame();
            return field->textInputState();
        };
        const auto baseCaret = caretAt(3);
        const auto downCaret = caretAt(8);
        const auto motionCaret = caretAt(16);
        float left = 0, top = 0, right = 0, bottom = 0;
        Node::transformedBounds(area, left, top, right, bottom);
        assert(right > left && bottom - top > 4);
        const std::array<float, 2> downPoint{
            float(downCaret.cursorRectX),
            motion ? downCaret.cursorRectY + downCaret.cursorRectHeight / 2.f : top + 2};
        const std::array<float, 2> motionPoint{float(motionCaret.cursorRectX), downPoint[1]};
        const std::array<float, 2> upPoint{downPoint[0], top - 2};
        assert(motionPoint[0] - downPoint[0] > 8);
        field->restoreEditingState(base);
        frame();
        TextInputEdit preedit{};
        preedit.preeditText = std::string(20, 'M');
        preedit.hasPreedit = true;
        // Observe the real painted preedit range before starting either deferred gesture.
        field->textInputApplyEdit(preedit);
        frame();
        const auto previewStart = field->textInputState();
        preedit.preeditCursorBegin = preedit.preeditCursorEnd = int(preedit.preeditText.size());
        field->textInputApplyEdit(preedit);
        frame();
        const auto previewEnd = field->textInputState();
        assert(downPoint[0] > previewStart.cursorRectX && motionPoint[0] < previewEnd.cursorRectX);
        field->textInputResetPreedit();
        field->restoreEditingState(base);
        frame();
        assert(dispatcher.inputAreaAt(upPoint[0], upPoint[1]) != area);
        assert(dispatcher.inputAreaAt(downPoint[0], downPoint[1]) == area);
        const auto scrollOffset = viewport->scrollOffset();
        std::uint32_t serial = 50000;
        assert(!ui.prepareTouchPress());
        ui.beginPointerInteraction(downPoint[0], downPoint[1]);
        dispatcher.pointerEnter(downPoint[0], downPoint[1], ++serial);
        assert(!ui.prepareTouchPress());
        ui.beginPointerInteraction(downPoint[0], downPoint[1]);
        assert(!ui.handlePointerButton(BTN_LEFT, true, downPoint[0], downPoint[1], true));
        ++serial;
        assert(dispatcher.pointerButton(downPoint[0], downPoint[1], BTN_LEFT, true, serial,
                                        serial * 10, true));
        assert(dispatcher.pendingTouchPressArea() == area);
        assert(!area->pressed() && !dispatcher.pointerCaptured());
        if (!motion) {
            // Wayland Up uses the last position; cross the field edge below scroll slop first.
            ui.handlePointerMotion(upPoint[0], upPoint[1], true);
            dispatcher.pointerMotion(upPoint[0], upPoint[1], ++serial);
            assert(dispatcher.pendingTouchPressArea() == area);
            assert(!area->pressed() && !dispatcher.pointerCaptured());
        }
        preedit.preeditCursorBegin = preedit.preeditCursorEnd = 0;
        field->textInputApplyEdit(preedit);
        assert(field->composing() && field->textGeometryDirty());
        const auto beforeSynchronization = synchronizations;
        // No fixture update/layout intervenes: the real host callback must admit current geometry.
        if (motion) {
            assert(!ui.retiredTouch());
            ui.handlePointerMotion(motionPoint[0], motionPoint[1], true);
            assert(synchronizations > beforeSynchronization && !field->textGeometryDirty() &&
                   field->composing());
            dispatcher.pointerMotion(motionPoint[0], motionPoint[1], ++serial);
            assert(area->pressed() && dispatcher.pointerCaptured());
            assert(!field->composing() && field->cursorPosition() == 16 &&
                   field->selectionAnchor() == 3);
            assert(!ui.handlePointerButton(BTN_LEFT, false, motionPoint[0], motionPoint[1], true));
            ++serial;
            assert(dispatcher.pointerButton(motionPoint[0], motionPoint[1], BTN_LEFT, false, serial,
                                            serial * 10, true));
        } else {
            assert(!ui.handlePointerButton(BTN_LEFT, false, upPoint[0], upPoint[1], true));
            assert(synchronizations > beforeSynchronization && !field->textGeometryDirty() &&
                   field->composing());
            ++serial;
            assert(dispatcher.pointerButton(upPoint[0], upPoint[1], BTN_LEFT, false, serial,
                                            serial * 10, true));
        }
        assert(!dispatcher.pendingTouchPressArea());
        assert(!ui.consumeTouchLeave());
        dispatcher.pointerLeave();
        const auto current = field->editingState();
        const auto caret = field->textInputState();
        const auto &expectedCaret = motion ? motionCaret : baseCaret;
        const std::size_t expectedRaw = motion ? 16 : 3;
        assert(!field->composing() && !field->textGeometryDirty());
        assert(current.current.value == committed && current.current.cursorPos == expectedRaw &&
               current.current.selectionAnchor == 3);
        assert(current.history == base.history && current.history->undo == undo &&
               current.history->redo == redo);
        assert(caret.surroundingText == committed && caret.cursor == int(expectedRaw) &&
               caret.anchor == 3);
        assert(caret.cursorRectX == expectedCaret.cursorRectX &&
               caret.cursorRectY == expectedCaret.cursorRectY &&
               caret.cursorRectWidth == expectedCaret.cursorRectWidth &&
               caret.cursorRectHeight == expectedCaret.cursorRectHeight);
        assert(dispatcher.focusedArea() == area && !area->pressed() &&
               !dispatcher.pointerCaptured());
        assert(viewport->scrollOffset() == scrollOffset);
        assert(model.settings.bindings.at("complete") == committed);
        assert(model.activeBuffer == edgeBuffers[0] &&
               model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
        assert(composer->editingStateMatches(composerState));
        assert(composerState.history->undo == composerUndo &&
               composerState.history->redo == composerRedo);
        if (motion) {
            auto *otherArea = areaWithKey(ui.root(), "blastirc.settings.binding.history-next");
            assert(otherArea && visible(*otherArea));
            auto *other = dynamic_cast<Input *>(otherArea->textInputClient());
            assert(other && !other->textGeometryDirty());
            const auto otherState = other->editingState();
            const auto otherUndo = otherState.history->undo, otherRedo = otherState.history->redo;
            const auto captureCaret = caretAt(0);
            const auto otherCaret = other->textInputState();
            const std::array<float, 2> capturePoint{float(captureCaret.cursorRectX),
                                                    captureCaret.cursorRectY +
                                                        captureCaret.cursorRectHeight / 2.f};
            const std::array<float, 2> outsidePoint{
                motionPoint[0], otherCaret.cursorRectY + otherCaret.cursorRectHeight / 2.f};
            assert(std::abs(capturePoint[0] - downPoint[0]) > 8);
            assert(dispatcher.inputAreaAt(capturePoint[0], capturePoint[1]) == area);
            assert(dispatcher.inputAreaAt(outsidePoint[0], outsidePoint[1]) == otherArea);
            const auto captureWidth = field->width();
            dispatcher.pointerEnter(capturePoint[0], capturePoint[1], ++serial);
            ui.prepareMousePress();
            ui.beginPointerInteraction(capturePoint[0], capturePoint[1]);
            assert(
                !ui.handlePointerButton(BTN_LEFT, true, capturePoint[0], capturePoint[1], false));
            ++serial;
            assert(dispatcher.pointerButton(capturePoint[0], capturePoint[1], BTN_LEFT, true,
                                            serial, serial * 10, false));
            assert(area->pressed() && dispatcher.pointerCaptured());
            field->textInputApplyEdit(preedit);
            // Paint the preview first; the unframed focus loss below then invalidates that cache.
            frame();
            assert(field->composing() && !field->textGeometryDirty() && area->pressed() &&
                   dispatcher.pointerCaptured());
            dispatcher.setFocus(otherArea);
            assert(dispatcher.focusedArea() == otherArea && area->pressed() &&
                   dispatcher.pointerCaptured());
            assert(!field->composing() && field->textGeometryDirty() &&
                   !other->textGeometryDirty());
            // Focus loss dirtied the captured editor; neither focus nor this hit point owns the
            // drag.
            ui.handlePointerMotion(outsidePoint[0], outsidePoint[1], false);
            assert(!field->textGeometryDirty() && field->width() == captureWidth);
            assert(dispatcher.inputAreaAt(outsidePoint[0], outsidePoint[1]) != area);
            dispatcher.pointerMotion(outsidePoint[0], outsidePoint[1], ++serial);
            const auto dragged = field->editingState();
            assert(dragged.current.value == committed && dragged.current.cursorPos == 16 &&
                   dragged.current.selectionAnchor == 0);
            assert(dragged.history == base.history && dragged.history->undo == undo &&
                   dragged.history->redo == redo);
            const auto draggedCaret = field->textInputState();
            assert(draggedCaret.surroundingText == committed && draggedCaret.cursor == 16 &&
                   draggedCaret.anchor == 0 && draggedCaret.cursorRectX == motionCaret.cursorRectX);
            assert(dispatcher.focusedArea() == otherArea && other->editingStateMatches(otherState));
            assert(otherState.history->undo == otherUndo && otherState.history->redo == otherRedo);
            assert(
                !ui.handlePointerButton(BTN_LEFT, false, outsidePoint[0], outsidePoint[1], false));
            ++serial;
            assert(dispatcher.pointerButton(outsidePoint[0], outsidePoint[1], BTN_LEFT, false,
                                            serial, serial * 10, false));
            assert(!area->pressed() && !dispatcher.pointerCaptured());
            assert(field->editingStateMatches(dragged) && dispatcher.focusedArea() == otherArea);
            assert(model.settings.bindings.at("complete") == committed);
            assert(composer->editingStateMatches(composerState));
            assert(composerState.history->undo == composerUndo &&
                   composerState.history->redo == composerRedo);
        }
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
}

void animatedHistoryFooterCheck() {
    using namespace blast;
    auto &motion = MotionService::instance();
    const bool oldEnabled = motion.enabled();
    const float oldSpeed = motion.speed();
    motion.setEnabled(true);
    motion.setSpeed(1);
    struct FooterCase {
        MessageLayout layout;
        float zoom, messageZoom;
    };
    for (const auto &[layout, zoom, messageZoom] :
         {FooterCase{MessageLayout::Bubbles, 1, 1}, FooterCase{MessageLayout::Irc, 1.6f, 1},
          FooterCase{MessageLayout::Stacked, 1, 1.6f},
          FooterCase{MessageLayout::Bubbles, 1.6f, 1.6f}}) {
        auto model = edgeModel();
        model.settings.scale = zoom;
        model.settings.messageScale = messageZoom;
        model.settings.typingReceive = true;
        model.settings.reducedMotion = false;
        model.settings.fx = FxLevel::Full;
        auto &buffer = model.buffers.at(edgeBuffers[0]);
        const std::string draft = zoom > 1 ? "first draft\nsecond row" : edgeDrafts[0];
        buffer.draft = draft;
        model.settings.messageLayouts[buffer.id] = layout;
        constexpr int historyRows = 160;
        const auto tailText = "Footer history " + std::to_string(historyRows - 1);
        const auto olderText = "Footer history " + std::to_string(historyRows - 10);
        for (int i = 0; i < historyRows; ++i) {
            Message message;
            message.id = message.text = "Footer history " + std::to_string(i);
            message.nick = "HistoryPeer";
            buffer.messages.push_back(std::move(message));
        }
        Theme theme;
        theme.update(model);
        Clipboard clipboard;
        PangoRenderer renderer;
        AnimationManager animations;
        InputDispatcher dispatcher;
        {
            Ui ui(model, clipboard);
            ui.root().setAnimationManager(&animations);
            dispatcher.setSceneRoot(&ui.root());
            ui.setInputDispatcher(dispatcher);
            ui.setWindowActive(true);
            const auto frame = [&](float width = 1400.f) {
                ui.update(width * zoom, 1000 * zoom, 1);
                ui.root().layout(renderer);
            };
            const auto advance = [&](unsigned milliseconds) {
                g_usleep(milliseconds * 1000);
                animations.tick(0);
                ui.root().layout(renderer);
            };
            const auto rect = [](Node &node) {
                float left, top, right, bottom;
                Node::transformedBounds(&node, left, top, right, bottom);
                return std::array{left, top, right, bottom};
            };
            const auto nearRect = [](const std::array<float, 4> &actual,
                                     const std::array<float, 4> &expected) {
                for (size_t i = 0; i < actual.size(); ++i)
                    if (std::abs(actual[i] - expected[i]) >= .1f)
                        return false;
                return true;
            };
            frame();
            auto *input = inputWithText(ui.root(), draft);
            assert(input);
            auto *pane = paneFor(*input);
            auto *transcript = visibleNode<TranscriptView>(*pane);
            auto *history = transcript ? visibleNode<ScrollView>(*transcript) : nullptr;
            assert(transcript && history);
            Node *replyCard = nullptr;
            if (messageZoom > 1) {
                auto *plus = composerControl(*pane, ":plus");
                assert(plus);
                click(dispatcher, *plus);
                frame();
            }
            if (zoom > 1) {
                dispatcher.setFocus(input->inputArea());
                assert(transcript->navigateMessage(-1));
                const auto target = transcript->selectedMessage();
                assert(target && transcript->replyToMessage(*target));
                frame();
                replyCard = composerControl(*pane, ":reply-cancel");
                while (replyCard && !labelWithText(*replyCard, buffer.messages.back().text))
                    replyCard = replyCard->parent();
                assert(replyCard && visible(*replyCard));
            }
            auto selected = input->editingState();
            selected.current.cursorPos = 8;
            selected.current.selectionAnchor = 2;
            input->restoreEditingState(selected);
            dispatcher.setFocus(input->inputArea());
            input->textInputApplyEdit({.commitText = {},
                                       .preeditText = "猫",
                                       .preeditCursorBegin = 3,
                                       .preeditCursorEnd = 3,
                                       .hasPreedit = true});
            frame();
            const auto document = input->editingState();
            const auto undo = document.history->undo, redo = document.history->redo;
            const auto caret = input->textInputState();
            const auto inputRect = rect(*input), historyRect = rect(*history);
            const auto replyRect = replyCard ? rect(*replyCard) : std::array<float, 4>{};
            Node *composer = input;
            while (composer->parent() != pane)
                composer = composer->parent();
            const auto composerRect = rect(*composer);
            const auto viewport = history->contentViewportHeight();
            const auto bodyRect = [&](std::string_view value) {
                TextNode *found = nullptr;
                const auto visit = [&](auto &&self, Node &node) -> void {
                    if (!visible(node))
                        return;
                    if (auto *text = dynamic_cast<TextNode *>(&node);
                        text && text->text().contains(value))
                        found = text;
                    for (const auto &child : node.children())
                        self(self, *child);
                };
                visit(visit, *transcript);
                assert(found);
                return rect(*found);
            };
            const auto unchanged = [&] {
                assert(nearRect(rect(*composer), composerRect));
                assert(nearRect(rect(*input), inputRect));
                assert(nearRect(rect(*history), historyRect));
                if (replyCard) {
                    assert(nearRect(rect(*replyCard), replyRect));
                    assert(std::abs(composerRect[1] - replyRect[3] - 4 * zoom) < .1f);
                }
                assert(history->contentViewportHeight() == viewport);
                assert(dispatcher.focusedArea() == input->inputArea() && input->composing());
                assert(input->editingStateMatches(document));
                assert(document.history->undo == undo && document.history->redo == redo);
                assert(buffer.draft == draft);
                const auto actual = input->textInputState();
                assert(actual.cursorRectX == caret.cursorRectX &&
                       actual.cursorRectY == caret.cursorRectY &&
                       actual.cursorRectWidth == caret.cursorRectWidth &&
                       actual.cursorRectHeight == caret.cursorRectHeight);
            };
            assert(transcript->scrollToBoundary(true));
            frame();
            assert(std::abs(history->scrollOffset() - history->maxScrollOffset()) < .1f);
            float idle = history->maxScrollOffset();
            assert(idle >
                   typingIndicatorHeight(renderer, zoom, messageTextSize(model.settings, buffer)));
            const auto tail = bodyRect(tailText);
            const auto extent = [&] { return history->maxScrollOffset() - idle; };
            const auto tailMoved = [&](float height) {
                assert(std::abs(bodyRect(tailText)[1] - tail[1] + height) < .1f);
                assert(std::abs(history->scrollOffset() - history->maxScrollOffset()) < .1f);
                unchanged();
            };
            for (const auto *nick : {"TypingAlice", "TypingBob", "TypingCarol", "TypingDave"})
                buffer.typing[nick] = model.now;
            frame();
            assert(std::abs(extent()) < .1f);
            const auto composerKey = std::string(input->inputArea()->tabFocusKey());
            const auto paneKey = composerKey.substr(9, composerKey.rfind(':') - 9);
            auto *overflow = areaWithKey(ui.root(), "transcript:" + paneKey + ":typing-overflow");
            assert(overflow);
            const auto concealedOverflow = [&] {
                const auto point = pointerPoint(*overflow);
                assert(dispatcher.inputAreaAt(point[0], point[1]) != overflow);
                assert(!dispatcher.pointerCaptured());
                assert(!dispatcher.cycleTabFocusInSubtree(overflow->parent(), false));
                assert(!dispatcher.cycleTabFocusInSubtree(overflow->parent(), true));
                auto *last = labelWithText(ui.root(), "TypingDave");
                assert(!last || !visible(*last));
                unchanged();
            };
            concealedOverflow();
            advance(40);
            const float growing = extent();
            assert(growing > .1f);
            tailMoved(growing);
            concealedOverflow();
            buffer.typing["TypingEve"] = model.now;
            frame();
            assert(std::abs(extent() - growing) < .1f);
            buffer.typing.clear();
            frame();
            assert(std::abs(extent() - growing) < .1f);
            advance(40);
            const float shrinking = extent();
            assert(shrinking > 0 && shrinking < growing);
            tailMoved(shrinking);
            for (const auto *nick : {"TypingAlice", "TypingBob", "TypingCarol", "TypingDave"})
                buffer.typing[nick] = model.now;
            frame();
            assert(std::abs(extent() - shrinking) < .1f);
            advance(250);
            const float expanded = extent();
            assert(expanded > growing);
            tailMoved(expanded);
            buffer.typing["TypingEve"] = model.now;
            frame();
            assert(std::abs(extent() - expanded) < .1f);
            const auto overflowPoint = pointerPoint(*overflow);
            assert(dispatcher.inputAreaAt(overflowPoint[0], overflowPoint[1]) == overflow);
            click(dispatcher, *overflow);
            frame();
            auto *last = labelWithText(ui.root(), "TypingDave");
            assert(last && visible(*last));
            unchanged();
            history->setScrollOffset(history->maxScrollOffset() - 300 * zoom);
            frame();
            assert(history->scrollOffset() < history->maxScrollOffset() - 1);
            last = labelWithText(ui.root(), "TypingDave");
            assert(!last || !visible(*last));
            concealedOverflow();
            const auto older = bodyRect(olderText);
            const float olderOffset = history->scrollOffset();
            for (const bool active : {false, true, false}) {
                buffer.typing.clear();
                if (active)
                    buffer.typing["TypingAlice"] = model.now;
                frame();
                advance(250);
                assert(nearRect(bodyRect(olderText), older));
                assert(std::abs(history->scrollOffset() - olderOffset) < .1f);
                assert(history->scrollOffset() < history->maxScrollOffset() - 1);
                unchanged();
            }
            assert(transcript->scrollToBoundary(true));
            frame();
            tailMoved(0);
            assert(buffer.typing.empty());
            idle = history->maxScrollOffset();
            motion.setSpeed(.25f);
            buffer.typing["TypingAlice"] = model.now;
            frame();
            advance(60);
            const float slowGrow = extent();
            assert(slowGrow > 0 && slowGrow < expanded);
            motion.setSpeed(4);
            ui.root().layout(renderer);
            assert(std::abs(extent() - slowGrow) < .1f);
            advance(80);
            assert(std::abs(extent() - expanded) < .1f);
            tailMoved(expanded);
            motion.setSpeed(1);
            frame();
            buffer.typing.clear();
            frame();
            advance(40);
            const float fastShrink = extent();
            assert(fastShrink > 0 && fastShrink < expanded);
            motion.setSpeed(.1f);
            ui.root().layout(renderer);
            assert(std::abs(extent() - fastShrink) < .1f);
            advance(250);
            const float slowShrink = extent();
            assert(slowShrink > 0 && slowShrink < fastShrink);
            tailMoved(slowShrink);
            motion.setSpeed(4);
            ui.root().layout(renderer);
            advance(80);
            assert(std::abs(extent()) < .1f);
            motion.setSpeed(1);
            for (const bool reduced : {false, true}) {
                model.settings.fx = FxLevel::Full;
                model.settings.reducedMotion = false;
                buffer.typing["TypingAlice"] = model.now;
                frame();
                advance(40);
                assert(extent() > 0 && extent() < expanded);
                model.settings.reducedMotion = reduced;
                model.settings.fx = reduced ? FxLevel::Full : FxLevel::Off;
                frame();
                assert(std::abs(extent() - expanded) < .1f);
                buffer.typing.clear();
                frame();
                assert(std::abs(extent()) < .1f);
                tailMoved(0);
            }
            model.settings.fx = FxLevel::Full;
            model.settings.reducedMotion = false;
            buffer.typing["TypingAlice"] = model.now;
            frame();
            advance(40);
            motion.setEnabled(false);
            ui.root().layout(renderer);
            assert(std::abs(extent() - expanded) < .1f);
            motion.setEnabled(true);
            buffer.typing.clear();
            frame();
            advance(250);
            for (const bool doneBeforeMessage : {false, true}) {
                const float restingMaximum = history->maxScrollOffset();
                buffer.typing["TypingAlice"] = model.now;
                frame();
                advance(250);
                if (doneBeforeMessage) {
                    buffer.typing.clear();
                    frame();
                    advance(40);
                }
                const float remaining = history->maxScrollOffset() - restingMaximum;
                assert(remaining > 0);
                Message message;
                message.id = message.text =
                    doneBeforeMessage ? "Footer handoff done" : "Footer handoff active";
                message.nick = "TypingAlice";
                buffer.messages.push_back(std::move(message));
                ++buffer.messagesRevision;
                buffer.typing.clear();
                frame();
                const float handedOff = history->maxScrollOffset();
                const auto oldBody = bodyRect(tailText);
                advance(250);
                assert(std::abs(history->maxScrollOffset() - handedOff) < .1f);
                assert(nearRect(bodyRect(tailText), oldBody));
                assert(std::abs(history->scrollOffset() - handedOff) < .1f);
                unchanged();
            }
            if (layout == MessageLayout::Bubbles && zoom == 1 && messageZoom == 1)
                for (const bool own : {true, false}) {
                    const float restingMaximum = history->maxScrollOffset();
                    buffer.typing["TypingAlice"] = model.now;
                    frame();
                    advance(250);
                    buffer.typing.clear();
                    frame();
                    advance(40);
                    const float remaining = history->maxScrollOffset() - restingMaximum;
                    assert(remaining > .1f);
                    Message message;
                    message.id = message.text =
                        own ? "Footer own exclusion" : "Footer history exclusion";
                    message.nick = "TypingAlice";
                    message.own = own;
                    message.history = !own;
                    buffer.messages.push_back(std::move(message));
                    ++buffer.messagesRevision;
                    frame();
                    const float arrivalMaximum = history->maxScrollOffset();
                    const auto arrivalBody = bodyRect(tailText);
                    advance(20);
                    const float continuingMaximum = history->maxScrollOffset();
                    assert(continuingMaximum < arrivalMaximum - .1f);
                    assert(continuingMaximum > arrivalMaximum - remaining + .1f);
                    advance(250);
                    assert(std::abs(history->maxScrollOffset() - (arrivalMaximum - remaining)) <
                           .1f);
                    assert(std::abs(bodyRect(tailText)[1] - (arrivalBody[1] + remaining)) < .1f);
                    assert(std::abs(history->scrollOffset() - history->maxScrollOffset()) < .1f);
                    unchanged();
                }
            dispatcher.setFocus(nullptr);
            dispatcher.setSceneRoot(nullptr);
        }
        animations.tick(0);
        assert(!animations.hasActive());
    }
    motion.setSpeed(oldSpeed);
    motion.setEnabled(oldEnabled);
}

void typingOverflowFocusCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.settings.typingReceive = true;
    model.settings.transparency = true;
    model.settings.opacity = .3f;
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    for (const auto *nick : {"TypingAlice", "TypingBob", "TypingCarol", "TypingDave"})
        buffer.typing[nick] = model.now;
    for (int i = 0; i < 40; ++i) {
        Message message;
        message.id = message.text = "Typing overflow history " + std::to_string(i);
        message.nick = "HistoryPeer";
        buffer.messages.push_back(std::move(message));
    }
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input));
    auto selected = input->editingState();
    selected.current.cursorPos = 8;
    selected.current.selectionAnchor = 2;
    input->restoreEditingState(selected);
    dispatcher.setFocus(input->inputArea());
    input->textInputApplyEdit({.commitText = {},
                               .preeditText = "猫",
                               .preeditCursorBegin = 3,
                               .preeditCursorEnd = 3,
                               .hasPreedit = true});
    frame();
    const auto composing = input->editingState();
    const auto undo = composing.history->undo, redo = composing.history->redo;
    const auto actions = model.actions.size(), messages = buffer.messages.size();
    const std::string composerKey(input->inputArea()->tabFocusKey());
    const auto paneKey = composerKey.substr(9, composerKey.rfind(':') - 9);
    auto *overflow = areaWithKey(ui.root(), "transcript:" + paneKey + ":typing-overflow");
    assert(overflow && visible(*overflow));
    const auto unchanged = [&] {
        assert(dispatcher.focusedArea() == input->inputArea() && input->composing());
        assert(input->editingStateMatches(composing));
        assert(composing.history->undo == undo && composing.history->redo == redo);
        assert(buffer.draft == edgeDrafts[0] && model.activeBuffer == buffer.id);
        assert(model.actions.size() == actions && buffer.messages.size() == messages);
        assert(!menu.open && menu.request.menu.empty() && menu.request.options.empty());
    };
    click(dispatcher, *overflow);
    frame();
    auto *last = labelWithText(ui.root(), "TypingDave");
    assert(last && visible(*last));
    ScrollView *list = nullptr;
    for (auto *node = last->parent(); node; node = node->parent())
        if (auto *candidate = dynamic_cast<ScrollView *>(node)) {
            list = candidate;
            break;
        }
    assert(list && labelWithText(*list, "TypingAlice") && labelWithText(*list, "TypingBob") &&
           labelWithText(*list, "TypingCarol"));
    assert(std::any_of(list->parent()->children().begin(), list->parent()->children().end(),
                       [](const auto &node) {
                           auto *plate = dynamic_cast<RectNode *>(node.get());
                           return plate && plate->style().fill.a == 1.f;
                       }));
    unchanged();
    click(dispatcher, *overflow);
    frame();
    assert(!labelWithText(ui.root(), "TypingDave") ||
           !visible(*labelWithText(ui.root(), "TypingDave")));
    unchanged();
    // Explicit keyboard ownership exercises Ui routing ahead of global chat paging/cancel.
    input->textInputResetPreedit();
    auto *transcript = visibleNode<TranscriptView>(*paneFor(*input));
    auto *history = transcript ? visibleNode<ScrollView>(*transcript) : nullptr;
    assert(history && history->maxScrollOffset() > 0);
    assert(transcript->scrollToBoundary(true));
    frame();
    const float historyOffset = history->scrollOffset();
    dispatcher.setFocus(overflow);
    const auto keyboardDocument = input->editingState();
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(labelWithText(ui.root(), "TypingDave") &&
           visible(*labelWithText(ui.root(), "TypingDave")));
    for (const auto sym : std::array<std::uint32_t, 2>{XKB_KEY_Page_Down, XKB_KEY_Escape}) {
        assert(ui.handleKey({.sym = sym, .pressed = true}));
        ui.handleKey({.sym = sym, .pressed = false});
        frame();
        assert(std::abs(history->scrollOffset() - historyOffset) < .1f);
        assert(input->editingStateMatches(keyboardDocument) && buffer.draft == edgeDrafts[0]);
        assert(model.actions.size() == actions && buffer.messages.size() == messages);
    }
    assert(!labelWithText(ui.root(), "TypingDave") ||
           !visible(*labelWithText(ui.root(), "TypingDave")));
    for (const bool offscreen : {true, false}) {
        assert(transcript->scrollToBoundary(true));
        frame();
        dispatcher.setFocus(overflow);
        hostKey(ui, dispatcher, XKB_KEY_Return);
        frame();
        assert(labelWithText(ui.root(), "TypingDave") &&
               visible(*labelWithText(ui.root(), "TypingDave")));
        hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
        assert(!labelWithText(ui.root(), "TypingDave") ||
               !visible(*labelWithText(ui.root(), "TypingDave")));
        const auto point = pointerPoint(*overflow);
        assert(dispatcher.inputAreaAt(point[0], point[1]) == overflow);
        pointerButton(dispatcher, point, BTN_LEFT, true);
        assert(dispatcher.capturedArea() == overflow);
        if (offscreen)
            history->setScrollOffset(0);
        else
            buffer.typing.clear();
        frame();
        assert(!dispatcher.pointerCaptured() && !overflow->pressed());
        assert(dispatcher.focusedArea() == input->inputArea());
        assert(!dispatcher.cycleTabFocusInSubtree(overflow->parent(), false));
        assert(!dispatcher.cycleTabFocusInSubtree(overflow->parent(), true));
        dispatcher.pointerButton(point[0], point[1], BTN_LEFT, false, 60002, 600020, false);
        frame();
        assert(!labelWithText(ui.root(), "TypingDave") ||
               !visible(*labelWithText(ui.root(), "TypingDave")));
        assert(input->editingStateMatches(keyboardDocument));
        assert(!menu.open && !dispatcher.pointerCaptured());
    }
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void commandShortcutCheck() {
    using namespace blast;
    auto model = edgeModel();
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    for (const auto *name : {"/join", "/quit", "mark-read"})
        assert(model.settings.bindings.at(name).empty());
    model.settings.bindings["/join"] = "C-F9";
    model.settings.bindings["/quit"] = "C-F10";
    model.settings.bindings["mark-read"] = "C-F11";
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input));
    auto *tool = headerTool(*input, "Search conversation");
    assert(tool && visible(*tool));
    const auto &buffer = model.buffers.at(edgeBuffers[0]);
    const auto actions = model.actions.size();
    for (const auto &[key, prefill] :
         {std::pair{XKB_KEY_F9, "/join "}, std::pair{XKB_KEY_F10, "/quit "}}) {
        auto *source = key == XKB_KEY_F9 ? input->inputArea() : tool;
        dispatcher.setFocus(source);
        assert(dispatcher.focusedArea() == source);
        hostKey(ui, dispatcher, key, KeyMod::Ctrl);
        frame();
        assert(input->value() == prefill && buffer.draft == prefill &&
               input->cursorPosition() == input->value().size());
        assert(dispatcher.focusedArea() == input->inputArea());
        assert(model.actions.size() == actions && !model.quit);
        hostKey(ui, dispatcher, XKB_KEY_slash, KeyMod::Ctrl);
        frame();
        assert(input->value() == edgeDrafts[0] && buffer.draft == edgeDrafts[0]);
        assert(model.actions.size() == actions && !model.quit);
    }
    dispatcher.setFocus(tool);
    assert(dispatcher.focusedArea() == tool);
    hostKey(ui, dispatcher, XKB_KEY_F11, KeyMod::Ctrl);
    frame();
    assert(model.actions.size() == actions + 1 && model.actions.back().type == "read" &&
           model.actions.back().buffer == edgeBuffers[0]);
    assert(dispatcher.focusedArea() == tool && input->value() == edgeDrafts[0]);
    dispatcher.setFocus(input->inputArea());
    for (const auto *collision : {" c-f9 ", "C-F9 C-F8"}) {
        model.settings.bindings["/quit"] = collision;
        hostKey(ui, dispatcher, XKB_KEY_F9, KeyMod::Ctrl);
        if (std::string_view(collision).ends_with("C-F8"))
            hostKey(ui, dispatcher, XKB_KEY_F8, KeyMod::Ctrl);
        frame();
        assert(input->value() == edgeDrafts[0] && buffer.draft == edgeDrafts[0] && !model.quit);
    }
    model.settings.bindings["/quit"] = "Super-F9";
    model.settings.bindings["/join"] = "S-F9";
    hostKey(ui, dispatcher, XKB_KEY_F9, KeyMod::Shift);
    frame();
    assert(input->value() == "/join " && !model.quit);
    hostKey(ui, dispatcher, XKB_KEY_F9, KeyMod::Super);
    frame();
    assert(input->value() == "/quit " && !model.quit);
    model.settings.bindings["/join"] = "C-Return";
    hostKey(ui, dispatcher, XKB_KEY_Return, KeyMod::Ctrl);
    frame();
    assert(input->value() == "/join " && model.actions.size() == actions + 1);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void findAnythingNativeCheck() {
    using namespace blast;
    auto model = edgeModel();
    constexpr auto remoteId = "remote/#review";
    model.servers.front().alias = "NetworkA";
    ServerConfig remote;
    remote.name = "remote";
    remote.alias = "NetworkB";
    remote.host = "example.invalid";
    model.servers.push_back(std::move(remote));
    model.networks["remote"].nick = "Me";
    constexpr std::array targets{"#review", "#review-archive", "#r-e-v-i-e-w"};
    for (std::size_t i = 0; i < targets.size(); ++i) {
        auto &buffer = model.buffers.at(edgeBuffers[i]);
        buffer.target = targets[i];
        buffer.kind = "channel";
        buffer.joined = true;
    }
    auto &duplicate = model.buffers[remoteId];
    duplicate.id = remoteId;
    duplicate.server = "remote";
    duplicate.target = "#review";
    duplicate.kind = "channel";
    duplicate.joined = true;
    model.buffers.at(edgeBuffers[3]).target = "review-toggle-people";

    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    WindowActions actions{};
    actions.synchronizeLayout = [&] {
        frame();
        return true;
    };
    ui.setWindowActions(std::move(actions));
    frame();
    ui.execute("buffer:" + std::string(remoteId));
    frame();
    ui.execute("buffer:" + std::string(edgeBuffers[2]));
    frame();

    const auto press = [&](std::uint32_t key) {
        hostKey(ui, dispatcher, key);
        frame();
    };
    const auto enter = [&] { press(XKB_KEY_Return); };
    const auto queryFor = [&](std::string_view title, std::string_view text) {
        frame();
        auto *focus = dispatcher.focusedArea();
        auto *query = focus ? dynamic_cast<Input *>(focus->textInputClient()) : nullptr;
        assert(query && visible(*query) && query->value().empty());
        auto *heading = labelWithText(*query->parent(), title);
        assert(heading && visible(*heading));
        if (!text.empty()) {
            assert(query->insertText(std::string(text)));
            frame();
            assert(query->value() == text);
        }
        return query;
    };
    const auto open = [&](std::string_view text) {
        hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
        return queryFor("Find Anything", text);
    };
    const auto searches = [&] {
        return std::ranges::count_if(model.actions,
                                     [](const Action &a) { return a.type == "global-search"; });
    };
    constexpr auto localRow = "#review  ·  NetworkA";
    constexpr auto remoteRow = "#review  ·  NetworkB";
    constexpr auto prefixRow = "#review-archive  ·  NetworkA";
    constexpr auto fuzzyRow = "#r-e-v-i-e-w  ·  NetworkA";
    constexpr auto dmRow = "review-toggle-people  ·  NetworkA";
    constexpr auto historyRow = "Search messages for “review”";

    auto *query = open("");
    enter();
    assert(!visible(*query) && model.activeBuffer == edgeBuffers[2] && searches() == 0);
    assert(model.buffers.at(edgeBuffers[2]).draft == edgeDrafts[2]);

    query = open("review");
    const auto rank = [&](std::string_view caption) {
        auto *row = labelWithText(*query->parent(), caption);
        assert(row && visible(*row));
        return pointerPoint(*row)[1];
    };
    // Both exact hits beat the newer fuzzy hit; the more recently visited duplicate wins.
    assert(rank(remoteRow) < rank(localRow));
    assert(rank(localRow) < rank(prefixRow) && rank(prefixRow) < rank(fuzzyRow));
    assert(rank(fuzzyRow) < rank(historyRow) && rank(dmRow) < rank(historyRow) && searches() == 0);
    enter();
    assert(!visible(*query) && model.activeBuffer == remoteId && searches() == 0);

    query = open("review NetworkA");
    assert(!visibleLabelContaining(*query->parent(), remoteRow));
    enter();
    assert(!visible(*query) && model.activeBuffer == edgeBuffers[0]);

    query = open("#review");
    assert(rank(localRow) < rank(fuzzyRow) && !visibleLabelContaining(*query->parent(), dmRow));
    assert(!visibleLabelContaining(*query->parent(), "Search messages for"));
    press(XKB_KEY_Escape);
    query = open("@review");
    assert(visibleLabelContaining(*query->parent(), dmRow));
    assert(!visibleLabelContaining(*query->parent(), localRow) &&
           !visibleLabelContaining(*query->parent(), remoteRow));
    enter();
    assert(!visible(*query) && model.activeBuffer == edgeBuffers[3]);

    const auto people = model.settings.peopleMode;
    query = open(">toggle-people");
    assert(visibleLabelContaining(*query->parent(), "Toggle People") &&
           !visibleLabelContaining(*query->parent(), dmRow));
    enter();
    assert(!visible(*query) && model.settings.peopleMode != people);

    const bool timestamps = model.settings.timestamps;
    query = open("settings: show timestamps");
    assert(visibleLabelContaining(*query->parent(), "Show timestamps"));
    enter();
    auto *dialogs = visibleNode<Dialogs>(ui.root());
    assert(!visible(*query) && dialogs && dialogs->settingsOpen());
    auto *caption = labelWithText(*dialogs, "Show timestamps");
    auto *toggle = caption ? visibleNode<Toggle>(*caption->parent()) : nullptr;
    auto *toggleArea = toggle ? visibleNode<InputArea>(*toggle) : nullptr;
    assert(toggleArea && dispatcher.focusedArea() == toggleArea);
    assert(toggle->checked() == timestamps && model.settings.timestamps == timestamps);
    press(XKB_KEY_Escape);
    assert(!dialogs->settingsOpen());

    query = open("show timestamps");
    enter();
    assert(!visible(*query) && dialogs->settingsOpen() && model.settings.timestamps == timestamps);
    press(XKB_KEY_Escape);

    query = open("messages: ");
    enter();
    assert(visible(*query) && searches() == 0);
    press(XKB_KEY_Escape);

    query = open("messages:  review  ");
    assert(visibleLabelContaining(*query->parent(), historyRow) &&
           visibleCount<Button>(*query->parent()) == 1 && searches() == 0);
    enter();
    assert(!visible(*query) && searches() == 1);
    const auto search = std::ranges::find_if(
        model.actions, [](const Action &a) { return a.type == "global-search"; });
    assert(search->text == "review" && search->buffer.empty() && search->extra.empty() &&
           search->attributes.empty());

    query = open("zqx-none");
    assert(visibleLabelContaining(*query->parent(), "Search messages for “zqx-none”") &&
           searches() == 1);
    enter();
    assert(!visible(*query) && searches() == 2 &&
           std::ranges::any_of(model.actions, [](const Action &a) {
               return a.type == "global-search" && a.text == "zqx-none";
           }));

    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Ctrl, 'x');
    hostKey(ui, dispatcher, XKB_KEY_b, 0, 'b');
    query = queryFor("Chats", "toggle-people");
    assert(visibleLabelContaining(*query->parent(), dmRow) &&
           !visibleLabelContaining(*query->parent(), "Toggle People") &&
           !visibleLabelContaining(*query->parent(), "Search messages for"));
    enter();
    assert(!visible(*query) && model.activeBuffer == edgeBuffers[3] && searches() == 2);

    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void unicodeChordCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.settings.bindings["jump-channel"] = "C-x S-É";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.update(1600, 1000, 1);
    ui.root().layout(renderer);
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input));
    dispatcher.setFocus(input->inputArea());
    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Ctrl);
    hostKey(ui, dispatcher, XKB_KEY_Eacute, KeyMod::Shift, 0x00c9);
    auto *jump = areaWithKey(ui.root(), "channel-jump");
    assert(jump && visible(*jump) && dispatcher.focusedArea() == jump);
    assert(input->value() == edgeDrafts[0] && model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void ordinaryTypingFocusCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.settings.bindings["settings"] = "z";
    model.settings.bindings["toggle-people"] = "c-x q";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input));
    const std::string composerKey(input->inputArea()->tabFocusKey());
    const auto paneKey = composerKey.substr(9, composerKey.rfind(':') - 9);
    auto *transcript = areaWithKey(ui.root(), "transcript:" + paneKey + ":keyboard");
    auto *tool = headerTool(*input, "Search conversation");
    assert(transcript && visible(*transcript) && tool && visible(*tool));
    assert(input->replaceRange(0, input->value().size(), ""));
    for (auto *origin : {transcript, tool}) {
        dispatcher.setFocus(origin);
        hostKey(ui, dispatcher, XKB_KEY_A, KeyMod::Shift, 'A');
        assert(dispatcher.focusedArea() == input->inputArea());
    }
    dispatcher.setFocus(nullptr);
    hostKey(ui, dispatcher, 0x0100732b, KeyMod::Shift, U'猫');
    // Held-key repeats traverse the same host path without an intervening release.
    dispatcher.setFocus(transcript);
    for (int repeat = 0; repeat < 3; ++repeat) {
        const InputArea::KeyData event{.sym = XKB_KEY_b, .utf32 = 'b', .pressed = true};
        if (!ui.handleKey(event))
            dispatcher.keyEvent(event.sym, event.utf32, event.modifiers, event.pressed);
    }
    if (!ui.handleKey({.sym = XKB_KEY_b, .utf32 = 'b', .pressed = false}))
        dispatcher.keyEvent(XKB_KEY_b, 'b', 0, false);
    assert(input->value() == "AA猫bbb");
    frame();
    assert(model.buffers.at(edgeBuffers[0]).draft == input->value());
    const auto draft = input->value();
    dispatcher.setFocus(transcript);
    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Ctrl, 'x');
    hostKey(ui, dispatcher, XKB_KEY_q, 0, 'q');
    frame();
    assert(model.settings.peopleMode == SidebarMode::Expanded && input->value() == draft);
    dispatcher.setFocus(transcript);
    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Ctrl, 'x');
    hostKey(ui, dispatcher, XKB_KEY_v, 0, 'v');
    assert(input->value() == draft && dispatcher.focusedArea() == transcript);
    // A configured ordinary single key wins before the composer fallback.
    hostKey(ui, dispatcher, XKB_KEY_z, 0, 'z');
    frame();
    auto *dialogs = visibleNode<Dialogs>(ui.root());
    assert(dialogs && dialogs->settingsOpen() && input->value() == draft);
    dispatcher.setFocus(nullptr);
    hostKey(ui, dispatcher, XKB_KEY_a, 0, 'a');
    assert(dispatcher.focusedArea() != input->inputArea() && input->value() == draft);
    ui.execute("settings");
    frame();
    auto *searchArea = areaWithKey(ui.root(), "sidebar-search");
    auto *search = searchArea ? dynamic_cast<Input *>(searchArea->textInputClient()) : nullptr;
    assert(search && visible(*search));
    dispatcher.setFocus(searchArea);
    hostKey(ui, dispatcher, XKB_KEY_a, 0, 'a');
    assert(dispatcher.focusedArea() == searchArea && search->value() == "a" &&
           input->value() == draft);
    search->setValue("");
    // Native Space activation opens search instead of entering a space in chat.
    dispatcher.setFocus(tool);
    hostKey(ui, dispatcher, XKB_KEY_space, 0, ' ');
    frame();
    assert(dialogs->active() && !dialogs->settingsOpen() && input->value() == draft);
    hostKey(ui, dispatcher, XKB_KEY_a, 0, 'a');
    assert(dispatcher.focusedArea() != input->inputArea() && input->value() == draft);
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    dispatcher.setFocus(transcript);
    assert(!ui.handleKey(
        {.sym = XKB_KEY_dead_acute, .utf32 = 0x00b4, .pressed = true, .preedit = true}));
    assert(dispatcher.focusedArea() == transcript && input->value() == draft);
    // Hidden utility-view composers cannot be a fallback destination.
    for (const std::string kind : {"search", "mentions"}) {
        auto &utility = model.buffers["test/typing-" + kind];
        utility.id = "test/typing-" + kind;
        utility.server = "test";
        utility.kind = kind;
        utility.target = kind;
        utility.draft = "retained utility draft";
        ui.execute("buffer:" + utility.id);
        frame();
        dispatcher.setFocus(nullptr);
        hostKey(ui, dispatcher, XKB_KEY_a, 0, 'a');
        assert(!dispatcher.focusedArea() && utility.draft == "retained utility draft");
    }
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void tightSearchFocusCheck() {
    using namespace blast;
    for (const bool peopleAction : {false, true}) {
        auto model = edgeModel();
        const std::string target = "#header-overflow-with-a-long-conversation-name";
        const std::string origin = "test/" + target;
        auto &buffer = model.buffers[origin];
        buffer.id = origin;
        buffer.server = "test";
        buffer.target = target;
        buffer.kind = "channel";
        buffer.joined = true;
        buffer.draft = edgeDrafts[0];
        Nick bob{};
        bob.name = "Bob";
        buffer.nicks.push_back(std::move(bob));
        model.activeBuffer = origin;
        model.settings.workspace["native_navigation_mode"] = "compact";
        model.settings.messageFont = "monospace";
        model.settings.uiFont = "sans-serif";
        Clipboard clipboard;
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        MenuHost menu;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        ui.root().setPopupContext(&menu);
        const auto frame = [&](float width, float height) {
            ui.update(width, height, 1);
            ui.root().layout(renderer);
        };
        const auto wide = [&] {
            model.settings.scale = 1;
            theme.update(model);
            frame(1600, 1000);
        };
        const auto tight = [&] {
            model.settings.scale = 2;
            theme.update(model);
            frame(720, 480);
        };
        wide();
        auto *input = inputWithText(ui.root(), edgeDrafts[0]);
        assert(input && visible(*input));
        auto *header = headerFor(*input);
        auto *tool = headerTool(*input, peopleAction ? "People" : "Search conversation");
        auto *more = headerTool(*input, "More conversation actions");
        assert(visible(*header) && visible(*tool) && visible(*more));
        auto *title = labelWithText(*header, target);
        assert(title && visible(*title));
        assert(title->font().family == model.settings.messageFont);
        auto *appTitle = visibleLabelContaining(ui.root(), "BlastIRC ▾");
        assert(appTitle && appTitle->font().family == model.settings.uiFont);
        const auto titleWidth = [&] {
            return static_cast<Renderer &>(renderer)
                .measureText(target, title->fontSize(), title->font())
                .width;
        };
        assert(title->width() + .5f >= titleWidth());
        if (!peopleAction) {
            // Moving mentions into More must preserve focus and the same source-bound action.
            auto &retained = model.mentionSources[origin];
            retained.id = origin;
            retained.kind = buffer.kind;
            retained.server = buffer.server;
            retained.target = target;
            auto &mention = retained.messages.emplace_back();
            mention.id = "narrow-header-mention";
            mention.nick = "Bob";
            mention.mention = true;
            buffer.unread = 1;
            wide();
            auto *older = areaWithTooltip(*header, "Older mention");
            assert(older && visible(*older));
            dispatcher.setFocus(older);
            tight();
            assert(!visible(*older) && dispatcher.focusedArea() == more);
            nativeKey(ui, dispatcher, XKB_KEY_Return);
            tight();
            assert(menu.open);
            const auto before = model.actions.size();
            menu.select("Older mention");
            tight();
            assert(std::count_if(model.actions.begin() + before, model.actions.end(),
                                 [&](const Action &action) {
                                     return action.type == "source-jump" &&
                                            action.buffer == origin && action.text == mention.id;
                                 }) == 1);
            dispatcher.setFocus(input->inputArea());
            TextInputEdit preedit{};
            preedit.hasPreedit = true;
            preedit.preeditText = "draft";
            preedit.preeditCursorBegin = preedit.preeditCursorEnd = 5;
            static_cast<TextInputClient &>(*input).textInputApplyEdit(preedit);
            tight();
            const auto composing = input->editingState();
            assert(input->composing());
            click(dispatcher, *more);
            assert(menu.open && dispatcher.focusedArea() == input->inputArea());
            const auto prior = model.actions.size();
            menu.select("Mark conversation read (1 mention)");
            tight();
            assert(input->editingStateMatches(composing) &&
                   dispatcher.focusedArea() == input->inputArea());
            assert(std::count_if(model.actions.begin() + prior, model.actions.end(),
                                 [&](const Action &action) {
                                     return action.type == "read" && action.buffer == origin;
                                 }) == 1);
            preedit.preeditText.clear();
            preedit.preeditCursorBegin = preedit.preeditCursorEnd = 0;
            static_cast<TextInputClient &>(*input).textInputApplyEdit(preedit);
            model.mentionSources.erase(origin);
            buffer.unread = 0;
            wide();
            assert(!visible(*older) && input->value() == edgeDrafts[0]);
        }
        dispatcher.setFocus(tool);
        tight();
        assert(visible(*header) && visible(*more));
        assert(visible(*title) && title->width() > 0 && title->width() < titleWidth() &&
               title->ellipsize() == TextEllipsize::End);
        assert(pointerPoint(*title)[0] + .75f * title->width() <
               pointerPoint(*more)[0] - .25f * more->width());
        auto *identity = dynamic_cast<InputArea *>(title->parent());
        assert(identity);
        const auto hint = identity->tooltipContent();
        const auto *fullName = std::get_if<std::string>(&hint);
        assert(fullName && fullName->starts_with(target));
        const bool directTool = visible(*tool);
        assert(dispatcher.focusedArea() == (directTool ? tool : more));
        assert(model.activeBuffer == origin && visibleCount<TranscriptView>(ui.root()) == 1);
        // The first Enter activates the surviving focused action, whether direct or overflowed.
        nativeKey(ui, dispatcher, XKB_KEY_Return);
        frame(720, 480);
        assert(menu.open == !directTool);
        Dialogs *dialogs = nullptr;
        for (const auto &child : ui.root().children())
            if (auto *candidate = dynamic_cast<Dialogs *>(child.get()))
                dialogs = candidate;
        assert(dialogs);
        if (peopleAction) {
            if (menu.open)
                menu.select(commandLabel(
                    model,
                    sidebarModeToggleLabel("People", SidebarMode::Hidden, SidebarMode::Hidden),
                    "toggle-people"));
            frame(720, 480);
            assert(model.settings.peopleMode == SidebarMode::Expanded && !dialogs->active());
            wide();
            assert(visibleCount<People>(ui.root()) == 1);
            auto *member = memberRow(ui.root(), "Bob");
            assert(member && visible(*member));
            ui.execute("toggle-people");
            ui.execute("toggle-people");
            frame(1600, 1000);
        } else {
            if (menu.open)
                menu.select(commandLabel(model, commandDisplayName("search"), "search"));
            frame(720, 480);
            assert(dialogs->active() && visible(*dialogs) && !dialogs->settingsOpen());
            auto *query = dispatcher.focusedArea()
                              ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                              : nullptr;
            assert(query && query != input && visible(*query));
            TextInputEdit edit{};
            edit.commitText = "responsive header query";
            edit.hasCommitText = true;
            static_cast<TextInputClient &>(*query).textInputApplyEdit(edit);
            const auto firstAction = model.actions.size();
            nativeKey(ui, dispatcher, XKB_KEY_Return);
            frame(720, 480);
            assert(!dialogs->active());
            assert(std::count_if(model.actions.begin() + firstAction, model.actions.end(),
                                 [&](const Action &action) {
                                     return action.type == "search" && action.buffer == origin &&
                                            action.text == "responsive header query";
                                 }) == 1);
            wide();
        }
        assert(visible(*tool) && model.settings.peopleMode == SidebarMode::Hidden &&
               !dialogs->active());
        std::uint32_t serial = 20000;
        const auto nativeButton = [&](const std::array<float, 2> &point, bool pressed) {
            ++serial;
            if (pressed)
                ui.beginPointerInteraction(point[0], point[1]);
            if (ui.handlePointerButton(BTN_LEFT, pressed, point[0], point[1], false))
                return;
            const bool handled = dispatcher.pointerButton(point[0], point[1], BTN_LEFT, pressed,
                                                          serial, serial * 10, false);
            if (pressed)
                assert(handled);
        };
        dispatcher.setFocus(tool);
        nativeButton(pointerPoint(*tool), true);
        assert(tool->pressed() && dispatcher.pointerCaptured());
        tight();
        assert(dispatcher.focusedArea() == (visible(*tool) ? tool : more));
        if (!visible(*tool))
            assert(!tool->pressed());
        // Layout cancels hidden controls; the host retires dispatcher capture on the next pointer
        // event. Verify capture retirement after the real host release path below, not mid-frame.
        // A retained action may still own the press; release outside so resizing cannot activate
        // it.
        nativeButton({-10, -10}, false);
        assert(!tool->pressed() && !dispatcher.pointerCaptured());
        frame(720, 480);
        assert(!dialogs->active() && model.settings.peopleMode == SidebarMode::Hidden &&
               !menu.open);
        assert(model.activeBuffer == origin && buffer.draft == edgeDrafts[0]);
        dispatcher.setFocus(more);
        nativeKey(ui, dispatcher, XKB_KEY_Return);
        assert(menu.open);
        const auto firstAction = model.actions.size();
        menu.select("Load older messages");
        frame(720, 480);
        assert(std::count_if(model.actions.begin() + firstAction, model.actions.end(),
                             [&](const Action &action) {
                                 return action.type == "history" && action.buffer == origin;
                             }) == 1);
        assert(dispatcher.focusedArea() && visible(*dispatcher.focusedArea()));
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
}

void channelTopicCheck() {
    using namespace blast;
    auto model = edgeModel();
    auto &channel = model.buffers.at(edgeBuffers[0]);
    channel.kind = "channel";
    channel.joined = true;
    channel.topic = "\x02猫\x02 — raw topic\nsecond line \x03"
                    "04https://example.invalid/topic\x0f";
    std::string displayedTopic = "猫 — raw topic\nsecond line https://example.invalid/topic";
    model.settings.workspace["native_navigation_mode"] = "hidden";
    model.settings.transparency = true;
    model.settings.opacity = .3f;
    model.settings.themeSource = "built-in";
    struct TopicClipboard final : TextClipboard {
        std::string copied;
        std::optional<std::string> clipboardText() override { return copied; }
        void setClipboardText(std::string value) override { copied = std::move(value); }
    } clipboard;
    auto *previousClipboard = Input::textClipboard();
    Input::setTextClipboard(&clipboard);
    Theme theme;
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    for (const float width : {1600.f, 720.f}) {
        theme.update(model);
        ui.update(width, 480, 1);
        ui.root().layout(renderer);
        auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
        assert(composer);
        auto *conversation = visibleNode<Box>(*paneFor(*composer));
        assert(conversation && conversation->style().fill.a == model.settings.opacity);
        auto *people = headerTool(*composer, "People");
        auto *topic = headerTool(*composer, "Channel topic");
        assert(visible(*people) && visible(*topic));
        assert(topic->x() >= people->x() + people->width());
        assert(topic->x() + topic->width() <= headerFor(*composer)->width() + .5f);
        dispatcher.setFocus(topic);
        click(dispatcher, *topic);
        ui.update(width, 480, 1);
        ui.root().layout(renderer);
        auto *text = inputWithText(ui.root(), channel.topic);
        assert(text && visible(*text) && text->height() > 2 * topic->height());
        auto *topicPlate = visibleNode<Box>(*text->parent());
        assert(topicPlate && topicPlate->style().fill.a == 1.f);
        assert(text->displayProjection() && text->displayProjection()->text == displayedTopic);
        text->selectAll();
        const auto selected = text->editingState();
        assert(selected.current.cursorPos != selected.current.selectionAnchor);
        nativeKey(ui, dispatcher, 'c', KeyMod::Ctrl);
        assert(clipboard.copied == channel.topic);
        assert(!text->insertText("must not modify the topic") && text->value() == channel.topic);
        const auto originalTopic = channel.topic;
        channel.topic.clear();
        ui.update(width, 480, 1);
        ui.root().layout(renderer);
        assert(visible(*text) && text->value().empty());
        channel.topic = originalTopic + "\nLive topic update";
        displayedTopic += "\nLive topic update";
        ui.update(width, 480, 1);
        ui.root().layout(renderer);
        assert(visible(*text) && text->value() == channel.topic);
        assert(text->displayProjection() && text->displayProjection()->text == displayedTopic);
        nativeKey(ui, dispatcher, XKB_KEY_Escape);
        assert(!visible(*text));
        assert(dispatcher.focusedArea() == topic);
        click(dispatcher, *topic);
        ui.update(width, 480, 1);
        ui.root().layout(renderer);
        assert(visible(*text));
        ui.execute("execute-command");
        ui.update(width, 480, 1);
        ui.root().layout(renderer);
        auto *paletteQuery =
            dispatcher.focusedArea()
                ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                : nullptr;
        assert(paletteQuery && paletteQuery != composer && paletteQuery != text &&
               visible(*paletteQuery) && !visible(*text));
        auto *palettePlate = dynamic_cast<Box *>(paletteQuery->parent()->parent());
        assert(palettePlate && palettePlate->style().fill.a == 1.f);
        auto *selectedRow = visibleNode<Button>(*palettePlate);
        assert(selectedRow);
        auto *rowPlate = visibleNode<RectNode>(*selectedRow);
        assert(rowPlate && rowPlate->style().fill.a == 1.f);
        const float ink = relativeLuminance(selectedRow->foregroundColor());
        const float fill = relativeLuminance(rowPlate->style().fill);
        assert((std::max(ink, fill) + .05f) / (std::min(ink, fill) + .05f) >= 4.5f);
        nativeKey(ui, dispatcher, XKB_KEY_Escape);
    }
    channel.kind = "query";
    ui.update(720, 480, 1);
    ui.root().layout(renderer);
    auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
    assert(composer && !visible(*headerTool(*composer, "Channel topic")));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);

    TopicPopover popover;
    dispatcher.setSceneRoot(&popover);
    popover.setInputDispatcher(dispatcher);
    popover.sync(320, 240, 1);
    int dismissed = 0;
    std::string raw;
    for (int i = 0; i < 30; ++i)
        raw += "猫 topic segment with selectable Unicode and wrapping ";
    raw += "\nlast line";
    popover.show(raw, {.x = 305, .y = 8, .width = 15, .height = 24}, [&] { ++dismissed; });
    popover.layout(renderer);
    auto &text = popover.topicInput();
    assert(popover.active() && text.value() == raw && visible(text));
    std::array<float, 4> bounds{};
    Node::transformedBounds(&text, bounds[0], bounds[1], bounds[2], bounds[3]);
    assert(bounds[0] >= 0 && bounds[1] >= 0 && bounds[2] <= 320 && bounds[3] <= 240);
    assert(text.height() > popover.height() / 3 && text.width() > 0);
    text.selectAll();
    assert(text.editingState().current.cursorPos != text.editingState().current.selectionAnchor);
    assert(dispatcher.focusedArea() == text.inputArea());
    const InputArea::KeyData tab{.sym = XKB_KEY_Tab, .pressed = true};
    assert(popover.handleKey(tab));
    auto *close = dispatcher.focusedArea();
    assert(close && close != text.inputArea() && visible(*close));
    assert(popover.handleKey(tab) && dispatcher.focusedArea() == text.inputArea());
    assert(popover.handleKey({.sym = XKB_KEY_Tab, .modifiers = KeyMod::Shift, .pressed = true}));
    assert(dispatcher.focusedArea() == close);
    dispatcher.setFocus(text.inputArea());
    assert(!text.insertText("rejected") && text.value() == raw);
    text.textInputApplyEdit(
        {.commitText = "also rejected", .preeditText = {}, .hasCommitText = true});
    assert(text.value() == raw);
    const InputArea::KeyData escape{.sym = XKB_KEY_Escape, .pressed = true};
    assert(popover.handleKey(escape) && dismissed == 1 && !popover.active());
    assert(!popover.handleKey(escape) && dismissed == 1);
    popover.show("", {.x = 305, .y = 8, .width = 15, .height = 24}, [&] { ++dismissed; });
    popover.layout(renderer);
    assert(popover.topicInput().value().empty() && visible(popover.topicInput()));
    assert(popover.handleKey(escape) && dismissed == 2 && !popover.active());
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
    Input::setTextClipboard(previousClipboard);
}

void alphaForegroundCheck() {
    using namespace blast;
    const auto *configHome = std::getenv("XDG_CONFIG_HOME");
    assert(configHome);
    const auto path = std::filesystem::path(configHome) / "blastirc" / "noctalia.toml";
    assert(!std::filesystem::exists(path));
    std::filesystem::create_directories(path.parent_path());
    {
        std::ofstream output(path);
        output << "[colors]\n"
                  "primary = '#ffffff33'\n"
                  "on_primary = '#ffffff22'\n"
                  "surface = '#eeeeee22'\n"
                  "on_surface = '#11111144'\n"
                  "on_surface_variant = '#22222244'\n"
                  "secondary = '#33669900'\n"
                  "tertiary = '#735573'\n"
                  "error = '#ba1a1a'\n"
                  "terminal_foreground = '#12345644'\n";
        output.close();
        assert(output);
    }
    auto model = edgeModel();
    model.settings.peopleMode = SidebarMode::Compact;
    auto &memberBuffer = model.buffers.at(edgeBuffers[0]);
    memberBuffer.kind = "channel";
    memberBuffer.joined = true;
    memberBuffer.nicks.push_back({.name = "BadgeOperator", .account = {}, .prefix = "@"});
    model.buffers.at(edgeBuffers[2]).unread = 7;
    auto &unread = model.buffers.at(edgeBuffers[2]);
    Message mention;
    mention.id = "sidebar-mention";
    mention.nick = "Person";
    mention.text = "Me: retained unread mention";
    mention.mention = true;
    unread.messages.push_back(std::move(mention));
    for (int index = 0; index < 7; ++index) {
        Message message;
        message.id = "sidebar-unread-" + std::to_string(index);
        message.nick = "Person";
        message.text = "Retained unread message " + std::to_string(index);
        unread.messages.push_back(std::move(message));
    }
    ++unread.messagesRevision;
    unread.readMarker = "local:sidebar-mention";
    model.settings.pinnedBuffers = {unread.id};
    Clipboard clipboard;
    ServerConfig account;
    account.name = "badge-account";
    account.host = "bouncer.invalid";
    account.bouncer = "soju";
    account.sojuAccount = true;
    model.servers.push_back(account);
    model.servers[0].sojuParent = account.name;
    model.servers[0].sojuNetworkId = "7";
    model.settings.workspace["soju-group:badge-account"] = "expanded";
    auto &accountUnread = model.buffers["badge-account/query"];
    accountUnread = unread;
    accountUnread.id = "badge-account/query";
    accountUnread.server = account.name;
    Theme theme;
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        theme.update(model);
        ui.update(2000, std::max(1000.f, static_cast<float>(minimumWindowHeight(renderer))), 1);
        ui.root().layout(renderer);
    };
    // Both ordinary and unusually tall native struts must fit without font-specific policy.
    for (const auto *family : {"sans-serif", "DejaVu Math TeX Gyre"})
        for (const float scale : {.7f, 1.f, 2.f})
            for (const bool transparent : {false, true}) {
                model.settings.uiFont = family;
                model.settings.transparency = transparent;
                model.settings.scale = scale;
                model.settings.opacity = .4f;
                frame();
                assert(themeColor("on_surface").a < 1.f && themeColor("secondary").a == 0.f);
                auto *member = memberRow(ui.root(), "@BadgeOperator");
                auto *privilege = member ? labelWithText(*member, "@") : nullptr;
                assert(member && privilege && visible(*privilege));
                bool privilegePlate = false;
                for (const auto &child : member->children())
                    if (const auto *rect = dynamic_cast<const RectNode *>(child.get());
                        rect && visible(*rect) && rect->style().radius == 4 * scale &&
                        rect->style().fill == themeSurfaceColor("primary")) {
                        privilegePlate = true;
                        assert(rect->style().fill.a == (transparent ? .4f : 1.f));
                    }
                assert(privilegePlate);
                auto *sidebar = visibleNode<Sidebar>(ui.root());
                assert(sidebar);
                auto *row = areaWithKey(*sidebar, std::string("buffer:") + edgeBuffers[2]);
                assert(row && visible(*row));
                auto *badge = labelWithText(*row, "7");
                assert(badge && visible(*badge));
                auto *rowTitle = labelWithText(*row, unread.target);
                assert(rowTitle);
                const auto checkRow = [&](const InputArea &owner) {
                    assert(owner.parent());
                    for (const auto &sibling : owner.parent()->children()) {
                        const auto *neighbor = dynamic_cast<const InputArea *>(sibling.get());
                        if (!neighbor || neighbor == &owner || !visible(*neighbor))
                            continue;
                        assert(owner.y() + owner.height() <= neighbor->y() + .5f ||
                               neighbor->y() + neighbor->height() <= owner.y() + .5f);
                    }
                    for (const auto &child : owner.children()) {
                        const auto *caption = dynamic_cast<const Label *>(child.get());
                        if (!caption || !visible(*caption) || caption->text().empty())
                            continue;
                        const TextNode *glyphs = nullptr;
                        for (const auto &node : caption->children())
                            if (const auto *text = dynamic_cast<const TextNode *>(node.get()))
                                glyphs = text;
                        assert(glyphs);
                        const auto metrics = renderer.measureText(
                            glyphs->text(), glyphs->fontSize(), glyphs->font(), glyphs->maxWidth(),
                            glyphs->maxLines(), glyphs->textAlign(), glyphs->ellipsize(),
                            glyphs->useMarkup());
                        assert(caption->height() + .5f >= metrics.layoutHeight);
                        assert(caption->height() + .5f >=
                               renderer.fontRowExtent(caption->fontSize(), caption->font()));
                        if (caption == rowTitle || caption == badge) {
                            assert(caption->x() >= 0 && caption->y() >= 0 &&
                                   caption->x() + caption->width() <= owner.width() + .5f &&
                                   caption->y() + caption->height() <= owner.height() + .5f);
                        }
                        // Initials deliberately center painted ink, not their font's
                        // unpainted leading. Prove actual glyph containment for every label.
                        float sceneX, sceneY, baselineX, baselineY;
                        Node::mapToScene(glyphs, 0, 0, sceneX, sceneY);
                        Node::mapFromScene(&owner, sceneX, sceneY, baselineX, baselineY);
                        const float inkLeft = baselineX + metrics.inkLeft - metrics.alignOffsetX;
                        const float inkRight = baselineX + metrics.inkRight - metrics.alignOffsetX;
                        const float inkTop = baselineY + metrics.inkTop;
                        const float inkBottom = baselineY + metrics.inkBottom;
                        assert(inkRight > inkLeft && inkBottom > inkTop && inkLeft >= 0 &&
                               inkTop >= 0 && inkRight <= owner.width() + .5f &&
                               inkBottom <= owner.height() + .5f);
                    }
                };
                const auto checkBadge = [&](const Node &owner, const Label &label, Color fill) {
                    const Color expectedFill = fill;
                    const RectNode *plate = nullptr;
                    for (const auto &child : owner.children())
                        if (const auto *rect = dynamic_cast<const RectNode *>(child.get());
                            rect && visible(*rect) && rect->style().fill == expectedFill &&
                            rect->style().radius == 4 * model.settings.scale)
                            plate = rect;
                    assert(plate && label.color().a == 1.f);
                    assert(plate->style().fill.a == 1.f);
                    if (&owner == row)
                        checkRow(*row);
                    const float nativeRow = renderer.fontRowExtent(label.fontSize(), label.font());
                    assert(label.height() + .5f >= nativeRow);
                    assert(plate->height() >= 16 * scale && plate->width() >= plate->height());
                    const auto &radius = plate->style().radius;
                    for (const float corner : {radius.tl, radius.tr, radius.br, radius.bl})
                        assert(corner > 0 && corner < plate->height() / 2);
                    assert(label.x() >= plate->x() && label.y() >= plate->y());
                    assert(label.x() + label.width() <= plate->x() + plate->width() + .5f);
                    assert(label.y() + label.height() <= plate->y() + plate->height() + .5f);
                    assert(plate->x() >= 0 && plate->y() >= 0);
                    assert(plate->x() + plate->width() <= owner.width() + .5f);
                    assert(plate->y() + plate->height() <= owner.height() + .5f);
                    // Compare effective ink/plate colors, not just nominal palette roles.
                    for (const Color backdrop : {hex("#000000"), hex("#ffffff"), hex("#ff00ff")}) {
                        const auto over = [](Color front, Color back) {
                            return Color{front.r * front.a + back.r * (1 - front.a),
                                         front.g * front.a + back.g * (1 - front.a),
                                         front.b * front.a + back.b * (1 - front.a), 1};
                        };
                        const Color background = over(plate->style().fill, backdrop);
                        const Color ink = over(label.color(), background);
                        const float fg = relativeLuminance(ink), bg = relativeLuminance(background);
                        assert((std::max(fg, bg) + .05f) / (std::min(fg, bg) + .05f) >= 4.5f);
                    }
                };
                checkBadge(*row, *badge, ::palette.primary);
                auto *server = areaWithKey(ui.root(), "server:test");
                assert(server);
                auto *serverBadge = labelWithText(*server, "7");
                assert(serverBadge && visible(*serverBadge));
                checkBadge(*server, *serverBadge, ::palette.primary);
                auto *accountRow = areaWithKey(ui.root(), "server:badge-account");
                auto *accountBadge = accountRow ? labelWithText(*accountRow, "7") : nullptr;
                assert(accountRow && accountBadge && visible(*accountBadge));
                checkBadge(*accountRow, *accountBadge, ::palette.primary);
                const auto checkCountHeight = [&] {
                    const std::array owners{row, server, accountRow};
                    std::array<std::array<float, 2>, 3> geometry{};
                    for (std::size_t index = 0; index < owners.size(); ++index)
                        geometry[index] = {owners[index]->y(), owners[index]->height()};
                    unread.unread = 0;
                    accountUnread.unread = 0;
                    frame();
                    assert(!visible(*badge) && !visible(*serverBadge) && !visible(*accountBadge));
                    for (std::size_t index = 0; index < owners.size(); ++index) {
                        assert(std::abs(owners[index]->y() - geometry[index][0]) < .01f);
                        assert(std::abs(owners[index]->height() - geometry[index][1]) < .01f);
                    }
                    checkRow(*row);
                    unread.unread = 7;
                    accountUnread.unread = 7;
                    frame();
                    for (std::size_t index = 0; index < owners.size(); ++index) {
                        assert(std::abs(owners[index]->y() - geometry[index][0]) < .01f);
                        assert(std::abs(owners[index]->height() - geometry[index][1]) < .01f);
                    }
                    checkRow(*row);
                    assert(visible(*badge) && visible(*serverBadge) && visible(*accountBadge));
                };
                auto *caption = labelWithText(*row, unread.target);
                assert(caption && visible(*caption));
                assert(caption->y() >= 2 * scale);
                assert(caption->y() + caption->height() + 2 * scale <= row->height() + .5f);
                checkCountHeight();
                const auto checkHovered = [&](InputArea &area, const Label &label, Color fill) {
                    const auto point = pointerPoint(area);
                    dispatcher.pointerMotion(point[0], point[1], 30000);
                    frame();
                    assert(area.hovered());
                    checkBadge(area, label, fill);
                    dispatcher.pointerMotion(-10, -10, 30001);
                    frame();
                };
                const auto hasSelectionMarker = [&] {
                    return std::ranges::any_of(row->children(), [&](const auto &node) {
                        const auto *rect = dynamic_cast<const RectNode *>(node.get());
                        return rect && visible(*rect) && rect->x() == 0 &&
                               rect->width() < rect->height() && rect->style().fill.a > 0 &&
                               rect->style().borderWidth == 0;
                    });
                };
                const auto checkSelected = [&](const Label &label, Color fill) {
                    const auto origin = model.activeBuffer;
                    assert(!hasSelectionMarker());
                    model.activeBuffer = unread.id;
                    frame();
                    assert(hasSelectionMarker());
                    checkBadge(*row, label, fill);
                    checkHovered(*row, label, fill);
                    assert(hasSelectionMarker());
                    model.activeBuffer = origin;
                    frame();
                    assert(!hasSelectionMarker());
                };
                const auto checkMuted = [&](const Label &label, Color unmutedFill) {
                    const auto count = unread.unread;
                    const auto marker = unread.readMarker;
                    const std::string text(label.text());
                    const Color unmutedInk = label.color();
                    unread.muted = true;
                    frame();
                    const bool mention = text.starts_with('@');
                    assert(visible(label) == mention && visible(*serverBadge) == mention &&
                           visible(*accountBadge));
                    if (mention) {
                        const auto mutedFill = themeForegroundColor("surface_container_highest");
                        assert(mutedFill != unmutedFill);
                        assert(label.text() == text);
                        checkBadge(*row, label, mutedFill);
                        checkHovered(*row, label, mutedFill);
                        checkSelected(label, mutedFill);
                    }
                    assert(unread.unread == count && unread.readMarker == marker);
                    unread.muted = false;
                    frame();
                    assert(visible(*serverBadge) && visible(*accountBadge));
                    assert(label.color() == unmutedInk && label.text() == text);
                    checkBadge(*row, label, unmutedFill);
                };
                checkSelected(*badge, ::palette.primary);
                checkHovered(*row, *badge, ::palette.primary);
                checkMuted(*badge, ::palette.primary);
                checkHovered(*server, *serverBadge, ::palette.primary);
                checkHovered(*accountRow, *accountBadge, ::palette.primary);
                unread.readMarker.clear();
                unread.unread = 8;
                frame();
                auto *expandedMention = labelWithText(*row, "@1");
                assert(expandedMention && visible(*expandedMention));
                checkBadge(*row, *expandedMention, ::palette.error);
                checkHovered(*row, *expandedMention, ::palette.error);
                checkSelected(*expandedMention, ::palette.error);
                checkMuted(*expandedMention, ::palette.error);
                unread.readMarker = "local:sidebar-mention";
                unread.unread = 7;
                frame();
                for (const auto &child : row->children())
                    if (const auto *label = dynamic_cast<const Label *>(child.get()))
                        assert(label->color().a == 1.f);
                assert(badge->color() == ::palette.onPrimary);
                unread.unread = 100;
                frame();
                auto *fullCount = labelWithText(*row, "100");
                assert(fullCount && visible(*fullCount));
                unread.unread = 7;
                ui.execute("toggle-navigation");
                frame();
                assert(std::abs(row->width() - 48 * scale) < .01f && visible(*row));
                badge = labelWithText(*row, "7");
                assert(badge && visible(*badge));
                assert(badge->color() == ::palette.onPrimary);
                checkBadge(*row, *badge, ::palette.primary);
                checkHovered(*row, *badge, ::palette.primary);
                checkSelected(*badge, ::palette.primary);
                checkMuted(*badge, ::palette.primary);
                checkCountHeight();
                unread.unread = 100;
                frame();
                auto *capped = labelWithText(*row, "9+");
                auto *serverCapped = labelWithText(*server, "99+");
                assert(capped && serverCapped && visible(*capped) && visible(*serverCapped));
                checkBadge(*row, *capped, ::palette.primary);
                checkBadge(*server, *serverCapped, ::palette.primary);
                checkMuted(*capped, ::palette.primary);
                unread.unread = 7;
                frame();
                const float fg = relativeLuminance(badge->color());
                const float bg = relativeLuminance(::palette.primary);
                assert((std::max(fg, bg) + .05f) / (std::min(fg, bg) + .05f) >= 4.5f);
                dispatcher.setFocus(row);
                int focusedBorders = 0;
                const auto opaqueBorders = [&](auto &&self, const Node &node) -> void {
                    if (const auto *rect = dynamic_cast<const RectNode *>(&node);
                        rect && visible(*rect) && rect->style().borderWidth > 0) {
                        ++focusedBorders;
                        assert(rect->style().border.a == 1.f);
                    }
                    for (const auto &child : node.children())
                        self(self, *child);
                };
                opaqueBorders(opaqueBorders, *row);
                assert(focusedBorders > 0);
                unread.readMarker.clear();
                unread.unread = 8;
                frame();
                auto *mentionBadge = labelWithText(*row, "@1");
                assert(mentionBadge && visible(*mentionBadge) && mentionBadge->color().a == 1.f);
                assert(mentionBadge->color() == ::palette.onError);
                checkBadge(*row, *mentionBadge, ::palette.error);
                checkHovered(*row, *mentionBadge, ::palette.error);
                checkSelected(*mentionBadge, ::palette.error);
                checkMuted(*mentionBadge, ::palette.error);
                serverBadge = labelWithText(*server, "@1");
                assert(serverBadge && visible(*serverBadge));
                checkBadge(*server, *serverBadge, ::palette.error);
                checkHovered(*server, *serverBadge, ::palette.error);
                accountUnread.readMarker.clear();
                accountUnread.unread = 8;
                frame();
                accountBadge = labelWithText(*accountRow, "@1");
                assert(accountBadge && visible(*accountBadge));
                checkBadge(*accountRow, *accountBadge, ::palette.error);
                checkHovered(*accountRow, *accountBadge, ::palette.error);
                model.settings.workspace["soju-group:badge-account"] = "collapsed";
                frame();
                auto *aggregate = labelWithText(*accountRow, "@2");
                assert(aggregate && visible(*aggregate) && !visible(*server));
                model.settings.workspace["soju-group:badge-account"] = "expanded";
                accountUnread.readMarker = "local:sidebar-mention";
                accountUnread.unread = 7;
                const auto tooltip = row->tooltipContent();
                const auto *textTooltip = std::get_if<std::string>(&tooltip);
                assert(textTooltip && textTooltip->find("Unread: 8") != std::string::npos &&
                       textTooltip->find("Unread mentions: 1") != std::string::npos);
                unread.readMarker = "local:sidebar-mention";
                unread.unread = 7;
                frame();
                assert(visible(*badge) && badge->text() == "7");
                ui.execute("toggle-navigation");
                ui.execute("toggle-navigation");
                frame();
                auto *input = inputWithText(ui.root(), edgeDrafts[0]);
                assert(input && visible(*input));
                dispatcher.setFocus(input->inputArea());
                frame();
                auto *text = labelWithText(*input, edgeDrafts[0], true);
                assert(text && visible(*text) && text->color().a == 1.f);
                assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
            }
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
    std::filesystem::remove(path);
}

void transcriptActionFocusCheck(bool link) {
    using namespace blast;
    constexpr std::string_view url = "https://example.invalid/native-keyboard-focus";
    auto model = edgeModel();
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    model.networks[buffer.server].caps = {"message-tags"};
    model.networks[buffer.server].state = "Ready";
    Message message;
    message.id = "native-focus-message";
    message.nick = "Peer";
    message.text = "FocusAnchor " + std::string(url);
    message.time = "2026-11-07T12:34:56Z";
    message.reactions["👍"] = {"Peer"};
    buffer.messages.push_back(std::move(message));
    ++buffer.messagesRevision;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
    assert(composer && visible(*composer));
    const auto editorState = composer->editingState();
    if (!link) {
        auto *unread = areaWithKey(ui.root(), "sidebar-filter:unread");
        assert(unread && visible(*unread));
        model.buffers.at(edgeBuffers[1]).unread = 1;
        click(dispatcher, *unread);
        frame();
        auto *sidebarOrigin = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]);
        auto *linkOrigin = areaWithTooltip(*paneFor(*composer), url);
        assert(sidebarOrigin && linkOrigin && visible(*sidebarOrigin) && visible(*linkOrigin));
        for (auto *origin : {sidebarOrigin, linkOrigin}) {
            dispatcher.setFocus(origin);
            nativeKey(ui, dispatcher, 'x', KeyMod::Alt, 'x');
            frame();
            auto *chooser = dispatcher.focusedArea()
                                ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                                : nullptr;
            assert(chooser && chooser != composer && visible(*chooser));
            TextInputEdit commandEdit{};
            commandEdit.commitText = "jump-channel";
            commandEdit.hasCommitText = true;
            static_cast<TextInputClient &>(*chooser).textInputApplyEdit(commandEdit);
            nativeKey(ui, dispatcher, XKB_KEY_Return);
            frame();
            auto *jump = areaWithKey(ui.root(), "channel-jump");
            assert(jump && visible(*jump) && dispatcher.focusedArea() == jump);
            nativeKey(ui, dispatcher, XKB_KEY_Escape);
            frame();
            assert(!visible(*jump) && dispatcher.focusedArea() == origin && visible(*origin));
            assert(model.activeBuffer == buffer.id && buffer.draft == edgeDrafts[0] &&
                   composer->editingStateMatches(editorState));
        }
    }
    {
        dispatcher.setFocus(nullptr);
        theme.update(model);
        frame();
        TranscriptView *transcript = nullptr;
        for (const auto &child : paneFor(*composer)->children())
            if (auto *view = dynamic_cast<TranscriptView *>(child.get()))
                transcript = view;
        assert(transcript && visible(*transcript));
        const auto actionControl = [&](bool forLink) -> InputArea * {
            if (forLink)
                return areaWithTooltip(*transcript, url);
            auto *label = labelWithText(*transcript, "👍 1");
            assert(label);
            for (auto *node = label->parent(); node; node = node->parent())
                if (auto *button = dynamic_cast<Button *>(node)) {
                    assert(button->enabled());
                    return button->inputArea();
                }
            return nullptr;
        };
        if (!link)
            for (const bool focusLink : {true, false}) {
                model.buffers.at(edgeBuffers[1]).unread = 1;
                model.buffers.at(edgeBuffers[2]).unread = 0;
                model.buffers.at(edgeBuffers[3]).unread = 0;
                frame();
                auto *control = actionControl(focusLink);
                assert(control && visible(*control));
                dispatcher.setFocus(control);
                nativeKey(ui, dispatcher, 'x', KeyMod::Ctrl);
                nativeKey(ui, dispatcher, 'j', 0, 'j');
                frame();
                auto *jump = areaWithKey(ui.root(), "channel-jump");
                assert(jump && visible(*jump));
                model.buffers.at(edgeBuffers[1]).unread = 0;
                model.buffers.at(edgeBuffers[2]).unread = 1;
                model.buffers.at(edgeBuffers[3]).unread = 2;
                frame();
                nativeKey(ui, dispatcher, XKB_KEY_Escape);
                frame();
                assert(!visible(*jump) && dispatcher.focusedArea() == control);
                assert(visible(*control));
                assert(!visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1])));
                assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[2])));
                assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[3])));
                assert(model.activeBuffer == buffer.id &&
                       composer->editingStateMatches(editorState) && buffer.draft == edgeDrafts[0]);
            }
        for (const auto key : {XKB_KEY_Return, XKB_KEY_space}) {
            auto *control = actionControl(link);
            assert(control && visible(*control));
            dispatcher.setFocus(control);
            assert(dispatcher.focusedArea() == control);
            const auto firstAction = model.actions.size();
            constexpr std::string_view priorStatus = "Waiting for transcript keyboard action";
            model.status = priorStatus;
            nativeKey(ui, dispatcher, key);
            if (link) {
                // The isolated wrapper child has no xdg-open in its explicit environment.
                assert(model.status != priorStatus);
            } else
                assert(std::count_if(model.actions.begin() + firstAction, model.actions.end(),
                                     [&](const Action &action) {
                                         return action.type == "react" &&
                                                action.buffer == buffer.id && action.text == "👍" &&
                                                action.extra == "native-focus-message";
                                     }) == 1);
            assert(dispatcher.focusedArea() == control);
            frame();
            assert(dispatcher.focusedArea() == control && visible(*control));
            if (link) {
                ModeLine *line = nullptr;
                for (const auto &child : ui.root().children())
                    if (auto *candidate = dynamic_cast<ModeLine *>(child.get()))
                        line = candidate;
                assert(line && visible(*line));
                auto *feedback = labelWithText(*line, model.status);
                assert(feedback && visible(*feedback));
            }
            assert(model.activeBuffer == buffer.id && composer->editingStateMatches(editorState));
            assert(buffer.draft == edgeDrafts[0]);
        }
    }
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void modalFocusRemapCheck(
    blast::Model &model,
    const std::function<void(const std::string &, const std::string &)> &renameBuffer,
    bool convergence) {
    using namespace blast;
    model = edgeModel();
    const std::string sourceId = edgeBuffers[0], destinationId = edgeBuffers[1];
    constexpr std::string_view sourceUrl = "https://example.invalid/modal-origin";
    const auto addMessage = [&](const std::string &buffer, std::string id, std::string url) {
        Message message;
        message.id = std::move(id);
        message.nick = "Peer";
        message.text = "Modal focus " + std::move(url);
        message.time = "2026-11-07T12:34:56Z";
        model.buffers.at(buffer).messages.push_back(std::move(message));
        ++model.buffers.at(buffer).messagesRevision;
    };
    addMessage(sourceId, "modal-source", std::string(sourceUrl));
    if (convergence)
        for (int i = 0; i < 3; ++i)
            addMessage(destinationId, "modal-destination-" + std::to_string(i),
                       "https://example.invalid/modal-destination-" + std::to_string(i));
    model.buffers.at(edgeBuffers[2]).unread = 1;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    Dialogs *dialogs = nullptr;
    for (const auto &child : ui.root().children())
        if (auto *candidate = dynamic_cast<Dialogs *>(child.get()))
            dialogs = candidate;
    assert(dialogs);
    auto *unread = areaWithKey(ui.root(), "sidebar-filter:unread");
    assert(unread && visible(*unread));
    click(dispatcher, *unread);
    frame();
    assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[2])));
    Input *destination = nullptr;
    std::optional<Input::EditingState> destinationState;
    if (convergence) {
        ui.execute("buffer:" + destinationId);
        frame();
        destination = inputWithText(ui.root(), edgeDrafts[1]);
        assert(destination && visible(*destination) && destination->insertText("!"));
        ui.execute("undo");
        destinationState = destination->editingState();
        for (int i = 0; i < 3; ++i) {
            auto *link =
                areaWithTooltip(*paneFor(*destination),
                                "https://example.invalid/modal-destination-" + std::to_string(i));
            assert(link && visible(*link));
        }
        ui.execute("buffer:" + sourceId);
        frame();
    }
    auto *source = inputWithText(ui.root(), edgeDrafts[0]);
    assert(source && visible(*source) && source->insertText("!"));
    ui.execute("undo");
    const auto sourceState = source->editingState();
    if (convergence)
        dispatcher.setFocus(source->inputArea());
    else {
        auto *link = areaWithTooltip(*paneFor(*source), sourceUrl);
        assert(link && visible(*link));
        dispatcher.setFocus(link);
    }
    ui.execute("settings");
    frame();
    assert(dialogs->settingsOpen() && visible(*dialogs));
    model.buffers.at(edgeBuffers[2]).unread = 0;
    model.buffers.at(edgeBuffers[1]).unread = 1;
    model.buffers.at(edgeBuffers[3]).unread = 2;
    if (convergence) {
        model.activeBuffer = destinationId;
        frame();
        assert(dialogs->settingsOpen() && model.activeBuffer == destinationId);
        assert(destination && visible(*destination) && !visible(*source));
        assert(dispatcher.focusedArea() != destination->inputArea());
        renameBuffer(sourceId, model.buffers.at(destinationId).target);
        frame();
        assert(!model.buffers.contains(sourceId) && model.activeBuffer == destinationId);
        const auto mergedDraft = model.buffers.at(destinationId).draft;
        assert(mergedDraft.find(edgeDrafts[0]) != std::string::npos &&
               mergedDraft.find(edgeDrafts[1]) != std::string::npos);
        assert(inputWithText(ui.root(), mergedDraft) == destination && visible(*destination));
        assert(destination->editingState().history == destinationState->history);
        assert(!visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[2])));
        assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1])));
        assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[3])));
        ui.execute("settings"); // Dismiss without the cancel command's composer-focus side effect.
        frame();
        assert(!dialogs->active() && dispatcher.focusedArea() == destination->inputArea());
        auto *client = dispatcher.focusedArea()->textInputClient();
        assert(client == static_cast<TextInputClient *>(destination));
        TextInputEdit insertion{};
        insertion.commitText = "!";
        insertion.hasCommitText = true;
        client->textInputApplyEdit(insertion);
        assert(destination->value() != mergedDraft &&
               model.buffers.at(destinationId).draft == destination->value());
        ui.execute("undo");
        assert(destination->value() == mergedDraft);
    } else {
        renameBuffer(sourceId, "RenamedOrigin");
        frame();
        assert(!model.buffers.contains(sourceId) && model.activeBuffer == "test/renamedorigin");
        auto *renamedLink = areaWithTooltip(*paneFor(*source), sourceUrl);
        assert(renamedLink && visible(*renamedLink));
        assert(!visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[2])));
        assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1])));
        assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[3])));
        ui.execute("settings"); // Exercise Dialogs' saved return focus, not Ui's cancel fallback.
        frame();
        assert(!dialogs->active() && dispatcher.focusedArea() == renamedLink);
        assert(source->editingStateMatches(sourceState) && visible(*source));
        assert(model.buffers.at(model.activeBuffer).draft == edgeDrafts[0]);
    }
    assert(!visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[2])));
    assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1])));
    assert(visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[3])));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void deferredAvyRenameFocusCheck(
    blast::Model &model,
    const std::function<void(const std::string &, const std::string &)> &renameBuffer,
    const std::function<void(const std::string &)> &closeBuffer) {
    using namespace blast;
    model = edgeModel();
    const std::string sourceId = edgeBuffers[0];
    constexpr std::string_view url = "https://example.invalid/deferred-avy-return";
    for (const auto *name : {"zulu", "zumba"}) {
        auto &buffer = model.buffers["test/" + std::string(name)];
        buffer.id = "test/" + std::string(name);
        buffer.server = "test";
        buffer.target = name;
        buffer.kind = "query";
        buffer.draft = std::string(name) + " draft";
    }
    Message message;
    message.id = "deferred-avy-focus";
    message.nick = "Peer";
    message.text = "Deferred native focus " + std::string(url);
    message.time = "2026-11-07T12:34:56Z";
    model.buffers.at(sourceId).messages.push_back(std::move(message));
    ++model.buffers.at(sourceId).messagesRevision;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto update = [&] { ui.update(1600, 1000, 1); };
    WindowActions windowActions{};
    windowActions.synchronizeLayout = [&] {
        update();
        ui.root().layout(renderer);
        return true;
    };
    ui.setWindowActions(std::move(windowActions));
    update();
    ui.root().layout(renderer);
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    assert(input && visible(*input) && input->insertText("!"));
    ui.execute("undo");
    const auto editorState = input->editingState();
    auto *link = areaWithTooltip(*paneFor(*input), url);
    assert(link && visible(*link));
    dispatcher.setFocus(link);
    nativeKey(ui, dispatcher, 'x', KeyMod::Ctrl);
    nativeKey(ui, dispatcher, 'j', 0, 'j');
    update();
    ui.root().layout(renderer);
    nativeKey(ui, dispatcher, 'z', 0, 'z');
    update();
    ui.root().layout(renderer);
    auto *jump = areaWithKey(ui.root(), "channel-jump");
    assert(jump && visible(*jump) && dispatcher.focusedArea() == jump);
    assert(visible(*areaWithKey(ui.root(), "buffer:test/zulu")));
    assert(visible(*areaWithKey(ui.root(), "buffer:test/zumba")));
    assert(!visible(*areaWithKey(ui.root(), "buffer:" + sourceId)));

    // One core batch: the return target is renamed, then every partial-hint match closes.
    renameBuffer(sourceId, "RenamedFocus");
    closeBuffer("test/zulu");
    closeBuffer("test/zumba");
    assert(!model.buffers.contains(sourceId) && !model.buffers.contains("test/zulu") &&
           !model.buffers.contains("test/zumba") && model.activeBuffer == "test/renamedfocus");
    update();
    ui.flush();
    update();

    // Dispatch the next real key to the renamed link, whether return was eager or needs layout.
    constexpr std::string_view priorStatus = "Waiting for renamed link activation";
    model.status = priorStatus;
    for (const bool pressed : {true, false}) {
        if (pressed)
            assert(ui.synchronizeInput());
        if (!ui.handleKey({.sym = XKB_KEY_Return, .pressed = pressed}))
            dispatcher.keyEvent(XKB_KEY_Return, 0, 0, pressed);
    }
    assert(model.status != priorStatus);
    update();
    ui.root().layout(renderer);
    auto *renamedLink = areaWithTooltip(*paneFor(*input), url);
    assert(renamedLink && visible(*renamedLink) && dispatcher.focusedArea() == renamedLink);
    ModeLine *line = nullptr;
    for (const auto &child : ui.root().children())
        if (auto *candidate = dynamic_cast<ModeLine *>(child.get()))
            line = candidate;
    assert(line && visible(*line));
    auto *feedback = labelWithText(*line, model.status);
    assert(feedback && visible(*feedback));
    assert(model.activeBuffer == "test/renamedfocus" && input->editingStateMatches(editorState));
    assert(model.buffers.at(model.activeBuffer).draft == edgeDrafts[0]);
    for (std::size_t i = 1; i < edgeBuffers.size(); ++i)
        assert(model.buffers.at(edgeBuffers[i]).draft == edgeDrafts[i]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void messageAutoscrollCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.settings.fx = FxLevel::Off;
    model.settings.typingReceive = true;
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    for (int i = 0; i < 100; ++i) {
        Message message;
        message.id = "autoscroll-" + std::to_string(i);
        message.nick = "Peer";
        message.text = "Retained " + message.id + ": " + std::string(80, 'x');
        message.time = "2026-11-07T12:34:56Z";
        message.timestamp = i + 1;
        buffer.messages.push_back(std::move(message));
    }
    ++buffer.messagesRevision;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    InputArea *autoscrollFocus = nullptr;
    const auto frame = [&] {
        model.now += .025;
        ui.update(1200, 700, 1);
        ui.root().layout(renderer);
        if (autoscrollFocus)
            assert(dispatcher.focusedArea() == autoscrollFocus);
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    auto *transcript = visibleNode<TranscriptView>(ui.root());
    auto *scroll = transcript ? visibleNode<ScrollView>(*transcript) : nullptr;
    assert(input && transcript && scroll && scroll->maxScrollOffset() > 1000);
    dispatcher.setFocus(input->inputArea());
    auto editing = input->editingState();
    editing.current.cursorPos = 8;
    editing.current.selectionAnchor = 2;
    input->restoreEditingState(editing);
    editing = input->editingState();
    scroll->setScrollOffset(scroll->maxScrollOffset() * .5f);
    frame();
    autoscrollFocus = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]);
    assert(autoscrollFocus && visible(*autoscrollFocus));
    dispatcher.setFocus(autoscrollFocus);
    frame();
    const auto anchor = pointerPoint(*scroll);
    const auto findMessage = [&](auto &&self, Node &node, std::string_view token,
                                 bool nearCenter) -> const TextNode * {
        if (!node.visible())
            return nullptr;
        if (const auto *text = dynamic_cast<const TextNode *>(&node);
            text && text->text().contains(token) &&
            (!nearCenter || std::abs(pointerPoint(*text)[1] - anchor[1]) < 48))
            return text;
        for (const auto &child : node.children())
            if (const auto *match = self(self, *child, token, nearCenter))
                return match;
        return nullptr;
    };
    const auto *sample = findMessage(findMessage, *scroll, "autoscroll-", true);
    assert(sample);
    const auto startId = sample->text().find("autoscroll-");
    const auto endId = sample->text().find(':', startId);
    assert(endId != std::string::npos);
    const auto token = sample->text().substr(startId, endId - startId + 1);
    const auto messageY = [&] {
        const auto *text = findMessage(findMessage, *scroll, token, false);
        assert(text);
        return pointerPoint(*text)[1];
    };
    std::uint32_t serial = 71000;
    const auto button = [&](std::uint32_t code, bool pressed, const auto &point) {
        if (pressed)
            ui.beginPointerInteraction(point[0], point[1]);
        return ui.handlePointerButton(code, pressed, point[0], point[1], false);
    };
    const auto start = [&] {
        assert(button(BTN_MIDDLE, true, anchor));
        assert(button(BTN_MIDDLE, false, anchor));
        assert(!dispatcher.pointerCaptured());
        if (autoscrollFocus)
            assert(dispatcher.focusedArea() == autoscrollFocus);
    };
    const auto move = [&](float delta) {
        ui.handlePointerMotion(anchor[0], anchor[1] + delta, false);
        dispatcher.pointerMotion(anchor[0], anchor[1] + delta, ++serial);
    };
    start();
    const float initial = messageY();
    move(4);
    frame();
    frame();
    assert(messageY() == initial); // Deadzone, even with effects disabled.
    move(-60);
    frame();
    const float older = messageY();
    frame();
    const float oldest = messageY();
    assert(older > initial && oldest > older);
    move(60);
    frame();
    const float newer = messageY();
    frame();
    assert(newer < oldest && messageY() < newer);
    assert(input->editingStateMatches(editing) && buffer.draft == edgeDrafts[0]);
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    const float stopped = scroll->scrollOffset();
    frame();
    assert(scroll->scrollOffset() == stopped);
    for (const auto code : {BTN_MIDDLE, BTN_LEFT, BTN_RIGHT}) {
        start();
        move(-60);
        assert(button(code, true, anchor));
        assert(button(code, false, anchor));
        frame();
        assert(scroll->scrollOffset() == stopped);
    }
    std::array<float, 2> historyBottomPoint;
    Node::mapToScene(transcript, transcript->width() * .6f, transcript->height() - 1,
                     historyBottomPoint[0], historyBottomPoint[1]);
    assert(button(BTN_MIDDLE, true, historyBottomPoint));
    assert(button(BTN_MIDDLE, false, historyBottomPoint));
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(scroll->scrollOffset() == stopped);
    buffer.typing["AutoscrollTyper"] = model.now;
    assert(transcript->scrollToBoundary(true));
    frame();
    auto *typingPhrase = labelWithText(*transcript, "is typing");
    assert(typingPhrase && visible(*typingPhrase));
    const auto typingPoint = pointerPoint(*typingPhrase);
    assert(!button(BTN_MIDDLE, true, typingPoint));
    assert(!button(BTN_MIDDLE, false, typingPoint));
    buffer.typing.clear();
    frame();
    scroll->setScrollOffset(stopped);
    ui.update(1200, 700, 1);
    ui.root().layout(renderer);
    assert(dispatcher.focusedArea() == input->inputArea());
    dispatcher.setFocus(autoscrollFocus);
    frame();
    assert(input->editingStateMatches(editing));
    const auto composerPoint = pointerPoint(*input->inputArea());
    assert(!button(BTN_MIDDLE, true, composerPoint)); // Composer remains native, not autoscroll.
    assert(!button(BTN_MIDDLE, false, composerPoint));
    auto *sidebar = areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1]);
    assert(sidebar);
    const auto sidebarPoint = pointerPoint(*sidebar);
    assert(!button(BTN_MIDDLE, true, sidebarPoint));
    assert(!button(BTN_MIDDLE, false, sidebarPoint));
    frame();
    assert(scroll->scrollOffset() == stopped);
    start();
    move(-60);
    ui.beginPointerInteraction(anchor[0], anchor[1], false); // Wheel intent supersedes it.
    frame();
    assert(scroll->scrollOffset() == stopped);
    start();
    move(-60);
    ui.setWindowActive(false);
    frame();
    ui.setWindowActive(true);
    frame();
    assert(scroll->scrollOffset() == stopped);
    autoscrollFocus = nullptr; // Settings intentionally takes native keyboard ownership.
    start();
    move(-60);
    ui.execute("settings");
    frame();
    assert(scroll->scrollOffset() == stopped && !transcript->cancelAutoscroll());
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    dispatcher.setFocus(input->inputArea());
    assert(input->editingStateMatches(editing) && buffer.draft == edgeDrafts[0]);
    start();
    move(-60);
    model.activeBuffer = edgeBuffers[1];
    frame();
    assert(!transcript->cancelAutoscroll());
    assert(buffer.draft == edgeDrafts[0]);
    assert(std::none_of(model.actions.begin(), model.actions.end(),
                        [](const Action &action) { return action.type == "send"; }));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void halfPageChatKeysCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.networks.at("test").state = "Ready";
    model.networks.at("test").caps = {"message-tags"};
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    for (int i = 0; i < 100; ++i) {
        Message message;
        message.id = "half-page-" + std::to_string(i);
        message.nick = "Peer";
        message.text = "Variable wrapped history " + std::string(i % 3 * 80 + 20, 'x');
        message.time = "2026-11-07T12:34:56Z";
        message.timestamp = i + 1;
        buffer.messages.push_back(std::move(message));
    }
    ++buffer.messagesRevision;
    buffer.readMarker = buffer.messages.back().id;
    buffer.typing["Peer"] = model.now + 100;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    float height = 700;
    const auto frame = [&] {
        ui.update(1200, height, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[0]);
    auto *transcript = visibleNode<TranscriptView>(ui.root());
    auto *scroll = transcript ? visibleNode<ScrollView>(*transcript) : nullptr;
    assert(input && transcript && scroll);
    auto state = input->editingState();
    state.current.cursorPos = 8;
    state.current.selectionAnchor = 2;
    input->restoreEditingState(state);
    dispatcher.setFocus(input->inputArea());
    frame();
    state = input->editingState();
    const auto undo = state.history->undo, redo = state.history->redo;
    const auto unchanged = [&] {
        assert(input->editingStateMatches(state));
        assert(state.history->undo == undo && state.history->redo == redo);
        assert(model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0]);
        assert(dispatcher.focusedArea() == input->inputArea());
    };
    const auto page = [&](std::uint32_t key, int direction) {
        const float before = scroll->scrollOffset(), half = scroll->height() * .5f;
        const float expected =
            std::clamp(before + direction * half, 0.f, scroll->maxScrollOffset());
        hostKey(ui, dispatcher, key);
        assert(std::abs(scroll->scrollOffset() - expected) < 1.f);
        frame();
        assert(std::abs(scroll->scrollOffset() - expected) < 1.f);
        unchanged();
    };
    for (const float viewportHeight : {700.f, 480.f, 850.f}) {
        height = viewportHeight;
        frame();
        // Materialize the finite fixture before comparing absolute offsets across layout.
        // Otherwise measuring newly exposed wrapped rows changes cumulative coordinates
        // while correctly retaining the same visible body anchor.
        for (float offset = 0; offset < scroll->maxScrollOffset();
             offset += std::max(1.f, scroll->height() * .5f)) {
            scroll->setScrollOffset(offset);
            frame();
        }
        assert(std::abs(scroll->height() - transcript->height()) < .5f);
        assert(scroll->maxScrollOffset() > scroll->height() * 2);
        scroll->setScrollOffset(scroll->maxScrollOffset());
        frame();
        page(XKB_KEY_Page_Up, -1);
        page(XKB_KEY_Page_Down, 1);
        page(XKB_KEY_Page_Down, 1); // Already at bottom.
        scroll->setScrollOffset(scroll->height() * .2f);
        frame();
        page(XKB_KEY_Page_Up, -1); // Clamp a partial page at top.
        page(XKB_KEY_Page_Up, -1);
        page(XKB_KEY_Page_Down, 1);
    }
    // Buffer boundaries navigate loaded messages, never the selected native draft.
    assert(model.settings.bindings.at("beginning-of-buffer") == "M-<");
    assert(model.settings.bindings.at("end-of-buffer") == "M->");
    const auto historyActions = [&] {
        return std::count_if(model.actions.begin(), model.actions.end(),
                             [](const Action &action) { return action.type == "history"; });
    };
    const auto historyBefore = historyActions();
    const auto boundary = [&](std::uint32_t sym, bool newest) {
        hostKey(ui, dispatcher, sym, KeyMod::Alt);
        frame();
        assert(std::abs(scroll->scrollOffset() - (newest ? scroll->maxScrollOffset() : 0.f)) < 1.f);
        unchanged();
        assert(historyActions() == historyBefore);
    };
    boundary(XKB_KEY_less, false);
    boundary(XKB_KEY_greater, true);
    // Held navigation is consumed on the same route instead of editing the draft.
    for (int i = 0; i < 2; ++i) {
        assert(ui.handleKey({.sym = XKB_KEY_less, .modifiers = KeyMod::Alt, .pressed = true}));
        frame();
        assert(scroll->scrollOffset() < 1.f);
        unchanged();
    }
    assert(ui.handleKey({.sym = XKB_KEY_less, .modifiers = KeyMod::Alt, .pressed = false}));
    boundary(XKB_KEY_greater, true);
    // Multi-stroke custom bindings and disabled bindings retain their normal semantics.
    model.settings.bindings["beginning-of-buffer"] = "C-x <";
    model.settings.bindings["end-of-buffer"] = "";
    hostKey(ui, dispatcher, 'x', KeyMod::Ctrl);
    hostKey(ui, dispatcher, XKB_KEY_less);
    frame();
    assert(scroll->scrollOffset() < 1.f);
    unchanged();
    hostKey(ui, dispatcher, XKB_KEY_greater, KeyMod::Alt);
    frame();
    assert(scroll->scrollOffset() < 1.f);
    unchanged();
    model.settings.bindings["beginning-of-buffer"] = "M-<";
    model.settings.bindings["end-of-buffer"] = "M->";
    boundary(XKB_KEY_greater, true);
    // Held keys use the same command path, without falling through to draft editing.
    scroll->setScrollOffset(scroll->maxScrollOffset());
    frame();
    const float beforeRepeat = scroll->scrollOffset(), half = scroll->height() * .5f;
    for (int i = 0; i < 2; ++i) {
        assert(ui.handleKey({.sym = XKB_KEY_Page_Up, .pressed = true}));
        assert(std::abs(scroll->scrollOffset() - (beforeRepeat - (i + 1) * half)) < 1.f);
        frame();
    }
    assert(ui.handleKey({.sym = XKB_KEY_Page_Up, .pressed = false}));
    assert(std::abs(scroll->scrollOffset() - (beforeRepeat - 2 * half)) < 1.f);
    unchanged();
    // Existing configurable binding table is authoritative, including an empty binding.
    model.settings.bindings["scroll-up"] = "C-u";
    model.settings.bindings["scroll-down"] = "";
    const float beforeRebound = scroll->scrollOffset();
    hostKey(ui, dispatcher, 'u', KeyMod::Ctrl);
    assert(std::abs(scroll->scrollOffset() - (beforeRebound - half)) < 1.f);
    frame();
    assert(std::abs(scroll->scrollOffset() - (beforeRebound - half)) < 1.f);
    unchanged();
    const auto keyboardArea = [&](auto &&self, Node &node) -> InputArea * {
        if (auto *area = dynamic_cast<InputArea *>(&node);
            area && area->tabFocusKey().starts_with("transcript:") &&
            area->tabFocusKey().ends_with(":keyboard"))
            return area;
        for (const auto &child : node.children())
            if (auto *area = self(self, *child))
                return area;
        return nullptr;
    };
    auto *keyboard = keyboardArea(keyboardArea, *transcript);
    assert(keyboard);
    dispatcher.setFocus(keyboard);
    const float beforeUnbound = scroll->scrollOffset();
    hostKey(ui, dispatcher, XKB_KEY_Page_Up);
    hostKey(ui, dispatcher, XKB_KEY_Page_Down);
    frame();
    assert(scroll->scrollOffset() == beforeUnbound && input->editingStateMatches(state));
    hostKey(ui, dispatcher, 'u', KeyMod::Ctrl);
    assert(std::abs(scroll->scrollOffset() - (beforeUnbound - half)) < 1.f);
    frame();
    assert(std::abs(scroll->scrollOffset() - (beforeUnbound - half)) < 1.f);
    assert(dispatcher.focusedArea() == keyboard && input->editingStateMatches(state));
    hostKey(ui, dispatcher, XKB_KEY_less, KeyMod::Alt);
    frame();
    assert(scroll->scrollOffset() < 1.f && dispatcher.focusedArea() == keyboard &&
           input->editingStateMatches(state));
    hostKey(ui, dispatcher, XKB_KEY_greater, KeyMod::Alt);
    frame();
    assert(std::abs(scroll->scrollOffset() - scroll->maxScrollOffset()) < 1.f &&
           dispatcher.focusedArea() == keyboard && input->editingStateMatches(state));
    // The upload control is intentionally hidden for a nonempty draft. Use a real
    // visible pane control without changing the draft to manufacture a toolbar.
    model.settings.bindings["scroll-up"] = "PRIOR";
    auto *more = headerTool(*input, "More conversation actions");
    assert(more && visible(*more));
    dispatcher.setFocus(more);
    assert(dispatcher.focusedArea() == more);
    const float beforeControl = scroll->scrollOffset();
    hostKey(ui, dispatcher, XKB_KEY_Page_Up);
    hostKey(ui, dispatcher, XKB_KEY_less, KeyMod::Alt);
    hostKey(ui, dispatcher, XKB_KEY_greater, KeyMod::Alt);
    frame();
    assert(dispatcher.focusedArea() == more);
    assert(scroll->scrollOffset() == beforeControl && input->editingStateMatches(state));
    dispatcher.setFocus(input->inputArea());
    ui.execute("settings");
    frame();
    auto *dialogs = visibleNode<Dialogs>(ui.root());
    assert(dialogs && dialogs->settingsOpen());
    hostKey(ui, dispatcher, XKB_KEY_Page_Up);
    hostKey(ui, dispatcher, XKB_KEY_less, KeyMod::Alt);
    hostKey(ui, dispatcher, XKB_KEY_greater, KeyMod::Alt);
    frame();
    assert(scroll->scrollOffset() == beforeControl && input->editingStateMatches(state));
    auto *settingsSearch = areaWithKey(*dialogs, "blastirc.settings.search");
    auto *settingsInput =
        settingsSearch ? dynamic_cast<Input *>(settingsSearch->textInputClient()) : nullptr;
    assert(settingsInput);
    settingsInput->setValue("navigation");
    auto settingsState = settingsInput->editingState();
    settingsState.current.cursorPos = 5;
    settingsState.current.selectionAnchor = 2;
    settingsInput->restoreEditingState(settingsState);
    dispatcher.setFocus(settingsSearch);
    frame();
    settingsState = settingsInput->editingState();
    hostKey(ui, dispatcher, XKB_KEY_less, KeyMod::Alt);
    hostKey(ui, dispatcher, XKB_KEY_greater, KeyMod::Alt);
    frame();
    assert(settingsInput->editingStateMatches(settingsState) &&
           dispatcher.focusedArea() == settingsSearch && scroll->scrollOffset() == beforeControl &&
           input->editingStateMatches(state));
    hostKey(ui, dispatcher, XKB_KEY_Home, KeyMod::Ctrl);
    assert(settingsInput->cursorPosition() == 0 && settingsInput->selectionAnchor() == 0);
    hostKey(ui, dispatcher, XKB_KEY_End, KeyMod::Ctrl);
    assert(settingsInput->cursorPosition() == settingsInput->value().size() &&
           settingsInput->selectionAnchor() == settingsInput->value().size() &&
           scroll->scrollOffset() == beforeControl && input->editingStateMatches(state));
    settingsInput->setValue("");
    model.status = "Cancel this transient feedback";
    hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    assert(!dialogs->active());
    assert(model.status.empty());
    dispatcher.setFocus(input->inputArea());
    frame();
    assert(inputWithText(ui.root(), edgeDrafts[0]) == input && visible(*input) &&
           dispatcher.focusedArea() == input->inputArea());
    model.settings.bindings["scroll-up"] = "PRIOR";
    model.settings.bindings["scroll-down"] = "NEXT";
    // Active IME composition retains its text and caret instead of running chat commands.
    static_cast<TextInputClient &>(*input).textInputApplyEdit({.commitText = {},
                                                               .preeditText = "compose",
                                                               .preeditCursorBegin = 7,
                                                               .preeditCursorEnd = 7,
                                                               .hasPreedit = true});
    frame();
    assert(input->composing() && dispatcher.focusedArea() == input->inputArea());
    const auto composing = input->editingState();
    const auto composingKey = [&](std::uint32_t sym, std::uint32_t modifiers = 0) {
        hostKey(ui, dispatcher, sym, modifiers);
        frame();
        assert(input->composing() && input->editingStateMatches(composing) &&
               dispatcher.focusedArea() == input->inputArea());
        assert(scroll->scrollOffset() == beforeControl);
    };
    composingKey(XKB_KEY_Page_Up);
    composingKey(XKB_KEY_Page_Down);
    composingKey(XKB_KEY_less, KeyMod::Alt);
    composingKey(XKB_KEY_greater, KeyMod::Alt);
    model.settings.bindings["beginning-of-buffer"] = "C-x <";
    composingKey('x', KeyMod::Ctrl);
    composingKey(XKB_KEY_less);
    model.settings.bindings["beginning-of-buffer"] = "M-<";
    model.settings.bindings["scroll-up"] = "C-u";
    composingKey('u', KeyMod::Ctrl);
    auto *status = visibleNode<ModeLine>(ui.root());
    assert(status);
    assert(composing.preeditBase);
    const auto committedDraft = composing.preeditBase->value;
    const auto compositionUndo = composing.history->undo, compositionRedo = composing.history->redo;
    model.status = "Cancel composition without losing the draft";
    frame();
    assert(visibleLabelContaining(*status, model.status));
    hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    assert(model.status.empty());
    assert(!visibleLabelContaining(*status, "Cancel composition without losing the draft"));
    assert(visibleLabelContaining(*status, "Me") && visibleLabelContaining(*status, "test"));
    assert(!input->composing() && input->value() == committedDraft);
    assert(input->editingState().history->undo == compositionUndo &&
           input->editingState().history->redo == compositionRedo);
    assert(buffer.draft == edgeDrafts[0] && dispatcher.focusedArea() == input->inputArea());
    // A message reply and selected draft survive both boundaries and a later arrival.
    hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
    frame();
    hostKey(ui, dispatcher, 'r', KeyMod::Ctrl);
    frame();
    auto *cancelReply = composerControl(*paneFor(*input), ":reply-cancel");
    assert(cancelReply && visible(*cancelReply) && dispatcher.focusedArea() == input->inputArea());
    const auto replyDraft = input->editingState();
    const auto replyUndo = replyDraft.history->undo, replyRedo = replyDraft.history->redo;
    for (const auto sym : {XKB_KEY_less, XKB_KEY_greater}) {
        hostKey(ui, dispatcher, sym, KeyMod::Alt);
        frame();
        assert(input->editingStateMatches(replyDraft) && visible(*cancelReply) &&
               replyDraft.history->undo == replyUndo && replyDraft.history->redo == replyRedo &&
               dispatcher.focusedArea() == input->inputArea());
        assert(std::abs(scroll->scrollOffset() -
                        (sym == XKB_KEY_less ? 0.f : scroll->maxScrollOffset())) < 1.f);
    }
    Message arrival;
    arrival.id = "boundary-follow-arrival";
    arrival.nick = "Peer";
    arrival.text = "Newest message after returning to follow";
    arrival.time = "2026-11-07T12:35:56Z";
    arrival.timestamp = 200;
    buffer.messages.push_back(std::move(arrival));
    ++buffer.messagesRevision;
    frame();
    assert(std::abs(scroll->scrollOffset() - scroll->maxScrollOffset()) < 1.f &&
           input->editingStateMatches(replyDraft) && visible(*cancelReply) &&
           dispatcher.focusedArea() == input->inputArea());
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void hiddenUnreadStatusCheck(
    blast::Model &model,
    const std::function<void(const std::string &, blast::Message)> &appendMessage) {
    using namespace blast;
    model = edgeModel();
    model.settings.workspace["native_navigation_mode"] = "hidden";
    model.settings.themeSource = "builtin";
    model.servers[0].alias = "Local";
    model.identities[0].nick = "Me";
    model.networks["test"].state = "Ready";
    ServerConfig remote;
    remote.name = "zremote";
    remote.alias = "Remote";
    model.servers.push_back(remote);
    model.networks["zremote"].state = "Ready";
    model.networks["zremote"].nick = "OtherMe";
    const auto add = [&](std::string server, std::string target, std::string kind) {
        const auto id = server + "/" + target;
        auto &buffer = model.buffers[id];
        buffer.id = id;
        buffer.server = std::move(server);
        buffer.target = std::move(target);
        buffer.kind = std::move(kind);
        return id;
    };
    const auto normal = add("test", "#release-operations", "channel");
    const auto mention = add("zremote", "#release-operations", "channel");
    const auto dm = add("test", "ada", "query");
    const auto archived = add("test", "#archived", "channel");
    const auto fools = add("test", "#fools", "channel");
    const auto system = add("test", "*server*", "server");
    int sequence = 0;
    const auto incoming = [&](const std::string &id, bool own = false, bool presence = false,
                              bool mentioned = false, std::string nick = "Peer") {
        Message message;
        message.id = "hidden-unread-" + std::to_string(++sequence);
        message.nick = std::move(nick);
        message.text = mentioned ? "Me: a genuine own-nick mention" : "ordinary channel message";
        message.time = "2026-11-07T13:00:00Z";
        message.timestamp = 1794056400;
        message.own = own;
        message.presence = presence;
        message.mention = mentioned;
        const auto key = message.id;
        appendMessage(id, std::move(message));
        return key;
    };
    incoming(normal);
    incoming(normal, true, false, true);
    incoming(normal, false, true, true);
    assert(model.buffers.at(normal).unread == 1);
    for (int i = 0; i < 11; ++i)
        incoming(normal);
    const auto oldMention = incoming(mention, false, false, true);
    model.buffers.at(mention).readMarker = "local:" + oldMention;
    model.buffers.at(mention).unread = 0;
    incoming(mention);
    incoming(archived);
    model.buffers.at(archived).archived = true;
    incoming(system);
    incoming(dm);
    incoming(dm);
    model.settings.foolRules.push_back({"FOOL", "test"});
    incoming(fools);
    incoming(fools, false, false, true, "fool");
    assert(model.buffers.at(fools).unread == 1);
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(false);
    ui.root().setPopupContext(&menu);
    float width = 2000;
    const auto frame = [&] {
        ui.update(width, 900, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *line = visibleNode<ModeLine>(ui.root());
    assert(line && visibleCount<Sidebar>(ui.root()) == 0);
    const auto segment = [&](std::string_view name) { return visibleLabelContaining(*line, name); };
    const auto activity = [&](const std::string &id) -> InputArea * {
        auto *area = areaWithKey(*line, "buffer:" + id);
        return area && visible(*area) ? area : nullptr;
    };
    const auto shownLabel = [](Node &node, std::string_view text) -> Label * {
        auto *label = labelWithText(node, text);
        return label && visible(*label) && label->width() > 0 ? label : nullptr;
    };
    const auto statusLabel = [&](const std::string &key, std::string_view text) -> Label * {
        auto *area = areaWithKey(*line, key);
        return area ? shownLabel(*area, text) : nullptr;
    };
    const auto fits = [&](const Label *label) {
        return label && label->width() + .5f >=
                            renderer
                                .measureText(label->text(), label->fontSize(), label->font(), 0, 1,
                                             TextAlign::Start, TextEllipsize::End, false)
                                .width;
    };
    const auto bounds = [](const Node &node) {
        std::array<float, 4> rect{};
        Node::transformedBounds(&node, rect[0], rect[1], rect[2], rect[3]);
        return rect;
    };
    const auto marker = [&](const std::string &id) -> Label * {
        auto *area = activity(id);
        return area ? shownLabel(*area, "@") : nullptr;
    };
    const auto restingFill =
        lerpColor(themeForegroundColor("background"), themeForegroundColor("on_surface"), .07f);
    const auto card = [&](const std::string &id, std::string_view tooltip, std::string_view network,
                          std::string_view target, std::string_view count, bool mentioned = false,
                          bool abbreviated = false) {
        auto *area = activity(id);
        assert(area && areaWithTooltip(*area, tooltip) == area);
        auto *name = shownLabel(*area, network);
        auto *chat = shownLabel(*area, target);
        auto *number = shownLabel(*area, count);
        auto *at = marker(id);
        assert(name && fits(chat) && fits(number));
        assert(fits(name) != abbreviated);
        assert(mentioned ? fits(at) : !at);
        assert(name->font().weight < chat->font().weight &&
               chat->font().weight < number->font().weight);

        Box *plate = nullptr, *rule = nullptr;
        const auto findBoxes = [&](auto &&self, Node &node) -> void {
            if (!visible(node))
                return;
            if (auto *box = dynamic_cast<Box *>(&node); box && box->style().fill.a > 0) {
                if (box->style().radius != 0.f) {
                    assert(!plate);
                    plate = box;
                } else if (box->height() > box->width() && box->width() > 0) {
                    assert(!rule);
                    rule = box;
                }
            }
            for (const auto &child : node.children())
                self(self, *child);
        };
        findBoxes(findBoxes, *area);
        assert(plate && rule);
        const auto fill = plate->style().fill;
        assert((fill != restingFill) == area->hovered());
        assert(name->color() != chat->color() && number->color() != chat->color());
        assert(!at || at->color() == number->color());
        const float background = relativeLuminance(fill);
        for (const auto *label : {name, chat, number}) {
            const float ink = relativeLuminance(label->color());
            assert((std::max(ink, background) + .05f) / (std::min(ink, background) + .05f) >= 4.5f);
        }
        const auto [left, top, right, bottom] = bounds(*plate);
        const auto hit = bounds(*area);
        assert(hit[0] <= left && right <= hit[2] && hit[1] < top && bottom <= hit[3]);
        for (const auto *node : std::array<const Node *, 5>{at, chat, number, rule, name})
            if (node) {
                const auto [x, y, endX, endY] = bounds(*node);
                assert(left <= x && endX <= right && top <= y && endY <= bottom);
                assert(std::abs(y + endY - top - bottom) <= 1.f);
            }
        if (at)
            assert(bounds(*at)[2] < bounds(*chat)[0]);
        assert(bounds(*chat)[2] < bounds(*number)[0]);
        assert(bounds(*number)[2] < bounds(*rule)[0]);
        assert(bounds(*rule)[2] < bounds(*name)[0]);
        const auto distance = [](Color a, Color b) {
            const float r = a.r - b.r, g = a.g - b.g, bDiff = a.b - b.b;
            return r * r + g * g + bDiff * bDiff;
        };
        const auto ruleFill = rule->style().fill;
        assert(ruleFill != fill && distance(ruleFill, fill) < distance(ruleFill, chat->color()));
        assert(rule->height() < plate->height());
        return plate;
    };
    auto *localPlate =
        card(normal, "Local/#release-operations: 12", "Local", "#release-operations", "12");
    auto *remotePlate =
        card(mention, "Remote/#release-operations: 1", "Remote", "#release-operations", "1");
    std::array plates{localPlate, remotePlate,
                      card(fools, "Local/#fools: 1", "Local", "#fools", "1"),
                      card(dm, "Local/DM ada: 2", "Local", "DM ada", "2")};
    std::ranges::sort(plates, {}, [&](const auto *plate) { return bounds(*plate)[0]; });
    for (size_t i = 1; i < plates.size(); ++i)
        assert(bounds(*plates[i - 1])[2] < bounds(*plates[i])[0]);
    assert(!activity(archived) && !activity(system));
    assert(fits(segment("Online")) && fits(statusLabel("status-nick", "Me")) &&
           fits(statusLabel("status-network", "Local")));
    const auto nickBounds = bounds(*statusLabel("status-nick", "Me"));
    assert(bounds(*plates.back())[2] < nickBounds[0]);
    for (const auto *plate : plates) {
        const auto rect = bounds(*plate);
        assert(std::abs(rect[1] + rect[3] - nickBounds[1] - nickBounds[3]) <= 1.f);
    }
    assert(!segment(model.buffers.at(edgeBuffers[0]).target));
    const auto hoverPoint = pointerPoint(*shownLabel(*activity(normal), "12"));
    dispatcher.pointerMotion(hoverPoint[0], hoverPoint[1], 1);
    frame();
    assert(activity(normal)->hovered() && !activity(mention)->hovered());
    card(normal, "Local/#release-operations: 12", "Local", "#release-operations", "12");
    assert(remotePlate->style().fill == restingFill);

    // Keep the same card hovered while the live palette transitions.
    const auto themePath =
        std::filesystem::path(std::getenv("XDG_CONFIG_HOME")) / "blastirc" / "noctalia.toml";
    std::filesystem::create_directories(themePath.parent_path());
    assert(!std::filesystem::exists(themePath));
    {
        std::ofstream output(themePath);
        output << "[colors]\n"
                  "background = '#102c12'\n"
                  "primary = '#a8c7fa'\n"
                  "on_primary = '#062e6f'\n"
                  "surface = '#14171e'\n"
                  "on_surface = '#e2e2e9'\n"
                  "on_surface_variant = '#f8c972'\n"
                  "tertiary = '#d5baf5'\n"
                  "hover = '#ff7030'\n"
                  "error = '#ffb4ab'\n";
        output.close();
        assert(output);
    }
    const auto *hoveredCard = activity(normal);
    const auto *networkLabel = shownLabel(*activity(normal), "Local");
    const auto assertPalette = [&](bool hovered) {
        assert(visibleNode<ModeLine>(ui.root()) == line && activity(normal) == hoveredCard &&
               hoveredCard->hovered() == hovered);
        const auto resting =
            lerpColor(themeForegroundColor("background"), themeForegroundColor("on_surface"), .07f);
        const auto fill =
            hovered ? lerpColor(resting, themeForegroundColor("hover"), .16f) : resting;
        assert(localPlate->style().fill == fill);
        const auto variant = themeForegroundColor("on_surface_variant");
        assert(networkLabel->color() ==
               themePairedForeground(fill, lerpColor(variant, fill, .18f)));
    };
    const auto now = model.now;
    model.settings.reducedMotion = false;
    model.settings.themeSource = "auto";
    theme.update(model);
    assert(std::string_view(themeSource()) == "Noctalia");
    for (double elapsed : {.2, .5}) {
        const auto previousFill = localPlate->style().fill;
        const auto previousInk = networkLabel->color();
        model.now = now + elapsed;
        theme.update(model);
        frame();
        assertPalette(true);
        assert(localPlate->style().fill != previousFill && networkLabel->color() != previousInk);
    }
    dispatcher.pointerMotion(0, 0, 2);
    frame();
    assertPalette(false);
    std::filesystem::remove(themePath);
    model.settings.reducedMotion = true;
    model.settings.themeSource = "builtin";
    theme.update(model);
    model.settings.themeSource = "auto";
    model.now = now;
    frame();
    assert(localPlate->style().fill == restingFill);
    const auto *otherTitle = shownLabel(*activity(mention), "#release-operations");
    const auto normalColor = otherTitle->color();
    const auto normalWeight = otherTitle->font().weight;
    for (int i = 0; i < 15; ++i)
        incoming(mention);
    const auto newestMention = incoming(mention, false, false, true);
    frame();
    card(mention, "@Remote/#release-operations: 17", "Remote", "#release-operations", "17", true);
    const auto *at = marker(mention);
    assert(at->color() != normalColor && at->font().weight > normalWeight);
    click(dispatcher, *at);
    frame();
    assert(model.activeBuffer == mention);
    click(dispatcher, *activity(normal));
    frame();
    assert(model.activeBuffer == normal);
    ui.execute("buffer:" + std::string(edgeBuffers[0]));
    frame();
    const auto overflowControl = [&]() -> InputArea * {
        auto *area = areaWithKey(*line, "status-activity-overflow");
        return area && visible(*area) ? area : nullptr;
    };
    assert(!overflowControl() && !areaWithKey(*line, "status-mark-all-read"));
    assert(bounds(*activity(mention))[2] <= bounds(*statusLabel("status-nick", "Me"))[0]);
    // Find a width that has room for one activity card and the overflow control.
    float overflowOnlyWidth = 0, narrowAliasWidth = 0;
    for (width = 64; width <= 600; width += 4) {
        frame();
        if (!overflowControl() || activity(normal) || activity(dm) || activity(fools))
            continue;
        auto *area = activity(mention);
        if (!area) {
            overflowOnlyWidth = width;
            continue;
        }
        auto *alias = shownLabel(*area, "Remote");
        assert(alias && fits(shownLabel(*area, "17")));
        if (fits(shownLabel(*area, "#release-operations")) && !fits(alias))
            break;
        if (!narrowAliasWidth)
            narrowAliasWidth = alias->maxWidth();
        assert(alias->maxWidth() == narrowAliasWidth);
    }
    auto *overflow = overflowControl();
    assert(width <= 600 && overflow && fits(visibleLabelContaining(*overflow, "+3 chats")));
    card(mention, "@Remote/#release-operations: 17", "Remote", "#release-operations", "17", true,
         true);
    const auto omitted = [&](std::initializer_list<std::string_view> expected) {
        assert(menu.open && overflowControl());
        const auto point = pointerPoint(*overflowControl());
        assert(menu.request.anchorX <= point[0] && menu.request.anchorY <= point[1]);
        assert(menu.request.anchorX + menu.request.anchorWidth + 1 >= point[0] &&
               menu.request.anchorY + menu.request.anchorHeight + 1 >= point[1]);
        assert(menu.request.options.empty());
        std::vector<std::string_view> captions;
        for (const auto &entry : menu.request.menu) {
            assert(entry.enabled && !entry.header && !entry.separator && entry.children.empty());
            captions.push_back(entry.label);
        }
        assert(std::is_permutation(captions.begin(), captions.end(), expected.begin(),
                                   expected.end()));
    };
    const auto omittedOrdinary = [&] {
        omitted({"Local/#release-operations: 12", "Local/#fools: 1", "Local/DM ada: 2"});
    };
    const auto select = [&](std::string_view caption) {
        // Native dismissal precedes the selection callback.
        if (menu.callbacks.onDismiss)
            menu.callbacks.onDismiss();
        menu.select(caption);
    };
    click(dispatcher, *overflow);
    omittedOrdinary();
    select("Local/DM ada: 2");
    frame();
    assert(model.activeBuffer == dm);
    const auto backToOrigin = [&] {
        ui.execute("buffer:" + std::string(edgeBuffers[0]));
        frame();
    };
    backToOrigin();
    const auto openByKey = [&](std::uint32_t key) {
        auto *area = overflowControl();
        assert(area);
        dispatcher.setFocus(area);
        nativeKey(ui, dispatcher, key);
        omittedOrdinary();
    };
    openByKey(XKB_KEY_Return);
    select("Local/#release-operations: 12");
    frame();
    assert(model.activeBuffer == normal);
    backToOrigin();
    openByKey(XKB_KEY_space);
    model.buffers.at(normal).unread = 0;
    select("Local/#release-operations: 12");
    assert(model.activeBuffer == edgeBuffers[0]);
    model.buffers.at(normal).unread = 12;
    openByKey(XKB_KEY_Return);
    model.buffers.at(dm).muted = true;
    select("Local/DM ada: 2");
    assert(model.activeBuffer == edgeBuffers[0] && model.buffers.at(dm).unread == 2);
    model.buffers.at(dm).muted = false;
    openByKey(XKB_KEY_Return);
    const auto stale = menu.callbacks.onSelect;
    const auto staleValue =
        std::find_if(menu.request.menu.begin(), menu.request.menu.end(),
                     [](const ContextMenuEntry &entry) { return entry.label == "Local/DM ada: 2"; })
            ->value;
    ui.execute("toggle-navigation");
    frame();
    assert(!menu.open && !overflowControl() && !activity(mention) &&
           dispatcher.focusedArea() != overflow);
    auto *narrowSidebar = visibleNode<Sidebar>(ui.root());
    assert(narrowSidebar && narrowSidebar->width() == 56);
    ui.execute("toggle-navigation");
    frame();
    assert(!visibleNode<Sidebar>(ui.root()) && overflowControl() && activity(mention));
    stale(staleValue);
    assert(model.activeBuffer == edgeBuffers[0]);
    openByKey(XKB_KEY_Return);
    ui.execute("jump-channel");
    frame();
    assert(!menu.open && !overflowControl() && !activity(mention));
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(overflowControl() && activity(mention));
    assert(overflowOnlyWidth > 0);
    width = overflowOnlyWidth;
    frame();
    assert(overflowControl() && !activity(mention) &&
           fits(visibleLabelContaining(*overflowControl(), "+4 chats")));
    click(dispatcher, *overflowControl());
    omitted({"@Remote/#release-operations: 17", "Local/#release-operations: 12",
             "Local/#fools: 1", "Local/DM ada: 2"});
    width = 2000;
    frame();
    assert(!menu.open && !overflowControl() && activity(dm));
    ui.execute("toggle-navigation");
    frame();
    assert(visibleCount<Sidebar>(ui.root()) == 1 && !activity(normal));
    ui.execute("toggle-navigation");
    frame();
    auto *sidebar = visibleNode<Sidebar>(ui.root());
    assert(sidebar && sidebar->width() == 56 && !activity(normal));
    ui.execute("toggle-navigation");
    frame();
    assert(visibleCount<Sidebar>(ui.root()) == 0 && activity(normal));
    ui.execute("jump-channel");
    frame();
    auto *jump = areaWithKey(ui.root(), "channel-jump");
    sidebar = visibleNode<Sidebar>(ui.root());
    assert(jump && visible(*jump) && sidebar && sidebar->width() == 56);
    assert(!activity(normal) && !activity(mention));
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(visibleCount<Sidebar>(ui.root()) == 0 && activity(mention));
    // A retained mention at/before the read marker cannot accent newer ordinary unread.
    model.buffers.at(mention).readMarker = "local:" + newestMention;
    model.buffers.at(mention).unread = 0;
    incoming(mention);
    frame();
    card(mention, "Remote/#release-operations: 1", "Remote", "#release-operations", "1");
    model.buffers.at(mention).unread = 0;
    frame();
    assert(!activity(mention));
    // Let Core include fools, then verify the same retained mention classifier.
    model.settings.foolUnread = true;
    incoming(fools, false, false, true, "fool");
    frame();
    assert(!marker(fools) && model.buffers.at(fools).unread == 3);
    // Eligibility changes invalidate style without an unread/message revision.
    model.settings.foolUnread = false;
    frame();
    assert(!marker(fools) && model.buffers.at(fools).unread == 3);
    model.settings.foolRules.clear();
    frame();
    assert(marker(fools));
    model.settings.foolRules = {{"FOOL", "test"}, {"{FOOL}", "test"}};
    incoming(fools, false, false, true, "[fool]");
    frame();
    assert(!marker(fools));
    model.networks["test"].caseMapping = "ascii";
    frame();
    assert(marker(fools));
    ui.execute("toggle-navigation");
    frame();
    sidebar = visibleNode<Sidebar>(ui.root());
    assert(sidebar);
    auto *foolRow = areaWithKey(*sidebar, "buffer:" + fools);
    assert(foolRow && visible(*foolRow));
    assert(labelWithText(*foolRow, "@1"));
    model.networks["test"].caseMapping = "rfc1459";
    frame();
    assert(labelWithText(*foolRow, "1") && !labelWithText(*foolRow, "@1"));
    model.settings.foolRules.clear();
    frame();
    assert(labelWithText(*foolRow, "@3"));
    ui.execute("toggle-navigation");
    ui.execute("toggle-navigation");
    frame();
    const auto identityFits = [&] {
        return fits(statusLabel("status-nick", "Me")) &&
               fits(statusLabel("status-network", "Local"));
    };
    const auto identityVisible = [&] {
        return statusLabel("status-nick", "Me") && statusLabel("status-network", "Local");
    };
    const auto pendingChord = [&] { return statusLabel("status-chord", "c-x"); };
    auto &network = model.networks.at("test");
    auto &history = model.buffers.at(edgeBuffers[2]).initialHistorySync;
    model.status = "Connection feedback";
    history = HistorySyncState::Queued;
    frame();
    auto *historyArea = areaWithKey(*line, "status-history");
    assert(fits(segment(model.status)) && historyArea && visible(*historyArea));
    assert(visibleLabelContaining(*historyArea, "History ") &&
           areaWithTooltip(*historyArea, "History 1 left\nShow queued and loading conversations") ==
               historyArea);
    auto *healthy = segment("Online");
    assert(fits(healthy) && identityFits());
    const auto healthyInk = healthy->color();
    assert(!segment(model.buffers.at(edgeBuffers[0]).target));
    model.status = std::string(160, 'W');
    width = 400;
    nativeKey(ui, dispatcher, 'x', KeyMod::Ctrl);
    frame();
    assert(identityVisible() && fits(pendingChord()));
    auto *feedback = segment(model.status);
    assert(feedback && !fits(feedback));
    network.state = "Failed";
    network.error = "TLS certificate rejected";
    frame();
    auto *failed = segment("Failed");
    assert(fits(failed) && failed->color() != healthyInk);
    assert(fits(segment(network.error)) && fits(pendingChord()) && identityVisible());
    assert(!visible(*historyArea));
    network.error.clear();
    for (const auto state : {"Reconnecting", "Disconnected"}) {
        network.state = state;
        frame();
        assert(fits(segment(state)) && fits(pendingChord()) && identityVisible());
    }
    network.state = "Ready";
    nativeKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    assert(!pendingChord());
    history = HistorySyncState::Idle;
    model.status.clear();
    for (width = 220; width >= 80; width -= 4) {
        frame();
        if (identityFits() && !fits(segment("Online")))
            break;
    }
    assert(width >= 80 && identityFits() && !fits(segment("Online")));
    for (const auto &child : line->children())
        if (visible(*child))
            assert(child->x() >= 0 && child->x() + child->width() <= line->width() + .5f);
    width = 2000;
    for (auto &[id, buffer] : model.buffers)
        buffer.unread = 0;
    model.buffers.at(mention).unread = 1;
    frame();
    auto *retained = activity(mention);
    assert(retained);
    const auto retainedPoint = pointerPoint(*retained);
    model.buffers.at(mention).unread = 0;
    model.buffers.at(normal).unread = 1;
    frame();
    auto *local = activity(normal);
    assert(local && !activity(mention));
    click(dispatcher, *local);
    frame();
    assert(model.activeBuffer == normal);
    for (const auto key : {XKB_KEY_Return, XKB_KEY_space}) {
        ui.execute("buffer:" + mention);
        frame();
        dispatcher.setFocus(activity(normal));
        nativeKey(ui, dispatcher, key);
        frame();
        assert(model.activeBuffer == normal);
    }
    const auto clickPoint = [&](const std::array<float, 2> &point) {
        dispatcher.pointerButton(point[0], point[1], BTN_LEFT, true, 1001, 10010, false);
        dispatcher.pointerButton(point[0], point[1], BTN_LEFT, false, 1002, 10020, false);
        frame();
    };
    ui.execute("buffer:" + mention);
    ui.execute("toggle-navigation");
    frame();
    assert(!activity(normal) && !activity(mention));
    clickPoint(retainedPoint);
    assert(model.activeBuffer == mention);
    ui.execute("toggle-navigation");
    ui.execute("toggle-navigation");
    frame();
    assert(activity(normal));
    model.buffers.at(mention).unread = 1;
    frame();
    const auto clippedPoint = pointerPoint(*activity(normal));
    backToOrigin();
    width = 80;
    frame();
    assert(!activity(normal));
    clickPoint(clippedPoint);
    assert(model.activeBuffer == edgeBuffers[0]);
    if (menu.open)
        menu.closeSelectDropdown();
    width = 2000;
    frame();
    // A count change preserves a live press; retiring the chat cancels it before release.
    ui.setWindowActive(true);
    for (const bool touch : {false, true}) {
        auto *pressed = activity(normal);
        assert(pressed);
        const auto point = pointerPoint(*pressed);
        const auto readMarker = model.buffers.at(normal).readMarker;
        dispatcher.setFocus(pressed);
        ui.beginPointerInteraction(point[0], point[1]);
        assert(!ui.handlePointerButton(BTN_LEFT, true, point[0], point[1], touch));
        dispatcher.pointerButton(point[0], point[1], BTN_LEFT, true, 1101, 11010, touch);
        model.buffers.at(normal).unread = 12;
        frame();
        assert(dispatcher.focusedArea() == pressed);
        assert(dispatcher.capturedArea() == pressed ||
               dispatcher.pendingTouchPressArea() == pressed);
        model.buffers.at(normal).unread = 1;
        model.buffers.at(normal).muted = true;
        frame();
        assert(!activity(normal) && activity(mention));
        assert(dispatcher.focusedArea() != pressed && !dispatcher.pointerCaptured() &&
               dispatcher.pendingTouchPressArea() != pressed);
        assert(ui.handlePointerButton(BTN_LEFT, false, point[0], point[1], touch));
        frame();
        assert(model.activeBuffer == edgeBuffers[0]);
        assert(model.buffers.at(normal).unread == 1 &&
               model.buffers.at(normal).readMarker == readMarker &&
               model.buffers.at(mention).unread == 1);
        model.buffers.at(normal).muted = false;
        frame();
        assert(activity(mention) && activity(normal));
    }
    model.buffers.at(normal).unread = 0;
    model.buffers.at(mention).unread = 0;
    frame();
    assert(!activity(normal) && !activity(mention) && !overflowControl());
    clickPoint(retainedPoint);
    assert(model.activeBuffer == edgeBuffers[0]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void focusedUnreadTransitionCheck(
    blast::Model &model,
    const std::function<void(const std::string &, blast::Message)> &appendMessage) {
    using namespace blast;
    model = edgeModel();
    const std::string id = edgeBuffers[0];
    for (int i = 0; i < 40; ++i) {
        Message message;
        message.id = "focus-history-" + std::to_string(i);
        message.nick = "Peer";
        message.text = "Retained conversation history " + std::to_string(i);
        message.time = "2026-11-07T12:34:56Z";
        message.timestamp = i + 1;
        appendMessage(id, std::move(message));
    }
    auto &buffer = model.buffers.at(id);
    buffer.readMarker = buffer.messages.back().id;
    buffer.unread = 0;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1000, 500, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *transcript = visibleNode<TranscriptView>(ui.root());
    assert(transcript);
    ScrollView *scroll = nullptr;
    for (const auto &child : transcript->children())
        if (auto *candidate = dynamic_cast<ScrollView *>(child.get()))
            scroll = candidate;
    assert(scroll && scroll->maxScrollOffset() > 0);
    scroll->setScrollOffset(scroll->maxScrollOffset() * .75f);
    frame();
    const auto readRequests = [&] {
        return std::count_if(model.actions.begin(), model.actions.end(), [&](const Action &action) {
            return action.type == "read" && action.buffer == id;
        });
    };
    const auto initialReads = readRequests();
    const auto marker = buffer.readMarker;
    ui.setWindowActive(false);
    Message incoming;
    incoming.id = "focus-away-remote";
    incoming.nick = "Peer";
    incoming.text = "Genuine remote arrival while the window is away";
    incoming.time = "2026-11-07T13:00:00Z";
    incoming.timestamp = 1000;
    appendMessage(id, std::move(incoming));
    frame();
    assert(buffer.unread == 1 && buffer.readMarker == marker);
    assert(readRequests() == initialReads);
    auto *follow = followNewestControl(*transcript);
    assert(follow && visible(*follow));
    // Returning to a focused window hides the divider, not the durable unread data.
    ui.setWindowActive(true);
    frame();
    auto *separator = labelWithText(*transcript, "New messages");
    assert(!separator || !visible(*separator));
    assert(buffer.unread == 1 && buffer.readMarker == marker);
    assert(readRequests() == initialReads);
    assert(scroll->maxScrollOffset() - scroll->scrollOffset() > 1);
    ui.setWindowActive(false);
    scroll->setScrollOffset(scroll->maxScrollOffset());
    frame();
    separator = labelWithText(*transcript, "New messages");
    assert(separator && visible(*separator));
    assert(buffer.unread == 1 && buffer.readMarker == marker);
    assert(readRequests() == initialReads);
    ui.setWindowActive(true);
    model.now += 1;
    frame();
    separator = labelWithText(*transcript, "New messages");
    assert(!separator || !visible(*separator));
    assert(readRequests() == initialReads + 1);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

enum class RenameArrivalCase { ActiveSourceMerge, ActiveDestinationMerge, StandaloneRename };

void renameArrivalCheck(
    blast::Model &model,
    const std::function<void(const std::string &, const std::string &)> &renameBuffer,
    const std::function<void(const std::string &, blast::Message)> &appendMessage,
    RenameArrivalCase kind) {
    using namespace blast;
    model = edgeModel();
    const bool collision = kind != RenameArrivalCase::StandaloneRename;
    const bool activeSource = kind != RenameArrivalCase::ActiveDestinationMerge;
    const std::string sourceId = edgeBuffers[0];
    const std::string destinationId = collision ? edgeBuffers[1] : "test/unusedarrival";
    for (const bool source : {true, false}) {
        if (!source && !collision)
            continue;
        for (int i = 0; i < 32; ++i) {
            Message message;
            message.id =
                std::string(source ? "source-old-" : "destination-old-") + std::to_string(i);
            message.nick = "Peer";
            message.text =
                std::string(source ? "Source cached history " : "Destination cached history ") +
                std::to_string(i) + "\nRetain this known conversation viewport.";
            message.time = "2026-11-07T12:34:56Z";
            message.timestamp = i * 2 + (source ? 1 : 2);
            message.arrival = model.now - 10;
            appendMessage(source ? sourceId : destinationId, std::move(message));
        }
    }
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 800, 1);
        ui.root().layout(renderer);
    };
    frame();
    if (collision) {
        ui.execute("buffer:" + destinationId);
        frame();
    }
    const std::string activeId = activeSource ? sourceId : destinationId;
    ui.execute("buffer:" + activeId);
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[activeSource ? 0 : 1]);
    assert(input && visible(*input));
    TranscriptView *transcript = nullptr;
    for (const auto &child : paneFor(*input)->children())
        if (auto *view = dynamic_cast<TranscriptView *>(child.get()))
            transcript = view;
    assert(transcript && visible(*transcript));
    ScrollView *scroll = nullptr;
    for (const auto &child : transcript->children())
        if (auto *candidate = dynamic_cast<ScrollView *>(child.get()))
            scroll = candidate;
    assert(scroll && scroll->maxScrollOffset() > 0);
    auto *follow = followNewestControl(*transcript);
    assert(follow && !visible(*follow));
    scroll->setScrollOffset(scroll->maxScrollOffset() * .5f);
    frame();
    assert(scroll->scrollOffset() > 0 && scroll->maxScrollOffset() - scroll->scrollOffset() > 1);
    assert(visible(*follow));
    dispatcher.setFocus(input->inputArea());
    static_cast<TextInputClient &>(*input).textInputApplyEdit({.commitText = "",
                                                               .preeditText = "compose",
                                                               .preeditCursorBegin = 7,
                                                               .preeditCursorEnd = 7,
                                                               .hasPreedit = true});
    frame();
    const auto composing = input->editingState();
    click(dispatcher, *follow);
    frame();
    assert(!visible(*follow) && scroll->maxScrollOffset() - scroll->scrollOffset() <= 1);
    assert(dispatcher.focusedArea() == input->inputArea() && input->composing() &&
           input->editingStateMatches(composing));
    static_cast<TextInputClient &>(*input).textInputResetPreedit();
    scroll->setScrollOffset(scroll->maxScrollOffset() * .5f);
    frame();
    assert(visible(*follow));

    Message incoming;
    incoming.id = activeSource ? "premerge-source-live" : "premerge-destination-live";
    incoming.nick = "Peer";
    incoming.text = "Only this live arrival should become unseen.";
    incoming.time = "2026-11-07T13:00:00Z";
    incoming.timestamp = 1000;
    incoming.arrival = model.now;
    assert(collision || !model.buffers.contains(destinationId));
    const std::string target = collision ? model.buffers.at(destinationId).target : "UnusedArrival";
    // Both real core operations run before the UI can observe either changed list.
    appendMessage(activeId, std::move(incoming));
    renameBuffer(sourceId, target);
    frame();
    assert(model.activeBuffer == destinationId && !model.buffers.contains(sourceId));
    assert(visible(*transcript) && visible(*follow));
    Button *followButton = nullptr;
    for (auto *node = static_cast<Node *>(follow); node; node = node->parent())
        if (auto *button = dynamic_cast<Button *>(node)) {
            followButton = button;
            break;
        }
    assert(followButton && followButton->enabled());
    const auto followHint = follow->tooltipContent();
    const auto *captionText = std::get_if<std::string>(&followHint);
    assert(captionText);
    const auto &caption = *captionText;
    const auto digit = caption.find_first_of("0123456789");
    assert(digit != std::string::npos);
    int count = 0;
    const auto [end, error] =
        std::from_chars(caption.data() + digit, caption.data() + caption.size(), count);
    assert(error == std::errc{} && end > caption.data() + digit && count == 1);
    assert(input->value() == model.buffers.at(destinationId).draft &&
           input->value().find(edgeDrafts[0]) != std::string::npos);
    if (collision)
        assert(input->value().find(edgeDrafts[1]) != std::string::npos);
    click(dispatcher, *follow);
    frame();
    assert(!visible(*follow) && scroll->maxScrollOffset() - scroll->scrollOffset() <= 1);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void pinnedCurrentSendCheck() {
    using namespace blast;
    auto model = edgeModel();
    const std::string origin = edgeBuffers[0], draft = "pinned source draft";
    model.buffers.at(origin).draft = draft;
    ServerConfig foreign;
    foreign.name = "foreign";
    foreign.host = "foreign.invalid";
    model.servers.push_back(std::move(foreign));
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *input = inputWithText(ui.root(), draft);
    auto *current = areaWithKey(ui.root(), "buffer:" + origin);
    auto *unread = areaWithKey(ui.root(), "sidebar-filter:unread");
    auto *foreignRail = areaWithKey(ui.root(), "server:foreign");
    assert(input && current && unread && foreignRail);
    click(dispatcher, *unread);
    frame();
    assert(visible(*current) &&
           !visible(*areaWithKey(ui.root(), std::string("buffer:") + edgeBuffers[1])));
    auto *name = labelWithText(*current, model.buffers.at(origin).target);
    assert(name && visible(*name) && visible(*input) && input->value() == draft);
    assert(std::none_of(model.buffers.begin(), model.buffers.end(),
                        [](const auto &entry) { return entry.second.server == "foreign"; }));
    click(dispatcher, *foreignRail);
    frame();
    assert(model.settings.workspace.at("selected_server") == "foreign");
    assert(model.activeBuffer == origin && visible(*current) && visible(*name));
    auto *send = composerControl(*input->parent(), ":send");
    assert(send && visible(*send));
    dispatcher.setFocus(send);
    const auto firstAction = model.actions.size();
    nativeKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(std::count_if(
               model.actions.begin() + firstAction, model.actions.end(), [&](const Action &action) {
                   return action.type == "send" && action.buffer == origin && action.text == draft;
               }) == 1);
    assert(std::none_of(
        model.actions.begin() + firstAction, model.actions.end(),
        [&](const Action &action) { return action.type == "send" && action.buffer != origin; }));
    ui.execute("undo");
    frame();
    assert(input->value() == draft && model.buffers.at(origin).draft == draft);
    const auto editorState = input->editingState();
    click(dispatcher, *foreignRail);
    frame();
    assert(model.activeBuffer == origin &&
           model.settings.workspace.at("selected_server") == "foreign");
    for (const auto *target : {"zulu", "zumba"}) {
        auto &buffer = model.buffers["foreign/" + std::string(target)];
        buffer.id = "foreign/" + std::string(target);
        buffer.server = "foreign";
        buffer.target = target;
        buffer.kind = "query";
        buffer.draft = std::string(target) + " foreign draft";
    }
    frame();
    auto *zulu = areaWithKey(ui.root(), "buffer:foreign/zulu");
    auto *zumba = areaWithKey(ui.root(), "buffer:foreign/zumba");
    assert(zulu && zumba && !visible(*zulu) && !visible(*zumba) && visible(*current));
    nativeKey(ui, dispatcher, 'x', KeyMod::Ctrl);
    nativeKey(ui, dispatcher, 'j', 0, 'j');
    frame();
    auto *jump = areaWithKey(ui.root(), "channel-jump");
    assert(jump && visible(*jump) && !visible(*current));
    assert(visible(*zulu) && visible(*zumba) && model.activeBuffer == origin);
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(!visible(*jump) && areaWithKey(ui.root(), "buffer:" + origin) == current);
    assert(visible(*current) && visible(*name) && !visible(*zulu) && !visible(*zumba));
    assert(model.activeBuffer == origin && input->editingStateMatches(editorState));
    assert(model.buffers.at(origin).draft == draft &&
           model.buffers.at("foreign/zulu").draft == "zulu foreign draft" &&
           model.buffers.at("foreign/zumba").draft == "zumba foreign draft");
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);

    // Restore the saved pane, not the pre-reconciliation active buffer. A real activation
    // before the first refresh must still take precedence over the saved rail selection.
    for (bool pendingActivation : {false, true}) {
        auto restored = edgeModel();
        restored.servers = model.servers;
        restored.settings.workspace = model.settings.workspace;
        restored.activeBuffer = edgeBuffers[2];
        Ui restarted(restored, clipboard);
        assert(restored.activeBuffer == origin);
        if (pendingActivation)
            restored.activeBuffer = edgeBuffers[1];
        restarted.update(1600, 1000, 1);
        assert(restored.activeBuffer == (pendingActivation ? edgeBuffers[1] : origin));
        assert(restored.settings.workspace.at("selected_server") ==
               (pendingActivation ? "test" : "foreign"));
    }
}

void minimumPendingPasteBoundsCheck() {
    using namespace blast;
    class PendingClipboard final : public TextClipboard {
      public:
        TextCallback pending;
        std::optional<std::string> clipboardText() override { return std::nullopt; }
        void setClipboardText(std::string) override {}
        void requestClipboardText(TextCallback callback) override { pending = std::move(callback); }
    } clipboard;
    auto model = edgeModel();
    model.settings.scale = 2;
    model.buffers.at(edgeBuffers[0]).draft = "abc";
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(720, minimumWindowHeight(renderer), 1);
        ui.root().layout(renderer);
    };
    const auto bounds = [](const Node &node) {
        std::array<float, 4> result{};
        Node::transformedBounds(&node, result[0], result[1], result[2], result[3]);
        return result;
    };
    frame();
    auto *input = inputWithText(ui.root(), "abc");
    assert(input && visible(*input));
    auto *pane = paneFor(*input);
    Node *composer = input;
    while (composer->parent() != pane)
        composer = composer->parent();
    auto *primaryRow = input->parent();
    auto *plus = composerControl(*composer, ":plus");
    auto *send = composerControl(*composer, ":send");
    assert(plus && send && visible(*plus) && visible(*send));
    const float inputHeight = input->height(), nativeHeight = input->inputArea()->height();
    const auto document = input->editingState();
    auto *inputText = labelWithText(*input, "abc", true);
    assert(inputText && visible(*inputText));
    const float inputFontSize = inputText->fontSize();
    ui.execute("paste");
    assert(clipboard.pending);
    auto deliver = std::move(clipboard.pending);
    deliver(std::string("one\ntwo\nthree\nfour\nfive\nsix"));
    frame();
    auto *insert = composerControl(*composer, ":paste-insert");
    auto *separate = composerControl(*composer, ":paste-send");
    auto *cancel = composerControl(*composer, ":paste-cancel");
    assert(insert && separate && cancel && visible(*insert) && visible(*separate) &&
           visible(*cancel));
    const auto paneBounds = bounds(*pane);
    for (const Node *node :
         std::array<const Node *, 9>{composer, input, input->inputArea(), primaryRow, plus, send,
                                     insert, separate, cancel}) {
        assert(visible(*node));
        const auto assigned = bounds(*node);
        assert(assigned[1] + .5f >= paneBounds[1] && assigned[3] <= paneBounds[3] + .5f);
    }
    for (const auto *area : {input->inputArea(), plus, send, insert, separate, cancel})
        assert(area->width() >= 32 && area->height() >= 32);
    std::uint32_t serial = 30000;
    for (const auto *area : {input->inputArea(), plus, send, insert, separate, cancel}) {
        const auto assigned = bounds(*area);
        auto clipped = assigned;
        for (auto *ancestor = area->parent(); ancestor; ancestor = ancestor->parent())
            if (ancestor->clipChildren()) {
                const auto clip = bounds(*ancestor);
                clipped[0] = std::max(clipped[0], clip[0]);
                clipped[1] = std::max(clipped[1], clip[1]);
                clipped[2] = std::min(clipped[2], clip[2]);
                clipped[3] = std::min(clipped[3], clip[3]);
            }
        assert(clipped[2] - clipped[0] >= 32 && clipped[3] - clipped[1] >= 32);
        assert(clipped[0] <= assigned[0] + .5f && clipped[1] <= assigned[1] + .5f &&
               clipped[2] + .5f >= assigned[2] && clipped[3] + .5f >= assigned[3]);
        if (area != insert && area != separate && area != cancel)
            continue; // Primary Send may intentionally be disabled during confirmation.
        const float x = (clipped[0] + clipped[2]) / 2, y = (clipped[1] + clipped[3]) / 2;
        ui.handlePointerMotion(x, y, false);
        dispatcher.pointerMotion(x, y, ++serial);
        bool hitsControl = false;
        for (auto *hit = static_cast<Node *>(dispatcher.hoveredArea()); hit; hit = hit->parent())
            hitsControl |= hit == area;
        assert(hitsControl);
    }
    assert(std::abs(input->height() - inputHeight) <= .5f &&
           std::abs(input->inputArea()->height() - nativeHeight) <= .5f);
    assert(input->editingStateMatches(document) && model.buffers.at(edgeBuffers[0]).draft == "abc");
    inputText = labelWithText(*input, "abc", true);
    assert(inputText && visible(*inputText) && inputText->fontSize() == inputFontSize);
    assert(std::none_of(model.actions.begin(), model.actions.end(), [](const Action &action) {
        return action.type == "send" || action.type == "command";
    }));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

blast::Model messageActionModel() {
    using namespace blast;
    auto model = edgeModel();
    model.buffers.clear();
    auto &buffer = model.buffers["test/#message-actions"];
    buffer.id = model.activeBuffer = "test/#message-actions";
    buffer.server = "test";
    buffer.target = "#message-actions";
    buffer.kind = "channel";
    buffer.joined = true;
    buffer.draft = "keep this draft";
    for (const auto &[id, nick] :
         {std::pair{"message-older", "OlderPeer"}, std::pair{"message-newest", "NewestPeer"}}) {
        Message message{};
        message.id = id;
        message.nick = nick;
        message.text = std::string(nick) + " real conversation message";
        message.time = "2026-11-07T12:34:56Z";
        buffer.messages.push_back(std::move(message));
    }
    Message presence{};
    presence.id = "presence-tail";
    presence.nick = "PresencePeer";
    presence.text = "Presence is not a selectable real message";
    presence.presence = true;
    presence.time = "2026-11-07T12:35:00Z";
    buffer.messages.push_back(std::move(presence));
    ++buffer.messagesRevision;
    model.networks["test"].caps = {"message-tags"};
    model.networks["test"].state = "Ready";
    return model;
}

void messageReactionPickerCheck() {
    using namespace blast;
    auto model = messageActionModel();
    model.settings.transparency = true;
    model.settings.opacity = .3f;
    const std::string origin = model.activeBuffer, draft = model.buffers.at(origin).draft;
    auto &buffer = model.buffers.at(origin);
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    ui.root().setPopupContext(&menu);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    WindowActions actions{};
    actions.synchronizeLayout = [&] {
        frame();
        return true;
    };
    ui.setWindowActions(std::move(actions));
    frame();
    auto *input = inputWithText(ui.root(), draft);
    auto *transcript = visibleNode<TranscriptView>(ui.root());
    assert(input && transcript && visible(*input));
    auto state = input->editingState();
    state.current.cursorPos = 8;
    state.current.selectionAnchor = 2;
    input->restoreEditingState(state);
    frame();
    const auto document = input->editingState();
    const auto undo = document.history->undo, redo = document.history->redo;
    const auto unchanged = [&] {
        assert(input->editingStateMatches(document) && buffer.draft == draft);
        assert(document.history->undo == undo && document.history->redo == redo);
    };
    const auto composerFocused = [&] {
        assert(dispatcher.focusedArea() == input->inputArea());
        unchanged();
    };
    const auto noMessageActions = [&](std::size_t first) {
        assert(
            std::none_of(model.actions.begin() + first, model.actions.end(), [](const Action &a) {
                return a.type == "react" || a.type == "send" || a.type == "command";
            }));
    };
    const auto feedback = [&] {
        auto *line = visibleNode<ModeLine>(ui.root());
        assert(line);
        auto *label = labelWithText(*line, model.status);
        assert(label && visible(*label));
    };
    const auto selectNewest = [&] {
        composerFocused();
        hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
        frame();
        auto *area = dispatcher.focusedArea();
        assert(area && !area->textInputClient());
        const auto selected = transcript->selectedMessage();
        assert(selected && selected->buffer == origin && selected->nick == "NewestPeer");
        unchanged();
        return area;
    };
    emoji::Picker *picker = nullptr;
    const auto openPicker = [&] {
        const auto first = model.actions.size();
        hostKey(ui, dispatcher, 'e', KeyMod::Ctrl);
        frame();
        auto *shown = visibleNode<emoji::Picker>(ui.root());
        assert(shown);
        if (picker)
            assert(shown == picker);
        picker = shown;
        auto *query = dispatcher.focusedArea()
                          ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                          : nullptr;
        assert(query && query != input && visible(*query) && query->value().empty());
        auto *plate = visibleNode<Box>(*query->parent());
        assert(plate && plate->style().fill.a == 1.f);
        noMessageActions(first);
        unchanged();
        return query;
    };
    const auto typeThumbsup = [&](Input &query) {
        TextInputEdit edit{};
        edit.commitText = "thumbsup";
        edit.hasCommitText = true;
        static_cast<TextInputClient &>(query).textInputApplyEdit(edit);
        frame();
    };
    const auto paints = [&](Node &node) {
        std::vector<Color> result;
        const auto collect = [&](auto &&self, const Node &current) -> void {
            if (!visible(current))
                return;
            if (const auto *rect = dynamic_cast<const RectNode *>(&current))
                result.push_back(rect->style().fill);
            for (const auto &child : current.children())
                self(self, *child);
        };
        collect(collect, node);
        return result;
    };
    {
        // Returning from message navigation to a textbox restores C-e's editing intent.
        selectNewest();
        dispatcher.setFocus(input->inputArea());
        assert(model.settings.bindings.at("message-react") == "C-e");
        const std::string firstLine = "first café é 猫🙂";
        const std::string multiline = firstLine + "\nsecond λ line\n";
        const auto nativeEndOfLine = [&](Input &field, bool composer) {
            field.restoreEditingState(Input::EditingState{});
            assert(field.insertText(multiline));
            assert(field.insertText("undo probe"));
            hostKey(ui, dispatcher, 'z', KeyMod::Ctrl);
            assert(field.value() == multiline);
            const auto document = field.editingState();
            const auto savedUndo = document.history->undo, savedRedo = document.history->redo;
            assert(!savedUndo.empty() && !savedRedo.empty());
            for (const auto &[cursor, expected] :
                 {std::pair{std::size_t{6}, firstLine.size()},
                  std::pair{firstLine.size(), firstLine.size()},
                  std::pair{firstLine.size() + 1, multiline.size() - 1},
                  std::pair{multiline.size(), multiline.size()}}) {
                auto before = document;
                before.current.cursorPos = cursor;
                before.current.selectionAnchor = 0;
                field.restoreEditingState(before);
                frame();
                const auto firstAction = model.actions.size();
                const auto status = model.status;
                hostKey(ui, dispatcher, 'e', KeyMod::Ctrl);
                frame();
                const auto after = field.editingState();
                assert(after.current.value == multiline && field.cursorPosition() == expected &&
                       field.selectionAnchor() == (composer ? 0 : expected));
                assert(after.history == document.history && after.history->undo == savedUndo &&
                       after.history->redo == savedRedo);
                assert(dispatcher.focusedArea() == field.inputArea());
                assert(model.actions.size() == firstAction && model.status == status);
                assert(!visibleNode<emoji::Picker>(ui.root()) && !menu.open);
            }
        };
        nativeEndOfLine(*input, true);
        input->restoreEditingState(document);
        frame();
        unchanged();
        // The real attachment affordance is available only for an empty composer.
        input->restoreEditingState(Input::EditingState{});
        frame();
        assert(input->value().empty() && buffer.draft.empty());
        auto *paperclip = composerControl(ui.root(), "upload");
        assert(paperclip && visible(*paperclip));
        click(dispatcher, *paperclip);
        menu.select("Text / paste…");
        frame();
        auto *pasteArea = areaWithKey(ui.root(), "upload-text");
        auto *paste = pasteArea ? dynamic_cast<Input *>(pasteArea->textInputClient()) : nullptr;
        assert(paste && visible(*paste) && dispatcher.focusedArea() == pasteArea);
        nativeEndOfLine(*paste, false);
        auto *cancel = areaWithKey(ui.root(), "upload-close");
        assert(cancel && visible(*cancel));
        click(dispatcher, *cancel);
        frame();
        dispatcher.setFocus(input->inputArea());
        input->restoreEditingState(document);
        frame();
        unchanged();
    }

    {
        auto *modalOrigin = selectNewest();
        const std::string transcriptFocusKey{modalOrigin->tabFocusKey()};
        const auto peopleMode = model.settings.peopleMode;
        for (const bool noFocus : {false, true}) {
            dispatcher.setFocus(noFocus ? nullptr : modalOrigin);
            for (const auto people :
                 {SidebarMode::Expanded, SidebarMode::Compact, SidebarMode::Hidden}) {
                auto *toggle = headerTool(*input, "People");
                assert(visible(*toggle));
                click(dispatcher, *toggle);
                frame();
                assert(model.settings.peopleMode == people);
                presentation(ui, model, origin, people);
                if (noFocus) {
                    assert(!dispatcher.focusedArea());
                } else {
                    assert(dispatcher.focusedArea() &&
                           dispatcher.focusedArea()->tabFocusKey() == transcriptFocusKey);
                    const auto selected = transcript->selectedMessage();
                    assert(selected && selected->buffer == origin &&
                           selected->nick == "NewestPeer");
                }
                unchanged();
            }
            assert(model.settings.peopleMode == peopleMode);
        }
        modalOrigin = areaWithKey(ui.root(), transcriptFocusKey);
        assert(modalOrigin && visible(*modalOrigin));
        dispatcher.setFocus(modalOrigin);
        const auto restoredSelection = transcript->selectedMessage();
        assert(restoredSelection && restoredSelection->buffer == origin &&
               restoredSelection->nick == "NewestPeer");
        for (int index = 0; index < 40; ++index) {
            auto target = "zz-picker-overflow-" + std::to_string(index);
            const auto id = "test/" + target;
            auto &entry = model.buffers[id];
            entry.id = id;
            entry.server = "test";
            entry.target = std::move(target);
            entry.kind = "query";
        }
        frame();
        auto *channel = areaWithKey(ui.root(), "buffer:" + origin);
        assert(channel && visible(*channel));
        ScrollView *viewport = nullptr;
        for (Node *node = channel->parent(); node; node = node->parent())
            if (auto *candidate = dynamic_cast<ScrollView *>(node))
                viewport = candidate;
        assert(viewport && viewport->maxScrollOffset() > 0);
        const auto touchPoint = pointerPoint(*channel);
        std::uint32_t serial = 40000;
        assert(!ui.prepareTouchPress());
        dispatcher.pointerEnter(touchPoint[0], touchPoint[1], ++serial);
        assert(!ui.prepareTouchPress());
        ui.beginPointerInteraction(touchPoint[0], touchPoint[1]);
        assert(!ui.handlePointerButton(BTN_LEFT, true, touchPoint[0], touchPoint[1], true));
        ++serial;
        assert(dispatcher.pointerButton(touchPoint[0], touchPoint[1], BTN_LEFT, true, serial,
                                        serial * 10, true));
        assert(!channel->pressed() && !dispatcher.pointerCaptured());
        const auto first = model.actions.size();
        auto *query = openPicker();
        assert(ui.retiredTouch());
        const auto mousePoint = pointerPoint(*query->inputArea());
        dispatcher.pointerEnter(mousePoint[0], mousePoint[1], ++serial);
        ui.prepareMousePress();
        ui.beginPointerInteraction(mousePoint[0], mousePoint[1]);
        assert(!ui.handlePointerButton(BTN_LEFT, true, mousePoint[0], mousePoint[1], false));
        ++serial;
        assert(dispatcher.pointerButton(mousePoint[0], mousePoint[1], BTN_LEFT, true, serial,
                                        serial * 10, false));
        assert(query->inputArea()->pressed() && dispatcher.pointerCaptured());
        const auto heldQuery = query->editingState();
        const bool motionRetired = ui.retiredTouch();
        if (!motionRetired) {
            ui.handlePointerMotion(touchPoint[0], touchPoint[1] - 48, true);
            dispatcher.pointerMotion(touchPoint[0], touchPoint[1] - 48, ++serial);
        }
        assert(motionRetired);
        ui.discardPointerRelease(BTN_LEFT, true);
        const bool leaveConsumed = ui.consumeTouchLeave();
        if (!leaveConsumed)
            dispatcher.pointerLeave();
        assert(leaveConsumed);
        frame();
        assert(query->inputArea()->pressed() && dispatcher.pointerCaptured());
        assert(dispatcher.focusedArea() == query->inputArea());
        assert(query->editingStateMatches(heldQuery));
        noMessageActions(first);
        unchanged();
        assert(!ui.handlePointerButton(BTN_LEFT, false, mousePoint[0], mousePoint[1], false));
        ++serial;
        assert(dispatcher.pointerButton(mousePoint[0], mousePoint[1], BTN_LEFT, false, serial,
                                        serial * 10, false));
        frame();
        assert(!dispatcher.pointerCaptured() && visible(*picker));
        noMessageActions(first);
        unchanged();
        hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
        assert(!visible(*picker) && dispatcher.focusedArea() == modalOrigin);
        hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
        frame();
        composerFocused();
    }

    auto *reactionOrigin = selectNewest();
    const auto firstReaction = model.actions.size();
    auto *query = openPicker();
    auto *results = visibleNode<emoji::CompletionView>(*picker);
    assert(results);
    const auto initialPaint = paints(*results);
    hostKey(ui, dispatcher, 'n', KeyMod::Ctrl);
    frame();
    assert(paints(*results) != initialPaint && dispatcher.focusedArea() == query->inputArea());
    hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
    frame();
    assert(paints(*results) == initialPaint && query->value().empty());
    typeThumbsup(*query);
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(!visible(*picker));
    assert(std::count_if(model.actions.begin() + firstReaction, model.actions.end(),
                         [&](const Action &a) {
                             return a.type == "react" && a.buffer == origin &&
                                    a.extra == "message-newest" && a.text == "👍";
                         }) == 1);
    assert(dispatcher.focusedArea() == reactionOrigin && !reactionOrigin->textInputClient());
    unchanged();
    hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
    frame();
    const auto previous = transcript->selectedMessage();
    assert(previous && previous->nick == "OlderPeer" && dispatcher.focusedArea() == reactionOrigin);
    hostKey(ui, dispatcher, 'n', KeyMod::Ctrl);
    frame();
    const auto resumed = transcript->selectedMessage();
    assert(resumed && resumed->nick == "NewestPeer" && dispatcher.focusedArea() == reactionOrigin);
    unchanged();
    hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    composerFocused();

    for (const bool controlCancel : {false, true}) {
        auto *selectedArea = selectNewest();
        query = openPicker();
        const auto first = model.actions.size();
        TextInputEdit preedit{};
        preedit.preeditText = "a";
        preedit.preeditCursorBegin = preedit.preeditCursorEnd = 1;
        preedit.hasPreedit = true;
        static_cast<TextInputClient &>(*query).textInputApplyEdit(preedit);
        frame();
        const auto composing = query->editingState();
        assert(query->composing());
        auto *preeditResults = visibleNode<emoji::CompletionView>(*picker);
        assert(preeditResults);
        const auto preeditPaint = paints(*preeditResults);
        for (const auto sym : {XKB_KEY_n, XKB_KEY_p, XKB_KEY_Return}) {
            hostKey(ui, dispatcher, sym, sym == XKB_KEY_Return ? 0 : KeyMod::Ctrl);
            frame();
            assert(visible(*picker) && query->editingStateMatches(composing) &&
                   paints(*preeditResults) == preeditPaint);
            noMessageActions(first);
            unchanged();
        }
        if (controlCancel)
            hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
        else
            hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
        assert(visible(*picker) && !query->composing() && query->value().empty() &&
               dispatcher.focusedArea() == query->inputArea());
        if (controlCancel)
            hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
        else
            hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
        assert(!visible(*picker) && dispatcher.focusedArea() == selectedArea &&
               !selectedArea->textInputClient());
        unchanged();
        noMessageActions(first);
        hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
        frame();
        composerFocused();
    }

    auto *selectedArea = selectNewest();
    const auto beforeContext = model.actions.size();
    hostKey(ui, dispatcher, XKB_KEY_Menu);
    assert(menu.open);
    menu.select("Choose emoji…");
    frame();
    assert(visibleNode<emoji::Picker>(ui.root()) == picker);
    query = dispatcher.focusedArea()
                ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                : nullptr;
    assert(query && query != input);
    noMessageActions(beforeContext);
    auto *send = composerControl(*input->parent(), ":send");
    assert(send && visible(*send));
    const auto outside = pointerPoint(*send);
    assert(!query->parent()->containsScenePoint(outside[0], outside[1]));
    std::uint32_t serial = 40000;
    for (const bool pressed : {true, false}) {
        ++serial;
        if (pressed)
            ui.beginPointerInteraction(outside[0], outside[1]);
        if (!ui.handlePointerButton(BTN_LEFT, pressed, outside[0], outside[1], false))
            dispatcher.pointerButton(outside[0], outside[1], BTN_LEFT, pressed, serial, serial * 10,
                                     false);
    }
    frame();
    assert(!visible(*picker) && dispatcher.focusedArea() == selectedArea);
    noMessageActions(beforeContext);
    unchanged();
    hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    composerFocused();

    selectNewest();
    const auto contextTarget = transcript->selectedMessage();
    assert(contextTarget && contextTarget->anchor);
    const auto contextBounds = *contextTarget->anchor;
    hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    composerFocused();
    const auto firstContextReaction = model.actions.size();
    const std::array<float, 2> contextPoint{contextBounds.x + contextBounds.width / 2,
                                            contextBounds.y + contextBounds.height / 2};
    for (const bool pressed : {true, false}) {
        ++serial;
        if (pressed)
            ui.beginPointerInteraction(contextPoint[0], contextPoint[1]);
        if (!ui.handlePointerButton(BTN_RIGHT, pressed, contextPoint[0], contextPoint[1], false))
            dispatcher.pointerButton(contextPoint[0], contextPoint[1], BTN_RIGHT, pressed, serial,
                                     serial * 10, false);
    }
    frame();
    assert(menu.open);
    composerFocused();
    menu.select("Choose emoji…");
    frame();
    assert(visibleNode<emoji::Picker>(ui.root()) == picker);
    query = dispatcher.focusedArea()
                ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                : nullptr;
    assert(query && query != input);
    noMessageActions(firstContextReaction);
    typeThumbsup(*query);
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(!visible(*picker));
    assert(std::count_if(model.actions.begin() + firstContextReaction, model.actions.end(),
                         [&](const Action &a) {
                             return a.type == "react" && a.buffer == origin &&
                                    a.extra == "message-newest" && a.text == "👍";
                         }) == 1);
    composerFocused();

    auto *capabilityOrigin = selectNewest();
    query = openPicker();
    typeThumbsup(*query);
    model.networks["test"].caps.clear();
    const auto beforeCapabilityChange = model.actions.size();
    const std::string capabilityStatus = "Waiting for capability revalidation";
    model.status = capabilityStatus;
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(!visible(*picker) && model.status != capabilityStatus);
    noMessageActions(beforeCapabilityChange);
    feedback();
    assert(dispatcher.focusedArea() == capabilityOrigin && !capabilityOrigin->textInputClient());
    unchanged();
    const std::string unsupportedStatus = "Waiting for unsupported reaction feedback";
    model.status = unsupportedStatus;
    hostKey(ui, dispatcher, 'e', KeyMod::Ctrl);
    frame();
    assert(!visible(*picker) && model.status != unsupportedStatus);
    assert(dispatcher.focusedArea() == capabilityOrigin);
    noMessageActions(beforeCapabilityChange);
    feedback();
    unchanged();
    hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    composerFocused();
    model.networks["test"].caps = {"message-tags"};
    frame();

    auto *removalOrigin = selectNewest();
    query = openPicker();
    typeThumbsup(*query);
    std::erase_if(buffer.messages,
                  [](const Message &message) { return message.id == "message-newest"; });
    ++buffer.messagesRevision;
    const auto beforeRemoval = model.actions.size();
    const std::string removalStatus = "Waiting for source-message revalidation";
    model.status = removalStatus;
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(!visible(*picker) && model.status != removalStatus);
    noMessageActions(beforeRemoval);
    feedback();
    assert(dispatcher.focusedArea() == removalOrigin && !removalOrigin->textInputClient());
    unchanged();
    hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    composerFocused();

    TextInputEdit preedit{};
    preedit.preeditText = "猫";
    preedit.preeditCursorBegin = preedit.preeditCursorEnd = 3;
    preedit.hasPreedit = true;
    static_cast<TextInputClient &>(*input).textInputApplyEdit(preedit);
    frame();
    const auto composing = input->editingState();
    assert(input->composing());
    const auto beforeComposerIme = model.actions.size();
    for (const auto sym : {'p', 'n', 'e', 'r'}) {
        const std::string prior = "Waiting for composition-safe message command";
        model.status = prior;
        hostKey(ui, dispatcher, sym, KeyMod::Ctrl);
        frame();
        assert(input->composing() && input->editingStateMatches(composing) &&
               dispatcher.focusedArea() == input->inputArea() && !visible(*picker));
        assert(model.status != prior);
        feedback();
        noMessageActions(beforeComposerIme);
    }
    static_cast<TextInputClient &>(*input).textInputResetPreedit();
    frame();
    composerFocused();
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void messageReplyCheck() {
    using namespace blast;
    for (const bool tagged : {true, false}) {
        auto model = messageActionModel();
        model.settings.messageLayouts[model.activeBuffer] = MessageLayout::Bubbles;
        // Keep the body marker separate from nick-token styling: native text is fragmented.
        model.buffers.at(model.activeBuffer).messages[1].text =
            "ReplyTailBody real conversation message";
        auto &replyMessages = model.buffers.at(model.activeBuffer).messages;
        for (int i = 0; i < 48; ++i) {
            Message message{};
            message.id = "reply-baseline-" + std::to_string(i);
            message.nick = "BaselinePeer";
            message.text = "Reply baseline history " + std::to_string(i);
            message.time = "2026-11-07T12:30:00Z";
            replyMessages.insert(replyMessages.begin(), std::move(message));
        }
        ++model.buffers.at(model.activeBuffer).messagesRevision;
        const std::string origin = model.activeBuffer, draft = model.buffers.at(origin).draft;
        const std::string otherId = "test/#reply-other";
        auto &other = model.buffers[otherId];
        other.id = otherId;
        other.server = "test";
        other.target = "#reply-other";
        other.kind = "channel";
        other.joined = true;
        other.draft = "unrelated draft";
        if (!tagged)
            model.networks["test"].caps.clear();
        Clipboard clipboard;
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        float windowWidth = 1600;
        const auto frame = [&] {
            ui.update(windowWidth, 1000, 1);
            ui.root().layout(renderer);
            ui.root().layout(renderer);
        };
        WindowActions actions{};
        actions.synchronizeLayout = [&] {
            frame();
            return true;
        };
        ui.setWindowActions(std::move(actions));
        frame();
        auto *input = inputWithText(ui.root(), draft);
        assert(input && visible(*input));
        dispatcher.setFocus(input->inputArea());
        assert(input->insertText("!"));
        hostKey(ui, dispatcher, XKB_KEY_BackSpace);
        assert(input->insertText("?"));
        hostKey(ui, dispatcher, 'z', KeyMod::Ctrl);
        frame();
        assert(input->value() == draft && !input->editingState().history->undo.empty() &&
               !input->editingState().history->redo.empty());
        auto state = input->editingState();
        state.current.cursorPos = 8;
        state.current.selectionAnchor = 2;
        input->restoreEditingState(state);
        frame();
        const auto before = input->editingState();
        hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
        frame();
        auto *selected = dispatcher.focusedArea();
        assert(selected && !selected->textInputClient());
        auto *history = visibleNode<TranscriptView>(*paneFor(*input));
        auto *historyScroll = history ? visibleNode<ScrollView>(*history) : nullptr;
        assert(history && historyScroll);
        const auto originalTarget = history->selectedMessage();
        assert(originalTarget && originalTarget->nick == "NewestPeer");
        const auto bounds = [](const Node &node) {
            std::array<float, 4> result{};
            Node::transformedBounds(&node, result[0], result[1], result[2], result[3]);
            return result;
        };
        const auto latestBounds = [&] {
            TextNode *found = nullptr;
            const auto visit = [&](auto &&self, Node &node) -> void {
                if (!visible(node))
                    return;
                if (auto *text = dynamic_cast<TextNode *>(&node);
                    text && text->text().contains("ReplyTailBody"))
                    found = text;
                for (const auto &child : node.children())
                    self(self, *child);
            };
            visit(visit, *history);
            assert(found);
            const auto measured = renderer.measureText(
                found->text(), found->fontSize(), found->font(), found->maxWidth(),
                found->maxLines(), found->textAlign(), found->ellipsize(), found->useMarkup());
            const auto rect = bounds(*found);
            assert(measured.inkRight > measured.inkLeft && measured.inkBottom > measured.inkTop);
            return std::array<float, 4>{rect[0] + measured.inkLeft, rect[1] + measured.inkTop,
                                        rect[0] + measured.inkRight, rect[1] + measured.inkBottom};
        };
        Node *composer = input;
        auto *pane = paneFor(*input);
        while (composer->parent() != pane)
            composer = composer->parent();
        const auto composerBounds = bounds(*composer), inputBounds = bounds(*input);
        const auto latestBeforeReply = latestBounds();
        assert(historyScroll->maxScrollOffset() > 1.f);
        const float contentViewportHeight = historyScroll->contentViewportHeight();
        const float historyHeight = history->height(), viewportHeight = historyScroll->height();
        const auto historyBounds = bounds(*history);
        Node *card = nullptr;
        const auto stableReplyGeometry = [&](bool replying = true, float typingHeight = 0) {
            const float reserved =
                replying ? std::max(0.f, historyBounds[3] - bounds(*card)[1]) : 0;
            assert(std::abs(history->height() - historyHeight) < .1f &&
                   std::abs(historyScroll->height() - (viewportHeight - reserved)) < .1f &&
                   std::abs(historyScroll->contentViewportHeight() -
                            (contentViewportHeight - reserved)) < .1f);
            const auto latest = latestBounds(), currentComposer = bounds(*composer),
                       currentInput = bounds(*input);
            assert(std::abs(latest[1] - latestBeforeReply[1] + reserved + typingHeight) < 1.f);
            for (std::size_t i = 0; i < latest.size(); ++i) {
                assert(std::abs(currentComposer[i] - composerBounds[i]) < .5f);
                assert(std::abs(currentInput[i] - inputBounds[i]) < .5f);
            }
            if (replying)
                assert(std::abs(bounds(*historyScroll)[3] - bounds(*card)[1]) < .1f &&
                       std::abs(bounds(*composer)[1] - bounds(*card)[3] -
                                4 * model.settings.scale) < .1f);
            if (replying)
                assert(latest[3] <= bounds(*card)[1] - typingHeight + .5f);
        };
        hostKey(ui, dispatcher, 'r', KeyMod::Ctrl);
        frame();
        assert(dispatcher.focusedArea() == input->inputArea());
        auto *cancelReply = composerControl(*pane, ":reply-cancel");
        assert(cancelReply);
        const auto beforeUndo = before.history->undo, beforeRedo = before.history->redo;
        assert(visible(*cancelReply) && input->editingStateMatches(before) &&
               before.history->undo == beforeUndo && before.history->redo == beforeRedo);
        const auto &buffer = model.buffers.at(origin);
        const auto source =
            std::find_if(buffer.messages.begin(), buffer.messages.end(),
                         [](const Message &message) { return message.id == "message-newest"; });
        assert(source != buffer.messages.end());
        // Locate the shared native card by its content, not its private child ordering.
        card = cancelReply;
        while (card && !labelWithText(*card, source->text))
            card = card->parent();
        assert(card && card != composer && visible(*card));
        auto *excerpt = labelWithText(*card, source->text);
        auto *heading = visibleLabelContaining(*card, ">" + source->nick + "</span>");
        assert(heading && excerpt && heading != excerpt && visible(*excerpt));
        auto *headingText = visibleNode<TextNode>(*heading);
        auto *excerptText = visibleNode<TextNode>(*excerpt);
        assert(headingText && excerptText && headingText->useMarkup() && excerptText->useMarkup());
        const auto authorEnd = heading->text().find(">" + source->nick + "</span>");
        const auto authorStart = heading->text().rfind("<span", authorEnd);
        assert(authorStart != std::string::npos);
        const auto authorStyle = heading->text().substr(authorStart, authorEnd - authorStart);
        assert(authorStyle.contains("weight=\"bold\"") &&
               authorStyle.contains("foreground=\"" +
                                    formatRgbHex(nickColor(model, source->nick, buffer.server)) +
                                    "\""));
        const auto within = [&](const Node &node, const Node &owner) {
            const auto child = bounds(node), parent = bounds(owner);
            assert(child[2] > child[0] && child[3] > child[1]);
            assert(child[0] + .5f >= parent[0] && child[1] + .5f >= parent[1] &&
                   child[2] <= parent[2] + .5f && child[3] <= parent[3] + .5f);
        };
        within(*card, *pane);
        stableReplyGeometry();
        for (const Node *node : std::array<const Node *, 3>{heading, excerpt, cancelReply})
            within(*node, *card);
        const auto headingBounds = bounds(*heading), excerptBounds = bounds(*excerpt),
                   cancelBounds = bounds(*cancelReply);
        assert(headingBounds[3] <= excerptBounds[1] + .5f &&
               headingBounds[2] <= cancelBounds[0] + .5f &&
               excerptBounds[2] <= cancelBounds[0] + .5f);
        assert(headingText->maxLines() == 1 && excerptText->maxLines() == 1);
        const Message originalSource = *source;
        auto &longSource =
            model.buffers.at(origin)
                .messages[static_cast<std::size_t>(source - buffer.messages.begin())];
        longSource.nick = "作者";
        longSource.text = "\x02ONEexcerpt";
        for (int i = 0; i < 256; ++i) {
            longSource.nick += "長い猫😀";
            longSource.text += "長い猫😀";
        }
        longSource.text += "\x02\x1d終\x1d";
        const Message rawSource = longSource;
        ++model.buffers.at(origin).messagesRevision;
        for (const float scale : {1.f, 1.25f, 1.f}) {
            model.settings.scale = scale;
            theme.update(model);
            for (const float width : {1600.f, 900.f, 1600.f}) {
                windowWidth = width;
                frame();
                assert(card->parent() && card->parent()->width() == 0 &&
                       card->parent()->height() == 0);
                for (int pass = 0; pass < 3; ++pass) {
                    ui.root().layout(renderer);
                    within(*card, *pane);
                    within(*cancelReply, *card);
                    within(*cancelReply, *pane);
                    const auto cardBounds = bounds(*card), hit = bounds(*cancelReply);
                    const auto historyBounds = bounds(*historyScroll);
                    assert(cardBounds[0] + .5f >= historyBounds[0] &&
                           cardBounds[2] <= historyBounds[2] + .5f &&
                           cardBounds[1] + .5f >= historyBounds[3] &&
                           cardBounds[3] <= bounds(*composer)[1] + .5f);
                    assert(dispatcher.inputAreaAt((hit[0] + hit[2]) / 2, (hit[1] + hit[3]) / 2) ==
                           cancelReply);
                    RectNode *outline = nullptr;
                    const auto findOutline = [&](auto &&self, Node &node) -> void {
                        if (!node.visible())
                            return;
                        if (auto *rect = dynamic_cast<RectNode *>(&node);
                            rect && rect->style().borderWidth > 0 && rect->style().border.a > 0 &&
                            std::abs(rect->width() - card->width()) < .5f &&
                            std::abs(rect->height() - card->height()) < .5f)
                            outline = rect;
                        for (const auto &child : node.children())
                            self(self, *child);
                    };
                    findOutline(findOutline, *card);
                    assert(outline);
                    within(*outline, *pane);
                    int lines = 0;
                    for (auto *text : {headingText, excerptText}) {
                        within(*text->parent(), *card);
                        const auto textBounds = bounds(*text);
                        const auto measured = renderer.measureText(
                            text->text(), text->fontSize(), text->font(), text->maxWidth(),
                            text->maxLines(), text->textAlign(), text->ellipsize(),
                            text->useMarkup());
                        const auto natural = renderer.measureText(
                            text->text(), text->fontSize(), text->font(), 0, 1, text->textAlign(),
                            text->ellipsize(), text->useMarkup());
                        lines += measured.lineCount;
                        assert(text->ellipsize() == TextEllipsize::End && text->maxLines() == 1 &&
                               text->maxWidth() > 0 &&
                               text->maxWidth() <= hit[0] - textBounds[0] + .5f &&
                               textBounds[2] <= hit[0] + .5f && natural.width > text->maxWidth() &&
                               measured.width <= text->maxWidth() + .5f &&
                               textBounds[0] + measured.inkLeft >= cardBounds[0] - .5f &&
                               textBounds[0] + measured.inkRight <= hit[0] + .5f);
                    }
                    assert(lines == 2 && bounds(*heading)[3] <= bounds(*excerpt)[1] + .5f &&
                           excerptText->text().contains("ONEexcerpt") &&
                           excerptText->text().contains("weight=\"bold\"") &&
                           excerptText->text().contains("style=\"italic\"") &&
                           input->editingState().current == before.current &&
                           before.history->undo == beforeUndo &&
                           before.history->redo == beforeRedo &&
                           model.buffers.at(origin).draft == draft &&
                           longSource.nick == rawSource.nick && longSource.text == rawSource.text);
                }
            }
        }
        longSource = originalSource;
        ++model.buffers.at(origin).messagesRevision;
        windowWidth = 1600;
        frame();
        stableReplyGeometry();
        // Cancel removes only the local reply selection, never draft text or native undo.
        click(dispatcher, *cancelReply);
        frame();
        stableReplyGeometry(false);
        const auto hiddenCardBounds = bounds(*card);
        const float emptyX = (hiddenCardBounds[0] + hiddenCardBounds[2]) * .5f;
        const float emptyY = (hiddenCardBounds[1] + hiddenCardBounds[3]) * .5f;
        assert(dispatcher.inputAreaAt(emptyX, emptyY) != cancelReply);
        assert(!visible(*cancelReply) && input->editingStateMatches(before) &&
               before.history->undo == beforeUndo && before.history->redo == beforeRedo);
        hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
        hostKey(ui, dispatcher, 'r', KeyMod::Ctrl);
        frame();
        assert(visible(*cancelReply) && input->editingStateMatches(before));
        stableReplyGeometry();
        const float idleReplyMaximum = historyScroll->maxScrollOffset();
        for (const int phase : {0, 1, 2, 3, 0}) {
            auto &live = model.buffers.at(origin);
            live.typing.clear();
            model.settings.typingReceive = phase != 3;
            if (phase != 0)
                live.typing["OverlayPeer"] = model.now - (phase == 2 ? 30 : 0);
            frame();
            const float typingHeight =
                phase == 1 ? typingIndicatorHeight(renderer, model.settings.scale,
                                                   messageTextSize(model.settings, live))
                           : 0;
            stableReplyGeometry(true, typingHeight);
            if (phase == 1) {
                auto *typingLabel = visibleLabelContaining(*history, "OverlayPeer");
                assert(typingLabel && latestBounds()[3] <= bounds(*typingLabel)[1] + .5f &&
                       bounds(*typingLabel)[3] <= bounds(*card)[1] + .5f);
                click(dispatcher, *cancelReply);
                frame();
                stableReplyGeometry(false, typingHeight);
                assert(history->replyToMessage(*originalTarget));
                frame();
                stableReplyGeometry(true, typingHeight);
            }
            if (phase == 1)
                assert(historyScroll->maxScrollOffset() > idleReplyMaximum + .1f);
            assert(visible(*cancelReply) && input->editingStateMatches(before) &&
                   before.history->undo == beforeUndo && before.history->redo == beforeRedo);
        }
        // Materialize and scroll real history while the hosted reply remains visible.
        // Keep the existing newest reply/source and the earlier layout/toggle checks intact.
        std::vector<Message> olderMessages;
        olderMessages.reserve(160);
        for (int i = 0; i < 160; ++i) {
            Message message{};
            message.id = "reply-history-" + std::to_string(i);
            message.nick = "HistoryPeer";
            message.text = "Earlier reply history " + std::to_string(i);
            message.time = "2026-11-07T12:30:00Z";
            olderMessages.push_back(std::move(message));
        }
        auto &live = model.buffers.at(origin);
        live.messages.insert(live.messages.begin(), std::make_move_iterator(olderMessages.begin()),
                             std::make_move_iterator(olderMessages.end()));
        ++live.messagesRevision;
        frame();
        assert(historyScroll->maxScrollOffset() > historyScroll->height() * 2);
        assert(visible(*cancelReply) && dispatcher.focusedArea() == input->inputArea());
        for (const bool following : {true, false}) {
            historyScroll->setScrollOffset(historyScroll->maxScrollOffset() -
                                           (following ? 0.f : 240.f));
            frame();
            const float offset = historyScroll->scrollOffset(),
                        maximum = historyScroll->maxScrollOffset(),
                        viewport = historyScroll->contentViewportHeight(),
                        reserved = std::max(0.f, historyBounds[3] - bounds(*card)[1]);
            const auto latest = latestBounds(), editor = bounds(*input),
                       composerRect = bounds(*composer);
            for (const bool replying : {false, true, false, true}) {
                if (replying)
                    assert(history->replyToMessage(*originalTarget));
                else
                    click(dispatcher, *cancelReply);
                frame();
                const float reclaimed = replying ? 0 : reserved;
                assert(visible(*cancelReply) == replying &&
                       std::abs(historyScroll->maxScrollOffset() - (maximum - reclaimed)) < 1.f &&
                       std::abs(historyScroll->contentViewportHeight() - (viewport + reclaimed)) <
                           .1f &&
                       std::abs(historyScroll->height() - (viewport + reclaimed)) < .1f &&
                       std::abs(historyScroll->scrollOffset() -
                                (following ? historyScroll->maxScrollOffset() : offset)) < 1.f &&
                       input->editingStateMatches(before) && live.draft == draft);
                const auto current = latestBounds(), currentEditor = bounds(*input),
                           currentComposer = bounds(*composer);
                for (std::size_t i = 0; i < latest.size(); ++i) {
                    assert(std::abs(currentEditor[i] - editor[i]) < .5f);
                    assert(std::abs(currentComposer[i] - composerRect[i]) < .5f);
                }
                assert(std::abs(current[1] - (latest[1] + (following ? reclaimed : 0))) < 1.f);
                if (replying && following)
                    assert(current[3] <= bounds(*historyScroll)[3] + .5f);
                if (replying)
                    assert(std::abs(bounds(*historyScroll)[3] - bounds(*card)[1]) < .1f &&
                           std::abs(bounds(*composer)[1] - bounds(*card)[3] -
                                    4 * model.settings.scale) < .1f);
            }
        }
        const float beforeHistoryScroll = historyScroll->scrollOffset();
        for (int i = 0; i < 4; ++i) {
            hostKey(ui, dispatcher, XKB_KEY_Page_Up);
            frame();
        }
        assert(historyScroll->scrollOffset() < beforeHistoryScroll - historyScroll->height() &&
               historyScroll->maxScrollOffset() - historyScroll->scrollOffset() >
                   historyScroll->height() &&
               visible(*cancelReply) && dispatcher.focusedArea() == input->inputArea());
        const float scrolledOffset = historyScroll->scrollOffset();
        const float scrolledMaximum = historyScroll->maxScrollOffset();
        const float scrolledViewport = historyScroll->height();
        const float scrolledReplySpace = std::max(0.f, bounds(*history)[3] - bounds(*card)[1]);
        const auto replyTarget = history->resolveMessage(*originalTarget);
        assert(replyTarget && replyTarget->nick == "NewestPeer" && !replyTarget->anchor);
        const auto scrolledEditor = input->editingState();
        const auto unchangedScrolledDraft = [&] {
            assert(input->editingStateMatches(before) && live.draft == draft &&
                   before.history->undo == beforeUndo && before.history->redo == beforeRedo);
            const auto current = input->editingState();
            assert(current.scrollX == scrolledEditor.scrollX &&
                   current.scrollY == scrolledEditor.scrollY);
            const float reclaimed = visible(*cancelReply) ? 0 : scrolledReplySpace;
            assert(
                std::abs(historyScroll->scrollOffset() - scrolledOffset) < .5f &&
                std::abs(historyScroll->maxScrollOffset() - (scrolledMaximum - reclaimed)) < .5f &&
                std::abs(historyScroll->height() - (scrolledViewport + reclaimed)) < .1f &&
                std::abs(historyScroll->contentViewportHeight() - (scrolledViewport + reclaimed)) <
                    .1f);
        };
        const auto beforeKeyboardCancel = model.actions.size();
        const auto noOutgoing = [&] {
            assert(std::none_of(model.actions.begin() + beforeKeyboardCancel, model.actions.end(),
                                [](const Action &action) {
                                    return action.type == "send" || action.type == "react" ||
                                           action.type == "command" || action.type == "upload";
                                }));
        };
        // Match the native host's actual Shift+Tab keysym; never focus Cancel directly.
        hostKey(ui, dispatcher, XKB_KEY_ISO_Left_Tab, KeyMod::Shift);
        assert(dispatcher.focusedArea() == cancelReply && visible(*cancelReply));
        frame();
        assert(dispatcher.focusedArea() == cancelReply && visible(*cancelReply));
        unchangedScrolledDraft();
        noOutgoing();
        // Shift is released: a real forward Tab returns to this exact retained editor.
        hostKey(ui, dispatcher, XKB_KEY_Tab, 0);
        frame();
        assert(dispatcher.focusedArea() == input->inputArea() && visible(*cancelReply));
        unchangedScrolledDraft();
        noOutgoing();
        hostKey(ui, dispatcher, XKB_KEY_ISO_Left_Tab, KeyMod::Shift);
        frame();
        assert(dispatcher.focusedArea() == cancelReply && visible(*cancelReply));
        unchangedScrolledDraft();
        noOutgoing();
        hostKey(ui, dispatcher, XKB_KEY_Return);
        frame();
        assert(!visible(*cancelReply) && dispatcher.focusedArea() == input->inputArea() &&
               model.activeBuffer == origin);
        unchangedScrolledDraft();
        noOutgoing();
        // Re-enter the original reply through the native message commands for send/privacy checks.
        hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
        frame();
        hostKey(ui, dispatcher, 'r', KeyMod::Ctrl);
        frame();
        assert(visible(*cancelReply) && dispatcher.focusedArea() == input->inputArea() &&
               input->editingStateMatches(before));
        noOutgoing();
        // The quote survives a live capability loss; send routing is resolved downstream.
        model.networks["test"].caps.clear();
        frame();
        assert(visible(*cancelReply) && input->editingStateMatches(before));
        const auto firstAction = model.actions.size();
        hostKey(ui, dispatcher, XKB_KEY_Return);
        frame();
        assert(std::count_if(model.actions.begin() + firstAction, model.actions.end(),
                             [&](const Action &action) {
                                 return action.type == "send" && action.buffer == origin &&
                                        action.text == draft && action.extra == "message-newest" &&
                                        action.attributes.contains("reply-nick") &&
                                        action.attributes.at("reply-nick") == "NewestPeer";
                             }) == 1);
        assert(input->value().empty() && model.buffers.at(origin).draft.empty());
        // Native undo recovers raw text, not a nick-prefixed transport fallback.
        hostKey(ui, dispatcher, 'z', KeyMod::Ctrl);
        frame();
        assert(input->value() == draft);
        hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
        frame();
        hostKey(ui, dispatcher, 'r', KeyMod::Ctrl);
        frame();
        assert(visible(*cancelReply));
        const auto savedPane =
            std::find_if(model.settings.workspace.begin(), model.settings.workspace.end(),
                         [&](const auto &entry) {
                             return entry.second == origin && !entry.first.empty() &&
                                    std::all_of(entry.first.begin(), entry.first.end(),
                                                [](char c) { return c >= '0' && c <= '9'; });
                         });
        assert(savedPane != model.settings.workspace.end());
        savedPane->second = otherId;
        frame();
        assert(model.activeBuffer == otherId && input->value() == other.draft &&
               !visible(*cancelReply) && model.buffers.at(origin).draft == draft);
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
}

void messageLinkPickerSnapshotCheck() {
    using namespace blast;
    auto model = messageActionModel();
    const std::string origin = model.activeBuffer, draft = model.buffers.at(origin).draft;
    constexpr std::string_view url = "https://example.invalid/reaction-snapshot-link";
    auto &buffer = model.buffers.at(origin);
    auto message = std::find_if(buffer.messages.begin(), buffer.messages.end(),
                                [](const Message &entry) { return entry.id == "message-newest"; });
    assert(message != buffer.messages.end());
    message->text += " " + std::string(url);
    ++buffer.messagesRevision;
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    WindowActions actions{};
    actions.synchronizeLayout = [&] {
        frame();
        return true;
    };
    ui.setWindowActions(std::move(actions));
    frame();
    auto *input = inputWithText(ui.root(), draft);
    assert(input && visible(*input));
    auto state = input->editingState();
    state.current.cursorPos = 8;
    state.current.selectionAnchor = 2;
    input->restoreEditingState(state);
    frame();
    const auto document = input->editingState();
    const auto undo = document.history->undo, redo = document.history->redo;
    const auto unchanged = [&] {
        assert(input->editingStateMatches(document) && buffer.draft == draft);
        assert(document.history->undo == undo && document.history->redo == redo);
    };
    hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
    frame();
    auto *link = areaWithTooltip(*paneFor(*input), url);
    assert(link && visible(*link));
    for (int step = 0; step < 128 && dispatcher.focusedArea() != link; ++step) {
        hostKey(ui, dispatcher, XKB_KEY_Tab);
        frame();
    }
    assert(dispatcher.focusedArea() == link);
    unchanged();
    const auto firstReaction = model.actions.size();
    hostKey(ui, dispatcher, 'e', KeyMod::Ctrl);
    frame();
    auto *picker = visibleNode<emoji::Picker>(ui.root());
    auto *query = dispatcher.focusedArea()
                      ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                      : nullptr;
    assert(picker && query && query != input);
    TextInputEdit edit{};
    edit.commitText = "thumbsup";
    edit.hasCommitText = true;
    static_cast<TextInputClient &>(*query).textInputApplyEdit(edit);
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    auto *restoredLink = areaWithTooltip(*paneFor(*input), url);
    assert(!visible(*picker) && restoredLink && visible(*restoredLink) &&
           dispatcher.focusedArea() == restoredLink);
    assert(std::count_if(model.actions.begin() + firstReaction, model.actions.end(),
                         [&](const Action &a) {
                             return a.type == "react" && a.buffer == origin &&
                                    a.extra == "message-newest" && a.text == "👍";
                         }) == 1);
    unchanged();

    // A real reaction echo rebuilds the message's native controls after restoration.
    message->reactions["👍"] = {"Me"};
    frame();
    auto *reaction = areaWithTooltip(*paneFor(*input), model.networks.at("test").nick);
    assert(reaction && visible(*reaction));
    restoredLink = areaWithTooltip(*paneFor(*input), url);
    assert(restoredLink && visible(*restoredLink) && dispatcher.focusedArea() == restoredLink);
    unchanged();
    const auto beforeCancel = model.actions.size();
    hostKey(ui, dispatcher, 'e', KeyMod::Ctrl);
    frame();
    assert(visibleNode<emoji::Picker>(ui.root()) == picker);
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    restoredLink = areaWithTooltip(*paneFor(*input), url);
    assert(!visible(*picker) && restoredLink && dispatcher.focusedArea() == restoredLink);
    assert(std::none_of(model.actions.begin() + beforeCancel, model.actions.end(),
                        [](const Action &a) {
                            return a.type == "react" || a.type == "send" || a.type == "command";
                        }));
    unchanged();
    hostKey(ui, dispatcher, 'g', KeyMod::Ctrl);
    frame();
    assert(dispatcher.focusedArea() == input->inputArea());
    unchanged();
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void messagingSourceControlsCheck() {
    using namespace blast;
    auto model = edgeModel();
    const std::string origin = edgeBuffers[0];
    model.settings.foolDisplay = FoolDisplay::Blurred;
    Message retained;
    retained.id = "retained-source-message";
    retained.nick = "Peer";
    retained.text = "Me: retained mention";
    retained.mention = true;
    model.buffers.at(origin).messages.push_back(retained);
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    ui.execute("buffer-command:" + origin + "\nshow-fools");
    frame();
    assert(foolBufferOverride(model.settings, origin, model.buffers.at(origin).target) == true);
    ui.execute("buffer:" + std::string(edgeBuffers[1]));
    frame();
    const auto active = model.activeBuffer;
    ui.execute("buffer-command:" + origin + "\nhide-fools");
    frame();
    assert(model.activeBuffer == active && !model.settings.bufferFools.at(origin));
    assert(model.settings.foolDisplay == FoolDisplay::Blurred);
    auto &source = model.buffers.at(origin);
    ui.execute("nick-action:" + origin + "\nPeer\nfool-network:3");
    ui.execute("buffer-command:" + origin + "\nshow-fools");
    frame();
    assert(!sourceBodyVisible(model, source, retained.nick));
    ui.execute("nick-action:" + origin + "\nPeer\nfool-network:default");
    frame();
    assert(sourceBodyVisible(model, source, retained.nick));
    ui.execute("buffer-command:" + origin + "\nindividual-fools");
    frame();
    assert(effectiveFoolDisplay(model, source, retained.nick) == FoolDisplay::Blurred);
    ui.execute("nick-action:" + origin + "\nPeer\nfool-network:remove");
    frame();
    assert(sourceBodyVisible(model, source, retained.nick));
    ui.execute("buffer:" + origin);
    frame();
    auto *input = inputWithText(ui.root(), model.buffers.at(origin).draft);
    assert(input);
    dispatcher.setFocus(input->inputArea());
    input->textInputApplyEdit({.commitText = {},
                               .preeditText = "猫",
                               .preeditCursorBegin = 3,
                               .preeditCursorEnd = 3,
                               .hasPreedit = true});
    frame();
    const auto composing = input->editingState();
    // Core's already-validated same-source jump must not replace native editing state.
    auto &message = model.buffers.at(origin).messages.front();
    model.pendingSourceJump = {.revision = 1, .buffer = origin, .message = message.id};
    frame();
    assert(input->composing() && input->editingStateMatches(composing));
    assert(dispatcher.focusedArea() == input->inputArea());
    input->textInputResetPreedit();
    auto &feed = model.buffers[GlobalMentionsBufferId];
    feed.id = GlobalMentionsBufferId;
    feed.kind = "mentions";
    feed.target = "Mentions";
    feed.draft = "Never send this synthetic draft";
    ui.execute("global-mentions");
    frame();
    assert(model.activeBuffer == GlobalMentionsBufferId);
    assert(!visible(*input));
    const auto before = model.actions.size();
    ui.execute("send");
    frame();
    assert(std::none_of(model.actions.begin() + before, model.actions.end(),
                        [](const Action &action) { return action.type == "send"; }));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void nextActivityNativeCheck() {
    using namespace blast;
    auto model = edgeModel();
    auto remoteServer = model.servers.front();
    remoteServer.name = "remote";
    model.servers.push_back(remoteServer);
    model.networks["remote"].nick = "Me";
    const auto addChannel = [&](const char *server, const char *target, int timestamp) -> Buffer & {
        const auto id = std::string(server) + "/" + target;
        auto &buffer = model.buffers[id];
        buffer.id = id;
        buffer.server = server;
        buffer.target = target;
        buffer.kind = "channel";
        buffer.draft = id;
        buffer.joined = true;
        buffer.unread = 1;
        buffer.lastChatTimestamp = timestamp;
        return buffer;
    };
    auto &older = addChannel("test", "#older", 10);
    auto &newer = addChannel("remote", "#newer", 30);
    newer.muted = true;
    addChannel("test", "#archived", 40).archived = true;
    auto &query = model.buffers.at(edgeBuffers[2]);
    query.unread = 1;
    query.lastChatTimestamp = 20;
    auto &archivedQuery = model.buffers.at(edgeBuffers[3]);
    archivedQuery.unread = 1;
    archivedQuery.lastChatTimestamp = 50;
    archivedQuery.archived = true;
    model.buffers.at(edgeBuffers[0]).unread = 1;

    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    const auto at = [&](const std::string &id) {
        assert(model.activeBuffer == id);
        auto *composer = inputWithText(ui.root(), model.buffers.at(id).draft);
        assert(composer && visible(*composer) && dispatcher.focusedArea() == composer->inputArea());
    };
    const auto prefix = [&] { hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Ctrl, 'x'); };
    const auto space = [&] { hostKey(ui, dispatcher, XKB_KEY_space, KeyMod::Ctrl, ' '); };
    const auto next = [&](const std::string &id) {
        prefix();
        space();
        frame();
        at(id);
    };
    frame();
    auto *origin = inputWithText(ui.root(), edgeDrafts[0]);
    assert(origin && visible(*origin));
    dispatcher.setFocus(origin->inputArea());
    at(edgeBuffers[0]);
    space();
    frame();
    at(edgeBuffers[0]);
    prefix();
    at(edgeBuffers[0]);
    space();
    frame();
    at(newer.id);
    next(query.id);
    next(older.id);
    // These visits only queue read requests; the Application has not cleared unread.
    assert(newer.unread && query.unread && older.unread);
    next(edgeBuffers[0]);
    newer.unread = query.unread = older.unread = 0;
    next(edgeBuffers[0]);

    model.buffers.at(edgeBuffers[0]).unread = 0;
    newer.unread = query.unread = older.unread = 1;
    next(newer.id);
    ui.execute("buffer:" + std::string(edgeBuffers[1]));
    frame();
    at(edgeBuffers[1]);
    next(newer.id); // Manual navigation starts a fresh cycle.
    query.unread = 0;
    next(older.id); // A DM read after the snapshot is skipped.
    next(edgeBuffers[1]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void conversationHistoryNativeCheck() {
    using namespace blast;
    auto model = edgeModel();
    auto &channel = model.buffers.at(edgeBuffers[0]);
    channel.kind = "channel";
    channel.joined = true;
    channel.nicks = {{.name = "HistoryPeer", .account = {}, .prefix = ""}};
    model.networks["test"].caps = {"message-tags"};
    for (int i = 0; i < 80; ++i) {
        Message message;
        message.id = "history-" + std::to_string(i);
        message.nick = "HistoryPeer";
        message.text = "Retain this conversation's scroll and reply target " + std::to_string(i);
        message.time = "2026-11-07T12:34:56Z";
        channel.messages.push_back(std::move(message));
    }
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    std::array<Input *, 4> inputs{};
    std::array<Input::EditingState, 4> states;
    std::array<Input::EditHistory, 4> histories;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        ui.execute("buffer:" + std::string(edgeBuffers[i]));
        frame();
        inputs[i] = inputWithText(ui.root(), edgeDrafts[i]);
        assert(inputs[i] && visible(*inputs[i]));
        dispatcher.setFocus(inputs[i]->inputArea());
        // Deletion separates typing groups; undo the final insertion while retaining
        // the earlier insertion/deletion as independently undoable native edits.
        hostKey(ui, dispatcher, '!', KeyMod::Shift, '!');
        hostKey(ui, dispatcher, XKB_KEY_BackSpace);
        hostKey(ui, dispatcher, '?', KeyMod::Shift, '?');
        assert(inputs[i]->value() != edgeDrafts[i]);
        hostKey(ui, dispatcher, 'z', KeyMod::Ctrl);
        assert(inputs[i]->value() == edgeDrafts[i]);
        auto state = inputs[i]->editingState();
        state.current.cursorPos = 3;
        state.current.selectionAnchor = 1;
        inputs[i]->restoreEditingState(state);
        frame();
        states[i] = inputs[i]->editingState();
        histories[i] = *states[i].history;
        assert(!histories[i].undo.empty() && !histories[i].redo.empty());
    }
    const auto at = [&](std::size_t index) {
        assert(model.activeBuffer == edgeBuffers[index]);
        assert(inputWithText(ui.root(), edgeDrafts[index]) == inputs[index]);
        assert(visible(*inputs[index]) && dispatcher.focusedArea() == inputs[index]->inputArea());
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            assert(inputs[i]->editingStateMatches(states[i]));
            assert(states[i].history->undo == histories[i].undo &&
                   states[i].history->redo == histories[i].redo);
            assert(model.buffers.at(edgeBuffers[i]).draft == edgeDrafts[i]);
        }
    };
    const auto travel = [&](bool forward, std::size_t index) {
        hostKey(ui, dispatcher, forward ? XKB_KEY_i : XKB_KEY_o, KeyMod::Ctrl);
        frame();
        at(index);
    };
    at(3);
    // Repainting, reselecting the same row and shutdown persistence add no visits.
    for (int i = 0; i < 3; ++i) {
        ui.execute("buffer:" + std::string(edgeBuffers[3]));
        frame();
        ui.flush();
    }
    travel(false, 2);
    travel(false, 1);
    travel(false, 0);
    travel(false, 0);
    hostKey(ui, dispatcher, 'p', KeyMod::Ctrl);
    frame();
    auto *transcript = visibleNode<TranscriptView>(*paneFor(*inputs[0]));
    auto *scroll = transcript ? visibleNode<ScrollView>(*transcript) : nullptr;
    assert(transcript && scroll && transcript->selectedMessage());
    hostKey(ui, dispatcher, 'r', KeyMod::Ctrl);
    frame();
    auto *reply = composerControl(*paneFor(*inputs[0]), ":reply-cancel");
    assert(reply && visible(*reply));
    scroll->setScrollOffset(scroll->maxScrollOffset() / 2);
    frame();
    const auto offset = scroll->scrollOffset();
    assert(scroll->maxScrollOffset() > 0);
    travel(true, 1);
    travel(false, 0);
    assert(visible(*reply) && visibleNode<TranscriptView>(*paneFor(*inputs[0])) == transcript);
    assert(std::abs(scroll->scrollOffset() - offset) < .5f);
    travel(true, 1);
    // Selecting a new destination after Back replaces, rather than appends to, Forward.
    click(dispatcher, *areaWithKey(ui.root(), "buffer:" + std::string(edgeBuffers[3])));
    assert(model.activeBuffer == edgeBuffers[1]);
    ui.flush();
    frame();
    at(3);
    travel(true, 3);
    travel(false, 1);
    travel(false, 0);
    travel(true, 1);
    travel(true, 3);
    // Tab remains completion, not the physical Ctrl+i history chord.
    ui.execute("buffer:" + std::string(edgeBuffers[0]));
    frame();
    assert(inputs[0]->replaceRange(0, inputs[0]->value().size(), "HistoryP"));
    dispatcher.setFocus(inputs[0]->inputArea());
    hostKey(ui, dispatcher, XKB_KEY_Tab);
    frame();
    // Literal nickname completion opens its candidates before Tab accepts one.
    assert(model.activeBuffer == edgeBuffers[0] && inputs[0]->value() == "HistoryP" &&
           dispatcher.focusedArea() == inputs[0]->inputArea());
    hostKey(ui, dispatcher, XKB_KEY_Tab);
    frame();
    assert(model.activeBuffer == edgeBuffers[0] && inputs[0]->value().find("HistoryPeer") == 0);
    hostKey(ui, dispatcher, XKB_KEY_o, KeyMod::Ctrl);
    frame();
    assert(model.activeBuffer == edgeBuffers[3]);
    hostKey(ui, dispatcher, XKB_KEY_i, KeyMod::Ctrl);
    frame();
    assert(model.activeBuffer == edgeBuffers[0] && visible(*inputs[0]));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void conversationFinderOrderNativeCheck() {
    using namespace blast;
    auto model = edgeModel();
    constexpr std::array targets{"#review-archive", "dailyreviewlog", "re-view", "review"};
    for (std::size_t i = 0; i < targets.size(); ++i)
        model.buffers.at(edgeBuffers[i]).target = targets[i];
    auto &channel = model.buffers.at(edgeBuffers[0]);
    channel.kind = "channel";
    channel.joined = true;
    auto &search = model.buffers["test/$finder"];
    search.id = "test/$finder";
    search.server = "test";
    search.kind = "search";
    search.target = "Unrelated finder result";

    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    ui.execute("buffer:" + std::string(edgeBuffers[1]));
    frame();
    assert(model.activeBuffer == edgeBuffers[1]);
    model.settings.sidebar.hideMuted.insert("test");
    model.buffers.at(edgeBuffers[2]).muted = true;
    frame();
    auto *navigation = visibleNode<Sidebar>(ui.root());
    assert(navigation);
    auto *hidden = areaWithKey(*navigation, "buffer:" + std::string(edgeBuffers[2]));
    assert(hidden && !visible(*hidden));

    // Traffic after navigation must neither reshuffle visits nor put unvisited chats first.
    constexpr std::array timestamps{20, 10, 40, 30};
    for (std::size_t i = 0; i < targets.size(); ++i) {
        auto &buffer = model.buffers.at(edgeBuffers[i]);
        auto &message = buffer.messages.emplace_back();
        message.id = buffer.id + "-activity";
        message.nick = "Peer";
        message.text = "New traffic";
        message.timestamp = timestamps[i];
        recordChatActivity(buffer, message);
    }
    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Ctrl, 'x');
    hostKey(ui, dispatcher, XKB_KEY_b, 0, 'b');
    frame();
    auto *query = dispatcher.focusedArea()
                      ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                      : nullptr;
    assert(query && visibleLabelContaining(*query, "Find a conversation…"));
    auto &picker = *query->parent();
    assert(visibleLabelContaining(picker, "Chats") && !visibleLabelContaining(picker, "Commands"));
    const auto assertOrder = [&](bool filtered) {
        Label *previous = nullptr;
        for (int i : {1, 0, 2, 3}) {
            auto *row = visibleLabelContaining(picker, std::string(targets[i]) + "  ·  ");
            assert(row && (!previous || pointerPoint(*row)[1] > pointerPoint(*previous)[1]));
            previous = row;
        }
        auto *utility = visibleLabelContaining(picker, search.target + "  ·  ");
        assert(filtered ? !utility
                        : utility && pointerPoint(*utility)[1] > pointerPoint(*previous)[1]);
    };
    assertOrder(false);
    auto *lastResult = dispatcher.lastTabFocusUnder(&picker);
    assert(lastResult && dynamic_cast<Button *>(lastResult->parent()));
    hostKey(ui, dispatcher, XKB_KEY_ISO_Left_Tab, KeyMod::Shift);
    assert(dispatcher.focusedArea() == lastResult);
    hostKey(ui, dispatcher, XKB_KEY_Tab);
    assert(dispatcher.focusedArea() == query->inputArea());

    // "review" has a stronger fuzzy score than the viewed chats and "re-view".
    for (char ch : std::string_view("review"))
        hostKey(ui, dispatcher, ch, 0, ch);
    frame();
    assert(query->value() == "review");
    assertOrder(true);
    hostKey(ui, dispatcher, XKB_KEY_n, KeyMod::Ctrl);
    hostKey(ui, dispatcher, XKB_KEY_n, KeyMod::Ctrl);
    hostKey(ui, dispatcher, XKB_KEY_p, KeyMod::Ctrl);
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(model.activeBuffer == edgeBuffers[0]);

    const auto focusResult = [&](std::uint32_t sym, std::size_t i) {
        hostKey(ui, dispatcher, sym);
        auto *area = dispatcher.focusedArea();
        auto *row = area ? dynamic_cast<Button *>(area->parent()) : nullptr;
        assert(row && row->inputArea() == area &&
               visibleLabelContaining(*row, std::string(targets[i]) + "  ·  "));
    };
    // Tab focus sets the starting point for Enter and arrow navigation.
    for (const bool stepArrows : {false, true}) {
        if (stepArrows)
            ui.execute("buffer:" + std::string(edgeBuffers[0]));
        ui.execute("switch-buffer");
        frame();
        assert(dispatcher.focusedArea() == query->inputArea());
        focusResult(XKB_KEY_Tab, 0);
        focusResult(XKB_KEY_Tab, 1);
        if (stepArrows) {
            focusResult(XKB_KEY_Down, 2);
            focusResult(XKB_KEY_Up, 1);
        }
        hostKey(ui, dispatcher, XKB_KEY_Return);
        frame();
        assert(!visible(*query) && model.activeBuffer == edgeBuffers[1]);
        auto *composer = inputWithText(ui.root(), edgeDrafts[1]);
        assert(composer && visible(*composer) &&
               model.buffers.at(edgeBuffers[0]).draft == edgeDrafts[0] &&
               model.buffers.at(edgeBuffers[1]).draft == edgeDrafts[1]);
    }

    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void conversationHistorySelectionCheck(bool flushAdmission) {
    using namespace blast;
    const std::string configHome = std::getenv("XDG_CONFIG_HOME");
    const std::string dataHome = std::getenv("XDG_DATA_HOME");
    const auto isolated = std::filesystem::path(configHome) / "conversation-history";
    assert(setenv("XDG_CONFIG_HOME", isolated.c_str(), 1) == 0);
    assert(setenv("XDG_DATA_HOME", isolated.c_str(), 1) == 0);
    {
        Application app;
        app.model = edgeModel();
        auto &model = app.model;
        for (auto &server : model.servers)
            server.sojuEnabled = false;
        ServerConfig remote;
        remote.name = "history-remote";
        remote.host = "example.invalid";
        remote.sojuEnabled = false;
        model.servers.push_back(remote);
        auto &remoteBuffer = model.buffers["history-remote/Peer"];
        remoteBuffer.id = "history-remote/Peer";
        remoteBuffer.server = remote.name;
        remoteBuffer.target = "Peer";
        remoteBuffer.kind = "query";
        remoteBuffer.draft = "remote retained draft";
        model.settings.workspace["last_buffer:" + remote.name] = remoteBuffer.id;
        auto &utility = model.buffers["test/history-search"];
        utility.id = "test/history-search";
        utility.server = "test";
        utility.kind = "search";
        utility.target = "history-search";
        Clipboard clipboard;
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        const auto frame = [&] {
            ui.update(1600, 1000, 1);
            ui.root().layout(renderer);
        };
        frame();
        auto *origin = inputWithText(ui.root(), edgeDrafts[0]);
        assert(origin);
        const auto state = origin->editingState();
        // Choose the actual painted Avy hint, not a copy of its key assignment.
        hostKey(ui, dispatcher, 'x', KeyMod::Ctrl);
        hostKey(ui, dispatcher, 'j', 0, 'j');
        frame();
        auto *jump = areaWithKey(ui.root(), "channel-jump");
        auto *sidebar = visibleNode<Sidebar>(ui.root());
        assert(jump && visible(*jump) && sidebar);
        std::string keys;
        for (const auto &hint : sidebar->hintRects())
            if (hint.buffer == edgeBuffers[1]) {
                auto *label = paintedHintAt(*jump, hint);
                assert(label);
                keys = label->text();
            }
        assert(!keys.empty());
        for (const char key : keys)
            hostKey(ui, dispatcher, key, 0, key);
        frame();
        assert(model.activeBuffer == edgeBuffers[1]);
        // Switch-buffer's real palette selects an existing conversation.
        hostKey(ui, dispatcher, 'x', KeyMod::Ctrl);
        hostKey(ui, dispatcher, 'b', 0, 'b');
        frame();
        auto *query = dispatcher.focusedArea()
                          ? dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient())
                          : nullptr;
        assert(query && query != origin && visible(*query));
        for (const char key : std::string_view("third"))
            hostKey(ui, dispatcher, key, 0, key);
        frame();
        hostKey(ui, dispatcher, XKB_KEY_Return);
        frame();
        assert(model.activeBuffer == edgeBuffers[2]);
        ui.execute("buffer:" + utility.id);
        frame();
        assert(model.activeBuffer == utility.id);
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[2]);
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[1]);
        hostKey(ui, dispatcher, 'i', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[2]);
        // A queued native row click must not overwrite a newer Core selection.
        auto *queuedRow = areaWithKey(ui.root(), "buffer:" + std::string(edgeBuffers[3]));
        assert(queuedRow && visible(*queuedRow));
        click(dispatcher, *queuedRow);
        assert(model.activeBuffer == edgeBuffers[2]);
        // The real Core action changes activeBuffer before Ui sees it.
        model.actions.push_back({"query", edgeBuffers[2], "HistoryCorePeer", ""});
        app.tick(1);
        // Core casefolds stable IDs while preserving the displayed query target.
        const std::string coreBuffer = "test/historycorepeer";
        assert(model.activeBuffer == coreBuffer);
        assert(model.buffers.at(coreBuffer).target == "HistoryCorePeer" &&
               model.buffers.at(coreBuffer).kind == "query");
        if (flushAdmission)
            ui.flush();
        else
            frame();
        assert(model.activeBuffer == coreBuffer);
        frame();
        ui.flush();
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[3]);
        auto *queuedInput = inputWithText(ui.root(), edgeDrafts[3]);
        assert(queuedInput && visible(*queuedInput) &&
               dispatcher.focusedArea() == queuedInput->inputArea());
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[2]);
        hostKey(ui, dispatcher, 'i', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[3]);
        hostKey(ui, dispatcher, 'i', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == coreBuffer);
        hostKey(ui, dispatcher, 'i', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == coreBuffer);
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[3]);
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[0] && visible(*origin) &&
               origin->editingStateMatches(state));
        auto *rail = areaWithKey(ui.root(), "server:history-remote");
        assert(rail && visible(*rail));
        click(dispatcher, *rail);
        frame();
        auto *remoteInput = inputWithText(ui.root(), remoteBuffer.draft);
        assert(model.activeBuffer == remoteBuffer.id && remoteInput && visible(*remoteInput));
        hostKey(ui, dispatcher, 'o', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == edgeBuffers[0] &&
               dispatcher.focusedArea() == origin->inputArea() &&
               origin->editingStateMatches(state));
        hostKey(ui, dispatcher, 'i', KeyMod::Ctrl);
        frame();
        assert(model.activeBuffer == remoteBuffer.id && visible(*remoteInput) &&
               dispatcher.focusedArea() == remoteInput->inputArea());
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
    assert(setenv("XDG_CONFIG_HOME", configHome.c_str(), 1) == 0);
    assert(setenv("XDG_DATA_HOME", dataHome.c_str(), 1) == 0);
}

void conversationHistoryOwnershipCheck() {
    using namespace blast;
    auto model = edgeModel();
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    ui.execute("buffer:" + std::string(edgeBuffers[1]));
    frame();
    auto *input = inputWithText(ui.root(), edgeDrafts[1]);
    assert(input);
    dispatcher.setFocus(input->inputArea());
    static_cast<TextInputClient &>(*input).textInputApplyEdit({.commitText = {},
                                                               .preeditText = "猫",
                                                               .preeditCursorBegin = 3,
                                                               .preeditCursorEnd = 3,
                                                               .hasPreedit = true});
    const auto composing = input->editingState();
    for (const auto key : {XKB_KEY_o, XKB_KEY_i})
        hostKey(ui, dispatcher, key, KeyMod::Ctrl);
    frame();
    assert(model.activeBuffer == edgeBuffers[1] && input->composing() &&
           input->editingStateMatches(composing) && dispatcher.focusedArea() == input->inputArea());
    static_cast<TextInputClient &>(*input).textInputResetPreedit();
    const auto state = input->editingState();
    for (const auto command : {"search", "settings"}) {
        ui.execute(command);
        frame();
        auto *dialogs = visibleNode<Dialogs>(ui.root());
        assert(dialogs && dialogs->active());
        auto *focus = dispatcher.focusedArea();
        for (const auto key : {XKB_KEY_o, XKB_KEY_i})
            hostKey(ui, dispatcher, key, KeyMod::Ctrl);
        frame();
        assert(dialogs->active() && model.activeBuffer == edgeBuffers[1] &&
               dispatcher.focusedArea() == focus && input->editingStateMatches(state));
        if (std::string_view(command) == "settings") {
            auto *keyboard = areaWithKey(*dialogs, "blastirc.settings.category.1");
            assert(keyboard);
            click(dispatcher, *keyboard);
            frame();
            auto *record = areaWithKey(*dialogs, "blastirc.settings.record.complete");
            assert(record && visible(*record));
            const auto originalComplete = model.settings.bindings.at("complete");
            click(dispatcher, *record);
            frame();
            assert(record->capturesAllKeys());
            hostKey(ui, dispatcher, XKB_KEY_o, KeyMod::Ctrl);
            hostKey(ui, dispatcher, XKB_KEY_i, KeyMod::Ctrl);
            assert(record->capturesAllKeys() &&
                   model.settings.bindings.at("complete") == originalComplete);
            hostKey(ui, dispatcher, XKB_KEY_Return, KeyMod::Ctrl);
            frame();
            assert(model.settings.bindings.at("complete") == originalComplete &&
                   model.settings.bindings.at("conversation-back") == "C-o" &&
                   !record->capturesAllKeys());
            assert(model.activeBuffer == edgeBuffers[1] && input->editingStateMatches(state));
            ui.execute("settings");
        } else
            hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
    }
    hostKey(ui, dispatcher, XKB_KEY_o, KeyMod::Ctrl);
    frame();
    assert(model.activeBuffer == edgeBuffers[0]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void conversationHistoryMissingBindingsCheck() {
    using namespace blast;
    // Constructor migration must respect exact and longer-prefix owners in either direction.
    for (const auto chord : {"C-o", "c-O x", "C-i", "c-I x"}) {
        auto model = edgeModel();
        model.settings.bindings.erase("conversation-back");
        model.settings.bindings.erase("conversation-forward");
        model.settings.bindings["settings"] = chord;
        Clipboard clipboard;
        Theme theme;
        theme.update(model);
        InputDispatcher dispatcher;
        PangoRenderer renderer;
        Ui ui(model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.setWindowActive(true);
        const auto frame = [&] {
            ui.update(1600, 1000, 1);
            ui.root().layout(renderer);
        };
        frame();
        ui.execute("buffer:" + std::string(edgeBuffers[1]));
        frame();
        const bool back = std::string_view(chord).find_first_of("oO") != std::string_view::npos;
        assert(model.settings.bindings.at(back ? "conversation-back" : "conversation-forward")
                   .empty());
        assert(model.settings.bindings.at(back ? "conversation-forward" : "conversation-back") ==
               (back ? "C-i" : "C-o"));
        assert(model.settings.bindings.at("settings") == chord);
        hostKey(ui, dispatcher, back ? XKB_KEY_o : XKB_KEY_i, KeyMod::Ctrl);
        if (std::string_view(chord).ends_with(" x"))
            hostKey(ui, dispatcher, 'x', 0, 'x');
        frame();
        auto *dialogs = visibleNode<Dialogs>(ui.root());
        assert(dialogs && dialogs->settingsOpen() && model.activeBuffer == edgeBuffers[1]);
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
    for (const bool back : {false, true}) {
        const auto present = back ? "conversation-forward" : "conversation-back";
        const auto missing = back ? "conversation-back" : "conversation-forward";
        const auto prefix = back ? "C-o x" : "C-i x";
        for (const auto custom : {"", "C-x h", prefix}) {
            auto model = edgeModel();
            model.settings.bindings[present] = custom;
            model.settings.bindings.erase(missing);
            model.settings.bindings["settings"] = prefix;
            Clipboard clipboard;
            Ui ui(model, clipboard);
            assert(model.settings.bindings.at(present) == custom);
            assert(model.settings.bindings.at(missing).empty());
        }
        // The customized new command alone can own the missing default's prefix.
        auto model = edgeModel();
        model.settings.bindings[present] = prefix;
        model.settings.bindings.erase(missing);
        Clipboard clipboard;
        Ui ui(model, clipboard);
        assert(model.settings.bindings.at(present) == prefix);
        assert(model.settings.bindings.at(missing).empty());
    }
}

void wordPredictionBindingsCheck() {
    using namespace blast;
    auto model = edgeModel();
    model.settings.wordPrediction = true;
    model.settings.spellcheckLanguage = "en_US";
    model.buffers.at(edgeBuffers[0]).draft = "accommodatio";
    Clipboard clipboard;
    MenuHost menu;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    ui.root().setPopupContext(&menu);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *composer = inputWithText(ui.root(), "accommodatio");
    assert(composer && visible(*composer));
    dispatcher.setFocus(composer->inputArea());
    hostKey(ui, dispatcher, XKB_KEY_End);
    const auto ghostIn = [&](auto &&self, Node &node) -> TextNode * {
        if (!visible(node))
            return nullptr;
        if (auto *text = dynamic_cast<TextNode *>(&node);
            text && text->text() == "n" && !text->participatesInLayout() && !text->hitTestVisible())
            return text;
        for (const auto &child : node.children())
            if (auto *found = self(self, *child))
                return found;
        return nullptr;
    };
    const auto ghost = [&] { return ghostIn(ghostIn, *composer); };
    const auto awaitGhost = [&] {
        for (int attempt = 0; attempt < 400 && !ghost(); ++attempt) {
            g_usleep(5000);
            frame();
        }
        assert(ghost());
    };
    const auto cold = composer->editingState();
    const auto undo = cold.history->undo, redo = cold.history->redo;
    // The real dictionary loads asynchronously; wait for painted ink, not readiness internals.
    awaitGhost();
    assert(!ghost()->useMarkup() && composer->editingStateMatches(cold) &&
           cold.history->undo == undo && cold.history->redo == redo);
    assert(composer->value() == "accommodatio" &&
           composer->textInputState().surroundingText == "accommodatio" &&
           composer->displayProjection() && composer->displayProjection()->text == "accommodatio");
    hostKey(ui, dispatcher, XKB_KEY_Menu);
    assert(menu.open && menu.callbacks.onDismiss && !ghost());
    frame();
    assert(!ghost() && composer->editingStateMatches(cold) && cold.history->undo == undo &&
           cold.history->redo == redo);
    auto dismiss = menu.callbacks.onDismiss;
    menu.closeSelectDropdown();
    dismiss();
    frame();
    awaitGhost();
    assert(composer->editingStateMatches(cold) && cold.history->undo == undo &&
           cold.history->redo == redo && model.buffers.at(edgeBuffers[0]).draft == "accommodatio");
    hostKey(ui, dispatcher, XKB_KEY_Tab);
    frame();
    assert(composer->value() == "accommodation" &&
           composer->editingState().history->undo.size() == undo.size() + 1 && !ghost());
    hostKey(ui, dispatcher, XKB_KEY_slash, KeyMod::Ctrl);
    frame();
    assert(composer->value() == "accommodatio");
    awaitGhost();

    model.settings.bindings["complete"] = "M-F6";
    for (const auto key : {XKB_KEY_Tab, XKB_KEY_ISO_Left_Tab}) {
        dispatcher.setFocus(composer->inputArea());
        awaitGhost();
        const auto before = composer->editingState();
        hostKey(ui, dispatcher, key, key == XKB_KEY_Tab ? 0 : KeyMod::Shift);
        frame();
        assert(composer->editingStateMatches(before));
    }
    dispatcher.setFocus(composer->inputArea());
    awaitGhost();
    hostKey(ui, dispatcher, XKB_KEY_F6, KeyMod::Alt);
    frame();
    assert(composer->value() == "accommodation");
    hostKey(ui, dispatcher, XKB_KEY_slash, KeyMod::Ctrl);
    frame();
    assert(composer->value() == "accommodatio");

    for (const std::string modal : {"settings", "execute-command", "jump-channel"}) {
        dispatcher.setFocus(composer->inputArea());
        awaitGhost();
        ui.execute(modal);
        frame();
        const auto before = composer->editingState();
        const auto modalUndo = before.history->undo, modalRedo = before.history->redo;
        ui.execute("complete");
        assert(composer->editingStateMatches(before) && before.history->undo == modalUndo &&
               before.history->redo == modalRedo);
        // An unhandled modified key intentionally cancels jump mode; test the public action
        // before that cancellation, rather than accepting into the restored composer afterward.
        hostKey(ui, dispatcher, XKB_KEY_F6, KeyMod::Alt);
        frame();
        assert(composer->editingStateMatches(before) && before.history->undo == modalUndo &&
               before.history->redo == modalRedo);
        hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
    }
    dispatcher.setFocus(composer->inputArea());
    awaitGhost();
    ui.execute("complete");
    frame();
    assert(composer->value() == "accommodation");
    hostKey(ui, dispatcher, XKB_KEY_slash, KeyMod::Ctrl);
    frame();
    assert(composer->value() == "accommodatio");
    awaitGhost();
    model.settings.wordPrediction = false;
    frame();
    assert(!ghost());
    const auto disabled = composer->editingState();
    hostKey(ui, dispatcher, XKB_KEY_F6, KeyMod::Alt);
    frame();
    assert(!ghost() && composer->editingStateMatches(disabled));
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

void cycleSpellingBindingsCheck() {
    using namespace blast;
    // UI construction also migrates models which have not passed through Storage.
    for (const std::string conflict : {"", "C-;", "C-; a", "c-;"})
        for (const std::string saved : {"missing", "", "M-F6"}) {
            auto model = edgeModel();
            model.settings.bindings["user-command"] = conflict;
            if (saved != "missing")
                model.settings.bindings["cycle-spelling"] = saved;
            Clipboard clipboard;
            Ui ui(model, clipboard);
            assert(model.settings.bindings.at("user-command") == conflict);
            assert(model.settings.bindings.at("cycle-spelling") == (saved != "missing" ? saved
                                                                    : conflict.empty() ? "C-;"
                                                                                       : ""));
        }

    auto model = edgeModel();
    const auto languages = Spellcheck::languages();
    assert(std::find(languages.begin(), languages.end(), "en_US") != languages.end());
    model.settings.spellcheckLanguage = "en_US";
    Spellcheck spelling;
    spelling.request(1, "speling", model.settings.spellcheckLanguage);
    std::optional<SpellResult> checked;
    for (int attempt = 0; attempt < 400 && !checked; ++attempt) {
        g_usleep(5000);
        checked = spelling.poll();
    }
    assert(checked && checked->error.empty() && checked->misspelled.size() == 1);
    const auto suggestions = spelling.suggest("speling", model.settings.spellcheckLanguage);
    assert(suggestions.size() > 1);
    model.buffers.at(edgeBuffers[0]).draft = "speling";
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *composer = inputWithText(ui.root(), "speling");
    assert(composer && visible(*composer));
    const auto awaitText = [&](const std::string &expected) {
        for (int attempt = 0; attempt < 400 && composer->value() != expected; ++attempt) {
            g_usleep(5000);
            frame();
        }
        assert(composer->value() == expected);
    };
    dispatcher.setFocus(composer->inputArea());
    hostKey(ui, dispatcher, XKB_KEY_End);
    hostKey(ui, dispatcher, XKB_KEY_semicolon, KeyMod::Ctrl);
    awaitText(suggestions[0]);
    hostKey(ui, dispatcher, XKB_KEY_semicolon, KeyMod::Ctrl);
    awaitText(suggestions[1]);
    hostKey(ui, dispatcher, XKB_KEY_slash, KeyMod::Ctrl);
    assert(composer->value() == suggestions[0]);
    hostKey(ui, dispatcher, XKB_KEY_slash, KeyMod::Ctrl);
    assert(composer->value() == "speling");

    model.settings.bindings["cycle-spelling"] = "M-F6";
    hostKey(ui, dispatcher, XKB_KEY_semicolon, KeyMod::Ctrl);
    assert(composer->value() == "speling");
    hostKey(ui, dispatcher, XKB_KEY_F6, KeyMod::Alt);
    awaitText(suggestions[0]);
    hostKey(ui, dispatcher, XKB_KEY_slash, KeyMod::Ctrl);
    assert(composer->value() == "speling");

    for (const std::string modal : {"settings", "execute-command", "jump-channel"}) {
        dispatcher.setFocus(composer->inputArea());
        ui.execute(modal);
        frame();
        const auto before = composer->editingState();
        const auto modalUndo = before.history->undo, modalRedo = before.history->redo;
        ui.execute("cycle-spelling");
        assert(composer->editingStateMatches(before) && before.history->undo == modalUndo &&
               before.history->redo == modalRedo);
        // Jump mode cancels on this modified key, so no public action may follow it here.
        hostKey(ui, dispatcher, XKB_KEY_F6, KeyMod::Alt);
        for (int attempt = 0; attempt < 5; ++attempt) {
            g_usleep(5000);
            frame();
        }
        assert(composer->editingStateMatches(before) && before.history->undo == modalUndo &&
               before.history->redo == modalRedo);
        hostKey(ui, dispatcher, XKB_KEY_Escape);
        frame();
    }
    dispatcher.setFocus(composer->inputArea());
    hostKey(ui, dispatcher, XKB_KEY_F6, KeyMod::Alt);
    awaitText(suggestions[0]);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
}

} // namespace

void runModalFocusRemapChecks(
    blast::Model &model,
    const std::function<void(const std::string &, const std::string &)> &renameBuffer,
    const std::function<void(const std::string &, blast::Message)> &appendMessage) {
    codecs::installImageDecoder();
    focusedUnreadTransitionCheck(model, appendMessage);
    hiddenUnreadStatusCheck(model, appendMessage);
    modalFocusRemapCheck(model, renameBuffer, false);
    modalFocusRemapCheck(model, renameBuffer, true);
    renameArrivalCheck(model, renameBuffer, appendMessage, RenameArrivalCase::ActiveSourceMerge);
    renameArrivalCheck(model, renameBuffer, appendMessage,
                       RenameArrivalCase::ActiveDestinationMerge);
    renameArrivalCheck(model, renameBuffer, appendMessage, RenameArrivalCase::StandaloneRename);
}

void runTranscriptLinkFocusCheck(
    blast::Model &model,
    const std::function<void(const std::string &, const std::string &)> &renameBuffer,
    const std::function<void(const std::string &)> &closeBuffer) {
    codecs::installImageDecoder();
    transcriptActionFocusCheck(true);
    deferredAvyRenameFocusCheck(model, renameBuffer, closeBuffer);
    messageLinkPickerSnapshotCheck();
}

void runSidebarCheck() {
    codecs::installImageDecoder();
    sidebarActivityPinsCheck();
    sidebarPreferencesCheck();
    conversationFinderOrderNativeCheck();
}

void runChannelUiChecks() {
    codecs::installImageDecoder();
    channelToolsAuthorityCheck();
    channelDirectoryFilterCheck();
}

void runDccUiCheck() {
    using namespace blast;
    codecs::installImageDecoder();
    auto core = edgeModel();
    Model model;
    DesktopProjection projection;
    DesktopFrontend frontend;
    projection.bind(core);
    frontend.apply(model, projection.publish(core, 0));
    Clipboard clipboard;
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    const auto frame = [&] {
        frontend.apply(model, projection.publish(core, 0));
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    assert(!visibleLabelContaining(ui.root(), "Direct file transfers"));
    core.dcc.server = core.buffers.at(edgeBuffers[0]).server;
    core.dcc.peer = "Peer";
    ++core.dcc.openRequest;
    auto &file = core.dcc.transfers[1];
    file.server = core.dcc.server;
    file.peer = core.dcc.peer;
    file.name = "report.txt";
    file.size = 80;
    frame();
    assert(visibleLabelContaining(ui.root(), "report.txt") &&
           visibleLabelContaining(ui.root(), "0 / 80 bytes"));
    file.state = DccState::Running;
    file.bytes = 35;
    frame();
    assert(visibleLabelContaining(ui.root(), "35 / 80 bytes") &&
           !visibleLabelContaining(ui.root(), "0 / 80 bytes"));
}

void runFindAnythingCheck() {
    codecs::installImageDecoder();
    findAnythingNativeCheck();
}
void furnaceScaffoldRecapCheck(Renderer &renderer) {
    using namespace blast;
    using A = FurnaceArtNode;
    Model model;
    Buffer buffer;
    buffer.id = "preview:#scaffold";
    buffer.kind = "channel";
    FurnaceSessions sessions;
    FurnaceSurface game([](bool) {});
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&game);
    double now = model.now;
    const auto ticks = [&](int count) {
        for (int i = 0; i < count; ++i) {
            now += 1. / 60. + 1e-8;
            game.sync(now, true);
        }
        game.layout(renderer);
    };
    const auto key = [&](std::uint32_t sym, bool pressed) {
        assert(game.handleKey({.sym = sym, .pressed = pressed}));
    };
    const auto tap = [&](std::uint32_t sym) {
        key(sym, true);
        key(sym, false);
    };
    const auto open = [&](FurnaceSnapshot scene) {
        model.now = now;
        model.settings.reducedMotion = true;
        game.setSize(scene.width, scene.height);
        game.open(sessions, model, buffer, FurnaceGame::FuseClimb, std::move(scene));
        game.layout(renderer);
    };
    FurnaceSnapshot course;
    course.scale = {1.4f, 1.25f};
    course.width = 600;
    course.height = 300;
    open(std::move(course));
    assert(game.inputArea()->width() == 480);
    const auto findBeam = [&]() -> std::optional<LayoutRect> {
        for (const auto &node : game.inputArea()->children())
            if (const auto *art = dynamic_cast<const A *>(node.get()))
                for (const auto &sprite : art->frame())
                    if (sprite.art == A::ScaffoldBeam)
                        return sprite.bounds;
        return {};
    };
    const auto scrap = [&] {
        const auto *bar = furnaceMeter(game, A::ScrapCore);
        assert(bar);
        const auto filled = std::ranges::find(bar->frame(), A::ScrapInk, &A::Sprite::art);
        assert(filled != bar->frame().end());
        return filled->bounds.width;
    };
    const float full = scrap();
    tap(XKB_KEY_b);
    ticks(1);
    const auto beam = findBeam();
    assert(beam && scrap() < full);
    const auto aim = [&](float x, float y) {
        std::array<float, 2> at{};
        Node::mapToScene(game.inputArea(), x, y, at[0], at[1]);
        dispatcher.pointerMotion(at[0], at[1], 0);
    };
    aim(15, 20);
    tap(XKB_KEY_x);
    ticks(1);
    assert(findBeam() && visibleLabelContaining(*game.controls(), "No scaffold"));
    const auto anchor = [&] { aim(beam->x + beam->width / 2, beam->y); };
    anchor();
    key(XKB_KEY_x, true);
    game.setSuspended(true);
    game.setSuspended(false);
    ticks(1);
    key(XKB_KEY_x, false);
    assert(findBeam());
    tap(XKB_KEY_space);
    ticks(55);
    anchor();
    tap(XKB_KEY_x);
    ticks(1);
    assert(findBeam() && visibleLabelContaining(*game.controls(), "Step off first"));
    tap(XKB_KEY_space);
    ticks(2);
    tap(XKB_KEY_x);
    ticks(1);
    assert(!findBeam() && scrap() == full);
    assert(visibleLabelContaining(*game.controls(), "Scaffold reclaimed") ||
           visibleLabelContaining(*game.controls(), "Reclaimed"));

    FurnaceSnapshot compact;
    compact.width = 180;
    compact.height = 148;
    compact.supports = {{{65, 98, 50, 3}, 41, games::SupportKind::Quote},
                        {{65, 55, 50, 3}, 42, games::SupportKind::Quote}};
    open(std::move(compact));
    auto *result = areaWithKey(*game.controls(), "blast-furnace:result");
    assert(result && !visible(*result));
    const auto clear = [&] {
        for (int jump = 0; jump < 3; ++jump) {
            tap(XKB_KEY_space);
            ticks(54);
        }
        assert(visible(*result));
    };
    clear();
    auto *time = visibleLabelContaining(*result, ":");
    auto *best = visibleLabelContaining(*game.controls(), "New best");
    auto *medal = labelWithText(*game.controls(), "2");
    auto *reset = visibleLabelContaining(*game.controls(), "Reset");
    assert(time && best && medal && visible(*medal) && reset);
    assert(result->x() + result->width() <= reset->parent()->x() &&
           time->width() <= result->width() && best->width() + medal->width() <= result->width());
    const auto timeText = time->text();
    const auto digits = timeText.find_first_of("0123456789");
    assert(digits != std::string_view::npos && timeText.find('.') != std::string_view::npos);
    const std::string firstTime(timeText.substr(digits));
    tap(XKB_KEY_r);
    ticks(1);
    assert(!visible(*result));
    tap(XKB_KEY_f);
    ticks(21);
    clear();
    assert(visibleLabelContaining(*game.controls(), "PB " + firstTime) &&
           !visibleLabelContaining(*game.controls(), "New best"));
    dispatcher.setSceneRoot(nullptr);
}

void breakoutNativeCheck(Renderer &renderer) {
    using namespace blast;
    Model model;
    model.settings.reducedMotion = true;
    Buffer buffer;
    buffer.id = "preview:#breakout";
    buffer.kind = "channel";
    FurnaceSessions sessions;
    bool restored = false;
    FurnaceSurface game([&](bool restore) { restored |= restore; });
    constexpr float zoom = 1.25f;
    FurnaceSnapshot board;
    board.scale = {1.4f, zoom};
    board.width = 480 * zoom;
    board.height = 236 * zoom;
    FurnaceRun letters;
    letters.markup = "LEFT        RIGHT";
    letters.ink = {1, 1, 1, 1};
    letters.origin = {70 * zoom, 55 * zoom};
    letters.size = 13 * zoom;
    letters.extent = {70 * zoom, 48 * zoom, 114 * zoom, 16 * zoom};
    board.runs.push_back(std::move(letters));
    board.wordRuns = {0, 0};
    for (const float x : {70.f, 164.f}) {
        auto &word = board.words.emplace_back();
        word.graphemes = {{{x * zoom, 48 * zoom, 9 * zoom, 16 * zoom}, 0, 1},
                          {{(x + 9) * zoom, 48 * zoom, 9 * zoom, 16 * zoom}, 1, 2}};
    }
    auto still = std::make_shared<DecodedRasterImage>();
    still->width = still->height = 1;
    still->pixels = {32, 96, 188, 255};
    RoundedRectStyle card;
    card.fill = {.14f, .18f, .2f, 1};
    const LayoutRect picture{18 * zoom, 110 * zoom, 75 * zoom, 48 * zoom};
    board.plates.push_back({{12 * zoom, 108 * zoom, 442 * zoom, 52 * zoom},
                            card,
                            FurnacePreview{4, picture, std::move(still), 0, true},
                            picture});
    game.setSize(board.width, board.height);
    game.open(sessions, model, buffer, FurnaceGame::Breakout, std::move(board));
    game.layout(renderer);
    auto *field = game.inputArea();
    assert(field->y() == 0 && field->height() == 236);
    const auto text = [](const auto &self, const Node &node) -> const TextNode * {
        if (const auto *label = dynamic_cast<const TextNode *>(&node);
            label && label->text() == "LEFT        RIGHT")
            return label;
        for (const auto &child : node.children())
            if (const auto *found = self(self, *child))
                return found;
        return nullptr;
    };
    const auto *ink = text(text, *field);
    assert(ink && !ink->paintExclusion());
    float originX, originY, advanceX, advanceY;
    Node::mapToScene(ink, 0, 0, originX, originY);
    Node::mapToScene(ink, 20, 0, advanceX, advanceY);
    assert(std::abs(originX - 70 * zoom) < .01f && std::abs(originY - 55 * zoom) < .01f &&
           std::abs(advanceX - originX - 20) < .01f);
    InputDispatcher input;
    input.setSceneRoot(&game);
    const auto pick = areaWithKey(*game.controls(), "blast-breakout:Core");
    assert(pick && visible(*pick));
    click(input, *pick);
    std::array<float, 2> at{};
    Node::mapToScene(field, 173, 42, at[0], at[1]);
    input.pointerMotion(at[0], at[1], 0);
    pointerButton(input, at, BTN_LEFT, true);
    assert(visibleLabelContaining(*game.controls(), "Release"));
    pointerButton(input, at, BTN_LEFT, false);
    for (int tick = 1; tick <= 240 && !ink->paintExclusion(); ++tick)
        game.sync(tick / 120., true);
    assert(ink->paintExclusion() && ink->paintExclusion()->x > 85 * zoom &&
           ink->paintExclusion()->width <= 18.1f * zoom);
    assert(game.handleKey({.sym = XKB_KEY_r, .pressed = true}));
    assert(!ink->paintExclusion());
    auto *rocks = areaWithKey(*game.controls(), "blast-breakout:asteroids");
    assert(rocks && visible(*rocks));
    click(input, *rocks);
    assert(visibleLabelContaining(*game.controls(), "Rocks added"));
    for (int repeat = 0; repeat < 8; ++repeat)
        assert(game.handleKey({.sym = XKB_KEY_m, .pressed = true}));
    assert(visibleLabelContaining(*game.controls(), "Rocks added"));
    assert(game.handleKey({.sym = XKB_KEY_m, .pressed = false}));
    assert(game.handleKey({.sym = XKB_KEY_Escape, .pressed = true}));
    assert(restored && !game.playing());

    FurnaceSnapshot narrow;
    narrow.scale = {1.5f, zoom};
    narrow.width = 270;
    narrow.height = 236 * zoom;
    game.setSize(narrow.width, narrow.height);
    game.open(sessions, model, buffer, FurnaceGame::Breakout, std::move(narrow));
    game.layout(renderer);
    auto *reset = visibleLabelContaining(*game.controls(), "Reset");
    assert(reset && visible(*rocks));
    Button *resetButton = nullptr;
    for (auto *parent = reset->parent(); parent && !resetButton; parent = parent->parent())
        resetButton = dynamic_cast<Button *>(parent);
    assert(resetButton);
    float rockX, rockY, rockRight, rockBottom, resetX, resetY, resetRight, resetBottom;
    Node::transformedBounds(rocks, rockX, rockY, rockRight, rockBottom);
    Node::transformedBounds(resetButton->inputArea(), resetX, resetY, resetRight, resetBottom);
    assert(rockRight - rockX >= 17 * 1.5f);
    assert(rockRight <= resetX);
    input.setSceneRoot(nullptr);
}

namespace blast {
struct HalfpipeNativeTestAccess {
    static const games::HalfpipeScene &scene(const HalfpipeDock &dock) { return dock.game_.scene(); }
    static const Label &trick(const HalfpipeDock &dock) { return *dock.trick_; }
    static const HalfpipePaint &paint(const HalfpipeDock &dock) { return *dock.paint_; }
};
} // namespace blast

void runHalfpipeUiCheck() {
    using namespace blast;
    using games::HalfpipePhase;
    codecs::installImageDecoder();
    auto model = edgeModel();
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    buffer.kind = "channel";
    buffer.target = "#first";
    buffer.joined = true;
    const auto addMessage = [&](std::string text, bool live = false) {
        auto &message = buffer.messages.emplace_back();
        message.id = "line-" + std::to_string(++buffer.messagesRevision);
        message.nick = "mara";
        message.text = std::move(text);
        message.timestamp = 1000 + buffer.messagesRevision;
        message.liveChat = live;
        message.arrival = model.now;
    };
    for (int line = 0; line < 48; ++line)
        addMessage("History line " + std::to_string(line));
    addMessage("Conversation still showing");
    Theme theme;
    theme.update(model);
    Clipboard clipboard;
    PangoRenderer renderer;
    renderer.setDensity(1.25f, true);
    InputDispatcher dispatcher;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    float windowWidth = 1200, windowHeight = 800;
    const auto frame = [&] {
        ui.update(windowWidth, windowHeight, renderer.renderScale());
        ui.root().layout(renderer);
    };
    WindowActions window;
    window.synchronizeLayout = [&] {
        frame();
        return true;
    };
    ui.setWindowActions(std::move(window));
    frame();
    auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
    assert(composer);
    auto *pane = paneFor(*composer);
    auto *transcript = visibleNode<TranscriptView>(*pane);
    assert(transcript);
    auto *scroll = visibleNode<ScrollView>(*transcript);
    assert(scroll && scroll->maxScrollOffset() > 0);
    const auto composerPosition = pointerPoint(*composer);
    const float historyHeight = transcript->height();

    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
    frame();
    for (const char ch : std::string_view("halfpipe"))
        hostKey(ui, dispatcher, ch, 0, ch);
    frame();
    assert(visibleLabelContaining(ui.root(), "Night Shift"));
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    auto *dock = visibleNode<HalfpipeDock>(*pane);
    assert(dock && dispatcher.focusedArea() == dock->field());
    assertGameButtons(ui, *dock, dispatcher, renderer);
    assert(transcript->height() < historyHeight && pointerPoint(*composer) == composerPosition &&
           composer->value() == edgeDrafts[0]);
    auto &ride = HalfpipeNativeTestAccess::scene(*dock);
    const auto tick = [&] {
        model.now += 1. / 60;
        frame();
    };
    const auto waitFor = [&](auto condition) {
        for (int i = 0; i < 300 && !condition(); ++i)
            tick();
        assert(condition());
    };
    const auto rideKey = [&](std::uint32_t sym, std::uint32_t physical, bool down, bool repeat = false,
                             std::uint32_t mods = 0) {
        assert(ui.handleKey({.sym = sym, .modifiers = mods, .pressed = down}, physical, repeat));
    };
    const auto shift = [&](bool right, bool down, std::uint32_t mods = 0) {
        const std::uint32_t sym = right ? XKB_KEY_Shift_R : XKB_KEY_Shift_L;
        ui.handleKey({.sym = sym, .modifiers = mods, .pressed = down},
                     right ? KEY_RIGHTSHIFT : KEY_LEFTSHIFT);
    };
    const auto pointer = [&](const auto &point, bool down) {
        if (down)
            ui.beginPointerInteraction(point[0], point[1]);
        if (!ui.handlePointerButton(BTN_LEFT, down, point[0], point[1]))
            pointerButton(dispatcher, point, BTN_LEFT, down);
    };
    const auto click = [&](const auto &point) {
        pointer(point, true);
        pointer(point, false);
    };
    const auto pose = [&] { return std::array{ride.x, ride.y, ride.angle, ride.yaw, ride.elapsed}; };
    const std::string prefix(dock->field()->tabFocusKey().substr(0,
                          dock->field()->tabFocusKey().size() - std::string_view("field").size()));
    auto *resume = areaWithKey(*dock, prefix + "pause");
    auto *spin = areaWithKey(*dock, prefix + "pad-5");
    auto *replay = areaWithKey(*dock, prefix + "replay");
    assert(resume && spin && replay);
    const auto &trick = HalfpipeNativeTestAccess::trick(*dock);
    const auto chargeAndLaunch = [&](bool rocket = false, bool perfect = false) {
        rideKey(XKB_KEY_Down, KEY_DOWN, true);
        waitFor([&] { return ride.loaded && ride.popWindow && (!perfect || ride.sweetSpot); });
        assert(visibleLabelContaining(*dock, rocket ? "Release ↓ for Rocket"
                                             : ride.sweetSpot ? "Perfect · Release ↓ now"
                                                             : "Loaded · Release ↓ now"));
        rideKey(XKB_KEY_Down, KEY_DOWN, true, true);
        assert(ride.loading && ride.phase == HalfpipePhase::Carve);
        rideKey(XKB_KEY_Down, KEY_DOWN, false);
        waitFor([&] { return ride.phase == HalfpipePhase::Air; });
        assert(ride.rocketFlight == rocket && trick.text().empty());
        assert(visibleLabelContaining(*dock, rocket ? "Rocket flight"
                                             : ride.pop == games::HalfpipePop::Perfect ? "Perfect pop"
                                                                                      : "High pop"));
    };
    assert(visibleLabelContaining(*dock, "Rocket 0/3 tricks"));
    assert(visibleLabelContaining(*dock, "⇧A") && visibleLabelContaining(*dock, "⇧D"));
    for (int i = 0; i < 24; ++i)
        tick();
    const float coastX = ride.x;
    click(pointerPoint(*replay));
    rideKey(XKB_KEY_a, KEY_A, true);
    tick();
    assert(ride.steering == 0);
    shift(true, true);
    for (int i = 0; i < 23; ++i)
        tick();
    assert(ride.phase == HalfpipePhase::Carve && ride.steering < 0 && ride.x < coastX - .03f &&
           visibleLabelContaining(*dock, "Edge ←"));
    rideKey(XKB_KEY_D, KEY_D, true, false, KeyMod::Shift);
    tick();
    assert(ride.steering == 0);
    rideKey(XKB_KEY_A, KEY_A, false, false, KeyMod::Shift);
    tick();
    assert(ride.steering > 0 && visibleLabelContaining(*dock, "Edge →"));
    shift(true, false, KeyMod::Shift);
    rideKey(XKB_KEY_D, KEY_D, true, true, KeyMod::Shift);
    tick();
    assert(ride.steering == 0);
    rideKey(XKB_KEY_d, KEY_D, false);
    click(pointerPoint(*replay));
    chargeAndLaunch();

    const auto spinPoint = pointerPoint(*spin);
    pointer(spinPoint, true);
    waitFor([&] { return ride.spinProgress > .2f; });
    assert(!ride.grabbing && ride.angle == ride.slope);
    constexpr std::string_view spinPrefix = "Spin → ";
    const std::string partialSpin(trick.text());
    assert(partialSpin.starts_with(spinPrefix) && partialSpin.ends_with("°"));
    waitFor([&] { return ride.spinProgress > 6.45f; });
    assert(trick.text().starts_with(spinPrefix) && trick.text().ends_with("°") &&
           trick.text() != partialSpin);
    const auto spinDegrees = std::stoi(std::string(trick.text().substr(spinPrefix.size())));
    assert(spinDegrees > 360 && spinDegrees < 400);
    const auto spinningPose = pose();
    dispatcher.setFocus(composer->inputArea());
    pointer(spinPoint, false);
    tick();
    assert(pose() == spinningPose && !ride.grabbing);
    click(pointerPoint(*resume));
    waitFor([&] { return ride.elapsed > spinningPose.back(); });
    assert(!ride.grabbing && ride.yaw == spinningPose[3] && ride.angle == spinningPose[2] &&
           ride.x == spinningPose[0]);
    rideKey(XKB_KEY_Up, KEY_UP, true);
    waitFor([&] { return ride.height > 2 && ride.grabbing; });

    constexpr std::string_view arrival = "Fresh message during the jump";
    addMessage(std::string(arrival), true);
    tick();
    const auto onScreen = [&](const auto &self, const Node &node, std::string_view text) -> bool {
        if (!visible(node))
            return false;
        if (const auto *ink = dynamic_cast<const TextNode *>(&node);
            ink && ink->text().find(text) != std::string::npos) {
            float left, top, right, bottom, viewportX, viewportY, viewportRight, viewportBottom;
            Node::transformedBounds(ink, left, top, right, bottom);
            Node::transformedBounds(scroll, viewportX, viewportY, viewportRight, viewportBottom);
            return top < viewportBottom && bottom > viewportY && left < viewportRight &&
                   right > viewportX;
        }
        return std::ranges::any_of(node.children(), [&](const auto &child) {
            return self(self, *child, text);
        });
    };
    assert(ride.phase == HalfpipePhase::Air && onScreen(onScreen, *transcript, arrival));
    std::array<float, 2> overflight{};
    Node::mapToScene(dock, dock->width() * .75f, -24, overflight[0], overflight[1]);
    for (Node *hit = dispatcher.inputAreaAt(overflight[0], overflight[1]); hit; hit = hit->parent())
        assert(hit != dock);

    const auto frozen = pose();
    click(composerPosition);
    rideKey(XKB_KEY_Up, KEY_UP, false);
    assert(dispatcher.focusedArea() == composer->inputArea() && ride.grabbing);
    const auto draft = composer->value();
    hostKey(ui, dispatcher, XKB_KEY_space, 0, ' ');
    hostKey(ui, dispatcher, XKB_KEY_z, 0, 'z');
    hostKey(ui, dispatcher, XKB_KEY_Left);
    for (int i = 0; i < 12; ++i)
        tick();
    assert(pose() == frozen && ride.grabbing && dock->visible());
    assert(composer->value().size() == draft.size() + 2 && composer->value().find('z') !=
                                                             std::string::npos);
    const float newestOffset = scroll->scrollOffset();
    scroll->setScrollOffset(newestOffset - 160);
    frame();
    assert(scroll->scrollOffset() < newestOffset && !onScreen(onScreen, *transcript, arrival));

    const InputArea::KeyData heldInChat{.sym = XKB_KEY_Down, .pressed = true};
    if (!ui.handleKey(heldInChat, KEY_DOWN))
        dispatcher.keyEvent(XKB_KEY_Down, 0, 0, true);
    assert(dispatcher.focusedArea() == composer->inputArea());
    dispatcher.setFocus(dock->field());
    rideKey(XKB_KEY_Down, KEY_DOWN, true, true);
    tick();
    assert(pose() == frozen && ride.grabbing);
    rideKey(XKB_KEY_Down, KEY_DOWN, false);
    rideKey(XKB_KEY_Down, KEY_DOWN, true);
    waitFor([&] { return ride.elapsed > frozen.back(); });
    assert(!ride.grabbing && ride.extending && pose() != frozen &&
           ride.angle == frozen[2] && ride.yaw == frozen[3] && visibleLabelContaining(*dock, "Brace ↓"));
    rideKey(XKB_KEY_Down, KEY_DOWN, false);

    const auto beforeResize = pose();
    windowHeight = 235;
    frame();
    assert(!dock->visible());
    tick();
    windowHeight = 800;
    frame();
    assert(dock->visible() && pose() == beforeResize);
    click(pointerPoint(*replay));
    assert(ride.phase == HalfpipePhase::Carve && !ride.elapsed && !ride.score);

    windowWidth = 980;
    frame();
    chargeAndLaunch();
    assert(ride.direction > 0);
    rideKey(XKB_KEY_Left, KEY_LEFT, true);
    waitFor([&] { return ride.flipProgress > .7f; });
    assert(trick.text().starts_with("Backflip ") && trick.text().ends_with("°") &&
           trick.text().find("×") == std::string_view::npos);
    waitFor([&] { return ride.flipProgress > 6.4f; });
    assert(trick.text().starts_with("Backflip ×1"));
    const auto *score = visibleLabelContaining(*dock, "Night Shift");
    const auto *meter = visibleLabelContaining(*dock, "Rocket 0/3 tricks");
    assert(score && meter);
    float dockX, dockY, dockRight, dockBottom, trickX, trickY, trickRight, trickBottom;
    float scoreX, scoreY, scoreRight, scoreBottom, meterX, meterY, meterRight, meterBottom;
    Node::transformedBounds(dock, dockX, dockY, dockRight, dockBottom);
    Node::transformedBounds(&trick, trickX, trickY, trickRight, trickBottom);
    Node::transformedBounds(score, scoreX, scoreY, scoreRight, scoreBottom);
    Node::transformedBounds(meter, meterX, meterY, meterRight, meterBottom);
    assert(std::abs((trickX + trickRight) - (dockX + dockRight)) <= 1.f &&
           trickX >= dockX && trickRight <= dockRight && trickY >= scoreBottom &&
           trickBottom <= meterY && meterRight <= dockRight);
    const float heldPitch = ride.angle;
    rideKey(XKB_KEY_Left, KEY_LEFT, false);
    rideKey(XKB_KEY_Down, KEY_DOWN, true);
    tick();
    assert(ride.angle == heldPitch && ride.extending);
    waitFor([&] { return ride.phase != HalfpipePhase::Air; });
    rideKey(XKB_KEY_Down, KEY_DOWN, false);
    assert(ride.landing == games::HalfpipeLanding::Clean && trick.text().empty() &&
           visibleLabelContaining(*dock, "Clean +") && visibleLabelContaining(*dock, "Rocket 1/3"));
    chargeAndLaunch();
    assert(ride.direction < 0);
    rideKey(XKB_KEY_Left, KEY_LEFT, true);
    waitFor([&] { return ride.flipProgress > .7f; });
    assert(trick.text().starts_with("Frontflip "));
    rideKey(XKB_KEY_Left, KEY_LEFT, false);

    const auto bankRocket = [&] {
        click(pointerPoint(*replay));
        assert(!ride.rocketTricks && visibleLabelContaining(*dock, "Rocket 0/3 tricks"));
        for (const auto *progress : {"Rocket 1/3", "Rocket 2/3", "Rocket ready"}) {
            chargeAndLaunch();
            rideKey(XKB_KEY_Up, KEY_UP, true);
            waitFor([&] { return ride.grabTime > .3f; });
            assert(trick.text() == "Grab");
            rideKey(XKB_KEY_Up, KEY_UP, false);
            waitFor([&] { return ride.phase != HalfpipePhase::Air; });
            assert(ride.landing == games::HalfpipeLanding::Clean &&
                   visibleLabelContaining(*dock, progress));
        }
    };
    bankRocket();
    windowWidth = 510;
    frame();
    assert(dock->visible() && dock->width() < 450);
    const float narrowHistory = transcript->height();
    scroll->setScrollOffset(scroll->maxScrollOffset());
    frame();
    assert(dispatcher.focusedArea() == composer->inputArea());
    dispatcher.setFocus(dock->field());
    chargeAndLaunch(true);
    const int launchWall = ride.direction;
    waitFor([&] { return ride.lowGravity; });
    const float lowGAt = ride.airTime;
    assert(!ride.crossed && visibleLabelContaining(*dock, "Low G · Shift+A/D"));
    auto *inwardGuide = areaWithKey(*dock, prefix + (launchWall > 0 ? "pad-6" : "pad-7"));
    assert(inwardGuide && visibleLabelContaining(*dock, "⇧A") && visibleLabelContaining(*dock, "⇧D"));
    const float rocketLip = ride.x;
    const auto *inwardSpin = areaWithKey(*dock, prefix + (launchWall > 0 ? "pad-4" : "pad-5"));
    assert(inwardSpin);
    const auto chordPoint = pointerPoint(*inwardSpin);
    pointer(chordPoint, true);
    waitFor([&] { return std::abs(ride.spinProgress) > .015f; });
    assert(ride.x == rocketLip && ride.guiding);
    pointer(chordPoint, false);
    waitFor([&] { return ride.airTime >= lowGAt + .125f; });
    const auto inward = launchWall > 0 ? XKB_KEY_Left : XKB_KEY_Right;
    const auto inwardKey = launchWall > 0 ? KEY_LEFT : KEY_RIGHT;
    dispatcher.setFocus(inwardGuide);
    rideKey(XKB_KEY_Return, KEY_ENTER, true);
    rideKey(inward, inwardKey, true);
    const float crossTurn = 3 * std::acos(-1.f);
    waitFor([&] { return std::abs(ride.flipProgress) > crossTurn; });
    assert(trick.text().starts_with("Backflip ×1"));
    const float crossPitch = ride.angle, crossYaw = ride.yaw;
    rideKey(XKB_KEY_Down, KEY_DOWN, true);
    rideKey(inward, inwardKey, false);
    waitFor([&] { return ride.height > 12; });
    assert(ride.rocketFlight && !ride.rocketTricks && ride.angle == crossPitch && ride.yaw == crossYaw);
    constexpr std::string_view rocketArrival = "Incoming at apex";
    addMessage(std::string(rocketArrival), true);
    tick();
    assert(onScreen(onScreen, *transcript, rocketArrival) && transcript->height() == narrowHistory);
    Node::mapToScene(dock, dock->width() * (launchWall > 0 ? .8f : .2f), -120,
                     overflight[0], overflight[1]);
    for (Node *hit = dispatcher.inputAreaAt(overflight[0], overflight[1]); hit; hit = hit->parent())
        assert(hit != dock);
    const auto pausedRocket = pose();
    click(pointerPoint(*composer));
    rideKey(XKB_KEY_Return, KEY_ENTER, false);
    rideKey(XKB_KEY_Down, KEY_DOWN, false);
    const auto guideDraft = composer->value();
    hostKey(ui, dispatcher, XKB_KEY_a, 0, 'a');
    hostKey(ui, dispatcher, XKB_KEY_d, 0, 'd');
    tick();
    assert(pose() == pausedRocket && composer->value().size() == guideDraft.size() + 2 &&
           composer->value().find("ad") != std::string::npos);
    click(pointerPoint(*resume));
    shift(false, true);
    rideKey(inward, inwardKey, true, false, KeyMod::Shift);
    rideKey(XKB_KEY_Down, KEY_DOWN, true, false, KeyMod::Shift);
    waitFor([&] { return ride.x == -rocketLip; });
    assert(ride.phase == HalfpipePhase::Air && ride.angle == crossPitch && ride.yaw == crossYaw);
    rideKey(inward, inwardKey, false, false, KeyMod::Shift);
    shift(false, false, KeyMod::Shift);
    tick();
    assert(ride.x == -rocketLip && ride.angle == crossPitch && ride.yaw == crossYaw);
    waitFor([&] { return ride.phase != HalfpipePhase::Air; });
    rideKey(XKB_KEY_Down, KEY_DOWN, false);
    assert(ride.landing == games::HalfpipeLanding::Clean && ride.x == -rocketLip &&
           ride.direction == launchWall && visibleLabelContaining(*dock, "Clean cross +") &&
           visibleLabelContaining(*dock, "Rocket 1/3"));
    chargeAndLaunch();

    windowWidth = 980;
    windowHeight = 760;
    frame();
    bankRocket();
    rideKey(XKB_KEY_Down, KEY_DOWN, true);
    waitFor([&] { return visibleLabelContaining(*dock, "Overflight · Release ↓"); });
    assert(ride.y >= games::Halfpipe::overflightReleaseHeight && ride.loaded && ride.popWindow);
    rideKey(XKB_KEY_Down, KEY_DOWN, false);
    waitFor([&] { return ride.phase == HalfpipePhase::Air; });
    assert(ride.rocketFlight);
    const auto &paint = HalfpipeNativeTestAccess::paint(*dock);
    const auto projection = [&] {
        return games::HalfpipeProjection::fit(paint.width(), paint.height() + paint.y(), -paint.y());
    };
    constexpr float halfSprite = .5f * games::HalfpipeAtlas::cell * games::HalfpipeRider::scale;
    const auto fullyAbove = [&] {
        const auto view = projection();
        return ride.y * view.unit() > view.floor + halfSprite * view.scale;
    };
    float unusedX, viewportTop, paintTop;
    Node::mapToScene(scroll, 0, 0, unusedX, viewportTop);
    Node::mapToScene(&paint, 0, 0, unusedX, paintTop);
    assert(std::abs(viewportTop - paintTop) < .1f);
    const unsigned flightScore = ride.score, flightBest = ride.best, flightCombo = ride.combo;
    const float launchLip = ride.x;
    waitFor([&] {
        assert(ride.phase == HalfpipePhase::Air && ride.score == flightScore && ride.best == flightBest);
        return fullyAbove();
    });
    assert(ride.height > games::Halfpipe::rocketAirHeight && ride.lowGravity && ride.pending &&
           flightScore && visibleLabelContaining(*dock, "Low G · Shift+A/D"));
    const auto offscreen = pose();
    const float offscreenSpeed = ride.speed;
    const float oldTop = projection().viewportTop();
    windowHeight = 720;
    frame();
    assert(dock->visible() && projection().viewportTop() < oldTop && fullyAbove() &&
           pose() == offscreen && ride.speed == offscreenSpeed);

    const auto overflightDraft = composer->value();
    click(pointerPoint(*composer));
    hostKey(ui, dispatcher, XKB_KEY_c, 0, 'c');
    for (int i = 0; i < 60; ++i)
        tick();
    assert(dispatcher.focusedArea() == composer->inputArea() && pose() == offscreen && fullyAbove() &&
           ride.phase == HalfpipePhase::Air && ride.score == flightScore && ride.best == flightBest &&
           composer->value().size() == overflightDraft.size() + 1 &&
           visibleLabelContaining(*dock, "Paused · Resume or press ↓"));
    click(pointerPoint(*resume));
    rideKey(XKB_KEY_Up, KEY_UP, true);
    waitFor([&] { return ride.grabTime > .25f; });
    assert(ride.phase == HalfpipePhase::Air && fullyAbove() && ride.lowGravity && trick.text() == "Grab");
    rideKey(XKB_KEY_Up, KEY_UP, false);
    waitFor([&] {
        const auto view = projection();
        assert(ride.phase == HalfpipePhase::Air && ride.score == flightScore && ride.best == flightBest);
        return ride.y * view.unit() + halfSprite * view.scale < view.floor;
    });
    waitFor([&] { return ride.phase != HalfpipePhase::Air; });
    assert(ride.phase == HalfpipePhase::Carve && ride.landing == games::HalfpipeLanding::Clean &&
           ride.x == launchLip && ride.landingY == games::Halfpipe::wallHeight &&
           ride.y > games::Halfpipe::radius && ride.speed > offscreenSpeed &&
           ride.score == flightScore + ride.lastAward && ride.score > flightScore &&
           ride.best == std::max(ride.score, flightBest) && ride.combo == flightCombo + 1 &&
           visibleLabelContaining(*dock, "Clean +"));
    windowWidth = 1200;
    windowHeight = 800;
    frame();

    auto *close = areaWithKey(*dock, prefix + "close");
    assert(close);
    click(pointerPoint(*close));
    frame();
    assert(!dock->visible() && dispatcher.focusedArea() == composer->inputArea() &&
           transcript->height() == historyHeight);

    composer->selectAll();
    for (const char ch : std::string_view("/halfpipe"))
        hostKey(ui, dispatcher, ch, 0, ch);
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(dock->visible() && composer->value().empty() && dispatcher.focusedArea() == dock->field());
    windowWidth = 510;
    frame();
    assert(dock->visible() && dock->width() < 450);
    assert(visibleLabelContaining(*dock, "Chase air drops · 3"));
    chargeAndLaunch();
    const float ordinaryLipSpeed = ride.speed;
    const auto peakUntilContact = [&] {
        float peak = ride.height;
        waitFor([&] {
            peak = std::max(peak, ride.height);
            return ride.phase != HalfpipePhase::Air;
        });
        return peak;
    };
    const float ordinaryPeak = peakUntilContact();
    assert(std::ranges::all_of(ride.pickups, &games::HalfpipePickup::available));
    click(pointerPoint(*replay));
    chargeAndLaunch(false, true);
    assert(ride.pop == games::HalfpipePop::Perfect && ride.speed > ordinaryLipSpeed);
    assert(peakUntilContact() > ordinaryPeak + .3f);

    click(pointerPoint(*replay));
    chargeAndLaunch();
    const float airLip = ride.x;
    shift(false, true);
    rideKey(XKB_KEY_A, KEY_A, true, false, KeyMod::Shift);
    for (int i = 0; i < 16; ++i)
        tick();
    assert(!ride.lowGravity && ride.steering < 0 && ride.x < airLip - .04f &&
           ride.angle == ride.slope && ride.flipProgress == 0 && visibleLabelContaining(*dock, "Air steer ←"));
    rideKey(XKB_KEY_A, KEY_A, false, false, KeyMod::Shift);
    shift(false, false, KeyMod::Shift);
    rideKey(XKB_KEY_Right, KEY_RIGHT, true);
    tick();
    assert(ride.flipProgress < 0 && !ride.steering);
    shift(false, true);
    rideKey(XKB_KEY_A, KEY_A, true, false, KeyMod::Shift);
    for (int i = 0; i < 5; ++i)
        tick();
    assert(!ride.lowGravity && ride.steering < 0 && trick.text().starts_with("Frontflip"));
    rideKey(XKB_KEY_Right, KEY_RIGHT, false, false, KeyMod::Shift);
    const auto airPaused = pose();
    click(pointerPoint(*composer));
    shift(false, false, KeyMod::Shift);
    rideKey(XKB_KEY_a, KEY_A, false);
    hostKey(ui, dispatcher, XKB_KEY_d, 0, 'd');
    tick();
    assert(pose() == airPaused && composer->value() == "d");
    composer->selectAll();
    hostKey(ui, dispatcher, XKB_KEY_BackSpace);
    click(pointerPoint(*resume));
    waitFor([&] { return ride.elapsed > airPaused.back(); });
    assert(ride.steering == 0 && ride.x < airPaused[0] && ride.angle == airPaused[2] &&
           ride.yaw == airPaused[3]);

    click(pointerPoint(*replay));
    chargeAndLaunch();
    waitFor([&] { return ride.lowGravity; });
    shift(false, true);
    rideKey(XKB_KEY_A, KEY_A, true, false, KeyMod::Shift);
    for (int i = 0; i < 18; ++i)
        tick();
    rideKey(XKB_KEY_A, KEY_A, false, false, KeyMod::Shift);
    shift(false, false, KeyMod::Shift);
    waitFor([&] { return ride.power == games::HalfpipePower::Lift; });
    const auto *lift = visibleLabelContaining(*dock, "Lift · Extra air");
    assert(lift && std::ranges::none_of(ride.pickups, [](const auto &drop) {
        return drop.kind == games::HalfpipePower::Lift && drop.available;
    }));
    float statusLeft, statusTop, statusRight, statusBottom;
    Node::transformedBounds(lift, statusLeft, statusTop, statusRight, statusBottom);
    Node::transformedBounds(dock, dockX, dockY, dockRight, dockBottom);
    assert(statusLeft >= dockX && statusRight <= dockRight &&
           statusTop > dockY && statusBottom < dockBottom);
    const auto poweredPose = pose();
    const float poweredTime = ride.powerTime;
    click(pointerPoint(*composer));
    hostKey(ui, dispatcher, XKB_KEY_d, 0, 'd');
    windowWidth = 535;
    for (int i = 0; i < 24; ++i)
        tick();
    assert(composer->value() == "d" && pose() == poweredPose && ride.powerTime == poweredTime &&
           visibleLabelContaining(*dock, "Lift · Extra air"));
    click(pointerPoint(*resume));
    assert(peakUntilContact() > ordinaryPeak + .2f);
    click(pointerPoint(*replay));
    assert(ride.power == games::HalfpipePower::None &&
           visibleLabelContaining(*dock, "Chase air drops · 3"));

    chargeAndLaunch();
    const float lip = ride.x;
    shift(false, true);
    ui.handleKey({.sym = XKB_KEY_Left, .modifiers = KeyMod::Shift, .pressed = true}, KEY_LEFT);
    for (int i = 0; i < 4; ++i)
        tick();
    ui.handleKey({.sym = XKB_KEY_Left, .modifiers = KeyMod::Shift, .pressed = false}, KEY_LEFT);
    shift(false, false, KeyMod::Shift);
    assert(!ride.guiding && ride.x == lip && ride.flipProgress == 0);

    waitFor([&] { return ride.guiding; });
    for (const auto &[sym, physical] : {std::pair{XKB_KEY_a, KEY_A}, std::pair{XKB_KEY_d, KEY_D}}) {
        rideKey(sym, physical, true);
        for (int i = 0; i < 5; ++i)
            tick();
        rideKey(sym, physical, false);
        assert(ride.phase == HalfpipePhase::Air && ride.x == lip && ride.flipProgress == 0);
    }
    const auto stepX = [&] {
        const float x = ride.x;
        tick();
        return ride.x - x;
    };
    rideKey(XKB_KEY_Left, KEY_LEFT, true);
    waitFor([&] { return ride.flipProgress > .014f; });
    assert(ride.x == lip);
    shift(true, true);
    shift(false, true, KeyMod::Shift);
    const float started = stepX();
    shift(true, false, KeyMod::Shift);
    const float continued = stepX();
    assert(continued < started && started < 0);
    shift(false, false, KeyMod::Shift);
    const float coast = stepX();
    for (int i = 0; i < 8; ++i) {
        rideKey(XKB_KEY_Left, KEY_LEFT, true, true);
        assert(std::abs(stepX() - coast) < .001f);
    }
    assert(std::abs(ride.flipProgress) < .3f);
    rideKey(XKB_KEY_Left, KEY_LEFT, false);
    rideKey(XKB_KEY_Up, KEY_UP, true);
    rideKey(XKB_KEY_Right, KEY_RIGHT, true);
    waitFor([&] { return ride.spinProgress > .04f; });
    const auto spinBeforeLetters = ride.spinProgress;
    rideKey(XKB_KEY_a, KEY_A, true);
    rideKey(XKB_KEY_d, KEY_D, true);
    tick();
    assert(ride.spinProgress > spinBeforeLetters && !ride.grabbing && std::abs(stepX() - coast) < .001f);
    rideKey(XKB_KEY_a, KEY_A, false);
    rideKey(XKB_KEY_d, KEY_D, false);
    rideKey(XKB_KEY_Up, KEY_UP, false);
    rideKey(XKB_KEY_Right, KEY_RIGHT, false);
    const auto leftPad = pointerPoint(*areaWithKey(*dock, prefix + "pad-6"));
    pointer(leftPad, true);
    assert(stepX() < coast);
    pointer(leftPad, false);
    rideKey(XKB_KEY_p, KEY_P, true);
    rideKey(XKB_KEY_p, KEY_P, false);
    const auto paused = pose();
    rideKey(XKB_KEY_a, KEY_A, true);
    rideKey(XKB_KEY_a, KEY_A, false);
    rideKey(XKB_KEY_d, KEY_D, true);
    rideKey(XKB_KEY_d, KEY_D, false);
    tick();
    assert(pose() == paused && visibleLabelContaining(*dock, "Paused"));
    assert(std::ranges::none_of(model.actions, [](const auto &action) {
        return action.type == "command" || action.type == "send";
    }));
    dispatcher.setSceneRoot(nullptr);
}

namespace blast {
struct BmxNativeTestAccess {
    static const games::Bmx &game(const BmxDock &dock) { return dock.game_; }
};
} // namespace blast

void runBmxUiCheck() {
    using namespace blast;
    codecs::installImageDecoder();
    auto model = edgeModel();
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    buffer.kind = "channel";
    buffer.target = "#first";
    buffer.joined = true;
    const auto addMessage = [&](std::string text, bool live = false) {
        auto &message = buffer.messages.emplace_back();
        message.id = "bmx-line-" + std::to_string(++buffer.messagesRevision);
        message.nick = "mara";
        message.text = std::move(text);
        message.timestamp = 1000 + buffer.messagesRevision;
        message.liveChat = live;
        message.arrival = model.now;
    };
    for (int line = 0; line < 48; ++line)
        addMessage("Conversation line " + std::to_string(line));
    Theme theme;
    theme.update(model);
    Clipboard clipboard;
    PangoRenderer renderer;
    InputDispatcher dispatcher;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    float windowWidth = 1200, windowHeight = 800;
    const auto frame = [&] {
        ui.update(windowWidth, windowHeight, renderer.renderScale());
        ui.root().layout(renderer);
    };
    WindowActions window;
    window.synchronizeLayout = [&] {
        frame();
        return true;
    };
    ui.setWindowActions(std::move(window));
    frame();
    auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
    assert(composer);
    auto *pane = paneFor(*composer);
    auto *transcript = visibleNode<TranscriptView>(*pane);
    assert(transcript);
    auto *scroll = visibleNode<ScrollView>(*transcript);
    assert(scroll && scroll->maxScrollOffset() > 0);
    const auto composerPosition = pointerPoint(*composer);
    const float historyHeight = transcript->height();
    const auto type = [&](std::string_view text) {
        for (const unsigned char ch : text)
            hostKey(ui, dispatcher, ch, 0, ch);
    };
    const auto paletteCommand = [&](std::string_view query, std::string_view title) {
        hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
        frame();
        type(query);
        frame();
        assert(visibleLabelContaining(ui.root(), title));
        hostKey(ui, dispatcher, XKB_KEY_Return);
        frame();
    };
    paletteCommand("bmx", "Signal Ridge");
    auto *dock = visibleNode<BmxDock>(*pane);
    assert(dock && dispatcher.focusedArea() == dock->field());
    assertGameButtons(ui, *dock, dispatcher, renderer);
    assert(transcript->height() < historyHeight && pointerPoint(*composer) == composerPosition &&
           composer->value() == edgeDrafts[0]);
    const auto &game = BmxNativeTestAccess::game(*dock);
    const auto &ride = game.scene();
    auto fieldKey = dock->field()->tabFocusKey();
    fieldKey.remove_suffix(std::string_view("field").size());
    const std::string prefix(fieldKey);
    const auto pad = [&](std::string_view caption, std::string_view id) {
        const auto *label = labelWithText(*dock, caption);
        assert(label && visible(*label));
        const auto ink = renderer.measureText(label->text(), label->fontSize(), label->font(), 0, 1,
                                              TextAlign::Center, TextEllipsize::End, false);
        assert(ink.width <= label->width() + 1);
        auto *area = areaWithKey(*dock, prefix + std::string(id));
        assert(area);
        const auto point = pointerPoint(*area);
        assert(dispatcher.inputAreaAt(point[0], point[1]) == area);
        return area;
    };
    windowWidth = 510;
    frame();
    assert(dock->visible() && dock->width() < 370);
    windowWidth -= std::max(0.f, dock->width() - 320.5f);
    frame();
    assert(dock->visible() && dock->width() >= 320 && dock->width() < 322);
    assert(!areaWithKey(*dock, prefix + "new"));
    pad("Pause", "pause");
    pad("Replay", "replay");
    pad("Close", "close");
    const auto *scoreLabel = labelWithText(*dock, "0 · Signal Ridge");
    assert(scoreLabel && visible(*scoreLabel));
    const auto scoreInk = renderer.measureText(scoreLabel->text(), scoreLabel->fontSize(),
                                              scoreLabel->font(), 0, 1, TextAlign::Start,
                                              TextEllipsize::End, false);
    assert(scoreInk.width <= scoreLabel->width() + 1);
    pad("↑ Pedal", "pad-0");
    pad("↓ Brake", "pad-1");
    pad("← ↶", "pad-2");
    pad("→ ↷", "pad-3");
    auto *trickPad = pad("Shift Trick", "pad-4");
    assert(!areaWithKey(*dock, prefix + "pad-5"));
    windowWidth = 1200;
    frame();
    const auto pressPad = [&](const InputArea &area, bool down) {
        const auto point = pointerPoint(area);
        if (down)
            ui.beginPointerInteraction(point[0], point[1], true);
        assert(!ui.handlePointerButton(BTN_LEFT, down, point[0], point[1], false));
        pointerButton(dispatcher, point, BTN_LEFT, down);
    };
    const auto pose = [&] {
        return std::array<double, 6>{ride.x, ride.y, ride.angle, ride.elapsed, ride.airTime, ride.weight};
    };
    const auto tick = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            model.now += 1. / 60;
            frame();
        }
    };
    const auto rideUntil = [&](auto condition) {
        for (int i = 0; i < 180 && !condition(); ++i)
            tick(1);
        assert(condition());
    };
    const auto rideKey = [&](std::uint32_t sym, std::uint32_t physical, bool down,
                             bool repeat = false) {
        assert(ui.handleKey({.sym = sym, .pressed = down}, physical, repeat));
    };
    const double trailhead = ride.x;
    tick(24);
    assert(ride.x == trailhead && ride.speed == 0 && visibleLabelContaining(*dock, "↑ pedal"));
    hostKey(ui, dispatcher, XKB_KEY_p, 0, 'p');
    assert(visibleLabelContaining(*dock, "Paused"));
    hostKey(ui, dispatcher, XKB_KEY_p, 0, 'p');
    for (const auto &[sym, physical] : {std::pair{XKB_KEY_Left, KEY_LEFT},
                                        std::pair{XKB_KEY_Right, KEY_RIGHT},
                                        std::pair{XKB_KEY_Down, KEY_DOWN}}) {
        rideKey(sym, physical, true);
        tick(12);
        rideKey(sym, physical, false);
        assert(ride.x == trailhead && ride.speed == 0);
    }
    rideKey(XKB_KEY_Up, KEY_UP, true);
    tick(15);
    assert(ride.x > trailhead && ride.vx > 0 && ride.pedaling);
    const auto upright = ride.angle;
    rideKey(XKB_KEY_Left, KEY_LEFT, true);
    tick(6);
    assert(ride.phase == games::BmxPhase::Ride && ride.rearContact && !ride.frontContact &&
           ride.weight < -.55f && ride.angle > upright + .06f && ride.pedaling);
    rideKey(XKB_KEY_Up, KEY_UP, true, true);
    rideKey(XKB_KEY_Left, KEY_LEFT, true, true);
    tick(1);
    assert(ride.weight < -.65f && ride.pedaling);
    rideKey(XKB_KEY_Left, KEY_LEFT, false);
    tick(12);
    assert(std::abs(ride.weight) < .05f && ride.pedaling);
    const double coastStart = ride.x;
    const float pedalSpeed = ride.speed;
    rideKey(XKB_KEY_Up, KEY_UP, false);
    rideKey(XKB_KEY_Right, KEY_RIGHT, true);
    tick(12);
    assert(ride.x > coastStart && ride.speed > 0 && ride.speed < pedalSpeed && !ride.pedaling &&
           ride.weight > .9f && ride.angularVelocity < 0);
    rideKey(XKB_KEY_Up, KEY_UP, true);
    tick(6);
    assert(ride.weight > .9f && ride.pedaling);
    rideKey(XKB_KEY_Down, KEY_DOWN, true);
    rideUntil([&] { return ride.speed == 0; });
    const auto stopped = ride.x;
    tick(8);
    assert(ride.x == stopped && !ride.pedaling);
    rideKey(XKB_KEY_Up, KEY_UP, false);
    rideKey(XKB_KEY_Right, KEY_RIGHT, false);
    rideKey(XKB_KEY_Down, KEY_DOWN, false);
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    rideKey(XKB_KEY_Right, KEY_RIGHT, true);
    rideKey(XKB_KEY_Up, KEY_UP, true);
    tick(34);
    assert(ride.pedaling && ride.weight > .9f && ride.angle < -.06f && ride.frontContact);
    rideKey(XKB_KEY_Up, KEY_UP, false);
    rideKey(XKB_KEY_Right, KEY_RIGHT, false);
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    rideKey(XKB_KEY_Up, KEY_UP, true);
    tick(23);
    auto *replay = areaWithKey(*dock, prefix + "replay");
    assert(replay);
    dispatcher.setFocus(replay);
    const auto beforeSpace = pose();
    hostKey(ui, dispatcher, XKB_KEY_space, 0, ' ');
    assert(pose() == beforeSpace && ride.pedaling && dispatcher.focusedArea() == replay);
    rideUntil([&] { return ride.phase == games::BmxPhase::Air; });
    assert(ride.pedaling && !ride.rearContact && !ride.frontContact);
    rideKey(XKB_KEY_Shift_L, KEY_LEFTSHIFT, true);
    rideUntil([&] { return ride.trickTime > .21f; });
    assert(ride.trick && ride.pedaling && visibleLabelContaining(*dock, "One-hander"));
    constexpr std::string_view arrival = "Fresh message along the trail";
    addMessage(std::string(arrival), true);
    tick(1);
    const auto onScreen = [&](const auto &self, const Node &node) -> bool {
        if (!visible(node))
            return false;
        if (const auto *ink = dynamic_cast<const TextNode *>(&node);
            ink && ink->text().find(arrival) != std::string::npos) {
            float x, y, right, bottom, scrollX, scrollY, scrollRight, scrollBottom;
            Node::transformedBounds(ink, x, y, right, bottom);
            Node::transformedBounds(scroll, scrollX, scrollY, scrollRight, scrollBottom);
            return y < scrollBottom && bottom > scrollY && x < scrollRight && right > scrollX;
        }
        return std::ranges::any_of(node.children(), [&](const auto &child) {
            return self(self, *child);
        });
    };
    assert(onScreen(onScreen, *transcript));
    std::array<float, 2> overflight{};
    Node::mapToScene(dock, dock->width() * .75f, -24, overflight[0], overflight[1]);
    for (Node *hit = dispatcher.inputAreaAt(overflight[0], overflight[1]); hit; hit = hit->parent())
        assert(hit != dock);

    hostKey(ui, dispatcher, XKB_KEY_Escape);
    rideKey(XKB_KEY_Shift_L, KEY_LEFTSHIFT, false);
    rideKey(XKB_KEY_Up, KEY_UP, false);
    assert(dispatcher.focusedArea() == composer->inputArea() && ride.trick);
    const auto frozen = pose();
    composer->selectAll();
    type("Ridge chat");
    hostKey(ui, dispatcher, XKB_KEY_Left);
    type("!");
    tick(8);
    assert(composer->value() == "Ridge cha!t" && pose() == frozen && dock->visible());
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(std::ranges::any_of(model.actions, [](const auto &action) {
        return action.type == "send" && action.text == "Ridge cha!t";
    }));

    paletteCommand("bmx", "Signal Ridge");
    rideKey(XKB_KEY_Shift_L, KEY_LEFTSHIFT, true, true);
    tick(2);
    assert(pose() != frozen && !ride.trick && !ride.frontFlips);
    rideKey(XKB_KEY_Shift_L, KEY_LEFTSHIFT, false);
    rideUntil([&] { return ride.phase != games::BmxPhase::Air; });
    assert(ride.landing == games::BmxLanding::Clean && ride.flow == 1 &&
           visibleLabelContaining(*dock, "Clean one-hander") && visibleLabelContaining(*dock, "Flow 1/"));
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    rideKey(XKB_KEY_Up, KEY_UP, true);
    rideUntil([&] { return ride.phase == games::BmxPhase::Air; });
    assert(ride.pedaling);
    dispatcher.setFocus(trickPad);
    rideKey(XKB_KEY_Return, KEY_ENTER, true);
    tick(1);
    assert(ride.trick && ride.pedaling);
    rideKey(XKB_KEY_Return, KEY_ENTER, false);
    tick(1);
    assert(!ride.trick && ride.pedaling);
    pressPad(*trickPad, true);
    rideUntil([&] { return ride.trickTime > .21f; });
    assert(ride.trick && ride.pedaling && dispatcher.focusedArea() == trickPad);
    pressPad(*trickPad, false);
    rideUntil([&] { return ride.phase != games::BmxPhase::Air; });
    rideKey(XKB_KEY_Up, KEY_UP, false);
    assert(ride.landing == games::BmxLanding::Clean && visibleLabelContaining(*dock, "Clean one-hander"));

    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    rideKey(XKB_KEY_Up, KEY_UP, true);
    rideUntil([&] { return ride.phase == games::BmxPhase::Air; });
    rideKey(XKB_KEY_Shift_L, KEY_LEFTSHIFT, true);
    rideUntil([&] { return ride.phase != games::BmxPhase::Air; });
    assert(ride.phase == games::BmxPhase::Ride && ride.landing == games::BmxLanding::Sketchy &&
           ride.score == 20 && (ride.frontContact || ride.rearContact));
    rideKey(XKB_KEY_Shift_L, KEY_LEFTSHIFT, false);
    rideKey(XKB_KEY_Down, KEY_DOWN, true);
    rideUntil([&] { return ride.speed == 0; });
    const auto catchStop = ride.x;
    rideUntil([&] { return ride.rearContact && ride.frontContact; });
    tick(8);
    assert(ride.phase == games::BmxPhase::Ride && ride.rearContact && ride.frontContact &&
           ride.score == 20 && ride.x == catchStop);
    rideKey(XKB_KEY_Up, KEY_UP, false);
    rideKey(XKB_KEY_Down, KEY_DOWN, false);

    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    rideKey(XKB_KEY_Up, KEY_UP, true);
    tick(395);
    rideUntil([&] { return ride.x >= 70; });
    assert(ride.phase == games::BmxPhase::Ride && ride.pedaling);
    rideKey(XKB_KEY_Left, KEY_LEFT, true);
    bool climbedOnRear = false;
    rideUntil([&] {
        climbedOnRear |= ride.phase == games::BmxPhase::Ride && ride.x > 74.3 &&
                         ride.rearContact && !ride.frontContact && ride.weight < -.9f;
        return ride.phase != games::BmxPhase::Ride;
    });
    assert(climbedOnRear && ride.phase == games::BmxPhase::Air && ride.x > 74.6 &&
           ride.vy > 5 && ride.pedaling && ride.weight < -.9f);
    rideKey(XKB_KEY_Left, KEY_LEFT, false);
    rideKey(XKB_KEY_Up, KEY_UP, false);

    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    rideKey(XKB_KEY_Up, KEY_UP, true);
    tick(430);
    rideUntil([&] { return ride.phase == games::BmxPhase::Air && ride.x >= 75; });
    assert(ride.vy > 6);
    const auto preTrickScore = ride.score;
    rideKey(XKB_KEY_Shift_L, KEY_LEFTSHIFT, true);
    tick(22);
    assert(ride.trick && ride.trickTime > .2f);
    rideKey(XKB_KEY_Shift_L, KEY_LEFTSHIFT, false);
    rideUntil([&] { return ride.airTime >= 1.012f; });
    rideKey(XKB_KEY_Right, KEY_RIGHT, true);
    tick(51);
    assert(ride.phase == games::BmxPhase::Air);
    rideKey(XKB_KEY_Right, KEY_RIGHT, false);
    rideKey(XKB_KEY_Left, KEY_LEFT, true);
    rideUntil([&] { return ride.phase != games::BmxPhase::Air; });
    rideKey(XKB_KEY_Left, KEY_LEFT, false);
    assert(ride.phase == games::BmxPhase::Ride && ride.frontContact && ride.frontFlips == 1 &&
           ride.landing == games::BmxLanding::Sketchy && ride.lastAward > 400 &&
           ride.score == preTrickScore + ride.lastAward);
    const auto landedX = ride.x;
    const auto landedScore = ride.score;
    tick(25);
    assert(ride.phase == games::BmxPhase::Ride && ride.rearContact && ride.frontContact &&
           ride.x > landedX + 3 && ride.score == landedScore);
    rideKey(XKB_KEY_Up, KEY_UP, false);

    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
    frame();
    const auto inPalette = pose();
    tick(6);
    assert(dispatcher.focusedArea() != dock->field() && pose() == inPalette);
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();

    paletteCommand("bmx", "Signal Ridge");
    ui.setWindowActive(false);
    const auto unfocused = pose();
    tick(8);
    ui.setWindowActive(true);
    tick(2);
    assert(pose() == unfocused);
    paletteCommand("bmx", "Signal Ridge");
    tick(2);
    windowHeight = 235;
    frame();
    assert(!dock->visible());
    const auto compressed = pose();
    tick(8);
    windowHeight = 800;
    frame();
    assert(dock->visible() && pose() == compressed);

    paletteCommand("halfpipe", "Night Shift");
    assert(!dock->visible() && visibleNode<HalfpipeDock>(*pane));
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    const auto actions = model.actions.size();
    type("/BmX");
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(dock->visible() && !visibleNode<HalfpipeDock>(*pane) && composer->value().empty() &&
           dispatcher.focusedArea() == dock->field());
    assert(std::none_of(model.actions.begin() + actions, model.actions.end(), [](const auto &action) {
        return action.type == "command" || action.type == "send";
    }));

    windowWidth = 510;
    frame();
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    const auto *flatHint = labelWithText(*dock, "↑ pedal · Hold ← to pull a backflip");
    assert(flatHint && visible(*flatHint));
    const auto hintInk = renderer.measureText(flatHint->text(), flatHint->fontSize(),
                                             flatHint->font(), 0, 1, TextAlign::Center,
                                             TextEllipsize::End, false);
    assert(hintInk.width <= flatHint->width() + 1);
    rideKey(XKB_KEY_Up, KEY_UP, true);
    tick(12);
    rideKey(XKB_KEY_Left, KEY_LEFT, true);
    rideUntil([&] { return ride.phase != games::BmxPhase::Ride || ride.wheelie; });
    assert(ride.phase == games::BmxPhase::Ride && ride.rearContact && !ride.frontContact &&
           ride.pedaling);
    rideKey(XKB_KEY_Left, KEY_LEFT, true, true);
    rideUntil([&] { return ride.phase != games::BmxPhase::Ride; });
    assert(ride.phase == games::BmxPhase::Air && ride.pedaling &&
           !ride.rearContact && !ride.frontContact);
    rideUntil([&] { return ride.phase != games::BmxPhase::Air || ride.angle >= 3; });
    assert(ride.phase == games::BmxPhase::Air && ride.angle < 3.5f && ride.score == 0 &&
           ride.angularVelocity > 0 && ride.height > .75f);
    rideUntil([&] { return ride.phase != games::BmxPhase::Air || ride.flips; });
    assert(ride.phase == games::BmxPhase::Air && visibleLabelContaining(*dock, "Release to hold"));
    rideKey(XKB_KEY_Left, KEY_LEFT, false);
    rideUntil([&] { return ride.phase != games::BmxPhase::Air; });
    rideKey(XKB_KEY_Up, KEY_UP, false);
    assert(ride.phase == games::BmxPhase::Ride && ride.landing == games::BmxLanding::Clean &&
           ride.flips == 1 && ride.lastAward == 490 && ride.score == 490 &&
           game.ground(ride.x + games::Bmx::wheelBase * .5).y == 0);
    rideUntil([&] { return visibleLabelContaining(*dock, "Clean backflip +490"); });
    windowWidth = 1200;
    frame();
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');

    const auto flip = [&](std::uint32_t sym, std::uint32_t physical, bool back, bool preLip) {
        rideKey(XKB_KEY_Up, KEY_UP, true);
        if (preLip)
            rideUntil([&] { return ride.x >= 11.7; });
        else
            rideUntil([&] { return ride.phase == games::BmxPhase::Air; });
        assert(ride.phase == (preLip ? games::BmxPhase::Ride : games::BmxPhase::Air) &&
               ride.vx > 0 && ride.pedaling);
        rideKey(sym, physical, true);
        rideUntil([&] { return ride.phase != games::BmxPhase::Ride; });
        assert(ride.phase == games::BmxPhase::Air &&
               visibleLabelContaining(*dock, "Release to hold"));
        tick(6);
        rideKey(sym, physical, true, true);
        rideKey(XKB_KEY_Up, KEY_UP, true, true);
        assert(ride.pedaling && (back ? ride.angularVelocity > 2 : ride.angularVelocity < -2));
        const auto counter = back ? XKB_KEY_Right : XKB_KEY_Left;
        const auto counterKey = back ? KEY_RIGHT : KEY_LEFT;
        const auto angle = ride.angle;
        const auto x = ride.x;
        rideKey(counter, counterKey, true);
        tick(5);
        assert(ride.angularVelocity == 0 && ride.angle == angle && ride.x > x);
        rideKey(counter, counterKey, false);
        tick(1);
        assert(back ? ride.angularVelocity > 0 : ride.angularVelocity < 0);
        rideUntil([&] {
            return ride.phase != games::BmxPhase::Air || (back ? ride.flips : ride.frontFlips);
        });
        assert(ride.phase == games::BmxPhase::Air);
        rideKey(sym, physical, false);
        rideUntil([&] { return ride.phase != games::BmxPhase::Air; });
        rideKey(XKB_KEY_Up, KEY_UP, false);
        assert(ride.phase == games::BmxPhase::Ride && ride.landing == games::BmxLanding::Clean &&
               (back ? ride.flips : ride.frontFlips) == 1);
        rideUntil([&] { return visibleLabelContaining(*dock, back ? "Clean backflip" : "Clean frontflip"); });
    };
    flip(XKB_KEY_Left, KEY_LEFT, true, false);
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    flip(XKB_KEY_Right, KEY_RIGHT, false, true);
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    rideKey(XKB_KEY_Up, KEY_UP, true);
    rideUntil([&] { return ride.phase == games::BmxPhase::Air; });
    tick(12);
    rideKey(XKB_KEY_Left, KEY_LEFT, true);
    tick(10);
    rideKey(XKB_KEY_Left, KEY_LEFT, false);
    rideUntil([&] { return ride.phase != games::BmxPhase::Air; });
    assert(ride.phase == games::BmxPhase::Ride && ride.rearContact && !ride.frontContact &&
           ride.wheelie && ride.angularVelocity < -.7f && ride.score > 0);
    const auto rearAward = ride.score;
    const auto rearX = ride.x;
    rideUntil([&] { return ride.phase != games::BmxPhase::Ride || ride.frontContact; });
    rideKey(XKB_KEY_Up, KEY_UP, false);
    assert(ride.phase == games::BmxPhase::Ride && ride.frontContact && ride.x > rearX &&
           ride.score == rearAward);
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    tick(24);
    assert(ride.x == trailhead && ride.speed == 0 && ride.score == 0 &&
           visibleLabelContaining(*dock, "↑ pedal"));

    windowWidth = 510;
    frame();
    rideKey(XKB_KEY_Up, KEY_UP, true);
    bool approachedFlag = false;
    for (int i = 0; i < 240 && ride.phase != games::BmxPhase::Finished; ++i) {
        model.now += .25;
        frame();
        if (ride.x > games::Bmx::finishX - 10 && ride.x < games::Bmx::finishX) {
            assert(!visibleLabelContaining(*dock, "Finished"));
            approachedFlag = true;
        }
    }
    const auto *finished = visibleLabelContaining(*dock, "Finished · ");
    assert(approachedFlag && ride.phase == games::BmxPhase::Finished &&
           ride.x == games::Bmx::finishX && ride.score > 0 && finished &&
           finished->text().ends_with(" s · Replay (R)"));
    const auto finishInk = renderer.measureText(finished->text(), finished->fontSize(),
                                               finished->font(), 0, 1, TextAlign::Center,
                                               TextEllipsize::End, false);
    const auto *done = labelWithText(*dock, "Done");
    const auto *doneButton = done ? dynamic_cast<const Button *>(done->parent()) : nullptr;
    assert(finishInk.width <= finished->width() + 1 && doneButton && !doneButton->enabled());
    const auto completed = pose();
    const auto banked = ride.score, best = ride.best;
    tick(18);
    rideKey(XKB_KEY_Up, KEY_UP, false);
    hostKey(ui, dispatcher, XKB_KEY_p, 0, 'p');
    hostKey(ui, dispatcher, XKB_KEY_Up);
    tick(12);
    assert(pose() == completed && ride.score == banked && !ride.pedaling);
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    type("finish note");
    frame();
    assert(composer->value() == "finish note" && pose() == completed &&
           dispatcher.focusedArea() == composer->inputArea());
    pressPad(*replay, true);
    pressPad(*replay, false);
    frame();
    assert(ride.phase == games::BmxPhase::Ride && !ride.x && !ride.elapsed && !ride.score &&
           ride.best == best && composer->value() == "finish note");
    windowWidth = 1200;
    frame();

    auto *close = areaWithKey(*dock, prefix + "close");
    assert(close);
    click(dispatcher, *close);
    frame();
    assert(!dock->visible() && dispatcher.focusedArea() == composer->inputArea() &&
           transcript->height() == historyHeight);
    paletteCommand("bmx", "Signal Ridge");
    assert(dock->visible() && ride.phase == games::BmxPhase::Ride && !ride.x &&
           composer->value() == "finish note");
    dispatcher.setSceneRoot(nullptr);
}

void runFurnaceUiCheck() {
    using namespace blast;
    PangoRenderer renderer;
    furnaceVirtualPadCheck(renderer);
    furnaceScaffoldRecapCheck(renderer);
    breakoutNativeCheck(renderer);
    FurnaceSnapshot wide;
    wide.width = 560;
    wide.height = 260;
    wide.plates.push_back({{12, 44, 500, 140}, {}, {}, LayoutRect{24, 58, 180, 95}});
    const auto fixtures = glassfallFixtures(wide);
    games::Aquarium tank(wide.width, wide.height, 1, 4, fixtures);
    const auto &paint = tank.materials();
    const auto hasPaint = [&](games::Point at) {
        const auto x = int(at.x / paint.cellWidth()), y = int(at.y / paint.cellHeight());
        return paint.pixels()[std::size_t(y * paint.columns() + x)].a != 0;
    };
    const games::Point photo{114, 100}, gutter{440, 100}, below{114, 170};
    for (const auto p : {photo, gutter, below})
        tank.paint(p, p, 6, games::Material::Stone);
    assert(!hasPaint(photo) && hasPaint(gutter) && hasPaint(below));
    tank.paint(gutter, gutter, 6, games::Material::Stone, true);
    assert(!hasPaint(gutter) && hasPaint(below));
    codecs::installImageDecoder();
    auto model = edgeModel();
    auto &buffer = model.buffers.at(edgeBuffers[0]);
    buffer.kind = "channel";
    buffer.target = "#first";
    buffer.joined = true;
    for (int i = 0; i < 4; ++i) {
        auto &message = buffer.messages.emplace_back();
        message.id = "filler-" + std::to_string(i);
        message.nick = "mara";
        message.text = "A synthetic conversation line.";
        message.timestamp = 90 + i;
    }
    auto &url = buffer.messages.emplace_back();
    url.id = "url";
    url.nick = "mara";
    url.text = "https://example.invalid/synthetic-wrapped-message";
    url.timestamp = 95;
    auto &hidden = buffer.messages.emplace_back();
    hidden.id = "hidden";
    hidden.nick = "mara";
    hidden.text = "https://hidden.invalid/never-reveal";
    hidden.timestamp = 96;
    hidden.deleted = true;
    Theme theme;
    theme.update(model);
    Clipboard clipboard;
    InputDispatcher dispatcher;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1200, 800, renderer.renderScale());
        ui.root().layout(renderer);
    };
    WindowActions window;
    window.synchronizeLayout = [&] {
        frame();
        return true;
    };
    ui.setWindowActions(std::move(window));
    frame();
    auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
    assert(composer);
    const std::string route = "/glassfall\n" + buffer.id;
    ui.execute(route);
    frame();
    auto *field = areaWithKey(ui.root(), "blast-furnace:field");
    assert(field && dispatcher.focusedArea() == field);
    auto *game = dynamic_cast<FurnaceSurface *>(field->parent());
    assert(game && game->playing() && visibleLabelContaining(*game, "Pour water"));
    nativeKey(ui, dispatcher, XKB_KEY_8, 0, '8');
    frame();
    assert(visibleLabelContaining(*game, "Steam"));
    const auto press = [&](const auto &point) {
        ui.beginPointerInteraction(point[0], point[1]);
        assert(!ui.handlePointerButton(BTN_LEFT, true, point[0], point[1]));
        pointerButton(dispatcher, point, BTN_LEFT, true);
    };
    const auto release = [&](const auto &point) {
        assert(!ui.handlePointerButton(BTN_LEFT, false, point[0], point[1]));
        pointerButton(dispatcher, point, BTN_LEFT, false);
    };
    auto *stone = areaWithKey(*game, "blast-aquarium:Stone");
    assert(stone);
    const auto palettePoint = pointerPoint(*stone);
    press(palettePoint);
    release(palettePoint);
    frame();
    assert(visibleLabelContaining(*game, "Stone"));
    const auto materialPoint = pointerPoint(*field);
    auto point = materialPoint;
    assert(dispatcher.inputAreaAt(point[0], point[1]) == field);
    press(point);
    assert(dispatcher.capturedArea() == field);
    point[0] += 35;
    ui.handlePointerMotion(point[0], point[1], false);
    dispatcher.pointerMotion(point[0], point[1], 0);
    release(point);
    assert(game->playing() && dispatcher.focusedArea() == field);
    point = pointerPoint(*composer);
    press(point);
    assert(!game->playing());
    release(point);
    nativeKey(ui, dispatcher, XKB_KEY_exclam, 0, '!');
    assert(composer->value().size() == std::string_view(edgeDrafts[0]).size() + 1 &&
           composer->value().find('!') != std::string::npos);
    const std::string aquarium = "/aquarium\n" + buffer.id;
    ui.execute(aquarium);
    frame();
    assert(game->playing() && visibleLabelContaining(*game, "Stone"));
    nativeKey(ui, dispatcher, XKB_KEY_m, 0, 'm');
    frame();
    press(materialPoint);
    std::array<float, 2> outside;
    Node::mapToScene(field, -30, field->height() / 2, outside[0], outside[1]);
    ui.handlePointerMotion(outside[0], outside[1], false);
    dispatcher.pointerMotion(outside[0], outside[1], 0);
    release(outside);
    frame();
    assert(visibleLabelContaining(*game, "Could not move here"));
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();

    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
    frame();
    for (const char ch : std::string_view("glassfall"))
        hostKey(ui, dispatcher, ch, 0, ch);
    frame();
    assert(visibleLabelContaining(ui.root(), "/aquarium · Aquarium Creator") &&
           !visibleLabelContaining(ui.root(), "/glassfall"));
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(game->playing() && dispatcher.focusedArea() == field &&
           visibleLabelContaining(*game, "Move"));
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    frame();

    model.settings.messageLayouts[buffer.id] = MessageLayout::Irc;
    frame();
    const std::string climb = "/fuse-climb\n" + buffer.id;
    const auto updateGame = [&] {
        model.now += .1;
        frame();
    };
    const auto fuel = [&] { return furnaceFuel(*game); };
    ui.execute(climb);
    updateGame();
    const auto fullFuel = fuel();
    assert(game->playing() && fullFuel);
    const auto containsText = [](const auto &self, const Node &node,
                                 std::string_view text) -> bool {
        if (!node.visible())
            return false;
        if (const auto *ink = dynamic_cast<const TextNode *>(&node);
            ink && ink->text().find(text) != std::string::npos)
            return true;
        return std::ranges::any_of(node.children(),
                                   [&](const auto &child) { return self(self, *child, text); });
    };
    assert(containsText(containsText, *game, "example.invalid"));
    assert(!containsText(containsText, *game, "hidden.invalid"));
    const auto draft = composer->value();
    nativeKey(ui, dispatcher, XKB_KEY_s, 0, 's');
    point = pointerPoint(*composer);
    ui.beginPointerInteraction(point[0], point[1]);
    for (bool down : {true, false})
        if (!ui.handlePointerButton(BTN_LEFT, down, point[0], point[1]))
            dispatcher.pointerButton(point[0], point[1], BTN_LEFT, down, 20, 200, false);
    assert(game->playing() && composer->value() == draft && fuel() == fullFuel);
    game->noteArrival(model.now);
    updateGame();
    using A = FurnaceArtNode;
    const auto *scrap = furnaceMeter(*game, A::ScrapCore);
    const auto *shield = furnaceMeter(*game, A::Shield);
    const auto *arrival = visibleLabelContaining(*game->controls(), "New message");
    assert(scrap && shield && arrival && !visibleLabelContaining(*game->controls(), "bolt"));
    assert(std::ranges::count(scrap->frame(), A::MeterTrack, &A::Sprite::art) == 4 &&
           std::ranges::count(scrap->frame(), A::ScrapInk, &A::Sprite::art) >= 1);
    assert(std::ranges::count(shield->frame(), A::MeterTrack, &A::Sprite::art) == 3 &&
           std::ranges::find(shield->frame(), A::ShieldInk, &A::Sprite::art) ==
               shield->frame().end());
    const auto actualInk = [&](const Label &label) {
        const auto &text = dynamic_cast<const TextNode &>(*label.children().front());
        return renderer
            .measureText(text.text(), text.fontSize(), text.font(), text.maxWidth(),
                         text.maxLines(), text.textAlign(), text.ellipsize(), false)
            .inkRight;
    };
    assert(shield->parent()->x() + shield->parent()->width() <= arrival->parent()->x() &&
           actualInk(*arrival) <= arrival->width());
    nativeKey(ui, dispatcher, XKB_KEY_f, 0, 'f');
    updateGame();
    const auto spentFuel = fuel();
    assert(spentFuel && spentFuel != fullFuel);
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    updateGame();
    assert(!game->playing());
    ui.execute(climb);
    updateGame();
    assert(game->playing() && fuel() == spentFuel);
    ui.execute("buffer:" + std::string(edgeBuffers[1]));
    updateGame();
    assert(!game->playing());
    ui.execute("buffer:" + buffer.id);
    updateGame();
    assert(game->playing() && fuel() == spentFuel);
    ui.setWindowActive(false);
    updateGame();
    updateGame();
    ui.setWindowActive(true);
    updateGame();
    assert(game->playing() && fuel() == spentFuel);
    nativeKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    updateGame();
    assert(game->playing() && fuel() == fullFuel && composer->value() == draft);
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    updateGame();
    ui.execute("message-style:bubbles");
    frame();
    assert(model.settings.messageLayouts.at(buffer.id) == MessageLayout::Bubbles);
    ui.execute(climb);
    updateGame();
    assert(game->playing() && fuel() == fullFuel);
    assert(containsText(containsText, *game, "example.invalid"));
    assert(!containsText(containsText, *game, "hidden.invalid"));
    game->pause();

    ui.execute(aquarium);
    updateGame();
    assert(game->playing() && !game->climbing() && dispatcher.focusedArea() == field);
    assert(visibleLabelContaining(*game, "Aquarium Creator") &&
           visibleLabelContaining(*game, "Move"));
    const auto selectAquarium = [&](std::string_view key, std::string_view name) {
        auto *tool = areaWithKey(*game, key);
        assert(tool && visible(*tool));
        const auto at = pointerPoint(*tool);
        press(at);
        release(at);
        updateGame();
        assert(visibleLabelContaining(*game, name));
    };
    const float tankY = field->y(), tankHeight = field->height();
    selectAquarium("blast-aquarium:Decor", "Rock");
    assert(!visible(*areaWithKey(*game, "blast-aquarium:Fire")));
    selectAquarium("blast-aquarium:Animals", "Fish");
    assert(!visible(*areaWithKey(*game, "blast-aquarium:Rock")));
    selectAquarium("blast-aquarium:Materials", "Stone");
    selectAquarium("blast-aquarium:Drain water", "Drain water");
    nativeKey(ui, dispatcher, XKB_KEY_bracketright, 0, ']');
    updateGame();
    assert(visibleLabelContaining(*game, "Erase") && field->y() == tankY &&
           field->height() == tankHeight && composer->value() == draft);
    nativeKey(ui, dispatcher, XKB_KEY_m, 0, 'm');
    updateGame();
    const auto tankPoint = pointerPoint(*field);
    press(tankPoint);
    release(tankPoint);
    updateGame();
    assert(visibleLabelContaining(*game, "Grab an animal"));

    const auto at = [&](float x, float y) {
        std::array<float, 2> point;
        Node::mapToScene(field, x * field->width(), y * field->height(), point[0], point[1]);
        return point;
    };
    const auto tapField = [&](const std::array<float, 2> &where) {
        press(where);
        release(where);
        updateGame();
    };
    selectAquarium("blast-aquarium:Pour water", "Pour water");
    const auto intake = at(.83f, .985f), outlet = at(.76f, .42f);
    for (const float y : {.85f, .96f}) {
        press(at(.60f, y));
        release(at(.96f, y));
        frame();
    }
    selectAquarium("blast-aquarium:Flow", "Place intake");
    assert(field->y() == tankY && field->height() == tankHeight);
    selectAquarium("blast-aquarium:Probe", "Probe");
    press(intake);
    frame();
    assert(visibleLabelContaining(*game, "Depth "));
    release(intake);
    press(outlet);
    frame();
    assert(visibleLabelContaining(*game, "Dry · no water"));
    release(outlet);
    selectAquarium("blast-aquarium:Pump", "Place intake");
    tapField(intake);
    assert(visibleLabelContaining(*game, "Place outlet"));
    tapField(outlet);
    assert(visibleLabelContaining(*game, "Pump running"));
    auto *power = areaWithKey(*game, "blast-aquarium:pump-power");
    assert(power && visible(*power));
    dispatcher.setFocus(power);
    nativeKey(ui, dispatcher, XKB_KEY_Return);
    updateGame();
    assert(visibleLabelContaining(*game, "Pump paused"));
    dispatcher.setFocus(field);
    nativeKey(ui, dispatcher, XKB_KEY_v, 0, 'v');
    for (int i = 0; i < 10; ++i)
        updateGame();
    nativeKey(ui, dispatcher, XKB_KEY_p, 0, 'p');
    updateGame();
    assert(visibleLabelContaining(*game, "Intake dry"));
    nativeKey(ui, dispatcher, XKB_KEY_equal, 0, '=');
    updateGame();
    assert(visibleLabelContaining(*game, "3×"));
    auto *filter = areaWithKey(*game, "blast-aquarium:pump-filter");
    assert(filter && visible(*filter));
    click(dispatcher, *filter);
    updateGame();
    assert(visibleLabelContaining(*game, "Filter dye on"));
    nativeKey(ui, dispatcher, XKB_KEY_g, 0, 'g');
    updateGame();
    assert(visibleLabelContaining(*game, "Filter dye off"));

    selectAquarium("blast-aquarium:Probe", "Probe");
    assert(!visibleLabelContaining(*game, "Depth "));
    press(outlet);
    frame();
    assert(visibleLabelContaining(*game, "Dry · no water"));
    ui.handlePointerMotion(intake[0], intake[1], false);
    dispatcher.pointerMotion(intake[0], intake[1], 0);
    frame();
    assert(visibleLabelContaining(*game, "Depth ") && visibleLabelContaining(*game, "Current "));
    release(intake);
    frame();
    assert(!visibleLabelContaining(*game, "Depth ") && !visibleLabelContaining(*game, "Current "));
    nativeKey(ui, dispatcher, XKB_KEY_Left);
    assert(ui.handleKey({.sym = XKB_KEY_space, .utf32 = ' ', .pressed = true}));
    frame();
    assert(visibleLabelContaining(*game, "Depth "));
    dispatcher.setFocus(power);
    frame();
    assert(!visibleLabelContaining(*game, "Depth "));
    if (!ui.handleKey({.sym = XKB_KEY_space, .utf32 = ' ', .pressed = false}))
        dispatcher.keyEvent(XKB_KEY_space, ' ', 0, false);
    dispatcher.setFocus(field);
    assert(!visibleLabelContaining(*game, "Depth "));

    selectAquarium("blast-aquarium:Air stone", "Air stone");
    tapField(intake);
    tapField(intake);
    pointerButton(dispatcher, intake, BTN_RIGHT, true);
    pointerButton(dispatcher, intake, BTN_RIGHT, false);
    selectAquarium("blast-aquarium:Dye", "Dye");
    tapField(intake);
    pointerButton(dispatcher, intake, BTN_RIGHT, true);
    pointerButton(dispatcher, intake, BTN_RIGHT, false);
    selectAquarium("blast-aquarium:Probe", "Probe");
    press(intake);
    frame();
    assert(visibleLabelContaining(*game, "Depth "));
    release(intake);
    selectAquarium("blast-aquarium:Pump", "Intake dry");
    auto *unlink = areaWithKey(*game, "blast-aquarium:pump-unlink");
    assert(unlink && visible(*unlink));
    click(dispatcher, *unlink);
    updateGame();
    assert(visibleLabelContaining(*game, "Place intake"));
    auto *freeze = areaWithKey(*game, "blast-aquarium:freeze");
    auto *step = areaWithKey(*game, "blast-aquarium:step");
    assert(freeze && step && visible(*freeze) && visible(*step) && !step->enabled());
    click(dispatcher, *freeze);
    updateGame();
    assert(visibleLabelContaining(*game, "Resume") && step->enabled());
    const auto fish = at(.82f, .8f);
    selectAquarium("blast-aquarium:Materials", "Pour water");
    tapField(fish);
    selectAquarium("blast-aquarium:Animals", "Fish");
    tapField(fish);
    selectAquarium("blast-aquarium:Flow", "Place intake");
    selectAquarium("blast-aquarium:Probe", "Probe");
    press(fish);
    frame();
    assert(visibleLabelContaining(*game, "Depth ") &&
           visibleLabelContaining(*game, "Hunger 45% · Growth 1.00×"));
    for (int i = 0; i < 10; ++i)
        updateGame();
    assert(visibleLabelContaining(*game, "Hunger 45% · Growth 1.00×"));
    release(fish);
    frame();
    assert(!visibleLabelContaining(*game, "Hunger "));
    click(dispatcher, *step);
    updateGame();
    nativeKey(ui, dispatcher, XKB_KEY_period, 0, '.');
    updateGame();
    press(fish);
    frame();
    assert(visibleLabelContaining(*game, "Hunger 46% · Growth 1.00×"));
    release(fish);
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    updateGame();
    assert(!game->playing() && composer->value() == draft);
    ui.execute("/glassfall\n" + buffer.id);
    updateGame();
    assert(game->playing() && visibleLabelContaining(*game, "Resume") && step->enabled());
    press(fish);
    frame();
    assert(visibleLabelContaining(*game, "Hunger 46% · Growth 1.00×"));
    release(fish);
    click(dispatcher, *freeze);
    updateGame();
    assert(visibleLabelContaining(*game, "Freeze") && !step->enabled());
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    updateGame();
    assert(!game->playing() && composer->value() == draft);
    ui.execute("/breakout\n" + buffer.id);
    updateGame();
    assert(game->actionGame() && !game->climbing());
    const auto composerHidden = [&] {
        for (const Node *node = composer; node; node = node->parent())
            if (node->opacity() == 0)
                return true;
        return false;
    };
    assert(composerHidden());
    const auto breakoutFieldY = field->y(), breakoutFieldHeight = field->height();
    nativeKey(ui, dispatcher, XKB_KEY_3, 0, '3');
    nativeKey(ui, dispatcher, XKB_KEY_space, 0, ' ');
    updateGame();
    assert(visibleLabelContaining(*game->controls(), "in play") && field->y() == breakoutFieldY &&
           field->height() == breakoutFieldHeight);
    for (const float density : {1.25f, 2.f, 1.f}) {
        renderer.setDensity(density);
        frame();
        assert(game->actionGame() && visibleLabelContaining(*game->controls(), "in play") &&
               field->height() == breakoutFieldHeight);
    }
    const auto beforeHinting = game->started();
    renderer.setDensity(1.25f, true);
    updateGame();
    assert(game->actionGame() && game->started() > beforeHinting &&
           dispatcher.focusedArea() == field &&
           !visibleLabelContaining(*game->controls(), "in play"));
    const auto started = game->started();
    model.settings.messageScale = 1.4f;
    theme.update(model);
    updateGame();
    assert(game->actionGame() && game->started() > started && dispatcher.focusedArea() == field &&
           std::abs(field->height() * 1.4f - game->height()) < .01f);
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    updateGame();
    assert(!game->playing() && !composerHidden() && composer->value() == draft);

    const auto beforeJumpActions = model.actions.size();
    const auto noJumpNetworkActions = [&] {
        assert(std::none_of(model.actions.begin() + beforeJumpActions, model.actions.end(),
                            [](const Action &action) {
                                return action.type == "send" || action.type == "react" ||
                                       action.type == "command" || action.type == "upload";
                            }));
    };
    ui.execute("/fuse-jump\n" + buffer.id);
    updateGame();
    assert(game->playing() && game->actionGame() && dispatcher.focusedArea() == field &&
           composerHidden() && visibleLabelContaining(*game, "Bounce up the conversation") &&
           visibleLabelContaining(*game, "Spring 2/2"));
    nativeKey(ui, dispatcher, XKB_KEY_Right);
    nativeKey(ui, dispatcher, XKB_KEY_space, 0, ' ');
    nativeKey(ui, dispatcher, XKB_KEY_e, 0, 'e');
    updateGame();
    assert(game->playing() && dispatcher.focusedArea() == field && composer->value() == draft &&
           visibleLabelContaining(*game, "Spring 0/2"));
    noJumpNetworkActions();
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    updateGame();
    assert(!game->playing() && !composerHidden() && composer->value() == draft);
    noJumpNetworkActions();

    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
    frame();
    for (const char ch : std::string_view("fuse-jump"))
        hostKey(ui, dispatcher, ch, 0, ch);
    frame();
    assert(visibleLabelContaining(ui.root(), "/fuse-jump"));
    hostKey(ui, dispatcher, XKB_KEY_Return);
    updateGame();
    assert(game->playing() && dispatcher.focusedArea() == field && composerHidden());
    nativeKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    updateGame();
    assert(visibleLabelContaining(*game, "Spring 2/2"));
    nativeKey(ui, dispatcher, XKB_KEY_Escape);
    updateGame();
    assert(!game->playing() && !composerHidden() && composer->value() == draft);
    noJumpNetworkActions();

    FurnaceSessions compactSessions;
    FurnaceSurface compact([](bool) {});
    constexpr FurnaceScale aquariumZoom{2.f, 1.25f};
    constexpr float narrowWidth = 180, fieldHeight = 175;
    const auto header = FurnaceSurface::barHeight(narrowWidth * aquariumZoom.ui,
                                                  FurnaceGame::Aquarium, aquariumZoom.ui);
    compact.setSize(narrowWidth * aquariumZoom.ui, fieldHeight * aquariumZoom.chat + header);
    FurnaceSnapshot narrowScene;
    narrowScene.scale = aquariumZoom;
    narrowScene.width = compact.width();
    narrowScene.height = fieldHeight * aquariumZoom.chat;
    assert(narrowScene.playable());
    compact.open(compactSessions, model, buffer, FurnaceGame::Aquarium, std::move(narrowScene));
    compact.layout(renderer);
    auto *tool = visibleLabelContaining(compact, "Pour");
    auto *back = visibleLabelContaining(compact, "Back");
    assert(tool && back && !visibleLabelContaining(compact, "Aquarium Creator"));
    float toolX, toolY, backX, backY;
    Node::absolutePosition(tool, toolX, toolY);
    Node::absolutePosition(back, backX, backY);
    const auto ink = renderer.measureText(tool->text(), tool->fontSize(), tool->font(), 0, 1,
                                          tool->textAlign(), tool->ellipsize(), false);
    assert(tool->fontSize() == 11 * aquariumZoom.ui && tool->width() >= ink.width &&
           toolX + tool->width() <= backX && backX + back->width() <= compact.width());
    InputDispatcher compactInput;
    compactInput.setSceneRoot(&compact);
    auto *tankField = compact.inputArea();
    assert(tankField->y() == header && tankField->height() == fieldHeight);
    std::array<float, 2> atWater{};
    Node::mapToScene(tankField, tankField->width() * .74f, fieldHeight * .85f, atWater[0],
                     atWater[1]);
    compactInput.pointerMotion(atWater[0], atWater[1], 0);
    pointerButton(compactInput, atWater, BTN_LEFT, true);
    pointerButton(compactInput, atWater, BTN_LEFT, false);
    click(compactInput, *areaWithKey(compact, "blast-aquarium:Flow"));
    compact.layout(renderer);
    click(compactInput, *areaWithKey(compact, "blast-aquarium:Probe"));
    compact.layout(renderer);
    compactInput.pointerMotion(atWater[0], atWater[1], 0);
    pointerButton(compactInput, atWater, BTN_LEFT, true);
    compact.layout(renderer);
    assert(visibleLabelContaining(compact, "Depth "));
    pointerButton(compactInput, atWater, BTN_LEFT, false);
    click(compactInput, *areaWithKey(compact, "blast-aquarium:Materials"));
    compact.layout(renderer);
    auto *next = areaWithKey(compact, "blast-aquarium:next-tools");
    auto *nextSand = areaWithKey(compact, "blast-aquarium:Sand");
    assert(next && nextSand && visible(*next) && !visible(*nextSand));
    click(compactInput, *next);
    compact.layout(renderer);
    assert(visible(*nextSand));
    const auto *move = areaWithKey(compact, "blast-aquarium:Move");
    assert(move && visible(*move) &&
           move->parent()->x() + move->parent()->width() <= compact.width());
    auto *flow = areaWithKey(compact, "blast-aquarium:Flow");
    auto *flowPage = areaWithKey(compact, "blast-aquarium:flow-page");
    assert(flow && flowPage && visible(*flow) &&
           flow->parent()->x() + flow->parent()->width() <= move->parent()->x());
    click(compactInput, *flow);
    compact.layout(renderer);
    auto *dye = areaWithKey(compact, "blast-aquarium:Dye");
    auto *rate = areaWithKey(compact, "blast-aquarium:pump-rate");
    assert(dye && rate && visible(*dye) && !visible(*rate) && visible(*flowPage));
    assert(dye->parent()->x() + dye->parent()->width() <= flowPage->parent()->x());
    click(compactInput, *flowPage);
    compact.layout(renderer);
    assert(!visible(*dye) && visible(*rate) && visible(*move));
    auto *compactFilter = areaWithKey(compact, "blast-aquarium:pump-filter");
    auto *compactFreeze = areaWithKey(compact, "blast-aquarium:freeze");
    auto *compactStep = areaWithKey(compact, "blast-aquarium:step");
    assert(compactFilter && compactFreeze && compactStep && visible(*compactFilter) &&
           visible(*compactFreeze) && visible(*compactStep));
    assert(compactFilter->parent()->x() + compactFilter->parent()->width() <=
               flowPage->parent()->x() &&
           compactFreeze->parent()->x() + compactFreeze->parent()->width() <=
               compactStep->parent()->x());
    click(compactInput, *compactFreeze);
    compact.layout(renderer);
    assert(compactStep->enabled());
    for (const auto name : {"Resume", "Step"}) {
        const auto *label = visibleLabelContaining(compact, name);
        assert(label);
        const auto text = renderer.measureText(name, label->fontSize(), label->font(), 0, 1,
                                               label->textAlign(), label->ellipsize(), false);
        assert(label->width() >= text.width);
    }
    click(compactInput, *rate);
    compact.layout(renderer);
    const auto *rateLabel = visibleLabelContaining(compact, "3×");
    assert(rateLabel &&
           renderer.measureText(rateLabel->text(), rateLabel->fontSize(), rateLabel->font(), 0, 1,
                                rateLabel->textAlign(), rateLabel->ellipsize(), false)
                   .width <= rateLabel->width());
    compactInput.setSceneRoot(nullptr);

    FurnaceSnapshot narrowFuse;
    narrowFuse.width = narrowWidth;
    narrowFuse.height = fieldHeight;
    compact.setSize(narrowWidth, fieldHeight);
    compact.open(compactSessions, model, buffer, FurnaceGame::FuseClimb, std::move(narrowFuse));
    compact.noteArrival(model.now);
    compact.layout(renderer);
    const auto *miniShield = furnaceMeter(compact, A::Shield);
    const auto *miniBadge = areaWithKey(*compact.controls(), "blast-furnace:arrival");
    const auto *reset = visibleLabelContaining(compact, "Reset");
    const auto miniFuel = furnaceFuel(compact);
    assert(miniShield && miniBadge && reset && miniFuel && fullFuel &&
           std::abs(*miniFuel - *fullFuel) < .001f);
    float resetX, resetY;
    Node::absolutePosition(reset, resetX, resetY);
    assert(miniShield->parent()->x() + miniShield->parent()->width() <= miniBadge->x() &&
           miniBadge->x() + miniBadge->width() <= resetX);

    dispatcher.setSceneRoot(nullptr);
}

void runUiIntegrationCheck() {
    codecs::installImageDecoder();
    commandShortcutCheck();
    unicodeChordCheck();
    wordPredictionBindingsCheck();
    cycleSpellingBindingsCheck();
    nextActivityNativeCheck();
    conversationHistoryNativeCheck();
    conversationFinderOrderNativeCheck();
    conversationHistorySelectionCheck(false);
    conversationHistorySelectionCheck(true);
    conversationHistoryOwnershipCheck();
    conversationHistoryMissingBindingsCheck();
    minimumWindowHeightCheck();
    sidebarConversationFilterCheck();
    sidebarScrollCueCheck();
    sidebarArchiveControlsCheck();
    sidebarActivityPinsCheck();
    sidebarPreferencesCheck();
    peopleFriendOrderingCheck();
    channelOperatorSourceCheck();
    channelToolsAuthorityCheck();
    channelDirectoryFilterCheck();
    activityReorderAvySourceIdentityCheck();
    messagingSourceControlsCheck();
    pinnedCurrentSendCheck();
    sidebarAvatarCheck();
    statusIdentityCheck();
    initialHistoryConsumerCheck();
    statusDetailsCheck();
    statusActionsCheck();
    onboardingWorkspaceCheck();
    topbarReadAllCheck();
    serverLogConsumerCheck();
    queuedServerLogPaletteCheck();
    sojuDisplayNameConsumerCheck();
    sojuFoldConsumerCheck();
    titlebarGeometryCheck();
    staleUploadHostMenuCheck();
    nativePanelResizeCheck();
    shellMotionCheck();
    halfPageChatKeysCheck();
    messageAutoscrollCheck();
    retainedBufferStateCheck(true, blast::SidebarMode::Expanded);
    retainedBufferStateCheck(false, blast::SidebarMode::Compact);
    retainedBufferStateCheck(true, blast::SidebarMode::Hidden);
    selectedServerAvyCheck();
    tightSearchFocusCheck();
    ordinaryTypingFocusCheck();
    typingOverflowFocusCheck();
    animatedHistoryFooterCheck();
    channelTopicCheck();
    queuedBufferMergeCheck(false);
    queuedBufferMergeCheck(true);
    heldMemberIdentityCheck();
    for (const bool rename : {false, true}) {
        queuedPaneCommandCheck(rename);
        queuedMemberInsertCheck(rename, false);
        queuedMemberInsertCheck(rename, true);
    }
    pendingShutdownFlushCheck();
    transcriptActionFocusCheck(false);
    minimumPendingPasteBoundsCheck();
    messageReactionPickerCheck();
    messageReplyCheck();
    alphaForegroundCheck();
    deferredSettingsTouchGeometryCheck();
    pendingComposerWidthGeometryCheck();
}

void runChatSummaryUiCheck() {
    using namespace blast;
    using namespace std::chrono_literals;
    codecs::installImageDecoder();
    auto model = edgeModel();
    auto &source = model.buffers.at(edgeBuffers[0]);
    auto &empty = model.buffers.at(edgeBuffers[1]);
    empty.kind = "channel";
    empty.target = "#empty";
    const auto add = [](Buffer &buffer, std::string text) -> Message & {
        auto &row = buffer.messages.emplace_back();
        row.id = std::to_string(++buffer.messagesRevision);
        row.nick = "Peer";
        row.text = std::move(text);
        return row;
    };
    add(source, "loaded-row-must-not-send");
    const auto draft = source.draft;

    struct SummaryClipboard final : TextClipboard {
        std::optional<std::string> value;
        std::optional<std::string> clipboardText() override { return value; }
        void setClipboardText(std::string text) override { value = std::move(text); }
    } clipboard;
    auto *previousClipboard = Input::textClipboard();
    Input::setTextClipboard(&clipboard);
    Theme theme;
    theme.update(model);
    InputDispatcher dispatcher;
    PangoRenderer renderer;
    MenuHost menu;
    Ui ui(model, clipboard);
    ui.root().setPopupContext(&menu);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1600, 1000, 1);
        ui.root().layout(renderer);
    };
    frame();
    auto *composer = inputWithText(ui.root(), draft);
    assert(composer && visible(*composer));
    auto *summary = headerTool(*composer, "Summarize recent messages");
    assert(summary && !visible(*summary));
    click(dispatcher, *headerTool(*composer, "More conversation actions"));
    menu.select("Set up chat summaries…");
    frame();
    auto *dialog = visibleNode<Dialogs>(ui.root());
    assert(dialog && dialog->settingsOpen());
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();

    constexpr auto agent = R"ACP(
read_id() {
    IFS= read -r message || exit 1
    id=${message#*\"id\":}
    id=${id%%[,\}]*}
    case "$id" in ''|*[!0-9]*) exit 1;; esac
}
read_id
printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":1,"agentCapabilities":{}}}\n' "$id"
read_id
printf '{"jsonrpc":"2.0","id":%s,"result":{"sessionId":"fixture","models":{"currentModelId":"fixture-default","availableModels":[{"modelId":"fixture-default","name":"Default fixture"},{"modelId":"fixture-other","name":"Other fixture"}]}}}\n' "$id"
read_id
case "$message" in
    *session/set_model*fixture-other*) printf '{"jsonrpc":"2.0","id":%s,"result":{}}\n' "$id"; read_id;;
esac
case "$message" in *must-not-send*|*04first-eligible*) exit 1;; esac
case "$message" in *first-eligible*last-eligible*) ;; *) exit 1;; esac
case "$message" in
    *telescope-calibration*|*cancel-probe*)
        : > prompted
        while [ ! -f release ]; do sleep 0.01; done
        text='## Telescope\n\n- Calibrate the mirror.'
        ;;
    *large-case*)
        text='## Long discussion\n\n'
        i=0
        while [ "$i" -lt 96 ]; do
            text="$text"'- **Antti** measured the bracket while _Obsoleszenz_ checked the tools.\n'
            i=$((i + 1))
        done
        text="$text"'- Long discussion ended.'
        ;;
    *) text='## Switch mounting\n\n**Antti** tried `SolidCraft`. _Obsoleszenz_ stayed with FreeCAD.\n\n- First &amp; final note\n- <b>literal</b> [reference](https://example.test/)';;
esac
printf '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"fixture","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"%s"}}}}\n' "$text"
printf '{"jsonrpc":"2.0","id":%s,"result":{"stopReason":"end_turn"}}\n' "$id"
)ACP";
    auto *quoted = g_shell_quote(agent);
    model.settings.chatSummary.command = BLASTIRC_TEST_SHELL " -c ";
    model.settings.chatSummary.command += quoted;
    g_free(quoted);
    auto *path = g_dir_make_tmp("blastirc-summary-ui-XXXXXX", nullptr);
    assert(path);
    const std::filesystem::path work(path);
    g_free(path);
    model.settings.chatSummary.workDirectory = work.string();
    frame();
    assert(visible(*summary));
    model.actions.clear();
    click(dispatcher, *summary, BTN_RIGHT);
    assert(menu.open && menu.request.pointerContextMenu && !dialog->active());
    const auto selected =
        std::ranges::find(menu.request.menu, "2000 messages", &ContextMenuEntry::label);
    assert(selected != menu.request.menu.end() && selected->radio && selected->toggleState == 1);
    menu.select("25 messages");
    frame();
    assert(model.settings.chatSummary.messageCount == 25 && !dialog->active());
    assert(std::ranges::any_of(model.actions,
                               [](const Action &action) { return action.type == "save"; }));
    click(dispatcher, *summary, BTN_RIGHT);
    menu.select("Custom…");
    frame();
    auto *focus = dispatcher.focusedArea();
    auto *count = focus ? dynamic_cast<Input *>(focus->textInputClient()) : nullptr;
    assert(dialog->settingsOpen() && count && count->value() == "25");
    count->selectAll();
    assert(count->insertText("2") && model.settings.chatSummary.messageCount == 2);

    const auto waitFor = [&](auto ready) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!ready()) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(2ms);
            ui.update(1600, 1000, 1);
        }
        ui.root().layout(renderer);
    };
    const auto buttonIn = [&](Node &parent, std::string_view caption) {
        auto *label = visibleLabelContaining(parent, caption);
        auto *button = label && label->text() == caption ? dynamic_cast<Button *>(label->parent())
                                                       : nullptr;
        assert(button && button->enabled());
        return button->inputArea();
    };

    click(dispatcher, *buttonIn(*dialog, "Test agent"));
    waitFor([&] { return visibleLabelContaining(*dialog, "Discovered models"); });
    auto *modelLabel = visibleLabelContaining(*dialog, "Discovered models");
    Select *models = nullptr;
    for (const auto &child : modelLabel->parent()->children())
        if (auto *choice = dynamic_cast<Select *>(child.get()))
            models = choice;
    assert(models && models->selectedText() == "Agent default");
    models->setSelectedIndex(2);
    assert(model.settings.chatSummary.model == "fixture-other");
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();

    const auto openTopic = [&] {
        click(dispatcher, *summary, BTN_RIGHT);
        menu.select("Summarize a topic…");
        frame();
        auto *field = areaWithKey(*dialog, "blastirc.chat-summary.topic");
        assert(field && dispatcher.focusedArea() == field);
        return dynamic_cast<Input *>(field->textInputClient());
    };
    model.actions.clear();
    auto *topic = openTopic();
    assert(topic && topic->insertText("   "));
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(visibleLabelContaining(*dialog, "Enter a topic to summarize."));
    assert(model.actions.empty() && !dialog->chatSummaryOpen());
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(model.actions.empty() && !dialog->active());

    const auto hasAction = [&](std::string_view kind) {
        return std::ranges::find(model.actions, kind, &Action::type) != model.actions.end();
    };
    const auto supplyHistory = [&](const Buffer &buffer, std::vector<ChatSummaryMessage> rows,
                                   std::string_view count = "2") {
        const auto action = std::ranges::find(model.actions, "chat-summary-history", &Action::type);
        assert(action != model.actions.end() && action->buffer == buffer.id && action->text == count);
        model.chatSummaryHistory = ChatSummaryHistory{action->requestId, std::move(rows), {}};
        model.actions.erase(action);
    };
    const auto applySaved = [&](std::string_view markdown, bool opens) {
        const auto action = std::ranges::find(model.actions, "save-chat-summary", &Action::type);
        assert(action != model.actions.end() && action->buffer == source.id &&
               action->text == markdown && !action->extra.empty());
        auto &archive = model.buffers[ChatSummariesBufferId];
        archive.id = ChatSummariesBufferId;
        archive.kind = "summary";
        archive.title = archive.target = "Chat Summaries";
        auto &row = archive.messages.emplace_back();
        row.id = std::to_string(archive.messages.size());
        row.sourceTarget = action->extra;
        row.sourceBuffer = action->buffer;
        row.text = std::move(action->text);
        model.actions.erase(action);
        const auto open = std::ranges::find(model.actions, "show-chat-summaries", &Action::type);
        assert((open != model.actions.end()) == (opens && model.activeBuffer != archive.id));
        if (open != model.actions.end()) {
            model.activeBuffer = archive.id;
            model.actions.erase(open);
        }
        frame();
    };
    const auto verifyResult = [&](std::string_view heading, std::string_view text,
                                  std::string_view markdown) {
        assert(model.activeBuffer == ChatSummariesBufferId && !dialog->active());
        auto *label = visibleLabelContaining(ui.root(), heading);
        assert(label && label->width() > 0 && label->height() > 0);
        PangoAttrList *styles = nullptr;
        char *painted = nullptr;
        assert(pango_parse_markup(label->text().c_str(), -1, 0, &styles, &painted, nullptr, nullptr));
        assert(painted == text);
        auto *attributes = pango_attr_list_get_iterator(styles);
        const auto *weight = pango_attr_iterator_get(attributes, PANGO_ATTR_WEIGHT);
        assert(weight && reinterpret_cast<const PangoAttrInt *>(weight)->value == PANGO_WEIGHT_BOLD);
        pango_attr_iterator_destroy(attributes);
        pango_attr_list_unref(styles);
        g_free(painted);
        click(dispatcher, *buttonIn(ui.root(), "Copy Markdown"));
        assert(clipboard.value == markdown);
        assert(!visible(*composer) && composer->value() == draft);
        assert(!hasAction("send") && !hasAction("command"));
    };
    const auto rows = [] {
        return std::vector<ChatSummaryMessage>{{"Peer", "first-eligible"},
                                               {"Peer", "last-eligible", true}};
    };

    topic = openTopic();
    assert(topic && topic->value().empty() && topic->insertText("telescope-calibration"));
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(dialog->chatSummaryOpen() && visibleLabelContaining(*dialog, "Focus: telescope-calibration"));
    assert(visibleLabelContaining(*dialog, "Loading saved messages"));
    assert(!visibleNode<Input>(*dialog));
    click(dispatcher, *buttonIn(*dialog, "Close"));
    frame();
    assert(!dialog->active() && ui.chatSummaryRunning());
    supplyHistory(source, rows());
    waitFor([&] { return std::filesystem::exists(work / "prompted"); });
    click(dispatcher, *summary);
    frame();
    assert(dialog->chatSummaryOpen() && visibleLabelContaining(*dialog, "2 messages"));
    assert(!hasAction("chat-summary-history"));
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    frame();
    assert(!dialog->active() && ui.chatSummaryRunning());
    std::ofstream(work / "release").close();
    waitFor([&] { return hasAction("save-chat-summary"); });
    constexpr auto focused = "## Telescope\n\n- Calibrate the mirror.";
    applySaved(focused, false);
    assert(model.activeBuffer == source.id && !dialog->active());

    ui.execute("switch-buffer");
    frame();
    auto *picker = dynamic_cast<Input *>(dispatcher.focusedArea()->textInputClient());
    assert(picker && picker->insertText("Chat Summaries"));
    frame();
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    verifyResult("Telescope", "Telescope\n\n• Calibrate the mirror.", focused);

    ui.execute("buffer:" + source.id);
    frame();
    click(dispatcher, *summary);
    frame();
    assert(dialog->chatSummaryOpen() && !visibleLabelContaining(*dialog, "Focus:"));
    supplyHistory(source, rows());
    waitFor([&] { return hasAction("save-chat-summary"); });
    constexpr auto general =
        "## Switch mounting\n\n**Antti** tried `SolidCraft`. _Obsoleszenz_ stayed with FreeCAD."
        "\n\n- First &amp; final note\n- <b>literal</b> [reference](https://example.test/)";
    applySaved(general, true);
    verifyResult("Switch mounting",
                 "Switch mounting\n\nAntti tried SolidCraft. Obsoleszenz stayed with FreeCAD."
                 "\n\n• First & final note\n• <b>literal</b> reference", general);
    click(dispatcher, *buttonIn(ui.root(), "Older"));
    frame();
    verifyResult("Telescope", "Telescope\n\n• Calibrate the mirror.", focused);
    click(dispatcher, *buttonIn(ui.root(), "Copy text"));
    assert(clipboard.value == "Telescope\n\n• Calibrate the mirror.");
    click(dispatcher, *buttonIn(ui.root(), "Newer"));
    frame();
    assert(visibleLabelContaining(ui.root(), "Switch mounting"));

    ui.execute("buffer:" + source.id);
    frame();
    std::filesystem::remove(work / "prompted");
    std::filesystem::remove(work / "release");
    topic = openTopic();
    assert(topic && topic->insertText("cancel-probe"));
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    supplyHistory(source, rows());
    waitFor([&] { return std::filesystem::exists(work / "prompted"); });
    click(dispatcher, *buttonIn(*dialog, "Cancel"));
    frame();
    assert(!dialog->active() && !ui.chatSummaryRunning());
    std::ofstream(work / "release").close();
    model.settings.chatSummary.messageCount = 500;
    waitFor([&] {
        if (!hasAction("chat-summary-history"))
            ui.execute("buffer-command:" + source.id + "\nsummarize-topic:large-case");
        return hasAction("chat-summary-history");
    });
    auto largeRows = rows();
    largeRows.insert(largeRows.begin() + 1, 498, ChatSummaryMessage{"Peer", "A test contribution."});
    supplyHistory(source, std::move(largeRows), "500");
    frame();
    assert(visibleLabelContaining(*dialog, "500 messages") || !dialog->active());
    waitFor([&] { return hasAction("save-chat-summary"); });
    std::string large = "## Long discussion\n\n";
    for (int i = 0; i < 96; ++i)
        large += "- **Antti** measured the bracket while _Obsoleszenz_ checked the tools.\n";
    large += "- Long discussion ended.";
    renderer.largestCaretRequest = 0;
    applySaved(large, true);
    assert(visibleLabelContaining(ui.root(), "Long discussion ended."));
    assert(renderer.largestCaretRequest < 512);
    click(dispatcher, *buttonIn(ui.root(), "Copy Markdown"));
    assert(clipboard.value == large);
    model.settings.chatSummary.messageCount = 2;

    ui.execute("buffer:" + empty.id);
    frame();
    auto *emptyComposer = inputWithText(ui.root(), empty.draft);
    assert(emptyComposer && visible(*emptyComposer));
    click(dispatcher, *headerTool(*emptyComposer, "More conversation actions"));
    menu.select("Summarize recent messages");
    frame();
    assert(dialog->chatSummaryOpen());
    supplyHistory(empty, {});
    frame();
    assert(inputWithText(*dialog, "No eligible retained messages to summarize."));
    std::filesystem::remove_all(work);
    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
    Input::setTextClipboard(previousClipboard);
}

namespace blast {
struct DoomNativeTestAccess {
    static const games::BreachScene &scene(const DoomDock &dock) { return dock.game_.scene(); }
    static const Label &tag(const DoomDock &dock, unsigned i) { return *dock.tags_[i]; }
};
} // namespace blast

void runDoomUiCheck() {
    using namespace blast;
    using Access = DoomNativeTestAccess;
    codecs::installImageDecoder();
    auto model = edgeModel();
    auto &channel = model.buffers.at(edgeBuffers[0]);
    channel.kind = "channel";
    channel.target = "#first";
    channel.joined = true;
    const auto row = [](Buffer &b, std::string nick, bool live = true) -> Message & {
        auto &m = b.messages.emplace_back();
        m.id = "doom-row-" + std::to_string(++b.messagesRevision);
        m.nick = std::move(nick);
        m.liveChat = live;
        m.timestamp = 1000 + b.messagesRevision;
        m.text = "Chat stays readable";
        return m;
    };
    row(channel, "OldAuthor");
    for (int i = 0; i < 96; ++i)
        row(channel, "Server", false);
    assert(doomNicknames(model, channel).front().empty());

    row(channel, "mira{");
    row(channel, "Nova");
    row(channel, "Mira[");
    row(channel, "ME");
    row(channel, "Playback", false).history = true;
    row(channel, "Present").presence = true;
    row(channel, "Notice", false);
    row(channel, "OwnOldName").own = true;
    const auto names = doomNicknames(model, channel);
    assert(names[0] == "Mira[" && names[1] == "Nova" && names[2].empty());

    auto &query = model.buffers.at(edgeBuffers[1]);
    query.target = "Quill";
    auto &restored = row(query, "Quill", false);
    restored.history = true;
    restored.previewOrigin = PreviewOrigin::Chat;
    auto &empty = model.buffers.at(edgeBuffers[2]);
    empty.kind = "channel";
    empty.target = "#quiet";
    empty.joined = true;
    empty.draft.clear();
    auto &server = model.buffers.at(edgeBuffers[3]);
    server.kind = "server";
    server.target = "*server*";
    assert(doomNicknames(model, query).front() == "Quill" && !doomBufferEligible(server));

    model.settings.typingSend = true;
    model.networks.at("test").caps.insert("message-tags");
    Theme theme;
    theme.update(model);
    Clipboard clipboard;
    PangoRenderer renderer;
    renderer.setDensity(1.25f, true);
    InputDispatcher dispatcher;
    Ui ui(model, clipboard);
    dispatcher.setSceneRoot(&ui.root());
    ui.setInputDispatcher(dispatcher);
    ui.setWindowActive(true);
    const auto frame = [&] {
        ui.update(1200, 800, renderer.renderScale());
        ui.root().layout(renderer);
    };
    ui.setWindowActions({.synchronizeLayout = [&] {
        frame();
        return true;
    }});
    frame();
    auto *composer = inputWithText(ui.root(), edgeDrafts[0]);
    assert(composer);
    auto *pane = paneFor(*composer);
    auto *transcript = visibleNode<TranscriptView>(*pane);
    assert(transcript);
    const float historyHeight = transcript->height();
    const auto composerPosition = pointerPoint(*composer);
    const auto type = [&](std::string_view text) {
        for (const unsigned char ch : text) {
            hostKey(ui, dispatcher, ch, 0, ch);
            frame();
        }
    };
    const auto switchTo = [&](std::string_view id) {
        ui.execute("buffer:" + std::string(id));
        frame();
    };
    const auto tick = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            model.now += 1. / 60;
            frame();
        }
    };

    hostKey(ui, dispatcher, XKB_KEY_x, KeyMod::Alt);
    type("doom");
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    auto *dock = visibleNode<DoomDock>(*pane);
    assert(dock && dispatcher.focusedArea() == dock->field());
    assertGameButtons(ui, *dock, dispatcher, renderer);
    assert(transcript->height() < historyHeight && pointerPoint(*composer) == composerPosition &&
           composer->value() == edgeDrafts[0]);
    const auto &mira = Access::tag(*dock, 0);
    assert(mira.text() == "Mira[" && mira.visible() && mira.width() > 0 &&
           mira.font().family.starts_with("Blast Cabinet,"));
    assert(mira.x() >= 0 && mira.x() + mira.width() <= dock->width());
    assert(Access::tag(*dock, 1).text() == "Nova");
    const auto &s = Access::scene(*dock);
    tick(2);
    const auto takeKey = [&](std::uint32_t sym, std::uint32_t key, bool pressed, bool repeat = false) {
        assert(ui.handleKey({.sym = sym, .pressed = pressed}, key, repeat));
    };
    takeKey(XKB_KEY_space, KEY_SPACE, true);
    tick(1);
    takeKey(XKB_KEY_space, KEY_SPACE, true, true);
    takeKey(XKB_KEY_space, KEY_SPACE, false);
    assert(s.ammo == 23 && s.enemies[0].health == 1);

    takeKey(XKB_KEY_w, KEY_W, true);
    takeKey(XKB_KEY_Up, KEY_UP, true);
    takeKey(XKB_KEY_w, KEY_W, false);
    const float beforeMove = s.x;
    tick(8);
    assert(s.x > beforeMove);
    hostKey(ui, dispatcher, XKB_KEY_Escape);
    tick(2);
    assert(dispatcher.focusedArea() == composer->inputArea());
    const auto frozen = std::array{s.x, s.y, s.elapsed};
    type("x");
    tick(20);
    assert((frozen == std::array{s.x, s.y, s.elapsed}) &&
           composer->value() == std::string(edgeDrafts[0]) + "x");
    takeKey(XKB_KEY_Up, KEY_UP, false);

    switchTo(query.id);
    assert(!visible(*dock));
    ui.execute("/doom\n" + channel.id);
    frame();
    assert(!visibleNode<DoomDock>(ui.root()));
    ui.execute("/doom");
    frame();
    auto *queryDock = visibleNode<DoomDock>(ui.root());
    assert(queryDock && queryDock != dock && Access::tag(*queryDock, 0).text() == "Quill");
    assert(Access::tag(*queryDock, 1).text() != "Nova");
    switchTo(channel.id);
    tick(5);
    assert(visible(*dock) && (frozen == std::array{s.x, s.y, s.elapsed}));

    switchTo(empty.id);
    model.actions.clear();
    type("/doom");
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    auto *emptyDock = visibleNode<DoomDock>(ui.root());
    assert(emptyDock && emptyDock != dock && dispatcher.focusedArea() == emptyDock->field());
    assert(Access::tag(*emptyDock, 0).visible() && Access::tag(*emptyDock, 0).text() != "Mira[");
    assert(Access::tag(*emptyDock, 0).text() != "Quill" &&
           visibleLabelContaining(*emptyDock, "No recent chat authors"));
    assert(std::ranges::none_of(model.actions, [](const Action &action) {
        return action.type == "send" || action.type == "command" || action.type == "typing";
    }));
    tick(8);
    ui.setWindowActive(false);
    const auto elapsed = Access::scene(*emptyDock).elapsed;
    tick(8);
    ui.setWindowActive(true);
    tick(8);
    assert(Access::scene(*emptyDock).elapsed == elapsed);
    hostKey(ui, dispatcher, XKB_KEY_r, 0, 'r');
    tick(2);
    assert(Access::scene(*emptyDock).elapsed < elapsed && Access::scene(*emptyDock).health == 100);
    auto prefix = std::string(emptyDock->field()->tabFocusKey());
    prefix.resize(prefix.size() - std::string_view("field").size());
    auto *close = areaWithKey(*emptyDock, prefix + "close");
    assert(close);
    dispatcher.setFocus(close);
    hostKey(ui, dispatcher, XKB_KEY_Return);
    frame();
    assert(!emptyDock->visible());
    dispatcher.setSceneRoot(nullptr);
}
