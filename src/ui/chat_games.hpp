#pragma once

#include "../games/chat_games.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <render/core/color.h>
#include <render/core/render_styles.h>
#include <render/core/renderer.h>
#include <render/scene/input_area.h>
#include <string>
#include <string_view>
#include <vector>

struct DecodedRasterImage;
namespace blast {
struct Model;
struct Buffer;
struct Message;

enum class FurnaceGame { Aquarium, FuseClimb, Breakout, FuseJump };

struct FurnaceSource {
    std::string id;
    std::size_t hint = 0;
    std::size_t revision = 0;
    std::uint64_t previewRevision = 0;
};
struct FurnaceRun {
    std::string markup;
    TextFont font;
    games::Point origin;
    float size = 0;
    Color ink;
    float maxWidth = 0;
    int maxLines = 1;
    TextAlign align = TextAlign::Start;
    TextEllipsize ellipsize = TextEllipsize::End;
    bool useMarkup = true;
    std::optional<float> inkCenterY{};
    std::optional<LayoutRect> clip{}; // Field-local, like origin and the terrain cells.
    LayoutRect extent{};
    games::SupportKind role = games::SupportKind::None;
    std::optional<std::size_t> plate{};
    std::optional<TextMetrics> capturedMetrics{};
};
struct FurnaceJumpTile {
    std::uint64_t id = 0, message = 0;
    float width = 0;
    Color tint{};
    std::string nick;
    bool monogram = false;
    std::shared_ptr<const FurnaceRun> ink;
    LayoutRect window{};
};
struct FurnacePreview {
    std::uint64_t id;
    LayoutRect bounds;
    std::shared_ptr<const DecodedRasterImage> still;
    float radius;
    bool cover;
};
struct FurnacePlate {
    LayoutRect bounds;
    RoundedRectStyle style;
    std::optional<FurnacePreview> preview{};
    std::optional<LayoutRect> collision{};
    games::SupportKind role = games::SupportKind::None;
    std::optional<std::size_t> parent{};
};
struct FurnaceMark {
    LayoutRect bounds;
    RoundedRectStyle style;
    float angle = 0;
    games::Point pivot{};
    std::optional<LayoutRect> clip{};
    enum class Kind { Stroke, Friend, Action };
    Kind kind = Kind::Stroke;
};
struct FurnaceAvatar {
    LayoutRect bounds;
    std::string nick;
    Color tint;
    float radius = 0, borderWidth = 0;
    Color border{};
    std::uint64_t id = 0;
    RoundedRectStyle backing{};
    std::optional<FurnaceRun> initials{};
};
struct FurnaceScale {
    float ui = 1, chat = 1;
    bool operator==(const FurnaceScale &) const = default;
};
struct FurnaceSnapshot {
    float width = 0, height = 0;
    FurnaceScale scale;
    float rasterDensity = 0;
    float worldWidth() const { return width / scale.chat; }
    float worldHeight() const { return height / scale.chat; }
    bool playable() const { return width >= 180 * scale.ui && worldHeight() >= 130; }
    std::vector<FurnaceSource> sources;
    std::vector<FurnaceRun> runs;
    std::vector<games::Word> words;
    std::vector<games::SceneSupport> supports;
    // Only playable body ink is indexed here. Headings and clocks stay intact.
    std::vector<std::size_t> wordRuns;
    std::string presentation;
    Color backdrop{};
    std::vector<FurnacePlate> plates;
    std::vector<FurnaceAvatar> avatars;
    std::vector<FurnaceMark> marks;
    std::vector<FurnaceJumpTile> jumpTiles;
    std::string jumpWord;
    std::uint64_t jumpWordMessage = 0;
    static constexpr std::size_t maxPreviewBytes = 8 * 1024 * 1024;
    std::size_t previewBytes = 0;
};

bool furnaceMessageEligible(const Model &, const Buffer &, const Message &);
FurnaceSource furnaceSource(const Message &, std::size_t hint);
std::vector<games::GlassfallFixture> glassfallFixtures(const FurnaceSnapshot &);

class FurnaceSessions {
  public:
    FurnaceSessions();
    ~FurnaceSessions();
    void validate(const Model &);
    bool retains(std::string_view buffer) const;
    void clear();

  private:
    friend class FurnaceSurface;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class FurnaceSurface final : public InputArea {
  public:
    static constexpr float barHeight(float width, FurnaceGame game, float uiScale = 1) {
        const float tools = width / uiScale;
        return game == FurnaceGame::Aquarium ? (tools < 420   ? 124
                                                : tools < 700 ? 96
                                                              : 68) *
                                                   uiScale
                                             : 0;
    }
    explicit FurnaceSurface(std::function<void(bool restoreComposer)> leave);
    ~FurnaceSurface() override;
    void open(FurnaceSessions &, const Model &, const Buffer &, FurnaceGame, FurnaceSnapshot,
              Node *hudHost = nullptr, Renderer *renderer = nullptr);
    std::optional<FurnaceGame> restoreOrRestage(FurnaceSessions &, const Model &, const Buffer &,
                                                std::string_view presentation, FurnaceScale,
                                                Node *hudHost, Renderer &);
    void shelve();
    void setSuspended(bool suspended);
    void pause(bool restoreComposer = false);
    bool playing() const;
    bool actionGame() const;
    bool owns(const Node *) const;
    InputArea *inputArea() const;
    Node *controls() const;
    void noteArrival(double now);
    bool handleKey(const InputArea::KeyData &);
    void sync(double now, bool reducedMotion);
    std::optional<FurnaceGame> restageIfChanged(std::string_view presentation, FurnaceScale,
                                                Renderer &);
    void considerLive(const Buffer &, FurnaceSnapshot);
    double started() const;
    bool climbing() const;
    bool jumping() const;

  protected:
    void doLayout(Renderer &) override;

  private:
    void attach(const Model &, Node *hudHost);
    void close(bool restoreComposer, bool keepArmed);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace blast
