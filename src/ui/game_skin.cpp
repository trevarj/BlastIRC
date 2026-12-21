#include "game_skin.hpp"
#include <algorithm>
#include <array>
#include <core/files/resource_paths.h>
#include <memory>
#include <render/backend/render_backend.h>
#include <render/codecs/codecs.h>
#include <render/core/texture_manager.h>
#include <render/scene/input_area.h>
#include <render/text/font_registry.h>
#include <stdexcept>
#include <ui/controls/button.h>
#include <ui/controls/label.h>

namespace blast {
namespace {
constexpr int atlasWidth = 896, rowHeight = 128, skinCount = 8;
constexpr auto palettes = std::to_array<std::array<std::uint32_t, 4>>({
    {0xfff0d7, 0xe2c1a0, 0xffb565, 0xff8b79},
    {0xecfaff, 0xb7d8ed, 0x9be8ff, 0xffca75},
    {0xffe6dc, 0xe1b4ae, 0xff956b, 0xff786b},
    {0xffe8fd, 0xe4b6ec, 0xfa9dec, 0xffb981},
    {0xfff2c7, 0xd9c38b, 0xffd457, 0xff9871},
    {0xe4fff6, 0xa2d7cf, 0x80f6d4, 0xffc686},
    {0xf4f0ff, 0xcbbaf4, 0xd2a1ff, 0xffa4a4},
    {0xfff5dc, 0xddc69f, 0xffdc89, 0xff9175},
});
static_assert(palettes.size() == skinCount && static_cast<int>(GameSkin::Glassfall) + 1 == skinCount);
static_assert(2 + 28 * (static_cast<int>(GameGlyph::Flame) - 1) + 24 <= atlasWidth);

struct AtlasGpu final : RenderExtension {
    TextureHandle texture;
    TextureManager *manager = nullptr;

    void initialize(RenderBackend &backend) {
        if (texture.valid())
            return;
        const auto path = paths::assetPath("games/ui/chrome.png");
        auto image = codecs::loadImageFile(path.string());
        if (!image || image->width != atlasWidth || image->height != rowHeight * skinCount)
            throw std::runtime_error("Invalid game UI atlas: " + path.string());
        auto &rgba = image->rgba;
        for (std::size_t i = 0; i < rgba.size(); i += 4) {
            const unsigned alpha = rgba[i + 3];
            for (int c = 0; c < 3; ++c)
                rgba[i + c] = (rgba[i + c] * alpha + 127) / 255;
        }
        manager = &backend.textureManager();
        texture = manager->loadFromPixels(rgba.data(), image->width, image->height, TextureDataFormat::Rgba);
        if (!texture.valid())
            throw std::runtime_error("Cannot upload game UI atlas: " + path.string());
    }

    void destroy() override {
        if (texture.valid())
            manager->unload(texture);
        abandon();
    }
    void abandon() noexcept override {
        texture = {};
        manager = nullptr;
    }
};

struct Tile {
    int x, y, w, h, cap;
};

void applyFont(Label &label, const TextFont &face, float size) {
    const auto &current = label.font();
    if (current.family != face.family)
        label.setFontFamily(face.family);
    if (current.weight != face.weight)
        label.setFontWeight(face.weight);
    if (current.features != face.features)
        label.setFontFeatures(face.features);
    if (label.fontSize() != size)
        label.setFontSize(size);
}

Tile panel(GamePatch patch, int state) {
    switch (patch) {
    case GamePatch::Header: return {2, 2, 252, 42, 48};
    case GamePatch::Footer: return {258, 2, 252, 42, 48};
    case GamePatch::Badge: return {514, 2, 126, 42, 24};
    case GamePatch::Key: return {2 + 104 * state, 50, 100, 42, 16};
    case GamePatch::Glyph: break;
    }
    return {};
}
} // namespace

const TextFont &gameFont(GameSkin) {
    static const TextFont face = [] {
        text::registerFontFile(paths::assetPath("games/ui/BlastCabinet-Regular.ttf"));
        return TextFont{.weight = FontWeight::Normal,
                        .family = "Blast Cabinet, DejaVu Sans, Noto Sans Symbols 2, Noto Color Emoji, sans-serif",
                        .features = "tnum"};
    }();
    return face;
}

Color gameInk(GameSkin skin, GameInk ink) {
    return rgbHex(palettes[static_cast<unsigned>(skin)][static_cast<unsigned>(ink)]);
}

void gameLabel(Label &label, GameSkin skin, float fontSize, GameInk ink) {
    applyFont(label, gameFont(skin), fontSize);
    label.setColor(gameInk(skin, ink));
}

void styleGameButton(Button &button, GameSkin skin, float fontSize, GameGlyph glyph) {
    if (auto *label = button.label())
        applyFont(*label, gameFont(skin), fontSize);
    GameChrome *chrome = nullptr;
    for (const auto &child : button.children()) {
        auto *art = dynamic_cast<GameChrome *>(child.get());
        if (art && art->button_ == &button) {
            chrome = art;
            chrome->setGlyph(glyph);
            if (chrome->skin_ == skin)
                return;
            chrome->setSkin(skin);
            break;
        }
    }
    const auto ink = [&](GameInk role) {
        return Button::ButtonStateColors{clearColorSpec(), clearColorSpec(), fixedColorSpec(gameInk(skin, role))};
    };
    button.setCustomPalette({.normal = ink(GameInk::Primary), .hover = ink(GameInk::Accent),
                             .pressed = ink(GameInk::Warning), .disabled = ink(GameInk::Muted),
                             .selected = ink(GameInk::Accent)});
    if (!chrome) {
        auto art = std::make_unique<GameChrome>(skin, GamePatch::Key, glyph);
        art->button_ = &button;
        art->setParticipatesInLayout(false);
        art->setZIndex(-1);
        button.addChild(std::move(art));
    }
}

void setGameButtonSelected(Button &button, bool selected) {
    button.setSelected(selected);
    for (const auto &child : button.children()) {
        auto *art = dynamic_cast<GameChrome *>(child.get());
        if (!art || art->button_ != &button)
            continue;
        if (art->selected_ != selected) {
            art->selected_ = selected;
            art->markPaintDirty();
        }
        break;
    }
}

GameChrome::GameChrome(GameSkin skin, GamePatch patch, GameGlyph glyph)
    : skin_(skin), patch_(patch), glyph_(glyph) {
    setHitTestVisible(false);
}

void GameChrome::setSkin(GameSkin skin) {
    if (skin_ != skin) {
        skin_ = skin;
        markPaintDirty();
    }
}

void GameChrome::setGlyph(GameGlyph glyph) {
    if (glyph_ != glyph) {
        glyph_ = glyph;
        markPaintDirty();
    }
}

void GameChrome::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    const float w = button_ ? button_->width() : context.width;
    const float h = button_ ? button_->height() : context.height;
    if (w <= 0 || h <= 0 || context.opacity <= 0 || (patch_ == GamePatch::Glyph && glyph_ == GameGlyph::None))
        return;
    auto &gpu = backend.extension<AtlasGpu>();
    gpu.initialize(backend);
    const int row = static_cast<int>(skin_) * rowHeight;
    const auto draw = [&](Tile tile, float x, float y, float width, float height) {
        if (width <= 0 || height <= 0)
            return;
        backend.drawGlyph({.texture = gpu.texture.id,
                           .surfaceWidth = context.surfaceWidth, .surfaceHeight = context.surfaceHeight,
                           .width = width, .height = height,
                           .u0 = (tile.x + .5f) / atlasWidth, .v0 = (tile.y + row + .5f) / (rowHeight * skinCount),
                           .u1 = (tile.x + tile.w - .5f) / atlasWidth,
                           .v1 = (tile.y + row + tile.h - .5f) / (rowHeight * skinCount),
                           .opacity = context.opacity,
                           .transform = context.transform * Mat3::translation(x, y)});
    };
    if (patch_ != GamePatch::Glyph) {
        const bool selected = button_ && selected_ && button_->enabled();
        const int state = !button_ ? 0 : !button_->enabled() ? 3 : button_->pressed() ? 2
                         : button_->inputArea()->focused() ? 4 : selected ? 5 : button_->hovered() ? 1 : 0;
        const auto tile = panel(patch_, state);
        const float side = std::min(w * .5f, tile.cap * h / tile.h);
        draw({tile.x, tile.y, tile.cap, tile.h, 0}, 0, 0, side, h);
        draw({tile.x + tile.cap, tile.y, tile.w - 2 * tile.cap, tile.h, 0}, side, 0, w - 2 * side, h);
        draw({tile.x + tile.w - tile.cap, tile.y, tile.cap, tile.h, 0}, w - side, 0, side, h);
        if (selected && state != 5)
            draw({2 + 104 * 5 + 41, 79, 18, 11, 0}, w * .5f - .17f * h, .77f * h,
                 .34f * h, .21f * h);
    }
    if (glyph_ == GameGlyph::None)
        return;
    const Tile icon{2 + 28 * (static_cast<int>(glyph_) - 1), 100, 24, 24, 0};
    const float size = std::min(w, h) * (patch_ == GamePatch::Glyph ? 1.f : .53f);
    float x = (w - size) / 2;
    if (button_ && button_->label() && button_->label()->visible()) {
        const float free = button_->label()->x();
        if (free < size + 2)
            return;
        x = (free - size) / 2;
    } else if (patch_ != GamePatch::Glyph && !button_) {
        x = .18f * h;
    }
    draw(icon, x, (h - size) / 2, size, size);
}

} // namespace blast
