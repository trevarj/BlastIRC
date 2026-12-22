#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <render/scene/node.h>
#include <span>
#include <string>
#include <string_view>

struct TextFont;

namespace blast::command_completion {
inline constexpr std::size_t maxResults = 8;
inline constexpr char nameFontFamily[] = "JetBrains Mono";

inline void openNameSpan(std::string &markup) {
    markup.append("<span font_family=\"").append(nameFontFamily).append("\" weight=\"normal\">");
}

enum class Source { Command, Nick, Channel, Word, Argument };

struct Match {
    std::string_view name, description;
    Source source = Source::Command;
};

// Attach to an unclipped overlay host; the composer Input retains native focus.
class View final : public Node {
  public:
    View();
    ~View() override;
    void setMatches(std::span<const Match>, std::size_t selected);
    // Both rectangles use the overlay parent's logical coordinate system.
    void setAnchor(LayoutRect anchor, LayoutRect viewport, float scale, const TextFont &font);
    void setOnChoose(std::function<void(std::size_t)>);
    // Use this typed method so hiding also cancels held pointer/touch presses.
    void setVisible(bool visible);

  protected:
    void doLayout(Renderer &) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace blast::command_completion
