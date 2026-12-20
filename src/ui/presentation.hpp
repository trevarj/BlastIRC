#pragma once
#include <cstdint>
#include <string>

class Renderer;
class Node;

namespace blast {
struct Settings;
struct Buffer;
enum class MessageLayout;
struct PresentationMetrics {
    float fontSize, padding, inset, headerHeight, rowGap, groupedGap, widthFraction, avatarSize;
    bool inlineNick;
};
const PresentationMetrics &presentationMetrics();
void showConversationAffordance(Node &, bool visible, const Settings &);
// Native logical height, shared by the actual window and supported-size consumers.
std::uint32_t minimumWindowHeight(Renderer &);
// Typing-only reservation, independent of participant count and avatar visibility.
float typingIndicatorHeight(Renderer &, float scale, float messageSize);
MessageLayout messageLayout(const Settings &settings, const Buffer &buffer);
bool messageBubbles(const Settings &settings, const Buffer &buffer);
float messageTextSize(const Settings &settings, const Buffer &buffer);
std::string transferByteCount(std::uint64_t bytes);
} // namespace blast
