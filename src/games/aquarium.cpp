#include "aquarium.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

namespace blast::games {
namespace {
constexpr double stepSeconds = 1. / 30.;
constexpr float pi = 3.14159265358979323846f;
constexpr std::size_t eventCapacity = 32;

bool contains(Rect r, Point p) {
    return p.x >= r.x && p.y >= r.y && p.x < r.x + r.width && p.y < r.y + r.height;
}
bool overlaps(Rect a, Rect b) {
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
           b.y < a.y + a.height;
}
Point center(Rect r) { return {r.x + r.width * .5f, r.y + r.height * .5f}; }
float distance2(Point a, Point b) {
    const float x = a.x - b.x, y = a.y - b.y;
    return x * x + y * y;
}
Rect centered(Point p, float w, float h) { return {p.x - w * .5f, p.y - h * .5f, w, h}; }
bool swimmer(Species species) {
    return species == Species::Fish || species == Species::Predator || species == Species::Turtle;
}
Point animalSize(Species species) {
    switch (species) {
    case Species::Fish:
        return {25, 15};
    case Species::Predator:
        return {42, 18};
    case Species::Crab:
        return {24, 15};
    case Species::Hermit:
        return {24, 15};
    case Species::Turtle:
        return {34, 22};
    }
    return {};
}
Point scenerySize(SceneryKind kind) {
    switch (kind) {
    case SceneryKind::Plant:
        return {24, 42};
    case SceneryKind::Coral:
        return {32, 28};
    case SceneryKind::Driftwood:
        return {42, 16};
    case SceneryKind::Rock:
        return {32, 24};
    }
    return {};
}
} // namespace

struct Aquarium::Impl {
    float width, height;
    Glassfall grid;
    std::uint64_t initialRandom, random, nextId = 1;
    std::vector<AquariumAnimal> animals;
    std::vector<AquariumScenery> scenery;
    std::vector<AquariumFood> food;
    std::vector<AquariumEvent> events;
    double accumulator = 0;
    enum class GrabKind { None, Animal, Scenery, Food, Material };
    GrabKind grab = GrabKind::None;
    std::uint64_t grabbed = 0;
    Rect original{};
    Point offset{}, source{}, destination{};

    Impl(float w, float h, std::uint64_t seed, float cellSize,
         std::span<const GlassfallFixture> fixtures)
        : width(std::max(w, 1.f)), height(std::max(h, 1.f)),
          grid(width, height, fixtures, cellSize), initialRandom(seed ? seed : 1),
          random(initialRandom) {
        animals.reserve(Aquarium::animalCapacity);
        scenery.reserve(Aquarium::sceneryCapacity);
        food.reserve(Aquarium::foodCapacity);
        events.reserve(eventCapacity);
    }
    float sample() {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        return float(random & 0xffff) / 65535.f;
    }
    bool inside(Rect r) const {
        return r.x >= 0 && r.y >= 0 && r.x + r.width <= width && r.y + r.height <= height;
    }
    bool solid(Rect r) const {
        if (!inside(r))
            return true;
        const int x0 = std::clamp(int(r.x / grid.cellWidth()), 0, grid.columns() - 1);
        const int x1 =
            std::clamp(int((r.x + r.width - .01f) / grid.cellWidth()), 0, grid.columns() - 1);
        const int y0 = std::clamp(int(r.y / grid.cellHeight()), 0, grid.rows() - 1);
        const int y1 =
            std::clamp(int((r.y + r.height - .01f) / grid.cellHeight()), 0, grid.rows() - 1);
        const auto pixels = grid.pixels();
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                if (grid.obstacle(x, y))
                    return true;
                const auto p = pixels[y * grid.columns() + x];
                if (p.a && p.r != std::uint8_t(Material::Water))
                    return true;
            }
        return false;
    }
    bool clearOfScenery(Rect r, std::uint64_t except = 0) const {
        return std::ranges::none_of(scenery, [&](const AquariumScenery &item) {
            return item.id != except && overlaps(item.bounds, r);
        });
    }
    bool wet(Point p) const { return grid.materialAt(p) == Material::Water; }
    bool visible(Point from, Point to) const {
        const float dx = to.x - from.x, dy = to.y - from.y;
        const int steps = std::clamp(int(std::ceil(std::max(std::abs(dx), std::abs(dy)) /
                                                   std::min(grid.cellWidth(), grid.cellHeight()))),
                                     1, 128);
        for (int i = 1; i < steps; ++i) {
            const float t = float(i) / steps;
            const Point p{from.x + dx * t, from.y + dy * t};
            if (solid({p.x - .25f, p.y - .25f, .5f, .5f}) ||
                std::ranges::any_of(
                    scenery, [&](const AquariumScenery &item) { return contains(item.bounds, p); }))
                return false;
        }
        return true;
    }
    bool animalPosition(const AquariumAnimal &animal, Rect r) const {
        return !solid(r) && clearOfScenery(r) && (!swimmer(animal.species) || wet(center(r)));
    }
    void event(AquariumEventKind kind, Point at) {
        if (events.size() == eventCapacity)
            events.erase(events.begin());
        events.push_back({kind, at, 0});
    }
    Rect *grabbedBounds() {
        if (grab == GrabKind::Animal)
            for (auto &item : animals)
                if (item.id == grabbed)
                    return &item.bounds;
        if (grab == GrabKind::Scenery)
            for (auto &item : scenery)
                if (item.id == grabbed)
                    return &item.bounds;
        if (grab == GrabKind::Food)
            for (auto &item : food)
                if (item.id == grabbed)
                    return &item.bounds;
        return nullptr;
    }
    void grow(AquariumAnimal &animal, float amount) {
        const auto oldCenter = center(animal.bounds);
        const float growth = std::min(2.f, animal.growth + amount);
        const auto size = animalSize(animal.species);
        const float w = size.x * growth, h = size.y * growth;
        const Point base{std::clamp(oldCenter.x, w * .5f, std::max(w * .5f, width - w * .5f)),
                         std::clamp(oldCenter.y, h * .5f, std::max(h * .5f, height - h * .5f))};
        constexpr std::array offsets{Point{0, 0},   Point{8, 0},  Point{-8, 0},
                                     Point{0, 8},   Point{0, -8}, Point{16, 0},
                                     Point{-16, 0}, Point{0, 16}, Point{0, -16}};
        for (const auto offset : offsets) {
            const auto candidate = centered({base.x + offset.x, base.y + offset.y}, w, h);
            if (animalPosition(animal, candidate)) {
                animal.bounds = candidate;
                animal.growth = growth;
                break;
            }
        }
        animal.hunger = std::max(.18f, animal.hunger - .6f);
    }
    bool step() {
        constexpr float dt = float(stepSeconds);
        bool changed = false;
        for (auto &item : events)
            item.age += dt;
        if (!events.empty())
            changed = true;
        std::erase_if(events, [](const AquariumEvent &item) { return item.age >= .8f; });
        for (auto &item : food) {
            if (grab == GrabKind::Food && grabbed == item.id)
                continue;
            auto next = item.bounds;
            next.y += 22.f * dt;
            if (!solid(next) && clearOfScenery(next)) {
                item.bounds = next;
                changed = true;
            }
        }
        for (std::size_t i = 0; i < animals.size(); ++i) {
            auto &animal = animals[i];
            if (grab == GrabKind::Animal && grabbed == animal.id)
                continue;
            const bool aquatic = swimmer(animal.species);
            if (aquatic && !wet(center(animal.bounds)))
                continue;
            animal.phase = std::fmod(animal.phase + 2.4f * dt, 2 * pi);
            animal.hunger = std::min(1.f, animal.hunger + .15f * dt);
            Point target{};
            bool hasTarget = false;
            float best = 140.f * 140.f;
            if (animal.hunger > .25f) {
                for (const auto &item : food) {
                    const float d = distance2(center(animal.bounds), center(item.bounds));
                    if (d < best && visible(center(animal.bounds), center(item.bounds))) {
                        best = d;
                        target = center(item.bounds);
                        hasTarget = true;
                    }
                }
            }
            if (animal.species == Species::Predator && animal.hunger > .45f) {
                for (const auto &prey : animals) {
                    if (prey.species != Species::Fish ||
                        animal.bounds.width < prey.bounds.width * 1.25f ||
                        !wet(center(prey.bounds)) ||
                        (grab == GrabKind::Animal && grabbed == prey.id))
                        continue;
                    const float d = distance2(center(animal.bounds), center(prey.bounds));
                    if (d < best && visible(center(animal.bounds), center(prey.bounds))) {
                        best = d;
                        target = center(prey.bounds);
                        hasTarget = true;
                    }
                }
            }
            const float speed = animal.species == Species::Predator ? 38.f : aquatic ? 19.f : 13.f;
            if (hasTarget) {
                const auto origin = center(animal.bounds);
                const float dx = target.x - origin.x, dy = target.y - origin.y;
                const float length = std::sqrt(dx * dx + dy * dy);
                if (length > .01f) {
                    animal.velocity.x = speed * dx / length;
                    animal.velocity.y = aquatic ? speed * dy / length : 0;
                }
            } else {
                if (std::abs(animal.velocity.x) < 1)
                    animal.velocity.x = animal.facingRight ? speed : -speed;
                if (animal.species == Species::Turtle) {
                    const auto origin = center(animal.bounds);
                    bool nearSurface = false;
                    const int depth = std::clamp(
                        int(std::ceil(animal.bounds.height * .55f / grid.cellHeight())), 1, 12);
                    for (int n = 1; n <= depth; ++n)
                        if (!wet({origin.x, origin.y - n * grid.cellHeight()})) {
                            nearSurface = true;
                            break;
                        }
                    animal.velocity.y = nearSurface ? std::sin(animal.phase) * 9.f : -9.f;
                } else if (aquatic)
                    animal.velocity.y = std::sin(animal.phase) * 4.f;
                else
                    animal.velocity.y = 25.f;
                if (animal.species == Species::Fish) {
                    const auto origin = center(animal.bounds);
                    Point school{};
                    int neighbors = 0;
                    for (const auto &other : animals) {
                        if (other.id == animal.id || other.species != Species::Fish)
                            continue;
                        const auto at = center(other.bounds);
                        const float d = distance2(origin, at);
                        if (d > 25.f * 25.f && d < 75.f * 75.f && visible(origin, at)) {
                            school.x += at.x;
                            school.y += at.y;
                            ++neighbors;
                        }
                    }
                    if (neighbors) {
                        const float dx = school.x / neighbors - origin.x;
                        const float dy = school.y / neighbors - origin.y;
                        const float length = std::sqrt(dx * dx + dy * dy);
                        if (length > .01f) {
                            animal.velocity.x = .6f * animal.velocity.x + .4f * speed * dx / length;
                            animal.velocity.y = .6f * animal.velocity.y + .4f * speed * dy / length;
                        }
                    }
                }
            }
            auto next = animal.bounds;
            next.x += animal.velocity.x * dt;
            if (animalPosition(animal, next))
                animal.bounds = next;
            else
                animal.velocity.x = -animal.velocity.x;
            next = animal.bounds;
            next.y += animal.velocity.y * dt;
            if (animalPosition(animal, next))
                animal.bounds = next;
            else
                animal.velocity.y = -animal.velocity.y;
            if (std::abs(animal.velocity.x) > .1f)
                animal.facingRight = animal.velocity.x > 0;
            changed = true;
            if (animal.hunger > .25f) {
                const float reach = animal.bounds.width * .5f + 3.f;
                const auto it = std::ranges::find_if(food, [&](const AquariumFood &item) {
                    return !(grab == GrabKind::Food && grabbed == item.id) &&
                           distance2(center(animal.bounds), center(item.bounds)) <= reach * reach &&
                           visible(center(animal.bounds), center(item.bounds));
                });
                if (it != food.end()) {
                    const auto at = center(it->bounds);
                    food.erase(it);
                    grow(animal, .08f);
                    event(AquariumEventKind::Feed, at);
                }
            }
            if (animal.species == Species::Predator && animal.hunger > .45f) {
                for (std::size_t j = 0; j < animals.size(); ++j) {
                    const auto &prey = animals[j];
                    if (prey.species != Species::Fish ||
                        animal.bounds.width < prey.bounds.width * 1.25f ||
                        !wet(center(prey.bounds)) ||
                        (grab == GrabKind::Animal && grabbed == prey.id))
                        continue;
                    const float reach = (animal.bounds.width + prey.bounds.width) * .35f;
                    if (distance2(center(animal.bounds), center(prey.bounds)) > reach * reach ||
                        !visible(center(animal.bounds), center(prey.bounds)))
                        continue;
                    const auto at = center(prey.bounds);
                    grow(animal, .25f);
                    event(AquariumEventKind::Predation, at);
                    animals.erase(animals.begin() + j);
                    if (j < i)
                        --i;
                    break;
                }
            }
        }
        return changed;
    }
};

Aquarium::Aquarium(float width, float height, std::uint64_t seed, float cellSize,
                   std::span<const GlassfallFixture> fixtures)
    : impl_(std::make_unique<Impl>(width, height, seed, cellSize, fixtures)) {}
Aquarium::~Aquarium() = default;
Aquarium::Aquarium(Aquarium &&) noexcept = default;
Aquarium &Aquarium::operator=(Aquarium &&) noexcept = default;
Glassfall &Aquarium::materials() { return impl_->grid; }
const Glassfall &Aquarium::materials() const { return impl_->grid; }
AquariumScene Aquarium::scene() const {
    const auto &s = *impl_;
    return {s.animals, s.scenery, s.food, s.events, s.grabbed};
}
std::size_t Aquarium::pour(Point from, Point to, float radius) {
    return impl_->grid.pour(from, to, radius, Material::Water);
}
std::size_t Aquarium::drain(Point from, Point to, float radius) {
    return impl_->grid.drain(from, to, radius, Material::Water);
}
std::size_t Aquarium::paintSubstrate(Point from, Point to, float radius, Material material) {
    if (material != Material::Sand && material != Material::Stone && material != Material::Wood)
        return 0;
    return impl_->grid.pour(from, to, radius, material);
}
bool Aquarium::addAnimal(Species species, Point at) {
    auto &s = *impl_;
    if (s.animals.size() >= animalCapacity)
        return false;
    const auto size = animalSize(species);
    AquariumAnimal animal{};
    animal.id = s.nextId;
    animal.species = species;
    animal.bounds = centered(at, size.x, size.y);
    animal.hunger = species == Species::Predator ? .7f : .45f;
    animal.phase = s.sample() * 2 * pi;
    animal.facingRight = s.sample() >= .5f;
    if (!s.animalPosition(animal, animal.bounds))
        return false;
    ++s.nextId;
    s.animals.push_back(animal);
    return true;
}
bool Aquarium::addScenery(SceneryKind kind, Point at) {
    auto &s = *impl_;
    if (s.scenery.size() >= sceneryCapacity)
        return false;
    const auto size = scenerySize(kind);
    const auto bounds = centered(at, size.x, size.y);
    if (s.solid(bounds) || !s.clearOfScenery(bounds) ||
        std::ranges::any_of(
            s.animals, [&](const AquariumAnimal &item) { return overlaps(bounds, item.bounds); }))
        return false;
    s.scenery.push_back({s.nextId++, kind, bounds});
    return true;
}
bool Aquarium::feed(Point at) {
    auto &s = *impl_;
    if (s.food.size() >= foodCapacity)
        return false;
    const auto bounds = centered(at, 5, 5);
    if (s.solid(bounds) || !s.clearOfScenery(bounds))
        return false;
    s.food.push_back({s.nextId++, bounds});
    return true;
}
bool Aquarium::beginGrab(Point at) {
    auto &s = *impl_;
    if (s.grab != Impl::GrabKind::None)
        return false;
    const auto select = [&](auto &items, Impl::GrabKind kind) {
        for (auto it = items.rbegin(); it != items.rend(); ++it)
            if (contains(it->bounds, at)) {
                s.grab = kind;
                s.grabbed = it->id;
                s.original = it->bounds;
                s.offset = {at.x - it->bounds.x, at.y - it->bounds.y};
                return true;
            }
        return false;
    };
    if (select(s.animals, Impl::GrabKind::Animal) || select(s.scenery, Impl::GrabKind::Scenery) ||
        select(s.food, Impl::GrabKind::Food))
        return true;
    if (!s.grid.materialAt(at))
        return false;
    s.grab = Impl::GrabKind::Material;
    s.source = s.destination = at;
    return true;
}
void Aquarium::dragGrab(Point to) {
    auto &s = *impl_;
    s.destination = to;
    if (auto *r = s.grabbedBounds()) {
        r->x = to.x - s.offset.x;
        r->y = to.y - s.offset.y;
    }
}
bool Aquarium::endGrab() {
    auto &s = *impl_;
    bool accepted = false;
    if (s.grab == Impl::GrabKind::Material)
        accepted = s.grid.moveMaterial(s.source, s.destination,
                                       4 * std::min(s.grid.cellWidth(), s.grid.cellHeight()));
    else if (auto *r = s.grabbedBounds()) {
        if (s.grab == Impl::GrabKind::Animal) {
            const auto animal = std::ranges::find(s.animals, s.grabbed, &AquariumAnimal::id);
            accepted = animal != s.animals.end() && s.animalPosition(*animal, *r);
        } else if (s.grab == Impl::GrabKind::Scenery) {
            accepted = !s.solid(*r) && s.clearOfScenery(*r, s.grabbed) &&
                       std::ranges::none_of(s.animals, [&](const AquariumAnimal &animal) {
                           return overlaps(animal.bounds, *r);
                       });
        } else {
            accepted = !s.solid(*r) && s.clearOfScenery(*r);
        }
        if (!accepted)
            *r = s.original;
    }
    s.grab = Impl::GrabKind::None;
    s.grabbed = 0;
    return accepted;
}
void Aquarium::cancelGrab() {
    auto &s = *impl_;
    if (auto *r = s.grabbedBounds())
        *r = s.original;
    s.grab = Impl::GrabKind::None;
    s.grabbed = 0;
}
bool Aquarium::advance(double seconds) {
    auto &s = *impl_;
    if (!active()) {
        s.accumulator = 0;
        return false;
    }
    s.accumulator += std::clamp(seconds, 0., .25);
    bool changed = false;
    while (s.accumulator >= stepSeconds) {
        s.accumulator -= stepSeconds;
        if (s.grab != Impl::GrabKind::Material)
            changed |= s.grid.advance(stepSeconds);
        changed |= s.step();
    }
    return changed;
}
bool Aquarium::active() const {
    const auto &s = *impl_;
    if ((s.grid.active() && s.grab != Impl::GrabKind::Material) || !s.events.empty())
        return true;
    for (const auto &animal : s.animals)
        if (!(s.grab == Impl::GrabKind::Animal && s.grabbed == animal.id) &&
            (!swimmer(animal.species) || s.wet(center(animal.bounds))))
            return true;
    for (const auto &item : s.food) {
        if (s.grab == Impl::GrabKind::Food && s.grabbed == item.id)
            continue;
        auto next = item.bounds;
        next.y += 22.f * float(stepSeconds);
        if (!s.solid(next) && s.clearOfScenery(next))
            return true;
    }
    return false;
}
void Aquarium::clear() {
    auto &s = *impl_;
    s.grid.clear();
    s.animals.clear();
    s.scenery.clear();
    s.food.clear();
    s.events.clear();
    s.grab = Impl::GrabKind::None;
    s.grabbed = 0;
    s.accumulator = 0;
    s.random = s.initialRandom;
}

} // namespace blast::games
