#include "chat_games.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>

namespace blast::games {
namespace {
constexpr double climbStep = 1. / 60.;
constexpr std::size_t maxTerrain = 4096, maxWords = 512, maxDrops = 12, maxHazards = 8,
                      maxProjectiles = 24, maxFeedback = 24, maxSeen = 512;
constexpr float playerWidth = 16, playerHeight = 20, scaffoldReach = 76;
constexpr int fuelScale = 60, fullTank = 360 * fuelScale,
              maxTank = FuseClimb::fuelCapacity * fuelScale;
constexpr int boltFuel = 2 * fuelScale, refundFuel = 65 * fuelScale, thrustFuel = 26;
constexpr int armorFuel = 4 * fuelScale;
constexpr int jumpGraceTicks = 6;
constexpr std::size_t maxAvatars = 96, maxSupports = 512;
constexpr auto noWord = std::numeric_limits<std::size_t>::max();

bool overlaps(Rect a, Rect b) {
    return a.x < b.x + b.width && a.x + a.width > b.x && a.y < b.y + b.height &&
           a.y + a.height > b.y;
}
Rect clipped(Rect r, float width, float height) {
    const float left = std::clamp(r.x, 0.f, width), top = std::clamp(r.y, 0.f, height);
    const float right = std::clamp(r.x + r.width, 0.f, width);
    const float bottom = std::clamp(r.y + r.height, 0.f, height);
    return {left, top, std::max(0.f, right - left), std::max(0.f, bottom - top)};
}
std::string normalized(std::string_view text) {
    std::string result;
    result.reserve(std::min<std::size_t>(text.size(), 64));
    for (unsigned char c : text) {
        if (result.size() == 64)
            break;
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 128)
            result.push_back(static_cast<char>(c));
    }
    return result;
}
std::uint64_t hash(std::string_view text, std::uint64_t seed) {
    auto value = 1469598103934665603ULL ^ seed;
    for (unsigned char c : text) {
        value ^= c;
        value *= 1099511628211ULL;
    }
    return value;
}
bool common(std::string_view word) {
    constexpr std::string_view words[] = {
        "a",  "an", "and", "are",  "but", "for",  "from", "have", "hello", "how",  "is", "it",
        "of", "on", "or",  "that", "the", "this", "to",   "was",  "we",    "with", "you"};
    return std::ranges::find(words, word) != std::end(words);
}
// Segment intersection returns the first entry parameter in [0,1].
float segment(Rect rect, Point a, Point b) {
    float first = 0, last = 1;
    auto clip = [&](float origin, float delta, float lo, float hi) {
        if (delta == 0)
            return origin >= lo && origin <= hi;
        float start = (lo - origin) / delta, end = (hi - origin) / delta;
        if (start > end)
            std::swap(start, end);
        first = std::max(first, start);
        last = std::min(last, end);
        return first <= last;
    };
    return clip(a.x, b.x - a.x, rect.x, rect.x + rect.width) &&
                   clip(a.y, b.y - a.y, rect.y, rect.y + rect.height)
               ? first
               : std::numeric_limits<float>::infinity();
}
} // namespace

struct FuseClimb::Impl {
    enum class Recipe { None, Fuel, Jump, Shield, Bomb, Mite };
    float width, height, move = 0, vx = 0, vy = 0;
    double accumulator = 0;
    bool grounded = false, thrust = false, thrusting = false;
    int jumpBuffer = 0, coyote = 0;
    int fuel = fullTank, shields = 0, jumpBoost = 0, scrap = 0;
    std::size_t scaffolds = 0;
    std::uint64_t nextScaffoldId = 1, standingScaffoldId = 0, elapsedTicks = 0;
    std::optional<std::uint64_t> bestTicks;
    bool started = false, ranked = true, newBest = false, usedThrust = false, usedScaffold = false;
    bool noThrustMedal = false, noScaffoldMedal = false;
    bool bestNoThrustMedal = false, bestNoScaffoldMedal = false, courseChangedAfterFinish = false;
    RunState state = RunState::Playing;
    struct Contact {
        SupportKind kind = SupportKind::None;
        std::uint64_t id = 0;
        bool operator==(const Contact &) const = default;
    };
    Contact contact{};
    Rect player, goal;
    std::uint64_t seed;
    std::size_t nextWord = 0;
    std::vector<TerrainCell> terrain, pristine;
    struct Arrival {
        std::size_t begin, end, firstAvatar, endAvatar;
        float remaining, initial;
    };
    std::vector<Arrival> arrivals;
    std::vector<std::uint64_t> supportIds;
    std::vector<AvatarTarget> avatarSeats;
    std::vector<AvatarState> avatars;
    std::vector<Recipe> recipes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> admitted;
    std::vector<Pickup> pickups;
    std::vector<Hazard> hazards;
    std::vector<float> hazardVelocity;
    std::vector<Projectile> projectiles;
    std::vector<Point> velocities;
    std::vector<Feedback> feedback;
    std::vector<std::uint64_t> revealed;
    std::vector<std::pair<std::string, unsigned>> frequencies;

    Impl(float w, float h, std::span<const Word> words, std::uint64_t sourceSeed,
         std::span<const AvatarTarget> shownAvatars, std::span<const SceneSupport> supports)
        : width(w), height(h), seed(sourceSeed) {
        terrain.reserve(maxTerrain);
        pristine.reserve(maxTerrain);
        arrivals.reserve(maxWords);
        recipes.reserve(maxWords);
        admitted.reserve(maxWords);
        pickups.reserve(maxDrops + maxAvatars);
        avatarSeats.reserve(maxAvatars);
        supportIds.reserve(maxSupports);
        avatars.reserve(maxAvatars);
        hazards.reserve(maxHazards);
        hazardVelocity.reserve(maxHazards);
        projectiles.reserve(maxProjectiles);
        velocities.reserve(maxProjectiles);
        feedback.reserve(maxFeedback);
        revealed.reserve(maxSeen);
        frequencies.reserve(256);
        goal = {std::max(0.f, width * .5f - 12), 2, std::min(24.f, width), 13};
        player = {std::max(0.f, (width - playerWidth) * .5f),
                  std::max(0.f, height - 8 - playerHeight), std::min(playerWidth, width),
                  std::min(playerHeight, height)};
        for (const auto &word : words.first(std::min(words.size(), maxWords)))
            remember(word.text);
        constexpr auto nativeLimit = maxTerrain - FuseClimb::scrapCapacity - 1;
        for (const auto &word : words) {
            if (nextWord >= maxWords || terrain.size() >= nativeLimit - maxSupports)
                break;
            addTerrain(word, false, 0, nativeLimit - maxSupports);
            recipes.push_back(recipe(word));
            admitted.emplace_back(word.message, word.id);
        }
        for (const auto &support : supports) {
            if (supportIds.size() == maxSupports)
                break;
            if (validSupport(support))
                addSupport(support, false, 0);
        }
        terrain.push_back({{0, height - 8, width, 8}, 0, noWord, noWord});
        pristine = terrain;
        for (const auto &avatar : shownAvatars) {
            if (avatarSeats.size() == maxAvatars)
                break;
            if (validAvatar(avatar) &&
                std::ranges::find(avatarSeats, avatar.id, &AvatarTarget::id) == avatarSeats.end())
                avatarSeats.push_back(avatar);
        }
        reset();
    }
    bool validSupport(const SceneSupport &support) const {
        const auto &r = support.bounds;
        return support.id && support.kind != SupportKind::None &&
               support.kind != SupportKind::Avatar && r.y >= 0 && r.y < height - 8 &&
               clipped(r, width, height - 8).width > 0 && r.height > 0 &&
               std::ranges::find(supportIds, support.id) == supportIds.end();
    }
    void addSupport(const SceneSupport &support, bool moving, float lift) {
        auto r = clipped(support.bounds, width, height - 8);
        r.y -= lift;
        terrain.push_back(
            {r, 0, noWord, noWord, true, moving, false, true, support.kind, support.id});
        supportIds.push_back(support.id);
    }
    bool validAvatar(const AvatarTarget &avatar) const {
        const auto &r = avatar.bounds;
        return avatar.id != 0 && r.x >= 0 && r.y >= 0 && r.width >= 6 && r.height >= 6 &&
               r.x + r.width <= width && r.y + r.height <= height - 8;
    }
    std::optional<Rect> scaffold(Point target) const {
        if (state != RunState::Playing || !scrap || scaffolds >= FuseClimb::scrapCapacity ||
            !std::isfinite(target.x) || !std::isfinite(target.y) ||
            std::hypot(target.x - player.x - player.width * .5f,
                       target.y - player.y - player.height * .5f) > scaffoldReach)
            return {};
        const float span = std::min(width, 36.f);
        const Rect seat{std::clamp(std::round(target.x) - span * .5f, 0.f, width - span),
                        std::round(target.y), span, 4};
        if (seat.y < 2 || seat.y + seat.height > height - 8 || overlaps(seat, goal) ||
            overlaps(seat, player) ||
            std::ranges::any_of(
                terrain,
                [&](const auto &cell) { return cell.solid && overlaps(seat, cell.bounds); }) ||
            std::ranges::any_of(avatars, [&](const auto &avatar) {
                return avatar.health > 0 && overlaps(seat, avatar.bounds);
            }))
            return {};
        for (const auto &row : arrivals) {
            if (row.remaining <= 0)
                continue;
            for (std::size_t i = row.begin; i < row.end; ++i) {
                auto bounds = terrain[i].bounds;
                bounds.y += row.remaining;
                if (terrain[i].solid && overlaps(seat, bounds))
                    return {};
            }
            for (std::size_t i = row.firstAvatar; i < row.endAvatar; ++i)
                if (avatars[i].health > 0 && overlaps(seat, avatarSeats[i].bounds))
                    return {};
        }
        return seat;
    }
    bool build(Point target) {
        const auto seat = scaffold(target);
        if (!seat || terrain.size() == maxTerrain)
            return false;
        terrain.push_back({*seat, 0, noWord, noWord, true, false, true, false, SupportKind::None,
                           nextScaffoldId++});
        --scrap;
        ++scaffolds;
        started = usedScaffold = true;
        return true;
    }
    std::optional<std::size_t> scaffoldAt(Point target) const {
        if (state != RunState::Playing || !std::isfinite(target.x) || !std::isfinite(target.y))
            return {};
        std::optional<std::size_t> closest;
        float best = 100.f;
        const float px = player.x + player.width * .5f, py = player.y + player.height * .5f;
        for (std::size_t i = terrain.size() - scaffolds; i < terrain.size(); ++i) {
            const auto &r = terrain[i].bounds;
            const float rx = std::clamp(px, r.x, r.x + r.width) - px;
            const float ry = std::clamp(py, r.y, r.y + r.height) - py;
            if (rx * rx + ry * ry > scaffoldReach * scaffoldReach)
                continue;
            const float dx = target.x - std::clamp(target.x, r.x, r.x + r.width);
            const float dy = target.y - std::clamp(target.y, r.y, r.y + r.height);
            const float distance = dx * dx + dy * dy;
            if (distance <= best) {
                best = distance;
                closest = i;
            }
        }
        return closest;
    }
    unsigned remember(std::string_view text) {
        auto word = normalized(text);
        if (word.empty())
            return 0;
        for (auto &entry : frequencies)
            if (entry.first == word)
                return ++entry.second;
        if (frequencies.size() < 256)
            frequencies.emplace_back(std::move(word), 1);
        return 1;
    }
    Recipe recipe(const Word &word) const {
        const auto text = normalized(word.text);
        if (text == "jump")
            return Recipe::Jump;
        if (text == "boom")
            return Recipe::Bomb;
        const auto found =
            std::ranges::find(frequencies, text, &std::pair<std::string, unsigned>::first);
        if (common(text) || (found != frequencies.end() && found->second > 1))
            return Recipe::Fuel;
        if (text.size() < 6)
            return Recipe::None;
        const auto choice = hash(text, seed ^ word.message ^ word.id);
        if (choice % 5 == 0)
            return choice % 2 ? Recipe::Bomb : Recipe::Mite;
        return choice % 3 == 0 ? Recipe::Shield : choice % 3 == 1 ? Recipe::Jump : Recipe::Fuel;
    }
    void addTerrain(const Word &word, bool moving, float lift, std::size_t limit) {
        const auto index = nextWord++;
        for (std::size_t i = 0; i < word.graphemes.size() && terrain.size() < limit; ++i) {
            auto r = clipped(word.graphemes[i].bounds, width, height);
            if (r.width > 0 && r.height > 0 && (moving || !overlaps(r, player))) {
                r.y -= lift;
                terrain.push_back({r, word.message, index, i, true, moving});
            }
        }
    }
    void effect(Point p, FeedbackKind kind = FeedbackKind::Spark,
                SupportKind support = SupportKind::None) {
        if (feedback.size() == maxFeedback)
            feedback.erase(feedback.begin());
        feedback.push_back({p, 0, kind, support});
    }
    void reset() {
        if (courseChangedAfterFinish) {
            bestTicks.reset();
            bestNoThrustMedal = bestNoScaffoldMedal = false;
            courseChangedAfterFinish = false;
        }
        terrain = pristine;
        scaffolds = 0;
        nextScaffoldId = 1;
        standingScaffoldId = elapsedTicks = 0;
        jumpBuffer = coyote = 0;
        started = newBest = usedThrust = usedScaffold = false;
        noThrustMedal = noScaffoldMedal = false;
        ranked = true;
        scrap = std::clamp(int(std::ceil(height / 38)) + 2, 6, FuseClimb::scrapCapacity);
        avatars.clear();
        for (const auto &avatar : avatarSeats)
            avatars.push_back({avatar.bounds, avatar.id});
        player = {std::max(0.f, (width - playerWidth) * .5f),
                  std::max(0.f, height - 8 - playerHeight), std::min(playerWidth, width),
                  std::min(playerHeight, height)};
        pickups.clear();
        hazards.clear();
        hazardVelocity.clear();
        projectiles.clear();
        velocities.clear();
        feedback.clear();
        revealed.clear();
        vx = vy = move = 0;
        fuel = fullTank;
        shields = jumpBoost = 0;
        grounded = true;
        contact = {};
        thrust = thrusting = false;
        for (auto &arrival : arrivals) {
            arrival.remaining = arrival.initial;
            for (std::size_t i = arrival.firstAvatar; i < arrival.endAvatar; ++i) {
                avatars[i].bounds.y -= arrival.initial;
                avatars[i].moving = true;
            }
        }
        accumulator = 0;
        state = RunState::Playing;
    }
    void damage() {
        if (shields > 0) {
            --shields;
            effect({player.x + player.width * .5f, player.y + player.height * .5f});
        } else {
            state = RunState::Dead;
            jumpBuffer = coyote = 0;
        }
    }
    bool addLive(std::span<const Word> words, std::span<const AvatarTarget> shownAvatars,
                 std::span<const SceneSupport> supports, bool animate) {
        if ((words.empty() && supports.empty()) || words.size() > maxWords - nextWord ||
            shownAvatars.size() > maxAvatars - avatars.size() ||
            supports.size() > maxSupports - supportIds.size())
            return false;
        const auto available = maxTerrain - FuseClimb::scrapCapacity - pristine.size();
        std::size_t count = supports.size();
        if (count > available)
            return false;
        float lift = 48;
        for (std::size_t i = 0; i < supports.size(); ++i) {
            const auto &support = supports[i];
            if (!validSupport(support) ||
                overlaps(clipped(support.bounds, width, height), player) ||
                std::ranges::find(supports.first(i), support.id, &SceneSupport::id) !=
                    supports.first(i).end())
                return false;
            lift = std::min(lift, support.bounds.y);
        }
        for (std::size_t i = 0; i < words.size(); ++i) {
            const auto &word = words[i];
            const auto identity = std::pair{word.message, word.id};
            if (std::ranges::find(admitted, identity) != admitted.end() ||
                std::ranges::any_of(words.first(i), [&](const auto &previous) {
                    return std::pair{previous.message, previous.id} == identity;
                }))
                return false;
            const auto before = count;
            for (const auto &glyph : word.graphemes) {
                const auto r = clipped(glyph.bounds, width, height);
                if (overlaps(r, player))
                    return false;
                if (r.width > 0 && r.height > 0) {
                    if (++count > available)
                        return false;
                    lift = std::min(lift, r.y);
                }
            }
            if (count == before)
                return false;
        }
        for (std::size_t i = 0; i < shownAvatars.size(); ++i) {
            const auto &avatar = shownAvatars[i];
            if (!validAvatar(avatar) ||
                std::ranges::find(avatarSeats, avatar.id, &AvatarTarget::id) != avatarSeats.end() ||
                std::ranges::find(shownAvatars.first(i), avatar.id, &AvatarTarget::id) !=
                    shownAvatars.first(i).end())
                return false;
            lift = std::min(lift, avatar.bounds.y);
        }
        if (!animate)
            lift = 0;
        const auto start = terrain.size();
        for (const auto &word : words) {
            addTerrain(word, animate, lift, maxTerrain);
            remember(word.text);
            recipes.push_back(recipe(word));
            admitted.emplace_back(word.message, word.id);
        }
        for (const auto &support : supports)
            addSupport(support, animate, lift);
        const auto firstAvatar = avatars.size();
        for (const auto &avatar : shownAvatars) {
            avatarSeats.push_back(avatar);
            auto &state = avatars.emplace_back(avatar.bounds, avatar.id);
            state.bounds.y -= lift;
            state.moving = animate;
        }
        pristine.insert(pristine.end(), terrain.begin() + start, terrain.end());
        std::rotate(terrain.begin() + start - scaffolds, terrain.begin() + start, terrain.end());
        if (animate)
            arrivals.push_back({start - scaffolds, terrain.size() - scaffolds, firstAvatar,
                                avatars.size(), lift, lift});
        if (state == RunState::Won) {
            courseChangedAfterFinish = true;
        } else {
            bestTicks.reset();
            bestNoThrustMedal = bestNoScaffoldMedal = false;
            if (started)
                ranked = false;
        }
        return true;
    }
    void reveal(std::size_t word, std::uint64_t message, Point impact) {
        if (word >= recipes.size() || recipes[word] == Recipe::None || revealed.size() == maxSeen ||
            std::ranges::find(revealed, message) != revealed.end())
            return;
        Rect drop;
        bool place = false;
        for (const Point offset :
             {Point{-6, -14}, Point{-6, -30}, Point{16, -14}, Point{-28, -14}}) {
            drop = clipped({impact.x + offset.x, impact.y + offset.y, 12, 12}, width, height);
            if (drop.width >= 8 && drop.height >= 8 && !overlaps(drop, player)) {
                place = true;
                break;
            }
        }
        if (!place)
            return;
        const auto kind = recipes[word];
        if (kind == Recipe::Bomb || kind == Recipe::Mite) {
            if (hazards.size() == maxHazards)
                return;
            hazards.push_back(
                {drop, kind == Recipe::Bomb ? HazardKind::Bomb : HazardKind::Mite, 0});
            hazardVelocity.push_back(((word ^ message ^ seed) & 1) ? 32.f : -32.f);
        } else {
            if (std::ranges::count(pickups, false, &Pickup::gravity) >= std::ptrdiff_t(maxDrops))
                return;
            pickups.push_back({drop, kind == Recipe::Jump     ? PickupKind::Jump
                                     : kind == Recipe::Shield ? PickupKind::Shield
                                                              : PickupKind::Fuel});
        }
        revealed.push_back(message);
    }
    void stepMoving(float dt) {
        for (auto &arrival : arrivals) {
            auto row = std::span(terrain).subspan(arrival.begin, arrival.end - arrival.begin);
            if (!row.front().moving)
                continue;
            const float next = std::max(0.f, arrival.remaining - 120 * dt);
            for (auto &cell : row)
                cell.bounds.y = pristine[&cell - terrain.data()].bounds.y + arrival.initial - next;
            arrival.remaining = next;
            const bool docked = next == 0 && std::ranges::none_of(row, [&](const auto &cell) {
                                    return overlaps(cell.bounds, player);
                                });
            for (std::size_t i = arrival.firstAvatar; i < arrival.endAvatar; ++i) {
                avatars[i].bounds.y = avatarSeats[i].bounds.y - next;
                avatars[i].moving = !docked;
            }
            if (docked)
                for (auto &cell : row)
                    cell.moving = false;
        }
    }
    void landOn(Contact seat, TerrainCell *support) {
        bool reward = false;
        if (support && !support->rewarded) {
            switch (seat.kind) {
            case SupportKind::Clock:
                if (fuel < maxTank) {
                    fuel = std::min(fuel + 30 * fuelScale, maxTank);
                    reward = true;
                }
                break;
            case SupportKind::Reaction:
                if (jumpBoost < 3) {
                    ++jumpBoost;
                    reward = true;
                }
                break;
            case SupportKind::Quote:
                if (scrap < FuseClimb::scrapCapacity) {
                    ++scrap;
                    reward = true;
                }
                break;
            default:
                break;
            }
            support->rewarded = reward;
        }
        effect({player.x + player.width * .5f, player.y + player.height},
               reward ? FeedbackKind::Reward : FeedbackKind::Landing, seat.kind);
    }
    void movePlayer(float dt) {
        const bool wasGrounded = grounded;
        bool launched = false;
        const auto launch = [&] {
            vy = jumpBoost ? -350.f : -270.f;
            if (jumpBoost)
                --jumpBoost;
            grounded = false;
            jumpBuffer = coyote = 0;
            standingScaffoldId = 0;
            started = launched = true;
        };
        vx = move * 150;
        if (jumpBuffer && (grounded || coyote))
            launch();
        vy = std::min(vy + 650 * dt, 480.f);
        thrusting = thrust && fuel > 0;
        if (thrusting) {
            fuel = std::max(0, fuel - thrustFuel);
            usedThrust = started = true;
            if (vy > -165)
                vy = std::max(-165.f, vy - 1000 * dt);
        }
        const float previousX = player.x;
        player.x = std::clamp(player.x + vx * dt, 0.f, std::max(0.f, width - player.width));
        started |= player.x != previousX;
        float dy = vy * dt;
        grounded = false;
        Contact landing;
        TerrainCell *rewardSource = nullptr;
        bool hitCeiling = false;
        const auto across = [&](Rect r) {
            return player.x + player.width > r.x && player.x < r.x + r.width;
        };
        const auto land = [&](float y, Contact candidate, TerrainCell *support = nullptr) {
            const float distance = y - (player.y + player.height);
            if (distance < 0 || distance > dy ||
                (grounded && distance == dy && landing.kind != SupportKind::None))
                return;
            dy = distance;
            grounded = true;
            landing = candidate;
            rewardSource = support;
        };
        for (auto &cell : terrain) {
            if (!cell.solid || cell.moving || !across(cell.bounds))
                continue;
            if (vy >= 0) {
                land(cell.bounds.y, {cell.supportKind, cell.supportId}, &cell);
            } else if (cell.message != 0 && player.y >= cell.bounds.y + cell.bounds.height &&
                       player.y + dy <= cell.bounds.y + cell.bounds.height) {
                dy = std::max(dy, cell.bounds.y + cell.bounds.height - player.y);
                hitCeiling = true;
            }
        }
        if (vy >= 0)
            for (const auto &avatar : avatars)
                if (avatar.health && !avatar.moving && across(avatar.bounds))
                    land(avatar.bounds.y, {SupportKind::Avatar, avatar.id});
        if ((vy > 0 && grounded) || hitCeiling)
            vy = 0;
        player.y += dy;
        if (grounded && landing.kind != SupportKind::None && (!wasGrounded || landing != contact))
            landOn(landing, rewardSource);
        contact = landing;
        standingScaffoldId =
            grounded && rewardSource && rewardSource->scaffold ? rewardSource->supportId : 0;
        if (grounded && jumpBuffer && !launched)
            launch();
        if (!launched) {
            if (grounded || wasGrounded)
                coyote = jumpGraceTicks;
            else if (coyote)
                --coyote;
            if (jumpBuffer)
                --jumpBuffer;
        }
        if (player.y < 0) {
            player.y = 0;
            vy = 0;
        }
        if (player.y > height)
            state = RunState::Dead;
        if (overlaps(player, goal))
            state = RunState::Won;
    }
    void hitAvatar(AvatarState &avatar, Point impact, Point bolt) {
        if (fuel < armorFuel) {
            avatar.flash = .17f;
            effect(impact, FeedbackKind::ArmorDry);
            return;
        }
        fuel -= armorFuel;
        avatar.flash = .15f;
        effect(impact, FeedbackKind::AvatarHit);
        if (--avatar.health > 0)
            return;
        const auto kind = (avatar.id ^ (seed + avatar.id * 0x9e3779b97f4a7c15ULL)) % 3;
        const auto prize = kind == 0   ? PickupKind::FuelCore
                           : kind == 1 ? PickupKind::ShieldCore
                                       : PickupKind::ScrapCore;
        const float horizontal = -bolt.x / 360;
        Rect drop{std::clamp(impact.x + 3 * horizontal - 6, 0.f, width - 12),
                  std::clamp(impact.y - 7, 0.f, height - 20), 12, 12};
        pickups.push_back({drop, prize, {42 * horizontal, -104}, true});
    }
    void stepProjectiles(float dt) {
        for (std::size_t i = 0; i < projectiles.size();) {
            const Point start = projectiles[i].position;
            const Point end{start.x + velocities[i].x * dt, start.y + velocities[i].y * dt};
            float earliest = std::numeric_limits<float>::infinity();
            std::size_t struck = terrain.size();
            for (std::size_t j = 0; j < terrain.size(); ++j) {
                if (!terrain[j].solid || terrain[j].moving || terrain[j].message == 0)
                    continue;
                const float hit = segment(terrain[j].bounds, start, end);
                if (hit < earliest) {
                    earliest = hit;
                    struck = j;
                }
            }
            AvatarState *avatar = nullptr;
            for (auto &target : avatars) {
                if (!target.health || target.moving)
                    continue;
                const float hit = segment(target.bounds, start, end);
                if (hit < earliest) {
                    earliest = hit;
                    avatar = &target;
                }
            }
            const bool remove = avatar || struck != terrain.size() || end.x < 0 || end.x > width ||
                                end.y < 0 || end.y > height;
            if (avatar || struck != terrain.size()) {
                const Point impact{start.x + (end.x - start.x) * earliest,
                                   start.y + (end.y - start.y) * earliest};
                if (avatar) {
                    hitAvatar(*avatar, impact, velocities[i]);
                } else {
                    const auto struckCell = terrain[struck];
                    reveal(struckCell.word, struckCell.message, impact);
                    float left = struckCell.bounds.x;
                    float right = left + struckCell.bounds.width;
                    for (const auto &cell : terrain)
                        if (cell.word == struckCell.word && cell.solid &&
                            cell.bounds.y < struckCell.bounds.y + struckCell.bounds.height &&
                            cell.bounds.y + cell.bounds.height > struckCell.bounds.y) {
                            left = std::min(left, cell.bounds.x);
                            right = std::max(right, cell.bounds.x + cell.bounds.width);
                        }
                    const float start =
                        right - left >= playerWidth
                            ? std::clamp(impact.x - playerWidth * .5f, left, right - playerWidth)
                            : left;
                    bool cut = false;
                    for (auto &cell : terrain)
                        if (cell.message == struckCell.message && cell.solid && !cell.moving &&
                            cell.word != std::numeric_limits<std::size_t>::max() &&
                            cell.bounds.y < struckCell.bounds.y + struckCell.bounds.height &&
                            cell.bounds.y + cell.bounds.height > struckCell.bounds.y &&
                            cell.bounds.x < start + playerWidth &&
                            cell.bounds.x + cell.bounds.width > start) {
                            cell.solid = false;
                            cut = true;
                        }
                    if (cut)
                        scrap = std::min(scrap + 1, FuseClimb::scrapCapacity);
                    effect(impact);
                }
            }
            if (remove) {
                projectiles.erase(projectiles.begin() + i);
                velocities.erase(velocities.begin() + i);
            } else {
                projectiles[i].position = end;
                ++i;
            }
        }
    }
    void stepDrops(float dt) {
        for (auto it = pickups.begin(); it != pickups.end();) {
            if (it->gravity) {
                auto &bounds = it->bounds;
                auto &speed = it->velocity;
                speed.y = std::min(speed.y + 470 * dt, 240.f);
                bounds.x = std::clamp(bounds.x + speed.x * dt, 0.f, width - bounds.width);
                float nextY = std::max(0.f, bounds.y + speed.y * dt);
                if (speed.y >= 0) {
                    for (const auto &cell : terrain)
                        if (cell.solid && !cell.moving &&
                            bounds.x < cell.bounds.x + cell.bounds.width &&
                            bounds.x + bounds.width > cell.bounds.x &&
                            bounds.y + bounds.height <= cell.bounds.y &&
                            nextY + bounds.height >= cell.bounds.y) {
                            nextY = cell.bounds.y - bounds.height;
                            speed = {};
                        }
                }
                const float floor = height - 8 - bounds.height;
                bounds.y = std::min(nextY, floor);
                if (bounds.y == floor)
                    speed = {};
            }
            if (!overlaps(player, it->bounds)) {
                ++it;
                continue;
            }
            switch (it->kind) {
            case PickupKind::Fuel:
                fuel = std::min(fuel + refundFuel, maxTank);
                break;
            case PickupKind::Jump:
                jumpBoost = std::min(jumpBoost + 1, 3);
                break;
            case PickupKind::Shield:
                shields = std::min(shields + 1, FuseClimb::shieldCapacity);
                break;
            case PickupKind::FuelCore:
                fuel = std::min(fuel + 160 * fuelScale, maxTank);
                break;
            case PickupKind::ShieldCore:
                shields = std::min(shields + 2, FuseClimb::shieldCapacity);
                break;
            case PickupKind::ScrapCore:
                scrap = std::min(scrap + 8, FuseClimb::scrapCapacity);
                break;
            }
            effect({it->bounds.x, it->bounds.y});
            it = pickups.erase(it);
        }
        for (std::size_t i = 0; i < hazards.size();) {
            auto &hazard = hazards[i];
            hazard.phase += dt;
            bool remove = false;
            if (hazard.kind == HazardKind::Mite) {
                if (hazard.phase >= .6f) {
                    hazard.bounds.x += hazardVelocity[i] * dt;
                    if (hazard.bounds.x <= 0 || hazard.bounds.x + hazard.bounds.width >= width) {
                        hazard.bounds.x =
                            std::clamp(hazard.bounds.x, 0.f, width - hazard.bounds.width);
                        hazardVelocity[i] = -hazardVelocity[i];
                    }
                    if (overlaps(hazard.bounds, player)) {
                        damage();
                        remove = true;
                    }
                }
            } else if (hazard.phase >= 1.2f) {
                Rect blast{hazard.bounds.x - 18, hazard.bounds.y - 18, hazard.bounds.width + 36,
                           hazard.bounds.height + 36};
                if (overlaps(blast, player))
                    damage();
                effect({hazard.bounds.x, hazard.bounds.y});
                remove = true;
            }
            if (remove) {
                hazards.erase(hazards.begin() + i);
                hazardVelocity.erase(hazardVelocity.begin() + i);
            } else
                ++i;
        }
    }
    void step(float dt) {
        stepMoving(dt);
        movePlayer(dt);
        if (started)
            ++elapsedTicks;
        if (state == RunState::Won) {
            jumpBuffer = coyote = 0;
            noThrustMedal = !usedThrust;
            noScaffoldMedal = !usedScaffold;
            if (ranked && started) {
                bestNoThrustMedal |= noThrustMedal;
                bestNoScaffoldMedal |= noScaffoldMedal;
                if (!bestTicks || elapsedTicks < *bestTicks) {
                    bestTicks = elapsedTicks;
                    newBest = true;
                }
            }
        }
        if (state != RunState::Playing) {
            jumpBuffer = coyote = 0;
            return;
        }
        stepProjectiles(dt);
        stepDrops(dt);
        for (auto &item : feedback)
            item.age += dt;
        for (auto &avatar : avatars)
            avatar.flash = std::max(0.f, avatar.flash - dt);
        std::erase_if(feedback, [](const Feedback &item) { return item.age > .5f; });
    }
};

FuseClimb::FuseClimb(float width, float height, std::span<const Word> words, std::uint64_t seed,
                     std::span<const AvatarTarget> avatars, std::span<const SceneSupport> supports)
    : impl_(std::make_unique<Impl>(std::clamp(width, 32.f, 16384.f),
                                   std::clamp(height, 48.f, 16384.f), words, seed, avatars,
                                   supports)) {}
FuseClimb::~FuseClimb() = default;
FuseClimb::FuseClimb(FuseClimb &&) noexcept = default;
FuseClimb &FuseClimb::operator=(FuseClimb &&) noexcept = default;
ClimbScene FuseClimb::scene() const {
    const auto &s = *impl_;
    return {s.player,
            s.goal,
            s.terrain,
            s.pickups,
            s.hazards,
            s.projectiles,
            s.feedback,
            (s.fuel + fuelScale - 1) / fuelScale,
            s.shields,
            s.state,
            {s.vx, s.vy},
            s.grounded,
            s.thrusting && s.state == RunState::Playing,
            s.avatars,
            s.scrap,
            {s.elapsedTicks * climbStep,
             s.bestTicks ? std::optional(*s.bestTicks * climbStep) : std::nullopt, s.started,
             s.ranked, s.newBest, s.usedThrust, s.usedScaffold, s.noThrustMedal, s.noScaffoldMedal,
             s.bestNoThrustMedal, s.bestNoScaffoldMedal}};
}
void FuseClimb::setMove(float horizontal) { impl_->move = std::clamp(horizontal, -1.f, 1.f); }
void FuseClimb::jump() {
    if (impl_->state == RunState::Playing)
        impl_->jumpBuffer = jumpGraceTicks;
}
void FuseClimb::fire(Point target) {
    auto &s = *impl_;
    if (s.state != RunState::Playing || s.fuel < boltFuel || s.projectiles.size() >= maxProjectiles)
        return;
    const Point origin{s.player.x + s.player.width * .5f, s.player.y + s.player.height * .5f};
    const float dx = target.x - origin.x, dy = target.y - origin.y;
    const float length = std::hypot(dx, dy);
    if (length <= .001f)
        return;
    s.projectiles.push_back({origin});
    s.velocities.push_back({dx * 360 / length, dy * 360 / length});
    s.fuel -= boltFuel;
    s.started = true;
}
void FuseClimb::setThrust(bool held) {
    impl_->thrust = held;
    if (!held)
        impl_->thrusting = false;
}
std::optional<Rect> FuseClimb::scaffoldPreview(Point target) const {
    return impl_->scaffold(target);
}
bool FuseClimb::buildScaffold(Point target) { return impl_->build(target); }
std::optional<ScaffoldTarget> FuseClimb::scaffoldAt(Point target) const {
    const auto &s = *impl_;
    const auto index = s.scaffoldAt(target);
    if (!index)
        return {};
    const auto &seat = s.terrain[*index];
    return ScaffoldTarget{seat.bounds, !s.grounded || seat.supportId != s.standingScaffoldId};
}
ReclaimResult FuseClimb::reclaimScaffold(Point target) {
    auto &s = *impl_;
    const auto index = s.scaffoldAt(target);
    if (!index)
        return ReclaimResult::Missing;
    if (s.grounded && s.terrain[*index].supportId == s.standingScaffoldId)
        return ReclaimResult::InUse;
    s.terrain.erase(s.terrain.begin() + *index);
    --s.scaffolds;
    s.scrap = std::min(s.scrap + 1, scrapCapacity);
    s.started = true;
    return ReclaimResult::Recovered;
}
bool FuseClimb::addLiveWords(std::span<const Word> words, std::span<const AvatarTarget> avatars,
                             std::span<const SceneSupport> supports, bool animate) {
    return impl_->addLive(words, avatars, supports, animate);
}
bool FuseClimb::advance(double seconds) {
    auto &s = *impl_;
    if (s.state != RunState::Playing)
        return false;
    s.accumulator += std::clamp(seconds, 0., .25);
    bool advanced = false;
    while (s.accumulator >= climbStep && s.state == RunState::Playing) {
        s.accumulator -= climbStep;
        s.step(float(climbStep));
        advanced = true;
    }
    return advanced;
}
void FuseClimb::reset() { impl_->reset(); }

} // namespace blast::games
