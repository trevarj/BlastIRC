#pragma once

#include <render/scene/input_area.h>
#include <render/scene/node.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class InputDispatcher;

namespace blast {
struct Model;

class Dialogs final : public Node {
  public:
    Dialogs(Model &, std::function<void(std::string)> execute);
    ~Dialogs() override;
    void open(std::string_view name);
    struct SettingMatch {
        std::string id, label;
        int score;
    };
    std::vector<SettingMatch> matchSettings(std::span<const std::string_view> terms);
    void openSetting(std::string_view id);
    void showChatSummaryTopic(std::string_view conversation,
                              std::function<void(std::string)> submit);
    void showChatSummary(std::string_view conversation, std::string_view topic);
    void setChatSummaryMessageCount(std::size_t count);
    void finishChatSummary(std::string text, bool error);
    bool chatSummaryOpen() const;
    static std::string_view certificateReviewNetwork(const Model &, std::string_view name);
    static bool moderationAllowed(const Model &, std::string_view buffer, std::string_view nick);
    void moderate(std::string_view buffer, std::string_view nick, std::string_view operation);
    bool handleKey(const InputArea::KeyData &);
    bool active() const;
    bool settingsOpen() const;
    void setInputDispatcher(InputDispatcher &);
    void sync(float width, float height, float scale);
    void remapBuffer(std::string_view oldId, std::string_view newId);
    void remapPane(std::uint64_t oldId, std::uint64_t newId);
    void dismiss();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace blast
