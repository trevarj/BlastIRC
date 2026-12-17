#include "games/aquarium.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>

using namespace blast::games;

namespace {
std::size_t count(const Aquarium &tank, Material type) {
    return std::ranges::count_if(tank.materials().pixels(),
                                 [=](Pixel p) { return p.a && p.r == std::uint8_t(type); });
}
void fill(Aquarium &tank, float width, float height) {
    tank.pour({0, 0}, {width, height}, width + height);
}
bool same(Rect a, Rect b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}
Point middle(Rect r) { return {r.x + r.width * .5f, r.y + r.height * .5f}; }
void frames(Aquarium &tank, int n) {
    for (int i = 0; i < n; ++i)
        tank.advance(1. / 30.);
}
void materialAndFixtures() {
    const GlassfallFixture shelf{{160, 52, 160, 8}, 8, GlassfallSubstrate::Card};
    Glassfall water(320, 60, std::span(&shelf, 1), 4);
    water.stroke({302, 50}, {302, 50}, 2, Material::Water);
    for (int i = 0; i < 200; ++i)
        water.advance(1. / 30.);
    bool reachedOutlet = false;
    for (int y = 13; y < water.rows(); ++y)
        for (int x = 0; x < 40; ++x)
            reachedOutlet |=
                water.pixels()[y * water.columns() + x].r == std::uint8_t(Material::Water);
    assert(reachedOutlet);
    Glassfall basin(160, 80, {}, 4);
    for (int x = 0; x < basin.columns(); ++x)
        for (int y = x < basin.columns() / 2 ? 16 : 10; y < basin.rows(); ++y) {
            const Point cell{(x + .5f) * 4, (y + .5f) * 4};
            basin.stroke(cell, cell, 2, Material::Water);
        }
    const auto volume = std::ranges::count_if(basin.pixels(), [](Pixel p) { return p.a != 0; });
    for (int i = 0; i < 600 && basin.active(); ++i)
        basin.advance(1. / 30.);
    int highest = basin.rows(), lowest = 0;
    for (int x = 0; x < basin.columns(); ++x) {
        int surface = basin.rows();
        for (int y = 0; y < basin.rows(); ++y)
            if (basin.pixels()[y * basin.columns() + x].r == std::uint8_t(Material::Water)) {
                surface = y;
                break;
            }
        highest = std::min(highest, surface);
        lowest = std::max(lowest, surface);
    }
    assert(lowest - highest <= 2);
    assert(std::ranges::count_if(basin.pixels(), [](Pixel p) { return p.a != 0; }) == volume);
    const GlassfallFixture dam{{76, 0, 8, 80}, 9, GlassfallSubstrate::Card};
    Glassfall separated(160, 80, std::span(&dam, 1), 4);
    for (int x = 0; x < separated.columns(); ++x) {
        if (x == 19 || x == 20)
            continue;
        for (int y = x < 19 ? 10 : 17; y < separated.rows(); ++y) {
            const Point cell{(x + .5f) * 4, (y + .5f) * 4};
            separated.stroke(cell, cell, 2, Material::Water);
        }
    }
    const auto onSide = [&](bool left) {
        std::size_t result = 0;
        for (int y = 0; y < separated.rows(); ++y)
            for (int x = left ? 0 : 21; x < (left ? 19 : separated.columns()); ++x)
                result += separated.pixels()[y * separated.columns() + x].r ==
                          std::uint8_t(Material::Water);
        return result;
    };
    const auto leftMass = onSide(true), rightMass = onSide(false);
    for (int i = 0; i < 180 && separated.active(); ++i)
        separated.advance(1. / 30.);
    assert(onSide(true) == leftMass && onSide(false) == rightMass);
    const std::array shelves{GlassfallFixture{{0, 72, 60, 8}, 10, GlassfallSubstrate::Card},
                             GlassfallFixture{{100, 72, 60, 8}, 11, GlassfallSubstrate::Card}};
    Glassfall dryGap(160, 80, shelves, 4);
    for (int x = 0; x < dryGap.columns(); ++x) {
        if (x >= 15 && x < 25)
            continue;
        for (int y = x < 15 ? 12 : 16; y < 18; ++y) {
            const Point cell{(x + .5f) * 4, (y + .5f) * 4};
            dryGap.stroke(cell, cell, 2, Material::Water);
        }
    }
    const auto rightDryMass = [&] {
        std::size_t result = 0;
        for (int y = 0; y < dryGap.rows(); ++y)
            for (int x = 25; x < dryGap.columns(); ++x)
                result +=
                    dryGap.pixels()[y * dryGap.columns() + x].r == std::uint8_t(Material::Water);
        return result;
    };
    const auto rightBefore = rightDryMass();
    const auto dryVolume = std::ranges::count_if(dryGap.pixels(), [](Pixel p) { return p.a != 0; });
    dryGap.advance(1. / 30.);
    assert(rightDryMass() <= rightBefore);
    assert(std::ranges::count_if(dryGap.pixels(), [](Pixel p) { return p.a != 0; }) == dryVolume);
    const GlassfallFixture fixture{{40, 40, 20, 20}, 7, GlassfallSubstrate::Paper};
    Aquarium tank(160, 120, 1, 4, std::span(&fixture, 1));
    assert(tank.paintSubstrate({90, 90}, {90, 90}, 9, Material::Stone) > 0);
    const auto stone = count(tank, Material::Stone);
    const auto added = tank.pour({0, 0}, {160, 120}, 300);
    assert(added == count(tank, Material::Water));
    assert(stone == count(tank, Material::Stone));
    assert(tank.materials().obstacle(11, 11));
    const auto removed = tank.drain({80, 80}, {110, 110}, 15);
    assert(removed > 0 && count(tank, Material::Water) + removed == added);
    assert(stone == count(tank, Material::Stone));
    assert(tank.materials().obstacle(11, 11));
    tank.clear();
    assert(count(tank, Material::Water) == 0 && count(tank, Material::Stone) == 0);
    assert(tank.materials().obstacle(11, 11));

    Aquarium displacement(80, 80);
    displacement.pour({0, 40}, {80, 79}, 22);
    const auto before = count(displacement, Material::Water);
    const auto sand = displacement.paintSubstrate({40, 40}, {40, 40}, 3, Material::Sand);
    assert(sand > 0 && count(displacement, Material::Sand) == sand);
    assert(count(displacement, Material::Water) == before);
}
void grabbing() {
    Aquarium tank(320, 240);
    fill(tank, 320, 240);
    assert(tank.addAnimal(Species::Fish, {90, 90}));
    assert(tank.addScenery(SceneryKind::Plant, {200, 80}));
    assert(tank.addScenery(SceneryKind::Rock, {250, 140}));
    assert(tank.feed({90, 150}));
    const auto animal = tank.scene().animals.front();
    assert(tank.beginGrab(middle(animal.bounds)));
    assert(tank.scene().dragging == animal.id);
    tank.dragGrab({130, 120});
    assert(tank.endGrab());
    assert(middle(tank.scene().animals.front().bounds).x == 130);
    const auto moved = tank.scene().animals.front().bounds;
    assert(tank.beginGrab(middle(moved)));
    tank.dragGrab({-50, -50});
    assert(!tank.endGrab() && same(tank.scene().animals.front().bounds, moved));
    for (std::size_t i = 0; i < 2; ++i) {
        const auto old = tank.scene().scenery[i].bounds;
        assert(tank.beginGrab(middle(old)));
        tank.dragGrab({middle(old).x - 30, middle(old).y + 40});
        assert(tank.endGrab());
        const auto placed = tank.scene().scenery[i].bounds;
        assert(!same(old, placed));
        assert(tank.beginGrab(middle(placed)));
        tank.dragGrab({-100, -100});
        assert(!tank.endGrab() && same(tank.scene().scenery[i].bounds, placed));
    }
    const auto oldFood = tank.scene().food.front().bounds;
    assert(tank.beginGrab(middle(oldFood)));
    tank.dragGrab({100, 180});
    assert(tank.endGrab());
    assert(middle(tank.scene().food.front().bounds).y == 180);
    tank.clear();
    tank.pour({34, 34}, {34, 34}, 9);
    const auto water = count(tank, Material::Water);
    assert(tank.beginGrab({34, 34}));
    tank.dragGrab({110, 110});
    assert(tank.endGrab());
    assert(count(tank, Material::Water) == water);
    assert(!tank.materials().materialAt({34, 34}));
    assert(tank.materials().materialAt({110, 110}) == Material::Water);
    const auto before =
        std::vector<Pixel>(tank.materials().pixels().begin(), tank.materials().pixels().end());
    assert(tank.beginGrab({110, 110}));
    tank.dragGrab({0, 0});
    assert(!tank.endGrab());
    const auto after = tank.materials().pixels();
    assert(std::equal(before.begin(), before.end(), after.begin(), [](Pixel a, Pixel b) {
        return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
    }));
    tank.clear();
    assert(tank.paintSubstrate({34, 34}, {34, 34}, 9, Material::Sand) > 0);
    const auto sand = count(tank, Material::Sand);
    assert(tank.beginGrab({34, 34}));
    tank.dragGrab({110, 110});
    assert(tank.endGrab() && count(tank, Material::Sand) == sand);
    assert(!tank.materials().materialAt({34, 34}));
    assert(tank.materials().materialAt({110, 110}) == Material::Sand);
}
void feedingAndPredation() {
    Aquarium tank(240, 180, 9);
    fill(tank, 240, 180);
    assert(tank.addAnimal(Species::Fish, {80, 80}));
    const auto original = tank.scene().animals.front();
    assert(tank.feed({84, 80}));
    frames(tank, 2);
    assert(tank.scene().food.empty());
    assert(tank.scene().animals.front().growth > original.growth);
    assert(std::ranges::count(tank.scene().events, AquariumEventKind::Feed, &AquariumEvent::kind) ==
           1);
    tank.clear();
    fill(tank, 240, 180);
    assert(tank.addAnimal(Species::Fish, {120, 90}));
    assert(tank.addAnimal(Species::Predator, {96, 90}));
    for (int i = 0; i < 90 && tank.scene().animals.size() == 2; ++i)
        frames(tank, 1);
    assert(tank.scene().animals.size() == 1);
    assert(tank.scene().animals.front().species == Species::Predator);
    assert(tank.scene().animals.front().growth > 1);
    assert(std::ranges::count(tank.scene().events, AquariumEventKind::Predation,
                              &AquariumEvent::kind) == 1);
    frames(tank, 5);
    assert(tank.scene().animals.size() == 1);
    assert(std::ranges::count(tank.scene().events, AquariumEventKind::Predation,
                              &AquariumEvent::kind) == 1);
    const auto firstMeal = tank.scene().animals.front();
    assert(firstMeal.growth >= 1.25f && firstMeal.bounds.width >= 52.5f);
    const auto predatorAt = middle(firstMeal.bounds);
    assert(tank.addAnimal(Species::Fish, {predatorAt.x + 24, predatorAt.y}));
    for (int i = 0; i < 180 && tank.scene().animals.size() == 2; ++i)
        frames(tank, 1);
    assert(tank.scene().animals.size() == 1);
    assert(tank.scene().animals.front().growth >= 1.5f);
    assert(tank.scene().animals.front().bounds.width >= 63.f);
    tank.clear();
    fill(tank, 240, 180);
    assert(tank.addAnimal(Species::Predator, {96, 90}));
    assert(tank.addAnimal(Species::Turtle, {125, 90}));
    assert(tank.addAnimal(Species::Crab, {80, 90}));
    frames(tank, 150);
    assert(tank.scene().animals.size() == 3);
    assert(std::ranges::none_of(tank.scene().events, [](const AquariumEvent &event) {
        return event.kind == AquariumEventKind::Predation;
    }));
    tank.clear();
    fill(tank, 240, 180);
    assert(tank.addAnimal(Species::Fish, {80, 90}));
    assert(tank.addAnimal(Species::Predator, {106, 90}));
    tank.drain({80, 0}, {80, 180}, 14);
    assert(!tank.materials().materialAt({80, 90}));
    assert(tank.beginGrab({160, 90}));
    frames(tank, 30);
    assert(tank.scene().animals.size() == 2);
    tank.cancelGrab();
}
void pausedAndBounds() {
    Aquarium school(240, 180, 2);
    fill(school, 240, 180);
    assert(school.addAnimal(Species::Fish, {80, 80}));
    assert(school.addAnimal(Species::Fish, {120, 80}));
    frames(school, 30);
    assert(middle(school.scene().animals[1].bounds).x - middle(school.scene().animals[0].bounds).x <
           40);
    Aquarium surface(240, 180, 3);
    fill(surface, 240, 180);
    surface.drain({0, 0}, {240, 0}, 40);
    assert(surface.addAnimal(Species::Turtle, {100, 110}));
    const auto deep = middle(surface.scene().animals.front().bounds).y;
    frames(surface, 45);
    assert(middle(surface.scene().animals.front().bounds).y < deep - 5);
    frames(surface, 165);
    const auto surfaced = middle(surface.scene().animals.front().bounds);
    assert(surfaced.y < 65 && surface.materials().materialAt(surfaced) == Material::Water);
    Aquarium tank(240, 180, 2);
    fill(tank, 240, 180);
    assert(tank.addAnimal(Species::Turtle, {70, 70}));
    assert(tank.addAnimal(Species::Crab, {110, 130}));
    assert(tank.addAnimal(Species::Hermit, {150, 130}));
    const auto before = tank.scene().animals.front();
    assert(!tank.advance(0));
    assert(same(tank.scene().animals.front().bounds, before.bounds));
    assert(tank.scene().animals.front().phase == before.phase);
    frames(tank, 15);
    assert(!same(tank.scene().animals.front().bounds, before.bounds));
    tank.clear();
    assert(tank.scene().animals.empty() && tank.scene().scenery.empty() &&
           tank.scene().food.empty());
    assert(!tank.active());
    fill(tank, 240, 180);
    frames(tank, 1);
    assert(!tank.active());
    assert(tank.addAnimal(Species::Fish, {80, 80}));
    const auto fish = tank.scene().animals.front();
    tank.drain({0, 0}, {240, 180}, 500);
    frames(tank, 2);
    assert(!tank.active() && same(tank.scene().animals.front().bounds, fish.bounds));
    tank.clear();
    fill(tank, 240, 180);
    for (std::size_t i = 0; i < Aquarium::animalCapacity; ++i)
        assert(tank.addAnimal(Species::Fish, {80, 80}));
    assert(!tank.addAnimal(Species::Fish, {80, 80}));
    for (std::size_t i = 0; i < Aquarium::foodCapacity; ++i)
        assert(tank.feed({180, 90}));
    assert(!tank.feed({180, 90}));
}
} // namespace

int main() {
    materialAndFixtures();
    grabbing();
    feedingAndPredation();
    pausedAndBounds();
}
