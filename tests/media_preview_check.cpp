#include "../src/model.hpp"
#include "../src/preview.hpp"
#include "../src/theme/theme.hpp"
#include "../src/ui/media_preview.hpp"
#include "preview_fixture.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <core/input/key_modifiers.h>
#include <core/text_clipboard.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <glib.h>
#include <map>
#include <render/animation/animation_manager.h>
#include <render/animation/motion_service.h>
#include <render/codecs/codecs.h>
#include <render/core/texture_manager.h>
#include <render/render_context.h>
#include <render/render_target.h>
#include <render/scene/input_dispatcher.h>
#include <render/text/cairo_text_renderer.h>
#include <string>
#include <thread>
#include <ui/controls/box.h>
#include <ui/controls/button.h>
#include <ui/controls/image.h>
#include <ui/controls/input.h>
#include <ui/controls/label.h>
#include <ui/controls/select_popup_context.h>
#include <ui/controls/slider.h>
#include <vector>
#include <webp/encode.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {
using namespace blast;
using namespace preview_fixture;

Button *loadButton(Node &node) {
    if (auto *button = dynamic_cast<Button *>(&node);
        button && button->inputArea()->tabFocusKey() == "blastirc.media.load-type")
        return button;
    for (const auto &child : node.children())
        if (auto *button = loadButton(*child))
            return button;
    return nullptr;
}
std::string gifBody() {
    // Same real two-frame fixture as preview_check.cpp: red, then blue at 100 ms.
    constexpr unsigned char bytes[]{
        0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x02, 0x00, 0x01, 0x00, 0x81, 0x00, 0x00, 0xff,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x21, 0xff, 0x0b,
        0x4e, 0x45, 0x54, 0x53, 0x43, 0x41, 0x50, 0x45, 0x32, 0x2e, 0x30, 0x03, 0x01, 0x00,
        0x00, 0x00, 0x21, 0xf9, 0x04, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x2c, 0x00, 0x00, 0x00,
        0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x08, 0x05, 0x00, 0x01, 0x00, 0x08, 0x08, 0x00,
        0x21, 0xf9, 0x04, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x00, 0x02,
        0x00, 0x01, 0x00, 0x81, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x08, 0x05, 0x00, 0x01, 0x00, 0x08, 0x08, 0x00, 0x3b,
    };
    return {reinterpret_cast<const char *>(bytes), sizeof(bytes)};
}
std::string imageBody() {
    constexpr std::array<std::uint8_t, 4> pixel{20, 40, 60, 255};
    std::uint8_t *encoded = nullptr;
    const auto size = WebPEncodeLosslessRGBA(pixel.data(), 1, 1, 4, &encoded);
    assert(size && encoded);
    std::string body(reinterpret_cast<const char *>(encoded), size);
    WebPFree(encoded);
    return body;
}
std::string rotatedPngBody() {
    // Stored as 1×8 RGB; the eXIf Orientation tag rotates it to 8×1.
    constexpr unsigned char bytes[]{
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x08, 0x08, 0x02, 0x00, 0x00,
        0x00, 0xb7, 0x78, 0x02, 0x16, 0x00, 0x00, 0x00, 0x1a, 0x65, 0x58, 0x49, 0x66, 0x49,
        0x49, 0x2a, 0x00, 0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x12, 0x01, 0x03, 0x00, 0x01,
        0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb7, 0x48, 0x11,
        0x29, 0x00, 0x00, 0x00, 0x0e, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x10, 0xd1,
        0xb0, 0x61, 0xc0, 0x83, 0x01, 0x3a, 0xe0, 0x03, 0xc1, 0x55, 0x66, 0xd3, 0xb5, 0x00,
        0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
    };
    return {reinterpret_cast<const char *>(bytes), sizeof(bytes)};
}
std::string audioBody(unsigned samples = 80) {
    std::string body(44 + samples * 2, '\0');
    auto little = [&](std::size_t offset, unsigned value, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i)
            body[offset + i] = static_cast<char>(value >> (8 * i));
    };
    body.replace(0, 4, "RIFF");
    little(4, body.size() - 8, 4);
    body.replace(8, 8, "WAVEfmt ");
    little(16, 16, 4);
    little(20, 1, 2); // PCM, mono, 8 kHz, 16-bit samples.
    little(22, 1, 2);
    little(24, 8000, 4);
    little(28, 16000, 4);
    little(32, 2, 2);
    little(34, 16, 2);
    body.replace(36, 4, "data");
    little(40, body.size() - 44, 4);
    return body;
}
void statusDiagnostics(Certificate &certificate, const std::string &body) {
    for (const int status : {403, 404, 429, 500, 206}) {
        Server server(certificate, [&](std::string_view path) {
            assert(path == "/rejected.webp");
            return Reply{body, "Content-Type: image/webp\r\n", status};
        });
        Model model;
        model.settings.previewAllowLocal = true;
        model.settings.imagePreviews = PreviewMode::Automatic;
        Node root;
        MediaPreviewController controller(model, root, certificate.caPath);
        const auto url = server.endpoint + "/rejected.webp";
        assert(controller.openUrl(url));
        until([&] {
            controller.update(800, 600, 1);
            return !controller.error().empty();
        });
        const auto diagnostic = "HTTP " + std::to_string(status);
        assert(controller.error().find(diagnostic) != std::string::npos);
        assert(!controller.ready() && !controller.replacesUrl(0));
        assert(server.requests == 1);
    }
}
void proxyPreviews(Certificate &certificate, const std::string &body) {
    Server server(certificate, [&](std::string_view path) {
        assert(path == "/before.webp" || path == "/direct.webp");
        return Reply{body, "Content-Type: image/webp\r\n"};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.imagePreviews = PreviewMode::Automatic;
    ServerConfig parent;
    parent.name = "soju account";
    parent.sojuAccount = true;
    ServerConfig child;
    child.name = "soju child";
    child.sojuParent = parent.name;
    model.servers = {parent, child, ServerConfig{}};
    Node root;
    MediaPreviewController controller(model, root, certificate.caPath);
    controller.bind(1, server.endpoint + "/before.webp", true, true, child.name);
    until([&] {
        controller.update(800, 600, 1);
        return controller.ready(1);
    });
    model.servers.front().proxy =
        irc::ProxyConfig{irc::ProxyType::Socks5, "127.0.0.1", 1080, {}, {}};
    controller.update(800, 600, 1);
    assert(!controller.ready(1));
    const auto blocked = server.endpoint + "/blocked.webp";
    controller.bind(2, blocked, true, true, child.name);
    assert(controller.openUrl(blocked, 2, child.name));
    assert(!controller.active());
    controller.bind(3, server.endpoint + "/direct.webp", true, true, model.servers.back().name);
    until([&] {
        controller.update(800, 600, 1);
        return controller.ready(3);
    });
    assert(!controller.ready(2) && server.requests == 2);
}

void consent(Certificate &certificate) {
    Server server(certificate, [](std::string_view path) {
        assert(path == "/disguised.png");
        return Reply{audioBody(), "Content-Type: audio/wav\r\n", 200, true};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.imagePreviews = model.settings.mediaPreviews = PreviewMode::Click;
    Node root;
    root.setSize(800, 600);
    auto &pane = *root.addChild(std::make_unique<Node>());
    pane.setSize(800, 600);
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&root);
    MediaPreviewController controller(model, root, certificate.caPath);
    controller.setInputDispatcher(dispatcher);
    controller.setAudioDock(&pane);
    unsigned changed = 0;
    controller.setChanged([&] { ++changed; });
    const auto url = server.endpoint + "/disguised.png";
    controller.bind(1, url, true);
    assert(server.requests == 0);
    assert(controller.openUrl(url, 1));
    assert(controller.active() && controller.modalActive());
    const auto initial = changed;
    until([&] {
        controller.update(800, 600, 1);
        return !controller.modalActive() && loadButton(pane);
    });
    // The server has sent headers only: classification cannot consume the audio body.
    assert(!server.releaseBody && server.requests == 1);
    assert(changed > initial && controller.active() && !controller.ready() &&
           !controller.error().empty());
    assert(controller.layoutAudioDock(pane, 24, 16, 480, 160, 1) > 0);
    auto *button = loadButton(pane);
    assert(button && button->visible() && button->enabled());
    assert(button->label() && button->label()->text() == "Load audio");
    for (unsigned i = 0; i < 20; ++i) {
        controller.update(800, 600, 1);
        std::this_thread::sleep_for(2ms);
    }
    assert(server.requests == 1 && !controller.ready());
    dispatcher.setFocus(button->inputArea());
    assert(dispatcher.focusedArea() == button->inputArea());
    // The reclassified audio controls use the usual focused-control key path.
    assert(!controller.handleKey({.sym = XKB_KEY_Return, .pressed = true}));
    dispatcher.keyEvent(XKB_KEY_Return, 0, 0, true);
    dispatcher.keyEvent(XKB_KEY_Return, 0, 0, false);
    server.releaseBody = true;
    until([&] {
        controller.update(800, 600, 1);
        return controller.ready() || !controller.error().empty();
    });
    assert(server.requests == 2 && controller.ready() && controller.error().empty());
    assert(controller.replacesUrl(0));
    assert(controller.active() && !controller.modalActive());
    controller.close();
    assert(!controller.active());
}
// Same upload-only convention as transcript_check.cpp: real layout/decoder,
// capturing RGBA at the texture boundary, not claiming GPU pixel coverage.
class PreviewTextureSink final : public TextureManager {
  public:
    struct GifTexture {
        unsigned updates = 0;
        bool blue = false;
        bool unloaded = false;
    };
    std::map<std::uint32_t, GifTexture> gifs;
    bool rejectUploads = false;
    TextureHandle loadFromRgba(const std::uint8_t *data, int width, int height, bool) override {
        if (rejectUploads)
            return {};
        const auto id = TextureId(++uploads);
        if (width == 2 && height == 1) {
            assert(!gifIsBlue(data));
            gifs.emplace(id.value(), GifTexture{});
        }
        return {.id = id,
                .width = width,
                .height = height,
                .sourceWidth = width,
                .sourceHeight = height};
    }
    TextureHandle loadFromRaw(const std::uint8_t *, std::size_t, int, int, int, PixmapFormat,
                              bool) override {
        std::abort();
    }
    TextureHandle loadFromPixels(const std::uint8_t *, int, int, TextureDataFormat, TextureFilter,
                                 bool) override {
        std::abort();
    }
    TextureHandle createEmpty(int, int, TextureDataFormat, TextureFilter) override { std::abort(); }
    bool replace(TextureHandle &, const std::uint8_t *, int, int, TextureDataFormat, TextureFilter,
                 bool) override {
        std::abort();
    }
    bool updateSubImage(TextureHandle &handle, const std::uint8_t *data, int x, int y, int width,
                        int height, TextureDataFormat format) override {
        assert(x == 0 && y == 0 && width == 2 && height == 1 && format == TextureDataFormat::Rgba);
        auto &gif = gifs.at(handle.id.value());
        assert(!gif.unloaded);
        ++gif.updates;
        gif.blue = gifIsBlue(data);
        return true;
    }
    void unload(TextureHandle &handle) override {
        if (auto gif = gifs.find(handle.id.value()); gif != gifs.end()) {
            assert(!gif->second.unloaded);
            gif->second.unloaded = true;
        }
        handle = {};
    }
    void cleanup() override {}
    void abandonGpuResources() noexcept override {}
    void probeExtensions() override { std::abort(); }

  private:
    static bool gifIsBlue(const std::uint8_t *data) {
        constexpr std::array<std::uint8_t, 8> red{255, 0, 0, 255, 255, 0, 0, 255};
        constexpr std::array<std::uint8_t, 8> blue{0, 0, 255, 255, 0, 0, 255, 255};
        if (std::equal(blue.begin(), blue.end(), data))
            return true;
        assert(std::equal(red.begin(), red.end(), data));
        return false;
    }
    unsigned uploads = 0;
};
class PreviewImageRenderer final : public Renderer {
  public:
    explicit PreviewImageRenderer(RenderContext &) { text.initialize(nullptr, nullptr); }
    TextMetrics measureText(std::string_view value, float size, const TextFont &font, float width,
                            int lines, TextAlign align, TextEllipsize ellipsize,
                            bool markup) override {
        return metrics(
            text.measure(1.f, value, size, font, width, lines, align, ellipsize, markup));
    }
    TextMetrics measureFont(float size, const TextFont &font) override {
        return metrics(text.measureFont(1.f, size, font));
    }
    void measureTextCursorStops(std::string_view value, float size,
                                const std::vector<std::size_t> &offsets, std::vector<float> &stops,
                                const TextFont &font) override {
        text.measureCursorStops(1.f, value, size, offsets, stops, font);
    }
    void measureTextCursorStopsWrapped(std::string_view value, float size,
                                       const std::vector<std::size_t> &offsets, float width,
                                       std::vector<TextCursorStop> &stops, const TextFont &font,
                                       bool markup) override {
        text.measureCursorStopsWrapped(1.f, value, size, offsets, width, stops, font, false,
                                       markup);
    }
    void measureTextCaretStops(std::string_view value, float size,
                               const std::vector<std::size_t> &offsets, float width,
                               std::vector<TextCursorStop> &stops, const TextFont &font,
                               bool markup) override {
        text.measureCursorStopsWrapped(1.f, value, size, offsets, width, stops, font, true, markup);
    }
    void measureTextCharSpans(std::string_view value, float size,
                              const std::vector<std::size_t> &offsets,
                              std::vector<TextCharSpan> &spans, const TextFont &font) override {
        text.measureCharSpans(1.f, value, size, offsets, spans, font);
    }
    TextMetrics measureGlyph(char32_t codepoint, float size) override {
        assert(g_unichar_validate(codepoint));
        char utf8[6];
        const int length = g_unichar_to_utf8(codepoint, utf8);
        return metrics(text.measure(1.f, std::string_view(utf8, length), size));
    }
    TextureManager &textureManager() override { return textures; }
    float renderScale() const noexcept override { return 1.f; }
    PreviewTextureSink textures;

  private:
    CairoTextRenderer text;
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
void cacheConsumers(Certificate &certificate, const std::string &body) {
    Server server(certificate,
                  [&](std::string_view) { return Reply{body, "Content-Type: image/webp\r\n"}; });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.imagePreviews = PreviewMode::Automatic;
    RenderContext context;
    PreviewImageRenderer renderer(context);
    Node root;
    MediaPreviewController controller(model, root, certificate.caPath);
    unsigned changed = 0;
    controller.setChanged([&] { ++changed; });
    assert(controller.openUrl(server.endpoint + "/pinned.png"));
    until([&] {
        controller.update(800, 600, 1);
        return controller.ready() || !controller.error().empty();
    });
    assert(controller.ready() && controller.active() && controller.error().empty());
    auto card = std::make_unique<MediaPreviewCard>(controller);
    auto &visibleCard = *card;
    root.addChild(std::move(card));
    for (std::uint64_t id = 1; id <= 18; ++id) {
        const auto initial = changed;
        controller.bind(id, server.endpoint + "/image-" + std::to_string(id) + ".png", true);
        until([&] {
            controller.update(800, 600, 1);
            return changed > initial;
        });
        assert(controller.ready(id) && controller.error(id).empty());
        assert(controller.active() && controller.ready());
        if (id == 1) {
            visibleCard.bind(1, server.endpoint + "/image-1.png", true);
            visibleCard.sync(renderer, 400, 1);
        }
    }
    assert(server.requests == 19);
    // All consumers remain bound, but old unpinned assets must release the 16-file budget.
    assert(controller.ready(1) && !controller.ready(2));
    assert(controller.ready(18) && controller.error(18).empty());
    assert(controller.ready() && controller.active());
    // Metadata-only Click entries must not evict either active native consumer at the map cap.
    for (std::uint64_t id = 100; id < 400; ++id)
        controller.bind(id, server.endpoint + "/history-" + std::to_string(id), true);
    assert(controller.active() && controller.ready());
    assert(visibleCard.measure(renderer, 400, 1) > 0 && controller.ready(1));
    assert(server.requests == 19);
    root.removeChild(&visibleCard);
}
void unpolledConsumers(Certificate &certificate, const std::string &body) {
    Server server(certificate,
                  [&](std::string_view) { return Reply{body, "Content-Type: image/webp\r\n"}; });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.imagePreviews = PreviewMode::Automatic;
    Node root;
    MediaPreviewController controller(model, root, certificate.caPath);
    for (std::uint64_t id = 1; id <= 9; ++id)
        controller.bind(id, server.endpoint + "/burst-" + std::to_string(id) + ".png", true);
    // Completed assets still awaiting UI polling are not also pending reservations.
    until([&] { return server.requests >= 9; });
    controller.bind(10, server.endpoint + "/burst-10.png", true);
    until([&] {
        controller.update(800, 600, 1);
        for (std::uint64_t id = 1; id <= 10; ++id) {
            assert(controller.error(id).empty());
            if (!controller.ready(id))
                return false;
        }
        return true;
    });
    assert(server.requests == 10);
}
void metadataImage(Certificate &certificate, const std::string &body) {
    Server server(certificate, [&](std::string_view path) {
        if (path == "/page.png")
            return Reply{"<meta property='og:image' content='/actual.webp'>"};
        assert(path == "/actual.webp");
        return Reply{body, "Content-Type: image/webp\r\n"};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.linkPreviews = model.settings.imagePreviews = PreviewMode::Automatic;
    Node root;
    MediaPreviewController controller(model, root, certificate.caPath);
    controller.bind(1, server.endpoint + "/page.png", true);
    until([&] {
        controller.update(800, 600, 1);
        return controller.ready(1) || !controller.error(1).empty();
    });
    assert(controller.ready(1) && controller.error(1).empty());
    // Image classification, HTML metadata, then a different image URL are legitimate hops.
    assert(server.requests == 3);
}
void unreadableRetirement(Certificate &certificate, const std::string &body) {
    Server server(certificate, [&](std::string_view path) {
        return Reply{body, "Content-Type: image/webp\r\n", 200, path == "/late.png"};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.imagePreviews = PreviewMode::Automatic;
    RenderContext context;
    PreviewImageRenderer renderer(context);
    Node root;
    MediaPreviewController controller(model, root, certificate.caPath);
    const auto url = server.endpoint + "/late.png";
    controller.bind(99, url, true, false);
    assert(controller.openUrl(url, 99));
    until([&] { return server.requests == 1; });
    controller.update(800, 600, 1);
    assert(controller.active() && !controller.ready());
    assert(!server.releaseBody && controller.error().empty());
    controller.bind(99, url, false);
    assert(!controller.active() && !controller.ready());
    assert(controller.measure(renderer, 99, 400, 1) == 0);
    server.releaseBody = true;
    // A later successful transfer is a real worker/transport barrier after the canceled body.
    controller.bind(100, server.endpoint + "/barrier.png", true);
    until([&] {
        controller.update(800, 600, 1);
        return controller.ready(100) || !controller.error(100).empty();
    });
    assert(server.requests == 2 && controller.ready(100) && controller.error(100).empty());
    assert(!controller.active() && !controller.ready() && !controller.ready(99));
    assert(controller.measure(renderer, 99, 400, 1) == 0);
}
Button *buttonWithText(Node &node, std::string_view text) {
    if (!node.visible())
        return nullptr;
    if (auto *button = dynamic_cast<Button *>(&node);
        button && button->label() && button->label()->text() == text)
        return button;
    for (const auto &child : node.children())
        if (auto *button = buttonWithText(*child, text))
            return button;
    return nullptr;
}
InputArea *firstArea(Node &node) {
    if (auto *area = dynamic_cast<InputArea *>(&node))
        return area;
    for (const auto &child : node.children())
        if (auto *area = firstArea(*child))
            return area;
    return nullptr;
}
Label *visibleLabelWithText(Node &node, std::string_view text) {
    if (!node.visible())
        return nullptr;
    if (auto *label = dynamic_cast<Label *>(&node); label && label->text() == text)
        return label;
    for (const auto &child : node.children())
        if (auto *label = visibleLabelWithText(*child, text))
            return label;
    return nullptr;
}
void checkCaption(Renderer &renderer, MediaPreviewCard &card, std::string_view text,
                  float baseHeight) {
    auto *caption = visibleLabelWithText(card, text);
    assert(caption && caption->width() > 0 && caption->height() > 0);
    const float rowHeight = std::max(24.f, caption->height() + 8);
    const float expectedHeight = baseHeight + rowHeight + 8;
    assert(card.height() == expectedHeight && card.measure(renderer, 400, 1) == expectedHeight);
    float x = 0, y = 0;
    Node::mapToScene(caption, caption->width() / 2, caption->height() / 2, x, y);
    assert(card.containsScenePoint(x, y));
    auto *action = firstArea(card);
    assert(action && action->height() == expectedHeight - 8);
    float captionX = 0, captionY = 0, actionX = 0, actionY = 0;
    Node::mapToScene(caption, 0, 0, captionX, captionY);
    Node::mapToScene(action, 0, 0, actionX, actionY);
    if (!action->containsScenePoint(x, y)) {
        std::fprintf(stderr,
                     "Caption containment: text=%.*s caption=(%g,%g %gx%g) "
                     "action=(%g,%g %gx%g) center=(%g,%g) card=%gx%g\n",
                     static_cast<int>(text.size()), text.data(), captionX, captionY,
                     caption->width(), caption->height(), actionX, actionY, action->width(),
                     action->height(), x, y, card.width(), card.height());
    }
    assert(action->containsScenePoint(x, y));
    assert(captionX >= actionX && captionY >= actionY);
    assert(captionX + caption->width() <= actionX + action->width());
    assert(captionY + caption->height() <= actionY + action->height());
}
void collectSliders(Node &node, std::vector<Slider *> &sliders) {
    if (!node.visible())
        return;
    if (auto *slider = dynamic_cast<Slider *>(&node)) {
        auto *area = firstArea(*slider);
        assert(area && area->width() > 0 && area->height() > 0);
        sliders.push_back(slider);
        return;
    }
    for (const auto &child : node.children())
        collectSliders(*child, sliders);
}
void pointerControls(Certificate &certificate) {
    const auto body = audioBody(1920);
    Server server(certificate, [&](std::string_view path) {
        assert(path == "/pointer.wav");
        const bool reopened = server.requests != 0;
        if (reopened)
            server.releaseBody = false;
        return Reply{.body = body,
                     .headers = "Content-Type: audio/wav\r\n",
                     .holdBody = true,
                     .omitLength = reopened,
                     .prefixBytes = body.size() / 2};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.mediaPreviews = PreviewMode::Click;
    RenderContext context;
    PreviewImageRenderer renderer(context);
    Node root;
    root.setSize(800, 600);
    auto &pane = *root.addChild(std::make_unique<Node>());
    pane.setSize(800, 600);
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&root);
    MediaPreviewController controller(model, root, certificate.caPath);
    controller.setInputDispatcher(dispatcher);
    controller.setAudioDock(&pane);
    unsigned backgroundClicks = 0;
    auto background = std::make_unique<InputArea>();
    background->setPosition(550, 200);
    background->setSize(200, 160);
    background->setOnClick([&](const auto &) { ++backgroundClicks; });
    auto *backgroundArea = background.get();
    pane.addChild(std::move(background));
    auto editor = std::make_unique<Input>();
    auto *composer = editor.get();
    composer->setPosition(20, 420);
    composer->setSize(400, 40);
    pane.addChild(std::move(editor));
    auto card = std::make_unique<MediaPreviewCard>(controller);
    card->setPosition(20, 200);
    card->bind(1, server.endpoint + "/pointer.wav", true);
    card->sync(renderer, 400, 1);
    auto *cardNode = card.get();
    pane.addChild(std::move(card));
    auto update = [&] {
        controller.update(800, 600, 1);
        controller.layoutAudioDock(pane, 24, 16, 480, 160, 1);
        root.layout(renderer);
    };
    update();
    auto *load = firstArea(*cardNode);
    assert(load);
    auto click = [&](InputArea &area) {
        assert(area.width() > 0 && area.height() > 0);
        float x = 0, y = 0;
        Node::mapToScene(&area, area.width() / 2, area.height() / 2, x, y);
        assert(dispatcher.inputAreaAt(x, y) == &area);
        assert(dispatcher.pointerButton(x, y, BTN_LEFT, true, 1, 1, false));
        assert(dispatcher.pointerButton(x, y, BTN_LEFT, false, 2, 2, false));
    };
    auto pendingDismiss = [&] {
        assert(controller.active() && !controller.modalActive() && !controller.ready(1) &&
               controller.error(1).empty());
        assert(!buttonWithText(root, "Play") && !buttonWithText(root, "Pause"));
        assert(!buttonWithText(root, "Close"));
        std::vector<Slider *> sliders;
        collectSliders(root, sliders);
        assert(sliders.empty());
        auto *cancel = buttonWithText(root, "Cancel");
        assert(cancel);
        return cancel->inputArea();
    };
    constexpr auto knownHeading = "Downloading audio · 50%";
    constexpr auto knownDetail = "1.9 KiB of 3.8 KiB";
    assert(server.requests == 0);
    click(*load);
    until([&] {
        update();
        return visibleLabelWithText(root, knownHeading) && visibleLabelWithText(root, knownDetail);
    });
    assert(server.requests == 1 && !server.releaseBody);
    assert(visibleLabelWithText(*cardNode, "Downloading · 50%"));
    click(*backgroundArea);
    assert(backgroundClicks == 1 && controller.active());
    auto *composerArea = composer->inputArea();
    dispatcher.setFocus(composerArea);
    for (const auto sym : {XKB_KEY_x, XKB_KEY_space, XKB_KEY_Return, XKB_KEY_Tab, XKB_KEY_Escape})
        assert(!controller.handleKey({.sym = sym, .pressed = true}));
    dispatcher.keyEvent(XKB_KEY_x, 'x', 0, true);
    dispatcher.keyEvent(XKB_KEY_x, 'x', 0, false);
    assert(composer->value() == "x" && controller.active());
    auto *cancel = pendingDismiss();
    click(*cancel);
    assert(!controller.active() && !controller.ready(1) && backgroundClicks == 1);
    assert(dispatcher.focusedArea() == composerArea);
    update();
    assert(visibleLabelWithText(*cardNode, "Download canceled · Click to load"));

    // Reopen the same card. The next response gates again, but omits Content-Length.
    server.releaseBody = true;
    click(*load);
    update();
    pendingDismiss();
    assert(!visibleLabelWithText(root, knownHeading) && !visibleLabelWithText(root, knownDetail));
    until([&] {
        update();
        return visibleLabelWithText(root, "Downloading audio") &&
               visibleLabelWithText(root, "1.9 KiB received");
    });
    assert(server.requests == 2 && !server.releaseBody && backgroundClicks == 1);
    pendingDismiss();
    server.releaseBody = true;

    // Loading finishes paused; the 240 ms clip must use the whole seek track.
    until([&] {
        update();
        auto *play = buttonWithText(root, "Play");
        return play && play->enabled();
    });
    auto *close = buttonWithText(root, "Close");
    auto *play = buttonWithText(root, "Play");
    assert(controller.active() && !controller.modalActive() && controller.ready(1) && close &&
           !buttonWithText(root, "Cancel"));
    assert(visibleLabelWithText(root, "0:00 / 0:00 · Ready to play"));
    assert(!buttonWithText(root, "Pause"));
    std::vector<Slider *> sliders;
    collectSliders(root, sliders);
    assert(sliders.size() == 2);
    auto *seek = sliders.front();
    assert(seek->enabled() && seek->value() == seek->minValue());
    const double end = seek->maxValue();
    assert(end >= 20);
    auto *seekArea = firstArea(*seek);
    assert(seekArea);
    click(*seekArea);
    assert(!seek->dragging() && seek->value() == end / 2);
    // Updates replace the slider value with the paused player's position, not the click target.
    until([&] {
        update();
        return seek->value() == end / 2;
    });
    assert(play->label()->text() == "Play");
    dispatcher.setFocus(seekArea);
    assert(!controller.handleKey({.sym = XKB_KEY_End, .pressed = true}));
    dispatcher.keyEvent(XKB_KEY_End, 0, 0, true);
    dispatcher.keyEvent(XKB_KEY_End, 0, 0, false);
    assert(seek->value() == end);
    auto *volume = sliders.back();
    assert(volume->enabled() && volume->value() == volume->maxValue());
    auto *volumeArea = firstArea(*volume);
    assert(volumeArea);
    click(*volumeArea);
    update();
    assert(!volume->dragging() && volume->value() == volume->maxValue() / 2);
    assert(play->label()->text() == "Play");

    dispatcher.setFocus(composerArea);
    click(*close->inputArea());
    assert(!controller.active() && dispatcher.focusedArea() == composerArea);
    pane.removeChild(cardNode);
}
class PreviewMenu final : public SelectPopupContext {
  public:
    DropdownRequest request;
    DropdownCallbacks callbacks;
    bool opened = false;
    void openSelectDropdown(const DropdownRequest &r, DropdownCallbacks c) override {
        request = r;
        callbacks = std::move(c);
        opened = true;
    }
    void closeSelectDropdown() override { opened = false; }
    bool isSelectDropdownOpen() const override { return opened; }
    void choose(std::string_view label) {
        for (const auto &item : request.menu)
            if (item.label == label && item.enabled) {
                auto selected = callbacks.onSelect;
                closeSelectDropdown();
                selected(item.value);
                return;
            }
        assert(false);
    }
};
class PreviewClipboard final : public TextClipboard {
  public:
    std::string text;
    std::optional<std::string> clipboardText() override { return text; }
    void setClipboardText(std::string value) override { text = std::move(value); }
};
Input *infoInput(Node &node) {
    if (auto *input = dynamic_cast<Input *>(&node);
        input && input->inputArea()->tabFocusKey() == "blastirc.media.info")
        return input;
    for (const auto &child : node.children())
        if (auto *input = infoInput(*child))
            return input;
    return nullptr;
}
void retryCancelledPage(Certificate &certificate) {
    Server server(certificate, [](std::string_view path) {
        assert(path == "/page");
        return Reply{"<title>Retried page</title>"};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.linkPreviews = PreviewMode::Click;
    Node root;
    MediaPreviewController controller(model, root, certificate.caPath);
    const auto url = server.endpoint + "/page";
    controller.bind(1, url, true);
    assert(controller.loadPreview(1, url));
    assert(!controller.canLoadPreview(1, url));
    // Close before update can consume the result, even if the worker already finished.
    assert(controller.handleKey({.sym = XKB_KEY_Escape, .pressed = true}));
    assert(!controller.active());
    assert(controller.loadPreview(1, url));

    auto *info = infoInput(root);
    assert(info);
    const auto text = url + "\n\nRetried page\n\nType: Web page";
    until([&] {
        controller.update(800, 600, 1);
        assert(controller.error(1).empty());
        return info->visible() && info->value() == text;
    });
    assert(controller.active() && !controller.canLoadPreview(1, url));
}
Image *previewImage(Node &node) {
    if (auto *image = dynamic_cast<Image *>(&node))
        return image;
    for (const auto &child : node.children())
        if (auto *image = previewImage(*child))
            return image;
    return nullptr;
}
void captionConsumers(Certificate &certificate, const std::string &body) {
    Server server(certificate, [&](std::string_view path) {
        if (path == "/page")
            return Reply{"<title>Real image page title</title>"
                         "<meta property='og:image' content='/actual.webp'>"};
        if (path == "/actual.webp")
            return Reply{body, "Content-Type: image/webp\r\n"};
        if (path == "/rotated.png")
            return Reply{rotatedPngBody(), "Content-Type: image/png\r\n"};
        if (path == "/audio.wav")
            return Reply{audioBody(), "Content-Type: audio/wav\r\n"};
        assert(path == "/video.y4m");
        // One real 2×2 YUV420 frame; no encoded-title metadata or decoder substitute.
        return Reply{"YUV4MPEG2 W2 H2 F1:1 Ip A1:1 C420jpeg\nFRAME\n" + std::string(4, '\x10') +
                         std::string(2, '\x80'),
                     "Content-Type: video/x-yuv4mpeg\r\n"};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.previewMaxHeight = 120;
    model.settings.linkPreviews = model.settings.imagePreviews = model.settings.mediaPreviews =
        PreviewMode::Automatic;
    model.settings.uiFont = "sans-serif";
    model.settings.messageFont = "monospace";
    Theme theme;
    theme.update(model);
    RenderContext context;
    PreviewImageRenderer renderer(context);
    Node root;
    root.setSize(800, 600);
    MediaPreviewController controller(model, root, certificate.caPath);
    auto card = std::make_unique<MediaPreviewCard>(controller);
    auto *view = card.get();
    root.addChild(std::move(card));
    std::uint64_t id = 0;
    for (const auto path : {"/page", "/rotated.png", "/audio.wav", "/video.y4m"}) {
        const bool rotated = std::string_view(path) == "/rotated.png";
        const auto url = server.endpoint + path + "#original";
        view->bind(++id, url, true);
        until([&] {
            controller.update(800, 600, 1);
            return controller.ready(id) || !controller.error(id).empty();
        });
        assert(controller.ready(id) && controller.error(id).empty());
        assert(controller.replacesUrl(id) == (id != 1) && !controller.active());
        view->sync(renderer, 400, 1);
        root.layout(renderer);
        if (id != 1)
            checkCaption(renderer, *view, url, rotated ? 64 : 96);
        if (rotated) {
            auto *image = previewImage(*view);
            assert(image && image->visible() && image->hasImage());
            assert(image->sourceWidth() == 8 && image->sourceHeight() == 1);
        }
        if (id == 1) {
            auto *image = previewImage(*view);
            assert(image && image->visible() && image->hasImage());
            assert(image->width() == 320 && image->height() == 120);
            assert(view->height() == view->measure(renderer, 400, 1));
            assert(!visibleLabelWithText(*view, url));
            auto *site = visibleLabelWithText(*view, server.endpoint.substr(8));
            auto *title = visibleLabelWithText(*view, "Real image page title");
            auto *action = firstArea(*view);
            assert(site && title && action && site->y() >= image->height());
            assert(site->font() == themeMessageFont() && title->font() == themeMessageFont());
            assert(title->y() >= site->y() + site->height());
            assert(title->y() + title->height() <= action->height());
        }
    }
    root.removeChild(view);
    model.settings.uiFont.clear();
    model.settings.messageFont.clear();
    theme.update(model);
}
void htmlThumbnailConsumers(Certificate &certificate, const std::string &body) {
    // Container preflight accepts this PNG; its empty IDAT cannot decode into pixels.
    std::string undecodable(57, '\0');
    undecodable.replace(0, 8, "\x89PNG\r\n\x1a\n", 8);
    undecodable[11] = 13;
    undecodable.replace(12, 4, "IHDR");
    undecodable[19] = undecodable[23] = 1;
    undecodable[24] = 8;
    undecodable[25] = 6;
    undecodable.replace(37, 4, "IDAT");
    undecodable.replace(49, 4, "IEND");
    assert(PreviewService::raster(
        {reinterpret_cast<const std::uint8_t *>(undecodable.data()), undecodable.size()}));
    for (const std::string_view scenario : {"missing", "pending", "denied", "failed", "undecodable",
                                            "upload", "valid", "untitled", "suffix", "click"}) {
        const bool missing = scenario == "missing";
        const bool pending = scenario == "pending";
        const bool denied = scenario == "denied";
        const bool click = scenario == "click";
        const bool invalid = scenario == "undecodable";
        const bool untitled = scenario == "untitled";
        const bool valid = scenario == "valid" || scenario == "suffix" || untitled;
        const bool upload = scenario == "upload";
        Server server(certificate, [&](std::string_view path) {
            if (untitled && path == "/page")
                return Reply{"<meta property='og:image' content='/thumb.png'>"};
            if (path == "/page" || path == "/page.png")
                return Reply{missing ? "<title>No thumbnail</title>"
                                     : "<title>Thumbnail page</title>"
                                       "<meta property='og:image' content='/thumb.png'>"};
            assert(path == "/thumb.png");
            if (scenario == "failed")
                return Reply{"Unavailable", "Content-Type: text/plain\r\n", 404};
            return invalid ? Reply{undecodable, "Content-Type: image/png\r\n"}
                           : Reply{body, "Content-Type: image/webp\r\n", 200, pending};
        });
        Model model;
        model.settings.previewAllowLocal = true;
        model.settings.linkPreviews = PreviewMode::Automatic;
        model.settings.imagePreviews = denied  ? PreviewMode::Off
                                       : click ? PreviewMode::Click
                                               : PreviewMode::Automatic;
        RenderContext context;
        PreviewImageRenderer renderer(context);
        Node root;
        root.setSize(800, 600);
        InputDispatcher dispatcher;
        dispatcher.setSceneRoot(&root);
        MediaPreviewController controller(model, root, certificate.caPath);
        controller.setInputDispatcher(dispatcher);
        unsigned changed = 0;
        controller.setChanged([&] { ++changed; });
        auto card = std::make_unique<MediaPreviewCard>(controller);
        auto *view = card.get();
        root.addChild(std::move(card));
        const auto url = server.endpoint + (scenario == "suffix" ? "/page.png" : "/page");
        view->bind(17, url, true);
        auto hidden = [&] {
            assert(controller.measure(renderer, 17, 400, 1) == 0);
            assert(view->measure(renderer, 400, 1) == 0);
            view->sync(renderer, 400, 1);
            root.layout(renderer);
            assert(view->height() == 0 && !view->visible());
            assert(dispatcher.inputAreaAt(10, 10) != firstArea(*view));
            assert(!controller.replacesUrl(17));
        };
        // An image suffix may show its direct-image tile until MIME confirms HTML.
        if (scenario != "suffix")
            hidden();
        until([&] {
            controller.update(800, 600, 1);
            if (pending)
                return server.requests == 2;
            if (missing || denied || click)
                return changed > 0;
            return controller.ready(17) || !controller.error(17).empty();
        });
        const unsigned requests = scenario == "suffix" ? 3 : missing || denied || click ? 1 : 2;
        assert(server.requests == requests && !controller.active());
        unsigned opened = 0;
        if (valid) {
            assert(controller.ready(17) && controller.error(17).empty());
            assert(controller.measure(renderer, 17, 400, 1) > 0);
            view->sync(renderer, 400, 1);
            root.layout(renderer);
            auto *image = previewImage(*view);
            assert(view->visible() && image && image->visible() && image->hasImage());
            assert(image->sourceWidth() == 1 && image->sourceHeight() == 1);
            assert(!visibleLabelWithText(*view, url) && !controller.replacesUrl(17));
            assert(visibleLabelWithText(*view, server.endpoint.substr(8)));
            assert(bool(visibleLabelWithText(*view, "Thumbnail page")) == !untitled);
            view->setOpenLink([&](std::string original, std::uint64_t message) {
                assert(original == url && original != server.endpoint + "/thumb.png" &&
                       message == 17);
                ++opened;
            });
            auto *area = firstArea(*view);
            assert(area && dispatcher.inputAreaAt(10, 10) == area);
            area->dispatchPress(10, 10, BTN_LEFT, true, 10, 10, 1, 0, KeyMod::Ctrl);
            area->dispatchPress(10, 10, BTN_LEFT, false, 10, 10, 1);
            assert(opened == 1 && !controller.active() && server.requests == requests);
            area->dispatchPress(10, 10, BTN_LEFT, true, 10, 10, 1);
            area->dispatchPress(10, 10, BTN_LEFT, false, 10, 10, 1);
            assert(opened == 1 && controller.active() && server.requests == requests);
            controller.close();
        } else if (upload) {
            assert(controller.ready(17) && controller.error(17).empty());
            assert(view->measure(renderer, 400, 1) > 0); // CPU pixels alone are insufficient.
            const auto beforeUpload = changed;
            renderer.textures.rejectUploads = true;
            view->sync(renderer, 400, 1);
            root.layout(renderer);
            assert(view->height() == 0 && !view->visible());
            assert(dispatcher.inputAreaAt(10, 10) != firstArea(*view));
            hidden();
            assert(controller.error(17) == "Image decode failed." && changed == beforeUpload);
            controller.update(800, 600, 1);
            assert(changed == beforeUpload + 1);
        } else {
            if (invalid)
                assert(controller.ready(17) && controller.error(17).empty());
            const auto beforeMeasure = changed;
            hidden();
            if (invalid) {
                assert(controller.error(17) == "Image decode failed.");
                assert(changed == beforeMeasure); // Layout never notifies re-entrantly.
                controller.update(800, 600, 1);
                assert(changed == beforeMeasure + 1);
            }
            if (scenario == "failed")
                assert(controller.error(17).find("HTTP 404") != std::string_view::npos);
        }
        if (pending) {
            assert(!controller.canLoadPreview(17, url));
            assert(!controller.loadPreview(17, url) && !controller.active());
        }
        const auto settledChanges = changed;
        for (unsigned i = 0; i < 12; ++i) {
            view->bind(17, url, true);
            controller.update(800, 600, 1);
            if (!valid)
                hidden();
            else
                assert(view->measure(renderer, 400, 1) > 0 && !controller.replacesUrl(17));
            std::this_thread::sleep_for(2ms);
            assert(server.requests == requests && changed == settledChanges);
        }
        if (click) {
            assert(controller.canLoadPreview(17, url));
            assert(controller.loadPreview(17, url));
            until([&] {
                controller.update(800, 600, 1);
                return controller.ready(17) || !controller.error(17).empty();
            });
            assert(controller.ready(17) && controller.error(17).empty());
            assert(server.requests == 2 && !controller.replacesUrl(17));
            assert(view->measure(renderer, 400, 1) > 0);
            controller.close();
        } else if (!valid && !pending) {
            assert(!controller.canLoadPreview(17, url));
            assert(!controller.loadPreview(17, url) && server.requests == requests);
        }
        server.releaseBody = true;
        model.settings.linkPreviews = model.settings.imagePreviews = PreviewMode::Off;
        controller.update(800, 600, 1);
        view->bind(18, server.endpoint + "/off", true);
        hidden();
        assert(view->measure(renderer, 400, 1) == 0);
        assert(!controller.canLoadPreview(18, server.endpoint + "/off"));
        assert(!controller.loadPreview(18, server.endpoint + "/off"));
        assert(server.requests == requests + (click ? 1 : 0));
        root.removeChild(view);
    }
    // Extensionless URLs need independent consent for Link -> Image MIME classification.
    for (const auto imageMode : {PreviewMode::Click, PreviewMode::Off}) {
        Server server(certificate, [&](std::string_view path) {
            assert(path == "/extensionless");
            return Reply{body, "Content-Type: image/webp\r\n"};
        });
        Model model;
        model.settings.previewAllowLocal = true;
        model.settings.linkPreviews = PreviewMode::Click;
        model.settings.imagePreviews = imageMode;
        RenderContext context;
        PreviewImageRenderer renderer(context);
        Node root;
        root.setSize(800, 600);
        MediaPreviewController controller(model, root, certificate.caPath);
        auto card = std::make_unique<MediaPreviewCard>(controller);
        auto *view = card.get();
        root.addChild(std::move(card));
        const auto url = server.endpoint + "/extensionless";
        view->bind(71, url, true);
        view->sync(renderer, 400, 1);
        assert(!view->visible() && view->height() == 0 && server.requests == 0);
        assert(controller.canLoadPreview(71, url));
        assert(controller.loadPreview(71, url));
        until([&] {
            controller.update(800, 600, 1);
            return !controller.error(71).empty();
        });
        assert(server.requests == 1 && !controller.ready(71) && !controller.replacesUrl(71));
        for (unsigned i = 0; i < 12; ++i) {
            view->bind(71, url, true);
            view->measure(renderer, 400, 1);
            controller.update(800, 600, 1);
            std::this_thread::sleep_for(2ms);
            assert(server.requests == 1 && !controller.ready(71));
        }
        if (imageMode == PreviewMode::Click) {
            assert(controller.canLoadPreview(71, url));
            assert(controller.loadPreview(71, url));
            until([&] {
                controller.update(800, 600, 1);
                return controller.ready(71) || !controller.error(71).empty();
            });
            assert(controller.ready(71) && controller.error(71).empty());
            view->sync(renderer, 400, 1);
            root.layout(renderer);
            auto *image = previewImage(*view);
            assert(image && image->visible() && image->hasImage());
            assert(image->sourceWidth() == 1 && image->sourceHeight() == 1);
            assert(server.requests == 2 && controller.replacesUrl(71));
        } else {
            assert(!controller.canLoadPreview(71, url));
            assert(!controller.loadPreview(71, url));
            assert(view->measure(renderer, 400, 1) == 0 && server.requests == 1);
        }
        controller.close();
        root.removeChild(view);
    }
}
void gifConsumers(Certificate &certificate, bool web) {
    const auto body = gifBody();
    Server server(certificate, [&](std::string_view path) {
        if (web && path == "/page")
            return Reply{"<title>Animated thumbnail</title>"
                         "<meta property='og:image' content='/animated.gif'>"};
        assert(path == "/animated.gif");
        return Reply{body, "Content-Type: image/gif\r\n"};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.linkPreviews = PreviewMode::Automatic;
    model.settings.imagePreviews = web ? PreviewMode::Automatic : PreviewMode::Click;
    model.settings.fx = FxLevel::Full;
    auto &motion = MotionService::instance();
    const bool wasEnabled = motion.enabled();
    motion.setEnabled(true);
    RenderContext context;
    PreviewImageRenderer renderer(context);
    PreviewMenu menu;
    Node root;
    root.setSize(800, 600);
    root.setPopupContext(&menu);
    MediaPreviewController controller(model, root, certificate.caPath);
    controller.setWindowActive(true);
    auto *overlay = root.children().front().get();
    auto card = std::make_unique<MediaPreviewCard>(controller);
    auto *view = card.get();
    root.addChild(std::move(card));
    const auto url = server.endpoint + (web ? "/page" : "/animated.gif");
    const unsigned requests = web ? 2 : 1;
    auto tick = [&] {
        controller.update(800, 600, 1);
        root.layout(renderer);
    };
    auto *area = firstArea(*view);
    assert(area);
    view->bind(42, url, true);
    if (!web) {
        view->sync(renderer, 400, 1);
        tick();
        assert(visibleLabelWithText(*view, "Load preview") && server.requests == 0);
        area->dispatchKey(XKB_KEY_Return, 0, 0, true);
        assert(controller.active());
    }
    until([&] {
        controller.update(800, 600, 1);
        return controller.ready(42) || !controller.error(42).empty();
    });
    assert(controller.ready(42) && controller.error(42).empty() && server.requests == requests);
    if (!web)
        controller.close();
    view->sync(renderer, 400, 1);
    root.layout(renderer);
    if (web)
        assert(visibleLabelWithText(*view, "Animated thumbnail") && !controller.replacesUrl(42));
    else
        checkCaption(renderer, *view, url, 120);
    auto *thumbnail = previewImage(*view);
    assert(thumbnail && thumbnail->visible() && thumbnail->hasImage());
    assert(thumbnail->sourceWidth() == 2 && thumbnail->sourceHeight() == 1);
    const auto thumbnailId = thumbnail->textureId();
    const auto &inlineGif = renderer.textures.gifs.at(thumbnailId.value());
    assert(renderer.textures.gifs.size() == 1 && !inlineGif.blue && !inlineGif.updates);
    assert(controller.replacesUrl(42) == !web);
    auto waitForFrame = [&](const PreviewTextureSink::GifTexture &gif, bool blue) {
        until([&] {
            tick();
            return gif.blue == blue;
        });
        assert(gif.updates && !gif.unloaded);
    };
    auto observeStopped = [&](const PreviewTextureSink::GifTexture &gif) {
        const auto updates = gif.updates;
        const auto deadline = std::chrono::steady_clock::now() + 250ms;
        until([&] {
            tick();
            assert(gif.updates == updates);
            return std::chrono::steady_clock::now() >= deadline;
        });
    };
    waitForFrame(inlineGif, true);
    if (!web) {
        controller.setWindowActive(false);
        observeStopped(inlineGif);
        assert(inlineGif.blue);
        controller.setWindowActive(true);
    }
    waitForFrame(inlineGif, false);
    if (!web) {
        view->setVisible(false);
        observeStopped(inlineGif);
        view->setVisible(true);
        waitForFrame(inlineGif, true);
    }
    assert(renderer.textures.gifs.size() == 1 && thumbnail->textureId() == thumbnailId);

    const auto inlineUpdates = inlineGif.updates;
    area->dispatchKey(XKB_KEY_Return, 0, 0, true);
    tick();
    assert(controller.active() && controller.ready(42) && controller.error(42).empty());
    auto *modal = previewImage(*overlay);
    assert(modal && modal->visible() && modal->hasImage());
    const auto modalId = modal->textureId();
    const auto &modalGif = renderer.textures.gifs.at(modalId.value());
    assert(modalId != thumbnailId && renderer.textures.gifs.size() == 2);
    assert(!modalGif.blue && !modalGif.updates);
    waitForFrame(modalGif, true);
    if (!web) {
        controller.setWindowActive(false);
        observeStopped(modalGif);
        assert(modalGif.blue);
        controller.setWindowActive(true);
    }
    waitForFrame(modalGif, false);
    assert(modal->textureId() == modalId && thumbnail->textureId() == thumbnailId);
    assert(inlineGif.updates == inlineUpdates);
    if (!web) {
        waitForFrame(modalGif, true);
        model.settings.reducedMotion = true;
        waitForFrame(modalGif, false);
        observeStopped(modalGif);
        assert(modal->textureId() == modalId);
    }
    assert(renderer.textures.gifs.size() == 2 && server.requests == requests);
    controller.close();
    assert(modalGif.unloaded && !inlineGif.unloaded);
    observeStopped(modalGif);
    area->dispatchPress(10, 10, BTN_RIGHT, true, 10, 10, 1);
    area->dispatchPress(10, 10, BTN_RIGHT, false, 10, 10, 1);
    assert(menu.opened);
    menu.choose("Info");
    auto *info = infoInput(root);
    assert(info && info->value().starts_with(url));
    assert(info->value().find("Dimensions: 2 × 1") != std::string::npos);
    assert(info->value().find("Preview: animated GIF") != std::string::npos);
    assert(server.requests == requests);
    controller.close();
    root.removeChild(view);
    assert(inlineGif.unloaded);
    motion.setEnabled(wasEnabled);
}
void thumbnailConsumers(Certificate &certificate, const std::string &body) {
    Server server(certificate, [&](std::string_view path) {
        if (path == "/page")
            return Reply{"<title>Real page</title>"
                         "<meta name=\"description\" content=\"Real page description\">"};
        return Reply{body, "Content-Type: image/webp\r\n"};
    });
    Model model;
    model.settings.previewAllowLocal = true;
    model.settings.imagePreviews = model.settings.linkPreviews = PreviewMode::Click;
    model.settings.transparency = true;
    model.settings.opacity = .3f;
    Theme theme;
    theme.update(model);
    RenderContext context;
    PreviewImageRenderer renderer(context);
    PreviewMenu menu;
    PreviewClipboard clipboard;
    auto *previousClipboard = Input::textClipboard();
    Input::setTextClipboard(&clipboard);
    auto &motion = MotionService::instance();
    const bool wasEnabled = motion.enabled();
    const float previousSpeed = motion.speed();
    motion.setEnabled(true);
    motion.setSpeed(1);
    AnimationManager animations;
    Node root;
    root.setAnimationManager(&animations);
    root.setSize(800, 600);
    root.setPopupContext(&menu);
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&root);
    MediaPreviewController controller(model, root, certificate.caPath);
    controller.setInputDispatcher(dispatcher);

    auto card = std::make_unique<MediaPreviewCard>(controller);
    auto *view = card.get();
    root.addChild(std::move(card));
    const auto url = server.endpoint + "/image.webp#original";
    unsigned opened = 0;
    view->setOpenLink([&](std::string original, std::uint64_t message) {
        assert(original == url && message == 42);
        ++opened;
    });
    view->bind(42, url, true);
    view->sync(renderer, 400, 1);
    controller.update(800, 600, 1);
    root.layout(renderer);
    auto *area = firstArea(*view);
    assert(area && area->focusable() && area->tabStop());
    auto leftClick = [&](std::uint32_t modifiers = 0) {
        area->dispatchPress(10, 10, BTN_LEFT, true, 10, 10, 1, 0, modifiers);
        area->dispatchPress(10, 10, BTN_LEFT, false, 10, 10, 1);
    };
    leftClick(KeyMod::Ctrl);
    assert(opened == 1 && !controller.active() && !controller.ready(42) && server.requests == 0);
    auto rightClick = [&](std::uint32_t modifiers = 0) {
        area->dispatchPress(10, 10, BTN_RIGHT, true, 10, 10, 1, 0, modifiers);
        area->dispatchPress(10, 10, BTN_RIGHT, false, 10, 10, 1);
        assert(menu.opened);
    };
    rightClick();
    menu.choose("Copy Link");
    assert(clipboard.text == url && server.requests == 0);
    rightClick(KeyMod::Ctrl);
    menu.choose("Open Link");
    assert(opened == 2 && server.requests == 0 && !controller.active());
    rightClick();
    menu.choose("Info");
    auto *info = infoInput(root);
    assert(controller.active() && controller.modalActive() && info && info->value() == url &&
           server.requests == 0);
    auto *overlay = root.children().front().get();
    auto *panel = overlay->children().at(1).get();
    root.layout(renderer);
    auto *viewerPlate = dynamic_cast<Box *>(panel->children().front().get());
    assert(viewerPlate && viewerPlate->style().fill.a == 1.f);
    const auto panelX = panel->x(), panelY = panel->y(), panelWidth = panel->width();
    assert(panel->opacity() >= .5f && panel->opacity() < 1 &&
           dispatcher.focusedArea() == info->inputArea());
    auto *dismiss = buttonWithText(*overlay, "Close");
    assert(dismiss);
    assert(controller.handleKey(
        {.sym = XKB_KEY_ISO_Left_Tab, .modifiers = KeyMod::Shift, .pressed = true}));
    assert(dispatcher.focusedArea() == dismiss->inputArea());
    assert(controller.handleKey({.sym = XKB_KEY_Tab, .pressed = true}));
    assert(dispatcher.focusedArea() == info->inputArea());
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    animations.tick(0);
    const float halfway = panel->opacity();
    assert(halfway > .6f && halfway < 1);
    rightClick();
    menu.choose("Info");
    assert(panel->opacity() == halfway);
    root.layout(renderer);
    assert(panel->x() == panelX && panel->y() == panelY && panel->width() == panelWidth);
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    animations.tick(0);
    assert(panel->opacity() == 1);
    for (bool reduced : {false, true}) {
        controller.close();
        rightClick();
        menu.choose("Info");
        assert(panel->opacity() < 1);
        model.settings.reducedMotion = reduced;
        model.settings.fx = reduced ? FxLevel::Full : FxLevel::Off;
        controller.update(800, 600, 1);
        assert(controller.active() && panel->opacity() == 1);
        controller.close();
        rightClick();
        menu.choose("Info");
        assert(panel->opacity() == 1);
        model.settings.reducedMotion = false;
        model.settings.fx = FxLevel::Full;
    }
    controller.close();
    rightClick();
    menu.choose("Info");
    motion.setEnabled(false);
    assert(panel->opacity() == 1);
    motion.setEnabled(true);
    controller.close();
    rightClick();
    menu.choose("Info");
    controller.close();
    animations.tick(0);
    assert(!controller.active() && panel->opacity() == 1 &&
           dispatcher.focusedArea() != info->inputArea() && !dispatcher.pointerCaptured());
    rightClick();
    menu.choose("Info");
    info->textInputApplyEdit({.commitText = "forbidden", .preeditText = {}, .hasCommitText = true});
    assert(info->value() == url);
    info->inputArea()->dispatchKey(XKB_KEY_space, ' ', 0, true);
    assert(info->value() == url);
    info->inputArea()->dispatchKey(XKB_KEY_a, 0, KeyMod::Ctrl, true);
    const auto selection = info->textInputState();
    assert(std::abs(selection.cursor - selection.anchor) == static_cast<int>(url.size()));
    info->inputArea()->dispatchKey(XKB_KEY_c, 0, KeyMod::Ctrl, true);
    assert(clipboard.text == url);
    controller.close();
    area->dispatchKey(XKB_KEY_Return, 0, 0, true);
    assert(controller.active() && controller.modalActive());
    until([&] {
        controller.update(800, 600, 1);
        return controller.ready(42) || !controller.error(42).empty();
    });
    assert(controller.ready(42) && controller.replacesUrl(42) && server.requests == 1);
    assert(controller.handleKey({.sym = XKB_KEY_Escape, .pressed = true}));
    assert(!controller.active());
    view->sync(renderer, 400, 1);
    root.layout(renderer);
    auto *inlinePlate = dynamic_cast<Box *>(view->children().front().get());
    assert(inlinePlate && inlinePlate->style().fill.a == model.settings.opacity);
    assert(!buttonWithText(*view, "View image") && !buttonWithText(*view, "Open player"));
    checkCaption(renderer, *view, url, 120);
    auto *thumbnail = previewImage(*view);
    assert(thumbnail && thumbnail->visible() && thumbnail->hasImage());
    leftClick();
    assert(opened == 2 && controller.active() && controller.ready(42) && server.requests == 1);
    controller.close();
    rightClick();
    menu.choose("Info");
    assert(info->value().starts_with(url));
    assert(info->value().find("Type: Image") != std::string::npos);
    assert(info->value().find("Size: " + std::to_string(body.size()) + " bytes") !=
           std::string::npos);
    assert(info->value().find("Dimensions: 1 × 1") != std::string::npos);
    assert(info->value().find("Duration:") == std::string::npos);
    controller.close();
    const auto pageUrl = server.endpoint + "/page";
    const auto pageInfo = pageUrl + "\n\nReal page\nReal page description\n\nType: Web page";
    view->bind(43, pageUrl, true);
    assert(view->measure(renderer, 400, 1) == 0);
    view->sync(renderer, 400, 1);
    root.layout(renderer);
    assert(!view->visible() && view->height() == 0);
    assert(dispatcher.inputAreaAt(10, 10) != area && server.requests == 1);
    assert(controller.canLoadPreview(43, pageUrl));
    assert(controller.loadPreview(43, pageUrl));
    until([&] {
        controller.update(800, 600, 1);
        return info->visible() && info->value() == pageInfo;
    });
    assert(controller.active() && !controller.replacesUrl(43) && server.requests == 2);
    assert(info->visible() && info->value() == pageInfo);
    assert(dispatcher.focusedArea() == info->inputArea());
    info->inputArea()->dispatchKey(XKB_KEY_a, 0, KeyMod::Ctrl, true);
    const auto pageSelection = info->textInputState();
    assert(std::abs(pageSelection.cursor - pageSelection.anchor) ==
           static_cast<int>(pageInfo.size()));
    info->inputArea()->dispatchKey(XKB_KEY_c, 0, KeyMod::Ctrl, true);
    assert(clipboard.text == pageInfo);
    assert(info->value().find("Size:") == std::string::npos);
    assert(info->value().find("Dimensions:") == std::string::npos);
    controller.close();
    view->sync(renderer, 400, 1);
    root.layout(renderer);
    assert(view->measure(renderer, 400, 1) == 0 && view->height() == 0 && !view->visible());
    assert(dispatcher.inputAreaAt(10, 10) != area);
    assert(!visibleLabelWithText(*view, pageUrl));
    assert(!visibleLabelWithText(*view, "Real page"));
    assert(!controller.canLoadPreview(43, pageUrl));
    for (unsigned i = 0; i < 10; ++i) {
        view->bind(43, pageUrl, true);
        view->sync(renderer, 400, 1);
        controller.update(800, 600, 1);
        assert(view->measure(renderer, 400, 1) == 0 && server.requests == 2);
    }
    bool liveReadable = true;
    view->setReadable([&](std::uint64_t message) {
        assert(message == 42);
        return liveReadable;
    });
    for (const auto choice : {"Info", "Copy Link", "Open Link"}) {
        liveReadable = true;
        view->bind(42, url, true);
        view->sync(renderer, 400, 1);
        rightClick();
        const auto previousCopy = clipboard.text;
        const auto previousOpened = opened;
        liveReadable = false;
        menu.choose(choice);
        assert(!controller.active() && clipboard.text == previousCopy && opened == previousOpened);
        assert(view->measure(renderer, 400, 1) == 0 && server.requests == 2);
    }
    // Keyboard and pointer activation must also consult the caller's current policy.
    view->bind(42, url, true);
    area->dispatchKey(XKB_KEY_Return, 0, 0, true);
    assert(!controller.active() && view->measure(renderer, 400, 1) == 0);
    view->bind(42, url, true);
    leftClick();
    assert(!controller.active() && view->measure(renderer, 400, 1) == 0 && server.requests == 2);
    view->bind(42, url, true);
    leftClick(KeyMod::Ctrl);
    assert(opened == 2 && !controller.active() && view->measure(renderer, 400, 1) == 0);
    liveReadable = true;
    view->bind(42, url, true);
    model.settings.imagePreviews = PreviewMode::Off;
    leftClick(KeyMod::Ctrl);
    assert(opened == 2 && !controller.active() && view->measure(renderer, 400, 1) == 0);
    controller.update(800, 600, 1);
    view->bind(42, url, true);
    assert(view->measure(renderer, 400, 1) == 0 && !controller.replacesUrl(42));
    assert(!controller.openUrl(url) && server.requests == 2);
    root.removeChild(view);
    Input::setTextClipboard(previousClipboard);
    model.settings.transparency = false;
    theme.update(model);
    motion.setSpeed(previousSpeed);
    motion.setEnabled(wasEnabled);
}
} // namespace

void checkMediaPreview() {
    codecs::installImageDecoder();
    const auto previous = std::signal(SIGPIPE, SIG_IGN);
    TempDirectory directory;
    Certificate certificate(directory.path);
    const auto body = imageBody();
    statusDiagnostics(certificate, body);
    proxyPreviews(certificate, body);
    gifConsumers(certificate, false);
    gifConsumers(certificate, true);
    captionConsumers(certificate, body);
    htmlThumbnailConsumers(certificate, body);
    retryCancelledPage(certificate);
    consent(certificate);
    cacheConsumers(certificate, body);
    unpolledConsumers(certificate, body);
    metadataImage(certificate, body);
    unreadableRetirement(certificate, body);
    pointerControls(certificate);
    thumbnailConsumers(certificate, body);
    std::signal(SIGPIPE, previous);
}
