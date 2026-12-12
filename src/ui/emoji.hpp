#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <render/scene/node.h>
#include <span>
#include <string_view>

struct TextFont;

namespace blast::emoji {
inline constexpr std::size_t maxResults = 8;

enum class MatchKind { Emoji, Face, Character };

struct Match {
    std::string_view glyph, shortcode, name;
    MatchKind kind = MatchKind::Emoji;
};

class Catalog {
  public:
    Catalog();
    ~Catalog();
    // Each bounded span changes on the next query to that method; strings live with the catalog.
    std::span<const Match> matches(std::string_view query);
    std::span<const Match> composerMatches(std::string_view colonQuery);
    std::size_t size() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Attach to an unclipped overlay host, not the clipped composer. The Input retains focus.
class CompletionView final : public Node {
  public:
    CompletionView();
    ~CompletionView() override;
    void setMatches(std::span<const Match>, std::size_t selected);
    void setSelected(std::size_t selected);
    std::string_view glyphAt(std::size_t index) const;
    // Both rectangles use the overlay parent's logical coordinate system.
    void setAnchor(LayoutRect anchor, LayoutRect viewport, float scale, const TextFont &font);
    void setOnChoose(std::function<void(std::size_t)>);
    // Cancel held taps before hiding; call this typed method rather than Node::setVisible.
    void setVisible(bool visible);

  protected:
    void doLayout(Renderer &) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace blast::emoji
