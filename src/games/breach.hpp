#pragma once

#include <array>
#include <string_view>

namespace blast::games {

enum class BreachControl { Forward, Back, Left, Right, StrafeLeft, StrafeRight, Fire };
enum class BreachPhase { Playing, Won, Dead };
enum class BreachItem { Health, Ammo, Key };

struct BreachEnemy {
    float x, y;
    int health = 2;
    float hurt = 0, attack = 0, cooldown = 2;
};
struct BreachSupply {
    float x, y;
    BreachItem type;
    bool taken = false;
};
struct BreachScene {
    BreachPhase phase = BreachPhase::Playing;
    float x = 2.5f, y = 2.5f, angle = 0, elapsed = 0, stride = 0;
    int health = 100, ammo = 24, kills = 0;
    bool key = false;
    float shot = 0, hit = 0, hurt = 0, pickup = 0;
    std::array<BreachEnemy, 6> enemies{{{5.5f, 2.5f}, {6.7f, 1.5f}, {13.5f, 4.8f},
                                        {7.5f, 7.5f}, {11.7f, 10.5f}, {5.5f, 10.5f}}};
    std::array<BreachSupply, 5> supplies{{{13.5f, 2.5f, BreachItem::Key}, {9.5f, 2.8f, BreachItem::Ammo},
                                          {13.5f, 6.5f, BreachItem::Health}, {3.5f, 5.5f, BreachItem::Health},
                                          {9.5f, 10.5f, BreachItem::Ammo}}};
};
struct BreachTag {
    float x = 0, y = 0;
    bool visible = false;
};
struct BreachRay {
    float depth, u;
    int tile;
    bool side;
};

class Breach {
  public:
    static constexpr unsigned enemyCount = std::tuple_size_v<decltype(BreachScene::enemies)>;
    static constexpr std::array<std::string_view, 13> map{
        "###C####C####C##", "#.......#......#", "#..............C", "#...#C.....C#..#",
        "##..#......##..#", "C...C..##......C", "#......#C..##..#", "#.##.......C#..#",
        "#.C#..#C##.....#", "#......#...##..#", "E..............C", "#.....#........#",
        "##C#####C####C##"};
    static float focal(float aspect) { return .75f + .16f * aspect; }
    const BreachScene &scene() const { return state_; }
    BreachRay cast(float dx, float dy) const;
    BreachTag project(unsigned enemy, float width, float height) const;
    void set(BreachControl control, bool down);
    void clearInput();
    void reset();
    bool advance(double seconds);

  private:
    BreachScene state_;
    std::array<bool, 7> held_{};
    bool pressed_ = false;
    double remainder_ = 0;
    void tick();
};

}
