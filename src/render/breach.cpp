#include "breach.hpp"
#include <algorithm>
#include <cmath>
#include <core/files/resource_paths.h>
#include <render/backend/render_backend.h>
#include <render/codecs/codecs.h>
#include <render/core/texture_manager.h>
#include <stdexcept>

namespace blast {
namespace {
using games::Breach;
constexpr int rows = 128, horizon = rows / 2, maxWidth = 5 * rows;
struct Pixel {
    std::uint8_t r, g, b, a = 255;
};
constexpr Pixel ink{13, 14, 25}, teal{78, 239, 222}, gold{255, 180, 51}, red{245, 70, 50};

struct RelayFrame final : RenderExtension {
    TextureManager *manager = nullptr;
    TextureHandle texture;
    std::vector<std::uint8_t> art;
    std::array<Pixel, rows * maxWidth> pixels;
    std::array<float, maxWidth> depth;
    int columns = 0;
    const Breach *owner = nullptr;
    float elapsed = 0;
    bool reduced = false;

    void destroy() override {
        if (texture.valid())
            manager->unload(texture);
        abandon();
    }
    void abandon() noexcept override {
        texture = {};
        owner = nullptr;
    }
    Pixel sample(int tile, int u, int v, int light) const {
        const auto *p = art.data() + 4 * ((tile / 4 * 64 + v) * 256 + tile % 4 * 64 + u);
        return {std::uint8_t(p[0] * light >> 8), std::uint8_t(p[1] * light >> 8),
                std::uint8_t(p[2] * light >> 8), p[3]};
    }
    void rect(int x, int y, int w, int h, Pixel color) {
        for (int j = y; j < y + h; ++j)
            std::fill_n(pixels.begin() + j * columns + x, w, color);
    }
    void sprite(int tile, float center, float top, float size, float z = 0, bool hit = false) {
        const float width = tile == 12 ? size * 2 : size;
        const float left = center - width / 2;
        const int end = std::min(columns, int(std::ceil(left + width)));
        const int bottom = std::min(rows, int(std::ceil(top + size)));
        for (int x = std::max(0, int(std::ceil(left))); x < end; ++x) {
            if (depth[x] < z)
                continue;
            const int u = int((x - left) * 64 / size);
            for (int y = std::max(0, int(std::ceil(top))); y < bottom; ++y) {
                auto p = sample(tile, u, int((y - top) * 64 / size), 256);
                if (p.a < 128)
                    continue;
                p.a = 255;
                if (hit)
                    p.r = 255;
                pixels[y * columns + x] = p;
            }
        }
    }
    void render(const Breach &game) {
        const auto &s = game.scene();
        const float c = std::cos(s.angle), d = std::sin(s.angle);
        const float f = Breach::focal(float(columns) / rows) * rows;
        const int mid = columns / 2;
        const bool flash = !reduced && s.shot > .15f;
        for (int x = 0; x < columns; ++x) {
            const float slope = (x + .5f - mid) / f;
            const float dx = c - slope * d, dy = d + slope * c;
            const auto ray = game.cast(dx, dy);
            depth[x] = ray.depth;
            const float extent = .5f * f / ray.depth;
            const int top = std::max(0, int(horizon - extent + .5f));
            const int light = std::clamp(int(273 - 19 * ray.depth) - (ray.side ? 38 : 0) + (flash ? 32 : 0), 86, 256);
            for (int y = top; y < rows - top; ++y) {
                const int v = int(32 + (y + .5f - horizon) * 32 / extent);
                pixels[y * columns + x] = sample(ray.tile, int(ray.u * 64), v, light);
            }
            for (int y = 0; y < top; ++y) {
                const float distance = f / (rows - 2 * y - 1);
                const int u = int((s.x + distance * dx) * 64) & 63;
                const int v = int((s.y + distance * dy) * 64) & 63;
                const int shade = std::max(38, int(226 - 25 * distance));
                pixels[(rows - y - 1) * columns + x] = sample(2, u, v, shade);
                pixels[y * columns + x] = sample(2, v, u, shade / 2);
            }
        }
        struct Sprite { float z, x, top, size; int tile; bool hit; };
        std::array<Sprite, Breach::enemyCount + std::tuple_size_v<decltype(s.supplies)>> objects;
        unsigned count = 0;
        const auto add = [&](float x, float y, int tile, bool hit) {
            x -= s.x;
            y -= s.y;
            const float z = x * c + y * d;
            if (z <= .1f)
                return;
            const float scale = f / z, size = (tile >= 8 ? .46f : .82f) * scale;
            const float center = mid + (y * c - x * d) * scale;
            if (center + size / 2 > 0 && center - size / 2 < columns)
                objects[count++] = {z, center, horizon + .41f * scale - size, size, tile, hit};
        };
        for (const auto &e : s.enemies)
            add(e.x, e.y, !e.health ? 6 : e.attack ? 5 : 4, e.hurt > 0);
        for (const auto &item : s.supplies)
            if (!item.taken)
                add(item.x, item.y, 8 + int(item.type), false);
        std::sort(objects.begin(), objects.begin() + count, [](auto a, auto b) { return a.z > b.z; });
        for (unsigned i = 0; i < count; ++i) {
            const auto &o = objects[i];
            sprite(o.tile, o.x, o.top, o.size, o.z, o.hit);
        }
        const float kick = reduced ? 0 : std::max(0.f, s.shot - .09f) * 50;
        const float gun = mid + (reduced ? 0 : 4 * std::sin(s.stride));
        if (flash)
            sprite(11, gun, 70, 30);
        sprite(12, gun, 79 + kick, 52);
        for (int offset : {-6, 3}) {
            rect(mid + offset, horizon, 4, 1, s.hit ? gold : teal);
            rect(mid, horizon + offset, 1, 4, s.hit ? gold : teal);
        }
        rect(4, 4, 36, 30, ink);
        for (int y = 0; y < int(Breach::map.size()); ++y)
            for (int x = 0; x < int(Breach::map[y].size()); ++x)
                if (Breach::map[y][x] != '.')
                    rect(6 + x * 2, 6 + y * 2, 2, 2, {82, 91, 109});
        rect(5, 25, 4, 4, s.key ? teal : red);
        if (!s.key)
            rect(31, 9, 4, 4, gold);
        const int px = 6 + int(s.x * 2), py = 6 + int(s.y * 2);
        rect(px - 1, py - 1, 3, 3, teal);
        rect(px + int(std::round(c * 3)), py + int(std::round(d * 3)), 1, 1, {255, 255, 255});
        for (int x : {6, columns - 56})
            rect(x, 117, 50, 6, ink);
        rect(7, 118, 48 * s.health / 100, 4, red);
        rect(columns - 55, 118, s.ammo, 4, teal);
        sprite(8, 14, 99, 17);
        sprite(9, columns - 15, 99, 17);
        if (s.key)
            sprite(10, columns - 35, 99, 17);
        if (s.hurt || s.pickup) {
            const auto color = s.hurt ? red : gold;
            const int edge = reduced ? 1 : 3;
            rect(0, 0, columns, edge, color);
            rect(0, rows - edge, columns, edge, color);
        }
    }
    void update(RenderBackend &backend, const Breach &game, float aspect, bool quiet) {
        const int width = 2 * std::clamp(int(horizon * aspect + .5f), horizon, maxWidth / 2);
        if (owner == &game && game.scene().elapsed == elapsed && columns == width && reduced == quiet)
            return;
        if (art.empty()) {
            const auto path = paths::assetPath("games/breach/vault.png");
            auto image = codecs::loadImageFile(path.string());
            if (!image || image->width != 256 || image->height != 256)
                throw std::runtime_error("Invalid Relay Below atlas: " + path.string());
            art = std::move(image->rgba);
        }
        manager = &backend.textureManager();
        columns = width;
        reduced = quiet;
        render(game);
        const auto *data = reinterpret_cast<const std::uint8_t *>(pixels.data());
        if (texture.valid() && texture.width == columns) {
            if (!manager->updateSubImage(texture, data, 0, 0, columns, rows, TextureDataFormat::Rgba))
                throw std::runtime_error("Cannot update Relay Below canvas");
        } else {
            if (texture.valid())
                manager->unload(texture);
            texture = manager->loadFromPixels(data, columns, rows, TextureDataFormat::Rgba, TextureFilter::Nearest);
            if (!texture.valid())
                throw std::runtime_error("Cannot create Relay Below canvas");
        }
        elapsed = game.scene().elapsed;
        owner = &game;
    }
};
}

void BreachPaint::setScene(const Breach *game, bool reducedMotion) {
    game_ = game;
    reduced_ = reducedMotion;
    markPaintDirty();
}

void BreachPaint::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    if (!game_ || context.width <= 0 || context.height <= 0 || context.opacity <= 0)
        return;
    auto &frame = backend.extension<RelayFrame>();
    frame.update(backend, *game_, context.width / context.height, reduced_);
    RenderImageDraw image;
    image.texture = frame.texture.id;
    image.surfaceWidth = context.surfaceWidth;
    image.surfaceHeight = context.surfaceHeight;
    image.width = context.width;
    image.height = context.height;
    image.opacity = context.opacity;
    image.transform = context.transform;
    backend.drawImage(image);
}

}
