#include "chat_games.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace blast::games {
namespace {
constexpr double stepSeconds = 1. / 30.;
constexpr std::uint8_t fireLifetime = 45, steamLifetime = 75, lavaPeriod = 3;
constexpr std::uint8_t fuseTicks = 18, fuseMask = 31, chainShift = 5, maxChainDepth = 3;
constexpr int blastRadius = 7, blastsPerStep = 8, fixtureBinSize = 16;
constexpr std::size_t maxFixtures = 4096;

Rect clipped(Rect r, float width, float height) {
    const float left = std::clamp(r.x, 0.f, width), top = std::clamp(r.y, 0.f, height);
    const float right = std::clamp(r.x + r.width, 0.f, width);
    const float bottom = std::clamp(r.y + r.height, 0.f, height);
    return {left, top, std::max(0.f, right - left), std::max(0.f, bottom - top)};
}

bool equal(Pixel a, Pixel b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; }
Pixel particle(Material material) { return {static_cast<std::uint8_t>(material), 0, 0, 255}; }
} // namespace

struct Glassfall::Impl {
    int columns, rows;
    float width, height, cellWidth, cellHeight;
    struct FixtureCells {
        int x0, y0, x1, y1;
        GlassfallSubstrate substrate;
    };
    std::vector<Pixel> pixels;
    std::vector<std::uint16_t> obstacles;
    std::vector<std::uint32_t> visited;
    std::vector<int> queue, surface;
    std::uint32_t visitTag = 0;
    int fixtureBinColumns;
    std::vector<std::vector<std::uint16_t>> fixtureBins;
    std::vector<FixtureCells> fixtureCells;
    std::vector<GlassfallFixtureState> fixtureStates;
    double accumulator = 0;
    bool moving = false, alternate = false;
    int left, top, right = 0, bottom = 0;

    Impl(float w, float h, std::span<const GlassfallFixture> fixtures, float requested)
        : columns(std::clamp(int(std::ceil(w / std::max(requested, 1.f))), 1, 256)),
          rows(std::clamp(int(std::ceil(h / std::max(requested, 1.f))), 1, 256)), width(w),
          height(h), cellWidth(w / columns), cellHeight(h / rows), pixels(columns * rows),
          obstacles(columns * rows),
          fixtureBinColumns((columns + fixtureBinSize - 1) / fixtureBinSize),
          fixtureBins(fixtureBinColumns * ((rows + fixtureBinSize - 1) / fixtureBinSize)),
          left(columns), top(rows) {
        fixtures = fixtures.first(std::min(fixtures.size(), maxFixtures));
        fixtureCells.reserve(fixtures.size());
        fixtureStates.reserve(fixtures.size());
        for (const auto &fixture : fixtures) {
            const auto r = clipped(fixture.bounds, width, height);
            const int x0 = std::clamp(int(std::floor(r.x / cellWidth)), 0, columns);
            const int x1 = std::clamp(int(std::ceil((r.x + r.width) / cellWidth)), 0, columns);
            const int y0 = std::clamp(int(std::floor(r.y / cellHeight)), 0, rows);
            const int y1 = std::clamp(int(std::ceil((r.y + r.height) / cellHeight)), 0, rows);
            fixtureCells.push_back(
                {x0, y0, r.width > 0 ? x1 : x0, r.height > 0 ? y1 : y0, fixture.substrate});
            fixtureStates.push_back({fixture.id});
            const auto &cells = fixtureCells.back();
            addObstacle(cells, 1);
            if (cells.x0 < cells.x1 && cells.y0 < cells.y1)
                for (int by = cells.y0 / fixtureBinSize; by <= (cells.y1 - 1) / fixtureBinSize;
                     ++by)
                    for (int bx = cells.x0 / fixtureBinSize; bx <= (cells.x1 - 1) / fixtureBinSize;
                         ++bx)
                        fixtureBins[by * fixtureBinColumns + bx].push_back(
                            std::uint16_t(fixtureStates.size() - 1));
        }
    }
    void addObstacle(const FixtureCells &fixture, int delta) {
        for (int y = fixture.y0; y < fixture.y1; ++y)
            for (int x = fixture.x0; x < fixture.x1; ++x)
                obstacles[y * columns + x] += delta;
    }
    bool igniteAt(int x, int y) {
        if (x < 0 || x >= columns || y < 0 || y >= rows || !obstacles[y * columns + x])
            return false;
        bool changed = false;
        const auto &bin =
            fixtureBins[(y / fixtureBinSize) * fixtureBinColumns + x / fixtureBinSize];
        for (const auto i : bin) {
            const auto &r = fixtureCells[i];
            auto &state = fixtureStates[i];
            if (!state.destroyed && !state.burning && x >= r.x0 && x < r.x1 && y >= r.y0 &&
                y < r.y1) {
                state.burning = true;
                changed = true;
            }
        }
        return changed;
    }
    void destroy(std::size_t i) {
        auto &state = fixtureStates[i];
        if (state.destroyed)
            return;
        addObstacle(fixtureCells[i], -1);
        state.integrity = 0;
        state.burning = false;
        state.destroyed = true;
    }
    void dirty(int x, int y) {
        left = std::min(left, x);
        top = std::min(top, y);
        right = std::max(right, x + 1);
        bottom = std::max(bottom, y + 1);
    }
    bool valid(int x, int y) const {
        return x >= 0 && x < columns && y >= 0 && y < rows && !obstacles[y * columns + x];
    }
    bool vacant(int x, int y) const { return valid(x, y) && !pixels[y * columns + x].a; }
    bool is(int x, int y, Material type) const {
        return valid(x, y) && pixels[y * columns + x].r == static_cast<std::uint8_t>(type);
    }
    bool near(int x, int y, Material type) const {
        return is(x - 1, y, type) || is(x + 1, y, type) || is(x, y - 1, type) || is(x, y + 1, type);
    }
    void set(int x, int y, Pixel value) {
        auto &old = pixels[y * columns + x];
        if (!equal(old, value)) {
            old = value;
            dirty(x, y);
        }
    }
    void move(int x, int y, int tx, int ty) {
        auto source = pixels[y * columns + x];
        auto destination = pixels[ty * columns + tx];
        source.b = 1;
        if (destination.a)
            destination.b = 1;
        set(x, y, destination);
        set(tx, ty, source);
    }
    bool igniteBomb(int x, int y, unsigned depth) {
        if (depth > maxChainDepth || !is(x, y, Material::TNT))
            return false;
        auto &bomb = pixels[y * columns + x];
        if (bomb.g)
            return false;
        bomb.g = std::uint8_t((depth << chainShift) | 1);
        bomb.b = 1;
        dirty(x, y);
        return true;
    }
    void explode(int cx, int cy, unsigned depth) {
        for (std::size_t i = 0; i < fixtureCells.size(); ++i) {
            const auto &r = fixtureCells[i];
            if (fixtureStates[i].destroyed || r.x0 == r.x1 || r.y0 == r.y1)
                continue;
            const int dx = std::max({r.x0 - cx, 0, cx - (r.x1 - 1)});
            const int dy = std::max({r.y0 - cy, 0, cy - (r.y1 - 1)});
            if (dx * dx + dy * dy <= blastRadius * blastRadius)
                destroy(i);
        }
        for (int y = std::max(0, cy - blastRadius); y <= std::min(rows - 1, cy + blastRadius); ++y)
            for (int x = std::max(0, cx - blastRadius);
                 x <= std::min(columns - 1, cx + blastRadius); ++x) {
                const int dx = x - cx, dy = y - cy;
                if (dx * dx + dy * dy > blastRadius * blastRadius)
                    continue;
                auto &cell = pixels[y * columns + x];
                if (!cell.a || cell.b)
                    continue;
                const auto type = static_cast<Material>(cell.r);
                if (type == Material::TNT) {
                    igniteBomb(x, y, depth + 1);
                    continue;
                }
                if (type != Material::Sand && type != Material::Water && type != Material::Oil &&
                    type != Material::Steam && type != Material::Fire && type != Material::Lava)
                    continue;
                const int sx = (dx > 0) - (dx < 0), sy = (dy > 0) - (dy < 0);
                if ((sx || sy) && vacant(x + sx, y + sy))
                    move(x, y, x + sx, y + sy);
                else if (sx && vacant(x + sx, y))
                    move(x, y, x + sx, y);
                else if (sy && vacant(x, y + sy))
                    move(x, y, x, y + sy);
            }
    }
    bool equalizeWater() {
        if (visited.empty()) {
            visited.resize(pixels.size());
            queue.reserve(pixels.size());
            surface.reserve(pixels.size());
        }
        if (++visitTag == 0) {
            std::ranges::fill(visited, 0);
            ++visitTag;
        }
        bool changed = false;
        int remaining = 16;
        constexpr std::pair<int, int> neighbors[]{{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for (int start = 0; start < int(pixels.size()) && remaining > 0; ++start) {
            if (visited[start] == visitTag || pixels[start].r != std::uint8_t(Material::Water))
                continue;
            queue.clear();
            surface.clear();
            queue.push_back(start);
            visited[start] = visitTag;
            for (std::size_t next = 0; next < queue.size(); ++next) {
                const int index = queue[next], x = index % columns, y = index / columns;
                if (y == 0 || vacant(x, y - 1))
                    surface.push_back(index);
                for (const auto &[dx, dy] : neighbors) {
                    const int nx = x + dx, ny = y + dy;
                    if (!is(nx, ny, Material::Water))
                        continue;
                    const int neighbor = ny * columns + nx;
                    if (visited[neighbor] != visitTag) {
                        visited[neighbor] = visitTag;
                        queue.push_back(neighbor);
                    }
                }
            }
            for (int transfer = 0; transfer < 8 && remaining > 0; ++transfer) {
                int high = -1, low = -1;
                for (const int index : surface) {
                    if (index < 0 || pixels[index].r != std::uint8_t(Material::Water))
                        continue;
                    const int x = index % columns, y = index / columns;
                    if (y > 0 && vacant(x, y - 1) && (low < 0 || y > low / columns))
                        low = index;
                    if (!is(x, y + 1, Material::Water) ||
                        (is(x - 1, y, Material::Water) && !is(x - 1, y + 1, Material::Water)) ||
                        (is(x + 1, y, Material::Water) && !is(x + 1, y + 1, Material::Water)))
                        continue;
                    if (high < 0 || y < high / columns)
                        high = index;
                }
                if (high < 0 || low < 0 || low / columns - high / columns < 2)
                    break;
                const int tx = low % columns, ty = low / columns - 1;
                auto pixel = pixels[high];
                pixel.b = 0;
                set(high % columns, high / columns, {});
                set(tx, ty, pixel);
                visited[ty * columns + tx] = visitTag;
                --remaining;
                changed = true;
            }
        }
        return changed;
    }
    bool step() {
        bool changed = false, hasWater = false;
        int detonations = 0;
        for (std::size_t i = 0; i < fixtureStates.size(); ++i) {
            auto &state = fixtureStates[i];
            if (!state.burning)
                continue;
            const auto substrate = fixtureCells[i].substrate;
            const int loss = substrate == GlassfallSubstrate::Paper   ? 13
                             : substrate == GlassfallSubstrate::Photo ? 8
                                                                      : 5;
            if (state.integrity <= loss)
                destroy(i);
            else
                state.integrity -= loss;
            changed = true;
        }
        alternate = !alternate;
        constexpr std::pair<int, int> neighbors[]{{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        const auto react = [&](int x, int y, Material target, Material product) {
            for (const auto &[dx, dy] : neighbors)
                if (is(x + dx, y + dy, target)) {
                    auto replacement = particle(product);
                    replacement.b = 1;
                    set(x + dx, y + dy, replacement);
                    return true;
                }
            return false;
        };
        for (int y = rows - 1; y >= 0; --y) {
            std::array<int, 256> leftAir, rightAir, leftWater, rightWater;
            bool haveOutlets = false;
            const auto outlets = [&](bool reverse, auto &air, auto &water) {
                int nearestAir = -1, nearestWater = -1;
                for (int i = 0; i < columns; ++i) {
                    const int x = reverse ? columns - 1 - i : i;
                    if (vacant(x, y)) {
                        if (vacant(x, y + 1))
                            nearestAir = nearestWater = x;
                        else if (is(x, y + 1, Material::Oil))
                            nearestWater = x;
                        air[x] = nearestAir;
                        water[x] = nearestWater;
                    } else {
                        air[x] = nearestAir;
                        water[x] = nearestWater;
                        nearestAir = nearestWater = -1;
                    }
                }
            };
            for (int i = 0; i < columns; ++i) {
                const int x = alternate ? i : columns - 1 - i;
                auto &cell = pixels[y * columns + x];
                if (!cell.a || cell.b)
                    continue;
                const auto type = static_cast<Material>(cell.r);
                if (type == Material::Sand) {
                    const auto open = [&](int tx, int ty) {
                        return vacant(tx, ty) || is(tx, ty, Material::Water) ||
                               is(tx, ty, Material::Oil) || is(tx, ty, Material::Steam);
                    };
                    const int direction = ((x + y + int(alternate)) & 1) ? 1 : -1;
                    int tx = x;
                    if (!open(x, y + 1)) {
                        if (open(x + direction, y + 1))
                            tx = x + direction;
                        else if (open(x - direction, y + 1))
                            tx = x - direction;
                        else
                            continue;
                    }
                    move(x, y, tx, y + 1);
                    changed = true;
                } else if (type == Material::Water || type == Material::Oil ||
                           type == Material::Lava) {
                    hasWater |= type == Material::Water;
                    if (type == Material::Water && react(x, y, Material::Lava, Material::Stone)) {
                        auto steam = particle(Material::Steam);
                        steam.b = 1;
                        set(x, y, steam);
                        changed = true;
                        continue;
                    }
                    if (type == Material::Lava && react(x, y, Material::Water, Material::Steam)) {
                        set(x, y, particle(Material::Stone));
                        changed = true;
                        continue;
                    }
                    if (type == Material::Oil &&
                        (near(x, y, Material::Fire) || near(x, y, Material::Lava))) {
                        auto flame = particle(Material::Fire);
                        flame.b = 1;
                        set(x, y, flame);
                        changed = true;
                        continue;
                    }
                    if (type == Material::Water) {
                        for (const auto &[dx, dy] : neighbors)
                            if (is(x + dx, y + dy, Material::Fire)) {
                                set(x + dx, y + dy, {});
                                changed = true;
                            }
                    } else if (type == Material::Lava) {
                        while (react(x, y, Material::Wood, Material::Fire))
                            changed = true;
                        while (react(x, y, Material::Oil, Material::Fire))
                            changed = true;
                        while (react(x, y, Material::Ice, Material::Water))
                            changed = true;
                        for (const auto &[dx, dy] : neighbors) {
                            changed |= igniteAt(x + dx, y + dy);
                            changed |= igniteBomb(x + dx, y + dy, 0);
                        }
                    }
                    if (type == Material::Oil && is(x, y - 1, Material::Water)) {
                        move(x, y, x, y - 1);
                        changed = true;
                        continue;
                    }
                    const auto open = [&](int tx, int ty) {
                        return vacant(tx, ty) ||
                               (type == Material::Water && is(tx, ty, Material::Oil));
                    };
                    const int direction = x < columns / 2 ? -1 : 1;
                    int tx = x, ty = y;
                    if (open(x, y + 1))
                        ++ty;
                    else if (open(x + direction, y + 1)) {
                        tx += direction;
                        ++ty;
                    } else if (open(x - direction, y + 1)) {
                        tx -= direction;
                        ++ty;
                    } else {
                        if (!haveOutlets) {
                            outlets(false, leftAir, leftWater);
                            outlets(true, rightAir, rightWater);
                            haveOutlets = true;
                        }
                        const auto outlet = [&](int side) {
                            if (!vacant(x + side, y))
                                return columns + 1;
                            const auto &nearest = type == Material::Water
                                                      ? (side < 0 ? leftWater : rightWater)
                                                      : (side < 0 ? leftAir : rightAir);
                            const int target = nearest[x];
                            return target < 0 ? columns + 1 : std::abs(target - x);
                        };
                        const int preferred = outlet(direction);
                        const int opposite = outlet(-direction);
                        if (preferred <= columns || opposite <= columns) {
                            const int side = preferred <= opposite ? direction : -direction;
                            const int distance = std::min(preferred, opposite);
                            const int reach =
                                type == Material::Water && distance > 4 ? std::min(distance, 8) : 1;
                            for (int step = 1; step <= reach && vacant(x + side * step, y); ++step)
                                tx = x + side * step;
                        } else if (vacant(x + direction, y))
                            tx += direction;
                    }
                    if (tx != x || ty != y) {
                        if (type == Material::Lava && ++cell.g < lavaPeriod) {
                            dirty(x, y);
                        } else {
                            cell.g = 0;
                            move(x, y, tx, ty);
                        }
                        changed = true;
                    }
                } else if (type == Material::TNT) {
                    if (!cell.g && (near(x, y, Material::Fire) || near(x, y, Material::Lava))) {
                        cell.g = 1;
                        dirty(x, y);
                    }
                    if (!cell.g)
                        continue;
                    const unsigned depth = cell.g >> chainShift;
                    if ((cell.g & fuseMask) >= fuseTicks) {
                        if (detonations < blastsPerStep) {
                            ++detonations;
                            set(x, y, {});
                            explode(x, y, depth);
                        }
                    } else {
                        ++cell.g;
                        dirty(x, y);
                    }
                    changed = true;
                } else if (type == Material::Fire || type == Material::Steam) {
                    if (type == Material::Fire && near(x, y, Material::Water)) {
                        set(x, y, {});
                        changed = true;
                        continue;
                    }
                    if (type == Material::Steam &&
                        (near(x, y, Material::Ice) || cell.g + 1 >= steamLifetime)) {
                        auto water = particle(Material::Water);
                        water.b = 1;
                        set(x, y, water);
                        changed = true;
                        continue;
                    }
                    if (type == Material::Fire && cell.g + 1 >= fireLifetime) {
                        set(x, y, {});
                        changed = true;
                        continue;
                    }
                    if (type == Material::Fire) {
                        while (react(x, y, Material::Wood, Material::Fire))
                            changed = true;
                        while (react(x, y, Material::Oil, Material::Fire))
                            changed = true;
                        while (react(x, y, Material::Ice, Material::Water))
                            changed = true;
                        for (const auto &[dx, dy] : neighbors) {
                            changed |= igniteAt(x + dx, y + dy);
                            changed |= igniteBomb(x + dx, y + dy, 0);
                        }
                    }
                    ++cell.g;
                    dirty(x, y);
                    changed = true;
                    const int direction = ((x + y + int(alternate)) & 1) ? 1 : -1;
                    int tx = x;
                    if (!vacant(x, y - 1)) {
                        if (vacant(x + direction, y - 1))
                            tx = x + direction;
                        else if (vacant(x - direction, y - 1))
                            tx = x - direction;
                        else
                            continue;
                    }
                    move(x, y, tx, y - 1);
                }
            }
        }
        for (auto &cell : pixels)
            cell.b = 0;
        if (hasWater)
            changed |= equalizeWater();
        moving = changed;
        return changed;
    }
};

Glassfall::Glassfall(float width, float height, std::span<const GlassfallFixture> fixtures,
                     float cellSize)
    : impl_(std::make_unique<Impl>(std::max(width, 1.f), std::max(height, 1.f), fixtures,
                                   cellSize)) {}
Glassfall::~Glassfall() = default;
Glassfall::Glassfall(Glassfall &&) noexcept = default;
Glassfall &Glassfall::operator=(Glassfall &&) noexcept = default;
int Glassfall::columns() const { return impl_->columns; }
int Glassfall::rows() const { return impl_->rows; }
float Glassfall::cellWidth() const { return impl_->cellWidth; }
float Glassfall::cellHeight() const { return impl_->cellHeight; }
std::span<const Pixel> Glassfall::pixels() const { return impl_->pixels; }
std::span<const GlassfallFixtureState> Glassfall::fixtures() const { return impl_->fixtureStates; }
bool Glassfall::obstacle(int column, int row) const {
    return column >= 0 && column < impl_->columns && row >= 0 && row < impl_->rows &&
           impl_->obstacles[row * impl_->columns + column];
}
void Glassfall::stroke(Point from, Point to, float radius, Material material, bool erase) {
    paint(from, to, radius, material, erase ? Brush::Erase : Brush::Paint);
}
std::size_t Glassfall::pour(Point from, Point to, float radius, Material material) {
    return paint(from, to, radius, material, Brush::Pour);
}
std::size_t Glassfall::drain(Point from, Point to, float radius, Material material) {
    return paint(from, to, radius, material, Brush::Drain);
}
std::size_t Glassfall::paint(Point from, Point to, float radius, Material material, Brush mode) {
    auto &s = *impl_;
    const bool erase = mode == Brush::Erase || mode == Brush::Drain;
    std::size_t count = 0;
    radius = std::max(radius, std::min(s.cellWidth, s.cellHeight) * .5f);
    const float left = std::min(from.x, to.x) - radius, right = std::max(from.x, to.x) + radius;
    const float top = std::min(from.y, to.y) - radius, bottom = std::max(from.y, to.y) + radius;
    if (right < 0 || bottom < 0 || left >= s.width || top >= s.height)
        return 0;
    const int x0 = std::clamp(int(std::floor(left / s.cellWidth)), 0, s.columns - 1);
    const int x1 = std::clamp(int(std::floor(right / s.cellWidth)), 0, s.columns - 1);
    const int y0 = std::clamp(int(std::floor(top / s.cellHeight)), 0, s.rows - 1);
    const int y1 = std::clamp(int(std::floor(bottom / s.cellHeight)), 0, s.rows - 1);
    const float vx = to.x - from.x, vy = to.y - from.y, length2 = vx * vx + vy * vy;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            const float px = (x + .5f) * s.cellWidth, py = (y + .5f) * s.cellHeight;
            const float t =
                length2 > 0
                    ? std::clamp(((px - from.x) * vx + (py - from.y) * vy) / length2, 0.f, 1.f)
                    : 0.f;
            const float dx = px - (from.x + vx * t), dy = py - (from.y + vy * t);
            if (dx * dx + dy * dy > radius * radius)
                continue;
            if (s.obstacles[y * s.columns + x]) {
                if (!erase && (material == Material::Fire || material == Material::Lava) &&
                    s.igniteAt(x, y))
                    s.moving = true;
                continue;
            }
            auto &pixel = s.pixels[y * s.columns + x];
            if (mode == Brush::Pour && pixel.a) {
                if (pixel.r != std::uint8_t(Material::Water) ||
                    (material != Material::Sand && material != Material::Stone &&
                     material != Material::Wood))
                    continue;
                int destination = y - 1;
                while (destination >= 0 && y - destination <= 24 &&
                       s.is(x, destination, Material::Water))
                    --destination;
                if (destination < 0 || y - destination > 24 || !s.vacant(x, destination))
                    continue;
                s.set(x, destination, pixel);
                pixel = {};
            }
            if (mode == Brush::Drain && (!pixel.a || pixel.r != std::uint8_t(material)))
                continue;
            if (!erase && (material == Material::Fire || material == Material::Lava) &&
                pixel.r == static_cast<std::uint8_t>(Material::TNT)) {
                if (s.igniteBomb(x, y, 0))
                    s.moving = true;
                pixel.b = 0;
                continue;
            }
            const Pixel next = erase ? Pixel{} : particle(material);
            if (!equal(pixel, next)) {
                pixel = next;
                s.dirty(x, y);
                s.moving = true;
                ++count;
            }
        }
    return count;
}
std::optional<Material> Glassfall::materialAt(Point at) const {
    const auto &s = *impl_;
    if (at.x < 0 || at.y < 0 || at.x >= s.width || at.y >= s.height)
        return {};
    const int x = int(at.x / s.cellWidth), y = int(at.y / s.cellHeight);
    const auto pixel = s.pixels[y * s.columns + x];
    return pixel.a ? std::optional(static_cast<Material>(pixel.r)) : std::nullopt;
}
bool Glassfall::moveMaterial(Point from, Point to, float radius) {
    auto &s = *impl_;
    const auto selected = materialAt(from);
    if (!selected || to.x < 0 || to.y < 0 || to.x >= s.width || to.y >= s.height)
        return false;
    const int sourceX = int(from.x / s.cellWidth), sourceY = int(from.y / s.cellHeight);
    const int dx = int(to.x / s.cellWidth) - sourceX, dy = int(to.y / s.cellHeight) - sourceY;
    if (!dx && !dy)
        return true;
    const int rx = std::min(5, std::max(0, int(std::ceil(radius / s.cellWidth))));
    const int ry = std::min(5, std::max(0, int(std::ceil(radius / s.cellHeight))));
    struct Cell {
        int x, y;
        Pixel pixel;
    };
    std::array<Cell, 121> cells;
    std::size_t count = 0;
    for (int y = std::max(0, sourceY - ry); y <= std::min(s.rows - 1, sourceY + ry); ++y)
        for (int x = std::max(0, sourceX - rx); x <= std::min(s.columns - 1, sourceX + rx); ++x) {
            const auto pixel = s.pixels[y * s.columns + x];
            if (pixel.a && pixel.r == std::uint8_t(*selected))
                cells[count++] = {x, y, pixel};
        }
    for (std::size_t i = 0; i < count; ++i) {
        const int x = cells[i].x + dx, y = cells[i].y + dy;
        if (!s.valid(x, y))
            return false;
        if (s.pixels[y * s.columns + x].a &&
            std::none_of(cells.begin(), cells.begin() + count,
                         [&](const Cell &cell) { return cell.x == x && cell.y == y; }))
            return false;
    }
    for (std::size_t i = 0; i < count; ++i)
        s.set(cells[i].x, cells[i].y, {});
    for (std::size_t i = 0; i < count; ++i)
        s.set(cells[i].x + dx, cells[i].y + dy, cells[i].pixel);
    s.moving = true;
    return true;
}
void Glassfall::clear() {
    auto &s = *impl_;
    for (int y = 0; y < s.rows; ++y)
        for (int x = 0; x < s.columns; ++x)
            if (s.pixels[y * s.columns + x].a) {
                s.pixels[y * s.columns + x] = {};
                s.dirty(x, y);
            }
    for (std::size_t i = 0; i < s.fixtureStates.size(); ++i) {
        auto &state = s.fixtureStates[i];
        if (state.destroyed)
            s.addObstacle(s.fixtureCells[i], 1);
        state.integrity = 255;
        state.burning = state.destroyed = false;
    }
    s.moving = false;
    s.accumulator = 0;
}
bool Glassfall::advance(double seconds) {
    auto &s = *impl_;
    if (!s.moving)
        return false;
    s.accumulator += std::clamp(seconds, 0., .25);
    bool changed = false;
    while (s.accumulator >= stepSeconds && s.moving) {
        s.accumulator -= stepSeconds;
        changed |= s.step();
    }
    if (!s.moving)
        s.accumulator = 0;
    return changed;
}
bool Glassfall::active() const { return impl_->moving; }
Rect Glassfall::takeDirty() {
    auto &s = *impl_;
    const Rect result =
        s.right > s.left && s.bottom > s.top
            ? Rect{float(s.left), float(s.top), float(s.right - s.left), float(s.bottom - s.top)}
            : Rect{};
    s.left = s.columns;
    s.top = s.rows;
    s.right = s.bottom = 0;
    return result;
}

} // namespace blast::games
