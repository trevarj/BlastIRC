#include "games/fuse_jump.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace blast::games;

namespace {
void tick(FuseJump &game, int frames = 1) {
    for (int i = 0; i < frames; ++i)
        game.advance(1. / 120.);
}

float center(Rect r) { return r.x + r.width / 2; }

void emptyAndLaunch() {
    FuseJump game(200, 300);
    const auto initial = game.scene();
    assert(initial.state == RunState::Playing && !initial.started && !initial.platforms.empty());
    assert(game.sources().empty());
    assert(std::ranges::all_of(initial.platforms, [](const auto &p) { return p.source == 0; }));
    assert(!game.advance(0));
    assert(!game.scene().started && game.scene().player.y == initial.player.y);
    game.start();
    const auto launched = game.scene();
    assert(launched.started && launched.velocity.y < 0);
    tick(game, 12);
    assert(game.scene().player.y < initial.player.y && game.scene().altitude > 0);
}

void sourcesAndLiveArrivals() {
    const std::array sources{JumpSource{101, 42}, JumpSource{202, 68}, JumpSource{303, 92}};
    FuseJump game(40, 300, sources, 9);
    assert(game.sources().size() == sources.size());
    const auto initial = game.scene();
    const std::vector<JumpPlatform> platforms(initial.platforms.begin(), initial.platforms.end());
    assert(std::ranges::all_of(platforms, [&](const auto &p) {
        return std::ranges::any_of(sources, [&](const auto &s) { return p.source == s.id; });
    }));
    for (const auto &source : sources)
        assert(std::ranges::any_of(platforms, [&](const auto &p) { return p.source == source.id; }));

    const std::array additions{JumpSource{404, 58}, JumpSource{101, 42}};
    assert(game.addSources(additions));
    assert(!game.addSources(additions));
    const auto unchanged = game.scene();
    assert(unchanged.platforms.size() == platforms.size());
    for (std::size_t i = 0; i < platforms.size(); ++i) {
        const auto &before = platforms[i], &after = unchanged.platforms[i];
        assert(before.id == after.id && before.source == after.source && before.kind == after.kind &&
               before.bounds.x == after.bounds.x && before.bounds.y == after.bounds.y &&
               before.bounds.width == after.bounds.width && before.bounds.height == after.bounds.height);
    }
    game.boost();
    bool foundLive = false;
    for (int i = 0; i < 1440 && !foundLive && game.scene().state == RunState::Playing; ++i) {
        tick(game);
        foundLive = std::ranges::any_of(game.scene().platforms,
                                        [](const auto &p) { return p.source == 404; });
    }
    assert(foundLive);
}

void reachableGeneratedRoute() {
    // Follow every possible safe relay/spring edge, not any particular random route.
    // The guaranteed route spans the full initially generated screen and overscan.
    for (float width : {200.f, 320.f, 960.f}) {
        for (std::uint64_t seed = 1; seed <= 16; ++seed) {
            FuseJump game(width, 300, {}, seed);
            const auto view = game.scene();
            std::vector<JumpPlatform> platforms(view.platforms.begin(), view.platforms.end());
            std::ranges::sort(platforms, [](const auto &a, const auto &b) {
                return a.bounds.y > b.bounds.y;
            });
            std::vector<bool> reachable(platforms.size());
            reachable.front() = true;
            bool reachedTop = false;
            for (std::size_t i = 0; i < platforms.size(); ++i) {
                if (!reachable[i])
                    continue;
                reachedTop |= platforms[i].bounds.y <= -125;
                for (std::size_t j = i + 1; j < platforms.size(); ++j) {
                    const auto &p = platforms[j];
                    if (p.kind != JumpPlatformKind::Relay && p.kind != JumpPlatformKind::Spring)
                        continue;
                    const float rise = platforms[i].bounds.y - p.bounds.y;
                    const float dx = std::abs(std::remainder(center(p.bounds) - center(platforms[i].bounds), width));
                    if (rise > 0 && rise <= 66.01f && dx <= 56.01f)
                        reachable[j] = true;
                }
            }
            assert(reachedTop);

            if (width == 960.f) {
                unsigned sideTracks = 0;
                for (const auto &side : platforms) {
                    if (side.kind == JumpPlatformKind::Relay || side.kind == JumpPlatformKind::Spring)
                        continue;
                    ++sideTracks;
                    assert(std::ranges::any_of(platforms, [&](const auto &main) {
                        if (main.kind != JumpPlatformKind::Relay &&
                            main.kind != JumpPlatformKind::Spring)
                            return false;
                        const float drop = side.bounds.y - main.bounds.y;
                        const float dx = std::abs(std::remainder(
                            center(side.bounds) - center(main.bounds), width));
                        const float gap = std::max(0.f, dx - (side.bounds.width + main.bounds.width) / 2);
                        return drop >= 0 && drop <= 32 && gap <= 150;
                    }));
                }
                assert(sideTracks > 0);
            }
        }
    }
}

void bounceAndCamera() {
    // The narrow course has one centered route, so no steering is needed.
    FuseJump game(40, 300, {}, 17);
    game.start();
    bool falling = false, bounced = false;
    for (int i = 0; i < 1440 && game.scene().state == RunState::Playing; ++i) {
        tick(game);
        const auto scene = game.scene();
        if (scene.velocity.y > 0)
            falling = true;
        if (falling && scene.velocity.y < 0)
            bounced = true;
    }
    const auto scene = game.scene();
    assert(bounced && scene.state == RunState::Playing);
    assert(scene.altitude > 150 && scene.score > 0 && scene.camera < 0);
    assert(scene.word == "FUSE" && (scene.letters != 0 || scene.wordsCompleted != 0));
}

void wrapAndRestart() {
    FuseJump game(160, 300, {}, 3);
    game.setMove(1);
    game.start();
    float previous = center(game.scene().player);
    bool wrapped = false;
    for (int i = 0; i < 300 && game.scene().state == RunState::Playing; ++i) {
        tick(game);
        const float x = center(game.scene().player);
        if (previous - x > 80)
            wrapped = true;
        previous = x;
    }
    assert(wrapped);

    // In a wide course, steer away from the first bonus lane and the central
    // relay route. Unlike constant steering on a narrow wrapping course, this
    // deliberately misses both routes before reaching the screen edge.
    FuseJump falling(960, 300, {}, 3);
    const auto course = falling.scene();
    const auto side = std::ranges::find_if(course.platforms, [](const auto &p) {
        return p.kind == JumpPlatformKind::Slipper;
    });
    assert(side != course.platforms.end());
    falling.setMove(center(side->bounds) > center(course.player) ? -1 : 1);
    falling.start();
    for (int i = 0; i < 1200 && falling.scene().state == RunState::Playing; ++i)
        tick(falling);
    assert(falling.scene().state == RunState::Dead);
    const auto dead = falling.scene();
    assert(!falling.advance(1));
    assert(falling.scene().player.x == dead.player.x && falling.scene().player.y == dead.player.y);
    falling.reset();
    const auto reset = falling.scene();
    assert(reset.state == RunState::Playing && !reset.started && reset.score == 0 &&
           reset.altitude == 0 && reset.best >= dead.score && reset.shots.empty());
    falling.start();
    tick(falling, 12);
    assert(falling.scene().started && falling.scene().altitude > 0);
}

void firingAndBoost() {
    FuseJump game(200, 300);
    const auto initial = game.scene();
    game.fire();
    assert(game.scene().started && game.scene().shots.size() == 1);
    game.fire();
    assert(game.scene().shots.size() == 1);
    tick(game, 30);
    game.fire();
    assert(game.scene().shots.size() == 2);
    const auto before = game.scene();
    game.boost();
    const auto boosted = game.scene();
    assert(initial.charge >= before.boostCost &&
           boosted.charge == before.charge - before.boostCost &&
           boosted.velocity.y < before.velocity.y && boosted.thrust > 0);
    game.boost();
    assert(game.scene().charge == boosted.charge);
    game.reset();
    assert(!game.scene().started && game.scene().charge == initial.charge && game.scene().shots.empty());
}
void progressiveBoosts() {
    FuseJump game(40, 300, {}, 17);
    const auto starter = game.scene();
    assert(starter.tier == JumpBoostKind::Spring && starter.charge >= starter.boostCost &&
           starter.nextUpgrade > 0);
    game.boost();
    const float springVelocity = game.scene().velocity.y;
    assert(game.scene().thrustKind == JumpBoostKind::Spring && springVelocity < 0);

    bool sawUpgrade = false;
    for (int i = 0; i < 1440 && game.scene().tier == JumpBoostKind::Spring &&
                    game.scene().state == RunState::Playing; ++i) {
        tick(game);
        sawUpgrade |= std::ranges::any_of(game.scene().feedback, [](const auto &effect) {
            return effect.kind == JumpFeedbackKind::Upgrade;
        });
    }
    const auto propeller = game.scene();
    assert(propeller.state == RunState::Playing && propeller.tier == JumpBoostKind::Propeller &&
           propeller.altitude >= starter.nextUpgrade && propeller.charge >= propeller.boostCost &&
           propeller.boostCost > starter.boostCost && sawUpgrade);
    game.boost();
    const auto propelled = game.scene();
    assert(propelled.thrustKind == JumpBoostKind::Propeller &&
           propelled.charge == propeller.charge - propeller.boostCost &&
           propelled.velocity.y < springVelocity);

    sawUpgrade = false;
    for (int i = 0; i < 2400 && game.scene().tier == JumpBoostKind::Propeller &&
                    game.scene().state == RunState::Playing; ++i) {
        tick(game);
        sawUpgrade |= std::ranges::any_of(game.scene().feedback, [](const auto &effect) {
            return effect.kind == JumpFeedbackKind::Upgrade;
        });
    }
    const auto rocket = game.scene();
    assert(rocket.state == RunState::Playing && rocket.tier == JumpBoostKind::Rocket &&
           rocket.altitude >= propeller.nextUpgrade && rocket.charge >= rocket.boostCost &&
           rocket.boostCost > propeller.boostCost && sawUpgrade);
    game.boost();
    const auto fired = game.scene();
    assert(fired.thrustKind == JumpBoostKind::Rocket &&
           fired.charge == rocket.charge - rocket.boostCost &&
           fired.velocity.y < propelled.velocity.y);
    game.reset();
    assert(game.scene().tier == JumpBoostKind::Spring && game.scene().charge == starter.charge);
}
void jumpBoots() {
    FuseJump game(40, 300, {}, 17);
    const auto starter = game.scene();
    const auto boots = std::ranges::find(starter.pickups, JumpPickupKind::Boots, &JumpPickup::kind);
    assert(boots != starter.pickups.end());
    assert(starter.player.y + starter.player.height - (boots->bounds.y + boots->bounds.height) >
           starter.nextUpgrade);
    assert(std::ranges::any_of(starter.platforms, [&](const auto &p) {
        return p.kind == JumpPlatformKind::Spring && center(p.bounds) == center(boots->bounds) &&
               p.bounds.y > boots->bounds.y + boots->bounds.height &&
               p.bounds.y - boots->bounds.y < 40;
    }));

    for (int i = 0; i < 1440 && game.scene().state == RunState::Playing &&
                    game.scene().bootsThrust == 0; ++i)
        tick(game);
    const auto launch = game.scene();
    assert(launch.state == RunState::Playing && launch.tier == JumpBoostKind::Propeller &&
           launch.bootsThrust > 0 && launch.velocity.y < -900);
    assert(std::ranges::any_of(launch.feedback, [](const auto &effect) {
        return effect.kind == JumpFeedbackKind::BootsLaunch;
    }));
    assert(std::ranges::none_of(launch.pickups,
                                [](const auto &p) { return p.kind == JumpPickupKind::Boots; }));

    game.setMove(1);
    tick(game, 8);
    const auto steering = game.scene();
    assert(steering.velocity.x > 0 && center(steering.player) > center(launch.player) &&
           steering.velocity.y < 0 && steering.bootsThrust > 0);
    game.setMove(0);
    float top = steering.player.y;
    for (int i = 0; i < 180 && game.scene().velocity.y < 0; ++i) {
        tick(game);
        top = std::min(top, game.scene().player.y);
    }
    const auto apex = game.scene();
    const float climb = launch.player.y - top;
    assert(apex.state == RunState::Playing && apex.bootsThrust == 0 && apex.velocity.y >= 0);
    assert(climb > 250 && climb < 360);
    assert(apex.camera < launch.camera && apex.altitude > launch.altitude);
    game.reset();
    assert(game.scene().bootsThrust == 0 && game.scene().elapsed == 0);
}
} // namespace

int main() {
    emptyAndLaunch();
    sourcesAndLiveArrivals();
    reachableGeneratedRoute();
    bounceAndCamera();
    wrapAndRestart();
    firingAndBoost();
    progressiveBoosts();
    jumpBoots();
}
