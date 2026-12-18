#include "games/aquarium.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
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
int flowAmplitude(const Glassfall &grid) {
    int result = 0;
    for (const auto p : grid.flow())
        result = std::max({result, std::abs(int(p.r) - 128), std::abs(int(p.g) - 128)});
    return result;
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
    tank.paint({90, 90}, {90, 90}, 9, Material::Stone);
    const auto stone = count(tank, Material::Stone);
    assert(stone > 0);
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
    displacement.paint({40, 40}, {40, 40}, 3, Material::Sand);
    assert(count(displacement, Material::Sand) > 0);
    assert(count(displacement, Material::Water) == before);
}
void grabbing() {
    Aquarium tank(320, 240);
    tank.pour({0, 140}, {320, 140}, 100);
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
    tank.paint({34, 34}, {34, 34}, 9, Material::Sand);
    const auto sand = count(tank, Material::Sand);
    assert(sand > 0);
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
void gravityAndFlow() {
    Aquarium dry(240, 180);
    assert(dry.addScenery(SceneryKind::Rock, {80, 30}));
    assert(dry.addScenery(SceneryKind::Plant, {150, 30}));
    assert(std::ranges::none_of(dry.materials().flow(), [](Pixel p) { return p.a == 0; }));
    const auto start = dry.scene().scenery[0].bounds;
    const auto plant = dry.scene().scenery[1].bounds;
    frames(dry, 15);
    assert(dry.scene().scenery[0].bounds.y > start.y);
    assert(same(dry.scene().scenery[1].bounds, plant));
    frames(dry, 150);
    const auto landed = dry.scene().scenery[0];
    assert(std::abs(landed.bounds.y + landed.bounds.height - 180) < 1.f);
    assert(!landed.falling && landed.velocity.y == 0);
    assert(!dry.active());
    assert(dry.beginGrab(middle(landed.bounds)));
    dry.dragGrab({80, 40});
    frames(dry, 20);
    const auto held = dry.scene().scenery[0].bounds;
    assert(std::abs(middle(held).y - 40) < 1.f);
    dry.dragGrab({-20, -20});
    assert(!dry.endGrab() && same(dry.scene().scenery[0].bounds, landed.bounds));
    assert(dry.beginGrab(middle(landed.bounds)));
    dry.dragGrab({80, 40});
    assert(dry.endGrab());
    frames(dry, 15);
    assert(dry.scene().scenery[0].bounds.y > held.y);

    Aquarium stack(240, 180);
    assert(stack.addScenery(SceneryKind::Rock, {100, 145}));
    assert(stack.addScenery(SceneryKind::Rock, {100, 40}));
    frames(stack, 180);
    const auto low = stack.scene().scenery[0].bounds;
    const auto high = stack.scene().scenery[1].bounds;
    assert(std::abs(low.y + low.height - 180) < 1.f);
    assert(high.y + high.height <= low.y + .1f);
    assert(low.y - (high.y + high.height) < 1.1f);

    const GlassfallFixture ledge{{48, 120, 72, 4}, 88, GlassfallSubstrate::Card};
    Aquarium fixture(200, 180, 1, 4, std::span(&ledge, 1));
    assert(fixture.addScenery(SceneryKind::Rock, {80, 30}));
    frames(fixture, 150);
    const auto onLedge = fixture.scene().scenery[0].bounds;
    assert(std::abs(onLedge.y + onLedge.height - 120) < 1.f);

    Aquarium terrain(200, 180);
    terrain.paint({40, 140}, {160, 140}, 2, Material::Stone);
    assert(terrain.addScenery(SceneryKind::Rock, {80, 30}));
    frames(terrain, 150);
    const auto onStone = terrain.scene().scenery[0].bounds;
    assert(onStone.y + onStone.height < 145);
    terrain.paint({40, 140}, {160, 140}, 3, Material::Stone, true);
    frames(terrain, 150);
    assert(std::abs(terrain.scene().scenery[0].bounds.y + terrain.scene().scenery[0].bounds.height -
                    180) < 1.f);

    Aquarium immersed(160, 160);
    for (int y = 20; y < 39; ++y)
        for (int x = 0; x < immersed.materials().columns(); ++x) {
            const Point cell{(x + .5f) * 4, (y + .5f) * 4};
            immersed.materials().stroke(cell, cell, 2, Material::Water);
        }
    frames(immersed, 2);
    const auto immersedMass = count(immersed, Material::Water);
    assert(immersed.addScenery(SceneryKind::Rock, {80, 45}));
    const auto aboveWater = immersed.scene().scenery[0].bounds;
    bool rockFlow = false;
    for (int i = 0; i < 80; ++i) {
        immersed.advance(1. / 30.);
        assert(count(immersed, Material::Water) == immersedMass);
        rockFlow |= std::ranges::any_of(immersed.materials().flow(),
                                        [](Pixel p) { return p.r != 128 || p.g != 128; });
    }
    assert(immersed.scene().scenery[0].bounds.y > aboveWater.y && rockFlow);
    const auto &immersedGrid = immersed.materials();
    const auto physical = immersedGrid.pixels();
    const auto optical = immersedGrid.flow();
    const int columns = immersedGrid.columns();
    bool reconstructed = false;
    for (int y = 0; y < immersedGrid.rows(); ++y)
        for (int x = 0; x < columns;) {
            const int index = y * columns + x;
            if (optical[index].a != 0) {
                ++x;
                continue;
            }
            const int start = x;
            while (x < columns && optical[y * columns + x].a == 0) {
                const int cell = y * columns + x;
                assert(physical[cell].a == 0);
                assert(!immersedGrid.obstacle(x, y));
                if (y + 1 < immersedGrid.rows()) {
                    const int below = cell + columns;
                    if ((physical[below].a &&
                         physical[below].r == static_cast<std::uint8_t>(Material::Water)) ||
                        optical[below].a == 0)
                        assert(optical[below].b == std::min(int(optical[cell].b) + 1, 255));
                }
                ++x;
            }
            assert(start > 0 && x < columns);
            const auto left = physical[y * columns + start - 1];
            const auto right = physical[y * columns + x];
            assert(left.a && left.r == static_cast<std::uint8_t>(Material::Water));
            assert(right.a && right.r == static_cast<std::uint8_t>(Material::Water));
            reconstructed = true;
        }
    assert(reconstructed);

    Aquarium pool(160, 120);
    auto &grid = pool.materials();
    grid.stroke({0, 80}, {160, 80}, 2, Material::Stone);
    for (int y = 10; y < 20; ++y)
        for (int x = 0; x < grid.columns(); ++x) {
            const Point cell{(x + .5f) * 4, (y + .5f) * 4};
            grid.stroke(cell, cell, 2, Material::Water);
        }
    frames(pool, 2);
    const auto water = count(pool, Material::Water);
    assert(water > 0);
    const auto before = std::vector<Pixel>(grid.pixels().begin(), grid.pixels().end());
    grid.takeFlowDirty();
    grid.disturb({80, 42}, {70, -55}, 24);
    assert(grid.takeFlowDirty().width > 0);
    const int initialAmplitude = flowAmplitude(grid);
    assert(initialAmplitude > 0);
    bool advected = false;
    for (int i = 0; i < 80; ++i) {
        pool.advance(1. / 30.);
        assert(count(pool, Material::Water) == water);
        advected |= !std::equal(before.begin(), before.end(), grid.pixels().begin(),
                                [](Pixel a, Pixel b) { return a.r == b.r && a.a == b.a; });
    }
    assert(advected);
    assert(std::ranges::any_of(grid.flow(), [](Pixel p) { return p.b > 0 && p.b < 255; }));
    frames(pool, 300);
    assert(count(pool, Material::Water) == water);
    assert(flowAmplitude(grid) < initialAmplitude);
    for (int i = 0; i < 900 && pool.active(); ++i)
        pool.advance(1. / 30.);
    assert(!pool.active());
    grid.takeFlowDirty();
    assert(!pool.advance(1. / 30.) && grid.takeFlowDirty().width == 0);
    pool.clear();
    assert(!pool.active());

    const GlassfallFixture wall{{76, 0, 8, 120}, 89, GlassfallSubstrate::Card};
    Aquarium split(160, 120, 1, 4, std::span(&wall, 1));
    for (int y = 15; y < 30; ++y)
        for (int x = 0; x < split.materials().columns(); ++x) {
            const Point cell{(x + .5f) * 4, (y + .5f) * 4};
            split.materials().stroke(cell, cell, 2, Material::Water);
        }
    frames(split, 2);
    split.materials().disturb({35, 75}, {90, -40}, 25);
    for (int i = 0; i < 30; ++i)
        split.advance(1. / 30.);
    const auto current = split.materials().flow();
    for (int y = 15; y < split.materials().rows(); ++y)
        for (int x = 22; x < split.materials().columns(); ++x) {
            const auto v = current[y * split.materials().columns() + x];
            assert(v.r == 128 && v.g == 128);
        }
    assert(current[19].b == 255 && current[19].a == 128);
}
void unifiedMaterials() {
    const GlassfallFixture fixture{{92, 48, 12, 12}, 90, GlassfallSubstrate::Paper};
    Aquarium tank(160, 120, 1, 4, std::span(&fixture, 1));
    tank.paint({94, 50}, {94, 50}, 3, Material::Fire);
    frames(tank, 25);
    assert(tank.materials().fixtures()[0].destroyed);
    tank.clear();
    assert(!tank.materials().fixtures()[0].destroyed);
    assert(tank.materials().obstacle(23, 12));
    tank.paint({78, 54}, {78, 54}, 2, Material::TNT);
    tank.paint({74, 54}, {74, 54}, 2, Material::Fire);
    frames(tank, 30);
    assert(tank.materials().fixtures()[0].destroyed);
    tank.clear();
    assert(tank.materials().obstacle(23, 12));
}

void flowTools() {
    Aquarium dry(160, 120);
    assert(dry.inspect({-1, 2}).state == WaterState::OutOfBounds);
    assert(dry.inspect({20, 20}).state == WaterState::Dry);
    assert(!dry.setIntake({160, 10}));
    assert(dry.setIntake({22, 118}) && dry.setOutlet({122, 42}));
    assert(dry.scene().pump.enabled && dry.scene().pump.status == PumpStatus::IntakeDry);
    assert(!dry.active() && !dry.advance(1));
    dry.togglePump();
    assert(dry.scene().pump.status == PumpStatus::Off);
    dry.reversePump();
    assert(dry.scene().pump.inlet->x == 122 && dry.scene().pump.outlet->x == 22);
    dry.clearPump();
    assert(dry.scene().pump.status == PumpStatus::Incomplete);
    assert(dry.setIntake({22, 118}) && dry.setOutlet({122, 42}));
    dry.materials().stroke({0, 118}, {160, 118}, 2, Material::Water);
    assert(dry.scene().pump.status == PumpStatus::Running);
    const auto initialMass = count(dry, Material::Water);
    for (int i = 0; i < 4 && dry.materials().materialAt({122, 42}) != Material::Water; ++i)
        frames(dry, 1);
    assert(dry.materials().materialAt({122, 42}) == Material::Water);
    assert(count(dry, Material::Water) == initialMass);
    assert(dry.scene().pump.status == PumpStatus::IntakeDry);
    dry.clear();
    assert(dry.addAirStone({80, 100}) && !dry.active());
    frames(dry, 60);
    assert(dry.scene().bubbles.empty());
    assert(dry.toggleAirStone({80, 100}) && dry.removeAirStone({80, 100}));

    Aquarium blocked(80, 80);
    blocked.materials().stroke({0, 78}, {80, 78}, 2, Material::Water);
    blocked.materials().stroke({62, 42}, {62, 42}, 2, Material::Stone);
    assert(blocked.setIntake({22, 78}) && blocked.setOutlet({62, 42}));
    frames(blocked, 1);
    assert(blocked.scene().pump.status == PumpStatus::OutletBlocked && !blocked.active());
    blocked.materials().stroke({62, 42}, {62, 42}, 2, Material::Stone, true);
    assert(blocked.scene().pump.status == PumpStatus::Running && blocked.active());
    const auto blockedMass = count(blocked, Material::Water);
    for (int i = 0; i < 4 && blocked.materials().materialAt({62, 42}) != Material::Water; ++i)
        frames(blocked, 1);
    assert(blocked.materials().materialAt({62, 42}) == Material::Water);
    assert(count(blocked, Material::Water) == blockedMass);

    const GlassfallFixture wall{{76, 0, 8, 120}, 201, GlassfallSubstrate::Card};
    Aquarium tank(160, 120, 4, 4, std::span(&wall, 1));
    auto &grid = tank.materials();
    grid.stroke({0, 0}, {160, 120}, 300, Material::Water);
    frames(tank, 1);
    const auto mass = count(tank, Material::Water);
    const Point inlet{22, 62}, outlet{138, 62};
    assert(tank.inspect({78, 62}).state == WaterState::Solid);
    assert(tank.inspect(inlet).state == WaterState::Wet);
    assert(tank.inspect({22, 62}).depth > tank.inspect({22, 18}).depth);
    grid.takeDirty();
    grid.takeFlowDirty();
    const auto still = tank.inspect(inlet);
    assert(still.velocity.x == 0 && still.velocity.y == 0);
    assert(grid.takeDirty().width == 0 && grid.takeFlowDirty().width == 0);
    assert(tank.setIntake(inlet) && tank.setOutlet(outlet));
    tank.togglePump();
    assert(tank.scene().pump.status == PumpStatus::Off);
    tank.dye(inlet, inlet, 3);
    grid.disturb(inlet, {45, 0}, 12);
    frames(tank, 30);
    for (int y = 0; y < grid.rows(); ++y)
        for (int x = 21; x < grid.columns(); ++x)
            assert(grid.pixels()[y * grid.columns() + x].g == 0);
    tank.dye(inlet, inlet, 3);
    tank.togglePump();
    assert(tank.scene().pump.status == PumpStatus::Running);
    const int outletIndex =
        int(outlet.y / grid.cellHeight()) * grid.columns() + int(outlet.x / grid.cellWidth());
    bool delivered = false;
    for (int i = 0; i < 20 && !delivered; ++i) {
        frames(tank, 1);
        assert(count(tank, Material::Water) == mass);
        delivered = grid.pixels()[outletIndex].g > 0;
    }
    assert(delivered && tank.inspect(outlet).velocity.x > 0);
    tank.cyclePumpRate();
    assert(tank.scene().pump.rate == 3);
    tank.reversePump();
    frames(tank, 1);
    assert(tank.inspect(inlet).velocity.x < 0);
    assert(count(tank, Material::Water) == mass);
    assert(tank.setOutlet({78, 62}));
    assert(tank.scene().pump.status == PumpStatus::OutletBlocked);
    tank.clearPump();
    tank.dye({0, 0}, {160, 120}, 300, true);
    for (const auto pixel : grid.pixels())
        assert(pixel.r != std::uint8_t(Material::Water) || !pixel.g);
    tank.dye(inlet, inlet, 3);
    tank.drain(inlet, inlet, 3);
    const int inletIndex =
        int(inlet.y / grid.cellHeight()) * grid.columns() + int(inlet.x / grid.cellWidth());
    assert(!grid.pixels()[inletIndex].a && !grid.pixels()[inletIndex].g);
    tank.clear();
    assert(tank.scene().pump.status == PumpStatus::Incomplete && !tank.active());

    Aquarium fallingDye(24, 40);
    fallingDye.materials().stroke({10, 6}, {10, 6}, 2, Material::Water);
    fallingDye.dye({10, 6}, {10, 6}, 2);
    frames(fallingDye, 2);
    assert(!fallingDye.materials().materialAt({10, 6}));
    assert(std::ranges::any_of(fallingDye.materials().pixels(), [](Pixel p) {
        return p.r == std::uint8_t(Material::Water) && p.g > 0;
    }));

    Aquarium faded(24, 24);
    faded.materials().stroke({10, 22}, {10, 22}, 2, Material::Water);
    faded.dye({10, 22}, {10, 22}, 2);
    frames(faded, 800);
    assert(!faded.active());
    assert(std::ranges::none_of(faded.materials().pixels(), [](Pixel p) { return p.g != 0; }));

    Aquarium pond(160, 120);
    pond.materials().stroke({0, 80}, {160, 80}, 40, Material::Water);
    frames(pond, 1);
    assert(pond.addAirStone({100, 105}));
    assert(!pond.addAirStone({101, 105}));
    frames(pond, 12);
    assert(!pond.scene().bubbles.empty());
    const auto bubble = pond.scene().bubbles.front();
    frames(pond, 6);
    assert(!pond.scene().bubbles.empty() &&
           pond.scene().bubbles.front().position.y < bubble.position.y);
    assert(pond.toggleAirStone({100, 105}));
    assert(!pond.scene().airStones.front().enabled);
    assert(pond.removeAirStone({100, 105}) && pond.scene().airStones.empty());
    pond.clear();
    pond.materials().stroke({0, 80}, {160, 80}, 40, Material::Water);
    frames(pond, 1);
    assert(flowAmplitude(pond.materials()) == 0);
    assert(pond.addAnimal(Species::Fish, {60, 55}));
    bool woke = false, flowing = false;
    for (int i = 0; i < 40; ++i) {
        frames(pond, 1);
        woke |= !pond.scene().wakes.empty();
        flowing |= flowAmplitude(pond.materials()) > 0;
    }
    assert(woke && flowing);
    const auto animal = pond.scene().animals.front();
    const auto wakeCount = pond.scene().wakes.size();
    assert(!pond.advance(0));
    assert(same(animal.bounds, pond.scene().animals.front().bounds) &&
           wakeCount == pond.scene().wakes.size());
    pond.clear();
    assert(pond.scene().airStones.empty() && pond.scene().bubbles.empty() &&
           pond.scene().wakes.empty() && !pond.active());
}
void freezeFilterAndAnimalProbe() {
    const auto setup = [](Aquarium &tank) {
        tank.materials().stroke({0, 80}, {160, 80}, 40, Material::Water);
        assert(tank.addAnimal(Species::Fish, {60, 55}));
        assert(tank.addScenery(SceneryKind::Rock, {130, 55}));
        assert(tank.addAirStone({85, 108}));
        assert(tank.setIntake({22, 90}) && tank.setOutlet({106, 90}));
        tank.dye({22, 90}, {22, 90}, 3);
    };
    const auto samePixels = [](const Glassfall &a, const Glassfall &b) {
        return std::equal(
            a.pixels().begin(), a.pixels().end(), b.pixels().begin(),
            [](Pixel x, Pixel y) { return x.r == y.r && x.g == y.g && x.b == y.b && x.a == y.a; });
    };
    Aquarium frozen(160, 120, 27), reference(160, 120, 27);
    setup(frozen);
    setup(reference);
    frozen.advance(1. / 120.);
    reference.advance(1. / 120.);
    frozen.setFrozen(true);
    reference.setFrozen(true);
    frozen.paint({18, 18}, {18, 18}, 2, Material::Water);
    reference.paint({18, 18}, {18, 18}, 2, Material::Water);
    assert(frozen.frozen() && !frozen.active());
    const auto fish = frozen.scene().animals.front();
    const auto rock = frozen.scene().scenery.front();
    const auto probe = frozen.animalAt(middle(fish.bounds));
    assert(probe && probe->id == fish.id && probe->species == Species::Fish &&
           probe->hunger == fish.hunger && probe->growth == fish.growth);
    assert(!frozen.animalAt({5, 5}));
    frozen.materials().takeDirty();
    frozen.materials().takeFlowDirty();
    assert(frozen.animalAt(middle(fish.bounds)));
    assert(frozen.materials().takeDirty().width == 0 &&
           frozen.materials().takeFlowDirty().width == 0);
    assert(!frozen.advance(60));
    assert(frozen.materials().materialAt({18, 18}) == Material::Water);
    assert(same(frozen.scene().animals.front().bounds, fish.bounds) &&
           same(frozen.scene().scenery.front().bounds, rock.bounds));
    assert(samePixels(frozen.materials(), reference.materials()));
    assert(frozen.stepOnce());
    assert(!frozen.materials().materialAt({18, 18}));
    reference.setFrozen(false);
    assert(reference.advance(1. / 30.));
    reference.setFrozen(true);
    assert(samePixels(frozen.materials(), reference.materials()));
    assert(same(frozen.scene().animals.front().bounds, reference.scene().animals.front().bounds));
    assert(same(frozen.scene().scenery.front().bounds, reference.scene().scenery.front().bounds));
    frozen.setFrozen(false);
    assert(!frozen.advance(0));
    assert(!frozen.stepOnce());
    assert(frozen.advance(1. / 30.));
    assert(reference.stepOnce());
    assert(samePixels(frozen.materials(), reference.materials()));
    assert(same(frozen.scene().animals.front().bounds, reference.scene().animals.front().bounds));

    Aquarium overlap(160, 120, 2);
    fill(overlap, 160, 120);
    assert(overlap.addAnimal(Species::Fish, {80, 60}));
    assert(overlap.addAnimal(Species::Predator, {80, 60}));
    const auto top = overlap.animalAt({80, 60});
    assert(top && top->species == Species::Predator &&
           top->id == overlap.scene().animals.back().id);

    const Point inlet{22, 62}, outlet{138, 62}, untouched{82, 62};
    const auto concentration = [](const Aquarium &tank, Point at) {
        const auto &grid = tank.materials();
        const int x = int(at.x / grid.cellWidth()), y = int(at.y / grid.cellHeight());
        return grid.pixels()[y * grid.columns() + x].g;
    };
    const auto prepare = [&](Aquarium &tank, bool filtered) {
        tank.materials().stroke({0, 0}, {160, 120}, 300, Material::Water);
        assert(tank.setIntake(inlet) && tank.setOutlet(outlet));
        tank.dye(inlet, inlet, 3);
        tank.dye(untouched, untouched, 3);
        if (filtered)
            tank.togglePumpFilter();
        tank.setFrozen(true);
    };
    Aquarium bypass(160, 120), filter(160, 120);
    prepare(bypass, false);
    prepare(filter, true);
    const auto mass = count(filter, Material::Water);
    assert(!bypass.scene().pump.filterDye && filter.scene().pump.filterDye);
    bypass.stepOnce();
    filter.stepOnce();
    assert(bypass.stepOnce() && filter.stepOnce());
    assert(concentration(bypass, outlet) > 0 && concentration(filter, outlet) == 0);
    assert(concentration(filter, untouched) == 255);
    assert(count(filter, Material::Water) == mass && count(bypass, Material::Water) == mass);
    filter.clearPump();
    assert(filter.scene().pump.filterDye);
    assert(filter.setIntake(outlet) && filter.setOutlet(inlet));
    filter.dye(outlet, outlet, 3);
    filter.stepOnce();
    assert(filter.stepOnce());
    assert(concentration(filter, inlet) == 0 && count(filter, Material::Water) == mass);
    filter.togglePumpFilter();
    assert(!filter.scene().pump.filterDye);
    filter.dye(outlet, outlet, 3);
    filter.stepOnce();
    assert(filter.stepOnce());
    assert(concentration(filter, inlet) > 0 && count(filter, Material::Water) == mass);

    Aquarium blocked(160, 120);
    blocked.materials().stroke(outlet, outlet, 3, Material::Stone);
    blocked.materials().pour({0, 0}, {160, 120}, 300, Material::Water);
    assert(blocked.setIntake(inlet) && blocked.setOutlet(outlet));
    blocked.dye(inlet, inlet, 3);
    blocked.togglePumpFilter();
    blocked.setFrozen(true);
    const auto blockedMass = count(blocked, Material::Water);
    assert(blocked.scene().pump.status == PumpStatus::OutletBlocked);
    blocked.stepOnce();
    blocked.stepOnce();
    assert(concentration(blocked, inlet) == 255 && count(blocked, Material::Water) == blockedMass);
    blocked.clear();
    assert(blocked.frozen() && !blocked.active() && !blocked.scene().pump.filterDye);

    Aquarium air(160, 120);
    air.materials().stroke({0, 118}, {160, 118}, 2, Material::Water);
    const Point bottom{22, 118}, sky{122, 42};
    assert(air.setIntake(bottom) && air.setOutlet(sky));
    air.dye(bottom, bottom, 3);
    air.togglePumpFilter();
    air.setFrozen(true);
    const auto airMass = count(air, Material::Water);
    air.stepOnce();
    air.stepOnce();
    assert(air.materials().materialAt(sky) == Material::Water);
    assert(concentration(air, sky) == 0 && count(air, Material::Water) == airMass);

    Aquarium dry(160, 120);
    dry.materials().stroke({0, 118}, {160, 118}, 2, Material::Water);
    assert(dry.setIntake({22, 42}) && dry.setOutlet({122, 118}));
    dry.dye({122, 118}, {122, 118}, 3);
    dry.togglePumpFilter();
    dry.setFrozen(true);
    const auto dryMass = count(dry, Material::Water);
    assert(dry.scene().pump.status == PumpStatus::IntakeDry);
    dry.stepOnce();
    dry.stepOnce();
    assert(concentration(dry, {122, 118}) == 255 && count(dry, Material::Water) == dryMass);

    Aquarium paused(160, 120);
    prepare(paused, true);
    paused.togglePump();
    assert(paused.scene().pump.status == PumpStatus::Off);
    paused.stepOnce();
    paused.stepOnce();
    assert(concentration(paused, inlet) == 255 && concentration(paused, outlet) == 0);
    paused.togglePump();
    paused.stepOnce();
    paused.stepOnce();
    assert(concentration(paused, outlet) == 0);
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
    for (int y = 0; y < tank.materials().rows(); ++y)
        for (int x = 0; x < tank.materials().columns(); ++x) {
            const Point cell{(x + .5f) * 4, (y + .5f) * 4};
            tank.materials().stroke(cell, cell, 2, Material::Water);
        }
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
    gravityAndFlow();
    unifiedMaterials();
    flowTools();
    freezeFilterAndAnimalProbe();
    pausedAndBounds();
}
