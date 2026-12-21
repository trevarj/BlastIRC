#pragma once

#include "../games/fuse_jump.hpp"
#include "chat_games.hpp"
#include <unordered_map>

namespace blast {
class MessageSelectionFragment;
class MessageSelectionText;

std::uint64_t jumpMessageId(std::string_view);
void addJumpAuthor(FurnaceSnapshot &, Renderer &, std::uint64_t message, std::string_view nick,
                   Color tint, const TextFont &, float size, bool monogram);
void addJumpStrips(FurnaceSnapshot &, std::uint64_t message, FurnaceRun,
                   const MessageSelectionText &, const MessageSelectionFragment &,
                   std::size_t begin, std::size_t end, std::size_t limit);

class JumpCourse {
  public:
    explicit JumpCourse(FurnaceSnapshot &);
    bool append(std::vector<FurnaceJumpTile>);
    void forget(std::uint64_t message);
    std::uint64_t revision() const { return revision_; }
    const FurnaceJumpTile *tile(std::uint64_t id) const;
    bool matches(Renderer &) const;
    bool usesMessage(std::uint64_t id) const;
    games::FuseJump game;

  private:
    std::unordered_map<std::uint64_t, FurnaceJumpTile> tiles_;
    std::uint64_t wordMessage_ = 0, revision_ = 0;
};

class FuseJumpView final : public Node {
  public:
    FuseJumpView();
    ~FuseJumpView() override;
    void attach(JumpCourse *, FurnaceScale = {}, std::string_view mapping = {});
    void sync(bool reducedMotion, bool gamepad);
    void noteArrival();
    bool needsSync() const;

  protected:
    void doLayout(Renderer &) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace blast
