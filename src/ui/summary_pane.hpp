#pragma once

#include <cstddef>
#include <render/scene/node.h>
#include <string>

class Button;
class Flex;
class Label;
class ScrollView;

namespace blast {
struct Buffer;

class SummaryPane final : public Node {
  public:
    static constexpr auto olderLabel = "Older";
    static constexpr auto newerLabel = "Newer";
    static constexpr auto copyTextLabel = "Copy text";
    static constexpr auto copyMarkdownLabel = "Copy Markdown";

    SummaryPane();
    void sync(const Buffer &history, float scale);
    void showNewest();

  private:
    void doLayout(Renderer &) override;
    void navigate(int direction);

    Flex *header, *actions;
    Label *heading, *details, *body;
    Button *older, *newer, *copyText, *copyMarkdown;
    ScrollView *viewport;
    std::string selectedId, selectedDate, plainText, markdown;
    std::size_t selectedIndex = 0, count = 0;
    std::ptrdiff_t pendingStep = 0;
    bool newestRequested = false;
    float scale = 0;
};
} // namespace blast
